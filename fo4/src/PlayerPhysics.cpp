#include "PlayerPhysics.h"

#include "AttachHook.h"
#include "Console.h"
#include "Offsets.h"
#include "PhysicsWorld.h"
#include "game/Fo4NiUtils.h"
#include "game/Fo4Skin.h"
#include "game/Fo4Bone.h"
#include "game/Fo4Nodes.h"
#include "game/Fo4System.h"
#include "hdtDefaultBBPList.h"

namespace FO4SMP::PlayerPhysics
{
	namespace
	{
		constexpr auto kPhysicsExtraData = "HDT Skinned Mesh Physics Object"sv;
		constexpr double kScanDelaySeconds = 1.0;    // after the 3D changes, let the outfit attach first
		constexpr double kRescanSeconds = 5.0;       // nothing found: look again this often
		constexpr double kAttachCheckSeconds = 1.0;  // systems built: check they're still attached this often

		struct Built
		{
			RE::BSTSmartPointer<hdt::Fo4System> system;
			RE::NiPointer<RE::NiAVObject> model;  // the node the system was built from
			std::string file;
			bool face = false;  // a head part's system (BuildFaceSystems)
		};


		// Diagnostic: for each added bone placed from the bind data, its anchor and its pose relative to the
		// anchor at placement, to tell how far the simulation turns it away from its rest pose.
		struct Rest
		{
			RE::NiNode* anchor;
			RE::NiTransform relative;
		};

		// Fallout 4: the added bones hang off Root, so the kinematic ones (Penis_01_Offset > Penis_01,
		// Penis_Balls_01, Anus_00_SMP > Anus_0x...) follow the feet, not the hips: when the pelvis moves in
		// an animation, the simulated bones tied to them are pulled toward a place the body has left
		// (run 13: the penis goes rogue while moving). Each frame, before the physics reads the skeleton,
		// such a subtree is put back where it was relative to the nearest real bone (Penis_Offset,
		// Pelvis_Rear_skin...). A stopgap until the attach hooks give these bones their real parents.
		// Held references (9 December 2026): a follow entry outliving its nodes (an outfit's node freed while the
		// placement waited for a build) crashed ApplyFollow reading the freed anchor's world. Holding a reference keeps
		// a detached node's memory valid until the entry is cleared.
		struct Follow
		{
			RE::NiPointer<RE::NiNode> node;
			RE::NiPointer<RE::NiNode> anchor;
			RE::NiTransform relative;
		};
		// Milestone 4: everything above, per actor (the player and the NPCs being simulated).
		struct ActorState
		{
			std::uint32_t formID = 0;
			std::uint32_t handle = 0;  // the actor's ObjectRefHandle (NPCs), from the attach hook
			bool isPlayer = false;
			bool simulate = true;          // false: only the added bones are kept on their NIF parents (no physics)
			bool placed = false;           // placement-only: done for the current 3D
			std::uint32_t generation = 0;  // the attach hook's count of this actor's physics attaches at the last build

			RE::NiAVObject* root = nullptr;  // only compared, never dereferenced once stale
			std::vector<Built> built;
			std::unordered_map<RE::NiNode*, Rest> rest;
			std::vector<Follow> follow;
			std::vector<Follow> followBeforeSuspend;
			std::chrono::steady_clock::time_point simulatedSince{};  // when the NPC was last chosen for physics
			std::chrono::steady_clock::time_point earlyAt{};         // a new 3D: face and added bones placed at this time, before the build
			bool earlyDone = true;  // the kinematic follow list while suspended (all added bones follow then)
			// Milestone 5: when this actor's face skin entries were last checked for bones outside the scene graph.
			RE::NiAVObject* headCheckedRoot = nullptr;  // the 3D the face bones were last looked for in
			std::chrono::steady_clock::time_point headCheckAt{};
			std::chrono::steady_clock::time_point faceLostAt{};  // the game took a head part off (it rebuilds the face): look every frame for the new one
			bool usingNifPlacement = false;
			std::vector<RE::NiNode*> restOrder;  // placed added bones, parents first
			// NIF nodes no skin uses that the skeleton lacks (helper nodes, see PlaceAddedBonesFromNif): ours, held here,
			// by name for the system creator (Fo4SystemCreator::m_extraNodes).
			std::vector<RE::NiPointer<RE::NiNode>> helpers;
			std::unordered_map<std::string, RE::NiNode*> helperByName;
			RE::NiPointer<RE::NiNode> rootBone;  // held, like the follow entries
			std::chrono::steady_clock::time_point nextCheck{};
			bool reportedEmpty = false;
			std::chrono::steady_clock::time_point rootSince{};
			std::vector<std::pair<RE::NiAVObject*, std::uint32_t>> unresolvedShapes;  // per shape, filled by Walk
			bool waiting = false;
			// Milestone 4 (culling): an NPC out of the camera's view keeps its systems but leaves the physics world.
			bool suspended = false;
			std::chrono::steady_clock::time_point outOfViewSince{};
		};
		std::map<std::uint32_t, ActorState> g_actors;  // by form ID; the player is 0x14
		ActorState* g_current = nullptr;               // the actor the functions below work on

		ActorState& S() { return *g_current; }
		bool Verbose() { return logger::Verbose() && g_current && g_current->isPlayer; }  // per-bone lines: the player, verbose log only
		std::string Label() { return !g_current || g_current->isPlayer ? std::string{ "Player physics" } : std::format("NPC {:08X} physics", g_current->formID); }

		std::uint32_t g_systemResets = 0;

		// NPCs whose physics keeps exploding first lose their collisions (the chains still hang and jiggle; a corpse's
		// penis then hangs instead of standing out); if they still explode, they are only placed for a while.
		std::unordered_map<std::uint32_t, std::chrono::steady_clock::time_point> g_noCollision;  // until
		std::unordered_set<std::uint32_t> g_unsimulatable;  // NPCs whose skeleton lacks the body's bones (armor racks): placed only

		// Milestone 5: DynamicHDT's physics file overrides, per actor: the lower-case path a NIF names -> the path to use.
		struct Override
		{
			std::string path;
			bool persist = false;  // kept in the save (F4SE co-save)
		};
		std::map<std::uint32_t, std::map<std::string, Override>> g_overrides;

