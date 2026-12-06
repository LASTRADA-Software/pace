// SPDX-License-Identifier: Apache-2.0
#include "ArgumentDenials.hpp"
#include "CompileCorrelation.hpp"
#include "CompileJob.hpp"
#include "Dispatch.hpp"
#include "Stats.hpp"
#include "TicketCredentials.hpp"

#include <Pace/Core/EnumTable.hpp>
#include <Pace/Distributed/LeaseToken.hpp>
#include <Pace/Protocol/CompileReplySeal.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <core/async/SyncRun.hpp>
#include <core/net/KeepAlive.hpp>
#include <core/platform/Clock.hpp>
#include <tests/CompileReplyFakes.hpp>
#include <tests/LeaseRosterFakes.hpp>
#include <tests/TicketFakes.hpp>
#include <tests/Unwrap.hpp>

using namespace Pace;
using namespace Pace::Cc;
using Pace::Testing::Unwrap;
namespace Wire = Pace::CompileCacheWire;

namespace
{
/// A notice these cases do not inspect.
///
/// Shared on purpose: every case here asserts the OUTCOME's `credentialIgnored`
/// flag, not the diagnostic, and a fresh object per call would imply they cared. The
/// cases that do care build their own recording notice, because a shared one reports
/// once and would let whichever case ran first silence the rest -- a coupling to
/// Catch2's ordering that is invisible until it fails.
/// @return A notice with no sink.
[[nodiscard]] Pace::Cc::CredentialNotice& Unwatched()
{
    static Pace::Cc::CredentialNotice notice = Pace::Cc::CredentialNotice::Silent();
    return notice;
}

/// One scripted peer: replays canned replies and records what it was sent.
class ScriptedPeer final: public core::net::ISocket
{
  public:
    explicit ScriptedPeer(std::vector<std::byte> replies, std::vector<std::byte>* sentSink):
        _replies(std::move(replies)),
        _sent(sentSink)
    {
    }

    [[nodiscard]] core::net::IoAwaitable write(std::span<std::byte const> bytes) override
    {
        if (_sent != nullptr)
            _sent->insert(_sent->end(), bytes.begin(), bytes.end());
        return core::net::IoAwaitable { core::net::IoResult { bytes.size() } };
    }

    [[nodiscard]] core::net::IoAwaitable read(std::span<std::byte> buffer) override
    {
        // A read of zero is EOF, which is how a peer that ran out of script tells
        // RecvExactly the frame was short.
        auto const take = std::min(_replies.size() - _cursor, buffer.size());
        std::copy_n(_replies.begin() + static_cast<std::ptrdiff_t>(_cursor), take, buffer.begin());
        _cursor += take;
        return core::net::IoAwaitable { core::net::IoResult { take } };
    }

    [[nodiscard]] core::net::IoAwaitable writeVectored(std::span<std::span<std::byte const> const> /*segments*/,
                                                       std::shared_ptr<void const> /*keepAlive*/ = {}) override
    {
        return core::net::IoAwaitable { core::net::IoResult { 0 } };
    }

    void close() noexcept override {}
    [[nodiscard]] bool isClosed() const noexcept override
    {
        return false;
    }
    [[nodiscard]] std::string peerAddress() const override
    {
        return "scripted";
    }

  private:
    std::vector<std::byte> _replies;
    std::vector<std::byte>* _sent;
    std::size_t _cursor { 0 };
};

/// An exchange that answers from a scripted peer per endpoint, and records which
/// endpoints were reached, in what order, and under which budget.
///
/// The peer is driven with `core::async::syncRun` because a `ScriptedPeer`'s awaitables resolve
/// inline and so never leave the task suspended -- the precondition `core::async::syncRun`
/// states. That keeps the framing under test: these cases assert what went ON the
/// wire, which an exchange double returning a hand-built `CacheOutcome` could not.
class ScriptedFleet final: public IEndpointExchange
{
  public:
    /// Register a peer for `endpoint`. An endpoint with no entry is unreachable,
    /// which is how the "worker is down" cases are written.
    void Serve(std::string endpoint, std::vector<std::byte> replies)
    {
        _scripts.emplace(std::move(endpoint), std::move(replies));
    }

    /// Stop answering `endpoint` after `dials` connections.
    ///
    /// The peer that was there and is not any more -- a scheduler that restarted or
    /// lost leadership while a compile ran. Reachability has to change *during* a
    /// dispatch to be that case at all, which is why it is a count rather than a
    /// registration the test could simply omit.
    void ReachableFor(std::string endpoint, std::size_t dials)
    {
        _limits.insert_or_assign(std::move(endpoint), dials);
    }

    /// Make `endpoint` take `duration` to answer.
    ///
    /// A worker writes nothing until the compiler has finished, so how long a
    /// remote compile takes is the whole of what the budget has to cover. An
    /// exchange given less than this gets what a real one would: the deadline
    /// closes the socket, the reply never arrives, and the outcome is a transport
    /// failure. No clock is advanced -- the duration is a property of the scripted
    /// peer, and comparing it against the budget is the whole model.
    void AnswersAfter(std::string endpoint, std::chrono::milliseconds duration)
    {
        _durations.insert_or_assign(std::move(endpoint), duration);
    }

    /// Make talking to `endpoint` cost `duration` of the CLIENT's clock.
    ///
    /// Deliberately a second knob rather than a second meaning for `AnswersAfter`,
    /// which models a peer that is slow to answer and advances nothing. This models
    /// the round trip PASSING, which is a fact about the client and is what
    /// `UnderGrantedLease` charges against a grant
    /// ([#1122](https://github.com/LASTRADA-Software/pace/issues/1122)). Folding
    /// the two would have silently moved the clock under every case that already uses
    /// `AnswersAfter` to test a deadline, which is the one place a moving clock is the
    /// subject rather than the scenery.
    ///
    /// @param endpoint Which peer the time is spent talking to.
    /// @param duration How far `UseClock`'s clock moves per exchange with it. Without
    ///        `UseClock` this records the intent and moves nothing.
    void CostsTime(std::string endpoint, std::chrono::milliseconds duration)
    {
        _costs.insert_or_assign(std::move(endpoint), duration);
    }

    /// Make every exchange with `endpoint` end in `failure`, with no reply: a peer that
    /// was reached and lost (`PeerLost`), outwaited (`Expired`) or went quiet (`Silent`).
    ///
    /// Beside `Serve` rather than instead of it, and asked FIRST, so a case states the
    /// transport's verdict without also having to leave the endpoint unserved -- which is
    /// the one spelling of `Unreached` and would say the opposite.
    /// @param endpoint Which peer.
    /// @param failure How every exchange with it ends.
    void FailsWith(std::string endpoint, TransportFailure failure)
    {
        _failures.insert_or_assign(std::move(endpoint), failure);
    }

    /// Drive `CostsTime` against this clock, which the case also hands `Dispatch`.
    /// @param clock The case's clock; must outlive this fleet.
    void UseClock(core::platform::ManualClock& clock) noexcept
    {
        _clock = &clock;
    }

    CacheOutcome Exchange(std::string_view hostPort,
                          std::vector<std::byte> frame,
                          Credential const& credential,
                          ExchangeBudget budget) override
    {
        auto const key = std::string { hostPort };
        _dialled.push_back(key);
        _budgets.push_back(budget);
        // Advanced before the reply is produced, so the time is spent DURING the
        // exchange rather than after it -- which is where a `LEASE` round trip's
        // duration actually falls relative to the mint it contains. And before every
        // way it can fail, because a dial that reached nothing still spent its time:
        // what is left of a grant after a dead hint is the subject of a case.
        if (_clock != nullptr)
            if (auto const cost = _costs.find(key); cost != _costs.end())
                _clock->advance(cost->second);
        if (auto const failed = _failures.find(key); failed != _failures.end())
        {
            CacheOutcome outcome {};
            outcome.transportFailure = failed->second;
            return outcome;
        }
        auto const it = _scripts.find(key);
        if (it == _scripts.end())
            return CacheOutcome {};
        if (auto const limit = _limits.find(key); limit != _limits.end())
        {
            if (limit->second == 0)
                return CacheOutcome {};
            --limit->second;
        }
        if (auto const slow = _durations.find(key); slow != _durations.end())
            if (budget.BoundsTotal() && budget.total < slow->second)
                return CacheOutcome {};
        ScriptedPeer peer { it->second, &_sent[key] };
        return core::async::syncRun(ExchangeFramed(&peer, &Unwatched(), std::move(frame), credential));
    }

    /// Endpoints dialled, in order. The ORDER is the assertion in several cases:
    /// the client must ask the scheduler and then go where it was sent, never
    /// guess at a worker.
    [[nodiscard]] std::vector<std::string> const& Dialled() const noexcept
    {
        return _dialled;
    }

    /// The budget each exchange ran under, in the same order as `Dialled()`.
    [[nodiscard]] std::vector<ExchangeBudget> const& Budgets() const noexcept
    {
        return _budgets;
    }

    /// Everything written to `endpoint`.
    [[nodiscard]] std::vector<std::byte> const& SentTo(std::string const& endpoint)
    {
        return _sent[endpoint];
    }

  private:
    std::vector<std::string> _dialled;
    std::vector<ExchangeBudget> _budgets;
    std::map<std::string, std::vector<std::byte>> _sent;
    std::map<std::string, std::vector<std::byte>> _scripts;
    std::map<std::string, std::size_t> _limits;
    std::map<std::string, std::chrono::milliseconds> _durations;
    std::map<std::string, std::chrono::milliseconds> _costs;
    std::map<std::string, TransportFailure> _failures;
    core::platform::ManualClock* _clock { nullptr };
};

constexpr std::string_view Scheduler = "sched:6675";
constexpr std::string_view Worker = "worker:6676";

/// A lease reply granting `Worker`.
///
/// @param codecs What the granted worker can decode.
/// @param lifetime How long the scheduler says the lease lives. Zero is what a grant
///        naming none looks like, and is the default here because most cases in this
///        file are about routing and codecs rather than about budgets.
[[nodiscard]] std::vector<std::byte> GrantReply(Wire::CodecList codecs = {}, std::chrono::milliseconds lifetime = {})
{
    return Wire::EncodeReply(Wire::Status::Ok,
                             Wire::EncodeLeaseGrant(Wire::LeaseGrant { .endpoint = Worker,
                                                                       .leaseToken = "l1",
                                                                       .workerCodecs = std::move(codecs),
                                                                       .lifetime = lifetime,
                                                                       .dialHint = {},
                                                                       .workerKey = Testing::TestWorkerPublicKey() }));
}

/// The source name as the client sends it and the worker digests it: the WHOLE path.
///
/// Deliberately restated here rather than reached from `Dispatch.cpp`, so that a change
/// to which part of the path travels shows up as a failing test instead of being
/// mirrored automatically into the expectation. It did exactly that at
/// [#660](https://github.com/LASTRADA-Software/pace/issues/660): this used to
/// return the final component, and the two cases that broke are the two that say what
/// changed. It is an identity now and stays a named function for that reason -- the next
/// change to the rule has to come through here too.
/// @param path The source path as a case spelled it.
/// @return What travels, which is all of it.
[[nodiscard]] std::string_view SentSourceName(std::string_view path)
{
    return path;
}

/// What a COMPILE reply says, with every field a case might want to make dishonest.
///
/// A struct and one encoder rather than a `CompileResult` spelled out per case: the
/// cases below vary the object field, the correlation and the exit code
/// independently, and three hand-rolled copies of the aggregate is three places for
/// a field added to the reply to be forgotten.
struct ReplyFields
{
    std::span<std::byte const> objectField; ///< The object exactly as it travels, envelope and all.
    std::string_view correlation;           ///< What the worker claims it compiled.
    std::string_view err;                   ///< The remote compiler's stderr.
    std::uint32_t exitCode { 0 };           ///< What the remote compiler thought of the code.
    /// Whose key signs it (W-4). The worker the grant names, `Testing::TestWorkerKey()`, unless a
    /// case is about a reply somebody else signed -- or nobody did, which is null.
    Ed25519KeyPair const* signer { &Testing::TestWorkerKey() };
};

/// Frame one COMPILE reply.
/// @param fields What it says.
/// @return The framed reply.
[[nodiscard]] std::vector<std::byte> ReplyFrom(ReplyFields const& fields)
{
    auto const signature =
        fields.signer != nullptr
            ? std::optional { SealCompileReply(*fields.signer, Wire::AsBytes(fields.correlation), fields.objectField) }
            : std::nullopt;
    return Wire::EncodeReply(Wire::Status::Ok,
                             Wire::EncodeCompileResult(Wire::CompileResult {
                                 .exitCode = fields.exitCode,
                                 .object = fields.objectField,
                                 .stdoutText = {},
                                 .stderrText = Wire::AsBytes(fields.err),
                                 .correlation = Wire::AsBytes(fields.correlation),
                                 .signature = signature.has_value() ? std::span<std::byte const> { *signature }
                                                                    : std::span<std::byte const> {} }));
}

/// What an honest worker would report having compiled, for `request`.
///
/// Derived from the request rather than fixed, which is what lets a case build a
/// CROSSED reply by handing it a different one -- the whole of #280's acceptance
/// criterion.
/// @param request The job.
/// @return The correlation an honest worker puts on its reply.
[[nodiscard]] std::string HonestCorrelation(DispatchRequest const& request)
{
    return CompileCorrelation(CorrelatedCompile { .preprocessed = request.preprocessed,
                                                  .args = request.args,
                                                  .fingerprint = request.fingerprint,
                                                  .sourceName = SentSourceName(request.sourceName),
                                                  .compileDir = request.compileDir,
                                                  .compileDirReplacement = request.compileDirReplacement,
                                                  .sourceRoot = request.sourceRoot,
                                                  .sourceRootReplacement = request.sourceRootReplacement });
}

/// The reply an HONEST worker sends back for `request`.
///
/// Every case here goes through it, so an honest reply is the default and a crossed
/// one has to be asked for by name.
/// @param request The job this reply answers.
/// @param object The object bytes the worker claims to have produced.
/// @param exitCode What the remote compiler thought of the code.
/// @param err The remote compiler's stderr.
/// @return The framed reply.
[[nodiscard]] std::vector<std::byte> CompileReply(DispatchRequest const& request,
                                                  std::string_view object,
                                                  std::uint32_t exitCode = 0,
                                                  std::string_view err = {})
{
    auto const enveloped =
        Wire::EncodeCodecEnvelope(Wire::IdentityCodec, static_cast<std::uint32_t>(object.size()), Wire::AsBytes(object));
    return ReplyFrom(ReplyFields {
        .objectField = enveloped, .correlation = HonestCorrelation(request), .err = err, .exitCode = exitCode });
}

/// The request frames written to `endpoint`, split apart.
///
/// A connection here carries more than one request now -- a LEASE and, later, the
/// RELEASE that resolves it -- so a test that decoded the buffer from offset zero
/// would only ever see the first.
/// @param fleet The scripted fleet that recorded them.
/// @param endpoint Whose connection to read.
/// @return One span per whole frame, in the order they were written.
[[nodiscard]] std::vector<std::span<std::byte const>> FramesTo(ScriptedFleet& fleet, std::string_view endpoint)
{
    auto const& bytes = fleet.SentTo(std::string { endpoint });
    std::vector<std::span<std::byte const>> frames;
    std::size_t offset = 0;
    while (offset + Wire::RequestHeaderSize <= bytes.size())
    {
        auto const rest = std::span<std::byte const> { bytes }.subspan(offset);
        auto const header = Wire::DecodeRequestHeader(rest);
        if (!header.has_value())
            break;
        auto const whole = Wire::RequestHeaderSize + header->payloadLength;
        if (whole > rest.size())
            break;
        frames.push_back(rest.subspan(0, whole));
        offset += whole;
    }
    return frames;
}

/// The opcode a request frame declares.
/// @param frame A whole request frame.
/// @return Its op, or nullopt when the header does not decode.
[[nodiscard]] std::optional<Wire::Op> OpOf(std::span<std::byte const> frame)
{
    auto const header = Wire::DecodeRequestHeader(frame);
    if (!header.has_value())
        return std::nullopt;
    auto const* const descriptor = Wire::FindOp(header->opRaw);
    return descriptor != nullptr ? std::optional { descriptor->code } : std::nullopt;
}

[[nodiscard]] DispatchRequest Request(std::span<std::string const> args)
{
    return DispatchRequest { .schedulerEndpoint = Scheduler,
                             .fingerprint = "gcc-13-abc",
                             .objectKey = "objkey",
                             .args = args,
                             .family = DriverFamily::Gnu,
                             .preprocessed = "int main() { return 0; }",
                             .sourceName = "a.cpp",
                             .compileDir = {},
                             .compileDirReplacement = {},
                             .sourceRoot = {},
                             .sourceRootReplacement = {} };
}

} // namespace

