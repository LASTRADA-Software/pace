// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <iterator>
#include <memory>
#include <ranges>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include <CowTree/FilePageStore.hpp>
#include <CowTree/Meta.hpp>

#if defined(_WIN32)
    #include <windows.h>
#else
    #include <sys/file.h>
    #include <sys/stat.h>
    #include <sys/types.h>

    #include <fcntl.h>
    #include <unistd.h>
#endif

namespace CowTree
{

namespace
{

    /// True iff the page size is one we will accept.
    [[nodiscard]] bool IsValidPageSize(std::size_t size) noexcept
    {
        return size >= MinPageSize && size <= MaxPageSize && (size & (size - 1)) == 0;
    }

    /// One system error, and what it means for the exclusive claim.
    struct LockErrorRow
    {
        int systemError;
        FilePageStore::LockFailure failure;
    };

#if defined(_WIN32)
    /// `CreateFileW` refuses a second writer because of the share mode the
    /// first one passed; both spellings of that refusal reach us here.
    constexpr std::array LockErrorRows {
        LockErrorRow { .systemError = ERROR_SHARING_VIOLATION, .failure = FilePageStore::LockFailure::Contended },
        LockErrorRow { .systemError = ERROR_LOCK_VIOLATION, .failure = FilePageStore::LockFailure::Contended },
    };

    /// The call that failed is the open itself, so anything not named above is
    /// a genuine open failure — there is no separate claim that could have been
    /// unsupported.
    constexpr auto UnnamedLockError = FilePageStore::LockFailure::Fatal;
#else
    /// EWOULDBLOCK and EAGAIN are one value on Linux and permitted to differ by
    /// POSIX; the duplicate row costs a comparison and keeps the table honest
    /// on a platform where they split. EBADF is our own bug rather than
    /// anything about the file.
    ///
    /// ENOLCK is named here rather than left to the default because it is not a
    /// statement about the filesystem's capabilities: it means the kernel's lock
    /// table is exhausted, or — on NFS — that the lock manager could not be
    /// reached. Treating that as "cannot lock, carry on" would drop the guard
    /// exactly where two HOSTS sharing one store path is most plausible, and it
    /// is transient, so refusing is both safe and recoverable by starting again.
    constexpr std::array LockErrorRows {
        LockErrorRow { .systemError = EWOULDBLOCK, .failure = FilePageStore::LockFailure::Contended },
        LockErrorRow { .systemError = EAGAIN, .failure = FilePageStore::LockFailure::Contended },
        LockErrorRow { .systemError = EBADF, .failure = FilePageStore::LockFailure::Fatal },
        LockErrorRow { .systemError = ENOLCK, .failure = FilePageStore::LockFailure::Fatal },
    };

    /// The file is already open by the time `flock` runs, so an unrecognised
    /// errno means the claim could not be made rather than that the file could
    /// not be reached — EOPNOTSUPP and EINVAL both arrive here, and kernels and
    /// network filesystems disagree about which they report, so this stays the
    /// default rather than a list somebody has to keep current. Only the errnos
    /// that are NOT capability statements are named above.
    constexpr auto UnnamedLockError = FilePageStore::LockFailure::Unsupported;
#endif

    /// What a meta write syncs, per durability. Batched fsyncs the data before EVERY meta, because
    /// its data pages were never synced; Fsync's were (`CowTree::CommitTxn` calls `SyncData` first),
    /// so it needs a data fsync only for the list pages this write itself added; None syncs nothing.
    struct DurabilitySyncs
    {
        bool dataBeforeMeta; ///< fsync before writing the meta, always
        bool listBeforeMeta; ///< fsync before writing the meta when list pages were written
        bool metaAfterWrite; ///< fsync after writing the meta
    };

    /// The sync row of @p durability.
    ///
    /// A `switch` with no `default`, rather than a search of a table: CowTree has no `EnumTable`,
    /// and a search must answer SOMETHING for a durability that has no row -- which used to be
    /// "sync nothing", the unsafe direction. Here a new enumerator is a `-Wswitch` diagnostic at
    /// build time, and the trailing return, reachable only through an out-of-range value, syncs
    /// everything.
    /// @param durability The store's policy.
    /// @return What a meta write under it syncs.
    constexpr DurabilitySyncs SyncsFor(FilePageStore::Durability durability) noexcept
    {
        switch (durability)
        {
            case FilePageStore::Durability::Fsync:
                return { .dataBeforeMeta = false, .listBeforeMeta = true, .metaAfterWrite = true };
            case FilePageStore::Durability::Batched:
                return { .dataBeforeMeta = true, .listBeforeMeta = true, .metaAfterWrite = true };
            case FilePageStore::Durability::None:
                return { .dataBeforeMeta = false, .listBeforeMeta = false, .metaAfterWrite = false };
        }
        return { .dataBeforeMeta = true, .listBeforeMeta = true, .metaAfterWrite = true };
    }