		std::string LowerPath(std::string a_s)
		{
			std::ranges::transform(a_s, a_s.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
			return a_s;
		}

		std::string PhysicsFileFor(std::uint32_t a_formID, const std::string& a_file)
		{
			if (const auto actor = g_overrides.find(a_formID); actor != g_overrides.end()) {
				if (const auto it = actor->second.find(LowerPath(a_file)); it != actor->second.end()) {
					return it->second.path;
				}
			}
			return a_file;
		}

		// Milestone 5: settings (MCM).
		bool g_npcPhysics = true;
		bool g_skipDeadActors = false;  // smp.skipDeadActors
		bool g_facePhysics = true;
		bool g_cullOffscreen = true;
		bool g_faceEditing = false;  // LooksMenu (character creation, barber, surgeon, LooksMenu mod) is open
		bool g_penisLegsNoCollide = true;  // the run-28 stopgap as a setting (MCM)
		float g_npcDistance = 2000.0f;


		// Fallout 4: the skins of shapes the game doesn't draw (A-Body's Virtual* collision shapes) start with
		// null bone entries (run 20: VirtualHands 36 of 38, VirtualArms 18 of 28) and appear to get them
		// later (run 2's second build, after an outfit change, found bones its first build hadn't). Building
		// then leaves the collision surfaces on a few bones. Wait for them, up to kBoneWaitSeconds.
		constexpr double kBoneWaitSeconds = 30.0;

		RE::NiAVObject* PlayerRoot()
		{
			// F4SE's g_player for 1.11.240 (0x032DD370 = Address Library 2698073); CommonLibF4's
			// PlayerCharacter singleton ID (2690919) isn't in Address Library 1.11.240.
			static REL::Relocation<std::uintptr_t*> player{ Offsets::PlayerCharacter_Singleton };
			const auto pc = *player;
			if (!pc) {
				return nullptr;
			}
			// TESObjectREFR::loadedData (+0xF0), its 3D at +0x08 (F4SE GameReferences.h; CommonLibF4 agrees).
			const auto loaded = *reinterpret_cast<const std::uintptr_t*>(pc + 0xF0);
			if (!loaded) {
				return nullptr;
			}
			return *reinterpret_cast<RE::NiAVObject* const*>(loaded + 0x08);
		}

		void ForgetFaceSystems();

		void Drop(std::string_view a_why)
		{
			ForgetFaceSystems();
			S().suspended = false;
			S().outOfViewSince = {};
			if (S().built.empty()) {
				return;
			}
			for (auto& b : S().built) {
				PhysicsWorld::Get()->RemoveSystem(b.system.get());
			}
			logger::info("{}: dropped {} system(s) ({})", Label(), S().built.size(), a_why);
			S().built.clear();
			S().rest.clear();
			S().restOrder.clear();
			S().follow.clear();
			S().followBeforeSuspend.clear();
			S().rootBone.reset();
			S().helperByName.clear();
			S().helpers.clear();
		}

		void ClearPlacement()
		{
			S().rest.clear();
			S().restOrder.clear();
			S().follow.clear();
			S().followBeforeSuspend.clear();
			S().rootBone.reset();
			S().placed = false;
			// Helper nodes only go once no system is built on them: a helper under another helper keeps a raw parent
			// pointer, and a built system's bones would read through it. Drop frees them after removing the systems.
			if (S().built.empty()) {
				S().helperByName.clear();
				S().helpers.clear();
			}
		}

		void PropagateWorld(RE::NiNode* a_parent, int a_depth = 0)
		{
			if (a_depth > 64) {
				return;
			}
			for (auto& child : hdt::fo4::Children(a_parent)) {
				if (auto* c = child.get()) {
					c->world = hdt::fo4::Compose(a_parent->world, c->local);
					if (auto* n = hdt::castNiNode(c)) {
						PropagateWorld(n, a_depth + 1);
					}
				}
			}
		}

		bool IsAttachedUnder(RE::NiAVObject* a_object, RE::NiAVObject* a_root)
		{
			for (auto* o = a_object; o; o = o->parent) {
				if (o == a_root) {
					return true;
				}
			}
			return false;
		}

		// Milestone 5: Fallout 4's face generation skins head parts (SMP Head's head, SMP hair) to bones the skeleton
		// doesn't have and leaves those bones outside every actor's scene graph, unplaced (run 38: at the world
		// origin) and shared by every actor wearing the part (run 39: anchoring them on one actor dragged every face
		// toward him). Each actor gets its own copies: for a face shape skinned to such bones, the head part's NIF
		// (found by the shape's name, which is the head part's editor ID) gives every node not in the skeleton with
		// its parent and local transform; 4SMP makes those nodes (outside the scene graph, parented by pointer only)
		// and points the actor's skin entries at them. They follow the skeleton every frame unless simulated; the
		// NIF's "HDT Skinned Mesh Physics Object" names the physics XML (face generation drops it from the shape).
		struct FacePart
		{
			// Held: the game frees a head part's shape when the face is regenerated (LooksMenu, barber), and a build
			// must never read a freed one (run 50: a crash in BuildFaceSystems after a LooksMenu hair change).
			RE::NiPointer<RE::BSTriShape> shape;
			std::string nif;
			std::string xml;
			std::vector<std::string> nifShapes;  // the NIF's skinned shape names (the XML's shape names)
			std::unordered_map<std::string, std::vector<RE::NiPoint3>> nifPositions;  // fallback when the runtime positions are unreadable
		};
		struct FaceNodes
		{
			RE::NiAVObject* root = nullptr;
			std::vector<RE::NiPointer<RE::NiNode>> nodes;  // parents first
			std::unordered_map<std::string, RE::NiNode*> byName;
			std::unordered_set<RE::NiNode*> simulated;
			// Each node's local transform from the head part NIF: the pose physics starts from. Physics writes the
			// simulated nodes' local transforms; when their systems are dropped, the nodes go back to this, or each
			// rebuild would start from the last simulated pose and the face would creep (run 51: after many LooksMenu
			// changes, the player's lips and jaw hung down).
			std::unordered_map<RE::NiNode*, RE::NiTransform> nifLocal;
			std::vector<FacePart> parts;
			bool systemsBuilt = false;
			// 2 January 2027: the face is looked at again and again (the game rebuilds faces in place), so the look starts
			// at the face node once it's known, and shapes that can't be helped aren't tried (and logged) each time.
			RE::NiPointer<RE::NiAVObject> faceNode;
			std::vector<RE::NiPointer<RE::BSTriShape>> hopeless;
		};
		std::unordered_map<std::uint32_t, FaceNodes> g_faces;
		std::uint64_t g_facesRebuilt = 0;      // faces the game rebuilt in place, since the last report
		std::uint64_t g_faceNodesPutBack = 0;  // simulated face nodes put back on their parents (UpdateFaceNodes)
		// Nodes of faces whose 3D went away: a skin instance may still point at them, so they are never freed.
		std::vector<RE::NiPointer<RE::NiNode>> g_faceGraveyard;

		std::set<std::pair<std::uintptr_t, std::uint32_t>> g_reboundBoneData;

		// Fallback when a face shape's head part NIF can't be read (run 40's approach): the skin entry is moved onto the
		// first skeleton bone among the shared bone's ancestors, at the shared bone's pose relative to it. The face
		// then follows the head, but its bones can't be simulated.
		std::string RebindToSkeleton(RE::BSTriShape* a_shape, std::uint32_t a_index, RE::NiNode* a_bone, RE::NiNode* a_skeleton)
		{
			RE::NiTransform local = a_bone->local;
			RE::NiNode* anchor = nullptr;
			std::string chain = a_bone->name.c_str();
			for (auto* n = a_bone; n->parent && !anchor; n = n->parent) {
				chain += std::string{ " < " } + n->parent->name.c_str();
				if (auto* skel = hdt::fo4::findNode(a_skeleton, n->parent->name); skel && skel != n->parent) {
					anchor = skel;
				} else {
					local = hdt::fo4::Compose(n->parent->local, local);
				}
			}
			if (!anchor) {
				return "no ancestor named like a skeleton bone: " + chain;
			}
			return hdt::fo4::RebindSkinBone(a_shape, a_index, anchor, local, g_reboundBoneData);
		}

		std::unordered_map<std::string, std::string> g_headPartModels;  // lower-case editor ID -> model path
		bool g_headPartsLoaded = false;

		std::string Lower(std::string a_s)
		{
			std::ranges::transform(a_s, a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_s;
		}

		const std::string* HeadPartModel(const char* a_shapeName)
		{
			if (!g_headPartsLoaded) {
				g_headPartsLoaded = true;
				static REL::Relocation<std::uintptr_t*> dataHandler{ Offsets::DataHandler_Singleton };
				if (const auto handler = *dataHandler) {
					const auto data = *reinterpret_cast<const std::uintptr_t* const*>(handler + 0x1D0);
					const auto size = *reinterpret_cast<const std::uint32_t*>(handler + 0x1D0 + 0x10);
					for (std::uint32_t i = 0; data && i < size && i < 100000; ++i) {
						const auto part = data[i];
						if (!part) {
							continue;
						}
						const auto* id = reinterpret_cast<const RE::BSFixedString*>(part + 0x170)->c_str();
						// BGSHeadPart: its model (BGSModelMaterialSwap at +0x30, TESModel::model at +0x08), else its chargen model (+0x98, +0x08).
						const auto* model = reinterpret_cast<const RE::BSFixedString*>(part + 0x38)->c_str();
						if (!model || !*model) {
							model = reinterpret_cast<const RE::BSFixedString*>(part + 0xA0)->c_str();
						}
						if (id && *id && model && *model) {
							g_headPartModels[Lower(id)] = model;
						}
					}
					logger::info("Face physics: {} head part(s) with a model (of {})", g_headPartModels.size(), size);
				} else {
					logger::warn("Face physics: no data handler; head parts can't be looked up");
				}
			}
			const auto it = g_headPartModels.find(Lower(a_shapeName));
			return it == g_headPartModels.end() ? nullptr : &it->second;
		}

		FaceNodes& Face()
		{
			return g_faces[S().formID];
		}

		void ForgetFaceSystems()
		{
			if (const auto it = g_faces.find(S().formID); it != g_faces.end()) {
				auto& face = it->second;
				// Back to the NIF's pose, parents first, so the next build starts from the rest shape.
				for (const auto& n : face.nodes) {
					if (const auto local = face.nifLocal.find(n.get()); local != face.nifLocal.end()) {
						n->local = local->second;
						if (n->parent) {
							n->world = hdt::fo4::Compose(n->parent->world, n->local);
						}
					}
				}
				face.simulated.clear();
				face.systemsBuilt = false;
			}
		}

		// Makes or updates the actor's own copies of its face's out-of-graph bones and points its skin at them.
		// Returns how many new face parts with a physics XML were found.
		int BuildFace(RE::NiAVObject* a_root)
		{
			auto* skeleton = hdt::castNiNode(a_root);
			if (!skeleton) {
				return 0;
			}
			auto& face = Face();
			if (face.root != a_root) {
				g_faceGraveyard.insert(g_faceGraveyard.end(), face.nodes.begin(), face.nodes.end());
				face = FaceNodes{};
				face.root = a_root;
			}
			std::unordered_set<RE::NiNode*> ours;
			for (const auto& n : face.nodes) {
				ours.insert(n.get());
			}
			// The parts are found again on each call: a shape that's gone (a hairstyle changed in place) is dropped
			// without being looked at; one already pointed at this actor's nodes keeps its part.
			std::unordered_map<RE::BSTriShape*, FacePart> known;
			for (auto& part : face.parts) {
				known.emplace(part.shape.get(), std::move(part));
			}
			face.parts.clear();
			std::erase_if(face.hopeless, [&](const auto& s) { return !IsAttachedUnder(s.get(), a_root); });
			if (face.faceNode && !IsAttachedUnder(face.faceNode.get(), a_root)) {
				face.faceNode.reset();
			}
			int newParts = 0, pointed = 0, rebound = 0;
			std::unordered_set<RE::NiNode*> created;     // face nodes made in this call
			std::unordered_set<RE::NiNode*> bindPlaced;  // of those, placed from a skin's bind data
			std::vector<std::string> problems;
			// Only shapes under the face node (BSFaceGenNiNode) are head parts; the rest (the body's) aren't read, so
			// this stays cheap enough to run every couple of seconds and, in the face editor, ten times a second.
			std::function<void(RE::NiAVObject*, int, bool)> walk = [&](RE::NiAVObject* a_o, int a_depth, bool a_inFace) {
				if (!a_o || a_depth > 40) {
					return;
				}
				const bool inFace = a_inFace || hdt::fo4::IsKindOf(a_o, ".?AVBSFaceGenNiNode@@"sv);
				if (inFace && !a_inFace && !face.faceNode) {
					face.faceNode = RE::NiPointer<RE::NiAVObject>(a_o);
				}
				if (auto* tri = inFace ? hdt::castBSTriShape(a_o) : nullptr) {
					const bool hopeless = std::ranges::any_of(face.hopeless, [&](const auto& s) { return s.get() == tri; });  // as it is: kept if it's a known part
					bool failed = false;
					hdt::fo4::SkinnedShape skinned;
					std::vector<std::uint32_t> orphans;
					if (!hopeless && hdt::fo4::ReadSkinnedShape(tri, skinned, false).empty()) {
						for (std::uint32_t i = 0; i < skinned.bones.size(); ++i) {
							auto* bone = skinned.bones[i].node;
							if (bone && !IsAttachedUnder(bone, a_root) && !ours.contains(bone)) {
								orphans.push_back(i);
							}
						}
					}
					if (orphans.empty()) {
						if (const auto it = known.find(tri); it != known.end()) {
							face.parts.push_back(std::move(it->second));
							known.erase(it);
						}
					} else {
						const auto* model = HeadPartModel(tri->name.c_str());
						bool done = false;
						if (!model) {
							failed = true;
							if (problems.size() < 8) {
								problems.push_back(std::format("shape '{}': no head part of that name", tri->name.c_str()));
							}
						} else {
							const std::string nifPath = (std::filesystem::path{ "Meshes" } / *model).string();
							const auto data = hdt::fo4::readAllFile(nifPath.c_str());
							std::unordered_map<std::string, hdt::fo4::NifNode> nifNodes;
							std::unordered_map<std::string, std::vector<std::string>> nifShapes;
							const auto error = data.empty() ? std::string{ "not found (loose files only)" } : hdt::fo4::ReadNifNodes(data, nifNodes);
							if (!error.empty()) {
								failed = true;
								if (problems.size() < 8) {
									problems.push_back(std::format("shape '{}': NIF {}: {}", tri->name.c_str(), nifPath, error));
								}
							} else {
								hdt::fo4::ReadNifSkinBoneNames(data, nifShapes);
								// This actor's node for a NIF node, made on demand, parents first.
								std::function<RE::NiNode*(const std::string&, int)> ensure = [&](const std::string& a_name, int a_depth) -> RE::NiNode* {
									if (a_name.empty() || a_depth > 32) {
										return nullptr;
									}
									if (const auto it = face.byName.find(a_name); it != face.byName.end()) {
										return it->second;
									}
									if (auto* skel = hdt::fo4::findNode(skeleton, RE::BSFixedString(a_name.c_str()))) {
										return skel;
									}
									const auto nif = nifNodes.find(a_name);
									if (nif == nifNodes.end()) {
										return nullptr;
									}
									auto* parent = ensure(nif->second.parent, a_depth + 1);
									if (!parent) {
										return nullptr;
									}
									auto* node = hdt::fo4::CreateNode(a_name.c_str(), nif->second.local);
									if (!node) {
										return nullptr;
									}
									created.insert(node);
									node->parent = parent;
									node->world = hdt::fo4::Compose(parent->world, node->local);
									face.nifLocal[node] = node->local;
									face.nodes.push_back(RE::NiPointer<RE::NiNode>(node));
									face.byName[a_name] = node;
									ours.insert(node);
									return node;
								};
								// Every node of the NIF the skeleton lacks (the XML may name bones no vertex uses).
								for (const auto& [name, nif] : nifNodes) {
									ensure(name, 0);
								}
								// 26 December 2026: the head part NIF is the generic head; this actor's face mesh (its FaceGen head,
								// or a mod's own head shape) can put its lips and cheeks elsewhere, and the skin expects each bone
								// where its own bind data says. Placed from the generic NIF, a deeper face's lips sank into the head
								// (Buttons, Darlene: teeth and gums showing). A new skinned node goes where the bind data puts it
								// relative to a real skeleton bone of the same skin:
								//   world(X) = world(R) * skinToBone(R) * skinToBone(X)^-1   (as FixAddedBones)
								const hdt::fo4::SkinBone* real = nullptr;
								for (const auto& b : skinned.bones) {
									if (b.node && IsAttachedUnder(b.node, a_root)) {
										if (!real || std::string_view{ b.node->name.c_str() } == "Head"sv) {
											real = &b;
										}
									}
								}
								std::unordered_map<RE::NiNode*, RE::NiTransform> bindWorld;
								if (real) {
									const auto realSkin = hdt::fo4::Compose(real->node->world, real->skinToBone);
									for (const auto i : orphans) {
										const auto it = face.byName.find(skinned.bones[i].node->name.c_str());
										if (it != face.byName.end() && created.contains(it->second) && !bindPlaced.contains(it->second)) {
											bindWorld[it->second] = hdt::fo4::Compose(realSkin, hdt::fo4::Inverse(skinned.bones[i].skinToBone));
										}
									}
								}
								float moved = 0.0f;
								for (const auto& n : face.nodes) {  // parents first
									auto* node = n.get();
									if (!created.contains(node) || !node->parent) {
										continue;
									}
									if (const auto it = bindWorld.find(node); it != bindWorld.end()) {
										const auto local = hdt::fo4::LocalFromWorld(node->parent->world, it->second);
										const auto& was = face.nifLocal[node].translate;
										const float dx = local.translate.x - was.x, dy = local.translate.y - was.y, dz = local.translate.z - was.z;
										const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
										if (!std::isfinite(d) || d > 30.0f) {
											continue;  // bind data that far off isn't a face shape difference; keep the NIF's place
										}
										moved = std::max(moved, d);
										node->local = local;
										face.nifLocal[node] = local;
										bindPlaced.insert(node);
									}
									node->world = hdt::fo4::Compose(node->parent->world, node->local);
								}
								if (!bindWorld.empty()) {
									logger::info("{}: face part '{}': {} bone(s) placed from its skin's bind data (up to {:.2f} units from the head model's places)",
										Label(), tri->name.c_str(), bindWorld.size(), moved);
								}
								for (const auto i : orphans) {
									auto* bone = skinned.bones[i].node;
									auto* target = ensure(bone->name.c_str(), 0);
									if (!target) {
										failed = true;
										if (problems.size() < 8) {
											problems.push_back(std::format("shape '{}': bone '{}' isn't placed under a skeleton bone in {}", tri->name.c_str(), bone->name.c_str(), nifPath));
										}
										continue;
									}
									if (hdt::fo4::PointSkinEntryAt(tri, i, target).empty()) {
										++pointed;
									}
								}
								const auto xml = hdt::fo4::ReadNifStringExtraData(data, kPhysicsExtraData);
								FacePart part{ RE::NiPointer<RE::BSTriShape>(tri), nifPath, xml, {} };
								for (const auto& [shapeName, bones] : nifShapes) {
									part.nifShapes.push_back(shapeName);
								}
								hdt::fo4::ReadNifShapePositions(data, part.nifPositions);
								logger::info("{}: face part '{}' ({}): {} skin entr(ies) pointed at the actor's own bones{}", Label(), tri->name.c_str(), nifPath, orphans.size(),
									xml.empty() ? std::string{ ", no physics" } : std::format(", physics {}", xml));
								if (!xml.empty()) {
									++newParts;
								}
								face.parts.push_back(std::move(part));
								done = true;
							}
						}
						if (!done) {
							for (const auto i : orphans) {
								auto* bone = skinned.bones[i].node;
								if (const auto error = RebindToSkeleton(tri, i, bone, skeleton); !error.empty()) {
									if (problems.size() < 8) {
										problems.push_back(std::format("'{}' in '{}': {}", bone->name.c_str(), tri->name.c_str(), error));
									}
								} else {
									++rebound;
								}
							}
						}
						if (failed) {
							face.hopeless.push_back(RE::NiPointer<RE::BSTriShape>(tri));
						}
					}
				}
				if (auto* n = hdt::castNiNode(a_o)) {
					for (auto& child : hdt::fo4::Children(n)) {
						walk(child.get(), a_depth + 1, inFace);
					}
				}
			};
			if (face.faceNode) {
				walk(face.faceNode.get(), 0, true);
			} else {
				walk(a_root, 0, false);
			}
			for (const auto& p : problems) {
				logger::info("{}: face bones left as they are ({})", Label(), p);
			}
			if (pointed) {
				logger::info("{}: {} own face bone node(s) for this actor", Label(), face.nodes.size());
			}
			if (rebound) {
				logger::info("{}: {} face skin entr(ies) rebound to the skeleton instead (no head part NIF; no physics for them)", Label(), rebound);
			}
			return newParts;
		}

		// Milestone 5: whether an actor's face has a head part with physics (SMP hair), for actors whose outfit has
		// none. Per head part model, read once; per actor, once per 3D.
		std::unordered_map<std::string, bool> g_headPartPhysics;  // model path -> its NIF names a physics XML
		struct FaceProbe
		{
			RE::NiAVObject* root = nullptr;  // only compared
			bool found = false;
			int tries = 0;
			std::chrono::steady_clock::time_point next{};  // not found: look again then (the head can arrive after the body)
		};
		std::unordered_map<std::uint32_t, FaceProbe> g_faceProbe;  // form ID -> the last look

		bool FaceHasPhysics(std::uint32_t a_formID, RE::NiAVObject* a_root)
		{
			const auto now = std::chrono::steady_clock::now();
			int tries = 0;
			if (const auto it = g_faceProbe.find(a_formID); it != g_faceProbe.end() && it->second.root == a_root) {
				if (it->second.found || now < it->second.next) {
					return it->second.found;
				}
				tries = it->second.tries;
			}
			bool found = false;
			std::string part;
			std::function<void(RE::NiAVObject*, int, bool)> walk = [&](RE::NiAVObject* a_o, int a_depth, bool a_inFace) {
				if (!a_o || a_depth > 40 || found) {
					return;
				}
				const bool face = a_inFace || hdt::fo4::IsKindOf(a_o, ".?AVBSFaceGenNiNode@@"sv);
				if (face && hdt::castBSTriShape(a_o)) {
					if (const auto* model = HeadPartModel(a_o->name.c_str())) {
						auto [it, added] = g_headPartPhysics.try_emplace(*model, false);
						if (added) {
							const auto data = hdt::fo4::readAllFile((std::filesystem::path{ "Meshes" } / *model).string().c_str());
							it->second = !data.empty() && !hdt::fo4::ReadNifStringExtraData(data, kPhysicsExtraData).empty();
						}
						if (it->second) {
							found = true;
							part = a_o->name.c_str();
						}
					}
				}
				if (auto* n = hdt::castNiNode(a_o)) {
					for (auto& child : hdt::fo4::Children(n)) {
						walk(child.get(), a_depth + 1, face);
					}
				}
			};
			walk(a_root, 0, false);
			if (g_faceProbe.size() > 4096) {
				g_faceProbe.clear();
			}
			g_faceProbe[a_formID] = { a_root, found, tries + 1, now + std::chrono::seconds(tries < 5 ? 1 : 15) };
			if (found) {
				logger::info("NPC {:08X} physics: no physics outfit, but face part '{}' has physics", a_formID, part);
			}
			return found;
		}

		// Each frame, before the physics reads the skeleton: the actor's own face nodes follow their parents, except
		// those the physics moves.
		void UpdateFaceNodes(RE::NiAVObject* a_root, bool a_animatedOnly = false)
		{
			const auto it = g_faces.find(S().formID);
			if (it == g_faces.end() || it->second.root != a_root) {
				return;
			}
			// While the actor's physics is suspended (out of view), simulated nodes follow too, from their last local
			// transform, so hair stays on the head and resumes from there.
			for (const auto& n : it->second.nodes) {
				if (!n->parent) {
					continue;
				}
				if (S().suspended || !it->second.simulated.contains(n.get())) {
					n->world = hdt::fo4::Compose(n->parent->world, n->local);
					continue;
				}
				if (a_animatedOnly) {
					continue;  // the write that follows places it
				}
				// 1 January 2027: a simulated face node is moved only by 4SMP's writes (it isn't in the scene graph),
				// so a frame without one (no step, a result dropped while systems changed, a write refused after a
				// teleport) left it where it was: faces stretched to a spot thousands of units away after followers
				// teleported, and the stretched head made the character vanish. A face node farther than 250 units
				// from its parent goes back onto it (from its local transform, or the NIF's if that is far too).
				const auto& c = n->world.translate;
				const auto& pw = n->parent->world.translate;
				const float dx = c.x - pw.x, dy = c.y - pw.y, dz = c.z - pw.z;
				const float d2 = dx * dx + dy * dy + dz * dz;
				if (!(d2 <= 250.0f * 250.0f)) {
					auto fixed = hdt::fo4::Compose(n->parent->world, n->local);
					const auto& f = fixed.translate;
					const float fx = f.x - pw.x, fy = f.y - pw.y, fz = f.z - pw.z;
					if (!(fx * fx + fy * fy + fz * fz <= 250.0f * 250.0f)) {
						if (const auto rest = it->second.nifLocal.find(n.get()); rest != it->second.nifLocal.end()) {
							n->local = rest->second;
							fixed = hdt::fo4::Compose(n->parent->world, n->local);
						}
					}
					n->world = fixed;
					++g_faceNodesPutBack;
				}
			}
		}


		// Diagnostic: where each collision body's vertices and each simulated bone are, in the frame of the
		// skeleton's Root bone (at the feet), computed from the skin data as FSMP's SkinnedMeshBody does.
		// A-Body is about 128 units tall. Also the raw skin-space box of each body and, for the small
		// bodies, each skin bone's bind position (skin space) beside its current position (Root frame).
		RE::NiPoint3 InFrame(const RE::NiTransform& a_frame, const btVector3& a_world)
		{
			auto world = hdt::fo4::Identity();
			world.translate = { a_world.x(), a_world.y(), a_world.z() };
			return hdt::fo4::LocalFromWorld(a_frame, world).translate;
		}

		std::string Box(const btVector3& a_lo, const btVector3& a_hi)
		{
			return std::format("({:.1f}, {:.1f}, {:.1f}) to ({:.1f}, {:.1f}, {:.1f})", a_lo.x(), a_lo.y(), a_lo.z(), a_hi.x(), a_hi.y(), a_hi.z());
		}

		void DumpGeometry(const Built& a_built)
		{
			auto* system = a_built.system.get();
			auto* rootBone = hdt::fo4::findNode(system->m_skeleton.get(), RE::BSFixedString("Root"));
			const auto& frame = rootBone ? rootBone->world : system->m_skeleton->world;
			logger::info("Geometry of {} in the frame of {} (game units):", a_built.file, rootBone ? "the Root bone" : "the skeleton");
			for (auto& body : system->meshes()) {
				if (body->m_vertices.empty()) {
					continue;
				}
				std::vector<hdt::btMatrix4x3T> toWorld;
				// From the bone nodes' world transforms (FSMP's m_currentTransform of kinematic bones is left in
				// the step's translation-offset frame).
				for (auto& sb : body->m_skinnedBones) {
					toWorld.push_back(hdt::btMatrix4x3T(hdt::convertNi(static_cast<hdt::Fo4Bone*>(sb.ptr)->m_node->world)) * sb.vertexToBone);
				}
				// Dominant bone per vertex: which bones carry this body's vertices.
				{
					std::unordered_map<std::string, int> dominant;
					for (const auto& v : body->m_vertices) {
						int best = 0;
						for (int k = 1; k < 4; ++k) {
							if (v.m_weight[k] > v.m_weight[best]) {
								best = k;
							}
						}
						if (v.m_boneIdx[best] < body->m_skinnedBones.size()) {
							++dominant[body->m_skinnedBones[v.m_boneIdx[best]].ptr->m_name.c_str()];
						}
					}
					std::vector<std::pair<std::string, int>> top(dominant.begin(), dominant.end());
					std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
					std::string list;
					for (std::size_t i = 0; i < top.size() && i < 6; ++i) {
						list += std::format("{}{} {}", i ? ", " : "", top[i].first, top[i].second);
					}
					logger::info("  body {}: vertices mostly on {}", body->m_name.c_str(), list);
				}
				const btVector3 big(1e30f, 1e30f, 1e30f);
				btVector3 sum(0, 0, 0), lo = big, hi = -big, skinLo = big, skinHi = -big;
				for (const auto& v : body->m_vertices) {
					btVector3 p(0, 0, 0);
					float weightSum = 0.0f;
					for (int k = 0; k < 4; ++k) {
						if (v.m_weight[k] > 0.0f && v.m_boneIdx[k] < toWorld.size()) {
							p += (toWorld[v.m_boneIdx[k]] * v.m_skinPos) * v.m_weight[k];
							weightSum += v.m_weight[k];
						}
					}
					if (weightSum > 1e-6f) {
						p /= weightSum;  // world coordinates are ~70,000 units from the origin; don't let a short weight sum drag it
					}
					const auto r = InFrame(frame, p);
					const btVector3 q(r.x, r.y, r.z);
					sum += q;
					lo.setMin(q);
					hi.setMax(q);
					skinLo.setMin(v.m_skinPos);
					skinHi.setMax(v.m_skinPos);
				}
				sum /= static_cast<float>(body->m_vertices.size());
				logger::info("  body {}: {} vertices, center ({:.1f}, {:.1f}, {:.1f}), box {}; skin-space box {}",
					body->m_name.c_str(), body->m_vertices.size(), sum.x(), sum.y(), sum.z(), Box(lo, hi), Box(skinLo, skinHi));
				if (body->m_vertices.size() <= 400) {
					for (std::size_t i = 0; i < body->m_skinnedBones.size(); ++i) {
						auto& sb = body->m_skinnedBones[i];
						auto* bone = static_cast<hdt::Fo4Bone*>(sb.ptr);
						const auto bind = sb.vertexToBone.toTransform().inverse().getOrigin();
						const auto& w = bone->m_node->world.translate;
						const auto now = InFrame(frame, btVector3(w.x, w.y, w.z));
						const auto& ct = bone->m_currentTransform.getOrigin();
						logger::info("    bone {}: bind position ({:.1f}, {:.1f}, {:.1f}), now ({:.1f}, {:.1f}, {:.1f}), FSMP's copy {:.1f} units from the node",
							bone->m_name.c_str(), bind.x(), bind.y(), bind.z(), now.x, now.y, now.z, (ct - btVector3(w.x, w.y, w.z)).length());
					}
				}
			}
			for (auto& bone : system->getBones()) {
				auto* b = static_cast<hdt::Fo4Bone*>(bone.get());
				const auto& w = b->m_node->world.translate;
				if (b->m_rig.isStaticOrKinematicObject()) {
					std::string_view n{ b->m_name.c_str() };
					if (n.starts_with("Penis"sv) || n.starts_with("Anus"sv) || n.find("Butt"sv) != n.npos || n.find("Breast"sv) != n.npos || n.starts_with("Belly"sv) || n.find("Thigh_Low"sv) != n.npos) {
						const auto p = InFrame(frame, btVector3(w.x, w.y, w.z));
						logger::info("  kinematic bone {} (parent '{}'): node ({:.1f}, {:.1f}, {:.1f}), local {}", n, b->m_node->parent ? b->m_node->parent->name.c_str() : "none",
							p.x, p.y, p.z, hdt::fo4::IsIdentity(b->m_node->local) ? "identity" : "set");
					}
				}
			}
			for (auto& bone : system->getBones()) {
				auto* b = static_cast<hdt::Fo4Bone*>(bone.get());
				const auto it = S().rest.find(b->m_node.get());
				if (it == S().rest.end()) {
					continue;
				}
				// How far the bone is turned and moved from its rest pose beside its anchor.
				const auto expected = hdt::fo4::Compose(it->second.anchor->world, it->second.relative);
				const auto diff = hdt::fo4::Mul(b->m_node->world.rotate, hdt::fo4::Transposed(expected.rotate));
				const float trace = diff.entry[0][0] + diff.entry[1][1] + diff.entry[2][2];
				const float angle = std::acos(std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f)) * 57.29578f;
				const auto& w = b->m_node->world.translate;
				const auto& e = expected.translate;
				const float dist = std::sqrt((w.x - e.x) * (w.x - e.x) + (w.y - e.y) * (w.y - e.y) + (w.z - e.z) * (w.z - e.z));
				logger::info("  {} bone {}: {:.1f} degrees and {:.1f} units from its rest pose beside '{}'", b->m_rig.isStaticOrKinematicObject() ? "kinematic" : "simulated",
					b->m_name.c_str(), angle, dist, it->second.anchor->name.c_str());
			}
			for (auto& bone : system->getBones()) {
				auto* b = static_cast<hdt::Fo4Bone*>(bone.get());
				if (b->m_rig.isStaticOrKinematicObject()) {
					continue;
				}
				const auto& w = b->m_node->world.translate;
				const auto node = InFrame(frame, btVector3(w.x, w.y, w.z));
				const auto rig = InFrame(frame, b->m_rig.getWorldTransform().getOrigin());
				const auto inertia = b->m_rig.getInvInertiaDiagLocal();
				logger::info("  simulated bone {} (parent '{}'): node ({:.1f}, {:.1f}, {:.1f}), rigid body ({:.1f}, {:.1f}, {:.1f}); mass {:.3f}, inverse inertia ({:.2f}, {:.2f}, {:.2f}), scale node {:.3f} / physics {:.3f}, speed {:.1f}",
					b->m_name.c_str(), b->m_node->parent ? b->m_node->parent->name.c_str() : "none", node.x, node.y, node.z, rig.x, rig.y, rig.z,
					b->m_rig.getInvMass() > 0 ? 1.0f / b->m_rig.getInvMass() : 0.0f, inertia.x(), inertia.y(), inertia.z(), b->m_node->world.scale,
					b->m_currentTransform.getScale(), b->m_rig.getLinearVelocity().length());
			}
		}

		// Fallout 4: bones an outfit adds that the skeleton lacks (A-Body's *_SMP bones, Anus_*, Penis_*...)
		// are attached under the skeleton with an identity local transform, so they sit on their parent
		// (run 8: on Root, at the feet) instead of at their place on the body, and the physics is built
		// from that. (FO4 Faster HDT-SMP hooks BSFlattenedBoneTree's bone creation, likely for this.)
		// Until the attach hooks (milestone 4), put each such bone where the skin's bind data says it
		// is, relative to the nearest real bone of the same shape:
		//   world(X) = world(R) * skinToBone(R) * skinToBone(X)^-1
		// and set its local transform from that. A bone is "added" when it hangs off the Root bone (directly
		// or through other added bones) outside COM_Offset / COM; only real bones serve as anchors.
		void FixAddedBones(RE::NiNode* a_skeleton, RE::NiAVObject* a_model, const std::unordered_set<RE::NiNode*>* a_only = nullptr)
		{
			struct Shape
			{
				std::string name;
				hdt::fo4::SkinnedShape skin;
			};
			std::vector<Shape> shapes;
			std::function<void(RE::NiAVObject*, int)> collect = [&](RE::NiAVObject* a_object, int a_depth) {
				if (!a_object || a_depth > 64) {
					return;
				}
				if (auto* tri = hdt::castBSTriShape(a_object)) {
					Shape shape{ tri->name.c_str(), {} };
					if (hdt::fo4::ReadSkinnedShape(tri, shape.skin, false).empty()) {
						shapes.push_back(std::move(shape));
					}
				}
				if (auto* node = hdt::castNiNode(a_object)) {
					for (auto& child : hdt::fo4::Children(node)) {
						collect(child.get(), a_depth + 1);
					}
				}
			};
			collect(a_model, 0);

			// Added bones hang off the skeleton's Root bone (directly, or under another added bone); the
			// real body hangs off Root through COM_Offset > COM.
			auto isAdded = [](RE::NiNode* a_node) {
				for (auto* n = a_node; n && n->parent; n = n->parent) {
					if (std::string_view{ n->parent->name.c_str() } == "Root"sv) {
						return !std::string_view{ n->name.c_str() }.starts_with("COM"sv);  // Root > COM_Offset > COM
					}
				}
				return false;
			};
			std::unordered_map<RE::NiNode*, int> depth;
			std::vector<RE::NiNode*> added;
			for (const auto& shape : shapes) {
				for (const auto& bone : shape.skin.bones) {
					if (bone.node && isAdded(bone.node) && !depth.contains(bone.node)) {
						int d = 0;
						for (auto* n = bone.node; n; n = n->parent) {
							++d;
						}
						depth[bone.node] = d;
						added.push_back(bone.node);
					}
				}
			}
			std::ranges::sort(added, [&](RE::NiNode* a, RE::NiNode* b) { return depth[a] < depth[b]; });
			if (a_only) {
				std::erase_if(added, [&](RE::NiNode* n) { return !a_only->contains(n); });  // only these (the NIF couldn't place them)
			}

			int fixed = 0;
			for (auto* node : added) {
				if (!node->parent) {
					continue;
				}
				// The anchor: the real bone the flesh around this bone follows, i.e. the real bone with the most
				// skin weight on the vertices this bone also weighs (summed over the shapes it skins). The
				// nearest bind position (the first try, run 11) picked Chest for the genitals and buttocks, which
				// twists them with the torso. Nearest bind position remains the fallback.
				const RE::NiTransform* bindX = nullptr;
				const hdt::fo4::SkinBone* best = nullptr;
				const Shape* bestShape = nullptr;
				float bestScore = 0.0f;
				for (const auto& shape : shapes) {
					int selfIndex = -1;
					for (std::size_t i = 0; i < shape.skin.bones.size(); ++i) {
						if (shape.skin.bones[i].node == node) {
							selfIndex = static_cast<int>(i);
						}
					}
					if (selfIndex < 0) {
						continue;
					}
					std::vector<float> score(shape.skin.bones.size(), 0.0f);
					for (const auto& v : shape.skin.vertices) {
						float self = 0.0f;
						for (int k = 0; k < 4; ++k) {
							if (v.bones[k] == selfIndex) {
								self += v.weights[k];
							}
						}
						if (self <= 0.0f) {
							continue;
						}
						for (int k = 0; k < 4; ++k) {
							const auto& b = shape.skin.bones[v.bones[k]];
							if (v.weights[k] > 0.0f && b.node && b.node != node && !depth.contains(b.node)) {
								score[v.bones[k]] += self * v.weights[k];
							}
						}
					}
					{
						std::vector<std::size_t> order(score.size());
						std::iota(order.begin(), order.end(), std::size_t{ 0 });
						std::ranges::sort(order, [&](std::size_t a, std::size_t b) { return score[a] > score[b]; });
						std::string top;
						for (std::size_t r = 0; r < order.size() && r < 3 && score[order[r]] > 0.0f; ++r) {
							top += std::format("{}'{}' {:.1f}", r ? ", " : "", shape.skin.bones[order[r]].node->name.c_str(), score[order[r]]);
						}
						if (!top.empty()) {
							if (Verbose()) logger::info("{}:   '{}' in '{}': shared skin weight with {}", Label(), node->name.c_str(), shape.name, top);
						}
					}
					for (std::size_t i = 0; i < score.size(); ++i) {
						if (score[i] > bestScore) {
							bestScore = score[i];
							best = &shape.skin.bones[i];
							bestShape = &shape;
							bindX = &shape.skin.bones[selfIndex].skinToBone;
						}
					}
				}
				if (!best) {  // fallback: the real bone of the same shape whose bind position is nearest
					float bestDistance = 1e30f;
					for (const auto& shape : shapes) {
						const hdt::fo4::SkinBone* self = nullptr;
						for (const auto& b : shape.skin.bones) {
							if (b.node == node) {
								self = &b;
							}
						}
						if (!self) {
							continue;
						}
						const auto selfBind = hdt::fo4::Inverse(self->skinToBone).translate;
						for (const auto& b : shape.skin.bones) {
							if (!b.node || b.node == node || depth.contains(b.node)) {
								continue;
							}
							const auto bind = hdt::fo4::Inverse(b.skinToBone).translate;
							const float dx = bind.x - selfBind.x, dy = bind.y - selfBind.y, dz = bind.z - selfBind.z;
							const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
							if (distance < bestDistance) {
								bestDistance = distance;
								best = &b;
								bestShape = &shape;
								bindX = &self->skinToBone;
							}
						}
					}
				}
				if (!best) {
					if (Verbose()) logger::info("{}: added bone '{}' has no real bone beside it in any skin; left as it is", Label(), node->name.c_str());
					continue;
				}
				const auto world = hdt::fo4::Compose(hdt::fo4::Compose(best->node->world, best->skinToBone), hdt::fo4::Inverse(*bindX));
				const float dx = world.translate.x - node->world.translate.x, dy = world.translate.y - node->world.translate.y, dz = world.translate.z - node->world.translate.z;
				const float moved = std::sqrt(dx * dx + dy * dy + dz * dz);
				if (moved < 0.5f && !a_only) {
					continue;
				}
				node->local = hdt::fo4::LocalFromWorld(node->parent->world, world);
				node->world = world;
				S().rest[node] = { best->node, hdt::fo4::LocalFromWorld(best->node->world, world) };
				if (a_only) {
					S().restOrder.push_back(node);  // NIF placement's follow list (PlaceAddedBones sorts it)
				}
				// Children follow (an added bone's children are added bones too: Anus_00_SMP > Anus_01_Offset >
				// Anus_01); the ones in a skin are placed themselves after this, parents first.
				std::function<void(RE::NiNode*)> follow = [&](RE::NiNode* a_parent) {
					for (auto& child : hdt::fo4::Children(a_parent)) {
						if (auto* c = hdt::castNiNode(child.get())) {
							c->world = hdt::fo4::Compose(a_parent->world, c->local);
							follow(c);
						}
					}
				};
				follow(node);
				++fixed;
				if (Verbose()) logger::info("{}: added bone '{}' (parent '{}') moved {:.1f} units to its bind place beside '{}' (shape '{}')", Label(),
					node->name.c_str(), node->parent->name.c_str(), moved, best->node->name.c_str(), bestShape->name);
			}
			if (Verbose()) logger::info("{}: {} added bone(s) placed from the bind data ({} added bones found in the skins)", Label(), fixed, added.size());

			// (Restored in run 23: without this, run 22 had 2,600-2,900 rejected poses per 10 s against 8-123.)
			// The kinematic partners of the simulated bones (Penis_01 for Penis_01_SMP, Penis_Offset for
			// Penis_Offset_SMP...) carry no vertices, so they have no bind data. If one still has an identity
			// local transform, put it where its _SMP bone now is: FSMP's XMLs pair each simulated bone with a
			// kinematic one at the same rest place.
			for (auto* smp : added) {
				if (a_only) {
					break;  // the NIF placed the partners (the fallback for a few bones it couldn't)
				}
				std::string_view name{ smp->name.c_str() };
				if (!name.ends_with("_SMP"sv)) {
					continue;
				}
				const RE::BSFixedString partnerName{ std::string{ name.substr(0, name.size() - 4) }.c_str() };
				auto* partner = hdt::fo4::findNode(a_skeleton, partnerName);
				if (!partner || !partner->parent || depth.contains(partner) || !hdt::fo4::IsIdentity(partner->local)) {
					continue;
				}
				const float dx = smp->world.translate.x - partner->world.translate.x, dy = smp->world.translate.y - partner->world.translate.y,
							dz = smp->world.translate.z - partner->world.translate.z;
				const float moved = std::sqrt(dx * dx + dy * dy + dz * dz);
				if (moved < 0.5f) {
					continue;
				}
				RE::NiTransform world = partner->world;
				world.translate = smp->world.translate;
				partner->local = hdt::fo4::LocalFromWorld(partner->parent->world, world);
				partner->world = world;
				// Its children (Anus_01 is Anus_01_SMP's parent) keep their place.
				for (auto& child : hdt::fo4::Children(partner)) {
					if (child) {
						child->local = hdt::fo4::LocalFromWorld(partner->world, child->world);
					}
				}
				if (Verbose()) logger::info("{}: kinematic partner '{}' (parent '{}') moved {:.1f} units to '{}'", Label(), partner->name.c_str(), partner->parent->name.c_str(), moved, name);
			}
		}

		// Logs each collision body's tags and filters, and which body pairs the filters let collide, so a
		// contact between bodies the XML keeps apart (e.g. VirtualPenis vs VirtualLegs) shows up as a filter bug.
		// The run-28 stopgap as a setting: A-Body's VirtualPenis and VirtualLegs collision bodies don't collide with each
		// other (penis-vs-legs contacts make the penis chain explode in 4SMP; the cause is still open). Applied to
		// every system that has both bodies, after it's built, as the hand-edited override XML did; A-Body's file is
		// untouched.
		void ApplyPenisLegsStopgap(hdt::Fo4System* a_system)
		{
			if (!g_penisLegsNoCollide) {
				return;
			}
			hdt::SkinnedMeshBody* penis = nullptr;
			hdt::SkinnedMeshBody* legs = nullptr;
			for (auto& m : a_system->meshes()) {
				const std::string_view name{ m->m_name.c_str() };
				if (name == "VirtualPenis") {
					penis = m.get();
				} else if (name == "VirtualLegs") {
					legs = m.get();
				}
			}
			if (!penis || !legs) {
				return;
			}
			// A body collides with another only if each allows the other (FSMP: canCollideWith both ways), so one side
			// refusing is enough; both are set, as the override did.
			auto refuse = [](hdt::SkinnedMeshBody* a_body, const hdt::SkinnedMeshBody* a_other) {
				for (const auto& tag : a_other->m_tags) {
					a_body->m_noCollideWithTags.insert(tag);
					if (!a_body->m_canCollideWithTags.empty()) {
						a_body->m_canCollideWithTags.erase(tag);
						if (a_body->m_canCollideWithTags.empty()) {
							a_body->m_canCollideWithTags.insert(RE::BSFixedString("4SMP:none"));  // still a list: nothing
						}
					}
				}
			};
			refuse(penis, legs);
			refuse(legs, penis);
			static int s_logged = 0;
			if (s_logged < 20) {
				++s_logged;
				logger::info("{}: VirtualPenis and VirtualLegs set not to collide (setting \"A-Body: penis doesn't collide with legs\")", Label());
			}
		}

		void LogCollisionFilter(hdt::Fo4System* a_system)
		{
			const auto& meshes = a_system->meshes();
			auto join = [](const auto& a_set) {
				std::string out;
				for (const auto& t : a_set) {
					out += (out.empty() ? "" : ",") + std::format("{}@{:X}", t.c_str(), reinterpret_cast<std::uintptr_t>(t.data()));
				}
				return out;
			};
			for (auto& m : meshes) {
				logger::info("Collision body {}: kinematic {}, {} bones, tags [{}], no-collide-with [{}], can-collide-with [{}], {} no-collide bones",
					m->m_name.c_str(), m->m_isKinematic, m->m_skinnedBones.size(), join(m->m_tags), join(m->m_noCollideWithTags),
					join(m->m_canCollideWithTags), m->m_noCollideWithBones.size());
			}
			std::string pairs;
			int count = 0;
			for (std::size_t i = 0; i < meshes.size(); ++i) {
				for (std::size_t j = i + 1; j < meshes.size(); ++j) {
					auto* a = meshes[i].get();
					auto* b = meshes[j].get();
					if (a->m_isKinematic && b->m_isKinematic) {
						continue;
					}
					if (a->canCollideWith(b) && b->canCollideWith(a)) {
						pairs += std::format(" {}/{};", a->m_name.c_str(), b->m_name.c_str());
						++count;
					}
				}
			}
			logger::info("Collision filter: {} body pair(s) may collide:{}", count, pairs);
		}

		void BuildFollow(RE::NiNode* a_skeleton, hdt::Fo4System* a_system)
		{
			auto* rootBone = hdt::fo4::findNode(a_skeleton, RE::BSFixedString("Root"));
			if (!rootBone) {
				return;
			}
			std::unordered_set<RE::NiAVObject*> kinematic, simulated;
			for (auto& bone : a_system->getBones()) {
				auto* b = static_cast<hdt::Fo4Bone*>(bone.get());
				(b->m_rig.isStaticOrKinematicObject() ? kinematic : simulated).insert(b->m_node.get());
			}
			// Real bones (the COM_Offset subtree) as anchor candidates.
			std::vector<RE::NiNode*> real;
			std::function<void(RE::NiNode*, int)> collectReal = [&](RE::NiNode* a_node, int a_depth) {
				if (a_depth > 64) {
					return;
				}
				real.push_back(a_node);
				for (auto& child : hdt::fo4::Children(a_node)) {
					if (auto* c = hdt::castNiNode(child.get())) {
						collectReal(c, a_depth + 1);
					}
				}
			};
			std::function<bool(RE::NiNode*, int)> holdsKinematic = [&](RE::NiNode* a_node, int a_depth) {
				if (a_depth > 64) {
					return false;
				}
				if (kinematic.contains(a_node)) {
					return true;
				}
				for (auto& child : hdt::fo4::Children(a_node)) {
					if (auto* c = hdt::castNiNode(child.get()); c && holdsKinematic(c, a_depth + 1)) {
						return true;
					}
				}
				return false;
			};
			if (S().usingNifPlacement) {
				// Every kinematic added bone follows its NIF parent with its NIF local transform.
				for (auto* node : S().restOrder) {
					if (simulated.contains(node)) {
						continue;
					}
					const auto& rest = S().rest.at(node);
					S().follow.push_back({ RE::NiPointer<RE::NiNode>(node), RE::NiPointer<RE::NiNode>(rest.anchor), rest.relative });
				}
				logger::info("{}: {} kinematic added bone(s) follow their NIF parents each frame", Label(), S().follow.size());
				S().rootBone = RE::NiPointer<RE::NiNode>(rootBone);
				return;
			}
			std::vector<RE::NiNode*> roots;
			for (auto& child : hdt::fo4::Children(rootBone)) {
				auto* c = hdt::castNiNode(child.get());
				if (!c) {
					continue;
				}
				if (std::string_view{ c->name.c_str() }.starts_with("COM"sv)) {
					collectReal(c, 0);
				} else if (!simulated.contains(c) && holdsKinematic(c, 0)) {
					roots.push_back(c);
				}
			}
			for (auto* node : roots) {
				RE::NiNode* anchor = nullptr;
				float best = 1e30f;
				for (auto* r : real) {
					const auto& a = r->world.translate;
					const auto& b = node->world.translate;
					const float d = (a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z);
					if (d < best && std::string_view{ r->name.c_str() } != "COM_Offset"sv && std::string_view{ r->name.c_str() } != "COM"sv) {
						best = d;
						anchor = r;
					}
				}
				if (!anchor) {
					continue;
				}
				S().follow.push_back({ RE::NiPointer<RE::NiNode>(node), RE::NiPointer<RE::NiNode>(anchor), hdt::fo4::LocalFromWorld(anchor->world, node->world) });
				if (Verbose()) logger::info("{}: kinematic added bone '{}' (under Root) now follows '{}' ({:.1f} units away)", Label(), node->name.c_str(), anchor->name.c_str(), std::sqrt(best));
			}
			S().rootBone = RE::NiPointer<RE::NiNode>(rootBone);
		}

		void ApplyFollow()
		{
			if (!S().rootBone) {
				return;
			}
			std::function<void(RE::NiNode*, int)> follow = [&](RE::NiNode* a_parent, int a_depth) {
				if (a_depth > 64) {
					return;
				}
				for (auto& child : hdt::fo4::Children(a_parent)) {
					if (auto* c = hdt::castNiNode(child.get())) {
						c->world = hdt::fo4::Compose(a_parent->world, c->local);
						follow(c, a_depth + 1);
					}
				}
			};
			for (const auto& f : S().follow) {
				const auto world = hdt::fo4::Compose(f.anchor->world, f.relative);
				f.node->local = hdt::fo4::LocalFromWorld(f.node->parent ? f.node->parent->world : S().rootBone->world, world);
				f.node->world = world;
				follow(f.node.get(), 0);
			}
		}

		// The NIF the physics' shapes come from, for the skin bone names the game leaves null (see
		// Fo4SystemCreator::m_nifBoneNames). Until the attach hook knows the outfit's model path (milestone 4),
		// it is found from the physics XML's name: <xml path>.nif, then
		// Meshes\Actors\Character\CharacterAssets\<xml name>.nif (A-Body's MaleBody.xml / MaleBody.nif), and
		// is used only if it has a bone list for every shape it is asked about.
		struct NifInfo
		{
			std::unordered_map<std::string, std::vector<std::string>> boneNames;  // shape -> skin bone names
			std::unordered_map<std::string, hdt::fo4::NifNode> nodes;            // node -> parent, local transform
			std::unordered_set<std::string> skinBones;                          // every shape's skin bone names
		};
		std::unordered_map<std::string, NifInfo> g_nifCache;

		const NifInfo* FindNif(const std::string& a_xml, const std::vector<std::string>& a_shapes, const std::string& a_nif = {})
		{
			std::filesystem::path xml{ a_xml };
			std::vector<std::string> paths;
			if (!a_nif.empty()) {
				paths.push_back(a_nif);  // the attached model's own NIF (milestone 4), tried first
			}
			auto withNif = xml;
			withNif.replace_extension(".nif");
			paths.push_back(withNif.string());
			paths.push_back((std::filesystem::path{ "Meshes" } / "Actors" / "Character" / "CharacterAssets" / xml.stem()).string() + ".nif");
			for (const auto& path : paths) {
				auto it = g_nifCache.find(path);
				if (it == g_nifCache.end()) {
					NifInfo info;
					const auto data = hdt::fo4::readAllFile(path.c_str());
					auto error = data.empty() ? std::string{ "not found (loose files only)" } : hdt::fo4::ReadNifSkinBoneNames(data, info.boneNames);
					if (error.empty()) {
						if (auto nodeError = hdt::fo4::ReadNifNodes(data, info.nodes); !nodeError.empty()) {
							error = "node tree: " + nodeError;
						}
					}
					for (const auto& [shape, bones] : info.boneNames) {
						info.skinBones.insert(bones.begin(), bones.end());
					}
					logger::info("{}: NIF {}: {}", Label(), path, error.empty() ? std::format("{} skinned shape(s), {} node(s)", info.boneNames.size(), info.nodes.size()) : error);
					it = g_nifCache.emplace(path, std::move(info)).first;
				}
				if (!it->second.boneNames.empty() && std::ranges::all_of(a_shapes, [&](const std::string& s) { return it->second.boneNames.contains(s); })) {
					logger::debug("{}: using {} for bone names and the added bones' places", Label(), path);
					return &it->second;
				}
			}
			return nullptr;
		}

		// Fallout 4: place the bones an outfit adds (they hang off Root with an identity local transform) where
		// its NIF puts them: under their NIF parent with their NIF local transform. In A-Body's NIF every *_SMP
		// bone is a child of its kinematic partner with the identity (Penis_01_SMP under Penis_01,
		// Breast_skin_SMP.L under LBreast_skin), so its rest place is its partner's place. Replaces the bind-data
		// placement (FixAddedBones), which anchored on whichever real bone shared the most skin weight.
		// Returns the added bones it couldn't place (their NIF parent is nowhere), for the bind-data fallback.
		std::unordered_set<RE::NiNode*> PlaceAddedBonesFromNif(RE::NiNode* a_skeleton, const NifInfo& a_nif)
		{
			std::unordered_set<RE::NiNode*> unplaced;
			auto* rootBone = hdt::fo4::findNode(a_skeleton, RE::BSFixedString("Root"));
			if (!rootBone) {
				return unplaced;
			}
			std::vector<RE::NiNode*> added;
			std::function<void(RE::NiNode*, int)> collect = [&](RE::NiNode* a_node, int a_depth) {
				if (a_depth > 64) {
					return;
				}
				added.push_back(a_node);
				for (auto& child : hdt::fo4::Children(a_node)) {
					if (auto* c = hdt::castNiNode(child.get())) {
						collect(c, a_depth + 1);
					}
				}
			};
			for (auto& child : hdt::fo4::Children(rootBone)) {
				if (auto* c = hdt::castNiNode(child.get()); c && !std::string_view{ c->name.c_str() }.starts_with("COM"sv)) {
					collect(c, 0);
				}
			}
			std::erase_if(added, [&](RE::NiNode* n) { return !a_nif.nodes.contains(n->name.c_str()); });

			// Helper nodes. The game makes only the bones a skin uses, so a NIF's other nodes that the skeleton lacks
			// don't exist: GT Softbody's kinematic anchors (Soft_L100..Soft_R800 under NPC L/R PreBreast, NPC L/R
			// PreButt, NPC L/R Pussy01, Clitoral, VaginaB) are weightless parents of its skinned bones. Their
			// children then can't be placed (they stay on Root, at the feet) and the XML's constraints to them fail,
			// so the chains hang free and fall to the floor. Skyrim's FSMP merges such nodes into the skeleton; here
			// each becomes a node of ours (game allocator, like the face nodes) under its NIF parent, not attached to
			// the scene graph, kept on its NIF parent every frame and found by name when the XML is read.
			auto lookup = [&](const std::string& a_name) -> RE::NiNode* {
				if (const auto it = S().helperByName.find(a_name); it != S().helperByName.end()) {
					return it->second;
				}
				return hdt::fo4::findNode(a_skeleton, RE::BSFixedString(a_name.c_str()));
			};
			std::vector<std::string> helperNames;
			for (const auto& [name, node] : a_nif.nodes) {
				if (!a_nif.skinBones.contains(name) && !node.parent.empty() && !S().helperByName.contains(name) &&
					!hdt::fo4::findNode(a_skeleton, RE::BSFixedString(name.c_str()))) {
					helperNames.push_back(name);
				}
			}
			// Both kinds in NIF depth order, so each one's NIF parent is in place before it.
			struct Item
			{
				RE::NiNode* added;   // a bone the game added under Root, or
				std::string helper;  // a helper node to make
				int depth;
			};
			std::vector<Item> items;
			for (auto* node : added) {
				items.push_back({ node, {}, a_nif.nodes.at(node->name.c_str()).depth });
			}
			for (const auto& name : helperNames) {
				items.push_back({ nullptr, name, a_nif.nodes.at(name).depth });
			}
			std::ranges::stable_sort(items, [](const Item& a, const Item& b) { return a.depth < b.depth; });

			int placed = 0;
			int helpers = 0;
			for (const auto& item : items) {
				if (!item.added) {
					const auto& nif = a_nif.nodes.at(item.helper);
					auto* parent = lookup(nif.parent);
					if (!parent) {
						continue;  // not under anything of the skeleton (the NIF's root, a stray tree)
					}
					auto* node = hdt::fo4::CreateNode(item.helper.c_str(), nif.local);
					if (!node) {
						continue;
					}
					node->parent = parent;
					node->world = hdt::fo4::Compose(parent->world, nif.local);
					S().helpers.push_back(RE::NiPointer<RE::NiNode>(node));
					S().helperByName[item.helper] = node;
					S().rest[node] = { parent, nif.local };
					S().restOrder.push_back(node);
					++helpers;
					if (Verbose()) logger::info("{}: helper node '{}' made under '{}' as in the NIF", Label(), item.helper, nif.parent);
					continue;
				}
				auto* node = item.added;
				const auto& nif = a_nif.nodes.at(node->name.c_str());
				auto* parent = nif.parent.empty() ? nullptr : lookup(nif.parent);
				if (!parent || !node->parent || parent == node) {
					if (Verbose()) logger::info("{}: added bone '{}': NIF parent '{}' isn't in the skeleton; trying the bind data", Label(), node->name.c_str(), nif.parent);
					unplaced.insert(node);
					continue;
				}
				const auto world = hdt::fo4::Compose(parent->world, nif.local);
				const float dx = world.translate.x - node->world.translate.x, dy = world.translate.y - node->world.translate.y, dz = world.translate.z - node->world.translate.z;
				node->local = hdt::fo4::LocalFromWorld(node->parent->world, world);
				node->world = world;
				std::function<void(RE::NiNode*, int)> follow = [&](RE::NiNode* a_parent, int a_depth) {
					if (a_depth > 64) {
						return;
					}
					for (auto& child : hdt::fo4::Children(a_parent)) {
						if (auto* c = hdt::castNiNode(child.get())) {
							c->world = hdt::fo4::Compose(a_parent->world, c->local);
							follow(c, a_depth + 1);
						}
					}
				};
				follow(node, 0);
				S().rest[node] = { parent, nif.local };
				S().restOrder.push_back(node);
				++placed;
				if (Verbose()) logger::info("{}: added bone '{}' placed under '{}' as in the NIF (moved {:.1f} units)", Label(), node->name.c_str(), nif.parent, std::sqrt(dx * dx + dy * dy + dz * dz));
			}
			if (helpers > 0) {
				logger::info("{}: {} helper node(s) made from the NIF (nodes no skin uses that the skeleton lacks)", Label(), helpers);
			}
			logger::debug("{}: {} added bone(s) placed from the NIF", Label(), placed);
			return unplaced;
		}

		// Fallout 4 (26 December 2026): NIF placement first; any bone it can't place (an unusual body whose NIF parent
		// chain the skeleton and the helper nodes don't cover) goes to its bind place from the skin data instead of
		// staying on Root at the feet.
		void PlaceAddedBones(RE::NiNode* a_skeleton, const NifInfo& a_nif, RE::NiAVObject* a_model)
		{
			const auto unplaced = PlaceAddedBonesFromNif(a_skeleton, a_nif);
			if (!unplaced.empty() && a_model) {
				logger::info("{}: {} added bone(s) the NIF couldn't place (parent not in the skeleton); placed from the bind data", Label(), unplaced.size());
				FixAddedBones(a_skeleton, a_model, &unplaced);
				// Parents first, so each one follows after the node it hangs from has moved.
				auto depthOf = [](RE::NiNode* a_node) {
					int d = 0;
					for (auto* n = a_node; n && d < 256; n = n->parent) {
						++d;
					}
					return d;
				};
				std::ranges::stable_sort(S().restOrder, [&](RE::NiNode* a, RE::NiNode* b) { return depthOf(a) < depthOf(b); });
			}
		}

		struct Candidate
		{
			RE::NiAVObject* model;
			std::string file;
			std::string source;
			std::string nif;  // the model's NIF when known (from the attach), else ""
		};

		// Names of the skinned shapes under a_object.
		std::vector<std::string> SkinnedShapeNames(RE::NiAVObject* a_object)
		{
			std::vector<std::string> names;
			std::function<void(RE::NiAVObject*, int)> walk = [&](RE::NiAVObject* a_o, int a_depth) {
				if (!a_o || a_depth > 64) {
					return;
				}
				if (auto* tri = hdt::castBSTriShape(a_o)) {
					hdt::fo4::SkinnedShape probe;
					if (hdt::fo4::ReadSkinnedShape(tri, probe, false).empty()) {
						names.emplace_back(tri->name.c_str());
					}
				}
				if (auto* n = hdt::castNiNode(a_o)) {
					for (auto& child : hdt::fo4::Children(n)) {
						walk(child.get(), a_depth + 1);
					}
				}
			};
			walk(a_object, 0);
			return names;
		}

		// Milestone 4: the player's physics from the attach hook: each third-person attach on the player that
		// named a physics XML and is still under the player's 3D. One per XML: an A-Body-refitted armor piece
		// names the body's XML too, so the attach with the most skinned shapes (the body, with its Virtual*
		// collision shapes) wins.
		std::vector<Candidate> AttachCandidates(RE::NiAVObject* a_root)
		{
			std::map<std::string, std::pair<Candidate, std::size_t>> best;
			for (const auto& a : AttachHook::PhysicsAttachesOf(S().formID)) {
				if (!IsAttachedUnder(a.attached.get(), a_root)) {
					continue;
				}
				const auto shapes = SkinnedShapeNames(a.attached.get()).size();
				std::string key = a.physicsXml;
				std::ranges::transform(key, key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				Candidate c{ a.attached.get(), a.physicsXml, std::format("the attach of '{}' (slot {}, {} skinned shapes)", a.model, a.bipedIndex, shapes),
					a.model.empty() ? std::string{} : (std::filesystem::path{ "Meshes" } / a.model).string() };
				if (auto it = best.find(key); it == best.end() || shapes >= it->second.second) {
					best[key] = { std::move(c), shapes };
				}
			}
			std::vector<Candidate> out;
			for (auto& [key, entry] : best) {
				if (entry.second > 0) {
					out.push_back(std::move(entry.first));
				}
			}
			return out;
		}

		void Walk(RE::NiAVObject* a_root, RE::NiAVObject* a_object, const hdt::DefaultBBPList& a_defaults, std::vector<Candidate>& a_out, bool a_log, int a_depth)
		{
			if (!a_object || a_depth > 64) {
				return;
			}

			if (const auto file = hdt::fo4::StringExtraData(a_object, kPhysicsExtraData); !file.empty()) {
				a_out.push_back({ a_object, std::string{ file }, std::format("extra data on {} '{}'", hdt::fo4::ClassName(a_object), a_object->name.c_str()) });
			}

			if (auto* shape = hdt::castBSTriShape(a_object)) {
				hdt::fo4::SkinnedShape skinned;
				const auto error = hdt::fo4::ReadSkinnedShape(shape, skinned, false);
				if (error.empty() && skinned.unresolved) {
					S().unresolvedShapes.push_back({ shape, skinned.unresolved });
				}
				if (a_log) {
					if (error.empty()) {
						if (Verbose()) logger::info("{}:   shape '{}' ({}): {} bones, {} vertices, {} precision", Label(), shape->name.c_str(), hdt::fo4::ClassName(shape),
							skinned.bones.size(), skinned.vertices.size(), skinned.fullPrecision ? "full" : "half");
					} else {
						if (Verbose()) logger::info("{}:   shape '{}' ({}): {}", Label(), shape->name.c_str(), hdt::fo4::ClassName(shape), error);
					}
				}
				if (auto it = a_defaults.files.find(shape->name.c_str()); it != a_defaults.files.end() && shape->parent) {
					// The outfit's node attached to the skeleton root holds all its shapes (the body and the
					// Virtual* collision shapes); the XML's shapes are looked up under it.
					RE::NiAVObject* model = shape->parent;
					while (model->parent && model->parent != a_root) {
						model = model->parent;
					}
					a_out.push_back({ model, it->second, std::format("defaultBBPs.xml maps shape '{}'", shape->name.c_str()) });
				}
			}

			if (auto* node = hdt::castNiNode(a_object)) {
				for (auto& child : hdt::fo4::Children(node)) {
					Walk(a_root, child.get(), a_defaults, a_out, a_log, a_depth + 1);
				}
			}
		}

		void Scan(RE::NiAVObject* a_root, const hdt::DefaultBBPList& a_defaults)
		{
			auto* skeleton = hdt::castNiNode(a_root);
			if (!skeleton) {
				logger::warn("{}: the player's 3D root is a {}, not a node", Label(), hdt::fo4::ClassName(a_root));
				return;
			}

			const bool log = !S().reportedEmpty;
			if (log) {
				logger::info("{}: scanning the 3D '{}' ({})", Label(), a_root->name.c_str(), hdt::fo4::ClassName(a_root));
			}
			std::vector<Candidate> candidates;
			S().unresolvedShapes.clear();
			S().waiting = false;
			Walk(a_root, a_root, a_defaults, candidates, log, 0);
			// Milestone 4: what the attach hook saw wins over the scan (extra data is gone after the attach, and
			// defaultBBPs.xml was a stand-in); the scan stays as the fallback.
			if (auto fromAttaches = AttachCandidates(a_root); !fromAttaches.empty()) {
				candidates = std::move(fromAttaches);
			}
			// Only the shapes the physics will be built from count (the head's or a weapon's don't).
			std::uint32_t g_unresolved = 0;
			for (const auto& [shape, count] : S().unresolvedShapes) {
				if (std::ranges::any_of(candidates, [&](const Candidate& c) { return IsAttachedUnder(shape, c.model); })) {
					g_unresolved += count;
				}
			}

			const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - S().rootSince).count();
			if (!candidates.empty() && g_unresolved > 0) {
				if (false && waited < kBoneWaitSeconds) {  // the NIF's bone names fill them now (kept for reference)
					logger::info("{}: {} skin bone(s) of the player's shapes aren't set yet ({:.0f} s after the 3D loaded); waiting", Label(), g_unresolved, waited);
					S().waiting = true;
					S().reportedEmpty = true;  // don't list the shapes again
					return;
				}
				logger::info("{}: {} skin bone(s) of the physics' shapes are unset ({:.0f} s after the 3D loaded); filling them from the NIF", Label(), g_unresolved, waited);
			} else if (!candidates.empty()) {
				logger::info("{}: all skin bones set ({:.0f} s after the 3D loaded)", Label(), waited);
			}

			if (candidates.empty()) {
				if (log) {
					logger::info("{}: no physics found (no '{}' extra data, no shape named in defaultBBPs.xml); looking again every {} s", Label(),
						kPhysicsExtraData, kRescanSeconds);
				}
				S().reportedEmpty = true;
				return;
			}

			// As FSMP: a model's own extra data wins; defaultBBPs.xml only covers shapes when nothing names a file.
			const bool haveExtraData = std::ranges::any_of(candidates, [](const Candidate& c) { return c.source.starts_with("extra data"); }) &&
			                           !std::ranges::any_of(candidates, [](const Candidate& c) { return c.source.starts_with("the attach"); });
			if (!candidates.empty() && S().placed) {
				ClearPlacement();  // the placement kept while waiting (selection switch); the build places again
			}
			std::set<std::pair<RE::NiAVObject*, std::string>> seen;
			for (const auto& c : candidates) {
				if (haveExtraData && !c.source.starts_with("extra data")) {
					logger::info("{}: ignoring {} ({}): extra data names the physics", Label(), c.file, c.source);
					continue;
				}
				if (!seen.insert({ c.model, c.file }).second) {
					continue;
				}
				logger::info("{}: building {} from {} (model node '{}')", Label(), c.file, c.source, c.model->name.c_str());
				// The outfit's NIF: skin bone names for the null entries, and the added bones' places.
				const std::vector<std::string> nifShapes = SkinnedShapeNames(c.model);
				const NifInfo* nif = FindNif(c.file, nifShapes, c.nif);
				S().usingNifPlacement = nif && !nif->nodes.empty();
				if (S().usingNifPlacement) {
					PlaceAddedBones(skeleton, *nif, c.model);
				} else {
					logger::warn("{}: no NIF found for {} with all {} skinned shape(s); placing added bones from the bind data and leaving null skin bones unset", Label(), c.file, nifShapes.size());
					FixAddedBones(skeleton, c.model);
				}

				const std::string physicsPath = PhysicsFileFor(S().formID, c.file);
				if (physicsPath != c.file) {
					logger::info("{}: {} replaced by {} (DynamicHDT)", Label(), c.file, physicsPath);
				}
				hdt::DefaultBBP::PhysicsFile_t file{ physicsPath, {} };
				hdt::Fo4SystemCreator creator;
				creator.m_nifBoneNames = nif ? &nif->boneNames : nullptr;
				creator.m_extraNodes = &S().helperByName;  // helper nodes (PlaceAddedBonesFromNif)
				const auto start = std::chrono::steady_clock::now();
				auto system = creator.createOrUpdateSystem(skeleton, c.model, &file, {}, nullptr);
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
				if (!system) {
					logger::warn("{}: {} built nothing (file missing or unreadable, or no bones found; see the lines above)", Label(), c.file);
					continue;
				}

				// An NPC whose skeleton lacks the body's skin bones (DLC05 armor racks: their skeleton has none of the
				// *_skin bones A-Body and TWB hang their SMP bones from) can't be simulated: its chains have nothing to
				// hang from and explode even without collisions (run 35). Keep it placed instead.
				if (!S().isPlayer && creator.m_unknownSkinBones > 0) {
					logger::info("{}: {} skin bone(s) of {}'s shapes aren't in this skeleton (an armor rack?); not simulated, placed only", Label(),
						creator.m_unknownSkinBones, c.file);
					// What the skeleton actually holds (OG test, 19 November 2026: A-Body males missing bones that the
					// skeleton file on disk has).
					{
						std::size_t nodes = 0;
						std::function<void(RE::NiAVObject*)> count = [&](RE::NiAVObject* a_object) {
							if (!a_object) {
								return;
							}
							++nodes;
							if (auto* node = hdt::fo4::castNiNode(a_object)) {
								for (auto& child : hdt::fo4::Children(node)) {
									count(child.get());
								}
							}
						};
						count(skeleton);
						std::string probes;
						for (const char* name : { "Root", "Pelvis", "SPINE1", "LArm_Finger11", "Pelvis_skin", "LButtFat_skin", "Penis_00", "Penis_01" }) {
							probes += std::format(" {}={}", name, hdt::fo4::findNode(skeleton, RE::BSFixedString(name)) ? "yes" : "no");
						}
						std::string children;
						for (auto& child : hdt::fo4::Children(skeleton)) {
							if (child) {
								children += std::format(" '{}'", child->name.c_str());
							}
						}
						logger::info("{}: skeleton '{}' at {:p}: {} node(s);{}; root's children:{}", Label(), skeleton->name.c_str(),
							static_cast<const void*>(skeleton), nodes, probes, children);
					}
					g_unsimulatable.insert(S().formID);
					S().simulate = false;
					S().root = nullptr;
					ClearPlacement();
					return;
				}

				std::size_t dynamic = 0;
				for (auto& bone : system->getBones()) {
					dynamic += bone->m_rig.isStaticOrKinematicObject() ? 0 : 1;
				}
				const auto& t = hdt::Fo4SystemCreator::s_lastTimes;
				logger::info("{}: {} built in {:.1f} ms (read {:.1f}, XML {:.1f}, shapes {:.1f}, the rest {:.1f}): {} bones ({} simulated), {} collision bodies", Label(),
					c.file, ms, t.read, t.xml, t.shapes, std::max(0.0, ms - t.read - t.xml - t.shapes), system->getBones().size(), dynamic, system->meshes().size());
				if (Verbose()) {
					Console::Print(std::format("4SMP: physics on the player from {} ({} bones simulated)", c.file, dynamic));
				}

				// A body's ground plane (A-Body's and TWB's VirtualGround: a square on the Root bone at the feet, shared
				// "public") collides with every other actor too, so an NPC standing a step higher or lower puts an invisible
				// floor through the player's groin or a woman's chest (run 36: the player's penis and Cait's breasts touching
				// "Root(k)" thousands of times while near settlers). Keep ground planes to their own skeleton.
				for (auto& mesh : system->meshes()) {
					auto* body = static_cast<hdt::Fo4Body*>(mesh.get());
					auto lower = [](std::string a_s) {
						std::ranges::transform(a_s, a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
						return a_s;
					};
					bool ground = lower(body->m_name.c_str()).find("ground") != std::string::npos;
					for (const auto& tag : body->m_tags) {
						ground |= lower(tag.c_str()).find("ground") != std::string::npos;
					}
					if (ground && body->m_shared == hdt::Fo4Body::SharedType::SHARED_PUBLIC) {
						body->m_shared = hdt::Fo4Body::SharedType::SHARED_INTERNAL;
						if (Verbose()) logger::info("{}: collision body {} is a ground plane; it collides with this actor only", Label(), body->m_name.c_str());
					}
				}
				if (!S().isPlayer && g_noCollision.contains(S().formID)) {
					for (auto& mesh : system->meshes()) {
						static_cast<hdt::Fo4Body*>(mesh.get())->m_disabled = true;
					}
					logger::info("{}: collisions off for this NPC (its physics kept exploding)", Label());
				}
				ApplyPenisLegsStopgap(system.get());
				LogCollisionFilter(system.get());
				BuildFollow(skeleton, system.get());
				PhysicsWorld::Get()->AddSystem(system.get());
				S().built.push_back({ system, RE::NiPointer<RE::NiAVObject>(c.model), physicsPath });
			}
		}
	}

	namespace
	{
		// Milestone 5: physics for face parts (SMP hair, SMP Head) on the actor's own face nodes (BuildFace). The XML's
		// shape names are the head part NIF's; face generation names the shape after the head part, so each NIF shape
		// name is mapped to it. Bones are looked up in the skeleton, then among the actor's face nodes.
		void BuildFaceSystems(RE::NiAVObject* a_root)
		{
			auto* skeleton = hdt::castNiNode(a_root);
			const auto it = g_faces.find(S().formID);
			if (!skeleton || it == g_faces.end() || it->second.root != a_root || it->second.systemsBuilt) {
				return;
			}
			// The face may have been regenerated since the last look (LooksMenu, barber: the old head part shapes are
			// detached and new ones made); look again so only shapes still on this skeleton are built. (BuildFace may
			// add to g_faces, so the entry is looked up again after it.)
			if (g_faceEditing) {
				return;  // built again when the face editor closes
			}
			BuildFace(a_root);
			auto& face = g_faces[S().formID];
			face.systemsBuilt = true;
			if (!g_facePhysics) {
				return;
			}
			for (const auto& part : face.parts) {
				if (part.xml.empty() || !part.shape || !part.shape->parent || !IsAttachedUnder(part.shape.get(), a_root)) {
					continue;
				}
				const std::string file = PhysicsFileFor(S().formID, part.xml);  // as written in the NIF (Meshes\...), like an outfit's
				hdt::DefaultBBP::PhysicsFile_t physics{ file, {} };
				for (const auto& nifShape : part.nifShapes) {
					physics.second[nifShape].insert(part.shape->name.c_str());
				}
				hdt::Fo4SystemCreator creator;
				creator.m_extraNodes = &face.byName;
				creator.m_nifPositions = &part.nifPositions;
				const auto start = std::chrono::steady_clock::now();
				auto system = creator.createOrUpdateSystem(skeleton, part.shape->parent, &physics, {}, nullptr);
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
				if (!system) {
					logger::warn("{}: face part '{}': {} built nothing (file missing or unreadable, or no bones found; see the lines above)", Label(), part.shape->name.c_str(), file);
					continue;
				}
				std::size_t dynamic = 0;
				for (auto& bone : system->getBones()) {
					auto* fb = static_cast<hdt::Fo4Bone*>(bone.get());
					if (fb->m_rig.isStaticOrKinematicObject()) {
						continue;
					}
					++dynamic;
					auto* node = fb->m_node.get();
					if (face.byName.contains(node->name.c_str()) && node->parent) {
						face.simulated.insert(node);
						S().rest[node] = { node->parent, node->local };
					}
				}
				logger::info("{}: face part '{}': {} built in {:.1f} ms: {} bones ({} simulated), {} collision bodies", Label(), part.shape->name.c_str(),
					file, ms, system->getBones().size(), dynamic, system->meshes().size());
				if (!S().isPlayer && g_noCollision.contains(S().formID)) {
					for (auto& mesh : system->meshes()) {
						static_cast<hdt::Fo4Body*>(mesh.get())->m_disabled = true;
					}
				}
				LogCollisionFilter(system.get());
				PhysicsWorld::Get()->AddSystem(system.get());
				// The shape as the model: when the part goes (another hairstyle), the system is dropped.
				S().built.push_back({ system, RE::NiPointer<RE::NiAVObject>(part.shape.get()), file, true });
			}
		}

		// Placement only (NPCs not simulated): the outfit's added bones hang off Root with an identity local, so a
		// body with SMP bones collapses (pecs and breasts sink, run 32-33) until something places them. Put each on its
		// NIF parent with its NIF local and keep it there every frame: the body's rest shape, without physics.
		bool PlaceOnly(RE::NiAVObject* a_root)
		{
			auto* skeleton = hdt::castNiNode(a_root);
			if (!skeleton) {
				return false;
			}
			for (const auto& c : AttachCandidates(a_root)) {
				const NifInfo* nif = FindNif(c.file, SkinnedShapeNames(c.model), c.nif);
				if (!nif || nif->nodes.empty()) {
					continue;
				}
				PlaceAddedBones(skeleton, *nif, c.model);
			}
			if (S().restOrder.empty()) {
				return false;
			}
			for (auto* node : S().restOrder) {
				const auto& rest = S().rest.at(node);
				S().follow.push_back({ RE::NiPointer<RE::NiNode>(node), RE::NiPointer<RE::NiNode>(rest.anchor), rest.relative });
			}
			S().rootBone = RE::NiPointer<RE::NiNode>(hdt::fo4::findNode(skeleton, RE::BSFixedString("Root")));
			S().placed = S().rootBone.get() != nullptr;
			return S().placed;
		}

		int g_maxActive = 5;                       // smp.maximumActiveSkeletons: the player and up to this many minus one NPCs

		constexpr double kSelectSeconds = 1.0;      // how often the simulated NPCs are chosen again
		// 26 December 2026: in a big group most NPCs are about as far away, and the nearest 20 swapped 633 times in 74
		// minutes (each swap a rebuild, a hitch, and a body that starts again from rest). Longer hold, wider margin.
		constexpr float kNpcKeepBonus = 800.0f;     // selection hysteresis, game units (was 500)
		constexpr double kNpcMinHoldSeconds = 45.0; // (was 15)
		constexpr double kEarlyPlaceSeconds = 0.1;  // a new 3D: face bones and added bones placed this soon (the build waits kScanDelaySeconds)  // an NPC chosen for physics keeps it at least this long while in range
		constexpr float kPlaceDistance = 8000.0f;   // NPCs not simulated but this near get their added bones placed

		RE::NiAVObject* RootOf(const ActorState& a_state)
		{
			return a_state.isPlayer ? PlayerRoot() : AttachHook::Loaded3D(a_state.handle);
		}

		// NPCs whose physics keeps exploding (a corpse in a ragdoll pose, a body the XML doesn't suit) are dropped
		// for a while: more than kQuarantineResets resets within kQuarantineWindow seconds -> kQuarantineSeconds off.
		constexpr int    kQuarantineResets = 3;
		constexpr double kQuarantineWindow = 10.0;
		constexpr double kQuarantineSeconds = 60.0;
		std::unordered_map<std::uint32_t, std::vector<std::chrono::steady_clock::time_point>> g_resetTimes;
		std::unordered_map<std::uint32_t, std::chrono::steady_clock::time_point> g_quarantined;  // until
		// 26 December 2026: an NPC pushed out of the nearest set waits before it can come back, unless it comes near.
		// In a Sim Settlements town the same NPCs went out and back in every few seconds at 1,600-1,800 units
		// (C1007C8D: 84 times in two hours), each time a rebuild and a hitch, for bodies too far away to see jiggle.
		std::unordered_map<std::uint32_t, std::chrono::steady_clock::time_point> g_benchedUntil;
		// 27 December 2026: at most one NPC build a frame. A build runs on the main thread (about 8-12 ms for a body), and
		// two or three landing in one frame (73 frames in 90 minutes) were 20-40 ms stutters as NPCs came into range.
		// The player never waits; an NPC whose turn hasn't come tries again next frame.
		int g_npcBuildsThisFrame = 0;
		std::uint64_t g_buildsDeferred = 0;
		constexpr double kBenchSeconds = 60.0;
		constexpr float kBenchNear = 1000.0f;  // nearer than this, a benched NPC may come back at once

		// After an explosion: the simulated bones of the actor(s) whose bones exploded back on their rest pose, at
		// rest. Only those actors: resetting everyone made the player's penis snap straight and shake whenever a
		// nearby NPC's exploded (run 32).
		// Milestone 4 (culling): the camera, for which NPCs are in view. Its node (TESCamera::cameraNode, +0x20 of
		// F4SE's g_playerCamera) gives the position; which of its rotation's axes points forward is learned in third
		// person, where the player stands in front of the camera (the axis that points from the camera at the player,
		// over 30 frames). Until then, and with culling off, every NPC counts as in view.
		struct Camera
		{
			bool valid = false;
			RE::NiPoint3 position;
			RE::NiPoint3 forward;
		};
		Camera g_camera;
		// The camera's position alone, known before its forward axis is learned (collision distance, solver.collisionDistance).
		RE::NiPoint3 g_cameraPosition;
		bool g_cameraPositionValid = false;
		float g_collisionDistance = 1000.0f;  // 0: every NPC collides
		int g_cameraAxis = -1;  // 0-5: rotation row 0-2 or column 0-2; 6-11: the same, negated
		std::array<int, 12> g_cameraVotes{};

		RE::NiPoint3 CameraAxis(const RE::NiMatrix3& a_r, int a_axis)
		{
			const int k = a_axis % 6;
			const float sign = a_axis >= 6 ? -1.0f : 1.0f;
			if (k < 3) {
				return { a_r.entry[k][0] * sign, a_r.entry[k][1] * sign, a_r.entry[k][2] * sign };
			}
			return { a_r.entry[0][k - 3] * sign, a_r.entry[1][k - 3] * sign, a_r.entry[2][k - 3] * sign };
		}

		void UpdateCamera(RE::NiAVObject* a_playerRoot)
		{
			g_camera.valid = false;
			g_cameraPositionValid = false;
			static REL::Relocation<std::uintptr_t*> singleton{ Offsets::PlayerCamera_Singleton };
			const auto camera = *singleton;
			if (!camera) {
				return;
			}
			auto* node = *reinterpret_cast<RE::NiAVObject* const*>(camera + 0x20);
			if (!node) {
				return;
			}
			const auto& p = node->world.translate;
			g_cameraPosition = p;
			g_cameraPositionValid = true;
			if (g_cameraAxis < 0 && a_playerRoot) {
				const auto& q = a_playerRoot->world.translate;
				RE::NiPoint3 d{ q.x - p.x, q.y - p.y, q.z + 90.0f - p.z };
				const float length = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
				if (length > 80.0f && length < 1000.0f) {  // third person
					d = { d.x / length, d.y / length, d.z / length };
					int best = 0;
					float bestDot = -2.0f;
					for (int axis = 0; axis < 12; ++axis) {
						const auto a = CameraAxis(node->world.rotate, axis);
						const float dot = a.x * d.x + a.y * d.y + a.z * d.z;
						if (dot > bestDot) {
							bestDot = dot;
							best = axis;
						}
					}
					if (bestDot > 0.8f && ++g_cameraVotes[best] >= 30) {
						g_cameraAxis = best;
						logger::info("Culling: the camera looks along its rotation's {} {}{} (learned in third person); NPCs out of view for 1 s leave the physics world",
							best % 6 < 3 ? "row" : "column", best % 3, best >= 6 ? ", negated" : "");
					}
				}
			}
			if (g_cameraAxis < 0) {
				return;
			}
			g_camera = { true, p, CameraAxis(node->world.rotate, g_cameraAxis) };
		}

		bool InView(const RE::NiPoint3& a_position)
		{
			if (!g_cullOffscreen || !g_camera.valid) {
				return true;
			}
			const RE::NiPoint3 v{ a_position.x - g_camera.position.x, a_position.y - g_camera.position.y, a_position.z + 80.0f - g_camera.position.z };
			const float distance = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
			if (distance < 300.0f) {
				return true;  // beside the player (a companion): kept, whatever the camera does
			}
			const auto& f = g_camera.forward;
			return (v.x * f.x + v.y * f.y + v.z * f.z) / distance > 0.34f;  // within about 70 degrees of the view direction
		}

		void ResetAfterExplosion(std::chrono::steady_clock::time_point a_now)
		{
			++g_systemResets;
			std::vector<std::uint32_t> quarantine;
			for (auto& [id, state] : g_actors) {
				std::set<std::string> explodedBones;
				for (const auto& b : state.built) {
					for (auto& bone : b.system->getBones()) {
						auto* fb = static_cast<hdt::Fo4Bone*>(bone.get());
						if (fb->m_exploded) {
							explodedBones.insert(fb->m_name.c_str());
						}
						fb->m_exploded = false;
					}
				}
				if (explodedBones.empty()) {
					continue;
				}
				g_current = &state;
				// Diagnostic (run 34): what those bones were touching in the step that blew up, with the solver's impulses.
				// The first 40, or every one with the verbose log.
				static int s_explosionsLogged = 0;
				if (s_explosionsLogged < 40 || logger::Verbose()) {
					++s_explosionsLogged;
					std::string names;
					for (const auto& n : explodedBones) {
						names += (names.empty() ? "" : ", ") + n;
					}
					logger::info("{}: explosion of {}; their contacts in that step:{}", Label(), names, PhysicsWorld::Get()->StepContactsInvolving(explodedBones));
				}
				// Bullet disables ("breaks") a constraint whose impulse reaches its breaking threshold (infinite by
				// default); an exploded step gives infinite impulses, so the joints would stay off for good and the
				// bones fall freely (run 25). Turn every constraint between a simulated bone and anything back on.
				int reenabled = 0;
				for (const auto& b : S().built) {
					reenabled += b.system->ReenableConstraints();
				}
				if (reenabled) {
					static int s_logged = 0;
					if (s_logged < 20) {
						++s_logged;
						logger::warn("{}: {} constraint(s) had been disabled (broken) by the explosion; turned back on", Label(), reenabled);
					}
				}
				// A rejected (exploded) pose leaves its neighbours strained; resetting one bone onto its last
				// written pose kept the chain wild (run 22). Put every simulated bone back on its rest pose beside
				// its anchor, at rest, and let it settle again.
				for (const auto& b : S().built) {
					for (auto& bone : b.system->getBones()) {
						auto* fb = static_cast<hdt::Fo4Bone*>(bone.get());
						if (fb->m_rig.isStaticOrKinematicObject()) {
							continue;
						}
						if (const auto it = S().rest.find(fb->m_node.get()); it != S().rest.end() && fb->m_node->parent) {
							const auto world = hdt::fo4::Compose(it->second.anchor->world, it->second.relative);
							fb->m_node->local = hdt::fo4::LocalFromWorld(fb->m_node->parent->world, world);
							fb->m_node->world = world;
						}
						fb->readTransform(hdt::RESET_PHYSICS);
					}
				}
				if (!state.isPlayer) {
					auto& times = g_resetTimes[id];
					times.push_back(a_now);
					std::erase_if(times, [&](auto t) { return std::chrono::duration<double>(a_now - t).count() > kQuarantineWindow; });
					if (static_cast<int>(times.size()) > kQuarantineResets) {
						quarantine.push_back(id);
					}
				}
			}
			for (const auto id : quarantine) {
				g_current = &g_actors[id];
				const auto until = a_now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(kQuarantineSeconds));
				if (!g_noCollision.contains(id)) {
					Drop(std::format("exploded more than {} times in {:.0f} s; rebuilding without collisions for {:.0f} s", kQuarantineResets, kQuarantineWindow, kQuarantineSeconds));
					g_noCollision[id] = until;
					S().root = nullptr;  // rebuild
				} else {
					Drop(std::format("exploded more than {} times in {:.0f} s even without collisions; placed only, for {:.0f} s", kQuarantineResets, kQuarantineWindow, kQuarantineSeconds));
					g_quarantined[id] = until;
					S().simulate = false;
					S().root = nullptr;
					ClearPlacement();
				}
				g_resetTimes.erase(id);
			}
		}

		std::chrono::steady_clock::duration Seconds(double a_seconds)
		{
			return std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(a_seconds));
		}

