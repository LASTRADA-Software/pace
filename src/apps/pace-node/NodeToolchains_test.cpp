// SPDX-License-Identifier: Apache-2.0
#include "NodeToolchains.hpp"

#include <Pace/Core/Logger.hpp>
#include <Pace/Platform/EnvironmentTestUtils.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <ranges>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include <IProcessRunner.hpp>
#include <ParallelFor.hpp>
#include <ToolchainHost.hpp>
#include <ToolchainHostTestUtils.hpp>
#include <ToolchainProbe.hpp>
#include <core/platform/Clock.hpp>
#include <tests/ScratchPath.hpp>
#include <tests/Unwrap.hpp>

using namespace Pace;
using namespace Pace::Node;
using Pace::Cc::Testing::ScriptedToolchainHost;
using Pace::Testing::Unwrap;

namespace
{
/// The variable `StateDirectory()` resolves the fingerprint cache from.
///
/// The same `#if` `StateDirectory` itself carries: these are genuinely different
/// variables per platform rather than one spelled two ways.
#if defined(_WIN32)
constexpr char const* StateVariable = "LOCALAPPDATA";
#else
constexpr char const* StateVariable = "XDG_STATE_HOME";
#endif

/// A private fingerprint cache, for the duration of one case.
///
/// `ResolveToolchains` fingerprints through `CachedToolchainFingerprint`, which
/// READS AND WRITES a cache under the user's state directory. Without this, these
/// cases scribble in the developer's real one -- and worse, take a different path
/// depending on whether it already holds an entry for `/usr/bin/gcc`, which is a
/// test whose result depends on what the machine did yesterday.
class ScopedStateDir
{
  public:
    ScopedStateDir():
        _dir { "pace-node-tc" },
        _env { StateVariable, _dir.Path().string() }
    {
    }

    /// @return Where `CachedToolchainFingerprint` files its entries for this case.
    [[nodiscard]] std::filesystem::path FingerprintCache() const
    {
        return _dir.Path() / "pace-cc" / "toolchains";
    }

  private:
    Pace::Testing::ScratchDirectory _dir;
    Pace::Testing::ScopedEnv _env;
};

/// A discovery that reports whatever a case wrote down.
///
/// The reason `IToolchainDiscovery` is an interface rather than a call to the
/// layout walk: presenting a fleet's worth of toolchains here would otherwise mean
/// scripting a whole filesystem for each of them.
class FixedDiscovery final: public Cc::IToolchainDiscovery
{
  public:
    /// @param candidates What `Discover` should report.
    explicit FixedDiscovery(std::vector<Cc::ToolchainCandidate> candidates):
        _candidates { std::move(candidates) }
    {
    }

    std::vector<Cc::ToolchainCandidate> Discover() override
    {
        ++_calls;
        return _candidates;
    }

    /// @return How many times discovery was asked.
    [[nodiscard]] int Calls() const noexcept
    {
        return _calls;
    }

  private:
    std::vector<Cc::ToolchainCandidate> _candidates;
    int _calls { 0 };
};

/// A runner that reports whether each compiler could be spawned, and answers
/// `--version` for the ones that can.
class SpawnScript final: public Cc::IProcessRunner
{
  public:
    /// Refuse to spawn @p compiler, the way a stub or a foreign binary does.
    /// @param compiler The path that cannot be launched.
    /// @return This runner, for chaining.
    SpawnScript& Unspawnable(std::string compiler)
    {
        _unspawnable.push_back(std::move(compiler));
        return *this;
    }

    /// Let @p compiler run but say nothing, and fail while doing it.
    ///
    /// This is what drives `CompilerBanner` onto its FALLBACK, and that fallback is
    /// half of what makes an identity `NoEvidence`. A stub, a wrapper script, or a
    /// driver whose version probe this build does not know -- no longer `cl`, which
    /// is asked bare and answers (issue #195).
    ///
    /// @param compiler The path with no version banner.
    /// @return This runner, for chaining.
    SpawnScript& Speechless(std::string compiler)
    {
        _speechless.push_back(std::move(compiler));
        return *this;
    }

    /// Let @p compiler answer its version, but fail to spawn for the INCLUDE probe.
    ///
    /// The shape issue #225 was reported as, and it cannot be expressed with
    /// `Unspawnable`: that one fails every invocation, so `CanSpawn` drops the
    /// candidate at discovery and the fingerprint is never computed. A transient
    /// failure lands between those two spawns, which is precisely why the identity it
    /// produces looks healthy -- a real banner over an include tree nobody measured.
    ///
    /// @param compiler The path whose include probe fails.
    /// @return This runner, for chaining.
    SpawnScript& Unprobeable(std::string compiler)
    {
        _unprobeable.push_back(std::move(compiler));
        return *this;
    }

    /// Make @p compiler report @p banner rather than one naming itself.
    ///
    /// Two compilers CAN report the same version line: `clang` and `clang++` do,
    /// because clang's banner does not echo its own argv[0] the way a GNU driver's
    /// does. Verified: both print `Ubuntu clang version 20.1.2 (...)`, while `gcc`,
    /// `g++`, `cc` and `c++` each name themselves.
    ///
    /// @param compiler The path.
    /// @param banner What it should say.
    /// @return This runner, for chaining.
    SpawnScript& Banner(std::string compiler, std::string banner)
    {
        _banners.emplace_back(std::move(compiler), std::move(banner));
        return *this;
    }

    /// Have @p compiler's include probe name @p roots, the way a GNU driver does.
    ///
    /// Without this every fake compiler answers the include probe with its version
    /// line, which parses to no root at all. That is an ordinary answer in production
    /// and a useless one here: a case about what the survey RECORDED needs a toolchain
    /// with something to record, or every field it checks holds vacuously.
    ///
    /// @param compiler The path whose search list this is.
    /// @param roots What it should list, in order.
    /// @return This runner, for chaining.
    SpawnScript& IncludeRoots(std::string compiler, std::vector<std::string> const& roots)
    {
        std::string verbose = "#include <...> search starts here:\n";
        for (auto const& root: roots)
            verbose += " " + root + "\n";
        verbose += "End of search list.\n";
        _includeRoots.emplace_back(std::move(compiler), std::move(verbose));
        return *this;
    }

    /// @return How many times the INCLUDE probe was spawned.
    ///
    /// The number issue #259 is about: the survey asked a driver where its headers
    /// are, and then asked a second time to write down the answer it had just been
    /// given. Keyed on `-E` for the reason `Unprobeable` is -- that flag belongs to
    /// the include probe and to nothing else the survey runs.
    [[nodiscard]] int IncludeProbes() const noexcept
    {
        return _includeProbes.load();
    }

    Cc::CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        if (!argv.empty() && std::ranges::contains(_unspawnable, argv.front()))
            // `NotSpawned` is the ONE answer meaning "could not spawn". A compiler
            // that ran and then failed has run, and takes the other branch.
            return Cc::CompileRun { .exitCode = Cc::NotSpawned, .out = {}, .err = {} };

        // Keyed on the FLAGS as well as the compiler, because that is what separates
        // the two questions asked of one binary: `-E` belongs to the include probe
        // and to nothing else the survey runs.
        if (!argv.empty() && std::ranges::contains(_unprobeable, argv.front()) && std::ranges::contains(argv, "-E"))
            return Cc::CompileRun { .exitCode = Cc::NotSpawned, .out = {}, .err = {} };

        // Counted and answered before the banner fallback below, on the same `-E` key
        // the branch above uses. Atomic because `FingerprintAll` calls one runner from
        // several threads whenever a case presents more than one toolchain, and a fake
        // that only happens to be safe for the cases written so far is a fake that
        // reports a data race the day a fifth one is added.
        if (!argv.empty() && std::ranges::contains(argv, "-E"))
        {
            _includeProbes.fetch_add(1);
            for (auto const& [compiler, verbose]: _includeRoots)
                if (compiler == argv.front())
                    // On stderr, which is where a GNU-family driver prints its search
                    // list and the only stream `DiscoverIncludePaths` reads it from.
                    return Cc::CompileRun { .exitCode = 0, .out = {}, .err = verbose };
        }

        // The banner names the compiler, so two distinct compilers get two distinct
        // identities. A constant banner would make every fake compiler fingerprint
        // identically and collapse in the result map -- which is correct behaviour
        // for genuinely identical toolchains and would quietly hide whether a case
        // resolved one entry or two.
        auto const named = argv.empty() ? std::string {} : argv.front();
        if (std::ranges::contains(_speechless, named))
            return Cc::CompileRun { .exitCode = 2, .out = {}, .err = {} };
        for (auto const& [compiler, banner]: _banners)
            if (compiler == named)
                return Cc::CompileRun { .exitCode = 0, .out = banner + "\n", .err = {} };
        return Cc::CompileRun { .exitCode = 0, .out = "fake 1.0 (" + named + ")\n", .err = {} };
    }

    Cc::CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        return RunCaptureCombined(argv);
    }

  private:
    std::vector<std::string> _unspawnable;
    std::vector<std::string> _unprobeable;
    std::vector<std::string> _speechless;
    std::vector<std::pair<std::string, std::string>> _banners;
    std::vector<std::pair<std::string, std::string>> _includeRoots;
    std::atomic<int> _includeProbes { 0 };
};

/// A `cl.exe` in the layout every Visual Studio since 2017 installs.
constexpr std::string_view MsvcCompiler =
    "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231/bin/Hostx64/x64/cl.exe";

