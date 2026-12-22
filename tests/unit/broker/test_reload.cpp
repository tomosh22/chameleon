// The reload pipeline end to end on every host, with a scripted agent and a fake compiler/linker (WP-12).
//
// Real here: the ReloadService, the module index (a real PDB from the WP-04 builder), the bind planner on a
// synthetic object, the section locators and binding object (WP-06 writer), fix-up generation, hook
// narrowing, the registry, the hook table and the control commands. Faked: cl/link (the "compiler" writes a
// prepared object, the "linker" places the locators at made-up RVAs), and the agent (answers every request).
// The same pipeline runs against the real compiler, linker and agent in the cmltest scenarios.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <set>
#include <thread>

#include "../pdb/type_builder.h"
#include "../bind/synth.h"
#include "../bind/worlds.h"
#include "../pdb/test_util.h"
#include "../pe/pe_builder.h"
#include "cml/core/control_server.h"
#include "cml/core/process_registry.h"
#include "cml/core/license_gate.h"
#include "cml/core/reload_service.h"
#include "cml/core/restart.h"
#include "cml/core/revert.h"
#include "cml/proc/diag_ids.h"
#include "cml/util/log.h"
#include "doctest.h"

using namespace cml;
using namespace cml::core;
using namespace cml_bind_test;
using ipc::json::Value;

namespace {

struct QuietLogs {
    LogLevel previous = log_level();
    QuietLogs() { set_log_level(LogLevel::Off); }
    ~QuietLogs() { set_log_level(previous); }
};

constexpr std::uint64_t kModuleBase = 0x140000000ull;
constexpr std::uint32_t kPid = 4711;
const std::array<std::uint8_t, 16> kGuid = {0x3C, 0x83, 0xC3, 0x8C, 0x00, 0x87, 0x0D, 0xEB, 0x4C, 0x4C, 0x44, 0x20, 0x50, 0x44, 0x42, 0x2E};

class Collect final : public EventListener {
public:
    void on_event(const Event& e) override {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(e);
    }
    std::vector<std::string> diag_ids() {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<std::string> ids;
        for (const Event& e : events) {
            if (e.name == "diag" && e.body.get_string("severity") == "error") {
                ids.push_back(e.body.get_string("id"));
            }
        }
        return ids;
    }
    int count(const std::string& name) {
        std::lock_guard<std::mutex> lock(mutex);
        int n = 0;
        for (const Event& e : events) {
            n += e.name == name ? 1 : 0;
        }
        return n;
    }
    std::mutex mutex;
    std::vector<Event> events;
};

// Object bytes of the patched TU: compute_value (hooked), reading g_tick and calling fixture_note (both bound to
// the old image), optionally calling `callee` (a symbol the registry may know).
// `const_fill` >= 0 also defines `g_const` (8 bytes of that value), data the old image owns (Rig(..., const_symbol = true)).
std::vector<std::byte> make_object(const std::string& callee = {}, bool define_helper = false, const std::string& unknown_symbol = {}, int const_fill = -1, int rec_size = 0) {
    SynthObj o;
    auto f = o.function("?compute_value@@YAHXZ", true, 32);
    const std::uint32_t tick = o.undefined("?g_tick@@3HA");
    const std::uint32_t note = o.undefined("fixture_note", true);
    o.reloc(f.section, 3, tick, kRel32_1, 0);
    o.reloc(f.section, 9, note, kRel32, 0);
    if (!callee.empty()) {
        const std::uint32_t c = o.undefined(callee, true);
        o.reloc(f.section, 15, c, kRel32, 0);
    }
    if (!unknown_symbol.empty()) {
        const std::uint32_t u = o.undefined(unknown_symbol, true);
        o.reloc(f.section, 21, u, kRel32, 0);
    }
    if (define_helper) {
        o.function("?new_helper@@YAHXZ", true, 16);
    }
    if (const_fill >= 0) {
        const std::uint32_t sec = o.section(".data$g", kDataComdat, 8, coff::ComdatSelection::Any);
        o.symbol("?g_const@@3HB", 0, static_cast<std::int32_t>(sec), false, true);
        for (std::byte& b : o.model().sections[sec - 1].data) {
            b = static_cast<std::byte>(const_fill);
        }
    }
    if (rec_size != 0) {  // WP-72: the object's debug information defines `struct Rec` of this size, without members
        const std::uint8_t t[] = {4, 0, 0, 0, 26, 0, 0x05, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, static_cast<std::uint8_t>(rec_size), 0, 'R', 'e', 'c', 0, 0xF2, 0xF1};
        const std::uint32_t sec = o.section(".debug$T", 0x42100040u, sizeof t);
        std::transform(std::begin(t), std::end(t), o.model().sections[sec - 1].data.begin(), [](std::uint8_t v) { return static_cast<std::byte>(v); });
    }
    Built b = o.build();
    return std::vector<std::byte>(b.owned->bytes.begin(), b.owned->bytes.end());
}

struct Rig {
    testpdb::TempDir dir;
    std::string exe;
    std::string logic_src = "C:\\proj\\logic.cpp";  // WP-45: a real file in `dir` with Rig(..., real_sources = true)
    std::vector<std::string> link_dirs;             // WP-45: out_dir of every link request, in order
    std::vector<std::byte> object = make_object();

    // knobs of the fake compiler / linker / agent
    bool fail_compile = false;
    std::string compile_cwd = "C:\\proj\\build";               // WP-35: the directory the fake compiler "ran in"
    std::vector<toolchain::ToolDiagnostic> compile_errors;  // WP-35: what the failing fake compiler printed (parsed)
    bool short_results = false;                 // compile_all returns one result too few
    bool compile_warning = false;               // the fake compiler reports a warning
    std::vector<std::string> compile_outputs;   // output_object of every compile request
    std::atomic<int> compile_calls{0};
    std::atomic<bool> block_until_cancel{false};  // WP-45: the fake compiler runs until the broker cancels it
    std::atomic<int> link_calls{0};
    std::atomic<int> resolve_calls{0};
    std::vector<std::byte> second_object;       // what the "compiler" produces for main.cpp (compiland 1), when set
    bool fail_send = false;                     // InstallHooks cannot be sent (pipe error)
    bool answer_load = true;                    // false: LoadPatch gets no answer (timeout)
    std::function<void()> compile_hook;         // runs inside the fake compiler
    std::uint32_t load_status = 0;              // status of PatchLoaded
    int load_collisions = 0;                    // the first n LoadPatch answer CML4203
    std::uint32_t fixups_status = 0;
    std::uint32_t init_status = 0;
    std::uint32_t hooks_status = 0;
    std::uint32_t hooks_status2 = 0;            // WP-22: the second process' answer to InstallHooks
    std::uint32_t uncommit_status = 0;          // WP-22: status of the answer to ReleaseRange mode Uncommit (an older agent refuses it)
    bool answer_hooks = true;
    bool close_on_load = false;
    std::uint32_t arm_status = 0;               // WP-28: status of the Reply to ArmFault (failure injection)
    std::uint32_t arm_status2 = 0;              // WP-28: the same for the second process
    std::function<void(const ipc::ArmFault&)> on_arm;  // WP-44: runs when an agent receives ArmFault, before it answers (WP-62: on its own thread)
    std::vector<std::thread> agent_threads;            // WP-62: the threads that run on_arm and answer (joined by ~Rig, under `mutex` while added)
    std::function<bool(const ipc::ArmFault&)> arm_silent;  // WP-62: the agent does not answer the ArmFaults this accepts
    std::function<bool(const ipc::ArmFault&)> arm_refuse;  // WP-67: the agent refuses the ArmFaults this accepts (status 4999)
    // WP-47: failures of one compiland of several. The n-th InstallHooks of the first process (from 1, revert requests included)
    // answers with that status, or not at all; `on_hooks(n)` runs before it answers; a link of an object whose path holds
    // `fail_link_of` fails (CML3350).
    std::map<int, std::uint32_t> hooks_status_at;
    int silent_hooks_at = 0;
    std::function<void(int)> on_hooks;
    std::string fail_link_of;
    std::function<bool(const std::string&)> link_fails;  // WP-47: a link of an object whose path it accepts fails (CML3350)
    int close_on_load_at = 0;                          // WP-47: the n-th LoadPatch (from 1) closes the link instead of answering

    std::mutex mutex;
    std::vector<ipc::Message> requests;         // what the agent received, in order (requests only)
    std::vector<ipc::CompileEvent> compile_events;  // WP-17: the compile notifications, in order
    std::vector<std::uint64_t> link_bases;

    PipelineEnv pipeline_env;                   // a copy of what the service uses (tests that drive PatchPipeline directly)
    EventBus bus;
    std::shared_ptr<Collect> events = std::make_shared<Collect>();
    std::shared_ptr<AgentLink> link;
    std::unique_ptr<ReloadService> service;
    Session session{1, "0.1.0"};
    std::shared_ptr<ModuleState> module;
    std::shared_ptr<AgentLink> link2;           // WP-22: a second process running the same exe (enable2)
    Session session2{2, "0.1.0"};
    std::shared_ptr<ModuleState> module2;

    // `real_sources` (WP-45): logic.cpp exists (in `dir`) and is the compiland's source, so the module index tracks it and the real
    // sweep (no override) sees its edits.
    // `bitmask_world` (WP-47): logic.cpp's old compiland also holds `s_a` and a function f() with the statics n and m, so that a
    // `$S1` bitmask of f() is bound to the old one by the layout (tests/unit/bind/test_pairing.cpp) and must be proved by f()'s code.
    explicit Rig(bool default_session_dir = false, const std::string& logic_flags = std::string(), bool const_symbol = false, bool real_sources = false,
                 bool bitmask_world = false) {
        if (real_sources) {
            logic_src = dir.file("logic.cpp");
            write_logic(1);
        }
        // basic_world() with the compiland's build environment recorded at the head of its module stream (before
        // the first proc), as the compilers do.
        SynthWorld w;
        w.tu().symbols.envblock({{"cwd", dir.dir()}, {"cl", "C:\\VC\\bin\\cl.exe"}, {"cmd", "/c /Zi /Gy " + logic_flags + " logic.cpp"}, {"src", logic_src}});
        if (real_sources) {
            w.tu().files = {logic_src};  // the compiland's file list (what the index tracks)
        }
        w.proc(w.tu(), "compute_value", 0x10);
        if (bitmask_world) {
            w.data(w.tu(), "`anonymous namespace'::s_a", 0x10);
            w.proc_with_statics(w.tu(), "f", 0x50, {{"n", 0x14}, {"m", 0x18}});
        }
        w.main_obj().symbols.envblock({{"cwd", dir.dir()}, {"cl", "C:\\VC\\bin\\cl.exe"}, {"cmd", "/c /Zi /Gy main.cpp"}, {"src", "C:\\proj\\main.cpp"}});
        w.proc(w.main_obj(), "fixture_note", 0x100);
        w.data(w.main_obj(), "g_tick", 0x80, false);
        w.pub_func("?compute_value@@YAHXZ", 0x10);
        w.pub_func("fixture_note", 0x100);
        w.pub_data("?g_tick@@3HA", 0x80);
        if (const_symbol) {
            w.pub_data("?g_const@@3HB", 0x30, SynthWorld::kRdataSec);  // WP-25: data of the old image (RVA 0x2030, in the synthetic PE's .rdata)
        }
        w.spec.tpi.record(testpdb::kLfPointer, testpdb::lf_pointer(testpdb::kTInt));  // WP-72: a PDB of a real program always has types
        w.spec.guid = kGuid;
        w.spec.age = 5;
        const std::string pdb = dir.file("app.pdb");
        testpdb::write_file(pdb, testpdb::build(w.spec));
        exe = dir.file("app.exe");
        testpdb::write_file(exe, testpdb::build_pe(kGuid, 5, "C:\\build\\app.pdb"));
        bus.subscribe(events);

        PipelineEnv env;
        env.compile_all = [this](const std::vector<toolchain::CompileRequest>& requests_in, std::vector<toolchain::CompileOutcome>& outcomes, unsigned,
                                 toolchain::CancelToken* cancel, const std::function<void(std::size_t)>& on_done) {
            std::vector<Result<void>> results;
            for (std::size_t i = 0; i < requests_in.size(); ++i) {
                ++compile_calls;
                if (compile_hook) {
                    compile_hook();
                }
                // WP-45: a compiler that runs until the broker cancels it (like the real driver, which kills its processes).
                while (block_until_cancel.load() && (cancel == nullptr || !cancel->cancelled())) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                if (cancel != nullptr && cancel->cancelled()) {
                    results.emplace_back(Diag::make(2200, "the compile was cancelled", "x"));
                    continue;
                }
                outcomes[i].object_path = requests_in[i].output_object;
                outcomes[i].compiler_used = "C:\\VC\\bin\\cl.exe";
                if (on_done) {
                    on_done(i);
                }
                if (short_results && i + 1 == requests_in.size() && requests_in.size() > 1) {
                    break;  // the driver "loses" the last result
                }
                compile_outputs.push_back(requests_in[i].output_object);
                if (compile_warning) {
                    outcomes[i].warnings.push_back(Diag::make(2201, "the compiler warned about logic.cpp", "Fix it."));
                }
                if (fail_compile) {
                    outcomes[i].diagnostics = compile_errors;
                    outcomes[i].cwd = compile_cwd;
                    results.emplace_back(Diag::make(2200, "the compiler reported errors in logic.cpp", "Fix the errors."));
                    continue;
                }
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::path(requests_in[i].output_object).parent_path(), ec);
                std::ofstream out(requests_in[i].output_object, std::ios::binary | std::ios::trunc);
                const std::vector<std::byte>& bytes = (!second_object.empty() && requests_in[i].record.source == "C:\\proj\\main.cpp") ? second_object : object;
                out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                results.emplace_back();
            }
            return results;
        };
        env.resolve_linker = [this](const std::string&, const pdb::PdbIndex*, const std::vector<std::string>&, const ReloadOptions&,
                                    std::vector<Diag>*) -> Result<toolchain::ToolInfo> {
            ++resolve_calls;
            toolchain::ToolInfo t;
            t.family = toolchain::ToolFamily::Link;
            t.path = "C:\\VC\\bin\\link.exe";
            t.version_text = "14.44";
            return t;
        };
        env.link_patch = [this](const toolchain::LinkPatchRequest& request, toolchain::LinkTrace*) -> Result<toolchain::LinkedPatch> {
            ++link_calls;
            {
                std::lock_guard<std::mutex> lock(mutex);
                link_bases.push_back(request.base);
                link_dirs.push_back(request.out_dir);
            }
            if ((!fail_link_of.empty() && request.objects[0].path.find(fail_link_of) != std::string::npos) || (link_fails && link_fails(request.objects[0].path))) {
                return Diag::make(3350, "the linker reported errors for " + request.objects[0].path, "Fix the link errors.");
            }
            toolchain::LinkedPatch lp;
            lp.dll_path = request.out_dir + "/" + request.name + ".dll";
            lp.pdb_path = request.out_dir + "/" + request.name + ".pdb";
            const cml_test::PeBytes pe = cml_test::build_pe_on_disk();
            std::ofstream out(lp.dll_path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(pe.data()), static_cast<std::streamsize>(pe.size()));
            lp.base = request.base;
            lp.image_size = 0x30000;
            std::uint32_t n = 0;
            for (const coff::SectionLocator& loc : request.objects[0].locators) {
                if (loc.kind == coff::LocatorKind::None) {
                    continue;
                }
                toolchain::SectionPlacement p;
                p.object = 0;
                p.section_index = loc.section_index;
                p.kind = loc.kind;
                p.symbol = loc.symbol_name;
                p.section_rva = 0x1000 + 0x20 * n++;
                p.symbol_rva = p.section_rva + loc.offset;
                lp.sections.push_back(p);
            }
            std::uint32_t k = 0;
            for (const coff::BindSymbol& b : request.bindings) {
                if (b.kind == coff::BindKind::Function) {
                    lp.slot_rvas[b.name] = 0x20000 + 8 * k;
                    lp.thunk_rvas[b.name] = 0x1800 + 16 * k;
                } else {
                    lp.data_rvas[b.name] = 0x21000 + 8 * k;
                }
                ++k;
            }
            return lp;
        };
        pipeline_env = env;
        service = std::make_unique<ReloadService>(std::move(env), &bus, default_session_dir ? std::string() : dir.subdir("session"));
        {
            // WP-50: the tests decide when the module file is read (several rewrite it after the enable); the background read has
            // tests of its own.
            Value off = Value::object();
            off.set("name", Value::string("prefetch_module_image"));
            off.set("value", Value::boolean(false));
            REQUIRE(service->set_option(off).has_value());
        }
        link = std::make_shared<AgentLink>(1, [this](const ipc::Message& m) { return agent(m); });
        session.set_answer_sink([this](const ipc::Message& m) { return link->deliver(m); });
        service->attach(link);
    }
    ~Rig() { join_agent_threads(); }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    // WP-62: waits for the scripted agent's hook threads (on_arm).
    void join_agent_threads() {
        for (;;) {  // a hook may make the broker send another ArmFault, which adds a thread
            std::vector<std::thread> threads;
            {
                std::lock_guard<std::mutex> lock(mutex);
                threads.swap(agent_threads);
            }
            if (threads.empty()) {
                return;
            }
            for (std::thread& t : threads) {
                t.join();
            }
        }
    }

    // The scripted agent of the first process; agent_on() serves any link (WP-22: a second process).
    Result<void> agent(const ipc::Message& m) { return agent_on(*link, m); }
    Result<void> agent_on(AgentLink& l, const ipc::Message& m) {
        if (fail_send && std::holds_alternative<ipc::InstallHooks>(m)) {
            return Diag::make(ids::kPipeIoFailed, "pipe broke", "restart");
        }
        if (const auto* event = std::get_if<ipc::CompileEvent>(&m)) {
            std::lock_guard<std::mutex> lock(mutex);
            compile_events.push_back(*event);  // an event: no request id, no answer
            return Result<void>();
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            requests.push_back(m);
        }
        if (!answer_load && std::holds_alternative<ipc::LoadPatch>(m)) {
            return Result<void>();  // the request was sent, no answer comes
        }
        const std::uint64_t id = *request_id_of(m);
        const auto reply = [&](std::uint32_t status, const std::string& text = {}) {
            ipc::Reply r;
            r.request_id = id;
            r.status = status;
            r.message = text;
            l.deliver(r);
        };
        if (const auto* reserve = std::get_if<ipc::ReserveRange>(&m)) {
            ipc::ReserveRangeResult r;
            r.request_id = id;
            r.blocks.push_back({reserve->module_base - 0x1000000ull, 64ull << 20});  // 0x13F000000 for app.exe; WP-54: near plugin.dll too
            l.deliver(r);
        } else if (const auto* load = std::get_if<ipc::LoadPatch>(&m)) {
            int nth_load = 0;  // WP-47
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (const ipc::Message& q : requests) {
                    nth_load += std::holds_alternative<ipc::LoadPatch>(q) ? 1 : 0;
                }
            }
            if (close_on_load || (close_on_load_at != 0 && nth_load == close_on_load_at)) {
                std::thread([&l] { l.close(); }).detach();
                return Result<void>();
            }
            ipc::PatchLoaded r;
            r.request_id = id;
            r.patch_id = load->patch_id;
            bool collide = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                std::size_t loads = 0;
                for (const ipc::Message& q : requests) {
                    loads += std::holds_alternative<ipc::LoadPatch>(q) ? 1 : 0;
                }
                collide = static_cast<int>(loads) <= load_collisions;
            }
            r.status = collide ? 4203 : load_status;
            r.message = collide ? "the range was taken" : (load_status != 0 ? "LoadLibraryExW failed" : "");
            if (r.status == 0) {
                r.image_base = load->candidates[0].image_base;
                r.image_size = load->candidates[0].image_size;
            }
            l.deliver(r);
        } else if (std::holds_alternative<ipc::ApplyFixups>(m)) {
            reply(fixups_status, fixups_status != 0 ? "fix-up refused" : "");
        } else if (std::holds_alternative<ipc::RunInitializers>(m)) {
            reply(init_status, init_status != 0 ? "initialiser faulted" : "");
        } else if (std::holds_alternative<ipc::InstallHooks>(m)) {
            int nth = 0;  // WP-47: which InstallHooks of the first process this is
            if (&l == link.get()) {
                std::lock_guard<std::mutex> lock(mutex);
                for (const ipc::Message& q : requests) {
                    nth += std::holds_alternative<ipc::InstallHooks>(q) ? 1 : 0;
                }
            }
            if (on_hooks && nth != 0) {
                on_hooks(nth);
            }
            if (answer_hooks && (nth == 0 || nth != silent_hooks_at)) {
                ipc::HooksInstalled r;
                r.request_id = id;
                std::uint32_t hooks_result = (link2 && &l == link2.get()) ? hooks_status2 : hooks_status;
                if (const auto at = hooks_status_at.find(nth); nth != 0 && at != hooks_status_at.end()) {
                    hooks_result = at->second;
                }
                r.status = hooks_result;
                r.message = hooks_result != 0 ? "too short" : "";
                r.threads = 3;
                l.deliver(r);
            }
        } else if (const auto* arm = std::get_if<ipc::ArmFault>(&m)) {
            if (arm_silent && arm_silent(*arm)) {
                return Result<void>();  // WP-62: received, never answered (the broker's request times out)
            }
            const std::uint32_t arm_result = arm_refuse && arm_refuse(*arm) ? 4999 : (link2 && &l == link2.get()) ? arm_status2 : arm_status;
            if (on_arm) {
                // WP-62 (R-70): the hook and the answer run on a thread of their own once the send has returned, as a real agent answers
                // from its own process. Nothing a hook does runs under the link's send lock: a hook may call inject_failure (or start an
                // operation), which takes the failure-injection gate, and that must never be taken under a send lock.
                ipc::Reply answer;
                answer.request_id = id;
                answer.status = arm_result;
                answer.message = arm_result != 0 ? "not an injection stage of the agent" : "armed";
                std::lock_guard<std::mutex> lock(mutex);
                agent_threads.emplace_back([hook = on_arm, request = *arm, reply_message = std::move(answer), target = &l] {
                    hook(request);
                    target->deliver(reply_message);
                });
                return Result<void>();
            }
            reply(arm_result, arm_result != 0 ? "not an injection stage of the agent" : "armed");
        } else if (const auto* release = std::get_if<ipc::ReleaseRange>(&m)) {
            if (release->mode == ipc::ReleaseMode::Uncommit && uncommit_status != 0) {
                reply(uncommit_status, "unknown release mode");  // an older agent
            } else {
                reply(0);
            }
        }
        return Result<void>();
    }

    // WP-45: (re)writes logic.cpp with compute_value() returning `value` (Rig(..., real_sources = true)).
    void write_logic(int value) {
        std::ofstream out(logic_src, std::ios::binary | std::ios::trunc);
        // A different size for every value: the sweep's cheap test (size and time) must not see two edits as one.
        out << "int compute_value() { return " << value << "; }\n" << std::string(static_cast<std::size_t>(value), '/') << "\n";
    }

    // Enables app.exe in the session and waits for its index.
    // WP-45: the agent registers (Hello) without enabling anything yet; enable() then skips its Hello.
    bool said_hello = false;
    void hello() {
        ipc::Hello h;
        h.request_id = 1;
        h.pid = kPid;
        session.on_message(h);
        link->publish(session);
        service->on_session_changed(1);
        said_hello = true;
    }

    void enable() {
        if (!said_hello) {
            ipc::Hello hello;
            hello.request_id = 1;
            hello.pid = kPid;
            session.on_message(hello);
            said_hello = true;
        }
        ipc::ModuleList list;
        list.request_id = 2;
        list.modules.push_back({kModuleBase, 0x4000, exe});
        list.modules.push_back({0x7FF800000000ull, 0x90000, "C:\\Windows\\System32\\ntdll.dll"});
        session.on_message(list);
        ipc::EnableModule enable_module;
        enable_module.request_id = 3;
        enable_module.path = exe;
        session.on_message(enable_module);
        link->publish(session);
        service->on_session_changed(1);
        Value args = Value::object();
        args.set("for", Value::string("index"));
        args.set("timeout_ms", Value::integer(20000));
        Result<Value> waited = service->wait(args);
        REQUIRE_MESSAGE(waited.has_value(), waited.error().format());
        module = service->module_state(1, exe);
        REQUIRE(module != nullptr);
        REQUIRE(module->index->status().state == IndexState::Ready);
    }

    // WP-22: a second process (pid kPid + 1, agent 2) that runs the same exe; its answers come from agent_on().
    void enable2() {
        link2 = std::make_shared<AgentLink>(2, [this](const ipc::Message& m) { return agent_on(*link2, m); });
        session2.set_answer_sink([this](const ipc::Message& m) { return link2->deliver(m); });
        service->attach(link2);
        ipc::Hello hello;
        hello.request_id = 1;
        hello.pid = kPid + 1;
        session2.on_message(hello);
        ipc::ModuleList list;
        list.request_id = 2;
        list.modules.push_back({kModuleBase, 0x4000, exe});
        list.modules.push_back({0x7FF800000000ull, 0x90000, "C:\\Windows\\System32\\ntdll.dll"});
        session2.on_message(list);
        ipc::EnableModule enable_module;
        enable_module.request_id = 3;
        enable_module.path = exe;
        session2.on_message(enable_module);
        link2->publish(session2);
        service->on_session_changed(2);
        Value args = Value::object();
        args.set("for", Value::string("index"));
        args.set("timeout_ms", Value::integer(20000));
        Result<Value> waited = service->wait(args);
        REQUIRE_MESSAGE(waited.has_value(), waited.error().format());
        module2 = service->module_state(2, exe);
        REQUIRE(module2 != nullptr);
        REQUIRE(module2->index->status().state == IndexState::Ready);
    }
    // WP-54: a second module of the first process, plugin.dll at kPluginBase, built from the same PDB (its compilands are logic.cpp
    // and main.cpp as well). app.exe sorts before it, so a reload prepares and applies app.exe first.
    static constexpr std::uint64_t kPluginBase = 0x180000000ull;
    std::string plugin;
    std::shared_ptr<ModuleState> plugin_module;
    void enable_with_plugin() {
        plugin = dir.file("plugin.dll");
        testpdb::write_file(plugin, testpdb::build_pe(kGuid, 5, "C:\\build\\app.pdb"));
        if (!said_hello) {
            ipc::Hello hello;
            hello.request_id = 1;
            hello.pid = kPid;
            session.on_message(hello);
            said_hello = true;
        }
        ipc::ModuleList list;
        list.request_id = 2;
        list.modules.push_back({kModuleBase, 0x4000, exe});
        list.modules.push_back({kPluginBase, 0x4000, plugin});
        list.modules.push_back({0x7FF800000000ull, 0x90000, "C:\\Windows\\System32\\ntdll.dll"});
        session.on_message(list);
        std::uint64_t request = 3;
        for (const std::string* path : {&exe, &plugin}) {
            ipc::EnableModule enable_module;
            enable_module.request_id = request++;
            enable_module.path = *path;
            session.on_message(enable_module);
        }
        link->publish(session);
        service->on_session_changed(1);
        Value args = Value::object();
        args.set("for", Value::string("index"));
        args.set("timeout_ms", Value::integer(20000));
        Result<Value> waited = service->wait(args);
        REQUIRE_MESSAGE(waited.has_value(), waited.error().format());
        module = service->module_state(1, exe);
        plugin_module = service->module_state(1, plugin);
        REQUIRE(module != nullptr);
        REQUIRE(plugin_module != nullptr);
        REQUIRE(module->index->status().state == IndexState::Ready);
        REQUIRE(plugin_module->index->status().state == IndexState::Ready);
    }
    // The next sweep of `m` reports `file` (compiland `ci`) as changed.
    static void changed_unit(ModuleState& m, std::uint32_t ci, const std::string& file) {
        m.index->set_sweep_override_for_testing([ci, file]() -> Result<ModuleIndex::Sweep> {
            ModuleIndex::Sweep s;
            s.changed = {file};
            s.compilands = {ci};
            s.file_compilands[file] = {ci};
            s.stamps[file] = FileStamp{1, 2, 3};
            s.checked = 1;
            s.hashed = 1;
            return s;
        });
    }

    void changed_on(ModuleState& m, const std::string& file = "C:\\proj\\logic.cpp") {
        m.index->set_sweep_override_for_testing([file]() -> Result<ModuleIndex::Sweep> {
            ModuleIndex::Sweep s;
            s.changed = {file};
            s.compilands = {0};
            s.file_compilands[file] = {0};
            s.stamps[file] = FileStamp{1, 2, 3};
            s.checked = 1;
            s.hashed = 1;
            return s;
        });
    }

    // Makes the next sweep report `file` as changed in compiland 0.
    void changed(const std::string& file = "C:\\proj\\logic.cpp") {
        module->index->set_sweep_override_for_testing([file]() -> Result<ModuleIndex::Sweep> {
            ModuleIndex::Sweep s;
            s.changed = {file};
            s.compilands = {0};
            s.file_compilands[file] = {0};
            s.stamps[file] = FileStamp{1, 2, 3};
            s.checked = 1;
            s.hashed = 1;
            return s;
        });
    }
    // Both compilands changed: logic.cpp (0) and main.cpp (1).
    void changed_both() {
        module->index->set_sweep_override_for_testing([]() -> Result<ModuleIndex::Sweep> {
            ModuleIndex::Sweep s;
            for (const char* f : {"C:\\proj\\logic.cpp", "C:\\proj\\main.cpp"}) {
                s.changed.push_back(f);
            }
            s.compilands = {0, 1};
            s.file_compilands["C:\\proj\\logic.cpp"] = {0};
            s.file_compilands["C:\\proj\\main.cpp"] = {1};
            s.stamps["C:\\proj\\logic.cpp"] = FileStamp{1, 2, 3};
            s.stamps["C:\\proj\\main.cpp"] = FileStamp{4, 5, 6};
            return s;
        });
    }
    void unchanged() {
        module->index->set_sweep_override_for_testing([]() -> Result<ModuleIndex::Sweep> { return ModuleIndex::Sweep{}; });
    }

    Result<Value> reload(std::uint32_t timeout_ms = 30000) {
        Value args = Value::object();
        args.set("timeout_ms", Value::integer(timeout_ms));
        return service->reload(args);
    }
    void option(const char* name, Value value) {
        Value args = Value::object();
        args.set("name", Value::string(name));
        args.set("value", std::move(value));
        Result<Value> r = service->set_option(args);
        REQUIRE_MESSAGE(r.has_value(), r.error().format());
    }

    std::uint32_t faults_left(const std::string& stage) { return service->faults().armed(ipc::fault::find_stage(stage)->stage); }

    template <class T>
    std::vector<T> seen() {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<T> out;
        for (const ipc::Message& m : requests) {
            if (const auto* t = std::get_if<T>(&m)) {
                out.push_back(*t);
            }
        }
        return out;
    }
};

}  // namespace

TEST_CASE("reload: the whole pipeline for the basic fixture shape") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());

    // The agent saw the protocol in the order of plan section 3.
    const auto reserve = rig.seen<ipc::ReserveRange>();
    REQUIRE(reserve.size() == 1);
    CHECK(reserve[0].module_base == kModuleBase);
    CHECK(reserve[0].module_size == 0x4000);
    const auto loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(loads.size() == 1);
    REQUIRE(loads[0].candidates.size() == 1);
    CHECK(loads[0].candidates[0].fixups.empty());  // applied by the separate ApplyFixups request (timed on its own)
    CHECK(loads[0].candidates[0].image_size == 0x30000);
    const std::uint64_t base = loads[0].candidates[0].image_base;
    CHECK(base % 0x10000 == 0);
    CHECK(base >= 0x13F000000ull);

    const auto fixups = rig.seen<ipc::ApplyFixups>();
    REQUIRE(fixups.size() == 1);
    CHECK(fixups[0].image_base == base);
    // g_tick (REL32_1 at +3), the call to fixture_note retargeted to the real function (REL32 at +9), and the
    // thunk slot.
    std::map<std::uint32_t, ipc::Fixup> by_rva;
    for (const ipc::Fixup& f : fixups[0].fixups) {
        by_rva[f.rva] = f;
    }
    REQUIRE(by_rva.count(0x1003) == 1);
    CHECK(by_rva[0x1003].kind == ipc::FixupKind::Rel32);
    CHECK(by_rva[0x1003].n == 1);
    CHECK(by_rva[0x1003].value == kModuleBase + 0x3080);   // g_tick
    REQUIRE(by_rva.count(0x1009) == 1);
    CHECK(by_rva[0x1009].n == 0);
    CHECK(by_rva[0x1009].value == kModuleBase + 0x1100);   // fixture_note, directly
    bool slot = false;
    for (const ipc::Fixup& f : fixups[0].fixups) {
        if (f.kind == ipc::FixupKind::SlotWrite) {
            slot = true;
            CHECK(f.value == kModuleBase + 0x1100);
        }
    }
    CHECK(slot);

    const auto hooks = rig.seen<ipc::InstallHooks>();
    REQUIRE(hooks.size() == 1);
    REQUIRE(hooks[0].hooks.size() == 1);
    CHECK(hooks[0].hooks[0].old_entry == kModuleBase + 0x1010);
    CHECK(hooks[0].hooks[0].new_entry == base + 0x1000);
    CHECK(hooks[0].hooks[0].name == "compute_value");
    CHECK(rig.seen<ipc::RunInitializers>().empty());  // nothing new to construct
    CHECK(rig.seen<ipc::ReleaseRange>().empty());

    // The answer: counts, per-stage timing, and the RELOAD-TIMING line.
    CHECK(r->get_integer("patched") == 1);
    CHECK(r->get_integer("hooks_installed") == 1);
    const Value* timing = r->find("timing_ms");
    REQUIRE(timing != nullptr);
    for (const char* stage : {"sweep", "compile", "plan", "anchor", "link", "load", "fixups", "init", "hooks", "total"}) {
        const Value* v = timing->find(stage);
        REQUIRE_MESSAGE(v != nullptr, stage);
        CHECK(v->as_double() >= 0.0);
    }
    const std::string line = r->get_string("timing");
    CHECK(line.rfind("RELOAD-TIMING fixture=app sweep_ms=", 0) == 0);
    CHECK(line.find(" hooks_ms=") != std::string::npos);
    CHECK(line.find(" total_ms=") != std::string::npos);

    // State: hook table, generation, accepted baseline, events.
    CHECK(rig.module->is_hooked(kModuleBase + 0x1010));
    CHECK(rig.module->generation == 1);
    CHECK(rig.service->generation() == 1);
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE(accepted.size() == 1);
    CHECK(accepted[0].count("C:\\proj\\logic.cpp") == 1);
    CHECK(rig.events->count("patch_applied") == 1);
    CHECK(rig.events->diag_ids().empty());

    // WP-17: the agent was told that the compile started and then that it succeeded.
    REQUIRE(rig.compile_events.size() == 2);
    CHECK(rig.compile_events[0].phase == ipc::CompilePhase::Start);
    CHECK(rig.compile_events[1].phase == ipc::CompilePhase::Success);
    CHECK(rig.compile_events[0].module.find("app") == 0);
    CHECK(rig.compile_events[1].diag == 0);
}

