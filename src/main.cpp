#include <QGuiApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QQmlContext>
#include <QQuickWindow>
#include <QStandardPaths>
#ifdef Q_OS_LINUX
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#endif
#include <QNetworkInterface>
#include <QTimer>
#include <QTextStream>
#include <optional>
#include <gst/gst.h>
#include "BuildInfo.h"
#include "pipeline/MediaPipeline.h"
#include "ui/ReceiverWindow.h"
#include "ui/ConnectionBridge.h"
#include "ui/SessionHooks.h"
#include "settings/AppSettings.h"
#include "settings/ConfigFile.h"
#include <cstdio>
#include "settings/RememberedDevices.h"
#include "ui/QuitKeys.h"
#include "security/SecurityManager.h"
#include "discovery/DiscoveryManager.h"
#include "discovery/UpnpAdvertiser.h"
#include "settings/ProtocolPolicy.h"
#include "platform/WindowsFirewall.h"
#include "protocol/AirPlayHandler.h"
#include "protocol/CastHandler.h"
#include "protocol/DlnaHandler.h"
#include "protocol/MiracastHandler.h"
#include "discovery/WifiDirectBeacon.h"
#include "protocol/AirShowHandler.h"
#include "protocol/StreamHandler.h"
#include "protocol/ProtocolManager.h"
#include "protocol/SessionArbiter.h"
#include "web/WebInterface.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
#endif

#ifndef _WIN32
#  include <QSocketNotifier>
#  include <csignal>
#  include <sys/socket.h>
#  include <sys/un.h>
#  include <unistd.h>
#endif

// Directory containing the running executable ("" if unknown).
static std::filesystem::path executableDir() {
#ifdef _WIN32
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n == MAX_PATH) return {};
    return std::filesystem::path(exe).parent_path();
#elif defined(__APPLE__)
    char exe[4096];
    uint32_t size = sizeof(exe);
    if (_NSGetExecutablePath(exe, &size) != 0) return {};
    std::error_code ec;
    return std::filesystem::canonical(exe, ec).parent_path();
#else
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
#endif
}

// Packaged builds (Windows zip, macOS .app) ship their own GStreamer plugins;
// point GStreamer at them instead of a system-wide install. Must run before
// gst_init(). No-op for dev builds, where the bundled directory doesn't exist.
// (The Linux AppImage sets these variables in its own launcher hook.)
static void useBundledGStreamer() {
    const std::filesystem::path dir = executableDir();
    if (dir.empty()) return;
#ifdef _WIN32
    const std::filesystem::path plugins = dir / "lib" / "gstreamer-1.0";
#else
    const std::filesystem::path plugins = dir / ".." / "PlugIns" / "gstreamer";  // AirShow.app
#endif
    std::error_code ec;
    if (!std::filesystem::is_directory(plugins, ec)) return;

    // Scan plugins in-process: a separate gst-plugin-scanner wouldn't be able to
    // find the bundled libraries.
#ifdef _WIN32
    _wputenv_s(L"GST_PLUGIN_SYSTEM_PATH_1_0", plugins.wstring().c_str());
    _wputenv_s(L"GST_REGISTRY_FORK", L"no");
#else
    setenv("GST_PLUGIN_SYSTEM_PATH_1_0", plugins.lexically_normal().c_str(), 1);
    setenv("GST_REGISTRY_FORK", "no", 1);
#endif
}

