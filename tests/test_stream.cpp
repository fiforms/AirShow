// Network stream receiver: MediaPipeline's SRT pipeline, fed by a loopback sender
// built from GStreamer's own srtsink (the receiver needs no Qt event loop).
#include <gtest/gtest.h>

#include <QGuiApplication>
#include <QUdpSocket>
#include <gst/gst.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "pipeline/MediaPipeline.h"

using namespace airshow;
using Mode  = MediaPipeline::StreamSourceConfig::Mode;
using Event = MediaPipeline::StreamEvent;

namespace {

class StreamEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        qputenv("AIRSHOW_NULL_AUDIO_SINK", "1");  // no sound card on CI
        if (!gst_is_initialized()) gst_init(nullptr, nullptr);
    }
};
testing::Environment* const streamEnv = testing::AddGlobalTestEnvironment(new StreamEnvironment);

bool waitFor(const std::function<bool()>& done, int timeoutMs = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

// A UDP port nobody is using right now
int freePort() {
    QUdpSocket s;
    EXPECT_TRUE(s.bind(QHostAddress::LocalHost, 0));
    return s.localPort();
}

bool haveElements(std::initializer_list<const char*> names) {
    for (const char* n : names) {
        if (!gst_registry_check_feature_version(gst_registry_get(), n, 1, 0, 0)) return false;
    }
    return true;
}

// videotestsrc (+ audiotestsrc) -> H.264/AAC -> MPEG-TS -> srtsink
class SrtSender {
public:
    SrtSender(Mode receiverMode, int port, const std::string& passphrase = {},
              int keyLength = 16, bool withAudio = false, const std::string& streamId = {}) {
        // The sender takes the opposite role of the receiver
        // (a listening srtsink binds localaddress/localport, not the uri's port)
        const bool senderListens = receiverMode == Mode::Caller;
        std::string sink = senderListens
            ? "srtsink mode=listener localaddress=0.0.0.0 localport=" + std::to_string(port) +
              " wait-for-connection=false"
            : "srtsink mode=caller uri=srt://127.0.0.1:" + std::to_string(port) +
              " wait-for-connection=false";
        if (!passphrase.empty()) {
            sink += " passphrase=\"" + passphrase + "\"" + " pbkeylen=" + std::to_string(keyLength);
        }
        if (!streamId.empty()) sink += " streamid=" + streamId;
        std::string desc =
            "mpegtsmux name=mux ! " + sink + " "
            "videotestsrc is-live=true pattern=ball ! video/x-raw,width=320,height=240,framerate=30/1 ! "
            "x264enc tune=zerolatency speed-preset=ultrafast key-int-max=15 ! h264parse ! mux. ";
        if (withAudio) {
            desc += "audiotestsrc is-live=true ! audioconvert ! avenc_aac ! aacparse ! mux. ";
        }
        GError* err = nullptr;
        m_pipeline = gst_parse_launch(desc.c_str(), &err);
        if (err) { ADD_FAILURE() << "sender: " << err->message; g_error_free(err); }
    }
    ~SrtSender() { stop(); }
    void start() { if (m_pipeline) gst_element_set_state(m_pipeline, GST_STATE_PLAYING); }
    void stop() {
        if (!m_pipeline) return;
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        gst_object_unref(m_pipeline);
        m_pipeline = nullptr;
    }
private:
    GstElement* m_pipeline = nullptr;
};

struct Events {
    std::atomic<int> firstFrame{0}, ended{0}, failed{0}, peers{0};
    std::mutex m;
    std::string peerAddress;
    void attach(MediaPipeline& p) {
        p.setStreamEventCallback([this](Event e, const std::string& detail) {
            switch (e) {
            case Event::PeerConnected: { std::lock_guard<std::mutex> l(m); peerAddress = detail; }
                                       ++peers; break;
            case Event::FirstFrame: ++firstFrame; break;
            case Event::Ended:      ++ended;      break;
            case Event::Failed:     ++failed;     break;
            }
        });
    }
};

MediaPipeline::StreamSourceConfig listenerConfig(int port) {
    MediaPipeline::StreamSourceConfig c;
    c.mode = Mode::Listener;
    c.port = port;
    c.latencyMs = 80;
    return c;
}

} // namespace

#define NEED_ENCODER_PLUGINS() \
    if (!haveElements({"srtsrc", "srtsink", "decodebin", "mpegtsmux", "x264enc", "h264parse", \
                       "tsdemux"})) GTEST_SKIP() << "SRT/x264/MPEG-TS plugins not installed"

