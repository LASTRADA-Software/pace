// SPDX-License-Identifier: Apache-2.0
#include "Stats.hpp"

#include <Pace/Core/EnumTable.hpp>
// Header-only and std-only, so they add no row to `_pace_cc_core` -- which the
// launcher's CMakeLists is strict about, since it does not link the library.
// `Markup.hpp` pulls in `Ranges.hpp` and `Utf8.hpp` and there is no `.cpp` between
// the three, which is what makes the shared escaper reachable from here at all.
#include <Pace/Core/Markup.hpp>
#include <Pace/Core/Utf8.hpp>
#include <Pace/Platform/Environment.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <core/Ranges.hpp>

#if defined(_WIN32)
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <unistd.h>
#endif

namespace Pace::Cc
{
namespace
{

    constexpr char FieldSeparator = '\t';

    /// SGR escapes for the terminal report's hit/miss/warning cues.
    ///
    /// A dedicated palette rather than reusing `Cli::UsagePalette`: that one
    /// names *usage-doc* roles (heading, term) that have nothing to do with
    /// outcome coloring, and folding unrelated concepts into one struct would
    /// make neither caller's intent legible. Every field is empty in the plain
    /// palette, the same trick `UsagePalette` uses, so one render path serves
    /// both and color never disturbs the sparkline/column alignment.
    struct StatsPalette
    {
        std::string_view reset;
        std::string_view good;    ///< Hits, direct hits — the cache doing its job.
        std::string_view bad;     ///< Unavailable / "CACHE NOT REACHED".
        std::string_view neutral; ///< Misses, uncacheable — expected, not alarming.
    };

    constexpr StatsPalette ColoredStatsPalette {
        .reset = "\x1b[0m",
        .good = "\x1b[32m",    // green
        .bad = "\x1b[31m",     // red
        .neutral = "\x1b[33m", // yellow
    };
    constexpr StatsPalette PlainStatsPalette {};

    /// @param color Whether to emit ANSI SGR escapes.
    /// @return The matching palette.
    [[nodiscard]] constexpr StatsPalette const& StatsPaletteFor(UsageColor color) noexcept
    {
        return color == UsageColor::Colored ? ColoredStatsPalette : PlainStatsPalette;
    }

    /// Wrap `text` in `color`/`reset` when `color` is non-empty; otherwise
    /// return it unchanged. Centralizes the "only colorize when there is a
    /// color to apply" check every call site would otherwise repeat.
    [[nodiscard]] std::string Colorize(std::string_view text, std::string_view color, std::string_view reset)
    {
        if (color.empty())
            return std::string { text };
        return std::string { color } + std::string { text } + std::string { reset };
    }

    /// Replace characters that would corrupt the one-record-per-line format.
    [[nodiscard]] std::string Sanitize(std::string_view text)
    {
        std::string out { text };
        std::ranges::replace(out, '\t', ' ');
        std::ranges::replace(out, '\r', ' ');
        std::ranges::replace(out, '\n', ' ');
        return out;
    }

    /// The dispatch specifics as the log may hold them: printable text, and bounded.
    ///
    /// Part of this text is a PEER's -- a worker's refusal message arrives verbatim -- and part is
    /// the launcher's own, which carries a client's paths and arguments; so it is reduced here, at
    /// the one writer, rather than trusted. Walked a CODE POINT at a time through the one UTF-8
    /// decoder this tree shares, because both halves of the reduction are about characters:
    ///
    ///   - a control character becomes a space. C0 and DEL (a tab would split the line into
    ///     columns this build never wrote) and C1 as well: `U+009B` is a whole CSI to a terminal
    ///     that reads UTF-8, so an escape sequence would otherwise reach whoever reads the log;
    ///   - a byte that begins no valid sequence becomes `?`, so what the log holds is UTF-8 even
    ///     when the peer's text was not;
    ///   - the cap is taken at a sequence boundary. A cut by byte would leave half a character at
    ///     the end of a non-ASCII path, which is invalid UTF-8 in a log a reader decodes as UTF-8.
    ///
    /// The cap is well above any refusal sentence this tree writes. It bounds THIS column only: the
    /// line's other columns are not bounded here, and the line's atomicity comes from one append
    /// per line, not from its length.
    /// @param text The specifics, as the launcher holds them.
    /// @return What the log records.
    [[nodiscard]] std::string BoundedSpecifics(std::string_view text)
    {
        constexpr std::size_t MaxSpecificsBytes = 320;
        constexpr char32_t FirstPrintable = 0x20;
        constexpr char32_t Delete = 0x7F;
        constexpr char32_t LastC1Control = 0x9F;
        std::string out;
        std::size_t at = 0;
        while (at < text.size())
        {
            auto const rest = text.substr(at);
            auto const decoded = DecodeUtf8(rest);
            auto const length = decoded.has_value() ? decoded->length : 1;
            // What is written for this sequence is never longer than the sequence itself, so
            // asking with its own length keeps the column under the cap and whole characters in it.
            if (out.size() + length > MaxSpecificsBytes)
                break;
            if (!decoded.has_value())
                out += '?';
            else if (decoded->value < FirstPrintable || (decoded->value >= Delete && decoded->value <= LastC1Control))
                out += ' ';
            else
                out += rest.substr(0, length);
            at += length;
        }
        if (at < text.size())
            out += "...";
        return out;
    }

    /// Directory holding the log, created on demand. Empty on failure.
    [[nodiscard]] std::filesystem::path StateDirectoryImpl()
    {
        std::error_code ec;
        // The platform `#if` stays: these are genuinely different variables per
        // platform, not a different way of reading them. The reading itself goes
        // through the one seam that knows about getenv_s.
        std::string base;
#if defined(_WIN32)
        if (auto const local = Pace::ReadEnvironmentVariable("LOCALAPPDATA"); local.has_value())
            base = *local;
#else
        // XDG_STATE_HOME wins when set; otherwise the spec's default location
        // under $HOME. Neither present means we have nowhere to record.
        auto const xdg = Pace::ReadEnvironmentVariable("XDG_STATE_HOME");
        auto const home = Pace::ReadEnvironmentVariable("HOME");
        if (xdg.has_value() && !xdg->empty())
            base = *xdg;
        else if (home.has_value())
            base = *home + "/.local/state";
#endif
        if (base.empty())
            return {};
        std::filesystem::path dir = std::filesystem::path { base } / "pace-cc";
        std::filesystem::create_directories(dir, ec);
        return ec ? std::filesystem::path {} : dir;
    }

    /// How far one `DispatchOutcome` got towards a worker.
    ///
    /// **Ordered, and the ordering is the whole of it.** Every question either
    /// report asks about a state is a threshold on this axis, so a pair of
    /// independent booleans could spell a row that asked the fleet without having
    /// one — a state with no meaning, which an assertion can only reject after
    /// somebody has written it. One ordered column makes it unrepresentable.
    enum class FleetReach : std::uint8_t
    {
        /// No fleet is in evidence: a launcher with no scheduler, or a record
        /// written before this axis existed. Counted nowhere and printed nowhere,
        /// which is what makes "render no distribution section at all" the answer
        /// for a machine that does not distribute — absent is not zero, and a
        /// launcher that never distributes must not read as one that failed to.
        NoFleet,
        /// Distribution was configured and this compile did not reach a worker: the
        /// cache served it, or this launcher refused to send it. Printed, but never
        /// in the denominator — it says nothing about the fleet.
        NotAsked,
        /// The fleet was asked. `Dispatched` is rated against the sum of these, so a
        /// build that mostly hit the cache does not read as a fleet that mostly
        /// refused.
        Asked,
    };

    /// How one `DispatchOutcome` is written to the log and rendered in the reports.
    ///
    /// A row rather than a switch per question: the log token, the report label, the
    /// colour and the reach are four facts that have to move together, and a state
    /// added with only three of them filled in is exactly the half-registration this
    /// tree keeps paying for. The two byte-wide members sit together at the end,
    /// which is this tree's layout rule wherever a struct mixes them with pointers.
    struct DispatchRow
    {
        std::string_view token; ///< The stable log token, written and parsed back.
        std::string_view label; ///< How the terminal and HTML reports name this state.
        /// Which palette entry colours it. A member pointer rather than a colour per
        /// branch, so the renderer stays one loop over the table; the palette itself
        /// is chosen at run time, so the row cannot hold the escape directly.
        std::string_view StatsPalette::* tone;
        DispatchOutcome outcome {};
        FleetReach reach {}; ///< How far this state got; see `FleetReach`.
    };

    constexpr EnumTable<DispatchOutcome, DispatchRow> DispatchTable { {
        DispatchRow { .token = "UNKNOWN",
                      .label = "unknown",
                      .tone = &StatsPalette::neutral,
                      .outcome = DispatchOutcome::Unknown,
                      .reach = FleetReach::NoFleet },
        DispatchRow { .token = "NOT_CONFIGURED",
                      .label = "no scheduler",
                      .tone = &StatsPalette::neutral,
                      .outcome = DispatchOutcome::NotConfigured,
                      .reach = FleetReach::NoFleet },
        DispatchRow { .token = "SWITCHED_OFF",
                      .label = "switched off",
                      .tone = &StatsPalette::neutral,
                      .outcome = DispatchOutcome::SwitchedOff,
                      // Printed, unlike `NotConfigured`: the operator chose it, and the report says so (#1745).
                      .reach = FleetReach::NotAsked },
        DispatchRow { .token = "NOT_ATTEMPTED",
                      .label = "not attempted",
                      .tone = &StatsPalette::neutral,
                      .outcome = DispatchOutcome::NotAttempted,
                      .reach = FleetReach::NotAsked },
        DispatchRow { .token = "REFUSED",
                      .label = "refused here",
                      .tone = &StatsPalette::neutral,
                      .outcome = DispatchOutcome::Refused,
                      .reach = FleetReach::NotAsked },
        DispatchRow { .token = "DECLINED",
                      .label = "fleet declined",
                      .tone = &StatsPalette::neutral,
                      .outcome = DispatchOutcome::Declined,
                      .reach = FleetReach::Asked },
        DispatchRow { .token = "UNREACHABLE",
                      .label = "unreachable",
                      .tone = &StatsPalette::bad,
                      .outcome = DispatchOutcome::Unreachable,
                      .reach = FleetReach::Asked },
        DispatchRow { .token = "MISMATCHED",
                      .label = "crossed reply",
                      .tone = &StatsPalette::bad,
                      .outcome = DispatchOutcome::Mismatched,
                      .reach = FleetReach::Asked },
        DispatchRow { .token = "UNAUTHENTICATED",
                      .label = "unauthenticated reply",
                      .tone = &StatsPalette::bad,
                      .outcome = DispatchOutcome::Unauthenticated,
                      .reach = FleetReach::Asked },
        DispatchRow { .token = "DISCARDED",
                      .label = "result discarded",
                      .tone = &StatsPalette::bad,
                      .outcome = DispatchOutcome::Discarded,
                      .reach = FleetReach::Asked },
        DispatchRow { .token = "DISPATCHED",
                      .label = "dispatched",
                      .tone = &StatsPalette::good,
                      .outcome = DispatchOutcome::Dispatched,
                      .reach = FleetReach::Asked },
    } };
    static_assert(RowsInEnumeratorOrder(DispatchTable, &DispatchRow::outcome),
                  "DispatchTable must hold exactly one row per DispatchOutcome, in enumerator order");

    /// @param outcome The dispatch outcome. @return Its row.
    [[nodiscard]] constexpr DispatchRow const& RowFor(DispatchOutcome outcome) noexcept
    {
        return DispatchTable[static_cast<std::size_t>(outcome)];
    }

    /// Whether a recorded dispatch carries the peer's words into the log's specifics column.
    ///
    /// Private to this file and never persisted: the log holds the TEXT, not this choice.
    enum class Specifics : std::uint8_t
    {
        None,    ///< Nothing to act on beyond the reason.
        Refusal, ///< `DispatchResult::refusal`, which names what to act on.
        ByCause, ///< Whatever the decline's own row in `DeclineReasonTable` says.
    };