// ---- WP-36 (ADR-0042): image-relative references to old data -----------------------------------------------------

namespace {

// compute_value: lea rdi,[__ImageBase] ; <an instruction with g_tick@IMGREL + 0x10> ; ret.
// `displacement`: mov eax,[rdi+rax*4+disp32] (what cl emits); otherwise mov eax, imm32 (never retargetable).
std::vector<std::byte> make_imgrel_object(bool displacement) {
    SynthObj o;
    auto f = o.function("?compute_value@@YAHXZ", true, 32);
    const std::uint32_t image_base = o.undefined("__ImageBase");
    const std::uint32_t tick = o.undefined("?g_tick@@3HA");
    const std::vector<int> code = displacement ? std::vector<int>{0x48, 0x8D, 0x3D, 0, 0, 0, 0, 0x8B, 0x84, 0x87, 0, 0, 0, 0, 0xC3}
                                               : std::vector<int>{0x48, 0x8D, 0x3D, 0, 0, 0, 0, 0xB8, 0, 0, 0, 0, 0xC3};
    coff::ModelSection& s = o.model().sections[f.section - 1];
    for (std::size_t i = 0; i < s.data.size(); ++i) {
        s.data[i] = static_cast<std::byte>(i < code.size() ? code[i] : 0xCC);
    }
    o.reloc(f.section, 3, image_base, kRel32, 0);
    o.reloc(f.section, displacement ? 10 : 8, tick, kAddr32Nb, 0x10);
    Built b = o.build();
    return std::vector<std::byte>(b.owned->bytes.begin(), b.owned->bytes.end());
}

}  // namespace

TEST_CASE("reload (WP-36): an image-relative displacement to old data reaches the agent as an Addr32NbDisp fix-up") {
    QuietLogs quiet;
    Rig rig;
    rig.object = make_imgrel_object(true);
    rig.enable();
    rig.changed();
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    const auto fixups = rig.seen<ipc::ApplyFixups>();
    REQUIRE(fixups.size() == 1);
    std::map<std::uint32_t, ipc::Fixup> by_rva;
    for (const ipc::Fixup& f : fixups[0].fixups) {
        by_rva[f.rva] = f;
    }
    // The displacement at +10 of the function (section at RVA 0x1000): the absolute target S + A travels, the agent
    // subtracts the base the patch really has.
    REQUIRE(by_rva.count(0x100A) == 1);
    CHECK(by_rva[0x100A].kind == ipc::FixupKind::Addr32NbDisp);
    CHECK(by_rva[0x100A].n == 0);
    CHECK(by_rva[0x100A].value == kModuleBase + 0x3080 + 0x10);
    // __ImageBase stays the patch's own: the lea at +3 gets no fix-up.
    CHECK(by_rva.count(0x1003) == 0);
    // The evidence counters, in the answer and per patch.
    CHECK(r->get_integer("imgrel_sites") == 1);
    CHECK(r->get_integer("imgrel_verified") == 1);
    const Value* patches = r->find("patches");
    REQUIRE(patches != nullptr);
    REQUIRE(patches->is_array());
    REQUIRE(patches->size() == 1);
    CHECK(patches->items()[0].get_integer("imgrel_sites") == 1);
    CHECK(patches->items()[0].get_integer("imgrel_verified") == 1);
    CHECK(r->get_integer("patched") == 1);
    CHECK(rig.events->diag_ids().empty());
}

TEST_CASE("reload (WP-36): an image-relative reference that is not a displacement is refused with CML3101 before anything is linked") {
    QuietLogs quiet;
    Rig rig;
    rig.object = make_imgrel_object(false);
    rig.enable();
    rig.changed();
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3101");
    CHECK(r.error().message.find("b8 10 00 00 00") != std::string::npos);  // the instruction bytes (the addend 0x10 in place)
    CHECK(r.error().message.find("?g_tick@@3HA") != std::string::npos);
    CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML3101"});
    CHECK(rig.link_calls == 0);
    CHECK(rig.requests.empty());
}

TEST_CASE("reload: the answer always carries the WP-36 counters (0 when the object has no image-relative reference)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    const Value* sites = r->find("imgrel_sites");
    REQUIRE(sites != nullptr);
    CHECK(sites->is_integer());
    CHECK(r->get_integer("imgrel_sites") == 0);
    CHECK(r->get_integer("imgrel_verified") == 0);
}

TEST_CASE("reload: no changed source is a successful no-op without any agent traffic") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.unchanged();
    Result<Value> r = rig.reload();
    REQUIRE(r.has_value());
    CHECK(r->get_integer("patched") == 0);
    CHECK(rig.compile_calls == 0);
    CHECK(rig.requests.empty());
    CHECK(rig.service->generation() == 0);
}

TEST_CASE("reload: a second patch re-points the hook; new functions become canonical and later patches bind to them") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    // Patch 1 defines a new function.
    rig.object = make_object({}, true);
    rig.changed();
    Result<Value> first = rig.reload();
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    const auto first_loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(first_loads.size() == 1);
    const std::uint64_t base1 = first_loads[0].candidates[0].image_base;
    const auto symbol = rig.module->registry.find("?new_helper@@YAHXZ");
    REQUIRE(symbol.has_value());
    CHECK(symbol->is_function);
    // the helper's section is the second one with a locator: made-up RVA 0x1020
    CHECK(symbol->va == base1 + 0x1020);

    // Patch 2 calls it: the planner resolves it from the registry (resolution step 1).
    rig.object = make_object("?new_helper@@YAHXZ");
    rig.changed();
    Result<Value> second = rig.reload();
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    const auto loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(loads.size() == 2);
    const std::uint64_t base2 = loads[1].candidates[0].image_base;
    CHECK(base2 > base1);  // placed after the first patch
    const auto fixups = rig.seen<ipc::ApplyFixups>();
    REQUIRE(fixups.size() == 2);
    bool bound_to_patch1 = false;
    for (const ipc::Fixup& f : fixups[1].fixups) {
        if (f.rva == 0x100F && f.kind == ipc::FixupKind::Rel32) {
            bound_to_patch1 = f.value == symbol->va;
        }
    }
    CHECK(bound_to_patch1);
    // compute_value was hooked by patch 1, so patch 2 hooks it again (never dropped by narrowing).
    const auto hooks = rig.seen<ipc::InstallHooks>();
    REQUIRE(hooks.size() == 2);
    REQUIRE(hooks[1].hooks.size() == 1);
    CHECK(hooks[1].hooks[0].old_entry == kModuleBase + 0x1010);
    CHECK(hooks[1].hooks[0].new_entry == base2 + 0x1000);
    CHECK(rig.module->generation == 2);
    CHECK(rig.service->generation() == 2);
}

// ---- WP-22: patch revert ------------------------------------------------------------------------------------------

namespace {

Result<Value> revert_with(Rig& rig, const char* scope) {
    Value args = Value::object();
    if (scope != nullptr) {
        args.set("scope", Value::string(scope));
    }
    return rig.service->revert(args);
}

// Patch 1 defines new_helper and hooks compute_value; patch 2 calls the helper and hooks compute_value again.
void apply_two_patches(Rig& rig) {
    rig.object = make_object({}, true);
    rig.changed();
    Result<Value> first = rig.reload();
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    rig.object = make_object("?new_helper@@YAHXZ");
    rig.changed();
    Result<Value> second = rig.reload();
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
}

}  // namespace

TEST_CASE("revert last: the function jumps back to the previous patch; its symbols, generation and baseline stay") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    const auto loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(loads.size() == 2);
    const std::uint64_t base1 = loads[0].candidates[0].image_base;
    const std::uint64_t base2 = loads[1].candidates[0].image_base;
    CHECK(rig.module->hooked.at(kModuleBase + 0x1010) == base2 + 0x1000);
    REQUIRE(rig.module->batches.size() == 2);

    Result<Value> r = revert_with(rig, "last");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    const Value* reverted = r->find("reverted");
    REQUIRE(reverted != nullptr);
    REQUIRE(reverted->items().size() == 1);
    CHECK(reverted->items()[0].get_integer("pid") == kPid);
    CHECK(reverted->items()[0].get_integer("generation") == 1);
    CHECK(reverted->items()[0].get_integer("hooks_repointed") == 1);
    CHECK(reverted->items()[0].get_integer("hooks_restored") == 0);
    CHECK(r->get_integer("generation") == 1);

    // The agent was asked to re-point (not to restore the original bytes), quietly, to patch 1's function.
    const auto hooks = rig.seen<ipc::InstallHooks>();
    REQUIRE(hooks.size() == 3);
    CHECK(hooks[2].flags == ipc::kInstallHooksQuiet);
    REQUIRE(hooks[2].hooks.size() == 1);
    CHECK(hooks[2].hooks[0].old_entry == kModuleBase + 0x1010);
    CHECK(hooks[2].hooks[0].new_entry == base1 + 0x1000);
    CHECK(rig.module->hooked.at(kModuleBase + 0x1010) == base1 + 0x1000);
    CHECK(rig.module->generation == 1);
    CHECK(rig.service->generation() == 1);
    CHECK(rig.module->batches.size() == 1);
    CHECK(rig.events->count("patch_reverted") == 1);
    // Patch 1's helper is still canonical: a later reload may bind to it.
    CHECK(rig.module->registry.find("?new_helper@@YAHXZ").has_value());
    // The loaded patches stay where they are: nothing is unloaded; the reverted patch is only un-committed (WP-22).
    const auto releases = rig.seen<ipc::ReleaseRange>();
    REQUIRE(releases.size() == 1);
    CHECK(releases[0].mode == ipc::ReleaseMode::Uncommit);
    CHECK(releases[0].base == base2);
}

TEST_CASE("revert all: the original bytes come back, the registry forgets the patches' symbols and the next reload cannot bind to them") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);

    Result<Value> r = revert_with(rig, "all");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    REQUIRE(r->find("reverted")->items().size() == 1);
    CHECK(r->find("reverted")->items()[0].get_integer("batches") == 2);
    CHECK(r->find("reverted")->items()[0].get_integer("patches") == 2);
    CHECK(r->find("reverted")->items()[0].get_integer("hooks_restored") == 1);
    CHECK(r->find("reverted")->items()[0].get_integer("hooks_repointed") == 0);
    CHECK(r->find("reverted")->items()[0].get_integer("generation") == 0);
    CHECK(r->get_integer("generation") == 0);

    const auto hooks = rig.seen<ipc::InstallHooks>();
    REQUIRE(hooks.size() == 3);
    CHECK(hooks[2].flags == ipc::kInstallHooksRevert);
    REQUIRE(hooks[2].hooks.size() == 1);
    CHECK(hooks[2].hooks[0].old_entry == kModuleBase + 0x1010);
    CHECK(rig.module->hooked.empty());
    CHECK(rig.module->generation == 0);
    CHECK(rig.service->generation() == 0);
    CHECK(rig.module->batches.empty());
    CHECK_FALSE(rig.module->registry.find("?new_helper@@YAHXZ").has_value());
    CHECK(rig.events->count("patch_reverted") == 1);

    // A reload after the revert: the helper of the reverted patch must not be found (FU-13's second-reload case).
    rig.object = make_object("?new_helper@@YAHXZ");
    rig.changed();
    Result<Value> again = rig.reload();
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().id() == "CML3200");

    // With a definition of its own the reload works, and the numbering of the patch files carries on (the earlier
    // DLLs are still loaded, their names are taken).
    rig.object = make_object({}, true);
    rig.changed();
    Result<Value> third = rig.reload();
    REQUIRE_MESSAGE(third.has_value(), third.error().format());
    CHECK(rig.module->generation == 1);
    const auto loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(loads.size() == 3);
    CHECK(loads[2].candidates[0].image_base > loads[1].candidates[0].image_base);
    CHECK(loads[2].candidates[0].path != loads[0].candidates[0].path);
    CHECK(loads[2].candidates[0].path != loads[1].candidates[0].path);
}

TEST_CASE("revert last, then last again, then nothing: LIFO, and CML5850 when no patch is left") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    REQUIRE(revert_with(rig, nullptr).has_value());  // scope defaults to "last"
    CHECK(rig.module->generation == 1);
    Result<Value> second = revert_with(rig, "last");
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK(second->find("reverted")->items()[0].get_integer("hooks_restored") == 1);
    CHECK(rig.module->generation == 0);
    CHECK(rig.module->hooked.empty());
    Result<Value> third = revert_with(rig, "last");
    REQUIRE_FALSE(third.has_value());
    CHECK(third.error().id() == "CML5850");
    CHECK(rig.seen<ipc::InstallHooks>().size() == 4);  // two applied + two reverted; the refused third sent nothing
}

TEST_CASE("WP-72: a changed layout refuses the reload, accept_layout_changes warns instead, and a revert brings the old layout back") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.object = make_object({}, false, {}, -1, 4);  // Rec is new to the program: remembered
    rig.changed();
    Result<Value> first = rig.reload();
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    REQUIRE(rig.module->patched_types.types.count("Rec") == 1);
    CHECK(rig.module->patched_types.types.at("Rec").size == 4);

    rig.object = make_object({}, false, {}, -1, 8);
    rig.changed();
    Result<Value> refused = rig.reload();
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().id() == "CML3103");
    CHECK(refused.error().message.find("'Rec': 4 -> 8 bytes") != std::string::npos);
    CHECK(rig.module->generation == 1);
    CHECK(rig.seen<ipc::LoadPatch>().size() == 1);  // nothing went to the process
    CHECK(rig.module->patched_types.types.at("Rec").size == 4);

    rig.option("accept_layout_changes", Value::boolean(true));
    rig.option("narrow_hooks", Value::boolean(false));  // the code is the same; this test wants the patch
    rig.changed();
    Result<Value> accepted = rig.reload();
    REQUIRE_MESSAGE(accepted.has_value(), accepted.error().format());
    CHECK(rig.module->generation == 2);
    CHECK(rig.module->patched_types.types.at("Rec").size == 8);

    REQUIRE(revert_with(rig, "last").has_value());
    CHECK(rig.module->patched_types.types.at("Rec").size == 4);
    REQUIRE(revert_with(rig, "all").has_value());
    CHECK(rig.module->patched_types.empty());
}

TEST_CASE("revert: the reload that follows recompiles the files again (the source baseline went back)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(rig.reload().has_value());
    REQUIRE(rig.module->index->accepted_for_testing().size() == 1);
    REQUIRE(revert_with(rig, "all").has_value());
    // The batch replaced the baseline stamp of logic.cpp; the revert puts the previous one back. The synthetic index has
    // no baseline of real files, so there is nothing to put back here: what must hold is that a revert restores and does
    // not count as an accept, and that a following reload still patches.
    CHECK(rig.module->index->accepted_for_testing().size() == 1);
    rig.changed();
    Result<Value> again = rig.reload();
    REQUIRE_MESSAGE(again.has_value(), again.error().format());
    CHECK(again->get_integer("patched") == 1);
    CHECK(rig.module->generation == 1);
}

TEST_CASE("revert: a reload that applied two patches is one batch; a refusal by the agent changes nothing (CML5851)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.option("narrow_hooks", Value::boolean(false));  // WP-25: identical code is not loaded again; this test is about batches
    rig.changed_both();
    rig.second_object = make_object();  // main.cpp patches too
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    REQUIRE(rig.module->batches.size() == 1);
    CHECK(rig.module->batches[0].patches.size() == 2);
    CHECK(rig.module->generation == 2);

    rig.hooks_status = 4305;  // a thread would not leave the function
    Result<Value> refused = revert_with(rig, "last");
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().id() == "CML5851");
    CHECK(refused.error().message.find("CML4305") != std::string::npos);
    CHECK(rig.module->generation == 2);
    CHECK(rig.module->batches.size() == 1);
    CHECK_FALSE(rig.module->hooked.empty());
    CHECK(rig.service->generation() == 2);
    CHECK(rig.events->count("patch_reverted") == 0);
    CHECK(rig.events->diag_ids().back() == "CML5851");

    rig.hooks_status = 0;
    Result<Value> ok = revert_with(rig, "last");
    REQUIRE_MESSAGE(ok.has_value(), ok.error().format());
    CHECK(ok->find("reverted")->items()[0].get_integer("patches") == 2);
    CHECK(rig.module->generation == 0);
    CHECK(rig.service->generation() == 0);
}

TEST_CASE("revert: arguments are validated; a module or process that does not match has nothing to revert") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    Result<Value> bad = revert_with(rig, "everything");
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().id() == "CML5853");
    Value args = Value::object();
    args.set("pid", Value::integer(kPid + 1));
    Result<Value> other = rig.service->revert(args);
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().id() == "CML5850");
    Value named = Value::object();
    named.set("module", Value::string("app.exe"));
    named.set("scope", Value::string("last"));
    CHECK(rig.service->revert(named).has_value());
    CHECK(rig.module->generation == 1);
}

TEST_CASE("revert last means the newest reload: a module that reload did not touch keeps its older one") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.enable2();
    rig.option("narrow_hooks", Value::boolean(false));  // WP-25: identical code is not loaded again; this test is about batches
    // Reload 1 patches both processes ...
    rig.changed_on(*rig.module);
    rig.changed_on(*rig.module2);
    REQUIRE(rig.reload().has_value());
    REQUIRE(rig.module->batches.size() == 1);
    REQUIRE(rig.module2->batches.size() == 1);
    // ... reload 2 only the first.
    rig.changed();
    Value only_first = Value::object();
    only_first.set("pid", Value::integer(kPid));
    REQUIRE(rig.service->reload(only_first).has_value());
    REQUIRE(rig.module->batches.size() == 2);
    CHECK(rig.module->batches[1].reload_id > rig.module->batches[0].reload_id);
    CHECK(rig.module->batches[0].reload_id == rig.module2->batches[0].reload_id);

    Result<Value> r = revert_with(rig, "last");  // no pid, no module
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    REQUIRE(r->find("reverted")->items().size() == 1);  // the second process was not part of reload 2
    CHECK(r->find("reverted")->items()[0].get_integer("pid") == kPid);
    CHECK(rig.module->batches.size() == 1);
    CHECK(rig.module2->batches.size() == 1);  // intact
    CHECK(rig.module2->generation == 1);
    CHECK_FALSE(rig.module2->hooked.empty());

    // The next `last` is reload 1, in both processes.
    Result<Value> again = revert_with(rig, "last");
    REQUIRE_MESSAGE(again.has_value(), again.error().format());
    CHECK(again->find("reverted")->items().size() == 2);
    CHECK(rig.module->batches.empty());
    CHECK(rig.module2->batches.empty());
    CHECK(rig.service->generation() == 0);
}

TEST_CASE("revert across processes: a refusal in one process still reports the other as reverted, and a retry does not undo it again (CML5854)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.enable2();
    rig.changed_on(*rig.module);
    rig.changed_on(*rig.module2);
    REQUIRE(rig.reload().has_value());
    const std::size_t hook_requests = rig.seen<ipc::InstallHooks>().size();

    rig.hooks_status2 = 4305;  // a thread of the second process would not leave the function
    Result<Value> r = revert_with(rig, "all");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    REQUIRE(r->find("reverted")->items().size() == 1);
    CHECK(r->find("reverted")->items()[0].get_integer("pid") == kPid);
    CHECK(r->get_bool("partial"));
    REQUIRE(r->find("failed") != nullptr);
    REQUIRE(r->find("failed")->items().size() == 1);
    CHECK(r->find("failed")->items()[0].get_integer("pid") == kPid + 1);
    CHECK(r->find("failed")->items()[0].get_string("id") == "CML5851");
    CHECK(r->get_string("diag") == "CML5854");
    CHECK(rig.events->diag_ids().back() == "CML5854");
    CHECK(rig.module->batches.empty());
    CHECK(rig.module2->batches.size() == 1);
    CHECK(rig.module2->generation == 1);
    CHECK(rig.service->generation() == 1);

    // The retry only touches what is still applied: the first process is not asked again.
    rig.hooks_status2 = 0;
    const std::size_t before_retry = rig.seen<ipc::InstallHooks>().size();
    Result<Value> retry = revert_with(rig, "all");
    REQUIRE_MESSAGE(retry.has_value(), retry.error().format());
    REQUIRE(retry->find("reverted")->items().size() == 1);
    CHECK(retry->find("reverted")->items()[0].get_integer("pid") == kPid + 1);
    CHECK(retry->find("failed") == nullptr);
    CHECK(rig.seen<ipc::InstallHooks>().size() == before_retry + 1);
    CHECK(before_retry == hook_requests + 2);
    CHECK(rig.service->generation() == 0);
    CHECK(rig.module2->batches.empty());
}

TEST_CASE("revert across processes: when every module fails the error is the first one, with the count") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.enable2();
    rig.changed_on(*rig.module);
    rig.changed_on(*rig.module2);
    REQUIRE(rig.reload().has_value());
    rig.hooks_status = 4305;
    rig.hooks_status2 = 4305;
    Result<Value> r = revert_with(rig, "all");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5851");
    CHECK(r.error().message.find("2 of 2 modules failed") != std::string::npos);
    CHECK(rig.module->batches.size() == 1);
    CHECK(rig.module2->batches.size() == 1);
}

TEST_CASE("revert: the reverted patches are un-committed in the agent, newest first; an agent that refuses that costs a warning, not the revert (CML5855)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    const auto loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(loads.size() == 2);
    const std::uint64_t base1 = loads[0].candidates[0].image_base;
    const std::uint64_t base2 = loads[1].candidates[0].image_base;

    // last: only patch 2's image
    REQUIRE(revert_with(rig, "last").has_value());
    auto releases = rig.seen<ipc::ReleaseRange>();
    REQUIRE(releases.size() == 1);
    CHECK(releases[0].mode == ipc::ReleaseMode::Uncommit);
    CHECK(releases[0].base == base2);

    // all: the rest (patch 1)
    rig.uncommit_status = 5201;  // an agent that does not know the mode
    Result<Value> r = revert_with(rig, "all");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    releases = rig.seen<ipc::ReleaseRange>();
    REQUIRE(releases.size() == 2);
    CHECK(releases[1].mode == ipc::ReleaseMode::Uncommit);
    CHECK(releases[1].base == base1);
    CHECK(rig.module->batches.empty());  // the revert itself went through
    bool warned = false;
    for (const Event& e : rig.events->events) {
        warned = warned || (e.name == "diag" && e.body.get_string("id") == "CML5855" && e.body.get_string("severity") == "warning");
    }
    CHECK(warned);
}

TEST_CASE("revert injection (WP-43): the answers of the agent's stages revert-repoint, revert-restore and revert-uncommit take the revert's error paths") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    const std::uint64_t live = rig.module->hooked.at(kModuleBase + 0x1010);

    // revert-repoint: `last` re-points compute_value to patch 1; the agent refuses inside its window, nothing changes.
    rig.hooks_status = ipc::fault::ids::kAgentRevertRepoint;
    Result<Value> refused = revert_with(rig, "last");
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().id() == "CML5851");
    CHECK(refused.error().message.find("CML4658") != std::string::npos);
    CHECK(rig.module->batches.size() == 2);
    CHECK(rig.module->hooked.at(kModuleBase + 0x1010) == live);
    CHECK(rig.module->generation == 2);
    rig.hooks_status = 0;
    REQUIRE(revert_with(rig, "last").has_value());  // the next revert works
    CHECK(rig.module->batches.size() == 1);

    // revert-restore: `all` restores the original bytes; refused, nothing changes.
    rig.hooks_status = ipc::fault::ids::kAgentRevertRestore;
    refused = revert_with(rig, "all");
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().id() == "CML5851");
    CHECK(refused.error().message.find("CML4659") != std::string::npos);
    CHECK(rig.module->batches.size() == 1);
    CHECK(rig.events->count("patch_reverted") == 1);

    // revert-uncommit: the revert goes through, the un-commit failure is the warning CML5855.
    rig.hooks_status = 0;
    rig.uncommit_status = ipc::fault::ids::kAgentRevertUncommit;
    Result<Value> ok = revert_with(rig, "all");
    REQUIRE_MESSAGE(ok.has_value(), ok.error().format());
    CHECK(rig.module->batches.empty());
    CHECK(rig.module->hooked.empty());
    bool warned = false;
    for (const Event& e : rig.events->events) {
        warned = warned || (e.name == "diag" && e.body.get_string("id") == "CML5855" && e.body.get_string("message").find("CML4660") != std::string::npos);
    }
    CHECK(warned);
}

TEST_CASE("revert: a module that is no longer loaded is refused (CML5856) and its stale patch list is dropped") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    const std::size_t hook_requests = rig.seen<ipc::InstallHooks>().size();
    ipc::ModuleUnloaded unloaded;
    unloaded.module = {kModuleBase, 0x4000, rig.exe};
    rig.session.on_message(unloaded);
    rig.link->publish(rig.session);

    Result<Value> r = revert_with(rig, "all");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5856");
    CHECK(rig.seen<ipc::InstallHooks>().size() == hook_requests);  // nothing was written into whatever is there now
    CHECK(rig.module->batches.empty());
    CHECK(rig.module->hooked.empty());
    // Nothing is left to revert afterwards.
    Result<Value> again = revert_with(rig, "all");
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().id() == "CML5850");
}

TEST_CASE("revert: one deadline for the whole command; a spent deadline stops before a step and changes nothing (CML5858)") {
    QuietLogs quiet;
    {
        Rig rig;
        rig.enable();
        apply_two_patches(rig);
        // revert_module directly with a deadline that has passed: the re-point of the last revert is not even sent.
        RevertOptions options;
        options.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        const std::size_t hook_requests = rig.seen<ipc::InstallHooks>().size();
        Result<RevertReport> r = revert_module(*rig.link, *rig.module, RevertScope::Last, options);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5858");
        CHECK(rig.seen<ipc::InstallHooks>().size() == hook_requests);
        CHECK(rig.module->batches.size() == 2);
        CHECK(rig.module->generation == 2);
    }
    {
        // The command's timeout_ms caps the wait for an agent that never answers (hooks_timeout_ms alone would be 30 s).
        Rig rig;
        rig.enable();
        rig.changed();
        REQUIRE(rig.reload().has_value());
        rig.answer_hooks = false;
        Value args = Value::object();
        args.set("scope", Value::string("all"));
        args.set("timeout_ms", Value::integer(300));
        const auto start = std::chrono::steady_clock::now();
        Result<Value> r = rig.service->revert(args);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        REQUIRE_MESSAGE(r.has_value(), r.error().format());
        CHECK(elapsed < 5000);
        bool unconfirmed = false;
        bool uncommit_out_of_time = false;
        for (const Event& e : rig.events->events) {
            unconfirmed = unconfirmed || (e.name == "diag" && e.body.get_string("id") == "CML5852");
            uncommit_out_of_time = uncommit_out_of_time || (e.name == "diag" && e.body.get_string("id") == "CML5855");
        }
        CHECK(unconfirmed);
        CHECK(uncommit_out_of_time);  // the spent deadline reaches the later steps too
    }
}

TEST_CASE("events: patch_reverted carries pid, module and the generation after the revert") {
    const Event e = make_patch_reverted_event(4711, "app.exe", 3);
    CHECK(e.name == "patch_reverted");
    CHECK(e.body.get_string("event") == "patch_reverted");
    CHECK(e.body.get_integer("pid") == 4711);
    CHECK(e.body.get_string("module") == "app.exe");
    CHECK(e.body.get_integer("generation") == 3);
}

TEST_CASE("revert: in synchronised mode an unconfirmed request is a warning, and the broker's state still goes back") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(rig.reload().has_value());
    rig.answer_hooks = false;  // the application does not reach SyncPoint()
    rig.option("hooks_timeout_ms", Value::integer(100));
    Result<Value> r = revert_with(rig, "all");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(rig.module->generation == 0);
    CHECK(rig.module->hooked.empty());
    bool warned = false;
    for (const Event& e : rig.events->events) {
        warned = warned || (e.name == "diag" && e.body.get_string("id") == "CML5852");
    }
    CHECK(warned);
}

TEST_CASE("control: revert is advertised and answers over the line protocol; patch_reverted is a known event") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    ProcessRegistry registry;
    registry.update(rig.session);
    std::set<std::string> subscribed;
    ControlContext context;
    context.version = "0.1.0";
    context.registry = &registry;
    context.service = rig.service.get();
    context.subscribe = [&](const std::set<std::string>& names) { subscribed = names; };
    const std::vector<std::string> caps = broker_capabilities(context);
    CHECK(std::find(caps.begin(), caps.end(), "revert") != caps.end());
    const auto call = [&](const std::string& line) {
        Result<Value> parsed = ipc::json::parse(handle_control_line(line, context));
        REQUIRE(parsed.has_value());
        return *parsed;
    };
    const Value done = call(R"({"id":1,"cmd":"revert","args":{"scope":"last"}})");
    REQUIRE_MESSAGE(done.get_bool("ok"), ipc::json::serialize(done));
    CHECK(done.find("result")->find("reverted")->items()[0].get_integer("generation") == 1);
    CHECK(call(R"({"id":2,"cmd":"status"})").find("result")->get_integer("generation") == 1);
    CHECK(call(R"({"id":3,"cmd":"subscribe","args":{"events":["patch_reverted"]}})").get_bool("ok"));
    CHECK(subscribed == std::set<std::string>{"patch_reverted"});
    const Value bad = call(R"({"id":4,"cmd":"revert","args":{"scope":"x"}})");
    CHECK_FALSE(bad.get_bool("ok"));
    CHECK(bad.find("diag")->get_string("id") == "CML5853");
}

TEST_CASE("reload: failures surface as diag events with the stage's own stable id") {
    QuietLogs quiet;
    SUBCASE("compile error: CML2200, nothing reaches the agent, the baseline is not advanced") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.fail_compile = true;
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML2200");
        CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML2200"});
        CHECK(rig.requests.empty());
        // WP-17: start, then error with the diagnostic's id and a one-line text for the application's hook.
        REQUIRE(rig.compile_events.size() == 2);
        CHECK(rig.compile_events[0].phase == ipc::CompilePhase::Start);
        CHECK(rig.compile_events[1].phase == ipc::CompilePhase::Error);
        CHECK(rig.compile_events[1].diag == 2200);
        CHECK_FALSE(rig.compile_events[1].text.empty());
        CHECK(rig.compile_events[1].text.find('\n') == std::string::npos);
        CHECK(rig.link_calls == 0);
        CHECK(rig.module->index->accepted_for_testing().empty());  // compile failed: nothing was accepted at all
    }
    SUBCASE("an unresolvable symbol: CML3200 from the planner, before anything is linked") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.object = make_object({}, false, "no_such_function_anywhere");
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML3200");
        CHECK(r.error().message.find("no_such_function_anywhere") != std::string::npos);
        CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML3200"});
        CHECK(rig.link_calls == 0);
        CHECK(rig.requests.empty());
        const auto accepted = rig.module->index->accepted_for_testing();
        REQUIRE(accepted.size() == 1);
        CHECK(accepted[0].empty());  // the file stays "changed": the next reload processes it again
    }
    SUBCASE("LoadPatch refused: the agent's CML4204 is the id, no hooks are installed, nothing to unload") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.load_status = 4204;
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML4204");
        CHECK(r.error().message.find("LoadLibraryExW failed") != std::string::npos);
        CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML4204"});
        CHECK(rig.seen<ipc::InstallHooks>().empty());
        CHECK(rig.seen<ipc::ReleaseRange>().empty());
        CHECK_FALSE(rig.module->is_hooked(kModuleBase + 0x1010));
        CHECK(rig.module->generation == 0);
    }
    SUBCASE("ApplyFixups refused: the loaded patch is unloaded again") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.fixups_status = 4207;
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML4207");
        const auto unloads = rig.seen<ipc::ReleaseRange>();
        REQUIRE(unloads.size() == 1);
        CHECK(unloads[0].mode == ipc::ReleaseMode::UnloadPatch);
        CHECK(unloads[0].base == rig.seen<ipc::LoadPatch>()[0].candidates[0].image_base);
        CHECK(rig.seen<ipc::InstallHooks>().empty());
    }
    SUBCASE("InstallHooks refused: CML4301 from the agent, the patch is unloaded, the hook table is unchanged") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.hooks_status = 4301;
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML4301");
        CHECK(rig.seen<ipc::ReleaseRange>().size() == 1);
        CHECK_FALSE(rig.module->is_hooked(kModuleBase + 0x1010));
        CHECK(rig.module->generation == 0);
        CHECK(rig.events->count("patch_applied") == 0);
    }
    SUBCASE("a status that is no diagnostic id falls back to CML5307") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.load_status = 12;
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5307");
    }
}

