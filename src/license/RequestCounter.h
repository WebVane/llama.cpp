// Persistent per-license request counter with a 30-day rolling window.
//
// State: { used, last_seen_unix, window_start_unix, limit, lic_hash,
// lic_issued_unix }, signed with HMAC-SHA256 over a canonical JSON
// serialization of those fields.  lic_issued_unix is optional: it is
// written only for a counter bound to a real .lic (issuedAt > 0), never for
// the trial sentinel, and it is protected only when the file carries it —
// so a file without it (written before the field existed, or a trial
// counter) still verifies over the five other fields.  Keeping the trial
// counter in the five-field format also keeps it readable by older builds:
// rolling an image back must not turn the trial into "tampered".
//
// `window_start_unix` anchors the current 30-day budget window.  On
// every consume():
//   * if now >= window_start + 30d, advance window_start by 30d (one or
//     more times so the new window straddles `now`) AND zero `used`.
//     That gives "30 days from activation, then reset, repeat" without
//     drifting if the operator happens to skip a window.
//   * otherwise the window is unchanged and consume() just increments
//     `used` (capped at limit).
// Anchor: reset() sets window_start_unix = now.  The activation flow calls
// reset() only for a licence this machine has never counted, so its first
// 30-day window starts at the moment of activation — what the operator
// runbook promises.  A licence seen before keeps its tally: either
// counter.dat still holds it, or restore_from_ledger() brings it back from
// the per-licence ledger (<counter path>.ledger).
//
// lic_hash = SHA-256 hex of the canonical bytes of the .lic the counter
// is bound to.  This is the single most important invariant: it makes
// rollback-to-an-older-.lic detectable.  Behaviour matrix:
//
//   * counter file absent ↔ FreshState
//        New install or first activation.  In-memory state has used=0
//        and the lic_hash the caller provided; the file is written on
//        first consume().
//
//   * file present, HMAC verifies, lic_hash matches ↔ Ok
//        Steady-state.  Returned counter resumes from the persisted
//        used/last_seen.
//
//   * file present, HMAC fails ↔ Tampered
//        Either casual edit ("set used=0") or an integrity bit-flip.
//        Fail closed.  We do NOT auto-reset, because doing so turns
//        tampering into a denial-of-restriction.
//
//   * file present, last_seen_unix > now (+ skew) ↔ Rollback
//        System clock moved backwards.  Fail closed until the clock
//        catches up — or the operator legitimately reactivates and
//        explicitly resets via reset().  Unlike the other refusals this
//        one is transient: once `now` (+ skew) has reached the persisted
//        last_seen again, consume() / refund() / refresh() reload the file
//        (the same load() a restart runs, so a file swapped or damaged
//        meanwhile gets its own verdict) and carry on.  It used to stick
//        until a restart: nothing on the request path re-checked the clock.
//
//   * file present, HMAC verifies, lic_hash differs ↔ LicHashMismatch
//        The counter is bound to a different .lic than the one currently
//        loaded.  This happens on (a) legitimate activation = the
//        activation flow calls reset() with the new lic_hash, OR
//        (b) rollback-to-older-.lic = adversary trying to reuse budget,
//        OR (c) a renewal copied into place — an offline .lic replaced by
//        a newer one, or the first .lic after a trial — which never goes
//        through activate().
//        load() always reports the mismatch and fails closed.  The
//        activation flow — which has just had the licence vouched for by
//        the licence server — then takes that licence's tally from the
//        ledger if it has one (restore_from_ledger), and only a licence
//        the machine has never counted gets reset() to a fresh budget.
//        init() tells (c) from (b) by the issue date: a signed .lic issued
//        strictly AFTER the one counter.dat is bound to is a renewal
//        (mismatch_is_renewal()) and is rebound the same way activate()
//        does.  The same date, an older one, or a trial over a .lic stays
//        fail-closed.  A file without lic_issued_unix (trial counter, or
//        written before the field existed) counts as bound to a licence of
//        unknown age, so any .lic is a renewal of it — that gives away
//        nothing a deleted counter.dat would not.
//
//   * write of counter.dat failed (disk full, read-only state dir) ↔ IoError
//        consume() / refund() refuse and report IoError instead of a
//        reached limit, but stay open: the next successful write clears it
//        (refresh(), i.e. the status poll, retries the write too).  A file
//        that exists but cannot be opened at load() is IoError too; that
//        one fails closed, and every later consume() / refund() / refresh()
//        tries load_and_recover() again until it can be read.
//
// HMAC key is compile-time (override via -DPROVISION_LICENSE_COUNTER_KEY=...).
// Anti-casual-tampering, not cryptographic — a determined attacker with
// the binary can extract it.  The .lic signature, NOT this HMAC, is the
// cryptographic anchor of the system.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace visio::license {

