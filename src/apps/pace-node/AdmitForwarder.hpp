// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "FrameEndpoint.hpp"
#include "HeldCharges.hpp"
#include "NodeProofClient.hpp"
#include "SchedulingRedirect.hpp"

#include <Pace/Metrics/IMetricsSink.hpp>
#include <Pace/Protocol/CompileCacheWire.hpp>
#include <Pace/Protocol/SealedFrameSocket.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <core/async/Task.hpp>
#include <core/net/EventLoop.hpp>
#include <core/net/IConnector.hpp>
#include <core/net/ISocket.hpp>
#include <core/net/KeepAlive.hpp>

namespace Pace::Cc
{
class IAdvertisedEndpointSource;
} // namespace Pace::Cc

namespace Pace
{
class ConnectionScope;
} // namespace Pace

namespace Pace::Node
{

class LocalAdmission;

/// @file AdmitForwarder.hpp
/// The follower's half of the fleet compile queue (#1728): a node that does not lead -- a learner, or a
/// voter following another (Ruling 10) -- relays the admission exchange a launcher on ITS machine opens
/// to the leader, instead of answering `NotLeader`.
///
/// Every `pace-cc` talks only to its own machine's node, and the queue lives on the leader alone, so on
/// any other node the launcher would otherwise be sent away from the one door it is configured to use. The
/// forwarder is that door: one upstream connection per client connection, for the client connection's
/// whole life, over which it relays every request frame in order and every final reply.

/// How many times a request follows a `NotLeader` that names another leader, before it is answered
/// refused: the leader moved while the request was on its way, and it moved again.
inline constexpr std::size_t MaxForwardHops = 2;

/// How long a relayed reply may be, in payload bytes: the scheduler surface's own request ceiling.
///
/// A grant carries one signed token, an endpoint and a codec list -- a few hundred bytes, every field
/// but the leader's own ids held to a wire ceiling (`MaxEndpointBytes`, `MaxLeaseKeyBytes`,
/// `MaxToolchainFingerprintBytes`, `MaxCodecListIds`). A larger one would be read as a lost leader and
/// fail open. `AdmitForwarder.the-largest-grant-fits-the-relay-ceiling` pins the margin; a refusal is
/// held to `MaxRefusalReply`, which this holds.
inline constexpr std::size_t MaxForwardReplyBytes = SchedulingRedirectResponder::RequestBytes;
static_assert(MaxForwardReplyBytes >= CompileCacheWire::MaxRefusalReply,
              "a relayed refusal must fit the relay's ceiling, or the leader's explanation reads as a lost leader");

/// Why opening a connection to the leader failed, one row per remedy.
///
/// **PRIVATE: persisted and transmitted nowhere.** No explicit values; `Last` is the length of a table
/// keyed by one. The admission relay reads none of this -- every fault fails open the same way -- while a
/// caller that reports the failure to a person (`McpUpstream`) must not call a busy or restarting peer a
/// refusal: each row has a different remedy.
enum class UpstreamOpeningFault : std::uint8_t
{
    Unreached,           ///< Nothing answered at the endpoint: the connect failed or ran out of time.
    HandshakeIncomplete, ///< Connected, and the proof exchange was not answered: lost, closed, or past its deadline.
    ProofDeferred,       ///< The peer cannot judge the proof YET: its consensus has not applied its log.
    ProofNotOffered,     ///< The peer serves no proof: it runs no consensus.
    PeerUntrusted,       ///< THIS node declined to prove itself: the peer's key is not one it trusts.
    ProofRefused,        ///< The peer answered, and refused this node's proof.
    Last,                ///< Not a fault.
};

/// What opening the connection to the leader came to.
struct UpstreamOpening
{
    /// The connection, proven and sealed in both directions as production needs it; null on failure.
    std::unique_ptr<core::net::ISocket> socket;
    /// Why not, for the log and the refusal's words; empty when `socket` is set.
    std::string reason;
    /// Which half failed; meaningful only when `socket` is null.
    UpstreamOpeningFault fault { UpstreamOpeningFault::Unreached };
    /// Why the sealed connection stopped reading, asked once an exchange over `socket` broke -- so a reply the
    /// seal refused for its SIZE is reported as that, never as a peer that went away. Valid while `socket` lives;
    /// empty when the connection has no seal to ask (a test's in-memory pair).
    std::function<std::optional<SealFault>()> sealFault {};
};

/// Opens a connection to the leader's scheduling endpoint.
///
/// A seam at the dial, for the reason `IEndpointDialer` is one: what a request does when the leader
/// cannot be reached, or answers `NotLeader`, is a property of what the OTHER end does, so the other
/// end is what a test has to be able to place. Unlike that one it runs on the reactor and suspends --
/// a loop thread never blocks on a dial (`wire-and-protocol.md`).
class IUpstreamDialer
{
  public:
    IUpstreamDialer() = default;
    IUpstreamDialer(IUpstreamDialer const&) = delete;
    IUpstreamDialer& operator=(IUpstreamDialer const&) = delete;
    IUpstreamDialer(IUpstreamDialer&&) = delete;
    IUpstreamDialer& operator=(IUpstreamDialer&&) = delete;
    virtual ~IUpstreamDialer() = default;

