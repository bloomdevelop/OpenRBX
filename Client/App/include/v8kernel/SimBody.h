#ifndef V8KERNEL_SIMBODY_H
#define V8KERNEL_SIMBODY_H

#include "util/PV.h"
#include "util/Quaternion.h"

#include <G3D/Vector3.h>
#include <set>

namespace RBX {

class Body;

using G3D::Vector3;

class SimBody
{
public:
	SimBody(Body* body);
	~SimBody();

	/// Registers this SimBody with the thread-local accumulation registry so
	/// Box3DPhysics only visits roots that actually accumulated this substep.
	void markAccumulated();
	static std::set<SimBody*> snapshotAccumulated();
	static void eraseAccumulated(const std::set<SimBody*>& simBodies);

	void accumulateForceCofm(const Vector3& value)
	{
		updateIfDirty();
		markAccumulated();

		force += value;
	}

	void accumulateForce(const Vector3& _force, const Vector3& worldPos);

	void accumulateTorque(const Vector3& value)
	{
		updateIfDirty();
		markAccumulated();

		torque += value;
	}

	void step(float dt);

	PV getOwnerPV();

	const PV& getPV() const { return pv; }
	Body* getBody() const { return body; }

	const Vector3& getForce() const { return force; }
	const Vector3& getTorque() const { return torque; }

	void makeDirty() { dirty = true; }

	bool getDirty() const { return dirty; }

	void resetAccumulators();

private:
	void update();

	void clearAccumulators()
	{
		// As in the original kernel, the branch force seen by controllers
		// includes gravity (constantForceY, refreshed in update()).
		// Box3DPhysics subtracts that term when distributing the accumulator
		// to Box3D bodies, which apply gravity themselves.
		force = Vector3(0.0f, constantForceY, 0.0f);
		torque = Vector3::zero();
	}

	void updateIfDirty()
	{
		if (dirty) {
			update();
		}
	}

	Body* body;
	bool dirty;
	PV pv;
	Quaternion qOrientation;
	Vector3 angMomentum;
	Vector3 momentRecip;
	float massRecip;
	float constantForceY;
	Vector3 force;
	Vector3 torque;
};

inline void SimBody::resetAccumulators()
{
	updateIfDirty();
	clearAccumulators();
}

inline void SimBody::accumulateForce(const Vector3& _force, const Vector3& worldPos)
{
	updateIfDirty();
	markAccumulated();

	force += _force;
	torque += (worldPos - pv.position.translation).cross(_force);
}

} // namespace RBX

#endif // V8KERNEL_SIMBODY_H
