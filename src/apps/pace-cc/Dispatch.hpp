// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "AdmitSession.hpp"
#include "ArgumentDenials.hpp"
#include "CacheProtocol.hpp"
#include "CodecEnvelope.hpp"

#include <Pace/Protocol/CompileCacheWire.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <core/platform/Clock.hpp>

namespace Pace::Cc
{

/// Runs one framed request/reply against an endpoint named at runtime.
///
/// The library's `core::net::ISocket` is one *connected* peer, which was enough
/// while there was only ever one address to reach. Distribution talks to two —
/// the scheduler, and then whichever worker the scheduler names — so reaching an
/// endpoint becomes the thing that has to be injected. Tests answer with scripted
/// bytes per endpoint and never open a socket.
///
/// **The seam is the whole exchange rather than the dial, and that is what makes a
/// deadline expressible.** A dialer can only hand back a socket, so the only
/// ceiling it can arm is `SO_RCVTIMEO`, which bounds a single `recv`; a worker
/// dribbling one byte before each expiry holds the build forever without ever
/// exceeding it. Bounding the *exchange* is `core::net::DeadlineTimer`'s job and needs the
/// reactor the exchange runs on, which is `ReactorExchange` — so the caller asks
/// for an exchange and hands over the budget it must finish inside.
class IEndpointExchange
{
  public:
    IEndpointExchange() = default;
    virtual ~IEndpointExchange() = default;
    IEndpointExchange(IEndpointExchange const&) = delete;
    IEndpointExchange& operator=(IEndpointExchange const&) = delete;
    IEndpointExchange(IEndpointExchange&&) = delete;
    IEndpointExchange& operator=(IEndpointExchange&&) = delete;

    /// Send `frame` to `hostPort` and read its reply.
    /// @param hostPort The endpoint, e.g. "10.0.0.7:6676".
    /// @param frame A complete framed request.
    /// @param credential Presented with the request; default-constructed sends none.
    /// @param budget The deadlines this exchange must finish inside.
    /// @return The outcome. `Transport` covers every way it did not complete — an
    ///         endpoint that could not be reached, a peer that broke mid-reply, and
    ///         a budget that ran out — because the caller answers all three by
    ///         compiling locally.
    [[nodiscard]] virtual CacheOutcome Exchange(std::string_view hostPort,
                                                std::vector<std::byte> frame,
                                                Credential const& credential,
                                                ExchangeBudget budget) = 0;
};

/// How long a remote compile may take, once the connection is open.
///
/// Ten minutes, and NOT the cache's ten seconds. A cache exchange is answered from
/// memory, so ten seconds is generous there and being impatient is what makes a
/// miss cheap. A compile exchange is bounded by how long a compiler runs, and the
/// worker writes nothing until it has finished — so the client sits in one read for
/// the whole compile. Sharing the cache's number meant every translation unit
/// taking more than ten seconds was abandoned mid-compile and rebuilt locally,
/// which is precisely the set of translation units distribution exists for: the
/// work was done twice, the object crossed the network to nobody, and the fleet's
/// counters went up (#223).
///
/// **Ten minutes because that is `LeaseTable::DefaultLeaseTimeout`, not because it
/// is a comfortable round number.** A client waiting past its lease is waiting on
/// one the scheduler has already reclaimed and may have re-granted for the same
/// key, so nothing above that value can be honoured and everything below it throws
/// away a compile the fleet is still holding capacity for.
///
/// So it is DERIVED, not written beside it (#249). This comment used to say the two
/// could not be `static_assert`ed together because the launcher does not link the
/// library the scheduler lives in — true of `LeaseTable`'s header, and not true of
/// the value, which now lives in `CompileCacheWire.hpp` where both ends already
/// look. Moving either no longer means remembering to move both.
///
/// Deliberately generous rather than tight, because a *flat* deadline has to cover
/// the slowest translation unit anybody legitimately compiles: real ones here run
/// well past a minute, and a ceiling sized for the average reintroduces exactly the
/// defect above, further out.
///
/// **The cost was stated rather than absorbed, and most of it has since been paid.**
/// A flat ceiling cannot tell a slow compile from a dead peer, so this number used to
/// be how long a genuinely dead worker went unnoticed as well — sixty times slower
/// than the ten seconds a dispatch used to get, which on a parallel build is a
/// handful of stalled slots. That half is keepalive's now: the compile leg dials with
/// it armed (`DispatchBudgetsFor`), so a machine powered off, unplugged, suspended or
/// cut off mid-compile is noticed in ~16 s on Linux and macOS and ~30 s on Windows,
/// with this total untouched.
///
/// What is left is the narrow case keepalive cannot reach: a host whose kernel
/// answers the probes while the worker process makes no progress toward a reply.
/// Nothing below the protocol can see that, so separating it from a slow compile
/// needs the worker to say it is still there — an idle bound of seconds against a
/// total that stays long. That is a wire change tracked as #245.
///
/// It is `PACE_DISPATCH_TIMEOUT` at run time, and `pace-cc` is one
/// process per translation unit, so the variable IS the runtime knob: the next
/// compile reads it. Nothing has to be reloaded, and nothing has to be restarted.
constexpr std::chrono::milliseconds DefaultDispatchTotal = CompileCacheWire::DefaultCompileLeaseTimeout;

/// How long a dispatched compile may go SILENT before the client gives up on it.
///
/// The other half of `DefaultDispatchTotal`, and what finally splits the two questions
/// a flat deadline could not answer at once
/// ([#245](https://github.com/LASTRADA-Software/pace/issues/245)): the total goes
/// on being sized for the slowest legitimate translation unit, while *how fast is a
/// worker that has stopped making progress noticed* drops from ten minutes to thirty
/// seconds.
///
/// DERIVED, for the reason `DefaultDispatchTotal` is: the worker's pulse cadence and
/// this bound describe one silence from opposite sides, and only the shared wire header
/// can hold a value both binaries agree on. `CompileCacheWire` also carries the
/// `static_assert` that keeps this comfortably above the cadence, so retuning either
/// one into a fleet that refuses healthy workers is a build failure rather than a
/// support ticket.
///
/// It is `PACE_DISPATCH_IDLE` at run time, and zero turns it off -- which
/// restores exactly the pre-#245 behaviour, one flat deadline, for an operator who
/// would rather have that than a fleet whose workers they do not trust to pulse.
constexpr std::chrono::milliseconds DefaultDispatchIdle = CompileCacheWire::DefaultCompileIdleTimeout;

/// The deadlines a dispatch's exchanges run under.
///
/// Two, because a dispatch is two shapes of conversation and one number cannot
/// serve both — the defect above, stated as a type so a caller cannot pass the
/// cache's budget where the compile's belongs.
struct DispatchBudgets
{
    /// The scheduler's LEASE and RELEASE: short request/reply, answered from the
    /// scheduler's own tables. The launcher's ordinary exchange budget.
    ExchangeBudget control {};

    /// The worker's COMPILE: as long as a compiler runs, and the ONE exchange that
    /// probes for a dead peer.
    ///
    /// The two go together and neither is meaningful alone. A deadline this long is
    /// what makes a vanished worker expensive -- minutes of a held build slot -- and
    /// keepalive is what answers that in seconds without shortening the deadline back
    /// into #223. The control exchanges above leave it off: a lease or a release that
    /// stalls is already bounded by a round trip.
    ExchangeBudget compile { .total = DefaultDispatchTotal,
                             .idle = DefaultDispatchIdle,
                             .keepAlive = core::net::KeepAlive::Yes };

