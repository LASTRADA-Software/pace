// SPDX-License-Identifier: Apache-2.0
//
// Tests for the invocation log and its report renderer.
//
// The log location is resolved from the environment (XDG_STATE_HOME on POSIX,
// LOCALAPPDATA on Windows), which is the seam these tests use: each test points
// it at a throwaway directory so the developer's real statistics are never read
// or written.

#include "Stats.hpp"

#include <Pace/Core/EnumTable.hpp>
#include <Pace/Core/Utf8.hpp>
#include <Pace/Platform/Environment.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <tests/ScratchPath.hpp>
#include <tests/Unwrap.hpp>

#if defined(_WIN32)
    #include <windows.h>
#else
    #include <unistd.h>
#endif

using namespace Pace::Cc;

namespace
{

/// Redirects the statistics log into a temporary directory for one test, and
/// restores the previous environment afterwards.
class ScopedStateDir
{
  public:
    ScopedStateDir()
    {
        // The directory is the shared helper's job, which this file's own comment
        // used to explain at length. The explanation moved with it -- three later
        // test files reintroduced exactly that bug while the fix sat here as a
        // private helper, and a fifth reintroduced it because the shared version
        // was somewhere it could not include from.
        _previous = Current();
        Set(_scratch.Path().string());
        static_cast<void>(ResetLog()); // start from a known-empty log
    }

    ~ScopedStateDir()
    {
        // Only the environment: the directory goes with `_scratch`, and it must
        // go AFTER this, which member order already guarantees.
        if (_previous.has_value())
            Set(*_previous);
        else
            Unset();
    }

    ScopedStateDir(ScopedStateDir const&) = delete;
    ScopedStateDir& operator=(ScopedStateDir const&) = delete;
    ScopedStateDir(ScopedStateDir&&) = delete;
    ScopedStateDir& operator=(ScopedStateDir&&) = delete;

  private:
    Pace::Testing::ScratchDirectory _scratch { "pace-cc-test" };

#if defined(_WIN32)
    static constexpr char const* VariableName = "LOCALAPPDATA";
#else
    static constexpr char const* VariableName = "XDG_STATE_HOME";
#endif

    [[nodiscard]] static std::optional<std::string> Current()
    {
        // The tree's one environment reader, which the launcher compiles in: `std::getenv` is
        // deprecated under the MSVC CRT, and clang-cl's analyser rejects it there.
        return Pace::ReadEnvironmentVariable(VariableName);
    }

    static void Set(std::string const& value)
    {
#if defined(_WIN32)
        static_cast<void>(::_putenv_s(VariableName, value.c_str()));
#else
        static_cast<void>(::setenv(VariableName, value.c_str(), 1));
#endif
    }

    static void Unset()
    {
#if defined(_WIN32)
        static_cast<void>(::_putenv_s(VariableName, ""));
#else
        static_cast<void>(::unsetenv(VariableName));
#endif
    }

    std::optional<std::string> _previous;
};

/// Build a record with the fields these tests care about.
[[nodiscard]] Record MakeRecord(Outcome outcome, std::string prefetchGroup, std::string source, std::uint64_t elapsedMs)
{
    Record record;
    record.outcome = outcome;
    record.prefetchGroup = std::move(prefetchGroup);
    record.source = std::move(source);
    record.elapsedMs = elapsedMs;
    return record;
}

/// Build a miss carrying one dispatch state and reason.
[[nodiscard]] Record MakeDispatchRecord(DispatchOutcome dispatch, std::string_view detail, std::string_view source)
{
    auto record = MakeRecord(Outcome::Miss, "main", std::string { source }, 900);
    record.dispatch = dispatch;
    record.dispatchDetail = detail;
    return record;
}

/// Append `count` identical such records.
///
/// Every distribution case sets up this way and they differed only in the count, the
/// state and the reason — the copy-paste-differing-by-a-constant the guidelines name
/// outright. Folded here, the assertion is the visible part of each case again.
void AppendDispatchRecords(int count,
                           DispatchOutcome dispatch,
                           std::string_view detail = {},
                           std::string_view source = "a.cpp")
{
    for ([[maybe_unused]] auto const i: std::views::iota(0, count))
        AppendRecord(MakeDispatchRecord(dispatch, detail, source));
}

/// Write one raw log line, for the shapes `AppendRecord` cannot produce: a
/// pre-upgrade line, and a line written by a build newer than this one.
void AppendRawLine(std::string_view line)
{
    std::ofstream out { LogPath(), std::ios::binary | std::ios::app };
    out << line << '\n';
}

} // namespace

TEST_CASE("ToStringView names every outcome by its token")
{
    CHECK(ToStringView(Outcome::Hit) == "HIT");
    CHECK(ToStringView(Outcome::Miss) == "MISS");
    CHECK(ToStringView(Outcome::Uncacheable) == "UNCACHEABLE");
    CHECK(ToStringView(Outcome::Unavailable) == "UNAVAILABLE");
    CHECK(ToStringView(Outcome::VerifyMismatch) == "VERIFY-MISMATCH");
    CHECK(ToStringView(Outcome::InputsMoved) == "INPUTS-MOVED");
    CHECK(ToStringView(Outcome::StoreFailed) == "STORE-FAILED");
    CHECK(ToStringView(Outcome::Stale) == "STALE");
    CHECK(ToStringView(Outcome::VerifyCrossCheckout) == "VERIFY-CROSS-CHECKOUT");
    CHECK(ToStringView(Outcome::VerifyFailed) == "VERIFY-FAILED");
}

TEST_CASE("Every outcome reads back from the log as itself", "[stats][1650]")
{
    // Listed by hand: `Outcome` has no trailing `Last`, so `Enumerators<Outcome>()` cannot walk
    // it, and giving it one would add an arm to every exhaustive switch over it for a value no
    // record carries. `Unavailable` is last on purpose -- it is also what an unknown token reads
    // back as, so a token the parser lost would pass for it; every other entry cannot.
    ScopedStateDir const scoped;
    constexpr std::array outcomes {
        Outcome::Hit,         Outcome::Miss,  Outcome::Uncacheable,  Outcome::VerifyMismatch,      Outcome::InputsMoved,
        Outcome::StoreFailed, Outcome::Stale, Outcome::VerifyFailed, Outcome::VerifyCrossCheckout, Outcome::Unavailable
    };
    for (auto const outcome: outcomes)
        AppendRecord(MakeRecord(outcome, "main", std::string { ToStringView(outcome) } + ".cpp", 10));
    auto const records = ParseLog("");
    REQUIRE(records.size() == outcomes.size());
    for (auto const index: std::views::iota(std::size_t { 0 }, outcomes.size()))
    {
        INFO("record " << index << " written as " << ToStringView(outcomes.at(index)));
        CHECK(records.at(index).outcome == outcomes.at(index));
    }
}

TEST_CASE("A hit the verifier rejected is recorded as its own outcome and never as a hit")
{
    // The verifier compiles to the SAME output path, so on a mismatch the build links the
    // fresh object: the cache's was wrong. Recording that as a HIT counted every wrong
    // object the verifier caught as a success.
    CHECK(OutcomeOfServedHit(HitVerdict::Mismatched) == Outcome::VerifyMismatch);
    // A fresh compile that FAILED is evidence against the entry, never an inconclusive hit (#1707).
    CHECK(OutcomeOfServedHit(HitVerdict::FreshCompileFailed) == Outcome::VerifyFailed);
    // Every other verdict leaves the served object where the build uses it.
    for (auto const verdict:
         { HitVerdict::NotChecked, HitVerdict::Matched, HitVerdict::Inconclusive, HitVerdict::Unsupported })
        CHECK(OutcomeOfServedHit(verdict) == Outcome::Hit);
}

