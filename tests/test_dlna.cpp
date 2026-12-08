#include <gtest/gtest.h>
#include "protocol/DlnaHandler.h"
#include "discovery/UpnpAdvertiser.h"
#include "pipeline/MediaPipeline.h"
#include "ui/ConnectionBridge.h"
#include <gst/gst.h>
#include "security/SecurityManager.h"
#include "settings/AppSettings.h"
#include <QCoreApplication>
#include <QXmlStreamReader>
#include <QSet>
#include <QSettings>
#include <atomic>
#include <memory>
#include <thread>

// Minimal QCoreApplication for Qt tests
// DlnaHandler is a QObject, needs a QCoreApplication instance
class DlnaTestEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        if (!QCoreApplication::instance()) {
            static int argc = 1;
            static const char* argv[] = {"test_dlna"};
            static QCoreApplication app(argc, const_cast<char**>(argv));
        }
        // GStreamer init required for parseTimeString (uses GST_SECOND)
        if (!gst_is_initialized()) {
            gst_init(nullptr, nullptr);
        }
    }
};

// Register the test environment
testing::Environment* const env =
    testing::AddGlobalTestEnvironment(new DlnaTestEnvironment);

// ── DlnaHandler name and lifecycle tests ──────────────────────────────────────

TEST(DlnaHandlerTest, NameReturnsDlna) {
    airshow::ConnectionBridge bridge;
    airshow::DlnaHandler handler(&bridge);
    EXPECT_EQ(handler.name(), "dlna");
}

TEST(DlnaHandlerTest, NotRunningInitially) {
    airshow::ConnectionBridge bridge;
    airshow::DlnaHandler handler(&bridge);
    EXPECT_FALSE(handler.isRunning());
}

TEST(DlnaHandlerTest, StartReturnsTrueAndIsRunning) {
    airshow::ConnectionBridge bridge;
    airshow::DlnaHandler handler(&bridge);
    EXPECT_TRUE(handler.start());
    EXPECT_TRUE(handler.isRunning());
    handler.stop();
}

TEST(DlnaHandlerTest, StopMakesNotRunning) {
    airshow::ConnectionBridge bridge;
    airshow::DlnaHandler handler(&bridge);
    EXPECT_TRUE(handler.start());
    EXPECT_TRUE(handler.isRunning());
    handler.stop();
    EXPECT_FALSE(handler.isRunning());
}

// ── Time parsing tests ────────────────────────────────────────────────────────

TEST(DlnaHandlerTest, ParseTimeStringBasic) {
    // "1:23:45" = 1*3600 + 23*60 + 45 = 5025 seconds
    gint64 expected = (gint64)(1 * 3600 + 23 * 60 + 45) * GST_SECOND;
    EXPECT_EQ(airshow::DlnaHandler::parseTimeString("1:23:45"), expected);
}

TEST(DlnaHandlerTest, ParseTimeStringRejectsOverflowAndNegatives) {
    for (const char* bad : {"99999999999:00:00", "2147483647:59:59", "-1:00:00", "0:-5:00",
                            "0:61:00", "0:00:75", "100000:00:00"})
        EXPECT_EQ(airshow::DlnaHandler::parseTimeString(bad), 0) << bad;
    EXPECT_EQ(airshow::DlnaHandler::parseTimeString("1:02:03"), (3600 + 120 + 3) * GST_SECOND);
}

TEST(DlnaHandlerTest, ParseTimeStringZero) {
    EXPECT_EQ(airshow::DlnaHandler::parseTimeString("0:00:00"), (gint64)0);
}

TEST(DlnaHandlerTest, FormatGstTimeRoundTrip) {
    // 150 seconds = 0:02:30
    gint64 ns = (gint64)150 * GST_SECOND;
    std::string formatted = airshow::DlnaHandler::formatGstTime(ns);
    EXPECT_EQ(formatted, "0:02:30");
    // Round-trip: parse the formatted string back
    gint64 reparsed = airshow::DlnaHandler::parseTimeString(formatted);
    EXPECT_EQ(reparsed, ns);
}

// ── Integration tests: pipeline wiring and handler registration ───────────────

TEST(DlnaHandlerTest, SetPipelineNocrash) {
    // DlnaHandlerSetPipeline: setMediaPipeline must not crash with a valid pipeline ptr
    airshow::ConnectionBridge bridge;
    airshow::DlnaHandler handler(&bridge);
    airshow::MediaPipeline pipeline;
    // Should not crash or throw
    handler.setMediaPipeline(&pipeline);
    SUCCEED();
}

