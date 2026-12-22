// WP-71 (R-41): the seeds of the `bind` fuzz target, made from the planner inputs of the unit tests.
//
//   cml_fuzz_gen_bind_seeds <tests/unit/bind> <output directory>
//
// Every `<case>.patch.obj` of tests/unit/bind/wp*/ becomes one container (bind_container.h) with the old image and its
// PDB that the unit tests plan it against: `<case>.exe` + `<case>.pdb`, and also `<case>.noref.exe` + `.pdb` where WP-66
// built an image without /OPT:REF; a case without an image of its own uses the image of the longest stem that its name
// begins with (wp64: fx_keep_9 is planned against fx.exe). The compiland is `<case>.old.obj`, as the tests name it, or that of the
// borrowed image when its PDB has no such module (wp72: many edits of the one types.old.obj), except
// where kCompilandOverrides (the unit tests' own choices) names another image or compiland; the flags set PlanInput::prove_inlined_owners (the
// pipeline always does); the label is "<set>/<case>[@<image>]". The output directory's *.bin files are replaced.
//
// A seed whose compiland is not a module of its PDB fails the run (exit 1): it could never plan, and the replay's count of
// planned seeds would hide that. The run ends with `WP71-SEEDS bind=<n> largest=<bytes> dir=<dir>` and one
// `WP71-SEEDS-SET <set> seeds=<n>` per set.
//
// The seeds are not checked in (about 100 files of 80-130 KB, copies of what tests/unit/bind already holds): the ctest
// `fuzz.seeds.bind` writes them into the build tree before `fuzz.replay.bind`, and fuzz.yml runs this before fuzzing.
// Exit code: 0; 1 when a compiland is missing from its PDB or no seed was written; 2 for a usage or I/O error.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "bind_container.h"
#include "bind_mutator.h"

namespace fs = std::filesystem;

namespace {

// The unit tests that plan a case against another image or another case's compiland than the names say: test_kept_helpers.cpp
// `Case c("fx_ksame_11", "fx", "fx_ksame_10")` (the second edit of keepsame.cpp against the first edit's compiland) and
// `Case c("fx_scope_13", "fxs")`; test_cl_inline_sites.cpp `Case c("k11_functor", "k11_functor.cl", ...)` and its siblings (WP-68:
// cl images of wp64 cases, `<case>.cl.patch.obj` planned against `<case>.cl.exe` and compiland `<case>.old.obj`). "" keeps the
// generator's choice.
struct CompilandOverride {
    const char* set;
    const char* patch;
    const char* image;
    const char* compiland;
};
constexpr CompilandOverride kCompilandOverrides[] = {
    {"wp64", "fx_ksame_11", "", "fx_ksame_10.old.obj"},
    {"wp64", "fx_scope_13", "fxs", ""},
    {"wp66", "fx_scope.cl", "", "fx_scope.old.obj"},
    {"wp66", "k11_functor.cl", "", "k11_functor.old.obj"},
    {"wp66", "k12_cross_scope.cl", "", "k12_cross_scope.old.obj"},
};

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

std::string lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// As PdbIndex::compilands_by_object_name: the object name, or its last path component, equals `name` (case-insensitive).
bool has_module(const std::vector<std::string>& modules, const std::string& name) {
    const std::string want = lower(name);
    for (const std::string& m : modules) {
        const std::size_t slash = m.find_last_of("/\\");
        if (lower(m) == want || lower(slash == std::string::npos ? m : m.substr(slash + 1)) == want) {
            return true;
        }
    }
    return false;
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
    int missing = 0;
    std::map<std::string, std::size_t> per_set;
    for (const fs::path& set : sets) {
        const std::string set_name = set.filename().string();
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
            const CompilandOverride* over = nullptr;
            for (const CompilandOverride& o : kCompilandOverrides) {
                if (set_name == o.set && c == o.patch) over = &o;
            }
            std::vector<std::string> mine;
            for (const std::string& stem : {c, c + ".noref"}) {
                if (std::find(images.begin(), images.end(), stem) != images.end()) mine.push_back(stem);
            }
            if (over != nullptr && *over->image != 0) {
                mine = {over->image};
            }
            std::string borrowed;
            if (mine.empty()) {
                std::string best;
                for (const std::string& stem : images) {
                    if (stem.find('.') == std::string::npos && c.rfind(stem + "_", 0) == 0 && stem.size() > best.size()) best = stem;
                }
                if (!best.empty()) mine.push_back(best);
                borrowed = best;
            }
            std::vector<std::uint8_t> obj;
            if (mine.empty() || !read_all(set / (c + ".patch.obj"), &obj)) {
                std::fprintf(stderr, "gen_bind_seeds: %s/%s.patch.obj has no old image\n", set_name.c_str(), c.c_str());
                ++missing;
                continue;
            }
            std::string compiland = over != nullptr && *over->compiland != 0 ? std::string(over->compiland) : c + ".old.obj";
            for (const std::string& stem : mine) {
                std::vector<std::uint8_t> pdb;
                std::vector<std::uint8_t> exe;
                if (!read_all(set / (stem + ".pdb"), &pdb) || !read_all(set / (stem + ".exe"), &exe)) {
                    std::fprintf(stderr, "gen_bind_seeds: cannot read %s/%s.pdb or .exe\n", set_name.c_str(), stem.c_str());
                    return 2;
                }
                const std::vector<std::string> modules = cml::fuzz::bind::module_object_names(pdb.data(), pdb.size());
                if (over == nullptr && stem == borrowed && !has_module(modules, compiland)) {
                    compiland = stem + ".old.obj";
                }
                if (!has_module(modules, compiland)) {
                    std::fprintf(stderr, "gen_bind_seeds: %s/%s.pdb has no compiland '%s' (the case %s could never plan; add the unit test's "
                                         "compiland to kCompilandOverrides)\n",
                                 set_name.c_str(), stem.c_str(), compiland.c_str(), c.c_str());
                    ++missing;
                    continue;
                }
                const std::string label = set_name + "/" + c + (stem == c ? std::string() : "@" + stem);
                const std::vector<std::uint8_t> bytes =
                    cml::fuzz::bind::make_container(cml::fuzz::bind::kFlagProveOwners, pdb, obj, exe, compiland, label);
                const std::string file = set_name + "_" + c + (stem == c ? std::string() : "@" + stem) + ".bin";
                std::ofstream o(out_dir / file, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                if (!o) {
                    std::fprintf(stderr, "gen_bind_seeds: cannot write %s\n", (out_dir / file).string().c_str());
                    return 2;
                }
                ++written;
                ++per_set[set_name];
                largest = std::max(largest, bytes.size());
            }
        }
    }
    for (const auto& [name, count] : per_set) {
        std::printf("WP71-SEEDS-SET %s seeds=%zu\n", name.c_str(), count);
    }
    std::printf("WP71-SEEDS bind=%zu largest=%zu dir=%s\n", written, largest, out_dir.string().c_str());
    if (missing != 0) {
        std::fprintf(stderr, "gen_bind_seeds: %d case(s) without a usable old image or compiland\n", missing);
        return 1;
    }
    return written == 0 ? 1 : 0;
}
