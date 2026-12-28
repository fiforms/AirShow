#include "discovery/UpnpAdvertiser.h"
#include "discovery/LanInterface.h"
#include "protocol/DlnaHandler.h"
#include "settings/AppSettings.h"

// libupnp headers (upnp.h includes Callback.h transitively)
#include <upnp.h>
#include <upnptools.h>
#include <UpnpSubscriptionRequest.h>
#include <UpnpString.h>

#include <QSettings>
#include <QUuid>
#include <QNetworkInterface>
#include <QNetworkAddressEntry>
#include <QDir>
#include <glib.h>

#include <fstream>
#include <map>
#include <vector>
#include <sstream>
#include <cstdio>

namespace airshow {

UpnpAdvertiser::UpnpAdvertiser(AppSettings* settings,
                               const std::string& deviceXmlTemplatePath)
    : m_settings(settings)
    , m_templatePath(deviceXmlTemplatePath) {}

UpnpAdvertiser::~UpnpAdvertiser() {
    stop();
}

void UpnpAdvertiser::setDlnaHandler(DlnaHandler* handler) {
    m_dlnaHandler = handler;
}

// libupnp's web server serves files from the directory set with
// UpnpSetWebServerRootDir(). Use a dedicated directory — never the temp dir
// itself, which would expose every temp file on the machine to the LAN.
static std::string webRootDir() {
    return QDir::tempPath().toStdString() + "/airshow-dlna";
}
static constexpr const char* kDescriptionFile = "description.xml";

// SCPD XML content as inline static string literals — written to the web root at
// start() so libupnp's HTTP server serves them alongside the device XML (Pitfall 2).
// Content matches the resource files in resources/dlna/ (D-11).

static const char* kAvtScpdContent =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
    "  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
    "  <actionList>\n"
    "    <action><name>SetAVTransportURI</name></action>\n"
    "    <action><name>Play</name></action>\n"
    "    <action><name>Stop</name></action>\n"
    "    <action><name>Pause</name></action>\n"
    "    <action><name>Seek</name></action>\n"
    "    <action><name>GetTransportInfo</name></action>\n"
    "    <action><name>GetPositionInfo</name></action>\n"
    "    <action><name>GetMediaInfo</name></action>\n"
    "    <action><name>GetDeviceCapabilities</name></action>\n"
    "    <action><name>GetTransportSettings</name></action>\n"
    "    <action><name>GetCurrentTransportActions</name></action>\n"
    "  </actionList>\n"
    "  <serviceStateTable>\n"
    "    <stateVariable sendEvents=\"yes\"><name>TransportState</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"yes\"><name>TransportStatus</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekMode</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekTarget</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"yes\"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>AbsoluteTimePosition</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>RelativeCounterPosition</name><dataType>i4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>AbsoluteCounterPosition</name><dataType>i4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>NumberOfTracks</name><dataType>ui4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentTrack</name><dataType>ui4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentTrackMetaData</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentTrackURI</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentMediaDuration</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>NextAVTransportURI</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>NextAVTransportURIMetaData</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>PlaybackStorageMedium</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentPlayMode</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>RecordStorageMedium</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>PossiblePlaybackStorageMedia</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>PossibleRecordStorageMedia</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>PossibleRecordQualityModes</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>RecordMediumWriteStatus</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentTransportActions</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentRecordQualityMode</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentMediaCategory</name><dataType>string</dataType></stateVariable>\n"
    "  </serviceStateTable>\n"
    "</scpd>\n";

static const char* kRcScpdContent =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
    "  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
    "  <actionList>\n"
    "    <action><name>SetVolume</name></action>\n"
    "    <action><name>GetVolume</name></action>\n"
    "    <action><name>SetMute</name></action>\n"
    "    <action><name>GetMute</name></action>\n"
    "    <action><name>ListPresets</name></action>\n"
    "    <action><name>SelectPreset</name></action>\n"
    "  </actionList>\n"
    "  <serviceStateTable>\n"
    "    <stateVariable sendEvents=\"yes\"><name>Volume</name><dataType>ui2</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"yes\"><name>Mute</name><dataType>boolean</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>PresetNameList</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_PresetName</name><dataType>string</dataType></stateVariable>\n"
    "  </serviceStateTable>\n"
    "</scpd>\n";

static const char* kCmScpdContent =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
    "  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
    "  <actionList>\n"
    "    <action><name>GetProtocolInfo</name></action>\n"
    "    <action><name>GetCurrentConnectionInfo</name></action>\n"
    "    <action><name>GetCurrentConnectionIDs</name></action>\n"
    "  </actionList>\n"
    "  <serviceStateTable>\n"
    "    <stateVariable sendEvents=\"yes\"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"yes\"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"yes\"><name>CurrentConnectionIDs</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionStatus</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionManager</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Direction</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ProtocolInfo</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionID</name><dataType>i4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_AVTransportID</name><dataType>i4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_RcsID</name><dataType>i4</dataType></stateVariable>\n"
    "  </serviceStateTable>\n"
    "</scpd>\n";


// Arguments per action: {name, direction ("in"/"out"), related state variable}.
// Names and order follow the UPnP AVTransport:1, RenderingControl:1 and
// ConnectionManager:1 specifications, and the replies DlnaHandler builds.
namespace {
struct ScpdArg { const char* name; const char* dir; const char* related; };
using ScpdArgs = std::vector<ScpdArg>;

const std::map<std::string, ScpdArgs>& scpdActionArgs() {
    static const ScpdArg inst{"InstanceID", "in", "A_ARG_TYPE_InstanceID"};
    static const std::map<std::string, ScpdArgs> m = {
        // AVTransport
        {"SetAVTransportURI", {inst, {"CurrentURI", "in", "AVTransportURI"},
                               {"CurrentURIMetaData", "in", "AVTransportURIMetaData"}}},
        {"Play",  {inst, {"Speed", "in", "TransportPlaySpeed"}}},
        {"Stop",  {inst}},
        {"Pause", {inst}},
        {"Seek",  {inst, {"Unit", "in", "A_ARG_TYPE_SeekMode"},
                   {"Target", "in", "A_ARG_TYPE_SeekTarget"}}},
        {"GetTransportInfo", {inst, {"CurrentTransportState", "out", "TransportState"},
                              {"CurrentTransportStatus", "out", "TransportStatus"},
                              {"CurrentSpeed", "out", "TransportPlaySpeed"}}},
        {"GetPositionInfo", {inst, {"Track", "out", "CurrentTrack"},
                             {"TrackDuration", "out", "CurrentTrackDuration"},
                             {"TrackMetaData", "out", "CurrentTrackMetaData"},
                             {"TrackURI", "out", "CurrentTrackURI"},
                             {"RelTime", "out", "RelativeTimePosition"},
                             {"AbsTime", "out", "AbsoluteTimePosition"},
                             {"RelCount", "out", "RelativeCounterPosition"},
                             {"AbsCount", "out", "AbsoluteCounterPosition"}}},
        {"GetMediaInfo", {inst, {"NrTracks", "out", "NumberOfTracks"},
                          {"MediaDuration", "out", "CurrentMediaDuration"},
                          {"CurrentURI", "out", "AVTransportURI"},
                          {"CurrentURIMetaData", "out", "AVTransportURIMetaData"},
                          {"NextURI", "out", "NextAVTransportURI"},
                          {"NextURIMetaData", "out", "NextAVTransportURIMetaData"},
                          {"PlayMedium", "out", "PlaybackStorageMedium"},
                          {"RecordMedium", "out", "RecordStorageMedium"},
                          {"WriteStatus", "out", "RecordMediumWriteStatus"}}},
        {"GetDeviceCapabilities", {inst, {"PlayMedia", "out", "PossiblePlaybackStorageMedia"},
                                   {"RecMedia", "out", "PossibleRecordStorageMedia"},
                                   {"RecQualityModes", "out", "PossibleRecordQualityModes"}}},
        {"GetTransportSettings", {inst, {"PlayMode", "out", "CurrentPlayMode"},
                                  {"RecQualityMode", "out", "CurrentRecordQualityMode"}}},
        {"GetCurrentTransportActions", {inst, {"Actions", "out", "CurrentTransportActions"}}},
        // RenderingControl
        {"SetVolume", {inst, {"Channel", "in", "A_ARG_TYPE_Channel"},
                       {"DesiredVolume", "in", "Volume"}}},
        {"GetVolume", {inst, {"Channel", "in", "A_ARG_TYPE_Channel"},
                       {"CurrentVolume", "out", "Volume"}}},
        {"SetMute",   {inst, {"Channel", "in", "A_ARG_TYPE_Channel"},
                       {"DesiredMute", "in", "Mute"}}},
        {"GetMute",   {inst, {"Channel", "in", "A_ARG_TYPE_Channel"},
                       {"CurrentMute", "out", "Mute"}}},
        {"ListPresets", {inst, {"CurrentPresetNameList", "out", "PresetNameList"}}},
        {"SelectPreset", {inst, {"PresetName", "in", "A_ARG_TYPE_PresetName"}}},
        // ConnectionManager
        {"GetProtocolInfo", {{"Source", "out", "SourceProtocolInfo"},
                             {"Sink", "out", "SinkProtocolInfo"}}},
        {"GetCurrentConnectionIDs", {{"ConnectionIDs", "out", "CurrentConnectionIDs"}}},
        {"GetCurrentConnectionInfo", {{"ConnectionID", "in", "A_ARG_TYPE_ConnectionID"},
                                      {"RcsID", "out", "A_ARG_TYPE_RcsID"},
                                      {"AVTransportID", "out", "A_ARG_TYPE_AVTransportID"},
                                      {"ProtocolInfo", "out", "A_ARG_TYPE_ProtocolInfo"},
                                      {"PeerConnectionManager", "out", "A_ARG_TYPE_ConnectionManager"},
                                      {"PeerConnectionID", "out", "A_ARG_TYPE_ConnectionID"},
                                      {"Direction", "out", "A_ARG_TYPE_Direction"},
                                      {"Status", "out", "A_ARG_TYPE_ConnectionStatus"}}},
    };
    return m;
}

std::string replaceAll(std::string s, const std::string& from, const std::string& to) {
    for (size_t pos = 0; (pos = s.find(from, pos)) != std::string::npos; pos += to.size())
        s.replace(pos, from.size(), to);
    return s;
}
} // namespace

// static
std::string UpnpAdvertiser::scpdXml(Scpd which) {
    const char* base = which == Scpd::AvTransport      ? kAvtScpdContent
                     : which == Scpd::RenderingControl ? kRcScpdContent
                                                       : kCmScpdContent;
    std::string xml = base;
    for (const auto& [action, args] : scpdActionArgs()) {
        const std::string bare = "<action><name>" + action + "</name></action>";
        std::string full = "<action><name>" + action + "</name><argumentList>";
        for (const ScpdArg& a : args) {
            full += std::string("<argument><name>") + a.name + "</name><direction>" + a.dir +
                    "</direction><relatedStateVariable>" + a.related +
                    "</relatedStateVariable></argument>";
        }
        full += "</argumentList></action>";
        xml = replaceAll(std::move(xml), bare, full);
    }
    // Sliders and pickers need the range / values the receiver accepts
    xml = replaceAll(std::move(xml),
        "<name>Volume</name><dataType>ui2</dataType></stateVariable>",
        "<name>Volume</name><dataType>ui2</dataType><allowedValueRange><minimum>0</minimum>"
        "<maximum>100</maximum><step>1</step></allowedValueRange></stateVariable>");
    xml = replaceAll(std::move(xml),
        "<name>A_ARG_TYPE_Channel</name><dataType>string</dataType></stateVariable>",
        "<name>A_ARG_TYPE_Channel</name><dataType>string</dataType><allowedValueList>"
        "<allowedValue>Master</allowedValue></allowedValueList></stateVariable>");
    return xml;
}

void UpnpAdvertiser::writeScpdFiles() const {
    // Write inline SCPD content to the web root so libupnp's HTTP server serves them.
    // The URLs in MediaRenderer.xml match: /avt-scpd.xml, /rc-scpd.xml, /cm-scpd.xml
    const std::string tmpDir = webRootDir();
    QDir().mkpath(QString::fromStdString(tmpDir));

    struct ScpdFile { const char* name; std::string content; };
    const ScpdFile files[] = {
        {"avt-scpd.xml", scpdXml(Scpd::AvTransport)},
        {"rc-scpd.xml",  scpdXml(Scpd::RenderingControl)},
        {"cm-scpd.xml",  scpdXml(Scpd::ConnectionManager)},
    };
    for (const auto& f : files) {
        std::string path = tmpDir + "/" + f.name;
        std::ofstream out(path);
        if (out.is_open()) {
            out << f.content;
        } else {
            g_warning("UpnpAdvertiser::writeScpdFiles: failed to write %s", path.c_str());
        }
    }
}

static bool usableForUpnp(const QNetworkInterface& iface) {
    const auto f = iface.flags();
    if (!f.testFlag(QNetworkInterface::IsUp) || !f.testFlag(QNetworkInterface::IsRunning) ||
        !f.testFlag(QNetworkInterface::CanMulticast) || f.testFlag(QNetworkInterface::IsLoopBack))
        return false;
    if (UpnpAdvertiser::isVirtualInterfaceName(iface.name().toStdString())) return false;
    for (const QNetworkAddressEntry& e : iface.addressEntries())
        if (e.ip().protocol() == QAbstractSocket::IPv4Protocol) return true;
    return false;
}

// static
std::string UpnpAdvertiser::chooseInterface() {
#ifdef __linux__
    // Interface of the default route (lowest metric)
    std::string best;
    unsigned long bestMetric = ~0ul;
    if (std::ifstream route("/proc/net/route"); route.is_open()) {
        std::string line;
        std::getline(route, line);  // header
        while (std::getline(route, line)) {
            std::istringstream in(line);
            std::string ifname, dest, gw;
            unsigned long flags = 0, refcnt, use, metric = 0;
            if (!(in >> ifname >> dest >> gw >> std::hex >> flags >> std::dec >> refcnt >> use >> metric))
                continue;
            if (dest == "00000000" && (flags & 0x1) && metric < bestMetric) {
                const QNetworkInterface iface = QNetworkInterface::interfaceFromName(
                    QString::fromStdString(ifname));
                if (iface.isValid() && usableForUpnp(iface)) {
                    best = ifname;
                    bestMetric = metric;
                }
            }
        }
    }
    if (!best.empty()) return best;
    for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces())
        if (usableForUpnp(iface)) return iface.name().toStdString();
    return {};
#else
    return lanInterfaceName().toLocal8Bit().toStdString();
#endif
}

