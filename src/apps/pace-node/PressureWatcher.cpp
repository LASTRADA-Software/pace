// SPDX-License-Identifier: Apache-2.0
#include "CacheTier.hpp"
#include "LiveNodeConfig.hpp"
#include "NodePresenceTier.hpp"
#include "PressureWatcher.hpp"

#include <Pace/Core/EnumTable.hpp>
#include <Pace/Distributed/NodePolicy.hpp>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <format>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

namespace Pace::Node
{

namespace
{
    /// Each exit threshold as a share of its entry, the defaults' own proportions: yield 10 -> 5, shed 5 -> 1.
    constexpr double YieldExitShare = 0.5;
    constexpr double ShedExitShare = 0.2;

    /// One level's two counters, its time and its entries -- absent for `Calm`, which is the rest of the time and has
    /// no row of its own. What a level is CALLED is not here: a log line and the condition's detail spell it as the
    /// fleet page does, through `Distributed::PressureLevelTable` (#1771), so one machine is never `yield` in its own
    /// log and `yielding` on the leader's page.
    struct PressureCounterRow
    {
        PressureLevel level;                          ///< The enumerator this row describes.
        std::optional<IMetricsSink::Counter> seconds; ///< Whole seconds held.
        std::optional<IMetricsSink::Counter> entries; ///< Times entered.
    };

    /// Every level, in enumerator order.
    constexpr EnumTable<PressureLevel, PressureCounterRow> PressureCounterTable { {
        { .level = PressureLevel::Calm, .seconds = std::nullopt, .entries = std::nullopt },
        { .level = PressureLevel::Yield,
          .seconds = IMetricsSink::Counter::NodeMemoryPressureYieldSeconds,
          .entries = IMetricsSink::Counter::NodeMemoryPressureYieldEntries },
        { .level = PressureLevel::Shed,
          .seconds = IMetricsSink::Counter::NodeMemoryPressureShedSeconds,
          .entries = IMetricsSink::Counter::NodeMemoryPressureShedEntries },
    } };
    static_assert(RowsInEnumeratorOrder(PressureCounterTable, &PressureCounterRow::level),
                  "PressureCounterTable must hold one row per PressureLevel, in enumerator order");

    /// @return @p level's row.
    [[nodiscard]] PressureCounterRow const& RowOf(PressureLevel level) noexcept
    {
        return PressureCounterTable[static_cast<std::size_t>(level)];
    }

    /// @return What a report calls @p level, the fleet page's word.
    [[nodiscard]] std::string_view NameOf(PressureLevel level) noexcept
    {
        return Distributed::TraitsFor(level).name;
    }

    /// How a threshold is said: a disabled one is "never", not the `inf%` its value would print as.
    /// @param relation How the figure relates to the threshold ("above", "at").
    /// @param threshold The threshold.
    /// @return The phrase.
    [[nodiscard]] std::string ThresholdText(std::string_view relation, double threshold)
    {
        return std::isinf(threshold) ? std::string { "never" } : std::format("{} {}%", relation, threshold);
    }

