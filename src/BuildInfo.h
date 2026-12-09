// What this binary is: version, commit and the optional pieces it was built with.
// Printed at startup and by `airshow --version`, so a binary can always be identified.
#pragma once

#include <QString>

namespace airshow {

// "0.2.0+fiforms2" (release), "0.2.0+fiforms2-10-gdbf53dc" (untagged commit) or "...-dirty"
QString versionString();

// "AirShow 0.2.0+fiforms2 (commit dbf53dc12)" -- one line, for the startup banner and --help
QString versionBanner();

// Multi-line report for --version. Initialise GStreamer first: it checks the runtime
// version and whether the SRT plugin is installed.
QString buildReport();

} // namespace airshow
