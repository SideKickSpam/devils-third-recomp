// The setup tool's log: <data dir>/setup.log (%LOCALAPPDATA%\dt-port on Windows), the previous run's kept as
// setup-previous.log. Every step, choice, result and tool output line goes there, flushed per line, so a player whose
// setup closed or failed has something to send. A crash (an unhandled exception or a fatal signal) is written there too,
// with where it happened, and shown in a message box that names the file.
#pragma once

#include <filesystem>
#include <string>

namespace setup::log
{
// Opens the log in `dataDir` (created if missing) and installs the crash handlers. Safe to call once, early.
void Open(const std::filesystem::path& dataDir);
// The log's path (empty before Open, or if it could not be created).
std::filesystem::path Path();
// One line, timestamped; thread-safe. printf-style.
void Line(const char* format, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
// A message box for a failure the window cannot show (no window yet); also logged.
void Fatal(const std::string& message);
} // namespace setup::log
