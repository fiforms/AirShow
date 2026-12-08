#pragma once
// Which sender-supplied media URIs may be handed to uridecodebin (DLNA
// SetAVTransportURI, Cast LOAD). Only http, https and rtsp, and not to this
// machine: file:// would display local files, and loopback would let a sender
// make us fetch from local services. Header-only so any protocol can use it.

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

} // namespace airshow
