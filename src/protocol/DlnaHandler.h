#pragma once
#include "protocol/ProtocolHandler.h"
#include <QObject>
#include <string>
#include <mutex>
#include <chrono>
#include <atomic>
#include <map>
#include <set>
#include <QString>

// gint64 forward: include gst types via glib primitives to avoid full GStreamer pull in header
#include <glib.h>

class QTimer;

namespace airshow {

class MediaPipeline;
class ConnectionBridge;
class SecurityManager;
class SessionArbiter;

// DLNA Digital Media Renderer handler (D-01).
// Implements ProtocolHandler and handles SOAP action dispatch for:
//   - AVTransport:1 (SetAVTransportURI, Play, Stop, Pause, Seek, GetTransportInfo, etc.)
//   - RenderingControl:1 (SetVolume, GetVolume, SetMute, GetMute)
//   - ConnectionManager:1 (GetProtocolInfo)
//
// Threading: libupnp invokes handleSoapAction() from its own thread pool.
// All GStreamer state changes and Qt signal emissions are marshalled via
// QMetaObject::invokeMethod(..., Qt::QueuedConnection) — never called directly
// from the libupnp callback (Pattern 6 from RESEARCH.md).
class DlnaHandler : public QObject, public ProtocolHandler {
    Q_OBJECT
public:
    explicit DlnaHandler(ConnectionBridge* connectionBridge);
    ~DlnaHandler() override;

    // ProtocolHandler interface
    bool start() override;
    void stop() override;
    void endSession() override;
    std::string name() const override { return "dlna"; }
    bool isRunning() const override { return m_running; }
    void setMediaPipeline(MediaPipeline* pipeline) override;

    // Security integration (Phase 7 Plan 02). Call before start().
    // SecurityManager is optional — if null, all SOAP actions are passed through (backward compatible).
    void setSecurityManager(SecurityManager* sm);
    // Session arbitration (one screen). Optional; call before start().
    void setArbiter(SessionArbiter* arbiter);

    // Called by UpnpAdvertiser::upnpCallback trampoline (D-02).
    // event is cast to const UpnpActionRequest* internally.
    int handleSoapAction(const void* event);

    // How a SOAP action is treated by the approval policy.
    enum class ActionKind {
        Read,     // Get*/List*: answered for any LAN device, changes nothing
        Start,    // SetAVTransportURI: begins a cast, needs the user's approval
        Control   // Play/Pause/Stop/Seek/volume: only from the approved device
    };
    static ActionKind classifyAction(const std::string& actionName);

    // Approval policy for one SOAP action from peerIp. A device is asked once, when
    // it starts a cast; the approval is kept in memory for the rest of the program's
    // run and is never written to the trusted list (an IP address isn't a device
    // identity, so it must not outlive the run). It is dropped when the handler
    // stops. Control actions are accepted only from approved IPs.
    // `detail` (e.g. the media host) is shown in the prompt. Blocks while prompting.
    bool authorizeAction(ActionKind kind, const QString& peerIp, const QString& detail = {});

    // Exposed for testing: parse "H:MM:SS" or "H+:MM:SS" to GStreamer nanoseconds
    static gint64 parseTimeString(const std::string& t);
    // Exposed for testing: format nanoseconds to "H:MM:SS"
    static std::string formatGstTime(gint64 ns);

private:
    // Per-action handlers — each populates result IXML_Document
    int onSetAVTransportURI(const void* req, void** result);
    int onPlay(const void* req, void** result);
    int onStop(const void* req, void** result);
    int onPause(const void* req, void** result);
    int onSeek(const void* req, void** result);
    int onGetTransportInfo(const void* req, void** result);
    int onGetPositionInfo(const void* req, void** result);
    int onGetMediaInfo(const void* req, void** result);
    int onSetVolume(const void* req, void** result);
    int onGetVolume(const void* req, void** result);
    int onSetMute(const void* req, void** result);
    int onGetMute(const void* req, void** result);
    int onGetProtocolInfo(const void* req, void** result);

    enum class TransportState { STOPPED, PLAYING, PAUSED, TRANSITIONING };
    const char* transportStateString() const;

    MediaPipeline*    m_pipeline         = nullptr;
    ConnectionBridge* m_connectionBridge = nullptr;
    SecurityManager*  m_securityManager  = nullptr;
    SessionArbiter*   m_arbiter          = nullptr;
    QString           m_controllerIp;       // of the last SetAVTransportURI (m_sessionMutex)
    void endForReplacement();               // main thread: another session took the screen
    void screenReleased();                  // main thread: our playback is over
    bool              m_running          = false;
    TransportState    m_transportState   = TransportState::STOPPED;
    std::string       m_currentUri;
    std::string       m_currentMetadata;
    std::mutex        m_stateMutex;

    // Playback position/duration (ns, -1 = unknown). Refreshed on the main thread
    // while playing; SOAP threads read these instead of touching the pipeline,
    // which the main thread may rebuild at any time.
    std::atomic<gint64> m_positionNs{-1};
    std::atomic<gint64> m_durationNs{-1};
    QTimer*             m_progressTimer = nullptr;
    void refreshProgress();                 // main thread
    // Request trace: counts per action since the last summary line (m_sessionMutex)
    std::map<std::string, int> m_actionCounts;
    std::chrono::steady_clock::time_point m_lastActionSummary;
    std::string m_lastPositionReply;        // "pos / dur" last sent (m_stateMutex)

    // IPs approved during this run (see authorizeAction)
    std::mutex        m_sessionMutex;
    std::set<QString> m_approvedIps;
};

} // namespace airshow
