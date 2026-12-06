// SPDX-License-Identifier: Apache-2.0
#include "ArgumentDenials.hpp"
#include "CmdLine.hpp"
#include "CompileJob.hpp"
#include "StubObjectTestSupport.hpp"

#include <Pace/Protocol/NodeConditionWire.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <latch>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <tests/ScratchPath.hpp>
#include <tests/Unwrap.hpp>

using namespace Pace::Cc;
using Pace::Testing::ScratchDirectory;
using Pace::Testing::Unwrap;

namespace
{

/// A process runner that records the argv it was handed and writes a canned
/// object, so a job can be driven to completion without a compiler installed.
class ScriptedRunner final: public IProcessRunner
{
  public:
    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        return RunCaptureSplit(argv);
    }

    CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        _argv.assign(argv.begin(), argv.end());
        // Before the stub object is written, so an observer sees exactly what the WORKER
        // created rather than what this fake added. The scratch directory is removed
        // when `Run` returns, so a test that looked afterwards would find nothing and
        // pass whatever the worker had done.
        if (_onSpawn)
            _onSpawn();
        if (_exitCode == 0 && _writeObject)
        {
            Test::WriteStubObject(_argv);
        }
        return CompileRun {
            .exitCode = _exitCode, .out = _stdoutText, .err = _stderrText, .peakMemoryBytes = _peak, .killed = _killed
        };
    }

    [[nodiscard]] std::vector<std::string> const& Argv() const noexcept
    {
        return _argv;
    }

    /// Script the next run. Setters rather than public fields, which clang-tidy's
    /// non-private-member rule requires of a class with any private state.
    void ScriptExit(int code) noexcept
    {
        _exitCode = code;
    }
    void ScriptNoObject() noexcept
    {
        _writeObject = false;
    }
    void ScriptStderr(std::string text)
    {
        _stderrText = std::move(text);
    }
    /// Script the next run as ended by `SIGKILL`, for @p cause, as the process runner reports one.
    /// @param cause Why it was killed.
    void ScriptKilled(Pace::Platform::CompileKill cause) noexcept
    {
        _exitCode = 137;
        _killed = cause;
    }
    /// Script the peak the next run reports.
    /// @param bytes The peak.
    void ScriptPeak(std::uint64_t bytes) noexcept
    {
        _peak = bytes;
    }
    /// Look at the world at the moment the compiler would have been spawned.
    ///
    /// The only point at which what the worker WROTE is observable: `ScratchGuard`
    /// removes the directory however `Run` returns, so a test inspecting the filesystem
    /// afterwards finds an empty parent and passes regardless.
    /// @param observer Called with no arguments, before the stub object is written.
    void ScriptOnSpawn(std::function<void()> observer)
    {
        _onSpawn = std::move(observer);
    }

  private:
    int _exitCode { 0 };
    bool _writeObject { true };
    std::string _stdoutText;
    std::string _stderrText;
    std::vector<std::string> _argv;
    std::function<void()> _onSpawn;
    std::optional<std::uint64_t> _peak;
    std::optional<Pace::Platform::CompileKill> _killed;
};

/// A runner that echoes each invocation's own SOURCE back as its object, and does
/// not return until `Overlap` of them are inside it at once.
///
/// Both halves are the test. The echo makes "this job got another job's bytes"
/// visible, where a canned object would look identical either way. The barrier
/// makes the overlap a fact rather than a hope -- a race reproduced by timing is a
/// test that passes on the machine that has the bug.
class OverlappingEchoRunner final: public IProcessRunner
{
  public:
    static constexpr std::size_t Overlap = 2;

    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        return RunCaptureSplit(argv);
    }

    CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        // argv is [compiler, ...args, "-c", <source>, "-o<object>"].
        std::string source;
        std::string object;
        for (auto const& arg: argv)
        {
            if (arg.starts_with("-o") && arg.size() > 2)
                object = arg.substr(2);
            else if (arg.ends_with(".cpp"))
                source = arg;
        }

        // Everyone waits until every job has written its source, so a shared scratch
        // directory has certainly been shared by the time anything is read back.
        {
            auto guard = std::unique_lock { _mutex };
            ++_inside;
            _changed.notify_all();
            // Bounded, and it says what it waited for: the other job reaching the
            // compiler. Unbounded here would hang the suite rather than fail it.
            (void) _changed.wait_for(guard, std::chrono::seconds { 5 }, [this] { return _inside >= Overlap; });
        }

        // Sized and read in one go rather than through `istreambuf_iterator`, for
        // the reason `CompileJob.cpp` already records: GCC at -O3 inlines that
        // iterator's `sgetc` and reports a potential null dereference inside
        // libstdc++'s own `streambuf`, which `-Werror` turns into a failed build on
        // one compiler only. Invisible under the debug preset this was written
        // against.
        std::ifstream in { source, std::ios::binary | std::ios::ate };
        auto const size = in.tellg();
        std::string text;
        if (size > 0)
        {
            text.resize(static_cast<std::size_t>(size));
            in.seekg(0, std::ios::beg);
            in.read(text.data(), size);
        }
        std::ofstream { object, std::ios::binary } << text;
        return CompileRun { .exitCode = 0, .out = {}, .err = {} };
    }

    /// Rearm for the next pair. Called from the test thread with nothing inside.
    void NextRound()
    {
        auto const guard = std::scoped_lock { _mutex };
        _inside = 0;
    }

  private:
    std::mutex _mutex;
    std::condition_variable _changed;
    std::size_t _inside { 0 };
};

/// A scratch root that cleans itself up.

[[nodiscard]] CompileJob Job(std::vector<std::string> args = { "-O2" })
{
    return CompileJob { .fingerprint = "gcc-13",
                        .args = std::move(args),
                        .preprocessed = "int main() { return 0; }",
                        .sourceName = "a.cpp",
                        .compileDir = {},
                        .compileDirReplacement = {},
                        .sourceRoot = {},
                        .sourceRootReplacement = {} };
}

} // namespace

TEST_CASE("A worker takes its compiler from its own configuration, never from the job", "[compile-job]")
{
    // The single most important property here. A job that could name its own
    // compiler would let anyone who can reach the port run an arbitrary program --
    // not a hardening detail, but the difference between a build accelerator and a
    // remote shell.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    REQUIRE(jobs.Run(Job()).has_value());
    REQUIRE_FALSE(runner.Argv().empty());
    CHECK(runner.Argv().front() == "/opt/real/g++");
}

TEST_CASE("An unknown fingerprint is refused, never served with a default", "[compile-job]")
{
    // The scheduler should not have sent it, but a client that reached this port
    // directly did not go through scheduling at all.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.fingerprint = "clang-19";
    auto const result = jobs.Run(job);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == JobRefusal::UnknownFingerprint);
    // Nothing was spawned.
    CHECK(runner.Argv().empty());
}

TEST_CASE("A worker with no toolchains serves nothing", "[compile-job]")
{
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), {}, ToolchainSurvey::Completed() };
    CHECK(jobs.Run(Job()).error() == JobRefusal::UnknownFingerprint);
    CHECK(jobs.Fingerprints().empty());
}

TEST_CASE("A worker still surveying refuses by name, not as an unknown fingerprint", "[compile-job]")
{
    // The case above and this one hold the SAME empty map, and that is the point:
    // nothing about the map distinguishes "this machine serves nothing" from "this
    // machine has not been asked yet", so a test that only checked the empty case
    // would pass under either answer. A node serves its cache tier while it walks its
    // include trees (#365, over 300 s on a cold Windows runner per #354), so a client
    // reaching the compile port during that window is a real state and not a
    // hypothetical.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), {}, ToolchainSurvey::InFlight() };

    auto const refused = jobs.Run(Job());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == JobRefusal::ToolchainSurveyInFlight);
    // Refused before anything was spawned, and before a scratch directory was made:
    // a worker that has not been surveyed cannot know which program to run.
    CHECK(runner.Argv().empty());

    // And the survey ARRIVING is what ends it -- the same call the heartbeat's
    // re-survey makes, so there is one way into the serving state rather than two.
    jobs.ReplaceToolchains({ { "gcc-13", "/opt/real/g++" } });
    REQUIRE(jobs.Run(Job()).has_value());
    REQUIRE_FALSE(runner.Argv().empty());
    CHECK(runner.Argv().front() == "/opt/real/g++");
}

TEST_CASE("A survey that answers with nothing is not a survey in flight", "[compile-job]")
{
    // The other direction, and the one an operator meets on a machine whose only
    // compiler was uninstalled: surveyed, serving nothing. It must NOT keep reporting
    // "still starting" forever -- that is a node that never becomes diagnosable.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), {}, ToolchainSurvey::InFlight() };
    jobs.ReplaceToolchains({});

    auto const refused = jobs.Run(Job());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == JobRefusal::UnknownFingerprint);
}

TEST_CASE("An argument the worker's allowlist does not admit is refused", "[compile-job]")
{
    // Checked again on the receiving side, against an allowlist. The client's filter
    // protects an honest client from dispatching something that would not work; this
    // one protects the worker from a client that is not honest. Trusting the client's
    // check would mean the worker is secured by code running on the caller's machine.
    //
    // The program-invoking options are the reason the check is an allowlist and not a
    // denylist (issue #240): `-wrapper` runs an arbitrary program, `-fplugin=` and
    // `-Xclang -load` load code, and NONE carries a path separator, so the old shape
    // filter admitted every one. `-fplugin=/tmp/evil.so` and `-IC:\x` are the
    // path-shaped classics the denylist did catch, kept here so the allowlist is shown
    // to be a superset rather than a replacement that lost ground.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    for (auto const& hostile: { "-wrapper",
                                "-fplugin=evil",
                                "-fplugin=/tmp/evil.so",
                                "-Xclang",
                                "-Wa,--defsym,x=1",
                                "-specs=evil",
                                "@/tmp/args.rsp",
                                "--sysroot=/",
                                R"(-IC:\x)" })
    {
        INFO("argument " << hostile);
        auto const result = jobs.Run(Job({ std::string { hostile } }));
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error() == JobRefusal::RejectedArgument);
        // The refusal names the offending flag, so a client's local fallback can say
        // which argument the fleet would not take rather than only that one existed.
        CHECK(result.error().detail.contains(hostile));
    }
    CHECK(runner.Argv().empty()); // nothing was ever spawned
}

TEST_CASE("The worker decides where a byte lands, whatever the client asked to call it", "[compile-job]")
{
    // The client now names its file, so this string genuinely arrives over a socket
    // and becomes a path -- where before it was a theoretical defence for a field
    // nothing encoded. What it may decide is the NAME; what it may never decide is
    // the directory.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.sourceName = "../../../etc/passwd.cpp";

    // Everything the worker created, captured while the directory still exists:
    // `ScratchGuard` removes it however `Run` returns, so a test looking afterwards
    // finds an empty parent and passes whatever happened.
    std::vector<std::string> created;
    runner.ScriptOnSpawn([&] {
        for (auto const& entry: std::filesystem::recursive_directory_iterator { scratch.Path() })
            created.push_back(std::filesystem::weakly_canonical(entry.path()).generic_string());
    });

    REQUIRE(jobs.Run(job).has_value());

    auto const root = std::filesystem::weakly_canonical(scratch.Path()).generic_string();

    // **What the worker WROTE, which is the guarantee.** Every path it created lies
    // under its own scratch root and carries no parent-directory segment that could
    // take one back out. This is the assertion the invariant is about: the client may
    // decide a NAME, and may never decide a directory.
    REQUIRE_FALSE(created.empty());
    for (auto const& path: created)
    {
        INFO("created: " << path);
        CHECK(path.starts_with(root));
        CHECK_FALSE(path.contains(".."));
    }

    // And the traversal target does not exist, which is the same statement said the
    // other way round -- a check that would still pass if the worker had created
    // nothing at all, which is why it stands beside the one above rather than instead
    // of it.
    CHECK_FALSE(std::filesystem::exists(std::filesystem::path { root }.parent_path().parent_path() / "etc" / "passwd.cpp"));

    // **The paths on the command line, told apart from the strings on it.** An operand
    // is a path the compiler opens; a `-fdebug-prefix-map` rule's right-hand side is a
    // string it records, and since #660 that side carries the client's own spelling --
    // `../../../etc/passwd.cpp` and all. The two are not the same kind of thing, and a
    // blanket "no argv entry contains `..`" cannot tell them apart: it passed before
    // #660 only because nothing yet put a client-sent string on the line.
    for (auto const& arg: runner.Argv())
    {
        INFO("argv entry: " << arg);
        auto const rule = arg.starts_with("-fdebug-prefix-map=");
        if (!rule)
        {
            CHECK_FALSE(arg.contains(".."));
            if (arg.contains("passwd"))
                CHECK(std::filesystem::weakly_canonical(arg).generic_string().starts_with(root));
            continue;
        }

        // The rule's LEFT-hand side is the path the compiler matches, and the worker
        // derives it from its own scratch. Only the right-hand side is the client's.
        auto const body = std::string_view { arg }.substr(std::string_view { "-fdebug-prefix-map=" }.size());
        auto const split = body.find('=');
        REQUIRE(split != std::string_view::npos);
        auto const from = body.substr(0, split);
        INFO("rule <from>: " << from);
        CHECK_FALSE(from.contains(".."));
        CHECK(std::filesystem::weakly_canonical(from).generic_string().starts_with(root));
    }
}

TEST_CASE("A dispatched object records the client's source spelling, not the worker's scratch",
          "[compile-job][prefix-map][source-name]")
{
    // **[#660](https://github.com/LASTRADA-Software/pace/issues/660).** clang takes
    // `DW_AT_name` from the input file path, so a dispatched object recorded
    // `<scratch>/job-N/tu.cpp` -- a directory on no developer's machine, and one whose
    // counter advances between two dispatches of the SAME translation unit, giving two
    // byte-differing objects under one cache key. gcc is unaffected: it takes the name
    // from the `#line` marker and already records what a local compile does.
    //
    // Measured on clang 22.1.8 and gcc 16.2.1, ELF, `readelf --debug-dump=info`: with
    // this rule the recorded name is the client's spelling exactly, and two dispatches
    // under different job numbers produce byte-identical objects. Unmapped they differ
    // at byte 280.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.sourceName = "../../src/Widget.cpp";
    // A build that also asked for a compilation-directory mapping, because the ORDER
    // against that rule is what this case is here to pin and there is nothing to order
    // against without it.
    job.compileDir = "/home/ci/build";
    job.compileDirReplacement = ".";
    REQUIRE(jobs.Run(job).has_value());

    auto const& argv = runner.Argv();
    auto const rule = std::ranges::find_if(argv, [](std::string const& a) {
        return a.starts_with("-fdebug-prefix-map=") && a.ends_with("=../../src/Widget.cpp");
    });
    REQUIRE(rule != argv.end());

    // **The WHOLE path is mapped, not the directory**, which is the narrowest rule that
    // works: it matches exactly one path, so it cannot reach `DW_AT_comp_dir` or
    // anything else, and it survives `SafeSourceName` having renamed the scratch file.
    // The left-hand side is therefore the input operand, byte for byte.
    auto const input =
        std::ranges::find_if(argv, [](std::string const& a) { return a.ends_with("Widget.cpp") && !a.starts_with("-"); });
    REQUIRE(input != argv.end());
    CHECK(*rule == std::format("-fdebug-prefix-map={}=../../src/Widget.cpp", *input));

    // **LAST, and the order is what makes it work at all.** Both drivers honour the last
    // matching rule, and the worker's own directory rule matches the scratch path
    // whenever the scratch root lies under it. Measured on clang 22.1.8 with both rules
    // present: this one FIRST gives `./scratch/job-7/tu.cpp`, still broken; this one
    // LAST gives `../src/tu.cpp` with `DW_AT_comp_dir` still `.`.
    CHECK(rule > std::ranges::find_if(
              argv, [](std::string const& a) { return a.starts_with("-fdebug-prefix-map=") && a.ends_with("=."); }));
}