TEST_CASE("A dispatched compile reaches the worker the scheduler named", "[dispatch]")
{
    std::vector<std::string> const args { "-O2", "-std=c++23" };
    auto const request = Request(args);

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJECTBYTES"));

    auto const result = Dispatch(fleet, request);

    REQUIRE(result.Ran());
    CHECK(result.exitCode == 0);
    CHECK(std::string(reinterpret_cast<char const*>(result.object.data()), result.object.size()) == "OBJECTBYTES");
    CHECK(result.workerEndpoint == Worker);

    // The scheduler is asked first, then the worker it named -- the client never
    // guesses at an endpoint -- and then the scheduler again, to hand the lease
    // back. A FRESH connection for that, not the one the grant arrived on: the
    // scheduler sweeps a connection idle for five seconds and a compile takes
    // longer, so reusing it would fail exactly when there was something to release.
    REQUIRE(fleet.Dialled().size() == 3);
    CHECK(fleet.Dialled()[0] == Scheduler);
    CHECK(fleet.Dialled()[1] == Worker);
    CHECK(fleet.Dialled()[2] == Scheduler);
}

TEST_CASE("A compile longer than the cache deadline is still dispatched", "[dispatch]")
{
    // Issue #223. The launcher armed ONE deadline for every exchange it made, and
    // the dispatch legs got the cache's. A cache exchange is answered out of memory,
    // so ten seconds is right there; a worker writes nothing until the compiler has
    // finished, so the client sits in one read for the whole compile. Every
    // translation unit taking longer than ten seconds was therefore abandoned and
    // rebuilt locally -- precisely the ones distribution exists for -- while the
    // worker ran the job to completion and wrote back an object nobody read.
    using namespace std::chrono_literals;

    // Well over a minute, which is what the translation units this feature exists
    // for actually cost here -- and what a ceiling merely bigger than the cache's
    // would still have cut off. #223 measured 23.5 s on one; the slow ones are
    // slower than that, and the default has to clear them by a wide margin rather
    // than by an argument about averages.
    constexpr auto RemoteCompileTime = 90s;

    std::vector<std::string> const args { "-O2" };

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));
    fleet.AnswersAfter(std::string { Worker }, RemoteCompileTime);

    SECTION("under the default budgets")
    {
        auto const result = Dispatch(fleet, Request(args));
        REQUIRE(result.Ran());
        CHECK(std::string(reinterpret_cast<char const*>(result.object.data()), result.object.size()) == "OBJECTBYTES");
    }

    SECTION("but not when the compile leg is handed the cache's budget")
    {
        // The defect itself, written as a configuration: one budget for all three
        // legs. Without this the case above would still pass with the compile leg
        // simply never bounded, and the assertion would be about nothing.
        DispatchBudgets const shared { .control = ExchangeBudget {}, .compile = ExchangeBudget {} };
        auto const result = Dispatch(fleet, Request(args), shared);

        CHECK(result.status == DispatchStatus::Unavailable);
        CHECK(result.detail.contains(Worker));
        // And the lease was still handed back, so the key is not pinned for the
        // scheduler's whole lease timeout on the way out (#212).
        REQUIRE(fleet.Dialled().size() == 3);
        CHECK(fleet.Dialled()[2] == Scheduler);
    }
}

TEST_CASE("A slow cache does not get the compile's minutes", "[dispatch]")
{
    // The other half of the same rule. The scheduler's LEASE and RELEASE are short
    // request/reply verbs answered from its own tables, so they keep the launcher's
    // ordinary budget: raising the compile ceiling to two minutes must not make a
    // wedged scheduler hold a build for two minutes as well.
    std::vector<std::string> const args { "-O2" };

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));

    REQUIRE(Dispatch(fleet, Request(args)).Ran());

    // Lease, compile, release -- in that order, so the budgets line up with them.
    REQUIRE(fleet.Budgets().size() == 3);
    DispatchBudgets const defaults;
    CHECK(fleet.Budgets()[0].total == defaults.control.total);
    CHECK(fleet.Budgets()[1].total == defaults.compile.total);
    CHECK(fleet.Budgets()[2].total == defaults.control.total);
    // Not merely different: the compile's is the longer one, and both are bounded.
    CHECK(defaults.control.total < defaults.compile.total);
    CHECK(defaults.compile.total == DefaultDispatchTotal);
    // And it clears a real slow translation unit by a wide margin rather than by a
    // hair. A default sized just above the worst one anybody has measured is the
    // same defect one release later, so the assertion is about the MARGIN.
    CHECK(DefaultDispatchTotal >= std::chrono::minutes { 5 });
}

TEST_CASE("The compile leg is dialled with keepalive and the control legs are not", "[dispatch][keepalive]")
{
    // The case above reads `DispatchBudgets const defaults;` -- the TYPE's defaults --
    // and that is exactly why this defect survived. Production never used them: the
    // launcher built the compile budget by copying the control budget and replacing
    // its total, which overwrote `core::net::KeepAlive::Yes` with `No`, and the derivation lived
    // in `main.cpp`, which is in no test target. So the default member initializer was
    // the only statement of the intent and nothing read it, while the docs described
    // the unarmed behaviour and agreed with the code by accident.
    //
    // This case reads the PRODUCTION derivation instead. Keepalive is what answers
    // "how fast is a dead worker noticed" without shortening the deadline back into
    // #223 -- ~16 s on Linux and macOS, ~30 s on Windows, against the ten minutes the
    // flat total gives. Without it the mechanism merged for #247 is present, correct
    // and unreachable.
    constexpr std::chrono::milliseconds Connect { 1'000 };
    constexpr std::chrono::milliseconds ControlTotal { 10'000 };
    constexpr std::chrono::milliseconds CompileTotal { 600'000 };
    constexpr std::chrono::milliseconds CompileIdle { 30'000 };
    static_assert(ControlTotal != CompileTotal, "the totals must differ, or a swap passes on symmetry");
    static_assert(CompileIdle != CompileTotal, "and the idle bound must differ from the total, for the same reason");

    auto const budgets = DispatchBudgetsFor(DispatchBudgetKnobs {
        .connect = Connect, .controlTotal = ControlTotal, .compileTotal = CompileTotal, .compileIdle = CompileIdle });

    CHECK(budgets.compile.keepAlive == core::net::KeepAlive::Yes);
    CHECK(budgets.control.keepAlive == core::net::KeepAlive::No);
    // The totals reach the legs they were named for. Asserted here as well, because a
    // derivation that arms keepalive correctly and swaps the deadlines is the same
    // function getting the same job wrong.
    CHECK(budgets.control.total == ControlTotal);
    CHECK(budgets.compile.total == CompileTotal);
    CHECK(budgets.control.connect == Connect);
    CHECK(budgets.compile.connect == Connect);

    // **The idle bound is the compile leg's alone, and that is a third field on which
    // the two legs differ** (#245). A cache round trip and a scheduler round trip are
    // bounded by a round trip, so there is nothing for them to pulse and an idle bound
    // there would be a second name for the total. A dispatched compile is bounded by how
    // long a compiler runs, and its worker says `Status::Progress` while it works -- so
    // silence is what the client can measure, and it can measure it in seconds against
    // a total that has to stay minutes.
    CHECK(budgets.compile.idle == CompileIdle);
    CHECK(budgets.compile.BoundsIdle());
    CHECK(budgets.control.idle == std::chrono::milliseconds::zero());
    CHECK_FALSE(budgets.control.BoundsIdle());

    // And it survives the trip to the exchange. Asserting the struct alone would let
    // a dispatch that hands the control budget to the worker pass, which is #223 in
    // the other direction and is the mistake this file already has a case for.
    std::vector<std::string> const args { "-O2" };
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));

    REQUIRE(Dispatch(fleet, Request(args), budgets).Ran());

    // Lease, compile, release.
    REQUIRE(fleet.Budgets().size() == 3);
    CHECK(fleet.Budgets()[0].keepAlive == core::net::KeepAlive::No);
    CHECK(fleet.Budgets()[1].keepAlive == core::net::KeepAlive::Yes);
    CHECK(fleet.Budgets()[2].keepAlive == core::net::KeepAlive::No);

    // And so does the idle bound, for the reason keepalive is checked here as well as
    // on the struct: a derivation that fills the field correctly and hands the control
    // budget to the worker is the same function getting the same job wrong, and #247
    // is exactly what a budget that never reached its exchange looked like.
    CHECK(fleet.Budgets()[0].idle == std::chrono::milliseconds::zero());
    CHECK(fleet.Budgets()[1].idle == CompileIdle);
    CHECK(fleet.Budgets()[2].idle == std::chrono::milliseconds::zero());
}

TEST_CASE("A failing remote compile is a successful dispatch", "[dispatch]")
{
    // The distinction the whole result type turns on: the compiler RAN and rejected
    // the code. That is not a dispatch failure, and reporting it as one would send
    // the caller down the "the cache let us down" path instead of showing the user
    // their own compile error.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "", 1, "error: no"));

    auto const result = Dispatch(fleet, Request(args));

    REQUIRE(result.Ran());
    CHECK(result.exitCode == 1);
    CHECK(result.stderrText == "error: no");
}

TEST_CASE("Every scheduler refusal is a decline, not a failure", "[dispatch]")
{
    // NoWorker, NoCapacity, AlreadyInFlight and DispatchNotPermitted are all
    // ordinary, and all answered the same way by the caller: compile locally. The
    // scheduler's own words travel so the caller can say which it was.
    for (auto const code: { Wire::ErrorCode::NoWorker,
                            Wire::ErrorCode::NoCapacity,
                            Wire::ErrorCode::AlreadyInFlight,
                            Wire::ErrorCode::DispatchNotPermitted })
    {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(code, {}));

        std::vector<std::string> const args { "-O2" };
        auto const result = Dispatch(fleet, Request(args));

        INFO("error code " << static_cast<unsigned>(code));
        CHECK(result.status == DispatchStatus::Declined);
        CHECK_FALSE(result.Ran());
        CHECK_FALSE(result.detail.empty());
        // The worker is never dialled when there is no grant.
        CHECK(fleet.Dialled().size() == 1);
    }
}

TEST_CASE("An unreachable scheduler is unavailable, and no worker is dialled", "[dispatch]")
{
    ScriptedFleet fleet; // nothing registered
    std::vector<std::string> const args { "-O2" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::Unavailable);
    CHECK(result.detail.contains("scheduler"));
    CHECK(fleet.Dialled().size() == 1);
}

TEST_CASE("An unreachable worker is unavailable and names the endpoint", "[dispatch]")
{
    // The scheduler granted a lease pointing at a machine that is not there. Naming
    // it is the difference between an operator finding a dead node and an operator
    // seeing "distribution stopped working".
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());

    std::vector<std::string> const args { "-O2" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::Unavailable);
    CHECK(result.detail.contains(Worker));
}

TEST_CASE("A dispatch says how its lease leg ended, and at which scheduler", "[dispatch]")
{
    // What the reachability memo reads. Only an `Unreached` at the CONFIGURED scheduler
    // may be remembered, so every other way the lease leg can end has to say so too --
    // including a redirect, whose endpoint is not the configured one.
    constexpr std::string_view Leader = "leader:6675";
    std::vector<std::string> const args { "-O2" };

    SECTION("nothing answered")
    {
        ScriptedFleet fleet;
        auto const result = Dispatch(fleet, Request(args));
        CHECK(result.leaseTransport == TransportFailure::Unreached);
        CHECK(result.leaseEndpoint == Scheduler);
    }
    SECTION("the scheduler declined")
    {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NoWorker, {}));
        auto const result = Dispatch(fleet, Request(args));
        REQUIRE(result.status == DispatchStatus::Declined);
        CHECK(result.leaseTransport == TransportFailure::None);
        CHECK(result.leaseEndpoint == Scheduler);
    }
    SECTION("the grant was malformed")
    {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, Wire::EncodeReply(Wire::Status::Ok, Wire::AsBytes("not-a-grant")));
        auto const result = Dispatch(fleet, Request(args));
        REQUIRE(result.status == DispatchStatus::Unavailable);
        CHECK(result.leaseTransport == TransportFailure::None);
        CHECK(result.leaseEndpoint == Scheduler);
    }
    SECTION("the granted worker was unreachable")
    {
        // The lease leg COMPLETED; it is the worker that is down, not the scheduler.
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantReply());
        auto const result = Dispatch(fleet, Request(args));
        REQUIRE(result.status == DispatchStatus::Unavailable);
        CHECK(result.leaseTransport == TransportFailure::None);
        CHECK(result.leaseEndpoint == Scheduler);
    }
    SECTION("a redirected lease compiled")
    {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Leader));
        fleet.Serve(std::string { Leader }, GrantReply());
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));
        auto const result = Dispatch(fleet, Request(args));
        REQUIRE(result.Ran());
        CHECK(result.leaseTransport == TransportFailure::None);
        CHECK(result.leaseEndpoint == Leader);
    }
    SECTION("the leader a redirect named was unreachable")
    {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Leader));
        auto const result = Dispatch(fleet, Request(args));
        CHECK(result.leaseTransport == TransportFailure::Unreached);
        CHECK(result.leaseEndpoint == Leader);
    }
}

TEST_CASE("A worker refusing the job is a decline, not a compile", "[dispatch]")
{
    // An unknown lease, a fingerprint it does not have, an argument it will not
    // accept. Distinct from the compiler running and rejecting the code.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::UnknownLease, {}));

    std::vector<std::string> const args { "-O2" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::Declined);
    CHECK_FALSE(result.Ran());
    CHECK(result.detail.contains("unknown-lease"));
}

