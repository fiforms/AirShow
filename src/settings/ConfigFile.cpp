#include "settings/ConfigFile.h"
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QFileSystemWatcher>
#include <QSettings>
#include <QTimer>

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

void keepConfigHeader(QObject* parent) {
    ensureConfigHeader();
    const QString path = configLocation();
    if (!QFileInfo(path).isFile()) return;
    // QSettings saves by replacing the file, which ends a watch on the file
    // itself, so watch the directory as well and re-arm after every change.
    auto* watcher = new QFileSystemWatcher(parent);
    auto* timer = new QTimer(watcher);
    timer->setSingleShot(true);
    timer->setInterval(200);  // let a burst of saves finish
    const auto arm = [watcher, path] {
        if (!watcher->files().contains(path)) watcher->addPath(path);
    };
    QObject::connect(timer, &QTimer::timeout, watcher, [arm] {
        ensureConfigHeader();
        arm();
    });
    const QString dir = QFileInfo(path).absolutePath();
    watcher->addPath(dir);
    arm();
    QObject::connect(watcher, &QFileSystemWatcher::fileChanged, timer, qOverload<>(&QTimer::start));
    QObject::connect(watcher, &QFileSystemWatcher::directoryChanged, timer, qOverload<>(&QTimer::start));
}

}  // namespace airshow
