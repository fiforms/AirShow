#pragma once
#include <QMap>
#include <QString>
#include <QStringList>

namespace airshow {

// Which receiver protocols are enabled. Layers are applied in order (policy,
// config file, command line); later ones win.
//
//   Open policy (default): every protocol is enabled, including ones added in
//     later versions, unless disabled.
//   Closed policy: every protocol is disabled unless enabled explicitly.
//
// A disabled protocol is not advertised, its handler is not started and its
// port is not opened.
class ProtocolPolicy {
public:
    struct Info {
        QString name;         // what --enable / --disable and the settings file use
        QString description;  // shown in --help and logs
    };

    // Every protocol, in display order. A new protocol is added here and
    // nowhere else for the policy to know it.
    static const QList<Info>& known();
    static QStringList knownNames();

    // Open (all enabled)
    ProtocolPolicy();

    // "open" or "closed". Resets every protocol to that policy's default, so
    // apply it before enable()/disable(). Returns false and sets *error on any
    // other value.
    bool setPolicy(const QString& policy, QString* error);

    // Names from a comma/space separated list ("miracast, dlna"). Returns
    // false and sets *error for an unknown name (a typo must not leave a
    // protocol enabled by accident), or for a name in both lists (a
    // contradiction). Nothing is changed on failure. *redundant (if given)
    // receives the entries that changed nothing because the protocol already
    // was in that state, e.g. "disable dlna" under the closed policy.
    bool apply(const QStringList& enableList, const QStringList& disableList,
               QString* error, QStringList* redundant = nullptr);

    // Splits "a,b c" into names (trimmed, lower-cased, empties dropped).
    static QStringList splitList(const QStringList& rawValues);

    // Effective state. wifi-direct needs miracast: it is off while miracast is.
    // wifi-direct-sources needs wifi-direct. (wifi-direct alone is the Win+K
    // beacon; sources adds accepting Wi-Fi Direct groups from phones.)
    bool isEnabled(const QString& name) const;
    QStringList enabledNames() const;
    QStringList disabledNames() const;

    // Notes about combinations that don't do what was asked (e.g. wifi-direct
    // enabled with miracast disabled).
    QStringList warnings() const;

    // One line for the startup log
    QString summary() const;

private:
    QMap<QString, bool> m_enabled;
};

} // namespace airshow
