// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "Dispatch.hpp"
#include "HitVerification.hpp"
#include "LocalCeiling.hpp"

#include <Pace/Cli/UsageDoc.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <core/platform/Clock.hpp>

namespace Pace::Cc
{

/// What the launcher did with one compile — the outcome recorded per invocation.
///
/// Persisted as the TOKEN `ToStringView` names, never as the enumerator's value, so the
/// order here is private and a reader of an older log meets an unknown token rather than
/// a renumbered one.
enum class Outcome : std::uint8_t
{
    Hit,         ///< Served from the cache; no compiler run.
    Miss,        ///< Compiled and stored.
    Uncacheable, ///< Deliberately not cached (time macros, unparsable line).
    Unavailable, ///< Cache error; fell back to a real compile.
    /// Served from the cache, then compiled again by `PACE_VERIFY`, and the fresh
    /// object DIFFERED -- so the build used the fresh one and the cache's was wrong.
    ///
    /// Its own outcome and never a `Hit`, because it is the opposite of one: the object
    /// the build links came from the compiler, and the one the cache holds is exactly the
    /// failure class the verifier exists to surface. Tallied as a hit it would raise the
    /// hit rate by the number of wrong objects served, and the one line an operator reads
    /// to judge the cache would read best when the cache was at its worst.
    VerifyMismatch,
    /// Compiled, and an input changed while the key was taken or during the compile, so the
    /// OBJECT was not stored (#1650); a manifest from the keyed content may still be recorded,
    /// and the next build caches as usual.
    ///
    /// Its own outcome because both neighbours would be false: `Miss` claims compiled AND
    /// stored, and `Uncacheable` claims a lasting property of the translation unit, where
    /// this is one invocation's race with an editor. The detail is the verdict's fixed sentence;
    /// the path is on the `PACE_VERBOSE` line.
    /// An input that could not be OBSERVED at all is `Uncacheable`, not this.
    InputsMoved,
    /// Compiled, and the STORE was attempted and not taken (#1707): the daemon refused it or
    /// could not be reached for it. `Miss` claims "compiled and stored", so a store that ran out
    /// of budget read as a healthy miss and the next build missed again for no visible reason.
    StoreFailed,
    /// A hit REFUSED as stale -- the replayed dependency record names a file that is gone, or the
    /// value carries no depfile the build asked for -- so the compile ran for real and its STORE
    /// repairs the entry (#1707). Logged as `Miss` it was indistinguishable from a cold cache, and
    /// a cache serving stale entries read as one that was merely empty.
    Stale,
    /// Served, then `PACE_VERIFY`'s fresh compile of the same source FAILED (#1707). The served
    /// object put back is the one the build uses, but a source the compiler now rejects cannot
    /// have produced it, which is strong evidence the entry is wrong -- never the "inconclusive"
    /// hit it was tallied as.
    VerifyFailed,
    /// Served, compiled again by `PACE_VERIFY`, and the two differed ONLY in the records of
    /// where each was compiled, the served one's naming another checkout (#1787). The build
    /// used the fresh object, so it is not a `Hit`; and the cache's object was not wrong --
    /// it is shared across checkouts by design (#203) -- so it is not a `VerifyMismatch`
    /// either, which `--show-stats` reports as WRONG OBJECT SERVED. 171 of 172 verified hits
    /// over a second checkout were this, and counted as wrong objects they buried the real one.
    VerifyCrossCheckout,
};

/// @param outcome The outcome to name.
/// @return The stable token written to the log (also parsed back when reporting).
[[nodiscard]] std::string_view ToStringView(Outcome outcome) noexcept;

/// What a served hit is recorded as, given what verifying it found.
///
/// Here rather than in the launcher's `main.cpp`, which is in no test target (#909). Only
/// a mismatch changes the answer: an unsampled, matching, inconclusive or unsupported
/// verification leaves the served object in place, and that is a hit.
/// @param verdict What `PACE_VERIFY` found, or `NotChecked`.
/// @return `VerifyMismatch` for a rejected hit, `VerifyCrossCheckout` for one built in another
///         checkout, `VerifyFailed` for one whose fresh compile failed; `Hit` otherwise.
[[nodiscard]] Outcome OutcomeOfServedHit(HitVerdict verdict) noexcept;

/// What the launcher did about DISTRIBUTION on one compile — an axis of its own,
/// beside `Outcome` rather than folded into it.
///
/// **Two independent facts.** A compile can be a cache miss *and* a dispatch
/// failure at the same time, so neither can stand in for the other: recording a
/// dispatch failure as `Outcome::Unavailable` would inflate a *cache* bucket for a
/// *fleet* event and send an operator to look at the daemon, which is the
/// conflation `RecordFallback`'s rule already refuses from the other side.
///
/// Before this axis existed there was no third place for it to go, so it went
/// nowhere: every non-answer from `Dispatch` ended at a `PACE_VERBOSE`-gated
/// stderr line that deliberately leaves the recorded outcome alone. A fleet in
/// which *every* dispatch failed therefore produced a perfectly ordinary miss rate
/// and total silence about distribution
/// ([#427](https://github.com/LASTRADA-Software/pace/issues/427)) — the shape
/// [#236](https://github.com/LASTRADA-Software/pace/issues/236) already cost
/// this project once, arriving one layer further in.
///
/// **Not attempted, refused here, declined and unreachable are four states, not a
/// `bool` and not a count.** A launcher with no scheduler configured never
/// distributes and must report *no fleet*; counted as a failure it would report a
/// 100 % dispatch failure rate forever, which is precisely what `NoUpstream`'s
/// honest `false` did to the node's upstream-store figure.
enum class DispatchOutcome : std::uint8_t
{
    /// This column did not exist when the line was written. **Not** "no fleet": a
    /// pre-upgrade record knows nothing about dispatch in either direction, so it
    /// is left out of the distribution report entirely rather than counted as
    /// anything — the treatment `Record::hasPhaseColumns` gives the phase
    /// histograms, for the same reason.
    ///
    /// Enumerator zero deliberately, so a `Record` nobody filled in reports
    /// *unknown* instead of making a claim about somebody's fleet.
    Unknown,
    /// No scheduler is configured: this launcher does not distribute at all. An
    /// absence, never a failure, and the whole reason it is not a `bool`.
    NotConfigured,
    /// Distribution was switched off on purpose (`PACE_DISTRIBUTE=off`, #1745): every miss compiles here
    /// and no scheduler or worker is asked. Apart from `NotConfigured` so the provenance survives -- an
    /// operator who turned it off and one whose fleet was never set up read two different things.
    SwitchedOff,
    /// A scheduler is configured and this compile never reached the dispatch
    /// decision — the cache served it, or it was uncacheable, or the key was never
    /// derived. Nothing about the fleet can be read from it either way.
    NotAttempted,
    /// The launcher itself refused to dispatch: a command line it cannot account
    /// for, a dispatch preprocess that failed, a toolchain whose fingerprint does
    /// not identify it. The fleet was never asked, so this says nothing about the
    /// fleet — it is fixed on THIS machine, which is why it is not `Declined`.
    Refused,
    /// The fleet declined — no worker on this toolchain, no capacity, the key
    /// already in flight, or the worker refusing the job. Ordinary; the operator's
    /// question is about the fleet's size or shape.
    Declined,
    /// The scheduler or the worker could not be reached, or an exchange broke. Also
    /// ordinary, and fixed somewhere else entirely: a machine that is down or a
    /// network that is not carrying, rather than a fleet that is merely busy. That
    /// difference is the whole point of splitting it from `Declined`.
    Unreachable,
    /// A worker answered about a compile other than the one it was asked for, and
    /// this client refused the object
    /// ([#280](https://github.com/LASTRADA-Software/pace/issues/280)). Kept
    /// apart for the reason `DispatchStatus::Mismatched` gives: every other state
    /// here is a fleet declining to help, and this one is a defect somebody has to
    /// look at. Folded in with `Unreachable` it would read as a network blip.
    Mismatched,
    /// A reply to a dispatched compile was not signed by the worker its grant named, and this
    /// client refused the object (W-4): an address answering on a machine that is not that
    /// worker. Kept apart from `Mismatched`, which is a fleet machine confusing two jobs; this is
    /// somebody else's machine, and its object would have poisoned the fleet's shared cache.
    Unauthenticated,
    /// A worker ran the compiler and this client did not keep the object — a
    /// non-zero remote exit code retried locally, or an artefact that could not be
    /// written. The exchange worked and the compile was still done twice.
    ///
    /// **A state rather than a reason on `Dispatched`.** The reports rate
    /// `Dispatched` against what was asked of the fleet, so a fleet whose every
    /// result was thrown away would headline *100% dispatched* with the
    /// contradiction relegated to a free-text tally underneath — a real failure
    /// wearing an ordinary-looking number, which is #427's own defect one layer
    /// further in. A state that is only true when read together with a string is
    /// not a state. The reason still says WHICH of the three it was.
    Discarded,
    /// A worker ran the compiler and this client used the object. Distribution
    /// worked, with nothing to qualify.
    Dispatched,
    /// The enumerator count; see `Core/EnumTable.hpp`. Never a state a `Record`
    /// carries.
    Last
};

/// @param outcome The dispatch outcome to name.
/// @return The stable token written to the log (also parsed back when reporting).
[[nodiscard]] std::string_view ToStringView(DispatchOutcome outcome) noexcept;

/// How one `DispatchStatus` is recorded on the dispatch axis.
struct DispatchRecording
{
    /// The FIXED tally reason, under `RecordFallback`'s rule. Empty where the state
    /// alone says everything — a dispatch that worked, and a crossed reply, whose
    /// sentence the CACHE axis already carries under #280's rule and which would
    /// otherwise be printed twice in one report.
    std::string_view reason;
    DispatchOutcome outcome {}; ///< How `--show-stats` buckets it.
};

/// Decide how to record what `Dispatch` returned.
///
/// **Here rather than in the launcher's `main.cpp`, and that is the point.** This
/// bridges two enumerations, neither of them `main`'s, and a decision that lives in
/// `main.cpp` is a decision nothing can assert — that file is in no test target, as
/// `CMakeLists.txt` says in as many words about the wire framing it already had to
/// move out for the same reason. `RowsInEnumeratorOrder` proves such a table is
/// *total*, never that it is *right*: swap the declined and unreachable rows and
/// every assertion still passes while an operator is sent to look at the network
/// for a fleet that was merely busy.
///
/// @param status What `Dispatch` returned.
/// @param cause Which kind of decline, when `status` is `Declined`; ignored
///        otherwise. Required rather than defaulted, because a default would let a
///        new call site record a decline whose cause nobody chose -- and the whole
///        of #618 is that one sentence stood in for every way a fleet says no.
/// @return The state to record and the reason to tally it under.
[[nodiscard]] DispatchRecording RecordingFor(DispatchStatus status, DeclineCause cause) noexcept;

/// The tally reason an UNREACHABLE dispatch is recorded under, by how its LEASE exchange ended
/// (#1668): no connection made, a connection that broke, one accepted and never answered within
/// the bound, or -- when the lease completed and a later leg failed -- the general sentence. A
/// fixed sentence per way, never an endpoint, so the tally counts causes.
/// @param leaseTransport `DispatchResult::leaseTransport`.
/// @return The reason; never empty.
[[nodiscard]] std::string_view UnreachableReasonFor(TransportFailure leaseTransport) noexcept;

/// What the invocation log records as `Record::dispatchSpecifics` for what `Dispatch` returned.
///
/// Beside `RecordingFor` and for its reason: `main.cpp` is in no test target, so which field
/// reaches the log is decided here, where a case can assert it. `DispatchResult::refusal` is
/// recorded only where it names what to act on -- the argument a worker would not take, the
/// ceiling a job went over, what one worker could not do, the argument this launcher would not
/// send -- and chosen by the row of the status and, for a decline, of its cause. Nothing else
/// carries anything: a compile that ran has nothing to act on, and a text that would name an
/// endpoint -- an unreachable fleet's, an exhausted redirect chain's -- or a code the reason
/// already stands for is the verbose line's business.
/// @param result What `Dispatch` returned.
/// @return The specifics to record; empty when there are none.
[[nodiscard]] std::string SpecificsFor(DispatchResult const& result);

/// One recorded invocation.
struct Record
{
    Outcome outcome { Outcome::Unavailable };
    /// What this compile did about distribution. Defaults to `Unknown` rather than
    /// to any real state, so a caller that never set it makes no claim.
    DispatchOutcome dispatch { DispatchOutcome::Unknown };
    std::string prefetchGroup;   ///< PACE_PREFETCH_GROUP at the time of the compile.
    std::string source;          ///< Translation-unit path, for per-TU attribution.
    std::uint64_t valueBytes {}; ///< Cached payload size (0 when nothing moved).
    std::uint64_t elapsedMs {};  ///< Wall time this invocation took.
    /// Fall-back reason, tallied per cause by `--show-stats`. Empty on a hit, and
    /// on a miss that had nothing to fall back FROM -- but a miss CAN carry one:
    /// a dispatched compile whose reply did not belong to the request is refused
    /// and compiled locally (#280), which leaves the outcome an honest miss with a
    /// reason worth ranking.
    std::string detail;