TEST_CASE("A decline says WHICH kind, from either end of the fleet", "[dispatch][decline]")
{
    // The wiring, asserted rather than assumed. `DeclineCauseFor` being a correct
    // table proves nothing about whether `Dispatch` consults it: a classifier with
    // no production caller is the defect it was written to fix, which this
    // repository has already paid for once.
    //
    // Compared against EACH OTHER in one case rather than one section per code.
    // Every one of these returns `Declined`, so a section asserting the STATUS
    // passes on the build this ticket is about -- the one where all of them mean
    // "the fleet declined this compile" and an operator cannot tell which remedy to
    // reach for (#618).
    auto declineFor = [](Wire::ErrorCode schedulerAnswer) {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(schedulerAnswer, {}));
        std::vector<std::string> const args { "-O2" };
        auto const result = Dispatch(fleet, Request(args));
        REQUIRE(result.status == DispatchStatus::Declined);
        return result.decline;
    };

    auto const noWorker = declineFor(Wire::ErrorCode::NoWorker);
    auto const noCapacity = declineFor(Wire::ErrorCode::NoCapacity);
    auto const withdrawn = declineFor(Wire::ErrorCode::Withdrawn);
    auto const duplicate = declineFor(Wire::ErrorCode::AlreadyInFlight);

    CHECK(noWorker == DeclineCause::NoToolchain);
    CHECK(noCapacity == DeclineCause::NoCapacity);
    CHECK(withdrawn == DeclineCause::Withdrawn);
    CHECK(duplicate == DeclineCause::AlreadyBuilding);

    // The discrimination. Each assertion above still holds if two of them collapse
    // into the third; only comparing them refuses that. These three in particular
    // are what this repository's metrics rules already refuse to sum -- a
    // misconfigured fleet, a fleet too small, and a fleet unavailable.
    CHECK(noWorker != noCapacity);
    CHECK(noCapacity != withdrawn);
    CHECK(noWorker != withdrawn);

    // And the WORKER's half, which is the other source and reaches the same field
    // through a different call site. A refusal after a lease was granted is one
    // machine to look at, not a fleet-shaped problem.
    ScriptedFleet workerRefusing;
    workerRefusing.Serve(std::string { Scheduler }, GrantReply());
    workerRefusing.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::WorkerSpawnFailed, {}));
    std::vector<std::string> const args { "-O2" };
    auto const refused = Dispatch(workerRefusing, Request(args));
    REQUIRE(refused.status == DispatchStatus::Declined);
    CHECK(refused.decline == DeclineCause::WorkerRefused);

    // #264's acceptance says the CLIENT's behaviour does not change. That is asserted
    // as an EQUALITY with the code this split off from, not merely as `WorkerRefused`
    // -- the point is that a launcher meeting either compiles locally, so grading the
    // new one differently would change what builds do to deliver a metrics fix.
    CHECK(DeclineCauseFor(Wire::ErrorCode::WorkerCompilerUnclassified)
          == DeclineCauseFor(Wire::ErrorCode::WorkerSpawnFailed));

    // And that it is not `Unrecognised`, which is what a missing row looks like and
    // reads as a peer from the future rather than this build forgetting one.
    CHECK(DeclineCauseFor(Wire::ErrorCode::WorkerCompilerUnclassified) != DeclineCause::Unrecognised);
    CHECK(refused.decline != noWorker);
}

TEST_CASE("CompileKilled: a worker that killed the compile is declined as a kill, never as a compile", "[dispatch][decline]")
{
    // A compile the worker's machine killed for memory answered nothing about the code. It must
    // never arrive as `Compiled` with the 137 a kill leaves behind -- the launcher would report a
    // compiler failure for a TU that compiles -- and it is its OWN cause (#1770): an admitted one goes
    // back into the queue, where every other worker-side refusal compiles here.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker },
                Wire::EncodeErrorReply(Wire::ErrorCode::WorkerCompileKilled,
                                       "the compiler of a.cpp was killed (ceiling): this node's compile memory "
                                       "ceiling was reached"));
    std::vector<std::string> const args { "-O2" };
    auto const result = Dispatch(fleet, Request(args));

    REQUIRE(result.status == DispatchStatus::Declined);
    CHECK(result.status != DispatchStatus::Compiled);
    CHECK(result.decline == DeclineCause::MemoryKilled);
    CHECK(IsWorkerCompileKilled(result));
    CHECK_FALSE(IsWorkerCapacityRefusal(result));
    CHECK(DeclineCauseFor(Wire::ErrorCode::WorkerCompileKilled) != DeclineCauseFor(Wire::ErrorCode::WorkerSpawnFailed));
}

TEST_CASE("A worker that answers endpoint-busy is tallied apart from withdrawn slots", "[dispatch][decline]")
{
    // #1667. A granted compile the WORKER refused `endpoint-busy`: it had slots and no memory.
    // Read as "matching workers had withdrawn their slots" it blamed somebody using the machines
    // while one worker refused half its leases -- so it is its own cause and its own tally row.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::EndpointBusy, "200 of 256 MiB held"));
    std::vector<std::string> const args { "-O2" };
    auto const result = Dispatch(fleet, Request(args));

    REQUIRE(result.status == DispatchStatus::Declined);
    REQUIRE(result.decline == DeclineCause::NodeBusy);
    CHECK(result.declinedAt
          == std::optional {
              ExchangeSite { .endpoint = std::string { Worker }, .opcode = std::to_underlying(Wire::Op::Compile) } });

    // The tally key: its own sentence, and never the withdrawn one.
    auto const recorded = RecordingFor(result.status, result.decline);
    CHECK(recorded.outcome == DispatchOutcome::Declined);
    CHECK(recorded.reason == "a node had no room for another request (endpoint-busy)");
    CHECK(recorded.reason != RecordingFor(DispatchStatus::Declined, DeclineCause::Withdrawn).reason);
    // The peer's figures change per refusal, so they stay on the verbose line, not the log column.
    CHECK(SpecificsFor(result).empty());
    CHECK(result.detail.contains("200 of 256 MiB held"));
}

TEST_CASE("An argument no worker runs is refused before a lease is asked for", "[dispatch][decline][denied]")
{
    // The worker refuses these by a row no `--allow-compile-arg` can lift, so asking cost a
    // lease, a round trip and the whole translation unit for an answer the client can read off
    // the same table. The seam's promise is that NOTHING is dialled -- a scripted scheduler
    // that would grant is served, and must never be reached.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::WorkerRejectedArgument, {}));

    std::vector<std::string> const args { "-O2", "-Xclang", "-load", "-fanalyzer" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::DeniedHere);
    CHECK(fleet.Dialled().empty());
    CHECK(fleet.SentTo(std::string { Scheduler }).empty());
    // The FIRST denied argument, named for the log; `-fanalyzer` is merely unlisted, which an
    // operator may extend, so it is not this refusal's business.
    CHECK(result.refusal.contains("-Xclang"));
    CHECK_FALSE(result.refusal.contains("-fanalyzer"));
    CHECK(RecordingFor(result.status, result.decline).outcome == DispatchOutcome::Refused);
    CHECK(SpecificsFor(result) == result.refusal);

    // The control: an argument the table does not deny still asks the fleet, so the refusal
    // above is the table's rather than a dispatch that asks nobody.
    ScriptedFleet asking;
    asking.Serve(std::string { Scheduler }, GrantReply());
    asking.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::WorkerRejectedArgument, {}));
    std::vector<std::string> const unlisted { "-O2", "-fanalyzer" };
    auto const asked = Dispatch(asking, Request(unlisted));
    CHECK(asked.status == DispatchStatus::Declined);
    CHECK_FALSE(asking.Dialled().empty());

    // And the one `-Xclang=` a clang client writes itself is not this refusal either: it is
    // how the macro map reaches `-cc1` on preprocessed input, and the worker admits it.
    ScriptedFleet carried;
    carried.Serve(std::string { Scheduler }, GrantReply());
    carried.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::WorkerRejectedArgument, {}));
    std::vector<std::string> const mapped { "-O2", "-Xclang=-fmacro-prefix-map=/home/ci/src/=" };
    auto const sent = Dispatch(carried, Request(mapped));
    CHECK(sent.status != DispatchStatus::DeniedHere);
    CHECK_FALSE(carried.Dialled().empty());
}

TEST_CASE("The launcher refuses exactly what the worker refuses by row", "[dispatch][denied]")
{
    // One table, read by both ends: every row's spelling, under both introducers where its
    // family has them, is refused by the worker's own predicate -- AND by it with an operator
    // entry naming the argument, which is what makes a row a row rather than an absence.
    for (auto const& row: DeniedArguments)
        for (auto const family: { DriverFamily::Msvc, DriverFamily::Gnu })
        {
            if (!Overlaps(row.families, family))
                continue;
            for (auto const introducer: IntroducersOf(family))
            {
                auto const arg = std::string(1, introducer) + std::string { row.spelling } + "x";
                INFO("argument " << arg);
                REQUIRE(FindDeniedArgument(arg, family) != nullptr);
                auto const& driver = DriverOf(family == DriverFamily::Msvc ? Flavor::Cl : Flavor::Gcc);
                std::vector<std::string> const operatorAllowed { arg };
                CHECK_FALSE(IsAcceptableJobArgument(arg, driver, operatorAllowed));
            }
        }
}

TEST_CASE("Two machines of one build cannot be reported as disagreeing about the wire", "[dispatch][decline]")
{
    // `ProtocolMismatch` says a staggered upgrade that never finished. Two refusals were graded
    // that way that two ends of ONE build produce every day: a flag the worker's allowlist does
    // not carry, and a translation unit larger than the worker's surface takes. An operator told
    // "disagree about the wire" goes looking for an old binary that is not there.
    auto declineFor = [](Wire::ErrorCode workerAnswer, std::string_view message) {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantReply());
        fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(workerAnswer, message));
        std::vector<std::string> const args { "-O2" };
        return Dispatch(fleet, Request(args));
    };

    auto const argument = declineFor(Wire::ErrorCode::WorkerRejectedArgument,
                                     "argument -external:W0 is not on this worker's accepted-flag list");
    REQUIRE(argument.status == DispatchStatus::Declined);
    CHECK(argument.decline == DeclineCause::ArgumentRefused);
    // The peer's words, which name the argument, ride apart from the endpoint-bearing detail.
    CHECK(argument.refusal == "argument -external:W0 is not on this worker's accepted-flag list");

    auto const tooLarge = declineFor(Wire::ErrorCode::PayloadTooLarge, "frame exceeds this surface's ceiling");
    REQUIRE(tooLarge.status == DispatchStatus::Declined);
    CHECK(tooLarge.decline == DeclineCause::TooLarge);
    // A property of the unit under a ceiling every worker of one build shares, so it is not the
    // one-machine row either.
    CHECK(tooLarge.decline != DeclineCause::WorkerRefused);
    CHECK(tooLarge.refusal == "frame exceeds this surface's ceiling");

    // The discrimination: neither is the protocol row, and they are not each other either.
    CHECK(argument.decline != DeclineCause::ProtocolMismatch);
    CHECK(tooLarge.decline != DeclineCause::ProtocolMismatch);
    CHECK(argument.decline != tooLarge.decline);

    // The control: a frame fault still IS a wire disagreement, so the rows above are a
    // classification rather than a table that stopped answering `ProtocolMismatch` at all.
    CHECK(declineFor(Wire::ErrorCode::MalformedFrame, {}).decline == DeclineCause::ProtocolMismatch);
}

TEST_CASE("An exhausted redirect chain declines as no-leader, not as a refusal", "[dispatch][decline][redirect]")
{
    // The case the ticket's own asymmetry got wrong. `NotLeader` carries the
    // leader's ENDPOINT as its message, and `LeaseFromFleet` returns that outcome as
    // it stands once the hops run out -- so this is the one decline whose peer text
    // is unbounded, and it must be classified by its CODE rather than described by
    // its words.
    //
    // Its own cause rather than a share of `NotPermitted`: an election in progress
    // is transient and a misconfigured fleet is permanent, and a rate separates
    // those two only if they are not already summed.
    constexpr std::string_view Other = "other:6675";

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Other));
    fleet.Serve(std::string { Other }, Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Scheduler));

    std::array<std::string, 1> const args { "-c" };
    auto const result = Dispatch(fleet, Request(args));

    REQUIRE(result.status == DispatchStatus::Declined);
    CHECK(result.decline == DeclineCause::NoLeader);

    // The endpoint still reaches an operator, on the verbose line, where variable
    // text belongs. What must never happen is it reaching the TALLY -- which is why
    // the cause is what `RecordingFor` reads and the detail is not.
    CHECK(result.detail.contains(Other));
}

TEST_CASE("The lease is handed back however the job ended", "[dispatch]")
{
    // The client is the party the lease was issued to, and every branch below is a
    // way its job can end. Before there was a verb for this the key stayed marked
    // in-flight for the scheduler's whole lease timeout -- ten minutes -- so
    // recompiling the same translation unit inside that window was refused
    // `already-in-flight` and fell back to a local compile (#212).
    //
    // Asserted per outcome rather than once, because "somebody added a branch and
    // forgot the release" is exactly the regression the shape of `Dispatch` was
    // changed to prevent.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };

    SECTION("after a compile that ran")
    {
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));
        REQUIRE(Dispatch(fleet, Request(args)).Ran());
    }
    SECTION("after the worker refused the job")
    {
        fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::UnknownLease, {}));
        REQUIRE(Dispatch(fleet, Request(args)).status == DispatchStatus::Declined);
    }
    SECTION("after a worker that was not there at all")
    {
        // The case the old comment argued was not worth a verb -- "a client that
        // cannot reach the worker is exactly the client least able to report
        // anything about it". It is holding the token, nothing was compiled, and
        // the key is pinned until it says so.
        REQUIRE(Dispatch(fleet, Request(args)).status == DispatchStatus::Unavailable);
    }
    SECTION("after a result it could not decode")
    {
        fleet.Serve(std::string { Worker }, Wire::EncodeReply(Wire::Status::Ok, Wire::AsBytes("junk")));
        REQUIRE(Dispatch(fleet, Request(args)).status == DispatchStatus::Unavailable);
    }

    auto const frames = FramesTo(fleet, Scheduler);
    REQUIRE(frames.size() == 2);
    CHECK(OpOf(frames[0]) == Wire::Op::Lease);
    REQUIRE(OpOf(frames[1]) == Wire::Op::Release);

    // Naming the token the grant carried, not some other one: a release that names
    // nothing the scheduler issued is refused and resolves no key at all.
    auto const resolved = Wire::DecodeReleasePayload(frames[1].subspan(Wire::RequestHeaderSize));
    REQUIRE(resolved.has_value());
    CHECK(Wire::AsStringView(Unwrap(resolved).leaseToken) == "l1");
    // And the key it was granted on, which is what makes the release resolve THIS
    // client's lease rather than whichever a restarted scheduler reissued the
    // number to.
    CHECK(Wire::AsStringView(Unwrap(resolved).key) == "objkey");
}

TEST_CASE("A lease granted on this client's own machine is handed back and nothing is sent", "[dispatch][own-machine]")
{
    // #1745: an older leader may grant a fleet of one its own worker. The launcher releases the lease and
    // compiles here, rather than preprocess and ship the unit over loopback to itself.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::UnknownLease, {}));
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    std::vector<std::string> asked;
    request.ownMachine = [&asked](std::string_view endpoint, std::span<std::byte const> workerKey) {
        asked.emplace_back(endpoint);
        return std::ranges::equal(workerKey, Testing::TestWorkerPublicKey());
    };

    auto const result = Dispatch(fleet, request);
    CHECK(result.status == DispatchStatus::Declined);
    CHECK(result.decline == DeclineCause::OwnMachine);
    CHECK(result.leaseEndpoint == Scheduler);
    CHECK(asked == std::vector<std::string> { std::string { Worker } });
    CHECK(RecordingFor(result.status, result.decline).reason == "the only worker serving this toolchain is this machine");

    // Leased, released, and the worker never dialled.
    CHECK(FramesTo(fleet, Worker).empty());
    auto const frames = FramesTo(fleet, Scheduler);
    REQUIRE(frames.size() == 2);
    CHECK(OpOf(frames[0]) == Wire::Op::Lease);
    CHECK(OpOf(frames[1]) == Wire::Op::Release);
}

TEST_CASE("A lease granted on another machine is dispatched as before", "[dispatch][own-machine]")
{
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));
    request.ownMachine = [](std::string_view, std::span<std::byte const>) {
        return false;
    };
    CHECK(Dispatch(fleet, request).Ran());
}

TEST_CASE("A scheduler that has gone away by then changes nothing", "[dispatch]")
{
    // The release is best effort and must stay that way: the scheduler restarting
    // or losing leadership during a compile is ordinary, the lease expires on its
    // own, and a dispatch that had already succeeded must not be reported as a
    // failure because of what happened after it.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));
    fleet.ReachableFor(std::string { Scheduler }, 1);

    auto const result = Dispatch(fleet, Request(args));

    REQUIRE(result.Ran());
    CHECK(std::string(reinterpret_cast<char const*>(result.object.data()), result.object.size()) == "OBJECTBYTES");
    CHECK(result.detail.empty());
    // It did try, which is the other half: a silent skip would look the same here.
    REQUIRE(fleet.Dialled().size() == 3);
    CHECK(fleet.Dialled()[2] == Scheduler);
}

