#include "settings/AppSettings.h"
#include <QSettings>
#include <QRegularExpression>
#include <QSysInfo>
#include <QUrl>

namespace airshow {

AppSettings::AppSettings() = default;

// ---------------------------------------------------------------------------
// Receiver identity
// ---------------------------------------------------------------------------

QString AppSettings::receiverName() const {
    QSettings s;
    return s.value(QStringLiteral("receiver/name"), defaultReceiverName()).toString();
}

void AppSettings::setReceiverName(const QString& name) {
    QSettings s;
    s.setValue(QStringLiteral("receiver/name"), name);
    s.sync();
}

bool AppSettings::isFirstLaunch() const {
    QSettings s;
    return !s.value(QStringLiteral("app/firstLaunchComplete"), false).toBool();
}

void AppSettings::setFirstLaunchComplete() {
    QSettings s;
    s.setValue(QStringLiteral("app/firstLaunchComplete"), true);
    s.sync();
}

QString AppSettings::defaultReceiverName() {
    QString host = QSysInfo::machineHostName();
    return host.isEmpty() ? QStringLiteral("AirShow") : host;
}

// ---------------------------------------------------------------------------
// Protocols
// ---------------------------------------------------------------------------

QString AppSettings::protocolPolicy() const {
    QSettings s;
    return s.value(QStringLiteral("protocols/policy"), QStringLiteral("open")).toString();
}

QStringList AppSettings::protocolsSetTo(bool enabled) const {
    QSettings s;
    s.beginGroup(QStringLiteral("protocols"));
    QStringList out;
    for (const QString& key : s.childKeys()) {
        if (key.compare(QLatin1String("policy"), Qt::CaseInsensitive) == 0) continue;
        if (s.value(key).toBool() == enabled) out << key.toLower();
    }
    return out;
}

// ---------------------------------------------------------------------------
// Miracast
// ---------------------------------------------------------------------------

bool AppSettings::wifiDirectBeacon() const {
    QSettings s;
    return s.value(QStringLiteral("miracast/wifiDirectBeacon"), true).toBool();
}

void AppSettings::setWifiDirectBeacon(bool v) {
    QSettings s;
    s.setValue(QStringLiteral("miracast/wifiDirectBeacon"), v);
    s.sync();
}

QString AppSettings::dropWifiForWifiDirect() const {
    QSettings s;
    return s.value(QStringLiteral("miracast/dropWifi"), QStringLiteral("auto")).toString();
}

void AppSettings::setDropWifiForWifiDirect(const QString& v) {
    QSettings s;
    s.setValue(QStringLiteral("miracast/dropWifi"), v);
}

QString AppSettings::receiverWhenBusy() const {
    QSettings s;
    return s.value(QStringLiteral("receiver/whenBusy"), QStringLiteral("replace"))
        .toString().trimmed().toLower();
}

int AppSettings::videoMaxHeight() const {
    QSettings s;
    const QString v = s.value(QStringLiteral("video/maxResolution"), QStringLiteral("1080"))
                          .toString().trimmed().toLower();
    return parseVideoMaxHeight(v);
}

// static
int AppSettings::parseVideoMaxHeight(const QString& text) {
    const QString v = text.trimmed().toLower();
    if (v == QLatin1String("none") || v == QLatin1String("unlimited") || v == QLatin1String("0"))
        return 0;
    if (v == QLatin1String("4k")) return 2160;
    QString digits = v;
    if (digits.endsWith(QLatin1Char('p'))) digits.chop(1);
    bool ok = false;
    const int n = digits.toInt(&ok);
    return (ok && n >= 120) ? n : -1;   // -1: not understood
}

bool AppSettings::videoHardwareAcceleration() const {
    QSettings s;
    return s.value(QStringLiteral("video/hardwareAcceleration"), true).toBool();
}

QString AppSettings::miracastMaxResolution() const {
    QSettings s;
    return s.value(QStringLiteral("miracast/maxResolution"), QStringLiteral("auto"))
        .toString().trimmed().toLower();
}

// ---------------------------------------------------------------------------
// Network stream receiver (SRT)
// ---------------------------------------------------------------------------

int AppSettings::srtListenPort() const {
    QSettings s;
    return s.value(QStringLiteral("stream/srtListenPort"), 0).toInt();
}

QString AppSettings::srtUrl() const {
    QSettings s;
    return s.value(QStringLiteral("stream/srtUrl")).toString().trimmed();
}

QString AppSettings::srtPassphrase() const {
    QSettings s;
    return s.value(QStringLiteral("stream/srtPassphrase")).toString();
}

int AppSettings::srtKeyLength() const {
    QSettings s;
    return s.value(QStringLiteral("stream/srtKeyLength"), 16).toInt();
}

QString AppSettings::srtStreamId() const {
    QSettings s;
    return s.value(QStringLiteral("stream/srtStreamId")).toString();
}

int AppSettings::srtLatency() const {
    QSettings s;
    return s.value(QStringLiteral("stream/srtLatency"), 100).toInt();
}

int AppSettings::ristListenPort() const {
    QSettings s;
    return s.value(QStringLiteral("stream/ristListenPort"), 0).toInt();
}

QString AppSettings::ristUrl() const {
    QSettings s;
    return s.value(QStringLiteral("stream/ristUrl")).toString().trimmed();
}

QString AppSettings::ristProfile() const {
    QSettings s;
    return s.value(QStringLiteral("stream/ristProfile"), QStringLiteral("main"))
        .toString().trimmed().toLower();
}

QString AppSettings::ristSecret() const {
    QSettings s;
    return s.value(QStringLiteral("stream/ristSecret")).toString();
}

int AppSettings::ristAesType() const {
    QSettings s;
    return s.value(QStringLiteral("stream/ristAesType"), 128).toInt();
}

int AppSettings::ristLatency() const {
    QSettings s;
    return s.value(QStringLiteral("stream/ristLatency"), 300).toInt();
}

QString AppSettings::ristMulticastGroup() const {
    QSettings s;
    return s.value(QStringLiteral("stream/ristMulticastGroup")).toString().trimmed();
}

QString AppSettings::ristMulticastInterface() const {
    QSettings s;
    return s.value(QStringLiteral("stream/ristMulticastInterface")).toString().trimmed();
}

QStringList AppSettings::ristMulticastSources() const {
    QSettings s;
    // An INI value with commas reads back as a list; join it and split on commas and spaces
    const QString text = s.value(QStringLiteral("stream/ristMulticastSources"))
                             .toStringList().join(QLatin1Char(','));
    return text.split(QRegularExpression(QStringLiteral("[,\\s]+")), Qt::SkipEmptyParts);
}

// ---------------------------------------------------------------------------
// Security settings (Phase 7 / D-11)
// ---------------------------------------------------------------------------

bool AppSettings::requireApproval() const {
    QSettings s;
    return s.value(QStringLiteral("security/requireApproval"), true).toBool();
}

void AppSettings::setRequireApproval(bool v) {
    QSettings s;
    s.setValue(QStringLiteral("security/requireApproval"), v);
    s.sync();
}

bool AppSettings::pinEnabled() const {
    QSettings s;
    return s.value(QStringLiteral("security/pinEnabled"), false).toBool();
}

void AppSettings::setPinEnabled(bool v) {
    QSettings s;
    s.setValue(QStringLiteral("security/pinEnabled"), v);
    s.sync();
}

QString AppSettings::pin() const {
    QSettings s;
    return s.value(QStringLiteral("security/pin"), QString()).toString();
}

void AppSettings::setPin(const QString& v) {
    QSettings s;
    const bool changed = s.value(QStringLiteral("security/pin"), QString()).toString() != v;
    s.setValue(QStringLiteral("security/pin"), v);
    if (changed) {
        s.remove(QStringLiteral("security/pinPairedClients"));
    }
    s.sync();
}

QStringList AppSettings::pinPairedClients() const {
    QSettings s;
    return s.value(QStringLiteral("security/pinPairedClients"), QStringList()).toStringList();
}

void AppSettings::addPinPairedClient(const QString& pk) {
    QSettings s;
    QStringList list = s.value(QStringLiteral("security/pinPairedClients"), QStringList()).toStringList();
    if (!list.contains(pk)) {
        list.append(pk);
        s.setValue(QStringLiteral("security/pinPairedClients"), list);
        s.sync();
    }
}

void AppSettings::clearPinPairedClients() {
    QSettings s;
    s.remove(QStringLiteral("security/pinPairedClients"));
    s.sync();
}

QStringList AppSettings::trustedDevices() const {
    QSettings s;
    return s.value(QStringLiteral("security/trustedDevices"), QStringList()).toStringList();
}

namespace {
// Identifiers contain ':' and may contain '/', which QSettings treats as a
// group separator: store names under a percent-encoded key
QString trustedNameKey(const QString& deviceId) {
    return QStringLiteral("security/trustedDeviceNames/") +
           QString::fromLatin1(QUrl::toPercentEncoding(deviceId));
}
} // namespace

void AppSettings::addTrustedDevice(const QString& deviceId, const QString& deviceName,
                                   const QString& protocol) {
    QSettings s;
    QStringList list = s.value(QStringLiteral("security/trustedDevices"), QStringList()).toStringList();
    if (!list.contains(deviceId)) {
        list.append(deviceId);
        s.setValue(QStringLiteral("security/trustedDevices"), list);
    }
    if (!deviceName.isEmpty() || !protocol.isEmpty()) {
        s.setValue(trustedNameKey(deviceId), QStringList{deviceName, protocol});
    }
    s.sync();
}

QString AppSettings::trustedDeviceName(const QString& deviceId) const {
    QSettings s;
    return s.value(trustedNameKey(deviceId)).toStringList().value(0);
}

QString AppSettings::trustedDeviceProtocol(const QString& deviceId) const {
    QSettings s;
    return s.value(trustedNameKey(deviceId)).toStringList().value(1);
}

void AppSettings::removeTrustedDevice(const QString& deviceId) {
    QSettings s;
    QStringList list = s.value(QStringLiteral("security/trustedDevices"), QStringList()).toStringList();
    if (list.removeAll(deviceId) > 0) {
        s.setValue(QStringLiteral("security/trustedDevices"), list);
    }
    s.remove(trustedNameKey(deviceId));
    s.sync();
}

void AppSettings::clearTrustedDevices() {
    QSettings s;
    s.setValue(QStringLiteral("security/trustedDevices"), QStringList());
    s.remove(QStringLiteral("security/trustedDeviceNames"));
    s.sync();
}

} // namespace airshow
