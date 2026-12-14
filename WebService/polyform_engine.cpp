// C ABI implementation of the polyform WebService engine, backed by the
// real OpenRBX DataModel/ScriptContext. The Zig service owns HTTP, jobs and
// value encoding; this library only creates environments and evaluates Lua.
//
// See include/polyform_webservice.h for the ownership contract: every
// string/array returned to Zig is malloc'd here and released by Zig through
// pfws_free_string / pfws_free_values / pfws_free_logs.

#include "ThumbnailGenerator.h"
#include "Version.h"
#include "ViewBase.h"
#include "network/API.h"
#include "network/Players.h"
#include "polyform_webservice.h"
#include "reflection/type.h"
#include "script/ScriptContext.h"
#include "util/ContentProvider.h"
#include "util/Name.h"
#include "util/Profiling.h"
#include "util/RunStateOwner.h"
#include "util/Sound.h"
#include "util/Utilities.h"
#include "util/standardout.h"
#include "v8datamodel/DataModel.h"
#include "v8datamodel/PartInstance.h"
#include "v8datamodel/Workspace.h"
#include "v8datamodel/factoryregistration.h"
#include "v8world/Box3DPhysics.h"
#include "v8world/World.h"
#include "v8xml/SerializerV2.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <queue>
#include <sstream>
#include <string>
#include <vector>

template const RBX::Name& RBX::Name::doDeclare<RBX::sWorkspace>();

namespace {

constexpr int maxTableDepth = 10;
constexpr size_t maxLogMessages = 1000;

char* dup(const std::string& text)
{
	char* copy = static_cast<char*>(std::malloc(text.size() + 1));
	if (!copy) {
		return nullptr;
	}
	std::memcpy(copy, text.c_str(), text.size() + 1);
	return copy;
}

template <typename T>
char* dupNumber(T value, const char* format)
{
	char buffer[64];
	std::snprintf(buffer, sizeof(buffer), format, value);
	return dup(buffer);
}

void setError(const char** out_error, const std::string& message)
{
	*out_error = dup(message);
}

/// Mirrors the stdout buffer of the old C++ WebService: print messages are
/// echoed to stdout/stderr and the newest 1000 are kept for GetStandardOutMessages.
class Engine : public RBX::Listener<RBX::StandardOut, RBX::StandardOutMessage>
{
public:
	std::mutex messagesMutex;
	std::queue<RBX::StandardOutMessage> messages;

	Engine() : standardOut(RBX::StandardOut::singleton())
	{
		std::scoped_lock lock(RBX::StandardOut::singleton()->sync);
		RBX::startListening(standardOut, this);
	}