TEST_CASE("A source name no rule can spell emits no rule, and the compile still runs",
          "[compile-job][prefix-map][source-name]")
{
    // **The asymmetry that justifies two rule builders, asserted.** `WorkerPrefixMapRules`
    // REFUSES a value it cannot spell, because it is honouring a mapping the client asked
    // for and silently skipping it returns an object whose compilation directory
    // disagrees with a locally built one -- #506 itself. `WorkerSourceNameRule` emits
    // NOTHING, because nothing asked for it: it repairs a name this worker's own scratch
    // layout put into the object, and a source file with a space in its name is
    // completely ordinary. Refusing those would stop distributing them to improve a debug
    // record.
    //
    // Untested, a later refactor routing this through the refusing path leaves every
    // other case green while the fleet quietly stops distributing whole translation
    // units.
    auto const unspellable = GENERATE(as<std::string> {},
                                      "../src/my file.cpp",   // a space: cannot go on a command line
                                      "../src/a=b.cpp",       // the rule's own separator, read differently by two drivers
                                      "../src/tab\there.cpp", // control characters
                                      "../src/quote\".cpp");
    INFO("source name: " << unspellable);

    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.sourceName = unspellable;

    // It COMPILES -- the assertion this case exists for.
    REQUIRE(jobs.Run(job).has_value());

    // And no rule was invented for it. Checked by `<from>`, because a build asking for a
    // compilation-directory mapping would legitimately put other rules on this line;
    // this job asks for none, so the source rule is the only one that could appear.
    CHECK(std::ranges::none_of(runner.Argv(), [](std::string const& a) { return a.starts_with("-fdebug-prefix-map="); }));

    // The control, so this cannot pass because the rule is never emitted at all: the
    // same job with a spellable name gets one.
    job.sourceName = "../src/ordinary.cpp";
    REQUIRE(jobs.Run(job).has_value());
    CHECK(std::ranges::any_of(runner.Argv(), [](std::string const& a) {
        return a.starts_with("-fdebug-prefix-map=") && a.ends_with("=../src/ordinary.cpp");
    }));
}

TEST_CASE("A worker whose driver has no path-mapping switch still compiles", "[compile-job][prefix-map][source-name]")
{
    // The same policy reached the other way, and it is why this is not a refusal: `cl`
    // has no path-map switch and clang-cl's CodeView records are not remapped by one, so
    // the row is GNU-only. An MSVC worker therefore records its own scratch path and
    // that is an accepted residual -- refusing instead would stop MSVC distributing
    // anything at all, to improve a debug record on the platform where it cannot be
    // improved.
    //
    // Driven at the function rather than through `Run`, because which family a worker
    // has is its `--toolchain`, not something a job can vary.
    CHECK_FALSE(WorkerSourceNameRule("/scratch/job-1/tu.cpp", "../src/tu.cpp", DriverFamily::Msvc).has_value());
    CHECK_FALSE(WorkerSourceNameRule("/scratch/job-1/tu.cpp", "../src/tu.cpp", DriverFamily::None).has_value());

    // The control: the family that HAS a row gets a rule, so this cannot pass by the
    // function returning nothing for everything.
    CHECK(WorkerSourceNameRule("/scratch/job-1/tu.cpp", "../src/tu.cpp", DriverFamily::Gnu).has_value());
}

TEST_CASE("A scratch root no mapping rule can name is reported once, and the report agrees with the rule builder",
          "[compile-job][prefix-map][source-name][scratch-root]")
{
    // #810. `WorkerSourceNameRule` skips a left-hand side it cannot spell, which is
    // right for the CLIENT's half and silent for the WORKER's: the scratch root is
    // chosen once at startup, so a root carrying a space makes EVERY rule on that
    // worker unspellable and every dispatched object goes back to recording
    // `<scratch>/job-N/<name>` -- the #660 defect, restored, with nothing counting it.
    //
    // The two assertions are PAIRED on purpose. A warning that fires where the rule
    // builder is perfectly happy is noise; silence where the builder skips is the
    // defect. Asserting only one of them passes under a predicate that answers
    // constantly, which is what this whole family of tickets keeps producing.
    auto const jobPath = [](std::string_view root) {
        return std::format("{}/job-1/tu.cpp", root);
    };

    SECTION("an ordinary root says nothing, and its rules are built")
    {
        CHECK(ScratchRootMappingWarnings("/tmp/pace-node/0").empty());
        CHECK(WorkerSourceNameRule(jobPath("/tmp/pace-node/0"), "../src/tu.cpp", DriverFamily::Gnu).has_value());
    }

    SECTION("a root that cannot be spelled is named, and its rules are not built")
    {
        // A space is the reachable one -- `/Users/john doe/...` is an ordinary macOS
        // home -- and `=` is the rule's own separator, which the two drivers cut at
        // opposite ends.
        auto const root = GENERATE(
            as<std::string> {}, "/Users/john doe/tmp/pace-node/0", "/tmp/a=b/pace-node/0", "/tmp/tab\there/pace-node/0");
        INFO("scratch root: " << root);

        auto const warnings = ScratchRootMappingWarnings(root);
        REQUIRE(warnings.size() == 1);
        // WHICH root and WHICH flag, or the sentence sends an operator looking for a
        // setting it never names. The flag is read out of the table the rule is built
        // from rather than restated here.
        CHECK(warnings.front().contains(root));
        CHECK(warnings.front().contains("-fdebug-prefix-map"));

        // The pairing: exactly the roots that are reported are the roots whose rules
        // are silently skipped.
        CHECK_FALSE(WorkerSourceNameRule(jobPath(root), "../src/tu.cpp", DriverFamily::Gnu).has_value());
    }

    SECTION("a root the tail pushes past the ceiling is reported, though the root itself fits")
    {
        // The reason the question is asked about `<root>/job-<n>/<name>` and not about
        // the root: a root a few bytes under the length ceiling is spellable while
        // every path built beneath it is not. Checking the root alone would answer
        // `fine` for a worker on which every rule is skipped -- an instrument reporting
        // on something other than its subject.
        auto const root = "/" + std::string(4090, 'a');
        REQUIRE(root.size() < 4096);
        CHECK(ScratchRootMappingWarnings(root).size() == 1);
        CHECK_FALSE(WorkerSourceNameRule(jobPath(root), "../src/tu.cpp", DriverFamily::Gnu).has_value());
    }

    SECTION("everything the worker appends to a good root is spellable")
    {
        // The claim `LongestScratchSourcePath` rests on, pinned rather than left as a
        // reading of two alphabets: the job counter and `SafeSourceName`'s output are
        // drawn from a strict subset of the rule alphabet, so the ROOT is the only
        // thing that can make the SHAPE unspellable. Driven through a client name that
        // is itself hostile, since that is what `SafeSourceName` is for.
        constexpr std::string_view Root = "/tmp/pace-node/0";
        auto const path = std::format("{}/job-18446744073709551615/{}", Root, SafeSourceName("../src/my file.cpp"));
        CHECK(ScratchRootMappingWarnings(Root).empty());
        CHECK(WorkerSourceNameRule(path, "../src/tu.cpp", DriverFamily::Gnu).has_value());
    }

    SECTION("no root is nothing to say")
    {
        // Not reachable from a claimed root; asserted because the alternative -- a
        // sentence naming an empty path -- would send an operator hunting for a
        // setting that is not the fault.
        CHECK(ScratchRootMappingWarnings("").empty());
    }
}

TEST_CASE("Two dispatches of one translation unit record the same source name", "[compile-job][prefix-map][source-name]")
{
    // The ticket's second consequence, which is the one that matters: the scratch
    // directory carries a per-job counter, so before #660 two dispatches of the same
    // translation unit to the same worker produced objects differing in their recorded
    // name -- stored under one cache key, so which bytes won was a race and a rebuild
    // that ought to be a no-op was not.
    //
    // It falls out of the rule above rather than needing a mechanism of its own:
    // mapping the scratch path away removes `job-N` from the recorded name entirely.
    // Asserted on the RULE rather than by comparing objects, which is this repository's
    // standing instruction -- every MSVC driver stamps the clock into the COFF header,
    // so a byte comparison reports a wrong object on every hit.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.sourceName = "../../src/Widget.cpp";

    auto const recordedNameOf = [&](std::vector<std::string> const& argv) {
        auto const rule =
            std::ranges::find_if(argv, [](std::string const& a) { return a.starts_with("-fdebug-prefix-map="); });
        REQUIRE(rule != argv.end());
        return rule->substr(rule->find_last_of('=') + 1);
    };

    REQUIRE(jobs.Run(job).has_value());
    auto const first = runner.Argv();
    REQUIRE(jobs.Run(job).has_value());
    auto const second = runner.Argv();

    // The counter DID advance, or this case proves nothing: two runs that happened to
    // share a scratch directory would agree for the wrong reason.
    auto const scratchOf = [](std::vector<std::string> const& argv) {
        auto const input = std::ranges::find_if(
            argv, [](std::string const& a) { return a.ends_with("Widget.cpp") && !a.starts_with("-"); });
        REQUIRE(input != argv.end());
        return std::filesystem::path { *input }.parent_path().filename().string();
    };
    REQUIRE(scratchOf(first) != scratchOf(second));

    CHECK(recordedNameOf(first) == recordedNameOf(second));
    CHECK(recordedNameOf(first) == "../../src/Widget.cpp");
}

TEST_CASE("The worker gives its scratch file the name the client asked for", "[compile-job]")
{
    // A compiler records the name of the file it was handed, so a worker that
    // invents one produces an object differing from a locally compiled one in that
    // name and nothing else -- seven bytes on clang-cl, and the reason this travels
    // at all.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.sourceName = "Widget.cpp";
    REQUIRE(jobs.Run(job).has_value());

    CHECK(std::ranges::any_of(runner.Argv(), [](std::string const& a) { return a.ends_with("Widget.cpp"); }));
}

TEST_CASE("A successful compile returns the object the compiler wrote", "[compile-job]")
{
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto const result = jobs.Run(Job());
    REQUIRE(result.has_value());
    CHECK(result->exitCode == 0);
    CHECK(std::string(reinterpret_cast<char const*>(result->object.data()), result->object.size()) == "OBJECT");
}

TEST_CASE("A failing compile returns its diagnostics and no object", "[compile-job]")
{
    // The compiler RAN and rejected the code. That is the client's answer, and it
    // must be distinguishable from the worker being broken.
    ScriptedRunner runner;
    runner.ScriptExit(1);
    runner.ScriptStderr("error: no");
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto const result = jobs.Run(Job());
    REQUIRE(result.has_value());
    CHECK(result->exitCode == 1);
    CHECK(result->stderrText == "error: no");
    CHECK(result->object.empty());
}

TEST_CASE("A compiler that cannot be spawned is not a failed compile", "[compile-job]")
{
    // The client must be able to tell "this worker is broken" from "your code does
    // not compile", because only the second is its answer -- and the first should
    // send the job somewhere else rather than fail the build.
    ScriptedRunner runner;
    runner.ScriptExit(-1);
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto const result = jobs.Run(Job());
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == JobRefusal::SpawnFailed);
}

TEST_CASE("A compiler claiming success but writing nothing is refused", "[compile-job]")
{
    // Returned as an empty object, the client would write it to disk and cache it.
    ScriptedRunner runner;
    runner.ScriptNoObject();
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    auto const result = jobs.Run(Job());
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == JobRefusal::ScratchUnavailable);
}

TEST_CASE("Each job gets its own scratch directory, and it is removed", "[compile-job]")
{
    // A worker leaking a directory per job fills its disk during a long build.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

    REQUIRE(jobs.Run(Job()).has_value());
    auto const first = runner.Argv();
    REQUIRE(jobs.Run(Job()).has_value());
    CHECK(first != runner.Argv()); // a different scratch path each time

    CHECK(std::filesystem::is_empty(scratch.Path()));
}

TEST_CASE("SafeSourceName keeps a name that is one, and replaces every name that is not", "[compile-job]")
{
    // Kept: an ordinary base name with a known extension.
    CHECK(SafeSourceName("a.cpp") == "a.cpp");
    CHECK(SafeSourceName("Widget.cc") == "Widget.cc");
    CHECK(SafeSourceName("legacy_module-2.c") == "legacy_module-2.c");

    // One component only, in either separator style, so nothing decides a directory.
    CHECK(SafeSourceName("../../../etc/passwd.cpp") == "passwd.cpp");
    CHECK(SafeSourceName("..\\..\\windows\\system32\\evil.cpp") == "evil.cpp");
    CHECK(SafeSourceName("/absolute/a.cpp") == "a.cpp");
    // A colon counts as a separator: `C:a.cpp` is drive-relative on a Windows worker.
    CHECK(SafeSourceName("C:a.cpp") == "a.cpp");
    // And a name that is nothing BUT an escape has nothing left to keep.
    CHECK(SafeSourceName("..") == "tu.cpp");
    CHECK(SafeSourceName("../..") == "tu.cpp");

    // An unrecognised extension becomes the common case rather than reaching a
    // compiler's command line.
    CHECK(SafeSourceName("a.exe") == "a.cpp");
    CHECK(SafeSourceName("a") == "a.cpp");
    CHECK(SafeSourceName("") == "tu.cpp");

    // A stem that is not an allow-listed shape is replaced whole, so nothing a
    // shell or a compiler treats specially survives.
    CHECK(SafeSourceName("a.cpp; rm -rf /") == "tu.cpp");
    CHECK(SafeSourceName("a b.cpp") == "tu.cpp");
    CHECK(SafeSourceName("$(whoami).cpp") == "tu.cpp");
    CHECK(SafeSourceName(".hidden.cpp") == "tu.cpp");
    CHECK(SafeSourceName(std::string(65, 'x') + ".cpp") == "tu.cpp");

    // Windows device names, with and without an extension and in any case: on a
    // Windows worker `CON.cpp` is the console, so the translation unit would be
    // written to a terminal and the compile would find nothing to read.
    CHECK(SafeSourceName("CON.cpp") == "tu.cpp");
    CHECK(SafeSourceName("con.cpp") == "tu.cpp");
    CHECK(SafeSourceName("NUL.c") == "tu.c");
    CHECK(SafeSourceName("com1.cpp") == "tu.cpp");
    CHECK(SafeSourceName("LPT9.cc") == "tu.cc");
    // ... and a name that merely starts like one is ordinary.
    CHECK(SafeSourceName("console.cpp") == "console.cpp");
}

TEST_CASE("A worker refuses every gcov coverage spelling by row", "[compile-job][1796]")
{
    // The launcher caches a coverage compile WITH its `.gcno`, which a worker does not
    // return, so it never asks for a lease for one. These are the worker's own answer, and
    // by ROW: an operator naming the flag admits nothing.
    for (auto const* flag: { "--coverage", "-coverage", "-ftest-coverage" })
    {
        INFO("argument " << flag);
        std::vector<std::string> const naming { std::string { flag } };
        CHECK(FindDeniedArgument(flag, DriverFamily::Gnu) != nullptr);
        CHECK_FALSE(IsAcceptableJobArgument(flag, DriverOf(Flavor::Gcc), naming));
        CHECK_FALSE(IsAcceptableJobArgument(flag, DriverOf(Flavor::Clang), naming));
    }
    // clang-cl is where the rows are the ONLY refusal of `--coverage` and `-coverage` that is
    // not also a side-artefact one: an MSVC-family driver strips one introducer and meets them.
    for (auto const* flag: { "--coverage", "-coverage" })
    {
        INFO("clang-cl argument " << flag);
        std::vector<std::string> const naming { std::string { flag } };
        CHECK(FindDeniedArgument(flag, DriverFamily::Msvc) != nullptr);
        CHECK_FALSE(IsAcceptableJobArgument(flag, DriverOf(Flavor::ClangCl), naming));
    }
    // The control: the flag that only instruments, writing no notes, is the profile family's.
    CHECK(FindDeniedArgument("-fprofile-arcs", DriverFamily::Gnu) != nullptr);
    CHECK(FindDeniedArgument("-O2", DriverFamily::Gnu) == nullptr);
}

