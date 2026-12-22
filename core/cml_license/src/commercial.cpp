#include "cml/license/commercial.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

#include "cml/ipc/json.h"
#include "cml/license/license_diag_ids.h"
#include "cml/proc/proc.h"

#if !defined(CML_LICENSE_PUBLIC_KEYS)
#define CML_LICENSE_PUBLIC_KEYS ""
#endif
#if !defined(CML_RELEASE_DATE)
#define CML_RELEASE_DATE ""
#endif

namespace cml::license {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxFileBytes = 64 * 1024;
constexpr const char* kInstallAdvice = "run `cml_broker license install <key file>` with your licence key; no restart of the broker or your program is needed.";

fs::path path_from_utf8(const std::string& text) { return fs::path(std::u8string(text.begin(), text.end())); }

enum class ReadState { Missing, Unreadable, Ok };

ReadState read_text(const std::string& path, std::string* out) {
    std::error_code ec;
    const fs::path file = path_from_utf8(path);
    const fs::file_status status = fs::status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        return ReadState::Missing;
    }
    if (status.type() != fs::file_type::regular) {
        return ReadState::Unreadable;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return ReadState::Unreadable;
    }
    std::string text(kMaxFileBytes, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (in.bad()) {
        return ReadState::Unreadable;
    }
    text.resize(static_cast<std::size_t>(in.gcount()));
    *out = std::move(text);
    return ReadState::Ok;
}

// Temporary file and rename: a crash or a full disk never leaves half a licence. "" on success, else the reason.
std::string write_text(const std::string& path, const std::string& text) {
    std::error_code ec;
    const fs::path file = path_from_utf8(path);
    if (file.has_parent_path()) {
        fs::create_directories(file.parent_path(), ec);
        if (ec) {
            return ec.message();
        }
    }
    const fs::path temporary = path_from_utf8(path + ".tmp");
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out << text;
        out.flush();
        if (!out) {
            return "the file cannot be written";
        }
    }
    fs::rename(temporary, file, ec);
    if (ec) {
        const std::string why = ec.message();
        fs::remove(temporary, ec);
        return why;
    }
    return {};
}

std::string env(const char* name) {
#if defined(_WIN32)
    return proc::get_env(name).value_or(std::string());  // UTF-8, unlike getenv
#else
    const char* value = std::getenv(name);
    return value != nullptr ? value : "";
#endif
}

std::string user_directory() {
#if defined(_WIN32)
    const std::string base = env("APPDATA");
    return base.empty() ? std::string() : base + "\\Chameleon\\";
#else
    const std::string base = env("HOME");  // development hosts only
    return base.empty() ? std::string() : base + "/.config/chameleon/";
#endif
}

std::string days(int n) { return std::to_string(n) + (n == 1 ? " day" : " days"); }

Status refused(std::string message, std::string what_to_do) {
    Status status;
    status.verdict = Verdict::Refused;
    status.state = "refused";
    status.detail = message;
    status.diag = Diag::make(diag::kLicenseRefused, std::move(message), std::move(what_to_do));
    return status;
}

}  // namespace

CommercialProvider::CommercialProvider(CommercialOptions options) : options_(std::move(options)) {}

Status CommercialProvider::check(const Context&) const {
    const Day today = options_.today();
    std::vector<std::pair<std::string, std::string>> found;  // where, text
    std::optional<Status> first_refusal;
    if (!options_.inline_key.empty()) {
        found.emplace_back("CML_LICENSE_KEY", options_.inline_key);
    }
    for (const std::string& file : options_.files) {
        std::string text;
        switch (read_text(file, &text)) {
            case ReadState::Missing: break;
            case ReadState::Ok: found.emplace_back(file, std::move(text)); break;
            case ReadState::Unreadable:
                if (!first_refusal) {
                    first_refusal = refused("the licence file '" + file + "' exists but cannot be read", "Check the file's permissions; the next reload reads it again.");
                }
                break;
        }
    }
    for (const auto& [where, text] : found) {
        Result<License> license = parse_license(text, options_.keys);
        Status status = license ? judge(*license, today) : refused(license.error().message + " (" + where + ")", license.error().what_to_do);
        if (status.allowed()) {
            return status;
        }
        if (!first_refusal) {
            first_refusal = std::move(status);
        }
    }
    return first_refusal ? *first_refusal : trial(today);
}