    /// Ceiling on the object a worker may declare its reply expands to.
    ///
    /// A byte budget beside the two time budgets, because it bounds the same thing
    /// they do — what one exchange may cost this process — and a peer's declared
    /// decompressed length is the one figure in a reply that decides an allocation
    /// before any of it is validated.
    std::size_t maxDecompressedBytes { DefaultMaxDecompressedBytes };

    /// Field-by-field equality, for the reason `ExchangeBudget`'s own says.
    [[nodiscard]] friend constexpr bool operator==(DispatchBudgets const&, DispatchBudgets const&) = default;
};

/// The launcher's three timeout knobs, named.
///
/// A struct rather than three `std::chrono::milliseconds` parameters, for the reason
/// `ExchangeBudget` gives about two of them: same type, adjacent, and a reader at the
/// call site cannot tell a transposition from the intended order. Three is worse than
/// two, and the only PRODUCTION call site is in `main.cpp`, which is in **no test
/// target** -- so a swap of `controlTotal` and `compileTotal` there would compile, hand
/// the compile leg the cache's ten seconds, restore #223 in full, and nothing in this
/// tree could observe it. Designated initializers put the names back at the call site.
struct DispatchBudgetKnobs
{
    /// Ceiling on opening either connection, name resolution included.
    std::chrono::milliseconds connect { ExchangeBudget {}.connect };

    /// Ceiling on a LEASE or RELEASE round trip.
    std::chrono::milliseconds controlTotal { ExchangeBudget {}.total };

    /// Ceiling on the whole COMPILE exchange.
    std::chrono::milliseconds compileTotal { DefaultDispatchTotal };