    /// How one `DispatchStatus` — what `Dispatch` actually returned — is recorded on
    /// the axis above.
    ///
    /// A table rather than a `switch`, so a fifth dispatch status is a row and cannot
    /// arrive without somebody deciding what an operator reads about it, which is
    /// exactly how `Mismatched` would otherwise be tallied as a network blip.
    struct DispatchRecordingRow
    {
        /// The FIXED tally reason, and deliberately NOT `DispatchResult::detail`:
        /// `Dispatch` formats the worker's endpoint into its declined and unreachable
        /// messages, so forwarding that text would produce one tally row per machine
        /// in the fleet rather than one per cause. The endpoint reaches an operator on
        /// the verbose line beside the call instead.
        std::string_view reason;
        DispatchStatus status {};   ///< Which status this row describes.
        DispatchOutcome outcome {}; ///< How the reports bucket it.
        Specifics specifics {};     ///< What rides the specifics column.
    };

    constexpr EnumTable<DispatchStatus, DispatchRecordingRow> DispatchRecordingTable { {
        DispatchRecordingRow { .reason = {},
                               .status = DispatchStatus::Compiled,
                               .outcome = DispatchOutcome::Dispatched,
                               .specifics = Specifics::None },
        // No reason of its own: a decline's reason comes from `DeclineReasonTable`
        // below, keyed on the CAUSE. This row used to read "the fleet declined this
        // compile" for every way a fleet can say no, so an operator saw one bucket
        // covering "nothing serves your compiler", "the fleet is busy" and "a worker
        // refused the job" -- three remedies that are not adjacent (#618).
        DispatchRecordingRow { .reason = {},
                               .status = DispatchStatus::Declined,
                               .outcome = DispatchOutcome::Declined,
                               .specifics = Specifics::ByCause },
        DispatchRecordingRow { .reason = "the fleet could not be reached",
                               .status = DispatchStatus::Unavailable,
                               .outcome = DispatchOutcome::Unreachable,
                               .specifics = Specifics::None },
        // No reason, and here that is a decision rather than the absence of a
        // failure. The launcher already puts #280's sentence on the CACHE axis, which
        // that rule requires -- a copy here would print the identical sentence under
        // two headings of one report, and two rankings of one event read as two
        // events. The state says it: `crossed reply` is a line no other state emits.
        DispatchRecordingRow { .reason = {},
                               .status = DispatchStatus::Mismatched,
                               .outcome = DispatchOutcome::Mismatched,
                               .specifics = Specifics::None },
        // This machine's refusal, beside the command lines it will not send: the fleet was
        // never asked, so it says nothing about the fleet. The argument rides the specifics.
        DispatchRecordingRow { .reason = "the command line carries an argument no worker passes to a compiler",
                               .status = DispatchStatus::DeniedHere,
                               .outcome = DispatchOutcome::Refused,
                               .specifics = Specifics::Refusal },
        // No reason, for `Mismatched`'s: the launcher puts the sentence on the CACHE axis, and the
        // state says it -- `unauthenticated reply` is a line no other state emits (W-4).
        DispatchRecordingRow { .reason = {},
                               .status = DispatchStatus::Unauthenticated,
                               .outcome = DispatchOutcome::Unauthenticated,
                               .specifics = Specifics::None },
    } };
    static_assert(RowsInEnumeratorOrder(DispatchRecordingTable, &DispatchRecordingRow::status),
                  "DispatchRecordingTable must hold exactly one row per DispatchStatus, in enumerator order");

    /// What an operator reads for one kind of decline, and what to do about it.
    struct DeclineReasonRow
    {
        std::string_view reason; ///< The FIXED tally reason.
        DeclineCause cause {};   ///< Which cause this row describes.
        /// Whether the peer's words are recorded: only where they name what to DO -- the
        /// argument, the ceiling, the machine's own failure. Where they would name an endpoint or
        /// a code the reason already stands for, they stay on the verbose line.
        Specifics specifics {};
    };

    /// One row per `DeclineCause`, in enumerator order.
    ///
    /// Every reason is a FIXED string under `RecordFallback`'s rule, and here that is
    /// structural rather than remembered: the text is chosen by the CAUSE, so there
    /// is nowhere for an endpoint or an elapsed-seconds count to enter. The peer's
    /// own words -- which carry both, and which `DescribeOutcome` appends verbatim --
    /// stay on the verbose `Note` where they already correctly live.
    ///
    /// Each sentence names what an operator would DO, because that is the axis the
    /// rows are cut on. Two causes an operator answers identically would be one row;
    /// what may never share one is `NoToolchain`, `NoCapacity` and `Withdrawn`, which
    /// this repository's metrics rules already refuse to sum -- a misconfigured
    /// fleet, a fleet that is too small, and a fleet that is unavailable.
    constexpr EnumTable<DeclineCause, DeclineReasonRow> DeclineReasonTable { {
        DeclineReasonRow {
            .reason = "no worker serves this toolchain", .cause = DeclineCause::NoToolchain, .specifics = Specifics::None },
        DeclineReasonRow { .reason = "the fleet was full of its own work",
                           .cause = DeclineCause::NoCapacity,
                           .specifics = Specifics::None },
        DeclineReasonRow { .reason = "matching workers had withdrawn their slots",
                           .cause = DeclineCause::Withdrawn,
                           .specifics = Specifics::None },
        // Not the row above: the node's front door was full -- its in-flight byte budget or its
        // connection cap, one wire code for both. Peer text names an endpoint and figures that
        // change per refusal, so it stays on the verbose line (#1667).
        DeclineReasonRow { .reason = "a node had no room for another request (endpoint-busy)",
                           .cause = DeclineCause::NodeBusy,
                           .specifics = Specifics::None },
        DeclineReasonRow { .reason = "another client was already building this key",
                           .cause = DeclineCause::AlreadyBuilding,
                           .specifics = Specifics::None },
        DeclineReasonRow { .reason = "the only worker serving this toolchain is this machine",
                           .cause = DeclineCause::OwnMachine,
                           .specifics = Specifics::None },
        DeclineReasonRow {
            .reason = "the fleet refused this client", .cause = DeclineCause::NotPermitted, .specifics = Specifics::None },
        // What the machine could not do -- a lease it would not honour, a scratch root, a spawn.
        DeclineReasonRow {
            .reason = "the worker refused the job", .cause = DeclineCause::WorkerRefused, .specifics = Specifics::Refusal },
        // The argument, which is the whole of what an operator needs and nothing else names.
        DeclineReasonRow { .reason = "a worker would not take an argument of this compile",
                           .cause = DeclineCause::ArgumentRefused,
                           .specifics = Specifics::Refusal },
        // The ceiling the unit went over.
        DeclineReasonRow { .reason = "the job is larger than a worker accepts",
                           .cause = DeclineCause::TooLarge,
                           .specifics = Specifics::Refusal },
        // The worker's sentence names the cause word (ceiling, shed, killed) and the source.
        DeclineReasonRow { .reason = "a worker killed the compile for memory",
                           .cause = DeclineCause::MemoryKilled,
                           .specifics = Specifics::Refusal },
        DeclineReasonRow { .reason = "killed for memory twice, so compiled locally",
                           .cause = DeclineCause::KilledTwice,
                           .specifics = Specifics::None },
        DeclineReasonRow { .reason = "no machine's memory budget fits it, so compiled locally outside the ceiling",
                           .cause = DeclineCause::NeverFits,
                           .specifics = Specifics::None },
        // An exhausted redirect chain's message IS the last leader's endpoint: peer text, and
        // the verbose line's business rather than something to act on from the log.
        DeclineReasonRow {
            .reason = "the fleet named no leader to ask", .cause = DeclineCause::NoLeader, .specifics = Specifics::None },
        DeclineReasonRow { .reason = "the fleet's queue gave no answer, so this machine's node queued it here",
                           .cause = DeclineCause::NoFleetQueue,
                           .specifics = Specifics::None },
        DeclineReasonRow { .reason = "this launcher and the fleet disagree about the wire",
                           .cause = DeclineCause::ProtocolMismatch,
                           .specifics = Specifics::None },
        DeclineReasonRow { .reason = "the fleet refused with a reason this launcher does not know",
                           .cause = DeclineCause::Unrecognised,
                           .specifics = Specifics::None },
    } };
    static_assert(RowsInEnumeratorOrder(DeclineReasonTable, &DeclineReasonRow::cause),
                  "DeclineReasonTable must hold exactly one row per DeclineCause, in enumerator order");
    static_assert(std::ranges::none_of(DeclineReasonTable,
                                       [](DeclineReasonRow const& row) { return row.specifics == Specifics::ByCause; }),
                  "a decline's row decides its specifics itself; ByCause here would name no answer");

    /// The tally reason for an UNREACHABLE fleet, by how the LEASE exchange ended (#1668).
    ///
    /// "Could not be reached" was one sentence for two opposite halves: a connect that never
    /// completed and one that completed with no answer after it. Under a
    /// saturated host those have different remedies -- a connect bound against a reply
    /// bound, an accept loop against a busy reactor -- and the burst #1668 reports could
    /// not say which it was. Each a fixed sentence, so the tally still counts by cause and
    /// never by endpoint. `None` is a lease that COMPLETED: what was unreachable came after
    /// it, and the sentence stays the general one.
    ///
    /// **A completed connect is not an accepted one**: the kernel completes the handshake into
    /// the accept queue before the scheduler's loop takes it, so `Expired` names a connection,
    /// never the scheduler's acceptance of it. `Unreached` covers a name that did not resolve as
    /// well, since nothing was dialled then either.
    struct UnreachableReasonRow
    {
        TransportFailure failure; ///< How the lease exchange ended.
        std::string_view reason;  ///< What the tally records.
    };

    constexpr EnumTable<TransportFailure, UnreachableReasonRow> UnreachableReasonTable { {
        UnreachableReasonRow { .failure = TransportFailure::None,
                               .reason =
                                   DispatchRecordingTable[static_cast<std::size_t>(DispatchStatus::Unavailable)].reason },
        UnreachableReasonRow { .failure = TransportFailure::Unreached,
                               .reason = "the scheduler made no connection: its name did not resolve, it refused, or "
                                         "no connection completed within the connect bound" },
        UnreachableReasonRow { .failure = TransportFailure::PeerLost,
                               .reason = "the scheduler's connection broke before it answered" },
        UnreachableReasonRow { .failure = TransportFailure::Expired,
                               .reason = "the scheduler connected, and no answer arrived within the bound" },
        UnreachableReasonRow { .failure = TransportFailure::Silent, .reason = "the scheduler stopped reporting progress" },
    } };
    static_assert(RowsInEnumeratorOrder(UnreachableReasonTable, &UnreachableReasonRow::failure),
                  "UnreachableReasonTable must hold exactly one row per TransportFailure, in enumerator order");

    /// Widest label the distribution section can print.
    ///
    /// Over the rows that are actually printed: a `NoFleet` row never is, so folding
    /// its label in would pad every line for text that never appears. Derived rather
    /// than counted by eye, or a longer state added later silently breaks the
    /// alignment of every line above it.
    [[nodiscard]] consteval std::size_t WidestDispatchLabel()
    {
        std::size_t widest = 0;
        for (auto const& row: DispatchTable)
            if (row.reach != FleetReach::NoFleet)
                widest = (std::max) (widest, row.label.size());
        return widest;
    }
    constexpr std::size_t DispatchLabelWidth = WidestDispatchLabel();

    /// Decode a log line's dispatch token.
    ///
    /// `core::findOrNull` rather than `std::ranges::find`: the table is a `std::array`,
    /// whose iterator is a raw pointer on libc++ and a class type on the MSVC STL,
    /// and every spelling of the local either trips `readability-qualified-auto` on
    /// one or `modernize-use-auto` on the other. `Core/Ranges.hpp` exists to resolve
    /// that once — this file learnt it the way its header says people do.
    ///
    /// @param token The token as written.
    /// @return The state it names, or `Unknown` for anything this build does not
    ///         recognise — a token from a LATER build says nothing this one can
    ///         report on, and guessing at it would be a claim about a fleet.
    [[nodiscard]] DispatchOutcome ParseDispatchOutcome(std::string_view token)
    {
        auto const* const row = core::findOrNull(DispatchTable, token, &DispatchRow::token);
        return row != nullptr ? row->outcome : DispatchOutcome::Unknown;
    }

