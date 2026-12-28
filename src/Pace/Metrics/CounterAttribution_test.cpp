// SPDX-License-Identifier: Apache-2.0
#include <Pace/Core/EnumTable.hpp>
#include <Pace/Metrics/IMetricsSink.hpp>
#include <Pace/Metrics/MetricsCatalog.hpp>
#include <Pace/Metrics/StatsReading.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <tests/CheckoutPaths.hpp>
#include <tests/Unwrap.hpp>

/// @file CounterAttribution_test.cpp
/// `CounterSoleWriterTable` against the tree it describes.
///
/// ## What this is for
///
/// The attribution decides whether a figure is REPORTED, never whether it is correct, and the
/// two directions of error are not symmetric. A row attributed too WIDELY renders a plausible
/// zero -- the cost this tree paid for every row before #1484, and one somebody has already
/// been surprised by. A row attributed too NARROWLY renders `-`, which reads as *this process
/// does not do that*, and nobody re-checks it. **Only the second is silent**, so it is the one
/// a check has to be built around, and #1501's acceptance says so in as many words.
///
/// ## Why this is not a scan for `Increment(Counter::X)`
///
/// Such a scan finds 39 of 148 rows. The other 109 are written through a table -- a
/// `SurfaceRefusal` row spent by `Refuse(row)`, a `LeaseToken` outcome row, or a classifier
/// returning the row for its caller to spend -- so the counter's name appears at no call site
/// at all. A writable set derived that way would have rendered all 109 absent, which is the
/// same defect as the bug it was meant to fix, nearly four times over.
///
/// ## How the check avoids having to tell a write from a read
///
/// Distinguishing the two needs all four write spellings plus the read ones, and the list grew
/// from two to five while this was being written. Two properties do the same work without it:
///
/// 1. **Every production file naming `Counter::` is classified** -- it is in `WriterFiles` with
///    its surface, or in `ReadsOnlyFiles` with a reason. A new writer in an unlisted file then
///    fails the build, which is the direction that would otherwise be silent.
/// 2. **A classified writer file may only name counters attributed to its surface.** That is
///    exactly "attributed too narrowly", and it needs no notion of what a write looks like.
///
/// A file that only READS a counter is on the second list, so property 2 never asks about it.
///
/// ## Counters declared ahead of their writer
///
/// A catalogue row landing before the task that writes it is legitimate -- a fleet feature
/// crosses several tasks, and the wire layout, the surface attribution and the catalogue row want
/// to move together in the change that pins the format, before dispatch or the host exist to
/// write them. `DeclaredAheadOfItsWriterTable` names each such counter and what will write it, and
/// the mechanism-figures case below excludes them from its pinned totals BY NAME rather than
/// discovering an absence and shrugging. The staleness case beside it is the other half: a row
/// left in the table after its counter gets a real writer is refused, so the table cannot become a
/// second, silent way to mark a row "attributed but nobody has to prove it".

using namespace Pace;
using Pace::Testing::Unwrap;