    /// Ceiling on SILENCE during the COMPILE exchange.
    ///
    /// A fourth knob rather than a derivation of `compileTotal`, because it answers a
    /// different question and a ratio between them would be a number nobody could
    /// defend: the total is sized by the slowest translation unit in the build, and
    /// the idle bound by how long a worker's reactor may plausibly be late with a
    /// five-byte write. Those two move for entirely unrelated reasons.
    std::chrono::milliseconds compileIdle { DefaultDispatchIdle };
};

/// The budgets a dispatch runs under, built from the launcher's three knobs.
///
/// **One producer, because the compile leg differs from the control leg in TWO
/// fields and not one.** It was derived in `main.cpp` by copying the control budget
/// and replacing its total, on the stated reasoning that only the total differs —
/// which was true when it was written and stopped being true when the compile leg
/// gained `keepAlive` (#247). The copy silently overwrote `core::net::KeepAlive::Yes` with the
/// control leg's `No`, so no shipped launcher has ever armed keepalive on the one
/// exchange it exists for, and a worker whose host vanished still cost the full
/// `PACE_DISPATCH_TIMEOUT`. Nothing could see it: the default member
/// initializer above was the only statement of the intent, `main.cpp` is in no test
/// target, and the docs described the unarmed behaviour, so code and prose agreed
/// by accident.
///
/// So the derivation lives here, where a test reads it, and it *names* each field on
/// which the two legs differ instead of inheriting the rest by copy. A fourth field
/// that must differ is a line in this function -- and, because naming them leaves the
/// intent written twice, the `static_assert` below is what stops the two copies from
/// drifting the way #247's did.
/// @param knobs The launcher's three timeouts, named.
/// @return Both budgets.
[[nodiscard]] constexpr DispatchBudgets DispatchBudgetsFor(DispatchBudgetKnobs const& knobs) noexcept
{
    return DispatchBudgets {
        .control =
            ExchangeBudget { .connect = knobs.connect, .total = knobs.controlTotal, .keepAlive = core::net::KeepAlive::No },
        .compile = ExchangeBudget { .connect = knobs.connect,
                                    .total = knobs.compileTotal,
                                    .idle = knobs.compileIdle,
                                    .keepAlive = core::net::KeepAlive::Yes },
    };
}

/// The compile leg, bounded by the grant the scheduler actually issued.
///
/// **The client is the third reader of the fleet's lease lifetime, and it was the one
/// left behind.** The scheduler reclaims at the granted bound and the worker stops
/// serving at it; a client still counting down a compile-time constant gives up
/// mid-compile on a job both other machines consider live, which is #522's premise in
/// the one place an operator watches. So a dispatched compile's total comes from the
/// grant in hand, never from this process's configuration.
///
/// That is why `PACE_DISPATCH_TIMEOUT` no longer decides a dispatched compile:
/// **a client-side knob overriding the fleet's agreed bound is a worker-side override
/// wearing a client's clothes**, and the ticket forbids one of those exactly one
/// machine along. It stays as the fallback below and as the bound on the paths that
/// hold no grant.
///
/// Only `total` is replaced, and naming it is the point rather than an accident: #247
/// was a copy of a DIFFERENT leg's budget that silently carried the wrong `keepAlive`,
/// and the lesson written above is to name what differs. Here the leg is the same leg
/// -- same connect, same idle, same keepalive -- and one field of it is now known
/// better by the fleet than by this process.
///
/// **What is left of the grant, never the whole of it**
/// ([#1122](https://github.com/LASTRADA-Software/pace/issues/1122)). A lease
/// lifetime runs end to end from the MINT, and this budget starts when the compile
/// leg starts -- which is after the `LEASE` round trip has already happened. Taking
/// the full lifetime restarts the client's countdown, so it waited past the grant by
/// roughly that round trip. It never produced a wrong answer, because the worker
/// refuses an outrun job with `LeaseExpired` first; that is a correctness argument
/// resting on the OTHER end being stricter, and this is what stops it resting there.
///
/// **`spent` is measured by the CLIENT, on its own monotonic clock, and no instant
/// crosses the wire.** The ticket proposed carrying the mint instant instead, and
/// that is the shape this repository already refuses -- *a heartbeat age is a
/// duration on a report, never a `core::platform::SteadyTimePoint`* -- because two machines' `steady_clock`
/// epochs are unrelated and a `system_clock` comparison is the clock-skew defect
/// #522's second finding was. The client does not need the mint instant: the mint
/// happened somewhere between its own `LEASE` send and the grant's arrival, so the
/// elapsed it can measure from the send is an UPPER bound on the elapsed since the
/// mint. Subtracting an upper bound gives back a budget that is never too generous,
/// which is the one direction that matters here.
///
/// @param compile The compile leg as configured.
/// @param granted What the scheduler said this lease lives for; zero means it named
///        none, which no version-6 peer does -- so the configured value stands rather
///        than a zero budget failing the compile instantly.
/// @param spent How long ago this client asked for the lease. Charged in full, which
///        over-states the elapsed by the pre-mint part of the round trip and so errs
///        toward giving up early rather than late.
/// @return The budget this compile actually runs under.
[[nodiscard]] constexpr ExchangeBudget UnderGrantedLease(ExchangeBudget compile,
                                                         std::chrono::milliseconds granted,
                                                         std::chrono::milliseconds spent) noexcept
{
    if (granted <= std::chrono::milliseconds::zero())
        return compile;
    // Floored at one millisecond and NOT at zero, because zero is this type's
    // spelling of *unbounded* (`ExchangeBudget::BoundsTotal`) -- so clamping there
    // would answer an exhausted grant by removing the ceiling altogether, which is
    // the exact inversion that comment already records once. A grant with nothing
    // left instead expires on the compile leg's first turn, and the client compiles
    // locally, which is what an exhausted grant should produce.
    compile.total = granted > spent ? granted - spent : std::chrono::milliseconds { 1 };
    return compile;
}

/// The compile leg's intent is now written twice -- here, which production uses, and
/// `DispatchBudgets`'s own default member initializers, which every test that takes
/// the default argument uses. Two independent statements of one rule is what #247 was,
/// so they are held against each other rather than left to agree by inspection: a
/// field added to the type's initializers and forgotten here fails the build instead
/// of shipping a launcher that dials with it unset.
static_assert(DispatchBudgetsFor(DispatchBudgetKnobs {}) == DispatchBudgets {},
              "DispatchBudgetsFor must reproduce DispatchBudgets' own defaults, field for field");

/// How long a grant's dial HINT may take to connect before the advertised name is tried.
///
/// A third of the ordinary connect budget. A hint is the address the scheduler last saw
/// this worker's connections arrive from, seconds ago, so an answer inside 300 ms is the
/// ordinary case -- and a hint that has gone stale (the VPN moved the machine again, the
/// address went to somebody else) costs a third of a second before the name is tried,
/// rather than the full second a dead name costs.
inline constexpr std::chrono::milliseconds HintConnectBudget { 300 };

/// The compile leg's budget, for a dial at the grant's hint.
///
/// Only `connect` differs, capped by `WithConnectAtMost`: a shorter configured connect is
/// kept, and `PACE_CONNECT_TIMEOUT=0s` takes the cap rather than giving a stale hint the
/// platform's default -- minutes, not a third of a second.
/// @param compile The compile leg's budget as it stands for this dial.
/// @return The same budget, with its connect ceiling at most `HintConnectBudget`.
[[nodiscard]] constexpr ExchangeBudget AtDialHint(ExchangeBudget compile) noexcept
{
    return WithConnectAtMost(compile, HintConnectBudget);
}

/// The transport failures at the hint that send the client on to the advertised name.
///
/// One row: `Unreached`, which made no connection, so nothing can have run. `PeerLost`,
/// `Expired` and `Silent` all REACHED a machine that may be compiling the job right now,
/// and a second dial could compile it twice -- so they are final, and the table errs
/// narrow: a failure missing here costs one local compile, a failure wrongly present
/// costs a duplicate one on the fleet.
inline constexpr std::array HintRetryTransportFailures { TransportFailure::Unreached };

/// The refusals at the hint that send the client on to the advertised name.
///
/// One row: `LeaseEndpointMismatch`, which a worker answers when the token names a
/// different endpoint from its own -- the hint's address now belongs to ANOTHER fleet
/// worker, which refused before running anything. Every other refusal is the granted
/// worker's own answer, and the name would reach the same machine to hear it again.
inline constexpr std::array HintRetryRefusals { CompileCacheWire::ErrorCode::LeaseEndpointMismatch };

/// Whether an outcome at the dial hint is retried at the advertised name.
/// @param outcome The compile exchange's outcome at the hint.
/// @return True only for a row of `HintRetryTransportFailures` or `HintRetryRefusals`.
[[nodiscard]] inline bool RetriesAtAdvertisedName(CacheOutcome const& outcome) noexcept
{
    if (outcome.kind == CacheOutcomeKind::Transport)
        return std::ranges::contains(HintRetryTransportFailures, outcome.transportFailure);
    if (outcome.kind == CacheOutcomeKind::Rejected)
        return std::ranges::contains(HintRetryRefusals, outcome.code);
    return false;
}

/// How a dispatch attempt ended.
///
/// There is deliberately no "failed" outcome. Every way this can go wrong ends
/// with the caller compiling locally, because the client is holding the source and
/// has a working fallback — distribution must be incapable of breaking a build.
enum class DispatchStatus : std::uint8_t
{
    /// A worker ran the compiler. `exitCode` says what it thought of the code, and
    /// may be non-zero: that is a *successful dispatch* of a failing compile.
    Compiled,
    /// The scheduler declined, or this command line was not dispatchable. Ordinary,
    /// and the reason is in `detail`.
    Declined,
    /// The scheduler or the worker could not be reached, or the exchange broke.
    Unavailable,
    /// The worker answered about a compile other than the one it was asked for
    /// ([#280](https://github.com/LASTRADA-Software/pace/issues/280)).
    ///
    /// **Its own status rather than an `Unavailable`, because it is the only one
    /// here that is not ordinary.** Every other way a dispatch ends is a fleet
    /// declining to help — a scheduler with nobody free, a worker that went away —
    /// and an operator seeing those has nothing to fix. This one says a machine
    /// returned an object for work nobody asked it to do, which is a defect
    /// somewhere in the fleet and the one outcome worth waking somebody for. Folded
    /// into `Unavailable` it would be tallied beside "the worker was down" and read
    /// as a network blip.
    ///
    /// The build still succeeds: like every other non-answer the client compiles
    /// locally, because it is holding the source. What it must never do is *use*
    /// the object, which would be a wrong object under a correct key — the failure
    /// this whole mechanism exists to make impossible.
    Mismatched,
    /// THIS launcher refused before asking: an argument of the job is one every worker
    /// refuses by a row of `DeniedArguments`, which no operator setting can lift.
    ///
    /// Its own status rather than a `Declined`, because the fleet was never asked --
    /// no lease was requested, no worker dialled, no translation unit sent -- and
    /// `Declined` is recorded as the fleet declining. It is recorded as this machine's
    /// refusal instead, beside the other command lines this launcher will not send.
    /// `refusal` names the argument.
    DeniedHere,
    /// The reply to a COMPILE did not come from the worker the grant named: its signature does
    /// not verify under the key the grant carried, it carries none, or the grant named no key to
    /// check it against (W-4).
    ///
    /// **Its own status for `Mismatched`'s reason, and the more serious of the two.** A crossed
    /// reply is a fleet machine confusing two jobs; this is an address -- a dial hint gone stale, a
    /// VPN address reassigned, a long-TTL name -- answering on a machine that is not the worker at
    /// all, and returning whatever it liked. Used, that object would be stored here and written
    /// through to the fleet's shared cache, poisoning every machine that later fetches its key. So
    /// the object is never used, the build compiles locally, and the sentence is unconditional.
    Unauthenticated,
    /// The enumerator count, so a table over this enum takes its extent from the
    /// enum itself rather than from a literal. See `Core/EnumTable.hpp`: a length
    /// anchored on an enumerator by name is a guard that fires only when nothing is
    /// wrong. Never a status a `DispatchResult` carries.
    Last,
};

/// Why a dispatch was declined, at the grain an operator ACTS on.
///
/// `DispatchStatus::Declined` is one state and was one sentence -- "the fleet
/// declined this compile" -- for every way a fleet can say no. A wall of those tells
/// nobody whether to add a machine, wait, or fix a credential, and those are not
/// adjacent remedies
/// ([#618](https://github.com/LASTRADA-Software/pace/issues/618)).
///
/// **The rows are operator ACTIONS, not wire codes.** Several codes share a row
/// where the answer is the same, and one code can mean the same thing from either
/// end -- `FingerprintMismatch` from a scheduler is "nothing serves your compiler"
/// and from a worker is "the lease named a toolchain I do not have", which an
/// operator fixes in one place. What must never share a row is what this
/// repository's own metrics rules already refuse to sum: `NoWorker`, `NoCapacity`
/// and `Withdrawn` are a misconfigured fleet, a fleet that is too small, and a fleet
/// that is unavailable.
///
/// It is a SECOND field beside `DispatchStatus`, never a widening of it. The four
/// states #427 established -- dispatched, declined, unreachable, and a crossed reply
/// -- are what a reader buckets by; this says which kind of *declined*, and asking
/// it of any other status is meaningless rather than wrong.
enum class DeclineCause : std::uint8_t
{
    /// Nothing in the fleet serves this compiler.
    ///
    /// A machine is missing, or a fingerprint has drifted -- a toolchain upgrade on
    /// the clients and not the workers looks exactly like this.
    NoToolchain,
    /// Every matching machine is full of this fleet's own work: the fleet is too
    /// small. Never summed with the two rows either side of it.
    NoCapacity,
    /// Matching machines have slots free on paper and are not offering them --
    /// somebody is using them, or a scratch disk is full. The fleet is big enough
    /// and unavailable, which is a different purchase from being too small.
    Withdrawn,
    /// A node had no room for another request at its front door (`EndpointBusy`).
    ///
    /// **Two causes share that wire code, and this launcher cannot tell them apart**: the
    /// node's in-flight byte budget was full (on a worker, the compiles running there each
    /// hold their whole request -- raise `--compile-inflight-max`), or its listener was at its
    /// connection cap (counted on the node as
    /// `pace_node_frame_connections_refused_at_capacity_total` rather than
    /// `pace_worker_jobs_refused_endpoint_busy_total`, and the likelier of the two for a
    /// LEASE, whose payload is kilobytes). The remedy is on that node either way, so the row
    /// names both rather than the one a compile usually meets.
    ///
    /// **Its own row, never `Withdrawn`'s**: nobody else is using the machines, and folded
    /// into "withdrawn their slots" one worker refusing half the leases it was granted in a
    /// single build read as exactly that (#1667).
    NodeBusy,
    /// Another client already holds the lease for this key.
    ///
    /// **Not a fault, and its own row for exactly that reason.** This is duplicate
    /// suppression working: sixty clients missing one key after a header change is
    /// the ordinary shape of a shared cache, and fifty-nine of them compiling
    /// locally is the design. Tallied beside "no machine serves your compiler" it
    /// reads as a fleet in trouble.
    AlreadyBuilding,
    /// The only worker the fleet could name is this client's own machine (#1745): a fleet of one, or one
    /// whose other machines lack the toolchain. Dispatching there is the local compile plus a second
    /// preprocess and a loopback transfer, so it compiles here. Not a fault -- add a machine that serves the
    /// toolchain if distribution was expected. No wire code of its own: the leader answers it as a `Local`
    /// grant's `OwnMachineOnly`, and the launcher meets it on a grant naming its own key.
    OwnMachine,
    /// A credential, membership or lease refusal: this client was not allowed to ask.
    ///
    /// Fixed where the client is configured, or on the scheduler's member list --
    /// never by adding machines, which is what every other row above points at.
    NotPermitted,
    /// One machine declined the job it was handed.
    ///
    /// The fleet found a worker and the worker said no: a lease it would not honour,
    /// a toolchain it no longer has, a scratch root it cannot write. One machine to
    /// go and look at, rather than a fleet-shaped problem.
    WorkerRefused,
    /// A worker would not pass one of this compile's arguments to its compiler.
    ///
    /// Not `WorkerRefused`, because the remedy is not one machine: every worker running this
    /// build refuses the same flag, so it is a flag this FLEET does not dispatch. An operator
    /// adds it with `--allow-compile-arg` on the workers when it runs no program and names no
    /// path, or leaves those compiles local. And never `ProtocolMismatch`, which is what it read
    /// as while the worker answered it `malformed-frame`: two ends of one build, reported as a
    /// version skew. `DispatchResult::refusal` carries the worker's sentence, which names it.
    ArgumentRefused,
    /// The job was larger than a worker's surface takes.
    ///
    /// Usually a FLEET fact, for the reason `ArgumentRefused` is one: the ceiling is the worker's
    /// `--compile-request-max` (`WorkerMaxRequestBytes` unless raised), and a fleet left at the
    /// default refuses the same translation unit alike, so "one machine to go and look at" would
    /// send an operator to a machine for a property of the unit. **That is an assumption since
    /// #1667 made the ceiling per node**: in a fleet whose workers set it differently, this is one
    /// machine's setting, and the peer's message naming the ceiling -- which rides
    /// `DispatchResult::refusal` -- says which. Either way the compile runs here, correctly.
    TooLarge,
    /// A worker's machine killed the compiler for memory (`worker-compile-killed`): its ceiling, its own
    /// shedding, or an outside `SIGKILL`.
    ///
    /// Its own row rather than `WorkerRefused`'s, because it is the one decline a launcher does NOT answer by
    /// compiling here at once (#1770): an admitted compile goes back into the queue, which places it only where
    /// what it is now estimated to need fits. Recorded only when nothing better followed -- a requeue that ran
    /// elsewhere is a dispatch.
    MemoryKilled,
    /// A compile killed for memory, requeued, and killed AGAIN (#1770): the one requeue is spent, so it compiles
    /// here rather than loop between machines. A rise names translation units larger than the fleet's machines
    /// will hold beside other work.
    KilledTwice,
    /// A compile killed for memory that no machine's configured budget can hold (`LocalGrantReason::NeverFits`,
    /// #1770): the queue ran it alone here, outside the compile ceiling that would only kill it again.
    NeverFits,
    /// The fleet could not name a leader to ask.
    ///
    /// Its own row rather than a share of `NotPermitted`, because it is transient by
    /// nature -- an election in progress -- and permanent only when a fleet is
    /// misconfigured. A rate separates those two; a bucket shared with a credential
    /// refusal separates nothing.
    NoLeader,
    /// The fleet's compile queue gave no answer, so this machine's own node admitted the compile
    /// (`LocalGrantReason::NoFleetQueue`, #1818). `NoLeader`'s remedy, and apart from it because this one held
    /// the machine's own limits: a compile recorded here waited for a slot, one recorded there did not.
    NoFleetQueue,
    /// This launcher and the fleet disagree about the wire.
    ///
    /// A staggered upgrade produces this and stops producing it when the upgrade
    /// finishes, so a rise that persists names a machine that never came back.
    ProtocolMismatch,
    /// A refusal this build has no row for.
    ///
    /// Reachable only from a peer NEWER than this launcher, because
    /// `DeclineCausesAreTotal` requires a row for every code this build's own wire
    /// header knows. It is not a default arm for codes somebody forgot: it is the
    /// honest answer to a sentence this build cannot read, and the same answer
    /// `ParseDispatchOutcome` gives a log column from a later build.
    Unrecognised,
    /// The enumerator count, so a table over this enum takes its extent from the
    /// enum. Never a cause a `DispatchResult` carries.
    Last,
};

/// One wire refusal, and the operator action it belongs to.
struct DeclineCauseRow
{
    CompileCacheWire::ErrorCode code; ///< What the peer answered.
    DeclineCause cause;               ///< What an operator would do about it.
};

/// Every refusal this launcher can meet, classified.
///
/// A scan rather than an `EnumTable`, because `ErrorCode`'s values are neither
/// contiguous nor in declaration order -- `NoCluster = 0x15` is declared after
/// `InvalidClusterChange = 0x16` -- so an extent taken from the enum would index
/// the wrong rows. `CompileCacheWire::FindOp` and `Wire::Describe` scan their own
/// tables for the same reason, so this is the tree's existing idiom.
///
/// The completeness guard below is what makes this a classification rather than a
/// list somebody remembers to extend.
inline constexpr std::array DeclineCauseTable {
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::UnsupportedVersion, .cause = DeclineCause::ProtocolMismatch },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::UnknownOpcode, .cause = DeclineCause::ProtocolMismatch },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::MalformedFrame, .cause = DeclineCause::ProtocolMismatch },
    // A size ceiling, which two machines of one build meet as readily as two of different
    // builds: a translation unit whose frame, or whose declared expansion, is larger than the
    // worker's surface will take. Graded `ProtocolMismatch` it read as a staggered upgrade that
    // never finished; `TooLarge` says why it is neither that nor one machine's fault.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::PayloadTooLarge, .cause = DeclineCause::TooLarge },
    // A STORE refusal, which no dispatch sends: a launcher meets it on a compile only by talking
    // to a surface that is not the one it thinks it is -- a disagreement about the wire in the
    // cluster rows' sense below, and not a claim about either end's version.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::MalformedValue, .cause = DeclineCause::ProtocolMismatch },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::StorageWriteFailed, .cause = DeclineCause::WorkerRefused },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::Unauthenticated, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NoWorker, .cause = DeclineCause::NoToolchain },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NoCapacity, .cause = DeclineCause::NoCapacity },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::AlreadyInFlight, .cause = DeclineCause::AlreadyBuilding },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::DispatchNotPermitted, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::UnknownLease, .cause = DeclineCause::NotPermitted },
    // From either end this is "the fleet does not have your compiler": a scheduler
    // saying no worker carries the fingerprint, or a worker saying the lease named a
    // toolchain it does not serve. One thing to fix, so one row.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::FingerprintMismatch, .cause = DeclineCause::NoToolchain },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::UnsupportedCodec, .cause = DeclineCause::ProtocolMismatch },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::WorkerScratchUnavailable, .cause = DeclineCause::Withdrawn },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::WorkerSpawnFailed, .cause = DeclineCause::WorkerRefused },
    // The SAME cause as the row above, deliberately: #264 split the operator's view
    // and left the client's alone. A launcher meeting either compiles locally, and a
    // row that graded this one differently would change what builds do to deliver a
    // metrics fix. Present rather than absent so it does not arrive `Unrecognised`,
    // which reads as a code this build has never heard of.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::WorkerCompilerUnclassified,
                      .cause = DeclineCause::WorkerRefused },
    // A compiler that worker's machine killed -- its memory ceiling, its own shedding, or an
    // outside `SIGKILL`. Never `Compiled`, whose 137 would read as a compiler failure; and its own
    // cause, since an ADMITTED compile goes back into the queue rather than compiling here (#1770).
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::WorkerCompileKilled, .cause = DeclineCause::MemoryKilled },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NotLeader, .cause = DeclineCause::NoLeader },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NotAMember, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::Withdrawn, .cause = DeclineCause::Withdrawn },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NoCluster, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::InvalidClusterChange, .cause = DeclineCause::NotPermitted },
    // Cluster administration, which no compile reaches: a launcher can only ever
    // meet these by talking to something that is not the surface it thinks it is,
    // and that is a protocol disagreement rather than a fleet condition. Rows so
    // that neither arrives as `Unrecognised`, which reads exactly like a code this
    // build has never heard of.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::ClusterChangeInFlight, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::ClusterChangeNotNeeded, .cause = DeclineCause::NotPermitted },
    // A node's front door was full: its in-flight byte budget or its connection cap, which
    // this code does not distinguish. The launcher still compiles locally, as it does for a
    // withdrawn slot -- but the remedy is on that node, so it is tallied apart rather than read
    // as a fleet somebody else is using (#1667).
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::EndpointBusy, .cause = DeclineCause::NodeBusy },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::MalformedRegistration, .cause = DeclineCause::ProtocolMismatch },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::LeaseUnauthorized, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::LeaseEndpointMismatch, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::LeaseExpired, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::WorkerToolchainSurveyInFlight, .cause = DeclineCause::Withdrawn },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::RequestDeadlineExceeded, .cause = DeclineCause::Withdrawn },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::ForeignValueGeneration, .cause = DeclineCause::ProtocolMismatch },
    // Enrollment, which no compile reaches either: a LAUNCHER meeting it has reached a
    // surface it did not think it was talking to, exactly as the cluster rows above have.
    // A row so that it does not arrive `Unrecognised`, which reads as a peer from the
    // future while really being this build forgetting an entry.
    //
    // `NotPermitted` rather than `Withdrawn`, and the difference is what a launcher DOES:
    // withdrawn means retry somewhere else in a moment, and this does not clear without a
    // person. The joiner that legitimately meets it is a node's formation controller, which
    // does not go through this table at all -- it reads the same code through
    // `ReadEnrollReply`, where a full list is a WAIT rather than a refusal, because that
    // client is the one thing in the tree with a reason to keep asking.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::EnrollmentFull, .cause = DeclineCause::NotPermitted },
    // A fleet read, which no compile reaches: the same reasoning as the enrollment rows above.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::UnknownFleetSelector, .cause = DeclineCause::NotPermitted },
    // The node proof (#1428, #178). `NotPermitted` for the enrollment rows' reason and one more
    // that is specific to these: the LAUNCHER holds no node identity and never sends either verb,
    // so a compile cannot reach them at all -- and if one somehow did, *not permitted* is the
    // answer that makes the launcher compile locally and stop asking, which is right for a
    // refusal no retry can clear. The same holds for the identity rows after them: an unknown or
    // revoked key, and a joining verb sent unproven, are all answers to a NODE.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NodeProofUnchallenged, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NodeProofRejected, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NodeKeyUnknown, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NodeKeyRevoked, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NodeIdentityRequired, .cause = DeclineCause::NotPermitted },
    // A NODE's proof a node could not judge yet: retriable for the node that proves, and
    // unreachable from a compile, since the launcher proves nothing -- so the rows above' answer.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::RosterNotYetApplied, .cause = DeclineCause::NotPermitted },
    // Enrollment's, for `EnrollmentFull`'s reason above.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::EnrollmentHostFull, .cause = DeclineCause::NotPermitted },
    // A worker that can verify nobody's grant (#178): ONE machine declining the job it was
    // handed, and the machine is where the cause is -- cut off from the leader whose roster
    // it would need, or only reaching an ex-leader that withholds it. Not `NotPermitted`,
    // which points at this client's configuration, which is fine.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::GrantUnverifiable, .cause = DeclineCause::WorkerRefused },
    // A machine ticket refused: this machine is not admitted, its key was revoked, or the ticket
    // named another node or has lapsed. Usually fixed where this client stands rather than by
    // adding machines, so `NotPermitted`. The exception is one worker whose roster is stale and
    // does not yet hold this machine -- a worker behind its fleet's state, which another worker
    // would not share.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::TicketRefused, .cause = DeclineCause::NotPermitted },
    // An operator's control verb from a caller only `--fleet-open` admitted. The launcher sends no
    // control verb, so a compile cannot reach it; were one to, no retry clears it, which is
    // `NotPermitted`'s answer.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::IdentifiedCallerRequired, .cause = DeclineCause::NotPermitted },
    // The same verbs from an identified caller whose machine is no voter: no compile reaches it, and
    // no retry clears it until an operator promotes the machine, which is `NotPermitted` again.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::OperatorStandingRequired, .cause = DeclineCause::NotPermitted },
    // The fleet's shared cache, which no compile reaches: the launcher speaks FETCH and
    // STORE to its own machine and never the shared verbs, so meeting this means it reached a
    // surface it did not think it was talking to -- the enrollment rows' reasoning. A row so it
    // does not arrive `Unrecognised`, which reads as a peer from the future.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::NotSharedCache, .cause = DeclineCause::NotPermitted },
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::WorkerRejectedArgument, .cause = DeclineCause::ArgumentRefused },
    // FINGERPRINT-INPUTS, an operator's diagnostic no compile sends: meeting it means a launcher reached a surface it
    // did not think it was talking to -- the shared-cache row's reasoning, and a row so it does not read as a peer
    // from the future.
    DeclineCauseRow { .code = CompileCacheWire::ErrorCode::FingerprintInputsUnrecorded,
                      .cause = DeclineCause::NotPermitted },
};