    /// Whether the cache was ASKED for this compile's object, which is what a hit rate is rated
    /// against: a hit, a miss, a hit `PACE_VERIFY` rejected (the cache answered, wrongly),
    /// and a compile an input moved during (the cache was asked and did not hit). Not a compile
    /// the launcher refused to key, nor one whose cache could not be reached.
    ///
    /// The one definition: the tally's `Servable()` and the trend chart's per-day bucket both ask
    /// it, and the `switch` has no `default`, so a new outcome is decided here or does not build.
    /// @param outcome A record's outcome.
    /// @return True when it belongs in the hit rate's denominator.
    [[nodiscard]] constexpr bool CountsAsServable(Outcome outcome) noexcept
    {
        switch (outcome)
        {
            case Outcome::Hit:
            case Outcome::Miss:
            case Outcome::VerifyMismatch:
            case Outcome::InputsMoved:
            case Outcome::StoreFailed:
            case Outcome::Stale:
            case Outcome::VerifyFailed:
            case Outcome::VerifyCrossCheckout:
                return true;
            case Outcome::Uncacheable:
            case Outcome::Unavailable:
                break;
        }
        return false;
    }

    /// Per-group tallies folded from the log.
    struct Tally
    {
        std::uint64_t hits {};
        std::uint64_t misses {};
        std::uint64_t uncacheable {};
        std::uint64_t unavailable {};
        std::uint64_t exitCodes {};      ///< Records that carry an exit code at all.
        std::uint64_t compilesFailed {}; ///< Of those, a non-zero one.
        std::uint64_t queuedMsTotal {};  ///< Slot wait summed over the records that carry one.
        std::uint64_t queuedCount {};    ///< Records that carry a slot wait at all.
        /// Largest peak memory any record reported, in bytes; absent when none did.
        std::optional<std::uint64_t> peakMemoryMax;
        /// Compiles the launcher ran itself, by what defended them against memory, keyed by the log's token (#1770).
        std::map<std::string, std::uint64_t> localDefenses;
        /// Of those, the ones no queue held (#1818): the machine's slots and memory budget did not bound them.
        std::uint64_t localUnqueued {};
        /// Hits `PACE_VERIFY` rejected; see `Outcome::VerifyMismatch`.
        std::uint64_t verifyMismatches {};
        /// Verified hits built in another checkout; see `Outcome::VerifyCrossCheckout`.
        std::uint64_t crossCheckoutHits {};
        /// Compiles an input changed during; see `Outcome::InputsMoved`.
        std::uint64_t inputsMoved {};
        /// Compiles whose STORE was not taken; see `Outcome::StoreFailed`.
        std::uint64_t storeFailures {};
        /// Hits refused as stale and recompiled; see `Outcome::Stale`.
        std::uint64_t staleHits {};
        /// Verified hits whose fresh compile failed; see `Outcome::VerifyFailed`.
        std::uint64_t verifyFailures {};
        /// Records `CountsAsServable` admits; read through `Servable()`.
        std::uint64_t servableCount {};

        // Full sample sets, not running sums: the point of the distribution is the
        // shape (a bimodal miss profile means something an average hides).
        std::vector<std::uint64_t> hitMs;
        std::vector<std::uint64_t> missMs;

        // Phase split of the hit path. A hit still preprocesses to derive its key,
        // so total hit latency alone cannot say whether the cache or the compiler
        // front end is the slow part.
        std::vector<std::uint64_t> hitPreprocessMs;
        std::vector<std::uint64_t> hitCacheMs;

        /// Hits served through the manifest shortcut, and how long validating it
        /// took. Split out because these hits skip preprocessing entirely, so
        /// averaging them with preprocessed hits would hide the improvement.
        std::uint64_t directHits {};
        std::vector<std::uint64_t> directMs;

        /// Fall-back reason -> count, so an "unavailable" figure is actionable.
        std::map<std::string, std::uint64_t> reasons;

        /// One counter per `DispatchOutcome`, indexed by the enumerator itself.
        ///
        /// An array rather than a named member per state: every consumer wants the
        /// whole vocabulary at once — the report walks it, and both "does this
        /// machine distribute at all" and "what fraction of what we asked for came
        /// back" are subset sums over it — so a member each would be one more place
        /// to forget when the next state is added.
        EnumTable<DispatchOutcome, std::uint64_t> dispatch {};

        /// Dispatch fall-back reason -> count, kept apart from `reasons` above
        /// because a fleet failure and a cache failure are fixed in different
        /// places; see `Record::dispatchDetail`.
        std::map<std::string, std::uint64_t> dispatchReasons;

        [[nodiscard]] std::uint64_t Total() const noexcept
        {
            return hits + misses + uncacheable + unavailable + verifyMismatches + inputsMoved + storeFailures + staleHits
                   + verifyFailures + crossCheckoutHits;
        }

        /// The compiles the cache was ASKED for, which is what a hit rate is rated against;
        /// which outcomes those are is `CountsAsServable`'s answer, never restated here.
        [[nodiscard]] std::uint64_t Servable() const noexcept
        {
            return servableCount;
        }

        /// Sum the per-state dispatch counters whose row has @p column set.
        ///
        /// One function taking the threshold rather than one per question: the two
        /// callers differ only by where they cut the axis, which is the copy-paste
        /// this project's guidelines name outright.
        /// @param atLeast How far a state must have got to be counted.
        /// @return The total across every state that got at least that far.
        [[nodiscard]] std::uint64_t DispatchTotal(FleetReach atLeast) const noexcept
        {
            std::uint64_t total = 0;
            for (auto const& row: DispatchTable)
                if (row.reach >= atLeast)
                    total += dispatch[static_cast<std::size_t>(row.outcome)];
            return total;
        }
    };

    /// One line of the distribution section: a state and how many compiles it holds.
    struct DispatchLine
    {
        /// Non-owning, into the `constexpr` table above, which has static storage
        /// duration and outlives every caller.
        DispatchRow const* row;
        std::uint64_t count;
    };

    /// Which rows a distribution report shows, and with what counts.
    ///
    /// **The selection lives here and only the formatting lives in each renderer.**
    /// The two reports differ in how they print and must not differ in what they
    /// print — written out per renderer, that is a promise nothing enforces, and the
    /// zero-suppression rule below would have to be changed in two places to stay
    /// true in one.
    ///
    /// Empty when no record came from a launcher that had a fleet to ask, which is
    /// how both reports spell "render nothing at all". That is the load-bearing
    /// half: a launcher with no scheduler must report NO fleet, never a fleet that
    /// failed every time — an absence rendered as a total failure is the defect
    /// `NoUpstream`'s honest `false` produced when a node with no shared cache
    /// reported a 100% upstream failure rate.
    ///
    /// @param tally The folded records.
    /// @return The lines to print, in enumerator order.
    [[nodiscard]] std::vector<DispatchLine> VisibleDispatchLines(Tally const& tally)
    {
        if (tally.DispatchTotal(FleetReach::NotAsked) == 0)
            return {};

        std::vector<DispatchLine> lines;
        for (auto const& row: DispatchTable)
        {
            if (row.reach == FleetReach::NoFleet)
                continue;
            auto const count = tally.dispatch[static_cast<std::size_t>(row.outcome)];
            // A zero state is dropped rather than printed: with this many of them,
            // listing every zero buries the one or two an operator came to read.
            // `Dispatched` is the deliberate exception -- a fleet that dispatched
            // NOTHING is precisely the case this section exists to make visible, and
            // omitting its line would read as "no data" rather than as "none".
            if (count == 0 && row.outcome != DispatchOutcome::Dispatched)
                continue;
            lines.push_back(DispatchLine { .row = &row, .count = count });
        }
        return lines;
    }

    [[nodiscard]] std::uint64_t ParseUnsigned(std::string_view text)
    {
        std::uint64_t value = 0;
        std::from_chars(text.data(), text.data() + text.size(), value);
        return value;
    }

    [[nodiscard]] Outcome ParseOutcome(std::string_view token)
    {
        if (token == "HIT")
            return Outcome::Hit;
        if (token == "MISS")
            return Outcome::Miss;
        if (token == "UNCACHEABLE")
            return Outcome::Uncacheable;
        if (token == "VERIFY-MISMATCH")
            return Outcome::VerifyMismatch;
        if (token == "INPUTS-MOVED")
            return Outcome::InputsMoved;
        if (token == "STORE-FAILED")
            return Outcome::StoreFailed;
        if (token == "STALE")
            return Outcome::Stale;
        if (token == "VERIFY-FAILED")
            return Outcome::VerifyFailed;
        if (token == "VERIFY-CROSS-CHECKOUT")
            return Outcome::VerifyCrossCheckout;
        return Outcome::Unavailable;
    }

    /// The marker that opens every line written in an explicit format version: `v` and the number.
    ///
    /// An outcome token is an uppercase word, so no line from before the marker can begin with one.
    constexpr std::string_view LogVersionPrefix = "v";

    /// The format this build writes. **Bumped whenever `LogColumnTable` changes in any way** --
    /// order, meaning, count -- because the version is the only thing a reader can check; the
    /// arity that stood in for it is a count, and two formats can share a count.
    constexpr unsigned CurrentLogVersion = 4;

    /// One column of a current-format line, in the order it is written.
    ///
    /// **Persisted: the enumerator values ARE the on-disk column order**, so they are spelled out,
    /// and a change to them is a change to `CurrentLogVersion`.
    enum class LogColumn : std::uint8_t
    {
        Outcome = 0,
        PrefetchGroup = 1,
        ValueBytes = 2,
        ElapsedMs = 3,
        Source = 4,
        Detail = 5,
        PreprocessMs = 6,
        CacheMs = 7,
        DirectMs = 8,
        DirectHit = 9,
        TimestampUnixSeconds = 10,
        Dispatch = 11,
        DispatchDetail = 12,
        DispatchSpecifics = 13,
        ExitCode = 14,
        QueuedMs = 15,
        PeakMemoryBytes = 16,
        /// Version 4 (#1770): what defended a compile the launcher ran itself against memory.
        LocalDefense = 17,
        Last = 18,
    };

    /// How many leading columns each version this build reads wrote: columns are only ever APPENDED, so an older
    /// line is the current table's prefix and is read by it, the columns it lacks left as a record defaults them.
    struct LogVersionRow
    {
        unsigned version;      ///< The `v<n>` marker.
        LogColumn firstAbsent; ///< The first column that version did not write; `Last` for the current one.
    };

    /// Every versioned format this build reads.
    constexpr std::array LogVersionTable {
        LogVersionRow { .version = 3, .firstAbsent = LogColumn::LocalDefense },
        LogVersionRow { .version = CurrentLogVersion, .firstAbsent = LogColumn::Last },
    };

    /// How one column is written and read.
    struct LogColumnRow
    {
        LogColumn column;                                       ///< Which column.
        std::string_view name;                                  ///< What a reader of the file calls it.
        void (*write)(Record const& record, std::string& line); ///< Appends the column's text.
        void (*read)(std::string_view text, Record& record);    ///< Sets the record from it.
    };

    /// Parse an integer reading (an exit code, a wait, a byte count); nothing for empty text or
    /// text that is not one.
    template <typename Integer>
    [[nodiscard]] std::optional<Integer> ParseOptionalInteger(std::string_view text)
    {
        Integer value {};
        auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (text.empty() || error != std::errc {} || end != text.data() + text.size())
            return std::nullopt;
        return value;
    }

    /// Append an optional reading's digits; an absent one writes the empty field.
    void WriteOptionalUnsigned(std::optional<std::uint64_t> const& value, std::string& line)
    {
        if (value.has_value())
            line += std::to_string(*value);
    }

