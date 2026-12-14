#ifndef V8WORLD_ROTATEJOINT_H
#define V8WORLD_ROTATEJOINT_H

#include "util/NormalId.h"
#include "v8world/MultiJoint.h"
#include "v8world/SurfaceData.h"

namespace RBX {

class RotateConnector;

class RotateJoint : public MultiJoint
{
public:
	RotateJoint();
	RotateJoint(Primitive* prim0, Primitive* prim1, const CoordinateFrame& coord0, const CoordinateFrame& coord1);

	~RotateJoint() override;

private:
	void removeFromKernel() override;

public:
	Primitive* getAxlePrim() { return getPrimitive(0); }
	Primitive* getHolePrim() { return getPrimitive(1); }

	NormalId getAxleId() { return Matrix3ToNormalId(jointCoord0.rotation); }
	NormalId getHoleId() { return normalIdOpposite(Matrix3ToNormalId(jointCoord1.rotation)); }

	static RotateJoint* canBuildJoint(Primitive* p0, Primitive* p1, NormalId nId0, NormalId nId1);

	/// Box3D twist angle captured when the revolute joint was created.
	/// RotateP channel values are relative to the creation pose (old
	/// RotateConnector measured rotation from coincident markers), while
	/// Box3D's angle includes any roll offset between the joint frames.
	void setBoxInitialAngle(float value) { boxInitialAngle = value; }
	float getBoxInitialAngle() const { return boxInitialAngle; }
	void setBoxFrameShift(float value) { boxFrameShift = value; }
	float getBoxFrameShift() const { return boxFrameShift; }

protected:
	float getTorqueArmLength();
	float getChannelValue(int frameCount);

	RotateConnector* rotateConnector;
	float boxInitialAngle;
	float boxFrameShift;

private:
	static RotateJoint* surfaceTypeToJoint(
		SurfaceType surfaceType,
		Primitive* prim0,
		Primitive* prim1,
		const CoordinateFrame& coord0,
		const CoordinateFrame& coord1
	);

	void putInKernel(Kernel* _kernel) override;

	JointType getJointType() const override { return ROTATE_JOINT; }
};

class RotatePJoint : public RotateJoint
{
public:
	RotatePJoint() {}
	RotatePJoint(Primitive* prim0, Primitive* prim1, const CoordinateFrame& coord0, const CoordinateFrame& coord1);

private:
	JointType getJointType() const override { return ROTATE_P_JOINT; }

	bool canStepUi() const override { return true; }

	void stepUi(int uiStepId) override;
};

class RotateVJoint : public RotateJoint
{
public:
	RotateVJoint() {}
	RotateVJoint(Primitive* prim0, Primitive* prim1, const CoordinateFrame& coord0, const CoordinateFrame& coord1);

private:
	JointType getJointType() const override { return ROTATE_V_JOINT; }

	bool canStepUi() const override { return true; }

	void stepUi(int frameCount) override;
};

} // namespace RBX

#endif // V8WORLD_ROTATEJOINT_H
