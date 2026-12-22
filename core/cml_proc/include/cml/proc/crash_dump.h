#pragma once

// A crash of the broker or of the UI leaves a small dump on this machine, for the support bundle (scripts/cml-support.ps1).
// Nothing is ever sent anywhere. The agent does not use this: in the user's process, crash handling belongs to the user.

#if defined(_WIN32)

#include <string>

struct _EXCEPTION_POINTERS;

namespace cml::proc {

inline constexpr int kCrashDumpsKept = 5;

// %LOCALAPPDATA%\Chameleon\crashes, with a trailing backslash; "" when the environment names no such directory.
std::wstring crash_dump_directory();

// Installs the process's unhandled-exception filter: it writes <directory><program>-<date>-<time>-<pid>.dmp, prints the path to
// stderr, and lets Windows go on as if it were not there. Keeps the newest kCrashDumpsKept dumps of `program`.
void install_crash_dumps(const wchar_t* program);

// What the filter does, callable directly (tests; `exception` may be null). The path of the dump, or "" when none could be written.
std::wstring write_crash_dump(const std::wstring& directory, const std::wstring& program, _EXCEPTION_POINTERS* exception);

}  // namespace cml::proc

#endif  // _WIN32
