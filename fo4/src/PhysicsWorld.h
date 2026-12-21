#pragma once

#include "hdtSkinnedMesh/hdtSkinnedMeshWorld.h"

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

		// Steps the world once through 1/60 s (milestone 1's smoke test). Returns milliseconds.
		double SmokeStep();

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
		static constexpr float kMaxBoneSpeed = 5000.0f;  // game units/s (a sprint is ~600; a vertibird well under this)
		static constexpr float kMaxBoneSpin = 200.0f;    // rad/s
		std::vector<btTransform> _substepStart;          // m_nonStaticRigidBodies' transforms before the solve
		std::uint32_t _limitedMoves = 0;                 // since the last load report
		struct LimitTally
		{
			std::uint32_t speed = 0;
			std::uint32_t push = 0;
			float maxSpeed = 0.0f;
		};
		std::unordered_map<std::string, LimitTally> _limitedBones;  // since the last load report, by bone name
		void NoteLimited(btRigidBody* a_body, bool a_push, float a_speed);
		void ReportNonFinite(btRigidBody* a_body, bool a_push, const std::string& a_why = {});
		bool WillReport(const btRigidBody* a_body) const;
		std::unordered_set<std::string> _reportedBones;  // runaway reports: once per bone name, up to 200

		void ApplyLeash();

		void RecoverBrokenJoints();
		static constexpr float kRunawaySpeed = 50000.0f;  // units/s: 10x the motion limit; no bone gets near it
		static constexpr float kRunawaySpin = 2000.0f;    // rad/s
		static constexpr float kJointSlack = 6.0f;        // units past its joint's own linear limits a bone may sit (as the leash)
		static constexpr float kJointTurn = 0.35f;        // radians (20 degrees) past its joint's own angular limits
		std::vector<bool> _jointsOn;           // m_constraints' enabled state going into the solve
		std::uint32_t _jointsRecovered = 0;    // since the last load report
		std::uint32_t _bonesRestored = 0;
		std::uint32_t _bonesClamped = 0;
		static constexpr float kLeash = 6.0f;          // game units a joint may stretch past its rest length
		static constexpr float kLeashGiveUp = 500.0f;  // past this, an end has exploded: not leashed
		struct LeashRest
		{
			const btRigidBody* a;
			const btRigidBody* b;
			float length;
		};
		std::unordered_map<const btTypedConstraint*, LeashRest> _leashRest;
		struct RestPose
		{
			const btRigidBody* body;
			const btRigidBody* partner;
			btTransform offset;
		};
		std::unordered_map<const btTypedConstraint*, RestPose> _restPose;  // each bone's pose on its parent when first seen  // each joint's length when first seen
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
		float _accumulatedInterval = 0.0f;
		float _averageInterval = 1.0f / 60.0f;
	};
}
