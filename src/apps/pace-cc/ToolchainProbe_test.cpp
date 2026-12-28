// SPDX-License-Identifier: Apache-2.0
#include "ParallelFor.hpp"
#include "ToolchainHostTestUtils.hpp"
#include "ToolchainProbe.hpp"

#include <Pace/Core/Utf8.hpp>
#include <Pace/Platform/EnvironmentTestUtils.hpp>
#include <Pace/Protocol/CompileCacheWire.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#if defined(_WIN32)
    // For the exclusive open that `UnreadableFile` denies a read with. Same guard
    // shape as `ToolchainProbe.cpp`'s; the target already defines
    // WIN32_LEAN_AND_MEAN and NOMINMAX.
    #include <windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <tests/ScratchPath.hpp>
#include <tests/Unwrap.hpp>

using namespace Pace;
using namespace Pace::Cc;
using namespace Pace::Cc::Testing;

namespace
{
/// The walk under a deterministic, single-threaded implementation.
///
/// Every case below asserts a property of the WALK -- which files are covered,
/// what clears `complete`, that the digest ignores install prefixes -- and none
/// of them is about the parallelism, so they run serially and stay reproducible.
/// The threaded implementation and the AND across slices have their own cases.
[[nodiscard]] ToolchainFileScan WalkSerially(std::span<std::string const> roots)
{
    SerialParallelFor serial;
    return ProbeToolchainFiles(roots, serial);
}

/// `CachedToolchainFingerprint` with a serial walk, for the same reason.
[[nodiscard]] ToolchainIdentity CachedFingerprintSerially(IProcessRunner& runner,
                                                          IToolchainHost& host,
                                                          std::string const& compiler,
                                                          std::string_view banner,
                                                          DriverSpec const& spec,
                                                          bool forceRefresh = false)
{
    SerialParallelFor serial;
    return CachedToolchainFingerprint(runner, host, compiler, banner, spec, serial, forceRefresh);
}

/// Real `clang -E -v -x c++ /dev/null` stderr, trimmed to the shape that matters.
///
/// Captured rather than invented: the surrounding noise is what the parser has to
/// step over, and a hand-written fixture would only ever contain the lines whose
/// handling the author already thought of.
constexpr std::string_view AppleClangVerbose = R"(Apple clang version 21.0.0 (clang-2100.1.1.101)
Target: arm64-apple-darwin25.5.0
Thread model: posix
InstalledDir: /Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin
 "/Applications/Xcode.app/.../clang" -cc1 -triple arm64-apple-macosx15.0.0 -E
clang -cc1 version 21.0.0 based upon LLVM 21.0.0 default target arm64-apple-darwin25.5.0
ignoring nonexistent directory "/usr/local/include"
#include "..." search starts here:
#include <...> search starts here:
 /Applications/Xcode.app/Contents/Developer/SDKs/MacOSX.sdk/usr/include/c++/v1
 /Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/lib/clang/21/include
 /Applications/Xcode.app/Contents/Developer/SDKs/MacOSX.sdk/usr/include
 /Applications/Xcode.app/Contents/Developer/SDKs/MacOSX.sdk/System/Library/Frameworks (framework directory)
End of search list.
# 1 "/dev/null"
)";

/// Real bare-`cl` combined output, on two MSVC toolsets, exactly as a pipe
/// carries it.
///
/// Captured rather than invented, down to the CRLF, because three separate things
/// under test are properties of the real bytes and not of a plausible-looking
/// string: that the banner is the FIRST line even though `cl` writes it to stderr
/// and the usage text to stdout; that the two toolsets differ in it; and that it
/// ends with a carriage return a key input must not carry.
constexpr std::string_view ClBareBanner1451 = "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36252 for x64\r\n"
                                              "Copyright (C) Microsoft Corporation.  All rights reserved.\r\n"
                                              "\r\n"
                                              "usage: cl [ option... ] filename... [ /link linkoption... ]\r\n";

constexpr std::string_view ClBareBanner1444 = "Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35228 for x64\r\n"
                                              "Copyright (C) Microsoft Corporation.  All rights reserved.\r\n"
                                              "\r\n"
                                              "usage: cl [ option... ] filename... [ /link linkoption... ]\r\n";

/// Real `cl --version` combined output: a REFUSAL that still names the compiler.
///
/// Kept because it is the shape of the defect. `RunCaptureCombined` merges both
/// streams into `out`, so the banner IS in the buffer -- what discarded it was the
/// exit code, and the launcher no longer asks `cl` this way at all. The test below
/// pins that it does not.
constexpr std::string_view ClVersionRefusal =
    R"(Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207 for x64
Copyright (C) Microsoft Corporation.  All rights reserved.

cl : Command line warning D9002 : ignoring unknown option '--version'
cl : Command line error D8003 : missing source filename
)";

[[nodiscard]] bool HasPath(std::vector<ToolchainFile> const& files, std::string_view relative)
{
    return std::ranges::any_of(files, [&](ToolchainFile const& f) { return f.relativePath == relative; });
}
} // namespace

// --- the GNU verbose parser -------------------------------------------------

TEST_CASE("The GNU verbose parser reads only the system search list", "[toolchain-probe]")
{
    auto const paths = ParseGnuIncludeSearchPaths(AppleClangVerbose);

    REQUIRE(paths.size() == 4);
    CHECK(paths[0] == "/Applications/Xcode.app/Contents/Developer/SDKs/MacOSX.sdk/usr/include/c++/v1");
    CHECK(paths[2] == "/Applications/Xcode.app/Contents/Developer/SDKs/MacOSX.sdk/usr/include");

    // Everything outside the markers is noise the parser has to step over. The
    // InstalledDir line in particular IS a plausible-looking absolute path, and a
    // parser that merely looked for indented paths would collect it.
    CHECK(std::ranges::none_of(paths, [](std::string const& p) { return p.contains("/usr/bin"); }));
    CHECK(std::ranges::none_of(paths, [](std::string const& p) { return p.contains("nonexistent"); }));
}

TEST_CASE("A framework directory keeps its path and loses its annotation", "[toolchain-probe]")
{
    // Dropping these would silently narrow the fingerprint on macOS, where the
    // SDK frameworks carry the system headers an Objective-C++ TU reads.
    auto const paths = ParseGnuIncludeSearchPaths(AppleClangVerbose);
    REQUIRE(paths.size() == 4);
    CHECK(paths[3] == "/Applications/Xcode.app/Contents/Developer/SDKs/MacOSX.sdk/System/Library/Frameworks");
    CHECK(!paths[3].contains("framework directory"));
}

TEST_CASE("The quoted-include marker does not open the list", "[toolchain-probe]")
{
    // `#include "..." search starts here:` precedes the real marker and is NOT
    // it. Matching on a prefix or on "search starts here" alone would open the
    // list one line early and, in a driver that lists quoted-include paths,
    // collect the build's own -I directories as if they were toolchain content --
    // which would make the fingerprint depend on the PROJECT.
    constexpr std::string_view Output = R"(#include "..." search starts here:
 /home/dev/project/include
#include <...> search starts here:
 /usr/include/c++/13
End of search list.
)";
    auto const paths = ParseGnuIncludeSearchPaths(Output);
    REQUIRE(paths.size() == 1);
    CHECK(paths[0] == "/usr/include/c++/13");
}

TEST_CASE("Parsing stops at the end marker", "[toolchain-probe]")
{
    // A driver can echo an inner invocation after its own list. Continuing past
    // the terminator would append paths belonging to a different command line.
    constexpr std::string_view Output = R"(#include <...> search starts here:
 /usr/include
End of search list.
#include <...> search starts here:
 /somewhere/else
End of search list.
)";
    auto const paths = ParseGnuIncludeSearchPaths(Output);
    REQUIRE(paths.size() == 1);
    CHECK(paths[0] == "/usr/include");
}

TEST_CASE("CRLF line endings do not become part of a path", "[toolchain-probe]")
{
    // Left on, the `\r` rides into the digest AND into every root prefix test,
    // where it fails silently -- a path that does not exist is skipped, so the
    // fingerprint would quietly lose that root.
    constexpr std::string_view Output = "#include <...> search starts here:\r\n C:/tools/include\r\nEnd of search list.\r\n";
    auto const paths = ParseGnuIncludeSearchPaths(Output);
    REQUIRE(paths.size() == 1);
    CHECK(paths[0] == "C:/tools/include");
}

TEST_CASE("Output with no search list yields nothing rather than garbage", "[toolchain-probe]")
{
    CHECK(ParseGnuIncludeSearchPaths("").empty());
    CHECK(ParseGnuIncludeSearchPaths("clang: error: no input files\n").empty());
}

TEST_CASE("A truncated list returns what it read", "[toolchain-probe]")
{
    // No terminator: a capture cut short, or a driver that died partway. What was
    // collected still identifies the toolchain better than the banner alone, so
    // it is returned rather than discarded.
    constexpr std::string_view Output = "#include <...> search starts here:\n /usr/include\n";
    auto const paths = ParseGnuIncludeSearchPaths(Output);
    REQUIRE(paths.size() == 1);
    CHECK(paths[0] == "/usr/include");
}

// --- the MSVC environment parser --------------------------------------------

TEST_CASE("INCLUDE splits on semicolons", "[toolchain-probe]")
{
    auto const paths = ParseIncludeEnvironment(R"(C:\VC\include;C:\SDK\ucrt;C:\SDK\um)");
    REQUIRE(paths.size() == 3);
    CHECK(paths[0] == R"(C:\VC\include)");
    CHECK(paths[2] == R"(C:\SDK\um)");
}

TEST_CASE("Empty INCLUDE entries are dropped", "[toolchain-probe]")
{
    // A doubled or trailing separator is ordinary in a value several vcvars
    // invocations have appended to. An empty entry is not a directory, and kept
    // it would resolve to the current working directory -- making the fingerprint
    // depend on where the launcher happened to run.
    auto const paths = ParseIncludeEnvironment(R"(C:\a;;C:\b;)");
    REQUIRE(paths.size() == 2);
    CHECK(paths[0] == R"(C:\a)");
    CHECK(paths[1] == R"(C:\b)");
}

TEST_CASE("An unset INCLUDE yields no paths", "[toolchain-probe]")
{
    CHECK(ParseIncludeEnvironment("").empty());
    CHECK(ParseIncludeEnvironment(";;;").empty());
}

// --- the filesystem walk ----------------------------------------------------

TEST_CASE("Probing records every file relative to its own root", "[toolchain-probe]")
{
    Pace::Testing::ScratchDirectory tree { "pace-tcp-relative" };
    tree.Write("a/x.hpp", "content-x");
    tree.Write("a/nested/y.hpp", "content-y");

    std::vector<std::string> const roots { (tree / "a").string() };
    auto const scan = WalkSerially(roots);
    auto const& files = scan.files;

    CHECK(scan.complete);
    REQUIRE(files.size() == 2);
    CHECK(HasPath(files, "x.hpp"));
    CHECK(HasPath(files, "nested/y.hpp"));
}

TEST_CASE("The same tree at two prefixes fingerprints identically", "[toolchain-probe]")
{
    // The whole reason paths are relative. Two machines with the same toolchain
    // at different install prefixes must agree, or distribution is disabled
    // between exactly the machines it exists to connect.
    Pace::Testing::ScratchDirectory one { "pace-tcp-prefix-one" };
    Pace::Testing::ScratchDirectory two { "pace-tcp-prefix-two" };

    // The second root sits DELIBERATELY deeper. A prefix that differed only in its
    // last component would still pass if the code folded absolute paths on a
    // machine whose temp directory names happened to be the same length.
    constexpr std::string_view deeper = "and/deeper/still";

    one.Write("inc/vector", "template <class T> struct vector {};");
    one.Write("inc/detail/config.h", "#define CONFIG 1");
    two.Write(std::string { deeper } + "/inc/vector", "template <class T> struct vector {};");
    two.Write(std::string { deeper } + "/inc/detail/config.h", "#define CONFIG 1");

    std::vector<std::string> const rootsOne { (one / "inc").string() };
    std::vector<std::string> const rootsTwo { (two / (std::string { deeper } + "/inc")).string() };

    auto const first =
        ComputeToolchainFingerprint("cc 1.0", DriverGrammarName(DriverFamily::Gnu), WalkSerially(rootsOne).files);
    auto const second =
        ComputeToolchainFingerprint("cc 1.0", DriverGrammarName(DriverFamily::Gnu), WalkSerially(rootsTwo).files);
    CHECK(first == second);
    CHECK(!first.empty());
}

TEST_CASE("A header edited on disk changes the fingerprint through a real walk", "[toolchain-probe]")
{
    Pace::Testing::ScratchDirectory tree { "pace-tcp-changed" };
    tree.Write("inc/a.hpp", "original");
    std::vector<std::string> const roots { (tree / "inc").string() };
    auto const before =
        ComputeToolchainFingerprint("cc 1.0", DriverGrammarName(DriverFamily::Gnu), WalkSerially(roots).files);

    tree.Write("inc/a.hpp", "edited!");
    auto const after =
        ComputeToolchainFingerprint("cc 1.0", DriverGrammarName(DriverFamily::Gnu), WalkSerially(roots).files);

    CHECK(before != after);
}

TEST_CASE("One LLVM install's two driver grammars fingerprint differently", "[toolchain-probe][driver-grammar]")
{
    // Issue #226, and the arrangement IS the defect: `clang-cl`, `clang++` and `clang`
    // out of one install print the same banner and own one include tree, so every other
    // input to this digest is identical between them by construction. Staging two
    // different trees would test nothing -- the trees would separate them under the bug
    // too -- so the banner and the files are held EQUAL and the grammar is the only
    // thing that differs.
    //
    // A worker looks a toolchain up by fingerprint, runs its OWN driver, and appends
    // the client's `args` verbatim. Collapsed, one family was always routed to a driver
    // that cannot read its arguments: a GNU driver handed `/std:c++20` reads it as a
    // filename, the job fails and the client falls back locally, so distribution was
    // silently off for that family with no counter moving.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-grammar" };
    tree.Write("inc/a.hpp", "#define SHARED 1");
    std::vector<std::string> const roots { (tree / "inc").string() };
    auto const files = WalkSerially(roots).files;
    REQUIRE_FALSE(files.empty());

    auto const gnu = ComputeToolchainFingerprint("clang version 22.1.8", DriverGrammarName(DriverFamily::Gnu), files);
    auto const msvc = ComputeToolchainFingerprint("clang version 22.1.8", DriverGrammarName(DriverFamily::Msvc), files);
    CHECK(gnu != msvc);
    CHECK_FALSE(gnu.empty());

    // And the SAME grammar still agrees, which is the other half: a digest that
    // separated everything would also pass the check above while splitting the fleet
    // between two machines running one toolchain.
    CHECK(gnu == ComputeToolchainFingerprint("clang version 22.1.8", DriverGrammarName(DriverFamily::Gnu), files));
}

TEST_CASE("A driver grammar is named, never numbered", "[toolchain-probe][driver-grammar]")
{
    // The names reach a value machines compare across builds, so reordering the enum
    // must not move a fingerprint. Pinned as LITERALS rather than by round-tripping the
    // function, which would agree with itself under any renaming -- the same argument
    // the wire constants make about spelling a byte as well as its symbol.
    CHECK(DriverGrammarName(DriverFamily::Gnu) == "grammar-gnu");
    CHECK(DriverGrammarName(DriverFamily::Msvc) == "grammar-msvc");
    CHECK(DriverGrammarName(DriverFamily::Any) == "grammar-any");

    // `None` identifies nothing and says so by being empty, so an unrecognised driver's
    // fingerprint is what it was before #226 rather than one that joins a family.
    CHECK(DriverGrammarName(DriverFamily::None).empty());

    // Every name distinct, or two families would share a fingerprint again -- which is
    // the defect, reintroduced by a copy-paste rather than by a design.
    std::vector<std::string_view> const names { DriverGrammarName(DriverFamily::Gnu),
                                                DriverGrammarName(DriverFamily::Msvc),
                                                DriverGrammarName(DriverFamily::Any) };
    auto sorted = names;
    std::ranges::sort(sorted);
    CHECK(std::ranges::adjacent_find(sorted) == sorted.end());
}

TEST_CASE("A missing search root is skipped, not fatal", "[toolchain-probe]")
{
    // Drivers list paths they WOULD search; `/usr/local/include` is routinely
    // absent. Failing on one would make the fingerprint unavailable on a
    // perfectly ordinary machine.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-missing-root" };
    tree.Write("inc/a.hpp", "x");

    std::vector<std::string> const roots { (tree / "does-not-exist").string(), (tree / "inc").string() };
    auto const scan = WalkSerially(roots);

    REQUIRE(scan.files.size() == 1);
    CHECK(HasPath(scan.files, "a.hpp"));

    // And COMPLETE, which is the half that keeps the new guard from firing on an
    // ordinary machine: a root that is not there is a layout this install does not
    // have, not content that failed to arrive.
    CHECK(scan.complete);
}

TEST_CASE("Probing nothing yields nothing", "[toolchain-probe]")
{
    CHECK(WalkSerially({}).files.empty());
    CHECK(WalkSerially({}).complete);
}

// --- discovery over the driver table ----------------------------------------

namespace
{
/// A runner that replays one scripted result and records what it was asked.
class ScriptedRunner final: public IProcessRunner
{
  public:
    explicit ScriptedRunner(CompileRun result):
        _result { std::move(result) }
    {
    }

    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        _lastArgv.assign(argv.begin(), argv.end());
        ++_calls;
        return _result;
    }
    CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        _lastArgv.assign(argv.begin(), argv.end());
        ++_calls;
        return _result;
    }

    /// The argv of the most recent spawn.
    [[nodiscard]] std::vector<std::string> const& LastArgv() const noexcept
    {
        return _lastArgv;
    }

    /// How many times a process was spawned.
    [[nodiscard]] int Calls() const noexcept
    {
        return _calls;
    }

  private:
    CompileRun _result;
    std::vector<std::string> _lastArgv;
    int _calls { 0 };
};

[[nodiscard]] DriverSpec const& SpecFor(Flavor flavor)
{
    return DriverOf(flavor);
}
} // namespace

TEST_CASE("A GNU driver is asked verbosely, and its stderr is what is read", "[toolchain-probe]")
{
    // The list goes to stderr, not stdout. Reading the wrong stream yields an
    // empty set and silently reduces the fingerprint to the banner -- the same
    // class of silent no-op the launcher already hit once, when a driver moved
    // its /showIncludes notes between streams.
    ScriptedRunner runner { CompileRun {
        .exitCode = 0, .out = "should not be read", .err = std::string { AppleClangVerbose } } };
    ScriptedToolchainHost host;

    auto const discovered = DiscoverIncludePaths(runner, host, "/usr/bin/c++", SpecFor(Flavor::Clang));
    auto const& paths = discovered.roots;

    CHECK(discovered.answered);
    REQUIRE(paths.size() == 4);
    CHECK(paths[0].contains("c++/v1"));
    REQUIRE(runner.LastArgv().size() >= 2);
    CHECK(runner.LastArgv().front() == "/usr/bin/c++");
    CHECK(std::ranges::find(runner.LastArgv(), "-v") != runner.LastArgv().end());
    CHECK(std::ranges::find(runner.LastArgv(), "-E") != runner.LastArgv().end());
}

TEST_CASE("A non-zero exit does not discard a printed search list", "[toolchain-probe]")
{
    // The list is printed before anything that could fail, and drivers exit
    // non-zero for reasons that leave it valid. Gating on the exit code would
    // silently drop the include tree on exactly those toolchains.
    ScriptedRunner runner { CompileRun { .exitCode = 1, .out = {}, .err = std::string { AppleClangVerbose } } };
    ScriptedToolchainHost host;
    auto const discovered = DiscoverIncludePaths(runner, host, "cc", SpecFor(Flavor::Clang));
    CHECK(discovered.roots.size() == 4);

    // And the driver ANSWERED: a non-zero exit is a process that ran. Only a
    // process that never started clears this, which is what keeps the two apart.
    CHECK(discovered.answered);
}

TEST_CASE("An unknown driver is not interrogated at all", "[toolchain-probe]")
{
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = {}, .err = std::string { AppleClangVerbose } } };
    ScriptedToolchainHost host;
    auto const discovered = DiscoverIncludePaths(runner, host, "mystery", SpecFor(Flavor::Unknown));
    CHECK(discovered.roots.empty());
    CHECK(runner.Calls() == 0);

    // Nothing was asked, so nothing is missing. A driver with no mechanism is not a
    // driver whose mechanism failed, and only the second is a defective identity.
    CHECK(discovered.answered);
}

TEST_CASE("A GNU driver that could not be spawned is not a driver that listed nothing", "[toolchain-probe]")
{
    // Issue #225. The two states produce the SAME empty list, and the digest built
    // over it is a well-formed hex string either way -- so a transient spawn failure
    // gave one machine a fingerprint no other machine computes, with `NoEvidence`
    // silent because the banner was a real version line.
    //
    // `exitCode == NotSpawned` is what separates them, and it is separated HERE
    // rather than at the digest, because this is the only layer that still knows a
    // process was supposed to run.
    ScriptedRunner runner { CompileRun { .exitCode = NotSpawned, .out = {}, .err = {} } };
    ScriptedToolchainHost host;

    auto const discovered = DiscoverIncludePaths(runner, host, "clang++", SpecFor(Flavor::Clang));

    CHECK(discovered.roots.empty());
    CHECK_FALSE(discovered.answered);

    // It was ATTEMPTED, which is what makes the answer a failure rather than an
    // absent mechanism -- the distinction the unknown-driver case above holds.
    CHECK(runner.Calls() == 1);
}