/// Whether every refusal this build's wire header knows carries a classification.
///
/// Derived from `CompileCacheWire::ErrorTable` rather than restated, so a code added
/// there cannot silently arrive as `Unrecognised` -- which would read exactly like a
/// peer from the future while being this build forgetting a row. That is the
/// silence-reads-as-coverage failure one level up, and an opt-in list is how it
/// happens.
/// @return True when every wire error code has exactly one row here.
[[nodiscard]] consteval bool DeclineCausesAreTotal() noexcept
{
    for (auto const& known: CompileCacheWire::ErrorTable)
    {
        std::size_t rows = 0;
        for (auto const& row: DeclineCauseTable)
            if (row.code == known.code)
                ++rows;
        if (rows != 1)
            return false;
    }
    return true;
}

static_assert(DeclineCausesAreTotal(),
              "every CompileCacheWire::ErrorCode needs exactly one DeclineCauseTable row, or a refusal this "
              "build knows would be reported as one it has never heard of");

/// What an operator would do about the refusal a peer answered with.
/// @param code What the peer answered.
/// @return The operator action, or `Unrecognised` for a code this build has no row
///         for -- which `DeclineCausesAreTotal` limits to a NEWER peer.
[[nodiscard]] constexpr DeclineCause DeclineCauseFor(CompileCacheWire::ErrorCode code) noexcept
{
    for (auto const& row: DeclineCauseTable)
        if (row.code == code)
            return row.cause;
    return DeclineCause::Unrecognised;
}