enum class CounterLoad {
    Ok,
    FreshState,
    Tampered,
    Rollback,
    LicHashMismatch,
    IoError,
};

struct CounterSnapshot {
    int64_t used = 0;
    int64_t limit = 0;             // 0 → unlimited (consume() always allows)
    int64_t last_seen_unix = 0;
    int64_t window_start_unix = 0; // anchor of the current 30-day window
                                   // (set by reset(); advanced inside consume())
    std::string lic_hash;
};

// What RequestCounter::load_and_recover() did on top of load().
enum class CounterRecovery {
    None,             // the load() result stands
    LedgerRestored,   // counter.dat missing / unreadable / tampered: tally from the ledger
    RenewalRestored,  // a newer .lic this machine has counted before: its tally from the ledger
    RenewalFresh,     // a newer .lic new to this machine: fresh budget
};

// Duration of one budget window.  Hard-coded at 30 calendar days
// (30 * 86400 = 2592000 seconds) — matches the "30 days from activation,
// then reset" semantic documented in /docs.  Exposed as a constant so
// tests can verify against it without re-deriving the magic number.
inline constexpr int64_t kCounterWindowSeconds = 30 * 86400;

class RequestCounter {
public:
    // path: writable file location (e.g. /var/lib/provision-llm/counter.dat).
    // lic_hash: SHA-256 hex of the canonical .lic this counter binds to.
    // limit: max requests; 0 disables enforcement.
    // hard_limit: when true, the 30-day rolling window is disabled —
    //   `limit` becomes a HARD lifetime cap (used in trial builds where
    //   "50 requests total" is the intended semantics).  When false
    //   (production-licensed default), `used` resets to 0 every 30
    //   days from the activation anchor.
    // lic_issued_unix: issuedAt of that .lic as unix seconds, recorded in
    //   counter.dat so a later load() can tell a renewal from a swap back
    //   (see mismatch_is_renewal()).  0 = no issue date (trial sentinel);
    //   the field is then not written at all.
    RequestCounter(std::filesystem::path path,
                   std::string lic_hash,
                   int64_t limit,
                   bool hard_limit = false,
                   int64_t lic_issued_unix = 0);

    // Load existing state.  Returns the classification (see header).
    // After Ok / FreshState the counter is usable via consume() / snapshot();
    // after Tampered / LicHashMismatch / IoError consume() will refuse until
    // reset() or restore_from_ledger(); after Rollback it refuses until the
    // clock has caught up with the persisted last_seen, then reloads by
    // itself.
    CounterLoad load(std::chrono::system_clock::time_point now);

    // load() plus the recovery a start applies to what it finds — shared by
    // init() and by the reopen after a clock rollback or a read error, so a
    // counter that opens again later gets the same treatment as at startup:
    //   * counter.dat missing, unreadable or tampered → the ledger's tally
    //     for this licence (or the trial), when the ledger has one;
    //   * bound to another .lic and this one is a renewal
    //     (mismatch_is_renewal()) → the ledger's tally when this machine has
    //     counted the licence before, a fresh budget when the ledger has
    //     never seen it.
    // A ledger entry that lies in the future (the clock was set back) is
    // never answered with a fresh budget: the counter takes that tally and
    // closes as Rollback, and restores it once the clock has caught up.
    // Rollback is left as it is: it lifts by itself once the clock catches up.
    CounterLoad load_and_recover(std::chrono::system_clock::time_point now,
                                 CounterRecovery* what = nullptr);

    // Explicit reset — called by the activation flow after a successful
    // POST /activate, with the new .lic's hash + limit.  Overwrites the
    // file atomically with used=0, last_seen=now, given lic_hash+limit.
    // Returns false on IO failure; the counter is then open with the reset
    // state in memory and last_load_status() == IoError, so the next
    // successful write persists it (every count still needs one).
    bool reset(std::chrono::system_clock::time_point now);

    // Restore THIS licence's tally from the per-licence ledger.
    //
    // counter.dat remembers one licence; the ledger (`<counter path>.ledger`,
    // same HMAC key, domain-separated) remembers every licence this machine
    // has counted, updated on every write.  Without it the budget could be
    // reset on demand: activating A -> B -> A rebound the counter to B and
    // back, and each switch started A over at used=0; deleting or damaging
    // counter.dat alone did the same.  Now the licence gets its real tally
    // back.
    //
    // Returns true when an entry for this lic_hash was found, verified and
    // taken over.  If writing it back into counter.dat fails, the counter
    // stays open with that tally in memory and last_load_status() ==
    // IoError, like a failed consume() write: nothing is counted without a
    // successful write, and the tally is never mistaken for "no entry".
    // Returns false — and leaves the state untouched — when there is no
    // ledger, the ledger fails its HMAC, it has no entry for this licence,
    // or the entry lies in the future (clock rollback, which load()/consume()
    // must keep catching).
    //
    // Deleting BOTH files still starts the licence over: a counter the
    // customer can erase cannot be made authoritative on the client.  The
    // durable fix for that is counting on the licence server.
    bool restore_from_ledger(std::chrono::system_clock::time_point now);

