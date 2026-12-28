// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <Pace/Distributed/PeakEstimates.hpp>
#include <Pace/Protocol/CompileCacheWire.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <core/platform/Clock.hpp>

namespace Pace::Distributed
{

/// The machine a charge lands on: the node's identity public key, as the registry stores it.
using MachineId = std::string;
/// Names one queued request until it is settled.
using Ticket = std::uint64_t;

using CompileCacheWire::AdmitKind;
using CompileCacheWire::AskOrigin;
using CompileCacheWire::BudgetStanding;
using CompileCacheWire::GrantKind;
using CompileCacheWire::PressureLevel;
using CompileCacheWire::SettleOutcome;

/// One compile asking to be admitted.
struct QueueRequest
{
    AdmitKind kind {};
    MachineId caller;        ///< Machine the request came from (local leases charge it).
    std::string fingerprint; ///< Toolchain; empty for LocalOnly with an unknown toolchain.
    EstimateKey estimate;
    bool storable { true }; ///< Joins the dedup in-flight set only when true.
    std::string treeLabel;  ///< Display only.
    std::vector<std::string> excluded;
    /// Whether this compile was granted before, and was then killed for memory (#1770). `AfterKill` places it
    /// only on a machine whose CONFIGURED budget can hold its estimate -- running it alone past one would be the
    /// ceiling's next kill -- and decides `Decision::neverFits` when none of its reported machines can.
    AskOrigin origin { AskOrigin::First };
};

/// One candidate worker for a dispatchable request.
struct Placement
{
    std::string workerId;
    MachineId machine;
    std::string endpoint;
};

/// Injected: who can run a toolchain.
class IPlacementSource
{
  public:
    IPlacementSource() = default;
    IPlacementSource(IPlacementSource const&) = delete;
    IPlacementSource& operator=(IPlacementSource const&) = delete;
    IPlacementSource(IPlacementSource&&) = delete;
    IPlacementSource& operator=(IPlacementSource&&) = delete;
    virtual ~IPlacementSource() = default;

