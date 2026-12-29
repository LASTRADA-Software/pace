// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <Pace/Cache/CacheEntry.hpp>
#include <Pace/Cache/IStorage.hpp>
#include <Pace/Core/Compression.hpp>
#include <Pace/Core/Errors/StorageError.hpp>
#include <Pace/Core/StringHash.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <CowTree/CowTree.hpp>
#include <CowTree/FilePageStore.hpp>
#include <CowTree/IPageStore.hpp>
#include <core/platform/Clock.hpp>

namespace Pace
{

/// IStorage backed by a persistent CowTree.
///
/// Each call (Set, Add, ...) opens a write transaction, encodes the
/// `CacheEntry` into a flat byte string, commits, and updates an in-
/// memory LRU mirror used purely for eviction accounting. Reads go
/// through `BeginRead` so they never block a writer.
///
/// The LRU mirror starts empty at Open and holds what this session touched;
/// entries on disk enter it when they are first read or written.
///
/// The page size is a small fixed value (`DefaultStoragePageSize`), decoupled
/// from `maxValueBytes` — so a tiny write never shuffles a multi-megabyte page.
/// A value larger than `PageSize()/4` is stored out-of-line as a chain of
/// overflow pages; the leaf then holds only a small descriptor.
///
/// Leaf-record encoding (little-endian on disk; format v5):
/// ```
/// u8  kind                 (0 = inline, 1 = overflow)
/// u8  codec                (CompressionCodec id: 0 = none, 1 = lz4, 2 = zstd)
/// u32 flags
/// u64 cas
/// i64 expiry_us            (WALL-clock microseconds since the epoch; INT64_MAX = never)
/// u64 generation
/// i64 lastAccess_us        (wall-clock microseconds; INT64_MIN = never accessed)
/// u8  stale                (0 = live, 1 = stale)
/// -- inline:   u32 stored_len ; u32 original_len ; [stored bytes]
/// -- overflow: u64 stored_len ; u64 original_len ; u64 root_page_id
/// ```
/// The value bytes are stored **compressed** when `codec != none`; `stored_len`
/// (inline `value_len` / overflow `total_len`) is the on-disk byte count and
/// `original_len` is the pre-compression length used to size the decompress
/// buffer. `codec == none` stores the value verbatim and `original_len ==
/// stored_len`. Each record carries its own codec, so a store may freely mix
/// codecs; changing the configured codec only affects subsequent writes and no
/// migration is ever required.
///
/// Each overflow page is `[u32 crc32c][u64 next_page_id][u32 chunk_len][chunk]`
/// (next == 0 marks the last page). The CRC is computed over everything that
/// follows it — the `next` link, `chunk_len`, and the chunk — so a torn write
/// to the chain linkage (not just the payload) is detected on read; data pages
/// otherwise carry no read-time checksum. A store of any other vintage is
/// rejected on Open with `StorageErrorCode::UnsupportedFormatVersion` rather
/// than mis-parsed.
///
/// Callers speak steady-clock instants, and a steady clock restarts with the
/// machine, so no steady reading is ever written: see `WallClockOffset`. What
/// must outlive the process beside the records -- the flush generation and the
/// CAS high-water mark -- is one more reserved record, `StoreStateKey`.
class CowTreeStorage final: public IStorage
{
  public:
    /// On-disk record-layout version this build WRITES. 4 added the per-entry
    /// compression codec + original-length fields; 5 keeps every field where 4
    /// had it and changes what the two timestamps MEAN (wall clock rather than
    /// steady clock, #1704), and adds the `StoreStateKey` record (#1690, #1703).
    /// A store carrying any other version is refused on Open rather than
    /// mis-parsed under this layout.
    ///
    /// Public because it is part of the on-disk contract, not an implementation
    /// detail: the diagnostics quote it, and anything that has to build or
    /// inspect a store of a known vintage needs the same number this class
    /// stamps rather than a second copy of it.
    static constexpr std::uint32_t CurrentFormatVersion = 5;

    /// Reserved tree key holding the format-version sentinel, whose value is
    /// `[u32 version]` little-endian.
    ///
    /// Chosen to be unreachable by the memcached-family wire protocols: it
    /// leads with control bytes (NUL + SOH), which those protocols forbid in
    /// keys. A RESP binary key could in principle collide, but a client would
    /// have to store this exact magic; even then only the sentinel read is
    /// affected, never the integrity of other data. Built via an explicit
    /// length so the embedded NULs are not truncated.
    static constexpr char FormatMarkerKeyBytes[] = { '\0', '\1', 'f', 'a', 's', 't', 'c', 'a', 'c',
                                                     'h',  'e',  'd', '.', 'f', 'm', 't', '\0' };
    static constexpr std::string_view FormatMarkerKey { FormatMarkerKeyBytes, sizeof(FormatMarkerKeyBytes) };

    /// Reserved tree key recording an in-flight conversion, whose value is
    /// `[u32 fromVersion][u32 toVersion][u64 highest CAS seen][last converted key]`.
    ///
    /// Unreachable by the wire protocols for the same reason as
    /// `FormatMarkerKey`, and separate from it because the two state different
    /// things: the format marker says what the records ARE, this says what they
    /// are part-way through becoming. Its presence is what turns an interrupted
    /// conversion from a store nobody can read into one the next run finishes.
    static constexpr char MigrationMarkerKeyBytes[] = { '\0', '\1', 'f', 'a', 's', 't', 'c', 'a', 'c',
                                                        'h',  'e',  'd', '.', 'm', 'i', 'g', '\0' };
    static constexpr std::string_view MigrationMarkerKey { MigrationMarkerKeyBytes, sizeof(MigrationMarkerKeyBytes) };

    /// Reserved tree key holding what the STORE must remember across a restart, whose value
    /// is `[u64 live generation][u64 CAS ceiling]`. On every store this build opens: stamped
    /// with the format marker, or written by the conversion in the same transaction.
    static constexpr char StoreStateKeyBytes[] = { '\0', '\1', 'f', 'a', 's', 't', 'c', 'a', 'c',
                                                   'h',  'e',  'd', '.', 's', 't', 'a', '\0' };
    static constexpr std::string_view StoreStateKey { StoreStateKeyBytes, sizeof(StoreStateKeyBytes) };

    /// How many CAS tokens one write of the `StoreStateKey` record reserves.
    ///
    /// Tokens are handed out below a durable ceiling, and a reopened store starts AT it, so
    /// a restart -- a crash included -- never repeats one. The size trades one extra flush per
    /// block against tokens skipped per restart, and neither end is close to mattering: 2^64
    /// tokens is 2^44 restarts.
    static constexpr CasToken CasReservation = CasToken { 1 } << 20U;

