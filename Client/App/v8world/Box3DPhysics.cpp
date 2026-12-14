#include "v8world/Box3DPhysics.h"

#include "util/Math.h"
#include "util/Quaternion.h"
#include "util/Units.h"
#include "v8kernel/Body.h"
#include "v8kernel/Constants.h"
#include "v8kernel/SimBody.h"
#include "v8world/Assembly2.h"
#include "v8world/Geometry.h"
#include "v8world/GlueJoint.h"
#include "v8world/IMoving.h"
#include "v8world/Joint.h"
#include "v8world/MotorJoint.h"
#include "v8world/Primitive.h"
#include "v8world/RigidJoint.h"
#include "v8world/RotateJoint.h"
#include "v8world/SpatialHash.h"
#include "v8world/World.h"

#include <G3D/g3dmath.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RBX {
namespace {

constexpr float kFixedStep = 1.0f / 240.0f;
constexpr uint64_t kCollisionCategory = 1;

b3Vec3 toB3(const Vector3& value)
{
	if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z)) {
		return b3Vec3_zero;
	}
	return {value.x, value.y, value.z};
}

Vector3 fromB3(const b3Vec3& value)
{
	return Vector3(value.x, value.y, value.z);
}

b3Quat toB3Quat(const G3D::CoordinateFrame& transform)
{
	Quaternion rotation(transform.rotation);
	const float lengthSquared =
		rotation.x * rotation.x + rotation.y * rotation.y + rotation.z * rotation.z + rotation.w * rotation.w;

	// Serialized places may contain degenerate or non-orthonormal matrices.
	// Box3D requires a finite, normalized quaternion.
	if (!std::isfinite(lengthSquared) || lengthSquared < 1.0e-12f) {
		return b3Quat_identity;
	}
	const float inverseLength = 1.0f / std::sqrt(lengthSquared);
	rotation *= inverseLength;
	return {{rotation.x, rotation.y, rotation.z}, rotation.w};
}

b3Transform toB3Transform(const G3D::CoordinateFrame& transform)
{
	return {toB3(transform.translation), toB3Quat(transform)};
}

G3D::CoordinateFrame fromB3(const b3WorldTransform& transform)
{
	Quaternion rotation(transform.q.v.x, transform.q.v.y, transform.q.v.z, transform.q.s);
	G3D::Matrix3 matrix;
	rotation.toRotationMatrix(matrix);
	return G3D::CoordinateFrame(matrix, fromB3(transform.p));
}

b3Matrix3 toB3(const G3D::Matrix3& value)
{
	return {
		toB3(Vector3(value[0][0], value[1][0], value[2][0])),
		toB3(Vector3(value[0][1], value[1][1], value[2][1])),
		toB3(Vector3(value[0][2], value[1][2], value[2][2]))
	};
}

bool gatherPrimitive(b3ShapeId shapeId, void* context)
{
	auto* found = static_cast<G3D::Array<Primitive*>*>(context);
	auto* primitive = static_cast<Primitive*>(b3Shape_GetUserData(shapeId));
	if (primitive != nullptr) {
		found->append(primitive);
	}
	return true;
}

bool gatherTouchingPrimitive(b3ShapeId shapeId, void* context)
{
	struct Context
	{
		const Primitive* ignore;
		G3D::Array<Primitive*>* found;
	};
	auto* data = static_cast<Context*>(context);
	auto* primitive = static_cast<Primitive*>(b3Shape_GetUserData(shapeId));
	if (primitive != nullptr && primitive != data->ignore) {
		data->found->append(primitive);
	}
	return true;
}

struct OverlapContext
{
	b3ShapeId wanted{};
	bool found = false;
};

bool shapeOverlapFound(b3ShapeId shapeId, void* context)
{
	auto* data = static_cast<OverlapContext*>(context);
	if (B3_ID_EQUALS(shapeId, data->wanted)) {
		data->found = true;
		return false;
	}
	return true;
}

// The old contact pipeline mixed both coefficients with min() (Contact.cpp).
// Box3D defaults to sqrt(friction) and max(restitution), which lets one
// bouncy part turn an entire floor elastic and amplifies impact energy.
float mixFrictionMin(float frictionA, uint64_t, float frictionB, uint64_t)
{
	return std::min(frictionA, frictionB);
}

float mixRestitutionMin(float restitutionA, uint64_t, float restitutionB, uint64_t)
{
	return std::min(restitutionA, restitutionB);
}

// The old kernel's contact connectors were heavily damped springs: a part's
// Elasticity reached the contact as a spring multiplier, not as a raw
// coefficient of restitution. Feeding 0.5 straight into Box3D makes blocks
// rebound from full-height drops, pump spin and eventually tunnel through
// floors. Squaring keeps the 0..1 range (1.0 stays a superball) while making
// ordinary 0.5-elasticity parts land instead of bouncing like rubber.
float restitutionFor(float elasticity)
{
	return elasticity * elasticity;
}

} // namespace

Box3DPhysics::Box3DPhysics(World* world) : world(world)
{
	// Box3D derives its tolerances (slop, speculative distance) and default
	// speeds from the length unit, so select studs before taking defaults.
	// This world runs at 20 studs per meter (Units).
	b3SetLengthUnitsPerMeter(20.0f);
	b3WorldDef def = b3DefaultWorldDef();
	// Roblox units are studs: gravity is 9.81 m/s^2 * 20 studs/m = 196.2 studs/s^2.
	// The old kernel applied gravity through Units::kmsAccelerationToRbx; Box3D must match.
	def.gravity = toB3(Units::kmsAccelerationToRbx(Constants::getKmsGravity()));
	// Impacts faster than about 1.25 m/s (25 studs/s) get restitution;
	// slower contacts stay inelastic so resting stacks settle instead of
	// buzzing.
	def.restitutionThreshold = 25.0f;
	def.contactSpeed = 60.0f; // 3 m/s scaled (explicit in case defaults change)
	// Box3D's built-in scheduler solves contacts, joints, and islands across
	// workers inside one b3World_Step. workerCount includes the calling
	// thread (Box3D creates workerCount-1 background threads), so the default
	// uses every logical CPU in the process. BOX3D_WORKERS optionally limits
	// it: 0 or invalid = auto/all cores, positive = that many workers
	// (clamped to Box3D's B3_MAX_WORKERS).
	{
		const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
		unsigned workers = std::min(hardware, static_cast<unsigned>(B3_MAX_WORKERS));
		if (const char* override = std::getenv("BOX3D_WORKERS")) {
			char* end = nullptr;
			const long requested = std::strtol(override, &end, 10);
			if (end != override && requested > 0) {
				workers = std::min(static_cast<unsigned>(requested), static_cast<unsigned>(B3_MAX_WORKERS));
			}
		}
		def.workerCount = workers;
		workerCount = static_cast<int>(workers);
	}
	def.enableSleep = true;
	def.enableContinuous = true;
	def.frictionCallback = mixFrictionMin;
	def.restitutionCallback = mixRestitutionMin;
	worldId = b3CreateWorld(&def);
}

Box3DPhysics::~Box3DPhysics()
{
	for (auto& entry : hullCache) {
		if (entry.second.hull != nullptr) {
			b3DestroyHull(entry.second.hull);
		}
	}
	hullCache.clear();

	if (B3_IS_NON_NULL(worldId)) {
		b3DestroyWorld(worldId);
		worldId = b3_nullWorldId;
	}
}

void Box3DPhysics::addPrimitive(Primitive* primitive)
{
	topologyVersion++;
	livePrimitives.insert(primitive);

	// Create a singleton compound immediately so queries and teleports work
	// during load; syncPrimitiveStates merges rigid assemblies into
	// multi-part compounds when the topology actually changed.
	if (B3_IS_NON_NULL(primitive->getBody()->getBoxBody())) {
		return;
	}
	buildCompound({primitive}, primitive->getBody()->getCoordinateFrame(), false);
}