TEST(DlnaHandlerTest, StartStopWithPipeline) {
    // DlnaHandlerStartStop: handler is running after start, not running after stop
    airshow::ConnectionBridge bridge;
    airshow::DlnaHandler handler(&bridge);
    airshow::MediaPipeline pipeline;
    handler.setMediaPipeline(&pipeline);
    EXPECT_TRUE(handler.start());
    EXPECT_TRUE(handler.isRunning());
    handler.stop();
    EXPECT_FALSE(handler.isRunning());
}

// ── Per-session approval policy ───────────────────────────────────────────────

class DlnaApprovalTest : public ::testing::Test {
protected:
    using Kind = airshow::DlnaHandler::ActionKind;

    void SetUp() override {
        clear();
        settings = std::make_unique<airshow::AppSettings>();
        settings->setRequireApproval(true);
        security = std::make_unique<airshow::SecurityManager>(*settings);
        security->setApprovalTimeoutMs(2000);
        handler = std::make_unique<airshow::DlnaHandler>(&bridge);
        handler->setSecurityManager(security.get());
        QObject::connect(security.get(), &airshow::SecurityManager::requestApproval,
                         security.get(),
                         [this](const QString& id, const QString&, const QString&) {
                             ++prompts;
                             security->resolveApproval(id, answer);
                         }, Qt::DirectConnection);
    }
    void TearDown() override {
        handler.reset();
        security.reset();
        settings.reset();
        clear();
    }
    static void clear() { QSettings s; s.remove("security"); s.sync(); }

    // authorizeAction blocks while prompting, so run it off the Qt thread and
    // keep the event loop turning for the queued approval request.
    bool auth(Kind kind, const QString& ip) {
        std::atomic<bool> done{false};
        bool result = false;
        std::thread t([&] { result = handler->authorizeAction(kind, ip, "example.com"); done = true; });
        while (!done) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        t.join();
        return result;
    }

    airshow::ConnectionBridge bridge;
    std::unique_ptr<airshow::AppSettings> settings;
    std::unique_ptr<airshow::SecurityManager> security;
    std::unique_ptr<airshow::DlnaHandler> handler;
    std::atomic<int> prompts{0};
    bool answer = true;
};

TEST(DlnaClassifyTest, ActionKinds) {
    using K = airshow::DlnaHandler::ActionKind;
    for (const char* a : {"GetTransportInfo", "GetPositionInfo", "GetMediaInfo", "GetVolume",
                          "GetMute", "GetProtocolInfo", "GetDeviceCapabilities", "ListPresets"})
        EXPECT_EQ(airshow::DlnaHandler::classifyAction(a), K::Read) << a;
    EXPECT_EQ(airshow::DlnaHandler::classifyAction("SetAVTransportURI"), K::Start);
    for (const char* a : {"Play", "Pause", "Stop", "Seek", "SetVolume", "SetMute", "Next", "Bogus"})
        EXPECT_EQ(airshow::DlnaHandler::classifyAction(a), K::Control) << a;
}

TEST_F(DlnaApprovalTest, ReadsNeverPrompt) {
    EXPECT_TRUE(auth(Kind::Read, "192.168.1.5"));
    EXPECT_EQ(prompts, 0);
}

TEST_F(DlnaApprovalTest, ControlWithoutSessionIsRefusedSilently) {
    EXPECT_FALSE(auth(Kind::Control, "192.168.1.5"));
    EXPECT_EQ(prompts, 0);
}

TEST_F(DlnaApprovalTest, ApprovalLastsForTheRunNotJustOneCast) {
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    EXPECT_TRUE(auth(Kind::Control, "192.168.1.5"));  // e.g. Stop
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));    // next video: no new prompt
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    EXPECT_EQ(prompts, 1);
}

TEST_F(DlnaApprovalTest, EachApprovedIpControlsItsOwnCasts) {
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.9"));
    EXPECT_EQ(prompts, 2);
    EXPECT_TRUE(auth(Kind::Control, "192.168.1.5"));
    EXPECT_TRUE(auth(Kind::Control, "192.168.1.9"));
    EXPECT_FALSE(auth(Kind::Control, "192.168.1.77"));
}

TEST_F(DlnaApprovalTest, StartPromptsOnceThenSessionAllowsControl) {
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    EXPECT_EQ(prompts, 1);
    EXPECT_TRUE(auth(Kind::Control, "192.168.1.5"));
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));  // next track, same session
    EXPECT_EQ(prompts, 1);
}

TEST_F(DlnaApprovalTest, ApprovalIsNeverStored) {
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    EXPECT_FALSE(settings->trustedDevices().contains("192.168.1.5"));
}