    /// The most records one `EvictStep` erases, and the most a write erases beyond what it
    /// itself added.
    ///
    /// Each eviction is its own commit, taken under whatever lock serialises this store
    /// (`ShardedStorage`'s per-shard mutex on both binaries -- on a node, the ONE mutex every
    /// cache verb on the reactor takes). So the slice is what bounds how long an eviction
    /// holds that lock. 64 is one batched flush (`FilePageStore`'s `BatchedFlushInterval`):
    /// a slice costs at most one data/list/meta sync beside its page writes, milliseconds on
    /// any disk, where the 4096 this started at was some sixty flushes and could hold the
    /// node's reactor for seconds. The background driver re-takes the lock per slice, so a
    /// large shrink converges at slices-per-second rather than by holding it.
    static constexpr std::size_t EvictSliceRecords = 64;

    struct Options
    {
        /// Backing file path.
        std::filesystem::path path;

        /// Cap on the store's ON-DISK FOOTPRINT -- pages in use times the page size, tree,
        /// values, free list and meta included, compressed values at their compressed
        /// size -- so a codec that halves the values doubles what the budget holds. 0
        /// disables eviction. Not a cap on the file's length; see `FootprintBytes`.
        std::size_t maxBytes { 0 };

        /// The most records one `EvictStep` erases, and a write beyond what it added;
        /// `EvictSliceRecords` unless a test needs a slice it can watch end. Zero is read as
        /// one, since a slice that may erase nothing would leave a shrunk store over its
        /// budget for good.
        std::size_t evictSliceRecords { EvictSliceRecords };

        /// Durability mode for the page store.
        CowTree::FilePageStore::Durability durability { CowTree::FilePageStore::Durability::Batched };

        /// Page size for newly created files. Ignored when the file
        /// already exists (its on-disk page size wins). When zero,
        /// CowTreeStorage::Open picks a power-of-two large enough to
        /// hold `maxValueBytes` plus per-entry / page-header overhead.
        std::size_t pageSize { 0 };

        /// Maximum size in bytes of a single cache value (excluding the
        /// 32-byte per-entry header CowTreeStorage adds for metadata).
        /// Set/Add/Replace/Append/Prepend that would exceed this limit
        /// return StorageErrorCode::ValueTooLarge. Default: 1 MiB,
        /// which fits typical sccache compile-cache values.
        std::size_t maxValueBytes { 1 * 1024 * 1024 };

        /// Codec applied to value bytes before they are written to disk.
        /// Reads always return plaintext (decompression happens on the
        /// on-disk-miss path only). Default: Zstd. A value is only stored
        /// compressed when it is at least `compressionMinBytes` and the
        /// compressed form is actually smaller (see the shrink-check in
        /// StoreEntry); otherwise it is stored verbatim under `Identity`.
        CompressionCodec compression { CompressionCodec::Zstd };

        /// Codec effort level for `compression` (higher = smaller/slower).
        /// Ignored by codecs without a level. Default: zstd level 3.
        int compressionLevel { 3 };

        /// Values smaller than this are never compressed (the CPU cost is not
        /// worth it and tiny values rarely shrink). Default: 256 bytes.
        std::size_t compressionMinBytes { 256 };

        /// The clock the caller's `now` and `expiry` instants are read from, sampled once
        /// beside `wallClock` when the store opens (see `WallClockOffset`). Borrowed for the
        /// call only. Never a `CachedClock`: a stale sample shifts every stored expiry.
        core::platform::IClock const* steadyClock { &core::platform::defaultSteadyClock() };

        /// The clock expiries are written on, because it is the one that survives a reboot.
        /// Borrowed for the call only.
        core::platform::WallClockRef wallClock { core::platform::defaultSystemWallClock() };
    };

    /// How far the wall clock stands ahead of the steady clock, in microseconds.
    ///
    /// A steady reading means nothing after a reboot, so a stored expiry is a wall-clock
    /// instant, and this is what turns one into the other (#1704). Sampled ONCE per open
    /// store rather than per record: within a session an expiry then round-trips exactly and
    /// stays immune to a stepped clock, which is what every caller of a steady clock expects.
    ///
    /// What a wrong wall clock costs, in both directions. The steady clock falling behind
    /// (a suspend, on Linux) or the wall clock stepping FORWARD after the sample ends a stored
    /// TTL early at the next start: a miss. A wall clock that reads EARLIER at this start than
    /// when the record was written extends it by the difference, and no field on disk could
    /// tell that apart from no time having passed.
    struct WallClockOffset
    {
        std::int64_t micros { 0 }; ///< Wall minus steady. 0 reads a stored count as a steady one.

        /// Sample both clocks in @p options.
        /// @param options Whose clocks to read.
        /// @return The offset between them now.
        [[nodiscard]] static WallClockOffset Sample(Options const& options) noexcept;

        /// @param when A steady-clock instant, or `max()` (never) / `min()` (never accessed).
        /// @return What to store for it: wall-clock microseconds, or the matching sentinel.
        [[nodiscard]] std::int64_t ToStored(core::platform::SteadyTimePoint when) const noexcept;

        /// @param stored A stored count. Off DISK, so any value at all.
        /// @return The steady instant it names, clamped to what the clock can represent.
        [[nodiscard]] core::platform::SteadyTimePoint FromStored(std::int64_t stored) const noexcept;
    };

    /// What a conversion did, so a caller can say it out loud.
    struct MigrationReport
    {
        /// The version the store carried on the way in.
        std::uint32_t fromVersion { 0 };

        /// The version it carries now — always `CurrentFormatVersion`.
        std::uint32_t toVersion { 0 };

        /// Leaf records rewritten BY THIS RUN. Zero when the store was already
        /// current, which `fromVersion == toVersion` is the reliable way to
        /// test: an empty store of the current version also converts nothing.
        /// A resumed run counts what it finished, not what the interrupted one
        /// had already done — nothing on disk records that total.
        std::uint64_t recordsConverted { 0 };

        /// True when this run picked up an interrupted conversion rather than
        /// starting one. Worth saying out loud: the operator ran the same
        /// command and got a different amount of work than they expected.
        bool resumed { false };
    };

    /// Why a conversion stopped, and whether it had begun rewriting the store when it did.
    ///
    /// An operator's exit code turns on `Transient()` (`CommandEnding`). A conversion that stopped
    /// part-way has left the store part-way, which `Open` refuses by name until a re-run finishes
    /// it; one whose store file could not be found or opened may find it at the next run. Every
    /// other refusal before rewriting is a DECISION about what it found -- a layout it cannot read,
    /// a conversion another build started, a store another process holds -- and running it again
    /// unchanged gets the same answer.
    struct MigrationFailure
    {
        StorageError error;       ///< Why it stopped.
        bool rewriting { false }; ///< Whether it had begun rewriting records: past the read-only validation pass.

        /// Whether a re-run may get past what stopped it.
        /// @return True when it stopped part-way, or on an I/O error before it began.
        [[nodiscard]] bool Transient() const noexcept
        {
            return rewriting || error.code == StorageErrorCode::IoError;
        }
    };

