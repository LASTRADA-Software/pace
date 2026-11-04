// SPDX-License-Identifier: Apache-2.0
#include "CompileCorrelation.hpp"
#include "Dispatch.hpp"

#include <Pace/Core/HostPort.hpp>
#include <Pace/Core/Utf8.hpp>
#include <Pace/Protocol/CompileReplySeal.hpp>

#include <algorithm>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Pace::Cc
{

namespace
{
    namespace Wire = CompileCacheWire;

    // The lease's other two kept strings need no guard like `SendableToolchainLabel`'s, because
    // their size is decided by construction: the fingerprint (`ComputeToolchainFingerprint`) and the
    // object key (`objkey-v*`) are both `KeyDigest` hex, `KeyDigest::HexLength` characters of
    // `[0-9a-f]`. What CAN change is the digest, and this is where a wider one would first overrun
    // a scheduler's ceiling -- so the ceilings are held at twice today's digest here, where both
    // sides are visible, rather than by a runtime check that would silently strip a lease of its
    // identity.
    static_assert(KeyDigest::HexLength * 2 <= Wire::MaxToolchainFingerprintBytes,
                  "a scheduler must record twice the fingerprint this launcher sends");
    static_assert(KeyDigest::HexLength * 2 <= Wire::MaxLeaseKeyBytes,
                  "a scheduler must record twice the object key this launcher sends");

    /// How to name the correlation a worker sent back, in a message an operator reads.
    ///
    /// **The peer's bytes are never echoed unless they are a correlation.** Text a
    /// worker sent is text, and a mismatching reply is by definition one this client
    /// has no reason to trust: quoting it raw is how a terminal escape sequence
    /// reaches an operator's screen from a machine that just proved it is misbehaving.
    /// A correlation is exactly `KeyDigest::HexLength` lowercase hex characters, so
    /// anything else is described by its shape instead. The two cases an operator
    /// actually meets read differently and that is the point: an empty field means a
    /// peer that never filled one in, a digest means two honest ends that disagree.
    /// @param claimed The reply's correlation field.
    /// @return The digest itself when it is one, otherwise a description of what
    ///         arrived instead.
    [[nodiscard]] std::string DescribeCorrelation(std::span<std::byte const> claimed)
    {
        auto const text = Wire::AsStringView(claimed);
        auto const isDigest =
            text.size() == KeyDigest::HexLength
            && std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        if (isDigest)
            return std::string { text };
        return text.empty() ? std::string { "none" } : std::format("{} bytes that are not a correlation", text.size());
    }

    /// Build a `DispatchResult` that carries only a reason.
    ///
    /// **Not for `DispatchStatus::Declined`** -- that one goes through `DeclinedBy`,
    /// which derives its cause from the outcome that caused it. A decline built here
    /// would carry the seed cause and report a fleet-shaped refusal as "not
    /// dispatchable", which is a confident wrong answer rather than a gap (#618).
    [[nodiscard]] DispatchResult Refused(DispatchStatus status, std::string detail)
    {
        return DispatchResult { .status = status,
                                .exitCode = 0,
                                .object = {},
                                .stdoutText = {},
                                .stderrText = {},
                                .detail = std::move(detail),
                                .workerEndpoint = {},
                                .dialledEndpoint = {},
                                .declinedAt = {},
                                .leaseTransport = TransportFailure::None,
                                .leaseEndpoint = {},
                                .unreachedWorker = {},
                                .refusal = {} };
    }

    /// Build a declined `DispatchResult`, classified by what the peer answered.
    ///
    /// Taking the OUTCOME rather than a cause is what makes the classification
    /// impossible to forget: there is no argument here to pass a bare
    /// `DeclineCause` to, and no call site with a line it could omit. That is the
    /// same shape `SurfaceRefusal::Refuse` uses one layer down, and the reason is
    /// this file's own: `Declined` was one sentence for every way a fleet says no,
    /// and an operator reading a wall of them could not tell "my fleet has no
    /// compiler for this" from "my fleet is busy" (#618).
    ///
    /// An outcome that carries no refusal CODE -- anything but `Rejected` -- is
    /// `Unrecognised` rather than a guess. There is nothing to classify, and naming
    /// the likeliest cause would be exactly the confident wrong signal this change
    /// exists to remove.
    ///
    /// The exchange that answered is named with it, for the same reason: a caller explaining the
    /// decline by what that exchange presented must not have to guess which one it was.
    ///
    /// @param outcome What the peer answered.
    /// @param site The exchange that answered it.
    /// @param detail The verbose sentence; variable text is welcome here, because it
    ///        reaches the `Note` and never the tally.
    /// @return The declined result, with its cause already decided.
    [[nodiscard]] DispatchResult DeclinedBy(CacheOutcome const& outcome, ExchangeSite site, std::string detail)
    {
        auto result = Refused(DispatchStatus::Declined, std::move(detail));
        result.decline =
            outcome.kind == CacheOutcomeKind::Rejected ? DeclineCauseFor(outcome.code) : DeclineCause::Unrecognised;
        result.declinedAt = std::move(site);
        // The peer's words alone, without the endpoint and code name `detail` wraps them in:
        // the half an operator acts on, kept for the log rather than only the verbose line.
        result.refusal = outcome.message;
        if (result.decline == DeclineCause::MemoryKilled)
            result.killedPeakBytes = Wire::KilledPeakOf(outcome.trailer);
        return result;
    }

    /// Encode the argument list as one length-prefixed field per argument.
    [[nodiscard]] std::vector<std::byte> EncodeArgs(std::span<std::string const> args)
    {
        // One field per argument, not a joined string: an argument may contain a
        // space, and a receiver splitting on whitespace would turn `-DMSG=hello world`
        // into two flags. The wire already has a framing for lists; use it.
        std::vector<std::byte> out;
        for (auto const& arg: args)
        {
            auto const bytes = Wire::AsBytes(arg);
            auto header = std::vector<std::byte>(sizeof(std::uint32_t));
            WriteBigEndian<std::uint32_t>(header, static_cast<std::uint32_t>(bytes.size()));
            out.insert(out.end(), header.begin(), header.end());
            out.insert(out.end(), bytes.begin(), bytes.end());
        }
        return out;
    }

    /// Everything the compile half of a dispatch needs, once a lease exists.
    ///
    /// A struct rather than a run of parameters, several of which are string-ish and
    /// would be transposable at the call sites there are.
    struct LeasedJob
    {
        /// The ADDRESS this compile is sent to: the grant's dial hint, or the name.
        std::string_view endpoint;
        /// The worker the scheduler named, by the endpoint it advertises -- what the token
        /// signs and what the reachability memo keys on. Equal to `endpoint` unless the
        /// dial went to the hint.
        std::string_view worker;
        std::string_view leaseToken;     ///< What authorizes the job there.
        Wire::CodecList const& accepted; ///< What this client can decode.
        Credential const& credential;    ///< Presented to the worker.
        DispatchRequest const& request;  ///< The job itself.
        /// The preprocessed source, enveloped ONCE against the worker's codecs: a dial at
        /// the name after one at the hint resends the same bytes rather than compressing
        /// a whole translation unit a second time.
        std::span<std::byte const> sourceField;
        /// Ceiling on the object the worker may declare it is sending back.
        ///
        /// The launcher dialled a worker the SCHEDULER named, which is not the same
        /// as a worker this process trusts with its address space: a rogue or
        /// compromised fleet member answers this exchange too.
        std::size_t maxObjectBytes;
        /// The identity key the grant named for `worker`: what its reply must be signed under, so
        /// the object is used only when it came from that machine, whatever address answered (W-4).
        std::span<std::byte const> workerKey;
        /// What the leader's queue charged this compile, echoed so the worker reports what it holds;
        /// disengaged on a lease-path job, which no queue charged.
        std::optional<std::uint64_t> chargedBytes {};
        /// The object key the estimate was filed under, and the root-relative source that keys its
        /// shape: what lets the worker file the peak it measures. Empty on a lease-path job.
        std::string_view admissionCacheKey {};
        std::string_view admissionSourcePath {};
    };

    /// How to name the machine a job went to, in a message an operator reads.
    ///
    /// The worker's name alone when the dial went there, and the name AND the address
    /// when it went to a hint: "could not be reached" about a bare address sends an
    /// operator looking for a machine by a number nobody configured.
    /// @param job The job.
    /// @return The phrase.
    [[nodiscard]] std::string Where(LeasedJob const& job)
    {
        return WorkerAt(job.worker, job.endpoint);
    }

    /// Send one preprocessed translation unit to the address @p job names, and return
    /// the worker's answer as it came.
    ///
    /// Split from `InterpretCompile` so the dial order in `Dispatch` can look at an
    /// outcome -- and dial again -- before anything is decided from it.
    /// @param exchange How to reach the worker.
    /// @param job The lease, the address and what to compile under it.
    /// @param budget How long this dial may take.
    /// @return The exchange's outcome.
    [[nodiscard]] CacheOutcome ExchangeCompile(IEndpointExchange& exchange, LeasedJob const& job, ExchangeBudget budget)
    {
        auto const argsField = EncodeArgs(job.request.args);
        // **The client's WHOLE spelling travels, not its base name** (#660). It used to
        // be truncated here, on the reasoning that a worker "has no use for the client's
        // directory and no business learning it" -- which was already inconsistent with
        // its own struct, since `compileDir` and `compileDirReplacement` beside it carry
        // exactly that directory and have since #506.
        //
        // What the truncation cost: clang takes `DW_AT_name` from the input file path,
        // so a dispatched object recorded the WORKER's scratch, complete with the per-job
        // counter -- two dispatches of one translation unit giving two different objects
        // under one cache key. The worker maps that path back to this spelling with a
        // `-fdebug-prefix-map` rule; it never opens it, and `SafeSourceName` still
        // decides the file the worker creates.
        //
        // No wire change: this is the same field, carrying more of the same fact. The
        // worker digests the name it was SENT, and `InterpretCompile` verifies against
        // the same `request.sourceName`, so the two cannot come to disagree.
        //
        // Not `const`: the frame carries a whole preprocessed translation unit, so it
        // is MOVED into the exchange rather than copied on the hot path of a build.
        auto compileFrame =
            Wire::EncodeCompile(Wire::CompileRequest { .leaseToken = job.leaseToken,
                                                       .fingerprint = job.request.fingerprint,
                                                       .args = argsField,
                                                       .source = job.sourceField,
                                                       .acceptedCodecs = job.accepted,
                                                       .sourceName = job.request.sourceName,
                                                       .compileDir = job.request.compileDir,
                                                       .compileDirReplacement = job.request.compileDirReplacement,
                                                       .sourceRoot = job.request.sourceRoot,
                                                       .sourceRootReplacement = job.request.sourceRootReplacement,
                                                       .chargedBytes = job.chargedBytes,
                                                       .admissionCacheKey = job.admissionCacheKey,
                                                       .admissionSourcePath = job.admissionSourcePath });
        return exchange.Exchange(job.endpoint, std::move(compileFrame), job.credential, budget);
    }

    /// Turn the compile exchange's outcome into what `Dispatch` returns.
    ///
    /// Split out of `Dispatch` so the lease has exactly ONE place to be resolved.
    /// Every branch below is a way a job can end, and a release written per branch
    /// is a release somebody forgets on the branch added next -- which is how the
    /// key this lease pins comes to be pinned for the full lease timeout.
    /// @param compileOutcome What the last dial answered.
    /// @param job The lease, the address that answered and what was compiled under it.
    /// @return What happened, as `Dispatch` will return it.
    [[nodiscard]] DispatchResult InterpretCompile(CacheOutcome const& compileOutcome, LeasedJob const& job)
    {
        if (compileOutcome.kind == CacheOutcomeKind::Transport)
        {
            // Unreachable, broken mid-reply, or out of budget. The three are one
            // ANSWER here -- compile it locally -- and for a long time they were one
            // sentence too, which is a different thing (#247). "that machine is off"
            // and "that compile took longer than the budget" are fixed in different
            // places, and the endpoint alone cannot tell them apart. Named, so the
            // dispatch that now fails in seconds instead of minutes says why it did.
            auto refused = Refused(DispatchStatus::Unavailable,
                                   std::format("compile exchange with {} {}",
                                               Where(job),
                                               DescribeTransportFailure(compileOutcome.transportFailure)));
            // And only the first of them names the worker for the memo, by the endpoint
            // it ADVERTISES -- what the scheduler compares an exclusion against. The
            // verdict is `TransportFailureTable`'s, never a comparison written here.
            //
            // Only a dial at the NAME can say so. A hint that reached nothing is a stale
            // address, and the name is dialled after it (`HintRetryTransportFailures`),
            // so the dial that decides is the name's; a hint outcome arriving here
            // unreached is one the name was never asked about.
            if (MarksUnreachable(compileOutcome.transportFailure) && job.endpoint == job.worker)
                refused.unreachedWorker = std::string { job.worker };
            return refused;
        }
        if (!compileOutcome.IsHit())
            // A refusal here is the worker declining the JOB -- an unknown lease, a
            // fingerprint it does not have, an argument it will not accept. Distinct
            // from the compiler running and rejecting the code, which arrives as a
            // successful exchange carrying a non-zero exit code.
            return DeclinedBy(
                compileOutcome,
                ExchangeSite { .endpoint = std::string { job.endpoint }, .opcode = std::to_underlying(Wire::Op::Compile) },
                std::format("{} refused the job: {}", Where(job), DescribeOutcome(compileOutcome)));

        auto const result = Wire::DecodeCompileResult(compileOutcome.value);
        if (!result.has_value())
            return Refused(DispatchStatus::Unavailable, "malformed compile result");

        // --- is this reply from the worker the grant named? ----------------------
        //
        // FIRST, before anything the reply claims is acted on -- its correlation included -- and
        // before a byte of the object is expanded: everything below is a claim, and a claim from a
        // machine that cannot sign as the named worker is nobody's (W-4). A stale hint or a name
        // that now answers elsewhere reaches a machine that accepted the job and could return any
        // object; used, it would be cached here and written through to the fleet's shared tier.
        // Refused, never used, and the build compiles locally.
        if (!CompileReplyIsSealedBy(job.workerKey, result->correlation, result->object, result->signature))
            return Refused(DispatchStatus::Unauthenticated,
                           std::format("{} answered with a reply not signed by the worker the grant named{}; its "
                                       "object is not used",
                                       Where(job),
                                       result->signature.empty() ? " (it carried no signature)" : ""));

        // --- is this a reply to THIS request? ---------------------------------
        //
        // Asked before the object is expanded, and before any of it is looked at, so
        // a reply about somebody else's compile costs this client a comparison and
        // never a decompression.
        //
        // Recomputed from what this client ASKED FOR, against what the worker says it
        // actually compiled -- the digest on the reply was taken inside the runner,
        // from the vector it spawned and the text it wrote, so the two agree only when
        // the worker did the work this request describes. A `Refused`, never a
        // best-effort match and never a fallback to using the object anyway: that is
        // the whole ticket. A crossed reply accepted here is a wrong object under a
        // correct key, which is silent, cached, and shared with every other machine
        // that later fetches that key (#280).
        auto const expected =
            CompileCorrelation(CorrelatedCompile { .preprocessed = job.request.preprocessed,
                                                   .args = job.request.args,
                                                   .fingerprint = job.request.fingerprint,
                                                   .sourceName = job.request.sourceName,
                                                   .compileDir = job.request.compileDir,
                                                   .compileDirReplacement = job.request.compileDirReplacement,
                                                   .sourceRoot = job.request.sourceRoot,
                                                   .sourceRootReplacement = job.request.sourceRootReplacement });
        if (Wire::AsStringView(result->correlation) != expected)
            return Refused(DispatchStatus::Mismatched,
                           std::format("{} answered about a different compile (expected {}, got {})",
                                       Where(job),
                                       expected,
                                       DescribeCorrelation(result->correlation)));

        // The worker's declared decompressed size is checked before a byte of it is
        // expanded -- see `Unenvelope`. The reason travels, because "distribution
        // stopped helping" is otherwise a whole investigation.
        auto object = Unenvelope(result->object, job.maxObjectBytes);
        if (!object.has_value())
            return Refused(DispatchStatus::Unavailable,
                           std::format("compile result object from {} could not be decoded: {}",
                                       Where(job),
                                       DescribeEnvelopeError(object.error())));

        return DispatchResult { .status = DispatchStatus::Compiled,
                                .exitCode = static_cast<int>(result->exitCode),
                                .object = *std::move(object),
                                .stdoutText = std::string { Wire::AsStringView(result->stdoutText) },
                                .stderrText = std::string { Wire::AsStringView(result->stderrText) },
                                .detail = {},
                                // The worker by its NAME, whichever address reached it: the
                                // memo forgets an exclusion under the name it was noted by.
                                .workerEndpoint = std::string { job.worker },
                                .dialledEndpoint = {},
                                .declinedAt = {},
                                .leaseTransport = TransportFailure::None,
                                .leaseEndpoint = {},
                                .unreachedWorker = {},
                                .refusal = {} };
    }

    /// Tell the scheduler this lease is done with, however the job ended.
    ///
    /// Without it the key stays marked in-flight for the scheduler's whole lease
    /// timeout -- ten minutes by default -- so recompiling the same translation unit
    /// inside that window is refused `already-in-flight` and falls back to a local
    /// compile (#212). Expiry is the safety net for a client that DIED; this is the
    /// ordinary path.
    ///
    /// A fresh connection rather than the one the lease came back on, and that is
    /// not tidiness: the scheduler sweeps a connection that has been idle for five
    /// seconds (`FrameServer::RequestTimeout`), and a compile takes longer than
    /// that far more often than not. Holding it would make the release fail exactly
    /// when there was something to release.
    ///
    /// **Best effort and deliberately silent.** Every reason it can fail --
    /// scheduler restarted, leadership moved, the lease already expired -- is one
    /// the client can do nothing about and the fleet recovers from on its own, and
    /// there is no caller decision it could change.
    /// @param exchange How to reach the scheduler.
    /// @param scheduler The scheduler that ISSUED this lease, which is not always the
    ///        one the client was configured with -- see `LeaseFromFleet`. A release
    ///        sent anywhere else resolves nothing: the key stays marked in flight on
    ///        the machine that actually holds it, which is the outcome this function
    ///        exists to prevent, reached by a different route (#237).
    /// @param request The job, for the key.
    /// @param leaseToken The token that was granted.
    /// @param credential Presented to the scheduler.
    /// @param budget The control budget; a release is a short request/reply and
    ///        must not inherit the compile's minutes.
    void ReleaseLease(IEndpointExchange& exchange,
                      std::string_view scheduler,
                      DispatchRequest const& request,
                      std::string_view leaseToken,
                      Credential const& credential,
                      ExchangeBudget budget)
    {
        // The key travels with the token: a token alone is a number a restarted
        // scheduler will have reissued, and resolving the wrong lease frees a key
        // somebody else is building.
        auto frame = Wire::EncodeRelease(Wire::ReleaseRequest { .leaseToken = leaseToken, .key = request.objectKey });
        (void) exchange.Exchange(scheduler, std::move(frame), credential, budget);
    }

    /// How many `NotLeader` redirects one lease will follow.
    ///
    /// Two, which is one more than a correct fleet ever needs: a client points at a
    /// member, that member names the leader, and the second ask is answered. The
    /// spare hop covers the leader having moved again between the two, which an
    /// election in progress makes ordinary rather than exotic.
    ///
    /// Bounded at all because the chain is not this client's to trust. Two nodes that
    /// disagree about who leads -- a partition healing, a stale `_knownLeader` -- can
    /// name each other indefinitely, and a client without a ceiling would spend a
    /// build's worth of connects discovering that. The ceiling turns a cycle into an
    /// ordinary local compile, which is what every other lease refusal already means.
    constexpr int MaxLeaseRedirects = 2;

    /// One lease, following `NotLeader` to wherever it points.
    struct LeaseAttempt
    {
        CacheOutcome outcome;  ///< How the last exchange ended.
        std::string scheduler; ///< Who answered it, and who must resolve the lease.
    };

    /// Ask for a lease, following a redirect rather than reading it as a refusal.
    ///
    /// `SchedulerService` has always answered a non-leader with the leader's endpoint
    /// and this client used to discard it, so one election took every launcher out of
    /// distribution until somebody re-pointed them by hand (#237). The endpoint that
    /// finally answers travels back with the outcome because the RELEASE has to go to
    /// the same place -- see `ReleaseLease`.
    /// @param exchange How to reach a scheduler.
    /// @param start The configured endpoint to begin at.
    /// @param request The job, for the fingerprint and key.
    /// @param accepted What this client will read an object back in.
    /// @param credential Presented to each scheduler.
    /// @param budget The control budget, spent per attempt.
    /// @return The final outcome and the endpoint that produced it.
    [[nodiscard]] LeaseAttempt LeaseFromFleet(IEndpointExchange& exchange,
                                              std::string_view start,
                                              DispatchRequest const& request,
                                              Wire::CodecList const& accepted,
                                              Credential const& credential,
                                              ExchangeBudget budget)
    {
        LeaseAttempt attempt { .outcome = {}, .scheduler = std::string { start } };
        // Views over the caller's strings, built once: the same list rides every hop,
        // because a redirect changes who decides and not which workers this client
        // could not reach.
        std::vector<std::string_view> const excluded { request.excludedWorkers.begin(), request.excludedWorkers.end() };
        for (auto const hop: std::views::iota(0, MaxLeaseRedirects + 1))
        {
            // Rebuilt per attempt: `Exchange` takes the frame by value and moves it,
            // so the second ask cannot reuse the first one's bytes.
            auto frame =
                Wire::EncodeLease(Wire::LeaseRequest { .fingerprint = request.fingerprint,
                                                       .key = request.objectKey,
                                                       .acceptedCodecs = accepted,
                                                       .excluded = excluded,
                                                       .toolchainLabel = SendableToolchainLabel(request.toolchainLabel),
                                                       .origin = request.askOrigin });
            attempt.outcome = exchange.Exchange(attempt.scheduler, std::move(frame), credential, budget);

            auto redirect = RedirectTarget(attempt.outcome);
            // The ceiling is tested BEFORE the endpoint is advanced, and that is the
            // whole of what `scheduler` promises: it names whoever ANSWERED. Running
            // out of hops while still being redirected would otherwise leave it
            // naming a machine nobody asked -- harmless only for as long as every
            // caller happens to check `IsHit()` first, which is exactly the shape of
            // trap the RELEASE rule above exists to close.
            //
            // Out of hops, the outcome is returned as it stands so the caller reports
            // the scheduler's own words rather than inventing a reason. `Declined` is
            // right: the fleet said something ordinary and this compile happens
            // locally, which is what every other lease refusal already means.
            if (!redirect.has_value() || hop == MaxLeaseRedirects)
                return attempt;
            attempt.scheduler = std::move(*redirect);
        }
        return attempt; // unreachable: the last turn of the loop always returns
    }

    /// The refusal for a job carrying an argument no worker passes on, or nothing.
    ///
    /// The first such argument is named -- reduced the way the worker's own refusal reduces it, because
    /// it is text a build wrote and it lands in a log. Shared by both ways of dispatching, so the
    /// table is consulted in one place.
    /// @param request The job.
    /// @return The refused result, or nullopt when every argument may travel.
    [[nodiscard]] std::optional<DispatchResult> DeniedHere(DispatchRequest const& request)
    {
        for (auto const& arg: request.args)
            if (FindDeniedArgument(arg, request.family) != nullptr)
            {
                auto result = Refused(
                    DispatchStatus::DeniedHere,
                    std::format("argument {} is one no worker passes to a compiler, whatever it is configured to allow",
                                PrintableArgument(arg)));
                result.refusal = result.detail;
                return result;
            }
        return std::nullopt;
    }

    /// The dial hint a grant carries, if it is one: a hint that is not an address to dial -- or that IS
    /// the name -- is no hint. The same predicate `RedirectTarget` and `DialEndpoint` ask, so "may this be
    /// dialled" has one answer (`Core/HostPort.hpp`); and one function for both grants, a lease's and an
    /// admission's, so the two cannot come to dial differently.
    /// @param hint What the grant relayed beside the name.
    /// @param endpoint The worker's advertised name, which the token signs.
    /// @return The hint to dial first, or empty.
    [[nodiscard]] std::string UsableDialHint(std::string_view hint, std::string_view endpoint)
    {
        return ParseDialEndpoint(hint).has_value() && hint != endpoint ? std::string { hint } : std::string {};
    }

    /// What a grant, however it was made, tells the compile leg.
    struct GrantedJob
    {
        std::string endpoint;                  ///< The worker by its advertised name.
        std::string token;                     ///< What authorizes the job there.
        std::string hint;                      ///< A dial hint, or empty.
        Wire::CodecList workerCodecs;          ///< What the worker can decode.
        std::span<std::byte const> workerKey;  ///< The key its reply must be sealed under.
        std::chrono::milliseconds lifetime {}; ///< What the grant lives for; zero means it named none.
        core::platform::SteadyTimePoint start; ///< Where the grant's age starts: a lease's ask, an admission's receipt.
        std::optional<std::uint64_t> chargedBytes {}; ///< What the queue charged; empty on a lease.
        std::string_view admissionCacheKey {};        ///< The key the peak is filed under; empty on a lease.
        std::string_view admissionSourcePath {};      ///< The shape that peak is filed under; empty on a lease.
    };

    /// The compile leg of a dispatch: envelope the source against the worker's codecs, dial the hint
    /// and then, only when nothing ran there, the name, and read the answer.
    ///
    /// Everything a lease dispatch does between "the worker is named" and "hand the lease back", and
    /// everything an admission dispatch does once the queue named it -- one body, so the two cannot
    /// come to compile differently.
    /// @param exchange How to reach the worker.
    /// @param request The job.
    /// @param budgets The deadlines.
    /// @param credential Presented to the worker.
    /// @param accepted What this client reads back.
    /// @param grant The grant.
    /// @param now The clock the grant's age is read on.
    /// @return What happened; `leaseEndpoint` is the caller's to set.
    [[nodiscard]] DispatchResult CompileUnderGrant(IEndpointExchange& exchange,
                                                   DispatchRequest const& request,
                                                   DispatchBudgets const& budgets,
                                                   Credential const& credential,
                                                   Wire::CodecList const& accepted,
                                                   GrantedJob const& grant,
                                                   core::platform::IClock& now)
    {
        auto const available = AvailableCodecs();
        // --- have the worker compile it -------------------------------------
        // Compressed against the WORKER's codecs, which the grant relayed -- not against
        // this client's. The two need not agree, and guessing wrong would only be
        // discovered after the whole preprocessed payload had crossed the network. And with
        // what this client can PRODUCE (`available`), never `accepted`: narrowing what this
        // client can *read* must not narrow what it can *write*, because the client never
        // decodes its own source -- the worker does. Folding the two together is the same
        // conflation of two codec lists that #265 was.
        //
        // Enveloped ONCE: a dial at the name after one at the hint resends these bytes.
        auto const sourceField = Envelope(Wire::AsBytes(request.preprocessed), grant.workerCodecs, available);
        auto const jobAt = [&](std::string_view address) {
            return LeasedJob { .endpoint = address,
                               .worker = grant.endpoint,
                               .leaseToken = grant.token,
                               .accepted = accepted,
                               .credential = credential,
                               .request = request,
                               .sourceField = sourceField,
                               .maxObjectBytes = budgets.maxDecompressedBytes,
                               .workerKey = grant.workerKey,
                               .chargedBytes = grant.chargedBytes,
                               .admissionCacheKey = grant.admissionCacheKey,
                               .admissionSourcePath = grant.admissionSourcePath };
        };
        // What is LEFT of the grant's bound, not this process's and not the grant's whole
        // lifetime -- `UnderGrantedLease` carries the argument for both halves. Measured
        // again at EACH dial, because a dial at the name starts after the hint's has
        // already spent some of the grant.
        auto const leftOfGrant = [&] {
            return UnderGrantedLease(budgets.compile,
                                     grant.lifetime,
                                     std::chrono::duration_cast<std::chrono::milliseconds>(now.now() - grant.start));
        };

        auto dialled = grant.hint.empty() ? grant.endpoint : grant.hint;
        auto outcome =
            ExchangeCompile(exchange, jobAt(dialled), grant.hint.empty() ? leftOfGrant() : AtDialHint(leftOfGrant()));
        // At most ONE more dial, and only when nothing ran at the hint: a second dial after a
        // machine was reached could compile the job twice.
        if (!grant.hint.empty() && RetriesAtAdvertisedName(outcome))
        {
            dialled = grant.endpoint;
            outcome = ExchangeCompile(exchange, jobAt(dialled), leftOfGrant());
        }

        auto result = InterpretCompile(outcome, jobAt(dialled));
        result.dialledEndpoint = dialled;
        return result;
    }

} // namespace

std::optional<std::string> ToolchainLabelWithheldBecause(std::string_view label)
{
    if (!IsValidUtf8(label))
        return std::string { "it is not valid UTF-8" };
    if (label.size() > Wire::MaxToolchainLabelBytes)
        return std::format("it is {} bytes, and a scheduler records at most {}", label.size(), Wire::MaxToolchainLabelBytes);
    return std::nullopt;
}

std::string_view SendableToolchainLabel(std::string_view label)
{
    return ToolchainLabelWithheldBecause(label).has_value() ? std::string_view {} : label;
}

std::vector<std::string> DecodeArgs(std::span<std::byte const> field)
{
    std::vector<std::string> out;
    std::size_t offset = 0;
    while (offset + sizeof(std::uint32_t) <= field.size())
    {
        auto const length = ReadBigEndian<std::uint32_t>(field.subspan(offset, sizeof(std::uint32_t)));
        offset += sizeof(std::uint32_t);
        if (field.size() - offset < length)
            return {}; // truncated: refuse the whole list rather than a prefix of it
        out.emplace_back(Wire::AsStringView(field.subspan(offset, length)));
        offset += length;
    }
    return offset == field.size() ? out : std::vector<std::string> {};
}

DispatchResult Dispatch(IEndpointExchange& exchange,
                        DispatchRequest const& request,
                        DispatchBudgets const& budgets,
                        Credential const& credential,
                        Wire::CodecList const& acceptedCodecs,
                        core::platform::IClock* clock)
{
    core::platform::SteadyClock ownClock;
    core::platform::IClock& now = clock != nullptr ? *clock : ownClock;

    // `accepted` is what this client will read back, which a caller may narrow and which therefore
    // is not the same question as what it can produce -- see where the source is enveloped.
    auto const available = AvailableCodecs();
    auto const& accepted = acceptedCodecs.empty() ? available : acceptedCodecs;

    // --- refuse what no worker will run -------------------------------------
    // Before the lease: see `DeniedHere`.
    if (auto denied = DeniedHere(request); denied.has_value())
        return std::move(*denied);

    // --- ask the scheduler where to compile ---------------------------------
    // Following `NotLeader` rather than reading it as a refusal, and remembering who
    // answered: the lease must be resolved against whoever issued it (#237).
    //
    // Stamped BEFORE the ask, and this is the whole of #1122's fix on this side. The
    // grant's lifetime runs from the scheduler's mint, which happens somewhere inside
    // this call -- redirects included, since a `NotLeader` hop is time the client
    // spent and the eventual mint is later still. Taking "now" here therefore
    // over-states how much of the grant is gone rather than under-stating it, and
    // over-stating is the safe direction: the client gives up a little early instead
    // of waiting past a lease the scheduler has already reclaimed.
    auto const askedAt = now.now();
    auto const lease = LeaseFromFleet(exchange, request.schedulerEndpoint, request, accepted, credential, budgets.control);
    auto const& leaseOutcome = lease.outcome;
    if (leaseOutcome.kind == CacheOutcomeKind::Transport)
    {
        // Unreachable or broken mid-reply. Nothing was leased, so there is nothing
        // to release and the worker is never asked -- the client does not guess at
        // an endpoint the scheduler did not name. HOW it failed, and at which
        // scheduler, travel back for the reachability memo.
        auto refused = Refused(DispatchStatus::Unavailable, "scheduler exchange failed");
        refused.leaseTransport = leaseOutcome.transportFailure;
        refused.leaseEndpoint = lease.scheduler;
        return refused;
    }
    if (!leaseOutcome.IsHit())
    {
        // NoWorker, NoCapacity, AlreadyInFlight, DispatchNotPermitted -- every one
        // of them ordinary, and every one answered by compiling locally. The
        // scheduler's own words travel so the caller can say which it was.
        auto declined =
            DeclinedBy(leaseOutcome,
                       ExchangeSite { .endpoint = lease.scheduler, .opcode = std::to_underlying(Wire::Op::Lease) },
                       DescribeOutcome(leaseOutcome));
        declined.leaseEndpoint = lease.scheduler;
        return declined;
    }

    auto const grant = Wire::DecodeLeaseGrant(leaseOutcome.value);
    if (!grant.has_value())
    {
        auto refused = Refused(DispatchStatus::Unavailable, "malformed lease grant");
        refused.leaseEndpoint = lease.scheduler;
        return refused;
    }

    auto const endpoint = std::string { Wire::AsStringView(grant->endpoint) };
    auto const token = std::string { Wire::AsStringView(grant->leaseToken) };

    // A grant that names no key for its worker names nobody this client could authenticate a
    // reply from, so no reply could be used and the translation unit is not sent at all (W-4).
    // Released like every other way out of a granted lease.
    if (grant->workerKey.size() != Wire::IdentityPublicKeyBytes)
    {
        auto refused = Refused(DispatchStatus::Unauthenticated,
                               std::format("the grant for {} names no worker key, so no reply from it could be "
                                           "authenticated; not dispatched",
                                           endpoint));
        refused.leaseEndpoint = lease.scheduler;
        ReleaseLease(exchange, lease.scheduler, request, token, credential, budgets.control);
        return refused;
    }
    auto const hint = UsableDialHint(Wire::AsStringView(grant->dialHint), endpoint);
    // A leader that does not keep a machine off its own workers (#1745) granted this client its own machine:
    // the compile there would be this one plus a second preprocess and a loopback transfer. Released like
    // every other way out of a granted lease.
    if (request.ownMachine && request.ownMachine(hint.empty() ? endpoint : hint, grant->workerKey))
    {
        auto own = OwnMachineGrant(endpoint);
        own.leaseEndpoint = lease.scheduler;
        ReleaseLease(exchange, lease.scheduler, request, token, credential, budgets.control);
        return own;
    }

    // The lease conversation is over and its connection is already gone: an exchange
    // owns its socket for exactly one request/reply. Holding one for the length of a
    // compile would spend a slot of the scheduler's connection budget per parallel
    // launcher on nothing, and the scheduler would sweep it anyway.
    auto result = CompileUnderGrant(exchange,
                                    request,
                                    budgets,
                                    credential,
                                    accepted,
                                    GrantedJob { .endpoint = endpoint,
                                                 .token = token,
                                                 .hint = hint,
                                                 .workerCodecs = grant->workerCodecs,
                                                 .workerKey = grant->workerKey,
                                                 .lifetime = grant->lifetime,
                                                 .start = askedAt },
                                    now);
    // The lease leg completed, whatever the compile did: `leaseTransport` stays `None`.
    result.leaseEndpoint = lease.scheduler;

    // --- and hand the lease back, however that went -------------------------
    // On every path out of the compile, which is why the compile is a function
    // rather than a run of early returns: an unreachable worker, a refused job and
    // a finished one all mean the same thing to the scheduler -- this key is no
    // longer being built here. ONE release whichever addresses were dialled: the
    // hint and the name are one lease, issued once.
    ReleaseLease(exchange, lease.scheduler, request, token, credential, budgets.control);
    return result;
}

DispatchResult Dispatch(IEndpointExchange& exchange,
                        DispatchRequest const& request,
                        AdmitTicket const& ticket,
                        DispatchBudgets const& budgets,
                        Credential const& credential,
                        Wire::CodecList const& acceptedCodecs,
                        core::platform::IClock* clock)
{
    core::platform::SteadyClock ownClock;
    core::platform::IClock& now = clock != nullptr ? *clock : ownClock;
    auto const available = AvailableCodecs();
    auto const& accepted = acceptedCodecs.empty() ? available : acceptedCodecs;

    if (auto denied = DeniedHere(request); denied.has_value())
        return std::move(*denied);

    // The key the reply must be sealed under is the one the leader relayed beside the token, as a lease
    // grant relays it. A grant naming none names nobody this client could authenticate a reply from, so
    // nothing is sent -- the same refusal a lease grant meets (W-4).
    if (ticket.workerKey.size() != Wire::IdentityPublicKeyBytes)
        return Refused(DispatchStatus::Unauthenticated,
                       std::format("the grant for {} names no worker key, so no reply from it could be "
                                   "authenticated; not dispatched",
                                   ticket.endpoint));

    return CompileUnderGrant(exchange,
                             request,
                             budgets,
                             credential,
                             accepted,
                             GrantedJob { .endpoint = ticket.endpoint,
                                          .token = ticket.leaseToken,
                                          .hint = UsableDialHint(ticket.dialHint, ticket.endpoint),
                                          .workerCodecs = ticket.workerCodecs,
                                          .workerKey = ticket.workerKey,
                                          .lifetime = ticket.lifetime,
                                          .start = ticket.receivedAt,
                                          .chargedBytes = ticket.chargedBytes,
                                          .admissionCacheKey = request.objectKey,
                                          .admissionSourcePath = request.admissionSourcePath },
                             now);
}

std::string FirstDialedOf(std::string_view endpoint, std::string_view dialHint)
{
    auto hint = UsableDialHint(dialHint, endpoint);
    return hint.empty() ? std::string { endpoint } : hint;
}

DispatchResult OwnMachineGrant(std::string_view endpoint)
{
    auto own = Refused(DispatchStatus::Declined,
                       std::format("the grant named {}, which is this machine; compiling here", endpoint));
    own.decline = DeclineCause::OwnMachine;
    return own;
}

bool IsWorkerCapacityRefusal(DispatchResult const& result) noexcept
{
    return result.status == DispatchStatus::Declined && result.declinedAt.has_value()
           && result.declinedAt->opcode == std::to_underlying(Wire::Op::Compile)
           && (result.decline == DeclineCause::NoCapacity || result.decline == DeclineCause::NodeBusy);
}

bool IsWorkerCompileKilled(DispatchResult const& result) noexcept
{
    return result.status == DispatchStatus::Declined && result.declinedAt.has_value()
           && result.declinedAt->opcode == std::to_underlying(Wire::Op::Compile)
           && result.decline == DeclineCause::MemoryKilled;
}

} // namespace Pace::Cc