    /// Every column of the current format, in the order it is written: the ONE description of a
    /// version-3 line, which the writer and the reader both walk.
    constexpr EnumTable<LogColumn, LogColumnRow> LogColumnTable { {
        { .column = LogColumn::Outcome,
          .name = "outcome",
          .write = [](Record const& r, std::string& l) { l += ToStringView(r.outcome); },
          .read = [](std::string_view t, Record& r) { r.outcome = ParseOutcome(t); } },
        { .column = LogColumn::PrefetchGroup,
          .name = "prefetch-group",
          .write = [](Record const& r, std::string& l) { l += Sanitize(r.prefetchGroup); },
          .read = [](std::string_view t, Record& r) { r.prefetchGroup = std::string { t }; } },
        { .column = LogColumn::ValueBytes,
          .name = "value-bytes",
          .write = [](Record const& r, std::string& l) { l += std::to_string(r.valueBytes); },
          .read = [](std::string_view t, Record& r) { r.valueBytes = ParseUnsigned(t); } },
        { .column = LogColumn::ElapsedMs,
          .name = "elapsed-ms",
          .write = [](Record const& r, std::string& l) { l += std::to_string(r.elapsedMs); },
          .read = [](std::string_view t, Record& r) { r.elapsedMs = ParseUnsigned(t); } },
        { .column = LogColumn::Source,
          .name = "source",
          .write = [](Record const& r, std::string& l) { l += Sanitize(r.source); },
          .read = [](std::string_view t, Record& r) { r.source = std::string { t }; } },
        { .column = LogColumn::Detail,
          .name = "detail",
          .write = [](Record const& r, std::string& l) { l += Sanitize(r.detail); },
          .read = [](std::string_view t, Record& r) { r.detail = std::string { t }; } },
        { .column = LogColumn::PreprocessMs,
          .name = "preprocess-ms",
          .write = [](Record const& r, std::string& l) { l += std::to_string(r.preprocessMs); },
          .read =
              [](std::string_view t, Record& r) {
                  r.preprocessMs = ParseUnsigned(t);
                  r.hasPhaseColumns = true;
              } },
        { .column = LogColumn::CacheMs,
          .name = "cache-ms",
          .write = [](Record const& r, std::string& l) { l += std::to_string(r.cacheMs); },
          .read = [](std::string_view t, Record& r) { r.cacheMs = ParseUnsigned(t); } },
        { .column = LogColumn::DirectMs,
          .name = "direct-ms",
          .write = [](Record const& r, std::string& l) { l += std::to_string(r.directMs); },
          .read = [](std::string_view t, Record& r) { r.directMs = ParseUnsigned(t); } },
        { .column = LogColumn::DirectHit,
          .name = "direct-hit",
          .write = [](Record const& r, std::string& l) { l += r.directHit ? "1" : "0"; },
          .read = [](std::string_view t, Record& r) { r.directHit = t == "1"; } },
        { .column = LogColumn::TimestampUnixSeconds,
          .name = "timestamp",
          .write = [](Record const& r, std::string& l) { l += std::to_string(r.timestampUnixSeconds); },
          .read = [](std::string_view t, Record& r) { r.timestampUnixSeconds = ParseUnsigned(t); } },
        { .column = LogColumn::Dispatch,
          .name = "dispatch",
          .write = [](Record const& r, std::string& l) { l += ToStringView(r.dispatch); },
          .read = [](std::string_view t, Record& r) { r.dispatch = ParseDispatchOutcome(t); } },
        { .column = LogColumn::DispatchDetail,
          .name = "dispatch-detail",
          .write = [](Record const& r, std::string& l) { l += Sanitize(r.dispatchDetail); },
          .read = [](std::string_view t, Record& r) { r.dispatchDetail = std::string { t }; } },
        { .column = LogColumn::DispatchSpecifics,
          .name = "dispatch-specifics",
          .write = [](Record const& r, std::string& l) { l += BoundedSpecifics(r.dispatchSpecifics); },
          .read = [](std::string_view t, Record& r) { r.dispatchSpecifics = std::string { t }; } },
        { .column = LogColumn::ExitCode,
          .name = "exit-code",
          .write =
              [](Record const& r, std::string& l) {
                  if (r.exitCode.has_value())
                      l += std::to_string(*r.exitCode);
              },
          .read = [](std::string_view t, Record& r) { r.exitCode = ParseOptionalInteger<std::int32_t>(t); } },
        { .column = LogColumn::QueuedMs,
          .name = "queued-ms",
          .write = [](Record const& r, std::string& l) { WriteOptionalUnsigned(r.queuedMs, l); },
          .read = [](std::string_view t, Record& r) { r.queuedMs = ParseOptionalInteger<std::uint64_t>(t); } },
        { .column = LogColumn::PeakMemoryBytes,
          .name = "peak-memory-bytes",
          .write = [](Record const& r, std::string& l) { WriteOptionalUnsigned(r.peakMemoryBytes, l); },
          .read = [](std::string_view t, Record& r) { r.peakMemoryBytes = ParseOptionalInteger<std::uint64_t>(t); } },
        { .column = LogColumn::LocalDefense,
          .name = "local-defense",
          .write =
              [](Record const& r, std::string& l) {
                  if (r.localDefense.has_value())
                      l += LocalDefenseToken(*r.localDefense);
              },
          .read = [](std::string_view t, Record& r) { r.localDefense = ParseLocalDefenseToken(t); } },
    } };
    static_assert(RowsInEnumeratorOrder(LogColumnTable, &LogColumnRow::column),
                  "LogColumnTable must hold one row per LogColumn, in enumerator order -- which is the column order");

    /// The format version a line's first field names, when it names one.
    /// @param first The line's first field.
    /// @return The version; nothing for a line from before versions were written (version 1).
    [[nodiscard]] std::optional<unsigned> LineVersion(std::string_view first)
    {
        if (!first.starts_with(LogVersionPrefix) || first.size() == LogVersionPrefix.size())
            return std::nullopt;
        unsigned version = 0;
        auto const digits = first.substr(LogVersionPrefix.size());
        auto const [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), version);
        if (error != std::errc {} || end != digits.data() + digits.size())
            return std::nullopt;
        return version;
    }

    /// Write one record as a current-format line, newline included.
    /// @param record The record. @return The line.
    [[nodiscard]] std::string EncodeLine(Record const& record)
    {
        auto line = std::format("{}{}", LogVersionPrefix, CurrentLogVersion);
        for (auto const& row: LogColumnTable)
        {
            line += FieldSeparator;
            row.write(record, line);
        }
        line += '\n';
        return line;
    }

    /// Rebuild a `Record` from one log line's already-split fields.
    ///
    /// Every trailing field predates the one before it in the log's history —
    /// the phase columns, the direct-hit flag, the timestamp — so each is only
    /// read when present, exactly mirroring what `AppendRecord` would have
    /// written at that time. This is the one place that decodes a line; both
    /// `ParseLog` and (through it) `FormatReport` fold over its output rather
    /// than re-reading fields themselves.
    [[nodiscard]] Record DecodeFields(std::vector<std::string_view> const& fields)
    {
        Record record;
        record.outcome = ParseOutcome(fields[0]);
        record.prefetchGroup = std::string { fields[1] };
        record.valueBytes = ParseUnsigned(fields[2]);
        record.elapsedMs = ParseUnsigned(fields[3]);
        if (fields.size() >= 5)
            record.source = std::string { fields[4] };
        if (fields.size() >= 6)
            record.detail = std::string { fields[5] };
        if (fields.size() >= 8)
        {
            record.preprocessMs = ParseUnsigned(fields[6]);
            record.cacheMs = ParseUnsigned(fields[7]);
            record.hasPhaseColumns = true;
        }
        if (fields.size() >= 9)
            record.directMs = ParseUnsigned(fields[8]);
        if (fields.size() >= 10)
            record.directHit = fields[9] == "1";
        if (fields.size() >= 11)
            record.timestampUnixSeconds = ParseUnsigned(fields[10]);
        // The dispatch axis is the newest pair of columns. A line without them
        // leaves `dispatch` at `Unknown`, which is the point: a pre-upgrade record
        // is silent about distribution, and reading that silence as `NotConfigured`
        // would turn a missing column into a claim that the operator has no fleet.
        if (fields.size() >= 12)
            record.dispatch = ParseDispatchOutcome(fields[11]);
        if (fields.size() >= 13)
            record.dispatchDetail = std::string { fields[12] };
        // Newer still, and read only when present for the same reason: a line from before it
        // says nothing about which argument was refused, which is not the same as "none".
        if (fields.size() >= 14)
            record.dispatchSpecifics = std::string { fields[13] };
        return record;
    }

    /// Read one log line's already-split fields, whichever format wrote it.
    ///
    /// Three readings and no fourth. A line that opens with a version marker is read by THAT
    /// version's column table, and only when every column is there; a line without one was written
    /// before versions were, and is read by arity as it always was (`DecodeFields`); a version this
    /// build does not know is SKIPPED -- never read by position, which would take a later build's
    /// columns for this one's and put an exit code where a byte count was.
    /// @param fields The line's fields.
    /// @return The record, or nothing for a line this build cannot read.
    [[nodiscard]] std::optional<Record> DecodeLine(std::vector<std::string_view> const& fields)
    {
        if (fields.empty())
            return std::nullopt;
        auto const version = LineVersion(fields.front());
        if (!version.has_value())
        {
            if (fields.size() < 4)
                return std::nullopt;
            return DecodeFields(fields);
        }
        auto const* const format = core::findOrNull(LogVersionTable, *version, &LogVersionRow::version);
        auto const columns = format == nullptr ? std::size_t {} : static_cast<std::size_t>(format->firstAbsent);
        if (format == nullptr || fields.size() != columns + 1)
            return std::nullopt;
        Record record;
        for (auto const& row: LogColumnTable | std::views::take(columns))
            row.read(fields[static_cast<std::size_t>(row.column) + 1], record);
        return record;
    }

    /// Split a log line into its tab-separated fields.
    [[nodiscard]] std::vector<std::string_view> SplitFields(std::string_view line)
    {
        std::vector<std::string_view> fields;
        std::size_t start = 0;
        while (start <= line.size())
        {
            auto const end = line.find(FieldSeparator, start);
            if (end == std::string_view::npos)
            {
                fields.emplace_back(line.substr(start));
                break;
            }
            fields.emplace_back(line.substr(start, end - start));
            start = end + 1;
        }
        return fields;
    }

    /// Rank a name -> count tally most-frequent first.
    ///
    /// Five call sites want exactly this — the cache's fall-back reasons, the
    /// dispatch axis's, and the never-cached attribution, each in both reports — and
    /// it was written out at each of them.
    /// @param counts The tally.
    /// @return The pairs, descending by count.
    [[nodiscard]] std::vector<std::pair<std::string, std::uint64_t>> RankedByCount(
        std::map<std::string, std::uint64_t> const& counts)
    {
        std::vector<std::pair<std::string, std::uint64_t>> ranked { counts.begin(), counts.end() };
        std::ranges::sort(ranked, [](auto const& a, auto const& b) { return a.second > b.second; });
        return ranked;
    }

    /// Render a percentage with one decimal, guarding the empty case.
    [[nodiscard]] std::string Percent(std::uint64_t part, std::uint64_t whole)
    {
        if (whole == 0)
            return "n/a";
        double const pct = 100.0 * static_cast<double>(part) / static_cast<double>(whole);
        std::array<char, 32> buffer {};
        auto const written = std::snprintf(buffer.data(), buffer.size(), "%.1f%%", pct);
        return written > 0 ? std::string { buffer.data(), static_cast<std::size_t>(written) } : "n/a";
    }

    /// One decimal place, for the wait and memory figures the report prints.
    [[nodiscard]] std::string FormatDecimal(double value)
    {
        return std::format("{:.1f}", value);
    }

    /// Format one millisecond boundary compactly: sub-second in ms, above in s with a
    /// decimal only where the value is not a whole second.
    [[nodiscard]] std::string FormatMs(std::uint64_t ms)
    {
        std::array<char, 32> buffer {};
        int written = 0;
        if (ms < 1000)
            written = std::snprintf(buffer.data(), buffer.size(), "%llums", static_cast<unsigned long long>(ms));
        else if (ms % 1000 == 0)
            written = std::snprintf(buffer.data(), buffer.size(), "%llus", static_cast<unsigned long long>(ms / 1000));
        else
            written = std::snprintf(buffer.data(), buffer.size(), "%.1fs", static_cast<double>(ms) / 1000.0);
        return written > 0 ? std::string { buffer.data(), static_cast<std::size_t>(written) } : "?";
    }

    /// The percentile of a sorted sample set, by nearest-rank.
    [[nodiscard]] std::uint64_t Percentile(std::vector<std::uint64_t> const& sorted, double fraction)
    {
        if (sorted.empty())
            return 0;
        auto const scaled = fraction * static_cast<double>(sorted.size() - 1);
        auto const index = static_cast<std::size_t>(std::lround(scaled));
        return sorted[index < sorted.size() ? index : sorted.size() - 1];
    }