    /// @param fingerprint The toolchain to run.
    /// @param excluded Worker ids that must not be returned.
    /// @return The workers that can run `fingerprint` and have a free worker slot, best first.
    [[nodiscard]] virtual std::vector<Placement> Candidates(std::string_view fingerprint,
                                                            std::span<std::string const> excluded) const = 0;
};

/// A machine's own statement of its budget and what it currently holds.
struct MachineReport
{
    std::uint64_t memoryBudgetBytes {};
    std::uint32_t slots {};
    std::uint32_t heldSlots {}; ///< Every compile running on the machine (local leases + worker jobs).
    std::uint64_t heldBytes {}; ///< Their charged bytes. The ledger uses max(charged, held), never the sum.
    /// How hard its memory is pressed. Anything but `Calm` admits no other machine's work there, nor the run-alone
    /// exception, and reaches requests already waiting at the next `Pump()`. Its OWN compiles are admitted into the
    /// room it reports -- `slots` already scaled down by the node to the share its stall still admits -- and, idle,
    /// its next one that fits the budget whatever the slots say.
    PressureLevel pressure { PressureLevel::Calm };
    /// Whether the budget is the configured one or the pressure allowance holds it below that. Held, nothing
    /// larger than the budget runs here, even alone on an idle machine at `Calm`.
    BudgetStanding standing { BudgetStanding::Configured };
};

/// An admission: what to run, and where.
struct Decision
{
    Ticket ticket {};
    GrantKind kind {};
    std::optional<Placement> placement; ///< Engaged for `Worker`.
    std::uint64_t chargedBytes {};
    bool ranAlone {}; ///< Its estimate exceeded the whole budget.
    /// A compile killed for memory and asked for again (`AskOrigin::AfterKill`) that no reported machine's
    /// configured budget can hold, its caller's included: granted `Local`, alone, on the caller (#1770).
    bool neverFits {};
};

/// How a granted compile ended.
struct Settlement
{
    SettleOutcome outcome {};
    std::optional<std::uint64_t> peakBytes; ///< The compile's measured peak, when known.
};

/// One client's load on the queue: a machine and the build tree it compiles for.
struct ClientLoad
{
    MachineId machine;        ///< The machine the compiles came from.
    std::string tree;         ///< The build tree's label, as the client stated it; possibly empty.
    std::uint32_t running {}; ///< Granted compiles not yet settled.
    std::uint32_t queued {};  ///< Requests still waiting.
};

/// One machine's ledger, as a report reads it.
struct MachineLedgerView
{
    MachineId machine;                        ///< The machine.
    std::uint64_t chargedBytes {};            ///< What this ledger has charged it.
    std::uint64_t inUseBytes {};              ///< What the queue admits against: `max(charged, held by its report)`.
    std::optional<std::uint64_t> budgetBytes; ///< Its own stated budget; absent until it reports one.
    /// How hard its memory is pressed, as its last report said; absent until it reports one (#1771).
    std::optional<PressureLevel> pressure;
    /// Whether that budget is its configured one or one the pressure allowance holds below it; absent until
    /// it reports one (#1771).
    std::optional<BudgetStanding> standing;
};

/// One ticket the queue holds, as a report reads it: who asked, for what, and where it stands.
///
/// Every ticket from enqueue until it is settled, abandoned or answered -- so the set of these is
/// the complete set of cache misses in progress, local compiles included. Copied out, never a
/// view: a report outlives the lock it was read under.
struct TicketView
{
    /// Where a ticket stands.
    ///
    /// **Private**: never transmitted and never persisted -- a report renders it as a WORD -- so it
    /// carries no explicit values.
    enum class State : std::uint8_t
    {
        Queued,  ///< Waiting for memory and a slot: one of `Depth()`.
        Waiting, ///< Waiting on an identical storable compile in flight, or woken by its store and not yet answered.
        Running, ///< Granted and not yet settled.
        Last,    ///< Not a state, and has no row: the length of a table keyed by one.
    };

    Ticket ticket {};                 ///< The ticket.
    MachineId caller;                 ///< The machine the request came from.
    std::string sourcePath;           ///< The source file, as the requester stated it.
    std::string fingerprint;          ///< The toolchain; empty for a local-only request with an unknown one.
    std::string treeLabel;            ///< The build tree's label, as the client stated it; possibly empty.
    State state {};                   ///< Where it stands.
    std::chrono::milliseconds age {}; ///< Since it was enqueued, a refusal's requeue included.
    /// The worker it was granted on, for a `Running` ticket placed on one; nothing for every other
    /// ticket, a running one granted on its own caller included.
    std::optional<Placement> placement;
};

/// Everything a fleet report shows of the queue, read at one moment.
struct QueueView
{
    std::size_t depth {};                    ///< Requests waiting (`Depth()`).
    std::vector<ClientLoad> clients;         ///< One per (machine, tree) with anything running or queued.
    std::vector<MachineLedgerView> machines; ///< One per machine that reported a budget or holds a charge.
};

/// The leader's FIFO of compiles waiting for memory and slots, with a per-machine ledger.
///
/// A request is admitted only onto a machine that has reported its budget. In-use memory and
/// slots on a machine are `max(charged by this ledger, held by the machine's own report)` per
/// resource, so a report that lags the ledger does not count one compile twice and, after a
/// failover (ledger empty), the report alone counts.
///
/// Admission is FIFO with backfill: a later request may be admitted past a blocked earlier one
/// only from memory and slots that are neither in use nor reserved. A dispatchable request
/// targets its reported candidates in placement order, then its caller; a local-only one its
/// caller. The oldest blocked request on a machine is that machine's head; once a request has
/// been head across a `Pump()` it reserves whatever is free (up to what it needs) on EVERY
/// reported machine of its target set, so a stream of small requests cannot starve it however
/// the candidate order changes. A request estimated above the whole budget runs alone: it
/// waits for an idle machine and reserves all free memory and slots meanwhile -- and never on a
/// machine under pressure, nor on one whose budget the pressure allowance holds below its configured
/// figure (`BudgetStanding::HeldByAllowance`), where it waits for the ramp instead. A machine under pressure
/// takes no other machine's work and nothing beside a running compile; idle, it runs its own requests that
/// fit its reported budget one at a time, since the host's pressure need not be the fleet's to relieve.
///
/// A request asked for again after its compile was killed for memory (`AskOrigin::AfterKill`, #1770) never runs
/// alone on a machine whose configured budget is below its estimate: that machine's compile ceiling is its
/// budget, so the run would be the next kill. Such machines are no target at all for it. When EVERY reported
/// machine it could run on is one -- its caller included -- nothing can ever hold it, and it runs alone on its
/// caller as `Decision::neverFits`, which the client runs outside the ceiling.
///
/// A storable request whose `estimate.cacheKey` is already in flight from a machine that
/// shares its cache waits on that compile instead of running: it is never charged and holds no
/// reservation. When the owner stores, the waiter is answered `GrantKind::Stored` on the next
/// `Pump()`; when it does not, the waiter rejoins the queue at its original FIFO position.
///
/// Not thread-safe: the owner locks.
class AdmissionQueue
{
  public:
    /// A worker refusing the same request this many times sends it to its caller.
    static constexpr std::uint32_t MaxWorkerRefusals = 3;