TEST_CASE("A worker refuses every clang module-output spelling, whatever an operator lists", "[compile-job][1796]")
{
    // The launcher caches a clang interface unit WITH its BMI, which a worker does not return,
    // so it never asks for a lease for one. The worker's own answer is the side-artefact table
    // (`ProducesSideArtefact`), asked before the operator's list -- so naming the flag admits
    // nothing.
    for (auto const* flag: { "-fmodule-output", "-fmodule-output=m.pcm", "--precompile" })
    {
        INFO("argument " << flag);
        std::vector<std::string> const naming { std::string { flag } };
        CHECK(ProducesSideArtefact(flag, DriverOf(Flavor::Clang)));
        CHECK_FALSE(IsAcceptableJobArgument(flag, DriverOf(Flavor::Clang), naming));
        CHECK_FALSE(IsAcceptableJobArgument(flag, DriverOf(Flavor::Gcc), naming));
    }
}

TEST_CASE("IsAcceptableJobArgument admits the code-generation flags a compile carries", "[compile-job]")
{
    // The accepted set is an allowlist keyed on the worker's own driver family. These
    // are the ordinary code-generation, language and diagnostic options a distributed
    // compile carries once the headers are inlined -- everything that changes the
    // object and nothing that reaches a file or a program.
    CHECK(IsAcceptableJobArgument("-O2", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-std=c++23", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-g", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-Wall", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-Werror", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-Wno-unused", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-fPIC", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-fno-exceptions", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-DNDEBUG", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-march=native", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-pthread", DriverOf(Flavor::Gcc)));
    // THIS project's own `PEDANTIC_COMPILER` presets add `-Qunused-arguments` to
    // every clang build, and the client forwards it (it names no file). A table that
    // does not carry it makes the fleet refuse every job it dispatches to itself --
    // the "distributes nothing and goes green anyway" failure, visible only as a
    // counter -- so the row is asserted rather than assumed.
    CHECK(IsAcceptableJobArgument("-Qunused-arguments", DriverOf(Flavor::Clang)));
    CHECK(IsAcceptableJobArgument("-Qunused-arguments", DriverOf(Flavor::ClangCl)));
    // The language the client states for a preprocessed input -- `-x` and its value,
    // which arrive as two separate arguments.
    CHECK(IsAcceptableJobArgument("-x", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("c++-cpp-output", DriverOf(Flavor::Gcc)));

    CHECK(IsAcceptableJobArgument("/O2", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/std:c++20", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/W4", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/WX", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/EHsc", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/MD", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/Z7", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/DNDEBUG", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/permissive-", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/utf-8", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/TP", DriverOf(Flavor::Cl)));

    // The target the CLIENT states so this worker cannot pick its own. Read out of
    // `TargetPinPrefixFor` rather than restated, so it is accepted by exactly the
    // drivers that are pinned -- both clang drivers -- and by no other. They have to
    // agree about this argument, or every dispatched clang compile becomes a
    // RejectedArgument the moment the pin lands.
    CHECK(IsAcceptableJobArgument("--target=x86_64-pc-windows-msvc19.51.36252", DriverOf(Flavor::ClangCl)));
    CHECK(IsAcceptableJobArgument("--target=x86_64-pc-linux-gnu", DriverOf(Flavor::Clang)));
    // `cl` and `gcc` state no target (`TargetPinPrefixFor` is empty for both), so the
    // pin never reaches them and is not admitted if a client invents one.
    CHECK_FALSE(IsAcceptableJobArgument("--target=x86_64-pc-linux-gnu", DriverOf(Flavor::Cl)));

    // clang-cl is family Msvc and is routinely handed GNU spellings. Refusing them
    // would turn every such build into a silent local fallback, which is why a row
    // stores its spelling WITHOUT an introducer and is matched against the family's
    // own introducer set -- one row covering `/O2` and `-O2` alike.
    CHECK(IsAcceptableJobArgument("-O2", DriverOf(Flavor::ClangCl)));
    CHECK(IsAcceptableJobArgument("-Wall", DriverOf(Flavor::ClangCl)));
    CHECK(IsAcceptableJobArgument("-fno-exceptions", DriverOf(Flavor::ClangCl)));
    // And an MSVC driver takes `-` for every option it spells with `/`.
    CHECK(IsAcceptableJobArgument("-O2", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("-std:c++20", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("-EHsc", DriverOf(Flavor::Cl)));
    // A GNU driver, by contrast, reads a leading `/` as a path and never as an
    // option, so an MSVC spelling is not admitted there.
    CHECK_FALSE(IsAcceptableJobArgument("/O2", DriverOf(Flavor::Gcc)));

    // An empty argument names nothing and reaches nothing.
    CHECK(IsAcceptableJobArgument("", DriverOf(Flavor::Gcc)));
}

TEST_CASE("A GNU worker admits GCC's C++26 reflection switch and not its contracts switches", "[compile-job]")
{
    // GCC 16 spells C++26 static reflection (P2996) as `-freflection`, a pure language-mode
    // switch. Contracts (P2900) are refused: GCC reads a condition's text from the original
    // source file, which a worker does not have (`ExternalInputArguments`).
    for (auto const flavor: { Flavor::Gcc, Flavor::Clang })
    {
        CAPTURE(flavor);
        CHECK(IsAcceptableJobArgument("-freflection", DriverOf(flavor)));
        CHECK(IsAcceptableJobArgument("-fno-contracts", DriverOf(flavor)));
        CHECK_FALSE(IsAcceptableJobArgument("-fcontracts", DriverOf(flavor)));
        CHECK_FALSE(IsAcceptableJobArgument("-fcontract-evaluation-semantic=enforce", DriverOf(flavor)));
        CHECK_FALSE(IsAcceptableJobArgument("-fcontracts-client-check=all", DriverOf(flavor)));
    }
    // The bare switch names exactly one option; the space around it stays enumerated.
    CHECK_FALSE(IsAcceptableJobArgument("-freflection=on", DriverOf(Flavor::Gcc)));
    // GNU-only: neither `cl` nor `clang-cl` has these switches.
    for (auto const flavor: { Flavor::Cl, Flavor::ClangCl })
    {
        CAPTURE(flavor);
        CHECK_FALSE(IsAcceptableJobArgument("-freflection", DriverOf(flavor)));
        CHECK_FALSE(IsAcceptableJobArgument("-fno-contracts", DriverOf(flavor)));
    }
}

TEST_CASE("A worker refuses a job whose compiler would reopen the original source", "[compile-job]")
{
    // The worker's own answer, over the whole line: GCC's contracts read a condition's text from
    // the source file the `#line` markers name, so the object a worker writes is not the client's.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    struct Line
    {
        std::vector<std::string> args;
        std::string_view named;
    };
    for (auto const& [args, named]: std::array {
             Line { .args = { "-std=c++26", "-fcontracts" }, .named = "-fcontracts" },
             Line { .args = { "-std=c++26" }, .named = "-std=c++26" },
             Line { .args = { "-std=gnu++2c", "-freflection" }, .named = "-std=gnu++2c" },
             Line { .args = { "-std=c++26", "-fno-contracts", "-fcontracts" }, .named = "-fcontracts" },
         })
    {
        CAPTURE(args);
        auto const refused = jobs.Run(Job(args));
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().detail.contains(named));
    }
    CHECK(runner.Argv().empty());

    // No operator entry reaches the line rule: admitting the switch admits nothing.
    jobs.ReplaceExtraAllowedArgs({ "-fcontracts" });
    CHECK_FALSE(jobs.Run(Job({ "-std=c++26", "-fcontracts" })).has_value());
    CHECK(runner.Argv().empty());

    // Controls: reflection alone, contracts turned off, and an earlier standard all compile.
    REQUIRE(jobs.Run(Job({ "-std=c++26", "-freflection", "-fno-contracts" })).has_value());
    CHECK(std::ranges::contains(runner.Argv(), "-freflection"));
    REQUIRE(jobs.Run(Job({ "-std=c++26", "-std=c++23" })).has_value());
}

TEST_CASE("A worker applies the client's macro prefix map, and refuses one that is no rule", "[compile-job]")
{
    // The rule's two halves ARE paths, so the separator test every other `-f` value must pass
    // would refuse it -- and dispatching a build that maps `__FILE__` would then fail on every
    // worker. The compiler rewrites strings by it and opens neither half.
    CHECK(IsAcceptableJobArgument("-fmacro-prefix-map=/home/alice/work/fc/=", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-fmacro-prefix-map=/home/alice/.cache/cpm/=deps/", DriverOf(Flavor::Clang)));
    // No `=` is no rule, which a driver rejects or ignores; neither is worth a job.
    CHECK_FALSE(IsAcceptableJobArgument("-fmacro-prefix-map=/home/alice", DriverOf(Flavor::Gcc)));
    // Its debug-reaching sibling stays off a worker's line: the client keeps such a compile.
    CHECK_FALSE(IsAcceptableJobArgument("-ffile-prefix-map=/home/alice/work/fc/=", DriverOf(Flavor::Gcc)));
    // GNU-only, as the launcher's row is: `cl` has no such switch.
    CHECK_FALSE(IsAcceptableJobArgument("-fmacro-prefix-map=C:/w/=", DriverOf(Flavor::Cl)));
}

TEST_CASE("A clang worker admits the macro map carried by -Xclang= and nothing else -Xclang carries", "[compile-job]")
{
    // The spelling `RemoteCompileArgs` writes for clang, whose driver drops the plain one on
    // preprocessed input. Refused, every clang client mapping `__FILE__` compiles locally.
    CHECK(IsAcceptableJobArgument("-Xclang=-fmacro-prefix-map=/home/alice/work/fc/=", DriverOf(Flavor::Clang)));

    // The carve-out is that one inner argument. `-Xclang` still hands `-cc1` anything, so every
    // other payload stays refused by its row -- and no operator entry can buy one back.
    std::vector<std::string> const operatorAllowed { "-Xclang=-add-plugin=x", "-Xclang=-load=x.so" };
    for (auto const* arg: { "-Xclang=-load=x.so", "-Xclang=-add-plugin=x", "-Xclang=-O2", "-Xclang" })
    {
        INFO("argument " << arg);
        CHECK_FALSE(IsAcceptableJobArgument(arg, DriverOf(Flavor::Clang), operatorAllowed));
    }
    // A carried value that is no rule, and the debug-reaching sibling, stay refused as their plain
    // spellings are.
    CHECK_FALSE(IsAcceptableJobArgument("-Xclang=-fmacro-prefix-map=/home/alice", DriverOf(Flavor::Clang)));
    CHECK_FALSE(IsAcceptableJobArgument("-Xclang=-ffile-prefix-map=/home/alice/=", DriverOf(Flavor::Clang)));
    // Only the driver that needs the carrier is handed it: gcc has no `-Xclang`.
    CHECK_FALSE(IsAcceptableJobArgument("-Xclang=-fmacro-prefix-map=/home/alice/work/fc/=", DriverOf(Flavor::Gcc)));
}

TEST_CASE("IsAcceptableJobArgument refuses everything the allowlist does not name", "[compile-job]")
{
    // The default is refusal. A path-shaped argument is refused as before, but so is
    // any flag the table does not list -- which is the property the old denylist did
    // not have, and the whole point of the inversion.
    CHECK_FALSE(IsAcceptableJobArgument("@rsp", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-I/usr/include", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument(R"(-IC:\x)", DriverOf(Flavor::Cl)));
    CHECK_FALSE(IsAcceptableJobArgument("/some/path", DriverOf(Flavor::Cl)));
    // Not path-shaped, but not a code-generation flag either -- refused because it is
    // not on the list, not because it looks like a file.
    CHECK_FALSE(IsAcceptableJobArgument("-isystem", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-nonsense-option", DriverOf(Flavor::Gcc)));
    // A worker whose compiler classifies to no family accepts no non-empty argument,
    // which fails safe.
    CHECK_FALSE(IsAcceptableJobArgument("-O2", DriverOf(Flavor::Unknown)));
}

TEST_CASE("IsAcceptableJobArgument refuses the program-invoking options a denylist admitted", "[compile-job]")
{
    // The vulnerability this fix closes (issue #240). Every one of these makes the
    // driver run another program or load code into itself, and NONE carries a path
    // separator, so the old shape-based filter accepted them all -- a local process,
    // which loopback admits unconditionally, could reach the credential-free compile
    // port and run arbitrary code as the node's service account.
    //
    // `-wrapper prog,args` was proven against a real gcc to run `prog` around every
    // subprocess; the value below carries no separator, so a shape filter waves it
    // through.
    CHECK_FALSE(IsAcceptableJobArgument("-wrapper", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("env,sh,-c,touch pwned", DriverOf(Flavor::Gcc)));
    // The `-f` space is ENUMERATED, not prefixed, and these three are why. A blanket
    // `-f` prefix with a carve-out for `-fplugin` would still admit the other two:
    // `-fmodule-mapper=|prog` makes GCC spawn a subprocess and `-fpass-plugin=` is
    // Clang's pass-manager loader, and neither begins with `-fplugin` nor carries a
    // path separator. Enumeration is what makes the whole class fail closed.
    CHECK_FALSE(IsAcceptableJobArgument("-fplugin=evil", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-fplugin-arg-evil-x", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-fpass-plugin=evil.so", DriverOf(Flavor::Clang)));
    CHECK_FALSE(IsAcceptableJobArgument("-fmodule-mapper=|evil", DriverOf(Flavor::Gcc)));
    // A side-artefact flag is refused off the maintained table rather than a copy of
    // it, so only the object needing to come back stays one rule.
    CHECK_FALSE(IsAcceptableJobArgument("-fmodule-output=x.pcm", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("/Ycpch.h", DriverOf(Flavor::Cl)));
    // clang-cl's `/Yu` is CACHEABLE (its object is not tied to one pch.obj), which the
    // side-artefact table says by scoping its `/Yu` rows to `cl`. It is still not
    // DISPATCHED: the precompiled header it reads is on this machine, not the worker.
    // Absence from the table already refuses it, so the operator names it here: what
    // must hold is that the `Y` deny row refuses it for the whole family even then,
    // since for clang-cl nothing else does.
    std::vector<std::string> const namingYu { "/Yupch.h" };
    CHECK_FALSE(IsAcceptableJobArgument("/Yupch.h", DriverOf(Flavor::ClangCl), namingYu));
    CHECK_FALSE(IsAcceptableJobArgument("/Yupch.h", DriverOf(Flavor::Cl), namingYu));
    // Profile options read and write files whose names the driver derives; not listed,
    // so refused.
    CHECK_FALSE(IsAcceptableJobArgument("-fprofile-generate", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-fprofile-use=x", DriverOf(Flavor::Gcc)));
    // `-gsplit-dwarf` writes a `.dwo` beside the object and only the object comes
    // back, which is why the debug flags are enumerated rather than prefixed on `-g`.
    CHECK_FALSE(IsAcceptableJobArgument("-gsplit-dwarf", DriverOf(Flavor::Gcc)));
    // The MSVC half of that same rule. `/Zi` and `/ZI` write a PDB beside the object,
    // which nothing on the wire carries -- `RemoteCompileArgs` refuses the command
    // line outright for them (`MsvcSharedPdb`), and admitting them here would hand a
    // client that skipped that check an object naming a PDB it never receives.
    CHECK_FALSE(IsAcceptableJobArgument("/Zi", DriverOf(Flavor::Cl)));
    CHECK_FALSE(IsAcceptableJobArgument("/ZI", DriverOf(Flavor::Cl)));
    CHECK_FALSE(IsAcceptableJobArgument("-Zi", DriverOf(Flavor::ClangCl)));
    // `-Wa,`/`-Wl,`/`-Wp,` hand a comma-separated option list to a sub-tool. Denied
    // under the `-W` prefix that admits warnings.
    CHECK_FALSE(IsAcceptableJobArgument("-Wa,--defsym,x=1", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-Wl,-rpath,x", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-Wp,-D,x", DriverOf(Flavor::Gcc)));
    // The clang plugin loader and the sub-tool option passers -- none is a prefix in
    // the table, so all are refused by default.
    CHECK_FALSE(IsAcceptableJobArgument("-Xclang", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-load", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-Xassembler", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-specs=evil", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-B", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument("-Bstage", DriverOf(Flavor::Gcc)));
    // `-mllvm` forwards its (separate) value into the backend's own option parser.
    CHECK_FALSE(IsAcceptableJobArgument("-mllvm", DriverOf(Flavor::Clang)));
    // MSVC's own plugin loader and linker pass-through, refused by absence.
    CHECK_FALSE(IsAcceptableJobArgument("/analyze:plugin", DriverOf(Flavor::Cl)));
    CHECK_FALSE(IsAcceptableJobArgument("/link", DriverOf(Flavor::Cl)));
    // The value-shape rule beneath a prefix: `-W` and `-D` admit a value, and a value
    // carrying a path separator is refused whatever prefix admitted the flag.
    CHECK_FALSE(IsAcceptableJobArgument("-DFOO=/etc/passwd", DriverOf(Flavor::Gcc)));
    CHECK_FALSE(IsAcceptableJobArgument(R"(/DFOO=C:\x)", DriverOf(Flavor::Cl)));
    // The warnings that only LOOK like the sub-tool passers stay accepted, so the
    // Deny rows have not swallowed a real warning.
    CHECK(IsAcceptableJobArgument("-Wall", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-Wattributes", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-Wpedantic", DriverOf(Flavor::Gcc)));
}

TEST_CASE("An operator entry admits exactly the spelling it names", "[compile-job]")
{
    // #293's first acceptance clause at the predicate. A built-in table cannot be
    // complete forever, so a site meeting a legitimate flag this build does not name
    // can add it -- and the failure it removes is SILENT: the build stays green and
    // the fleet quietly stops distributing that translation unit.
    std::vector<std::string> const allowed { "-fanalyzer" };

    // The control, and it is the whole test rather than decoration: the same argument
    // through the same driver with NO operator list is refused. Without it this case
    // passes just as well against a table that had grown the row on its own, which is
    // an assertion about the built-in table wearing this ticket's name.
    CHECK_FALSE(IsAcceptableJobArgument("-fanalyzer", DriverOf(Flavor::Gcc)));
    CHECK(IsAcceptableJobArgument("-fanalyzer", DriverOf(Flavor::Gcc), allowed));

    // WHOLE and exact. Neither a longer argument that starts with the entry nor a
    // shorter one it starts with is admitted -- an entry is a spelling, never a
    // prefix, and a prefix is how the one flag an operator wanted opens a family.
    CHECK_FALSE(IsAcceptableJobArgument("-fanalyzer=yes", DriverOf(Flavor::Gcc), allowed));
    CHECK_FALSE(IsAcceptableJobArgument("-fanaly", DriverOf(Flavor::Gcc), allowed));

    // An entry admits nothing but itself: every other unrecognised flag stays refused.
    CHECK_FALSE(IsAcceptableJobArgument("-nonsense-option", DriverOf(Flavor::Gcc), allowed));

    // The list is consulted whatever the driver family, because the operator is
    // describing THEIR compiler and this worker's family is not something they set.
    // The MSVC spelling of an MSVC-only flag reaches an MSVC driver the same way.
    std::vector<std::string> const msvc { "/Qvec-report:2" };
    CHECK_FALSE(IsAcceptableJobArgument("/Qvec-report:2", DriverOf(Flavor::Cl)));
    CHECK(IsAcceptableJobArgument("/Qvec-report:2", DriverOf(Flavor::Cl), msvc));

    // A worker whose compiler classifies to no family admits nothing, and an operator
    // entry does not change that: an unknown family has no introducer set, which is
    // decided ABOVE the operator list, so the fail-safe cannot be configured open.
    CHECK_FALSE(IsAcceptableJobArgument("-fanalyzer", DriverOf(Flavor::Unknown), allowed));
}

TEST_CASE("An operator entry cannot remove a built-in refusal", "[compile-job]")
{
    // #293's second acceptance clause, and the one that decides whether this feature
    // is safe at all: a configuration that could SHRINK the allowlist reintroduces
    // #240, where a local process could reach the credential-free compile port and
    // make the driver run an arbitrary program.
    //
    // Every argument below is named as its own operator entry -- the most direct
    // attempt an operator (or anyone who can write their config file) could make --
    // and every one is still refused, because `IsAcceptableJobArgument` consults this
    // list only after the built-in table has failed to match anything, and a `Deny`
    // row has already returned by then.
    for (auto const& hostile: { "-wrapper",
                                "-fplugin=evil",
                                "-fplugin-arg-evil-x",
                                "-fpass-plugin=evil.so",
                                "-fmodule-mapper=|evil",
                                "-Wa,--defsym,x=1",
                                "-Wl,-rpath,x",
                                "-Wp,-D,x",
                                "-specs=evil",
                                "-Bstage",
                                "-gsplit-dwarf",
                                "-fprofile-generate",
                                "-DFOO=/etc/passwd" })
    {
        INFO("argument " << hostile);
        std::vector<std::string> const naming { std::string { hostile } };
        CHECK_FALSE(IsAcceptableJobArgument(hostile, DriverOf(Flavor::Gcc), naming));
    }
    for (auto const& hostile: { "/Zi", "/ZI", "/Ycpch.h", "/link", R"(/DFOO=C:\x)" })
    {
        INFO("argument " << hostile);
        std::vector<std::string> const naming { std::string { hostile } };
        CHECK_FALSE(IsAcceptableJobArgument(hostile, DriverOf(Flavor::Cl), naming));
    }

    // A PATH is refused the same way, which is the property that survives if somebody
    // ever loosens the deny rows: the refusal for a path-shaped argument is decided
    // above the operator list too.
    std::vector<std::string> const paths { "-I/usr/include", "@/tmp/args.rsp" };
    CHECK_FALSE(IsAcceptableJobArgument("-I/usr/include", DriverOf(Flavor::Gcc), paths));
    CHECK_FALSE(IsAcceptableJobArgument("@/tmp/args.rsp", DriverOf(Flavor::Gcc), paths));

    // And an entry that is a PREFIX of a refused family admits nothing in it. The
    // configuration parser refuses `*`/`?` outright, so this is the second half of the
    // same rule: even a spelling that LOOKS like a prefix matches whole or not at all.
    std::vector<std::string> const prefixes { "-f", "-X", "-W" };
    CHECK_FALSE(IsAcceptableJobArgument("-fplugin=evil", DriverOf(Flavor::Gcc), prefixes));
    CHECK_FALSE(IsAcceptableJobArgument("-Xclang", DriverOf(Flavor::Gcc), prefixes));
    CHECK_FALSE(IsAcceptableJobArgument("-Wl,-rpath,x", DriverOf(Flavor::Gcc), prefixes));
}

TEST_CASE("A runner dispatches an operator-added argument and refuses it without one", "[compile-job]")
{
    // The acceptance clause end to end through the object that decides it: *an
    // operator-added flag dispatches*. The predicate cases above prove the rule; this
    // one proves the rule is WIRED -- that `CompileJobRunner::Run` consults the set
    // `--allow-compile-arg` fills, and that the argument reaches the spawned command
    // line rather than merely surviving the filter.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    // Refused before anything is allowed, and NOTHING is spawned. This is the half
    // that makes the second half mean something.
    auto const before = jobs.Run(Job({ "-O2", "-fanalyzer" }));
    REQUIRE_FALSE(before.has_value());
    CHECK(before.error() == JobRefusal::RejectedArgument);
    CHECK(before.error().detail.contains("-fanalyzer"));
    CHECK(runner.Argv().empty());

    jobs.ReplaceExtraAllowedArgs({ "-fanalyzer" });

    REQUIRE(jobs.Run(Job({ "-O2", "-fanalyzer" })).has_value());
    CHECK(std::ranges::contains(runner.Argv(), "-fanalyzer"));

    // Replaces rather than merges, so an entry removed from the file stops being
    // honoured. A merging implementation passes every check above and leaves a
    // widening in force that the operator believes they took away -- which is the
    // failure with no symptom at all.
    jobs.ReplaceExtraAllowedArgs({});
    auto const after = jobs.Run(Job({ "-O2", "-fanalyzer" }));
    REQUIRE_FALSE(after.has_value());
    CHECK(after.error() == JobRefusal::RejectedArgument);
}

TEST_CASE("The allowlist admits the flags this repository's own builds dispatch with", "[compile-job]")
{
    // Too narrow an allowlist is a SILENT local fallback -- the fleet distributes
    // nothing and every build still goes green, which is the failure shape this
    // repository keeps rediscovering. These are taken from the real command lines the
    // presets produce, so a row deleted in a future edit fails here rather than in a
    // hit-rate graph a month later.
    //
    // `-Qunused-arguments` is the one that proves the point: `PedanticCompiler.cmake`
    // adds it to EVERY Clang build, the client forwards it, and it matched nothing --
    // so every job from a `clang-debug` build came back RejectedArgument.
    for (auto const& flag: { "-O2",
                             "-g",
                             "-std=c++23",
                             "-Wall",
                             "-Wextra",
                             "-Werror",
                             "-pedantic",
                             "-Qunused-arguments",
                             "-fsanitize=address",
                             "-fno-omit-frame-pointer",
                             "-pthread",
                             "-DNDEBUG",
                             "-fPIC",
                             "-fno-rtti",
                             "-march=native" })
    {
        INFO("clang flag " << flag);
        CHECK(IsAcceptableJobArgument(flag, DriverOf(Flavor::Clang)));
    }

    for (auto const& flag: { "/O2",
                             "/W4",
                             "/WX",
                             "/EHsc",
                             "/MD",
                             "/MDd",
                             "/Z7",
                             "/utf-8",
                             "/permissive-",
                             "/bigobj",
                             "/nologo",
                             "/DWIN32",
                             "/Zc:__cplusplus",
                             "/wd4996",
                             "/GR-",
                             "/TP",
                             "/std:c++20" })
    {
        INFO("cl flag " << flag);
        CHECK(IsAcceptableJobArgument(flag, DriverOf(Flavor::Cl)));
    }

    // clang-cl is family Msvc and takes the GNU spellings too. Scoping those rows to
    // the Gnu family refused them on the ONE driver that accepts them -- silently, and
    // only for clang-cl workers. `DriverFamily` cannot tell `cl` from `clang-cl`, so
    // a GNU-spelled row is `Any`; the fingerprint is what keeps both ends honest.
    for (auto const& flag: { "-O0",
                             "-O3",
                             "-g",
                             "-std=c++23",
                             "-march=native",
                             "-m64",
                             "-flto",
                             "-fstrict-aliasing",
                             "-fdiagnostics-color=always",
                             "-Wall",
                             "-fno-exceptions",
                             "-Qunused-arguments" })
    {
        INFO("clang-cl flag " << flag);
        CHECK(IsAcceptableJobArgument(flag, DriverOf(Flavor::ClangCl)));
    }
}

TEST_CASE("A plain MSVC Debug compile is dispatched whole to a cl worker", "[compile-job][msvc]")
{
    // Both ends of the pairing, through the functions production runs: the launcher's
    // `RemoteCompileArgs` decides what a real Ninja line sends, and the worker's
    // `CompileJobRunner::Run` decides whether it compiles it. A case that asked either
    // half alone could pass while the two disagree, and that disagreement is what cost
    // a whole cl-debug build its distribution: the client forwarded `-external:W0`
    // (it has no path separator), the worker had no row for it, and every miss spent
    // a lease on a refusal.
    //
    // The line is the one the cl-debug preset generates for a dependency built with
    // `SYSTEM` include directories, taken from `build.ninja` rather than composed here,
    // plus the flags the same build puts on first-party and vendored units.
    std::vector<std::string> const argv {
        R"(C:\MSVC\bin\Hostx64\x64\cl.exe)",
        "/nologo",
        "/TP",
        "-DNOMINMAX",
        "-DWIN32_LEAN_AND_MEAN",
        "-D_WIN32_WINNT=0x0A00",
        R"(-external:IC:\deps\core-cpp\src)",
        R"(-external:IC:\build\_deps\core-cpp-build\include)",
        "-external:W0",
        "/DWIN32",
        "/D_WINDOWS",
        "/EHsc",
        "/Ob0",
        "/Od",
        "/RTC1",
        "-std:c++latest",
        "-MDd",
        "-Z7",
        "/W4",
        "/utf-8",
        "/permissive-",
        "/Zc:__cplusplus",
        "/Zc:inline",
        "/wd4127",
        "/wd4355",
        "/arch:AVX2",
        "/showIncludes",
        R"(/Fo_deps\core-cpp-build\src\core\net\CMakeFiles\core-cpp-net.dir\SocketAddress.cpp.obj)",
        R"(/Fd_deps\core-cpp-build\src\core\net\CMakeFiles\core-cpp-net.dir\core-cpp-net.pdb)",
        "/FS",
        "-c",
        R"(C:\deps\core-cpp\src\core\net\SocketAddress.cpp)",
    };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const remote = RemoteCompileArgs(cmd, argv, {});
    INFO("the launcher refused: " << remote.error_or(""));
    REQUIRE(remote.has_value());
    // What makes the external warning level meaningful on the worker at all: the
    // dispatch preprocess brackets every header found under `-external:I` with
    // `#pragma external_header(push/pop)`, and `cl` honours those in preprocessed text
    // only under `/external:W<n>`. Dropped, the worker re-reports every warning inside
    // those headers -- under `/WX`, a failed compile the client never had.
    CHECK(std::ranges::contains(*remote, "-external:W0"));
    {
        // The other two members that decide warnings on the worker, spliced into the same line.
        auto withTemplates = argv;
        withTemplates.insert(withTemplates.begin() + 9, "/external:templates-");
        auto const parsed = ParseCommand(withTemplates, SlashArguments::OptionsOnly);
        REQUIRE(parsed.ParsedOk());
        auto const forwarded = RemoteCompileArgs(parsed, withTemplates, {});
        REQUIRE(forwarded.has_value());
        std::string line;
        for (auto const& arg: *forwarded)
            line += arg + ' ';
        INFO("forwarded: " << line);
        CHECK(std::ranges::contains(*forwarded, "/external:templates-"));
    }

    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "msvc", argv.front() } }, ToolchainSurvey::Completed() };
    auto job = Job(*remote);
    job.fingerprint = "msvc";

    auto const outcome = jobs.Run(job);
    INFO("the worker refused: " << (outcome.has_value() ? std::string {} : outcome.error().detail));
    REQUIRE(outcome.has_value());
    CHECK(std::ranges::contains(runner.Argv(), "-external:W0"));
}

TEST_CASE("A clang-cl unit with a SYSTEM include directory is dispatched, and the directory stays behind",
          "[compile-job][msvc][clang-cl]")
{
    // CMake 4.3.1 writes `-imsvc<dir>` for a `SYSTEM` include directory under clang-cl, where it
    // writes `-external:I<dir> -external:W0` under cl. Unrecognised, the launcher refused every
    // such unit as naming a file; the directory is `/external:I`'s twin, so it is kept for the
    // client's own preprocess, dropped from the worker's line, and refused by row at the worker.
    std::vector<std::string> const argv {
        R"(C:\LLVM\bin\clang-cl.exe)",
        "/nologo",
        "-TP",
        "-DNOMINMAX",
        R"(-imsvcC:\deps\core-cpp\src)",
        "/DWIN32",
        "/D_WINDOWS",
        "/EHsc",
        "/Ob0",
        "/Od",
        "/RTC1",
        "-MDd",
        "-Z7",
        "/W4",
        "/WX",
        "/showIncludes",
        R"(/Fosrc\a.cpp.obj)",
        R"(/Fdsrc\a.pdb)",
        "-c",
        "--",
        R"(C:\deps\core-cpp\src\a.cpp)",
    };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    // The client's own preprocess still resolves headers there: that is what marks them system.
    CHECK(std::ranges::contains(PreprocessCommand(cmd, argv), R"(-imsvcC:\deps\core-cpp\src)"));

    auto const remote = RemoteCompileArgs(cmd, argv, {});
    INFO("the launcher refused: " << remote.error_or(""));
    REQUIRE(remote.has_value());
    CHECK(std::ranges::none_of(*remote, [](std::string const& a) { return a.contains("imsvc"); }));
    CHECK(std::ranges::contains(*remote, "/W4"));

    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "clang-cl", argv.front() } }, ToolchainSurvey::Completed() };
    auto job = Job(*remote);
    job.fingerprint = "clang-cl";
    auto const outcome = jobs.Run(job);
    INFO("the worker refused: " << (outcome.has_value() ? std::string {} : outcome.error().detail));
    CHECK(outcome.has_value());

    // And a client that sent it anyway is refused by ROW, which an operator entry cannot lift.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    std::vector<std::string> const operatorAllowed { R"(-imsvcC:\deps)" };
    CHECK_FALSE(IsAcceptableJobArgument(R"(-imsvcC:\deps)", clangCl, operatorAllowed));
    CHECK_FALSE(IsAcceptableJobArgument("/imsvcdeps", clangCl, { std::vector<std::string> { "/imsvcdeps" } }));
}

TEST_CASE("What a clang object records about where it was built travels, and nothing it could open does",
          "[compile-job][msvc][clang-cl][refused-arguments]")
{
    // #1681. Lastrada's clang-cl line carries all three, and each was refused -- so every unit of
    // that build compiled on its client. Each value is RECORDED and never opened, and the
    // measurement on the rows says what each does to the worker's object: brings it closer to the
    // client's, never further.
    for (auto const* flag: { "-fdebug-compilation-dir=.", "-fcoverage-compilation-dir=.", "-gno-codeview-command-line" })
    {
        INFO("flag " << flag);
        CHECK(IsAcceptableJobArgument(flag, DriverOf(Flavor::ClangCl)));
        CHECK(IsAcceptableJobArgument(flag, DriverOf(Flavor::Clang)));
    }

    // A directory the line names is the CLIENT's, so the rows admit `.`-shaped values and the
    // shape rule refuses one carrying a path -- through an operator entry as well.
    for (auto const* pathValued: { "-fdebug-compilation-dir=/home/ci/build", R"(-fcoverage-compilation-dir=C:\build)" })
    {
        INFO("argument " << pathValued);
        std::vector<std::string> const naming { std::string { pathValued } };
        CHECK_FALSE(IsAcceptableJobArgument(pathValued, DriverOf(Flavor::ClangCl), naming));
    }

    // The coverage family's other members are still refused by ROW: an operator naming them
    // admits nothing, so narrowing `fcoverage` to its members re-opened none of them.
    for (auto const* hostile: { "-fcoverage-mapping", "-fcoverage-mcdc", "-fcoverage-prefix-map=a=b" })
    {
        INFO("argument " << hostile);
        std::vector<std::string> const naming { std::string { hostile } };
        CHECK_FALSE(IsAcceptableJobArgument(hostile, DriverOf(Flavor::Clang), naming));
    }

    // And the line end to end: the launcher keeps the three, and a clang-cl worker runs it.
    std::vector<std::string> const argv {
        R"(C:\LLVM\bin\clang-cl.exe)",
        "/nologo",
        "-TP",
        "/DWIN32",
        "/EHsc",
        "/Od",
        "-MDd",
        "-Z7",
        "-fdebug-compilation-dir=.",
        "-fcoverage-compilation-dir=.",
        "-gno-codeview-command-line",
        "/W4",
        "/WX",
        R"(/Fosrc\a.cpp.obj)",
        R"(/Fdsrc\a.pdb)",
        "-c",
        "--",
        R"(C:\src\a.cpp)",
    };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());
    auto const remote = RemoteCompileArgs(cmd, argv, {});
    INFO("the launcher refused: " << remote.error_or(""));
    REQUIRE(remote.has_value());

    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "clang-cl", argv.front() } }, ToolchainSurvey::Completed() };
    auto job = Job(*remote);
    job.fingerprint = "clang-cl";
    auto const outcome = jobs.Run(job);
    INFO("the worker refused: " << (outcome.has_value() ? std::string {} : outcome.error().detail));
    REQUIRE(outcome.has_value());
    for (auto const* flag: { "-fdebug-compilation-dir=.", "-fcoverage-compilation-dir=.", "-gno-codeview-command-line" })
    {
        INFO("flag " << flag);
        CHECK(std::ranges::contains(runner.Argv(), flag));
    }
}

TEST_CASE("An ASan build's line passes a worker whole", "[compile-job]")
{
    // #1677: clang's driver line for `-fsanitize=address` carries
    // `-fsanitize-address-use-after-scope`, and the worker refused every such unit.
    std::vector<std::string> const argv { "clang++",
                                          "-O1",
                                          "-g",
                                          "-fsanitize=address,undefined",
                                          "-fsanitize-address-use-after-scope",
                                          "-fno-omit-frame-pointer",
                                          "-c",
                                          "a.cpp",
                                          "-o",
                                          "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());
    auto const remote = RemoteCompileArgs(cmd, argv, "x86_64-pc-linux-gnu");
    REQUIRE(remote.has_value());
    REQUIRE(std::ranges::contains(*remote, "-fsanitize-address-use-after-scope"));
    auto const& clang = DriverOf(Flavor::Clang);
    for (auto const& argument: *remote)
    {
        INFO("argument " << argument);
        CHECK(IsAcceptableJobArgument(argument, clang));
    }

    // The rest of the family, as clang 22 spells it.
    for (auto const* flag: { "-fno-sanitize-address-use-after-scope",
                             "-fsanitize-address-use-after-return=runtime",
                             "-fsanitize-address-use-after-return=never",
                             "-fsanitize-address-globals-dead-stripping",
                             "-fno-sanitize-address-globals-dead-stripping",
                             "-fsanitize-address-use-odr-indicator",
                             "-fno-sanitize-address-use-odr-indicator" })
    {
        INFO("flag " << flag);
        CHECK(IsAcceptableJobArgument(flag, clang));
    }

    // Enumerated, never a `-fsanitize-address-` prefix: an unlisted member is refused, and
    // the one valued member takes a word, not a path.
    CHECK_FALSE(IsAcceptableJobArgument("-fsanitize-address-foo", clang));
    CHECK_FALSE(IsAcceptableJobArgument("-fsanitize-address-use-after-return=/tmp/x", clang));
}

// --- clang-cl's `-clang:<arg>` pass-through (#1672) ---------------------------

TEST_CASE("A clang-cl pass-through is admitted by the argument it passes", "[compile-job][clang-cl]")
{
    // CMake writes the standard as `-clang:-std=c++23` for clang-cl, which has no
    // `/std:c++23`, on EVERY unit of a C++23 build. Refused by absence, such a build was
    // granted a lease, preprocessed twice and uploaded for every unit, and refused at the
    // worker every time: it distributed nothing.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    REQUIRE(IsAcceptableJobArgument("-clang:-std=c++23", clangCl));
    CHECK(IsAcceptableJobArgument("/clang:-std=c++23", clangCl));
    // The pass-throughs a real Lastrada clang-cl tree carries on every unit beside it.
    CHECK(IsAcceptableJobArgument("/clang:-Wno-unused-function", clangCl));
    CHECK(IsAcceptableJobArgument("/clang:-fno-delayed-template-parsing", clangCl));

    // The control that makes "judged by the inner argument" a claim rather than a
    // coincidence: the inner argument standing alone gets the same answer under the
    // grammar that parses it.
    CHECK(IsAcceptableJobArgument("-std=c++23", DriverOf(Flavor::Clang)));
    CHECK(IsAcceptableJobArgument("-fno-delayed-template-parsing", DriverOf(Flavor::Clang)));
}

TEST_CASE("A pass-through admits nothing its inner argument would be refused standing alone", "[compile-job][clang-cl]")
{
    // The prefix is not a way around the table: the side-artefact rows, every
    // `DeniedArguments` row and the allowlist apply to what it passes. Each row here was
    // refused before the pass-through existed too, so a change that loosened any of them
    // shows here and not in the positive case above.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    for (auto const* hostile: { "-clang:-fplugin=x.dll",
                                "-clang:-Xclang",
                                "-clang:-B/tmp",
                                "-clang:-Ifoo",
                                "-clang:@rsp",
                                "-clang:-MFdep.d",
                                "-clang:-clang:-std=c++23",
                                "-clang:-fno-such-flag",
                                "/clang:-fpass-plugin=x.dll",
                                "-clang:-fmodule-output=x.pcm" })
    {
        INFO("argument " << hostile);
        CHECK_FALSE(IsAcceptableJobArgument(hostile, clangCl));
    }

    // The inner argument is judged by the GNU clang driver's grammar, where `-` is the
    // only introducer and a bare word is an input file -- so neither an MSVC spelling,
    // nor a bare word, nor nothing at all is passed through.
    for (auto const* malformed: { "-clang:/O2", "-clang:c++-cpp-output", "-clang:", "/clang:" })
    {
        INFO("argument " << malformed);
        CHECK_FALSE(IsAcceptableJobArgument(malformed, clangCl));
    }

    // And a GNU driver has no such prefix: there `-clang:` is not unwrapped at all.
    CHECK_FALSE(IsAcceptableJobArgument("-clang:-std=c++23", DriverOf(Flavor::Clang)));
}

TEST_CASE("An operator entry cannot re-admit through a pass-through what a row refuses", "[compile-job][clang-cl]")
{
    // The refusal applies to the INNER argument above the operator list, exactly as it
    // does to that argument standing alone. Before #1672 the whole argument was merely
    // UNRECOGNISED, so `--allow-compile-arg=-clang:-fplugin=x` admitted a plugin loader
    // that `--allow-compile-arg=-fplugin=x` could not -- a refusal by absence, re-opened
    // by the one thing consulted after it.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    for (auto const* hostile: { "-clang:-fplugin=x.dll",
                                "-clang:-Xclang",
                                "-clang:-Ifoo",
                                "-clang:-Bstage",
                                "-clang:@rsp",
                                "-clang:-fmodule-output=x.pcm",
                                "-clang:c++-cpp-output" })
    {
        INFO("argument " << hostile);
        std::vector<std::string> const naming { std::string { hostile } };
        CHECK_FALSE(IsAcceptableJobArgument(hostile, clangCl, naming));
    }
}

