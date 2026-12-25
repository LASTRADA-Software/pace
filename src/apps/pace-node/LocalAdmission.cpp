// SPDX-License-Identifier: Apache-2.0
#include "LocalAdmission.hpp"

#include <Pace/Distributed/PeakEstimates.hpp>
#include <Pace/Distributed/SchedulerService.hpp>
#include <Pace/Protocol/AdmitKeepAlive.hpp>
#include <Pace/Protocol/ConnectionScope.hpp>

#include <algorithm>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <core/async/StopToken.hpp>
#include <core/net/InterruptibleSleep.hpp>

namespace Pace::Node
{

namespace
{
    namespace Wire = CompileCacheWire;

    /// The one machine this queue knows. A name for its ledger only: it is never sent anywhere.
    constexpr std::string_view ThisMachine = "this machine";

    /// Nobody else runs anything for this queue.
    class NoPlacements final: public Distributed::IPlacementSource
    {
      public:
        /// @copydoc Distributed::IPlacementSource::Candidates
        [[nodiscard]] std::vector<Distributed::Placement> Candidates(
            std::string_view /*fingerprint*/, std::span<std::string const> /*excluded*/) const override
        {
            return {};
        }
    };

    /// What one parked request waits on.
    struct LocalWaiter
    {
        core::async::StopSource wake;                  ///< Requested when `decision` is set, or the peer left.
        std::optional<Distributed::Decision> decision; ///< Set by the pump that decided it.
        HeldChargeRegistry::Handle charge;             ///< The machine's record of the grant, taken with it.
    };
} // namespace

/// The queue, shared with the parked frames and the holds, which the reactor and the connections may destroy
/// after the `LocalAdmission` that made them.
struct LocalAdmissionCore
{
    LocalAdmissionCore(core::net::EventLoop& eventLoop,
                       IMetricsSink& sink,
                       HeldChargeRegistry& registry,
                       LocalAdmission::MachineReportSource source,
                       std::uint64_t estimateBytes,
                       std::chrono::milliseconds step):
        loop { eventLoop },
        metrics { sink },
        held { registry },
        report { std::move(source) },
        recheck { step },
        estimates { estimateBytes, Distributed::AdmissionEstimateCapacity },
        queue { eventLoop.clock(), estimates, placements }
    {
    }

    /// Admit whatever fits now, and wake whoever was decided.
    void Pump()
    {
        if (!report)
            return; // Detached: what the source reads may be gone.
        std::vector<core::async::StopSource> wakes;
        auto granted = true;
        while (granted)
        {
            granted = false;
            queue.ReportMachine(std::string { ThisMachine }, report());
            for (auto& decision: queue.Pump(1))
            {
                granted = granted || decision.kind != Wire::GrantKind::Stored;
                // A waiter is registered with its ticket and forgotten with it (`LocalTicket`).
                auto& waiter = *waiters.at(decision.ticket);
                if (decision.kind != Wire::GrantKind::Stored)
                    waiter.charge = held.Hold(decision.chargedBytes);
                waiter.decision = std::move(decision);
                wakes.push_back(waiter.wake);
            }
        }
        // Last: a stop runs the park's cancellation on this thread.
        for (auto& wake: wakes)
            wake.request_stop();
    }

    core::net::EventLoop& loop;
    IMetricsSink& metrics;
    HeldChargeRegistry& held;
    LocalAdmission::MachineReportSource report; ///< Empty once detached.
    std::chrono::milliseconds recheck;
    NoPlacements placements;
    Distributed::PeakEstimates estimates;
    Distributed::AdmissionQueue queue;
    std::unordered_map<Distributed::Ticket, std::shared_ptr<LocalWaiter>> waiters;
};

namespace
{
    /// Owns a ticket while its request is parked: gives it up unless a hold took it over, on every way a
    /// parked frame ends, a reactor torn down with it among them.
    class LocalTicket
    {
      public:
        /// @param core The shared state.
        /// @param request What to queue.
        LocalTicket(std::shared_ptr<LocalAdmissionCore> core, Distributed::QueueRequest request):
            _core { std::move(core) },
            _ticket { _core->queue.Enqueue(std::move(request)) },
            _waiter { std::make_shared<LocalWaiter>() }
        {
            _core->waiters.emplace(_ticket, _waiter);
        }