    /// Ramp of ASCII characters, ordered by visual weight, so one character conveys a
    /// bucket's height.
    ///
    /// Deliberately ASCII rather than Unicode block elements: the launcher writes to
    /// whatever console the build runs in, and a Windows console using a legacy ANSI
    /// code page renders UTF-8 block bytes as mojibake (`▄` arrives as `Γûä`), which
    /// made the report unreadable in exactly the place it is most used.
    constexpr std::array<char, 8> RampGlyphs { '.', ':', '-', '=', '+', '*', '#', '@' };

    /// Render one latency sample set as a single-line sparkline over buckets derived
    /// from the data itself.
    ///
    /// The bucket edges are linear across the observed min..max rather than a fixed
    /// ladder: a fixed ladder's widest bucket swallowed whatever it could not
    /// resolve, so a 2 s hit and a 240 s hit both read as ">10s" and the shape of a
    /// tight cluster collapsed into one bar. Deriving the edges keeps the resolution
    /// on the range that actually occurred.
    void AppendHistogram(std::ostringstream& out,
                         std::string_view title,
                         std::vector<std::uint64_t> const& samples,
                         std::string_view indent)
    {
        if (samples.empty())
            return;

        std::vector<std::uint64_t> sorted { samples };
        std::ranges::sort(sorted);
        auto const low = sorted.front();
        auto const high = sorted.back();

        // A degenerate range (every sample identical) has no shape to plot; the
        // summary line still carries the value, so report it without a sparkline.
        if (low == high)
        {
            out << indent << title << "  " << samples.size() << " samples  all " << FormatMs(low) << '\n';
            return;
        }

        constexpr std::size_t BucketCount = 24;
        std::array<std::uint64_t, BucketCount> counts {};
        auto const span = high - low;
        for (std::uint64_t const sample: samples)
        {
            // Scale into [0, BucketCount-1]; the max sample lands in the last bucket.
            auto const offset = static_cast<double>(sample - low) / static_cast<double>(span);
            auto index = static_cast<std::size_t>(offset * static_cast<double>(BucketCount));
            if (index >= BucketCount)
                index = BucketCount - 1;
            ++counts[index];
        }

        auto const peak = *std::ranges::max_element(counts);
        if (peak == 0)
            return;

        std::string spark;
        for (auto const count: counts)
        {
            if (count == 0)
            {
                spark += ' ';
                continue;
            }
            // Non-empty buckets start at glyph 1, so a single outlier stays visible
            // next to a tall neighbour instead of rendering as the faintest mark.
            auto const scaled =
                (static_cast<double>(count) / static_cast<double>(peak)) * static_cast<double>(RampGlyphs.size() - 1);
            auto const glyph = static_cast<std::size_t>(std::lround(scaled));
            spark += RampGlyphs[glyph < RampGlyphs.size() ? glyph : RampGlyphs.size() - 1];
        }

        out << indent << title << "  " << samples.size() << " samples  " << FormatMs(low) << '-' << FormatMs(high) << '\n';
        out << indent << "  " << spark << "  p50=" << FormatMs(Percentile(sorted, 0.50))
            << " p95=" << FormatMs(Percentile(sorted, 0.95)) << " max=" << FormatMs(high) << '\n';
    }

    /// Render the distribution axis — or nothing at all when there is no fleet.
    ///
    /// Which rows appear and why is `VisibleDispatchLines`; this is only how they
    /// look in a terminal.
    /// @param out Report stream.
    /// @param tally The folded records.
    /// @param palette Colours, or the empty palette for plain output.
    void AppendDispatchLines(std::ostringstream& out, Tally const& tally, StatsPalette const& palette)
    {
        auto const lines = VisibleDispatchLines(tally);
        if (lines.empty())
            return;

        auto const asked = tally.DispatchTotal(FleetReach::Asked);
        out << "  distribution\n";
        for (auto const& [row, count]: lines)
        {
            out << "    " << std::format("{:<{}}", row->label, DispatchLabelWidth) << ": "
                << Colorize(std::to_string(count), palette.*row->tone, palette.reset);
            if (row->outcome == DispatchOutcome::Dispatched)
                out << "  (" << Percent(count, asked) << " of " << asked << " asked of the fleet)";
            out << '\n';
        }

        if (!tally.dispatchReasons.empty())
        {
            out << "    why distribution did not help\n";
            for (auto const& [reason, count]: RankedByCount(tally.dispatchReasons))
                out << "      " << Colorize(std::to_string(count) + "x", palette.bad, palette.reset) << "  " << reason
                    << '\n';
        }
    }

    void AppendTallyLines(std::ostringstream& out, Tally const& tally, StatsPalette const& palette)
    {
        // Rate the cache against the compiles it could actually serve. Dividing by
        // every invocation blends "the cache did not have it" with "the cache was
        // unreachable", so an outage reads as a poor hit rate and hides its own cause.
        auto const servable = tally.Servable();

        out << "  compiles     : " << tally.Total() << '\n'
            << "  hits         : " << Colorize(std::to_string(tally.hits), palette.good, palette.reset) << "  ("
            << Percent(tally.hits, servable) << " of " << servable << " cacheable)\n";
        if (tally.directHits > 0)
            out << "    via direct : " << tally.directHits << "  (" << Percent(tally.directHits, tally.hits)
                << " of hits, no preprocess)\n";
        out << "  misses       : " << Colorize(std::to_string(tally.misses), palette.neutral, palette.reset) << '\n';
        if (tally.uncacheable > 0)
            out << "  uncacheable  : " << Colorize(std::to_string(tally.uncacheable), palette.neutral, palette.reset)
                << '\n';
        if (tally.inputsMoved > 0)
            out << "  inputs moved : " << Colorize(std::to_string(tally.inputsMoved), palette.neutral, palette.reset)
                << "  (an input changed while the key was taken or during the compile; object not stored)\n";
        if (tally.unavailable > 0)
            out << "  unavailable  : " << Colorize(std::to_string(tally.unavailable), palette.bad, palette.reset) << "  ("
                << Percent(tally.unavailable, tally.Total()) << " of all compiles -- "
                << Colorize("CACHE NOT REACHED", palette.bad, palette.reset) << ")\n";
        if (tally.verifyMismatches > 0)
            out << "  wrong object : " << Colorize(std::to_string(tally.verifyMismatches), palette.bad, palette.reset)
                << "  (hits PACE_VERIFY rejected -- " << Colorize("WRONG OBJECT SERVED", palette.bad, palette.reset)
                << "; the fresh compile was used)\n";
        if (tally.crossCheckoutHits > 0)
            out << "  elsewhere    : " << Colorize(std::to_string(tally.crossCheckoutHits), palette.neutral, palette.reset)
                << "  (hits PACE_VERIFY found built in another checkout -- shared by design; the fresh compile was "
                   "used)\n";
        if (tally.verifyFailures > 0)
            out << "  verify failed: " << Colorize(std::to_string(tally.verifyFailures), palette.bad, palette.reset)
                << "  (hits PACE_VERIFY could not recompile -- the source no longer compiles, so the served object is "
                   "suspect)\n";
        if (tally.staleHits > 0)
            out << "  stale hits   : " << Colorize(std::to_string(tally.staleHits), palette.neutral, palette.reset)
                << "  (entries whose dependency record no longer held; recompiled and re-stored)\n";
        if (tally.storeFailures > 0)
            out << "  store failed : " << Colorize(std::to_string(tally.storeFailures), palette.bad, palette.reset)
                << "  (compiled, and the cache did not take the object -- the next build misses again)\n";

        if (!tally.reasons.empty())
        {
            out << "  fall-back reasons\n";
            for (auto const& [reason, count]: RankedByCount(tally.reasons))
                out << "    " << Colorize(std::to_string(count) + "x", palette.bad, palette.reset) << "  " << reason << '\n';
        }

        // Only over records that say: a line from before the exit code was recorded is not a success.
        if (tally.exitCodes > 0)
            out << "  compile failed: "
                << Colorize(std::to_string(tally.compilesFailed),
                            tally.compilesFailed > 0 ? palette.bad : palette.neutral,
                            palette.reset)
                << " of " << tally.exitCodes << " that recorded an exit code\n";
        if (tally.queuedCount > 0)
            out << "  waited " << FormatDecimal(static_cast<double>(tally.queuedMsTotal) / 1000.0)
                << " s for a compile slot (" << tally.queuedCount
                << (tally.queuedCount == 1 ? " compile)\n" : " compiles)\n");
        if (tally.peakMemoryMax.has_value())
            out << "  peak compile memory "
                << FormatDecimal(static_cast<double>(*tally.peakMemoryMax) / static_cast<double>(1ULL << 30)) << " GiB\n";
        // Every way a local compile was defended, named: a defense that is silently off is the failure (#1770).
        if (!tally.localDefenses.empty())
        {
            out << "  local compiles by memory defense:\n";
            for (auto const& [token, count]: RankedByCount(tally.localDefenses))
                out << "    " << count << "x  " << token << '\n';
        }

        if (tally.localUnqueued > 0)
            out << "  local compiles no queue held: "
                << Colorize(std::to_string(tally.localUnqueued), palette.neutral, palette.reset)
                << "  (no node answered, so its slots and memory budget did not bound them)\n";

        AppendDispatchLines(out, tally, palette);

        if (!tally.hitMs.empty() || !tally.missMs.empty())
        {
            out << '\n';
            AppendHistogram(out, "hit latency  ", tally.hitMs, "  ");
            // Attribute a slow hit: preprocessing to derive the key is unavoidable
            // work the cache cannot remove, so showing it beside the cache time says
            // whether tuning the daemon can help at all.
            AppendHistogram(out, "  preprocess ", tally.hitPreprocessMs, "  ");
            AppendHistogram(out, "  cache i/o  ", tally.hitCacheMs, "  ");
            AppendHistogram(out, "  direct val ", tally.directMs, "  ");
            if (!tally.hitMs.empty() && !tally.missMs.empty())
                out << '\n';
            AppendHistogram(out, "miss latency ", tally.missMs, "  ");
        }
    }

} // namespace

std::string_view ToStringView(Outcome outcome) noexcept
{
    switch (outcome)
    {
        case Outcome::Hit:
            return "HIT";
        case Outcome::Miss:
            return "MISS";
        case Outcome::Uncacheable:
            return "UNCACHEABLE";
        case Outcome::VerifyMismatch:
            return "VERIFY-MISMATCH";
        case Outcome::InputsMoved:
            return "INPUTS-MOVED";
        case Outcome::StoreFailed:
            return "STORE-FAILED";
        case Outcome::Stale:
            return "STALE";
        case Outcome::VerifyFailed:
            return "VERIFY-FAILED";
        case Outcome::VerifyCrossCheckout:
            return "VERIFY-CROSS-CHECKOUT";
        case Outcome::Unavailable:
            break;
    }
    return "UNAVAILABLE";
}

Outcome OutcomeOfServedHit(HitVerdict verdict) noexcept
{
    switch (verdict)
    {
        case HitVerdict::FreshCompileFailed:
            return Outcome::VerifyFailed;
        case HitVerdict::Mismatched:
        case HitVerdict::WrongDependencies:
            return Outcome::VerifyMismatch;
        // Not a hit either -- the verifier compiled to the same path, so the build links the
        // fresh object -- and not a wrong one (#1787).
        case HitVerdict::ForeignBuildPath:
            return Outcome::VerifyCrossCheckout;
        case HitVerdict::NotChecked:
        case HitVerdict::Matched:
        case HitVerdict::Inconclusive:
        case HitVerdict::Unsupported:
        case HitVerdict::Nondeterministic:
        case HitVerdict::OutputDiffers:
            break;
    }
    return Outcome::Hit;
}