	~Engine() override
	{
		std::scoped_lock lock(RBX::StandardOut::singleton()->sync);
		RBX::stopListening(standardOut, this);
	}

protected:
	void onEvent(const RBX::StandardOut* source, RBX::StandardOutMessage event) override
	{
		std::scoped_lock lock(messagesMutex);
		std::FILE* stream = event.type >= RBX::MESSAGE_WARNING ? stderr : stdout;
		std::fprintf(stream, "%s\n", event.message.c_str());
		std::fflush(stream);
		messages.push(event);
		if (messages.size() > maxLogMessages) {
			messages.pop();
		}
	}

private:
	std::shared_ptr<RBX::StandardOut> standardOut;
};

struct Environment
{
	std::shared_ptr<RBX::DataModel> dataModel;
	/// One DataModel may be shared by concurrent HTTP requests; Lua state is
	/// not safe to re-enter from several threads at once.
	std::mutex mutex;
	/// Set by pfws_env_load_place: the internal RunService thread is stopped
	/// and stepping happens only through pfws_env_step (Studio remote play).
	bool manualStep = false;
};

std::once_flag initFlag;

void initRoblox(const char* contentFolder)
{
	std::call_once(initFlag, [contentFolder] {
		RBX::Profiling::init(true);
		RBX::StandardOut::singleton()->print(RBX::MESSAGE_INFO, "Initializing Roblox Web Service");
		RBX::ContentProvider::singleton();
		if (contentFolder && contentFolder[0]) {
			// ContentProvider requires an absolute asset path.
			const std::string folder = std::filesystem::absolute(contentFolder).string();
			RBX::ContentProvider::singleton().setAssetFolder(folder.c_str());
		}

		static RBX::FactoryRegistrator registerFactoryObjects;
		ThumbnailGenerator::classDescriptor();

		RBX::Soundscape::SoundService::soundDisabled = true;
		RBX::ViewBase::getShadowsEnabled() = false;
		RBX::Network::API::init(WEBSERVICE_VERSION_STRING);
	});
}

void convertJson(const nlohmann::json& source, RBX::Reflection::Value& dest, int depth)
{
	switch (source.type()) {
	case nlohmann::json::value_t::number_integer:
	case nlohmann::json::value_t::number_unsigned:
		dest = source.get<double>();
		break;
	case nlohmann::json::value_t::number_float:
		dest = source.get<double>();
		break;
	case nlohmann::json::value_t::boolean:
		dest = source.get<bool>();
		break;
	case nlohmann::json::value_t::string:
		dest = source.get<std::string>();
		break;
	case nlohmann::json::value_t::array:
		if (depth < maxTableDepth) {
			std::vector<RBX::Reflection::Value> table(source.size());
			for (size_t i = 0; i < source.size(); ++i) {
				convertJson(source[i], table[i], depth + 1);
			}
			dest = table;
		}
		break;
	default:
		break;
	}
}

pfws_value valueToC(const RBX::Reflection::Value& source, int depth)
{
	pfws_value value{};
	if (source.isType<int>()) {
		value.type = PFWS_VALUE_NUMBER;
		value.text = dupNumber<int>(source.cast<int>(), "%d");
	}
	else if (source.isType<float>()) {
		value.type = PFWS_VALUE_NUMBER;
		value.text = dupNumber<double>(source.cast<float>(), "%.17g");
	}
	else if (source.isType<double>()) {
		value.type = PFWS_VALUE_NUMBER;
		value.text = dupNumber<double>(source.cast<double>(), "%.17g");
	}
	else if (source.isType<bool>()) {
		value.type = PFWS_VALUE_BOOLEAN;
		value.text = dup(source.cast<bool>() ? "true" : "false");
	}
	else if (source.isType<std::string>()) {
		value.type = PFWS_VALUE_STRING;
		value.text = dup(source.cast<std::string>());
	}
	else if (source.isType<RBX::ContentId>()) {
		value.type = PFWS_VALUE_STRING;
		value.text = dup(source.get<std::string>());
	}
	else if (depth < maxTableDepth && source.isType<std::vector<RBX::Reflection::Value>>()) {
		const auto& table = source.cast<const std::vector<RBX::Reflection::Value>&>();
		value.type = PFWS_VALUE_TABLE;
		value.count = table.size();
		if (!table.empty()) {
			auto* items = static_cast<pfws_value*>(std::calloc(table.size(), sizeof(pfws_value)));
			if (items) {
				for (size_t i = 0; i < table.size(); ++i) {
					items[i] = valueToC(table[i], depth + 1);
				}
				value.items = items;
			}
		}
	}
	else {
		value.type = PFWS_VALUE_NIL;
	}
	return value;
}

void freeValue(pfws_value& value)
{
	std::free(const_cast<char*>(value.text));
	if (value.items) {
		for (size_t i = 0; i < value.count; ++i) {
			freeValue(const_cast<pfws_value&>(value.items[i]));
		}
		std::free(const_cast<pfws_value*>(value.items));
	}
	value = pfws_value{};
}

bool validPointers(const pfws_eval_request* req, pfws_value** values, size_t* count, const char** error)
{
	return req && values && count && error;
}

} // namespace

extern "C" uint32_t pfws_abi_version(void)
{
	return PFWS_ABI_VERSION;
}

