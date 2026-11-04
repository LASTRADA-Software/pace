// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <Pace/Cluster/SplitEvidence.hpp>
#include <Pace/Core/Ed25519.hpp>
#include <Pace/Core/EnumTable.hpp>
#include <Pace/Core/Logger.hpp>
#include <Pace/Distributed/AdmissionQueue.hpp>
#include <Pace/Distributed/FleetSample.hpp>
#include <Pace/Distributed/IClusterAdmin.hpp>
#include <Pace/Distributed/LeaseTable.hpp>
#include <Pace/Distributed/LeaseToken.hpp>
#include <Pace/Distributed/PeakEstimates.hpp>
#include <Pace/Distributed/UnservedToolchains.hpp>
#include <Pace/Distributed/WorkerRegistry.hpp>
#include <Pace/Metrics/IMetricsSink.hpp>
#include <Pace/Protocol/CompileCacheWire.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <core/platform/Clock.hpp>

namespace Pace::Distributed
{

/// Whether this node currently speaks for the cluster.
///
/// An `enum class` rather than the `bool` a leadership check naturally returns,
/// because the third state already exists: during an election nobody leads, and
/// `Candidate` is neither "yes" nor a mistake. It is spelled apart from
/// `Consensus::Role` deliberately -- that type describes what the *consensus*
/// algorithm thinks, this one what the *scheduler* is allowed to do, and a node
/// that leads but has not yet caught up on its own log is the case where the two
/// answers differ.
/// Scheduler term zero: a term no Raft election produces, since terms start at one.
///
/// No production node is in it any more (#178): every scheduler runs consensus -- a lone one
/// is a cluster of one -- and takes its term from the consensus tier's role. It is kept, and
/// named, for a component driven WITHOUT consensus: a test that sets a role and asserts
/// nothing about terms, and `Testing::FleetHarness`, whose leadership is a role flip. Named
/// rather than a bare `0` because the term goes inside every lease grant (#322), and a literal
/// at a call site is exactly how somebody later reads it as "unknown".
inline constexpr std::uint64_t StandaloneSchedulerTerm = 0;

enum class SchedulerRole : std::uint8_t
{
    /// Not the leader. Refuse and redirect if a leader is known.
    Follower = 0,
    /// No leader is known -- an election is in progress.
    Undecided,
    /// This node leads and may hand out capacity.
    Leader,
    Last, ///< Not a role, and has no row: the length of a table keyed by one.
};

/// Whether the peer asking has earned the fleet's capacity.
///
/// The anti-leeching decision, named for what it *is* rather than for the check
/// that produces it. Zero is `Outsider` so a default-constructed request cannot
/// accidentally be admitted: the direction a mistake has to fail in.
/// A private, in-process enum: no wire and no file carries it, so the explicit `= 0` is
/// the only value spelled and the rest may be reordered freely.
///
/// `Forgotten` is not a weaker `Outsider`: it says a machine was admitted and a POSITIVE act
/// removed it -- the cluster revoked its key (#178, #1555). Every decision here tests for `Member`, so a third value fails
/// closed at all of them; what it buys is the DISTINCTION, which is what a per-surface
/// counted refusal and an operator's remedy need. `PrecedenceOf` is why it survives being
/// composed -- see `AnyOfMembership`.
enum class Membership : std::uint8_t
{
    /// Not a cluster member. Still served the cache; never handed a worker.
    Outsider = 0,
    /// An authenticated member of this cluster.
    Member,
    /// A machine whose key a `--cluster-forget` revoked. Refused, and counted apart from an
    /// ordinary outsider, because a decommissioned machine still dialling is an event.
    Forgotten,
    /// The count, for a table over this enum.
    Last,
};

/// Which participant in the admission fold produced an answer.
///
/// Admission is a fold over several routes, and the question an operator asks after changing one
/// of them is *which one decided* (#1471). **No route is an address**: a machine that is not this
/// one is admitted by a key it proved or a ticket it presented, or by `--fleet-open`, never by
/// where it dials from -- so the routes are this machine, the open policy, and the two kinds of
/// key evidence, with the revocation that outranks them all.
///
/// **There is no `None`.** An empty `MembershipParticipantSet` already says nobody decided, and an
/// enumerator meaning *nothing* would be a contradiction the moment it sat in a set beside a real
/// route. The zero row is `Reserved` instead, which no decision can name (`Add` ignores it).
///
/// A private, in-process enum -- no wire and no file carries it; the wire mirror is
/// `Distributed/MembershipWire.hpp` -- so only the zero value is spelled and the rest may be
/// reordered freely.
enum class MembershipParticipant : std::uint8_t
{
    /// RESERVED (was `FleetMemberList`). Never a live participant: `MembershipParticipantSet::Add`
    /// ignores it, so no decision can name it, and `EnumTable`'s zero row stays a reserved row.
    Reserved = 0,
    /// The caller is on this machine (`LoopbackMembership`): a process here already has this
    /// machine's CPU, and the `pace-cc` a developer runs against their own node is the reason
    /// the node exists.
    Loopback,
    /// A policy that admits everybody (`OpenMembership`, `--fleet-open`): one machine, or a fleet
    /// whose reachability is its boundary.
    OpenPolicy,
    /// A caller that PROVED, on this connection, an identity key the cluster holds live for the id
    /// it claimed (`ProveNode`, sealed; #178, [#1428](https://github.com/LASTRADA-Software/pace/issues/1428)).
    /// The one route that satisfies `CompileCacheWire::IdentityRequirement::ProvenNodeOnly`.
    ProvenIdentity,
    /// A caller whose AUTH presented a machine ticket this connection VERIFIED, signed by a key the
    /// cluster holds live. Admits a CALLER -- a lease, a status, a cache request -- and never stands
    /// in for a proof: a ticket does not satisfy `ProvenNodeOnly`.
    MachineTicket,
    /// Either kind of key evidence names a key the cluster has REVOKED: the forgotten machine itself
    /// (#178). `Forgotten`, so it outranks every admission route, loopback and `--fleet-open`
    /// included. Asked on every verb, so a key revoked while the connection is open refuses the next.
    KeyTombstone,
    /// The count, for a table over this enum.
    Last,
};

/// How a connection showed which key it speaks for: the two kinds of evidence `ExplainKey` is asked
/// about, each naming its own admission route.
///
/// A private, in-process enum -- no wire and no file carries it -- so the values are free.
enum class KeyEvidence : std::uint8_t
{
    SessionProof,  ///< A `ProveNode` handshake this connection verified.
    MachineTicket, ///< An AUTH ticket this connection verified.
    Last,          ///< The count, for a table over this enum.
};

/// Which kinds of key evidence named a REVOKED key: the half of a `Forgotten` answer that decides
/// what the caller may be TOLD (`RevocationIsProven`).
///
/// **A ticket is not possession.** A proof is a signature over this handshake, so the machine at
/// the other end holds the revoked key and is told what happened to it. A ticket is bytes, and
/// anybody who captured one presents it as well as its machine does; told `revoked`, that holder
/// learns the machine was forgotten -- a third party's roster fact, before admission. So the
/// evidence travels with the verdict, set where the key was asked about, and a gate reads it
/// rather than inferring it from which facts a connection happens not to carry.
struct KeyEvidenceSet
{
    /// One bit per enumerator, indexed by its value.
    std::uint8_t bits { 0 };

    static_assert(static_cast<std::size_t>(KeyEvidence::Last) <= 8,
                  "KeyEvidenceSet holds one bit per kind of key evidence in a std::uint8_t");

    /// @param evidence A kind of key evidence.
    /// @return This set, with @p evidence added.
    constexpr KeyEvidenceSet& Add(KeyEvidence evidence) noexcept
    {
        bits |= static_cast<std::uint8_t>(1U << static_cast<unsigned>(evidence));
        return *this;
    }

    /// @param other Evidence to include as well.
    /// @return This set, unioned with @p other.
    constexpr KeyEvidenceSet& Add(KeyEvidenceSet other) noexcept
    {
        bits |= other.bits;
        return *this;
    }

    /// @param evidence A kind of key evidence.
    /// @return Whether @p evidence is in this set.
    [[nodiscard]] constexpr bool Has(KeyEvidence evidence) const noexcept
    {
        return (bits & static_cast<std::uint8_t>(1U << static_cast<unsigned>(evidence))) != 0;
    }

    [[nodiscard]] constexpr bool operator==(KeyEvidenceSet const&) const = default;
};

/// Which routes produced an answer: a set, never one winner.
///
/// **A set because more than one route can be right at once, and reporting one of them is the
/// defect #1471 is about.** Admission is a fold by `PrecedenceOf`, and two routes answering
/// `Member` tie -- a connection may both prove a key and present a ticket, or be on this machine
/// and under `--fleet-open`. Keeping only the first is a wrong answer to the operator's actual
/// question: told one route decided, they change it and find the caller still served by the other.
///
/// Empty means nobody decided -- the fold consulted no participant, or every one answered
/// `Outsider`, which is a refusal by ABSENCE rather than by row. That is the same distinction this
/// tree draws for `--allow-compile-arg`, and it is why there is no `None` enumerator to collide
/// with it.
struct MembershipParticipantSet
{
    /// One bit per enumerator, indexed by its value.
    std::uint8_t bits { 0 };

    static_assert(static_cast<std::size_t>(MembershipParticipant::Last) <= 8,
                  "MembershipParticipantSet holds one bit per participant in a std::uint8_t; a "
                  "ninth route needs a wider mask here, and the failure must be a BUILD error "
                  "rather than a silently dropped attribution");

    /// @param participant The route to include. `Reserved` is ignored: no decision can name it.
    /// @return This set, with @p participant added.
    constexpr MembershipParticipantSet& Add(MembershipParticipant participant) noexcept
    {
        if (participant == MembershipParticipant::Reserved)
            return *this;
        bits |= static_cast<std::uint8_t>(1U << static_cast<unsigned>(participant));
        return *this;
    }

    /// @param other Routes to include as well.
    /// @return This set, unioned with @p other.
    constexpr MembershipParticipantSet& Add(MembershipParticipantSet other) noexcept
    {
        bits |= other.bits;
        return *this;
    }

    /// @param participant The route to ask about.
    /// @return Whether @p participant is in this set.
    [[nodiscard]] constexpr bool Has(MembershipParticipant participant) const noexcept
    {
        return (bits & static_cast<std::uint8_t>(1U << static_cast<unsigned>(participant))) != 0;
    }

    /// @return Whether no route decided.
    [[nodiscard]] constexpr bool Empty() const noexcept
    {
        return bits == 0;
    }