        LocalTicket(LocalTicket const&) = delete;
        LocalTicket& operator=(LocalTicket const&) = delete;
        LocalTicket(LocalTicket&&) = delete;
        LocalTicket& operator=(LocalTicket&&) = delete;

        ~LocalTicket()
        {
            _core->waiters.erase(_ticket);
            if (_done)
                return;
            _waiter->charge = HeldChargeRegistry::Handle {};
            _core->queue.Abandon(_ticket);
            _core->Pump();
        }

        /// @return What the request waits on.
        [[nodiscard]] LocalWaiter& Waiter() const noexcept
        {
            return *_waiter;
        }

        /// @return The ticket.
        [[nodiscard]] Distributed::Ticket Id() const noexcept
        {
            return _ticket;
        }

        /// Nothing is left to give up: a hold owns the ticket, or it was answered `Stored`.
        void Done() noexcept
        {
            _done = true;
        }

      private:
        std::shared_ptr<LocalAdmissionCore> _core;
        Distributed::Ticket _ticket;
        std::shared_ptr<LocalWaiter> _waiter;
        bool _done { false };
    };

    /// A grant of this machine's own queue, held on its connection until the settle or the close.
    class LocalHold final: public IConnectionHold
    {
      public:
        /// @param core The shared state.
        /// @param ticket The granted ticket.
        /// @param charge The machine's record of it.
        LocalHold(std::shared_ptr<LocalAdmissionCore> core,
                  Distributed::Ticket ticket,
                  HeldChargeRegistry::Handle charge) noexcept:
            _core { std::move(core) },
            _ticket { ticket },
            _charge { std::move(charge) }
        {
        }

        LocalHold(LocalHold const&) = delete;
        LocalHold& operator=(LocalHold const&) = delete;
        LocalHold(LocalHold&&) = delete;
        LocalHold& operator=(LocalHold&&) = delete;

        /// Abandons a grant nobody settled: the launcher went away, or sent another frame.
        ~LocalHold() override
        {
            if (_core == nullptr)
                return;
            _charge = HeldChargeRegistry::Handle {};
            _core->queue.Abandon(_ticket);
            _core->Pump();
        }

        /// @copydoc IConnectionHold::SurvivesFrame
        [[nodiscard]] bool SurvivesFrame(std::uint8_t opRaw) const noexcept override
        {
            return opRaw == static_cast<std::uint8_t>(Wire::Op::Settle);
        }

        /// @copydoc IConnectionHold::IdleWindow
        /// As long as a granted compile may run, as the leader's own hold.
        [[nodiscard]] std::chrono::milliseconds IdleWindow() const noexcept override
        {
            return Wire::MaxCompileLeaseLifetime;
        }

        /// @copydoc IConnectionHold::KeepAlive
        [[nodiscard]] std::optional<core::net::KeepAliveSettings> KeepAlive() const noexcept override
        {
            return AdmitKeepAliveProbe;
        }

        /// The compile ended: give back what it held and admit whoever waited for it.
        /// @param settlement How it ended.
        void Settle(Distributed::Settlement const& settlement)
        {
            auto const core = std::exchange(_core, nullptr);
            _charge = HeldChargeRegistry::Handle {};
            core->queue.Settle(_ticket, settlement);
            core->Pump();
        }

      private:
        std::shared_ptr<LocalAdmissionCore> _core; ///< Null once settled.
        Distributed::Ticket _ticket;
        HeldChargeRegistry::Handle _charge;
    };