TEST(StreamConfigTest, RejectsInvalidSettings) {
    MediaPipeline p;
    auto c = listenerConfig(0);
    EXPECT_FALSE(p.initStreamPipeline(c)) << "port 0";

    c = listenerConfig(9000);
    c.passphrase = "short";
    EXPECT_FALSE(p.initStreamPipeline(c)) << "SRT passphrases are 10-79 characters";

    c.passphrase = "a long enough passphrase";
    c.keyLength = 20;
    EXPECT_FALSE(p.initStreamPipeline(c)) << "key length must be 16, 24 or 32";

    c = listenerConfig(9000);
    c.mode = Mode::Caller;  // no host
    EXPECT_FALSE(p.initStreamPipeline(c)) << "caller needs a host";
}

TEST(StreamConfigTest, StopWithoutStartIsSafe) {
    MediaPipeline p;
    p.stopStream();
    EXPECT_FALSE(p.playStream());
}

TEST(StreamReceiveTest, ListenerShowsUnencryptedStream) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    MediaPipeline p;
    Events ev; ev.attach(p);
    ASSERT_TRUE(p.initStreamPipeline(listenerConfig(port)));
    ASSERT_TRUE(p.playStream());

    SrtSender sender(Mode::Listener, port);
    sender.start();
    ASSERT_TRUE(waitFor([&] { return ev.firstFrame > 0; })) << "no video frame decoded";
    EXPECT_GT(ev.peers.load(), 0);
    {
        std::lock_guard<std::mutex> l(ev.m);
        EXPECT_EQ(ev.peerAddress, "127.0.0.1");
    }
    EXPECT_EQ(ev.failed.load(), 0);
    ASSERT_TRUE(waitFor([&] { return p.streamFramesDecoded() > 10; })) << "stream stalled";
}

TEST(StreamReceiveTest, ListenerPlaysVideoAndAudio) {
    NEED_ENCODER_PLUGINS();
    if (!haveElements({"avenc_aac", "aacparse"})) GTEST_SKIP() << "no AAC encoder";
    const int port = freePort();
    MediaPipeline p;
    Events ev; ev.attach(p);
    ASSERT_TRUE(p.initStreamPipeline(listenerConfig(port)));
    ASSERT_TRUE(p.playStream());

    SrtSender sender(Mode::Listener, port, {}, 16, /*withAudio=*/true);
    sender.start();
    ASSERT_TRUE(waitFor([&] { return p.streamFramesDecoded() > 10; }));
    EXPECT_EQ(ev.failed.load(), 0);
}

TEST(StreamReceiveTest, EncryptedStreamWithMatchingPassphrase) {
    NEED_ENCODER_PLUGINS();
    for (int keyLength : {16, 24, 32}) {
        const int port = freePort();
        MediaPipeline p;
        Events ev; ev.attach(p);
        auto c = listenerConfig(port);
        c.passphrase = "correct horse battery";
        c.keyLength = keyLength;
        ASSERT_TRUE(p.initStreamPipeline(c));
        ASSERT_TRUE(p.playStream());

        SrtSender sender(Mode::Listener, port, "correct horse battery", keyLength);
        sender.start();
        EXPECT_TRUE(waitFor([&] { return ev.firstFrame > 0; }))
            << "AES-" << keyLength * 8 << " stream not shown";
    }
}

TEST(StreamReceiveTest, WrongPassphraseShowsNothing) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    MediaPipeline p;
    Events ev; ev.attach(p);
    auto c = listenerConfig(port);
    c.passphrase = "correct horse battery";
    ASSERT_TRUE(p.initStreamPipeline(c));
    ASSERT_TRUE(p.playStream());

    SrtSender sender(Mode::Listener, port, "wrong passphrase!!");
    sender.start();
    EXPECT_FALSE(waitFor([&] { return ev.firstFrame > 0; }, 4000));
    EXPECT_EQ(p.streamFramesDecoded(), 0u);
}

TEST(StreamReceiveTest, UnencryptedSenderRefusedWhenPassphraseSet) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    MediaPipeline p;
    Events ev; ev.attach(p);
    auto c = listenerConfig(port);
    c.passphrase = "correct horse battery";
    ASSERT_TRUE(p.initStreamPipeline(c));
    ASSERT_TRUE(p.playStream());

    SrtSender sender(Mode::Listener, port);
    sender.start();
    EXPECT_FALSE(waitFor([&] { return ev.firstFrame > 0; }, 4000));
}