TEST_CASE("A malformed grant or result is unavailable, never a silent success", "[dispatch]")
{
    SECTION("grant")
    {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, Wire::EncodeReply(Wire::Status::Ok, Wire::AsBytes("not-a-grant")));
        std::vector<std::string> const args { "-O2" };
        CHECK(Dispatch(fleet, Request(args)).status == DispatchStatus::Unavailable);
    }
    SECTION("result")
    {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantReply());
        fleet.Serve(std::string { Worker }, Wire::EncodeReply(Wire::Status::Ok, Wire::AsBytes("junk")));
        std::vector<std::string> const args { "-O2" };
        CHECK(Dispatch(fleet, Request(args)).status == DispatchStatus::Unavailable);
    }
}

TEST_CASE("A worker's reply may not declare an expansion above the launcher's ceiling", "[dispatch]")
{
    // The other half of issue #241, and the reason the guard is ONE function: this
    // path and the worker's were copies of each other, so a guard added to one would
    // have been half a fix and the two would have had to agree forever after.
    //
    // The launcher dialled a worker the SCHEDULER named, which is not the same as a
    // worker this process trusts with its address space: a rogue or compromised fleet
    // member answers this exchange too, and `Decompress` value-initializes whatever
    // the reply declares.
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());

    constexpr std::uint32_t FourGiB = 0xFFFFFFFFU;
    std::array<std::byte, 16> const payload { std::byte { 0x41 } };
    auto const bomb = Wire::EncodeCodecEnvelope(/*codec=*/1, FourGiB, payload);
    // Correlated honestly, because this case is about the CEILING: a reply that is
    // also crossed is refused for that instead, one check earlier, and the assertion
    // below would be about the wrong guard.
    fleet.Serve(
        std::string { Worker },
        ReplyFrom(ReplyFields { .objectField = bomb, .correlation = HonestCorrelation(request), .err = {}, .exitCode = 0 }));

    auto const result = Dispatch(fleet, request);

    // Unavailable, never Compiled: a reply this process refused to open is not an
    // object, and the launcher answers it the way it answers every dispatch failure --
    // by compiling locally.
    CHECK(result.status == DispatchStatus::Unavailable);
    CHECK(result.object.empty());
    // The reason travels and names the endpoint, because "distribution stopped
    // helping" is otherwise a whole investigation.
    CHECK(result.detail.contains(Worker));
    CHECK(result.detail.contains("declared decompressed size"));
}

TEST_CASE("The launcher's envelope ceiling is a budget the caller can set", "[dispatch]")
{
    // A byte budget beside the two time budgets, bounding the same thing they do:
    // what one exchange may cost this process.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECT"));

    // Default ceiling: an ordinary object comes back.
    CHECK(Dispatch(fleet, Request(args)).status == DispatchStatus::Compiled);

    // A ceiling below this object's size refuses it, so the figure is genuinely the
    // caller's rather than a constant baked into the decoder.
    ScriptedFleet tight;
    tight.Serve(std::string { Scheduler }, GrantReply());
    tight.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECT"));
    DispatchBudgets budgets;
    budgets.maxDecompressedBytes = 2;
    CHECK(Dispatch(tight, Request(args), budgets).status == DispatchStatus::Unavailable);
}

TEST_CASE("The arguments the worker receives are the ones it was given", "[dispatch]")
{
    // Round-tripped through the wire encoding, because an argument containing a
    // space is the case a joined-string encoding would silently split.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2", "-DMSG=hello world", "-std=c++23" };
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));

    REQUIRE(Dispatch(fleet, Request(args)).Ran());

    auto const& toWorker = fleet.SentTo(std::string { Worker });
    auto const header = Wire::DecodeRequestHeader(toWorker);
    REQUIRE(header.has_value());
    auto const payload = std::span<std::byte const> { toWorker }.subspan(Wire::RequestHeaderSize);
    auto const compile = Wire::DecodeCompilePayload(payload);
    REQUIRE(compile.has_value());
    CHECK(DecodeArgs(Unwrap(compile).args) == args);
}

TEST_CASE("The client's whole source spelling reaches the worker", "[dispatch]")
{
    // A compiler records the name of the file it was handed, so an object built from a
    // worker-invented name differs from a locally built one in that name and nothing
    // else -- seven bytes on clang-cl, and none once they agree.
    //
    // **The directory travels too, since #660.** It used to be truncated here, on the
    // reasoning that a worker "has no use for the client's directory and no business
    // learning it" -- already inconsistent with the two fields beside it, which carry
    // exactly that directory and have since #506. What the truncation cost is that
    // clang takes `DW_AT_name` from the input path rather than from the `#line` marker,
    // so a dispatched object recorded the worker's per-job scratch: a directory on no
    // developer's machine, and one that differs between two dispatches of the same
    // translation unit under one cache key.
    //
    // The worker maps its scratch path back to this spelling with a rule. It never
    // opens it -- `CompileJob_test` is where that is asserted, on the paths the worker
    // creates.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    request.sourceName = "../../src/Widget.cpp";
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));

    REQUIRE(Dispatch(fleet, request).Ran());

    auto const& toWorker = fleet.SentTo(std::string { Worker });
    auto const compile =
        Wire::DecodeCompilePayload(std::span<std::byte const> { toWorker }.subspan(Wire::RequestHeaderSize));
    REQUIRE(compile.has_value());
    CHECK(Wire::AsStringView(Unwrap(compile).sourceName) == "../../src/Widget.cpp");
}

TEST_CASE("The worker is told what this compile records as its compilation directory", "[dispatch]")
{
    // The client cannot send a RULE -- its left-hand side would have to be a path on
    // the worker -- so it sends the replacement its own mapping produces and the worker
    // supplies its own left-hand side. Without this field a dispatched object records
    // the worker's directory under the key a locally mapped one uses (#506).
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    request.compileDir = "/home/ci/build";
    request.compileDirReplacement = "./sub";
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));

    REQUIRE(Dispatch(fleet, request).Ran());

    auto const& toWorker = fleet.SentTo(std::string { Worker });
    auto const compile =
        Wire::DecodeCompilePayload(std::span<std::byte const> { toWorker }.subspan(Wire::RequestHeaderSize));
    REQUIRE(compile.has_value());
    CHECK(Wire::AsStringView(Unwrap(compile).compileDir) == "/home/ci/build");
    CHECK(Wire::AsStringView(Unwrap(compile).compileDirReplacement) == "./sub");
}

TEST_CASE("A reply about a compile mapped somewhere else is refused", "[dispatch][correlation]")
{
    // The compilation-directory replacement satisfies the correlation's own rule --
    // the client knows it before sending, and the runner observes it, because it
    // becomes an argument on the line that is spawned -- so two jobs differing only in
    // it are two jobs with different correct objects. Uncovered, a crossed reply here
    // is an object with the wrong `DW_AT_comp_dir` under a correct key, which is #506
    // reappearing underneath its own fix.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    request.compileDir = "/home/ci/build";
    request.compileDirReplacement = ".";

    auto elsewhere = request;
    elsewhere.compileDirReplacement = "./other";
    fleet.Serve(std::string { Worker }, CompileReply(elsewhere, "OBJ"));

    auto const outcome = Dispatch(fleet, request);
    CHECK(outcome.status == DispatchStatus::Mismatched);
}

TEST_CASE("A Windows-spelled source path travels whole too", "[dispatch]")
{
    // Unchanged by this client, separators and drive letter included. What a Windows
    // spelling means for the FILE the worker creates is `SafeSourceName`'s question,
    // and it treats `\\` and `:` as separators for exactly that reason -- but that is a
    // decision made where the string becomes a path, not here, where it is a record of
    // what the build system wrote.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    request.sourceName = R"(D:\checkout\src\Widget.cpp)";
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));

    REQUIRE(Dispatch(fleet, request).Ran());

    auto const& toWorker = fleet.SentTo(std::string { Worker });
    auto const compile =
        Wire::DecodeCompilePayload(std::span<std::byte const> { toWorker }.subspan(Wire::RequestHeaderSize));
    REQUIRE(compile.has_value());
    CHECK(Wire::AsStringView(Unwrap(compile).sourceName) == R"(D:\checkout\src\Widget.cpp)");
}

TEST_CASE("The preprocessed source reaches the worker intact", "[dispatch]")
{
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    request.preprocessed = "int answer() { return 42; }";
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));

    REQUIRE(Dispatch(fleet, request).Ran());

    auto const& toWorker = fleet.SentTo(std::string { Worker });
    auto const compile =
        Wire::DecodeCompilePayload(std::span<std::byte const> { toWorker }.subspan(Wire::RequestHeaderSize));
    REQUIRE(compile.has_value());
    auto const envelope = Wire::DecodeCodecEnvelope(Unwrap(compile).source);
    REQUIRE(envelope.has_value());
    CHECK(Unwrap(envelope).rawLength == request.preprocessed.size());
}

TEST_CASE("A worker that accepts no codec is sent Identity", "[dispatch]")
{
    // The grant relays what the worker can decode. A worker offering nothing must
    // still receive something it can read, or the payload crosses the network only
    // to be refused.
    ScriptedFleet fleet;
    std::vector<std::string> const args { "-O2" };
    fleet.Serve(std::string { Scheduler }, GrantReply(/*codecs=*/ {}));
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));

    REQUIRE(Dispatch(fleet, Request(args)).Ran());

    auto const& toWorker = fleet.SentTo(std::string { Worker });
    auto const compile =
        Wire::DecodeCompilePayload(std::span<std::byte const> { toWorker }.subspan(Wire::RequestHeaderSize));
    REQUIRE(compile.has_value());
    auto const envelope = Wire::DecodeCodecEnvelope(Unwrap(compile).source);
    REQUIRE(envelope.has_value());
    CHECK(Unwrap(envelope).codec == Wire::IdentityCodec);
}

TEST_CASE("DecodeArgs refuses a truncated list rather than returning a prefix", "[dispatch]")
{
    // A partial argument list is a DIFFERENT compile from the one that was
    // authorized -- running it would produce an object nobody asked for.
    std::vector<std::byte> field(4, std::byte { 0 });
    field[3] = std::byte { 8 }; // declares an 8-byte argument that is not there
    CHECK(DecodeArgs(field).empty());
}

TEST_CASE("DecodeArgs round-trips an empty list and an empty argument", "[dispatch]")
{
    CHECK(DecodeArgs({}).empty());

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    std::vector<std::string> const args { "", "-O2" };
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));
    REQUIRE(Dispatch(fleet, Request(args)).Ran());

    auto const& toWorker = fleet.SentTo(std::string { Worker });
    auto const compile =
        Wire::DecodeCompilePayload(std::span<std::byte const> { toWorker }.subspan(Wire::RequestHeaderSize));
    REQUIRE(compile.has_value());
    CHECK(DecodeArgs(Unwrap(compile).args) == args);
}

TEST_CASE("A lease refused with NotLeader is retried against the leader it names", "[dispatch][redirect]")
{
    // Issue #237. `SchedulerService` already answers a non-leader with the leader's
    // endpoint, and this client threw it away: `NotLeader` fell into the same branch
    // as `NoWorker` and `NoCapacity`, so one election took every launcher out of
    // distribution until somebody re-pointed them by hand.
    //
    // TWO schedulers, because a fixture with one cannot fail. If the first endpoint
    // contacted is already the leader, a build that follows no redirect at all still
    // passes -- so what this pins is that the SECOND scheduler is reached, and that
    // the client goes where it was sent rather than guessing at an endpoint.
    constexpr std::string_view Leader = "leader:6675";

    std::array<std::string, 1> const args { "-c" };

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Leader));
    fleet.Serve(std::string { Leader }, GrantReply());
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));

    auto const result = Dispatch(fleet, Request(args));

    REQUIRE(result.status == DispatchStatus::Compiled);
    CHECK(Wire::AsStringView(result.object) == "OBJECTBYTES");

    // The order is the assertion: the demoted scheduler first, then the one it
    // named, then the worker that one granted.
    REQUIRE(fleet.Dialled().size() >= 3);
    CHECK(fleet.Dialled()[0] == Scheduler);
    CHECK(fleet.Dialled()[1] == Leader);
    CHECK(fleet.Dialled()[2] == Worker);

    // And the lease is resolved against the scheduler that ISSUED it. Releasing to
    // the configured endpoint would leave the key marked in flight on the machine
    // that actually holds it for the whole lease timeout -- the rulebook's "a resolve
    // answers on liveness" reached from the client's side.
    auto const toLeader = FramesTo(fleet, Leader);
    REQUIRE(toLeader.size() == 2);
    CHECK(OpOf(toLeader[0]) == Wire::Op::Lease);
    CHECK(OpOf(toLeader[1]) == Wire::Op::Release);

    // Nothing beyond the refusal is sent to the demoted one.
    auto const toDemoted = FramesTo(fleet, Scheduler);
    REQUIRE(toDemoted.size() == 1);
    CHECK(OpOf(toDemoted[0]) == Wire::Op::Lease);
}

namespace
{

using Testing::MintsForItsAudience;

/// Answers each exchange with the next of `answers`, whoever it is dialled at.
///
/// Scripted per EXCHANGE rather than per endpoint, which `ScriptedFleet` cannot do: on one merged
/// surface the lease, the compile and the release reach one address and are answered differently.
/// The subject here is which exchange a refusal is filed under, not the framing.
class AnswersInTurn final: public IEndpointExchange
{
  public:
    CacheOutcome Exchange(std::string_view hostPort,
                          std::vector<std::byte> /*frame*/,
                          Credential const& credential,
                          ExchangeBudget /*budget*/) override
    {
        dialled.emplace_back(hostPort);
        presented.push_back(credential.Configured());
        REQUIRE(dialled.size() <= answers.size());
        return answers[dialled.size() - 1];
    }

    std::vector<CacheOutcome> answers; ///< One per exchange, in order.
    std::vector<std::string> dialled;  ///< Where each exchange went.
    std::vector<bool> presented;       ///< Whether each exchange presented a credential.
};

/// @param value What the exchange served.
/// @return A hit serving @p value.
[[nodiscard]] CacheOutcome ServedWith(std::vector<std::byte> value = {})
{
    auto outcome = CacheOutcome {};
    outcome.kind = CacheOutcomeKind::Hit;
    outcome.value = std::move(value);
    return outcome;
}

/// @param code Why the exchange was refused.
/// @return A refusal with @p code.
[[nodiscard]] CacheOutcome RefusedWith(Wire::ErrorCode code)
{
    auto outcome = CacheOutcome {};
    outcome.kind = CacheOutcomeKind::Rejected;
    outcome.code = code;
    return outcome;
}

/// @param reply A command's reply.
/// @return The replies a connection presenting a credential reads: AUTH's `Ok`, then @p reply.
[[nodiscard]] std::vector<std::byte> BehindAuth(std::vector<std::byte> const& reply)
{
    auto replies = Wire::EncodeReply(Wire::Status::Ok, {});
    replies.insert(replies.end(), reply.begin(), reply.end());
    return replies;
}

} // namespace

