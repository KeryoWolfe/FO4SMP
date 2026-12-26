// 4SMP: Faster HDT-SMP for Fallout 4. GPL-3 with the modding exceptions (see ../../LICENSE, ../../EXCEPTIONS).
//
// Milestone 1: on 1.11.240 the plugin loads, logs, checks the addresses later milestones hook,
// links FSMP's physics core and creates its world, reads configs.json and defaultBBPs.xml,
// steps the empty world once, and reports its version in the console.
// Milestone 2: one hook, on the main loop's call to Main::OnIdle, steps the (still empty)
// physics world every frame and logs its timing. Nothing is attached to actors yet.

#include "AddressCheck.h"
#include "REX/W32/OLE32.h"
#include "REX/W32/SHELL32.h"
#include "game/Fo4NiUtils.h"
#include "AttachHook.h"
#include "Config.h"
#include "Console.h"
#include "Papyrus.h"
#include "FrameHook.h"
#include "PhysicsWorld.h"
#include "PlayerPhysics.h"

namespace
{
	// Other SMP plugins this one must not run alongside.
	constexpr std::array kOtherSMP{
		L"FO4FasterHdtSMP-AVX2.dll"sv,
		L"FO4FasterHdtSMP.dll"sv,
		L"FO4SMP.dll"sv,  // this plugin before its rename to 4SMP (V1): an old copy left in F4SE\Plugins
	};

	FO4SMP::AddressCheck::Result g_addresses{};
	bool g_worldOK = false;
	bool g_reportedInConsole = false;

	void InitLog()
	{
		// My Games\Fallout4\F4SE\4SMP.log (as F4SE's own logs; the folder name comes from F4SE).
		wchar_t* documents = nullptr;
		const auto result = REX::W32::SHGetKnownFolderPath(REX::W32::FOLDERID_Documents, REX::W32::KF_FLAG_DEFAULT, nullptr, &documents);
		std::unique_ptr<wchar_t[], decltype(&REX::W32::CoTaskMemFree)> owner(documents, REX::W32::CoTaskMemFree);
		if (result != 0 || !documents) {
			return;
		}
		auto path = std::optional<std::filesystem::path>{ std::filesystem::path{ documents } };
		*path /= std::format("My Games/{}/F4SE/{}.log", F4SE::GetSaveFolderName(), Version::PROJECT);

		FO4SMP::PhysicsWorld::SetCaptureDir(path->parent_path());
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
		auto log = std::make_shared<spdlog::logger>("global", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		log->set_pattern("[%H:%M:%S.%e] [%l] %v");
		spdlog::set_default_logger(std::move(log));
	}

	void CheckOtherSMP()
	{
		for (const auto name : kOtherSMP) {
			if (REX::W32::GetModuleHandleW(name.data())) {
				std::string narrow;
				for (const wchar_t c : name) {
					narrow.push_back(static_cast<char>(c));  // the names are ASCII
				}
				if (name == L"FO4SMP.dll"sv) {
					logger::warn("FO4SMP.dll is loaded too: an old copy of this plugin from before its rename to 4SMP. Delete F4SE\\Plugins\\FO4SMP.dll and its FO4SMP folder.");
				} else {
					logger::warn("Another SMP plugin is loaded: {}. Run only one SMP plugin; disable {} or 4SMP.", narrow, narrow);
				}
			}
		}
	}

	// Creates the physics world, applies configs.json, reads defaultBBPs.xml and steps the empty world once.
	void StartPhysics()
	{
		const auto config = FO4SMP::Config::Load();
		FO4SMP::Config::Log(config);
		// logLevel isn't applied in milestone 1: the shipped value (0, fatal only) would hide this test's own lines.

		const auto defaults = FO4SMP::Config::LoadDefaultBBPs();

		try {
			auto* world = FO4SMP::PhysicsWorld::Get();
			world->Apply(config);
			logger::info("Physics world created: {} solver iterations, erp {}, time tick {:.4f} s ({} fps), up to {} substeps, wind {}",
				world->NumIterations(), world->Erp(), world->TimeTick(), config.minFps, world->MaxSubSteps(), world->m_enableWind ? "on" : "off");

			const double ms = world->SmokeStep();
			logger::info("Physics world: one empty step took {:.3f} ms", ms);
			g_worldOK = true;
			FO4SMP::PlayerPhysics::SetMaxActive(config.maximumActiveSkeletons);
			FO4SMP::PlayerPhysics::SetSkipDeadActors(config.skipDeadActors);
			FO4SMP::PlayerPhysics::SetCollisionDistance(config.collisionDistance);
			FO4SMP::FrameHook::EnableStepping(defaults);
		} catch (const std::exception& e) {
			logger::critical("Physics world could not start: {}", e.what());
		} catch (...) {
			logger::critical("Physics world could not start (unknown exception)");
		}
	}

	void ReportInConsole()
	{
		if (g_reportedInConsole) {
			return;
		}
		const auto line = std::format("{} {}: {}, physics core {}, frame step {}. Player physics builds a second after the 3D loads (milestone 3).",
			Version::PROJECT, Version::NAME,
			g_addresses.Passed() ?
				(g_addresses.hooked ? std::format("addresses OK ({} hooked by another plugin)", g_addresses.hooked) : "addresses OK"s) :
				"ADDRESS CHECK FAILED (see 4SMP.log)"s,
			g_worldOK ? "running" : "FAILED (see 4SMP.log)",
			FO4SMP::FrameHook::Installed() ? "hooked" : "NOT HOOKED (see 4SMP.log)");
		if (FO4SMP::Console::Print(line)) {
			g_reportedInConsole = true;
			logger::info("Console: printed \"{}\"", line);
		} else {
			logger::warn("Console: not available yet");
		}
	}

	void OnMessage(F4SE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case F4SE::MessagingInterface::kPostLoad:
			CheckOtherSMP();
			break;
		case F4SE::MessagingInterface::kGameDataReady:
			logger::info("Game data ready");
			if (g_addresses.Passed()) {
				hdt::fo4::EnableGameFiles();  // NIFs and XMLs in BA2 archives from now on
			}
			StartPhysics();
			break;
		case F4SE::MessagingInterface::kPreLoadGame:
			// As FSMP: nothing carries over from the previous game's actors; they're picked up as their 3D loads.
			FO4SMP::PlayerPhysics::ResetAll("a save is loading");
			break;
		case F4SE::MessagingInterface::kPostLoadGame:
		case F4SE::MessagingInterface::kNewGame:
			if (a_msg->type == F4SE::MessagingInterface::kNewGame) {
				FO4SMP::PlayerPhysics::ResetAll("a new game");
			}
			ReportInConsole();
			break;
		default:
			break;
		}
	}
}