		// Diagnostic (run 33): how far a few skeleton bones move per frame, as 4SMP reads them. The contacts that
		// fling the penis and the breasts come from kinematic leg and pelvis bones; if their world transforms are
		// only refreshed every other frame (or late), their speeds come out 0 and then double, and every contact
		// with them is a hammer blow. Logs every 10 s: per-frame displacement (units) over the last 24 frames.
		void TrackMotion(RE::NiAVObject* a_root, std::chrono::steady_clock::time_point a_now)
		{
			static RE::NiAVObject* s_root = nullptr;
			static std::array<RE::NiNode*, 4> s_nodes{};
			static std::array<RE::NiPoint3, 4> s_last{};
			static std::array<std::vector<float>, 4> s_moves;
			static int s_frames = 0, s_still[4]{};
			static auto s_next = a_now + std::chrono::seconds(10);
			static int s_logged = 0;
			constexpr std::array kNames{ "Root", "Pelvis", "RLeg_Calf", "Penis_01" };
			if (a_root != s_root) {
				s_root = a_root;
				auto* skeleton = hdt::castNiNode(a_root);
				for (std::size_t i = 0; i < kNames.size(); ++i) {
					s_nodes[i] = skeleton ? hdt::fo4::findNode(skeleton, RE::BSFixedString(kNames[i])) : nullptr;
					s_last[i] = s_nodes[i] ? s_nodes[i]->world.translate : RE::NiPoint3{};
					s_moves[i].clear();
					s_still[i] = 0;
				}
				s_frames = 0;
				return;
			}
			++s_frames;
			for (std::size_t i = 0; i < kNames.size(); ++i) {
				if (!s_nodes[i]) {
					continue;
				}
				const auto& w = s_nodes[i]->world.translate;
				const float d = std::sqrt((w.x - s_last[i].x) * (w.x - s_last[i].x) + (w.y - s_last[i].y) * (w.y - s_last[i].y) + (w.z - s_last[i].z) * (w.z - s_last[i].z));
				s_last[i] = w;
				s_moves[i].push_back(d);
				if (s_moves[i].size() > 24) {
					s_moves[i].erase(s_moves[i].begin());
				}
				s_still[i] += d == 0.0f ? 1 : 0;
			}
			if (a_now >= s_next && s_logged < 30) {
				s_next = a_now + std::chrono::seconds(10);
				++s_logged;
				std::string line;
				for (std::size_t i = 0; i < kNames.size(); ++i) {
					if (!s_nodes[i]) {
						continue;
					}
					line += std::format(" {} (unchanged in {} of {} frames):", kNames[i], s_still[i], s_frames);
					for (float m : s_moves[i]) {
						line += std::format(" {:.2f}", m);
					}
					line += ";";
					s_still[i] = 0;
				}
				s_frames = 0;
				logger::info("Player motion per frame:{}", line);
			}
		}