TEST_CASE("Every exchange of a redirected dispatch presents a ticket naming the endpoint it dialled",
          "[dispatch][redirect][ticket]")
{
    // The decorator asks per DIAL, so a redirect, the worker a grant names and the release at the
    // scheduler that issued the lease each get a ticket for exactly where the frame went. By
    // construction today; pinned against a refactor that follows a redirect below the decorator or
    // hands `Dispatch` the raw exchange -- and against a dial hint rewriting the address under it.
    constexpr std::string_view Leader = "leader:6675";
    std::array<std::string, 1> const args { "-c" };

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, BehindAuth(Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Leader)));
    fleet.Serve(std::string { Leader }, BehindAuth(GrantReply()));
    fleet.Serve(std::string { Worker }, BehindAuth(CompileReply(Request(args), "OBJECTBYTES")));

    MintsForItsAudience node;
    TicketCredentials tickets {
        node, std::string { "127.0.0.1:6674" },         Credential {}, std::string {}, ExchangeBudget {},
        {},   std::string { RefusedCompileRunsLocally }
    };
    CredentialedExchange credentialed { fleet, tickets };

    auto const result = Dispatch(credentialed, Request(args));
    REQUIRE(result.status == DispatchStatus::Compiled);

    // The demoted scheduler, the leader it named, the worker that leader granted, and the release
    // at the leader -- and a ticket minted for each, in the same order.
    auto const expected = std::vector<std::string> {
        std::string { Scheduler }, std::string { Leader }, std::string { Worker }, std::string { Leader }
    };
    CHECK(fleet.Dialled() == expected);
    CHECK(node.audiences == expected);

    // What each endpoint was SHOWN: every AUTH it received carries a ticket naming it.
    for (auto const endpoint: { Scheduler, Leader, Worker })
    {
        INFO(endpoint);
        auto auths = std::size_t { 0 };
        for (auto const frame: FramesTo(fleet, endpoint))
        {
            if (OpOf(frame) != std::optional { Wire::Op::Auth })
                continue;
            ++auths;
            auto const auth = Wire::DecodeAuthPayload(frame.subspan(Wire::RequestHeaderSize));
            REQUIRE(auth.has_value());
            CHECK(Unwrap(auth).kind == Wire::AuthKind::MachineTicket);
            CHECK(Wire::AsStringView(Unwrap(auth).secret) == Testing::TicketFor(endpoint));
        }
        CHECK(std::cmp_equal(auths, std::ranges::count(expected, std::string { endpoint })));
    }
}

TEST_CASE("A compile refused despite a valid ticket is not explained by the release's failed mint",
          "[dispatch][ticket][stats]")
{
    // A refused compile is always followed by the RELEASE, through the same decorator. When the
    // compile presented a VALID ticket and was refused anyway, and the release's mint then failed,
    // the decline is the compile's -- its own words -- and never "no machine ticket". Run with the
    // worker at an address of its own, and on one merged surface where the scheduler is the worker,
    // so the endpoint alone cannot tell the compile from the release.
    struct Row
    {
        char const* what;
        std::string_view worker;
    };
    for (auto const& row: std::to_array<Row>(
             { { .what = "a worker of its own", .worker = Worker }, { .what = "one merged surface", .worker = Scheduler } }))
    {
        INFO(row.what);
        std::array<std::string, 1> const args { "-c" };
        auto const grant = Wire::EncodeLeaseGrant(Wire::LeaseGrant { .endpoint = row.worker,
                                                                     .leaseToken = "l1",
                                                                     .workerCodecs = {},
                                                                     .lifetime = {},
                                                                     .dialHint = {},
                                                                     .workerKey = Testing::TestWorkerPublicKey() });

        AnswersInTurn fleet;
        fleet.answers = { ServedWith(grant),
                          RefusedWith(Wire::ErrorCode::NotAMember),
                          RefusedWith(Wire::ErrorCode::NotAMember) };

        // The lease's and the compile's mints succeed; the release's does not.
        MintsForItsAudience node;
        node.unreachableAfter = 2;
        TicketCredentials tickets {
            node, std::string { "127.0.0.1:6674" },         Credential {}, std::string {}, ExchangeBudget {},
            {},   std::string { RefusedCompileRunsLocally }
        };
        CredentialedExchange credentialed { fleet, tickets };

        auto const result = Dispatch(credentialed, Request(args));
        REQUIRE(result.status == DispatchStatus::Declined);
        REQUIRE(result.decline == DeclineCause::NotPermitted);
        // Lease, compile, release -- the compile WITH a ticket, the release without one.
        REQUIRE(fleet.dialled
                == std::vector<std::string> {
                    std::string { Scheduler }, std::string { row.worker }, std::string { Scheduler } });
        CHECK(fleet.presented == std::vector<bool> { true, true, false });
        CHECK(result.declinedAt
              == std::optional { ExchangeSite { .endpoint = std::string { row.worker },
                                                .opcode = std::to_underlying(Wire::Op::Compile) } });

        auto const recorded = RecordedReason(result, credentialed.Refusals());
        CHECK(recorded.reason == RecordingFor(result.status, result.decline).reason);
        CHECK(recorded.reason != ReasonFor(MintFailure::Unreachable));
    }
}

TEST_CASE("A compile refused because its own mint failed is explained by that mint", "[dispatch][ticket][stats]")
{
    // The control for the case above: the same dispatch, with the COMPILE's mint failing and the
    // release served, is the refusal a missing ticket explains.
    std::array<std::string, 1> const args { "-c" };
    auto const grant = Wire::EncodeLeaseGrant(Wire::LeaseGrant { .endpoint = Worker,
                                                                 .leaseToken = "l1",
                                                                 .workerCodecs = {},
                                                                 .lifetime = {},
                                                                 .dialHint = {},
                                                                 .workerKey = Testing::TestWorkerPublicKey() });
    AnswersInTurn fleet;
    fleet.answers = { ServedWith(grant), RefusedWith(Wire::ErrorCode::NotAMember), ServedWith() };

    MintsForItsAudience node;
    node.unreachableAfter = 1;
    TicketCredentials tickets {
        node, std::string { "127.0.0.1:6674" },         Credential {}, std::string {}, ExchangeBudget {},
        {},   std::string { RefusedCompileRunsLocally }
    };
    CredentialedExchange credentialed { fleet, tickets };

    auto const result = Dispatch(credentialed, Request(args));
    REQUIRE(result.status == DispatchStatus::Declined);
    CHECK(fleet.presented == std::vector<bool> { true, false, false });
    CHECK(RecordedReason(result, credentialed.Refusals()).reason == ReasonFor(MintFailure::Unreachable));
}

TEST_CASE("A NotLeader naming no address is a refusal, not somewhere to dial", "[dispatch][redirect]")
{
    // An election in progress. `SchedulerService` answers `NotLeader` with nothing
    // when it knows of no leader -- but "nothing" does not reach the wire as an empty
    // string: the error table substitutes its default sentence, so this arrives
    // looking exactly like a redirect until somebody tries to split it.
    //
    // A client that dialled the message would report a scheduler endpoint no operator
    // ever typed, which is the failure `ClusterAdminCli`'s comment records. Here it
    // must decline and compile locally, having dialled nobody else.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler },
                Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, "the cluster has no leader right now"));

    std::array<std::string, 1> const args { "-c" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::Declined);
    // Exactly one dial: the configured scheduler, and nothing invented from prose.
    CHECK(fleet.Dialled() == std::vector<std::string> { std::string { Scheduler } });
}

TEST_CASE("Two schedulers naming each other stop at the redirect ceiling", "[dispatch][redirect]")
{
    // A partition healing, or a stale `_knownLeader` on both sides: each node is
    // certain the other leads. The chain is not this client's to trust, so it is
    // bounded -- without a ceiling a build would spend one connect per translation
    // unit per hop discovering that nobody leads.
    //
    // The ceiling is what makes this an ordinary local compile, which is what every
    // other lease refusal already means. Asserted as a COUNT rather than "it
    // returned", because a fix that stopped after one hop and a fix that never
    // followed one at all both return `Declined`.
    constexpr std::string_view Other = "other:6675";

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Other));
    fleet.Serve(std::string { Other }, Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Scheduler));

    std::array<std::string, 1> const args { "-c" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::Declined);
    // Three asks: the configured one, then two redirects, then the ceiling. It must
    // both follow more than one hop and stop.
    CHECK(fleet.Dialled().size() == 3);
    CHECK(fleet.Dialled()[0] == Scheduler);
    CHECK(fleet.Dialled()[1] == Other);
    CHECK(fleet.Dialled()[2] == Scheduler);

    // Nothing was leased, so nothing is released: a RELEASE here would resolve a
    // token no scheduler ever issued.
    for (auto const& endpoint: { Scheduler, Other })
        for (auto const& frame: FramesTo(fleet, endpoint))
            CHECK(OpOf(frame) == Wire::Op::Lease);
}

TEST_CASE("A reply belonging to another compile is refused, never served", "[dispatch][correlation]")
{
    // #280, written the way the ticket asks for: two jobs, their replies swapped.
    //
    // A crossed reply accepted here is the worst failure this project has -- a WRONG
    // OBJECT UNDER A CORRECT KEY. It is silent (the build succeeds), it is durable
    // (the client stores it), and it is shared (every other machine that fetches that
    // key gets it). Nothing else covers it: the key covers the inputs, the fingerprint
    // the toolchain and the lease the authorization, and all three are upstream of the
    // reply. So the refusal is a refusal, never a best-effort match and never a
    // fallback to using the object anyway.
    std::vector<std::string> const argsA { "-O2" };
    std::vector<std::string> const argsB { "-O0", "-g" };

    auto requestA = Request(argsA);
    requestA.sourceName = "a.cpp";
    requestA.preprocessed = "int a() { return 1; }";

    auto requestB = Request(argsB);
    requestB.sourceName = "b.cpp";
    requestB.preprocessed = "int b() { return 2; }";

    SECTION("uncrossed, each is served its own object")
    {
        // The control, and it is not decoration: without it a client that refused
        // EVERY reply would pass every assertion below while distributing nothing.
        ScriptedFleet toA;
        toA.Serve(std::string { Scheduler }, GrantReply());
        toA.Serve(std::string { Worker }, CompileReply(requestA, "OBJECT-A"));
        auto const servedA = Dispatch(toA, requestA);
        REQUIRE(servedA.Ran());
        CHECK(std::string(reinterpret_cast<char const*>(servedA.object.data()), servedA.object.size()) == "OBJECT-A");

        ScriptedFleet toB;
        toB.Serve(std::string { Scheduler }, GrantReply());
        toB.Serve(std::string { Worker }, CompileReply(requestB, "OBJECT-B"));
        auto const servedB = Dispatch(toB, requestB);
        REQUIRE(servedB.Ran());
        CHECK(std::string(reinterpret_cast<char const*>(servedB.object.data()), servedB.object.size()) == "OBJECT-B");
    }

    SECTION("crossed, both are refused and neither object is returned")
    {
        // Both directions, because a check that compared against one side's digest
        // rather than against the job in hand would pass one of them.
        ScriptedFleet crossedToA;
        crossedToA.Serve(std::string { Scheduler }, GrantReply());
        crossedToA.Serve(std::string { Worker }, CompileReply(requestB, "OBJECT-B"));
        auto const answeredA = Dispatch(crossedToA, requestA);

        CHECK(answeredA.status == DispatchStatus::Mismatched);
        CHECK_FALSE(answeredA.Ran());
        // The object is not merely unused -- it never leaves this function, so no
        // caller can reach for it in a later refactor.
        CHECK(answeredA.object.empty());
        // Named, so an operator can find the machine rather than being told that
        // "distribution stopped working".
        CHECK(answeredA.detail.contains(Worker));

        // And the lease is still handed back, so a refusal does not pin the key for
        // the scheduler's whole lease timeout (#212). This is the newest branch out
        // of the compile and therefore the one most likely to have forgotten.
        REQUIRE(crossedToA.Dialled().size() == 3);
        CHECK(crossedToA.Dialled()[2] == Scheduler);

        ScriptedFleet crossedToB;
        crossedToB.Serve(std::string { Scheduler }, GrantReply());
        crossedToB.Serve(std::string { Worker }, CompileReply(requestA, "OBJECT-A"));
        auto const answeredB = Dispatch(crossedToB, requestB);

        CHECK(answeredB.status == DispatchStatus::Mismatched);
        CHECK(answeredB.object.empty());
    }
}

TEST_CASE("A crossed reply is refused whichever part of the job differs", "[dispatch][correlation]")
{
    // The digest's coverage, one mutation per case. A correlation folding only the
    // source text would accept three of these four, and each of them really is a
    // different compile with a different correct object:
    //
    //  * the FINGERPRINT, because two jobs identical in text, flags and name but
    //    built for different toolchains have different correct objects, and crossing
    //    them is invisible in every other field;
    //  * the ARGUMENTS, for the obvious reason;
    //  * the SOURCE TEXT, likewise;
    //  * the SOURCE NAME, because a compiler records the name of the file it was
    //    handed -- the COFF/ELF `.file` symbol -- so two otherwise identical jobs
    //    differ in the object by those bytes.
    //
    // A table rather than four near-identical cases, so the fifth field is one row.
    struct Mutation
    {
        std::string_view what;                 ///< What this row changes.
        void (*apply)(DispatchRequest& other); ///< How it differs from the job asked for.
    };

    static constexpr std::array<Mutation, 4> mutations { {
        { .what = "fingerprint", .apply = [](DispatchRequest& other) { other.fingerprint = "clang-19-def"; } },
        { .what = "source text", .apply = [](DispatchRequest& other) { other.preprocessed = "int other() { return 9; }"; } },
        { .what = "source name", .apply = [](DispatchRequest& other) { other.sourceName = "other.cpp"; } },
        // The arguments are the one field a lambda cannot rewrite in place, because
        // the request only borrows them -- so the row names the difference and the
        // loop below owns the storage.
        { .what = "arguments", .apply = nullptr },
    } };

    std::vector<std::string> const args { "-O2" };
    std::vector<std::string> const otherArgs { "-O2", "-DNDEBUG" };
    auto const request = Request(args);

    for (auto const& mutation: mutations)
    {
        INFO("differing in " << mutation.what);

        auto other = Request(args);
        if (mutation.apply != nullptr)
            mutation.apply(other);
        else
            other.args = otherArgs;

        // The reply is honest ABOUT ANOTHER JOB -- which is exactly what a crossed
        // reply is, and why this is not the same as a corrupted field.
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantReply());
        fleet.Serve(std::string { Worker }, CompileReply(other, "FOREIGN"));

        auto const result = Dispatch(fleet, request);
        CHECK(result.status == DispatchStatus::Mismatched);
        CHECK(result.object.empty());
    }
}

TEST_CASE("A reply carrying no correlation at all is refused", "[dispatch][correlation]")
{
    // A worker that fills nothing in is not a worker that agrees. The empty field is
    // the shape a peer built before this existed would send, and the shape a
    // half-implemented one would send, and neither may be waved through: "absent"
    // must fail the same way "wrong" does, or the check is optional in practice.
    //
    // The message says so by shape rather than by quoting the peer -- a reply this
    // client has just refused is not a source of text to print at an operator.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());

    auto const enveloped = Wire::EncodeCodecEnvelope(Wire::IdentityCodec, 3, Wire::AsBytes("OBJ"));
    fleet.Serve(std::string { Worker },
                ReplyFrom(ReplyFields { .objectField = enveloped, .correlation = {}, .err = {}, .exitCode = 0 }));

    std::vector<std::string> const args { "-O2" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::Mismatched);
    CHECK(result.object.empty());
    CHECK(result.detail.contains("none"));
}

TEST_CASE("A correlation that is not a digest is described rather than quoted", "[dispatch][correlation]")
{
    // Text a peer sent is text. A worker that has just proved it is misbehaving is
    // the last thing whose bytes belong on an operator's terminal, so a field that
    // is not `KeyDigest::HexLength` lowercase hex characters is named by its shape.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());

    constexpr std::string_view Hostile = "\x1b]0;pwned\x07";
    auto const enveloped = Wire::EncodeCodecEnvelope(Wire::IdentityCodec, 3, Wire::AsBytes("OBJ"));
    fleet.Serve(std::string { Worker },
                ReplyFrom(ReplyFields { .objectField = enveloped, .correlation = Hostile, .err = {}, .exitCode = 0 }));

    std::vector<std::string> const args { "-O2" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::Mismatched);
    CHECK(result.detail.contains("not a correlation"));
    CHECK_FALSE(result.detail.contains(Hostile));
}

