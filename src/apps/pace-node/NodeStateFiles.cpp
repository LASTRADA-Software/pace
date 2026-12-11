// SPDX-License-Identifier: Apache-2.0
#include "CacheTier.hpp"
#include "NodeIdentity.hpp"
#include "NodeStateFiles.hpp"
#include "RaftStoreArchiver.hpp"

#include <Pace/Cluster/FleetEndpoints.hpp>
#include <Pace/Cluster/FormationRecord.hpp>
#include <Pace/Consensus/DurableFile.hpp>
#include <Pace/Consensus/FileRaftStorage.hpp>
#include <Pace/Platform/FileTrust.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <core/Ranges.hpp>

namespace Pace::Node
{

namespace
{
    /// What the whole consensus store's remedy is: its three files are one store.
    constexpr std::string_view ConsensusStoreRemedy =
        "Move the consensus store -- every raft file beside it -- aside, and this node catches up from its "
        "cluster's leader";

    /// What every history file's remedy is.
    constexpr std::string_view HistoryRemedy = "Remove it to keep this node's history there again";

    /// @p text with no full stop of its own: an operating system's message already ends in one
    /// ("Access is denied."), and a sentence built around it would end in two.
    /// @param text The message.
    /// @return It, without trailing full stops or white space.
    [[nodiscard]] std::string AsClause(std::string text)
    {
        while (!text.empty() && (text.back() == '.' || text.back() == ' ' || text.back() == '\r' || text.back() == '\n'))
            text.pop_back();
        return text;
    }

    /// Who CAN list a state directory this account could not: the remedy for a listing refused.
#if defined(_WIN32)
    constexpr std::string_view WhoCanListIt =
        "Judge it as an account that may list it: elevated, as an administrator (a service's state directory is "
        "readable by SYSTEM, the administrators and the service alone), or as the service itself";
#else
    constexpr std::string_view WhoCanListIt =
        "Judge it as an account that may list it: root, or the account the service runs as";
#endif

    /// The sentence every refusal shares, naming the owner -- and nothing about who put it there,
    /// which an owner does not say: a file the node's own service wrote is "another account's" to
    /// an operator judging it from a seat the trusted-owner set does not cover.
    [[nodiscard]] std::string OwnedByAnother(std::filesystem::path const& path, FileOwner const& owner)
    {
        return std::format("{} is owned by {}, which is neither the account judging it, an administrative one, nor "
                           "an account this judgement counts as the node's own",
                           path.string(),
                           owner.name);
    }

    /// Why @p path, which other accounts may WRITE, refuses the start: whoever owns it, its
    /// contents are theirs to choose.
    [[nodiscard]] std::string WritableEntryRefusal(std::filesystem::path const& path, NodeStateFileRow const& row)
    {
        auto remedy = std::string {};
        for (auto const& command: OthersMayWriteRemedy(path))
            remedy += std::format("{}{}", remedy.empty() ? "" : ", then ", command);
        return std::format("{} can be written by accounts other than its owner and the administrators. It holds {}, "
                           "and this node will not {}. If nobody else can have written it, restrict it with: {}. "
                           "If somebody else may have, what it holds is theirs: {}. Nothing was changed",
                           path.string(),
                           row.holds,
                           row.trusting,
                           remedy,
                           row.remedy);
    }

    /// Why @p path refuses the start when whether others may write it could not be asked.
    ///
    /// **Cannot tell is a refusal, never a pass**: an integrity check that cannot answer has not
    /// answered no, and a file whose permissions this account cannot read is exactly what a
    /// planted one could present.
    [[nodiscard]] std::string UndeterminedWritersRefusal(std::filesystem::path const& path,
                                                         NodeStateFileRow const& row,
                                                         std::error_code error)
    {
        return std::format("{}: whether accounts other than its owner and the administrators may write it could not "
                           "be determined ({}). It holds {}, and this node will not {} while it cannot say who may "
                           "have written it. Make its permissions readable by the account this node runs as; "
                           "nothing was changed",
                           path.string(),
                           error.message(),
                           row.holds,
                           row.trusting);
    }

