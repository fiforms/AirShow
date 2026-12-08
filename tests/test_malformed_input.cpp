// Malformed-input and concurrency regression tests (security review, Dec 2026).
//
// Every test here feeds something a hostile or broken peer on the LAN could send
// (or a value that does not fit the length field it is written into) and checks
// that AirShow neither corrupts memory nor hangs nor buffers without bound.
// See docs/security-review.md for the findings each test documents.
//
// Run under AddressSanitizer/UBSan to get value out of the parser tests:
//   cmake -S . -B build/asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
//     -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
//     -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
//     -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
//     -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,undefined"
//   ninja -C build/asan test_malformed_input && build/asan/tests/test_malformed_input
//
// Tests named *_KnownBug_* fail on the code as reviewed; they turn green once the
// fix suggested in docs/security-review.md lands.

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSslSocket>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QThread>
#include <QUdpSocket>
#include <QtEndian>
#include <gst/gst.h>

#include <atomic>
#include <memory>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>

#if defined(__SANITIZE_ADDRESS__)
#  define AIRSHOW_ASAN 1
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define AIRSHOW_ASAN 1
#  endif
#endif
#ifdef AIRSHOW_ASAN
extern "C" size_t __sanitizer_get_current_allocated_bytes();
#elif defined(__GLIBC__)
#  include <malloc.h>
#endif

#include "cast/CastAuth.h"
#include "cast/CastReceiver.h"
#include "cast/CastReceiverHost.h"
#include "cast/CastStreamingOffer.h"
#include "cast/CastStreamingReceiver.h"
#include "cast_channel.pb.h"
#include "protocol/CastCredentials.h"
#include "discovery/DnsMessage.h"
#include "discovery/WifiDirectBeacon.h"
#include "protocol/AirShowHandler.h"
#include "protocol/SessionArbiter.h"
#include "security/SecurityManager.h"
#include "settings/AppSettings.h"
#include "web/WebInterface.h"
#include <QTemporaryDir>
#include <QFile>

using namespace airshow;
namespace dns = airshow::dns;

namespace {

// ── Environment / helpers ────────────────────────────────────────────────────

int s_argc = 1;
const char* s_argv[] = {"test_malformed_input", nullptr};

class Env : public ::testing::Environment {
public:
    void SetUp() override {
        QStandardPaths::setTestModeEnabled(true);  // keep QSettings out of ~/.config
        QCoreApplication::setOrganizationName(QStringLiteral("AirShowTest"));
        QCoreApplication::setApplicationName(QStringLiteral("MalformedInput"));
        if (!QCoreApplication::instance())
            new QCoreApplication(s_argc, const_cast<char**>(s_argv));
        if (!gst_is_initialized()) gst_init(nullptr, nullptr);
    }
};
testing::Environment* const kEnv = testing::AddGlobalTestEnvironment(new Env);

template <typename Pred> bool spinUntil(Pred pred, int ms) {
    QElapsedTimer t;
    t.start();
    while (!pred() && t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    return pred();
}

void spinFor(int ms) { spinUntil([] { return false; }, ms); }

// Some bugs make the code under test spin forever on the thread the test runs
// on. The watchdog turns that into a clear, fast failure instead of a ctest
// timeout with no explanation.
class HangWatchdog {
public:
    HangWatchdog(const char* what, int ms) : m_thread([this, what, ms] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (!m_done && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!m_done) {
            std::fprintf(stderr, "\n*** HANG: %s did not return within %d ms — "
                                 "the receiver thread is stuck (see docs/security-review.md)\n",
                         what, ms);
            std::fflush(stderr);
            std::_Exit(3);
        }
    }) {}
    ~HangWatchdog() { m_done = true; m_thread.join(); }

private:
    std::atomic<bool> m_done{false};
    std::thread m_thread;
};

size_t heapInUse() {
#ifdef AIRSHOW_ASAN
    return __sanitizer_get_current_allocated_bytes();
#elif defined(__GLIBC__)
    return mallinfo2().uordblks;
#else
    return 0;
#endif
}

void put16(QByteArray& b, uint16_t v) { b.append(char(v >> 8)); b.append(char(v)); }
void put32(QByteArray& b, uint32_t v) { put16(b, uint16_t(v >> 16)); put16(b, uint16_t(v)); }
void put64(QByteArray& b, uint64_t v) { put32(b, uint32_t(v >> 32)); put32(b, uint32_t(v)); }

std::vector<uint8_t> bytes(std::initializer_list<int> v) {
    std::vector<uint8_t> out;
    for (int b : v) out.push_back(uint8_t(b));
    return out;
}

std::optional<dns::Message> parseVec(const std::vector<uint8_t>& v) {
    return dns::parse(v.data(), v.size());
}

// A realistic mDNS answer: PTR + SRV + TXT + A + NSEC, with compression.
std::vector<uint8_t> sampleResponse() {
    dns::Message m;
    m.flags = dns::kFlagResponse | dns::kFlagAuthoritative;
    const dns::Name svc = dns::parseName("_airplay._tcp.local");
    dns::Name inst = svc;
    inst.insert(inst.begin(), "Living Room");
    const dns::Name host = dns::parseName("airshow.local");
    m.answers.push_back(dns::makePtr(svc, inst, 4500));
    m.answers.push_back(dns::makeSrv(inst, 7000, host, 120));
    m.answers.push_back(dns::makeTxt(inst, {"deviceid=AA:BB:CC:DD:EE:FF", "features=0x5A7FFFF7,0x1E",
                                            "model=AppleTV3,2", "pk=abcdef"}, 4500));
    m.additionals.push_back(dns::makeA(host, 0xC0A80102, 120));
    m.additionals.push_back(dns::makeNsec(host, {dns::kA}, 120));
    dns::Question q;
    q.name = svc;
    q.type = dns::kPtr;
    m.questions.push_back(q);
    return dns::serialize(m);
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// DNS / mDNS wire parser (UDP 5353 — anyone on the LAN, unauthenticated)
// ═════════════════════════════════════════════════════════════════════════════

TEST(DnsParse, RejectsTruncatedHeaderAndCountsWithoutData) {
    for (size_t n = 0; n < 12; ++n) {
        std::vector<uint8_t> v(n, 0);
        EXPECT_FALSE(dns::parse(v.data(), v.size())) << n;
    }
    // Header claims 65535 of every section but carries no body.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0x84, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF})));
}

TEST(DnsParse, RejectsCompressionPointerLoops) {
    // Question name at 12 is a pointer to itself.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xC0, 12, 0, 1, 0, 1})));
    // Two pointers pointing at each other.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                                 0xC0, 14, 0xC0, 12, 0, 1, 0, 1})));
    // A label followed by a pointer back to the start: a name that grows forever.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                                 1, 'a', 0xC0, 12, 0, 1, 0, 1})));
}

TEST(DnsParse, RejectsPointersAndLabelsPastTheEnd) {
    // Pointer to offset 0x3FFF in an 18-byte packet.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0, 1, 0, 1})));
    // Pointer whose second byte is missing.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xC0})));
    // Label of 63 bytes with only 3 present.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 63, 'a', 'b', 'c'})));
    // Extended label types 0x40 / 0x80 are refused.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0x41, 'a', 0, 0, 1, 0, 1})));
    EXPECT_FALSE(parseVec(bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0x81, 'a', 0, 0, 1, 0, 1})));
}

