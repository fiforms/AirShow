#pragma once
#include <atomic>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QHostAddress>
#include <QHash>
#include <QSemaphore>
#include <functional>
#include <memory>
#include <optional>

namespace airshow {

class AppSettings;

// Per-request approval state (Pattern 1 from RESEARCH.md).
// Instances are created on the protocol callback thread, shared via shared_ptr
// so that both the protocol thread (blocking on semaphore) and the Qt thread
// (releasing semaphore via resolveApproval) can safely access it.
struct ApprovalRequest {
    QString    requestId;
    QString    deviceName;
    QString    protocol;
    QString    deviceIdentifier;
    QSemaphore semaphore{0};    // Starts locked; released by resolveApproval()
    enum class Decision { Pending, Approved, Denied };
    std::atomic<Decision> decision{Decision::Pending};
    bool       remember{true};  // add to the trusted list on approval
};

// ---------------------------------------------------------------------------
// SecurityManager
//
// Central security layer for incoming connections. All protocol handlers call
// checkConnection() or checkConnectionAsync() before establishing a session.
//
// Thread model:
//   - checkConnection()       — called from protocol callback threads (blocks)
//   - checkConnectionAsync()  — called from Qt main thread (non-blocking)
//   - resolveApproval()       — called from QML via Q_INVOKABLE, Qt thread only
//   - requestApproval signal  — emitted on Qt thread via QueuedConnection dispatch
//
// The QHash members (m_pendingRequests, m_asyncCallbacks) are ONLY accessed
// from the Qt thread. Timeout and user response compete for the same atomic
// decision so a late click cannot remember an expired request.
// ---------------------------------------------------------------------------
class SecurityManager : public QObject {
    Q_OBJECT

public:
    explicit SecurityManager(AppSettings& settings, QObject* parent = nullptr);

    // How new devices are handled, for this run (airshow --approval):
    //   Settings  — the "security/requireApproval" setting decides (default)
    //   Prompt    — always ask about devices that aren't remembered
    //   KnownOnly — admit remembered devices, reject all others without asking
    //               (no prompt, so no session hook runs for them)
    enum class ApprovalMode { Settings, Prompt, KnownOnly };
    void setApprovalMode(ApprovalMode mode) { m_approvalMode = mode; }
    ApprovalMode approvalMode() const { return m_approvalMode; }

    // True when a connection from this device would be turned away without
    // asking anyone (--approval known-only and the device isn't remembered). For
    // callers that can avoid work for a connection that is doomed. Any thread.
    bool refusesWithoutAsking(const QString& deviceIdentifier) const {
        return m_approvalMode == ApprovalMode::KnownOnly && !isTrusted(deviceIdentifier);
    }

    // --- Synchronous approval (blocks calling thread) ----------------------
    //
    // Designed for protocol callbacks that run on non-Qt threads (UxPlay RAOP
    // thread, libupnp thread pool). Blocks on QSemaphore until:
    //   (a) resolveApproval() is called from QML and releases the semaphore, or
    //   (b) the timeout expires (auto-deny).
    //
    // Returns true if the connection should be allowed.
    //
    // remember=false is for identifiers that don't identify a device (a bare IP
    // address): an earlier trust entry is not honoured, and approval is not
    // stored. The caller keeps the approval for as long as its own session lasts.
    // (--approval known-only still admits entries already in the trusted list.)
    //
    // forcePrompt=true asks even when the requireApproval setting is off, for
    // connections that have no other protection (--approval known-only still
    // rejects without asking).
    bool checkConnection(const QString& deviceName,
                         const QString& protocol,
                         const QString& deviceIdentifier,
                         bool remember = true,
                         bool forcePrompt = false);

    // Alias used in tests to distinguish the sync variant explicitly.
    bool checkConnectionSync(const QString& deviceName,
                             const QString& protocol,
                             const QString& deviceIdentifier);

    // The application is quitting: checkConnection() returns false at once and
    // wakes any thread already waiting in it (within ~100 ms), so joining a
    // protocol thread at shutdown never waits out an approval prompt. Any thread.
    void beginShutdown() { m_stopping = true; }

