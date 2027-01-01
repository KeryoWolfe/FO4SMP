// Fallout 4 port of FSMP's src/hdtSkyrimBone.cpp (github.com/DaymareOn/hdtSMP64, GPL-3), adapted for
// Fallout 4's scene graph and skinning; see fo4/README.md. Changes are marked "Fallout 4:".

#include "Fo4Bone.h"

#include "Fo4NiUtils.h"  // Compose
#include "hdtSkinnedMesh/hdtSkinnedMeshWorld.h"  // RESET_PHYSICS

#include <cmath>

namespace hdt
{
	Fo4Bone::Fo4Bone(const RE::BSFixedString& name, RE::NiNode* node, RE::NiNode* skeleton, btRigidBody::btRigidBodyConstructionInfo& ci) :
		SkinnedMeshBone(name, ci), m_node(node), m_skeleton(skeleton), m_restLocal(node->local)
	{
		if (ci.m_mass)
			m_rig.setCollisionFlags(0);

		else
			m_rig.setCollisionFlags(btCollisionObject::CF_KINEMATIC_OBJECT);

		m_depth = 0;
		for (auto i = node; i; i = i->parent)
			++m_depth;

		// FSMP's force-update list names Skyrim's weapon nodes; Fallout 4 has none of them.
		this->m_forceUpdateType = 0;
	}