namespace
{

/// A production file that writes counters, and the surface it belongs to.
struct SurfaceWriterFile
{
    MetricsSurface surface; ///< What this file's counters are attributed to.
    std::string_view path;  ///< Repository-relative, forward slashes.
};

/// Every file that writes a catalogue counter, with the surface it is.
///
/// **Derived by reading, one row per file the scan found writing a counter.** A file arriving
/// with no row is a FAILURE below rather than a default, because a default is how silence comes
/// to read as coverage -- which is the whole subject of this ticket.
constexpr std::array WriterFiles {
    SurfaceWriterFile { .surface = MetricsSurface::CacheAcceptPath, .path = "src/Pace/Server/ReactorServerLoop.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CacheAcceptPath, .path = "src/Pace/Server/Server.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CacheCompileSurface,
                        .path = "src/Pace/Protocol/CompileCacheHandler.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CacheStorage, .path = "src/Pace/Cache/CacheEngine.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CacheStorage, .path = "src/Pace/Cache/ExpiryReaper.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CacheStorage, .path = "src/Pace/Cache/ReclaimLog.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileScheduler, .path = "src/Pace/Distributed/FleetView.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileScheduler, .path = "src/Pace/Distributed/SchedulerProtocol.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileScheduler, .path = "src/Pace/Distributed/SchedulerService.cpp" },
    // The admission half of `SchedulerService`, in its own translation unit: the same leader, the same
    // surface. It moves the lease path's `NoWorker` and `AllExcluded` counters for a local grant (Ruling 11),
    // and the dispatch counters (`DispatchLeasesGranted`, `DispatchLeasesReleased`, `DispatchLeasesReleasedLate`)
    // for a worker grant and its settle (#1742).
    SurfaceWriterFile { .surface = MetricsSurface::CompileScheduler, .path = "src/Pace/Distributed/SchedulerAdmission.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::SchedulerAdmission, .path = "src/apps/pace-node/AdmissionResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::AdmissionForwarding, .path = "src/apps/pace-node/AdmitForwarder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::AdmissionForwarding, .path = "src/apps/pace-node/LocalAdmission.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeMcp, .path = "src/apps/pace-node/McpEndpoint.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/Pace/Distributed/LeaseToken.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/apps/pace-cc/CodecEnvelope.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/apps/pace-cc/WorkerProtocol.cpp" },
    // `CompileKillTable`: a killed compile's counter per cause, spent by `WorkerProtocol`'s refusal.
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/apps/pace-cc/CompileJob.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/apps/pace-node/CompileCapacity.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/apps/pace-node/CompileResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/apps/pace-node/CompileResponder.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/apps/pace-node/CompileMemoryMeter.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::CompileWorker, .path = "src/apps/pace-node/WorkerTier.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::ConsensusPeerWire, .path = "src/Pace/Consensus/RaftPeerRefusals.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::ConsensusPeerWire, .path = "src/Pace/Consensus/RaftPeerServer.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::ConsensusPeerWire, .path = "src/Pace/Consensus/RaftPeerTransport.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::LiveStats, .path = "src/Pace/Protocol/LiveStream.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::LiveStats, .path = "src/apps/pace-node/LiveStatsResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeCacheTier, .path = "src/apps/pace-node/PrivateTierProfile.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeCacheTier, .path = "src/apps/pace-node/SharedCacheSession.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeCacheTier, .path = "src/apps/pace-node/SharedCacheUpstream.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeDiscovery, .path = "src/Pace/Cluster/DiscoveryService.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeEnrollment, .path = "src/apps/pace-node/EnrollmentResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeEnrollment, .path = "src/apps/pace-node/EnrollmentWindow.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/Pace/Distributed/TicketVerifier.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/Pace/Distributed/TicketVerifier.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/EndpointResolver.cpp" },
    // The memory-pressure watcher: every node builds it, no daemon does -- `EndpointResolver`'s reason above.
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/PressureWatcher.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/FleetTextResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/FrameEndpoint.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/MembershipGate.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/NodeProofResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/NodeStatusResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint,
                        .path = "src/apps/pace-node/FingerprintInputsResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/Responders.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFormation, .path = "src/apps/pace-node/FormationController.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFrameEndpoint, .path = "src/apps/pace-node/SessionResponder.cpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeSharedCache, .path = "src/apps/pace-node/SharedCacheResponder.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeSharedCache, .path = "src/apps/pace-node/SharedTierProfile.hpp" },
    SurfaceWriterFile { .surface = MetricsSurface::NodeFormation, .path = "src/apps/pace-node/NodeStateFiles.cpp" },
};

/// A production file that names a counter and writes none.
struct ReadsOnlyFile
{
    std::string_view path; ///< Repository-relative, forward slashes.
    std::string_view why;  ///< What it does with the name instead.
};

/// Files that name a counter only to READ or RENDER it.
///
/// The reason column is the point. Without it this list and `WriterFiles` would differ only by
/// which one somebody happened to put a path in, and a file that quietly started writing would
/// be indistinguishable from one that was always a reader.
constexpr std::array ReadsOnlyFiles {
    ReadsOnlyFile { .path = "src/Pace/Distributed/FleetView.cpp",
                    .why = "reads DispatchWorkerRegistrations for the fleet page and looks a lease outcome up in "
                           "LeaseOutcomeTable; the rows themselves are declared in FleetView.hpp" },
    ReadsOnlyFile { .path = "src/apps/pacectl/DashboardPanels.cpp",
                    .why = "names counters in CounterField<> and RefusalsPerMinute<> to render a reading captured "
                           "elsewhere; pacectl writes no counter at all" },
    ReadsOnlyFile { .path = "src/apps/pace-node/AdminEndpoint.cpp",
                    .why = "Read()s NodeCacheHits and NodeCacheMisses into the fleet sample; PrivateTierProfile.hpp "
                           "names them for LocalCache to move" },
    ReadsOnlyFile { .path = "src/apps/pace-node/CacheTier.cpp",
                    .why = "Read()s NodeCacheHits and NodeCacheMisses into its own report; PrivateTierProfile.hpp "
                           "names them for LocalCache to move" },
};

/// The files that DECLARE the vocabulary rather than using it.
///
/// `IMetricsSink.hpp` holds the enum, `MetricsCatalog.hpp` a row per counter and
/// `StatsReading.hpp` the attribution itself -- so each names every counter or nearly, and
/// classifying them as writers or readers would be answering a question they do not ask. Named
/// here rather than filtered by directory, because `Metrics/` also holds `PrometheusFormatter`
/// and this test, and a directory rule would swallow a real writer arriving beside them.
constexpr std::array DeclaringFiles {
    std::string_view { "src/Pace/Metrics/IMetricsSink.hpp" },
    std::string_view { "src/Pace/Metrics/MetricsCatalog.hpp" },
    std::string_view { "src/Pace/Metrics/StatsReading.hpp" },
};

