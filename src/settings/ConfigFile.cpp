#include "settings/ConfigFile.h"
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QSettings>

namespace airshow {

// Change to https://github.com/zitlem/AirShow/blob/master/docs/configuration.md
// once the documentation is merged upstream.
static const char kConfigDocsUrl[] =
    "https://github.com/fiforms/AirShow/blob/master/docs/configuration.md";

QString configLocation() {
    QSettings s;
    return s.fileName();
}

void ensureConfigHeader() {
    QSettings s;
    if (s.format() != QSettings::IniFormat && s.format() != QSettings::NativeFormat) return;
    const QString path = s.fileName();
    // Native format on macOS (plist) and Windows (registry) isn't a text file
    if (!path.endsWith(QLatin1String(".conf")) && !path.endsWith(QLatin1String(".ini"))) return;

    const QByteArray header = QByteArray("; AirShow settings\n"
                                         "; For a list of valid configuration options see\n"
                                         "; ") + kConfigDocsUrl + "\n\n";
    QByteArray body;
    QFile f(path);
    if (f.exists()) {
        if (!f.open(QIODevice::ReadOnly)) return;
        body = f.readAll();
        f.close();
        if (body.startsWith(header)) return;
    } else {
        QDir().mkpath(QFileInfo(path).absolutePath());
    }
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
    f.write(header);
    f.write(body);
}

}  // namespace airshow