    /// Count one operation against a `FaultPlan` knob.
    /// @param remaining The knob: operations left until the one that fails, 0 when disabled.
    /// @return Whether this operation is the one to fail.
    [[nodiscard]] constexpr bool TakeFault(std::size_t& remaining) noexcept
    {
        if (remaining == 0)
            return false;
        --remaining;
        return remaining == 0;
    }

} // namespace

auto FilePageStore::ClassifyLockFailure(int systemError) noexcept -> LockFailure
{
    // Walked rather than looked up with `std::ranges::find`, which would hand
    // back a std::array iterator -- a raw pointer on libstdc++ and libc++ and a
    // class type on MSVC. Spelling that `auto` trips `readability-qualified-auto`
    // and spelling it `auto const*` does not compile on MSVC, so there is no
    // spelling that satisfies both. A range-for over three rows needs neither.
    for (auto const& row: LockErrorRows)
        if (row.systemError == systemError)
            return row.failure;
    return UnnamedLockError;
}

FilePageStore::FilePageStore(Options options) noexcept:
    _options { std::move(options) },
    _pageSize { _options.pageSize }
{
}

FilePageStore::~FilePageStore()
{
    // Graceful shutdown: make durable whatever a crash would have been allowed to lose -- the
    // buffered group-commit window, and since #1624 the frees no durable list names yet.
    // A simulated crash (test seam) skips this and leaves both exactly as a power loss would, and so
    // does a poisoned store: what it could still write is what nobody knows to be safe.
    if (!_crashedForTest && !_poisoned)
    {
        std::scoped_lock const lock { _ioMutex };
        // `_pendingMeta` replaces `Batched && _commitsSinceFlush > 0`, and the two agree under every
        // durability: `WriteMeta` is the only place either is SET, and sets both together and only under
        // Batched (`_pendingMeta = meta; ++_commitsSinceFlush`); `FlushBatchLocked` clears both
        // together, or neither when its commit fails. So under Fsync and None `_pendingMeta` is never
        // set and the branch is not taken -- exactly as `Batched` was false.
        if (_pendingMeta.has_value())
            std::ignore = FlushBatchLocked();
        else if (_freeSetChanged && _lastDurableMeta.has_value())
        {
            // RESTATE the last durable meta under the next txnId, carrying the list. Only here:
            // while a tree still runs, its next commit would take the same id, and recovery breaks
            // a tie towards slot A -- which could revive this older root after its pages were
            // reused. In a destructor no commit can follow.
            auto restated = *_lastDurableMeta;
            ++restated.txnId;
            std::ignore = CommitMetaLocked(restated);
        }
    }
    // The close below is what releases the exclusive claim, and there is
    // deliberately no explicit unlock before it: an unlock is a second thing
    // that can be ordered wrongly, and putting one ahead of the flush above
    // would let the next opener in while this store is still writing.
#if defined(_WIN32)
    if (_handle != nullptr)
    {
        ::CloseHandle(_handle);
        _handle = nullptr;
    }
#else
    if (_fd >= 0)
    {
        ::close(_fd);
        _fd = -1;
    }
#endif
}

auto FilePageStore::Open(Options options) -> std::expected<std::unique_ptr<FilePageStore>, OpenRefusal>
{
    if (!IsValidPageSize(options.pageSize))
        return std::unexpected(OpenRefusal { CowTreeError::InvalidArg });

    auto store = std::unique_ptr<FilePageStore> { new FilePageStore { std::move(options) } };

    bool const existedBeforeOpen = std::filesystem::exists(store->_options.path);

#if defined(_WIN32)
    auto const path = store->_options.path.native();
    // FILE_SHARE_READ and no FILE_SHARE_WRITE IS the exclusive claim: a second
    // writer cannot obtain a handle at all, so there is no separate lock call
    // and no window in which we hold a writable handle we have not claimed.
    auto* handle = ::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        // The code is REPORTED as well as classified. `CreateFileW` is both the open and
        // the claim on this platform, so a share-mode refusal and a genuine open failure
        // arrive at the same statement and only the code tells them apart afterwards.
        auto const systemCode = static_cast<int>(::GetLastError());
        auto const failure = ClassifyLockFailure(systemCode);
        return std::unexpected(
            OpenRefusal { failure == LockFailure::Contended ? CowTreeError::InUse : CowTreeError::IoError, systemCode });
    }
    store->_handle = handle;

    // Prove the share mode is enforced rather than assuming it. A share mode is
    // honoured by the filesystem driver, and some network redirectors and
    // user-mode filesystems accept one and ignore it; on those the claim above
    // is decoration, and a second daemon would open the same store and
    // interleave its meta-page writes with no diagnostic at all.
    //
    // Asking for a second handle answers the question exactly, because it asks
    // the question: if THIS process can reopen the file it just claimed, so can
    // another one. `OPEN_EXISTING` so the probe can only ever observe, and the
    // handle is dropped immediately — nothing is ever written through it.
    auto* const probe = ::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (probe != INVALID_HANDLE_VALUE)
    {
        ::CloseHandle(probe);
        store->_lockState = LockState::Unavailable;
    }
#else
    // O_CLOEXEC is load-bearing now that the descriptor carries the claim. A
    // `flock` lives on the open file DESCRIPTION and is released only when the
    // last descriptor referring to it closes — so an inherited copy in a child
    // keeps the store claimed after this process is gone. Without it, a compile
    // node that spawns a compiler (`posix_spawnp` closes only its two pipe
    // ends) and is then restarted mid-build refuses to start, blaming a second
    // node that does not exist. Before the claim this was a harmless leaked
    // descriptor, which is exactly why it was not already here.
    auto const flags = O_RDWR | O_CREAT | O_CLOEXEC;
    auto const fd = ::open(store->_options.path.c_str(), flags, 0644);
    if (fd < 0)
        return std::unexpected(OpenRefusal { CowTreeError::IoError, errno });
    store->_fd = fd;

    // Before bootstrap or recovery, either of which writes meta pages: a "new"
    // file is only new because nobody has claimed it yet, and blanking its two
    // meta pages is precisely the write that would destroy a store somebody
    // else is already using.
    if (auto claimed = store->TakeExclusiveLock(); !claimed.has_value())
        // Already an `OpenRefusal`, carrying the errno `ClassifyLockFailure` read -- so this
        // is a pass-through rather than a re-wrap, and the code survives the hop.
        return std::unexpected(std::move(claimed).error());
#endif

    // Bootstrapping BLANKS both meta pages, so which branch runs is a
    // destructive decision — and `existedBeforeOpen` was sampled before the
    // file was open and before it was ours, which makes acting on it alone a
    // time-of-check/time-of-use bug the claim above does not close. Another
    // process can create, populate and close the store inside that window; it
    // is gone by the time we take the claim, so nothing refuses us, and we
    // would blank a store somebody had just written.
    //
    // Re-checking the length under the claim closes it: content that appeared
    // in the window means there is a store here to recover, whatever the
    // earlier observation said. An empty file that already existed is left to
    // `RecoverExistingFile` exactly as before, so the only case this changes is
    // the racing one.
    auto const sizeUnderClaim = store->FileSizeBytes();
    if (!sizeUnderClaim.has_value())
        return std::unexpected(OpenRefusal { sizeUnderClaim.error() });