extern "C" pfws_status pfws_engine_create(const pfws_options* opts, pfws_engine** out, const char** out_error)
{
	if (!opts || !out || !out_error) {
		return PFWS_ERR_INVALID_ARG;
	}
	*out = nullptr;
	*out_error = nullptr;
	if (opts->abi_version != PFWS_ABI_VERSION) {
		setError(out_error, "ABI version mismatch: engine expects PFWS_ABI_VERSION 1");
		return PFWS_ERR_INVALID_ARG;
	}
	try {
		// user_data carries an optional NUL-terminated content folder.
		initRoblox(static_cast<const char*>(opts->user_data));
		*out = reinterpret_cast<pfws_engine*>(new Engine());
		return PFWS_OK;
	}
	catch (const std::exception& error) {
		setError(out_error, error.what());
		return PFWS_ERR_INTERNAL;
	}
	catch (...) {
		setError(out_error, "unknown engine initialization error");
		return PFWS_ERR_INTERNAL;
	}
}

extern "C" void pfws_engine_destroy(pfws_engine* engine)
{
	delete reinterpret_cast<Engine*>(engine);
}

extern "C" pfws_status pfws_env_create(pfws_engine* engine, pfws_environment** out, const char** out_error)
{
	if (!engine || !out || !out_error) {
		return PFWS_ERR_INVALID_ARG;
	}
	*out = nullptr;
	*out_error = nullptr;
	try {
		auto* environment = new Environment();
		environment->dataModel = RBX::DataModel::createDataModel();
		*out = reinterpret_cast<pfws_environment*>(environment);
		return PFWS_OK;
	}
	catch (const std::exception& error) {
		setError(out_error, error.what());
		return PFWS_ERR_INTERNAL;
	}
	catch (...) {
		setError(out_error, "unknown environment creation error");
		return PFWS_ERR_INTERNAL;
	}
}

extern "C" void pfws_env_destroy(pfws_environment* env)
{
	auto* environment = reinterpret_cast<Environment*>(env);
	if (!environment) {
		return;
	}
	if (environment->dataModel) {
		RBX::DataModel::closeDataModel(environment->dataModel, true);
	}
	delete environment;
}

extern "C" pfws_status pfws_env_eval(
	pfws_environment* env,
	const pfws_eval_request* req,
	pfws_value** out_values,
	size_t* out_count,
	const char** out_error
)
{
	if (!env || !validPointers(req, out_values, out_count, out_error)) {
		return PFWS_ERR_INVALID_ARG;
	}
	*out_values = nullptr;
	*out_count = 0;
	*out_error = nullptr;

	if (req->language != PFWS_LANG_LUA) {
		setError(out_error, "unsupported language: only Lua is implemented by this engine");
		return PFWS_ERR_UNSUPPORTED_LANG;
	}
	if (!req->source) {
		setError(out_error, "missing script source");
		return PFWS_ERR_INVALID_ARG;
	}
	if (req->args.count && !req->args.items) {
		setError(out_error, "missing argument array");
		return PFWS_ERR_INVALID_ARG;
	}

	auto* environment = reinterpret_cast<Environment*>(env);
	std::lock_guard<std::mutex> lock(environment->mutex);
	try {
		std::string code = req->source;
		if (RBX::ContentProvider::isHttpUrl(code)) {
			std::unique_ptr<std::istream> stream = RBX::ContentProvider::singleton().getContent(RBX::ContentId(code));
			std::stringstream out;
			out << stream->rdbuf();
			code = out.str();
		}

		std::vector<RBX::Reflection::Value> args;
		args.reserve(req->args.count);
		for (size_t i = 0; i < req->args.count; ++i) {
			RBX::Reflection::Value arg;
			const char* text = req->args.items[i];
			auto parsed = nlohmann::json::parse(text ? text : "", nullptr, false);
			if (!parsed.is_discarded()) {
				convertJson(parsed, arg, 1);
			}
			else if (text) {
				arg = std::string(text);
			}
			args.push_back(arg);
		}

		const char* name = req->chunk_name ? req->chunk_name : "chunk";
		RBX::DataModel::Lock dataModelLock(environment->dataModel);
		RBX::ScriptContext* context =
			environment->dataModel ? environment->dataModel->create<RBX::ScriptContext>() : nullptr;
		if (!context) {
			setError(out_error, "failed to create ScriptContext in job environment");
			return PFWS_ERR_INTERNAL;
		}

		auto tuple = context->executeInNewThread(RBX::Security::TrustedWebService, code.c_str(), name, args);
		const size_t count = tuple ? tuple->size() : 0;
		if (count) {
			auto* values = static_cast<pfws_value*>(std::calloc(count, sizeof(pfws_value)));
			if (!values) {
				setError(out_error, "out of memory converting evaluation results");
				return PFWS_ERR_INTERNAL;
			}
			for (size_t i = 0; i < count; ++i) {
				values[i] = valueToC((*tuple)[i], 1);
			}
			*out_values = values;
			*out_count = count;
		}
		return PFWS_OK;
	}
	catch (const std::exception& error) {
		setError(out_error, error.what());
		return PFWS_ERR_EVAL;
	}
	catch (...) {
		setError(out_error, "unknown evaluation error");
		return PFWS_ERR_EVAL;
	}
}