    /// Whether two machines read and write one compile cache.
    using SharesCache = std::function<bool(MachineId const&, MachineId const&)>;

    /// @param clock Stamps each ticket's enqueue, for `Tickets()`'s ages; must outlive the queue.
    /// @param estimates Read at enqueue time; the figure is stored on the entry.
    /// @param placement Who can run a toolchain.
    /// @param sharesCache Whether a compile on one machine stores what the other would look up;
    ///                    empty means only the same machine does.
    AdmissionQueue(core::platform::IClock& clock,
                   PeakEstimates& estimates,
                   IPlacementSource const& placement,
                   SharesCache sharesCache = {});

    /// @param request The compile to queue.
    /// @return Its ticket.
    [[nodiscard]] Ticket Enqueue(QueueRequest request);

    /// Admits whatever fits, in FIFO order with backfill.
    /// @param atMost The most requests to charge in this pump; the rest keep their place. For an owner whose
    ///        machine report counts charges this ledger does not hold: `max(charged, held)` sees such a charge
    ///        only through a report, so that owner reports again after every grant rather than admit several
    ///        against one reading (`LocalAdmission`). A `Stored` answer charges nothing and is not counted.
    /// @return The admissions made, in grant order.
    [[nodiscard]] std::vector<Decision> Pump(std::size_t atMost = std::numeric_limits<std::size_t>::max());

    /// Records a machine's own statement; replaces the previous one.
    /// @param machine The reporting machine.
    /// @param report Its budget and what it holds.
    void ReportMachine(MachineId const& machine, MachineReport const& report);

    /// A granted ticket finished: frees its charge, records its peak, and answers or releases
    /// whatever waited on it. An unknown ticket is ignored.
    /// @param ticket A ticket `Pump()` granted.
    /// @param settlement How it ended.
    void Settle(Ticket ticket, Settlement const& settlement);

    /// A grant `Pump()` made could not be handed over -- the worker it placed on left between the
    /// placement and the lease. Frees its charge and puts it back at the FRONT, ahead of every queued
    /// request, WITHOUT counting a refusal: nobody refused it, and a vanished worker must not spend the
    /// request's refusal bound or mark its machine refused. Whatever waited on it rejoins the queue at
    /// its own place. A ticket holding no charge is ignored.
    /// @param ticket A ticket the last `Pump()` granted.
    void ReturnToFront(Ticket ticket);

    /// The ticket's connection closed, at any stage. A granted ticket frees its charge and teaches
    /// the estimator it was killed; a queued or waiting one simply leaves. An unknown ticket is ignored.
    /// @param ticket Any ticket.
    void Abandon(Ticket ticket);

