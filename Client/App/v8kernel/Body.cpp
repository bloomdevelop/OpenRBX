#include "v8kernel/Body.h"

#include "util/Math.h"
#include "util/Units.h"
#include "v8kernel/Constants.h"
#include "v8kernel/Link.h"
#include "v8kernel/SimBody.h"

#include <cmath>
#include <cstddef>

namespace RBX {

void Body::updatePV() const
{
	// Box3D owns the transform of every body. Child bodies are no longer
	// derived from a parent's PV, so there is nothing to recompute here.
}

int Body::getNextStateIndex()
{
	static int p = 1;

	p = p + 1;

	if (p == 0x7fffffff) {
		p = 1;
	}

	return p;
}

void Body::advanceStateIndex()
{
	stateIndex = getNextStateIndex();
}

void Body::makeStateDirty()
{
	advanceStateIndex();
}

void Body::makeCofmDirty()
{
	// Stop at the first already-dirty ancestor: rigid assemblies can be
	// thousands of links deep, and walking the full parent chain once per
	// member update made compound sync O(parts^2).
	if (cofm == nullptr || !cofm->getIsDirty()) {
		if (parent != nullptr) {
			parent->makeCofmDirty();
		}
		else if (simBody != nullptr) {
			simBody->makeDirty();
		}

		if (cofm != nullptr) {
			cofm->makeDirty();
		}
	}
}

void Body::step(float dt, bool throttling)
{
	// The simulation runs in Box3DPhysics::step. Keep the force accumulators
	// consistent for code that reads them, but never integrate here.
	(void) dt;
	(void) throttling;
}

void Body::setPhysicsState(const CoordinateFrame& worldCoord, const Velocity& worldVelocity)
{
	// World motion does not change a body's mass distribution: cofm/moment
	// depend on relative member offsets, which are rigid in a Box3D compound.
	// Dirtying them here re-walked the assembly tree on every physics sync.
	pv.position = worldCoord;
	pv.velocity = worldVelocity;
	advanceStateIndex();

	if (simBody != nullptr) {
		simBody->makeDirty();
	}
}

void Body::setPv(const PV& _pv)
{
	// setCoordinateFrame early-outs when the position is unchanged, so it must
	// run before pv is overwritten or the Box3D transform is never applied.
	setCoordinateFrame(_pv.position);
	setVelocity(_pv.velocity);
}

void Body::setVelocity(const Velocity& worldVelocity)
{
	// Box3D velocity is pushed by Primitive::setVelocity (compound-aware);
	// this only records the part's own PV.
	pv.velocity = worldVelocity;
	advanceStateIndex();

	if (simBody != nullptr) {
		simBody->makeDirty();
	}
}

void Body::setMass(float _mass)
{
	if (mass != _mass) {
		makeCofmDirty();
		mass = _mass;

		if (root->simBody != nullptr) {
			root->simBody->makeDirty();
		}
	}
}

void Body::setMoment(const Matrix3& _momentInBody)
{
	if (moment != _momentInBody) {
		makeCofmDirty();
		moment = _momentInBody;

		if (root->simBody != nullptr) {
			root->simBody->makeDirty();
		}
	}
}

// Force accumulation targets the branch root, as in the original kernel:
// callers on any descendant (and the Humanoid/BodyMover PD loops reading
// getBranchForce/Torque) must see one accumulator per branch. Box3DPhysics
// distributes the accumulated branch force/torque over the branch bodies
// before each fixed substep and clears the accumulators afterwards; pushing
// forces straight into Box3D here applied them once (first substep only) and
// never reset the accumulator the PD loops read.

void Body::accumulateForceAtBranchCofm(const Vector3& force)
{
	if (SimBody* rootSimBody = getRootSimBody()) {
		rootSimBody->accumulateForceCofm(force);
	}
}

void Body::accumulateForce(const Vector3& force, const Vector3& worldPos)
{
	if (SimBody* rootSimBody = getRootSimBody()) {
		rootSimBody->accumulateForce(force, worldPos);
	}
}

void Body::accumulateTorque(const Vector3& torque)
{
	if (SimBody* rootSimBody = getRootSimBody()) {
		rootSimBody->accumulateTorque(torque);
	}
}

void Body::resetAccumulators()
{
	if (simBody != nullptr) {
		simBody->resetAccumulators();
	}
}

void Body::setMeInParent(const CoordinateFrame& _meInParent)
{
	if (link != nullptr) {
		link->setBody(nullptr);
		link = nullptr;
	}

	if (parent != nullptr) {
		meInParent = _meInParent;
		makeCofmDirty();
		root->advanceStateIndex();
	}
}

void Body::setMeInParent(Link* _link)
{
	if (link != nullptr && link != _link) {
		link->setBody(nullptr);
	}

	if (parent != nullptr) {
		link = _link;
		_link->setBody(this);
		makeCofmDirty();
		root->advanceStateIndex();
	}
}

void Body::setCoordinateFrame(const CoordinateFrame& worldCoord)
{
	if (worldCoord == pv.position) {
		return;
	}
	pv.position = worldCoord;
	advanceStateIndex();

	if (simBody != nullptr) {
		simBody->makeDirty();
	}

	// Box3D transform is pushed by Primitive::setCoordinateFrame
	// (compound-aware); this only records the part's own PV.
}

Vector3 Body::getBranchCofmPos() const
{
	return cofm != nullptr ? getPV().position.pointToWorldSpace(cofm->getCofmInBody()) : getPV().position.translation;
}

CoordinateFrame Body::getBranchCofmCoordinateFrame() const
{
	return CoordinateFrame(getCoordinateFrame().rotation, getBranchCofmPos());
}

void Body::resetRoot(Body* newRoot)
{
	root = newRoot;

	for (int i = 0; i < numChildren(); ++i) {
		getChild(i)->resetRoot(newRoot);
	}
}

Matrix3 Body::getIWorldAtPoint(const Vector3& point) const
{
	return Math::getIWorldAtPoint(getPV().position.translation, point, getIWorld(), getMass());
}

Matrix3 Body::getBranchIWorldAtPoint(const Vector3& point) const
{
	return Math::getIWorldAtPoint(getBranchCofmPos(), point, getBranchIWorld(), getBranchMass());
}

float Body::kineticEnergy() const
{
	return ((getIWorld() * pv.velocity.rotational).dot(pv.velocity.rotational) +
			pv.velocity.linear.dot(pv.velocity.linear) * mass) *
		   0.5f;
}

float Body::potentialEnergy() const
{
	return mass * Units::kmsAccelerationToRbx(Constants::getKmsGravity()).y * pv.position.translation.y;
}

void Body::onChildRemoved(Body* child)
{
	children.fastRemove(child);

	if (numChildren() == 0) {
		delete cofm;
		cofm = nullptr;
	}

	makeCofmDirty();
}

void Body::onChildAdded(Body* child)
{
	makeCofmDirty();

	children.fastAppend(child);

	if (cofm == nullptr) {
		cofm = new Cofm(this);
	}
}

void Body::setParent(Body* newParent)
{
	if (parent != newParent) {
		if (link != nullptr) {
			link->setBody(nullptr);
			link = nullptr;
		}

		if (parent != nullptr) {
			parent->onChildRemoved(this);
		}
		else {
			delete simBody;
			simBody = nullptr;
		}

		parent = newParent;

		if (newParent != nullptr) {
			newParent->onChildAdded(this);
		}
		else {
			simBody = new SimBody(this);
		}

		Body* newRoot = calcRoot();

		newRoot->advanceStateIndex();

		resetRoot(newRoot);
	}
}

Body::Body()
	: root(nullptr), parent(nullptr), index(-1), cofm(nullptr), simBody(nullptr), canThrottle(true), link(nullptr),
	  moment(Matrix3::identity()), mass(0.0f), stateIndex(getNextStateIndex())
{
	root = this;
	simBody = new SimBody(this);
}

Body::~Body()
{
	if (parent != nullptr) {
		setParent(nullptr);
	}

	delete simBody;
	simBody = nullptr;
}

Body* Body::getWorldBody()
{
	static Body b;

	return &b;
}

} // namespace RBX