TEST_CASE("A rejected hit round-trips through the log as itself")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::VerifyMismatch, "main", "a.cpp", 10));
    auto const records = ParseLog("");
    REQUIRE(records.size() == 1);
    CHECK(records.front().outcome == Outcome::VerifyMismatch);
}

TEST_CASE("FormatReport names wrong objects and rates the cache against them")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::Miss, "main", "b.cpp", 200));
    AppendRecord(MakeRecord(Outcome::VerifyMismatch, "main", "c.cpp", 400));

    auto const report = FormatReport("");
    CHECK(report.contains("compiles     : 3"));
    // The cache ANSWERED all three, one of them wrongly, so the rate is one of three --
    // not one of two, which is what leaving the wrong object out of the denominator reads.
    CHECK(report.contains("33.3% of 3 cacheable"));
    CHECK(report.contains("wrong object : 1"));
    CHECK(report.contains("WRONG OBJECT SERVED"));

    auto const html = FormatHtmlReport("");
    CHECK(html.contains("wrong objects"));
}

TEST_CASE("A report with no rejected hit says nothing about wrong objects")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));
    CHECK_FALSE(FormatReport("").contains("wrong object"));
    CHECK_FALSE(FormatHtmlReport("").contains("wrong objects"));
}

TEST_CASE("A compile an edit raced is recorded under its own token and reads back as itself", "[stats][1650]")
{
    CHECK(ToStringView(Outcome::InputsMoved) == "INPUTS-MOVED");

    // An unknown token reads back as `Unavailable`, so a parser that never learnt this one
    // would turn an editor's save into an outage on the report.
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::InputsMoved, "main", "moved.cpp", 300));
    auto const records = ParseLog("");
    REQUIRE(records.size() == 1);
    CHECK(records.front().outcome == Outcome::InputsMoved);
}

TEST_CASE("FormatReport counts a compile an edit raced and names its source", "[stats][1650]")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::InputsMoved, "main", "moved.cpp", 300));

    auto const report = FormatReport("");
    CHECK(report.contains("compiles     : 2"));
    // A REQUIRE: a record read back as `Unavailable` (what an unknown token parses as) fails
    // exactly four of the checks below, and on Catch2 3.6.0 a case failing exactly four assertions
    // exited 4, which ctest scored as SKIPPED (`SKIP_RETURN_CODE 4`, #1128). Stopping here makes
    // that regression one failure, a red.
    REQUIRE(report.contains("inputs moved : 1"));
    // Asked of the cache and not a hit, so it is in the denominator: one of two.
    CHECK(report.contains("50.0% of 2 cacheable"));
    CHECK_FALSE(report.contains("unavailable"));
    CHECK(report.contains("never cached"));
    CHECK(report.contains("moved.cpp"));

    auto const html = FormatHtmlReport("");
    CHECK(html.contains("inputs moved"));
}

TEST_CASE("A day's hit rate on the trend counts a compile an edit raced as asked of the cache", "[stats][1650]")
{
    ScopedStateDir const scoped;
    for (auto const outcome: { Outcome::Hit, Outcome::InputsMoved })
    {
        auto record = MakeRecord(outcome, "main", "a.cpp", 10);
        record.timestampUnixSeconds = 1'700'000'000; // both on one day
        AppendRecord(record);
    }
    // One point at 50%: x = the left pad, y = top pad + half the plot height. Counted as a
    // compile the cache was not asked for, the day would read 100% (cy="14.0").
    CHECK(FormatHtmlReport("").contains(R"(<circle class="trend-point" cx="26.0" cy="94.0" r="3"/>)"));
}

TEST_CASE("A group's hit rate on the HTML report counts a compile an edit raced as asked of the cache", "[stats][1650]")
{
    // The per-group row reads the same denominator as the headline (`Tally::Servable`): one HIT
    // and one INPUTS-MOVED is 50%. Hits over hits-plus-misses -- a second definition -- read 100%.
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "alpha", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::InputsMoved, "alpha", "moved.cpp", 300));
    AppendRecord(MakeRecord(Outcome::Hit, "beta", "b.cpp", 10)); // a second group shows the table

    auto const html = FormatHtmlReport("");
    CHECK(html.contains(R"html(alpha</td><td>2</td><td style="color:var(--hit)">50.0%</td>)html"));
    CHECK(html.contains(R"(<div class="bar-fill" style="width:50.0%">)"));
    CHECK_FALSE(html.contains(R"html(alpha</td><td>2</td><td style="color:var(--hit)">100.0%</td>)html"));
}

TEST_CASE("A report with no raced compile says nothing about moved inputs", "[stats][1650]")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));
    CHECK_FALSE(FormatReport("").contains("inputs moved"));
    CHECK_FALSE(FormatHtmlReport("").contains("inputs moved"));
}

TEST_CASE("RecordingFor names what an operator reads for each dispatch status")
{
    // The bridge between the two enumerations, asserted rather than assumed.
    // `RowsInEnumeratorOrder` proves that table is TOTAL, never that it is RIGHT:
    // swap the declined and unreachable rows and every static assertion still passes
    // while an operator is sent to look at the network for a fleet that was merely
    // busy. Only a test tells those apart -- which is why the table had to leave
    // `main.cpp`, a file in no test target.
    // The cause is ignored for every status but `Declined`, so these name one and it
    // must not show through.
    constexpr auto Any = DeclineCause::NoToolchain;

    CHECK(RecordingFor(DispatchStatus::Compiled, Any).outcome == DispatchOutcome::Dispatched);
    CHECK(RecordingFor(DispatchStatus::Compiled, Any).reason.empty());

    CHECK(RecordingFor(DispatchStatus::Declined, Any).outcome == DispatchOutcome::Declined);

    CHECK(RecordingFor(DispatchStatus::Unavailable, Any).outcome == DispatchOutcome::Unreachable);
    CHECK(RecordingFor(DispatchStatus::Unavailable, Any).reason == "the fleet could not be reached");

    // A state and no reason: the cache axis already carries #280's sentence, and one
    // report must not print it under two headings.
    CHECK(RecordingFor(DispatchStatus::Mismatched, Any).outcome == DispatchOutcome::Mismatched);
    CHECK(RecordingFor(DispatchStatus::Mismatched, Any).reason.empty());
}

TEST_CASE("Every kind of decline is tallied under a reason of its own")
{
    // The acceptance #618 turns on, and the ARRANGEMENT is the case. Every one of
    // these is `DispatchStatus::Declined` with `DispatchOutcome::Declined`, so a
    // section per cause asserting either of those passes on the build this ticket is
    // about -- the one where all of them read "the fleet declined this compile".
    // What distinguishes them is the tally reason, so every reason is collected and
    // compared against every other rather than checked one at a time.
    //
    // They are the tally KEY (`Stats.cpp`'s `dispatchReasons` map), so two causes
    // sharing a string would silently merge into one row in `--show-stats` -- which
    // is the defect, one layer along, and is invisible to any assertion that only
    // looks at one cause.
    std::vector<std::string_view> reasons;
    for (auto const cause: Pace::Enumerators<DeclineCause>())
    {
        auto const recording = RecordingFor(DispatchStatus::Declined, cause);

        // Every cause stays a decline: the second field says WHICH, never whether.
        CHECK(recording.outcome == DispatchOutcome::Declined);
        // And every one has words. An empty reason is a cause that prints no line
        // under "why distribution did not help", which is the silence the ticket is.
        CHECK_FALSE(recording.reason.empty());
        reasons.push_back(recording.reason);
    }

    REQUIRE(reasons.size() == Pace::EnumeratorCount<DeclineCause>);

    // The discrimination itself. Each assertion above holds for a build that answers
    // one sentence for all of them; only this one rejects it.
    auto distinct = reasons;
    std::ranges::sort(distinct);
    auto const duplicates = std::ranges::unique(distinct);
    distinct.erase(duplicates.begin(), duplicates.end());
    CHECK(distinct.size() == reasons.size());

    // And the three the ticket names arrive differently from each other, spelled out
    // rather than left to the set comparison -- these are the three remedies an
    // operator actually chooses between, and a future edit that merged any pair
    // would still satisfy a count.
    auto const noWorker = RecordingFor(DispatchStatus::Declined, DeclineCause::NoToolchain).reason;
    auto const noCapacity = RecordingFor(DispatchStatus::Declined, DeclineCause::NoCapacity).reason;
    auto const refused = RecordingFor(DispatchStatus::Declined, DeclineCause::WorkerRefused).reason;
    CHECK(noWorker != noCapacity);
    CHECK(noCapacity != refused);
    CHECK(noWorker != refused);

    // Duplicate suppression is not a fault and must not read as one: it is the
    // system working, and tallied beside "no machine serves your compiler" it looks
    // like a fleet in trouble.
    CHECK(RecordingFor(DispatchStatus::Declined, DeclineCause::AlreadyBuilding).reason != noWorker);
}

