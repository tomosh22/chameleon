#pragma once

// WP-72 (ADR-0051): refuses an edit that changes what existing objects would have to look like.
//
// New code runs on objects the program made before the patch. When the edit adds a member to their class, the new code reads and
// writes past their end; when it makes an array longer, the array is still the old one. Nothing in the bind plan notices: names,
// not types, pair the old and the new side. So the types are compared: every class, struct and union the patch object defines with
// the definition of the same name in the module's PDB, and every variable bound to old storage with the type the PDB records for it.
//
//   CML3103  a class changed its size, bases, members or virtual functions   (refused)
//   CML3105  a variable that keeps its storage changed its type               (refused)
//   CML3106  a class overrides a virtual function it did not override before  (warning: existing objects keep the old table)
//
// The option accept_layout_changes turns the refusals into warnings, for a program that converts its objects in a CML_POSTPATCH_HOOK.
//
// Never a guess: a type the old PDB does not define, a type record that cannot be read, and types whose name says nothing stable
// (lambdas, unnamed types) are not judged. What a patch introduced is remembered, so that the next edit is compared with it.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cml/coff/coff.h"
#include "cml/core/bind_plan.h"
#include "cml/core/layout_diag_ids.h"
#include "cml/pdb/index.h"
#include "cml/pdb/type_records.h"
#include "cml/util/diag.h"

namespace cml::core {

// What patches brought into the process, as far as the module's PDB does not know it.
struct PatchedTypes {
    std::map<std::string, pdb::UdtShape> types;     // by unique name (or name, without one)
    std::map<std::string, std::string> variables;   // decorated name -> pdb::storage_type
    bool empty() const noexcept { return types.empty() && variables.empty(); }

    // An earlier value of each entry a patch changed, for its revert.
    struct Undo {
        std::vector<std::pair<std::string, std::optional<pdb::UdtShape>>> types;
        std::vector<std::pair<std::string, std::optional<std::string>>> variables;
    };
    Undo add(const PatchedTypes& introduced);
    void restore(const Undo& undo);
};

struct TypeLayoutInput {
    const coff::Object* object = nullptr;
    std::string object_name;
    const pdb::PdbIndex* module_pdb = nullptr;
    const bind::BindPlan* plan = nullptr;  // which variables keep their old storage
    PatchedTypes patched;                  // the module's, now
    // The compiler PDB the patch compile started from (toolchain::CompileOutcome::compiler_pdb_source), "" when it had none. The
    // object's types are then in a copy of it, which also holds what every other translation unit and earlier builds put there:
    // only what this compile appended is judged.
    std::string compiler_pdb_source;
};

struct TypeLayoutCheck {
    std::vector<Diag> changes;   // CML3103, CML3105
    std::vector<Diag> warnings;  // CML3106
    PatchedTypes introduced;     // to remember once the patch is applied
    std::size_t types = 0;       // definitions compared
    std::size_t variables = 0;   // variables compared
    double ms = 0;
};

TypeLayoutCheck check_type_layouts(const TypeLayoutInput& input);

}  // namespace cml::core
