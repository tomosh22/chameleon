// WP-71 (R-41): the seeds of the `bind` fuzz target, made from the planner inputs of the unit tests.
//
//   cml_fuzz_gen_bind_seeds <tests/unit/bind> <output directory>
//
// Every `<case>.patch.obj` of tests/unit/bind/wp*/ becomes one container (bind_container.h) with the old image and its
// PDB that the unit tests plan it against: `<case>.exe` + `<case>.pdb`, and also `<case>.noref.exe` + `.pdb` where WP-66
// built an image without /OPT:REF; a case without an image of its own uses the image of the longest stem that its name
// begins with (wp64: fx_keep_9 is planned against fx.exe). The compiland is `<case>.old.obj`, as the tests name it; the
// flags set PlanInput::prove_inlined_owners (the pipeline always does). The output directory's *.bin files are replaced.
//
// The seeds are not checked in (about 100 files of 80-130 KB, copies of what tests/unit/bind already holds): the ctest
// `fuzz.seeds.bind` writes them into the build tree before `fuzz.replay.bind`, and fuzz.yml runs this before fuzzing.
// Exit code: 0, or 1 when no seed was written (the unit inputs went missing).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include "bind_container.h"

namespace fs = std::filesystem;

namespace {

bool read_all(const fs::path& p, std::vector<std::uint8_t>* out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return false;
    }
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    out->resize(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        (*out)[i] = static_cast<std::uint8_t>(raw[i]);
    }
    return true;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: cml_fuzz_gen_bind_seeds <tests/unit/bind> <output directory>\n");
        return 2;
    }
    const fs::path root(argv[1]);
    const fs::path out_dir(argv[2]);
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    for (fs::directory_iterator it(out_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == ".bin") {
            std::error_code ec2;
            fs::remove(it->path(), ec2);
        }
    }
    std::vector<fs::path> sets;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory() && it->path().filename().string().rfind("wp", 0) == 0) {
            sets.push_back(it->path());
        }
    }
    std::sort(sets.begin(), sets.end());
    std::size_t written = 0;
    std::size_t largest = 0;
    for (const fs::path& set : sets) {
        std::vector<std::string> objects;
        std::vector<std::string> images;  // stems that have both .exe and .pdb
        for (fs::directory_iterator it(set, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            if (ends_with(name, ".patch.obj")) {
                objects.push_back(name.substr(0, name.size() - 10));
            } else if (ends_with(name, ".pdb") && fs::exists(set / (name.substr(0, name.size() - 4) + ".exe"))) {
                images.push_back(name.substr(0, name.size() - 4));
            }
        }
        std::sort(objects.begin(), objects.end());
        for (const std::string& c : objects) {
            std::vector<std::string> mine;
            for (const std::string& stem : {c, c + ".noref"}) {
                if (std::find(images.begin(), images.end(), stem) != images.end()) mine.push_back(stem);
            }
            if (mine.empty()) {
                std::string best;
                for (const std::string& stem : images) {
                    if (stem.find('.') == std::string::npos && c.rfind(stem + "_", 0) == 0 && stem.size() > best.size()) best = stem;
                }
                if (!best.empty()) mine.push_back(best);
            }
            std::vector<std::uint8_t> obj;
            if (mine.empty() || !read_all(set / (c + ".patch.obj"), &obj)) {
                std::fprintf(stderr, "gen_bind_seeds: %s/%s.patch.obj has no old image, skipped\n", set.filename().string().c_str(), c.c_str());
                continue;
            }
            for (const std::string& stem : mine) {
                std::vector<std::uint8_t> pdb;
                std::vector<std::uint8_t> exe;
                if (!read_all(set / (stem + ".pdb"), &pdb) || !read_all(set / (stem + ".exe"), &exe)) {
                    continue;
                }
                const std::vector<std::uint8_t> bytes = cml::fuzz::bind::make_container(cml::fuzz::bind::kFlagProveOwners, pdb, obj, exe, c + ".old.obj");
                const std::string file = set.filename().string() + "_" + c + (stem == c ? std::string() : "@" + stem) + ".bin";
                std::ofstream o(out_dir / file, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                if (!o) {
                    std::fprintf(stderr, "gen_bind_seeds: cannot write %s\n", (out_dir / file).string().c_str());
                    return 2;
                }
                ++written;
                largest = std::max(largest, bytes.size());
            }
        }
    }
    std::printf("WP71-SEEDS bind=%zu largest=%zu dir=%s\n", written, largest, out_dir.string().c_str());
    return written == 0 ? 1 : 0;
}