    /// Why @p path, which no row names, refuses the start whoever wrote it.
    [[nodiscard]] std::string UnknownEntryRefusal(std::filesystem::path const& path)
    {
        return std::format("{} is in the directory that holds this node's identity key, and this build keeps no "
                           "entry by that name: the node writes nothing there without a row, so it cannot say what "
                           "this is or who put it there. Remove it; nothing was changed",
                           path.string());
    }

    /// Why @p path, which another account owns, refuses the start.
    [[nodiscard]] std::string ForeignEntryRefusal(std::filesystem::path const& path,
                                                  FileOwner const& owner,
                                                  NodeStateFileRow const* row,
                                                  bool temporary)
    {
        // No row: refused whoever owns it (`UnknownEntry`), so its removal is the remedy whatever
        // the seat -- the one case where naming the owner is not the whole answer.
        if (row == nullptr)
            return std::format("{}, in the directory that holds this node's identity key, and this build keeps no "
                               "entry by that name, so it is refused whoever owns it. Remove it; nothing was changed",
                               OwnedByAnother(path, owner));
        if (temporary)
            return std::format("{}, as a temporary of {}, which holds {}: nothing in the directory is trusted while an "
                               "entry this judgement cannot vouch for is in it. {}. Only an entry nobody but this "
                               "node should have written -- a planted one -- is removed; nothing was changed",
                               OwnedByAnother(path, owner),
                               row->Name(),
                               row->holds,
                               JudgeFromTheServiceSeat(owner.name));
        return std::format("{}. It holds {}, and this node will not {}. {}. Only a file nobody but this node should "
                           "have written -- a planted one -- calls for this: {}; nothing was changed",
                           OwnedByAnother(path, owner),
                           row->holds,
                           row->trusting,
                           JudgeFromTheServiceSeat(owner.name),
                           row->remedy);
    }
} // namespace

namespace
{
    /// One row per `StateFile`, in enumerator order.
    constexpr EnumTable<StateFile, NodeStateFileRow> Rows { {
        NodeStateFileRow { .file = StateFile::Key,
                           .holds = "this node's identity key",
                           .trusting = "prove itself with a secret somebody else chose and holds",
                           .remedy = "Remove it to mint this node's own, which the cluster must then admit",
                           .answer = ForeignStateFileAnswer::RefuseStart },
        NodeStateFileRow { .file = StateFile::Identity,
                           .holds = "the id this node answers to",
                           .trusting = "answer to an id somebody else chose",
                           .remedy = "Remove it, and this node mints an id its cluster must then admit",
                           .answer = ForeignStateFileAnswer::RefuseStart },
        NodeStateFileRow { .file = StateFile::Formation,
                           .holds = "the formation record this node runs by",
                           .trusting = "form or join the cluster somebody else chose",
                           .remedy = "Remove it, and this node starts on a record of its own, which its cluster "
                                     "must then admit again",
                           .answer = ForeignStateFileAnswer::RefuseStart },
        NodeStateFileRow { .file = StateFile::RaftState,
                           .holds = "this node's consensus term and vote",
                           .trusting = "vote by a term somebody else wrote",
                           .remedy = ConsensusStoreRemedy,
                           .answer = ForeignStateFileAnswer::RefuseStart },
        NodeStateFileRow { .file = StateFile::RaftLog,
                           .holds = "this node's consensus log",
                           .trusting = "replay commands somebody else wrote",
                           .remedy = ConsensusStoreRemedy,
                           .answer = ForeignStateFileAnswer::RefuseStart },
        NodeStateFileRow { .file = StateFile::RaftSnapshot,
                           .holds = "this node's consensus snapshot",
                           .trusting = "restore a cluster state somebody else wrote",
                           .remedy = ConsensusStoreRemedy,
                           .answer = ForeignStateFileAnswer::RefuseStart },
        NodeStateFileRow { .file = StateFile::FleetEndpoints,
                           .holds = "the endpoints this node remembers its cluster at",
                           .trusting = "dial, and prove itself to, an endpoint somebody else chose",
                           .remedy = "Remove it, and this node finds its cluster through its configuration",
                           .answer = ForeignStateFileAnswer::RefuseStart },
        NodeStateFileRow { .file = StateFile::NodeHistory,
                           .holds = "this node's own history",
                           .trusting = "chart readings somebody else wrote",
                           .remedy = HistoryRemedy,
                           .answer = ForeignStateFileAnswer::StartWithout },
        NodeStateFileRow { .file = StateFile::FleetHistory,
                           .holds = "the fleet's history",
                           .trusting = "chart readings somebody else wrote",
                           .remedy = HistoryRemedy,
                           .answer = ForeignStateFileAnswer::StartWithout },
        NodeStateFileRow { .file = StateFile::ReceivedHistory,
                           .holds = "the history other machines handed over",
                           .trusting = "chart readings somebody else wrote",
                           .remedy = HistoryRemedy,
                           .answer = ForeignStateFileAnswer::StartWithout },
        NodeStateFileRow { .file = StateFile::RequesterHistory,
                           .holds = "the compiles each requesting machine was granted",
                           .trusting = "report compile counts somebody else wrote",
                           .remedy = HistoryRemedy,
                           .answer = ForeignStateFileAnswer::StartWithout },
        NodeStateFileRow { .file = StateFile::ToolchainHistory,
                           .holds = "the compiles each toolchain was granted",
                           .trusting = "report compile counts somebody else wrote",
                           .remedy = HistoryRemedy,
                           .answer = ForeignStateFileAnswer::StartWithout },
        NodeStateFileRow { .file = StateFile::Archive,
                           .holds = "the consensus stores of clusters this node left",
                           .trusting = "keep, as the store of a cluster it left, one somebody else put there",
                           .remedy = "Remove it: it holds only the stores of clusters this node has left, and this "
                                     "node never opens them again",
                           .answer = ForeignStateFileAnswer::RefuseStart },
        NodeStateFileRow { .file = StateFile::SharedCache,
                           .holds = "the fleet's shared cache this node serves",
                           .trusting = "serve the fleet objects somebody else stored",
                           .remedy = "Remove it, and the shared tier starts empty: it holds only cached objects, "
                                     "which the fleet compiles again",
                           .answer = ForeignStateFileAnswer::StartWithout },
    } };

