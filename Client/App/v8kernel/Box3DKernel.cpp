// Compatibility layer for the v8kernel API used by data-model and network
// glue. Box3D performs all simulation; nothing here integrates motion.

#include "util/Math.h"
#include "util/Profiling.h"
#include "util/Units.h"
#include "v8kernel/Body.h"
#include "v8kernel/Cofm.h"
#include "v8kernel/Connector.h"
#include "v8kernel/Constants.h"
#include "v8kernel/Kernel.h"
#include "v8kernel/Link.h"
#include "v8kernel/Point.h"
#include "v8kernel/SimBody.h"

#include <G3D/Matrix3.h>

namespace RBX {

// Kernel --------------------------------------------------------------------

Kernel::Kernel(IStage* upstream)
	: IStage(upstream, nullptr), inStepCode(false), kernelData(nullptr), maxBodies(0), maxPoints(0), maxConnectors(0),
	  profilingKernel(new Profiling::CodeProfiler("Kernel"))
{
}

Kernel::~Kernel() = default;

void Kernel::stepWorld(int worldStepId, int uiStepId, bool throttling)
{
	(void) worldStepId;
	(void) uiStepId;

	// Called once per fixed world substep by World::step with worldDt, so
	// Humanoid/BodyMover PD loops re-evaluate at 240 Hz with fresh
	// velocities (the old kernel evaluated at kernelDt; gains are clamped
	// in the controllers to stay stable at this rate).
	const float dt = Constants::worldDt();

	for (int i = 0; i < realTimeConnectors.size(); ++i) {
		Connector* connector = realTimeConnectors[i];
		if (!connector->getBroken()) {
			connector->computeForce(dt, throttling && connector->canThrottle());
		}
	}

	for (int i = 0; i < connectors2ndPass.size(); ++i) {
		Connector* connector = connectors2ndPass[i];
		if (!connector->getBroken()) {
			connector->computeForce(dt, throttling);
		}
	}
}

Kernel* Kernel::getKernel()
{
	return this;
}

void Kernel::insertBody(Body*)
{
}

void Kernel::insertPoint(Point*)
{
}

void Kernel::insertConnector(Connector* connector)
{
	if (realTimeConnectors.findIndex(connector) < 0) {
		realTimeConnectors.append(connector);
	}
}

void Kernel::insertConnector2ndPass(Connector* connector)
{
	if (connectors2ndPass.findIndex(connector) < 0) {
		connectors2ndPass.append(connector);
	}
}

void Kernel::removeBody(Body*)
{
}

void Kernel::removePoint(Point* point)
{
	delete point;
}

void Kernel::deletePoint(Point* point)
{
	delete point;
}

void Kernel::removeConnector(Connector* connector)
{
	const int index = realTimeConnectors.findIndex(connector);
	if (index >= 0) {
		realTimeConnectors.fastRemove(index);
	}
}

void Kernel::removeConnector2ndPass(Connector* connector)
{
	const int index = connectors2ndPass.findIndex(connector);
	if (index >= 0) {
		connectors2ndPass.fastRemove(index);
	}
}

GeoPair::GeoPair()
	: body0(nullptr), body1(nullptr), offset0(nullptr), offset1(nullptr), geoPairType(POINT_PLANE_PAIR),
	  edgeLength0(0.0f)
{
}

Point* Kernel::newPoint(Body* body, const Vector3& worldPos)
{
	Point* point = new Point(body);
	point->setWorldPos(worldPos);
	return point;
}

void Kernel::report()
{
}

void Kernel::reportMemorySizes()
{
}

float Kernel::connectorSpringEnergy() const
{
	return 0.0f;
}

float Kernel::bodyPotentialEnergy() const
{
	return 0.0f;
}

float Kernel::bodyKineticEnergy() const
{
	return 0.0f;
}

float Kernel::totalEnergy() const
{
	return 0.0f;
}

int Kernel::numBodies() const
{
	return 0;
}

int Kernel::numPoints() const
{
	return 0;
}

int Kernel::numConnectors() const
{
	return realTimeConnectors.size();
}

// Cofm ----------------------------------------------------------------------

Cofm::Cofm(Body* body) : body(body), dirty(true), cofmInBody(Vector3::zero()), mass(0.0f), moment(Matrix3::identity())
{
}

void Cofm::updateIfDirty() const
{
	if (!dirty) {
		return;
	}

	mass = body->getMass();

	Vector3 cofmWorld = body->getPos() * body->getMass();

	for (int i = 0; i < body->numChildren(); ++i) {
		Body* child = body->getChild(i);

		mass += child->getBranchMass();

		cofmWorld += child->getBranchCofmPos() * child->getBranchMass();
	}

	cofmWorld = cofmWorld / mass;

	cofmInBody = body->getCoordinateFrame().pointToObjectSpace(cofmWorld);

	Matrix3 iWorldSum = body->getIWorldAtPoint(cofmWorld);

	for (int i = 0; i < body->numChildren(); ++i) {
		iWorldSum = iWorldSum + body->getChild(i)->getBranchIWorldAtPoint(cofmWorld);
	}

	moment = Math::momentToObjectSpace(iWorldSum, body->getCoordinateFrame().rotation);

	dirty = false;
}

const Vector3& Cofm::getCofmInBody() const
{
	updateIfDirty();
	return cofmInBody;
}

const float Cofm::getMass() const
{
	updateIfDirty();
	return mass;
}

const Matrix3& Cofm::getMoment() const
{
	updateIfDirty();
	return moment;
}

// SimBody -------------------------------------------------------------------

SimBody::SimBody(Body* body)
	: body(body), dirty(true), pv(body->getPV()), qOrientation(pv.position.rotation), angMomentum(Vector3::zero()),
	  momentRecip(Vector3::zero()), massRecip(0.0f), constantForceY(0.0f), force(Vector3::zero()),
	  torque(Vector3::zero())
{
}

namespace {

// One world steps on one thread at a time, so the registry is per-thread:
// this removes a global mutex from every force accumulation (controllers run
// at 240 Hz) and prevents one world's step from ever observing another
// world's bodies, which server jobs run concurrently.
std::set<SimBody*>& accumulatedRegistry()
{
	static thread_local std::set<SimBody*> registry;
	return registry;
}

} // namespace

void SimBody::markAccumulated()
{
	accumulatedRegistry().insert(this);
}

std::set<SimBody*> SimBody::snapshotAccumulated()
{
	return accumulatedRegistry();
}

void SimBody::eraseAccumulated(const std::set<SimBody*>& simBodies)
{
	for (SimBody* simBody : simBodies) {
		accumulatedRegistry().erase(simBody);
	}
}

SimBody::~SimBody()
{
	accumulatedRegistry().erase(this);
}

void SimBody::update()
{
	// Branch PV is the root body's PV shifted to the branch center of mass,
	// matching the original kernel: getBranchVelocity() and the torque arm
	// in accumulateForce() are both defined about the cofm.
	pv = body->getPV().pvAtLocalOffset(body->getCofmOffset());
	qOrientation = Quaternion(pv.position.rotation);
	constantForceY = body->getBranchMass() * Units::kmsAccelerationToRbx(Constants::getKmsGravity()).y;
	dirty = false;
}

void SimBody::step(float dt)
{
	(void) dt;
	update();
}

PV SimBody::getOwnerPV()
{
	update();
	return pv;
}

// Point ---------------------------------------------------------------------

Point::Point(Body* body)
	: numOwners(0), body(body), localPos(Vector3::zero()), worldPos(Vector3::zero()), force(Vector3::zero())
{
}

void Point::step()
{
}

void Point::forceToBody()
{
	if (body != nullptr) {
		body->accumulateForce(force, worldPos);
	}
	force = Vector3::zero();
}

void Point::setLocalPos(const Vector3& value)
{
	localPos = value;
	if (body != nullptr) {
		worldPos = body->getCoordinateFrame().pointToWorldSpace(localPos);
	}
}

void Point::setWorldPos(const Vector3& value)
{
	worldPos = value;
	if (body != nullptr) {
		localPos = body->getCoordinateFrame().pointToObjectSpace(worldPos);
	}
}

void Point::setBody(Body* value)
{
	body = value;
}

// Link ----------------------------------------------------------------------

Link::Link() : body(nullptr), stateIndex(Body::getNextStateIndex())
{
}

Link::~Link() = default;

void Link::reset(const CoordinateFrame& parentC, const CoordinateFrame& childC)
{
	parentCoord = parentC;
	childCoord = childC;
	childCoordInverse = childC.inverse();
	dirty();
}

const CoordinateFrame& Link::getChildInParent() const
{
	int index = body->getParent()->getStateIndex();

	if (stateIndex != index) {
		computeChildInParent(childInParent);

		stateIndex = index;
	}

	return childInParent;
}

void Link::dirty()
{
	if (body != nullptr) {
		body->getRoot()->advanceStateIndex();
	}
}

void RevoluteLink::computeChildInParent(CoordinateFrame& answer) const
{
	CoordinateFrame rotatedParentCoord(Math::rotateAboutZ(parentCoord.rotation, jointAngle), parentCoord.translation);

	answer = rotatedParentCoord * childCoordInverse;
}

// Connector -----------------------------------------------------------------

bool Connector::canThrottle() const
{
	return false;
}

bool Connector::getBroken()
{
	return false;
}

float Connector::potentialEnergy()
{
	return 0.0f;
}

RotateConnector::RotateConnector(Point* base0, Point* ray0, Point* ref0, Point* ref1, float kValue, float armLength)
	: k(kValue), base0(base0), ray0(ray0), ref0(ref0), ref1(ref1), lastRotation(0.0f), windings(0)
{
	(void) armLength;
}

void RotateConnector::computeParams(Vector3& normal, float& rotation, float& rotVel)
{
	(void) normal;
	(void) rotation;
	(void) rotVel;
}

void RotateConnector::computeForce(float dt, bool throttling)
{
	(void) dt;
	(void) throttling;
}

void PointToPointBreakConnector::computeForce(float dt, bool throttling)
{
	(void) dt;
	(void) throttling;
}

bool PointToPointBreakConnector::getBroken()
{
	return broken;
}

float PointToPointBreakConnector::potentialEnergy()
{
	return 0.0f;
}

void PointToPointBreakConnector::setBroken()
{
	broken = true;
}

void NormalBreakConnector::computeForce(float dt, bool throttling)
{
	(void) dt;
	(void) throttling;
}

void ContactConnector::computeForce(float dt, bool throttling)
{
	(void) dt;
	(void) throttling;
}

bool ContactConnector::canThrottle() const
{
	return true;
}

} // namespace RBX