Status CommercialProvider::judge(const License& license, Day today) const {
    if (license.updates_until && options_.released && *options_.released > *license.updates_until) {
        Status status = refused("the licence " + license.id + " of " + license.holder + " covers releases up to " + format_day(*license.updates_until) + "; this one is of " +
                                    format_day(*options_.released),
                                "Renew the licence's updates, or go back to a release it covers: it stays valid for those without an end.");
        status.id = license.id;
        status.holder = license.holder;
        status.plan = license.plan;
        return status;
    }
    Status status;
    status.state = "licensed";
    status.id = license.id;
    status.holder = license.holder;
    status.plan = license.plan;
    status.detail = "licensed to " + license.holder + ", " + license.id;
    if (!license.expires) {
        return status;
    }
    const int left = *license.expires - today;
    status.ends = format_day(*license.expires);
    status.days_left = left < 0 ? 0 : left;
    if (left < -kGraceDays) {
        Status over = refused("the licence " + license.id + " of " + license.holder + " expired on " + status.ends, std::string("Renew it, then: ") + kInstallAdvice);
        over.id = status.id;
        over.holder = status.holder;
        over.plan = status.plan;
        over.ends = status.ends;
        over.days_left = 0;
        return over;
    }
    if (left < 0) {
        status.state = "grace";
        const std::string message = "the licence " + license.id + " expired on " + status.ends + "; Chameleon keeps working for " + days(left + kGraceDays + 1) + " more";
        status.detail += "; " + message;
        status.notice = Diag::make(diag::kLicenseNotice, message, "Renew the licence before the grace period ends.");
    } else {
        status.detail += ", until " + status.ends;
        if (left <= kExpiryNoticeDays) {
            status.notice = Diag::make(diag::kLicenseNotice, "the licence " + license.id + " expires on " + status.ends + " (" + days(left) + " left)", "Renew the licence.");
        }
    }
    return status;
}

Status CommercialProvider::trial(Day today) const {
    const auto failed = [](const std::string& why) {
        Status status;
        status.verdict = Verdict::Failed;
        status.state = "unknown";
        status.detail = "the trial's start day cannot be kept: " + why;
        status.diag = Diag::make(diag::kLicenseCheckFailed, status.detail, "Check that the folder %APPDATA%\\Chameleon exists and is writable; the broker runs meanwhile.");
        return status;
    };
    if (options_.trial_file.empty()) {
        return failed("this user has no application data folder");
    }
    Day started = today;
    bool begun = false;
    std::string text;
    switch (read_text(options_.trial_file, &text)) {
        case ReadState::Unreadable: return failed("'" + options_.trial_file + "' cannot be read");
        case ReadState::Ok: {
            const Result<ipc::json::Value> value = ipc::json::parse(text);
            const std::optional<Day> day = value ? parse_day(value->get_string("started")) : std::nullopt;
            if (!day) {
                return refused("the trial's state file '" + options_.trial_file + "' was changed", std::string("Buy a licence, then: ") + kInstallAdvice);
            }
            started = *day;
            begun = true;
            break;
        }
        case ReadState::Missing: break;
    }
    if (!begun && options_.start_trial) {
        ipc::json::Value value = ipc::json::Value::object();
        value.set("started", ipc::json::Value::string(format_day(today)));
        const std::string why = write_text(options_.trial_file, ipc::json::serialize(value) + "\n");
        if (!why.empty()) {
            return failed(why);
        }
    }
    const Day last = started + kTrialDays - 1;
    if (today > last) {
        Status status = refused("the " + std::to_string(kTrialDays) + "-day trial ended on " + format_day(last), std::string("Buy a licence, then: ") + kInstallAdvice);
        status.ends = format_day(last);
        status.days_left = 0;
        return status;
    }
    Status status;
    status.state = "trial";
    status.plan = "trial";
    status.ends = format_day(last);
    status.days_left = last - today < kTrialDays ? last - today : kTrialDays - 1;
    status.detail = !begun && !options_.start_trial ? "no licence; a " + std::to_string(kTrialDays) + "-day trial starts with the first run of the broker"
                                                    : "trial until " + status.ends + " (" + days(status.days_left) + " left)";
    if (begun && status.days_left <= kExpiryNoticeDays / 2) {
        status.notice = Diag::make(diag::kLicenseNotice, "the trial ends on " + status.ends + " (" + days(status.days_left) + " left)", std::string("To keep using Chameleon, buy a licence, then: ") + kInstallAdvice);
    }
    return status;
}

