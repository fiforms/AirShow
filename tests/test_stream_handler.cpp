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
#include "rist_test_support.h"
#include "ui/ConnectionBridge.h"

using namespace airshow;
using namespace streamtest;

static int s_argc = 1;
static const char* s_argv[] = {"test_stream_handler", nullptr};

class StreamHandlerEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        qputenv("AIRSHOW_NULL_AUDIO_SINK", "1");
        streamtest::installExitWorkaround();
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
    c.srtListenPort = port;
    c.srtLatencyMs  = 80;
    return c;
}
} // namespace

// ── Interface and configuration ──────────────────────────────────────────────

TEST(StreamHandlerTest, ConformsToInterface) {
    Fixture f;
    EXPECT_EQ(f.handler.name(), "stream");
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
    c.srtListenPort = 70000;
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());

    c = {};
    c.srtUrl = "srt://studio.example.com:9000";
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
    for (const char* bad : {"studio.example.com:9000", "http://host:9000", "srt://host",
                            "srt://:9000", "rist://host:9000"}) {
        c.srtUrl = bad;
        EXPECT_FALSE(StreamHandler::validate(c).isEmpty()) << bad;
    }

    c = listening(9000);
    c.srtPassphrase = "too short";
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());
    c.srtPassphrase = "long enough passphrase";
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
    c.srtKeyLength = 20;
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());
    for (int ok : {16, 24, 32}) {
        c.srtKeyLength = ok;
        EXPECT_TRUE(StreamHandler::validate(c).isEmpty()) << ok;
    }
}

TEST(StreamHandlerTest, InvalidConfigDoesNotStart) {
    Fixture f;
    auto c = listening(9000);
    c.srtPassphrase = "short";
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
    c.srtPassphrase = "correct horse battery";
    c.srtKeyLength = 32;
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
    c.srtStreamId = "lobby-screen";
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
    c.srtUrl = QString("srt://127.0.0.1:%1").arg(port);
    c.srtLatencyMs = 80;
    c.srtPassphrase = "correct horse battery";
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

// ── RIST ─────────────────────────────────────────────────────────────────────

TEST(StreamHandlerRistTest, ValidatesConfig) {
    StreamHandler::Config c;
    c.ristListenPort = 9000;
    EXPECT_EQ(c.protocol(), StreamHandler::Protocol::Rist);
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());

    c.ristListenPort = 70000;
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());

    c = {};
    c.ristUrl = "rist://studio.example.com:9000";
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
    for (const char* bad : {"studio.example.com:9000", "srt://host:9000", "rist://host",
                            "rist://:9000"}) {
        c.ristUrl = bad;
        EXPECT_FALSE(StreamHandler::validate(c).isEmpty()) << bad;
    }

    c = {};
    c.ristListenPort = 9000;
    c.ristSecret = "too short";
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());
    c.ristSecret = "long enough secret";
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
    c.ristAesType = 192;
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());
    c.ristAesType = 256;
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
    c.ristProfile = "bogus";
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty());
    c.ristProfile = "simple";
    EXPECT_FALSE(StreamHandler::validate(c).isEmpty()) << "Simple Profile has no encryption";
    c.ristSecret.clear();
    EXPECT_TRUE(StreamHandler::validate(c).isEmpty());
}

TEST(StreamHandlerRistTest, ValidatesMulticastConfig) {
    StreamHandler::Config c;
    c.ristListenPort = 9000;
    c.ristMulticastGroup = "239.1.1.1";
    EXPECT_EQ(StreamHandler::validate(c), "");
    c.ristMulticastGroup = "10.0.0.5";
    EXPECT_NE(StreamHandler::validate(c), "");
    c.ristMulticastGroup = "239.1.1.1";
    c.ristMulticastSources = {"10.0.0.5", "192.168.1.0/24", "fd00::1"};
    EXPECT_EQ(StreamHandler::validate(c), "");
    c.ristMulticastSources = {"10.0.0.5", "banana"};
    EXPECT_NE(StreamHandler::validate(c), "");
    c.ristMulticastSources = {"10.0.0.0/99"};
    EXPECT_NE(StreamHandler::validate(c), "");
    // a group needs a listener
    StreamHandler::Config caller;
    caller.ristUrl = "rist://host:9000";
    caller.ristMulticastGroup = "239.1.1.1";
    EXPECT_NE(StreamHandler::validate(caller), "");
}

TEST(StreamHandlerRistTest, MatchesMulticastSources) {
    const QStringList sources = {"10.0.0.5", "192.168.1.0/24"};
    EXPECT_TRUE(StreamHandler::matchesSource(QHostAddress("10.0.0.5"), sources));
    EXPECT_TRUE(StreamHandler::matchesSource(QHostAddress("192.168.1.77"), sources));
    EXPECT_TRUE(StreamHandler::matchesSource(QHostAddress("::ffff:10.0.0.5"), sources));
    EXPECT_FALSE(StreamHandler::matchesSource(QHostAddress("10.0.0.6"), sources));
    EXPECT_FALSE(StreamHandler::matchesSource(QHostAddress("192.168.2.1"), sources));
    EXPECT_FALSE(StreamHandler::matchesSource(QHostAddress("10.0.0.5"), {}));
}

TEST(StreamHandlerRistTest, SrtWinsWhenBothAreConfigured) {
    StreamHandler::Config c;
    c.srtListenPort = 9000;
    c.ristListenPort = 9100;
    EXPECT_EQ(c.protocol(), StreamHandler::Protocol::Srt);
    c.srtListenPort = 0;
    EXPECT_EQ(c.protocol(), StreamHandler::Protocol::Rist);
}

#ifdef AIRSHOW_HAVE_RIST
using namespace ristest;

