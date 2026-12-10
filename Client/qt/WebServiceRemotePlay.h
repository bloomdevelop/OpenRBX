#ifndef WEBSERVICEREMOTEPLAY_H
#define WEBSERVICEREMOTEPLAY_H

// Studio remote play: Play delegates physics + scripts to the Zig
// WebService process (WebService/polyform_server + libpfws_engine).
//
// The controller spawns the WebService next to the Studio executable,
// loads the serialized place into a job environment, then drives it at
// 30 Hz through pfws_env_load_place / pfws_env_step / pfws_env_snapshot
// (see WebService/include/polyform_webservice.h). Each tick the returned
// part transforms are applied to the local DataModel so the existing
// renderer displays the server simulation. The character is the one
// exception: it is simulated locally (see below). Local scripts are
// disabled/closed for the session, so the WebService DataModel is the
// only script/world simulation.
//
// Known limits (v1):
//  - Snapshot replication covers PartInstance transforms/size/color/
//    anchored and creation of unknown Parts parented under known
//    instances. Property/instance deletions and non-Part classes
//    created by scripts on the server are not replicated back.
//  - The character is client-authoritative (no input lag): Studio
//    simulates it locally (Humanoid physics vs. snapshot-anchored
//    world colliders) and streams its part transforms to the server,
//    whose character copy is anchored. World parts and all scripts
//    run only on the server.

#include <QProcess>

#include <atomic>
#include <map>
#include <QString>
#include <memory>
#include <set>
#include <string>

namespace RBX {
class DataModel;
class Instance;
class PartInstance;
} // namespace RBX

class WebServiceRemotePlay
{
public:
	explicit WebServiceRemotePlay(std::shared_ptr<RBX::DataModel> dataModel);
	~WebServiceRemotePlay();

	WebServiceRemotePlay(const WebServiceRemotePlay&) = delete;
	WebServiceRemotePlay& operator=(const WebServiceRemotePlay&) = delete;

	/// Path of the WebService executable next to Studio (or
	/// $OPENRBX_WEBSERVICE), empty when not found.
	static QString executablePath();
	static bool available();

	/// Spawn the WebService, open the studio-play job and load `xml`
	/// (Roblox place XML). Returns false on any failure; the caller
	/// falls back to local play.
	bool start(const std::string& xml);
	/// Stop stepping and shut the WebService process down. Idempotent.
	void stop();

	bool active() const { return activeFlag.load(); }
	void setPaused(bool paused) { pausedFlag.store(paused); }
	bool paused() const { return pausedFlag.load(); }

	/// RunService step callback target. Called on the RunService thread
	/// without the DataModel lock: HTTP step+snapshot, then apply under
	/// the DataModel lock and raise local heartbeat services.
	void remoteStep(float dt);

private:
	std::string httpRequest(const char* method, const std::string& path, const std::string& body, long timeoutMs);
	void buildIndexLocked();
	void applySnapshotLocked(const QByteArray& json, const std::set<QString>& skipPaths);

	std::shared_ptr<RBX::DataModel> dataModel;
	QProcess process;
	std::string baseUrl;
	QString jobId = QStringLiteral("studio-play");
	std::atomic<bool> activeFlag{false};
	std::atomic<bool> pausedFlag{false};
	std::atomic<bool> stoppedFlag{false};
	bool warnedOnce = false;

	// Full name path -> local instance (see pathOf in the .cpp).
	// Guarded by the DataModel lock at use sites
	// (buildIndexLocked/applySnapshotLocked require it held).
	std::map<QString, RBX::Instance*> indexByPath;
	std::map<QString, RBX::PartInstance*> partsByPath;
};

#endif // WEBSERVICEREMOTEPLAY_H