/// Give @p host the VC layout that compiler sits in.
///
/// Only the directories `MsvcToolsetIncludeRoots` emits, because that is the whole
/// question here: whether ANY include root was found, never what is inside one.
///
/// @param host The scripted machine, configured in place (`IToolchainHost` is
///             neither copyable nor movable).
void DescribeMsvcLayout(ScriptedToolchainHost& host)
{
    constexpr std::string_view vs = "C:/Program Files/Microsoft Visual Studio/18/Community";
    constexpr std::string_view toolset = "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231";

    host.AddExecutable(std::string { MsvcCompiler });
    host.AddDirectory(std::string { toolset } + "/include");
    host.AddDirectory(std::string { toolset } + "/atlmfc/include");
    host.AddDirectory(std::string { vs } + "/VC/Auxiliary/VS/include");
}

/// @param compiler Where it lives.
/// @param layout Which row found it.
/// @return A candidate a discovery can report.
[[nodiscard]] Cc::ToolchainCandidate Candidate(std::string compiler, std::string layout = "usr")
{
    return Cc::ToolchainCandidate { .compiler = std::move(compiler), .layout = std::move(layout) };
}

/// @return A config a worker could start from, with no toolchain named.
[[nodiscard]] NodeConfig Startable()
{
    NodeConfig cfg;
    cfg.advertise = "worker-01.internal:6676";
    return cfg;
}

/// Whether any captured line contains @p text.
/// @param logger The capturing logger.
/// @param text What to look for.
/// @return True when some line contains it.
[[nodiscard]] bool Logged(CapturingLogger const& logger, std::string_view text)
{
    auto const records = logger.Snapshot();
    return std::ranges::any_of(records,
                               [&](CapturingLogger::Record const& record) { return record.message.contains(text); });
}
/// A real clock for the survey's progress reporter.
///
/// Real rather than manual, and it makes no difference to these cases: the reporter
/// emits nothing until its interval elapses, and every walk here is a handful of
/// files against a ten-second window. What it does buy is that nobody has to remember
/// to advance a clock to keep a case about toolchain resolution passing.
/// @return A steady clock that outlives every case.
[[nodiscard]] core::platform::IClock const& TestClock()
{
    static core::platform::SteadyClock const clock;
    return clock;
}

} // namespace

TEST_CASE("NodeToolchains: a discovered compiler is not re-parsed as an override", "[node][toolchains]")
{
    // `SplitToolchain` reserves the first `=`, which is right for something an
    // operator typed and wrong for a path this process found itself. Round-tripping
    // a discovered path through it registers the fingerprint `/opt/gcc` for the
    // compiler `13/bin/gcc` -- a worker serving an identity nothing will ever match,
    // with nothing anywhere saying so.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/opt/gcc=13/bin/gcc") } };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    REQUIRE(Unwrap(resolved).size() == 1);
    CHECK(Unwrap(resolved).begin()->second.compiler == "/opt/gcc=13/bin/gcc");
    CHECK(Unwrap(resolved).begin()->first != "/opt/gcc");
}

TEST_CASE("NodeToolchains: an unclassifiable compiler is named at survey time", "[node][toolchains]")
{
    // #264's third acceptance bullet. Such a toolchain refuses every job it is
    // offered, and until this the only trace was a per-job refusal a client saw and
    // an operator did not.
    //
    // The WARNING and the SILENCE are asserted together, because either alone passes
    // under a constant answer: a logger that warns about everything satisfies the
    // first, and one that warns about nothing satisfies the second. Same rule the
    // scratch-root mapping warnings are held to.
    NodeConfig const cfg = Startable();
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;

    CapturingLogger unclassifiable;
    FixedDiscovery weird { { Candidate("/opt/weird/xlc") } };
    REQUIRE(ResolveToolchains(cfg, &weird, runner, host, TestClock(), unclassifiable).has_value());
    CHECK(Logged(unclassifiable, "cannot classify /opt/weird/xlc"));

    // The same survey over a compiler this build DOES know says nothing, so the line
    // above is about the compiler rather than about surveying.
    CapturingLogger known;
    FixedDiscovery gnu { { Candidate("/opt/real/g++") } };
    REQUIRE(ResolveToolchains(cfg, &gnu, runner, host, TestClock(), known).has_value());
    CHECK_FALSE(Logged(known, "cannot classify"));
}

TEST_CASE("NodeToolchains: the two halves compose into what the whole survey answers", "[node][toolchains]")
{
    // The split is by COST, not by policy (#365): node startup runs the cheap half
    // and defers the expensive one, so the two paths must land on the same answer or
    // a node serves something different from what `--print-toolchain-fingerprint`
    // reports about the same machine.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/opt/real/g++") } };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const whole = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(whole.has_value());

    FixedDiscovery again { { Candidate("/opt/real/g++") } };
    SpawnScript runnerAgain;
    ScriptedToolchainHost hostAgain;
    CapturingLogger loggerAgain;

    auto const discovered = DiscoverToolchainEntries(cfg, &again, runnerAgain, loggerAgain);
    REQUIRE(discovered.has_value());
    CHECK(Unwrap(discovered).source == ToolchainSource::MachineSearched);
    auto const halves =
        FingerprintToolchains(Unwrap(discovered), runnerAgain, hostAgain, TestClock(), loggerAgain, std::stop_token {});
    REQUIRE(halves.outcome == SurveyOutcome::Served);

    REQUIRE(halves.served.size() == Unwrap(whole).size());
    CHECK(halves.served.begin()->first == Unwrap(whole).begin()->first);
    CHECK(halves.served.begin()->second.compiler == Unwrap(whole).begin()->second.compiler);
}

TEST_CASE("NodeToolchains: a malformed --toolchain is refused by the CHEAP half", "[node][toolchains]")
{
    // Which half refuses is the whole point of the split, not an implementation
    // detail: this one stays on the startup path, so a typo'd flag is still refused
    // in milliseconds rather than after a multi-minute walk of somebody else's
    // include trees (#354).
    NodeConfig cfg = Startable();
    cfg.toolchains = { "=" };
    SpawnScript runner;
    CapturingLogger logger;

    CHECK_FALSE(DiscoverToolchainEntries(cfg, nullptr, runner, logger).has_value());
    CHECK(Logged(logger, "malformed"));
}

TEST_CASE("NodeToolchains: nothing to serve is refused by the EXPENSIVE half", "[node][toolchains]")
{
    // And this one cannot move, which is why the node still exits when it fires.
    // Discovery finding compilers does not mean any will be served: a fingerprint
    // that does not identify its toolchain is dropped, so "nothing to serve" is only
    // decidable once the walk has run.
    NodeConfig const cfg = Startable();
    SpawnScript runner;
    ScriptedToolchainHost host;
    CapturingLogger logger;

    DiscoveredToolchains const nothing { .entries = {}, .source = ToolchainSource::NothingToSearch };
    CHECK(FingerprintToolchains(nothing, runner, host, TestClock(), logger, std::stop_token {}).outcome
          == SurveyOutcome::NothingToServe);
    CHECK(Logged(logger, "--no-toolchain-discovery"));
}

TEST_CASE("NodeToolchains: a survey abandoned for a stop is neither served nor refused", "[node][toolchains]")
{
    // Three states, and this is the one that did not exist before #365. The survey
    // moved onto the heartbeat thread, whose `jthread` destructor joins before the
    // process can finish stopping -- and the stop handlers are installed just after
    // that thread starts, so a SIGTERM during the walk is CAUGHT rather than fatal.
    // An unobservable walk therefore makes `systemctl stop` wait out the whole
    // survey, which on the cold machine #354 measured is minutes, and a supervisor
    // answers that with SIGKILL and no diagnostic.
    //
    // Cancelled must not read as `NothingToServe`: that is the node's startup
    // refusal, and reporting it here would exit a STOPPING node with a configuration
    // error it does not have -- and non-zero, telling a supervisor to restart
    // something that was asked to stop.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/opt/real/g++") } };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const discovered = DiscoverToolchainEntries(cfg, &discovery, runner, logger);
    REQUIRE(discovered.has_value());
    REQUIRE_FALSE(Unwrap(discovered).entries.empty());

    // Already stopped when the walk begins, which is the same observation the walk
    // makes part-way through: the token is the only thing it consults.
    std::stop_source source;
    source.request_stop();

    auto const cancelled = FingerprintToolchains(Unwrap(discovered), runner, host, TestClock(), logger, source.get_token());
    CHECK(cancelled.outcome == SurveyOutcome::Cancelled);
    CHECK(cancelled.served.empty());
    // And it says so, because a node that stopped during its survey and a node that
    // found nothing look identical in a log that does not distinguish them.
    CHECK(Logged(logger, "abandoned"));
    // NOT the startup refusal. Its absence is the assertion: that message is what
    // makes the node exit non-zero.
    CHECK_FALSE(Logged(logger, "no toolchain to serve"));
}

namespace
{
/// A runner that asks the node to stop the moment the include probe runs, and then answers it.
///
/// The include probe is the last spawn before the walk hashes, and it runs AFTER the survey's
/// between-toolchains check -- so this is the one place a stop lands inside a walk that has
/// already begun, which a token stopped beforehand never reaches.
class StopsAtIncludeProbe final: public Cc::IProcessRunner
{
  public:
    /// @param inner What answers every spawn.
    /// @param source The stop this runner requests.
    StopsAtIncludeProbe(Cc::IProcessRunner& inner, std::stop_source& source) noexcept:
        _inner { inner },
        _source { source }
    {
    }

