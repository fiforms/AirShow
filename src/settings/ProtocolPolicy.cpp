#include "settings/ProtocolPolicy.h"

#include <QRegularExpression>

namespace airshow {

const QList<ProtocolPolicy::Info>& ProtocolPolicy::known() {
    static const QList<Info> list = {
        {QStringLiteral("airplay"),     QStringLiteral("Apple AirPlay (iPhone, iPad, Mac)")},
        {QStringLiteral("cast"),        QStringLiteral("Google Cast (Chrome, Android apps)")},
        {QStringLiteral("dlna"),        QStringLiteral("DLNA / UPnP media renderer")},
        {QStringLiteral("miracast"),    QStringLiteral("Miracast over the network (Windows, MS-MICE)")},
        {QStringLiteral("wifi-direct"), QStringLiteral("Wi-Fi Direct for Miracast (Win+K list; needs miracast)")},
        {QStringLiteral("wifi-direct-sources"), QStringLiteral("Accept Wi-Fi Direct connections from sources such as Android phones (needs wifi-direct)")},
        {QStringLiteral("airshow"),     QStringLiteral("AirShow companion sender")},
    };
    return list;
}

QStringList ProtocolPolicy::knownNames() {
    QStringList names;
    for (const Info& i : known()) names << i.name;
    return names;
}

ProtocolPolicy::ProtocolPolicy() {
    setPolicy(QStringLiteral("open"), nullptr);
}

bool ProtocolPolicy::setPolicy(const QString& policy, QString* error) {
    const QString p = policy.trimmed().toLower();
    if (p != QLatin1String("open") && p != QLatin1String("closed")) {
        if (error) *error = QStringLiteral("unknown protocol policy '%1' (use open or closed)")
                                .arg(policy);
        return false;
    }
    for (const QString& n : knownNames()) m_enabled[n] = (p == QLatin1String("open"));
    return true;
}

QStringList ProtocolPolicy::splitList(const QStringList& rawValues) {
    QStringList out;
    for (const QString& v : rawValues) {
        for (const QString& part : v.split(QRegularExpression(QStringLiteral("[,\\s]+")),
                                           Qt::SkipEmptyParts)) {
            out << part.toLower();
        }
    }
    return out;
}

bool ProtocolPolicy::apply(const QStringList& enableList, const QStringList& disableList,
                           QString* error, QStringList* redundant) {
    const QStringList known = knownNames();
    for (const QStringList* list : {&enableList, &disableList}) {
        for (const QString& n : *list) {
            if (!known.contains(n)) {
                if (error) *error = QStringLiteral("unknown protocol '%1' (known: %2)")
                                        .arg(n, known.join(QStringLiteral(", ")));
                return false;
            }
        }
    }
    for (const QString& n : enableList) {
        if (disableList.contains(n)) {
            if (error) *error = QStringLiteral("'%1' is both enabled and disabled").arg(n);
            return false;
        }
    }
    for (const QString& n : enableList) {
        if (m_enabled.value(n) && redundant) *redundant << QStringLiteral("enable ") + n;
        m_enabled[n] = true;
    }
    for (const QString& n : disableList) {
        if (!m_enabled.value(n) && redundant) *redundant << QStringLiteral("disable ") + n;
        m_enabled[n] = false;
    }
    return true;
}

bool ProtocolPolicy::isEnabled(const QString& name) const {
    const bool on = m_enabled.value(name, false);
    if (name == QLatin1String("wifi-direct")) return on && m_enabled.value(QStringLiteral("miracast"), false);
    if (name == QLatin1String("wifi-direct-sources")) return on && isEnabled(QStringLiteral("wifi-direct"));
    return on;
}

QStringList ProtocolPolicy::enabledNames() const {
    QStringList out;
    for (const QString& n : knownNames()) if (isEnabled(n)) out << n;
    return out;
}

QStringList ProtocolPolicy::disabledNames() const {
    QStringList out;
    for (const QString& n : knownNames()) if (!isEnabled(n)) out << n;
    return out;
}

QStringList ProtocolPolicy::warnings() const {
    QStringList w;
    if (m_enabled.value(QStringLiteral("wifi-direct")) &&
        !m_enabled.value(QStringLiteral("miracast"))) {
        w << QStringLiteral("wifi-direct is enabled but miracast is not: Wi-Fi Direct stays "
                            "off (it only carries Miracast)");
    }
    if (m_enabled.value(QStringLiteral("wifi-direct-sources")) &&
        !isEnabled(QStringLiteral("wifi-direct"))) {
        w << QStringLiteral("wifi-direct-sources is enabled but wifi-direct is not: no "
                            "Wi-Fi Direct connections are accepted (it needs the beacon)");
    }
    return w;
}

QString ProtocolPolicy::summary() const {
    const auto join = [](const QStringList& l) {
        return l.isEmpty() ? QStringLiteral("none") : l.join(QStringLiteral(", "));
    };
    return QStringLiteral("Protocols enabled: %1; disabled: %2")
        .arg(join(enabledNames()), join(disabledNames()));
}

} // namespace airshow