    /// @return How many routes decided.
    [[nodiscard]] constexpr std::size_t Count() const noexcept
    {
        return static_cast<std::size_t>(std::popcount(bits));
    }

    [[nodiscard]] constexpr bool operator==(MembershipParticipantSet const&) const = default;
};

/// What an admission route says about WHO the caller is, which an operator's control verbs are
/// decided from: the `standing` column of `MembershipRoutes`.
///
/// **A private, in-process enum** -- no wire and no file carries it -- so only the zero value is
/// spelled, and the zero value is the one that confers nothing.
enum class CallerStanding : std::uint8_t
{
    /// The route admits a caller without saying who it is: `--fleet-open`, a tombstone, no route.
    Anonymous = 0,
    /// The route names a MACHINE the roster holds -- a proven key or a verified ticket -- and that
    /// machine has an operator's standing only while its seat in the applied state is a voter's
    /// (`MembershipDecision::votedBy`). A ticket proves a machine, never an operator.
    MachineSeat,
    /// The route is an operator's standing by itself: the caller is on the asked node's own machine.
    Operator,
};

/// One row of `MembershipRoutes`.
struct MembershipRouteTrait
{
    MembershipParticipant route; ///< The admission route.
    CallerStanding standing;     ///< What it says about who the caller is (`CallerStanding`).
};

/// What each admission route says about WHO the caller it admits is: the column an operator's
/// CONTROL verbs are decided from (`CompileCacheWire::IdentityRequirement::OperatorStanding`, and
/// its prerequisite `IdentifiedCaller`).
///
/// **`OpenPolicy` never identifies.** `--fleet-open` admits everybody, so a caller it admits is
/// anybody who can route to the port -- a caller the fleet may SERVE, never one that may decide
/// who is in it: on an open node, an anonymous caller that could approve its own enrollment is the
/// whole admission policy undone by one flag. `KeyTombstone` admits nobody, and `Reserved` is no
/// route.
///
/// **A proven key and a verified ticket identify a MACHINE, and that is all they do.** Any process
/// on a machine the fleet admitted can have its node mint a ticket, so a ticket that stood for an
/// operator made every process on every laptop an operator of the whole fleet -- `fleet-open`, the
/// shared cache, a forget, an auto-approve window. So each confers an operator's standing only
/// while the machine it names holds a voter's seat. **Loopback is an operator** at the node being
/// asked: a process on this machine already has it.
///
/// A COLUMN rather than a list at the gate, so a route added later answers this question by
/// declaring its row -- `RowsInEnumeratorOrder` fails the build if it arrives without one.
inline constexpr EnumTable<MembershipParticipant, MembershipRouteTrait> MembershipRoutes { {
    { .route = MembershipParticipant::Reserved, .standing = CallerStanding::Anonymous },
    { .route = MembershipParticipant::Loopback, .standing = CallerStanding::Operator },
    { .route = MembershipParticipant::OpenPolicy, .standing = CallerStanding::Anonymous },
    { .route = MembershipParticipant::ProvenIdentity, .standing = CallerStanding::MachineSeat },
    { .route = MembershipParticipant::MachineTicket, .standing = CallerStanding::MachineSeat },
    { .route = MembershipParticipant::KeyTombstone, .standing = CallerStanding::Anonymous },
} };

static_assert(RowsInEnumeratorOrder(MembershipRoutes, &MembershipRouteTrait::route),
              "MembershipRoutes must hold one row per MembershipParticipant, in enumerator order");

/// @param route An admission route.
/// @return What it says about who the caller is (`MembershipRoutes`).
[[nodiscard]] constexpr CallerStanding StandingOfRoute(MembershipParticipant route) noexcept
{
    return MembershipRoutes[static_cast<std::size_t>(route)].standing;
}

/// Whether any route in @p routes identifies the caller it admitted.
/// @param routes The routes that admitted a caller.
/// @return True when at least one of them is an identifying route (`MembershipRoutes`).
[[nodiscard]] constexpr bool AnyRouteIdentifies(MembershipParticipantSet routes) noexcept
{
    return std::ranges::any_of(MembershipRoutes, [routes](MembershipRouteTrait const& row) {
        return row.standing != CallerStanding::Anonymous && routes.Has(row.route);
    });
}

/// One admission answer and every route that produced it.
///
/// Returned by the seam's ONE virtual, so the figure a status verb reports and the verdict a
/// surface enforces are the same computation rather than two folds kept in step by discipline.
struct MembershipDecision
{
    Membership verdict { Membership::Outsider }; ///< What the fold concluded.
    MembershipParticipantSet decidedBy {};       ///< Every route that concluded it.
    KeyEvidenceSet revokedBy {};                 ///< For `Forgotten`: how the revoked key was shown.

    /// For `Member`: the key evidence whose machine holds a VOTER's seat in the applied state --
    /// what turns a `CallerStanding::MachineSeat` route into an operator's standing. Set by the key
    /// roster in the same answer as the route it attributes, so a key and its seat are never read
    /// from two different publishes.
    KeyEvidenceSet votedBy {};

    [[nodiscard]] bool operator==(MembershipDecision const&) const = default;
};

/// A verdict with @p participant named as its author -- EXCEPT `Outsider`.
///
/// **`Outsider` is never attributed.** It is `PrecedenceOf` 0 and loses to every other
/// participant: an oracle answering it has no OPINION about the caller rather than an answer it
/// produced, and naming the author of a silence would report a route as the reason a host was
/// refused when that route never mentioned it. That confident wrong signal is the thing #1471
/// exists to remove, so the rule is asked here and nowhere else.
///
/// A free function rather than a member, because the rule is a property of this VOCABULARY and is
/// true of every `IMembershipOracle`: it began as a protected member of one host-list oracle, where
/// most of the implementations could not reach it and each would have restated it.
///
/// **And a participant that is `Reserved` has no opinion either.** `Add` cannot record it, so
/// attributing a `Member` to it would ADMIT with an empty set -- the admission nobody claims,
/// which is the same confident wrong signal from the other side. A mislabelled participant
/// therefore fails CLOSED: it is silent, and silence admits nobody.
/// @param verdict What the oracle answered.
/// @param participant Which route it is, used only when the verdict is not `Outsider`.
/// @return The verdict, attributed unless it is `Outsider` or the participant is `Reserved`, in
///         which case no opinion at all.
[[nodiscard]] constexpr MembershipDecision DecidedBy(Membership verdict, MembershipParticipant participant) noexcept
{
    if (verdict == Membership::Outsider || participant == MembershipParticipant::Reserved)
        return {};
    return { .verdict = verdict, .decidedBy = MembershipParticipantSet {}.Add(participant) };
}

/// Which answer wins when several oracles disagree: **forgotten beats member beats
/// outsider**.
///
/// A forget has to outrank every admission route, or the decommissioning case this exists for
/// cannot work: `Forgotten` is produced only by `KeyTombstone` now -- a revoked key, whichever
/// evidence named it -- and it beats this machine's own loopback and `--fleet-open`, so a
/// forgotten machine is refused from every address. The composer folds on this rather than
/// `any_of`, which flattened every non-`Member` answer to `Outsider` and destroyed the
/// distinction with no diagnostic.
///
/// @param membership An answer.
/// @return Its rank, higher winning.
[[nodiscard]] constexpr std::uint8_t PrecedenceOf(Membership membership) noexcept
{
    switch (membership)
    {
        case Membership::Forgotten:
            return 2;
        case Membership::Member:
            return 1;
        case Membership::Outsider:
            return 0;
        case Membership::Last:
            break;
    }
    return 0;
}

/// Everything the scheduler needs to know about the caller, gathered by the
/// transport before it asks.
///
/// A struct rather than three parameters because two of them are strings and the
/// remaining pair would be silently exchangeable at every call site -- and because
/// a fourth fact about a caller is exactly the kind of thing PR 8's resource-aware
/// scheduling adds.
struct CallerContext
{
    /// Is this peer a member of the cluster?
    Membership membership { Membership::Outsider };

    /// The peer's **host**, as the kernel reports it -- never a name the peer
    /// chose.
    ///
    /// This used to say "who the peer says it is, for logs; never trusted for a
    /// decision", and every clause of that was wrong. The transport fills it from
    /// `core::net::ISocket::PeerAddress()` and hands the *same* string to the membership
    /// oracle, so it is already the basis of the one decision on this surface that
    /// matters -- and it is the only fact here a caller cannot forge.
    ///
    /// Correcting it is not cosmetic. A comment saying this cannot be trusted is a
    /// comment telling the next person that tying a registration to where it came
    /// from is impossible, which is how #242 stayed open: the fact needed to check
    /// an endpoint was already in the struct, disclaimed.
    ///
    /// A bare host, never an endpoint: a peer dials from an **ephemeral source
    /// port**, so there is no port here to compare anything against.
    ///
    /// It can legitimately be empty -- `core::net::formatPeerAddress` answers that for a peer
    /// whose family is unknown or whose `getpeername` failed -- so anything reading
    /// it must decide what an unnameable caller means rather than assume a host.
    ///
    /// **Owned, not a view, and this struct is deliberately not named `*View`**
    /// ([#395](https://github.com/LASTRADA-Software/pace/issues/395)). It was a
    /// `std::string_view` in a type whose name promised nothing, which is the third
    /// instance of #366's rule after `CapacityFields` and
    /// `CompileResult`/`CodecEnvelope`: **a `*View` type borrows and says so;
    /// anything else owns.**
    ///
    /// The rule leaves the choice per type -- own when the result outlives the
    /// buffer, stay a named view when every consumer reads it in scope AND something
    /// depends on not copying. Both clauses have to hold to keep a view, and the
    /// second does not. Measured against a real `Register` round trip, gcc-release,
    /// three runs: one owned 36-character peer id costs **4.5-4.7 ns** against
    /// **1.4-2.0 us**, which is **0.23-0.34%**. Nothing here depends on not copying.
    ///
    /// And the two mistakes are not commensurable. A wrong view is a **membership
    /// decision read from freed memory** -- this field is the kernel's peer host and
    /// the admission decision is made from it, so the failure mode is a trust
    /// boundary evaluated against garbage. A wrong copy is four nanoseconds. That
    /// asymmetry is why this is a different call from `CapacityFields`, which decided
    /// nothing about who is admitted.
    ///
    /// The pre-auth path copies where it used to borrow, because `RefusePeer` is
    /// handed a `std::string_view` and has no owned string to move from. It is not
    /// usually an ALLOCATION: any IPv4 or loopback host fits libstdc++'s 15-character
    /// SSO buffer, so the malloc arrives only for long hosts, which in practice means
    /// IPv6. Either way it is **not** the class of thing #285 hardens against -- what
    /// that change protects is buffering an attacker-*sized* payload before
    /// admission, and a fixed-width copy of a peer host, behind a request that has
    /// already cost a syscall, is not an amplifier.
    std::string peerId {};

