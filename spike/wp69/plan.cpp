// WP-69 probe driver (temporary, removed from the branch with spike/wp69/; WP-66's driver): what the planner reads and decides for one case.
// Usage: plan <old.pdb> <patch.obj> <compiland object name> <old.exe>
//   - every procedure and data record of the compiland (compiland_symbols), each procedure's data records with their place
//     (proc_statics: block path, plain_scopes) and its inline sites (proc_inlinees);
//   - plan_bind of the patch against the old image (prove_inlined_owners on, as the pipeline runs it), every data decision,
//     the listed in-caller pairings (WP-53) and owner statics (WP-57/WP-60);
//   - both proofs (prove_inlined_lambda_statics, prove_inlined_owner_statics) on the old image, as the pipeline runs them.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "cml/coff/coff.h"
#include "cml/core/bind_plan.h"
#include "cml/core/hook_narrowing.h"
#include "cml/pdb/index.h"
#include "cml/pe/pe.h"
#include "cml/util/log.h"

using namespace cml;

static void sink(void*, LogLevel, const char*, int, const char* m) {
    if (std::strstr(m, "WP") != nullptr || std::getenv("ALL") != nullptr) {
        std::printf("  log: %s\n", m);
    }
}

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: plan <pdb> <obj> <compiland> <exe>\n");
        return 2;
    }
    set_log_level(LogLevel::Trace);
    set_log_sink(sink, nullptr);
    auto pdb = pdb::PdbIndex::open_pdb(argv[1]);
    if (!pdb) {
        std::printf("pdb: %s\n", pdb.error().message.c_str());
        return 1;
    }
    std::ifstream f(argv[2], std::ios::binary);
    std::vector<char> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto obj = coff::Object::parse(coff::ByteSpan(reinterpret_cast<const std::byte*>(raw.data()), raw.size()));
    if (!obj) {
        std::printf("obj: %s\n", obj.error().message.c_str());
        return 1;
    }
    std::vector<std::uint32_t> cis = (*pdb)->compilands_by_object_name(argv[3]);
    if (cis.empty()) {
        cis = (*pdb)->compilands_by_object_stem(argv[3]);
    }
    std::printf("compilands named '%s': %zu\n", argv[3], cis.size());
    for (const std::uint32_t ci : cis) {
        (void)(*pdb)->load_compiland(ci);
        {
            const auto env = (*pdb)->build_env(ci);
            if (!env) {
                std::printf("BUILDENV ci=%u error %s\n", ci, env.error().message.c_str());
            } else {
                const auto cmd = env->command();
                std::printf("BUILDENV ci=%u source=%s cmd='%s'\n", ci, pdb::to_string(env->source), cmd ? std::string(*cmd).c_str() : "(none)");
            }
        }
        auto syms = (*pdb)->compiland_symbols(ci);
        if (!syms) {
            std::printf("  compiland_symbols ERROR %s\n", syms.error().message.c_str());
            continue;
        }
        for (const pdb::SymbolView& v : *syms) {
            if (!pdb::is_proc_kind(v.kind) && !pdb::is_data_kind(v.kind)) {
                continue;
            }
            std::printf("  rec ci=%u #%u %s '%.*s' rva=%x size=%x type=%x parent='%.*s'\n", ci, v.index, pdb::is_proc_kind(v.kind) ? "proc" : "data",
                        static_cast<int>(v.name.size()), v.name.data(), v.rva, v.size, v.type_index, static_cast<int>(v.parent_name.size()),
                        v.parent_name.data());
            if (!pdb::is_proc_kind(v.kind)) {
                continue;
            }
            auto st = (*pdb)->proc_statics(v);
            if (!st) {
                std::printf("      proc_statics ERROR %s\n", st.error().message.c_str());
            } else {
                for (const pdb::ProcStatic& s : *st) {
                    std::string path;
                    for (const std::uint32_t b : s.block_path) {
                        path += "/" + std::to_string(b);
                    }
                    std::printf("      static '%s' rva=%x type=%x blocks='%s' plain_scopes=%d\n", s.name.c_str(), s.rva, s.type_index, path.c_str(),
                                s.plain_scopes ? 1 : 0);
                }
            }
            auto sites = (*pdb)->proc_inlinees(v);
            if (!sites) {
                std::printf("      proc_inlinees ERROR %s\n", sites.error().message.c_str());
                continue;
            }
            std::printf("      proc_inlinees sites=%u inlinees=%zu complete=%d\n", sites->sites, sites->inlinees.size(), sites->complete ? 1 : 0);
            for (const auto& e : sites->inlinees) {
                std::printf("      inlinee id=%x '%s' class='%s' unique='%s' scope='%s' sig='%s' sites=%u depth=%u\n", e.id, e.name.c_str(),
                            e.class_name.c_str(), e.class_unique.c_str(), e.scope.c_str(), e.signature.c_str(), e.sites, e.depth);
            }
        }
    }
    core::bind::PlanInput in;
    in.object = &*obj;
    in.object_name = argv[2];
    in.module_pdb = pdb->get();
    in.module_name = "spike.exe";
    in.module_base = 0x140000000ull;
    in.compiland = argv[3];
    in.prove_inlined_owners = true;
    std::vector<Diag> errors;
    core::bind::BindPlan partial;
    auto r = core::bind::plan_bind(in, &errors, &partial);
    const core::bind::BindPlan& p = r ? *r : partial;
    for (const auto& d : p.decisions) {
        if (d.type != core::bind::SymbolType::Data || !d.defined) {
            continue;
        }
        std::printf("DECISION %-60s %-14s %-24s rva=%x  %s\n", d.name.c_str(), core::bind::to_string(d.decision), core::bind::to_string(d.source),
                    d.old_address.rva, d.reason.c_str());
    }
    for (const auto& s : p.inlined_lambda_statics) {
        std::printf("LISTED-LAMBDA %s record=%x proc='%s' proc_rva=%x how=%s\n", s.symbol.c_str(), s.record_rva, s.proc.c_str(), s.proc_rva,
                    core::bind::to_string(s.how));
    }
    for (const auto& s : p.inlined_owner_statics) {
        std::printf("LISTED-OWNER %s record=%x '%s' proc='%s' risk='%s' step='%s' helper='%s'\n", s.symbol.c_str(), s.record_rva, s.record.c_str(),
                    s.proc.c_str(), s.risk.c_str(), s.step.c_str(), s.helper.c_str());
    }
    for (const Diag& e : errors) {
        std::printf("ERROR CML%u %s\n", e.code, e.message.c_str());
    }
    for (const Diag& e : p.warnings) {
        std::printf("WARN CML%u %s\n", e.code, e.message.c_str());
    }
    std::printf("PLAN %s\n", r ? "accepted" : "refused");
    auto image = pe::load_image_file(argv[4]);
    if (!image) {
        std::printf("image: %s\n", image.error().message.c_str());
        return 0;
    }
    core::NarrowInput ni;
    ni.object = &*obj;
    ni.plan = &p;
    ni.old_image = &image->image;
    ni.load_base = in.module_base;
    ni.is_hooked = [](std::uint64_t) { return false; };
    const pdb::PdbIndex* index = pdb->get();
    ni.old_proc_size = [index](std::uint32_t rva) -> std::optional<std::uint32_t> {
        const Result<std::optional<pdb::SymbolView>> v = index->find_proc_by_rva(rva);
        if (!v || !v->has_value() || (*v)->rva != rva || (*v)->size == 0) {
            return std::nullopt;
        }
        return (*v)->size;
    };
    core::InlinedProcVerdicts verdicts;
    const std::vector<Diag> lp = core::prove_inlined_lambda_statics(ni, &verdicts);
    const std::vector<Diag> op = core::prove_inlined_owner_statics(ni, &verdicts);
    for (const Diag& e : lp) {
        std::printf("PROOF-LAMBDA CML%u %s\n", e.code, e.message.c_str());
    }
    for (const Diag& e : op) {
        std::printf("PROOF-OWNER CML%u %s\n", e.code, e.message.c_str());
    }
    std::printf("VERDICT %s\n", (r && lp.empty() && op.empty()) ? "accepted" : "refused");
    return 0;
}