TEST(StreamReceiveTest, AcceptCallerCanRefuseASender) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    MediaPipeline p;
    Events ev; ev.attach(p);
    std::atomic<int> asked{0};
    std::string seenAddress;
    auto c = listenerConfig(port);
    c.acceptCaller = [&](const std::string& address, const std::string&) {
        seenAddress = address;
        ++asked;
        return false;
    };
    ASSERT_TRUE(p.initStreamPipeline(c));
    ASSERT_TRUE(p.playStream());

    SrtSender sender(Mode::Listener, port);
    sender.start();
    ASSERT_TRUE(waitFor([&] { return asked > 0; })) << "acceptCaller never asked";
    EXPECT_EQ(seenAddress, "127.0.0.1");
    EXPECT_FALSE(waitFor([&] { return ev.firstFrame > 0; }, 3000));
}

TEST(StreamReceiveTest, AcceptCallerSeesStreamId) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    MediaPipeline p;
    Events ev; ev.attach(p);
    std::mutex m;
    std::string seenId;
    auto c = listenerConfig(port);
    c.acceptCaller = [&](const std::string&, const std::string& id) {
        std::lock_guard<std::mutex> l(m);
        seenId = id;
        return id == "lobby-screen";
    };
    ASSERT_TRUE(p.initStreamPipeline(c));
    ASSERT_TRUE(p.playStream());

    SrtSender sender(Mode::Listener, port, {}, 16, false, "lobby-screen");
    sender.start();
    ASSERT_TRUE(waitFor([&] { return ev.firstFrame > 0; }));
    std::lock_guard<std::mutex> l(m);
    EXPECT_EQ(seenId, "lobby-screen");
}

TEST(StreamReceiveTest, CallerModeConnectsToAServer) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    // The server (here: our test sender) is up first, then we poll it
    SrtSender server(Mode::Caller, port, "correct horse battery");
    server.start();

    MediaPipeline p;
    Events ev; ev.attach(p);
    MediaPipeline::StreamSourceConfig c;
    c.mode = Mode::Caller;
    c.host = "127.0.0.1";
    c.port = port;
    c.passphrase = "correct horse battery";
    c.latencyMs = 80;
    ASSERT_TRUE(p.initStreamPipeline(c));
    ASSERT_TRUE(p.playStream());
    ASSERT_TRUE(waitFor([&] { return ev.firstFrame > 0; })) << "caller mode: no frame";
}

TEST(StreamReceiveTest, CallerModeReportsEndWhenNoServer) {
    NEED_ENCODER_PLUGINS();
    MediaPipeline p;
    Events ev; ev.attach(p);
    MediaPipeline::StreamSourceConfig c;
    c.mode = Mode::Caller;
    c.host = "127.0.0.1";
    c.port = freePort();  // nobody listens
    ASSERT_TRUE(p.initStreamPipeline(c));
    ASSERT_TRUE(p.playStream());
    EXPECT_TRUE(waitFor([&] { return ev.ended > 0 || ev.failed > 0; }, 15000))
        << "no Ended/Failed event";
    EXPECT_EQ(ev.firstFrame.load(), 0);
}

TEST(StreamReceiveTest, SenderStoppingEndsTheStream) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    MediaPipeline p;
    Events ev; ev.attach(p);
    ASSERT_TRUE(p.initStreamPipeline(listenerConfig(port)));
    ASSERT_TRUE(p.playStream());

    SrtSender sender(Mode::Listener, port);
    sender.start();
    ASSERT_TRUE(waitFor([&] { return ev.firstFrame > 0; }));
    sender.stop();
    EXPECT_TRUE(waitFor([&] { return ev.ended > 0; }, 15000))
        << "receiver never noticed the sender left";
    EXPECT_EQ(ev.ended.load(), 1) << "Ended is sent once per session";
}

TEST(StreamReceiveTest, StopTearsDownAndCanRestart) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    MediaPipeline p;
    Events ev; ev.attach(p);
    ASSERT_TRUE(p.initStreamPipeline(listenerConfig(port)));
    ASSERT_TRUE(p.playStream());
    p.stopStream();
    EXPECT_EQ(p.streamPipeline(), nullptr);

    // Same port again: the listening socket must have been released
    ASSERT_TRUE(p.initStreamPipeline(listenerConfig(port)));
    ASSERT_TRUE(p.playStream());
    SrtSender sender(Mode::Listener, port);
    sender.start();
    EXPECT_TRUE(waitFor([&] { return ev.firstFrame > 0; }));
}

int main(int argc, char** argv) {
    QGuiApplication app(argc, argv);  // MediaPipeline.h pulls in QImage
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
