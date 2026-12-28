#include "protocol/StreamHandler.h"
#include "pipeline/MediaPipeline.h"
#include "protocol/RistReceiver.h"
#include "security/SecurityManager.h"
#include "settings/AppSettings.h"
#include "ui/ConnectionBridge.h"
#include "protocol/SessionArbiter.h"

#include <QMetaObject>
#include <QPointer>
#include <QUrl>

#include <gst/gst.h>

#include <algorithm>

namespace airshow {

namespace {
// "scheme://host:port" -> host, port; false if it isn't that
bool parseUrl(const QString& text, const QString& scheme, QString& host, int& port) {
    const QUrl url(text, QUrl::StrictMode);
    if (!url.isValid() || url.scheme() != scheme || url.host().isEmpty() || url.port() <= 0) {
        return false;
    }
    host = url.host();
    port = url.port();
    return true;
}

// How long a RIST caller waits for the first picture before trying again
constexpr int kNoStreamTimeoutMs = 15000;
} // namespace

QString StreamHandler::label(Protocol protocol) {
    return protocol == Protocol::Rist ? QStringLiteral("RIST") : QStringLiteral("SRT");
}

StreamHandler::StreamHandler(ConnectionBridge* connectionBridge, QObject* parent)
    : QObject(parent), m_bridge(connectionBridge) {
    m_restartTimer.setSingleShot(true);
    connect(&m_restartTimer, &QTimer::timeout, this, [this] {
        if (m_running) beginSession();
    });
    // librist reports a vanished sender only after several seconds, leaving the last
    // picture frozen on screen: also end the session when data stops arriving for
    // longer than the recovery window can explain.
    m_stallTimer.setInterval(500);
    connect(&m_stallTimer, &QTimer::timeout, this, [this] {
        if (!m_running || !m_connected || !m_rist) return;
        const int64_t quietMs = m_rist->msSinceData();
        if (quietMs >= 0 && quietMs > std::max(1500, m_config.ristLatencyMs + 1000)) {
            endSession(QStringLiteral("no data for %1 ms").arg(quietMs));
        }
    });
    m_noStreamTimer.setSingleShot(true);
    connect(&m_noStreamTimer, &QTimer::timeout, this, [this] {
        if (m_running && !m_connected) endSession(QStringLiteral("no stream received"));
    });
    // Track other protocols' sessions: we neither start over theirs nor take the screen
    if (m_bridge) {
        connect(m_bridge, &ConnectionBridge::connectedChanged, this, [this](bool) {
            m_otherActive = otherProtocolActive();
        });
    }
}

StreamHandler::~StreamHandler() {
    stop();
}

StreamHandler::Config StreamHandler::configFrom(const AppSettings& settings) {
    Config c;
    c.srtListenPort = settings.srtListenPort();
    c.srtUrl        = settings.srtUrl();
    c.srtPassphrase = settings.srtPassphrase();
    c.srtKeyLength  = settings.srtKeyLength();
    c.srtStreamId   = settings.srtStreamId();
    c.srtLatencyMs  = settings.srtLatency();
    c.ristListenPort = settings.ristListenPort();
    c.ristUrl        = settings.ristUrl();
    c.ristProfile    = settings.ristProfile();
    c.ristSecret     = settings.ristSecret();
    c.ristAesType    = settings.ristAesType();
    c.ristLatencyMs  = settings.ristLatency();
    c.ristMulticastGroup     = settings.ristMulticastGroup();
    c.ristMulticastInterface = settings.ristMulticastInterface();
    c.ristMulticastSources   = settings.ristMulticastSources();
    return c;
}

bool StreamHandler::ristAvailable() {
    return RistReceiver::available();
}

QString StreamHandler::validate(const Config& c) {
    switch (c.protocol()) {
    case Protocol::None:
        return {};
    case Protocol::Srt: {
        if (c.srtListenPort > 65535) return QStringLiteral("srtListenPort must be 1-65535");
        if (c.srtListenPort <= 0) {
            QString host;
            int port = 0;
            if (!parseUrl(c.srtUrl, QStringLiteral("srt"), host, port)) {
                return QStringLiteral("srtUrl must look like srt://host:port");
            }
        }
        if (!c.srtPassphrase.isEmpty() &&
            (c.srtPassphrase.size() < 10 || c.srtPassphrase.size() > 79)) {
            return QStringLiteral("srtPassphrase must be 10-79 characters");
        }
        if (c.srtKeyLength != 16 && c.srtKeyLength != 24 && c.srtKeyLength != 32) {
            return QStringLiteral("srtKeyLength must be 16, 24 or 32");
        }
        if (c.srtLatencyMs < 0) return QStringLiteral("srtLatency must not be negative");
        return {};
    }
    case Protocol::Rist: {
        if (c.ristListenPort > 65535) return QStringLiteral("ristListenPort must be 1-65535");
        if (c.ristListenPort <= 0) {
            QString host;
            int port = 0;
            if (!parseUrl(c.ristUrl, QStringLiteral("rist"), host, port)) {
                return QStringLiteral("ristUrl must look like rist://host:port");
            }
        }
        if (c.ristProfile != QLatin1String("main") && c.ristProfile != QLatin1String("simple")) {
            return QStringLiteral("ristProfile must be 'main' or 'simple'");
        }
        if (c.ristProfile == QLatin1String("simple") && !c.ristSecret.isEmpty()) {
            return QStringLiteral("ristSecret needs ristProfile=main (Simple Profile has no "
                                  "encryption)");
        }
        if (!c.ristSecret.isEmpty() && (c.ristSecret.size() < 10 || c.ristSecret.size() > 78)) {
            return QStringLiteral("ristSecret must be 10-78 characters");
        }
        if (c.ristAesType != 128 && c.ristAesType != 256) {
            return QStringLiteral("ristAesType must be 128 or 256");
        }
        if (c.ristLatencyMs < 0) return QStringLiteral("ristLatency must not be negative");
        if (!c.ristMulticastGroup.isEmpty()) {
            if (c.ristListenPort <= 0) {
                return QStringLiteral("ristMulticastGroup needs ristListenPort");
            }
            if (!RistReceiver::isMulticastAddress(c.ristMulticastGroup.toStdString())) {
                return QStringLiteral("ristMulticastGroup must be an IPv4 address in "
                                      "224.0.0.0/4 or an IPv6 address in ff00::/8");
            }
        }
        for (const QString& source : c.ristMulticastSources) {
            if (!validSource(source)) {
                return QStringLiteral("ristMulticastSources: '%1' is not an address or "
                                      "CIDR range").arg(source);
            }
        }
        return {};
    }
    }
    return {};
}

bool StreamHandler::allowSender(const QHostAddress& address, bool hasPassphrase) {
    return hasPassphrase || SecurityManager::isLocalNetwork(address);
}

namespace {
// "10.0.0.5" or "10.0.0.0/24" -> subnet; false if it is neither
bool parseSource(const QString& text, QPair<QHostAddress, int>& subnet) {
    if (text.contains(QLatin1Char('/'))) {
        subnet = QHostAddress::parseSubnet(text);
        return !subnet.first.isNull() && subnet.second >= 0;
    }
    QHostAddress a;
    if (!a.setAddress(text)) return false;
    subnet = {a, a.protocol() == QAbstractSocket::IPv4Protocol ? 32 : 128};
    return true;
}
} // namespace

bool StreamHandler::validSource(const QString& text) {
    QPair<QHostAddress, int> subnet;
    return parseSource(text, subnet);
}

bool StreamHandler::matchesSource(const QHostAddress& address, const QStringList& sources) {
    QHostAddress a = address;
    // An IPv4 sender may be reported as ::ffff:a.b.c.d
    bool v4 = false;
    const quint32 ip4 = a.toIPv4Address(&v4);
    if (v4) a = QHostAddress(ip4);
    for (const QString& source : sources) {
        QPair<QHostAddress, int> subnet;
        if (parseSource(source.trimmed(), subnet) && a.isInSubnet(subnet)) return true;
    }
    return false;
}

void StreamHandler::setArbiter(SessionArbiter* arbiter) {
    m_arbiter = arbiter;
    if (!arbiter) return;
    // Another protocol took the screen: drop the stream (the arbiter has cleared
    // the indicator) and go back to waiting for a sender.
    auto replaced = [this] {
        if (m_running && m_connected) {
            m_connected = false;
            endSession(QStringLiteral("replaced by another session"));
        }
    };
    arbiter->registerProtocol(label(Protocol::Srt), replaced);
    arbiter->registerProtocol(label(Protocol::Rist), replaced);
}

void StreamHandler::releaseScreen() {
    if (!m_connected) return;
    if (m_arbiter) m_arbiter->ended(label(m_protocol));
    else if (m_bridge) m_bridge->setConnected(false);
}

bool StreamHandler::otherProtocolActive() const {
    // whenBusy=replace: a stream takes the screen instead of waiting for it
    if (m_arbiter && m_arbiter->policy() == SessionArbiter::WhenBusy::Replace) return false;
    return m_bridge && m_bridge->isConnected() &&
           m_bridge->protocol() != label(Protocol::Srt) &&
           m_bridge->protocol() != label(Protocol::Rist);
}

// ── Lifecycle ─────────────────────────────────────────────────────────────────

bool StreamHandler::start() {
    if (m_running) return true;
    if (!m_config.enabled()) {
        qDebug("StreamHandler: stream receiver not configured (see [stream] in the settings)");
        return true;
    }
    const QString error = validate(m_config);
    if (!error.isEmpty()) {
        qWarning("StreamHandler: %s — stream receiver not started", qPrintable(error));
        return false;
    }
    if (!m_pipeline) return false;
    const Protocol protocol = m_config.protocol();
    if (m_config.srtListenPort > 0 || !m_config.srtUrl.isEmpty()) {
        if (m_config.ristListenPort > 0 || !m_config.ristUrl.isEmpty()) {
            qWarning("StreamHandler: SRT and RIST are both configured — using SRT");
        }
    }
    if (protocol == Protocol::Srt) {
        if (!gst_registry_check_feature_version(gst_registry_get(), "srtsrc", 1, 0, 0)) {
            qWarning("StreamHandler: GStreamer plugin 'srt' not found — SRT receiver not started. "
                     "Install: gstreamer1.0-plugins-bad");
            return false;
        }
        if (m_config.srtListenPort > 0 && m_config.srtPassphrase.isEmpty()) {
            qWarning("StreamHandler: SRT listener has no passphrase: the stream is unencrypted "
                     "and only senders on the local network are accepted "
                     "(set stream/srtPassphrase)");
        }
    } else {
        if (!RistReceiver::available()) {
            qWarning("StreamHandler: this build has no RIST support (librist was not found "
                     "when it was built) — RIST receiver not started");
            return false;
        }
        if (!m_config.ristMulticastGroup.isEmpty() && m_config.ristMulticastSources.isEmpty()) {
            qInfo("StreamHandler: RIST multicast has no ristMulticastSources: each sender "
                  "will be asked about at a prompt");
        }
        if (m_config.ristListenPort > 0 && m_config.ristSecret.isEmpty() &&
            m_config.ristMulticastGroup.isEmpty()) {
            qWarning("StreamHandler: RIST listener has no secret: the stream is unencrypted "
                     "and only senders on the local network are accepted "
                     "(set stream/ristSecret)");
        }
    }
    m_running = true;
    beginSession();
    return true;
}

void StreamHandler::stopSources() {
    // librist first: its threads push into the pipeline
    if (m_rist) m_rist->stop();
    m_rist.reset();
    if (m_pipeline) m_pipeline->stopStream();
}

void StreamHandler::stop() {
    if (!m_running) return;
    m_running = false;
    m_restartTimer.stop();
    m_noStreamTimer.stop();
    m_stallTimer.stop();
    ++m_generation;
    stopSources();
    releaseScreen();
    m_connected = false;
    qDebug("StreamHandler: stopped");
}

void StreamHandler::beginSession() {
    if (!m_pipeline) return;
    const Protocol protocol = m_config.protocol();
    const bool listening = protocol == Protocol::Srt ? m_config.srtListenPort > 0
                                                     : m_config.ristListenPort > 0;
    // The screen belongs to whoever is mirroring; look again later
    if (otherProtocolActive()) {
        m_restartTimer.start(m_listenerRestartMs);
        return;
    }
    const quint64 generation = ++m_generation;
    m_peer.clear();
    m_protocol = protocol;

    // Events come from GStreamer/librist threads: handle them on this one
    QPointer<StreamHandler> self(this);
    auto post = [self, generation](MediaPipeline::StreamEvent event, const std::string& detail) {
        if (!self) return;
        const QString text = QString::fromStdString(detail);
        QMetaObject::invokeMethod(self.data(), [self, generation, event, text] {
            if (!self || self->m_generation != generation || !self->m_running) return;
            switch (event) {
            case MediaPipeline::StreamEvent::PeerConnected: self->onPeerConnected(text); break;
            case MediaPipeline::StreamEvent::FirstFrame:    self->onFirstFrame();        break;
            case MediaPipeline::StreamEvent::Ended:         self->endSession(text);      break;
            case MediaPipeline::StreamEvent::Failed:        self->endSession(text);      break;
            }
        }, Qt::QueuedConnection);
    };

    MediaPipeline::StreamSourceConfig src;
    if (protocol == Protocol::Srt) {
        src.passphrase = m_config.srtPassphrase.toStdString();
        src.keyLength  = m_config.srtKeyLength;
        src.latencyMs  = m_config.srtLatencyMs;
        if (m_config.srtListenPort > 0) {
            src.mode = MediaPipeline::StreamSourceConfig::Mode::Listener;
            src.port = m_config.srtListenPort;
            const bool hasPassphrase = !m_config.srtPassphrase.isEmpty();
            const QString requiredId = m_config.srtStreamId;
            // Runs on an SRT thread: only reads immutable values and the atomic.
            // The stream id is checked here, as the receiver must know it to accept.
            src.acceptCaller = [this, hasPassphrase, requiredId](const std::string& address,
                                                                  const std::string& streamId) {
                if (m_otherActive) return false;
                if (!requiredId.isEmpty() && QString::fromStdString(streamId) != requiredId) {
                    return false;
                }
                return allowSender(QHostAddress(QString::fromStdString(address)), hasPassphrase);
            };
        } else {
            QString host;
            int port = 0;
            parseUrl(m_config.srtUrl, QStringLiteral("srt"), host, port);  // validated in start()
            src.mode = MediaPipeline::StreamSourceConfig::Mode::Caller;
            src.host = host.toStdString();
            src.port = port;
            src.streamId = m_config.srtStreamId.toStdString();
            m_peer = host;
        }
        m_pipeline->setStreamEventCallback(post);
    } else {
        src.mode = MediaPipeline::StreamSourceConfig::Mode::Push;
        m_pipeline->setStreamEventCallback(post);
    }

    if (!m_pipeline->initStreamPipeline(src) || !m_pipeline->playStream()) {
        qWarning("StreamHandler: could not start the stream receiver");
        m_restartTimer.start(m_callerRestartMs);
        return;
    }

    if (protocol == Protocol::Rist) {
        RistReceiver::Config rc;
        rc.listen    = m_config.ristListenPort > 0;
        rc.simpleProfile = m_config.ristProfile == QLatin1String("simple");
        rc.secret    = m_config.ristSecret.toStdString();
        rc.aesType   = m_config.ristAesType;
        rc.latencyMs = m_config.ristLatencyMs;
        if (rc.listen) {
            rc.port = m_config.ristListenPort;
            rc.multicastGroup     = m_config.ristMulticastGroup.toStdString();
            rc.multicastInterface = m_config.ristMulticastInterface.toStdString();
        } else {
            QString host;
            int port = 0;
            parseUrl(m_config.ristUrl, QStringLiteral("rist"), host, port);  // validated
            rc.host = host.toStdString();
            rc.port = port;
            m_peer = host;
        }
        const bool hasSecret = !m_config.ristSecret.isEmpty();
        const bool multicast = rc.listen && !rc.multicastGroup.empty();
        const QStringList sources = m_config.ristMulticastSources;
        SecurityManager* security = m_security;
        MediaPipeline* pipeline = m_pipeline;
        RistReceiver::Callbacks cb;
        cb.onData = [pipeline](const uint8_t* data, size_t size) {
            pipeline->pushStreamData(data, size);
        };
        // librist thread: only reads immutable values and the atomic
        cb.onPeerConnecting = [this, post, hasSecret, multicast, sources,
                               security](const std::string& address) {
            if (m_otherActive) return false;
            const QHostAddress sender(QString::fromStdString(address));
            if (multicast) {
                // Anyone can send to a group: the source list is the credential, else ask.
                // The prompt blocks this librist thread until answered or it times out.
                if (!sources.isEmpty()) {
                    if (!matchesSource(sender, sources)) {
                        qInfo("StreamHandler: RIST multicast sender %s is not in "
                              "ristMulticastSources — ignored", address.c_str());
                        return false;
                    }
                } else if (!security ||
                           !security->checkConnection(QStringLiteral("RIST multicast stream from %1")
                                                          .arg(QString::fromStdString(address)),
                                                      QStringLiteral("RIST"),
                                                      QString::fromStdString(address),
                                                      /*remember=*/false, /*forcePrompt=*/true)) {
                    qInfo("StreamHandler: RIST multicast sender %s was not approved",
                          address.c_str());
                    return false;
                }
            } else if (!allowSender(sender, hasSecret)) {
                return false;
            }
            post(MediaPipeline::StreamEvent::PeerConnected, address);
            return true;
        };
        cb.onPeerLost = [post] {
            post(MediaPipeline::StreamEvent::Ended, "connection lost");
        };
        m_rist = std::make_unique<RistReceiver>();
        if (!m_rist->start(rc, std::move(cb))) {
            qWarning("StreamHandler: RIST: %s", m_rist->lastError().c_str());
            stopSources();
            m_restartTimer.start(m_callerRestartMs);
            return;
        }
        if (!rc.listen) m_noStreamTimer.start(kNoStreamTimeoutMs);
    }

    qInfo("StreamHandler: %s %s", qPrintable(label(protocol)),
          listening ? qPrintable(QStringLiteral("listening on UDP port %1")
                                     .arg(protocol == Protocol::Srt ? m_config.srtListenPort
                                                                    : m_config.ristListenPort))
                    : qPrintable(QStringLiteral("connecting to %1")
                                     .arg(protocol == Protocol::Srt ? m_config.srtUrl
                                                                    : m_config.ristUrl)));
}

void StreamHandler::onPeerConnected(const QString& address) {
    m_peer = address;
    qInfo("StreamHandler: %s sender %s connected", qPrintable(label(m_protocol)),
          qPrintable(address));
}

void StreamHandler::onFirstFrame() {
    if (m_connected || !m_bridge) return;
    if (otherProtocolActive()) {
        endSession(QStringLiteral("another protocol is mirroring"));
        return;
    }
    const QString peer = m_peer.isEmpty() ? QStringLiteral("Stream") : m_peer;
    if (m_arbiter && !m_arbiter->admit(label(m_protocol), peer)) {
        endSession(QStringLiteral("another session is showing"));
        return;
    }
    m_noStreamTimer.stop();
    if (m_rist) m_stallTimer.start();
    m_connected = true;
    if (m_arbiter) m_arbiter->started(label(m_protocol), peer, peer);
    else m_bridge->setConnected(true, peer, label(m_protocol));
}

void StreamHandler::endSession() {
    if (m_running && m_connected) endSession(QStringLiteral("closed at the receiver"));
}

void StreamHandler::endSession(const QString& why) {
    qInfo("StreamHandler: %s stream ended (%s)", qPrintable(label(m_protocol)), qPrintable(why));
    ++m_generation;  // later events of this session are stale
    m_noStreamTimer.stop();
    m_stallTimer.stop();
    stopSources();
    releaseScreen();
    m_connected = false;
    // Start over: a listener waits for the next sender, a caller tries again
    const bool listening = m_protocol == Protocol::Srt ? m_config.srtListenPort > 0
                                                       : m_config.ristListenPort > 0;
    m_restartTimer.start(listening ? m_listenerRestartMs : m_callerRestartMs);
}

} // namespace airshow