TEST_F(DlnaApprovalTest, UnapprovedIpCannotControl) {
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    EXPECT_FALSE(auth(Kind::Control, "192.168.1.9"));
    EXPECT_EQ(prompts, 1);
}

TEST_F(DlnaApprovalTest, DeniedIpIsAskedAgainNextTime) {
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    answer = false;
    EXPECT_FALSE(auth(Kind::Start, "192.168.1.9"));
    EXPECT_FALSE(auth(Kind::Start, "192.168.1.9"));
    EXPECT_EQ(prompts, 3);
    EXPECT_TRUE(auth(Kind::Control, "192.168.1.5"));  // denied start doesn't affect it
}

TEST_F(DlnaApprovalTest, DeniedStartDoesNotCreateSession) {
    answer = false;
    EXPECT_FALSE(auth(Kind::Start, "192.168.1.5"));
    EXPECT_FALSE(auth(Kind::Control, "192.168.1.5"));
}

TEST_F(DlnaApprovalTest, OldTrustEntryIsNotHonoured) {
    settings->addTrustedDevice("192.168.1.5");  // e.g. left by an earlier version
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    EXPECT_EQ(prompts, 1);
}

TEST_F(DlnaApprovalTest, StoppingTheHandlerForgetsApprovals) {
    EXPECT_TRUE(auth(Kind::Start, "192.168.1.5"));
    handler->start();
    handler->stop();
    EXPECT_FALSE(auth(Kind::Control, "192.168.1.5"));
}

// ── DLNA interface selection ──────────────────────────────────────────────────

TEST(UpnpAdvertiserTest, VirtualInterfacesAreSkipped) {
    using A = airshow::UpnpAdvertiser;
    for (const char* n : {"docker0", "veth1a2b3c", "br-0123456789ab", "virbr0", "tun0", "wg0",
                          "tailscale0", "vboxnet0", "podman0"})
        EXPECT_TRUE(A::isVirtualInterfaceName(n)) << n;
    for (const char* n : {"wlp2s0", "wlan0", "eth0", "enp3s0", "eno1", "end0"})
        EXPECT_FALSE(A::isVirtualInterfaceName(n)) << n;
}

// ── Service descriptions (SCPD) ───────────────────────────────────────────────

namespace {
struct ScpdInfo {
    bool wellFormed = false;
    QSet<QString> stateVars;
    // action name -> argument names; related variables referenced by arguments
    QMap<QString, QStringList> actions;
    QSet<QString> related;
};

ScpdInfo parseScpd(const std::string& xml) {
    ScpdInfo r;
    QXmlStreamReader x(QByteArray::fromStdString(xml));
    QString action, arg;
    while (!x.atEnd()) {
        x.readNext();
        if (!x.isStartElement()) continue;
        const QString n = x.name().toString();
        if (n == "stateVariable") {
            x.readNextStartElement();  // <name>
            r.stateVars.insert(x.readElementText());
        } else if (n == "action") {
            x.readNextStartElement();
            action = x.readElementText();
            r.actions[action];
        } else if (n == "argument") {
            x.readNextStartElement();
            r.actions[action] << x.readElementText();
        } else if (n == "relatedStateVariable") {
            r.related.insert(x.readElementText());
        }
    }
    r.wellFormed = !x.hasError();
    return r;
}
} // namespace

TEST(UpnpScpdTest, EveryActionDeclaresItsArgumentsAndTheyResolve) {
    using S = airshow::UpnpAdvertiser::Scpd;
    for (S which : {S::AvTransport, S::RenderingControl, S::ConnectionManager}) {
        const ScpdInfo info = parseScpd(airshow::UpnpAdvertiser::scpdXml(which));
        ASSERT_TRUE(info.wellFormed);
        ASSERT_FALSE(info.actions.isEmpty());
        for (auto it = info.actions.begin(); it != info.actions.end(); ++it)
            EXPECT_FALSE(it.value().isEmpty()) << it.key().toStdString() << " has no arguments";
        for (const QString& v : info.related)
            EXPECT_TRUE(info.stateVars.contains(v)) << v.toStdString() << " is not a state variable";
    }
}

TEST(UpnpScpdTest, KeyActionArguments) {
    const ScpdInfo avt = parseScpd(
        airshow::UpnpAdvertiser::scpdXml(airshow::UpnpAdvertiser::Scpd::AvTransport));
    EXPECT_EQ(avt.actions["SetAVTransportURI"],
              (QStringList{"InstanceID", "CurrentURI", "CurrentURIMetaData"}));
    EXPECT_EQ(avt.actions["Seek"], (QStringList{"InstanceID", "Unit", "Target"}));
    EXPECT_TRUE(avt.actions["GetPositionInfo"].contains("RelTime"));
}