TEST_CASE("An operator entry naming a whole pass-through admits it as before", "[compile-job][clang-cl]")
{
    // An inner argument the table does not RECOGNISE is still the thing a site may
    // extend, and the entry keeps its whole-argument, exact meaning.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    std::vector<std::string> const allowed { "-clang:-fsomething" };
    REQUIRE_FALSE(IsAcceptableJobArgument("-clang:-fsomething", clangCl));
    CHECK(IsAcceptableJobArgument("-clang:-fsomething", clangCl, allowed));
    // Whole and exact: neither a longer spelling nor the other introducer is admitted.
    CHECK_FALSE(IsAcceptableJobArgument("-clang:-fsomething=1", clangCl, allowed));
    CHECK_FALSE(IsAcceptableJobArgument("/clang:-fsomething", clangCl, allowed));
}

TEST_CASE("What a clang object records about where it was built travels through the pass-through too",
          "[compile-job][clang-cl]")
{
    // #1681's rows, reached the way Lastrada's clang-cl line spells two of them:
    // `/clang:-fdebug-compilation-dir=.`, because the clang-cl driver does not take it bare. The
    // inner argument meets the same rows under the inner grammar, so the pass-through admits the
    // `.`-shaped value and nothing a row refuses.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    REQUIRE(IsAcceptableJobArgument("/clang:-fdebug-compilation-dir=.", clangCl));
    CHECK(IsAcceptableJobArgument("/clang:-fcoverage-compilation-dir=.", clangCl));

    // A directory that names a path is refused through the prefix exactly as standing alone.
    CHECK_FALSE(IsAcceptableJobArgument("/clang:-fdebug-compilation-dir=/home/build", clangCl));
    CHECK_FALSE(IsAcceptableJobArgument(R"(/clang:-fcoverage-compilation-dir=C:\build)", clangCl));

    // Narrowing the deny prefix to its members did not admit the family: a `-fcoverage-*` no row
    // names is still refused, by absence, bare and through the pass-through alike.
    CHECK_FALSE(IsAcceptableJobArgument("-fcoverage-something", DriverOf(Flavor::Clang)));
    CHECK_FALSE(IsAcceptableJobArgument("/clang:-fcoverage-something", clangCl));

    // The coverage family's other members stay refused by ROW through the pass-through, with an
    // operator naming each one whole.
    for (auto const* hostile: { "-fcoverage-mapping", "-fcoverage-mcdc", "-fcoverage-prefix-map=a=b" })
    {
        INFO("argument " << hostile);
        auto const passed = std::format("/clang:{}", hostile);
        std::vector<std::string> const namingPassed { passed };
        CHECK_FALSE(IsAcceptableJobArgument(passed, clangCl, namingPassed));
    }
}