    static_assert(RowsInEnumeratorOrder(Rows, &NodeStateFileRow::file),
                  "NodeStateFiles must hold one row per StateFile, in enumerator order");
} // namespace

std::span<NodeStateFileRow const> NodeStateFiles()
{
    return Rows;
}

std::span<std::string_view const> NodeStateTemporarySuffixes()
{
    // One: every state file is replaced through the one durable writer (`Consensus::ReplaceFileAtomically`).
    static constexpr auto suffixes = std::array { Consensus::ReplacementSuffix };
    return suffixes;
}

std::span<std::string_view const> NodeStateProbeLeftovers()
{
    static constexpr auto names = std::array { Consensus::ReplaceProbeFileName, Consensus::ReplaceProbeTemporaryName };
    return names;
}

NodeStateFileRow const* NodeStateFileRowOf(std::string_view name)
{
    auto const named = [](std::string_view wanted) -> NodeStateFileRow const* {
        for (auto const& row: NodeStateFiles())
            if (row.Name() == wanted)
                return &row;
        return nullptr;
    };
    if (auto const* row = named(name))
        return row;
    for (auto const suffix: NodeStateTemporarySuffixes())
        if (name.ends_with(suffix))
            if (auto const* row = named(name.substr(0, name.size() - suffix.size())))
                return row;
    return nullptr;
}

namespace
{
    /// The row of @p file.
    /// @param file A state file.
    /// @return Its row.
    [[nodiscard]] NodeStateFileRow const* RowFor(StateFile file) noexcept
    {
        return &Rows[static_cast<std::size_t>(file)];
    }

