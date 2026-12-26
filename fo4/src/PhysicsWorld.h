#pragma once

#include "hdtSkinnedMesh/hdtSkinnedMeshWorld.h"

#include <chrono>
#include <thread>
#include <memory>
#include <tbb/task_arena.h>
#include <condition_variable>
#include <mutex>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace hdt
{
	struct GlobalConfig;
	class Fo4System;
}

namespace FO4SMP
{
	// The Fallout 4 physics world: FSMP's SkinnedMeshWorld plus the per-frame logic of FSMP's
	// SkyrimPhysicsWorld (tick averaging, substep limit, translation offset, disable tags), run on the
	// game's main thread from the frame hook.
	class PhysicsWorld : public hdt::SkinnedMeshWorld
	{
	public:
		// Created on first call (Bullet's task scheduler starts then). Never destroyed: the world
		// outlives the game's own shutdown, so it is left to the process exit.
		static PhysicsWorld* Get();

		// Copies the solver and wind settings into the world (the part of FSMP's applyConfig that
		// touches SkyrimPhysicsWorld).
		void Apply(const hdt::GlobalConfig& a_config);

		// Folder for physics captures (4SMP-capture-N.txt), set with the log's.
		static void SetCaptureDir(const std::filesystem::path& a_dir) { s_captureDir = a_dir; }

		// Steps the world once through 1/60 s (milestone 1's smoke test). Returns milliseconds.
		double SmokeStep();

		// Background stepping (25 December 2026): FinishStep waits for the step launched last frame, if any, and writes
		// its results to the skeletons (main thread, before PlayerPhysics adds or removes systems); Step then reads the
		// new poses and hands the step to the worker thread. WaitIdle blocks until no step is running: anything that
		// changes the world from outside the frame step calls it first (AddSystem, RemoveSystem, Apply and the reports do).
		double FinishStep();
		void WaitIdle();

		// One frame, as FSMP's doUpdate + writeTransform: read bone poses, step, write the simulated bones
		// back. a_seconds is the frame's game time. Returns milliseconds spent (0 when nothing was stepped).
		double Step(float a_seconds);

		void AddSystem(hdt::Fo4System* a_system);
		void RemoveSystem(hdt::Fo4System* a_system);
		[[nodiscard]] std::size_t SystemCount() const noexcept { return m_systems.size(); }

		[[nodiscard]] float TimeTick() const noexcept { return _timeTick; }
		[[nodiscard]] int MaxSubSteps() const noexcept { return _maxSubSteps; }
		[[nodiscard]] int NumIterations() { return getSolverInfo().m_numIterations; }
		[[nodiscard]] float Erp() { return getSolverInfo().m_erp; }

		// Diagnostic: the bone pairs with the most contacts, and the deepest, since the last call ("" if none).
		std::string TakeContactReport();

		// The last step's contacts whose bone pair names one of a_bones: "pair n (deepest d, impulse i); ...".
		std::string StepContactsInvolving(const std::set<std::string>& a_bones) const;
		// "; world: N system(s), ..." since the last call, for the timing line.
		std::string TakeLoadReport();

	private:
		PhysicsWorld();

		btVector3 ApplyTranslationOffset();
		void RestoreTranslationOffset(const btVector3& a_offset);
		void UpdateActiveState();

		// Counts FSMP's contacts before they are solved (they are rebuilt and cleared every substep).
		void solveConstraints(btContactSolverInfo& a_solverInfo) override;

		// Motion limit (11 December 2026): no simulated bone moves faster than kMaxBoneSpeed or spins faster than
		// kMaxBoneSpin in a substep. Bullet's split impulse pushes overlapping bodies apart by moving them directly,
		// outside their velocity, so FSMP's 1e9 velocity clamp never sees that push; this limits the total move.
		void integrateTransforms(btScalar a_timeStep) override;
		void performDiscreteCollisionDetection() override;

