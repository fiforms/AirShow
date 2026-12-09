#pragma once
#include <QString>
#include <functional>
#include <memory>
#include <string>

namespace airshow {

class ServiceAdvertiser;
class AppSettings;
class WifiDirectBeacon;
class ProtocolPolicy;
struct WifiDirectSource;

// Owns the ServiceAdvertiser backend and registers these service records:
//   _airplay._tcp    (DISC-01)
//   _raop._tcp       (DISC-01 — iOS audio/legacy mirroring discovery)
//   _googlecast._tcp (DISC-02)
//   _display._tcp    (MS-MICE Miracast), plus the Wi-Fi Direct beacon Windows
//                    needs to list the receiver at all (WifiDirectBeacon)
//   _airshow._tcp    (RECV-02 — AirShow companion sender)
// DLNA/SSDP is handled by UpnpAdvertiser (Plan 03, separate class).
class DiscoveryManager {
public:
    // settings must outlive DiscoveryManager.
    explicit DiscoveryManager(AppSettings* settings);
    ~DiscoveryManager();

    // Whether start() also turns on the Wi-Fi Direct beacon that lists the
    // receiver in Windows Connect (Win+K). Default: true. main.cpp sets it from
    // AppSettings::wifiDirectBeacon() and the --no-beacon switch. Call before start().
    void setWifiDirectBeaconEnabled(bool enabled) { m_wifiDirectEnabled = enabled; }
    // Only advertise the protocols the policy enables (null: all). Must outlive
    // this object. Call before start().
    void setProtocolPolicy(const ProtocolPolicy* policy) { m_policy = policy; }
    // Disconnect Wi-Fi while an Android Wi-Fi Direct group forms: "auto" (default),
    // "always" or "never" (see WifiDirectBeacon::DropStation).
    void setWifiDirectDropStation(const QString& mode);

    // Whether to accept Wi-Fi Direct connections from sources such as Android
    // phones (the "wifi-direct-sources" protocol); the Win+K beacon is separate.
    // Default: true. See WifiDirectBeacon::setAcceptSources.
    void setWifiDirectAcceptSources(bool accept);
    // Which sources (by P2P Device Address) may start a group; see
    // WifiDirectBeacon::setSourceFilter. Call before start().
    void setWifiDirectSourceFilter(std::function<bool(const QString&)> filter);

    // Called when a source (Android) has joined over Wi-Fi Direct and waits
    // for the sink to start the Miracast RTSP session. See WifiDirectBeacon.
    void setWifiDirectSourceHandler(std::function<void(const WifiDirectSource&)> handler);

    // Pause the Wi-Fi Direct beacon's listening while a session is on screen
    // (see WifiDirectBeacon::setListenPaused).
    void setWifiDirectListenPaused(bool paused);

    // Start all service advertisements. Returns false if advertiser unavailable.
    bool start();

    // Stop all service advertisements.
    void stop();

    // Re-register all services with the new name (D-11).
    // Called after AppSettings::setReceiverName().
    void rename(const std::string& newName);

    // Update a TXT record value for an already-running service (Pitfall 1).
    // Called by AirPlayHandler after generating/loading the Ed25519 keypair.
    // serviceType: e.g., "_airplay._tcp"
    // key: TXT record key to update (e.g., "pk")
    // value: new hex-encoded value
    bool updateTxtRecord(const std::string& serviceType,
                         const std::string& key,
                         const std::string& value);

    bool isRunning() const;

    // Device ID (MAC address) used in mDNS TXT records. Must match the value
    // passed to AirPlayHandler so iOS pairing succeeds.
    std::string deviceId() const;

    // The receiver name services are advertised under.
    std::string receiverName() const;

private:
    AppSettings*                     m_settings;
    std::unique_ptr<ServiceAdvertiser> m_advertiser;
    std::unique_ptr<WifiDirectBeacon>  m_wifiDirect;
    bool                             m_running = false;
    bool                             m_wifiDirectEnabled = true;
    const ProtocolPolicy*            m_policy = nullptr;
    bool protocolEnabled(const char* name) const;

    // Read device MAC address of first non-loopback NIC for AirPlay deviceid TXT field.
    static std::string readMacAddress();

    // Return or generate a stable UUID stored in QSettings under the given key.
    static std::string getOrCreateUuid(const std::string& settingsKey);
};

} // namespace airshow