static void checkRequiredPlugins() {
    struct { const char* name; const char* pkg; } required[] = {
        {"appsink",       "gstreamer1.0-plugins-base"},
        {"videotestsrc",  "gstreamer1.0-plugins-base"},
        {"audiotestsrc",  "gstreamer1.0-plugins-base"},
        {"autoaudiosink", "gstreamer1.0-plugins-good"},
        {"avdec_h264",    "gstreamer1.0-libav"},
        {"h264parse",     "gstreamer1.0-plugins-bad"},
        {"avdec_aac",     "gstreamer1.0-libav"},
    };
    for (auto& p : required) {
        if (!gst_registry_check_feature_version(
                gst_registry_get(), p.name, 1, 20, 0)) {
            qFatal("Missing GStreamer plugin '%s'. Install package: %s",
                   p.name, p.pkg);
        }
    }

    // Google Cast decoders — non-fatal: without them only Cast is affected.
    // decodebin picks vp8dec/avdec_vp8 and opusdec automatically.
    if (!gst_registry_check_feature_version(gst_registry_get(), "vp8dec", 1, 20, 0) &&
        !gst_registry_check_feature_version(gst_registry_get(), "avdec_vp8", 1, 20, 0)) {
        qWarning("No VP8 decoder (vp8dec / avdec_vp8) — Google Cast video will not play");
    }
    if (!gst_registry_check_feature_version(gst_registry_get(), "opusdec", 1, 20, 0)) {
        qWarning("GStreamer plugin 'opusdec' not found — Google Cast audio will not play. "
                 "Install: gstreamer1.0-plugins-base");
    }

    // Miracast-specific plugin checks (Phase 8)
    // Fatal: MPEG-TS demux pipeline — required for all Miracast streams
    struct { const char* name; const char* pkg; } miracastRequired[] = {
        {"rtpmp2tdepay", "gstreamer1.0-plugins-good"},
        {"rtpjitterbuffer", "gstreamer1.0-plugins-good"},
        {"tsparse",      "gstreamer1.0-plugins-bad"},
        {"tsdemux",      "gstreamer1.0-plugins-bad"},
    };
    for (auto& p : miracastRequired) {
        if (!gst_registry_check_feature_version(
                gst_registry_get(), p.name, 1, 20, 0)) {
            qFatal("Missing GStreamer plugin '%s' (required for Miracast). Install package: %s",
                   p.name, p.pkg);
        }
    }

    // Non-fatal: hardware H.264 decode (vah264dec from the "va" plugin, or the older
    // gst-vaapi vaapidecodebin); avdec_h264 is the software fallback
    // (or v4l2h264dec with AIRSHOW_V4L2_DECODE=1)
    if (!gst_registry_check_feature_version(gst_registry_get(), "vah264dec", 1, 20, 0) &&
        !gst_registry_check_feature_version(gst_registry_get(), "vaapidecodebin", 1, 20, 0) &&
        !(airshow::v4l2HardwareDecodeEnabled() &&
          gst_registry_check_feature_version(gst_registry_get(), "v4l2h264dec", 1, 20, 0))) {
        qWarning("No hardware H.264 decoder (vah264dec / vaapidecodebin) found — Miracast will use avdec_h264 software decode");
    }

    // Non-fatal: Miracast sources may send AAC or LPCM audio (we advertise both)
    if (!gst_registry_check_feature_version(gst_registry_get(), "dvdlpcmdec", 1, 20, 0)) {
        qWarning("GStreamer plugin 'dvdlpcmdec' not found — Miracast LPCM audio will be silent. "
                 "Install: gstreamer1.0-plugins-ugly");
    }
    if (!gst_registry_check_feature_version(gst_registry_get(), "aacparse", 1, 20, 0)) {
        qWarning("GStreamer plugin 'aacparse' not found — Miracast AAC audio streams may not decode correctly");
    }
}

#ifndef _WIN32
// Quit the event loop on SIGINT/SIGTERM/SIGHUP (Ctrl+C, `kill`, systemd stop,
// closing the terminal) so the normal shutdown below runs. Without it the
// process dies at once and, among other things, WifiDirectBeacon never puts
// back the user's Wi-Fi Direct settings. Self-pipe: the handler only writes a byte.
static int s_signalFds[2] = {-1, -1};

static void onQuitSignal(int) {
    const char c = 1;
    [[maybe_unused]] ssize_t n = ::write(s_signalFds[0], &c, 1);
}

static void quitOnSignals(QCoreApplication& app) {
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, s_signalFds) != 0) {
        qWarning("socketpair failed — AirShow will not shut down cleanly on SIGTERM/SIGINT");
        return;
    }
    auto* notifier = new QSocketNotifier(s_signalFds[1], QSocketNotifier::Read, &app);
    QObject::connect(notifier, &QSocketNotifier::activated, &app, [notifier, &app] {
        notifier->setEnabled(false);
        char c;
        [[maybe_unused]] ssize_t n = ::read(s_signalFds[1], &c, 1);
        qInfo("Signal received — shutting down");
        app.quit();
    });

    struct sigaction sa {};
    sa.sa_handler = onQuitSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    for (int sig : {SIGINT, SIGTERM, SIGHUP}) {
        ::sigaction(sig, &sa, nullptr);
    }
}
#endif

#ifdef __linux__
// Tell systemd (Type=notify units) that AirShow is up and its window is on
// screen. A kiosk browser unit ordered After=airshow.service then maps its
// window after AirShow's and stays on top. No-op outside systemd.
static void notifySystemdReady() {
    const char* socketPath = std::getenv("NOTIFY_SOCKET");
    if (!socketPath || !*socketPath) return;
    std::string path(socketPath);
    sockaddr_un addr {};
    if (path.size() >= sizeof(addr.sun_path)) return;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.data(), path.size());
    if (addr.sun_path[0] == '@') addr.sun_path[0] = '\0';  // abstract namespace
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    static const char kReady[] = "READY=1";
    ::sendto(fd, kReady, sizeof(kReady) - 1, 0, reinterpret_cast<sockaddr*>(&addr),
             static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size()));
    ::close(fd);
}
#endif

