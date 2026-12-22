#include "CaptureReplay.h"

#include <btBulletDynamicsCommon.h>

#include <cmath>
#include <format>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

// Fallout 4 port (21 December 2026): replays a physics capture (PhysicsWorld::WriteCapture) inside the game, through a
// fresh btSequentialImpulseConstraintSolver, with the same loader as the offline replay tool. Outside the game (Bullet
// 3.25 built with GCC) the captured blowups solve to normal speeds; this tells whether the game's own build of Bullet
// does the same with the same inputs.
namespace FO4SMP
{
	namespace
	{
		struct Joint : btGeneric6DofSpring2Constraint
		{
			using btGeneric6DofSpring2Constraint::btGeneric6DofSpring2Constraint;
			void setFlags(int a_f) { m_flags = a_f; }
		};

struct BodyRec
		{
			std::string name;
			bool kinematic = false;
			btScalar invMass = 0;
			btVector3 invI, lv, av, linFactor, angFactor, force, torque, gravity;
			btTransform t;
			btScalar linDamp = 0, angDamp = 0;
			int flags = 0;
			btTransform tAfter;
			btVector3 lvAfter, avAfter;
		};
		
		static btVector3 rv3(std::istream& a_in)
		{
			btScalar x, y, z;
			a_in >> x >> y >> z;
			return { x, y, z };
		}
		static btTransform rxf(std::istream& a_in)
		{
			btVector3 o = rv3(a_in);
			btScalar x, y, z, w;
			a_in >> x >> y >> z >> w;
			return btTransform(btQuaternion(x, y, z, w), o);
		}
		
		
		
	}