/// Headers reached only from tests, which a `*_test.cpp` filter does not catch.
///
/// **One row, and it was found by an include closure rather than by reading.**
/// `pacectl/LiveSourceRig.hpp` is a fixture included from two `_test.cpp` files and names
/// a counter, so the simple filter admits it and it would have to be classified as a writer --
/// crediting `pacectl`, which writes nothing, with writing one.
constexpr std::array TestOnlyHeaders {
    std::string_view { "src/apps/pacectl/LiveSourceRig.hpp" },
};

/// A counter this task's own change catalogues before the production file that will write it
/// exists.
struct DeclaredAheadOfItsWriter
{
    IMetricsSink::Counter counter; ///< The row.
    std::string_view reason;       ///< What will write it, so a standing exemption cannot be silent.
};

/// Counters catalogued ahead of their writer, each naming what will move it.
///
/// **A stated decision, not a silent one** -- the `RefuseWithoutCounter` shape this tree uses
/// elsewhere: a row carries its REASON, so a counter declared ahead of its writer cannot be
/// spelled the same way as one nobody noticed has no writer at all. And a row whose counter HAS a
/// production writer now is refused STALE by the case beside this table rather than left in
/// place -- an exemption nobody has to keep true is a licence that outlives its argument. The
/// task that lands a writer for one of these rows deletes that row in the same change, so an
/// empty table once the fleet's shared cache is fully wired up is what the check guarantees
/// rather than what anybody has to remember to state.
constexpr std::array<DeclaredAheadOfItsWriter, 0> DeclaredAheadOfItsWriterTable {};

/// Whether @p counter is named in `DeclaredAheadOfItsWriterTable`.
/// @param counter The row.
/// @return True while the table still carries a row for it.
[[nodiscard]] bool IsDeclaredAheadOfItsWriter(IMetricsSink::Counter counter)
{
    return std::ranges::any_of(DeclaredAheadOfItsWriterTable,
                               [counter](DeclaredAheadOfItsWriter const& row) { return row.counter == counter; });
}

/// @p spellings with every `DeclaredAheadOfItsWriterTable` counter removed.
///
/// What the mechanism-figures case's pinned totals describe: a counter with no production writer
/// yet is not a gap in the attribution while its own exemption row says why, so it must not count
/// against a census of what this tree actually writes.
/// @param spellings Every counter, in enumerator order.
/// @return The counters that are not currently exempt.
[[nodiscard]] std::vector<std::string> ExcludingDeclaredAheadOfItsWriter(std::vector<std::string> const& spellings)
{
    std::vector<std::string> out;
    for (auto const counter: Enumerators<IMetricsSink::Counter>())
    {
        if (IsDeclaredAheadOfItsWriter(counter))
            continue;
        auto const index = CounterIndex(counter);
        REQUIRE(index.has_value());
        out.push_back(spellings.at(Unwrap(index)));
    }
    return out;
}

/// The repository root this build was configured from.
/// @return The root path.
[[nodiscard]] std::filesystem::path RepositoryRoot()
{
    return std::filesystem::path { Pace::Testing::CheckoutSourceDir };
}

/// @p path relative to the repository root, with forward slashes.
/// @param path An absolute path inside the repository.
/// @return The relative spelling the tables use.
[[nodiscard]] std::string RelativeSpelling(std::filesystem::path const& path)
{
    auto relative = std::filesystem::relative(path, RepositoryRoot()).generic_string();
    return relative;
}

