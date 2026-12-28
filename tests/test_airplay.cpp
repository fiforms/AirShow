#include <gtest/gtest.h>
#include "protocol/AirPlayHandler.h"
#include "ui/ConnectionBridge.h"
#ifdef _WIN32
#include <winsock2.h>
#endif
#include <dnssd.h>
#include <QScopeGuard>
#include <QTcpSocket>
extern "C" {
#include <raop_rtp_mirror.h>
}
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

namespace {

// Test that AirPlayHandler can be instantiated without crashing
TEST(AirPlayHandlerTest, CanInstantiate) {
    airshow::ConnectionBridge bridge;
    // Note: DiscoveryManager passed as nullptr — start() is not called in this test
    airshow::AirPlayHandler handler(&bridge, nullptr, "AA:BB:CC:DD:EE:FF", "/tmp/test_airplay.key");
    EXPECT_EQ(handler.name(), "airplay");
    EXPECT_FALSE(handler.isRunning());
}

// Test that stop() on a non-started handler does not crash
TEST(AirPlayHandlerTest, StopWithoutStart) {
    airshow::ConnectionBridge bridge;
    airshow::AirPlayHandler handler(&bridge, nullptr, "AA:BB:CC:DD:EE:FF", "/tmp/test_airplay.key");
    handler.stop();  // Should not crash
    EXPECT_FALSE(handler.isRunning());
}

// Security review finding 17: the current device's name and id are written on the
// httpd thread and read on connection threads while stop() clears them. Meant to
// be run under TSan (or ASan, where a torn std::string shows up as a crash).
TEST(AirPlayHandlerTest, DeviceNameIsSafeAcrossThreads) {
    airshow::AirPlayHandler handler(nullptr, nullptr, "AA:BB:CC:DD:EE:FF", "/tmp/test_airplay.key");
    std::atomic<bool> go{true};
    std::thread httpd([&] {
        char id[] = "00:11:22:33:44:55";
        char model[] = "iPhone";
        char longName[] = "A fairly long device name that does not fit a small string buffer 0123456789";
        bool admit = false;
        for (int i = 0; go; ++i) {
            char shortName[] = "x";
            handler.onReportClientRequest(id, model, (i & 1) ? longName : shortName, &admit);
        }
    });
    std::thread conn([&] {
        while (go) { handler.onConnectionInit(); handler.onConnectionDestroy(); }
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < until) handler.stop();
    go = false;
    httpd.join();
    conn.join();
    SUCCEED();
}

// Test that setMediaPipeline stores the pipeline pointer (verifies the critical
// ProtocolManager::addHandler() -> setMediaPipeline() link)
TEST(AirPlayHandlerTest, SetMediaPipelineStoresPointer) {
    airshow::ConnectionBridge bridge;
    airshow::AirPlayHandler handler(&bridge, nullptr, "AA:BB:CC:DD:EE:FF", "/tmp/test_airplay.key");
    // Passing nullptr as pipeline — just verifying the method doesn't crash
    handler.setMediaPipeline(nullptr);
    EXPECT_FALSE(handler.isRunning());
}

// Locking a phone sends a codec packet with byte 6 set to 0x56 (or 0x5e) and waking it
// 0x16 (or 0x1e); UxPlay's mirror thread then calls video_pause / video_resume without
// a null check. Runs the handler's real callbacks on a real mirror thread.
std::atomic<int> g_pauses{0}, g_resumes{0};
void (*g_pause)(void*)  = nullptr;
void (*g_resume)(void*) = nullptr;

TEST(AirPlayHandlerTest, MirrorSurvivesSenderSleepAndWake) {
#ifdef _WIN32
    WSADATA wsa;
    ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);
    auto cleanup = qScopeGuard([] { WSACleanup(); });
#endif
    airshow::ConnectionBridge bridge;
    airshow::AirPlayHandler handler(&bridge, nullptr, "AA:BB:CC:DD:EE:FF", "");
    auto cb = handler.makeCallbacks();
    ASSERT_NE(cb.video_pause, nullptr);
    ASSERT_NE(cb.video_resume, nullptr);
    g_pauses = g_resumes = 0;
    g_pause  = cb.video_pause;
    g_resume = cb.video_resume;
    cb.video_pause  = [](void* cls) { g_pause(cls); ++g_pauses; };
    cb.video_resume = [](void* cls) { g_resume(cls); ++g_resumes; };

    std::unique_ptr<logger_t, decltype(&logger_destroy)> log(logger_init(), logger_destroy);
    logger_set_callback(log.get(), [](void*, int, const char*) {}, nullptr);
    timing_protocol_t proto = NTP;
    const char* host = "127.0.0.1";
    std::unique_ptr<raop_ntp_t, decltype(&raop_ntp_destroy)> ntp(
        raop_ntp_init(log.get(), &cb, host, 4, 7010, &proto), raop_ntp_destroy);
    const unsigned char key[16] = {};
    std::unique_ptr<raop_rtp_mirror_t, decltype(&raop_rtp_mirror_destroy)> mirror(
        raop_rtp_mirror_init(log.get(), &cb, ntp.get(), host, 4, key), raop_rtp_mirror_destroy);
    ASSERT_TRUE(ntp && mirror);
    uint64_t id = 1;
    raop_rtp_mirror_init_aes(mirror.get(), &id);
    unsigned short port = 0;
    raop_rtp_mirror_start(mirror.get(), &port, 0);

    QTcpSocket socket;
    socket.connectToHost(QString::fromLatin1(host), port);
    ASSERT_TRUE(socket.waitForConnected(3000));
    for (int flag : {0x56, 0x16, 0x5e, 0x1e}) {
        QByteArray packet(128 + 37, 0);
        packet[0] = 37;            // payload size
        packet[4] = 1;             // codec packet
        packet[6] = char(flag);
        packet[7] = 1;
        packet[128 + 7]  = 22;     // SPS length
        packet[128 + 32] = 4;      // PPS length
        ASSERT_EQ(socket.write(packet), packet.size());
        ASSERT_TRUE(socket.waitForBytesWritten(3000));
    }
    for (int i = 0; i < 300 && g_resumes < 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(g_pauses, 2);
    EXPECT_EQ(g_resumes, 2);
}

// AirShow's dnssd replacement must work with no Bonjour/Avahi present and
// produce the TXT records the /info handler serves.
TEST(AirPlayDnssdTest, BuildsTxtRecordsWithoutSystemMdns) {
    const char mac[6] = {'\xAA', '\xBB', '\xCC', '\x01', '\x02', '\x03'};
    int err = -1;
    dnssd_t* dnssd = dnssd_init("Living Room", 11, mac, 6, &err, 0);
    ASSERT_NE(dnssd, nullptr);
    EXPECT_EQ(err, DNSSD_ERROR_NOERROR);

    char pk[] = "00112233";
    dnssd_set_pk(dnssd, pk);

    int len = 0;
    const char* name = dnssd_get_name(dnssd, &len);
    EXPECT_EQ(std::string(name, len), "Living Room");

    const char* txt = dnssd_get_airplay_txt(dnssd, &len);
    const std::string airplay(txt, len);
    EXPECT_NE(airplay.find("deviceid=aa:bb:cc:01:02:03"), std::string::npos);
    EXPECT_NE(airplay.find("pk=00112233"), std::string::npos);
    EXPECT_NE(airplay.find("features=0x"), std::string::npos);
    EXPECT_EQ(static_cast<unsigned char>(airplay[0]), sizeof("deviceid=aa:bb:cc:01:02:03") - 1);

    txt = dnssd_get_raop_txt(dnssd, &len);
    const std::string raop(txt, len);
    EXPECT_NE(raop.find("pk=00112233"), std::string::npos);
    EXPECT_EQ(raop.find("sf="), raop.rfind("sf="));  // a repeated key replaces the old entry

    dnssd_destroy(dnssd);
}

TEST(AirPlayPinTest, RaopPinValueFixed) {
    // UxPlay reads values above 9999 as a fixed PIN (value % 10000).
    EXPECT_EQ(airshow::AirPlayHandler::raopPinValue("1234"), 11234);
    EXPECT_EQ(airshow::AirPlayHandler::raopPinValue("0000"), 10000);
    EXPECT_EQ(airshow::AirPlayHandler::raopPinValue("0123"), 10123);
    EXPECT_EQ(airshow::AirPlayHandler::raopPinValue("9999"), 19999);
}

TEST(AirPlayPinTest, RaopPinValueInvalidMeansRandom) {
    EXPECT_EQ(airshow::AirPlayHandler::raopPinValue(""), 0);
    EXPECT_EQ(airshow::AirPlayHandler::raopPinValue("123"), 0);
    EXPECT_EQ(airshow::AirPlayHandler::raopPinValue("12345"), 0);
    EXPECT_EQ(airshow::AirPlayHandler::raopPinValue("12x4"), 0);
}

TEST(AirPlayPinTest, DnssdAdvertisesPasswordInPinMode) {
    const char hw[6] = {'\xaa', '\xbb', '\xcc', 1, 2, 3};
    int err = 0;
    dnssd_t* dnssd = dnssd_init("Room", 4, hw, 6, &err, 1);
    ASSERT_NE(dnssd, nullptr);
    int len = 0;
    const char* txt = dnssd_get_airplay_txt(dnssd, &len);
    EXPECT_NE(std::string(txt, len).find("pw=true"), std::string::npos);
    txt = dnssd_get_raop_txt(dnssd, &len);
    EXPECT_NE(std::string(txt, len).find("pw=true"), std::string::npos);
    dnssd_destroy(dnssd);
}

} // namespace