    if (!existedBeforeOpen && *sizeUnderClaim == 0)
    {
        if (auto const r = store->BootstrapNewFile(); !r.has_value())
            return std::unexpected(OpenRefusal { r.error() });
    }
    else
    {
        if (auto const r = store->RecoverExistingFile(); !r.has_value())
            return std::unexpected(OpenRefusal { r.error() });
    }

    store->_readBuffer.resize(store->_pageSize);
    return store;
}

#if !defined(_WIN32)
auto FilePageStore::TakeExclusiveLock() -> std::expected<void, OpenRefusal>
{
    // flock rather than fcntl: an fcntl lock is per PROCESS, so a second store
    // in the same process would take it again and report success — which is
    // both a real way to corrupt the file and the reason the guard would be
    // untestable without spawning processes. flock is per open file
    // DESCRIPTION, so it refuses a second `open` of the same path even from
    // here, survives a fork (both halves then share the one claim, which is
    // what a daemon that forks before opening wants), and is released by
    // `close` — including the close the kernel does for a process that dies.
    while (::flock(_fd, LOCK_EX | LOCK_NB) != 0)
    {
        if (errno == EINTR)
            continue;
        // Read ONCE, because `errno` is a modifiable lvalue that any call after this may
        // overwrite -- including, on some libcs, the ones a refusal is built with.
        auto const systemCode = errno;
        switch (ClassifyLockFailure(systemCode))
        {
            case LockFailure::Contended:
                return std::unexpected(OpenRefusal { CowTreeError::InUse, systemCode });
            case LockFailure::Fatal:
                return std::unexpected(OpenRefusal { CowTreeError::IoError, systemCode });
            case LockFailure::Unsupported:
                // Not a failure to open. This filesystem cannot lock, so the
                // store opens with no guard against a second one — refusing
                // instead would stop a deployment that works today for a
                // reason that has nothing to do with contention. The caller
                // reads `StoreLockState()` and says so.
                _lockState = LockState::Unavailable;
                return {};
        }
    }
    _lockState = LockState::Held;
    return {};
}
#endif

auto FilePageStore::FileSizeBytes() const -> std::expected<std::uint64_t, CowTreeError>
{
#if defined(_WIN32)
    LARGE_INTEGER size;
    if (::GetFileSizeEx(_handle, &size) == 0)
        return std::unexpected(CowTreeError::IoError);
    return static_cast<std::uint64_t>(size.QuadPart);
#else
    struct stat st {};
    if (::fstat(_fd, &st) != 0)
        return std::unexpected(CowTreeError::IoError);
    return static_cast<std::uint64_t>(st.st_size);
#endif
}

auto FilePageStore::BootstrapNewFile() -> std::expected<void, CowTreeError>
{
    std::vector<std::byte> blank(_pageSize, std::byte { 0 });
    // Write two blank meta pages so the file is the canonical 2*PageSize.
    Meta blankMeta;
    blankMeta.pageSize = static_cast<std::uint32_t>(_pageSize);
    blankMeta.txnId = 0;
    blankMeta.root = PageId::None();
    blankMeta.freeRoot = PageId::None();
    blankMeta.itemCount = 0;
    // A blank world names no page; saying so lets recovery free whatever a crash extends before
    // the first flush (#1624). Unknown would reclaim nothing.
    blankMeta.dataPages = 0;

    auto encodeA = EncodeMeta(BytesSpan { blank.data(), blank.size() }, blankMeta);
    if (!encodeA.has_value())
        return std::unexpected(encodeA.error());
    if (auto r = WriteAt(MetaSlotOffset(MetaSlot::A), BytesView { blank.data(), blank.size() }); !r.has_value())
        return std::unexpected(r.error());

    std::ranges::fill(blank, std::byte { 0 });
    auto encodeB = EncodeMeta(BytesSpan { blank.data(), blank.size() }, blankMeta);
    if (!encodeB.has_value())
        return std::unexpected(encodeB.error());
    if (auto r = WriteAt(MetaSlotOffset(MetaSlot::B), BytesView { blank.data(), blank.size() }); !r.has_value())
        return std::unexpected(r.error());

    if (auto const r = Fsync(); !r.has_value())
        return std::unexpected(r.error());
    // Both slots hold the blank txnId 0; treat A as the durable one so the
    // first Batched flush writes to B (preserving the alternating invariant).
    _lastDurableSlot = MetaSlot::A;
    _lastDurableMeta = blankMeta;
    return {};
}