TEST(DnsParse, RejectsNamesLongerThan255Bytes) {
    std::vector<uint8_t> v = bytes({0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0});
    for (int i = 0; i < 5; ++i) {   // 5 * 64 = 320 bytes of name
        v.push_back(63);
        v.insert(v.end(), 63, 'x');
    }
    v.push_back(0);
    v.insert(v.end(), {0, 1, 0, 1});
    EXPECT_FALSE(parseVec(v));
}

TEST(DnsParse, RejectsRdlengthBeyondThePacket) {
    // One answer: root name, type TXT, class IN, ttl, rdlength 0xFFFF, 2 bytes of rdata.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0x84, 0, 0, 0, 0, 1, 0, 0, 0, 0,
                                 0, 0, 16, 0, 1, 0, 0, 0, 10, 0xFF, 0xFF, 1, 'a'})));
    // SRV with rdlength 6 (no room for a target name).
    EXPECT_FALSE(parseVec(bytes({0, 0, 0x84, 0, 0, 0, 0, 1, 0, 0, 0, 0,
                                 0, 0, 33, 0, 1, 0, 0, 0, 10, 0, 6, 0, 0, 0, 0, 0x1B, 0x58})));
    // PTR whose target runs past its rdlength.
    EXPECT_FALSE(parseVec(bytes({0, 0, 0x84, 0, 0, 0, 0, 1, 0, 0, 0, 0,
                                 0, 0, 12, 0, 1, 0, 0, 0, 10, 0, 1, 3, 'a', 'b', 'c', 0})));
}

TEST(DnsParse, SurvivesMutationFuzzing) {
    // Deterministic mutation fuzzing of a valid response. Under ASan any
    // out-of-bounds read in readName/readRecord aborts the test.
    const std::vector<uint8_t> seed = sampleResponse();
    ASSERT_TRUE(parseVec(seed));
    std::mt19937 rng(0xA125);
    size_t accepted = 0;
    for (int iter = 0; iter < 200000; ++iter) {
        std::vector<uint8_t> v = seed;
        const int edits = 1 + int(rng() % 8);
        for (int e = 0; e < edits; ++e) {
            switch (rng() % 5) {
            case 0: v[rng() % v.size()] = uint8_t(rng()); break;              // byte flip
            case 1: v[rng() % v.size()] ^= uint8_t(1u << (rng() % 8)); break;  // bit flip
            case 2: v.resize(rng() % (v.size() + 1)); break;                    // truncate
            case 3: {                                                           // plant a pointer
                if (v.size() < 2) break;
                const size_t at = rng() % (v.size() - 1);
                v[at] = uint8_t(0xC0 | (rng() & 0x3F));
                v[at + 1] = uint8_t(rng());
                break;
            }
            case 4: v.insert(v.begin() + long(rng() % (v.size() + 1)), uint8_t(rng())); break;
            }
            if (v.empty()) break;
        }
        // Copy into an exactly sized heap buffer so ASan sees any read past the end.
        std::unique_ptr<uint8_t[]> exact(new uint8_t[v.size() ? v.size() : 1]);
        std::copy(v.begin(), v.end(), exact.get());
        if (auto m = dns::parse(exact.get(), v.size())) {
            ++accepted;
            // Whatever parses must also re-serialise and compare without crashing.
            (void)dns::serialize(*m);
            for (const auto& r : m->answers) (void)r.canonicalRdata();
        }
    }
    EXPECT_GT(accepted, 0u);  // the fuzzer reached the record parsers
}

// ── Serialiser: values that do not fit their length fields ──────────────────

TEST(DnsSerialize, TxtRdataLongerThan65535WrapsRdlength) {
    // 300 entries * 251 bytes = 75 300 bytes of TXT rdata: more than the 16-bit
    // RDLENGTH can hold. The serialiser writes rdlength & 0xFFFF, so the packet
    // it produces is corrupt (a peer reads the tail of the TXT as more records).
    std::vector<std::string> entries(300, "k=" + std::string(248, 'v'));
    dns::Message m;
    m.flags = dns::kFlagResponse;
    m.answers.push_back(dns::makeTxt(dns::parseName("big._airplay._tcp.local"), entries, 120));
    ASSERT_GT(m.answers[0].rdata.size(), 65535u);

    const auto wire = dns::serialize(m);
    const auto back = dns::parse(wire.data(), wire.size());
    // Either refuse to emit the record or emit it intact; never emit garbage.
    const bool dropped = back && back->answers.empty();
    const bool intact  = back && back->answers.size() == 1 &&
                         back->answers[0].rdata == m.answers[0].rdata;
    EXPECT_TRUE(dropped || intact)
        << "serialize() wrote a " << m.answers[0].rdata.size()
        << "-byte rdata with a 16-bit length; parse " << (back ? "misread it" : "rejected it");
}