TEST_CASE("A refusal code this launcher does not know is not reported as one it does")
{
    // `Unrecognised` is reachable only from a peer NEWER than this launcher, because
    // `DeclineCausesAreTotal` requires a row for every code this build's own wire
    // header knows. So the guard is that an unknown byte does not land on a real
    // cause -- reported as, say, `NoCapacity`, it would send an operator to buy
    // machines because a newer fleet said something this build cannot read.
    constexpr auto FromTheFuture = static_cast<Pace::CompileCacheWire::ErrorCode>(0xFE);
    CHECK(DeclineCauseFor(FromTheFuture) == DeclineCause::Unrecognised);

    // And a code it DOES know is classified, or the guard above would pass on a
    // build that answered `Unrecognised` for everything.
    CHECK(DeclineCauseFor(Pace::CompileCacheWire::ErrorCode::NoWorker) == DeclineCause::NoToolchain);
    CHECK(DeclineCauseFor(Pace::CompileCacheWire::ErrorCode::NoCapacity) == DeclineCause::NoCapacity);
}

TEST_CASE("ToStringView names every dispatch token")
{
    // The write half; the read half is `ParseLog`, below. One table serves both,
    // because a token written in one spelling and read back in another loses the
    // whole axis silently -- every record decodes as `Unknown` and the report says
    // nothing, which is indistinguishable from a build that never dispatched.
    CHECK(ToStringView(DispatchOutcome::Unknown) == "UNKNOWN");
    CHECK(ToStringView(DispatchOutcome::NotConfigured) == "NOT_CONFIGURED");
    CHECK(ToStringView(DispatchOutcome::SwitchedOff) == "SWITCHED_OFF");
    CHECK(ToStringView(DispatchOutcome::NotAttempted) == "NOT_ATTEMPTED");
    CHECK(ToStringView(DispatchOutcome::Refused) == "REFUSED");
    CHECK(ToStringView(DispatchOutcome::Declined) == "DECLINED");
    CHECK(ToStringView(DispatchOutcome::Unreachable) == "UNREACHABLE");
    CHECK(ToStringView(DispatchOutcome::Mismatched) == "MISMATCHED");
    CHECK(ToStringView(DispatchOutcome::Discarded) == "DISCARDED");
    CHECK(ToStringView(DispatchOutcome::Dispatched) == "DISPATCHED");
}

TEST_CASE("AppendRecord round-trips the dispatch axis through ParseLog")
{
    ScopedStateDir const scoped;
    auto record = MakeRecord(Outcome::Miss, "main", "a.cpp", 900);
    record.dispatch = DispatchOutcome::Unreachable;
    record.dispatchDetail = "the fleet could not be reached";
    AppendRecord(record);

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().dispatch == DispatchOutcome::Unreachable);
    CHECK(entries.front().dispatchDetail == "the fleet could not be reached");
    // The cache axis is untouched by any of this: the daemon answered honestly and
    // the object was compiled locally and stored, so the compile really was a miss.
    CHECK(entries.front().outcome == Outcome::Miss);
}

TEST_CASE("The log names the argument a worker refused, beside a tally that stays one row per cause")
{
    // What an operator needs to ACT on a refused argument is which argument, and until this
    // column existed it reached only a `PACE_VERBOSE` line: the log said "declined" with
    // a cause, and naming the flag took the node's counters and a bisection of a command line.
    ScopedStateDir const scoped;
    for (auto const* flag: { "-external:W0", "-fanalyzer" })
    {
        auto record = MakeDispatchRecord(DispatchOutcome::Declined,
                                         RecordingFor(DispatchStatus::Declined, DeclineCause::ArgumentRefused).reason,
                                         "a.cpp");
        record.dispatchSpecifics = std::format("argument {} is not on this worker's accepted-flag list", flag);
        AppendRecord(record);
    }

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].dispatchSpecifics == "argument -external:W0 is not on this worker's accepted-flag list");
    CHECK(entries[1].dispatchSpecifics == "argument -fanalyzer is not on this worker's accepted-flag list");

    // And the tally did NOT split by argument: two flags, one cause, one row.
    auto const report = FormatReport("");
    CHECK(report.contains("2x  a worker would not take an argument of this compile"));
    CHECK_FALSE(report.contains("-external:W0"));
}

TEST_CASE("The specifics column is a peer's text made safe for one log line")
{
    // Part of this column is a worker's message, arriving verbatim. A tab in it would split
    // the line into columns this build never wrote -- read back, the specifics would be cut at
    // the tab and the rest dropped -- and an escape sequence would reach a terminal.
    ScopedStateDir const scoped;
    auto record = MakeDispatchRecord(DispatchOutcome::Declined, "a reason", "a.cpp");
    record.dispatchSpecifics = std::string { "argument -x\tspliced\x1b[31m" } + std::string(1000, 'y');
    AppendRecord(record);

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 1);
    auto const& specifics = entries.front().dispatchSpecifics;
    CHECK(specifics.starts_with("argument -x spliced [31m"));
    CHECK(std::ranges::none_of(specifics, [](char c) { return static_cast<unsigned char>(c) < 0x20; }));
    // Bounded, and marked as cut rather than silently shortened.
    CHECK(specifics.size() < 400);
    CHECK(specifics.ends_with("..."));
}

TEST_CASE("The specifics column is cut between characters and holds no C1 control")
{
    // The launcher's own specifics carry a client's text -- a path under a user directory is
    // routinely not ASCII -- so the cap falls inside a character whenever one straddles it, and a
    // byte cut leaves half of it: a log that no longer decodes as UTF-8. And U+009B is a whole CSI
    // to a terminal reading UTF-8, which a C0-only filter lets through.
    ScopedStateDir const scoped;
    auto record = MakeDispatchRecord(DispatchOutcome::Declined, "a reason", "a.cpp");
    // 319 ASCII bytes and then a two-byte U+00FC (C3 BC): the character occupies bytes 319 and
    // 320, so a cut after byte 320 keeps its lead byte and drops its continuation.
    constexpr std::size_t AsciiBeforeStraddle = 319;
    std::string const straddling = "\xc3\xbc";
    record.dispatchSpecifics = std::string(AsciiBeforeStraddle, 'p') + straddling + std::string(100, 'q');
    // U+009B (C2 9B), a lone FF, and a two-byte U+00E9 (C3 A9) that must survive untouched.
    auto csi = MakeDispatchRecord(DispatchOutcome::Declined, "a reason", "b.cpp");
    csi.dispatchSpecifics = "argument -a\xc2\x9b"
                            "31m-b and \xff a lone byte, and caf\xc3\xa9 kept";
    AppendRecord(record);
    AppendRecord(csi);

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 2);
    auto const& cut = entries[0].dispatchSpecifics;
    CHECK(Pace::IsValidUtf8(cut));
    // The whole character went rather than half of it, and the cut is still marked.
    CHECK(cut == std::string(AsciiBeforeStraddle, 'p') + "...");

    auto const& reduced = entries[1].dispatchSpecifics;
    CHECK(Pace::IsValidUtf8(reduced));
    CHECK_FALSE(reduced.contains("\xc2\x9b"));
    CHECK(reduced == "argument -a 31m-b and ? a lone byte, and caf\xc3\xa9 kept");
}