extern "C" pfws_status pfws_env_load_place(pfws_environment* env, const char* xml, size_t len, const char** out_error)
{
	if (!env || !xml || !out_error) {
		return PFWS_ERR_INVALID_ARG;
	}
	*out_error = nullptr;
	auto* environment = reinterpret_cast<Environment*>(env);
	try {
		auto dataModel = environment->dataModel;
		if (!dataModel) {
			setError(out_error, "environment has no DataModel");
			return PFWS_ERR_INTERNAL;
		}
		RBX::RunService* runService = RBX::ServiceProvider::find<RBX::RunService>(dataModel.get());
		if (!runService) {
			runService = dataModel->create<RBX::RunService>();
		}
		std::lock_guard<std::mutex> lock(environment->mutex);
		if (!environment->manualStep) {
			runService->endRunThread(true);
			environment->manualStep = true;
		}
		RBX::DataModel::Lock dataModelLock(dataModel);
		dataModel->clearContents();
		std::istringstream stream(std::string(xml, len));
		SerializerV2 loader;
		loader.loadXML(stream, dataModel.get());
		// DataModel::loadContent forms surface joints after deserializing a
		// place; places built from stacked bricks rely on that pass to weld
		// into assemblies. Without it every part stays a loose dynamic body
		// (RobloxHQ: 8077 bodies instead of ~180 compounds) and falls apart.
		if (RBX::Workspace* workspace = dataModel->getWorkspace()) {
			workspace->joinAllHack();
		}
		if (!RBX::ServiceProvider::find<RBX::ScriptContext>(dataModel.get())) {
			dataModel->create<RBX::ScriptContext>();
		}
		// The character is client-authoritative in Studio remote play:
		// anchor the server copy so streaming transforms (set_part)
		// position it kinematically for world collisions.
		if (RBX::ModelInstance* character = RBX::Network::Players::findLocalCharacter(dataModel.get())) {
			character->visitDescendents([](const std::shared_ptr<RBX::Instance>& instance) {
				if (auto* part = dynamic_cast<RBX::PartInstance*>(instance.get())) {
					part->setAnchored(true);
				}
			});
		}
		runService->run();
		return PFWS_OK;
	}
	catch (const std::exception& error) {
		setError(out_error, error.what());
		return PFWS_ERR_EVAL;
	}
	catch (...) {
		setError(out_error, "unknown place load error");
		return PFWS_ERR_EVAL;
	}
}

