#pragma once
#include <QString>

namespace airshow {

// Where the settings live and the pointer-to-docs comment at the top of the
// settings file. Needs the organization/application names to be set.

// Location of the settings: the file path (Linux), or the plist / registry
// key (macOS / Windows).
QString configLocation();

// Make sure a settings file in INI format (Linux) starts with a comment
// pointing at the list of valid options. QSettings drops comments whenever
// it rewrites the file, so this is called at startup and again on exit.
// No-op where settings aren't kept in a text file.
void ensureConfigHeader();

}  // namespace airshow
