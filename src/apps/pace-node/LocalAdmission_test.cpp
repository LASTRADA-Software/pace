// SPDX-License-Identifier: Apache-2.0
//
// What a launcher is answered when the fleet's queue gives no answer (#1818): this machine's own slots and
// memory, over the same real connections the forwarder's cases use.
#include "AdmissionTestUtils.hpp"
#include "AdmitForwarder.hpp"
#include "LocalAdmission.hpp"

#include <Pace/Distributed/AdmissionQueue.hpp>
#include <Pace/Metrics/IMetricsSink.hpp>
#include <Pace/Protocol/CompileCacheWire.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <tests/Unwrap.hpp>
#include <tests/WireReply.hpp>

using namespace Pace;
using namespace Pace::Node;
using namespace Pace::Node::AdmissionFixture;
using namespace std::chrono_literals;
using Pace::Testing::ErrorOf;
using Pace::Testing::Unwrap;

namespace Wire = Pace::CompileCacheWire;

namespace
{

/// A learner with a queue of its own for a machine of @p slots slots and @p budgetBytes. An unmeasured compile is
/// charged 64 MiB (`QueueOwnMachine`).
struct Alone: Follower
{
    explicit Alone(std::string_view leaderEndpoint,
                   std::uint32_t slots,
                   std::uint64_t budgetBytes = 1024 * MiB,
                   ForwardPolicy policy = QuickPulse):
        Follower { leaderEndpoint,
                   policy,
                   std::nullopt,
                   Distributed::MachineReport { .memoryBudgetBytes = budgetBytes, .slots = slots } }
    {
    }

    [[nodiscard]] std::uint64_t Count(IMetricsSink::Counter counter) const
    {
        return metrics.Read(counter);
    }
};

/// Whether @p client is still waiting after ten pulses -- ten times the interval a waiting request looks again at.
[[nodiscard]] bool StillQueued(Client& client)
{
    for ([[maybe_unused]] auto const pulse: std::views::iota(0, 10))
        if (auto const frame = client.Read(); !frame.has_value() || frame->status != Wire::Status::Progress)
            return false;
    return true;
}

/// An ADMIT for a compile that was killed for memory once.
[[nodiscard]] std::vector<std::byte> AdmitAfterKill(std::string_view key)
{
    auto const excluded = std::array<std::string_view, 0> {};
    return Wire::EncodeAdmit(Wire::AdmitRequest { .kind = Wire::AdmitKind::LocalOnly,
                                                  .fingerprint = {},
                                                  .cacheKey = key,
                                                  .sourcePath = "src/a.cpp",
                                                  .treeLabel = "tree",
                                                  .storable = false,
                                                  .acceptedCodecs = {},
                                                  .excluded = excluded,
                                                  .toolchainLabel = {},
                                                  .origin = Wire::AskOrigin::AfterKill });
}

} // namespace

TEST_CASE("LocalAdmission.with-no-leader-the-machines-slots-still-bound-its-compiles", "[node][admission][local]")
{
    // The defect: every launcher of the build was refused, and compiled at once.
    Alone node { "", 2 };
    auto const port = node.Serve();

    Client first { port };
    Client second { port };
    Client third { port };
    first.Send(AdmitFrame(Wire::AdmitKind::Dispatchable, "k1"));
    auto const grant = GrantOf(Unwrap(first.ReadAnswer()));
    CHECK(grant.kind == Wire::GrantKind::Local);
    CHECK(grant.reason == Wire::LocalGrantReason::NoFleetQueue);
    CHECK(grant.chargedBytes == 64 * MiB);
    // One that asked to run here is told nothing else: there is no missing dispatch to explain.
    second.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k2"));
    CHECK(GrantOf(Unwrap(second.ReadAnswer())).reason == Wire::LocalGrantReason::Asked);

    third.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k3"));
    CHECK(StillQueued(third));
    CHECK(node.held.Held() == HeldCharges { .slots = 2, .bytes = 128 * MiB });

    first.Send(SettleFrame(Wire::SettleOutcome::Stored, 8 * MiB));
    REQUIRE(Unwrap(first.ReadAnswer()).status == Wire::Status::Ok);
    CHECK(GrantOf(Unwrap(third.ReadAnswer())).kind == Wire::GrantKind::Local);
    CHECK(node.held.Held() == HeldCharges { .slots = 2, .bytes = 128 * MiB });
    CHECK(node.Count(IMetricsSink::Counter::AdmissionAnsweredHere) == 3);
    CHECK(node.Count(IMetricsSink::Counter::AdmissionForwardFailed) == 0);
}