TEST_CASE("A crossed reply is refused before its object is expanded", "[dispatch][correlation]")
{
    // Ordering, and it is not tidiness: the correlation is a string comparison and
    // opening an envelope is an allocation the peer's own declared length decides.
    // A client that decoded first would let a reply it is about to refuse cost it
    // that allocation -- so the bomb from the ceiling case, in a reply that is ALSO
    // crossed, must come back `Mismatched` rather than as a decode failure.
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());

    constexpr std::uint32_t FourGiB = 0xFFFFFFFFU;
    std::array<std::byte, 16> const payload { std::byte { 0x41 } };
    auto const bomb = Wire::EncodeCodecEnvelope(/*codec=*/1, FourGiB, payload);
    fleet.Serve(std::string { Worker },
                ReplyFrom(ReplyFields { .objectField = bomb, .correlation = {}, .err = {}, .exitCode = 0 }));

    std::vector<std::string> const args { "-O2" };
    auto const result = Dispatch(fleet, Request(args));

    CHECK(result.status == DispatchStatus::Mismatched);
    CHECK_FALSE(result.detail.contains("declared decompressed size"));
}

TEST_CASE("The client waits for as long as the GRANT says, not for as long as it was configured",
          "[launcher][dispatch][lease]")
{
    // **The client is the third reader of the fleet's agreed lease lifetime, and the
    // one an operator actually watches.** The scheduler reclaims the key at the granted
    // bound and the worker stops serving at it; a client still counting down its own
    // compile-time constant abandons the compile while both other machines consider the
    // job live -- and then compiles locally, which is exactly the waste distribution
    // exists to remove (#522).
    //
    // Asserted on the budget the compile EXCHANGE ran under rather than on an outcome,
    // because an outcome is the same either way until the wait is long enough to matter:
    // a case that merely dispatched successfully would pass against a client that
    // ignored the grant entirely.
    std::vector<std::string> const args { "-O2" };

    SECTION("a grant naming a lifetime is what bounds the compile leg")
    {
        constexpr auto granted = std::chrono::milliseconds { 2'400'000 };
        static_assert(granted != DefaultDispatchTotal,
                      "the assertion below is only meaningful while the granted value differs from the default");

        // A clock that moves only when a case says so, and it is what makes this
        // section a CONTROL for the one below rather than a case with a tolerance.
        // Under the real clock `spent` is however many microseconds the scripted
        // exchange happened to take, which rounds to zero on a quiet machine and to
        // one millisecond on a loaded one -- an exact assertion that is a flake and a
        // tolerant one that cannot see #1122's whole round trip.
        core::platform::ManualClock clock;
        ScriptedFleet fleet;
        fleet.UseClock(clock);
        fleet.Serve(std::string { Scheduler }, GrantReply({}, granted));
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));

        auto const result = Dispatch(fleet, Request(args), {}, {}, {}, &clock);
        REQUIRE(result.Ran());

        // The compile leg is the LAST exchange to the worker; the control legs go to the
        // scheduler. Read positionally against `Dialled()` so a reordering cannot make
        // this assert about the wrong exchange.
        auto const dialled = fleet.Dialled();
        auto const budgets = fleet.Budgets();
        REQUIRE(dialled.size() == budgets.size());
        auto const compileLeg = std::ranges::find(dialled, std::string { Worker });
        REQUIRE(compileLeg != dialled.end());
        CHECK(budgets.at(static_cast<std::size_t>(compileLeg - dialled.begin())).total == granted);
    }

    SECTION("what bounds the compile leg is what is LEFT of the grant, not its whole lifetime")
    {
        // **#1122.** The lifetime runs end to end from the scheduler's MINT, and this
        // budget starts when the compile leg starts -- after the `LEASE` round trip has
        // already happened. Taking the whole lifetime restarted the countdown, so the
        // client waited past its own grant by roughly that round trip.
        //
        // It never produced a wrong OBJECT, because the worker refuses an outrun job
        // with `LeaseExpired` first. That is the point rather than a reason to leave it:
        // the client's bound was right only because the other end was stricter, and this
        // case is what makes it right on its own terms.
        constexpr auto granted = std::chrono::milliseconds { 2'400'000 };
        // Ninety seconds is absurd for a `LEASE` exchange and that is deliberate: the
        // defect's size IS the round trip, so a fixture whose two instants coincide
        // passes under it. It has to be visible to be an assertion at all -- the
        // acceptance clause on #1122 says exactly this.
        constexpr auto roundTrip = std::chrono::milliseconds { 90'000 };
        static_assert(roundTrip > std::chrono::milliseconds::zero(),
                      "a round trip of zero makes this case agree with the defect it exists to catch");
        static_assert(granted > roundTrip, "the exhausted-grant floor is the section below, not this one");

        core::platform::ManualClock clock;
        ScriptedFleet fleet;
        fleet.UseClock(clock);
        fleet.CostsTime(std::string { Scheduler }, roundTrip);
        fleet.Serve(std::string { Scheduler }, GrantReply({}, granted));
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));

        auto const result = Dispatch(fleet, Request(args), {}, {}, {}, &clock);
        REQUIRE(result.Ran());

        auto const dialled = fleet.Dialled();
        auto const budgets = fleet.Budgets();
        REQUIRE(dialled.size() == budgets.size());
        auto const compileLeg = std::ranges::find(dialled, std::string { Worker });
        REQUIRE(compileLeg != dialled.end());
        CHECK(budgets.at(static_cast<std::size_t>(compileLeg - dialled.begin())).total == granted - roundTrip);
    }

    SECTION("a round trip that outruns the grant leaves a bound, never an unbounded leg")
    {
        // The degenerate arm, and it is written down because the obvious arithmetic
        // gets it exactly backwards. `ExchangeBudget::BoundsTotal` reads a non-positive
        // total as *unbounded*, so clamping an exhausted grant at zero would answer
        // "there is nothing left of your lease" by removing the ceiling altogether --
        // the same inversion that comment already records once.
        constexpr auto granted = std::chrono::milliseconds { 5'000 };
        constexpr auto roundTrip = std::chrono::milliseconds { 30'000 };
        static_assert(roundTrip > granted, "this section is only about the case where nothing is left");

        core::platform::ManualClock clock;
        ScriptedFleet fleet;
        fleet.UseClock(clock);
        fleet.CostsTime(std::string { Scheduler }, roundTrip);
        fleet.Serve(std::string { Scheduler }, GrantReply({}, granted));
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));

        auto const result = Dispatch(fleet, Request(args), {}, {}, {}, &clock);
        REQUIRE(result.Ran());

        auto const dialled = fleet.Dialled();
        auto const budgets = fleet.Budgets();
        auto const compileLeg = std::ranges::find(dialled, std::string { Worker });
        REQUIRE(compileLeg != dialled.end());
        auto const compileBudget = budgets.at(static_cast<std::size_t>(compileLeg - dialled.begin()));
        // Both halves, because they are what distinguishes the three ways this could
        // have been written: the ceiling is still ARMED, and it is the smallest one
        // expressible rather than the configured fallback.
        CHECK(compileBudget.BoundsTotal());
        CHECK(compileBudget.total == std::chrono::milliseconds { 1 });
    }

    SECTION("a grant naming none leaves this process's own value standing")
    {
        // Not a fallback anybody should reach -- no version-6 peer sends a zero -- but
        // the alternative is a zero budget, which fails every compile instantly. The
        // control also states what `PACE_DISPATCH_TIMEOUT` still does: it bounds
        // the legs that hold no grant, and nothing else.
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantReply());
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));

        auto const result = Dispatch(fleet, Request(args));
        REQUIRE(result.Ran());

        auto const dialled = fleet.Dialled();
        auto const budgets = fleet.Budgets();
        auto const compileLeg = std::ranges::find(dialled, std::string { Worker });
        REQUIRE(compileLeg != dialled.end());
        CHECK(budgets.at(static_cast<std::size_t>(compileLeg - dialled.begin())).total == DefaultDispatchTotal);
    }
}

TEST_CASE("A lease names the workers this client could not reach, and a dead one is reported", "[dispatch][exclusion]")
{
    std::vector<std::string> const args { "-O2" };
    std::vector<std::string> const excluded { "gone.corp:6676" };
    auto request = Request(args);
    request.excludedWorkers = excluded;

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    // `Worker` is never served: the compile leg is Unreached.
    auto const result = Dispatch(fleet, request);

    auto const frames = FramesTo(fleet, Scheduler);
    REQUIRE_FALSE(frames.empty());
    auto const lease = Wire::DecodeLeasePayload(frames.front().subspan(Wire::RequestHeaderSize));
    REQUIRE(lease.has_value());
    REQUIRE(Unwrap(lease).excluded.size() == 1);
    CHECK(Wire::AsStringView(Unwrap(lease).excluded[0]) == "gone.corp:6676");

    CHECK(result.status == DispatchStatus::Unavailable);
    CHECK(result.unreachedWorker == Worker);
}

TEST_CASE("A worker that was reached and then lost is not reported unreachable", "[dispatch][exclusion]")
{
    std::vector<std::string> const args { "-O2" };
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.FailsWith(std::string { Worker }, TransportFailure::PeerLost);
    CHECK(Dispatch(fleet, Request(args)).unreachedWorker.empty());
}

TEST_CASE("Only a compile leg that reached nothing reports its worker unreachable", "[dispatch][exclusion]")
{
    // One row per way a dispatch can end, each driven through `Dispatch` itself. The
    // verdict is `TransportFailureTable`'s; what this pins is that the compile leg asks
    // it, and that every outcome which never reached the compile leg reports nobody.
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);

    struct Row
    {
        std::string_view outcome;                    ///< What the row is, for the failure message.
        std::function<void(ScriptedFleet&)> arrange; ///< How the fleet produces it.
        bool reportsWorker;                          ///< Whether `Worker` comes back unreachable.
    };
    auto const granted = [](ScriptedFleet& fleet) {
        fleet.Serve(std::string { Scheduler }, GrantReply());
    };
    auto const compileFails = [&](TransportFailure failure) {
        return [&granted, failure](ScriptedFleet& fleet) {
            granted(fleet);
            fleet.FailsWith(std::string { Worker }, failure);
        };
    };
    auto const rows = std::to_array<Row>({
        { .outcome = "compiled",
          .arrange =
              [&](ScriptedFleet& fleet) {
                  granted(fleet);
                  fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));
              },
          .reportsWorker = false },
        { .outcome = "compiled, and the compiler failed",
          .arrange =
              [&](ScriptedFleet& fleet) {
                  granted(fleet);
                  fleet.Serve(std::string { Worker }, CompileReply(request, "", 1, "error: no"));
              },
          .reportsWorker = false },
        { .outcome = "the worker refused the job",
          .arrange =
              [&](ScriptedFleet& fleet) {
                  granted(fleet);
                  fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::UnknownLease, {}));
              },
          .reportsWorker = false },
        { .outcome = "the scheduler refused the lease",
          .arrange =
              [](ScriptedFleet& fleet) {
                  fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NoWorker, {}));
              },
          .reportsWorker = false },
        { .outcome = "the scheduler was unreached", .arrange = [](ScriptedFleet&) {}, .reportsWorker = false },
        { .outcome = "the worker was unreached", .arrange = granted, .reportsWorker = true },
        { .outcome = "the worker was lost", .arrange = compileFails(TransportFailure::PeerLost), .reportsWorker = false },
        { .outcome = "the worker outran the budget",
          .arrange = compileFails(TransportFailure::Expired),
          .reportsWorker = false },
        { .outcome = "the worker went silent", .arrange = compileFails(TransportFailure::Silent), .reportsWorker = false },
    });

    for (auto const& row: rows)
    {
        INFO(row.outcome);
        ScriptedFleet fleet;
        row.arrange(fleet);
        auto const result = Dispatch(fleet, request);
        CHECK(result.unreachedWorker == (row.reportsWorker ? Worker : std::string_view {}));
    }
}

TEST_CASE("A lease names at most as many exclusions as the wire carries, the newest ones", "[dispatch][exclusion]")
{
    // The memo keeps exactly `MaxLeaseExclusions`, so this is a caller handing more than
    // the memo would -- and the ones that travel are the FIRST, which is the newest.
    std::vector<std::string> excluded;
    for (auto const n: std::views::iota(std::size_t { 0 }, Wire::MaxLeaseExclusions + 1))
        excluded.push_back(std::format("gone-{}.corp:6676", n));
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    request.excludedWorkers = excluded;

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NoWorker, {}));
    (void) Dispatch(fleet, request);

    auto const frames = FramesTo(fleet, Scheduler);
    REQUIRE(frames.size() == 1);
    auto const lease = Wire::DecodeLeasePayload(frames.front().subspan(Wire::RequestHeaderSize));
    REQUIRE(lease.has_value());
    std::vector<std::string> sent;
    for (auto const entry: Unwrap(lease).excluded)
        sent.emplace_back(Wire::AsStringView(entry));
    auto const newest = std::span { excluded }.first(Wire::MaxLeaseExclusions);
    CHECK(sent == std::vector<std::string> { newest.begin(), newest.end() });
}

TEST_CASE("A redirected lease carries the same exclusions to the leader", "[dispatch][exclusion][redirect]")
{
    // A redirect changes WHO decides, not which workers this client could not reach: a
    // leader asked without the list would grant the very machine the first ask excluded.
    constexpr std::string_view Leader = "leader:6675";
    std::vector<std::string> const args { "-O2" };
    std::vector<std::string> const excluded { "gone.corp:6676", "lost.corp:6676" };
    auto request = Request(args);
    request.excludedWorkers = excluded;

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NotLeader, Leader));
    fleet.Serve(std::string { Leader }, Wire::EncodeErrorReply(Wire::ErrorCode::NoWorker, {}));
    (void) Dispatch(fleet, request);

    for (auto const endpoint: { Scheduler, Leader })
    {
        INFO(endpoint);
        auto const frames = FramesTo(fleet, endpoint);
        REQUIRE(frames.size() == 1);
        auto const lease = Wire::DecodeLeasePayload(frames.front().subspan(Wire::RequestHeaderSize));
        REQUIRE(lease.has_value());
        std::vector<std::string> sent;
        for (auto const entry: Unwrap(lease).excluded)
            sent.emplace_back(Wire::AsStringView(entry));
        CHECK(sent == excluded);
    }
}

namespace
{
/// Where a grant says `Worker` was last seen: an address, beside the name the token signs.
constexpr std::string_view Hint = "10.8.0.7:6676";

/// A lease reply granting `Worker`, hinting @p hint.
/// @param hint The grant's dial hint, dialled or not as `Dispatch` decides.
/// @param lifetime How long the scheduler says the lease lives; zero names none.
/// @return The framed reply.
[[nodiscard]] std::vector<std::byte> GrantWithHint(std::string_view hint, std::chrono::milliseconds lifetime = {})
{
    return Wire::EncodeReply(Wire::Status::Ok,
                             Wire::EncodeLeaseGrant(Wire::LeaseGrant { .endpoint = Worker,
                                                                       .leaseToken = "l1",
                                                                       .workerCodecs = {},
                                                                       .lifetime = lifetime,
                                                                       .dialHint = hint,
                                                                       .workerKey = Testing::TestWorkerPublicKey() }));
}

/// How many RELEASE frames reached the scheduler.
/// @param fleet The scripted fleet that recorded them.
/// @return The count; exactly one is the rule, on every path out of the compile.
[[nodiscard]] std::size_t ReleasesSent(ScriptedFleet& fleet)
{
    return static_cast<std::size_t>(std::ranges::count_if(
        FramesTo(fleet, Scheduler), [](auto const frame) { return OpOf(frame) == Wire::Op::Release; }));
}

/// The dials `Dispatch` makes: the lease, @p compiles, then the release.
/// @param compiles The compile dials, in order.
/// @return The whole expected sequence.
[[nodiscard]] std::vector<std::string> LeaseThen(std::initializer_list<std::string_view> compiles)
{
    std::vector<std::string> dialled { std::string { Scheduler } };
    for (auto const compile: compiles)
        dialled.emplace_back(compile);
    dialled.emplace_back(Scheduler);
    return dialled;
}
} // namespace