TEST_CASE("A real CMake clang-cl C++23 unit dispatches with every argument accepted", "[compile-job][clang-cl]")
{
    // One entry of a real tree, verbatim: the `compile_commands.json` of
    // `D:\Lastrada\out\build\win64-clangcl-ninja-debug` (CMake + Ninja, clang-cl from Visual Studio 18, 2026-10-16),
    // the unit `src/Toolbox/Diagram.cpp`. 5103 of that tree's 5138 units carry
    // `-clang:-std=c++23`, and every one of them carries the `/clang:` warnings below.
    // Quoting is resolved the way the process receives it (`-imsvc"C:\Program Files..."`
    // arrives unquoted). The paths travel nowhere: the launcher drops each one, which is
    // part of what this case proves.
    std::vector<std::string> const argv {
        R"(C:\PROGRA~1\MICROS~1\18\PROFES~1\VC\Tools\Llvm\x64\bin\clang-cl.exe)",
        "/nologo",
        "-TP",
        "-DLASTRADA_ENABLE_DABASE=1",
        "-DLIGHTWEIGHT_POOL_GROWTH_STRATEGY=BoundedOverflow",
        "-DLIGHTWEIGHT_POOL_INITIAL_SIZE=4",
        "-DLIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS=0",
        "-DLIGHTWEIGHT_POOL_MAX_LIFETIME_MS=0",
        "-DLIGHTWEIGHT_POOL_MAX_SIZE=16",
        "-DLIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY=0",
        "-DLIGHTWEIGHT_POOL_VALIDATE_ON_BORROW=Yes",
        "-DLIGHTWEIGHT_SHARED=1",
        "-DNOMINMAX",
        "-DWIN32_LEAN_AND_MEAN",
        "-DWINVER=0x0A00",
        "-D_ITERATOR_DEBUG_LEVEL=2",
        "-D_LIB",
        "-D_VC80_UPGRADE=0x0600",
        "-D_WIN32_WINDOWS=0x0A00",
        "-D_WIN32_WINNT=0x0A00",
        R"(-ID:\Lastrada\src)",
        R"(-imsvcC:\Program Files (x86)\Windows Kits\10\include\10.0.26100.0\ucrt)",
        R"(-imsvcC:\Program Files (x86)\Windows Kits\10\include\10.0.26100.0\um)",
        R"(-imsvcC:\Program Files (x86)\Windows Kits\10\include\10.0.26100.0\shared)",
        R"(-imsvcD:\Lastrada\out\build\win64-clangcl-ninja-debug\vcpkg_installed\x64-windows\include)",
        "/DWIN32",
        "/D_WINDOWS",
        "/EHsc",
        "/Ob0",
        "/Od",
        "/RTC1",
        "-D_DEBUG",
        "-clang:-std=c++23",
        "-MDd",
        "-Z7",
        "/clang:-Wno-non-pod-varargs",
        "/clang:-Wno-unused-function",
        "/clang:-Wno-unused-variable",
        "/clang:-Wno-unused-value",
        "/clang:-Wno-unused-local-typedef",
        "/clang:-Wno-backslash-newline-escape",
        "/clang:-Wno-reorder-ctor",
        "/clang:-Wno-array-parameter",
        "/clang:-Wno-parentheses",
        "/clang:-Wno-switch",
        "/clang:-Wno-varargs",
        "/clang:-Wno-unused-but-set-variable",
        "/clang:-Wno-misleading-indentation",
        "/clang:-Wno-overloaded-virtual",
        "/clang:-Wno-microsoft-template",
        "/clang:-Wno-comment",
        "/clang:-Wno-return-type-c-linkage",
        "/clang:-Wno-delete-non-abstract-non-virtual-dtor",
        "/clang:-Wno-sometimes-uninitialized",
        "/clang:-Wno-missing-braces",
        "/clang:-Wno-unused-command-line-argument",
        "/clang:-Wno-trigraphs",
        "/clang:-fno-delayed-template-parsing",
        "/EHsc",
        "/Oy-",
        "/bigobj",
        "/FC",
        "/diagnostics:classic",
        "/nologo",
        "/GS",
        "/Zc:wchar_t",
        "/external:W0",
        "/wd4251",
        "/wd4275",
        "/wd4464",
        "/wd4714",
        "/wd4820",
        "/wd4828",
        "/wd4996",
        "/wd5045",
        "/Zc:forScope",
        "/Zc:inline",
        "/W3",
        "/WX",
        "/source-charset:utf-8",
        "/clang:-fdebug-compilation-dir=.",
        "/clang:-fcoverage-compilation-dir=.",
        "-gno-codeview-command-line",
        R"(/Fosrc\Toolbox\CMakeFiles\Toolbox.dir\Diagram.cpp.obj)",
        R"(/Fdsrc\Toolbox\CMakeFiles\Toolbox.dir\Toolbox.pdb)",
        "-c",
        "--",
        R"(D:\Lastrada\src\Toolbox\Diagram.cpp)",
    };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    // The client's own construction of the remote line, target pin included.
    auto const remote = RemoteCompileArgs(cmd, argv, "x86_64-pc-windows-msvc19.51.36252");
    INFO("the launcher refused: " << remote.error_or(""));
    REQUIRE(remote.has_value());
    REQUIRE(std::ranges::contains(*remote, "-clang:-std=c++23"));

    // Every argument, asked one at a time, so a failure names the one refused rather
    // than only the first.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    for (auto const& argument: *remote)
    {
        INFO("argument " << argument);
        CHECK(IsAcceptableJobArgument(argument, clangCl));
    }

    // And through the worker's own runner, which is what a lease actually reaches.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "clang-cl", argv.front() } }, ToolchainSurvey::Completed() };
    auto job = Job(*remote);
    job.fingerprint = "clang-cl";
    auto const outcome = jobs.Run(job);
    INFO("the worker refused: " << (outcome.has_value() ? std::string {} : outcome.error().detail));
    REQUIRE(outcome.has_value());
    CHECK(std::ranges::contains(runner.Argv(), "-clang:-std=c++23"));
}