/// Which exchange of a dispatch a refusal came from: the endpoint it dialled, and the verb it asked.
///
/// Both halves, because one endpoint answers several exchanges of one dispatch: a node serving the
/// scheduler and a worker on one merged surface is asked for the LEASE, refuses the COMPILE, and is
/// sent the RELEASE -- three exchanges at one address, and only the second declined the dispatch.
struct ExchangeSite
{
    std::string endpoint;   ///< Where the frame went, as `host:port`.
    std::uint8_t opcode {}; ///< The request's opcode byte, as the frame carried it.

    /// @return True when both name the same endpoint and verb.
    [[nodiscard]] bool operator==(ExchangeSite const&) const = default;
};

/// The result of one dispatch attempt.
struct DispatchResult
{
    DispatchStatus status { DispatchStatus::Unavailable };
    /// Which kind of decline, when `status` is `Declined`. Meaningless otherwise.
    ///
    /// The seed is `Unrecognised` because it is the row that claims least, and it is
    /// never observed on a real decline: `DeclinedBy` is the only way to build one
    /// and it always classifies. There is deliberately no "not classified" row --
    /// nothing could reach it, and a refusal nothing reaches is a series reading
    /// zero because the event is impossible rather than because it did not happen,
    /// which is why `EpochMismatch` was retired rather than left standing.
    DeclineCause decline { DeclineCause::Unrecognised };
    int exitCode { 0 };            ///< The remote compiler's exit code (Compiled only).
    std::vector<std::byte> object; ///< The compiled object, already decoded.
    std::string stdoutText;        ///< The remote compiler's stdout.
    std::string stderrText;        ///< The remote compiler's stderr.
    std::string detail;            ///< Why it was declined or unavailable; empty on success.
    /// Which worker ran it, by the endpoint it ADVERTISES -- the name the lease token signs,
    /// whichever address reached it. Set only when a worker compiled.
    std::string workerEndpoint;
    /// Which ADDRESS the compile that produced this result was sent to: the grant's dial
    /// hint, or the advertised name. `workerEndpoint` says which worker; this says how it
    /// was reached. Empty when no compile dial was attempted.
    std::string dialledEndpoint;
    /// The exchange whose refusal declined the dispatch, when `status` is `Declined`: the LEASE at
    /// whoever answered it, or the COMPILE at the worker the grant named. Never the RELEASE, which
    /// runs after a refused compile too and decides nothing about it.
    std::optional<ExchangeSite> declinedAt {};
    /// How the LEASE exchange ended at the transport, `None` when it completed. Read by
    /// the reachability memo, which remembers only `Unreached` -- a scheduler that was
    /// reached and then misbehaved is not one that is down.
    TransportFailure leaseTransport { TransportFailure::None };
    /// Which scheduler the last lease exchange went to: the configured one, or the leader
    /// a `NotLeader` named. The memo records only against the configured one.
    std::string leaseEndpoint;
    /// The ADVERTISED endpoint of a worker that nothing reached, so the next launcher
    /// excludes it. Empty otherwise.
    ///
    /// Set only when a dial at the worker's NAME made no connection at all
    /// (`MarksUnreachable`). A worker that was reached and then lost, outwaited or went
    /// quiet is UP, and so is one that refused the job or compiled; none of those is
    /// named here. Nor is a dial HINT that reached nothing while the name then answered:
    /// that is a stale address, not a dead machine.
    std::string unreachedWorker;
    /// The refusing peer's own message, on a `Declined` result; empty otherwise.
    ///
    /// Apart from `detail`, which formats an endpoint and the code's name around it for the
    /// verbose line: this is the part an operator ACTS on -- which argument a worker would not
    /// take, which ceiling a translation unit exceeded -- and it is what the invocation log
    /// records beside the fixed tally reason, so a refusal can be acted on without `-v` and
    /// without the node's counters.
    std::string refusal;
    /// What a compile the worker's machine killed held when it died (`worker-compile-killed`'s trailer, #1770): the
    /// lower bound its admission is settled `Killed` with. Disengaged for every other result, and for a kill nobody
    /// measured.
    std::optional<std::uint64_t> killedPeakBytes {};