auto FilePageStore::RecoverExistingFile() -> std::expected<void, CowTreeError>
{
    auto const metaA = ReadMeta(MetaSlot::A);
    auto const metaB = ReadMeta(MetaSlot::B);
    if (!metaA.has_value() && !metaB.has_value())
        return std::unexpected(CowTreeError::CorruptMetas);

    // Pick the live meta AND remember which slot it came from, so the next
    // Batched flush writes to the *other* slot and never overwrites the
    // currently-durable one.
    Meta live;
    if (metaA.has_value() && metaB.has_value())
    {
        if (metaA->txnId >= metaB->txnId)
        {
            live = *metaA;
            _lastDurableSlot = MetaSlot::A;
        }
        else
        {
            live = *metaB;
            _lastDurableSlot = MetaSlot::B;
        }
    }
    else if (metaA.has_value())
    {
        live = *metaA;
        _lastDurableSlot = MetaSlot::A;
    }
    else
    {
        live = *metaB;
        _lastDurableSlot = MetaSlot::B;
    }

    if (live.pageSize != _pageSize)
    {
        // File was created with a different page size. The on-disk value wins.
        if (!IsValidPageSize(live.pageSize))
            return std::unexpected(CowTreeError::Corrupt);
        _pageSize = live.pageSize;
    }

    // Compute the number of data pages currently sized into the file.
    auto const size = FileSizeBytes();
    if (!size.has_value())
        return std::unexpected(size.error());
    auto const fileSize = *size;
    auto const dataBytes = fileSize >= (2 * _pageSize) ? (fileSize - (2 * _pageSize)) : 0;
    _totalDataPages = static_cast<std::size_t>(dataBytes / _pageSize);

    // Mark every data page index live by default; consult the on-disk
    // free-list chain to subtract recycled pages.
    // `+ 1` because `iota` is half-open where the loop it replaces was inclusive. Safe in
    // both directions that matter: the sum overflows only at 2^64 - 1 data pages, and a store
    // with NONE gives an empty range, which is what `1 <= 0` gave.
    for (auto const i: std::views::iota(std::uint64_t { 1 }, _totalDataPages + 1))
        _live.Insert(i);

    // `live.freeRoot` names a chain of DEDICATED free-list pages, each holding a
    // `next` pointer, a count, and that many page ids. Dedicated is the whole point:
    // a chain threaded through the FREE PAGES themselves is destroyed the moment
    // `Allocate` hands one out and its caller writes to it, so a crash between two
    // commits would leave a broken chain on an otherwise healthy store. Nothing
    // hands out a list page, so a malformed one here really is damage -- which is
    // why the refusals below are right, and are the ones #635 pinned.
    //
    // This is the shape btrfs uses for the same reason: free-space metadata lives in
    // its own blocks and is written copy-on-write, never inside the space it
    // describes.
    std::unordered_set<std::uint64_t> visited;
    visited.reserve(_totalDataPages);
    auto const perPage = (_pageSize - 16) / sizeof(std::uint64_t);
    auto cursor = live.freeRoot;
    while (cursor)
    {
        auto const pageIndex = cursor.value;
        if (pageIndex == 0 || pageIndex > _totalDataPages)
            return std::unexpected(CowTreeError::Corrupt);
        if (!visited.insert(pageIndex).second)
            return std::unexpected(CowTreeError::Corrupt);

        std::vector<std::byte> page(_pageSize);
        if (auto const r = ReadAt(DataPageOffset(cursor), BytesSpan { page.data(), page.size() }); !r.has_value())
            return std::unexpected(r.error());

        std::uint64_t nextRaw = 0;
        std::uint64_t count = 0;
        std::memcpy(&nextRaw, page.data(), sizeof(nextRaw));
        std::memcpy(&count, page.data() + sizeof(nextRaw), sizeof(count));
        if (count > perPage)
            return std::unexpected(CowTreeError::Corrupt);

        for (auto const k: std::views::iota(std::uint64_t { 0 }, count))
        {
            std::uint64_t id = 0;
            std::memcpy(&id, page.data() + 16 + (k * sizeof(id)), sizeof(id));
            if (id == 0)
                return std::unexpected(CowTreeError::Corrupt);
            // An ENTRY past the end names a page `TruncateFreeTailLocked` cut after this
            // list was written: free, and now not even there. Unlike the LINK check
            // above, which stays a refusal -- no list page a surviving meta names is
            // ever cut, so a link past the end really is damage.
            if (id > _totalDataPages)
                continue;
            _live.Erase(id);
            _freeList.insert(id);
        }

        // The list's own pages are live and are NOT reusable until the next flush
        // supersedes the meta that names them.
        _freeListPages.push_back(pageIndex);
        cursor = PageId { nextRaw };
    }

    // Pages past the count the recovered meta recorded were extended after it was written, so
    // nothing in its world -- tree or list -- can name them (#1624, L3). A version-1 meta records
    // no count and reclaims nothing. A count ABOVE the file's length means the tail was cut after
    // the meta (`TruncateFreeTailLocked` cuts only pages free in both metas), so the range is empty.
    if (live.dataPages.has_value() && *live.dataPages < _totalDataPages)
    {
        for (auto const id: std::views::iota(*live.dataPages + 1, std::uint64_t { _totalDataPages } + 1))
        {
            _live.Erase(id);
            _freeList.insert(id);
        }
    }
    _lastDurableMeta = live;

    return {};
}

#if defined(_WIN32)
namespace
{
    /// An `OVERLAPPED` addressing @p offset, with no event.
    ///
    /// Built by aggregate initialisation rather than by assigning `Offset` and `OffsetHigh`: both sit in an
    /// anonymous union inside `OVERLAPPED`, and this tree's analyser refuses member access through a union
    /// (`cppcoreguidelines-pro-type-union-access`). The union's first member is the offset pair, so the
    /// initialiser's inner braces write exactly those two fields; the union itself has no name to designate.
    /// @param offset The file offset the transfer starts at.
    /// @return The structure to hand to `ReadFile` / `WriteFile`.
    [[nodiscard]] OVERLAPPED OverlappedAt(std::uint64_t offset) noexcept
    {
        return OVERLAPPED {
            0,
            0,
            { { .Offset = static_cast<DWORD>(offset & 0xFFFFFFFFU), .OffsetHigh = static_cast<DWORD>(offset >> 32) } },
            nullptr,
        };
    }
} // namespace
#endif

std::uint64_t FilePageStore::DataPageOffset(PageId id) const noexcept
{
    return (2 + (id.value - 1)) * static_cast<std::uint64_t>(_pageSize);
}

std::uint64_t FilePageStore::MetaSlotOffset(MetaSlot slot) const noexcept
{
    return static_cast<std::uint64_t>(slot) * static_cast<std::uint64_t>(_pageSize);
}