void Box3DPhysics::removePrimitive(Primitive* primitive)
{
	topologyVersion++;
	// Joints of a removed prim are destroyed right after this (with their
	// pipeline stage already nulled, so ~Joint cannot invalidate caches).
	world->invalidateJointsCache();
	livePrimitives.erase(primitive);

	// Destroy this part's dynamic Box joints first; compound bodies are
	// rebuilt at the next sync if membership changed.
	for (Joint* joint = primitive->getFirstJoint(); joint != nullptr; joint = primitive->getNextJoint(joint)) {
		removeJoint(joint);
	}

	// Destroy the shape now so queries cannot see a dangling userData if the
	// part dies before the next rebuild.
	if (B3_IS_NON_NULL(primitive->getBoxShape())) {
		b3DestroyShape(primitive->getBoxShape(), true);
		primitive->setBoxShape(b3_nullShapeId);
	}

	// Incremental compound maintenance: drop the part from its compound
	// without tearing anything else down. Full rebuilds during active
	// destruction (delete tool, explosions) reset contacts and wake every
	// island, which pumped energy and hitched frames.
	const b3BodyId bodyId = primitive->getBody()->getBoxBody();
	if (B3_IS_NON_NULL(bodyId)) {
		for (auto it = compounds.begin(); it != compounds.end(); ++it) {
			if (!B3_ID_EQUALS(it->body, bodyId)) {
				continue;
			}

			auto& members = it->members;
			members.erase(std::remove(members.begin(), members.end(), primitive), members.end());

			if (members.empty()) {
				b3DestroyBody(it->body);
				compounds.erase(it);
			}
			else {
				if (it->root == primitive) {
					it->root = members.front();
				}
				updateCompoundMassData(*it);
			}
			break;
		}
	}

	primitive->getBody()->setBoxBody(b3_nullBodyId);
	primitive->setBoxOffset(CoordinateFrame());

	if (const auto cached = hullCache.find(primitive); cached != hullCache.end()) {
		if (cached->second.hull != nullptr) {
			b3DestroyHull(cached->second.hull);
		}
		hullCache.erase(cached);
	}
}

void Box3DPhysics::rebuildShape(Primitive* primitive)
{
	// Geometry/sensor changes recreate just this shape in place: tearing
	// down compounds here recreated every motor joint twice per jump cycle
	// (Running toggles leg CanCollide), and recreated joints snapped limbs
	// to their commanded poses, pumping energy until Box3D went unstable.
	if (B3_IS_NON_NULL(primitive->getBody()->getBoxBody()) && B3_IS_NON_NULL(primitive->getBoxShape())) {
		recreatePrimShape(primitive);
	}
	else {
		compoundsDirty = true;
	}
}

void Box3DPhysics::updatePrimitive(Primitive* primitive)
{
	if (B3_IS_NULL(primitive->getBody()->getBoxBody())) {
		return;
	}

	if (B3_IS_NON_NULL(primitive->getBoxShape())) {
		if (b3Shape_GetFriction(primitive->getBoxShape()) != primitive->getFriction()) {
			b3Shape_SetFriction(primitive->getBoxShape(), primitive->getFriction());
		}
		const float restitution = restitutionFor(primitive->getElasticity());
		if (b3Shape_GetRestitution(primitive->getBoxShape()) != restitution) {
			b3Shape_SetRestitution(primitive->getBoxShape(), restitution);
		}

		// Sensor state cannot be toggled on an existing shape; recreate just
		// this shape in place (no compound teardown, no joint recreation).
		const bool wantSensor = !primitive->getCanCollide() || primitive->getDragging();
		if (b3Shape_IsSensor(primitive->getBoxShape()) != wantSensor) {
			recreatePrimShape(primitive);
		}
	}

	// An anchored member makes its whole compound static.
	const bool wantsStatic = primitive->isAnchored() || primitive->getAnchor() || primitive->getDragging();
	if (wantsStatic && b3Body_GetType(primitive->getBody()->getBoxBody()) == b3_dynamicBody) {
		compoundsDirty = true;
	}
}

std::vector<std::vector<Primitive*>> Box3DPhysics::computeComponents(std::set<Joint*>& activeRigid)
{
	activeRigid.clear();

	const G3D::Array<Primitive*>& prims = world->getPrimitives();
	std::set<Primitive*> inWorld(prims.begin(), prims.end());
	std::set<Primitive*> visited;
	std::vector<std::vector<Primitive*>> components;

	for (Primitive* start : prims) {
		if (visited.contains(start)) {
			continue;
		}

		std::vector<Primitive*> members;
		std::vector<Primitive*> stack{start};
		visited.insert(start);

		while (!stack.empty()) {
			Primitive* prim = stack.back();
			stack.pop_back();
			members.push_back(prim);

			for (Joint* joint = prim->getFirstJoint(); joint != nullptr; joint = prim->getNextJoint(joint)) {
				if (!joint->getActive() || !RigidJoint::isRigidJoint(joint)) {
					continue;
				}

				Primitive* other = joint->otherPrimitive(prim);
				if (other != nullptr && inWorld.contains(other)) {
					activeRigid.insert(joint);

					if (!visited.contains(other)) {
						visited.insert(other);
						stack.push_back(other);
					}
				}
			}
		}

		components.push_back(std::move(members));
	}

	return components;
}

bool Box3DPhysics::compoundPartitionChanged()
{
	std::set<Joint*> activeRigid;
	const std::vector<std::vector<Primitive*>> components = computeComponents(activeRigid);

	if (activeRigid != activeRigidJoints) {
		return true;
	}

	if (components.size() != compounds.size()) {
		return true;
	}

	std::map<Primitive*, size_t> compoundIndex;
	for (size_t i = 0; i < compounds.size(); ++i) {
		for (Primitive* member : compounds[i].members) {
			compoundIndex[member] = i;
		}
	}

	for (const std::vector<Primitive*>& component : components) {
		const auto it = compoundIndex.find(component.front());
		if (it == compoundIndex.end() || compounds[it->second].members.size() != component.size()) {
			return true;
		}

		for (Primitive* member : component) {
			if (compoundIndex[member] != it->second) {
				return true;
			}
		}
	}

	return false;
}

