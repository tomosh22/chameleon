// WP-63 (R-69, ADR-0047): which statics an inline function's external guard guards, read from the patch's code.
//
// An inline function's statics and their guard (clang-cl's and cl's bitmask `??_B<scope>@5<n>` without thread-safe statics,
// the external `?$TSS<n>@<block>@4HA` of one static with them) are external. A constant-initialised static defines the same
// symbols as a dynamic one, so WP-59 (ADR-0046) refused (CML3600) an inline function that keeps `static int calls = 0;` and
// gains a dynamic static: its guard's name ties it to calls (bound) and to the new static. guard_code.cpp reads which
// statics are initialised under the guard: the bit a store sets in a register loaded from the guard (or the
// _Init_thread_header / _Init_thread_footer bracket), and the one static that the code reached only through it WRITES (any
// reference counts as a write unless the instruction is a pure read). Any other symbol of the guard's section (an alias)
// refuses. Where every static the guard initialises is new and no bound static's address is taken, the guard is new and
// the bound constant-initialised static keeps its live value; anything else, and any use that is not read, refuses as
// before.
//
// Two halves:
//   * real clang-cl 18 images: tests/unit/bind/wp63/<case>.{exe,pdb,patch.obj} (built by tests/unit/bind/wp63/build.sh; the
//     n* cases without thread-safe statics, the s* cases with them) and WP-59's b4_late / b6_const / b7_both;
//   * the reader on hand-assembled code in the shapes cl emits (its x64 code generation for a function-local static, with
//     and without /Zc:threadSafeInit-), and the shapes that must not be read.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "cml/coff/coff.h"
#include "cml/coff/writer.h"
#include "cml/core/bind_diag_ids.h"
#include "cml/core/bind_plan.h"
#include "cml/core/guard_code.h"
#include "cml/core/hook_narrowing.h"
#include "cml/pdb/index.h"
#include "cml/pe/pe.h"
#include "doctest.h"

using namespace cml;
using namespace cml::core;
using namespace cml::core::bind;

namespace {

bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

std::vector<std::byte> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in.good(), path);
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(raw.size());
    std::transform(raw.begin(), raw.end(), out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return out;
}

const char* const kCalls = "?calls@?1??counter@@YAHXZ@4HA";
const char* const kA = "?a@?1??counter@@YAHXZ@4UObj@@A";
const char* const kB = "?b@?1??counter@@YAHXZ@4UObj@@A";
const char* const kD = "?d@?1??counter@@YAHXZ@4UD@@A";
const char* const kBits = "??_B?1??counter@@YAHXZ@51";
const char* const kTss1 = "?$TSS1@?1??counter@@YAHXZ@4HA";
const char* const kTss2 = "?$TSS2@?1??counter@@YAHXZ@4HA";

// One real case: the old image, the patch, the plan (or what a failed planning decided) and the bitmask proof.
struct Case {
    std::string name;
    std::shared_ptr<const pdb::PdbIndex> pdb;
    std::vector<std::byte> object_bytes;
    std::unique_ptr<coff::Object> object;
    std::unique_ptr<pe::OwnedImage> image;
    bool planned = false;
    BindPlan plan;
    std::vector<Diag> plan_errors;
    std::vector<Diag> proof;

    // `rewrite` (WP-65): the patch object changed before it is planned (labels and unwind tables added).
    Case(const std::string& dir, const std::string& n, const std::function<std::vector<std::byte>(const std::vector<std::byte>&)>& rewrite = {}) : name(n) {
        const std::string base = dir + "/" + n;
        auto p = pdb::PdbIndex::open_pdb(base + ".pdb");
        REQUIRE_MESSAGE(p.has_value(), p.error().message);
        pdb = *p;
        object_bytes = read_file(base + ".patch.obj");
        if (rewrite) {
            object_bytes = rewrite(object_bytes);
        }
        auto o = coff::Object::parse(coff::ByteSpan(object_bytes.data(), object_bytes.size()));
        REQUIRE_MESSAGE(o.has_value(), o.error().message);
        object = std::make_unique<coff::Object>(std::move(*o));
        auto img = pe::load_image_file(base + ".exe");
        REQUIRE_MESSAGE(img.has_value(), img.error().message);
        image = std::make_unique<pe::OwnedImage>(std::move(*img));

        PlanInput in;
        in.object = object.get();
        in.object_name = n + ".patch.obj";
        in.module_pdb = pdb.get();
        in.module_name = n + ".exe";
        in.module_base = 0x140000000ull;
        in.compiland = n + ".old.obj";
        BindPlan partial;
        auto r = plan_bind(in, &plan_errors, &partial);
        planned = r.has_value();
        plan = planned ? std::move(*r) : std::move(partial);

        NarrowInput ni;
        ni.object = object.get();
        ni.plan = &plan;
        ni.old_image = &image->image;
        ni.load_base = in.module_base;
        ni.is_hooked = [](std::uint64_t) { return false; };
        proof = prove_bitmask_guards(ni);
    }

    const SymbolDecision& decision(const std::string& symbol) const {
        const SymbolDecision* d = plan.find_decision(symbol);
        REQUIRE_MESSAGE(d != nullptr, symbol);
        return *d;
    }
    const Diag* plan_error(const char* code_id) const {
        for (const Diag& d : plan_errors) {
            if (d.id() == code_id) {
                return &d;
            }
        }
        return nullptr;
    }
    void no_guard_warning() const {
        for (const Diag& w : plan.warnings) {
            CHECK_MESSAGE(w.code != diag::kGuardUnmatched, w.message);
        }
    }
};

Case wp63(const std::string& n) { return Case(CML_BIND_WP63_DIR, n); }
Case wp59(const std::string& n) { return Case(CML_BIND_WP59_DIR, n); }

}  // namespace

TEST_CASE("R-69: an inline function keeps its constant-initialised static and gains a dynamic one, bitmask (b6): calls kept, a and the bitmask new") {
    // clang-cl 18 /Zc:threadSafeInit-: calls is static number 0 and tests no bit; a takes bit 1 (0x2). The code claims 0x2
    // only, and its region refers to a only: the bitmask guards a, which is new. Until WP-63: CML3600 (WP-59 review item 2).
    const Case c = wp59("b6_const");
    for (const Diag& e : c.plan_errors) {
        CHECK_MESSAGE(false, e.message);
    }
    REQUIRE(c.planned);
    CHECK(c.decision(kCalls).decision == DecisionKind::BindOldData);
    CHECK(c.decision(kA).decision == DecisionKind::PatchNewData);
    CHECK(c.decision(kBits).decision == DecisionKind::PatchNewData);
    CHECK(contains(c.decision(kBits).reason, "read from the patch's code"));
    CHECK(c.plan.bitmask_guards.empty());
    CHECK(c.proof.empty());
    c.no_guard_warning();
}

TEST_CASE("R-69: the same with thread-safe statics (s1): a's guard $TSS1 initialises a only, calls kept") {
    // a's guard is `$TSS1` (calls is number 0 and has none); its name ties it to calls and a (one block). The bracket
    // _Init_thread_header .. _Init_thread_footer of `$TSS1` refers to a only.
    const Case c = wp63("s1_const");
    for (const Diag& e : c.plan_errors) {
        CHECK_MESSAGE(false, e.message);
    }
    REQUIRE(c.planned);
    CHECK(c.decision(kCalls).decision == DecisionKind::BindOldData);
    CHECK(c.decision(kA).decision == DecisionKind::PatchNewData);
    CHECK(c.decision(kTss1).decision == DecisionKind::PatchNewData);
    CHECK(c.plan.bitmask_guards.empty());
    c.no_guard_warning();
}

TEST_CASE("R-69: a constant-initialised static made dynamic next to the new one stays refused, with and without thread-safe statics (b7, s2)") {
    // b7: the code claims calls' bit (0x1) and a's (0x2); s2: `$TSS0` initialises calls, `$TSS1` a. A bound static is
    // initialised under a guard next to a new one (b7), or under a guard the old image does not have (s2): CML3600.
    const Case b7 = wp59("b7_both");
    CHECK_FALSE(b7.planned);
    const Diag* d = b7.plan_error("CML3600");
    REQUIRE(d != nullptr);
    CAPTURE(d->message);
    CHECK(contains(d->message, kBits));
    CHECK(contains(d->message, "the patch's code initialises"));
    CHECK(contains(d->message, "counter::calls"));
    CHECK(contains(d->message, "counter::a"));

    const Case s2 = wp63("s2_both");
    CHECK_FALSE(s2.planned);
    const Diag* e = s2.plan_error("CML3600");
    REQUIRE(e != nullptr);
    CAPTURE(e->message);
    CHECK(contains(e->message, "?$TSS0@?1??counter@@YAHXZ@4HA"));
    CHECK(contains(e->message, "counter::calls"));
    CHECK(contains(e->message, "the patch's code initialises"));
    CHECK(s2.decision(kCalls).decision == DecisionKind::BindOldData);
}

TEST_CASE("R-69: a constant-initialised static made dynamic, alone, stays refused (b4): the code initialises the bound a") {
    const Case c = wp59("b4_late");
    CHECK_FALSE(c.planned);
    const Diag* d = c.plan_error("CML3600");
    REQUIRE(d != nullptr);
    CAPTURE(d->message);
    CHECK(contains(d->message, "the old image has no bitmask of that name"));
    CHECK(contains(d->message, "the patch's code initialises"));
    CHECK(contains(d->message, "counter::a"));
}

TEST_CASE("R-69: two new dynamic statics, one with a destructor (/EHsc), next to the kept calls (n3 bitmask, s3 thread-safe)") {
    // n3: bits 0x2 (a) and 0x4 (d, registered with atexit); the EH funclets clear the bits (`and byte ptr [bitmask], ~bit`),
    // which claims nothing. s3: `$TSS1` (a) and `$TSS2` (d); the funclets call _Init_thread_abort.
    const Case n3 = wp63("n3_dtor");
    for (const Diag& e : n3.plan_errors) {
        CHECK_MESSAGE(false, e.message);
    }
    REQUIRE(n3.planned);
    CHECK(n3.decision(kCalls).decision == DecisionKind::BindOldData);
    CHECK(n3.decision(kA).decision == DecisionKind::PatchNewData);
    CHECK(n3.decision(kD).decision == DecisionKind::PatchNewData);
    CHECK(n3.decision(kBits).decision == DecisionKind::PatchNewData);
    n3.no_guard_warning();

    const Case s3 = wp63("s3_dtor");
    for (const Diag& e : s3.plan_errors) {
        CHECK_MESSAGE(false, e.message);
    }
    REQUIRE(s3.planned);
    CHECK(s3.decision(kCalls).decision == DecisionKind::BindOldData);
    CHECK(s3.decision(kTss1).decision == DecisionKind::PatchNewData);
    CHECK(s3.decision(kTss2).decision == DecisionKind::PatchNewData);
    s3.no_guard_warning();
}