TEST_CASE("A log line from before the specifics column says nothing about an argument")
{
    // Thirteen fields: the dispatch axis, and no specifics. Absent must read as empty rather
    // than as whatever the next line's fields would shift into place.
    ScopedStateDir const scoped;
    AppendRawLine("MISS\tmain\t0\t10\ta.cpp\t\t0\t0\t0\t0\t1700000000\tDECLINED\tthe worker refused the job");

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().dispatch == DispatchOutcome::Declined);
    CHECK(entries.front().dispatchDetail == "the worker refused the job");
    CHECK(entries.front().dispatchSpecifics.empty());
}

TEST_CASE("Only a decline hands its peer's words to the log")
{
    // `main.cpp` copies whatever this answers into the record, so the choice is asserted here.
    auto declined = DispatchResult {};
    declined.status = DispatchStatus::Declined;
    declined.decline = DeclineCause::ArgumentRefused;
    declined.refusal = "argument -external:W0 is not on this worker's accepted-flag list";
    declined.detail = "worker:6676 refused the job: rejected (worker-rejected-argument): ...";
    CHECK(SpecificsFor(declined) == declined.refusal);

    // An unreachable fleet's text names an endpoint and is the verbose line's business, and a
    // compile that ran has nothing to act on -- even carrying a stale refusal field.
    auto unreachable = declined;
    unreachable.status = DispatchStatus::Unavailable;
    CHECK(SpecificsFor(unreachable).empty());
    auto compiled = declined;
    compiled.status = DispatchStatus::Compiled;
    CHECK(SpecificsFor(compiled).empty());
}

TEST_CASE("A decline records its peer's words only where they name what to act on")
{
    // `DeclinedBy` copies the peer's message into `refusal` for EVERY decline, so which ones reach
    // the log is this row's decision. An exhausted redirect chain's message is the last leader's
    // endpoint -- peer text, naming a machine the verbose line already names -- and must not.
    auto declined = DispatchResult {};
    declined.status = DispatchStatus::Declined;
    declined.refusal = "leader-7.example:6674";

    declined.decline = DeclineCause::NoLeader;
    CHECK(SpecificsFor(declined).empty());
    declined.decline = DeclineCause::ProtocolMismatch;
    CHECK(SpecificsFor(declined).empty());

    // The rows whose words ARE the remedy: the argument, the ceiling, what one machine could not do.
    for (auto const cause: { DeclineCause::ArgumentRefused, DeclineCause::TooLarge, DeclineCause::WorkerRefused })
    {
        declined.decline = cause;
        INFO("cause " << static_cast<int>(cause));
        CHECK(SpecificsFor(declined) == declined.refusal);
    }

    // The launcher's own refusal names the argument it would not send.
    auto denied = DispatchResult {};
    denied.status = DispatchStatus::DeniedHere;
    denied.refusal = "argument -Xclang is one no worker passes to a compiler";
    CHECK(SpecificsFor(denied) == denied.refusal);

    // A cause this build cannot name says nothing, as `RecordingFor` answers it.
    declined.decline = DeclineCause::Last;
    CHECK(SpecificsFor(declined).empty());
}

TEST_CASE("A build whose every dispatch failed says so rather than reading as an ordinary miss rate")
{
    // The whole of #427. What a launcher pointed at a fleet it cannot reach records
    // is a run of perfectly honest MISSes -- the cache answered, the local compiler
    // ran, the object was stored. Before the dispatch axis existed that was the
    // ENTIRE record: the report showed a normal miss rate and said nothing at all
    // about distribution unless somebody happened to have PACE_VERBOSE set.
    ScopedStateDir const scoped;
    AppendDispatchRecords(5, DispatchOutcome::Unreachable, "the fleet could not be reached");

    auto const report = FormatReport("");
    CHECK(report.contains("misses       : 5")); // the cache axis still reads honestly
    CHECK(report.contains("distribution"));
    CHECK(report.contains("unreachable"));
    // Zero dispatched is PRINTED rather than dropped: a fleet that dispatched
    // nothing is exactly what this section exists to make visible, and an omitted
    // line would read as "no data" instead of as "none". Asserted through the rate,
    // which only the dispatched line can emit.
    CHECK(report.contains("0.0% of 5 asked of the fleet"));
    CHECK(report.contains("5x  the fleet could not be reached"));
}

TEST_CASE("A launcher with no scheduler reports no fleet rather than a failed one")
{
    // The `NoUpstream` guard, in a new place. An absence counted as an event made a
    // node with no shared cache report a 100% upstream failure rate; a launcher with
    // no PACE_SCHEDULER must not report a 100% dispatch failure rate. It has no
    // fleet, so the section does not exist for it.
    ScopedStateDir const scoped;
    AppendDispatchRecords(4, DispatchOutcome::NotConfigured);

    auto const report = FormatReport("");
    CHECK(report.contains("misses       : 4"));
    CHECK_FALSE(report.contains("distribution"));
    CHECK_FALSE(report.contains("asked of the fleet"));
}

TEST_CASE("A launcher with distribution switched off says so, and rates no fleet")
{
    // #1745: PACE_DISTRIBUTE=off is the operator's choice, recorded apart from a fleet nobody set up --
    // printed, so `--show-stats` shows why nothing was dispatched, and never in the denominator.
    ScopedStateDir const scoped;
    AppendDispatchRecords(3, DispatchOutcome::SwitchedOff);

    auto const report = FormatReport("");
    CHECK(report.contains("distribution"));
    CHECK(report.contains("switched off"));
    CHECK(report.contains("of 0 asked of the fleet"));
}

TEST_CASE("A pre-upgrade log line makes no claim about the operator's fleet")
{
    // Eleven tab-separated fields: the shape written before the dispatch columns
    // existed. Decoding the absence as `NotConfigured` would turn a missing column
    // into an assertion that this machine has no fleet -- and decoding it as any
    // other state would invent a dispatch that was never recorded. `Unknown` is
    // neither, so the section stays absent.
    ScopedStateDir const scoped;
    AppendRawLine("MISS\tmain\t0\t10\ta.cpp\t\t0\t0\t0\t0\t1700000000");

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().dispatch == DispatchOutcome::Unknown);
    CHECK(entries.front().dispatchDetail.empty());
    CHECK_FALSE(FormatReport("").contains("distribution"));
}

TEST_CASE("A dispatch token this build does not know decodes as unknown rather than as a fleet state")
{
    // A line written by a LATER build. Guessing at it would be a claim about a fleet
    // made from a word this build cannot interpret.
    ScopedStateDir const scoped;
    AppendRawLine("MISS\tmain\t0\t10\ta.cpp\t\t0\t0\t0\t0\t1700000000\tQUARANTINED\tsomething new");

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().dispatch == DispatchOutcome::Unknown);
}

TEST_CASE("A reason this build cannot account for is not ranked under a state it does not have")
{
    // Two launcher versions appending to one log is what a rolling upgrade looks
    // like. The newer one writes a state this build does not know, which is counted
    // nowhere -- so its REASON must not be ranked either, or the report prints a
    // sentence under "why distribution did not help" with no state line accounting
    // for it, and the two lists stop reconciling. A claim about a fleet, assembled
    // from a word this build cannot read.
    ScopedStateDir const scoped;
    AppendDispatchRecords(1, DispatchOutcome::Unreachable, "the fleet could not be reached");
    AppendRawLine("MISS\tmain\t0\t10\tb.cpp\t\t0\t0\t0\t0\t1700000000\tQUARANTINED\tthe fleet was quarantined");

    auto const report = FormatReport("");
    // The known record still reports normally, so the section IS rendered -- which
    // is what makes this test able to fail at all.
    CHECK(report.contains("1x  the fleet could not be reached"));
    CHECK_FALSE(report.contains("the fleet was quarantined"));
}