    /// The node id this connection PROVED, engaged only while the identity key it proved is LIVE in
    /// the cluster's roster (#178).
    ///
    /// What the verbs a joining machine sends require (`CompileCacheWire::IdentityRequirement`):
    /// loopback, `--fleet-open` or a verified machine TICKET admit a caller, never a machine into
    /// the fleet -- only a session proof does (`MembershipParticipant::ProvenIdentity`). Disengaged
    /// for every connection that proved nothing, for one admitted by ticket alone, and for one whose
    /// key is revoked -- which `membership` already refuses as `Forgotten`. Filled by
    /// `Distributed::CallerContextOf`, the one place a connection becomes a context, so the verb
    /// gate and the admission answer are read off one fold.
    std::optional<std::string> provenNodeId {};

    /// The identity key that proof verified under, engaged exactly when `provenNodeId` is (W-4).
    ///
    /// What `Register` records for a worker, so a grant can name the key its reply must be signed
    /// under. The connection's fact, never a claim in a frame: filled by `CallerContextOf` from the
    /// same fold that engaged `provenNodeId`.
    std::optional<Ed25519PublicKey> provenKey {};

    /// The key a machine TICKET this connection presented verified under, engaged only while that key is LIVE and the
    /// ticket is among the routes that admitted the connection.
    ///
    /// **A label, admitting nothing**: what a ticket proves is a CALLER, never a machine joining the fleet, so no gate
    /// reads this -- `provenNodeId` and the routes' columns decide. It names WHICH machine asked, since a verified
    /// ticket is signed by that machine's own live key exactly as a proof is: an operator's (`BudgetOverride::setBy`),
    /// and a LEASE's, whose own workers it is never granted (`RequestingMachineOf`, #1745) -- a decision that can at
    /// worst keep a compile local. Filled by `Distributed::CallerContextOf`, from the same fold as every field above.
    std::optional<Ed25519PublicKey> ticketKey {};

    /// Whether a route that IDENTIFIES the caller admitted it -- this machine, a live proven key or
    /// a verified ticket (`MembershipRoutes`) -- rather than `--fleet-open` alone.
    ///
    /// What an operator's control verbs require (`CompileCacheWire::IdentityRequirement::
    /// IdentifiedCaller`). False by default, the direction a context nobody filled must fail in:
    /// `Distributed::CallerContextOf` fills it from the same fold that admitted the connection.
    bool identified { false };

    /// Whether the caller has an operator's STANDING: a route that is one by itself (this machine),
    /// or an identifying route whose machine holds a voter's seat in the applied state
    /// (`MembershipRoutes`' `standing` column, `MembershipDecision::votedBy`).
    ///
    /// What an operator's control verbs require (`CompileCacheWire::IdentityRequirement::
    /// OperatorStanding`). A machine ticket proves a MACHINE, never an operator, so a learner's
    /// ticket leaves this false. False by default, for `identified`'s reason.
    bool operatorStanding { false };
};

/// One row of `IdentityRequirements`: what a verb's identity column asks of a caller, and what a
/// caller that fails it is told.
struct IdentityRequirementRow
{
    CompileCacheWire::IdentityRequirement requirement;  ///< The column value this row answers.
    bool (*satisfiedBy)(CallerContext const&) noexcept; ///< Whether @p caller meets it.
    CompileCacheWire::ErrorCode refusal;                ///< The code a caller that does not is refused.
    std::string_view remedy;                            ///< What follows the verb's name in that refusal's message.

    /// The requirement asked FIRST, whose refusal a caller failing both is given: what lets one
    /// requirement build on another without a gate learning the order. Always an earlier
    /// enumerator (`PrerequisitesPrecede`), so the chain ends.
    std::optional<CompileCacheWire::IdentityRequirement> prerequisite {};
};

/// What each identity requirement asks of a caller: the ONE reading every gate that enforces the
/// verb column shares -- the scheduler's `RefuseUnlessIdentified` and the enrollment surface alike --
/// so the rule is a row and never a condition written at one handler.
inline constexpr EnumTable<CompileCacheWire::IdentityRequirement, IdentityRequirementRow> IdentityRequirements { {
    { .requirement = CompileCacheWire::IdentityRequirement::AddressAdmits,
      .satisfiedBy = [](CallerContext const&) noexcept { return true; },
      .refusal = CompileCacheWire::ErrorCode::NotAMember,
      .remedy = "is refused nobody the surface admits" },
    { .requirement = CompileCacheWire::IdentityRequirement::ProvenNodeOnly,
      .satisfiedBy = [](CallerContext const& caller) noexcept { return caller.provenNodeId.has_value(); },
      .refusal = CompileCacheWire::ErrorCode::NodeIdentityRequired,
      .remedy = "is sent only by a machine that proved its identity on this connection; prove it first, and have it "
                "admitted: it asks to enroll, and --enroll-approve admits it" },
    { .requirement = CompileCacheWire::IdentityRequirement::IdentifiedCaller,
      .satisfiedBy = [](CallerContext const& caller) noexcept { return caller.identified; },
      .refusal = CompileCacheWire::ErrorCode::IdentifiedCallerRequired,
      .remedy = "is an operator's control verb, and --fleet-open admits nobody to it: run it on this machine, or "
                "on a voter of the cluster" },
    { .requirement = CompileCacheWire::IdentityRequirement::OperatorStanding,
      .satisfiedBy = [](CallerContext const& caller) noexcept { return caller.operatorStanding; },
      .refusal = CompileCacheWire::ErrorCode::OperatorStandingRequired,
      .remedy = "is an operator's control verb, and a machine ticket or key proves a machine, not an operator: run "
                "it on a voter, or promote this machine",
      .prerequisite = CompileCacheWire::IdentityRequirement::IdentifiedCaller },
} };

static_assert(RowsInEnumeratorOrder(IdentityRequirements, &IdentityRequirementRow::requirement),
              "IdentityRequirements must hold one row per IdentityRequirement, in enumerator order");

/// Whether every prerequisite is an EARLIER requirement, which is what ends `UnmetRequirement`'s walk.
/// @return True when no row names itself or a later row as its prerequisite.
[[nodiscard]] consteval bool PrerequisitesPrecede() noexcept
{
    return std::ranges::all_of(IdentityRequirements, [](IdentityRequirementRow const& row) {
        return !row.prerequisite.has_value() || *row.prerequisite < row.requirement;
    });
}

static_assert(PrerequisitesPrecede(), "an identity requirement's prerequisite must be an earlier requirement");

/// @param requirement A verb's identity column.
/// @return Its row.
[[nodiscard]] constexpr IdentityRequirementRow const& RequirementRowOf(
    CompileCacheWire::IdentityRequirement requirement) noexcept
{
    return IdentityRequirements[static_cast<std::size_t>(requirement)];
}

/// The row whose refusal @p caller is given for a verb requiring @p requirement: its prerequisites
/// first, so a caller failing more than one is told the most basic thing it lacks.
///
/// The ONE reading both gates that enforce the verb column share -- the scheduler's
/// `RefuseUnlessIdentified` and the enrollment surface's -- so the order is the table's.
/// @param requirement A verb's identity column.
/// @param caller Who is asking.
/// @return The unmet row, or null when @p caller meets the requirement and every prerequisite.
[[nodiscard]] constexpr IdentityRequirementRow const* UnmetRequirement(CompileCacheWire::IdentityRequirement requirement,
                                                                       CallerContext const& caller) noexcept
{
    auto const& row = RequirementRowOf(requirement);
    if (row.prerequisite.has_value())
        if (auto const* const unmet = UnmetRequirement(*row.prerequisite, caller); unmet != nullptr)
            return unmet;
    return row.satisfiedBy(caller) ? nullptr : &row;
}

/// The leader acting on its own authority, for an admission an armed window made rather than a caller.
///
/// A member, from this machine, proving nothing: what the gate on the admission verbs requires of
/// somebody the cluster trusts to decide who joins, which the leader itself is. The ONE place this
/// shape is spelled for this purpose, so when `CallerContext` changes shape it changes here once.
/// @return The context.
[[nodiscard]] inline CallerContext SelfCaller()
{
    return CallerContext {
        .membership = Membership::Member,
        .peerId = "127.0.0.1",
        .provenNodeId = std::nullopt,
        .identified = true,
        .operatorStanding = true,
    };
}

/// What the scheduler decided, in the vocabulary of the wire but not yet on it.
///
/// The service is deliberately I/O-free, exactly as `WorkerRegistry` and
/// `LeaseTable` beneath it are: it decides, and something else writes. That is what
/// lets every rule below -- leadership, membership, capacity, duplicate
/// suppression, expiry -- be a `core::platform::ManualClock` unit test rather than a socket and a
/// sleep.
struct SchedulerReply
{
    /// `Ok` with a payload, or `Error` with a code.
    CompileCacheWire::Status status { CompileCacheWire::Status::Error };
    /// Meaningful only when `status` is `Error`.
    CompileCacheWire::ErrorCode error { CompileCacheWire::ErrorCode::MalformedFrame };
    /// Overrides the error table's default when non-empty; carries the leader's
    /// endpoint for `NotLeader`.
    std::string message {};
    /// Meaningful only when `status` is `Ok`.
    std::vector<std::byte> payload {};

    /// A successful reply carrying @p payload.
    ///
    /// A factory rather than an aggregate at each call site, because `error` has no
    /// meaning on this branch and spelling *some* code there reads at a glance as
    /// though something had gone wrong. There is deliberately no `None` enumerator
    /// to reach for instead: `ErrorCode` is the wire's vocabulary, and a value that
    /// never travels does not belong in it.
    /// @param payload The encoded result, empty for a verb that returns nothing.
    /// @return The reply.
    [[nodiscard]] static SchedulerReply Success(std::vector<std::byte> payload = {})
    {
        return SchedulerReply { .status = CompileCacheWire::Status::Ok,
                                .error = CompileCacheWire::ErrorCode::MalformedFrame,
                                .message = {},
                                .payload = std::move(payload) };
    }