auto FilePageStore::ReadAt(std::uint64_t offset, BytesSpan data) const -> std::expected<void, CowTreeError>
{
#if defined(_WIN32)
    auto ov = OverlappedAt(offset);
    DWORD read = 0;
    if (!::ReadFile(_handle, data.data(), static_cast<DWORD>(data.size()), &read, &ov))
        return std::unexpected(CowTreeError::IoError);
    if (read != data.size())
        return std::unexpected(CowTreeError::IoError);
    return {};
#else
    std::size_t total = 0;
    while (total < data.size())
    {
        auto const n = ::pread(_fd, data.data() + total, data.size() - total, static_cast<off_t>(offset + total));
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            return std::unexpected(CowTreeError::IoError);
        }
        if (n == 0)
            return std::unexpected(CowTreeError::IoError);
        total += static_cast<std::size_t>(n);
    }
    return {};
#endif
}

auto FilePageStore::WriteAt(std::uint64_t offset, BytesView data) const -> std::expected<void, CowTreeError>
{
#if defined(_WIN32)
    auto ov = OverlappedAt(offset);
    DWORD wrote = 0;
    if (!::WriteFile(_handle, data.data(), static_cast<DWORD>(data.size()), &wrote, &ov))
        return std::unexpected(CowTreeError::IoError);
    if (wrote != data.size())
        return std::unexpected(CowTreeError::IoError);
    return {};
#else
    std::size_t total = 0;
    while (total < data.size())
    {
        auto const n = ::pwrite(_fd, data.data() + total, data.size() - total, static_cast<off_t>(offset + total));
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            return std::unexpected(CowTreeError::IoError);
        }
        total += static_cast<std::size_t>(n);
    }
    return {};
#endif
}

auto FilePageStore::WritePageLocked(PageId id, BytesView data) -> std::expected<void, CowTreeError>
{
    if (TakeFault(_faults.failNthPageWrite))
        return std::unexpected(CowTreeError::InjectedFault);
    return WriteAt(DataPageOffset(id), data);
}

auto FilePageStore::Fsync() -> std::expected<void, CowTreeError>
{
    ++_fsyncCount;
    if (TakeFault(_faults.failNthFsync))
    {
        _poisoned = true;
        return std::unexpected(CowTreeError::InjectedFault);
    }
#if defined(_WIN32)
    bool const synced = ::FlushFileBuffers(_handle) != 0;
#else
    // An interrupted fsync gave no verdict, so it is asked again rather than read as a failure.
    auto const syncOnce = [this] {
        while (::fsync(_fd) != 0)
        {
            if (errno != EINTR)
                return false;
        }
        return true;
    };
    bool const synced = syncOnce();
#endif
    if (!synced)
    {
        _poisoned = true;
        return std::unexpected(CowTreeError::IoError);
    }
    return {};
}

auto FilePageStore::Read(PageId id) const -> std::expected<BytesView, CowTreeError>
{
    if (!id || id.value > _totalDataPages)
        return std::unexpected(CowTreeError::OutOfRange);
    if (!_live.Contains(id.value))
        return std::unexpected(CowTreeError::OutOfRange);

    std::scoped_lock const lock { _ioMutex };
    if (_poisoned)
        return std::unexpected(CowTreeError::Poisoned);
    if (_readBufferPageIdx != id.value)
    {
        if (auto const r = ReadAt(DataPageOffset(id), BytesSpan { _readBuffer.data(), _readBuffer.size() }); !r.has_value())
            return std::unexpected(r.error());
        _readBufferPageIdx = id.value;
    }
    return BytesView { _readBuffer.data(), _readBuffer.size() };
}

namespace
{
    /// Bytes of a free-list page before its ids: `next` then `count`.
    constexpr std::size_t FreeListHeaderBytes = 16;

    /// How many pages a free list needs, given where they may come from.
    ///
    /// Every page the list takes from `takeable` stops being an entry, so while the
    /// takeable pages last, `P` pages must hold the other `F - P` ids:
    /// `P * perPage >= F - P`, the least such `P` being `ceil(F / (perPage + 1))`. When
    /// `takeable` cannot supply that many, all of it is taken, the rest is extended, and
    /// the pages must hold every `nameOnly` id: `P * perPage >= nameOnly` with
    /// `P > takeable`.
    /// @param takeable Free pages the list may be written into.
    /// @param nameOnly Free pages the list must name but may not be written into.
    /// @param perPage Ids one list page holds.
    /// @return The page count; 0 when nothing is free.
    [[nodiscard]] constexpr std::size_t ListPagesNeeded(std::size_t takeable,
                                                        std::size_t nameOnly,
                                                        std::size_t perPage) noexcept
    {
        auto const named = takeable + nameOnly;
        auto const fromTakeable = (named + perPage) / (perPage + 1);
        if (fromTakeable <= takeable)
            return fromTakeable;
        return std::max(fromTakeable, (nameOnly + perPage - 1) / perPage);
    }

    // The arithmetic, at a page holding two ids. Three free pages fit one list page
    // holding the other two; a fourth needs a second page; and with nothing takeable,
    // three ids need two extended pages, not the one the takeable formula would give.
    static_assert(ListPagesNeeded(0, 0, 2) == 0);
    static_assert(ListPagesNeeded(1, 0, 2) == 1);
    static_assert(ListPagesNeeded(3, 0, 2) == 1);
    static_assert(ListPagesNeeded(4, 0, 2) == 2);
    static_assert(ListPagesNeeded(0, 2, 2) == 1);
    static_assert(ListPagesNeeded(0, 3, 2) == 2);
    static_assert(ListPagesNeeded(1, 3, 2) == 2);
} // namespace

auto FilePageStore::ExtendLocked() -> std::expected<PageId, CowTreeError>
{
    auto const newIdx = static_cast<std::uint64_t>(_totalDataPages) + 1;
    std::vector<std::byte> blank(_pageSize, std::byte { 0 });
    if (auto const r = WritePageLocked(PageId { newIdx }, BytesView { blank.data(), blank.size() }); !r.has_value())
        return std::unexpected(r.error());
    _totalDataPages = static_cast<std::size_t>(newIdx);
    _live.Insert(newIdx);
    return PageId { newIdx };
}