    /// This node is no longer the leader.
    /// @return Every queued and dedup-waiting ticket, now forgotten. Granted tickets stay tracked
    ///         so their `Settle`/`Abandon` still releases; every machine becomes unreported.
    [[nodiscard]] std::vector<Ticket> LoseLeadership();

    /// @return How many requests are waiting.
    [[nodiscard]] std::size_t Depth() const noexcept;

    /// @return What this ledger has charged each machine, in bytes, machines in no particular order.
    ///         A machine with nothing charged is omitted.
    [[nodiscard]] std::vector<std::pair<MachineId, std::uint64_t>> ChargedByMachine() const;

    /// @return The queue as a report reads it: depth, who is compiling or waiting, and each machine's
    ///         charge against its budget. Order is unspecified; the caller names and sorts.
    [[nodiscard]] QueueView Snapshot() const;

    /// Every ticket the queue holds, read at one moment: queued, waiting on a store, and granted.
    ///
    /// Granted tickets a demotion kept (`LoseLeadership`) are still listed: their compiles are
    /// still running. Ages are measured against ONE clock reading.
    /// @return One view per ticket, in no particular order; the caller sorts.
    [[nodiscard]] std::vector<TicketView> Tickets() const;

  private:
    struct Entry
    {
        Ticket ticket {};
        QueueRequest request;
        std::uint64_t chargedBytes {}; ///< The estimate taken at enqueue.
        std::uint32_t refusals {};     ///< Worker refusals so far.
        std::int64_t order {};         ///< Queue position key: the ticket, or below every key for a refused one.
        core::platform::SteadyTimePoint enqueuedAt {}; ///< When `Enqueue` took it; kept across a requeue.
    };

    /// What this ledger has charged a machine, beside its own report.
    struct Ledger
    {
        std::optional<MachineReport> report;
        std::uint64_t chargedBytes {};
        std::uint32_t chargedSlots {};
        std::uint64_t reports {}; ///< Reports received, so a charge knows whether one arrived after its grant.
        bool refused {};          ///< A worker here declined a job; admits nothing until the next report.
    };

    /// A granted entry and what it charged, to give back on `Settle`/`Abandon`.
    struct Charge
    {
        MachineId machine;
        std::uint64_t bytes {};
        Entry entry;
        std::optional<Placement> placement; ///< The worker it was granted on; nothing when granted on its caller.
        std::uint64_t reportsAtGrant {};    ///< The machine's `Ledger::reports` when it was granted.
    };

    /// A waiter its owner's store woke, held with its request until the next `Pump()` answers it.
    struct StoredWaiter
    {
        Decision decision; ///< The `Stored` answer.
        Entry entry;       ///< What it asked, for `Tickets()`.
    };

    /// A granted storable compile and the requests waiting for its store.
    struct Inflight
    {
        std::string cacheKey;
        MachineId machine; ///< The owner's caller.
        std::vector<Entry> waiters;
    };

    /// Memory and slots held back from later requests on one machine during one pump.
    struct Reserved
    {
        std::uint64_t bytes {};
        std::uint32_t slots {};
    };

    /// What is free on a machine right now.
    struct Room
    {
        std::uint64_t usedBytes {};
        std::uint32_t usedSlots {};
        std::uint64_t freeBytes {};
        std::uint32_t freeSlots {};
    };

    /// The memory in use on a machine, as admission counts it: `max(charged by this ledger, held by its
    /// own report)`, so after a failover (empty ledger) the report alone counts. The ONE place this is
    /// computed: `RoomOn` and `Snapshot` both ask it.
    /// @param ledger The machine's ledger.
    /// @return Bytes in use.
    [[nodiscard]] static std::uint64_t InUseBytes(Ledger const& ledger) noexcept;

    /// The memory a machine states it may be charged.
    /// @param ledger The machine's ledger.
    /// @return Its reported budget, or zero while it has reported none.
    [[nodiscard]] static std::uint64_t BudgetOf(Ledger const& ledger) noexcept;