extern "C" pfws_status pfws_env_step(pfws_environment* env, double dt, double* out_time, const char** out_error)
{
	if (!env || !out_time || !out_error) {
		return PFWS_ERR_INVALID_ARG;
	}
	*out_error = nullptr;
	if (!(dt >= 0.0) || dt > 1.0) {
		setError(out_error, "dt out of range [0, 1]");
		return PFWS_ERR_INVALID_ARG;
	}
	auto* environment = reinterpret_cast<Environment*>(env);
	std::lock_guard<std::mutex> lock(environment->mutex);
	if (!environment->manualStep || !environment->dataModel) {
		setError(out_error, "environment has no loaded place (call pfws_env_load_place first)");
		return PFWS_ERR_NOT_FOUND;
	}
	try {
		RBX::DataModel::Lock dataModelLock(environment->dataModel);
		environment->dataModel->step(static_cast<float>(dt));
		*out_time = environment->dataModel->getSimTime();
		return PFWS_OK;
	}
	catch (const std::exception& error) {
		setError(out_error, error.what());
		return PFWS_ERR_INTERNAL;
	}
	catch (...) {
		setError(out_error, "unknown step error");
		return PFWS_ERR_INTERNAL;
	}
}

extern "C" pfws_status pfws_env_snapshot(pfws_environment* env, char** out_json, const char** out_error)
{
	if (!env || !out_json || !out_error) {
		return PFWS_ERR_INVALID_ARG;
	}
	*out_json = nullptr;
	*out_error = nullptr;
	auto* environment = reinterpret_cast<Environment*>(env);
	std::lock_guard<std::mutex> lock(environment->mutex);
	if (!environment->dataModel) {
		setError(out_error, "environment has no DataModel");
		return PFWS_ERR_NOT_FOUND;
	}
	try {
		RBX::DataModel::Lock dataModelLock(environment->dataModel);
		nlohmann::json parts = nlohmann::json::array();
		auto segmentOf = [](RBX::Instance* instance) {
			int ordinal = 0;
			if (instance->getParent()) {
				for (unsigned int i = 0; i < instance->getParent()->numChildren(); ++i) {
					RBX::Instance* sibling = instance->getParent()->getChild(i);
					if (sibling == instance) {
						break;
					}
					if (sibling->getName() == instance->getName()) {
						ordinal++;
					}
				}
			}
			return instance->getName() + "#" + std::to_string(ordinal);
		};
		std::function<std::string(RBX::Instance*)> pathOf = [&](RBX::Instance* instance) {
			std::string path;
			for (RBX::Instance* node = instance; node && node->getParent(); node = node->getParent()) {
				std::string segment = segmentOf(node);
				path = path.empty() ? segment : segment + "/" + path;
			}
			return path;
		};
		RBX::Workspace* workspace = environment->dataModel->getWorkspace();
		if (workspace) {
			workspace->visitDescendents([&](const std::shared_ptr<RBX::Instance>& instance) {
				auto* part = dynamic_cast<RBX::PartInstance*>(instance.get());
				if (!part) {
					return;
				}
				const G3D::CoordinateFrame& cf = part->getCoordinateFrame();
				const G3D::Vector3& size = part->getPartSizeXml();
				const G3D::Color3 color = part->getColor3();
				nlohmann::json entry;
				entry["path"] = pathOf(part);
				entry["parentPath"] = part->getParent() ? pathOf(part->getParent()) : std::string();
				entry["name"] = part->getName();
				entry["class"] = part->getClassNameStr();
				entry["cf"] = {
					cf.translation.x,
					cf.translation.y,
					cf.translation.z,
					cf.rotation[0][0],
					cf.rotation[0][1],
					cf.rotation[0][2],
					cf.rotation[1][0],
					cf.rotation[1][1],
					cf.rotation[1][2],
					cf.rotation[2][0],
					cf.rotation[2][1],
					cf.rotation[2][2]
				};
				entry["size"] = {size.x, size.y, size.z};
				entry["anchored"] = part->getAnchored();
				entry["color"] = {color.r, color.g, color.b};
				parts.push_back(entry);
			});
		}
		auto* workspaceForPhysics = environment->dataModel->getWorkspace();
		const b3Counters counters =
			workspaceForPhysics ? workspaceForPhysics->getWorld()->getBox3D().getCounters() : b3Counters{};
		nlohmann::json physics = {
			{"bodyCount", counters.bodyCount},
			{"shapeCount", counters.shapeCount},
			{"contactCount", counters.contactCount},
			{"awakeContactCount", counters.awakeContactCount},
			{"jointCount", counters.jointCount},
			{"islandCount", counters.islandCount},
			{"compounds", workspaceForPhysics ? workspaceForPhysics->getWorld()->getBox3D().getNumCompounds() : 0},
			{"awakeCompounds",
			 workspaceForPhysics ? workspaceForPhysics->getWorld()->getBox3D().getNumAwakeCompounds() : 0},
			{"sleepingCompounds",
			 workspaceForPhysics ? workspaceForPhysics->getWorld()->getBox3D().getNumSleepingCompounds() : 0},
			{"awakeParts", workspaceForPhysics ? workspaceForPhysics->getWorld()->getBox3D().getNumAwakeParts() : 0},
			{"sleepingParts",
			 workspaceForPhysics ? workspaceForPhysics->getWorld()->getBox3D().getNumSleepingParts() : 0},
			{"staticParts", workspaceForPhysics ? workspaceForPhysics->getWorld()->getBox3D().getNumStaticParts() : 0},
			{"workerCount", workspaceForPhysics ? workspaceForPhysics->getWorld()->getBox3D().getWorkerCount() : 0},
			{"rbxContacts", workspaceForPhysics ? workspaceForPhysics->getWorld()->getNumContacts() : 0},
			{"rbxJoints", workspaceForPhysics ? workspaceForPhysics->getWorld()->getNumJoints() : 0}
		};
		nlohmann::json doc = {{"time", environment->dataModel->getSimTime()}, {"parts", parts}, {"physics", physics}};
		*out_json = dup(doc.dump());
		if (!*out_json) {
			setError(out_error, "out of memory building snapshot");
			return PFWS_ERR_INTERNAL;
		}
		return PFWS_OK;
	}
	catch (const std::exception& error) {
		setError(out_error, error.what());
		return PFWS_ERR_INTERNAL;
	}
	catch (...) {
		setError(out_error, "unknown snapshot error");
		return PFWS_ERR_INTERNAL;
	}
}

