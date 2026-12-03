#pragma once
#include <string>
#include <upnp.h>

namespace airshow {

class AppSettings;
class DlnaHandler;  // forward declaration for SOAP routing (D-02)

// DLNA SSDP advertisement using libupnp (pupnp).
// Implements UPnP MediaRenderer:1 device advertisement.
// Phase 5: Routes SOAP action events to DlnaHandler via cookie pointer (D-02).
class UpnpAdvertiser {
public:
    // deviceXmlTemplatePath: path to resources/dlna/MediaRenderer.xml
    UpnpAdvertiser(AppSettings* settings, const std::string& deviceXmlTemplatePath);
    ~UpnpAdvertiser();

    // Start SSDP advertisement. Returns false if libupnp unavailable or init fails.
    // Writes SCPD XML files to temp dir before registering root device (Pitfall 2).
    bool start();

    // Stop SSDP advertisement and clean up libupnp.
    void stop();

    bool isRunning() const;

    // Set DlnaHandler for SOAP action routing. Must be called before start().
    // DlnaHandler pointer is threaded as cookie into UpnpRegisterRootDevice (Pattern 1).
    void setDlnaHandler(DlnaHandler* handler);

    // Write SCPD XML files to temp dir so libupnp's HTTP server serves them.
    // Called by start() — also callable independently for testing.
    void writeScpdFiles() const;

    // Service description (SCPD) documents, each action with its argument list.
    // Controllers (Cling-based apps such as YAACC, ...) build their requests and
    // parse the replies from these; actions declared without arguments make
    // strict ones fail.
    enum class Scpd { AvTransport, RenderingControl, ConnectionManager };
    static std::string scpdXml(Scpd which);

    // True for interfaces that never reach a LAN: containers, VMs, VPN tunnels.
    // libupnp advertises on the first interface it finds, which on a machine
    // with Docker is docker0 (172.17.0.1), unreachable for every controller.
    static bool isVirtualInterfaceName(const std::string& name) {
        for (const char* prefix : {"docker", "veth", "br-", "virbr", "vmnet", "vboxnet",
                                   "lxc", "lxd", "podman", "cni", "flannel", "tun", "tap",
                                   "wg", "vpn", "ppp", "tailscale", "zt"}) {
            if (name.rfind(prefix, 0) == 0) return true;
        }
        return false;
    }

    // Name of the interface to advertise on ("" = let libupnp choose): the one
    // carrying the default route, else the first up, multicast-capable,
    // non-virtual interface with an IPv4 address. Linux only; elsewhere "".
    static std::string chooseInterface();

private:
    // SOAP action callback — routes UPNP_CONTROL_ACTION_REQUEST to DlnaHandler.
    static int upnpCallback(Upnp_EventType_e eventType,
                            const void* event,
                            void* cookie);

    // Passed to UpnpRegisterRootDevice. Upnp_FunPtr's event parameter is
    // `const void*` in pupnp 1.14 and `void*` in newer releases; EventPtr is
    // deduced from whichever the installed header declares.
    template <typename EventPtr>
    static int upnpCallbackAdapter(Upnp_EventType_e eventType, EventPtr event, void* cookie) {
        return upnpCallback(eventType, event, cookie);
    }

    // Write device XML with substituted friendlyName and UDN to a temp file.
    // Returns path to the temp file, or empty string on failure.
    std::string writeRuntimeXml(const std::string& receiverName,
                                const std::string& udn) const;

    AppSettings*  m_settings;
    std::string   m_templatePath;
    int           m_deviceHandle  = -1;
    bool          m_running       = false;
    std::string   m_runtimeXmlPath;  // path to temp XML written at start()
    DlnaHandler*  m_dlnaHandler   = nullptr;  // for SOAP routing via cookie (D-02)
};

} // namespace airshow