TEST_CASE("R-69: the inline function inlined into its caller twice (n4): both copies claim a's bit, calls kept") {
    const Case c = wp63("n4_inl");
    for (const Diag& e : c.plan_errors) {
        CHECK_MESSAGE(false, e.message);
    }
    REQUIRE(c.planned);
    CHECK(c.decision(kCalls).decision == DecisionKind::BindOldData);
    CHECK(c.decision(kA).decision == DecisionKind::PatchNewData);
    CHECK(c.decision(kBits).decision == DecisionKind::PatchNewData);
}

TEST_CASE("R-69: a new dynamic static next to a bound dynamic one stays refused (n5): the code initialises both under the bitmask") {
    const Case c = wp63("n5_kept");
    CHECK_FALSE(c.planned);
    const Diag* d = c.plan_error("CML3600");
    REQUIRE(d != nullptr);
    CAPTURE(d->message);
    CHECK(contains(d->message, kBits));
    CHECK(contains(d->message, "counter::b"));
    CHECK(contains(d->message, "the patch's code initialises"));
    CHECK(c.decision(kB).decision == DecisionKind::PatchNewData);
}

TEST_CASE("R-69: the bound constant-initialised static's address in a register keeps the refusal (n6): a region could write it") {
    // As b6, but counter() passes &calls to keep(): `lea rcx, [calls]`. The code claims only a's bit, yet calls' address is
    // in a register in the code that uses the bitmask, so a region that names a only could still write calls through it.
    const Case c = wp63("n6_addr");
    CHECK_FALSE(c.planned);
    const Diag* d = c.plan_error("CML3600");
    REQUIRE(d != nullptr);
    CAPTURE(d->message);
    CHECK(contains(d->message, kBits));
    CHECK(contains(d->message, "it takes the address of 'counter::calls'"));
    CHECK(c.decision(kCalls).decision == DecisionKind::BindOldData);
}

// ---- the reader on hand-assembled code ---------------------------------------------------------

namespace {

// A code section assembled byte by byte; `field` appends a 4-byte relocated field.
struct Asm {
    std::vector<std::uint8_t> bytes;
    std::vector<GuardCodeReloc> relocs;
    std::vector<std::uint32_t> starts;
    std::vector<GuardEntryRef> entries;
    std::vector<std::uint32_t> funclets;  // the EH funclets' starts (the planner: symbols named `?dtor$<n>@...`, `.text$x`)

    Asm& raw(std::initializer_list<int> b) {
        for (const int v : b) {
            bytes.push_back(static_cast<std::uint8_t>(v));
        }
        return *this;
    }
    // A REL32_k field (cl's spelling: the addend is the offset into the target) for `target`.
    Asm& rel(const std::string& target, int k = 0, std::int32_t addend = 0, std::int32_t section = 0) {
        GuardCodeReloc r;
        r.offset = static_cast<std::uint32_t>(bytes.size());
        r.width = 4;
        r.rel_tail = static_cast<std::int8_t>(k);
        r.target = target;
        r.target_section = section;
        relocs.push_back(r);
        for (int i = 0; i < 4; ++i) {
            bytes.push_back(static_cast<std::uint8_t>((static_cast<std::uint32_t>(addend) >> (8 * i)) & 0xFFu));
        }
        return *this;
    }
    Asm& secrel(const std::string& target) {
        GuardCodeReloc r;
        r.offset = static_cast<std::uint32_t>(bytes.size());
        r.width = 4;
        r.target = target;
        relocs.push_back(r);
        raw({0, 0, 0, 0});
        return *this;
    }
    std::uint32_t here() const { return static_cast<std::uint32_t>(bytes.size()); }
    // Patches the rel8 of the branch whose opcode is at `at` to jump to `to`.
    void jump8(std::uint32_t at, std::uint32_t to) { bytes[at + 1] = static_cast<std::uint8_t>(static_cast<std::int32_t>(to) - static_cast<std::int32_t>(at + 2)); }

    GuardCodeSection section(const std::string& name) const {
        GuardCodeSection s;
        s.name = name;
        s.data = std::span<const std::byte>(reinterpret_cast<const std::byte*>(bytes.data()), bytes.size());
        s.relocs = relocs;
        s.function_starts = starts;
        s.entry_refs = entries;
        s.funclet_starts = funclets;
        return s;
    }
};

const char* const kG = "?$TSS0@?1??counter@@YAHXZ@4HA";  // cl: a, the first guarded static of the function, takes $TSS0
const char* const kM = "??_B?1??counter@@YAHXZ@51";

std::map<std::string, std::int32_t, std::less<>> candidates() { return {{kCalls, 3}, {kA, 4}}; }

// cl /O2, thread-safe statics (its code generation for `static Obj a = make(100);` next to `static int calls = 0;`):
//   mov eax,[G]; mov ecx,[_tls_index]; mov rdx,gs:[58h]; mov rcx,[rdx+rcx*8]; cmp eax,[rcx+_Init_thread_epoch]; jle done
//   lea rcx,[G]; call _Init_thread_header; cmp dword ptr [G],-1; jne done
//   mov ecx,100; call make; mov [a],rax; lea rcx,[G]; call _Init_thread_footer
//   done: inc dword ptr [calls]; mov eax,[calls]; ret
// `options`: 'h' hoists the guard's address into rbx (lea rbx,[G]; mov rcx,rbx), 'c' writes calls in the bracket too,
// 'n' writes another static instead of a, 'j' adds a jump from behind the function into the bracket, 'z' a jmp to the next
// instruction after the call of make (clang -O0), 't' a branch out of the bracket to a tail call behind the function,
// 'x' a branch to an inlined throw behind the function (`call _CxxThrowException; int3`), 'i' the same with `int 3`
// (CD 03) instead of int3, 'r' a conditional tail call out of the bracket (`jne ?elsewhere`, rel32 with a relocation),
// 's' a branch from the bracket to the start of a sibling function behind it; WP-65: 'p' calls the header and the footer
// through the import table (`call [rip+__imp_...]`), 'a' branches from the bracket to `lea rcx, [G]; call
// _Init_thread_abort; jmp done` behind the function (the initialiser abandoned), 'A' the same with `mov dword ptr [calls], 0`
// behind the call, 'J' to `lea rcx, [G]; jmp _Init_thread_abort` (review 1, item 1).
Asm cl_thread_safe(const std::string& options = "") {
    Asm s;
    s.raw({0x48, 0x83, 0xEC, 0x28});                   // sub rsp, 28h
    s.raw({0x8B, 0x05}).rel(kG);                        // mov eax, [rip+G]
    s.raw({0x8B, 0x0D}).rel("_tls_index");              // mov ecx, [rip+_tls_index]
    s.raw({0x65, 0x48, 0x8B, 0x14, 0x25, 0x58, 0, 0, 0});  // mov rdx, gs:[58h]
    s.raw({0x48, 0x8B, 0x0C, 0xCA});                   // mov rcx, [rdx+rcx*8]
    s.raw({0x3B, 0x81}).secrel("_Init_thread_epoch");   // cmp eax, [rcx+_Init_thread_epoch]
    const std::uint32_t jle = s.here();
    s.raw({0x7E, 0x00});                                // jle done
    if (options.find('h') != std::string::npos) {
        s.raw({0x48, 0x8D, 0x1D}).rel(kG);              // lea rbx, [rip+G]
        s.raw({0x48, 0x8B, 0xCB});                      // mov rcx, rbx
    } else {
        s.raw({0x48, 0x8D, 0x0D}).rel(kG);              // lea rcx, [rip+G]
    }
    if (options.find('p') != std::string::npos) {
        s.raw({0xFF, 0x15}).rel("__imp__Init_thread_header");  // call [rip+__imp__Init_thread_header]
    } else {
        s.raw({0xE8}).rel("_Init_thread_header");       // call _Init_thread_header
    }
    s.raw({0x83, 0x3D}).rel(kG, 1).raw({0xFF});         // cmp dword ptr [rip+G], -1
    const std::uint32_t jne = s.here();
    s.raw({0x75, 0x00});                                // jne done
    const std::uint32_t inside = s.here();
    s.raw({0xB9, 0x64, 0, 0, 0});                       // mov ecx, 100
    s.raw({0xE8}).rel("?make@@YA?AUObj@@H@Z");          // call make
    if (options.find('z') != std::string::npos) {
        s.raw({0xEB, 0x00});                            // jmp next (clang -O0: an invoke's normal destination)
    }
    s.raw({0x48, 0x89, 0x05}).rel(options.find('n') != std::string::npos ? "?other@@3HA" : kA);  // mov [rip+a], rax
    if (options.find('c') != std::string::npos) {
        s.raw({0x89, 0x05}).rel(kCalls);                // mov [rip+calls], eax
    }
    std::uint32_t out_jne = 0xFFFFFFFFu;
    if (options.find('r') != std::string::npos) {
        s.raw({0x85, 0xC0});                            // test eax, eax
        s.raw({0x0F, 0x85}).rel("?elsewhere@@YAXXZ");   // jne elsewhere (a conditional tail call)
    }
    if (options.find('t') != std::string::npos || options.find('x') != std::string::npos || options.find('i') != std::string::npos ||
        options.find('s') != std::string::npos || options.find('a') != std::string::npos || options.find('A') != std::string::npos ||
        options.find('J') != std::string::npos) {
        s.raw({0x85, 0xC0});                            // test eax, eax
        out_jne = s.here();
        s.raw({0x75, 0x00});                            // jne out (behind the function)
    }
    s.raw({0x48, 0x8D, 0x0D}).rel(kG);                  // lea rcx, [rip+G]
    if (options.find('p') != std::string::npos) {
        s.raw({0xFF, 0x15}).rel("__imp__Init_thread_footer");  // call [rip+__imp__Init_thread_footer]
    } else {
        s.raw({0xE8}).rel("_Init_thread_footer");       // call _Init_thread_footer
    }
    const std::uint32_t done = s.here();
    s.raw({0xFF, 0x05}).rel(kCalls);                    // inc dword ptr [rip+calls]
    s.raw({0x8B, 0x05}).rel(kCalls);                    // mov eax, [rip+calls]
    s.raw({0x48, 0x83, 0xC4, 0x28});                   // add rsp, 28h
    s.raw({0xC3});                                      // ret
    if (options.find('j') != std::string::npos) {
        const std::uint32_t back = s.here();
        s.raw({0xEB, 0x00});                            // jmp inside
        s.jump8(back, inside);
    }
    if (out_jne != 0xFFFFFFFFu) {
        s.jump8(out_jne, s.here());
        if (options.find('J') != std::string::npos) {
            s.raw({0x48, 0x8D, 0x0D}).rel(kG);          // out: lea rcx, [rip+G]
            s.raw({0xE9}).rel("_Init_thread_abort");    //      jmp _Init_thread_abort
            s.raw({0xCC, 0xCC});
        } else if (options.find('a') != std::string::npos || options.find('A') != std::string::npos) {
            s.raw({0x48, 0x8D, 0x0D}).rel(kG);          // out: lea rcx, [rip+G]
            s.raw({0xE8}).rel("_Init_thread_abort");    //      call _Init_thread_abort
            if (options.find('A') != std::string::npos) {
                s.raw({0xC7, 0x05}).rel(kCalls, 4).raw({0, 0, 0, 0});  // mov dword ptr [rip+calls], 0 (behind the call)
            }
            const std::uint32_t back = s.here();
            s.raw({0xEB, 0x00});                        //      jmp done
            s.jump8(back, done);
        } else if (options.find('s') != std::string::npos) {
            s.starts.push_back(s.here());               // out: a sibling function
            s.raw({0x33, 0xC0});                        //   xor eax, eax
            s.raw({0xC3});                              //   ret
        } else if (options.find('i') != std::string::npos) {
            s.raw({0xE8}).rel("_CxxThrowException");    // out: call _CxxThrowException
            s.raw({0xCD, 0x03});                        // int 3 (not int3)
        } else if (options.find('t') != std::string::npos) {
            s.raw({0xE9}).rel("?elsewhere@@YAXXZ");     // out: jmp elsewhere (a tail call)
        } else {
            s.raw({0xE8}).rel("_CxxThrowException");    // out: call _CxxThrowException
            s.raw({0xCC});                              // int3
        }
    }
    s.jump8(jle, done);
    s.jump8(jne, done);
    return s;
}

// cl /O2 /Zc:threadSafeInit- (bitmask; `options` as above, 'm' sets the bit with `or dword ptr [M], 1` directly, '3' or's 3,
// 'v' stores a plain value instead of an or, 'e' adds an EH funclet that clears the bit):
//   mov eax,[M]; test al,1; jne done; or eax,1; mov [M],eax; mov ecx,100; call make; mov [a],rax
//   done: inc dword ptr [calls]; mov eax,[calls]; ret
Asm cl_bitmask(const std::string& options = "") {
    Asm s;
    s.raw({0x8B, 0x05}).rel(kM);                        // mov eax, [rip+M]
    s.raw({0xA8, 0x01});                                // test al, 1
    const std::uint32_t jne = s.here();
    s.raw({0x75, 0x00});                                // jne done
    if (options.find('m') != std::string::npos) {
        s.raw({0x83, 0x0D}).rel(kM, 1).raw({0x01});     // or dword ptr [rip+M], 1
    } else {
        if (options.find('v') != std::string::npos) {
            s.raw({0xB8, 0x01, 0, 0, 0});               // mov eax, 1
        } else {
            s.raw({0x83, 0xC8, options.find('3') != std::string::npos ? 0x03 : 0x01});  // or eax, 1 (or 3)
        }
        s.raw({0x89, 0x05}).rel(kM);                    // mov [rip+M], eax
    }
    s.raw({0xB9, 0x64, 0, 0, 0});                       // mov ecx, 100
    s.raw({0xE8}).rel("?make@@YA?AUObj@@H@Z");          // call make
    if (options.find('z') != std::string::npos) {
        s.raw({0xEB, 0x00});                            // jmp next (clang -O0: an invoke's normal destination)
    }
    s.raw({0x48, 0x89, 0x05}).rel(options.find('n') != std::string::npos ? "?other@@3HA" : kA);  // mov [rip+a], rax
    if (options.find('c') != std::string::npos) {
        s.raw({0x89, 0x05}).rel(kCalls);                // mov [rip+calls], eax
    }
    const std::uint32_t done = s.here();
    s.raw({0xFF, 0x05}).rel(kCalls);                    // inc dword ptr [rip+calls]
    s.raw({0x8B, 0x05}).rel(kCalls);                    // mov eax, [rip+calls]
    s.raw({0xC3});                                      // ret
    if (options.find('e') != std::string::npos) {
        s.raw({0xCC, 0xCC, 0xCC});
        s.starts.push_back(s.here());                   // ?dtor$0@?0??counter@@YAHXZ@4HA
        s.raw({0x83, 0x25}).rel(kM, 1).raw({0xFE});     // and dword ptr [rip+M], -2
        s.raw({0xC3});                                  // ret
    }
    s.jump8(jne, done);
    return s;
}

GuardCodeReading read(const Asm& a, const char* guard, GuardCodeKind kind, std::string_view data_reference = {},
                      const std::map<std::string, std::int32_t, std::less<>>& cands = candidates()) {
    const GuardCodeSection section = a.section(".text$mn");
    const std::vector<const GuardCodeSection*> code = {&section};
    const GuardCodeReading r = read_guard_code(code, guard, 9, kind, cands, data_reference);
    if (!r.proved) {
        MESSAGE(r.why);
    }
    return r;
}

}  // namespace

