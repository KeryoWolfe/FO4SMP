#include "PhysicsWorld.h"

#include "hdtSkinnedMesh/hdtSkinnedMeshAlgorithm.h"

#include "hdtSkinnedMesh/hdtDispatcher.h"

#include "GlobalConfig.h"
#include <LinearMath/btThreads.h>
#include <fstream>
#include "CaptureReplay.h"
#include "hdtSkinnedMesh/hdtGeneric6DofConstraint.h"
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

	void PhysicsWorld::performDiscreteCollisionDetection()
	{
		const auto mark = std::chrono::steady_clock::now();
		SkinnedMeshWorld::performDiscreteCollisionDetection();
		_times.collision += MsSince(mark);
	}

	void PhysicsWorld::solveConstraints(btContactSolverInfo& a_solverInfo)
	{
		const auto solveStart = std::chrono::steady_clock::now();
		struct SolveTimer
		{
			PhysicsWorld& world;
			std::chrono::steady_clock::time_point start;
			~SolveTimer() { world._times.solve += PhysicsWorld::MsSince(start); }
		} solveTimer{ *this, solveStart };
		++_times.substeps;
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
		// Before the solve: split impulse moves bodies during it (see integrateTransforms).
		_substepStart.resize(m_nonStaticRigidBodies.size());
		_substepVel.resize(m_nonStaticRigidBodies.size());
		for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i) {
			_substepStart[i] = m_nonStaticRigidBodies[i]->getWorldTransform();
			_substepVel[i] = { m_nonStaticRigidBodies[i]->getLinearVelocity(), m_nonStaticRigidBodies[i]->getAngularVelocity() };
		}
		_jointsOn.resize(m_constraints.size());
		for (int i = 0; i < m_constraints.size(); ++i) {
			_jointsOn[i] = m_constraints[i]->isEnabled();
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
		// A bone the solve just made non-finite (or absurdly fast) is reported here, while its contacts still exist: they
		// are cleared next, before integrateTransforms' own report (21 December 2026: that one always showed 0 contacts).
		for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i) {
			auto* body = m_nonStaticRigidBodies[i];
			if (body->isStaticOrKinematicObject()) {
				continue;
			}
			const auto& v = body->getLinearVelocity();
			const auto& w = body->getAngularVelocity();
			const float v2 = v.length2(), w2 = w.length2();
			if (!std::isfinite(v2) || !std::isfinite(w2) || v2 > kSolveRunaway * kSolveRunaway) {
				if (_captures < kMaxCaptures) {
					WriteCapture(body, a_solverInfo);  // before the net changes anything
				}
				ReportNonFinite(body, false);
				if (!_brokenBoneNet) {
					continue;
				}
				// Containment, only for bones the solve has already broken (21 December 2026: ~20 in a few minutes of
				// pinches, against thousands a second for the reverted recovery layer). The bone goes back to its pose at the
				// start of this substep, the last sane one, and stops. 21 December, second run: stopping it where the solve
				// left it wasn't enough, as split impulse had already shoved it (up to ~40 units a substep, under the
				// explosion check), so pinched breasts still thrashed visibly. Healthy bones are never touched.
				body->setLinearVelocity(btVector3(0, 0, 0));
				body->setAngularVelocity(btVector3(0, 0, 0));
				if (i < static_cast<int>(_substepStart.size())) {
					body->setWorldTransform(_substepStart[i]);
					body->setInterpolationWorldTransform(_substepStart[i]);
				}
				++_bonesCalmed;
			}
		}
		// A joint the solve broke (an infinite impulse passes any breaking threshold, and a broken joint stays broken)
		// is switched back on once its bones have finite poses again.
		for (int i = 0; _brokenBoneNet && i < m_constraints.size() && i < static_cast<int>(_jointsOn.size()); ++i) {
			auto* c = m_constraints[i];
			if (!_jointsOn[i] || c->isEnabled()) {
				continue;
			}
			auto finitePose = [](const btRigidBody& a_rb) {
				const auto& o = a_rb.getWorldTransform().getOrigin();
				return std::isfinite(o.x()) && std::isfinite(o.y()) && std::isfinite(o.z());
			};
			if (finitePose(c->getRigidBodyA()) && finitePose(c->getRigidBodyB())) {
				c->setEnabled(true);
				++_jointsRestored;
			}
		}
		// As SkinnedMeshWorld: the HDT manifolds are recreated every substep; clear them to prevent stale data.
		static_cast<hdt::CollisionDispatcher*>(m_dispatcher1)->clearAllManifold();
	}

	void PhysicsWorld::integrateTransforms(btScalar a_timeStep)
	{
		const auto integrateStart = std::chrono::steady_clock::now();
		struct IntegrateTimer
		{
			PhysicsWorld& world;
			std::chrono::steady_clock::time_point start;
			~IntegrateTimer() { world._times.integrate += PhysicsWorld::MsSince(start); }
		} integrateTimer{ *this, integrateStart };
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
	void PhysicsWorld::WriteCapture(btRigidBody* a_body, const btContactSolverInfo& a_info)
	{
		if (s_captureDir.empty()) {
			return;
		}
		// Not a solver breakdown when the bone was already far from a joint partner before the solve (22 December 2026:
		// all three captures went to face bones 110,000 units from their anchors, left behind like a teleport, and a
		// later penis blowup got none). Correct Bullet throws those too; the explosion check deals with them.
		{
			std::unordered_map<const btCollisionObject*, int> at;
			for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i) {
				at.emplace(m_nonStaticRigidBodies[i], i);
			}
			auto startOf = [&](const btRigidBody* a_rb) -> btVector3 {
				const auto it = at.find(a_rb);
				return it != at.end() && it->second < static_cast<int>(_substepStart.size()) ? _substepStart[it->second].getOrigin()
				                                                                              : a_rb->getWorldTransform().getOrigin();
			};
			const btVector3 here = startOf(a_body);
			for (int c = 0; c < m_constraints.size(); ++c) {
				const auto* con = m_constraints[c];
				const btRigidBody* other = &con->getRigidBodyA() == a_body ? &con->getRigidBodyB() :
				                           &con->getRigidBodyB() == a_body ? &con->getRigidBodyA() : nullptr;
				if (other && (startOf(other) - here).length() > kCaptureFarFromJoint) {
					return;
				}
			}
		}
		++_captures;  // counted even if the write fails, so a bad folder can't make this run every substep
		// Index of each non-static body, for its state before the solve.
		std::unordered_map<const btCollisionObject*, int> slot;
		for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i) {
			slot.emplace(m_nonStaticRigidBodies[i], i);
		}
		// The broken bone's group: simulated bodies linked by joints that were on before the solve, or by contacts.
		// Animated bodies are included but not followed (they don't pass impulses on).
		auto* d = getDispatcher();
		std::vector<const btRigidBody*> bodies{ a_body };
		std::unordered_map<const btRigidBody*, int> index{ { a_body, 0 } };
		for (std::size_t q = 0; q < bodies.size() && bodies.size() < 400; ++q) {
			const auto* rb = bodies[q];
			if (rb->isStaticOrKinematicObject()) {
				continue;
			}
			auto add = [&](const btRigidBody* a_other) {
				if (a_other && index.emplace(a_other, static_cast<int>(bodies.size())).second) {
					bodies.push_back(a_other);
				}
			};
			for (int c = 0; c < m_constraints.size(); ++c) {
				const auto* con = m_constraints[c];
				if (c < static_cast<int>(_jointsOn.size()) && !_jointsOn[c]) {
					continue;
				}
				if (&con->getRigidBodyA() == rb) {
					add(&con->getRigidBodyB());
				} else if (&con->getRigidBodyB() == rb) {
					add(&con->getRigidBodyA());
				}
			}
			for (int m = 0; d && m < d->getNumManifolds(); ++m) {
				const auto* mf = d->getManifoldByIndexInternal(m);
				if (mf->getNumContacts() == 0) {
					continue;
				}
				if (mf->getBody0() == rb) {
					add(btRigidBody::upcast(mf->getBody1()));
				} else if (mf->getBody1() == rb) {
					add(btRigidBody::upcast(mf->getBody0()));
				}
			}
		}

		const auto path = s_captureDir / std::format("4SMP-capture-{}.txt", _captures);
		std::ofstream out(path, std::ios::trunc);
		if (!out) {
			logger::warn("Physics capture: couldn't write {}", path.string());
			return;
		}
		auto f = [](float a_v) { return std::format("{:.9g}", a_v); };
		auto v3 = [&](const btVector3& a_v) { return f(a_v.x()) + " " + f(a_v.y()) + " " + f(a_v.z()); };
		auto xf = [&](const btTransform& a_t) {
			const auto q = a_t.getRotation();
			return v3(a_t.getOrigin()) + " " + f(q.x()) + " " + f(q.y()) + " " + f(q.z()) + " " + f(q.w());
		};
		auto name = [](const btRigidBody* a_rb) {
			auto* b = static_cast<hdt::SkinnedMeshBone*>(a_rb->getUserPointer());
			std::string n = b ? std::string(b->m_name.c_str()) : std::string("?");
			for (auto& ch : n) {
				if (ch == ' ') {
					ch = '_';
				}
			}
			return n;
		};

		out << "4SMP-CAPTURE 1\n";
		out << "# One physics substep, written when the solve broke body 0. Bodies are before the solve.\n";
		out << "# SOLVER timeStep numIterations erp globalCfm splitImpulse splitImpulsePenetrationThreshold splitImpulseTurnErp"
			   " linearSlop warmstartingFactor solverMode sor tau damping friction restitution maxErrorReduction frictionERP"
			   " frictionCFM restingContactRestitutionThreshold maxGyroscopicForce leastSquaresResidualThreshold"
			   " restitutionVelocityThreshold numNonContactInnerIterations\n";
		out << "SOLVER " << f(a_info.m_timeStep) << ' ' << a_info.m_numIterations << ' ' << f(a_info.m_erp) << ' '
			<< f(a_info.m_globalCfm) << ' ' << a_info.m_splitImpulse << ' ' << f(a_info.m_splitImpulsePenetrationThreshold)
			<< ' ' << f(a_info.m_splitImpulseTurnErp) << ' ' << f(a_info.m_linearSlop) << ' ' << f(a_info.m_warmstartingFactor)
			<< ' ' << a_info.m_solverMode << ' ' << f(a_info.m_sor) << ' ' << f(a_info.m_tau) << ' ' << f(a_info.m_damping)
			<< ' ' << f(a_info.m_friction) << ' ' << f(a_info.m_restitution) << ' ' << f(a_info.m_maxErrorReduction) << ' '
			<< f(a_info.m_frictionERP) << ' ' << f(a_info.m_frictionCFM) << ' ' << a_info.m_restingContactRestitutionThreshold
			<< ' ' << f(a_info.m_maxGyroscopicForce) << ' ' << f(a_info.m_leastSquaresResidualThreshold) << ' '
			<< f(a_info.m_restitutionVelocityThreshold) << ' ' << a_info.m_numNonContactInnerIterations << "\n";
		out << "# BODY index name kinematic invMass invInertiaDiagLocal(3) transform(origin 3, quat xyzw) linVel(3) angVel(3)"
			   " linearDamping angularDamping linearFactor(3) angularFactor(3) totalForce(3) totalTorque(3) gravity(3) flags"
			   " | after the solve: transform linVel angVel\n";
		for (std::size_t b = 0; b < bodies.size(); ++b) {
			const auto* rb = bodies[b];
			const auto s = slot.find(rb);
			const bool have = s != slot.end() && s->second < static_cast<int>(_substepStart.size()) &&
			                  s->second < static_cast<int>(_substepVel.size());
			const btTransform& t0 = have ? _substepStart[s->second] : rb->getWorldTransform();
			const btVector3& lv0 = have ? _substepVel[s->second].first : rb->getLinearVelocity();
			const btVector3& av0 = have ? _substepVel[s->second].second : rb->getAngularVelocity();
			out << "BODY " << b << ' ' << name(rb) << ' ' << (rb->isStaticOrKinematicObject() ? 1 : 0) << ' '
				<< f(rb->getInvMass()) << ' ' << v3(rb->getInvInertiaDiagLocal()) << ' ' << xf(t0) << ' ' << v3(lv0) << ' '
				<< v3(av0) << ' ' << f(rb->getLinearDamping()) << ' ' << f(rb->getAngularDamping()) << ' '
				<< v3(rb->getLinearFactor()) << ' ' << v3(rb->getAngularFactor()) << ' ' << v3(rb->getTotalForce()) << ' '
				<< v3(rb->getTotalTorque()) << ' ' << v3(rb->getGravity()) << ' ' << rb->getFlags() << " | "
				<< xf(rb->getWorldTransform()) << ' ' << v3(rb->getLinearVelocity()) << ' ' << v3(rb->getAngularVelocity())
				<< "\n";
		}
		out << "# JOINT bodyA bodyB enabledBeforeSolve enabledNow type rotateOrder flags breakingImpulse overrideIterations"
			   " frameA(7) frameB(7)\n";
		out << "#   LIN axis lo hi bounce stopERP stopCFM motorERP motorCFM enableMotor servo servoTarget targetVelocity"
			   " maxMotorForce enableSpring stiffness stiffnessLimited damping dampingLimited equilibrium\n";
		out << "#   ANG axis (same fields)\n";
		int joints = 0;
		for (int c = 0; c < m_constraints.size(); ++c) {
			auto* con = m_constraints[c];
			const auto a = index.find(&con->getRigidBodyA());
			const auto bb = index.find(&con->getRigidBodyB());
			if (a == index.end() || bb == index.end()) {
				continue;
			}
			const bool before = c < static_cast<int>(_jointsOn.size()) ? _jointsOn[c] != 0 : con->isEnabled();
			const int type = static_cast<int>(con->getConstraintType());
			if (con->getConstraintType() != D6_SPRING_2_CONSTRAINT_TYPE) {
				out << "JOINT_OTHER " << a->second << ' ' << bb->second << ' ' << before << ' ' << con->isEnabled() << ' '
					<< type << "\n";
				continue;
			}
			auto* j = static_cast<btGeneric6DofSpring2Constraint*>(con);
			auto* hj = dynamic_cast<hdt::Generic6DofConstraint*>(con);
			out << "JOINT " << a->second << ' ' << bb->second << ' ' << before << ' ' << con->isEnabled() << ' ' << type << ' '
				<< static_cast<int>(j->getRotationOrder()) << ' ' << (hj ? hj->getFlags6Dof() : -1) << ' '
				<< f(con->getBreakingImpulseThreshold()) << ' ' << con->getOverrideNumSolverIterations() << ' '
				<< xf(j->getFrameOffsetA()) << ' ' << xf(j->getFrameOffsetB()) << "\n";
			const auto* lm = j->getTranslationalLimitMotor();
			for (int k = 0; k < 3; ++k) {
				out << "LIN " << k << ' ' << f(lm->m_lowerLimit[k]) << ' ' << f(lm->m_upperLimit[k]) << ' ' << f(lm->m_bounce[k])
					<< ' ' << f(lm->m_stopERP[k]) << ' ' << f(lm->m_stopCFM[k]) << ' ' << f(lm->m_motorERP[k]) << ' '
					<< f(lm->m_motorCFM[k]) << ' ' << lm->m_enableMotor[k] << ' ' << lm->m_servoMotor[k] << ' '
					<< f(lm->m_servoTarget[k]) << ' ' << f(lm->m_targetVelocity[k]) << ' ' << f(lm->m_maxMotorForce[k]) << ' '
					<< lm->m_enableSpring[k] << ' ' << f(lm->m_springStiffness[k]) << ' ' << lm->m_springStiffnessLimited[k]
					<< ' ' << f(lm->m_springDamping[k]) << ' ' << lm->m_springDampingLimited[k] << ' '
					<< f(lm->m_equilibriumPoint[k]) << "\n";
			}
			for (int k = 0; k < 3; ++k) {
				const auto* rm = j->getRotationalLimitMotor(k);
				out << "ANG " << k << ' ' << f(rm->m_loLimit) << ' ' << f(rm->m_hiLimit) << ' ' << f(rm->m_bounce) << ' '
					<< f(rm->m_stopERP) << ' ' << f(rm->m_stopCFM) << ' ' << f(rm->m_motorERP) << ' ' << f(rm->m_motorCFM) << ' '
					<< rm->m_enableMotor << ' ' << rm->m_servoMotor << ' ' << f(rm->m_servoTarget) << ' '
					<< f(rm->m_targetVelocity) << ' ' << f(rm->m_maxMotorForce) << ' ' << rm->m_enableSpring << ' '
					<< f(rm->m_springStiffness) << ' ' << rm->m_springStiffnessLimited << ' ' << f(rm->m_springDamping) << ' '
					<< rm->m_springDampingLimited << ' ' << f(rm->m_equilibriumPoint) << "\n";
			}
			++joints;
		}
		out << "# MANIFOLD body0 body1 contactBreakingThreshold contactProcessingThreshold count\n";
		out << "#   POINT localA(3) localB(3) worldOnA(3) worldOnB(3) normalOnB(3) distance friction rollingFriction"
			   " spinningFriction restitution flags stiffnessOrCFM dampingOrERP frictionCFM partId0 partId1 index0 index1"
			   " appliedImpulseAfterSolve\n";
		int points = 0;
		for (int m = 0; d && m < d->getNumManifolds(); ++m) {
			const auto* mf = d->getManifoldByIndexInternal(m);
			const auto a = index.find(btRigidBody::upcast(mf->getBody0()));
			const auto bb = index.find(btRigidBody::upcast(mf->getBody1()));
			if (mf->getNumContacts() == 0 || a == index.end() || bb == index.end()) {
				continue;
			}
			out << "MANIFOLD " << a->second << ' ' << bb->second << ' ' << f(mf->getContactBreakingThreshold()) << ' '
				<< f(mf->getContactProcessingThreshold()) << ' ' << mf->getNumContacts() << "\n";
			for (int k = 0; k < mf->getNumContacts(); ++k) {
				const auto& pt = mf->getContactPoint(k);
				out << "POINT " << v3(pt.m_localPointA) << ' ' << v3(pt.m_localPointB) << ' ' << v3(pt.m_positionWorldOnA) << ' '
					<< v3(pt.m_positionWorldOnB) << ' ' << v3(pt.m_normalWorldOnB) << ' ' << f(pt.m_distance1) << ' '
					<< f(pt.m_combinedFriction) << ' ' << f(pt.m_combinedRollingFriction) << ' '
					<< f(pt.m_combinedSpinningFriction) << ' ' << f(pt.m_combinedRestitution) << ' ' << pt.m_contactPointFlags
					<< ' ' << f(pt.m_combinedContactStiffness1) << ' ' << f(pt.m_combinedContactDamping1) << ' '
					<< f(pt.m_frictionCFM) << ' ' << pt.m_partId0 << ' ' << pt.m_partId1 << ' ' << pt.m_index0 << ' '
					<< pt.m_index1 << ' ' << f(pt.m_appliedImpulse) << "\n";
				++points;
			}
		}
		out << "END\n";
		out.close();
		logger::warn("Physics capture {} written ({}: {} bodies, {} joints, {} contacts): {}", _captures, name(a_body),
			bodies.size(), joints, points, path.string());
		// Solved again here, from the file, by a fresh solver: same inputs, the game's build of Bullet.
		logger::warn("Physics capture {} replayed in the game: {}", _captures, ReplayCapture(path, a_info));
	}

	void PhysicsWorld::ReportNonFinite(btRigidBody* a_body, bool a_push)
	{
		auto name = [](const btRigidBody* a_rb) {
			auto* b = a_rb ? static_cast<hdt::SkinnedMeshBone*>(a_rb->getUserPointer()) : nullptr;
			return b ? std::string(b->m_name.c_str()) : std::string("?");
		};
		// Once per bone name, so a scene late in a session still gets its reports (17 December 2026: a session-wide cap
		// of 40 was spent before the scene started).
		static std::unordered_set<std::string> s_reported;
		if (s_reported.size() >= 200 || !s_reported.insert(name(a_body)).second) {
			return;
		}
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
		// Its contacts this substep (21 December 2026: breasts pinched between the thighs and calves go infinite in one
		// step with small joint impulses and shallow soft contacts; this says whether a contact's impulse is the infinity).
		std::string contacts;
		int contactCount = 0;
		if (auto* d = getDispatcher()) {
			for (int m = 0; m < d->getNumManifolds() && contactCount < 12; ++m) {
				const auto* mf = d->getManifoldByIndexInternal(m);
				const bool a = mf->getBody0() == a_body;
				if (!a && mf->getBody1() != a_body) {
					continue;
				}
				const auto* other = btRigidBody::upcast(a ? mf->getBody1() : mf->getBody0());
				for (int k = 0; k < mf->getNumContacts() && contactCount < 12; ++k) {
					const auto& pt = mf->getContactPoint(k);
					const auto& n = pt.m_normalWorldOnB;
					const bool soft = (pt.m_contactPointFlags & BT_CONTACT_FLAG_CONTACT_STIFFNESS_DAMPING) != 0;
					contacts += std::format(" [{}: depth {:.2f}, normal ({:.2f}, {:.2f}, {:.2f}), {}, impulse {:g}]", state(other),
						pt.getDistance(), n.x(), n.y(), n.z(),
						soft ? std::format("soft k {:g} d {:g}", pt.m_combinedContactStiffness1, pt.m_combinedContactDamping1) : std::string("hard"),
						pt.m_appliedImpulse);
					++contactCount;
				}
			}
		}
		logger::warn("Non-finite {} on {}; {} joint(s):{}; {} contact(s):{}", a_push ? "move" : "velocity", state(a_body), count, joints,
			contactCount, contacts);
	}

	std::string PhysicsWorld::TakeLoadReport()
	{
		WaitIdle();
		const auto steps = std::max<std::uint64_t>(_loadSubsteps, 1);
		auto out = std::format("; world: {} system(s), {} collision object(s), {:.0f} contact pair(s) and {:.0f} contact(s) a substep",
			m_systems.size(), m_collisionObjects.size(), double(_loadManifolds) / steps, double(_loadContacts) / steps);
		if (_times.frames) {
			const double f = double(_times.frames);
			const double parts = _times.read + _times.collision + _times.solve + _times.integrate + _times.write;
			out += std::format("; time per frame: read {:.2f} ms, collision {:.2f}, solver {:.2f}, integrate {:.2f}, write {:.2f}, other {:.2f} "
			                   "({:.1f} substeps a frame); {}: {:.2f} ms on the main thread, step {:.2f} ms",
				_times.read / f, _times.collision / f, _times.solve / f, _times.integrate / f, _times.write / f,
				(_times.total + _times.background - parts) / f, double(_times.substeps) / f,
				_background ? "background step" : "step on the main thread", _times.total / f, _times.background / f);
			int distant = 0;  // not "far": a Windows macro
			for (auto& system : m_systems) {
				distant += static_cast<hdt::Fo4System*>(system.get())->m_collisionOff ? 1 : 0;
			}
			if (distant > 0) {
				out += std::format("; {} system(s) far from the camera, no collisions", distant);
			}
			if (_lowFpsFrames > 0) {
				out += std::format("; low-fps substep cap on {:.0f}% of frames", 100.0 * double(_lowFpsFrames) / f);
			}
			_lowFpsFrames = 0;
			_times = {};
		}
		if (_bonesCalmed || _jointsRestored) {
			out += std::format("; {} broken bone(s) stopped, {} broken joint(s) switched back on", _bonesCalmed, _jointsRestored);
			_bonesCalmed = _jointsRestored = 0;
		}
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
		_leashed = 0;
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
		WaitIdle();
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
		WaitIdle();
		_background = a_config.backgroundStep;
		// As FSMP's applyConfig (config.cpp) does for SkyrimPhysicsWorld.
		_timeTick = 1.0f / static_cast<float>(std::max(1, a_config.minFps));
		_maxSubSteps = std::max(1, a_config.maxSubSteps);
		_brokenBoneNet = a_config.brokenBoneNet;
		hdt::Fo4SystemCreator::s_anchorLooseChains = a_config.anchorLooseChains;
		_lowFpsMaxSubSteps = a_config.lowFpsMaxSubSteps;
		_lowFpsThreshold = static_cast<float>(a_config.lowFpsThreshold);
		{
			const int hardware = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
			_threads = a_config.physicsThreads > 0 ? std::min(a_config.physicsThreads, hardware) : std::max(2, hardware / 2);
			logger::info("Physics step: up to {} of {} CPU threads; below {} fps at most {} substep(s) a frame", _threads, hardware,
				a_config.lowFpsThreshold, _lowFpsMaxSubSteps > 0 ? std::to_string(_lowFpsMaxSubSteps) : std::string{ "(no cap)" });
		}
		// Test switch (21 December 2026): islands are solved in parallel on Bullet's TBB scheduler; this solves them one
		// at a time, to tell a threading fault from a numerical one.
		btSetTaskScheduler(a_config.singleThreaded ? btGetSequentialTaskScheduler() : btGetTBBTaskScheduler());
		// 21 December 2026: three captured breast blowups, replayed outside the game in Bullet 3.25 built with GCC,
		// solve to 25-34 units/s with both Bullet's plain row solver and an emulation of its SSE4.1/FMA3 one; the game's
		// solve of the same inputs gave 4e7-1.7e9. The Windows build alone uses Bullet's hand-written SIMD row solver
		// (SOLVER_SIMD), and how badly the game broke changed with the compiler (MSVC 14.52 far worse than 14.51), so
		// the plain row solver is the default.
		if (a_config.simdSolver) {
			getSolverInfo().m_solverMode |= SOLVER_SIMD;
		} else {
			getSolverInfo().m_solverMode &= ~SOLVER_SIMD;
		}
		logger::info("Solver: {}, {} row solver, broken-bone net {}", a_config.singleThreaded ? "single-threaded" : "multi-threaded",
			a_config.simdSolver ? "SIMD" : "plain", _brokenBoneNet ? "on" : "off");
		getSolverInfo().m_numIterations = a_config.numIterations;
		getSolverInfo().m_erp = a_config.erp;
		m_enableWind = a_config.windEnabled;
		hdt::fo4::ApplySettings(a_config);
	}

	double PhysicsWorld::SmokeStep()
	{
		WaitIdle();
		const auto start = std::chrono::steady_clock::now();
		stepSimulation(1.0f / 60.0f, _maxSubSteps, _timeTick);
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	}

	double PhysicsWorld::Step(float a_seconds)
	{
		// FSMP's SkyrimPhysicsWorld::doUpdate / doUpdate2ndStep. With backgroundStep (the default), the step itself runs
		// on the worker thread while the game makes the next frame, as FSMP runs its second half on a task; its results
		// are written by FinishStep next frame (the bones lag the animation by one frame, as in FSMP). Without it, the
		// whole step is done here and written this frame.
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
		int subSteps = _maxSubSteps;
		if (_lowFpsMaxSubSteps > 0 && _averageInterval * _lowFpsThreshold > 1.0f && _lowFpsMaxSubSteps < subSteps) {
			subSteps = _lowFpsMaxSubSteps;  // a slow frame: the bones move a little slower instead of the game slowing more
			++_lowFpsFrames;
		}
		const float remainingTimeStep = std::min(_accumulatedInterval, tick * static_cast<float>(subSteps));

		const auto start = std::chrono::steady_clock::now();
		FinishStep();  // normally the frame hook already has (before PlayerPhysics changes the systems); a result left
		               // unwritten would otherwise keep its translation offset and drift

		_stepPairs.clear();
		auto mark = std::chrono::steady_clock::now();
		readTransform(remainingTimeStep);
		_times.read += MsSince(mark);
		UpdateActiveState();
		const auto offset = ApplyTranslationOffset();
		_accumulatedInterval = 0.0f;
		++_times.frames;

		if (_background) {
			if (!_worker) {
				_worker = new std::thread([this] { WorkerLoop(); });
			}
			{
				std::scoped_lock lock(_jobMutex);
				_jobRemaining = remainingTimeStep;
				_jobTick = tick;
				_jobOffset = offset;
				_jobPending = true;
			}
			_jobCv.notify_all();
			const double ms = MsSince(start);
			_times.total += ms;
			return ms;
		}

		RunStep(remainingTimeStep, tick);
		if (logger::Verbose()) {
			DumpCollisionPlacement(offset);
		}
		RestoreTranslationOffset(offset);
		mark = std::chrono::steady_clock::now();
		writeTransform();
		_times.write += MsSince(mark);

		const double ms = MsSince(start);
		_times.total += ms;
		return ms;
	}

	void PhysicsWorld::RunStep(float a_remaining, float a_tick)
	{
		const auto mark = std::chrono::steady_clock::now();
		if (_threads > 0) {
			if (!_arena || _arena->max_concurrency() != _threads) {
				_arena = std::make_unique<tbb::task_arena>(_threads);
			}
			_arena->execute([&] { stepSimulation(a_remaining, 0, a_tick); });  // Bullet's and the collision's parallel work stay in it
		} else {
			stepSimulation(a_remaining, 0, a_tick);
		}
		_times.background += MsSince(mark);
	}

	void PhysicsWorld::WorkerLoop()
	{
		_MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);  // per thread: the main thread's setting doesn't carry over
		for (;;) {
			float remaining, tick;
			{
				std::unique_lock lock(_jobMutex);
				_jobCv.wait(lock, [this] { return _jobPending && !_haveResult; });
				remaining = _jobRemaining;
				tick = _jobTick;
			}
			try {
				RunStep(remaining, tick);
			} catch (const std::exception& e) {
				logger::critical("Background step: exception {}", e.what());
			} catch (...) {
				logger::critical("Background step: unknown exception");
			}
			{
				std::scoped_lock lock(_jobMutex);
				_haveResult = true;
				_jobPending = false;
			}
			_jobCv.notify_all();
		}
	}

	void PhysicsWorld::WaitIdle()
	{
		std::unique_lock lock(_jobMutex);
		_jobCv.wait(lock, [this] { return !_jobPending; });
	}

	double PhysicsWorld::FinishStep()
	{
		const auto start = std::chrono::steady_clock::now();
		WaitIdle();
		btVector3 offset;
		{
			std::scoped_lock lock(_jobMutex);
			if (!_haveResult) {
				return 0.0;
			}
			_haveResult = false;
			offset = _jobOffset;
		}
		if (logger::Verbose()) {
			DumpCollisionPlacement(offset);
		}
		RestoreTranslationOffset(offset);
		const auto mark = std::chrono::steady_clock::now();
		writeTransform();
		_times.write += MsSince(mark);
		const double ms = MsSince(start);
		_times.total += ms;
		return ms;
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
		DropPendingResult();
		a_system->m_initialized = false;
		addSkinnedMeshSystem(a_system);
	}

	void PhysicsWorld::RemoveSystem(hdt::Fo4System* a_system)
	{
		DropPendingResult();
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
