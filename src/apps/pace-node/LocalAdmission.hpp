// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "HeldCharges.hpp"

#include <Pace/Distributed/AdmissionQueue.hpp>
#include <Pace/Metrics/IMetricsSink.hpp>
#include <Pace/Protocol/CompileCacheWire.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <core/async/Task.hpp>
#include <core/net/EventLoop.hpp>

namespace Pace
{
class ConnectionScope;
}

namespace Pace::Node
{

struct LocalAdmissionCore;

/// How a wait in this machine's own queue ended.
///
/// **PRIVATE: persisted and transmitted nowhere.** No explicit values.
enum class LocalAdmissionEnd : std::uint8_t
{
    Granted,        ///< Admitted: `LocalAdmissionResult::grant` is the reply's payload.
    LeaderReturned, ///< A leader may answer again: ask it instead. Nothing is held here.
    PeerGone,       ///< The launcher left while it waited. Nothing is held here.
};

/// What a wait in this machine's own queue came to.
struct LocalAdmissionResult
{
    LocalAdmissionEnd end {};     ///< How it ended.
    std::vector<std::byte> grant; ///< The encoded `AdmitGrant` for the asker's version; empty unless `Granted`.
};

/// This machine's own compile queue, for as long as the fleet's gives no answer (#1818).
///
/// The fleet's queue lives on its leader. With none to ask, a launcher used to be refused and to compile
/// holding nothing, so a build's whole `-j` ran at once whatever `--machine-slots` and
/// `--machine-memory-budget` said: the out-of-memory case the queue exists to prevent (#1728), on exactly the
/// machine whose node knows the limits. So that node admits the compile itself.
///
/// **It decides for ONE machine and places nothing on another**: a `Distributed::AdmissionQueue` with no
/// placement source, so the FIFO, the run-alone rule, the pressure rules and the deduplication are the
/// leader's own. Its estimates are its own too, and start empty: until this queue has seen a compile settle,
/// it is charged `--compile-estimate-default`.
///
/// **What else runs here is read before EVERY grant.** Compiles a leader granted before it went, and the
/// worker's own, hold this machine's memory and are in no ledger of this queue; the machine's report counts
/// them, and `max(charged, held)` sees them only through it. So one grant is made per report
/// (`AdmissionQueue::Pump(1)`), and each is recorded in the `HeldChargeRegistry` the next report reads --
/// which is also how a returning leader learns what this queue admitted.
///
/// Thread model: everything runs on the node's one reactor thread; the holds it leaves on connections are
/// destroyed there too, or with that reactor stopped, and may outlive this.
class LocalAdmission
{
  public:
    /// What this machine may be charged now and what it holds, read before every grant.
    using MachineReportSource = std::function<Distributed::MachineReport()>;

    /// How often a waiting request looks again at what it has no event for: another holder of this machine's
    /// memory finishing, and a leader coming back.
    static constexpr std::chrono::milliseconds DefaultRecheck { 500 };

    /// @param loop The reactor the node serves on; must outlive this and every hold.
    /// @param metrics Where grants are counted; must outlive this and every hold.
    /// @param held Where each grant is recorded; must be counted by @p report, and outlive every hold.
    /// @param report This machine's budget and what it holds; called until this is destroyed.
    /// @param estimateBytes What a compile nothing is known about is charged.
    /// @param recheck How often a waiting request looks again.
    LocalAdmission(core::net::EventLoop& loop,
                   IMetricsSink& metrics,
                   HeldChargeRegistry& held,
                   MachineReportSource report,
                   std::uint64_t estimateBytes,
                   std::chrono::milliseconds recheck = DefaultRecheck);

    ~LocalAdmission();

    LocalAdmission(LocalAdmission const&) = delete;
    LocalAdmission& operator=(LocalAdmission const&) = delete;
    LocalAdmission(LocalAdmission&&) = delete;
    LocalAdmission& operator=(LocalAdmission&&) = delete;

    /// Wait for room on this machine.
    ///
    /// No ceiling, as the leader's queue has none: the endpoint's pulse is what tells the launcher a long
    /// wait from a dead node. A grant that occupies the machine is left on @p scope until its `SETTLE` or
    /// the connection's end.
    /// @param request What the launcher asked.
    /// @param askerVersion The version it asked at, which its grant is spelled for (`AdmitGrantAt`).
    /// @param scope Its connection.
    /// @param leaderReturned Whether the leader is worth asking again; asked while the request waits.
    /// @return How the wait ended.
    [[nodiscard]] core::async::Task<LocalAdmissionResult> Admit(CompileCacheWire::AdmitRequestFields request,
                                                                CompileCacheWire::WireVersion askerVersion,
                                                                std::shared_ptr<ConnectionScope> scope,
                                                                std::function<bool()> leaderReturned);

    /// Whether @p scope holds a grant of this queue, so its next frame is settled here whoever leads by then.
    /// @param scope A client connection's scope.
    /// @return True while it does.
    [[nodiscard]] static bool Holds(ConnectionScope const& scope) noexcept;

    /// End the grant @p scope holds.
    ///
    /// A `WorkerRefused` settles as not stored: no worker was granted, so there is no place to keep.
    /// @param scope A client connection's scope, for which `Holds` is true.
    /// @param request How the compile ended.
    static void Settle(ConnectionScope& scope, CompileCacheWire::SettleRequest const& request);

  private:
    std::shared_ptr<LocalAdmissionCore> _core; ///< Shared with the parked frames and the holds.
};

} // namespace Pace::Node
