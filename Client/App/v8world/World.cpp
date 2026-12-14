#include "v8world/World.h"

#include "util/standardout.h"
#include "v8kernel/Body.h"
#include "v8kernel/Constants.h"
#include "v8kernel/Kernel.h"
#include "v8world/Assembly2.h"
#include "v8world/Box3DPhysics.h"
#include "v8world/Clump2.h"
#include "v8world/ClumpStage2.h"
#include "v8world/Contact.h"
#include "v8world/Joint.h"
#include "v8world/JointBuilder.h"
#include "v8world/JointStage.h"
#include "v8world/SimJobStage.h"
#include "v8world/SleepStage2.h"
#include "v8world/SpatialHash.h"

#include <G3D/System.h>
#include <G3D/g3dmath.h>
#include <algorithm>
#include <cmath>

namespace RBX {

bool World::disableEnvironmentalThrottle;

Kernel& World::getKernel()
{
	return *jointStage->getKernel();
}

const Kernel& World::getKernel() const
{
	return *jointStage->getKernel();
}

int World::getNumBodies() const
{
	return getKernel().numBodies();
}

int World::getNumPoints() const
{
	return getKernel().numPoints();
}

int World::getNumConstraints() const
{
	return getKernel().numConnectors();
}

int World::getMetric(IWorldStage::MetricType metricType) const
{
	return jointStage->getMetric(metricType);
}

int World::getNumHashNodes() const
{
	return contactManager->getSpatialHash().getNodesOut();
}

int World::getMaxBucketSize() const
{
	return contactManager->getSpatialHash().getMaxBucket();
}

void World::onPrimitiveContactParametersChanged(Primitive* p)
{
	box3d->updatePrimitive(p);
}

void World::onPrimitiveExtentsChanged(Primitive* p)
{
	// A move does not change geometry: Box3D shapes follow their bodies, so
	// rebuilding here (as Primitive::setCoordinateFrame reaches this on every
	// teleport, including per-frame replication) destroyed and recreated the
	// shape every time. Size/type changes rebuild explicitly in
	// Primitive::setGridSize / setPrimitiveType.
	contactManager->onPrimitiveExtentsChanged(p);
}

void World::onAssemblyExtentsChanged(Assembly* a)
{
	PrimIterator pEnd = a->assemblyPrimEnd();

	for (PrimIterator it = a->assemblyPrimBegin(); it != pEnd; ++it) {
		contactManager->onPrimitiveExtentsChanged(*it);
	}
}

void World::onPrimitiveGeometryTypeChanged(Primitive* p)
{
	contactManager->onPrimitiveGeometryTypeChanged(p);
	box3d->rebuildShape(p);
}

void World::onJointPrimitiveNulling(Joint* j, Primitive* p)
{
	jointStage->onJointPrimitiveNulling(j, p);
}

void World::onJointPrimitiveSet(Joint* j, Primitive* p)
{
	jointStage->onJointPrimitiveSet(j, p);
}

void World::insertContact(Contact* c)
{
	jointStage->onEdgeAdded(c);
	numContacts++;
}

void World::destroyContact(Contact* c)
{
	jointStage->onEdgeRemoving(c);
	delete c;
	numContacts--;
}

ClumpStage* World::getClumpStage()
{
	return static_cast<ClumpStage*>(jointStage->findStage(IStage::CLUMP_STAGE));
}

SleepStage* World::getSleepStage()
{
	return static_cast<SleepStage*>(jointStage->findStage(IStage::SLEEP_STAGE));
}

SimJobStage& World::getSimJobStage()
{
	return *static_cast<SimJobStage*>(jointStage->findStage(IStage::SIMJOB_STAGE));
}

const SleepStage* World::getSleepStage() const
{
	return static_cast<const SleepStage*>(jointStage->findStage(IStage::SLEEP_STAGE));
}

void World::ticklePrimitive(Primitive* p, bool recursive)
{
	(void) recursive;
	if (p != nullptr) {
		box3d->setAwake(p, true);
	}
}

void World::onPrimitiveCanSleepChanged(Primitive* p)
{
	box3d->updatePrimitive(p);
}

void World::onPrimitiveAddedAnchor(Primitive* p)
{
	box3d->updatePrimitive(p);
}

void World::onPrimitiveRemovedAnchor(Primitive* p)
{
	box3d->updatePrimitive(p);
}

void World::onPrimitiveCanCollideChanged(Primitive* p)
{
	box3d->updatePrimitive(p);
}

void World::onMotorAngleChanged(MotorJoint* m)
{
	(void) m;
}

void World::update()
{
	// Still pump the clump tree so assemblies reach the Assembly/SimJob
	// stages: Mechanism::notifyMovingPrimitives (renderer/network moving
	// tracking) and joint active-tree bookkeeping depend on it. Box3D owns
	// integration, SleepStage stepping stays unused.
	getClumpStage()->process();
}

void World::addedBodyForce()
{
}

void World::onPrimitiveTouched(Primitive* touchP, Primitive* touchOtherP)
{
	touch.append(touchP);
	touchOther.append(touchOtherP);
}

void World::computeFallen(G3D::Array<Primitive*>& fallen) const
{
	for (int i = 0; i < primitives.size(); ++i) {
		Primitive* p = primitives[i];
		if (!p->getAnchor() && p->getCoordinateFrame().translation.y < -500.0f) {
			fallen.append(p);
		}
	}
}

void World::insertPrimitive(Primitive* p)
{
	primitives.fastAppend(p);
	p->world = this;

	jointStage->onPrimitiveAdded(p);
	contactManager->onPrimitiveAdded(p);
	box3d->addPrimitive(p);

	// A joint may have been created before its parts entered the workspace.
	for (Joint* joint = p->getFirstJoint(); joint != nullptr; joint = p->getNextJoint(joint)) {
		box3d->insertJoint(joint);
	}
}

static bool inIgnoreGroup(std::set<Primitive*>* ignoreGroup, Primitive* p)
{
	return ignoreGroup != nullptr && ignoreGroup->contains(p);
}

inline void World::destroyJoint(Joint* joint)
{
	inJointNotification = true;
	Notifier<World, AutoDestroy>::raise(AutoDestroy(joint));
	inJointNotification = false;
}

inline void World::removeFromBreakable(Joint* j)
{
	if (j->isBreakable()) {
		breakableJoints.erase(j);
	}
}

void World::doBreakJoints()
{
	std::set<Joint*>::iterator it = breakableJoints.begin();

	while (it != breakableJoints.end()) {

		Joint* joint = *it;
		++it;

		if (joint->inKernel() && joint->isBroken()) {
			destroyJoint(joint);
		}
	}
}

float World::step(float desiredInterval)
{
	Profiling::Mark mark(*profilingWorldStep, true);

	update();

	const int steps = std::max(1, G3D::iRound((float) floor(Constants::worldStepsPerSec() * desiredInterval)));

	box3d->syncPrimitiveStates();

	for (int stepIndex = 0; stepIndex < steps; ++stepIndex) {
		const int uiStepId = worldStepId / Constants::worldStepsPerUiStep();

		if (worldStepId % Constants::worldStepsPerUiStep() == 0) {
			Profiling::Mark mark(*profilingUiStep, false);

			doBreakJoints();

			touch.resize(0, false);
			touchOther.resize(0, false);

			inStepCode = true;

			// Motor joints used to be advanced by the clump stage. Box3D only
			// solves constraints, so drive their scripted angles here.
			// The joint list is cached (rebuilt only on insert/remove)
			// instead of re-collecting a std::set every UI step.
			if (jointsCacheDirty) {
				std::set<Joint*> joints;
				for (int i = 0; i < getNumPrimitives(); ++i) {
					for (Joint* joint = primitives[i]->getFirstJoint(); joint != nullptr;
						 joint = primitives[i]->getNextJoint(joint)) {
						joints.insert(joint);
					}
				}
				allJointsCache.assign(joints.begin(), joints.end());
				jointsCacheDirty = false;
			}
			for (Joint* joint : allJointsCache) {
				joint->stepUi(uiStepId);
			}

			getSimJobStage().notifyMovingPrimitives();
			inStepCode = false;
		}

		{
			inStepCode = true;
			Profiling::Mark mark(*profilingBroadphase, false);
			contactManager->stepWorld();
			inStepCode = false;
		}

		// Evaluate Humanoid/BodyMover PD loops once per fixed substep with
		// fresh velocities, as the old kernel did per kernel step. Holding
		// one evaluation across a whole UI frame made the tuned gains
		// unstable (jump/altitude/turn loops overshot by the substep count).
		inStepCode = true;
		getKernel().stepWorld(worldStepId, uiStepId, canThrottle && !disableEnvironmentalThrottle);
		box3d->stepSubstep();
		inStepCode = false;

		worldStepId++;
	}

	box3d->syncTransforms();

	return Constants::worldDt() * steps;
}

void World::onBox3DJointBroken(Joint* joint)
{
	if (joint != nullptr && breakableJoints.contains(joint)) {
		destroyJoint(joint);
	}
}

void World::insertJoint(Joint* j)
{
	Primitive* p0 = j->getPrimitive(0);
	Primitive* p1 = j->getPrimitive(1);

	if (p0 != nullptr && p1 != nullptr) {
		Joint* existing = Primitive::getJoint(p0, p1);

		if (existing != nullptr) {
			destroyJoint(existing);
		}
	}

	jointsCacheDirty = true;
	jointStage->onEdgeAdded(j);

	box3d->insertJoint(j);

	numJoints++;

	if (j->isBreakable()) {
		breakableJoints.insert(j);
	}
}

void World::destroyJoints(Primitive* p, std::set<Primitive*>* ignoreGroup)
{
	Joint* j = p->getFirstJoint();

	while (j != nullptr) {
		Joint* joint = j;
		j = p->getNextJoint(j);

		if (Joint::isAutoJoinJoint(joint)) {
			Primitive* other = joint->otherPrimitive(p);

			if (!inIgnoreGroup(ignoreGroup, other)) {
				destroyJoint(joint);
			}
		}
	}
}

void World::destroyJoints(Primitive* p)
{
	destroyJoints(p, nullptr);
}

void World::createJoints(Primitive* p, std::set<Primitive*>* ignoreGroup)
{
	numLinkCalls++;

	tempPrimitives.resize(0, false);

	contactManager->getPrimitivesTouchingExtents(p->getFastFuzzyExtents(), p, tempPrimitives);

	for (int i = 0; i < tempPrimitives.size(); i++) {

		Primitive* other = tempPrimitives[i];

		if (!inIgnoreGroup(ignoreGroup, other) && Primitive::getJoint(p, other) == nullptr) {

			Joint* joint = JointBuilder::canJoin(p, other);

			if (joint != nullptr) {

				insertJoint(joint);

				inJointNotification = true;
				Notifier<World, AutoJoin>::raise(AutoJoin(joint));
				inJointNotification = false;
			}
		}
	}
}

void World::createJoints(Primitive* p)
{
	createJoints(p, nullptr);
}

World::~World()
{
	// Box3D joint/body ids live on Joint/Body objects that outlive the World
	// (owned by Parts). Clear them before destroying the Box3D world so later
	// destructors cannot dereference ids belonging to a dead world.
	for (int i = 0; i < primitives.size(); ++i) {
		Primitive* primitive = primitives[i];

		for (Joint* joint = primitive->getFirstJoint(); joint != nullptr; joint = primitive->getNextJoint(joint)) {
			joint->setBoxJoint(b3_nullJointId);
			joint->removeFromPipeline(nullptr);
		}

		primitive->getBody()->setBoxBody(b3_nullBodyId);
		primitive->setBoxShape(b3_nullShapeId);
	}

	box3d.reset();
	delete jointStage;

	delete contactManager;
}

void World::removeJoint(Joint* j)
{
	jointsCacheDirty = true;
	removeFromBreakable(j);

	box3d->removeJoint(j);

	jointStage->onEdgeRemoving(j);

	numJoints--;
}

void World::joinAll()
{
	for (int i = 0; i < getNumPrimitives(); i++) {
		createJoints(primitives[i]);
	}

	// Bulk surface-joint creation during place load. Build the resulting
	// compounds now instead of on the first simulated frame (RobloxHQ:
	// 11254 joints, ~100ms of compound construction).
	box3d->flushTopology();
}

void World::removePrimitive(Primitive* p)
{
	destroyJoints(p);

	contactManager->onPrimitiveRemoved(p);

	jointStage->onPrimitiveRemoving(p);

	box3d->removePrimitive(p);

	primitives.fastRemove(p);

	p->world = nullptr;
}

World::World()
	: contactManager(new ContactManager(this)), box3d(std::make_unique<Box3DPhysics>(this)),
	  jointStage(new JointStage(nullptr, this)), canThrottle(true), inStepCode(false), inJointNotification(false),
	  worldStepId(0), numJoints(0), numContacts(0), numLinkCalls(0),
	  profilingWorldStep(new Profiling::CodeProfiler("World Step")),
	  profilingUiStep(new Profiling::CodeProfiler("UI Step")),
	  profilingBroadphase(new Profiling::CodeProfiler("Broadphase"))
{
	profilingBroadphase->parent = profilingWorldStep.get();
	profilingUiStep->parent = profilingWorldStep.get();

	getSleepStage()->profilingCollision->parent = profilingWorldStep.get();
	getSleepStage()->profilingWake->parent = profilingWorldStep.get();
	getSleepStage()->profilingSleep->parent = profilingWorldStep.get();

	getKernel().profilingKernel->parent = profilingWorldStep.get();
}

void World::destroyJointsToWorld(const G3D::Array<Primitive*>& primitives)
{
	std::set<Primitive*> ignore;

	for (int i = 0; i < primitives.size(); i++) {
		ignore.insert(primitives[i]);
	}

	for (int i = 0; i < primitives.size(); i++) {
		destroyJoints(primitives[i], &ignore);
	}
}

void World::createJointsToWorld(const G3D::Array<Primitive*>& primitives)
{
	std::set<Primitive*> ignore;

	for (int i = 0; i < primitives.size(); i++) {
		ignore.insert(primitives[i]);
	}

	for (int i = 0; i < primitives.size(); i++) {
		createJoints(primitives[i], &ignore);
	}
}

} // namespace RBX