TEST_CASE("R-69 (reader): cl's thread-safe shape: the bracket of $TSS0 initialises a, and nothing else") {
    const GuardCodeReading r = read(cl_thread_safe(), kG, GuardCodeKind::ThreadSafe);
    REQUIRE(r.proved);
    CHECK(r.statics == std::set<std::string>{kA});
    REQUIRE(r.claims.size() == 1);
    CHECK(r.claims[0].static_name == kA);
    CHECK(r.references == 4);
}

TEST_CASE("R-69 (reader): cl's bitmask shape: bit 0x1 initialises a; the EH funclet's and claims nothing; `or [M], 1` is a claim too") {
    for (const char* options : {"", "e", "m", "me"}) {
        CAPTURE(options);
        const GuardCodeReading r = read(cl_bitmask(options), kM, GuardCodeKind::Bitmask);
        REQUIRE(r.proved);
        CHECK(r.statics == std::set<std::string>{kA});
        REQUIRE(r.claims.size() == 1);
        CHECK(r.claims[0].bits == 0x1u);
    }
}

TEST_CASE("R-69 (reader): a jmp to the next instruction inside a region falls through (clang -O0 shape)") {
    const GuardCodeReading t = read(cl_thread_safe("z"), kG, GuardCodeKind::ThreadSafe);
    REQUIRE(t.proved);
    CHECK(t.statics == std::set<std::string>{kA});
    const GuardCodeReading m = read(cl_bitmask("z"), kM, GuardCodeKind::Bitmask);
    REQUIRE(m.proved);
    CHECK(m.statics == std::set<std::string>{kA});
}

TEST_CASE("R-69 (review 2, items 3 and 5): a bracket path that leaves by a tail call refuses; one that ends in an inlined throw reads") {
    const GuardCodeReading t = read(cl_thread_safe("t"), kG, GuardCodeKind::ThreadSafe);
    CHECK_FALSE(t.proved);
    CHECK(contains(t.why, "leaves its function"));
    const GuardCodeReading x = read(cl_thread_safe("x"), kG, GuardCodeKind::ThreadSafe);
    REQUIRE(x.proved);
    CHECK(x.statics == std::set<std::string>{kA});
}

TEST_CASE("R-69 (review 2, item 1): a register stored to the guard after an `and` must hold the guard too") {
    // `mov eax, 1; and eax, 0xFF; mov [M], eax`: a release that writes any bits; refused.
    Asm a = cl_bitmask();
    a.raw({0xB8, 0x01, 0, 0, 0});        // mov eax, 1
    a.raw({0x25, 0xFF, 0, 0, 0});        // and eax, 0FFh
    a.raw({0x89, 0x05}).rel(kM);         // mov [rip+M], eax
    a.raw({0xC3});
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
    CHECK_FALSE(r.proved);
    CHECK(contains(r.why, "is not shown to hold the guard"));
}

TEST_CASE("R-69 (review 2, item 2): an instruction not on the list of pure reads writes the candidate (cmpxchg16b)") {
    // cl_bitmask's region writes a, then `cmpxchg16b [calls]`: two written statics (or an instruction not read); refused.
    Asm a;
    a.raw({0x8B, 0x05}).rel(kM);                   // mov eax, [rip+M]
    a.raw({0xA8, 0x01});                           // test al, 1
    const std::uint32_t jne = a.here();
    a.raw({0x75, 0x00});                           // jne done
    a.raw({0x83, 0xC8, 0x01});                     // or eax, 1
    a.raw({0x89, 0x05}).rel(kM);                   // mov [rip+M], eax
    a.raw({0x48, 0x89, 0x05}).rel(kA);             // mov [rip+a], rax
    a.raw({0x48, 0x0F, 0xC7, 0x0D}).rel(kCalls);   // cmpxchg16b [rip+calls]
    const std::uint32_t done = a.here();
    a.raw({0xC3});                                 // done: ret
    a.jump8(jne, done);
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
    CHECK_FALSE(r.proved);
    CHECK(contains(r.why, "writes 2 of them"));  // so 0F C7 /1 decoded, and counted as a write
}

TEST_CASE("R-69 (review 2, item 4): a function start is entered from outside: A's load falling into B's `or` proves nothing") {
    Asm a;
    a.raw({0x8B, 0x05}).rel(kM);                   // A: mov eax, [rip+M]  (falls through into B)
    a.starts.push_back(a.here());                  // B:
    a.raw({0x83, 0xC8, 0x01});                     //    or eax, 1
    a.raw({0x89, 0x05}).rel(kM);                   //    mov [rip+M], eax
    a.raw({0x48, 0x89, 0x05}).rel(kA);             //    mov [rip+a], rax
    a.raw({0xC3});                                 //    ret
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
    CHECK_FALSE(r.proved);
    CHECK(contains(r.why, "from outside"));
}