TEST(DnsSerialize, NameLongerThan255BytesIsEmitted) {
    // Labels are cut at 63 bytes but the 255-byte name limit is not enforced,
    // so the serialiser emits names its own parser (and every other resolver) rejects.
    dns::Name name;
    for (int i = 0; i < 6; ++i) name.push_back(std::string(70, char('a' + i)));
    name.push_back("local");
    dns::Message m;
    m.flags = dns::kFlagResponse;
    m.answers.push_back(dns::makeA(name, 0x7F000001, 120));
    const auto wire = dns::serialize(m);
    EXPECT_TRUE(dns::parse(wire.data(), wire.size()))
        << "serialize() produced a message parse() refuses (name > 255 bytes)";
}

TEST(DnsSerialize, TxtEntriesOver255BytesAreDropped) {
    const auto r = dns::makeTxt(dns::parseName("x.local"),
                                {std::string(256, 'a'), "ok=1", std::string(65537, 'b')}, 1);
    ASSERT_EQ(r.rdata.size(), 5u);  // only "ok=1"
    EXPECT_EQ(r.rdata[0], 4);
}

TEST(DnsSerialize, CountsMatchWhenARecordIsLeftOut) {
    dns::Name longName;
    for (int i = 0; i < 6; ++i) longName.push_back(std::string(70, char('a' + i)));
    dns::Message m;
    m.flags = dns::kFlagResponse;
    m.answers.push_back(dns::makeA(dns::parseName("ok.local"), 0x01020304, 120));
    m.answers.push_back(dns::makeA(longName, 0x7F000001, 120));
    m.additionals.push_back(dns::makePtr(dns::parseName("_x._tcp.local"), longName, 120));
    const auto wire = dns::serialize(m);
    const auto back = dns::parse(wire.data(), wire.size());
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(back->answers.size(), 1u);
    EXPECT_TRUE(back->additionals.empty());
}

// ═════════════════════════════════════════════════════════════════════════════
// Wi-Fi Direct / MS-MICE information elements
// ═════════════════════════════════════════════════════════════════════════════

TEST(WifiDirectIe, ParseWfdRtspPortHandlesTruncationAndHugeLengths) {
    auto port = [](std::initializer_list<int> v) {
        QByteArray b;
        for (int x : v) b.append(char(x));
        return WifiDirectBeacon::parseWfdRtspPort(b);
    };
    EXPECT_EQ(port({}), 0);
    EXPECT_EQ(port({0}), 0);
    EXPECT_EQ(port({0, 0}), 0);
    EXPECT_EQ(port({0, 0, 6, 0, 0x11, 0x1C}), 0);           // claims 6, has 3
    EXPECT_EQ(port({0, 0xFF, 0xFF, 0, 0x11, 0x1C, 0x44}), 0);  // 65535-byte claim
    EXPECT_EQ(port({0, 0, 2, 0, 0x11}), 0);                 // too short for a port
    EXPECT_EQ(port({1, 0xFF, 0xFF}), 0);                    // other subelement, huge length
    EXPECT_EQ(port({0, 0, 6, 0, 0x11, 0x1C, 0x44, 0, 50}), 7236);
    EXPECT_EQ(port({5, 0, 1, 9, 0, 0, 6, 0, 0x11, 0x1C, 0x44, 0, 50}), 7236);

    std::mt19937 rng(7);
    for (int i = 0; i < 100000; ++i) {
        const int n = int(rng() % 40);
        std::unique_ptr<char[]> buf(new char[size_t(n) + 1]);
        for (int j = 0; j < n; ++j) buf[size_t(j)] = char(rng());
        (void)WifiDirectBeacon::parseWfdRtspPort(QByteArray::fromRawData(buf.get(), n));
    }
}

TEST(WifiDirectIe, HostNameOver65535BytesWrapsAttributeLength) {
    // The Host Name attribute has a 16-bit length. A 65 537-byte name is written
    // with length 65537 & 0xFFFF = 1 followed by all 65 537 bytes, so a parser
    // reads 1 byte of name and treats the remaining 65 536 as further attributes.
    const QString host(65537, QLatin1Char('h'));
    const QByteArray ext = WifiDirectBeacon::buildMiceVendorExtension(host);
    // OUI(3) + capability attr(2+2+1) + host attr header(2+2) = 12 bytes, then the name.
    ASSERT_GE(ext.size(), 12);
    const uint16_t declared = qFromBigEndian<quint16>(ext.constData() + 10);
    EXPECT_EQ(qsizetype(declared), ext.size() - 12)
        << "declared host-name length " << declared << " but " << (ext.size() - 12)
        << " bytes follow — the name must be truncated or refused";
}

TEST(WifiDirectIe, HostNameTruncationKeepsWholeCharacters) {
    // 3-byte characters: 65 535 is a multiple of 3, so use a 2-byte one to force a cut mid-character.
    QString host(1, QChar(0x00E9));                 // é, 2 bytes
    host += QString(32767, QChar(0x00E9));          // 65 534 bytes, then one more é would end at 65 536
    host += QString(5, QChar(0x00E9));
    const QByteArray ext = WifiDirectBeacon::buildMiceVendorExtension(host);
    const uint16_t declared = qFromBigEndian<quint16>(ext.constData() + 10);
    EXPECT_EQ(qsizetype(declared), ext.size() - 12);
    EXPECT_FALSE(QString::fromUtf8(ext.mid(12)).contains(QChar::ReplacementCharacter));
}

// ═════════════════════════════════════════════════════════════════════════════
// AirShow companion protocol (TCP 7400)
// ═════════════════════════════════════════════════════════════════════════════