    /// A refusal that does not reach the service at all.
    ///
    /// The decode failures belong here rather than to `SchedulerService::Refuse`,
    /// which counts what it refuses: a frame that never decoded is not a fleet
    /// condition, and the `RefusalTable` row for `MalformedFrame` says so with
    /// `std::nullopt` for exactly this reason.
    /// @param message Overrides the table default when non-empty.
    /// @return The refusal.
    [[nodiscard]] static SchedulerReply Malformed(std::string message = {})
    {
        return SchedulerReply { .status = CompileCacheWire::Status::Error,
                                .error = CompileCacheWire::ErrorCode::MalformedFrame,
                                .message = std::move(message),
                                .payload = {} };
    }
};

/// What the admission queue decided for one ticket, ready for the connection that waits on it.
///
/// Built under the scheduler's own lock and handed over as plain data, so the responder that parks
/// the connection never touches the queue: it answers `refusal` when one is engaged and the encoded
/// `grant` otherwise.
struct AdmissionVerdict
{
    Ticket ticket {};                      ///< The ticket this answers.
    std::optional<SchedulerReply> refusal; ///< Engaged when the re-gate (R9) or the lease refused it; nothing is held then.
    CompileCacheWire::GrantKind kind {};   ///< Meaningful when `refusal` is not engaged.
    std::vector<std::byte> grant;          ///< The encoded `AdmitGrant`, when `refusal` is not engaged.
    std::uint64_t chargedBytes {};         ///< What the grant charged; zero for `Stored`.
    bool ranAlone {};                      ///< Its estimate exceeded the whole budget.
    bool neverFits {};                     ///< A killed compile no machine can hold, run alone here (#1770).
    /// Enqueue to decision, on the service clock: what the GRANT tells the client, which sums one
    /// opening by its last grant (`Cc::RunMiss`), so a requeued request still counts its first wait.
    std::chrono::milliseconds queued {};
    /// Its LAST park to decision: the enqueue, or the worker refusal that put it back (R7). What the
    /// leader's wait metric adds once per grant, so a refused request's first wait is not summed twice.
    std::chrono::milliseconds waited {};
};

/// What a settle did with its ticket.
enum class SettleResult : std::uint8_t
{
    Settled,    ///< The ticket ended.
    Requeued,   ///< A worker refused it: back at the front of the queue, still this connection's.
    NotLeading, ///< A worker refused it on a node that no longer leads: abandoned, nobody queues it.
};

/// The queue as a scrape reads it.
struct AdmissionSnapshot
{
    std::size_t depth {};                                          ///< Requests waiting.
    std::vector<std::pair<MachineId, std::uint64_t>> chargedBytes; ///< Bytes charged per machine, nonzero only.
    /// Every machine that reported a budget: the budget, and what the queue counts in use against it.
    std::vector<MachineLedgerView> budgets;
};

/// What a running compile granted on its own requesting machine names as its worker.
inline constexpr std::string_view LocalCompileWorker = "local";

/// One compile ticket, joined to the worker lease it holds.
///
/// The join is by the ticket id the lease carries (`Lease::ticket`), never by cache key: two
/// tickets may miss one key, and each holds a lease of its own.
struct CompileRow
{
    TicketView ticket;          ///< The ticket, as the queue holds it.
    std::string toolchainLabel; ///< What the client calls the toolchain; empty when it named none.
    /// The worker running it: the lease's worker id, `LocalCompileWorker` for a ticket granted on its
    /// own caller, and ABSENT where the join cannot establish one -- a queued or waiting ticket, or a
    /// running one whose live lease is gone.
    std::optional<std::string> worker;
    /// What is left of its lease's lifetime; absent for every ticket without a live lease.
    std::optional<std::chrono::milliseconds> leaseExpiresIn;
};

/// The admission queue as a fleet report reads it: its view and its compile tickets, one sample.
struct AdmissionReport
{
    /// The queue's depth, clients and per-machine ledger, or ABSENT when this node does not lead or the
    /// queue has never seen a request or a budget: a fleet with no admission data says so rather than
    /// reporting a queue of zero.
    std::optional<QueueView> queue;
    /// Every compile ticket the queue holds, each running one joined to its worker lease by the ticket
    /// id the lease carries -- never by cache key, which two tickets may share. A running ticket granted
    /// on its own caller says `LocalCompileWorker` and has no expiry; a running one placed on a worker
    /// whose live lease the join cannot find (expired, or released when its worker was dropped) leaves
    /// both absent rather than guessing. In no particular order; ABSENT when this node does not lead: a
    /// follower's queue is not the fleet's, which is a different claim from a leader with no compiles.
    std::optional<std::vector<CompileRow>> compiles;
};

/// Who to tell when the queue changes under a waiting connection. Called from any thread the service
/// is driven on, outside the service admission lock, and must not block.
struct AdmissionObserver
{
    /// Capacity may have appeared: a worker registered, heartbeated or withdrew. A pump is due.
    std::function<void()> changed;
    /// This node stopped leading: every queued ticket was forgotten and is to be answered `NotLeader`
    /// naming the new leader.
    std::function<void(std::vector<Ticket> const& lost, std::string const& leaderEndpoint)> demoted;
};

/// The estimate an unknown translation unit is charged unless the node says otherwise (2 GiB).
inline constexpr std::uint64_t DefaultAdmissionEstimateBytes = 2ULL << 30;

/// How many figures each of the two estimate maps remembers.
inline constexpr std::size_t AdmissionEstimateCapacity = 65'536;

/// Why a DISPATCHABLE request the queue granted `Local` was not placed on a worker.
///
/// Read from the registry as it stands when the grant is minted, because the queue's own candidates are
/// only the workers with a free slot -- "none was free" and "none exists" are opposite fixes, and the
/// launcher records them apart exactly as the LEASE path's `NoWorker`, `Excluded` and `NoCapacity` rows
/// are. Only a worker that proved its identity serves: the queue places on no other, and never on the
/// machine that asked (#1745).
/// @param live The registry's live workers (`WorkerRegistry::LiveWorkers`).
/// @param fingerprint The toolchain the request named.
/// @param excluded The workers the client could not reach, by advertised endpoint.
/// @param caller The machine that asked, as the queue names it (`KeyAsMachineId`); its own workers serve
///        nobody it asks for.
/// @return `NoWorker` when nothing serves the toolchain, `OwnMachineOnly` when only the caller's own
///         machine does, `AllExcluded` when everything else that does is excluded, otherwise `NoRoom`.
[[nodiscard]] CompileCacheWire::LocalGrantReason LocalGrantReasonOf(std::span<WorkerInfo const> live,
                                                                    std::string_view fingerprint,
                                                                    std::span<std::string const> excluded,
                                                                    std::string_view caller);

/// A key as the registry stores a machine: the raw bytes, in a string.
///
/// The one derivation of a `MachineId` from an identity key -- the admission queue's charge, this node's own id and
/// the demand history's requester all spell it, so none may restate it.
/// @param key An identity public key.
/// @return Its bytes.
[[nodiscard]] std::string KeyAsMachineId(Ed25519PublicKey const& key);

/// The fleet scheduler: who may compile where, and on whose behalf.
///
/// ## Why this is not in the cache daemon any more
///
/// It used to be, reached through a `Dispatch` role on one of `pace-kv`'s
/// listeners. That made the cache daemon a *scheduler* as well as a store, and the
/// two have opposite deployment shapes: a cache is a shared piece of infrastructure
/// somebody operates, while a scheduler must live where the cluster's leadership
/// already lives, because handing out capacity is a decision only one node may make
/// at a time. Raft supplies exactly that, and Raft runs in the node. So the
/// scheduler moved to where the answer to "am I allowed to decide this?" is already
/// known, rather than being asked to invent it.
///
/// ## Every refusal ends in a local compile
///
/// This is the invariant the whole feature rests on and it is why *every* method
/// here returns a refusal rather than an error: the caller is holding the source
/// and has a working compiler, so distribution can only ever make a build faster,
/// never break it. Each refusal is a distinct code because they are different
/// *operator* problems -- an empty fleet is a misconfiguration, a busy one is
/// under-capacity, a non-member is a policy decision somebody made -- even though
/// the client answers all of them identically.
class SchedulerService final: public Cluster::IAnnouncedJoinMemos
{
  public:
    /// @param clock Time source for registry expiry and lease timeouts; must
    ///        outlive the service.
    /// @param wallClock Where a grant's absolute expiry comes from; must outlive the
    ///        service. Separate from @p clock because a steady instant means nothing
    ///        on the machine that has to check it, and a lease is checked on another
    ///        machine by definition.
    /// @param metrics Counts the outcomes below; must outlive the service.
    /// @param logger Where the one observation this service reports goes; must
    ///        outlive the service. `NullLogger` where a caller does not want it.
    /// @param signer Who signs every grant: this node's identity, which a worker verifies
    ///        against the key its roster holds for this node (#178). **Required**: every
    ///        scheduler runs consensus and holds a key, so there is no unsigned grant left
    ///        to hand out. Must outlive the service.
    /// @param clusterId Which fleet this scheduler leads, copied. Goes inside every
    ///        grant's signature, so a worker refuses a grant from a fleet that is not its
    ///        own (#322). A node never passes an empty one: its formation record mints a
    ///        cluster id at the first start. The comparison a verifier makes is
    ///        equality, so an empty id would still only ever match an empty one.
    SchedulerService(core::platform::IClock& clock,
                     core::platform::WallClockRef wallClock,
                     IMetricsSink& metrics,
                     ILogger& logger,
                     ILeaseSigner const& signer,
                     std::string_view clusterId,
                     std::uint64_t admissionEstimateBytes = DefaultAdmissionEstimateBytes);

    /// Where a node's handed-over history goes, or null to discard it.
    ///
    /// A setter rather than a constructor parameter for the reason `SetRole` is one:
    /// the sink lives in the admin surface, which is built after the scheduler it
    /// reads from. Null is the ordinary state for a node with no dashboard, and
    /// discarding is then correct rather than a failure -- nothing would ever read
    /// what was kept.
    /// @param sink Where to route it; must outlive this service.
    void SetHistorySink(IFleetHistorySink* sink) noexcept;

    /// Where each compile the admission queue grants is reported, for the keyed history; null to report none.
    ///
    /// A setter for `SetHistorySink`'s reason: the store lives in the sampler, built after this service. Taken under
    /// the admission lock, so unwiring it at teardown cannot race a grant being decided.
    /// @param sink Where to report; must outlive this service or be unwired first.
    void SetDemandSink(ICompileDemandSink* sink) noexcept;

    /// Publish this node's current standing in the cluster.
    ///
    /// Called by the consensus driver whenever leadership moves. Kept as a setter
    /// rather than a constructor parameter because leadership is exactly the thing
    /// that changes while the object lives -- the documented carve-out to
    /// configuration-at-construction, not an exception to it.
    /// @param role What this node may do.
    /// @param leaderEndpoint Where the leader is, when one is known; empty otherwise.
    /// @param epoch The scheduler term this standing belongs to. It goes inside every
    ///        grant this node mints, so a token captured before an election is not
    ///        replayable after it (#322). Zero is the term of a node leading alone
    ///        with no consensus, which is a real deployment rather than a missing
    ///        answer -- and it is why this is a parameter rather than something the
    ///        service could derive: only the consensus driver knows the term, and a
    ///        node without one still mints grants.
    void SetRole(SchedulerRole role, std::string_view leaderEndpoint, std::uint64_t epoch);

