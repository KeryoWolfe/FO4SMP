#pragma once

// Fallout 4 port of FSMP's src/hdtSkyrimSystem.h (github.com/DaymareOn/hdtSMP64, GPL-3), adapted for
// Fallout 4's scene graph and skinning; see fo4/README.md. Changes are marked "Fallout 4:".
#include "Fo4ConvertNi.h"
#include "Fo4Settings.h"
#include "hdtSkinnedMesh/hdtConeTwistConstraint.h"
#include "hdtSkinnedMesh/hdtGeneric6DofConstraint.h"
#include "hdtSkinnedMesh/hdtSkinnedMeshSystem.h"
#include "hdtSkinnedMesh/hdtStiffSpringConstraint.h"
#include "Fo4Body.h"
#include "Fo4Bone.h"

namespace hdt
{
	class PerVertexShape;
	class Fo4System : public SkinnedMeshSystem
	{
		friend class Fo4SystemCreator;

	public:
		struct BoneData
		{
			uint16_t boneWeights[4];
			uint8_t boneIndices[4];
		};

		Fo4System(RE::NiNode* skeleton);
		~Fo4System() override = default;

		// Fallout 4 (26 December 2026): far from the camera (solver.collisionDistance), the system's collision bodies
		// skip their vertex updates and collide with nothing; its bones still swing. Set between steps only.
		bool m_collisionOff = false;

		SkinnedMeshBone* findBone(const RE::BSFixedString& name);
		SkinnedMeshBody* findBody(const RE::BSFixedString& name);
		int findBoneIdx(const RE::BSFixedString& name);

		static constexpr float kCarrySpeed = 700.0f;  // units/s: skeleton motion above this (vehicles, falls) carries the bones along
		// 2 January 2027: bones' linear damping is measured against the skeleton's motion from kDragFreeFrom units/s (none of
		// it) to kDragFreeFull (all of it): on foot it stays FSMP's air drag, on a vehicle it no longer pushes the bones back.
		static constexpr float kDragFreeFrom = 300.0f;
		static constexpr float kDragFreeFull = 600.0f;
		float prepareForRead(float timeStep) override;

		const std::vector<RE::BSTSmartPointer<SkinnedMeshBody>>& meshes() const { return m_meshes; }

		// Fallout 4: turns back on every constraint Bullet disabled (broke) and that ties a simulated bone; returns how many.
		int ReenableConstraints();

		RE::NiPointer<RE::NiNode> m_skeleton;
		RE::NiPointer<RE::NiNode> m_oldRoot;
		bool m_initialized = false;

		// angular velocity damper
		btQuaternion m_lastRootRotation;

		// Fallout 4: the skeleton's last position, to reset on a jump (door, fast travel, teleport) as FSMP does on loading.
		btVector3 m_lastRootPos{ 0, 0, 0 };
	};

	class XMLReader;

	class Fo4SystemCreator
	{
	public:
		Fo4SystemCreator();

		RE::BSTSmartPointer<Fo4System> createOrUpdateSystem(RE::NiNode* skeleton, RE::NiAVObject* model, DefaultBBP::PhysicsFile_t* file, std::unordered_map<RE::BSFixedString, RE::BSFixedString>&& renameMap, Fo4System* old_system);

		// Fallout 4: skin bone names per shape, read from the outfit's NIF (fo4::ReadNifSkinBoneNames), for the
		// bone entries the game leaves null in shapes it doesn't draw. Optional; must outlive the build.
		const std::unordered_map<std::string, std::vector<std::string>>* m_nifBoneNames = nullptr;

		// Fallout 4 (9 December 2026): vertex positions per NIF shape (fo4::ReadNifShapePositions), used when a face
		// shape's runtime positions are unreadable. Optional; must outlive the build.
		const std::unordered_map<std::string, std::vector<RE::NiPoint3>>* m_nifPositions = nullptr;

		// Fallout 4: skin bones of the physics' shapes that weren't in the skeleton at all (an armor rack's
		// skeleton has none of the body's *_skin bones), summed over the build.
		int m_unknownSkinBones = 0;

		// Milestone 5: bone nodes outside the skeleton the XML may name (4SMP's per-actor copies of face-generation
		// bones), looked up by name after the skeleton. Optional; must outlive the build.
		const std::unordered_map<std::string, RE::NiNode*>* m_extraNodes = nullptr;

