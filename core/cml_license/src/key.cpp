#include "cml/license/key.h"

#include <chrono>
#include <cstdio>

#include "cml/ipc/json.h"
#include "cml/license/license_diag_ids.h"
#include "monocypher-ed25519.h"

namespace cml::license {
namespace {

constexpr std::string_view kPrefix = "CML1.";
constexpr std::size_t kMaxKeyText = 16 * 1024;  // a real key is about 400 characters

Diag invalid(const std::string& why) {
    return Diag::make(diag::kLicenseKeyInvalid, "this is not a valid Chameleon licence key: " + why,
                      "Copy the whole key from the mail or file you received (one line that starts with CML1.), or ask the vendor to send it again.");
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int base64url_digit(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

// RFC 4648 base64url without padding. Strict: the unused bits of the last character must be zero, so a key has one spelling.
std::optional<std::vector<std::uint8_t>> decode_base64url(std::string_view text) {
    if (text.size() % 4 == 1) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    out.reserve(text.size() * 3 / 4);
    std::uint32_t bits = 0;
    int count = 0;
    for (const char c : text) {
        const int v = base64url_digit(c);
        if (v < 0) {
            return std::nullopt;
        }
        bits = (bits << 6) | static_cast<std::uint32_t>(v);
        count += 6;
        if (count >= 8) {
            count -= 8;
            out.push_back(static_cast<std::uint8_t>((bits >> count) & 0xFFu));
        }
    }
    if ((bits & ((1u << count) - 1u)) != 0) {
        return std::nullopt;
    }
    return out;
}

}  // namespace

std::optional<Day> parse_day(std::string_view text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    int digits[8] = {};
    std::size_t n = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == 4 || i == 7) {
            continue;
        }
        if (text[i] < '0' || text[i] > '9') {
            return std::nullopt;
        }
        digits[n++] = text[i] - '0';
    }
    const int year = digits[0] * 1000 + digits[1] * 100 + digits[2] * 10 + digits[3];
    const auto month = static_cast<unsigned>(digits[4] * 10 + digits[5]);
    const auto day = static_cast<unsigned>(digits[6] * 10 + digits[7]);
    const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
    if (!date.ok()) {
        return std::nullopt;
    }
    return static_cast<Day>(std::chrono::sys_days{date}.time_since_epoch().count());
}

std::string format_day(Day day) {
    const std::chrono::year_month_day date{std::chrono::sys_days{std::chrono::days{day}}};
    char text[32];
    std::snprintf(text, sizeof text, "%04d-%02u-%02u", static_cast<int>(date.year()), static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()));
    return text;
}

Day current_day() {
    return static_cast<Day>(std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()).time_since_epoch().count());
}

Result<std::vector<PublicKey>> parse_public_keys(std::string_view text) {
    std::vector<PublicKey> keys;
    std::size_t at = 0;
    while (at <= text.size()) {
        std::size_t end = text.find_first_of(",;", at);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        std::string_view entry = text.substr(at, end - at);
        at = end + 1;
        while (!entry.empty() && entry.front() == ' ') entry.remove_prefix(1);
        while (!entry.empty() && entry.back() == ' ') entry.remove_suffix(1);
        if (entry.empty()) {
            continue;
        }
        PublicKey key{};
        bool good = entry.size() == key.size() * 2;
        for (std::size_t i = 0; good && i < key.size(); ++i) {
            const int high = hex_digit(entry[2 * i]);
            const int low = hex_digit(entry[2 * i + 1]);
            good = high >= 0 && low >= 0;
            if (good) {
                key[i] = static_cast<std::uint8_t>(high * 16 + low);
            }
        }
        if (!good) {
            return Diag::make(diag::kLicenseCheckFailed, "a compiled-in licence public key is not 64 hexadecimal digits",
                              "This build of Chameleon is broken: configure it with the public key that tools/licensing/license.mjs keygen printed.");
        }
        keys.push_back(key);
    }
    return keys;
}

Result<License> parse_license(std::string_view raw, const std::vector<PublicKey>& keys) {
    if (raw.size() > kMaxKeyText) {
        return invalid("it is far too long");
    }
    std::string text;
    text.reserve(raw.size());
    for (const char c : raw) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            text.push_back(c);
        }
    }
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) {
        text.erase(0, 3);  // the byte order mark Notepad writes
    }
    if (std::string_view(text).substr(0, kPrefix.size()) != kPrefix) {
        return invalid(text.empty() ? "it is empty" : "it does not start with CML1.");
    }
    const std::size_t dot = text.rfind('.');
    if (dot < kPrefix.size()) {
        return invalid("its end is missing");
    }
    const std::string_view signed_part = std::string_view(text).substr(0, dot);
    const std::optional<std::vector<std::uint8_t>> payload = decode_base64url(signed_part.substr(kPrefix.size()));
    const std::optional<std::vector<std::uint8_t>> signature = decode_base64url(std::string_view(text).substr(dot + 1));
    if (!payload || !signature || signature->size() != 64) {
        return invalid("part of it is missing or was changed");
    }
    bool genuine = false;
    for (const PublicKey& key : keys) {
        genuine = genuine || crypto_ed25519_check(signature->data(), key.data(), reinterpret_cast<const std::uint8_t*>(signed_part.data()), signed_part.size()) == 0;
    }
    if (!genuine) {
        return invalid("its signature does not match (it was changed, or it is not for this product)");
    }

    // Signed by the vendor from here on: a problem below is a mistake in the vendor's tool, not a forged key.
    const Result<ipc::json::Value> parsed = ipc::json::parse(std::string_view(reinterpret_cast<const char*>(payload->data()), payload->size()));
    if (!parsed || !parsed->is_object()) {
        return invalid("its content cannot be read");
    }
    License license;
    license.id = parsed->get_string("id");
    license.holder = parsed->get_string("holder");
    license.plan = parsed->get_string("plan");
    license.seats = parsed->get_integer("seats", 1);
    if (license.id.empty() || license.holder.empty() || license.seats < 1) {
        return invalid("its content is incomplete");
    }
    const std::optional<Day> issued = parse_day(parsed->get_string("issued"));
    if (!issued) {
        return invalid("its issue date cannot be read");
    }
    license.issued = *issued;
    // A date that is present but unreadable must not read as "never ends".
    for (const auto& [name, target] : {std::pair{"expires", &license.expires}, std::pair{"updates_until", &license.updates_until}}) {
        const ipc::json::Value* member = parsed->find(name);
        if (member == nullptr || member->is_null()) {
            continue;
        }
        *target = parse_day(member->as_string());
        if (!target->has_value()) {
            return invalid(std::string("its date '") + name + "' cannot be read");
        }
    }
    return license;
}

}  // namespace cml::license