    /// Why distribution did not help, tallied per cause beside — never inside —
    /// the cache's `detail` above. One map each, because a compile that missed the
    /// cache and then failed to dispatch has two causes and an operator fixes them
    /// in two different places; ranked together, a fleet failure would show up in
    /// the list somebody reads to decide whether the *daemon* is healthy.
    ///
    /// A FIXED string under `RecordFallback`'s rule, which bites harder here than
    /// on the cache axis: `Dispatch` formats the worker's endpoint into its
    /// declined message, so forwarding that text verbatim would produce one tally
    /// row per worker in the fleet instead of one per cause. The endpoint rides the
    /// verbose line instead.
    ///
    /// Empty when there is nothing to explain, which every good outcome is: a state
    /// that says all there is to say carries no reason. `Refused` and `Discarded`
    /// are the two that need one, because each covers three different causes an
    /// operator fixes differently.
    ///
    /// Only tallied for a state the report prints, so the reason list and the state
    /// list always reconcile — see `FoldRecords`.
    std::string dispatchDetail;

    /// What to act on about `dispatchDetail`, when the cause alone does not say: the argument
    /// a worker would not take (in its own words), the flag this launcher would not send, the
    /// ceiling a translation unit exceeded. Empty when there is nothing more to say.
    ///
    /// **Recorded, never tallied** -- the one variable-text column on the dispatch axis. It is
    /// kept apart from `dispatchDetail` precisely so the tally stays one row per cause while
    /// the log still says WHICH flag, which is what an operator needs in order to act without
    /// `PACE_VERBOSE` or the node's counters. `AppendRecord` bounds it and strips control
    /// characters, since part of it is a peer's text.
    std::string dispatchSpecifics;