b3ShapeId Box3DPhysics::createPrimShape(b3BodyId bodyId, Primitive* member, const CoordinateFrame& offset)
{
	b3ShapeDef shapeDef = b3DefaultShapeDef();
	shapeDef.density = 0.0f;
	// The compound body gets explicit mass data once all member shapes
	// exist. Letting Box3D apply mass from each shape recomputed the whole
	// body mass per shape creation (O(parts^2) compound rebuilds).
	shapeDef.updateBodyMass = false;
	shapeDef.userData = member;
	shapeDef.baseMaterial = b3DefaultSurfaceMaterial();
	shapeDef.baseMaterial.friction = member->getFriction();
	shapeDef.enableContactEvents = true;
	shapeDef.enableHitEvents = false; // nothing consumes hit events; avoid solver overhead
	shapeDef.baseMaterial.restitution = restitutionFor(member->getElasticity());
	// CanCollide=false / dragging parts must not collide, but queries
	// (raycasts, overlap, selection) must still find them. Sensors
	// satisfy both; a zero filter mask would hide shapes from queries.
	shapeDef.isSensor = !member->getCanCollide() || member->getDragging();
	shapeDef.filter = b3DefaultFilter();
	shapeDef.filter.categoryBits = kCollisionCategory;
	shapeDef.filter.maskBits = ~uint64_t{0};

	b3ShapeId shapeId = b3_nullShapeId;
	if (member->getPrimitiveType() == Geometry::GEOMETRY_BALL) {
		b3Sphere sphere = {toB3(offset.translation), member->getRadius()};
		shapeId = b3CreateSphereShape(bodyId, &shapeDef, &sphere);
	}
	else {
		Vector3 half = member->getGridSize() * 0.5f;
		for (int attempt = 0; attempt < 4 && B3_IS_NULL(shapeId); ++attempt) {
			const Vector3 corners[8] = {
				{-half.x, -half.y, -half.z},
				{half.x, -half.y, -half.z},
				{half.x, half.y, -half.z},
				{-half.x, half.y, -half.z},
				{-half.x, -half.y, half.z},
				{half.x, -half.y, half.z},
				{half.x, half.y, half.z},
				{-half.x, half.y, half.z},
			};
			b3Vec3 points[8];
			for (int i = 0; i < 8; ++i) {
				points[i] = toB3(offset.pointToWorldSpace(corners[i]));
			}

			HullCache& cached = hullCache[member];
			bool reused = cached.hull != nullptr;
			for (int i = 0; reused && i < 8; ++i) {
				reused = cached.points[i].x == points[i].x && cached.points[i].y == points[i].y &&
						 cached.points[i].z == points[i].z;
			}

			if (!reused) {
				if (cached.hull != nullptr) {
					b3DestroyHull(cached.hull);
					cached.hull = nullptr;
				}

				cached.hull = b3CreateHull(points, 8, 8);
				if (cached.hull != nullptr) {
					for (int i = 0; i < 8; ++i) {
						cached.points[i] = points[i];
					}
				}
			}

			if (cached.hull != nullptr) {
				shapeId = b3CreateHullShape(bodyId, &shapeDef, cached.hull);
			}
			else {
				// Box3D rejects hulls whose thinnest face is below
				// max(0.1% of max extent, slop) — legal large-thin
				// parts (e.g. 512x0.2x512) failed outright. Thicken
				// the thin axes and retry.
				const float maxHalf = std::max(half.x, std::max(half.y, half.z));
				const float minHalf = std::max(0.001f * maxHalf, 0.01f);
				half.x = std::max(half.x, minHalf);
				half.y = std::max(half.y, minHalf);
				half.z = std::max(half.z, minHalf);
			}
		}
	}
	return shapeId;
}

void Box3DPhysics::recreatePrimShape(Primitive* primitive)
{
	const b3BodyId bodyId = primitive->getBody()->getBoxBody();
	if (B3_IS_NULL(bodyId) || B3_IS_NULL(primitive->getBoxShape())) {
		compoundsDirty = true;
		return;
	}

	b3DestroyShape(primitive->getBoxShape(), true);
	primitive->setBoxShape(createPrimShape(bodyId, primitive, primitive->getBoxOffset()));

	for (const Compound& compound : compounds) {
		if (B3_ID_EQUALS(compound.body, bodyId)) {
			updateCompoundMassData(compound);
			break;
		}
	}
}

void Box3DPhysics::buildCompound(
	const std::vector<Primitive*>& members,
	const CoordinateFrame& origin,
	bool keepOffsets,
	const std::map<Primitive*, CoordinateFrame>* worldFrames,
	const b3Vec3* linearVelocity,
	const b3Vec3* angularVelocity
)
{
	if (members.empty() || !B3_IS_NON_NULL(worldId)) {
		return;
	}

	// Origin part: the assembly primitive when the clump tree knows it,
	// else the first member. Only used as the compound's published root.
	Primitive* rootPrim = members.front();
	if (Assembly* assembly = members.front()->getAssembly()) {
		if (Primitive* assemblyPrim = assembly->getAssemblyPrimitive()) {
			if (std::find(members.begin(), members.end(), assemblyPrim) != members.end()) {
				rootPrim = assemblyPrim;
			}
		}
	}

	bool isStatic = false;
	bool canSleep = true;
	for (Primitive* member : members) {
		isStatic = isStatic || member->isAnchored() || member->getAnchor() || member->getDragging();
		canSleep = canSleep && member->getCanSleep();
	}

	Body* rootBody = rootPrim->getBody();
	b3BodyDef def = b3DefaultBodyDef();
	def.type = isStatic ? b3_staticBody : b3_dynamicBody;
	def.position = toB3(origin.translation);
	def.rotation = toB3Quat(origin);
	// Prefer the old compound body's exact motion: member PVs may be up to a
	// frame stale when a split happens, and seeding the new body from them
	// adds a velocity discontinuity at every topology change.
	def.linearVelocity = linearVelocity != nullptr ? *linearVelocity : toB3(rootBody->getVelocity().linear);
	def.angularVelocity = angularVelocity != nullptr ? *angularVelocity : toB3(rootBody->getVelocity().rotational);
	def.userData = rootBody;
	def.enableSleep = canSleep;
	def.sleepThreshold = 1.0f; // 0.05 m/s in studs (scaled default)
	def.isAwake = true;

	const b3BodyId bodyId = b3CreateBody(worldId, &def);
	if (B3_IS_NULL(bodyId)) {
		return;
	}

	Compound compound;
	compound.body = bodyId;
	compound.root = rootPrim;
	compound.members = members;
	compounds.push_back(std::move(compound));

	for (Primitive* member : members) {
		if (!keepOffsets) {
			CoordinateFrame worldFrame = member->getBody()->getCoordinateFrame();
			if (worldFrames != nullptr) {
				if (const auto it = worldFrames->find(member); it != worldFrames->end()) {
					worldFrame = it->second;
				}
			}
			member->setBoxOffset(origin.inverse() * worldFrame);
		}

		member->getBody()->setBoxBody(bodyId);
		member->setBoxShape(createPrimShape(bodyId, member, member->getBoxOffset()));
	}

	if (!isStatic) {
		updateCompoundMassData(compounds.back());
	}
}

void Box3DPhysics::updateCompoundMassData(const Compound& compound)
{
	// Computed purely from member offsets in compound space (rigid-frame
	// invariant): total mass, center of mass, and inertia about the
	// compound origin shifted to the center of mass for SetMassData.
	if (B3_IS_NULL(compound.body) || b3Body_GetType(compound.body) == b3_staticBody) {
		return;
	}

	float totalMass = 0.0f;
	Vector3 cofmLocal = Vector3::zero();
	G3D::Matrix3 iAboutOrigin = G3D::Matrix3::zero();

	for (Primitive* member : compound.members) {
		if (!livePrimitives.contains(member)) {
			continue;
		}

		Body* body = member->getBody();
		const float mass = body->getMass();
		if (mass <= 0.0f) {
			continue;
		}

		const CoordinateFrame& offset = member->getBoxOffset();
		totalMass += mass;
		cofmLocal += offset.translation * mass;

		const G3D::Matrix3 iCompound = Math::momentToWorldSpace(body->getIBody(), offset.rotation);
		iAboutOrigin += Math::getIWorldAtPoint(offset.translation, Vector3::zero(), iCompound, mass);
	}

	if (totalMass > 0.0f) {
		cofmLocal /= totalMass;
		G3D::Matrix3 inertia = iAboutOrigin;

		const float c2 = cofmLocal.squaredLength();
		inertia[0][0] -= totalMass * (c2 - cofmLocal.x * cofmLocal.x);
		inertia[1][1] -= totalMass * (c2 - cofmLocal.y * cofmLocal.y);
		inertia[2][2] -= totalMass * (c2 - cofmLocal.z * cofmLocal.z);
		inertia[0][1] += totalMass * cofmLocal.x * cofmLocal.y;
		inertia[1][0] += totalMass * cofmLocal.x * cofmLocal.y;
		inertia[0][2] += totalMass * cofmLocal.x * cofmLocal.z;
		inertia[2][0] += totalMass * cofmLocal.x * cofmLocal.z;
		inertia[1][2] += totalMass * cofmLocal.y * cofmLocal.z;
		inertia[2][1] += totalMass * cofmLocal.y * cofmLocal.z;

		b3MassData massData{};
		massData.mass = totalMass;
		massData.center = toB3(cofmLocal);
		massData.inertia = toB3(inertia);
		b3Body_SetMassData(compound.body, massData);
	}
}