    /// @return True when a worker actually ran the compiler.
    [[nodiscard]] bool Ran() const noexcept
    {
        return status == DispatchStatus::Compiled;
    }
};

/// How to name a worker and the address that reached it, in a line an operator reads.
///
/// The name alone when the dial went to the name, and `<name> at <address>` when it went
/// to a dial hint: the two can both work (split-horizon DNS over a VPN), so a line naming
/// only the worker cannot say which one the compile used. ONE spelling for the failure
/// messages `Dispatch` builds and the success lines the launcher prints.
/// @param worker The worker by the endpoint it advertises; may be empty.
/// @param dialled The address the compile was sent to; may be empty.
/// @return The phrase; the non-empty one of the two when only one is set, and empty when
///         neither is.
[[nodiscard]] inline std::string WorkerAt(std::string_view worker, std::string_view dialled)
{
    if (dialled.empty() || dialled == worker)
        return std::string { worker };
    if (worker.empty())
        return std::string { dialled };
    return std::format("{} at {}", worker, dialled);
}

/// `WorkerAt` for a finished dispatch.
/// @param result What `Dispatch` returned.
/// @return Which worker the compile went to, and at which address when that was a hint;
///         empty when no compile dial was attempted.
[[nodiscard]] inline std::string DescribeWorkerReached(DispatchResult const& result)
{
    return WorkerAt(result.workerEndpoint, result.dialledEndpoint);
}

