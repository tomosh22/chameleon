#pragma once

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "cml/license/license.h"

namespace cml::core {

// The licence check of this build: the no-op provider when it was configured without public keys, else commercial.h's.
// start_trial = false only looks: a trial that has not begun stays that way.
std::function<license::Status()> licence_check(bool start_trial);

// `cml_broker license [status | install <file|key> | remove] [--json]` (ADR-0050). `args` are the arguments AFTER the word
// "license". Exit code: 0 done (status: reloads are allowed), 1 not (status: they are refused), 2 usage error.
int run_license_command(const std::vector<std::string>& args, std::FILE* out, std::FILE* err);

}  // namespace cml::core