/// Read @p path whole.
/// @param path The file to read.
/// @return Its bytes as text.
[[nodiscard]] std::string ReadWhole(std::filesystem::path const& path)
{
    std::ifstream input { path, std::ios::binary };
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

/// Whether @p c can appear inside a C++ identifier.
/// @param c The character to classify.
/// @return True for a letter, a digit or an underscore.
[[nodiscard]] constexpr bool IsIdentifierChar(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/// @p text split on newlines, without copying it.
///
/// A helper rather than `std::getline` over a `std::istringstream` at each of the two sites that
/// walk lines: that spelling is a C-style `for` (an init, a condition and no increment), which
/// `ctest -R test-loops` refuses anywhere under `src/` -- correctly, since a new one is to be
/// converted rather than backlogged. Not `views::split` either: `std::string_view`'s range
/// constructor is C++23 (P1989) and this file must build on the AppleClang that has no
/// `ranges::iota`, so the safe spelling is one `while` here and a range-`for` at both callers.
///
/// @param text The text to split; must outlive the result, which borrows from it.
/// @return One view per line, the terminating newline excluded.
[[nodiscard]] std::vector<std::string_view> LinesOf(std::string_view text)
{
    std::vector<std::string_view> out;
    auto rest = text;
    while (!rest.empty())
    {
        auto const at = rest.find('\n');
        if (at == std::string_view::npos)
        {
            out.push_back(rest);
            break;
        }
        out.push_back(rest.substr(0, at));
        rest.remove_prefix(at + 1);
    }
    return out;
}

/// The `Counter` enumerators, in declaration order, as they are SPELLED.
///
/// Parsed out of the header rather than derived from the catalogue, because a catalogue row
/// carries the Prometheus name and this check has to match C++ source text. The parse is tied
/// to the build by the case that asserts the count equals `EnumeratorCount`, so a parse that
/// silently stopped early is a failure rather than a smaller number.
///
/// @return Every enumerator but `Last`.
[[nodiscard]] std::vector<std::string> CounterSpellings()
{
    auto const text = ReadWhole(RepositoryRoot() / "src/Pace/Metrics/IMetricsSink.hpp");
    auto const open = text.find("enum class Counter :");
    REQUIRE(open != std::string::npos);
    auto const close = text.find("\n    };", open);
    REQUIRE(close != std::string::npos);

    auto const body = std::string_view { text }.substr(open, close - open);

    std::vector<std::string> out;
    for (auto const raw: LinesOf(body))
    {
        auto const start = raw.find_first_not_of(" \t");
        if (start == std::string_view::npos)
            continue;
        auto const line = raw.substr(start);
        if (line.starts_with("//") || line.starts_with("/*") || line.starts_with("*") || line.starts_with("enum")
            || line.starts_with("{"))
            continue;

        // A row is `Name,` or `Name = 0,`; anything else is prose this parse must not eat.
        auto const end = line.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
        if (end == std::string_view::npos || end == 0)
            continue;
        auto const name = line.substr(0, end);
        auto const rest = line.substr(end);
        if (rest.starts_with(",") || rest.starts_with(" = ") || rest.starts_with(" ="))
            if (name != "Last")
                out.emplace_back(name);
    }
    return out;
}

/// Every first-party source file under `src/`, excluding tests and test-only headers.
/// @return Absolute paths.
[[nodiscard]] std::vector<std::filesystem::path> ProductionSources()
{
    std::vector<std::filesystem::path> out;
    for (auto const& entry: std::filesystem::recursive_directory_iterator { RepositoryRoot() / "src" })
    {
        if (!entry.is_regular_file())
            continue;
        auto const& path = entry.path();
        auto const extension = path.extension().string();
        if (extension != ".cpp" && extension != ".hpp" && extension != ".h")
            continue;
        auto const relative = RelativeSpelling(path);
        if (relative.ends_with("_test.cpp") || relative.contains("/tests/"))
            continue;
        if (std::ranges::find(TestOnlyHeaders, relative) != TestOnlyHeaders.end())
            continue;
        if (std::ranges::find(DeclaringFiles, relative) != DeclaringFiles.end())
            continue;
        out.push_back(path);
    }
    return out;
}

/// Which counters @p text names, by their C++ spelling.
///
/// Matches `Counter::Name` however it is qualified -- `IMetricsSink::Counter::X` and
/// `Pace::IMetricsSink::Counter::X` both occur, and an unqualified `Counter::X` is the
/// commonest form inside the namespace.
///
/// **Reads the identifier that FOLLOWS `Counter::` rather than searching for each known name.**
/// The first version searched per name and then checked the character after the match, because
/// `Counter::WorkerJobsRefusedNoSlot` contains `Counter::WorkerJobsRefused` and a bare substring
/// search credits the shorter row with the longer one's sites -- six enumerator names here are a
/// strict prefix of another. Reading the whole identifier removes that hazard by construction
/// instead of guarding against it, and it walks the text once rather than 148 times.
///
/// @param text The file's contents.
/// @param spellings Every enumerator name.
/// @return The names found.
[[nodiscard]] std::set<std::string> CountersNamedIn(std::string_view text, std::vector<std::string> const& spellings)
{
    constexpr auto Needle = std::string_view { "Counter::" };

    std::set<std::string> out;
    auto at = text.find(Needle);
    while (at != std::string_view::npos)
    {
        auto const start = at + Needle.size();
        auto end = start;
        while (end < text.size() && IsIdentifierChar(text[end]))
            ++end;

        auto name = std::string { text.substr(start, end - start) };
        if (std::ranges::find(spellings, name) != spellings.end())
            out.insert(std::move(name));

        at = text.find(Needle, end);
    }
    return out;
}

/// The surfaces `CounterSoleWriterTable` attributes @p counter to.
/// @param counter The row.
/// @return Its surfaces.
[[nodiscard]] std::set<MetricsSurface> AttributedSurfaces(IMetricsSink::Counter counter)
{
    std::set<MetricsSurface> out;
    for (auto const& row: CounterSoleWriterTable)
        if (row.counter == counter)
            out.insert(row.surface);
    return out;
}

/// Whether @p surfaces is too NARROW for a writer living on @p surface.
///
/// Named rather than spelled inline at the one place it is asked, so the case that proves this
/// check can fail exercises the SAME expression the check does. A control built on a different
/// expression proves that expression works -- which is how a control comes to be the one
/// instrument nobody has verified.
///
/// @param surfaces What the table attributes the counter to.
/// @param surface Where a writer of it actually lives.
/// @return True when the attribution omits that writer's surface.
[[nodiscard]] bool AttributedTooNarrowly(std::set<MetricsSurface> const& surfaces, MetricsSurface surface)
{
    return !surfaces.contains(surface);
}

/// The five ways a catalogue row is written, read out of the tree.
struct WriterMechanismSets
{
    std::set<std::string> incremented; ///< `Increment(Counter::X)` call sites.
    std::set<std::string> refusalRow;  ///< A `SurfaceRefusal` row's `.counter = Counter::X`.
    std::set<std::string> outcomeRow;  ///< A `LeaseToken` outcome row's `.workerCounter = Counter::X`.
    std::set<std::string> returned;    ///< A classifier `return`ing the row for its caller to spend.
    std::set<std::string> profileRow;  ///< A `CacheTierProfile` row's `.hits = Counter::X` and its siblings.
};

/// Whether @p prefix, the text before `Counter::` with its qualifiers stripped, ends in a
/// designated member other than the two the refusal and outcome rows use.
///
/// That is a `CacheTierProfile` row: a tier's counters are its members, `.hits = Counter::X`, and
/// `LocalCache`/`CacheProxy` spend them through the profile, so no call site names the counter.
/// Read as ANY other member rather than as a list of the profile's member names, because a list
/// here would be a second copy of the struct that goes quietly stale when a member is added --
/// and the breadth is paid for by the pinned figure, since a designated member naming a counter
/// anywhere else moves it and fails the build.
/// @param prefix The line up to the counter, qualifiers stripped.
/// @return True for `.<member> = ` where the member is neither `counter` nor `workerCounter`.
[[nodiscard]] bool EndsInProfileMember(std::string_view prefix)
{
    constexpr auto Assign = std::string_view { " = " };
    if (!prefix.ends_with(Assign))
        return false;
    auto const member = prefix.substr(0, prefix.size() - Assign.size());
    auto const dot = member.rfind('.');
    if (dot == std::string_view::npos)
        return false;
    auto const name = member.substr(dot + 1);
    return !name.empty() && std::ranges::all_of(name, IsIdentifierChar) && name != "counter" && name != "workerCounter";
}

/// Classify every counter name this tree's production sources write, by which of the five
/// mechanisms names it.
///
/// Shared by the mechanism-figures case and by the staleness check beside
/// `DeclaredAheadOfItsWriterTable`, which both need to know whether a counter has a real writer
/// yet -- pulled out rather than duplicated, since two copies of a text scan are how they drift.
/// @param spellings Every counter, in enumerator order -- the vocabulary a mention must match.
/// @return The five sets.
[[nodiscard]] WriterMechanismSets ClassifyWriterMechanisms(std::vector<std::string> const& spellings)
{
    WriterMechanismSets sets;
    for (auto const& path: ProductionSources())
    {
        auto const text = ReadWhole(path);
        if (!text.contains("Counter::"))
            continue;
        for (auto const raw: LinesOf(text))
        {
            auto const start = raw.find_first_not_of(" \t");
            if (start == std::string_view::npos || raw.substr(start).starts_with("//"))
                continue;

            constexpr auto Needle = std::string_view { "Counter::" };
            // The advance is the loop's FIRST statement, as `MetricsDocumentation_test.cpp`'s
            // walk does it, so no `continue` below can skip it: a skipped advance re-finds the
            // same mention forever, a hang rather than a red.
            auto next = raw.find(Needle);
            while (next != std::string_view::npos)
            {
                auto const at = std::exchange(next, raw.find(Needle, next + Needle.size()));
                auto end = at + Needle.size();
                while (end < raw.size() && IsIdentifierChar(raw[end]))
                    ++end;

                auto const name = std::string { raw.substr(at + Needle.size(), end - at - Needle.size()) };
                // A name that is no catalogue row -- `Counter::Last`, the sentinel an unstated
                // profile column carries -- is stepped past.
                if (std::ranges::find(spellings, name) == spellings.end())
                    continue;

                // The text before `Counter::` still carries the qualification, and all three
                // spellings occur -- bare, `IMetricsSink::`, and `Pace::IMetricsSink::`.
                // Testing the raw prefix for `Increment(` therefore matched NOTHING and the
                // figure came back 0, which the pinned comparison caught rather than the eye.
                auto prefix = raw.substr(0, at);
                for (auto const qualifier: { std::string_view { "IMetricsSink::" }, std::string_view { "Pace::" } })
                    while (prefix.ends_with(qualifier))
                        prefix.remove_suffix(qualifier.size());

                if (prefix.ends_with("Increment(") || prefix.ends_with("Increment( "))
                    sets.incremented.insert(name);
                if (prefix.ends_with(".counter = "))
                    sets.refusalRow.insert(name);
                if (prefix.ends_with(".workerCounter = "))
                    sets.outcomeRow.insert(name);
                if (prefix.ends_with("return "))
                    sets.returned.insert(name);
                if (EndsInProfileMember(prefix))
                    sets.profileRow.insert(name);
            }
        }
    }
    return sets;
}

/// Every counter this tree currently writes, by any of the five mechanisms.
/// @param spellings Every counter, in enumerator order.
/// @return The union of `ClassifyWriterMechanisms`'s five sets.
[[nodiscard]] std::set<std::string> AnyWriterNames(std::vector<std::string> const& spellings)
{
    auto const sets = ClassifyWriterMechanisms(spellings);
    std::set<std::string> out;
    for (auto const* each: { &sets.incremented, &sets.refusalRow, &sets.outcomeRow, &sets.returned, &sets.profileRow })
        out.insert(each->begin(), each->end());
    return out;
}

/// Whether @p row is a STALE exemption: its counter already has a real production writer.
///
/// Named rather than spelled inline, for the reason `AttributedTooNarrowly` is: the case that
/// proves this predicate can say yes has to exercise the same expression the check runs, or the
/// control proves nothing about it.
/// @param row The exemption row.
/// @param spellings Every counter, in enumerator order.
/// @param anyWriter Every counter this tree currently writes.
/// @return True when @p row's counter is no longer writerless.
[[nodiscard]] bool ExemptionIsStale(DeclaredAheadOfItsWriter const& row,
                                    std::vector<std::string> const& spellings,
                                    std::set<std::string> const& anyWriter)
{
    // `CounterIndex` is the one place a `Counter` becomes an index (`ctest -R counter-index-seam`,
    // #1366); a cast written here would be a second one.
    auto const index = CounterIndex(row.counter);
    return index.has_value() && anyWriter.contains(spellings.at(*index));
}

} // namespace

TEST_CASE("counter-attribution: the Counter enum parses back exactly as the build sees it",
          "[metrics][hygiene][counter-attribution]")
{
    auto const spellings = CounterSpellings();

    // The positive control for every other case here, and the reason it is first: all of them
    // scan source text for these names, and a parse that stopped early would make each one pass
    // over a smaller catalogue while reporting nothing. A census returning a number nobody
    // checked is the shape this repository keeps paying for.
    CHECK(spellings.size() == EnumeratorCount<IMetricsSink::Counter>);
    CHECK(spellings.front() == "ConnectionsTotal");
    CHECK(std::ranges::find(spellings, "Last") == spellings.end());

    // And every name parsed is a name the catalogue carries, which ties the text to the table.
    CHECK(CounterTable.size() == spellings.size());
}

TEST_CASE("counter-attribution: every catalogue row is attributed to at least one surface",
          "[metrics][hygiene][counter-attribution]")
{
    // `EveryCounterIsAttributed` is a `static_assert`, so this cannot fail on a build that
    // exists. It is here because the static_assert proves the property and says nothing about
    // WHICH rows -- and a reader who wants to know what the attribution covers reads a test.
    for (auto const counter: Enumerators<IMetricsSink::Counter>())
        CHECK_FALSE(AttributedSurfaces(counter).empty());

    // One row per (counter, surface) pair, so the table is longer than the catalogue by exactly
    // the number of counters written from more than one component. Stated as a comparison
    // rather than as a literal, because a literal here is a second source of truth.
    CHECK(CounterSoleWriterTable.size() >= CounterTable.size());
}

TEST_CASE("counter-attribution: every production file naming a counter is classified",
          "[metrics][hygiene][counter-attribution]")
{
    auto const spellings = CounterSpellings();
    REQUIRE(spellings.size() == EnumeratorCount<IMetricsSink::Counter>);

    std::vector<std::string> unclassified;
    auto naming = std::size_t { 0 };
    for (auto const& path: ProductionSources())
    {
        auto const text = ReadWhole(path);
        if (!text.contains("Counter::"))
            continue;
        if (CountersNamedIn(text, spellings).empty())
            continue;
        ++naming;

        auto const relative = RelativeSpelling(path);
        auto const isWriter =
            std::ranges::any_of(WriterFiles, [&relative](auto const& row) { return row.path == relative; });
        auto const isReader =
            std::ranges::any_of(ReadsOnlyFiles, [&relative](auto const& row) { return row.path == relative; });
        if (!isWriter && !isReader)
            unclassified.push_back(relative);
    }

    // A file naming a counter and appearing on neither list is the SILENT direction: it may be
    // a new writer whose counters are attributed to somebody else's surface, and nothing about
    // the scrape would say so.
    INFO("add a WriterFiles row with its surface, or a ReadsOnlyFiles row saying what it does "
         "with the name instead");
    CHECK(unclassified.empty());
    for (auto const& path: unclassified)
        UNSCOPED_INFO("unclassified: " << path);

    // The scan must be seen to have found something before its empty result means anything.
    CHECK(naming == WriterFiles.size() + ReadsOnlyFiles.size());
}

TEST_CASE("counter-attribution: no counter is attributed more narrowly than its writers",
          "[metrics][hygiene][counter-attribution]")
{
    auto const spellings = CounterSpellings();
    REQUIRE(spellings.size() == EnumeratorCount<IMetricsSink::Counter>);

    std::map<std::string, IMetricsSink::Counter> byName;
    for (auto const counter: Enumerators<IMetricsSink::Counter>())
    {
        auto const index = CounterIndex(counter);
        REQUIRE(index.has_value());
        byName.emplace(spellings.at(Unwrap(index)), counter);
    }

    std::vector<std::string> tooNarrow;
    auto checked = std::size_t { 0 };
    for (auto const& row: WriterFiles)
    {
        auto const text = ReadWhole(RepositoryRoot() / row.path);
        REQUIRE_FALSE(text.empty());
        for (auto const& name: CountersNamedIn(text, spellings))
        {
            ++checked;
            if (AttributedTooNarrowly(AttributedSurfaces(byName.at(name)), row.surface))
                tooNarrow.push_back(std::string { row.path } + " writes " + name);
        }
    }

    // THE point of this file. A writer file naming a counter its surface is not attributed to
    // means a process serving that surface reports the row absent while being able to write
    // it -- a `-` where a real figure belongs, which is the failure nobody re-checks.
    CHECK(tooNarrow.empty());
    for (auto const& entry: tooNarrow)
        UNSCOPED_INFO("too narrow: " << entry);

    // Proving the check can FAIL, which the assertion above cannot do on a healthy tree: take a
    // real (file, counter) pair, remove that file's surface from the attribution, and put it
    // back through `AttributedTooNarrowly` -- the same predicate, so this settles that the
    // predicate discriminates rather than that some other expression does.
    REQUIRE(checked > 0);
    auto const& sample = WriterFiles.front();
    auto const sampleCounters = CountersNamedIn(ReadWhole(RepositoryRoot() / sample.path), spellings);
    REQUIRE_FALSE(sampleCounters.empty());
    auto const real = AttributedSurfaces(byName.at(*sampleCounters.begin()));
    CHECK_FALSE(AttributedTooNarrowly(real, sample.surface));

    auto narrowed = real;
    narrowed.erase(sample.surface);
    CHECK(AttributedTooNarrowly(narrowed, sample.surface));
}

TEST_CASE("counter-attribution: the mechanism figures quoted beside the table still hold",
          "[metrics][hygiene][counter-attribution]")
{
    auto const spellings = CounterSpellings();
    REQUIRE(spellings.size() == EnumeratorCount<IMetricsSink::Counter>);

    // Counters `DeclaredAheadOfItsWriterTable` names are catalogued before their writer, so they
    // cannot appear in any of the five sets below by construction -- counting them against a
    // figure that describes what this tree ACTUALLY writes would be the exact silent gap this
    // file exists to catch, just relocated from a row to a census. Excluded HERE rather than
    // hidden inside the classification, so the exemption count is a number this case states
    // rather than one folded away.
    auto const nonExempt = ExcludingDeclaredAheadOfItsWriter(spellings);
    INFO(spellings.size() - nonExempt.size() << " counter(s) declared ahead of their writer, per "
                                                "DeclaredAheadOfItsWriterTable");
    CHECK(nonExempt.size() + DeclaredAheadOfItsWriterTable.size() == spellings.size());

    // Five ways a row is written, and the whole reason the figures are worth pinning: a session
    // widening the attribution by reading only `SurfaceRefusal` tables reaches 101 of the 109
    // and leaves eleven rows looking unwritten. The text before the name on its own line
    // decides -- measured against a multi-line window, which agrees exactly.
    auto const sets = ClassifyWriterMechanisms(spellings);
    auto const& incremented = sets.incremented;
    auto const& refusalRow = sets.refusalRow;
    auto const& outcomeRow = sets.outcomeRow;
    auto const& returned = sets.returned;
    auto const& profileRow = sets.profileRow;

    // Pinned rather than pointed at: these describe this tree at one instant, and a figure that
    // tracked its own subject would silently re-attribute a real measurement to conditions it
    // was never taken under. Drift is a red build, which is what the previous "106 of 144" --
    // a sentence with nothing watching it -- did not get. Unaffected by the exemption above: none
    // of these five sets can contain a counter with no writer, exempt or not.
    CHECK(incremented.size() == 73);
    CHECK(refusalRow.size() == 154);
    CHECK(outcomeRow.size() == 10);
    CHECK(returned.size() == 6);
    // Ten members of the private tier's profile and six of the shared tier's, which leaves its
    // upstream members absent -- and four of the pressure watcher's level table (`.seconds`, `.entries`).
    CHECK(profileRow.size() == 20);

    auto const anyWriter = AnyWriterNames(spellings);

    // No NON-EXEMPT catalogue row is written by none of the five. The check for that is the whole
    // catalogue minus the exemptions, not a count: a row nobody writes and nobody has excused is a
    // row whose surface was guessed.
    CHECK(anyWriter.size() == nonExempt.size());
    CHECK(nonExempt.size() - incremented.size() == 185);

    // 154 rows have a refusal row; 153 of them have no increment site. Two figures one apart
    // measuring different things is how a census gets quoted wrong -- the first draft of the
    // comment beside `CounterSoleWriterTable` said 101 for both -- so the REACH of a
    // SurfaceRefusal-only reading is asserted separately from the row count.
    std::set<std::string> reachedByRefusalRowsAlone;
    for (auto const& name: refusalRow)
        if (!incremented.contains(name))
            reachedByRefusalRowsAlone.insert(name);
    CHECK(reachedByRefusalRowsAlone.size() == 153);

    // And four rows are written two ways, which is why the column sums to four more than the rows.
    // Said in words rather than as two totals: the totals were a second claim nothing checked, and
    // they had drifted one off the sets above them.
    CHECK(incremented.size() + refusalRow.size() + outcomeRow.size() + returned.size() + profileRow.size()
          == nonExempt.size() + 5);
}

TEST_CASE("counter-attribution: a counter declared ahead of its writer is exempt, but not forever",
          "[metrics][hygiene][counter-attribution]")
{
    auto const spellings = CounterSpellings();
    REQUIRE(spellings.size() == EnumeratorCount<IMetricsSink::Counter>);
    auto const anyWriter = AnyWriterNames(spellings);

    // THE point of this table: a row survives only while its counter genuinely has no writer. Once
    // a later task lands one, this loop is what makes leaving the row in place a red build rather
    // than a comment nobody re-reads.
    std::vector<std::string> stale;
    for (auto const& row: DeclaredAheadOfItsWriterTable)
    {
        REQUIRE_FALSE(row.reason.empty());
        if (ExemptionIsStale(row, spellings, anyWriter))
        {
            auto const index = CounterIndex(row.counter);
            REQUIRE(index.has_value());
            stale.push_back(spellings.at(Unwrap(index)));
        }
    }
    INFO("a row here whose counter now has a production writer must be deleted in the change that "
         "added the writer, not left as a stale exemption");
    CHECK(stale.empty());
    for (auto const& name: stale)
        UNSCOPED_INFO("stale exemption: " << name);

    // Proving the check can fail, in both directions this table protects against.

    // (1) The predicate says YES for a counter that already has a real writer: NodeCacheHits is
    // the private tier's profile row, which LocalCache spends, so a synthetic row claiming it is
    // "declared ahead of its writer" must read as stale.
    DeclaredAheadOfItsWriter const syntheticStale { .counter = IMetricsSink::Counter::NodeCacheHits,
                                                    .reason = "neutered: NodeCacheHits already has a writer" };
    CHECK(ExemptionIsStale(syntheticStale, spellings, anyWriter));

    // And NO for a counter that has no writer. The table is EMPTY once every counter it named has
    // one -- the state it exists to reach -- so the writerless counter is synthesised rather than
    // borrowed from a row: the same writer set with that one name taken out, as if its writer had
    // never been written.
    auto const hitsIndex = CounterIndex(IMetricsSink::Counter::NodeCacheHits);
    REQUIRE(hitsIndex.has_value());
    auto asIfUnwritten = anyWriter;
    REQUIRE(asIfUnwritten.erase(spellings.at(Unwrap(hitsIndex))) == 1);
    CHECK_FALSE(ExemptionIsStale(syntheticStale, spellings, asIfUnwritten));

    // (2) The mechanism-figures case's own guarantee, the other direction: a writerless counter
    // with NO exemption row is not excluded, so it counts against `nonExempt` and against nothing
    // in the writer set -- exactly the gap `anyWriter.size() == nonExempt.size()` exists to catch.
    auto const nonExempt = ExcludingDeclaredAheadOfItsWriter(spellings);
    CHECK(anyWriter.size() == nonExempt.size());
    CHECK_FALSE(asIfUnwritten.size() == nonExempt.size());
}

TEST_CASE("counter-attribution: a name that prefixes another is not credited with its mentions",
          "[metrics][hygiene][counter-attribution]")
{
    auto const spellings = CounterSpellings();
    REQUIRE(spellings.size() == EnumeratorCount<IMetricsSink::Counter>);

    // THE CONTROL, and the reason this case exists rather than trusting the boundary check to
    // be obviously right: the hazard is only real if some enumerator name is a strict prefix of
    // another, so that is measured rather than assumed. Six pairs today --
    // `ConnectionsTotal`/`ConnectionsTotalTls`, `DispatchLeasesReleased`/`...Late` and four more
    // -- which makes a bare substring search credit the shorter row with the longer one's sites
    // and attribute counters to surfaces that do not write them.
    std::vector<std::pair<std::string, std::string>> prefixPairs;
    for (auto const& shorter: spellings)
        for (auto const& longer: spellings)
            if (shorter != longer && longer.starts_with(shorter))
                prefixPairs.emplace_back(shorter, longer);
    REQUIRE_FALSE(prefixPairs.empty());

    for (auto const& [shorter, longer]: prefixPairs)
    {
        INFO(shorter << " is a prefix of " << longer);

        // The longer name alone must name the longer row and NOT the shorter one.
        auto const onlyLonger = CountersNamedIn("x = Counter::" + longer + ";", spellings);
        CHECK(onlyLonger.contains(longer));
        CHECK_FALSE(onlyLonger.contains(shorter));

        // And the shorter name alone still reads, so the boundary check has not gone too far --
        // the direction a fix for the above overshoots into.
        auto const onlyShorter = CountersNamedIn("x = Counter::" + shorter + ";", spellings);
        CHECK(onlyShorter.contains(shorter));
        CHECK_FALSE(onlyShorter.contains(longer));
    }
}