    Cc::CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        if (std::ranges::contains(argv, "-E"))
            _source.request_stop();
        return _inner.RunCaptureCombined(argv);
    }

    Cc::CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        return RunCaptureCombined(argv);
    }

  private:
    Cc::IProcessRunner& _inner;
    std::stop_source& _source;
};

/// @param directory Where `CachedToolchainFingerprint` files its entries.
/// @return How many entries it holds; zero when the directory was never made.
[[nodiscard]] std::size_t CachedFingerprints(std::filesystem::path const& directory)
{
    std::error_code ec;
    auto entries = std::filesystem::directory_iterator { directory, ec };
    if (ec)
        return 0;
    return static_cast<std::size_t>(std::ranges::count_if(
        entries, [](std::filesystem::directory_entry const& entry) { return entry.path().extension() == ".fingerprint"; }));
}
} // namespace

TEST_CASE("NodeToolchains: a walk a stop cut short is never cached", "[node][toolchains]")
{
    // The fingerprint cache is machine-wide and keyed by a stamp that folds each root's
    // path and mtime, never its contents -- so a digest over PART of a tree, written there,
    // validates forever and is served by every later node and launcher on the machine.
    // A node stopped while its walk was hashing skipped the rest of the files and still
    // reported the walk whole: the skipped slices "ran" as far as `ProbeToolchainFiles`
    // could tell, and the short digest was cached. The next node on that machine then served
    // a fingerprint no client computes, and its own teardown cut the next walk short again.
    Pace::Testing::ScratchDirectory tree { "pace-node-stopwalk" };
    tree.Write("inc/a.hpp", "a");
    tree.Write("inc/b.hpp", "b");
    tree.Write("inc/c.hpp", "c");
    tree.Write("clang", "#!/bin/sh\n");
    auto const compiler = (tree / "clang").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    SpawnScript script;
    script.IncludeRoots(compiler, { root });
    ScopedStateDir const state;
    ScriptedToolchainHost host;
    CapturingLogger logger;
    DiscoveredToolchains const discovered { .entries = { ToolchainEntry { .fingerprint = {}, .compiler = compiler } },
                                            .source = ToolchainSource::OperatorNamed };

    std::stop_source source;
    StopsAtIncludeProbe stopping { script, source };
    auto const cancelled = FingerprintToolchains(
        discovered, stopping, host, TestClock(), logger, source.get_token(), SurveyVoice::Announce, FingerprintWalk::Always);
    REQUIRE(source.stop_requested());
    CHECK(cancelled.outcome == SurveyOutcome::Cancelled);
    // The walk began -- this is a stop inside it, not one before it.
    CHECK(Logged(logger, "hashing 3 toolchain file(s)"));
    // The assertion: nothing the short walk computed reached the machine-wide cache.
    CHECK(CachedFingerprints(state.FingerprintCache()) == 0);

    // The control: the same survey, left to finish, does write -- so the count above is
    // read where the cache really is, and zero is an answer rather than a wrong directory.
    auto const finished = FingerprintToolchains(
        discovered, script, host, TestClock(), logger, std::stop_token {}, SurveyVoice::Announce, FingerprintWalk::Always);
    REQUIRE(finished.outcome == SurveyOutcome::Served);
    CHECK(CachedFingerprints(state.FingerprintCache()) == 1);
}

#if !defined(_WIN32)
TEST_CASE("NodeToolchains: a g++ behind an update-alternatives chain is the launcher's toolchain", "[node][toolchains]")
{
    // #1721 reported a worker and a launcher splitting on such a chain, and inferred that each
    // stopped at a different hop. Neither follows a hop: both run the compiler as SPELLED. What
    // the machine had was a truncated digest cached under the chain's path by a stopped node
    // (#1774). Real links, a real driver script and the real host, because which name reaches
    // the driver's argv[0] is exactly what is asked.
    Pace::Testing::ScratchDirectory tree { "pace-node-alternatives" };
    tree.Write("inc/vector", "// libstdc++\n");
    // Prints its own argv[0] in the banner, as gcc does, so a followed hop would show.
    tree.Write("bin/x86_64-linux-gnu-g++-14",
               std::format("#!/bin/sh\n"
                           "case \"$1\" in\n"
                           "--version) echo \"${{0##*/}} (Ubuntu 14.2.0) 14.2.0\" ;;\n"
                           "*) printf '#include <...> search starts here:\\n %s\\nEnd of search list.\\n' '{}' >&2 ;;\n"
                           "esac\n",
                           (tree / "inc").string()));
    std::filesystem::permissions(
        tree / "bin/x86_64-linux-gnu-g++-14", std::filesystem::perms::owner_exec, std::filesystem::perm_options::add);
    std::filesystem::create_directories(tree / "alternatives");
    std::filesystem::create_symlink("x86_64-linux-gnu-g++-14", tree / "bin/g++-14");
    std::filesystem::create_symlink(tree / "bin/g++-14", tree / "alternatives/g++");
    std::filesystem::create_symlink(tree / "alternatives/g++", tree / "bin/g++");
    auto const compiler = (tree / "bin/g++").string();

    auto const runner = Cc::MakeProcessRunner();
    auto const host = Cc::MakeToolchainHost();
    ScopedStateDir const state;
    CapturingLogger logger;

    // The launcher's half: `--print-toolchain-fingerprint` and dispatch both take this path.
    auto const launcher = [&](std::string const& spelled) {
        Cc::SerialParallelFor serial;
        return Cc::CachedToolchainFingerprint(*runner,
                                              *host,
                                              spelled,
                                              Cc::CompilerBanner(*runner, spelled),
                                              Cc::DriverOf(Cc::ClassifyCompiler(spelled)),
                                              serial,
                                              /*forceRefresh=*/true);
    };
    auto const expected = launcher(compiler);
    REQUIRE(expected.Usable());

    auto cfg = Startable();
    cfg.toolchains = { compiler };
    auto const resolved = ResolveToolchains(cfg, nullptr, *runner, *host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    REQUIRE(Unwrap(resolved).size() == 1);
    CHECK(Unwrap(resolved).begin()->first == expected.fingerprint);

    // The control: the hop's own name IS another identity, so the agreement above is not a
    // digest that ignores the name.
    CHECK(launcher((tree / "bin/g++-14").string()).fingerprint != expected.fingerprint);
}
#endif

TEST_CASE("NodeToolchains: the source decides which refusal an operator is given", "[node][toolchains]")
{
    // Three states, not a bool: the three sentences send an operator to three
    // different places, and the worst of them recites a list of directories nobody
    // looked in to somebody whose named compiler was refused a line above.
    SpawnScript runner;
    ScriptedToolchainHost host;

    CapturingLogger searched;
    DiscoveredToolchains const machine { .entries = {}, .source = ToolchainSource::MachineSearched };
    CHECK(FingerprintToolchains(machine, runner, host, TestClock(), searched, std::stop_token {}).outcome
          == SurveyOutcome::NothingToServe);
    CHECK(Logged(searched, "Searched:"));

    CapturingLogger named;
    DiscoveredToolchains const operatorNamed { .entries = {}, .source = ToolchainSource::OperatorNamed };
    CHECK(FingerprintToolchains(operatorNamed, runner, host, TestClock(), named, std::stop_token {}).outcome
          == SurveyOutcome::NothingToServe);
    CHECK(Logged(named, "every compiler named with --toolchain was refused"));
    CHECK_FALSE(Logged(named, "Searched:"));
}

TEST_CASE("NodeToolchains: a discovered path that would abort the operator parser is served", "[node][toolchains]")
{
    // A leading or trailing `=` is a malformed *flag value* and a perfectly ordinary
    // *path*. Sent through the operator grammar it aborts startup with "malformed
    // --toolchain", naming a flag nobody passed.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/opt/=weird/bin/gcc"), Candidate("/opt/trailing=") } };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    CHECK(Unwrap(resolved).size() == 2);
    CHECK_FALSE(Logged(logger, "malformed"));
}

TEST_CASE("NodeToolchains: a toolchain whose include probe did not run is refused", "[node][toolchains]")
{
    // Issue #225. This candidate spawns for its banner and fails for its include
    // probe, so `CanSpawn` admits it and the fingerprint is then computed over an
    // include tree nobody measured. The digest is well-formed and wrong, and both
    // ends are silent about it: the worker registers, heartbeats, and is matched by
    // nobody, while every client compiles locally with `NoWorker`.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/usr/bin/gcc"), Candidate("/usr/bin/clang++") } };
    SpawnScript runner;
    runner.Unprobeable("/usr/bin/clang++");
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);

    // The healthy one is still served -- one bad probe does not cost the machine its
    // other toolchains.
    REQUIRE(resolved.has_value());
    REQUIRE(Unwrap(resolved).size() == 1);
    CHECK(Unwrap(resolved).begin()->second.compiler == "/usr/bin/gcc");

    // And the refusal names the compiler and the cause. It is NOT the
    // "cannot be executed" line: that one is discovery's, and sending an operator
    // to look at a binary that runs perfectly well is the wrong investigation.
    CHECK(Logged(logger, "refusing /usr/bin/clang++"));
    CHECK(Logged(logger, "the driver could not be run at all"));
    CHECK_FALSE(Logged(logger, "ignoring /usr/bin/clang++"));
}