/// Everything one dispatch needs.
struct DispatchRequest
{
    std::string_view schedulerEndpoint; ///< Where to ask for a worker.
    std::string_view fingerprint;       ///< This client's toolchain identity.
    std::string_view objectKey;         ///< The cache key, for duplicate suppression.
    std::span<std::string const> args;  ///< Already filtered by `RemoteCompileArgs`.
    /// The family of the driver `args` are spelled for -- the client's, which the
    /// fingerprint binds to the worker's. Read against `DeniedArguments` before anything
    /// is asked of the fleet.
    DriverFamily family;
    std::string_view preprocessed; ///< The translation unit, preprocessed.
    /// The translation unit's path, as the build system spelled it, and it travels
    /// WHOLE (#660).
    ///
    /// A compiler with debug info on records the name of the file it was handed, and
    /// clang takes that from the input path rather than from the `#line` marker -- so
    /// truncating this to a base name left a dispatched object recording the worker's
    /// per-job scratch directory, which differs between two dispatches of one
    /// translation unit under one cache key. The worker maps its scratch path back to
    /// this spelling; it never opens it and never joins it to a path.
    std::string_view sourceName;
    /// The directory this client's own compile runs in, and what its own
    /// `-fdebug-prefix-map` rules spell that as -- from `MappedCompileDirectory`. Both
    /// empty when the build maps nothing, which is what tells the worker to map nothing
    /// either.
    std::string_view compileDir;
    std::string_view compileDirReplacement;

    /// The source path as the build system spelled it, RAW, and what this client's own
    /// `-fdebug-prefix-map` rules make of it -- which is `sourceName` above.
    ///
    /// **Two operands, because `sourceName` is one** (#883). gcc takes `DW_AT_name`
    /// from the `#line` marker in the preprocessed text, which names the CLIENT's path,
    /// and no rule the worker builds from its own scratch directory can match that. So
    /// the worker needs to be told what the compiler will emit AND what it should say
    /// instead; `sourceName` is already the mapped half and cannot also be the raw one.
    ///
    /// Empty when nothing maps the source, which is the ordinary case -- a relative
    /// source argument matches no rule. Both empty or both set: a half-filled pair is
    /// malformed and the worker refuses it, exactly as the compilation-directory pair.
    std::string_view sourceRoot;
    std::string_view sourceRootReplacement;

    /// Workers this client could not reach moments ago, by the endpoint they advertise,
    /// newest first -- the reachability memo's `Fresh(WorkerUnreached)`. Sent on the LEASE
    /// so the scheduler grants somebody else; empty is the ordinary case.
    ///
    /// Taken BEFORE this dispatch, so it can never name the worker this dispatch is about
    /// to be granted: a worker this dispatch fails to reach comes back as
    /// `DispatchResult::unreachedWorker`, for the NEXT launcher. The wire takes at most
    /// `CompileCacheWire::MaxLeaseExclusions`, the newest ones, which is also as many as
    /// the memo keeps.
    std::span<std::string const> excludedWorkers {};

    /// What a person calls this client's toolchain, e.g. `cl 19.44.35207`, from `ToolchainLabel`;
    /// empty when there is nothing to call it.
    ///
    /// Sent with the LEASE so a scheduler with no worker for `fingerprint` can say WHICH compiler
    /// nobody serves. Display only: nothing matches on it, and the fingerprint decides.
    std::string_view toolchainLabel {};

    /// The root-relative source path an ADMITTED compile was queued under (`AdmitRequest::sourcePath`),
    /// echoed on the compile request so the worker can key the peak it measures. Read only by the
    /// `AdmitTicket` overload of `Dispatch`; empty when unknown.
    std::string_view admissionSourcePath {};

    /// Whether the leader already granted this compile in this invocation, so the LEASE says it asks again for one
    /// compile (`CompileCacheWire::AskOrigin`) and the leader's demand history counts it once.
    CompileCacheWire::AskOrigin askOrigin { CompileCacheWire::AskOrigin::First };

    /// Whether a granted worker is this client's own machine (`GrantNamesOwnMachine`), asked of a LEASE
    /// grant before anything is sent: a leader that does not keep a machine off its own workers (#1745)
    /// is answered by releasing the lease and compiling here. Asked with the address the compile dials
    /// first (`FirstDialedOf`), so a ticket minted to ask is the one that dial presents. Empty asks nothing.
    std::function<bool(std::string_view firstDialed, std::span<std::byte const> workerKey)> ownMachine {};
};

/// The address a grant's compile dials first: its dial hint when that is one to dial, else its name.
/// @param endpoint The worker the grant names.
/// @param dialHint What the grant relayed beside the name; may be empty.
/// @return The `host:port` dialled first.
[[nodiscard]] std::string FirstDialedOf(std::string_view endpoint, std::string_view dialHint);

/// The result for a grant that named this client's own machine: declined `DeclineCause::OwnMachine`,
/// and nothing was sent.
/// @param endpoint The worker the grant named.
/// @return The result.
[[nodiscard]] DispatchResult OwnMachineGrant(std::string_view endpoint);