auto FilePageStore::WriteFreeListLocked() -> std::expected<PageId, CowTreeError>
{
    auto const perPage = (_pageSize - FreeListHeaderBytes) / sizeof(std::uint64_t);
    auto const nameOnly = _pendingFree.size() + _freeListPages.size();
    auto const pagesNeeded = ListPagesNeeded(_freeList.size(), nameOnly, perPage);
    if (pagesNeeded == 0)
        return PageId::None();

    // The LOWEST free ids, so the list never pins the tail `TruncateFreeTailLocked` cuts.
    // Nothing is erased from `_freeList` until every page has been written: a failure
    // below then has nothing there to put back.
    auto const taken = std::min(pagesNeeded, _freeList.size());
    std::vector<PageId> listPages;
    listPages.reserve(pagesNeeded);
    for (auto const id: _freeList | std::views::take(taken))
        listPages.emplace_back(id);

    // Pages the shortfall extended exist now whatever happens next. On failure they are
    // free in every world -- no meta names them -- so they join `_freeList`.
    auto const abandonExtended = [&] {
        for (auto const page: listPages | std::views::drop(taken))
        {
            _live.Erase(page.value);
            _freeList.insert(page.value);
        }
    };
    while (listPages.size() < pagesNeeded)
    {
        auto const page = ExtendLocked();
        if (!page.has_value())
        {
            abandonExtended();
            return std::unexpected(page.error());
        }
        listPages.push_back(*page);
    }

    // Everything free in the new meta's world, entries only: what stays in `_freeList`,
    // then the pending frees and the previous list's pages, which may be named but not
    // written into.
    std::vector<std::uint64_t> entries;
    entries.reserve(_freeList.size() - taken + nameOnly);
    std::ranges::copy(_freeList | std::views::drop(taken), std::back_inserter(entries));
    std::ranges::copy(_pendingFree, std::back_inserter(entries));
    std::ranges::copy(_freeListPages, std::back_inserter(entries));

    // Written back to front so each page can name its successor: `pagesNeeded - 1` down to 0,
    // and no page at all when there are none, which is what the descending counter gave.
    std::vector<std::byte> buffer(_pageSize);
    for (auto const i: std::views::iota(std::size_t { 0 }, pagesNeeded) | std::views::reverse)
    {
        std::ranges::fill(buffer, std::byte { 0 });
        std::uint64_t const next = (i + 1 < pagesNeeded) ? listPages[i + 1].value : 0;
        auto const first = std::min(i * perPage, entries.size());
        auto const count = std::min(perPage, entries.size() - first);
        std::memcpy(buffer.data(), &next, sizeof(next));
        auto const countRaw = static_cast<std::uint64_t>(count);
        std::memcpy(buffer.data() + sizeof(next), &countRaw, sizeof(countRaw));
        for (auto const k: std::views::iota(std::size_t { 0 }, count))
        {
            auto const id = entries[first + k];
            std::memcpy(buffer.data() + FreeListHeaderBytes + (k * sizeof(id)), &id, sizeof(id));
        }
        if (auto const r = WritePageLocked(listPages[i], BytesView { buffer.data(), buffer.size() }); !r.has_value())
        {
            abandonExtended();
            return std::unexpected(r.error());
        }
    }

    // Landed. The taken pages leave `_freeList` and become this list's; the previous
    // list's pages join the pending frees, reusable only once this meta is durable.
    for (auto const page: listPages | std::views::take(taken))
    {
        _freeList.erase(page.value);
        _live.Insert(page.value);
    }
    for (auto const idx: _freeListPages)
    {
        _live.Erase(idx);
        _pendingFree.push_back(idx);
    }
    _freeListPages.clear();
    for (auto const page: listPages)
    {
        _freeListPages.push_back(page.value);
        // Written around `Read`'s cache, which may hold a taken page's last contents.
        if (_readBufferPageIdx == page.value)
            _readBufferPageIdx = 0;
    }
    return listPages.front();
}

auto FilePageStore::SetFileLength(std::uint64_t bytes) const -> std::expected<void, CowTreeError>
{
#if defined(_WIN32)
    FILE_END_OF_FILE_INFO info {};
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(bytes);
    if (::SetFileInformationByHandle(_handle, FileEndOfFileInfo, &info, sizeof(info)) == 0)
        return std::unexpected(CowTreeError::IoError);
    return {};
#else
    while (::ftruncate(_fd, static_cast<off_t>(bytes)) != 0)
    {
        if (errno != EINTR)
            return std::unexpected(CowTreeError::IoError);
    }
    return {};
#endif
}

auto FilePageStore::TruncateFreeTailLocked() -> std::expected<void, CowTreeError>
{
    auto keep = static_cast<std::uint64_t>(_totalDataPages);
    for (auto const id: _freeList | std::views::reverse)
    {
        if (id != keep)
            break;
        --keep;
    }
    if (keep == _totalDataPages)
        return {};

    if (auto const r = SetFileLength((MetaSlotCount + keep) * static_cast<std::uint64_t>(_pageSize)); !r.has_value())
        return std::unexpected(r.error());
    _freeList.erase(_freeList.upper_bound(keep), _freeList.end());
    _totalDataPages = static_cast<std::size_t>(keep);
    if (_readBufferPageIdx > keep)
        _readBufferPageIdx = 0;
    return {};
}

auto FilePageStore::Allocate() -> std::expected<PageId, CowTreeError>
{
    std::scoped_lock const lock { _ioMutex };
    if (_poisoned)
        return std::unexpected(CowTreeError::Poisoned);
    if (!_freeList.empty())
    {
        auto const idx = *_freeList.begin();
        _freeList.erase(_freeList.begin());
        _live.Insert(idx);
        // Invalidate the read cache for this slot — it may hold the
        // freed page's stale bytes.
        if (_readBufferPageIdx == idx)
            _readBufferPageIdx = 0;
        return PageId { idx };
    }
    // One extend path, shared with the free list's own pages -- see `ExtendLocked`.
    return ExtendLocked();
}

