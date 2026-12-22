// Local crash dumps of the broker and the UI (cml/proc/crash_dump.h).
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "cml/proc/crash_dump.h"
#include "doctest.h"

namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path = fs::temp_directory_path() / ("cml_crash_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)));
    TempDir() { fs::remove_all(path); }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::wstring directory() const { return path.wstring() + L"\\sub\\"; }
    std::vector<std::wstring> files() const {
        std::vector<std::wstring> names;
        for (const fs::directory_entry& e : fs::directory_iterator(directory())) {
            names.push_back(e.path().filename().wstring());
        }
        std::sort(names.begin(), names.end());
        return names;
    }
};

}  // namespace

TEST_CASE("crash dump: a minidump is written, its folder made") {
    const TempDir dir;
    const std::wstring path = cml::proc::write_crash_dump(dir.directory(), L"probe", nullptr);
    REQUIRE_FALSE(path.empty());
    std::ifstream in(fs::path(path), std::ios::binary);
    char magic[4] = {};
    in.read(magic, 4);
    CHECK(std::string(magic, 4) == "MDMP");
    CHECK(fs::file_size(fs::path(path)) < 32u * 1024u * 1024u);
}

TEST_CASE("crash dump: only the newest are kept, and other programs' are left alone") {
    const TempDir dir;
    fs::create_directories(fs::path(dir.directory()));
    for (int i = 0; i < 8; ++i) {
        std::ofstream(fs::path(dir.directory() + L"probe-2020010" + std::to_wstring(i) + L"-000000-1.dmp")) << "x";
    }
    std::ofstream(fs::path(dir.directory() + L"other-20200101-000000-1.dmp")) << "x";
    REQUIRE_FALSE(cml::proc::write_crash_dump(dir.directory(), L"probe", nullptr).empty());
    const std::vector<std::wstring> left = dir.files();
    CHECK(left.size() == static_cast<std::size_t>(cml::proc::kCrashDumpsKept) + 1);
    CHECK(left.front() == L"other-20200101-000000-1.dmp");
    CHECK(std::find(left.begin(), left.end(), L"probe-20200103-000000-1.dmp") == left.end());
    CHECK(std::find(left.begin(), left.end(), L"probe-20200107-000000-1.dmp") != left.end());
}

TEST_CASE("crash dump: nowhere to write is not a second failure") {
    CHECK(cml::proc::write_crash_dump(L"", L"probe", nullptr).empty());
}
