// WP-72 (ADR-0051): an edit that existing objects or variables do not fit is refused, and an edit that they do fit is not.
//
// The inputs are real: wp72/types.pdb and wp72/plain.pdb are the running programs, wp72/<source>_<edit>.patch.obj the patches, built
// by wp72/build.sh (clang-cl 18, lld-link) from one source per program with one macro per edit. cl is covered by the scenario
// type_layouts (tests/harness/scenarios), which runs with both compilers.
#include <algorithm>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "cml/coff/coff.h"
#include "cml/core/bind_plan.h"
#include "cml/core/type_layouts.h"
#include "cml/pdb/index.h"
#include "doctest.h"

using namespace cml;
using namespace cml::core;

namespace {

TypeLayoutCheck check(const std::string& program, const std::string& edit, const PatchedTypes& patched = {}) {
    const std::string dir = std::string(CML_BIND_WP72_DIR) + "/";
    auto pdb = pdb::PdbIndex::open_pdb(dir + program + ".pdb");
    REQUIRE_MESSAGE(pdb.has_value(), pdb.error().message);
    std::ifstream in(dir + program + "_" + edit + ".patch.obj", std::ios::binary);
    REQUIRE_MESSAGE(in.good(), edit);
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::byte> bytes(raw.size());
    std::transform(raw.begin(), raw.end(), bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
    auto object = coff::Object::parse(coff::ByteSpan(bytes.data(), bytes.size()));
    REQUIRE_MESSAGE(object.has_value(), object.error().message);

    bind::PlanInput plan_input;
    plan_input.object = &*object;
    plan_input.object_name = edit;
    plan_input.module_pdb = pdb->get();
    plan_input.module_name = program + ".exe";
    plan_input.module_base = 0x140000000ull;
    plan_input.compiland = program + ".old.obj";
    auto plan = bind::plan_bind(plan_input);
    REQUIRE_MESSAGE(plan.has_value(), plan.error().format());

    TypeLayoutInput input;
    input.object = &*object;
    input.object_name = edit;
    input.module_pdb = pdb->get();
    input.plan = &*plan;
    input.patched = patched;
    return check_type_layouts(input);
}

struct Refusal {
    const char* program;
    const char* edit;
    std::uint32_t id;
    const char* says;
};

}  // namespace

TEST_CASE("type layouts: an edit that existing objects do not fit is refused and says which member") {
    const Refusal refusals[] = {
        {"types", "appended", 3103, "'Item': member 'extra' was added; 32 -> 40 bytes"},
        {"types", "swapped", 3103, "'Vec': member 'y' moved from offset 4 to 0"},  // same size, same types: x and y would change places
        {"types", "hidden", 3103, "Hidden': member 'before' was added"},           // in an unnamed namespace
        {"types", "retyped", 3103, "'Item': the type of member 'count' changed"},  // int -> float
        {"types", "bits", 3103, "'Item': the type of member 'flags' changed"},
        {"types", "grown_union", 3103, "'Item': member 'i' moved"},
        {"types", "unnamed", 3103, "'Unnamed': member 'z' was added"},  // typedef struct { }
        {"types", "local", 3103, "'step::Local': member 'm' was added"},
        {"types", "virtual", 3103, "'Square': its table of virtual functions changed (2 -> 3 entries)"},  // the base's definition is not in the object
        {"types", "array", 3105, "'g_table' (16 -> 32 bytes)"},
        {"types", "function_static", 3105, "'calls' (4 -> 8 bytes)"},
        {"plain", "node", 3103, "'Node': member 'weight' was added"},
        {"plain", "typedef", 3103, "'Pair': member 'b' was added; 4 -> 8 bytes"},
    };
    for (const Refusal& r : refusals) {
        CAPTURE(r.edit);
        const TypeLayoutCheck c = check(r.program, r.edit);
        REQUIRE(c.changes.size() == 1);
        CHECK(c.changes[0].code == r.id);
        CHECK_MESSAGE(c.changes[0].message.find(r.says) != std::string::npos, c.changes[0].message);
        CHECK(c.changes[0].what_to_do.find("accept_layout_changes") != std::string::npos);
    }
}

TEST_CASE("type layouts: an edit that existing objects fit is not refused") {
    // renamed: a member's name; unsigned, enumerated, constant: the same bytes under another type; the rest adds something new.
    for (const char* edit : {"same", "body", "renamed", "unsigned", "enumerated", "constant", "static_member", "method", "new_type", "lambda"}) {
        CAPTURE(edit);
        const TypeLayoutCheck c = check("types", edit);
        CHECK_MESSAGE(c.changes.empty(), c.changes.front().message);
        CHECK(c.warnings.empty());
        CHECK(c.types >= 7);
        CHECK(c.variables >= 9);
    }
    for (const char* edit : {"same", "body"}) {
        const TypeLayoutCheck c = check("plain", edit);
        CHECK(c.changes.empty());
        CHECK(c.types == 2);
        CHECK(c.variables == 3);
    }
}

TEST_CASE("type layouts: the class that was edited is named before the ones that only grew with it") {
    const TypeLayoutCheck c = check("types", "appended");
    REQUIRE(c.changes.size() == 1);
    const std::string& text = c.changes[0].message;
    CHECK(text.find("The layout of 2 types changed: 'Item'") == 0);
    CHECK(text.find("'Box<Item>': 32 -> 40 bytes") != std::string::npos);
}

TEST_CASE("type layouts: a new override works for new objects only, which is a warning") {
    const TypeLayoutCheck c = check("types", "override");
    CHECK(c.changes.empty());
    REQUIRE(c.warnings.size() == 1);
    CHECK(c.warnings[0].code == 3106);
    CHECK(c.warnings[0].message.find("'Square' now overrides 'sides'") == 0);
}

TEST_CASE("type layouts: what a patch introduced is compared with the next patch, and forgotten when it is reverted") {
    const TypeLayoutCheck first = check("types", "new_type");
    REQUIRE(first.introduced.types.count(".?AUFresh@@") == 1);
    REQUIRE(first.introduced.variables.size() == 1);
    CHECK(first.introduced.variables.begin()->first == "?g_fresh@@3UFresh@@A");

    PatchedTypes module;
    const PatchedTypes::Undo undo = module.add(first.introduced);
    CHECK(check("types", "new_type", module).changes.empty());
    module.types[".?AUFresh@@"].fields.clear();  // as if the first patch had an empty Fresh
    module.types[".?AUFresh@@"].size = 1;
    const TypeLayoutCheck second = check("types", "new_type", module);
    REQUIRE(second.changes.size() == 1);
    CHECK(second.changes[0].message.find("'Fresh': member 'z' was added; 1 -> 4 bytes") != std::string::npos);
    module.restore(undo);
    CHECK(module.empty());

    // An accepted change is what the next edit is compared with: the same source again is no change, and going back is one.
    const TypeLayoutCheck accepted = check("types", "appended");
    module.add(accepted.introduced);
    CHECK(check("types", "appended", module).changes.empty());
    CHECK(check("types", "same", module).changes.size() == 1);
}