// WP-35: the first compiler error's position comes from the parsed ToolDiagnostic.
TEST_CASE("reload: a compile error carries file, line and column on the diag event and in the control answer (WP-35)") {
    QuietLogs quiet;
    const auto error_at = [](const char* file, int line, int column, toolchain::Severity severity = toolchain::Severity::Error) {
        toolchain::ToolDiagnostic d;
        d.severity = severity;
        d.file = file;
        d.line = line;
        d.column = column;
        d.code = "C2059";
        d.message = "syntax error: ';'";
        return d;
    };
    const auto find_diag = [](Rig& rig) -> Value {
        for (const Event& e : rig.events->events) {
            if (e.name == "diag" && e.body.get_string("id") == "CML2200") {
                return e.body;
            }
        }
        return Value();
    };
    SUBCASE("file, line and column of the FIRST error (a warning before it is skipped)") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.fail_compile = true;
        rig.compile_errors = {error_at("C:\\proj\\logic.cpp", 3, 1, toolchain::Severity::Warning), error_at("C:\\proj\\logic.cpp", 12, 15),
                              error_at("C:\\proj\\other.cpp", 99, 2)};
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().file == "C:\\proj\\logic.cpp");
        CHECK(r.error().line == 12);
        CHECK(r.error().column == 15);
        const Value event = find_diag(rig);
        REQUIRE(event.is_object());
        CHECK(event.get_string("file") == "C:\\proj\\logic.cpp");
        CHECK(event.get_integer("line") == 12);
        CHECK(event.get_integer("column") == 15);
        // Nothing that existed changed: the text is the same one-line message with the compiler's line appended.
        CHECK(event.get_string("message").find("First error: C:\\proj\\logic.cpp(12,15): error C2059") != std::string::npos);
        // The control answer carries the same fields in `diag`, and the broker advertises the capability.
        ProcessRegistry registry;
        registry.update(rig.session);
        ControlContext context;
        context.version = "0.1.0";
        context.registry = &registry;
        context.service = rig.service.get();
        const std::vector<std::string> caps = broker_capabilities(context);
        CHECK(std::find(caps.begin(), caps.end(), "diag-locations") != caps.end());
        rig.changed();
        Result<Value> answer = ipc::json::parse(handle_control_line(R"({"id":1,"cmd":"reload","args":{"timeout_ms":30000}})", context));
        REQUIRE(answer.has_value());
        REQUIRE_FALSE(answer->get_bool("ok"));
        const Value* diag = answer->find("diag");
        REQUIRE(diag != nullptr);
        CHECK(diag->get_string("id") == "CML2200");
        CHECK(diag->get_string("file") == "C:\\proj\\logic.cpp");
        CHECK(diag->get_integer("line") == 12);
        CHECK(diag->get_integer("column") == 15);
    }
    SUBCASE("cl prints no column: `file` and `line` only") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.fail_compile = true;
        rig.compile_errors = {error_at("C:\\proj\\logic.cpp", 12, 0)};
        REQUIRE_FALSE(rig.reload().has_value());
        const Value event = find_diag(rig);
        CHECK(event.get_integer("line") == 12);
        CHECK(event.find("column") == nullptr);
    }
    SUBCASE("a relative file name is resolved against the directory the compiler ran in, and normalised") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.fail_compile = true;
        rig.compile_errors = {error_at("..\\src\\logic.cpp", 7, 0)};
        REQUIRE_FALSE(rig.reload().has_value());
        const Value event = find_diag(rig);
        CHECK(event.get_string("file") == "C:\\proj\\src\\logic.cpp");
        CHECK(event.get_integer("line") == 7);
    }
    SUBCASE("no absolute path can be formed: no location, so the clients parse the text") {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.fail_compile = true;
        rig.compile_cwd.clear();  // the compiler's directory is unknown
        rig.compile_errors = {error_at("src\\logic.cpp", 7, 0)};
        REQUIRE_FALSE(rig.reload().has_value());
        const Value event = find_diag(rig);
        REQUIRE(event.is_object());
        CHECK(event.find("file") == nullptr);
        CHECK(event.find("line") == nullptr);
    }
    SUBCASE("no location when the compiler named none (a command-line error), or no error was parsed") {
        for (int variant = 0; variant < 2; ++variant) {
            Rig rig;
            rig.enable();
            rig.changed();
            rig.fail_compile = true;
            if (variant == 0) {
                toolchain::ToolDiagnostic d;
                d.tool = "cl";
                d.code = "D8003";
                d.message = "missing source filename";
                rig.compile_errors = {d};
            }
            Result<Value> r = rig.reload();
            REQUIRE_FALSE(r.has_value());
            CHECK(r.error().file.empty());
            CHECK(r.error().line == 0);
            const Value event = find_diag(rig);
            REQUIRE(event.is_object());
            CHECK(event.find("file") == nullptr);
            CHECK(event.find("line") == nullptr);
            CHECK(event.find("column") == nullptr);
        }
    }
}

TEST_CASE("reload: synchronised mode - no HooksInstalled in time is CML5309 and the patch stays loaded") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.answer_hooks = false;  // the application has not reached SyncPoint()
    rig.option("hooks_timeout_ms", Value::integer(150));
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5309");
    CHECK(rig.seen<ipc::InstallHooks>().size() == 1);
    CHECK(rig.seen<ipc::ReleaseRange>().empty());  // the hooks may still be applied: unloading would crash the process
    CHECK(rig.module->is_hooked(kModuleBase + 0x1010));  // remembered, so the next reload re-points it
    CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML5309"});
}

TEST_CASE("reload: a LoadPatch that finds its range taken is relinked at another base (CML4203)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.load_collisions = 1;
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(rig.link_calls == 2);
    REQUIRE(rig.link_bases.size() == 2);
    CHECK(rig.link_bases[1] > rig.link_bases[0]);
    const auto loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(loads.size() == 2);
    CHECK(loads[1].candidates[0].image_base == rig.link_bases[1]);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 1);
    const Value* patches = r->find("patches");
    REQUIRE(patches != nullptr);
    CHECK(patches->items()[0].get_integer("load_attempts") == 2);
}

TEST_CASE("reload: once the attempts are used up the collision is reported") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.load_collisions = 10;
    rig.option("max_load_attempts", Value::integer(2));
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML4203");
    CHECK(rig.link_calls == 2);
}

TEST_CASE("reload: the agent disconnecting mid-reload ends it with CML5317") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.close_on_load = true;
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5317");
}

TEST_CASE("reload: no enabled module is CML5300; arguments are validated") {
    QuietLogs quiet;
    Rig rig;  // nothing enabled
    Result<Value> none = rig.reload();
    REQUIRE_FALSE(none.has_value());
    CHECK(none.error().id() == "CML5300");
    CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML5300"});

    Value bad = Value::object();
    bad.set("pid", Value::string("x"));
    Result<Value> r = rig.service->reload(bad);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5311");

    rig.enable();
    Value other_pid = Value::object();
    other_pid.set("pid", Value::integer(kPid + 1));
    Result<Value> miss = rig.service->reload(other_pid);
    REQUIRE_FALSE(miss.has_value());
    CHECK(miss.error().id() == "CML5300");
    Value other_module = Value::object();
    other_module.set("module", Value::string("other.dll"));
    CHECK(rig.service->reload(other_module).error().id() == "CML5300");
    Value by_name = Value::object();
    by_name.set("module", Value::string("APP.EXE"));
    rig.unchanged();
    CHECK(rig.service->reload(by_name).has_value());
}

TEST_CASE("reload: a second reload while one runs is refused with CML5304") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    rig.compile_hook = [&] {
        std::unique_lock<std::mutex> lock(m);
        entered = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
    };
    Result<Value> first = Diag::make(5300, "unset", "");
    std::thread worker([&] { first = rig.reload(); });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return entered; });
    }
    CHECK(rig.service->reload_running());
    Result<Value> second = rig.reload();
    REQUIRE_FALSE(second.has_value());
    CHECK(second.error().id() == "CML5304");
    {
        std::lock_guard<std::mutex> lock(m);
        release = true;
    }
    cv.notify_all();
    worker.join();
    CHECK(first.has_value());
    CHECK_FALSE(rig.service->reload_running());
}

TEST_CASE("reload: a deadline that has passed stops the pipeline with CML5302 before the next stage") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.compile_hook = [] { std::this_thread::sleep_for(std::chrono::milliseconds(80)); };
    Result<Value> r = rig.reload(40);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5302");
    CHECK(rig.requests.empty());
}

TEST_CASE("narrowing can be switched off at run time; options validate and report the previous value") {
    QuietLogs quiet;
    Rig rig;
    Value args = Value::object();
    args.set("name", Value::string("narrow_hooks"));
    args.set("value", Value::boolean(false));
    Result<Value> r = rig.service->set_option(args);
    REQUIRE(r.has_value());
    CHECK(r->find("previous")->as_bool() == true);
    CHECK_FALSE(rig.service->options().narrow_hooks);

    args.set("value", Value::integer(3));  // wrong type
    CHECK(rig.service->set_option(args).error().id() == "CML5311");
    args.set("name", Value::string("no_such_option"));
    Result<Value> unknown = rig.service->set_option(args);
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().id() == "CML5311");
    CHECK(unknown.error().message.find("narrow_hooks") != std::string::npos);  // lists the options
    Value bad_range = Value::object();
    bad_range.set("name", Value::string("reserve_blocks"));
    bad_range.set("value", Value::integer(1000));
    CHECK(rig.service->set_option(bad_range).error().id() == "CML5311");
    CHECK(rig.service->set_option(Value::object()).error().id() == "CML5311");
}

TEST_CASE("wait: returns when the index is loaded and no reload runs; a bad argument is refused") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    Value args = Value::object();
    args.set("for", Value::string("idle"));
    args.set("timeout_ms", Value::integer(5000));
    Result<Value> r = rig.service->wait(args);
    REQUIRE(r.has_value());
    CHECK(r->get_integer("modules") == 1);
    CHECK(r->find("failed")->items().empty());
    args.set("for", Value::string("everything"));
    CHECK(rig.service->wait(args).error().id() == "CML5311");
}

TEST_CASE("the index of a module whose PDB is missing fails with the PDB's own diagnostic, and reload says so") {
    QuietLogs quiet;
    Rig rig;
    std::filesystem::remove(std::filesystem::path(rig.dir.file("app.pdb")));
    ipc::Hello hello;
    hello.request_id = 1;
    hello.pid = kPid;
    rig.session.on_message(hello);
    ipc::ModuleList list;
    list.request_id = 2;
    list.modules.push_back({kModuleBase, 0x4000, rig.exe});
    rig.session.on_message(list);
    ipc::EnableModule enable_module;
    enable_module.request_id = 3;
    enable_module.path = rig.exe;
    rig.session.on_message(enable_module);
    rig.link->publish(rig.session);
    rig.service->on_session_changed(1);
    auto module = rig.service->module_state(1, rig.exe);
    REQUIRE(module != nullptr);
    CHECK(module->index->wait(20000));
    const IndexStatus status = module->index->status();
    CHECK(status.state == IndexState::Failed);
    REQUIRE(status.error.has_value());
    CHECK(status.error->code >= 1400);
    CHECK(status.error->code < 1500);  // cml_pdb's range
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == status.error->code);
}

TEST_CASE("WP-50: the module file is read in the background once the index is ready, the first reload uses that copy, and a drop releases it") {
    QuietLogs quiet;
    Rig rig;
    Value on = Value::object();
    on.set("name", Value::string("prefetch_module_image"));
    on.set("value", Value::boolean(true));
    REQUIRE(rig.service->set_option(on).has_value());
    rig.enable();
    std::shared_ptr<const pe::OwnedImage> prefetched;
    for (int i = 0; i < 500 && prefetched == nullptr; ++i) {
        prefetched = rig.module->image_slot->stored();
        if (prefetched == nullptr) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    REQUIRE_MESSAGE((prefetched != nullptr), "no background read within 10 s of the index being ready");

    // The reload compares with the copy read in the background: no second read.
    rig.changed();
    REQUIRE(rig.reload().has_value());
    CHECK((rig.module->image_slot->stored() == prefetched));
    CHECK(rig.module->image_slot->reads() == 1);
    const ModuleState::ImageRead again = rig.module->ensure_image(false);
    CHECK_FALSE(again.read_now);
    CHECK((again.image == prefetched));

    // Disabled: the state drops its copy, and a background read that comes late stores nothing.
    const std::shared_ptr<ModuleState> old = rig.module;
    ipc::DisableModule disable;
    disable.request_id = 9;
    disable.path = rig.exe;
    rig.session.on_message(disable);
    rig.link->publish(rig.session);
    rig.service->on_session_changed(1);
    CHECK((rig.service->module_state(1, rig.exe) == nullptr));
    CHECK((old->image_slot->stored() == nullptr));
    CHECK(old->image_slot->released());
    const ModuleState::ImageRead late = old->ensure_image(true);
    CHECK_FALSE(late.read_now);
    CHECK((late.image == nullptr));
    // A reload's own read still works (it compares, but keeps nothing on a released state).
    const ModuleState::ImageRead own = old->ensure_image(false);
    CHECK(own.read_now);
    CHECK((own.image != nullptr));
    CHECK((old->image_slot->stored() == nullptr));
}

TEST_CASE("WP-50 (review): a disable during the background read destroys the state on the disabling thread at once; the read keeps nothing") {
    QuietLogs quiet;
    // Declared before the rig: the service's reader thread may call the hook until the rig is gone.
    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    bool go = false;
    const auto release = [&] {
        {
            std::lock_guard<std::mutex> lock(m);
            go = true;
        }
        cv.notify_all();
    };
    Rig rig;
    // Whatever fails below (a REQUIRE leaves the test early), the reader is let go before the rig's destructor joins it; and it
    // never waits longer than 30 s on its own.
    struct Release {
        std::function<void()> f;
        ~Release() { f(); }
    } release_on_exit{release};
    rig.option("prefetch_module_image", Value::boolean(true));
    rig.service->set_prefetch_hook_for_testing([&] {
        std::unique_lock<std::mutex> lock(m);
        entered = true;
        cv.notify_all();
        cv.wait_for(lock, std::chrono::seconds(30), [&] { return go; });
    });
    rig.enable();
    {
        std::unique_lock<std::mutex> lock(m);
        REQUIRE_MESSAGE(cv.wait_for(lock, std::chrono::seconds(10), [&] { return entered; }), "the background read did not start");
    }
    // The reader is about to read (it waits in the hook). It holds the slot, not the state.
    const std::weak_ptr<ModuleState> weak = rig.module;
    const std::weak_ptr<ModuleIndex> index = rig.module->index;
    const std::shared_ptr<ModuleImageSlot> slot = rig.module->image_slot;
    rig.module.reset();
    ipc::DisableModule disable;
    disable.request_id = 9;
    disable.path = rig.exe;
    rig.session.on_message(disable);
    rig.link->publish(rig.session);
    rig.service->on_session_changed(1);
    CHECK(weak.expired());   // destroyed here, by the disabling thread, while the read is still pending
    CHECK(index.expired());  // its index joined and its PDB released with it
    CHECK(slot->released());
    release();
    // The read finds the slot released: it reads nothing and stores nothing.
    for (int i = 0; i < 50; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(slot->reads() == 0);
    CHECK((slot->stored() == nullptr));
    rig.service->set_prefetch_hook_for_testing(nullptr);
}

TEST_CASE("WP-50 (review): the background read is queued once per state, on the change into Ready") {
    QuietLogs quiet;
    std::atomic<int> reads{0};
    Rig rig;
    rig.option("prefetch_module_image", Value::boolean(true));
    rig.service->set_prefetch_hook_for_testing([&] { ++reads; });
    rig.enable();
    for (int i = 0; i < 500 && rig.module->image_slot->stored() == nullptr; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE((rig.module->image_slot->stored() != nullptr));
    // Later reloads queue no further read, and the reload uses the copy (the guard also holds should Ready be reported again).
    rig.changed();
    REQUIRE(rig.reload().has_value());
    rig.unchanged();
    REQUIRE(rig.reload().has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(reads.load() == 1);
    CHECK(rig.module->image_slot->reads() == 1);
    rig.service->set_prefetch_hook_for_testing(nullptr);
}

TEST_CASE("WP-50 (review): a reload of a released state reads the module file once for all of its units") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.option("narrow_hooks", Value::boolean(false));  // both units patch
    // The state is released while a reload runs on it (disabled meanwhile): nothing is stored, so each unit used to read again.
    rig.module->release_image();
    rig.changed_both();
    rig.second_object = make_object();
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    REQUIRE(rig.module->batches.size() == 1);
    CHECK(rig.module->batches[0].patches.size() == 2);
    CHECK(rig.module->image_slot->reads() == 1);
    CHECK((rig.module->image_slot->stored() == nullptr));
}

TEST_CASE("WP-50 (review): the units of a reload share the stored copy: one read for two units, none for the next reload") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.option("narrow_hooks", Value::boolean(false));
    rig.changed_both();
    rig.second_object = make_object();
    REQUIRE(rig.reload().has_value());
    CHECK(rig.module->image_slot->reads() == 1);
    rig.changed();
    REQUIRE(rig.reload().has_value());
    CHECK(rig.module->image_slot->reads() == 1);
}

TEST_CASE("WP-50: a module file that cannot be read is reported by the read, not stored") {
    ModuleState state;
    state.path = "C:\\no\\such\\dir\\missing_module.exe";
    const ModuleState::ImageRead background = state.ensure_image(true);
    CHECK(background.read_now);
    CHECK((background.image == nullptr));
    CHECK(background.error.has_value());
    CHECK((state.image_slot->stored() == nullptr));
}

TEST_CASE("disabling a module or losing the agent drops its state") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    CHECK(rig.service->index_status(1, rig.exe).has_value());
    ipc::DisableModule disable;
    disable.request_id = 9;
    disable.path = rig.exe;
    rig.session.on_message(disable);
    rig.link->publish(rig.session);
    rig.service->on_session_changed(1);
    CHECK_FALSE(rig.service->index_status(1, rig.exe).has_value());
    CHECK(rig.service->module_state(1, rig.exe) == nullptr);
    rig.service->detach(1);
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5300");
}

TEST_CASE("WP-55 (R-62): the inline-site verdicts kept for a module go with its state: an unload drops them, the next instance starts empty") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    std::shared_ptr<ModuleState> state = rig.service->module_state(1, rig.exe);
    REQUIRE(state != nullptr);
    pdb::PdbId image;
    {
        Result<std::shared_ptr<const pdb::PdbIndex>> mapped = state->index->acquire_pdb();
        REQUIRE(mapped.has_value());
        image = (*mapped)->id();
    }
    REQUIRE_FALSE(image.is_zero());
    bind::CachedInlineVerdict verdict;
    verdict.proc_rva = 0x1000;
    verdict.proc_name = "f";
    state->inline_verdicts.store(image, 0, 1, verdict);
    REQUIRE(state->inline_verdicts.size() == 1);
    CHECK(state->inline_verdicts.find(image, 0, 1, 0x1000, "f").has_value());

    // FreeLibrary: the service drops the state, and with it the verdicts (nothing else holds it).
    ipc::ModuleUnloaded unloaded;
    unloaded.module = {kModuleBase, 0x4000, rig.exe};
    rig.session.on_message(unloaded);
    rig.link->publish(rig.session);
    rig.service->on_session_changed(1);
    CHECK(rig.service->module_state(1, rig.exe) == nullptr);
    const std::weak_ptr<ModuleState> gone = state;
    state.reset();
    rig.module.reset();
    CHECK(gone.expired());

    // Loaded and enabled again: a new state whose cache is empty, although the image is the same file.
    rig.enable();
    const std::shared_ptr<ModuleState> again = rig.service->module_state(1, rig.exe);
    REQUIRE(again != nullptr);
    CHECK(again->inline_verdicts.size() == 0);
    CHECK_FALSE(again->inline_verdicts.find(image, 0, 1, 0x1000, "f").has_value());
}

TEST_CASE("the PDB index can be released and mapped again (ADR-0017)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    CHECK(rig.module->index->pdb() != nullptr);
    rig.module->index->release_pdb();
    CHECK(rig.module->index->pdb() == nullptr);
    // A reload maps it again by itself ...
    rig.unchanged();
    CHECK(rig.reload().has_value());
    CHECK(rig.module->index->pdb() != nullptr);
    // ... and with the option set it lets go when it is done.
    rig.option("release_pdb_after_reload", Value::boolean(true));
    CHECK(rig.reload().has_value());
    CHECK(rig.module->index->pdb() == nullptr);
}

namespace {

// WP-62: runs `run` when the scope ends, also when a REQUIRE leaves the test early.
class ScopeExit {
public:
    explicit ScopeExit(std::function<void()> run) : run_(std::move(run)) {}
    ~ScopeExit() {
        if (run_) {
            run_();
        }
    }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

private:
    std::function<void()> run_;
};

// WP-62: joins the scripted agent's hook threads (Rig::on_arm) when the scope ends. Declared after the locals a hook captures, so
// the hooks have returned before those locals go (~Rig would join them only after every local of the test is gone).
struct HookThreadsJoined {
    Rig& rig;
    ~HookThreadsJoined() { rig.join_agent_threads(); }
};

// WP-62: joins a thread a test started, also when a REQUIRE leaves the test early (a joinable std::thread terminates the binary).
struct JoinOnExit {
    std::thread& thread;
    ~JoinOnExit() {
        if (thread.joinable()) {
            thread.join();
        }
    }
};

// WP-62: a test that would hang ends the binary with a message after `limit` instead (the threads that hang cannot be joined).
class HangWatchdog {
public:
    HangWatchdog(std::chrono::seconds limit, const char* what) : what_(what) {
        thread_ = std::thread([this, limit] {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!cv_.wait_for(lock, limit, [this] { return done_; })) {
                std::fprintf(stderr, "FAILED (hang): %s did not finish within %lld s\n", what_, static_cast<long long>(limit.count()));
                std::fflush(stderr);
                std::_Exit(3);
            }
        });
    }
    ~HangWatchdog() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    HangWatchdog(const HangWatchdog&) = delete;
    HangWatchdog& operator=(const HangWatchdog&) = delete;

private:
    const char* what_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread thread_;
};

}  // namespace

// ---- failure injection (WP-28, ADR-0035) -----------------------------------------------------------------------

#if defined(CML_FAULT_INJECTION)

namespace {

Value inject_args(const std::string& stage, int count = 0, int pid = 0) {
    Value args = Value::object();
    args.set("stage", Value::string(stage));
    if (count != 0) {
        args.set("count", Value::integer(count));
    }
    if (pid != 0) {
        args.set("pid", Value::integer(pid));
    }
    return args;
}

}  // namespace

TEST_CASE("fault injection: each stage of the broker fails with its own id, undoes nothing it did not do, and the next reload succeeds") {
    QuietLogs quiet;
    struct Case {
        const char* stage;
        const char* id;
        int link_calls;     // linker runs of the failed reload
        bool sent_load;     // LoadPatch reached the agent
    };
    const Case cases[] = {
        {"pdb-load", "CML5963", 0, false},          {"change-detection", "CML5964", 0, false}, {"compile", "CML5965", 0, false},
        {"bind-plan", "CML5966", 0, false},         {"link", "CML5967", 0, false},             {"pre-apply", "CML5968", 1, false},
        {"send-patch", "CML5969", 1, false},
    };
    for (const Case& c : cases) {
        CAPTURE(c.stage);
        Rig rig;
        rig.enable();
        rig.changed();
        Result<Value> armed = inject_failure(*rig.service, inject_args(c.stage));
        REQUIRE_MESSAGE(armed.has_value(), armed.error().format());
        CHECK(armed->get_bool("armed"));
        CHECK(armed->get_string("stage") == c.stage);
        CHECK(armed->get_string("side") == "broker");

        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == c.id);
        CHECK(r.error().message.find(c.stage) != std::string::npos);
        CHECK_FALSE(r.error().what_to_do.empty());
        CHECK(rig.events->diag_ids() == std::vector<std::string>{c.id});
        CHECK(rig.link_calls == c.link_calls);
        CHECK(rig.seen<ipc::LoadPatch>().empty());  // nothing was loaded, so nothing is left in the application
        CHECK(rig.seen<ipc::InstallHooks>().empty());
        CHECK_FALSE(rig.module->is_hooked(kModuleBase + 0x1010));
        CHECK(rig.module->generation == 0);
        CHECK(rig.events->count("patch_applied") == 0);
        CHECK(rig.faults_left(c.stage) == 0);  // used up

        // Without injection the very same reload succeeds.
        Result<Value> again = rig.reload();
        REQUIRE_MESSAGE(again.has_value(), again.error().format());
        CHECK(again->get_integer("patched") == 1);
        CHECK(rig.module->is_hooked(kModuleBase + 0x1010));
        CHECK(rig.module->generation == 1);
        CHECK(rig.events->count("patch_applied") == 1);
    }
}

TEST_CASE("fault injection: the compile stage tells the application's compile-error hook; send-patch leaves the linked DLL unused") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(inject_failure(*rig.service, inject_args("compile")).has_value());
    REQUIRE_FALSE(rig.reload().has_value());
    REQUIRE(rig.compile_events.size() == 2);
    CHECK(rig.compile_events[0].phase == ipc::CompilePhase::Start);
    CHECK(rig.compile_events[1].phase == ipc::CompilePhase::Error);
    CHECK(rig.compile_events[1].diag == 5965);
    CHECK(rig.compile_calls == 0);  // the failure comes before the compiler runs
}

TEST_CASE("fault injection: count passes fail, then the stage disarms itself; none disarms at once; re-arming replaces") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    Result<Value> armed = inject_failure(*rig.service, inject_args("link", 2));
    REQUIRE(armed.has_value());
    CHECK(armed->get_integer("count") == 2);
    CHECK(rig.service->faults().armed(ipc::fault::Stage::Link) == 2);
    CHECK(rig.reload().error().id() == "CML5967");
    CHECK(rig.service->faults().armed(ipc::fault::Stage::Link) == 1);
    CHECK(rig.reload().error().id() == "CML5967");
    CHECK(rig.reload().has_value());  // used up

    rig.changed();
    REQUIRE(inject_failure(*rig.service, inject_args("compile")).has_value());
    Result<Value> none = inject_failure(*rig.service, inject_args("none"));
    REQUIRE(none.has_value());
    CHECK_FALSE(none->get_bool("armed"));
    CHECK(rig.service->faults().armed(ipc::fault::Stage::Compile) == 0);
    CHECK(rig.reload().has_value());

    REQUIRE(inject_failure(*rig.service, inject_args("link", 5)).has_value());
    REQUIRE(inject_failure(*rig.service, inject_args("link", 1)).has_value());
    CHECK(rig.service->faults().armed(ipc::fault::Stage::Link) == 1);
}

TEST_CASE("fault injection: pid selects the process whose reloads fail") {
    QuietLogs quiet;
    {
        Rig rig;
        rig.enable();
        rig.changed();
        REQUIRE(inject_failure(*rig.service, inject_args("link", 1, static_cast<int>(kPid) + 99)).error().id() == "CML5961");  // no such process
        // Armed for another pid than the one that reloads: no effect on this process.
        REQUIRE(rig.service->faults().arm(ipc::fault::Stage::Link, 1, kPid + 99).has_value());
        CHECK(rig.reload().has_value());
        CHECK(rig.service->faults().armed(ipc::fault::Stage::Link) == 1);  // still armed for the other process
    }
    {
        Rig rig;
        rig.enable();
        rig.changed();
        REQUIRE(inject_failure(*rig.service, inject_args("link", 1, static_cast<int>(kPid))).has_value());
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5967");
    }
}

TEST_CASE("fault injection: a stage of the agent is armed through ArmFault in every connected agent; a refusal is CML5962") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    for (const char* stage : {"reservation", "patch-load", "hook-install", "post-patch-hooks"}) {
        CAPTURE(stage);
        rig.requests.clear();
        Result<Value> r = inject_failure(*rig.service, inject_args(stage, 3));
        REQUIRE_MESSAGE(r.has_value(), r.error().format());
        CHECK(r->get_string("side") == "agent");
        CHECK(r->find("processes")->items().size() == 1);
        const auto arms = rig.seen<ipc::ArmFault>();
        REQUIRE(arms.size() == 1);
        CHECK(arms[0].stage == stage);
        CHECK(arms[0].count == 3);
    }
    rig.requests.clear();
    REQUIRE(inject_failure(*rig.service, inject_args("none")).has_value());
    const auto disarm = rig.seen<ipc::ArmFault>();
    REQUIRE(disarm.size() == 1);
    CHECK(disarm[0].stage == "none");

    rig.arm_status = 4654;
    Result<Value> refused = inject_failure(*rig.service, inject_args("patch-load"));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().id() == "CML5962");
    CHECK(refused.error().message.find("CML4654") != std::string::npos);
    rig.arm_status = 0;
    CHECK(inject_failure(*rig.service, inject_args("patch-load", 1, static_cast<int>(kPid) + 1)).error().id() == "CML5961");
}

TEST_CASE("fault injection: a bad request is CML5960 and says what the stages are") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    const auto bad = [&](Value args) {
        Result<Value> r = inject_failure(*rig.service, args);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5960");
        return r.error();
    };
    CHECK(bad(Value::object()).message.find("stage") != std::string::npos);
    CHECK(bad(inject_args("no-such-stage")).what_to_do.find("link") != std::string::npos);
    Value count0 = inject_args("link");
    count0.set("count", Value::integer(0));
    bad(count0);
    Value huge = inject_args("link");
    huge.set("count", Value::integer(100000));
    bad(huge);
    Value pid_text = inject_args("link");
    pid_text.set("pid", Value::string("1"));
    bad(pid_text);
    Value stage_number = Value::object();
    stage_number.set("stage", Value::integer(3));
    bad(stage_number);
    CHECK(rig.service->faults().armed(ipc::fault::Stage::Link) == 0);
    CHECK(rig.requests.empty());  // nothing was sent to the agent
}

TEST_CASE("fault injection: the control capability, fault-stages and inject-failure over the line protocol") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    ControlContext context;
    context.version = "0.1.0";
    context.service = rig.service.get();
    const std::vector<std::string> caps = broker_capabilities(context);
    CHECK(std::find(caps.begin(), caps.end(), "fault-injection") != caps.end());
    ControlContext bare;
    const std::vector<std::string> bare_caps = broker_capabilities(bare);
    CHECK(std::find(bare_caps.begin(), bare_caps.end(), "fault-injection") == bare_caps.end());

    const auto call = [&](const std::string& line) {
        Result<Value> parsed = ipc::json::parse(handle_control_line(line, context));
        REQUIRE(parsed.has_value());
        return *parsed;
    };
    const Value stages = call(R"({"id":1,"cmd":"fault-stages"})");
    REQUIRE_MESSAGE(stages.get_bool("ok"), ipc::json::serialize(stages));
    const Value* list = stages.find("result")->find("stages");
    REQUIRE(list != nullptr);
    std::vector<std::string> names;
    for (const Value& v : list->items()) {
        names.push_back(v.as_string());
    }
    CHECK(names == std::vector<std::string>{"pdb-load", "change-detection", "compile", "bind-plan", "reservation", "link", "pre-apply", "send-patch",
                                            "patch-load", "hook-install", "post-patch-hooks",
                                            // WP-43: the restart's and the revert's stages, after the reload's
                                            "pre-restart-hooks", "restart-terminate", "restart-relaunch", "restart-hold", "restart-registration",
                                            "restart-reenable", "restart-reapply", "revert-repoint", "revert-restore", "revert-uncommit",
                                            // WP-44: the crash handler's and the watcher's
                                            "exception-hold", "exception-report", "exception-continue", "exception-leave", "exception-reexecute",
                                            "watch-debounce", "watch-change-detection", "watch-reload"});
    CHECK(stages.find("result")->find("details")->items().size() == names.size());

    const Value armed = call(R"({"id":2,"cmd":"inject-failure","args":{"stage":"bind-plan"}})");
    REQUIRE_MESSAGE(armed.get_bool("ok"), ipc::json::serialize(armed));
    CHECK(armed.find("result")->get_string("stage") == "bind-plan");
    CHECK(armed.find("result")->get_bool("armed"));
    const Value disarmed = call(R"({"id":3,"cmd":"inject-failure","args":{"stage":"none"}})");
    REQUIRE(disarmed.get_bool("ok"));
    CHECK_FALSE(disarmed.find("result")->get_bool("armed"));
    const Value bad = call(R"({"id":4,"cmd":"inject-failure","args":{"stage":"nope"}})");
    CHECK_FALSE(bad.get_bool("ok"));
    CHECK(bad.find("diag")->get_string("id") == "CML5960");
    // Without a service neither command exists.
    ControlContext without;
    Result<Value> none = ipc::json::parse(handle_control_line(R"({"id":5,"cmd":"inject-failure","args":{"stage":"link"}})", without));
    REQUIRE(none.has_value());
    CHECK(none->find("diag")->get_string("id") == "CML5402");
}

TEST_CASE("fault injection: arming several agents is all or nothing and a refusal names the pid") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.enable2();
    rig.requests.clear();
    rig.arm_status2 = 4654;
    Result<Value> r = inject_failure(*rig.service, inject_args("patch-load", 2));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5962");
    CHECK(r.error().message.find(std::to_string(kPid + 1)) != std::string::npos);
    // The first agent was armed and then disarmed again (count 0 = this stage only).
    const auto arms = rig.seen<ipc::ArmFault>();
    REQUIRE(arms.size() == 3);
    CHECK(arms[0].count == 2);
    CHECK(arms[1].count == 2);  // the refusing agent
    CHECK(arms[2].stage == "patch-load");
    CHECK(arms[2].count == 0);
    rig.arm_status2 = 0;
}

TEST_CASE("fault injection: 'none' with an unknown pid changes nothing; it disarms what it can and reports the agents it could not reach") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    REQUIRE(inject_failure(*rig.service, inject_args("link", 3)).has_value());
    Result<Value> unknown = inject_failure(*rig.service, inject_args("none", 0, static_cast<int>(kPid) + 99));
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().id() == "CML5961");
    CHECK(rig.service->faults().armed(ipc::fault::Stage::Link) == 3);  // untouched
    CHECK(rig.seen<ipc::ArmFault>().empty());

    rig.enable2();
    rig.arm_status2 = 4654;  // the second agent cannot be disarmed
    Result<Value> partial = inject_failure(*rig.service, inject_args("none"));
    REQUIRE_FALSE(partial.has_value());
    CHECK(partial.error().id() == "CML5971");
    CHECK(partial.error().message.find(std::to_string(kPid + 1)) != std::string::npos);
    CHECK(rig.service->faults().armed(ipc::fault::Stage::Link) == 0);  // the broker's stages and the first agent were disarmed
    std::size_t nones = 0;
    for (const ipc::ArmFault& a : rig.seen<ipc::ArmFault>()) {
        nones += a.stage == "none" ? 1 : 0;
    }
    CHECK(nones == 2);  // both agents were tried
}