TEST_CASE("A refused pass-through is named whole, as the client sent it", "[compile-job][clang-cl]")
{
    // The node condition `refused-compile-arguments` names what was refused, and an
    // operator copies that name into `--allow-compile-arg`. Naming the INNER argument
    // would hand them a spelling that matches nothing the client sends.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs {
        runner, scratch.Path(), { { "clang-cl", R"(C:\LLVM\bin\clang-cl.exe)" } }, ToolchainSurvey::Completed()
    };
    auto job = Job({ "/O2", "-clang:-fno-such-flag" });
    job.fingerprint = "clang-cl";
    auto const outcome = jobs.Run(job);
    REQUIRE_FALSE(outcome.has_value());
    CHECK(outcome.error() == JobRefusal::RejectedArgument);
    // The WHOLE list (#1681 names every refused argument): `/O2` passed, so the pass-through is the
    // only name, whole -- and judged for the driver that unwraps it, so asking that driver's rules
    // again about the name reaches the inner argument as the worker did.
    REQUIRE(outcome.error().subjects.size() == 1);
    CHECK(outcome.error().subjects.front().argument == "-clang:-fno-such-flag");
    CHECK(outcome.error().subjects.front().judgedFor == Flavor::ClangCl);
    CHECK(runner.Argv().empty());
}

TEST_CASE("Of the external-header family, what decides warnings travels and the directories never do", "[compile-job][msvc]")
{
    // The rows are drawn from a measurement (see the `external:W` row): the level and
    // `templates-` change what a compile of preprocessed text reports under `/WX`, so they
    // must reach the worker; `anglebrackets` is inert there and travels so its builds still
    // dispatch; the directories are paths the pragmas in the text already stand in for.
    auto const& cl = DriverOf(Flavor::Cl);
    for (auto const* flag:
         { "-external:W0", "/external:W0", "/external:W4", "/external:templates-", "-external:anglebrackets" })
    {
        INFO("travels: " << flag);
        CHECK(IsAcceptableJobArgument(flag, cl));
    }

    // Refused by ROW, which is what an operator entry cannot reach: `/external:I` is an
    // include path like `/I`, and `/external:env:` reads include paths from THIS machine.
    std::vector<std::string> const operatorAllowed { "/external:Idep", "/external:env:INCLUDE" };
    for (auto const* flag: { "/external:Idep", "-external:IC:\\deps\\src", "/external:env:INCLUDE" })
    {
        INFO("refused: " << flag);
        CHECK_FALSE(IsAcceptableJobArgument(flag, cl));
        CHECK_FALSE(IsAcceptableJobArgument(flag, cl, operatorAllowed));
    }

    // And a value on the level cannot smuggle a path, which is the shape rule inside the row.
    CHECK_FALSE(IsAcceptableJobArgument("/external:W0/../x", cl));
}

TEST_CASE("A compiler this worker cannot classify refuses the JOB, not its arguments", "[compile-job]")
{
    // Two things go wrong if the fail-safe only gates arguments. The refusal surfaces
    // as `RejectedArgument`, so an operator watching that counter climb concludes the
    // fleet's FLAGS are wrong when the answer is this node's `--toolchain` -- and a
    // refusal's wire code and its counter are meant to be one fact. Worse, a job with
    // an EMPTY argument list has nothing to refuse, so it would sail past the argument
    // loop and spawn a driver whose command-line dialect this worker does not know.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "mystery", "/opt/weird/xlc" } }, ToolchainSurvey::Completed() };

    auto job = Job({});
    job.fingerprint = "mystery";
    auto const empty = jobs.Run(job);
    REQUIRE_FALSE(empty.has_value());
    CHECK(empty.error() == JobRefusal::CompilerUnclassified);
    CHECK(runner.Argv().empty()); // and nothing was spawned

    // NOT `SpawnFailed`, which is where this was answered until #264. Asserting the
    // enumerator alone would pass under either, since both refuse the job and neither
    // spawns anything -- so what is pinned is that it is not the other one. A worker
    // that cannot RUN its compiler and one that cannot NAME it are two operator
    // problems with two remedies.
    CHECK(empty.error() != JobRefusal::SpawnFailed);

    // The same answer with arguments present, rather than the argument being blamed.
    job.args = { "-O2" };
    auto const withArgs = jobs.Run(job);
    REQUIRE_FALSE(withArgs.has_value());
    CHECK(withArgs.error() == JobRefusal::CompilerUnclassified);
    CHECK(withArgs.error() != JobRefusal::RejectedArgument);
}

TEST_CASE("CompileKilled: a killed compiler is a refusal naming its cause, never a compile outcome", "[compile-job]")
{
    // A compiler killed for memory did not answer the client's question, so its exit code must not
    // reach the client as the compile's: a refusal sends the client to compile locally, which is
    // the only place the TU's true answer -- and its true peak -- can come from.
    using Pace::Platform::CompileKill;
    struct Case
    {
        CompileKill cause;
        std::string_view word;
    };
    for (auto const& [cause, word]: { Case { .cause = CompileKill::Ceiling, .word = "ceiling" },
                                      Case { .cause = CompileKill::Shed, .word = "shed" },
                                      Case { .cause = CompileKill::Signal, .word = "killed" } })
    {
        INFO("cause: " << word);
        ScriptedRunner runner;
        runner.ScriptKilled(cause);
        runner.ScriptPeak(5'000'000'000ULL);
        ScratchDirectory scratch { "pace-jobtest" };
        CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };

        auto const result = jobs.Run(Job());
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error() == JobRefusal::CompileKilled);
        CHECK(result.error().killed == std::optional { cause });
        CHECK(result.error().detail.contains(word));
        // The source the worker was compiling, as it named it in scratch.
        CHECK(result.error().detail.contains("a.cpp"));
        CHECK(CompileKillWord(cause) == word);
    }

    // The control: a compiler that ran and failed WITHOUT being killed is the client's answer,
    // exit code and all -- the exit code a kill would also produce is not what decides.
    ScriptedRunner failing;
    failing.ScriptExit(1);
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { failing, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };
    auto const failed = jobs.Run(Job());
    REQUIRE(failed.has_value());
    CHECK(failed->exitCode == 1);

    // And 137 itself, unattributed, is still an outcome: only the runner's `killed` decides.
    ScriptedRunner exited137;
    exited137.ScriptExit(137);
    CompileJobRunner jobs137 { exited137, scratch.Path(), { { "gcc-13", "g++" } }, ToolchainSurvey::Completed() };
    auto const plain = jobs137.Run(Job());
    REQUIRE(plain.has_value());
    CHECK(plain->exitCode == 137);
}

TEST_CASE("A refusal names the offending argument without echoing arbitrary bytes", "[compile-job]")
{
    // `detail` is encoded into the reply message and lands in the client's fallback
    // log, so client-supplied bytes are capped and reduced to printable ASCII where
    // the refusal is built -- once, rather than at each future producer.
    auto const control = JobError::RejectedArgumentNaming(std::string { "-W" } + '\x1b' + "[31mred" + '\n', Flavor::Gcc);
    CHECK(control.reason == JobRefusal::RejectedArgument);
    CHECK(control.detail.contains("-W?[31mred?"));
    // No control byte survives, so no terminal escape reaches a log.
    CHECK(std::ranges::none_of(control.detail, [](char c) { return c >= 0 && c < 0x20; }));

    // A long argument is truncated rather than reflected whole.
    auto const huge = JobError::RejectedArgumentNaming(std::string(4096, 'x'), Flavor::Gcc);
    CHECK(huge.detail.size() < 200);
    CHECK(huge.detail.contains("..."));

    // A non-ASCII byte becomes `?`, so the message is valid UTF-8 whatever arrived --
    // which the fleet requires of text a peer sent.
    auto const invalid = JobError::RejectedArgumentNaming("-W\xff\xfe", Flavor::Gcc);
    CHECK(invalid.detail.contains("-W??"));

    // Each of those names something that is not the argument, so none says which driver judged
    // it: asked of the rules again, `-W?[31mred?` is a different argument from the one refused.
    // An argument named verbatim keeps its driver, which is what lets a reader re-ask the rules.
    for (auto const* reduced: { &control, &huge, &invalid })
    {
        REQUIRE(reduced->subjects.size() == 1);
        CHECK_FALSE(reduced->subjects.front().judgedFor.has_value());
    }
    auto const verbatim = JobError::RejectedArgumentNaming("-fanalyzer", Flavor::Gcc);
    REQUIRE(verbatim.subjects.size() == 1);
    CHECK(verbatim.subjects.front().judgedFor == Flavor::Gcc);
}

TEST_CASE("A runner names every argument it refuses, not the first", "[compile-job][refused-arguments]")
{
    // #1681. Stopping at the first refused argument named one per refusal, so an operator admitting
    // it with `--allow-compile-arg` met the next only after a reload -- four rounds for one clang-cl
    // line. Every refused argument is named, each once, in the order the job carried them; the
    // allowed ones around them are not.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };
    auto const refused = jobs.Run(Job({ "-O2", "-fanalyzer", "-Wall", "-fnew-flag", "-fanalyzer", "-Xclang" }));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == JobRefusal::RejectedArgument);
    CHECK(runner.Argv().empty());

    std::vector<std::string> named;
    for (auto const& subject: refused.error().subjects)
    {
        named.push_back(subject.argument);
        CHECK(subject.judgedFor == Flavor::Gcc);
    }
    CHECK(named == std::vector<std::string> { "-fanalyzer", "-fnew-flag", "-Xclang" });
    CHECK(refused.error().detail
          == "arguments -fanalyzer, -fnew-flag, -Xclang are not on this worker's accepted-flag list for its driver "
             "family");
}

TEST_CASE("A single refused argument keeps the sentence it always had", "[compile-job][refused-arguments]")
{
    // The launcher records this sentence in its invocation log and its tests read it, so naming
    // EVERY argument must not reword the common case of one.
    constexpr std::string_view Sentence =
        "argument -fanalyzer is not on this worker's accepted-flag list for its driver family";
    CHECK(JobError::RejectedArgumentNaming("-fanalyzer", Flavor::Gcc).detail == Sentence);

    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };
    auto const refused = jobs.Run(Job({ "-O2", "-fanalyzer", "-fanalyzer" }));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().detail == Sentence);
    CHECK(refused.error().subjects.size() == 1);
}

TEST_CASE("A refusal naming more arguments than fit counts the rest, and keeps every one",
          "[compile-job][refused-arguments]")
{
    // The sentence rides the reply into the client's log, so it is cut where the node's own row
    // would be -- with how many were left out SAID rather than the list stopping mid-name. The
    // subjects, which the node lists from, keep every argument whatever the sentence holds.
    std::vector<std::string> many;
    for (auto const index: std::views::iota(0, 40))
        many.push_back(std::format("-fdistinct-refused-argument-{:02}", index));
    auto const error = JobError::RejectedArgumentsNaming(many, Flavor::Gcc);

    CHECK(error.detail.size() <= Pace::CompileCacheWire::MaxConditionDetailBytes);
    CHECK(error.detail.starts_with("arguments -fdistinct-refused-argument-00, "));
    CHECK(error.detail.ends_with(" are not on this worker's accepted-flag list for its driver family"));
    auto const said = static_cast<std::size_t>(
        std::ranges::count_if(many, [&](std::string const& argument) { return error.detail.contains(argument); }));
    REQUIRE(said > 0);
    REQUIRE(said < many.size());
    // The FIRST ones are the ones named, and the count is of exactly the rest.
    CHECK(std::ranges::all_of(many | std::views::take(said),
                              [&](std::string const& argument) { return error.detail.contains(argument); }));
    CHECK(error.detail.contains(std::format(" and {} more are not", many.size() - said)));
    CHECK(error.subjects.size() == many.size());
}

TEST_CASE("The output flag follows the worker's own driver family", "[compile-job]")
{
    // `cl` does not accept `-o`. Hard-coding it meant MSVC wrote `tu.obj` beside
    // the source, exited 0, and the worker then found nothing at the path it had
    // asked for -- so it refused the job and distribution never worked on Windows
    // at all, while reporting "storage write failed" about it.
    //
    // The family comes from the worker's OWN configured compiler, never from
    // anything the client sent, which is the same rule that decides which program
    // runs at all.
    SECTION("an MSVC toolchain gets /Fo, fused")
    {
        ScriptedRunner runner;
        ScratchDirectory scratch { "pace-jobtest" };
        CompileJobRunner jobs {
            runner, scratch.Path(), { { "msvc", R"(C:\MSVC\bin\cl.exe)" } }, ToolchainSurvey::Completed()
        };

        auto job = Job({});
        job.fingerprint = "msvc";
        (void) jobs.Run(job);

        auto const& argv = runner.Argv();
        REQUIRE(!argv.empty());
        CHECK(std::ranges::any_of(argv, [](std::string const& a) { return a.starts_with("/Fo"); }));
        // A bare `-o` would be consumed by cl as something else entirely.
        CHECK(std::ranges::find(argv, "-o") == argv.end());
    }

    SECTION("a GNU toolchain still gets -o")
    {
        ScriptedRunner runner;
        ScratchDirectory scratch { "pace-jobtest" };
        CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

        (void) jobs.Run(Job({}));

        auto const& argv = runner.Argv();
        REQUIRE(!argv.empty());
        CHECK(std::ranges::any_of(argv, [](std::string const& a) { return a.starts_with("-o"); }));
        CHECK(std::ranges::none_of(argv, [](std::string const& a) { return a.starts_with("/Fo"); }));
    }
}

