#include "FrameHook.h"
#include "game/Fo4Bone.h"

#include "CodeScan.h"
#include "Offsets.h"
#include "PhysicsWorld.h"
#include "PlayerPhysics.h"
#include "Settings.h"
#include "hdtDefaultBBPList.h"

namespace FO4SMP::FrameHook
{
	namespace
	{
		using OnIdle_t = void(void*);

		OnIdle_t* g_onIdle = nullptr;  // what the call pointed at before us
		bool g_installed = false;
		std::atomic<bool> g_stepping = false;
		hdt::DefaultBBPList g_defaults;
		bool g_frozen = false;

		// Per-frame timing, reported every kReportSeconds.
		constexpr double kReportSeconds = 10.0;
		constexpr float kMaxFrameSeconds = 0.25f;  // a longer frame (a hitch, a load) steps as this much at most
		std::chrono::steady_clock::time_point g_lastFrame{};
		std::chrono::steady_clock::time_point g_reportStart{};
		std::uint64_t g_frames = 0;
		double g_stepMsTotal = 0.0;
		double g_stepMsMax = 0.0;

		void Report(std::chrono::steady_clock::time_point a_now)
		{
			const double span = std::chrono::duration<double>(a_now - g_reportStart).count();
			if (span < (logger::Verbose() ? kReportSeconds : 6 * kReportSeconds)) {  // a minute apart unless verbose
				return;
			}
			if (g_frames > 0) {
				logger::info("Frame step: {} frames in {:.1f} s ({:.1f} fps); physics step average {:.3f} ms, longest {:.3f} ms{}{}",
					g_frames, span, g_frames / span, g_stepMsTotal / g_frames, g_stepMsMax, hdt::Fo4Bone::TakeWriteReport(), PhysicsWorld::Get()->TakeLoadReport());
				if (const auto resets = PlayerPhysics::TakeSystemResets()) {
					logger::info("Player physics: simulated bones put back on their rest pose {} time(s) after an explosion", resets);
				}
				if (const auto contacts = PhysicsWorld::Get()->TakeContactReport(); !contacts.empty()) {
					logger::info("Contacts: {}", contacts);
				}
			}
			g_reportStart = a_now;
			g_frames = 0;
			g_stepMsTotal = 0.0;
			g_stepMsMax = 0.0;
		}

		// The game is paused (pause menu, Pip-Boy, loading): no physics step, so bodies don't keep moving under a frozen
		// game (user, run 38). Logs each change, with the flags read, to confirm which flag follows the pause.
		bool Paused(void* a_main)
		{
			static REL::Relocation<bool*> shouldUpdate{ Offsets::Main_GameSystemsShouldUpdate };
			static REL::Relocation<std::uintptr_t> timer{ Offsets::BSTimer_Singleton };
			const auto main = reinterpret_cast<std::uintptr_t>(a_main);
			const bool freezeTime = main && *reinterpret_cast<const bool*>(main + 0x2A);
			const bool update = *shouldUpdate;
			const float delta = *reinterpret_cast<const float*>(timer.address() + 0x10);
			const float realDelta = *reinterpret_cast<const float*>(timer.address() + 0x14);
			// BSTimer::disableCounter: +0x48 in AE, +0x38 in OG and NG (CommonLibF4 BSTimer::QDisableCounter; AE added
			// 0x10 bytes before it). V1 read +0x38 on AE, disabledLastTime's low half, which was 0 in every test.
			const auto disabled = *reinterpret_cast<const std::uint32_t*>(timer.address() + (REX::FModule::IsRuntimeAE() ? 0x48 : 0x38));
			static REL::Relocation<std::uintptr_t*> ui{ Offsets::UI_Singleton };
			const auto uiObject = *ui;
			const std::uint32_t pauseMenus = uiObject ? *reinterpret_cast<const std::uint32_t*>(uiObject + 0x1E0) : 0;
			const bool paused = !update || freezeTime || disabled > 0 || !(delta > 0.0f) || pauseMenus > 0;
			static bool s_paused = false;
			static int s_logged = 0;
			if (paused != s_paused && s_logged < 60) {
				++s_logged;
				logger::info("Frame step: {} (game systems update {}, freeze time {}, timer delta {:.4f} s, real {:.4f} s, timer disabled {}, pausing menus {})",
					paused ? "paused" : "resumed", update, freezeTime, delta, realDelta, disabled, pauseMenus);
			}
			s_paused = paused;
			return paused;
		}

