#pragma once

// WP-71: what a replay of a target's seeds must reach, so that a replay that runs but exercises nothing (no seed plans, no
// rewrite succeeds, no hook record is read) fails instead of passing.
//
// The targets `bind`, `toolchain` and `userhooks` count what their inputs reached (fuzz_<target>.cpp) and call report() when
// the process ends normally. It prints `WP71-COUNT target=<t> <key>=<n>` for every count, and, when the environment variable
// CML_FUZZ_EXPECT names a file, checks its lines
//
//   min <key> <n>     the count must be at least n
//   max <key> <n>     the count must be at most n
//   (a key the target does not count fails the line)
//   # ...             a comment
//
// and prints `WP71-EXPECT target=<t> result=pass` or `WP71-EXPECT target=<t> result=fail` with one `WP71-EXPECT-FAILED ...` line per
// unmet line (an unreadable file fails too). The ctest `fuzz.replay.<t>` runs the target through run_replay.cmake, which also
// requires exit code 0 (the line is printed from a static destructor, before a sanitizer's exit handler can still fail the
// process), and fuzz.yml's replay step checks both as well. The files are tests/fuzz/expect/<t>.txt; a WP that changes what the seeds reach (a planner
// rule that makes a seed refuse, new unit triples) updates them in the same PR, from the WP71-COUNT lines of the replay.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

namespace cml::fuzz {

// Value of an environment variable ("" when unset); _dupenv_s on Windows (getenv is deprecated there, /WX).
inline std::string env_value(const char* name) {
#if defined(_WIN32)
    char* buffer = nullptr;
    std::size_t size = 0;
    std::string out;
    if (_dupenv_s(&buffer, &size, name) == 0 && buffer != nullptr) {
        out = buffer;
        std::free(buffer);
    }
    return out;
#else
    const char* v = std::getenv(name);
    return v != nullptr ? v : "";
#endif
}

inline void report(const char* target, const std::map<std::string, unsigned long long>& counts) {
    for (const auto& [key, n] : counts) {
        std::fprintf(stderr, "WP71-COUNT target=%s %s=%llu\n", target, key.c_str(), n);
    }
    const std::string path = env_value("CML_FUZZ_EXPECT");
    if (path.empty()) {
        return;
    }
    std::ifstream in(path);
    bool pass = static_cast<bool>(in);
    if (!pass) {
        std::fprintf(stderr, "WP71-EXPECT-FAILED target=%s cannot read %s\n", target, path.c_str());
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::istringstream fields(line);
        std::string op;
        std::string key;
        unsigned long long want = 0;
        if (!(fields >> op >> key >> want) || (op != "min" && op != "max")) {
            std::fprintf(stderr, "WP71-EXPECT-FAILED target=%s unreadable line '%s' in %s\n", target, line.c_str(), path.c_str());
            pass = false;
            continue;
        }
        const auto it = counts.find(key);
        if (it == counts.end()) {
            // A key the target does not count: a misspelt or stale line would otherwise pass (a `max`) or fail for the wrong
            // reason (a `min`).
            std::fprintf(stderr, "WP71-EXPECT-FAILED target=%s unknown key '%s' in %s\n", target, key.c_str(), path.c_str());
            pass = false;
            continue;
        }
        const unsigned long long have = it->second;
        if (op == "min" ? have < want : have > want) {
            std::fprintf(stderr, "WP71-EXPECT-FAILED target=%s %s %s %llu: the replay reached %llu\n", target, op.c_str(), key.c_str(), want, have);
            pass = false;
        }
    }
    std::fprintf(stderr, "WP71-EXPECT target=%s result=%s\n", target, pass ? "pass" : "fail");
}

}  // namespace cml::fuzz
