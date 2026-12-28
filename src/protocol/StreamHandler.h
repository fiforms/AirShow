#pragma once
#include "protocol/ProtocolHandler.h"

#include <QHostAddress>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <cstdint>
#include <memory>

namespace airshow {

class ConnectionBridge;
class SessionArbiter;
class AppSettings;
class RistReceiver;
class SecurityManager;

// Network video stream receiver: shows an SRT or RIST stream the way the other
// protocols show a mirrored screen. It either listens for a sender to connect (OBS,
// ffmpeg, a hardware encoder) or connects out to a stream server, as configured in
// the [stream] settings. The stream is MPEG-TS, any codec decodebin handles.
// SRT: MediaPipeline's srtsrc does the receiving, with SRT's AES encryption.
// RIST: RistReceiver (librist) receives and decrypts (pre-shared-key AES) and
// pushes the bytes into MediaPipeline's decoder. RIST needs a build with librist.
//
// One stream at a time, and none while another protocol is mirroring. When the
// stream drops the receiver starts over: a listener waits for the next sender, a
// caller tries again every few seconds.
//
// Access control: SRT has no pairing, so a listener without a passphrase only
// takes senders on the local network, and with a passphrase takes any (the
// passphrase is the credential; this is how WAN contribution links work). If a
// stream id is configured, senders must present it. Enabling the receiver in the
// settings is the user's consent, so there is no approval prompt.
// A RIST multicast listener is the exception: anyone who can send to the group could
// reach the screen, so each sender must be in ristMulticastSources or be approved at
// a prompt (which appears even if requireApproval is off, and is not remembered).
class StreamHandler : public QObject, public ProtocolHandler {
    Q_OBJECT
public:
    enum class Protocol { None, Srt, Rist };

    struct Config {
        // SRT
        int     srtListenPort = 0;   // >0: listen on this UDP port
        QString srtUrl;              // else: "srt://host:port" to connect to
        QString srtPassphrase;
        int     srtKeyLength = 16;
        QString srtStreamId;
        int     srtLatencyMs = 100;
        // RIST (used only if no SRT source is configured)
        int     ristListenPort = 0;
        QString ristUrl;             // "rist://host:port"
        QString ristProfile = QStringLiteral("main");   // "main" or "simple"
        QString ristSecret;
        int     ristAesType = 128;
        int     ristLatencyMs = 300;
        // Multicast listener (needs ristListenPort): join this group. A sender is let in
        // only if its address is in ristMulticastSources (no prompt), else the user is
        // asked, always, whatever the requireApproval setting says.
        QString     ristMulticastGroup;
        QString     ristMulticastInterface;
        QStringList ristMulticastSources;   // addresses or CIDR ranges

        Protocol protocol() const {
            if (srtListenPort > 0 || !srtUrl.isEmpty()) return Protocol::Srt;
            if (ristListenPort > 0 || !ristUrl.isEmpty()) return Protocol::Rist;
            return Protocol::None;
        }
        bool enabled() const { return protocol() != Protocol::None; }
    };

    // HUD protocol label for a stream protocol ("SRT", "RIST")
    static QString label(Protocol protocol);

    explicit StreamHandler(ConnectionBridge* connectionBridge, QObject* parent = nullptr);
    ~StreamHandler() override;

    // Config from the [stream] settings
    static Config configFrom(const AppSettings& settings);

    void setConfig(const Config& config) { m_config = config; }
    // How long to wait before starting over after the stream drops
    void setRestartDelays(int listenerMs, int callerMs) {
        m_listenerRestartMs = listenerMs;
        m_callerRestartMs   = callerMs;
    }

    // Error text if the config can't be used ("" = fine, including "disabled")
    static QString validate(const Config& config);

    // Whether this build can receive RIST (built with librist)
    static bool ristAvailable();

    // Whether a listener takes a sender at this address (see class comment)
    static bool allowSender(const QHostAddress& address, bool hasPassphrase);

    // Whether address is listed in sources (addresses or CIDR ranges)
    static bool matchesSource(const QHostAddress& address, const QStringList& sources);
    // Error text if text isn't an address or CIDR range ("" = fine)
    static bool validSource(const QString& text);

    // For the approval prompt a multicast sender gets when no source list is set
    void setSecurityManager(SecurityManager* sm) { m_security = sm; }

    // ProtocolHandler. start() succeeds without listening if the receiver is
    // disabled in the settings; isRunning() tells them apart.
    bool        start() override;
    void        stop() override;
    // Drops the current stream, then waits for a sender (or calls it) again
    void        endSession() override;
    std::string name() const override { return "stream"; }
    bool        shows(const std::string& protocol) const override {
        return protocol == "srt" || protocol == "rist";   // label(), lowercase
    }
    bool        isRunning() const override { return m_running; }
    void        setMediaPipeline(MediaPipeline* pipeline) override { m_pipeline = pipeline; }
    // Session arbitration (one screen). Optional; call before start().
    void        setArbiter(SessionArbiter* arbiter);

private:
    void beginSession();
    void endSession(const QString& why);
    void onPeerConnected(const QString& address);
    void onFirstFrame();
    bool otherProtocolActive() const;
    void stopSources();

    ConnectionBridge* m_bridge   = nullptr;
    SessionArbiter*   m_arbiter  = nullptr;
    SecurityManager*  m_security = nullptr;
    void releaseScreen();
    MediaPipeline*    m_pipeline = nullptr;
    Config            m_config;
    bool              m_running  = false;
    bool              m_connected = false;   // we are showing a stream on the HUD
    Protocol          m_protocol = Protocol::None;   // of the current session
    QString           m_peer;                // sender address, once known
    QTimer            m_restartTimer;
    QTimer            m_stallTimer;          // RIST: the picture stopped arriving
    QTimer            m_noStreamTimer;       // RIST caller: gave up waiting for data
    std::unique_ptr<RistReceiver> m_rist;
    int               m_listenerRestartMs = 1000;
    int               m_callerRestartMs   = 5000;
    uint64_t          m_generation = 0;      // drops events of an earlier session
    std::atomic<bool> m_otherActive{false};  // read on SRT threads
};

} // namespace airshow