namespace {

QByteArray helloLine() {
    QJsonObject o{{"type", "HELLO"}, {"version", 1}, {"deviceName", "fuzz"}};
    return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
}

QByteArray frameHeader(uint8_t type, uint32_t len) {
    QByteArray h;
    h.append(char(type));
    h.append(char(0));
    put32(h, len);
    put64(h, 0);
    put16(h, 0);
    return h;
}

struct AirShowClient {
    QTcpSocket sock;
    bool connect() {
        sock.connectToHost(QStringLiteral("127.0.0.1"), AirShowHandler::kAirShowPort);
        return sock.waitForConnected(2000);
    }
    bool handshake() {
        sock.write(helloLine());
        sock.flush();
        return spinUntil([&] { return sock.canReadLine(); }, 2000);
    }
    bool closedWithin(int ms) {
        return spinUntil([&] { return sock.state() == QAbstractSocket::UnconnectedState; }, ms);
    }
};

} // namespace

TEST(AirShowFraming, ParseFrameHeaderRejectsShortInput) {
    AirShowHandler::FrameHeader h{};
    for (int n = 0; n < AirShowHandler::kFrameHeaderSize; ++n)
        EXPECT_FALSE(AirShowHandler::parseFrameHeader(QByteArray(n, '\xFF'), h)) << n;
}

TEST(AirShowFraming, ZeroLengthAndKeepaliveFramesAreHarmless) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    for (int i = 0; i < 100; ++i) c.sock.write(frameHeader(AirShowHandler::kTypeKeepalive, 0));
    c.sock.write(frameHeader(0x7F, 3) + "abc");  // unknown type with a payload
    c.sock.flush();
    spinFor(200);
    EXPECT_EQ(c.sock.state(), QAbstractSocket::ConnectedState);
    handler.stop();
}

// Length 0xFFFFFFF0: static_cast<int>(len) = -16, so header+len = 0. The loop in
// handleStreamingData() removes 0 bytes and never makes progress: the Qt main
// thread (UI, every other protocol) spins forever. One 16-byte packet, no auth.
TEST(AirShowFraming, LengthNearUint32MaxHangsMainThread) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    c.sock.write(frameHeader(AirShowHandler::kTypeVideoNal, 0xFFFFFFF0u));
    c.sock.flush();
    {
        HangWatchdog dog("AirShowHandler::handleStreamingData with length 0xFFFFFFF0", 3000);
        spinFor(300);
    }
    EXPECT_TRUE(c.closedWithin(1000)) << "a frame length above the protocol maximum must drop the client";
    handler.stop();
}

// Length 0x80000000: header+len overflows int (UB) and goes negative.
TEST(AirShowFraming, LengthWithHighBitSetIsNotRejected) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    c.sock.write(frameHeader(AirShowHandler::kTypeAudio, 0x80000000u) + QByteArray(64, 'x'));
    c.sock.flush();
    {
        HangWatchdog dog("AirShowHandler::handleStreamingData with length 0x80000000", 3000);
        spinFor(300);
    }
    EXPECT_TRUE(c.closedWithin(1000));
    handler.stop();
}

// Length 0x7FFFFFEF is "valid" today: the receiver waits for 2 GiB of payload,
// buffering whatever arrives. A frame larger than any sane NAL unit must drop
// the client instead.
TEST(AirShowFraming, HugeDeclaredLengthIsBufferedWithoutLimit) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    c.sock.write(frameHeader(AirShowHandler::kTypeVideoNal, 0x7FFFFFEFu));
    const QByteArray chunk(1 << 20, 'z');
    for (int i = 0; i < 16 && c.sock.state() == QAbstractSocket::ConnectedState; ++i) {
        c.sock.write(chunk);
        spinFor(20);
    }
    EXPECT_TRUE(c.closedWithin(1500)) << "receiver accepted a 2 GiB frame header";
    handler.stop();
}

TEST(AirShowHandshake, HelloWithoutNewlineIsBufferedWithoutLimit) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    const QByteArray chunk(1 << 20, '{');
    for (int i = 0; i < 16 && c.sock.state() == QAbstractSocket::ConnectedState; ++i) {
        c.sock.write(chunk);
        spinFor(20);
    }
    EXPECT_TRUE(c.closedWithin(1500)) << "16 MiB handshake line without '\\n' was accepted";
    handler.stop();
}

TEST(AirShowHandshake, MalformedHelloDisconnects) {
    const QByteArray bad[] = {
        "\n", "null\n", "[]\n", "{\"type\":\"HELLO\"}\n", "{\"type\":\"HELLO\",\"version\":2}\n",
        QByteArray("{\"type\":\"HELLO\",\"version\":1,\"deviceName\":\"") + QByteArray(70000, 'n') + "\"\n",
        QByteArray("\xff\xfe\x00\x01\n", 5),
    };
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    for (const QByteArray& b : bad) {
        AirShowClient c;
        ASSERT_TRUE(c.connect());
        c.sock.write(b);
        c.sock.flush();
        EXPECT_TRUE(c.closedWithin(1500)) << b.left(40).toStdString();
    }
    handler.stop();
}

// The handler stores the SecurityManager but never asks it: with approval set
// to "known devices only" and nothing trusted, a stranger still gets the screen.
TEST(AirShowHandshake, SecurityManagerIsNeverConsulted) {
    AppSettings settings;
    SecurityManager security(settings);
    security.setApprovalMode(SecurityManager::ApprovalMode::KnownOnly);
    AirShowHandler handler(nullptr);
    handler.setSecurityManager(&security);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    c.sock.write(helloLine());
    c.sock.flush();
    spinUntil([&] { return c.sock.canReadLine() || c.sock.state() != QAbstractSocket::ConnectedState; }, 2000);
    const QByteArray reply = c.sock.readLine();
    EXPECT_FALSE(reply.contains("HELLO_ACK")) << "unapproved sender was admitted: " << reply.toStdString();
    handler.stop();
}

