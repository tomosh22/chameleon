#include "cml/core/license_command.h"

#include <memory>

#include "cml/core/version.h"
#include "cml/ipc/json.h"
#include "cml/license/commercial.h"
#include "cml/license/license_diag_ids.h"

namespace cml::core {
namespace {

using ipc::json::Value;

void print_usage(std::FILE* out) {
    std::fputs("usage: cml_broker license [status] [--json]\n"
               "       cml_broker license install <key file | key> [--json]\n"
               "       cml_broker license remove [--json]\n",
               out);
}

int fail(const Diag& problem, bool json, std::FILE* out, std::FILE* err) {
    if (json) {
        Value v = Value::object();
        v.set("ok", Value::boolean(false));
        v.set("id", Value::string(problem.id()));
        v.set("message", Value::string(problem.message));
        v.set("action", Value::string(problem.what_to_do));
        std::fprintf(out, "%s\n", ipc::json::serialize(v).c_str());
    } else {
        std::fprintf(err, "%s\n", problem.format().c_str());
    }
    return 1;
}

int report(const license::Status& status, bool json, std::FILE* out) {
    const bool refused = status.verdict == license::Verdict::Refused;
    const Diag& note = status.diag.valid() ? status.diag : status.notice;
    if (json) {
        Value v = Value::object();
        v.set("ok", Value::boolean(!refused));
        v.set("enforced", Value::boolean(license::enforced()));
        v.set("state", Value::string(status.state));
        for (const auto& [name, text] : {std::pair{"holder", &status.holder}, std::pair{"licence", &status.id}, std::pair{"plan", &status.plan}, std::pair{"ends", &status.ends}}) {
            if (!text->empty()) {
                v.set(name, Value::string(*text));
            }
        }
        if (status.days_left >= 0) {
            v.set("days_left", Value::integer(status.days_left));
        }
        if (note.valid()) {
            v.set("id", Value::string(note.id()));
            v.set("message", Value::string(note.message));
            v.set("action", Value::string(note.what_to_do));
        }
        std::fprintf(out, "%s\n", ipc::json::serialize(v).c_str());
    } else {
        std::fprintf(out, "%s: %s\n", status.state.c_str(), status.detail.c_str());
        if (note.valid()) {
            std::fprintf(out, "%s\n", note.format().c_str());
        }
    }
    return refused ? 1 : 0;
}

}  // namespace

std::function<license::Status()> licence_check(bool start_trial) {
    license::Context context;
    context.product_version = version_string();
    if (!license::enforced()) {
        return [context] { return license::check(context); };
    }
    return [context, start_trial]() -> license::Status {
        // Read anew each time: the environment and the files may have changed since a refusal.
        Result<license::CommercialOptions> options = license::default_options();
        if (!options) {
            license::Status status;
            status.verdict = license::Verdict::Refused;
            status.state = "refused";
            status.detail = options.error().message;
            status.diag = options.error();
            return status;
        }
        options->start_trial = start_trial;
        return license::CommercialProvider(std::move(*options)).check(context);
    };
}

int run_license_command(const std::vector<std::string>& args, std::FILE* out, std::FILE* err) {
    bool json = false;
    std::vector<std::string> words;
    for (const std::string& arg : args) {
        if (arg == "--json") {
            json = true;
        } else if (arg == "--help") {
            print_usage(out);
            return 0;
        } else if (arg.rfind("--", 0) == 0) {
            std::fprintf(err, "cml_broker license: unknown option '%s'\n", arg.c_str());
            print_usage(err);
            return 2;
        } else {
            words.push_back(arg);
        }
    }
    const std::string verb = words.empty() ? "status" : words[0];
    if (verb == "status" && words.size() <= 1) {
        return report(licence_check(false)(), json, out);
    }
    if (verb == "install" && words.size() == 2) {
        if (!license::enforced()) {
            return fail(Diag::make(license::diag::kLicenseStore, "this is a development build of Chameleon: it needs no licence and cannot check one", "Install the licence with the cml_broker.exe of the release package."), json, out, err);
        }
        const Result<license::CommercialOptions> options = license::default_options();
        if (!options) {
            return fail(options.error(), json, out, err);
        }
        const Result<license::Status> installed = license::install(words[1], *options);
        return installed ? report(*installed, json, out) : fail(installed.error(), json, out, err);
    }
    if (verb == "remove" && words.size() == 1) {
        const Result<bool> removed = license::remove();
        if (!removed) {
            return fail(removed.error(), json, out, err);
        }
        if (json) {
            Value v = Value::object();
            v.set("ok", Value::boolean(true));
            v.set("removed", Value::boolean(*removed));
            std::fprintf(out, "%s\n", ipc::json::serialize(v).c_str());
        } else {
            std::fputs(*removed ? "the licence was removed\n" : "there was no licence to remove\n", out);
        }
        return 0;
    }
    print_usage(err);
    return 2;
}

}  // namespace cml::core
