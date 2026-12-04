#include "protocol/StreamHandler.h"
#include "pipeline/MediaPipeline.h"
#include "security/SecurityManager.h"
#include "settings/AppSettings.h"
#include "ui/ConnectionBridge.h"

#include <QMetaObject>
#include <QPointer>
#include <QUrl>

#include <gst/gst.h>

namespace airshow {

namespace {
const QString kProtocol = QStringLiteral("SRT");

// "srt://host:port" -> host, port; false if it isn't that
bool parseUrl(const QString& text, QString& host, int& port) {
    const QUrl url(text, QUrl::StrictMode);
    if (!url.isValid() || url.scheme() != QLatin1String("srt") || url.host().isEmpty() ||
        url.port() <= 0) {
        return false;
    }
    host = url.host();
    port = url.port();
    return true;
}
} // namespace

StreamHandler::StreamHandler(ConnectionBridge* connectionBridge, QObject* parent)
    : QObject(parent), m_bridge(connectionBridge) {
    m_restartTimer.setSingleShot(true);
    connect(&m_restartTimer, &QTimer::timeout, this, [this] {
        if (m_running) beginSession();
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
    c.listenPort = settings.srtListenPort();
    c.url        = settings.srtUrl();
    c.passphrase = settings.srtPassphrase();
    c.keyLength  = settings.srtKeyLength();
    c.streamId   = settings.srtStreamId();
    c.latencyMs  = settings.srtLatency();
    return c;
}

QString StreamHandler::validate(const Config& c) {
    if (!c.enabled()) return {};
    if (c.listenPort > 65535) return QStringLiteral("srtListenPort must be 1-65535");
    if (c.listenPort <= 0) {
        QString host;
        int port = 0;
        if (!parseUrl(c.url, host, port)) {
            return QStringLiteral("srtUrl must look like srt://host:port");
        }
    }
    if (!c.passphrase.isEmpty() && (c.passphrase.size() < 10 || c.passphrase.size() > 79)) {
        return QStringLiteral("srtPassphrase must be 10-79 characters");
    }
    if (c.keyLength != 16 && c.keyLength != 24 && c.keyLength != 32) {
        return QStringLiteral("srtKeyLength must be 16, 24 or 32");
    }
    if (c.latencyMs < 0) return QStringLiteral("srtLatency must not be negative");
    return {};
}

bool StreamHandler::allowSender(const QHostAddress& address, bool hasPassphrase) {
    return hasPassphrase || SecurityManager::isLocalNetwork(address);
}

bool StreamHandler::otherProtocolActive() const {
    return m_bridge && m_bridge->isConnected() && m_bridge->protocol() != kProtocol;
}

// ── Lifecycle ─────────────────────────────────────────────────────────────────

bool StreamHandler::start() {
    if (m_running) return true;
    if (!m_config.enabled()) {
        qDebug("StreamHandler: SRT receiver not configured (see [stream] in the settings)");
        return true;
    }
    const QString error = validate(m_config);
    if (!error.isEmpty()) {
        qWarning("StreamHandler: %s — SRT receiver not started", qPrintable(error));
        return false;
    }
    if (!m_pipeline) return false;
    if (!gst_registry_check_feature_version(gst_registry_get(), "srtsrc", 1, 0, 0)) {
        qWarning("StreamHandler: GStreamer plugin 'srt' not found — SRT receiver not started. "
                 "Install: gstreamer1.0-plugins-bad");
        return false;
    }
    if (m_config.listenPort > 0 && m_config.passphrase.isEmpty()) {
        qWarning("StreamHandler: SRT listener has no passphrase: the stream is unencrypted and "
                 "only senders on the local network are accepted (set stream/srtPassphrase)");
    }
    m_running = true;
    beginSession();
    return true;
}

void StreamHandler::stop() {
    if (!m_running) return;
    m_running = false;
    m_restartTimer.stop();
    ++m_generation;
    if (m_pipeline) m_pipeline->stopStream();
    if (m_connected && m_bridge) m_bridge->setConnected(false);
    m_connected = false;
    qDebug("StreamHandler: stopped");
}

void StreamHandler::beginSession() {
    if (!m_pipeline) return;
    // The screen belongs to whoever is mirroring; look again later
    if (otherProtocolActive()) {
        m_restartTimer.start(m_listenerRestartMs);
        return;
    }
    const quint64 generation = ++m_generation;
    m_peer.clear();

    MediaPipeline::StreamSourceConfig src;
    src.passphrase = m_config.passphrase.toStdString();
    src.keyLength  = m_config.keyLength;
    src.latencyMs  = m_config.latencyMs;
    src.streamId   = m_config.streamId.toStdString();
    if (m_config.listenPort > 0) {
        src.mode = MediaPipeline::StreamSourceConfig::Mode::Listener;
        src.port = m_config.listenPort;
        const bool hasPassphrase = !m_config.passphrase.isEmpty();
        const QString requiredId = m_config.streamId;
        // Runs on an SRT thread: only reads immutable values and the atomic
        src.acceptCaller = [this, hasPassphrase, requiredId](const std::string& address,
                                                              const std::string& streamId) {
            if (m_otherActive) return false;
            if (!requiredId.isEmpty() && QString::fromStdString(streamId) != requiredId) {
                return false;
            }
            return allowSender(QHostAddress(QString::fromStdString(address)), hasPassphrase);
        };
        // The id is checked here (the receiving side must know it to accept)
        src.streamId.clear();
    } else {
        QString host;
        int port = 0;
        parseUrl(m_config.url, host, port);  // validated in start()
        src.mode = MediaPipeline::StreamSourceConfig::Mode::Caller;
        src.host = host.toStdString();
        src.port = port;
        m_peer = host;
    }

    // Events come from GStreamer threads: handle them on this one
    QPointer<StreamHandler> self(this);
    m_pipeline->setStreamEventCallback(
        [self, generation](MediaPipeline::StreamEvent event, const std::string& detail) {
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
        });

    if (!m_pipeline->initStreamPipeline(src) || !m_pipeline->playStream()) {
        qWarning("StreamHandler: could not start the SRT receiver");
        m_restartTimer.start(m_callerRestartMs);
        return;
    }
    qInfo("StreamHandler: SRT %s", m_config.listenPort > 0
          ? qPrintable(QStringLiteral("listening on UDP port %1").arg(m_config.listenPort))
          : qPrintable(QStringLiteral("connecting to %1").arg(m_config.url)));
}

void StreamHandler::onPeerConnected(const QString& address) {
    m_peer = address;
    qInfo("StreamHandler: SRT sender %s connected", qPrintable(address));
}

void StreamHandler::onFirstFrame() {
    if (m_connected || !m_bridge) return;
    if (otherProtocolActive()) {
        endSession(QStringLiteral("another protocol is mirroring"));
        return;
    }
    m_connected = true;
    m_bridge->setConnected(true, m_peer.isEmpty() ? QStringLiteral("SRT stream") : m_peer,
                           kProtocol);
}

void StreamHandler::endSession(const QString& why) {
    qInfo("StreamHandler: SRT stream ended (%s)", qPrintable(why));
    ++m_generation;  // later events of this session are stale
    if (m_pipeline) m_pipeline->stopStream();
    if (m_connected && m_bridge) m_bridge->setConnected(false);
    m_connected = false;
    // Start over: a listener waits for the next sender, a caller tries again
    m_restartTimer.start(m_config.listenPort > 0 ? m_listenerRestartMs : m_callerRestartMs);
}

} // namespace airshow