    /// A configured percentage as a threshold: zero turns the level off.
    /// @param percent The flag's value.
    /// @return The threshold.
    [[nodiscard]] double ThresholdOf(std::uint32_t percent) noexcept
    {
        return percent == 0 ? DisabledPressureThreshold : static_cast<double>(percent);
    }
} // namespace

PressureThresholds MemoryPressureThresholdsOf(NodeConfig const& cfg) noexcept
{
    auto thresholds = PressureThresholds {};
    thresholds.yieldEnter = ThresholdOf(cfg.memoryPressureYieldPercent.value_or(DefaultPressureYieldPercent));
    thresholds.yieldExit = thresholds.yieldEnter * YieldExitShare;
    thresholds.shedEnter = ThresholdOf(cfg.memoryPressureShedPercent.value_or(DefaultPressureShedPercent));
    thresholds.shedExit = thresholds.shedEnter * ShedExitShare;
    return thresholds;
}

LivePressureSettings::LivePressureSettings(INodeConfigSource const& inForce, INodeCapacitySource const& capacity) noexcept:
    _inForce { inForce },
    _capacity { capacity }
{
}

PressureSettings LivePressureSettings::Current() const
{
    auto const cfg = _inForce.Current();
    return PressureSettings { .thresholds = MemoryPressureThresholdsOf(cfg),
                              .configuredBytes = CompileCeilingOf(cfg, _capacity.Current()),
                              .floorBytes = CompileEstimateDefaultOf(cfg),
                              .machineSlots = MachineSlotsOf(cfg, _capacity.Current()) };
}

PressureWatcher::PressureWatcher(PressureWatcherParts parts):
    _source { std::move(parts.source) },
    _settings { parts.settings },
    _ceiling { parts.ceiling },
    _killer { parts.killer },
    _held { parts.held },
    _published { parts.published },
    _wake { parts.wake },
    _conditions { parts.conditions },
    _metrics { parts.metrics },
    _logger { parts.logger },
    _clock { parts.clock },
    _poll { parts.poll },
    _platformHasPsi { parts.platformHasPsi },
    _applied { _settings.Current() },
    _governor { _applied.thresholds, _applied.configuredBytes, _applied.floorBytes, _applied.machineSlots, _clock },
    _counted { _clock.now() }
{
}

PressureWatcher::~PressureWatcher()
{
    Stop();
}

std::expected<void, std::string> PressureWatcher::Start(bool launch)
{
    // A stated no-op, said once at Info: a platform with no PSI, or a kernel that offers none, is a machine this
    // node runs on as designed rather than a fault -- the condition says it was not evaluated, and why.
    auto const unwatched = [this](std::string reason) -> std::expected<void, std::string> {
        _logger.Logf(LogLevel::Info,
                     "memory pressure is not watched: {}; this node does not yield or shed its compiles when the "
                     "machine runs short of memory",
                     reason);
        _conditions.NotEvaluated(NodeCondition::MemoryPressureShedding, reason);
        return std::unexpected { std::move(reason) };
    };
    if (!_platformHasPsi)
        return unwatched("this platform has no memory pressure stall information (PSI is Linux's)");
    if (auto const first = _source->Sample(); !first.has_value())
        return unwatched(std::format("the kernel offers no memory pressure stall information here ({})", first.error()));

    _conditions.Clear(NodeCondition::MemoryPressureShedding);
    _published.Publish(MachinePressure { .level = PressureLevel::Calm, .allowanceBytes = std::nullopt });
    _logger.Logf(LogLevel::Info,
                 "memory pressure watched: yields {} (PSI some), sheds {} (PSI full); {}",
                 ThresholdText("above", _applied.thresholds.yieldEnter),
                 ThresholdText("at", _applied.thresholds.shedEnter),
                 _ceiling != nullptr
                     ? "a yield holds compiles under what they held, and a shed kills the youngest"
                     : "compiles run in no cgroup of this node's own, so it changes only what this machine reports -- "
                       "no compile is held back by a ceiling or killed");
    _counted = _clock.now();
    if (launch)
        _thread = std::jthread { [this](std::stop_token const& stop) { Loop(stop); } };
    return {};
}

void PressureWatcher::Stop()
{
    if (_thread.joinable())
    {
        _thread.request_stop();
        _thread.join();
    }
}

void PressureWatcher::Loop(std::stop_token const& stop)
{
    // A wait the stop token ends, never a sleep: a SIGTERM must not sit out a poll.
    auto mutex = std::mutex {};
    auto wake = std::condition_variable_any {};
    while (!stop.stop_requested())
    {
        StepOnce();
        auto lock = std::unique_lock { mutex };
        static_cast<void>(wake.wait_for(lock, stop, _poll, [] { return false; }));
    }
}

void PressureWatcher::StepOnce()
{
    CountTime(_clock.now());

    // Read at every sample: both flags reload, and the configured ceiling follows a reload and the cache reserve.
    if (auto const settings = _settings.Current(); settings != _applied)
    {
        if (settings.thresholds != _applied.thresholds)
            _governor.Retune(settings.thresholds);
        if (settings.configuredBytes != _applied.configuredBytes || settings.floorBytes != _applied.floorBytes
            || settings.machineSlots != _applied.machineSlots)
            _governor.Reconfigure(settings.configuredBytes, settings.floorBytes, settings.machineSlots);
        if (settings.configuredBytes != _applied.configuredBytes)
        {
            // A raise an allowance that pressure lowered does not follow at once: say so, since the ceiling and the
            // budget now sit below what the operator just configured for up to ten minutes.
            if (settings.configuredBytes > _applied.configuredBytes && _governor.AllowanceBytes() < settings.configuredBytes)
                _logger.Logf(LogLevel::Info,
                             "the compile ceiling rose to {} bytes, but compiles stay held to {} after memory "
                             "pressure: the allowance grows back toward it by {}% every {} s",
                             settings.configuredBytes,
                             _governor.AllowanceBytes(),
                             settings.thresholds.rampPercent,
                             settings.thresholds.rampInterval.count());
        }
        _applied = settings;
    }

    auto const sample = _source->Sample();
    if (!sample.has_value())
    {
        // Said on the transition, never per sample: the governor holds its level until a sample arrives.
        if (!std::exchange(_sampleFaultSaid, true))
            _logger.Logf(LogLevel::Warn, "memory pressure cannot be read now ({}); holding the level", sample.error());
        return;
    }
    if (std::exchange(_sampleFaultSaid, false))
        _logger.Log(LogLevel::Info, "memory pressure can be read again");
    NoteCompilesFault(sample->compilesFault);
    NoteLimitFault(sample->compilesLimitFault);
    NoteConfinedFault(sample->confinedFault);

    auto const decision = _governor.Step(*sample, HoldingBytes(), _held.Held().slots);
    NoteDiscounted(decision.discounted);
    // Said once, as the verdict turns to one with words: a shed sparing its sole compile is not news each dwell.
    if (decision.shedKill != std::exchange(_shedKill, decision.shedKill))
        if (auto const said = RowOf(decision.shedKill).said; !said.empty())
            _logger.Logf(LogLevel::Info,
                         "memory pressure: {} ({} bytes held, {} allowed)",
                         said,
                         HoldingBytes(),
                         decision.allowanceBytes);
    // Only an allowance pressure LOWERED binds anything; one at the configured value is the configuration, so it is
    // handed on as none and a reload moves the ceiling and the budget at once.
    auto const lowered =
        decision.allowanceBytes < _applied.configuredBytes ? std::optional { decision.allowanceBytes } : std::nullopt;
    if (_ceiling != nullptr && _allowanceWritten != lowered)
    {
        _ceiling->Apply(lowered);
        _allowanceWritten = lowered;
    }
    // A shed with nothing running kills nothing and changes nothing else: the governor asks again next dwell.
    if (decision.killYoungest && _killer != nullptr)
        static_cast<void>(_killer->KillYoungest());
    // Published BEFORE the presence loop is woken, so the round it runs reads the new level.
    _published.Publish(MachinePressure {
        .level = decision.level, .allowanceBytes = lowered, .admissionPercent = decision.admissionPercent });
    if (decision.levelChanged)
        OnLevelChanged(decision, *sample);
    _level = decision.level;
}

void PressureWatcher::NoteCompilesFault(std::optional<std::string> const& fault)
{
    if (fault.has_value() && !_compilesFaultSaid)
    {
        _compilesFaultSaid = true;
        _logger.Logf(LogLevel::Warn,
                     "the compiles' own memory pressure cannot be read ({}), so a stall they cause cannot be told from "
                     "one something else causes: every stall counts as foreign until it can",
                     *fault);
    }
    else if (!fault.has_value() && _compilesFaultSaid)
    {
        _compilesFaultSaid = false;
        _logger.Log(LogLevel::Info, "the compiles' own memory pressure can be read again");
    }
}

void PressureWatcher::NoteLimitFault(std::optional<std::string> const& fault)
{
    if (fault.has_value() && !_limitFaultSaid)
    {
        _limitFaultSaid = true;
        _logger.Logf(LogLevel::Warn,
                     "whether the compiles stand at their own memory ceiling cannot be read ({}), so a stall they carry "
                     "cannot be told from the ceiling working: every stall counts as foreign until it can",
                     *fault);
    }
    else if (!fault.has_value() && _limitFaultSaid)
    {
        _limitFaultSaid = false;
        _logger.Log(LogLevel::Info, "whether the compiles stand at their own memory ceiling can be read again");
    }
}

void PressureWatcher::NoteConfinedFault(std::optional<std::string> const& fault)
{
    if (fault.has_value() && !_confinedFaultSaid)
    {
        _confinedFaultSaid = true;
        _logger.Logf(LogLevel::Warn,
                     "the machine's other cgroups cannot be read ({}), so a stall a cgroup has at its own memory limit "
                     "cannot be told from a shortage: every stall counts as the machine's until they can",
                     *fault);
    }
    else if (!fault.has_value() && _confinedFaultSaid)
    {
        _confinedFaultSaid = false;
        _logger.Log(LogLevel::Info, "the machine's other cgroups can be read again");
    }
}

void PressureWatcher::NoteDiscounted(std::optional<Platform::ConfinedStall> const& discounted)
{
    auto const cgroup = discounted ? std::optional { discounted->cgroup } : std::nullopt;
    if (cgroup == _discountedSaid)
        return;
    if (discounted)
        _logger.Logf(LogLevel::Info,
                     "memory pressure: not counting the stall in {} (some {:.1f}%, full {:.1f}%): it stands at its own "
                     "memory limit, which freeing this machine's memory cannot relieve",
                     discounted->cgroup.generic_string(),
                     discounted->psi.some.avg10,
                     discounted->psi.full ? discounted->psi.full->avg10 : 0.0);
    else
        _logger.Logf(LogLevel::Info,
                     "memory pressure: the stall in {} is counted again: it no longer carries the machine's stall at "
                     "its own memory limit",
                     _discountedSaid->generic_string());
    _discountedSaid = cgroup;
}

void PressureWatcher::CountTime(core::platform::SteadyTimePoint now)
{
    auto const elapsed = now - std::exchange(_counted, now);
    _uncounted += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed);
    auto const whole = std::chrono::duration_cast<std::chrono::seconds>(_uncounted);
    if (whole.count() <= 0)
        return;
    _uncounted -= whole;
    if (auto const counter = RowOf(_level).seconds; counter.has_value())
        _metrics.Increment(*counter, static_cast<std::uint64_t>(whole.count()));
}