    /// The archive's layout: one directory per archived store, named as `IsArchiveDirectoryName`
    /// allows -- the rule the archiver names them by -- holding nothing but that store, each file
    /// answering as its own raft row.
    /// @param below The entry's path components below the archive directory; never empty.
    /// @return Its row, or nullptr for an entry the archiver never writes.
    [[nodiscard]] NodeStateFileRow const* ArchiveEntryRowOf(std::span<std::string const> below)
    {
        if (below.size() > 2 || !IsArchiveDirectoryName(below[0]))
            return nullptr;
        if (below.size() == 1)
            return RowFor(StateFile::Archive);
        if (!std::ranges::contains(Consensus::FileRaftStorage::StoreFileNames(), std::string_view { below[1] }))
            return nullptr;
        return NodeStateFileRowOf(below[1]);
    }

    /// The shared tier's layout: its disk store (`SharedCacheStorePath`), answering as the directory's
    /// own row, and nothing beside it -- `CowTreeStorage` locks the store file itself and writes no
    /// sibling, no lock file, temporary or conversion artefact.
    /// @param below The entry's path components below the shared tier's directory; never empty.
    /// @return Its row, or nullptr for an entry the tier never writes.
    [[nodiscard]] NodeStateFileRow const* SharedCacheEntryRowOf(std::span<std::string const> below)
    {
        if (below.size() != 1 || below[0] != DiskStoreFileName)
            return nullptr;
        return RowFor(StateFile::SharedCache);
    }

    /// A directory the node writes into its state directory, and how what is below it is named.
    struct NestedLayoutRow
    {
        StateFile directory; ///< The directory; its NAME is `StateFileNames`'.
        /// The row an entry below it answers as, from its path components below the directory, or
        /// nullptr for one nothing this build writes there.
        NodeStateFileRow const* (*entryRowOf)(std::span<std::string const> below);
    };

    /// Every directory the node writes into its state directory: a new one is a row here, or the
    /// walk refuses what it holds at the next start.
    constexpr auto NestedLayouts = std::array {
        NestedLayoutRow { .directory = StateFile::Archive, .entryRowOf = &ArchiveEntryRowOf },
        NestedLayoutRow { .directory = StateFile::SharedCache, .entryRowOf = &SharedCacheEntryRowOf },
    };

