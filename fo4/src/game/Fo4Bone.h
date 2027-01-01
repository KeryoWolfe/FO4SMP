#pragma once

// Fallout 4 port of FSMP's src/hdtSkyrimBone.h (github.com/DaymareOn/hdtSMP64, GPL-3), adapted for
// Fallout 4's scene graph and skinning; see fo4/README.md. Changes are marked "Fallout 4:".
#include "Fo4ConvertNi.h"
#include "hdtSkinnedMesh/hdtSkinnedMeshBone.h"

namespace hdt
{
	class Fo4Bone : public SkinnedMeshBone
	{
	public:
		Fo4Bone(const RE::BSFixedString& name, RE::NiNode* node, RE::NiNode* skeleton, btRigidBody::btRigidBodyConstructionInfo& ci);

		void readTransform(float timeStep) override;
		void writeTransform() override;

		// For the frame log: the farthest simulated bone from its parent and the poses rejected by
		// writeTransform since the last call (all bones), or "".
		static std::string TakeWriteReport();

		// True if a simulated pose was rejected since the last call (PlayerPhysics then resets the system).
		static bool TakeExplosion();

		// Set when this bone's simulated pose was rejected (exploded); cleared by whoever resets its actor.
		bool m_exploded = false;

		// Diagnostic (F4SE\Plugins\4SMP\worldonly.txt): write only the world transform, not the local one.
		// If the physics still shows, the frame is drawn from what 4SMP writes; if the soft parts go stiff,
		// it is drawn after the engine's next update recomputes world transforms from local ones.
		static bool s_worldOnly;
		static constexpr float kMaxDistanceFromParent = 250.0f;  // game units; A-Body's are parented to Root, at the feet; the body is about 128 tall (run 25: bones flung 490 units passed 500)

		int m_depth;
		RE::NiPointer<RE::NiNode> m_node;
		RE::NiPointer<RE::NiNode> m_skeleton;
		RE::NiTransform m_restLocal;  // Fallout 4: the node's local transform when the bone was made (its NIF rest pose)
		// Fallout 4 (26 December 2026): the skeleton's world transform when the step read it. The step's result is
		// written a frame later (background step), after the actor has walked or turned on; the simulated pose is moved
		// by the skeleton's motion since then, so breasts and butts don't trail one frame of it behind. The skeleton, not
		// each bone's parent: a chain's parent is often simulated too, and its motion is already in the child's pose.
		RE::NiTransform m_skeletonAtRead;  // the reference node's world at the read (see referenceNode)
		bool m_haveSkeletonAtRead = false;
		RE::NiTransform m_actorAtRead;  // the skeleton's own world at the read: the fallback when the reference lags
		// 1 January 2027: the motion carried is that of the bone's nearest animated ancestor, not the whole skeleton's:
		// with the skeleton's, a head turning or bobbing (running) left face bones a frame behind the head, trailing and
		// catching up (beards showed it). m_refLevels parents up from the node (set by Fo4SystemCreator::setReferences);
		// -1: the skeleton. Ancestors of one chain share one reference, so a chain's motion isn't counted twice.
		int m_refLevels = -1;
		RE::NiNode* referenceNode() const
		{
			if (m_refLevels >= 0) {
				RE::NiNode* n = m_node.get();
				for (int i = 0; n && i < m_refLevels; ++i) {
					n = n->parent;
				}
				if (n) {
					return n;
				}
			}
			return m_skeleton.get();
		}

		static constexpr float kMaxScale = 100.0f;    // a parent scale above this is taken as a glitch too
		static constexpr float kMinScale = 0.01f;     // a node scale below this is taken as a glitch, not a real size
		static constexpr int   kScaleJumpFrames = 30;  // reads a >5x scale jump must hold before it is believed

	private:
		void NoteBadScale(float a_new, float a_old);

		int m_forceUpdateType;
		bool m_reportedBadWrite = false;
		bool m_reportedBadScale = false;
		bool m_reportedBadLocal = false;
		bool m_reportedStaleWorld = false;
		int m_scaleJumpReads = 0;
	};
}