void PressureWatcher::OnLevelChanged(GovernorDecision const& decision, Platform::PressureSample const& sample)
{
    if (auto const counter = RowOf(decision.level).entries; counter.has_value())
        _metrics.Increment(*counter);
    // The fleet's queue must hear it within one wait: the report's 20 s cadence is too slow to yield in time.
    _wake.RequestRound(PresenceWakeReason::Pressure);
    auto const full = sample.system.full.has_value() ? sample.system.full->avg10 : 0.0;
    auto const consequence = [&]() -> std::string_view {
        switch (decision.level)
        {
            case PressureLevel::Calm:
                return "compiles are admitted again, and their allowance grows back toward the configured ceiling";
            case PressureLevel::Yield:
                return "no other machine's compile is admitted here, and this machine's own are scaled down with the "
                       "stall";
            case PressureLevel::Shed:
                return _killer != nullptr ? "no other machine's compile is admitted here, this machine's own are scaled "
                                            "down with the stall, and the youngest past that share is killed once per "
                                            "dwell"
                                          : "no other machine's compile is admitted here, and this machine's own are "
                                            "scaled down with the stall; no compile can be killed without a cgroup of "
                                            "the node's own";
            case PressureLevel::Last:
                break;
        }
        return {};
    }();
    _logger.Logf(decision.level == PressureLevel::Shed ? LogLevel::Warn : LogLevel::Info,
                 "memory pressure: {} (system some {:.1f}%, full {:.1f}%); compiles may hold {} bytes on {}% of "
                 "the slots; {}",
                 NameOf(decision.level),
                 sample.system.some.avg10,
                 full,
                 decision.allowanceBytes,
                 decision.admissionPercent,
                 consequence);
    AnswerCondition(decision);
}