TEST_CASE("Naming the enumerator count does not read past either table")
{
    // `Last` is an ordinary enumerator as far as the language is concerned, so the
    // in-range promise on these two is prose and nothing else. Both answer `Unknown`
    // -- an unnameable state is the same situation as a token from a later build,
    // reached from the other side -- and the token round-trips to it.
    CHECK(ToStringView(DispatchOutcome::Last) == "UNKNOWN");
    CHECK(RecordingFor(DispatchStatus::Last, DeclineCause::NoToolchain).outcome == DispatchOutcome::Unknown);
    CHECK(RecordingFor(DispatchStatus::Last, DeclineCause::NoToolchain).reason.empty());

    // The same promise on the CAUSE, which is a second unnameable value reached the
    // same way. It stays a decline -- the status is nameable and says so -- and its
    // reason is the one that claims least, rather than whichever row `Last` would
    // have indexed past the table into.
    auto const unnameable = RecordingFor(DispatchStatus::Declined, DeclineCause::Last);
    CHECK(unnameable.outcome == DispatchOutcome::Declined);
    CHECK(unnameable.reason == RecordingFor(DispatchStatus::Declined, DeclineCause::Unrecognised).reason);
}

TEST_CASE("A dispatch reason is never ranked beside a cache reason")
{
    // Two axes, two lists. A compile can miss the cache AND fail to dispatch, and an
    // operator fixes those in two different places -- ranked together, a fleet
    // failure would appear in the list somebody reads to decide whether the daemon
    // is healthy.
    ScopedStateDir const scoped;
    auto record = MakeRecord(Outcome::Unavailable, "main", "a.cpp", 5);
    record.detail = "connect failed";
    record.dispatch = DispatchOutcome::Declined;
    record.dispatchDetail = "no worker serves this toolchain";
    AppendRecord(record);

    auto const report = FormatReport("");
    auto const cacheHeading = report.find("fall-back reasons");
    auto const fleetHeading = report.find("why distribution did not help");
    REQUIRE(cacheHeading != std::string::npos);
    REQUIRE(fleetHeading != std::string::npos);
    CHECK(report.find("connect failed") < fleetHeading);
    CHECK(report.find("no worker serves this toolchain") > fleetHeading);
}

TEST_CASE("A crossed reply is ranked once, not once per axis")
{
    // #280's sentence belongs to the CACHE axis, where the rulebook puts it: the
    // outcome stays an honest MISS carrying that reason. The dispatch axis names the
    // same event with a state of its own, so it carries no reason -- printing the
    // identical sentence under two headings of one report reads as two events.
    ScopedStateDir const scoped;
    auto record = MakeRecord(Outcome::Miss, "main", "a.cpp", 900);
    record.detail = "a worker answered about a different compile";
    record.dispatch = DispatchOutcome::Mismatched;
    AppendRecord(record);

    auto const report = FormatReport("");
    CHECK(report.contains("crossed reply"));
    // Exactly one ranking line for it, under the cache heading.
    auto const first = report.find("1x  a worker answered about a different compile");
    REQUIRE(first != std::string::npos);
    CHECK(report.find("1x  a worker answered about a different compile", first + 1) == std::string::npos);
    CHECK(first < report.find("distribution"));
}

TEST_CASE("A refusal on this machine is not reported as the fleet declining")
{
    // `Refused` never asked the fleet, so it is excluded from the denominator the
    // dispatch rate is taken over. Counted as an attempt it would blame a fleet for
    // a command line this launcher would not send in the first place.
    ScopedStateDir const scoped;
    AppendDispatchRecords(3, DispatchOutcome::Refused, "the command line is not dispatchable");
    AppendDispatchRecords(1, DispatchOutcome::Dispatched, {}, "b.cpp");

    auto const report = FormatReport("");
    CHECK(report.contains("refused here"));
    // One asked, one dispatched: the three refusals are not in the denominator.
    CHECK(report.contains("100.0% of 1 asked of the fleet"));
}

TEST_CASE("A fleet whose every result was thrown away does not headline as fully dispatched")
{
    // A worker ran the compiler and the client kept nothing. That is `Discarded` and
    // NOT `Dispatched` with an explanatory string, because the reports rate
    // `Dispatched` against what was asked: as a reason on `Dispatched` this reads
    // "100.0% of 2 asked of the fleet" -- a green headline over two compiles done
    // twice, with the contradiction demoted to a free-text tally underneath. That is
    // #427's own defect one layer in, so the state carries it.
    ScopedStateDir const scoped;
    AppendDispatchRecords(2, DispatchOutcome::Discarded, "a worker compile failed and was retried locally");

    auto const report = FormatReport("");
    CHECK(report.contains("result discarded"));
    CHECK(report.contains("0.0% of 2 asked of the fleet"));
    CHECK_FALSE(report.contains("100.0% of 2 asked of the fleet"));
    // The reason still says WHICH of the three discard causes it was.
    CHECK(report.contains("2x  a worker compile failed and was retried locally"));
}

TEST_CASE("A discarded result is still counted as having asked the fleet")
{
    // The exchange worked, so it belongs in the denominator: half the fleet's
    // answers being thrown away must read as 50%, never as 100% over the half that
    // survived.
    ScopedStateDir const scoped;
    AppendDispatchRecords(1, DispatchOutcome::Dispatched);
    AppendDispatchRecords(1, DispatchOutcome::Discarded, "the dispatched object could not be written", "b.cpp");

    CHECK(FormatReport("").contains("50.0% of 2 asked of the fleet"));
}

TEST_CASE("FormatHtmlReport carries the distribution panel only when there is a fleet")
{
    ScopedStateDir const scoped;
    AppendDispatchRecords(1, DispatchOutcome::Declined, "no worker serves this toolchain");
    auto const withFleet = FormatHtmlReport("");
    CHECK(withFleet.contains(">distribution<"));
    CHECK(withFleet.contains("asked of the fleet"));
    CHECK(withFleet.contains("no worker serves this toolchain"));

    REQUIRE(ResetLog());
    AppendDispatchRecords(1, DispatchOutcome::NotConfigured);
    auto const withoutFleet = FormatHtmlReport("");
    CHECK_FALSE(withoutFleet.contains(">distribution<"));
    CHECK_FALSE(withoutFleet.contains("asked of the fleet"));
}

TEST_CASE("FormatReport explains an empty log instead of printing zeroes")
{
    ScopedStateDir const scoped;
    auto const report = FormatReport("");
    CHECK(report.contains("no statistics recorded yet"));
}

TEST_CASE("FormatReport counts the hit rate over cacheable compiles only")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::Hit, "main", "b.cpp", 12));
    AppendRecord(MakeRecord(Outcome::Miss, "main", "c.cpp", 200));
    // Unavailable compiles never reached the cache, so they must not dilute the
    // hit rate — they are reported separately as "CACHE NOT REACHED".
    AppendRecord(MakeRecord(Outcome::Unavailable, "main", "d.cpp", 190));

    auto const report = FormatReport("");
    CHECK(report.contains("compiles     : 4"));
    CHECK(report.contains("66.7% of 3 cacheable"));
    CHECK(report.contains("CACHE NOT REACHED"));
}