void Box3DPhysics::ensureCompounds()
{
	if (!compoundsDirty || !B3_IS_NON_NULL(worldId)) {
		return;
	}
	compoundsDirty = false;

	const G3D::Array<Primitive*>& prims = world->getPrimitives();
	const std::set<Primitive*> inWorld(prims.begin(), prims.end());

	// Recompute the rigid partition once and diff it against the live
	// compounds. Only compounds whose member set changed are torn down and
	// rebuilt: editing/destruction used to recreate every body, shape and
	// joint in the world, which reset contacts and hitched frames for
	// hundreds of milliseconds on large builds.
	std::set<Joint*> activeRigid;
	const std::vector<std::vector<Primitive*>> components = computeComponents(activeRigid);

	std::unordered_map<Primitive*, size_t> owner;
	owner.reserve(prims.size());
	for (size_t i = 0; i < compounds.size(); ++i) {
		for (Primitive* member : compounds[i].members) {
			owner[member] = i;
		}
	}

	std::vector<bool> keep(compounds.size(), false);
	std::vector<const std::vector<Primitive*>*> toBuild;
	toBuild.reserve(components.size());

	for (const std::vector<Primitive*>& component : components) {
		if (component.empty()) {
			continue;
		}

		const auto it = owner.find(component.front());
		if (it != owner.end()) {
			const size_t index = it->second;
			const Compound& candidate = compounds[index];

			bool same = candidate.members.size() == component.size();
			for (Primitive* member : component) {
				if (!same) {
					break;
				}
				const auto memberOwner = owner.find(member);
				same = memberOwner != owner.end() && memberOwner->second == index;
			}

			if (same) {
				keep[index] = true;
				continue;
			}
		}

		toBuild.push_back(&component);
	}

	// Joints attached to bodies that are about to be destroyed must be torn
	// down first (their angle is read below), then recreated at the actual
	// pose so limbs do not snap.
	recreateActualPose.clear();
	std::set<std::pair<int32_t, uint16_t>> destroyedBodies;
	std::map<size_t, CoordinateFrame> destroyedOrigins;
	std::map<size_t, std::pair<b3Vec3, b3Vec3>> destroyedMotion;
	std::map<Primitive*, CoordinateFrame> oldWorldFrames;

	for (size_t i = 0; i < compounds.size(); ++i) {
		if (keep[i] || B3_IS_NULL(compounds[i].body)) {
			continue;
		}

		destroyedBodies.insert({compounds[i].body.index1, compounds[i].body.generation});

		const CoordinateFrame origin = fromB3(b3Body_GetTransform(compounds[i].body));
		destroyedOrigins[i] = origin;
		destroyedMotion[i] = {
			b3Body_GetLinearVelocity(compounds[i].body), b3Body_GetAngularVelocity(compounds[i].body)
		};
		for (Primitive* member : compounds[i].members) {
			oldWorldFrames[member] = origin * member->getBoxOffset();
		}
	}

	for (Joint* joint : dynamicJoints) {
		if (B3_IS_NULL(joint->getBoxJoint())) {
			continue;
		}

		Primitive* p0 = joint->getPrimitive(0);
		Primitive* p1 = joint->getPrimitive(1);
		if (p0 == nullptr || p1 == nullptr) {
			continue;
		}

		const b3BodyId bodyA = p0->getBody()->getBoxBody();
		const b3BodyId bodyB = p1->getBody()->getBoxBody();
		const bool attached = destroyedBodies.contains({bodyA.index1, bodyA.generation}) ||
							  destroyedBodies.contains({bodyB.index1, bodyB.generation});
		if (!attached) {
			continue;
		}

		recreateActualPose.insert(joint);

		const Joint::JointType type = joint->getJointType();
		if (type == Joint::MOTOR_JOINT || type == Joint::ROTATE_P_JOINT) {
			// Physical angle now = Box3D angle + old shift; that becomes the
			// new shift in the recreated (actual-pose) frame.
			const float oldShift = jointFrameShift.contains(joint) ? jointFrameShift[joint] : 0.0f;
			const float newShift = b3RevoluteJoint_GetAngle(joint->getBoxJoint()) + oldShift;
			jointFrameShift[joint] = newShift;

			if (type == Joint::ROTATE_P_JOINT) {
				static_cast<RotateJoint*>(joint)->setBoxFrameShift(newShift);
			}
		}
	}

	for (Joint* joint : recreateActualPose) {
		destroyBoxJoint(joint);
	}

	for (size_t i = 0; i < compounds.size(); ++i) {
		if (keep[i]) {
			continue;
		}

		// Keep member offsets: split components rebuild around the old
		// compound frame, so their baked hulls stay valid and cacheable.
		for (Primitive* member : compounds[i].members) {
			member->setBoxShape(b3_nullShapeId);
			member->getBody()->setBoxBody(b3_nullBodyId);
		}

		if (B3_IS_NON_NULL(compounds[i].body)) {
			b3DestroyBody(compounds[i].body);
		}
	}

	size_t writeIndex = 0;
	for (size_t i = 0; i < compounds.size(); ++i) {
		if (keep[i]) {
			if (writeIndex != i) {
				compounds[writeIndex] = std::move(compounds[i]);
			}
			++writeIndex;
		}
	}
	compounds.resize(writeIndex);

	for (const std::vector<Primitive*>* component : toBuild) {
		// Reuse the frame of the old compound that contributed most of the
		// members. A split then keeps every offset (and hull) unchanged.
		std::unordered_map<size_t, int> contributors;
		size_t bestIndex = SIZE_MAX;
		int bestCount = 0;

		for (Primitive* member : *component) {
			const auto it = owner.find(member);
			if (it == owner.end() || keep[it->second]) {
				continue;
			}
			int& count = contributors[it->second];
			++count;
			if (count > bestCount) {
				bestCount = count;
				bestIndex = it->second;
			}
		}

		if (bestIndex != SIZE_MAX) {
			const bool keepOffsets = contributors.size() == 1;
			const auto origin = destroyedOrigins.find(bestIndex);
			const auto motion = destroyedMotion.find(bestIndex);
			if (origin != destroyedOrigins.end()) {
				buildCompound(
					*component,
					origin->second,
					keepOffsets,
					&oldWorldFrames,
					motion != destroyedMotion.end() ? &motion->second.first : nullptr,
					motion != destroyedMotion.end() ? &motion->second.second : nullptr
				);
			}
			else {
				buildCompound(*component, component->front()->getBody()->getCoordinateFrame(), false, &oldWorldFrames);
			}
		}
		else {
			const CoordinateFrame origin = component->front()->getBody()->getCoordinateFrame();
			buildCompound(*component, origin, false, &oldWorldFrames);
		}
	}

	// Recreate dynamic (motor/rotate/glue) joints whose bodies were rebuilt.
	// Joints between untouched compounds stay intact.
	for (Joint* joint : dynamicJoints) {
		if (B3_IS_NULL(joint->getBoxJoint()) && joint->getActive()) {
			Primitive* p0 = joint->getPrimitive(0);
			Primitive* p1 = joint->getPrimitive(1);
			if (p0 != nullptr && p1 != nullptr && inWorld.contains(p0) && inWorld.contains(p1)) {
				createBoxJoint(joint);
			}
		}
	}

	recreateActualPose.clear();
	activeRigidJoints = std::move(activeRigid);
}