static int runAirShow(int argc, char* argv[]) {
    // --version: print what this binary is and exit, before a display is needed
    // (works over SSH). GStreamer is initialised only to report its version and plugins.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--version") == 0) {
            useBundledGStreamer();
            gst_init(nullptr, nullptr);
            std::fputs(qPrintable(airshow::buildReport()), stdout);
            return 0;
        }
    }

    // --list-remembered / --forget-remembered: settings only, so they run
    // before GStreamer or a display is needed (works over SSH)
    {
        QStringList args;
        for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
        if (airshow::isRememberedDevicesCommand(args)) {
            QCoreApplication::setOrganizationName("AirShow");
            QCoreApplication::setApplicationName("AirShow");
            QCoreApplication app(argc, argv);
            std::fprintf(stderr, "%s\n", qPrintable(airshow::versionBanner()));
            std::fprintf(stderr, "Using config from %s\n", qPrintable(airshow::configLocation()));
            airshow::AppSettings settings;
            QTextStream out(stdout);
            QTextStream err(stderr);
            return airshow::runRememberedDevicesCommand(args, settings, out, err);
        }
    }

    useBundledGStreamer();
    gst_init(&argc, &argv);
    checkRequiredPlugins();

    // Set organization/app name so QSettings uses correct native path
    QCoreApplication::setOrganizationName("AirShow");
    QCoreApplication::setApplicationName("AirShow");

    QGuiApplication app(argc, argv);
    // Wayland app_id (and the .desktop file it maps to): lets compositor window
    // rules and kiosk scripts match AirShow's window.
    QGuiApplication::setDesktopFileName(QStringLiteral("airshow"));

    // Before parsing, so --help shows them too
    std::fprintf(stderr, "%s\n", qPrintable(airshow::versionBanner()));
    std::fprintf(stderr, "Using config from %s\n", qPrintable(airshow::configLocation()));
    airshow::ensureConfigHeader();  // --help doesn't reach the event loop

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("AirShow screen mirroring receiver"));
    parser.addHelpOption();
    QCommandLineOption noBeaconOption(
        QStringList{QStringLiteral("no-beacon")},
        QStringLiteral("Deprecated: use --disable wifi-direct."));
    noBeaconOption.setFlags(QCommandLineOption::HiddenFromHelp);
    const QCommandLineOption policyOption(
        QStringList{QStringLiteral("policy")},
        QStringLiteral("Which protocols are on unless --enable/--disable say otherwise: "
                       "'open' (default) enables all of them, including ones added in "
                       "later versions; 'closed' enables none. Overrides the "
                       "[protocols] policy setting."),
        QStringLiteral("open|closed"));
    parser.addOption(policyOption);
    const QCommandLineOption enableOption(
        QStringList{QStringLiteral("enable")},
        QStringLiteral("Enable these protocols (comma separated; may be repeated): %1.")
            .arg(airshow::ProtocolPolicy::knownNames().join(QStringLiteral(", "))),
        QStringLiteral("protocols"));
    parser.addOption(enableOption);
    const QCommandLineOption disableOption(
        QStringList{QStringLiteral("disable")},
        QStringLiteral("Disable these protocols (comma separated; may be repeated). "
                       "Disabled protocols are not advertised and their ports are not "
                       "opened. Settings file: [protocols] section, "
                       "e.g. miracast=false."),
        QStringLiteral("protocols"));
    parser.addOption(disableOption);
    parser.addOption(noBeaconOption);
    const QCommandLineOption keepWifiOption(
        QStringList{QStringLiteral("keep-wifi")},
        QStringLiteral("Don't disconnect Wi-Fi while an Android phone connects over Wi-Fi "
                       "Direct, for this run (Linux). Casting from Android may then fail. "
                       "Default is auto; set dropWifi=always|never|auto under [miracast] "
                       "in the settings file."));
    parser.addOption(keepWifiOption);
    const QCommandLineOption sessionStartOption(
        QStringList{QStringLiteral("on-session-start")},
        QStringLiteral("Shell command to run when someone starts mirroring (or an "
                       "approval prompt appears). AIRSHOW_DEVICE and AIRSHOW_PROTOCOL "
                       "are set in its environment."),
        QStringLiteral("command"));
    parser.addOption(sessionStartOption);
    const QCommandLineOption sessionEndOption(
        QStringList{QStringLiteral("on-session-end")},
        QStringLiteral("Shell command to run a few seconds after mirroring ends, "
                       "and on exit if a session is still active."),
        QStringLiteral("command"));
    parser.addOption(sessionEndOption);
    const QCommandLineOption quitKeysOption(
        QStringList{QStringLiteral("quit-keys")},
        QStringLiteral("Exit when one of these keys is pressed (while AirShow's window has "
                       "focus), e.g. to leave a kiosk's AirShow mode with a remote control "
                       "button. Linux key codes as evtest shows them (172 = Home, 158 = Back "
                       "on many remotes) or Qt key names (Escape, F11), separated by commas."),
        QStringLiteral("keys"));
    parser.addOption(quitKeysOption);
    parser.addOption({QStringLiteral("background"),
                      QStringLiteral("Start hidden and keep receiving when the window is closed.")});
    const QCommandLineOption approvalOption(
        QStringList{QStringLiteral("approval")},
        QStringLiteral("How to handle devices that aren't remembered, for this run: 'prompt' "
                       "asks (and remembers approved devices), 'known-only' rejects them "
                       "without asking. Default: the requireApproval setting decides."),
        QStringLiteral("prompt|known-only"));
    parser.addOption(approvalOption);
    // Handled at the top of main(); listed here for --help
    parser.addOption(QCommandLineOption(
        QStringList{QStringLiteral("version")},
        QStringLiteral("Print the version and build details (which optional features, such as "
                       "RIST, this binary has), then exit.")));
    parser.addOption(QCommandLineOption(
        QStringList{QStringLiteral("list-remembered")},
        QStringLiteral("List the devices remembered after approval (admitted without the "
                       "approval prompt), then exit.")));
    parser.addOption(QCommandLineOption(
        QStringList{QStringLiteral("forget-remembered")},
        QStringLiteral("Forget a remembered device, by identifier or device name (as "
                       "--list-remembered shows), or all of them, then exit."),
        QStringLiteral("device|all")));
    const QCommandLineOption maxResolutionOption(
        QStringList{QStringLiteral("max-resolution")},
        QStringLiteral("Largest video height shown, for every protocol, for this run: frames "
                       "are scaled down to fit height*16/9 x height, keeping their shape. "
                       "Default 1080; the video/maxResolution setting is used when this is "
                       "not given."),
        QStringLiteral("720|1080|1440|2160|none"));
    parser.addOption(maxResolutionOption);
    const QCommandLineOption noHwAccelOption(
        QStringList{QStringLiteral("no-hw-accel")},
        QStringLiteral("Don't use hardware video decoding or GPU conversion, in any protocol, "
                       "for this run (the video/hardwareAcceleration setting turns it off "
                       "permanently)."));
    parser.addOption(noHwAccelOption);
    const QCommandLineOption whenBusyOption(
        QStringList{QStringLiteral("when-busy")},
        QStringLiteral("What happens when a new stream starts while another is showing, "
                       "whatever the protocols: 'replace' ends the current one and shows "
                       "the new one (default), 'reject' refuses the new one. The "
                       "receiver/whenBusy setting is used when this is not given. A "
                       "device that is already showing may always continue (next video, "
                       "reconnect)."),
        QStringLiteral("replace|reject"));
    parser.addOption(whenBusyOption);
    // Read by qml/main.qml; declared here so the parser accepts it
    parser.addOption({QStringLiteral("windowed"),
                      QStringLiteral("Run in a normal window instead of full screen.")});
    parser.process(app);
    if (parser.isSet(QStringLiteral("background")))
        app.setQuitOnLastWindowClosed(false);

    std::optional<airshow::SecurityManager::ApprovalMode> approvalMode;
    if (parser.isSet(approvalOption)) {
        const QString mode = parser.value(approvalOption);
        if (mode == QLatin1String("prompt")) {
            approvalMode = airshow::SecurityManager::ApprovalMode::Prompt;
        } else if (mode == QLatin1String("known-only")) {
            approvalMode = airshow::SecurityManager::ApprovalMode::KnownOnly;
        } else {
            qCritical("--approval: '%s' is not 'prompt' or 'known-only'", qPrintable(mode));
            return 2;
        }
    }
    if (parser.isSet(quitKeysOption)) {
        QList<airshow::QuitKeys::Key> keys;
        QString error;
        if (!airshow::QuitKeys::parse(parser.value(quitKeysOption), keys, error)) {
            qCritical("--quit-keys: %s", qPrintable(error));
            return 2;
        }
        app.installEventFilter(new airshow::QuitKeys(keys, &app));
        qInfo("Quit keys: %s", qPrintable(parser.value(quitKeysOption)));
    }