bool UpnpAdvertiser::start() {
    // Name the adapter: left to itself libupnp takes the first one that is up, which
    // can be docker0 or a VirtualBox / VMware host-only adapter, and then controllers
    // can't reach us. It serves one adapter only. Port 0 = automatic.
    const std::string lan = chooseInterface();
    int ret = lan.empty() ? UPNP_E_INVALID_INTERFACE : UpnpInit2(lan.c_str(), 0);
    if (ret != UPNP_E_SUCCESS) {
        if (!lan.empty()) {
            g_warning("UpnpAdvertiser: cannot use adapter '%s': %s (%d)",
                      lan.c_str(), UpnpGetErrorMessage(ret), ret);
            UpnpFinish();
        }
        ret = UpnpInit2(nullptr, 0);
    }
    if (ret != UPNP_E_SUCCESS) {
        g_critical("UpnpAdvertiser: UpnpInit2 failed: %s (%d)",
                   UpnpGetErrorMessage(ret), ret);
        return false;
    }

    // Retrieve or generate stable DLNA UDN
    QSettings s;
    const QString udnKey = "dlna/udn";
    if (!s.contains(udnKey)) {
        s.setValue(udnKey, QUuid::createUuid().toString(QUuid::WithoutBraces));
        s.sync();
    }
    // UPnP requires "uuid:<uuid>"; older builds stored the UUID with braces.
    QString uuid = s.value(udnKey).toString();
    uuid.remove(QLatin1Char('{')).remove(QLatin1Char('}'));
    const std::string udn  = "uuid:" + uuid.toStdString();
    const std::string name = m_settings->receiverName().toStdString();

    // Write runtime XML with correct friendlyName and UDN
    m_runtimeXmlPath = writeRuntimeXml(name, udn);
    if (m_runtimeXmlPath.empty()) {
        g_critical("UpnpAdvertiser: failed to write runtime device XML");
        UpnpFinish();
        return false;
    }

    // Write SCPD XML files to the web root BEFORE UpnpRegisterRootDevice (Pitfall 2):
    // the SCPD URLs (/avt-scpd.xml etc.) must be servable once we advertise.
    writeScpdFiles();

    ret = UpnpSetWebServerRootDir(webRootDir().c_str());
    if (ret != UPNP_E_SUCCESS) {
        g_critical("UpnpAdvertiser: UpnpSetWebServerRootDir failed: %s (%d)",
                   UpnpGetErrorMessage(ret), ret);
        UpnpFinish();
        return false;
    }

    // UpnpRegisterRootDevice takes the description's HTTP URL (not a file path) —
    // controllers fetch it from libupnp's web server at this address.
    const char* serverIp = UpnpGetServerIpAddress();
    if (!serverIp || !*serverIp) {
        g_critical("UpnpAdvertiser: libupnp has no IPv4 address to serve from");
        UpnpFinish();
        return false;
    }
    const std::string descUrl = std::string("http://") + serverIp + ":" +
                                std::to_string(UpnpGetServerPort()) + "/" + kDescriptionFile;

    // Pass m_dlnaHandler as cookie so upnpCallback can route SOAP actions to it (D-02).
    ret = UpnpRegisterRootDevice(
        descUrl.c_str(),
        &UpnpAdvertiser::upnpCallbackAdapter,
        m_dlnaHandler,
        &m_deviceHandle
    );
    if (ret != UPNP_E_SUCCESS) {
        g_critical("UpnpAdvertiser: UpnpRegisterRootDevice failed: %s (%d)",
                   UpnpGetErrorMessage(ret), ret);
        UpnpFinish();
        return false;
    }

    // Broadcast SSDP NOTIFY alive messages (100s TTL)
    ret = UpnpSendAdvertisement(m_deviceHandle, 100);
    if (ret != UPNP_E_SUCCESS) {
        g_warning("UpnpAdvertiser: UpnpSendAdvertisement returned: %s (%d)",
                  UpnpGetErrorMessage(ret), ret);
        // Non-fatal: device may still be discoverable via M-SEARCH
    }

    m_running = true;
    g_message("UpnpAdvertiser: DLNA MediaRenderer advertising as '%s' on %s",
              name.c_str(), serverIp);
    return true;
}

