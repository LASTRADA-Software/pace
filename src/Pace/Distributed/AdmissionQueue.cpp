// SPDX-License-Identifier: Apache-2.0
#include <Pace/Distributed/AdmissionQueue.hpp>

#include <algorithm>
#include <ranges>
#include <utility>

namespace Pace::Distributed
{

namespace
{

    /// @return a - b, or zero when b exceeds a.
    template <typename T>
    constexpr T Saturating(T a, T b) noexcept
    {
        return a > b ? static_cast<T>(a - b) : T {};
    }

} // namespace

AdmissionQueue::AdmissionQueue(core::platform::IClock& clock,
                               PeakEstimates& estimates,
                               IPlacementSource const& placement,
                               SharesCache sharesCache):
    _clock { clock },
    _estimates { estimates },
    _sharesCache { sharesCache ? std::move(sharesCache) : SharesCache { std::equal_to<> {} } },
    _placement { placement }
{
}

Ticket AdmissionQueue::Enqueue(QueueRequest request)
{
    auto const ticket = _nextTicket++;
    auto const charged = _estimates.Estimate(request.estimate);
    _queue.push_back(Entry { .ticket = ticket,
                             .request = std::move(request),
                             .chargedBytes = charged,
                             .refusals = 0,
                             .order = static_cast<std::int64_t>(ticket),
                             .enqueuedAt = _clock.now() });
    return ticket;
}

void AdmissionQueue::ReportMachine(MachineId const& machine, MachineReport const& report)
{
    auto& ledger = _ledgers[machine];
    ledger.report = report;
    ++ledger.reports;
    ledger.refused = false;
}

std::size_t AdmissionQueue::Depth() const noexcept
{
    return _queue.size();
}

std::vector<std::pair<MachineId, std::uint64_t>> AdmissionQueue::ChargedByMachine() const
{
    std::vector<std::pair<MachineId, std::uint64_t>> out;
    for (auto const& [machine, ledger]: _ledgers)
        if (ledger.chargedBytes != 0)
            out.emplace_back(machine, ledger.chargedBytes);
    return out;
}

QueueView AdmissionQueue::Snapshot() const
{
    auto view = QueueView { .depth = _queue.size(), .clients = {}, .machines = {} };

    auto const clientOf = [&view](MachineId const& machine, std::string const& tree) -> ClientLoad& {
        auto const found = std::ranges::find_if(
            view.clients, [&](ClientLoad const& load) { return load.machine == machine && load.tree == tree; });
        if (found != view.clients.end())
            return *found;
        return view.clients.emplace_back(ClientLoad { .machine = machine, .tree = tree });
    };
    for (auto const& entry: _queue)
        ++clientOf(entry.request.caller, entry.request.treeLabel).queued;
    for (auto const& [ticket, charge]: _charges)
        ++clientOf(charge.entry.request.caller, charge.entry.request.treeLabel).running;

    for (auto const& [machine, ledger]: _ledgers)
    {
        if (!ledger.report.has_value() && ledger.chargedBytes == 0)
            continue;
        view.machines.push_back(MachineLedgerView {
            .machine = machine,
            .chargedBytes = ledger.chargedBytes,
            .inUseBytes = InUseBytes(ledger),
            .budgetBytes = ledger.report.transform([](MachineReport const& report) { return report.memoryBudgetBytes; }),
            .pressure = ledger.report.transform([](MachineReport const& report) { return report.pressure; }),
            .standing = ledger.report.transform([](MachineReport const& report) { return report.standing; }) });
    }
    return view;
}

TicketView AdmissionQueue::ViewOf(Entry const& entry,
                                  TicketView::State state,
                                  core::platform::SteadyTimePoint now,
                                  std::optional<Placement> placement)
{
    auto const& request = entry.request;
    // A clock read before the stamp (a test moving it backwards) is no time spent, never a negative age.
    auto const age = std::chrono::duration_cast<std::chrono::milliseconds>(
        now < entry.enqueuedAt ? core::platform::SteadyDuration::zero() : now - entry.enqueuedAt);
    return TicketView { .ticket = entry.ticket,
                        .caller = request.caller,
                        .sourcePath = request.estimate.sourcePath,
                        .fingerprint = request.fingerprint,
                        .treeLabel = request.treeLabel,
                        .state = state,
                        .age = age,
                        .placement = std::move(placement) };
}

std::vector<TicketView> AdmissionQueue::Tickets() const
{
    using State = TicketView::State;
    auto const now = _clock.now();
    auto waiting = _stored.size();
    for (auto const& [owner, inflight]: _inflight)
        waiting += inflight.waiters.size();
    std::vector<TicketView> out;
    out.reserve(_queue.size() + waiting + _charges.size());
    for (auto const& entry: _queue)
        out.push_back(ViewOf(entry, State::Queued, now, std::nullopt));
    for (auto const& [owner, inflight]: _inflight)
        for (auto const& waiter: inflight.waiters)
            out.push_back(ViewOf(waiter, State::Waiting, now, std::nullopt));
    for (auto const& woken: _stored)
        out.push_back(ViewOf(woken.entry, State::Waiting, now, std::nullopt));
    for (auto const& [ticket, charge]: _charges)
        out.push_back(ViewOf(charge.entry, State::Running, now, charge.placement));
    return out;
}

std::optional<AdmissionQueue::Charge> AdmissionQueue::Free(Ticket ticket)
{
    auto const found = _charges.find(ticket);
    if (found == _charges.end())
        return std::nullopt;
    auto charge = std::move(found->second);
    _charges.erase(found);
    auto& ledger = _ledgers[charge.machine];
    ledger.chargedBytes = Saturating(ledger.chargedBytes, charge.bytes);
    ledger.chargedSlots = Saturating<std::uint32_t>(ledger.chargedSlots, 1);
    // A report that arrived after the grant counted this compile as held, and max(charged, held) would keep reading
    // it as running until the next one -- under pressure, one compile per report period. Give that back too.
    //
    // The give-back can take a count that was never this compile's, whenever the report arriving after the grant did
    // not yet hold it: one taken before the node RECORDED it (between the grant and the lease being recorded, or the job
    // reaching the worker -- its second preprocess included), or a compile that never started at all (a worker that
    // refused it, which re-parks it at the front through this same free). Then another compile's count is lost. It
    // matters only while the reported held figure EXCEEDS what this ledger charged -- compiles surviving a failover,
    // which the queue never granted -- since otherwise max(charged, held) reads the charge anyway, and it lasts until
    // the next report: fail-open for one report period at most, against fail-closed for every one.
    if (ledger.report.has_value() && charge.reportsAtGrant < ledger.reports)
    {
        ledger.report->heldSlots = Saturating<std::uint32_t>(ledger.report->heldSlots, 1);
        ledger.report->heldBytes = Saturating(ledger.report->heldBytes, charge.bytes);
    }
    return charge;
}

std::vector<AdmissionQueue::Entry> AdmissionQueue::TakeInflight(Ticket owner)
{
    auto const found = _inflight.find(owner);
    if (found == _inflight.end())
        return {};
    auto waiters = std::move(found->second.waiters);
    auto const range = _inflightByKey.equal_range(found->second.cacheKey);
    _inflightByKey.erase(std::ranges::find(range.first, range.second, owner, &decltype(_inflightByKey)::value_type::second));
    _inflight.erase(found);
    return waiters;
}

void AdmissionQueue::Requeue(std::vector<Entry> entries)
{
    for (auto& entry: entries)
    {
        auto const place = std::ranges::find_if(_queue, [&](Entry const& queued) { return queued.order > entry.order; });
        _queue.insert(place, std::move(entry));
    }
}

void AdmissionQueue::Settle(Ticket ticket, Settlement const& settlement)
{
    auto charge = Free(ticket);
    if (!charge)
        return;
    auto waiters = TakeInflight(ticket);

    if (settlement.outcome == SettleOutcome::WorkerRefused)
    {
        auto& entry = charge->entry;
        ++entry.refusals;
        _ledgers[charge->machine].refused = true;
        entry.order = --_frontOrder; // below every key in the queue, the older refusals' included
        _queue.insert(_queue.begin(), std::move(entry));
        Requeue(std::move(waiters));
        return;
    }

    // A killed compile's peak is what it held when it died: a lower bound, folded in as one, so the requeue it is
    // about to make is charged at least that (#1770). Every other outcome's peak is a measurement.
    if (settlement.outcome == SettleOutcome::Killed)
        _estimates.RecordKilled(charge->entry.request.estimate, HeldBound(charge->machine, settlement.peakBytes));
    else if (settlement.peakBytes)
        _estimates.Record(charge->entry.request.estimate, *settlement.peakBytes);

    if (settlement.outcome == SettleOutcome::Stored)
        for (auto& waiter: waiters)
        {
            // Read before the move below; named apart from the parameter, the ticket that was SETTLED.
            auto const waiterTicket = waiter.ticket;
            _stored.push_back(StoredWaiter { .decision = Decision { .ticket = waiterTicket,
                                                                    .kind = GrantKind::Stored,
                                                                    .placement = std::nullopt,
                                                                    .chargedBytes = 0,
                                                                    .ranAlone = false,
                                                                    .neverFits = false },
                                             .entry = std::move(waiter) });
        }
    else
        Requeue(std::move(waiters));
}

std::optional<std::uint64_t> AdmissionQueue::HeldBound(MachineId const& machine,
                                                       std::optional<std::uint64_t> heldBytes) const
{
    // What a killed compile held is a figure a PEER states, and it raises the key's estimate and its source shape's
    // maximum for good. A compile cannot hold more than the machine it ran on lets its compiles hold -- its ceiling is
    // that budget -- so the figure is bounded by the budget that machine last reported: a forged or mistaken trailer can
    // teach at most "as much as that machine could give", which a compile that truly needed more is then killed at
    // again, and compiles here as one killed twice.
    auto const found = _ledgers.find(machine);
    if (found == _ledgers.end())
        return heldBytes;
    auto const budget = found->second.report.transform([](MachineReport const& report) { return report.memoryBudgetBytes; });
    if (!budget.has_value())
        return heldBytes;
    return heldBytes.transform([limit = *budget](std::uint64_t held) { return std::min(held, limit); });
}

void AdmissionQueue::ReturnToFront(Ticket ticket)
{
    auto charge = Free(ticket);
    if (!charge)
        return;
    auto waiters = TakeInflight(ticket);
    auto& entry = charge->entry;
    entry.order = --_frontOrder; // the place a refused ticket takes, without the refusal
    _queue.insert(_queue.begin(), std::move(entry));
    Requeue(std::move(waiters));
}

void AdmissionQueue::Abandon(Ticket ticket)
{
    if (auto const queued = std::ranges::find(_queue, ticket, &Entry::ticket); queued != _queue.end())
    {
        _queue.erase(queued);
        _headTickets.erase(ticket);
        return;
    }
    if (auto const woken =
            std::ranges::find(_stored, ticket, [](StoredWaiter const& waiter) { return waiter.decision.ticket; });
        woken != _stored.end())
    {
        _stored.erase(woken);
        return;
    }
    for (auto& [owner, inflight]: _inflight)
        if (std::erase_if(inflight.waiters, [&](Entry const& waiter) { return waiter.ticket == ticket; }) > 0)
            return;

    auto charge = Free(ticket);
    if (!charge)
        return;
    _estimates.RecordKilled(charge->entry.request.estimate);
    Requeue(TakeInflight(ticket));
}

std::vector<Ticket> AdmissionQueue::LoseLeadership()
{
    std::vector<Ticket> parked;
    parked.reserve(_queue.size() + _stored.size());
    for (auto const& entry: _queue)
        parked.push_back(entry.ticket);
    for (auto const& woken: _stored)
        parked.push_back(woken.decision.ticket);
    for (auto const& [owner, inflight]: _inflight)
        for (auto const& waiter: inflight.waiters)
            parked.push_back(waiter.ticket);
    std::ranges::sort(parked);

    _queue.clear();
    _stored.clear();
    _inflight.clear();
    _inflightByKey.clear();
    _headTickets.clear();
    for (auto& [machine, ledger]: _ledgers)
        ledger.report.reset();
    return parked;
}

std::uint64_t AdmissionQueue::InUseBytes(Ledger const& ledger) noexcept
{
    return std::max(ledger.chargedBytes, ledger.report.has_value() ? ledger.report->heldBytes : std::uint64_t {});
}

std::uint64_t AdmissionQueue::BudgetOf(Ledger const& ledger) noexcept
{
    return ledger.report.has_value() ? ledger.report->memoryBudgetBytes : std::uint64_t {};
}

AdmissionQueue::Room AdmissionQueue::RoomOn(MachineId const& machine, Reserved const& hold) const
{
    auto const& ledger = _ledgers.at(machine);
    if (!ledger.report.has_value())
        return Room {}; // unreported: nothing may be placed here
    auto const& report = *ledger.report;
    Room room;
    room.usedBytes = InUseBytes(ledger);
    room.usedSlots = std::max(ledger.chargedSlots, report.heldSlots);
    room.freeBytes = Saturating(Saturating(report.memoryBudgetBytes, room.usedBytes), hold.bytes);
    // A machine running an over-budget compile has nothing left for anybody.
    room.freeSlots =
        room.usedBytes > report.memoryBudgetBytes ? 0U : Saturating(Saturating(report.slots, room.usedSlots), hold.slots);
    return room;
}

bool AdmissionQueue::BarredWhilePressed(MachineId const& machine, bool placed, std::uint64_t chargedBytes) const
{
    auto const& report = _ledgers.at(machine).report;
    return report.has_value() && report->pressure != PressureLevel::Calm
           && (placed || chargedBytes > report->memoryBudgetBytes);
}

bool AdmissionQueue::AdmitsWhilePressed(MachineId const& machine,
                                        bool placed,
                                        std::uint64_t chargedBytes,
                                        bool idleOrFits) const
{
    auto const& report = _ledgers.at(machine).report;
    return report.has_value() && report->slots > 0 && !BarredWhilePressed(machine, placed, chargedBytes) && idleOrFits;
}

bool AdmissionQueue::JoinedInflight(Entry& entry)
{
    auto const& request = entry.request;
    if (!request.storable || request.estimate.cacheKey.empty())
        return false;
    auto const [first, last] = _inflightByKey.equal_range(request.estimate.cacheKey);
    auto const owner = std::ranges::find_if(
        first, last, [&](auto const& item) { return _sharesCache(_inflight.at(item.second).machine, request.caller); });
    if (owner == last)
        return false;
    _inflight.at(owner->second).waiters.push_back(std::move(entry));
    return true;
}

std::vector<Decision> AdmissionQueue::Pump(std::size_t atMost)
{
    /// A machine an entry may run on; `placement` is engaged for a worker.
    struct Target
    {
        MachineId machine;
        std::optional<Placement> placement;
    };

    std::vector<Decision> decisions;
    decisions.reserve(_stored.size());
    for (auto& woken: std::exchange(_stored, {}))
        decisions.push_back(std::move(woken.decision));
    std::vector<Entry> remaining;
    std::unordered_map<MachineId, Reserved> reserved;
    std::unordered_set<MachineId> claimed; // machines whose head was already found this pump
    std::unordered_set<Ticket> heads;

    auto const reported = [this](MachineId const& machine) {
        auto const found = _ledgers.find(machine);
        return found != _ledgers.end() && found->second.report.has_value() && !found->second.refused;
    };

    std::size_t charged = 0;
    for (auto& entry: _queue)
    {
        if (charged == atMost)
        {
            // Not looked at, so nothing is known against its place: a head stays one, or stopping early would
            // cost it the memory it has been holding back.
            if (_headTickets.contains(entry.ticket))
                heads.insert(entry.ticket);
            remaining.push_back(std::move(entry));
            continue;
        }
        if (JoinedInflight(entry))
            continue;
        auto const& request = entry.request;

        // Reported candidates in placement order, then the caller: the CPU never idles while the
        // caller has room. Never a worker on the caller's own machine: that is the local compile again, plus a
        // second preprocess and a loopback transfer (#1745).
        //
        // A compile killed for memory and asked for again (#1770) is no target for a machine whose CONFIGURED budget
        // is below its estimate: there the compile ceiling is the budget, and running it alone would be the next
        // kill. When every reported machine it could run on is such a machine, its caller included, none ever will
        // hold it -- it runs alone on the caller, outside the ceiling (`neverFits`). A budget the pressure allowance
        // holds down says nothing of the configured one, so it is waited for rather than ruled out.
        auto const afterKill = request.origin == AskOrigin::AfterKill;
        auto const neverHolds = [&](MachineId const& machine) {
            auto const& report = *_ledgers.at(machine).report;
            return afterKill && report.standing == BudgetStanding::Configured
                   && entry.chargedBytes > report.memoryBudgetBytes;
        };
        std::vector<Target> targets;
        if (request.kind == AdmitKind::Dispatchable && entry.refusals < MaxWorkerRefusals)
            for (auto& placement: _placement.Candidates(request.fingerprint, request.excluded))
                if (placement.machine != request.caller && reported(placement.machine) && !neverHolds(placement.machine))
                    targets.push_back(Target { .machine = placement.machine, .placement = std::move(placement) });
        auto const neverFits = afterKill && targets.empty() && reported(request.caller) && neverHolds(request.caller);
        if (reported(request.caller) && (neverFits || !neverHolds(request.caller)))
            targets.push_back(Target { .machine = request.caller, .placement = std::nullopt });

        auto const granted = std::ranges::find_if(targets, [&](Target const& target) {
            auto const& report = *_ledgers.at(target.machine).report;
            auto const& hold = reserved[target.machine];
            auto const room = RoomOn(target.machine, hold);
            // Nothing of the fleet runs on it, and nothing older is reserved there.
            auto const idle = room.usedBytes == 0 && room.usedSlots == 0 && hold.bytes == 0 && hold.slots == 0;
            // A machine under memory pressure takes no other machine's work, and its own only within what it reports:
            // the governor's allowance for the bytes, and for the slots the share its stall still admits
            // (`PressureAdmissionTiers` on the node), so a modest stall slows the machine down rather than holding it
            // to one compile while the rest of its build waits and its CPU idles. Yield and Shed are one answer here --
            // only the node's governor tells them apart, by killing past that share under Shed.
            //
            // Idle, it still runs its OWN next compile within the budget it reports (under pressure its allowance,
            // floored at one default estimate for exactly this compile), whatever its slots say. PSI is the host's --
            // another cgroup stalling at its own `memory.max` raises it as surely as a shortage does -- so waiting
            // relieves nothing and lasts as long as the pressure does: a build on that machine never ended
            // (dist-compile-e2e's case 9).
            auto const fitsRoom = room.freeBytes >= entry.chargedBytes && room.freeSlots >= 1;
            if (report.pressure != PressureLevel::Calm)
                return AdmitsWhilePressed(
                    target.machine, target.placement.has_value(), entry.chargedBytes, idle || fitsRoom);
            if (entry.chargedBytes > report.memoryBudgetBytes)
                // Run alone only on a budget that is the machine's configured one. One the pressure allowance holds
                // down is what fit beside something else when pressure ended, and a compile past it is the one the
                // ceiling kills -- then re-admitted, killed again, for as long as the ramp takes (C3).
                return report.standing == BudgetStanding::Configured && report.slots > 0 && idle;
            return fitsRoom;
        });

        if (granted != targets.end())
        {
            auto& ledger = _ledgers.at(granted->machine);
            ledger.chargedBytes += entry.chargedBytes;
            ledger.chargedSlots += 1;
            auto const ticket = entry.ticket;
            auto const chargedBytes = entry.chargedBytes;
            if (request.storable && !request.estimate.cacheKey.empty())
            {
                _inflight.emplace(
                    ticket, Inflight { .cacheKey = request.estimate.cacheKey, .machine = request.caller, .waiters = {} });
                _inflightByKey.emplace(request.estimate.cacheKey, ticket);
            }
            _charges.emplace(ticket,
                             Charge { .machine = granted->machine,
                                      .bytes = chargedBytes,
                                      .entry = std::move(entry),
                                      .placement = granted->placement,
                                      .reportsAtGrant = ledger.reports });
            decisions.push_back(Decision {
                .ticket = ticket,
                .kind = granted->placement.has_value() ? GrantKind::Worker : GrantKind::Local,
                .placement = granted->placement,
                .chargedBytes = chargedBytes,
                .ranAlone = chargedBytes > BudgetOf(ledger),
                .neverFits = neverFits,
            });
            ++charged;
            continue;
        }

        // Blocked everywhere. On each machine of its target set where nothing older is blocked it
        // is the head; having been head across a pump already, it holds back everything free there.
        auto const wasHead = _headTickets.contains(entry.ticket);
        for (auto const& target: targets)
        {
            // What can never run on a pressed machine -- another machine's work, or a compile larger than its budget --
            // is never its head and reserves nothing there: that hold would keep the machine from ever being idle, so
            // the one compile it may still run, its own, would wait for as long as this one stays blocked.
            if (BarredWhilePressed(target.machine, target.placement.has_value(), entry.chargedBytes))
                continue;
            if (!claimed.insert(target.machine).second)
                continue;
            heads.insert(entry.ticket);
            if (!wasHead)
                continue;
            auto const& ledger = _ledgers.at(target.machine);
            auto const budget = BudgetOf(ledger);
            auto const alone = entry.chargedBytes > budget;
            // Draining a machine for a compile that may not run alone there is no wait at all: its budget is held by
            // the pressure allowance and only the ramp ends that. Smaller compiles keep the machine until then.
            if (alone && ledger.report.has_value() && ledger.report->standing == BudgetStanding::HeldByAllowance)
                continue;
            auto& hold = reserved[target.machine];
            auto const room = RoomOn(target.machine, hold);
            hold.bytes += std::min({ entry.chargedBytes, budget, room.freeBytes });
            hold.slots += alone ? room.freeSlots : std::min<std::uint32_t>(1, room.freeSlots);
        }
        remaining.push_back(std::move(entry));
    }

    _queue = std::move(remaining);
    _headTickets = std::move(heads);
    return decisions;
}

} // namespace Pace::Distributed