TEST_CASE("Concurrent jobs each get their OWN object rather than a sibling's", "[compile-job]")
{
    // The reason this exists: since #213 a worker runs `slots` compiles at once
    // through ONE CompileJobRunner, so the per-job scratch directory has to be
    // unique across threads and not merely across calls. It was derived from a plain
    // `++`, and every path below it -- the source, and the hard-coded `tu.o` -- is
    // inside it. Two jobs landing on the same number therefore compiled into the
    // same file and one returned the OTHER's object, which its client then cached
    // under its own key. A worker that answers with the wrong object is worse than
    // one that answers with nothing.
    //
    // Asserting on the returned BYTES is the point. The counters agree in both
    // worlds; only the payload tells them apart.
    //
    // A few rounds rather than one, but no illusions about what that buys: measured
    // against the defect, one round caught it in 50 runs out of 300 and thirty-two
    // rounds caught it in exactly the same proportion. A lost update is a race, and
    // a black-box test cannot make one certain.
    //
    // What this case IS certain about is the shape: any regression that gives two
    // concurrent jobs the same path -- a shared directory, a fixed object name --
    // fails it every time, because the barrier guarantees the overlap. The race on
    // the counter itself is caught deterministically by ThreadSanitizer, which is
    // why `Run` being callable from several threads is written down in its docs.
    constexpr std::size_t Rounds = 4;

    ScratchDirectory scratch { "pace-jobtest" };
    OverlappingEchoRunner runner;
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    // Same source NAME, different source TEXT -- exactly the case a shared scratch
    // directory collapses, and exactly what a real fleet does when two machines
    // compile their own `main.cpp` on the same worker.
    std::array<std::string, OverlappingEchoRunner::Overlap> const texts { "int a = 1;", "long b = 2;" };

    // Rendered back to text so a failure names the bytes rather than their length.
    auto const asText = [](std::vector<std::byte> const& bytes) {
        std::string out;
        out.reserve(bytes.size());
        for (auto const byte: bytes)
            out.push_back(static_cast<char>(byte));
        return out;
    };

    for (auto const round: std::views::iota(std::size_t { 0 }, Rounds))
    {
        INFO("round " << round);
        std::array<std::expected<CompileOutcome, JobError>, OverlappingEchoRunner::Overlap> results {};

        // Both threads enter Run() together rather than whenever they happen to be
        // scheduled. Without this the first job can finish before the second starts,
        // and the round reports a pass having never overlapped at all.
        std::latch start { static_cast<std::ptrdiff_t>(OverlappingEchoRunner::Overlap) };

        {
            std::vector<std::jthread> threads;
            for (auto const index: std::views::iota(std::size_t { 0 }, OverlappingEchoRunner::Overlap))
                threads.emplace_back([&, index] {
                    auto job = Job();
                    job.preprocessed = texts.at(index);
                    start.arrive_and_wait();
                    // No Catch2 macro on this thread: the assertion macros are not
                    // thread-safe, so the answer is carried back and checked below.
                    results.at(index) = jobs.Run(job);
                });
        } // joined

        for (auto const index: std::views::iota(std::size_t { 0 }, OverlappingEchoRunner::Overlap))
        {
            INFO("job " << index);
            REQUIRE(results.at(index).has_value());
            REQUIRE(asText(results.at(index)->object) == texts.at(index));
        }

        runner.NextRound();
    }
}

namespace
{
/// A runner that parks inside the compile until a case lets it out.
///
/// What makes the case below mean anything. The hazard is a job holding a reference
/// into the toolchain map across the compile, so a test that replaces the map before
/// or after `Run` proves nothing at all -- the replacement has to land while a job is
/// provably inside, which is what the two latches buy.
class ParkingRunner final: public IProcessRunner
{
  public:
    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        return RunCaptureSplit(argv);
    }

    CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        // Recorded BEFORE parking, so the case can see which compiler was chosen
        // while it still has the chance to swap the map.
        _argv.assign(argv.begin(), argv.end());
        _inside.count_down();
        _release.wait();
        Test::WriteStubObject(_argv);
        return CompileRun { .exitCode = 0, .out = {}, .err = {} };
    }

    /// Block until a job is inside the compile. Bounded by the latch rather than by
    /// a sleep: this returns when the job arrives and never before.
    void WaitUntilInside()
    {
        _inside.wait();
    }

    /// Let the parked job finish.
    void Release()
    {
        _release.count_down();
    }

    [[nodiscard]] std::vector<std::string> const& Argv() const noexcept
    {
        return _argv;
    }

  private:
    std::latch _inside { 1 };
    std::latch _release { 1 };
    std::vector<std::string> _argv;
};
} // namespace

TEST_CASE("A worker serves the toolchains it was last given, not the ones it started with", "[compile-job]")
{
    // #238. A node fingerprints its machine once at startup and then lives for weeks,
    // so a compiler patched in place -- a distro upgrade, a Windows SDK update --
    // leaves it advertising the pre-upgrade digest while spawning the post-upgrade
    // compiler. Clients then get objects built by a compiler they did not key against
    // and store them in the shared cache under the old key, where the whole fleet
    // reads them.
    //
    // The node's remedy is to re-survey and hand the new set down. Both halves are
    // asserted here, and the first is the load-bearing one: the fingerprint this
    // worker can no longer honour must STOP being served. `UnknownFingerprint` is the
    // existing answer for that, so the client falls back to a local compile with no
    // new refusal, wire code or counter invented for the case.
    ScriptedRunner runner;
    ScratchDirectory const scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    REQUIRE(jobs.Run(Job()).has_value());
    CHECK(jobs.Fingerprints() == std::vector<std::string> { "gcc-13" });

    jobs.ReplaceToolchains({ { "gcc-14", "/opt/real/g++" } });

    // Replaced, never merged: a set that kept the old entry would leave the
    // wrong-object path open forever, which is the whole defect.
    CHECK(jobs.Fingerprints() == std::vector<std::string> { "gcc-14" });
    auto const stale = jobs.Run(Job());
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error() == JobRefusal::UnknownFingerprint);

    // And the new identity IS served, so a machine rejoins the fleet under the
    // toolchain it now has rather than dropping out of it.
    auto fresh = Job();
    fresh.fingerprint = "gcc-14";
    CHECK(jobs.Run(fresh).has_value());
}

TEST_CASE("A job already inside a compile keeps the compiler it looked up", "[compile-job]")
{
    // The hazard the change above would otherwise have introduced, and it is not a
    // theoretical one: `Run` used to hold the map's ITERATOR and dereference it twice
    // far downstream -- after the scratch directory was created and the whole
    // preprocessed source written -- on the two lines that decide which program
    // executes and which driver family names its output flag. A replacement landing
    // in that window left both reading freed memory.
    //
    // So the compiler is copied out under the lock at lookup, and the copy is what
    // the rest of the job uses. That also gives the honest answer: a job already
    // admitted finishes against the compiler its client was told it would get, rather
    // than half against one and half against another.
    ParkingRunner runner;
    ScratchDirectory const scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/before/g++" } }, ToolchainSurvey::Completed() };

    std::expected<CompileOutcome, JobError> outcome;
    std::thread worker { [&] { outcome = jobs.Run(Job()); } };

    // The replacement lands while the job is provably inside the compile, which is
    // the only arrangement that exercises the window at all. Written the obvious way
    // -- replace, then run -- this case would pass against the dangling iterator too.
    runner.WaitUntilInside();
    jobs.ReplaceToolchains({ { "gcc-13", "/opt/after/g++" } });
    runner.Release();
    worker.join();

    REQUIRE(outcome.has_value());
    REQUIRE_FALSE(runner.Argv().empty());
    CHECK(runner.Argv().front() == "/opt/before/g++");

    // And the NEXT job takes the new one, so what the case above proves is that the
    // replacement was survived rather than ignored.
    ScriptedRunner after;
    CompileJobRunner replaced { after, scratch.Path(), { { "gcc-13", "/opt/before/g++" } }, ToolchainSurvey::Completed() };
    replaced.ReplaceToolchains({ { "gcc-13", "/opt/after/g++" } });
    REQUIRE(replaced.Run(Job()).has_value());
    REQUIRE_FALSE(after.Argv().empty());
    CHECK(after.Argv().front() == "/opt/after/g++");
}

// --- the compilation-directory mapping (#506) --------------------------------

TEST_CASE("A worker asked for no mapping adds no rule", "[compile-job][prefix-map]")
{
    // The case the whole design turns on, and it is a SUCCESS rather than a refusal: a
    // build that maps nothing must get an object recording no directory it did not ask
    // for, so an absent pair is not an error and not an invitation for the worker to
    // pick a token of its own.
    auto const rules = WorkerPrefixMapRules("/var/lib/pace-node", "", "", DriverFamily::Gnu);
    REQUIRE(rules.has_value());
    CHECK(rules->empty());
}

TEST_CASE("An empty replacement maps a directory to nothing, and is legal", "[compile-job][prefix-map]")
{
    // `-fdebug-prefix-map=<builddir>=` is a standard reproducible-build spelling, and
    // `MatchPathValueFlag` reports it as a directory with an empty replacement -- so a
    // client using it sends exactly that. Refusing it as "half a pair" cost such a build
    // distribution entirely: every TU paid a scheduler grant and a worker round trip and
    // then compiled locally anyway.
    auto const rules = WorkerPrefixMapRules("/scratch", "/home/ci/build", "", DriverFamily::Gnu);
    REQUIRE(rules.has_value());
    CHECK(*rules == std::vector<std::string> { "-fdebug-prefix-map=/home/ci/build=", "-fdebug-prefix-map=/scratch=" });
}

TEST_CASE("A worker refuses a replacement with no directory to replace", "[compile-job][prefix-map]")
{
    // The one genuinely malformed half: a replacement with no left-hand side would map
    // everything. The DIRECTORY is what says whether a mapping is in force, so this is
    // not "maps nothing" and must not be read as it.
    auto const rules = WorkerPrefixMapRules("/scratch", "", ".", DriverFamily::Gnu);
    REQUIRE_FALSE(rules.has_value());
    CHECK(rules.error() == JobRefusal::RejectedArgument);
}

TEST_CASE("A worker drops its own rule when that rule would swallow the client's paths", "[compile-job][prefix-map]")
{
    // THE regression case for the shipped Linux deployment. A prefix-map rule appends
    // the unmatched tail, so a worker directory of `/` rewrites `/home/ci/build` to
    // `.home/ci/build` and every system header to `.usr/include/...`. And `/` is the
    // production value: `pace-node.service` sets no `WorkingDirectory=`,
    // and `PosixDaemonHost` calls `chdir("/")` on the daemonize path.
    //
    // Measured on gcc 14.2.0 with both rules present and this one last:
    // `DW_AT_comp_dir` came back `.tmp/l506d/client`, and every system header read
    // `.usr/include/...`. That is a WRONG object under a correct key -- strictly worse
    // than the unmapped directory #506 is about.
    //
    // The client's rule still lands, which is what keeps the gcc case fully mapped.
    auto const atRoot = WorkerPrefixMapRules("/", "/home/ci/build", ".", DriverFamily::Gnu);
    REQUIRE(atRoot.has_value());
    CHECK(*atRoot == std::vector<std::string> { "-fdebug-prefix-map=/home/ci/build=." });

    // Not only the root: any worker directory the client's own lies under.
    auto const above = WorkerPrefixMapRules("/home/ci", "/home/ci/build", ".", DriverFamily::Gnu);
    REQUIRE(above.has_value());
    CHECK(*above == std::vector<std::string> { "-fdebug-prefix-map=/home/ci/build=." });

    // And a worker directory that merely RESEMBLES the client's still gets its rule:
    // the test is containment, because a byte prefix is what the driver applies.
    auto const beside = WorkerPrefixMapRules("/home/cix", "/home/ci/build", ".", DriverFamily::Gnu);
    REQUIRE(beside.has_value());
    CHECK(beside->size() == 2);
}

TEST_CASE("A worker refuses when its OWN directory cannot be spelled", "[compile-job][prefix-map]")
{
    // The value the client did not send, so it is the WORKER's fault -- blaming a client
    // for a property of the machine it was sent to sends an operator to the wrong end of
    // the fleet. Checked at all because the header's argument for the alphabet is that
    // these are spliced onto a command line, and this is the value that used to skip it.
    for (auto const& bad: { std::string { "/scratch dir" }, std::string { "/scratch\"quoted" }, std::string {} })
    {
        INFO("worker directory: " << bad);
        auto const rules = WorkerPrefixMapRules(bad, "/home/ci/build", ".", DriverFamily::Gnu);
        REQUIRE_FALSE(rules.has_value());
        CHECK(rules.error() == JobRefusal::SpawnFailed);
    }
}

TEST_CASE("A worker maps BOTH candidate directories to the client's replacement", "[compile-job][prefix-map]")
{
    // The fix, and the shape the end-to-end fixture corrected. WHICH directory a
    // dispatched object records is the driver's answer: gcc's `-fworking-directory` is
    // implicit under `-g` and puts the CLIENT's directory into the preprocessed text,
    // which the worker's compile then adopts, while clang emits no such marker and the
    // worker's own directory is what shows.
    //
    // Measured on gcc 14.2.0 and clang 20.1.2, reading `DW_AT_comp_dir` off the
    // worker's object: `g++ -E -g` records the CLIENT's directory, `g++ -E` and
    // `clang++ -E`/`-E -g` record the WORKER's. Mapping only the worker's own left gcc
    // recording the client's UNMAPPED path -- which the fleet fixture's object
    // comparison cannot see, and reading `comp_dir` can.
    auto const rules = WorkerPrefixMapRules("/var/lib/pace-node", "/home/ci/out/build/x", ".", DriverFamily::Gnu);
    REQUIRE(rules.has_value());
    CHECK(*rules
          == std::vector<std::string> { "-fdebug-prefix-map=/home/ci/out/build/x=.",
                                        "-fdebug-prefix-map=/var/lib/pace-node=." });
}

TEST_CASE("Every prefix-map row is spelled with its own separator, both times", "[compile-job][prefix-map]")
{
    // Each rule is assembled from the row's spelling and its `valueTailSeparator`, and
    // that one character stands for two different things: the join between the flag and
    // its value, and the split inside that value. They are the same character for every
    // row the table can hold today, and that is an assumption rather than a fact.
    for (PathValueFlag const& row: PathValueFlags())
    {
        if (row.role != PathValueRole::PrefixMap)
            continue;
        INFO("row: " << row.spelling);
        auto const rules = WorkerPrefixMapRules("/scratch/dir", "/client/dir", "TOKEN", row.families);
        REQUIRE(rules.has_value());
        for (auto const& rule: *rules)
        {
            INFO("rule: " << rule);

            // THE assertion of this case. The round trip below does not pin the join
            // and the first version of this case was exactly that: `StripJoinSeparator`
            // accepts every character in `JoinSeparators` by design, so a rule emitted
            // as `-fdebug-prefix-map:/scratch/dir=TOKEN` parses back with the same head
            // and the same tail -- measured, by spelling the join `:` in the production
            // code and watching all five assertions still pass.
            CHECK(rule.starts_with(std::string { row.spelling } + row.valueTailSeparator));

            // Kept beside it because it pins a different thing -- that the replacement
            // lands after the directory rather than before it -- but it is NOT what
            // catches a wrong join. Neither says what a real driver accepts; nothing in
            // this tree can.
            auto const parsed = MatchPathValueFlag(rule, IntroducersOf(row.families), row.families);
            REQUIRE(parsed.has_value());
            CHECK(Unwrap(parsed).flag.role == PathValueRole::PrefixMap);
            CHECK(Unwrap(parsed).valueTail == std::string { row.valueTailSeparator } + "TOKEN");
        }
    }
}

