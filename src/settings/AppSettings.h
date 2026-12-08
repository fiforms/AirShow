#pragma once
#include <QString>
#include <QStringList>

namespace airshow {

// QSettings wrapper for application-level settings.
// Requires QCoreApplication::setOrganizationName() and setApplicationName()
// to be called before construction (done in main.cpp).
//
// Uses QSettings::NativeFormat (platform default):
//   Windows: HKCU\Software\AirShow\AirShow
//   macOS:   ~/Library/Preferences/com.airshow.AirShow.plist
//   Linux:   ~/.config/AirShow/AirShow.conf
class AppSettings {
public:
    AppSettings();

    // --- Receiver identity -----------------------------------------------

    // Returns stored receiver name, or system hostname as default (D-10).
    QString receiverName() const;

    // Persist a new receiver name. Caller must then call
    // discoveryManager->rename() to re-register advertisements (D-11).
    void setReceiverName(const QString& name);

    // Returns true if this is the first launch (used for Windows firewall, D-12).
    bool isFirstLaunch() const;

    // Mark first-launch as complete. Call after firewall rules are registered.
    void setFirstLaunchComplete();

    // --- Protocols (see ProtocolPolicy) -------------------------------------

    // "open" (default: every protocol on unless turned off) or "closed" (every
    // protocol off unless turned on). Key: "protocols/policy"
    QString protocolPolicy() const;

    // Protocols set to true / false in the [protocols] section, e.g.
    // "miracast=false". Names are not checked here (ProtocolPolicy does).
    QStringList protocolsSetTo(bool enabled) const;

    // --- Miracast ---------------------------------------------------------

    // Whether to advertise the receiver over Wi-Fi Direct so it appears in
    // Windows Connect (Win+K) (Linux only, see WifiDirectBeacon). Default: true.
    // The --no-beacon command-line switch turns it off for one run without
    // changing this setting.
    // Key: "miracast/wifiDirectBeacon"
    bool wifiDirectBeacon() const;
    void setWifiDirectBeacon(bool v);

    // Whether to disconnect the Wi-Fi network while an Android phone's Wi-Fi
    // Direct group forms, and reconnect afterwards: "auto" (default: only after
    // a group failed with Wi-Fi connected), "always" or "never". The
    // --keep-wifi switch means "never" for one run.
    // Key: "miracast/dropWifi"
    QString dropWifiForWifiDirect() const;
    void setDropWifiForWifiDirect(const QString& v);

    // What happens when a new stream starts while another is showing, whatever the
    // protocols: "replace" (default; the new one takes over) or "reject" (the new
    // one is refused). Lower case; anything else is returned as written.
    // Key: "receiver/whenBusy"
    QString receiverWhenBusy() const;

    // --- Video (all protocols) ------------------------------------------------
    // Largest video height shown, in pixels: frames are scaled down to fit
    // height*16/9 x height (either way up), aspect ratio kept. Accepts 720, 1080
    // (default), 1440, 2160 or any number, or "none" for no limit (returned as 0).
    // Key: "video/maxResolution"
    int videoMaxHeight() const;   // -1 if the setting is not understood
    // "1080", "1080p", "4k", "none"... -> pixels; 0 = no limit, -1 = not understood.
    static int parseVideoMaxHeight(const QString& text);

    // Use hardware video decoding and GPU conversion where available (default).
    // Key: "video/hardwareAcceleration"
    bool videoHardwareAcceleration() const;

    // Highest video resolution offered to Miracast sources: "1080" (up to
    // 1080p60), "720" (up to 720p30), or "auto" (default): 720 on ARM boards
    // without VA-API hardware decode (e.g. Raspberry Pi), whose software
    // decoder can't keep up with 1080p, else 1080.
    // Key: "miracast/maxResolution"
    QString miracastMaxResolution() const;

    // --- Network stream receiver (SRT) --------------------------------------
    // Off by default; set in the settings file under [stream]. With neither
    // srtListenPort nor srtUrl set, no stream receiver runs.

    // Wait for a sender (OBS, ffmpeg, an encoder...) to connect to this UDP port.
    // 0 = don't listen. Key: "stream/srtListenPort"
    int srtListenPort() const;

    // Connect out to a stream server instead: "srt://host:port". Ignored if
    // srtListenPort is set. Key: "stream/srtUrl"
    QString srtUrl() const;