		// Milestone 5 groundwork (run 37): the player's head as Fallout 4 builds it. Logs every BSFaceGenNiNode subtree
		// (names, classes, string extra data such as "HDT Skinned Mesh Physics Object", skinned shapes and where their
		// bones are), and every node of the 3D parked more than 5,000 units from the root: SMP Head's face bones (not in
		// the skeleton) are suspected to sit at the world origin, which would stretch the player's bounds to ~35,000
		// units (run 37) and keep the player faded after the camera pulls in.
		void DumpHeadAndStrays(RE::NiAVObject* a_root)
		{
			const auto& r = a_root->world.translate;
			auto dist = [&](const RE::NiPoint3& a_p) {
				return std::sqrt((a_p.x - r.x) * (a_p.x - r.x) + (a_p.y - r.y) * (a_p.y - r.y) + (a_p.z - r.z) * (a_p.z - r.z));
			};
			auto extras = [](RE::NiAVObject* a_o) {
				std::string out;
				if (a_o->extra) {
					for (const auto& entry : a_o->extra->extra) {
						auto* data = entry.get();
						if (!data) {
							continue;
						}
						out += std::format(" [{} {}", hdt::fo4::ClassName(data), data->name.c_str());
						if (hdt::fo4::IsKindOf(data, ".?AVNiStringExtraData@@"sv)) {
							out += std::format(" = '{}'", static_cast<RE::NiStringExtraData*>(data)->GetValue().c_str());
						}
						out += "]";
					}
				}
				return out;
			};
			int strays = 0;
			std::function<void(RE::NiAVObject*, int, bool)> walk = [&](RE::NiAVObject* a_o, int a_depth, bool a_inFace) {
				if (!a_o || a_depth > 40) {
					return;
				}
				const bool face = a_inFace || hdt::fo4::IsKindOf(a_o, ".?AVBSFaceGenNiNode@@"sv);
				const float d = dist(a_o->world.translate);
				if (d > 5000.0f && strays < 40) {
					++strays;
					logger::info("Head dump: stray {} '{}' (parent '{}') at {:.0f} units from the root", hdt::fo4::ClassName(a_o), a_o->name.c_str(),
						a_o->parent ? a_o->parent->name.c_str() : "", d);
				}
				if (face) {
					std::string line = std::format("Head dump: {}{} '{}' at {:.0f}{}", std::string(std::min(a_depth, 12) * 2, ' '), hdt::fo4::ClassName(a_o), a_o->name.c_str(), d, extras(a_o));
					if (auto* tri = hdt::castBSTriShape(a_o)) {
						hdt::fo4::SkinnedShape skinned;
						if (hdt::fo4::ReadSkinnedShape(tri, skinned, false).empty()) {
							line += std::format("; skinned, {} bones:", skinned.bones.size());
							for (const auto& b : skinned.bones) {
								line += b.node ? std::format(" {}@{:.0f}", b.node->name.c_str(), dist(b.node->world.translate)) : std::string{ " (null)" };
							}
						}
					}
					logger::info("{}", line);
				}
				if (auto* n = hdt::castNiNode(a_o)) {
					for (auto& child : hdt::fo4::Children(n)) {
						walk(child.get(), a_depth + 1, face);
					}
				}
			};
			walk(a_root, 0, false);
			logger::info("Head dump: done ({} stray node(s) over 5,000 units from the root)", strays);
		}