TEST_CASE("NodeToolchains: a discovered compiler that cannot be spawned is dropped", "[node][toolchains]")
{
    // A stub shipped by a package whose payload is missing, a binary for another
    // architecture, a broken symlink. Registering it hands the scheduler a worker
    // that fails everything sent to it -- the `SpawnFailed` refusal a client
    // currently meets at job time, moved to where an operator can see it.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/usr/bin/gcc"), Candidate("/usr/bin/broken-cc", "usr-local") } };
    SpawnScript runner;
    runner.Unspawnable("/usr/bin/broken-cc");
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    REQUIRE(Unwrap(resolved).size() == 1);
    CHECK(Unwrap(resolved).begin()->second.compiler == "/usr/bin/gcc");

    // Named, with the layout that found it: an operator surprised by a missing
    // toolchain needs to know it was found and rejected, not merely absent.
    CHECK(Logged(logger, "/usr/bin/broken-cc"));
    CHECK(Logged(logger, "usr-local"));
}

TEST_CASE("NodeToolchains: an operator-named compiler is never spawn-probed", "[node][toolchains]")
{
    // The `<fingerprint>=<compiler>` override exists precisely for a compiler this
    // process cannot execute -- a cross-compiler, or a wrapper that must not run at
    // configuration time. Probing it would refuse the one case the override is for.
    auto cfg = Startable();
    cfg.toolchains = { "deadbeef=/opt/cross/bin/aarch64-none-elf-gcc" };
    FixedDiscovery discovery { { Candidate("/usr/bin/gcc") } };
    SpawnScript runner;
    runner.Unspawnable("/opt/cross/bin/aarch64-none-elf-gcc");
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    REQUIRE(Unwrap(resolved).size() == 1);
    CHECK(Unwrap(resolved).begin()->first == "deadbeef");
    CHECK(Unwrap(resolved).begin()->second.compiler == "/opt/cross/bin/aarch64-none-elf-gcc");
}

TEST_CASE("NodeToolchains: the operator's list wins whole", "[node][toolchains]")
{
    // Never merged with what the machine holds. A merged set would quietly re-add a
    // compiler an operator had deliberately narrowed away -- and the narrowing is
    // the entire reason a build farm names its toolchains.
    auto cfg = Startable();
    cfg.toolchains = { "cafe=/opt/curated/bin/g++" };
    FixedDiscovery discovery { { Candidate("/usr/bin/gcc"), Candidate("/usr/bin/clang") } };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    CHECK(Unwrap(resolved).size() == 1);

    // And discovery is not even asked: it costs process spawns and directory walks.
    CHECK(discovery.Calls() == 0);
}

TEST_CASE("NodeToolchains: discovery turned off with nothing named is refused", "[node][toolchains]")
{
    // The one shape that provably cannot work, and the reason
    // `--no-toolchain-discovery` is not a null flag.
    NodeConfig const cfg = Startable();
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    CHECK_FALSE(ResolveToolchains(cfg, nullptr, runner, host, TestClock(), logger).has_value());
    CHECK(Logged(logger, "told to serve nothing"));

    // And it does NOT recite the search list: nothing was searched.
    CHECK_FALSE(Logged(logger, "Searched:"));
}

TEST_CASE("NodeToolchains: a machine with no compiler resolves to nothing", "[node][toolchains]")
{
    // Reported as an empty set rather than an error: nothing is malformed about a
    // machine with no compiler. Refusing to START on it is the caller's decision,
    // and `main` makes it -- because a worker that comes up serving nothing looks
    // healthy to a supervisor and to the fleet while every build compiles locally.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { {} };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    CHECK_FALSE(ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger).has_value());

    // The search list is what an operator whose compiler was not found actually
    // needs -- the verdict alone says nothing about where to install one.
    CHECK(Logged(logger, "Searched:"));
    for (auto const& layout: Cc::ToolchainLayouts())
    {
        INFO("layout: " << layout.name);
        CHECK(Logged(logger, layout.name));
    }
}

TEST_CASE("NodeToolchains: every discovered compiler that cannot run leaves nothing", "[node][toolchains]")
{
    // The other route to an empty set, and the more alarming one: compilers WERE
    // found, so a reader of the first few log lines would think the worker is fine.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/usr/bin/gcc"), Candidate("/usr/bin/g++") } };
    SpawnScript runner;
    runner.Unspawnable("/usr/bin/gcc").Unspawnable("/usr/bin/g++");
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    CHECK_FALSE(ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger).has_value());
}

TEST_CASE("NodeToolchains: a malformed --toolchain is refused, naming the value", "[node][toolchains]")
{
    auto cfg = Startable();
    cfg.toolchains = { "=/usr/bin/gcc" };
    FixedDiscovery discovery { {} };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    CHECK_FALSE(ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger).has_value());
    CHECK(Logged(logger, "malformed --toolchain"));
}

TEST_CASE("NodeToolchains: many toolchains are all identified, and reported in order", "[node][toolchains]")
{
    // Fingerprinting runs on a small pool, because a cold walk is seconds per
    // toolchain and a surveyed machine routinely holds several -- sequentially that
    // is a node sitting silent for half a minute before it reaches its scheduler.
    // Two things must survive the concurrency: every entry gets ITS OWN answer, and
    // the log does not depend on which thread finished first.
    NodeConfig const cfg = Startable();
    std::vector<Cc::ToolchainCandidate> candidates;
    for (auto const index: std::views::iota(0, 9))
        candidates.push_back(Candidate("/usr/bin/cc-" + std::to_string(index)));

    FixedDiscovery discovery { candidates };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());

    // Nine distinct compilers, nine distinct identities: a shared result slot or a
    // shared runner would show up here as a fingerprint attributed to the wrong
    // compiler, which is the failure that matches nothing and says nothing.
    CHECK(Unwrap(resolved).size() == candidates.size());
    for (auto const& candidate: candidates)
    {
        INFO("compiler: " << candidate.compiler);
        CHECK(std::ranges::any_of(Unwrap(resolved),
                                  [&](auto const& served) { return served.second.compiler == candidate.compiler; }));
    }

    // And the "serving" lines come out in table order however the work was
    // scheduled -- this log is where two machines' digests get compared.
    std::vector<std::string> served;
    for (auto const& record: logger.Snapshot())
        if (record.message.starts_with("serving "))
            served.push_back(record.message);
    REQUIRE(served.size() == candidates.size());
    for (auto const index: std::views::iota(std::size_t { 0 }, candidates.size()))
        CHECK(served[index].contains(candidates[index].compiler));
}

TEST_CASE("NodeToolchains: the operator grammar splits on the first equals", "[node][toolchains]")
{
    auto const bare = SplitToolchain("/usr/bin/g++");
    REQUIRE(bare.has_value());
    CHECK(Unwrap(bare).fingerprint.empty());
    CHECK(Unwrap(bare).compiler == "/usr/bin/g++");

    auto const pinned = SplitToolchain("abc123=/usr/bin/g++");
    REQUIRE(pinned.has_value());
    CHECK(Unwrap(pinned).fingerprint == "abc123");
    CHECK(Unwrap(pinned).compiler == "/usr/bin/g++");

    CHECK_FALSE(SplitToolchain("").has_value());
    CHECK_FALSE(SplitToolchain("=/usr/bin/g++").has_value());
    CHECK_FALSE(SplitToolchain("abc123=").has_value());
}

TEST_CASE("NodeToolchains: the search list comes off the layout table", "[node][toolchains]")
{
    // What a refusal names, so an operator whose compiler was not found gets the
    // search list rather than the verdict. Derived rather than written out, so a
    // layout added to the table necessarily appears here.
    auto const searched = SearchedLayouts();
    CHECK_FALSE(searched.empty());
    for (auto const& layout: Cc::ToolchainLayouts())
    {
        INFO("layout: " << layout.name);
        CHECK(searched.contains(layout.name));
    }
}

TEST_CASE("NodeToolchains: an identity that names no compiler is refused, not registered", "[node][toolchains]")
{
    // Issue #140. A compiler that cannot be asked its version AND whose include tree
    // could not be located fingerprints as a digest over its own basename -- a value
    // this process could print with nothing installed at all, and one that EVERY
    // MSVC toolset on earth produces. Registering it is worse than registering
    // nothing: the worker comes up healthy, heartbeats happily, and is then matched
    // by clients on a completely different toolchain, or by none at all. Both
    // directions are silent from both ends, which is the failure the fingerprint
    // exists to prevent rather than to cause.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Cc::ToolchainCandidate { .compiler = std::string { MsvcCompiler },
                                                          .layout = "visual-studio" } } };
    SpawnScript runner;
    runner.Speechless(std::string { MsvcCompiler });

    // A service's view of the machine: the compiler is right there, and nothing says
    // where its headers are -- no layout, no `INCLUDE`.
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    CHECK_FALSE(ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger).has_value());

    // Named, and pointed at the way out. An operator who genuinely wants this
    // toolchain served can pin an identity by hand, which is the one mechanism that
    // makes a compiler this process cannot interrogate usable at all.
    CHECK(Logged(logger, std::string { MsvcCompiler }));
    CHECK(Logged(logger, "--toolchain="));
}