#ifdef Q_OS_LINUX
    // A login launch and a desktop launch share the same ports. Hold the
    // lock for the receiver lifetime so only its owner removes stale sockets.
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    const QString endpoint = runtime + QStringLiteral("/airshow-activate");
    QLockFile receiverLock(endpoint + QStringLiteral(".lock"));
    receiverLock.setStaleLockTime(0);
    QLocalServer activation;
    if (!runtime.isEmpty()) {
        if (!receiverLock.tryLock()) {
            if (receiverLock.error() != QLockFile::LockFailedError) {
                qCritical("Cannot lock the AirShow runtime directory");
                return 1;
            }
            if (parser.isSet(QStringLiteral("background"))) return 0;
            QLocalSocket client;
            client.connectToServer(endpoint);
            if (client.waitForConnected(1000)) return 0;
            qWarning("Cannot activate the running AirShow receiver");
            return 1;
        }
        QLocalServer::removeServer(endpoint);
        if (!activation.listen(endpoint)) {
            qCritical("Cannot listen for AirShow activation requests");
            return 1;
        }
    }
#endif

#ifndef _WIN32
    quitOnSignals(app);
#endif

    airshow::keepConfigHeader(&app);
    airshow::AppSettings settings;

    // Video policy for every protocol: size cap and hardware acceleration
    {
        int maxHeight = settings.videoMaxHeight();
        if (parser.isSet(maxResolutionOption)) {
            maxHeight = airshow::AppSettings::parseVideoMaxHeight(parser.value(maxResolutionOption));
            if (maxHeight < 0) {
                qCritical("--max-resolution: '%s' is not a height like 720, 1080, 1440, 2160, "
                          "or 'none'", qPrintable(parser.value(maxResolutionOption)));
                return 2;
            }
        } else if (maxHeight < 0) {
            qWarning("Unknown video/maxResolution — using 1080");
            maxHeight = 1080;
        }
        const bool hw = settings.videoHardwareAcceleration() && !parser.isSet(noHwAccelOption);
        airshow::MediaPipeline::setMaxVideoHeight(maxHeight);
        airshow::MediaPipeline::setHardwareAcceleration(hw);
        qInfo("Video: max height %s, hardware acceleration %s",
              maxHeight > 0 ? qPrintable(QString::number(maxHeight)) : "unlimited",
              hw ? "on" : "off");
    }

    // One screen: what a new stream does while another is showing
    airshow::SessionArbiter::WhenBusy whenBusy = airshow::SessionArbiter::WhenBusy::Replace;
    {
        const QString text = parser.isSet(whenBusyOption) ? parser.value(whenBusyOption)
                                                          : settings.receiverWhenBusy();
        if (!airshow::SessionArbiter::parseWhenBusy(text, &whenBusy)) {
            if (parser.isSet(whenBusyOption)) {
                qCritical("--when-busy: '%s' is not 'replace' or 'reject'", qPrintable(text));
                return 2;
            }
            qWarning("Unknown receiver/whenBusy '%s' — using replace", qPrintable(text));
            whenBusy = airshow::SessionArbiter::WhenBusy::Replace;
        }
        qInfo("When a stream starts while another is showing: %s",
              qPrintable(airshow::SessionArbiter::toString(whenBusy)));
    }

    // Phase 7: SecurityManager — must outlive all protocol handlers.
    // Constructed after AppSettings (dependency injection) and before any handler.
    airshow::SecurityManager securityManager(settings);
    if (approvalMode) {
        securityManager.setApprovalMode(*approvalMode);
        qInfo("Approval: %s", *approvalMode == airshow::SecurityManager::ApprovalMode::KnownOnly
                                  ? "known devices only" : "prompt for new devices");
    }

    // Windows firewall rules — first launch only (D-12/D-13/D-14)
    if (settings.isFirstLaunch()) {
        if (!airshow::WindowsFirewall::registerRules()) {
            // D-13: permission denied — show actionable message
            qCritical("Firewall rules could not be registered automatically. "
                      "Please open the following ports manually:\n"
                      "  UDP 5353 (mDNS), UDP 1900 (SSDP),\n"
                      "  TCP 7000 (AirPlay), TCP 8009 (Google Cast),\n"
                      "  TCP 7400 (AirShow), TCP 7401 (Web Interface)");
        }
        settings.setFirstLaunchComplete();
    }

    // Which protocols are on: policy, then settings file, then command line.
    // wifiDirectBeacon=false and --no-beacon are deprecated aliases for
    // disabling wifi-direct.
    airshow::ProtocolPolicy protocols;
    {
        const auto fail = [](const QString& what, const QString& err) {
            qCritical("%s: %s", qPrintable(what), qPrintable(err));
            return 2;
        };
        QString err;
        const QString policy = parser.isSet(policyOption) ? parser.value(policyOption)
                                                          : settings.protocolPolicy();
        if (!protocols.setPolicy(policy, &err)) return fail(QStringLiteral("Protocols"), err);
        QStringList cfgRedundant;
        if (!protocols.apply(settings.protocolsSetTo(true), settings.protocolsSetTo(false),
                             &err, &cfgRedundant))
            return fail(QStringLiteral("Settings file [protocols]"), err);
        for (const QString& r : cfgRedundant)  // harmless in a file: just say so
            qWarning("Settings file [protocols]: '%s' changes nothing under the %s policy",
                     qPrintable(r), qPrintable(policy));
        if (!settings.wifiDirectBeacon())  // deprecated alias
            protocols.apply({}, {QStringLiteral("wifi-direct")}, nullptr);
        // A switch that changes nothing is most likely a mistake (e.g. --disable
        // under --policy closed, where everything is off already): refuse to start
        QStringList cliRedundant;
        if (!protocols.apply(airshow::ProtocolPolicy::splitList(parser.values(enableOption)),
                             airshow::ProtocolPolicy::splitList(parser.values(disableOption)),
                             &err, &cliRedundant))
            return fail(QStringLiteral("--enable/--disable"), err);
        if (!cliRedundant.isEmpty()) {
            return fail(QStringLiteral("--enable/--disable"),
                        QStringLiteral("changes nothing: %1 (already so under the current "
                                       "policy and settings). Remove it, or check --policy.")
                            .arg(cliRedundant.join(QStringLiteral(", "))));
        }
        if (parser.isSet(noBeaconOption))  // deprecated alias
            protocols.apply({}, {QStringLiteral("wifi-direct")}, nullptr);
        qInfo("%s", qPrintable(protocols.summary()));
        for (const QString& w : protocols.warnings()) qWarning("Protocols: %s", qPrintable(w));
    }
    const auto on = [&protocols](const char* n) { return protocols.isEnabled(QString::fromLatin1(n)); };

    airshow::DiscoveryManager discovery(&settings);
    discovery.setWifiDirectBeaconEnabled(protocols.isEnabled(QStringLiteral("wifi-direct")));
    discovery.setWifiDirectAcceptSources(protocols.isEnabled(QStringLiteral("wifi-direct-sources")));
    // With --approval known-only an unknown phone would be refused after its
    // Wi-Fi Direct group formed (which moves the radio off the network's
    // channel): don't let it form one.
    discovery.setWifiDirectSourceFilter([&securityManager](const QString& deviceAddress) {
        return !securityManager.refusesWithoutAsking(
            airshow::MiracastHandler::approvalIdentifier({}, deviceAddress, {}));
    });
    discovery.setProtocolPolicy(&protocols);
    discovery.setWifiDirectDropStation(parser.isSet(keepWifiOption)
                                           ? QStringLiteral("never")
                                           : settings.dropWifiForWifiDirect());
    if (!discovery.start()) {
        qWarning("Discovery failed to start — receiver will not appear in device pickers");
    }

    // DLNA SSDP advertisement (DISC-03) — construct only, start AFTER DlnaHandler wired
    // Data files sit in resources/ next to the binary (dev builds, Windows zip,
    // AppImage), in Contents/Resources inside the macOS app bundle, or in
    // share/airshow beside bin/ for an installed build (Debian package).
    const QString appDir = QCoreApplication::applicationDirPath();
    QString resourceDir = appDir + "/resources";
    for (const QString& candidate : {appDir + "/resources",
                                     appDir + "/../Resources",
                                     appDir + "/../share/airshow"}) {
        if (QDir(candidate + "/dlna").exists()) {
            resourceDir = QDir::cleanPath(candidate);
            break;
        }
    }
    const std::string dlnaXmlPath = (resourceDir + "/dlna/MediaRenderer.xml").toStdString();
    airshow::UpnpAdvertiser upnpAdvertiser(&settings, dlnaXmlPath);

    airshow::MediaPipeline pipeline;
    airshow::ReceiverWindow window(pipeline, settings);
    if (!window.load()) {
        qCritical("Failed to start AirShow");
        return 1;
    }

