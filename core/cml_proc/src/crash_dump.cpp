#include "cml/proc/crash_dump.h"

#if defined(_WIN32)

#include <windows.h>

#include <dbghelp.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <vector>

namespace cml::proc {
namespace {

using MiniDumpWriteDumpFn = decltype(&MiniDumpWriteDump);

// Set once by install_crash_dumps: a crashed process should load and allocate as little as possible.
std::wstring* g_directory = nullptr;
std::wstring* g_program = nullptr;
MiniDumpWriteDumpFn g_write = nullptr;

MiniDumpWriteDumpFn load_writer() {
    // Only the system's copy: a dbghelp.dll next to the program or in the current directory is not looked at.
    const HMODULE module = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return module == nullptr ? nullptr : reinterpret_cast<MiniDumpWriteDumpFn>(reinterpret_cast<void*>(GetProcAddress(module, "MiniDumpWriteDump")));
}

void make_directories(const std::wstring& directory) {
    for (std::size_t at = directory.find(L'\\', 3); at != std::wstring::npos; at = directory.find(L'\\', at + 1)) {
        CreateDirectoryW(directory.substr(0, at).c_str(), nullptr);  // exists already: fine; anything else shows at CreateFile
    }
}

void drop_old_dumps(const std::wstring& directory, const std::wstring& program) {
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW entry = {};
    const HANDLE find = FindFirstFileW((directory + program + L"-*.dmp").c_str(), &entry);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        names.emplace_back(entry.cFileName);
    } while (FindNextFileW(find, &entry) != 0);
    FindClose(find);
    std::sort(names.begin(), names.end());  // the name holds the time: oldest first
    for (std::size_t i = 0; i + static_cast<std::size_t>(kCrashDumpsKept) < names.size(); ++i) {
        DeleteFileW((directory + names[i]).c_str());
    }
}

LONG WINAPI on_unhandled(EXCEPTION_POINTERS* exception) {
    static std::atomic<bool> entered{false};
    if (!entered.exchange(true)) {
        const std::wstring path = write_crash_dump(*g_directory, *g_program, exception);
        if (!path.empty()) {
            std::fprintf(stderr, "%ls crashed; a dump for the vendor's support is in %ls (nothing was sent)\n", g_program->c_str(), path.c_str());
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

std::wstring crash_dump_directory() {
    wchar_t base[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    return n == 0 || n >= MAX_PATH ? std::wstring() : std::wstring(base) + L"\\Chameleon\\crashes\\";
}

std::wstring write_crash_dump(const std::wstring& directory, const std::wstring& program, _EXCEPTION_POINTERS* exception) {
    const MiniDumpWriteDumpFn write = g_write != nullptr ? g_write : load_writer();
    if (write == nullptr || directory.empty()) {
        return {};
    }
    make_directories(directory);
    SYSTEMTIME now = {};
    GetSystemTime(&now);
    wchar_t stamp[64];
    swprintf_s(stamp, L"-%04u%02u%02u-%02u%02u%02u-%lu.dmp", static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth), static_cast<unsigned>(now.wDay),
               static_cast<unsigned>(now.wHour), static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond), GetCurrentProcessId());
    const std::wstring path = directory + program + stamp;
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }
    MINIDUMP_EXCEPTION_INFORMATION info = {};
    info.ThreadId = GetCurrentThreadId();
    info.ExceptionPointers = exception;
    // Stacks and modules, not the heap: small enough to mail, and little of the user's code in it.
    const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
    const BOOL ok = write(GetCurrentProcess(), GetCurrentProcessId(), file, type, exception != nullptr ? &info : nullptr, nullptr, nullptr);
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(path.c_str());
        return {};
    }
    drop_old_dumps(directory, program);
    return path;
}

void install_crash_dumps(const wchar_t* program) {
    if (g_program != nullptr) {
        return;
    }
    g_directory = new std::wstring(crash_dump_directory());  // both live until the process has ended, crashes at exit included
    g_program = new std::wstring(program);
    g_write = load_writer();
    SetUnhandledExceptionFilter(&on_unhandled);
}

}  // namespace cml::proc

#endif  // _WIN32
