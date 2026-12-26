#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace hdt
{
	// GlobalConfig is the in-memory, game-free representation of FSMP's global tunables --- everything the
	// user can set in configs.json. It is a plain struct with no dependency on SKSE, Bullet, or the physics
	// singletons, so the parse/serialize/clamp logic can be unit-tested on its own (see tests/config).
	// config.cpp owns the thin glue that copies these values into SkyrimPhysicsWorld / ActorManager /
	// g_logLevel / g_validationConfig and back.
	//
	// The JSON is grouped into smp/solver/wind/validation sections whose keys are the tag names (e.g.
	// "min-fps", "mods-dir", wind."enabled"). At load these are filled in layers (see config.cpp): the shipped
	// configs.json supplies the defaults, then the user's userConfigs.json is applied on top, so a setting the
	// user never changed keeps the shipped default (and survives an FSMP update, which only replaces
	// configs.json). The struct's own field defaults are just the last resort if configs.json itself is gone.
	struct GlobalConfig
	{
		// --- <smp> ---
		// logLevel is the FILE value 0..5 (0 = Fatal ... 5 = Debug). config.cpp inverts it to spdlog's
		// internal scale on apply; we keep the user-facing value here so the menu slider maps directly.
		int logLevel = 0;
		bool disableSMPHairWhenWigEquipped = false;
		bool hideSMPHairWhenInvisible = false;
		bool clampRotations = true;
		float rotationSpeedLimit = 10.0f;
		bool unclampedResets = true;
		float unclampedResetAngle = 120.0f;
		bool useRealTime = false;
		float minCullingDistance = 500.0f;
		bool autoAdjustMaxSkeletons = true;
		int maximumActiveSkeletons = 20;
		float budgetMs = 3.5f;
		int sampleSize = 5;
		bool disable1stPersonViewPhysics = false;
		bool skipDeadActors = false;
		float minScreenSizePercent = 0.0f;
		// backupNodeByName has no menu control; it is preserved purely so a round-trip never drops it.
		std::vector<std::string> backupNodeByName;

		// --- <solver> ---
		int numIterations = 10;
		float erp = 0.2f;
		int minFps = 60;  // JSON/XML tag "min-fps"
		int maxSubSteps = 4;
		bool singleThreaded = false;  // Fallout 4 port: Bullet solves its islands one at a time (a test switch)
		bool brokenBoneNet = true;    // Fallout 4 port: stop bones the solve breaks (PhysicsWorld::solveConstraints)
		bool simdSolver = false;      // Fallout 4 port: Bullet's SSE4.1/FMA3 row solver (21 December 2026: off, see PhysicsWorld::Apply)
		bool backgroundStep = true;   // Fallout 4 port: the physics step runs on a worker thread, overlapping the next frame
		bool anchorLooseChains = true;  // Fallout 4 port: a simulated chain with no joint to anything animated is pinned at its top bone
		// Fallout 4 port (26 December 2026), crowds:
		float collisionDistance = 1000.0f;  // NPCs farther than this from the camera keep their physics but skip collisions (0: all collide)
		int lowFpsMaxSubSteps = 0;          // below lowFpsThreshold, at most this many substeps a frame (0: no cap; off since
		                                    // 26 December 2026: the physics ran slow below 30 fps and lagged behind the body)
		int lowFpsThreshold = 30;           // fps
		int physicsThreads = 0;             // threads the physics step may use (0: half the CPU's threads)

		// --- <wind> ---
		bool windEnabled = true;  // JSON/XML tag wind."enabled"
		float windStrength = 2.0f;
		float distanceForNoWind = 50.0f;
		float distanceForMaxWind = 3000.0f;

		// --- <validation> ---
		std::string modsDir;

		// --- top level ---
		// Menu-language override, a locale code like "fr_fr" (empty = follow Skyrim's own language). It lives
		// at the JSON root, not in a section, because it configures the UI rather than the physics. The menu's
		// Language dropdown writes it here so the choice persists in userConfigs.json and survives updates.
		std::string locale;

		// Font scales for the menu's text views (the A-/A+ buttons): one for the Output panels + log viewer,
		// one for the gameplay overlay. UI settings like locale, so they live at the JSON root too. The A-/A+
		// stepping and the JSON loader both clamp to this range, so it is the single place to widen it. The
		// floor is deliberately very low (down to ~a tenth-size) for reading long dumps/logs at a glance.
		static constexpr float minFontScale = 0.1f;
		static constexpr float maxFontScale = 2.0f;
		float outputFontScale = 1.0f;
		float overlayFontScale = 1.0f;

		// Value-equality across every field. Used by the Presets page to highlight which preset (if any)
		// the live config currently matches.
		bool operator==(const GlobalConfig&) const = default;
	};

	// Parse a JSON byte buffer into a GlobalConfig, layered over `base`: a key present in the buffer overrides
	// base, a key absent keeps base's value. Passing the default base (all built-in defaults) parses one file
	// against the defaults; passing an already-parsed config layers a second file on top (userConfigs.json
	// over configs.json). TRUST BOUNDARY: the input is a user-editable file, so this never throws --- a
	// malformed document, a wrong-typed field, or an out-of-range number falls back to base for that field,
	// and numbers are clamped to the ranges the engine and the menu enforce.
	GlobalConfig parseConfigJson(std::string_view bytes, GlobalConfig base = {});

	// Serialize a GlobalConfig back to pretty-printed JSON, mirroring the section layout (smp/solver/wind/
	// validation) and the section tag names. serialize -> parse is an identity for any clamped config.
	std::string serializeConfigJson(const GlobalConfig& config);
}