TEST_CASE("NodeToolchains: an unaskable compiler with a locatable include tree is served", "[node][toolchains]")
{
    // The other side of the same rule, and what keeps it from being a regression.
    // A driver this build cannot interrogate is not thereby unusable: where the
    // include tree its fingerprint FOLDS was located, that tree carries the identity,
    // and refusing on the banner alone would drop a toolchain the fleet can serve
    // perfectly well.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/usr/bin/gcc") } };
    SpawnScript runner;
    runner.Speechless("/usr/bin/gcc").IncludeRoots("/usr/bin/gcc", { "/usr/lib/gcc/x86_64-linux-gnu/14/include" });
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    REQUIRE(Unwrap(resolved).size() == 1);
    CHECK(Unwrap(resolved).begin()->second.compiler == "/usr/bin/gcc");
}

TEST_CASE("NodeToolchains: an unaskable cl is refused even where its layout is located", "[node][toolchains]")
{
    // #1656 moved `cl` onto the first case's side of the rule. Its layout is still
    // located -- the stamp and the evidence read it -- but its fingerprint folds none
    // of it, so a `cl` that could not be asked its version digests the string `cl`,
    // which every MSVC toolset on earth produces. Before #1656 this exact arrangement
    // was SERVED, on the toolset tree's identity; served now, it would be #195's false
    // match behind a located layout.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Cc::ToolchainCandidate { .compiler = std::string { MsvcCompiler },
                                                          .layout = "visual-studio" } } };
    SpawnScript runner;
    runner.Speechless(std::string { MsvcCompiler });
    ScriptedToolchainHost host;
    DescribeMsvcLayout(host);
    ScopedStateDir const state;
    CapturingLogger logger;

    // The layout really is there, so the refusal below is the FOLDED tree's doing.
    REQUIRE_FALSE(Cc::MsvcToolsetIncludeRoots(host, std::string { MsvcCompiler }).empty());

    REQUIRE_FALSE(ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger).has_value());
    CHECK(Logged(logger, std::string { MsvcCompiler }));
    CHECK(Logged(logger, "--toolchain="));
}

TEST_CASE("NodeToolchains: an operator's pinned identity is never second-guessed", "[node][toolchains]")
{
    // The check asks how a fingerprint was COMPUTED, so it has no business judging
    // one that was not. `<fingerprint>=<compiler>` is the documented escape hatch
    // for precisely the compiler this process cannot interrogate -- refusing it here
    // would close the one door deliberately left open.
    auto cfg = Startable();
    cfg.toolchains = { "deadbeef=" + std::string { MsvcCompiler } };
    SpawnScript runner;
    runner.Speechless(std::string { MsvcCompiler });
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, nullptr, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    REQUIRE(Unwrap(resolved).size() == 1);
    CHECK(Unwrap(resolved).begin()->first == "deadbeef");
}

TEST_CASE("NodeToolchains: a driver that answers is kept whatever its roots", "[node][toolchains]")
{
    // A real banner IS an identity: two GCC installs of different versions differ in
    // it, which is the property `ToolchainProbe` leans on when a walk finds nothing.
    // Only the fallback carries no information, so only the fallback is checked --
    // and re-deriving roots for a toolchain that answered would spawn the verbose
    // probe a second time for nothing.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/usr/bin/gcc") } };
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    CHECK(Unwrap(resolved).size() == 1);
    CHECK_FALSE(Logged(logger, "refusing"));
}

TEST_CASE("NodeToolchains: two names for one toolchain are served once, and said so", "[node][toolchains]")
{
    // `clang` and `clang++` reach the SAME fingerprint. Clang's banner does not
    // echo its own argv[0] the way a GNU driver's does -- both print
    // `Ubuntu clang version 20.1.2 (...)` -- and both classify as `Flavor::Clang`,
    // whose include probe forces `-x c++`, so the roots match too. The map keeps
    // the first, which is right: the worker really does serve one toolchain.
    //
    // What was wrong was the LOG. It said "serving" for each in turn, naming a
    // binding the worker does not have, in the one place an operator looks to find
    // out why a fingerprint is not matching.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/usr/bin/clang"), Candidate("/usr/bin/clang++") } };
    SpawnScript runner;
    runner.Banner("/usr/bin/clang", "Ubuntu clang version 20.1.2").Banner("/usr/bin/clang++", "Ubuntu clang version 20.1.2");
    ScopedStateDir const state;
    ScriptedToolchainHost host;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    REQUIRE(Unwrap(resolved).size() == 1);

    // One "serving" line, not two, and the second is reported as what it is.
    auto const records = logger.Snapshot();
    auto const serving =
        std::ranges::count_if(records, [](CapturingLogger::Record const& r) { return r.message.starts_with("serving "); });
    CHECK(serving == 1);
    CHECK(Logged(logger, "is the same toolchain as"));

    // And the count an operator reads is the count of what is served.
    CHECK(Logged(logger, "discovered 1 toolchain(s)"));
}

TEST_CASE("NodeToolchains: clang-cl and clang++ from one install are TWO toolchains", "[node][toolchains]")
{
    // Issue #226, and the case above is its mirror: `clang` and `clang++` SHOULD
    // collapse -- same binary, same grammar -- while `clang-cl` must not, because the
    // worker looks a toolchain up by fingerprint, runs its own driver, and appends the
    // client's `args` verbatim. Collapsed, whichever family lost was routed to a driver
    // that reads `/std:c++20` as a filename: the job fails, the client compiles
    // locally, and distribution is off for that family with nothing counting it.
    //
    // The banner is IDENTICAL on purpose. clang's does not name its own `argv[0]` the
    // way a GNU driver's does, and the two drivers own one include tree, so every other
    // fingerprint input agrees by construction -- a fixture giving them different
    // banners would separate them under the bug and assert nothing.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/usr/bin/clang-cl"), Candidate("/usr/bin/clang++") } };
    SpawnScript runner;
    runner.Banner("/usr/bin/clang-cl", "Ubuntu clang version 20.1.2")
        .Banner("/usr/bin/clang++", "Ubuntu clang version 20.1.2");
    ScopedStateDir const state;
    ScriptedToolchainHost host;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    CHECK(Unwrap(resolved).size() == 2);

    // Two "serving" lines and NO collapse -- asserted separately, because the count
    // alone would also pass if one had been dropped for an unrelated reason and a
    // third appeared, and the collapse message is the shape #226 reported.
    auto const records = logger.Snapshot();
    auto const serving =
        std::ranges::count_if(records, [](CapturingLogger::Record const& r) { return r.message.starts_with("serving "); });
    CHECK(serving == 2);
    CHECK_FALSE(Logged(logger, "is the same toolchain as"));
    CHECK(Logged(logger, "discovered 2 toolchain(s)"));
}

TEST_CASE("NodeToolchains: the witness is the identity's own evidence and is probed once", "[node][toolchains]")
{
    // Issue #259. The survey records what a fingerprint rests on so that noticing the
    // toolchain move later costs no walk (#238) -- and it used to DERIVE all of that a
    // second time, beside the call that had just computed it: a search-path
    // resolution, a driver spawn and a stat of every root, per toolchain, per survey,
    // on every node in the fleet. The spawn ran on warm starts too, since a cache HIT
    // returns a digest and used to say nothing about the roots it covers.
    //
    // A real directory, because the stamp reaches the filesystem with no seam in front
    // of it and an unstattable stand-in would leave `Watchable()` false -- which is
    // exactly the state a witness that recorded nothing would also be in.
    Pace::Testing::ScratchDirectory tree { "pace-node-witness" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("clang", "#!/bin/sh\n");
    auto const compiler = (tree / "clang").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate(compiler) } };
    SpawnScript runner;
    runner.IncludeRoots(compiler, { root });
    ScopedStateDir const state;
    ScriptedToolchainHost host;
    CapturingLogger logger;

    // Asked through a runner of its own, so the spawn it costs is not the one under
    // count -- and asked rather than written out, because what a banner probe makes of
    // a driver's first line is that function's business and not this case's.
    SpawnScript reference;
    auto const expectedBanner = Cc::CompilerBanner(reference, compiler);

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    auto const& served = Unwrap(resolved);
    REQUIRE(served.size() == 1);
    REQUIRE(served.begin()->second.witness.has_value());
    auto const& witness = Unwrap(served.begin()->second.witness);

    // ONE. Two is the defect, and it is the whole of what this case exists to fail on.
    CHECK(runner.IncludeProbes() == 1);

    // And what was recorded is this toolchain's, not an empty stand-in that a single
    // probe would also produce if the evidence never travelled back. Each field is the
    // one the digest folded: the resolved spelling rather than the typed one, the
    // roots the driver listed, and a stamp over both.
    CHECK(witness.compiler == host.ResolveOnSearchPath(compiler).value_or(compiler));
    CHECK(witness.banner == expectedBanner);
    CHECK(witness.roots == std::vector<std::string> { root });
    CHECK(witness.Watchable());
    CHECK(witness.stamp == Cc::ComputeToolchainStamp(witness.banner, witness.compiler, witness.roots));

    // The recheck the witness exists for still answers "unchanged" over it, which is
    // the property a witness built on the wrong evidence would quietly lose.
    CHECK(StaleToolchains(served).empty());
}

