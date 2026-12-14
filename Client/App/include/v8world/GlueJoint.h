#ifndef V8WORLD_GLUEJOINT_H
#define V8WORLD_GLUEJOINT_H

#include "util/Face.h"
#include "util/NormalId.h"
#include "v8world/MultiJoint.h"

namespace RBX {

class GlueJoint : public MultiJoint
{
public:
	GlueJoint();
	GlueJoint(Primitive* p0, Primitive* p1, const CoordinateFrame& jointCoord0, const CoordinateFrame& jointCoord1);

	static GlueJoint* canBuildJoint(Primitive* prim0, Primitive* prim1, NormalId normalId0, NormalId normalId1);

	/// Break force from the glued overlap area (RBX units).
	float getMaxForce();

private:
	static bool compatibleSurfaces(Primitive* prim0, Primitive* prim1, NormalId normalId0, NormalId normalId1);

	void putInKernel(Kernel* _kernel) override;

	JointType getJointType() const override { return GLUE_JOINT; }

	bool isBreakable() const override { return true; }

	Face overlapInP0;
	Face overlapInP1;
};

} // namespace RBX

#endif // V8WORLD_GLUEJOINT_H