// An approved sender: mode "Settings" with requireApproval off decides without
// a prompt, so the sender still gets HELLO_ACK.
TEST(AirShowHandshake, ApprovedSenderStillGetsHelloAck) {
    AppSettings settings;
    settings.setRequireApproval(false);
    SecurityManager security(settings);
    security.setApprovalMode(SecurityManager::ApprovalMode::Settings);
    AirShowHandler handler(nullptr);
    handler.setSecurityManager(&security);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    EXPECT_TRUE(c.sock.readLine().contains("HELLO_ACK"));
    handler.stop();
    settings.setRequireApproval(true);  // restore the default for later tests
}

// ═════════════════════════════════════════════════════════════════════════════
// Google Cast channel (TLS 8009) and Cast Streaming (UDP)
// ═════════════════════════════════════════════════════════════════════════════

namespace {

class QuietHost : public cast::CastReceiverHost {
public:
    bool canDecode(const std::string&) override { return true; }
    bool playUrl(const QString&, bool, double, std::function<void(bool)>) override { return false; }
    void setPaused(bool) override {}
    bool startStream(const std::string&, const std::string&) override { return true; }
    void pushVideoFrame(const uint8_t*, size_t, bool) override {}
    void pushAudioFrame(const uint8_t*, size_t) override {}
    void stopStream() override {}
    void requestApproval(const QString&, const QHostAddress&, std::function<void(bool)>) override {
        ++approvalRequests;  // never answered: like a prompt nobody is looking at
    }
    int approvalRequests = 0;
};

const cast::CastAuthCredentials& castCreds() {
    static const cast::CastAuthCredentials empty;
    const auto& c = airshow::castCredentials();
    return c ? *c : empty;
}

bool connectTls(QSslSocket& sock, uint16_t port) {
    sock.setPeerVerifyMode(QSslSocket::VerifyNone);
    sock.connectToHostEncrypted(QStringLiteral("127.0.0.1"), port);
    return spinUntil([&] { return sock.isEncrypted(); }, 5000);
}

} // namespace

// The Cast channel accepts any 32-bit length prefix. Chromium/openscreen cap a
// CastMessage at 64 KiB; AirShow buffers up to 4 GiB per connection, before
// device auth or approval, for as many connections as a peer opens.
TEST(CastFraming, LengthPrefixAbove64KiBClosesConnection) {
    const auto& creds = castCreds();
    if (!creds.isAvailableAt(uint64_t(QDateTime::currentSecsSinceEpoch())))
        GTEST_SKIP() << "built-in Cast credentials unavailable";
    QuietHost host;
    cast::CastReceiver receiver(&host, creds);
    constexpr uint16_t kPort = 18109;
    ASSERT_TRUE(receiver.start(kPort));
    QSslSocket sock;
    ASSERT_TRUE(connectTls(sock, kPort)) << qPrintable(sock.errorString());

    QByteArray hdr;
    put32(hdr, 0xFFFFFFFFu);
    sock.write(hdr);
    const QByteArray chunk(1 << 20, 'c');
    for (int i = 0; i < 8 && sock.state() == QAbstractSocket::ConnectedState; ++i) {
        sock.write(chunk);
        spinFor(30);
    }
    EXPECT_TRUE(spinUntil([&] { return sock.state() == QAbstractSocket::UnconnectedState; }, 2000))
        << "receiver kept buffering a 4 GiB Cast message";
    receiver.stop();
}

TEST(CastFraming, GarbageProtobufsAreIgnored) {
    const auto& creds = castCreds();
    if (!creds.isAvailableAt(uint64_t(QDateTime::currentSecsSinceEpoch())))
        GTEST_SKIP() << "built-in Cast credentials unavailable";
    QuietHost host;
    cast::CastReceiver receiver(&host, creds);
    constexpr uint16_t kPort = 18110;
    ASSERT_TRUE(receiver.start(kPort));
    QSslSocket sock;
    ASSERT_TRUE(connectTls(sock, kPort));

    std::mt19937 rng(99);
    for (int i = 0; i < 2000; ++i) {
        QByteArray body;
        const int n = int(rng() % 300);
        for (int j = 0; j < n; ++j) body.append(char(rng()));
        QByteArray msg;
        put32(msg, uint32_t(body.size()));
        sock.write(msg + body);
    }
    // Valid envelope, hostile contents: binary deviceauth with a garbage payload,
    // JSON payloads that are not objects, and an enormous namespace string.
    extensions::api::cast_channel::CastMessage m;
    m.set_protocol_version(extensions::api::cast_channel::CastMessage::CASTV2_1_0);
    m.set_source_id(std::string(60000, 's'));
    m.set_destination_id("receiver-0");
    m.set_namespace_("urn:x-cast:com.google.cast.tp.deviceauth");
    m.set_payload_type(extensions::api::cast_channel::CastMessage::BINARY);
    m.set_payload_binary(std::string("\x0a\xff\xff\xff\xff\x0f", 6));
    std::string s;
    m.SerializeToString(&s);
    QByteArray framed;
    put32(framed, uint32_t(s.size()));
    sock.write(framed + QByteArray::fromStdString(s));
    for (const char* json : {"[]", "1", "\"x\"", "{\"type\":[]}", "{\"type\":\"LAUNCH\",\"appId\":{}}"}) {
        m.set_namespace_("urn:x-cast:com.google.cast.receiver");
        m.set_source_id("sender-0");
        m.set_payload_type(extensions::api::cast_channel::CastMessage::STRING);
        m.set_payload_utf8(json);
        m.SerializeToString(&s);
        QByteArray f;
        put32(f, uint32_t(s.size()));
        sock.write(f + QByteArray::fromStdString(s));
    }
    spinFor(500);
    receiver.stop();
    SUCCEED();  // reaching here without an ASan report is the assertion
}

