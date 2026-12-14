#ifndef V8WORLD_MOTORJOINT_H
#define V8WORLD_MOTORJOINT_H

#include "v8kernel/Link.h"
#include "v8world/Joint.h"

namespace RBX {

class MotorJoint : public Joint
{
public:
	MotorJoint();

	~MotorJoint() override;

	static bool isMotorJoint(Edge* e) { return isJoint(e) && static_cast<Joint*>(e)->getJointType() == MOTOR_JOINT; }
	unsigned int hashCode() const;

private:
	JointType getJointType() const override;

	bool isAligned() override;

	int getParentId() const;
	void setJointAngle(float);

public:
	void stepUi(int frameCount) override;

	RevoluteLink* resetLink();

	float getCurrentAngle() const { return currentAngle; }

	void setCurrentAngle(float value);
	/// currentAngle expressed in Box3D revolute terms (bodyB about bodyA):
	/// negated when primitive 0 is the assembly child rather than the parent.
	float getSignedBoxAngle() const;
	G3D::CoordinateFrame getMeInOther(Primitive*);

private:
	RevoluteLink* link;
	float currentAngle;

public:
	float maxVelocity;
	float desiredAngle;
};

} // namespace RBX

#endif // V8WORLD_MOTORJOINT_H