TEST_CASE("FormatReport ranks the fall-back reasons")
{
    ScopedStateDir const scoped;
    for ([[maybe_unused]] auto const i: std::views::iota(0, 3))
    {
        auto record = MakeRecord(Outcome::Unavailable, "main", "a.cpp", 5);
        record.detail = "connect failed";
        AppendRecord(record);
    }
    auto once = MakeRecord(Outcome::Unavailable, "main", "b.cpp", 5);
    once.detail = "preprocess failed";
    AppendRecord(once);

    auto const report = FormatReport("");
    CHECK(report.contains("fall-back reasons"));
    CHECK(report.contains("3x  connect failed"));
    CHECK(report.contains("1x  preprocess failed"));
}

TEST_CASE("A miss that fell back from a worker is still ranked by its reason")
{
    // The launcher's substitute for a counter, and the reason it works at all: the
    // reason tally is keyed on the DETAIL and is indifferent to the outcome.
    //
    // A dispatched compile whose reply did not belong to its request (#280) is
    // refused and compiled locally, but the cache answered honestly and still stores
    // the object -- so the outcome is a MISS with a fall-back reason on it. Recording
    // it as `Unavailable` instead would blame the cache and file the source under
    // "never cached", both untrue; and since `pace-cc` is one short-lived process
    // per translation unit with no metrics sink, this ranking is the only aggregate of
    // that event that exists anywhere.
    ScopedStateDir const scoped;
    for ([[maybe_unused]] auto const i: std::views::iota(0, 2))
    {
        auto record = MakeRecord(Outcome::Miss, "main", "a.cpp", 5);
        record.detail = "a worker answered about a different compile";
        AppendRecord(record);
    }

    auto const report = FormatReport("");
    CHECK(report.contains("2x  a worker answered about a different compile"));
    // Still a miss: the cache was never the thing that failed.
    CHECK(report.contains("misses"));
    CHECK_FALSE(report.contains("never cached"));
}

TEST_CASE("FormatReport restricts the fold to one prefetch group when filtered")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "alpha", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::Miss, "beta", "b.cpp", 20));
    AppendRecord(MakeRecord(Outcome::Miss, "beta", "c.cpp", 30));

    auto const alpha = FormatReport("alpha");
    CHECK(alpha.contains("compiles     : 1"));

    auto const beta = FormatReport("beta");
    CHECK(beta.contains("compiles     : 2"));

    // A prefetch group with no records says so rather than reporting an empty fold.
    CHECK(FormatReport("gamma").contains("no records for prefetch group 'gamma'"));
}

TEST_CASE("FormatReport separates a direct-mode hit from a preprocessed one")
{
    ScopedStateDir const scoped;
    auto direct = MakeRecord(Outcome::Hit, "main", "a.cpp", 20);
    direct.directHit = true;
    direct.directMs = 18;
    AppendRecord(direct);

    auto const report = FormatReport("");
    // Direct hits are the cheap path; the report calls them out so a drop in
    // their share is visible rather than hidden inside the overall hit rate.
    CHECK(report.contains("via direct"));
}

TEST_CASE("FormatReport lists the translation units that never hit")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Uncacheable, "main", "volatile.cpp", 40));
    AppendRecord(MakeRecord(Outcome::Uncacheable, "main", "volatile.cpp", 41));

    auto const report = FormatReport("");
    CHECK(report.contains("never cached"));
    CHECK(report.contains("volatile.cpp"));
}

TEST_CASE("ResetLog empties the recorded statistics")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));
    REQUIRE(FormatReport("").contains("compiles     : 1"));

    CHECK(ResetLog());
    CHECK(FormatReport("").contains("no statistics recorded yet"));
}

TEST_CASE("FormatHtmlReport explains an empty log instead of an empty document")
{
    ScopedStateDir const scoped;
    auto const report = FormatHtmlReport("");
    CHECK(report.contains("no statistics recorded yet"));
    // Explicitly NOT html in the empty case: mirrors FormatReport's plain-text
    // explanation, and a caller piping this to a browser or a log sees a
    // one-line message either way, not a broken half-page.
    CHECK_FALSE(report.contains("<html"));
}

TEST_CASE("FormatHtmlReport is a self-contained HTML document")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));

    auto const report = FormatHtmlReport("");
    CHECK(report.starts_with("<!doctype html>"));
    CHECK(report.contains("<html"));
    CHECK(report.contains("</html>"));
    // No external network dependency: everything the page needs travels in
    // the file, so it opens correctly from a detached copy (attached to a CI
    // run, emailed, opened offline).
    CHECK_FALSE(report.contains("http://"));
    CHECK_FALSE(report.contains("https://"));

    // **And travelling is exactly why the head matters**, which this case asserted
    // nothing about while asserting self-containment. The device that opens a shared
    // report is not the one that wrote it: with no viewport meta a browser lays this
    // responsive page out at desktop width and scales it down, and with no `lang` a
    // screen reader guesses the language. Both were absent.
    //
    // Asserted as the exact bytes rather than as "contains viewport", because a
    // `<meta name="viewport">` carrying no `width=device-width` is the shape that
    // reads as fixed and is not.
    CHECK(report.contains(R"(<meta name="viewport" content="width=device-width, initial-scale=1">)"));
    CHECK(report.contains(R"(<html lang="en">)"));
}

TEST_CASE("FormatHtmlReport surfaces the headline hit rate and tallies")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::Hit, "main", "b.cpp", 12));
    AppendRecord(MakeRecord(Outcome::Miss, "main", "c.cpp", 200));

    auto const report = FormatHtmlReport("");
    CHECK(report.contains("66.7%")); // 2 hits of 3 cacheable
    CHECK(report.contains(">2<"));   // hits tally
    CHECK(report.contains(">1<"));   // misses tally
}

TEST_CASE("FormatHtmlReport lists every prefetch group in the comparison table")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "alpha", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::Miss, "beta", "b.cpp", 20));

    auto const report = FormatHtmlReport("");
    CHECK(report.contains("alpha"));
    CHECK(report.contains("beta"));
}

TEST_CASE("FormatHtmlReport lists the fall-back reasons and never-cached files")
{
    ScopedStateDir const scoped;
    auto record = MakeRecord(Outcome::Unavailable, "main", "a.cpp", 5);
    record.detail = "connect failed";
    AppendRecord(record);
    AppendRecord(MakeRecord(Outcome::Uncacheable, "main", "volatile.cpp", 40));

    auto const report = FormatHtmlReport("");
    CHECK(report.contains("connect failed"));
    CHECK(report.contains("volatile.cpp"));
}

TEST_CASE("FormatHtmlReport restricts the fold to one prefetch group when filtered")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "alpha", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::Miss, "beta", "b.cpp", 20));

    auto const alpha = FormatHtmlReport("alpha");
    CHECK(alpha.contains("alpha"));
    CHECK_FALSE(alpha.contains(">beta<"));

    CHECK(FormatHtmlReport("gamma").contains("no records for prefetch group 'gamma'"));
}

TEST_CASE("LogPath points inside the configured state directory")
{
    ScopedStateDir const scoped;
    auto const path = LogPath();
    CHECK_FALSE(path.empty());
    CHECK(path.contains("pace-cc"));
}

TEST_CASE("AppendRecord round-trips the timestamp through ParseLog")
{
    ScopedStateDir const scoped;
    auto record = MakeRecord(Outcome::Hit, "main", "a.cpp", 10);
    record.timestampUnixSeconds = 1'700'000'000;
    AppendRecord(record);

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().timestampUnixSeconds == 1'700'000'000);
}

TEST_CASE("FormatReport emits no ANSI escapes when plain")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));

    auto const report = FormatReport("", Pace::UsageColor::Plain);
    CHECK_FALSE(report.contains("\x1b["));
}

