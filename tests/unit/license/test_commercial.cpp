// ADR-0050: offline licence keys and the trial.
#include <filesystem>
#include <fstream>
#include <string>

#include "cml/license/commercial.h"
#include "cml/license/license_diag_ids.h"
#include "doctest.h"

using namespace cml::license;
namespace fs = std::filesystem;

namespace {

// Made by tools/licensing/license.mjs (Node's OpenSSL) with a key pair that was thrown away: a second implementation of the
// format and of Ed25519.
//   T-1 "Ex\u00e4mple Ltd", team, 5 seats, issued 2027-01-01, --expires 2027-12-31
//   T-2 "Example Ltd", individual, issued 2027-01-01, --updates-until 2027-06-30
constexpr const char* kPublic = "78b7242ae58e408892690dcdd7065baaac2297043c37f12d982ee0e50d70756e";
const std::string kSubscription =
    "CML1.eyJpZCI6IlQtMSIsImhvbGRlciI6IkV4w6RtcGxlIEx0ZCIsInBsYW4iOiJ0ZWFtIiwic2VhdHMiOjUsImlzc3VlZCI6IjIwMjctMDEtMDEiLCJleHBpcmVzIjoiMjAyNy0xMi0zMSJ9.KYGMwMTuq3JbdAdt0xTm82j5dqB4LhMDFaznnqxTSSuQUazYp1-_BM0pkoHSvbumxyi4PShKfdBh4xyuYGiqBA";
const std::string kPerpetual =
    "CML1.eyJpZCI6IlQtMiIsImhvbGRlciI6IkV4YW1wbGUgTHRkIiwicGxhbiI6ImluZGl2aWR1YWwiLCJzZWF0cyI6MSwiaXNzdWVkIjoiMjAyNy0wMS0wMSIsInVwZGF0ZXNfdW50aWwiOiIyMDI3LTA2LTMwIn0.fcxqVOUjW4ZKkfBfl2UpoS_4-_L3rH_Zpnj112LiYc27zd0AVXcVCEO-iWEb8Z6BWqY2g78ZGlPzDuxkEnrqDQ";

Day day(const char* text) {
    const std::optional<Day> d = parse_day(text);
    REQUIRE(d.has_value());
    return *d;
}

struct Fixture {
    fs::path dir;
    CommercialOptions options;
    Day now = day("2027-03-01");

