// StreamHandler: the SRT receiver as a protocol — HUD session, reconnecting,
// admission rules.
#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <gst/gst.h>

#include <functional>

#include "pipeline/MediaPipeline.h"
#include "protocol/StreamHandler.h"
#include "stream_test_support.h"
#include "ui/ConnectionBridge.h"

using namespace airshow;
using namespace streamtest;

static int s_argc = 1;
static const char* s_argv[] = {"test_stream_handler", nullptr};

class StreamHandlerEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        qputenv("AIRSHOW_NULL_AUDIO_SINK", "1");
        if (!QCoreApplication::instance()) {
            new QCoreApplication(s_argc, const_cast<char**>(s_argv));
        }
        if (!gst_is_initialized()) gst_init(nullptr, nullptr);
    }
};
testing::Environment* const handlerEnv =
    testing::AddGlobalTestEnvironment(new StreamHandlerEnvironment);

// Run the Qt event loop until done() or the timeout
static bool waitUntil(const std::function<bool()>& done, int timeoutMs = 10000) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > timeoutMs) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return true;
}

namespace {
struct Fixture {
    ConnectionBridge bridge;
    MediaPipeline    pipeline;
    StreamHandler    handler{&bridge};
    Fixture() {
        handler.setMediaPipeline(&pipeline);
        handler.setRestartDelays(200, 200);
    }
};

StreamHandler::Config listening(int port) {
    StreamHandler::Config c;
    c.listenPort = port;
    c.latencyMs  = 80;
    return c;
}
} // namespace

// ── Interface and configuration ──────────────────────────────────────────────

TEST(StreamHandlerTest, ConformsToInterface) {
    Fixture f;
    EXPECT_EQ(f.handler.name(), "srt");
    EXPECT_FALSE(f.handler.isRunning());
}

TEST(StreamHandlerTest, DisabledByDefaultDoesNotRun) {
    Fixture f;  // no listen port, no url
    EXPECT_TRUE(f.handler.start());
    EXPECT_FALSE(f.handler.isRunning());
    f.handler.stop();
}

TEST(StreamHandlerTest, ValidatesConfig) {
    StreamHandler::Config c;
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty()) << "disabled is fine";

    c = listening(9000);
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
    c.listenPort = 70000;
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());

    c = {};
    c.url = "srt://studio.example.com:9000";
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
    for (const char* bad : {"studio.example.com:9000", "http://host:9000", "srt://host",
                            "srt://:9000", "rist://host:9000"}) {
        c.url = bad;
        EXPECT_FALSE(StreamHandler::validate(c).isEmpty()) << bad;
    }

    c = listening(9000);
    c.passphrase = "too short";
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());
    c.passphrase = "long enough passphrase";
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
    c.keyLength = 20;
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());
    for (int ok : {16, 24, 32}) {
        c.keyLength = ok;
        EXPECT_TRUE(StreamHandler::validate(c).isEmpty()) << ok;
    }
}

TEST(StreamHandlerTest, InvalidConfigDoesNotStart) {
    Fixture f;
    auto c = listening(9000);
    c.passphrase = "short";
    f.handler.setConfig(c);
    EXPECT_FALSE(f.handler.start());
    EXPECT_FALSE(f.handler.isRunning());
}

TEST(StreamHandlerTest, SenderAdmission) {
    // Without a passphrase: local network only. With one: the passphrase is the credential.
    EXPECT_TRUE(StreamHandler::allowSender(QHostAddress("192.168.1.20"), false));
    EXPECT_TRUE(StreamHandler::allowSender(QHostAddress("10.0.0.5"), false));
    EXPECT_TRUE(StreamHandler::allowSender(QHostAddress("127.0.0.1"), false));
    EXPECT_FALSE(StreamHandler::allowSender(QHostAddress("203.0.113.9"), false));
    EXPECT_TRUE(StreamHandler::allowSender(QHostAddress("203.0.113.9"), true));
}

// ── Sessions ─────────────────────────────────────────────────────────────────

