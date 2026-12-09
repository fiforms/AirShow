#include <gtest/gtest.h>
#include "settings/ProtocolPolicy.h"

using airshow::ProtocolPolicy;

static QStringList L(std::initializer_list<const char*> v) {
    QStringList l;
    for (auto s : v) l << QString::fromLatin1(s);
    return l;
}

TEST(ProtocolPolicyTest, OpenByDefaultEnablesEverything) {
    ProtocolPolicy p;
    for (const QString& n : ProtocolPolicy::knownNames()) EXPECT_TRUE(p.isEnabled(n)) << qPrintable(n);
    EXPECT_TRUE(p.disabledNames().isEmpty());
}

TEST(ProtocolPolicyTest, OpenPolicyDisableList) {
    ProtocolPolicy p;
    QString err;
    ASSERT_TRUE(p.apply({}, L({"dlna", "cast"}), &err)) << qPrintable(err);
    EXPECT_FALSE(p.isEnabled("dlna"));
    EXPECT_FALSE(p.isEnabled("cast"));
    EXPECT_TRUE(p.isEnabled("airplay"));
}

TEST(ProtocolPolicyTest, ClosedPolicyEnablesOnlyListed) {
    ProtocolPolicy p;
    QString err;
    ASSERT_TRUE(p.setPolicy("closed", &err));
    EXPECT_TRUE(p.enabledNames().isEmpty());
    ASSERT_TRUE(p.apply(L({"airplay"}), {}, &err));
    EXPECT_EQ(p.enabledNames(), L({"airplay"}));
}

TEST(ProtocolPolicyTest, LaterLayerWins) {
    ProtocolPolicy p;
    QString err;
    ASSERT_TRUE(p.setPolicy("closed", &err));
    ASSERT_TRUE(p.apply(L({"dlna"}), {}, &err));          // config file
    ASSERT_TRUE(p.apply({}, L({"dlna"}), &err));          // command line
    EXPECT_FALSE(p.isEnabled("dlna"));
    ASSERT_TRUE(p.apply(L({"dlna"}), {}, &err));          // and back
    EXPECT_TRUE(p.isEnabled("dlna"));
}

TEST(ProtocolPolicyTest, EnablingAndDisablingTheSameProtocolIsAnError) {
    ProtocolPolicy p;
    QString err;
    EXPECT_FALSE(p.apply(L({"cast"}), L({"cast"}), &err));
    EXPECT_NE(err.indexOf("cast"), -1);
    EXPECT_TRUE(p.isEnabled("cast"));  // unchanged
}

TEST(ProtocolPolicyTest, ReportsEntriesThatChangeNothing) {
    ProtocolPolicy p;
    QString err;
    QStringList red;
    // Open policy: enabling is redundant, disabling is not
    ASSERT_TRUE(p.apply(L({"cast"}), L({"dlna"}), &err, &red));
    EXPECT_EQ(red, L({"enable cast"}));
    // Closed policy: the other way round
    ASSERT_TRUE(p.setPolicy("closed", &err));
    red.clear();
    ASSERT_TRUE(p.apply(L({"airplay"}), L({"dlna"}), &err, &red));
    EXPECT_EQ(red, L({"disable dlna"}));
}

TEST(ProtocolPolicyTest, UnknownNameIsAnErrorAndChangesNothing) {
    ProtocolPolicy p;
    QString err;
    EXPECT_FALSE(p.apply({}, L({"dlna", "miracst"}), &err));
    EXPECT_NE(err.indexOf("miracst"), -1);
    EXPECT_TRUE(p.isEnabled("dlna"));
    EXPECT_FALSE(p.setPolicy("strict", &err));
}

TEST(ProtocolPolicyTest, WifiDirectNeedsMiracast) {
    ProtocolPolicy p;
    QString err;
    ASSERT_TRUE(p.apply({}, L({"miracast"}), &err));
    EXPECT_FALSE(p.isEnabled("wifi-direct"));
    EXPECT_FALSE(p.warnings().isEmpty());
    ASSERT_TRUE(p.apply(L({"miracast"}), {}, &err));
    EXPECT_TRUE(p.isEnabled("wifi-direct"));
    EXPECT_TRUE(p.warnings().isEmpty());
}

TEST(ProtocolPolicyTest, WifiDirectSourcesIsSeparateFromTheBeacon) {
    ProtocolPolicy p;
    QString err;
    ASSERT_TRUE(p.apply({}, L({"wifi-direct-sources"}), &err)) << qPrintable(err);
    EXPECT_FALSE(p.isEnabled("wifi-direct-sources"));
    EXPECT_TRUE(p.isEnabled("wifi-direct"));  // Win+K discovery stays
    EXPECT_TRUE(p.isEnabled("miracast"));
    EXPECT_TRUE(p.warnings().isEmpty());
}

TEST(ProtocolPolicyTest, WifiDirectSourcesNeedsTheBeacon) {
    ProtocolPolicy p;
    QString err;
    ASSERT_TRUE(p.apply({}, L({"wifi-direct"}), &err));
    EXPECT_FALSE(p.isEnabled("wifi-direct-sources"));
    EXPECT_FALSE(p.warnings().isEmpty());
    ProtocolPolicy q;
    ASSERT_TRUE(q.apply({}, L({"miracast"}), &err));
    EXPECT_FALSE(q.isEnabled("wifi-direct-sources"));
}

TEST(ProtocolPolicyTest, ClosedPolicyWindowsOnly) {
    ProtocolPolicy p;
    QString err;
    ASSERT_TRUE(p.setPolicy("closed", &err));
    ASSERT_TRUE(p.apply(L({"miracast", "wifi-direct"}), {}, &err)) << qPrintable(err);
    EXPECT_TRUE(p.isEnabled("wifi-direct"));
    EXPECT_FALSE(p.isEnabled("wifi-direct-sources"));
    ASSERT_TRUE(p.apply(L({"wifi-direct-sources"}), {}, &err));
    EXPECT_TRUE(p.isEnabled("wifi-direct-sources"));
}

TEST(ProtocolPolicyTest, SplitListHandlesCommasSpacesAndCase) {
    EXPECT_EQ(ProtocolPolicy::splitList({"Miracast, dlna", " cast ,,"}),
              L({"miracast", "dlna", "cast"}));
}