TEST_CASE("A clang-cl that could not be spawned is not a wrapper that named no root", "[toolchain-probe]")
{
    // The same defect on the other spawning arm. Its neighbour -- a wrapper whose
    // diagnostic is not a path -- is deliberately served on a banner-only
    // fingerprint, so the empty list alone cannot carry the difference.
    ScriptedRunner runner { CompileRun { .exitCode = NotSpawned, .out = {}, .err = {} } };
    ScriptedToolchainHost host;
    host.AddExecutable("C:/LLVM/bin/clang-cl.exe");

    auto const direct = ClangResourceIncludeRoots(runner, host, "C:/LLVM/bin/clang-cl.exe");
    CHECK(direct.roots.empty());
    CHECK_FALSE(direct.answered);

    // And through the table, since that is how the fingerprint reaches it.
    CHECK_FALSE(DiscoverIncludePaths(runner, host, "C:/LLVM/bin/clang-cl.exe", SpecFor(Flavor::ClangCl)).answered);
}

TEST_CASE("An MSVC driver is not spawned to discover its paths", "[toolchain-probe]")
{
    // cl has no such switch; its list comes from the environment. Spawning it
    // would cost a process per launcher invocation and return nothing.
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = {}, .err = {} } };
    ScriptedToolchainHost host;
    auto const discovered = DiscoverIncludePaths(runner, host, "cl.exe", SpecFor(Flavor::Cl));
    CHECK(runner.Calls() == 0);

    // A mechanism that spawns nothing cannot fail to spawn, so it always answers --
    // even here, where the scripted machine has no layout and no `INCLUDE` and the
    // list comes back empty. That is the underivable-layout case, which is served on
    // a banner-only fingerprint rather than refused.
    CHECK(discovered.roots.empty());
    CHECK(discovered.answered);
}

// --- the MSVC install layout -------------------------------------------------
//
// Every case here runs on EVERY platform, against a scripted machine. That is the
// whole reason the host is a seam: a Visual Studio install and a Windows SDK
// cannot exist on the Linux and macOS runners that make up most of this project's
// CI, so a layout tested only where it can be installed is a layout tested in one
// job out of six.

namespace
{
/// A scripted machine carrying one Visual Studio install and one Windows SDK,
/// laid out exactly as a real one is.
///
/// Described in place rather than returned, because `IToolchainHost` deletes its
/// copy and move constructors on purpose -- a seam is held by reference, never
/// passed around by value.
///
/// Written once and reused, so a case that changes the shape says which part it
/// changed rather than restating the whole machine. The version numbers are the
/// ones from the machine this was written on -- real values, because the parsing
/// they exercise (a four-component SDK version, a three-component toolset) is
/// where the interesting failures are.
///
/// @param host The scripted machine to describe.
void DescribeWindowsMachine(ScriptedToolchainHost& host)
{
    constexpr std::string_view vs = "C:/Program Files/Microsoft Visual Studio/18/Community";
    constexpr std::string_view toolset = "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231";
    constexpr std::string_view kits = "C:/Program Files (x86)/Windows Kits/10";

    host.AddExecutable(std::string { toolset } + "/bin/Hostx64/x64/cl.exe");
    host.AddDirectory(std::string { toolset } + "/include");
    host.AddDirectory(std::string { toolset } + "/atlmfc/include");
    host.AddDirectory(std::string { vs } + "/VC/Auxiliary/VS/include");
    host.AddFile(std::string { vs } + "/VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt", "14.51.36231\n");

    // The trailing separator is what `KitsRoot10` really contains.
    host.AddRegistryValue(RegistryHive::LocalMachine,
                          R"(SOFTWARE\Microsoft\Windows Kits\Installed Roots)",
                          "KitsRoot10",
                          std::string { kits } + "/",
                          RegistryView::ThirtyTwoBit);
    for (auto const& subdirectory: { "ucrt", "um", "shared", "winrt", "cppwinrt" })
        host.AddDirectory(std::string { kits } + "/Include/10.0.26100.0/" + subdirectory);
    host.AddDirectory(std::string { kits } + "/Include/10.0.22621.0/ucrt");

    host.SetSearchPath({ std::string { toolset } + "/bin/Hostx64/x64" });
}

/// A machine with LLVM installed, described the way `DescribeWindowsMachine` is.
///
/// Only the half `clang-cl`'s identity is derived from: the resource directory
/// that ships beside the driver. The driver's own ANSWER is the other half, and it
/// belongs to the runner rather than to the filesystem -- `ResourceDirRun` below.
///
/// The search path is APPENDED rather than set, so composing this with
/// `DescribeWindowsMachine` leaves `cl` resolvable. A fixture that quietly
/// unresolved another fixture's compiler would make a case that looks like it
/// covers both compilers cover one.
///
/// @param host The scripted machine to describe.
/// @param prefix Where LLVM is installed.
/// @param version The resource directory's version, as clang spells it.
void DescribeLlvmInstall(ScriptedToolchainHost& host, std::string_view prefix, std::string_view version)
{
    host.AddExecutable(std::string { prefix } + "/bin/clang-cl.exe");
    host.AddDirectory(std::string { prefix } + "/lib/clang/" + std::string { version } + "/include");
    host.AppendSearchPath(std::string { prefix } + "/bin");
}

/// What `clang-cl -print-resource-dir` prints on such a machine.
///
/// With the trailing newline a real driver emits, on stdout: the parsing that has
/// to survive it is the reason this is not written as a bare path.
///
/// @param prefix Where LLVM is installed.
/// @param version The resource directory's version.
/// @return A scripted run for `ScriptedRunner`.
[[nodiscard]] CompileRun ResourceDirRun(std::string_view prefix, std::string_view version)
{
    return CompileRun { .exitCode = 0,
                        .out = std::string { prefix } + "/lib/clang/" + std::string { version } + "\n",
                        .err = {} };
}
} // namespace

TEST_CASE("An MSVC toolchain's roots come from its own install layout", "[toolchain-probe]")
{
    ScriptedToolchainHost host;
    DescribeWindowsMachine(host);

    auto const roots = MsvcToolsetIncludeRoots(host,
                                               "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/"
                                               "MSVC/14.51.36231/bin/Hostx64/x64/cl.exe");

    // The same three directories, in the same order, that `vcvarsall` puts at the
    // front of `INCLUDE` -- checked against a real developer prompt.
    CHECK(roots
          == std::vector<std::string> {
              "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231/include",
              "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231/atlmfc/include",
              "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Auxiliary/VS/include",
          });
}

TEST_CASE("A bare cl and its absolute path derive the same roots", "[toolchain-probe]")
{
    // The rule the whole mechanism turns on. A build system invokes `cl` while a
    // worker is configured with the full path; if those derived different roots
    // they would derive different fingerprints, and a fingerprint disagreement is
    // invisible from both ends -- the scheduler simply never matches.
    ScriptedToolchainHost host;
    DescribeWindowsMachine(host);

    auto const bare = MsvcToolsetIncludeRoots(host, "cl");
    auto const absolute = MsvcToolsetIncludeRoots(host,
                                                  "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/"
                                                  "MSVC/14.51.36231/bin/Hostx64/x64/cl.exe");

    CHECK_FALSE(bare.empty());
    CHECK(bare == absolute);
}

TEST_CASE("A cross-targeting toolset is found at its own depth", "[toolchain-probe]")
{
    // `bin/Hostx64/arm64` is the same depth as `x64` today and nothing promises it
    // stays that way, which is why the walk looks for the `MSVC/<version>` pair
    // rather than counting levels.
    ScriptedToolchainHost host;
    DescribeWindowsMachine(host);
    constexpr std::string_view toolset = "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231";
    host.AddExecutable(std::string { toolset } + "/bin/Hostx64/arm64/cl.exe");

    auto const roots = MsvcToolsetIncludeRoots(host, std::string { toolset } + "/bin/Hostx64/arm64/cl.exe");
    REQUIRE_FALSE(roots.empty());
    CHECK(roots.front() == std::string { toolset } + "/include");
}

TEST_CASE("A directory absent from the layout is not offered as a root", "[toolchain-probe]")
{
    // A toolchain without ATL/MFC installed is ordinary. `ProbeToolchainFiles`
    // would skip the root anyway; emitting it only makes the list harder to read
    // beside an operator's own INCLUDE. (These roots no longer reach a `cl`
    // fingerprint, #1656, so it is the stamp's list being read.)
    ScriptedToolchainHost host;
    constexpr std::string_view toolset = "C:/VS/VC/Tools/MSVC/14.0.0";
    host.AddExecutable(std::string { toolset } + "/bin/Hostx64/x64/cl.exe");
    host.AddDirectory(std::string { toolset } + "/include");

    CHECK(MsvcToolsetIncludeRoots(host, std::string { toolset } + "/bin/Hostx64/x64/cl.exe")
          == std::vector<std::string> { std::string { toolset } + "/include" });
}

TEST_CASE("A compiler outside any MSVC layout derives no roots", "[toolchain-probe]")
{
    ScriptedToolchainHost host;
    host.AddExecutable("C:/wrappers/cl.exe");
    host.AddDirectory("C:/wrappers/include");

    CHECK(MsvcToolsetIncludeRoots(host, "C:/wrappers/cl.exe").empty());
    CHECK(MsvcToolsetIncludeRoots(host, "C:/not/installed/cl.exe").empty());
}

TEST_CASE("The Windows SDK's roots come from the registry and the newest kit", "[toolchain-probe]")
{
    ScriptedToolchainHost host;
    DescribeWindowsMachine(host);

    CHECK(WindowsKitIncludeRoots(host)
          == std::vector<std::string> {
              "C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0/ucrt",
              "C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0/um",
              "C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0/shared",
              "C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0/winrt",
              "C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0/cppwinrt",
          });
}

TEST_CASE("SDK versions are ordered numerically, not as text", "[toolchain-probe]")
{
    // `10.0.9` sorts ABOVE `10.0.22621.0` as text, so a string compare picks a kit
    // years out of date and fingerprints headers the compiler will never open.
    ScriptedToolchainHost host;
    host.AddRegistryValue(RegistryHive::LocalMachine,
                          R"(SOFTWARE\Microsoft\Windows Kits\Installed Roots)",
                          "KitsRoot10",
                          "C:/Kits/10/",
                          RegistryView::ThirtyTwoBit);
    host.AddDirectory("C:/Kits/10/Include/10.0.9/ucrt");
    host.AddDirectory("C:/Kits/10/Include/10.0.22621.0/ucrt");

    CHECK(WindowsKitIncludeRoots(host) == std::vector<std::string> { "C:/Kits/10/Include/10.0.22621.0/ucrt" });
}

TEST_CASE("A kit named only in the registry still counts", "[toolchain-probe]")
{
    // Some machines record each installed kit as a version-named value under
    // `Installed Roots`; the one this was written on records `KitsRoot10` and two
    // hundred GUIDs and nothing else. Both sources are read because neither
    // answers everywhere -- and the GUIDs must not be mistaken for versions.
    ScriptedToolchainHost host;
    constexpr std::string_view roots = R"(SOFTWARE\Microsoft\Windows Kits\Installed Roots)";
    host.AddRegistryValue(RegistryHive::LocalMachine, roots, "KitsRoot10", "C:/Kits/10/", RegistryView::ThirtyTwoBit);
    host.AddRegistryValue(RegistryHive::LocalMachine, roots, "10.0.26100.0", "1", RegistryView::ThirtyTwoBit);
    host.AddRegistryValue(
        RegistryHive::LocalMachine, roots, "{EC4535F2-0CE9-1B42-8E73-B32BCDE21496}", "1", RegistryView::ThirtyTwoBit);
    host.AddDirectory("C:/Kits/10/Include/10.0.26100.0/um");

    CHECK(WindowsKitIncludeRoots(host) == std::vector<std::string> { "C:/Kits/10/Include/10.0.26100.0/um" });
}

TEST_CASE("A registry version with no headers on disk is not chosen", "[toolchain-probe]")
{
    // An uninstall that left the value behind, or a kit installed without its
    // headers. Choosing it would fingerprint nothing at all while reporting that
    // the layout was found.
    ScriptedToolchainHost host;
    constexpr std::string_view roots = R"(SOFTWARE\Microsoft\Windows Kits\Installed Roots)";
    host.AddRegistryValue(RegistryHive::LocalMachine, roots, "KitsRoot10", "C:/Kits/10/", RegistryView::ThirtyTwoBit);
    host.AddRegistryValue(RegistryHive::LocalMachine, roots, "99.0.0.0", "1", RegistryView::ThirtyTwoBit);
    host.AddDirectory("C:/Kits/10/Include/10.0.26100.0/um");

    CHECK(WindowsKitIncludeRoots(host) == std::vector<std::string> { "C:/Kits/10/Include/10.0.26100.0/um" });
}

TEST_CASE("An SDK recorded only in the native view is still found", "[toolchain-probe]")
{
    // `Installed Roots` is written by a 32-bit installer and normally lands in
    // WOW6432Node, but a native-only record must not make the kit invisible.
    ScriptedToolchainHost host;
    host.AddRegistryValue(RegistryHive::LocalMachine,
                          R"(SOFTWARE\Microsoft\Windows Kits\Installed Roots)",
                          "KitsRoot10",
                          "C:/Kits/10/",
                          RegistryView::Native);
    host.AddDirectory("C:/Kits/10/Include/10.0.26100.0/ucrt");

    CHECK(WindowsKitIncludeRoots(host) == std::vector<std::string> { "C:/Kits/10/Include/10.0.26100.0/ucrt" });
}

TEST_CASE("A machine with no SDK registered reports no kit", "[toolchain-probe]")
{
    ScriptedToolchainHost host;
    CHECK(WindowsKitIncludeRoots(host).empty());
}

TEST_CASE("An empty 32-bit KitsRoot10 still reaches the native view", "[toolchain-probe]")
{
    // Present and EMPTY is a third answer, and the fallback has to treat it as
    // absent. `ReadRegistryString` returns a zero-length value as an empty string
    // rather than as `nullopt` -- which is what a partial or rolled-back SDK
    // uninstall leaves in `WOW6432Node` -- so a fallback gated on `has_value()`
    // alone never read the native view, and the machine's `cl` lost the whole SDK
    // half of its identity while the VC half kept `MsvcLayout` off its `INCLUDE`
    // fallback too. It then fingerprinted differently from an identically
    // toolchained peer, with no diagnostic at either end. (That was before #1656;
    // those roots now reach only the stamp, so the cost is a re-survey, never a
    // split.)
    ScriptedToolchainHost host;
    constexpr std::string_view roots = R"(SOFTWARE\Microsoft\Windows Kits\Installed Roots)";
    constexpr std::string_view kits = "C:/Program Files (x86)/Windows Kits/10";

    host.AddRegistryValue(RegistryHive::LocalMachine, roots, "KitsRoot10", "", RegistryView::ThirtyTwoBit);
    host.AddRegistryValue(RegistryHive::LocalMachine, roots, "KitsRoot10", std::string { kits } + "/", RegistryView::Native);
    host.AddDirectory(std::string { kits } + "/Include/10.0.26100.0/ucrt");

    CHECK(WindowsKitIncludeRoots(host) == std::vector<std::string> { std::string { kits } + "/Include/10.0.26100.0/ucrt" });
}

TEST_CASE("An MSVC service and a developer prompt derive the same roots", "[toolchain-probe]")
{
    // The defect this whole mechanism exists for. A Windows service inherits no
    // `INCLUDE`, so a worker started as a service walked no include tree and
    // fingerprinted on its banner alone -- which, before issue #195, was the string
    // `cl` on every MSVC toolset in existence. Two nodes on different toolsets were
    // interchangeable to the scheduler, which is the false match the fingerprint
    // exists to prevent and the one that yields a silently wrong object. The banner
    // names the toolset now, and the fingerprint folds none of these roots (#1656).
    // Discovery is kept for the fingerprint cache's stamp and to notice a toolset or
    // SDK update; those are local checks, so a service and a prompt disagreeing here
    // would cost a recompute and no longer a match. The agreement is still pinned.
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = {}, .err = {} } };

    ScriptedToolchainHost service;
    DescribeWindowsMachine(service);
    ScriptedToolchainHost developerPrompt;
    DescribeWindowsMachine(developerPrompt);
    developerPrompt.SetEnvironment("INCLUDE", "C:/somewhere/else;C:/and/another");

    auto const underService = DiscoverIncludePaths(runner, service, "cl", SpecFor(Flavor::Cl)).roots;
    auto const underPrompt = DiscoverIncludePaths(runner, developerPrompt, "cl", SpecFor(Flavor::Cl)).roots;

    CHECK_FALSE(underService.empty());
    CHECK(underService == underPrompt);

    // And the layout, not the variable, is what answered -- the ordering that
    // keeps the two ends agreeing wherever the layout is derivable at all.
    CHECK(std::ranges::find(underPrompt, "C:/somewhere/else") == underPrompt.end());
}

TEST_CASE("INCLUDE is the fallback when no toolset layout can be determined", "[toolchain-probe]")
{
    // A wrapper named cl.exe outside any VC layout -- ON A MACHINE THAT HAS AN SDK,
    // which is the whole point of the case. `WindowsKitIncludeRoots` answers from
    // the registry alone and knows nothing about which compiler is being
    // identified, so gating the fallback on the MERGED roots would leave such a
    // compiler with SDK roots only: no VC headers in what its stamp watches. Before
    // #1656 that was two different wrapped toolsets digesting identically; since then
    // no `cl` fingerprint folds these roots, and the gate decides only what the stamp
    // and the node's re-survey watch.
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = {}, .err = {} } };
    ScriptedToolchainHost host;
    DescribeWindowsMachine(host);
    host.AddExecutable("C:/wrappers/cl.exe");
    host.SetEnvironment("INCLUDE", "C:/legacy/include;C:/legacy/atl");

    REQUIRE_FALSE(WindowsKitIncludeRoots(host).empty());
    CHECK(DiscoverIncludePaths(runner, host, "C:/wrappers/cl.exe", SpecFor(Flavor::Cl)).roots
          == std::vector<std::string> { "C:/legacy/include", "C:/legacy/atl" });
    CHECK(runner.Calls() == 0);
}

TEST_CASE("A toolset with no SDK keeps its VC roots rather than falling back", "[toolchain-probe]")
{
    // The other half of the gate. A partial layout answer is kept, because both
    // ends of a dispatch run this code and so reach the same partial answer --
    // whereas topping it up from a variable only one of them has is how the two
    // stop agreeing.
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = {}, .err = {} } };
    ScriptedToolchainHost host;
    constexpr std::string_view toolset = "C:/VS/VC/Tools/MSVC/14.0.0";
    host.AddExecutable(std::string { toolset } + "/bin/Hostx64/x64/cl.exe");
    host.AddDirectory(std::string { toolset } + "/include");
    host.SetEnvironment("INCLUDE", "C:/should/not/be/used");

    CHECK(DiscoverIncludePaths(runner, host, std::string { toolset } + "/bin/Hostx64/x64/cl.exe", SpecFor(Flavor::Cl)).roots
          == std::vector<std::string> { std::string { toolset } + "/include" });
}

TEST_CASE("clang-cl is asked where its own headers are", "[toolchain-probe]")
{
    ScriptedRunner runner { ResourceDirRun("C:/Program Files/LLVM", "21") };
    ScriptedToolchainHost host;
    DescribeLlvmInstall(host, "C:/Program Files/LLVM", "21");

    CHECK(ClangResourceIncludeRoots(runner, host, "C:/Program Files/LLVM/bin/clang-cl.exe").roots
          == std::vector<std::string> { "C:/Program Files/LLVM/lib/clang/21/include" });

    REQUIRE(runner.LastArgv().size() == 2);
    CHECK(runner.LastArgv().front() == "C:/Program Files/LLVM/bin/clang-cl.exe");
    CHECK(runner.LastArgv().back() == "-print-resource-dir");
}

TEST_CASE("The driver's answer wins over anything derivable from its path", "[toolchain-probe]")
{
    // The case that made asking non-negotiable, and it is not hypothetical: this is
    // an ordinary Debian, where `/usr/lib/clang` holds `20`, `20.1.2`, `22` and
    // `22.1.8` while `/usr/bin/clang-cl-20` is one of two drivers sharing the `/usr`
    // prefix. Walking up from the driver reaches `/usr` for both of them, and no
    // rule over those four names picks the right one -- "the newest" hands a clang
    // 20 driver the headers of clang 22. The driver knows, and answers.
    ScriptedRunner runner { ResourceDirRun("/usr/lib/llvm-20", "20") };
    ScriptedToolchainHost host;
    host.AddExecutable("/usr/bin/clang-cl-20");
    host.AddDirectory("/usr/lib/llvm-20/lib/clang/20/include");
    for (auto const& stale: { "20", "20.1.2", "22", "22.1.8" })
        host.AddDirectory(std::string { "/usr/lib/clang/" } + stale + "/include");

    CHECK(ClangResourceIncludeRoots(runner, host, "/usr/bin/clang-cl-20").roots
          == std::vector<std::string> { "/usr/lib/llvm-20/lib/clang/20/include" });
}