		// Diagnostic (run 36, the vanishing player): each frame, the player's 3D root and the built model's bounds and
		// culled flag; logs when either turns odd (radius over 1,000 units or not finite, center over 500 units from
		// the root, culled) and when it turns normal again, with the farthest simulated bone at that moment.
		void WatchVisibility(RE::NiAVObject* a_root, std::chrono::steady_clock::time_point)
		{
			static bool s_odd = false;
			static int s_logged = 0;
			static bool s_dumpedOnce = false;
			if (!s_dumpedOnce) {
				s_dumpedOnce = true;
				DumpHeadAndStrays(a_root);
			}
			auto describe = [&](RE::NiAVObject* a_o, const char* a_what, bool& a_bad) {
				const auto& b = a_o->worldBound;
				const auto& c = b.center;
				const auto& r = a_root->world.translate;
				const float off = std::sqrt((c.x - r.x) * (c.x - r.x) + (c.y - r.y) * (c.y - r.y) + (c.z - r.z) * (c.z - r.z));
				const bool bad = !std::isfinite(b.fRadius) || !std::isfinite(off) || b.fRadius > 1000.0f || off > 500.0f || a_o->GetAppCulled();
				a_bad |= bad;
				return std::format(" {} radius {:.0f}, center {:.0f} from the root{};", a_what, b.fRadius, off, a_o->GetAppCulled() ? ", culled" : "");
			};
			bool bad = false;
			std::string line = describe(a_root, "3D", bad);
			for (const auto& b : S().built) {
				if (b.model) {
					line += describe(b.model.get(), "model", bad);
				}
			}
			if (bad != s_odd && s_logged < 40) {
				++s_logged;
				float farthest = 0.0f;
				std::string farthestName;
				for (const auto& b : S().built) {
					for (auto& bone : b.system->getBones()) {
						auto* fb = static_cast<hdt::Fo4Bone*>(bone.get());
						if (fb->m_rig.isStaticOrKinematicObject() || !fb->m_node) {
							continue;
						}
						const auto& w = fb->m_node->world.translate;
						const auto& r = a_root->world.translate;
						const float d = std::sqrt((w.x - r.x) * (w.x - r.x) + (w.y - r.y) * (w.y - r.y) + (w.z - r.z) * (w.z - r.z));
						if (!(d <= farthest)) {
							farthest = d;
							farthestName = fb->m_name.c_str();
						}
					}
				}
				logger::warn("Player visibility: {}:{} farthest simulated bone node {} at {:.0f} units from the root",
					bad ? "bounds turned odd" : "bounds normal again", line, farthestName, farthest);
				static int s_dumps = 0;
				if (bad && s_dumps < 3) {
					++s_dumps;
					DumpHeadAndStrays(a_root);
				}
			}
			s_odd = bad;
		}

