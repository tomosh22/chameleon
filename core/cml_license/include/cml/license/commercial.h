#pragma once

#include <functional>
#include <string>
#include <vector>

#include "cml/license/key.h"
#include "cml/license/license.h"

// The provider of a build that is sold (ADR-0050): an offline licence key, or a trial that starts by itself.
//
// It never talks to a network and never writes anything but the trial's start day. When that cannot be written the broker runs
// all the same (CML5999): a disk problem must not end an evaluation before it starts.
namespace cml::license {

inline constexpr int kTrialDays = 30;
inline constexpr int kGraceDays = 14;       // how long an expired subscription keeps working
inline constexpr int kExpiryNoticeDays = 14;  // how long before the end the user is told

struct CommercialOptions {
    std::vector<PublicKey> keys;
    std::optional<Day> released;  // the day of this release; compared with a perpetual licence's updates_until
    // Where a key may be, best first. `inline_key` (CML_LICENSE_KEY: build machines) comes before the files. A key that allows
    // wins over an earlier one that does not, so an expired personal key does not hide the machine's valid one.
    std::string inline_key;
    std::vector<std::string> files;
    std::string trial_file;
    bool start_trial = true;  // false: a look (`cml_broker license status`) must not start the trial
    std::function<Day()> today = current_day;
};

class CommercialProvider final : public Provider {
public:
    explicit CommercialProvider(CommercialOptions options);
    Status check(const Context& context) const override;

private:
    Status judge(const License& license, Day today) const;
    Status trial(Day today) const;
    CommercialOptions options_;
};

// The key file of the current user: what `license install` writes and `license remove` deletes.
// Windows: %APPDATA%\Chameleon\license.key. "" when the environment names no such directory.
std::string user_license_file();

// True when this build enforces licences: it was configured with CML_LICENSE_PUBLIC_KEYS.
bool enforced() noexcept;

// The options of this build and this user: the compiled-in keys and release day, CML_LICENSE_KEY, CML_LICENSE_FILE, the user's
// file and the machine's (%PROGRAMDATA%\Chameleon\license.key). Fails when the compiled-in values cannot be read (never in a
// package: package.ps1 runs the broker it built).
Result<CommercialOptions> default_options();

// Reads `source` (a file, or the key itself), checks it for this build and stores it in `file` ("" = user_license_file()).
// Nothing is written unless the key would allow this build to run.
Result<Status> install(const std::string& source, const CommercialOptions& options, const std::string& file = {});
// Deletes the user's key. true: there was one.
Result<bool> remove(const std::string& file = {});

}  // namespace cml::license
