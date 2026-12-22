#include "cml/core/type_layouts.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <set>
#include <unordered_map>

#include "cml/core/bind_types.h"
#include "cml/util/log.h"

namespace cml::core {

namespace {

constexpr std::size_t kNamedInMessage = 3;

const char* const kWhatToDo =
    "Undo that part of the edit, or build the program and start it again (a hot-restart runs the old build, so it does not help). "
    "If your CML_POSTPATCH_HOOK converts the existing objects, allow such edits with: set-option accept_layout_changes true";

// A name that counts instead of naming: another edit gives the same name to another type.
bool counted_name(std::string_view name) {
    for (const char* part : {"<lambda_", "<unnamed-tag>", "<unnamed-type-$", "<unnamed-enum-", "<anonymous-"}) {
        if (name.find(part) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

struct Change {
    std::string text;
    bool own = false;
};

std::string joined(std::vector<Change> changes) {
    std::stable_partition(changes.begin(), changes.end(), [](const Change& c) { return c.own; });  // the cause before what only moved with it
    std::string out;
    for (std::size_t i = 0; i < changes.size() && i < kNamedInMessage; ++i) {
        out += (i == 0 ? "" : "; ") + changes[i].text;
    }
    if (changes.size() > kNamedInMessage) {
        out += "; and " + std::to_string(changes.size() - kNamedInMessage) + " more";
    }
    return out;
}

// The recorded type of the variable at `rva`: the compiland's own record, else a global one of the name the object gives it.
std::optional<std::uint32_t> old_variable_type(const std::unordered_map<std::uint32_t, std::uint32_t>& of_compiland, const pdb::PdbIndex& pdb, std::uint32_t rva,
                                               const std::string& name) {
    if (const auto it = of_compiland.find(rva); it != of_compiland.end()) {
        return it->second == 0 ? std::nullopt : std::optional<std::uint32_t>(it->second);
    }
    if (const Result<std::vector<pdb::SymbolView>> globals = pdb.find_global_data(name)) {
        for (const pdb::SymbolView& s : *globals) {
            if (s.rva == rva && s.type_index != 0) {
                return s.type_index;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

PatchedTypes::Undo PatchedTypes::add(const PatchedTypes& introduced) {
    Undo undo;
    for (const auto& [name, shape] : introduced.types) {
        const auto it = types.find(name);
        undo.types.emplace_back(name, it == types.end() ? std::nullopt : std::optional<pdb::UdtShape>(it->second));
        types[name] = shape;
    }
    for (const auto& [name, type] : introduced.variables) {
        const auto it = variables.find(name);
        undo.variables.emplace_back(name, it == variables.end() ? std::nullopt : std::optional<std::string>(it->second));
        variables[name] = type;
    }
    return undo;
}

void PatchedTypes::restore(const Undo& undo) {
    for (const auto& [name, before] : undo.types) {
        if (before) {
            types[name] = *before;
        } else {
            types.erase(name);
        }
    }
    for (const auto& [name, before] : undo.variables) {
        if (before) {
            variables[name] = *before;
        } else {
            variables.erase(name);
        }
    }
}

TypeLayoutCheck check_type_layouts(const TypeLayoutInput& input) {
    TypeLayoutCheck out;
    const auto start = std::chrono::steady_clock::now();
    const pdb::PdbIndex& pdb = *input.module_pdb;
    bind::ObjectSignatures debug(*input.object, input.object_name);
    std::uint32_t first = 0;
    if (!input.compiler_pdb_source.empty()) {
        // Closed again at once: the compiler may write this file in the user's next build.
        if (const Result<std::unique_ptr<pdb::TypeServerPdb>> source = pdb::TypeServerPdb::open(input.compiler_pdb_source)) {
            first = (*source)->type_end();
        } else {
            CML_LOG(Warn, "WP72-LAYOUT object=%s: types not compared: %s", input.object_name.c_str(), source.error().message.c_str());
            return out;
        }
    }

    // ---- classes, structs and unions ----
    std::vector<Change> changes;
    std::set<std::string> judged;
    std::size_t unknown = 0;
    std::string why;
    const std::optional<std::vector<std::uint32_t>> definitions = debug.definitions(first, &why);
    if (!definitions) {
        CML_LOG(Info, "WP72-LAYOUT object=%s: types not compared: %s", input.object_name.c_str(), why.c_str());
        return out;
    }
    const pdb::TypeSource& types = *debug.types();
    for (const std::uint32_t index : *definitions) {
        pdb::TypeRecord record;
        std::string_view name;
        std::string_view unique;
        if (!types.find_type(index, record) || !pdb::udt_record_names(record, name, unique)) {
            continue;
        }
        const std::string key(unique.empty() ? name : unique);
        if (counted_name(key) || !judged.insert(key).second) {
            continue;
        }
        const std::optional<pdb::UdtShape> shape = pdb::udt_shape(types, index);
        if (!shape) {
            continue;
        }
        std::optional<pdb::ShapeDifference> difference;  // from the old definition it is nearest to; no layout text: the same
        const auto compare = [&](const pdb::UdtShape& before) {
            const pdb::ShapeDifference d = pdb::compare_shapes(before, *shape);
            if (!difference || (!difference->layout.empty() && d.layout.empty()) ||
                (difference->layout.empty() && d.layout.empty() && d.new_override.empty())) {
                difference = d;
            }
        };
        if (const auto patched = input.patched.types.find(key); patched != input.patched.types.end()) {
            compare(patched->second);
        } else {
            const Result<std::vector<std::uint32_t>> before = pdb.udt_definitions(key);
            if (!before) {
                CML_LOG(Warn, "WP72-LAYOUT object=%s: types not compared: %s", input.object_name.c_str(), before.error().message.c_str());
                return TypeLayoutCheck();
            }
            for (const std::uint32_t old_index : *before) {
                if (const std::optional<pdb::UdtShape> old_shape = pdb::udt_shape(pdb.types(), old_index)) {
                    compare(*old_shape);
                }
            }
        }
        if (!difference) {
            ++unknown;  // new with this edit, or never defined in the program's debug information
            out.introduced.types.emplace(key, *shape);
            continue;
        }
        ++out.types;
        if (!difference->layout.empty()) {
            changes.push_back({"'" + shape->name + "': " + difference->layout, difference->own});
            out.introduced.types.emplace(key, *shape);  // counts only when the change is accepted
        } else if (!difference->new_override.empty()) {
            out.warnings.push_back(Diag::make(layout_diag::kOverrideAdded,
                                              "'" + shape->name + "' now overrides '" + difference->new_override +
                                                  "'. Objects that exist already keep calling the inherited function; objects made from now on call the new one.",
                                              "Nothing to do if that is enough; otherwise make the objects again, or build the program and start it again."));
        }
    }
    if (!changes.empty()) {
        out.changes.push_back(Diag::make(layout_diag::kTypeLayoutChanged,
                                         "The layout of " + (changes.size() == 1 ? std::string("a type") : std::to_string(changes.size()) + " types") + " changed: " +
                                             joined(changes) + ". Objects in the running program still have the old layout, and the new code would misread them.",
                                         kWhatToDo));
    }

    // ---- variables ----
    changes.clear();
    std::unordered_map<std::uint32_t, std::uint32_t> of_compiland;  // rva -> type index, 0 when two records disagree
    if (const Result<std::vector<pdb::SymbolView>> symbols = pdb.compiland_symbols(input.plan->compiland_index)) {
        for (const pdb::SymbolView& s : *symbols) {
            if ((s.kind == pdb::SymbolKind::GlobalData || s.kind == pdb::SymbolKind::LocalData) && s.rva != pdb::kNoRva && s.type_index != 0) {
                const auto [it, added] = of_compiland.emplace(s.rva, s.type_index);
                if (!added && it->second != s.type_index) {
                    it->second = 0;
                }
            }
        }
    }
    std::unordered_map<std::uint64_t, const bind::ObjectSignatures::Variable*> new_types;  // (section << 32) | value
    const std::vector<bind::ObjectSignatures::Variable> variables = debug.variables();
    for (const bind::ObjectSignatures::Variable& v : variables) {
        new_types.emplace((static_cast<std::uint64_t>(v.section) << 32) | v.value, &v);
    }
    for (const bind::SymbolDecision& s : input.plan->decisions) {
        const bool kept = s.decision == bind::DecisionKind::BindOldData;
        if (!s.defined || (!kept && s.decision != bind::DecisionKind::PatchNewData)) {
            continue;
        }
        const auto found = new_types.find((static_cast<std::uint64_t>(s.section) << 32) | s.value);
        if (found == new_types.end()) {
            continue;
        }
        const bind::ObjectSignatures::Variable& v = *found->second;
        const std::optional<std::string> now = pdb::storage_type(types, v.type_index);
        if (!now || counted_name(*now)) {
            continue;
        }
        if (!kept) {
            out.introduced.variables.emplace(s.name, *now);
            continue;
        }
        std::optional<std::string> before;
        std::optional<std::uint64_t> old_size;
        if (s.source == bind::BindSource::Registry) {
            if (const auto it = input.patched.variables.find(s.name); it != input.patched.variables.end()) {
                before = it->second;
            }
        } else if (s.old_address.valid && s.old_address.rva != pdb::kNoRva) {
            if (const std::optional<std::uint32_t> old_type = old_variable_type(of_compiland, pdb, s.old_address.rva, v.name)) {
                before = pdb::storage_type(pdb.types(), *old_type);
                old_size = pdb.type_size(*old_type);
            }
        }
        if (!before || counted_name(*before)) {
            continue;
        }
        ++out.variables;
        if (*before != *now) {
            const std::optional<std::uint64_t> new_size = pdb::type_size_of(types, v.type_index, {});
            const std::string sizes = old_size && new_size && *old_size != *new_size ? " (" + std::to_string(*old_size) + " -> " + std::to_string(*new_size) + " bytes)" : std::string();
            changes.push_back({"'" + v.name + "'" + sizes, true});
        }
    }
    if (!changes.empty()) {
        out.changes.push_back(Diag::make(layout_diag::kVariableTypeChanged,
                                         "The type of " + (changes.size() == 1 ? std::string("a variable") : std::to_string(changes.size()) + " variables") + " changed: " +
                                             joined(changes) + ". The running program keeps the old storage and its value, which do not fit the new type.",
                                         std::string("Give the variable another name (it then starts with its initial value), or: ") + kWhatToDo));
    }
    out.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    CML_LOG(Info, "WP72-LAYOUT object=%s source=%s definitions=%zu compared=%zu unknown=%zu variables=%zu changes=%zu ms=%.1f", input.object_name.c_str(),
            bind::to_string(debug.origin()), definitions->size(), out.types, unknown, out.variables, out.changes.size(), out.ms);
    return out;
}

}  // namespace cml::core