TEST_CASE("fault injection: the reservation stage is refused for a module that reserved already (CML5970)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(inject_failure(*rig.service, inject_args("reservation")).has_value());  // first patch still ahead
    REQUIRE(inject_failure(*rig.service, inject_args("none")).has_value());
    REQUIRE(rig.reload().has_value());  // reserves
    rig.requests.clear();
    Result<Value> late = inject_failure(*rig.service, inject_args("reservation"));
    REQUIRE_FALSE(late.has_value());
    CHECK(late.error().id() == "CML5970");
    CHECK(late.error().message.find("first patch") != std::string::npos);
    CHECK(rig.seen<ipc::ArmFault>().empty());  // nothing was armed anywhere
}

TEST_CASE("fault injection: a failure after the link gives the address space back (a count that would exhaust the reservation)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    constexpr int kFailures = 250;  // each linked image takes 256 KiB of the 64 MiB block; 4 MiB must stay free: 250 would not fit
    REQUIRE(inject_failure(*rig.service, inject_args("send-patch", kFailures)).has_value());
    for (int i = 0; i < kFailures; ++i) {
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        REQUIRE(r.error().id() == "CML5969");
    }
    REQUIRE(rig.link_bases.size() == static_cast<std::size_t>(kFailures));
    for (const std::uint64_t base : rig.link_bases) {
        CHECK(base == rig.link_bases.front());  // the same slice every time
    }
    Result<Value> ok = rig.reload();
    REQUIRE_MESSAGE(ok.has_value(), ok.error().format());
    CHECK(rig.seen<ipc::LoadPatch>().front().candidates[0].image_base == rig.link_bases.front());
}

TEST_CASE("fault injection: pre-apply and a refused LoadPatch give the address space back as well; an image that is loaded keeps its slice") {
    QuietLogs quiet;
    {
        Rig rig;
        rig.enable();
        rig.changed();
        REQUIRE(inject_failure(*rig.service, inject_args("pre-apply", 2)).has_value());
        CHECK_FALSE(rig.reload().has_value());
        CHECK_FALSE(rig.reload().has_value());
        REQUIRE(rig.link_bases.size() == 2);
        CHECK(rig.link_bases[0] == rig.link_bases[1]);
    }
    {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.load_status = 4204;  // the agent refuses to load
        CHECK_FALSE(rig.reload().has_value());
        CHECK_FALSE(rig.reload().has_value());
        REQUIRE(rig.link_bases.size() == 2);
        CHECK(rig.link_bases[0] == rig.link_bases[1]);
    }
    {
        Rig rig;
        rig.enable();
        rig.changed();
        REQUIRE(rig.reload().has_value());  // loaded: its slice stays used
        rig.changed();
        rig.object = make_object("", true);  // new code, so the second reload really links
        REQUIRE(rig.reload().has_value());
        REQUIRE(rig.link_bases.size() == 2);
        CHECK(rig.link_bases[1] > rig.link_bases[0]);
    }
}

TEST_CASE("fault injection: when the agent could not take its hooks out again (CML4656) the patch image stays mapped") {
    QuietLogs quiet;
    {
        // The contrast: an ordinary agent failure of InstallHooks unloads the patch.
        Rig rig;
        rig.enable();
        rig.changed();
        rig.hooks_status = ipc::fault::ids::kAgentPostPatchHooks;
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML4653");
        const auto releases = rig.seen<ipc::ReleaseRange>();
        REQUIRE(releases.size() == 1);
        CHECK(releases[0].mode == ipc::ReleaseMode::UnloadPatch);
        CHECK_FALSE(rig.module->is_hooked(kModuleBase + 0x1010));
    }
    {
        Rig rig;
        rig.enable();
        rig.changed();
        rig.hooks_status = ipc::fault::ids::kAgentRollbackIncomplete;
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML4656");
        CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML4656"});
        CHECK(rig.seen<ipc::ReleaseRange>().empty());               // never freed: a live hook may still target it
        CHECK(rig.module->is_hooked(kModuleBase + 0x1010));          // remembered as hooked, like after a timeout
        CHECK(rig.module->batches.size() == 1);                      // recorded as live, like after a timeout, so that a revert knows it
    }
}

TEST_CASE("revert injection (WP-43): an armed revert stage the revert does not reach is disarmed in the agent at its end, never carried over") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    // revert-restore is armed, but `last` only re-points (both patches hook compute_value): the stage is not reached.
    REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
    Result<Value> last = revert_with(rig, "last");
    REQUIRE_MESSAGE(last.has_value(), last.error().format());
    const Value* disarmed = last->find("injection_disarmed");
    REQUIRE(disarmed != nullptr);
    REQUIRE(disarmed->items().size() == 1);
    CHECK(disarmed->items()[0].as_string() == "revert-restore");
    const auto arms = rig.seen<ipc::ArmFault>();
    REQUIRE(arms.size() == 2);
    CHECK(arms[0].stage == "revert-restore");
    CHECK(arms[0].count == 1);
    CHECK(arms[1].stage == "revert-restore");
    CHECK(arms[1].count == 0);  // disarmed in the agent at the end of the revert
    // A stage that fired is disarmed too, and is not listed as unused.
    REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
    rig.hooks_status = ipc::fault::ids::kAgentRevertRestore;  // the scripted agent's answer when the stage fires
    Result<Value> all = revert_with(rig, "all");
    REQUIRE_FALSE(all.has_value());
    CHECK(all.error().message.find("CML4659") != std::string::npos);
    CHECK(rig.seen<ipc::ArmFault>().size() == 4);
    rig.hooks_status = 0;
    Result<Value> again = revert_with(rig, "all");  // nothing armed any more: no ArmFault, nothing listed
    REQUIRE_MESSAGE(again.has_value(), again.error().format());
    CHECK(again->find("injection_disarmed") == nullptr);
    CHECK(rig.seen<ipc::ArmFault>().size() == 4);
    // A revert stage takes count 1 only.
    Result<Value> two = inject_failure(*rig.service, inject_args("revert-uncommit", 2));
    REQUIRE_FALSE(two.has_value());
    CHECK(two.error().id() == "CML5960");
}

// ---- WP-44 (R-51): races and stale records of WP-43's failure injection, revert side ----------------------------------------------

TEST_CASE("revert injection (R-51 1): while a revert disarms what is left for it, inject-failure is refused busy") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());  // `last` only re-points: not reached
    std::optional<Result<Value>> during_cleanup;
    rig.on_arm = [&](const ipc::ArmFault& arm) {
        if (arm.count == 0 && !during_cleanup) {
            during_cleanup.emplace(inject_failure(*rig.service, inject_args("revert-restore")));
        }
    };
    const HookThreadsJoined hooks_joined{rig};  // WP-62
    Result<Value> last = revert_with(rig, "last");
    REQUIRE_MESSAGE(last.has_value(), last.error().format());
    REQUIRE(during_cleanup.has_value());
    REQUIRE_FALSE(during_cleanup->has_value());  // before R-51: armed:true, and then disarmed by the ending revert
    CHECK(during_cleanup->error().id() == "CML5978");
    CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
}

// ---- WP-62 (R-70): inject-failure sends ArmFault without holding the gate ------------------------------------------------------

TEST_CASE("revert injection (WP-62): inject-failure lets go of the gate before it sends ArmFault; it is marked as arming until it is done") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    int asked = 0;
    bool gate_free = false;
    bool arming = false;
    rig.on_arm = [&](const ipc::ArmFault& arm) {
        if (arm.count != 0) {
            // Before WP-62 the gate was held while ArmFault was sent: the order gate -> send lock that TSan reported against
            // send lock -> gate (the old scripted agent ran this hook inside the send, and the R-51 1 hooks call inject_failure).
            ++asked;
            gate_free = rig.service->faults().gate_free_for_testing();
            arming = rig.service->faults().arming_for_testing();
        }
    };
    const HookThreadsJoined hooks_joined{rig};
    REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
    rig.join_agent_threads();
    CHECK(asked == 1);
    CHECK(gate_free);
    CHECK(arming);
    CHECK_FALSE(rig.service->faults().arming_for_testing());
    CHECK(rig.service->faults().gate_free_for_testing());
    SUBCASE("an arming the agent refuses ends the arming too, and leaves no record") {
        gate_free = false;
        arming = false;
        rig.arm_status = ipc::fault::ids::kBadRequest;
        Result<Value> refused = inject_failure(*rig.service, inject_args("revert-uncommit"));
        rig.join_agent_threads();
        REQUIRE_FALSE(refused.has_value());
        CHECK(asked == 2);
        CHECK(gate_free);
        CHECK(arming);
        CHECK_FALSE(rig.service->faults().arming_for_testing());
        CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertUncommit, kPid));
        rig.arm_status = 0;
    }
    // A revert still starts (lock_gate does not wait for an arming that ended) and disarms what was armed for it.
    rig.on_arm = nullptr;
    Result<Value> last = revert_with(rig, "last");
    REQUIRE_MESSAGE(last.has_value(), last.error().format());
    CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
}

TEST_CASE("revert injection (WP-62): a revert that starts while inject-failure sends ArmFault without the gate waits for it and finds the record") {
    // The R-51 trade (fault_injection.h): an operation waits for an inject-failure command's agent round trips, so an arming never
    // lands in the middle of it.
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    std::optional<Result<Value>> reverted;
    std::atomic<bool> revert_done{false};
    std::atomic<bool> revert_started_early{false};
    std::thread reverter;
    const JoinOnExit join_reverter{reverter};
    rig.on_arm = [&](const ipc::ArmFault& arm) {
        if (arm.count != 1 || reverter.joinable()) {
            return;
        }
        // The record is made and the gate is free (WP-62); a revert asked for now must still wait for the arming to end.
        reverter = std::thread([&] {
            reverted.emplace(revert_with(rig, "last"));
            revert_done = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        revert_started_early = rig.service->reload_running() || revert_done.load();
    };
    const HookThreadsJoined hooks_joined{rig};
    Result<Value> armed = inject_failure(*rig.service, inject_args("revert-restore"));
    REQUIRE_MESSAGE(armed.has_value(), armed.error().format());
    rig.join_agent_threads();
    REQUIRE(reverter.joinable());
    reverter.join();
    rig.join_agent_threads();
    CHECK_FALSE(revert_started_early.load());
    REQUIRE(reverted.has_value());
    REQUIRE_MESSAGE(reverted->has_value(), reverted->error().format());
    // The revert's end found the record: the stage was disarmed in the agent, and it is listed as unused.
    const Value* disarmed = (*reverted)->find("injection_disarmed");
    REQUIRE(disarmed != nullptr);
    REQUIRE(disarmed->items().size() == 1);
    CHECK(disarmed->items()[0].as_string() == "revert-restore");
    CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
    const auto arms = rig.seen<ipc::ArmFault>();
    REQUIRE(arms.size() == 2);
    CHECK(arms[0].count == 1);
    CHECK(arms[1].count == 0);
}

TEST_CASE("fault injection (WP-62): an arming the agent does not answer is disarmed in that agent too; without an answer to that either, its record stays") {
    // The agent may still apply an ArmFault it did not answer. The undo sends it ArmFault(0); when that is not answered either, the
    // record stays, and the end of the next operation of the group disarms the stage.
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    rig.service->faults().set_agent_timeout_for_testing(200);
    SUBCASE("the disarm is answered: no record is left") {
        rig.arm_silent = [](const ipc::ArmFault& arm) { return arm.count == 1; };
        Result<Value> armed = inject_failure(*rig.service, inject_args("revert-restore"));
        REQUIRE_FALSE(armed.has_value());
        CHECK(armed.error().message.find("did not answer") != std::string::npos);
        const auto arms = rig.seen<ipc::ArmFault>();
        REQUIRE(arms.size() == 2);
        CHECK(arms[0].count == 1);
        CHECK(arms[1].count == 0);  // the undo reaches the agent that did not answer
        CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
    }
    SUBCASE("the disarm is not answered either: the record stays, and the next revert disarms the stage") {
        rig.arm_silent = [](const ipc::ArmFault&) { return true; };
        Result<Value> armed = inject_failure(*rig.service, inject_args("revert-restore"));
        REQUIRE_FALSE(armed.has_value());
        CHECK(rig.seen<ipc::ArmFault>().size() == 2);
        CHECK(rig.service->faults().has_process_records(kPid));
        rig.arm_silent = nullptr;  // the agent answers again
        Result<Value> last = revert_with(rig, "last");
        REQUIRE_MESSAGE(last.has_value(), last.error().format());
        const Value* disarmed = last->find("injection_disarmed");
        REQUIRE(disarmed != nullptr);
        REQUIRE(disarmed->items().size() == 1);
        CHECK(disarmed->items()[0].as_string() == "revert-restore");
        const auto arms = rig.seen<ipc::ArmFault>();
        REQUIRE(arms.size() == 3);
        CHECK(arms[2].count == 0);  // the revert's end disarms it in the agent
        CHECK_FALSE(rig.service->faults().has_process_records(kPid));
    }
}

TEST_CASE("fault injection (WP-62): inject-failure commands reach the agent in their order: an arming waits for an earlier {\"stage\":\"none\"}") {
    // A later command's ArmFault(1) must not overtake an earlier disarm's ArmFault in the agent (it would end disarmed, with a record
    // that says armed). The disarm's arming mark keeps the arming out of lock_gate() until it has ended. The agent here applies an
    // ArmFault when it answers.
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    std::mutex order_mutex;
    std::vector<std::string> applied;  // what the agent applied, in order
    std::promise<void> none_sent;
    std::future<void> none_in_flight = none_sent.get_future();
    std::promise<void> answer;
    std::shared_future<void> answer_now = answer.get_future().share();
    std::atomic<bool> answered{false};
    std::optional<Result<Value>> disarm;
    std::optional<Result<Value>> arming;
    std::atomic<bool> arming_done{false};
    std::thread disarmer;
    std::thread armer;
    rig.on_arm = [&order_mutex, &applied, sent = &none_sent, answer_now](const ipc::ArmFault& arm) {
        if (arm.stage == "none") {
            sent->set_value();
            (void)answer_now.wait_for(std::chrono::seconds(60));
        }
        std::lock_guard<std::mutex> lock(order_mutex);
        applied.push_back(arm.stage + ":" + std::to_string(arm.count));
    };
    const auto let_it_answer = [&] {
        if (!answered.exchange(true)) {
            answer.set_value();
        }
    };
    // Destroyed in reverse: the agent answers, the command threads end, then the hook threads are joined.
    const HookThreadsJoined hooks_joined{rig};
    const JoinOnExit join_disarmer{disarmer};
    const JoinOnExit join_armer{armer};
    const ScopeExit answer_on_exit{let_it_answer};
    disarmer = std::thread([&] { disarm.emplace(inject_failure(*rig.service, inject_args("none"))); });
    REQUIRE(none_in_flight.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    armer = std::thread([&] {
        arming.emplace(inject_failure(*rig.service, inject_args("revert-restore")));
        arming_done = true;
    });
    // The arming must not send its ArmFault while `none` is unanswered. (Waiting here only gives a wrong implementation time to show
    // itself; the checks do not depend on it.)
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (rig.seen<ipc::ArmFault>().size() < 2 && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(rig.seen<ipc::ArmFault>().size() == 1);
    CHECK_FALSE(arming_done.load());
    let_it_answer();
    disarmer.join();
    armer.join();
    rig.join_agent_threads();
    REQUIRE(disarm.has_value());
    REQUIRE_MESSAGE(disarm->has_value(), disarm->error().format());
    REQUIRE(arming.has_value());
    REQUIRE_MESSAGE(arming->has_value(), arming->error().format());
    {
        std::lock_guard<std::mutex> lock(order_mutex);
        REQUIRE(applied.size() == 2);
        CHECK(applied[0] == "none:1");
        CHECK(applied[1] == "revert-restore:1");  // the agent ends armed, as its record says
    }
    CHECK(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
}

TEST_CASE("revert injection (WP-62): a hook that calls inject-failure while another inject-failure arms the same agent finishes") {
    // Under the scripted agent before WP-62 the hook ran inside the link's send, under its send lock: the other inject-failure, once
    // it was arming, waited for that lock to send its ArmFault, and the hook's inject-failure waited in lock_gate() for that arming to
    // end. Nothing reported it (the wait is on a condition variable); the test hung. The watchdog makes a hang a failure.
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());  // `last` only re-points: not reached
    std::optional<Result<Value>> other_result;
    std::optional<Result<Value>> during_cleanup;
    std::atomic<bool> other_done{false};
    std::atomic<bool> other_reached{false};
    std::thread other;  // a second client's inject-failure
    const JoinOnExit join_other{other};
    rig.on_arm = [&](const ipc::ArmFault& arm) {
        if (arm.count != 0 || during_cleanup) {
            return;  // only the revert's end-of-operation ArmFault
        }
        // A second client arms a restart stage of this process now: it makes its record and sends ArmFault to the same agent.
        other = std::thread([&] {
            other_result.emplace(inject_failure(*rig.service, inject_args("pre-restart-hooks")));
            other_done = true;
        });
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!other_done && !rig.service->faults().arming_for_testing() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        other_reached = other_done || rig.service->faults().arming_for_testing();
        // This client arms the next revert's stage while the revert cleans up: refused busy once the other arming has ended.
        during_cleanup.emplace(inject_failure(*rig.service, inject_args("revert-restore")));
    };
    const HookThreadsJoined hooks_joined{rig};
    std::optional<Result<Value>> last;
    {
        const HangWatchdog watchdog(std::chrono::seconds(60), "the revert whose cleanup hook calls inject-failure");
        last.emplace(revert_with(rig, "last"));
        rig.join_agent_threads();
        if (other.joinable()) {
            other.join();
        }
        rig.join_agent_threads();
    }
    REQUIRE(last.has_value());
    REQUIRE_MESSAGE(last->has_value(), last->error().format());
    CHECK(other_reached.load());
    REQUIRE(other_result.has_value());
    REQUIRE_MESSAGE(other_result->has_value(), other_result->error().format());
    REQUIRE(during_cleanup.has_value());
    REQUIRE_FALSE(during_cleanup->has_value());
    CHECK(during_cleanup->error().id() == "CML5978");
    // The other client's arming stands, with its record; the revert's own stage was disarmed by its end.
    CHECK(rig.service->faults().take_agent_armed(ipc::fault::Stage::PreRestartHooks, kPid));
    CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
}

TEST_CASE("fault injection (WP-62): {\"stage\":\"none\"} waits for an inject-failure that is arming agents, so no agent is left armed without a record") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    std::optional<Result<Value>> disarm;
    std::atomic<bool> disarm_done{false};
    std::atomic<bool> disarmed_early{false};
    std::thread disarmer;
    const JoinOnExit join_disarmer{disarmer};
    rig.on_arm = [&](const ipc::ArmFault& arm) {
        if (arm.stage != "revert-restore" || arm.count != 1 || disarmer.joinable()) {
            return;
        }
        // The record is made and the ArmFault is on its way: a client disarms everything now. Before WP-62 it cleared the record at once
        // and its ArmFault could reach the agent first, which left the agent armed with no record (the next revert would not disarm it).
        disarmer = std::thread([&] {
            disarm.emplace(inject_failure(*rig.service, inject_args("none")));
            disarm_done = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        disarmed_early = disarm_done.load();
    };
    const HookThreadsJoined hooks_joined{rig};
    Result<Value> armed = inject_failure(*rig.service, inject_args("revert-restore"));
    REQUIRE_MESSAGE(armed.has_value(), armed.error().format());
    rig.join_agent_threads();
    REQUIRE(disarmer.joinable());
    disarmer.join();
    rig.join_agent_threads();
    CHECK_FALSE(disarmed_early.load());  // it waited for the arming to end
    REQUIRE(disarm.has_value());
    REQUIRE_MESSAGE(disarm->has_value(), disarm->error().format());
    CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
    const auto arms = rig.seen<ipc::ArmFault>();
    REQUIRE(arms.size() == 2);
    CHECK(arms[0].stage == "revert-restore");
    CHECK(arms[1].stage == "none");  // the agent is disarmed after it was armed
}

namespace {

// WP-44: a process host that only answers has_exited (the revert tests do not restart anything).
class ExitHost final : public ProcessHost {
public:
    Result<std::unique_ptr<RestartableProcess>> open(std::uint32_t, const std::uint64_t*, std::uint32_t, std::vector<Diag>*) override {
        return Diag::make(5805, "not in this test", "none");
    }
    bool has_exited(std::uint32_t pid) const override {
        std::lock_guard<std::mutex> lock(mutex);
        return exited.count(pid) != 0;
    }
    mutable std::mutex mutex;
    std::set<std::uint32_t> exited;
};

std::shared_ptr<ExitHost> install_exit_host(Rig& rig) {
    auto host = std::make_shared<ExitHost>();
    rig.service->set_process_host(host);
    rig.service->restart_coordinator_for_testing()->set_exit_recheck_for_testing(std::chrono::milliseconds(30), std::chrono::milliseconds(5));
    return host;
}

}  // namespace

TEST_CASE("revert injection (R-51 3): an agent whose process exited takes its armings along; a later process with its pid reports none") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    const std::shared_ptr<ExitHost> host = install_exit_host(rig);
    REQUIRE(inject_failure(*rig.service, inject_args("revert-repoint")).has_value());
    {
        std::lock_guard<std::mutex> lock(host->mutex);
        host->exited.insert(kPid);
    }
    rig.service->detach(1);
    CHECK(finish_injection(*rig.service, "revert", kPid, std::string()).empty());  // before R-51: {"revert-repoint"}, a phantom
}

// ---- WP-67 (R-74): fault injection with a stalled agent ---------------------------------------------------------------------

namespace {

// WP-67: collects the warnings logged while it lives (instead of QuietLogs). What the sink writes to is never destroyed: after
// set_log_sink returns, a log call that began earlier may still reach the previous sink (cml/util/log.h).
class WarnLog {
public:
    WarnLog() : previous_(log_level()) {
        {
            std::lock_guard<std::mutex> lock(lines().mutex);
            lines().text.clear();
        }
        set_log_level(LogLevel::Warn);
        set_log_sink(&WarnLog::sink, &lines());
    }
    ~WarnLog() {
        set_log_sink(nullptr, nullptr);
        set_log_level(previous_);
    }
    WarnLog(const WarnLog&) = delete;
    WarnLog& operator=(const WarnLog&) = delete;
    bool has(const std::string& text) const {
        std::lock_guard<std::mutex> lock(lines().mutex);
        return std::any_of(lines().text.begin(), lines().text.end(), [&](const std::string& l) { return l.find(text) != std::string::npos; });
    }
    std::string all() const {
        std::lock_guard<std::mutex> lock(lines().mutex);
        std::string joined;
        for (const std::string& l : lines().text) {
            joined += l + "\n";
        }
        return joined;
    }

private:
    struct Lines {
        std::mutex mutex;
        std::vector<std::string> text;
    };
    static Lines& lines() {
        static Lines* const kLines = new Lines();  // never destroyed (see above)
        return *kLines;
    }
    static void sink(void* user, LogLevel level, const char*, int, const char* message) {
        if (level < LogLevel::Warn) {
            return;
        }
        auto* l = static_cast<Lines*>(user);
        std::lock_guard<std::mutex> lock(l->mutex);
        l->text.emplace_back(message);
    }
    LogLevel previous_;
};

std::vector<std::uint32_t> arm_counts(Rig& rig) {
    std::vector<std::uint32_t> counts;
    for (const ipc::ArmFault& a : rig.seen<ipc::ArmFault>()) {
        counts.push_back(a.count);
    }
    return counts;
}

void mark_exited(ExitHost& host, std::uint32_t pid) {
    std::lock_guard<std::mutex> lock(host.mutex);
    host.exited.insert(pid);
}

}  // namespace

TEST_CASE("fault injection (WP-67): a revert whose ArmFault(0) a stalled agent does not answer puts the record back; the next revert disarms the stage") {
    // R-74: the agent missed the arming and its undo, so its record stayed (WP-62). Before WP-67 the next revert took the record and sent an
    // ArmFault(0) whose answer it ignored: a still-stalled agent could then apply the queued arming with no broker record.
    WarnLog log;
    testpdb::TempDir logs;
    const std::string state = logs.file("b.log.fault-injection.json");
    Rig rig;
    rig.service->faults().set_state_file(state);
    rig.enable();
    apply_two_patches(rig);
    rig.service->faults().set_agent_timeout_for_testing(200);
    bool persist = false;
    SUBCASE("not persisted") {}
    SUBCASE("persisted") {
        persist = true;
    }
    CAPTURE(persist);
    rig.arm_silent = [](const ipc::ArmFault&) { return true; };  // the agent stalls: it answers no ArmFault
    Value args = inject_args("revert-restore");
    args.set("persist", Value::boolean(persist));
    REQUIRE_FALSE(inject_failure(*rig.service, args).has_value());
    REQUIRE(rig.service->faults().has_process_records(kPid));
    CHECK(std::filesystem::exists(state) == persist);

    Result<Value> first = revert_with(rig, "last");  // the agent still stalls
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    const Value* disarmed = first->find("injection_disarmed");
    REQUIRE(disarmed != nullptr);
    REQUIRE(disarmed->items().size() == 1);
    CHECK(disarmed->items()[0].as_string() == "revert-restore");  // it applied to this revert and did not fire
    CHECK((arm_counts(rig) == std::vector<std::uint32_t>{1, 0, 0}));
    CHECK(rig.service->faults().has_process_records(kPid));  // before WP-67: gone
    CHECK_MESSAGE(log.has("at the end of the revert of process 4711, 'revert-restore' may still be armed: the agent did not answer its disarming; its record "
                          "stays"),
                  log.all());
    CHECK_MESSAGE(log.has("the revert of process 4711 did not reach the armed stage(s) revert-restore; not disarmed in its agent"), log.all());
    CHECK_FALSE(log.has("revert-restore; disarmed"));  // the record stays: the stage is not called disarmed
    if (persist) {
        // The persisted entry is put back too: a broker that restarts now still disarms the stage at the end of the next revert.
        FaultInjector restarted;
        restarted.set_state_file(state);
        CHECK(restarted.load_state().empty());
        CHECK(restarted.take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
    }

    rig.arm_silent = nullptr;  // the agent answers again
    Result<Value> second = revert_with(rig, "last");
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK((arm_counts(rig) == std::vector<std::uint32_t>{1, 0, 0, 0}));  // the next revert disarms it in the agent
    CHECK_FALSE(rig.service->faults().has_process_records(kPid));
    CHECK_FALSE(std::filesystem::exists(state));
}

TEST_CASE("fault injection (WP-67): an unanswered ArmFault(0) at the end of an operation keeps no record for a stage that fired") {
    // The stages of a group with a cleanup are armed with count 1: once fired, nothing is left armed in the agent.
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.service->faults().set_agent_timeout_for_testing(200);
    REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
    rig.arm_silent = [](const ipc::ArmFault&) { return true; };
    SUBCASE("it fired: no record") {
        const std::string outcome = FaultInjector::make_diag(ipc::fault::Stage::RevertRestore).format();
        CHECK(finish_injection(*rig.service, "revert", kPid, outcome).empty());
        CHECK_FALSE(rig.service->faults().has_process_records(kPid));
    }
    SUBCASE("it did not fire: the record stays") {
        CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
        CHECK(rig.service->faults().has_process_records(kPid));
    }
    CHECK((arm_counts(rig) == std::vector<std::uint32_t>{1, 0}));  // the disarm was sent either way
}

TEST_CASE("fault injection (WP-67): no record is kept for a closed link of an exited process; a disconnected process that runs keeps it") {
    WarnLog log;
    Rig rig;
    rig.enable();
    const std::shared_ptr<ExitHost> host = install_exit_host(rig);
    rig.service->faults().set_agent_timeout_for_testing(200);
    std::thread closer;  // closes the link while a disarm waits for its answer (AgentLink::close waits for the send to return)
    const JoinOnExit join_closer{closer};
    const auto close_on = [&](std::uint32_t count) {
        rig.arm_silent = [&closer, &rig, count](const ipc::ArmFault& arm) {
            if (arm.count == count && !closer.joinable()) {
                closer = std::thread([&rig] { rig.link->close(); });
            }
            return arm.count == count;
        };
    };
    SUBCASE("the end of a revert: the link is gone and the process has exited") {
        REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
        mark_exited(*host, kPid);
        rig.link->close();  // not detached yet: ReloadService::detach has not forgotten the records
        CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
        CHECK_FALSE(rig.service->faults().has_process_records(kPid));
        CHECK((arm_counts(rig) == std::vector<std::uint32_t>{1}));  // no link: nothing was sent
    }
    SUBCASE("the end of a revert: the link closes while the disarm waits, and the process has exited") {
        REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
        mark_exited(*host, kPid);
        close_on(0);
        CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
        CHECK_FALSE(rig.service->faults().has_process_records(kPid));  // before WP-67 the put-back would have left one
        CHECK((arm_counts(rig) == std::vector<std::uint32_t>{1, 0}));
    }
    SUBCASE("the end of a revert: the link is gone, the process runs on") {
        REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
        rig.link->close();  // only disconnected: its agent stays armed (as in ReloadService::detach)
        CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
        CHECK(rig.service->faults().has_process_records(kPid));
        CHECK_MESSAGE(log.has("at the end of the revert of process 4711, 'revert-restore' may still be armed: no agent is connected to disarm it; its record "
                              "stays"),
                      log.all());
    }
    SUBCASE("the undo of an arming: the link closes while the arming waits, and the process has exited") {
        mark_exited(*host, kPid);
        close_on(1);
        Result<Value> armed = inject_failure(*rig.service, inject_args("revert-restore"));
        REQUIRE_FALSE(armed.has_value());
        CHECK(armed.error().id() == "CML5962");
        CHECK_FALSE(rig.service->faults().has_process_records(kPid));  // before WP-67: the record stayed
        CHECK_MESSAGE(log.has("the agent of process 4711 answered neither the arming nor the disarming of 'revert-restore'; its process has exited, so no "
                              "record is kept"),
                      log.all());
    }
    SUBCASE("the undo of an arming: the link closes while the arming waits, the process runs on") {
        close_on(1);
        REQUIRE_FALSE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
        CHECK(rig.service->faults().has_process_records(kPid));  // the agent may be armed: the end of its next revert disarms it
        CHECK_MESSAGE(log.has("the agent of process 4711 answered neither the arming nor the disarming of 'revert-restore'; its record stays"), log.all());
    }
}

TEST_CASE("fault injection (WP-67): the undo's warnings name what each agent answered, also for a group without a cleanup") {
    WarnLog log;
    Rig rig;
    rig.enable();
    rig.service->faults().set_agent_timeout_for_testing(200);
    SUBCASE("revert (a cleanup group): one agent answered the arming, the other refused it") {
        rig.enable2();
        rig.arm_status2 = 4999;                                                                    // the second agent refuses the arming
        rig.arm_silent = [](const ipc::ArmFault& arm) { return arm.count == 0; };                // and the first does not answer the undo
        Result<Value> armed = inject_failure(*rig.service, inject_args("revert-restore"));
        REQUIRE_FALSE(armed.has_value());
        CHECK(armed.error().message.find("process " + std::to_string(kPid + 1) + " refused") != std::string::npos);
        CHECK_MESSAGE(log.has("the agent of process 4711 answered the arming of 'revert-restore' but not its disarming; its record stays, so the end of its "
                              "next revert disarms it"),
                      log.all());
        CHECK_FALSE(log.has("answered neither"));  // before WP-67 this was the only text
        CHECK(rig.service->faults().has_process_records(kPid));
        CHECK_FALSE(rig.service->faults().has_process_records(kPid + 1));
    }
    SUBCASE("revert: the agent answered neither") {
        rig.arm_silent = [](const ipc::ArmFault&) { return true; };
        REQUIRE_FALSE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
        CHECK_MESSAGE(log.has("the agent of process 4711 answered neither the arming nor the disarming of 'revert-restore'; its record stays"), log.all());
    }
    SUBCASE("reload (no cleanup): the agent answered neither") {
        rig.arm_silent = [](const ipc::ArmFault&) { return true; };
        REQUIRE_FALSE(inject_failure(*rig.service, inject_args("patch-load")).has_value());
        CHECK((arm_counts(rig) == std::vector<std::uint32_t>{1, 0}));
        CHECK_MESSAGE(log.has("the agent of process 4711 answered neither the arming nor the disarming of 'patch-load'; the group reload keeps no record of "
                              "it, so the stage may still fire in its next reload"),
                      log.all());  // before WP-67: no warning at all
        CHECK_FALSE(rig.service->faults().has_process_records(kPid));
    }
    SUBCASE("reload (no cleanup): one agent answered the arming, the other refused it") {
        rig.enable2();
        rig.arm_status2 = 4999;
        rig.arm_silent = [](const ipc::ArmFault& arm) { return arm.count == 0; };
        REQUIRE_FALSE(inject_failure(*rig.service, inject_args("patch-load")).has_value());
        CHECK_MESSAGE(log.has("the agent of process 4711 answered the arming of 'patch-load' but not its disarming; the group reload keeps no record of it"),
                      log.all());
    }
    SUBCASE("exception (no cleanup): the agent answered neither") {
        rig.arm_silent = [](const ipc::ArmFault&) { return true; };
        REQUIRE_FALSE(inject_failure(*rig.service, inject_args("exception-hold")).has_value());
        CHECK_MESSAGE(log.has("the agent of process 4711 answered neither the arming nor the disarming of 'exception-hold'; the group exception keeps no "
                              "record of it"),
                      log.all());
    }
}

TEST_CASE("fault injection (WP-67): a disarm the agent refuses keeps the record, in the undo and at the end of an operation; the next one disarms it") {
    // A refused ArmFault(0) leaves the agent as possibly armed as an unanswered one.
    WarnLog log;
    Rig rig;
    rig.enable();
    SUBCASE("the undo: the agent answered the arming and refuses its disarming") {
        rig.enable2();
        rig.arm_status2 = 4999;                                                    // the second agent refuses the arming
        rig.arm_refuse = [](const ipc::ArmFault& arm) { return arm.count == 0; };  // and the first refuses the undo
        REQUIRE_FALSE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
        CHECK_MESSAGE(log.has("the agent of process 4711 answered the arming of 'revert-restore' and refused its disarming ("), log.all());
        CHECK_MESSAGE(log.has("; its record stays, so the end of its next revert disarms it"), log.all());
        CHECK(rig.service->faults().has_process_records(kPid));  // before this round: dropped
        CHECK_FALSE(rig.service->faults().has_process_records(kPid + 1));
    }
    SUBCASE("the end of an operation: the agent refuses its disarming") {
        REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
        rig.arm_refuse = [](const ipc::ArmFault& arm) { return arm.count == 0; };
        CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
        CHECK_MESSAGE(log.has("at the end of the revert of process 4711, 'revert-restore' may still be armed: the agent refused its disarming ("), log.all());
        CHECK(rig.service->faults().has_process_records(kPid));  // before this round: dropped
    }
    rig.arm_refuse = nullptr;  // the next operation: the agent disarms the stage
    CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
    CHECK(rig.seen<ipc::ArmFault>().back().count == 0);
    CHECK_FALSE(rig.service->faults().has_process_records(kPid));
}

TEST_CASE("fault injection (WP-67): the end of an operation keeps the persisted entry until the agent has answered its disarming") {
    // A broker that stops while finish_injection waits for the agent must still find the entry when it starts again.
    QuietLogs quiet;
    testpdb::TempDir logs;
    const std::string state = logs.file("b.log.fault-injection.json");
    Rig rig;
    rig.service->faults().set_state_file(state);
    rig.enable();
    Value keep = inject_args("revert-restore");
    keep.set("persist", Value::boolean(true));
    REQUIRE(inject_failure(*rig.service, keep).has_value());
    std::atomic<bool> asked{false};
    std::atomic<bool> file_during_wait{false};
    std::atomic<bool> record_during_wait{false};
    rig.on_arm = [&](const ipc::ArmFault& arm) {  // runs before the agent answers the disarm
        if (arm.count != 0) {
            return;
        }
        asked = true;
        file_during_wait = std::filesystem::exists(state);
        FaultInjector restarted;  // what a broker that started now would load
        restarted.set_state_file(state);
        record_during_wait = restarted.load_state().empty() && restarted.has_process_records(kPid);
    };
    const HookThreadsJoined hooks_joined{rig};
    CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
    rig.join_agent_threads();
    CHECK(asked);
    CHECK(file_during_wait);    // before this round: erased before the ArmFault(0) went out
    CHECK(record_during_wait);
    CHECK_FALSE(rig.service->faults().has_process_records(kPid));  // answered: now it goes
    CHECK_FALSE(std::filesystem::exists(state));
}

TEST_CASE("fault injection (WP-67): a {\"stage\":\"none\"} that runs while the end of an operation waits for a disarm wins") {
    // Before this round finish_injection took the record, waited, and put it back when the disarm failed: a `none` in between was undone.
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());
    std::atomic<bool> none_ok{false};
    const auto revert_restore_disarm = [](const ipc::ArmFault& arm) { return arm.stage == "revert-restore" && arm.count == 0; };
    std::thread disarmer;  // the user's `none`, sent while finish_injection waits for the disarm's answer
    const JoinOnExit join_disarmer{disarmer};
    const HookThreadsJoined hooks_joined{rig};
    SUBCASE("the disarm is not answered") {
        // The `none` runs on its own thread during the wait (3 s). Whichever ends first, no record may be left afterwards.
        rig.service->faults().set_agent_timeout_for_testing(3000);
        rig.arm_silent = [&](const ipc::ArmFault& arm) {
            if (revert_restore_disarm(arm) && !disarmer.joinable()) {
                disarmer = std::thread([&] { none_ok = inject_failure(*rig.service, inject_args("none")).has_value(); });
            }
            return revert_restore_disarm(arm);
        };
        CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
        disarmer.join();
    }
    SUBCASE("the disarm is refused") {
        rig.arm_refuse = revert_restore_disarm;
        rig.on_arm = [&](const ipc::ArmFault& arm) {
            if (revert_restore_disarm(arm)) {  // runs before the refusal reaches finish_injection
                none_ok = inject_failure(*rig.service, inject_args("none")).has_value();
            }
        };
        CHECK((finish_injection(*rig.service, "revert", kPid, std::string()) == std::vector<std::string>{"revert-restore"}));
        rig.join_agent_threads();
    }
    CHECK(none_ok);
    CHECK_FALSE(rig.service->faults().has_process_records(kPid));  // the `none` cleared it, and nothing put it back
}

TEST_CASE("fault injection (WP-44 fix round): a persisted agent arming survives a graceful broker stop, and a pipe that breaks") {
    QuietLogs quiet;
    testpdb::TempDir logs;
    const std::string state = logs.file("b.log.fault-injection.json");
    {
        Rig rig;
        rig.service->faults().set_state_file(state);
        rig.enable();
        const std::shared_ptr<ExitHost> host = install_exit_host(rig);
        Value keep = inject_args("revert-repoint");
        keep.set("persist", Value::boolean(true));
        REQUIRE(inject_failure(*rig.service, keep).has_value());
        rig.service->detach(1);  // the pipe broke; the process runs on
        CHECK(std::filesystem::exists(state));
        rig.service->attach(rig.link);  // it reconnects
        {
            std::lock_guard<std::mutex> lock(host->mutex);
            host->exited.insert(kPid);  // whatever the host says while the broker goes
        }
        rig.service->cancel();   // the broker stops: cancel, then every connection is detached
        rig.service->detach(1);  // before the fix this dropped the record and rewrote the state file without it
        CHECK(std::filesystem::exists(state));
    }
    Rig restarted;
    restarted.service->faults().set_state_file(state);
    CHECK(restarted.service->faults().load_state().empty());
    CHECK(restarted.service->faults().take_agent_armed(ipc::fault::Stage::RevertRepoint, kPid));  // the next revert still disarms it
}

TEST_CASE("fault injection (WP-44 fix round): none with a pid clears that process only; the others' armings and persisted entries stay") {
    QuietLogs quiet;
    testpdb::TempDir logs;
    const std::string state = logs.file("b.log.fault-injection.json");
    Rig rig;
    rig.service->faults().set_state_file(state);
    rig.enable();
    rig.enable2();
    Value keep = inject_args("revert-repoint");
    keep.set("persist", Value::boolean(true));
    REQUIRE(inject_failure(*rig.service, keep).has_value());  // both processes
    Value other = inject_args("link", 0, static_cast<int>(kPid + 1));
    other.set("persist", Value::boolean(true));
    REQUIRE(inject_failure(*rig.service, other).has_value());  // a broker stage for the second process only
    Value every = inject_args("compile");
    every.set("persist", Value::boolean(true));
    REQUIRE(inject_failure(*rig.service, every).has_value());                      // a broker stage for every process
    REQUIRE(inject_failure(*rig.service, inject_args("watch-reload")).has_value());  // and one of the watcher (never per process)
    Value own = inject_args("bind-plan", 0, static_cast<int>(kPid));
    own.set("persist", Value::boolean(true));
    REQUIRE(inject_failure(*rig.service, own).has_value());  // one armed for kPid itself
    REQUIRE(inject_failure(*rig.service, inject_args("none", 0, static_cast<int>(kPid))).has_value());
    CHECK(rig.faults_left("bind-plan") == 0);     // armed for kPid: goes
    CHECK(rig.faults_left("compile") == 1);       // without a pid: stays (re-review: it was cleared, the answer named only kPid)
    CHECK(rig.faults_left("watch-reload") == 1);  // the watcher's: stays
    CHECK(rig.faults_left("link") == 1);          // armed for the other process: stays
    CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRepoint, kPid));
    // The other process's record and persisted entries are still there (before the fix every record and the whole file went).
    Rig restarted;
    restarted.service->faults().set_state_file(state);
    CHECK(restarted.service->faults().load_state().empty());
    CHECK(restarted.faults_left("link") == 1);
    CHECK(restarted.faults_left("compile") == 1);
    CHECK(restarted.faults_left("bind-plan") == 0);
    CHECK(restarted.service->faults().take_agent_armed(ipc::fault::Stage::RevertRepoint, kPid + 1));
    CHECK_FALSE(restarted.service->faults().take_agent_armed(ipc::fault::Stage::RevertRepoint, kPid));
    CHECK(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRepoint, kPid + 1));
}

TEST_CASE("fault injection (WP-44 fix round): persist is refused for an agent stage the broker keeps nothing for") {
    QuietLogs quiet;
    testpdb::TempDir logs;
    Rig rig;
    rig.service->faults().set_state_file(logs.file("b.log.fault-injection.json"));
    rig.enable();
    for (const char* stage : {"patch-load", "exception-hold"}) {
        CAPTURE(stage);
        Value keep = inject_args(stage);
        keep.set("persist", Value::boolean(true));
        Result<Value> refused = inject_failure(*rig.service, keep);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().id() == "CML5960");
    }
    CHECK(rig.seen<ipc::ArmFault>().empty());  // nothing was armed
}