TEST(StreamHandlerTest, ListenerShowsSenderOnHud) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    f.handler.setConfig(listening(port));
    ASSERT_TRUE(f.handler.start());
    EXPECT_TRUE(f.handler.isRunning());

    SrtSender sender(Mode::Listener, port);
    sender.start();
    ASSERT_TRUE(waitUntil([&] { return f.bridge.isConnected(); })) << "stream never shown";
    EXPECT_EQ(f.bridge.protocol(), "SRT");
    EXPECT_EQ(f.bridge.deviceName(), "127.0.0.1");

    sender.stop();
    EXPECT_TRUE(waitUntil([&] { return !f.bridge.isConnected(); })) << "HUD not cleared";
    f.handler.stop();
}

TEST(StreamHandlerTest, ListenerTakesTheNextSenderAfterOneLeaves) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    f.handler.setConfig(listening(port));
    ASSERT_TRUE(f.handler.start());

    {
        SrtSender first(Mode::Listener, port);
        first.start();
        ASSERT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }));
    }
    ASSERT_TRUE(waitUntil([&] { return !f.bridge.isConnected(); }));

    SrtSender second(Mode::Listener, port);
    second.start();
    EXPECT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }))
        << "receiver did not start over for a new sender";
    f.handler.stop();
    EXPECT_FALSE(f.bridge.isConnected()) << "stop() must clear the HUD";
}

TEST(StreamHandlerTest, EncryptedListener) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    auto c = listening(port);
    c.passphrase = "correct horse battery";
    c.keyLength = 32;
    f.handler.setConfig(c);
    ASSERT_TRUE(f.handler.start());

    SrtSender wrong(Mode::Listener, port, "not the passphrase", 32);
    wrong.start();
    EXPECT_FALSE(waitUntil([&] { return f.bridge.isConnected(); }, 3000));
    wrong.stop();

    SrtSender right(Mode::Listener, port, "correct horse battery", 32);
    right.start();
    EXPECT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }));
    f.handler.stop();
}

TEST(StreamHandlerTest, StreamIdIsRequiredWhenConfigured) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    auto c = listening(port);
    c.streamId = "lobby-screen";
    f.handler.setConfig(c);
    ASSERT_TRUE(f.handler.start());

    SrtSender wrong(Mode::Listener, port, {}, 16, false, "somebody-else");
    wrong.start();
    EXPECT_FALSE(waitUntil([&] { return f.bridge.isConnected(); }, 3000));
    wrong.stop();

    SrtSender right(Mode::Listener, port, {}, 16, false, "lobby-screen");
    right.start();
    EXPECT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }));
    f.handler.stop();
}

TEST(StreamHandlerTest, DoesNotTakeTheScreenFromAnotherProtocol) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    f.handler.setConfig(listening(port));
    ASSERT_TRUE(f.handler.start());
    f.bridge.setConnected(true, "Living Room iPad", "AirPlay");

    SrtSender sender(Mode::Listener, port);
    sender.start();
    EXPECT_FALSE(waitUntil([&] { return f.bridge.protocol() == "SRT"; }, 3000));
    EXPECT_EQ(f.bridge.protocol(), "AirPlay");
    EXPECT_EQ(f.bridge.deviceName(), "Living Room iPad");
    f.handler.stop();
    EXPECT_TRUE(f.bridge.isConnected()) << "stop() must not clear another protocol's session";
}

TEST(StreamHandlerTest, CallerModeConnectsAndKeepsRetrying) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    StreamHandler::Config c;
    c.url = QString("srt://127.0.0.1:%1").arg(port);
    c.latencyMs = 80;
    c.passphrase = "correct horse battery";
    f.handler.setConfig(c);
    ASSERT_TRUE(f.handler.start());   // nobody is serving yet

    EXPECT_FALSE(waitUntil([&] { return f.bridge.isConnected(); }, 1500));
    SrtSender server(Mode::Caller, port, "correct horse battery");
    server.start();
    ASSERT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }, 20000))
        << "caller did not connect once the server came up";
    EXPECT_EQ(f.bridge.protocol(), "SRT");
    EXPECT_EQ(f.bridge.deviceName(), "127.0.0.1");

    server.stop();
    EXPECT_TRUE(waitUntil([&] { return !f.bridge.isConnected(); }));
    f.handler.stop();
}

TEST(StreamHandlerTest, StopWithoutSenderIsClean) {
    Fixture f;
    f.handler.setConfig(listening(freePort()));
    ASSERT_TRUE(f.handler.start());
    f.handler.stop();
    EXPECT_FALSE(f.handler.isRunning());
    EXPECT_FALSE(f.bridge.isConnected());
}
