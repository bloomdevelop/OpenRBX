#ifndef V8WORLD_BOX3DPHYSICS_H
#define V8WORLD_BOX3DPHYSICS_H

// Adapter between the Roblox-facing v8world/v8kernel objects and Box3D.
// Box3D owns the simulation state; the old Body/Primitive objects only keep
// the values the data model and renderer expect.
//
// Rigid assemblies (connected by active Weld/Snap joints) map to a single
// compound Box3D body with one shape per part, mirroring the old kernel
// which integrated each assembly as one rigid body. Per-part Box bodies
// with weld constraints cannot hold thousand-part structures: the
// iterative solver diverges on giant islands. Motor/Rotate/Glue joints
// connect compound bodies.

#include "util/Extents.h"
#include "util/Velocity.h"

#include <G3D/Array.h>
#include <G3D/CoordinateFrame.h>
#include <box3d/box3d.h>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>

namespace RBX {

class Body;
class Joint;
class Primitive;
class World;

class Box3DPhysics
{
public:
	explicit Box3DPhysics(World* world);
	~Box3DPhysics();

	Box3DPhysics(const Box3DPhysics&) = delete;
	Box3DPhysics& operator=(const Box3DPhysics&) = delete;

	b3WorldId id() const { return worldId; }

	/// Live Box3D counters (bodies/shapes/contacts/joints/islands...).
	b3Counters getCounters() const { return B3_IS_NON_NULL(worldId) ? b3World_GetCounters(worldId) : b3Counters{}; }
	int getNumCompounds() const { return static_cast<int>(compounds.size()); }
	int getNumAwakeCompounds() const
	{
		int count = 0;
		for (const Compound& compound : compounds) {
			if (b3Body_GetType(compound.body) == b3_dynamicBody && b3Body_IsAwake(compound.body)) {
				++count;
			}
		}
		return count;
	}
	int getNumSleepingCompounds() const
	{
		int count = 0;
		for (const Compound& compound : compounds) {
			if (b3Body_GetType(compound.body) == b3_dynamicBody && !b3Body_IsAwake(compound.body)) {
				++count;
			}
		}
		return count;
	}
	int getNumAwakeParts() const
	{
		int count = 0;
		for (const Compound& compound : compounds) {
			if (b3Body_GetType(compound.body) == b3_dynamicBody && b3Body_IsAwake(compound.body)) {
				count += static_cast<int>(compound.members.size());
			}
		}
		return count;
	}
	int getNumSleepingParts() const
	{
		int count = 0;
		for (const Compound& compound : compounds) {
			if (b3Body_GetType(compound.body) == b3_dynamicBody && !b3Body_IsAwake(compound.body)) {
				count += static_cast<int>(compound.members.size());
			}
		}
		return count;
	}
	int getWorkerCount() const { return workerCount; }
	int getNumStaticParts() const
	{
		int count = 0;
		for (const Compound& compound : compounds) {
			if (b3Body_GetType(compound.body) != b3_dynamicBody) {
				count += static_cast<int>(compound.members.size());
			}
		}
		return count;
	}

	void addPrimitive(Primitive* primitive);
	void removePrimitive(Primitive* primitive);

	/// Mark compound bodies for rebuild (size/shape/anchor changes).
	void rebuildShape(Primitive* primitive);
	/// Push per-shape material changes; structural changes mark dirty.
	void updatePrimitive(Primitive* primitive);
	/// Push a primitive's (already updated) Body PV into its compound body.
	void syncPrimitiveTransform(Primitive* primitive);
	void syncPrimitiveVelocity(Primitive* primitive);
	void setTransform(Primitive* primitive, const G3D::CoordinateFrame& transform);
	void setVelocity(Primitive* primitive, const Velocity& velocity);
	void setAwake(Primitive* primitive, bool awake);

	void applyForce(Primitive* primitive, const G3D::Vector3& force, const G3D::Vector3& worldPoint);
	void applyTorque(Primitive* primitive, const G3D::Vector3& torque);

	void insertJoint(Joint* joint);
	void removeJoint(Joint* joint);

	/// Rebuild compounds if topology changed, refresh motor targets and
	/// per-shape materials. Called once per World::step.
	void syncPrimitiveStates();

	/// Forces a topology rebuild now (used after bulk joint creation at place
	/// load, so the first simulated frame does not pay for building all
	/// compounds).
	void flushTopology();

	/// Advances the simulation by one fixed substep (1/worldStepsPerSec):
	/// applies accumulated branch forces, steps Box3D, publishes move/contact/
	/// joint events, then clears the accumulators. Connectors must be
	/// evaluated by the caller immediately before each substep so their PD
	/// loops see fresh velocities every substep, as the old kernel did.
	void stepSubstep();

