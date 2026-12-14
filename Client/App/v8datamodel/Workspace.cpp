#include "v8datamodel/Workspace.h"

#include "humanoid/Humanoid.h"
#include "network/Players.h"
#include "rbxgraphics/Adorn.h"
#include "reflection/reflection.h"
#include "script/ScriptContext.h"
#include "tool/NullTool.h"
#include "tool/ToolsArrow.h"
#include "util/Name.h"
#include "util/NavKeys.h"
#include "util/RunStateOwner.h"
#include "util/UserInputBase.h"
#include "util/standardout.h"
#include "v8datamodel/Camera.h"
#include "v8datamodel/DataModel.h"
#include "v8datamodel/Flag.h"
#include "v8datamodel/Hopper.h"
#include "v8datamodel/ModelInstance.h"
#include "v8datamodel/MouseCommand.h"
#include "v8datamodel/PartInstance.h"
#include "v8datamodel/Selection.h"
#include "v8datamodel/Stats.h"
#include "v8datamodel/TimeState.h"
#include "v8datamodel/Tool.h"
#include "v8datamodel/UserController.h"
#include "v8kernel/Kernel.h"
#include "v8world/Box3DPhysics.h"
#include "v8world/SleepStage2.h"
#include "v8world/World.h"
#include "v8xml/SerializerV2.h"
#include "v8xml/XmlElement.h"
#include "v8xml/XmlSerializer.h"