TEST_CASE("R-69 (review 3, items 1, 2, 4): bracket exits by a conditional tail call, into a sibling function, or by `int imm8` refuse") {
    for (const char* options : {"r", "s", "i"}) {
        CAPTURE(options);
        const GuardCodeReading r = read(cl_thread_safe(options), kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
    }
    CHECK(contains(read(cl_thread_safe("r"), kG, GuardCodeKind::ThreadSafe).why, "a branch out of the section"));
    CHECK(contains(read(cl_thread_safe("s"), kG, GuardCodeKind::ThreadSafe).why, "which is entered from outside"));
    CHECK(contains(read(cl_thread_safe("i"), kG, GuardCodeKind::ThreadSafe).why, "before its _Init_thread_footer"));
}

TEST_CASE("R-69 (review 3, item 2): a bitmask region that runs on into the next function refuses") {
    Asm a;
    a.raw({0x8B, 0x05}).rel(kM);                   // mov eax, [rip+M]
    a.raw({0xA8, 0x01});                           // test al, 1
    const std::uint32_t jne = a.here();
    a.raw({0x75, 0x00});                           // jne done
    a.raw({0xC3});                                 // ret (nothing to do)
    const std::uint32_t init = a.here();
    a.raw({0x83, 0xC8, 0x01});                     // init: or eax, 1
    a.raw({0x89, 0x05}).rel(kM);                   //       mov [rip+M], eax
    a.raw({0x48, 0x89, 0x05}).rel(kA);             //       mov [rip+a], rax   (and no jmp: falls into the next function)
    a.starts.push_back(a.here());                  // next function
    a.raw({0xC3});
    a.bytes[jne] = 0x74;                           // je init
    a.jump8(jne, init);
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
    CHECK_FALSE(r.proved);
    CHECK(contains(r.why, "runs on into the next function"));
}

TEST_CASE("R-69 (review 3, item 3): a static initialised from another one through an SSE source operand (mulsd) is proved") {
    // `static double d = f() * scale;` with scale another static of the function: `mulsd xmm0, [scale]` reads scale.
    const char* const kD2 = "?d@?1??counter@@YAHXZ@4NA";
    const char* const kScale = "?scale@?1??counter@@YAHXZ@4NA";
    Asm a;
    a.raw({0x8B, 0x05}).rel(kM);                   // mov eax, [rip+M]
    a.raw({0xA8, 0x02});                           // test al, 2
    const std::uint32_t jne = a.here();
    a.raw({0x75, 0x00});                           // jne done
    a.raw({0x83, 0xC8, 0x02});                     // or eax, 2
    a.raw({0x89, 0x05}).rel(kM);                   // mov [rip+M], eax
    a.raw({0xE8}).rel("?f@@YANXZ");                // call f
    a.raw({0xF2, 0x0F, 0x59, 0x05}).rel(kScale);   // mulsd xmm0, [rip+scale]
    a.raw({0xF2, 0x0F, 0x11, 0x05}).rel(kD2);      // movsd [rip+d], xmm0
    const std::uint32_t done = a.here();
    a.raw({0xC3});                                 // done: ret
    a.jump8(jne, done);
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask, {}, {{kD2, 3}, {kScale, 4}});
    REQUIRE(r.proved);
    CHECK(r.statics == std::set<std::string>{kD2});
}

TEST_CASE("R-69 (review 3, item 5): a relocation that points at a claim's `or` (lea rax, [.text$mn+0x0a]) makes it an entry: refused") {
    Asm a = cl_bitmask();  // its `or eax, 1` is at +0x0a
    a.raw({0x48, 0x8D, 0x05}).rel(".text$mn", 0, 0x0A, 1);  // lea rax, [rip+.text$mn+0x0a] (cl's REL32: addend = offset)
    a.raw({0xC3});
    const std::uint32_t field = a.relocs.back().offset;
    const std::vector<std::uint32_t> offsets = relocation_target_offsets(0x0004, std::span<const std::byte>(reinterpret_cast<const std::byte*>(a.bytes.data()) + field, 4),
                                                                         a.bytes[field - 2], a.bytes[field - 1], 0);
    CHECK(std::find(offsets.begin(), offsets.end(), 0x0Au) != offsets.end());
    GuardEntryRef ref;
    ref.offsets = offsets;
    ref.from = "the relocation to '.text$mn'";
    a.entries.push_back(ref);
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
    CHECK_FALSE(r.proved);
    CHECK((contains(r.why, "from outside") || contains(r.why, "can be reached other than from the instruction before it")));
    // A call's rel32 names its target exactly.
    const std::uint8_t call_field[4] = {0x10, 0, 0, 0};
    CHECK(relocation_target_offsets(0x0004, std::span<const std::byte>(reinterpret_cast<const std::byte*>(call_field), 4), 0x00, 0xE8, 0x20) ==
          std::vector<std::uint32_t>{0x30});
}

TEST_CASE("R-69 (review 3, item 6): xchg with a candidate writes it") {
    Asm a;
    a.raw({0x8B, 0x05}).rel(kM);                   // mov eax, [rip+M]
    a.raw({0xA8, 0x01});                           // test al, 1
    const std::uint32_t jne = a.here();
    a.raw({0x75, 0x00});                           // jne done
    a.raw({0x83, 0xC8, 0x01});                     // or eax, 1
    a.raw({0x89, 0x05}).rel(kM);                   // mov [rip+M], eax
    a.raw({0x48, 0x89, 0x05}).rel(kA);             // mov [rip+a], rax
    a.raw({0x87, 0x05}).rel(kCalls);               // xchg [rip+calls], eax
    const std::uint32_t done = a.here();
    a.raw({0xC3});                                 // done: ret
    a.jump8(jne, done);
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
    CHECK_FALSE(r.proved);
    CHECK(contains(r.why, "writes 2 of them"));
}

TEST_CASE("R-69 (review 4, item 1): relocation-free code addresses into the section are entries") {
    // cl_bitmask's `or eax, 1` is at +0x0a. Behind the function: a relocation-free `call rel32` to it, a relocation-free
    // `lea rax, [rip+disp]` to it, and one into the middle of an instruction (+0x0b).
    for (const std::uint32_t target : {0x0Au, 0x0Bu}) {
        for (const bool call : {true, false}) {
            CAPTURE(target);
            CAPTURE(call);
            Asm a = cl_bitmask();
            const std::uint32_t at = a.here();
            const std::uint32_t len = call ? 5u : 7u;
            const std::int32_t disp = static_cast<std::int32_t>(target) - static_cast<std::int32_t>(at + len);
            if (call) {
                a.raw({0xE8});                                   // call rel32 (no relocation)
            } else {
                a.raw({0x48, 0x8D, 0x05});                       // lea rax, [rip+disp32] (no relocation)
            }
            for (int i = 0; i < 4; ++i) {
                a.bytes.push_back(static_cast<std::uint8_t>((static_cast<std::uint32_t>(disp) >> (8 * i)) & 0xFFu));
            }
            a.raw({0xC3});
            const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
            CHECK_FALSE(r.proved);
            if (target == 0x0Bu) {
                CHECK(contains(r.why, "without a relocation, inside an instruction"));
            } else {
                CHECK(contains(r.why, "from outside"));
            }
        }
    }
}

TEST_CASE("R-69 (review 4, item 5): entry refs inside an instruction, EH state keys, catch handlers, a REL32 behind a ModRM") {
    {
        Asm a = cl_bitmask();  // +0x0b is inside `or eax, 1`
        GuardEntryRef ref;
        ref.offsets = {0x0B};
        ref.from = "a relocation";
        a.entries.push_back(ref);
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "points into the middle of an instruction"));
    }
    {
        // The same offsets as an EH state key (clang's ip2state: one byte behind a call), and one exactly at the `or`:
        // lookup keys, never control targets.
        Asm a = cl_bitmask();
        GuardEntryRef ref;
        ref.offsets = {0x0B};
        ref.lookup_key = true;
        a.entries.push_back(ref);
        ref.offsets = {0x0A};
        a.entries.push_back(ref);
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK(r.proved);
    }
    {
        Asm a = cl_bitmask();
        GuardCodeSection section = a.section(".text$mn");
        section.outside_model = "its function '?counter@@YAHXZ' has catch handlers ('$tryMap$?counter@@YAHXZ'), whose continuations re-enter it: not read";
        const std::vector<const GuardCodeSection*> code = {&section};
        const GuardCodeReading r = read_guard_code(code, kM, 9, GuardCodeKind::Bitmask, candidates());
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "has catch handlers"));
    }
    {
        // `mov eax, [rip+sym+0x10]` (8B 05 field): the tail is not known, so every offset from a to a+4.
        const std::uint8_t field[4] = {0x10, 0, 0, 0};
        CHECK(relocation_target_offsets(0x0004, std::span<const std::byte>(reinterpret_cast<const std::byte*>(field), 4), 0x8B, 0x05, 0x20) ==
              std::vector<std::uint32_t>{0x30, 0x31, 0x32, 0x33, 0x34});
        // REL32_1 (cl, an imm8 behind): the tail is at least 1.
        CHECK(relocation_target_offsets(0x0005, std::span<const std::byte>(reinterpret_cast<const std::byte*>(field), 4), 0x83, 0x3D, 0x20) ==
              std::vector<std::uint32_t>{0x30, 0x31, 0x32, 0x33});
    }
}

TEST_CASE("R-69 (cl acceptance, run 46160563125): cl's EH funclet tail-jumps to _Init_thread_abort with the guard in rcx") {
    // cl's `.text$x` unwind funclet of a thread-safe static: `lea rcx, [$TSS0]; jmp _Init_thread_abort` (E9 rel32), or the
    // same through the import (`jmp qword ptr [__imp__Init_thread_abort]`, FF 25), as its last instruction.
    for (const bool import : {false, true}) {
        CAPTURE(import);
        Asm a = cl_thread_safe();
        a.raw({0xCC, 0xCC});
        a.starts.push_back(a.here());                       // ?dtor$0@?0??counter@@YAHXZ@4HA
        a.funclets.push_back(a.here());
        a.raw({0x48, 0x8D, 0x0D}).rel(kG);                  //   lea rcx, [rip+G]
        if (import) {
            a.raw({0xFF, 0x25}).rel("__imp__Init_thread_abort");  //   jmp qword ptr [rip+__imp__Init_thread_abort]
        } else {
            a.raw({0xE9}).rel("_Init_thread_abort");        //   jmp _Init_thread_abort
        }
        a.raw({0xCC, 0xCC, 0xCC});                          //   padding
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        REQUIRE(r.proved);
        CHECK(r.statics == std::set<std::string>{kA});
    }
    {
        // A jmp to _Init_thread_abort without the guard's lea right before it: its argument is not known.
        Asm a = cl_thread_safe();
        a.starts.push_back(a.here());
        a.raw({0x48, 0x8B, 0xCB});                          //   mov rcx, rbx
        a.raw({0xE9}).rel("_Init_thread_abort");            //   jmp _Init_thread_abort
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "does not take a guard's address from `lea rcx, [rip+guard]` right before it"));
    }
    {
        // The guard's lea and a jmp to _Init_thread_abort that is not the funclet's last instruction: not read.
        Asm a = cl_thread_safe();
        a.starts.push_back(a.here());
        a.funclets.push_back(a.here());
        a.raw({0x48, 0x8D, 0x0D}).rel(kG);                  //   lea rcx, [rip+G]
        a.raw({0xE9}).rel("_Init_thread_abort");            //   jmp _Init_thread_abort
        a.raw({0x33, 0xC0, 0xC3});                          //   xor eax, eax; ret (code behind it)
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "is followed by code that no entry reaches"));
    }
    {
        // Header and footer stay call-only: `lea rcx, [G]; jmp _Init_thread_header` is not read.
        Asm a = cl_thread_safe();
        a.starts.push_back(a.here());
        a.raw({0x48, 0x8D, 0x0D}).rel(kG);                  //   lea rcx, [rip+G]
        a.raw({0xE9}).rel("_Init_thread_header");           //   jmp _Init_thread_header
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
    }
}