	void Fo4Bone::readTransform(float timeStep)
	{
		if (timeStep > RESET_PHYSICS) {  // a step's read (resets also read, mid-write, and must not move the reference)
			if (auto* ref = referenceNode()) {
				m_skeletonAtRead = ref->world;
				m_haveSkeletonAtRead = true;
			}
			if (m_skeleton) {
				m_actorAtRead = m_skeleton->world;
			}
		}
		auto oldScale = m_currentTransform.getScale();

		// 26 December 2026: a node's world transform can be stale: the game hadn't updated it. An NPC chosen for physics
		// 2,000 units from the player, just after a cell load, had its breast, butt and vulva bones' nodes 2,100 units
		// from her Root while every animated bone was on her body; the build read them there, every reset read them there
		// again, and the joints to her body flung them at 24,000 units/s until she was quarantined. A node farther than
		// kMaxDistanceFromParent from a sane parent is read from its parent and local transform instead (or, if that is
		// far too, its rest local), and the node is put right.
		RE::NiTransform nodeWorld = m_node->world;
		if (auto* parent = m_node->parent) {
			const auto& pw = parent->world;
			auto tooFar = [&](const RE::NiTransform& a_t) {
				const float dx = a_t.translate.x - pw.translate.x, dy = a_t.translate.y - pw.translate.y, dz = a_t.translate.z - pw.translate.z;
				const float d2 = dx * dx + dy * dy + dz * dz;
				return !std::isfinite(d2) || d2 > kMaxDistanceFromParent * kMaxDistanceFromParent;
			};
			const bool parentSane = std::isfinite(pw.scale) && pw.scale >= kMinScale && pw.scale <= kMaxScale &&
			                        std::isfinite(pw.translate.x) && std::isfinite(pw.translate.y) && std::isfinite(pw.translate.z);
			if (parentSane && tooFar(nodeWorld)) {
				auto fixed = fo4::Compose(pw, m_node->local);
				bool usedRest = false;
				if (tooFar(fixed)) {
					fixed = fo4::Compose(pw, m_restLocal);
					usedRest = true;
				}
				if (!tooFar(fixed)) {
					if (!m_reportedStaleWorld) {
						m_reportedStaleWorld = true;
						logger::warn("Bone {}: its node's world transform was {:.0f} units from its parent '{}' (stale); read from the parent and its {} instead",
							m_name.c_str(), std::sqrt((nodeWorld.translate.x - pw.translate.x) * (nodeWorld.translate.x - pw.translate.x) + (nodeWorld.translate.y - pw.translate.y) * (nodeWorld.translate.y - pw.translate.y) + (nodeWorld.translate.z - pw.translate.z) * (nodeWorld.translate.z - pw.translate.z)),
							parent->name.c_str(), usedRest ? "rest local transform" : "local transform");
					}
					if (usedRest) {
						m_node->local = m_restLocal;
					}
					m_node->world = fixed;
					nodeWorld = fixed;
				}
			}
		}
		m_currentTransform = convertNi(nodeWorld);

		auto newScale = m_currentTransform.getScale();

		// Fallout 4: a node's world scale can read 0 (or near it) for a frame. FSMP rescales the bone's mass,
		// inertia and centre-of-mass offset by old/new scale cubed and to the fifth, so one such frame leaves the
		// body with infinite or near-zero mass for good (a reset doesn't undo it): run of 11 December 2026 showed
		// bones flung to 1e28 units while moving 1 unit/s, and the same bones rejected again after every reset.
		// A scale change that is non-finite, near 0, or more than 5x either way in one frame is ignored: the bone
		// keeps its previous scale.
		// A big but finite jump that holds for kScaleJumpFrames reads in a row is real (an actor rescaled) and taken.
		const bool unusable = !std::isfinite(newScale) || newScale < kMinScale;
		const bool jump = newScale > oldScale * 5.0f || newScale * 5.0f < oldScale;
		if (oldScale > 0.0f && (unusable || (jump && ++m_scaleJumpReads < kScaleJumpFrames))) {
			NoteBadScale(newScale, oldScale);
			newScale = oldScale;
			m_currentTransform.setScale(oldScale);
		} else {
			m_scaleJumpReads = 0;
		}

		auto current = m_rig.getWorldTransform();
		auto isStaticOrKinematic = m_rig.isStaticOrKinematicObject();
		auto scaleChanged = !btFuzzyZero(newScale - oldScale);

		if (scaleChanged) {
			auto factor = oldScale / newScale;
			if (!isStaticOrKinematic) {
				auto factor2 = factor * factor;
				auto factor3 = factor2 * factor;
				auto factor5 = factor3 * factor2;
				auto inertia = m_rig.getInvInertiaDiagLocal();
				m_rig.setMassProps(1.0f / (m_rig.getInvMass() * factor3), btVector3(1, 1, 1));
				m_rig.setInvInertiaDiagLocal(inertia * factor5);
				m_rig.updateInertiaTensor();
			}
			auto invFactor = 1.0f / factor;
			m_localToRig.getOrigin() *= invFactor;
			m_rigToLocal.getOrigin() *= invFactor;
			m_rig.getCollisionShape()->setLocalScaling(setAll(newScale));
		}

		auto dest = m_currentTransform.asTransform() * m_localToRig;
		if (timeStep <= RESET_PHYSICS) {
			static const btVector3 zero(0, 0, 0);
			m_rig.setWorldTransform(dest);
			m_rig.setInterpolationWorldTransform(dest);
			m_rig.setLinearVelocity(zero);
			m_rig.setAngularVelocity(zero);
			m_rig.setInterpolationLinearVelocity(zero);
			m_rig.setInterpolationAngularVelocity(zero);
			m_rig.updateInertiaTensor();
			//auto det = dest.getBasis().determinant();
			//if (det < FLT_EPSILON || isnan(det) || isinf(det))
			//	_WARNING("Invalid rotation matrix!!");
			//det = m_rig.getInvInertiaTensorWorld().determinant();
			//if (isnan(det) || isinf(det))
			//	_WARNING("Invalid inertia tensor matrix!!");
		} else if (isStaticOrKinematic) {
			btVector3 linVel, angVel;
			btTransformUtil::calculateVelocity(current, dest, timeStep, linVel, angVel);
			m_rig.setLinearVelocity(linVel);
			m_rig.setAngularVelocity(angVel);
			m_rig.setInterpolationLinearVelocity(linVel);
			m_rig.setInterpolationAngularVelocity(angVel);
		}
		//else
		//{
		//	auto det = m_rig.getWorldTransform().getBasis().determinant();
		//	if (isnan(det))
		//	{
		//		_WARNING("Invalid world transform");
		//		m_rig.setWorldTransform(dest);
		//		m_rig.setInterpolationWorldTransform(dest);
		//		m_rig.setLinearVelocity(btVector3(0, 0, 0));
		//		m_rig.setAngularVelocity(btVector3(0, 0, 0));
		//		m_rig.setInterpolationLinearVelocity(btVector3(0, 0, 0));
		//		m_rig.setInterpolationAngularVelocity(btVector3(0, 0, 0));
		//		m_rig.updateInertiaTensor();
		//	}
		//}
	}

