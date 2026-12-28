#pragma once
#include <mutex>
#include <utility>
#include "protocol/ProtocolHandler.h"
#include <atomic>
#include <string>
#include <cstdint>
#include <QObject>

// Forward-declare UxPlay's RAOP handle and callback table only — stream.h types are
// anonymous structs and cannot be forward-declared; they stay in the .cpp.
struct raop_callbacks_s;
struct raop_s;
typedef struct raop_s raop_t;

namespace airshow {

class MediaPipeline;
class ConnectionBridge;
class DiscoveryManager;
class SecurityManager;
class SessionArbiter;

// AirPlay 2 screen mirroring receiver handler (D-02).
// Wraps UxPlay's RAOP server and implements ProtocolHandler.
// Feeds H.264 video and AAC/ALAC audio into MediaPipeline via appsrc (D-03).
// Single-session model: one mirror at a time (D-08); new connection replaces old (D-09).
class AirPlayHandler : public ProtocolHandler {
public:
    // connectionBridge: for HUD updates (D-10). Must outlive this object.
    // discoveryManager: for pk TXT record update (Pitfall 1). Must outlive this object.
    // deviceId: MAC address string (e.g., "AA:BB:CC:DD:EE:FF") matching DiscoveryManager's deviceid TXT.
    // keyfilePath: persistent path for Ed25519 keypair (e.g., QStandardPaths AppDataLocation + "/airplay.key").
    AirPlayHandler(ConnectionBridge* connectionBridge,
                   DiscoveryManager* discoveryManager,
                   const std::string& deviceId,
                   const std::string& keyfilePath);
    ~AirPlayHandler() override;

    // ProtocolHandler interface
    bool start() override;
    void stop() override;
    void endSession() override;
    std::string name() const override { return "airplay"; }
    bool isRunning() const override { return m_running; }
    void setMediaPipeline(MediaPipeline* pipeline) override;

    // Security integration (Phase 7 Plan 02). Call before start().
    // SecurityManager is optional — if null, all connections are admitted (backward compatible).
    void setSecurityManager(SecurityManager* sm);

    // Session arbitration (one screen): optional, call before start(). Without it
    // AirPlay's own rules apply (a second device is refused).
    void setArbiter(SessionArbiter* arbiter);

    // Internal callbacks invoked from C trampolines in AirPlayHandler.cpp.
    // Public so the file-scope trampoline functions can call them without friend declarations.
    // These are NOT part of the ProtocolHandler interface — do not call from application code.
    raop_callbacks_s makeCallbacks();
    void onVideoPaused();
    void onVideoResumed();
    void onVideoFrame(void* data);
    void onAudioFrame(void* data);
    void onConnectionInit();
    void onConnectionDestroy();
    void onConnectionReset();
    void onConnTeardown(bool* teardown_96, bool* teardown_110);
    void onAudioGetFormat(unsigned char* ct, unsigned short* spf,
                          bool* usingScreen, bool* isMedia, uint64_t* audioFormat);
    void onReportClientRequest(char* deviceid, char* model, char* devicename, bool* admit);

    // Invoked by the display_pin C trampoline when UxPlay shows a PIN pairing code.
    // Marshals the PIN to the Qt thread for ConnectionBridge / IdleScreen display (Plan 03).
    void onDisplayPin(const std::string& pin);
    void onRegisterClient(const std::string& deviceId, const std::string& pk,
                          const std::string& name);
    bool onCheckRegister(const std::string& pk);

    // Read hex-encoded Ed25519 public key from PEM keyfile after raop_init2 generates it.
    // Returns 64-char lowercase hex string (32 bytes = ED25519_KEY_SIZE) or empty on failure.
    std::string readPublicKeyFromKeyfile() const;

    // Value for raop_set_plist(raop, "pin", ...). UxPlay treats values above 9999 as
    // a fixed PIN (value % 10000) and anything else as "generate a random PIN per
    // pairing", so a fixed PIN "1234" must be passed as 11234. Returns 0 (random)
    // for anything that isn't four digits.
    static int raopPinValue(const std::string& pin);

private:
    raop_t*           m_raop             = nullptr;
    MediaPipeline*    m_pipeline         = nullptr;
    ConnectionBridge* m_connectionBridge = nullptr;
    DiscoveryManager* m_discoveryManager = nullptr;
    SecurityManager*  m_securityManager  = nullptr;
    SessionArbiter*   m_arbiter          = nullptr;
    unsigned short    m_port             = 0;   // RAOP port, for restarts
    std::string       m_deviceId;
    std::string       m_keyfilePath;
    // Written on UxPlay's httpd thread (onReportClientRequest), read on its
    // connection threads and cleared by stop() on the main thread: always go
    // through setCurrentDevice()/currentDevice(), which hold m_deviceMutex.
    mutable std::mutex m_deviceMutex;
    std::string       m_currentDeviceName;  // set by onReportClientRequest
    std::string       m_currentDeviceId;
    void setCurrentDevice(std::string name, std::string id);
    std::pair<std::string, std::string> currentDevice() const;   // {name, id}
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_audioCapsSet{false};   // written by stop() and both callback threads
    // Open RAOP connections. iOS often opens a second, short-lived socket (e.g. on
    // another IPv6 address) alongside the real session; only the last close ends it.
    std::atomic<int>  m_activeConnections{0};
};

} // namespace airshow