TEST_CASE("R-69 (reader): shapes that are not read refuse") {
    struct Bad {
        const char* what;
        Asm code;
        const char* guard;
        GuardCodeKind kind;
        const char* why;
    };
    const std::vector<Bad> bad = {
        {"the guard's address hoisted into rbx", cl_thread_safe("h"), kG, GuardCodeKind::ThreadSafe, "by an instruction that is not read"},
        {"calls written in the bracket too", cl_thread_safe("c"), kG, GuardCodeKind::ThreadSafe, "writes 2 of them"},
        {"no candidate written in the bracket", cl_thread_safe("n"), kG, GuardCodeKind::ThreadSafe, "writes none"},
        {"a jump into the bracket", cl_thread_safe("j"), kG, GuardCodeKind::ThreadSafe, "is entered from"},
        {"a stored value that is no or of a constant", cl_bitmask("v"), kM, GuardCodeKind::Bitmask, "not an or"},
        {"two bits set at once", cl_bitmask("3"), kM, GuardCodeKind::Bitmask, "not one bit"},
        {"calls written in the region too", cl_bitmask("c"), kM, GuardCodeKind::Bitmask, "writes 2 of them"},
        {"a bitmask read as a thread-safe guard", cl_bitmask(), kM, GuardCodeKind::ThreadSafe, "not read"},
    };
    for (const Bad& b : bad) {
        CAPTURE(b.what);
        const GuardCodeReading r = read(b.code, b.guard, b.kind);
        CHECK_FALSE(r.proved);
        CHECK(r.statics.empty());
        CHECK_MESSAGE(contains(r.why, b.why), r.why);
    }
}

TEST_CASE("R-69 (reader): the guard in data, through a section symbol, behind undecoded code, without a claim, or a stray footer: not read") {
    {
        const GuardCodeReading r = read(cl_bitmask(), kM, GuardCodeKind::Bitmask, "section 5 (.data)");
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "stored in section 5"));
    }
    {
        Asm a = cl_bitmask();
        GuardCodeReloc sec;
        sec.offset = 0;  // anywhere: the reference hides which symbol of a's section it is
        sec.width = 4;
        sec.rel_tail = 0;
        sec.target = ".bss";
        sec.target_is_section = true;
        sec.target_section = 4;  // a's
        a.relocs.push_back(sec);
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "through another symbol"));
    }
    {
        // A relocation inside a run of nops: the sweep stops there, and the guard's uses behind it are not decoded.
        Asm a;
        a.raw({0x90, 0x90, 0x90, 0x90, 0x90, 0x90});
        GuardCodeReloc jt;
        jt.offset = 1;
        jt.width = 4;
        jt.target = "$LN5";
        a.relocs.push_back(jt);
        const Asm rest = cl_bitmask();
        for (GuardCodeReloc r : rest.relocs) {
            r.offset += a.here();
            a.relocs.push_back(r);
        }
        a.bytes.insert(a.bytes.end(), rest.bytes.begin(), rest.bytes.end());
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "does not decode completely"));
    }
    {
        Asm a;
        a.raw({0x8B, 0x05}).rel(kM);  // mov eax, [rip+M]
        a.raw({0xC3});
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "no code of the patch initialises a static under the guard"));
    }
    {
        Asm a;
        a.raw({0x48, 0x8D, 0x0D}).rel(kG);         // lea rcx, [rip+G]
        a.raw({0xE8}).rel("_Init_thread_footer");  // call _Init_thread_footer
        a.raw({0xC3});
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "ends no region"));
    }
}

TEST_CASE("R-69 (reader): a candidate whose address is put in a register is reported, wherever it is") {
    const GuardCodeReading plain = read(cl_bitmask(), kM, GuardCodeKind::Bitmask);
    REQUIRE(plain.proved);
    CHECK(plain.address_taken.empty());
    Asm a = cl_bitmask();
    a.raw({0x48, 0x8D, 0x0D}).rel(kCalls);  // lea rcx, [rip+calls]
    a.raw({0xC3});
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
    REQUIRE(r.proved);
    CHECK(r.statics == std::set<std::string>{kA});
    CHECK(r.address_taken == std::set<std::string>{kCalls});
}

TEST_CASE("R-69 (review 1): a ternary initialiser: the claim is the static the region writes, not one it only reads") {
    // `static int calls = pick(x) ? 1 : make_int(2);` next to new statics x and a: the store to calls sits behind the
    // jmp/join of the ternary, and the region reads x first. Until review 1 the region stopped at the jmp and pinned the bit
    // on x (calls would then be bound next to a fresh bitmask and initialised again); now it follows the branches to the join
    // and counts only what it writes.
    const char* const kX = "?x@?1??counter@@YAHXZ@4HA";
    Asm s;
    s.raw({0x8B, 0x05}).rel(kM);                   // mov eax, [rip+M]
    s.raw({0xA8, 0x02});                           // test al, 2
    const std::uint32_t jne_done = s.here();
    s.raw({0x75, 0x00});                           // jne done
    s.raw({0x83, 0xC8, 0x02});                     // or eax, 2
    s.raw({0x89, 0x05}).rel(kM);                   // mov [rip+M], eax
    s.raw({0x8B, 0x0D}).rel(kX);                   // mov ecx, [rip+x]
    s.raw({0xE8}).rel("?pick@@YAHH@Z");            // call pick
    s.raw({0x85, 0xC0});                           // test eax, eax
    const std::uint32_t jne_one = s.here();
    s.raw({0x75, 0x00});                           // jne L1
    s.raw({0xB9, 0x02, 0, 0, 0});                  // mov ecx, 2
    s.raw({0xE8}).rel("?make_int@@YAHH@Z");        // call make_int
    const std::uint32_t jmp_join = s.here();
    s.raw({0xEB, 0x00});                           // jmp L2
    const std::uint32_t one = s.here();
    s.raw({0xB8, 0x01, 0, 0, 0});                  // L1: mov eax, 1
    const std::uint32_t join = s.here();
    s.raw({0x89, 0x05}).rel(kCalls);               // L2: mov [rip+calls], eax
    const std::uint32_t done = s.here();
    s.raw({0x8B, 0x05}).rel(kCalls);               // done: mov eax, [rip+calls]
    s.raw({0xC3});                                 // ret
    s.jump8(jne_done, done);
    s.jump8(jne_one, one);
    s.jump8(jmp_join, join);
    const GuardCodeReading r = read(s, kM, GuardCodeKind::Bitmask, {}, {{kCalls, 3}, {kA, 4}, {kX, 5}});
    REQUIRE(r.proved);
    CHECK(r.statics == std::set<std::string>{kCalls});
    REQUIRE(r.claims.size() == 1);
    CHECK(r.claims[0].bits == 0x2u);
}

TEST_CASE("R-69 (review residual b): the register a claim stores must be loaded from the guard") {
    // `mov eax, [other]; ... or eax, 1; mov [M], eax`: the store could set any bits; refused. The cl shape (loaded from the
    // guard before the test) is proved (above).
    Asm s;
    s.raw({0x8B, 0x05}).rel("?other@@3HA");        // mov eax, [rip+other]
    s.raw({0xA8, 0x01});                           // test al, 1
    const std::uint32_t jne = s.here();
    s.raw({0x75, 0x00});                           // jne done
    s.raw({0x83, 0xC8, 0x01});                     // or eax, 1
    s.raw({0x89, 0x05}).rel(kM);                   // mov [rip+M], eax
    s.raw({0x48, 0x89, 0x05}).rel(kA);             // mov [rip+a], rax
    const std::uint32_t done = s.here();
    s.raw({0xC3});                                 // done: ret
    s.jump8(jne, done);
    const GuardCodeReading r = read(s, kM, GuardCodeKind::Bitmask);
    CHECK_FALSE(r.proved);
    CHECK(contains(r.why, "is not shown to hold the guard"));
}

TEST_CASE("R-69 (review 3, 4, 2): an alias of the guard, bts of a 64-bit form or a bit beyond 31, a candidate behind a decoder stop") {
    {
        Asm a = cl_bitmask();
        a.raw({0x8B, 0x05}).rel("$guard_alias", 0, 0, 9);  // mov eax, [rip+label in the guard's section]
        a.raw({0xC3});
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "refers to the guard's section through another symbol"));
    }
    {
        Asm a = cl_bitmask();
        a.raw({0x0F, 0xBA, 0x2D}).rel(kM, 1).raw({0x21});  // bts dword ptr [rip+M], 33
        a.raw({0xC3});
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "in a form that is not read"));
    }
    {
        Asm a = cl_bitmask();
        a.raw({0x48, 0x0F, 0xBA, 0x2D}).rel(kM, 1).raw({0x02});  // bts qword ptr [rip+M], 2
        a.raw({0xC3});
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "in a form that is not read"));
    }
    {
        // The guard's uses all decode; behind them, data the sweep cannot pass, then `lea rcx, [calls]`.
        Asm a = cl_bitmask();
        a.raw({0x90, 0x90, 0x90, 0x90, 0x90});
        GuardCodeReloc jt;
        jt.offset = a.here() - 4;
        jt.width = 4;
        jt.target = "$LN7";
        a.relocs.push_back(jt);
        a.raw({0x48, 0x8D, 0x0D}).rel(kCalls);  // lea rcx, [rip+calls]
        a.raw({0xC3});
        const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "does not decode completely"));
    }
}

TEST_CASE("R-69 (reader): one bit per static, one static per bit") {
    // Two claims of bit 0x1 whose regions initialise a and calls: which one the bit is cannot be told.
    Asm a = cl_bitmask();
    a.raw({0x8B, 0x05}).rel(kM);   // mov eax, [rip+M]
    a.raw({0x83, 0xC8, 0x01});     // or eax, 1
    a.raw({0x89, 0x05}).rel(kM);   // mov [rip+M], eax
    a.raw({0x89, 0x05}).rel(kCalls);  // mov [rip+calls], eax
    a.raw({0xC3});
    const GuardCodeReading r = read(a, kM, GuardCodeKind::Bitmask);
    CHECK_FALSE(r.proved);
    CHECK(contains(r.why, "do not pair one to one"));
}

// ---- WP-65 (R-75, R-73): guard-code reader hygiene and over-refusals ---------------------------