auto FilePageStore::Write(PageId id, BytesView data) -> std::expected<void, CowTreeError>
{
    if (!id || id.value > _totalDataPages)
        return std::unexpected(CowTreeError::OutOfRange);
    if (data.size() != _pageSize)
        return std::unexpected(CowTreeError::InvalidArg);
    std::scoped_lock const lock { _ioMutex };
    if (_poisoned)
        return std::unexpected(CowTreeError::Poisoned);
    if (auto const r = WritePageLocked(id, data); !r.has_value())
        return std::unexpected(r.error());
    _live.Insert(id.value);
    if (_readBufferPageIdx == id.value)
        _readBufferPageIdx = 0;
    if (_options.durability == Durability::Fsync)
    {
        if (auto const r = Fsync(); !r.has_value())
            return std::unexpected(r.error());
    }
    return {};
}

auto FilePageStore::Free(PageId id) -> std::expected<void, CowTreeError>
{
    if (!id || id.value > _totalDataPages)
        return std::unexpected(CowTreeError::OutOfRange);
    std::scoped_lock const lock { _ioMutex };
    if (_poisoned)
        return std::unexpected(CowTreeError::Poisoned);
    if (!_live.Contains(id.value))
        return std::unexpected(CowTreeError::OutOfRange);
    _live.Erase(id.value);
    // Batched group-commit defers reuse until the freeing is durable (see
    // _pendingFree); other modes recycle immediately.
    if (_options.durability == Durability::Batched)
        _pendingFree.push_back(id.value);
    else
        _freeList.insert(id.value);
    _freeSetChanged = true;
    if (_readBufferPageIdx == id.value)
        _readBufferPageIdx = 0;
    return {};
}

auto FilePageStore::FlushBatchLocked() -> std::expected<void, CowTreeError>
{
    // Nothing committed since the last flush: nothing to make durable.
    if (!_pendingMeta.has_value())
    {
        _commitsSinceFlush = 0;
        return {};
    }
    // Copy the buffered meta out under the has_value() guard, before the reset()
    // below (so the access is provably checked and never dangles).
    auto const pending = *_pendingMeta;
    if (auto const r = CommitMetaLocked(pending); !r.has_value())
        return std::unexpected(r.error());
    _pendingMeta.reset();
    _commitsSinceFlush = 0;
    return {};
}

auto FilePageStore::CommitMetaLocked(Meta meta) -> std::expected<void, CowTreeError>
{
    // ONE place a meta reaches the disk, for every durability (#1624).
    //
    // **The free list is written HERE, and `freeRoot` is the store's field alone.**
    // The list is only consistent with the meta that will name it: recovery lands on
    // this meta, and the list is a snapshot of what was free at exactly this point,
    // so every page it names is genuinely free in the world this meta describes. A
    // page allocated after this write is named by a transaction that did not commit,
    // so re-handing it out after a crash is correct rather than a double allocation.
    // It used to be written by a batched flush alone, so a strict or unsynced store
    // came back with every free page marked live.
    //
    // Written before the data fsync below, so the list pages are durable before the
    // meta references them -- the same ordering rule the comment beneath states for
    // every other data page.
    auto const syncs = SyncsFor(_options.durability);
    auto const freeRoot = WriteFreeListLocked();
    if (!freeRoot.has_value())
        return std::unexpected(freeRoot.error());
    meta.freeRoot = *freeRoot;
    meta.dataPages = _totalDataPages;
    bool const wroteList = freeRoot->value != 0;

    // Crash-safe group commit, in strict order:
    //   1. fsync the DATA pages (and the list pages) so they are durable before any
    //      meta references them (data pages carry no read-time checksum);
    //   2. write the meta to the slot that does NOT hold the last durable meta,
    //      so a torn write here can never destroy the recoverable copy;
    //   3. fsync the META.
    // A crash between (1) and (3) simply leaves the previous durable slot intact
    // and loses only this unflushed window -- never a corrupt/unopenable store.
    // Which of the syncs a durability performs is `SyncsFor`.
    if (syncs.dataBeforeMeta || (syncs.listBeforeMeta && wroteList))
        if (auto const r = Fsync(); !r.has_value())
            return std::unexpected(r.error());

    // The slot that does NOT hold the last one we made durable. That is what leaves
    // the previous meta standing, so a torn write here never loses both.
    //
    // The Fsync / None path used to write a slot the CALLER passed, derived in
    // `CowTree::CommitTxn` from `txnId mod 2`, and `_lastDurableSlot` was
    // neither read nor updated there (#726). The parity agrees with the
    // alternation only while nothing has disturbed it -- and a batched flush
    // disturbs it as a matter of course, writing the last commit's id into the
    // alternating slot. So on a store an ordinary batched daemon wrote, the
    // first commit there after a one-slot recovery targeted the surviving slot
    // and overwrote the only good meta page in the file. Measured before the
    // fix: one valid slot after that commit where batched leaves two.
    auto const target = OtherSlot(_lastDurableSlot);
    if (auto const r = WriteSlotLocked(target, meta); !r.has_value())
        return std::unexpected(r.error());
    if (syncs.metaAfterWrite)
        if (auto const r = Fsync(); !r.has_value())
            return std::unexpected(r.error());

    // Only now: the write landed, so the next one must go to the other slot. Advancing
    // it before the write would point recovery at a slot that may be half-written; not
    // advancing it at all is the bug above, and under `None` it would additionally make
    // every commit hammer one slot while the other kept a meta from before the process
    // started.
    _lastDurableSlot = target;
    _lastDurableMeta = meta;
    // Before the pending frees graduate, because the meta this one superseded still
    // references them -- see `TruncateFreeTailLocked`. Not fatal: this write is
    // already durable, and an uncut tail stays free and is cut by a later one.
    std::ignore = TruncateFreeTailLocked();
    // The freeing is now durable, so freed pages may be recycled.
    _freeList.insert(_pendingFree.begin(), _pendingFree.end());
    _pendingFree.clear();
    _freeSetChanged = false;
    return {};
}