    /// What a killed compile held, bounded by the budget the machine it ran on last reported (#1770).
    /// @param machine Where it ran. @param heldBytes What its settle says it held.
    /// @return The bound figure; @p heldBytes as given when it is absent or the machine never reported.
    [[nodiscard]] std::optional<std::uint64_t> HeldBound(MachineId const& machine,
                                                         std::optional<std::uint64_t> heldBytes) const;

    /// @param machine A machine that has reported.
    /// @param hold What earlier entries of this pump reserved there.
    /// @return Its in-use and free figures.
    [[nodiscard]] Room RoomOn(MachineId const& machine, Reserved const& hold) const;

    /// Whether a request can never run on @p machine while it is under memory pressure: another machine's work there,
    /// or one larger than the budget it reports. Such a request is never that machine's head and reserves nothing.
    /// @param machine A target of the request.
    /// @param placed Whether the target is a worker placement (another machine's work) rather than the caller.
    /// @param chargedBytes What the request is charged.
    /// @return True when the machine is pressed and the request could not run there even were it idle.
    [[nodiscard]] bool BarredWhilePressed(MachineId const& machine, bool placed, std::uint64_t chargedBytes) const;

    /// Another compile of this key is running where this one's cache is: wait for its store.
    /// @param entry A queued request; moved to that compile's waiters when there is one.
    /// @return True when it was moved and is this pump's no longer.
    [[nodiscard]] bool JoinedInflight(Entry& entry);

    /// Whether a pressed, reported @p machine takes a request now: it offers a slot, the request is no
    /// `BarredWhilePressed` one, and the machine is idle or the request fits the room it reports.
    /// @param machine A pressed target that has reported.
    /// @param placed Whether the target is a worker placement (another machine's work) rather than the caller.
    /// @param chargedBytes What the request is charged.
    /// @param idleOrFits Whether the machine is idle, or the request fits its room.
    /// @return True when the request is admitted there.
    [[nodiscard]] bool AdmitsWhilePressed(MachineId const& machine,
                                          bool placed,
                                          std::uint64_t chargedBytes,
                                          bool idleOrFits) const;

    /// Frees a granted ticket's charge.
    /// @return What it held, or nothing when the ticket holds no charge.
    [[nodiscard]] std::optional<Charge> Free(Ticket ticket);

    /// One entry as a report reads it.
    /// @param entry The entry.
    /// @param state Where it stands.
    /// @param now The one clock reading of the report.
    /// @param placement Its worker, for a granted one.
    /// @return The view.
    [[nodiscard]] static TicketView ViewOf(Entry const& entry,
                                           TicketView::State state,
                                           core::platform::SteadyTimePoint now,
                                           std::optional<Placement> placement);

    /// Puts entries back in the queue at their original FIFO place.
    void Requeue(std::vector<Entry> entries);

    /// Forgets an in-flight owner.
    /// @return The requests that were waiting on it.
    [[nodiscard]] std::vector<Entry> TakeInflight(Ticket owner);

    core::platform::IClock& _clock;
    PeakEstimates& _estimates;
    SharesCache _sharesCache;
    IPlacementSource const& _placement;
    Ticket _nextTicket { 1 };
    std::vector<Entry> _queue;
    std::unordered_map<MachineId, Ledger> _ledgers;
    std::unordered_map<Ticket, Charge> _charges;
    std::unordered_map<Ticket, Inflight> _inflight;              ///< Keyed by the owner's ticket.
    std::unordered_multimap<std::string, Ticket> _inflightByKey; ///< cacheKey -> the owners running it.
    std::int64_t _frontOrder {};             ///< Last key handed to a refused ticket; counts down from zero.
    std::vector<StoredWaiter> _stored;       ///< Waiters woken by a store, answered by the next pump.
    std::unordered_set<Ticket> _headTickets; ///< Entries that were a blocked head in the last pump.
};

} // namespace Pace::Distributed