		// Where each frame's physics time goes (24 December 2026, for the optimisation work), in ms since the last report.
		struct StepTimes
		{
			double read = 0, collision = 0, solve = 0, integrate = 0, write = 0, total = 0, background = 0;
			std::uint64_t frames = 0, substeps = 0;
		} _times;
		static double MsSince(std::chrono::steady_clock::time_point a_start)
		{
			return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a_start).count();
		}
		static constexpr float kMaxBoneSpeed = 5000.0f;  // game units/s (a sprint is ~600; a vertibird well under this)
		static constexpr float kMaxBoneSpin = 200.0f;    // rad/s
		static constexpr float kSolveRunaway = 10000.0f;  // units/s after a solve: only a broken bone (2x the cap; 50000 let thrashing through)
		std::vector<btTransform> _substepStart;          // m_nonStaticRigidBodies' transforms before the solve
		std::uint32_t _limitedMoves = 0;                 // since the last load report
		std::vector<char> _jointsOn;                     // m_constraints' enabled state before the solve
		bool _brokenBoneNet = true;
		std::uint32_t _bonesCalmed = 0;                  // bones the solve made non-finite or runaway, stopped (since the last report)
		std::uint32_t _jointsRestored = 0;               // joints the solve broke, switched back on (since the last report)
		struct LimitTally
		{
			std::uint32_t speed = 0;
			std::uint32_t push = 0;
			float maxSpeed = 0.0f;
		};
		std::unordered_map<std::string, LimitTally> _limitedBones;  // since the last load report, by bone name
		void NoteLimited(btRigidBody* a_body, bool a_push, float a_speed);
		void ReportNonFinite(btRigidBody* a_body, bool a_push);

		// Physics captures (21 December 2026): when the solve breaks a bone, everything the solver was given for that
		// bone's group (bodies before the solve, joints, contacts, solver settings) is written to a text file, to be
		// replayed outside the game. The first few per session only.
		inline static std::filesystem::path s_captureDir;
		std::vector<std::pair<btVector3, btVector3>> _substepVel;  // m_nonStaticRigidBodies' velocities before the solve
		int _captures = 0;
		static constexpr int kMaxCaptures = 3;
		static constexpr float kCaptureFarFromJoint = 50.0f;  // units: a bone this far from a joint partner before the solve isn't captured
		void WriteCapture(btRigidBody* a_body, const btContactSolverInfo& a_info);

		void ApplyLeash();
		static constexpr float kLeash = 6.0f;          // game units a joint may stretch past its rest length
		static constexpr float kLeashGiveUp = 500.0f;  // past this, an end has exploded: not leashed
		struct LeashRest
		{
			const btRigidBody* a;
			const btRigidBody* b;
			float length;
		};
		std::unordered_map<const btTypedConstraint*, LeashRest> _leashRest;  // each joint's length when first seen
		std::uint32_t _leashed = 0;  // since the last load report

		struct PairStats
		{
			std::uint64_t contacts = 0;
			float deepest = 0.0f;
			float maxImpulse = 0.0f;  // largest impulse the solver applied at one contact point
		};
		std::unordered_map<std::string, PairStats> _pairs;
		std::unordered_map<std::string, PairStats> _stepPairs;  // the last Step only
		void DumpCollisionPlacement(const btVector3& a_offset);
		// Load counters for the timing line (run 54): contact pairs and contacts per substep.
		std::uint64_t _stepManifolds = 0, _stepContacts = 0;
		std::uint64_t _loadSubsteps = 0, _loadManifolds = 0, _loadContacts = 0;
		std::uint64_t _substeps = 0;

		float _timeTick = 1.0f / 60.0f;
		int _maxSubSteps = 4;
		// 26 December 2026 (crowds): below _lowFpsThreshold, at most _lowFpsMaxSubSteps substeps a frame (0: no cap),
		// so a slow frame doesn't make the next step bigger and the frame slower still.
		int _lowFpsMaxSubSteps = 2;
		float _lowFpsThreshold = 30.0f;
		std::uint64_t _lowFpsFrames = 0;
		// The step runs in an arena of this many threads (0 until Apply), leaving the game the rest of the CPU.
		int _threads = 0;
		std::unique_ptr<tbb::task_arena> _arena;

		// The worker thread and its one job.
		bool _background = true;
		std::mutex _jobMutex;
		std::condition_variable _jobCv;
		bool _jobPending = false;  // a step is queued or running
		bool _haveResult = false;  // a finished step waits for FinishStep to write it
		float _jobRemaining = 0, _jobTick = 0;
		btVector3 _jobOffset{ 0, 0, 0 };
		std::thread* _worker = nullptr;  // never destroyed: a joinable std::thread at process exit would call std::terminate
		void WorkerLoop();
		// AddSystem / RemoveSystem: waits for a running step, and drops a finished one's unwritten result (the systems it
		// covered are changing; the next frame steps again from the skeletons).
		void DropPendingResult()
		{
			WaitIdle();
			std::scoped_lock lock(_jobMutex);
			if (_haveResult) {
				_haveResult = false;
				RestoreTranslationOffset(_jobOffset);
			}
		}
		void RunStep(float a_remaining, float a_tick);
		float _accumulatedInterval = 0.0f;
		float _averageInterval = 1.0f / 60.0f;
	};
}
