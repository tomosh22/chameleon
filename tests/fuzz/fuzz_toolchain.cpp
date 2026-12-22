// Fuzz target: the toolchain parser, core/cml_toolchain (WP-71, R-41): command-line tokenising and quoting, response
// files, recorded commands (PDB build environment, compile_commands.json) and the rewrite of a recorded command into the
// patch compile (rules, PCH modes, cc1), the tool banners and the linker's output.
//
// Input = NUL-separated fields (gen_seeds.cpp writes one per case of tests/unit/toolchain/command_corpus.h):
//   [0] what: its first character picks the producer ('c' cl, 'k' clang-cl, '1' a clang cc1 record, 'j' compile_commands.json
//       in field 4, 'e' a PDB build environment); its second the PCH mode of the rewrite ('1' ForceZ7, '3' DropPch;
//       KeepZiPrivatePdb is left out: it looks for the compiler PDB on disk, where a fuzzed path may name anything)
//   [1] compiler path  [2] cwd  [3] source  [4] the recorded command (or the JSON)
//   [5...] response files, each "<path>\n<bytes>" (the rewrite's file reader serves only these; anything else is CML1500)
// Every field is also given to the tokenisers, the tool-banner parser and the linker-output summary.
//
// Invariants (a violation prints the input's fields and aborts):
//   * split_command_line(join_command_line(args)) == args for the arguments of every split (quote_argument promises it);
//   * a rewrite that succeeds produces a command line that splits back into its argument list, and the same rewrite twice
//     gives the same result.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "cml/toolchain/command_line.h"
#include "cml/toolchain/compile_commands.h"
#include "cml/toolchain/link_patch.h"
#include "cml/toolchain/record.h"
#include "cml/toolchain/rewrite.h"
#include "cml/toolchain/tool_info.h"
#include "cml/util/log.h"
#include "fuzz_common.h"
#include "fuzz_expect.h"

