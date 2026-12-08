#include "protocol/SessionArbiter.h"
#include "ui/ConnectionBridge.h"
#include <QCoreApplication>
#include <QMetaObject>
#include <QThread>

namespace airshow {

bool SessionArbiter::parseWhenBusy(const QString& text, WhenBusy* out) {
    const QString t = text.trimmed().toLower();
    if (t == QLatin1String("replace")) { if (out) *out = WhenBusy::Replace; return true; }
    if (t == QLatin1String("reject"))  { if (out) *out = WhenBusy::Reject;  return true; }
    return false;
}

QString SessionArbiter::toString(WhenBusy policy) {
    return policy == WhenBusy::Replace ? QStringLiteral("replace") : QStringLiteral("reject");
}

SessionArbiter::SessionArbiter(ConnectionBridge* bridge, WhenBusy policy, QObject* parent)
    : QObject(parent), m_bridge(bridge), m_policy(policy) {}

void SessionArbiter::registerProtocol(const QString& protocol, std::function<void()> endSession,
                                      bool replacesItself) {
    m_enders[protocol] = Ender{std::move(endSession), replacesItself};
}

bool SessionArbiter::admit(const QString& protocol, const QString& deviceId) {
    if (QThread::currentThread() == thread()) return admitOnMainThread(protocol, deviceId);
    bool ok = false;
    QMetaObject::invokeMethod(this, [&] { ok = admitOnMainThread(protocol, deviceId); },
                              Qt::BlockingQueuedConnection);
    return ok;
}

bool SessionArbiter::admitOnMainThread(const QString& protocol, const QString& deviceId) {
    if (!m_active.active()) return true;
    // The device that is showing carries on (next video, reconnect)
    if (m_active.protocol == protocol && m_active.deviceId == deviceId) return true;

    if (m_policy == WhenBusy::Reject) {
        qInfo("SessionArbiter: busy with %s from '%s' — refusing %s from '%s'",
              qPrintable(m_active.protocol), qPrintable(m_active.deviceName),
              qPrintable(protocol), qPrintable(deviceId));
        return false;
    }

    const Session old = m_active;
    qInfo("SessionArbiter: %s from '%s' replaces %s from '%s'", qPrintable(protocol),
          qPrintable(deviceId), qPrintable(old.protocol), qPrintable(old.deviceName));
    const auto it = m_enders.find(old.protocol);
    if (old.protocol == protocol && it != m_enders.end() && it->second.replacesItself) {
        // The protocol's server swaps its own sessions: only the indicator changes hands
        return true;
    }
    // Free the screen first, so the old session's own teardown cannot clear the new one
    m_active = {};
    if (m_bridge) m_bridge->setConnected(false);
    if (it != m_enders.end() && it->second.end) it->second.end();
    return true;
}

void SessionArbiter::started(const QString& protocol, const QString& deviceName,
                             const QString& deviceId) {
    m_active = Session{protocol, deviceName, deviceId};
    if (m_bridge) m_bridge->setConnected(true, deviceName, protocol);
}

void SessionArbiter::ended(const QString& protocol) {
    if (m_active.protocol != protocol) return;   // replaced meanwhile
    m_active = {};
    if (m_bridge) m_bridge->setConnected(false);
}

} // namespace airshow