    /// Why the compile runs here, as the launcher is told. The leader's order (`SchedulerAdmission.cpp`): what
    /// decides where in relation to the ceiling it runs comes before what explains a missing dispatch.
    /// @param kind What was asked for.
    /// @param decision The grant.
    /// @return The reason.
    [[nodiscard]] Wire::LocalGrantReason ReasonOf(Wire::AdmitKind kind, Distributed::Decision const& decision) noexcept
    {
        if (decision.kind != Wire::GrantKind::Local)
            return Wire::LocalGrantReason::Asked;
        if (decision.neverFits)
            return Wire::LocalGrantReason::NeverFits;
        if (kind == Wire::AdmitKind::Dispatchable)
            return Wire::LocalGrantReason::NoFleetQueue;
        return decision.ranAlone ? Wire::LocalGrantReason::RunsAlone : Wire::LocalGrantReason::Asked;
    }
} // namespace

LocalAdmission::LocalAdmission(core::net::EventLoop& loop,
                               IMetricsSink& metrics,
                               HeldChargeRegistry& held,
                               MachineReportSource report,
                               std::uint64_t estimateBytes,
                               std::chrono::milliseconds recheck):
    _core { std::make_shared<LocalAdmissionCore>(loop, metrics, held, std::move(report), estimateBytes, recheck) }
{
}

LocalAdmission::~LocalAdmission()
{
    _core->report = nullptr;
}

core::async::Task<LocalAdmissionResult> LocalAdmission::Admit(Wire::AdmitRequestFields request,
                                                              Wire::WireVersion askerVersion,
                                                              std::shared_ptr<ConnectionScope> scope,
                                                              std::function<bool()> leaderReturned)
{
    auto const core = _core;
    auto const kind = request.kind;
    auto const began = core->loop.clock().now();
    LocalTicket ticket { core,
                         Distributed::QueueRequest { .kind = kind,
                                                     .caller = std::string { ThisMachine },
                                                     .fingerprint = request.fingerprint,
                                                     .estimate = { .cacheKey = std::move(request.cacheKey),
                                                                   .sourcePath = std::move(request.sourcePath),
                                                                   .compilerIdentity = std::move(request.fingerprint) },
                                                     .storable = request.storable,
                                                     .treeLabel = std::move(request.treeLabel),
                                                     .excluded = {},
                                                     .origin = request.origin } };
    core->Pump();

    auto& waiter = ticket.Waiter();
    core::async::StopCallback const onGone { scope->PeerGone(), [&waiter] { waiter.wake.request_stop(); } };
    while (!waiter.decision.has_value())
    {
        if (scope->PeerGone().stop_requested())
            co_return LocalAdmissionResult { .end = LocalAdmissionEnd::PeerGone, .grant = {} };
        if (leaderReturned())
            co_return LocalAdmissionResult { .end = LocalAdmissionEnd::LeaderReturned, .grant = {} };
        // In steps, for the reason the leader's own park is (`AdmissionResponder`), and because two of the
        // things waited for announce themselves to nobody here (`DefaultRecheck`).
        (void) co_await core::net::interruptibleSleepUntil(
            &core->loop, waiter.wake.get_token(), core->loop.clock().now() + core->recheck);
        if (!waiter.decision.has_value())
            core->Pump();
    }
    // Decided, and the launcher left in the same breath: the charge is nobody's, so `ticket` gives it back.
    if (scope->PeerGone().stop_requested())
        co_return LocalAdmissionResult { .end = LocalAdmissionEnd::PeerGone, .grant = {} };

    auto const& decision = *waiter.decision;
    core->metrics.Increment(IMetricsSink::Counter::AdmissionAnsweredHere);
    auto const queued = std::chrono::duration_cast<std::chrono::milliseconds>(core->loop.clock().now() - began);
    auto grant = Wire::EncodeAdmitGrant(
        Wire::AdmitGrant { .kind = decision.kind,
                           .endpoint = {},
                           .leaseToken = {},
                           .workerCodecs = {},
                           .chargedBytes = decision.chargedBytes,
                           .queuedMs = static_cast<std::uint64_t>(std::max<std::int64_t>(0, queued.count())),
                           .lifetime = {},
                           .workerKey = {},
                           .reason = ReasonOf(kind, decision),
                           .dialHint = {} });
    if (decision.kind != Wire::GrantKind::Stored)
        scope->Hold(std::make_unique<LocalHold>(core, ticket.Id(), std::move(waiter.charge)));
    ticket.Done();
    co_return LocalAdmissionResult { .end = LocalAdmissionEnd::Granted, .grant = Wire::AdmitGrantAt(grant, askerVersion) };
}

bool LocalAdmission::Holds(ConnectionScope const& scope) noexcept
{
    return dynamic_cast<LocalHold const*>(scope.Held()) != nullptr;
}

void LocalAdmission::Settle(ConnectionScope& scope, Wire::SettleRequest const& request)
{
    auto const taken = scope.TakeHold();
    if (auto* const hold = dynamic_cast<LocalHold*>(taken.get()); hold != nullptr)
        hold->Settle(Distributed::Settlement { .outcome = request.outcome == Wire::SettleOutcome::WorkerRefused
                                                              ? Wire::SettleOutcome::NotStored
                                                              : request.outcome,
                                               .peakBytes = request.peakBytes });
}

} // namespace Pace::Node