TEST_CASE("LocalAdmission.with-no-leader-the-memory-budget-still-bounds-its-compiles", "[node][admission][local]")
{
    Alone node { "", 8, 100 * MiB };
    auto const port = node.Serve();

    Client first { port };
    Client second { port };
    first.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k1"));
    REQUIRE(GrantOf(Unwrap(first.ReadAnswer())).chargedBytes == 64 * MiB);
    second.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k2"));
    CHECK(StillQueued(second));

    // A launcher that is killed never settles: its connection's end gives the memory back.
    first.Close();
    CHECK(GrantOf(Unwrap(second.ReadAnswer())).kind == Wire::GrantKind::Local);
}

TEST_CASE("LocalAdmission.a-leader-that-admits-nothing-leaves-the-compile-to-this-machine", "[node][admission][local]")
{
    SECTION("one that cannot be reached")
    {
        Alone node { "127.0.0.1:1", 1 };
        Client client { node.Serve() };
        client.Send(AdmitFrame(Wire::AdmitKind::Dispatchable, "k1"));
        CHECK(GrantOf(Unwrap(client.ReadAnswer())).reason == Wire::LocalGrantReason::NoFleetQueue);
        CHECK(node.Count(IMetricsSink::Counter::AdmissionForwardFailed) == 1);
    }

    SECTION("one in an election, naming nobody")
    {
        Queue demoted;
        auto const demotedPort = demoted.Serve();
        demoted.service.SetRole(Distributed::SchedulerRole::Follower, {}, 2);
        Alone node { EndpointOf(demotedPort), 1 };
        Client client { node.Serve() };
        client.Send(AdmitFrame(Wire::AdmitKind::Dispatchable, "k1"));
        CHECK(GrantOf(Unwrap(client.ReadAnswer())).reason == Wire::LocalGrantReason::NoFleetQueue);
    }

    SECTION("one that went silent while the request was queued there")
    {
        Queue silent { 10s };
        auto const silentPort = silent.Serve();
        Alone node {
            EndpointOf(silentPort), 1, 1024 * MiB, ForwardPolicy { .progressInterval = 20ms, .upstreamIdle = 200ms }
        };
        Client client { node.Serve() };
        client.Send(AdmitFrame(Wire::AdmitKind::Dispatchable, "k1"));
        CHECK(GrantOf(Unwrap(client.ReadAnswer())).reason == Wire::LocalGrantReason::NoFleetQueue);
        // Nothing is left charged at the leader for a compile this machine admitted.
        CHECK(WaitFor([&] { return silent.service.AdmissionSnapshotNow().depth == 0; }));
    }
}

TEST_CASE("LocalAdmission.what-a-leader-granted-before-it-went-is-counted-against-the-machine", "[node][admission][local]")
{
    // Four slots, all held by compiles this queue never saw, and three waiting. One of the four ends: ONE slot is
    // free, so one is admitted. Reading the machine once for the whole pump would admit all three.
    Alone node { "", 4 };
    auto held = std::vector<HeldChargeRegistry::Handle> {};
    for ([[maybe_unused]] auto const compile: std::views::iota(0, 4))
        held.push_back(node.held.Hold(MiB));
    auto const port = node.Serve();

    Client first { port };
    Client second { port };
    Client third { port };
    first.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k1"));
    CHECK(StillQueued(first));
    second.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k2"));
    CHECK(StillQueued(second));
    third.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k3"));
    CHECK(StillQueued(third));

    held.pop_back();
    CHECK(GrantOf(Unwrap(first.ReadAnswer())).kind == Wire::GrantKind::Local);
    CHECK(StillQueued(second));
    CHECK(StillQueued(third));
    CHECK(node.held.Held().slots == 4);
}

TEST_CASE("LocalAdmission.a-waiting-compile-goes-back-to-a-leader-that-returns", "[node][admission][local]")
{
    Queue leader;
    auto const leaderPort = leader.Serve();
    leader.Report(1024 * MiB, 4);

    SECTION("one is named after none was")
    {
        Alone node { "", 1 };
        auto const port = node.Serve();
        Client running { port };
        running.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k1"));
        REQUIRE(GrantOf(Unwrap(running.ReadAnswer())).kind == Wire::GrantKind::Local);
        Client waiting { port };
        waiting.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k2"));
        REQUIRE(StillQueued(waiting));

        node.knownLeader.Publish(EndpointOf(leaderPort));
        REQUIRE(Unwrap(waiting.ReadAnswer()).status == Wire::Status::Ok);
        CHECK(Count(leader, IMetricsSink::Counter::AdmissionQueued) == 1);
        CHECK(node.Count(IMetricsSink::Counter::AdmissionForwarded) == 1);

        // The compile this machine admitted is still its own to end, and the leader is not told of it.
        running.Send(SettleFrame(Wire::SettleOutcome::NotStored));
        CHECK(Unwrap(running.ReadAnswer()).status == Wire::Status::Ok);
        CHECK(node.held.Held().slots == 1);
    }

    SECTION("the one that failed is not dialled again at every look")
    {
        Alone node { "127.0.0.1:1", 1 };
        auto const port = node.Serve();
        Client running { port };
        running.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k1"));
        REQUIRE(GrantOf(Unwrap(running.ReadAnswer())).kind == Wire::GrantKind::Local);
        Client waiting { port };
        waiting.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k2"));
        REQUIRE(StillQueued(waiting));
        CHECK(node.dialer.Dialled().size() == 2); // once per request
    }
}