TEST_CASE("revert injection (R-51 4): a revert across processes decides per process which agent stage fired") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.enable2();
    rig.changed_on(*rig.module);
    rig.changed_on(*rig.module2);
    REQUIRE(rig.reload().has_value());
    REQUIRE(inject_failure(*rig.service, inject_args("revert-restore")).has_value());  // armed in both agents
    rig.hooks_status = ipc::fault::ids::kAgentRevertRestore;  // it fires in the first process ...
    rig.hooks_status2 = 0;                                     // ... and is not reached in the second (its revert succeeds)
    Result<Value> r = revert_with(rig, "all");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->get_bool("partial"));
    const Value* disarmed = r->find("injection_disarmed");
    REQUIRE(disarmed != nullptr);  // before R-51 the first process's CML4659 counted as fired for both: nothing was listed
    REQUIRE(disarmed->items().size() == 1);
    CHECK(disarmed->items()[0].as_string() == "revert-restore");
    CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid));
    CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRestore, kPid + 1));
}

// ---- WP-44: persistent arming ----------------------------------------------------------------------------------------------------

TEST_CASE("fault injection (WP-44): an arming with persist survives a broker restart; one without does not; it fires once") {
    QuietLogs quiet;
    testpdb::TempDir logs;
    const std::string state = logs.file("broker.log.fault-injection.json");
    {
        Rig first;
        first.service->faults().set_state_file(state);
        first.enable();
        Value keep = inject_args("link");
        keep.set("persist", Value::boolean(true));
        Result<Value> armed = inject_failure(*first.service, keep);
        REQUIRE_MESSAGE(armed.has_value(), armed.error().format());
        CHECK(armed->get_bool("persist"));
        REQUIRE(inject_failure(*first.service, inject_args("compile")).has_value());  // not kept
        CHECK(std::filesystem::exists(state));
    }  // the broker exits
    {
        Rig second;  // a new broker with the same log
        second.service->faults().set_state_file(state);
        CHECK(second.service->faults().load_state().empty());
        CHECK(second.faults_left("link") == 1);
        CHECK(second.faults_left("compile") == 0);
        second.enable();
        second.changed();
        Result<Value> failed = second.reload();
        REQUIRE_FALSE(failed.has_value());
        CHECK(failed.error().id() == "CML5967");  // link, not compile
        CHECK_FALSE(std::filesystem::exists(state));  // it fired: nothing is kept any more
        second.changed();
        Result<Value> again = second.reload();
        REQUIRE_MESSAGE(again.has_value(), again.error().format());
    }
    {
        Rig third;  // and a third broker finds nothing
        third.service->faults().set_state_file(state);
        CHECK(third.service->faults().load_state().empty());
        CHECK(third.faults_left("link") == 0);
    }
}

TEST_CASE("fault injection (WP-44): none clears the kept armings; an agent stage's record is kept; without a log file persist is CML5984") {
    QuietLogs quiet;
    testpdb::TempDir logs;
    const std::string state = logs.file("b.log.fault-injection.json");
    {
        Rig rig;
        rig.enable();
        Value keep = inject_args("link");
        keep.set("persist", Value::boolean(true));
        Result<Value> refused = inject_failure(*rig.service, keep);  // no state file: the broker writes no log
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().id() == "CML5984");
        CHECK(rig.faults_left("link") == 0);
        Value bad = inject_args("link");
        bad.set("persist", Value::string("yes"));
        CHECK(inject_failure(*rig.service, bad).error().id() == "CML5960");

        rig.service->faults().set_state_file(state);
        REQUIRE(inject_failure(*rig.service, keep).has_value());
        Value agent_stage = inject_args("revert-repoint");
        agent_stage.set("persist", Value::boolean(true));
        REQUIRE(inject_failure(*rig.service, agent_stage).has_value());
        CHECK(std::filesystem::exists(state));
    }
    {
        Rig rig;
        rig.service->faults().set_state_file(state);
        CHECK(rig.service->faults().load_state().empty());
        CHECK(rig.faults_left("link") == 1);
        // The agent arming lives in the agent process; the broker remembers that the end of the next revert must disarm it there.
        CHECK(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRepoint, kPid));
        rig.service->faults().note_agent_armed(ipc::fault::Stage::RevertRepoint, kPid, true);
        REQUIRE(inject_failure(*rig.service, inject_args("none")).has_value());
        CHECK(rig.faults_left("link") == 0);
        CHECK_FALSE(std::filesystem::exists(state));
    }
    {
        Rig rig;
        rig.service->faults().set_state_file(state);
        CHECK(rig.service->faults().load_state().empty());
        CHECK(rig.faults_left("link") == 0);
        CHECK_FALSE(rig.service->faults().take_agent_armed(ipc::fault::Stage::RevertRepoint, kPid));
    }
}

TEST_CASE("fault injection (WP-44): a state file that cannot be used arms nothing, is put aside and is reported (CML5984)") {
    QuietLogs quiet;
    testpdb::TempDir logs;
    const std::string state = logs.file("b.log.fault-injection.json");
    for (const char* text : {"not json", R"({"version":2,"broker":[]})", R"({"version":1,"broker":[{"stage":"patch-load","count":1}]})",
                             R"({"version":1,"broker":[{"stage":"restart-hold","count":2}]})", R"({"version":1,"agent":[{"stage":"link","pid":5}]})",
                             R"({"version":1,"broker":[{"stage":"watch-reload","count":1,"pid":5}]})",
                             R"({"version":1,"agent":[{"stage":"exception-hold","pid":5}]})",    // no record is kept for this group
                             R"({"version":1,"agent":[{"stage":"patch-load","pid":5}]})"}) {
        CAPTURE(text);
        {
            std::ofstream out(state, std::ios::binary | std::ios::trunc);
            out << text;
        }
        FaultInjector faults;
        faults.set_state_file(state);
        const std::vector<Diag> problems = faults.load_state();
        REQUIRE(problems.size() == 1);
        CHECK(problems[0].id() == "CML5984");
        CHECK(problems[0].message.find(state) != std::string::npos);
        CHECK_FALSE(std::filesystem::exists(state));
        CHECK(std::filesystem::exists(state + ".bad"));
        for (const ipc::fault::StageInfo& s : ipc::fault::kStages) {
            CHECK(faults.armed(s.stage) == 0);
        }
    }
    // A count of a reload stage is kept as what is left of it.
    FaultInjector faults;
    faults.set_state_file(state);
    REQUIRE(faults.arm(ipc::fault::Stage::Compile, 3, 77u, true).has_value());
    CHECK(faults.hit(ipc::fault::Stage::Compile, 77).has_value());
    FaultInjector later;
    later.set_state_file(state);
    CHECK(later.load_state().empty());
    CHECK(later.armed(ipc::fault::Stage::Compile) == 2);
    CHECK_FALSE(later.hit(ipc::fault::Stage::Compile, 78).has_value());  // still for process 77 only
    CHECK(later.hit(ipc::fault::Stage::Compile, 77).has_value());
}

#endif  // CML_FAULT_INJECTION

// ---- the control pipe's view (handle_control_line with a service) -----------------------------------------

TEST_CASE("control: with a service the broker advertises reload, wait, set-option, subscribe and diag-events") {
    QuietLogs quiet;
    Rig rig;
    ControlContext context;
    context.version = "0.1.0";
    context.service = rig.service.get();
    const std::vector<std::string> caps = broker_capabilities(context);
    for (const char* c : {"status", "reload", "wait", "set-option", "subscribe", "diag-events"}) {
        CHECK_MESSAGE(std::find(caps.begin(), caps.end(), c) != caps.end(), c);
    }
    CHECK(broker_capabilities().size() == 1);  // without a service: status only (WP-13)
    ControlContext bare;
    CHECK(broker_capabilities(bare).size() == 1);
}

TEST_CASE("control: status reports the module's index state; reload / wait / set-option / subscribe answer over the line protocol") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    ProcessRegistry registry;
    registry.update(rig.session);
    std::set<std::string> subscribed;
    ControlContext context;
    context.version = "0.1.0";
    context.registry = &registry;
    context.service = rig.service.get();
    context.subscribe = [&](const std::set<std::string>& names) { subscribed = names; };

    const auto call = [&](const std::string& line) {
        Result<Value> parsed = ipc::json::parse(handle_control_line(line, context));
        REQUIRE(parsed.has_value());
        return *parsed;
    };
    const Value status = call(R"({"id":1,"cmd":"status"})");
    REQUIRE(status.get_bool("ok"));
    const Value* index = status.find("result")->find("processes")->items()[0].find("modules")->items()[0].find("index");
    REQUIRE(index != nullptr);
    CHECK(index->get_string("state") == "ready");

    rig.changed();
    const Value reloaded = call(R"({"id":2,"cmd":"reload","args":{"timeout_ms":30000}})");
    REQUIRE_MESSAGE(reloaded.get_bool("ok"), ipc::json::serialize(reloaded));
    CHECK(reloaded.find("result")->get_integer("patched") == 1);
    CHECK(reloaded.find("result")->get_string("timing").rfind("RELOAD-TIMING", 0) == 0);
    CHECK(call(R"({"id":3,"cmd":"status"})").find("result")->get_integer("generation") == 1);

    CHECK(call(R"({"id":4,"cmd":"wait","args":{"for":"idle","timeout_ms":2000}})").get_bool("ok"));
    CHECK(call(R"({"id":5,"cmd":"set-option","args":{"name":"narrow_hooks","value":false}})").get_bool("ok"));
    const Value bad_option = call(R"({"id":6,"cmd":"set-option","args":{"name":"nope","value":1}})");
    CHECK_FALSE(bad_option.get_bool("ok"));
    CHECK(bad_option.find("diag")->get_string("id") == "CML5311");

    CHECK(call(R"({"id":7,"cmd":"subscribe","args":{"events":["diag","log"]}})").get_bool("ok"));
    CHECK(subscribed == std::set<std::string>{"diag", "log"});
    CHECK(call(R"({"id":8,"cmd":"subscribe"})").get_bool("ok"));
    CHECK(subscribed.size() == 4);  // diag, patch_applied, patch_reverted (WP-22), log
    CHECK_FALSE(call(R"({"id":9,"cmd":"subscribe","args":{"events":["nothing"]}})").get_bool("ok"));
    CHECK(call(R"({"id":10,"cmd":"frobnicate"})").find("diag")->get_string("id") == "CML5402");
}

// ---- review fixes -------------------------------------------------------------------------------------------

TEST_CASE("a session directory the user supplied is never removed; the temporary default is") {
    QuietLogs quiet;
    std::string default_dir;
    {
        Rig user_dir;  // constructed with dir.subdir("session")
        user_dir.enable();
        user_dir.unchanged();
        REQUIRE(user_dir.reload().has_value());
        const std::string marker = user_dir.dir.file("session/marker.txt");
        std::ofstream(marker) << "mine";
        const std::string session = user_dir.service->session_dir();
        user_dir.service.reset();  // the destructor must leave the directory and its content
        CHECK(std::filesystem::exists(std::filesystem::path(session)));
        CHECK(std::filesystem::exists(std::filesystem::path(marker)));
    }
    {
        Rig temp(true);
        temp.enable();
        temp.unchanged();
        REQUIRE(temp.reload().has_value());
        default_dir = temp.service->session_dir();
        REQUIRE_FALSE(default_dir.empty());
        CHECK(std::filesystem::exists(std::filesystem::path(default_dir)));
        temp.service.reset();
    }
    CHECK_FALSE(std::filesystem::exists(std::filesystem::path(default_dir)));
}


TEST_CASE("an index thread that outlives the service never calls into it (WP-62): its Ready callback is closed by ~ReloadService") {
    // Before WP-62 the index's on_change called rearm_save_watcher() on the service whenever its thread reached Ready, and that thread
    // runs on as long as anybody holds the ModuleState (here the rig): a call into a destroyed service, which TSan reported as a race
    // with ~ReloadService. The index thread is held right before its Ready callback (a latch, not a sleep) while the service goes.
    QuietLogs quiet;
    Rig rig;
    std::promise<void> at_ready;
    std::future<void> reached = at_ready.get_future();
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::atomic<bool> held{false};
    std::atomic<bool> service_gone{false};
    std::atomic<int> entered_after_destruction{0};
    std::atomic<int> entered_alive{0};
    ReloadService::IndexCallbackHooks hooks;
    hooks.before = [&](const IndexStatus& s) {
        if (s.state == IndexState::Ready && !held.exchange(true)) {
            at_ready.set_value();
            released.wait();
        }
    };
    hooks.entered = [&](const IndexStatus&) {
        if (service_gone) {
            ++entered_after_destruction;
        } else {
            ++entered_alive;
        }
    };
    rig.service->set_index_callback_hooks_for_testing(hooks);
    std::atomic<bool> released_latch{false};
    // On an early exit (a failed REQUIRE): the latch is released and the index thread joined before the locals it uses go.
    const ScopeExit cleanup([&] {
        if (!released_latch.exchange(true)) {
            release.set_value();
        }
        rig.service.reset();
        rig.module.reset();
    });
    const HangWatchdog watchdog(std::chrono::seconds(60), "the service's destruction while its index thread waits to report Ready");
    rig.enable();  // the index is Ready (its status is set before the callback runs); its thread waits in `before`
    reached.wait();
    std::weak_ptr<ModuleState> state = rig.module;  // the rig still holds it: the index thread is not joined by ~ReloadService
    rig.service.reset();
    service_gone = true;
    released_latch = true;
    release.set_value();  // the index thread goes on into its Ready callback
    rig.module.reset();   // the last holder: ~ModuleIndex joins the thread, after its callback has returned
    CHECK(state.expired());
    CHECK(entered_after_destruction.load() == 0);
    CHECK(entered_alive.load() > 0);  // the earlier status changes did enter while the service was alive
}

TEST_CASE("status never shows an enabled module as ready before its index exists") {
    QuietLogs quiet;
    Rig rig;
    ipc::Hello hello;
    hello.request_id = 1;
    hello.pid = kPid;
    rig.session.on_message(hello);
    ipc::ModuleList list;
    list.request_id = 2;
    list.modules.push_back({kModuleBase, 0x4000, rig.exe});
    rig.session.on_message(list);
    ipc::EnableModule enable_module;
    enable_module.request_id = 3;
    enable_module.path = rig.exe;
    rig.session.on_message(enable_module);
    ProcessRegistry registry;
    registry.update(rig.session);  // published before the service created the index (the old order)
    ControlContext context;
    context.version = "0.1.0";
    context.registry = &registry;
    context.service = rig.service.get();
    Result<Value> parsed = ipc::json::parse(handle_control_line(R"({"id":1,"cmd":"status"})", context));
    REQUIRE(parsed.has_value());
    const Value* index = parsed->find("result")->find("processes")->items()[0].find("modules")->items()[0].find("index");
    REQUIRE(index != nullptr);
    CHECK(index->get_string("state") == "pending");
}

TEST_CASE("InstallHooks that cannot be sent is a plain failure: the patch is unloaded and the hook table untouched") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.fail_send = true;
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5306");
    CHECK(rig.seen<ipc::ReleaseRange>().size() == 1);
    CHECK_FALSE(rig.module->is_hooked(kModuleBase + 0x1010));
}

TEST_CASE("a LoadPatch without an answer is CML5320 and the patch is unloaded behind it") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.answer_load = false;
    rig.option("agent_timeout_ms", Value::integer(150));
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5320");
    const auto unloads = rig.seen<ipc::ReleaseRange>();
    REQUIRE(unloads.size() == 1);
    CHECK(unloads[0].base == rig.seen<ipc::LoadPatch>()[0].candidates[0].image_base);
}

TEST_CASE("the resolved linker follows set-option linker / linker_path") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    // WP-25: reloading identical code loads nothing; this test is about the linker of every reload, so hook everything.
    rig.option("narrow_hooks", Value::boolean(false));
    rig.changed();
    REQUIRE(rig.reload().has_value());
    CHECK(rig.resolve_calls == 1);
    rig.changed();
    REQUIRE(rig.reload().has_value());
    CHECK(rig.resolve_calls == 1);  // cached while the options are unchanged
    rig.option("linker", Value::string("lld-link"));
    rig.changed();
    REQUIRE(rig.reload().has_value());
    CHECK(rig.resolve_calls == 2);
    rig.option("linker_path", Value::string("C:\\tools\\other.exe"));
    rig.changed();
    REQUIRE(rig.reload().has_value());
    CHECK(rig.resolve_calls == 3);
}

TEST_CASE("set-option reserve_block_mb below the room a patch needs is refused") {
    QuietLogs quiet;
    Rig rig;
    Value args = Value::object();
    args.set("name", Value::string("reserve_block_mb"));
    args.set("value", Value::integer(2));
    Result<Value> r = rig.service->set_option(args);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5311");
    CHECK(r.error().message.find("at least 4") != std::string::npos);
    CHECK(rig.service->options().reserve_block_mb == 64);
    args.set("value", Value::integer(4));
    CHECK(rig.service->set_option(args).has_value());
    CHECK(rig.service->options().reserve_block_mb == 4);
}

// ---- WP-47 (ADR-0044, R-52): a refused multi-compiland reload applies nothing -----------------------------------------

namespace {

// The diag events of one severity and id the rig's listener has seen (WP-47).
int diag_count(Rig& rig, const std::string& id, const std::string& severity) {
    std::lock_guard<std::mutex> lock(rig.events->mutex);
    int n = 0;
    for (const Event& e : rig.events->events) {
        n += (e.name == "diag" && e.body.get_string("id") == id && e.body.get_string("severity") == severity) ? 1 : 0;
    }
    return n;
}

// The next sweep reports logic.cpp (compiland 0) and main.cpp (compiland 1) as changed, the compilands in `order`.
void changed_in_order(Rig& rig, std::vector<std::uint32_t> order) {
    rig.module->index->set_sweep_override_for_testing([order]() -> Result<ModuleIndex::Sweep> {
        ModuleIndex::Sweep s;
        for (const char* f : {"C:\\proj\\logic.cpp", "C:\\proj\\main.cpp"}) {
            s.changed.push_back(f);
        }
        s.compilands = order;
        s.file_compilands["C:\\proj\\logic.cpp"] = {0};
        s.file_compilands["C:\\proj\\main.cpp"] = {1};
        s.stamps["C:\\proj\\logic.cpp"] = FileStamp{1, 2, 3};
        s.stamps["C:\\proj\\main.cpp"] = FileStamp{4, 5, 6};
        return s;
    });
}

// What every refusal or rolled-back failure of a two-compiland reload must leave: nothing of the reload live, nothing announced,
// nothing re-baselined (both files are processed again by the next reload).
void check_nothing_live(Rig& rig) {
    CHECK(rig.module->generation == 0);
    CHECK(rig.service->generation() == 0);
    CHECK(rig.events->count("patch_applied") == 0);
    CHECK_FALSE(rig.module->is_hooked(kModuleBase + 0x1010));
    CHECK_FALSE(rig.module->registry.find("?new_helper@@YAHXZ").has_value());
    CHECK(rig.module->batches.empty());
    {
        std::lock_guard<std::mutex> lock(rig.module->mutex);
        CHECK(rig.module->hooked.empty());
        CHECK(rig.module->code.empty());
    }
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\logic.cpp") == 0);
    CHECK(accepted.back().count("C:\\proj\\main.cpp") == 0);
}

// logic.cpp (applied first) defines new_helper and hooks compute_value; main.cpp's compute_value calls new_helper, which only the
// staged first compiland defines: main.cpp is planned against it (the overlay registry), and both hook compute_value.
void two_dependent_units(Rig& rig) {
    rig.object = make_object({}, true);
    rig.second_object = make_object("?new_helper@@YAHXZ");
    rig.changed_both();
}

// After the cause is gone the very same reload applies both compilands, and main.cpp binds to logic.cpp's new_helper.
void check_clean_reload(Rig& rig) {
    rig.hooks_status_at.clear();
    rig.silent_hooks_at = 0;
    rig.on_hooks = nullptr;
    rig.fail_link_of.clear();
    rig.link_fails = nullptr;
    rig.close_on_load_at = 0;
    two_dependent_units(rig);
    const std::size_t loads_before = rig.seen<ipc::LoadPatch>().size();
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->get_integer("patched") == 2);
    CHECK(rig.module->generation == 2);
    CHECK(rig.events->count("patch_applied") == 2);
    const auto loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(loads.size() == loads_before + 2);
    const auto helper = rig.module->registry.find("?new_helper@@YAHXZ");
    REQUIRE(helper.has_value());
    CHECK(helper->va == loads[loads_before].candidates[0].image_base + 0x1020);
    const auto fixups = rig.seen<ipc::ApplyFixups>();
    REQUIRE(fixups.size() >= 2);
    bool bound = false;
    for (const ipc::Fixup& f : fixups.back().fixups) {
        bound = bound || (f.rva == 0x100F && f.kind == ipc::FixupKind::Rel32 && f.value == helper->va);
    }
    CHECK(bound);
    REQUIRE(rig.module->batches.size() == 1);
    CHECK(rig.module->batches[0].patches.size() == 2);
}

}  // namespace

TEST_CASE("atomic reload (WP-47): a plan refusal of the second compiland applies nothing; the first was linked, never loaded") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.object = make_object({}, true);
    rig.second_object = make_object({}, false, "no_such_function_anywhere");  // main.cpp cannot be planned
    rig.changed_both();
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3200");
    CHECK(r.error().message.find("(compiland 2 of 2, main.cpp)") != std::string::npos);
    CHECK(r.error().message.find("nothing of this reload was applied") != std::string::npos);
    CHECK(rig.link_calls == 1);  // logic.cpp was planned and linked ...
    CHECK(rig.seen<ipc::LoadPatch>().empty());  // ... and never loaded
    CHECK(rig.seen<ipc::InstallHooks>().empty());
    CHECK(rig.seen<ipc::ReleaseRange>().empty());
    CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML3200"});
    CHECK(diag_count(rig, "CML3650", "warning") == 1);
    check_nothing_live(rig);

    // The slice logic.cpp was linked into was given back: the clean reload loads it there.
    const std::uint64_t first_base = rig.link_bases.front();
    check_clean_reload(rig);
    CHECK(rig.seen<ipc::LoadPatch>().front().candidates[0].image_base == first_base);
}

TEST_CASE("atomic reload (WP-47): a single-compiland refusal keeps its message and raises no CML3650") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.object = make_object({}, false, "no_such_function_anywhere");
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3200");
    CHECK(r.error().message.find("compiland 1 of 1") == std::string::npos);
    CHECK(diag_count(rig, "CML3650", "warning") == 0);
}

TEST_CASE("atomic reload (WP-47): a link refusal of the second compiland applies nothing") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.fail_link_of = "main.cpp";
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3350");
    CHECK(r.error().message.find("(compiland 2 of 2, main.cpp)") != std::string::npos);
    CHECK(rig.link_calls == 2);
    CHECK(rig.seen<ipc::LoadPatch>().empty());
    CHECK(rig.seen<ipc::InstallHooks>().empty());
    CHECK(diag_count(rig, "CML3650", "warning") == 1);
    check_nothing_live(rig);
    check_clean_reload(rig);
}

TEST_CASE("atomic reload (WP-47): a refused code proof (the bitmask of an unchanged function, CML3600) of the second compiland applies nothing") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, false, true);
    rig.enable();
    // main.cpp (compiland 1) first: an ordinary patch. logic.cpp second: f()'s statics and its `$S1` bitmask, bound to the old ones by
    // the layout, but f() itself is not in the patch, so its code cannot prove the bits (prove_bitmask_guards).
    rig.second_object = make_object({}, true);
    SynthObj o;
    const std::int32_t bss = static_cast<std::int32_t>(o.section(".bss", kData, 0x40));
    o.symbol("?s_a@?A0x1@@3HA", 0x10, bss, false, false);
    o.symbol("?n@?2??f@@YAHXZ@4HA", 0x14, bss, false, false);
    o.symbol("?m@?3??f@@YAHXZ@4HA", 0x18, bss, false, false);
    o.symbol("?$S1@?1??f@@YAHXZ@4IA", 0x1C, bss, false, false);
    Built b = o.build();
    rig.object.assign(b.owned->bytes.begin(), b.owned->bytes.end());
    changed_in_order(rig, {1, 0});
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3600");
    CHECK(r.error().message.find("bitmask guard") != std::string::npos);
    CHECK(r.error().message.find("(compiland 2 of 2, logic.cpp)") != std::string::npos);
    CHECK(rig.link_calls == 1);  // main.cpp
    CHECK(rig.seen<ipc::LoadPatch>().empty());
    CHECK(rig.seen<ipc::InstallHooks>().empty());
    CHECK(diag_count(rig, "CML3650", "warning") == 1);
    check_nothing_live(rig);
}