// Before approval, every LAUNCH/CONNECT is serialised into m_heldMessages with
// no cap and no timeout, so an unapproved peer can grow receiver memory freely.
TEST(CastApproval, HeldMessagesAreBoundedAndPeerIsDropped) {
    const auto& creds = castCreds();
    if (!creds.isAvailableAt(uint64_t(QDateTime::currentSecsSinceEpoch())))
        GTEST_SKIP() << "built-in Cast credentials unavailable";
    QuietHost host;
    cast::CastReceiver receiver(&host, creds);
    constexpr uint16_t kPort = 18111;
    ASSERT_TRUE(receiver.start(kPort));
    QSslSocket sock;
    ASSERT_TRUE(connectTls(sock, kPort));

    extensions::api::cast_channel::CastMessage m;
    m.set_protocol_version(extensions::api::cast_channel::CastMessage::CASTV2_1_0);
    m.set_source_id("sender-0");
    m.set_destination_id("receiver-0");
    m.set_namespace_("urn:x-cast:com.google.cast.media");   // always needs approval
    m.set_payload_type(extensions::api::cast_channel::CastMessage::STRING);
    m.set_payload_utf8("{\"type\":\"GET_STATUS\",\"pad\":\"" + std::string(60000, 'p') + "\"}");
    std::string s;
    m.SerializeToString(&s);
    QByteArray f;
    put32(f, uint32_t(s.size()));
    f += QByteArray::fromStdString(s);

    spinFor(100);
    const size_t before = heapInUse();
    for (int i = 0; i < 1000 && sock.state() == QAbstractSocket::ConnectedState; ++i) {
        sock.write(f);
        if (i % 50 == 0) spinFor(10);
    }
    spinFor(1000);
    // Signed: the heap may end up below where it started once the peer is dropped.
    const auto grown = static_cast<std::ptrdiff_t>(heapInUse()) - static_cast<std::ptrdiff_t>(before);
    // ~60 MB sent; anything beyond a few MB retained means it is all being held.
    EXPECT_LT(grown, std::ptrdiff_t(16) << 20) << "held " << (grown >> 20) << " MiB for an unapproved peer";
    EXPECT_TRUE(spinUntil([&] { return sock.state() == QAbstractSocket::UnconnectedState; }, 2000))
        << "a peer that floods messages awaiting approval should be dropped";
    receiver.stop();
}

// One RTP packet per frame, each declaring max packet id 0xFFFE, makes the
// receiver allocate 65 535 QByteArrays + flags per frame, for 120 frames ahead.
TEST(CastStreaming, MaxPacketIdDrivesUnboundedAllocation) {
    cast::CastStream s;
    s.kind = cast::CastStream::Kind::Video;
    s.codec = "vp8";
    s.senderSsrc = 0x1234;
    s.rtpPayloadType = 96;
    s.rtpTimebase = 90000;
    cast::CastStreamingReceiver rx;
    rx.setExpectedSender(QHostAddress::LocalHost);
    ASSERT_TRUE(rx.start({s}));

    QUdpSocket tx;
    const size_t before = heapInUse();
    for (uint32_t frame = 0; frame < 120; ++frame) {
        QByteArray p;
        p.append(char(0x80));
        p.append(char(96));
        put16(p, uint16_t(frame));
        put32(p, frame * 3000);
        put32(p, s.senderSsrc);
        p.append(char(0x00));        // no ref id, no extensions
        p.append(char(frame & 0xFF));
        put16(p, 0);                 // packet id
        put16(p, 0xFFFE);            // max packet id
        p.append("x");
        tx.writeDatagram(p, QHostAddress::LocalHost, rx.localPort());
        if (frame % 10 == 0) spinFor(5);
    }
    spinFor(300);
    const size_t grown = heapInUse() - before;
    EXPECT_LT(grown, size_t(32) << 20)
        << "120 packets (~2.4 KB) made the receiver allocate " << (grown >> 20) << " MiB";
    rx.stop();
}

// The largest legal max packet id on every frame still has to fit the per-stream
// budget: 120 frames x 4096 packets of bookkeeping must stay bounded.
TEST(CastStreaming, LargestAllowedPacketCountStaysWithinBudget) {
    cast::CastStream s;
    s.kind = cast::CastStream::Kind::Video;
    s.codec = "vp8";
    s.senderSsrc = 0x1234;
    s.rtpPayloadType = 96;
    s.rtpTimebase = 90000;
    cast::CastStreamingReceiver rx;
    rx.setExpectedSender(QHostAddress::LocalHost);
    ASSERT_TRUE(rx.start({s}));
    QUdpSocket tx;
    const size_t before = heapInUse();
    for (uint32_t frame = 0; frame < 120; ++frame) {
        QByteArray p;
        p.append(char(0x80));
        p.append(char(96));
        put16(p, uint16_t(frame));
        put32(p, frame * 3000);
        put32(p, s.senderSsrc);
        p.append(char(0x00));
        p.append(char(frame & 0xFF));
        put16(p, 0);
        put16(p, 4095);
        p.append(QByteArray(1000, 'x'));
        tx.writeDatagram(p, QHostAddress::LocalHost, rx.localPort());
        if (frame % 10 == 0) spinFor(5);
    }
    spinFor(300);
    EXPECT_LT(heapInUse() - before, size_t(48) << 20);
    rx.stop();
}

// A declared max packet id of 4096 or more is refused outright.
TEST(CastStreaming, MaxPacketIdAboveLimitIsDropped) {
    cast::CastStream s;
    s.kind = cast::CastStream::Kind::Video;
    s.codec = "vp8";
    s.senderSsrc = 0x1234;
    s.rtpPayloadType = 96;
    s.rtpTimebase = 90000;
    cast::CastStreamingReceiver rx;
    rx.setExpectedSender(QHostAddress::LocalHost);
    ASSERT_TRUE(rx.start({s}));
    QUdpSocket tx;
    spinFor(50);
    const size_t before = heapInUse();
    for (uint32_t frame = 0; frame < 100; ++frame) {
        QByteArray p;
        p.append(char(0x80)); p.append(char(96));
        put16(p, uint16_t(frame)); put32(p, 0); put32(p, s.senderSsrc);
        p.append(char(0x00)); p.append(char(frame & 0xFF));
        put16(p, 0); put16(p, 4096);
        p.append("x");
        tx.writeDatagram(p, QHostAddress::LocalHost, rx.localPort());
    }
    spinFor(300);
    EXPECT_LT(heapInUse() - before, size_t(2) << 20);
    rx.stop();
}

