#include "v8world/MotorJoint.h"

#include "util/Math.h"
#include "v8kernel/Body.h"
#include "v8world/Primitive.h"
#include "v8world/World.h"

#include <box3d/box3d.h>
#include <cmath>
#include <cstddef>

namespace RBX {

Joint::JointType MotorJoint::getJointType() const
{
	return MOTOR_JOINT;
}

MotorJoint::MotorJoint() : link(new RevoluteLink()), currentAngle(0.0f), maxVelocity(0.0f), desiredAngle(0.0f)
{
}

RevoluteLink* MotorJoint::resetLink()
{
	int index = getPrimitive(1)->getBody()->getParent() != getPrimitive(0)->getBody();

	link->reset(index == 0 ? jointCoord0 : jointCoord1, index == 1 ? jointCoord0 : jointCoord1);

	link->setJointAngle(currentAngle);

	return link;
}

bool MotorJoint::isAligned()
{
	CoordinateFrame baseWorld = getPrimitive(0)->getCoordinateFrame() * jointCoord0;
	CoordinateFrame rotorWorld = getPrimitive(1)->getCoordinateFrame() * jointCoord1;

	return Math::fuzzyEq(baseWorld.translation, rotorWorld.translation, 1.0e-5f) &&
		   Math::fuzzyEq(baseWorld.rotation.getColumn(2), rotorWorld.rotation.getColumn(2), 1.0e-5f);
}

float MotorJoint::getSignedBoxAngle() const
{
	// resetLink() picks the parent side from the body tree: primitive 1's
	// parent is primitive 0's body when index == 0. The Box3D revolute angle
	// (bodyB twist about bodyA) increases with currentAngle only when
	// primitive 0 is the parent; otherwise it is negated.
	float sign = 1.0f;

	Primitive* prim0 = getPrimitive(0);
	Primitive* prim1 = getPrimitive(1);

	if (prim0 != nullptr && prim1 != nullptr) {
		if (prim0->getBody()->getParent() == prim1->getBody()) {
			sign = -1.0f;
		}
	}

	float angle = sign * currentAngle;

	// b3RevoluteJoint_SetTargetAngle requires [-pi, pi]; the spring unwinds
	// the difference, so wrapping is safe. remainderf (not a subtract loop)
	// so inf/huge script values cannot hang the main thread.
	if (!std::isfinite(angle)) {
		return 0.0f;
	}
	return std::remainder(angle, 6.283185307179586f);
}

void MotorJoint::setCurrentAngle(float value)
{
	if (currentAngle != value) {
		currentAngle = value;

		World* world = getWorld();

		if (world != nullptr) {
			world->onMotorAngleChanged(this);
			link->setJointAngle(value);
		}

		// A rotating joint shifts the branch cofm, and a sleeping island
		// must wake for the new target to take effect (the old kinematic
		// link posed the limb regardless of sleep).
		for (int i = 0; i < 2; ++i) {
			if (Primitive* prim = getPrimitive(i)) {
				prim->getBody()->makeCofmDirty();
			}
		}

		if (world != nullptr) {
			for (int i = 0; i < 2; ++i) {
				if (Primitive* prim = getPrimitive(i)) {
					world->ticklePrimitive(prim, false);
				}
			}
		}

		// The Box3D spring target is pushed by Box3DPhysics every step
		// (signed angle minus the joint's frame shift). Setting it here
		// directly would be wrong after a kick-free recreation shifted
		// the joint's angle frame.
	}
}

MotorJoint::~MotorJoint()
{
	delete link;
}

void MotorJoint::stepUi(int uiStepId)
{
	float maxStep = fabs(maxVelocity);

	float delta = desiredAngle - currentAngle;

	if (fabs(delta) < maxStep) {
		setCurrentAngle(desiredAngle);
	}
	else if (delta > 0.0f) {
		setCurrentAngle(currentAngle + maxStep);
	}
	else {
		setCurrentAngle(currentAngle - maxStep);
	}
}

} // namespace RBX