DispatchRecording RecordingFor(DispatchStatus status, DeclineCause cause) noexcept
{
    // `Last` is an ordinary enumerator as far as the language is concerned, so a
    // caller can name it and every in-range promise here is prose. Answering
    // `Unknown` rather than reading past the table is the same answer this file
    // already gives one layer down, where a token from a later build says nothing
    // this build can report on -- an unnameable status is that situation reached
    // from the other side.
    if (static_cast<std::size_t>(status) >= EnumeratorCount<DispatchStatus>)
        return DispatchRecording { .reason = {}, .outcome = DispatchOutcome::Unknown };
    auto const& row = DispatchRecordingTable[static_cast<std::size_t>(status)];
    if (status != DispatchStatus::Declined)
        return DispatchRecording { .reason = row.reason, .outcome = row.outcome };

    // A decline's reason is chosen by its CAUSE. Asked the same question the status
    // arm above answers, and for the same reason: an unnameable cause says nothing
    // this build can report on rather than indexing past the table.
    if (static_cast<std::size_t>(cause) >= EnumeratorCount<DeclineCause>)
        return DispatchRecording { .reason = DeclineReasonTable[static_cast<std::size_t>(DeclineCause::Unrecognised)].reason,
                                   .outcome = row.outcome };
    return DispatchRecording { .reason = DeclineReasonTable[static_cast<std::size_t>(cause)].reason,
                               .outcome = row.outcome };
}

std::string_view UnreachableReasonFor(TransportFailure leaseTransport) noexcept
{
    auto const index = static_cast<std::size_t>(leaseTransport);
    return index < EnumeratorCount<TransportFailure> ? UnreachableReasonTable[index].reason
                                                     : UnreachableReasonTable[0].reason;
}

std::string SpecificsFor(DispatchResult const& result)
{
    // Out of range on either axis says nothing this build can report on, as `RecordingFor` answers.
    if (static_cast<std::size_t>(result.status) >= EnumeratorCount<DispatchStatus>)
        return {};
    auto specifics = DispatchRecordingTable[static_cast<std::size_t>(result.status)].specifics;
    if (specifics == Specifics::ByCause)
        specifics = static_cast<std::size_t>(result.decline) < EnumeratorCount<DeclineCause>
                        ? DeclineReasonTable[static_cast<std::size_t>(result.decline)].specifics
                        : Specifics::None;
    return specifics == Specifics::Refusal ? result.refusal : std::string {};
}

std::string_view ToStringView(DispatchOutcome outcome) noexcept
{
    // Read off the same table the parser searches, so a token cannot be written in
    // one spelling and read back in another -- which is a whole axis of the report
    // silently reading as `Unknown` while every test that checks one direction
    // passes.
    //
    // Out of range answers with the `Unknown` token rather than reading past the
    // table: `Last` is an ordinary enumerator to the language, and a log line is the
    // wrong place to discover that. Round-trips honestly, since that token parses
    // back to `Unknown`.
    if (static_cast<std::size_t>(outcome) >= EnumeratorCount<DispatchOutcome>)
        return RowFor(DispatchOutcome::Unknown).token;
    return RowFor(outcome).token;
}

std::filesystem::path StateDirectory()
{
    return StateDirectoryImpl();
}

std::string LogPath()
{
    auto const dir = StateDirectoryImpl();
    if (dir.empty())
        return {};
    return (dir / "invocations.log").string();
}