TEST_CASE("NodeToolchains: never probed and probed-but-unstampable stay two states", "[node][toolchains]")
{
    // Issue #455. Both are skipped by `StaleToolchains`, and the node used to spell
    // them the same way -- a value-initialised witness whose stamp is empty -- so it
    // could not tell "an operator pinned this by hand" from "this was measured and
    // could not be stat'd". That is exactly the collapse `Cc::ToolchainIdentity`
    // carries an `optional` to prevent, thrown away one layer up by the type that
    // received it.
    //
    // Nothing today branches on the difference, which is why nothing noticed. This
    // pins it anyway: restoring a distinction after something starts depending on it
    // is a schema change, and keeping it costs an `optional`.
    Pace::Testing::ScratchDirectory tree { "pace-node-two-states" };
    tree.Write("inc/a.hpp", "content");
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    // Deliberately never created. `ComputeToolchainStamp` stats the binary and yields
    // nothing for a path that is not there, which is what an unstattable compiler
    // leaves behind -- while the include PROBE still answers, so the evidence is taken.
    // A path under the scratch tree rather than a plausible system one, so this does
    // not pass or fail on what happens to be installed on the machine running it.
    auto const ghost = (tree / "ghost-clang").string();

    ScopedStateDir const state;
    ScriptedToolchainHost host;

    // Probed, and unstampable.
    NodeConfig const searched = Startable();
    FixedDiscovery discovery { { Candidate(ghost) } };
    SpawnScript runner;
    runner.IncludeRoots(ghost, { root });
    CapturingLogger probedLogger;
    auto const probed = ResolveToolchains(searched, &discovery, runner, host, TestClock(), probedLogger);
    REQUIRE(probed.has_value());
    REQUIRE(Unwrap(probed).size() == 1);
    auto const& probedWitness = Unwrap(probed).begin()->second.witness;

    // Pinned, and therefore never probed at all.
    NodeConfig pinnedCfg = Startable();
    pinnedCfg.toolchains = { "deadbeef=" + ghost };
    SpawnScript pinnedRunner;
    CapturingLogger pinnedLogger;
    auto const pinned = ResolveToolchains(pinnedCfg, nullptr, pinnedRunner, host, TestClock(), pinnedLogger);
    REQUIRE(pinned.has_value());
    REQUIRE(Unwrap(pinned).size() == 1);
    auto const& pinnedWitness = Unwrap(pinned).begin()->second.witness;

    // The two states, told apart.
    //
    // What ENFORCES the distinction is the type: with a non-optional witness there is
    // no way to spell "absent", and every line below fails to compile rather than to
    // assert. What this case adds is the observable consequence -- that the pinned
    // path leaves the witness alone and the probed one fills it in -- which is the
    // half a type cannot hold. It goes red when a pin records an empty witness
    // (verified by staging exactly that), which is the shape the regression takes:
    // one assignment moved above the `continue` and the collapse is back, compiling
    // cleanly and skipping identically.
    CHECK(probedWitness.has_value());
    CHECK_FALSE(pinnedWitness.has_value());

    // And they still take the same branch, which is the reason the collapse was
    // invisible: asserted so that a later change making them differ has to say so.
    REQUIRE(probedWitness.has_value());
    CHECK_FALSE(Unwrap(probedWitness).Watchable());
    CHECK(StaleToolchains(Unwrap(probed)).empty());
    CHECK(StaleToolchains(Unwrap(pinned)).empty());
}

TEST_CASE("NodeToolchains: two distinct compilers stay two", "[node][toolchains]")
{
    // The other side, and why the collision above is not simply deduplicated away
    // at discovery: `gcc` and `g++` DO name themselves in their banners, so they
    // are two toolchains a client can ask for separately, and a worker that offered
    // only one would silently never match the other.
    NodeConfig const cfg = Startable();
    FixedDiscovery discovery { { Candidate("/usr/bin/gcc"), Candidate("/usr/bin/g++") } };
    SpawnScript runner;
    ScopedStateDir const state;
    ScriptedToolchainHost host;
    CapturingLogger logger;

    auto const resolved = ResolveToolchains(cfg, &discovery, runner, host, TestClock(), logger);
    REQUIRE(resolved.has_value());
    CHECK(Unwrap(resolved).size() == 2);
    CHECK_FALSE(Logged(logger, "is the same toolchain as"));
}

namespace
{
/// A file standing in for a compiler binary, so the stamp has something real to stat.
///
/// `ComputeToolchainStamp` reaches the filesystem directly -- it is a stat of the
/// binary and of each include root, with no seam in front of it -- so these cases use
/// real files rather than a scripted host. That is the right shape anyway: what is
/// under test is precisely whether a change on disk is noticed.
/// @param path Where to write it.
/// @param bytes What to put in it.
void WriteFile(std::filesystem::path const& path, std::string_view bytes)
{
    std::ofstream out { path, std::ios::binary };
    REQUIRE(out.good());
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(out.good());
}

/// A served toolchain whose witness describes a real file on disk.
/// @param compiler The stand-in binary.
/// @param roots Its include search roots.
/// @return The entry, stamped as the survey would have stamped it.
[[nodiscard]] ServedToolchain Witnessed(std::filesystem::path const& compiler, std::vector<std::string> roots)
{
    auto const path = compiler.string();
    auto stamp = Cc::ComputeToolchainStamp("cc 1.0", path, roots);
    REQUIRE_FALSE(stamp.empty());
    return ServedToolchain { .compiler = path,
                             .label = "cc 1.0",
                             .family = {},
                             .witness = Cc::ToolchainEvidence { .compiler = path,
                                                                .banner = "cc 1.0",
                                                                .roots = std::move(roots),
                                                                .stamp = std::move(stamp) },
                             .inputs = nullptr };
}
} // namespace

TEST_CASE("NodeToolchains: a toolchain patched under a running node is noticed", "[node][toolchains]")
{
    // #238, and the case the whole feature exists for. A node fingerprints its
    // machine once at startup and then lives for weeks, while the launcher recomputes
    // per invocation -- so a compiler patched in place leaves the node advertising the
    // pre-upgrade digest while spawning the post-upgrade compiler. Clients receive
    // objects built by a compiler they did not key against and store them in the
    // shared cache under the old key, where the whole fleet reads them.
    Pace::Testing::ScratchDirectory const scratch { "pace-node-stale" };
    auto const compiler = scratch.Path() / "cc";
    auto const headers = scratch.Path() / "include";
    std::filesystem::create_directories(headers);
    WriteFile(compiler, "binary-v1");

    std::map<std::string, ServedToolchain> served;
    served.emplace("fp-1", Witnessed(compiler, { headers.string() }));

    SECTION("an untouched machine is not stale")
    {
        // The steady state, and the one that runs on every heartbeat forever. It
        // spawns nothing at all: the stamp folds inputs recorded at survey time, so
        // this is a stat of the binary plus one per root.
        CHECK(StaleToolchains(served).empty());
    }

    SECTION("the compiler binary is upgraded in place")
    {
        // A distribution replacing `gcc`. The binary's size and mtime are what catch
        // it, and a longer body guarantees the size moved whatever the clock did.
        WriteFile(compiler, "binary-v2-which-is-longer");
        CHECK(StaleToolchains(served) == std::vector<std::string> { "fp-1" });
    }

    SECTION("a header appears under an include root, the compiler untouched")
    {
        // The Windows SDK case, and the reason a stamp over the binary alone would
        // not have been enough: an SDK update adds headers and never touches
        // `cl.exe`. The root's own mtime is what moves.
        //
        // The mtime is then set FORWARD explicitly rather than left to the write.
        // A system clock ticks about every 16 ms on Windows, so a header added
        // microseconds after the stamp was taken lands on the same timestamp and the
        // change is genuinely invisible -- a real property of an mtime-based stamp,
        // and one that would make this case pass or fail on how fast the machine is.
        WriteFile(headers / "new-header.h", "#pragma once");
        std::filesystem::last_write_time(headers, std::filesystem::last_write_time(headers) + std::chrono::seconds { 30 });
        CHECK(StaleToolchains(served) == std::vector<std::string> { "fp-1" });
    }

    SECTION("an operator's pinned identity is never reconsidered")
    {
        // `<fingerprint>=<compiler>` is never probed, so it has no witness and must
        // never grow one by inference. Pinning a digest by hand is how an operator
        // forces a fleet to agree while a machine is being repaired, and a node that
        // re-derived it would undo exactly that.
        std::map<std::string, ServedToolchain> pinned;
        pinned.emplace(
            "pinned",
            ServedToolchain { .compiler = compiler.string(), .label = {}, .family = {}, .witness = {}, .inputs = nullptr });
        WriteFile(compiler, "binary-v2-which-is-longer");
        CHECK(StaleToolchains(pinned).empty());
    }

    SECTION("a compiler that could not be stamped is never reported")
    {
        // An empty stamp means "this toolchain cannot be watched", not "it changed".
        // Read the other way it would report every heartbeat forever and send the
        // node into a re-survey loop it could never leave.
        std::map<std::string, ServedToolchain> unstampable;
        auto entry = Witnessed(compiler, {});

        // The witness EXISTS and carries no stamp, which is the state a probed
        // compiler this process cannot stat leaves behind. Written out rather than
        // reached by clearing a field, because the distinction from the pinned
        // section above is precisely which of the two is present at all.
        entry.witness =
            Cc::ToolchainEvidence { .compiler = compiler.string(), .banner = "cc 1.0", .roots = {}, .stamp = {} };
        unstampable.emplace("fp-1", std::move(entry));
        WriteFile(compiler, "binary-v2-which-is-longer");
        CHECK(StaleToolchains(unstampable).empty());
    }
}