	std::string ReplayCapture(const std::filesystem::path& a_path, const btContactSolverInfo& a_info)
	{
	std::ifstream in(a_path);
	std::string line;
	btContactSolverInfo info = a_info;
	std::vector<BodyRec> recs;
	std::vector<std::unique_ptr<btRigidBody>> bodies;
	std::vector<std::unique_ptr<Joint>> joints;
	std::vector<int> jointEnabledBefore, jointEnabledAfter;
	std::vector<std::pair<int, int>> jointBodies;
	std::vector<std::unique_ptr<btPersistentManifold>> manifolds;
	std::vector<std::pair<int, int>> manifoldBodies;
	btSphereShape shape(1.0f);
	int otherJoints = 0;

	while (std::getline(in, line)) {
		if (line.empty() || line[0] == '#') {
			continue;
		}
		std::istringstream s(line);
		std::string tag;
		s >> tag;
		if (tag == "SOLVER") {
			continue;  // the game's own solver settings are used (a_info)
		} else if (tag == "SOLVER_UNUSED") {
			s >> info.m_timeStep >> info.m_numIterations >> info.m_erp >> info.m_globalCfm >> info.m_splitImpulse >>
				info.m_splitImpulsePenetrationThreshold >> info.m_splitImpulseTurnErp >> info.m_linearSlop >>
				info.m_warmstartingFactor >> info.m_solverMode >> info.m_sor >> info.m_tau >> info.m_damping >> info.m_friction >>
				info.m_restitution >> info.m_maxErrorReduction >> info.m_frictionERP >> info.m_frictionCFM >>
				info.m_restingContactRestitutionThreshold >> info.m_maxGyroscopicForce >> info.m_leastSquaresResidualThreshold >>
				info.m_restitutionVelocityThreshold >> info.m_numNonContactInnerIterations;
		} else if (tag == "BODY") {
			BodyRec r;
			int idx, kin;
			s >> idx >> r.name >> kin >> r.invMass;
			r.kinematic = kin != 0;
			r.invI = rv3(s);
			r.t = rxf(s);
			r.lv = rv3(s);
			r.av = rv3(s);
			s >> r.linDamp >> r.angDamp;
			r.linFactor = rv3(s);
			r.angFactor = rv3(s);
			r.force = rv3(s);
			r.torque = rv3(s);
			r.gravity = rv3(s);
			s >> r.flags;
			std::string bar;
			s >> bar;
			r.tAfter = rxf(s);
			r.lvAfter = rv3(s);
			r.avAfter = rv3(s);
			recs.push_back(r);

			btScalar mass = r.kinematic || r.invMass == 0 ? 0 : 1 / r.invMass;
			btVector3 inertia(0, 0, 0);
			btRigidBody::btRigidBodyConstructionInfo ci(mass, nullptr, &shape, inertia);
			auto rb = std::make_unique<btRigidBody>(ci);
			if (r.kinematic) {
				rb->setCollisionFlags(rb->getCollisionFlags() | btCollisionObject::CF_KINEMATIC_OBJECT);
			}
			rb->setInvInertiaDiagLocal(r.invI);
			rb->setWorldTransform(r.t);
			rb->setInterpolationWorldTransform(r.t);
			rb->updateInertiaTensor();
			rb->setDamping(r.linDamp, r.angDamp);
			rb->setLinearFactor(r.linFactor);
			rb->setAngularFactor(r.angFactor);
			rb->setFlags(r.flags);
			rb->setGravity(r.gravity);
			rb->clearForces();
			rb->applyCentralForce(r.force / (r.linFactor.fuzzyZero() ? btVector3(1, 1, 1) : r.linFactor));
			rb->applyTorque(r.torque / (r.angFactor.fuzzyZero() ? btVector3(1, 1, 1) : r.angFactor));
			// Bullet built thread-safe (as the game's is) looks animated bodies up by their slot in a world's array; these
			// aren't in a world, so each gets its own slot (21 December 2026: slot -1 read before an array and crashed).
			rb->setWorldArrayIndex(static_cast<int>(bodies.size()));
			rb->setLinearVelocity(r.lv);
			rb->setAngularVelocity(r.av);
			bodies.push_back(std::move(rb));
		} else if (tag == "JOINT") {
			int a, b, before, now, type, order, flags, iters;
			btScalar breaking;
			s >> a >> b >> before >> now >> type >> order >> flags >> breaking >> iters;
			btTransform fa = rxf(s), fb = rxf(s);
			auto j = std::make_unique<Joint>(*bodies[a], *bodies[b], fa, fb, static_cast<RotateOrder>(order));
			if (flags >= 0) {
				j->setFlags(flags);
			}
			j->setBreakingImpulseThreshold(breaking);
			j->setOverrideNumSolverIterations(iters);
			j->setEnabled(before != 0);
			jointEnabledBefore.push_back(before);
			jointEnabledAfter.push_back(now);
			jointBodies.emplace_back(a, b);
			for (int axis = 0; axis < 6; ++axis) {
				std::getline(in, line);
				std::istringstream m(line);
				std::string mt;
				int k;
				m >> mt >> k;
				btScalar lo, hi, bounce, stopERP, stopCFM, motorERP, motorCFM, servoTarget, targetVel, maxForce, stiff, damp, eq;
				int enMotor, servo, enSpring, stiffLim, dampLim;
				m >> lo >> hi >> bounce >> stopERP >> stopCFM >> motorERP >> motorCFM >> enMotor >> servo >> servoTarget >> targetVel >>
					maxForce >> enSpring >> stiff >> stiffLim >> damp >> dampLim >> eq;
				if (mt == "LIN") {
					auto* lm = j->getTranslationalLimitMotor();
					lm->m_lowerLimit[k] = lo;
					lm->m_upperLimit[k] = hi;
					lm->m_bounce[k] = bounce;
					lm->m_stopERP[k] = stopERP;
					lm->m_stopCFM[k] = stopCFM;
					lm->m_motorERP[k] = motorERP;
					lm->m_motorCFM[k] = motorCFM;
					lm->m_enableMotor[k] = enMotor;
					lm->m_servoMotor[k] = servo;
					lm->m_servoTarget[k] = servoTarget;
					lm->m_targetVelocity[k] = targetVel;
					lm->m_maxMotorForce[k] = maxForce;
					lm->m_enableSpring[k] = enSpring;
					lm->m_springStiffness[k] = stiff;
					lm->m_springStiffnessLimited[k] = stiffLim;
					lm->m_springDamping[k] = damp;
					lm->m_springDampingLimited[k] = dampLim;
					lm->m_equilibriumPoint[k] = eq;
				} else {
					auto* rm = j->getRotationalLimitMotor(k);
					rm->m_loLimit = lo;
					rm->m_hiLimit = hi;
					rm->m_bounce = bounce;
					rm->m_stopERP = stopERP;
					rm->m_stopCFM = stopCFM;
					rm->m_motorERP = motorERP;
					rm->m_motorCFM = motorCFM;
					rm->m_enableMotor = enMotor;
					rm->m_servoMotor = servo;
					rm->m_servoTarget = servoTarget;
					rm->m_targetVelocity = targetVel;
					rm->m_maxMotorForce = maxForce;
					rm->m_enableSpring = enSpring;
					rm->m_springStiffness = stiff;
					rm->m_springStiffnessLimited = stiffLim;
					rm->m_springDamping = damp;
					rm->m_springDampingLimited = dampLim;
					rm->m_equilibriumPoint = eq;
				}
			}
			joints.push_back(std::move(j));
		} else if (tag == "JOINT_OTHER") {
			++otherJoints;
		} else if (tag == "MANIFOLD") {
			int a, b, n;
			btScalar breakT, procT;
			s >> a >> b >> breakT >> procT >> n;
			auto mf = std::make_unique<btPersistentManifold>(bodies[a].get(), bodies[b].get(), 0, breakT, procT);
			for (int k = 0; k < n; ++k) {
				std::getline(in, line);
				std::istringstream p(line);
				std::string pt;
				p >> pt;
				btVector3 la = rv3(p), lb = rv3(p), wa = rv3(p), wb = rv3(p), nb = rv3(p);
				btScalar dist, fr, rfr, sfr, rest, sd1, sd2, fcfm, applied;
				int flags, p0, p1, i0, i1;
				p >> dist >> fr >> rfr >> sfr >> rest >> flags >> sd1 >> sd2 >> fcfm >> p0 >> p1 >> i0 >> i1 >> applied;
				btManifoldPoint mp(la, lb, nb, dist);
				mp.m_positionWorldOnA = wa;
				mp.m_positionWorldOnB = wb;
				mp.m_combinedFriction = fr;
				mp.m_combinedRollingFriction = rfr;
				mp.m_combinedSpinningFriction = sfr;
				mp.m_combinedRestitution = rest;
				mp.m_contactPointFlags = flags;
				mp.m_combinedContactStiffness1 = sd1;
				mp.m_combinedContactDamping1 = sd2;
				mp.m_frictionCFM = fcfm;
				mp.m_partId0 = p0;
				mp.m_partId1 = p1;
				mp.m_index0 = i0;
				mp.m_index1 = i1;
				mf->addManifoldPoint(mp, true);
			}
			manifolds.push_back(std::move(mf));
			manifoldBodies.emplace_back(a, b);
		}
	}

	info.m_erp2 = 0.15f;  // set by 4SMP (PhysicsWorld constructor), not in capture version 1

		std::vector<btCollisionObject*> bodyPtrs;
		for (auto& b : bodies) {
			bodyPtrs.push_back(b.get());
		}
		std::vector<btPersistentManifold*> manifoldPtrs;
		for (auto& m : manifolds) {
			manifoldPtrs.push_back(m.get());
		}
		std::vector<btTypedConstraint*> jointPtrs;
		for (auto& j : joints) {
			if (j->isEnabled()) {
				jointPtrs.push_back(j.get());
			}
		}
		btSequentialImpulseConstraintSolver solver;
		solver.solveGroup(bodyPtrs.data(), static_cast<int>(bodyPtrs.size()), manifoldPtrs.data(), static_cast<int>(manifoldPtrs.size()),
			jointPtrs.data(), static_cast<int>(jointPtrs.size()), info, nullptr, nullptr);
		std::string out = std::format("{} bodies, {} joints, {} manifolds; speed after the replay vs in the game:", bodies.size(),
			joints.size(), manifolds.size());
		for (std::size_t i = 0; i < bodies.size(); ++i) {
			if (recs[i].kinematic) {
				continue;
			}
			out += std::format(" {} {:g} vs {:g};", recs[i].name, bodies[i]->getLinearVelocity().length(), recs[i].lvAfter.length());
		}
		return out;
	}
}
