#include "WebServiceRemotePlay.h"

#include "network/Players.h"
#include "util/standardout.h"
#include "v8datamodel/DataModel.h"
#include "v8datamodel/ModelInstance.h"
#include "v8datamodel/PartInstance.h"
#include "v8tree/Instance.h"

#include <G3D/CoordinateFrame.h>
#include <G3D/Matrix3.h>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QThread>
#include <curl/curl.h>
#include <set>
#include <stdexcept>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

void curlInitOnce()
{
	static std::once_flag flag;
	std::call_once(flag, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct CurlDeleter
{
	void operator()(CURL* curl) const { curl_easy_cleanup(curl); }
};

size_t writeBody(char* ptr, size_t size, size_t nmemb, void* userdata)
{
	auto* out = static_cast<std::string*>(userdata);
	out->append(ptr, size * nmemb);
	return size * nmemb;
}

// Full name path ("Name#ordinal", ordinal = index among same-named
// siblings) from the DataModel's children. Computed identically by
// the WebService engine, so it is the replication identity across
// processes (Guid indices are per-process and do not round-trip).
QString pathOf(RBX::Instance* instance)
{
	QStringList segments;
	for (RBX::Instance* node = instance; node && node->getParent(); node = node->getParent()) {
		int ordinal = 0;
		RBX::Instance* parent = node->getParent();
		for (unsigned int i = 0; i < parent->numChildren(); ++i) {
			RBX::Instance* sibling = parent->getChild(i);
			if (sibling == node) {
				break;
			}
			if (sibling->getName() == node->getName()) {
				ordinal++;
			}
		}
		segments.prepend(QStringLiteral("%1#%2").arg(QString::fromStdString(node->getName())).arg(ordinal));
	}
	return segments.join(QLatin1Char('/'));
}

QStringList candidatePaths()
{
	QStringList paths;
	const QString envPath = qEnvironmentVariable("OPENRBX_WEBSERVICE");
	if (!envPath.isEmpty()) {
		paths << envPath;
	}
	const QString dir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_WIN
	paths << QDir(dir).filePath(QStringLiteral("WebService.exe"));
	paths << QDir(dir).filePath(QStringLiteral("polyform_server.exe"));
#else
	paths << QDir(dir).filePath(QStringLiteral("WebService"));
	paths << QDir(dir).filePath(QStringLiteral("polyform_server"));
#endif
	return paths;
}

} // namespace

WebServiceRemotePlay::WebServiceRemotePlay(std::shared_ptr<RBX::DataModel> model) : dataModel(std::move(model))
{
	process.setProcessChannelMode(QProcess::MergedChannels);
}

WebServiceRemotePlay::~WebServiceRemotePlay()
{
	stop();
}

QString WebServiceRemotePlay::executablePath()
{
	for (const QString& path : candidatePaths()) {
		if (QFileInfo(path).isExecutable()) {
			return path;
		}
	}
	return {};
}

bool WebServiceRemotePlay::available()
{
	return !executablePath().isEmpty();
}

std::string WebServiceRemotePlay::httpRequest(
	const char* method, const std::string& path, const std::string& body, long timeoutMs
)
{
	curlInitOnce();
	std::unique_ptr<CURL, CurlDeleter> curl(curl_easy_init());
	if (!curl) {
		throw std::runtime_error("curl_easy_init failed");
	}
	const std::string url = baseUrl + path;
	std::string response;
	curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, writeBody);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
	curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, timeoutMs);
	curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
	if (std::string(method) == "POST") {
		curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
		curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.data());
		curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
	}
	else if (std::string(method) == "DELETE") {
		curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, "DELETE");
	}
	struct curl_slist* headers = nullptr;
	headers = curl_slist_append(headers, "Content-Type: application/json");
	curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers);

	const CURLcode result = curl_easy_perform(curl.get());
	curl_slist_free_all(headers);
	if (result != CURLE_OK) {
		throw std::runtime_error(std::string("WebService request failed: ") + curl_easy_strerror(result));
	}
	long httpCode = 0;
	curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &httpCode);
	if (httpCode < 200 || httpCode >= 300) {
		throw std::runtime_error("WebService HTTP " + std::to_string(httpCode) + ": " + response);
	}
	return response;
}

