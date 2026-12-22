#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cml/util/result.h"

// Offline licence keys (ADR-0050). A key is one line of text the vendor issues with tools/licensing/license.mjs:
//
//   CML1.<base64url(payload)>.<base64url(signature)>
//
// payload    a JSON object, UTF-8: {"id","holder","plan","seats","issued","expires"?,"updates_until"?}; dates are YYYY-MM-DD.
//            Members this version does not know are ignored, so that a later vendor tool can add some.
// signature  Ed25519 over the ASCII bytes of "CML1.<base64url(payload)>", with the vendor's private key. The broker holds only
//            the public key(s) (CMake cache variable CML_LICENSE_PUBLIC_KEYS); nothing in the product can issue a key.
//
// White space anywhere in the text is ignored: mail programs wrap long lines.
namespace cml::license {

using PublicKey = std::array<std::uint8_t, 32>;

// Days since 1970-01-01 (UTC). Licences are dated by the day; nothing here needs a finer clock.
using Day = std::int32_t;

std::optional<Day> parse_day(std::string_view yyyy_mm_dd);  // strict: ten characters, a day that exists
std::string format_day(Day day);
Day current_day();

struct License {
    std::string id;      // the vendor's reference ("C-1042"); shown to the user and quoted in support mails
    std::string holder;  // who the licence is for
    std::string plan;    // free text: "individual", "team", "trial"
    std::int64_t seats = 1;
    Day issued = 0;
    std::optional<Day> expires;        // a subscription: the last day it is valid
    std::optional<Day> updates_until;  // a perpetual licence: covers every release made up to this day
};

// Hex text of one or several public keys, separated by ',' or ';' (a second key lets the vendor rotate). An entry that is not
// 64 hex digits fails the whole list: a build with a mistyped key must not ship.
Result<std::vector<PublicKey>> parse_public_keys(std::string_view text);

// Checks the signature against every key in turn, then reads the payload. CML5988 for anything that is not a key issued with
// one of `keys`.
Result<License> parse_license(std::string_view text, const std::vector<PublicKey>& keys);

}  // namespace cml::license