TEST_CASE("atomic reload (WP-47): an apply failure of the second compiland (the agent's hook-install stage) rolls the first back") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;  // what the agent answers when its stage hook-install is armed
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML4652");
    CHECK(r.error().message.find("(compiland 2 of 2, main.cpp)") != std::string::npos);
    CHECK(r.error().message.find("the 1 compiland(s) this reload had applied were rolled back") != std::string::npos);
    // logic.cpp was applied, main.cpp failed and was unloaded, then logic.cpp's hook was reverted to the original bytes (quietly)
    // and its image un-committed.
    CHECK(rig.seen<ipc::LoadPatch>().size() == 2);
    const auto hooks = rig.seen<ipc::InstallHooks>();
    REQUIRE(hooks.size() == 3);
    CHECK(hooks[0].flags == 0);
    CHECK(hooks[1].flags == 0);
    CHECK(hooks[2].flags == ipc::kInstallHooksRevert);
    REQUIRE(hooks[2].hooks.size() == 1);
    CHECK(hooks[2].hooks[0].old_entry == kModuleBase + 0x1010);
    const auto releases = rig.seen<ipc::ReleaseRange>();
    REQUIRE(releases.size() == 2);
    CHECK(releases[0].mode == ipc::ReleaseMode::UnloadPatch);  // main.cpp's patch
    CHECK(releases[1].mode == ipc::ReleaseMode::Uncommit);     // logic.cpp's, rolled back
    CHECK(diag_count(rig, "CML3651", "warning") == 1);
    CHECK(rig.events->count("patch_reverted") == 0);  // nothing of it had been announced
    check_nothing_live(rig);
    check_clean_reload(rig);
}

#if defined(CML_FAULT_INJECTION)
TEST_CASE("atomic reload (WP-47): an injected failure of the broker's send-patch stage at the second compiland rolls the first back") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    // Armed once the first compiland's hooks reach the agent, so that the stage fires for the second one.
    rig.on_hooks = [&rig](int n) {
        if (n == 1) {
            REQUIRE(rig.service->faults().arm(ipc::fault::Stage::SendPatch, 1, std::nullopt).has_value());
        }
    };
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5969");
    CHECK(r.error().message.find("were rolled back") != std::string::npos);
    CHECK(rig.seen<ipc::LoadPatch>().size() == 1);  // the second LoadPatch was never sent
    CHECK(rig.faults_left("send-patch") == 0);
    CHECK(diag_count(rig, "CML3651", "warning") == 1);
    check_nothing_live(rig);
    // The second compiland's slice was given back, logic.cpp's stays used (it was loaded).
    REQUIRE(rig.link_bases.size() == 2);
    check_clean_reload(rig);
    const auto loads = rig.seen<ipc::LoadPatch>();
    CHECK(loads[1].candidates[0].image_base == rig.link_bases[1]);
}
#endif  // CML_FAULT_INJECTION

TEST_CASE("atomic reload (WP-47): when the roll-back is refused too the reply is CML3652 and the batch stays for `revert`") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;
    rig.hooks_status_at[3] = 4305;  // the roll-back's restoring of compute_value: a thread would not leave the function
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3652");
    CHECK(r.error().message.find("CML4652") != std::string::npos);
    CHECK(r.error().message.find("CML5851") != std::string::npos);
    CHECK(diag_count(rig, "CML3652", "error") == 1);
    CHECK(rig.module->generation == 1);  // logic.cpp is live
    CHECK(rig.module->is_hooked(kModuleBase + 0x1010));
    REQUIRE(rig.module->batches.size() == 1);
    CHECK(rig.module->batches[0].patches.size() == 1);
    CHECK(rig.events->count("patch_applied") == 0);
    // Its files are not re-baselined: the next reload compiles them again.
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\logic.cpp") == 0);

    rig.hooks_status_at.clear();
    Result<Value> reverted = revert_with(rig, "last");
    REQUIRE_MESSAGE(reverted.has_value(), reverted.error().format());
    CHECK(rig.module->generation == 0);
    CHECK_FALSE(rig.module->is_hooked(kModuleBase + 0x1010));
}

TEST_CASE("atomic reload (WP-47): hooks the agent does not confirm in time stop the reload there; nothing is rolled back (CML3653)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.option("hooks_timeout_ms", Value::integer(300));
    two_dependent_units(rig);
    rig.silent_hooks_at = 1;  // logic.cpp's hooks: no HooksInstalled (synchronised mode before SyncPoint())
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5309");
    CHECK(r.error().message.find("1 compiland(s) after it were not applied") != std::string::npos);
    CHECK(diag_count(rig, "CML3653", "warning") == 1);
    CHECK(rig.seen<ipc::LoadPatch>().size() == 1);  // main.cpp was not loaded
    CHECK(rig.seen<ipc::InstallHooks>().size() == 1);  // no roll-back
    CHECK(rig.module->is_hooked(kModuleBase + 0x1010));  // remembered as installed: the hooks may still apply
    REQUIRE(rig.module->batches.size() == 1);
    CHECK(rig.module->batches[0].patches.size() == 1);
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\main.cpp") == 0);
}

TEST_CASE("atomic reload (WP-47): the second compiland's identical code is compared with the staged first one and loads nothing") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.object = make_object({}, true);
    rig.second_object = make_object();  // compute_value as the first compiland's patch has it (a header inline function, say)
    rig.changed_both();
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->get_integer("patched") == 1);
    CHECK(r->get_integer("hooks_dropped") == 1);  // main.cpp's hook: identical to the staged logic.cpp patch, never to the old image
    CHECK(rig.seen<ipc::LoadPatch>().size() == 1);
    // Both files are re-baselined: main.cpp's comparison relied on logic.cpp, which was applied.
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\logic.cpp") == 1);
    CHECK(accepted.back().count("C:\\proj\\main.cpp") == 1);
}

TEST_CASE("atomic reload (WP-47): a range taken at the first compiland's load relinks it and prepares the second again against its new addresses") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.load_collisions = 1;  // the first LoadPatch finds its range taken (CML4203)
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->get_integer("patched") == 2);
    // logic.cpp at b0 (taken), main.cpp at b1 (given back), logic.cpp again at b1, main.cpp prepared again at b2.
    REQUIRE(rig.link_bases.size() == 4);
    CHECK(rig.link_bases[2] == rig.link_bases[1]);
    CHECK(rig.link_bases[3] > rig.link_bases[2]);
    const auto loads = rig.seen<ipc::LoadPatch>();
    REQUIRE(loads.size() == 3);
    CHECK(loads[1].candidates[0].image_base == rig.link_bases[2]);
    CHECK(loads[2].candidates[0].image_base == rig.link_bases[3]);
    const auto helper = rig.module->registry.find("?new_helper@@YAHXZ");
    REQUIRE(helper.has_value());
    CHECK(helper->va == rig.link_bases[2] + 0x1020);
    bool bound = false;
    const auto all_fixups = rig.seen<ipc::ApplyFixups>();
    REQUIRE_FALSE(all_fixups.empty());
    for (const ipc::Fixup& f : all_fixups.back().fixups) {
        bound = bound || (f.rva == 0x100F && f.kind == ipc::FixupKind::Rel32 && f.value == helper->va);
    }
    CHECK(bound);  // main.cpp calls new_helper where it is now, not where the first link put it
    CHECK(r->get_integer("load_attempts") == 3);
}

// ---- WP-47 review round: what a roll-back cannot confirm, a lost agent, the memory of a fan-out ---------------------------------

TEST_CASE("atomic reload (WP-47 review): a roll-back whose hook changes the agent does not confirm in time is CML3654, never CML3651") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.option("hooks_timeout_ms", Value::integer(300));
    two_dependent_units(rig);
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;  // main.cpp's hooks fail ...
    rig.silent_hooks_at = 3;                                       // ... and the roll-back's restore gets no HooksInstalled (a revert timeout)
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3654");
    CHECK(r.error().message.find("CML4652") != std::string::npos);
    CHECK(r.error().message.find("CML5852") != std::string::npos);
    CHECK(diag_count(rig, "CML3654", "error") == 1);
    CHECK(diag_count(rig, "CML3651", "warning") == 0);
    CHECK(diag_count(rig, "CML5852", "warning") == 1);
    CHECK(rig.events->count("patch_applied") == 0);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 3);
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\logic.cpp") == 0);  // compiled again by the next reload
    CHECK(accepted.back().count("C:\\proj\\main.cpp") == 0);
}

TEST_CASE("atomic reload (WP-47 review): a roll-back whose images the agent does not un-commit is CML3654, never CML3651") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;
    rig.uncommit_status = 4299;  // an agent that refuses ReleaseRange mode Uncommit
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3654");
    CHECK(r.error().message.find("CML5855") != std::string::npos);
    CHECK(diag_count(rig, "CML3651", "warning") == 0);
    CHECK(rig.events->count("patch_applied") == 0);
}

TEST_CASE("atomic reload (WP-47 review): a roll-back refused because the module went away says the patch list was dropped (CML3652)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;
    rig.on_hooks = [&rig](int n) {
        if (n == 2) {  // the exe is no longer listed when the roll-back looks: revert_module drops the stale list (CML5856)
            ipc::ModuleList list;
            list.request_id = 90;
            list.modules.push_back({0x7FF800000000ull, 0x90000, "C:\\Windows\\System32\\ntdll.dll"});
            rig.session.on_message(list);
            rig.link->publish(rig.session);
        }
    };
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3652");
    CHECK(r.error().message.find("CML5856") != std::string::npos);
    CHECK(r.error().message.find("the module's patch list was dropped") != std::string::npos);
    CHECK(r.error().what_to_do.find("revert") == std::string::npos);
    CHECK(rig.module->batches.empty());
}

TEST_CASE("atomic reload (WP-47 review): the agent lost while applying the second compiland is CML3655; nothing is re-baselined or announced") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.close_on_load_at = 2;  // main.cpp's LoadPatch: the agent disconnects
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("(compiland 2 of 2, main.cpp)") != std::string::npos);
    CHECK(r.error().message.find("1 compiland(s) of this reload were applied before it, 1 were not") != std::string::npos);
    CHECK(diag_count(rig, "CML3655", "warning") == 1);
    CHECK(diag_count(rig, "CML3651", "warning") == 0);
    CHECK(rig.events->count("patch_applied") == 0);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 1);  // nothing was rolled back
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\logic.cpp") == 0);
    CHECK(accepted.back().count("C:\\proj\\main.cpp") == 0);
}

TEST_CASE("atomic reload (WP-47 review): a compiland's object is dropped once it is linked, so a reload holds one object at a time") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->get_integer("patched") == 2);
    const Value* patches = r->find("patches");
    REQUIRE(patches != nullptr);
    REQUIRE(patches->items().size() == 1);
    CHECK(patches->items()[0].get_integer("objects_held_peak") == 1);

    // A relink prepares the compiland again from its object file, and still holds one at a time.
    two_dependent_units(rig);
    rig.object = make_object("", true);
    rig.second_object = make_object("?new_helper@@YAHXZ");
    rig.load_collisions = static_cast<int>(rig.seen<ipc::LoadPatch>().size()) + 1;  // the next LoadPatch finds its range taken
    Result<Value> again = rig.reload();
    REQUIRE_MESSAGE(again.has_value(), again.error().format());
    const Value* p2 = again->find("patches");
    REQUIRE(p2 != nullptr);
    REQUIRE(p2->items().size() == 1);
    CHECK(p2->items()[0].get_integer("objects_held_peak") == 1);
    CHECK(again->get_integer("load_attempts") == 3);
}

TEST_CASE("atomic reload (WP-47 review): a compiland that fails when it is prepared again after a relink is named, not the relinked one") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.load_collisions = 1;
    int main_links = 0;
    rig.link_fails = [&main_links](const std::string& path) { return path.find("main.cpp") != std::string::npos && ++main_links == 2; };
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3350");
    CHECK(r.error().message.find("(compiland 2 of 2, main.cpp)") != std::string::npos);
    CHECK(r.error().message.find("when compiland 2 was prepared again after compiland 1 was relinked") != std::string::npos);
    CHECK(r.error().message.find("compiland 1 of 2") == std::string::npos);
    CHECK(r.error().message.find("nothing of this reload was applied") != std::string::npos);
    check_nothing_live(rig);
}

TEST_CASE("atomic reload (WP-47 review): the agent lost with InstallHooks in flight keeps that patch as possibly live (CML3655)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    two_dependent_units(rig);
    rig.silent_hooks_at = 2;  // main.cpp's hooks reach the agent, which then disconnects instead of answering
    rig.on_hooks = [&rig](int n) {
        if (n == 2) {
            std::thread([&rig] { rig.link->close(); }).detach();
        }
    };
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("(compiland 2 of 2, main.cpp)") != std::string::npos);
    CHECK(r.error().message.find("1 compiland(s) of this reload were applied before it, its hooks reached the agent, so it may be live, 0 other(s) were not") !=
          std::string::npos);
    CHECK(r.error().message.find("nothing of this reload was applied") == std::string::npos);
    CHECK(diag_count(rig, "CML3655", "warning") == 1);
    CHECK(rig.events->count("patch_applied") == 0);
    // Never unloaded (a live hook may target it), recorded as installed and in the batch.
    for (const ipc::ReleaseRange& rr : rig.seen<ipc::ReleaseRange>()) {
        CHECK(rr.mode != ipc::ReleaseMode::UnloadPatch);
    }
    REQUIRE(rig.module->batches.size() == 1);
    CHECK(rig.module->batches[0].patches.size() == 2);
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\logic.cpp") == 0);
    CHECK(accepted.back().count("C:\\proj\\main.cpp") == 0);
}

TEST_CASE("atomic reload (WP-47 review): a compiland that plans to nothing when it is prepared again for a relink is not re-baselined") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(rig.reload().has_value());  // logic.cpp's compute_value as make_object() has it is live (patch 1, its code recorded)
    two_dependent_units(rig);
    rig.load_collisions = static_cast<int>(rig.seen<ipc::LoadPatch>().size()) + 1;  // logic.cpp's next load finds its range taken
    int links = 0;
    rig.link_fails = [&rig, &links](const std::string& path) {
        // main.cpp's first link: logic.cpp's object file now holds what patch 1 already runs, so its preparation for the relink plans
        // to nothing.
        if (path.find("main.cpp") != std::string::npos && ++links == 1) {
            for (const std::string& out : rig.compile_outputs) {
                if (out.find("main.cpp") == std::string::npos) {
                    const std::vector<std::byte> same = make_object();
                    std::ofstream o(out, std::ios::binary | std::ios::trunc);
                    o.write(reinterpret_cast<const char*>(same.data()), static_cast<std::streamsize>(same.size()));
                }
            }
        }
        return false;
    };
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5318");
    CHECK(r.error().message.find("planned to nothing") != std::string::npos);
    CHECK(rig.module->generation == 1);  // patch 1 only
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\logic.cpp") == 0);
    CHECK(accepted.back().count("C:\\proj\\main.cpp") == 0);
}

TEST_CASE("atomic reload (WP-47 review): an unchanged compiland of a failed reload is not re-baselined") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(rig.reload().has_value());  // patch 1: compute_value as make_object() has it
    // logic.cpp recompiles to what patch 1 runs (nothing to load, compared with the live code), main.cpp is refused.
    rig.object = make_object();
    rig.second_object = make_object({}, false, "no_such_function_anywhere");
    rig.changed_both();
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3200");
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count("C:\\proj\\logic.cpp") == 0);
    CHECK(accepted.back().count("C:\\proj\\main.cpp") == 0);
}

// ---- WP-54 (ADR-0045, R-56): a reload across several modules of one process applies nothing when one module is refused ----------

namespace {

constexpr const char* kLogic = "C:\\proj\\logic.cpp";
constexpr const char* kMain = "C:\\proj\\main.cpp";

// app.exe and plugin.dll of one process, both enabled. The edit recompiles logic.cpp in app.exe (prepared and applied first: it sorts
// first) and main.cpp in plugin.dll; both hook compute_value. `plugin_object` is what main.cpp compiles to.
void cross_module(Rig& rig, std::vector<std::byte> plugin_object) {
    rig.object = make_object({}, true);
    rig.second_object = std::move(plugin_object);
    Rig::changed_unit(*rig.module, 0, kLogic);
    Rig::changed_unit(*rig.plugin_module, 1, kMain);
}

std::uint64_t generation_of_module(ModuleState& m) {
    std::lock_guard<std::mutex> lock(m.mutex);
    return m.generation;
}

// Nothing of the reload is live in either module, and nothing was announced.
void check_neither_live(Rig& rig) {
    for (ModuleState* m : {rig.module.get(), rig.plugin_module.get()}) {
        CHECK(generation_of_module(*m) == 0);
        std::lock_guard<std::mutex> lock(m->mutex);
        CHECK(m->hooked.empty());
        CHECK(m->code.empty());
        CHECK(m->batches.empty());
    }
    CHECK_FALSE(rig.module->registry.find("?new_helper@@YAHXZ").has_value());
    CHECK(rig.service->generation() == 0);
    CHECK(rig.events->count("patch_applied") == 0);
}

// The same edit without the cause: both modules are applied in one reload.
void check_both_reload(Rig& rig) {
    rig.hooks_status_at.clear();
    rig.silent_hooks_at = 0;
    rig.close_on_load_at = 0;
    rig.link_fails = nullptr;
    cross_module(rig, make_object());
    const std::size_t loads_before = rig.seen<ipc::LoadPatch>().size();
    const int applied_before = rig.events->count("patch_applied");
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->get_integer("patched") == 2);
    CHECK(r->get_integer("modules_patched") == 2);
    CHECK(r->get_integer("processes_patched") == 1);
    CHECK(r->get_integer("objects_held_peak") == 1);
    CHECK(rig.seen<ipc::LoadPatch>().size() == loads_before + 2);
    CHECK(rig.events->count("patch_applied") == applied_before + 2);
    CHECK(rig.module->is_hooked(kModuleBase + 0x1010));
    CHECK(rig.plugin_module->is_hooked(Rig::kPluginBase + 0x1010));
}

}  // namespace

TEST_CASE("cross-module reload (WP-54): the plugin refused while it is prepared applies nothing to the exe either (CML3656)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    cross_module(rig, make_object({}, false, "no_such_function_anywhere"));  // plugin.dll's main.cpp cannot be planned (CML3200)
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3200");
    CHECK(r.error().message.find("(module 2 of 2, plugin.dll); no module of process 4711 was applied") != std::string::npos);
    CHECK(r.error().message.find("(2 of 2 modules failed)") != std::string::npos);
    CHECK(rig.link_calls == 1);                    // app.exe's logic.cpp was planned and linked ...
    CHECK(rig.seen<ipc::LoadPatch>().empty());     // ... and never loaded (before WP-54 it was applied before plugin.dll was planned)
    CHECK(rig.seen<ipc::InstallHooks>().empty());
    CHECK(rig.seen<ipc::ReleaseRange>().empty());
    CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML3200"});
    CHECK(diag_count(rig, "CML3656", "warning") == 1);
    CHECK(diag_count(rig, "CML3650", "warning") == 0);  // one compiland per module
    check_neither_live(rig);
    // app.exe's file was not re-baselined.
    const auto accepted = rig.module->index->accepted_for_testing();
    REQUIRE_FALSE(accepted.empty());
    CHECK(accepted.back().count(kLogic) == 0);

    // The slice app.exe's patch was linked into was given back: the reload of the fixed edit loads it there, and patches both.
    const std::uint64_t exe_base = rig.link_bases.front();
    check_both_reload(rig);
    CHECK(rig.seen<ipc::LoadPatch>().front().candidates[0].image_base == exe_base);
}

TEST_CASE("cross-module reload (WP-54): a refusal in the first module leaves the second unprepared") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    cross_module(rig, make_object());
    rig.object = make_object({}, false, "no_such_function_anywhere");  // app.exe's logic.cpp is refused
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3200");
    CHECK(r.error().message.find("(module 1 of 2, app.exe)") != std::string::npos);
    CHECK(rig.compile_calls == 1);  // plugin.dll was not even compiled
    CHECK(rig.link_calls == 0);
    CHECK(diag_count(rig, "CML3656", "warning") == 1);
    check_neither_live(rig);
}

TEST_CASE("cross-module reload (WP-54): a module with nothing to compile changes nothing: the refusal of the other reads as for one module") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    cross_module(rig, make_object({}, false, "no_such_function_anywhere"));
    rig.unchanged();  // app.exe: nothing changed
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3200");
    CHECK(r.error().message.find("module 2 of 2") == std::string::npos);
    CHECK(r.error().message.find("(1 of 2 modules failed)") != std::string::npos);
    CHECK(diag_count(rig, "CML3656", "warning") == 0);
    check_neither_live(rig);
}

TEST_CASE("cross-module reload (WP-54): applying the plugin fails, so the exe applied before it is rolled back (CML3657)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    cross_module(rig, make_object());
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;  // plugin.dll's InstallHooks (app.exe's is the first)
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML4652");
    CHECK(r.error().message.find("(module 2 of 2, plugin.dll); the 1 module(s) of this reload applied before it (app.exe) were rolled back") != std::string::npos);
    // app.exe was applied, plugin.dll failed and was unloaded, then app.exe's hook was reverted to the original bytes (quietly) and its
    // image un-committed.
    CHECK(rig.seen<ipc::LoadPatch>().size() == 2);
    const auto hooks = rig.seen<ipc::InstallHooks>();
    REQUIRE(hooks.size() == 3);
    CHECK(hooks[0].flags == 0);
    CHECK(hooks[1].flags == 0);
    REQUIRE(hooks[1].hooks.size() == 1);
    CHECK(hooks[1].hooks[0].old_entry == Rig::kPluginBase + 0x1010);
    CHECK(hooks[2].flags == ipc::kInstallHooksRevert);
    REQUIRE(hooks[2].hooks.size() == 1);
    CHECK(hooks[2].hooks[0].old_entry == kModuleBase + 0x1010);
    const auto releases = rig.seen<ipc::ReleaseRange>();
    REQUIRE(releases.size() == 2);
    CHECK(releases[0].mode == ipc::ReleaseMode::UnloadPatch);  // plugin.dll's patch
    CHECK(releases[1].mode == ipc::ReleaseMode::Uncommit);     // app.exe's, rolled back
    CHECK(diag_count(rig, "CML3657", "warning") == 1);
    CHECK(rig.events->count("patch_reverted") == 0);  // nothing of it had been announced
    check_neither_live(rig);
    check_both_reload(rig);
}

TEST_CASE("cross-module reload (WP-54): when the exe's roll-back fails too the reply is CML3658 and its batch stays for `revert`") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    cross_module(rig, make_object());
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;
    rig.hooks_status_at[3] = 4305;  // the roll-back's restoring of app.exe's compute_value: a thread would not leave the function
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3658");
    CHECK(r.error().message.find("CML4652") != std::string::npos);
    CHECK(r.error().message.find("CML5851") != std::string::npos);
    CHECK(r.error().message.find("app.exe stay(s) recorded as this reload's batch") != std::string::npos);
    CHECK(diag_count(rig, "CML3658", "error") == 1);
    CHECK(diag_count(rig, "CML3657", "warning") == 0);
    CHECK(generation_of_module(*rig.module) == 1);  // app.exe is live
    CHECK(rig.module->is_hooked(kModuleBase + 0x1010));
    REQUIRE(rig.module->batches.size() == 1);
    CHECK(generation_of_module(*rig.plugin_module) == 0);
    CHECK(rig.plugin_module->batches.empty());
    CHECK(rig.events->count("patch_applied") == 0);

    rig.hooks_status_at.clear();
    Result<Value> reverted = revert_with(rig, "last");
    REQUIRE_MESSAGE(reverted.has_value(), reverted.error().format());
    CHECK(generation_of_module(*rig.module) == 0);
    CHECK_FALSE(rig.module->is_hooked(kModuleBase + 0x1010));
}

TEST_CASE("cross-module reload (WP-54): a roll-back the agent does not confirm in time is CML3659, never CML3657") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    rig.option("hooks_timeout_ms", Value::integer(300));
    cross_module(rig, make_object());
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;
    rig.silent_hooks_at = 3;  // the roll-back's InstallHooks gets no answer (synchronised mode before SyncPoint())
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3659");
    CHECK(r.error().message.find("CML5852") != std::string::npos);
    CHECK(diag_count(rig, "CML3659", "error") == 1);
    CHECK(diag_count(rig, "CML3657", "warning") == 0);
    check_neither_live(rig);  // the broker's state follows the roll-back
}

TEST_CASE("cross-module reload (WP-54): the plugin's hooks unconfirmed in time stop the reload there; the exe stays applied (CML3660)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    rig.option("hooks_timeout_ms", Value::integer(300));
    cross_module(rig, make_object());
    rig.silent_hooks_at = 2;  // plugin.dll's hooks: no HooksInstalled
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5309");
    CHECK(diag_count(rig, "CML3660", "warning") == 1);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 2);  // nothing was rolled back
    CHECK(generation_of_module(*rig.module) == 1);
    CHECK(rig.events->count("patch_applied") == 1);    // app.exe's: it is live
    CHECK(rig.plugin_module->is_hooked(Rig::kPluginBase + 0x1010));  // recorded as installed: it may become live
}

TEST_CASE("cross-module reload (WP-54): the agent lost while the plugin is applied rolls nothing back and announces nothing (CML3661)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    cross_module(rig, make_object());
    rig.close_on_load_at = 2;  // plugin.dll's LoadPatch: the agent disconnects
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("the agent is gone: 1 module(s) of this reload were applied before it (app.exe), 0 after it were not") != std::string::npos);
    CHECK(diag_count(rig, "CML3661", "warning") == 1);
    CHECK(rig.events->count("patch_applied") == 0);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 1);  // nothing was rolled back
    CHECK(rig.module->batches.size() == 1);            // app.exe's stays recorded
}

TEST_CASE("cross-module reload (WP-54): processes stay independent; a refusal in one leaves the modules of the other applied") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    rig.enable2();  // a second process running app.exe only
    cross_module(rig, make_object());
    Rig::changed_unit(*rig.module2, 0, kLogic);
    rig.link_fails = [](const std::string& path) { return path.find("p4712") != std::string::npos; };  // the second process's link
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML3350");
    CHECK(r.error().message.find("(1 of 3 modules failed)") != std::string::npos);
    CHECK(diag_count(rig, "CML3656", "warning") == 0);
    CHECK(generation_of_module(*rig.module) == 1);
    CHECK(generation_of_module(*rig.plugin_module) == 1);
    CHECK(generation_of_module(*rig.module2) == 0);
    CHECK(rig.events->count("patch_applied") == 2);
}

namespace {

// plugin.dll's next sweep reports logic.cpp (compiland 0) and main.cpp (compiland 1): two compilands of the plugin.
void plugin_both_units(Rig& rig) {
    rig.plugin_module->index->set_sweep_override_for_testing([]() -> Result<ModuleIndex::Sweep> {
        ModuleIndex::Sweep s;
        s.changed = {kLogic, kMain};
        s.compilands = {0, 1};
        s.file_compilands[kLogic] = {0};
        s.file_compilands[kMain] = {1};
        s.stamps[kLogic] = FileStamp{1, 2, 3};
        s.stamps[kMain] = FileStamp{4, 5, 6};
        return s;
    });
}

// The diag events of `id`: their stage and message.
std::vector<std::pair<std::string, std::string>> diag_events(Rig& rig, const std::string& id) {
    std::lock_guard<std::mutex> lock(rig.events->mutex);
    std::vector<std::pair<std::string, std::string>> out;
    for (const Event& e : rig.events->events) {
        if (e.name == "diag" && e.body.get_string("id") == id) {
            out.emplace_back(e.body.get_string("stage"), e.body.get_string("message"));
        }
    }
    return out;
}

}  // namespace

TEST_CASE("cross-module reload (WP-54 review): the plugin's first compiland stays live when its second one's hooks are unconfirmed: it is announced") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    rig.option("hooks_timeout_ms", Value::integer(300));
    rig.object = make_object({}, true);
    rig.second_object = make_object("?new_helper@@YAHXZ");
    rig.unchanged();  // app.exe has nothing to compile: the reload reads as one of plugin.dll alone
    plugin_both_units(rig);
    rig.silent_hooks_at = 2;  // plugin.dll's second compiland: no HooksInstalled
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5309");
    CHECK(diag_count(rig, "CML3653", "warning") == 1);
    CHECK(diag_count(rig, "CML3660", "warning") == 0);
    CHECK(generation_of_module(*rig.plugin_module) == 1);  // the first compiland is live and recorded ...
    CHECK(rig.events->count("patch_applied") == 1);        // ... and announced, as before WP-54 (0 in 8f1316a)
}

TEST_CASE("cross-module reload (WP-54 review): unconfirmed hooks in the plugin's second compiland announce the exe and the plugin's first (CML3660)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    rig.option("hooks_timeout_ms", Value::integer(300));
    rig.object = make_object({}, true);
    rig.second_object = make_object("?new_helper@@YAHXZ");
    Rig::changed_unit(*rig.module, 0, kLogic);
    plugin_both_units(rig);
    rig.silent_hooks_at = 3;  // app.exe's hooks (1), plugin.dll's first (2), plugin.dll's second: no answer
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5309");
    CHECK(diag_count(rig, "CML3653", "warning") == 1);
    CHECK(diag_count(rig, "CML3660", "warning") == 1);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 3);  // nothing was rolled back
    CHECK(generation_of_module(*rig.module) == 1);
    CHECK(generation_of_module(*rig.plugin_module) == 1);
    CHECK(rig.events->count("patch_applied") == 2);  // app.exe's and plugin.dll's first compiland (1 in 8f1316a)
}

// Needs a source file the module index tracks (the real sweep): pdb::normalize_path makes every path a Windows one, so only on
// Windows (as the WP-45 tests below).
#if defined(_WIN32)
TEST_CASE("cross-module reload (WP-54 review): a rolled-back exe gets back the baseline stamps it had, so the next reload patches both modules") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);  // logic.cpp is a real file, tracked by both modules' baselines; the real sweep runs
    rig.enable_with_plugin();
    const std::string tracked = pdb::normalize_path(rig.logic_src);  // the baseline's spelling of the file
    const auto stamp_of = [&tracked](ModuleState& m) {
        const auto stamps = m.index->baseline_stamps({tracked});
        REQUIRE(stamps.count(tracked) == 1);
        return stamps.at(tracked);
    };
    const FileStamp exe_before = stamp_of(*rig.module);
    const FileStamp plugin_before = stamp_of(*rig.plugin_module);
    rig.write_logic(2);  // logic.cpp is compiland 0 of both modules
    rig.hooks_status_at[2] = ipc::fault::ids::kAgentHookInstall;  // plugin.dll's InstallHooks fails: app.exe is rolled back
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML4652");
    CHECK(diag_count(rig, "CML3657", "warning") == 1);
    CHECK(generation_of_module(*rig.module) == 0);
    CHECK(generation_of_module(*rig.plugin_module) == 0);
    // app.exe's finish() had re-baselined logic.cpp; the roll-back put the stamp it replaced back, and plugin.dll never took it.
    const FileStamp exe_after = stamp_of(*rig.module);
    const FileStamp plugin_after = stamp_of(*rig.plugin_module);
    CHECK(exe_after.hash == exe_before.hash);
    CHECK(exe_after.size == exe_before.size);
    CHECK(exe_after.mtime == exe_before.mtime);
    CHECK(plugin_after.hash == plugin_before.hash);
    // So the real sweep finds the edit again in both modules, and the reload applies it to both.
    rig.hooks_status_at.clear();
    Result<Value> again = rig.reload();
    REQUIRE_MESSAGE(again.has_value(), again.error().format());
    CHECK(again->get_integer("modules_patched") == 2);
    CHECK(generation_of_module(*rig.module) == 1);
    CHECK(generation_of_module(*rig.plugin_module) == 1);
    CHECK(stamp_of(*rig.module).hash != exe_before.hash);  // re-baselined now
}

#endif  // _WIN32

TEST_CASE("cross-module reload (WP-54 review): CML3656 goes by the diagnostic: a compile error or an injected fault is a failure, a planner refusal a refusal") {
    QuietLogs quiet;
    {
        Rig rig;
        rig.enable_with_plugin();
        cross_module(rig, make_object());
        rig.compile_hook = [&rig] { rig.fail_compile = rig.compile_calls == 2; };  // plugin.dll's compile (app.exe's is the first)
        rig.compile_errors = {};
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML2200");
        CHECK(rig.seen<ipc::LoadPatch>().empty());
        const auto notes = diag_events(rig, "CML3656");
        REQUIRE(notes.size() == 1);
        CHECK(notes[0].first == "compile");
        CHECK(notes[0].second.find("stopped at module 2 of 2 (plugin.dll), which failed while it was prepared (stage compile, CML2200)") != std::string::npos);
        CHECK(notes[0].second.find("refused") == std::string::npos);
    }
    {
        Rig rig;
        rig.enable_with_plugin();
        cross_module(rig, make_object({}, false, "no_such_function_anywhere"));
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        const auto notes = diag_events(rig, "CML3656");
        REQUIRE(notes.size() == 1);
        CHECK(notes[0].first == "plan");
        CHECK(notes[0].second.find("was refused at module 2 of 2 (plugin.dll, CML3200)") != std::string::npos);
    }
#if defined(CML_FAULT_INJECTION)
    {
        // An injected fault at stage plan (CML5966) is a failure, not a refusal: the diagnostic decides, not the stage.
        Rig rig;
        rig.enable_with_plugin();
        cross_module(rig, make_object());
        rig.compile_hook = [&rig] {
            if (rig.compile_calls == 2) {  // plugin.dll's compile: app.exe has been planned already
                REQUIRE(rig.service->faults().arm(ipc::fault::Stage::BindPlan, 1, std::nullopt).has_value());
            }
        };
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5966");
        const auto notes = diag_events(rig, "CML3656");
        REQUIRE(notes.size() == 1);
        CHECK(notes[0].first == "plan");
        CHECK(notes[0].second.find("stopped at module 2 of 2 (plugin.dll), which failed while it was prepared (stage plan, CML5966)") != std::string::npos);
        CHECK(notes[0].second.find("refused") == std::string::npos);
    }
#endif
}