    // SRT encryption passphrase, 10-79 characters; empty = unencrypted.
    // Key: "stream/srtPassphrase"
    QString srtPassphrase() const;

    // AES key length in bytes: 16 (AES-128, default), 24 or 32. Must match the
    // sender. Key: "stream/srtKeyLength"
    int srtKeyLength() const;

    // SRT stream id (access control): a listener accepts only senders using
    // this id (empty = any); a caller sends it. Key: "stream/srtStreamId"
    QString srtStreamId() const;

    // Receive latency in ms: how long lost packets can be recovered. Default 100.
    // Key: "stream/srtLatency"
    int srtLatency() const;

    // RIST (needs a build with librist; encryption is pre-shared-key AES).
    // One stream at a time: if SRT is also configured, SRT is used.
    // Listen on this UDP port; 0 = don't. Key: "stream/ristListenPort"
    int ristListenPort() const;
    // Or connect to "rist://host:port". Ignored if ristListenPort is set.
    // Key: "stream/ristUrl"
    QString ristUrl() const;
    // "main" (default, TR-06-2: encryption) or "simple" (TR-06-1: needed for senders
    // that only speak Simple Profile; no encryption). Key: "stream/ristProfile"
    QString ristProfile() const;
    // Pre-shared key passphrase, 10-78 characters; empty = unencrypted.
    // Key: "stream/ristSecret"
    QString ristSecret() const;
    // 128 (default) or 256. Must match the sender. Key: "stream/ristAesType"
    int ristAesType() const;
    // Recovery buffer in ms (librist's own default is 1000). Default 300. Key: "stream/ristLatency"
    int ristLatency() const;
    // Receive a multicast stream: join this group (224.0.0.0/4 or ff00::/8) on the
    // ristListenPort. Multicast has no handshake, so anyone who can send to the group
    // could reach the screen: a sender is accepted only if its address is in
    // ristMulticastSources, otherwise the user is asked. Ignored without
    // ristListenPort. Key: "stream/ristMulticastGroup"
    QString ristMulticastGroup() const;
    // Network interface (name or address) to join the group on; empty = the default
    // route. Key: "stream/ristMulticastInterface"
    QString ristMulticastInterface() const;
    // Senders accepted without asking: addresses or CIDR ranges, separated by commas
    // or spaces. Key: "stream/ristMulticastSources"
    QStringList ristMulticastSources() const;

    // --- Security settings (Phase 7 / D-11) ------------------------------

    // Whether incoming connections require explicit user approval (default: true).
    // Key: "security/requireApproval"
    bool requireApproval() const;
    void setRequireApproval(bool v);

    // Whether PIN-based pairing is enabled (default: false).
    // Key: "security/pinEnabled"
    bool pinEnabled() const;
    void setPinEnabled(bool v);

    // The 4-digit PIN string displayed to users for pairing (default: "").
    // Key: "security/pin"
    // Changing it forgets every PIN-paired client, so they must enter the new PIN.
    QString pin() const;
    void setPin(const QString& v);

    // Ed25519 public keys (base64) of AirPlay clients that paired with the PIN.
    // Returning clients must present one of these to skip the PIN.
    // Key: "security/pinPairedClients"
    QStringList pinPairedClients() const;
    void addPinPairedClient(const QString& pk);
    void clearPinPairedClients();

    // List of stable device identifiers that have been approved for connection
    // without re-prompting (MAC for AirPlay, UUID for Cast, IP+UA for DLNA).
    // Key: "security/trustedDevices"
    QStringList trustedDevices() const;

    // Append deviceId to trusted list if not already present. deviceName and
    // protocol, if given, are kept with it for listing (airshow
    // --list-remembered); the identifier alone is often not readable.
    // Key: "security/trustedDeviceNames/<deviceId, percent-encoded>" = [name, protocol]
    void addTrustedDevice(const QString& deviceId, const QString& deviceName = {},
                          const QString& protocol = {});

    // Name and protocol stored with a trusted device (empty if none: devices
    // trusted by older versions, or added without them).
    QString trustedDeviceName(const QString& deviceId) const;
    QString trustedDeviceProtocol(const QString& deviceId) const;

    // Remove a specific device from the trusted list.
    void removeTrustedDevice(const QString& deviceId);

    // Clear all trusted devices.
    void clearTrustedDevices();

private:
    // Returns the platform default receiver name.
    static QString defaultReceiverName();
};

} // namespace airshow