    Fixture() {
        static int n = 0;
        dir = fs::temp_directory_path() / ("cml_license_" + std::to_string(current_day()) + "_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)) + "_" + std::to_string(n++));
        fs::remove_all(dir);
        fs::create_directories(dir);
        options.keys = *parse_public_keys(kPublic);
        options.released = day("2027-02-01");
        options.files = {(dir / "user.key").string(), (dir / "machine.key").string()};
        options.trial_file = (dir / "state" / "trial.json").string();
        options.today = [this] { return now; };
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    void write(const char* name, const std::string& text) const { std::ofstream(dir / name, std::ios::binary) << text; }
    Status check() const { return CommercialProvider(options).check(Context{}); }
};

}  // namespace

TEST_CASE("licence days are strict calendar days") {
    CHECK(parse_day("1970-01-01") == 0);
    CHECK(parse_day("2028-02-29").has_value());
    CHECK(format_day(day("2028-02-29")) == "2028-02-29");
    for (const char* bad : {"2027-02-29", "2027-13-01", "2027-00-10", "2027-1-01", "2027/01/01", "2027-01-01 ", "", "20a7-01-01"}) {
        CAPTURE(bad);
        CHECK_FALSE(parse_day(bad).has_value());
    }
}

TEST_CASE("public keys: a list, and nothing but whole keys") {
    CHECK(parse_public_keys("")->empty());
    CHECK(parse_public_keys(std::string(kPublic) + ", " + kPublic)->size() == 2);
    CHECK_FALSE(parse_public_keys(std::string(kPublic).substr(1)).has_value());
    CHECK_FALSE(parse_public_keys("zz" + std::string(kPublic).substr(2)).has_value());
}

TEST_CASE("a key of the vendor's tool is read, also when a mail program wrapped it") {
    const std::vector<PublicKey> keys = *parse_public_keys(kPublic);
    std::string wrapped = "\xEF\xBB\xBF";
    for (std::size_t i = 0; i < kSubscription.size(); ++i) {
        wrapped += kSubscription[i];
        if (i % 60 == 59) wrapped += "\r\n ";
    }
    for (const std::string& text : {kSubscription, wrapped}) {
        const cml::Result<License> r = parse_license(text, keys);
        REQUIRE_MESSAGE(r.has_value(), r.error().format());
        CHECK(r->id == "T-1");
        CHECK(r->holder == "Ex\xC3\xA4mple Ltd");
        CHECK(r->plan == "team");
        CHECK(r->seats == 5);
        CHECK(r->expires == day("2027-12-31"));
        CHECK_FALSE(r->updates_until.has_value());
    }
}

TEST_CASE("a changed, cut or foreign key is refused") {
    const std::vector<PublicKey> keys = *parse_public_keys(kPublic);
    // Every character counts: no change of one character may pass.
    for (std::size_t i = 0; i < kPerpetual.size(); ++i) {
        std::string changed = kPerpetual;
        changed[i] = changed[i] == 'A' ? 'B' : 'A';
        CAPTURE(i);
        const cml::Result<License> r = parse_license(changed, keys);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == diag::kLicenseKeyInvalid);
    }
    for (const std::size_t n : {std::size_t{0}, std::size_t{4}, std::size_t{5}, std::size_t{40}, kPerpetual.size() - 1}) {
        CHECK_FALSE(parse_license(kPerpetual.substr(0, n), keys).has_value());
    }
    // The payload of one key with the signature of another.
    CHECK_FALSE(parse_license(kSubscription.substr(0, kSubscription.rfind('.')) + kPerpetual.substr(kPerpetual.rfind('.')), keys).has_value());
    CHECK_FALSE(parse_license(kPerpetual, {}).has_value());
    PublicKey other = keys[0];
    other[0] ^= 1;
    CHECK_FALSE(parse_license(kPerpetual, {other}).has_value());
    CHECK(parse_license(kPerpetual, {other, keys[0]}).has_value());  // key rotation
    CHECK_FALSE(parse_license(std::string(1 << 20, 'A'), keys).has_value());
}

TEST_CASE_FIXTURE(Fixture, "a subscription: notice, grace, end") {
    write("user.key", kSubscription);
    Status s = check();
    CHECK(s.allowed());
    CHECK(s.state == "licensed");
    CHECK(s.ends == "2027-12-31");
    CHECK_FALSE(s.notice.valid());
    CHECK_FALSE(fs::exists(options.trial_file));  // a customer's trial never starts

    now = day("2027-12-17");
    s = check();
    CHECK(s.state == "licensed");
    CHECK(s.days_left == 14);
    CHECK(s.notice.code == diag::kLicenseNotice);

    now = day("2027-12-31");  // the last day is a full day
    CHECK(check().state == "licensed");
    now = day("2028-01-01");
    s = check();
    CHECK(s.allowed());
    CHECK(s.state == "grace");
    CHECK(s.notice.message.find("14 days more") != std::string::npos);
    now = day("2028-01-14");
    CHECK(check().notice.message.find("1 day more") != std::string::npos);
    now = day("2028-01-15");
    s = check();
    CHECK(s.verdict == Verdict::Refused);
    CHECK(s.diag.code == diag::kLicenseRefused);
    CHECK(s.diag.message.find("expired on 2027-12-31") != std::string::npos);
    CHECK_FALSE(fs::exists(options.trial_file));  // an ended licence is no way into a trial
}

TEST_CASE_FIXTURE(Fixture, "a perpetual licence covers the releases of its period for ever") {
    write("user.key", kPerpetual);
    now = day("2050-01-01");
    CHECK(check().state == "licensed");
    CHECK(check().days_left == -1);
    options.released = day("2027-06-30");
    CHECK(check().allowed());
    options.released = day("2027-07-01");
    const Status s = check();
    CHECK(s.verdict == Verdict::Refused);
    CHECK(s.diag.message.find("covers releases up to 2027-06-30") != std::string::npos);
}

TEST_CASE_FIXTURE(Fixture, "of several keys, one that allows wins") {
    now = day("2029-01-01");  // the subscription is over, the perpetual licence is not
    write("user.key", kSubscription);
    CHECK_FALSE(check().allowed());
    write("machine.key", kPerpetual);
    CHECK(check().id == "T-2");
    options.inline_key = "CML1.garbage.garbage";
    CHECK(check().id == "T-2");
    fs::remove(dir / "machine.key");
    CHECK(check().diag.message.find("(CML_LICENSE_KEY)") != std::string::npos);  // it names where the bad key is
}

TEST_CASE_FIXTURE(Fixture, "a licence file that cannot be read refuses, and says so") {
    fs::create_directory(dir / "user.key");
    const Status s = check();
    CHECK(s.verdict == Verdict::Refused);
    CHECK(s.diag.message.find("cannot be read") != std::string::npos);
    write("machine.key", kPerpetual);
    CHECK(check().allowed());
}

TEST_CASE_FIXTURE(Fixture, "the trial: 30 days from the first run") {
    options.start_trial = false;
    CHECK(check().state == "trial");
    CHECK_FALSE(fs::exists(options.trial_file));  // looking does not start it
    options.start_trial = true;
    CHECK(check().allowed());
    CHECK(fs::exists(options.trial_file));
    CHECK(check().ends == "2027-03-30");
    CHECK_FALSE(check().notice.valid());
    now = day("2027-03-30");
    CHECK(check().allowed());
    CHECK(check().notice.valid());
    now = day("2027-03-31");
    CHECK(check().verdict == Verdict::Refused);
    CHECK(check().diag.message.find("trial ended on 2027-03-30") != std::string::npos);
    write("user.key", kPerpetual);  // buying ends the matter
    CHECK(check().state == "licensed");
}

TEST_CASE_FIXTURE(Fixture, "a trial that cannot be recorded, or was tampered with") {
    write("state", "a file where the folder should be");
    Status s = check();
    CHECK(s.verdict == Verdict::Failed);  // the broker runs all the same
    CHECK(s.diag.code == diag::kLicenseCheckFailed);
    fs::remove(dir / "state");
    CHECK(check().allowed());
    write("state/trial.json", "{\"started\":\"soon\"}");
    CHECK(check().verdict == Verdict::Refused);
    write("state/trial.json", "{\"started\":\"2030-01-01\"}");  // the clock was set back: no more than a full trial
    CHECK(check().days_left == kTrialDays - 1);
}

TEST_CASE_FIXTURE(Fixture, "install: only a key that works is stored; remove") {
    const std::string target = (dir / "new" / "license.key").string();
    write("sent.txt", "\r\n" + kSubscription.substr(0, 70) + "\r\n" + kSubscription.substr(70) + "\r\n");
    cml::Result<Status> r = install((dir / "sent.txt").string(), options, target);
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    CHECK(r->id == "T-1");
    std::string stored;
    std::getline(std::ifstream(target) >> std::ws, stored);
    CHECK(stored == kSubscription);

    CHECK_FALSE(install(kSubscription.substr(0, 100), options, target).has_value());
    CHECK_FALSE(install((dir / "no such file").string(), options, target).has_value());
    options.files = {target};
    now = day("2029-01-01");
    CHECK_FALSE(install(kSubscription, options, target).has_value());  // expired
    CHECK(install(kPerpetual, options, target).has_value());
    CHECK(check().id == "T-2");
    CHECK(*cml::license::remove(target));
    CHECK_FALSE(*cml::license::remove(target));
}