TEST_CASE("A resource directory with no include beneath it is not a root", "[toolchain-probe]")
{
    // A partial install must yield NOTHING rather than the directory the driver
    // named: a root only one of the two ends can see is the disagreement this
    // mechanism exists to remove.
    ScriptedRunner runner { ResourceDirRun("C:/LLVM", "21") };
    ScriptedToolchainHost host;
    host.AddExecutable("C:/LLVM/bin/clang-cl.exe");
    host.AddDirectory("C:/LLVM/lib/clang/21");

    CHECK(ClangResourceIncludeRoots(runner, host, "C:/LLVM/bin/clang-cl.exe").roots.empty());
}

TEST_CASE("A driver that does not understand the flag names no root", "[toolchain-probe]")
{
    // A wrapper called `clang-cl.exe` that is not clang. Its diagnostic is not a
    // path that exists, and that is what rejects it -- the exit code is not
    // consulted, for the same reason the GNU arm does not consult it.
    ScriptedRunner runner { CompileRun { .exitCode = 1, .out = "error: unknown argument\n", .err = {} } };
    ScriptedToolchainHost host;
    host.AddExecutable("C:/wrappers/clang-cl.exe");

    auto const discovered = ClangResourceIncludeRoots(runner, host, "C:/wrappers/clang-cl.exe");
    CHECK(discovered.roots.empty());

    // It ANSWERED -- badly, but it ran, and that is the whole distinction. A wrapper
    // that names no root is served on a banner-only fingerprint; a driver that could
    // not be started is not served at all.
    CHECK(discovered.answered);
}

TEST_CASE("A resource directory answered with CRLF is still a path", "[toolchain-probe]")
{
    // Windows is where this driver mostly runs, so a `\r` is the ordinary case
    // rather than the exotic one. Left on, it becomes part of the path and the
    // directory test fails -- silently, since a root that does not exist is skipped.
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = "C:/LLVM/lib/clang/21\r\n", .err = {} } };
    ScriptedToolchainHost host;
    host.AddDirectory("C:/LLVM/lib/clang/21/include");

    CHECK(ClangResourceIncludeRoots(runner, host, "C:/LLVM/bin/clang-cl.exe").roots
          == std::vector<std::string> { "C:/LLVM/lib/clang/21/include" });
}

TEST_CASE("A clang-cl service and a developer prompt derive the same roots", "[toolchain-probe]")
{
    // The defect this mechanism exists for, and the shape #140 fixed for `cl`
    // reached by a second route. A Windows service inherits no `INCLUDE`, so a
    // worker started as one fingerprinted `clang-cl` over the banner alone while a
    // launcher in a developer prompt fingerprinted it over the whole MSVC include
    // tree. The two never agreed, the scheduler answered `NoWorker`, and nothing at
    // either end said why.
    ScriptedRunner serviceRunner { ResourceDirRun("C:/Program Files/LLVM", "21") };
    ScriptedRunner promptRunner { ResourceDirRun("C:/Program Files/LLVM", "21") };

    ScriptedToolchainHost service;
    DescribeWindowsMachine(service);
    DescribeLlvmInstall(service, "C:/Program Files/LLVM", "21");
    ScriptedToolchainHost developerPrompt;
    DescribeWindowsMachine(developerPrompt);
    DescribeLlvmInstall(developerPrompt, "C:/Program Files/LLVM", "21");
    developerPrompt.SetEnvironment("INCLUDE", "C:/somewhere/else;C:/and/another");

    auto const underService = DiscoverIncludePaths(serviceRunner, service, "clang-cl", SpecFor(Flavor::ClangCl)).roots;
    auto const underPrompt = DiscoverIncludePaths(promptRunner, developerPrompt, "clang-cl", SpecFor(Flavor::ClangCl)).roots;

    CHECK_FALSE(underService.empty());
    CHECK(underService == underPrompt);
    CHECK(std::ranges::find(underPrompt, "C:/somewhere/else") == underPrompt.end());
}

TEST_CASE("An undiscoverable clang-cl layout does not fall back to INCLUDE", "[toolchain-probe]")
{
    // Where this mechanism deliberately parts company with `MsvcLayout`. That one
    // falls back to `INCLUDE` for what its stamp watches; it no longer reaches `cl`'s
    // fingerprint at all (#1656), whose banner names its toolset. `clang-cl`
    // announces a genuine version, so a driver that cannot answer degrades to a
    // banner-only fingerprint, which is weaker but still tells one clang from
    // another. Reading `INCLUDE` here would buy that wrapper nothing and reintroduce
    // the very asymmetry this fixes: a service and a developer prompt disagreeing
    // about a compiler neither can place.
    ScriptedRunner runner { CompileRun { .exitCode = 1, .out = {}, .err = {} } };
    ScriptedToolchainHost host;
    DescribeWindowsMachine(host);
    host.AddExecutable("C:/wrappers/clang-cl.exe");
    host.SetEnvironment("INCLUDE", "C:/from/the/prompt");

    CHECK(DiscoverIncludePaths(runner, host, "C:/wrappers/clang-cl.exe", SpecFor(Flavor::ClangCl)).roots.empty());
}

TEST_CASE("An MSVC layout on the machine contributes nothing to clang-cl", "[toolchain-probe]")
{
    // clang-cl does not own the VC toolset or the SDK -- it borrows whichever the
    // machine has -- and the worker compiles text the CLIENT already preprocessed,
    // so those headers are never read on the far end. Folding them in would add no
    // discrimination and plenty of mismatch: `WindowsKitIncludeRoots` picks the
    // newest kit ON THE MACHINE, so two boxes running the same clang-cl with
    // different SDKs installed would quietly stop matching each other.
    ScriptedRunner runner { ResourceDirRun("C:/Program Files/LLVM", "21") };
    ScriptedToolchainHost host;
    DescribeWindowsMachine(host);
    DescribeLlvmInstall(host, "C:/Program Files/LLVM", "21");

    REQUIRE_FALSE(WindowsKitIncludeRoots(host).empty());
    REQUIRE_FALSE(MsvcToolsetIncludeRoots(host, "cl").empty());
    CHECK(DiscoverIncludePaths(runner, host, "clang-cl", SpecFor(Flavor::ClangCl)).roots
          == std::vector<std::string> { "C:/Program Files/LLVM/lib/clang/21/include" });
}

// --- the validity stamp ------------------------------------------------------

TEST_CASE("A stamp follows a search root's modification time", "[toolchain-probe]")
{
    // The mtime is SET rather than waited for. Adding a file and re-reading races
    // the filesystem's timestamp granularity -- on a second-granular filesystem
    // the two readings are identical and the test fails for a reason that has
    // nothing to do with the stamp. Setting it states the property directly:
    // whatever the filesystem reports for this root is folded into the stamp.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-stamp-root" };
    tree.Write("inc/a.hpp", "x");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const includeDir = std::filesystem::path { tree.Path().string() } / "inc";
    std::vector<std::string> const roots { includeDir.string() };

    std::error_code ec;
    auto const original = std::filesystem::last_write_time(includeDir, ec);
    REQUIRE(!ec);

    auto const before = ComputeToolchainStamp("cc 1.0", compiler, roots);
    REQUIRE(!before.empty());

    std::filesystem::last_write_time(includeDir, original + std::chrono::hours { 1 }, ec);
    REQUIRE(!ec);
    auto const after = ComputeToolchainStamp("cc 1.0", compiler, roots);

    CHECK(before != after);
}

TEST_CASE("A stamp changes when the compiler binary changes size", "[toolchain-probe]")
{
    // Size as well as mtime, because a toolchain restored from an archive can
    // carry its original timestamps -- an upgrade that moves no clock but
    // certainly moves the bytes.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-stamp-size" };
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const before = ComputeToolchainStamp("cc 1.0", compiler, {});

    tree.Write("cc", "#!/bin/sh\nexec real-cc \"$@\"\n");
    std::error_code ec;
    auto const restored = std::filesystem::last_write_time(std::filesystem::path { compiler }, ec);
    REQUIRE(!ec);
    // Put the clock back, so only the SIZE differs between the two readings.
    std::filesystem::last_write_time(std::filesystem::path { compiler }, restored - std::chrono::hours { 2 }, ec);
    auto const afterSizeOnly = ComputeToolchainStamp("cc 1.0", compiler, {});

    CHECK(before != afterSizeOnly);
}

TEST_CASE("A stamp changes when the banner changes", "[toolchain-probe]")
{
    Pace::Testing::ScratchDirectory tree { "pace-tcp-stamp-banner" };
    tree.Write("cc", "#!/bin/sh\n");
    std::vector<std::string> const roots {};
    auto const compiler = (tree / "cc").string();

    CHECK(ComputeToolchainStamp("cc 1.0", compiler, roots) != ComputeToolchainStamp("cc 2.0", compiler, roots));
}

TEST_CASE("A compiler that cannot be stat'd yields no stamp", "[toolchain-probe]")
{
    // No stamp means no caching, which costs a rewalk. That is the right trade
    // against a stamp that cannot observe any change and would pin a stale
    // fingerprint forever.
    CHECK(ComputeToolchainStamp("cc 1.0", "/nonexistent/compiler-that-is-not-here", {}).empty());
}

// --- the cache ---------------------------------------------------------------

namespace
{
/// The variable `StateDirectory()` resolves the cache location from.
///
/// The same `#if` StateDirectory itself carries, because these are genuinely
/// different variables per platform rather than one variable spelled two ways.
/// The writing goes through Testing::ScopedEnv, which is the project's one
/// sanctioned way to script the environment.
#if defined(_WIN32)
constexpr char const* StateVariable = "LOCALAPPDATA";
#else
constexpr char const* StateVariable = "XDG_STATE_HOME";
#endif

/// A runner that reports a fixed search list and counts how often it was asked.
class CountingRunner final: public IProcessRunner
{
  public:
    explicit CountingRunner(std::string verbose):
        _verbose { std::move(verbose) }
    {
    }

    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        return RunCaptureSplit(argv);
    }
    CompileRun RunCaptureSplit(std::span<std::string const> /*argv*/) override
    {
        ++_calls;
        return CompileRun { .exitCode = 0, .out = {}, .err = _verbose };
    }

    /// How many times a process was spawned.
    [[nodiscard]] int Calls() const noexcept
    {
        return _calls;
    }

  private:
    std::string _verbose;
    int _calls { 0 };
};

/// A verbose-output blob naming `root` as the one search path.
[[nodiscard]] std::string VerboseNaming(std::string const& root)
{
    return "#include <...> search starts here:\n " + root + "\nEnd of search list.\n";
}

/// Where `CacheFilePath` puts fingerprint entries under a scripted state directory.
///
/// Named once because it is a layout contract two cases assert against, and a
/// second spelling of it would go stale silently -- as a test looking in an empty
/// directory and concluding nothing was written.
///
/// @param state The scratch state directory the launcher was pointed at.
/// @return The directory holding `*.fingerprint` entries.
[[nodiscard]] std::filesystem::path CacheDirectory(Pace::Testing::ScratchDirectory const& state)
{
    return std::filesystem::path { state.Path().string() } / "pace-cc" / "toolchains";
}
} // namespace

TEST_CASE("A cached fingerprint is reused rather than rewalked", "[toolchain-probe]")
{
    Pace::Testing::ScratchDirectory tree { "pace-tcp-cache-hit" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-cache-hit-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    CountingRunner runner { VerboseNaming(root) };
    ScriptedToolchainHost host;
    auto const first = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang)).fingerprint;
    auto const second = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang)).fingerprint;

    CHECK(!first.empty());
    CHECK(first == second);
    // Discovery still runs each time -- it is one cheap process and its result is
    // what the stamp is computed FROM, so it cannot be cached behind the stamp.
    // What the cache saves is the walk, which is the 288 MB part.
    CHECK(runner.Calls() == 2);
}

TEST_CASE("A compiler invoked by bare name still caches its fingerprint", "[toolchain-probe]")
{
    // The stamp stats the compiler binary, and a BARE name cannot be stat'd from an
    // arbitrary working directory -- so it produced no stamp, nothing was ever
    // cached, and the multi-second include-tree walk ran again for every single
    // translation unit. Resolving the name for the stamp and the cache file also
    // gives the two spellings of one compiler ONE cache entry rather than two whose
    // contents are identical and each of which the other misses.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-cache-bare" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-cache-bare-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    // The scripted host is what turns `cc` into that path, exactly as a real PATH
    // lookup would; the real filesystem underneath is what the stamp then stats.
    CountingRunner runner { VerboseNaming(root) };
    ScriptedToolchainHost host;
    host.AddExecutable(compiler);
    host.SetSearchPath({ tree.Path().string() });

    // The full path is spelled the way the search-path lookup returns it. Two
    // SEPARATOR spellings of one location still key apart, here and in production
    // -- `ResolveOnSearchPath` hands a path back verbatim -- and that is a separate,
    // pre-existing concern that `IPathResolver` exists for (issue #66). Mixing it in
    // would leave this case unable to say which of the two effects it had caught.
    auto const fullPath = ScriptedToolchainHost::Normalize(compiler);

    auto const viaBareName = CachedFingerprintSerially(runner, host, "cc", "cc 1.0", DriverOf(Flavor::Clang)).fingerprint;
    auto const viaFullPath =
        CachedFingerprintSerially(runner, host, fullPath, "cc 1.0", DriverOf(Flavor::Clang)).fingerprint;

    CHECK_FALSE(viaBareName.empty());
    CHECK(viaBareName == viaFullPath);

    // ONE cache file for both spellings, not two -- the half of this that a
    // matching fingerprint alone would not have caught, since `cc` and its absolute
    // path used to key different entries that each missed the other.
    std::error_code ec;
    std::size_t entries = 0;
    auto const cacheDirectory = CacheDirectory(state);
    for (auto const& entry: std::filesystem::directory_iterator { cacheDirectory, ec })
        if (entry.path().extension() == ".fingerprint")
            ++entries;
    REQUIRE_FALSE(ec);
    CHECK(entries == 1);
}

TEST_CASE("A changed toolchain invalidates the cached fingerprint", "[toolchain-probe]")
{
    Pace::Testing::ScratchDirectory tree { "pace-tcp-cache-invalidate" };
    tree.Write("inc/a.hpp", "original");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const includeDir = std::filesystem::path { tree.Path().string() } / "inc";

    Pace::Testing::ScratchDirectory state { "pace-tcp-cache-invalidate-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    CountingRunner runner { VerboseNaming(includeDir.string()) };
    ScriptedToolchainHost host;
    auto const before = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang)).fingerprint;

    // Change the content AND move the directory clock, which is what a toolchain
    // upgrade does. Content alone would not restamp -- that is the documented
    // blind spot, and asserting it here would pin the wrong behaviour.
    tree.Write("inc/a.hpp", "upgraded");
    std::error_code ec;
    auto const original = std::filesystem::last_write_time(includeDir, ec);
    REQUIRE(!ec);
    std::filesystem::last_write_time(includeDir, original + std::chrono::hours { 1 }, ec);
    REQUIRE(!ec);

    auto const after = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang)).fingerprint;
    CHECK(before != after);
}

TEST_CASE("A forced refresh ignores a cached value", "[toolchain-probe]")
{
    // What --print-toolchain-fingerprint relies on: it exists to answer "why did
    // no worker match", and a cached answer cannot tell a genuine difference from
    // a stale entry.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-cache-force" };
    tree.Write("inc/a.hpp", "original");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-cache-force-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    CountingRunner runner { VerboseNaming(root) };
    ScriptedToolchainHost host;
    auto const before = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang)).fingerprint;

    // Content changed, clock untouched: the stamp cannot see this, so an
    // unforced call would return the stale value.
    tree.Write("inc/a.hpp", "edited in place");
    auto const stale = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang)).fingerprint;
    auto const forced =
        CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang), true).fingerprint;

    CHECK(stale == before);
    CHECK(forced != before);
}

TEST_CASE("A walk hands back the inputs it digested, and a cache hit hands back none",
          "[toolchain-probe][fingerprint-inputs]")
{
    // The record a node explains a fingerprint with (`toolchain_diff`) is the digest's own argument list, so it
    // recomputes to exactly the fingerprint returned beside it. A cache hit walked nothing and digested nothing,
    // so it has no argument list to hand back -- and must not invent one by walking again.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-inputs" };
    tree.Write("inc/a.hpp", "alpha");
    tree.Write("inc/sub/b.hpp", "beta");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-inputs-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    CountingRunner runner { VerboseNaming(root) };
    ScriptedToolchainHost host;
    auto const walked = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang));
    REQUIRE(walked.inputs.has_value());
    CHECK(ComputeToolchainFingerprint(Pace::Testing::Unwrap(walked.inputs)) == walked.fingerprint);
    CHECK(Pace::Testing::Unwrap(walked.inputs).banner == "cc 1.0");
    CHECK(Pace::Testing::Unwrap(walked.inputs).schema == FingerprintSchema);
    CHECK(Pace::Testing::Unwrap(walked.inputs).files.size() == 2);

    auto const hit = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang));
    CHECK(hit.fingerprint == walked.fingerprint);
    CHECK_FALSE(hit.inputs.has_value());

    // A forced walk -- what a node's first survey asks for -- captures them again, whatever the cache holds.
    auto const forced = CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang), true);
    REQUIRE(forced.inputs.has_value());
    CHECK(ComputeToolchainFingerprint(Pace::Testing::Unwrap(forced.inputs)) == forced.fingerprint);
}

TEST_CASE("No state directory still yields a fingerprint", "[toolchain-probe]")
{
    // A machine with nowhere to persist must still be able to dispatch. Caching
    // is an optimization; the fingerprint is not.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-cache-nowhere" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScopedEnv const env { StateVariable, "" };
    CountingRunner runner { VerboseNaming(root) };
    ScriptedToolchainHost host;
    CHECK(!CachedFingerprintSerially(runner, host, compiler, "cc 1.0", DriverOf(Flavor::Clang)).fingerprint.empty());
}

// --- an identity that must not be served --------------------------------------

namespace
{
/// Answers a scripted sequence, one entry per spawn, then refuses to spawn.
///
/// A sequence rather than a constant, because the defect this pins is a probe that
/// works, then does not, then works again -- which is what issue #225 actually
/// observed and which no single-answer runner can express.
class SequencedRunner final: public IProcessRunner
{
  public:
    explicit SequencedRunner(std::vector<CompileRun> script):
        _script { std::move(script) }
    {
    }

    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        return RunCaptureSplit(argv);
    }

    CompileRun RunCaptureSplit(std::span<std::string const> /*argv*/) override
    {
        if (_next >= _script.size())
            return CompileRun { .exitCode = NotSpawned, .out = {}, .err = {} };
        return _script[_next++];
    }

  private:
    std::vector<CompileRun> _script;
    std::size_t _next { 0 };
};

/// The fingerprint the one cache entry under @p state holds.
///
/// Read from the file rather than inferred from a later call's answer, because
/// "was it written" is the actual question and a hit is only its shadow.
///
/// @param state The scratch state directory the launcher was pointed at.
/// @return The stored fingerprint, or empty when no entry exists.
[[nodiscard]] std::string StoredFingerprint(Pace::Testing::ScratchDirectory const& state)
{
    auto const directory = CacheDirectory(state);
    std::error_code ec;
    for (auto const& entry: std::filesystem::directory_iterator { directory, ec })
    {
        if (entry.path().extension() != ".fingerprint")
            continue;
        std::ifstream in { entry.path(), std::ios::binary };
        std::string stamp;
        std::string fingerprint;
        if (std::getline(in, stamp) && std::getline(in, fingerprint))
        {
            if (!fingerprint.empty() && fingerprint.back() == '\r')
                fingerprint.pop_back();
            return fingerprint;
        }
    }
    return {};
}

/// A run in which the include probe could not be started.
[[nodiscard]] CompileRun NeverSpawned()
{
    return CompileRun { .exitCode = NotSpawned, .out = {}, .err = {} };
}