TEST_CASE("cross-module reload (WP-54 review): with release_pdb_after_reload a module's PDB is released when its own run ends, not with the process's") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    rig.option("release_pdb_after_reload", Value::boolean(true));
    // app.exe has nothing to compile: its run ends with its prepare, before plugin.dll is compiled.
    rig.unchanged();
    Rig::changed_unit(*rig.plugin_module, 1, kMain);
    rig.second_object = make_object();
    int exe_mapped_during_plugin = -1;
    rig.compile_hook = [&rig, &exe_mapped_during_plugin] { exe_mapped_during_plugin = rig.module->index->pdb() != nullptr ? 1 : 0; };
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(exe_mapped_during_plugin == 0);  // 1 in 8f1316a: released only when the whole process's reload ended
    CHECK(rig.plugin_module->index->pdb() == nullptr);

}

TEST_CASE("cross-module reload (WP-54 review): with release_pdb_after_reload the exe's PDB is released once the exe is applied, before the plugin") {
    QuietLogs quiet;
    Rig rig;
    rig.enable_with_plugin();
    rig.option("release_pdb_after_reload", Value::boolean(true));
    cross_module(rig, make_object());
    int exe_mapped_at_plugin_hooks = -1;
    rig.on_hooks = [&rig, &exe_mapped_at_plugin_hooks](int n) {
        if (n == 2) {  // plugin.dll's InstallHooks
            exe_mapped_at_plugin_hooks = rig.module->index->pdb() != nullptr ? 1 : 0;
        }
    };
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->get_integer("modules_patched") == 2);
    CHECK(exe_mapped_at_plugin_hooks == 0);  // 1 in 8f1316a
    CHECK(rig.module->index->pdb() == nullptr);
    CHECK(rig.plugin_module->index->pdb() == nullptr);
}

TEST_CASE("set-option compile_on_save validates, reports the previous value and starts and stops the watcher (WP-14)") {
    QuietLogs quiet;
    Rig rig;
    std::atomic<int> factory_calls{0};
    rig.service->set_watcher_factory_for_testing(
        [&](const std::vector<watch::WatchRoot>&, watch::DirectoryWatcher::Sink, std::vector<Diag>*) -> Result<std::unique_ptr<watch::DirectoryWatcher>> {
            ++factory_calls;
            return Diag::make(5503, "fake", "none");
        });
    rig.enable();
    CHECK_FALSE(rig.service->options().compile_on_save);
    Value args = Value::object();
    args.set("name", Value::string("compile_on_save"));
    args.set("value", Value::integer(1));  // wrong type
    CHECK(rig.service->set_option(args).error().id() == "CML5311");
    CHECK_FALSE(rig.service->options().compile_on_save);
    args.set("value", Value::boolean(true));
    Result<Value> on = rig.service->set_option(args);
    REQUIRE(on.has_value());
    CHECK(on->find("previous")->as_bool() == false);
    CHECK(rig.service->options().compile_on_save);
    // The synthetic PDB lists files that do not exist: nothing is tracked, so no directory is watched.
    CHECK(factory_calls.load() == 0);
    rig.service->rearm_save_watcher();  // harmless
    args.set("value", Value::boolean(false));
    Result<Value> off = rig.service->set_option(args);
    REQUIRE(off.has_value());
    CHECK(off->find("previous")->as_bool() == true);
    CHECK_FALSE(rig.service->options().compile_on_save);
}

TEST_CASE("reload_for_save: busy and not-ready are quiet; a ready module is compiled (WP-14)") {
    QuietLogs quiet;
    {
        // No module at all: nothing to do, and no CML5300 event.
        Rig rig;
        CHECK(rig.service->reload_for_save() == SaveWatcherHooks::ReloadResult::Done);
        CHECK(rig.events->diag_ids().empty());
    }
    {
        // A module whose index failed is skipped without a failed reload.
        Rig rig;
        std::filesystem::remove(std::filesystem::path(rig.dir.file("app.pdb")));
        ipc::Hello hello;
        hello.request_id = 1;
        hello.pid = kPid;
        rig.session.on_message(hello);
        ipc::ModuleList list;
        list.request_id = 2;
        list.modules.push_back({kModuleBase, 0x4000, rig.exe});
        rig.session.on_message(list);
        ipc::EnableModule enable_module;
        enable_module.request_id = 3;
        enable_module.path = rig.exe;
        rig.session.on_message(enable_module);
        rig.link->publish(rig.session);
        rig.service->on_session_changed(1);
        auto module = rig.service->module_state(1, rig.exe);
        REQUIRE(module != nullptr);
        CHECK(module->index->wait(20000));
        CHECK(rig.service->reload_for_save() == SaveWatcherHooks::ReloadResult::Done);
        CHECK(rig.events->diag_ids().empty());
        CHECK(rig.compile_calls == 0);
    }
    {
        // A reload is running: the automatic one says Busy and publishes nothing.
        Rig rig;
        rig.enable();
        rig.changed();
        std::mutex m;
        std::condition_variable cv;
        bool entered = false;
        bool release = false;
        rig.compile_hook = [&] {
            std::unique_lock<std::mutex> lock(m);
            entered = true;
            cv.notify_all();
            cv.wait(lock, [&] { return release; });
        };
        Result<Value> first = Diag::make(5300, "unset", "");
        std::thread worker([&] { first = rig.reload(); });
        {
            std::unique_lock<std::mutex> lock(m);
            cv.wait(lock, [&] { return entered; });
        }
        CHECK(rig.service->reload_for_save() == SaveWatcherHooks::ReloadResult::Busy);
        CHECK(rig.events->diag_ids().empty());
        {
            std::lock_guard<std::mutex> lock(m);
            release = true;
        }
        cv.notify_all();
        worker.join();
        CHECK(first.has_value());
    }
    {
        // A ready module with a change is compiled.
        Rig rig;
        rig.enable();
        rig.changed();
        CHECK(rig.service->reload_for_save() == SaveWatcherHooks::ReloadResult::Done);
        CHECK(rig.compile_calls >= 1);
    }
}

// ---- WP-15: header dependency handling ----------------------------------------------------------------------------

TEST_CASE("reload: a changed file of a precompiled header is refused with CML5550 before anything is compiled") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.module->index->set_sweep_override_for_testing([]() -> Result<ModuleIndex::Sweep> {
        ModuleIndex::Sweep s;
        const std::string pch = "C:\\proj\\pch.h";
        s.changed = {pch};
        s.compilands = {0, 1};
        s.file_compilands[pch] = {0, 1};
        s.pch_headers = {pch};
        s.stamps[pch] = FileStamp{1, 2, 3};
        return s;
    });
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5550");
    CHECK(r.error().message.find("pch.h") != std::string::npos);
    CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML5550"});
    CHECK(rig.compile_calls == 0);
    CHECK(rig.requests.empty());
    CHECK(rig.module->index->accepted_for_testing().empty());  // still "changed": reverting it makes the next reload a no-op
}

TEST_CASE("reload: more affected compilands than max_affected_compilands needs a confirmation (CML5551)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed_both();
    rig.second_object = make_object({}, false, "no_such_function_anywhere");  // stops after the compile stage; the cap is what is tested
    SUBCASE("above the limit and not confirmed: nothing is compiled and the count is named") {
        rig.option("max_affected_compilands", Value::integer(1));
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5551");
        CHECK(r.error().message.find("2 compilands") != std::string::npos);
        CHECK(r.error().what_to_do.find("confirm") != std::string::npos);
        CHECK(rig.compile_calls == 0);
        CHECK(rig.requests.empty());
    }
    SUBCASE("confirmed: the reload proceeds") {
        rig.option("max_affected_compilands", Value::integer(1));
        Value args = Value::object();
        args.set("confirm", Value::boolean(true));
        Result<Value> r = rig.service->reload(args);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML3200");  // got as far as planning
        CHECK(rig.compile_calls >= 1);
    }
    SUBCASE("at the limit no confirmation is needed") {
        rig.option("max_affected_compilands", Value::integer(2));
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML3200");
    }
    SUBCASE("with the limit off no confirmation is needed") {
        rig.option("max_affected_compilands", Value::integer(0));
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML3200");
    }
    SUBCASE("'confirm' must be a boolean") {
        Value args = Value::object();
        args.set("confirm", Value::string("yes"));
        Result<Value> r = rig.service->reload(args);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5311");
    }
}

TEST_CASE("reload: one compile call for all units; progress is reported per finished unit") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed_both();
    rig.second_object = make_object({}, false, "no_such_function_anywhere");
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(rig.events->count("progress") == 3);  // 0/2, 1/2, 2/2
}

TEST_CASE("reload: a compile driver that returns too few results fails the missing units (CML5318)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed_both();
    rig.short_results = true;
    Result<Value> r = rig.reload();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().id() == "CML5318");
    CHECK(r.error().message.find("main.cpp") != std::string::npos);
    CHECK(rig.requests.empty());
}

TEST_CASE("reload: a /Yu compiland whose precompiled header cannot be determined is refused (CML5552), whatever the scan finds") {
    QuietLogs quiet;
    SUBCASE("/Yu without a header name: no file to track, no .pch known to be current") {
        Rig rig(false, "/Yu");
        rig.enable();
        rig.changed();
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5552");
        CHECK(r.error().message.find("precompiled header") != std::string::npos);
        CHECK(rig.compile_calls == 0);
    }
    SUBCASE("/Yu naming a header that is not on disk is refused as well") {
        Rig rig(false, "/Yupch.h");
        rig.enable();
        rig.changed();
        Result<Value> r = rig.reload();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().id() == "CML5552");
        CHECK(rig.compile_calls == 0);
    }
    SUBCASE("a TU without a precompiled header is not affected") {
        Rig rig;
        rig.enable();
        rig.changed();
        Result<Value> r = rig.reload();
        CHECK(r.has_value());
    }
}

// ---- WP-16: one compile per distinct command line, link and load per module ------------------------------------------------

TEST_CASE("reload result: compiler runs, reused results, relinks and the modules / processes that were patched") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    rig.load_collisions = 1;
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->get_integer("patched") == 1);
    CHECK(r->get_integer("compiled") == 1);
    CHECK(r->get_integer("compile_reused") == 0);
    CHECK(r->get_integer("load_attempts") == 2);  // one patch, one relink at another base
    CHECK(r->get_integer("modules_patched") == 1);
    CHECK(r->get_integer("processes_patched") == 1);
    CHECK(rig.compile_calls == 1);

    // A reload that changes nothing compiles and loads nothing.
    rig.unchanged();
    Result<Value> idle = rig.reload();
    REQUIRE_MESSAGE(idle.has_value(), idle.error().format());
    CHECK(idle->get_integer("compiled") == 0);
    CHECK(idle->get_integer("load_attempts") == 0);
    CHECK(idle->get_integer("modules_patched") == 0);
    CHECK(idle->get_integer("processes_patched") == 0);
}

TEST_CASE("compile cache: the same command line is compiled once for the modules of one reload; the next reload compiles again") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    // WP-25: reloading identical code loads nothing; this test is about the compile cache, so hook everything.
    rig.option("narrow_hooks", Value::boolean(false));
    const ReloadOptions options = rig.service->options();
    PipelineContext ctx;
    ctx.session_dir = rig.service->session_dir();
    ctx.options = &options;
    ctx.events = &rig.bus;
    ctx.exports = std::make_shared<ExportCache>();
    ctx.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    ctx.compile_cache = std::make_shared<CompileCache>();
    PatchPipeline pipeline(rig.pipeline_env);

    // The first run compiles; a second run of the same command line (another process would do this) takes the result.
    rig.changed();
    Result<PatchReport> first = pipeline.patch_module(*rig.link, *rig.module, ctx);
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    CHECK(first->compiled == 1);
    CHECK(first->compile_reused == 0);
    rig.changed();
    Result<PatchReport> second = pipeline.patch_module(*rig.link, *rig.module, ctx);
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK(second->compiled == 0);
    CHECK(second->compile_reused == 1);
    CHECK(rig.compile_calls == 1);
    CHECK(rig.seen<ipc::LoadPatch>().size() == 2);  // loading is per module: both runs linked and loaded their own patch
    CHECK(rig.link_calls == 2);

    // A new reload has a new cache.
    ctx.compile_cache = std::make_shared<CompileCache>();
    rig.changed();
    Result<PatchReport> third = pipeline.patch_module(*rig.link, *rig.module, ctx);
    REQUIRE_MESSAGE(third.has_value(), third.error().format());
    CHECK(third->compiled == 1);
    CHECK(rig.compile_calls == 2);
}

TEST_CASE("compile cache: a failed compile is shared too and every module reports it") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.fail_compile = true;
    const ReloadOptions options = rig.service->options();
    PipelineContext ctx;
    ctx.session_dir = rig.service->session_dir();
    ctx.options = &options;
    ctx.events = &rig.bus;
    ctx.exports = std::make_shared<ExportCache>();
    ctx.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    ctx.compile_cache = std::make_shared<CompileCache>();
    PatchPipeline pipeline(rig.pipeline_env);
    rig.changed();
    Result<PatchReport> first = pipeline.patch_module(*rig.link, *rig.module, ctx);
    REQUIRE_FALSE(first.has_value());
    CHECK(first.error().code == 2200);
    rig.changed();
    Result<PatchReport> second = pipeline.patch_module(*rig.link, *rig.module, ctx);
    REQUIRE_FALSE(second.has_value());
    CHECK(second.error().code == 2200);
    CHECK(rig.compile_calls == 1);  // the compiler ran once
}

TEST_CASE("compile cache: the key follows everything that decides what the compiler is asked to do") {
    toolchain::CompileRecord a;
    a.cwd = "C:\\proj";
    a.compiler = "C:\\VC\\cl.exe";
    a.args = {"/c", "/Zi", "x.cpp"};
    a.source = "C:\\proj\\x.cpp";
    toolchain::CompileRecord same = a;
    CHECK(CompileCache::key_of(a) == CompileCache::key_of(same));
    toolchain::CompileRecord other_args = a;
    other_args.args.push_back("/DFOO");
    CHECK(CompileCache::key_of(a) != CompileCache::key_of(other_args));
    toolchain::CompileRecord other_cwd = a;
    other_cwd.cwd = "C:\\other";
    CHECK(CompileCache::key_of(a) != CompileCache::key_of(other_cwd));
    toolchain::CompileRecord other_source = a;
    other_source.source = "C:\\proj\\y.cpp";
    CHECK(CompileCache::key_of(a) != CompileCache::key_of(other_source));
    toolchain::CompileRecord other_compiler = a;
    other_compiler.compiler = "C:\\llvm\\clang-cl.exe";
    CHECK(CompileCache::key_of(a) != CompileCache::key_of(other_compiler));
    // The argument boundaries count: {"/D", "FOO"} is not {"/DFOO"}.
    toolchain::CompileRecord split = a;
    split.args = {"/c", "/Zi", "/D", "FOO"};
    toolchain::CompileRecord joined = a;
    joined.args = {"/c", "/Zi", "/DFOO"};
    CHECK(CompileCache::key_of(split) != CompileCache::key_of(joined));

    CompileCache cache;
    CHECK_FALSE(cache.find("k1").has_value());
    CompileCache::Entry entry;
    entry.outcome.object_path = "C:\\o.obj";
    cache.put("k1", entry);
    REQUIRE(cache.find("k1").has_value());
    CHECK(cache.find("k1")->outcome.object_path == "C:\\o.obj");
    CHECK_FALSE(cache.find("k2").has_value());
}

TEST_CASE("compile cache: a reused result replays the compiler's warnings for the second module") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.compile_warning = true;
    const ReloadOptions options = rig.service->options();
    PipelineContext ctx;
    ctx.session_dir = rig.service->session_dir();
    ctx.options = &options;
    ctx.events = &rig.bus;
    ctx.exports = std::make_shared<ExportCache>();
    ctx.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    ctx.compile_cache = std::make_shared<CompileCache>();
    PatchPipeline pipeline(rig.pipeline_env);
    rig.changed();
    Result<PatchReport> first = pipeline.patch_module(*rig.link, *rig.module, ctx);
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    rig.changed();
    Result<PatchReport> second = pipeline.patch_module(*rig.link, *rig.module, ctx);
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK(second->compile_reused == 1);
    const auto count_2201 = [](const PatchReport& r) {
        int n = 0;
        for (const Diag& w : r.warnings) {
            n += w.code == 2201 ? 1 : 0;
        }
        return n;
    };
    CHECK(count_2201(*first) == 1);
    CHECK(count_2201(*second) == 1);
    CHECK(rig.compile_calls == 1);
}

TEST_CASE("compile objects go below a per-process directory, so two processes never share an object path") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    REQUIRE(rig.compile_outputs.size() == 1);
    const std::string marker = "/app.exe/p" + std::to_string(kPid) + "/obj";
    std::string normalised = rig.compile_outputs[0];
    for (char& c : normalised) {
        c = c == '\\' ? '/' : c;
    }
    CHECK_MESSAGE(normalised.find(marker) != std::string::npos, normalised);
}

TEST_CASE("compile cache: a cached failure stops a module before it compiles anything else") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.fail_compile = true;
    const ReloadOptions options = rig.service->options();
    PipelineContext ctx;
    ctx.session_dir = rig.service->session_dir();
    ctx.options = &options;
    ctx.events = &rig.bus;
    ctx.exports = std::make_shared<ExportCache>();
    ctx.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    ctx.compile_cache = std::make_shared<CompileCache>();
    PatchPipeline pipeline(rig.pipeline_env);
    rig.changed_both();  // compilands 0 and 1: both fail on the first run
    REQUIRE_FALSE(pipeline.patch_module(*rig.link, *rig.module, ctx).has_value());
    const int calls = rig.compile_calls;
    rig.changed_both();
    Result<PatchReport> second = pipeline.patch_module(*rig.link, *rig.module, ctx);
    REQUIRE_FALSE(second.has_value());
    CHECK(second.error().code == 2200);
    CHECK(rig.compile_calls == calls);
}

TEST_CASE("reload_for_save: a change above max_affected_compilands (CML5551) is reported once and nothing is compiled or confirmed (WP-14 + WP-15)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.option("max_affected_compilands", Value::integer(1));
    rig.changed_both();  // two compilands
    const int calls = rig.compile_calls;
    CHECK(rig.service->reload_for_save() == SaveWatcherHooks::ReloadResult::Done);
    CHECK(rig.compile_calls == calls);
    CHECK(rig.events->diag_ids() == std::vector<std::string>{"CML5551"});
    // The explicit reload still refuses, and "confirm" still lets it through.
    Result<Value> refused = rig.reload();
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().id() == "CML5551");
    Value args = Value::object();
    args.set("confirm", Value::boolean(true));
    CHECK(rig.service->reload(args).has_value());
}

#if defined(_WIN32)
TEST_CASE("compile on save watches the headers that only the include scan finds (WP-14 + WP-15)") {
    QuietLogs quiet;
    testpdb::TempDir dir;
    const auto write_text = [](const std::string& path, const std::string& text) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << text;
    };
    std::filesystem::create_directories(std::filesystem::path(dir.dir()) / "inc");
    write_text(dir.file("logic.cpp"), "#include \"inc/dep.h\"\nint compute_value() { return VALUE; }\n");
    write_text(dir.file("inc\\dep.h"), "#pragma once\n#define VALUE 1\n");
    SynthWorld w;
    w.tu().symbols.envblock({{"cwd", dir.dir()}, {"cl", "C:\\VC\\bin\\cl.exe"}, {"cmd", "/c /Zi /Gy logic.cpp"}, {"src", dir.file("logic.cpp")}});
    w.proc(w.tu(), "compute_value", 0x10);
    w.pub_func("?compute_value@@YAHXZ", 0x10);
    w.spec.guid = kGuid;
    w.spec.age = 5;
    const std::string pdb = dir.file("app.pdb");
    testpdb::write_file(pdb, testpdb::build(w.spec));
    const std::string exe = dir.file("app.exe");
    testpdb::write_file(exe, testpdb::build_pe(kGuid, 5, "C:\\build\\app.pdb"));

    ModuleIndexSpec spec;
    spec.module_path = exe;
    spec.pdb_path = pdb;
    std::shared_ptr<ModuleIndex> index = ModuleIndex::start(spec);
    REQUIRE(index->wait(30000));
    REQUIRE(index->status().state == IndexState::Ready);
    CHECK(index->scanned_headers() >= 1);

    const std::string header = pdb::normalize_path(dir.file("inc\\dep.h"));
    const std::vector<std::string> tracked = index->tracked_files();
    CHECK(std::find(tracked.begin(), tracked.end(), header) != tracked.end());
    // ... so its directory is one of the watched roots.
    const std::vector<watch::WatchRoot> roots = watch::plan_watch_roots(tracked);
    bool watched = false;
    for (const watch::WatchRoot& r : roots) {
        watched = watched || r.directory == pdb::normalize_path(dir.file("inc"));
    }
    CHECK(watched);
}
#endif

// ---- WP-25: unchanged-function elision ---------------------------------------------------------------------------------

namespace {

// The diag events of one severity and id the rig's listener has seen.
int count_diag(Rig& rig, const std::string& id, const std::string& severity) {
    std::lock_guard<std::mutex> lock(rig.events->mutex);
    int n = 0;
    for (const Event& e : rig.events->events) {
        if (e.name == "diag" && e.body.get_string("id") == id && e.body.get_string("severity") == severity) {
            ++n;
        }
    }
    return n;
}

}  // namespace

TEST_CASE("elision: a reload that recompiles to identical code loads nothing, advances nothing and warns CML3450") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    Result<Value> first = rig.reload();
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    CHECK(first->get_integer("hooks_planned") == 1);
    CHECK(first->get_integer("hooks_dropped") == 0);
    CHECK(first->get_integer("hooks_installed") == 1);
    CHECK_FALSE(first->get_bool("no_functional_change"));
    CHECK(count_diag(rig, "CML3450", "warning") == 0);
    REQUIRE(rig.module->generation == 1);

    // The same object again: compute_value is hooked by patch 1 and equals what patch 1 put there.
    rig.changed();
    Result<Value> second = rig.reload();
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK(second->get_integer("patched") == 0);
    CHECK(second->get_integer("hooks_planned") == 1);
    CHECK(second->get_integer("hooks_dropped") == 1);
    CHECK(second->get_integer("hooks_installed") == 0);
    CHECK(second->get_integer("modules_unchanged") == 1);
    CHECK(second->get_bool("no_functional_change"));
    CHECK(second->get_integer("generation") == 1);
    CHECK(rig.module->generation == 1);
    CHECK(rig.service->generation() == 1);
    // Nothing reached the agent for the second reload: one load, one hook request, no unload.
    CHECK(rig.seen<ipc::LoadPatch>().size() == 1);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 1);
    CHECK(rig.seen<ipc::ReleaseRange>().empty());
    CHECK(rig.link_calls == 1);
    // The warning is in the response and a diag event; no patch_applied event for the empty reload.
    const Value* module_report = second->find("patches");  // the warnings are per module report (no second copy at the top)
    REQUIRE(module_report != nullptr);
    REQUIRE(module_report->items().size() == 1);
    CHECK(second->find("warnings") == nullptr);
    const Value* warnings = module_report->items()[0].find("warnings");
    REQUIRE(warnings != nullptr);
    bool in_response = false;
    for (const Value& w : warnings->items()) {
        in_response = in_response || (w.as_string().find("CML3450") != std::string::npos && w.as_string().find("identical code") != std::string::npos);
    }
    CHECK(in_response);
    CHECK(count_diag(rig, "CML3450", "warning") == 1);
    CHECK(rig.events->count("patch_applied") == 1);
    CHECK(rig.events->diag_ids().empty());  // a warning, not an error
    // The source baseline moved on, so the next sweep does not report the file again.
    CHECK(rig.module->index->accepted_for_testing().size() == 2);
}

TEST_CASE("elision: a partly unchanged reload reports how many hooks were dropped") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(rig.reload().has_value());
    // Patch 2: compute_value is unchanged, but the object now also defines a new function, so it is loaded without a hook.
    rig.object = make_object({}, true);
    rig.changed();
    Result<Value> second = rig.reload();
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK(second->get_integer("patched") == 1);
    CHECK(second->get_integer("hooks_planned") == 1);
    CHECK(second->get_integer("hooks_dropped") == 1);
    CHECK(second->get_integer("hooks_installed") == 0);
    CHECK_FALSE(second->get_bool("no_functional_change"));
    CHECK(count_diag(rig, "CML3450", "warning") == 0);
    const auto patch_events = [&] {
        std::lock_guard<std::mutex> lock(rig.events->mutex);
        std::vector<Value> v;
        for (const Event& e : rig.events->events) {
            if (e.name == "patch_applied") {
                v.push_back(e.body);
            }
        }
        return v;
    }();
    REQUIRE(patch_events.size() == 2);
    CHECK(patch_events[1].get_integer("hooks_planned") == 1);
    CHECK(patch_events[1].get_integer("hooks_dropped") == 1);
    CHECK(patch_events[1].get_integer("hooks") == 0);
}

TEST_CASE("elision: a function that changed since the earlier patch is hooked again, one that did not is not") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(rig.reload().has_value());
    // Patch 2 calls a function patch 1 did not know: other relocations, so compute_value differs from patch 1's code.
    rig.object = make_object({}, true);
    rig.changed();
    REQUIRE(rig.reload().has_value());  // defines new_helper (loaded, compute_value dropped)
    rig.object = make_object("?new_helper@@YAHXZ");
    rig.changed();
    Result<Value> third = rig.reload();
    REQUIRE_MESSAGE(third.has_value(), third.error().format());
    CHECK(third->get_integer("hooks_planned") == 1);
    CHECK(third->get_integer("hooks_dropped") == 0);
    CHECK(third->get_integer("hooks_installed") == 1);
    CHECK_FALSE(third->get_bool("no_functional_change"));
}

TEST_CASE("elision: narrow_hooks false hooks everything again, and a no-op reload then still loads") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(rig.reload().has_value());
    rig.option("narrow_hooks", Value::boolean(false));
    rig.changed();
    Result<Value> second = rig.reload();
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK(second->get_integer("patched") == 1);
    CHECK(second->get_integer("hooks_dropped") == 0);
    CHECK(second->get_integer("hooks_installed") == 1);
    CHECK_FALSE(second->get_bool("no_functional_change"));
}

// ---- WP-25 review items ------------------------------------------------------------------------------------------------

namespace {

// The module file the rig's pipeline compares with: the synthetic PE instead of the minimal one, with 8 zero bytes where the
// PDB puts g_const (RVA 0x2030, inside .rdata's raw data).
void use_rich_module_file(Rig& rig) {
    cml_test::PeBytes pe = cml_test::build_pe_on_disk();
    for (std::size_t i = 0; i < 8; ++i) {
        pe[cml_test::rdata_off(0x2030) + i] = 0;
    }
    std::ofstream out(rig.exe, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(pe.data()), static_cast<std::streamsize>(pe.size()));
    out.close();
    rig.module->image_slot->forget_for_testing();  // the pipeline reads the file again
}

Value module_report(const Value& result) { return result.find("patches")->items().at(0); }

}  // namespace

TEST_CASE("elision: identical code but a changed initial value of data in the running image warns CML3451, not CML3450, and loads nothing") {
    QuietLogs quiet;
    Rig rig(false, std::string(), true);
    rig.enable();
    use_rich_module_file(rig);
    rig.changed();
    REQUIRE(rig.reload().has_value());  // patch 1: compute_value is hooked
    REQUIRE(rig.module->generation == 1);

    SUBCASE("the data differs from the old image's") {
        rig.object = make_object({}, false, {}, 0x2A);
        rig.changed();
        Result<Value> second = rig.reload();
        REQUIRE_MESSAGE(second.has_value(), second.error().format());
        const Value report = module_report(*second);
        CHECK(report.get_bool("data_only_change"));
        CHECK_FALSE(report.get_bool("no_functional_change"));
        CHECK_FALSE(second->get_bool("no_functional_change"));
        CHECK(second->get_integer("patched") == 0);
        CHECK(rig.module->generation == 1);
        CHECK(rig.seen<ipc::LoadPatch>().size() == 1);
        CHECK(count_diag(rig, "CML3451", "warning") == 1);
        CHECK(count_diag(rig, "CML3450", "warning") == 0);
        const std::string text = report.find("warnings")->items().at(0).as_string();
        CHECK(text.find("g_const") != std::string::npos);
        CHECK(text.find("do not run again") != std::string::npos);
    }
    SUBCASE("the data equals the old image's: plain CML3450") {
        rig.object = make_object({}, false, {}, 0);
        rig.changed();
        Result<Value> second = rig.reload();
        REQUIRE_MESSAGE(second.has_value(), second.error().format());
        CHECK(second->get_bool("no_functional_change"));
        CHECK_FALSE(module_report(*second).get_bool("data_only_change"));
        CHECK(count_diag(rig, "CML3450", "warning") == 1);
        CHECK(count_diag(rig, "CML3451", "warning") == 0);
    }
}

TEST_CASE("elision: hooks_kept leaves out 'narrowing off' and the counts add up") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.option("narrow_hooks", Value::boolean(false));
    rig.changed();
    Result<Value> r = rig.reload();
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    const Value report = module_report(*r);
    CHECK(report.find("hooks_kept")->items().empty());
    CHECK(report.get_integer("hooks_planned") - report.get_integer("hooks_dropped") == report.get_integer("hooks_installed"));
}

TEST_CASE("elision: code records follow the hooks: reverted patches are pruned") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    rig.changed();
    REQUIRE(rig.reload().has_value());  // patch 1 hooks compute_value: one record
    {
        std::lock_guard<std::mutex> lock(rig.module->mutex);
        CHECK(rig.module->code.size() == 1);
    }
    // Patch 2: compute_value is unchanged (dropped), it only introduces new_helper, which gets a record of its own.
    rig.object = make_object({}, true);
    rig.changed();
    REQUIRE(rig.reload().has_value());
    {
        std::lock_guard<std::mutex> lock(rig.module->mutex);
        CHECK(rig.module->code.size() == 2);
    }
    Result<Value> reverted = revert_with(rig, "last");
    REQUIRE_MESSAGE(reverted.has_value(), reverted.error().format());
    {
        std::lock_guard<std::mutex> lock(rig.module->mutex);
        CHECK(rig.module->code.size() == 1);  // new_helper is no longer canonical: its record is gone
    }
    REQUIRE(revert_with(rig, "all").has_value());
    {
        std::lock_guard<std::mutex> lock(rig.module->mutex);
        CHECK(rig.module->code.empty());
    }
}

TEST_CASE("elision: prune_code keeps what the hook table reaches and the canonical new functions, and nothing else") {
    ModuleState m;
    const auto record = [](const char* symbol) {
        auto image = std::make_shared<CodeImage>();
        image->symbol = symbol;
        return std::shared_ptr<const CodeImage>(image);
    };
    m.record_code(0x1000, record("?hooked@@YAXXZ"));      // the target of a hook
    m.record_code(0x2000, record("?superseded@@YAXXZ"));  // an older hook target
    m.record_code(0x3000, record("?fresh@@YAXXZ"));       // a function a patch introduced, canonical in the registry
    m.record_code(0x4000, record("?gone@@YAXXZ"));        // introduced by a patch that was reverted (not in the registry)
    m.record_code(0x5000, record("?moved@@YAXXZ"));       // introduced and canonical, but hooked since: the hook target's record applies
    m.record_code(0x6000, record("?moved@@YAXXZ"));
    m.hooked[0xA000] = 0x1000;
    m.hooked[0x5000] = 0x6000;
    SymbolAddress a;
    a.va = 0x3000;
    a.is_function = true;
    m.registry.replace("?fresh@@YAXXZ", a);
    SymbolAddress b;
    b.va = 0x5000;
    b.is_function = true;
    m.registry.replace("?moved@@YAXXZ", b);
    m.prune_code();
    CHECK(m.code.count(0x1000) == 1);
    CHECK(m.code.count(0x2000) == 0);
    CHECK(m.code.count(0x3000) == 1);
    CHECK(m.code.count(0x4000) == 0);
    CHECK(m.code.count(0x5000) == 0);
    CHECK(m.code.count(0x6000) == 1);
    CHECK(m.code_running_at(0xA000) != nullptr);
}

// ---- WP-26b: a changed file that only skipped compilands own (CML5921) -------------------------------------------------------

namespace {

// A sweep that reports `file` as owned only by skipped compilands until the baseline accepted its stamp (what the real baseline does),
// plus, with `with_compiland`, a change that compiland 0 owns.
void not_owned_sweep(Rig& rig, const std::string& file, bool with_compiland) {
    ModuleIndex* index = rig.module->index.get();
    index->set_sweep_override_for_testing([index, file, with_compiland]() -> Result<ModuleIndex::Sweep> {
        ModuleIndex::Sweep s;
        for (const auto& accepted : index->accepted_for_testing()) {
            if (accepted.count(file) != 0) {
                return s;  // reported before: not changed any more
            }
        }
        s.changed = {file};
        s.not_owned.push_back({file, "member.obj in game.lib (no build environment recorded)"});
        s.stamps[file] = FileStamp{1, 2, 3};
        if (with_compiland) {
            const std::string logic = "C:\\proj\\logic.cpp";
            s.changed.push_back(logic);
            s.compilands = {0};
            s.file_compilands[logic] = {0};
            s.stamps[logic] = FileStamp{4, 5, 6};
        }
        s.checked = 1;
        s.hashed = 1;
        return s;
    });
}

}  // namespace