TEST_CASE("A worker refuses a value carrying the ROW's own separator", "[compile-job][prefix-map]")
{
    // Asked of the row rather than left to the alphabet, so the guard cannot fail OPEN
    // when the table grows. `CmdLine.hpp` names the row it expects next --
    // `-fprofile-prefix-map`, a `<path>:<something>` spelling -- and `:` is IN the
    // alphabet, because a Windows absolute path begins `C:\`. An alphabet-only guard
    // would admit a value containing that new separator and emit a rule the driver
    // splits in the wrong place.
    //
    // Driven off the table for the same reason the production code is: this stays
    // meaningful when a second row arrives.
    for (PathValueFlag const& row: PathValueFlags())
    {
        if (row.role != PathValueRole::PrefixMap)
            continue;
        INFO("row: " << row.spelling);
        auto const carrying = std::string { "/home/ci/a" } + row.valueTailSeparator + "b";

        // A client's value is the CLIENT's fault...
        auto const client = WorkerPrefixMapRules("/scratch", carrying, ".", row.families);
        REQUIRE_FALSE(client.has_value());
        CHECK(client.error() == JobRefusal::RejectedArgument);

        // ...and this worker's own directory is the WORKER's. The attribution is the
        // point: blaming a client for a property of the machine it was sent to sends an
        // operator to the wrong end of the fleet.
        auto const worker = WorkerPrefixMapRules(carrying, "/client/dir", ".", row.families);
        REQUIRE_FALSE(worker.has_value());
        CHECK(worker.error() == JobRefusal::SpawnFailed);
    }
}

TEST_CASE("A worker refuses a value it will not put on a command line", "[compile-job][prefix-map]")
{
    // Peer text that ends up inside an artefact, so both halves are bounded and
    // restricted before they are spelled. Refused rather than dropped: dropping it
    // silently returns an object whose compilation directory disagrees with a locally
    // built one under the same key, which is the defect this closes.
    for (auto const& bad: { std::string { "a b" }, std::string { "a\"b" }, std::string { "a\nb" } })
    {
        INFO("value: " << bad);
        CHECK(WorkerPrefixMapRules("/scratch", "/client/dir", bad, DriverFamily::Gnu).error()
              == JobRefusal::RejectedArgument);
        CHECK(WorkerPrefixMapRules("/scratch", bad, ".", DriverFamily::Gnu).error() == JobRefusal::RejectedArgument);
    }

    // ONE ceiling, and this case used to assert two. It said a replacement is a
    // relative path and a directory an absolute one, so 300 bytes must be refused as
    // one and accepted as the other -- correct about a rule's `<to>`, and about a value
    // that never reaches this function. What arrives is `<to>` plus the client's
    // directory tail (see the note on the bound), so its length tracks the DIRECTORY,
    // and a 300-byte one is exactly as ordinary on this side as on the other. The case
    // above builds such a value through the real producer and requires it accepted;
    // this one keeps the ceiling itself honest.
    //
    // Both halves at 300 -- accepted, because neither is remarkable.
    CHECK(WorkerPrefixMapRules("/scratch", "/client/dir", std::string(300, '.'), DriverFamily::Gnu).has_value());
    CHECK(WorkerPrefixMapRules("/scratch", std::string(300, '.'), ".", DriverFamily::Gnu).has_value());

    // And both halves past it -- refused, so removing the ceiling is still caught.
    CHECK(WorkerPrefixMapRules("/scratch", std::string(5000, '.'), ".", DriverFamily::Gnu).error()
          == JobRefusal::RejectedArgument);
    CHECK(WorkerPrefixMapRules("/scratch", "/client/dir", std::string(5000, '.'), DriverFamily::Gnu).error()
          == JobRefusal::RejectedArgument);
}

TEST_CASE("A shallow rule over a deep build directory still distributes", "[compile-job][prefix-map]")
{
    // The producer and the consumer, in one case, because the defect lived exactly
    // between them and neither half shows it alone.
    //
    // `MappedCompileDirectory` does not send the rule's `<to>`. It sends `<to>` PLUS the
    // working directory's tail past the matched prefix, so the value's length tracks the
    // DIRECTORY, not the rule. Bounding it as though it were a rule's `<to>` refused an
    // ordinary build: mapping at a shallow prefix is standard reproducible-build
    // practice, and a deep-enough build directory under it then produced a replacement
    // over the old 256-byte ceiling. Every COMPILE for that build was refused, the
    // client fell back locally, and the build stopped distributing entirely -- while the
    // refusal blamed a client ARGUMENT for a value the launcher had derived.
    //
    // A hand-made string cannot catch that. This one is built the way the wire builds it.
    auto const deep = std::string { "/home/ci/" } + std::string(270, 'd') + "/build";
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-g", "-fdebug-prefix-map=/home/ci=." };

    auto const mapped = MappedCompileDirectory(argv, DriverFamily::Gnu, deep);
    REQUIRE(mapped.has_value());
    auto const& pair = Pace::Testing::Unwrap(mapped);

    // The value that actually travels is longer than the old ceiling, which is the
    // whole point -- if this ever stops holding the case has stopped testing anything.
    REQUIRE(pair.replacement.size() > 256);
    CHECK(pair.directory == deep);

    // And the worker must accept it. The directory is ordinary and so is the rule.
    CHECK(WorkerPrefixMapRules("/scratch", pair.directory, pair.replacement, DriverFamily::Gnu).has_value());
}

TEST_CASE("A worker accepts a non-ASCII replacement", "[compile-job][prefix-map]")
{
    // Deliberately wider than `SafeSourceName`, and the difference is what each string
    // becomes: a source name becomes a FILE on this worker, neither of these ever does.
    // A build directory with a non-ASCII component is ordinary, and refusing one would
    // cost that build distribution entirely.
    CHECK(WorkerPrefixMapRules("/scratch", "/client/b\xc3\xa4u", "./b\xc3\xa4u", DriverFamily::Gnu).has_value());
}

TEST_CASE("A worker accepts a Windows drive letter in either half", "[compile-job][prefix-map]")
{
    // A GNU-layout driver on Windows -- mingw, or plain clang -- is an ordinary client,
    // and its absolute paths begin `C:\`. Leaving `:` out of the safe set refused every
    // such client before the driver family was even consulted, so the refusal named the
    // wrong end of the fleet. Caught by the case below it, which expected a WORKER
    // refusal and got a client one.
    auto const rules = WorkerPrefixMapRules(R"(C:\scratch)", R"(C:\ci\build)", ".", DriverFamily::Gnu);
    REQUIRE(rules.has_value());
    CHECK(rules->front() == R"(-fdebug-prefix-map=C:\ci\build=.)");
}

TEST_CASE("A worker whose driver has no such flag refuses rather than pretending", "[compile-job][prefix-map]")
{
    // `cl` has no path-map switch and clang-cl's CodeView records are not remapped by
    // one, which is why the table's row is GNU-only. Emitting nothing and compiling
    // anyway would return an object recording a directory a locally mapped one does not,
    // under the same key.
    auto const rules = WorkerPrefixMapRules("C:/scratch", "C:/client", ".", DriverFamily::Msvc);
    REQUIRE_FALSE(rules.has_value());
    CHECK(rules.error() == JobRefusal::SpawnFailed);
}

TEST_CASE("A run appends both mappings after the client's own arguments", "[compile-job][prefix-map]")
{
    // AFTER the client's arguments, because both GNU drivers honour the LAST matching
    // rule. That ordering is defensive rather than reachable today, and saying so is
    // the point: a client's own `-fdebug-prefix-map` is dropped twice over -- by
    // `RemoteCompileArgs` as a path-valued flag, and again by this worker's allowlist,
    // which refuses any argument body carrying a path separator. So no client argument
    // can currently contend with these rules, and a case staging one would be asserting
    // against a command line no worker can receive.
    //
    // One of the two rules names THIS process's directory, which is what the compiler
    // inherits: `IProcessRunner` spawns with no directory of its own and every path the
    // runner passes is absolute. Asking `current_path()` here means the test predicts
    // the subject from the environment, which a construction-time seam on
    // `CompileJobRunner` would remove — and which would also make the "this worker's own
    // directory cannot be spelled" refusal reachable through `Run` rather than only
    // through the free function. That seam is deliberately not taken here: the only
    // production construction is the compile node's `main.cpp`, which is another lane.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    auto job = Job({ "-O2", "-DNDEBUG" });
    job.compileDir = "/home/ci/out/build/x";
    job.compileDirReplacement = ".";
    REQUIRE(jobs.Run(job).has_value());

    auto const own = std::format("-fdebug-prefix-map={}=.", std::filesystem::current_path().string());
    auto const& argv = runner.Argv();
    auto const atOwn = std::ranges::find(argv, own);
    auto const atClient = std::ranges::find(argv, "-fdebug-prefix-map=/home/ci/out/build/x=.");
    REQUIRE(atOwn != argv.end());
    REQUIRE(atClient != argv.end());
    CHECK(atClient > std::ranges::find(argv, "-DNDEBUG"));
    CHECK(atOwn < std::ranges::find(argv, "-c"));
}

TEST_CASE("A run asked for no mapping gets no DIRECTORY rule on the line", "[compile-job][prefix-map]")
{
    // The subject is the compilation-directory pair: a build that asked for no mapping
    // must not have one invented for it, or a worker hands a client that requested
    // nothing an object recording a directory neither machine has -- #506 pointing the
    // other way.
    //
    // **The source-name rule is a different question and is expected here** (#660). It
    // repairs a name this worker's own scratch layout put into the object rather than
    // honouring anything the client asked for, so it is emitted for a build that maps
    // nothing at all -- which is exactly the build whose dispatched object was recording
    // `job-N`. Told apart by its `<from>`, which is a path under this worker's scratch;
    // a directory rule's is the client's.
    //
    // The spelling comes off the table rather than a literal, so this stays true of a
    // second prefix-map row rather than passing because it is looking for the wrong flag.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    REQUIRE(jobs.Run(Job()).has_value());
    auto const root = std::filesystem::weakly_canonical(scratch.Path()).generic_string();
    for (PathValueFlag const& row: PathValueFlags())
    {
        if (row.role != PathValueRole::PrefixMap)
            continue;
        INFO("row: " << row.spelling);
        for (auto const& arg: runner.Argv())
        {
            if (!arg.starts_with(row.spelling))
                continue;
            INFO("argv entry: " << arg);
            auto const body = std::string_view { arg }.substr(std::string_view { row.spelling }.size() + 1);
            auto const from = body.substr(0, body.find(row.valueTailSeparator));
            CHECK(std::filesystem::weakly_canonical(from).generic_string().starts_with(root));
        }
    }
}

TEST_CASE("A run refuses a value the worker will not spell, and spawns nothing", "[compile-job][prefix-map]")
{
    // Counted as a rejected argument, which is what it is -- a value this worker will
    // not put on a command line -- so the existing refusal counter moves and the client
    // compiles locally rather than caching an object with a wrong directory.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.compileDir = "/home/ci/a=b";
    job.compileDirReplacement = ".";
    auto const result = jobs.Run(job);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == JobRefusal::RejectedArgument);
    CHECK(runner.Argv().empty());
}

TEST_CASE("The source-path rule sits between the directory rules and the source-name rule",
          "[compile-job][prefix-map][source-root]")
{
    // **The ORDER is the whole subject** (#883). All three rules can match one path --
    // an in-tree build's source lies under its build directory, and both drivers honour
    // the LAST matching rule -- so a rule emitted in the wrong place is silently
    // overridden and the object records a path the fix was supposed to remove, with
    // every counter reading normal and every other assertion here still passing.
    //
    // Asserting only that the rule is PRESENT is what would not test this: it is
    // present under the bug too. What distinguishes is where it sits relative to the
    // other two.
    //
    //   * after the compilation-directory rule, because this replacement is already
    //     the answer of every client-side rule applied in order -- it must outrank a
    //     rule reconstructing one of them;
    //   * before #660's source-name rule, which its own block requires to be last.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.compileDir = "/home/ci/out/build/x";
    job.compileDirReplacement = ".";
    job.sourceRoot = "/home/ci/out/build/x/src/a.cpp";
    job.sourceRootReplacement = "./src/a.cpp";
    REQUIRE(jobs.Run(job).has_value());

    auto const& argv = runner.Argv();
    auto const atClientDir = std::ranges::find(argv, "-fdebug-prefix-map=/home/ci/out/build/x=.");
    auto const atSourceRoot = std::ranges::find(argv, "-fdebug-prefix-map=/home/ci/out/build/x/src/a.cpp=./src/a.cpp");
    REQUIRE(atClientDir != argv.end());
    REQUIRE(atSourceRoot != argv.end());
    CHECK(atSourceRoot > atClientDir);

    // #660's rule, found by its left-hand side rather than by a literal: it names this
    // worker's scratch, which the test cannot spell without predicting the job counter.
    auto const atSourceName = std::ranges::find_if(
        argv, [](std::string const& arg) { return arg.starts_with("-fdebug-prefix-map=") && arg.ends_with("=a.cpp"); });
    REQUIRE(atSourceName != argv.end());
    CHECK(atSourceRoot < atSourceName);
}

TEST_CASE("A run given no source-path pair gets no rule naming a path off this worker",
          "[compile-job][prefix-map][source-root]")
{
    // A client that maps nothing must not have a mapping invented for it, which is the
    // compilation-directory rule pointing the other way. The distinguishing observation
    // is that NO emitted rule's left-hand side is a path this worker did not choose:
    // #660's rule is expected and names the scratch, so a check that merely counted
    // prefix-map arguments would pass under the bug.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    REQUIRE(jobs.Run(Job()).has_value());
    for (auto const& arg: runner.Argv())
        CHECK_FALSE(arg.starts_with("-fdebug-prefix-map=/home/ci/"));
}

TEST_CASE("Half a source-path pair is refused in both directions, and spawns nothing",
          "[compile-job][prefix-map][source-root]")
{
    // Unlike a DIRECTORY, where an empty replacement is a real reproducible-build
    // spelling (`-fdebug-prefix-map=<builddir>=`) and so the directory alone says
    // whether a mapping is in force. A source file mapped to nothing is not a spelling
    // of anything, and a replacement with no left-hand side would map everything -- so
    // both directions are malformed, and both are refused rather than half-applied.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    using Pair = std::pair<std::string, std::string>;
    auto const [root, replacement] = GENERATE(Pair { "/home/ci/src/a.cpp", "" }, Pair { "", "./src/a.cpp" });
    INFO("sourceRoot: [" << root << "] replacement: [" << replacement << "]");

    auto job = Job();
    job.sourceRoot = root;
    job.sourceRootReplacement = replacement;
    auto const result = jobs.Run(job);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == JobRefusal::RejectedArgument);
    CHECK(runner.Argv().empty());
}

TEST_CASE("A source path no rule can spell is skipped, and the compile still runs", "[compile-job][prefix-map][source-root]")
{
    // **Skipped, where the same value in the compilation-directory pair is REFUSED**,
    // and the two answers are what this case exists to tell apart -- a check asserting
    // only "the rule is absent" passes under either.
    //
    // Both operands are the client's own strings and a source file called `my file.cpp`
    // is completely ordinary; refusing it would stop distributing that translation unit
    // to improve a debug record. What is left is the pre-#883 state -- gcc recording the
    // client's raw path, which is the same on every machine that dispatches it -- rather
    // than the nondeterministic `job-N` #660 was about. Neither operand is a property of
    // THIS machine, so there is nothing here for a startup warning to report either.
    ScriptedRunner runner;
    ScratchDirectory scratch { "pace-jobtest" };
    CompileJobRunner jobs { runner, scratch.Path(), { { "gcc-13", "/opt/real/g++" } }, ToolchainSurvey::Completed() };

    auto job = Job();
    job.sourceRoot = "/home/ci/src/my file.cpp";
    job.sourceRootReplacement = "./src/my file.cpp";
    REQUIRE(jobs.Run(job).has_value());
    CHECK_FALSE(runner.Argv().empty());
    for (auto const& arg: runner.Argv())
        CHECK_FALSE(arg.starts_with("-fdebug-prefix-map=/home/ci/"));
}
