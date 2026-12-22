#pragma once

#include <cstdint>

// Diagnostic ids of the type comparison (WP-72, ADR-0051; type_layouts.h).
namespace cml::core::layout_diag {

inline constexpr std::uint32_t kTypeLayoutChanged = 3103;    // a class changed its size, bases, members or virtual functions (error)
inline constexpr std::uint32_t kVariableTypeChanged = 3105;  // a variable that keeps its old storage changed its type (error)
inline constexpr std::uint32_t kOverrideAdded = 3106;        // a new override that existing objects do not use (warning)

}  // namespace cml::core::layout_diag