    /// Be told every role `SetRole` publishes, after it is published.
    ///
    /// A WIRING door, set once before consensus drives this service: what else on the node must
    /// follow leadership -- the enrollment list's auto-approve deadline ends at demotion -- is
    /// told by the one call consensus already makes, rather than by a second path that could
    /// miss a change. Called outside every lock this service holds.
    /// @param observer What to call with each role; empty clears it. Must outlive this service's
    ///        last `SetRole`.
    void ObserveRole(std::function<void(SchedulerRole)> observer);

    /// Give this scheduler a cluster to administer.
    ///
    /// A setter for the reason `SetRole` is one, and a different one: consensus
    /// cannot be constructed before the scheduler surface it drives, because it
    /// needs the port that surface bound in order to announce where clients reach
    /// this node. So the two are wired in the only order that exists.
    ///
    /// Left unset, the three cluster verbs are refused with `NoCluster` -- which
    /// is the honest answer for a single node started without `--node-id`: it
    /// leads itself and has no replicated state for anybody to change.
    /// @param admin The cluster; must outlive this service.
    void AdministerWith(IClusterAdmin& admin) noexcept
    {
        _admin = &admin;
    }

    /// This node's current standing.
    /// @return The role last published.
    [[nodiscard]] SchedulerRole Role() const noexcept
    {
        return _role.load(std::memory_order_acquire);
    }

    /// @return This node's own machine id: its identity public key, as the registry stores one.
    [[nodiscard]] MachineId OwnMachineId() const;

    /// Queue one compile request for admission (#1728).
    ///
    /// Runs the full gate (`Scheduling`: leadership and membership) and enqueues; it does NOT pump, so
    /// the caller registers its wait first and then asks `PumpAdmission` -- which is what keeps a
    /// decision from being made for a connection nobody is waiting on.
    /// @param caller The connection context the request is gated with now.
    /// @param regate Asked again at grant time for a FRESH context of the same connection (R9): the one
    ///        above is a snapshot, and a `--cluster-forget` or a lost leadership during the wait must end
    ///        in a refusal, not a grant. Called under the admission lock, so it must not call back in.
    /// @param machine The machine a local lease charges: this node's own for a loopback caller, the
    ///        caller's proven key for a forwarded one.
    /// @param request The decoded request.
    /// @return The ticket, or the refusal.
    [[nodiscard]] std::expected<Ticket, SchedulerReply> Admit(CallerContext const& caller,
                                                              std::function<CallerContext()> regate,
                                                              MachineId const& machine,
                                                              CompileCacheWire::AdmitRequestFields const& request);

    /// Admit whatever now fits, re-gating each decision (R9) and minting its lease.
    /// @return One verdict per ticket decided, in grant order; a refused one has already been abandoned.
    [[nodiscard]] std::vector<AdmissionVerdict> PumpAdmission();

    /// A granted ticket finished: free its charge and lease, learn its peak, wake its waiters.
    ///
    /// `WorkerRefused` is the one outcome that does not end the ticket: the worker's lease is given
    /// back, and the SAME ticket goes back to the front of the queue with the refusal counted (R7), to
    /// be decided by a later pump for the connection that is still waiting on it. After
    /// `AdmissionQueue::MaxWorkerRefusals` it is placed on its caller.
    ///
    /// **Except on a node that no longer leads.** A grant outlives a demotion (`LoseLeadership` keeps
    /// granted tickets so their settle still releases), and a refusal settled after it would put the
    /// ticket back in a FOLLOWER's queue, which nothing pumps -- a compile parked forever behind pulses
    /// that keep its connection alive. So there the ticket is abandoned instead, decided under the
    /// same lock the demotion forgets the queue under, and the answer says so.
    /// @param ticket The ticket a verdict granted.
    /// @param settlement How it ended.
    /// @return `Requeued` when a refusal put the ticket back, `NotLeading` when it was abandoned
    ///         because this node no longer leads, `Settled` otherwise.
    [[nodiscard]] SettleResult SettleAdmission(Ticket ticket, Settlement const& settlement);

    /// The ticket connection ended at any stage: free whatever it holds. Unknown tickets are ignored.
    /// @param ticket Any ticket.
    void AbandonAdmission(Ticket ticket);

    /// A machine states its budget and what it holds (`MACHINE-BUDGET`).
    /// @param caller The connection context; gated like any scheduling verb.
    /// @param machine The reporting machine: the caller proven key.
    /// @param report The report; its peaks are recorded in the estimates.
    /// @return `Ok`, or the refusal.
    [[nodiscard]] SchedulerReply ReportMachineBudget(CallerContext const& caller,
                                                     MachineId const& machine,
                                                     CompileCacheWire::MachineBudgetReport const& report);

    /// @return Queue depth and bytes charged per machine, as of now.
    [[nodiscard]] AdmissionSnapshot AdmissionSnapshotNow() const;

    /// The queue's view and its joined compile tickets, read under ONE acquisition of the admission
    /// lock, so the queue depth and the ticket totals a report publishes side by side are one sample.
    ///
    /// The ONLY way to read either: there is deliberately no call returning one half alone, so a
    /// report cannot be written that reads the two in turn and publishes them from different moments.
    /// @return Both halves; see `AdmissionReport` for when each is absent.
    [[nodiscard]] AdmissionReport AdmissionReportNow() const;

    /// Be told when capacity may have appeared and when leadership is lost. A wiring door, set once.
    /// @param observer What to call; empty members are skipped.
    void ObserveAdmission(AdmissionObserver observer);

    /// Admit a worker to the fleet.
    /// @param caller Who is asking.
    /// @param registration The worker's own description of itself.
    /// @return `Ok` carrying the assigned worker id, or a refusal.
    [[nodiscard]] SchedulerReply Register(CallerContext const& caller, WorkerRegistration const& registration);

    /// Refresh a worker's liveness and record what it says about itself.
    /// @param caller Who is asking.
    /// @param workerId The id handed back by `Register`.
    /// @param load The worker's own account of its job count and its machine.
    /// @return `Ok`, or a refusal.
    /// @param history Closed buckets this node is handing over, oldest first. Routed
    ///                 to the sink under the worker's ENDPOINT, and dropped when
    ///                 there is no sink.
    /// @param interfaceAddresses What the worker says it answers on right now. Recorded
    ///                 beside `caller.peerId` -- where the kernel saw this heartbeat arrive
    ///                 from -- and both REPLACE the entry's, so a lease's dial hint follows
    ///                 a VPN reconnect. Empty clears the entry's list and so withdraws the hint.
    [[nodiscard]] SchedulerReply Heartbeat(CallerContext const& caller,
                                           std::string_view workerId,
                                           NodeLoad const& load,
                                           std::span<FleetBucket const> history = {},
                                           std::span<std::string const> interfaceAddresses = {});

    /// Record that a machine EXISTS, and take whatever history it is handing over.
    ///
    /// **What a node sends when it has nothing to register.** A node with `--slots=0` runs no
    /// worker, so it never calls `Register` and never heartbeats -- and before
    /// [#1440](https://github.com/LASTRADA-Software/pace/issues/1440) that left it absent
    /// from the fleet page's Machines table AND silent, handing over no history at all. The
    /// most likely such machine is the LEADER, whose page this is.
    ///
    /// Gated exactly as `Heartbeat` is, with no `GateScope` relaxation: this writes the
    /// scheduler's own view of the fleet, and a demoted node's view is not the one anybody
    /// reads. It names no worker id because there is no worker -- the ENDPOINT is the identity,
    /// which is what `NodeReports()` already groups by and what an operator means by a node.
    ///
    /// It grants nothing and reserves nothing: a machine that announces itself may not be
    /// leased against, and its worker cells render ABSENT rather than zero.
    /// @param caller Who is asking.
    /// @param presence What the machine says about itself.
    /// @param history Closed buckets it is handing over, oldest first, filed under the same
    ///        endpoint a worker's batch would be -- history belongs to the MACHINE, never to a
    ///        worker id, and this is the verb that makes that true where there is no worker.
    ///
    /// A certified roster used to ride on it (#178), and is gone from the grammar: every node
    /// verifies grants against the state its own consensus applied.
    /// @return `Ok` with an empty payload, or a refusal.
    [[nodiscard]] SchedulerReply AnnounceNode(CallerContext const& caller,
                                              NodePresence const& presence,
                                              std::span<FleetBucket const> history = {});

    /// Every join memo a recorded member announced, each under the id it PROVED.
    ///
    /// Filed by `AnnounceNode` and kept only for machines this node's applied state records, so a
    /// member that leaves takes its memos with it; the leader's formation controller reads them
    /// as the announced half of `Cluster::SplitEvidenceFor`.
    /// @return The memos, one entry per (member, fleet asked).
    [[nodiscard]] std::vector<Cluster::AskedJoinBy> AnnouncedJoinMemos() const override;

    /// Retire one registration at the worker's own request.
    ///
    /// `Register`'s missing counterpart. Without it a worker that re-surveyed and
    /// dropped a toolchain could only stop heartbeating that entry and wait out
    /// `WorkerRegistry::DefaultHeartbeatTimeout` -- and `ReapExpiredWorkers()` runs
    /// BEFORE `Pick`, so an entry inside its window survives the reap and is handed
    /// out, granting a lease to a worker certain to refuse it with
    /// `UnknownFingerprint`
    /// ([#573](https://github.com/LASTRADA-Software/pace/issues/573)).
    ///
    /// **Gated exactly as `Heartbeat` is, with no `GateScope` relaxation, and that is
    /// a decision rather than an omission.** `Release` is exempted because it settles
    /// an obligation in a per-node `LeaseTable` nobody else holds, so gating it on
    /// leadership would pin a key on the one machine able to free it. A registry is
    /// this scheduler's own SCHEDULING state, and a demoted node's registry is not the
    /// one handing out leases -- so withdrawing there achieves nothing, and following
    /// `NotLeader` to the node that is dispatching is the only thing that helps the
    /// worker.
    ///
    /// @param caller Who is asking.
    /// @param workerId The id handed back by `Register`; a capability only that worker
    ///                 holds, which is why this verb names it rather than the
    ///                 `(fingerprint, endpoint)` it stands for -- see `Op::Withdraw`.
    /// @return `Ok`, including when the id is unknown, or a refusal from the gate.
    [[nodiscard]] SchedulerReply Withdraw(CallerContext const& caller, std::string_view workerId);