    // --- Asynchronous approval (non-blocking) ------------------------------
    //
    // For Cast which runs entirely on the Qt main thread (RESEARCH.md Pitfall 1).
    // Fast-path logic is the same; if a prompt is needed, stores callback keyed
    // by requestId and emits requestApproval. resolveApproval() invokes the
    // callback on the Qt thread, and if approved adds deviceIdentifier (when
    // not empty) to the trusted list, like the sync variant.
    // Returns the pending ID, or an empty string for an immediate decision.
    QString checkConnectionAsync(const QString& deviceName,
                                 const QString& protocol,
                                 const QString& deviceIdentifier,
                                 std::function<void(bool)> callback,
                                 int timeoutMs = 0);

    // The requesting session ended. Discard its callback without answering it.
    void cancelApproval(const QString& requestId);

    // --- Network restriction (SEC-03) -------------------------------------
    //
    // Returns true for RFC1918 private, link-local, and loopback addresses.
    // Uses Qt6 API: isLoopback() || isPrivateUse() || isLinkLocal()
    // No manual CIDR arithmetic needed (RESEARCH.md Pattern 4).
    static bool isLocalNetwork(const QHostAddress& addr);

    // Returns non-loopback, non-VPN local addresses for listener binding (D-09).
    // Skips interfaces whose names start with tun, wg, vpn, ppp, tap (Pattern 5).
    static QList<QHostAddress> localNetworkAddresses();

    // --- PIN delegation ---------------------------------------------------
    bool    isPinEnabled() const;
    QString pin() const;

    // True for exactly four ASCII digits ("0000"–"9999").
    static bool isValidPin(const QString& pin);

    // AirPlay clients that completed PIN pairing, keyed by their Ed25519 public
    // key (base64). Safe to call from protocol threads (QSettings is thread-safe).
    void addPinPairedClient(const QString& pk);
    bool isPinPairedClient(const QString& pk) const;

    // --- Testability hook -------------------------------------------------
    // Override the approval timeout (milliseconds). Default: 15000 (15 s).
    void setApprovalTimeoutMs(int ms);

    // --- QML invokable slot -----------------------------------------------
    //
    // Called by the QML approval dialog. Resolves pending sync or async request.
    // If approved, the device identifier is added to the trusted list so future
    // connections skip the prompt.
    Q_INVOKABLE void resolveApproval(const QString& requestId, bool approved);

signals:
    void approvalFinished(const QString& requestId);

    // Emitted on the Qt thread via QueuedConnection when a new connection needs
    // user approval. QML connects this signal to show the approval dialog.
    void requestApproval(const QString& requestId,
                         const QString& deviceName,
                         const QString& protocol);

private:
    // Check if a device identifier is already in the trusted list.
    bool isTrusted(const QString& deviceIdentifier) const;

    // VPN interface heuristic: returns true for tun*, wg*, vpn*, ppp*, tap*
    static bool isVpnInterface(const QString& interfaceName);

    AppSettings& m_settings;
    int          m_approvalTimeoutMs{15000};
    std::atomic<bool> m_stopping{false};
    ApprovalMode m_approvalMode{ApprovalMode::Settings};

    // Fast paths shared by both checks: true/false if decided without a
    // prompt, nullopt if the user has to be asked
    std::optional<bool> decideWithoutPrompt(const QString& deviceName,
                                            const QString& protocol,
                                            const QString& deviceIdentifier,
                                            bool remember = true,
                                            bool forcePrompt = false) const;

    // Both maps are Qt-thread-only (accessed only inside invokeMethod lambdas
    // and resolveApproval). The semaphore in each ApprovalRequest acts as the
    // cross-thread synchronization primitive.
    QHash<QString, std::shared_ptr<ApprovalRequest>>  m_pendingRequests;
    struct AsyncRequest {
        std::function<void(bool)> callback;
        QString                   deviceIdentifier;  // trusted if approved
        QString                   deviceName;        // stored with it, for listing
        QString                   protocol;
    };
    QHash<QString, AsyncRequest>                       m_asyncCallbacks;
};

} // namespace airshow