void Box3DPhysics::syncCompound(const Compound& compound, bool syncMembers)
{
	const b3WorldTransform transform = b3Body_GetTransform(compound.body);
	const Vector3 linear = fromB3(b3Body_GetLinearVelocity(compound.body));
	const Vector3 angular = fromB3(b3Body_GetAngularVelocity(compound.body));
	const CoordinateFrame compoundFrame = fromB3(transform);

	// Only roots need fresh PVs between substeps: controllers/force
	// distribution read branch roots, and every member is synced once per
	// World::step. Walking a thousand-member compound four times a frame for
	// non-root parts dominated large welded assemblies.
	for (Primitive* member : compound.members) {
		if (!syncMembers && member != compound.root) {
			continue;
		}
		if (!livePrimitives.contains(member)) {
			continue;
		}
		const CoordinateFrame worldFrame = compoundFrame * member->getBoxOffset();
		const Vector3 pointVelocity = linear + angular.cross(worldFrame.translation - compoundFrame.translation);
		member->getBody()->setPhysicsState(worldFrame, Velocity(pointVelocity, angular));
	}
}

void Box3DPhysics::syncCompoundBody(b3BodyId bodyId, bool syncMembers)
{
	for (const Compound& compound : compounds) {
		if (B3_ID_EQUALS(compound.body, bodyId)) {
			syncCompound(compound, syncMembers);
			return;
		}
	}
}

void Box3DPhysics::syncCompoundMembers(b3BodyId bodyId)
{
	syncCompoundBody(bodyId, true);
}

void Box3DPhysics::syncPrimitiveTransform(Primitive* primitive)
{
	const b3BodyId bodyId = primitive->getBody()->getBoxBody();
	if (B3_IS_NULL(bodyId)) {
		return;
	}

	const CoordinateFrame compoundFrame =
		primitive->getBody()->getCoordinateFrame() * primitive->getBoxOffset().inverse();
	b3Body_SetTransform(bodyId, toB3(compoundFrame.translation), toB3Quat(compoundFrame));
	syncCompoundMembers(bodyId);
}

void Box3DPhysics::syncPrimitiveVelocity(Primitive* primitive)
{
	const b3BodyId bodyId = primitive->getBody()->getBoxBody();
	if (B3_IS_NULL(bodyId)) {
		return;
	}

	// Rigid-body point velocity: derive the compound origin velocity from
	// this part's velocity (angular velocity is shared).
	const Velocity& velocity = primitive->getBody()->getVelocity();
	const Compound* compound = nullptr;
	for (const Compound& candidate : compounds) {
		if (B3_ID_EQUALS(candidate.body, bodyId)) {
			compound = &candidate;
			break;
		}
	}
	if (compound == nullptr) {
		return;
	}

	const Vector3 originPos = fromB3(b3Body_GetTransform(bodyId).p);
	const Vector3 originVelocity =
		velocity.linear + velocity.rotational.cross(originPos - primitive->getBody()->getCoordinateFrame().translation);
	b3Body_SetAwake(bodyId, true);
	b3Body_SetLinearVelocity(bodyId, toB3(originVelocity));
	b3Body_SetAngularVelocity(bodyId, toB3(velocity.rotational));
	syncCompoundMembers(bodyId);
}

void Box3DPhysics::setTransform(Primitive* primitive, const CoordinateFrame& transform)
{
	primitive->getBody()->setCoordinateFrame(transform);
	syncPrimitiveTransform(primitive);
}

void Box3DPhysics::setVelocity(Primitive* primitive, const Velocity& velocity)
{
	primitive->getBody()->setVelocity(velocity);
	syncPrimitiveVelocity(primitive);
}

void Box3DPhysics::setAwake(Primitive* primitive, bool awake)
{
	std::set<std::pair<int32_t, uint16_t>> woken;
	auto wakeBody = [&](Body* body) {
		const b3BodyId bodyId = body->getBoxBody();
		if (B3_IS_NON_NULL(bodyId) && woken.insert({bodyId.index1, bodyId.generation}).second) {
			b3Body_SetAwake(bodyId, awake);
		}
	};

	std::vector<Body*> stack{primitive->getBody()->getRoot()};
	while (!stack.empty()) {
		Body* body = stack.back();
		stack.pop_back();
		wakeBody(body);

		for (int i = 0; i < body->numChildren(); ++i) {
			stack.push_back(body->getChild(i));
		}
	}
}

void Box3DPhysics::applyForce(Primitive* primitive, const Vector3& force, const Vector3& worldPoint)
{
	const b3BodyId bodyId = primitive->getBody()->getBoxBody();
	if (B3_IS_NON_NULL(bodyId)) {
		b3Body_ApplyForce(bodyId, toB3(force), toB3(worldPoint), true);
	}
}

void Box3DPhysics::applyTorque(Primitive* primitive, const Vector3& torque)
{
	const b3BodyId bodyId = primitive->getBody()->getBoxBody();
	if (B3_IS_NON_NULL(bodyId)) {
		b3Body_ApplyTorque(bodyId, toB3(torque), true);
	}
}