TEST_CASE("NodeToolchains: a node serving nothing can still find a compiler again", "[node][toolchains]")
{
    // The way back, and the case a witness-driven recheck cannot reach on its own.
    // `StaleToolchains` only ever asks the toolchains this node is already serving,
    // so a toolchain that leaves the served set takes its evidence with it -- and a
    // node left serving nothing has no evidence at all. Without an unconditional
    // sweep it would sit there permanently, which flatly contradicts the promise the
    // rest of #238 makes: a compiler may come back with the next package, and a
    // routine upgrade must not remove a machine from the fleet for good.
    NodeConfig const cfg = Startable();
    SpawnScript runner;
    ScriptedToolchainHost host;
    ScopedStateDir const state;
    CapturingLogger logger;

    std::map<std::string, ServedToolchain> const nothing;

    SECTION("the cheap recheck cannot, and says so by doing nothing")
    {
        // Not a defect in `StaleToolchains` -- it is asked about an empty set and
        // correctly answers that nothing it was given has moved.
        FixedDiscovery discovery { { Cc::ToolchainCandidate { .compiler = "/usr/bin/g++", .layout = "usr" } } };
        auto const refreshed = RefreshToolchains(nothing, cfg, &discovery, runner, host, TestClock(), logger);

        CHECK_FALSE(refreshed.changed);
        CHECK(discovery.Calls() == 0);
    }

    SECTION("the sweep does")
    {
        FixedDiscovery discovery { { Cc::ToolchainCandidate { .compiler = "/usr/bin/g++", .layout = "usr" } } };
        auto const refreshed =
            RefreshToolchains(nothing, cfg, &discovery, runner, host, TestClock(), logger, RecheckDepth::Unconditional);

        CHECK(refreshed.changed);
        CHECK(refreshed.served.size() == 1);
        CHECK(discovery.Calls() == 1);
    }

    SECTION("and a sweep that finds the machine unchanged is not a change")
    {
        // It runs on a timer, so answering "changed" here would re-register every
        // worker in the fleet on that timer for no reason at all.
        FixedDiscovery discovery { { Cc::ToolchainCandidate { .compiler = "/usr/bin/g++", .layout = "usr" } } };
        auto const first =
            RefreshToolchains(nothing, cfg, &discovery, runner, host, TestClock(), logger, RecheckDepth::Unconditional);
        REQUIRE(first.changed);

        auto const again =
            RefreshToolchains(first.served, cfg, &discovery, runner, host, TestClock(), logger, RecheckDepth::Unconditional);
        CHECK_FALSE(again.changed);
        CHECK(again.served.empty());
    }

    SECTION("repointing a pinned fingerprint at another compiler is a change")
    {
        // **A wrong object under a correct key, which is the worst failure this
        // repository has a name for -- silent, stored and shared.**
        //
        // An operator's `<fingerprint>=<compiler>` is never probed, so it carries no
        // witness and can never be `stale`; and repointing one leaves the KEY set
        // identical. The short-circuit compared keys alone, so this survey ran, got
        // the right answer, and threw it away: the worker went on spawning the old
        // compiler under a fingerprint its operator had deliberately redefined, and
        // every client keying on that fingerprint got objects from a compiler it had
        // not keyed against.
        //
        // Pre-existing rather than introduced by #403 -- but unreachable until it,
        // because nothing could repoint a pin on a running worker. Making
        // `--toolchain` reloadable is what turned it into something an operator does
        // on purpose, in the middle of a working day.
        //
        // Discovery is deliberately empty: a pinned set is `OperatorNamed`, so the
        // machine is never searched and the two configurations differ in exactly one
        // thing -- which compiler the pin names.
        FixedDiscovery discovery { {} };

        auto pinnedTo = [&](std::string_view path) {
            auto pinned = cfg;
            pinned.toolchains = { std::format("pinned={}", path) };
            return pinned;
        };

        auto const before = pinnedTo("/usr/bin/g++");
        auto const first =
            RefreshToolchains(nothing, before, &discovery, runner, host, TestClock(), logger, RecheckDepth::Unconditional);
        REQUIRE(first.changed);
        REQUIRE(first.served.contains("pinned"));
        REQUIRE(first.served.at("pinned").compiler == "/usr/bin/g++");

        // The same key, a different program behind it.
        auto const after = pinnedTo("/usr/bin/clang++");

        auto const repointed = RefreshToolchains(
            first.served, after, &discovery, runner, host, TestClock(), logger, RecheckDepth::Unconditional);

        // Both halves. `changed` alone would pass a fix that reported the change and
        // handed back the old mapping, which is the same wrong object with a louder
        // log line.
        CHECK(repointed.changed);
        REQUIRE(repointed.served.contains("pinned"));
        CHECK(repointed.served.at("pinned").compiler == "/usr/bin/clang++");
    }

    SECTION("a machine that still has nothing stays serving nothing")
    {
        // `ResolveToolchains` refuses an empty result, which at startup is fatal and
        // here is an ordinary answer. The sweep must absorb that rather than report
        // a change it cannot describe.
        FixedDiscovery discovery { {} };
        auto const refreshed =
            RefreshToolchains(nothing, cfg, &discovery, runner, host, TestClock(), logger, RecheckDepth::Unconditional);

        CHECK_FALSE(refreshed.changed);
        CHECK(refreshed.served.empty());
    }
}

TEST_CASE("ClaimsReloadedBetween: the reload-to-resurvey join, which main.cpp cannot assert", "[node][toolchains]")
{
    using namespace Pace::Node;

    // #587. Both decisions either side of this were tested and the step CONNECTING
    // them was verified only by reading, because it was an expression in a file that
    // is in no test target. That is `PurgeExpired`'s shape: two correct halves and an
    // unasserted join, which is the part that decides whether a reload does anything.

    auto const withToolchains = [](std::vector<std::string> toolchains) {
        NodeConfig cfg;
        cfg.toolchains = std::move(toolchains);
        return std::make_shared<NodeConfig const>(cfg);
    };

    SECTION("no configuration file at all")
    {
        // Both null is the ordinary state of a worker started with no file, and it
        // reaches this every beat forever. It must be `No` rather than a crash and
        // rather than `Yes`.
        CHECK(ClaimsReloadedBetween(nullptr, nullptr) == ClaimsReloaded::No);
    }

    SECTION("one side missing is not a reload")
    {
        auto const cfg = withToolchains({ "/usr/bin/g++" });
        CHECK(ClaimsReloadedBetween(nullptr, cfg) == ClaimsReloaded::No);
        CHECK(ClaimsReloadedBetween(cfg, nullptr) == ClaimsReloaded::No);
    }

    SECTION("the same snapshot twice is not a reload")
    {
        // The steady state: no reload arrived, so `Current()` hands back the same
        // object it handed back last beat.
        auto const cfg = withToolchains({ "/usr/bin/g++" });
        CHECK(ClaimsReloadedBetween(cfg, cfg) == ClaimsReloaded::No);
    }

    SECTION("a reload that changed what this worker advertises")
    {
        // The case the whole path exists for: an operator edited `--toolchain`, which
        // moves no witness, so without this answer the change waits for the periodic
        // sweep -- a configuration saved, seen accepted, and doing nothing for up to
        // `sweepEveryBeats` heartbeats.
        CHECK(
            ClaimsReloadedBetween(withToolchains({ "/usr/bin/g++" }), withToolchains({ "/usr/bin/g++", "/usr/bin/clang++" }))
            == ClaimsReloaded::Yes);
    }

    SECTION("a reload that changed something this worker does NOT advertise")
    {
        // THE DISCRIMINATING CASE, and the only one that separates this function from
        // `previous != current`. Two DIFFERENT snapshots that agree about everything
        // advertised: a reload happened, and it bought nothing the fleet can act on.
        // Answering `Yes` here spends an include-tree walk -- minutes on a cold
        // machine -- to tell the scheduler nothing, which is what
        // `AdvertisedReloadableFlags` exists to prevent. A test suite without this
        // case passes with the content comparison deleted.
        auto previous = std::make_shared<NodeConfig>();
        previous->toolchains = { "/usr/bin/g++" };
        previous->logLevel = LogLevel::Info;
        auto current = std::make_shared<NodeConfig>(*previous);
        current->logLevel = LogLevel::Debug;

        REQUIRE(previous != current); // two objects, or this case asserts the one above
        CHECK(ClaimsReloadedBetween(previous, current) == ClaimsReloaded::No);
    }

    SECTION("and the join composes into the depth the heartbeat actually passes")
    {
        // The acceptance #587 asks for, spelled as the heartbeat spells it: a reload
        // that changed the claims causes a re-survey, and one that did not does not.
        // Asserted through the COMPOSITION rather than on `ClaimsReloadedBetween`
        // alone, because either half being right is what was already true.
        //
        // Beat 3 of a 45-beat sweep, so the cadence is NOT what makes the answer
        // `Unconditional` -- on a sweep beat both arms agree and the case would pass
        // with the join removed.
        constexpr std::uint64_t Beat = 3;
        constexpr std::uint64_t SweepEveryBeats = 45;
        static_assert(Beat % SweepEveryBeats != 0, "the cadence must not decide this");

        auto previous = std::make_shared<NodeConfig>();
        previous->toolchains = { "/usr/bin/g++" };

        auto changed = std::make_shared<NodeConfig>(*previous);
        changed->toolchains = { "/usr/bin/g++", "/usr/bin/clang++" };
        CHECK(RecheckDepthFor(ClaimsReloadedBetween(previous, changed), Beat, SweepEveryBeats)
              == RecheckDepth::Unconditional);

        auto unchanged = std::make_shared<NodeConfig>(*previous);
        unchanged->logLevel = LogLevel::Debug;
        CHECK(RecheckDepthFor(ClaimsReloadedBetween(previous, unchanged), Beat, SweepEveryBeats)
              == RecheckDepth::WhenEvidenceMoved);
    }
}

