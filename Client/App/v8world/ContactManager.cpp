#include "util/HitTestFilter.h"
#include "v8world/Box3DPhysics.h"
#include "v8world/Contact.h"
#include "v8world/SpatialHash.h"
#include "v8world/World.h"

#include <algorithm>
#include <set>

namespace RBX {

bool ContactManager::ignoreBool;

ContactManager::ContactManager(World* world) : spatialHash(new SpatialHash(world, this)), world(world)
{
}

void ContactManager::getPrimitivesTouchingExtents(
	const Extents& extents, const Primitive* ignore, G3D::Array<Primitive*>& found
)
{
	world->getBox3D().getPrimitivesTouchingExtents(extents, ignore, found);
}

void ContactManager::onReleasePair(Primitive* p0, Primitive* p1)
{
	Contact* contact = Primitive::getContact(p0, p1);

	if (contact != nullptr) {
		world->destroyContact(contact);
	}
}

void ContactManager::onPrimitiveAdded(Primitive* p)
{
	(void) p;
}

void ContactManager::onPrimitiveRemoved(Primitive* p)
{
	// Destroy the part's contacts (as the old SpatialHash removal did):
	// leaving them alive lets TreeStage::process dereference assemblies of
	// deleted primitives.
	Contact* contact;
	while ((contact = p->getFirstContact()) != nullptr) {
		world->destroyContact(contact);
	}
}

void ContactManager::onPrimitiveExtentsChanged(Primitive* p)
{
	(void) p;
}

void ContactManager::stepWorld()
{
}

ContactManager::~ContactManager()
{
	delete spatialHash;
}

Primitive* ContactManager::getSlowHit(
	const G3D::Array<Primitive*>& primitives,
	const G3D::Ray& unitRay,
	const G3D::Array<const Primitive*>* ignorePrim,
	const HitTestFilter* filter,
	Vector3& hitPoint,
	float maxDistance,
	bool& inside,
	bool& stopped
) const
{
	float bestOffset = maxDistance;
	float stopOffset = maxDistance;
	Primitive* bestPrimitive = nullptr;

	stopped = false;
	inside = false;

	for (int i = 0; i < primitives.size(); ++i) {
		Primitive* primitive = primitives[i];

		bool notIgnored;

		if (ignorePrim != nullptr) {
			notIgnored = !ignorePrim->contains(primitive);
		}
		else {
			notIgnored = true;
		}

		HitTestFilter::Result result;

		if (filter != nullptr) {
			result = filter->filterResult(primitive);
		}
		else {
			result = HitTestFilter::INCLUDE_PRIM;
		}

		if (notIgnored && result != HitTestFilter::IGNORE_PRIM) {
			Vector3 worldPos = primitive->getCoordinateFrame().translation;
			float radius = primitive->getRadius();

			float along = (worldPos - unitRay.origin).dot(unitRay.direction);

			if ((worldPos - (unitRay.origin + unitRay.direction * along)).magnitude() <= radius) {
				Vector3 thisHitPoint(0.0f, 0.0f, 0.0f);
				bool thisInside;

				if (primitive->hitTest(unitRay, thisHitPoint, thisInside)) {
					float distance = (thisHitPoint - unitRay.origin).dot(unitRay.direction);

					if (distance > 0.0f) {
						switch (result) {
						case HitTestFilter::STOP_TEST:
							if (distance < stopOffset) {
								stopped = true;
								stopOffset = distance;
							}
							break;

						case HitTestFilter::INCLUDE_PRIM:
							if (distance < bestOffset) {
								inside = thisInside;
								bestOffset = distance;
								hitPoint = thisHitPoint;
								bestPrimitive = primitive;
							}
							break;
						}
					}
				}
			}
		}
	}

	if (stopped && bestPrimitive != nullptr && bestOffset < stopOffset) {
		stopped = false;
	}

	return bestPrimitive;
}

bool ContactManager::intersectingOthers(Primitive* check, const std::set<Primitive*>& checkSet, float overlapIgnored)
{
	G3D::Array<Primitive*> touching;
	world->getBox3D().getPrimitivesTouchingExtents(check->getExtentsWorld(), nullptr, touching);

	for (int i = 0; i < touching.size(); ++i) {
		Primitive* other = touching[i];
		if (other != check && !checkSet.contains(other) && world->getBox3D().isTouching(check, other, overlapIgnored)) {
			return true;
		}
	}

	return false;
}

Primitive* ContactManager::getFastHit(
	const G3D::Ray& worldRay,
	const G3D::Array<const Primitive*>* ignorePrim,
	const HitTestFilter* filter,
	Vector3& hitPointWorld,
	bool& inside,
	bool& stopped
) const
{
	G3D::Array<Primitive*> primitives;

	float length = worldRay.direction.magnitude();
	float maxDistance = std::min(5000.0f, length);

	G3D::Ray unitRay = worldRay.unit();

	world->getBox3D().getPrimitivesTouchingRay(worldRay, primitives);
	return getSlowHit(primitives, unitRay, ignorePrim, filter, hitPointWorld, maxDistance, inside, stopped);
}

Primitive* ContactManager::getHit(
	const G3D::Ray& ray,
	const G3D::Array<const Primitive*>* ignore,
	const HitTestFilter* filter,
	Vector3& hitPoint,
	bool& hitSurface
) const
{
	world->update();

	bool blocked;
	Primitive* hit = getFastHit(ray, ignore, filter, hitPoint, hitSurface, blocked);

	if (blocked) {
		hit = nullptr;
	}
	else if (hit != nullptr) {
		return hit;
	}

	hitPoint = Vector3::zero();
	hitSurface = false;

	return hit;
}

Primitive* ContactManager::getHitLegacy(
	const G3D::Ray& originDirection,
	const Primitive* ignorePrim,
	const HitTestFilter* filter,
	Vector3& hitPointWorld,
	float& distanceToHit,
	const float& maxSearchDepth
) const
{
	G3D::Ray worldRay =
		G3D::Ray::fromOriginAndDirection(originDirection.origin, originDirection.direction * maxSearchDepth);

	G3D::Array<const Primitive*> ignorePrims;

	if (ignorePrim != nullptr) {
		ignorePrims.append(ignorePrim);
	}

	Primitive* hit = getHit(worldRay, &ignorePrims, filter, hitPointWorld, ignoreBool);

	distanceToHit = hit != nullptr ? (hitPointWorld - worldRay.origin).magnitude() : 0.0f;

	return hit;
}

Primitive* ContactManager::getHit(
	const G3D::Ray& ray,
	const std::vector<const Primitive*>* ignore,
	const HitTestFilter* filter,
	Vector3& hitPoint,
	bool& hitSurface
) const
{
	G3D::Array<const Primitive*> ignored;

	ignored = *ignore;

	return getHit(ray, &ignored, filter, hitPoint, hitSurface);
}

Contact* ContactManager::createContact(Primitive* p0, Primitive* p1)
{
	if (p0->getPrimitiveType() > p1->getPrimitiveType()) {
		std::swap(p0, p1);
	}

	Geometry::GeometryType type0 = p0->getPrimitiveType();
	Geometry::GeometryType type1 = p1->getPrimitiveType();

	switch (type0) {

	case Geometry::GEOMETRY_BALL:

		switch (type1) {

		case Geometry::GEOMETRY_BALL:
			return new BallBallContact(p0, p1);

		case Geometry::GEOMETRY_BLOCK:
			return new BallBlockContact(p0, p1);
		}

	case Geometry::GEOMETRY_BLOCK:
		return new BlockBlockContact(p0, p1);
	}

	return nullptr;
}

void ContactManager::onNewPair(Primitive* p0, Primitive* p1)
{
	if (Primitive::getContact(p0, p1) == nullptr) {
		world->insertContact(createContact(p0, p1));
	}
}

void ContactManager::onPrimitiveGeometryTypeChanged(Primitive* p)
{
	G3D::Array<Contact*> newContacts;

	Contact* c;

	while ((c = p->getFirstContact()) != nullptr) {
		newContacts.append(createContact(c->getPrimitive(0), c->getPrimitive(1)));

		world->destroyContact(c);
	}

	for (int i = 0; i < newContacts.size(); i++) {
		world->insertContact(newContacts[i]);
	}
}

bool ContactManager::intersectingOthers(const G3D::Array<Primitive*>& check, float overlapIgnored)
{
	std::set<Primitive*> checkSet(check.begin(), check.end());

	for (int i = 0; i < check.size(); i++) {
		if (intersectingOthers(check[i], checkSet, overlapIgnored)) {
			return true;
		}
	}

	return false;
}

bool ContactManager::intersectingOthers(Primitive* check, float overlapIgnored)
{
	std::set<Primitive*> checkSet;

	checkSet.insert(check);

	return intersectingOthers(check, checkSet, overlapIgnored);
}

} // namespace RBX