    /// Pick a worker and authorize one job on it.
    ///
    /// The grant's token is a **credential**, not merely bookkeeping: it carries a
    /// MAC over the worker's endpoint, the toolchain, the object key and an expiry,
    /// so the worker can refuse a client that never came through here. Without the
    /// endpoint inside that MAC a grant issued for one machine would be a grant on
    /// every machine sharing the key -- the same failure `Cluster::DiscoveryWire`
    /// closes by covering the `(node, endpoint)` pair. See `LeaseToken.hpp`.
    /// @param caller Who is asking.
    /// @param request The toolchain, the object key and the client's codecs.
    /// @return `Ok` carrying an encoded `LeaseGrant`, or a refusal.
    [[nodiscard]] SchedulerReply Lease(CallerContext const& caller, CompileCacheWire::LeaseRequest const& request);

    /// Resolve a lease whose job has ended, however it ended.
    ///
    /// The transition that was missing for as long as there was no verb to carry
    /// it (#212). Without it a key stayed marked in-flight for the full lease
    /// timeout, so recompiling the same translation unit inside ten minutes of a
    /// dispatch was refused `AlreadyInFlight` and fell back to a local compile --
    /// with expiry, which the lease table documents as the safety net for a client
    /// that *died*, doing the work of the ordinary path.
    ///
    /// Answered by the CLIENT rather than by the worker, because the client is who
    /// the lease was issued to and is the only party that sees every way a job can
    /// end: a dispatch that never reached its worker is invisible to that worker.
    ///
    /// An unknown token is refused rather than waved through, and the refusal is
    /// the diagnostic: it means the lease had already expired under this job, which
    /// is an operator telling their fleet that `DefaultLeaseTimeout` is shorter
    /// than their slowest translation unit.
    ///
    /// The key is stated too, and a token naming a different one resolves nothing:
    /// `LeaseTable` mints tokens sequentially, so the pair is what makes this the
    /// caller's own lease rather than whichever the number happens to land on --
    /// after a scheduler restart, or from a member guessing.
    ///
    /// The token is the SIGNED grant, so it is authenticated here and the serial the
    /// lease table knows is unwrapped out of it. That closes the guessing half of the
    /// residual this used to record: a member could once resolve somebody else's
    /// lease by naming a key and a small integer, and a small integer is not a
    /// secret. It does not close replay by whoever legitimately holds the grant --
    /// nothing short of per-client identity could -- and what that still costs is one
    /// duplicated compile and one premature decrement the next heartbeat corrects.
    ///
    /// A scheduler with no identity key signs nothing, so there is nothing to unwrap and
    /// the token is the serial, exactly as before.
    /// @param caller Who is asking.
    /// @param leaseToken The token this client was granted.
    /// @param key The object key it was granted on.
    /// @return `Ok`, or a refusal.
    [[nodiscard]] SchedulerReply Release(CallerContext const& caller, std::string_view leaseToken, std::string_view key);

    /// Report what the cluster has agreed.
    ///
    /// Behind the same gate as everything else here, which for a *read* is worth
    /// stating: a follower's copy is perfectly valid and merely older, so this
    /// could have answered from any member. Refusing and naming the leader keeps
    /// one rule for the whole surface -- a verb added without the gate is the
    /// regression the arrangement exists to make impossible -- and it sends the
    /// operator to the node they would need anyway to change anything.
    /// @param caller Who is asking.
    /// @return `Ok` carrying the encoded state, or a refusal.
    [[nodiscard]] SchedulerReply ClusterStatus(CallerContext const& caller);

    /// Change one replicated setting.
    /// @param caller Who is asking.
    /// @param name A key from `Cluster::SettingTable`.
    /// @param value What to set it to.
    /// @return `Ok` once the entry is appended, or a refusal.
    [[nodiscard]] SchedulerReply ClusterSet(CallerContext const& caller, std::string_view name, std::string_view value);

    /// Edit one member's replicated record: MEMBER-EDIT, proposed by the leader as the ONE command its edit names (a
    /// display name; the budget overrides of every tier it names, stamped with this leader's wall clock and the member
    /// whose key the asking connection proved; a clear), through `Offer` as every cluster control verb is -- so a
    /// non-leader answers `NotLeader` naming the leader, and every rule `Cluster::ValidateAgainst` holds is the refusal
    /// the operator reads. An operator's standing is the verb's door (`OpTable`), asked by the surface.
    /// @param caller Who is asking.
    /// @param verb The edit byte as received; one this build does not know is refused by name.
    /// @param memberId The member, by its id exactly.
    /// @param value The edit's value: for a display name, the name, empty to clear it; for a budget edit, the bytes of
    ///        its `CompileCacheWire` value record.
    /// @return `Ok` once the entry is appended, or a refusal.
    [[nodiscard]] SchedulerReply MemberEdit(CallerContext const& caller,
                                            std::uint8_t verb,
                                            std::string_view memberId,
                                            std::string_view value);

    /// A member reporting about its OWN record: MEMBER-REPORT, proposed by the leader as the command its report names
    /// (an override's baseline; a drop of the exact override the member's own configuration outranks).
    ///
    /// **About the member holding the key the connection PROVED**, never one a frame names: a report from a connection
    /// that proved no member's key is refused `NodeIdentityRequired`. The door (`ProvenNodeOnly`) asks for the proof
    /// first; this asks again, because it is where the member is read off it.
    /// @param caller Who is asking.
    /// @param verb The report byte as received; one this build does not know is refused by name.
    /// @param value The report's `CompileCacheWire` value record.
    /// @return `Ok` once the entry is appended, or a refusal.
    [[nodiscard]] SchedulerReply MemberReport(CallerContext const& caller, std::uint8_t verb, std::string_view value);

    /// Forget a machine: remove the id's member record and revoke the key it was admitted
    /// under (#1555).
    ///
    /// The one membership change nothing automatic makes: discovery only ever
    /// adds, because a peer vanishes from a broadcast far more often than it
    /// leaves. Removing is an operator's decision and this is where they make it.
    /// One verb for the record and for the key, because they are one intention --
    /// see `Cluster::CommandKind::Forget`.
    /// @param caller Who is asking.
    /// @param memberId Who to forget: a member's id.
    /// @return `Ok` once the entry is appended, or a refusal.
    [[nodiscard]] SchedulerReply ClusterForget(CallerContext const& caller, std::string_view memberId);

    /// Add a member to the cluster, or record that one has moved.
    ///
    /// The counterpart `ClusterForget` had none of, and its absence was the reason
    /// a fleet without `--discovery` could shrink and never grow: nothing anywhere
    /// could put a member into the replicated state, so a typed peer list stayed the
    /// only answer and growing a cluster meant restarting every machine in it.
    ///
    /// One verb for adding and for moving, because they are one intention — a node
    /// that moved has the same identity and a new address, and making an operator
    /// remove it first would leave a window in which the cluster has agreed it does
    /// not exist.
    ///
    /// **The `0xFC` endpoint is the MEMBER's word, never an operator's.** An enrollment approval
    /// passes the one the joiner stated in its `Enroll`; an operator's verb passes none, which keeps
    /// whatever is recorded -- a promotion of a learner is the same machine at the same port, and
    /// clearing its endpoint would hide it from every resolver until it next announced. A member
    /// that MOVED says so itself: its next proven NODE-ANNOUNCE re-proposes its record
    /// (`AnnounceNode`, `Cluster::AnnouncedEndpointDesires`).
    ///
    /// **The reply carries a `Wire::ClusterAdmitReceipt`: what was RECORDED, never
    /// what is in force.** `Offer` reports only that a command was appended, and that
    /// stays true -- a leader cannot know whether a majority has taken it. The receipt
    /// answers the other question, which needs no majority and which the leader knows
    /// the instant it builds the command: the id as received and the endpoint as
    /// parsed. Without it an operator's only check on a typed address was a flag
    /// against a memory, and a member recorded at an address nothing answers on is a
    /// symptom that points at consensus
    /// ([#1296](https://github.com/LASTRADA-Software/pace/issues/1296)).
    ///
    /// It is attached at this call site rather than inside `Offer`, so the other two
    /// verbs' reply shape is unchanged; the argument is at the attachment.
    ///
    /// **The seat is a parameter and the receipt does not echo it** (#1449). It is
    /// chosen by the VERB the operator sent -- `ClusterAdmit` or `ClusterAdmitLearner`
    /// -- so the client already knows it, and a receipt field nobody can vary against
    /// the request is the constant `ClusterAdmitReceipt` refuses to carry. Re-admitting
    /// a member in the other seat is how it is promoted or demoted.
    ///
    /// **The key IS echoed, and it is the one field the receipt can disagree with the
    /// request about** (#178): what arrives is TEXT, parsed here, so the receipt spells back
    /// the key the command carries rather than the text it was sent. A key that does not
    /// parse is refused before anything is proposed, and counted
    /// (`ClusterAdmissionsRefusedMalformedKey`); a key the cluster has revoked is refused by
    /// `Cluster::ValidateAgainst`, which says whose it was.
    /// @param caller Who is asking.
    /// @param memberId The member's identity.
    /// @param raftEndpoint host:port its consensus port answers on.
    /// @param schedulerEndpoint host:port its `0xFC` port answers on, as the member itself stated it;
    ///        nullopt for a caller with no opinion, which keeps whatever is recorded.
    /// @param publicKey The member's identity key as its 43-character text, or nullopt for a
    ///        caller with no opinion, which keeps whatever key is recorded.
    /// @param seat Which set of the configuration to record it in; nullopt for a caller
    ///        with no opinion, which keeps the recorded seat (`Cluster::RecordedSeatOf`).
    /// @return The receipt for what was recorded, or why it was refused.
    [[nodiscard]] SchedulerReply ClusterAdmit(CallerContext const& caller,
                                              std::string_view memberId,
                                              std::string_view raftEndpoint,
                                              std::optional<std::string_view> schedulerEndpoint,
                                              std::optional<std::string_view> publicKey,
                                              std::optional<Cluster::MemberSeat> seat);

    /// Refuse a verb only a machine that proved its identity may send, unless @p caller did (#178).
    ///
    /// Read off `CompileCacheWire::OpDescriptor::identity`, so which verbs need an identity is the
    /// wire table's answer and never a list here. Loopback is not exempt: an address admits a
    /// client, never a machine into the fleet.
    /// @param caller Who is asking; `provenNodeId` says whether it proved a live identity.
    /// @param op The verb.
    /// @return The counted refusal, or nullopt when the verb needs none or the caller has one.
    [[nodiscard]] std::optional<SchedulerReply> RefuseUnlessIdentified(CallerContext const& caller,
                                                                       CompileCacheWire::Op op) const;

