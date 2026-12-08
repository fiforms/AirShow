// SessionArbiter: what a new stream does while another one is showing.

#include <gtest/gtest.h>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <atomic>
#include <thread>
#include "protocol/SessionArbiter.h"
#include "ui/ConnectionBridge.h"

using airshow::ConnectionBridge;
using airshow::SessionArbiter;
using WhenBusy = SessionArbiter::WhenBusy;

namespace {

struct Fixture {
    ConnectionBridge bridge;
    SessionArbiter arbiter;
    int endedDlna = 0, endedCast = 0, endedAirPlay = 0;

    explicit Fixture(WhenBusy policy) : arbiter(&bridge, policy) {
        arbiter.registerProtocol("DLNA", [this] { ++endedDlna; });
        arbiter.registerProtocol("Cast", [this] { ++endedCast; });
        arbiter.registerProtocol("AirPlay", [this] { ++endedAirPlay; }, /*replacesItself=*/true);
    }
};

} // namespace

TEST(SessionArbiter, ParsesThePolicy) {
    WhenBusy p = WhenBusy::Reject;
    EXPECT_TRUE(SessionArbiter::parseWhenBusy(" Replace ", &p));
    EXPECT_EQ(p, WhenBusy::Replace);
    EXPECT_TRUE(SessionArbiter::parseWhenBusy("REJECT", &p));
    EXPECT_EQ(p, WhenBusy::Reject);
    EXPECT_FALSE(SessionArbiter::parseWhenBusy("queue", &p));
    EXPECT_FALSE(SessionArbiter::parseWhenBusy("", &p));
}

TEST(SessionArbiter, IdleScreenAdmitsAnyone) {
    for (WhenBusy policy : {WhenBusy::Replace, WhenBusy::Reject}) {
        Fixture f(policy);
        EXPECT_TRUE(f.arbiter.admit("Cast", "10.0.0.2"));
        EXPECT_FALSE(f.bridge.isConnected());   // admission alone shows nothing
    }
}

TEST(SessionArbiter, StartedAndEndedDriveTheIndicator) {
    Fixture f(WhenBusy::Replace);
    f.arbiter.started("DLNA", "DLNA Controller", "10.0.0.2");
    EXPECT_TRUE(f.bridge.isConnected());
    EXPECT_EQ(f.bridge.protocol(), "DLNA");
    EXPECT_EQ(f.bridge.deviceName(), "DLNA Controller");
    EXPECT_EQ(f.arbiter.activeProtocol(), "DLNA");
    f.arbiter.ended("DLNA");
    EXPECT_FALSE(f.bridge.isConnected());
    EXPECT_TRUE(f.arbiter.activeProtocol().isEmpty());
}

TEST(SessionArbiter, ReplaceEndsTheCurrentSessionOfAnotherProtocol) {
    Fixture f(WhenBusy::Replace);
    f.arbiter.started("DLNA", "DLNA Controller", "10.0.0.2");
    EXPECT_TRUE(f.arbiter.admit("Cast", "10.0.0.3"));
    EXPECT_EQ(f.endedDlna, 1);
    EXPECT_EQ(f.endedCast, 0);
    EXPECT_FALSE(f.bridge.isConnected());   // screen is free for the newcomer
    f.arbiter.started("Cast", "Pixel", "10.0.0.3");
    EXPECT_EQ(f.bridge.protocol(), "Cast");
}

TEST(SessionArbiter, ReplaceAlsoEndsADifferentDeviceOfTheSameProtocol) {
    Fixture f(WhenBusy::Replace);
    f.arbiter.started("Cast", "Pixel", "10.0.0.3");
    EXPECT_TRUE(f.arbiter.admit("Cast", "10.0.0.4"));
    EXPECT_EQ(f.endedCast, 1);
}

TEST(SessionArbiter, RejectRefusesAndLeavesTheCurrentSessionAlone) {
    Fixture f(WhenBusy::Reject);
    f.arbiter.started("DLNA", "DLNA Controller", "10.0.0.2");
    EXPECT_FALSE(f.arbiter.admit("Cast", "10.0.0.3"));       // other protocol
    EXPECT_FALSE(f.arbiter.admit("DLNA", "10.0.0.9"));       // same protocol, other device
    EXPECT_EQ(f.endedDlna, 0);
    EXPECT_EQ(f.endedCast, 0);
    EXPECT_TRUE(f.bridge.isConnected());
    EXPECT_EQ(f.bridge.protocol(), "DLNA");
}

TEST(SessionArbiter, TheDeviceThatIsShowingMayAlwaysContinue) {
    for (WhenBusy policy : {WhenBusy::Replace, WhenBusy::Reject}) {
        Fixture f(policy);
        f.arbiter.started("DLNA", "DLNA Controller", "10.0.0.2");
        EXPECT_TRUE(f.arbiter.admit("DLNA", "10.0.0.2"));   // next video, reconnect
        EXPECT_EQ(f.endedDlna, 0);
        EXPECT_TRUE(f.bridge.isConnected());
    }
}

TEST(SessionArbiter, ASessionThatWasReplacedCannotClearTheNewOne) {
    Fixture f(WhenBusy::Replace);
    f.arbiter.started("DLNA", "DLNA Controller", "10.0.0.2");
    ASSERT_TRUE(f.arbiter.admit("Cast", "10.0.0.3"));
    f.arbiter.started("Cast", "Pixel", "10.0.0.3");
    f.arbiter.ended("DLNA");   // the old session's late teardown
    EXPECT_TRUE(f.bridge.isConnected());
    EXPECT_EQ(f.bridge.protocol(), "Cast");
    f.arbiter.ended("Cast");
    EXPECT_FALSE(f.bridge.isConnected());
}

TEST(SessionArbiter, AProtocolThatSwapsItsOwnSessionsOnlyChangesHands) {
    Fixture f(WhenBusy::Replace);
    f.arbiter.started("AirPlay", "iPhone", "aa");
    EXPECT_TRUE(f.arbiter.admit("AirPlay", "bb"));   // UxPlay "nohold" does the swap
    EXPECT_EQ(f.endedAirPlay, 0);
    f.arbiter.started("AirPlay", "iPad", "bb");
    EXPECT_EQ(f.bridge.deviceName(), "iPad");
    // ...but another protocol still ends it
    EXPECT_TRUE(f.arbiter.admit("DLNA", "10.0.0.2"));
    EXPECT_EQ(f.endedAirPlay, 1);
}

TEST(SessionArbiter, AdmitFromAnotherThreadIsDecidedOnTheMainThread) {
    Fixture f(WhenBusy::Replace);
    f.arbiter.started("DLNA", "DLNA Controller", "10.0.0.2");
    std::atomic<bool> done{false}, result{false};
    std::thread worker([&] {
        result = f.arbiter.admit("AirPlay", "aa");   // e.g. UxPlay's RAOP thread
        done = true;
    });
    QElapsedTimer t;
    t.start();
    while (!done && t.elapsed() < 3000) QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    worker.join();
    ASSERT_TRUE(done);
    EXPECT_TRUE(result);
    EXPECT_EQ(f.endedDlna, 1);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