namespace {

// cl_thread_safe() and, behind it, one more function at `here()` holding `body` (`funclet`: an EH funclet's start).
Asm with_function(Asm a, bool funclet, const std::function<void(Asm&)>& body) {
    a.raw({0xCC, 0xCC});
    a.starts.push_back(a.here());
    if (funclet) {
        a.funclets.push_back(a.here());
    }
    body(a);
    return a;
}

const char* const kOther = "?$TSS0@?1??other@@YAHXZ@4HA";  // another static's guard

// The funclet of a thread-safe static (clang's shape: the abort called, then a return).
void abort_call(Asm& a) {
    a.raw({0x48, 0x8D, 0x0D}).rel(kG);          // lea rcx, [rip+G]
    a.raw({0xE8}).rel("_Init_thread_abort");    // call _Init_thread_abort
    a.raw({0xC3});                              // ret
}

}  // namespace

TEST_CASE("R-75 (1): an _Init_thread_abort is read only in an EH funclet or at the end of a path of its header's region") {
    {
        // In a funclet (clang's call, cl's tail jump: above): read.
        const GuardCodeReading r = read(with_function(cl_thread_safe(), true, abort_call), kG, GuardCodeKind::ThreadSafe);
        REQUIRE(r.proved);
        CHECK(r.statics == std::set<std::string>{kA});
    }
    {
        // The same code in a function that is not a funclet: until WP-65 read wherever it sat; now refused.
        const GuardCodeReading r = read(with_function(cl_thread_safe(), false, abort_call), kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "is neither in an EH funclet nor the end of a path of a region of its _Init_thread_header"));
        CHECK(contains(r.why, "code that is not a funclet's reaches it"));
    }
    {
        // A funclet that the function's own code also reaches (a jump from a sibling function into it): refused.
        Asm a = with_function(cl_thread_safe(), true, abort_call);
        const std::uint32_t funclet = a.funclets.back();
        a.starts.push_back(a.here());
        const std::uint32_t jmp = a.here();
        a.raw({0xEB, 0x00});                    // a sibling: jmp funclet
        a.jump8(jmp, funclet);
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "code that is not a funclet's reaches it"));
    }
    {
        // An abort that nothing reaches (dead code behind a ret): no funclet's start reaches it, refused.
        Asm a = cl_thread_safe();
        a.raw({0x48, 0x8D, 0x0D}).rel(kG);      // lea rcx, [rip+G]   (behind the function's ret)
        a.raw({0xE8}).rel("_Init_thread_abort");
        a.raw({0xC3});
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "no funclet's start reaches it"));
    }
    {
        // A path of the bracket that abandons the initialiser (`lea rcx, [G]; call _Init_thread_abort; jmp done`): it ends
        // there, as at the footer. Until WP-65: "reaches another use of the guard".
        const GuardCodeReading r = read(cl_thread_safe("a"), kG, GuardCodeKind::ThreadSafe);
        REQUIRE(r.proved);
        CHECK(r.statics == std::set<std::string>{kA});
    }
}

TEST_CASE("R-75 (2), (3): every reference to _Init_thread_header / _footer / _abort is a call (or the abort's tail jump) in the forms read") {
    {
        // The header and the footer through the import table (`call [rip+__imp_...]`, FF /2): read.
        const GuardCodeReading r = read(cl_thread_safe("p"), kG, GuardCodeKind::ThreadSafe);
        REQUIRE(r.proved);
        CHECK(r.statics == std::set<std::string>{kA});
    }
    struct Bad {
        const char* what;
        std::function<void(Asm&)> body;  // a funclet behind cl_thread_safe()
        const char* why;
    };
    const std::vector<Bad> bad = {
        {"a conditional tail jump to the abort (jne rel32, with a relocation)",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kG);
             a.raw({0x85, 0xC0});
             a.raw({0x0F, 0x85}).rel("_Init_thread_abort");
             a.raw({0xC3});
         },
         "not read"},
        {"the same for another static's guard (only the reference to the CRT shows it)",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kOther);
             a.raw({0x0F, 0x85}).rel("_Init_thread_abort");
             a.raw({0xC3});
         },
         "the reference to '_Init_thread_abort' at"},
        {"a register-indirect call (`mov rax, [__imp__Init_thread_header]; lea rcx, [G']; call rax`)",
         [](Asm& a) {
             a.raw({0x48, 0x8B, 0x05}).rel("__imp__Init_thread_header");
             a.raw({0x48, 0x8D, 0x0D}).rel(kOther);
             a.raw({0xFF, 0xD0});
             a.raw({0xC3});
         },
         "the reference to '__imp__Init_thread_header' at"},
        {"a direct call of the import slot (E8 to __imp__Init_thread_abort)",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kG);
             a.raw({0xE8}).rel("__imp__Init_thread_abort");
             a.raw({0xC3});
         },
         "which is not read as a call"},
        {"an indirect call through the function itself (FF 15 naming _Init_thread_abort)",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kG);
             a.raw({0xFF, 0x15}).rel("_Init_thread_abort");
             a.raw({0xC3});
         },
         "which is not read as a call"},
        {"the same for another static's guard (E8 to __imp__Init_thread_footer)",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kOther);
             a.raw({0xE8}).rel("__imp__Init_thread_footer");
             a.raw({0xC3});
         },
         "it is not a call of _Init_thread_footer"},
        {"a tail jump to the footer through the import table (FF 25)",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kOther);
             a.raw({0xFF, 0x25}).rel("__imp__Init_thread_footer");
         },
         "only _Init_thread_abort is read as one"},
        {"the header's address taken (lea rax, [_Init_thread_header])",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x05}).rel("_Init_thread_header");
             a.raw({0xC3});
         },
         "the reference to '_Init_thread_header' at"},
    };
    for (const Bad& b : bad) {
        CAPTURE(b.what);
        const GuardCodeReading r = read(with_function(cl_thread_safe(), true, b.body), kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(r.statics.empty());
        CHECK_MESSAGE(contains(r.why, b.why), r.why);
    }
}

TEST_CASE("R-75 (4): the tail jump's end-of-funclet test follows control, not the symbols behind it") {
    // cl's `.text$x`: two funclets, the second without a function symbol, entered only through the unwind map's relocation
    // (an entry ref). Until WP-65 the code behind the first one's jmp had to be padding up to the next function symbol:
    // refused. Now it ends at the next instruction control reaches: read.
    Asm a = cl_thread_safe();
    a.raw({0xCC, 0xCC});
    a.starts.push_back(a.here());
    a.funclets.push_back(a.here());                 // ?dtor$0
    a.raw({0x48, 0x8D, 0x0D}).rel(kG);              //   lea rcx, [rip+G]
    a.raw({0xE9}).rel("_Init_thread_abort");        //   jmp _Init_thread_abort
    a.raw({0xCC, 0xCC});                            //   padding
    const std::uint32_t second = a.here();          // ?dtor$1 (no function symbol here)
    a.funclets.push_back(second);
    GuardEntryRef ref;
    ref.offsets = {second};
    ref.from = "the relocation of $stateUnwindMap$";
    a.entries.push_back(ref);
    a.raw({0x48, 0x83, 0xEC, 0x28});                //   sub rsp, 28h
    a.raw({0x48, 0x83, 0xC4, 0x28});                //   add rsp, 28h
    a.raw({0xC3});                                  //   ret
    {
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        REQUIRE(r.proved);
        CHECK(r.statics == std::set<std::string>{kA});
    }
    {
        // Without the entry ref, the code behind the jmp is reached by nothing: not padding, refused.
        Asm b = a;
        b.entries.clear();
        const GuardCodeReading r = read(b, kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "is followed by code that no entry reaches"));
    }
}

namespace {

// One instruction on calls (`pre` bytes, then the RIP-relative disp32 of calls, then `imm`) inside cl_bitmask's region,
// which writes a: a pure read leaves a the region's one static; a write makes it two.
Asm bitmask_region_with(const std::vector<int>& pre, const std::vector<int>& imm) {
    Asm a;
    a.raw({0x8B, 0x05}).rel(kM);                    // mov eax, [rip+M]
    a.raw({0xA8, 0x01});                            // test al, 1
    const std::uint32_t jne = a.here();
    a.raw({0x75, 0x00});                            // jne done
    a.raw({0x83, 0xC8, 0x01});                      // or eax, 1
    a.raw({0x89, 0x05}).rel(kM);                    // mov [rip+M], eax
    for (const int b : pre) {
        a.raw({b});                                 // the instruction on calls: opcode and ModRM,
    }
    a.rel(kCalls, static_cast<int>(imm.size()));    // the disp32 of calls,
    for (const int b : imm) {
        a.raw({b});                                 // the immediate
    }
    a.raw({0x48, 0x89, 0x05}).rel(kA);              // mov [rip+a], rax
    const std::uint32_t done = a.here();
    a.raw({0xC3});                                  // done: ret
    a.jump8(jne, done);
    return a;
}

struct Form {
    const char* what;
    std::vector<int> pre;
    std::vector<int> imm;
};

}  // namespace

