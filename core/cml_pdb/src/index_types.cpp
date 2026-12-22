// WP-37: the type streams of a PdbIndex (lazy, sparse; detail/type_stream.h) and TypeServerPdb, the compiler PDB of an
// object compiled with /Zi, opened for its types only.

#include <algorithm>
#include <chrono>
#include <map>
#include <cstring>
#include <set>
#include <string>

#include "cml/pdb/diag_ids.h"
#include "cml/util/log.h"
#include "index_impl.h"

namespace cml::pdb {

using namespace detail;

namespace {

constexpr std::uint32_t kTpiStream = 2;
constexpr std::uint32_t kIpiStream = 4;

struct PdbTypeSource final : TypeSource {
    explicit PdbTypeSource(const PdbIndex::Impl& i) : impl(i) {}
    bool find_type(std::uint32_t index, TypeRecord& out) const override {
        const TypeStream* s = impl.type_stream(true);
        return s != nullptr && s->find(index, out);
    }
    bool find_id(std::uint32_t index, TypeRecord& out) const override {
        const TypeStream* s = impl.type_stream(false);
        return s != nullptr && s->find(index, out);
    }
    const PdbIndex::Impl& impl;
};

FunctionSignature unreadable(const Diag& d) {
    FunctionSignature s;
    s.diag_id = d.code;
    s.why = d.message;
    return s;
}

}  // namespace

const TypeStream* PdbIndex::Impl::type_stream(bool want_tpi, Diag* error) const {
    const int slot = want_tpi ? 1 : 0;
    std::lock_guard<std::mutex> lock(type_stream_mutex);
    if (!type_stream_tried[slot]) {
        type_stream_tried[slot] = true;
        Result<std::unique_ptr<TypeStream>> opened = TypeStream::open(*msf, want_tpi ? kTpiStream : kIpiStream, path, want_tpi ? "TPI" : "IPI");
        if (opened) {
            type_streams[slot] = std::move(opened).value();
            const TypeStreamStats st = type_streams[slot]->stats();
            CML_LOG(Debug, "cml_pdb: '%s': %s stream opened for types: %llu record bytes, %u chunk(s), %s", path.c_str(), want_tpi ? "TPI" : "IPI",
                    static_cast<unsigned long long>(st.record_bytes), st.chunks, st.sparse ? "sparse (type-index offset table)" : "one chunk (no usable offset table)");
        } else {
            type_stream_errors[slot] = opened.error();
            CML_LOG(Debug, "cml_pdb: %s", opened.error().format().c_str());
        }
    }
    if (type_streams[slot] == nullptr && error != nullptr && type_stream_errors[slot]) {
        *error = *type_stream_errors[slot];
    }
    return type_streams[slot].get();
}

const TypeSource& PdbIndex::types() const {
    std::lock_guard<std::mutex> lock(impl_->type_stream_mutex);
    if (impl_->type_source == nullptr) {
        impl_->type_source = std::make_unique<PdbTypeSource>(*impl_);
    }
    return *impl_->type_source;
}

FunctionSignature PdbIndex::proc_signature(const SymbolView& proc) const {
    if (!is_proc_kind(proc.kind)) {
        FunctionSignature s;
        s.diag_id = diag::kBadTypeRecord;
        s.why = "'" + std::string(proc.name) + "' is not a procedure symbol";
        return s;
    }
    Diag error;
    if (impl_->type_stream(true, &error) == nullptr) {
        return unreadable(error);
    }
    if (proc.type_is_id && impl_->type_stream(false, &error) == nullptr) {
        return unreadable(error);
    }
    return function_signature(types(), proc.type_index, proc.type_is_id);
}

Result<const std::vector<ClosureClass>*> PdbIndex::closure_classes() const {
    std::lock_guard<std::mutex> lock(impl_->closures_mutex);
    if (!impl_->closures_built) {
        impl_->closures_built = true;
        Diag error;
        const TypeStream* tpi = impl_->type_stream(true, &error);
        if (tpi == nullptr) {
            impl_->closures_error = error.code != 0 ? error : Diag::make(diag::kBadTypeStream, "The TPI stream of '" + impl_->path + "' cannot be read.", "Rebuild the module with full debug information.");
        } else {
            std::map<std::string, std::size_t> seen;  // unique name -> position in closures
            const auto start = std::chrono::steady_clock::now();
            // One walk of the stream; the chunks it reads are not kept (the signature reader keeps only what it looks up).
            const bool complete = tpi->walk([&](std::uint32_t index, const TypeRecord& record) {
                if (record.kind != 0x1504 && record.kind != 0x1505) {  // LF_CLASS, LF_STRUCTURE
                    return;
                }
                std::string_view name;
                std::string_view unique;
                if (!udt_record_names(record, name, unique) || unique.size() < 13 || unique.compare(0, 2, ".?") != 0 || unique.compare(4, 8, "<lambda_") != 0) {
                    return;
                }
                std::string plain = without_tu_discriminator(unique);
                const bool forward = record.body_len >= 4 && (static_cast<std::uint32_t>(record.body[2]) & 0x80u) != 0;  // property: fwdref
                const auto [at, added] = seen.emplace(plain, impl_->closures.size());
                if (added) {
                    impl_->closures.push_back({std::string(name), std::move(plain), 0});
                }
                if (!forward && impl_->closures[at->second].definition == 0) {
                    impl_->closures[at->second].definition = index;
                }
            });
            if (!complete) {
                // A record that cannot be read could be a closure: the list would say less than the PDB, and its user refuses
                // on less rather than more. Not a partial answer.
                impl_->closures.clear();
                impl_->closures_error = Diag::make(diag::kBadTypeRecord, "The TPI stream of '" + impl_->path + "' has records that cannot be read, so its closure classes are not known.",
                                                   "Rebuild the module with full debug information.");
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            CML_LOG(Info, "WP46-CLOSURES pdb='%s' closures=%zu records=%u complete=%d ms=%.1f", impl_->path.c_str(), impl_->closures.size(), tpi->type_end() - tpi->type_begin(),
                    complete ? 1 : 0, ms);
        }
    }
    if (impl_->closures_error) {
        return *impl_->closures_error;
    }
    return &impl_->closures;
}

namespace {
constexpr std::uint64_t kConflictingSize = ~0ull;  // two definitions of one unique name with different sizes
}  // namespace

std::optional<std::uint64_t> PdbIndex::type_size(std::uint32_t index) const {
    const TypeSource& source = types();
    return type_size_of(source, index, [this](const std::string& unique) -> std::optional<std::uint64_t> {
        std::lock_guard<std::mutex> lock(impl_->udt_sizes_mutex);
        if (!impl_->udt_sizes_built) {
            impl_->udt_sizes_built = true;
            const TypeStream* tpi = impl_->type_stream(true);
            impl_->udt_sizes_ok = tpi != nullptr && tpi->walk([&](std::uint32_t, const TypeRecord& record) {
                std::string_view name;
                std::string_view u;
                const std::optional<std::uint64_t> size = udt_definition_size(record);
                // (Second review: keyed by the EXACT unique name; two definitions of one name that disagree on the size make it
                // unknown, never the first one's.)
                if (size && udt_record_names(record, name, u) && !u.empty()) {
                    const auto [at, added] = impl_->udt_sizes.emplace(std::string(u), *size);
                    if (!added && at->second != *size) {
                        at->second = kConflictingSize;
                    }
                }
            });
            CML_LOG(Info, "WP46-UDT-SIZES pdb='%s' definitions=%zu complete=%d", impl_->path.c_str(), impl_->udt_sizes.size(), impl_->udt_sizes_ok ? 1 : 0);
        }
        if (!impl_->udt_sizes_ok) {
            return std::nullopt;
        }
        const auto it = impl_->udt_sizes.find(unique);
        return it == impl_->udt_sizes.end() || it->second == kConflictingSize ? std::nullopt : std::optional<std::uint64_t>(it->second);
    });
}

namespace {
std::uint64_t name_hash(std::string_view text) {  // FNV-1a
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (const char c : text) {
        h = (h ^ static_cast<std::uint8_t>(c)) * 0x100000001B3ull;
    }
    return h;
}
}  // namespace

Result<std::vector<std::uint32_t>> PdbIndex::udt_definitions(std::string_view unique_or_name) const {
    const TypeSource& source = types();
    std::lock_guard<std::mutex> lock(impl_->udt_table_mutex);
    if (!impl_->udt_table_built) {
        impl_->udt_table_built = true;
        Diag error;
        const auto start = std::chrono::steady_clock::now();
        const TypeStream* tpi = impl_->type_stream(true, &error);
        const bool complete = tpi != nullptr && tpi->walk([&](std::uint32_t index, const TypeRecord& record) {
            std::string_view name;
            std::string_view unique;
            if (udt_definition_size(record) && udt_record_names(record, name, unique)) {
                impl_->udt_table.emplace_back(name_hash(unique.empty() ? name : unique), index);
            }
        });
        if (!complete) {
            impl_->udt_table.clear();
            impl_->udt_table_error = tpi == nullptr && error.code != 0
                                         ? error
                                         : Diag::make(diag::kBadTypeStream, "The type records of '" + impl_->path + "' cannot be read completely.", "Rebuild the module with full debug information.");
        }
        std::sort(impl_->udt_table.begin(), impl_->udt_table.end());
        CML_LOG(Info, "WP72-UDT-TABLE pdb='%s' definitions=%zu complete=%d ms=%.1f", impl_->path.c_str(), impl_->udt_table.size(), complete ? 1 : 0,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    if (impl_->udt_table_error) {
        return *impl_->udt_table_error;
    }
    std::vector<std::uint32_t> out;
    const std::uint64_t hash = name_hash(unique_or_name);
    for (auto it = std::lower_bound(impl_->udt_table.begin(), impl_->udt_table.end(), std::pair<std::uint64_t, std::uint32_t>(hash, 0u));
         it != impl_->udt_table.end() && it->first == hash; ++it) {
        TypeRecord record;
        std::string_view name;
        std::string_view unique;
        if (source.find_type(it->second, record) && udt_record_names(record, name, unique) && (unique.empty() ? name : unique) == unique_or_name) {
            out.push_back(it->second);
        }
    }
    return out;
}

TypeStreamStats PdbIndex::type_stream_stats(bool tpi) const {
    const int slot = tpi ? 1 : 0;
    std::lock_guard<std::mutex> lock(impl_->type_stream_mutex);
    return impl_->type_streams[slot] != nullptr ? impl_->type_streams[slot]->stats() : TypeStreamStats();
}

// ---- TypeServerPdb ---------------------------------------------------------------------------------------------------

struct TypeServerPdb::Impl {
    std::shared_ptr<const MappedFile> file;
    std::unique_ptr<Msf> msf;
    PdbId id;
    std::string path;
    std::unique_ptr<TypeStream> tpi;
    std::unique_ptr<TypeStream> ipi;  // absent in PDBs written by old compilers
};

TypeServerPdb::TypeServerPdb(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
TypeServerPdb::~TypeServerPdb() = default;

Result<std::unique_ptr<TypeServerPdb>> TypeServerPdb::open(const std::string& pdb_path) {
    Result<PdbProbe> probe = probe_pdb(pdb_path);
    if (!probe) {
        return probe.error();
    }
    auto impl = std::make_unique<Impl>();
    impl->file = std::move(probe->file);
    impl->msf = std::move(probe->msf);
    impl->id.guid = probe->id.guid;
    impl->id.age = probe->info_age;  // LF_TYPESERVER2 records the age of the PDB info stream
    impl->path = pdb_path;
    Result<std::unique_ptr<TypeStream>> tpi = TypeStream::open(*impl->msf, kTpiStream, pdb_path, "TPI");
    if (!tpi) {
        return tpi.error();
    }
    impl->tpi = std::move(tpi).value();
    Result<std::unique_ptr<TypeStream>> ipi = TypeStream::open(*impl->msf, kIpiStream, pdb_path, "IPI");
    if (ipi) {
        impl->ipi = std::move(ipi).value();
    } else {
        CML_LOG(Debug, "cml_pdb: type server '%s' has no usable IPI stream: %s", pdb_path.c_str(), ipi.error().format().c_str());
    }
    return std::unique_ptr<TypeServerPdb>(new TypeServerPdb(std::move(impl)));
}

std::uint32_t TypeServerPdb::type_end() const noexcept { return impl_->tpi->type_end(); }

bool TypeServerPdb::find_type(std::uint32_t index, TypeRecord& out) const {
    return impl_->tpi->find(index, out);
}

bool TypeServerPdb::walk_types(const std::function<void(std::uint32_t index, const TypeRecord& record)>& visit) const {
    return impl_->tpi->walk(visit);
}

bool TypeServerPdb::find_id(std::uint32_t index, TypeRecord& out) const {
    return impl_->ipi != nullptr && impl_->ipi->find(index, out);
}

const PdbId& TypeServerPdb::id() const noexcept {
    return impl_->id;
}

const std::string& TypeServerPdb::path() const noexcept {
    return impl_->path;
}

}  // namespace cml::pdb