/// Makes a file's CONTENTS unreadable for as long as it is alive.
///
/// Two mechanisms, because the two OSes deny a read differently and only one of
/// them is the case this guards against. On Windows it is an exclusive open --
/// share mode zero -- which is literally what a scanner holding a header does, and
/// is the failure this whole defect was traced from; POSIX permission bits do
/// nothing there, since `std::filesystem::permissions` only toggles the read-only
/// attribute and a read-only file reads perfectly well. On POSIX it is the
/// permission bits, which root then ignores.
///
/// Neither is guaranteed, so `Held()` asks rather than assumes: a case that quietly
/// degraded to "the file was readable after all" would assert nothing while looking
/// green. The directory entry stays visible and stat-able under both, which is what
/// makes this reach `HashFileContents` rather than being skipped earlier.
class UnreadableFile
{
  public:
    explicit UnreadableFile(std::filesystem::path path):
        _path { std::move(path) }
    {
#if defined(_WIN32)
        _handle = ::CreateFileA(_path.string().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
#else
        std::error_code ec;
        std::filesystem::permissions(_path, std::filesystem::perms::none, ec);
#endif
    }

    ~UnreadableFile()
    {
#if defined(_WIN32)
        if (_handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(_handle);
#else
        std::error_code ec;
        std::filesystem::permissions(_path, std::filesystem::perms::owner_all, ec);
#endif
    }

    UnreadableFile(UnreadableFile const&) = delete;
    UnreadableFile& operator=(UnreadableFile const&) = delete;
    UnreadableFile(UnreadableFile&&) = delete;
    UnreadableFile& operator=(UnreadableFile&&) = delete;

    /// @return True when the contents really cannot be read now.
    [[nodiscard]] bool Held() const
    {
        std::ifstream probe { _path, std::ios::binary };
        return !probe.good();
    }

  private:
    std::filesystem::path _path;
#if defined(_WIN32)
    HANDLE _handle { INVALID_HANDLE_VALUE };
#endif
};
} // namespace

TEST_CASE("A fingerprint from a probe that never ran is refused, not returned as an identity", "[toolchain-probe]")
{
    // Issue #225, as reported: `clang++` digested one value, then another, then the
    // first again across five node startups, with nothing at either end saying so.
    // The include probe is the unstable half -- it spawns a process, and a spawn can
    // fail for reasons that have nothing to do with the toolchain.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-unrun" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-unrun-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    auto const good = CompileRun { .exitCode = 0, .out = {}, .err = VerboseNaming(root) };
    SequencedRunner runner { { good, NeverSpawned(), NeverSpawned(), good } };
    ScriptedToolchainHost host;

    // A REAL version line throughout, which is what took this past the existing
    // guard: `NoEvidence` needs the banner to be the fallback name, and it is not.
    constexpr std::string_view banner = "clang version 20.1.8";
    auto const first = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
    CHECK(first.Usable());
    CHECK_FALSE(first.fingerprint.empty());

    auto const failed = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
    auto const failedAgain = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));

    // Named, so both surfaces can say WHICH way the identity is unusable.
    CHECK_FALSE(failed.Usable());
    CHECK(failed.defect == IdentityDefect::UnrunProbe);

    // The second consecutive failure is the half a stamp cannot fix on its own. The
    // roots feed the stamp too, so a failure stamps CONSISTENTLY -- before this, the
    // first failure's value was written and the second one hit it, and a machine
    // whose probe kept failing settled on the wrong fingerprint permanently.
    CHECK_FALSE(failedAgain.Usable());
    CHECK(failedAgain.defect == IdentityDefect::UnrunProbe);

    // Read BEFORE the recovering call, which is the whole point of reading it: a
    // later success rewrites the entry, so an assertion made after one cannot tell a
    // cache that was never polluted from one that was and got overwritten.
    CHECK(StoredFingerprint(state) == first.fingerprint);

    // And a probe that works again is the same toolchain it always was.
    auto const recovered = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
    CHECK(recovered.Usable());
    CHECK(recovered.fingerprint == first.fingerprint);
}

TEST_CASE("A driver that answered with no roots is still cached", "[toolchain-probe]")
{
    // The over-correction guard. `NoEvidence` is a stable property of the machine --
    // a compiler that cannot be asked its version and has no derivable include tree
    // is that on every run -- so re-walking it buys nothing, and only the probe that
    // did NOT RUN is excluded from the cache.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-noevidence" };
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-noevidence-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    // Exit 0 with no search list: the driver ANSWERED, and listed nothing.
    CountingRunner runner { "" };
    ScriptedToolchainHost host;

    // The banner is the fallback name, which is the third condition.
    auto const identity = CachedFingerprintSerially(runner, host, compiler, "cc", DriverOf(Flavor::Clang));

    CHECK(identity.defect == IdentityDefect::NoEvidence);
    CHECK(StoredFingerprint(state) == identity.fingerprint);
}

// --- the evidence a fingerprint rests on ---------------------------------------

TEST_CASE("A fingerprint carries the evidence it was derived from", "[toolchain-probe]")
{
    // Issue #259. The identity used to be the digest and nothing else, so a caller
    // that needs to record WHAT the digest rests on -- the node, so that noticing the
    // toolchain move later costs no walk -- derived the resolved path, the roots and
    // the stamp a SECOND time beside the call. That cost one extra driver spawn per
    // toolchain per survey, forever, on every machine in the fleet.
    //
    // What is asserted is not "some evidence came back" but that it is the SAME VALUE
    // that second derivation produced, field for field. It has to be: the digest is a
    // hash of exactly these, so anything else here would be a caller recording
    // evidence for a fingerprint that does not describe it -- a toolchain watching
    // roots its own identity does not cover, which is silent from both ends.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-evidence" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-evidence-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    // A real version line, so the identity is `Usable` and this case is about the
    // evidence rather than about a defect.
    constexpr std::string_view banner = "clang version 20.1.8";

    CountingRunner runner { VerboseNaming(root) };
    ScriptedToolchainHost host;

    // Exactly what the caller used to compute beside the call: the same three
    // functions, the same seams, the same arguments. Derived through a runner of its
    // own so the spawn it costs stays out of the count below -- that spawn is what
    // this change removes, and it would otherwise be paid again by the assertion that
    // it is gone.
    CountingRunner reference { VerboseNaming(root) };
    auto const expectedCompiler = host.ResolveOnSearchPath(compiler).value_or(compiler);
    auto const expectedRoots = DiscoverIncludePaths(reference, host, compiler, DriverOf(Flavor::Clang)).roots;
    auto const expectedStamp = ComputeToolchainStamp(banner, expectedCompiler, expectedRoots);

    // Both non-empty, or every comparison below would hold vacuously. Empty roots and
    // an empty stamp are ordinary answers in production and are asserted separately;
    // here they would only mean the fixture never described a toolchain.
    REQUIRE(expectedRoots == std::vector<std::string> { root });
    REQUIRE_FALSE(expectedStamp.empty());

    SECTION("on the call that walks the tree")
    {
        auto const identity = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
        REQUIRE(identity.Usable());
        REQUIRE(identity.evidence.has_value());
        auto const& evidence = Pace::Testing::Unwrap(identity.evidence);

        CHECK(evidence.compiler == expectedCompiler);
        CHECK(evidence.banner == banner);
        CHECK(evidence.roots == expectedRoots);
        CHECK(evidence.stamp == expectedStamp);
    }

    SECTION("and on the cache hit that skips it")
    {
        // The half that decides whether this is worth anything. A warm start is a
        // HIT, and a hit returns a digest the cache file holds while saying nothing
        // about the roots -- so the caller's second probe ran on every start of every
        // node forever. The walk was cached; the spawn was not.
        auto const cold = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));

        // Content edited with the directory clock untouched, which is the documented
        // blind spot of an mtime stamp -- and here it is the instrument. A call that
        // RE-WALKED would now digest different bytes, so an unchanged fingerprint is
        // what proves the second call is a hit rather than a repeat of the first.
        tree.Write("inc/a.hpp", "edited in place");
        auto const hit = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
        REQUIRE(hit.fingerprint == cold.fingerprint);

        REQUIRE(hit.evidence.has_value());
        auto const& evidence = Pace::Testing::Unwrap(hit.evidence);
        CHECK(evidence.compiler == expectedCompiler);
        CHECK(evidence.banner == banner);
        CHECK(evidence.roots == expectedRoots);
        CHECK(evidence.stamp == expectedStamp);

        // One spawn per call and no more. Discovery cannot be cached behind the stamp
        // -- it is what the stamp is computed FROM -- so two calls are two spawns; the
        // point is that saying what the digest covers needs no THIRD one.
        CHECK(runner.Calls() == 2);
    }
}

TEST_CASE("An identity nothing measured carries no evidence", "[toolchain-probe]")
{
    Pace::Testing::ScratchDirectory tree { "pace-tcp-evidence-unrun" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-evidence-unrun-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };
    ScriptedToolchainHost host;

    constexpr std::string_view banner = "clang version 20.1.8";

    SECTION("a probe that could not be spawned")
    {
        // The guard that used to live at the caller, moved into the type. A record of
        // evidence built on a probe that never RAN would name an empty root set while
        // the digest beside it claims to cover the toolchain's -- so that toolchain
        // would stop noticing an SDK-side change permanently, and in silence from both
        // ends. Disengaged is what makes writing one down impossible rather than
        // merely discouraged.
        SequencedRunner runner { { NeverSpawned() } };
        auto const identity = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));

        CHECK(identity.defect == IdentityDefect::UnrunProbe);
        CHECK_FALSE(identity.evidence.has_value());
    }

    SECTION("a probe that ran and listed nothing")
    {
        // The other side, and the reason this cannot be asked as an empty `roots`.
        // Several mechanisms legitimately find no root at all, and every one of them
        // is served on a banner-only fingerprint -- so an answer of nothing is still
        // an answer, and still evidence a node may watch.
        CountingRunner runner { "" };
        auto const identity = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));

        REQUIRE(identity.Usable());
        REQUIRE(identity.evidence.has_value());
        CHECK(Pace::Testing::Unwrap(identity.evidence).roots.empty());
    }
}

TEST_CASE("A header that could not be read leaves the walk incomplete and uncached", "[toolchain-probe]")
{
    // The same defect class as issue #225 one layer down, and the worse of the two on
    // its own. A short walk inside a root that IS there moves NOTHING the stamp
    // covers -- `ComputeToolchainStamp` folds each root's path and mtime, never its
    // contents -- so before this the short digest was written under a stamp that
    // still validated, and every later run hit it without walking anything. There was
    // no self-correcting run to wait for.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-partial" };
    tree.Write("inc/readable.hpp", "content");
    tree.Write("inc/locked.hpp", "secret");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const includeDir = std::filesystem::path { tree.Path().string() } / "inc";
    auto const locked = includeDir / "locked.hpp";

    UnreadableFile const held { locked };

    // REQUIRED rather than skipped past. Both supported platforms can deny a read, so
    // a host where this does not hold is a case that cannot do its job, and saying so
    // beats passing without asserting anything.
    //
    // **This comment used to carry #1128 as a local reason to avoid `SKIP` entirely**:
    // Catch2 exits with its failed-assertion count, so `SKIP_RETURN_CODE 4` reported
    // any case with exactly four failures as skipped -- and the pre-fix run of this
    // very case produced exactly four. The hazard was real, correctly diagnosed, and
    // written down where only this file could see it while all five binaries carried
    // it. It is fixed at the mechanism now (ctest keys on the OUTPUT), so `SKIP` is
    // safe here; the argument above stands on its own merits rather than on that.
    REQUIRE(held.Held());

    std::vector<std::string> const roots { includeDir.string() };
    auto const scan = WalkSerially(roots);

    // The readable header still arrives -- one bad file must not cost the rest.
    CHECK(scan.files.size() == 1);
    CHECK(HasPath(scan.files, "readable.hpp"));
    CHECK_FALSE(scan.complete);

    // And the identity built on it is refused and left out of the cache.
    Pace::Testing::ScratchDirectory state { "pace-tcp-partial-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };
    CountingRunner runner { VerboseNaming(includeDir.string()) };
    ScriptedToolchainHost host;

    auto const identity = CachedFingerprintSerially(runner, host, compiler, "clang version 20.1.8", DriverOf(Flavor::Clang));

    CHECK_FALSE(identity.Usable());
    CHECK(identity.defect == IdentityDefect::PartialTree);
    CHECK(StoredFingerprint(state).empty());
}

TEST_CASE("Every defect can be explained to an operator", "[toolchain-probe]")
{
    // The `RowsInEnumeratorOrder` assert checks that a row SITS at its enumerator,
    // not that anyone filled it in -- so a defect added with an empty row would
    // compile and then refuse a toolchain with a blank sentence after the colon.
    CHECK(ExplainDefect(IdentityDefect::None).reason.empty());
    CHECK(ExplainDefect(IdentityDefect::None).remedy.empty());

    for (auto const& row: IdentityDefectTable)
    {
        if (row.defect == IdentityDefect::None)
            continue;
        INFO("defect " << static_cast<int>(row.defect));
        CHECK_FALSE(row.reason.empty());
        CHECK_FALSE(row.remedy.empty());
    }
}

// --- the compiler banner ------------------------------------------------------

TEST_CASE("One command answers both questions asked of a compiler", "[toolchain-probe]")
{
    // `CompilerBanner` asks what a compiler IS and `NodeToolchains`' `CanSpawn` asks
    // whether it STARTS, and they must ask identically -- otherwise a node judges
    // spawnability from an invocation it then never uses. They diverged once, with
    // `--version` written out in `CanSpawn` while the banner probe learned that `cl`
    // answers only when asked bare, so this pins the shared builder rather than
    // leaving it implied by two call sites.
    CHECK(VersionProbeCommand("cl") == std::vector<std::string> { "cl" });
    CHECK(VersionProbeCommand(R"(C:\MSVC\CL.EXE)") == std::vector<std::string> { R"(C:\MSVC\CL.EXE)" });
    CHECK(VersionProbeCommand("clang-cl") == std::vector<std::string> { "clang-cl", "--version" });
    CHECK(VersionProbeCommand("/usr/bin/g++") == std::vector<std::string> { "/usr/bin/g++", "--version" });
    CHECK(VersionProbeCommand("mystery-cc") == std::vector<std::string> { "mystery-cc", "--version" });
}

TEST_CASE("MSVC is asked for its version the one way it answers", "[toolchain-probe]")
{
    // `cl` is spawned BARE. It has no `--version`, and the exit-code gate below is
    // deliberate, so asking it that way put every MSVC compiler on the fallback and
    // gave them all one identity: the string `cl`. That string is the cache key's
    // compiler identity, so a 14.51 object was replayed for a 14.44 compile under a
    // zero exit code (issue #195).
    //
    // The ARGV is asserted, not only the result, because the result alone cannot
    // tell "asked correctly" from "asked wrongly and the fixture answered anyway".
    // A row that grew a flag would put MSVC back on the fallback in silence.
    ScriptedRunner msvc { CompileRun { .exitCode = 0, .out = std::string { ClBareBanner1451 }, .err = {} } };
    CHECK(CompilerBanner(msvc, "cl") == "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36252 for x64");
    CHECK(msvc.LastArgv() == std::vector<std::string> { "cl" });

    // Every other driver keeps `--version`, clang-cl included -- it is clang's own
    // option rather than a GNU-family one, and clang-cl exits 0 from it.
    for (auto const* compiler: { "clang-cl", "g++", "/usr/bin/clang", "some-unknown-driver" })
    {
        ScriptedRunner other { CompileRun { .exitCode = 0, .out = "v 1.0\n", .err = {} } };
        CHECK(CompilerBanner(other, compiler) == "v 1.0");
        CHECK(other.LastArgv() == std::vector<std::string> { compiler, "--version" });
    }
}

TEST_CASE("Two MSVC toolsets do not share one identity", "[toolchain-probe]")
{
    // The regression, stated as the thing that went wrong: both of these used to be
    // the string `cl`, so `ComputeManifestKey` and `ComputeKey` could not tell 14.44
    // from 14.51 and a direct-mode hit crossed between them -- silently, because
    // `ValidateManifest` compares this same value and was comparing "cl" with "cl".
    ScriptedRunner newer { CompileRun { .exitCode = 0, .out = std::string { ClBareBanner1451 }, .err = {} } };
    ScriptedRunner older { CompileRun { .exitCode = 0, .out = std::string { ClBareBanner1444 }, .err = {} } };

    auto const a = CompilerBanner(newer, "cl");
    auto const b = CompilerBanner(older, "cl");

    CHECK(a != b);
    // Neither is the fallback. A test that only checked they differ would still
    // pass with one of them left on the normalized name.
    CHECK(a != "cl");
    CHECK(b != "cl");
    // The target architecture rides along, which is what separates the x86 and x64
    // `cl.exe` of ONE toolset: they share their include roots exactly, so nothing
    // else in a fingerprint or in a direct-mode key can tell those two apart.
    CHECK(a.contains("x64"));
}

TEST_CASE("A banner carries no line ending", "[toolchain-probe]")
{
    // Measured: `cl` ends its banner with CRLF, `clang-cl` with LF. This value is a
    // cache key input and a fingerprint input, so a surviving `\r` would put a byte
    // describing the HOST's line-ending convention into the identity of the
    // COMPILER -- separating two things that are the same, and nothing else.
    ScriptedRunner crlf { CompileRun { .exitCode = 0, .out = "some-cc 1.2.3\r\nmore\r\n", .err = {} } };
    ScriptedRunner lf { CompileRun { .exitCode = 0, .out = "some-cc 1.2.3\nmore\n", .err = {} } };
    CHECK(CompilerBanner(crlf, "some-cc") == "some-cc 1.2.3");
    CHECK(CompilerBanner(lf, "some-cc") == "some-cc 1.2.3");
}

TEST_CASE("A banner falls back to a normalized name, not the spelling", "[toolchain-probe]")
{
    // The fallback is now reached only by a driver that cannot be run at all, or
    // answers nothing: the table gives every driver a probe it exits ZERO from.
    // Scripted here with `cl`'s real `--version` refusal, which is what used to
    // reach it and is still a faithful "ran, failed, and said something".
    //
    // Returning the basename AS SPELLED made the digest depend on how the compiler
    // was named rather than on which compiler it is: a worker configured with
    // `C:\path\cl.exe` and a build invoking bare `cl` computed different
    // fingerprints, and the scheduler matched neither to the other -- "no worker
    // matches this toolchain", on a fleet where both ends were pointed at the same
    // compiler.
    ScriptedRunner refuses { CompileRun { .exitCode = 2, .out = std::string { ClVersionRefusal }, .err = {} } };

    auto const bare = CompilerBanner(refuses, "cl");
    auto const full = CompilerBanner(refuses, R"(C:\Program Files\MSVC\bin\cl.exe)");
    auto const posix = CompilerBanner(refuses, "/usr/bin/cl");
    auto const shouty = CompilerBanner(refuses, R"(C:\MSVC\CL.EXE)");

    CHECK(bare == "cl");
    CHECK(full == bare);
    CHECK(posix == bare);
    // Case-folded for the same reason ClassifyCompiler folds: "which driver is
    // this" and "what do we call it" must not disagree about CL.EXE.
    CHECK(shouty == bare);
}

TEST_CASE("A working --version wins over the fallback", "[toolchain-probe]")
{
    // The fallback is a last resort, not the normal path. A GNU driver answers
    // --version with real content, and that content -- not its filename -- is what
    // distinguishes two toolchains.
    ScriptedRunner answers { CompileRun { .exitCode = 0, .out = "g++ (GCC) 14.2.0\nCopyright ...", .err = {} } };
    CHECK(CompilerBanner(answers, "/usr/bin/g++") == "g++ (GCC) 14.2.0");
}

// --- the target a driver will actually generate for --------------------------

namespace
{
/// Real `clang-cl -### /TP /c NUL` stderr from ONE clang-cl binary, run twice.
///
/// The PAIR is the defect, which is why both are here rather than one. Same driver,
/// same `--version` banner, same resource directory -- so the same toolchain
/// fingerprint, which is exactly what makes the two ends match once the VC toolset
/// and the Windows SDK left that digest. What differs is the only thing neither the
/// banner nor the resource tree records: which MSVC clang could see, and therefore
/// the compatibility version it bakes into code generation.
///
/// Captured rather than invented, and trimmed to the shape the parser must cope
/// with. The trimming deliberately KEEPS the trap: `Target:` on line two names a
/// triple as well, unversioned, three lines closer to the top than the answer.
constexpr std::string_view ClangClDriverLineService =
    R"(clang version 22.1.3 (https://github.com/llvm/llvm-project e9846648fd61)
Target: x86_64-pc-windows-msvc
Thread model: posix
InstalledDir: C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin
 (in-process)
 "C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\VC\\Tools\\Llvm\\x64\\bin\\clang-cl.exe" "-cc1" "-triple" "x86_64-pc-windows-msvc19.33.0" "-emit-obj" "-fms-compatibility-version=19.33" "-o" "NUL.obj" "-x" "c++" "NUL"
)";

/// The same binary again, from inside a developer command prompt.
constexpr std::string_view ClangClDriverLineDeveloperPrompt =
    R"(clang version 22.1.3 (https://github.com/llvm/llvm-project e9846648fd61)
Target: x86_64-pc-windows-msvc
Thread model: posix
InstalledDir: C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin
 (in-process)
 "C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\VC\\Tools\\Llvm\\x64\\bin\\clang-cl.exe" "-cc1" "-triple" "x86_64-pc-windows-msvc19.51.36252" "-emit-obj" "-fms-compatibility-version=19.51.36252" "-o" "NUL.obj" "-x" "c++" "NUL"
)";

/// Real `clang -### -x c++ -c /dev/null` stderr from an Ubuntu clang 20.
constexpr std::string_view GnuClangDriverLine =
    R"(Ubuntu clang version 20.1.2 (0ubuntu1~24.04.3)
Target: x86_64-pc-linux-gnu
Thread model: posix
InstalledDir: /usr/lib/llvm-20/bin
 (in-process)
 "/usr/lib/llvm-20/bin/clang" "-cc1" "-triple" "x86_64-pc-linux-gnu" "-emit-obj" "-disable-free" "-main-file-name" "null" "-o" "null.o" "-x" "c++" "/dev/null"
)";
} // namespace