		void Step(void* a_main)
		{
			const auto now = std::chrono::steady_clock::now();
			Settings::Poll();  // MCM changes are made while paused
			PlayerPhysics::CheckFaceEditor();  // before the pause check: LooksMenu pauses the game
			if (Paused(a_main)) {
				g_lastFrame = now;  // no time passes for the physics while paused
				return;
			}
			if (g_lastFrame.time_since_epoch().count() == 0) {
				g_lastFrame = now;
				g_reportStart = now;
				logger::info("Frame step: first frame seen; stepping from the next one");
				return;
			}

			const float frameSeconds = std::min(std::chrono::duration<float>(now - g_lastFrame).count(), kMaxFrameSeconds);
			g_lastFrame = now;

			// The frame's work and the step under PlayerPhysics' lock, against DynamicHDT script calls.
			std::scoped_lock guard{ PlayerPhysics::Lock() };
			// The step launched last frame (on the worker thread) is waited for and written first, before PlayerPhysics
			// adds or removes systems; then this frame's step is launched.
			PlayerPhysics::RefreshAnimated();
			double ms = PhysicsWorld::Get()->FinishStep();
			PlayerPhysics::Update(g_defaults);

			// Diagnostic switch: with F4SE\Plugins\4SMP\freeze.txt present, the physics is built but not
			// stepped, so the body shows the rest pose 4SMP built it from.
			ms += g_frozen ? 0.0 : PhysicsWorld::Get()->Step(frameSeconds);
			++g_frames;
			g_stepMsTotal += ms;
			g_stepMsMax = std::max(g_stepMsMax, ms);

			Report(now);
		}

		void OnIdle_Hook(void* a_main)
		{
			g_onIdle(a_main);

			if (!g_stepping.load(std::memory_order_acquire)) {
				return;
			}
			try {
				Step(a_main);
			} catch (const std::exception& e) {
				g_stepping = false;
				logger::critical("Frame step: stopped after an exception: {}", e.what());
			} catch (...) {
				g_stepping = false;
				logger::critical("Frame step: stopped after an unknown exception");
			}
		}
	}

	bool Install()
	{
		// Main::Run calls Main::OnIdle once per iteration: at +0xBB in OG, +0xCB in AE; NG's isn't known offline (its
		// code is encrypted on disk). Found by scanning Main::Run's code for the call; if another plugin already
		// redirected that call, the scan finds nothing and the known offset is used, as V1 did.
		const auto base = REX::FModule::GetExecutingModule().GetBaseAddress();
		const auto mainLoop = Offsets::MainLoop.address();
		const auto onIdle = Offsets::MainOnIdle.address();
		const auto sites = CodeScan::CallsTo(mainLoop, onIdle);
		std::uintptr_t site = 0;
		if (sites.size() == 1) {
			site = sites.front();
		} else if (sites.empty()) {
			const std::ptrdiff_t known = REX::FModule::IsRuntimeOG() ? 0xBB : REX::FModule::IsRuntimeAE() ? 0xCB : 0;
			if (known != 0 && CodeScan::CallTarget(mainLoop + known) != 0) {
				site = mainLoop + known;
				logger::warn("Frame hook: the main loop's call already points at +{:X}, not Main::OnIdle: another plugin hooked it first; 4SMP calls it in turn",
					CodeScan::CallTarget(site) - base);
			}
		}
		if (site == 0) {
			logger::error("Frame hook: found {} call(s) to Main::OnIdle (+{:07X}) in the main loop (+{:07X}, {} code chunk(s)), expected 1; not installed",
				sites.size(), onIdle - base, mainLoop - base, CodeScan::Chunks(mainLoop).size());
			return false;
		}

		g_onIdle = reinterpret_cast<OnIdle_t*>(REL::GetTrampoline().write_call<5>(site, &OnIdle_Hook));  // trampoline: F4SE::Init
		g_installed = true;
		logger::info("Frame hook: installed at the main loop's call to Main::OnIdle (+{:07X}, main loop +0x{:X})", site - base, site - mainLoop);
		return true;
	}

	void EnableStepping(const hdt::DefaultBBPList& a_defaults)
	{
		g_defaults = a_defaults;
		std::error_code ec;
		g_frozen = std::filesystem::exists(std::filesystem::path{ "Data" } / "F4SE" / "Plugins" / "4SMP" / "freeze.txt", ec);
		if (g_frozen) {
			logger::info("Frame step: freeze.txt found; the physics is built but not stepped (rest pose shown)");
		}
		hdt::Fo4Bone::s_worldOnly = std::filesystem::exists(std::filesystem::path{ "Data" } / "F4SE" / "Plugins" / "4SMP" / "worldonly.txt", ec);
		if (hdt::Fo4Bone::s_worldOnly) {
			logger::info("Frame step: worldonly.txt found; simulated bones get their world transform only (diagnostic)");
		}
		if (g_installed) {
			g_stepping = true;
			logger::info("Frame step: enabled");
		}
	}

	bool Installed() noexcept { return g_installed; }
}