		// Fallout 4 (26 December 2026): pin loose chains (solver.anchorLooseChains, see anchorLooseChains()).
		static inline bool s_anchorLooseChains = true;

		// 27 December 2026: where the last build's time went (read and parse the file; the XML's bones, joints and shapes;
		// the shapes' deferred builds from the vertices), for the build log line.
		struct BuildTimes
		{
			double read = 0.0, xml = 0.0, shapes = 0.0;
		};
		static inline BuildTimes s_lastTimes;

	protected:
		void anchorLooseChains(const char* a_file);
		void setAnchors();

		// O(1) bone lookup index. These are just to speed up the hashmap more since BSStrings are pooled
		struct PooledStringHash
		{
			size_t operator()(const char* p) const noexcept { return reinterpret_cast<size_t>(p); }
		};

		struct PooledStringEqual
		{
			bool operator()(const char* a, const char* b) const noexcept { return a == b; }
		};

		std::unordered_map<const char*, Fo4Bone*, PooledStringHash, PooledStringEqual> m_boneIndex;

		void indexBone(Fo4Bone* bone);
		Fo4Bone* findBoneFromIndex(const RE::BSFixedString& name) const;

		struct DeferredBuild
		{
			SkinnedMeshBody* body;
			PerVertexShape* vertexShape;
		};

		std::vector<DeferredBuild> m_deferredBuilds;

		struct BoneTemplate : public btRigidBody::btRigidBodyConstructionInfo
		{
			static btEmptyShape emptyShape[1];

			BoneTemplate() :
				btRigidBodyConstructionInfo(0, nullptr, emptyShape)
			{
				m_centerOfMassTransform = btTransform::getIdentity();
				m_marginMultipler = 1.f;
			}

			std::shared_ptr<btCollisionShape> m_shape;
			std::vector<RE::BSFixedString> m_canCollideWithBone;
			std::vector<RE::BSFixedString> m_noCollideWithBone;
			btTransform m_centerOfMassTransform;
			float m_marginMultipler;
			float m_gravityFactor = 1.0f;
			float m_windFactor = 1.0f;
			U32 m_collisionFilter = 0;
		};

		enum FrameType
		{
			FrameInA,
			FrameInB,
			FrameInLerp,
			AWithXPointToB,
			AWithYPointToB,
			AWithZPointToB
		};

		struct GenericConstraintTemplate
		{
			FrameType frameType = FrameInB;
			bool useLinearReferenceFrameA = false;
			btTransform frame = btTransform::getIdentity();
			btVector3 linearLowerLimit = btVector3(1, 1, 1);
			btVector3 linearUpperLimit = btVector3(-1, -1, -1);
			btVector3 angularLowerLimit = btVector3(1, 1, 1);
			btVector3 angularUpperLimit = btVector3(-1, -1, -1);
			btVector3 linearStiffness = btVector3(0, 0, 0);
			btVector3 angularStiffness = btVector3(0, 0, 0);
			btVector3 linearDamping = btVector3(0, 0, 0);
			btVector3 angularDamping = btVector3(0, 0, 0);
			btVector3 linearEquilibrium = btVector3(0, 0, 0);
			btVector3 angularEquilibrium = btVector3(0, 0, 0);
			btVector3 linearBounce = btVector3(0, 0, 0);
			btVector3 angularBounce = btVector3(0, 0, 0);
			bool enableLinearSprings = true;
			bool enableAngularSprings = true;
			bool linearStiffnessLimited = true;
			bool angularStiffnessLimited = true;
			bool springDampingLimited = true;
			bool linearMotors = false;
			bool angularMotors = false;
			// TODO: Test if servo motors go to [0, 0, 0], or whatever equilibrium is.  Provide option to set server motor target.  Hard coded to equilibrium right now.
			bool linearServoMotors = false;
			bool angularServoMotors = false;
			btVector3 linearNonHookeanDamping = btVector3(0, 0, 0);
			btVector3 angularNonHookeanDamping = btVector3(0, 0, 0);
			btVector3 linearNonHookeanStiffness = btVector3(0, 0, 0);
			btVector3 angularNonHookeanStiffness = btVector3(0, 0, 0);
			btVector3 linearTargetVelocity = btVector3(0, 0, 0);
			btVector3 angularTargetVelocity = btVector3(0, 0, 0);
			btVector3 linearMaxMotorForce = btVector3(0, 0, 0);
			btVector3 angularMaxMotorForce = btVector3(0, 0, 0);
			btScalar motorERP = 0.9f;
			btScalar motorCFM = 0;
			btScalar stopERP = 0.2f;
			btScalar stopCFM = 0;
		};