TEST_CASE("FormatReport colors the hit count when colored")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Hit, "main", "a.cpp", 10));

    auto const report = FormatReport("", Pace::UsageColor::Colored);
    CHECK(report.contains("\x1b["));
    // The colored count still contains the plain digits, so a caller stripping
    // ANSI escapes recovers byte-identical text to the plain report.
    CHECK(report.contains("1"));
}

TEST_CASE("FormatReport colors the unavailable count as a warning")
{
    ScopedStateDir const scoped;
    auto record = MakeRecord(Outcome::Unavailable, "main", "a.cpp", 5);
    record.detail = "connect failed";
    AppendRecord(record);

    auto const report = FormatReport("", Pace::UsageColor::Colored);
    CHECK(report.contains("CACHE NOT REACHED"));
    CHECK(report.contains("\x1b["));
}

TEST_CASE("ParseLog defaults the timestamp to zero for pre-upgrade lines")
{
    ScopedStateDir const scoped;
    // Nine tab-separated fields: the shape written before the timestamp column
    // existed. The parser must not misread a missing trailing field as 0 being
    // a real recorded time — it is simply absent.
    auto const path = LogPath();
    {
        std::ofstream out { path, std::ios::binary | std::ios::app };
        out << "HIT\tmain\t0\t10\ta.cpp\t\t0\t0\t0\t0\n";
    }

    auto const entries = ParseLog("");
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().timestampUnixSeconds == 0);
}

namespace
{

/// Every line of the log, as written.
/// @return The lines, newlines stripped.
[[nodiscard]] std::vector<std::string> RawLogLines()
{
    std::ifstream in { LogPath(), std::ios::binary };
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line))
        lines.push_back(line);
    return lines;
}

/// The tab-separated fields of @p line.
/// @param line The line. @return Its fields.
[[nodiscard]] std::vector<std::string> FieldsOf(std::string const& line)
{
    std::vector<std::string> fields;
    std::string field;
    std::istringstream in { line };
    while (std::getline(in, field, '\t'))
        fields.push_back(field);
    if (!line.empty() && line.back() == '\t')
        fields.emplace_back();
    return fields;
}

} // namespace