void UpnpAdvertiser::stop() {
    if (m_running && m_deviceHandle >= 0) {
        UpnpUnRegisterRootDevice(m_deviceHandle);
        m_deviceHandle = -1;
    }
    if (m_running) {
        UpnpFinish();
    }
    // Clean up the web root (description + SCPD files)
    if (!m_runtimeXmlPath.empty()) {
        std::remove(m_runtimeXmlPath.c_str());
        m_runtimeXmlPath.clear();
    }
    const std::string tmpDir = webRootDir();
    std::remove((tmpDir + "/avt-scpd.xml").c_str());
    std::remove((tmpDir + "/rc-scpd.xml").c_str());
    std::remove((tmpDir + "/cm-scpd.xml").c_str());
    QDir().rmdir(QString::fromStdString(tmpDir));
    m_running = false;
}

bool UpnpAdvertiser::isRunning() const {
    return m_running;
}

// static
int UpnpAdvertiser::upnpCallback(Upnp_EventType_e eventType,
                                 const void* event,
                                 void* cookie) {
    // Phase 5: Route SOAP action events to DlnaHandler via cookie pointer (Pattern 1).
    // cookie is the DlnaHandler* passed to UpnpRegisterRootDevice as the user data.
    if (eventType == UPNP_CONTROL_ACTION_REQUEST && cookie) {
        auto* handler = static_cast<airshow::DlnaHandler*>(cookie);
        return handler->handleSoapAction(event);
    }
    if (eventType == UPNP_EVENT_SUBSCRIPTION_REQUEST && event) {
        // Controllers that follow playback through UPnP events subscribe here.
        // AirShow doesn't send events yet; log it so that is visible.
        const auto* req = static_cast<const UpnpSubscriptionRequest*>(event);
        g_message("UpnpAdvertiser: event subscription request for %s (AirShow sends no "
                  "UPnP events; controllers must poll)",
                  UpnpString_get_String(UpnpSubscriptionRequest_get_ServiceId(req)));
        return UPNP_E_SUCCESS;
    }
    if (eventType == UPNP_CONTROL_ACTION_REQUEST) {
        // No handler registered — return 501 Not Implemented
        g_debug("UpnpAdvertiser: SOAP action received but no DlnaHandler set");
    }
    return UPNP_E_SUCCESS;
}