void AppendRecord(Record const& record)
{
    auto const path = LogPath();
    if (path.empty())
        return;

    // Current format, from the one column table the reader walks too.
    auto const line = EncodeLine(record);

#if defined(_WIN32)
    // FILE_APPEND_DATA without FILE_WRITE_DATA makes each write atomically land
    // at end-of-file, so the ~500 concurrent compilers of one build interleave
    // whole lines instead of shredding each other's. A plain seek-then-write
    // (std::ofstream::app) has no such guarantee across processes.
    HANDLE handle = ::CreateFileA(path.c_str(),
                                  FILE_APPEND_DATA,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr,
                                  OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL,
                                  nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    ::WriteFile(handle, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    ::CloseHandle(handle);
#else
    // O_APPEND gives the same atomicity for writes under PIPE_BUF on POSIX.
    // Opened through the raw syscall rather than std::ofstream: only O_APPEND
    // on a single write() guarantees whole lines from the hundreds of compilers
    // in one build interleave instead of shredding each other.
    int const fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    auto const written = ::write(fd, line.data(), line.size());
    static_cast<void>(written); // recording failures never break a build
    ::close(fd);
#endif
}

LogReading ReadLog(std::string_view groupFilter)
{
    auto const path = LogPath();
    if (path.empty())
        return {};

    std::ifstream input { path, std::ios::binary };
    if (!input)
        return {};

    LogReading reading;
    std::string line;
    while (std::getline(input, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;

        auto record = DecodeLine(SplitFields(line));
        if (!record.has_value())
        {
            ++reading.unreadable;
            continue;
        }
        // Filtered on the DECODED group, never on a field position: the group is the second
        // column of an unversioned line and the third of a versioned one.
        if (!groupFilter.empty() && record->prefetchGroup != groupFilter)
            continue;
        reading.records.push_back(std::move(*record));
    }
    return reading;
}

std::vector<Record> ParseLog(std::string_view groupFilter)
{
    return ReadLog(groupFilter).records;
}

std::uint64_t RecordTimestamp(core::platform::IWallClock const& clock) noexcept
{
    auto const sinceEpoch = clock.now().time_since_epoch();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(sinceEpoch).count());
}

namespace
{
    /// Fold parsed records into the overall tally, the per-group tallies, and
    /// the never-cached attribution — the three views every report renders.
    struct FoldedLog
    {
        Tally overall;
        std::map<std::string, Tally> byGroup;
        std::map<std::string, std::uint64_t> neverCached;
    };

    [[nodiscard]] FoldedLog FoldRecords(std::vector<Record> const& records)
    {
        FoldedLog folded;
        for (auto const& record: records)
        {
            for (Tally* tally: { &folded.overall, &folded.byGroup[record.prefetchGroup] })
            {
                if (record.queuedMs.has_value())
                {
                    ++tally->queuedCount;
                    tally->queuedMsTotal += record.queuedMs.value_or(0);
                }
                if (record.peakMemoryBytes.has_value())
                {
                    tally->peakMemoryMax = std::max(tally->peakMemoryMax.value_or(0), record.peakMemoryBytes.value_or(0));
                }
                if (auto const defense = record.localDefense; defense.has_value())
                {
                    ++tally->localDefenses[LocalDefenseToken(*defense)];
                    if (!record.queuedMs.has_value())
                        ++tally->localUnqueued;
                }
                if (record.exitCode.has_value())
                {
                    ++tally->exitCodes;
                    if (record.exitCode.value_or(0) != 0)
                        ++tally->compilesFailed;
                }
                switch (record.outcome)
                {
                    case Outcome::Hit:
                        ++tally->hits;
                        tally->hitMs.push_back(record.elapsedMs);
                        // Older log lines predate the phase columns; leave the phase
                        // histograms empty for them rather than skew them with a false
                        // zero (see Record::hasPhaseColumns).
                        if (record.hasPhaseColumns)
                        {
                            tally->hitPreprocessMs.push_back(record.preprocessMs);
                            tally->hitCacheMs.push_back(record.cacheMs);
                        }
                        if (record.directHit)
                        {
                            ++tally->directHits;
                            tally->directMs.push_back(record.directMs);
                        }
                        break;
                    case Outcome::Miss:
                        ++tally->misses;
                        tally->missMs.push_back(record.elapsedMs);
                        break;
                    case Outcome::Uncacheable:
                        ++tally->uncacheable;
                        break;
                    case Outcome::Unavailable:
                        ++tally->unavailable;
                        break;
                    case Outcome::VerifyMismatch:
                        ++tally->verifyMismatches;
                        break;
                    case Outcome::InputsMoved:
                        ++tally->inputsMoved;
                        break;
                    case Outcome::StoreFailed:
                        ++tally->storeFailures;
                        tally->missMs.push_back(record.elapsedMs);
                        break;
                    case Outcome::Stale:
                        ++tally->staleHits;
                        tally->missMs.push_back(record.elapsedMs);
                        break;
                    case Outcome::VerifyFailed:
                        ++tally->verifyFailures;
                        break;
                    case Outcome::VerifyCrossCheckout:
                        ++tally->crossCheckoutHits;
                        break;
                }
                if (CountsAsServable(record.outcome))
                    ++tally->servableCount;
                if (!record.detail.empty())
                    ++tally->reasons[record.detail];

                // The dispatch axis is folded separately, and its reason goes in its
                // own map -- never beside a cache reason.
                //
                // Every record lands in exactly one STATE, including `Unknown`, so
                // the section can tell "no fleet" from "nothing recorded". Its
                // REASON is folded only when the state is one the section will
                // print, which keeps the two lists reconciled by construction rather
                // than by coincidence. Without that, a line written by a LATER build
                // -- two launcher versions appending to one log is what a rolling
                // upgrade looks like -- contributes a sentence under "why
                // distribution did not help" with no state line accounting for it,
                // which is the claim-about-a-fleet-from-a-word-this-build-cannot-
                // read that `ParseDispatchOutcome` refuses one layer down.
                ++tally->dispatch[static_cast<std::size_t>(record.dispatch)];
                if (!record.dispatchDetail.empty() && RowFor(record.dispatch).reach != FleetReach::NoFleet)
                    ++tally->dispatchReasons[record.dispatchDetail];
            }

            // Attribute the never-cached translation units so a permanently
            // uncacheable file is visible rather than hidden in a percentage, and so
            // is a file an edit raced, which names the source an editor touched.
            if ((record.outcome == Outcome::Uncacheable || record.outcome == Outcome::Unavailable
                 || record.outcome == Outcome::InputsMoved || record.outcome == Outcome::StoreFailed)
                && !record.source.empty())
                ++folded.neverCached[record.source];
        }
        return folded;
    }
} // namespace

std::string FormatReport(std::string_view groupFilter, UsageColor color)
{
    auto const path = LogPath();
    if (path.empty())
        return "pace-cc: no state directory available; statistics are disabled.\n";

    std::ifstream const probe { path, std::ios::binary };
    if (!probe)
        return "pace-cc: no statistics recorded yet (" + path + ").\n";

    auto const reading = ReadLog(groupFilter);
    auto const& records = reading.records;
    auto const [overall, byGroup, neverCached] = FoldRecords(records);

    if (overall.Total() == 0 && reading.unreadable == 0)
    {
        if (groupFilter.empty())
            return "pace-cc: no statistics recorded yet (" + path + ").\n";
        return "pace-cc: no records for prefetch group '" + std::string { groupFilter } + "'.\n";
    }

    auto const& palette = StatsPaletteFor(color);
    std::ostringstream out;
    out << "pace-cc statistics (" << path << ")\n\n";
    if (groupFilter.empty())
        out << "all prefetch groups\n";
    else
        out << "prefetch group " << groupFilter << '\n';
    AppendTallyLines(out, overall, palette);
    if (reading.unreadable > 0)
        out << "  skipped      : " << reading.unreadable
            << " log line(s) in a format this launcher does not read -- a later launcher wrote them\n";

    if (groupFilter.empty() && byGroup.size() > 1)
    {
        out << "\nper prefetch group\n";
        for (auto const& [prefetchGroup, tally]: byGroup)
        {
            out << "\n  " << (prefetchGroup.empty() ? "(unset)" : prefetchGroup) << '\n';
            std::ostringstream nested;
            AppendTallyLines(nested, tally, palette);
            std::istringstream lines { nested.str() };
            std::string nestedLine;
            while (std::getline(lines, nestedLine))
                out << "  " << nestedLine << '\n';
        }
    }

    if (!neverCached.empty())
    {
        out << "\nnever cached (" << neverCached.size() << " translation units)\n";
        auto const ranked = RankedByCount(neverCached);
        std::size_t shown = 0;
        for (auto const& [source, count]: ranked)
        {
            if (shown++ >= 10)
            {
                out << "  ... and " << (ranked.size() - 10) << " more\n";
                break;
            }
            out << "  " << count << "x  " << source << '\n';
        }
    }

    return out.str();
}

bool ResetLog()
{
    auto const path = LogPath();
    if (path.empty())
        return false;
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return !std::filesystem::exists(path);
}

namespace
{
    /// One rendered SVG bar, in the `<rect>` attributes the template writes
    /// verbatim: `x`/`y`/`w`(idth)/`h`(eight), already formatted as compact
    /// decimal text so the renderer never round-trips through iostream twice.
    struct Bar
    {
        std::string x, y, w, h;
    };

    /// Render a double as fixed decimal text with a bounded fractional part,
    /// trimming a trailing ".0" so whole pixel coordinates stay short.
    [[nodiscard]] std::string FormatCoord(double value)
    {
        std::array<char, 32> buffer {};
        auto const written = std::snprintf(buffer.data(), buffer.size(), "%.1f", value);
        return written > 0 ? std::string { buffer.data(), static_cast<std::size_t>(written) } : "0";
    }

    /// Bucket one latency sample set into `binCount` bars spanning its own
    /// min..max, mirroring AppendHistogram's data-derived-range principle so
    /// the HTML chart and the terminal sparkline never disagree about shape.
    /// @param samples Raw millisecond samples; may be empty.
    /// @param binCount Number of bars to emit.
    /// @param chartWidth Total SVG width the bars are laid out across.
    /// @param chartHeight Total SVG height; each bar grows up from the bottom.
    /// @return The bars, plus the low/high/p50/p95/max labels for the caption.
    struct HistogramSvg
    {
        std::vector<Bar> bars;
        std::uint64_t low {}, high {}, p50 {}, p95 {};
    };

    [[nodiscard]] HistogramSvg BuildHistogramSvg(std::vector<std::uint64_t> const& samples,
                                                 std::size_t binCount,
                                                 double chartWidth,
                                                 double chartHeight)
    {
        HistogramSvg result;
        if (samples.empty())
            return result;

        std::vector<std::uint64_t> sorted { samples };
        std::ranges::sort(sorted);
        result.low = sorted.front();
        result.high = sorted.back();
        result.p50 = Percentile(sorted, 0.50);
        result.p95 = Percentile(sorted, 0.95);

        std::vector<std::uint64_t> counts(binCount, 0);
        auto const span = result.high - result.low;
        for (auto const sample: samples)
        {
            std::size_t index = 0;
            if (span > 0)
            {
                auto const offset = static_cast<double>(sample - result.low) / static_cast<double>(span);
                index = static_cast<std::size_t>(offset * static_cast<double>(binCount));
                if (index >= binCount)
                    index = binCount - 1;
            }
            ++counts[index];
        }

        auto const peak = *std::ranges::max_element(counts);
        if (peak == 0)
            return result;

        constexpr double Gap = 2.0;
        auto const barWidth = (chartWidth - (Gap * static_cast<double>(binCount - 1))) / static_cast<double>(binCount);
        constexpr double MinBarHeight = 3.0; // a present-but-empty bucket still shows a sliver
        for (auto const i: std::views::iota(std::size_t { 0 }, binCount))
        {
            // Parenthesized to defeat windows.h's function-style max() macro:
            // this TU is not built with NOMINMAX (it deliberately avoids
            // linking the Pace library, which is where that define lives).
            auto const scaledHeight = chartHeight * (static_cast<double>(counts[i]) / static_cast<double>(peak));
            auto const barHeight = counts[i] == 0 ? 0.0 : (std::max) (MinBarHeight, scaledHeight);
            result.bars.push_back({
                .x = FormatCoord(static_cast<double>(i) * (barWidth + Gap)),
                .y = FormatCoord(chartHeight - barHeight),
                .w = FormatCoord(barWidth),
                .h = FormatCoord(barHeight),
            });
        }
        return result;
    }

    /// One day's worth of trend data: the hit rate among that day's cacheable
    /// compiles, and the raw compile volume.
    struct TrendDay
    {
        std::uint64_t hits {}, servable {}, volume {};
    };

    /// Bucket every record with a known timestamp (Record::timestampUnixSeconds
    /// != 0) into UTC calendar days, oldest first. Records with no timestamp —
    /// pre-upgrade log lines — are excluded rather than plotted at a false
    /// "day zero" (see Record::timestampUnixSeconds).
    /// @param records The records to bucket.
    /// @return Days in chronological order, each holding that day's tally.
    [[nodiscard]] std::vector<std::pair<std::int64_t, TrendDay>> BucketByDay(std::vector<Record> const& records)
    {
        constexpr std::int64_t SecondsPerDay = 86400;
        std::map<std::int64_t, TrendDay> byDay;
        for (auto const& record: records)
        {
            if (record.timestampUnixSeconds == 0)
                continue;
            auto const day = static_cast<std::int64_t>(record.timestampUnixSeconds) / SecondsPerDay;
            auto& bucket = byDay[day];
            ++bucket.volume;
            if (record.outcome == Outcome::Hit)
                ++bucket.hits;
            if (CountsAsServable(record.outcome))
                ++bucket.servable;
        }
        return { byDay.begin(), byDay.end() };
    }

    /// Render the trend chart's `<polyline>`/`<rect>` markup, or an empty
    /// string when there is no timestamped data to plot (every record predates
    /// the timestamp column, or the log is otherwise empty of it).
    [[nodiscard]] std::string RenderTrendSvg(std::vector<Record> const& records)
    {
        auto const days = BucketByDay(records);
        if (days.empty())
            return "<p class=\"trend-empty\">No timestamped compiles yet.</p>";

        constexpr double Width = 960;
        constexpr double Height = 220;
        constexpr double LeftPad = 26;
        constexpr double RightPad = 10;
        constexpr double TopPad = 14;
        constexpr double BottomPad = 46;
        auto const plotWidth = Width - LeftPad - RightPad;
        auto const lineHeight = Height - TopPad - BottomPad;
        auto const n = days.size();

        auto const xAt = [&](std::size_t i) {
            return LeftPad + (n <= 1 ? 0.0 : (plotWidth * static_cast<double>(i)) / static_cast<double>(n - 1));
        };
        auto const yAt = [&](double rate) {
            return TopPad + (lineHeight * (1.0 - (rate / 100.0)));
        };

        std::ostringstream svg;
        svg << R"(<svg viewBox="0 0 )" << FormatCoord(Width) << ' ' << FormatCoord(Height)
            << R"(" class="trend-chart" preserveAspectRatio="none">)";

        auto const maxVolume =
            std::ranges::max_element(days, {}, [](auto const& entry) { return entry.second.volume; })->second.volume;
        constexpr double BarBand = 30.0;
        for (auto const i: std::views::iota(std::size_t { 0 }, n))
        {
            auto const volume = days[i].second.volume;
            auto const barHeight =
                maxVolume == 0 ? 0.0 : BarBand * (static_cast<double>(volume) / static_cast<double>(maxVolume));
            constexpr double BarWidthFraction = 0.5;
            auto const barWidth = (n == 0 ? 0.0 : plotWidth / static_cast<double>(n)) * BarWidthFraction;
            svg << R"(<rect class="trend-volume" x=")" << FormatCoord(xAt(i) - (barWidth / 2.0)) << R"(" y=")"
                << FormatCoord(Height - 8.0 - barHeight) << R"(" width=")" << FormatCoord(barWidth) << R"(" height=")"
                << FormatCoord(barHeight) << R"("/>)";
        }

        svg << R"(<polyline class="trend-line" points=")";
        for (auto const i: std::views::iota(std::size_t { 0 }, n))
        {
            auto const [hits, servable, volume] = days[i].second;
            auto const rate = servable == 0 ? 0.0 : (100.0 * static_cast<double>(hits)) / static_cast<double>(servable);
            svg << FormatCoord(xAt(i)) << ',' << FormatCoord(yAt(rate)) << ' ';
        }
        svg << R"("/>)";
        for (auto const i: std::views::iota(std::size_t { 0 }, n))
        {
            auto const [hits, servable, volume] = days[i].second;
            auto const rate = servable == 0 ? 0.0 : (100.0 * static_cast<double>(hits)) / static_cast<double>(servable);
            svg << R"(<circle class="trend-point" cx=")" << FormatCoord(xAt(i)) << R"(" cy=")" << FormatCoord(yAt(rate))
                << R"(" r="3"/>)";
        }
        svg << "</svg>";
        return svg.str();
    }

    /// Render one outcome tally card.
    void AppendTallyCard(std::ostringstream& out, std::string_view label, std::uint64_t value, std::string_view cssClass)
    {
        out << R"(<div class="card )" << cssClass << R"("><span class="card-label">)" << EscapeMarkup(label)
            << R"(</span><span class="card-value">)" << value << "</span></div>";
    }

    /// Render one reason tally as the dashboard's ranked bar list.
    ///
    /// Both reason axes render identically; written out per axis, the dispatch one
    /// would have been the third copy of it in this file.
    /// @param out Document stream.
    /// @param reasons Reason -> count.
    void AppendReasonBars(std::ostringstream& out, std::map<std::string, std::uint64_t> const& reasons)
    {
        out << R"(<div class="reasons">)";
        auto const ranked = RankedByCount(reasons);
        auto const worst = ranked.empty() ? 0 : ranked.front().second;
        for (auto const& [reason, count]: ranked)
        {
            auto const pct = worst == 0 ? 0.0 : (100.0 * static_cast<double>(count)) / static_cast<double>(worst);
            out << R"(<div><div class="reason-row"><span>)" << EscapeMarkup(reason) << R"(</span><span class="mono">)"
                << count << R"(&times;</span></div><div class="reason-bar"><div class="reason-fill" style="width:)"
                << FormatCoord(pct) << R"(%"></div></div></div>)";
        }
        out << "</div>";
    }

    /// Render the dashboard's big rate-and-caption block.
    ///
    /// Hoisted because there are two of them -- the hit rate and the dispatch rate --
    /// and the CSS that pins the markup has no compiler link to either, so a class
    /// name changed in one copy breaks the other silently.
    /// @param out Document stream.
    /// @param label What the rate is of.
    /// @param rate The formatted percentage.
    /// @param trailer What it is a percentage of.
    void AppendHeadline(std::ostringstream& out, std::string_view label, std::string_view rate, std::string_view trailer)
    {
        out << R"(<div class="headline"><span class="label">)" << EscapeMarkup(label) << R"(</span><span class="rate">)"
            << rate << R"(</span><span class="label">)" << EscapeMarkup(trailer) << "</span></div>";
    }

    /// Render one label/count row of a panel list.
    ///
    /// Hoisted for the same reason as `AppendHeadline`: the markup and the CSS class
    /// that pins it had two copies and now have three consumers, with nothing in the
    /// compiler linking them.
    /// @param out Document stream.
    /// @param label Left cell; escaped, because a never-cached row's label is a path
    ///        a compile chose.
    /// @param count Right cell.
    /// @param countSuffix Written after the count as MARKUP rather than text -- every
    ///        caller passes a literal entity, and a tally reads "12&times;" where a
    ///        state count reads plainly.
    void AppendCountRow(std::ostringstream& out,
                        std::string_view label,
                        std::uint64_t count,
                        std::string_view countSuffix = {})
    {
        out << R"(<div class="never-row"><span>)" << EscapeMarkup(label) << R"(</span><span>)" << count << countSuffix
            << "</span></div>";
    }

    /// Render the dashboard's distribution panel, or nothing at all when there is no
    /// fleet.
    ///
    /// Which rows appear and why is `VisibleDispatchLines`, shared with the terminal
    /// report -- so a state cannot appear in one and not the other, which is a fact
    /// rather than a promise.
    /// @param out Document stream.
    /// @param tally The folded records.
    void AppendDistributionPanel(std::ostringstream& out, Tally const& tally)
    {
        auto const lines = VisibleDispatchLines(tally);
        if (lines.empty())
            return;

        auto const asked = tally.DispatchTotal(FleetReach::Asked);
        auto const dispatched = tally.dispatch[static_cast<std::size_t>(DispatchOutcome::Dispatched)];
        out << R"(<div class="panel"><div class="panel-title">distribution</div>)";
        AppendHeadline(out, "dispatched", Percent(dispatched, asked), std::format("of {} asked of the fleet", asked));
        for (auto const& [row, count]: lines)
            AppendCountRow(out, row->label, count);
        if (!tally.dispatchReasons.empty())
            AppendReasonBars(out, tally.dispatchReasons);
        out << "</div>";
    }

    /// Render one latency histogram section: title, SVG bars, and the
    /// p50/p95/max caption.
    void AppendHistogramSection(std::ostringstream& out, std::string_view title, std::vector<std::uint64_t> const& samples)
    {
        if (samples.empty())
            return;
        constexpr double ChartWidth = 480;
        constexpr double ChartHeight = 40;
        auto const hist = BuildHistogramSvg(samples, 24, ChartWidth, ChartHeight);
        out << R"(<div class="hist"><div class="hist-title">)" << EscapeMarkup(title) << R"(<span class="hist-meta">)"
            << samples.size() << " samples, " << FormatMs(hist.low) << "-" << FormatMs(hist.high)
            << R"(</span></div><svg viewBox="0 0 )" << FormatCoord(ChartWidth) << ' ' << FormatCoord(ChartHeight)
            << R"(" class="hist-chart" preserveAspectRatio="none">)";
        for (auto const& bar: hist.bars)
            out << R"(<rect x=")" << bar.x << R"(" y=")" << bar.y << R"(" width=")" << bar.w << R"(" height=")" << bar.h
                << R"("/>)";
        out << R"(</svg><div class="hist-caption">p50 )" << FormatMs(hist.p50) << " &middot; p95 " << FormatMs(hist.p95)
            << " &middot; max " << FormatMs(hist.high) << "</div></div>";
    }

    /// The dashboard's embedded stylesheet: terminal-native dark palette,
    /// matching the approved design (headline hit rate, tally cards, trend
    /// chart, histograms, prefetch group table, never-cached list). Kept as one
    /// literal here rather than templated piece by piece, since none of it
    /// varies per report.
    constexpr std::string_view DashboardStyle = R"CSS(