    /// The row an entry BELOW the state directory's top level answers as, or nullptr.
    ///
    /// Only the directories `NestedLayouts` names hold anything, each in its own fixed layout.
    /// Anything else down there is nothing this build wrote.
    /// @param relative The entry's path relative to the state directory.
    /// @return Its row, or nullptr for an entry no row names.
    [[nodiscard]] NodeStateFileRow const* NestedEntryRowOf(std::filesystem::path const& relative)
    {
        auto parts = std::vector<std::string> {};
        for (auto const& part: relative)
            parts.push_back(part.string());
        if (parts.size() < 2)
            return nullptr;
        auto const* const layout = core::findIfOrNull(
            NestedLayouts, [&parts](NestedLayoutRow const& row) { return parts[0] == StateFileName(row.directory); });
        if (layout == nullptr)
            return nullptr;
        return layout->entryRowOf(std::span<std::string const> { parts }.subspan(1));
    }
} // namespace

std::expected<void, NodeKeyRefusal> RefuseForeignStateFiles(std::filesystem::path const& stateDirectory,
                                                            INodeKeyFileGuard& guard)
{
    auto failure = std::error_code {};
    auto walk = std::filesystem::recursive_directory_iterator { stateDirectory, failure };
    if (failure == std::errc::no_such_file_or_directory)
        return {};
    auto const unlisted = [&stateDirectory](std::error_code const& error) {
        return std::unexpected { NodeKeyRefusal {
            .fault = NodeKeyFault::Unreadable,
            .message = std::format("cannot list {} to ask who owns what it holds: {}. Nothing in it is trusted until "
                                   "it can be. {}",
                                   stateDirectory.string(),
                                   AsClause(error.message()),
                                   WhoCanListIt) } };
    };
    if (failure)
        return unlisted(failure);

    while (walk != std::filesystem::recursive_directory_iterator {})
    {
        auto const& entry = *walk;
        // A link before its owner: the owner of a link is not the owner of what it points at,
        // and the node writes none. Never followed -- the walk does not descend through one.
        if (guard.IsLink(entry.path()))
            return std::unexpected { NodeKeyRefusal {
                .fault = NodeKeyFault::LinkEntry,
                .message = std::format("{} is a link, and this node writes none into the directory that holds its "
                                       "identity key: somebody else put it there, pointing wherever they chose, and "
                                       "nothing it leads to is this node's to trust. Remove the link; nothing was "
                                       "changed",
                                       entry.path().string()) } };
        // An entry directly in the directory is one of the node's files by its name; deeper, only
        // the archive's fixed layout is anything this build keeps.
        auto const name = entry.path().filename().string();
        // The replace probe's leftovers, by name and only as regular files: nothing reads them, and
        // the next probe clears them. Refusing them would turn one crash during a start into a node
        // that never starts again until somebody deletes a file. Asked of the ENTRY, never of what it
        // points to: a link of that name is not a leftover the probe wrote.
        auto isFile = std::error_code {};
        if (walk.depth() == 0 && std::ranges::contains(NodeStateProbeLeftovers(), std::string_view { name })
            && std::filesystem::is_regular_file(entry.symlink_status(isFile)))
        {
            walk.increment(failure);
            if (failure)
                return unlisted(failure);
            continue;
        }
        auto const* row =
            walk.depth() == 0 ? NodeStateFileRowOf(name) : NestedEntryRowOf(entry.path().lexically_relative(stateDirectory));
        auto const temporary = walk.depth() == 0 && row != nullptr && name != row->Name();
        // A temporary answers as the file it was replacing: a history's is never read either, and
        // is set aside where it is read.
        auto const refusesStart = row == nullptr || row->answer == ForeignStateFileAnswer::RefuseStart;
        if (auto const owner = guard.OwnerOf(entry.path()); owner.standing == FileOwnerStanding::Another && refusesStart)
            return std::unexpected { NodeKeyRefusal {
                .fault = NodeKeyFault::ForeignOwner, .message = ForeignEntryRefusal(entry.path(), owner, row, temporary) } };
        // An entry no row names is refused WHOEVER wrote it: the node writes nothing without a
        // row, so one there is nothing this build can say anything about -- and its own account's
        // copy is no less decisive than another's once something reads it.
        if (row == nullptr)
            return std::unexpected { NodeKeyRefusal { .fault = NodeKeyFault::UnknownEntry,
                                                      .message = UnknownEntryRefusal(entry.path()) } };
        // And WHO MAY WRITE it, beside who owns it: a file others can rewrite holds what they chose.
        // A history is set aside where it is read instead, as another account's is.
        if (refusesStart)
        {
            auto const writable = guard.OthersMayWrite(entry.path());
            if (!writable.has_value())
                return std::unexpected { NodeKeyRefusal {
                    .fault = NodeKeyFault::WritersUndetermined,
                    .message = UndeterminedWritersRefusal(entry.path(), *row, writable.error()) } };
            if (*writable)
                return std::unexpected { NodeKeyRefusal { .fault = NodeKeyFault::OthersMayWrite,
                                                          .message = WritableEntryRefusal(entry.path(), *row) } };
        }
        walk.increment(failure);
        if (failure)
            return unlisted(failure);
    }
    return {};
}

std::string StateFileUnreadableHint(std::filesystem::path const& path)
{
#if defined(_WIN32)
    auto isDirectory = std::error_code {};
    std::string_view const recurse = std::filesystem::is_directory(path, isDirectory) ? " /T" : "";
    return std::format(". If an elevated command (--print-identity, an install) wrote it before the "
                       "service's first start, the service's account may not be able to read it; hand it over with: "
                       "icacls \"{}\" /setowner \"NT SERVICE\\<the service's name>\"{}",
                       path.string(),
                       recurse);
#else
    auto isDirectory = std::error_code {};
    std::string_view const recurse = std::filesystem::is_directory(path, isDirectory) ? " -R" : "";
    return std::format(". If a command run as another account (sudo --print-identity, an install) "
                       "wrote it before the service's first start, the service's account may not be able to read it; "
                       "hand it over with: chown{} <the service's user> '{}'",
                       recurse,
                       path.string());
#endif
}

namespace
{
    /// Why @p path, a `StartWithout` entry, is set aside where it is read, or nothing when it is
    /// this node's to read.
    ///
    /// "Cannot tell" sets it aside too, the opposite answer to the state files' and for the storage
    /// rule's reason: no state of such a file may keep a node from starting, so the safe outcome is
    /// starting without it rather than refusing. An absent entry is not asked about.
    /// @param path The entry.
    /// @param guard Who owns it and who may write it.
    /// @return Who could have written it, as a clause with no full stop; nothing to read it.
    [[nodiscard]] std::optional<std::string> WhyNotReadable(std::filesystem::path const& path, INodeKeyFileGuard& guard)
    {
        auto absent = std::error_code {};
        if (path.empty() || !std::filesystem::exists(path, absent))
            return std::nullopt;
        auto const owner = guard.OwnerOf(path);
        auto const writable = guard.OthersMayWrite(path);
        if (owner.standing != FileOwnerStanding::Another && writable == std::expected<bool, std::error_code> { false })
            return std::nullopt;
        if (owner.standing == FileOwnerStanding::Another)
            return OwnedByAnother(path, owner);
        if (writable.has_value())
            return std::format("{} can be written by accounts other than its owner and the administrators", path.string());
        return std::format("whether accounts other than its owner and the administrators may write {} could not be "
                           "determined ({})",
                           path.string(),
                           writable.error().message());
    }
} // namespace

HistoryPaths SetAsideForeignHistory(HistoryPaths paths, INodeKeyFileGuard& guard, ILogger& logger)
{
    for (auto* const path: { &paths.fleet, &paths.node, &paths.received, &paths.requesters, &paths.toolchains })
    {
        auto const who = WhyNotReadable(*path, guard);
        if (!who.has_value())
            continue;
        auto const* row = NodeStateFileRowOf(path->filename().string());
        logger.Logf(LogLevel::Warn,
                    "{}. It holds {}, which this node starts without: it is not read and not written over, and "
                    "this node keeps no history there until it is gone. {}",
                    *who,
                    row != nullptr ? row->holds : std::string_view { "a history" },
                    row != nullptr ? row->remedy : HistoryRemedy);
        path->clear();
    }
    return paths;
}

std::optional<std::string> SetAsideForeignSharedCache(std::filesystem::path const& store, INodeKeyFileGuard& guard)
{
    auto const& row = *RowFor(StateFile::SharedCache);
    // The directory before the store: another account's directory is one whose entries are theirs
    // to plant or replace, whoever owns the store in it today.
    for (auto const& entry: { store.parent_path(), store })
        if (auto const who = WhyNotReadable(entry, guard); who.has_value())
            return std::format("{}. It holds {}, which this node does not serve: the shared tier is not opened and "
                               "nothing in it is read or written over until it is gone. {}",
                               *who,
                               row.holds,
                               row.remedy);
    return std::nullopt;
}

std::expected<KeptFormation, FormationUnread> ReadStateDirectoryFormation(std::filesystem::path const& stateDirectory,
                                                                          INodeKeyFileGuard& guard)
{
    // The directory's judgement keeps its fault's STAGE: an I/O arm (`Unreadable`,
    // `WritersUndetermined`) is retried under a supervisor, a verdict (`ForeignOwner`) is not.
    if (auto walked = JudgeStateDirectory(stateDirectory, guard); !walked.has_value())
    {
        auto refusal = std::move(walked).error();
        return std::unexpected { FormationUnread { .reason = std::move(refusal.message), .stage = StageOf(refusal.fault) } };
    }
    Cluster::FileFormationStore const store { stateDirectory };
    Cluster::FleetEndpointsFile endpoints { stateDirectory };
    return ReadKeptFormation(store, endpoints)
        .transform([&stateDirectory](KeptFormation kept) { return WithHeldNodeKey(std::move(kept), stateDirectory); })
        .transform_error([&stateDirectory](std::string const& error) {
            return FormationUnread { .reason =
                                         error + StateFileUnreadableHint(stateDirectory / Cluster::FormationRecordFileName),
                                     .stage = StartStage::Formation };
        });
}

KeptFormation WithHeldNodeKey(KeptFormation kept, std::filesystem::path const& stateDirectory)
{
    if (kept.record.has_value() && CommittedUnderOwnKey(*kept.record))
        kept.ownKey = ReadHeldNodeKey(stateDirectory).transform_error([](NodeKeyRefusal refusal) {
            return FormationUnread { .reason = std::move(refusal.message), .stage = StageOf(refusal.fault) };
        });
    return kept;
}

std::optional<Platform::ReplaceRoute> ReportReplaceRoute(std::filesystem::path const& directory,
                                                         Consensus::IDurableFiles& files,
                                                         Platform::IReplacingRename const& rename,
                                                         ILogger& logger,
                                                         IMetricsSink& metrics,
                                                         NodeConditions& conditions)
{
    auto const probed = Consensus::ProbeReplaceRoute(directory, files, rename);
    if (!probed.has_value())
    {
        logger.Logf(LogLevel::Warn,
                    "cannot tell how the state files in {} are replaced: {}",
                    directory.string(),
                    probed.error().context);
        conditions.NotEvaluated(
            NodeCondition::StateDirectoryUnsynced,
            std::format("the replace probe in {} could not run: {}", directory.string(), probed.error().context));
        return std::nullopt;
    }
    if (probed->directoryUnsynced)
    {
        metrics.Increment(IMetricsSink::Counter::StateDirectorySyncsUnsupported);
        logger.Logf(LogLevel::Warn,
                    "the filesystem holding {} cannot sync a directory ({} {}: {}), so a replaced state file is "
                    "not known to survive a power loss there: every replace still lands and is used, and one a "
                    "power cut takes back is read as the file before it. For durable replaces, stop the node, move "
                    "the state directory whole to a local volume and point --cluster-dir at it",
                    directory.string(),
                    probed->directoryUnsynced.category().name(),
                    probed->directoryUnsynced.value(),
                    probed->directoryUnsynced.message());
        conditions.Raise(NodeCondition::StateDirectoryUnsynced,
                         std::format("the filesystem holding {} answered a directory sync {} {}: {}",
                                     directory.string(),
                                     probed->directoryUnsynced.category().name(),
                                     probed->directoryUnsynced.value(),
                                     probed->directoryUnsynced.message()));
    }
    else
    {
        conditions.Clear(NodeCondition::StateDirectoryUnsynced);
    }
    if (probed->route == Platform::ReplaceRoute::Classic)
    {
        metrics.Increment(IMetricsSink::Counter::StateFileReplacesFellBack);
        logger.Logf(LogLevel::Warn,
                    "the state files in {} are replaced by the classic rename: the POSIX-semantics rename was refused "
                    "({} {}: {}). Every replace still lands, but a reader holding one open now makes its replace fail",
                    directory.string(),
                    probed->posixRefusal.category().name(),
                    probed->posixRefusal.value(),
                    probed->posixRefusal.message());
    }
    return probed->route;
}

} // namespace Pace::Node