TEST_CASE("The frontend line's triple is read, never the unversioned Target: header", "[toolchain-probe]")
{
    // Both lines name a triple and the header comes first, so a parser that took
    // whichever it found would take the wrong one -- and would look right doing it,
    // since the architecture it pins is correct. What the header drops is the
    // version suffix, which is where -fms-compatibility-version lives and therefore
    // the only part of the answer this whole probe exists to carry.
    CHECK(ParseDriverTargetTriple(ClangClDriverLineDeveloperPrompt) == "x86_64-pc-windows-msvc19.51.36252");
    CHECK(ParseDriverTargetTriple(ClangClDriverLineService) == "x86_64-pc-windows-msvc19.33.0");
    CHECK(ParseDriverTargetTriple(GnuClangDriverLine) == "x86_64-pc-linux-gnu");
}

TEST_CASE("One clang-cl reports two targets depending on the MSVC it can see", "[toolchain-probe]")
{
    // The regression this exists for. A worker runs as a Windows service and
    // inherits no developer prompt, so clang finds no MSVC and falls back to its own
    // built-in default; a launcher in a developer prompt finds the installed one.
    // Same binary, same banner, same resource directory -- so the same fingerprint,
    // and the scheduler matches them. The two targets differ, and clang's Microsoft
    // C++ ABI gates version-specific code generation on exactly that difference.
    auto const service = ParseDriverTargetTriple(ClangClDriverLineService);
    auto const developerPrompt = ParseDriverTargetTriple(ClangClDriverLineDeveloperPrompt);

    REQUIRE_FALSE(service.empty());
    REQUIRE_FALSE(developerPrompt.empty());
    CHECK(service != developerPrompt);
}

TEST_CASE("A quoted path with spaces does not shift the triple that follows it", "[toolchain-probe]")
{
    // The value is read POSITIONALLY -- the argument after `-triple` -- and clang
    // prints the driver's own path first, quoted, with spaces in it on every
    // ordinary Windows install. Splitting on whitespace alone would break that into
    // two tokens and slide the read along by one, which returns a neighbouring
    // token rather than failing.
    CHECK(ParseDriverTargetTriple(ClangClDriverLineService) == "x86_64-pc-windows-msvc19.33.0");
}

TEST_CASE("A driver line that names no triple this can trust yields nothing", "[toolchain-probe]")
{
    // Empty is the safe answer in every one of these: it leaves the cache key
    // spelled as it is today and the dispatch line unpinned, which costs a MISS
    // between two machines that disagree about whether the probe worked -- never a
    // hit on an object built for another target.

    // No frontend line at all: a driver that did not understand the probe.
    CHECK(ParseDriverTargetTriple("clang: error: no such file or directory: 'NUL'\n").empty());

    // A banner and a Target: header, and nothing else. The header must NOT answer.
    CHECK(ParseDriverTargetTriple("clang version 22.1.3\nTarget: x86_64-pc-windows-msvc\n").empty());

    // `-triple` as the last token on the line: nothing follows it to read.
    CHECK(ParseDriverTargetTriple(R"( "clang" "-cc1" "-triple")").empty());

    // A value carrying a path separator is a parse that went wrong. Returning it
    // would split the fleet's keys by install location and hand a worker an
    // argument its own filter has to refuse.
    CHECK(ParseDriverTargetTriple(R"( "clang" "-cc1" "-triple" "/usr/lib/llvm-20/bin")").empty());
    CHECK(ParseDriverTargetTriple(R"( "clang" "-cc1" "-triple" "C:\\Program Files\\x")").empty());

    // A token with no dash is not a triple.
    CHECK(ParseDriverTargetTriple(R"( "clang" "-cc1" "-triple" "x86_64")").empty());

    // `-triple` carrying no value leaves the next FLAG standing where the value
    // should be, and a flag satisfies every other rule on the list: it is short, it
    // has a dash in it, and it is made of nothing else. Read positionally, that
    // returns somebody else's option as the target -- and it would reach both a
    // cache key and a `--target=` argument.
    CHECK(ParseDriverTargetTriple(R"( "clang" "-cc1" "-triple" "-emit-obj" "-o" "a.o")").empty());
    CHECK(ParseDriverTargetTriple(R"( "clang" "-cc1" "-triple" "--target=x86_64-pc-linux-gnu")").empty());
}

TEST_CASE("CRLF in a captured driver line does not hide the triple", "[toolchain-probe]")
{
    // A capture taken on Windows, or piped through a tool that rewrote the line
    // endings, carries a trailing carriage return. Left on the final token it would
    // fail the shape check and the probe would answer nothing at all.
    CHECK(ParseDriverTargetTriple(" \"clang\" \"-cc1\" \"-triple\" \"x86_64-pc-linux-gnu\"\r\n") == "x86_64-pc-linux-gnu");
}

namespace
{
/// Real `g++ -### -x c++ -c /dev/null` stderr from an Ubuntu GCC 14.
///
/// GCC prints no `-cc1` invocation at all -- its frontend is `cc1plus` and takes no
/// `-triple` -- so the `Target:` header is not a lesser answer here, it is the only
/// one. That is the exact opposite of a clang driver, where the same header is the
/// unversioned half-answer, and it is why the two mechanisms are separate rather
/// than one parser trying both lines.
constexpr std::string_view GnuGccDriverLine =
    R"(Using built-in specs.
COLLECT_GCC=g++
OFFLOAD_TARGET_NAMES=nvptx-none:amdgcn-amdhsa
Target: x86_64-linux-gnu
Configured with: ../src/configure -v --with-pkgversion='Ubuntu 14.2.0-4ubuntu2~24.04.1'
Thread model: posix
gcc version 14.2.0 (Ubuntu 14.2.0-4ubuntu2~24.04.1)
)";
} // namespace

TEST_CASE("A GNU driver names its target on a header, and that is all it names", "[toolchain-probe]")
{
    CHECK(ParseDriverTargetHeader(GnuGccDriverLine) == "x86_64-linux-gnu");

    // And the frontend reader finds nothing in it, which is the whole reason this
    // driver needs a mechanism of its own rather than a fallback inside that one.
    CHECK(ParseDriverTargetTriple(GnuGccDriverLine).empty());
}

TEST_CASE("The two target mechanisms disagree about a clang driver, deliberately", "[toolchain-probe]")
{
    // Both readers answer on the same clang output, and they answer DIFFERENTLY.
    // The header drops the version suffix that carries `-fms-compatibility-version`;
    // the frontend line keeps it. Which one is right is a property of the driver, so
    // it is settled by the table rather than by whichever line a parser reaches
    // first -- and pointing a clang driver at the header reader would be a silent
    // downgrade that still looked like an answer.
    CHECK(ParseDriverTargetHeader(ClangClDriverLineDeveloperPrompt) == "x86_64-pc-windows-msvc");
    CHECK(ParseDriverTargetTriple(ClangClDriverLineDeveloperPrompt) == "x86_64-pc-windows-msvc19.51.36252");
}

TEST_CASE("A GNU target header that names nothing usable yields nothing", "[toolchain-probe]")
{
    CHECK(ParseDriverTargetHeader("Target:\n").empty());
    CHECK(ParseDriverTargetHeader("Using built-in specs.\nThread model: posix\n").empty());
    // A path is a parse that went wrong, and it would reach a cache key.
    CHECK(ParseDriverTargetHeader("Target: /usr/lib/gcc/x86_64-linux-gnu\n").empty());
    // Tolerated, for the reason the other reader tolerates it.
    CHECK(ParseDriverTargetHeader("Target: x86_64-linux-gnu\r\n") == "x86_64-linux-gnu");
}

TEST_CASE("gcc is asked for its target and never told one", "[toolchain-probe]")
{
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = {}, .err = std::string { GnuGccDriverLine } } };

    CHECK(DiscoverTargetTriple(runner, "/usr/bin/g++", SpecFor(Flavor::Gcc)) == "x86_64-linux-gnu");
    CHECK(runner.Calls() == 1);
}

TEST_CASE("A driver with no target to state is not spawned at all", "[toolchain-probe]")
{
    // `cl` has no `-###` and no `--target`: which code generator runs is decided by
    // WHICH cl.exe is invoked, and no command line can restate that. Asking anyway
    // would spend a process per translation unit to learn nothing.
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = {}, .err = std::string { GnuClangDriverLine } } };

    CHECK(DiscoverTargetTriple(runner, "cl.exe", SpecFor(Flavor::Cl)).empty());
    CHECK(DiscoverTargetTriple(runner, "mystery", SpecFor(Flavor::Unknown)).empty());
    CHECK(runner.Calls() == 0);
}

TEST_CASE("A clang driver is asked over an empty input, and its stderr is what is read", "[toolchain-probe]")
{
    // stdout is deliberately populated with something that would parse, because
    // `-###` writes every line to STDERR and reading the wrong stream is the defect
    // this pins: it would silently answer nothing on every machine.
    ScriptedRunner runner { CompileRun { .exitCode = 0,
                                         .out = R"( "clang" "-cc1" "-triple" "wrong-stream-triple")",
                                         .err = std::string { GnuClangDriverLine } } };

    CHECK(DiscoverTargetTriple(runner, "/usr/bin/clang", SpecFor(Flavor::Clang)) == "x86_64-pc-linux-gnu");

    auto const& argv = runner.LastArgv();
    REQUIRE(argv.size() >= 3);
    CHECK(argv.front() == "/usr/bin/clang");
    CHECK(std::ranges::contains(argv, "-###"));
    // The language is named because the input has no extension to read it from. A
    // driver that cannot tell what it is being handed prints no frontend line, and
    // that failure looks exactly like "this driver has no target".
    CHECK(std::ranges::contains(argv, "-x"));
    CHECK(std::ranges::contains(argv, "c++"));
}

TEST_CASE("clang-cl is asked in its own spelling", "[toolchain-probe]")
{
    ScriptedRunner runner { CompileRun {
        .exitCode = 0, .out = {}, .err = std::string { ClangClDriverLineDeveloperPrompt } } };

    CHECK(DiscoverTargetTriple(runner, "clang-cl.exe", SpecFor(Flavor::ClangCl)) == "x86_64-pc-windows-msvc19.51.36252");

    auto const& argv = runner.LastArgv();
    CHECK(std::ranges::contains(argv, "-###"));
    // `/TP`, not `-x c++`: the MSVC driver spells the language its own way, and a
    // GNU spelling here would make clang-cl print a warning instead of a frontend
    // line.
    CHECK(std::ranges::contains(argv, "/TP"));
}

TEST_CASE("A driver that exits non-zero can still have named its target", "[toolchain-probe]")
{
    // The exit code is not consulted, for the same reason the include probe does not
    // consult it: the frontend line is printed before anything that could fail, and
    // a driver can exit non-zero over the empty input it was handed while its answer
    // is perfectly good.
    ScriptedRunner runner { CompileRun { .exitCode = 1, .out = {}, .err = std::string { GnuClangDriverLine } } };
    CHECK(DiscoverTargetTriple(runner, "clang", SpecFor(Flavor::Clang)) == "x86_64-pc-linux-gnu");
}

TEST_CASE("A toolchain label says what the compiler is, where a fingerprint cannot", "[cc][toolchain][label]")
{
    using Pace::Cc::ToolchainLabel;

    // #194. Two MSVC toolsets on one machine are two opaque hashes on `/fleet`, and
    // an ordinary Visual Studio update leaves exactly that. The label is what tells
    // them apart for a person.
    CHECK(ToolchainLabel("cl.exe", "Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207 for x64")
          == "cl 19.44.35207");
    CHECK(ToolchainLabel("cl.exe", "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36231 for x64")
          == "cl 19.51.36231");

    // The distribution's own revision carries letters, so it is passed over for the
    // upstream version -- which is the number an operator matches against a compiler
    // they have elsewhere.
    CHECK(ToolchainLabel("/usr/bin/g++", "g++ (Ubuntu 14.2.0-4ubuntu2) 14.2.0") == "g++ 14.2.0");

    // A GNU driver prints its own NAME first, and a version-suffixed one is a
    // first-class discovered case. Anchoring on a token that merely contains digits
    // took `g++-13` for `13` and labelled it `g++-13 13` -- so two nodes on 13.2.0 and
    // 13.3.0 rendered identically, which is precisely the confusion this exists to
    // remove.
    CHECK(ToolchainLabel("/usr/bin/g++-13", "g++-13 (Ubuntu 13.3.0-6ubuntu2) 13.3.0") == "g++-13 13.3.0");

    // And a target triple is full of digits that are not versions.
    CHECK(ToolchainLabel("/opt/cross/bin/aarch64-none-elf-gcc", "aarch64-none-elf-gcc (GCC) 12.2.0")
          == "aarch64-none-elf-gcc 12.2.0");

    // A dot is required, so a stray number is not mistaken for a version. The tool's
    // name alone is still true, which is the safe direction -- a wrong number is worse
    // than none.
    CHECK(ToolchainLabel("g++", "g++ built in 2024") == "g++");

    // A parenthesised version is still a version: punctuation is trimmed from both
    // ends before the predicate is asked, or a banner that brackets its number would
    // be silently unlabelled.
    CHECK(ToolchainLabel("clang++", "Debian clang version 17.0.6 (3)") == "clang++ 17.0.6");

    // No version is not a failure. A translated banner, a wrapper that prints its own
    // name, and the basename `CompilerBanner` falls back to when a compiler cannot be
    // run all land here -- and the tool alone still separates two different
    // compilers, which the fingerprint alone did not do for a reader.
    CHECK(ToolchainLabel("/opt/toolchain/g++", "some wrapper with nothing numeric") == "g++");
    CHECK(ToolchainLabel("clang++", "") == "clang++");

    // Empty only when there is no compiler to name.
    CHECK(ToolchainLabel("", "Version 1.2.3").empty());
}

TEST_CASE("A toolchain family is what the banner says answered, not what was invoked", "[cc][toolchain][family]")
{
    using Pace::Cc::ToolchainFamily;

    constexpr std::string_view AppleBanner = "Apple clang version 17.0.0 (clang-1700.0.13.5)";
    constexpr std::string_view LlvmBanner = "clang version 18.1.8";
    constexpr std::string_view GnuBanner = "gcc (GCC) 13.2.0";

    // Apple's version numbers are not LLVM's, so the two are different families however they are invoked.
    CHECK(ToolchainFamily("/usr/bin/clang", AppleBanner) == "apple-clang");
    CHECK(ToolchainFamily("/usr/bin/clang", LlvmBanner) == "clang");
    CHECK(ToolchainFamily("/usr/bin/clang++", AppleBanner) == "apple-clang++");
    CHECK(ToolchainFamily("/usr/bin/clang++", "Ubuntu clang version 20.1.2 (0ubuntu1)") == "clang++");

    // Apple clang installed as `gcc` -- what macOS ships -- is Apple clang, never GNU gcc.
    CHECK(ToolchainFamily("/usr/bin/gcc", AppleBanner) == "apple-clang");
    CHECK(ToolchainFamily("/usr/bin/g++", AppleBanner) == "apple-clang++");
    CHECK(ToolchainFamily("/usr/bin/gcc", GnuBanner) == "gcc");
    CHECK(ToolchainFamily("/usr/bin/g++-13", "g++-13 (Ubuntu 13.3.0-6ubuntu2) 13.3.0") == "g++");

    // `cc` and `c++` name a policy; the banner names the product.
    CHECK(ToolchainFamily("/usr/bin/cc", "cc (GCC) 16.2.1 20260101") == "gcc");
    CHECK(ToolchainFamily("/usr/bin/c++", "c++ (GCC) 16.2.1 20260101") == "g++");
    CHECK(ToolchainFamily("/usr/bin/cc", AppleBanner) == "apple-clang");
    CHECK(ToolchainFamily("/usr/bin/c++", LlvmBanner) == "clang++");

    // clang-cl prints plain clang's banner; its NAME is what separates it, and the banner must not undo that.
    CHECK(ToolchainFamily("clang-cl.exe", LlvmBanner) == "clang-cl");
    CHECK(ToolchainFamily("CL.EXE", "Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207 for x64") == "cl");

    // Nothing read, nothing said: the unrun-driver fallback, an empty banner, and a cross driver no row knows.
    CHECK(ToolchainFamily("/usr/bin/cc", "cc").empty());
    CHECK(ToolchainFamily("/usr/bin/gcc", "").empty());
    CHECK(ToolchainFamily("/opt/cross/bin/aarch64-none-elf-gcc", "aarch64-none-elf-gcc (GCC) 12.2.0").empty());
}

TEST_CASE("A real toolchain's label is one a scheduler records", "[cc][toolchain][label]")
{
    using Pace::Cc::ToolchainLabel;

    // A scheduler refuses a lease whose label is not UTF-8 or is longer than it records, and the
    // launcher then sends the lease with no label at all -- so a real compiler whose label fell
    // outside the bound would be shown to an operator as a bare hash. The bound's own
    // `static_assert` is over literals; this asks the function that writes the labels, on the
    // banners real drivers print, including the longest names this project meets: target-prefixed
    // cross drivers.
    struct Real
    {
        std::string_view compiler;
        std::string_view banner;
    };
    auto const reals = std::array {
        Real { .compiler = "cl.exe", .banner = "Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207 for x64" },
        Real { .compiler = "/usr/bin/g++-13", .banner = "g++-13 (Ubuntu 13.3.0-6ubuntu2) 13.3.0" },
        Real { .compiler = "/usr/bin/x86_64-w64-mingw32-g++-posix",
               .banner = "x86_64-w64-mingw32-g++-posix (GCC) 13-posix" },
        Real { .compiler = "/opt/arm/bin/arm-none-linux-gnueabihf-g++",
               .banner = "arm-none-linux-gnueabihf-g++ (Arm GNU Toolchain 13.3.Rel1 (Build arm-13.24)) 13.3.1 20240614" },
        Real { .compiler = "/usr/bin/x86_64-unknown-linux-gnu-clang++", .banner = "clang version 18.1.8" },
    };
    for (auto const& [compiler, banner]: reals)
    {
        auto const label = ToolchainLabel(compiler, banner);
        INFO(label);
        CHECK_FALSE(label.empty());
        CHECK(label.size() <= Pace::CompileCacheWire::MaxToolchainLabelBytes);
        CHECK(Pace::IsValidUtf8(label));
    }
}

// --- the banner is asked for in English (issue #200) -------------------------

namespace
{
/// A `cl` whose banner is in whatever language it was ASKED in.
///
/// The fake's answer depends on the environment it receives, which is the whole
/// point: a fake that always returns English would pass whether or not the probe
/// threads `VSLANG` through to the spawn, and a fake that always returns German
/// would fail whether or not it did. Only one whose answer MOVES can tell the two
/// apart, and this stands in for the machine an issue-#200 estate actually has --
/// one Visual Studio carrying a language pack.
///
/// It answers on the environment-carrying overload and on the bare one alike, so a
/// probe that quietly called the wrong entry point is not rescued by the fake
/// defaulting to English.
class LocalizedBannerRunner final: public IProcessRunner
{
  public:
    /// @param localized The banner this host prints when it is not asked otherwise.
    /// @param english   The banner it prints when asked for `VSLANG=1033`.
    LocalizedBannerRunner(std::string localized, std::string english):
        _localized { std::move(localized) },
        _english { std::move(english) }
    {
    }

    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        return RunCaptureCombined(argv, {});
    }

    CompileRun RunCaptureCombined(std::span<std::string const> argv,
                                  std::span<EnvironmentAssignment const> environment) override
    {
        (void) argv;
        _sawEnglishRequest = std::ranges::any_of(
            environment, [](EnvironmentAssignment const& a) { return a.name == "VSLANG" && a.value == "1033"; });
        return { .exitCode = 0, .out = (_sawEnglishRequest ? _english : _localized) + "\r\n", .err = {} };
    }

    CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        (void) argv;
        return { .exitCode = 0, .out = {}, .err = {} };
    }

    /// Whether the last spawn was asked for English.
    [[nodiscard]] bool SawEnglishRequest() const noexcept
    {
        return _sawEnglishRequest;
    }

  private:
    std::string _localized;
    std::string _english;
    bool _sawEnglishRequest { false };
};

/// The same toolset's banner, as two Visual Studio UI languages word it.
///
/// Only the version and target tokens are invariant, which is exactly why the fix
/// cannot be token extraction: there is no rule over "the version-looking word and
/// the last one" that survives a locale nobody here has read.
constexpr std::string_view EnglishBanner = "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36252 for x64";
constexpr std::string_view GermanBanner = "Microsoft (R) C/C++-Optimierungscompiler Version 19.51.36252 f\xC3\xBCr x64";
} // namespace

TEST_CASE("One toolset under two VS languages derives one banner", "[toolchain-probe][vslang]")
{
    // Issue #200's acceptance, at the seam where it can be exercised: two hosts, the
    // same toolset, different language packs. Neither answer was WRONG before -- each
    // machine was consistent with itself -- but they shared no cache entry and never
    // matched each other in the fleet, and both of those look exactly like a healthy
    // estate from outside.
    LocalizedBannerRunner german { std::string { GermanBanner }, std::string { EnglishBanner } };
    LocalizedBannerRunner english { std::string { EnglishBanner }, std::string { EnglishBanner } };

    auto const fromGermanHost = CompilerBanner(german, "cl.exe");
    auto const fromEnglishHost = CompilerBanner(english, "cl.exe");

    // The probe asked, rather than the fake having volunteered. Without this the
    // case would still pass against a runner handed no environment at all, because
    // the English host's two banners are the same string.
    CHECK(german.SawEnglishRequest());

    CHECK(fromGermanHost == fromEnglishHost);
    CHECK(fromGermanHost == EnglishBanner);
}