F4SE_EXPORT constinit auto F4SEPlugin_Version = []() noexcept {
	F4SE::PluginVersionData data{};
	data.PluginVersion({ Version::MAJOR, Version::MINOR, Version::PATCH });
	data.PluginName(Version::PROJECT);
	data.AuthorName("KeryoWolfe");
	data.UsesAddressLibrary(true);
	data.IsLayoutDependent(true);
	data.CompatibleVersions({ REL::Version(1, 10, 163, 0), REL::Version(1, 10, 984, 0), REL::Version(1, 11, 240, 0) });
	return data;
}();

// OG's F4SE (0.6.x, runtime 1.10.163) doesn't read F4SEPlugin_Version; it asks each plugin through F4SEPlugin_Query
// whether it can load. NG and AE F4SE (0.7.x) read F4SEPlugin_Version and don't call this.
F4SE_PLUGIN_QUERY(const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
	a_info->infoVersion = F4SE::PluginInfo::kVersion;
	a_info->name = Version::PROJECT.data();
	a_info->version = Version::MAJOR;
	if (a_f4se->IsEditor()) {
		return false;
	}
	return a_f4se->RuntimeVersion() == REL::Version(1, 10, 163, 0);
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
	// Logging is 4SMP's own (InitLog); one trampoline for both hooks (frame: 1 call, attach: 2 calls).
	F4SE::Init(a_f4se, { .log = false, .trampoline = true, .trampolineSize = 128 });
	InitLog();

	const auto runtime = REX::FModule::GetExecutingModule().GetFileVersion();
	logger::info("{} {} loading on Fallout 4 {}", Version::PROJECT, Version::NAME, runtime.string("."sv));

	if (runtime != REL::Version(1, 10, 163, 0) && runtime != REL::Version(1, 10, 984, 0) && runtime != REL::Version(1, 11, 240, 0)) {
		logger::error("Unsupported runtime {}: this build supports 1.10.163 (OG), 1.10.984 (NG) and 1.11.240 (AE). Not loading.", runtime.string("."sv));
		return false;
	}
	logger::info("Runtime: {}, F4SE {}", REX::FModule::IsRuntimeOG() ? "OG"sv : REX::FModule::IsRuntimeNG() ? "NG"sv : "AE"sv, F4SE::GetF4SEVersion().string("."sv));

	g_addresses = FO4SMP::AddressCheck::Run();
	if (g_addresses.Passed()) {
		logger::info("Address check passed");
		FO4SMP::FrameHook::Install();
		FO4SMP::AttachHook::Install();
		FO4SMP::Papyrus::Install();
	} else {
		logger::error("Address check failed; no hooks installed on this runtime.");
	}

	const auto messaging = F4SE::GetMessagingInterface();
	if (!messaging || !messaging->RegisterListener(OnMessage)) {
		logger::error("Could not register for F4SE messages");
		return false;
	}

	logger::info("{} loaded", Version::PROJECT);
	return true;
}