bool WebServiceRemotePlay::start(const std::string& xml)
{
	if (activeFlag.load()) {
		return true;
	}
	const QString exe = executablePath();
	if (exe.isEmpty()) {
		return false;
	}

	// Pick a free loopback port, then hand it to the child process.
	quint16 port = 0;
	{
#ifdef _WIN32
		SOCKET probe = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
		int probe = ::socket(AF_INET, SOCK_STREAM, 0);
#endif
		if (probe < 0) {
			return false;
		}
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = 0;
		if (::bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
#ifdef _WIN32
			::closesocket(probe);
#else
			::close(probe);
#endif
			return false;
		}
		socklen_t len = sizeof(addr);
		if (::getsockname(probe, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
#ifdef _WIN32
			::closesocket(probe);
#else
			::close(probe);
#endif
			return false;
		}
		port = ntohs(addr.sin_port);
#ifdef _WIN32
		::closesocket(probe);
#else
		::close(probe);
#endif
		if (port == 0) {
			return false;
		}
	}
	baseUrl = "http://127.0.0.1:" + std::to_string(port);

	QStringList args{
		QStringLiteral("--host"), QStringLiteral("127.0.0.1"), QStringLiteral("--port"), QString::number(port)
	};
	const QString contentDir = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("content"));
	if (QFileInfo(contentDir).isDir()) {
		args << QStringLiteral("--content") << contentDir;
	}
	process.start(exe, args);
	if (!process.waitForStarted(5000)) {
		RBX::StandardOut::singleton()->print(
			RBX::MESSAGE_WARNING, "WebService: failed to start %s", exe.toUtf8().constData()
		);
		return false;
	}

	// Wait for readiness.
	bool ready = false;
	for (int i = 0; i < 100 && !ready && !stoppedFlag.load(); ++i) {
		if (process.state() != QProcess::Running) {
			break;
		}
		try {
			httpRequest("GET", "/api/status", "", 250);
			ready = true;
		}
		catch (...) {
			QThread::msleep(50);
		}
	}
	if (!ready) {
		RBX::StandardOut::singleton()->print(RBX::MESSAGE_WARNING, "WebService: not ready on %s", baseUrl.c_str());
		stop();
		return false;
	}

	try {
		const std::string jobPath = "/api/jobs/" + jobId.toStdString();
		httpRequest("POST", jobPath, "{\"script\":\"\",\"timeout\":3600}", 5000);
		QJsonObject loadBody{{QStringLiteral("xml"), QString::fromStdString(xml)}};
		httpRequest(
			"POST", jobPath + "/load", QJsonDocument(loadBody).toJson(QJsonDocument::Compact).toStdString(), 60000
		);
	}
	catch (const std::exception& error) {
		RBX::StandardOut::singleton()->print(RBX::MESSAGE_WARNING, "WebService: %s", error.what());
		stop();
		return false;
	}

	{
		RBX::DataModel::Lock lock(dataModel);
		buildIndexLocked();
	}
	stoppedFlag.store(false);
	pausedFlag.store(false);
	activeFlag.store(true);
	RBX::StandardOut::singleton()->print(
		RBX::MESSAGE_INFO, "WebService: remote play loaded place on %s", baseUrl.c_str()
	);
	return true;
}