void Box3DPhysics::createBoxJoint(Joint* joint)
{
	Primitive* first = joint->getPrimitive(0);
	Primitive* second = joint->getPrimitive(1);
	if (first == nullptr || second == nullptr || first == second) {
		return;
	}

	const b3BodyId bodyA = first->getBody()->getBoxBody();
	const b3BodyId bodyB = second->getBody()->getBoxBody();
	if (B3_IS_NULL(bodyA) || B3_IS_NULL(bodyB) || !joint->getActive()) {
		return;
	}
	if (B3_ID_EQUALS(bodyA, bodyB)) {
		return; // same rigid compound: internal constraint is meaningless
	}
	{
		const b3WorldId worldA = b3Body_GetWorld(bodyA);
		const b3WorldId worldB = b3Body_GetWorld(bodyB);
		const bool sameWorld = worldA.index1 == worldId.index1 && worldA.generation == worldId.generation &&
							   worldB.index1 == worldId.index1 && worldB.generation == worldId.generation;
		if (!sameWorld) {
			return;
		}
	}

	destroyBoxJoint(joint);

	const Joint::JointType type = joint->getJointType();
	b3JointId jointId = b3_nullJointId;

	const CoordinateFrame frameA = first->getBoxOffset() * joint->getJointCoord(0);
	CoordinateFrame frameB = second->getBoxOffset() * joint->getJointCoord(1);

	if (recreateActualPose.contains(joint)) {
		// Born satisfied: derive frameB from the compound bodies' exact
		// current transforms so the world frames coincide now. The commanded
		// pose is restored via the spring target offset (motors) or the
		// absolute channel (RotateP).
		const CoordinateFrame worldFrame = fromB3(b3Body_GetTransform(bodyA)) * frameA;
		frameB = fromB3(b3Body_GetTransform(bodyB)).inverse() * worldFrame;
	}

	if (type == Joint::ROTATE_JOINT || type == Joint::ROTATE_P_JOINT || type == Joint::ROTATE_V_JOINT ||
		type == Joint::MOTOR_JOINT) {
		b3RevoluteJointDef def = b3DefaultRevoluteJointDef();
		def.base.bodyIdA = bodyA;
		def.base.bodyIdB = bodyB;
		def.base.localFrameA = toB3Transform(frameA);
		def.base.localFrameB = toB3Transform(frameB);
		def.base.userData = joint;
		def.base.collideConnected = false;

		// Position-servo (spring) joints: MotorJoint currentAngle and RotateP
		// channel values are target poses in the old engine (kinematic links /
		// RotateConnector spring to goal). A velocity motor with no position
		// target integrates forever once set, which spun character limbs
		// continuously. Use Box3D's revolute spring to an absolute target
		// angle instead; it produces zero torque once the pose is reached.
		const float massScale = std::max(
			1.0f, first->getBody()->getRoot()->getBranchMass() + second->getBody()->getRoot()->getBranchMass()
		);

		// Size position-servo caps from the torque gravity actually applies
		// about the hinge, not just branch mass: a long or heavy limb needs far
		// more torque than a per-mass constant, and a saturated spring behaves
		// like an undamped pendulum (limbs rang for seconds after each command
		// while the capped torque was smaller than gravity's).
		const b3Vec3 pivot = b3TransformWorldPoint(b3Body_GetTransform(bodyA), toB3(frameA.translation));
		float holdingTorque = 0.0f;
		for (b3BodyId member : {bodyA, bodyB}) {
			const b3MassData massData = b3Body_GetMassData(member);
			if (massData.mass > 0.0f) {
				const b3Vec3 center = b3Body_GetWorldCenter(member);
				holdingTorque += massData.mass * Units::kmsAccelerationToRbx(Constants::getKmsGravity()).y *
								 b3Length(b3SubPos(center, pivot));
			}
		}
		const float servoCap = 2.0f * std::abs(holdingTorque) + 100.0f;

		if (type == Joint::MOTOR_JOINT) {
			def.enableSpring = true;
			def.hertz = 12.0f;
			def.dampingRatio = 1.0f;
			def.maxSpringTorque = servoCap;
			def.targetAngle = static_cast<MotorJoint*>(joint)->getSignedBoxAngle();
		}
		else if (type == Joint::ROTATE_P_JOINT) {
			def.enableSpring = true;
			def.hertz = 15.0f;
			def.dampingRatio = 1.0f;
			def.maxSpringTorque = servoCap;
			def.targetAngle = 0.0f;
		}
		else if (type == Joint::ROTATE_JOINT) {
			// Plain Rotate is a free hinge in the old engine (no angular
			// connector); wheels/doors must roll freely.
		}
		else if (type == Joint::ROTATE_V_JOINT) {
			// Velocity channel: motor speed is driven from RotateVJoint::stepUi.
			def.enableMotor = true;
			def.maxMotorTorque = 500.0f * massScale + 100.0f;
			def.motorSpeed = 0.0f;
		}
		jointId = b3CreateRevoluteJoint(worldId, &def);

		if (type == Joint::MOTOR_JOINT && !recreateActualPose.contains(joint)) {
			// Born in original frames (first creation or reactivation):
			// any stale shift from a previous era no longer applies.
			jointFrameShift.erase(joint);
		}

		if (type == Joint::ROTATE_P_JOINT && B3_IS_NON_NULL(jointId)) {
			if (!recreateActualPose.contains(joint)) {
				// First creation in original frames: capture twist as rest.
				const float initialAngle = b3RevoluteJoint_GetAngle(jointId);
				static_cast<RotateJoint*>(joint)->setBoxInitialAngle(initialAngle);
				static_cast<RotateJoint*>(joint)->setBoxFrameShift(0.0f);
				jointFrameShift.erase(joint);
				b3RevoluteJoint_SetTargetAngle(jointId, initialAngle);
			}
			// Recreation: born at actual pose (angle ~0 in new frame);
			// stepUi drives to initial + channel - shift from here.
		}
	}
	else if (type == Joint::GLUE_JOINT) {
		b3WeldJointDef def = b3DefaultWeldJointDef();
		def.base.bodyIdA = bodyA;
		def.base.bodyIdB = bodyB;
		def.base.localFrameA = toB3Transform(frameA);
		def.base.localFrameB = toB3Transform(frameB);
		def.base.userData = joint;
		def.base.collideConnected = false;
		// Breaking is evaluated manually in stepSubstep (normal-only, as the
		// old NormalBreakConnector); disable Box3D's native total-magnitude
		// threshold events.
		def.base.forceThreshold = std::numeric_limits<float>::max() * 0.25f;
		def.base.torqueThreshold = std::numeric_limits<float>::max() * 0.25f;
		jointId = b3CreateWeldJoint(worldId, &def);
	}

	joint->setBoxJoint(jointId);

	if (type == Joint::GLUE_JOINT && B3_IS_NON_NULL(jointId)) {
		glueJoints.insert(joint);
	}
}

void Box3DPhysics::destroyBoxJoint(Joint* joint)
{
	glueJoints.erase(joint);

	if (B3_IS_NON_NULL(joint->getBoxJoint())) {
		b3DestroyJoint(joint->getBoxJoint(), true);
		joint->setBoxJoint(b3_nullJointId);
	}
}

void Box3DPhysics::insertJoint(Joint* joint)
{
	topologyVersion++;
	world->invalidateJointsCache();
	const Joint::JointType type = joint->getJointType();
	if (type == Joint::WELD_JOINT || type == Joint::SNAP_JOINT) {
		// Rigid membership is handled by compound bodies. Topology changes
		// are detected once per step in syncPrimitiveStates (comparing the
		// active rigid set) rather than rebuilding here: load-time
		// MakeJoints inserts thousands of joints and queries between them
		// would otherwise rebuild all compounds each time.
		return;
	}
	if (type == Joint::NO_JOINT || type == Joint::ANCHOR_JOINT || type == Joint::FREE_JOINT) {
		return;
	}

	dynamicJoints.insert(joint);
	createBoxJoint(joint);
}

void Box3DPhysics::removeJoint(Joint* joint)
{
	topologyVersion++;
	// Joint destruction funnels through here (including ~Joint), unlike
	// World::removeJoint which many deletion paths bypass.
	world->invalidateJointsCache();
	dynamicJoints.erase(joint);
	jointFrameShift.erase(joint);
	destroyBoxJoint(joint);

	// Rigid topology changes are picked up by the per-step comparison in
	// syncPrimitiveStates.
}

void Box3DPhysics::flushTopology()
{
	if (!B3_IS_NON_NULL(worldId)) {
		return;
	}
	compoundsDirty = true;
	stepsSinceRebuild = 6;
	syncPrimitiveStates();
}