namespace {

// What the inputs reached (fuzz_expect.h: the replay of the seeds must reach tests/fuzz/expect/toolchain.txt).
struct Counts {
    std::map<std::string, unsigned long long> n;
    ~Counts() { cml::fuzz::report("toolchain", n); }
};
Counts& counts() {
    static Counts c;
    return c;
}

using namespace cml;
using namespace cml::toolchain;

std::vector<std::string_view> fields_of(std::string_view all) {
    std::vector<std::string_view> out;
    std::size_t at = 0;
    while (out.size() < 64) {
        const std::size_t nul = all.find('\0', at);
        out.push_back(all.substr(at, nul == std::string_view::npos ? std::string_view::npos : nul - at));
        if (nul == std::string_view::npos) {
            break;
        }
        at = nul + 1;
    }
    return out;
}

[[noreturn]] void bug(const char* what, const std::vector<std::string_view>& fields) {
    std::fprintf(stderr, "fuzz_toolchain: %s\n", what);
    for (std::size_t i = 0; i < fields.size() && i < 8; ++i) {
        std::fprintf(stderr, "  field %zu: '%.*s'\n", i, static_cast<int>(fields[i].size() < 400 ? fields[i].size() : 400), fields[i].data());
    }
    std::fflush(stderr);
    std::abort();
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string_view base_of(std::string_view p) {
    const std::size_t slash = p.find_last_of("/\\");
    return slash == std::string_view::npos ? p : p.substr(slash + 1);
}

void check_round_trip(const std::vector<std::string>& args, const std::vector<std::string_view>& fields) {
    const std::string joined = join_command_line(args);
    if (split_command_line(joined) != args) {
        bug("split_command_line(join_command_line(args)) != args", fields);
    }
}

std::uint64_t tokenise(std::string_view text, const std::vector<std::string_view>& fields) {
    std::uint64_t acc = 0;
    const std::vector<std::string> crt = split_command_line(text, QuoteMode::Crt);
    check_round_trip(crt, fields);
    const std::vector<std::string> shell = split_command_line(text, QuoteMode::ShellArgv);
    check_round_trip(shell, fields);
    acc += crt.size() + shell.size() + split_command_line_posix(text).size() + tokenize_recorded_command(text).size();
    acc += quote_argument(text).size() + decode_response_file_bytes(text).size() + lower_base_name(text).size();
    acc += static_cast<std::uint64_t>(family_from_path(text));
    const ToolInfo t = parse_tool_banner(text, family_from_path(text));
    acc += static_cast<std::uint64_t>(t.family) + t.version_text.size() + t.target.size() + t.major();
    std::array<unsigned, 4> v{};
    acc += parse_version_numbers(text, v) ? v[0] + v[3] : 0;
    const LinkOutputSummary s = summarize_link_output(text, "lld-link");
    acc += s.errors.size() + s.warnings.size() + s.unresolved.size();
    return acc;
}

std::string result_text(const Result<RewriteResult>& r) {
    if (!r) {
        return "error " + r.error().id() + " " + r.error().message;
    }
    std::string out = r->command_line + "\n" + r->compiler + "\n" + r->cwd + "\n" + r->source + "\n" + r->pdb_copy_from + "\n" + r->pdb_copy_to + "\n";
    for (const std::string& a : r->expanded_args) out += a + "\x01";
    out += "\n";
    for (const Diag& w : r->warnings) out += w.id() + " " + w.message + "\n";
    out += std::to_string(static_cast<int>(r->dialect)) + (r->uses_pch ? " pch" : "") + (r->debug_info_replaced ? " z7" : "");
    return out;
}

std::uint64_t rewrite(const CompileRecord& record, PchDebugMode mode, const std::vector<std::string_view>& fields) {
    RewriteOptions o;
    o.output_object = "C:\\cml\\session\\module\\0123456789abcdef\\patch.obj";
    o.pch_debug = mode;
    o.capture_includes = fields.size() > 0 && fields[0].size() > 2 && fields[0][2] == 'i';
    o.file_reader = [&fields](const std::string& path) -> Result<std::string> {
        for (std::size_t i = 5; i < fields.size(); ++i) {
            const std::size_t nl = fields[i].find('\n');
            const std::string_view name = fields[i].substr(0, nl);
            if (nl != std::string_view::npos && !name.empty() && (lower(name) == lower(path) || lower(base_of(name)) == lower(base_of(path)))) {
                return decode_response_file_bytes(fields[i].substr(nl + 1));
            }
        }
        return Diag::make(1500, "response file '" + path + "' is not part of this input", "-");
    };
    const Result<RewriteResult> r = rewrite_for_patch(record, o);
    const Result<RewriteResult> again = rewrite_for_patch(record, o);
    if (result_text(r) != result_text(again)) {
        bug("the same rewrite gave two results", fields);
    }
    if (!r) {
        return r.error().code;
    }
    if (split_command_line(r->command_line) != r->args) {
        bug("the rewritten command line does not split into the rewritten arguments", fields);
    }
    ++counts().n["rewritten"];
    return r->args.size() + r->trace.size() + r->warnings.size() + patch_object_path("C:\\t", record.compiler, 42, record.source).size();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const bool quiet = [] {
        set_log_level(LogLevel::Off);
        return true;
    }();
    fuzz::use(quiet ? 1 : 0);
    const std::string all(reinterpret_cast<const char*>(data), size);
    const std::vector<std::string_view> f = fields_of(all);
    std::uint64_t acc = 0;
    for (const std::string_view field : f) {
        acc += tokenise(field, f);
    }
    const auto field = [&f](std::size_t i) { return i < f.size() ? std::string(f[i]) : std::string(); };
    const char what = f[0].empty() ? 'c' : f[0][0];
    const PchDebugMode mode = f[0].size() > 1 && f[0][1] == '3' ? PchDebugMode::DropPch : PchDebugMode::ForceZ7;

    // Response files on their own (the expansion's depth and count limits, cycles).
    {
        const std::vector<std::string> args = split_command_line(f.size() > 4 ? f[4] : std::string_view());
        const FileReader reader = [&f](const std::string& path) -> Result<std::string> {
            for (std::size_t i = 5; i < f.size(); ++i) {
                const std::size_t nl = f[i].find('\n');
                if (nl != std::string_view::npos && lower(base_of(f[i].substr(0, nl))) == lower(base_of(path))) {
                    return std::string(f[i].substr(nl + 1));
                }
            }
            return Diag::make(1500, "not part of this input", "-");
        };
        const Result<std::vector<std::string>> expanded = expand_response_files(args, field(2), reader);
        acc += expanded ? expanded->size() : expanded.error().code;
        counts().n["expanded"] += expanded ? 1u : 0u;
    }

    if (what == 'j') {
        const Result<std::vector<CompileCommandEntry>> entries = parse_compile_commands(f.size() > 4 ? f[4] : std::string_view());
        if (entries) {
            counts().n["json_files"] += 1;
            acc += find_compile_command(*entries, field(3), field(2)) != nullptr ? 1 : 0;
            for (std::size_t i = 0; i < entries->size() && i < 8; ++i) {
                const Result<CompileRecord> record = record_from_compile_command((*entries)[i]);
                acc += record ? rewrite(*record, mode, f) : record.error().code;
            }
        } else {
            acc += entries.error().code;
        }
    } else if (what == 'e') {
        pdb::BuildEnv env;
        env.source = pdb::EnvSource::BuildInfo;
        env.pairs = {{"cwd", field(2)}, {"cl", field(1)}, {"cmd", field(4)}, {"src", field(3)}, {"pdb", "vc140.pdb"}};
        const Result<CompileRecord> record = record_from_build_env(env);
        acc += record ? rewrite(*record, mode, f) : record.error().code;
    } else {
        CompileRecord record;
        record.origin = RecordOrigin::PdbBuildInfo;
        record.compiler = field(1);
        if (record.compiler.empty()) {
            record.compiler = what == 'k' ? "C:\\LLVM\\bin\\clang-cl.exe" : what == '1' ? "C:\\LLVM\\bin\\clang.exe" : "C:\\VS\\bin\\Hostx64\\x64\\cl.exe";
        }
        record.cwd = field(2);
        record.source = field(3);
        record.args = tokenize_recorded_command(f.size() > 4 ? f[4] : std::string_view());
        acc += static_cast<std::uint64_t>(detect_dialect(record));
        acc += rewrite(record, mode, f);
    }
    ++counts().n["inputs"];
    fuzz::use(acc);
    return 0;
}