TEST_CASE("R-73 (2): the remaining pure reads of a candidate are reads; the stores among their neighbours stay writes") {
    const std::vector<Form> reads = {
        {"fld tbyte ptr (DB /5)", {0xDB, 0x2D}, {}},
        {"fild word ptr (DF /0)", {0xDF, 0x05}, {}},
        {"fbld (DF /4)", {0xDF, 0x25}, {}},
        {"fldcw (D9 /5)", {0xD9, 0x2D}, {}},
        {"fadd dword ptr (D8 /0)", {0xD8, 0x05}, {}},
        {"fmul qword ptr (DC /1)", {0xDC, 0x0D}, {}},
        {"fimul dword ptr (DA /1)", {0xDA, 0x0D}, {}},
        {"fiadd word ptr (DE /0)", {0xDE, 0x05}, {}},
        {"mul dword ptr (F7 /4)", {0xF7, 0x25}, {}},
        {"idiv dword ptr (F7 /7)", {0xF7, 0x3D}, {}},
        {"push qword ptr (FF /6)", {0xFF, 0x35}, {}},
        {"cmovne eax, [m] (0F 45)", {0x0F, 0x45, 0x05}, {}},
        {"ldmxcsr (0F AE /2)", {0x0F, 0xAE, 0x15}, {}},
        {"unpcklps (0F 14)", {0x0F, 0x14, 0x05}, {}},
        {"unpckhpd (66 0F 15)", {0x66, 0x0F, 0x15, 0x05}, {}},
        {"punpcklbw (66 0F 60)", {0x66, 0x0F, 0x60, 0x05}, {}},
        {"packuswb (66 0F 67)", {0x66, 0x0F, 0x67, 0x05}, {}},
        {"punpckhqdq (66 0F 6D)", {0x66, 0x0F, 0x6D, 0x05}, {}},
        {"movd xmm0, [m] (66 0F 6E)", {0x66, 0x0F, 0x6E, 0x05}, {}},
        {"movq mm0, [m] (REX.W 0F 6E)", {0x48, 0x0F, 0x6E, 0x05}, {}},
        {"pshufd (66 0F 70 ib)", {0x66, 0x0F, 0x70, 0x05}, {0x1B}},
        {"pcmpeqd (66 0F 76)", {0x66, 0x0F, 0x76, 0x05}, {}},
        {"paddq (66 0F D4)", {0x66, 0x0F, 0xD4, 0x05}, {}},
        {"pand (66 0F DB)", {0x66, 0x0F, 0xDB, 0x05}, {}},
        {"pxor (66 0F EF)", {0x66, 0x0F, 0xEF, 0x05}, {}},
        {"lddqu (F2 0F F0)", {0xF2, 0x0F, 0xF0, 0x05}, {}},
        {"paddd (66 0F FE)", {0x66, 0x0F, 0xFE, 0x0D}, {}},
        {"pshufb (66 0F 38 00)", {0x66, 0x0F, 0x38, 0x00, 0x05}, {}},
        {"ptest (66 0F 38 17)", {0x66, 0x0F, 0x38, 0x17, 0x05}, {}},
        {"pmovzxbd (66 0F 38 31)", {0x66, 0x0F, 0x38, 0x31, 0x05}, {}},
        {"pmulld (66 0F 38 40)", {0x66, 0x0F, 0x38, 0x40, 0x05}, {}},
        {"movbe eax, [m] (0F 38 F0)", {0x0F, 0x38, 0xF0, 0x05}, {}},
        {"crc32 eax, dword ptr [m] (F2 0F 38 F1)", {0xF2, 0x0F, 0x38, 0xF1, 0x05}, {}},
        {"roundsd (66 0F 3A 0B ib)", {0x66, 0x0F, 0x3A, 0x0B, 0x05}, {0x04}},
        {"pinsrd (66 0F 3A 22 ib)", {0x66, 0x0F, 0x3A, 0x22, 0x05}, {0x01}},
        {"pcmpistri (66 0F 3A 63 ib)", {0x66, 0x0F, 0x3A, 0x63, 0x05}, {0x0C}},
    };
    for (const Form& f : reads) {
        CAPTURE(f.what);
        const GuardCodeReading r = read(bitmask_region_with(f.pre, f.imm), kM, GuardCodeKind::Bitmask);
        CHECK_MESSAGE(r.proved, r.why);
        CHECK(r.statics == std::set<std::string>{kA});
    }
    const std::vector<Form> writes = {
        {"fistp dword ptr (DB /3)", {0xDB, 0x1D}, {}},
        {"fstp tbyte ptr (DB /7)", {0xDB, 0x3D}, {}},
        {"fnstcw (D9 /7)", {0xD9, 0x3D}, {}},
        {"fistp word ptr (DF /3)", {0xDF, 0x1D}, {}},
        {"neg dword ptr (F7 /3)", {0xF7, 0x1D}, {}},
        {"pop qword ptr (8F /0)", {0x8F, 0x05}, {}},
        {"sete byte ptr (0F 94)", {0x0F, 0x94, 0x05}, {}},
        {"stmxcsr (0F AE /3)", {0x0F, 0xAE, 0x1D}, {}},
        {"movq [m], xmm0 (66 0F D6)", {0x66, 0x0F, 0xD6, 0x05}, {}},
        {"movntdq (66 0F E7)", {0x66, 0x0F, 0xE7, 0x05}, {}},
        {"movd [m], xmm0 (66 0F 7E)", {0x66, 0x0F, 0x7E, 0x05}, {}},
        {"movbe [m], eax (0F 38 F1)", {0x0F, 0x38, 0xF1, 0x05}, {}},
        {"pextrd [m], xmm0 (66 0F 3A 16 ib)", {0x66, 0x0F, 0x3A, 0x16, 0x05}, {0x01}},
        {"extractps [m], xmm0 (66 0F 3A 17 ib)", {0x66, 0x0F, 0x3A, 0x17, 0x05}, {0x01}},
    };
    for (const Form& f : writes) {
        CAPTURE(f.what);
        const GuardCodeReading r = read(bitmask_region_with(f.pre, f.imm), kM, GuardCodeKind::Bitmask);
        CHECK_FALSE(r.proved);
        CHECK_MESSAGE(contains(r.why, "writes 2 of them"), r.why);
    }
}

namespace {

// WP-65 (R-73): s1's patch object (clang-cl; the header of `$TSS1` at +0x5a of counter's section, its region +0x5f .. the
// footer's lea at +0x79) with cl's kind of label inside the region: `$LN5`, storage class LABEL, at +0x68 (`mov ecx, 100`,
// behind `cmp [$TSS1], -1; jne`), named by a RUNTIME_FUNCTION-shaped pair of ADDR32NB relocations (begin, end) from a new
// section. `how` says which section and whether the label is there at all (`PdataNoLabel`: counter + 0x68, clang's way);
// `PdataAndData`: `.pdata` as `Pdata`, and the label named by data too, at `$LN5 - 0x68` (counter's start, an entry anyway):
// only the label symbol itself can then make +0x68 an entry.
// `Chain`: the pair is the chained RUNTIME_FUNCTION of a `$chain$` UNWIND_INFO (UNW_FLAG_CHAININFO, no unwind codes: at +4);
// `ChainNotChained`: the same bytes without the flag (review 1, item 5: then they are no RUNTIME_FUNCTION).
enum class LabelRef : std::uint8_t { Pdata, Chain, PdataNoLabel, Rdata, XdataOutsideTables, PdataAndData, ChainNotChained };

std::vector<std::byte> s1_with_label(const std::vector<std::byte>& bytes, LabelRef how) {
    auto parsed = coff::Object::parse(coff::ByteSpan(bytes.data(), bytes.size()));
    REQUIRE_MESSAGE(parsed.has_value(), parsed.error().format());
    auto made = coff::ObjectModel::from_object(*parsed);
    REQUIRE_MESSAGE(made.has_value(), made.error().format());
    coff::ObjectModel& m = *made;
    std::int32_t text = 0;
    std::uint32_t counter = 0;
    std::uint32_t raw = 0;
    for (const coff::ModelSymbol& sym : m.symbols) {
        if (sym.name == "?counter@@YAHXZ") {
            text = sym.section_number;
            counter = raw;
        }
        raw += 1 + static_cast<std::uint32_t>(sym.aux.size() / m.symbol_record_size());
    }
    REQUIRE(text > 0);
    const coff::ByteVector& code = m.sections[static_cast<std::size_t>(text) - 1].data;
    REQUIRE(code.size() == 0x87u);
    REQUIRE(std::to_integer<int>(code[0x68]) == 0xB9);  // mov ecx, 100: inside the region
    std::uint32_t target = counter;
    std::uint32_t at = 0x68;
    if (how != LabelRef::PdataNoLabel) {
        auto label = m.add_symbol("$LN5", 0x68, text, 0, coff::StorageClass::Label);
        REQUIRE(label.has_value());
        target = *label;
        at = 0;
    }
    const bool chain = how == LabelRef::Chain || how == LabelRef::ChainNotChained;
    const std::uint32_t rf = chain ? 4u : 0u;  // where the RUNTIME_FUNCTION-shaped pair starts
    coff::ByteVector data(rf + 12, std::byte{0});
    const auto put32 = [&data](std::size_t o, std::uint32_t v) {
        for (std::size_t k = 0; k < 4; ++k) {
            data[o + k] = static_cast<std::byte>((v >> (8 * k)) & 0xFFu);
        }
    };
    if (chain) {
        data[0] = std::byte{how == LabelRef::Chain ? std::uint8_t{0x21} : std::uint8_t{0x01}};  // version 1 (| UNW_FLAG_CHAININFO << 3)
    }
    put32(rf, at);                     // begin: the label (or counter + 0x68)
    put32(rf + 4, at + (0x87 - 0x68));  // end: the section's end
    const std::uint16_t addr32nb = static_cast<std::uint16_t>(coff::RelocType::Addr32Nb);
    std::vector<coff::ModelRelocation> relocs = {{rf, target, addr32nb}, {rf + 4, target, addr32nb}};
    const char* const name = how == LabelRef::Rdata ? ".rdata" : (chain || how == LabelRef::XdataOutsideTables ? ".xdata" : ".pdata");
    auto sec = m.add_section(name, 0x40300040u, std::move(data), std::move(relocs));
    REQUIRE(sec.has_value());
    if (how == LabelRef::PdataAndData) {
        coff::ByteVector table(4, std::byte{0});
        const std::uint32_t minus = 0u - 0x68u;  // $LN5 - 0x68
        for (std::size_t k = 0; k < 4; ++k) {
            table[k] = static_cast<std::byte>((minus >> (8 * k)) & 0xFFu);
        }
        REQUIRE(m.add_section(".rdata", 0x40300040u, std::move(table), {{0, target, addr32nb}}).has_value());
    }
    if (chain) {
        REQUIRE(m.add_symbol("$chain$0$?counter@@YAHXZ", 0, static_cast<std::int32_t>(*sec), 0, coff::StorageClass::Static).has_value());
    } else if (how == LabelRef::XdataOutsideTables) {
        REQUIRE(m.add_symbol("$stateUnwindMap$?counter@@YAHXZ", 0, static_cast<std::int32_t>(*sec), 0, coff::StorageClass::Static).has_value());
    }
    auto out = coff::write(m);
    REQUIRE_MESSAGE(out.has_value(), out.error().format());
    return std::vector<std::byte>(out->begin(), out->end());
}

}  // namespace

TEST_CASE("R-73 (1): a cl-shaped `$LN` label inside a region that only the unwind / EH lookup tables name is no entry (s1 + $LN5)") {
    for (const LabelRef how : {LabelRef::Pdata, LabelRef::Chain, LabelRef::PdataNoLabel}) {
        CAPTURE(static_cast<int>(how));
        // Until WP-65: CML3600 ("the region of the guard's _Init_thread_header ... is entered from outside").
        const Case c = Case(CML_BIND_WP63_DIR, "s1_const", [how](const std::vector<std::byte>& b) { return s1_with_label(b, how); });
        for (const Diag& e : c.plan_errors) {
            CHECK_MESSAGE(false, e.message);
        }
        REQUIRE(c.planned);
        CHECK(c.decision(kCalls).decision == DecisionKind::BindOldData);
        CHECK(c.decision(kA).decision == DecisionKind::PatchNewData);
        CHECK(c.decision(kTss1).decision == DecisionKind::PatchNewData);
        c.no_guard_warning();
    }
    for (const LabelRef how : {LabelRef::Rdata, LabelRef::XdataOutsideTables, LabelRef::PdataAndData, LabelRef::ChainNotChained}) {
        // Named by data that is no lookup table (a jump table's entry, an unwind map's action): still an entry, refused.
        CAPTURE(static_cast<int>(how));
        const Case c = Case(CML_BIND_WP63_DIR, "s1_const", [how](const std::vector<std::byte>& b) { return s1_with_label(b, how); });
        CHECK_FALSE(c.planned);
        const Diag* d = c.plan_error("CML3600");
        REQUIRE(d != nullptr);
        CAPTURE(d->message);
        CHECK(contains(d->message, kTss1));
        CHECK(contains(d->message, "entered from outside"));
    }
}

