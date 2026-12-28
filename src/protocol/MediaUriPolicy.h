#pragma once
// Which sender-supplied media URIs may be handed to uridecodebin (DLNA
// SetAVTransportURI, Cast LOAD). Only http, https and rtsp, and not to this
// machine: file:// would display local files, and loopback would let a sender
// make us fetch from local services. Also how to log them. Header-only so any
// protocol can use it.

#include <QRegularExpression>
#include <QString>
#include <QUrl>
#include <string>

namespace airshow {

inline bool isAllowedRemoteMediaUri(const std::string& uri) {
    const QUrl url(QString::fromStdString(uri));
    if (!url.isValid()) return false;
    const QString scheme = url.scheme().toLower();
    if (scheme != QLatin1String("http") && scheme != QLatin1String("https") &&
        scheme != QLatin1String("rtsp"))
        return false;
    const QString host = url.host().toLower();   // IPv6 brackets already removed
    if (host.isEmpty()) return false;
    if (host == QLatin1String("localhost") || host.endsWith(QLatin1String(".localhost")) ||
        host.startsWith(QLatin1String("127.")) || host == QLatin1String("0.0.0.0") ||
        host == QLatin1String("::1") || host == QLatin1String("::") ||
        host.startsWith(QLatin1String("::ffff:127.")))
        return false;
    return true;
}

// Text for the log with the secret parts of any URL in it left out: the query and
// fragment (Immich, for one, puts a session key there) and user:password@. Works on a
// URL or on a message that quotes one, as GStreamer's errors do.
inline std::string redactUrls(const std::string& text) {
    // The query runs to the next space: it may itself contain commas, quotes or brackets
    static const QRegularExpression url(
        QStringLiteral(R"(([A-Za-z][A-Za-z0-9+.-]*://)(?:[^\s/?#]*@)?([^\s?#]*)([?#]\S*)?)"));
    const QString in = QString::fromStdString(text);
    QString out;
    qsizetype pos = 0;
    for (auto it = url.globalMatch(in); it.hasNext();) {
        const auto m = it.next();
        out += in.mid(pos, m.capturedStart() - pos) + m.captured(1) + m.captured(2);
        if (m.capturedLength(3) > 0) out += QStringLiteral("?...");
        pos = m.capturedEnd();
    }
    return (out + in.mid(pos)).toStdString();
}

} // namespace airshow