	namespace
	{
		bool Finite(const btTransform& a_t)
		{
			const auto& b = a_t.getBasis();
			const auto& o = a_t.getOrigin();
			for (int i = 0; i < 3; ++i) {
				if (!std::isfinite(o[i]) || !std::isfinite(b[i][0]) || !std::isfinite(b[i][1]) || !std::isfinite(b[i][2])) {
					return false;
				}
			}
			return true;
		}

		// Written on the main thread only (SkinnedMeshWorld::writeTransform is sequential).
		std::uint32_t g_rejectedWrites = 0;
		bool g_explosion = false;
		float g_maxDistance = 0.0f;
		std::string g_maxDistanceBone;
		std::uint32_t g_badScales = 0;  // since the last write report
		std::uint32_t g_staleNodes = 0;
	}

	void Fo4Bone::NoteBadScale(float a_new, float a_old)
	{
		++g_badScales;
		if (!m_reportedBadScale) {
			m_reportedBadScale = true;
			logger::warn("Bone {}: its node's scale jumped from {:.3f} to {}; ignored (kept {:.3f}) so its mass isn't rescaled (reported once per bone)",
				m_name.c_str(), a_old, a_new, a_old);
		}
	}

	bool Fo4Bone::s_worldOnly = false;

	bool Fo4Bone::TakeExplosion()
	{
		const bool e = g_explosion;
		g_explosion = false;
		return e;
	}

	std::string Fo4Bone::TakeWriteReport()
	{
		std::string report;
		if (!g_maxDistanceBone.empty()) {
			report = std::format("; farthest simulated bone {:.1f} units from its parent ({})", g_maxDistance, g_maxDistanceBone);
		}
		if (g_rejectedWrites) {
			report += std::format("; {} bad simulated bone pose(s) rejected", g_rejectedWrites);
		}
		if (g_badScales) {
			report += std::format("; {} bad bone scale(s) ignored", g_badScales);
		}
		if (g_staleNodes) {
			report += std::format("; {} write(s) skipped on bones the game left far from their parent", g_staleNodes);
		}
		g_rejectedWrites = 0;
		g_badScales = 0;
		g_staleNodes = 0;
		g_maxDistance = 0.0f;
		g_maxDistanceBone.clear();
		return report;
	}

