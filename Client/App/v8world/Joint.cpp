#include "v8world/Joint.h"

#include "util/Face.h"
#include "util/Math.h"
#include "v8world/Box3DPhysics.h"
#include "v8world/Primitive.h"
#include "v8world/World.h"

#include <cstddef>

namespace RBX {

CoordinateFrame Joint::align(Primitive* pMove, Primitive* pStay)
{
	return CoordinateFrame();
}

bool Joint::joinsFace(Primitive* primitive, NormalId normalId) const
{
	return false;
}

Joint::~Joint()
{
	// Always unregister: rigid joints have no Box3D joint (boxJoint null)
	// but may still sit in registries/caches keyed by this pointer.
	if (World* world = getWorld()) {
		world->getBox3D().removeJoint(this);
	}
	else if (B3_IS_NON_NULL(boxJoint)) {
		b3DestroyJoint(boxJoint, true);
	}
}

void Joint::setJointOwner(IJointOwner* value)
{
	jointOwner = value;
}

IJointOwner* Joint::getJointOwner() const
{
	return jointOwner;
}

bool Joint::canBuildJoint(Primitive* p0, Primitive* p1, NormalId nId0, NormalId nId1, float angleMax, float planarMax)
{
	if (!Math::fuzzyAxisAligned(p0->getCoordinateFrame().rotation, p1->getCoordinateFrame().rotation, angleMax)) {
		return false;
	}

	Face f0 = p0->getFaceInWorld(nId0);
	Face f1 = p1->getFaceInWorld(nId1);

	if (!Face::hasOverlap(f0, f1, 0.35f)) {
		return false;
	}

	return Face::overlapWithinPlanes(f0, f1, planarMax) ? true : false;
}

bool Joint::canBuildJointTight(Primitive* p0, Primitive* p1, NormalId nId0, NormalId nId1)
{
	return canBuildJoint(p0, p1, nId0, nId1, 0.01f, 0.01f);
}

bool Joint::canBuildJointLoose(Primitive* p0, Primitive* p1, NormalId nId0, NormalId nId1)
{
	return canBuildJoint(p0, p1, nId0, nId1, 0.05f, 0.05f);
}

Joint::Joint(
	Primitive* prim0, Primitive* prim1, const CoordinateFrame& _jointCoord0, const CoordinateFrame& _jointCoord1
)
	: Edge(prim0, prim1), jointOwner(nullptr), active(false)
{
	jointCoord0 = Math::snapToGrid(_jointCoord0, 0.1f);
	jointCoord1 = Math::snapToGrid(_jointCoord1, 0.1f);
}

Joint::Joint() : Edge(nullptr, nullptr), jointOwner(nullptr), active(false)
{
}

void Joint::setPrimitive(int i, Primitive* p)
{
	if (p != getPrimitive(i)) {

		World* world = getWorld();

		// Nulling/replacing an endpoint must tear down the Box3D joint too,
		// or the old parts stay attached invisibly.
		if (B3_IS_NON_NULL(boxJoint)) {
			if (world != nullptr) {
				world->getBox3D().removeJoint(this);
			}
			else {
				b3DestroyJoint(boxJoint, true);
				boxJoint = b3_nullJointId;
			}
		}

		if (world != nullptr && getPrimitive(i) != nullptr) {
			world->onJointPrimitiveNulling(this, getPrimitive(i));
		}

		Edge::setPrimitive(i, p);

		if (world != nullptr && p != nullptr) {
			world->onJointPrimitiveSet(this, p);
			world->getBox3D().insertJoint(this);
		}
	}
}

void Joint::setJointCoord(int i, const CoordinateFrame& c)
{
	if (c != getJointCoord(i)) {
		if (i == 0) {
			jointCoord0 = c;
		}
		else {
			jointCoord1 = c;
		}

		if (World* world = getWorld()) {
			world->removeJoint(this);
			world->insertJoint(this);
		}
	}
}

} // namespace RBX
