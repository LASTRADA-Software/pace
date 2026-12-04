// SPDX-License-Identifier: Apache-2.0
#include "MachineBudget.hpp"
#include "NodeAnnounce.hpp"
#include "PressureGovernor.hpp"

#include <algorithm>
#include <format>
#include <iterator>
#include <string>
#include <string_view>

namespace Pace::Node
{

namespace
{
    namespace Wire = Pace::CompileCacheWire;

    /// The subject a budget refusal is filed under in `SchedulerReachability`, so a scheduler that
    /// records this machine's presence and refuses its budget is two setbacks and not one.
    constexpr std::string_view BudgetSubject = "machine-budget";

    /// What this machine's compiles may be charged when the operator named nothing.
    /// @param cfg The parsed configuration.
    /// @param capacity What this machine is.
    /// @return 75% of what is left after the node's own reserve, never below the default estimate.
    [[nodiscard]] std::uint64_t DerivedBudgetOf(NodeConfig const& cfg, Distributed::NodeCapacity const& capacity) noexcept
    {
        auto const reserved = std::min(capacity.reservedMemoryBytes, capacity.totalMemoryBytes);
        auto const usable = capacity.totalMemoryBytes - reserved;
        // Divided before multiplied would round a small machine to nothing; the product cannot wrap, for
        // a machine's memory is far below 2^64 / 100.
        return std::max(usable * MachineBudgetSharePercent / 100, CompileEstimateDefaultOf(cfg));
    }

    /// The budget this machine reports: typed or derived, and never above a typed compile ceiling (C3), so
    /// the queue never admits what the ceiling will kill.
    /// @param cfg The parsed configuration.
    /// @param capacity What this machine is.
    /// @return The budget in bytes.
    [[nodiscard]] std::uint64_t BudgetOf(NodeConfig const& cfg, Distributed::NodeCapacity const& capacity) noexcept
    {
        auto const budget = cfg.machineMemoryBudgetBytes.value_or(DerivedBudgetOf(cfg, capacity));
        return std::min(budget, cfg.compileMemoryLimitBytes.value_or(budget));
    }

    /// The report's half of the round: say it on one connection.
    class BudgetAnnouncement final: public IAnnouncement
    {
      public:
        BudgetAnnouncement(Wire::MachineBudgetReport const& report,
                           ILogger& logger,
                           SchedulerReachability& reachability) noexcept:
            _report { report },
            _logger { logger },
            _reachability { reachability }
        {
        }

        [[nodiscard]] AnnounceOutcome Attempt(core::net::ISocket& client, std::string_view endpoint) override
        {
            auto const sent = Cc::SendMachineBudget(client, _report);
            if (sent.has_value())
            {
                _accepted = true;
                if (auto const back = _reachability.Succeeded(AnnounceStage::Announcement, endpoint, BudgetSubject);
                    back.has_value())
                    _logger.Log(back->level, back->message);
                return AnnounceOutcome { .accepted = 1, .leader = std::nullopt };
            }

            // A refusal naming a LEADER is the redirect this round follows at once, not a setback:
            // Debug, and never the tracker, or every election spends a scheduler's Warn.
            if (sent.error().leader.has_value())
            {
                auto const reason = std::string_view { sent.error().reason };
                _logger.Log(LogLevel::Debug,
                            std::vformat(SchedulerOutcomeRowOf(SchedulerOutcome::BudgetRefused).failure,
                                         std::make_format_args(endpoint, BudgetSubject, reason)));
            }
            else
            {
                // A stall or a lost peer after the socket connected is this scheduler being
                // unreachable, not a refusal of the budget: `PresenceAnnouncement`'s split, for its reason.
                auto const outcome = sent.error().kind == Cc::AnnounceRefusalKind::Transport
                                         ? SchedulerOutcome::Unreachable
                                         : SchedulerOutcome::BudgetRefused;
                auto const said = _reachability.Failed(
                    outcome,
                    SchedulerFailure { .endpoint = endpoint, .subject = BudgetSubject, .reason = sent.error().reason });
                _logger.Log(said.level, said.message);
            }
            return AnnounceOutcome { .accepted = 0, .leader = sent.error().leader };
        }

        /// @return Whether a scheduler recorded the report.
        [[nodiscard]] bool Accepted() const noexcept
        {
            return _accepted;
        }