TEST_CASE("A line this build writes names its format version and round-trips every column", "[stats][log-format]")
{
    // Reading one: the current format. The version is the first field, and every column after it
    // comes back -- the exit code and the dispatch specifics included, which an unversioned reader
    // would have had to find by counting.
    ScopedStateDir const scoped;
    auto record =
        MakeDispatchRecord(DispatchOutcome::Declined, "a worker would not take an argument of this compile", "a.cpp");
    record.dispatchSpecifics = "argument /volatile:iso is not on this worker's accepted-flag list";
    record.timestampUnixSeconds = 1'790'000'000;
    record.exitCode = 2;
    record.localDefense = LocalDefenseReport { .defense = LocalDefense::ShimOnly, .miss = CeilingMiss::SpawnRefused };
    AppendRecord(record);

    auto const lines = RawLogLines();
    REQUIRE(lines.size() == 1);
    auto const fields = FieldsOf(lines.front());
    CHECK(fields.front() == "v4");
    CHECK(fields.size() == 19); // the marker and eighteen columns
    CHECK(fields.back() == "shim:spawn-refused");

    auto const reading = ReadLog("");
    CHECK(reading.unreadable == 0);
    REQUIRE(reading.records.size() == 1);
    auto const& read = reading.records.front();
    CHECK(read.outcome == record.outcome);
    CHECK(read.source == "a.cpp");
    CHECK(read.dispatch == DispatchOutcome::Declined);
    CHECK(read.dispatchDetail == record.dispatchDetail);
    CHECK(read.dispatchSpecifics == record.dispatchSpecifics);
    CHECK(read.timestampUnixSeconds == 1'790'000'000);
    REQUIRE(read.exitCode.has_value());
    CHECK(Pace::Testing::Unwrap(read.exitCode) == 2);
    CHECK(read.localDefense == record.localDefense);
}

TEST_CASE("A version-3 line is read as the current table's prefix, its memory defense absent", "[stats][log-format]")
{
    // Columns are only appended, so the line a launcher before #1770 wrote is the current one less its last
    // column. It stays in the report -- and says nothing about a memory defense, which is not "none".
    ScopedStateDir const scoped;
    AppendRawLine("v3\tMISS\tmain\t0\t10\ta.cpp\t\t1\t2\t3\t0\t1700000000\tDISPATCHED\t\t\t0\t\t");

    auto const reading = ReadLog("");
    CHECK(reading.unreadable == 0);
    REQUIRE(reading.records.size() == 1);
    CHECK(reading.records.front().source == "a.cpp");
    CHECK(Pace::Testing::Unwrap(reading.records.front().exitCode) == 0);
    CHECK_FALSE(reading.records.front().localDefense.has_value());
}

TEST_CASE("The report counts local compiles by what defended them against memory", "[stats][log-format]")
{
    // #1770: a defense that is silently off is the failure, so every way a local compile was defended is a row.
    ScopedStateDir const scoped;
    auto inCeiling = MakeDispatchRecord(DispatchOutcome::NotConfigured, "", "a.cpp");
    inCeiling.localDefense = LocalDefenseReport { .defense = LocalDefense::Ceiling, .miss = CeilingMiss::None };
    AppendRecord(inCeiling);
    AppendRecord(inCeiling);
    auto shimOnly = MakeDispatchRecord(DispatchOutcome::NotConfigured, "", "b.cpp");
    shimOnly.localDefense = LocalDefenseReport { .defense = LocalDefense::ShimOnly, .miss = CeilingMiss::NoNodeCeiling };
    AppendRecord(shimOnly);
    AppendRecord(MakeDispatchRecord(DispatchOutcome::Dispatched, "", "c.cpp")); // ran nothing here

    auto const report = FormatReport("");
    CHECK(report.contains("local compiles by memory defense:"));
    CHECK(report.contains("2x  ceiling"));
    CHECK(report.contains("1x  shim:no-node-ceiling"));
}

TEST_CASE("The report counts the local compiles no queue held", "[stats][report][admission]")
{
    // #1818: a compile that found no node to ask ran whatever the machine's slots were, and nothing said so.
    ScopedStateDir const scoped;
    auto held = MakeDispatchRecord(DispatchOutcome::NotConfigured, "", "a.cpp");
    held.localDefense = LocalDefenseReport { .defense = LocalDefense::Ceiling, .miss = CeilingMiss::None };
    held.queuedMs = 0; // admitted at once: a wait of zero is still a grant
    AppendRecord(held);
    AppendRecord(MakeDispatchRecord(DispatchOutcome::Dispatched, "", "b.cpp")); // ran nothing here
    CHECK_FALSE(FormatReport("").contains("local compiles no queue held"));

    auto unheld = held;
    unheld.queuedMs = std::nullopt;
    AppendRecord(unheld);
    AppendRecord(unheld);
    CHECK(FormatReport("").contains("local compiles no queue held: 2"));
}

TEST_CASE("A line without a version is read by arity as the launcher that wrote it meant", "[stats][log-format]")
{
    // Reading two: an older launcher's line, which carries no marker. Its columns are the ones
    // that existed then, read by how many there are -- and the exit code, which did not exist,
    // is ABSENT rather than a zero that would call every old compile a success.
    ScopedStateDir const scoped;
    AppendRawLine("MISS\tmain\t0\t10\ta.cpp\t\t0\t0\t0\t0\t1700000000\tDECLINED\tthe worker refused the job\targument -x");

    auto const reading = ReadLog("main");
    CHECK(reading.unreadable == 0);
    REQUIRE(reading.records.size() == 1);
    auto const& read = reading.records.front();
    CHECK(read.outcome == Outcome::Miss);
    CHECK(read.prefetchGroup == "main");
    CHECK(read.timestampUnixSeconds == 1'700'000'000);
    CHECK(read.dispatchSpecifics == "argument -x");
    CHECK_FALSE(read.exitCode.has_value());
}

TEST_CASE("A line in a format this build does not know is skipped and counted and never read by position",
          "[stats][log-format]")
{
    // Reading three: a later launcher appending to the same log, which is what a rolling upgrade
    // looks like. Read by position, "v5" would be an outcome, its group a byte count, and a later
    // column order would put one field's value into another's slot with nothing to notice.
    ScopedStateDir const scoped;
    AppendRawLine("v5\tHIT\tmain\t4096\t10\ta.cpp\t\t1\t2\t3\t0\t1700000000\tDISPATCHED\t\t\t0\t\t\t\tnew-column");
    AppendRecord(MakeDispatchRecord(DispatchOutcome::Declined, "a reason", "b.cpp"));

    auto const reading = ReadLog("");
    CHECK(reading.unreadable == 1);
    REQUIRE(reading.records.size() == 1);
    CHECK(reading.records.front().source == "b.cpp");
    // And the report says so, rather than showing a total one short with no reason.
    CHECK(FormatReport("").contains("skipped      : 1 log line(s) in a format this launcher does not read"));
}

TEST_CASE("A current-format line whose columns do not add up is skipped rather than guessed at", "[stats][log-format]")
{
    // Reading four: the marker says version 3 and the columns say otherwise -- a torn append, or
    // a hand edit. The version is a promise about the columns, so a line breaking it is refused
    // whole rather than read as far as it goes.
    ScopedStateDir const scoped;
    AppendRawLine("v4\tHIT\tmain\t4096\t10");
    // A version-3 line read as the current table's prefix owes exactly ITS columns, not "as far as it goes".
    AppendRawLine("v3\tHIT\tmain\t4096\t10");

    auto const reading = ReadLog("");
    CHECK(reading.unreadable == 2);
    CHECK(reading.records.empty());
}

TEST_CASE("A record's timestamp comes from the injected wall clock", "[stats][log-format]")
{
    // Every line the installed launcher wrote had timestamp 0 -- nothing set it -- so the per-day
    // chart had nothing to plot. The value now comes from a clock the caller hands in.
    core::platform::ManualWallClock clock;
    clock.setNow(std::chrono::system_clock::time_point { std::chrono::seconds { 1'790'000'123 } });
    CHECK(RecordTimestamp(clock) == 1'790'000'123);
}

TEST_CASE("The report counts failed compiles only among records that carry an exit code", "[stats][log-format]")
{
    // A killed compiler and a cache that broke the build read identically in a log that kept no
    // exit code. This separates them -- and a line from before the column counts as neither.
    ScopedStateDir const scoped;
    for (auto const code: { 0, 1, 0 })
    {
        auto record = MakeDispatchRecord(DispatchOutcome::NotAttempted, {}, "a.cpp");
        record.exitCode = code;
        AppendRecord(record);
    }
    AppendRawLine("MISS\tdefault\t0\t10\told.cpp\t\t0\t0\t0\t0\t1700000000\tNOT_ATTEMPTED\t\t");

    CHECK(FormatReport("").contains("compile failed: 1 of 3 that recorded an exit code"));
}

TEST_CASE("Stats.queued-and-peak-round-trip", "[stats][log-format]")
{
    ScopedStateDir const scoped;
    auto record = MakeDispatchRecord(DispatchOutcome::NotAttempted, {}, "a.cpp");
    record.queuedMs = 12'500;
    record.peakMemoryBytes = 5ULL << 30;
    AppendRecord(record);

    auto const reading = ReadLog("");
    REQUIRE(reading.records.size() == 1);
    auto const& read = reading.records.front();
    CHECK(read.queuedMs == std::optional<std::uint64_t> { 12'500 });
    CHECK(read.peakMemoryBytes == std::optional<std::uint64_t> { 5ULL << 30 });
}

TEST_CASE("Stats.absent-columns-stay-absent", "[stats][log-format]")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeDispatchRecord(DispatchOutcome::NotAttempted, {}, "a.cpp"));

    auto const reading = ReadLog("");
    REQUIRE(reading.records.size() == 1);
    CHECK_FALSE(reading.records.front().queuedMs.has_value());
    CHECK_FALSE(reading.records.front().peakMemoryBytes.has_value());
}

TEST_CASE("Stats.old-version-line-is-unreadable", "[stats][log-format]")
{
    ScopedStateDir const scoped;
    AppendRawLine("v2\tMISS\tmain\t0\t10\ta.cpp\t\t0\t0\t0\t0\t1700000000\tNOT_ATTEMPTED\t\t\t0");

    auto const reading = ReadLog("");
    CHECK(reading.unreadable == 1);
    CHECK(reading.records.empty());
}

TEST_CASE("Stats.report-prints-wait", "[stats][log-format]")
{
    ScopedStateDir const scoped;
    for (auto const ms: { 10'000ULL, 20'000ULL })
    {
        auto record = MakeDispatchRecord(DispatchOutcome::NotAttempted, {}, "a.cpp");
        record.queuedMs = ms;
        AppendRecord(record);
    }
    CHECK(FormatReport("").contains("waited 30.0 s for a compile slot (2 compiles)"));
}

TEST_CASE("Stats.report-prints-peak", "[stats][log-format]")
{
    ScopedStateDir const scoped;
    auto record = MakeDispatchRecord(DispatchOutcome::NotAttempted, {}, "a.cpp");
    record.peakMemoryBytes = 5ULL << 30;
    AppendRecord(record);
    CHECK(FormatReport("").contains("peak compile memory 5.0 GiB"));
}

TEST_CASE("Stats.report-omits-wait-and-peak-without-readings", "[stats][log-format]")
{
    ScopedStateDir const scoped;
    AppendRecord(MakeDispatchRecord(DispatchOutcome::NotAttempted, {}, "a.cpp"));
    auto const report = FormatReport("");
    CHECK_FALSE(report.contains("waited"));
    CHECK_FALSE(report.contains("peak compile memory"));
}

TEST_CASE("A failed store, a stale hit and a failed verify are each named in the report", "[stats][1707]")
{
    // #1707: each read as a healthy outcome -- a failed STORE as a MISS ("compiled and stored"),
    // a refused stale entry as a cold MISS, a verify whose fresh compile failed as a HIT.
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::Miss, "main", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::StoreFailed, "main", "b.cpp", 10));
    AppendRecord(MakeRecord(Outcome::Stale, "main", "c.cpp", 10));
    AppendRecord(MakeRecord(Outcome::VerifyFailed, "main", "d.cpp", 10));

    auto const report = FormatReport("");
    CHECK(report.contains("compiles     : 4"));
    CHECK(report.contains("misses       : 1"));
    CHECK(report.contains("store failed : 1"));
    CHECK(report.contains("stale hits   : 1"));
    CHECK(report.contains("verify failed: 1"));
}

TEST_CASE("A verified hit built in another checkout is reported apart from a wrong object", "[stats][1787]")
{
    // #1787: stderr says CROSS-CHECKOUT, and the report must not then count it under WRONG
    // OBJECT SERVED -- which is where 171 of 172 such hits were counted before.
    ScopedStateDir const scoped;
    AppendRecord(MakeRecord(Outcome::VerifyCrossCheckout, "main", "a.cpp", 10));
    AppendRecord(MakeRecord(Outcome::VerifyCrossCheckout, "main", "b.cpp", 10));
    AppendRecord(MakeRecord(Outcome::VerifyMismatch, "main", "c.cpp", 10));
    CHECK(OutcomeOfServedHit(HitVerdict::ForeignBuildPath) == Outcome::VerifyCrossCheckout);

    auto const report = FormatReport("");
    CHECK(report.contains("compiles     : 3"));
    CHECK(report.contains("elsewhere    : 2"));
    CHECK(report.contains("wrong object : 1"));
}