    /// The replicated state this node administers, or nothing on a node with no cluster.
    ///
    /// UNGATED, and that is the caller's to answer for: its one caller is the enrollment
    /// surface, which hands the ROSTER part of it to a joiner an operator approved, and has
    /// already asked the leadership question itself. Every operator verb goes through
    /// `ClusterStatus`, which is gated.
    /// @return The state as this node has applied it, or nullopt.
    [[nodiscard]] std::optional<Cluster::ClusterState> AdministeredState() const;

    /// Where the leader answers, when one is known.
    ///
    /// The scheduler endpoint rather than the consensus one, and that distinction
    /// is a defect this pairing already closed once: a follower that names the
    /// leader's Raft port sends a client to a socket which speaks nothing it
    /// understands. It is the same string `NotLeader` carries in its message, and
    /// empty for `Undecided` -- an election in progress has nobody to name.
    /// @return The leader's scheduler endpoint, or empty.
    [[nodiscard]] std::string LeaderEndpoint() const
    {
        std::scoped_lock const guard { _leaderMutex };
        return _leaderEndpoint;
    }

    /// What is outstanding right now: the oldest few, and how many there are.
    ///
    /// Narrow on purpose: a reporting caller has no business holding a
    /// `LeaseTable&`, which is mutable and whose other verbs account for capacity.
    /// Bounded for a reason of its own -- a busy fleet holds thousands, so a report
    /// shows the oldest few beside the total rather than all of them, and which end
    /// is not a presentation choice: the oldest are the leases that have stopped
    /// moving.
    /// @param limit How many entries to return at most; zero asks only for the total.
    /// @return The listing, both halves sampled together.
    [[nodiscard]] LeaseListing OutstandingLeases(std::size_t limit) const
    {
        return _leases.LiveLeases(limit);
    }

    /// The toolchains clients asked this scheduler for within `UnservedToolchains::Window` that no
    /// live worker serves -- what the leader's `unserved-toolchain` condition names.
    ///
    /// Filtered against the registry at READ, so a worker that starts serving one clears it at
    /// once, and one whose last worker expired comes back while clients still ask.
    /// @return Sorted by label, then fingerprint.
    [[nodiscard]] std::vector<UnservedToolchain> UnservedToolchainsNow() const;

    /// The registry, for the admin endpoint and for tests.
    [[nodiscard]] WorkerRegistry const& Workers() const noexcept
    {
        return _workers;
    }

    /// The lease table, for the worker's own validation path and for tests.
    [[nodiscard]] LeaseTable& Leases() noexcept
    {
        return _leases;
    }

  private:
    /// Note where a PROVEN member says its `0xFC` port answers, when that differs from its record.
    /// @param caller Who announced; only its PROVEN id is read.
    /// @param endpoint Where it says its `0xFC` port answers.
    void NoteAnnouncedEndpoint(CallerContext const& caller, std::string_view endpoint);

    /// File @p memos under @p caller's proven id, replacing what it announced before, and drop
    /// every machine's memos this node's state no longer records.
    /// @param caller Who announced; nothing is filed for a caller that proved no id.
    /// @param memos What it announced.
    void RecordJoinMemos(CallerContext const& caller, std::span<CompileCacheWire::JoinMemoFields const> memos);

    /// Where handed-over history goes; null until the admin surface sets one.
    IFleetHistorySink* _history { nullptr };

    /// What a verb is asking for, which decides how much of the gate applies.
    ///
    /// **The distinction is between deciding and settling**, and it is worth stating
    /// exactly because the same argument will be asked of every verb added later.
    ///
    /// Almost everything this surface does is a decision about the fleet's FUTURE:
    /// who joins it, what it is worth scheduling next, what the cluster agrees.
    /// A node that is not the leader must make none of those, because a demoted node
    /// answering them is how a split fleet forms -- its registry is a stale copy of
    /// somebody else's, so a worker admitted there heartbeats happily into a fleet
    /// nothing schedules onto.
    ///
    /// A release is not that. It settles an obligation **this node itself created**,
    /// against a record **only this node holds**: `LeaseTable` is per-node and is
    /// never replicated, so the lease exists nowhere else and no other node can free
    /// it. Refusing it does not stop a demoted node from doing harm -- it stops it
    /// from cleaning up after itself, and the key stays pinned until it expires
    /// ([#371](https://github.com/LASTRADA-Software/pace/issues/371)).
    ///
    /// So the test for a future verb is not "does this feel administrative" but a
    /// checkable one: **does it act only on non-replicated state this node created
    /// itself, and can it create nothing?** `Release` can erase one entry it minted
    /// and decrement its own speculative in-flight count, and that is all it can do.
    /// Everything else here fails that test, `Heartbeat` included -- a heartbeat
    /// refreshes the registry the LEADER schedules from, so a demoted node's copy
    /// going stale is the mechanism that pushes a worker to re-register with the new
    /// leader rather than a cost.
    enum class GateScope : std::uint8_t
    {
        /// A decision about the fleet's future. Leadership and membership both.
        Scheduling = 0,
        /// The settlement of an obligation this node already created. Membership only.
        Settlement,
    };

    /// The gates a verb passes, in the order that costs least to answer.
    ///
    /// One function rather than a pair of checks repeated at every verb: these are
    /// the security- and policy-relevant decisions of the whole surface, and a verb
    /// added without them would otherwise be a verb that quietly skips both.
    ///
    /// The scope defaults to `Scheduling` so a verb added without thinking about it
    /// gets the strict gate. Relaxing it has to be typed out, which is the direction
    /// that fails safe.
    ///
    /// **Membership is never relaxed.** The two rules answer different questions --
    /// *may this node decide* and *may this caller spend the fleet's CPU* -- and only
    /// the first stops applying at demotion. A non-member must not reach the lease
    /// table whoever leads.
    /// @param caller Who is asking.
    /// @param scope What they are asking for.
    /// @return A refusal, or nullopt when the caller may proceed.
    [[nodiscard]] std::optional<SchedulerReply> Gate(CallerContext const& caller,
                                                     GateScope scope = GateScope::Scheduling) const;

  public:
    /// The half of `Gate()` that depends on the CALLER alone.
    ///
    /// Public and named because the transport asks it **before it reads a payload**:
    /// membership is a property of the peer, so a stranger can be refused without
    /// this process allocating for the frame it declared
    /// ([#285](https://github.com/LASTRADA-Software/pace/issues/285)).
    ///
    /// **`Gate()` calls this rather than repeating it, and that is the point.** Two
    /// call sites for one rule is how the two come to disagree -- an edit to what
    /// membership means landing in the early check and not the authoritative one
    /// would leave a door open that every test still says is shut. There is one
    /// function, so there is one answer.
    ///
    /// It carries the counter with it, for the same reason: a refusal's wire code and
    /// its counter are one fact, and separating them is how a gate comes to work
    /// while the dashboard says it never fired. Each call increments once -- the
    /// transport refusing early does not then also call `Answer`, so one refused
    /// request moves it exactly one.
    ///
    /// Leadership is deliberately NOT here. It is a fact about this node rather than
    /// about the caller, and its refusal carries the leader's endpoint that clients
    /// and workers both follow -- so hoisting it would put a change to redirect
    /// behaviour inside a change about buffering.
    /// @param caller Who is asking.
    /// @return A refusal, or nullopt when the caller is admitted.
    [[nodiscard]] std::optional<SchedulerReply> RefuseUnlessMember(CallerContext const& caller) const;

  private:
    /// Drop workers that stopped heartbeating, and free what they were holding.
    ///
    /// The registry and the lease table are siblings and neither may reach the
    /// other, so the pairing lives here -- which is also the only place that knows
    /// a dropped worker's leases were about a machine that is gone rather than a
    /// job that finished.
    ///
    /// Run from `Lease` and nowhere else, because that is the one decision a stale
    /// worker's leftover leases corrupt: duplicate suppression asks about the key
    /// first, so a machine that vanished mid-job made every later client miss on
    /// one of its keys fall back to a local compile until the lease timed out. On
    /// a live fleet it walks the registry and drops nothing, which is the same
    /// walk `Pick` does immediately afterwards.
    void ReapExpiredWorkers();

    /// Build a refusal, counting it when the table names a counter.
    /// @param code Why.
    /// @param message Overrides the table default when non-empty.
    /// @return The refusal.
    [[nodiscard]] SchedulerReply Refuse(CompileCacheWire::ErrorCode code, std::string message = {}) const;

    /// Count a lease release the table refused, when the refusal's row names a counter.
    /// The one reader of `ReleaseRefusalTable`'s `counter` column, shared by the `Release` verb and a
    /// queue settle so both spend it identically (#1742).
    /// @param reason What the lease table observed.
    void CountReleaseRefusal(LeaseTable::ReleaseRefusal reason) const;

    /// Offer a validated command to the cluster and render what came back.
    ///
    /// One place rather than one per verb, because the mapping from a consensus
    /// refusal to a wire code is the same for every change and is a table.
    /// @param command The change.
    /// @return `Ok`, or the refusal with its reason.
    [[nodiscard]] SchedulerReply Offer(Cluster::Command const& command);

    /// Mint the token a grant hands back.
    ///
    /// A function rather than an expression inside `Lease`, because it is where the
    /// unsigned fallback lives and that decision deserves a name. Without a key it
    /// returns the bare `LeaseTable` serial -- exactly what this surface handed out
    /// before signed leases -- and says so in the log the first time.
    /// @param lease The lease just acquired.
    /// @param endpoint The worker it was granted on.
    /// @param fingerprint The toolchain it was granted against.
    /// @param workerKey The identity key that worker proved at registration, raw, or empty (W-4).
    /// @return What the client presents to that worker.
    [[nodiscard]] std::string MintGrantToken(Distributed::Lease const& lease,
                                             std::string_view endpoint,
                                             std::string_view fingerprint,
                                             std::string_view workerKey);

    /// The candidates a queued request is placed on: the registry live workers with a free slot.
    class RegistryPlacement final: public IPlacementSource
    {
      public:
        /// @param workers The registry; must outlive this.
        explicit RegistryPlacement(WorkerRegistry const& workers) noexcept:
            _workers { workers }
        {
        }

        /// @copydoc IPlacementSource::Candidates
        [[nodiscard]] std::vector<Placement> Candidates(std::string_view fingerprint,
                                                        std::span<std::string const> excluded) const override;

      private:
        WorkerRegistry const& _workers;
    };