TEST(CastStreaming, MalformedRtpAndRtcpAreIgnored) {
    cast::CastStream s;
    s.kind = cast::CastStream::Kind::Audio;
    s.codec = "opus";
    s.senderSsrc = 0x55;
    s.rtpPayloadType = 127;
    s.rtpTimebase = 48000;
    cast::CastStreamingReceiver rx;
    int frames = 0;
    rx.setFrameCallback([&](cast::CastStream::Kind, const uint8_t*, size_t, bool) { ++frames; });
    ASSERT_TRUE(rx.start({s}));
    QUdpSocket tx;
    std::mt19937 rng(3);
    for (int i = 0; i < 5000; ++i) {
        QByteArray p;
        const bool rtcp = rng() & 1;
        p.append(char(rtcp ? 0x80 : 0x80));
        p.append(char(rtcp ? 200 + rng() % 8 : 127));
        const int n = int(rng() % 64);
        for (int j = 0; j < n; ++j) p.append(char(rng()));
        if (!rtcp && p.size() >= 12) {  // aim at our SSRC so handleRtp runs
            p[8] = 0; p[9] = 0; p[10] = 0; p[11] = 0x55;
        }
        tx.writeDatagram(p, QHostAddress::LocalHost, rx.localPort());
        if (i % 200 == 0) spinFor(5);
    }
    // Extension count 63 with extension sizes pointing far past the packet end.
    QByteArray p;
    p.append(char(0x80)); p.append(char(127)); put16(p, 1); put32(p, 0); put32(p, 0x55);
    p.append(char(0x3F)); p.append(char(1)); put16(p, 0); put16(p, 0);
    put16(p, 0x03FF);
    tx.writeDatagram(p, QHostAddress::LocalHost, rx.localPort());
    // RTCP whose length field claims 65535 words.
    QByteArray r;
    r.append(char(0x80)); r.append(char(200)); put16(r, 0xFFFF); put32(r, 0x55);
    tx.writeDatagram(r, QHostAddress::LocalHost, rx.localPort());
    spinFor(300);
    rx.stop();
    SUCCEED();
}

// ═════════════════════════════════════════════════════════════════════════════
// Concurrency: SessionArbiter::admit() from a protocol thread
// ═════════════════════════════════════════════════════════════════════════════

// AirPlay calls admit() on UxPlay's httpd thread; admit() blocks on the main
// thread (BlockingQueuedConnection). If the main thread is at that moment
// joining the httpd thread — raop_stop_httpd() from the arbiter's "replaced"
// handler or from AirPlayHandler::stop() at quit — neither can proceed.
// This reproduces that shape: the main thread waits on the worker without
// running its event loop.
TEST(SessionArbiterThreads, AdmitFromWorkerGivesUpWhenMainThreadIsJoiningIt) {
    SessionArbiter arbiter(nullptr);
    arbiter.registerProtocol(QStringLiteral("Cast"), [] {});
    arbiter.started(QStringLiteral("Cast"), QStringLiteral("Chrome"), QStringLiteral("10.0.0.2"));

    std::atomic<bool> admitted{false};
    QThread* worker = QThread::create([&] {
        arbiter.admit(QStringLiteral("AirPlay"), QStringLiteral("iPhone"));
        admitted = true;
    });
    worker->start();
    // Main thread "joins" the protocol thread (like httpd_stop → pthread_join)
    const bool joined = worker->wait(QDeadlineTimer(1500));
    EXPECT_TRUE(joined) << "admit() on a protocol thread needs the main thread; joining that "
                           "thread from the main thread deadlocks";
    // Unblock so the test can finish either way
    spinUntil([&] { return admitted.load(); }, 2000);
    worker->wait();
    delete worker;
}

// Once shutdown has begun, admit() from a protocol thread refuses at once, even
// while the main thread is not running its event loop.
TEST(SessionArbiterThreads, AdmitAfterBeginShutdownReturnsFalseImmediately) {
    SessionArbiter arbiter(nullptr);
    arbiter.beginShutdown();
    std::atomic<int> result{-1};
    QThread* worker = QThread::create([&] {
        result = arbiter.admit(QStringLiteral("AirPlay"), QStringLiteral("iPhone")) ? 1 : 0;
    });
    worker->start();
    EXPECT_TRUE(worker->wait(QDeadlineTimer(300)));
    EXPECT_EQ(result.load(), 0);
    worker->wait();
    delete worker;
}

// A worker whose request is answered normally still gets the real answer.
TEST(SessionArbiterThreads, AdmitFromWorkerStillWorksWhenMainThreadIsServing) {
    SessionArbiter arbiter(nullptr);
    std::atomic<int> result{-1};
    QThread* worker = QThread::create([&] {
        result = arbiter.admit(QStringLiteral("AirPlay"), QStringLiteral("iPhone")) ? 1 : 0;
    });
    worker->start();
    spinUntil([&] { return result.load() != -1; }, 2000);
    EXPECT_EQ(result.load(), 1);
    worker->wait();
    delete worker;
}

// checkConnection() on a protocol thread is released by beginShutdown() instead of
// waiting out the approval timeout.
TEST(SecurityShutdown, BlockedApprovalIsReleasedByBeginShutdown) {
    AppSettings settings;
    settings.setRequireApproval(true);
    SecurityManager security(settings);
    security.setApprovalMode(SecurityManager::ApprovalMode::Prompt);
    security.setApprovalTimeoutMs(15000);
    std::atomic<int> result{-1};
    QThread* worker = QThread::create([&] {
        result = security.checkConnection(QStringLiteral("x"), QStringLiteral("AirPlay"),
                                          QStringLiteral("id-shutdown"), false) ? 1 : 0;
    });
    worker->start();
    QThread::msleep(200);
    security.beginShutdown();
    EXPECT_TRUE(worker->wait(QDeadlineTimer(1000)));
    EXPECT_EQ(result.load(), 0);
    worker->wait();
    delete worker;
}