TEST_CASE("Exactly two outcomes at a dial hint send the client on to the name", "[dispatch][dialhint]")
{
    // The retry decision, over EVERY transport failure and EVERY refusal this build knows:
    // an allowlist of two, stated literally here rather than derived from the tables it
    // tests, so a row added to either table fails this case until somebody argues for it.
    std::size_t retried = 0;
    for (auto const failure: Enumerators<TransportFailure>())
    {
        CacheOutcome outcome {};
        outcome.transportFailure = failure;
        INFO(DescribeTransportFailure(failure));
        CHECK(RetriesAtAdvertisedName(outcome) == (failure == TransportFailure::Unreached));
        retried += RetriesAtAdvertisedName(outcome) ? 1 : 0;
    }
    for (auto const& row: Wire::ErrorTable)
    {
        CacheOutcome outcome {};
        outcome.kind = CacheOutcomeKind::Rejected;
        outcome.transportFailure = TransportFailure::None;
        outcome.code = row.code;
        INFO(row.name);
        CHECK(RetriesAtAdvertisedName(outcome) == (row.code == Wire::ErrorCode::LeaseEndpointMismatch));
        retried += RetriesAtAdvertisedName(outcome) ? 1 : 0;
    }
    // A worker that answered -- a compile or a miss -- is never redialled.
    for (auto const kind: { CacheOutcomeKind::Hit, CacheOutcomeKind::Miss })
    {
        CacheOutcome outcome {};
        outcome.kind = kind;
        outcome.transportFailure = TransportFailure::None;
        CHECK_FALSE(RetriesAtAdvertisedName(outcome));
    }
    CHECK(retried == 2);
}

TEST_CASE("The hint is dialled first, on a short connect budget, and compiles there", "[dispatch][dialhint]")
{
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);
    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantWithHint(Hint));
    fleet.Serve(std::string { Hint }, CompileReply(request, "OBJ"));
    // The name answers too, so a client dialling it first would ALSO compile: what
    // separates the two is which address the compile went to.
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));

    auto const result = Dispatch(fleet, request);
    REQUIRE(result.Ran());
    CHECK(result.dialledEndpoint == Hint);
    CHECK(result.workerEndpoint == Worker); // WHICH worker, by its name -- the one the token signs
    CHECK(fleet.Dialled() == LeaseThen({ Hint }));
    REQUIRE(fleet.Budgets().size() == 3);
    CHECK(fleet.Budgets()[1].connect == HintConnectBudget);
    // Only the connect ceiling is the hint's own: the rest is the compile leg's.
    CHECK(fleet.Budgets()[1].total == DispatchBudgets {}.compile.total);
    CHECK(fleet.Budgets()[1].keepAlive == core::net::KeepAlive::Yes);
    CHECK(ReleasesSent(fleet) == 1);
}

TEST_CASE("An unreachable hint, or one another worker refuses, falls back to the name", "[dispatch][dialhint]")
{
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);
    for (auto const refusing: { false, true })
    {
        INFO("hint " << (refusing ? "refused" : "unreachable"));
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantWithHint(Hint));
        if (refusing)
            // The stale DNS case's dangerous half: the address now belongs to ANOTHER fleet
            // worker, which checks the token's endpoint against its own name and refuses.
            fleet.Serve(std::string { Hint }, Wire::EncodeErrorReply(Wire::ErrorCode::LeaseEndpointMismatch, "not me"));
        fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));

        auto const result = Dispatch(fleet, request);
        REQUIRE(result.Ran());
        CHECK(result.dialledEndpoint == Worker);
        CHECK(result.workerEndpoint == Worker);
        CHECK(fleet.Dialled() == LeaseThen({ Hint, Worker }));
        REQUIRE(fleet.Budgets().size() == 4);
        CHECK(fleet.Budgets()[2].connect == ExchangeBudget {}.connect); // the name's own connect budget
        // A dead hint with a live name is a stale ADDRESS: nobody is reported unreachable.
        CHECK(result.unreachedWorker.empty());
        CHECK(ReleasesSent(fleet) == 1);
    }
}

TEST_CASE("A hint that was reached and then went wrong is never retried at the name", "[dispatch][dialhint]")
{
    std::vector<std::string> const args { "-O2" };
    for (auto const failure: { TransportFailure::PeerLost, TransportFailure::Expired, TransportFailure::Silent })
    {
        INFO(DescribeTransportFailure(failure));
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantWithHint(Hint));
        fleet.FailsWith(std::string { Hint }, failure);
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));

        auto const result = Dispatch(fleet, Request(args));
        CHECK(result.status == DispatchStatus::Unavailable);
        CHECK(result.dialledEndpoint == Hint);
        CHECK(fleet.Dialled() == LeaseThen({ Hint }));
        // A machine was reached: nobody is unreachable, and the name was never asked.
        CHECK(result.unreachedWorker.empty());
        CHECK(ReleasesSent(fleet) == 1);
    }
}

TEST_CASE("A refusal at the hint other than the endpoint mismatch is the worker's answer", "[dispatch][dialhint]")
{
    // Every refusal this build knows but the one row, each from the hint: the worker there
    // answered, and the name would reach the same machine to hear it again.
    std::vector<std::string> const args { "-O2" };
    for (auto const& row: Wire::ErrorTable)
    {
        if (row.code == Wire::ErrorCode::LeaseEndpointMismatch)
            continue;
        INFO(row.name);
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantWithHint(Hint));
        fleet.Serve(std::string { Hint }, Wire::EncodeErrorReply(row.code, "no"));
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));

        auto const result = Dispatch(fleet, Request(args));
        CHECK(result.status == DispatchStatus::Declined);
        CHECK(result.decline == DeclineCauseFor(row.code));
        CHECK(result.dialledEndpoint == Hint);
        CHECK(fleet.Dialled() == LeaseThen({ Hint }));
        CHECK(ReleasesSent(fleet) == 1);
    }
}

TEST_CASE("A hint that is not a dial endpoint, or is the name, is no hint", "[dispatch][dialhint]")
{
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);
    for (auto const hint: { std::string_view { "no leader: try again" }, std::string_view { ":6676" }, Worker })
    {
        INFO(hint);
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantWithHint(hint));
        fleet.Serve(std::string { Worker }, CompileReply(request, "OBJ"));
        auto const result = Dispatch(fleet, request);
        CHECK(result.Ran());
        CHECK(result.dialledEndpoint == Worker);
        CHECK(fleet.Dialled() == LeaseThen({ Worker }));
        // Dialled as the NAME, so under the name's own connect budget.
        REQUIRE(fleet.Budgets().size() == 3);
        CHECK(fleet.Budgets()[1].connect == ExchangeBudget {}.connect);
    }
}

TEST_CASE("Only a dead NAME is reported unreachable, never a dead hint", "[dispatch][dialhint][exclusion]")
{
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);

    // Both the hint and the name unreached: the worker is reported by its NAME, which is
    // what the scheduler's registry and the next LEASE's exclusion list key on.
    ScriptedFleet dead;
    dead.Serve(std::string { Scheduler }, GrantWithHint(Hint));
    auto const bothDead = Dispatch(dead, request);
    CHECK(bothDead.status == DispatchStatus::Unavailable);
    CHECK(bothDead.unreachedWorker == Worker);
    CHECK(bothDead.dialledEndpoint == Worker);
    CHECK(dead.Dialled() == LeaseThen({ Hint, Worker }));
    CHECK(ReleasesSent(dead) == 1);

    // Another worker refused at the hint and the name reached nothing: the NAME's dial
    // decides, so the worker is reported.
    ScriptedFleet refusedThenDead;
    refusedThenDead.Serve(std::string { Scheduler }, GrantWithHint(Hint));
    refusedThenDead.Serve(std::string { Hint }, Wire::EncodeErrorReply(Wire::ErrorCode::LeaseEndpointMismatch, "not me"));
    CHECK(Dispatch(refusedThenDead, request).unreachedWorker == Worker);
    CHECK(ReleasesSent(refusedThenDead) == 1);

    // The hint unreached and the name reached and LOST: the machine is up.
    ScriptedFleet lostAtName;
    lostAtName.Serve(std::string { Scheduler }, GrantWithHint(Hint));
    lostAtName.FailsWith(std::string { Worker }, TransportFailure::PeerLost);
    CHECK(Dispatch(lostAtName, request).unreachedWorker.empty());
    CHECK(lostAtName.Dialled() == LeaseThen({ Hint, Worker }));
}

TEST_CASE("The name is given what is LEFT of the grant after the hint, not a fresh budget", "[dispatch][dialhint][lease]")
{
    // #1122's rule, one dial later: the grant runs from the mint, and a dial at the name
    // starts after the hint's has already spent some of it. Re-using the hint's budget
    // would wait past the lease by exactly that much.
    constexpr auto granted = std::chrono::milliseconds { 2'400'000 };
    constexpr auto roundTrip = std::chrono::milliseconds { 90'000 };
    // Absurd for a connect capped at a third of a second, and deliberate: the case is
    // about which INSTANT the name's budget is measured at, and an elapsed time too small
    // to see would pass under the defect.
    constexpr auto atHint = std::chrono::milliseconds { 20'000 };
    static_assert(granted > roundTrip + atHint, "the exhausted-grant floor is another case");

    std::vector<std::string> const args { "-O2" };
    for (auto const refusing: { false, true })
    {
        INFO("hint " << (refusing ? "refused" : "unreachable"));
        core::platform::ManualClock clock;
        ScriptedFleet fleet;
        fleet.UseClock(clock);
        fleet.CostsTime(std::string { Scheduler }, roundTrip);
        fleet.CostsTime(std::string { Hint }, atHint);
        fleet.Serve(std::string { Scheduler }, GrantWithHint(Hint, granted));
        if (refusing)
            fleet.Serve(std::string { Hint }, Wire::EncodeErrorReply(Wire::ErrorCode::LeaseEndpointMismatch, "not me"));
        fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJ"));

        auto const result = Dispatch(fleet, Request(args), {}, {}, {}, &clock);
        REQUIRE(result.Ran());
        REQUIRE(fleet.Dialled() == LeaseThen({ Hint, Worker }));
        CHECK(fleet.Budgets()[1].total == granted - roundTrip);
        CHECK(fleet.Budgets()[2].total == granted - roundTrip - atHint);
    }
}

TEST_CASE("A hint's connect ceiling is a cap, and caps an unbounded connect too", "[dispatch][dialhint]")
{
    // A SHORTER configured connect is kept; a non-positive one is `core::net`'s spelling
    // of the platform default -- minutes -- and a stale hint must not wait that long.
    std::vector<std::string> const args { "-O2" };
    struct Row
    {
        std::chrono::milliseconds configured; ///< `PACE_CONNECT_TIMEOUT`.
        std::chrono::milliseconds atHint;     ///< What the dial at the hint gets.
    };
    auto const rows = std::to_array<Row>({
        { .configured = std::chrono::milliseconds { 100 }, .atHint = std::chrono::milliseconds { 100 } },
        { .configured = std::chrono::milliseconds { 5'000 }, .atHint = HintConnectBudget },
        { .configured = std::chrono::milliseconds::zero(), .atHint = HintConnectBudget },
    });
    for (auto const& row: rows)
    {
        INFO("configured " << row.configured.count() << " ms");
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantWithHint(Hint));
        auto const budgets = DispatchBudgetsFor(DispatchBudgetKnobs { .connect = row.configured });
        (void) Dispatch(fleet, Request(args), budgets);
        REQUIRE(fleet.Dialled() == LeaseThen({ Hint, Worker }));
        CHECK(fleet.Budgets()[1].connect == row.atHint);
        // The name keeps what the operator configured, whatever it is.
        CHECK(fleet.Budgets()[2].connect == row.configured);
    }
}

TEST_CASE("A dispatch names the worker, and the hint address when that is what compiled", "[dispatch][dialhint]")
{
    // The launcher's success lines print this, so an operator can tell which address a
    // compile used: with split-horizon DNS the hint and the name can both work, and a
    // line naming only the worker would read the same either way.
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);

    ScriptedFleet atHint;
    atHint.Serve(std::string { Scheduler }, GrantWithHint(Hint));
    atHint.Serve(std::string { Hint }, CompileReply(request, "OBJ"));
    auto const viaHint = Dispatch(atHint, request);
    REQUIRE(viaHint.Ran());
    CHECK(DescribeWorkerReached(viaHint) == std::format("{} at {}", Worker, Hint));

    ScriptedFleet atName;
    atName.Serve(std::string { Scheduler }, GrantWithHint(Hint));
    atName.Serve(std::string { Worker }, CompileReply(request, "OBJ"));
    auto const viaName = Dispatch(atName, request);
    REQUIRE(viaName.Ran());
    REQUIRE(viaName.dialledEndpoint == Worker);
    CHECK(DescribeWorkerReached(viaName) == Worker);

    // Refused at the lease: no compile dial was attempted, so there is nothing to name.
    ScriptedFleet refused;
    refused.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::NoWorker, {}));
    auto const none = Dispatch(refused, request);
    REQUIRE(none.dialledEndpoint.empty());
    CHECK(DescribeWorkerReached(none).empty());

    // A compile that reached the hint and failed there names the address alone, since no
    // worker compiled -- the failure's own detail carries the name beside it.
    ScriptedFleet lost;
    lost.Serve(std::string { Scheduler }, GrantWithHint(Hint));
    lost.FailsWith(std::string { Hint }, TransportFailure::PeerLost);
    auto const lostAtHint = Dispatch(lost, request);
    REQUIRE_FALSE(lostAtHint.Ran());
    CHECK(DescribeWorkerReached(lostAtHint) == Hint);
    CHECK(lostAtHint.detail.contains(std::format("{} at {}", Worker, Hint)));
}

TEST_CASE("A lease names the toolchain the client compiles with, in words", "[dispatch]")
{
    // What lets the leader's `unserved-toolchain` say WHICH compiler nobody serves.
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    request.toolchainLabel = "g++ 14.2.0";

    ScriptedFleet fleet;
    fleet.Serve(std::string { Scheduler }, GrantReply());
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJECTBYTES"));
    REQUIRE(Dispatch(fleet, request).Ran());

    auto const frames = FramesTo(fleet, Scheduler);
    REQUIRE_FALSE(frames.empty());
    REQUIRE(OpOf(frames.front()) == Wire::Op::Lease);
    auto const lease = Wire::DecodeLeasePayload(frames.front().subspan(Wire::RequestHeaderSize));
    REQUIRE(lease.has_value());
    CHECK(Wire::AsStringView(Unwrap(lease).toolchainLabel) == "g++ 14.2.0");
}

TEST_CASE("A lease never carries a label a scheduler would refuse it for", "[dispatch]")
{
    // The label is display only, and a scheduler refuses the WHOLE lease over one that is not text or
    // is longer than it records -- so sending it would cost this compile its distribution for a
    // name. It goes out empty instead, and the lease still asks under the fingerprint.
    struct Case
    {
        std::string_view why;
        std::string label;
        std::string sent;
    };
    auto const atBound = std::string(Wire::MaxToolchainLabelBytes, 'x');
    auto const cases = std::array {
        Case { .why = "not text", .label = "g++ \xff 14.2.0", .sent = "" },
        Case { .why = "over the bound", .label = atBound + "x", .sent = "" },
        // The control, which a guard dropping every label would fail.
        Case { .why = "at the bound", .label = atBound, .sent = atBound },
    };

    std::vector<std::string> const args { "-O2" };
    for (auto const& [why, label, sent]: cases)
    {
        INFO(why);
        auto request = Request(args);
        request.toolchainLabel = label;

        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantReply());
        fleet.Serve(std::string { Worker }, CompileReply(request, "OBJECTBYTES"));
        REQUIRE(Dispatch(fleet, request).Ran());

        auto const frames = FramesTo(fleet, Scheduler);
        REQUIRE_FALSE(frames.empty());
        REQUIRE(OpOf(frames.front()) == Wire::Op::Lease);
        auto const lease = Wire::DecodeLeasePayload(frames.front().subspan(Wire::RequestHeaderSize));
        REQUIRE(lease.has_value());
        CHECK(Wire::AsStringView(Unwrap(lease).toolchainLabel) == sent);
    }
}

