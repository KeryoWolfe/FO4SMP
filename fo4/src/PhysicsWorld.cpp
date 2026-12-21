#include "PhysicsWorld.h"

#include "hdtSkinnedMesh/hdtGeneric6DofConstraint.h"
#include "hdtSkinnedMesh/hdtSkinnedMeshAlgorithm.h"

#include "hdtSkinnedMesh/hdtDispatcher.h"

#include "GlobalConfig.h"
#include "game/Fo4ConvertNi.h"
#include "game/Fo4Settings.h"
#include "game/Fo4System.h"
#include "hdtSkinnedMesh/hdtSkinnedMeshBone.h"

namespace FO4SMP
{
	// FSMP's SkyrimPhysicsWorld constructor (src/hdtSkyrimPhysicsWorld.cpp): gravity in game units and the
	// solver settings FSMP's XMLs are tuned for. Without them Bullet keeps its defaults (gravity along -Y,
	// warm starting, no split impulse, friction 1), and collisions fling simulated bones.
	PhysicsWorld::PhysicsWorld()
	{
		gDisableDeactivation = true;
		setGravity(btVector3(0, 0, -9.8f * hdt::scaleSkyrim));

		auto& solver = getSolverInfo();
		solver.m_friction = 0;
		solver.m_splitImpulse = true;
		solver.m_splitImpulsePenetrationThreshold = -0.01f;
		solver.m_erp2 = 0.15f;
		solver.m_globalCfm = 0.001f;
		solver.m_restitutionVelocityThreshold = 0.2f;
		solver.m_solverMode = SOLVER_SIMD;
		solver.m_leastSquaresResidualThreshold = 0.0001f;

		// Soft contacts between simulated and animated bones (17 December 2026; see SkinnedMeshAlgorithm). 20 rad/s
		// (about 3 Hz), critically damped: a bone resting on an animated body part under gravity sinks about
		// 686 / 20^2 = 1.7 units into it, and one squeezed by an animated arm settles into the squeeze.
		hdt::SkinnedMeshAlgorithm::softContactFrequency = 20.0f;
		// The floor square (VirtualGround, on Root) leaves bones already under it alone (17 December 2026).
		hdt::SkinnedMeshAlgorithm::groundBoneName = "Root";
	}