#ifdef Q_OS_LINUX
    auto* root = window.engine()->rootObjects().first();
    QObject::connect(&activation, &QLocalServer::newConnection, root, [&activation, root] {
        while (auto* client = activation.nextPendingConnection())
            client->deleteLater();
        QMetaObject::invokeMethod(root, "present");
    });
#endif

    // Phase 7: Wire SecurityManager to ConnectionBridge (approval dialog state) and
    // expose it as a QML context property so QML can call resolveApproval().
    QObject::connect(&securityManager, &airshow::SecurityManager::requestApproval,
                     window.connectionBridge(),
                     &airshow::ConnectionBridge::showApprovalRequest);
    QObject::connect(&securityManager, &airshow::SecurityManager::approvalFinished,
                     window.connectionBridge(), &airshow::ConnectionBridge::clearApprovalRequest);
    window.engine()->rootContext()->setContextProperty(
        QStringLiteral("securityManager"), &securityManager);

    // While a sender is on screen, keep the radio on the network's channel: the
    // Wi-Fi Direct beacon's listening would cost the stream packets. Resume a
    // few seconds after the session ends, so the sender's last messages (e.g.
    // Windows' teardown) aren't lost to it either.
    QTimer resumeListenTimer;
    resumeListenTimer.setSingleShot(true);
    resumeListenTimer.setInterval(5000);
    QObject::connect(&resumeListenTimer, &QTimer::timeout, [&discovery] {
        discovery.setWifiDirectListenPaused(false);
    });
    QObject::connect(window.connectionBridge(), &airshow::ConnectionBridge::connectedChanged,
                     [&discovery, &resumeListenTimer](bool connected) {
                         if (connected) {
                             resumeListenTimer.stop();
                             discovery.setWifiDirectListenPaused(true);
                         } else {
                             resumeListenTimer.start();
                         }
                     });

    // --on-session-start / --on-session-end (e.g. hide a kiosk browser while casting)
    airshow::SessionHooks sessionHooks(window.connectionBridge(),
                                       parser.value(sessionStartOption),
                                       parser.value(sessionEndOption));

    // Every handler asks it before taking the screen. Declared after the window
    // (destroyed before it) and BEFORE the protocol manager, so the handlers —
    // which hold a pointer to it — are destroyed first.
    airshow::SessionArbiter sessionArbiter(window.connectionBridge(), whenBusy);
    // Protocol manager owns all protocol handlers
    airshow::ProtocolManager protocolManager(&pipeline);
    QObject::connect(window.connectionBridge(), &airshow::ConnectionBridge::endSessionRequested,
                     [&protocolManager](const QString& protocol) {
        protocolManager.endSession(protocol.toLower().toStdString());
    });

    // DLNA handler (Phase 5) — must be created before upnpAdvertiser.start()
    // so the SOAP callback cookie points to a live handler.
    if (on("dlna")) {
        auto dlnaHandler = std::make_unique<airshow::DlnaHandler>(window.connectionBridge());
        auto* dlnaRawPtr = dlnaHandler.get(); // raw ptr for UpnpAdvertiser before ownership transfer

        // Phase 7: Wire SecurityManager for SOAP action approval + RFC1918 filter
        dlnaRawPtr->setSecurityManager(&securityManager);
        dlnaRawPtr->setArbiter(&sessionArbiter);

        // Route SOAP actions from UpnpAdvertiser to DlnaHandler (D-02)
        upnpAdvertiser.setDlnaHandler(dlnaRawPtr);

        protocolManager.addHandler(std::move(dlnaHandler));
    }

    // AirPlay handler (Phase 4)
    if (on("airplay")) {
        std::string deviceId = discovery.deviceId();
        std::string keyfilePath = (QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                                   + "/airplay.key").toStdString();
        // Ensure the directory exists
        QDir().mkpath(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation));

        auto airplay = std::make_unique<airshow::AirPlayHandler>(
            window.connectionBridge(),   // ConnectionBridge* for HUD updates
            &discovery,                  // DiscoveryManager* for pk TXT record update
            deviceId,
            keyfilePath);
        // Phase 7: Wire SecurityManager for connection approval + PIN pairing
        airplay->setSecurityManager(&securityManager);
        airplay->setArbiter(&sessionArbiter);
        protocolManager.addHandler(std::move(airplay));
        // NOTE: addHandler() calls handler->setMediaPipeline(m_pipeline) internally.
        // This ensures AirPlayHandler::m_pipeline is non-null before start() is called.
        // Verified in ProtocolManager.cpp. Without this, all frame injection
        // via appsrc silently fails (AIRP-01, AIRP-02, AIRP-03 all break).
    }

    // Google Cast handler (Phase 6)
    if (on("cast")) {
        auto castHandler = std::make_unique<airshow::CastHandler>(
            window.connectionBridge());
        // Phase 7: Wire SecurityManager for async approval + RFC1918 filter
        castHandler->setSecurityManager(&securityManager);
        castHandler->setArbiter(&sessionArbiter);
        protocolManager.addHandler(std::move(castHandler));
        // NOTE: addHandler() calls handler->setMediaPipeline(m_pipeline) internally.
    }

    // Miracast (MS-MICE) handler (Phase 8) — Windows wireless display mirroring (MIRA-01)
    if (on("miracast")) {
        auto miracastHandler = std::make_unique<airshow::MiracastHandler>(
            window.connectionBridge());
        // Phase 7: Wire SecurityManager for connection approval + RFC1918 filter
        miracastHandler->setSecurityManager(&securityManager);
        miracastHandler->setArbiter(&sessionArbiter);
        // Offered video resolution: software H.264 decode on a small ARM CPU
        // (Raspberry Pi) falls behind at 1080p, so "auto" offers 720p there
        {
            const QString maxRes = settings.miracastMaxResolution();
            bool limit720 = maxRes == QLatin1String("720");
            if (maxRes == QLatin1String("auto")) {
#if defined(Q_PROCESSOR_ARM)
                limit720 = !(gst_registry_check_feature_version(
                                 gst_registry_get(), "vah264dec", 1, 20, 0) ||
                             gst_registry_check_feature_version(
                                 gst_registry_get(), "vaapidecodebin", 1, 20, 0) ||
                             // AIRSHOW_V4L2_DECODE=1: the Pi 4's decoder, I420 to the GPU
                             (airshow::v4l2HardwareDecodeEnabled() &&
                              gst_registry_check_feature_version(
                                  gst_registry_get(), "v4l2h264dec", 1, 20, 0)));
#endif
            } else if (maxRes != QLatin1String("720") && maxRes != QLatin1String("1080")) {
                qWarning("Unknown miracast/maxResolution '%s' — using 1080",
                         qPrintable(maxRes));
            }
            miracastHandler->setLimitTo720p(limit720);
            qInfo("Miracast: offering video up to %s", limit720 ? "720p30" : "1080p60");
        }
        // QML video item pointer: nullptr here — the real pointer is stored in
        // MediaPipeline::m_qmlVideoItem (set by ReceiverWindow::load).
        // MiracastHandler passes m_qmlVideoItem to initMiracastPipeline() at session time.
        miracastHandler->setQmlVideoItem(nullptr);
        // Android sources join over Wi-Fi Direct; the beacon hands them over
        // once the group is up (WifiDirectBeacon)
        airshow::MiracastHandler* miracast = miracastHandler.get();
        discovery.setWifiDirectSourceHandler(
            [miracast](const airshow::WifiDirectSource& source) {
                miracast->connectWifiDirectSource(source.name, QHostAddress(source.address),
                                                  source.rtspPort, source.deviceAddress);
            });
        protocolManager.addHandler(std::move(miracastHandler));
        // NOTE: addHandler() calls handler->setMediaPipeline(m_pipeline) internally.
    }

    // AirShow custom protocol handler (Phase 9) -- companion sender on port 7400
    if (on("airshow")) {
        auto airshowHandler = std::make_unique<airshow::AirShowHandler>(
            window.connectionBridge());
        airshowHandler->setSecurityManager(&securityManager);
        airshowHandler->setArbiter(&sessionArbiter);
        protocolManager.addHandler(std::move(airshowHandler));
        // NOTE: addHandler() calls handler->setMediaPipeline(m_pipeline) internally.
    }

    // Network video stream receiver (SRT): off unless [stream] is set in the settings
    {
        auto streamHandler = std::make_unique<airshow::StreamHandler>(window.connectionBridge());
        streamHandler->setConfig(airshow::StreamHandler::configFrom(settings));
        streamHandler->setArbiter(&sessionArbiter);
        streamHandler->setSecurityManager(&securityManager);
        protocolManager.addHandler(std::move(streamHandler));
    }

    // Start DLNA advertisement now that DlnaHandler is wired via setDlnaHandler (D-02)
    if (on("dlna") && !upnpAdvertiser.start()) {
        qWarning("DLNA advertisement failed — renderer will not appear in DLNA controllers");
    }

    if (!protocolManager.startAll()) {
        qWarning("One or more protocol handlers failed to start");
    }

    // Web interface on port 7401 — serves landing page with QR code + sender app download
    airshow::WebInterface webInterface(&settings);
    // Check for a bundled sender APK in the app directory, then the data directory
    QString apkPath = appDir + "/sender.apk";
    if (!QFile::exists(apkPath) && QFile::exists(resourceDir + "/sender.apk"))
        apkPath = resourceDir + "/sender.apk";
    webInterface.setApkPath(apkPath);
    if (!webInterface.start()) {
        qWarning("Web interface failed to start on port 7401 — "
                 "landing page will not be available");
    } else {
        // Log the URLs for user convenience
        QStringList ips = QNetworkInterface::allInterfaces()
            .first().addressEntries().isEmpty()
            ? QStringList{} : QStringList{};
        for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
            if (iface.flags().testFlag(QNetworkInterface::IsLoopBack)) continue;
            if (!iface.flags().testFlag(QNetworkInterface::IsUp)) continue;
            for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
                if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol &&
                    !entry.ip().isLoopback()) {
                    qInfo("Web interface: http://%s:7401",
                          qPrintable(entry.ip().toString()));
                }
            }
        }
    }