:root{
  --bg:#0b0f0e; --panel:#101613; --border:#1e2b26; --border-soft:#172420;
  --text:#e7f0ec; --text-dim:#9fb3ac; --text-faint:#62766f;
  --mono:'SFMono-Regular',Consolas,monospace; --sans:system-ui,sans-serif;
  --hit:#4ade80; --miss:#fb923c; --bad:#f87171; --uncache:#9ca89f; --accent:#67e8f9;
}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font-family:var(--sans)}
.wrap{min-height:100vh;padding:40px 48px 64px;display:flex;flex-direction:column;gap:28px;max-width:1280px;margin:0 auto}
.mono{font-family:var(--mono)}
.header{display:flex;justify-content:space-between;align-items:flex-start;gap:24px;flex-wrap:wrap}
.title{font-family:var(--mono);font-size:15px;font-weight:600}
.logpath{font-family:var(--mono);font-size:12px;color:var(--text-faint)}
.headline{display:flex;align-items:baseline;gap:10px;font-family:var(--mono)}
.headline .label{font-size:12px;color:var(--text-faint);text-transform:uppercase;letter-spacing:.08em}
.headline .rate{font-size:40px;font-weight:700;color:var(--hit)}
.cards{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:14px}
.card{background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:18px 18px 16px;display:flex;flex-direction:column;gap:10px}
.card-label{font-size:12px;letter-spacing:.06em;text-transform:uppercase;color:var(--text-dim)}
.card-value{font-family:var(--mono);font-size:28px;font-weight:600}
.card.hit .card-value{color:var(--hit)} .card.miss .card-value{color:var(--miss)}
.card.uncache .card-value{color:var(--uncache)} .card.bad .card-value{color:var(--bad)}
.panel{background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:22px 24px}
.panel-title{font-size:13px;font-weight:600;margin-bottom:16px}
.trend-chart{width:100%;height:220px;display:block}
.trend-volume{fill:var(--border-soft)}
.trend-line{fill:none;stroke:var(--hit);stroke-width:2.5;stroke-linejoin:round;stroke-linecap:round}
.trend-point{fill:var(--bg);stroke:var(--hit);stroke-width:2}
.trend-empty{color:var(--text-faint);font-size:13px}
.two-col{display:grid;grid-template-columns:1.4fr 1fr;gap:16px;align-items:start}
.hist{display:flex;flex-direction:column;gap:6px;margin-bottom:14px}
.hist-title{font-family:var(--mono);font-size:12px;color:var(--text-dim);display:flex;justify-content:space-between}
.hist-meta{font-family:var(--mono);font-size:11px;color:var(--text-faint)}
.hist-chart{width:100%;height:40px;display:block}
.hist-chart rect{fill:var(--accent)}
.hist-caption{font-family:var(--mono);font-size:11px;color:var(--text-faint)}
.reasons{display:flex;flex-direction:column;gap:10px}
.reason-row{display:flex;justify-content:space-between;font-size:12px}
.reason-bar{height:5px;background:var(--border-soft);border-radius:3px;overflow:hidden;margin-top:5px}
.reason-fill{height:100%;background:var(--miss);border-radius:3px}
table{border-collapse:collapse;width:100%;font-size:13px}
th{text-align:left;font-weight:500;color:var(--text-faint);font-size:11px;text-transform:uppercase;letter-spacing:.05em;padding:0 14px 10px 0;border-bottom:1px solid var(--border)}
td{padding:12px 14px 12px 0;border-bottom:1px solid var(--border-soft);font-family:var(--mono)}
.bar-cell{min-width:120px}
.bar-track{height:6px;background:var(--border-soft);border-radius:3px;overflow:hidden;width:100px}
.bar-fill{height:100%;background:var(--hit);border-radius:3px}
.never-row{display:flex;justify-content:space-between;gap:16px;padding:9px 0;border-bottom:1px solid var(--border-soft);font-family:var(--mono);font-size:12px}
.footer{text-align:center;font-family:var(--mono);font-size:11px;color:var(--text-faint);padding-top:8px}
)CSS";

} // namespace

std::string FormatHtmlReport(std::string_view groupFilter)
{
    auto const path = LogPath();
    if (path.empty())
        return "pace-cc: no state directory available; statistics are disabled.\n";

    std::ifstream const probe { path, std::ios::binary };
    if (!probe)
        return "pace-cc: no statistics recorded yet (" + path + ").\n";

    auto const records = ParseLog(groupFilter);
    auto const [overall, byGroup, neverCached] = FoldRecords(records);

    if (overall.Total() == 0)
    {
        if (groupFilter.empty())
            return "pace-cc: no statistics recorded yet (" + path + ").\n";
        return "pace-cc: no records for prefetch group '" + std::string { groupFilter } + "'.\n";
    }

    auto const servable = overall.Servable();
    auto const hitRate = Percent(overall.hits, servable);

    std::ostringstream out;
    // **The head this document needs, and the two halves are stated separately because
    // one was measured and the other is not.**
    //
    // MEASURED, on this file: the prologue carried neither `lang` nor a viewport meta
    // -- the only one of the tree's three prologue spellings lacking both -- while the
    // page it opens is laid out on two CSS grids (`.cards` at
    // `repeat(4,minmax(0,1fr))`, `.two-col` at `1.4fr 1fr`), and `RunHtmlStatsReport`
    // writes it to a path the operator names rather than serving it, so the device it
    // is opened on is not the one that produced it.
    //
    // INFERRED from how browsers and screen readers read HTML, not from anything
    // observed here: a grid-laid page with no viewport is composed at a desktop width
    // and scaled down on a phone, and a document with no `lang` gives a screen reader
    // nothing to select a voice from. Neither was reproduced on a device.
    //
    // Spelled here rather than taken from `Distributed::HtmlDocumentPrologue`, which is
    // now the one spelling for the library and the node. This is therefore a THIRD copy
    // and is recorded as one: the launcher does not link `Pace`, and while its own
    // rule -- header-only and std-only, stated at the top of this file -- would admit
    // that header, whether this binary should reach across for a constant is a decision
    // rather than a consequence of adding the tags.
    out << R"(<!doctype html><html lang="en"><head><meta charset="utf-8">)"
           R"(<meta name="viewport" content="width=device-width, initial-scale=1">)"
           R"(<title>pace-cc stats</title>)"
        << "<style>" << DashboardStyle << R"(</style></head><body><div class="wrap">)";

    out << R"(<div class="header"><div><div class="title">pace-cc / stats</div>)"
        << R"(<div class="logpath">)" << EscapeMarkup(path) << "</div></div>";
    AppendHeadline(out, "hit rate", hitRate, std::format("of {} cacheable", servable));
    out << "</div>";

    out << R"(<div class="cards">)";
    AppendTallyCard(out, "hits", overall.hits, "hit");
    AppendTallyCard(out, "misses", overall.misses, "miss");
    AppendTallyCard(out, "uncacheable", overall.uncacheable, "uncache");
    AppendTallyCard(out, "unavailable", overall.unavailable, "bad");
    // Only when there is one, like the text report's line: a card reading zero on every
    // dashboard of a machine that never verifies would teach a reader to skip it.
    if (overall.verifyMismatches > 0)
        AppendTallyCard(out, "wrong objects", overall.verifyMismatches, "bad");
    if (overall.crossCheckoutHits > 0)
        AppendTallyCard(out, "other checkout", overall.crossCheckoutHits, "uncache");
    // Conditional for the same reason: most dashboards have no editor racing a build.
    if (overall.inputsMoved > 0)
        AppendTallyCard(out, "inputs moved", overall.inputsMoved, "uncache");
    if (overall.verifyFailures > 0)
        AppendTallyCard(out, "verify failed", overall.verifyFailures, "bad");
    if (overall.staleHits > 0)
        AppendTallyCard(out, "stale hits", overall.staleHits, "miss");
    if (overall.storeFailures > 0)
        AppendTallyCard(out, "store failed", overall.storeFailures, "bad");
    out << "</div>";

    out << R"(<div class="panel"><div class="panel-title">hit rate over time</div>)" << RenderTrendSvg(records) << "</div>";

    out << R"(<div class="two-col"><div class="panel"><div class="panel-title">latency distributions</div>)";
    AppendHistogramSection(out, "hit latency", overall.hitMs);
    AppendHistogramSection(out, "preprocess", overall.hitPreprocessMs);
    AppendHistogramSection(out, "cache i/o", overall.hitCacheMs);
    AppendHistogramSection(out, "miss latency", overall.missMs);
    out << "</div>";

    out << R"(<div class="panel"><div class="panel-title">fall-back reasons</div>)";
    AppendReasonBars(out, overall.reasons);
    out << "</div></div>";

    AppendDistributionPanel(out, overall);

    if (byGroup.size() > 1 || (byGroup.size() == 1 && !groupFilter.empty()))
    {
        out << R"(<div class="panel"><div class="panel-title">per-group comparison</div>)"
            << R"(<table><thead><tr><th>prefetch group</th><th>compiles</th><th>hit rate</th><th></th><th>unavailable</th>)"
               "</tr></thead><tbody>";
        for (auto const& [prefetchGroup, tally]: byGroup)
        {
            auto const groupServable = tally.Servable();
            auto const groupRate = Percent(tally.hits, groupServable);
            auto const ratePct =
                groupServable == 0 ? 0.0 : (100.0 * static_cast<double>(tally.hits)) / static_cast<double>(groupServable);
            // Custom delimiter (html(...)html): the attribute value contains a
            // literal `)"` (CSS var(--hit) followed by the closing quote),
            // which would otherwise terminate a plain R"(...)" early.
            out << "<tr><td>" << EscapeMarkup(prefetchGroup.empty() ? "(unset)" : prefetchGroup) << "</td><td>"
                << tally.Total() << R"html(</td><td style="color:var(--hit)">)html" << groupRate
                << R"(</td><td class="bar-cell">)"
                << R"(<div class="bar-track"><div class="bar-fill" style="width:)" << FormatCoord(ratePct)
                << R"(%"></div></div></td><td>)" << tally.unavailable << "</td></tr>";
        }
        out << "</tbody></table></div>";
    }

    if (!neverCached.empty())
    {
        out << R"(<div class="panel"><div class="panel-title">never cached ()" << neverCached.size()
            << " translation units)</div>";
        auto const ranked = RankedByCount(neverCached);
        std::size_t shown = 0;
        for (auto const& [source, count]: ranked)
        {
            if (shown++ >= 10)
            {
                out << R"(<div class="never-row"><span>&hellip; and )" << (ranked.size() - 10) << " more</span></div>";
                break;
            }
            AppendCountRow(out, source, count, "&times;");
        }
        out << "</div>";
    }

    out << R"(<div class="footer">generated by pace-cc --html-stats</div>)";
    out << "</div></body></html>";
    return out.str();
}

} // namespace Pace::Cc