	void PhysicsWorld::solveConstraints(btContactSolverInfo& a_solverInfo)
	{
		++_substeps;
		_loadSubsteps += 1;
		_loadManifolds += _stepManifolds;
		_loadContacts += _stepContacts;
		_stepManifolds = _stepContacts = 0;
		_substepStart.clear();
		if (!m_collisionObjects.size()) {
			return;
		}
		// SkinnedMeshWorld::solveConstraints, inlined so the contacts can be read after the solve (it clears the
		// manifolds at its end; run 34's snapshots read them after that and found none).
		for (int i = 0; i < m_constraints.size(); i++) {
			btTypedConstraint* constraint = m_constraints[i];
			if (constraint->isEnabled() && constraint->getRigidBodyA().isStaticOrKinematicObject() &&
				constraint->getRigidBodyB().isStaticOrKinematicObject()) {
				constraint->setEnabled(false);
			}
		}
		// Which joints are on going into the solve (see RecoverBrokenJoints).
		_jointsOn.resize(m_constraints.size());
		for (int i = 0; i < m_constraints.size(); ++i) {
			_jointsOn[i] = m_constraints[i]->isEnabled();
		}
		// Before the solve: split impulse moves bodies during it (see integrateTransforms).
		_substepStart.resize(m_nonStaticRigidBodies.size());
		for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i) {
			_substepStart[i] = m_nonStaticRigidBodies[i]->getWorldTransform();
		}
		btDiscreteDynamicsWorldMt::solveConstraints(a_solverInfo);
		// After solving, so each point's applied impulse is known. With split impulse (above), Bullet corrects overlap
		// with a separate push it doesn't write back, so this is the velocity impulse only: near 0 for a slow overlap
		// (20 November 2026: a hand resting in a breast showed 0.00 while exploding it every frame). Run 54: building a name per contact pair every
		// substep (strings and map inserts) cost real time with crowds of NPCs in contact, so the per-pair record
		// (contact reports, explosion snapshots) is kept only with the verbose log; otherwise just counted.
		auto* dispatcher = getCollisionWorld()->getDispatcher();
		const bool record = logger::Verbose();
		for (int i = 0; i < dispatcher->getNumManifolds(); ++i) {
			auto* manifold = dispatcher->getManifoldByIndexInternal(i);
			if (!manifold->getNumContacts()) {
				continue;
			}
			++_stepManifolds;
			_stepContacts += manifold->getNumContacts();
			if (!record) {
				continue;
			}
			auto name = [](const btCollisionObject* a_object) -> std::string {
				auto* bone = a_object ? static_cast<hdt::SkinnedMeshBone*>(a_object->getUserPointer()) : nullptr;
				return bone ? std::string{ bone->m_name.c_str() } + (a_object->isStaticOrKinematicObject() ? "(k)" : "") : "?";
			};
			auto a = name(manifold->getBody0()), b = name(manifold->getBody1());
			if (b < a) {
				std::swap(a, b);
			}
			const auto key = a + " / " + b;
			auto& stats = _pairs[key];
			auto& step = _stepPairs[key];
			for (int c = 0; c < manifold->getNumContacts(); ++c) {
				const auto& point = manifold->getContactPoint(c);
				++stats.contacts;
				++step.contacts;
				stats.deepest = std::min(stats.deepest, point.getDistance());
				step.deepest = std::min(step.deepest, point.getDistance());
				stats.maxImpulse = std::max(stats.maxImpulse, point.getAppliedImpulse());
				step.maxImpulse = std::max(step.maxImpulse, point.getAppliedImpulse());
			}
		}
		// As SkinnedMeshWorld: the HDT manifolds are recreated every substep; clear them to prevent stale data.
		static_cast<hdt::CollisionDispatcher*>(m_dispatcher1)->clearAllManifold();
	}

	// 17 December 2026: Bullet switches a joint off when its impulse reaches the breaking threshold, infinite by default,
	// so a joint whose impulse came out infinite (the solver running away) is switched off for good: its bone hung from
	// nothing, fell or drifted until the explosion check reset the whole body (owner's log: joints "OFF" at impulse
	// 3.4e38 on penis and breast chains). Such a joint is switched back on, and its simulated bones, with any bone whose
	// velocity or pose came out non-finite, go back to where they were before the solve with no velocity: the bone
	// holds still for one substep instead of flying off and snapping back.
	void PhysicsWorld::RecoverBrokenJoints()
	{
		if (_substepStart.size() != static_cast<std::size_t>(m_nonStaticRigidBodies.size())) {
			return;
		}
		std::unordered_set<const btRigidBody*> broken;
		if (_jointsOn.size() == static_cast<std::size_t>(m_constraints.size())) {
			for (int i = 0; i < m_constraints.size(); ++i) {
				auto* c = m_constraints[i];
				if (_jointsOn[i] && !c->isEnabled()) {
					c->setEnabled(true);
					++_jointsRecovered;
					broken.insert(&c->getRigidBodyA());
					broken.insert(&c->getRigidBodyB());
				}
			}
		}

		// Each simulated bone's parent joint, found from the anchor outward: a joint to an animated partner, or along a chain
		// to a partner already placed. History (17-20 December 2026): putting a runaway back where it started the solve
		// locked bones far from their anchor; a home 100 units wide let breast flicks through; a fixed 8 units / 70 degrees
		// snapped bones exactly onto the joint's rest pose, so a penis falling away and snapped back every substep
		// "helicoptered" up and down, and breasts still flopped well past TWB's limits (0.2 units, 0.1 rad). Now each bone, in
		// that order, may be off where its parent joint puts it (given the parent's pose this substep) by that joint's own
		// limits plus kJointSlack units and kJointTurn radians; past that it is clamped to the edge, loses its velocity
		// outward and its spin. Only a non-finite or runaway-speed bone is put exactly on the joint with no velocity.
		struct Parent
		{
			btRigidBody* body;
			const btRigidBody* partner;
			const btTypedConstraint* joint;
			btTransform offset;  // body = partner * offset at rest: the pose first seen (the joint frames don't match it)
			float reach;         // the joint's own linear limits: farthest it lets the bone sit from the rest pose
			float turn;          // the joint's own angular limits: most it lets the bone turn
		};
		auto jointRange = [](btGeneric6DofSpring2Constraint* a_joint, float& a_reach, float& a_turn) {
			btVector3 lo, hi;
			a_joint->getLinearLowerLimit(lo);
			a_joint->getLinearUpperLimit(hi);
			btVector3 extent;
			for (int k = 0; k < 3; ++k) {
				extent[k] = lo[k] > hi[k] ? 100.0f : std::max(std::abs(lo[k]), std::abs(hi[k]));  // lower > upper: free
			}
			a_reach = std::min(extent.length(), 100.0f);
			a_joint->getAngularLowerLimit(lo);
			a_joint->getAngularUpperLimit(hi);
			for (int k = 0; k < 3; ++k) {
				extent[k] = lo[k] > hi[k] ? SIMD_PI : std::max(std::abs(lo[k]), std::abs(hi[k]));
			}
			a_turn = std::min(extent.length(), SIMD_PI);
		};
		std::vector<Parent> order;
		std::unordered_set<const btRigidBody*> placed;
		for (int pass = 0; pass < 8; ++pass) {
			bool added = false;
			for (int i = 0; i < m_constraints.size(); ++i) {
				auto* joint = dynamic_cast<btGeneric6DofSpring2Constraint*>(m_constraints[i]);
				if (!joint || !joint->isEnabled()) {
					continue;
				}
				auto& a = joint->getRigidBodyA();
				auto& b = joint->getRigidBodyB();
				auto anchored = [&](const btRigidBody& a_rb) { return a_rb.isStaticOrKinematicObject() || placed.contains(&a_rb); };
				float reach = 0.0f, turn = 0.0f;
				if (!a.isStaticOrKinematicObject() && !placed.contains(&a) && anchored(b)) {
					jointRange(joint, reach, turn);
					order.push_back({ &a, &b, joint, btTransform::getIdentity(), reach, turn });
					placed.insert(&a);
					added = true;
				} else if (!b.isStaticOrKinematicObject() && !placed.contains(&b) && anchored(a)) {
					jointRange(joint, reach, turn);
					order.push_back({ &b, &a, joint, btTransform::getIdentity(), reach, turn });
					placed.insert(&b);
					added = true;
				}
			}
			if (!added) {
				break;
			}
		}

		auto finite = [](const btVector3& v) { return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z()); };
		auto valid = [&](const btTransform& t) {
			const auto& m = t.getBasis();
			return finite(t.getOrigin()) && finite(m[0]) && finite(m[1]) && finite(m[2]);
		};
		auto put = [&](btRigidBody* a_body, const btTransform& a_to) {
			a_body->setWorldTransform(a_to);
			a_body->setInterpolationWorldTransform(a_to);
			a_body->setLinearVelocity(btVector3(0, 0, 0));
			a_body->setAngularVelocity(btVector3(0, 0, 0));
		};
		auto runawayMotion = [&](const btRigidBody* a_body) {
			return !finite(a_body->getLinearVelocity()) || !finite(a_body->getAngularVelocity()) ||
				a_body->getLinearVelocity().length2() > kRunawaySpeed * kRunawaySpeed ||
				a_body->getAngularVelocity().length2() > kRunawaySpin * kRunawaySpin;
		};

		// Rest offsets: each bone's pose relative to its parent the first time the pair is seen (bones are created at the
		// skeleton's pose). 20 December 2026: offsets from the joint frames were wrong by up to 164 degrees for lips, anus
		// and breast bones at rest, so clamping to them twisted bones and swung their chains into long blades.
		{
			std::unordered_map<const btTypedConstraint*, RestPose> seen;
			for (auto& p : order) {
				const auto known = _restPose.find(p.joint);
				if (known != _restPose.end() && known->second.body == p.body && known->second.partner == p.partner) {
					p.offset = known->second.offset;
				} else if (valid(p.partner->getWorldTransform()) && valid(p.body->getWorldTransform()) && !runawayMotion(p.body)) {
					p.offset = p.partner->getWorldTransform().inverse() * p.body->getWorldTransform();
				} else {
					p.body = nullptr;  // no sane pose to learn from yet: not checked this substep
					continue;
				}
				seen.emplace(p.joint, RestPose{ p.body, p.partner, p.offset });
			}
			_restPose.swap(seen);  // joints gone since are dropped
		}

		for (const auto& p : order) {
			if (!p.body) {
				continue;
			}
			const btTransform& partner = p.partner->getWorldTransform();
			if (!valid(partner)) {
				continue;
			}
			const btTransform expected = partner * p.offset;
			btTransform t = p.body->getWorldTransform();
			if (!valid(t) || runawayMotion(p.body)) {
				ReportNonFinite(p.body, false, "runaway speed or non-finite");  // before the velocity is cleared
				++_bonesRestored;
				put(p.body, expected);
				continue;
			}
			if (broken.contains(p.body)) {
				put(p.body, expected);
				continue;
			}
			// Turned: angle of the rotation from the rest pose to the bone's, shortest way round.
			btQuaternion from = expected.getRotation();
			btQuaternion to = t.getRotation();
			if (from.dot(to) < 0.0f) {
				to = -to;
			}
			const btQuaternion rel = from.inverse() * to;
			const float angle = 2.0f * std::acos(std::min(1.0f, std::abs(rel.getW()) / std::max(rel.length(), 1e-6f)));
			const btVector3 off = t.getOrigin() - expected.getOrigin();
			const float distance = off.length();
			const float maxDistance = p.reach + kJointSlack;
			const float maxAngle = std::min(p.turn + kJointTurn, SIMD_PI);
			const bool tooFar = distance > maxDistance;
			const bool turned = angle > maxAngle;
			if (!tooFar && !turned) {
				continue;
			}
			if (WillReport(p.body)) ReportNonFinite(p.body, false, std::format("{} from its joint's rest pose: {:.1f} units (allowed {:.1f}), {:.0f} degrees (allowed {:.0f})",
				tooFar && turned ? "far and turned" : tooFar ? "far" : "turned", distance, maxDistance, angle * SIMD_DEGS_PER_RAD,
				maxAngle * SIMD_DEGS_PER_RAD));
			++_bonesClamped;
			if (tooFar) {
				const btVector3 dir = off / distance;
				t.setOrigin(expected.getOrigin() + dir * maxDistance);
				auto v = p.body->getLinearVelocity();
				const float outward = v.dot(dir);
				if (outward > 0.0f) {
					p.body->setLinearVelocity(v - dir * outward);
				}
			}
			if (turned) {
				t.setRotation(from.slerp(to, maxAngle / angle));
				p.body->setAngularVelocity(btVector3(0, 0, 0));
			}
			p.body->setWorldTransform(t);
			p.body->setInterpolationWorldTransform(t);
		}

		// Bones with no joint to place them from: only the non-finite or runaway-motion test, and back to the solve's start.
		for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i) {
			auto* body = m_nonStaticRigidBodies[i];
			if (body->isStaticOrKinematicObject() || placed.contains(body)) {
				continue;
			}
			const bool bad = !valid(body->getWorldTransform()) || runawayMotion(body);
			if (!bad && !broken.contains(body)) {
				continue;
			}
			if (bad) {
				ReportNonFinite(body, false, "runaway speed or non-finite, no joint");
				++_bonesRestored;
			}
			put(body, _substepStart[i]);
		}
	}

	void PhysicsWorld::integrateTransforms(btScalar a_timeStep)
	{
		RecoverBrokenJoints();

		// Velocities first: a non-finite one is zeroed (FSMP's clamp lets NaN through), a fast one is scaled down.
		for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i) {
			auto* body = m_nonStaticRigidBodies[i];
			if (body->isStaticOrKinematicObject()) {
				continue;  // animated: its velocity is the animation's
			}
			auto lv = body->getLinearVelocity();
			auto av = body->getAngularVelocity();
			bool changed = false;
			const float speed = lv.length();
			if (!std::isfinite(speed)) {
				lv.setZero();
				changed = true;
			} else if (speed > kMaxBoneSpeed) {
				lv *= kMaxBoneSpeed / speed;
				changed = true;
			}
			const float spin = av.length();
			if (!std::isfinite(spin)) {
				av.setZero();
				changed = true;
			} else if (spin > kMaxBoneSpin) {
				av *= kMaxBoneSpin / spin;
				changed = true;
			}
			if (changed) {
				NoteLimited(body, false, std::isfinite(speed) && std::isfinite(spin) ? speed : -1.0f);  // before, so a report sees it
				body->setLinearVelocity(lv);
				body->setAngularVelocity(av);
				++_limitedMoves;
			}
		}

		hdt::SkinnedMeshWorld::integrateTransforms(a_timeStep);

		// Then the whole move of the substep (the solver's overlap push plus the integrated velocity), against the
		// pose before the solve: no farther than kMaxBoneSpeed allows; a non-finite pose goes back to where it was.
		if (_substepStart.size() != static_cast<std::size_t>(m_nonStaticRigidBodies.size())) {
			return;
		}
		const float maxMove = kMaxBoneSpeed * a_timeStep;
		for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i) {
			auto* body = m_nonStaticRigidBodies[i];
			if (body->isStaticOrKinematicObject()) {
				continue;
			}
			const auto& start = _substepStart[i];
			auto t = body->getWorldTransform();
			const auto& b = t.getBasis();
			const btVector3 move = t.getOrigin() - start.getOrigin();
			const float distance = move.length();
			bool finite = std::isfinite(distance);
			for (int r = 0; r < 3 && finite; ++r) {
				finite = std::isfinite(b[r][0]) && std::isfinite(b[r][1]) && std::isfinite(b[r][2]);
			}
			if (!finite) {
				t = start;
				body->setLinearVelocity(btVector3(0, 0, 0));
				body->setAngularVelocity(btVector3(0, 0, 0));
			} else if (distance > maxMove) {
				t.setOrigin(start.getOrigin() + move * (maxMove / distance));
			} else {
				continue;
			}
			body->setWorldTransform(t);
			body->setInterpolationWorldTransform(t);
			++_limitedMoves;
			NoteLimited(body, true, finite ? distance / a_timeStep : -1.0f);
		}

		ApplyLeash();
	}

	// Leash (17 December 2026): no joint stretches more than kLeash units past the distance its two bones had when it was
	// first seen (built, at rest). The joints themselves allow a fraction of a unit (TWB's linear limits are 0.05-0.2),
	// so anything past that is the solver failing. Seen in a 4Stim scene: a breast bone pinched between the partner's
	// arm and chest, both animated, was thrown out and reset every few frames; the skin flicked out as a long sheet in a
	// new direction each time (owner's video, 17 Dec). The simulated end is pulled back onto the leash (both halfway if
	// both are simulated) and loses its velocity away from the other.
	void PhysicsWorld::ApplyLeash()
	{
		std::unordered_map<const btTypedConstraint*, LeashRest> seen;
		seen.reserve(m_constraints.size());
		for (int i = 0; i < m_constraints.size(); ++i) {
			const auto* c = m_constraints[i];
			auto& a = const_cast<btRigidBody&>(c->getRigidBodyA());
			auto& b = const_cast<btRigidBody&>(c->getRigidBodyB());
			const bool aFree = !a.isStaticOrKinematicObject();
			const bool bFree = !b.isStaticOrKinematicObject();
			const btVector3 d = a.getWorldTransform().getOrigin() - b.getWorldTransform().getOrigin();
			const float length = d.length();
			const auto known = _leashRest.find(c);
			const bool same = known != _leashRest.end() && known->second.a == &a && known->second.b == &b;  // not a reused address
			const float rest = same ? known->second.length : length;
			seen.emplace(c, LeashRest{ &a, &b, rest });
			// Past kLeashGiveUp the other end has blown up (17 December 2026: a breast bone was pulled out to 1e21 units
			// after its partner): leave it to the explosion check, which resets the system.
			if (!c->isEnabled() || (!aFree && !bFree) || !std::isfinite(length) || length <= rest + kLeash || length <= 0.0f ||
				length > rest + kLeashGiveUp) {
				continue;
			}
			const btVector3 dir = d / length;  // from B to A
			const float excess = length - (rest + kLeash);
			auto pull = [&](btRigidBody& a_body, const btVector3& a_away, float a_share) {
				auto t = a_body.getWorldTransform();
				t.setOrigin(t.getOrigin() - a_away * (excess * a_share));
				a_body.setWorldTransform(t);
				a_body.setInterpolationWorldTransform(t);
				auto v = a_body.getLinearVelocity();
				const float outward = v.dot(a_away);
				if (outward > 0.0f) {
					a_body.setLinearVelocity(v - a_away * outward);
				}
			};
			const float share = aFree && bFree ? 0.5f : 1.0f;
			if (aFree) {
				pull(a, dir, share);
			}
			if (bFree) {
				pull(b, -dir, share);
			}
			++_leashed;
		}
		_leashRest.swap(seen);  // joints gone since are dropped; new ones keep the length they were first seen at
	}

	// Diagnostic (12 December 2026): which bones the motion limit catches, and how. "speed" is the bone's own velocity
	// (from joints and contact impulses); "push" is a substep move beyond it, i.e. the solver's overlap push.
	void PhysicsWorld::NoteLimited(btRigidBody* a_body, bool a_push, float a_speed)
	{
		auto* bone = static_cast<hdt::SkinnedMeshBone*>(a_body->getUserPointer());
		if (a_speed < 0.0f) {
			ReportNonFinite(a_body, a_push);
		}
		auto& tally = _limitedBones[bone ? std::string(bone->m_name.c_str()) : std::string("?")];
		++(a_push ? tally.push : tally.speed);
		tally.maxSpeed = a_speed < 0.0f ? std::numeric_limits<float>::infinity() : std::max(tally.maxSpeed, a_speed);
	}

	// Diagnostic (16 December 2026): a non-finite velocity can only come from a division by (near) zero in the solver, so
	// one joint or body is degenerate. The first times it happens (up to 40 per session), log the body and every joint it
	// is in: the other body, whether it is animated, both bodies' inverse mass and inertia, and the joint's impulse.
	bool PhysicsWorld::WillReport(const btRigidBody* a_body) const
	{
		auto* b = a_body ? static_cast<hdt::SkinnedMeshBone*>(a_body->getUserPointer()) : nullptr;
		return _reportedBones.size() < 200 && !_reportedBones.contains(b ? std::string(b->m_name.c_str()) : std::string("?"));
	}

	void PhysicsWorld::ReportNonFinite(btRigidBody* a_body, bool a_push, const std::string& a_why)
	{
		auto name = [](const btRigidBody* a_rb) {
			auto* b = a_rb ? static_cast<hdt::SkinnedMeshBone*>(a_rb->getUserPointer()) : nullptr;
			return b ? std::string(b->m_name.c_str()) : std::string("?");
		};
		// Once per bone name, so a scene late in a session still gets its reports (17 December 2026: a session-wide cap
		// of 40 was spent before the scene started).
		if (!WillReport(a_body)) {
			return;
		}
		_reportedBones.insert(name(a_body));
		auto state = [&](const btRigidBody* a_rb) {
			const auto& ii = a_rb->getInvInertiaDiagLocal();
			const auto& o = a_rb->getWorldTransform().getOrigin();
			const auto& v = a_rb->getLinearVelocity();
			return std::format("{}{} inv mass {:g}, inv inertia ({:g}, {:g}, {:g}), at ({:.1f}, {:.1f}, {:.1f}), speed {:g}", name(a_rb),
				a_rb->isStaticOrKinematicObject() ? "(k)" : "", a_rb->getInvMass(), ii.x(), ii.y(), ii.z(), o.x(), o.y(), o.z(), v.length());
		};
		std::string joints;
		int count = 0;
		for (int i = 0; i < m_constraints.size(); ++i) {
			const auto* c = m_constraints[i];
			const bool a = &c->getRigidBodyA() == a_body;
			if (!a && &c->getRigidBodyB() != a_body) {
				continue;
			}
			const auto& other = a ? c->getRigidBodyB() : c->getRigidBodyA();
			joints += std::format(" [joint type {} {}, impulse {:g}, other: {}]", static_cast<int>(c->getConstraintType()),
				c->isEnabled() ? "on" : "OFF", c->getAppliedImpulse(), state(&other));
			++count;
		}
		logger::warn("Runaway bone ({}{}) {}; {} joint(s):{}", a_push ? "move" : "velocity", a_why.empty() ? std::string() : ": " + a_why,
			state(a_body), count, joints);
	}

	std::string PhysicsWorld::TakeLoadReport()
	{
		const auto steps = std::max<std::uint64_t>(_loadSubsteps, 1);
		auto out = std::format("; world: {} system(s), {} collision object(s), {:.0f} contact pair(s) and {:.0f} contact(s) a substep",
			m_systems.size(), m_collisionObjects.size(), double(_loadManifolds) / steps, double(_loadContacts) / steps);
		if (_limitedMoves) {
			out += std::format("; {} simulated bone move(s) slowed to the limit", _limitedMoves);
			std::vector<std::pair<std::string, LimitTally>> top(_limitedBones.begin(), _limitedBones.end());
			std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second.speed + a.second.push > b.second.speed + b.second.push; });
			out += ", most:";
			for (std::size_t i = 0; i < top.size() && i < 6; ++i) {
				out += std::format(" {} {} (speed {}, push {}, fastest {:.0f} units/s);", top[i].first, top[i].second.speed + top[i].second.push,
					top[i].second.speed, top[i].second.push, top[i].second.maxSpeed);
			}
		}
		_limitedBones.clear();
		if (_leashed) {
			out += std::format("; {} joint(s) pulled back onto the leash", _leashed);
		}
		if (_jointsRecovered || _bonesRestored || _bonesClamped) {
			out += std::format("; {} broken joint(s) switched back on, {} runaway bone(s) put back on their joint, {} bone(s) held at their joint's limit",
				_jointsRecovered, _bonesRestored, _bonesClamped);
		}
		_leashed = 0;
		_jointsRecovered = 0;
		_bonesRestored = 0;
		_bonesClamped = 0;
		_loadSubsteps = _loadManifolds = _loadContacts = 0;
		_limitedMoves = 0;
		return out;
	}

	std::string PhysicsWorld::StepContactsInvolving(const std::set<std::string>& a_bones) const
	{
		if (!logger::Verbose()) {
			return " (contacts recorded with the verbose log only)";
		}
		std::vector<std::pair<std::string, PairStats>> found;
		for (const auto& [key, stats] : _stepPairs) {
			for (const auto& bone : a_bones) {
				if (key.find(bone) != std::string::npos) {
					found.push_back({ key, stats });
					break;
				}
			}
		}
		std::ranges::sort(found, [](const auto& x, const auto& y) { return x.second.maxImpulse > y.second.maxImpulse; });
		std::string out;
		for (std::size_t i = 0; i < found.size() && i < 8; ++i) {
			out += std::format(" {} {} (deepest {:.2f}, velocity impulse {:.2f}; overlap push not counted);", found[i].first, found[i].second.contacts, found[i].second.deepest, found[i].second.maxImpulse);
		}
		return out.empty() ? std::string{ " none" } : out;
	}

	std::string PhysicsWorld::TakeContactReport()
	{
		if (_pairs.empty()) {
			_substeps = 0;
			return {};
		}
		std::vector<std::pair<std::string, PairStats>> sorted(_pairs.begin(), _pairs.end());
		std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.contacts > b.second.contacts; });
		std::uint64_t total = 0;
		for (const auto& p : sorted) {
			total += p.second.contacts;
		}
		std::string report = std::format("{} contacts in {} substeps; most:", total, _substeps);
		for (std::size_t i = 0; i < sorted.size() && i < 6; ++i) {
			report += std::format(" {} {} (deepest {:.1f}, max velocity impulse {:.2f});", sorted[i].first, sorted[i].second.contacts, sorted[i].second.deepest, sorted[i].second.maxImpulse);
		}
		std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.deepest < b.second.deepest; });
		report += " deepest:";
		for (std::size_t i = 0; i < sorted.size() && i < 3; ++i) {
			report += std::format(" {} {:.1f};", sorted[i].first, sorted[i].second.deepest);
		}
		_pairs.clear();
		_substeps = 0;
		return report;
	}

	PhysicsWorld* PhysicsWorld::Get()
	{
		static PhysicsWorld* world = new PhysicsWorld();
		return world;
	}

	void PhysicsWorld::Apply(const hdt::GlobalConfig& a_config)
	{
		// As FSMP's applyConfig (config.cpp) does for SkyrimPhysicsWorld.
		_timeTick = 1.0f / static_cast<float>(std::max(1, a_config.minFps));
		_maxSubSteps = std::max(1, a_config.maxSubSteps);
		getSolverInfo().m_numIterations = a_config.numIterations;
		getSolverInfo().m_erp = a_config.erp;
		m_enableWind = a_config.windEnabled;
		hdt::fo4::ApplySettings(a_config);
	}

	double PhysicsWorld::SmokeStep()
	{
		const auto start = std::chrono::steady_clock::now();
		stepSimulation(1.0f / 60.0f, _maxSubSteps, _timeTick);
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	}

	double PhysicsWorld::Step(float a_seconds)
	{
		// FSMP's SkyrimPhysicsWorld::doUpdate / doUpdate2ndStep, on this thread (FSMP runs the second
		// half on a task; here the whole frame is done before returning so the writes land this frame).
		_MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);

		_accumulatedInterval += a_seconds;
		_averageInterval += (a_seconds - _averageInterval) * 0.125f;

		if (m_systems.empty()) {
			_accumulatedInterval = 0.0f;
			return 0.0;
		}

		const float tick = std::min(_averageInterval, _timeTick);
		if (_accumulatedInterval * 2.0f <= tick) {
			return 0.0;
		}
		const float remainingTimeStep = std::min(_accumulatedInterval, tick * static_cast<float>(_maxSubSteps));

		const auto start = std::chrono::steady_clock::now();

		_stepPairs.clear();
		readTransform(remainingTimeStep);
		UpdateActiveState();
		const auto offset = ApplyTranslationOffset();
		stepSimulation(remainingTimeStep, 0, tick);
		if (logger::Verbose()) {
			DumpCollisionPlacement(offset);
		}
		RestoreTranslationOffset(offset);
		_accumulatedInterval = 0.0f;
		writeTransform();

		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	}

	// Diagnostic (verbose log, 5 December 2026): once per system, where each collision body's vertices are relative
	// to its actor (x right, y forward, z up, from the skeleton root), after the first step. TWB's breasts and A-Body's
	// penis touched a Root-weighted body (VirtualGround, the floor square) every substep; this shows which is misplaced.
	void PhysicsWorld::DumpCollisionPlacement(const btVector3& a_offset)
	{
		static std::unordered_set<const void*> s_dumped;
		static int s_count = 0;
		for (int i = 0; i < m_systems.size() && s_count < 40; ++i) {
			auto* system = dynamic_cast<hdt::Fo4System*>(m_systems[i].get());
			if (!system || !system->m_skeleton || !s_dumped.insert(system).second) {
				continue;
			}
			++s_count;
			const auto& w = system->m_skeleton->world;
			const btVector3 root = hdt::convertNi(w.translate) - a_offset;
			const btMatrix3x3 basis(hdt::convertNi(w.rotate));
			logger::info("Placement: skeleton '{}' at ({:.1f}, {:.1f}, {:.1f}); bodies relative to it (x right, y forward, z up):",
				system->m_skeleton->name.c_str(), w.translate.x, w.translate.y, w.translate.z);
			for (const auto& body : system->meshes()) {
				if (!body || body->m_vpos.empty()) {
					continue;
				}
				btVector3 lo(1e9f, 1e9f, 1e9f), hi(-1e9f, -1e9f, -1e9f);
				for (const auto& v : body->m_vpos) {
					const btVector3 local = basis.transpose() * (v.pos() - root);
					lo.setMin(local);
					hi.setMax(local);
				}
				logger::info("  body {} ({} vertices): x {:.1f}..{:.1f}, y {:.1f}..{:.1f}, z {:.1f}..{:.1f}", body->m_name.c_str(), body->m_vpos.size(),
					lo.x(), hi.x(), lo.y(), hi.y(), lo.z(), hi.z());
				if (body->m_vpos.size() <= 8) {
					for (std::size_t k = 0; k < body->m_vpos.size(); ++k) {
						const btVector3 local = basis.transpose() * (body->m_vpos[k].pos() - root);
						std::string bones;
						const auto& vert = body->m_vertices[k];
						for (int b = 0; b < 4; ++b) {
							if (vert.m_weight[b] > 0.0f && vert.getBoneIdx(b) < body->m_skinnedBones.size()) {
								bones += std::format(" {}={:.2f}", body->m_skinnedBones[vert.getBoneIdx(b)].ptr->m_name.c_str(), vert.m_weight[b]);
							}
						}
						logger::info("    vertex {}: ({:.1f}, {:.1f}, {:.1f}){}", k, local.x(), local.y(), local.z(), bones);
					}
				}
			}
		}
	}

	void PhysicsWorld::AddSystem(hdt::Fo4System* a_system)
	{
		a_system->m_initialized = false;
		addSkinnedMeshSystem(a_system);
	}

	void PhysicsWorld::RemoveSystem(hdt::Fo4System* a_system)
	{
		removeSkinnedMeshSystem(a_system);
	}

	// FSMP: moves the simulation near the origin before stepping, for float precision far from it.
	btVector3 PhysicsWorld::ApplyTranslationOffset()
	{
		btVector3 center;
		center.setZero();
		int count = 0;
		for (int i = 0; i < m_collisionObjects.size(); ++i) {
			if (auto* rig = btRigidBody::upcast(m_collisionObjects[i])) {
				center += rig->getWorldTransform().getOrigin();
				++count;
			}
		}
		if (count > 0) {
			center /= static_cast<btScalar>(count);
			for (int i = 0; i < m_collisionObjects.size(); ++i) {
				if (auto* rig = btRigidBody::upcast(m_collisionObjects[i])) {
					rig->getWorldTransform().getOrigin() -= center;
				}
			}
		}
		return center;
	}

	void PhysicsWorld::RestoreTranslationOffset(const btVector3& a_offset)
	{
		for (int i = 0; i < m_collisionObjects.size(); ++i) {
			if (auto* rig = btRigidBody::upcast(m_collisionObjects[i])) {
				rig->getWorldTransform().getOrigin() += a_offset;
			}
		}
	}

	// FSMP: per skeleton, a body with a disable tag is off when another body carries that tag; among bodies
	// sharing a disable tag, only the highest priority stays on.
	void PhysicsWorld::UpdateActiveState()
	{
		struct Group
		{
			std::unordered_set<RE::BSFixedString> tags;
			std::unordered_map<RE::BSFixedString, std::vector<hdt::Fo4Body*>> list;
		};

		std::unordered_map<RE::NiNode*, Group> maps;

		RE::BSFixedString invalidString;
		for (auto& i : m_systems) {
			auto* system = static_cast<hdt::Fo4System*>(i.get());
			auto& map = maps[system->m_skeleton.get()];
			for (auto& j : system->meshes()) {
				auto* shape = static_cast<hdt::Fo4Body*>(j.get());
				if (!shape) {
					continue;
				}
				if (shape->m_disableTag == invalidString) {
					for (auto& k : shape->m_tags) {
						map.tags.insert(k);
					}
				} else {
					map.list[shape->m_disableTag].push_back(shape);
				}
			}
		}

		for (auto& i : maps) {
			for (auto& j : i.second.list) {
				if (i.second.tags.contains(j.first)) {
					for (auto* k : j.second) {
						k->m_disabled = true;
					}
				} else if (!j.second.empty()) {
					std::sort(j.second.begin(), j.second.end(), [](hdt::Fo4Body* a, hdt::Fo4Body* b) {
						if (a->m_disablePriority != b->m_disablePriority) {
							return a->m_disablePriority > b->m_disablePriority;
						}
						return a < b;
					});
					for (auto* k : j.second) {
						k->m_disabled = true;
					}
					j.second[0]->m_disabled = false;
				}
			}
		}
	}
}