extern "C" pfws_status pfws_env_set_part(
	pfws_environment* env, const char* path, const double* cf12, const char** out_error
)
{
	if (!env || !path || !cf12 || !out_error) {
		return PFWS_ERR_INVALID_ARG;
	}
	*out_error = nullptr;
	auto* environment = reinterpret_cast<Environment*>(env);
	std::lock_guard<std::mutex> lock(environment->mutex);
	if (!environment->dataModel) {
		setError(out_error, "environment has no loaded place");
		return PFWS_ERR_NOT_FOUND;
	}
	try {
		RBX::DataModel::Lock dataModelLock(environment->dataModel);
		// Resolve "Name#ordinal/..." from the DataModel's children.
		RBX::Instance* node = environment->dataModel.get();
		std::string text(path);
		size_t pos = 0;
		while (pos <= text.size()) {
			size_t slash = text.find('/', pos);
			std::string segment = text.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
			size_t hash = segment.rfind('#');
			if (hash == std::string::npos) {
				setError(out_error, "malformed part path segment");
				return PFWS_ERR_INVALID_ARG;
			}
			std::string name = segment.substr(0, hash);
			int ordinal = 0;
			try {
				ordinal = std::stoi(segment.substr(hash + 1));
			}
			catch (...) {
				setError(out_error, "malformed part path ordinal");
				return PFWS_ERR_INVALID_ARG;
			}
			RBX::Instance* next = nullptr;
			int seen = 0;
			for (unsigned int i = 0; i < node->numChildren(); ++i) {
				RBX::Instance* child = node->getChild(i);
				if (child->getName() == name) {
					if (seen == ordinal) {
						next = child;
						break;
					}
					seen++;
				}
			}
			if (!next) {
				setError(out_error, "no instance at part path");
				return PFWS_ERR_NOT_FOUND;
			}
			node = next;
			if (slash == std::string::npos) {
				break;
			}
			pos = slash + 1;
		}
		auto* part = dynamic_cast<RBX::PartInstance*>(node);
		if (!part) {
			setError(out_error, "part path does not resolve to a PartInstance");
			return PFWS_ERR_NOT_FOUND;
		}
		G3D::CoordinateFrame frame(
			G3D::Matrix3(
				static_cast<float>(cf12[3]),
				static_cast<float>(cf12[4]),
				static_cast<float>(cf12[5]),
				static_cast<float>(cf12[6]),
				static_cast<float>(cf12[7]),
				static_cast<float>(cf12[8]),
				static_cast<float>(cf12[9]),
				static_cast<float>(cf12[10]),
				static_cast<float>(cf12[11])
			),
			G3D::Vector3(static_cast<float>(cf12[0]), static_cast<float>(cf12[1]), static_cast<float>(cf12[2]))
		);
		part->setCoordinateFrame(frame);
		return PFWS_OK;
	}
	catch (const std::exception& error) {
		setError(out_error, error.what());
		return PFWS_ERR_INTERNAL;
	}
	catch (...) {
		setError(out_error, "unknown set_part error");
		return PFWS_ERR_INTERNAL;
	}
}

