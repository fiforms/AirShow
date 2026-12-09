// Network stream receiver: MediaPipeline's SRT pipeline, fed by a loopback sender
// built from GStreamer's own srtsink (the receiver needs no Qt event loop).
#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QUdpSocket>
#include <gst/gst.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "pipeline/MediaPipeline.h"
#include "stream_test_support.h"

using namespace airshow;
using namespace streamtest;
using Event = MediaPipeline::StreamEvent;

namespace {

class StreamEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        qputenv("AIRSHOW_NULL_AUDIO_SINK", "1");  // no sound card on CI
        streamtest::installExitWorkaround();
        if (!gst_is_initialized()) gst_init(nullptr, nullptr);
    }
};
testing::Environment* const streamEnv = testing::AddGlobalTestEnvironment(new StreamEnvironment);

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

// With a YuvFrameCallback the sink takes I420 as decoded: the frames arrive as packed
// planes (the GPU does the colour conversion) and none go through the RGBA callback.
TEST(StreamReceiveTest, DeliversI420ToTheYuvCallback) {
    NEED_ENCODER_PLUGINS();
    const int port = freePort();
    MediaPipeline p;
    std::atomic<int> yuvFrames{0}, rgbaFrames{0}, badFrames{0};
    p.setVideoFrameCallback([&](QImage) { ++rgbaFrames; });
    p.setYuvFrameCallback([&](airshow::YuvFramePtr f) {
        const bool ok = f && !f->isNull() &&
            f->y.width() == (f->width + 3) / 4 && f->y.height() == f->height &&
            f->u.width() == ((f->width + 1) / 2 + 3) / 4 && f->u.height() == (f->height + 1) / 2 &&
            f->v.size() == f->u.size();
        if (!ok) ++badFrames;
        ++yuvFrames;
    });
    ASSERT_TRUE(p.initStreamPipeline(listenerConfig(port)));
    ASSERT_TRUE(p.playStream());
    SrtSender sender(Mode::Listener, port);
    sender.start();
    ASSERT_TRUE(waitFor([&] { return yuvFrames > 5; })) << "no I420 frames delivered";
    EXPECT_EQ(badFrames.load(), 0);
    EXPECT_EQ(rgbaFrames.load(), 0);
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
    QCoreApplication app(argc, argv);  // QImage needs no platform plugin; QGuiApplication would abort at build-time test discovery on headless CI
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