		struct StiffSpringConstraintTemplate
		{
			float minDistanceFactor = 1;
			float maxDistanceFactor = 1;
			float stiffness = 0;
			float damping = 0;
			float equilibriumFactor = 0.5;
		};

		struct ConeTwistConstraintTemplate
		{
			btTransform frame = btTransform::getIdentity();
			FrameType frameType = FrameInB;
			float swingSpan1 = 0;
			float swingSpan2 = 0;
			float twistSpan = 0;
			float limitSoftness = 1.0f;
			float biasFactor = 0.3f;
			float relaxationFactor = 1.0f;
		};

		using VertexOffsetMap = std::unordered_map<std::string, int>;

		RE::BSFixedString getRenamedBone(const RE::BSFixedString& name);

		RE::BSTSmartPointer<Fo4System> m_mesh;
		RE::NiNode* m_skeleton;
		RE::NiAVObject* m_model;
		XMLReader* m_reader;
		std::unordered_map<RE::BSFixedString, RE::BSFixedString> m_renameMap;

		RE::NiNode* findObjectByName(const RE::BSFixedString& name);
		Fo4Bone* getOrCreateBone(const RE::BSFixedString& name);

		std::string m_filePath;

		std::unordered_map<RE::BSFixedString, BoneTemplate> m_boneTemplates;
		std::unordered_map<RE::BSFixedString, GenericConstraintTemplate> m_genericConstraintTemplates;
		std::unordered_map<RE::BSFixedString, StiffSpringConstraintTemplate> m_stiffSpringConstraintTemplates;
		std::unordered_map<RE::BSFixedString, ConeTwistConstraintTemplate> m_coneTwistConstraintTemplates;
		std::unordered_map<RE::BSFixedString, std::shared_ptr<btCollisionShape>> m_shapes;
		std::vector<std::shared_ptr<btCollisionShape>> m_shapeRefs;

		std::pair<RE::BSTSmartPointer<Fo4Body>, VertexOffsetMap> generateMeshBody(const std::string name, DefaultBBP::NameSet_t* names);

		bool findBones(const RE::BSFixedString& bodyAName, const RE::BSFixedString& bodyBName, Fo4Bone*& bodyA, Fo4Bone*& bodyB);
		bool parseFrameType(const std::string& name, FrameType& type, btTransform& frame);
		static void calcFrame(FrameType type, const btTransform& frame, const btQsTransform& trA, const btQsTransform& trB, btTransform& frameA, btTransform& frameB);
		void readFrameLerp(btTransform& tr);
		void readBoneTemplate(BoneTemplate& dest);
		void readGenericConstraintTemplate(GenericConstraintTemplate& dest);
		void readStiffSpringConstraintTemplate(StiffSpringConstraintTemplate& dest);
		void readConeTwistConstraintTemplate(ConeTwistConstraintTemplate& dest);

		const BoneTemplate& getBoneTemplate(const RE::BSFixedString& name);
		const GenericConstraintTemplate& getGenericConstraintTemplate(const RE::BSFixedString& name);
		const StiffSpringConstraintTemplate& getStiffSpringConstraintTemplate(const RE::BSFixedString& name);
		const ConeTwistConstraintTemplate& getConeTwistConstraintTemplate(const RE::BSFixedString& name);

		Fo4Bone* createBoneFromNodeName(const RE::BSFixedString& bodyName, const RE::BSFixedString& templateName = "", const bool readTemplate = false);
		void readOrUpdateBone();
		RE::BSTSmartPointer<Fo4Body> readPerVertexShape(DefaultBBP::NameMap_t meshNameMap);
		RE::BSTSmartPointer<Fo4Body> readPerTriangleShape(DefaultBBP::NameMap_t* meshNameMap);
		RE::BSTSmartPointer<Generic6DofConstraint> readGenericConstraint();
		RE::BSTSmartPointer<StiffSpringConstraint> readStiffSpringConstraint();
		RE::BSTSmartPointer<ConeTwistConstraint> readConeTwistConstraint();
		RE::BSTSmartPointer<ConstraintGroup> readConstraintGroup();
		std::shared_ptr<btCollisionShape> readShape();
	};
}