void WebServiceRemotePlay::stop()
{
	if (!activeFlag.exchange(false) && process.state() == QProcess::NotRunning) {
		stoppedFlag.store(true);
		return;
	}
	stoppedFlag.store(true);
	try {
		httpRequest("DELETE", "/api/jobs/" + jobId.toStdString(), "", 1000);
	}
	catch (...) {
	}
	if (process.state() == QProcess::Running) {
		process.terminate();
		if (!process.waitForFinished(3000)) {
			process.kill();
			process.waitForFinished(1000);
		}
	}
}

void WebServiceRemotePlay::buildIndexLocked()
{
	indexByPath.clear();
	partsByPath.clear();
	if (!dataModel) {
		return;
	}
	std::function<void(RBX::Instance*)> visit = [this, &visit](RBX::Instance* instance) {
		indexByPath[pathOf(instance)] = instance;
		if (auto* part = dynamic_cast<RBX::PartInstance*>(instance)) {
			partsByPath[pathOf(instance)] = part;
		}
		for (unsigned int i = 0; i < instance->numChildren(); ++i) {
			visit(instance->getChild(i));
		}
	};
	for (unsigned int i = 0; i < dataModel->numChildren(); ++i) {
		visit(dataModel->getChild(i));
	}

	// The character is client-authoritative: anchor every other part
	// locally so the local DataModel::step (taken each remote tick for
	// the character) only integrates the character, while world parts
	// act as static colliders at their last server snapshot position.
	std::set<QString> characterPaths;
	if (RBX::ModelInstance* character = RBX::Network::Players::findLocalCharacter(dataModel.get())) {
		character->visitDescendents([&](const std::shared_ptr<RBX::Instance>& instance) {
			if (dynamic_cast<RBX::PartInstance*>(instance.get())) {
				characterPaths.insert(pathOf(instance.get()));
			}
		});
	}
	for (const auto& entry : partsByPath) {
		if (!characterPaths.count(entry.first)) {
			entry.second->setAnchored(true);
		}
	}
}

void WebServiceRemotePlay::remoteStep(float dt)
{
	if (stoppedFlag.load()) {
		return;
	}
	if (!pausedFlag.load() && activeFlag.load()) {
		try {
			const std::string jobPath = "/api/jobs/" + jobId.toStdString();
			QJsonObject stepBody{{QStringLiteral("dt"), static_cast<double>(dt)}};
			// Stream the client-authoritative character to the server
			// (its copy is anchored there): the server collides world
			// physics against these transforms, then steps itself.
			std::set<QString> characterPaths;
			{
				RBX::DataModel::Lock lock(dataModel);
				if (RBX::ModelInstance* character = RBX::Network::Players::findLocalCharacter(dataModel.get())) {
					QJsonArray parts;
					character->visitDescendents([&](const std::shared_ptr<RBX::Instance>& instance) {
						auto* part = dynamic_cast<RBX::PartInstance*>(instance.get());
						if (!part) {
							return;
						}
						const QString path = pathOf(part);
						characterPaths.insert(path);
						const G3D::CoordinateFrame& cf = part->getCoordinateFrame();
						parts.append(
							QJsonObject{
								{QStringLiteral("path"), path},
								{QStringLiteral("cf"),
								 QJsonArray{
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
								 }}
							}
						);
					});
					stepBody[QStringLiteral("parts")] = parts;
				}
			}
			httpRequest(
				"POST", jobPath + "/step", QJsonDocument(stepBody).toJson(QJsonDocument::Compact).toStdString(), 2000
			);
			const std::string snapshot = httpRequest("GET", jobPath + "/snapshot", "", 2000);
			if (!stoppedFlag.load()) {
				RBX::DataModel::Lock lock(dataModel);
				if (!stoppedFlag.load()) {
					// Recompute the character set under this lock: the
					// snapshot must never overwrite client-owned parts.
					characterPaths.clear();
					if (RBX::ModelInstance* character = RBX::Network::Players::findLocalCharacter(dataModel.get())) {
						character->visitDescendents([&](const std::shared_ptr<RBX::Instance>& instance) {
							if (dynamic_cast<RBX::PartInstance*>(instance.get())) {
								characterPaths.insert(pathOf(instance.get()));
							}
						});
					}
					applySnapshotLocked(QByteArray::fromStdString(snapshot), characterPaths);
					// Step locally for the character only: world parts
					// are anchored (static colliders at snapshot
					// positions), scripts are disabled, so this runs
					// Humanoid physics + input with no round-trip lag
					// and raises the usual Stepped/Heartbeat services.
					dataModel->step(dt);
				}
				return;
			}
		}
		catch (const std::exception& error) {
			if (!warnedOnce) {
				warnedOnce = true;
				RBX::StandardOut::singleton()->print(RBX::MESSAGE_WARNING, "WebService remote step: %s", error.what());
			}
		}
	}
	// Paused or transport failure: keep local camera/UI heartbeat alive
	// without stepping the local world or the server.
	RBX::DataModel::Lock lock(dataModel);
	dataModel->heartbeatServices(dt);
}