    /// Dial @p endpoint and hand back a connection ready to send requests on.
    /// @param endpoint `host:port` of a scheduling surface; by value, for the coroutine frame.
    /// @return The connection, or why there is none. Never throws for an unreachable endpoint.
    [[nodiscard]] virtual core::async::Task<UpstreamOpening> Open(std::string endpoint) = 0;
};

/// How long a dial to the leader may take, in each of its two halves.
///
/// The whole of what a launcher waits before it is told the leader cannot be reached and compiles
/// without the queue, so it is short: the connect is the shared-cache leg's own, and the handshake
/// is bounded because an address that now reaches something which accepts and never answers would
/// otherwise hold the launcher for as long as the handshake takes to time out.
struct ForwardDialBudget
{
    std::chrono::milliseconds connectTimeout { 1'000 };   ///< The TCP connect, name lookup included.
    std::chrono::milliseconds handshakeTimeout { 5'000 }; ///< The proof, both exchanges.
    /// Whether the relay's connection to the leader probes a silent peer (Ruling 18). On by default:
    /// the relay holds that connection for as long as the launcher's compile runs, and a leader whose
    /// host vanished would otherwise hold this machine's launcher -- and this node's own held charge
    /// -- until the idle bound. A per-dial option, as the rulebook requires; the intervals are
    /// core-cpp's (`Pace::AdmitKeepAliveProbe`).
    core::net::KeepAlive keepAlive { core::net::KeepAlive::Yes };
};

/// The dialer production uses: connect from the loop, prove THIS node's identity key to the leader,
/// and seal everything after.
///
/// **The leader identifies the forwarded caller by the key proven here**, never by anything a frame
/// says (`SchedulerService::RefuseUnlessIdentified`), so an unproven connection would be refused its
/// admission and one proving another machine's key would charge that machine. The trust the leader is
/// judged by is the presence round's (`NodeProofClient::DefaultTrust`): a voter of the roster this node
/// holds.
class ProvenSchedulerDialer final: public IUpstreamDialer
{
  public:
    /// @param prover This node's proof; must outlive this.
    /// @param connector Opens reactor connections; must outlive this.
    /// @param reactor The loop every socket belongs to and the handshake's deadline is armed on; must
    ///        outlive this.
    /// @param budget How long each half of a dial may take.
    /// @param maxReplyBytes The largest reply payload a connection opened here reads: the admission
    ///        relay's own ceiling by default, a report's for a caller that forwards reports
    ///        (`McpUpstream::MaxReplyBytes`).
    ProvenSchedulerDialer(NodeProofClient const& prover,
                          core::net::IConnector& connector,
                          core::net::EventLoop& reactor,
                          ForwardDialBudget budget = {},
                          std::size_t maxReplyBytes = MaxForwardReplyBytes) noexcept;

    /// @copydoc IUpstreamDialer::Open
    [[nodiscard]] core::async::Task<UpstreamOpening> Open(std::string endpoint) override;

  private:
    NodeProofClient const& _prover;
    core::net::IConnector& _connector;
    core::net::EventLoop& _reactor;
    ForwardDialBudget _budget;
    std::size_t _maxReplyBytes;
};

/// What a forwarder is built with beyond its collaborators.
struct ForwardPolicy
{
    /// How often a parked request is told THIS node is still there.
    std::chrono::milliseconds progressInterval { CompileCacheWire::DefaultProgressInterval };

    /// How long the LEADER may say nothing on the upstream connection before this node gives up on it.
    ///
    /// The wire's own bound on a pulsing peer, `DefaultCompileIdleTimeout`, and deliberately NOT derived
    /// from `progressInterval`: the leader pulses at ITS cadence -- the wire default this bound is paired
    /// with -- and a node whose own cadence is shorter must not read the leader's ordinary gap between
    /// two pulses as silence. A test shortens it to place a silent leader inside a case.
    std::chrono::milliseconds upstreamIdle { CompileCacheWire::DefaultCompileIdleTimeout };
};

/// Relays `ADMIT` and `SETTLE` from a launcher on this machine to the leader (#1728).
///
/// **The two connections live and die together.** The first `ADMIT` on a client connection dials the
/// leader; the upstream connection is then the leader's half of that client's lease, and it is kept on
/// the CLIENT connection's `ConnectionScope` for as long as the leader holds something for it -- a grant
/// until its `SETTLE`, a ticket a worker refused until the `ADMIT` that asks again (Ruling 9). A client
/// that closes, or sends a frame the hold does not survive, closes the upstream connection with it,
/// which is how the leader releases the charge. Nothing is held on the leader's behalf that this node
/// cannot give back.
///
/// **What it relays, and what it does not.** Request frames go up unchanged and every FINAL reply comes
/// back unchanged, in order, over the ONE upstream connection -- a `SETTLE{WorkerRefused}` and the
/// re-`ADMIT` that follows it included. `Status::Progress` pulses are not forwarded frame by frame: the
/// endpoint already writes this node's own pulse to the client at the same cadence while `Answer` is
/// parked (`ProgressInterval`), a second writer there would interleave, and the pulse is empty, so the
/// client sees the same bytes. What the leader's pulses ARE used for is this node's own liveness
/// judgement: an upstream silent for `ForwardPolicy::upstreamIdle` is dropped and the client refused, so a dead
/// leader behind this node's healthy pulse is noticed rather than masked.
///
/// **No grant from the leader means this machine's own queue** (#1818, `LocalAdmission`). A leader that is
/// not known, cannot be dialled or proven, is lost or silent before the reply, moved more often than a
/// request follows it, or answered with a refusal has admitted nothing, and a launcher told so compiles
/// holding nothing -- a build's whole `-j` at once. So the request waits for this machine's own slots and
/// memory instead, and goes back to the leader when one may answer again (`LeaderMayAnswer`). Each failure is
/// still counted, `AdmissionForwardFailed`. Without a local queue (null) the launcher is refused as it was:
/// `EndpointBusy` for a failure, the leader's own words for a refusal. A `NotLeader` that names a new leader is followed
/// transparently, at most `MaxForwardHops` times, before any grant; the request loses its place in the queue, as the spec
/// accepts for a failover. After a grant an upstream loss ends the client connection. A grant that does
/// not decode is the same failure, never relayed: this node cannot tell what it would be holding.
///
/// **Never to itself.** A leader endpoint, or a redirect, naming the endpoint THIS node announces is
/// no leader at all rather than dialled: a node that has just stopped leading may
/// still be named for a moment, and a relay to itself would come straight back. The router that sends
/// a request here asks the mirror question (`SchedulerResponder`): a request on a connection that
/// proved this machine's own key is never forwarded again, whatever its spelling of the address.
///
/// **Only a caller on this machine is forwarded** (`ForwardsFor`): the leader charges a local lease to
/// the machine whose key the upstream connection proved, which is this node's, so a launcher elsewhere
/// is told where the leader is instead and asks it itself, identified by its own key.
///
/// Thread model: everything runs on the node's one reactor thread; the holds it leaves on connections
/// are destroyed there too, or with that reactor stopped.
class AdmitForwarder final: public IFrameResponder
{
  public:
    /// @copydoc SchedulingRedirectResponder::RequestBytes
    static constexpr std::size_t RequestBytes = SchedulingRedirectResponder::RequestBytes;

    /// @copydoc SchedulingRedirectResponder::OpenConnections
    static constexpr std::size_t OpenConnections = SchedulingRedirectResponder::OpenConnections;

    /// @param leader Where the leader answers, read afresh per request; must outlive this.
    /// @param dialer How the leader is reached; must outlive this.
    /// @param loop The reactor the node serves on; must outlive this.
    /// @param metrics Where the forwarding counters are written; must outlive this.
    /// @param held Where a forwarded local lease is recorded for the machine's own report
    ///        (`HeldChargeRegistry`); null for a node that reports none. Must outlive every connection.
    /// @param self The `0xFC` endpoint this node announces, read per dial, so a leader or a redirect
    ///        naming it is refused rather than dialled; null where nothing is announced. Must outlive this.
    /// @param local This machine's own queue, for a request no leader answered; null to refuse it instead.
    ///        Must outlive this.
    /// @param policy The cadence and the bound on the leader's silence.
    AdmitForwarder(ISchedulingLeaderSource const& leader,
                   IUpstreamDialer& dialer,
                   core::net::EventLoop& loop,
                   IMetricsSink& metrics,
                   HeldChargeRegistry* held,
                   Cc::IAdvertisedEndpointSource const* self,
                   LocalAdmission* local,
                   ForwardPolicy policy = {}) noexcept;

    /// @param opRaw A verb, as received.
    /// @return True for the verbs this relays: `ADMIT` and `SETTLE`.
    [[nodiscard]] static bool Serves(std::uint8_t opRaw) noexcept;

    /// @param peer Who asked.
    /// @param opRaw The verb, as received.
    /// @return True when this relays @p opRaw from @p peer: a served verb, from this machine.
    [[nodiscard]] static bool ForwardsFor(PeerIdentity const& peer, std::uint8_t opRaw) noexcept;

    /// Whether @p scope holds something this forwarder left there -- a connection to the leader, with a
    /// grant awaiting its `SETTLE` or a ticket a worker refused awaiting its `ADMIT`, or a grant of this
    /// machine's own queue -- so its next frame is this forwarder's to answer, whoever leads by then.
    /// @param scope A client connection's scope.
    /// @return True while the connection holds either.
    [[nodiscard]] static bool Relays(ConnectionScope const& scope) noexcept;

    /// Relay one `ADMIT` or `SETTLE`.
    /// @param frame The whole request, header included; must outlive the task.
    /// @param peer Who is at the other end, with the connection's scope.
    /// @return The leader's answer, or this node's own refusal; empty to close without one, which is a
    ///         client that left while its request was parked.
    [[nodiscard]] core::async::Task<FrameReply> Answer(std::span<std::byte const> frame, PeerIdentity peer) override;

    /// @copydoc IFrameResponder::RefusePeer
    ///
    /// Nothing is refused at the header: membership is the redirect's gate, and a forwarded verb has no
    /// payload this node needs to avoid reading.
    [[nodiscard]] std::optional<std::vector<std::byte>> RefusePeer(PeerIdentity const& /*peer*/,
                                                                   std::uint8_t /*opRaw*/) const override
    {
        return std::nullopt;
    }

    /// @copydoc IFrameResponder::CheckCredential
    ///
    /// `NoPolicy`: AUTH is the Session family's; this surface is never routed one.
    [[nodiscard]] CredentialVerdict CheckCredential(std::span<std::byte const> /*payload*/) const override
    {
        return NotTheSessionSurface();
    }

    /// @copydoc IFrameResponder::RefusalReply
    [[nodiscard]] std::vector<std::byte> RefusalReply(CompileCacheWire::PrePayloadDecision decision,
                                                      std::uint8_t opRaw,
                                                      std::string_view detail) const override;

    /// @copydoc IFrameResponder::EndpointRefusalReply
    [[nodiscard]] std::vector<std::byte> EndpointRefusalReply(EndpointRefusal refusal,
                                                              std::uint8_t opRaw,
                                                              std::string_view detail) const override;

    /// @copydoc IFrameResponder::RequestTimeout
    ///
    /// For `ADMIT` the silence a parked wait may keep between two pulses that reach the client
    /// (`AdmissionIdleBound`), since the wait itself has no ceiling; a header window for the rest.
    [[nodiscard]] std::chrono::milliseconds RequestTimeout(std::uint8_t opRaw) const noexcept override;

    /// `RequestBytes`.
    [[nodiscard]] std::size_t MaxRequestBytes() const noexcept override
    {
        return RequestBytes;
    }

    /// `OpenConnections`.
    [[nodiscard]] std::size_t MaxOpenConnections() const noexcept override
    {
        return OpenConnections;
    }

    /// The connection cap times the request cap, as the scheduler surface's.
    [[nodiscard]] std::size_t MaxInFlightBytes() const noexcept override
    {
        return OpenConnections * RequestBytes;
    }

    /// @copydoc IFrameResponder::HoldsOwnByteBudget
    ///
    /// No: the request is a few dozen bytes, and the endpoint's reservation suffices.
    [[nodiscard]] bool HoldsOwnByteBudget(std::uint8_t /*opRaw*/) const noexcept override
    {
        return false;
    }

    /// @copydoc IFrameResponder::PeerWatchCounter
    ///
    /// `ADMIT` alone, which parks: its watch is what tells `Answer` the client left while the leader
    /// was still deciding. The departure is filed under `AdmissionForwardAbandoned`; the LEADER counts
    /// its own abandonment when the upstream connection closes.
    [[nodiscard]] std::optional<IMetricsSink::Counter> PeerWatchCounter(std::uint8_t opRaw) const noexcept override;

    /// @copydoc IFrameResponder::ProgressInterval
    ///
    /// `ADMIT` alone, at the configured cadence.
    [[nodiscard]] std::optional<std::chrono::milliseconds> ProgressInterval(std::uint8_t opRaw) const noexcept override;

    /// @copydoc IFrameResponder::StreamFor
    ///
    /// **Not a stream.**
    [[nodiscard]] IFrameStream* StreamFor(std::uint8_t /*opRaw*/) noexcept override
    {
        return nullptr;
    }

    /// @copydoc IFrameResponder::NodeProver
    ///
    /// **None**: an identity is the leader's question, asked on the upstream connection.
    [[nodiscard]] INodeProver* NodeProver() noexcept override
    {
        return nullptr;
    }

  private:
    /// What asking the leader came to.
    struct LeaderAnswer
    {
        FrameReply reply;     ///< What to answer the client, unless this machine's own queue decides instead.
        bool granted {};      ///< The leader admitted it: `reply` is its grant, and nothing else decides.
        std::string asked {}; ///< The leader this node named when it asked; empty when it knew none.
    };

    /// Tells a request waiting in this machine's own queue when the leader is worth asking again.
    ///
    /// Not merely *a leader is named*: the one that just failed is usually still named, and asking it once per
    /// look would spend a dial each time. So: another leader is named, one is named after none was, or some
    /// other request has been granted since -- the same leader, answering again.
    class LeaderMayAnswer;

    /// Answer an `ADMIT`: from the leader, else from this machine's own queue.
    /// @param frame The request; must outlive the task.
    /// @param scope The client connection's scope.
    /// @return The reply.
    [[nodiscard]] core::async::Task<FrameReply> AnswerAdmit(std::span<std::byte const> frame,
                                                            std::shared_ptr<ConnectionScope> scope);

    /// Relay an `ADMIT`, dialling the leader when the connection has no upstream yet.
    /// @param frame The request; must outlive the task.
    /// @param scope The client connection's scope.
    /// @return What the leader answered, or why it did not.
    [[nodiscard]] core::async::Task<LeaderAnswer> RelayAdmit(std::span<std::byte const> frame,
                                                             std::shared_ptr<ConnectionScope> scope);

    /// Relay a `SETTLE` over the upstream connection the client connection holds.
    /// @param frame The request; must outlive the task.
    /// @param scope The client connection's scope.
    /// @return The reply.
    [[nodiscard]] core::async::Task<FrameReply> RelaySettle(std::span<std::byte const> frame,
                                                            std::shared_ptr<ConnectionScope> scope);

    ISchedulingLeaderSource const& _leader;     ///< Where the leader answers, read per request.
    IUpstreamDialer& _dialer;                   ///< How the leader is reached.
    core::net::EventLoop& _loop;                ///< Where the silence bound is armed.
    IMetricsSink& _metrics;                     ///< Where the counters go.
    HeldChargeRegistry* _held;                  ///< Where a forwarded local lease is recorded; may be null.
    Cc::IAdvertisedEndpointSource const* _self; ///< This node's own endpoint, never dialled; may be null.
    LocalAdmission* _local;                     ///< This machine's own queue; may be null.
    ForwardPolicy _policy;                      ///< The cadence and the bound on the leader's silence.
    std::uint64_t _grants {};                   ///< Grants relayed so far: a leader that answers.
};

} // namespace Pace::Node