    /// What the service remembers of one ticket until it is settled or abandoned.
    struct AdmissionTicket
    {
        std::function<CallerContext()> regate;      ///< The connection's context as it is NOW, for the grant's gate (R9).
        std::string fingerprint;                    ///< Toolchain the request named.
        std::string cacheKey;                       ///< The object key the request missed; signed into a grant.
        CompileCacheWire::AdmitKind kind {};        ///< Whether a worker could have run it, for a local grant's reason.
        std::vector<std::string> excluded;          ///< Workers the client could not reach, for the same.
        std::string toolchainLabel;                 ///< What the client calls the toolchain, for `unserved-toolchain`.
        core::platform::SteadyTimePoint enqueuedAt; ///< For `queued`.
        core::platform::SteadyTimePoint parkedAt;   ///< For `waited`: the enqueue, or the last requeue.
        std::optional<Distributed::Lease> lease;    ///< Engaged once granted on a worker.
        MachineId machine;                          ///< The machine the queue charges: who asked, for the keyed history.
        /// Whether this ticket's grant was reported to the demand sink: once per ticket, so a worker refusal that puts
        /// it back and a later grant is still one compile asked for.
        bool demandReported { false };
    };

    /// `AdmissionReport::queue`. Caller holds `_admissionMutex`.
    /// @return The view, or absent.
    [[nodiscard]] std::optional<QueueView> AdmissionDetailLocked() const;

    /// `AdmissionReport::compiles`. Caller holds `_admissionMutex`.
    /// @return The rows, or absent.
    [[nodiscard]] std::optional<std::vector<CompileRow>> CompileTicketsLocked() const;

    /// Tell the admission observer a pump is due. Called outside every lock.
    void NotifyAdmissionChanged();

    /// Who ended an admission ticket's worker lease, which decides whether it counts as a release.
    ///
    /// Private: never transmitted nor persisted, so no enumerator carries a value.
    enum class AdmissionLeaseEnd : std::uint8_t
    {
        /// The client's `SETTLE` gave it back: `DispatchLeasesReleased`, as the `Release` verb counts.
        Settled,
        /// The connection closed holding it. Not a release: granted climbing while released stays
        /// flat is how that counter's pair reports clients dying mid-job.
        Abandoned,
    };

    /// Frees the lease a worker grant took and the speculative job count beside it.
    /// Caller holds `_admissionMutex`.
    /// @param held The ticket record; its lease is taken.
    /// @param end Who ended it; only `Settled` counts a release, and only of a lease actually held.
    void ReleaseAdmissionLease(AdmissionTicket& held, AdmissionLeaseEnd end);

    /// Tell the demand sink this ticket's compile was granted, unless it already was. Caller holds `_admissionMutex`.
    /// @param held The ticket record.
    void ReportDemandOnce(AdmissionTicket& held);

    /// Tell the demand sink a fail-open lease was granted, attributed like an admission's charge or unattributed.
    /// Takes `_admissionMutex`, which guards the sink; the caller holds none of the scheduler's locks.
    /// @param caller The connection that asked.
    /// @param fingerprint The toolchain it named.
    void ReportLeaseDemand(CallerContext const& caller, std::string_view fingerprint);

    /// The machine a LEASE comes from, for keeping it off its own workers (#1745): the key the connection
    /// proved, else the key its machine ticket verified under. Never inferred from a loopback address.
    /// @param caller The connection that asked.
    /// @return That machine as the registry spells one (`KeyAsMachineId`), or empty when nothing names one.
    [[nodiscard]] MachineId RequestingMachineOf(CallerContext const& caller) const;

    /// Turn one decision into a verdict: re-gate, mint the lease, encode the grant.
    /// Caller holds `_admissionMutex`.
    /// @param decision What the queue admitted.
    /// @param held The ticket record.
    /// @return The verdict; nothing when the worker it was placed on has left since, which the caller
    ///         answers by putting the ticket back at the front (`AdmissionQueue::ReturnToFront`).
    [[nodiscard]] std::optional<AdmissionVerdict> GrantFor(Decision const& decision, AdmissionTicket& held);

    core::platform::IClock& _clock;
    core::platform::WallClockRef _wallClock;
    IMetricsSink& _metrics;
    /// Where the endpoint-mismatch observation goes (#242).
    ///
    /// A reference at construction rather than a nullable setter, because unlike
    /// `SetHistorySink` and `SetRole` -- which exist for collaborators that arrive
    /// later or change -- every caller already holds a logger when it builds this.
    /// `NullLogger` is how a caller says it wants none, which is a decision somebody
    /// makes rather than a pointer somebody forgot.
    ILogger& _logger;

    /// Mismatch lines already written, so the diagnostic is bounded.
    ///
    /// Atomic defensively rather than because it is currently shared: today the
    /// scheduler port is one `FrameEndpoint` on one reactor thread, and `_workers`
    /// and `_leases` beside it are plain members that assume exactly that -- so a
    /// second thread answering registrations would be a bigger change than this
    /// field. Relaxed because nothing is ordered against it: an exact cut-off is not
    /// the point, and the counter beside it is what carries the rate anyway.
    std::atomic<std::uint64_t> _mismatchLines { 0 };

    /// How long a lease granted right now should live, as the cluster agrees.
    ///
    /// **The first reader of a replicated setting this repository has ever had**, and
    /// the shape is the point rather than the lookup. `ClusterState::SettingOf` had no
    /// production caller at all and `state.settings` reached exactly one site, which
    /// printed it -- so both existing rows were settable, replicated, snapshotted and
    /// acted on by nothing, which is the failure `SettingTable`'s own header names for
    /// a MISSPELLED key arriving at a correctly spelled one.
    ///
    /// Asked per lease rather than cached, and that is not an oversight: this runs once
    /// per dispatched compile, which is once per multi-second process spawn -- the same
    /// argument `SpentLeases` makes for taking a lock there. A cached answer would be
    /// the `--fleet-open` defect, where a surface binds one answer at construction and
    /// can never see the setting change.
    ///
    /// Falls back to the table's own default in the three ways there is no answer: no
    /// cluster (the one-machine deployment, which must work with no configuration at
    /// all), no such setting (nobody has set one), and a value this build cannot read.
    /// Only the third is worth saying out loud, and it is said ONCE.
    /// @return The lifetime to grant under.
    [[nodiscard]] std::chrono::milliseconds AgreedLeaseLifetime() const;

    /// Whether the "this cluster's lease-lifetime does not parse" line has been written.
    ///
    /// Once for the life of the process: the fact is about
    /// replicated state that changes rarely, and a line per dispatched compile would
    /// bury it under itself on the first parallel build.
    ///
    /// It is reachable only from a cluster whose value was written by a build with
    /// wider bounds than this one, since `Validate` refuses everything else on the
    /// leader before the append. That makes it a rolling-upgrade diagnostic rather
    /// than an operator error, so it names the value and what is being used instead.
    mutable std::atomic<bool> _warnedLeaseLifetime { false };

    /// Who signs every grant: this node's identity (#178). Borrowed; it holds the key, and
    /// this service holds no secret.
    ILeaseSigner const& _signer;

    /// Which fleet this scheduler leads; empty when the operator named none.
    ///
    /// Copied: it is read from a configuration that has no reason to outlive this service.
    std::string _clusterId;

    WorkerRegistry _workers;
    LeaseTable _leases;
    /// What `Lease` refused `no-worker`, and what the queue granted `Local` for want of any worker
    /// (`LocalGrantReason::NoWorker`), by toolchain. See `UnservedToolchainsNow`.
    UnservedToolchains _unserved;

    /// The admission queue and everything it reads (#1728), behind ONE mutex: the queue is not
    /// thread-safe, and it is driven from the reactor (admit, settle, pump) and from the consensus
    /// driver thread (demotion). Order: this is taken BEFORE the registry and the lease table own
    /// locks, never after.
    mutable std::mutex _admissionMutex;
    /// Where each grant is reported (`SetDemandSink`); guarded by `_admissionMutex`.
    ICompileDemandSink* _demand { nullptr };
    PeakEstimates _estimates;                                      ///< Guarded by `_admissionMutex`.
    RegistryPlacement _placement;                                  ///< Reads `_workers`, which locks for itself.
    AdmissionQueue _queue;                                         ///< Guarded by `_admissionMutex`.
    std::unordered_map<Ticket, AdmissionTicket> _admissionTickets; ///< Guarded by `_admissionMutex`.
    AdmissionObserver _admissionObserver;                          ///< Guarded by `_leaderMutex`.
    /// Whether the queue belongs to a leader, written in the same locked step a demotion forgets the
    /// queue in -- so a settle reading it under `_admissionMutex` can never re-park a ticket into a
    /// queue that demotion has already forgotten. `_role` is published later and outside the lock.
    bool _admissionLeading { false }; ///< Guarded by `_admissionMutex`.

    /// This node's standing, and where the leader is.
    ///
    /// Written by the consensus driver whenever leadership moves, and read by
    /// every thread that serves a verb -- and now by whichever thread renders a
    /// fleet report, which is what made the race worth closing rather than
    /// reasoning about. The role is atomic and the endpoint is behind a mutex
    /// because one is a byte and the other reallocates.
    ///
    /// They are read *separately*, so a report can in principle catch a new role
    /// beside an old endpoint. That is deliberate rather than overlooked: the same
    /// interleaving is reachable by a heartbeat landing one instant later, so a
    /// lock spanning both would buy an atomicity the fleet does not have anyway.
    std::atomic<SchedulerRole> _role { SchedulerRole::Undecided };

    /// The term the role above belongs to, stamped into every grant minted under it.
    ///
    /// Atomic and read on the minting path rather than guarded beside the endpoint:
    /// a grant carrying the term from one instant either side of an election is
    /// exactly as correct as one minted an instant earlier or later, and the token's
    /// own expiry is what bounds it. What must not happen is a torn read, which is
    /// what makes this atomic rather than a plain member.
    std::atomic<std::uint64_t> _epoch { 0 };

    mutable std::mutex _leaderMutex;
    std::string _leaderEndpoint {}; ///< Guarded by `_leaderMutex`.

    /// Told every published role (`ObserveRole`). Guarded by `_leaderMutex`, called outside it.
    std::function<void(SchedulerRole)> _roleObserver;

    /// The cluster, when this node runs one. Null is a legitimate state.
    IClusterAdmin* _admin { nullptr };

    /// The join memos each recorded member last announced, by the id it proved.
    ///
    /// Bounded by the members: one entry per machine the state records, each at most
    /// `CompileCacheWire::MaxAnnouncedJoinMemos`, replaced at its next announcement.
    mutable std::mutex _joinMemosMutex;
    std::map<std::string, std::vector<Cluster::AskedJoinBy>, std::less<>> _joinMemos; ///< Guarded by `_joinMemosMutex`.
};

} // namespace Pace::Distributed