#ifdef __linux__
    // Ready once the receivers are listening and the first frame is on screen
    // (--background: there is no frame until someone connects).
    if (auto* quickWindow = window.engine()->rootObjects().isEmpty() ||
                parser.isSet(QStringLiteral("background")) ? nullptr
            : qobject_cast<QQuickWindow*>(window.engine()->rootObjects().first())) {
        QObject::connect(quickWindow, &QQuickWindow::frameSwapped, &app,
                         &notifySystemdReady, Qt::SingleShotConnection);
    } else {
        notifySystemdReady();
    }
#endif

    // From here protocol threads must not block on the main thread or on a prompt:
    // handler teardown joins them.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [&] {
        sessionArbiter.beginShutdown();
        securityManager.beginShutdown();
    });
    int result = app.exec();
    sessionArbiter.beginShutdown();
    securityManager.beginShutdown();
    discovery.setWifiDirectSourceHandler(nullptr);  // the handler goes with protocolManager
    webInterface.stop();
    protocolManager.stopAll();
    // No pipeline may deliver frames once the window's video item is gone
    pipeline.setVideoFrameCallback(nullptr);
    pipeline.setYuvFrameCallback(nullptr);
    pipeline.stop();
    discovery.stop();
    upnpAdvertiser.stop();
    airshow::ensureConfigHeader();  // after the last save: QSettings drops comments
    return result;
}

int main(int argc, char* argv[]) {
    const int result = runAirShow(argc, argv);  // every local is destroyed on return
#ifdef _WIN32
    // Windows only: end the process here instead of returning into the CRT's exit.
    // After a refused or failed SRT connection, libsrt.dll's exit-time destructor
    // (srt_cleanup) blocks forever in libwinpthread, waiting to join a worker thread
    // that Windows has already killed, so the process never exits. Everything of ours
    // has been torn down by now, so skipping the DLL unload loses nothing.
    // TODO (TODO.md, "Windows: SRT exit hang"): find the root cause and drop this.
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(result));
#endif
    return result;
}