auto FilePageStore::SyncData() -> std::expected<void, CowTreeError>
{
    // Only strict Fsync mode flushes data per commit. Batched defers the data
    // fsync to the group-commit boundary in FlushBatchLocked, which fsyncs data
    // *before* writing the meta that references it; None never flushes.
    if (_options.durability != Durability::Fsync)
        return {};
    std::scoped_lock const lock { _ioMutex };
    if (_poisoned)
        return std::unexpected(CowTreeError::Poisoned);
    return Fsync();
}

auto FilePageStore::ReadMeta(MetaSlot slot) const -> std::expected<Meta, CowTreeError>
{
    std::vector<std::byte> buf(_pageSize, std::byte { 0 });
    if (auto const r = ReadAt(MetaSlotOffset(slot), BytesSpan { buf.data(), buf.size() }); !r.has_value())
        return std::unexpected(r.error());
    return DecodeMeta(BytesView { buf.data(), buf.size() });
}

auto FilePageStore::WriteSlotLocked(MetaSlot slot, Meta const& meta) -> std::expected<void, CowTreeError>
{
    std::vector<std::byte> buf(_pageSize, std::byte { 0 });
    auto effective = meta;
    effective.pageSize = static_cast<std::uint32_t>(_pageSize);
    if (auto const r = EncodeMeta(BytesSpan { buf.data(), buf.size() }, effective); !r.has_value())
        return std::unexpected(r.error());
    if (auto const r = WriteAt(MetaSlotOffset(slot), BytesView { buf.data(), buf.size() }); !r.has_value())
    {
        _poisoned = true;
        return std::unexpected(r.error());
    }
    if (TakeFault(_faults.failNthMetaWrite))
    {
        _poisoned = true;
        return std::unexpected(CowTreeError::InjectedFault);
    }
    return {};
}

auto FilePageStore::WriteMeta(Meta const& meta) -> std::expected<void, CowTreeError>
{
    std::scoped_lock const lock { _ioMutex };
    if (_poisoned)
        return std::unexpected(CowTreeError::Poisoned);

    if (_options.durability == Durability::Batched)
    {
        // Group commit: buffer the latest meta in memory and make it durable
        // only at a flush boundary. We deliberately do NOT write the slot on
        // every commit. Overwriting a slot in place without an fsync (the old
        // behaviour) let the OS write back a partial page at any time, so a hard
        // crash inside the unflushed window could leave BOTH alternating slots
        // torn and the store unopenable. Deferring the write — and flushing it
        // to the slot that does not hold the last durable meta (see
        // CommitMetaLocked) — guarantees one durable, self-consistent meta is
        // always on disk. The slot is chosen at flush time.
        auto const previous = std::exchange(_pendingMeta, meta);
        if (++_commitsSinceFlush < BatchedFlushInterval)
            return {};
        auto flushed = FlushBatchLocked();
        if (!flushed.has_value())
        {
            // The caller is about to be told THIS commit failed, and will free its pages, so its meta
            // must not stay buffered for a later flush or the destructor to write (#1702). What goes
            // back is the commit before it: that one was acknowledged and is still owed a flush, which
            // the next commit retries.
            _pendingMeta = previous;
            --_commitsSinceFlush;
        }
        return flushed;
    }

    // Fsync / None: write immediately, free list included.
    return CommitMetaLocked(meta);
}

auto FilePageStore::LastDurableSlot() const noexcept -> MetaSlot
{
    // No lock: see `_lastDurableSlot`. Locking here was `std::terminate` on a
    // `std::mutex::lock` failure, because this override is `noexcept`.
    return _lastDurableSlot;
}

std::size_t FilePageStore::PageSize() const noexcept
{
    return _pageSize;
}

auto FilePageStore::Flush() -> std::expected<void, CowTreeError>
{
    // Exactly the group-commit boundary the interval would have reached on its
    // own, taken on demand: fsync the data, write the buffered meta to the
    // non-durable slot, fsync the meta, and release the pages whose freeing
    // that meta has now made durable.
    std::scoped_lock const lock { _ioMutex };
    if (_poisoned)
        return std::unexpected(CowTreeError::Poisoned);
    return FlushBatchLocked();
}

std::size_t FilePageStore::PageCount() const noexcept
{
    // No lock, for the reason `LastDurableSlot` gives.
    return _totalDataPages;
}

std::size_t FilePageStore::PagesInUse() const noexcept
{
    // No lock either: `LivePages` keeps its count readable from any thread.
    return _live.Count() + MetaSlotCount;
}

FilePageStore::Durability FilePageStore::DurabilityMode() const noexcept
{
    return _options.durability;
}

FilePageStore::LockState FilePageStore::StoreLockState() const noexcept
{
    return _lockState;
}

std::size_t FilePageStore::TotalDataPages() const noexcept
{
    return _totalDataPages;
}

std::size_t FilePageStore::FsyncCallCount() const noexcept
{
    return _fsyncCount;
}

void FilePageStore::SetFaultPlanForTest(FaultPlan plan) noexcept
{
    _faults = plan;
}

void FilePageStore::SimulateCrashForTest() noexcept
{
    // Drop the OS handle WITHOUT flushing: any buffered (unflushed)
    // group-commit window is discarded, exactly as on power loss. The flag
    // stops the destructor from flushing or re-closing the handle.
    _crashedForTest = true;
#if defined(_WIN32)
    if (_handle != nullptr)
    {
        ::CloseHandle(_handle);
        _handle = nullptr;
    }
#else
    if (_fd >= 0)
    {
        ::close(_fd);
        _fd = -1;
    }
#endif
}

} // namespace CowTree