    // Phase breakdown of elapsedMs. A hit is not "cache latency": it also pays a
    // full preprocess to derive the key, so a slow hit needs these to attribute.
    std::uint64_t preprocessMs {}; ///< Deriving the key (preprocess + compiler id).
    std::uint64_t cacheMs {};      ///< Talking to the daemon (connect + transfer).

    /// Whether `preprocessMs`/`cacheMs` were actually recorded, as opposed to
    /// defaulted to zero because this record came from a log line written
    /// before those columns existed. Without this, a pre-upgrade hit would
    /// plot as a real zero-millisecond preprocess/cache sample rather than
    /// being left out of that histogram entirely.
    bool hasPhaseColumns {};

    /// Direct mode: validating the header manifest instead of preprocessing. When
    /// `directHit` is set, `preprocessMs` is zero because no preprocess ran — that
    /// substitution is the whole point, so the report separates the two.
    std::uint64_t directMs {};
    bool directHit {};

    /// Wall-clock time the invocation was recorded, as seconds since the Unix
    /// epoch. Zero means "unknown" — either a pre-upgrade log line (the column
    /// did not exist yet) or a caller that never set it — and is excluded from
    /// any time-bucketed view rather than plotted as an epoch-zero data point.
    std::uint64_t timestampUnixSeconds {};

