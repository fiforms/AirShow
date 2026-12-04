#pragma once
#include "protocol/ProtocolHandler.h"

#include <QHostAddress>
#include <QObject>
#include <QString>
#include <QTimer>

#include <atomic>
#include <cstdint>

namespace airshow {

class ConnectionBridge;
class AppSettings;

// Network video stream receiver: shows an SRT stream the way the other protocols
// show a mirrored screen. It either listens for a sender to connect (OBS, ffmpeg,
// a hardware encoder) or connects out to a stream server, as configured in the
// [stream] settings. MediaPipeline does the receiving and decoding (MPEG-TS over
// SRT, any codec decodebin handles) and SRT's own AES encryption.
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
class StreamHandler : public QObject, public ProtocolHandler {
    Q_OBJECT
public:
    struct Config {
        int     listenPort = 0;      // >0: listen on this UDP port
        QString url;                 // else: "srt://host:port" to connect to
        QString passphrase;
        int     keyLength = 16;
        QString streamId;
        int     latencyMs = 200;
        bool enabled() const { return listenPort > 0 || !url.isEmpty(); }
    };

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

    // Whether a listener takes a sender at this address (see class comment)
    static bool allowSender(const QHostAddress& address, bool hasPassphrase);

    // ProtocolHandler. start() succeeds without listening if the receiver is
    // disabled in the settings; isRunning() tells them apart.
    bool        start() override;
    void        stop() override;
    std::string name() const override { return "srt"; }
    bool        isRunning() const override { return m_running; }
    void        setMediaPipeline(MediaPipeline* pipeline) override { m_pipeline = pipeline; }

private:
    void beginSession();
    void endSession(const QString& why);
    void onPeerConnected(const QString& address);
    void onFirstFrame();
    bool otherProtocolActive() const;

    ConnectionBridge* m_bridge   = nullptr;
    MediaPipeline*    m_pipeline = nullptr;
    Config            m_config;
    bool              m_running  = false;
    bool              m_connected = false;   // we are showing a stream on the HUD
    QString           m_peer;                // sender address, once known
    QTimer            m_restartTimer;
    int               m_listenerRestartMs = 1000;
    int               m_callerRestartMs   = 5000;
    uint64_t          m_generation = 0;      // drops events of an earlier session
    std::atomic<bool> m_otherActive{false};  // read on SRT threads
};

} // namespace airshow