	void Fo4Bone::writeTransform()
	{
		auto transform = m_rig.getWorldTransform() * m_rigToLocal;

		// Fallout 4 (diagnostic and guard): a simulated bone that comes out of the step non-finite or far
		// from its parent would drag its vertices across the map. Don't write it; put it back on the
		// animated pose, and say which bone it was (once per bone).
		if (m_node->parent) {
			const auto& p = m_node->parent->world.translate;
			const btVector3 parentPos(p.x, p.y, p.z);
			const float distance = Finite(transform) ? (transform.getOrigin() - parentPos).length() : -1.0f;
			if (distance > kMaxDistanceFromParent) {
				// Fallout 4 (11 December 2026): if the bone's node itself (the pose the game gave it, not yet
				// overwritten this frame) is as far from its parent, the physics didn't explode: the game hasn't
				// updated this actor's bones (seen on distant NPCs, every body bone ~550 units off together). Skip
				// the write and reset quietly; counting it as an explosion only got such NPCs reset and quarantined.
				const auto& n = m_node->world.translate;
				if ((btVector3(n.x, n.y, n.z) - parentPos).length() > kMaxDistanceFromParent) {
					// 16 December 2026: put the node back where its local transform puts it under its parent before the
					// reset. Face bones are 4SMP's own nodes, outside the scene graph: the game never updates them, so
					// one that fell behind (its actor moved far in a frame) stayed there, skipped and reset onto the
					// same spot every frame while the head moved on (Buttons' face stretched away; 10 bones x 519
					// frames skipped). For a node the game does update this is what it would compute anyway.
					m_node->world = fo4::Compose(m_node->parent->world, m_node->local);
					// 22 December 2026: if the node's local transform itself is what's wrong, composing it puts the bone
					// back on the same far spot every frame (Commonwealth Captives men's faces stretched after a reload: a
					// cheek bone at -16x its anchor's position, from a local transform written while the head's parent
					// wasn't placed yet). Then it goes back to its rest pose from the NIF.
					const auto& c = m_node->world.translate;
					if ((btVector3(c.x, c.y, c.z) - parentPos).length() > kMaxDistanceFromParent) {
						m_node->local = m_restLocal;
						m_node->world = fo4::Compose(m_node->parent->world, m_node->local);
						if (!m_reportedBadLocal) {
							m_reportedBadLocal = true;
							logger::warn("Bone {}: its node's local transform put it far from its parent '{}'; back to its rest pose (reported once per bone)",
								m_name.c_str(), m_node->parent->name.c_str());
						}
					}
					++g_staleNodes;
					readTransform(RESET_PHYSICS);
					return;
				}
			}
			if (distance < 0.0f || distance > kMaxDistanceFromParent) {
				++g_rejectedWrites;
				g_explosion = true;
				m_exploded = true;
				// The first 60 rejections are logged (any bone), with the speed the bone had, to see how explosions start;
				// with the verbose log, every one.
				static int s_logged = 0;
				if (s_logged < 60 || logger::Verbose()) {
					++s_logged;
					const auto& o = transform.getOrigin();
					logger::warn("Bone {}: simulated pose {} (at {:.1f}, {:.1f}, {:.1f}, parent '{}' at {:.1f}, {:.1f}, {:.1f}), speed {:.0f} units/s, spin {:.1f} rad/s; not written, reset ({} of 60 logged)",
						m_name.c_str(), distance < 0.0f ? "isn't finite" : std::format("is {:.0f} units from its parent", distance),
						o.x(), o.y(), o.z(), m_node->parent->name.c_str(), p.x, p.y, p.z,
						m_rig.getLinearVelocity().length(), m_rig.getAngularVelocity().length(), s_logged);
				}
				readTransform(RESET_PHYSICS);
				return;
			}
			if (distance > g_maxDistance) {
				g_maxDistance = distance;
				g_maxDistanceBone = m_name.c_str();
			}
		}

		m_currentTransform.setBasis(transform.getBasis());
		m_currentTransform.setOrigin(transform.getOrigin());

		RE::NiTransform world = m_node->world;
		world.rotate = convertBt(transform.getBasis());
		world.translate = convertBt(transform.getOrigin());

		// 26 December 2026: carry the pose along with the skeleton's motion since the read (see m_skeletonAtRead). Only
		// for sane transforms and a move under 250 units (a bigger one is a jump, which resets the system).
		auto* ref = referenceNode();
		const RE::NiTransform* wasRef = &m_skeletonAtRead;
		// 1 January 2027: on a vehicle the game moves the actor before its skeleton's bones catch up, so the bone
		// reference hadn't moved when the result was written and breasts trailed into the chest. When the reference's
		// move disagrees with the actor's by more than a head bob or a step could (5 units, or half the actor's move),
		// the actor's move is used instead.
		if (ref && m_skeleton && ref != m_skeleton.get()) {
			const auto& r0 = m_skeletonAtRead.translate;
			const auto& r1 = ref->world.translate;
			const auto& a0 = m_actorAtRead.translate;
			const auto& a1 = m_skeleton->world.translate;
			const float rx = r1.x - r0.x, ry = r1.y - r0.y, rz = r1.z - r0.z;
			const float ax = a1.x - a0.x, ay = a1.y - a0.y, az = a1.z - a0.z;
			const float dx = rx - ax, dy = ry - ay, dz = rz - az;
			const float actorMove = std::sqrt(ax * ax + ay * ay + az * az);
			const float slack = std::max(5.0f, 0.5f * actorMove);
			if (!(dx * dx + dy * dy + dz * dz <= slack * slack)) {
				ref = m_skeleton.get();
				wasRef = &m_actorAtRead;
			}
		}
		if (m_haveSkeletonAtRead && ref && !s_worldOnly) {
			const auto& was = *wasRef;
			const auto& now = ref->world;
			const float dx = now.translate.x - was.translate.x, dy = now.translate.y - was.translate.y, dz = now.translate.z - was.translate.z;
			const bool sane = std::isfinite(was.scale) && was.scale >= kMinScale && was.scale <= kMaxScale &&
			                  std::isfinite(now.scale) && now.scale >= kMinScale && now.scale <= kMaxScale &&
			                  std::isfinite(dx) && std::isfinite(dy) && std::isfinite(dz) && dx * dx + dy * dy + dz * dz < kMaxDistanceFromParent * kMaxDistanceFromParent;
			if (sane) {
				const float scale = world.scale;
				world = fo4::Compose(now, fo4::LocalFromWorld(was, world));
				world.scale = scale;
			}
		}

		// Fallout 4: 4SMP steps after the game's frame (Main::OnIdle), so the engine's next update
		// recomputes world transforms from local ones before anything is drawn; a world transform written
		// here alone would be lost. Write the local transform that gives this world transform under the
		// current parent, so the pose survives that update (one frame behind the parent's own motion).
		// The world transform is set too, so the children updated below follow at once.
		if (m_node->parent && !s_worldOnly) {
			// 22 December 2026: only from a sane parent. Right after a save loads, a head's parent node can sit unplaced
			// for a frame (Commonwealth Captives men); a local transform worked out from it is huge, and the face
			// stretched away for good once it was stored. Then the bone keeps last frame's local transform.
			const auto& pw = m_node->parent->world;
			const bool parentSane = std::isfinite(pw.scale) && pw.scale >= kMinScale && pw.scale <= kMaxScale &&
			                        std::isfinite(pw.translate.x) && std::isfinite(pw.translate.y) && std::isfinite(pw.translate.z);
			if (parentSane) {
				const auto local = fo4::LocalFromWorld(pw, world);
				const btVector3 offset(local.translate.x, local.translate.y, local.translate.z);
				if (std::isfinite(local.scale) && offset.length() * pw.scale <= kMaxDistanceFromParent) {
					m_node->local = local;
				}
			}
		}
		m_node->world = world;
		updateTransformUpDown(m_node.get(), false);
	}

	//void Fo4Bone::debugPrint(std::string name) {
	//	if (this->m_name == name && SkyrimPhysicsWorld::get()->isSuspended() == false) {
	//		auto tf0 = m_rig.getWorldTransform().getOrigin();
	//		auto tf = (convertNi(m_skeleton->m_worldTransform).inverse() * convertNi(m_node->m_worldTransform)).getOrigin();
	//		auto tf1 = (convertNi(m_node->m_parent->m_parent->m_worldTransform).inverse() * convertNi(m_node->m_worldTransform)).getOrigin();

	//		Console_Print("wrote transforms bone %s [%.3f, %.3f, %.3f] | [%.3f, %.3f, %.3f] | [%.3f, %.3f, %.3f], %d, Kinematic: %s", m_node->m_name, tf0.x(), tf0.y(), tf0.z(), tf.x(), tf.y(), tf.z(), tf1.x(), tf1.y(), tf1.z(), clock(), m_rig.isStaticOrKinematicObject() ? "true" : "false");
	//	}
	//}
}