		// The face's physics alone is dropped, and built again on this actor's next turn; the body's goes on.
		void DropFaceSystems(std::string_view a_why, std::chrono::steady_clock::time_point a_now)
		{
			const bool body = std::ranges::any_of(S().built, [](const Built& b) { return !b.face; });
			const bool any = std::ranges::any_of(S().built, [](const Built& b) { return b.face; });
			const bool hadPhysics = body || any;  // without any, the first build's settling time stands
			if (S().suspended || (any && !body)) {
				Drop(a_why);  // out of view (its systems aren't in the world), or nothing but a face
			} else {
				for (auto it = S().built.begin(); it != S().built.end();) {
					if (it->face) {
						PhysicsWorld::Get()->RemoveSystem(it->system.get());
						it = S().built.erase(it);
					} else {
						++it;
					}
				}
				ForgetFaceSystems();
			}
			if (S().simulate && hadPhysics) {
				S().nextCheck = a_now;  // also when no face system was there: the new part may have come after the last look
			}
		}

		// One actor's frame: rebuild on a new physics attach or a new 3D, keep the kinematic added bones on their
		// NIF parents, build when due, drop what's no longer attached. g_current is a_state.
		void UpdateActor(ActorState& a_state, RE::NiAVObject* a_root, std::uint32_t a_generation, const hdt::DefaultBBPList& a_defaults, std::chrono::steady_clock::time_point a_now)
		{
			g_current = &a_state;
			// Milestone 5: face bones outside the scene graph, for every actor handled here (player, simulated, placed).
			if (a_root != S().headCheckedRoot) {
				S().headCheckedRoot = a_root;
				S().headCheckAt = a_now + Seconds(kScanDelaySeconds);
				// 6 December 2026: a new 3D (leaving workshop mode reloads the player's) showed a stretched face and
				// unplaced breasts/penis for the second before the build. Place them after kEarlyPlaceSeconds; the
				// face check at kScanDelaySeconds and the build still run as before.
				S().earlyAt = a_now + Seconds(kEarlyPlaceSeconds);
				S().earlyDone = false;
			}
			if (a_root && !S().earlyDone && a_now >= S().earlyAt) {
				S().earlyDone = true;
				BuildFace(a_root);
				if (S().simulate && S().built.empty() && !S().placed && a_root == S().root) {
					PlaceOnly(a_root);  // held by ApplyFollow until the build, which clears it
				}
			}
			// 2 January 2027: the game rebuilds NPCs' faces in place (27 times in 35 minutes, the same NPC up to three times in
			// six seconds). The new face is skinned to the head part's shared bones, which belong to no actor, so it stretched
			// until 4SMP looked again: a second for a simulated NPC, never for a placed one. A head part that's gone is now
			// noticed at once, the new one looked for every frame, and every face looked at twice a second besides.
			if (a_root && !g_faceEditing) {
				if (const auto it = g_faces.find(S().formID); it != g_faces.end() && it->second.root == a_root &&
					std::ranges::any_of(it->second.parts, [&](const FacePart& p) { return !IsAttachedUnder(p.shape.get(), a_root); })) {
					DropFaceSystems("the game rebuilt the face", a_now);
					S().faceLostAt = a_now;
					S().headCheckAt = a_now;
					++g_facesRebuilt;
				}
			}
			if (a_root && S().headCheckAt.time_since_epoch().count() && a_now >= S().headCheckAt) {
				if (BuildFace(a_root) > 0 && S().simulate && Face().systemsBuilt) {
					DropFaceSystems("a face part with physics appeared", a_now);  // a new hairstyle: only the face's physics is rebuilt
				}
				const auto& face = Face();
				if (!face.parts.empty()) {
					S().faceLostAt = {};
					S().headCheckAt = a_now + Seconds(0.5);
				} else if (S().faceLostAt.time_since_epoch().count() && a_now - S().faceLostAt < Seconds(5.0)) {
					S().headCheckAt = a_now;  // next frame
				} else {
					S().headCheckAt = a_now + Seconds(face.faceNode ? 1.0 : 3.0);  // no head part needing 4SMP (yet); creatures have no face node
				}
			}
			if (a_root) {
				UpdateFaceNodes(a_root);
			}
			if (!S().simulate) {
				if (a_generation != S().generation || a_root != S().root) {
					S().generation = a_generation;
					S().root = a_root;
					ClearPlacement();
					S().nextCheck = a_now + Seconds(kScanDelaySeconds);
					return;
				}
				if (!a_root) {
					return;
				}
				if (S().placed) {
					ApplyFollow();
				} else if (a_now >= S().nextCheck) {
					if (!PlaceOnly(a_root)) {
						S().nextCheck = a_now + Seconds(kRescanSeconds);
					}
				}
				return;
			}
			// Milestone 4: a new third-person attach that names physics (outfit change, 3D reload) rebuilds once
			// the attach settles.
			if (a_generation != S().generation) {
				S().generation = a_generation;
				if (S().built.empty() && S().placed) {
					ClearPlacement();  // the placement held until the build (new 3D, selection switch) may point at the old outfit's nodes
				}
				if (a_root == S().root) {
					Drop("a physics outfit attached");
					S().reportedEmpty = false;
					S().nextCheck = a_now + Seconds(kScanDelaySeconds);
				}
			}
			if (a_root != S().root) {
				Drop(S().isPlayer ? "the player's 3D changed" : "the NPC's 3D changed");
				ClearPlacement();  // a placement held until the build belongs to the old 3D
				S().root = a_root;
				S().rootSince = a_now;
				S().reportedEmpty = false;
				S().nextCheck = a_now + Seconds(kScanDelaySeconds);
				return;
			}
			if (a_root && !S().built.empty()) {
				// Every frame: a model taken off (outfit removed) drops its physics at once.
				for (const auto& b : S().built) {
					if (!IsAttachedUnder(b.model.get(), a_root)) {
						Drop(std::format("'{}' is no longer attached", b.model->name.c_str()));
						S().reportedEmpty = false;
						S().nextCheck = a_now + Seconds(kScanDelaySeconds);
						return;
					}
				}
				ApplyFollow();  // every frame, before the physics reads the skeleton
				if (S().isPlayer) {
					if (logger::Verbose()) {  // diagnostics (runs 33-37)
						TrackMotion(a_root, a_now);
						WatchVisibility(a_root, a_now);
					}
				} else {
					// 26 December 2026 (crowds): far from the camera, the NPC's systems skip collisions; the bones still
					// swing. 100 units of slack stop an NPC at the edge from switching every frame.
					if (g_cameraPositionValid) {
						const auto& q = a_root->world.translate;
						const float dx = q.x - g_cameraPosition.x, dy = q.y - g_cameraPosition.y, dz = q.z - g_cameraPosition.z;
						const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
						for (const auto& b : S().built) {
							auto* system = b.system.get();
							const bool off = g_collisionDistance > 0.0f &&
							                 distance > g_collisionDistance + (system->m_collisionOff ? -100.0f : 0.0f);
							system->m_collisionOff = off;
						}
					}
					// Culling: out of view for a second, the NPC's systems leave the world (kept built); back in view,
					// they return and start again from the current pose (FSMP's re-initialisation on AddSystem).
					static int s_logged = 0;
					if (InView(a_root->world.translate)) {
						S().outOfViewSince = {};
						if (S().suspended) {
							// Back to only the kinematic added bones following; the simulated ones start from where the
							// rest placement left them (their rest pose on the body).
							S().follow = std::move(S().followBeforeSuspend);
							S().followBeforeSuspend.clear();
							for (const auto& b : S().built) {
								PhysicsWorld::Get()->AddSystem(b.system.get());
							}
							S().suspended = false;
							if (s_logged < 40) {
								++s_logged;
								logger::info("{}: back in view; physics resumed", Label());
							}
						}
					} else if (!S().suspended) {
						if (!S().outOfViewSince.time_since_epoch().count()) {
							S().outOfViewSince = a_now;
						} else if (a_now - S().outOfViewSince > std::chrono::seconds(1)) {
							for (const auto& b : S().built) {
								PhysicsWorld::Get()->RemoveSystem(b.system.get());
							}
							// 6 December 2026: suspended, the simulated added bones (TWB's breasts, A-Body's penis, under
							// Root) were left at their last place relative to Root and stayed behind as the body moved
							// (seen at the edge of view). While suspended, every added bone follows its NIF parent at rest.
							if (!S().restOrder.empty()) {
								S().followBeforeSuspend = S().follow;
								S().follow.clear();
								for (auto* node : S().restOrder) {
									const auto& rest = S().rest.at(node);
									S().follow.push_back({ RE::NiPointer<RE::NiNode>(node), RE::NiPointer<RE::NiNode>(rest.anchor), rest.relative });
								}
							}
							S().suspended = true;
							if (s_logged < 40) {
								++s_logged;
								logger::info("{}: out of view; physics suspended", Label());
							}
						}
					}
				}
			}
			if (a_root && S().built.empty() && S().placed) {
				ApplyFollow();  // switched to simulated: the placement holds until the physics is built
			}
			if (!a_root || a_now < S().nextCheck) {
				return;
			}

			if (S().built.empty()) {
				if (!S().isPlayer) {
					if (g_npcBuildsThisFrame > 0) {
						++g_buildsDeferred;
						return;  // nextCheck unchanged: next frame
					}
					++g_npcBuildsThisFrame;
				}
				// NPCs: only what the attach hook saw (the scan's defaultBBPs.xml fallback is for the player).
				static const hdt::DefaultBBPList kNone{};
				Scan(a_root, S().isPlayer ? a_defaults : kNone);
				if (S().simulate) {
					BuildFaceSystems(a_root);
				}
				S().nextCheck = a_now + Seconds(S().waiting ? 1.0 : (S().built.empty() ? kRescanSeconds : kAttachCheckSeconds));
				return;
			}

			if (S().isPlayer && logger::Verbose()) {
				static int dumps = 0;
				static auto nextDump = a_now;
				if (dumps < 12 && a_now >= nextDump) {
					for (const auto& b : S().built) {
						DumpGeometry(b);
					}
					++dumps;
					nextDump = a_now + std::chrono::seconds(dumps < 2 ? 2 : 10);
				}
			}

			BuildFaceSystems(a_root);  // face parts found after the outfit's physics was built
			S().nextCheck = a_now + Seconds(kAttachCheckSeconds);
		}