	/// Copies every compound body's authoritative transform/velocity back
	/// into member data-model objects.
	void syncTransforms();

	Primitive* primitiveForShape(b3ShapeId shapeId) const;

	void getPrimitivesTouchingExtents(const Extents& extents, const Primitive* ignore, G3D::Array<Primitive*>& found);
	void getPrimitivesTouchingRay(const G3D::Ray& ray, G3D::Array<Primitive*>& found);
	bool isTouching(const Primitive* first, const Primitive* second, float overlapIgnored);

private:
	struct Compound
	{
		b3BodyId body{};
		Primitive* root = nullptr;
		std::vector<Primitive*> members;
	};

	/// Box hull cooked for a part's current member offset. Compound rebuilds
	/// and in-place shape recreation reuse it when the baked corner points
	/// are unchanged, skipping hull cooking (the dominant cost of
	/// rebuilding a large welded assembly).
	struct HullCache
	{
		b3HullData* hull = nullptr;
		b3Vec3 points[8]{};
	};

	/// (Re)build compound bodies from current rigid-assembly topology.
	void ensureCompounds();
	/// Create one compound body for a rigid component. The origin is the
	/// compound body frame; member offsets are relative to it. keepOffsets
	/// reuses existing offsets (split rebuilds keep the old body frame so
	/// baked hulls stay cacheable); otherwise offsets are recomputed from
	/// worldFrames when supplied, else from member body frames.
	void buildCompound(
		const std::vector<Primitive*>& members,
		const G3D::CoordinateFrame& origin,
		bool keepOffsets,
		const std::map<Primitive*, G3D::CoordinateFrame>* worldFrames = nullptr,
		const b3Vec3* linearVelocity = nullptr,
		const b3Vec3* angularVelocity = nullptr
	);
	/// Recreate one part's shape in place (sensor/geometry change) without
	/// tearing down compounds or joints.
	void recreatePrimShape(Primitive* primitive);
	b3ShapeId createPrimShape(b3BodyId bodyId, Primitive* primitive, const G3D::CoordinateFrame& offset);
	void updateCompoundMassData(const Compound& compound);
	/// Publish a compound body's Box3D state into its member Body PVs.
	/// syncMembers=false refreshes only the compound root (controllers and
	/// force distribution), avoiding an O(members) walk every substep.
	void syncCompound(const Compound& compound, bool syncMembers);
	void syncCompoundBody(b3BodyId bodyId, bool syncMembers);
	/// Rigid components (BFS over active Weld/Snap joints) and the active
	/// rigid joint set, from current world state.
	std::vector<std::vector<Primitive*>> computeComponents(std::set<Joint*>& activeRigid);
	bool compoundPartitionChanged();
	void syncCompoundMembers(b3BodyId bodyId);
	void destroyBoxJoint(Joint* joint);
	void createBoxJoint(Joint* joint);

	/// Distributes branch force/torque accumulated on root bodies (Humanoid,
	/// BodyMovers) over the branch's compound bodies, mass-weighted. Called
	/// before each fixed substep because Box3D clears applied forces after
	/// one step.
	void applyAccumulatedForces();
	void clearAccumulatedForces();

	b3WorldId worldId{};
	World* world;
	int workerCount = 1;
	bool compoundsDirty = true;
	uint64_t topologyVersion = 0;
	uint64_t syncedTopologyVersion = 0;
	int stepsSinceRebuild = 1000000; ///< Debounces full compound rebuilds during active editing/destruction
	std::vector<Compound> compounds;
	std::set<Joint*> dynamicJoints; ///< Motor/Rotate/Glue joints connected between compounds
	std::set<Joint*> glueJoints;
	std::set<Joint*> activeRigidJoints;
	std::set<Primitive*> livePrimitives; ///< Membership makes event dispatch safe after handler-driven deletions
	/// Per-joint angle-frame shift: physical angle = Box3D angle + shift.
	/// Updated at compound-rebuild teardown so recreated joints (born at
	/// actual poses) keep absolute commanded targets stable across rebuilds.
	std::map<Joint*, float> jointFrameShift;
	std::set<Joint*> recreateActualPose; ///< Dynamic joints to recreate with actual-pose frames after teardown
	std::unordered_map<Primitive*, HullCache> hullCache;
	/// Branch roots that accumulated forces this substep. Only their
	/// compounds need fresh root PVs before the next controller pass.
	std::vector<Body*> substepForceRoots;
};

} // namespace RBX

#endif // V8WORLD_BOX3DPHYSICS_H