TEST_CASE("A denied argument spelled through clang-cl's pass-through is refused before a lease (#1680)",
          "[dispatch][decline][denied]")
{
    // The worker judges `-clang:<arg>` as `<arg>` (#1672) and refuses `-clang:-fplugin=x` by the
    // `fplugin` row. The launcher read the whole spelling, which no row names, so it spent a lease,
    // a round trip and the translation unit to be told what the same table says.
    for (auto const* wrapped: { "-clang:-fplugin=x.dll", "/clang:-Xclang" })
    {
        INFO("argument " << wrapped);
        ScriptedFleet fleet;
        fleet.Serve(std::string { Scheduler }, GrantReply());
        fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::WorkerRejectedArgument, {}));
        std::vector<std::string> const args { "/O2", wrapped };
        auto request = Request(args);
        request.family = DriverFamily::Msvc;
        auto const result = Dispatch(fleet, request);
        CHECK(result.status == DispatchStatus::DeniedHere);
        CHECK(fleet.Dialled().empty());
        CHECK(result.refusal.contains(wrapped));
    }

    // The control: a pass-through no row denies still asks the fleet.
    ScriptedFleet asking;
    asking.Serve(std::string { Scheduler }, GrantReply());
    asking.Serve(std::string { Worker }, Wire::EncodeErrorReply(Wire::ErrorCode::WorkerRejectedArgument, {}));
    std::vector<std::string> const allowed { "/O2", "-clang:-std=c++23" };
    auto request = Request(allowed);
    request.family = DriverFamily::Msvc;
    CHECK(Dispatch(asking, request).status != DispatchStatus::DeniedHere);
    CHECK_FALSE(asking.Dialled().empty());
}

TEST_CASE("The launcher refuses a pass-through exactly where the worker refuses what it carries (#1680)",
          "[dispatch][denied]")
{
    // One table, read by both ends, THROUGH the pass-through too: every row of the clang driver's
    // family behind both spellings of clang-cl's prefix is refused by the launcher's table and by a
    // clang-cl worker -- with an operator entry naming it, which is what makes a row a row.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    std::size_t asked = 0;
    for (auto const& row: DeniedArguments)
    {
        if (!Overlaps(row.families, DriverFamily::Gnu))
            continue;
        for (auto const* prefix: { "-clang:-", "/clang:-" })
        {
            auto const arg = std::string { prefix } + std::string { row.spelling } + "x";
            INFO("argument " << arg);
            CHECK(FindDeniedArgument(arg, DriverFamily::Msvc) != nullptr);
            std::vector<std::string> const operatorAllowed { arg };
            CHECK_FALSE(IsAcceptableJobArgument(arg, clangCl, operatorAllowed));
            ++asked;
        }
    }
    // Zero rows would be a vacuous pass, not a verdict.
    CHECK(asked > 0);
}

// --- a dispatch under an admission's grant (#1728) ----------------------------------------------------

namespace
{
/// A worker grant as the queue hands it to the launcher: a token minted for `Worker`, and beside it the
/// test worker's identity key and the lease's lifetime, received at @p receivedAt.
/// @param receivedAt When this side received it.
/// @param workerKey What the grant relays as its worker's key; the test worker's by default.
/// @param lifetime What the grant relays as the lease's lifetime.
/// @param dialHint Where the grant says the worker was last seen; empty for none.
/// @return The ticket.
[[nodiscard]] AdmitTicket AdmittedTo(core::platform::SteadyTimePoint receivedAt,
                                     std::span<std::byte const> workerKey = Testing::TestWorkerPublicKey(),
                                     std::chrono::milliseconds lifetime = Wire::DefaultCompileLeaseTimeout,
                                     std::string_view dialHint = {})
{
    static auto const signer = Testing::TestLeaseSigner("scheduler");
    auto const token = Distributed::MintLeaseToken(
        signer,
        Distributed::LeaseClaims { .serial = "7",
                                   .endpoint = std::string { Worker },
                                   .fingerprint = "gcc-13-abc",
                                   .key = "objkey",
                                   .expiresAt = std::chrono::system_clock::time_point { std::chrono::hours { 1 } },
                                   .clusterId = "c",
                                   .epoch = 1,
                                   .signer = {},
                                   .workerKey = std::string { Wire::AsStringView(workerKey) } });
    return AdmitTicket { .kind = Wire::GrantKind::Worker,
                         .endpoint = std::string { Worker },
                         .leaseToken = token,
                         .workerCodecs = {},
                         .chargedBytes = 123'456'789,
                         .queuedMs = 0,
                         .lifetime = lifetime,
                         .workerKey = { workerKey.begin(), workerKey.end() },
                         .localReason = Wire::LocalGrantReason::Asked,
                         .dialHint = std::string { dialHint },
                         .receivedAt = receivedAt };
}

/// What kind of request each frame written to @p endpoint is.
[[nodiscard]] std::vector<std::optional<Wire::Op>> OpsTo(ScriptedFleet& fleet, std::string_view endpoint)
{
    std::vector<std::optional<Wire::Op>> ops;
    for (auto const& frame: FramesTo(fleet, endpoint))
        ops.push_back(OpOf(frame));
    return ops;
}
} // namespace

TEST_CASE("Dispatch.worker-grant-dispatches-without-lease-leg", "[dispatch][admission]")
{
    // The queue already chose the worker and minted the token, so the launcher dials the worker and
    // nobody else: no LEASE to ask for one and no RELEASE to hand it back -- the leader holds the
    // lease for as long as the admission connection is held.
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);
    core::platform::ManualClock clock;
    ScriptedFleet fleet;
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJECTBYTES"));

    auto const result = Dispatch(fleet, request, AdmittedTo(clock.now()), {}, {}, {}, &clock);

    REQUIRE(result.Ran());
    CHECK(result.workerEndpoint == Worker);
    REQUIRE(fleet.Dialled().size() == 1);
    CHECK(fleet.Dialled()[0] == Worker);
    CHECK(FramesTo(fleet, Scheduler).empty());
    auto const ops = OpsTo(fleet, Worker);
    REQUIRE(ops.size() == 1);
    CHECK(ops[0] == Wire::Op::Compile);
}

TEST_CASE("Dispatch.worker-grant-dials-the-hint-the-queue-relayed", "[dispatch][admission][dialhint]")
{
    // A worker reachable ONLY where it was last seen -- its advertised name answers nothing, as a
    // laptop's corporate DNS name does off the VPN -- compiles an admitted job exactly as it compiles a
    // leased one: the admission grant carries the lease grant's hint, and the launcher dials it first.
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);
    core::platform::ManualClock clock;
    ScriptedFleet fleet;
    fleet.Serve(std::string { Hint }, CompileReply(request, "OBJECTBYTES"));

    auto const result =
        Dispatch(fleet,
                 request,
                 AdmittedTo(clock.now(), Testing::TestWorkerPublicKey(), Wire::DefaultCompileLeaseTimeout, Hint),
                 {},
                 {},
                 {},
                 &clock);

    REQUIRE(result.Ran());
    CHECK(result.dialledEndpoint == Hint);
    CHECK(result.workerEndpoint == Worker); // WHICH worker, by the name the token signs
    REQUIRE(fleet.Dialled().size() == 1);
    CHECK(fleet.Dialled()[0] == Hint);
    CHECK(fleet.Budgets()[0].connect == HintConnectBudget);
}

TEST_CASE("Dispatch.worker-grant-states-what-the-queue-charged-on-the-compile", "[dispatch][admission]")
{
    // Ruling 3: what lets the worker report the slot's bytes and key the peak it measures.
    std::vector<std::string> const args { "-O2" };
    auto request = Request(args);
    request.admissionSourcePath = "src/a.cpp";
    core::platform::ManualClock clock;
    ScriptedFleet fleet;
    fleet.Serve(std::string { Worker }, CompileReply(request, "OBJECTBYTES"));

    REQUIRE(Dispatch(fleet, request, AdmittedTo(clock.now()), {}, {}, {}, &clock).Ran());

    auto const frames = FramesTo(fleet, Worker);
    REQUIRE(frames.size() == 1);
    auto const header = Unwrap(Wire::DecodeRequestHeader(frames[0]));
    auto const fields = Unwrap(Wire::DecodeCompilePayload(frames[0].subspan(Wire::RequestHeaderSize, header.payloadLength)));
    CHECK(fields.chargedBytes == std::optional<std::uint64_t> { 123'456'789 });
    CHECK(Wire::AsStringView(fields.admissionCacheKey) == "objkey");
    CHECK(Wire::AsStringView(fields.admissionSourcePath) == "src/a.cpp");
}

TEST_CASE("Dispatch.admitted-grant-age-starts-at-grant", "[dispatch][admission]")
{
    // R2. A request that queued for fifteen minutes holds a grant that is seconds old: its compile
    // leg is bounded by what is left of the lease from the moment the grant ARRIVED.
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);

    core::platform::ManualClock clock;
    auto const askedAt = clock.now();
    clock.advance(std::chrono::minutes { 15 }); // the wait in the queue
    auto const grantedAt = clock.now();

    auto const compileBudgetFor = [&](core::platform::SteadyTimePoint receivedAt) {
        ScriptedFleet fleet;
        fleet.UseClock(clock);
        fleet.Serve(std::string { Worker }, CompileReply(request, "OBJECTBYTES"));
        auto const result = Dispatch(fleet, request, AdmittedTo(receivedAt), {}, {}, {}, &clock);
        REQUIRE(result.Ran());
        REQUIRE(fleet.Budgets().size() == 1);
        return fleet.Budgets().front().total;
    };

    // Measured from the grant: the whole lifetime is left.
    CHECK(compileBudgetFor(grantedAt) == Wire::DefaultCompileLeaseTimeout);
    // The control: measured from when the request was ASKED, the same grant reads as spent -- the
    // arithmetic the lease path has and an admission must not, and proof the clock is read at all.
    CHECK(compileBudgetFor(askedAt) == std::chrono::milliseconds { 1 });
}

TEST_CASE("Dispatch.admitted-compile-is-bounded-by-the-lifetime-the-grant-carries", "[dispatch][admission]")
{
    // Ruling 13: the lifetime the leader minted the token with, relayed beside it -- never a compile-time
    // constant a fleet that agreed another figure would contradict (#522).
    std::vector<std::string> const args { "-O2" };
    auto const request = Request(args);
    core::platform::ManualClock clock;

    auto const compileBudgetUnder = [&](std::chrono::milliseconds lifetime) {
        ScriptedFleet fleet;
        fleet.UseClock(clock);
        fleet.Serve(std::string { Worker }, CompileReply(request, "OBJECTBYTES"));
        auto const result =
            Dispatch(fleet, request, AdmittedTo(clock.now(), Testing::TestWorkerPublicKey(), lifetime), {}, {}, {}, &clock);
        REQUIRE(result.Ran());
        REQUIRE(fleet.Budgets().size() == 1);
        return fleet.Budgets().front().total;
    };

    CHECK(compileBudgetUnder(std::chrono::minutes { 2 }) == std::chrono::minutes { 2 });
    CHECK(compileBudgetUnder(std::chrono::minutes { 45 }) == std::chrono::minutes { 45 });
}

TEST_CASE("Dispatch.worker-grant-naming-no-key-sends-nothing", "[dispatch][admission]")
{
    // W-4 on the admission path: a reply could not be authenticated, so no translation unit is sent.
    std::vector<std::string> const args { "-O2" };
    core::platform::ManualClock clock;
    ScriptedFleet fleet;
    fleet.Serve(std::string { Worker }, CompileReply(Request(args), "OBJECTBYTES"));

    auto ticket = AdmittedTo(clock.now(), {});
    SECTION("a grant naming no key")
    {
        // As relayed.
    }
    SECTION("a grant naming a key of another width")
    {
        ticket.workerKey.assign(Wire::IdentityPublicKeyBytes - 1, std::byte { 7 });
    }
    SECTION("a token naming the key is not read for one")
    {
        // The token names the worker's key in its claims; the client reads only what was relayed beside it.
        ticket.leaseToken = AdmittedTo(clock.now()).leaseToken;
    }

    auto const result = Dispatch(fleet, Request(args), ticket, {}, {}, {}, &clock);

    CHECK(result.status == DispatchStatus::Unauthenticated);
    CHECK(fleet.Dialled().empty());
}

TEST_CASE("CompileKilled: only a kill on the compile exchange sends a compile back to the queue", "[dispatch][decline]")
{
    std::vector<std::string> const args { "-O2" };
    core::platform::ManualClock clock;
    auto const answeredWith = [&](Wire::ErrorCode code) {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(code, {}));
        return Dispatch(fleet, Request(args), AdmittedTo(clock.now()), {}, {}, {}, &clock);
    };
    CHECK(IsWorkerCompileKilled(answeredWith(Wire::ErrorCode::WorkerCompileKilled)));
    // What the killed compile held rides the refusal's trailer, and reaches the result (#1770); none says none.
    {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Worker },
                    Wire::EncodeErrorReply(Wire::ErrorCode::WorkerCompileKilled,
                                           "the compiler of a.cpp was killed (ceiling)",
                                           Wire::EncodeKilledPeakTrailer(7'000'000'000ULL)));
        auto const killed = Dispatch(fleet, Request(args), AdmittedTo(clock.now()), {}, {}, {}, &clock);
        CHECK(killed.killedPeakBytes == std::optional<std::uint64_t> { 7'000'000'000ULL });
        CHECK(killed.refusal == "the compiler of a.cpp was killed (ceiling)");
    }
    CHECK_FALSE(answeredWith(Wire::ErrorCode::WorkerCompileKilled).killedPeakBytes.has_value());
    // A spawn that failed, a full worker: neither is a compile killed for memory.
    CHECK_FALSE(IsWorkerCompileKilled(answeredWith(Wire::ErrorCode::WorkerSpawnFailed)));
    CHECK_FALSE(IsWorkerCompileKilled(answeredWith(Wire::ErrorCode::NoCapacity)));
    // A scheduler answering the LEASE with the code reached no compiler: nothing was killed.
    ScriptedFleet leaseRefused;
    leaseRefused.Serve(std::string { Scheduler }, Wire::EncodeErrorReply(Wire::ErrorCode::WorkerCompileKilled, {}));
    CHECK_FALSE(IsWorkerCompileKilled(Dispatch(leaseRefused, Request(args))));
}

TEST_CASE("Dispatch.a-worker-refusing-for-capacity-is-a-capacity-refusal", "[dispatch][admission]")
{
    std::vector<std::string> const args { "-O2" };
    core::platform::ManualClock clock;

    auto const refusedWith = [&](Wire::ErrorCode code) {
        ScriptedFleet fleet;
        fleet.Serve(std::string { Worker }, Wire::EncodeErrorReply(code, {}));
        return Dispatch(fleet, Request(args), AdmittedTo(clock.now()), {}, {}, {}, &clock);
    };

    // The two codes a worker answers a job the queue admitted for the named causes: full, cordoned or
    // stopping (`NoCapacity`), and out of memory budget (`EndpointBusy`).
    CHECK(IsWorkerCapacityRefusal(refusedWith(Wire::ErrorCode::NoCapacity)));
    CHECK(IsWorkerCapacityRefusal(refusedWith(Wire::ErrorCode::EndpointBusy)));
    // Not cured by asking the queue again.
    CHECK_FALSE(IsWorkerCapacityRefusal(refusedWith(Wire::ErrorCode::UnknownLease)));
    CHECK_FALSE(IsWorkerCapacityRefusal(refusedWith(Wire::ErrorCode::PayloadTooLarge)));
    // And a worker nobody reached is not a refusal at all.
    ScriptedFleet unreachable;
    CHECK_FALSE(IsWorkerCapacityRefusal(Dispatch(unreachable, Request(args), AdmittedTo(clock.now()), {}, {}, {}, &clock)));
}
