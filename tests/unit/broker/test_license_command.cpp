// ADR-0050: `cml_broker license` in a build that enforces nothing (every development build). The commands of a build with a public
// key are run by tools/package/license_smoke.ps1 against the packaged broker.
#include <cstdio>
#include <string>
#include <vector>

#include "cml/core/license_command.h"
#include "cml/ipc/json.h"
#include "cml/license/commercial.h"
#include "doctest.h"

using namespace cml;

namespace {

struct Run {
    int code = 0;
    std::string out;
    std::string err;
};

std::FILE* scratch() {
#if defined(_MSC_VER)  // where std::tmpfile is an error (C4996)
    std::FILE* f = nullptr;
    return tmpfile_s(&f) == 0 ? f : nullptr;
#else
    return std::tmpfile();
#endif
}

std::string drain(std::FILE* f) {
    std::string text;
    std::rewind(f);
    for (int c = std::fgetc(f); c != EOF; c = std::fgetc(f)) {
        text.push_back(static_cast<char>(c));
    }
    std::fclose(f);
    return text;
}

Run run(const std::vector<std::string>& args) {
    std::FILE* out = scratch();
    std::FILE* err = scratch();
    REQUIRE(out != nullptr);
    REQUIRE(err != nullptr);
    Run r;
    r.code = core::run_license_command(args, out, err);
    r.out = drain(out);
    r.err = drain(err);
    return r;
}

}  // namespace

TEST_CASE("license: a development build says that it needs none") {
    if (license::enforced()) {
        return;  // configured with CML_LICENSE_PUBLIC_KEYS
    }
    const Run plain = run({});
    CHECK(plain.code == 0);
    CHECK(plain.out.rfind("development: ", 0) == 0);

    const Run json = run({"status", "--json"});
    CHECK(json.code == 0);
    const Result<ipc::json::Value> v = ipc::json::parse(json.out);
    REQUIRE(v.has_value());
    CHECK(v->get_bool("ok"));
    CHECK_FALSE(v->get_bool("enforced", true));
    CHECK(v->get_string("state") == "development");

    const Run install = run({"install", "CML1.x.y", "--json"});
    CHECK(install.code == 1);
    const Result<ipc::json::Value> refused = ipc::json::parse(install.out);
    REQUIRE(refused.has_value());
    CHECK_FALSE(refused->get_bool("ok", true));
    CHECK(refused->get_string("id") == "CML5989");
}

TEST_CASE("license: usage errors") {
    for (const std::vector<std::string>& args : std::vector<std::vector<std::string>>{{"nonsense"}, {"install"}, {"install", "a", "b"}, {"remove", "x"}, {"--frobnicate"}}) {
        const Run r = run(args);
        CHECK(r.code == 2);
        CHECK(r.err.find("usage: cml_broker license") != std::string::npos);
        CHECK(r.out.empty());
    }
    CHECK(run({"--help"}).code == 0);
}