TEST_CASE("SurveyVoiceFor: only the timer sweep whispers", "[node][toolchains]")
{
    using namespace Pace::Node;

    // The case #993 is about: the unconditional sweep comes round on a timer and
    // finds the same compilers it found a quarter of an hour ago. It is the ONLY
    // combination that whispers, so it is asserted alone rather than as one of a set.
    CHECK(SurveyVoiceFor(ClaimsReloaded::No, RecheckDepth::Unconditional) == SurveyVoice::Routine);

    // An operator saved a file. Whatever the survey finds, they are watching for it --
    // and `RecheckDepth` cannot answer this on its own, because a reload and the timer
    // sweep BOTH arrive as `Unconditional`. That collapse is the whole reason this
    // function takes two arguments, so it is the assertion that matters most here.
    CHECK(SurveyVoiceFor(ClaimsReloaded::Yes, RecheckDepth::Unconditional) == SurveyVoice::Announce);

    // At this depth a survey runs only when a witness moved, so its existence means
    // the machine changed underneath the node.
    CHECK(SurveyVoiceFor(ClaimsReloaded::No, RecheckDepth::WhenEvidenceMoved) == SurveyVoice::Announce);
    CHECK(SurveyVoiceFor(ClaimsReloaded::Yes, RecheckDepth::WhenEvidenceMoved) == SurveyVoice::Announce);
}

TEST_CASE("NarrationLevel: quieting a survey must not quieten what it found", "[node][toolchains]")
{
    using namespace Pace::Node;

    CHECK(NarrationLevel(SurveyVoice::Announce) == Pace::LogLevel::Info);
    CHECK(NarrationLevel(SurveyVoice::Routine) == Pace::LogLevel::Debug);

    // The distinction this rests on: `Routine` lowers the NARRATION only. A toolchain
    // that changed, one no longer served, and a survey abandoned because the node is
    // stopping are EVENTS, and stay at Info under either voice. A test cannot read a
    // level off those sites, so this asserts the property that makes it checkable --
    // Routine is strictly quieter than Announce, and never silent.
    CHECK(NarrationLevel(SurveyVoice::Routine) < NarrationLevel(SurveyVoice::Announce));
    CHECK(NarrationLevel(SurveyVoice::Routine) >= Pace::LogLevel::Debug);
}

TEST_CASE("NodeToolchains: an empty survey says WHICH of the two empties it is", "[node][toolchains]")
{
    // **#1060.** `toolchains.empty()` answered one question for two opposite machines:
    // one whose every compiler RAN and was refused -- a configuration error, correctly
    // fatal -- and one whose every compiler could not be ASKED, which may be over by
    // the next heartbeat. Both exited the daemon with `ExitUsage`, and the searched
    // machine was told "found no compiler on this machine" while holding compilers it
    // could not spawn.
    //
    // The assertion is what DISTINGUISHES them, and it has to be: both refuse, both
    // serve nothing, both log an error, and a case asserting any of that passes under
    // the bug. This is the argument "Cancelled must not read as NothingToServe" makes
    // three cases up, for a third state.
    NodeConfig const cfg = Startable();
    ScriptedToolchainHost host;
    ScopedStateDir const state;

    SECTION("every candidate could not be asked, so the node is not misconfigured")
    {
        FixedDiscovery discovery { { Candidate("/opt/a/g++"), Candidate("/opt/b/clang++") } };
        SpawnScript runner;
        runner.Unspawnable("/opt/a/g++").Unspawnable("/opt/b/clang++");
        CapturingLogger logger;

        auto const discovered = DiscoverToolchainEntries(cfg, &discovery, runner, logger);
        REQUIRE(discovered.has_value());
        auto const surveyed =
            FingerprintToolchains(Unwrap(discovered), runner, host, TestClock(), logger, std::stop_token {});

        CHECK(surveyed.outcome == SurveyOutcome::NoneCouldBeAsked);
        CHECK(surveyed.served.empty());

        // The sentence that was false: compilers WERE found, and telling this operator
        // to install one sends them to fix something that is not broken.
        CHECK_FALSE(Logged(logger, "found no compiler on this machine"));
        // And it is not the startup refusal, whose presence is what makes the node exit.
        CHECK_FALSE(Logged(logger, "no toolchain to serve: "));
    }

    SECTION("every candidate ran and was refused, which stays fatal")
    {
        // `Speechless` spawns and says nothing, which is a driver this build cannot
        // identify -- an ANSWER, and a configuration error that will still be there
        // next beat.
        FixedDiscovery discovery { { Candidate("/opt/a/g++"), Candidate("/opt/b/clang++") } };
        SpawnScript runner;
        runner.Speechless("/opt/a/g++").Speechless("/opt/b/clang++");
        CapturingLogger logger;

        auto const discovered = DiscoverToolchainEntries(cfg, &discovery, runner, logger);
        REQUIRE(discovered.has_value());
        auto const surveyed =
            FingerprintToolchains(Unwrap(discovered), runner, host, TestClock(), logger, std::stop_token {});

        CHECK(surveyed.outcome == SurveyOutcome::NothingToServe);
        CHECK(surveyed.served.empty());
        CHECK(Logged(logger, "no toolchain to serve"));
    }

    SECTION("a probe that never ran is the OTHER transient route, one layer down")
    {
        // `Unprobeable` spawns for the banner and fails the include probe, which is
        // `Cc::IdentityDefect::UnrunProbe` -- documented as transient by nature, and
        // the reason the classification reads the DEFECT rather than counting drops
        // at one site. `CanSpawn` is happy here, so this cannot reach the discovery
        // counter at all.
        FixedDiscovery discovery { { Candidate("/opt/a/g++") } };
        SpawnScript runner;
        runner.Unprobeable("/opt/a/g++");
        CapturingLogger logger;

        auto const discovered = DiscoverToolchainEntries(cfg, &discovery, runner, logger);
        REQUIRE(discovered.has_value());
        REQUIRE_FALSE(Unwrap(discovered).entries.empty()); // it DID spawn; the drop is later
        auto const surveyed =
            FingerprintToolchains(Unwrap(discovered), runner, host, TestClock(), logger, std::stop_token {});

        CHECK(surveyed.outcome == SurveyOutcome::NoneCouldBeAsked);
    }

    SECTION("one transient and one decided departure stays fatal")
    {
        // The transient half does not excuse the decided half: this machine has a real
        // defect an operator must fix, so retrying forever would hide it.
        FixedDiscovery discovery { { Candidate("/opt/a/g++"), Candidate("/opt/b/clang++") } };
        SpawnScript runner;
        runner.Unspawnable("/opt/a/g++").Speechless("/opt/b/clang++");
        CapturingLogger logger;

        auto const discovered = DiscoverToolchainEntries(cfg, &discovery, runner, logger);
        REQUIRE(discovered.has_value());
        auto const surveyed =
            FingerprintToolchains(Unwrap(discovered), runner, host, TestClock(), logger, std::stop_token {});

        CHECK(surveyed.outcome == SurveyOutcome::NothingToServe);
    }

    SECTION("a mixed machine is unchanged: it serves what it has")
    {
        FixedDiscovery discovery { { Candidate("/opt/a/g++"), Candidate("/opt/b/clang++") } };
        SpawnScript runner;
        runner.Unspawnable("/opt/b/clang++");
        CapturingLogger logger;

        auto const discovered = DiscoverToolchainEntries(cfg, &discovery, runner, logger);
        REQUIRE(discovered.has_value());
        auto const surveyed =
            FingerprintToolchains(Unwrap(discovered), runner, host, TestClock(), logger, std::stop_token {});

        CHECK(surveyed.outcome == SurveyOutcome::Served);
        CHECK(surveyed.served.size() == 1);
    }
}

TEST_CASE("NodeToolchains: the two empty surveys do not report the same outcome", "[node][toolchains]")
{
    // The discrimination stated as its own property, because the sections above could
    // all be satisfied by a build that answered `NoneCouldBeAsked` for BOTH -- each
    // asserts one arm, and neither can see the collapse the ticket is about. Here the
    // two runs differ in nothing but what the compilers DO, and the outcomes are
    // compared to each other rather than to a constant.
    NodeConfig const cfg = Startable();
    ScriptedToolchainHost host;
    ScopedStateDir const state;

    auto surveyWith = [&](auto&& program) {
        FixedDiscovery discovery { { Candidate("/opt/a/g++") } };
        SpawnScript runner;
        program(runner);
        CapturingLogger logger;
        auto const discovered = DiscoverToolchainEntries(cfg, &discovery, runner, logger);
        REQUIRE(discovered.has_value());
        return FingerprintToolchains(Unwrap(discovered), runner, host, TestClock(), logger, std::stop_token {}).outcome;
    };

    auto const unaskable = surveyWith([](SpawnScript& r) { r.Unspawnable("/opt/a/g++"); });
    auto const refused = surveyWith([](SpawnScript& r) { r.Speechless("/opt/a/g++"); });

    CHECK(unaskable != refused);
    CHECK(unaskable == SurveyOutcome::NoneCouldBeAsked);
    CHECK(refused == SurveyOutcome::NothingToServe);
}