namespace {
StreamHandler::Config ristListening(int port) {
    StreamHandler::Config c;
    c.ristListenPort = port;
    c.ristLatencyMs = 200;
    return c;
}
} // namespace

TEST(StreamHandlerRistTest, ListenerShowsSenderOnHud) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    f.handler.setConfig(ristListening(port));
    ASSERT_TRUE(f.handler.start());
    EXPECT_TRUE(f.handler.isRunning());

    RistSender tx(true, port);
    ASSERT_TRUE(tx.ok());
    TsSource video(tx);
    video.start();
    ASSERT_TRUE(waitUntil([&] { return f.bridge.isConnected(); })) << "stream never shown";
    EXPECT_EQ(f.bridge.protocol(), "RIST");
    EXPECT_EQ(f.bridge.deviceName(), "127.0.0.1");
    EXPECT_GT(f.pipeline.streamFramesDecoded(), 0u);

    video.stop();
    tx.destroy();
    // librist itself takes 5+ s to call the sender gone; the stall watchdog is faster
    EXPECT_TRUE(waitUntil([&] { return !f.bridge.isConnected(); }, 4500))
        << "HUD still showing a frozen picture";
    f.handler.stop();
}

// Multicast: the source list decides, with no prompt (there is no SecurityManager here,
// so a sender outside the list, or any sender when there is no list, is refused)
TEST(StreamHandlerRistTest, MulticastSourceListDecides) {
    NEED_ENCODER_PLUGINS();
    for (const char* sources : {"203.0.113.9", "", "0.0.0.0/0"}) {
        Fixture f;
        const int port = freePort();
        auto c = ristListening(port);
        c.ristProfile = "simple";
        c.ristMulticastGroup = "239.255.77.2";
        c.ristMulticastInterface = "lo";
        if (*sources) c.ristMulticastSources = {sources};
        f.handler.setConfig(c);
        ASSERT_TRUE(f.handler.start());
        RistSender tx(true, port, {}, 128, RIST_PROFILE_SIMPLE, "239.255.77.2", "lo");
        ASSERT_TRUE(tx.ok());
        TsSource video(tx);
        video.start();
        const bool shown = waitUntil([&] { return f.bridge.isConnected(); }, 6000);
        if (std::string(sources) == "0.0.0.0/0") {
            if (!shown) GTEST_SKIP() << "no multicast delivery here";
            EXPECT_EQ(f.bridge.protocol(), "RIST");
        } else {
            EXPECT_FALSE(shown) << "sender outside the list (or no list, no prompt) was shown";
        }
        f.handler.stop();
    }
}

TEST(StreamHandlerRistTest, EncryptedListener) {
    NEED_ENCODER_PLUGINS();
    for (int aes : {128, 256}) {
        Fixture f;
        const int port = freePort();
        auto c = ristListening(port);
        c.ristSecret = "correct horse battery";
        c.ristAesType = aes;
        f.handler.setConfig(c);
        ASSERT_TRUE(f.handler.start());

        {
            RistSender wrong(true, port, "not the right secret", aes);
            TsSource video(wrong);
            video.start();
            EXPECT_FALSE(waitUntil([&] { return f.bridge.isConnected(); }, 3000))
                << "AES-" << aes << ": picture shown with the wrong secret";
        }
        // A new sender with the right secret: the receiver starts over and takes it
        RistSender right(true, port, "correct horse battery", aes);
        TsSource video(right);
        video.start();
        EXPECT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }, 20000))
            << "AES-" << aes << " stream not shown";
        f.handler.stop();
    }
}

TEST(StreamHandlerRistTest, ListenerTakesTheNextSenderAfterOneLeaves) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    f.handler.setConfig(ristListening(port));
    ASSERT_TRUE(f.handler.start());
    {
        RistSender first(true, port);
        TsSource video(first);
        video.start();
        ASSERT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }));
    }
    ASSERT_TRUE(waitUntil([&] { return !f.bridge.isConnected(); }, 20000));

    RistSender second(true, port);
    TsSource video(second);
    video.start();
    EXPECT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }, 20000))
        << "receiver did not start over for a new sender";
    f.handler.stop();
    EXPECT_FALSE(f.bridge.isConnected());
}

TEST(StreamHandlerRistTest, CallerModeConnectsAndKeepsRetrying) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    StreamHandler::Config c;
    c.ristUrl = QString("rist://127.0.0.1:%1").arg(port);
    c.ristSecret = "correct horse battery";
    c.ristLatencyMs = 200;
    f.handler.setConfig(c);
    ASSERT_TRUE(f.handler.start());   // nobody is serving yet
    EXPECT_FALSE(waitUntil([&] { return f.bridge.isConnected(); }, 1500));

    RistSender server(false, port, "correct horse battery");
    ASSERT_TRUE(server.ok());
    TsSource video(server);
    video.start();
    ASSERT_TRUE(waitUntil([&] { return f.bridge.isConnected(); }, 30000))
        << "caller did not connect to the server";
    EXPECT_EQ(f.bridge.protocol(), "RIST");
    f.handler.stop();
}

TEST(StreamHandlerRistTest, DoesNotTakeTheScreenFromAnotherProtocol) {
    NEED_ENCODER_PLUGINS();
    Fixture f;
    const int port = freePort();
    f.handler.setConfig(ristListening(port));
    ASSERT_TRUE(f.handler.start());
    f.bridge.setConnected(true, "Living Room iPad", "AirPlay");

    RistSender tx(true, port);
    TsSource video(tx);
    video.start();
    EXPECT_FALSE(waitUntil([&] { return f.bridge.protocol() == "RIST"; }, 4000));
    EXPECT_EQ(f.bridge.protocol(), "AirPlay");
    f.handler.stop();
    EXPECT_TRUE(f.bridge.isConnected());
}
#endif  // AIRSHOW_HAVE_RIST