std::string user_license_file() {
    const std::string directory = user_directory();
    return directory.empty() ? std::string() : directory + "license.key";
}

bool enforced() noexcept { return sizeof(CML_LICENSE_PUBLIC_KEYS) > 1; }

Result<CommercialOptions> default_options() {
    CommercialOptions options;
    Result<std::vector<PublicKey>> keys = parse_public_keys(CML_LICENSE_PUBLIC_KEYS);
    if (!keys) {
        return keys.error();
    }
    options.keys = std::move(*keys);
    const std::string_view released = CML_RELEASE_DATE;
    options.released = parse_day(released);
    if (!options.released && !released.empty()) {
        return Diag::make(diag::kLicenseCheckFailed, "the compiled-in release date '" + std::string(released) + "' is not YYYY-MM-DD",
                          "This build of Chameleon is broken: configure it with CML_RELEASE_DATE=YYYY-MM-DD.");
    }
    options.inline_key = env("CML_LICENSE_KEY");
    if (std::string file = env("CML_LICENSE_FILE"); !file.empty()) {
        options.files.push_back(std::move(file));
    }
    if (std::string file = user_license_file(); !file.empty()) {
        options.files.push_back(std::move(file));
        options.trial_file = user_directory() + "trial.json";
    }
#if defined(_WIN32)
    if (const std::string machine = env("PROGRAMDATA"); !machine.empty()) {
        options.files.push_back(machine + "\\Chameleon\\license.key");
    }
#endif
    return options;
}

Result<Status> install(const std::string& source, const CommercialOptions& options, const std::string& file_in) {
    const std::string file = file_in.empty() ? user_license_file() : file_in;
    if (file.empty()) {
        return Diag::make(diag::kLicenseStore, "this user has no application data folder for the licence", "Set APPDATA, or point CML_LICENSE_FILE at the key file instead.");
    }
    std::string text;
    if (source.rfind("CML1.", 0) == 0) {
        text = source;
    } else if (read_text(source, &text) != ReadState::Ok) {
        return Diag::make(diag::kLicenseKeyInvalid, "'" + source + "' is neither a licence key nor a file that can be read", "Give the path of the key file you received, or the key itself (it starts with CML1.).");
    }
    const Result<License> license = parse_license(text, options.keys);
    if (!license) {
        return license.error();
    }
    // Judge this key alone: another one that is installed already must not vouch for it.
    CommercialOptions only = options;
    only.inline_key = text;
    only.files.clear();
    Status status = CommercialProvider(std::move(only)).check(Context{});
    if (!status.allowed()) {
        return status.diag;
    }
    std::string clean;
    for (const char c : text) {
        if (static_cast<unsigned char>(c) > ' ' && static_cast<unsigned char>(c) < 0x7F) {
            clean.push_back(c);
        }
    }
    if (const std::string why = write_text(file, clean + "\n"); !why.empty()) {
        return Diag::make(diag::kLicenseStore, "cannot write the licence file '" + file + "': " + why, "Check that the folder is writable, or point CML_LICENSE_FILE at the key file instead.");
    }
    return status;
}

Result<bool> remove(const std::string& file_in) {
    const std::string file = file_in.empty() ? user_license_file() : file_in;
    if (file.empty()) {
        return false;
    }
    std::error_code ec;
    const bool removed = fs::remove(path_from_utf8(file), ec);
    if (ec) {
        return Diag::make(diag::kLicenseStore, "cannot remove the licence file '" + file + "': " + ec.message(), "Close programs that use the file, or delete it yourself.");
    }
    return removed;
}

}  // namespace cml::license