    // Try to consume `n` request slots at once (a batched request produces
    // n results).  All-or-nothing: returns true iff used + n <= limit, and
    // then persists the updated state atomically (temp + rename) in ONE
    // write when limit > 0; when limit == 0 the file is written only at
    // reset() / first call and otherwise left untouched (no throughput
    // penalty on the unlimited path).
    bool consume(std::chrono::system_clock::time_point now, int64_t n = 1);

    // Give `n` slots back — the caller reserved them with consume() before
    // running the request and the result was never delivered (handler
    // error, client gone).  Never goes below 0; persists like consume().
    bool refund(std::chrono::system_clock::time_point now, int64_t n = 1);

    // Roll the 30-day window forward if `now` has crossed it, without
    // consuming anything.  Lets a read-only status / pre-check observe a
    // reset budget instead of the stale `used` of the previous window
    // (otherwise an exhausted licence stayed locked until a restart).
    // Returns true when the window was advanced; persisted best-effort.
    bool refresh(std::chrono::system_clock::time_point now);

    // Read-only view; safe to call after load() or reset().
    CounterSnapshot snapshot() const;

    // Reason load() returned non-Ok; clears after reset() / successful
    // load().  Available so the facade can surface a specific DenyReason.
    // Also IoError after a consume() / refund() whose write failed, until
    // the next successful write.
    CounterLoad last_load_status() const { return last_load_; }

    // Meaningful after load() returned LicHashMismatch: true when the
    // licence this counter was built for was issued strictly AFTER the one
    // counter.dat is bound to — a renewal (or the first .lic after a
    // trial), which the caller may rebind via restore_from_ledger() /
    // reset() without the licence server's word.  False for the same date,
    // an older licence, or a counter with no issue date of its own (trial):
    // those are the swap-back case and stay fail-closed.
    bool mismatch_is_renewal() const;

private:
    // One licence's tally as kept in the ledger (see ledger_upsert).
    struct LedgerEntry {
        int64_t used = 0;
        int64_t last_seen_unix = 0;
        int64_t window_start_unix = 0;
        int64_t limit = 0;
    };

    bool write_atomic();
    // Record the current tally for lic_hash_ in the ledger.  Best effort:
    // counter.dat stays the primary record, so a ledger write failure never
    // turns a successful count into a failed one.  The ledger is read and
    // HMAC-verified from disk once per counter instance and kept in
    // ledger_cache_ afterwards, so a metered request costs one rewrite of
    // the ledger, not a read + verify + rewrite.
    void ledger_upsert();
    std::filesystem::path ledger_path() const;

    // Advance window_start_unix_ in 30-day strides until `now` falls
    // inside [window_start_unix_, window_start_unix_ + 30d).  Each
    // stride zeroes `used_`.  Returns true if the window was advanced
    // at least once (used reset to 0); false if `now` was already
    // inside the current window.
    bool advance_window_if_needed(int64_t now_unix);

    // Fail-closed counter that may open again: true when it is open after
    // the call.  Two refusals are transient: a clock rollback, once `now`
    // (+ skew) has reached the persisted last_seen, and a counter.dat that
    // could not be read.  Both run load_and_recover() again, the same as a
    // restart.  Tampered and LicHashMismatch stay closed.
    bool reopen(std::chrono::system_clock::time_point now);

    // The verified ledger has an entry for lic_hash_, restorable or not.
    bool ledger_has_entry() const;

    // The verified ledger's entry for lic_hash_ lies in the future (the
    // clock is behind it): take its tally and close as Rollback, so reopen()
    // restores it once the clock has caught up.  False, state untouched,
    // when there is no such entry.
    bool close_on_future_entry(std::chrono::system_clock::time_point now);

    std::filesystem::path path_;
    std::string lic_hash_;
    int64_t limit_;
    int64_t lic_issued_unix_ = 0;   // issuedAt of the .lic behind lic_hash_
    int64_t used_ = 0;
    int64_t last_seen_unix_ = 0;
    int64_t window_start_unix_ = 0;
    // What counter.dat said its licence was issued at, kept from the last
    // load() that found a different lic_hash; nullopt when the file has no
    // such field.  Feeds mismatch_is_renewal().
    std::optional<int64_t> file_lic_issued_unix_;
    CounterLoad last_load_ = CounterLoad::FreshState;
    bool fail_closed_ = true;   // until load() / reset() succeeds
    bool hard_limit_ = false;   // disable 30-day rolling reset
    std::optional<std::map<std::string, LedgerEntry>> ledger_cache_;
};

}  // namespace visio::license