// After the waiting thread gave up (timeout), a late "approve and remember" must
// not add the device to the trusted list: its connection was refused.
TEST(SecurityTimeout, LateApprovalOfATimedOutRequestIsNotRemembered) {
    AppSettings settings;
    settings.setRequireApproval(true);
    SecurityManager security(settings);
    security.setApprovalMode(SecurityManager::ApprovalMode::Prompt);
    security.setApprovalTimeoutMs(150);
    const QString id = QStringLiteral("airshow-test-late-approval");
    settings.removeTrustedDevice(id);
    QString requestId;
    QObject::connect(&security, &SecurityManager::requestApproval,
                     [&](const QString& rid, const QString&, const QString&) { requestId = rid; });
    std::atomic<int> result{-1};
    QThread* worker = QThread::create([&] {
        result = security.checkConnection(QStringLiteral("x"), QStringLiteral("AirPlay"), id) ? 1 : 0;
    });
    worker->start();
    ASSERT_TRUE(spinUntil([&] { return result.load() != -1; }, 3000));
    EXPECT_EQ(result.load(), 0);
    worker->wait();
    delete worker;
    ASSERT_FALSE(requestId.isEmpty());
    security.resolveApproval(requestId, true);   // the user clicks Allow too late
    EXPECT_FALSE(settings.trustedDevices().contains(id));
    settings.removeTrustedDevice(id);
}

// ═════════════════════════════════════════════════════════════════════════════
// Web interface / APK download (finding 15)
// ═════════════════════════════════════════════════════════════════════════════

namespace {
constexpr uint16_t kWebTestPort = 17401;
}

// The APK is streamed in chunks: a client that asks for it and never reads must
// not make the server queue the whole file in the socket's write buffer.
TEST(WebInterfaceLimits, ApkIsStreamedNotBufferedWhole) {
    QTemporaryDir dir;
    QFile apk(dir.filePath("sender.apk"));
    ASSERT_TRUE(apk.open(QIODevice::WriteOnly));
    ASSERT_TRUE(apk.write(QByteArray(32 * 1024 * 1024, 'A')) > 0);
    apk.close();

    AppSettings settings;
    airshow::WebInterface web(&settings);
    web.setApkPath(apk.fileName());
    ASSERT_TRUE(web.start(kWebTestPort));

    QTcpSocket c;
    c.setReadBufferSize(1024);   // a client that is not reading
    c.connectToHost(QHostAddress::LocalHost, kWebTestPort);
    ASSERT_TRUE(spinUntil([&] { return c.state() == QAbstractSocket::ConnectedState; }, 2000));
    c.write("GET /download/sender.apk HTTP/1.1\r\n\r\n");
    c.flush();
    spinFor(500);
    // Kernel socket buffers hold some of it, but nowhere near 32 MiB sits in the
    // server's own queue; the server must still be answering others meanwhile.
    QTcpSocket other;
    other.connectToHost(QHostAddress::LocalHost, kWebTestPort);
    ASSERT_TRUE(spinUntil([&] { return other.state() == QAbstractSocket::ConnectedState; }, 2000));
    other.write("GET /nothing HTTP/1.1\r\n\r\n");
    ASSERT_TRUE(spinUntil([&] { return other.bytesAvailable() > 0; }, 2000));
    EXPECT_TRUE(other.readAll().contains("404"));
    c.abort();
    web.stop();
}

TEST(WebInterfaceLimits, ApkDownloadCompletesIntact) {
    QTemporaryDir dir;
    QFile apk(dir.filePath("sender.apk"));
    ASSERT_TRUE(apk.open(QIODevice::WriteOnly));
    QByteArray content(3 * 1024 * 1024 + 17, 'x');
    for (int i = 0; i < content.size(); i += 251) content[i] = char(i / 251);
    apk.write(content);
    apk.close();

    AppSettings settings;
    airshow::WebInterface web(&settings);
    web.setApkPath(apk.fileName());
    ASSERT_TRUE(web.start(kWebTestPort));
    QTcpSocket c;
    c.connectToHost(QHostAddress::LocalHost, kWebTestPort);
    ASSERT_TRUE(spinUntil([&] { return c.state() == QAbstractSocket::ConnectedState; }, 2000));
    c.write("GET /download/sender.apk HTTP/1.1\r\n\r\n");
    QByteArray got;
    spinUntil([&] { got += c.readAll(); return c.state() == QAbstractSocket::UnconnectedState; }, 10000);
    got += c.readAll();
    const int body = got.indexOf("\r\n\r\n");
    ASSERT_GE(body, 0);
    EXPECT_EQ(got.mid(body + 4), content);
    web.stop();
}

TEST(WebInterfaceLimits, ConnectionsAreCapped) {
    AppSettings settings;
    airshow::WebInterface web(&settings);
    ASSERT_TRUE(web.start(kWebTestPort));
    std::vector<std::unique_ptr<QTcpSocket>> socks;
    for (int i = 0; i < airshow::WebInterface::kMaxConnections + 20; ++i) {
        socks.push_back(std::make_unique<QTcpSocket>());
        socks.back()->connectToHost(QHostAddress::LocalHost, kWebTestPort);
    }
    spinFor(700);
    EXPECT_LE(web.openConnections(), airshow::WebInterface::kMaxConnections);
    socks.clear();
    web.stop();
}

TEST(WebInterfaceLimits, OversizedRequestIsRefused) {
    AppSettings settings;
    airshow::WebInterface web(&settings);
    ASSERT_TRUE(web.start(kWebTestPort));
    QTcpSocket c;
    c.connectToHost(QHostAddress::LocalHost, kWebTestPort);
    ASSERT_TRUE(spinUntil([&] { return c.state() == QAbstractSocket::ConnectedState; }, 2000));
    c.write("GET /" + QByteArray(64 * 1024, 'a') + " HTTP/1.1\r\n\r\n");
    ASSERT_TRUE(spinUntil([&] { return c.bytesAvailable() > 0; }, 2000));
    EXPECT_TRUE(c.readAll().startsWith("HTTP/1.1 400"));
    web.stop();
}
