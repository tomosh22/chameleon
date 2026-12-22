#pragma once

#include <functional>
#include <mutex>
#include <optional>

#include "cml/license/license.h"
#include "cml/util/diag.h"

namespace cml::core {

// ADR-0050: whether this broker may reload and restart. The licence is checked when the broker starts; once the answer is yes it
// stays yes until the broker ends, so a licence that runs out never stops a session. While the answer is no, every request
// (`status` too) checks again: `cml_broker license install` takes effect at once, in the running broker.
class LicenseGate {
public:
    using Check = std::function<license::Status()>;
    explicit LicenseGate(Check check) : check_(std::move(check)), status_(check_()) {}

    license::Status status() {
        const std::lock_guard<std::mutex> lock(mutex_);
        recheck();
        return status_;
    }

    // The diagnostic to answer with, or nothing when the request may run. Any thread.
    std::optional<Diag> refusal() {
        const std::lock_guard<std::mutex> lock(mutex_);
        recheck();
        return status_.verdict == license::Verdict::Refused ? std::optional<Diag>(status_.diag) : std::nullopt;
    }

private:
    void recheck() {
        if (status_.verdict == license::Verdict::Refused) {
            status_ = check_();
        }
    }

    const Check check_;
    std::mutex mutex_;
    license::Status status_;
};

}  // namespace cml::core
