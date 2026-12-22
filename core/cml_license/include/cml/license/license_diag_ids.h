#pragma once

#include <cstdint>

// Diagnostic ids of licensing (WP-32, ADR-0050). A build configured without CML_LICENSE_PUBLIC_KEYS (every development build)
// uses the no-op provider and raises none of them.
namespace cml::license::diag {

inline constexpr std::uint32_t kLicenseNotice = 5987;      // the licence or the trial ends soon, or the grace period runs (warning)
inline constexpr std::uint32_t kLicenseKeyInvalid = 5988;  // the text is not a licence key, or the vendor did not sign it
inline constexpr std::uint32_t kLicenseStore = 5989;       // the licence file cannot be written or removed
inline constexpr std::uint32_t kLicenseRefused = 5998;     // the check completed: this installation may not reload or restart
inline constexpr std::uint32_t kLicenseCheckFailed = 5999;  // the check could not be completed (the broker runs all the same)

}  // namespace cml::license::diag