/// Ask the scheduler for a worker and have it compile this translation unit.
///
/// Three exchanges, each a request/reply on a fresh connection: a `Lease` to the
/// scheduler, a `Compile` to whichever worker it named, and a `Release` back to the
/// scheduler saying the job is over. Two of the three are short and one is as long
/// as a compile, which is why `DispatchBudgets` carries two deadlines rather than
/// one. The client never waits in a queue — a scheduler with nothing free refuses
/// immediately, and the caller compiles locally. That is not a fallback bolted on
/// afterwards; it is why the scheduler is allowed to refuse at all.
///
/// **A grant carrying a dial hint is compiled at the hint first**, under
/// `AtDialHint`'s short connect ceiling, and at the advertised name only when
/// `RetriesAtAdvertisedName` says nothing ran at the hint. The token signs the NAME
/// either way, so a hint that lands on another fleet worker is refused there rather than
/// compiled. The retry gets what is left of the grant at that moment, never a fresh
/// budget, and it is still the one lease, released once.
///
/// **The release is not optional and not the caller's to remember.** A lease
/// suppresses every other client's attempt at the same key, so one that is never
/// resolved pins that key for the scheduler's whole lease timeout — ten minutes by
/// default (#212). It therefore happens here, on every path out of the compile,
/// rather than being handed back for the caller to do: expiry exists for a client
/// that *died*, not for one that forgot. It costs a second connection to the
/// scheduler per dispatched translation unit; the one the grant arrived on cannot
/// carry it, because that port sweeps a connection idle for five seconds and a
/// compile is longer than that.
///
/// The residual, deliberately: the lease is resolved when the compile ends, and the
/// caller stores the object afterwards, so for the length of that store the key is
/// neither in flight nor in the cache and a client arriving inside that window can
/// be granted a lease for work already done. It costs one duplicate compile of one
/// object, and the alternative — holding the lease across work this function does
/// not control, on paths where the caller may legitimately never store at all — is
/// how a lease comes to be resolved by expiry again.
///
/// **The object comes back to the client, and the client stores it.** A worker is
/// never given cache credentials. Today a `STORE` is trusted because whoever stores
/// compiled the thing themselves, so the worst they can do is poison their own key
/// space with something they would have gotten anyway. If workers stored, one rogue
/// worker would poison keys every other machine fetches. Routing the result back
/// through the client keeps that trust model exactly as it is, and needs no new
/// authorization anywhere.
///
/// @param exchange How to reach the scheduler and the worker.
/// @param request The job.
/// @param budgets The deadlines each leg runs under.
/// @param credential Presented to both peers; default-constructed sends none.
/// @param acceptedCodecs What this client can decode, most-preferred first.
/// @param clock Where "now" comes from, so a case can make the `LEASE` round trip take
///        a visible amount of time. Null means this process's own `core::platform::SteadyClock`, which
///        is the same *inject it, null is the real one* spelling `ReactorServerOptions`
///        uses -- the alternative, a defaulted reference to a function-local static, is
///        ambient state wearing a parameter's clothes. Only ever read for
///        `UnderGrantedLease`'s `spent`; every other deadline here belongs to the
///        exchange.
/// @return What happened. Never throws; every failure is a status.
[[nodiscard]] DispatchResult Dispatch(IEndpointExchange& exchange,
                                      DispatchRequest const& request,
                                      DispatchBudgets const& budgets = {},
                                      Credential const& credential = {},
                                      CompileCacheWire::CodecList const& acceptedCodecs = {},
                                      core::platform::IClock* clock = nullptr);

/// Whether a dispatch ended in a worker refusing a job the leader admitted, for a reason a
/// re-queue answers: the worker is full, cordoned or stopping (`NoCapacity`), or out of memory
/// budget (`EndpointBusy`) -- the named causes of R7.
///
/// Any other way a dispatch fails is not this: an unreachable worker, a refused argument or a
/// crossed reply is not cured by asking the queue again.
/// @param result What `Dispatch` returned.
/// @return True when the COMPILE exchange itself was declined for capacity.
[[nodiscard]] bool IsWorkerCapacityRefusal(DispatchResult const& result) noexcept;

/// Whether a dispatch ended in the worker's machine killing the compiler for memory (`worker-compile-killed`,
/// `DeclineCause::MemoryKilled`), answered on the COMPILE exchange itself.
///
/// What sends an admitted compile back into the queue as `AskOrigin::AfterKill` rather than compiling it here at
/// once (#1770). A kill met on any other exchange is not one: only a worker that ran the compiler can have killed it.
/// @param result What `Dispatch` returned.
/// @return True when the COMPILE exchange was declined because its compiler was killed.
[[nodiscard]] bool IsWorkerCompileKilled(DispatchResult const& result) noexcept;

/// Have the worker an ADMISSION granted compile this translation unit.
///
/// The queue already did what the first two legs of the lease `Dispatch` do: it chose the worker
/// and minted the token, so this is the compile leg alone. **No `LEASE` and no `RELEASE`**: the
/// leader holds the lease for as long as the launcher holds its admission connection
/// (`IAdmitSession`), and resolves it from `SETTLE` or from that connection's end -- a release sent
/// from here would be a second owner of the same fact.
///
/// **The grant's age starts at `ticket.receivedAt`** (R2), never at when the launcher asked: a
/// request that queued for twenty minutes holds a grant that is seconds old. What is left of the
/// compile budget is measured from there, against the lifetime the leader minted the token with and
/// relayed beside it (`AdmitTicket::lifetime`) -- and the worker enforces the token's real expiry
/// whatever this side believes. A grant naming no lifetime leaves the compile budget as it is.
///
/// The worker's key, which the reply must be sealed under (W-4), is the one the leader relayed beside
/// the token (`AdmitTicket::workerKey`), never read out of it: this client verifies no claims. A
/// grant naming none sends nothing. An admission names no dial hint, so the advertised name is
/// dialled.
/// @param exchange How to reach the worker.
/// @param request The job. `schedulerEndpoint` and `fingerprint` are unused here beyond what the
///        compile request states.
/// @param ticket The grant: a `Worker` ticket naming the endpoint and carrying the token.
/// @param budgets The deadlines the compile leg runs under.
/// @param credential Presented to the worker.
/// @param acceptedCodecs What this client can decode.
/// @param clock Where "now" comes from; null means a `core::platform::SteadyClock`.
/// @return What happened. Never throws; every failure is a status.
[[nodiscard]] DispatchResult Dispatch(IEndpointExchange& exchange,
                                      DispatchRequest const& request,
                                      AdmitTicket const& ticket,
                                      DispatchBudgets const& budgets = {},
                                      Credential const& credential = {},
                                      CompileCacheWire::CodecList const& acceptedCodecs = {},
                                      core::platform::IClock* clock = nullptr);

/// Split a COMPILE request's argument field back into arguments.
///
/// The inverse of what `Dispatch` encodes, and the worker's half of it. One
/// length-prefixed field per argument rather than a joined string, because an
/// argument may contain a space and a receiver splitting on whitespace would turn
/// `-DMSG=hello world` into two flags.
///
/// A truncated field yields **nothing**, never a prefix: a partial argument list is
/// a different compile from the one that was authorized, and running it would
/// produce an object nobody asked for.
/// @param field The encoded argument field.
/// @return The arguments, or an empty list when the field is malformed.
[[nodiscard]] std::vector<std::string> DecodeArgs(std::span<std::byte const> field);

/// The toolchain label this project's clients send a scheduler: their own, unless a scheduler would
/// refuse what carries it.
///
/// A scheduler KEEPS the label -- a LEASE's for `unserved-toolchain`, a REGISTER's in the worker's
/// entry -- so it refuses the whole request whose label is not UTF-8 or is longer than
/// `CompileCacheWire::MaxToolchainLabelBytes`, rather than keep it. The label is display only --
/// nothing matches on it -- so sending one of those would trade a compile's distribution, or a
/// worker's place in the fleet, for a name; sending none loses only the name. The same predicate and
/// the same bound the scheduler refuses by, so the two ends cannot disagree about which labels travel.
/// @param label What `ToolchainLabel` called the compiler.
/// @return @p label, or empty when a scheduler would refuse it.
[[nodiscard]] std::string_view SendableToolchainLabel(std::string_view label);

/// Why a scheduler would refuse what carries @p label, in words for a log line -- the one
/// predicate `SendableToolchainLabel` answers by, so the two cannot disagree. Text is asked
/// first, as the scheduler asks it.
/// @param label What `ToolchainLabel` called the compiler.
/// @return The reason, or nullopt when the label travels.
[[nodiscard]] std::optional<std::string> ToolchainLabelWithheldBecause(std::string_view label);

// The exchange that talks over real TCP connections is `MakeTcpExchange()` in
// `ReactorExchange.hpp`, deliberately not here. It needs a reactor, and this header
// is compiled into the compile NODE as well -- which wants `DecodeArgs` and the
// request types and has no use for a client's dialling machinery. Declaring the
// factory beside the reactor keeps that link honest instead of costing the node a
// translation unit it never calls.

} // namespace Pace::Cc