    /// Open or create the storage.
    ///
    /// The backing file is claimed exclusively for the life of the returned
    /// object, so a second process on one path is refused with
    /// StorageErrorCode::InUse rather than left to corrupt it.
    [[nodiscard]] static std::expected<std::unique_ptr<CowTreeStorage>, StorageError> Open(Options options);

    /// Convert the store at `options.path` to the record layout this build
    /// writes, in place.
    ///
    /// OFFLINE, and deliberately not something `Open` does for itself: the
    /// conversion rewrites every leaf record in the store, which on a cache
    /// worth migrating is long enough that a supervisor would time out the
    /// start it was hiding inside. An operator asks for it, once, and watches
    /// it finish.
    ///
    /// **Interruptible, not atomic** — and that is a decision rather than a
    /// shortcoming. Converting in one transaction would be atomic and would
    /// also inflate the file by one page per record per tree level, until churn
    /// migrates the live data back down: a CoW commit frees replaced pages only
    /// at the commit, and what it frees lies at the front of the file, where no
    /// tail truncation reaches it (see `MigrationChunkRecords`). So the work
    /// commits in slices, and each slice records how far it got in the same
    /// transaction as the records it converted.
    ///
    /// A run that is interrupted therefore leaves a store that is part-way, and
    /// says so: `Open` refuses it by name rather than mis-parsing it, and
    /// running the conversion again RESUMES from the last committed slice.
    /// Nothing is ever converted twice and nothing is skipped.
    ///
    /// Idempotent: a store already at `CurrentFormatVersion` is reported as
    /// such and not written to at all.
    ///
    /// @param options Storage options; `path` and `pageSize` are used.
    ///                Durability is chosen here rather than taken from the
    ///                caller — see the implementation.
    /// @return What was converted; otherwise why not, and whether it had begun rewriting:
    ///         `UnsupportedFormatVersion` when the store is NEWER than this build can read,
    ///         since there is no converting forwards from a layout nothing here knows;
    ///         `IoError` when the path names no store at all.
    [[nodiscard]] static std::expected<MigrationReport, MigrationFailure> Migrate(Options const& options);

    /// `Migrate` over an injected page store, so the conversion can be driven
    /// against a synthesised store of a known vintage rather than only against
    /// a file somebody still has.
    /// @param store Borrowed page store; must outlive the call.
    /// @param options Storage options; only the two clocks are used.
    /// @return As `Migrate`.
    [[nodiscard]] static std::expected<MigrationReport, MigrationFailure> MigrateStore(CowTree::IPageStore& store,
                                                                                       Options const& options);

    /// `MigrateStore` on the system's own clocks.
    /// @param store Borrowed page store; must outlive the call.
    /// @return As `Migrate`.
    [[nodiscard]] static std::expected<MigrationReport, MigrationFailure> MigrateStore(CowTree::IPageStore& store);

    /// Test seam: open over an injected page store (e.g. an InMemoryPageStore
    /// with fault injection) instead of a FilePageStore on disk. Used by the
    /// crash-consistency tests.
    /// @param options Storage options (path/durability ignored; the store is supplied).
    /// @param store   The page store to drive (ownership transferred).
    [[nodiscard]] static std::expected<std::unique_ptr<CowTreeStorage>, StorageError> OpenWithStore(
        Options options, std::unique_ptr<CowTree::IPageStore> store);

    /// Test seam: open over a BORROWED page store the caller owns and outlives
    /// this object — so a test can reopen a fresh CowTreeStorage over the same
    /// (in-memory) store to simulate a restart after an injected fault.
    /// @param options Storage options (path/durability ignored).
    /// @param store   Borrowed page store; must outlive the returned object.
    [[nodiscard]] static std::expected<std::unique_ptr<CowTreeStorage>, StorageError> OpenBorrowing(
        Options options, CowTree::IPageStore& store);

    CowTreeStorage(CowTreeStorage const&) = delete;
    CowTreeStorage(CowTreeStorage&&) = delete;
    CowTreeStorage& operator=(CowTreeStorage const&) = delete;
    CowTreeStorage& operator=(CowTreeStorage&&) = delete;
    ~CowTreeStorage() override;