      private:
        Wire::MachineBudgetReport const& _report;
        ILogger& _logger;
        SchedulerReachability& _reachability;
        bool _accepted = false;
    };
} // namespace

std::uint64_t CompileCeilingOf(NodeConfig const& cfg, Distributed::NodeCapacity const& capacity) noexcept
{
    return cfg.compileMemoryLimitBytes.value_or(BudgetOf(cfg, capacity));
}

std::uint32_t MachineSlotsOf(NodeConfig const& cfg, Distributed::NodeCapacity const& capacity) noexcept
{
    // Zero cores is "did not say", and one is the answer `OfferableSlots` gives for it: a machine
    // that reports no slot is one the queue could never run a compile on.
    return std::max<std::uint32_t>(cfg.machineSlots.value_or(capacity.logicalCores), 1);
}

Distributed::MachineReport MachineBudgetOf(NodeConfig const& cfg,
                                           Distributed::NodeCapacity const& capacity,
                                           HeldCharges const& held,
                                           MachinePressure const& pressure) noexcept
{
    auto const budget = BudgetOf(cfg, capacity);
    // Never above the configured budget: the allowance only ever lowers it.
    auto const reported = std::min(budget, pressure.allowanceBytes.value_or(budget));
    return Distributed::MachineReport {
        .memoryBudgetBytes = reported,
        // Scaled to what the pressure still admits; a calm machine's percentage is all of them.
        .slots = AdmittedSlots(MachineSlotsOf(cfg, capacity), pressure.admissionPercent),
        .heldSlots = held.slots,
        .heldBytes = held.bytes,
        .pressure = pressure.level,
        // Configured only once the CEILING is: a typed `--compile-memory-limit` above the budget leaves a ramping
        // allowance between the two, reporting the whole budget while `compiles/memory.max` still sits below the
        // limit -- and a compile run alone there would meet that lower ceiling. Any allowance at all is a held one.
        .standing = pressure.allowanceBytes.has_value() ? Distributed::BudgetStanding::HeldByAllowance
                                                        : Distributed::BudgetStanding::Configured,
    };
}

std::optional<MachinePressure> PublishedPressure::Current() const
{
    auto const guard = std::scoped_lock { _mutex };
    return _pressure;
}

void PublishedPressure::Publish(MachinePressure const& pressure)
{
    auto const guard = std::scoped_lock { _mutex };
    _pressure = pressure;
}

void MeasuredPeaks::OnPeak(Wire::EstimateKeyFields const& key, std::uint64_t peakBytes)
{
    if (key.cacheKey.empty() || key.cacheKey.size() > Wire::MaxLeaseKeyBytes
        || key.sourcePath.size() > Wire::MaxAdmitPathBytes
        || key.compilerIdentity.size() > Wire::MaxToolchainFingerprintBytes)
        return;
    auto const guard = std::scoped_lock { _mutex };
    // One entry per key, and the newest figure, at the newest position.
    std::erase_if(_peaks, [&key](MeasuredPeak const& held) { return held.first == key; });
    _peaks.emplace_back(key, peakBytes);
    Trim();
}

std::vector<MeasuredPeak> MeasuredPeaks::Take()
{
    auto const guard = std::scoped_lock { _mutex };
    return std::exchange(_peaks, {});
}

void MeasuredPeaks::Restore(std::vector<MeasuredPeak> undelivered)
{
    auto const guard = std::scoped_lock { _mutex };
    // What was measured since is newer than anything that failed to go: keep it, and drop the
    // undelivered figure of a key that has one.
    std::erase_if(undelivered, [this](MeasuredPeak const& old) {
        return std::ranges::any_of(_peaks, [&old](MeasuredPeak const& now) { return now.first == old.first; });
    });
    _peaks.insert(_peaks.begin(), std::make_move_iterator(undelivered.begin()), std::make_move_iterator(undelivered.end()));
    Trim();
}

void MeasuredPeaks::Trim()
{
    if (_peaks.size() > Wire::MaxMachineBudgetPeaks)
        _peaks.erase(_peaks.begin(), _peaks.end() - static_cast<std::ptrdiff_t>(Wire::MaxMachineBudgetPeaks));
}

Wire::MachineBudgetReport MachineBudgetToWire(Distributed::MachineReport const& report, std::vector<MeasuredPeak> peaks)
{
    return Wire::MachineBudgetReport { .memoryBudgetBytes = report.memoryBudgetBytes,
                                       .slots = report.slots,
                                       .heldSlots = report.heldSlots,
                                       .heldBytes = report.heldBytes,
                                       .peaks = std::move(peaks),
                                       .pressure = report.pressure,
                                       .standing = report.standing };
}

bool SendMachineBudgetOnce(MachineBudgetRound const& round, SchedulerLink& link, IEndpointDialer& dialer)
{
    // Read per round, never captured: what is held is the one figure here that moves between rounds.
    auto taken = round.peaks.Take();
    auto const pressure =
        round.pressure != nullptr ? round.pressure->Current().value_or(MachinePressure {}) : MachinePressure {};
    auto const report = MachineBudgetToWire(MachineBudgetOf(round.cfg, round.capacity, round.held.Held(), pressure), taken);

    BudgetAnnouncement announcement { report, round.logger, round.reachability };
    (void) DialAndAnnounce(link,
                           round.reachability,
                           dialer,
                           round.logger,
                           announcement,
                           AnnounceProof { .prover = round.prover, .subject = BudgetSubject });
    if (!announcement.Accepted())
        // Nobody recorded them: offered again next round rather than lost with the failure.
        round.peaks.Restore(std::move(taken));
    return announcement.Accepted();
}

} // namespace Pace::Node