TEST_CASE("LocalAdmission.a-grant-is-settled-here-after-this-node-becomes-the-leader", "[node][admission][local]")
{
    // A voter: its own scheduler answers a settle once it leads, and it holds nothing on this connection.
    KnownSchedulingLeader nobody;
    RecordingDialer dialer;
    std::optional<LocalAdmission> local;
    std::optional<AdmitForwarder> forwarder;
    Queue voter;
    voter.service.SetRole(Distributed::SchedulerRole::Follower, {}, 2);
    dialer.Attach(*voter.io);
    QueueOwnMachine(local,
                    *voter.io,
                    voter.metrics,
                    voter.held,
                    Distributed::MachineReport { .memoryBudgetBytes = 1024 * MiB, .slots = 1 });
    forwarder.emplace(nobody,
                      dialer,
                      voter.io->Reactor(),
                      voter.metrics,
                      &voter.held,
                      nullptr,
                      &Testing::UnwrapMutable(local),
                      QuickPulse);
    voter.responder.ForwardAdmissionWith(*forwarder);

    Client client { voter.Serve() };
    client.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k1"));
    REQUIRE(GrantOf(Unwrap(client.ReadAnswer())).kind == Wire::GrantKind::Local);
    REQUIRE(voter.held.Held().slots == 1);

    voter.service.SetRole(Distributed::SchedulerRole::Leader, {}, 3);
    client.Send(SettleFrame(Wire::SettleOutcome::Stored));
    CHECK(Unwrap(client.ReadAnswer()).status == Wire::Status::Ok);
    CHECK(voter.held.Held() == HeldCharges {});
}

TEST_CASE("LocalAdmission.a-duplicate-waits-for-the-object-instead-of-compiling", "[node][admission][local]")
{
    Alone node { "", 4 };
    auto const port = node.Serve();
    Client owner { port };
    Client duplicate { port };
    owner.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "same", true));
    REQUIRE(GrantOf(Unwrap(owner.ReadAnswer())).kind == Wire::GrantKind::Local);
    duplicate.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "same", true));
    CHECK(StillQueued(duplicate));

    owner.Send(SettleFrame(Wire::SettleOutcome::Stored));
    REQUIRE(Unwrap(owner.ReadAnswer()).status == Wire::Status::Ok);
    CHECK(GrantOf(Unwrap(duplicate.ReadAnswer())).kind == Wire::GrantKind::Stored);
    CHECK(node.held.Held() == HeldCharges {});
}

TEST_CASE("LocalAdmission.a-grant-says-what-its-asker-can-read-and-act-on", "[node][admission][local]")
{
    SECTION("a version-18 launcher is answered a reason it knows")
    {
        Alone node { "", 1 };
        Client client { node.Serve() };
        client.Send(AdmitFrame(Wire::AdmitKind::Dispatchable, "k1", false, 18));
        CHECK(GrantOf(Unwrap(client.ReadAnswer())).reason == Wire::LocalGrantReason::NoWorker);
    }

    SECTION("a killed compile larger than the machine runs outside the ceiling that would kill it again")
    {
        Alone node { "", 1, 32 * MiB };
        Client client { node.Serve() };
        client.Send(AdmitAfterKill("k1"));
        CHECK(GrantOf(Unwrap(client.ReadAnswer())).reason == Wire::LocalGrantReason::NeverFits);
    }

    SECTION("a settle for a worker nobody granted still gives the slot back")
    {
        Alone node { "", 1 };
        Client client { node.Serve() };
        client.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k1"));
        REQUIRE(GrantOf(Unwrap(client.ReadAnswer())).kind == Wire::GrantKind::Local);
        client.Send(SettleFrame(Wire::SettleOutcome::WorkerRefused));
        CHECK(Unwrap(client.ReadAnswer()).status == Wire::Status::Ok);
        client.Send(AdmitFrame(Wire::AdmitKind::LocalOnly, "k2"));
        CHECK(GrantOf(Unwrap(client.ReadAnswer())).kind == Wire::GrantKind::Local);
    }

    SECTION("a frame that does not decode is refused, never queued")
    {
        Alone node { "", 1 };
        Client client { node.Serve() };
        auto frame = AdmitFrame(Wire::AdmitKind::LocalOnly, "k1");
        frame[Wire::RequestHeaderSize + 4] = std::byte { 0x7F }; // the kind, past its last value
        client.Send(frame);
        CHECK(Unwrap(client.ReadAnswer()).status == Wire::Status::Error);
        CHECK(node.held.Held() == HeldCharges {});
    }
}