    [[nodiscard]] std::expected<GetResult, StorageError> Get(std::string_view key,
                                                             core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<CasToken, StorageError> Set(std::string_view key,
                                                            std::vector<std::byte> value,
                                                            std::uint32_t flags,
                                                            core::platform::SteadyTimePoint expiry) override;

    [[nodiscard]] std::expected<CasToken, StorageError> Add(std::string_view key,
                                                            std::vector<std::byte> value,
                                                            std::uint32_t flags,
                                                            core::platform::SteadyTimePoint expiry,
                                                            core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<CasToken, StorageError> Replace(std::string_view key,
                                                                std::vector<std::byte> value,
                                                                std::uint32_t flags,
                                                                core::platform::SteadyTimePoint expiry,
                                                                core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<CasToken, StorageError> Append(std::string_view key,
                                                               std::span<std::byte const> suffix,
                                                               CasToken expected,
                                                               core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<CasToken, StorageError> Prepend(std::string_view key,
                                                                std::span<std::byte const> prefix,
                                                                CasToken expected,
                                                                core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<CasToken, StorageError> CompareAndSwap(std::string_view key,
                                                                       CasToken expected,
                                                                       std::vector<std::byte> value,
                                                                       std::uint32_t flags,
                                                                       core::platform::SteadyTimePoint expiry,
                                                                       core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<IStorage::IncrResult, StorageError> IncrementOrInitialize(
        std::string_view key, std::uint64_t magnitude, bool decrement, core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<void, StorageError> Delete(std::string_view key,
                                                           core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<CasToken, StorageError> Touch(std::string_view key,
                                                              core::platform::SteadyTimePoint newExpiry,
                                                              core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<GetResult, StorageError> Peek(std::string_view key,
                                                              core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<CasToken, StorageError> MarkStale(std::string_view key,
                                                                  std::optional<core::platform::SteadyTimePoint> newExpiry,
                                                                  core::platform::SteadyTimePoint now) override;

    // Explicit compound-op overrides (rather than the IStorage defaults) so
    // the get-and-touch / compare-and-delete behaviour of the persistent
    // tier is spelled out and directly unit-tested. The single-critical-
    // section guarantee is provided by the enclosing ShardedStorage's
    // per-shard lock (this tier is never the lock owner); on the unwrapped
    // single-threaded reactor there is no concurrent writer to exclude.
    [[nodiscard]] std::expected<GetResult, StorageError> GetAndTouch(std::string_view key,
                                                                     core::platform::SteadyTimePoint newExpiry,
                                                                     core::platform::SteadyTimePoint now) override;

    [[nodiscard]] std::expected<void, StorageError> CompareAndDelete(std::string_view key,
                                                                     CasToken expected,
                                                                     core::platform::SteadyTimePoint now) override;

    void FlushWithGeneration(core::platform::SteadyTimePoint effectiveAt) override;
    PurgeOutcome PurgeExpired(core::platform::SteadyTimePoint now, PurgeBudget budget) override;

    /// Report this tier's reclaims — TTLs found lapsed during a sweep, and the
    /// LRU tail dropped to stay under the on-disk budget — to `log`.
    ///
    /// This is the authoritative tier of a `LayeredStorage`, so it is the one
    /// that gets the log: when it drops a key, the key is gone.
    /// @param log Sink for reclaimed keys, or nullptr to stop reporting.
    void SetReclaimLog(IReclaimLog* log) override;

    [[nodiscard]] StorageStats Snapshot() const noexcept override;

    /// This tier's statistics, reported as the DISK tier.
    ///
    /// Overridden rather than left to the default, which describes a backend that
    /// is one in-memory tier. A CoW tree that reported itself as memory would put a
    /// node's whole on-disk cache under the label an operator reads as RAM.
    /// @return One entry, at `StorageTier::Disk`.
    [[nodiscard]] TieredStorageStats SnapshotTiers() const noexcept override;

    /// Reconfigure the byte budget at runtime. Evicts until the store fits, however many
    /// records that takes -- the daemon's reload contract, kept as it was. A live resize
    /// that must not hold the store's lock for a whole drain is `ResizeTier`.
    void Resize(std::size_t newMaxBytes) override;

    /// Adopt a new page-footprint budget for the disk tier, evicting nothing.
    ///
    /// The budget is the in-memory `Options::maxBytes` and nothing on disk: the meta records
    /// no budget, so changing it is no format change and a restart reads `--cache-disk`
    /// again. Nothing is evicted here, so the caller holds the store's lock for an
    /// assignment: the excess goes on `EvictStep`, slice by slice, cold entries first and
    /// then the mirror's tail (the order of every eviction here), each walk gathered before
    /// any erase so no walk overlaps a commit. Until then the store serves over its budget,
    /// which is the state `Open` already leaves a store reopened over its budget in.
    /// @param tier Which tier's budget to change; only `StorageTier::Disk` is this store.
    /// @param newMaxBytes The new footprint budget; zero disables eviction, as at `Open`.
    /// @return Footprint bytes above the new budget, or nullopt for any tier but the disk tier.
    std::optional<std::size_t> ResizeTier(StorageTier tier, std::size_t newMaxBytes) override;

    /// Evict one slice (`evictSliceRecords`) toward the budget, if the store is over it.
    /// @return What the slice erased and the footprint bytes still above the budget.
    EvictStepOutcome EvictStep() override;

    /// Whether the backing file is held under an exclusive inter-process claim.
    ///
    /// `std::nullopt` when this storage was opened over a caller-supplied page
    /// store, which need not be a file at all — absent is not zero, and a test
    /// driving an `InMemoryPageStore` has no claim to report rather than a
    /// missing one. Deliberately NOT on `IStorage`: it is a `FilePageStore`
    /// fact, and putting it on the interface would oblige every decorator
    /// (`LayeredStorage`, `ShardedStorage`, `TracingStorage`, ...) to forward
    /// it, which is how a decorator quietly answers for a tier it is not.
    /// @return The claim's state, or nullopt when there is no file behind this.
    [[nodiscard]] std::optional<CowTree::FilePageStore::LockState> StoreLockState() const noexcept;

  private:
    /// What the `StoreStateKey` record holds.
    struct StoreState
    {
        std::uint64_t generation { 1 }; ///< The live generation; a flush raises it.
        CasToken casCeiling { 1 };      ///< No CAS token at or above this has been handed out.
    };

    /// Write @p state into @p txn. The caller commits.
    /// @param txn   An open write transaction.
    /// @param state What to record.
    /// @return Empty on success.
    [[nodiscard]] static std::expected<void, StorageError> WriteStoreState(CowTree::WriteTxn& txn, StoreState const& state);

    /// Take the live generation and the next CAS token from the store's own record.
    /// @return Empty on success; Corrupt when the record is absent or too short, since every
    ///         store of this version carries one.
    [[nodiscard]] std::expected<void, StorageError> LoadStoreState();

    /// Add the state record to @p txn when what is durable no longer covers this session: a
    /// flush raised the generation, or the token just taken passed the reserved ceiling.
    ///
    /// In the SAME transaction as the record that needs it, so no crash can keep an entry and
    /// lose the reservation its token came from.
    /// @param txn An open write transaction.
    /// @return The state staged, nullopt when nothing needed writing.
    [[nodiscard]] std::expected<std::optional<StoreState>, StorageError> StageStoreState(CowTree::WriteTxn& txn) const;

    /// Make a staged state durable, after its transaction committed.
    ///
    /// Flushed rather than left to the group-commit window: a token a client already holds and
    /// a flush an operator was told about are promises a crash must not take back. A flush that
    /// fails leaves `_durableState` as it was; on a file it has also stopped the store until it is
    /// reopened (#1633), so what the next write stages again is a commit the disk refused.
    /// @param staged What `StageStoreState` returned.
    void ConfirmStoreState(std::optional<StoreState> const& staged);

    /// Commit the state record on its own, when no write is there to carry it. Best effort,
    /// for the reason `ConfirmStoreState` gives.
    void PersistStoreState();

    /// `MigrateStore`'s conversion, which says where it stopped.
    /// @param store Borrowed page store; must outlive the call.
    /// @param offset Turns the older layouts' steady timestamps into wall-clock ones.
    /// @param rewriting Set true at the one point the conversion leaves its read-only passes and
    ///        begins rewriting records; read by the caller only when this fails.
    /// @return As `MigrateStore`, with the error alone.
    [[nodiscard]] static std::expected<MigrationReport, StorageError> ConvertStore(CowTree::IPageStore& store,
                                                                                   WallClockOffset offset,
                                                                                   bool& rewriting);

    explicit CowTreeStorage(Options options) noexcept;

    /// Build the tree over `_store`, replay, and set stats. Shared by the
    /// owning and borrowing Open paths.
    [[nodiscard]] std::expected<void, StorageError> Initialize();

    /// Validate (or, for a fresh store, stamp) the on-disk record-format
    /// version. A store carrying a marker for a different version — or an
    /// older, pre-marker store that already holds data — is rejected with
    /// StorageErrorCode::UnsupportedFormatVersion so its records are never
    /// mis-parsed under the current layout. An empty store is stamped with
    /// `CurrentFormatVersion`.
    ///
    /// The refusal is NOT `Corrupt`: the store is intact, and telling an
    /// operator otherwise is what makes them delete a cache they could have
    /// kept. A marker too short to hold a version is the one case that really
    /// is damage, and that one keeps `Corrupt`.
    /// @return Empty on success; UnsupportedFormatVersion on a version
    ///         mismatch or a pre-marker store; Corrupt on a damaged marker.
    [[nodiscard]] std::expected<void, StorageError> EnsureFormatVersion();

    /// Result of a tree lookup with the encoded entry materialised.
    struct LoadedEntry
    {
        CacheEntry entry;
    };

    /// Load and decode an entry by key (no LRU side-effect).
    [[nodiscard]] std::expected<std::optional<LoadedEntry>, StorageError> LoadEntry(std::string_view key) const;

    /// Load only an entry's METADATA by key -- everything `ParseRecord` decodes
    /// except the value.
    ///
    /// `LoadEntry` continues past this point to walk any overflow chain and
    /// decompress the stored bytes. A caller that reads only `expiry` or
    /// `generation` therefore pays a full inflate of a value it discards, which
    /// on a compressed store is the dominant cost of a sweep and is what made an
    /// idle daemon spend most of a core (#944). `ReadStoredRef` stops in the same
    /// place for the same reason.
    ///
    /// @param key Entry key.
    /// @return The decoded metadata, `nullopt` when the key is absent.
    [[nodiscard]] std::expected<std::optional<CacheEntry>, StorageError> LoadEntryMetadata(std::string_view key) const;

    /// Persist the entry to the tree.
    [[nodiscard]] std::expected<void, StorageError> StoreEntry(std::string_view key, CacheEntry const& entry);

    /// Erase the entry from the tree.
    [[nodiscard]] std::expected<void, StorageError> EraseEntry(std::string_view key);

    /// Reclaim a record a write path has just found dead, and report it.
    ///
    /// The disk tier's answer to what `InMemoryLruStorage::FindAlive` does for
    /// the in-memory one. Every write verb here loads the record, finds its TTL
    /// lapsed or its generation stale, and reports a miss -- and used to leave
    /// the record exactly where it was. Two things followed, and both were
    /// visible to a client: the dead bytes stayed on disk until a sweep or a
    /// `DELETE` reached them, and the same client sequence produced a different
    /// event stream depending on `--storage`, because the in-memory tier
    /// reclaims and reports from every lookup.
    ///
    /// Only a write path may call this. A read (`Get`, `Peek`) may hold nothing
    /// but a shared lock, and opening a write transaction there would break
    /// CowTree's single-writer contract -- which is why those two still leave a
    /// dead record for the sweep, and why the asymmetry is now one of timing
    /// rather than of whether it happens at all.
    ///
    /// A stale generation is reclaimed silently: FLUSHDB fired its own event,
    /// and naming the key `expired` on top of that reports a TTL that never
    /// passed.
    /// @param key   The record's key. Must not alias the LRU node's own string.
    /// @param entry The record as loaded, already known to be dead.
    /// @param now   Current clock value; decides lapsed from merely flushed.
    void ReclaimDeadRecord(std::string_view key, CacheEntry const& entry, core::platform::SteadyTimePoint now);

    /// Decide a write path's existence check, reclaiming whatever it finds dead.
    ///
    /// The one spelling of "is there a record here I may act on?" for every
    /// verb that loads before it writes, so the reclaim above cannot be
    /// remembered at four sites and forgotten at a fifth. `Add` asks the same
    /// question and acts on the opposite answer.
    /// Returns the record itself rather than a yes/no, so a caller reaches it
    /// without a second `*loaded` dereference the guard no longer covers --
    /// which is both what the caller wanted and what keeps
    /// `bugprone-unchecked-optional-access` satisfied that the optional was
    /// checked.
    /// @param key    The record's key.
    /// @param loaded What `LoadEntry` returned for it; borrowed, and the
    ///        returned pointer names storage inside it.
    /// @param now    Current clock value.
    /// @return The record this verb may operate on, or nullptr when there is
    ///         none -- absent, TTL lapsed, or voided by a flush. In the latter
    ///         two a dead record has already been erased, and reported when its
    ///         TTL was what killed it.
    [[nodiscard]] CacheEntry* AcceptLiveRecord(std::string_view key,
                                               std::optional<LoadedEntry>& loaded,
                                               core::platform::SteadyTimePoint now);

    /// Apply a metadata-only mutation (TTL / stale / lastAccess) to the stored
    /// record for `key`, rewriting ONLY the leaf record and REUSING any existing
    /// overflow chain in place — no chain materialisation and no chain rewrite,
    /// so a touch of a large value is O(record), not O(value). CAS is bumped.
    /// @param key    Entry key.
    /// @param now    Current clock value (drives the existence/expiry check).
    /// @param mutate Callback adjusting the parsed entry's metadata in place.
    /// @return The new CAS token, or KeyNotFound if absent/expired/flushed.
    [[nodiscard]] std::expected<CasToken, StorageError> UpdateRecordMetadata(std::string_view key,
                                                                             core::platform::SteadyTimePoint now,
                                                                             std::function<void(CacheEntry&)> const& mutate);

    /// A leaf record parsed into its header plus either inline value bounds or
    /// an overflow descriptor (the value itself is materialised separately).
    struct ParsedRecord
    {
        CacheEntry entry;                                      ///< All fields except `value`.
        bool overflow { false };                               ///< True when the value is out-of-line.
        CompressionCodec codec { CompressionCodec::Identity }; ///< Codec of the stored bytes.
        std::uint64_t originalLen { 0 };                       ///< Pre-compression value length.
        std::uint32_t inlineLen { 0 };                         ///< Inline STORED (on-disk) length.
        std::size_t inlineOffset { 0 };                        ///< Offset of the inline stored bytes in `raw`.
        std::uint64_t totalLen { 0 };                          ///< Overflow STORED (on-disk) length.
        CowTree::PageId root { CowTree::PageId::None() };      ///< Overflow chain head.
    };

    /// A lightweight reference to a stored value's out-of-line backing, used to
    /// reclaim the old chain after an overwrite/erase.
    struct StoredRef
    {
        bool overflow { false };
        CowTree::PageId root { CowTree::PageId::None() };
        /// Uncompressed value length of the record. Carried so an erase can decrement
        /// the store's byte total without a second read (#1006).
        std::uint64_t originalLen { 0 };
    };

    /// One validated overflow page: a copy of its bytes (the store's read
    /// buffer is reused on the next Read), the `next` link, and the chunk
    /// length. Returned only after the per-page CRC and bounds have passed.
    struct OverflowPage
    {
        std::vector<std::byte> bytes;
        std::uint64_t next { 0 };
        std::uint32_t chunkLen { 0 };
    };

    /// Read overflow page `id`, copy it out, and validate its header bounds and
    /// chunk CRC. Returns Corrupt if the page is malformed. Both the read path
    /// and the reclaim path go through this so neither ever trusts a `next`
    /// link from an unverified page.
    [[nodiscard]] std::expected<OverflowPage, StorageError> ReadOverflowPage(CowTree::PageId id) const;

    /// Encode an entry whose value is stored inline in the leaf.
    /// @param entry      Entry metadata (value bytes are ignored; `stored` wins).
    /// @param codec      Codec the `stored` bytes were produced with.
    /// @param stored     The bytes to write inline (possibly compressed).
    /// @param originalLen Pre-compression length of the value.
    /// @param offset     What turns the entry's instants into stored ones.
    [[nodiscard]] static std::vector<std::byte> EncodeInline(CacheEntry const& entry,
                                                             CompressionCodec codec,
                                                             std::span<std::byte const> stored,
                                                             std::uint64_t originalLen,
                                                             WallClockOffset offset);

    /// Encode an entry whose value lives in an overflow chain; the leaf holds
    /// only the descriptor (codec + stored/original length + chain head).
    /// @param entry      Entry metadata (value bytes are ignored).
    /// @param codec      Codec the chain's bytes were produced with.
    /// @param root       Overflow chain head.
    /// @param storedLen  On-disk (compressed) byte count of the chain.
    /// @param originalLen Pre-compression length of the value.
    /// @param offset     What turns the entry's instants into stored ones.
    [[nodiscard]] static std::vector<std::byte> EncodeOverflowDescriptor(CacheEntry const& entry,
                                                                         CompressionCodec codec,
                                                                         CowTree::PageId root,
                                                                         std::uint64_t storedLen,
                                                                         std::uint64_t originalLen,
                                                                         WallClockOffset offset);

    /// Parse a leaf record's header (everything but the materialised value)
    /// under the layout this build writes. The serving path calls this
    /// directly rather than through `RecordFormats()`, because a store that
    /// carries any other version never opens (see `EnsureFormatVersion`) and a
    /// per-read table lookup would buy nothing.
    /// @param raw    The encoded leaf record.
    /// @param offset What turns its stored instants back into steady ones.
    /// @return The parsed record, or Corrupt when it does not decode.
    [[nodiscard]] static std::expected<ParsedRecord, StorageError> ParseRecord(CowTree::BytesView raw,
                                                                               WallClockOffset offset);

    /// Parse a leaf record written under format v4: this build's layout byte for byte, with
    /// timestamps that are the writing machine's STEADY clock.
    ///
    /// Read as this machine's steady clock, which is what a v4 build did with them. Whether the
    /// machine has rebooted since is recorded nowhere, so a TTL a reboot already extended stays
    /// extended through the conversion; one written since the last boot comes out right.
    /// @param raw The encoded leaf record.
    /// @return The parsed record, or Corrupt when it does not decode.
    [[nodiscard]] static std::expected<ParsedRecord, StorageError> ParseRecordV4(CowTree::BytesView raw);

    /// Parse a leaf record written under format v3 — the layout before the
    /// per-entry compression codec and original-length fields existed.
    ///
    /// It fills `codec = Identity` and `originalLen` from the stored length,
    /// which is what makes the conversion format-agnostic: whatever reads an
    /// old record hands back the same `ParsedRecord` the current encoders
    /// consume, so `Migrate` never learns which version it is converting from.
    /// @param raw The encoded leaf record.
    /// @return The parsed record, or Corrupt when it does not decode.
    [[nodiscard]] static std::expected<ParsedRecord, StorageError> ParseRecordV3(CowTree::BytesView raw);

    /// A reader for one historical on-disk record layout.
    using RecordParser = std::expected<ParsedRecord, StorageError> (*)(CowTree::BytesView raw);

    /// One layout this build can still READ.
    struct RecordFormat
    {
        std::uint32_t version;
        RecordParser parse;
    };

    /// Every OLDER layout this build can convert from, oldest first, ending at
    /// the one before the layout it writes -- which `ParseRecord` reads.
    ///
    /// This table IS the migration policy: a format is convertible exactly
    /// when its reader is still here, so bumping `CurrentFormatVersion`
    /// without adding a row is the decision to throw every existing store
    /// away — and a decision that has to be made by deleting a line is one
    /// somebody makes on purpose. `Migrate` walks it and needs no per-version
    /// code of its own.
    /// @return A view of the static table; never empty.
    [[nodiscard]] static std::span<RecordFormat const> RecordFormats() noexcept;

    /// Does this build still carry a reader for `version`?
    ///
    /// What a refusal's advice turns on: a store older than every remaining
    /// reader cannot be converted, and telling its operator to run the
    /// conversion sends them to a command that refuses them in the same words.
    /// @param version An on-disk format version.
    /// @return True when it is the current version or `RecordFormats()` has a row for it.
    [[nodiscard]] static bool CanRead(std::uint32_t version) noexcept;

    /// Re-encode a parsed record under the current layout.
    ///
    /// An overflow record keeps its chain: only the leaf descriptor is
    /// rewritten, so converting a store never rewrites a value page and never
    /// needs room for a second copy of the data.
    /// @param parsed The record, as some version's reader returned it.
    /// @param raw    The bytes it was parsed from (the inline value lives there).
    /// @param offset What turns the record's instants into stored ones.
    /// @return The record under `CurrentFormatVersion`.
    [[nodiscard]] static std::vector<std::byte> ReEncodeRecord(ParsedRecord const& parsed,
                                                               CowTree::BytesView raw,
                                                               WallClockOffset offset);

    /// Write `value` as a chain of overflow pages; returns the chain head.
    [[nodiscard]] std::expected<CowTree::PageId, StorageError> WriteOverflowChain(std::span<std::byte const> value);

    /// Read back an overflow chain into a contiguous buffer (verifying CRCs).
    [[nodiscard]] std::expected<std::vector<std::byte>, StorageError> ReadOverflowChain(CowTree::PageId root,
                                                                                        std::uint64_t totalLen) const;

    /// Free every page of an overflow chain (best effort; in-memory free list).
    ///
    /// `noexcept`, and an exhausted allocator is one more way for it to stop early. Every
    /// caller runs it AFTER the commit that unreferenced the chain, so a throw out of here
    /// skipped the caller's own bookkeeping for a change the tree had already made -- an
    /// evicted key kept its mirror node, and every later eviction picked it again (#1749).
    /// @param root The chain head.
    void FreeChain(CowTree::PageId root) noexcept;

    /// Read just the stored descriptor for `key` (no value materialisation), so
    /// an overwrite/erase can reclaim a pre-existing overflow chain.
    [[nodiscard]] std::expected<std::optional<StoredRef>, StorageError> ReadStoredRef(std::string_view key) const;

    /// Value-size boundary at/below which a value is stored inline in the leaf.
    [[nodiscard]] std::size_t InlineValueLimit() const noexcept;

    /// Why `TouchOrInsert` is being called, which decides how the LRU
    /// mirror's `fetched` bit is set.
    enum class AccessKind : std::uint8_t
    {
        Write,    ///< Value-rewriting mutation: the entry counts as unread.
        Read,     ///< Client read (`Get`): record that a client has read it.
        Preserve, ///< TTL-only change (`Touch`/`MarkStale`): keep `fetched` as-is.
    };

    /// Promote the key to the front of the LRU (or insert it).
    /// @param key       Entry key.
    /// @param valueSize New byte size to account for the entry.
    /// @param access    `AccessKind::Read` sets the `fetched` bit so the LRU
    ///                  mirror records a client access; `AccessKind::Write`
    ///                  (the default) clears it, since a value-rewriting
    ///                  mutation produces an entry nobody has read yet.
    void TouchOrInsert(std::string_view key, std::size_t valueSize, AccessKind access = AccessKind::Write);

    /// Hand the current byte totals to the tree, which writes them at the next commit.
    void PublishByteTotals() noexcept;

    /// Drop the entry from the LRU mirror.
    void EraseFromLru(std::string_view key);

    /// What one mirror entry with a key of @p keyLength bytes costs in resident memory.
    ///
    /// An estimate, and deliberately a documented one rather than a measured figure
    /// nobody can obtain: the allocator's own per-block overhead is not visible from
    /// here, so this counts the parts that ARE knowable and names them.
    ///
    /// Per entry the mirror holds one `std::list` node -- the `LruNode` plus two link
    /// pointers -- and one `unordered_map` node, which is a second copy of the key,
    /// the iterator, a next pointer and the cached hash; plus roughly one bucket slot,
    /// since the default maximum load factor is 1.
    ///
    /// The key is counted TWICE on purpose, because it is stored twice: once in the
    /// `LruNode` and once as the map's own key. That is a real cost and a large part
    /// of this number -- and it is removable independently of measuring it, which is
    /// a reason to measure it first.
    ///
    /// @param keyLength Length of the key in bytes.
    /// @return Estimated resident bytes for one entry.
    [[nodiscard]] static constexpr std::size_t IndexBytesFor(std::size_t keyLength) noexcept
    {
        // The list node's two links, then the map node's next pointer, cached hash and
        // stored iterator, then one bucket slot -- and the map's own copy of the key,
        // which is a whole `std::string` object and not merely its characters. Leaving
        // that header out undercounted every entry by ~32 bytes, in the direction that
        // understates the cost this figure exists to expose.
        constexpr std::size_t Overheads =
            (2 * sizeof(void*)) + sizeof(void*) + sizeof(std::size_t) + sizeof(void*) + sizeof(void*) + sizeof(std::string);
        return sizeof(LruNode) + Overheads + (2 * keyLength);
    }

    /// The store's on-disk footprint: `PagesInUse()` times the page size.
    ///
    /// **The bound `maxBytes` is enforced against, and what `bytesUsed` reports.** It
    /// counts what the store OCCUPIES -- compressed values at their stored size, every
    /// tree page, the free list's own pages and the two meta slots -- and excludes the
    /// free pages inside the file, which a write can reuse. Freeing a page lowers it at
    /// once, so an eviction loop against it terminates.
    ///
    /// Not the file's length, deliberately: a free page in the middle of the file cannot
    /// be cut, so a budget on the length would evict entries without shrinking anything
    /// and could empty the cache. The page store holds the length to this figure instead
    /// (`FilePageStore::PagesInUse` states the relation): the file is never shorter, and
    /// longer only by free pages that a later flush or later churn removes.
    [[nodiscard]] std::uint64_t FootprintBytes() const noexcept;

    /// Evict, cold entries first, until `FootprintBytes() <= maxBytes` (best effort).
    ///
    /// An entry's cost is the pages it frees, which for an inline value is nothing until
    /// its leaf empties -- leaves are freed when empty and never merged -- so a store of
    /// small values may evict several entries to free one page.
    ///
    /// Run after every write and by `Resize`, never by `Open`: a store opened over its
    /// budget -- one written under the old denomination, or one whose budget an operator
    /// lowered -- comes down to it at its first write, rather than holding startup for a
    /// drain that may be most of the store.
    ///
    /// Bounded by @p maxRecords erase ATTEMPTS, failed ones included, because what the
    /// bound limits is commits held under the caller's lock.
    /// @param maxRecords The most entries to try to erase; `UnboundedEviction` for `Resize`.
    /// @param ceiling The footprint to come down to: the budget, or for a write the larger
    ///        of the budget and the footprint before the write (see `EvictAfterWrite`).
    /// @return Entries erased.
    std::size_t EvictToFit(std::size_t maxRecords, std::uint64_t ceiling);

    /// The eviction a write runs after it lands.
    ///
    /// Two parts, and only the first is unbounded. What THIS write added is taken back in
    /// full, down to the larger of the budget and the footprint the store had before it --
    /// so a write never grows an excess, which is what keeps a store with no background
    /// driver (the daemon's) at its budget, exactly as before live resizing existed. Then at
    /// most one slice of any excess that was already there: a store shrunk live, or reopened
    /// over its budget, is drained by the background driver, never by a client's write.
    /// @param footprintBefore `FootprintBytes()` before the write.
    void EvictAfterWrite(std::uint64_t footprintBefore);

    /// `EvictToFit`'s bound for the one caller that drains to the end: `Resize`.
    static constexpr std::size_t UnboundedEviction = std::numeric_limits<std::size_t>::max();

    /// The configured slice, never zero.
    /// @return `Options::evictSliceRecords`, or one where that is zero.
    [[nodiscard]] std::size_t SliceRecords() const noexcept;

    /// How far the footprint sits above the budget.
    /// @return `FootprintBytes() - maxBytes` when over a non-zero budget; 0 otherwise.
    [[nodiscard]] std::size_t ExcessBytes() const noexcept;

    /// Erase one bounded slice of entries the mirror does not hold, and report whether
    /// anything went.
    ///
    /// `_lru` is populated by `TouchOrInsert` alone, which no `Open` path calls, so a
    /// reopened store's mirror holds exactly what this session has touched. Everything
    /// else is COLD, and cold is not a tie-break: an entry absent from the mirror has
    /// not been read or written since startup, so it is strictly less recently used
    /// than anything in `_lru`. Evicting it first is the LRU answer, not a compromise
    /// forced by the mirror's reach.
    ///
    /// One forward pass suffices and the walk never restarts. A cold entry cannot be
    /// created -- every store goes through `TouchOrInsert`, so anything written after
    /// startup is mirrored by construction -- which makes the cold set monotonically
    /// shrinking and `_coldExhausted` permanent for the session. Which is why the cursor
    /// and the flag follow what the slice ERASED, not what it walked: a victim walked
    /// past and left standing is never walked again.
    ///
    /// @param budget Erase attempts this call may still make; decremented by every attempt.
    /// @param ceiling The footprint to come down to.
    /// @param erased Incremented by every entry erased.
    /// @return true when at least one entry was erased.
    bool EvictColdSlice(std::size_t& budget, std::uint64_t ceiling, std::size_t& erased);

    /// How many keys one refill walk collects before it stops.
    ///
    /// Bounded for the reason the migration slices are: the walk pins a read snapshot
    /// and must not overlap a commit, so the keys are gathered first and erased after
    /// the walk has ended.
    static constexpr std::size_t ColdVictimSliceKeys = 256;

    /// Where reclaims are reported, or nullptr when nobody routed a log here.
    IReclaimLog* _reclaim { nullptr };

    Options _options;
    /// Holds the page store when this object owns it (FilePageStore in
    /// production, or an injected store); null when the store is borrowed.
    std::unique_ptr<CowTree::IPageStore> _ownedStore;
    /// The active page store — points at `_ownedStore` or a borrowed store.
    CowTree::IPageStore* _store { nullptr };
    std::unique_ptr<CowTree::CowTree> _tree;

    /// What the `FilePageStore` reported about its claim, recorded by `Open`
    /// alone. Empty on the borrowing and injected-store paths, where there is
    /// no file and so nothing to have claimed.
    std::optional<CowTree::FilePageStore::LockState> _storeLockState;

    struct LruNode
    {
        std::string key;
        std::size_t bytes { 0 };
        /// True once a client has read this key since it was last written.
        /// In-memory only (not persisted): drives the evicted_unfetched /
        /// expired_unfetched counters and resets on restart along with the
        /// rest of the LRU mirror.
        bool fetched { false };
        /// The tier's live generation when this node was stamped. Lets the
        /// eviction path tell "memory pressure took a live key" from "a flush
        /// already made this invisible and eviction is just the bookkeeping",
        /// without a disk read to fetch the stored entry's own generation.
        std::uint64_t generation { 0 };
    };
    using LruList = std::list<LruNode>;
    using Iterator = LruList::iterator;

    /// Drop the mirror node `it` names: byte accounting, index, list.
    ///
    /// The single erase point for the mirror, which `_sweepCursor` requires:
    /// it is the one iterator that outlives the call which produced it, so a
    /// second place that erased a node would be a second place that could
    /// leave the cursor dangling -- and the one to forget the fix-up would be
    /// whichever is written next.
    ///
    /// **`it` may be stored INSIDE `_index`**: `EraseFromLru` hands over the map's own
    /// value. So the index entry is erased LAST, through a map iterator found first, and
    /// nothing reads `it` after that -- the erase that drops the map node is the one that
    /// ends the reference.
    /// @param it Mirror node to drop. Must be dereferenceable.
    void EraseNode(Iterator const& it);

    LruList _lru;

    /// Where the next bounded `PurgeExpired` resumes. See the identically
    /// named member on `InMemoryLruStorage` for why a sweep needs one; this
    /// tier additionally pays a disk read per entry examined, so the budget
    /// that cursor serves matters more here, not less.
    ///
    /// Declared after `_lru` so the default member initialiser below reads an
    /// already-constructed list.
    Iterator _sweepCursor { _lru.end() };

    std::unordered_map<std::string, Iterator, TransparentStringHash, std::equal_to<>> _index;

    /// What the mirror above costs in RAM, accumulated as it changes.
    ///
    /// This tier's budget is bytes on a FILESYSTEM, and `StorageTierTraits` says so
    /// -- but the mirror is resident memory that grows with the object count, and
    /// until #175 nothing named it at all. A machine could hold a gigabyte of index
    /// for a disk cache it had been told was costing it no RAM, and the only symptom
    /// was a scheduler's memory ceiling binding for a reason nothing could attribute.
    ///
    /// Accumulated rather than derived from `itemCount` times a constant, because the
    /// keys are not uniform: a compile cache's are same-length hashes and the
    /// daemon's are whatever a client sent, so one average would be right for one
    /// caller and wrong for the other. It is still an ESTIMATE -- allocator overhead
    /// is not knowable from here -- and `IndexBytesFor` says which parts are counted.
    std::size_t _indexBytes { 0 };

    std::size_t _bytesUsed { 0 };

    /// What the STORE holds, as opposed to `_bytesUsed`, which is what this session
    /// has TOUCHED.
    ///
    /// The distinction is the whole of #1006 and is easy to miss: `TouchOrInsert` adds
    /// for any key not in the mirror, including one already on disk, so `_bytesUsed`
    /// rebuilds itself from reads after a restart and cannot be seeded from a durable
    /// total without double-counting -- measured, and pinned by
    /// "A reopened store's bytesUsed counts what this session TOUCHED".
    ///
    /// These two are maintained ONLY in `StoreEntry` and `EraseEntry`, which every
    /// mutation funnels through, so no call site can forget them. Seeded at `Open`
    /// from the meta and pushed back to the tree whenever they change.
    ///
    /// `_storeBytes` is the LOGICAL value total the meta records, and it bounds nothing
    /// any more: the budget is the footprint (`FootprintBytes`). It is kept true because
    /// the meta carries it; `_storeKeyBytes` still feeds `indexBytesAtCapacity`.
    std::uint64_t _storeBytes { 0 };
    std::uint64_t _storeKeyBytes { 0 };
    /// How far the cold-victim walk has read, empty until it has read anything. In
    /// memory only: a session that restarts re-derives it, and the walk it drives is
    /// the thing that makes a restart correct in the first place.
    std::vector<std::byte> _coldCursor;
    /// Set once the forward pass has reached the end of the tree. Permanent for the
    /// session -- see `EvictColdSlice` for why the cold set cannot grow.
    bool _coldExhausted { false };
    /// Sampled at `Initialize`, constant for the session.
    WallClockOffset _wallOffset;
    /// What the store is KNOWN to hold in its state record. `_liveGeneration` and `_nextCas`
    /// run ahead of it, and `StageStoreState` closes the gap.
    StoreState _durableState;
    std::uint64_t _liveGeneration { 1 };
    core::platform::SteadyTimePoint _flushEffectiveAt { core::platform::SteadyTimePoint::min() };
    CasToken _nextCas { 1 };
    mutable StorageStats _stats;
};

/// One line telling an operator what a conversion did to one store.
///
/// Both binaries that expose the conversion print the same sentence, so it is
/// written once. Two copies of an operator-facing string diverge the first time
/// either is improved, and an operator running `pace-node
/// --migrate-cache` after `pace-kv --migrate-storage` should not have to work
/// out whether two differently-worded lines mean the same thing.
///
/// Takes the whole outcome rather than a report, because the failure line is
/// half of what has to be said and the callers differ only in which stream they
/// send it to.
/// @param path    The store the conversion acted on.
/// @param outcome What `CowTreeStorage::Migrate` returned for it.
/// @return The line, without a trailing newline and without a program prefix.
[[nodiscard]] std::string DescribeMigration(
    std::filesystem::path const& path,
    std::expected<CowTreeStorage::MigrationReport, CowTreeStorage::MigrationFailure> const& outcome);

} // namespace Pace