TEST_CASE("A localized banner is what the two hosts would otherwise have disagreed on", "[toolchain-probe][vslang]")
{
    // The control, and it is not decoration: it is what shows the fixture can
    // express the defect at all. If the German banner were somehow equal to the
    // English one, the case above would pass for a reason having nothing to do with
    // `VSLANG` -- two empty answers agreeing perfectly, one layer up.
    CHECK(GermanBanner != EnglishBanner);

    // And the fake really does move with what it is asked, which is the property the
    // case above leans on. Asked with no environment, this host answers in German.
    LocalizedBannerRunner german { std::string { GermanBanner }, std::string { EnglishBanner } };
    auto const unasked = german.RunCaptureCombined(std::array<std::string, 1> { "cl.exe" });

    CHECK_FALSE(german.SawEnglishRequest());
    CHECK(unasked.out.starts_with(GermanBanner));
}

// --- the merged identity probe (#1237) --------------------------------------

namespace
{
/// A driver whose two spellings answer DIFFERENTLY, and which records both.
///
/// The difference is the whole point. A fake answering the same bytes to
/// `--version` and to `-###` cannot tell a reader of one from a reader of the other,
/// so every case below would pass whichever stream the code under test consulted --
/// which is `.agent/rules/testing.md`'s "assert what DISTINGUISHES, not what both
/// sides produce", and it is exactly the shape #1237's acceptance warns about:
/// *"it round-trips" passes under the bug*.
class TwoSpellingRunner final: public IProcessRunner
{
  public:
    TwoSpellingRunner(std::string versionOut, std::string hashesErr, int hashesExit = 0):
        _versionOut { std::move(versionOut) },
        _hashesErr { std::move(hashesErr) },
        _hashesExit { hashesExit }
    {
    }

    /// How `--version` is asked: combined capture, answer on stdout.
    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        Record(argv);
        ++_versionCalls;
        return { .exitCode = 0, .out = _versionOut, .err = {} };
    }

    /// How the target probe is asked: split capture, answer on stderr.
    CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        Record(argv);
        ++_hashesCalls;
        return { .exitCode = _hashesExit, .out = {}, .err = _hashesErr };
    }

    [[nodiscard]] int VersionCalls() const noexcept
    {
        return _versionCalls;
    }

    [[nodiscard]] int HashesCalls() const noexcept
    {
        return _hashesCalls;
    }

    /// Every spawn, in order, for a case that asserts a COUNT and wants to say which.
    [[nodiscard]] std::vector<std::vector<std::string>> const& Spawns() const noexcept
    {
        return _spawns;
    }

  private:
    void Record(std::span<std::string const> argv)
    {
        _spawns.emplace_back(argv.begin(), argv.end());
    }

    std::string _versionOut;
    std::string _hashesErr;
    int _hashesExit { 0 };
    int _versionCalls { 0 };
    int _hashesCalls { 0 };
    std::vector<std::vector<std::string>> _spawns;
};

/// A clang target-probe output whose FIRST LINE is a banner and which also carries a
/// frontend line, so one capture can be asked for both facts.
constexpr std::string_view MergedDriverOutput =
    "Ubuntu clang version 20.1.2 (0ubuntu1~24.04.3)\n"
    "Target: x86_64-pc-linux-gnu\n"
    "Thread model: posix\n"
    "InstalledDir: /usr/lib/llvm-20/bin\n"
    " \"/usr/lib/llvm-20/bin/clang\" \"-cc1\" \"-triple\" \"x86_64-pc-linux-gnu\" \"-emit-obj\" \"-x\" \"c++\" "
    "\"/dev/null\"\n";

/// What the SAME driver prints for `--version` here, deliberately DIFFERENT in its
/// first line so a case can tell which stream was read.
constexpr std::string_view VersionOnlyOutput = "Ubuntu clang version 77.7.7 (A DIFFERENT FIRST LINE)\n"
                                               "Target: x86_64-pc-linux-gnu\n";

/// The first line of each, named so a case asserts against one spelling of them.
constexpr std::string_view MergedFirstLine = "Ubuntu clang version 20.1.2 (0ubuntu1~24.04.3)";
constexpr std::string_view VersionFirstLine = "Ubuntu clang version 77.7.7 (A DIFFERENT FIRST LINE)";
} // namespace

TEST_CASE("The node's banner and the launcher's identity are the same answer", "[toolchain-probe][identity]")
{
    // #1237's acceptance, and the one assertion here that is NOT satisfied by the two
    // ends agreeing on a healthy machine. `CompilerBanner` is what the compile node
    // calls (`NodeToolchains.cpp`); `ProbeDriverIdentity` is what the launcher's
    // `main.cpp` calls. The value reaches `ComputeKey`, `ComputeManifestKey` and
    // `ComputeToolchainFingerprint`, so if the two ends ever read different streams
    // every client silently stops matching every worker, with no counter moving
    // (#226).
    //
    // The runner answers the two spellings DIFFERENTLY, which is what makes this a
    // test rather than a tautology: were `CompilerBanner` to go on reading
    // `--version` while the launcher reads the merged probe, these two strings would
    // differ, and this case is the only thing in the tree that would notice.
    TwoSpellingRunner runner { std::string { VersionOnlyOutput }, std::string { MergedDriverOutput } };

    auto const fromNode = CompilerBanner(runner, "clang++");
    auto const fromLauncher = ProbeDriverIdentity(runner, "clang++").banner;

    CHECK(fromNode == fromLauncher);

    // And WHICH answer they agree on, because agreeing on the wrong one is also a way
    // to pass the line above.
    CHECK(fromLauncher == MergedFirstLine);

    // The control on the fixture: the two spellings really are different, so the
    // agreement above is a fact about the code rather than about the fake.
    CHECK(MergedFirstLine != VersionFirstLine);
}

TEST_CASE("A clang driver yields the banner and the triple from ONE spawn", "[toolchain-probe][identity]")
{
    // The whole point of #1237: the launcher is one process per translation unit, so
    // a second spawn here is a second spawn per unit of the entire build.
    TwoSpellingRunner runner { std::string { VersionOnlyOutput }, std::string { MergedDriverOutput } };

    auto const identity = ProbeDriverIdentity(runner, "clang++");

    CHECK(identity.banner == MergedFirstLine);
    REQUIRE_FALSE(identity.driverOutput.empty());

    // ONE. Two is the defect, and the count is broken out per stream so a failure
    // says WHICH probe came back rather than only that the total moved.
    CHECK(runner.Spawns().size() == 1);
    CHECK(runner.HashesCalls() == 1);
    CHECK(runner.VersionCalls() == 0);

    // And the triple falls out of the SAME captured bytes with no further spawn,
    // which is what the call site in `main.cpp` relies on.
    auto const triple = TargetTripleFromDriverOutput(DriverOf(Flavor::Clang), identity.driverOutput);
    CHECK(triple == "x86_64-pc-linux-gnu");
    CHECK(runner.Spawns().size() == 1);
}

TEST_CASE("A GCC driver keeps both spawns, and says so by yielding no driver output", "[toolchain-probe][identity]")
{
    // GCC's own target probe leads with `Using built-in specs.` rather than a banner,
    // so the merge cannot cover it. The signal to the caller is an EMPTY
    // `driverOutput`, never a wrong banner: `main.cpp` reads that emptiness as "go
    // and discover the triple separately".
    TwoSpellingRunner runner { "g++ (Ubuntu 14.2.0-4ubuntu2~24.04.1) 14.2.0\n", "Using built-in specs.\n" };

    auto const identity = ProbeDriverIdentity(runner, "g++");

    CHECK(identity.banner == "g++ (Ubuntu 14.2.0-4ubuntu2~24.04.1) 14.2.0");
    CHECK(identity.driverOutput.empty());
    CHECK(runner.VersionCalls() == 1);
    CHECK(runner.HashesCalls() == 0);
}

TEST_CASE("cc and c++ keep both spawns, because the stem decides before a banner can", "[toolchain-probe][identity]")
{
    // The carve-out, asserted rather than only written down. `ProbeDriverIdentity`
    // dispatches on the PROVISIONAL flavour taken from the file stem, and `cc`/`c++`
    // classify as `Gcc` there -- on macOS they are Apple clang, and
    // `ClassifyCompilerFromBanner` corrects that afterwards, for the key, by which
    // time this probe has already chosen its path.
    //
    // A reader who knows `cc` is clang on macOS will read the two-spawn behaviour as
    // an oversight. This case is where that reader finds out it is a decision.
    for (auto const* policyName: { "cc", "c++" })
    {
        TwoSpellingRunner runner { std::string { VersionOnlyOutput }, std::string { MergedDriverOutput } };

        auto const identity = ProbeDriverIdentity(runner, policyName);

        INFO("driver: " << policyName);
        CHECK(identity.driverOutput.empty());
        CHECK(runner.VersionCalls() == 1);
        CHECK(runner.HashesCalls() == 0);
        // The `--version` first line, which is what this driver's row asks for.
        CHECK(identity.banner == VersionFirstLine);
    }
}

TEST_CASE("A clang driver that refuses the merged probe falls back to --version", "[toolchain-probe][identity]")
{
    // The zero-exit premise, and it is load-bearing: the banner is the compiler's
    // IDENTITY, so a non-zero probe must not yield whatever bytes it happened to
    // print. It falls through to `--version` -- and to `--version` rather than to the
    // basename, because a driver that would not answer the probe has said nothing
    // about the question this function is for.
    TwoSpellingRunner runner { std::string { VersionOnlyOutput }, "clang: error: unknown argument\n", 1 };

    auto const identity = ProbeDriverIdentity(runner, "clang++");

    CHECK(identity.banner == VersionFirstLine);
    // EMPTY, so the caller still discovers the triple by its own route. A non-empty
    // value here would hand `TargetTripleFromDriverOutput` an error message to parse.
    CHECK(identity.driverOutput.empty());
    CHECK(runner.HashesCalls() == 1);
    CHECK(runner.VersionCalls() == 1);
}

TEST_CASE("A clang driver whose merged probe says nothing falls back too", "[toolchain-probe][identity]")
{
    // Exit 0 and an empty stream. Distinct from the case above because the guard is a
    // CONJUNCTION, and a guard testing only the status would accept an empty banner --
    // and an empty banner IS an identity, so it would key every object under it.
    TwoSpellingRunner runner { std::string { VersionOnlyOutput }, "" };

    auto const identity = ProbeDriverIdentity(runner, "clang++");

    CHECK(identity.banner == VersionFirstLine);
    CHECK(identity.driverOutput.empty());
}

TEST_CASE("A Windows child's CRLF first line is stripped once", "[toolchain-probe][identity]")
{
    // Exactly one carriage return, and the case exists because the banner is HASHED:
    // a stray one is a different cache key, not a cosmetic difference. A line that
    // legitimately ended in two would keep one, which is why this asserts the
    // resulting string rather than "no trailing whitespace".
    TwoSpellingRunner runner { std::string { VersionOnlyOutput },
                               "clang version 22.1.3\r\nTarget: x86_64-pc-windows-msvc\r\n" };

    auto const identity = ProbeDriverIdentity(runner, "clang-cl");

    CHECK(identity.banner == "clang version 22.1.3");
}

// --- which tree a fingerprint folds (#1656) -------------------------------------

namespace
{
/// A Visual Studio toolset and a Windows SDK written to DISK under @p machine, and
/// described to @p host at the same paths.
///
/// On disk because `ProbeToolchainFiles` walks the real filesystem: a fingerprint
/// that still folded these trees would digest every byte written here, and that is
/// what lets the cases below go red when the selection is neutered rather than pass
/// over a tree nobody could have read.
///
/// @param machine Where the install lives.
/// @param host The scripted machine to describe it to.
/// @param stlUpdate What the toolset's `yvals_core.h` says.
/// @param sdkHeader What the SDK's `windows.h` says.
/// @return The `cl.exe` the toolset holds.
[[nodiscard]] std::string WriteMsvcInstall(Pace::Testing::ScratchDirectory const& machine,
                                           ScriptedToolchainHost& host,
                                           std::string_view stlUpdate,
                                           std::string_view sdkHeader)
{
    constexpr std::string_view toolset = "vs/VC/Tools/MSVC/14.51.36231";
    constexpr std::string_view kit = "kits/Include/10.0.26100.0";
    auto const at = [&](std::string const& relative) {
        return (machine / relative).generic_string();
    };

    machine.Write(std::string { toolset } + "/include/yvals_core.h", stlUpdate);
    machine.Write(std::string { toolset } + "/atlmfc/include/atlbase.h", "#pragma once\n");
    machine.Write(std::string { kit } + "/um/windows.h", sdkHeader);
    machine.Write(std::string { kit } + "/ucrt/stdio.h", "#pragma once\n");

    auto const compiler = at(std::string { toolset } + "/bin/Hostx64/x64/cl.exe");
    host.AddExecutable(compiler);
    host.AddDirectory(at(std::string { toolset } + "/include"));
    host.AddDirectory(at(std::string { toolset } + "/atlmfc/include"));
    host.AddRegistryValue(RegistryHive::LocalMachine,
                          R"(SOFTWARE\Microsoft\Windows Kits\Installed Roots)",
                          "KitsRoot10",
                          at("kits") + "/",
                          RegistryView::ThirtyTwoBit);
    host.AddDirectory(at(std::string { kit } + "/um"));
    host.AddDirectory(at(std::string { kit } + "/ucrt"));
    return compiler;
}

/// The banner of the toolset `WriteMsvcInstall` lays out.
constexpr std::string_view Cl1451Banner = "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36231 for x64";

/// `cl`'s fingerprint over a machine, every step of the production path.
///
/// Refreshed rather than read from the cache, so two "machines" in one process can
/// never see each other's entry -- each case asserts what a COMPUTATION answers.
///
/// @param host The scripted machine.
/// @param compiler Its `cl.exe`.
/// @param banner What `cl` says it is.
/// @return The identity, and how many processes computing it spawned.
[[nodiscard]] std::pair<ToolchainIdentity, int> ClIdentity(ScriptedToolchainHost& host,
                                                           std::string const& compiler,
                                                           std::string_view banner)
{
    ScriptedRunner runner { CompileRun { .exitCode = 0, .out = {}, .err = {} } };
    auto identity = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Cl), /*forceRefresh=*/true);
    return { std::move(identity), runner.Calls() };
}

/// The include trees a GNU-grammar clang lists under `-E -v`, written to disk.
struct ClangMachine
{
    std::string compiler;           ///< The driver's path.
    std::string resourceDir;        ///< What `-print-resource-dir` prints.
    std::vector<std::string> roots; ///< The `-v` search list, resource include first.
};

/// What a GNU-grammar clang prints under `-E -v`: a `-cc1` line naming @p triple, the
/// `Target:` header naming @p header, and @p roots as the search list.
///
/// Shaped like the real capture from VS 18's clang++ 22.1.3, down to the quoted
/// driver path on the frontend line -- which is the line the triple is read from.
///
/// @param triple The `-cc1` triple.
/// @param header The `Target:` header's value.
/// @param roots The search list.
/// @param frontendExtra Further `-cc1` arguments, each with a leading space.
/// @return The stderr text.
[[nodiscard]] std::string ClangVerbose(std::string_view triple,
                                       std::string_view header,
                                       std::span<std::string const> roots,
                                       std::string_view frontendExtra = {})
{
    auto text = std::format("clang version 22.1.3\nTarget: {}\nThread model: posix\n"
                            " \"C:\\\\LLVM\\\\bin\\\\clang++.exe\" -cc1 -triple {} -E{} -x c++ NUL\n"
                            "#include \"...\" search starts here:\n#include <...> search starts here:\n",
                            header,
                            triple,
                            frontendExtra);
    for (auto const& root: roots)
        text += " " + root + "\n";
    return text + "End of search list.\n";
}

/// Answers the two probes a GNU-grammar clang is asked for its fingerprint.
///
/// Keyed on the ARGV rather than on the order of spawns, so a case cannot pass by a
/// probe being skipped and the next answer landing on the wrong question.
class ClangProbeRunner final: public IProcessRunner
{
  public:
    ClangProbeRunner(std::string verbose, std::string resourceDir):
        _verbose { std::move(verbose) },
        _resourceDir { std::move(resourceDir) }
    {
    }

    CompileRun RunCaptureCombined(std::span<std::string const> argv) override
    {
        return RunCaptureSplit(argv);
    }

    CompileRun RunCaptureSplit(std::span<std::string const> argv) override
    {
        if (!std::ranges::contains(argv, std::string { "-print-resource-dir" }))
            return CompileRun { .exitCode = 0, .out = {}, .err = _verbose };
        ++_resourceProbes;
        if (_refuseResourceProbe)
            return CompileRun { .exitCode = NotSpawned, .out = {}, .err = {} };
        return CompileRun { .exitCode = 0, .out = _resourceDir + "\n", .err = {} };
    }

    /// Make the resource-directory probe fail to spawn from now on.
    void RefuseResourceProbe() noexcept
    {
        _refuseResourceProbe = true;
    }

    /// @return How many times `-print-resource-dir` was asked.
    [[nodiscard]] int ResourceProbes() const noexcept
    {
        return _resourceProbes;
    }

  private:
    std::string _verbose;
    std::string _resourceDir;
    int _resourceProbes { 0 };
    bool _refuseResourceProbe { false };
};

/// Write a clang install's resource tree, and one more search root, under @p machine.
///
/// @param machine Where it lives.
/// @param host The scripted machine.
/// @param resourceHeader What the resource tree's `stddef.h` says.
/// @param otherRoot The other search root, relative to @p machine.
/// @param otherContent What that root's `vector` says.
/// @return The driver, its resource directory and the search list.
[[nodiscard]] ClangMachine WriteClangInstall(Pace::Testing::ScratchDirectory const& machine,
                                             ScriptedToolchainHost& host,
                                             std::string_view resourceHeader,
                                             std::string_view otherRoot,
                                             std::string_view otherContent)
{
    machine.Write("llvm/lib/clang/22/include/stddef.h", resourceHeader);
    machine.Write(std::string { otherRoot } + "/vector", otherContent);
    auto const compiler = (machine / "llvm/bin/clang++.exe").generic_string();
    host.AddExecutable(compiler);
    host.AddDirectory((machine / "llvm/lib/clang/22/include").generic_string());
    return ClangMachine { .compiler = compiler,
                          .resourceDir = (machine / "llvm/lib/clang/22").generic_string(),
                          .roots = { (machine / "llvm/lib/clang/22/include").generic_string(),
                                     (machine / otherRoot).generic_string() } };
}

/// The MSVC-targeting triple as VS 18's clang++ spells it on the `-cc1` line.
constexpr std::string_view MsvcTriple = "x86_64-pc-windows-msvc19.51.36231";

/// The same target as the `Target:` header spells it, unversioned.
constexpr std::string_view MsvcTargetHeader = "x86_64-pc-windows-msvc";

/// A Linux triple, spelled alike on the `-cc1` line and in the header.
constexpr std::string_view LinuxTriple = "x86_64-pc-linux-gnu";

/// The banner every clang below prints.
constexpr std::string_view Clang22Banner = "clang version 22.1.3";

/// A GNU-grammar clang's fingerprint over one machine, refreshed.
///
/// @param runner Answers its probes.
/// @param host The scripted machine.
/// @param clang The install.
/// @return The identity.
[[nodiscard]] ToolchainIdentity ClangIdentity(ClangProbeRunner& runner,
                                              ScriptedToolchainHost& host,
                                              ClangMachine const& clang)
{
    return CachedFingerprintSerially(
        runner, host, clang.compiler, Clang22Banner, DriverOf(Flavor::Clang), /*forceRefresh=*/true);
}
} // namespace

TEST_CASE("A triple names the MSVC environment or does not", "[toolchain-probe][fingerprint-tree]")
{
    REQUIRE(TargetsMsvc("x86_64-pc-windows-msvc"));
    CHECK(TargetsMsvc("x86_64-pc-windows-msvc19.51.36231"));
    CHECK(TargetsMsvc("aarch64-pc-windows-msvc19.44.35207"));

    // Windows, but reading headers of their own: MinGW and Cygwin ship them.
    REQUIRE_FALSE(TargetsMsvc("x86_64-w64-windows-gnu"));
    CHECK_FALSE(TargetsMsvc("x86_64-pc-windows-cygnus"));
    CHECK_FALSE(TargetsMsvc("x86_64-pc-linux-gnu"));
    CHECK_FALSE(TargetsMsvc(""));
}