void Box3DPhysics::syncPrimitiveStates()
{
	++stepsSinceRebuild;

	// Full rebuilds are debounced: during active destruction/editing many
	// topology changes arrive per frame, and rebuilding (destroying and
	// recreating every body/shape/joint) resets contacts and wakes all
	// islands. Coalesce to at most one rebuild per 6 steps; incremental
	// paths (singletons, shape recreation, compound member removal)
	// handle the common cases in the meantime.
	auto tryRebuild = [&]() {
		if (!compoundsDirty || stepsSinceRebuild < 6) {
			return;
		}
		ensureCompounds();
		stepsSinceRebuild = 0;
		syncedTopologyVersion = topologyVersion;
	};

	// The partition BFS only runs when topology-affecting calls happened
	// since the last sync (joint/prim insert/remove bump the version);
	// TreeStage activation swaps ride on those same calls.
	if (compoundsDirty || (topologyVersion != syncedTopologyVersion && compoundPartitionChanged())) {
		compoundsDirty = true;
		tryRebuild();
	}
	if (!compoundsDirty) {
		syncedTopologyVersion = topologyVersion;
	}

	tryRebuild();

	// Compound static/sleep state must match member flags (AND/OR rules in
	// buildCompound); rebuild if a toggle changed the outcome.
	for (const Compound& compound : compounds) {
		bool wantStatic = false;
		bool wantSleep = true;
		for (Primitive* member : compound.members) {
			wantStatic = wantStatic || member->isAnchored() || member->getAnchor() || member->getDragging();
			wantSleep = wantSleep && member->getCanSleep();
		}

		const b3BodyType desiredType = wantStatic ? b3_staticBody : b3_dynamicBody;
		if (b3Body_GetType(compound.body) != desiredType) {
			compoundsDirty = true;
			break;
		}

		// Sleep enablement is a body property, not topology. A humanoid
		// torso (CanSleep=false) joining an existing rigid compound used to
		// leave enableSleep=true; requesting a rebuild every step because of
		// it hitched map-scale scenes every six frames.
		if (!wantStatic && b3Body_IsSleepEnabled(compound.body) != wantSleep) {
			b3Body_EnableSleep(compound.body, wantSleep);
		}
	}
	tryRebuild();

	// Refresh dynamic joints: create newly-active ones, drop deactivated
	// ones, and re-push motor targets (reparenting can flip the sign).
	std::vector<Joint*> joints(dynamicJoints.begin(), dynamicJoints.end());
	for (Joint* joint : joints) {
		if (joint->getActive()) {
			if (B3_IS_NULL(joint->getBoxJoint())) {
				createBoxJoint(joint);
			}
			else if (joint->getJointType() == Joint::MOTOR_JOINT) {
				const float shift = jointFrameShift.contains(joint) ? jointFrameShift[joint] : 0.0f;
				const float target =
					std::remainder(static_cast<MotorJoint*>(joint)->getSignedBoxAngle() - shift, 6.283185307179586f);
				b3RevoluteJoint_SetTargetAngle(joint->getBoxJoint(), target);
			}
		}
		else if (B3_IS_NON_NULL(joint->getBoxJoint())) {
			destroyBoxJoint(joint);
		}
	}
}

namespace {

void applyBranchForceToBody(
	Body* body,
	float branchMass,
	std::map<std::pair<int32_t, uint16_t>, float>& massByCompound,
	std::map<std::pair<int32_t, uint16_t>, b3BodyId>& bodyByKey
)
{
	if (B3_IS_NON_NULL(body->getBoxBody()) && branchMass > 0.0f) {
		const b3BodyId bodyId = body->getBoxBody();
		const auto key = std::make_pair(bodyId.index1, bodyId.generation);
		massByCompound[key] += body->getMass();
		bodyByKey[key] = bodyId;
	}

	for (int i = 0; i < body->numChildren(); ++i) {
		applyBranchForceToBody(body->getChild(i), branchMass, massByCompound, bodyByKey);
	}
}

} // namespace

namespace {

bool simBodyBelongsToWorld(SimBody* simBody, b3WorldId worldId)
{
	Body* body = simBody->getBody();
	if (body == nullptr || B3_IS_NULL(body->getBoxBody())) {
		return false;
	}
	const b3WorldId bodyWorld = b3Body_GetWorld(body->getBoxBody());
	return bodyWorld.index1 == worldId.index1 && bodyWorld.generation == worldId.generation;
}

} // namespace

void Box3DPhysics::applyAccumulatedForces()
{
	// Only roots that actually accumulated this substep (registry), instead
	// of walking every primitive to collect roots at 240 Hz.
	std::set<SimBody*> roots = SimBody::snapshotAccumulated();
	substepForceRoots.clear();

	for (SimBody* simBody : roots) {
		if (!simBodyBelongsToWorld(simBody, worldId)) {
			continue;
		}
		Body* root = simBody->getBody();
		substepForceRoots.push_back(root);
		// The branch accumulator includes gravity (as the old kernel's did,
		// for controller feed-forward); Box3D bodies apply gravity
		// themselves, so subtract it before distributing to avoid doubling.
		const float branchMass = root->getBranchMass();
		const Vector3 gravityForce(0.0f, branchMass * Units::kmsAccelerationToRbx(Constants::getKmsGravity()).y, 0.0f);
		const Vector3 force = root->getBranchForce() - gravityForce;
		const Vector3 torque = root->getBranchTorque();
		if (force.isZero() && torque.isZero()) {
			continue;
		}

		std::map<std::pair<int32_t, uint16_t>, float> massByCompound;
		std::map<std::pair<int32_t, uint16_t>, b3BodyId> bodyByKey;
		applyBranchForceToBody(root, branchMass, massByCompound, bodyByKey);

		for (const auto& entry : massByCompound) {
			if (branchMass <= 0.0f) {
				continue;
			}
			const float fraction = entry.second / branchMass;
			if (fraction <= 0.0f) {
				continue;
			}
			const b3BodyId bodyId = bodyByKey[entry.first];
			b3Body_ApplyForceToCenter(bodyId, toB3(force * fraction), true);
			b3Body_ApplyTorque(bodyId, toB3(torque * fraction), true);
		}
	}
}

void Box3DPhysics::clearAccumulatedForces()
{
	std::set<SimBody*> processed;

	for (SimBody* simBody : SimBody::snapshotAccumulated()) {
		if (!simBodyBelongsToWorld(simBody, worldId)) {
			continue;
		}
		simBody->getBody()->resetAccumulators();
		processed.insert(simBody);
	}

	SimBody::eraseAccumulated(processed);
}

