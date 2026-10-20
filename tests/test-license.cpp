// Conformance + behaviour tests for the license subsystem (src/license) as
// built into provision-server: the interop core against the golden vectors
// (byte-identical JCS round-trip, Ed25519 verify), the request counter, the
// activation client with a mocked transport, and the LicenseLib facade in
// trial mode — the "N requests, then activation" flow the trial image ships.
//
// The vectors directory is passed by CMake (LICENSE_VECTORS_DIR); the golden
// .lic files are valid between 2026-06-01 and 2026-07-01, so every check pins
// "now" inside that window instead of trusting the wall clock.

#include "license/Activation.h"
#include "license/Base64Url.h"
#include "license/DurableWrite.h"
#include "license/Fingerprint.h"
#include "license/Jcs.h"
#include "license/Keyring.h"
#include "license/License.h"
#include "license/LicenseLib.h"
#include "license/RequestCounter.h"
#include "license/Sha256.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace visio::license;
using namespace std::chrono_literals;

static int n_failed = 0;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            n_failed++; \
        } \
    } while (0)

static fs::path vectors_dir() {
#ifdef LICENSE_VECTORS_DIR
    return fs::path{LICENSE_VECTORS_DIR};
#else
    return fs::path{"src/license/docs/vectors"};
#endif
}

static std::string slurp(const fs::path & p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    return oss.str();
}

static std::chrono::system_clock::time_point utc(int year, int month, int day) {
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon  = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = 12;
#if defined(_WIN32)
    return std::chrono::system_clock::from_time_t(_mkgmtime(&tm));
#else
    return std::chrono::system_clock::from_time_t(timegm(&tm));
#endif
}

// inside both golden .lic windows (issuedAt 2026-06-01, expiresAt 2026-07-01)
static std::chrono::system_clock::time_point t_inside() {
    return utc(2026, 6, 15);
}

static void set_env(const char * key, const char * value) {
#if defined(_WIN32)
    _putenv_s(key, value);
#else
    setenv(key, value, 1);
#endif
}

static Keyring test_keyring() {
    Keyring kr;
    const auto doc = slurp(vectors_dir() / "keyring.json");
    CHECK(!doc.empty());
    CHECK(kr.load_json(doc));
    CHECK(kr.size() == 1);
    return kr;
}

static std::string trim_right(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
        s.pop_back();
    }
    return s;
}

static fs::path make_sandbox(const char * name) {
    const auto root = fs::temp_directory_path() / (std::string("provision-license-test-") + name);
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    return root;
}

static int64_t unix_of(std::chrono::system_clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::seconds>(tp.time_since_epoch()).count();
}

static nlohmann::json read_json(const fs::path & p) {
    try {
        return nlohmann::json::parse(slurp(p));
    } catch (...) {
        return {};
    }
}

static void write_bytes(const fs::path & p, const std::string & bytes) {
    std::ofstream(p, std::ios::binary | std::ios::trunc) << bytes;
}

// ---------------------------------------------------------------------------
// interop core
// ---------------------------------------------------------------------------

static void test_base64url() {
    struct C { std::string in; std::vector<uint8_t> out; };
    const std::vector<C> cases = {
        {"",       {}},
        {"Zg",     {0x66}},
        {"Zm8",    {0x66, 0x6F}},
        {"Zm9v",   {0x66, 0x6F, 0x6F}},
        {"Zm9vYg", {0x66, 0x6F, 0x6F, 0x62}},
        {"_w",     {0xFF}},
        {"-w",     {0xFB}},
    };
    for (const auto & c : cases) {
        const auto r = base64url_decode(c.in);
        CHECK(r.has_value());
        CHECK(r.has_value() && *r == c.out);
    }
    CHECK(!base64url_decode("A").has_value());
    CHECK(!base64url_decode("AB!D").has_value());
    CHECK(!base64url_decode("A+B/").has_value());
}

static void test_sha256() {
    // FIPS 180-4 B.1: SHA-256("abc")
    const auto h = sha256(std::string_view{"abc"});
    const std::array<uint8_t, 32> expected = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
    CHECK(h == expected);
}

static void test_jcs_golden_roundtrip() {
    for (const char * name : {"online.payload.json", "offline.payload.json"}) {
        const auto raw = slurp(vectors_dir() / "golden" / name);
        CHECK(!raw.empty());
        const auto canon = jcs_canonicalize(nlohmann::json::parse(raw));
        CHECK(canon == trim_right(raw));
    }
}

static void test_verify_golden() {
    const auto kr = test_keyring();

    const auto online = slurp(vectors_dir() / "golden" / "online.lic");
    CHECK(!online.empty());
    auto d = verify_license_blob(online, kr, t_inside());
    CHECK(d.ok);
    CHECK(d.lic.has_value());
    if (d.lic) {
        CHECK(d.lic->product == "OCR");
        CHECK(d.lic->kid == "k3");
        CHECK(d.lic->fingerprint.has_value());
        CHECK(d.lic->limits.request_limit.has_value() && *d.lic->limits.request_limit == 100000);
    }

    const auto offline = slurp(vectors_dir() / "golden" / "offline.lic");
    d = verify_license_blob(offline, kr, t_inside());
    CHECK(d.ok);
    CHECK(d.lic.has_value() && !d.lic->fingerprint.has_value());

    // tampered signature
    {
        auto j = nlohmann::json::parse(online);
        std::string sig = j["signature"].get<std::string>();
        sig[0] = (sig[0] == 'A') ? 'B' : 'A';
        j["signature"] = sig;
        d = verify_license_blob(j.dump(), kr, t_inside());
        CHECK(!d.ok);
        CHECK(d.reason == LicenseReason::BadSignature);
    }
    // tampered payload: "more requests than paid for"
    {
        auto j = nlohmann::json::parse(online);
        j["limits"]["requestLimit"] = 999999;
        d = verify_license_blob(j.dump(), kr, t_inside());
        CHECK(!d.ok);
        CHECK(d.reason == LicenseReason::BadSignature);
    }
    // expired / not yet valid
    d = verify_license_blob(online, kr, utc(2027, 1, 1));
    CHECK(!d.ok && d.reason == LicenseReason::Expired);
    d = verify_license_blob(online, kr, utc(2025, 1, 1));
    CHECK(!d.ok && d.reason == LicenseReason::NotYetValid);
    // unknown kid (empty keyring)
    d = verify_license_blob(online, Keyring{}, t_inside());
    CHECK(!d.ok && d.reason == LicenseReason::UnknownKid);
    // garbage
    d = verify_license_blob("{not json", kr, t_inside());
    CHECK(!d.ok && d.reason == LicenseReason::BadJson);
}