TEST_CASE("An installed Visual Studio language pack does not split cl", "[toolchain-probe][fingerprint-tree]")
{
    // Issue #1656, as measured on the office fleet: one VS 18 toolset, one SDK, and two
    // fingerprints, because the German language pack drops 32 IntelliSense XML files
    // into `VC\Tools\MSVC\<version>\include\de-DE`. The banner already names the toolset
    // and its target; the trees are the toolset `cl` lives in and an SDK it borrows,
    // and a worker opens neither for a preprocessed compile.
    Pace::Testing::ScratchDirectory english { "pace-tcp-langpack-en" };
    Pace::Testing::ScratchDirectory german { "pace-tcp-langpack-de" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-langpack-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost englishHost;
    ScriptedToolchainHost germanHost;
    auto const englishCl = WriteMsvcInstall(english, englishHost, "#define _MSVC_STL_UPDATE 202506L\n", "// sdk\n");
    auto const germanCl = WriteMsvcInstall(german, germanHost, "#define _MSVC_STL_UPDATE 202506L\n", "// sdk\n");
    german.Write("vs/VC/Tools/MSVC/14.51.36231/include/de-DE/array.xml", "<doc>Ein Feld fester Groesse.</doc>");

    // Discovery still finds the trees -- they feed the stamp and the node's evidence --
    // so the agreement below is the SELECTION's doing, not an empty layout's.
    REQUIRE_FALSE(MsvcToolsetIncludeRoots(germanHost, germanCl).empty());
    REQUIRE_FALSE(WindowsKitIncludeRoots(germanHost).empty());

    auto const [a, aSpawns] = ClIdentity(englishHost, englishCl, Cl1451Banner);
    auto const [b, bSpawns] = ClIdentity(germanHost, germanCl, Cl1451Banner);
    REQUIRE(a.Usable());
    REQUIRE(b.Usable());
    REQUIRE(a.fingerprint == b.fingerprint);

    // `cl` is asked nothing for its fingerprint: the layout is read, and the tree the
    // row selects is empty by construction.
    CHECK(aSpawns == 0);
    CHECK(bSpawns == 0);
}

TEST_CASE("cl is identified without its toolset's and SDK's header contents", "[toolchain-probe][fingerprint-tree]")
{
    // Every header differing, and the banner the same: one toolchain to the fleet. A
    // patched STL header under one banner is not a case a worker can get wrong,
    // because it compiles the text the CLIENT preprocessed against the client's own
    // headers.
    Pace::Testing::ScratchDirectory one { "pace-tcp-cl-content-1" };
    Pace::Testing::ScratchDirectory two { "pace-tcp-cl-content-2" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-cl-content-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost oneHost;
    ScriptedToolchainHost twoHost;
    auto const oneCl = WriteMsvcInstall(one, oneHost, "#define _MSVC_STL_UPDATE 202506L\n", "// kit A\n");
    auto const twoCl = WriteMsvcInstall(two, twoHost, "#define _MSVC_STL_UPDATE 202508L\n", "// kit B\n");

    auto const [a, aSpawns] = ClIdentity(oneHost, oneCl, Cl1451Banner);
    auto const [b, bSpawns] = ClIdentity(twoHost, twoCl, Cl1451Banner);
    REQUIRE(a.fingerprint == b.fingerprint);

    // The trees are still what discovery reports and what the evidence records, so a
    // node keeps noticing an SDK being installed beside the toolset -- unchanged by
    // #1656, which moved only what the DIGEST folds.
    ScriptedRunner reference { CompileRun { .exitCode = 0, .out = {}, .err = {} } };
    auto const discovered = DiscoverIncludePaths(reference, twoHost, twoCl, DriverOf(Flavor::Cl)).roots;
    REQUIRE(discovered.size() == 4);
    REQUIRE(b.evidence.has_value());
    CHECK(Pace::Testing::Unwrap(b.evidence).roots == discovered);
}

TEST_CASE("Two cl toolsets are told apart by their banners", "[toolchain-probe][fingerprint-tree]")
{
    // The direction the fix must not break. The trees used to be what separated two
    // toolsets; since #195 the banner names the version AND the target, and with the
    // trees gone (#1656) it is the whole of what separates them -- so it has to.
    Pace::Testing::ScratchDirectory machine { "pace-tcp-cl-banners" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-cl-banners-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost host;
    auto const cl = WriteMsvcInstall(machine, host, "#define _MSVC_STL_UPDATE 202506L\n", "// sdk\n");

    auto const x64 = ClIdentity(host, cl, Cl1451Banner).first.fingerprint;
    auto const older =
        ClIdentity(host, cl, "Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35229 for x64").first.fingerprint;
    auto const x86 =
        ClIdentity(host, cl, "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36231 for x86").first.fingerprint;

    REQUIRE(x64 != older);
    CHECK(x64 != x86);
    CHECK(older != x86);

    // And the same banner agrees with itself, or the three checks above would pass on
    // a digest that separated everything.
    CHECK(x64 == ClIdentity(host, cl, Cl1451Banner).first.fingerprint);
}

TEST_CASE("A cl that cannot be asked its version is no identity, whatever its layout", "[toolchain-probe][fingerprint-tree]")
{
    // The #195 failure that #1656 would re-open unless this holds: with no tree
    // folded, a `cl` whose banner fell back to its name digests the string `cl` and its
    // grammar, which is the identity of every MSVC ever installed. A located layout
    // used to rescue it, because the tree it folded was evidence; nothing is folded
    // now.
    Pace::Testing::ScratchDirectory machine { "pace-tcp-cl-noevidence" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-cl-noevidence-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost host;
    auto const cl = WriteMsvcInstall(machine, host, "#define _MSVC_STL_UPDATE 202506L\n", "// sdk\n");
    REQUIRE_FALSE(MsvcToolsetIncludeRoots(host, cl).empty());

    auto const identity = ClIdentity(host, cl, NormalizedCompilerName(cl)).first;
    REQUIRE(identity.defect == IdentityDefect::NoEvidence);

    // A real banner over the same layout is the control.
    CHECK(ClIdentity(host, cl, Cl1451Banner).first.Usable());
}

TEST_CASE("A clang targeting MSVC is identified by its own tree, not the MSVC it borrows",
          "[toolchain-probe][fingerprint-tree]")
{
    // The `clang++` half of #1656: on Windows its `-v` search list is its resource
    // directory plus the VC toolset and the SDK, so it split the fleet exactly as `cl`
    // did. `clang-cl` never did, because `ClangResourceLayout` folds only the resource
    // tree; a GNU-grammar clang targeting MSVC now folds the same and nothing else.
    Pace::Testing::ScratchDirectory one { "pace-tcp-clang-msvc-1" };
    Pace::Testing::ScratchDirectory two { "pace-tcp-clang-msvc-2" };
    Pace::Testing::ScratchDirectory three { "pace-tcp-clang-msvc-3" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-clang-msvc-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost oneHost;
    ScriptedToolchainHost twoHost;
    auto const a = WriteClangInstall(one, oneHost, "// clang 22\n", "msvc/include", "// STL A\n");
    auto const b = WriteClangInstall(two, twoHost, "// clang 22\n", "msvc/include", "// STL B\n");
    two.Write("msvc/include/de-DE/vector.xml", "<doc/>");

    ClangProbeRunner oneRunner { ClangVerbose(MsvcTriple, MsvcTargetHeader, a.roots), a.resourceDir };
    ClangProbeRunner twoRunner { ClangVerbose(MsvcTriple, MsvcTargetHeader, b.roots), b.resourceDir };

    auto const first = ClangIdentity(oneRunner, oneHost, a);
    auto const second = ClangIdentity(twoRunner, twoHost, b);
    REQUIRE(first.Usable());
    REQUIRE(second.Usable());
    REQUIRE(first.fingerprint == second.fingerprint);

    // Asked for its resource directory once, on the walk -- the `-v` output already
    // named the target, so that cost no spawn.
    CHECK(oneRunner.ResourceProbes() == 1);

    // And the resource tree IS folded, so the fingerprint is not banner-only: a
    // different clang build under one version line still separates. Without this the
    // agreement above would also pass on a selection that folded nothing.
    ScriptedToolchainHost threeHost;
    auto const c = WriteClangInstall(three, threeHost, "// clang 22, patched\n", "msvc/include", "// STL A\n");
    ClangProbeRunner threeRunner { ClangVerbose(MsvcTriple, MsvcTargetHeader, c.roots), c.resourceDir };
    CHECK(ClangIdentity(threeRunner, threeHost, c).fingerprint != first.fingerprint);

    // The search list is still the evidence, borrowed roots included: only the digest
    // narrowed.
    REQUIRE(second.evidence.has_value());
    CHECK(Pace::Testing::Unwrap(second.evidence).roots == b.roots);
}

TEST_CASE("A clang targeting anything else still folds every tree it searches", "[toolchain-probe][fingerprint-tree]")
{
    // The narrowness of #1656. On Linux the `-v` list is libstdc++, which the driver
    // reads and which two machines can differ in under one `--version` -- the case the
    // include-tree fingerprint exists for. It stays folded.
    Pace::Testing::ScratchDirectory one { "pace-tcp-clang-linux-1" };
    Pace::Testing::ScratchDirectory two { "pace-tcp-clang-linux-2" };
    Pace::Testing::ScratchDirectory three { "pace-tcp-clang-linux-3" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-clang-linux-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost oneHost;
    ScriptedToolchainHost twoHost;
    ScriptedToolchainHost threeHost;
    auto const a = WriteClangInstall(one, oneHost, "// clang 22\n", "gcc/include/c++/14", "// libstdc++ A\n");
    auto const b = WriteClangInstall(two, twoHost, "// clang 22\n", "gcc/include/c++/14", "// libstdc++ B\n");
    auto const c = WriteClangInstall(three, threeHost, "// clang 22\n", "gcc/include/c++/14", "// libstdc++ A\n");

    ClangProbeRunner oneRunner { ClangVerbose(LinuxTriple, LinuxTriple, a.roots), a.resourceDir };
    ClangProbeRunner twoRunner { ClangVerbose(LinuxTriple, LinuxTriple, b.roots), b.resourceDir };
    ClangProbeRunner threeRunner { ClangVerbose(LinuxTriple, LinuxTriple, c.roots), c.resourceDir };

    auto const first = ClangIdentity(oneRunner, oneHost, a);
    REQUIRE(first.fingerprint != ClangIdentity(twoRunner, twoHost, b).fingerprint);

    // And identical libstdc++ agrees -- the control that the split above is the
    // CONTENT's doing.
    CHECK(first.fingerprint == ClangIdentity(threeRunner, threeHost, c).fingerprint);

    // Not targeting MSVC, it is never asked for a resource directory.
    CHECK(oneRunner.ResourceProbes() == 0);
}

namespace
{
/// What one Linux machine's GNU-driver include trees say, file by file.
struct LinuxTrees
{
    std::string_view libstdcxx { "// libstdc++ 16\n" }; ///< `c++/16/vector`, a root of its own.
    std::string_view resource { "// clang 22\n" };      ///< The compiler's `stddef.h`.
    std::string_view usrInclude { "// glibc\n" };       ///< `/usr/include/stdio.h`.
    std::string_view usrLocal { "// refs\n" };          ///< `/usr/local/include/gsl.h`.
    std::string_view sysroot { "// sysroot libc\n" };   ///< A sysroot's `usr/include/stdio.h`.
    bool extraDevelPackage { false };                   ///< One more header under `/usr/include`.
};

/// What a Debian machine adds: headers under `/usr/include/<multiarch>`.
struct DebianTrees
{
    std::string_view multiarch { "// glibc bits\n" };      ///< `<multiarch>/bits/types.h`, `libc6-dev`'s.
    std::string_view multiarchLibstdcxx { "// config\n" }; ///< `<multiarch>/c++/16/c++config.h`, a root of its own.
    bool extraDevPackage { false };                        ///< One more header under `<multiarch>`.
    std::string_view frontend {
        " -internal-isystem /usr/include/c++/16 -internal-externc-isystem /usr/include/x86_64-linux-gnu"
        " -internal-externc-isystem /include -internal-externc-isystem /usr/include"
    }; ///< The include options on the `-cc1` line.
};

/// A Linux clang whose `-v` list is libstdc++, its resource directory, the machine's
/// `/usr/local/include` and `/usr/include`, and a sysroot's `usr/include` -- the last
/// one a root nothing classifies.
///
/// The machine's two directories are written under the scratch tree and the scripted
/// host LINKS `/usr/include` and `/usr/local/include` to them, which is how a real
/// machine's are recognised too: by what they resolve to.
///
/// libstdc++ sits where production puts it, NESTED under the machine's `/usr/include`
/// (`usr/include/c++/16`), and resolves: a classifier that dropped every root UNDER a
/// system directory, rather than the directory itself, would drop it here as it would on
/// every real Linux host, and the separation case below would go red.
/// @param machine Where it lives.
/// @param host The scripted machine.
/// @param trees What each tree says.
/// @return The install.
[[nodiscard]] ClangMachine WriteLinuxClang(Pace::Testing::ScratchDirectory const& machine,
                                           ScriptedToolchainHost& host,
                                           LinuxTrees const& trees)
{
    auto clang = WriteClangInstall(machine, host, trees.resource, "usr/include/c++/16", trees.libstdcxx);
    host.AddDirectory((machine / "usr/include/c++/16").generic_string());
    auto const addRoot = [&](std::string_view relative, std::string_view file, std::string_view content) {
        machine.Write(std::string { relative } + "/" + std::string { file }, content);
        auto const root = (machine / std::string { relative }).generic_string();
        host.AddDirectory(root);
        clang.roots.push_back(root);
        return root;
    };
    host.AddDirectoryLink("/usr/local/include", addRoot("usr/local/include", "gsl.h", trees.usrLocal));
    host.AddDirectoryLink("/usr/include", addRoot("usr/include", "stdio.h", trees.usrInclude));
    addRoot("sysroot/usr/include", "stdio.h", trees.sysroot);
    if (trees.extraDevelPackage)
        machine.Write("usr/include/openssl/ssl.h", "// openssl-devel\n");
    return clang;
}

/// A Linux clang's fingerprint under @p flavor's row, refreshed.
/// @param machine Where it lives.
/// @param trees What each tree says.
/// @param flavor Which driver row identifies it.
/// @return The identity.
[[nodiscard]] ToolchainIdentity LinuxClangIdentity(Pace::Testing::ScratchDirectory const& machine,
                                                   LinuxTrees const& trees,
                                                   Flavor flavor = Flavor::Clang)
{
    ScriptedToolchainHost host;
    auto const clang = WriteLinuxClang(machine, host, trees);
    ClangProbeRunner runner { ClangVerbose(LinuxTriple, LinuxTriple, clang.roots), clang.resourceDir };
    return CachedFingerprintSerially(runner, host, clang.compiler, Clang22Banner, DriverOf(flavor), /*forceRefresh=*/true);
}

/// `LinuxClangIdentity` for a Debian machine, whose driver also lists `/usr/include/<multiarch>`
/// and libstdc++'s root beneath it.
/// @param machine Where it lives.
/// @param trees What each common tree says.
/// @param debian What the multiarch trees say, and what the driver states about them.
/// @param flavor Which driver row identifies it.
/// @return The identity.
[[nodiscard]] ToolchainIdentity DebianIdentity(Pace::Testing::ScratchDirectory const& machine,
                                               LinuxTrees const& trees,
                                               DebianTrees const& debian,
                                               Flavor flavor = Flavor::Clang)
{
    ScriptedToolchainHost host;
    auto clang = WriteLinuxClang(machine, host, trees);
    constexpr std::string_view relative = "usr/include/x86_64-linux-gnu";
    auto const multiarch = (machine / std::string { relative }).generic_string();
    machine.Write(std::string { relative } + "/bits/types.h", debian.multiarch);
    machine.Write(std::string { relative } + "/c++/16/c++config.h", debian.multiarchLibstdcxx);
    if (debian.extraDevPackage)
        machine.Write(std::string { relative } + "/openssl/ssl.h", "// libssl-dev\n");
    host.AddDirectory(multiarch).AddDirectory(multiarch + "/c++/16");
    host.AddDirectoryLink("/usr/include/x86_64-linux-gnu", multiarch);
    clang.roots.push_back(multiarch + "/c++/16");
    clang.roots.push_back(multiarch);

    ClangProbeRunner runner { ClangVerbose(LinuxTriple, LinuxTriple, clang.roots, debian.frontend), clang.resourceDir };
    return CachedFingerprintSerially(runner, host, clang.compiler, Clang22Banner, DriverOf(flavor), /*forceRefresh=*/true);
}
} // namespace

TEST_CASE("A GNU driver is identified without the machine's /usr/include and /usr/local/include",
          "[toolchain-probe][fingerprint-tree][system-include]")
{
    // Two Fedora machines with byte-identical compiler packages split on every toolchain:
    // one had 137 `-devel` packages and hand-installed headers in `/usr/local/include`,
    // the other 109 and a different hand install. Neither directory is the compiler's,
    // and a worker opens neither for a preprocessed compile, so they agree now.
    Pace::Testing::ScratchDirectory one { "pace-tcp-sysinc-1" };
    Pace::Testing::ScratchDirectory two { "pace-tcp-sysinc-2" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-sysinc-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    auto const a = LinuxClangIdentity(one, LinuxTrees {});
    auto const b = LinuxClangIdentity(
        two,
        LinuxTrees { .usrInclude = "// glibc, other -devel set\n", .usrLocal = "// glaze\n", .extraDevelPackage = true });
    REQUIRE(a.Usable());
    REQUIRE(b.Usable());
    CHECK(a.fingerprint == b.fingerprint);

    // The gcc row selects alike: one binary reaches both rows by its stem.
    Pace::Testing::ScratchDirectory three { "pace-tcp-sysinc-3" };
    Pace::Testing::ScratchDirectory four { "pace-tcp-sysinc-4" };
    CHECK(LinuxClangIdentity(three, LinuxTrees {}, Flavor::Gcc).fingerprint
          == LinuxClangIdentity(four, LinuxTrees { .usrInclude = "// other glibc\n" }, Flavor::Gcc).fingerprint);

    // Only the digest narrowed: the roots are still the evidence the stamp and the node's
    // re-survey watch, so installing a `-devel` package still restamps.
    REQUIRE(b.evidence.has_value());
    CHECK(Pace::Testing::Unwrap(b.evidence).roots.size() == 5);
    // And the record a node explains a fingerprint from names no file of those trees.
    REQUIRE(b.inputs.has_value());
    CHECK_FALSE(HasPath(Pace::Testing::Unwrap(b.inputs).files, "gsl.h"));
    CHECK(HasPath(Pace::Testing::Unwrap(b.inputs).files, "vector"));
}

TEST_CASE("The multiarch name is read from the driver's own frontend line", "[toolchain-probe][system-include]")
{
    // Captured on Ubuntu 24.04. gcc 13.3 names it outright.
    CHECK(ParseMultiarchName("Target: x86_64-linux-gnu\n"
                             " /usr/libexec/gcc/x86_64-linux-gnu/13/cc1plus -E -quiet -v -imultiarch x86_64-linux-gnu "
                             "-D_GNU_SOURCE /dev/null -mtune=generic -march=x86-64\n")
          == "x86_64-linux-gnu");
    // Under `-m32` it is not the target's spelling, which is why it is read and not derived.
    CHECK(ParseMultiarchName(" /usr/libexec/gcc/x86_64-linux-gnu/13/cc1 -E -imultiarch i386-linux-gnu -m32\n")
          == "i386-linux-gnu");

    // clang 18 refuses `-print-multiarch` and names the DIRECTORY, quoted, among others.
    CHECK(ParseMultiarchName("Target: x86_64-pc-linux-gnu\n"
                             " \"/usr/lib/llvm-18/bin/clang\" \"-cc1\" \"-triple\" \"x86_64-pc-linux-gnu\" "
                             "\"-internal-isystem\" \"/usr/include/c++/13\" \"-internal-externc-isystem\" \"/include\" "
                             "\"-internal-externc-isystem\" \"/usr/include/x86_64-linux-gnu\" "
                             "\"-internal-externc-isystem\" \"/usr/include\"\n")
          == "x86_64-linux-gnu");

    // Fedora states none, and `/usr/include` itself is not one.
    CHECK(ParseMultiarchName(" clang -cc1 -internal-externc-isystem /include -internal-externc-isystem /usr/include\n")
              .empty());
    CHECK(ParseMultiarchName(" /usr/libexec/gcc/x86_64-redhat-linux/16/cc1plus -E -quiet -v /dev/null\n").empty());
    // A sysroot's directory, a C++ directory, an option with no value and a path all state none.
    CHECK(ParseMultiarchName(" clang -cc1 -internal-externc-isystem /sysroot/usr/include/x86_64-linux-gnu\n").empty());
    CHECK(ParseMultiarchName(" clang -cc1 -internal-isystem /usr/include/x86_64-linux-gnu\n").empty());
    CHECK(ParseMultiarchName(" cc1 -E -imultiarch\n").empty());
    CHECK(ParseMultiarchName(" cc1 -E -imultiarch -D_GNU_SOURCE\n").empty());
    CHECK(ParseMultiarchName(" cc1 -E -imultiarch ../x86_64-linux-gnu\n").empty());
}

TEST_CASE("A Debian GNU driver is identified without the machine's multiarch directory",
          "[toolchain-probe][fingerprint-tree][system-include]")
{
    // #1783: identical compiler packages, different `-dev` sets.
    Pace::Testing::ScratchDirectory one { "pace-tcp-multiarch-1" };
    Pace::Testing::ScratchDirectory two { "pace-tcp-multiarch-2" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-multiarch-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    DebianTrees const otherDevSet { .multiarch = "// other libc6-dev\n", .extraDevPackage = true };
    auto const flavor = GENERATE(Flavor::Clang, Flavor::Gcc);
    auto const a = DebianIdentity(one, LinuxTrees {}, DebianTrees {}, flavor);
    auto const b = DebianIdentity(two, LinuxTrees {}, otherDevSet, flavor);
    REQUIRE(a.Usable());
    REQUIRE(b.Usable());
    CHECK(a.fingerprint == b.fingerprint);

    // libstdc++'s per-architecture half is NESTED under the dropped directory and is still
    // folded, and the stamp still watches every root.
    REQUIRE(b.inputs.has_value());
    CHECK(HasPath(Pace::Testing::Unwrap(b.inputs).files, "c++config.h"));
    CHECK_FALSE(HasPath(Pace::Testing::Unwrap(b.inputs).files, "ssl.h"));
    REQUIRE(b.evidence.has_value());
    CHECK(Pace::Testing::Unwrap(b.evidence).roots.size() == 7);
}

TEST_CASE("Dropping the multiarch directory drops neither half of libstdc++",
          "[toolchain-probe][fingerprint-tree][system-include]")
{
    Pace::Testing::ScratchDirectory base { "pace-tcp-multiarch-own-base" };
    Pace::Testing::ScratchDirectory generic { "pace-tcp-multiarch-own-generic" };
    Pace::Testing::ScratchDirectory config { "pace-tcp-multiarch-own-config" };
    Pace::Testing::ScratchDirectory unnamedOne { "pace-tcp-multiarch-own-unnamed-1" };
    Pace::Testing::ScratchDirectory unnamedTwo { "pace-tcp-multiarch-own-unnamed-2" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-multiarch-own-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    auto const reference = DebianIdentity(base, LinuxTrees {}, DebianTrees {}).fingerprint;
    CHECK(reference != DebianIdentity(generic, LinuxTrees { .libstdcxx = "// patched\n" }, DebianTrees {}).fingerprint);
    CHECK(reference
          != DebianIdentity(config, LinuxTrees {}, DebianTrees { .multiarchLibstdcxx = "// patched\n" }).fingerprint);

    // A driver that names no multiarch directory keeps it folded: nothing is dropped on a
    // guess from the path.
    CHECK(
        DebianIdentity(unnamedOne, LinuxTrees {}, DebianTrees { .frontend = {} }).fingerprint
        != DebianIdentity(unnamedTwo, LinuxTrees {}, DebianTrees { .multiarch = "// other\n", .frontend = {} }).fingerprint);
}

TEST_CASE("libstdc++ and the compiler's resource directory still separate two GNU toolchains",
          "[toolchain-probe][fingerprint-tree][system-include]")
{
    // The direction the drop must not break: the trees the compiler OWNS are its
    // identity beyond the banner, and two builds under one version line differ there.
    Pace::Testing::ScratchDirectory base { "pace-tcp-sysinc-own-base" };
    Pace::Testing::ScratchDirectory stdlib { "pace-tcp-sysinc-own-stdlib" };
    Pace::Testing::ScratchDirectory resource { "pace-tcp-sysinc-own-resource" };
    Pace::Testing::ScratchDirectory same { "pace-tcp-sysinc-own-same" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-sysinc-own-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    auto const reference = LinuxClangIdentity(base, LinuxTrees {}).fingerprint;
    CHECK(reference != LinuxClangIdentity(stdlib, LinuxTrees { .libstdcxx = "// libstdc++ 16, patched\n" }).fingerprint);
    CHECK(reference != LinuxClangIdentity(resource, LinuxTrees { .resource = "// clang 22, patched\n" }).fingerprint);
    // The control: identical trees agree, so the two splits are the CONTENT's doing.
    CHECK(reference == LinuxClangIdentity(same, LinuxTrees {}).fingerprint);
}

TEST_CASE("An include root that cannot be classified stays folded", "[toolchain-probe][fingerprint-tree][system-include]")
{
    // Err narrow. A sysroot's `usr/include` is spelled like the machine's but resolves
    // elsewhere, and a driver reads more of a sysroot than its headers, so it is not
    // recognised and still separates.
    Pace::Testing::ScratchDirectory one { "pace-tcp-sysinc-unknown-1" };
    Pace::Testing::ScratchDirectory two { "pace-tcp-sysinc-unknown-2" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-sysinc-unknown-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    CHECK(LinuxClangIdentity(one, LinuxTrees {}).fingerprint
          != LinuxClangIdentity(two, LinuxTrees { .sysroot = "// another sysroot libc\n" }).fingerprint);
}

TEST_CASE("A system include root is recognised by what it resolves to", "[toolchain-probe][system-include]")
{
    ScriptedToolchainHost host;
    host.AddDirectory("/scratch/usr/include").AddDirectoryLink("/usr/include", "/scratch/usr/include");
    host.AddDirectory("/scratch/sysroot/usr/include");
    host.AddDirectory("/scratch/usr/include/c++/16");

    // Any spelling resolving to the row's directory is the row.
    CHECK(IsSystemIncludeRoot(host, "/usr/include", {}));
    CHECK(IsSystemIncludeRoot(host, "/scratch/usr/include", {}));

    // libstdc++ resolves to a directory NESTED under the row's, and is not the row.
    CHECK_FALSE(IsSystemIncludeRoot(host, "/scratch/usr/include/c++/16", {}));

    // A sysroot's spelling is not, nor is a root that resolves to nothing -- and neither
    // is `/usr/local/include`, which this machine does not have: two unresolvable paths
    // must never compare equal.
    CHECK_FALSE(IsSystemIncludeRoot(host, "/scratch/sysroot/usr/include", {}));
    CHECK_FALSE(IsSystemIncludeRoot(host, "/usr/local/include", {}));
    CHECK_FALSE(IsSystemIncludeRoot(host, "/nowhere", {}));

    // Order and everything but the roots survive the filter.
    auto const kept = WithoutSystemIncludeRoots(
        host,
        IncludeSearchRoots { .roots = { "/scratch/usr/include/c++/16", "/usr/include", "/scratch/sysroot/usr/include" },
                             .targetTriple = std::string { LinuxTriple },
                             .answered = true });
    CHECK(kept.roots == std::vector<std::string> { "/scratch/usr/include/c++/16", "/scratch/sysroot/usr/include" });
    CHECK(kept.targetTriple == LinuxTriple);
    CHECK(kept.answered);

    // The named multiarch subdirectory is a row's too, and only that one: not when unnamed,
    // not another architecture's, and not what is nested under it.
    host.AddDirectory("/scratch/usr/include/x86_64-linux-gnu").AddDirectory("/scratch/usr/include/x86_64-linux-gnu/c++/16");
    host.AddDirectoryLink("/usr/include/x86_64-linux-gnu", "/scratch/usr/include/x86_64-linux-gnu");
    CHECK(IsSystemIncludeRoot(host, "/scratch/usr/include/x86_64-linux-gnu", "x86_64-linux-gnu"));
    CHECK_FALSE(IsSystemIncludeRoot(host, "/scratch/usr/include/x86_64-linux-gnu", {}));
    CHECK_FALSE(IsSystemIncludeRoot(host, "/scratch/usr/include/x86_64-linux-gnu", "i386-linux-gnu"));
    CHECK_FALSE(IsSystemIncludeRoot(host, "/scratch/usr/include/x86_64-linux-gnu/c++/16", "x86_64-linux-gnu"));

    // On a host where a leading `/` is drive-relative the rows name nothing this driver
    // meant, so nothing is recognised.
    host.WithDriveRelativeSlash();
    CHECK_FALSE(IsSystemIncludeRoot(host, "/usr/include", {}));
}

TEST_CASE("An MSVC-targeting clang whose resource probe cannot run is refused and not cached",
          "[toolchain-probe][fingerprint-tree]")
{
    // The #225 shape one layer down. The digest would cover no tree where every machine
    // that ran the probe covers the resource directory, so it is a different value that
    // looks like an identity -- named, never served, never written.
    Pace::Testing::ScratchDirectory machine { "pace-tcp-clang-unrun" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-clang-unrun-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost host;
    auto const clang = WriteClangInstall(machine, host, "// clang 22\n", "msvc/include", "// STL\n");
    machine.Write("llvm/bin/clang++.exe", "stand-in");
    ClangProbeRunner runner { ClangVerbose(MsvcTriple, MsvcTargetHeader, clang.roots), clang.resourceDir };
    runner.RefuseResourceProbe();

    auto const identity = CachedFingerprintSerially(runner, host, clang.compiler, Clang22Banner, DriverOf(Flavor::Clang));
    REQUIRE(identity.defect == IdentityDefect::UnrunProbe);
    CHECK_FALSE(identity.evidence.has_value());
    CHECK(runner.ResourceProbes() == 1);
    CHECK(StoredFingerprint(state).empty());
}

TEST_CASE("cl, clang-cl and an MSVC-targeting clang++ stay three toolchains",
          "[toolchain-probe][fingerprint-tree][driver-grammar]")
{
    // With the borrowed trees gone, `clang-cl` and an MSVC-targeting `clang++` from one
    // install fold the SAME resource tree under the SAME banner, so the grammar is all
    // that separates them -- and a worker running the wrong one reads `/std:c++20` as a
    // file (#226). `cl` is held to the same banner here too, which no real `cl` prints,
    // so that nothing but the row can separate it.
    Pace::Testing::ScratchDirectory machine { "pace-tcp-three-drivers" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-three-drivers-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost host;
    auto const clang = WriteClangInstall(machine, host, "// clang 22\n", "msvc/include", "// STL\n");
    auto const cl = WriteMsvcInstall(machine, host, "#define _MSVC_STL_UPDATE 202506L\n", "// sdk\n");

    ClangProbeRunner gnuRunner { ClangVerbose(MsvcTriple, MsvcTargetHeader, clang.roots), clang.resourceDir };
    auto const clangxx = ClangIdentity(gnuRunner, host, clang);

    ScriptedRunner resourceRunner { CompileRun { .exitCode = 0, .out = clang.resourceDir + "\n", .err = {} } };
    auto const clangCl = CachedFingerprintSerially(
        resourceRunner, host, clang.compiler, Clang22Banner, DriverOf(Flavor::ClangCl), /*forceRefresh=*/true);

    auto const msvc = ClIdentity(host, cl, Clang22Banner).first;

    REQUIRE(clangxx.fingerprint != clangCl.fingerprint);
    CHECK(clangxx.fingerprint != msvc.fingerprint);
    CHECK(clangCl.fingerprint != msvc.fingerprint);

    // `clang-cl` and `clang++` walked the one tree -- the grammar is the only
    // difference between them, not one of several.
    CHECK(gnuRunner.ResourceProbes() == 1);
    CHECK(resourceRunner.Calls() == 1);
}

TEST_CASE("A stamp names the fingerprint schema it validates", "[toolchain-probe][fingerprint-tree]")
{
    // Everything else held equal, so the schema is the only thing that can move it.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-stamp-schema" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    std::vector<std::string> const roots { (tree / "inc").string() };

    auto const current = ComputeToolchainStamp("cc 1.0", compiler, roots);
    REQUIRE_FALSE(current.empty());
    CHECK(current == ComputeToolchainStamp("cc 1.0", compiler, roots, FingerprintSchema));
    REQUIRE(current != ComputeToolchainStamp("cc 1.0", compiler, roots, "toolchain-v2"));
}

TEST_CASE("A cache entry another fingerprint schema wrote is recomputed, not served", "[toolchain-probe][fingerprint-tree]")
{
    // Stands for the NEXT fingerprint-schema bump made without a stamp bump. This one
    // (#1656) also moved `ToolchainStampSchema`, so a v2 entry misses here regardless; what the
    // case pins is that a schema bump ALONE is enough, because before the stamp named
    // the schema a launcher kept handing out the old value under a stamp that still
    // validated, against a worker that had restarted onto the new rules. Planted rather
    // than produced, because the old build is not here.
    Pace::Testing::ScratchDirectory tree { "pace-tcp-schema-plant" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-schema-plant-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    CountingRunner runner { VerboseNaming(root) };
    ScriptedToolchainHost host;
    constexpr std::string_view banner = "cc 1.0";
    auto const real = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
    REQUIRE(real.Usable());
    REQUIRE(real.evidence.has_value());
    auto const& evidence = Pace::Testing::Unwrap(real.evidence);

    // The one entry that call wrote, overwritten with a fingerprint nothing computes.
    auto const entry = [&] {
        std::error_code ec;
        for (auto const& candidate: std::filesystem::directory_iterator { CacheDirectory(state), ec })
            if (candidate.path().extension() == ".fingerprint")
                return candidate.path();
        return std::filesystem::path {};
    }();
    REQUIRE_FALSE(entry.empty());
    auto const plant = [&](std::string_view schema) {
        auto const stamp = ComputeToolchainStamp(banner, evidence.compiler, evidence.roots, schema);
        REQUIRE_FALSE(stamp.empty());
        std::ofstream { entry, std::ios::binary | std::ios::trunc } << stamp << "\nbogus-fingerprint\n";
    };

    // The control: planted under THIS schema it is served, so the planting reaches
    // the reader and the case below is not passing by a missed file.
    plant(FingerprintSchema);
    REQUIRE(CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang)).fingerprint
            == "bogus-fingerprint");

    // Planted under another schema it is a miss: recomputed, and written back.
    plant("toolchain-v2");
    auto const recomputed = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
    REQUIRE(recomputed.fingerprint == real.fingerprint);
    CHECK(StoredFingerprint(state) == real.fingerprint);
}

TEST_CASE("A cache entry written before a stopped walk stopped being cached is rewalked, not served",
          "[toolchain-probe][fingerprint-tree]")
{
    // #1774. A node stopped mid-walk used to cache the short digest under a stamp folding each
    // root's path and mtime, never its contents, so the entry validated forever on that machine.
    // The fix stops new entries like that; the ones already written are reached only by moving
    // the stamp's own schema, since nothing in an entry tells a truncated digest from a whole
    // one. The old build is not here, so its entry is PLANTED, stamped as it stamped them.
    constexpr std::string_view oldStampSchema = "toolchain-stamp-v2";
    REQUIRE(ToolchainStampSchema != oldStampSchema);

    Pace::Testing::ScratchDirectory tree { "pace-tcp-stamp-v2-plant" };
    tree.Write("inc/a.hpp", "content");
    tree.Write("cc", "#!/bin/sh\n");
    auto const compiler = (tree / "cc").string();
    auto const root = (std::filesystem::path { tree.Path().string() } / "inc").string();

    Pace::Testing::ScratchDirectory state { "pace-tcp-stamp-v2-plant-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    CountingRunner runner { VerboseNaming(root) };
    ScriptedToolchainHost host;
    constexpr std::string_view banner = "cc 1.0";
    auto const real = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
    REQUIRE(real.Usable());
    REQUIRE(real.evidence.has_value());
    auto const& evidence = Pace::Testing::Unwrap(real.evidence);

    auto const entry = [&] {
        std::error_code ec;
        for (auto const& candidate: std::filesystem::directory_iterator { CacheDirectory(state), ec })
            if (candidate.path().extension() == ".fingerprint")
                return candidate.path();
        return std::filesystem::path {};
    }();
    REQUIRE_FALSE(entry.empty());
    // A truncated walk's digest, as the old build cached it: well-formed and wrong.
    auto const plant = [&](std::string_view stampSchema) {
        auto const stamp = ComputeToolchainStamp(banner, evidence.compiler, evidence.roots, FingerprintSchema, stampSchema);
        REQUIRE_FALSE(stamp.empty());
        std::ofstream { entry, std::ios::binary | std::ios::trunc } << stamp << "\ntruncated-walk-fingerprint\n";
    };

    // The control: under THIS build's stamp schema the planted entry is served, so the plant
    // reaches the reader and the miss below is the schema's doing, not a missed file.
    plant(ToolchainStampSchema);
    REQUIRE(CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang)).fingerprint
            == "truncated-walk-fingerprint");

    // The assertion: written under the old stamp schema it is not served ...
    plant(oldStampSchema);
    auto const rewalked = CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang));
    CHECK(rewalked.fingerprint == real.fingerprint);
    // ... it was WALKED rather than read, which a hit never does ...
    CHECK(rewalked.inputs.has_value());
    // ... and the entry is rewritten, so the machine heals once rather than rewalking forever.
    CHECK(StoredFingerprint(state) == real.fingerprint);
    CHECK(CachedFingerprintSerially(runner, host, compiler, banner, DriverOf(Flavor::Clang)).fingerprint
          == real.fingerprint);
}

TEST_CASE("One MSVC-targeting clang fingerprints alike under the gcc and the clang row",
          "[toolchain-probe][fingerprint-tree]")
{
    // A `cc` or `c++` stem classifies as `Gcc` until a banner corrects it, and the node
    // and `--print-toolchain-fingerprint` classify by stem while the launcher's
    // dispatch is banner-corrected -- so one binary reaches both rows, through one
    // cache file per grammar. The two rows must therefore answer alike for it, or a
    // worker and its clients split on which row they happened to read.
    Pace::Testing::ScratchDirectory machine { "pace-tcp-gcc-clang-row" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-gcc-clang-row-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost host;
    auto const clang = WriteClangInstall(machine, host, "// clang 22\n", "msvc/include", "// STL\n");
    ClangProbeRunner viaGcc { ClangVerbose(MsvcTriple, MsvcTargetHeader, clang.roots), clang.resourceDir };
    ClangProbeRunner viaClang { ClangVerbose(MsvcTriple, MsvcTargetHeader, clang.roots), clang.resourceDir };

    auto const asGcc =
        CachedFingerprintSerially(viaGcc, host, clang.compiler, Clang22Banner, DriverOf(Flavor::Gcc), /*forceRefresh=*/true);
    auto const asClang = ClangIdentity(viaClang, host, clang);

    CHECK(asGcc.Usable());
    REQUIRE(asGcc.fingerprint == asClang.fingerprint);
    CHECK(viaGcc.ResourceProbes() == 1);
}

TEST_CASE("An MSVC-targeting clang that folds no tree and cannot name itself is no identity",
          "[toolchain-probe][fingerprint-tree]")
{
    // Discovery found roots, so the check made before the cache read passes it; the
    // walk then selects the resource directory, and the driver named none. A fallback
    // banner over no tree is the driver's NAME and its grammar -- every install alike,
    // which is `NoEvidence` asked of the tree the digest actually folded. Not cached
    // either, because a later hit asks only discovery's roots and would serve it.
    Pace::Testing::ScratchDirectory machine { "pace-tcp-clang-folded-nothing" };
    Pace::Testing::ScratchDirectory state { "pace-tcp-clang-folded-nothing-state" };
    Pace::Testing::ScopedEnv const env { StateVariable, state.Path().string() };

    ScriptedToolchainHost host;
    auto const clang = WriteClangInstall(machine, host, "// clang 22\n", "msvc/include", "// STL\n");
    machine.Write("llvm/bin/clang++.exe", "stand-in");
    ClangProbeRunner runner { ClangVerbose(MsvcTriple, MsvcTargetHeader, clang.roots), /*resourceDir=*/ {} };
    auto const fallback = NormalizedCompilerName(clang.compiler);

    auto const first = CachedFingerprintSerially(runner, host, clang.compiler, fallback, DriverOf(Flavor::Clang));
    REQUIRE(first.defect == IdentityDefect::NoEvidence);
    CHECK(StoredFingerprint(state).empty());

    // Asked again with no refresh: still refused, because nothing was cached to hit.
    auto const second = CachedFingerprintSerially(runner, host, clang.compiler, fallback, DriverOf(Flavor::Clang));
    CHECK(second.defect == IdentityDefect::NoEvidence);
    CHECK(runner.ResourceProbes() == 2);

    // The control: a real banner over the same empty resource answer is a banner-only
    // identity that still tells one clang from another, and is served.
    auto const named = CachedFingerprintSerially(
        runner, host, clang.compiler, Clang22Banner, DriverOf(Flavor::Clang), /*forceRefresh=*/true);
    CHECK(named.Usable());

    // And that one IS written, so the empty store asserted above is the refusal's
    // doing rather than a fixture that could never write one.
    CHECK_FALSE(StoredFingerprint(state).empty());
}

TEST_CASE("A driver that does not identify itself is marked as named only", "[toolchain-probe][identity][1698]")
{
    // The fallback keys every version of a compiler alike, so the launcher refuses to cache on
    // it; the evidence field is what lets it tell the fallback from a banner that happens to be
    // a bare word.
    CompileRun failedRun;
    failedRun.exitCode = 1;
    ScriptedRunner failed { failedRun };
    auto const fallback = ProbeDriverIdentity(failed, "g++");
    CHECK(fallback.evidence == IdentityEvidence::NameOnly);

    CompileRun answeredRun;
    answeredRun.exitCode = 0;
    answeredRun.out = "g++ (GCC) 14.2.0\n";
    ScriptedRunner answered { answeredRun };
    auto const banner = ProbeDriverIdentity(answered, "g++");
    CHECK(banner.evidence == IdentityEvidence::Answered);
    CHECK(banner.banner == "g++ (GCC) 14.2.0");
}