void Box3DPhysics::stepSubstep()
{
	if (!B3_IS_NON_NULL(worldId)) {
		return;
	}

	struct PrimPair
	{
		Primitive* first;
		Primitive* second;
	};
	std::vector<PrimPair> beginPairs;
	std::vector<PrimPair> endPairs;
	std::vector<Joint*> brokenJoints;

	{
		applyAccumulatedForces();
		b3World_Step(worldId, kFixedStep, 1);

		// Publish root PVs only for compounds whose branch accumulated forces
		// this substep: the controller pass that reads them re-accumulates
		// every substep, so this is exactly the set that needs fresh values.
		// Free-falling parts have no accumulator and are published once per
		// frame by syncTransforms instead of four times.
		std::set<std::pair<int32_t, uint16_t>> syncedRoots;
		for (Body* root : substepForceRoots) {
			const b3BodyId rootBody = root->getBoxBody();
			if (B3_IS_NULL(rootBody) || !syncedRoots.insert({rootBody.index1, rootBody.generation}).second) {
				continue;
			}
			for (const Compound& compound : compounds) {
				if (B3_ID_EQUALS(compound.body, rootBody)) {
					if (b3Body_IsAwake(compound.body)) {
						syncCompound(compound, false);
					}
					break;
				}
			}
		}

		// Collect events before dispatching any of them: Touched handlers
		// run Lua that may delete parts (e.g. a rocket removing its shaft),
		// which destroys shapes/bodies. Touching Box3D ids or Primitive
		// pointers from later events after that segfaults. Dispatch happens
		// below, after every fetch, guarded by the live registries.
		const b3ContactEvents contactEvents = b3World_GetContactEvents(worldId);
		for (int j = 0; j < contactEvents.beginCount; ++j) {
			auto* first = static_cast<Primitive*>(b3Shape_GetUserData(contactEvents.beginEvents[j].shapeIdA));
			auto* second = static_cast<Primitive*>(b3Shape_GetUserData(contactEvents.beginEvents[j].shapeIdB));
			if (first != nullptr && second != nullptr) {
				beginPairs.push_back({first, second});
			}
		}
		for (int j = 0; j < contactEvents.endCount; ++j) {
			auto* first = static_cast<Primitive*>(b3Shape_GetUserData(contactEvents.endEvents[j].shapeIdA));
			auto* second = static_cast<Primitive*>(b3Shape_GetUserData(contactEvents.endEvents[j].shapeIdB));
			if (first != nullptr && second != nullptr) {
				endPairs.push_back({first, second});
			}
		}

		const b3JointEvents jointEvents = b3World_GetJointEvents(worldId);
		for (int j = 0; j < jointEvents.count; ++j) {
			auto* joint = static_cast<Joint*>(jointEvents.jointEvents[j].userData);
			if (joint != nullptr && joint->isBreakable()) {
				brokenJoints.push_back(joint);
			}
		}

		// Glue breaks on the normal component only (old
		// NormalBreakConnector); Box3D weld thresholds use total magnitude.
		for (Joint* joint : glueJoints) {
			if (!B3_IS_NON_NULL(joint->getBoxJoint())) {
				continue;
			}

			Primitive* prim0 = joint->getPrimitive(0);
			if (prim0 == nullptr || !livePrimitives.contains(prim0)) {
				continue;
			}

			const b3Vec3 constraintForce = b3Joint_GetConstraintForce(joint->getBoxJoint());
			const Vector3 normal =
				prim0->getBody()->getCoordinateFrame().rotation * joint->getJointCoord(0).rotation.getColumn(2);
			const float normalForce =
				fabsf(constraintForce.x * normal.x + constraintForce.y * normal.y + constraintForce.z * normal.z);

			if (normalForce > static_cast<GlueJoint*>(joint)->getMaxForce()) {
				brokenJoints.push_back(joint);
			}
		}
	}

	clearAccumulatedForces();

	// Dispatch phase: handlers may delete parts and destroy joints, so
	// re-validate every target against the live registries (pointer-value
	// membership only, never dereferencing a possibly-dead object).
	for (auto* joint : brokenJoints) {
		if ((dynamicJoints.contains(joint) || glueJoints.contains(joint)) && joint->isBreakable()) {
			world->onBox3DJointBroken(joint);
		}
	}
	for (const auto& pair : beginPairs) {
		if (livePrimitives.contains(pair.first) && livePrimitives.contains(pair.second)) {
			world->getContactManager().onNewPair(pair.first, pair.second);
		}
		if (livePrimitives.contains(pair.first) && pair.first->getOwner() != nullptr &&
			pair.first->getOwner()->reportTouches() && livePrimitives.contains(pair.second)) {
			world->onPrimitiveTouched(pair.first, pair.second);
		}
		if (livePrimitives.contains(pair.second) && pair.second->getOwner() != nullptr &&
			pair.second->getOwner()->reportTouches() && livePrimitives.contains(pair.first)) {
			world->onPrimitiveTouched(pair.second, pair.first);
		}
	}
	for (const auto& pair : endPairs) {
		if (livePrimitives.contains(pair.first) && livePrimitives.contains(pair.second)) {
			world->getContactManager().onReleasePair(pair.first, pair.second);
		}
	}
}

void Box3DPhysics::syncTransforms()
{
	if (!B3_IS_NON_NULL(worldId)) {
		return;
	}

	for (const Compound& compound : compounds) {
		// Sleeping compounds did not move; their member PVs are already
		// current (teleports sync explicitly via syncPrimitiveTransform).
		if (b3Body_IsAwake(compound.body)) {
			syncCompound(compound, true);
		}
	}
}

Primitive* Box3DPhysics::primitiveForShape(b3ShapeId shapeId) const
{
	return static_cast<Primitive*>(b3Shape_GetUserData(shapeId));
}

void Box3DPhysics::getPrimitivesTouchingExtents(
	const Extents& extents, const Primitive* ignore, G3D::Array<Primitive*>& found
)
{
	if (!B3_IS_NON_NULL(worldId)) {
		return;
	}
	b3AABB aabb = {toB3(extents.min()), toB3(extents.max())};
	b3QueryFilter filter = b3DefaultQueryFilter();
	filter.maskBits = ~uint64_t{0};
	struct Context
	{
		const Primitive* ignore;
		G3D::Array<Primitive*>* found;
	} context{ignore, &found};
	b3World_OverlapAABB(worldId, aabb, filter, gatherTouchingPrimitive, &context);
}

void Box3DPhysics::getPrimitivesTouchingRay(const G3D::Ray& ray, G3D::Array<Primitive*>& found)
{
	if (!B3_IS_NON_NULL(worldId)) {
		return;
	}
	const Vector3 end = ray.origin + ray.direction;
	Extents extents = Extents::vv(ray.origin, end);
	extents.expand(1.0f);
	b3AABB aabb = {toB3(extents.min()), toB3(extents.max())};
	b3QueryFilter filter = b3DefaultQueryFilter();
	filter.maskBits = ~uint64_t{0};
	b3World_OverlapAABB(worldId, aabb, filter, gatherPrimitive, &found);
}

bool Box3DPhysics::isTouching(const Primitive* first, const Primitive* second, float overlapIgnored)
{
	if (!B3_IS_NON_NULL(first->getBoxShape()) || !B3_IS_NON_NULL(second->getBoxShape())) {
		return false;
	}
	if (!first->getCanCollide() || !second->getCanCollide() || first->getDragging() || second->getDragging()) {
		return false;
	}

	b3ContactData contacts[8];
	const int count = b3Shape_GetContactData(first->getBoxShape(), contacts, 8);
	for (int i = 0; i < count; ++i) {
		const bool matches = B3_ID_EQUALS(contacts[i].shapeIdA, second->getBoxShape()) ||
							 B3_ID_EQUALS(contacts[i].shapeIdB, second->getBoxShape());
		if (!matches) {
			continue;
		}
		for (int manifold = 0; manifold < contacts[i].manifoldCount; ++manifold) {
			const b3Manifold& data = contacts[i].manifolds[manifold];
			for (int point = 0; point < data.pointCount; ++point) {
				if (data.points[point].separation < -overlapIgnored) {
					return true;
				}
			}
		}
	}

	if (overlapIgnored > 0.001f) {
		return false;
	}

	// Contacts are stale after a teleport (b3Body_SetTransform does not
	// rebuild them), so fall back to an exact shape-overlap query at the
	// current pose — this is what drag placement checks need.
	b3ShapeProxy proxy{};
	b3Vec3 cornerPoints[8];
	const CoordinateFrame& frame = second->getBody()->getCoordinateFrame();
	if (second->getPrimitiveType() == Geometry::GEOMETRY_BALL) {
		cornerPoints[0] = b3Vec3_zero;
		proxy.points = cornerPoints;
		proxy.count = 1;
		proxy.radius = second->getRadius();
	}
	else {
		const Vector3 half = second->getGridSize() * 0.5f;
		const Vector3 signs[8] = {
			{-half.x, -half.y, -half.z},
			{half.x, -half.y, -half.z},
			{half.x, half.y, -half.z},
			{-half.x, half.y, -half.z},
			{-half.x, -half.y, half.z},
			{half.x, -half.y, half.z},
			{half.x, half.y, half.z},
			{-half.x, half.y, half.z},
		};
		for (int i = 0; i < 8; ++i) {
			const Vector3 rotated = frame.rotation * signs[i];
			cornerPoints[i] = {rotated.x, rotated.y, rotated.z};
		}
		proxy.points = cornerPoints;
		proxy.count = 8;
		proxy.radius = 0.0f;
	}

	b3Pos origin = {frame.translation.x, frame.translation.y, frame.translation.z};
	b3QueryFilter filter = b3DefaultQueryFilter();
	filter.maskBits = ~uint64_t{0};
	OverlapContext context{first->getBoxShape(), false};
	b3World_OverlapShape(worldId, origin, &proxy, filter, shapeOverlapFound, &context);
	return context.found;
}

} // namespace RBX