    /// What the compile this invocation ran exited with: the code the build saw.
    ///
    /// Disengaged for a line from before the column existed, which is NOT a success -- it is a
    /// record that cannot say. The column exists because a fetch that failed and a compile that
    /// failed were one line in this log: a night of `cl.exe` killed from outside read, record by
    /// record, exactly like a cache that broke the build.
    std::optional<std::int32_t> exitCode;

    /// How long this compile waited for a compile slot on the fleet queue, in milliseconds.
    /// Disengaged when nothing queued it -- no reading, which is not a wait of zero.
    std::optional<std::uint64_t> queuedMs;

    /// The peak memory the compile used, children included, in bytes. Disengaged when it was
    /// not measured, which is not a compile that used none.
    std::optional<std::uint64_t> peakMemoryBytes;

    /// What defended a compile this launcher ran itself against memory: the local node's compile ceiling, the
    /// OOM-victim shim alone and why, or nothing (#1770). Disengaged when it ran none -- a hit, a dispatch -- and
    /// for a line from before the column, neither of which is a compile that ran undefended.
    std::optional<LocalDefenseReport> localDefense;
};

/// What reading the invocation log found.
struct LogReading
{
    std::vector<Record> records; ///< Every line this build could read, in log order.
    /// Lines skipped rather than read: a format version this build does not know -- a later
    /// launcher appending to the same log is what a rolling upgrade looks like -- or a line of
    /// the current version whose columns do not add up. Never read by position instead, which
    /// is how a newer line would be misread as an older one.
    std::uint64_t unreadable {};
};

/// When a record is written, from the injected wall clock.
/// @param clock The clock to read; production passes `core::platform::defaultSystemWallClock()`.
/// @return Seconds since the Unix epoch; `Record::timestampUnixSeconds`.
[[nodiscard]] std::uint64_t RecordTimestamp(core::platform::IWallClock const& clock) noexcept;

/// Append one record to the per-user log, creating it on first use.
///
/// Every compile is its own short-lived process, so aggregation cannot live in
/// memory: each invocation appends a single line and the reporting path folds
/// them. Failures are swallowed — statistics must never break a build.
/// @param record The invocation to record.
void AppendRecord(Record const& record);

/// The launcher's per-user state directory, created on demand.
///
/// `%LOCALAPPDATA%/pace-cc` on Windows; `$XDG_STATE_HOME/pace-cc` or
/// `~/.local/state/pace-cc` elsewhere. Empty when none can be resolved,
/// which every caller must treat as "do not persist" rather than as an error:
/// nothing kept here is required for a correct build.
///
/// Exposed rather than private to the statistics log because it is no longer only
/// the log's: the toolchain-fingerprint cache lives here too. Two copies of the
/// platform `#if` would be two places for the location to drift, and a cache
/// written to one path and read from another is a cache that silently never hits.
[[nodiscard]] std::filesystem::path StateDirectory();

/// Absolute path of the log file (%LOCALAPPDATA%/pace-cc/invocations.log on
/// Windows, $XDG_STATE_HOME or ~/.local/state equivalent elsewhere). Empty when
/// no suitable directory can be resolved.
[[nodiscard]] std::string LogPath();

/// Fold the log into a human-readable report: totals plus a per-group
/// breakdown, hit rate, latency distributions, the fall-back reasons, and the
/// translation units that never hit.
/// @param groupFilter When non-empty, report only this prefetch group.
/// @param color Whether to emit ANSI SGR escapes; see StdoutSupportsColor.
/// @return The formatted report, or an explanatory line when the log is absent.
[[nodiscard]] std::string FormatReport(std::string_view groupFilter, UsageColor color = UsageColor::Plain);

/// Read every record from the log, applying the same prefetch group filter and
/// tolerance for short (pre-upgrade) lines that `FormatReport` does.
///
/// Exposed separately from `FormatReport` so a caller that wants the raw
/// records — the HTML report's trend chart, or a test — does not have to
/// scrape them back out of formatted text.
/// @param groupFilter When non-empty, return only this prefetch group's records.
/// @return The parsed records, in file order. Empty when the log is absent
///         or empty.
[[nodiscard]] std::vector<Record> ParseLog(std::string_view groupFilter);

/// `ParseLog`, and how many lines it could not read.
/// @param groupFilter When non-empty, only records of this prefetch group.
/// @return What was read, and what was skipped.
[[nodiscard]] LogReading ReadLog(std::string_view groupFilter);

/// Render the same data as `FormatReport`, as a self-contained HTML dashboard
/// (inline CSS/JS, no network dependency): headline hit rate, per-outcome
/// tallies, a hit-rate-over-time trend, latency histograms, ranked fall-back
/// reasons, a per-group comparison table, and the translation units that
/// never hit.
/// @param groupFilter When non-empty, report only this prefetch group.
/// @return The complete HTML document, or an explanatory plain-text line when
///         the log is absent (mirroring `FormatReport`'s empty-log message).
[[nodiscard]] std::string FormatHtmlReport(std::string_view groupFilter);

/// Delete the log. @return True when the log is gone afterwards.
[[nodiscard]] bool ResetLog();

} // namespace Pace::Cc