void WebServiceRemotePlay::applySnapshotLocked(const QByteArray& json, const std::set<QString>& skipPaths)
{
	const QJsonDocument doc = QJsonDocument::fromJson(json);
	if (doc.isNull()) {
		return;
	}
	const QJsonArray parts = doc.object().value(QStringLiteral("parts")).toArray();
	for (const QJsonValue& value : parts) {
		const QJsonObject entry = value.toObject();
		const QString path = entry.value(QStringLiteral("path")).toString();
		if (path.isEmpty() || skipPaths.count(path)) {
			continue;
		}
		RBX::PartInstance* part = nullptr;
		auto found = partsByPath.find(path);
		if (found != partsByPath.end()) {
			part = found->second;
		}
		else {
			// Script-created part on the server: create it locally under
			// its (known) parent so it becomes visible and simulated
			// transforms apply from the next tick on.
			if (entry.value(QStringLiteral("class")).toString() != QStringLiteral("Part")) {
				continue;
			}
			const QString parentPath = entry.value(QStringLiteral("parentPath")).toString();
			auto parentIt = indexByPath.find(parentPath);
			if (parentIt == indexByPath.end()) {
				continue;
			}
			std::shared_ptr<RBX::Instance> created = RBX::Instance::create(RBX::Name::lookup("Part"));
			part = dynamic_cast<RBX::PartInstance*>(created.get());
			if (!part) {
				continue;
			}
			created->setParent(parentIt->second);
			part->setName(entry.value(QStringLiteral("name")).toString().toStdString());
			const QJsonArray size = entry.value(QStringLiteral("size")).toArray();
			if (size.size() == 3) {
				part->setPartSizeXml(
					G3D::Vector3(
						static_cast<float>(size[0].toDouble()),
						static_cast<float>(size[1].toDouble()),
						static_cast<float>(size[2].toDouble())
					)
				);
			}
			const QJsonArray color = entry.value(QStringLiteral("color")).toArray();
			if (color.size() == 3) {
				part->setColor3(
					G3D::Color3(
						static_cast<float>(color[0].toDouble()),
						static_cast<float>(color[1].toDouble()),
						static_cast<float>(color[2].toDouble())
					)
				);
			}
			// Server-spawned parts are server-simulated: keep them
			// anchored locally (snapshot transforms drive them).
			part->setAnchored(true);
			indexByPath[path] = part;
			partsByPath[path] = part;
		}

		const QJsonArray cf = entry.value(QStringLiteral("cf")).toArray();
		if (cf.size() != 12) {
			continue;
		}
		auto num = [&cf](int i) { return static_cast<float>(cf[i].toDouble()); };
		G3D::CoordinateFrame frame(
			G3D::Matrix3(num(3), num(4), num(5), num(6), num(7), num(8), num(9), num(10), num(11)),
			G3D::Vector3(num(0), num(1), num(2))
		);
		part->setCoordinateFrame(frame);
	}
}