std::string UpnpAdvertiser::writeRuntimeXml(const std::string& receiverName,
                                             const std::string& udn) const {
    // Read template XML
    std::ifstream tmpl(m_templatePath);
    if (!tmpl.is_open()) {
        g_critical("UpnpAdvertiser: cannot open template XML: %s",
                   m_templatePath.c_str());
        return {};
    }
    std::ostringstream buf;
    buf << tmpl.rdbuf();
    std::string xml = buf.str();

    // Replace static placeholder friendlyName and UDN
    auto replaceAll = [](std::string& s, const std::string& from,
                         const std::string& to) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replaceAll(xml, "<friendlyName>AirShow</friendlyName>",
                    "<friendlyName>" + receiverName + "</friendlyName>");
    replaceAll(xml, "<UDN>uuid:00000000-0000-0000-0000-000000000000</UDN>",
                    "<UDN>" + udn + "</UDN>");

    // Write into the web root so libupnp's HTTP server can serve it
    QDir().mkpath(QString::fromStdString(webRootDir()));
    std::string tmpPath = webRootDir() + "/" + kDescriptionFile;
    std::ofstream out(tmpPath);
    if (!out.is_open()) {
        g_critical("UpnpAdvertiser: cannot write runtime XML to %s", tmpPath.c_str());
        return {};
    }
    out << xml;
    return tmpPath;
}

} // namespace airshow