TEST_CASE("R-75 / R-73: an initialiser with an EH state change inside the region and two funclets (s4, clang-cl /EHsc) is read") {
    // counter() gains `static Pair p(7);`, whose inlined constructor builds two Boxes: between them the EH state changes inside
    // the region of `$TSS1`'s header (ip2state keys there), `?dtor$7` destroys p.first, and `?dtor$6` calls
    // _Init_thread_abort with the guard: in a funclet, so read.
    const Case c = wp63("s4_pair_dtor");
    for (const Diag& e : c.plan_errors) {
        CHECK_MESSAGE(false, e.message);
    }
    REQUIRE(c.planned);
    CHECK(c.decision(kCalls).decision == DecisionKind::BindOldData);
    CHECK(c.decision("?p@?1??counter@@YAHXZ@4UPair@@A").decision == DecisionKind::PatchNewData);
    CHECK(c.decision(kTss1).decision == DecisionKind::PatchNewData);
    c.no_guard_warning();
}

// ---- WP-65 review 1 -----------------------------------------------------------------------------

TEST_CASE("R-75 (review 1, item 1): an abort call returns: the code behind it is region code; a tail jump ends the path") {
    {
        // `lea rcx, [G]; call _Init_thread_abort; mov dword ptr [calls], 0; jmp done`: calls (bound) written behind the call.
        const GuardCodeReading r = read(cl_thread_safe("A"), kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK(contains(r.why, "writes 2 of them"));
    }
    {
        // The same without the write: read.
        const GuardCodeReading r = read(cl_thread_safe("a"), kG, GuardCodeKind::ThreadSafe);
        REQUIRE(r.proved);
        CHECK(r.statics == std::set<std::string>{kA});
    }
    {
        // `lea rcx, [G]; jmp _Init_thread_abort` from the bracket: the path leaves there.
        const GuardCodeReading r = read(cl_thread_safe("J"), kG, GuardCodeKind::ThreadSafe);
        REQUIRE(r.proved);
        CHECK(r.statics == std::set<std::string>{kA});
    }
}

TEST_CASE("R-75 (review 1, item 3): a branch to the CRT's guard functions names the symbol itself, at offset 0") {
    struct Bad {
        const char* what;
        std::function<void(Asm&)> body;
    };
    const std::vector<Bad> bad = {
        {"call _Init_thread_abort+0x10",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kG);
             a.raw({0xE8}).rel("_Init_thread_abort", 0, 0x10);
             a.raw({0xC3});
         }},
        {"call [rip+__imp__Init_thread_abort+8]",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kG);
             a.raw({0xFF, 0x15}).rel("__imp__Init_thread_abort", 0, 8);
             a.raw({0xC3});
         }},
        {"jmp _Init_thread_abort+4 (another static's guard)",
         [](Asm& a) {
             a.raw({0x48, 0x8D, 0x0D}).rel(kOther);
             a.raw({0xE9}).rel("_Init_thread_abort", 0, 4);
         }},
    };
    for (const Bad& b : bad) {
        CAPTURE(b.what);
        const GuardCodeReading r = read(with_function(cl_thread_safe(), true, b.body), kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
        CHECK_MESSAGE((contains(r.why, "which is not read as a call") || contains(r.why, "is not read: it is not a call of")), r.why);
    }
    {
        // The header called at +0x10 from the bracket: not read either.
        Asm a = cl_thread_safe();
        for (GuardCodeReloc& rel : a.relocs) {
            if (rel.target == "_Init_thread_header") {
                const std::uint32_t ten = 0x10;
                std::memcpy(a.bytes.data() + rel.offset, &ten, 4);
            }
        }
        const GuardCodeReading r = read(a, kG, GuardCodeKind::ThreadSafe);
        CHECK_FALSE(r.proved);
    }
}

namespace {

// A real case's patch object, changed through the COFF model (WP-65 review 1).
std::vector<std::byte> edit_object(const std::vector<std::byte>& bytes, const std::function<void(coff::ObjectModel&)>& edit) {
    auto parsed = coff::Object::parse(coff::ByteSpan(bytes.data(), bytes.size()));
    REQUIRE_MESSAGE(parsed.has_value(), parsed.error().format());
    auto made = coff::ObjectModel::from_object(*parsed);
    REQUIRE_MESSAGE(made.has_value(), made.error().format());
    edit(*made);
    auto out = coff::write(*made);
    REQUIRE_MESSAGE(out.has_value(), out.error().format());
    return std::vector<std::byte>(out->begin(), out->end());
}

// The raw index of the symbol `name` (aux records counted).
std::uint32_t raw_index(const coff::ObjectModel& m, const std::string& name) {
    std::uint32_t raw = 0;
    for (const coff::ModelSymbol& sym : m.symbols) {
        if (sym.name == name) {
            return raw;
        }
        raw += 1 + static_cast<std::uint32_t>(sym.aux.size() / m.symbol_record_size());
    }
    FAIL("no symbol " << name);
    return 0;
}

constexpr std::uint32_t kCodeChars = 0x60500020u;  // code, execute, read, align 16
constexpr std::uint32_t kDataChars = 0x40300040u;  // initialised data, read, align 4
const std::uint16_t kRel32 = static_cast<std::uint16_t>(coff::RelocType::Rel32);
const std::uint16_t kAddr32Nb = static_cast<std::uint16_t>(coff::RelocType::Addr32Nb);

// A code section holding one function `name` (external): `bytes`, with a REL32 to `target` at `field`.
void add_function(coff::ObjectModel& m, const std::string& name, std::initializer_list<int> bytes, std::uint32_t field, std::uint32_t target) {
    coff::ByteVector data;
    for (const int b : bytes) {
        data.push_back(static_cast<std::byte>(b));
    }
    auto sec = m.add_section(".text$mn", kCodeChars, std::move(data), {{field, target, kRel32}});
    REQUIRE(sec.has_value());
    REQUIRE(m.add_symbol(name, 0, static_cast<std::int32_t>(*sec), 0x20, coff::StorageClass::External).has_value());
}

// cl's shape, added to s1: a funclet section `section` (`.text$x`) with `lea rcx, [$TSS1]; jmp _Init_thread_abort` at 0 under
// the symbol `funclet`, named by an unwind map (`$stateUnwindMap$` in `.xdata`, ADDR32NB); `jump_in`: a function of the main
// code also jumps to it.
std::vector<std::byte> s1_with_text_x(const std::vector<std::byte>& bytes, const std::string& section, const std::string& funclet, bool jump_in) {
    return edit_object(bytes, [&](coff::ObjectModel& m) {
        const std::uint32_t tss = raw_index(m, kTss1);
        auto abort = m.add_symbol("_Init_thread_abort", 0, 0, 0x20, coff::StorageClass::External);
        REQUIRE(abort.has_value());
        coff::ByteVector code;
        for (const int b : {0x48, 0x8D, 0x0D, 0, 0, 0, 0, 0xE9, 0, 0, 0, 0, 0xCC, 0xCC, 0xCC, 0xCC}) {
            code.push_back(static_cast<std::byte>(b));
        }
        auto x = m.add_section(section, kCodeChars, std::move(code), {{3, tss, kRel32}, {8, *abort, kRel32}});
        REQUIRE(x.has_value());
        auto sym = m.add_symbol(funclet, 0, static_cast<std::int32_t>(*x), 0x20, coff::StorageClass::Static);
        REQUIRE(sym.has_value());
        auto xdata = m.add_section(".xdata", kDataChars, coff::ByteVector(8, std::byte{0}), {{4, *sym, kAddr32Nb}});
        REQUIRE(xdata.has_value());
        REQUIRE(m.add_symbol("$stateUnwindMap$?counter@@YAHXZ", 0, static_cast<std::int32_t>(*xdata), 0, coff::StorageClass::Static).has_value());
        if (jump_in) {
            add_function(m, "?jumper@@YAXXZ", {0xE9, 0, 0, 0, 0}, 1, *sym);  // jmp ?dtor$0
        }
    });
}

}  // namespace

TEST_CASE("R-75 (review 1, item 2): a funclet start is one only when the EH tables alone name it") {
    const char* const kFunclet = "?dtor$0@?0??counter@@YAHXZ@4HA";
    {
        // cl's `.text$x` funclet, named by the unwind map only: read (s1 plans as before).
        const Case c = Case(CML_BIND_WP63_DIR, "s1_const", [&](const std::vector<std::byte>& b) { return s1_with_text_x(b, ".text$x", kFunclet, false); });
        for (const Diag& e : c.plan_errors) {
            CHECK_MESSAGE(false, e.message);
        }
        REQUIRE(c.planned);
        CHECK(c.decision(kTss1).decision == DecisionKind::PatchNewData);
        CHECK(c.decision(kCalls).decision == DecisionKind::BindOldData);
    }
    {
        // The same, and the main code jumps into it: the abort is the function's own code, refused.
        const Case c = Case(CML_BIND_WP63_DIR, "s1_const", [&](const std::vector<std::byte>& b) { return s1_with_text_x(b, ".text$x", kFunclet, true); });
        CHECK_FALSE(c.planned);
        const Diag* d = c.plan_error("CML3600");
        REQUIRE(d != nullptr);
        CAPTURE(d->message);
        CHECK(contains(d->message, "is neither in an EH funclet"));
    }
    {
        // `.text$xyz` is not cl's funclet section (and the symbol is no funclet's name): refused.
        const Case c = Case(CML_BIND_WP63_DIR, "s1_const", [&](const std::vector<std::byte>& b) { return s1_with_text_x(b, ".text$xyz", "?helper@@YAXXZ", false); });
        CHECK_FALSE(c.planned);
        const Diag* d = c.plan_error("CML3600");
        REQUIRE(d != nullptr);
        CAPTURE(d->message);
        CHECK(contains(d->message, "is neither in an EH funclet"));
    }
    {
        // s4 (clang-cl), and a function that calls `?dtor$6` (the funclet that aborts the guard): refused.
        const Case c = Case(CML_BIND_WP63_DIR, "s4_pair_dtor", [](const std::vector<std::byte>& b) {
            return edit_object(b, [](coff::ObjectModel& m) {
                add_function(m, "?caller@@YAXXZ", {0xE8, 0, 0, 0, 0, 0xC3}, 1, raw_index(m, "?dtor$6@?0??counter@@YAHXZ@4HA"));
            });
        });
        CHECK_FALSE(c.planned);
        const Diag* d = c.plan_error("CML3600");
        REQUIRE(d != nullptr);
        CAPTURE(d->message);
        CHECK(contains(d->message, "is neither in an EH funclet"));
    }
}