static void test_fingerprint() {
    FingerprintSources s;
    s.cpu_id    = "cpu-1";
    s.hostname  = "host-1";
    s.client_id = "22222222-2222-2222-2222-222222222222";
    s.product   = "LLM";
    const auto a = Fingerprint::from_sources(s).hex();
    const auto b = Fingerprint::from_sources(s).hex();
    CHECK(a == b);
    CHECK(a.size() == 64);
    s.hostname = "host-2";
    CHECK(Fingerprint::from_sources(s).hex() != a);
}

// ---------------------------------------------------------------------------
// request counter
// ---------------------------------------------------------------------------

static void test_request_counter() {
    const auto root = make_sandbox("counter");
    const auto path = root / "counter.dat";
    const std::string lic_hash(64, 'a');
    const auto now = t_inside();

    {
        RequestCounter c(path, lic_hash, 3, /*hard_limit*/ true);
        CHECK(c.load(now) == CounterLoad::FreshState);
        CHECK(c.consume(now));
        CHECK(c.consume(now + 1s));
        CHECK(c.consume(now + 2s));
        CHECK(!c.consume(now + 3s));
        CHECK(c.snapshot().used == 3);
    }
    // persisted across instances
    {
        RequestCounter c(path, lic_hash, 3, true);
        CHECK(c.load(now + 4s) == CounterLoad::Ok);
        CHECK(c.snapshot().used == 3);
        CHECK(!c.consume(now + 5s));
    }
    // bound to another licence -> fail closed
    {
        RequestCounter c(path, std::string(64, 'b'), 3, true);
        CHECK(c.load(now + 6s) == CounterLoad::LicHashMismatch);
        CHECK(!c.consume(now + 7s));
    }
    // clock rollback -> fail closed
    {
        RequestCounter c(path, lic_hash, 3, true);
        CHECK(c.load(now - 1h) == CounterLoad::Rollback);
    }
    // hand-edited file -> tampered
    {
        auto bytes = slurp(path);
        CHECK(!bytes.empty());
        const auto pos = bytes.find("\"used\"");
        if (pos != std::string::npos) {
            bytes[pos + 7] = (bytes[pos + 7] == '0') ? '1' : '0';
        } else {
            bytes[0] ^= 0x01;
        }
        std::ofstream(path, std::ios::binary) << bytes;
        RequestCounter c(path, lic_hash, 3, true);
        CHECK(c.load(now + 8s) == CounterLoad::Tampered);
        CHECK(!c.consume(now + 9s));
    }
    // unlimited never blocks
    {
        RequestCounter c(root / "unlimited.dat", lic_hash, 0);
        CHECK(c.load(now) == CounterLoad::FreshState);
        for (int i = 0; i < 1000; ++i) {
            CHECK(c.consume(now + std::chrono::seconds(i)));
        }
    }
    // batches: consume(n) is all-or-nothing, refund gives slots back
    {
        RequestCounter c(root / "batch.dat", lic_hash, 5, true);
        CHECK(c.load(now) == CounterLoad::FreshState);
        CHECK(c.consume(now, 3));
        CHECK(c.snapshot().used == 3);
        CHECK(!c.consume(now + 1s, 3));           // 3 + 3 > 5: refused whole
        CHECK(c.snapshot().used == 3);
        CHECK(c.refund(now + 2s, 2));
        CHECK(c.snapshot().used == 1);
        CHECK(c.consume(now + 3s, 4));            // exactly fits
        CHECK(c.snapshot().used == 5);
        CHECK(!c.consume(now + 4s));
        CHECK(c.refund(now + 5s, 100));           // never below 0
        CHECK(c.snapshot().used == 0);
        RequestCounter again(root / "batch.dat", lic_hash, 5, true);
        CHECK(again.load(now + 6s) == CounterLoad::Ok);
        CHECK(again.snapshot().used == 0);
    }
    // licensed (rolling) window: refresh() resets the budget after 30 days
    // without a consume, and a refund after the rollover is not re-credited
    {
        RequestCounter c(root / "window.dat", lic_hash, 2, /*hard_limit*/ false);
        CHECK(c.load(now) == CounterLoad::FreshState);
        CHECK(c.reset(now));
        CHECK(c.consume(now + 1s, 2));
        CHECK(!c.consume(now + 2s));
        CHECK(!c.refresh(now + 3s));               // still inside the window
        CHECK(c.snapshot().used == 2);
        const auto later = now + std::chrono::seconds(kCounterWindowSeconds + 60);
        CHECK(c.refresh(later));
        CHECK(c.snapshot().used == 0);
        CHECK(c.snapshot().window_start_unix ==
              std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count() + kCounterWindowSeconds);
        CHECK(c.consume(later + 1s));
        CHECK(c.snapshot().used == 1);
        CHECK(c.refund(later + std::chrono::seconds(kCounterWindowSeconds), 1)); // rolled over: nothing to give back
        CHECK(c.snapshot().used == 0);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// durable writes: a full disk never leaves a short counter / ledger / .lic in place
// ---------------------------------------------------------------------------

static size_t count_temp_files(const fs::path & dir) {
    size_t n = 0;
    std::error_code ec;
    for (const auto & e : fs::directory_iterator(dir, ec)) {
        if (e.path().filename().string().find(".tmp") != std::string::npos) {
            n++;
        }
    }
    return n;
}

static void test_counter_full_disk() {
    const auto root = make_sandbox("counter-full-disk");
    const auto path = root / "counter.dat";
    const auto ledger = fs::path(path.string() + ".ledger");
    const std::string lic_hash(64, 'c');
    const auto now = t_inside();

    {
        RequestCounter c(path, lic_hash, 10, /*hard_limit*/ true);
        CHECK(c.load(now) == CounterLoad::FreshState);
        CHECK(c.consume(now));
        const std::string before = slurp(path);
        CHECK(!before.empty());
        // the write stops after `cut` bytes, as on a full disk: refused, nothing charged, the file untouched
        for (size_t cut : { (size_t) 0, (size_t) 1, (size_t) 7, before.size() - 1 }) {
            durable_write_test_fail(0, 1, cut);
            CHECK(!c.consume(now + 1s));
            CHECK(c.snapshot().used == 1);
            CHECK(slurp(path) == before);
        }
        durable_write_test_fail(0, 0, 0);
        CHECK(count_temp_files(root) == 0); // no temp file is left behind
    }
    // the next start reads a valid counter: never "tampered" because the disk was full
    {
        RequestCounter c(path, lic_hash, 10, true);
        CHECK(c.load(now + 2s) == CounterLoad::Ok);
        CHECK(c.snapshot().used == 1);
        CHECK(c.consume(now + 3s));
        CHECK(c.snapshot().used == 2);
    }
    // the ledger write fails after a good counter write: the counter counts, the previous ledger stays valid
    {
        RequestCounter c(path, lic_hash, 10, true);
        CHECK(c.load(now + 4s) == CounterLoad::Ok);
        const std::string ledger_before = slurp(ledger);
        CHECK(!ledger_before.empty());
        durable_write_test_fail(1, 1, 3);
        CHECK(c.consume(now + 5s));
        CHECK(c.snapshot().used == 3);
        CHECK(slurp(ledger) == ledger_before);
        durable_write_test_fail(0, 0, 0);
        CHECK(count_temp_files(root) == 0);
    }
    {
        // the ledger that stayed is still verified and used: counter.dat lost, the licence keeps its tally of 2
        std::error_code ec;
        fs::remove(path, ec);
        RequestCounter c(path, lic_hash, 10, true);
        CHECK(c.load(now + 6s) == CounterLoad::FreshState);
        CHECK(c.restore_from_ledger(now + 6s));
        CHECK(c.snapshot().used == 2);
    }
    // reset() (activation) on a full disk: refused, the previous counter stays
    {
        RequestCounter c(path, lic_hash, 10, true);
        CHECK(c.load(now + 7s) == CounterLoad::Ok);
        const std::string before = slurp(path);
        durable_write_test_fail(0, 1, 4);
        CHECK(!c.reset(now + 8s));
        CHECK(slurp(path) == before);
        durable_write_test_fail(0, 0, 0);
    }
    // the installed .lic: a full disk keeps the previous one
    {
        const auto lic = root / "license.lic";
        CHECK(ActivationClient::save_lic_atomic(lic, "{\"a\":1}"));
        durable_write_test_fail(0, 1, 2);
        CHECK(!ActivationClient::save_lic_atomic(lic, "{\"a\":2,\"b\":3}"));
        CHECK(slurp(lic) == "{\"a\":1}");
        durable_write_test_fail(0, 0, 0);
        CHECK(ActivationClient::save_lic_atomic(lic, "{\"a\":2}"));
        CHECK(slurp(lic) == "{\"a\":2}");
        CHECK(count_temp_files(root) == 0);
    }
    // the primitives themselves: a short write is reported and nothing is renamed
    {
        const auto target = root / "plain.txt";
        const auto tmp    = root / "plain.txt.tmp";
        CHECK(durable_write_file(tmp, "hello") && durable_replace(tmp, target));
        CHECK(slurp(target) == "hello");
        durable_write_test_fail(0, 1, 3);
        CHECK(!durable_write_file(tmp, "goodbye"));
        CHECK(!fs::exists(tmp));
        CHECK(slurp(target) == "hello");
        durable_write_test_fail(0, 0, 0);
        // a rename that fails (ENOSPC on a full btrfs, a quota, EIO) keeps the previous file: it is never
        // removed before the new one is in place
        CHECK(durable_write_file(tmp, "goodbye"));
        durable_replace_test_fail(1);
        CHECK(!durable_replace(tmp, target));
        CHECK(!fs::exists(tmp));
        CHECK(slurp(target) == "hello");
        durable_replace_test_fail(0);
    }
    // the same through the counter and the .lic: a failed rename refuses the write, the previous file stays
    {
        RequestCounter c(path, lic_hash, 10, true);
        CHECK(c.load(now + 9s) == CounterLoad::Ok);
        const std::string before = slurp(path);
        const int64_t used = c.snapshot().used;
        durable_replace_test_fail(1);
        CHECK(!c.consume(now + 10s));
        CHECK(c.snapshot().used == used);
        CHECK(slurp(path) == before);
        durable_replace_test_fail(0);
        CHECK(count_temp_files(root) == 0);

        const auto lic = root / "license.lic";
        const std::string lic_before = slurp(lic);
        durable_replace_test_fail(1);
        CHECK(!ActivationClient::save_lic_atomic(lic, "{\"a\":3}"));
        CHECK(slurp(lic) == lic_before);
        durable_replace_test_fail(0);
        CHECK(count_temp_files(root) == 0);
    }
    // the next start still reads the counter: a failed rename never reset it
    {
        RequestCounter c(path, lic_hash, 10, true);
        CHECK(c.load(now + 11s) == CounterLoad::Ok);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// counter: renewal by issue date, clock rollback that lifts, write failures
// ---------------------------------------------------------------------------

static void test_counter_renewal() {
    const auto root = make_sandbox("counter-renewal");
    const auto path = root / "counter.dat";
    const auto now = t_inside();
    const std::string lic_a(64, 'a');
    const std::string lic_b(64, 'b');
    const std::string trial(64, 't');
    const int64_t issued_a = unix_of(utc(2026, 5, 1));
    const int64_t issued_b = unix_of(utc(2026, 6, 1));

    // a licensed counter records the issue date of its .lic
    {
        RequestCounter c(path, lic_a, 10, false, issued_a);
        CHECK(c.load(now) == CounterLoad::FreshState);
        CHECK(c.reset(now));
        CHECK(c.consume(now + 1s, 3));
        const auto j = read_json(path);
        CHECK(j.contains("lic_issued_unix") && j["lic_issued_unix"] == issued_a);
    }
    // a newer .lic is a renewal of it; the same date, an older one or a trial over it is not
    {
        RequestCounter newer(path, lic_b, 10, false, issued_b);
        CHECK(newer.load(now + 2s) == CounterLoad::LicHashMismatch);
        CHECK(newer.mismatch_is_renewal());
        RequestCounter same(path, lic_b, 10, false, issued_a);
        CHECK(same.load(now + 2s) == CounterLoad::LicHashMismatch);
        CHECK(!same.mismatch_is_renewal());
        RequestCounter older(path, lic_b, 10, false, issued_a - 86400);
        CHECK(older.load(now + 2s) == CounterLoad::LicHashMismatch);
        CHECK(!older.mismatch_is_renewal());
        RequestCounter tr(path, trial, 10, true);
        CHECK(tr.load(now + 2s) == CounterLoad::LicHashMismatch);
        CHECK(!tr.mismatch_is_renewal());
        RequestCounter own(path, lic_a, 10, false, issued_a);
        CHECK(own.load(now + 2s) == CounterLoad::Ok);
        CHECK(!own.mismatch_is_renewal());
        CHECK(own.snapshot().used == 3);
    }
    // the trial counter keeps the five-field format older builds verify, and any .lic renews it
    {
        const auto tpath = root / "trial.dat";
        RequestCounter tr(tpath, trial, 5, true);
        CHECK(tr.load(now) == CounterLoad::FreshState);
        CHECK(tr.consume(now));
        CHECK(!read_json(tpath).contains("lic_issued_unix"));
        RequestCounter lic(tpath, lic_a, 10, false, issued_a);
        CHECK(lic.load(now + 1s) == CounterLoad::LicHashMismatch);
        CHECK(lic.mismatch_is_renewal());
    }
    // a counted licence's file from before the field loads and is rewritten with the date
    {
        const auto lpath = root / "legacy.dat";
        {
            RequestCounter old(lpath, lic_a, 10, false);   // no date: what an older build wrote
            CHECK(old.load(now) == CounterLoad::FreshState);
            CHECK(old.reset(now));
            CHECK(old.consume(now + 1s, 2));
            CHECK(!read_json(lpath).contains("lic_issued_unix"));
        }
        RequestCounter c(lpath, lic_a, 10, false, issued_a);
        CHECK(c.load(now + 2s) == CounterLoad::Ok);
        CHECK(c.snapshot().used == 2);
        const auto j = read_json(lpath);
        CHECK(j.contains("lic_issued_unix") && j["lic_issued_unix"] == issued_a);
        RequestCounter again(lpath, lic_a, 10, false, issued_a);
        CHECK(again.load(now + 3s) == CounterLoad::Ok);
        CHECK(again.snapshot().used == 2);
    }
    // the date is protected once present: stripped, or not an integer -> tampered
    {
        auto j = read_json(path);
        CHECK(j.contains("lic_issued_unix"));
        j.erase("lic_issued_unix");
        write_bytes(path, j.dump());
        RequestCounter c(path, lic_a, 10, false, issued_a);
        CHECK(c.load(now + 4s) == CounterLoad::Tampered);

        const auto spath = root / "string-date.dat";
        RequestCounter w(spath, lic_a, 10, false, issued_a);
        CHECK(w.load(now) == CounterLoad::FreshState);
        CHECK(w.reset(now));
        auto s = read_json(spath);
        s["lic_issued_unix"] = std::to_string(issued_a);
        write_bytes(spath, s.dump());
        RequestCounter r(spath, lic_a, 10, false, issued_a);
        CHECK(r.load(now + 1s) == CounterLoad::Tampered);
    }
    // a renewal installed while the clock is behind counter.dat: clock_rollback first, and once the clock
    // catches up the reload rebinds it like a start would (it used to end in lic_hash_mismatch)
    {
        const auto rpath = root / "renew-after-rollback.dat";
        {
            RequestCounter a(rpath, lic_a, 10, false, issued_a);
            CHECK(a.load(now) == CounterLoad::FreshState);
            CHECK(a.reset(now + 2h));                       // last_seen two hours ahead of `now`
        }
        RequestCounter b(rpath, lic_b, 10, false, issued_b);
        CounterRecovery what = CounterRecovery::LedgerRestored;
        CHECK(b.load_and_recover(now, &what) == CounterLoad::Rollback);
        CHECK(what == CounterRecovery::None);
        CHECK(!b.consume(now + 1h));
        CHECK(b.consume(now + 2h + 1s));
        CHECK(b.last_load_status() == CounterLoad::Ok);
        CHECK(b.snapshot().used == 1);
        CHECK(read_json(rpath)["lic_hash"] == lic_b);
    }
    // a renewal the ledger already knows but whose entry lies in the future (clock behind it) is not reset
    // to a fresh budget: closed as a clock rollback with that tally, restored once the clock catches up
    {
        const auto fpath = root / "renew-future-entry.dat";
        {
            RequestCounter b(fpath, lic_b, 10, false, issued_b);
            CHECK(b.load(now) == CounterLoad::FreshState);
            CHECK(b.reset(now + 1h));
            CHECK(b.consume(now + 1h, 7));                  // ledger: B used 7, last_seen now + 1 h
            RequestCounter a(fpath, lic_a, 10, false, issued_a);
            CHECK(a.load(now + 1h) == CounterLoad::LicHashMismatch);
            CHECK(a.reset(now));                            // counter.dat bound to A again, last_seen now
        }
        RequestCounter b(fpath, lic_b, 10, false, issued_b);
        CounterRecovery what = CounterRecovery::RenewalFresh;
        CHECK(b.load_and_recover(now, &what) == CounterLoad::Rollback);
        CHECK(what == CounterRecovery::None);
        CHECK(b.snapshot().used == 7);
        CHECK(!b.consume(now + 1s));
        CHECK(read_json(fpath)["lic_hash"] == lic_a);
        // the same instance restores the tally once the clock has passed the entry
        CHECK(b.consume(now + 1h + 1s));
        CHECK(b.last_load_status() == CounterLoad::Ok);
        CHECK(b.snapshot().used == 8);
        CHECK(read_json(fpath)["lic_hash"] == lic_b);
    }
    // the clock set back and counter.dat deleted: no fresh budget over the ledger's tally — closed as a
    // rollback until the clock catches up, then the tally comes back
    {
        const auto tpath = root / "trial-future.dat";
        {
            RequestCounter tr(tpath, trial, 5, true);
            CHECK(tr.load(now + 1h) == CounterLoad::FreshState);
            CHECK(tr.consume(now + 1h, 5));                 // exhausted; ledger: used 5, last_seen now + 1 h
        }
        std::error_code ec;
        fs::remove(tpath, ec);
        RequestCounter tr(tpath, trial, 5, true);
        CHECK(tr.load_and_recover(now) == CounterLoad::Rollback);
        CHECK(tr.snapshot().used == 5);
        CHECK(!tr.consume(now + 1s));
        CHECK(!tr.consume(now + 1h + 1s));                  // caught up: restored, and still exhausted
        CHECK(tr.last_load_status() == CounterLoad::Ok);
        CHECK(tr.snapshot().used == 5);
    }
    // counter.dat that cannot be read (here: a directory in its place) with no ledger entry stays closed,
    // and opens by itself once it can be read again
    {
        const auto dpath = root / "unreadable.dat";
        fs::create_directories(dpath);
        RequestCounter c(dpath, std::string(64, 'u'), 10, true);
        const auto st = c.load_and_recover(now);
        CHECK(st == CounterLoad::IoError || st == CounterLoad::Tampered);
        CHECK(!c.consume(now + 1s));
        if (st == CounterLoad::IoError) {               // Windows; elsewhere a directory reads as empty
            std::error_code ec;
            fs::remove_all(dpath, ec);
            CHECK(c.consume(now + 2s));
            CHECK(c.last_load_status() == CounterLoad::FreshState);   // a new file, as on a first start
            CHECK(c.snapshot().used == 1);
        }
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

static void test_counter_rollback_lifts() {
    const auto root = make_sandbox("counter-rollback");
    const auto path = root / "counter.dat";
    const std::string lic(64, 'r');
    const auto now = t_inside();

    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now) == CounterLoad::FreshState);
        CHECK(c.consume(now, 2));
    }
    // started with the clock an hour behind: closed, the tally is the file's, and it opens again by itself
    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now - 1h) == CounterLoad::Rollback);
        CHECK(c.snapshot().used == 2);
        CHECK(!c.consume(now - 30min));
        CHECK(c.last_load_status() == CounterLoad::Rollback);
        CHECK(c.consume(now + 1s));
        CHECK(c.last_load_status() == CounterLoad::Ok);
        CHECK(c.snapshot().used == 3);
    }
    // a rollback in the middle of the process lifts too, and a refund after it reaches the file
    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now + 2s) == CounterLoad::Ok);
        CHECK(c.consume(now + 10min));            // last_seen = now + 10 min
        CHECK(!c.consume(now + 3s));              // the clock stepped back
        CHECK(c.last_load_status() == CounterLoad::Rollback);
        CHECK(!c.refund(now + 4s, 1));            // still behind: nothing moves
        CHECK(c.consume(now + 10min + 1s));       // caught up
        CHECK(c.snapshot().used == 5);
        CHECK(c.refund(now + 10min + 2s, 1));
        CHECK(c.snapshot().used == 4);
    }
    // refresh() (the status poll) lifts it as well
    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now) == CounterLoad::Rollback);
        CHECK(!c.refresh(now + 1min));
        CHECK(c.last_load_status() == CounterLoad::Rollback);
        (void) c.refresh(now + 11min);
        CHECK(c.last_load_status() == CounterLoad::Ok);
        CHECK(c.snapshot().used == 4);
    }
    // counter.dat gone while closed: the tally comes back from the ledger, not from zero
    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now) == CounterLoad::Rollback);
        std::error_code ec;
        fs::remove(path, ec);
        CHECK(c.consume(now + 12min));
        CHECK(c.snapshot().used == 5);
    }
    // refund() lifts a rollback that is over by itself: the reservation is given back from the file's tally
    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now + 12min) == CounterLoad::Ok);   // used = 5
        CHECK(c.consume(now + 20min));                   // reserved: used = 6, last_seen = now + 20 min
        CHECK(!c.consume(now + 12min + 1s));             // the clock stepped back
        CHECK(c.last_load_status() == CounterLoad::Rollback);
        CHECK(c.refund(now + 20min + 1s, 1));            // caught up, no consume in between
        CHECK(c.last_load_status() == CounterLoad::Ok);
        CHECK(c.snapshot().used == 5);
        RequestCounter again(path, lic, 10, true);
        CHECK(again.load(now + 20min + 2s) == CounterLoad::Ok);
        CHECK(again.snapshot().used == 5);
    }
    // counter.dat gone while closed and the disk refuses the restore: open with the ledger's tally and
    // IoError, refused without counting, and counting again once the disk takes writes
    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now + 10min) == CounterLoad::Rollback);
        std::error_code ec;
        fs::remove(path, ec);
        durable_write_test_fail(0, 1000, 0);
        CHECK(!c.consume(now + 21min));
        CHECK(c.last_load_status() == CounterLoad::IoError);
        CHECK(c.snapshot().used == 5);
        durable_write_test_fail(0, 0, 0);
        CHECK(c.consume(now + 21min + 1s));
        CHECK(c.last_load_status() == CounterLoad::Ok);
        CHECK(c.snapshot().used == 6);
    }
    // a file damaged while closed gets the verdict a restart gives it: the ledger's tally while the ledger
    // is intact, and closed (tampered) when the ledger is damaged too
    const auto damage = [](const fs::path & p) {
        auto bytes = slurp(p);
        CHECK(!bytes.empty());
        if (!bytes.empty()) {
            bytes[bytes.size() / 2] ^= 0x01;
        }
        write_bytes(p, bytes);
    };
    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now) == CounterLoad::Rollback);
        damage(path);
        CHECK(c.consume(now + 22min));
        CHECK(c.snapshot().used == 7);
    }
    {
        RequestCounter c(path, lic, 10, true);
        CHECK(c.load(now) == CounterLoad::Rollback);
        damage(path);
        damage(fs::path(path.string() + ".ledger"));
        CHECK(!c.consume(now + 23min));
        CHECK(c.last_load_status() == CounterLoad::Tampered);
        CHECK(!c.consume(now + 24min));
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

static void test_counter_window_roll_on_load() {
    // a licensed counter loaded after its 30-day window rolls the window forward and persists it inside
    // load(); on Windows that rename failed while load() still held counter.dat open
    const auto root = make_sandbox("counter-roll-on-load");
    const auto path = root / "counter.dat";
    const std::string lic(64, 'w');
    const int64_t issued = unix_of(utc(2026, 6, 1));
    const auto now = t_inside();
    {
        RequestCounter c(path, lic, 5, false, issued);
        CHECK(c.load(now) == CounterLoad::FreshState);
        CHECK(c.reset(now));
        CHECK(c.consume(now + 1s, 5));
    }
    const auto later = now + std::chrono::seconds(kCounterWindowSeconds + 60);
    RequestCounter c(path, lic, 5, false, issued);
    CHECK(c.load(later) == CounterLoad::Ok);
    CHECK(c.snapshot().used == 0);
    const auto j = read_json(path);
    CHECK(j.contains("used") && j["used"] == 0);
    CHECK(j.contains("window_start_unix") && j["window_start_unix"] == unix_of(now) + kCounterWindowSeconds);
    std::error_code ec;
    fs::remove_all(root, ec);
}

static void test_counter_io_error() {
    const auto root = make_sandbox("counter-io");
    const auto path = root / "counter.dat";
    const std::string lic(64, 'e');
    const auto now = t_inside();

    RequestCounter c(path, lic, 10, true);
    CHECK(c.load(now) == CounterLoad::FreshState);
    CHECK(c.consume(now));
    // the write fails: refused, nothing charged, reported as an I/O problem
    durable_write_test_fail(0, 1, 0);
    CHECK(!c.consume(now + 1s));
    CHECK(c.last_load_status() == CounterLoad::IoError);
    CHECK(c.snapshot().used == 1);
    durable_write_test_fail(0, 0, 0);
    // the disk takes writes again: the counter is still open, no restart
    CHECK(c.consume(now + 2s));
    CHECK(c.last_load_status() == CounterLoad::Ok);
    CHECK(c.snapshot().used == 2);
    // a failed refund reports it the same way
    durable_write_test_fail(0, 1, 0);
    CHECK(!c.refund(now + 3s, 1));
    CHECK(c.last_load_status() == CounterLoad::IoError);
    CHECK(c.snapshot().used == 2);
    durable_write_test_fail(0, 0, 0);
    CHECK(c.refund(now + 4s, 1));
    CHECK(c.last_load_status() == CounterLoad::Ok);
    CHECK(c.snapshot().used == 1);
    std::error_code ec;
    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// trial cap: the environment may lower it, never raise it
// ---------------------------------------------------------------------------

static void test_trial_limit_env() {
    CHECK(effective_trial_limit(1000, nullptr) == 1000);
    CHECK(effective_trial_limit(1000, "") == 1000);
    CHECK(effective_trial_limit(1000, "50") == 50);
    CHECK(effective_trial_limit(1000, "1000") == 1000);
    CHECK(effective_trial_limit(1000, "9000000000") == 1000);
    CHECK(effective_trial_limit(1000, "abc") == 1000);
    CHECK(effective_trial_limit(1000, "99999999999999999999999") == 1000);
    CHECK(effective_trial_limit(1000, "0") == 0);     // init_trial() refuses it loudly
    CHECK(effective_trial_limit(1000, "-5") == -5);

    set_env("PROVISION_LICENSE_TRIAL_LIMIT", "9000000000");
    const int64_t raised = Config::from_defaults().trial_limit;
    set_env("PROVISION_LICENSE_TRIAL_LIMIT", "2");
    const int64_t lowered = Config::from_defaults().trial_limit;
    set_env("PROVISION_LICENSE_TRIAL_LIMIT", "abc");
    const int64_t garbage = Config::from_defaults().trial_limit;
    set_env("PROVISION_LICENSE_TRIAL_LIMIT", "");
    const int64_t unset = Config::from_defaults().trial_limit;
#ifdef PROVISION_TRIAL_LIMIT
    CHECK(unset == PROVISION_TRIAL_LIMIT);
    CHECK(raised == PROVISION_TRIAL_LIMIT);
    CHECK(garbage == PROVISION_TRIAL_LIMIT);
    CHECK(lowered == std::min<int64_t>(2, PROVISION_TRIAL_LIMIT));
#else
    // no compiled cap to lower: the variable is ignored and the Config default stands
    CHECK(unset == Config{}.trial_limit);
    CHECK(raised == unset && lowered == unset && garbage == unset);
#endif
}

// ---------------------------------------------------------------------------
// activation client (mocked transport)
// ---------------------------------------------------------------------------

static std::string activation_success_body() {
    const auto raw = slurp(vectors_dir() / "golden" / "online.lic");
    CHECK(!raw.empty());
    auto lic = nlohmann::json::parse(raw);
    nlohmann::json env;
    env["lic"] = lic;
    env["kid"] = lic["kid"];
    return env.dump();
}

static ActivationClient::Config activation_config() {
    ActivationClient::Config c;
    c.activation_url = "https://license.test/dummy";
    c.timeout = 5000ms;
    c.max_retries = 2;
    c.retry_backoff_base = 1ms;
    return c;
}

static void test_activation_client() {
    const auto kr = test_keyring();
    const auto root = make_sandbox("activation");

    // success: 200 with a verifiable .lic whose fingerprint matches ours
    {
        ActivationClient client{activation_config(), kr};
        int calls = 0;
        std::string seen_key;
        client.set_transport([&](const HttpRequest & req) {
            ++calls;
            CHECK(req.method == "POST");
            CHECK(req.url == "https://license.test/dummy/api/v1/activate");
            seen_key = req.headers.count("Idempotency-Key") ? req.headers.at("Idempotency-Key") : "";
            const auto j = nlohmann::json::parse(req.body);
            CHECK(j["activationCode"].get<std::string>() == "XXXX-XXXX-XXXX");
            HttpResponse r;
            r.code = 200;
            r.body = activation_success_body();
            return r;
        });
        const auto r = client.activate("XXXX-XXXX-XXXX", Fingerprint{"abc123def456"}, t_inside());
        CHECK(r.status == ActivationStatus::Ok);
        CHECK(r.lic.has_value() && r.lic->product == "OCR");
        CHECK(calls == 1);
        CHECK(!seen_key.empty() && seen_key == r.idempotency_key);
        // same machine + same code -> same Idempotency-Key (recovery re-runs are free)
        CHECK(client.idempotency_key_for("XXXX-XXXX-XXXX", Fingerprint{"abc123def456"}) == r.idempotency_key);
        CHECK(client.idempotency_key_for("YYYY-YYYY-YYYY", Fingerprint{"abc123def456"}) != r.idempotency_key);

        const auto lic_path = root / "license.lic";
        CHECK(ActivationClient::save_lic_atomic(lic_path, r.raw_lic_json));
        CHECK(slurp(lic_path) == r.raw_lic_json);
    }
    // the returned .lic is bound to another machine
    {
        ActivationClient client{activation_config(), kr};
        client.set_transport([&](const HttpRequest &) {
            HttpResponse r;
            r.code = 200;
            r.body = activation_success_body();
            return r;
        });
        const auto r = client.activate("XXXX-XXXX-XXXX", Fingerprint{"someone-else"}, t_inside());
        CHECK(r.status == ActivationStatus::FingerprintMismatch);
    }
    // status mapping
    const auto status_for = [&](int code) {
        ActivationClient client{activation_config(), kr};
        client.set_transport([&](const HttpRequest &) {
            HttpResponse r;
            r.code = code;
            r.body = "{}";
            return r;
        });
        return client.activate("XXXX-XXXX-XXXX", Fingerprint{"abc123def456"}, t_inside()).status;
    };
    CHECK(status_for(401) == ActivationStatus::InvalidCode);
    CHECK(status_for(403) == ActivationStatus::NoFreeSlot);
    CHECK(status_for(409) == ActivationStatus::IdempotencyConflict);
    CHECK(status_for(500) == ActivationStatus::HttpError);
    // transport failure after retries
    {
        ActivationClient client{activation_config(), kr};
        int calls = 0;
        client.set_transport([&](const HttpRequest &) {
            ++calls;
            HttpResponse r;
            r.transport_error = "connection refused";
            return r;
        });
        const auto r = client.activate("XXXX-XXXX-XXXX", Fingerprint{"abc123def456"}, t_inside());
        CHECK(r.status == ActivationStatus::NetworkError);
        CHECK(calls == 1 + activation_config().max_retries);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// facade: trial mode, then activation
// ---------------------------------------------------------------------------

static Config facade_config(const fs::path & state_dir) {
    Config c;
    c.product = "LLM";
    c.client_id = "";
    c.activation_url = "https://license.test/dummy";
    c.state_dir = state_dir;
    c.lic_path = state_dir / "license.lic";
    c.counter_path = state_dir / "counter.dat";
    c.token_bundle_path = state_dir / "tokens.json";
    c.trial_limit = 3;
    c.require_stable_cpu_id = true;
    return c;
}

static void test_facade_trial_then_activation() {
    const auto root = make_sandbox("facade");
    // deterministic machine identity + forced trial mode, independent of the
    // host and of whether the library was compiled with PROVISION_TRIAL
    set_env("PROVISION_LICENSE_CPU_ID_OVERRIDE", "stable-machine-id-aaaa");
    set_env("PROVISION_LICENSE_HOSTNAME_OVERRIDE", "host-1");
    set_env("PROVISION_LICENSE_MODE", "trial");

    auto & lib = LicenseLib::instance();
    lib.reset_for_test();
    lib.set_keyring_for_test(test_keyring());
    lib.set_now_for_test([] { return t_inside(); });

    auto r = lib.init(facade_config(root));
    CHECK(r.ok);
    CHECK(r.mode == Mode::Trial);
    CHECK(lib.mode() == Mode::Trial);

    // the read-only check never consumes
    for (int i = 0; i < 5; ++i) {
        CHECK(lib.check_license().allow);
    }
    CHECK(lib.check_license().used == 0);

    // reserve-then-commit with batches: 2 units, refund 1, then 2 again
    {
        auto d = lib.authorize_request(2);
        CHECK(d.allow && d.used == 2 && d.limit == 3);
        d = lib.authorize_request(2);
        CHECK(!d.allow && d.reason == DenyReason::RequestLimitReached && d.used == 2);
        CHECK(lib.refund_request(1));
        CHECK(lib.check_license().used == 1);
        d = lib.authorize_request(2);
        CHECK(d.allow && d.used == 3);
        CHECK(lib.refund_request(3));
        CHECK(lib.check_license().used == 0);
    }

    for (int i = 0; i < 3; ++i) {
        const auto d = lib.authorize_request();
        CHECK(d.allow);
        CHECK(d.used == i + 1);
        CHECK(d.limit == 3);
    }
    auto d = lib.authorize_request();
    CHECK(!d.allow);
    CHECK(d.reason == DenyReason::RequestLimitReached);
    d = lib.check_license();
    CHECK(!d.allow && d.reason == DenyReason::RequestLimitReached);

    // the tally survives a "process restart"
    lib.reset_for_test();
    lib.set_keyring_for_test(test_keyring());
    lib.set_now_for_test([] { return t_inside(); });
    r = lib.init(facade_config(root));
    CHECK(r.ok && r.mode == Mode::Trial);
    d = lib.check_license();
    CHECK(!d.allow);
    CHECK(d.used == 3);

    // activation with a licence for another product / machine is refused and
    // leaves the trial state untouched (the golden .lic is OCR, fp abc123def456)
    int calls = 0;
    lib.set_activation_transport_for_test([&](const HttpRequest &) {
        ++calls;
        HttpResponse resp;
        resp.code = 200;
        resp.body = activation_success_body();
        return resp;
    });
    const auto a = lib.activate("XXXX-XXXX-XXXX", 2000ms);
    CHECK(!a.ok);
    CHECK(calls == 1);
    CHECK(a.detail.find("fingerprint") != std::string::npos);
    CHECK(!fs::exists(root / "license.lic"));
    CHECK(lib.mode() == Mode::Trial);

    // activation failure with the License Server unreachable
    lib.set_activation_transport_for_test([&](const HttpRequest &) {
        HttpResponse resp;
        resp.transport_error = "connection refused";
        return resp;
    });
    const auto b = lib.activate("XXXX-XXXX-XXXX", 2000ms);
    CHECK(!b.ok);
    CHECK(lib.mode() == Mode::Trial);

    lib.reset_for_test();
    set_env("PROVISION_LICENSE_MODE", "");
    std::error_code ec;
    fs::remove_all(root, ec);
}

static void restart_facade(LicenseLib & lib, std::function<std::chrono::system_clock::time_point()> clock) {
    lib.reset_for_test();
    lib.set_keyring_for_test(test_keyring());
    lib.set_now_for_test(std::move(clock));
}

// a signed .lic copied into place after the trial (offline sale, restore from a backup) rebinds the
// trial counter at init; before, every request got lic_hash_mismatch until counter.dat was deleted
static void test_facade_lic_after_trial() {
    const auto root = make_sandbox("facade-lic-after-trial");
    set_env("PROVISION_LICENSE_CPU_ID_OVERRIDE", "stable-machine-id-aaaa");
    set_env("PROVISION_LICENSE_HOSTNAME_OVERRIDE", "host-1");
    set_env("PROVISION_LICENSE_MODE", "trial");

    auto & lib = LicenseLib::instance();
    auto cfg = facade_config(root);
    cfg.product = "OCR";   // the golden offline .lic is for product OCR, issued 2026-06-01, 100000 requests

    restart_facade(lib, [] { return t_inside(); });
    auto r = lib.init(cfg);
    CHECK(r.ok && r.mode == Mode::Trial);
    CHECK(lib.authorize_request().allow);   // counter.dat is now bound to the trial

    write_bytes(root / "license.lic", slurp(vectors_dir() / "golden" / "offline.lic"));
    set_env("PROVISION_LICENSE_MODE", "");
    restart_facade(lib, [] { return t_inside(); });
    r = lib.init(cfg);
    CHECK(r.ok && r.mode == Mode::Offline);
    auto d = lib.authorize_request();
    CHECK(d.allow);
    CHECK(d.used == 1 && d.limit == 100000);
    CHECK(lib.check_license().allow);

    // the rebind is persisted: the next start loads the counter as the licence's own
    restart_facade(lib, [] { return t_inside(); });
    r = lib.init(cfg);
    CHECK(r.ok && r.mode == Mode::Offline);
    d = lib.authorize_request();
    CHECK(d.allow && d.used == 2);

    // the trial over the licence again is a swap back: refused
    set_env("PROVISION_LICENSE_MODE", "trial");
    restart_facade(lib, [] { return t_inside(); });
    r = lib.init(cfg);
    CHECK(r.ok && r.mode == Mode::Trial);
    d = lib.authorize_request();
    CHECK(!d.allow && d.reason == DenyReason::LicHashMismatch);

    lib.reset_for_test();
    set_env("PROVISION_LICENSE_MODE", "");
    std::error_code ec;
    fs::remove_all(root, ec);
}

// trial gate end to end: a clock rollback lifts without a restart, a failed counter write is reported as
// such and not as a reached limit
static void test_facade_clock_and_disk() {
    const auto root = make_sandbox("facade-clock-disk");
    set_env("PROVISION_LICENSE_CPU_ID_OVERRIDE", "stable-machine-id-aaaa");
    set_env("PROVISION_LICENSE_HOSTNAME_OVERRIDE", "host-1");
    set_env("PROVISION_LICENSE_MODE", "trial");

    auto & lib = LicenseLib::instance();
    auto clock = std::make_shared<std::chrono::system_clock::time_point>(t_inside());
    restart_facade(lib, [clock] { return *clock; });
    auto r = lib.init(facade_config(root));   // trial_limit = 3
    CHECK(r.ok && r.mode == Mode::Trial);
    CHECK(lib.authorize_request().allow);

    // the clock steps back an hour (VM snapshot, NTP): refused on both gates
    *clock = t_inside() - 1h;
    auto d = lib.authorize_request();
    CHECK(!d.allow && d.reason == DenyReason::ClockRollback);
    d = lib.check_license();
    CHECK(!d.allow && d.reason == DenyReason::ClockRollback);
    // caught up: open again, no restart, the tally intact
    *clock = t_inside() + 1s;
    d = lib.check_license();
    CHECK(d.allow && d.used == 1);
    d = lib.authorize_request();
    CHECK(d.allow && d.used == 2);

    // the state directory refuses writes: counter_io_error, not request_limit_reached
    durable_write_test_fail(0, 1000, 0);
    d = lib.authorize_request();
    CHECK(!d.allow && d.reason == DenyReason::CounterIoError && d.used == 2);
    // a batch that does not fit is refused for the limit, whatever the disk does
    d = lib.authorize_request(2);
    CHECK(!d.allow && d.reason == DenyReason::RequestLimitReached);
    d = lib.check_license();
    CHECK(!d.allow && d.reason == DenyReason::CounterIoError);
    // space freed: the status poll clears it by itself, no request needed
    durable_write_test_fail(0, 0, 0);
    d = lib.check_license();
    CHECK(d.allow && d.used == 2);
    d = lib.authorize_request();
    CHECK(d.allow && d.used == 3);
    CHECK(lib.check_license().reason == DenyReason::RequestLimitReached);
    // at the limit the answer is the limit, also on the status poll while a write keeps failing
    durable_write_test_fail(0, 1000, 0);
    CHECK(!lib.refund_request(1));
    d = lib.check_license();
    CHECK(!d.allow && d.reason == DenyReason::RequestLimitReached && d.used == 3);
    d = lib.authorize_request();
    CHECK(!d.allow && d.reason == DenyReason::RequestLimitReached);
    durable_write_test_fail(0, 0, 0);
    CHECK(lib.refund_request(1));
    CHECK(lib.check_license().allow);

    // counter.dat deleted: the next start takes the trial's tally from the ledger, it does not start over
    {
        std::error_code ec;
        fs::remove(root / "counter.dat", ec);
    }
    restart_facade(lib, [clock] { return *clock; });
    r = lib.init(facade_config(root));
    CHECK(r.ok && r.mode == Mode::Trial);
    d = lib.check_license();
    CHECK(d.allow && d.used == 2);

    lib.reset_for_test();
    set_env("PROVISION_LICENSE_MODE", "");
    std::error_code ec;
    fs::remove_all(root, ec);
}

int main() {
    test_base64url();
    test_sha256();
    test_jcs_golden_roundtrip();
    test_verify_golden();
    test_fingerprint();
    test_request_counter();
    test_counter_full_disk();
    test_counter_renewal();
    test_counter_rollback_lifts();
    test_counter_window_roll_on_load();
    test_counter_io_error();
    test_trial_limit_env();
    test_activation_client();
    test_facade_trial_then_activation();
    test_facade_lic_after_trial();
    test_facade_clock_and_disk();

    if (n_failed) {
        std::fprintf(stderr, "%d check(s) failed\n", n_failed);
        return 1;
    }
    std::printf("all license checks passed\n");
    return 0;
}