void PressureWatcher::AnswerCondition(GovernorDecision const& decision)
{
    if (decision.level == PressureLevel::Calm)
    {
        _conditions.Clear(NodeCondition::MemoryPressureShedding);
        return;
    }
    _conditions.Raise(NodeCondition::MemoryPressureShedding,
                      std::format("level {}: compiles may hold {} bytes on this machine{}",
                                  NameOf(decision.level),
                                  decision.allowanceBytes,
                                  _ceiling != nullptr ? "" : " (reported only: no ceiling holds them to it)"));
}

std::uint64_t PressureWatcher::HoldingBytes() const
{
    // The larger of two figures, each a floor for one of the two things the allowance becomes. The budget is
    // compared against what the machine's compiles are CHARGED -- the worker's and the local leases', which run
    // outside `compiles/` -- so an allowance below that admits nothing until the ramp catches up. The ceiling holds
    // what `compiles/` is RESIDENT in, and one below that reclaims and kills at once. Neither raises the ceiling past
    // the configuration: the governor never raises the allowance above it, and the keeper writes the lower of the two.
    auto const charged = _held.Held().bytes;
    if (_ceiling != nullptr)
        if (auto const resident = _ceiling->HeldBytes(); resident.has_value())
            return std::max(*resident, charged);
    return charged;
}

} // namespace Pace::Node