		// Milestone 4: which NPCs are simulated: those the attach hook saw with physics, with 3D loaded, within
		// g_npcDistance of the player, nearest first, up to g_maxActive - 1. The rest are dropped.
		void SelectNpcs(RE::NiAVObject* a_playerRoot, const std::vector<AttachHook::PhysicsActor>& a_actors, std::chrono::steady_clock::time_point a_now)
		{
			std::erase_if(g_quarantined, [&](const auto& e) { return a_now >= e.second; });
			std::erase_if(g_noCollision, [&](const auto& e) { return a_now >= e.second; });
			std::erase_if(g_benchedUntil, [&](const auto& e) { return a_now >= e.second; });
			struct Near
			{
				float rank;
				float distance;
				const AttachHook::PhysicsActor* actor;
				const char* why = "";  // 27 December 2026: why a placed NPC isn't simulated, for the drop line
			};
			std::vector<Near> simulate, place;
			if (a_playerRoot) {
				const auto& p = a_playerRoot->world.translate;
				for (const auto& a : a_actors) {
					if (a.formID == 0x14) {
						continue;
					}
					auto* root = AttachHook::Loaded3D(a.handle);
					static std::unordered_set<std::uint32_t> s_reported;
					if (!root) {
						if (s_reported.size() < 400 && s_reported.insert(a.formID).second) {
							logger::info("NPC {:08X} physics: seen with a physics attach, but its 3D isn't loaded (handle {:08X})", a.formID, a.handle);
						}
						continue;
					}
					const auto& q = root->world.translate;
					const float d = std::sqrt((p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + (p.z - q.z) * (p.z - q.z));
					if (s_reported.size() < 400 && s_reported.insert(a.formID).second) {
						logger::info("NPC {:08X} physics: seen with a physics attach, 3D '{}' ({}) {:.0f} units from the player", a.formID, root->name.c_str(), hdt::fo4::ClassName(root), d);
					}
					// Hysteresis: an NPC already simulated keeps its place until it is kNpcKeepBonus farther than
					// a newcomer, and up to g_npcDistance + kNpcKeepBonus away (run 32: 303 drops and rebuilds as
					// NPCs crossed the 2,000-unit line or swapped places in the nearest four).
					const auto it = g_actors.find(a.formID);
					const bool active = it != g_actors.end() && it->second.simulate;
					// 6 December 2026: with the player moving through a town, NPCs a few hundred units apart still swapped
					// every few seconds (110 swaps to placed in 25 minutes), each rebuild restarting their physics. A newly
					// chosen NPC now keeps physics for kNpcMinHoldSeconds while it stays in range.
					const bool held = active && a_now - it->second.simulatedSince < Seconds(kNpcMinHoldSeconds);
					// smp.skipDeadActors (16 December 2026): corpses' penis chains exploded over and over, with
					// collisions off too. A dead NPC within reach is only placed, so its body keeps its shape.
					const bool dead = g_skipDeadActors && AttachHook::IsDeadActor(a.handle);
					if (dead) {
						static std::unordered_set<std::uint32_t> s_deadReported;
						if (s_deadReported.size() < 400 && s_deadReported.insert(a.formID).second) {
							logger::info("NPC {:08X} physics: dead; only placed (smp.skipDeadActors)", a.formID);
						}
					}
					const bool benched = !active && d > kBenchNear && g_benchedUntil.contains(a.formID);
					// 27 December 2026: a held NPC keeps its place out to twice the reach (a one-frame jump in its
					// distance shouldn't cost a rebuild); in a town, NPCs were dropped 3 s after being chosen with
					// slots free.
					const float reach = g_npcDistance + (held ? g_npcDistance + kNpcKeepBonus : active ? kNpcKeepBonus : 0.0f);
					const char* why = dead                                  ? "dead" :
					                  benched                               ? "benched" :
					                  !g_npcPhysics                         ? "NPC physics off" :
					                  g_quarantined.contains(a.formID)      ? "quarantined" :
					                  g_unsimulatable.contains(a.formID)    ? "can't be simulated" :
					                  g_maxActive <= 1                      ? "no NPC slots" :
					                  d > reach                             ? "out of reach" :
					                                                          nullptr;
					if (!why) {
						simulate.push_back({ held ? -1.0f : active ? std::max(0.0f, d - kNpcKeepBonus) : d, d, &a });
					} else if (d <= kPlaceDistance) {
						place.push_back({ d, d, &a, why });
					}
				}
				std::ranges::sort(simulate, {}, &Near::rank);
				if (simulate.size() > static_cast<std::size_t>(std::max(0, g_maxActive - 1))) {
					// The rest are placed, so their bodies keep their shape.
					for (auto i = simulate.begin() + (g_maxActive - 1); i != simulate.end(); ++i) {
						i->why = "not among the nearest";
						place.push_back(*i);
					}
					simulate.resize(g_maxActive - 1);
				}
			}

			std::map<std::uint32_t, bool> chosen;  // form ID -> simulate
			auto take = [&](const Near& a_near, bool a_simulate) {
				const auto* a = a_near.actor;
				chosen[a->formID] = a_simulate;
				auto [it, added] = g_actors.try_emplace(a->formID);
				auto& state = it->second;
				if (added) {
					state.formID = a->formID;
					state.handle = a->handle;
					state.generation = a->generation;
					state.simulate = a_simulate;
					state.simulatedSince = a_now;
					if (a_simulate) {
						logger::info("NPC {:08X} physics: selected (about {:.0f} units from the player){}", a->formID, a_near.distance,
							g_noCollision.contains(a->formID) ? ", without collisions" : "");
					}
				} else if (state.simulate != a_simulate) {
					g_current = &state;
					Drop(a_simulate ? std::string{ "now simulated" } :
					                  std::format("now only placed: {}, {:.0f} units from the player", a_near.why, a_near.distance));
					if (!a_simulate) {
						g_benchedUntil[a->formID] = a_now + Seconds(kBenchSeconds);
					}
					state.simulate = a_simulate;
					state.simulatedSince = a_now;
					// 6 December 2026: the switch left the body's added bones (breasts, penis) unplaced for a second
					// (they stayed behind as the body moved). The 3D is already loaded: place them now when switching to
					// placed, and keep the placement following until the physics is built when switching to simulated.
					auto* root = RootOf(state);
					if (!a_simulate) {
						ClearPlacement();
						if (root && PlaceOnly(root)) {
							state.root = root;
							state.generation = a->generation;
						} else {
							ClearPlacement();
							state.root = nullptr;  // re-place
						}
					} else if (root && state.placed && root == state.root) {
						state.rootSince = a_now;
						state.nextCheck = a_now + Seconds(kScanDelaySeconds);
					} else {
						ClearPlacement();
						state.root = nullptr;  // rebuild
					}
					if (a_simulate) {
						logger::info("NPC {:08X} physics: selected (about {:.0f} units from the player){}", a->formID, a_near.distance,
							g_noCollision.contains(a->formID) ? ", without collisions" : "");
					}
				}
			};
			for (const auto& n : simulate) {
				take(n, true);
			}
			for (const auto& n : place) {
				take(n, false);
			}
			for (auto it = g_actors.begin(); it != g_actors.end();) {
				if (!it->second.isPlayer && !chosen.contains(it->first)) {
					g_current = &it->second;
					Drop("too far or unloaded");
					if (it->second.simulate) {
						logger::info("NPC {:08X} physics: deselected", it->first);
					}
					it = g_actors.erase(it);
				} else {
					++it;
				}
			}
		}
	}