namespace RBX {

char sWorkspace[] = "Workspace";

bool Workspace::showWorldCoord;
bool Workspace::showHashGrid;

static Reflection::BoundFuncDesc<Workspace, std::shared_ptr<const std::vector<std::shared_ptr<Instance>>>(ContentId), 1>
	workspace_insertContent(
		&Workspace::insertContent, "InsertContent", "url", Reflection::FunctionDescriptor::NeedTrustedCaller
	);
static Reflection::BoundFuncDesc<Workspace, void(std::shared_ptr<const std::vector<std::shared_ptr<Instance>>>), 1>
	workspace_makeJoints(
		&Workspace::makeJoints, "MakeJoints", "objects", Reflection::FunctionDescriptor::NeedTrustedCaller
	);
static Reflection::BoundFuncDesc<Workspace, void(std::shared_ptr<const std::vector<std::shared_ptr<Instance>>>), 1>
	workspace_breakJoints(
		&Workspace::breakJoints, "BreakJoints", "objects", Reflection::FunctionDescriptor::NeedTrustedCaller
	);
static Reflection::BoundFuncDesc<Workspace, void(bool), 1> workspace_SetThrottleEnabled(
	&Workspace::setThrottleEnabled,
	"SetPhysicsThrottleEnabled",
	"value",
	Reflection::FunctionDescriptor::NeedTrustedCaller
);

static Reflection::BoundFuncDesc<Workspace, void(), 0> workspace_zoomToExtents(
	&Workspace::zoomToExtents, "ZoomToExtents", Reflection::FunctionDescriptor::NeedTrustedCaller
);

static Reflection::RefPropDescriptor<Workspace, Camera> currentCameraProxyProp(
	"CurrentCamera", "Data", &Workspace::getCamera, &Workspace::setCamera
);

bool Workspace::askAddChild(const Instance* instance) const
{
	return dynamic_cast<const IRenderable*>(instance) != nullptr;
}

const G3D::GCamera& Workspace::getGCamera() const
{
	return getCamera()->getGCamera();
}

void Workspace::onWrapMouse(const G3D::Vector2& wrapMouseDelta)
{
	getCamera()->onWrapMouse(wrapMouseDelta);
}

void Workspace::zoomToExtents()
{
	getCamera()->zoomExtents(viewPort);
}

void Workspace::stop()
{
	isSimulating = false;
	getCamera()->autoMode();
}

MouseCommand* newNullTool(Workspace* workspace)
{
	return new NewNullTool(workspace);
}

static double getFPS(const Workspace* workspace)
{
	const DataModel* dataModel = dynamic_cast<const DataModel*>(workspace->getParent());
	return dataModel ? dataModel->timeState->getFPS() : 0.0;
}

Workspace* Workspace::getMyWorkspaceFast(const Instance* context)
{
	const Instance* workspace = context->getParent();
	const Instance* dataModel = workspace->getParent();

	while (dataModel->getParent() != nullptr) {
		workspace = dataModel;
		dataModel = dataModel->getParent();
	}

	return (Workspace*) workspace;
}

World* Workspace::getMyWorldFast(const Instance* context)
{
	return getMyWorkspaceFast(context)->getWorld();
}

void Workspace::insertItems(
	XmlElement* root, std::vector<std::shared_ptr<Instance>>& items, InsertMode insertMode, PromptMode promptMode
)
{
	SerializerV2().loadInstances(root, items);

	if (items.size() > 0) {
		insertInstances(items, this, insertMode, promptMode);
	}
}

void Workspace::setNullMouseCommand()
{
	stickyCommand.reset();
	currentCommand.reset(newNullTool(this));
}

void Workspace::render2d(Adorn* adorn)
{
	currentCommand->render2d(adorn);
	render2dItems(adorn);
}

static void DrawAdorn(std::shared_ptr<Instance> wsi, Adorn* adorn, SelectState selectState, Workspace* workspace)
{
	if (IRenderable* renderable = dynamic_cast<IRenderable*>(wsi.get())) {
		if (workspace->contains(wsi.get())) {
			renderable->render3dSelect(adorn, selectState);
		}
	}
}

IScriptOwner* Workspace::scriptShouldRun(Script* script)
{
	bool shouldRun;
	if (!dynamic_cast<LocalScript*>(script)) {
		shouldRun = Network::Players::backendProcessing(this, true);
	}
	else {
		ModelInstance* character = Network::Players::findLocalCharacter(this);
		shouldRun = character && script->isDescendentOf(character);
	}

	return shouldRun ? this : nullptr;
}

void Workspace::setThrottleEnabled(bool value)
{
	world->setCanThrottle(value);
}

Instance* Workspace::findTopInstance(Instance* instance)
{
	Instance* service = instance->getParent();
	Instance* root = service->getParent();
	while (root->getParent()) {
		service = root;
		root = root->getParent();
	}
	while (instance->getParent() != service) {
		instance = instance->getParent();
	}
	return instance;
}

void Workspace::joinAllHack()
{
	world->joinAll();
}

void Workspace::reset()
{
	isSimulating = false;
	getCamera()->autoMode();
	world->reset();
}

template <int i>
static void wrapper(Instance* instance)
{
	PartInstance* part = dynamic_cast<PartInstance*>(instance);
	if (part) {
		if (i) {
			part->join();
		}
		else {
			part->destroyJoints();
		}
	}
	else {
		instance->for_eachChild(wrapper<i>);
	}
}

Camera* Workspace::getCamera() const
{
	if (!currentCamera || !currentCamera->isDescendentOf(this)) {
		std::shared_ptr<Camera> newCam = Creatable<Instance>::create<Camera>();
		Workspace* workspace = const_cast<Workspace*>(this);
		newCam->setParent(workspace);
		const_cast<Workspace*>(this)->currentCamera = newCam;
	}

	return currentCamera.get();
}

void Workspace::onChildChanged(Instance* instance, const PropertyChanged& event)
{
	Instance::onChildChanged(instance, event);
	raiseDrawChanged();
}

void Workspace::onDescendentRemoving(const std::shared_ptr<Instance>& instance)
{
	if (IRenderable* renderable = dynamic_cast<IRenderable*>(instance.get())) {
		onRemoving(renderable);
	}

	RootInstance::onDescendentRemoving(instance);
	raiseDrawChanged();
}

void Workspace::onDescendentAdded(Instance* instance)
{
	RootInstance::onDescendentAdded(instance);
	raiseDrawChanged();

	if (IRenderable* renderable = dynamic_cast<IRenderable*>(instance)) {
		onAdded(renderable);
	}

	PVInstance* pvInstance = dynamic_cast<PVInstance*>(instance);
	if (pvInstance && pvInstance->getLegacyOffset()) {
		pvInstance->legacyTraverseState(CoordinateFrame());
		pvInstance->clearLegacyOffset();

		if (legacyOffset) {
			legacyOffset.reset();
		}
	}
}

template <int i>
static void wrapper2(std::shared_ptr<Instance> instance)
{
	wrapper<i>(instance.get());
}

void Workspace::makeJoints(std::shared_ptr<const std::vector<std::shared_ptr<Instance>>> instances)
{
	std::for_each(instances->begin(), instances->end(), wrapper2<1>);
}

void Workspace::breakJoints(std::shared_ptr<const std::vector<std::shared_ptr<Instance>>> instances)
{
	std::for_each(instances->begin(), instances->end(), wrapper2<0>);
}

void clearEmptiedModels(std::shared_ptr<Instance> test, Instance* workspace)
{
	if (test.get() != workspace) {
		if (ModelInstance* model = dynamic_cast<ModelInstance*>(test.get())) {
			if (!Humanoid::modelIsCharacter(model)) {
				if (!model->findFirstChildOfType<PartInstance>() && !model->findFirstChildOfType<ModelInstance>()) {
					std::shared_ptr<Instance> oldParent = shared_from(model->getParent());
					model->setParent(nullptr);
					clearEmptiedModels(oldParent, workspace);
				}
			}
		}

		if (Flag* flag = dynamic_cast<Flag*>(test.get())) {
			if (!flag->findFirstChildOfType<PartInstance>()) {
				std::shared_ptr<Instance> oldParent = shared_from(flag->getParent());
				flag->setParent(nullptr);
				clearEmptiedModels(oldParent, workspace);
			}
		}
	}
}

void Workspace::handleFallenParts(const G3D::Array<std::shared_ptr<PartInstance>>& fallenParts)
{
	for (int i = 0; i < fallenParts.size(); ++i) {
		std::shared_ptr<PartInstance> part = fallenParts[i];
		std::shared_ptr<Instance> oldParent = shared_from(part->getParent());
		part->setParent(nullptr);
		clearEmptiedModels(oldParent, this);
	}
}

void Workspace::setMouseCommand(MouseCommand* newMouseCommand)
{
	if (!newMouseCommand) {
		if (stickyCommand.get()) {
			newMouseCommand = stickyCommand->isSticky();
		}

		if (!newMouseCommand) {
			if (!Network::Players::findLocalPlayer(this)) {
				newMouseCommand = new ArrowTool(this);
			}
			else {
				newMouseCommand = newNullTool(this);
			}
		}
	}

	if (newMouseCommand != currentCommand.get()) {
		currentCommand.reset(newMouseCommand);

		if (MouseCommand* sticky = newMouseCommand->isSticky()) {
			stickyCommand.reset(sticky);
		}

		Notifier<Workspace, ToolChanged>::raise(ToolChanged());
	}
}

GuiResponse Workspace::process(const GuiEvent& event)
{
	switch (event.eventType) {
	default:
		return GuiResponse::notUsed();

	case UIEvent::KEY_DOWN:
		currentCommand->onPeekKeyDown(event);
		if (!currentCommand->captured()) {
			return GuiResponse::notUsed();
		}
		setMouseCommand(currentCommand->onKeyDown(event));
		break;

	case UIEvent::MOUSE_RIGHT_BUTTON_DOWN:
		inMouselookMode = true;
		event.userInput->setWrapMode(UserInputBase::WRAP_CENTER);
		break;

	case UIEvent::MOUSE_RIGHT_BUTTON_UP:
		inMouselookMode = false;
		event.userInput->setWrapMode(UserInputBase::WRAP_AUTO);
		break;

	case UIEvent::MOUSE_LEFT_BUTTON_DOWN:
		if (!currentCommand->captured()) {
			setMouseCommand(currentCommand->onMouseDown(event));
		}
		break;

	case UIEvent::MOUSE_MOVE:
		if (currentCommand->captured()) {
			currentCommand->onMouseMove(event);
		}
		else {
			currentCommand->onMouseHover(event);
		}
		break;

	case UIEvent::MOUSE_DELTA:
		if (currentCommand->captured()) {
			currentCommand->onMouseDelta(event);
		}
		break;

	case UIEvent::MOUSE_LEFT_BUTTON_UP:
		setMouseCommand(currentCommand->onMouseUp(event));
		break;
	}

	if (event.isMouseEvent()) {
		idleMouseEvent = event;
		idleMouseEvent.eventType = UIEvent::MOUSE_IDLE;
	}

	return GuiResponse::used(currentCommand->captured() ? this : nullptr);
}

void Workspace::runScript(Script* script, ScriptContext* context)
{
	if (Network::Players::backendProcessing(this, true) && !isSimulating) {
		pendingScripts.insert(script);
	}
	else {
		context->addScript(script);
	}
}

Workspace::~Workspace() = default;

Extents Workspace::computeCameraOwnerExtents()
{
	return getExtentsWorld();
}

void Workspace::cameraMoved()
{
	Notifier<Workspace, DrawChanged>::raise(DrawChanged());
}

float Workspace::step(float timeInterval)
{
	timeInterval = world->step(timeInterval);

	G3D::Array<std::shared_ptr<PartInstance>> touchParts;
	G3D::Array<std::shared_ptr<PartInstance>> touchOtherParts;
	G3D::Array<Primitive*> fallen;
	G3D::Array<std::shared_ptr<PartInstance>> fallenParts;

	PartInstance::primitivesToParts(world->getTouch(), touchParts);
	PartInstance::primitivesToParts(world->getTouchOther(), touchOtherParts);

	world->computeFallen(fallen);
	PartInstance::primitivesToParts(fallen, fallenParts);
	handleFallenParts(fallenParts);

	for (int i = 0; i < touchParts.size(); ++i) {
		touchParts[i]->onTouchThisStep(touchOtherParts[i]);
	}

	raiseDrawChanged();

	return timeInterval;
}

void Workspace::setDefaultMouseCommand()
{
	stickyCommand.reset();
	setMouseCommand(nullptr);
}

void Workspace::releaseScript(Script* script)
{
	pendingScripts.erase(script);
}

Workspace* Workspace::findWorkspace(const Instance* context)
{
	return ServiceProvider::find<Workspace>(context);
}

Workspace* Workspace::getWorkspaceIfInWorkspace(const Instance* context)
{
	Workspace* workspace = ServiceProvider::find<Workspace>(context);

	if (workspace != nullptr && (context == workspace || context->isDescendentOf(workspace))) {
		return workspace;
	}

	return nullptr;
}

World* Workspace::getWorldIfInWorkspace(const Instance* context)
{
	Workspace* workspace = ServiceProvider::find<Workspace>(context);

	if (workspace != nullptr && (context == workspace || context->isDescendentOf(workspace))) {
		return workspace->world.get();
	}

	return nullptr;
}

bool Workspace::contextInWorkspace(const Instance* context)
{
	return getWorkspaceIfInWorkspace(context) != nullptr;
}

void Workspace::onEvent(const RunService* source, Heartbeat event)
{
	onMovingHeartbeat();

	if (idleMouseEvent.eventType == UIEvent::MOUSE_IDLE) {
		currentCommand->onMouseIdle(idleMouseEvent);
	}

	if (!Network::Players::findLocalCharacter(this)) {
		ControllerService* controllerService = ServiceProvider::find<ControllerService>(this);
		if (controllerService && controllerService->getHardwareDevice()) {
			NavKeys navKeys;
			controllerService->getHardwareDevice()->getNavKeys(navKeys);
			if (navKeys.navKeyDown()) {
				getCamera()->doFly(navKeys, flySteps++);
				return;
			}

			flySteps = 0;
		}
	}
}

void Workspace::setImageServerView(const G3D::Rect2D& viewPortRect)
{
	HopperBin* superHack = nullptr;

	for (unsigned int i = 0; i < numChildren(); ++i) {
		HopperBin* hopperBin = dynamic_cast<HopperBin*>(getChild(i));
		ILocation* location = dynamic_cast<ILocation*>(getChild(i));
		IRenderable* renderable = dynamic_cast<IRenderable*>(getChild(i));

		if (location && renderable) {
			CoordinateFrame modelCoord = location->getLocation();

			getCamera()->setImageServerViewNoLerp(modelCoord, viewPortRect);
		}

		if (hopperBin) {
			superHack = hopperBin;
		}
	}

	if (superHack) {
		superHack->setParent(ServiceProvider::create<StarterPackService>(this));
	}

	imageServerViewHack = imageServerViewHack <= 0;
}

void Workspace::insertContent(
	ContentId contentId, std::vector<std::shared_ptr<Instance>>& items, InsertMode insertMode, PromptMode promptMode
)
{
	std::unique_ptr<std::istream> stream = ContentProvider::singleton().getContent(contentId);

	TextXmlParser machine(stream->rdbuf());
	std::unique_ptr<XmlElement> root = machine.parse();

	SerializerV2().loadInstances(root.get(), items);
	if (items.size() > 0) {
		insertInstances(items, this, insertMode, promptMode);
	}
}

static void append(const std::shared_ptr<Instance>& item, std::vector<std::shared_ptr<Instance>>* values)
{
	values->push_back(item);
}

void Workspace::start()
{
	isSimulating = true;
	getCamera()->alwaysMode();

	if (scriptContext) {
		std::vector<std::shared_ptr<Script>> startScripts;

		std::set<Script*>::const_iterator iter = pendingScripts.begin();
		std::set<Script*>::const_iterator end = pendingScripts.end();
		while (iter != end) {
			startScripts.push_back(shared_from(*iter));
			++iter;
		}

		pendingScripts.clear();

		std::for_each(
			startScripts.begin(),
			startScripts.end(),
			[scriptContext = scriptContext](const std::shared_ptr<Script>& script) {
				scriptContext->addScript(script.get());
			}
		);
	}
}

void Workspace::setCursor(Adorn* adorn)
{
	UserInputBase* userInput = ServiceProvider::create<ControllerService>(this)->getHardwareDevice();
	if (userInput) {
		userInput->setCursorId(adorn, getCurrentMouseCommand()->getCursorId());
	}
}

std::shared_ptr<const std::vector<std::shared_ptr<Instance>>> Workspace::insertContent(ContentId contentId)
{
	std::vector<std::shared_ptr<Instance>> items;
	insertContent(contentId, items, INSERT_TO_TREE, SUPPRESS_PROMPTS);

	std::shared_ptr<std::vector<std::shared_ptr<Instance>>> values(new std::vector<std::shared_ptr<Instance>>());

	std::for_each(items.begin(), items.end(), [&values](const std::shared_ptr<Instance>& item) {
		append(item, values.get());
	});
	return values;
}

void Workspace::selectAll()
{
	ServiceClient<Selection> selection(this);
	selection->clearSelection();
	for (unsigned int i = 0; i < numChildren(); ++i) {
		Instance* child = getChild(i);
		if (!PartInstance::getLocked(child)) {
			selection->addToSelection(child);
		}
	}
}

void Workspace::render3dAdorn(Adorn* adorn)
{
	viewPort = adorn->getViewport();

	ServiceClient<Selection> sel(this);
	if (sel) {
		std::for_each(sel->begin(), sel->end(), [this, adorn](const std::shared_ptr<Instance>& wsi) {
			DrawAdorn(wsi, adorn, SELECT_NORMAL, this);
		});
	}

	render3dAdornItems(adorn);

	if (showWorldCoord) {
		adorn->setObjectToWorldMatrix(CoordinateFrame());
		adorn->axes(
			G3D::Color4(G3D::Color3::red()), G3D::Color4(G3D::Color3::green()), G3D::Color4(G3D::Color3::blue()), 50.0f
		);
	}

	if (showHashGrid) {
		adorn->setObjectToWorldMatrix(CoordinateFrame());
		adorn->box(
			G3D::AABox(G3D::Vector3(28, 4, 12), G3D::Vector3(32, 8, 16)),
			G3D::Color4(1.0f, 0.2f, 0.2f, 0.5f),
			G3D::Color4::clear()
		);
	}
}

Workspace::Workspace(IDataState* dataState)
	: VerbContainer(nullptr), dataState(dataState), arrowCameraControls(false), flySteps(0), isSimulating(false),
	  scriptContext(nullptr), inMouselookMode(false),
	  profileWorkspaceStep(new Profiling::CodeProfiler("DataModel Step")),
	  profileRunServiceStepped(new Profiling::CodeProfiler("RunService Stepped")),
	  profileRunServiceHeartbeat(new Profiling::CodeProfiler("RunService Heartbeat")),
	  profileRun(new Profiling::ThreadProfiler("Run Thread")), imageServerViewHack(0)
{
	setName("Workspace");
	world->getProfileWorldStep().parent = profileWorkspaceStep.get();
	profileRunServiceStepped->parent = profileWorkspaceStep.get();
	profileRunServiceHeartbeat->parent = profileWorkspaceStep.get();
}

class WorkspaceStatsItem : public Stats::Item
{
public:
	WorkspaceStatsItem(const Workspace* workspace, const World* world);
};

void Workspace::setCamera(Camera* value)
{
	if (value != currentCamera.get()) {
		if (currentCamera) {
			currentCamera->setParent(nullptr);
		}

		currentCamera = shared_from(value);
		raisePropertyChanged(currentCameraProxyProp);
	}
}

WorkspaceStatsItem::WorkspaceStatsItem(const Workspace* workspace, const World* world)
{
	setName("Workspace");

	createChildItem<double>("FPS", [workspace] { return getFPS(workspace); });
	createBoundChildItem(*workspace->profileRun);

	Stats::Item* pWorkspaceStep = createBoundChildItem(*workspace->profileWorkspaceStep);
	Stats::Item* worldStep = pWorkspaceStep->createBoundChildItem(world->getProfileWorldStep());
	worldStep->createBoundChildItem(world->getProfileUiStep());
	worldStep->createBoundChildItem(world->getProfileBroadphase());
	worldStep->createBoundChildItem(*world->getSleepStage()->profilingWake);
	worldStep->createBoundChildItem(*world->getSleepStage()->profilingCollision);
	worldStep->createBoundChildItem(*world->getSleepStage()->profilingSleep);
	worldStep->createBoundChildItem(*world->getKernel().profilingKernel);
	pWorkspaceStep->createBoundChildItem(*workspace->profileRunServiceStepped);
	pWorkspaceStep->createBoundChildItem(*workspace->profileRunServiceHeartbeat);

	Stats::Item* worldItem = createChildItem("World");
	worldItem->createChildItem<int>("Primitives", [world] { return world->getNumPrimitives(); });
	worldItem->createChildItem<int>("Joints", [world] { return world->getNumJoints(); });
	worldItem->createChildItem<int>("Contacts", [world] { return world->getNumContacts(); });
	// Rigid assemblies are Box3D compounds; report both compound counts and
	// member-part counts so the Qt Report pane shows what is actually asleep.
	worldItem->createChildItem<int>("Compounds", [world] { return world->getBox3D().getNumCompounds(); });
	worldItem->createChildItem<int>("AwakeCompounds", [world] { return world->getBox3D().getNumAwakeCompounds(); });
	worldItem->createChildItem<int>("SleepingCompounds", [world] {
		return world->getBox3D().getNumSleepingCompounds();
	});
	worldItem->createChildItem<int>("AwakeParts", [world] { return world->getBox3D().getNumAwakeParts(); });
	worldItem->createChildItem<int>("SleepingParts", [world] { return world->getBox3D().getNumSleepingParts(); });
	worldItem->createChildItem<int>("StaticParts", [world] { return world->getBox3D().getNumStaticParts(); });
	worldItem->createChildItem<int>("PhysicsWorkers", [world] { return world->getBox3D().getWorkerCount(); });

	Stats::Item* contacts = createChildItem("Contacts");
	contacts->createChildItem<int>("CtctStageCtcts", [world] {
		return world->getMetric(IWorldStage::NUM_CONTACTSTAGE_CONTACTS);
	});
	contacts->createChildItem<int>("SteppingCtcts", [world] {
		return world->getMetric(IWorldStage::NUM_STEPPING_CONTACTS);
	});
	contacts->createChildItem<int>("TouchingCtcts", [world] {
		return world->getMetric(IWorldStage::NUM_TOUCHING_CONTACTS);
	});
	contacts->createChildItem<int>("MaxTreeDepth", [world] { return world->getMetric(IWorldStage::MAX_TREE_DEPTH); });
	contacts->createChildItem<int>("# link(p)", [world] { return world->getNumLinkCalls(); });
	contacts->createChildItem<int>("Hash Nodes Out", [world] { return world->getNumHashNodes(); });
	contacts->createChildItem<int>("Max Bucket Size", [world] { return world->getMaxBucketSize(); });

	Stats::Item* kernel = createChildItem("Kernel");
	kernel->createChildItem<int>("Bodies", [world] { return world->getNumBodies(); });
	kernel->createChildItem<int>("Constraints", [world] { return world->getNumConstraints(); });
	kernel->createChildItem<int>("Points", [world] { return world->getNumPoints(); });
}

void Workspace::onServiceProvider(const ServiceProvider* oldProvider, const ServiceProvider* newProvider)
{
	stopListening(oldProvider ? oldProvider->find<RunService>() : nullptr, this);

	if (statsItem) {
		statsItem->setParent(nullptr);
		statsItem.reset();
	}

	Instance::onServiceProvider(oldProvider, newProvider);

	scriptContext = newProvider ? newProvider->create<ScriptContext>() : nullptr;

	if (newProvider) {
		if (Stats::StatsService* stats = newProvider->create<Stats::StatsService>()) {
			statsItem = Creatable<Instance>::create<WorkspaceStatsItem>(this, world.get());
			statsItem->setParent(stats);
		}
	}

	startListening(newProvider ? newProvider->find<RunService>() : nullptr, this);
}

} // namespace RBX

template const RBX::Name& RBX::Name::doDeclare<RBX::sControllerService>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sCamera>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sHopperBin>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sStarterPackService>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sLegacyHopperService>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sTool>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sFlag>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sArrowTool>();
template void RBX::Name::callDoDeclare<RBX::sControllerService>();
template void RBX::Name::callDoDeclare<RBX::sCamera>();
template void RBX::Name::callDoDeclare<RBX::sHopperBin>();
template void RBX::Name::callDoDeclare<RBX::sStarterPackService>();
template void RBX::Name::callDoDeclare<RBX::sLegacyHopperService>();
template void RBX::Name::callDoDeclare<RBX::sTool>();
template void RBX::Name::callDoDeclare<RBX::sFlag>();
template void RBX::Name::callDoDeclare<RBX::sArrowTool>();
