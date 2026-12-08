// RistReceiver: librist receive path — delivery, pre-shared-key encryption, sender
// veto, loss of the sender. Fed by a librist sender with deterministic payloads.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include <gst/gst.h>

#include "protocol/RistReceiver.h"
#include "rist_test_support.h"

using namespace airshow;

#ifdef AIRSHOW_HAVE_RIST
using namespace ristest;

namespace {
constexpr size_t kPacket = 1316;

// 1316 bytes: 4-byte sequence number, then a pattern derived from it
std::vector<uint8_t> makePacket(uint32_t seq) {
    std::vector<uint8_t> p(kPacket);
    p[0] = seq >> 24; p[1] = seq >> 16; p[2] = seq >> 8; p[3] = seq;
    for (size_t i = 4; i < kPacket; ++i) p[i] = uint8_t(seq * 31 + i);
    return p;
}

class Collector {
public:
    std::atomic<int> valid{0}, corrupt{0}, lost{0}, peers{0};
    std::mutex m;
    std::string address;
    bool accept = true;

    RistReceiver::Callbacks callbacks() {
        RistReceiver::Callbacks cb;
        cb.onData = [this](const uint8_t* d, size_t n) {
            if (n != kPacket) { ++corrupt; return; }
            const uint32_t seq = (uint32_t(d[0]) << 24) | (d[1] << 16) | (d[2] << 8) | d[3];
            (std::memcmp(d, makePacket(seq).data(), kPacket) == 0 ? valid : corrupt)++;
        };
        cb.onPeerConnecting = [this](const std::string& a) {
            { std::lock_guard<std::mutex> l(m); address = a; }
            ++peers;
            return accept;
        };
        cb.onPeerLost = [this] { ++lost; };
        return cb;
    }
};

bool waitFor(const std::function<bool()>& done, int timeoutMs = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

int freePort() {
    // librist's Simple Profile uses port and port+1 (RTCP): pick an even port
    static std::atomic<int> next{41000 + int(getpid() % 500) * 10};
    return next.fetch_add(10);
}

// Send packets until stop, from a thread
class Pump {
public:
    explicit Pump(RistSender& s) : m_sender(s), m_thread([this] {
        uint32_t seq = 0;
        while (!m_stop) {
            auto p = makePacket(seq++);
            m_sender.write(p.data(), p.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }) {}
    ~Pump() { m_stop = true; m_thread.join(); }
private:
    RistSender& m_sender;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

RistReceiver::Config listenConfig(int port) {
    RistReceiver::Config c;
    c.listen = true;
    c.port = port;
    c.latencyMs = 200;
    return c;
}
} // namespace

TEST(RistReceiverTest, DeliversUnencryptedMainProfile) {
    const int port = freePort();
    RistReceiver rx; Collector got;
    ASSERT_TRUE(rx.start(listenConfig(port), got.callbacks())) << rx.lastError();
    RistSender tx(true, port);
    ASSERT_TRUE(tx.ok());
    Pump pump(tx);
    ASSERT_TRUE(waitFor([&] { return got.valid > 50; })) << "no data";
    EXPECT_EQ(got.corrupt.load(), 0);
    std::lock_guard<std::mutex> l(got.m);
    EXPECT_EQ(got.address, "127.0.0.1");
}

TEST(RistReceiverTest, DeliversSimpleProfileSender) {
    const int port = freePort();
    RistReceiver rx; Collector got;
    auto c = listenConfig(port);
    c.simpleProfile = true;
    ASSERT_TRUE(rx.start(c, got.callbacks())) << rx.lastError();
    RistSender tx(true, port, {}, 128, RIST_PROFILE_SIMPLE);
    ASSERT_TRUE(tx.ok());
    Pump pump(tx);
    EXPECT_TRUE(waitFor([&] { return got.valid > 50; })) << "Simple Profile sender not received";
}

TEST(RistReceiverTest, EncryptedWithMatchingSecret) {
    for (int aes : {128, 256}) {
        const int port = freePort();
        RistReceiver rx; Collector got;
        auto c = listenConfig(port);
        c.secret = "correct horse battery";
        c.aesType = aes;
        ASSERT_TRUE(rx.start(c, got.callbacks())) << rx.lastError();
        RistSender tx(true, port, "correct horse battery", aes);
        ASSERT_TRUE(tx.ok());
        Pump pump(tx);
        ASSERT_TRUE(waitFor([&] { return got.valid > 50; })) << "AES-" << aes << " not received";
        EXPECT_EQ(got.corrupt.load(), 0) << "AES-" << aes;
    }
}

TEST(RistReceiverTest, WrongSecretDeliversNoValidData) {
    const int port = freePort();
    RistReceiver rx; Collector got;
    auto c = listenConfig(port);
    c.secret = "correct horse battery";
    ASSERT_TRUE(rx.start(c, got.callbacks())) << rx.lastError();
    RistSender tx(true, port, "another wrong secret", 128);
    ASSERT_TRUE(tx.ok());
    Pump pump(tx);
    waitFor([&] { return false; }, 3000);
    EXPECT_EQ(got.valid.load(), 0) << "data decrypted with the wrong secret";
}

TEST(RistReceiverTest, CallbackCanRefuseASender) {
    const int port = freePort();
    RistReceiver rx; Collector got;
    got.accept = false;
    ASSERT_TRUE(rx.start(listenConfig(port), got.callbacks())) << rx.lastError();
    RistSender tx(true, port);
    Pump pump(tx);
    ASSERT_TRUE(waitFor([&] { return got.peers > 0; })) << "never asked";
    waitFor([&] { return false; }, 2000);
    EXPECT_EQ(got.valid.load(), 0);
}

TEST(RistReceiverTest, ReceivesAMulticastGroup) {
    const int port = freePort();
    RistReceiver rx; Collector got;
    auto c = listenConfig(port);
    c.simpleProfile = true;
    c.multicastGroup = "239.255.77.1";
    c.multicastInterface = "lo";
    if (!rx.start(c, got.callbacks())) GTEST_SKIP() << "no multicast here: " << rx.lastError();
    RistSender tx(true, port, {}, 128, RIST_PROFILE_SIMPLE, "239.255.77.1", "lo");
    ASSERT_TRUE(tx.ok());
    Pump pump(tx);
    if (!waitFor([&] { return got.valid > 50; }, 8000)) {
        GTEST_SKIP() << "no multicast delivery on lo (peers asked: " << got.peers << ")";
    }
    EXPECT_GT(got.peers.load(), 0) << "the sender was never offered to onPeerConnecting";
    std::lock_guard<std::mutex> l(got.m);
    std::fprintf(stderr, "multicast sender address: %s\n", got.address.c_str());
}

TEST(RistReceiverTest, ReportsWhenTheSenderGoesAway) {
    const int port = freePort();
    RistReceiver rx; Collector got;
    ASSERT_TRUE(rx.start(listenConfig(port), got.callbacks())) << rx.lastError();
    {
        RistSender tx(true, port);
        Pump pump(tx);
        ASSERT_TRUE(waitFor([&] { return got.valid > 20; }));
    }
    EXPECT_TRUE(waitFor([&] { return got.lost > 0; }, 15000)) << "loss of the sender not reported";
}

TEST(RistReceiverTest, CallerModeConnectsToAServer) {
    const int port = freePort();
    RistSender tx(false, port, "correct horse battery");   // the server listens
    ASSERT_TRUE(tx.ok());
    Pump pump(tx);
    RistReceiver rx; Collector got;
    RistReceiver::Config c;
    c.listen = false;
    c.host = "127.0.0.1";
    c.port = port;
    c.secret = "correct horse battery";
    c.latencyMs = 200;
    ASSERT_TRUE(rx.start(c, got.callbacks())) << rx.lastError();
    EXPECT_TRUE(waitFor([&] { return got.valid > 50; })) << "caller mode received nothing";
}

TEST(RistReceiverTest, StopWithAConnectedSenderIsQuick) {
    // stop() runs on the UI thread: it must not stall it
    const int port = freePort();
    RistReceiver rx; Collector got;
    ASSERT_TRUE(rx.start(listenConfig(port), got.callbacks()));
    RistSender tx(true, port);
    Pump pump(tx);
    ASSERT_TRUE(waitFor([&] { return got.valid > 20; }));
    const auto t0 = std::chrono::steady_clock::now();
    rx.stop();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT_LT(ms, 1000) << "stop() took " << ms << " ms";
}

TEST(RistReceiverTest, StopAfterTheSenderLeftIsQuick) {
    const int port = freePort();
    RistReceiver rx; Collector got;
    ASSERT_TRUE(rx.start(listenConfig(port), got.callbacks()));
    {
        RistSender tx(true, port);
        Pump pump(tx);
        ASSERT_TRUE(waitFor([&] { return got.valid > 20; }));
    }
    ASSERT_TRUE(waitFor([&] { return got.lost > 0; }, 15000));
    const auto t0 = std::chrono::steady_clock::now();
    rx.stop();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT_LT(ms, 1000) << "stop() took " << ms << " ms";
}

TEST(RistReceiverTest, StopIsFinalAndRestartable) {
    const int port = freePort();
    RistReceiver rx; Collector got;
    ASSERT_TRUE(rx.start(listenConfig(port), got.callbacks()));
    EXPECT_TRUE(rx.isRunning());
    rx.stop();
    EXPECT_FALSE(rx.isRunning());
    rx.stop();   // twice is fine
    ASSERT_TRUE(rx.start(listenConfig(port), got.callbacks())) << "port not released: " << rx.lastError();
}
#endif  // AIRSHOW_HAVE_RIST

TEST(RistReceiverConfigTest, ValidatesMulticast) {
    RistReceiver::Config c;
    c.listen = true; c.port = 5000;
    c.multicastGroup = "239.1.1.1";
    EXPECT_EQ(RistReceiver::validate(c), "");
    c.multicastGroup = "ff02::5";
    EXPECT_EQ(RistReceiver::validate(c), "");
    for (const char* bad : {"192.168.1.5", "not-an-address", "0.0.0.0", "127.0.0.1"}) {
        c.multicastGroup = bad;
        EXPECT_NE(RistReceiver::validate(c), "") << bad;
    }
    c.multicastGroup = "239.1.1.1";
    c.listen = false; c.host = "example.com";
    EXPECT_NE(RistReceiver::validate(c), "");
}

TEST(RistReceiverConfigTest, ValidatesSettings) {
    RistReceiver::Config c;
    c.port = 9000;
    EXPECT_TRUE(RistReceiver::validate(c).empty());
    c.port = 0;
    EXPECT_FALSE(RistReceiver::validate(c).empty());
    c.port = 9000; c.listen = false;
    EXPECT_FALSE(RistReceiver::validate(c).empty()) << "caller needs a host";
    c.host = "example.com";
    EXPECT_TRUE(RistReceiver::validate(c).empty());
    c.secret = "short";
    EXPECT_FALSE(RistReceiver::validate(c).empty());
    c.secret = "long enough secret";
    EXPECT_TRUE(RistReceiver::validate(c).empty());
    c.aesType = 192;
    EXPECT_FALSE(RistReceiver::validate(c).empty());
    c.aesType = 256;
    EXPECT_TRUE(RistReceiver::validate(c).empty());
    c.simpleProfile = true;
    EXPECT_FALSE(RistReceiver::validate(c).empty()) << "Simple Profile has no encryption";
    c.secret.clear();
    EXPECT_TRUE(RistReceiver::validate(c).empty());
}

#ifndef AIRSHOW_HAVE_RIST
TEST(RistReceiverConfigTest, WithoutLibristStartFailsClearly) {
    RistReceiver rx;
    RistReceiver::Config c; c.port = 9000;
    EXPECT_FALSE(RistReceiver::available());
    EXPECT_FALSE(rx.start(c, {}));
    EXPECT_FALSE(rx.lastError().empty());
}
#endif