TEST_CASE("static libraries (WP-26b): CML5921 is raised once for an edit, on every path that ends the reload") {
    QuietLogs quiet;
    const std::string file = "C:\\proj\\lib_member.cpp";
    SUBCASE("a sweep whose only change is the not-owned file: nothing to compile, still reported once") {
        Rig rig;
        rig.enable();
        not_owned_sweep(rig, file, false);
        Result<Value> first = rig.reload();
        REQUIRE_MESSAGE(first.has_value(), first.error().format());
        CHECK(count_diag(rig, "CML5921", "warning") == 1);
        Result<Value> second = rig.reload();
        REQUIRE_MESSAGE(second.has_value(), second.error().format());
        CHECK(count_diag(rig, "CML5921", "warning") == 1);
    }
    SUBCASE("a reload that fails after the sweep still accepted the not-owned file: the retry does not repeat the warning") {
        Rig rig;
        rig.enable();
        not_owned_sweep(rig, file, true);
        rig.fail_compile = true;
        Result<Value> failed = rig.reload();
        REQUIRE_FALSE(failed.has_value());
        CHECK(count_diag(rig, "CML5921", "warning") == 1);
        // Only the not-owned file was accepted; the compile failure left logic.cpp changed.
        const auto accepted = rig.module->index->accepted_for_testing();
        REQUIRE(accepted.size() == 1);
        CHECK(accepted[0].count(file) == 1);
        CHECK(accepted[0].count("C:\\proj\\logic.cpp") == 0);
        rig.fail_compile = false;
        Result<Value> retry = rig.reload();
        (void)retry;
        CHECK(count_diag(rig, "CML5921", "warning") == 1);
    }
}

// ---- WP-45: the session's edits are re-applied to a module instance that is enabled later ------------------------------------
// These need a source file the module index tracks: pdb::normalize_path makes every path a Windows one, so only on Windows.

#if defined(_WIN32)
namespace {

// A process host that cannot restart anything and reports every process as exited (WP-45: detach drops the carries then).
class ExitedHost final : public ProcessHost {
public:
    Result<std::unique_ptr<RestartableProcess>> open(std::uint32_t, const std::uint64_t[3], std::uint32_t, std::vector<Diag>*) override {
        return Diag::make(5805, "not in this test", "x");
    }
    bool has_exited(std::uint32_t) const override { return true; }
};

// A message of the agent of the rig's first process, then what the connection thread does after it.
void agent_says(Rig& rig, const ipc::Message& m) {
    rig.session.on_message(m);
    rig.link->publish(rig.session);
    rig.service->on_session_changed(1);
}

void unload_exe(Rig& rig, std::uint64_t base = kModuleBase) {
    ipc::ModuleUnloaded unloaded;
    unloaded.module = {base, 0x4000, rig.exe};
    agent_says(rig, unloaded);
}

void load_exe(Rig& rig, std::uint64_t base = kModuleBase) {
    ipc::ModuleLoaded loaded;
    loaded.module = {base, 0x4000, rig.exe};
    agent_says(rig, loaded);
}

// `wait idle`: indexes loaded, no reload and no re-apply queued or running.
void wait_idle(Rig& rig) {
    Value args = Value::object();
    args.set("for", Value::string("idle"));
    args.set("timeout_ms", Value::integer(30000));
    Result<Value> waited = rig.service->wait(args);
    REQUIRE_MESSAGE(waited.has_value(), waited.error().format());
    CHECK(rig.service->reapply_pending() == 0);
}

std::shared_ptr<ModuleState> current_state(Rig& rig) {
    std::shared_ptr<ModuleState> state = rig.service->module_state(1, rig.exe);
    REQUIRE(state != nullptr);
    return state;
}

std::uint64_t generation_of(ModuleState& state) {
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.generation;
}

// The messages of the diag events with this id.
std::vector<std::string> diag_messages(Rig& rig, const std::string& id) {
    std::lock_guard<std::mutex> lock(rig.events->mutex);
    std::vector<std::string> out;
    for (const Event& e : rig.events->events) {
        if (e.name == "diag" && e.body.get_string("id") == id) {
            out.push_back(e.body.get_string("message"));
        }
    }
    return out;
}

std::size_t links_made(Rig& rig) {
    std::lock_guard<std::mutex> lock(rig.mutex);
    return rig.link_dirs.size();
}

std::string link_dir(Rig& rig, std::size_t i) {
    std::lock_guard<std::mutex> lock(rig.mutex);
    return rig.link_dirs.at(i);
}

}  // namespace

TEST_CASE("WP-45: a module freed and loaded again gets the session's edits re-applied; its patches go to a work directory of its own") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    rig.enable();
    rig.write_logic(22);
    Result<Value> first = rig.reload();
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    REQUIRE(first->get_integer("patched") == 1);
    REQUIRE(links_made(rig) == 1);
    CHECK(rig.compile_calls == 1);
    const std::string pid_dir = "p" + std::to_string(kPid);

    // FreeLibrary: the state goes, the baseline with the accepted edit stays for the process (F-42.1).
    unload_exe(rig);
    CHECK(rig.service->module_state(1, rig.exe) == nullptr);
    bool live = true;
    CHECK(rig.service->has_carry_for_testing(kPid, rig.exe, &live));
    CHECK_FALSE(live);

    // LoadLibrary at the same base: a new instance, which runs the original code. Its enable re-applies the edit by itself.
    load_exe(rig);
    wait_idle(rig);
    const std::shared_ptr<ModuleState> again = current_state(rig);
    CHECK(again->instance == 2);
    CHECK(again->index->carried_files() == 1);
    CHECK(generation_of(*again) == 1);
    CHECK(rig.compile_calls == 2);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 2);
    CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
    REQUIRE(links_made(rig) == 2);
    // F-42.2: never the directory of the freed instance's patch DLLs (they stay loaded in the process).
    CHECK(link_dir(rig, 1) != link_dir(rig, 0));
    CHECK(link_dir(rig, 0).find(pid_dir + "-i") == std::string::npos);
    CHECK(link_dir(rig, 1).find(pid_dir + "-i2") != std::string::npos);
    CHECK(diag_messages(rig, "CML5600").empty());

    // The next edit links in the new instance's directory too. (The fake compiler makes the same object for every edit: without
    // narrowing it is loaded anyway instead of being elided as identical code, CML3450.)
    rig.option("narrow_hooks", Value::boolean(false));
    rig.write_logic(333);
    Result<Value> second = rig.reload();
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK(second->get_integer("patched") == 1);
    REQUIRE(links_made(rig) == 3);
    CHECK(link_dir(rig, 2).find(pid_dir + "-i2") != std::string::npos);

    // A third instance, at another base this time: the baseline (both edits accepted) goes along again, to a third directory.
    unload_exe(rig);
    load_exe(rig, kModuleBase + 0x100000);
    wait_idle(rig);
    const std::shared_ptr<ModuleState> third = current_state(rig);
    CHECK(third->instance == 3);
    CHECK(third->base == kModuleBase + 0x100000);
    CHECK(generation_of(*third) == 1);
    REQUIRE(links_made(rig) == 4);
    CHECK(link_dir(rig, 3).find(pid_dir + "-i3") != std::string::npos);
}

TEST_CASE("WP-45: disabled and enabled again while its image stays loaded, a module keeps its baseline and nothing is recompiled") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    rig.enable();
    rig.write_logic(22);
    REQUIRE(rig.reload().has_value());
    REQUIRE(rig.compile_calls == 1);

    ipc::DisableModule disable;
    disable.request_id = 20;
    disable.path = rig.exe;
    agent_says(rig, disable);
    bool live = false;
    CHECK(rig.service->has_carry_for_testing(kPid, rig.exe, &live));
    CHECK(live);

    ipc::EnableModule enable;
    enable.request_id = 21;
    enable.path = rig.exe;
    agent_says(rig, enable);
    wait_idle(rig);
    const std::shared_ptr<ModuleState> again = current_state(rig);
    CHECK(again->instance == 2);
    CHECK(again->index->carried_files() == 1);
    CHECK(rig.compile_calls == 1);  // the image still runs the patch: nothing to re-apply
    Result<Value> nothing = rig.reload();
    REQUIRE_MESSAGE(nothing.has_value(), nothing.error().format());
    CHECK(nothing->get_integer("patched") == 0);
    CHECK(rig.compile_calls == 1);

    // Disabled, then freed and loaded again: the image the baseline was kept for is gone, so the next instance re-applies.
    disable.request_id = 22;
    agent_says(rig, disable);
    unload_exe(rig);
    CHECK(rig.service->has_carry_for_testing(kPid, rig.exe, &live));
    CHECK_FALSE(live);
    load_exe(rig);
    CHECK(rig.service->module_state(1, rig.exe) == nullptr);  // not enabled: nothing happens yet
    enable.request_id = 23;
    agent_says(rig, enable);
    wait_idle(rig);
    CHECK(rig.compile_calls == 2);
    CHECK(generation_of(*current_state(rig)) == 1);
}

TEST_CASE("WP-45: a re-apply that fails is CML5600 naming the module and the file; the edit stays pending for the next reload") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    rig.enable();
    rig.write_logic(22);
    REQUIRE(rig.reload().has_value());
    unload_exe(rig);
    rig.fail_compile = true;
    load_exe(rig);
    wait_idle(rig);
    const std::vector<std::string> failed = diag_messages(rig, "CML5600");
    REQUIRE(failed.size() == 1);
    CHECK(failed[0].find("app.exe") != std::string::npos);
    CHECK(failed[0].find("logic.cpp") != std::string::npos);
    CHECK(failed[0].find("runs its original code") != std::string::npos);
    CHECK(generation_of(*current_state(rig)) == 0);

    rig.fail_compile = false;
    Result<Value> retry = rig.reload();
    REQUIRE_MESSAGE(retry.has_value(), retry.error().format());
    CHECK(retry->get_integer("patched") == 1);
    CHECK(generation_of(*current_state(rig)) == 1);
}

TEST_CASE("WP-45: a module whose index fails cannot get its edits re-applied: CML5601 names the module and the file") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    rig.enable();
    rig.write_logic(22);
    REQUIRE(rig.reload().has_value());
    unload_exe(rig);
    std::error_code removed;
    std::filesystem::remove(rig.dir.file("app.pdb"), removed);  // the new instance's index cannot open its PDB
    REQUIRE_MESSAGE(!removed, removed.message());
    load_exe(rig);
    wait_idle(rig);
    const std::vector<std::string> failed = diag_messages(rig, "CML5601");
    REQUIRE(failed.size() == 1);
    CHECK(failed[0].find("app.exe") != std::string::npos);
    CHECK(failed[0].find("logic.cpp") != std::string::npos);
}

TEST_CASE("WP-45: a baseline a restart hands over is re-applied when the module is enabled later, or at once when it just was") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    FileStamp original;
    REQUIRE(stamp_file(rig.logic_src, &original));
    rig.write_logic(22);  // the edit the previous process had applied, still on disk

    // The carried baseline, keyed like the index's (taken from an index of the same module, before the edit).
    BaselineSnapshot carried;
    {
        ModuleIndexSpec spec;
        spec.module_path = rig.exe;
        std::shared_ptr<ModuleIndex> probe = ModuleIndex::start(spec);
        REQUIRE(probe->wait(30000));
        REQUIRE(probe->status().state == IndexState::Ready);
        const BaselineSnapshot now = probe->baseline_snapshot();
        REQUIRE(now.stamps.size() == 1);
        carried.originals[now.stamps.begin()->first] = original;
        carried.stamps[now.stamps.begin()->first] = original;
    }

    SUBCASE("the module is not enabled yet (CML5809): its enable re-applies the edit") {
        rig.hello();  // the new process has registered (the restart hands over only then)
        rig.service->carry_to_late_module(1, kPid, rig.exe, carried, "restart");
        CHECK(rig.service->has_carry_for_testing(kPid, rig.exe));
        rig.enable();
        wait_idle(rig);
        CHECK(rig.compile_calls == 1);
        CHECK(generation_of(*current_state(rig)) == 1);
        CHECK(current_state(rig)->index->carried_files() == 1);
    }
    SUBCASE("the module was enabled just before the baseline arrived: the worker restores it and reloads") {
        rig.enable();
        Result<Value> nothing = rig.reload();  // its index took the edited file as the baseline: nothing to do (F-42.3)
        REQUIRE(nothing.has_value());
        CHECK(nothing->get_integer("patched") == 0);
        rig.service->carry_to_late_module(1, kPid, rig.exe, carried, "restart");
        CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
        wait_idle(rig);
        CHECK(rig.compile_calls == 1);
        CHECK(generation_of(*current_state(rig)) == 1);
    }
    SUBCASE("a baseline without accepted edits is no carry") {
        rig.service->carry_to_late_module(1, kPid, rig.exe, BaselineSnapshot{}, "restart");
        CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
    }
    SUBCASE("a kept baseline goes with its process") {
        rig.hello();
        rig.service->carry_to_late_module(1, kPid, rig.exe, carried, "restart");
        rig.enable();
        wait_idle(rig);
        unload_exe(rig);
        CHECK(rig.service->has_carry_for_testing(kPid, rig.exe));
        CHECK(rig.service->kept_baselines_for_testing(kPid).size() == 1);
        rig.service->set_process_host(std::make_shared<ExitedHost>());  // the process has exited when its agent disconnects
        rig.service->detach(1);
        CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
    }
}

TEST_CASE("WP-45: a reload asked for while a re-apply runs waits for it instead of being refused busy") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    rig.enable();
    rig.write_logic(22);
    REQUIRE(rig.reload().has_value());
    unload_exe(rig);
    std::atomic<bool> release{false};
    rig.compile_hook = [&] {
        while (!release.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    load_exe(rig);
    while (rig.compile_calls.load() < 2) {  // the re-apply is compiling
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        release = true;
    });
    Result<Value> user = rig.reload();
    releaser.join();
    REQUIRE_MESSAGE(user.has_value(), user.error().format());
    CHECK(user->get_integer("patched") == 0);  // the re-apply did it
    CHECK(diag_messages(rig, "CML5304").empty());
    wait_idle(rig);
}

// --- WP-48 (ADR-0044): module events -------------------------------------------------------------------------------------------

namespace {

// What the connection thread does with a message (connection_server.cpp): a ModuleEvents is applied one event at a time, and the
// service sees the session after every step.
void agent_says_stepped(Rig& rig, const ipc::Message& m) {
    const auto observe = [&rig] {
        rig.link->publish(rig.session);
        rig.service->on_session_changed(1);
    };
    rig.session.on_message(m, observe);
    observe();
}

ipc::ModuleEvents unload_and_load(const std::string& path, std::uint64_t first_seq) {
    ipc::ModuleEvents events;
    ipc::ModuleEvent gone;
    gone.kind = ipc::ModuleEventKind::Unloaded;
    gone.seq = first_seq;
    gone.module = {kModuleBase, 0x4000, path};
    ipc::ModuleEvent back = gone;
    back.kind = ipc::ModuleEventKind::Loaded;
    back.seq = first_seq + 1;
    events.events = {gone, back};
    return events;
}

}  // namespace

TEST_CASE("WP-48: an unload and a load at the same base in one ModuleEvents take the WP-45 re-enable path: the edits are re-applied (R-53)") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    {
        ipc::Hello hello;
        hello.request_id = 1;
        hello.pid = kPid;
        hello.agent_abi_version = ipc::kAgentAbiModuleEvents;
        rig.session.on_message(hello);
        rig.said_hello = true;
    }
    rig.enable();
    rig.write_logic(22);
    Result<Value> first = rig.reload();
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    REQUIRE(first->get_integer("patched") == 1);
    REQUIRE(rig.compile_calls == 1);

    // FreeLibrary + LoadLibrary between two agent polls: one message, the module list before and after it is the same.
    agent_says_stepped(rig, unload_and_load(rig.exe, 7));
    wait_idle(rig);
    const std::shared_ptr<ModuleState> again = current_state(rig);
    CHECK(again->instance == 2);  // a new instance: the old state was dropped and its baseline kept (the carry)
    CHECK(again->index->carried_files() == 1);
    CHECK(generation_of(*again) == 1);  // re-applied
    CHECK(rig.compile_calls == 2);
    CHECK(rig.seen<ipc::InstallHooks>().size() == 2);
    CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
    CHECK(diag_messages(rig, "CML5600").empty());
    CHECK(rig.session.module_events_applied() == 2);

    // The next edit links in the new instance's own directory, as after a free + load the poll saw (WP-45, F-42.2).
    rig.option("narrow_hooks", Value::boolean(false));
    rig.write_logic(333);
    Result<Value> second = rig.reload();
    REQUIRE_MESSAGE(second.has_value(), second.error().format());
    CHECK(second->get_integer("patched") == 1);
}

TEST_CASE("WP-48: the same two events seen as one change of the module list (what the 500 ms diff saw) change nothing: why they are stepped") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    rig.enable();
    rig.write_logic(22);
    REQUIRE(rig.reload().has_value());
    REQUIRE(rig.compile_calls == 1);
    agent_says(rig, unload_and_load(rig.exe, 7));  // the service looks only once, after both events
    wait_idle(rig);
    CHECK(current_state(rig)->instance == 1);
    CHECK(rig.compile_calls == 1);
}

TEST_CASE("WP-48: an agent of ABI 2 (before WP-48) still works: ModuleUnloaded and ModuleLoaded take the re-enable path as before") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    {
        ipc::Hello hello;
        hello.request_id = 1;
        hello.pid = kPid;
        hello.agent_abi_version = ipc::kAgentAbiSnapshots;
        const SessionOutcome outcome = rig.session.on_message(hello);
        REQUIRE(outcome.replies.size() == 1);
        CHECK(std::get<ipc::Welcome>(outcome.replies[0]).agent_abi_version == 0);
        REQUIRE(outcome.warnings.size() == 1);
        CHECK(outcome.warnings[0].code == 5621);
        rig.said_hello = true;
    }
    rig.enable();
    rig.write_logic(22);
    Result<Value> first = rig.reload();
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    REQUIRE(first->get_integer("patched") == 1);
    unload_exe(rig);
    load_exe(rig);
    wait_idle(rig);
    const std::shared_ptr<ModuleState> again = current_state(rig);
    CHECK(again->instance == 2);
    CHECK(generation_of(*again) == 1);
    CHECK(rig.compile_calls == 2);
    CHECK(diag_messages(rig, "CML5600").empty());
}
#endif  // _WIN32

TEST_CASE("WP-45: SourceBaseline::adopt takes stamps and originals over as they are; restore marks the originals changed") {
    testpdb::TempDir dir;
    const std::string file = dir.file("a.cpp");
    {
        std::ofstream out(file, std::ios::binary);
        out << "int a() { return 2; }\n";
    }
    FileStamp now;
    REQUIRE(stamp_file(file, &now));
    BaselineSnapshot snap;
    snap.stamps[file] = now;                                // the patched content's stamp
    snap.originals[file] = FileStamp{0x11, now.size, 5};    // what the binary was built from
    snap.originals["untracked.cpp"] = FileStamp{1, 2, 3};
    {
        SourceBaseline b;
        b.take({file}, BaselineOptions{}, nullptr);
        CHECK(b.adopt(snap) == 1);
        const BaselineSnapshot after = b.session_snapshot();
        CHECK(after.stamps.at(file).hash == now.hash);
        CHECK(after.originals.at(file).hash == 0x11);
        CHECK(after.originals.count("untracked.cpp") == 0);
        CHECK(b.sweep().changed.empty());  // the image runs this content: nothing to do
    }
    {
        SourceBaseline b;
        b.take({file}, BaselineOptions{}, nullptr);
        CHECK(b.restore(snap) == 1);
        CHECK(b.sweep().changed == std::vector<std::string>{file});  // differs from the original: it is re-applied
    }
}

// ---- WP-45, review round 1 ----------------------------------------------------------------------------------------------------

namespace {

BaselineSnapshot edited(const std::string& file, std::uint64_t original_hash) {
    BaselineSnapshot b;
    b.originals[file] = FileStamp{original_hash, 10, 1};
    b.stamps[file] = FileStamp{original_hash + 1, 12, 2};
    return b;
}

void say(Rig& rig, const ipc::Message& m) {
    rig.session.on_message(m);
    rig.link->publish(rig.session);
    rig.service->on_session_changed(1);
}

std::size_t count_diag_id(Rig& rig, const std::string& id) {
    std::lock_guard<std::mutex> lock(rig.events->mutex);
    std::size_t n = 0;
    for (const Event& e : rig.events->events) {
        n += (e.name == "diag" && e.body.get_string("id") == id) ? 1 : 0;
    }
    return n;
}

}  // namespace

TEST_CASE("WP-45 review 6: a carry stored while a dropped instance's baseline was being taken is merged with it, not replaced") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    // The exe's instance was given a baseline (a.cpp) to re-apply.
    {
        std::lock_guard<std::mutex> lock(rig.module->mutex);
        rig.module->carried_in = edited("c:\\proj\\a.cpp", 0x10);
    }
    // In the moment the service's lock is free during the drop (the state has left the map, its baseline is not kept yet), a restart
    // hands over b.cpp for the same process and module: carry_to_late_module finds no state and stores it.
    bool handed = false;
    rig.service->set_drop_hook_for_testing([&] {
        handed = rig.service->carry_to_late_module(1, kPid, rig.exe, edited("c:\\proj\\b.cpp", 0x20), "restart");
    });
    ipc::ModuleUnloaded unloaded;
    unloaded.module = {kModuleBase, 0x4000, rig.exe};
    say(rig, unloaded);
    rig.service->set_drop_hook_for_testing({});
    CHECK(handed);
    const auto kept = rig.service->kept_baselines_for_testing(kPid);
    REQUIRE(kept.size() == 1);
    CHECK(kept[0].second.originals.count("c:\\proj\\a.cpp") == 1);  // the dropped instance's
    CHECK(kept[0].second.originals.count("c:\\proj\\b.cpp") == 1);  // and the restart's
    bool live = true;
    CHECK(rig.service->has_carry_for_testing(kPid, rig.exe, &live));
    CHECK_FALSE(live);
}
TEST_CASE("WP-45 review 2: an instance that goes away before its re-apply ran is abandoned, not reported (no CML5601)") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    const std::string gone = "C:\\app\\gone.dll";  // no PDB behind it: its index fails
    // The worker is busy with an earlier item that waits for the run lock (held here).
    std::unique_ptr<ExclusiveRun> held = rig.service->lock_reloads();
    REQUIRE(held != nullptr);
    rig.service->carry_to_late_module(1, kPid, rig.exe, edited("c:\\proj\\x.cpp", 0x30), "restart");
    rig.service->carry_to_late_module(1, kPid, gone, edited("c:\\proj\\gone.cpp", 0x40), "restart");
    ipc::ModuleLoaded loaded;
    loaded.module = {0x180000000ull, 0x10000, gone};
    say(rig, loaded);
    ipc::EnableModule enable;
    enable.request_id = 30;
    enable.path = gone;
    say(rig, enable);
    REQUIRE(rig.service->module_state(1, gone) != nullptr);
    CHECK(rig.service->reapply_pending() == 2);
    ipc::ModuleUnloaded unloaded;
    unloaded.module = loaded.module;
    say(rig, unloaded);  // gone.dll is freed again before the worker got to it
    CHECK(rig.service->module_state(1, gone) == nullptr);
    held.reset();
    for (int i = 0; i < 1000 && rig.service->reapply_pending() != 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(rig.service->reapply_pending() == 0);
    CHECK(count_diag_id(rig, "CML5601") == 0);
    CHECK(count_diag_id(rig, "CML5600") == 0);
    // Its carry was handed on (to its next instance), not lost.
    CHECK(rig.service->has_carry_for_testing(kPid, gone));
}

namespace {

// A process host that can tell nothing: no restart, no exit, no creation time (ProcessHost's defaults).
class BlindHost final : public ProcessHost {
public:
    Result<std::unique_ptr<RestartableProcess>> open(std::uint32_t, const std::uint64_t[3], std::uint32_t, std::vector<Diag>*) override {
        return Diag::make(5805, "not in this test", "x");
    }
};

}  // namespace

TEST_CASE("WP-45 final review 2: no carry is kept for an agent that is gone or has not registered") {
    QuietLogs quiet;
    Rig rig;
    rig.service->set_process_host(std::make_shared<BlindHost>());  // creation times cannot be read (also on Windows)
    // The agent is gone (never attached, or detached since).
    rig.service->carry_to_late_module(99, kPid, rig.exe, edited("c:\\proj\\a.cpp", 0x10), "restart");
    CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
    // Attached, but no Hello yet: no process to keep it for.
    rig.service->carry_to_late_module(1, kPid, rig.exe, edited("c:\\proj\\a.cpp", 0x10), "restart");
    CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
    // Registered: kept (here without a process host, so its creation time is unknown) ...
    rig.hello();
    rig.service->carry_to_late_module(1, kPid, rig.exe, edited("c:\\proj\\a.cpp", 0x10), "restart");
    CHECK(rig.service->has_carry_for_testing(kPid, rig.exe));
    // ... and a carry whose process identity is not proven is dropped when the next agent registers with that pid.
    auto next = std::make_shared<AgentLink>(4, [](const ipc::Message&) { return Result<void>(); });
    rig.service->attach(next);
    Session next_session{4, "0.1.0"};
    ipc::Hello hello;
    hello.request_id = 1;
    hello.pid = kPid;
    next_session.on_message(hello);
    next->publish(next_session);
    rig.service->on_session_changed(4);
    CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
}

TEST_CASE("WP-45 final ruling 1: a carry a stale agent leaves after another agent registered with its pid is never taken") {
    QuietLogs quiet;
    Rig rig;
    rig.service->set_process_host(std::make_shared<BlindHost>());  // creation times cannot be read: no identity is proven
    rig.enable();
    {
        std::lock_guard<std::mutex> lock(rig.module->mutex);
        rig.module->carried_in = edited("c:\\proj\\a.cpp", 0x10);
    }
    // A new process got the pid (the old one is still in teardown; its agent's connection has not closed yet).
    auto next = std::make_shared<AgentLink>(3, [](const ipc::Message&) { return Result<void>(); });
    rig.service->attach(next);
    Session next_session{3, "0.1.0"};
    ipc::Hello hello;
    hello.request_id = 1;
    hello.pid = kPid;
    next_session.on_message(hello);
    next->publish(next_session);
    rig.service->on_session_changed(3);
    // The old agent's queued ModuleUnloaded arrives now: what its instance leaves is not kept.
    ipc::ModuleUnloaded unloaded;
    unloaded.module = {kModuleBase, 0x4000, rig.exe};
    say(rig, unloaded);
    CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
    // A late hand-over through the old agent is refused (and says so: false), as is one to an agent of another process.
    CHECK_FALSE(rig.service->carry_to_late_module(1, kPid, rig.exe, edited("c:\\proj\\b.cpp", 0x20), "restart"));
    CHECK_FALSE(rig.service->has_carry_for_testing(kPid, rig.exe));
    // The new process's own enable of the exe takes nothing.
    ipc::ModuleList list;
    list.request_id = 2;
    list.modules.push_back({kModuleBase, 0x4000, rig.exe});
    next_session.on_message(list);
    ipc::EnableModule enable;
    enable.request_id = 3;
    enable.path = rig.exe;
    next_session.on_message(enable);
    next->publish(next_session);
    rig.service->on_session_changed(3);
    const std::shared_ptr<ModuleState> fresh = rig.service->module_state(3, rig.exe);
    REQUIRE(fresh != nullptr);
    {
        std::lock_guard<std::mutex> lock(fresh->mutex);
        CHECK_FALSE(fresh->carried_in.has_value());
    }
    CHECK(rig.service->reapply_pending() == 0);
    // Its own hand-overs are taken.
    CHECK(rig.service->carry_to_late_module(3, kPid, "C:\\app\\later.dll", edited("c:\\proj\\later.cpp", 0x30), "restart"));
    CHECK(rig.service->has_carry_for_testing(kPid, "C:\\app\\later.dll"));
}


#if defined(_WIN32)
TEST_CASE("WP-45 review 7: a reload that applied the restored edits before the worker got the run lock is not repeated") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    rig.enable();
    rig.write_logic(22);
    REQUIRE(rig.reload().has_value());
    REQUIRE(rig.compile_calls == 1);
    unload_exe(rig);
    std::unique_ptr<ExclusiveRun> held = rig.service->lock_reloads();  // the worker will wait for it
    REQUIRE(held != nullptr);
    load_exe(rig);
    const std::shared_ptr<ModuleState> again = current_state(rig);
    REQUIRE(again->index->wait(30000));
    // A reload (here under the held lock, as a save or another command would get it first) applies the restored edit ...
    Value args = Value::object();
    args.set("timeout_ms", Value::integer(30000));
    Result<Value> first = rig.service->reload_locked(args);
    REQUIRE_MESSAGE(first.has_value(), first.error().format());
    CHECK(first->get_integer("patched") == 1);
    held.reset();
    wait_idle(rig);
    // ... and the worker sees the generation moved and does not reload again.
    CHECK(rig.compile_calls == 2);
    CHECK(generation_of(*again) == 1);
    CHECK(count_diag_id(rig, "CML5600") == 0);
}

TEST_CASE("WP-45 review 4: a broker that shuts down while the re-apply worker reloads returns promptly, without a CML5600") {
    QuietLogs quiet;
    Rig rig(false, std::string(), false, true);
    rig.enable();
    rig.write_logic(22);
    REQUIRE(rig.reload().has_value());
    unload_exe(rig);
    rig.block_until_cancel = true;  // the re-apply's compile runs until the broker cancels it
    load_exe(rig);
    for (int i = 0; i < 3000 && rig.compile_calls.load() < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(rig.compile_calls.load() == 2);
    const auto start = std::chrono::steady_clock::now();
    rig.service.reset();  // the destructor: stop flag, cancel, join
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    CHECK(took < 10000);
    CHECK(count_diag_id(rig, "CML5600") == 0);
}
#endif  // _WIN32

// --- ADR-0050: the licence gate ------------------------------------------------------------------------------------

namespace {

license::Status refused_licence() {
    license::Status s;
    s.verdict = license::Verdict::Refused;
    s.state = "refused";
    s.diag = Diag::make(5998, "the trial has ended", "Install a licence.");
    return s;
}

}  // namespace

TEST_CASE("licence gate: it asks again only while the answer is no, and a yes is kept for good") {
    int asked = 0;
    license::Status answer = refused_licence();
    LicenseGate gate([&] {
        ++asked;
        return answer;
    });
    CHECK(asked == 1);
    REQUIRE(gate.refusal().has_value());
    CHECK(gate.refusal()->id() == "CML5998");
    CHECK(asked == 3);
    CHECK(gate.status().state == "refused");
    CHECK(asked == 4);  // so that the editors see a new licence before the next reload

    answer = license::Status{};
    answer.state = "licensed";
    CHECK_FALSE(gate.refusal().has_value());
    CHECK(gate.status().state == "licensed");
    answer = refused_licence();  // the licence runs out during the session
    CHECK_FALSE(gate.refusal().has_value());
    CHECK(gate.status().state == "licensed");
    CHECK(asked == 5);
}

TEST_CASE("licence gate: a check that could not be completed lets the broker work") {
    license::Status failed;
    failed.verdict = license::Verdict::Failed;
    failed.diag = Diag::make(5999, "cannot write the trial file", "");
    LicenseGate gate([&] { return failed; });
    CHECK_FALSE(gate.refusal().has_value());
}

TEST_CASE("reload without a licence: refused before anything runs, answered and (for a save) published; revert still works") {
    QuietLogs quiet;
    Rig rig;
    rig.enable();
    apply_two_patches(rig);
    const int compiled = rig.compile_calls;
    const std::uint64_t generation = rig.service->generation();
    bool licensed = false;
    LicenseGate gate([&] { return licensed ? license::Status{} : refused_licence(); });
    rig.service->set_gate([&] { return gate.refusal(); });

    ControlContext context;
    context.service = rig.service.get();
    context.license = &gate;
    const auto call = [&](const std::string& line) {
        Result<Value> parsed = ipc::json::parse(handle_control_line(line, context));
        REQUIRE(parsed.has_value());
        return *parsed;
    };
    const Value refused = call(R"({"id":1,"cmd":"reload"})");
    CHECK_FALSE(refused.get_bool("ok"));
    REQUIRE(refused.find("diag") != nullptr);
    CHECK(refused.find("diag")->get_string("id") == "CML5998");

    CHECK(rig.service->reload_for_save() == SaveWatcherHooks::ReloadResult::Failed);
    const std::vector<std::string> ids = rig.events->diag_ids();
    CHECK(std::count(ids.begin(), ids.end(), "CML5998") == 1);  // the save's; the answered request publishes none

    CHECK(rig.compile_calls == compiled);
    CHECK(rig.service->generation() == generation);
    CHECK(call(R"({"id":2,"cmd":"revert","args":{"scope":"last"}})").get_bool("ok"));

    licensed = true;  // `cml_broker license install`: the same broker goes on
    CHECK(call(R"({"id":3,"cmd":"reload"})").get_bool("ok"));
}

TEST_CASE("status: the licence is reported when this build enforces one, and read back by the clients' parser") {
    license::Status s;
    s.state = "trial";
    s.holder = "";
    s.ends = "2027-01-20";
    s.days_left = 5;
    s.notice = Diag::make(5987, "the trial ends in 5 days", "Buy a licence.");
    LicenseGate gate([&] { return s; });
    ControlContext context;
    context.version = "0.1.0";
    context.license = &gate;
    Result<Value> answer = ipc::json::parse(handle_control_line(R"({"id":1,"cmd":"status"})", context));
    REQUIRE(answer.has_value());
    REQUIRE(answer->find("result") != nullptr);
    const Result<ipc::StatusReport> report = ipc::status_from_json(*answer->find("result"));
    REQUIRE(report.has_value());
    REQUIRE(report->license.has_value());
    CHECK(report->license->state == "trial");
    CHECK(report->license->ends == "2027-01-20");
    CHECK(report->license->days_left == 5);
    CHECK(report->license->message == "the trial ends in 5 days");

    context.license = nullptr;
    answer = ipc::json::parse(handle_control_line(R"({"id":1,"cmd":"status"})", context));
    REQUIRE(answer.has_value());
    CHECK(answer->find("result")->find("license") == nullptr);
}