extern "C" pfws_status pfws_engine_take_logs(pfws_engine* engine, size_t max, pfws_log_message** out, size_t* out_count)
{
	if (!engine || !out || !out_count) {
		return PFWS_ERR_INVALID_ARG;
	}
	*out = nullptr;
	*out_count = 0;
	auto* e = reinterpret_cast<Engine*>(engine);
	std::lock_guard<std::mutex> lock(e->messagesMutex);
	while (e->messages.size() > max) {
		e->messages.pop();
	}
	const size_t count = e->messages.size();
	if (!count) {
		return PFWS_OK;
	}
	auto* messages = static_cast<pfws_log_message*>(std::calloc(count, sizeof(pfws_log_message)));
	if (!messages) {
		return PFWS_ERR_INTERNAL;
	}
	for (size_t i = 0; i < count; ++i) {
		const RBX::StandardOutMessage& message = e->messages.front();
		messages[i].level = static_cast<pfws_log_level>(message.type);
		messages[i].time = static_cast<double>(message.time);
		messages[i].text = dup(message.message);
		e->messages.pop();
	}
	*out = messages;
	*out_count = count;
	return PFWS_OK;
}

extern "C" void pfws_free_string(const char* text)
{
	std::free(const_cast<char*>(text));
}

extern "C" void pfws_free_values(pfws_value* values, size_t count)
{
	if (!values) {
		return;
	}
	for (size_t i = 0; i < count; ++i) {
		freeValue(values[i]);
	}
	std::free(values);
}

extern "C" void pfws_free_logs(pfws_log_message* messages, size_t count)
{
	if (!messages) {
		return;
	}
	for (size_t i = 0; i < count; ++i) {
		std::free(const_cast<char*>(messages[i].text));
	}
	std::free(messages);
}

template void RBX::Name::callDoDeclare<RBX::Soundscape::sSoundService>();
template const RBX::Name& RBX::Name::doDeclare<RBX::Soundscape::sSoundService>();
template void RBX::Name::callDoDeclare<RBX::Soundscape::sSoundChannel>();
template const RBX::Name& RBX::Name::doDeclare<RBX::Soundscape::sSoundChannel>();

template const RBX::FactoryProduct<RBX::Soundscape::SoundService, RBX::Instance, RBX::Soundscape::sSoundService>::
	Creator RBX::FactoryProduct<RBX::Soundscape::SoundService, RBX::Instance, RBX::Soundscape::sSoundService>::creator;
template const RBX::FactoryProduct<RBX::Soundscape::SoundChannel, RBX::Instance, RBX::Soundscape::sSoundChannel>::
	Creator RBX::FactoryProduct<RBX::Soundscape::SoundChannel, RBX::Instance, RBX::Soundscape::sSoundChannel>::creator;
