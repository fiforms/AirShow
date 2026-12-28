#pragma once
#include <QObject>
#include <QString>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>

namespace airshow {

class ConnectionBridge;

// One screen, one session. Every protocol handler asks the arbiter before it takes
// the screen, and reports when it has it and when it is done, so a new stream that
// arrives while another is showing is handled the same way whatever the protocols:
//
//   Replace  the new session ends the current one (any protocol) and takes over;
//   Reject   the new session is refused and the current one carries on.
//
// A new session from the device that is already showing (a DLNA controller sending
// the next URI, a Cast sender loading another video, a Miracast source reconnecting)
// is the same session continuing and is always accepted.
//
// The arbiter also owns the connection indicator (ConnectionBridge): a session that
// was replaced cannot clear the indicator of the one that replaced it.
//
// Lives on the main thread; admit() may be called from any thread.
class SessionArbiter : public QObject {
    Q_OBJECT
public:
    enum class WhenBusy { Replace, Reject };

    // "replace" / "reject" (case-insensitive). False if not understood.
    static bool parseWhenBusy(const QString& text, WhenBusy* out);
    static QString toString(WhenBusy policy);

    explicit SessionArbiter(ConnectionBridge* bridge, WhenBusy policy = WhenBusy::Replace,
                            QObject* parent = nullptr);

    WhenBusy policy() const { return m_policy; }
    void setPolicy(WhenBusy policy) { m_policy = policy; }

    // How a protocol ends its own session when another one replaces it (called on
    // the main thread, once). replacesItself: the protocol's own server already
    // swaps sessions of its own kind (AirPlay's "nohold"), so a newcomer of the
    // same protocol only takes over the indicator.
    void registerProtocol(const QString& protocol, std::function<void()> endSession,
                          bool replacesItself = false);

    // May a session of `protocol` for the device `deviceId` start now? Call once
    // the device is approved, before it gets the screen. Under Replace this ends the
    // current session first. Any thread.
    //
    // From another thread this waits for the main thread, but never for long:
    // it gives up (returns false, the sender may retry) after kAdmitTimeoutMs, or
    // at once once beginShutdown() has been called. A protocol thread that is
    // being joined by the main thread (httpd stop) therefore cannot deadlock it.
    bool admit(const QString& protocol, const QString& deviceId);
    static constexpr int kAdmitTimeoutMs = 1000;

    // The application is quitting: every admit() now returns false immediately.
    // Call before stopping any protocol handler. Any thread.
    void beginShutdown() { m_stopping = true; }
    bool stopping() const { return m_stopping; }

    // The session has the screen: show it on the indicator. Main thread.
    void started(const QString& protocol, const QString& deviceName, const QString& deviceId = {});
    // The session is over. Ignored if another session has taken over meanwhile.
    void ended(const QString& protocol);

    // The sender's screen sleeps / wakes (AirPlay): the picture goes and comes back,
    // the session stays. Ignored unless `protocol` has the session, so a sender that
    // wakes after being replaced doesn't take the screen back. Main thread.
    void paused(const QString& protocol);
    void resumed(const QString& protocol);

    // Whose session is on screen ("" = none)
    QString activeProtocol() const { return m_active.protocol; }
    QString activeDeviceId() const { return m_active.deviceId; }

private:
    bool admitOnMainThread(const QString& protocol, const QString& deviceId);

    struct Session {
        QString protocol, deviceName, deviceId;
        bool active() const { return !protocol.isEmpty(); }
    };
    struct Ender {
        std::function<void()> end;
        bool replacesItself = false;
    };

    ConnectionBridge*        m_bridge;
    WhenBusy                 m_policy;
    Session                  m_active;
    std::map<QString, Ender> m_enders;
    std::atomic<bool>        m_stopping{false};
};

} // namespace airshow