	void SetSkipDeadActors(bool a_skip)
	{
		std::scoped_lock lock(Lock());
		g_skipDeadActors = a_skip;
	}

	void SetCollisionDistance(float a_distance)
	{
		g_collisionDistance = std::max(0.0f, a_distance);  // at startup, before the frame hook steps (as SetMaxActive)
		if (g_collisionDistance > 0.0f) {
			logger::info("Actor physics: NPCs more than {:.0f} units from the camera skip collisions", g_collisionDistance);
		} else {
			logger::info("Actor physics: every simulated NPC collides, however far");
		}
	}

	void SetMaxActive(int a_maxActive)
	{
		g_maxActive = std::max(1, a_maxActive);
		logger::info("Actor physics: the player and up to {} NPC(s) within {:.0f} units are simulated", g_maxActive - 1, g_npcDistance);
	}

	namespace
	{
		std::recursive_mutex g_lock;  // DynamicHDT script calls against the frame's work and step

		// The lock, then no step running (25 December 2026: the step runs on a worker thread; anything that reads or
		// changes the physics world from here waits for it. The frame hook launches steps only under g_lock, so none
		// can start while this is held.)
		struct WorldGuard
		{
			std::scoped_lock<std::recursive_mutex> lock{ g_lock };
			WorldGuard() { PhysicsWorld::Get()->WaitIdle(); }
		};
	}

	std::recursive_mutex& Lock()
	{
		return g_lock;
	}

	void Update(const hdt::DefaultBBPList& a_defaults)
	{
		WorldGuard guard;
		const auto now = std::chrono::steady_clock::now();
		g_npcBuildsThisFrame = 0;
		{
			static auto s_nextReport = now + std::chrono::seconds(60);
			if (now >= s_nextReport) {
				s_nextReport = now + std::chrono::seconds(60);
				if (g_buildsDeferred > 0) {
					logger::info("Actor physics: an NPC build waited for the next frame {} time(s) in the last minute (one build a frame)", g_buildsDeferred);
					g_buildsDeferred = 0;
				}
				if (g_facesRebuilt > 0) {
					logger::info("Actor physics: the game rebuilt {} face(s) in place in the last minute; their bones were pointed at the actor again", g_facesRebuilt);
					g_facesRebuilt = 0;
				}
				if (g_faceNodesPutBack > 0) {
					logger::info("Actor physics: {} stranded face node(s) put back on their parents in the last minute", g_faceNodesPutBack);
					g_faceNodesPutBack = 0;
				}
			}
		}

		auto& player = g_actors[0x14];
		player.formID = 0x14;
		player.isPlayer = true;

		auto actors = AttachHook::PhysicsActors();
		auto generationOf = [&](std::uint32_t a_formID) {
			for (const auto& a : actors) {
				if (a.formID == a_formID) {
					return a.generation;
				}
			}
			return 0u;
		};

		auto* playerRoot = PlayerRoot();
		UpdateCamera(playerRoot);
		static auto nextSelect = now;
		if (now >= nextSelect) {
			// Milestone 5: NPCs without a physics outfit whose face has physics (SMP hair), within reach.
			if (playerRoot) {
				const auto& p = playerRoot->world.translate;
				for (const auto& other : AttachHook::OtherActors()) {
					if (other.formID == 0x14) {
						continue;
					}
					auto* root = AttachHook::Loaded3D(other.handle);
					if (!root) {
						continue;
					}
					const auto& q = root->world.translate;
					const float d = std::sqrt((p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + (p.z - q.z) * (p.z - q.z));
					if (d <= kPlaceDistance && FaceHasPhysics(other.formID, root)) {  // beyond the physics' reach too: unplaced, the face stretches
						actors.push_back(other);
					}
				}
			}
			SelectNpcs(playerRoot, actors, now);
			nextSelect = now + Seconds(kSelectSeconds);
		}

		if (hdt::Fo4Bone::TakeExplosion()) {
			ResetAfterExplosion(now);
		}

		for (auto& [id, state] : g_actors) {
			UpdateActor(state, state.isPlayer ? playerRoot : RootOf(state), generationOf(id), a_defaults, now);
		}
		g_current = &g_actors[0x14];
	}

	void RefreshAnimated()
	{
		auto* const before = g_current;
		for (auto& [id, state] : g_actors) {
			if (state.built.empty() || state.suspended || !state.root) {
				continue;
			}
			auto* root = RootOf(state);
			if (root != state.root) {
				continue;  // a new 3D: Update drops this actor's physics
			}
			g_current = &state;
			UpdateFaceNodes(root, true);
			ApplyFollow();
		}
		g_current = before;
	}

	std::uint32_t TakeSystemResets()
	{
		const auto n = g_systemResets;
		g_systemResets = 0;
		return n;
	}

	std::string Status()
	{
		std::string out;
		int npcs = 0;
		for (const auto& [id, state] : g_actors) {
			std::size_t bones = 0, dynamic = 0;
			for (const auto& b : state.built) {
				for (auto& bone : b.system->getBones()) {
					++bones;
					dynamic += bone->m_rig.isStaticOrKinematicObject() ? 0 : 1;
				}
			}
			if (state.isPlayer) {
				out = state.built.empty() ? std::string{ "no physics on the player yet" } :
				                            std::format("player physics: {} system(s), {} bones ({} simulated)", state.built.size(), bones, dynamic);
			} else if (!state.built.empty()) {
				++npcs;
			}
		}
		return std::format("{}; {} NPC(s) simulated", out.empty() ? "no physics on the player yet" : out, npcs);
	}
	// --- Milestone 5: DynamicHDT (Papyrus.cpp) and settings ---

	namespace
	{
		ActorState* Find(std::uint32_t a_formID)
		{
			const auto it = g_actors.find(a_formID);
			return it == g_actors.end() ? nullptr : &it->second;
		}

		bool SamePath(const std::string& a, const std::string& b)
		{
			return LowerPath(a) == LowerPath(b);
		}

		// Rebuilds the actor's physics on its next frame (keeps the actor selected).
		void Rebuild(ActorState& a_state, std::string_view a_why)
		{
			g_current = &a_state;
			Drop(a_why);
			a_state.nextCheck = std::chrono::steady_clock::now();
			a_state.root = nullptr;  // as a new 3D: rescan, face systems again
			a_state.headCheckedRoot = nullptr;
		}
	}

	bool HasPhysics(std::uint32_t a_formID)
	{
		WorldGuard guard;
		const auto* state = Find(a_formID);
		return state && !state->built.empty();
	}

	bool IsPlacedOnly(std::uint32_t a_formID)
	{
		WorldGuard guard;
		const auto* state = Find(a_formID);
		return state && (!state->simulate || state->suspended);
	}

	std::vector<bool> ToggleBones(std::uint32_t a_formID, const std::vector<std::string>& a_names, bool a_on)
	{
		WorldGuard guard;
		std::vector<bool> previous(a_names.size(), false);
		auto* state = Find(a_formID);
		if (!state) {
			return previous;
		}
		auto* world = PhysicsWorld::Get();
		for (std::size_t i = 0; i < a_names.size(); ++i) {
			const RE::BSFixedString name{ a_names[i].c_str() };
			bool found = false;
			for (auto& b : state->built) {
				auto* bone = b.system->findBone(name);
				if (!bone) {
					continue;
				}
				const bool dynamic = !bone->m_rig.isStaticOrKinematicObject();
				if (!std::exchange(found, true)) {
					previous[i] = dynamic;
				}
				// As FSMP: nothing to do, or a massless bone can't be made dynamic.
				if (dynamic == a_on || (a_on && bone->m_rig.getInvMass() <= 0.0f)) {
					continue;
				}
				const auto flags = bone->m_rig.getCollisionFlags();
				bone->m_rig.setCollisionFlags(a_on ? (flags & ~btCollisionObject::CF_KINEMATIC_OBJECT) : (flags | btCollisionObject::CF_KINEMATIC_OBJECT));
				static const btVector3 zero(0, 0, 0);
				bone->m_rig.clearForces();
				bone->m_rig.setLinearVelocity(zero);
				bone->m_rig.setAngularVelocity(zero);
				bone->m_rig.setInterpolationLinearVelocity(zero);
				bone->m_rig.setInterpolationAngularVelocity(zero);
				world->updateConstraintsForBone(bone);
			}
		}
		return previous;
	}

	bool Reset(std::uint32_t a_formID, bool a_full)
	{
		WorldGuard guard;
		auto* state = Find(a_formID);
		if (!state || state->built.empty()) {
			return false;
		}
		if (a_full) {
			Rebuild(*state, "DynamicHDT ResetPhysics (full)");
			return true;
		}
		// Soft: the bones keep their pose; their motion is cleared.
		static const btVector3 zero(0, 0, 0);
		for (auto& b : state->built) {
			for (auto& bone : b.system->getBones()) {
				bone->m_rig.clearForces();
				bone->m_rig.setLinearVelocity(zero);
				bone->m_rig.setAngularVelocity(zero);
			}
		}
		logger::info("{}: DynamicHDT ResetPhysics (soft): motion cleared", a_formID == 0x14 ? std::string{ "Player physics" } : std::format("NPC {:08X} physics", a_formID));
		return true;
	}

	std::string AttachedPhysicsFile(std::uint32_t a_formID, const std::vector<std::string>& a_models)
	{
		for (const auto& a : AttachHook::PhysicsAttachesOf(a_formID)) {
			for (const auto& model : a_models) {
				if (!model.empty() && SamePath(a.model, model)) {
					return a.physicsXml;
				}
			}
		}
		return {};
	}

	std::string CurrentPhysicsFile(std::uint32_t a_formID, const std::vector<std::string>& a_models)
	{
		WorldGuard guard;
		const auto original = AttachedPhysicsFile(a_formID, a_models);
		return original.empty() ? original : PhysicsFileFor(a_formID, original);
	}

	bool SetPhysicsFile(std::uint32_t a_formID, const std::string& a_original, const std::string& a_new, bool a_persist)
	{
		WorldGuard guard;
		if (a_original.empty() || a_new.empty()) {
			return false;
		}
		const std::string label = a_formID == 0x14 ? std::string{ "Player physics" } : std::format("NPC {:08X} physics", a_formID);
		auto& overrides = g_overrides[a_formID];
		if (SamePath(a_original, a_new)) {
			overrides.erase(LowerPath(a_original));
			logger::info("{}: DynamicHDT: {} back to itself", label, a_original);
		} else {
			overrides[LowerPath(a_original)] = { a_new, a_persist };
			logger::info("{}: DynamicHDT: {} -> {}{}", label, a_original, a_new, a_persist ? " (kept in the save)" : "");
		}
		if (auto* state = Find(a_formID)) {
			Rebuild(*state, "DynamicHDT changed a physics file");
		}
		return true;
	}

	// The original (NIF) path that a_current replaces on this actor, or a_current itself.
	std::string OriginalPhysicsFile(std::uint32_t a_formID, const std::string& a_current)
	{
		WorldGuard guard;
		if (const auto actor = g_overrides.find(a_formID); actor != g_overrides.end()) {
			for (const auto& [original, o] : actor->second) {
				if (SamePath(o.path, a_current)) {
					return original;
				}
			}
		}
		return a_current;
	}

	bool UsesPhysicsFile(std::uint32_t a_formID, const std::string& a_path)
	{
		WorldGuard guard;
		const auto* state = Find(a_formID);
		if (state && std::ranges::any_of(state->built, [&](const Built& b) { return SamePath(b.file, a_path); })) {
			return true;
		}
		return std::ranges::any_of(AttachHook::PhysicsAttachesOf(a_formID), [&](const AttachHook::Attach& a) { return SamePath(PhysicsFileFor(a_formID, a.physicsXml), a_path); });
	}

	std::vector<PersistedOverride> PersistedOverrides()
	{
		WorldGuard guard;
		std::vector<PersistedOverride> out;
		for (const auto& [formID, overrides] : g_overrides) {
			for (const auto& [original, o] : overrides) {
				if (o.persist) {
					out.push_back({ formID, original, o.path });
				}
			}
		}
		return out;
	}

	void RestoreOverrides(const std::vector<PersistedOverride>& a_overrides)
	{
		WorldGuard guard;
		g_overrides.clear();
		for (const auto& o : a_overrides) {
			g_overrides[o.formID][LowerPath(o.original)] = { o.path, true };
		}
		for (auto& [id, state] : g_actors) {
			if (g_overrides.contains(id) && !state.built.empty()) {
				Rebuild(state, "physics file overrides loaded from the save");
			}
		}
		if (!a_overrides.empty()) {
			logger::info("DynamicHDT: {} physics file override(s) loaded from the save", a_overrides.size());
		}
	}

	void ApplySettings(const Settings& a_settings)
	{
		WorldGuard guard;
		const bool faceChanged = a_settings.facePhysics && *a_settings.facePhysics != g_facePhysics;
		g_npcPhysics = a_settings.npcPhysics.value_or(g_npcPhysics);
		g_facePhysics = a_settings.facePhysics.value_or(g_facePhysics);
		g_cullOffscreen = a_settings.cullOffscreen.value_or(g_cullOffscreen);
		const bool stopgapChanged = a_settings.penisLegsNoCollide && *a_settings.penisLegsNoCollide != g_penisLegsNoCollide;
		g_penisLegsNoCollide = a_settings.penisLegsNoCollide.value_or(g_penisLegsNoCollide);
		if (a_settings.npcDistance) {
			g_npcDistance = std::clamp(*a_settings.npcDistance, 200.0f, 8000.0f);
		}
		if (a_settings.maxNpcs) {
			g_maxActive = std::max(1, *a_settings.maxNpcs + 1);
		}
		logger::info("Settings: NPC physics {}, face and hair physics {}, up to {} NPC(s) within {:.0f} units, off-screen NPCs {}, A-Body penis/legs collision {}",
			g_npcPhysics ? "on" : "off", g_facePhysics ? "on" : "off", g_maxActive - 1, g_npcDistance, g_cullOffscreen ? "paused" : "kept", g_penisLegsNoCollide ? "off" : "as authored");
		if (faceChanged || stopgapChanged) {
			for (auto& [id, state] : g_actors) {
				if (!state.built.empty()) {
					Rebuild(state, faceChanged ? (g_facePhysics ? "face and hair physics turned on" : "face and hair physics turned off") : "the penis/legs setting changed");
				}
			}
		}
	}

	void ResetAll(std::string_view a_why)
	{
		WorldGuard guard;
		std::size_t systems = 0;
		for (auto& [id, state] : g_actors) {
			g_current = &state;
			systems += state.built.size();
			Drop(a_why);
			ClearPlacement();
		}
		const auto actors = g_actors.size();
		g_actors.clear();
		g_current = nullptr;
		for (auto& [id, face] : g_faces) {
			g_faceGraveyard.insert(g_faceGraveyard.end(), face.nodes.begin(), face.nodes.end());
		}
		g_faces.clear();
		g_faceProbe.clear();
		g_quarantined.clear();
		g_noCollision.clear();
		g_unsimulatable.clear();
		logger::info("Actor physics: everything reset ({}): {} actor(s), {} system(s) dropped", a_why, actors, systems);
	}

	// Run 52: with face physics on, every face regeneration in LooksMenu baked the face bones' current, simulated pose
	// into the new head (the menu pauses the game, so the bones sat wherever physics last left them), and the face
	// crept a little more each time. While the face editor is open, face and hair systems are dropped and their bones
	// put back to the head part NIF's pose; they're built again when it closes. Called every frame, paused or not.
	void CheckFaceEditor()
	{
		WorldGuard guard;
		bool open = false;
		if (auto* ui = RE::UI::GetSingleton()) {
			static const RE::BSFixedString looksMenu{ "LooksMenu" };
			open = ui->GetMenuOpen(looksMenu);
		}
		if (open && g_faceEditing) {
			// The menu pauses the game, so the frame's work (which points a regenerated face at the actor's own bones)
			// doesn't run; without this, each new hairstyle showed a broken face until the next periodic check
			// (up to 15 s, run 53). Ten times a second while the menu is open: look at the faces again and place
			// their bones.
			static auto s_next = std::chrono::steady_clock::time_point{};
			const auto now = std::chrono::steady_clock::now();
			if (now >= s_next) {
				s_next = now + std::chrono::milliseconds(100);
				for (auto& [id, state] : g_actors) {
					if (!state.root) {
						continue;
					}
					auto* root = state.isPlayer ? PlayerRoot() : AttachHook::Loaded3D(state.handle);
					if (root != state.root) {
						continue;  // the 3D changed or went away: left to the frame's work
					}
					g_current = &state;
					BuildFace(root);
					UpdateFaceNodes(root);
				}
				g_current = nullptr;
			}
			return;
		}
		if (open == g_faceEditing) {
			return;
		}
		g_faceEditing = open;
		std::size_t dropped = 0;
		for (auto& [id, state] : g_actors) {
			g_current = &state;
			if (open) {
				for (auto it = state.built.begin(); it != state.built.end();) {
					if (it->face) {
						PhysicsWorld::Get()->RemoveSystem(it->system.get());
						it = state.built.erase(it);
						++dropped;
					} else {
						++it;
					}
				}
				ForgetFaceSystems();  // bones back to the NIF's pose, rebuilt later
			} else if (!state.built.empty() || state.simulate) {
				state.nextCheck = std::chrono::steady_clock::now();  // face systems again on the next check
			}
		}
		g_current = nullptr;
		logger::info("Face editor {}: {}", open ? "opened" : "closed",
			open ? std::format("{} face and hair system(s) dropped, face bones back to their rest pose", dropped) : std::string{ "face and hair physics built again" });
	}
}
