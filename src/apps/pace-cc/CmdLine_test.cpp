// SPDX-License-Identifier: Apache-2.0
#include "ArgumentDenials.hpp"
#include "CacheKey.hpp"
#include "CmdLine.hpp"
#include "CompileJob.hpp"
#include "ExternalInputArguments.hpp"
#include "IProcessRunner.hpp"
#include "ResponseFiles.hpp"

#include <Pace/Platform/EnvironmentTestUtils.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <tests/FollowableLink.hpp>
#include <tests/ScratchPath.hpp>
#include <tests/Unwrap.hpp>

using namespace Pace::Cc;
using Pace::Testing::Unwrap;

namespace
{

ParsedCommand Parse(std::vector<std::string> const& argv)
{
    return ParseCommand(std::span<std::string const> { argv }, SlashArguments::OptionsOnly);
}
} // namespace

TEST_CASE("ParseCommand extracts source/obj/flavor from a cl line with fused /Fo")
{
    auto const p = Parse({ "cl.exe", "/nologo", "/c", "/showIncludes", R"(/FoD:\b\x.obj)", R"(D:\s\x.cpp)" });
    CHECK(p.ParsedOk());
    CHECK(p.flavor == Flavor::Cl);
    CHECK(p.source == R"(D:\s\x.cpp)");
    CHECK(p.objPath == R"(D:\b\x.obj)");
    CHECK(p.wantShowIncludes);
    CHECK(p.compiler == "cl.exe");
}

TEST_CASE("ParseCommand handles clang-cl and detects the flavor by basename")
{
    auto const p = Parse({ R"(C:\llvm\bin\clang-cl.exe)", "/c", R"(/Foout\y.obj)", R"(src\y.cpp)" });
    CHECK(p.ParsedOk());
    CHECK(p.flavor == Flavor::ClangCl);
    CHECK(p.source == R"(src\y.cpp)");
    CHECK(p.objPath == R"(out\y.obj)");
    CHECK_FALSE(p.wantShowIncludes);
}

TEST_CASE("ParseCommand accepts a separate /Fo argument")
{
    auto const p = Parse({ "cl", "/c", "/Fo", R"(b\z.obj)", R"(z.cpp)" });
    CHECK(p.ParsedOk());
    CHECK(p.objPath == R"(b\z.obj)");
    CHECK(p.source == "z.cpp");
}

TEST_CASE("ParseCommand accepts -o for the object output")
{
    auto const p = Parse({ "clang-cl", "-c", "-o", "obj/a.o", "a.cpp" });
    CHECK(p.ParsedOk());
    CHECK(p.objPath == "obj/a.o");
    CHECK(p.source == "a.cpp");
}

TEST_CASE("ParseCommand marks a line with no source file as not cacheable")
{
    auto const p = Parse({ "cl.exe", "/nologo", "link", "/OUT:app.exe", "a.obj", "b.obj" });
    CHECK_FALSE(p.ParsedOk());
}

TEST_CASE("ParseCommand recognises .cc and .cxx sources")
{
    CHECK(Parse({ "cl", "/c", "u.cc" }).source == "u.cc");
    CHECK(Parse({ "cl", "/c", "v.cxx" }).source == "v.cxx");
}

// --- GNU drivers ------------------------------------------------------------

TEST_CASE("ParseCommand classifies every supported driver by basename")
{
    struct Case
    {
        std::string compiler;
        Flavor expected;
    };
    // One row per driver spelling we promise to support, including the
    // version-suffixed and .exe forms real build systems produce.
    auto const cases = std::vector<Case> {
        { .compiler = "cl.exe", .expected = Flavor::Cl },      { .compiler = "clang-cl.exe", .expected = Flavor::ClangCl },
        { .compiler = "gcc", .expected = Flavor::Gcc },        { .compiler = "g++", .expected = Flavor::Gcc },
        { .compiler = "g++-14", .expected = Flavor::Gcc },     { .compiler = "/usr/bin/g++", .expected = Flavor::Gcc },
        { .compiler = "cc", .expected = Flavor::Gcc },         { .compiler = "c++", .expected = Flavor::Gcc },
        { .compiler = "clang", .expected = Flavor::Clang },    { .compiler = "clang++", .expected = Flavor::Clang },
        { .compiler = "clang-18", .expected = Flavor::Clang }, { .compiler = "rustc", .expected = Flavor::Unknown },
    };

    for (auto const& c: cases)
    {
        INFO("compiler: " << c.compiler);
        CHECK(Parse({ c.compiler, "-c", "a.cpp", "-o", "a.o" }).flavor == c.expected);
    }
}

TEST_CASE("ParseCommand extracts source and object from a gcc line")
{
    auto const p = Parse({ "g++", "-std=c++23", "-c", "src/a.cpp", "-o", "build/a.o" });
    CHECK(p.ParsedOk());
    CHECK(p.flavor == Flavor::Gcc);
    CHECK(p.source == "src/a.cpp");
    CHECK(p.objPath == "build/a.o");
}

TEST_CASE("ParseCommand captures the depfile path from -MF, joined or separate")
{
    CHECK(Parse({ "g++", "-c", "a.cpp", "-o", "a.o", "-MD", "-MF", "dep/a.d" }).depPath == "dep/a.d");
    CHECK(Parse({ "clang++", "-c", "a.cpp", "-o", "a.o", "-MD", "-MFdep/a.d" }).depPath == "dep/a.d");
}

TEST_CASE("ParseCommand captures clang-cl's depfile from CMake's -clang:-MF pass-through (#1531)")
{
    // Unrecognised, `depPath` stayed empty: a miss wrote the depfile as a side effect of the
    // real compile, a HIT wrote none, and Ninja recorded no dependencies at all -- so a
    // header edit after a cache hit rebuilt nothing. `cl` is unaffected because CMake gives
    // it /showIncludes and `deps = msvc`.
    // CMake 4's Ninja generator for CMAKE_CXX_COMPILER=clang-cl, as measured on #1531: it asks
    // for a GNU depfile (`deps = gcc`) through the pass-through, never for /showIncludes.
    std::vector<std::string> const argv {
        R"(C:\LLVM\bin\clang-cl.exe)",
        "/nologo",
        "-TP",
        R"(-IC:\src\include)",
        "/EHsc",
        "-MDd",
        "-Zi",
        "-clang:-MD",
        R"(-clang:-MTCMakeFiles\r.dir\main.cpp.obj)",
        R"(-clang:-MFCMakeFiles\r.dir\main.cpp.obj.d)",
        R"(/FoCMakeFiles\r.dir\main.cpp.obj)",
        R"(/FdCMakeFiles\r.dir\r.pdb)",
        "-c",
        "--",
        R"(C:\src\main.cpp)",
    };
    auto const p = Parse(argv);
    CHECK(p.ParsedOk());
    CHECK(p.flavor == Flavor::ClangCl);
    CHECK(p.depPath == R"(CMakeFiles\r.dir\main.cpp.obj.d)");
    CHECK(p.objPath == R"(CMakeFiles\r.dir\main.cpp.obj)");
    CHECK_FALSE(p.wantShowIncludes);

    // The slash spelling of the same pass-through, which clang-cl accepts alike.
    CHECK(Parse({ "clang-cl.exe", "/c", "/clang:-MD", "/clang:-MFdep/a.d", "/Foa.obj", "a.cpp" }).depPath == "dep/a.d");
}

TEST_CASE("A pass-through dependency flag with a separated value is refused, not misread (#1531)")
{
    // `-clang:-MF -clang:dep.d` wraps the VALUE in a pass-through of its own, and nothing
    // here unwraps it. Read as the next argument, the depfile would be named
    // `-clang:dep.d`, and a hit would write that file while the build waits on another.
    auto const p = Parse({ "clang-cl.exe", "/c", "-clang:-MD", "-clang:-MF", "-clang:dep.d", "/Foa.obj", "a.cpp" });
    CHECK(p.separatedPassThrough);
    CHECK_FALSE(p.ParsedOk());
    CHECK(p.depPath.empty());

    // The control: the fused spelling on the same line is cacheable.
    auto const fused = Parse({ "clang-cl.exe", "/c", "-clang:-MD", "-clang:-MFdep.d", "/Foa.obj", "a.cpp" });
    CHECK_FALSE(fused.separatedPassThrough);
    CHECK(fused.ParsedOk());
}

TEST_CASE("The key probe and the dispatched line drop clang-cl's pass-through dependency flags (#1531)")
{
    // A probe line that kept them would write, and so overwrite, the build's real depfile;
    // a worker that kept them would write one on the WORKER, where nothing reads it. On a
    // dispatched compile the launcher renders the depfile itself.
    // CMake 4's Ninja generator for CMAKE_CXX_COMPILER=clang-cl, as measured on #1531: it asks
    // for a GNU depfile (`deps = gcc`) through the pass-through, never for /showIncludes.
    std::vector<std::string> const argv {
        R"(C:\LLVM\bin\clang-cl.exe)",
        "/nologo",
        "-TP",
        R"(-IC:\src\include)",
        "/EHsc",
        "-MDd",
        // /Z7, not the -Zi CMake writes by default: CompileCache.cmake forces /Z7 whenever a
        // launcher is active, and -Zi is refused for dispatch on its own grounds (a shared PDB).
        "-Z7",
        "-clang:-MD",
        R"(-clang:-MTCMakeFiles\r.dir\main.cpp.obj)",
        R"(-clang:-MFCMakeFiles\r.dir\main.cpp.obj.d)",
        R"(/FoCMakeFiles\r.dir\main.cpp.obj)",
        R"(/FdCMakeFiles\r.dir\r.pdb)",
        "-c",
        "--",
        R"(C:\src\main.cpp)",
    };
    auto const cmd = Parse(argv);
    REQUIRE(cmd.ParsedOk());

    auto const pp = PreprocessCommand(cmd, argv);
    auto const remote = RemoteCompileArgs(cmd, argv, {});
    INFO("refused: " << remote.error_or(""));
    REQUIRE(remote.has_value());
    for (auto const* dropped:
         { "-clang:-MD", R"(-clang:-MTCMakeFiles\r.dir\main.cpp.obj)", R"(-clang:-MFCMakeFiles\r.dir\main.cpp.obj.d)" })
    {
        INFO("flag " << dropped);
        CHECK_FALSE(std::ranges::contains(pp, dropped));
        CHECK_FALSE(std::ranges::contains(*remote, dropped));
    }
    // The control: a code-generating flag on the same line survives both.
    CHECK(std::ranges::contains(pp, "/EHsc"));
    CHECK(std::ranges::contains(*remote, "/EHsc"));
}

TEST_CASE("A source prefix map stays on the preprocess line; the macro map travels, the file map stays local")
{
    // `-ffile-prefix-map` and `-fmacro-prefix-map` rewrite `__FILE__` in the preprocessed
    // text, so dropping them -- what every other path-valued row but the include directory
    // gets -- would hash text the real compile does not produce. `-fdebug-prefix-map`
    // changes no text and is the control: dropped as before.
    auto const lineWith = [](std::string const& map) {
        return std::vector<std::string> {
            "g++", map, "-fdebug-prefix-map=/home/ci/src=.", "-O2", "-c", "/home/ci/src/tu.cpp", "-o", "tu.o",
        };
    };
    for (std::string_view const flag: { "-ffile-prefix-map", "-fmacro-prefix-map" })
    {
        INFO("flag " << flag);
        auto const map = std::format("{}=/home/ci/src/=", flag);
        auto const argv = lineWith(map);
        auto const cmd = Parse(argv);
        REQUIRE(cmd.ParsedOk());

        auto const pp = PreprocessCommand(cmd, argv);
        CHECK(std::ranges::contains(pp, map));
        CHECK_FALSE(std::ranges::contains(pp, "-fdebug-prefix-map=/home/ci/src=."));
    }

    // The macro map TRAVELS, verbatim: the worker compiles text whose `#line` markers name
    // this machine's paths, and its `source_location` agrees with ours only under our rule.
    // Neither is it a path the worker opens, so it is no reason to keep the compile local.
    {
        auto const map = std::string { "-fmacro-prefix-map=/home/ci/src/=" };
        auto const argv = lineWith(map);
        auto const remote = RemoteCompileArgs(Parse(argv), argv, {});
        INFO("refused: " << remote.error_or(""));
        REQUIRE(remote.has_value());
        CHECK(std::ranges::contains(*remote, map));
        // The debug map beside it is still the worker's own business and does not travel.
        CHECK_FALSE(std::ranges::contains(*remote, "-fdebug-prefix-map=/home/ci/src=."));
    }

    // The file map keeps the line local, by the argument: it also rewrites the debug records a
    // worker maps by rules of its own, so neither sending nor dropping it reproduces our object.
    {
        auto const map = std::string { "-ffile-prefix-map=/home/ci/src/=" };
        auto const argv = lineWith(map);
        auto const remote = RemoteCompileArgs(Parse(argv), argv, {});
        REQUIRE_FALSE(remote.has_value());
        CHECK(remote.error().contains("-ffile-prefix-map"));
        CHECK(remote.error().contains("rewrites the source paths"));
    }
}

TEST_CASE("The MSVC-family path maps are path-valued rows with the roles of their GNU siblings (#1757)")
{
    // `cl` spells its map `/pathmap:<from>=<to>` and clang-cl hands the GNU three to its clang
    // driver through `/clang:` or `-clang:`. Unrecognised, each reached the key verbatim, root
    // included, so no second checkout of a build passing one ever hit.
    struct Row
    {
        std::string_view arg;
        PathValueRole role;
    };
    for (auto const& [arg, role]:
         { Row { .arg = R"(/pathmap:C:\w\src=X:\src)", .role = PathValueRole::SourcePrefixMap },
           Row { .arg = R"(-pathmap:C:\w\src=X:\src)", .role = PathValueRole::SourcePrefixMap },
           Row { .arg = R"(/clang:-ffile-prefix-map=C:\w\src=X:\src)", .role = PathValueRole::SourcePrefixMap },
           Row { .arg = R"(-clang:-ffile-prefix-map=C:\w\src=X:\src)", .role = PathValueRole::SourcePrefixMap },
           Row { .arg = R"(/clang:-fmacro-prefix-map=C:\w\src=X:\src)", .role = PathValueRole::SourcePrefixMap },
           Row { .arg = R"(-clang:-fmacro-prefix-map=C:\w\src=X:\src)", .role = PathValueRole::SourcePrefixMap },
           Row { .arg = R"(/clang:-fdebug-prefix-map=C:\w\src=X:\src)", .role = PathValueRole::PrefixMap },
           Row { .arg = R"(-clang:-fdebug-prefix-map=C:\w\src=X:\src)", .role = PathValueRole::PrefixMap } })
    {
        INFO("arg " << arg);
        auto const match = MatchPathValueFlag(arg, IntroducersOf(DriverFamily::Msvc), DriverFamily::Msvc);
        REQUIRE(match.has_value());
        auto const& matched = Unwrap(match);
        CHECK(matched.flag.role == role);
        CHECK(matched.value == R"(C:\w\src)");
        CHECK(matched.valueTail == R"(=X:\src)");
    }
    // `cl` honours only the fused, colon-spelled form; the others are unknown options to it.
    for (std::string_view const ignored: { "/pathmap", R"(/pathmapC:\w\src=X:\src)" })
    {
        INFO("ignored " << ignored);
        CHECK_FALSE(MatchPathValueFlag(ignored, IntroducersOf(DriverFamily::Msvc), DriverFamily::Msvc).has_value());
    }
    // A GNU driver has no `/pathmap`, and under a POSIX layout `/pathmap:...` is a path.
    CHECK_FALSE(MatchPathValueFlag("-pathmap:/w=/x", IntroducersOf(DriverFamily::Gnu), DriverFamily::Gnu).has_value());

    // The pass-through spellings are fused-only, like `-clang:-MF`: a separated value is wrapped
    // in a pass-through of its own, which nothing here unwraps.
    auto const separated =
        Parse({ "clang-cl.exe", "/c", "-clang:-ffile-prefix-map", R"(-clang:C:\w\src=X:\src)", "/Foa.obj", "a.cpp" });
    CHECK(separated.separatedPassThrough);
}

TEST_CASE("The MSVC-family path maps stay on the preprocess line by role, and keep the line local (#1757)")
{
    // The source maps rewrite `__FILE__` in the text and the debug map does not; the measurement
    // is on the `PathValues` rows.
    struct Case
    {
        std::string_view driver;
        std::string_view map;
        bool onPreprocessLine;
        std::string_view refusal;
    };
    for (auto const& [driver, map, onPreprocessLine, refusal]:
         { Case { .driver = "cl.exe",
                  .map = R"(/pathmap:C:\w\src=X:\src)",
                  .onPreprocessLine = true,
                  .refusal = "rewrites the source paths" },
           Case { .driver = "cl.exe",
                  .map = R"(-pathmap:C:\w\src=X:\src)",
                  .onPreprocessLine = true,
                  .refusal = "rewrites the source paths" },
           Case { .driver = "clang-cl.exe",
                  .map = R"(/clang:-ffile-prefix-map=C:\w\src=X:\src)",
                  .onPreprocessLine = true,
                  .refusal = "rewrites the source paths" },
           Case { .driver = "clang-cl.exe",
                  .map = R"(-clang:-fmacro-prefix-map=C:\w\src=X:\src)",
                  .onPreprocessLine = true,
                  .refusal = "rewrites the source paths" },
           Case { .driver = "clang-cl.exe",
                  .map = R"(/clang:-fdebug-prefix-map=C:\w\src=X:\src)",
                  .onPreprocessLine = false,
                  .refusal = "maps the paths it records itself" } })
    {
        INFO("driver " << driver << ", map " << map);
        std::vector<std::string> const argv {
            std::string { driver }, "/nologo", "/O2",         "/experimental:deterministic",
            std::string { map },    "/c",      R"(/Foa.obj)", R"(C:\w\src\tu.cpp)",
        };
        auto const cmd = Parse(argv);
        REQUIRE(cmd.ParsedOk());
        CHECK(std::ranges::contains(PreprocessCommand(cmd, argv), map) == onPreprocessLine);

        // Not dispatched, as before these were rows -- now for the reason that is true: a worker
        // has no way to map the paths it records itself (#1757's follow-up), where before the
        // line was refused as naming a file it does not.
        auto const remote = RemoteCompileArgs(cmd, argv, {});
        REQUIRE_FALSE(remote.has_value());
        CHECK(remote.error().contains(refusal));
        CHECK_FALSE(remote.error().contains("could name a file"));
    }

    // Which family's workers write a debug map of their own is declared, never inferred from
    // the first `PrefixMap` row a family accepts -- which is clang-cl's now, and `cl` rejects it.
    CHECK(WorkerDebugMapRow(DriverFamily::Msvc) == nullptr);
    auto const* const gnuMap = WorkerDebugMapRow(DriverFamily::Gnu);
    REQUIRE(gnuMap != nullptr);
    CHECK(gnuMap->spelling == "-fdebug-prefix-map");
    // The control: the GNU debug map still leaves a dispatched line, dropped, not refused.
    std::vector<std::string> const gnu { "g++", "-fdebug-prefix-map=/w/src=.", "-O2", "-c", "/w/src/tu.cpp", "-o", "tu.o" };
    auto const remote = RemoteCompileArgs(Parse(gnu), gnu, {});
    INFO("refused: " << remote.error_or(""));
    REQUIRE(remote.has_value());
    CHECK_FALSE(std::ranges::contains(*remote, "-fdebug-prefix-map=/w/src=."));
}

TEST_CASE("A clang worker is handed the macro map through -Xclang= since its driver drops it on preprocessed input")
{
    // clang's DRIVER discards `-fmacro-prefix-map` when its input is preprocessed text -- it
    // warns `argument unused during compilation` and never hands it to `-cc1` -- so a worker
    // compiling the client's `#line`-marked text embedded `__builtin_FILE()` and every
    // `std::source_location` UNMAPPED, under the key the client's mapped compile uses.
    // Measured on clang 22.1.8; `-Xclang=` reaches `-cc1` on that input and maps the name.
    auto const lineFor = [](std::string driver) {
        return std::vector<std::string> {
            std::move(driver), "-fmacro-prefix-map=/home/ci/src/=", "-O2", "-c", "/home/ci/src/tu.cpp", "-o", "tu.o",
        };
    };

    auto const clangLine = lineFor("clang++");
    auto const clang = RemoteCompileArgs(Parse(clangLine), clangLine, {});
    INFO("refused: " << clang.error_or(""));
    REQUIRE(clang.has_value());
    CHECK(std::ranges::contains(*clang, "-Xclang=-fmacro-prefix-map=/home/ci/src/="));
    CHECK_FALSE(std::ranges::contains(*clang, "-fmacro-prefix-map=/home/ci/src/="));

    // The control: gcc applies the driver spelling to preprocessed input, and has no `-Xclang`.
    auto const gccLine = lineFor("g++");
    auto const gcc = RemoteCompileArgs(Parse(gccLine), gccLine, {});
    REQUIRE(gcc.has_value());
    CHECK(std::ranges::contains(*gcc, "-fmacro-prefix-map=/home/ci/src/="));
    CHECK_FALSE(std::ranges::any_of(*gcc, [](std::string const& arg) { return arg.starts_with("-Xclang"); }));

    // The client's preprocess line is the driver's, so it keeps the plain spelling on both.
    CHECK(std::ranges::contains(PreprocessCommand(Parse(clangLine), clangLine), "-fmacro-prefix-map=/home/ci/src/="));
}

TEST_CASE("Only a source prefix map is carried and only on the driver that carries it")
{
    auto const& clang = DriverOf(Flavor::Clang);
    CHECK(CarriedSourcePrefixMap("-Xclang=-fmacro-prefix-map=/a/=", clang)
          == std::optional<std::string_view> { "-fmacro-prefix-map=/a/=" });
    // Anything else `-Xclang=` could hand `-cc1` is not carried, which leaves it denied.
    CHECK_FALSE(CarriedSourcePrefixMap("-Xclang=-load", clang).has_value());
    CHECK_FALSE(CarriedSourcePrefixMap("-Xclang=-fmacro-prefix-map", clang).has_value());
    CHECK_FALSE(CarriedSourcePrefixMap("-Xclang=-ffile-prefix-map=/a/=", clang).has_value());
    CHECK_FALSE(CarriedSourcePrefixMap("-Xclang=-fdebug-prefix-map=/a/=", clang).has_value());
    // A value that is no rule is no map, as the worker's allowlist says of the plain spelling.
    CHECK_FALSE(CarriedSourcePrefixMap("-Xclang=-fmacro-prefix-map=/a", clang).has_value());
    // The two-argument form names the payload in an argument the predicate never sees.
    CHECK_FALSE(CarriedSourcePrefixMap("-Xclang", clang).has_value());
    CHECK_FALSE(CarriedSourcePrefixMap("-fmacro-prefix-map=/a/=", clang).has_value());
    // No other driver carries one: gcc needs no carrier, and `cl` has no such map.
    for (auto const flavor: { Flavor::Gcc, Flavor::Cl, Flavor::ClangCl, Flavor::Unknown })
    {
        INFO("flavor " << static_cast<int>(flavor));
        CHECK_FALSE(CarriedSourcePrefixMap("-Xclang=-fmacro-prefix-map=/a/=", DriverOf(flavor)).has_value());
    }
}

TEST_CASE("A line naming the host CPU is never dispatched, and nothing else is mistaken for one")
{
    // #1688: a worker resolves `native` to its OWN CPU, and the client would store that object
    // under a key folding the client's.
    for (std::string_view const flag: { "-march=native", "-mcpu=native", "-mtune=native" })
    {
        INFO(flag);
        CHECK(NamesHostCpu(flag));
        std::vector<std::string> const argv { "g++", std::string { flag }, "-O2", "-c", "a.cpp", "-o", "a.o" };
        auto const remote = RemoteCompileArgs(Parse(argv), argv, {});
        REQUIRE_FALSE(remote.has_value());
        CHECK(remote.error().contains(flag));
        CHECK(remote.error().contains("worker would resolve to its own"));
    }
    // Controls: a named CPU, and a word that merely ends in `native`, are not the host's.
    for (std::string_view const other: { "-march=znver4", "-mtune=generic", "-march=nativeish", "-fnative", "native" })
    {
        INFO(other);
        CHECK_FALSE(NamesHostCpu(other));
    }
    std::vector<std::string> const named { "g++", "-march=znver4", "-O2", "-c", "a.cpp", "-o", "a.o" };
    auto const remote = RemoteCompileArgs(Parse(named), named, {});
    INFO("refused: " << remote.error_or(""));
    CHECK(remote.has_value());
}

TEST_CASE("A compile writing a file beside its object is not cached", "[launcher]")
{
    // #1691: a hit restores the object and the depfile, so a side file is missing afterwards
    // or left over from another build (a `.dwo` the restored skeleton does not match). The
    // coverage notes are the exception a hit restores (#1796), in a case of their own.
    for (std::string_view const flag: { "-gsplit-dwarf",
                                        "-gsplit-dwarf=single",
                                        "-ftime-trace",
                                        "-ftime-trace=out.json",
                                        "-fstack-usage",
                                        "-save-temps",
                                        "-save-temps=obj",
                                        "-fdump-tree-all",
                                        "-fsave-optimization-record",
                                        "-fcallgraph-info",
                                        "-aux-info" })
    {
        INFO(flag);
        std::vector<std::string> const argv { "g++", std::string { flag }, "-O2", "-c", "a.cpp", "-o", "a.o" };
        auto const cmd = Parse(argv);
        CHECK(cmd.sideArtefact);
        CHECK_FALSE(cmd.ParsedOk());
    }
    // Controls: flags that change the object but write nothing beside it stay cacheable.
    for (std::string_view const flag: { "-g", "-gdwarf-5", "-fprofile-arcs", "-fprofile-generate", "-ftrapv" })
    {
        INFO(flag);
        std::vector<std::string> const argv { "g++", std::string { flag }, "-O2", "-c", "a.cpp", "-o", "a.o" };
        CHECK(Parse(argv).ParsedOk());
    }
}

TEST_CASE("A compile reading a file the key cannot see is not cached", "[launcher]")
{
    // #1692: a profile, a plugin, a specs file or a `-B` tool directory reaches neither the
    // preprocessed text nor the depfile, so the key could not see it change.
    for (std::string_view const flag: { "-fprofile-use",
                                        "-fprofile-use=prof/",
                                        "-fprofile-sample-use=a.prof",
                                        "-fauto-profile=a.afdo",
                                        "-fprofile-instr-use=a.profdata",
                                        "-fplugin=x.so",
                                        "-fpass-plugin=p.so",
                                        "-specs=nano.specs",
                                        "-B/opt/tools/" })
    {
        INFO(flag);
        std::vector<std::string> const argv { "g++", std::string { flag }, "-O2", "-c", "a.cpp", "-o", "a.o" };
        CHECK_FALSE(Parse(argv).ParsedOk());
    }
    // Controls: generating a profile writes it at run time, not at compile time.
    for (std::string_view const flag: { "-fprofile-generate", "-fprofile-instr-generate", "-fprofile-update=atomic" })
    {
        INFO(flag);
        std::vector<std::string> const argv { "g++", std::string { flag }, "-O2", "-c", "a.cpp", "-o", "a.o" };
        CHECK(Parse(argv).ParsedOk());
    }
}

TEST_CASE("A compile reading the original source by path is neither cached nor dispatched", "[launcher]")
{
    // GCC records a contract condition's text by reopening the source file at the `#line`
    // marker's path: a worker has no such file, and the key -- the preprocessed text -- cannot
    // see the text it reads. GCC 16 turns contracts on by default under `-std=c++26`.
    for (std::vector<std::string> const& flags: {
             std::vector<std::string> { "-std=c++23", "-fcontracts" },
             std::vector<std::string> { "-std=c++26", "-fcontracts", "-fcontract-evaluation-semantic=enforce" },
             std::vector<std::string> { "-fcontract-evaluation-semantic=observe" },
             std::vector<std::string> { "-fcontracts-client-check=all" },
             std::vector<std::string> { "-std=c++26" },
             std::vector<std::string> { "-std=c++2c", "-freflection" },
             std::vector<std::string> { "-std=gnu++26" },
             std::vector<std::string> { "--std=gnu++2c" },
             std::vector<std::string> { "-std=c++23", "-std=c++26" },
             std::vector<std::string> { "-std=c++26", "-fno-contracts", "-fcontracts" },
         })
    {
        CAPTURE(flags);
        std::vector<std::string> argv { "g++", "-O2" };
        argv.insert(argv.end(), flags.begin(), flags.end());
        argv.insert(argv.end(), { "-c", "a.cpp", "-o", "a.o" });
        auto const cmd = Parse(argv);
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.notCacheable == NotCacheable::UncacheableFlag);
        CHECK(cmd.uncacheable.contains("original source file"));
        auto const remote = RemoteCompileArgs(cmd, argv, {});
        REQUIRE_FALSE(remote.has_value());
        CHECK(remote.error().contains("original source file"));
    }

    // Controls: reflection alone, contracts turned off, a standard replaced by an earlier one, and clang,
    // which turns nothing on under `-std=c++26`, all stay cacheable and dispatchable.
    for (std::vector<std::string> const& line: {
             std::vector<std::string> { "g++", "-std=c++23", "-freflection" },
             std::vector<std::string> { "g++", "-std=c++26", "-freflection", "-fno-contracts" },
             std::vector<std::string> { "g++", "-fcontracts", "-fno-contracts" },
             std::vector<std::string> { "g++", "-std=c++26", "-std=c++23" },
             std::vector<std::string> { "clang++", "-std=c++26" },
         })
    {
        CAPTURE(line);
        std::vector<std::string> argv = line;
        argv.insert(argv.end(), { "-c", "a.cpp", "-o", "a.o" });
        auto const cmd = Parse(argv);
        CHECK(cmd.ParsedOk());
        auto const remote = RemoteCompileArgs(cmd, argv, {});
        INFO("refused: " << remote.error_or(""));
        CHECK(remote.has_value());
    }
}

TEST_CASE("ExternalInputDependence names the switch that decided", "[launcher]")
{
    auto const decided = [](std::vector<std::string> const& args, Flavor flavor) -> std::string_view {
        auto const* const row = ExternalInputDependence(args, DriverOf(flavor));
        return row == nullptr ? std::string_view {} : row->spelling;
    };
    CHECK(decided({ "-std=c++26" }, Flavor::Gcc) == "-std=c++26");
    CHECK(decided({ "-std=c++26", "-fcontracts" }, Flavor::Gcc) == "-fcontracts");
    CHECK(decided({ "-fcontracts", "-fcontract-checks-outlined" }, Flavor::Gcc) == "-fcontract-");
    CHECK(decided({ "-std=c++26", "-fno-contracts" }, Flavor::Gcc).empty());
    CHECK(decided({ "-std=c++26", "-std=c++20" }, Flavor::Gcc).empty());
    // The standard row is GCC's alone; the switches are the GNU family's.
    CHECK(decided({ "-std=c++26" }, Flavor::Clang).empty());
    CHECK(decided({ "-fcontracts" }, Flavor::Clang) == "-fcontracts");
    for (auto const flavor: { Flavor::Cl, Flavor::ClangCl, Flavor::Unknown })
    {
        CAPTURE(flavor);
        CHECK(decided({ "-std=c++26", "-fcontracts" }, flavor).empty());
    }
}

TEST_CASE("The end-of-options marker stays with the source, which never travels")
{
    // CMake's clang-cl rule ends `-c -- $in`. The launcher dropped the source and forwarded
    // the `--`, the worker's allowlist has no row for it, and so every CMake + clang-cl unit
    // came back `argument -- is not on this worker's accepted-flag list`. Found writing the
    // clang-cl `-imsvc` case with the rule's own argument order.
    std::vector<std::string> const argv {
        R"(C:\LLVM\bin\clang-cl.exe)", "/nologo", "-TP", "/EHsc", "/W4", R"(/Foa.obj)", "-c", "--", R"(C:\src\main.cpp)",
    };
    auto const cmd = Parse(argv);
    REQUIRE(cmd.ParsedOk());
    CHECK(cmd.source == R"(C:\src\main.cpp)");

    auto const remote = RemoteCompileArgs(cmd, argv, {});
    REQUIRE(remote.has_value());
    CHECK_FALSE(std::ranges::contains(*remote, "--"));
    // The control: the flag right before it travels, and the client's own preprocess still
    // carries the marker in front of the source it protects.
    CHECK(std::ranges::contains(*remote, "/W4"));
    CHECK(std::ranges::contains(PreprocessCommand(cmd, argv), "--"));
}

TEST_CASE("ParseCommand does not treat an absolute path as an option for GNU drivers")
{
    // A GNU driver only introduces options with '-', so /usr/src/a.cpp is a
    // source path — under an MSVC driver the same token would be an option.
    auto const p = Parse({ "gcc", "-c", "/usr/src/a.cpp", "-o", "a.o" });
    CHECK(p.ParsedOk());
    CHECK(p.source == "/usr/src/a.cpp");
}

TEST_CASE("ParseCommand rejects lines that do not compile exactly one TU to an object")
{
    // Link step: no -c.
    CHECK_FALSE(Parse({ "g++", "a.o", "b.o", "-o", "app" }).ParsedOk());
    // Compile-and-link in one step: a source, but still no -c.
    CHECK_FALSE(Parse({ "g++", "a.cpp", "-o", "app" }).ParsedOk());
    // Preprocess-only: produces text, not an object.
    CHECK_FALSE(Parse({ "g++", "-E", "a.cpp" }).ParsedOk());
    // Two translation units on one line.
    CHECK_FALSE(Parse({ "g++", "-c", "a.cpp", "b.cpp" }).ParsedOk());
    // Unknown driver.
    CHECK_FALSE(Parse({ "rustc", "-c", "a.cpp", "-o", "a.o" }).ParsedOk());
}

// --- preprocess command construction ---------------------------------------

TEST_CASE("PreprocessCommand asks a GNU driver for preprocessed text on stdout")
{
    std::vector<std::string> const argv { "g++", "-std=c++23", "-c", "a.cpp", "-o", "build/a.o" };
    auto const pp = PreprocessCommand(Parse(argv), argv);

    CHECK(pp.front() == "g++");
    CHECK(std::ranges::contains(pp, "-E"));
    CHECK(std::ranges::contains(pp, "-std=c++23")); // real flags are preserved
    // The compile action and its object output must be gone, or the probe
    // would write an object instead of text on stdout.
    CHECK_FALSE(std::ranges::contains(pp, "-c"));
    CHECK_FALSE(std::ranges::contains(pp, "-o"));
    CHECK_FALSE(std::ranges::contains(pp, "build/a.o"));
}

TEST_CASE("PreprocessCommand keeps line markers on every driver, for the key to reduce")
{
    // Regression guard, and the direction moved. Suppressing the markers (`-P`, `/EP`) kept
    // the checkout path out of the key and threw the LINE STRUCTURE away with it: `-P`
    // collapses blank and comment lines, so a comment inserted above a function kept the key
    // while `source_location` and every `-g` line table moved. The markers stay, and
    // `KeyedPreprocessedText` removes only their paths.
    std::vector<std::string> const gnu { "g++", "-c", "a.cpp", "-o", "a.o" };
    auto const gnuLine = PreprocessCommand(Parse(gnu), gnu);
    CHECK(std::ranges::contains(gnuLine, "-E"));
    CHECK_FALSE(std::ranges::contains(gnuLine, "-P"));

    std::vector<std::string> const msvc { "cl.exe", "/c", "a.cpp" };
    auto const msvcLine = PreprocessCommand(Parse(msvc), msvc);
    CHECK(std::ranges::contains(msvcLine, "/E"));
    CHECK_FALSE(std::ranges::contains(msvcLine, "/EP"));
}

TEST_CASE("PreprocessCommand drops dependency flags together with their values")
{
    // -MF's value must go with it: a stray "dep/a.d" left on the line would be
    // read as a second input file and break the probe.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-o", "a.o", "-MD", "-MF", "dep/a.d" };
    auto const pp = PreprocessCommand(Parse(argv), argv);

    CHECK_FALSE(std::ranges::contains(pp, "-MD"));
    CHECK_FALSE(std::ranges::contains(pp, "-MF"));
    CHECK_FALSE(std::ranges::contains(pp, "dep/a.d"));
    CHECK(std::ranges::contains(pp, "a.cpp"));
}

TEST_CASE("PreprocessCommand uses the MSVC spelling for MSVC drivers")
{
    std::vector<std::string> const argv { "cl.exe", "/c", "/showIncludes", "/Foout.obj", "a.cpp" };
    auto const pp = PreprocessCommand(Parse(argv), argv);

    CHECK(std::ranges::contains(pp, "/E"));
    CHECK_FALSE(std::ranges::contains(pp, "/c"));
    CHECK_FALSE(std::ranges::contains(pp, "/showIncludes"));
    CHECK_FALSE(std::ranges::contains(pp, "/Foout.obj"));
}

TEST_CASE("PreprocessCommand drops the GNU spelling of compile-only on clang-cl")
{
    // Regression guard. clang-cl accepts BOTH `/c` and `-c` for compile-only --
    // it is a GNU-compatible driver front-ending an MSVC-style one, and CMake's
    // Ninja generator spells it `-c` for CMAKE_CXX_COMPILER=clang-cl. MsvcDrop
    // only named "/c", so a `-c` build's own compile-only marker survived onto
    // the /EP probe line, clang-cl reported it as an unused argument under /EP
    // (-Werror,-Wunused-command-line-argument), and a build with /WX turned that
    // into a hard preprocess failure -- the cache silently unreachable for every
    // translation unit, with the build itself unaffected because the launcher
    // falls back to the real compiler on any cache error.
    std::vector<std::string> const argv { R"(C:\llvm\bin\clang-cl.exe)", "-c", "/showIncludes", "/Foout.obj", "a.cpp" };
    auto const pp = PreprocessCommand(Parse(argv), argv);

    CHECK(std::ranges::contains(pp, "/E"));
    CHECK_FALSE(std::ranges::contains(pp, "-c"));
    CHECK_FALSE(std::ranges::contains(pp, "/showIncludes"));
    CHECK_FALSE(std::ranges::contains(pp, "/Foout.obj"));
}

TEST_CASE("PreprocessCommand drops warnings-as-errors from the probe line")
{
    // Regression guard, and the second instance of #688's MECHANISM rather than
    // its cause. The probe exists to emit text to hash; whether a warning is
    // fatal does not change that text. What `/WX` does on the probe line is turn
    // ANY diagnostic into a hard failure, and a failed probe means no key, which
    // means the launcher falls back to the real compiler -- correct object, green
    // build, and that translation unit never cached again.
    //
    // #688 was a stray `-c` the driver warned about, fixed by dropping the flag.
    // This one needs no stray flag at all: a source-level
    // `#pragma warning(disable: 4005)` is honoured by the compiler but NOT by the
    // preprocess-only pass, so the warning fires on the probe and `/WX` promotes
    // it to `error C2220`. Measured on MSVC 14.51 against four translation units
    // of an MFC codebase, uncacheable on every machine for as long as the pragma
    // had been there.
    SECTION("cl")
    {
        std::vector<std::string> const argv { R"(C:\VC\bin\cl.exe)", "/WX", "/c", "/Foout.obj", "a.cpp" };
        auto const pp = PreprocessCommand(Parse(argv), argv);

        CHECK(std::ranges::contains(pp, "/E"));
        CHECK_FALSE(std::ranges::contains(pp, "/WX"));
        CHECK(std::ranges::contains(pp, "a.cpp"));
    }

    SECTION("clang-cl accepts the GNU introducer here too")
    {
        std::vector<std::string> const argv { R"(C:\llvm\bin\clang-cl.exe)", "-WX", "-c", "a.cpp" };
        auto const pp = PreprocessCommand(Parse(argv), argv);

        CHECK_FALSE(std::ranges::contains(pp, "-WX"));
    }

    SECTION("gcc and clang")
    {
        for (auto const* const compiler: { "/usr/bin/g++", "/usr/bin/clang++" })
        {
            std::vector<std::string> const argv { compiler, "-Werror", "-c", "-o", "out.o", "a.cpp" };
            auto const pp = PreprocessCommand(Parse(argv), argv);

            CHECK_FALSE(std::ranges::contains(pp, "-Werror"));
            CHECK(std::ranges::contains(pp, "a.cpp"));
        }
    }

    SECTION("/WX- is the documented opt-out and is not a prefix match")
    {
        // Matching is exact or joined-with-a-value, never a bare prefix, so the
        // negative form survives -- it asks for the opposite of what is dropped.
        std::vector<std::string> const argv { R"(C:\VC\bin\cl.exe)", "/WX-", "/c", "a.cpp" };
        auto const pp = PreprocessCommand(Parse(argv), argv);

        CHECK(std::ranges::contains(pp, "/WX-"));
    }
}

TEST_CASE("Dropping warnings-as-errors from the probe does not take them out of the key")
{
    // The discriminating half, and the reason the case above is not sufficient on
    // its own. `/WX` changes what the compiler DOES, so it has to stay in the
    // cache key: two builds that differ only in `/WX` must not collide on one
    // entry. The key hashes the original argv, not the probe line, so the two
    // facts are independent -- but nothing else in this suite ties them together,
    // and a "fix" that dropped `/WX` from both would pass every assertion above.
    //
    // This is also why `/WX` is NOT a row in MsvcDrop: that table is read through
    // MatchDroppedFlag, which RemoteCompileArgs shares, and a dispatched compile
    // must go on failing the build on warnings exactly as a local one does.
    std::vector<std::string> const argv { R"(C:\VC\bin\cl.exe)", "/WX", "/c", "/Foout.obj", "a.cpp" };
    auto const cmd = Parse(argv);

    auto const relativized = RelativizeArgs(std::span<std::string const> { argv }.subspan(1), "", "", {});
    CHECK(std::ranges::contains(relativized, "/WX"));

    auto const remote = RemoteCompileArgs(cmd, argv, {});
    REQUIRE(remote.has_value());
    CHECK(std::ranges::contains(*remote, "/WX"));
}

TEST_CASE("PreprocessCommand does not drop a flag that merely starts like a dropped one")
{
    // Regression guard. Matching drop flags by bare prefix made `-c` swallow
    // `-coverage` and `-cxx-isystem`, and `/c` swallow `/clr` — removing a real
    // flag from the probe line and stranding its separated value as a second
    // input file. The probe then fails and the TU compiles UNCACHED forever,
    // while every other unit test still passes. Silent hit-rate collapse.
    struct Case
    {
        std::vector<std::string> argv;
        std::string mustKeep; ///< Flag that must survive onto the probe line.
        std::string alsoKeep; ///< Its value, when given separately.
    };
    auto const cases = std::vector<Case> {
        { .argv = { "g++", "-c", "-cxx-isystem", "/inc", "a.cpp", "-o", "a.o" },
          .mustKeep = "-cxx-isystem",
          .alsoKeep = "/inc" },
        { .argv = { "g++", "-c", "-coverage", "a.cpp", "-o", "a.o" }, .mustKeep = "-coverage", .alsoKeep = "" },
        { .argv = { "clang++", "-c", "-current_version", "2", "a.cpp", "-o", "a.o" },
          .mustKeep = "-current_version",
          .alsoKeep = "2" },
        // MSVC: /clr, /constexpr:steps and /cgthreads all begin with "/c".
        { .argv = { "cl.exe", "/c", "/clr", "a.cpp", "/Foa.obj" }, .mustKeep = "/clr", .alsoKeep = "" },
        { .argv = { "cl.exe", "/c", "/constexpr:steps1000", "a.cpp", "/Foa.obj" },
          .mustKeep = "/constexpr:steps1000",
          .alsoKeep = "" },
        { .argv = { "cl.exe", "/c", "/cgthreads4", "a.cpp", "/Foa.obj" }, .mustKeep = "/cgthreads4", .alsoKeep = "" },
        // -MP / -MMD start like -M-family drop flags but are distinct flags.
        { .argv = { "g++", "-c", "-MMD", "a.cpp", "-o", "a.o" }, .mustKeep = "", .alsoKeep = "" },
    };

    for (auto const& c: cases)
    {
        INFO("flag: " << c.mustKeep);
        auto const pp = PreprocessCommand(Parse(c.argv), c.argv);
        if (!c.mustKeep.empty())
            CHECK(std::ranges::contains(pp, c.mustKeep));
        if (!c.alsoKeep.empty())
            CHECK(std::ranges::contains(pp, c.alsoKeep));
        // The source must always survive, and be the only non-flag input.
        CHECK(std::ranges::contains(pp, "a.cpp"));
    }
}

TEST_CASE("PreprocessCommand still drops the joined forms of real dropped flags")
{
    // The fix must not overshoot: a genuinely joined value (`-MFdep.d`,
    // `/Foout.obj`) is still the dropped flag and must go, value and all.
    std::vector<std::string> const gnu { "g++", "-c", "a.cpp", "-oout/a.o", "-MD", "-MFdep/a.d" };
    auto const gnuPp = PreprocessCommand(Parse(gnu), gnu);
    CHECK_FALSE(std::ranges::contains(gnuPp, "-oout/a.o"));
    CHECK_FALSE(std::ranges::contains(gnuPp, "-MFdep/a.d"));
    CHECK(std::ranges::contains(gnuPp, "a.cpp"));

    std::vector<std::string> const msvc { "cl.exe", "/c", "/Foout.obj", "a.cpp" };
    CHECK_FALSE(std::ranges::contains(PreprocessCommand(Parse(msvc), msvc), "/Foout.obj"));
}

TEST_CASE("PreprocessCommand consumes a separated value only for the bare flag")
{
    // A joined form carries its own value, so consuming the NEXT argument too
    // would eat a real flag — here the -I that follows.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-MFdep.d", "-Iinclude", "-o", "a.o" };
    auto const pp = PreprocessCommand(Parse(argv), argv);
    CHECK(std::ranges::contains(pp, "-Iinclude"));
    CHECK_FALSE(std::ranges::contains(pp, "-MFdep.d"));
}

TEST_CASE("ParseCommand accepts a separator-joined value")
{
    CHECK(Parse({ "g++", "-c", "a.cpp", "-MF=dep/a.d", "-o", "a.o" }).depPath == "dep/a.d");
}

TEST_CASE("ParseCommand refuses a compile with no explicit object output")
{
    // Regression guard. `g++ -c a.cpp` defaults its output to ./a.o, a path the
    // launcher does not reconstruct. Treating it as cacheable made every such
    // compile report a MISS and then fail to store — permanently, on every
    // invocation — and would hand an empty path to the object writer on a hit.
    auto const p = Parse({ "g++", "-c", "a.cpp" });
    CHECK(p.source == "a.cpp");
    CHECK(p.objPath.empty());
    CHECK_FALSE(p.ParsedOk());

    // The MSVC spelling of the same thing.
    CHECK_FALSE(Parse({ "cl.exe", "/c", "a.cpp" }).ParsedOk());
    // ...while the explicit forms stay cacheable.
    CHECK(Parse({ "g++", "-c", "a.cpp", "-o", "a.o" }).ParsedOk());
    CHECK(Parse({ "cl.exe", "/c", "a.cpp", "/Foa.obj" }).ParsedOk());
}

TEST_CASE("DriverOf reports how each driver reports its dependencies")
{
    // The GNU drivers write a depfile; the MSVC ones print notes inline. WHICH
    // stream an inline reporter uses is deliberately not in the table: it differs
    // between a compile run and a preprocess-only run, so both readers take both
    // streams rather than choosing (see DriverSpec::usesDepfile).
    CHECK(DriverOf(Flavor::Gcc).usesDepfile);
    CHECK(DriverOf(Flavor::Clang).usesDepfile);
    CHECK_FALSE(DriverOf(Flavor::Cl).usesDepfile);
    CHECK(DriverOf(Flavor::Unknown).flavor == Flavor::Unknown);
}

TEST_CASE("DriverOf asks MSVC for its version the only way MSVC answers")
{
    // `cl` has no `--version`. Handed one it prints its banner, warns D9002,
    // errors D8003 and exits 2 -- and CompilerBanner requires a zero exit, so
    // every MSVC compiler fell through to the string `cl` and one toolset's object
    // was served to another toolset's compile (issue #195). An EMPTY row is what
    // fixes it: bare `cl` prints the same banner and exits 0.
    //
    // Asserted as `.empty()` rather than by comparing spans, because the fact under
    // test is that MSVC is asked with NO flags at all -- a row that grew a flag
    // would put every `cl` back on the fallback, silently.
    CHECK(DriverOf(Flavor::Cl).versionFlags.empty());

    // Every other driver, `clang-cl` included: it is clang's own option, not a
    // GNU-family one, and clang-cl exits 0 from it.
    for (auto const flavor: { Flavor::ClangCl, Flavor::Gcc, Flavor::Clang, Flavor::Unknown })
    {
        auto const flags = DriverOf(flavor).versionFlags;
        REQUIRE(flags.size() == 1);
        CHECK(flags.front() == "--version");
    }
}

TEST_CASE("PreprocessCommand asks each driver for its dependencies in one spelling")
{
    // The cache key must be a function of BOTH artefacts a hit reproduces. The
    // dependency set is captured on the preprocess run the launcher already makes
    // — measured at +1.5% on a 45 ms preprocess — rather than in a second probe.
    //
    // The build's own spelling is dropped and ours appended in its place, so the
    // set does not depend on whether the compile asked for `-MD`, `-MMD`, or for
    // no dependencies at all. There must be exactly one of each flag on the line:
    // a surviving `-MF` would send the probe's dependencies to the build's real
    // depfile, which a hit that is then discarded must not have touched.
    std::vector<std::string> const gnu { "g++", "-c", "a.cpp", "-o", "a.o", "-MMD", "-MF", "dep/a.d" };
    auto const gnuProbe = PreprocessCommand(Parse(gnu), gnu, "build/a.o.fcdep");

    CHECK(std::ranges::count(gnuProbe, "-MD") == 1);
    CHECK(std::ranges::count(gnuProbe, "-MF") == 1);
    CHECK_FALSE(std::ranges::contains(gnuProbe, "-MMD"));
    CHECK_FALSE(std::ranges::contains(gnuProbe, "dep/a.d"));
    // The destination must FOLLOW its flag, or the driver reads the next argument
    // as the depfile and the probe path as a second input file.
    auto const flag = std::ranges::find(gnuProbe, "-MF");
    REQUIRE(flag != gnuProbe.end());
    REQUIRE(std::next(flag) != gnuProbe.end());
    CHECK(*std::next(flag) == "build/a.o.fcdep");

    // MSVC drivers report on a stream instead, so they take the request but no
    // path — /showIncludes with a trailing path would be a stray input file.
    std::vector<std::string> const msvc { "cl.exe", "/c", "/showIncludes", "/Foout.obj", "a.cpp" };
    auto const msvcProbe = PreprocessCommand(Parse(msvc), msvc, "out.obj.fcdep");

    CHECK(std::ranges::count(msvcProbe, "/showIncludes") == 1);
    CHECK_FALSE(std::ranges::contains(msvcProbe, "out.obj.fcdep"));
    CHECK_FALSE(std::ranges::contains(msvcProbe, "-MF"));
}

TEST_CASE("PreprocessCommand omits the dependency probe when no path is given")
{
    // The path is what requests the probe. Without one the line is exactly what
    // it was before dependency capture existed, which is what lets the callers
    // that only want text (and every older test above) keep asking for it.
    std::vector<std::string> const gnu { "g++", "-c", "a.cpp", "-o", "a.o" };
    auto const pp = PreprocessCommand(Parse(gnu), gnu);

    CHECK_FALSE(std::ranges::contains(pp, "-MD"));
    CHECK_FALSE(std::ranges::contains(pp, "-MF"));

    std::vector<std::string> const msvc { "cl.exe", "/c", "/Foout.obj", "a.cpp" };
    CHECK_FALSE(std::ranges::contains(PreprocessCommand(Parse(msvc), msvc), "/showIncludes"));
}

TEST_CASE("PreprocessCommand sends MSVC preprocessed text to stdout, never to a file")
{
    // Regression guard, and the sharpest kind: a probe line carrying BOTH /EP and
    // /P is accepted by the compiler, exits 0, and writes the preprocessed text to
    // `<base>.i` — so the launcher hashed an empty stdout and every Windows key
    // carried no content from the source at all. An edited file then re-fetched the
    // object built from the old text. Direct mode masked it (its manifest hashes
    // the source's own bytes), so nothing failed until PACE_NO_DIRECT=1.
    //
    // /EP and /P are alternatives, not modifiers: /EP preprocesses to stdout, /P to
    // a file, and MSVC documents the pair as "to the file, without #line".
    for (auto const& compiler: { "cl.exe", "clang-cl.exe" })
    {
        std::vector<std::string> const argv { compiler, "/c", "/Foout.obj", "a.cpp" };
        auto const pp = PreprocessCommand(Parse(argv), argv);

        CHECK(std::ranges::contains(pp, "/E"));
        CHECK_FALSE(std::ranges::contains(pp, "/EP"));
        CHECK_FALSE(std::ranges::contains(pp, "/P"));
    }
}

// --- the one path-valued flag table ------------------------------------------

TEST_CASE("A path-valued flag's family is honoured, so /MT's dash spelling is not a depfile target")
{
    // The reason a flag row carries a driver family rather than being matched by
    // its introducer alone. `-MT` names a dependency target for a GNU driver and
    // selects the static multithreaded runtime for an MSVC one, and MSVC drivers
    // accept both introducers — so a row matched on `-` would make `cl -MT`
    // consume the next argument. Here that argument is the source file, and the
    // line would silently stop being cacheable.
    auto const msvc = Parse({ "cl.exe", "/c", "-MT", "a.cpp", "/Foa.obj" });
    CHECK(msvc.source == "a.cpp");
    CHECK(msvc.objPath == "a.obj");
    CHECK(msvc.ParsedOk());
    CHECK(msvc.depPath.empty());

    // ...while the GNU driver, whose family the row does belong to, still reads it.
    CHECK(Parse({ "g++", "-c", "a.cpp", "-o", "a.o", "-MF", "dep/a.d" }).depPath == "dep/a.d");
}

TEST_CASE("An MSVC driver reads the object output in every spelling it accepts")
{
    // `/Fo` and `-o` were two hand-written branches, and `-Fo` — which cl and
    // clang-cl both accept — was neither, so such a line parsed with no object
    // path and fell back to an uncached compile. All three are rows of one table
    // now, matched joined or separated by the same code.
    CHECK(Parse({ "cl.exe", "/c", R"(/Fob\a.obj)", "a.cpp" }).objPath == R"(b\a.obj)");
    CHECK(Parse({ "cl.exe", "/c", R"(-Fob\a.obj)", "a.cpp" }).objPath == R"(b\a.obj)");
    CHECK(Parse({ "cl.exe", "/c", "-o", R"(b\a.obj)", "a.cpp" }).objPath == R"(b\a.obj)");
    CHECK(Parse({ "clang-cl", "/c", R"(-Fo)", R"(b\a.obj)", "a.cpp" }).objPath == R"(b\a.obj)");
}

TEST_CASE("PreprocessCommand drops the object output in every spelling, from the shared table")
{
    // The drop list no longer spells `/Fo` or `-MF` itself; it drops every
    // path-valued flag whose role has no business on a preprocess line. So a
    // spelling added to that table is dropped by construction rather than by
    // someone remembering to add it here too — which is how `-Fo` used to reach
    // the probe line and ask a `/EP` run to write an object.
    for (auto const& flag: { R"(/Fob\a.obj)", R"(-Fob\a.obj)" })
    {
        INFO("flag: " << flag);
        std::vector<std::string> const argv { "cl.exe", "/c", flag, "a.cpp" };
        auto const pp = PreprocessCommand(Parse(argv), argv);
        CHECK_FALSE(std::ranges::contains(pp, flag));
        CHECK(std::ranges::contains(pp, "a.cpp"));
    }

    // An include directory is the one role that stays: the preprocessor needs it.
    std::vector<std::string> const gnu { "g++", "-c", "a.cpp", "-o", "a.o", "-Iinc", "-MF", "dep.d" };
    auto const pp = PreprocessCommand(Parse(gnu), gnu);
    CHECK(std::ranges::contains(pp, "-Iinc"));
    CHECK_FALSE(std::ranges::contains(pp, "dep.d"));
}

TEST_CASE("Every path-valued flag row is spelled with a known introducer")
{
    // The table drives matching by introducer, so a row whose spelling begins
    // with anything else could never match and would be dead configuration —
    // the mistake `header-state-v1` records: a thing declared with no work to do.
    for (PathValueFlag const& row: PathValueFlags())
    {
        INFO("row: " << row.spelling);
        REQUIRE_FALSE(row.spelling.empty());
        CHECK(IntroducersOf(row.families).contains(row.spelling.front()));
    }
}

// --- RemoteCompileArgs -------------------------------------------------------

TEST_CASE("RemoteCompileArgs keeps the flags that change generated code")
{
    // These are the whole point: -std, -O, -g, -W, -f and their kin decide what
    // the compiler emits, so an object compiled without them is not the object the
    // client asked for.
    std::vector<std::string> const argv { "g++", "-std=c++23", "-O2", "-g", "-Wall", "-fPIC", "-c", "a.cpp", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);
    for (auto const* kept: { "-std=c++23", "-O2", "-g", "-Wall", "-fPIC" })
    {
        INFO("flag " << kept);
        CHECK(std::ranges::find(remote, kept) != remote.end());
    }
}

TEST_CASE("A path-valued -D is dispatchable, and the macro leaves only the worker's line")
{
    // #1481. This project's own build passes `-DPACE_SOURCE_DIR="<abs>"`, and an
    // argument the dispatch walk does not recognise refuses the WHOLE command line --
    // correctly, since stripping an unknown one could change the generated code. The
    // result was that every translation unit compiled locally, with one stderr line each,
    // `dispatched 0` on the fleet page and no counter anywhere saying so. Any project
    // passing a source root, a config directory or a version string containing a slash
    // got the same silence.
    std::vector<std::string> const argv { "g++", "-std=c++23", "-DPACE_SOURCE_DIR=\"/mnt/d/pace\"", "-O2", "-c", "a.cpp",
                                          "-o",  "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    // **The regression**, and it is the `has_value` rather than anything below it: while
    // this was `unexpected`, every other assertion in this case was unreachable.
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);

    // Gone from the worker's line: the text it is handed is already expanded.
    CHECK(std::ranges::none_of(remote, [](std::string const& a) { return a.starts_with("-D"); }));

    // And the flags that DO decide generated code survived -- a fix that dropped too much
    // satisfies the assertion above and fails this one.
    for (auto const* kept: { "-std=c++23", "-O2" })
    {
        INFO("flag " << kept);
        CHECK(std::ranges::contains(remote, kept));
    }

    // **The other half, and not optional.** The definition must still reach the
    // PREPROCESS line: dropping it there compiles a different program and stores the
    // result under this program's key. A case asserting only the drop passes under
    // exactly that bug.
    auto const pp = PreprocessCommand(cmd, argv);
    CHECK(std::ranges::contains(pp, "-DPACE_SOURCE_DIR=\"/mnt/d/pace\""));
}

TEST_CASE("Both macro spellings leave the dispatched line, and an undefine is the same object")
{
    // `-U` rides the same table as `-D`, so a fix that dropped one and not the other would
    // pass every assertion written about `-D` alone.
    //
    // A bare `-D` owns the next argument, and the two ways of getting that wrong are
    // opposite: leaving the value behind hands the worker a lone `FOO=1` to open as an
    // input file, while eating a successor after a FUSED form drops a real flag. One
    // `skipUntil` decides both, so both are asserted.
    //
    // `-o a.o` is not decoration. `ParseCommand` requires an object output -- measured on
    // this branch, where an earlier version of this case omitted it and died on
    // `REQUIRE(cmd.ParsedOk())`. The cause looked like the separated `-D` spelling and was
    // not: a plain `g++ -Wall -c a.cpp` fails the same way, and the separated form parses
    // and dispatches perfectly well once the output is named.
    std::vector<std::string> const fused { "g++", "-DFOO=1", "-UBAR", "-Wall", "-c", "a.cpp", "-o", "a.o" };
    std::vector<std::string> const separated { "g++", "-D", "FOO=1", "-U", "BAR", "-Wall", "-c", "a.cpp", "-o", "a.o" };

    for (auto const& argv: std::array { fused, separated })
    {
        INFO("argv[1] " << argv[1]);
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        REQUIRE(cmd.ParsedOk());

        auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
        REQUIRE(parsed.has_value());
        auto const remote = Unwrap(parsed);

        // Nothing macro-shaped survives, in either spelling, and neither does a stranded
        // value.
        CHECK(std::ranges::none_of(remote, [](std::string const& a) {
            return a.starts_with("-D") || a.starts_with("-U") || a == "FOO=1" || a == "BAR";
        }));

        // The flag AFTER the macros is the one a mis-counted skip would eat.
        CHECK(std::ranges::contains(remote, "-Wall"));

        // And they still reach the PREPROCESS line, where they decide the program. Asserted
        // for both spellings, because the preprocess line forwards them untouched and a
        // change that started dropping them there would compile a different program and
        // store the result under this program's key.
        auto const pp = PreprocessCommand(cmd, argv);
        CHECK(std::ranges::contains(pp, argv[1]));
    }
}

TEST_CASE("cc and c++ are classified by what the driver says, not by what it is called")
{
    // `cc` and `c++` name a policy, not a product. On macOS `/usr/bin/c++` is Apple
    // clang and is CMake's default C++ compiler, so the spelling a build system uses
    // most is the one that says least -- and by name it landed in the gcc row, which
    // is now the row deciding how a target is found and whether it can be stated.
    CHECK(ClassifyCompiler("c++") == Flavor::Gcc);
    CHECK(ClassifyCompilerFromBanner(Flavor::Gcc, "Apple clang version 17.0.0 (clang-1700.0.13.3)") == Flavor::Clang);
    CHECK(ClassifyCompilerFromBanner(Flavor::Gcc, "Ubuntu clang version 20.1.2 (0ubuntu1~24.04.3)") == Flavor::Clang);

    // A real GCC keeps its row.
    CHECK(ClassifyCompilerFromBanner(Flavor::Gcc, "g++ (Ubuntu 14.2.0-4ubuntu2~24.04.1) 14.2.0") == Flavor::Gcc);
}

TEST_CASE("An unrecognised banner leaves the name-based guess standing")
{
    // The correction runs in ONE direction, on positive evidence only. Seeing
    // `clang version` is proof; not seeing it is not proof of the opposite, because
    // a driver that could not be RUN falls back to its own basename. Demoting on
    // absence would put a real clang++ whose --version failed into the gcc row --
    // unversioned target, no pin, on a driver whose name said exactly what it was.
    CHECK(ClassifyCompilerFromBanner(Flavor::Clang, "clang++") == Flavor::Clang);
    CHECK(ClassifyCompilerFromBanner(Flavor::Gcc, "cc") == Flavor::Gcc);

    // GCC has no marker as reliable as clang's -- vanilla prints `(GCC)`, Ubuntu
    // prints `(Ubuntu 14.2.0-...)` -- so nothing here tries to prove it.
    CHECK(ClassifyCompilerFromBanner(Flavor::Clang, "g++ (GCC) 14.2.0") == Flavor::Clang);
}

TEST_CASE("A banner cannot reclassify clang-cl, because it does not distinguish it")
{
    // `clang-cl --version` prints `clang version ...`, byte for byte what plain
    // clang prints. The NAME is the only thing separating the two drivers, so a
    // banner test here would collapse clang-cl into clang and take its `/`-spelled
    // command line, its `/EP` preprocess and its MSVC-preprocessed-input flags with
    // it.
    CHECK(ClassifyCompilerFromBanner(Flavor::ClangCl, "clang version 22.1.3") == Flavor::ClangCl);
    CHECK(ClassifyCompilerFromBanner(Flavor::Cl, "clang version 22.1.3") == Flavor::Cl);
    CHECK(ClassifyCompilerFromBanner(Flavor::Unknown, "clang version 22.1.3") == Flavor::Unknown);
}

TEST_CASE("The gcc and clang rows differ in nothing but how a target is discovered")
{
    // What makes correcting the flavour AFTER the command line was parsed safe: the
    // parse read this row, and every column it read is the same in both. Only the
    // target columns may move. If this ever fails, the correction in main.cpp has to
    // move above ParseCommand instead of beside the banner.
    auto const& gcc = DriverOf(Flavor::Gcc);
    auto const& clang = DriverOf(Flavor::Clang);

    CHECK(gcc.family == clang.family);
    CHECK(gcc.preprocessFlags.data() == clang.preprocessFlags.data());
    CHECK(gcc.dispatchPreprocessFlags.data() == clang.dispatchPreprocessFlags.data());
    CHECK(gcc.preprocessedInput.data() == clang.preprocessedInput.data());
    CHECK(gcc.preprocessDropFlags.data() == clang.preprocessDropFlags.data());
    CHECK(gcc.probeDropFlags.data() == clang.probeDropFlags.data());
    CHECK(gcc.dependencyProbeFlags.data() == clang.dependencyProbeFlags.data());
    CHECK(gcc.usesDepfile == clang.usesDepfile);
    CHECK(gcc.includeDiscovery == clang.includeDiscovery);
    CHECK(gcc.includeProbeFlags.data() == clang.includeProbeFlags.data());
    CHECK(gcc.targetProbeFlags.data() == clang.targetProbeFlags.data());

    // The one column that is allowed to differ, and does.
    CHECK(gcc.targetDiscovery != clang.targetDiscovery);
}

TEST_CASE("gcc is identified but never pinned, because it has no --target")
{
    // Discovering and stating are separate questions. gcc's target belongs in the
    // cache key -- one g++ version string covers x86_64 and aarch64 alike -- and
    // must never reach a dispatched command line, where the driver would reject the
    // flag and fail the compile outright.
    CHECK(TargetPinPrefixFor(TargetDiscovery::GnuTargetLine).empty());
    CHECK(TargetPinPrefixFor(TargetDiscovery::ClangDriverLine) == "--target=");
    CHECK(TargetPinPrefixFor(TargetDiscovery::None).empty());

    std::vector<std::string> const argv { "g++", "-c", "-O2", "a.cpp", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, "x86_64-linux-gnu");

    REQUIRE(parsed.has_value());
    CHECK(std::ranges::none_of(*parsed, [](std::string const& a) { return a.starts_with("--target"); }));
}

TEST_CASE("RemoteCompileArgs states the client's target so the worker cannot pick its own")
{
    std::vector<std::string> const argv { "clang-cl", "/c", "/O2", "a.cpp", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);

    auto const parsed = RemoteCompileArgs(cmd, argv, "x86_64-pc-windows-msvc19.51.36252");

    REQUIRE(parsed.has_value());
    // FIRST, before anything the build said for itself. What it states is the
    // DEFAULT the client's own driver would have used, so a build's own
    // `--target=` or `-m32` comes later on the line and still wins -- which is
    // exactly what happens when the same line is compiled locally.
    REQUIRE_FALSE(parsed->empty());
    CHECK(parsed->front() == "--target=x86_64-pc-windows-msvc19.51.36252");

    // Fused, not two arguments: clang-cl rejects `--target x` and accepts
    // `--target=x`, so one spelling covers both drivers.
    CHECK(std::ranges::count_if(*parsed, [](std::string const& a) { return a.starts_with("--target"); }) == 1);
}

TEST_CASE("RemoteCompileArgs states nothing when there is no target to state")
{
    // `cl` has no `--target`: which code generator runs is decided by WHICH cl.exe
    // is invoked. A caller handing it a triple anyway must not put one on the line,
    // because the driver would refuse the argument and the whole compile with it.
    std::vector<std::string> const argv { "cl", "/c", "a.cpp", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);

    auto const parsed = RemoteCompileArgs(cmd, argv, "x86_64-pc-windows-msvc19.51.36252");

    REQUIRE(parsed.has_value());
    CHECK(std::ranges::none_of(*parsed, [](std::string const& a) { return a.starts_with("--target"); }));
}

TEST_CASE("An empty triple leaves the dispatched line exactly as it was")
{
    // The probe fails open, so empty is an answer this receives in practice: a
    // driver that would not say, or one with nothing to say. It must cost nothing.
    std::vector<std::string> const argv { "clang-cl", "/c", "/O2", "a.cpp", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);

    auto const pinned = RemoteCompileArgs(cmd, argv, "x86_64-pc-windows-msvc19.33.0");
    auto const bare = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});

    REQUIRE(pinned.has_value());
    REQUIRE(bare.has_value());
    REQUIRE(pinned->size() == bare->size() + 1);
    CHECK(std::ranges::equal(std::next(pinned->begin()), pinned->end(), bare->begin(), bare->end()));
}

TEST_CASE("A build that names its own target still wins over the stated default")
{
    // The pin goes first precisely so this holds. Overriding a target the build
    // asked for would be a wrong object rather than a failed one, and the two are
    // not comparable: one fails the link, the other is cached and shipped.
    std::vector<std::string> const argv { "clang-cl", "/c", "--target=aarch64-pc-windows-msvc", "a.cpp", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);

    auto const parsed = RemoteCompileArgs(cmd, argv, "x86_64-pc-windows-msvc19.51.36252");

    REQUIRE(parsed.has_value());
    auto const stated = std::ranges::find(*parsed, "--target=x86_64-pc-windows-msvc19.51.36252");
    auto const built = std::ranges::find(*parsed, "--target=aarch64-pc-windows-msvc");
    REQUIRE(stated != parsed->end());
    REQUIRE(built != parsed->end());
    // The driver takes the last one, so the build's must come after ours.
    CHECK(stated < built);
}

TEST_CASE("RemoteCompileArgs drops the source, the output and the compile marker")
{
    // The worker compiles preprocessed text from a file of its own, into a path
    // only it knows, and adds its own -c.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-o", "build/a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);
    CHECK(std::ranges::find(remote, "a.cpp") == remote.end());
    CHECK(std::ranges::find(remote, "build/a.o") == remote.end());
    CHECK(std::ranges::find(remote, "-o") == remote.end());
    CHECK(std::ranges::find(remote, "-c") == remote.end());
    CHECK(std::ranges::find(remote, "g++") == remote.end());
}

TEST_CASE("RemoteCompileArgs drops include directories in both spellings")
{
    // The difference between this list and the preprocess line's: the probe still
    // needs -I because it is resolving headers; the worker must NOT have it,
    // because the headers are already inlined and the path names nothing there.
    std::vector<std::string> const argv { "g++", "-Iinc", "-I", "other", "-O2", "-c", "a.cpp", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);
    for (auto const* gone: { "-Iinc", "-I", "other" })
    {
        INFO("argument " << gone);
        CHECK(std::ranges::find(remote, gone) == remote.end());
    }
    CHECK(std::ranges::find(remote, "-O2") != remote.end());
}

TEST_CASE("RemoteCompileArgs refuses a command line it cannot fully account for")
{
    // PathValueFlags() does not know -isysroot, --sysroot, -B, -specs= or -fplugin=,
    // and it should not have to: it exists to answer questions about the cache key.
    // (`-isystem` used to head this list; it is a header-search directory the dispatch
    // preprocess resolves, and is dropped from the worker's line since #1661.)
    // Several of those point a compiler at an EXECUTABLE. Dropping them silently
    // would change the generated code; sending them would hand a client the ability
    // to make a worker read or run a file of its choosing. Refusing costs one local
    // compile, which is the only one of the three that is not a defect.
    auto const refuses = [](std::vector<std::string> const& argv) {
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        return !RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {}).has_value();
    };

    CHECK(refuses({ "g++", "-isysroot", "/opt/sdk", "-c", "a.cpp", "-o", "a.o" }));
    CHECK(refuses({ "g++", "-B/opt/bin", "-c", "a.cpp", "-o", "a.o" }));
    CHECK(refuses({ "g++", "--sysroot=/opt/sysroot", "-c", "a.cpp", "-o", "a.o" }));
    CHECK(refuses({ "g++", "-fplugin=/tmp/evil.so", "-c", "a.cpp", "-o", "a.o" }));
    CHECK(refuses({ "g++", "-specs=/tmp/specs", "-c", "a.cpp", "-o", "a.o" }));
    // A response file names a path with no separator at all when it sits in the
    // working directory, so it is called out on its own.
    CHECK(refuses({ "g++", "@args.rsp", "-c", "a.cpp", "-o", "a.o" }));
    // A DEFINE whose value holds a path is NOT refused, and these two assertions used to
    // say the opposite. The comment above them read "over-strict, and deliberately: the
    // cost is a local compile" -- and that trade was mis-stated, which is the whole of
    // #1481. The cost is not one local compile: a project passing a path-valued `-D`
    // anywhere gets NO dispatch for ANY translation unit, silently, one stderr line each,
    // with no counter to read. This repository is such a project
    // (`-DPACE_SOURCE_DIR`), so its own build reached its own fleet never.
    //
    // A macro is safe to drop where `-isystem` and `-fplugin=` above are not, and the
    // difference is not strictness: dispatch sends PREPROCESSED text, so a definition has
    // already been expanded on the client and the worker cannot open anything through it.
    // The flags above point a compiler at a file or an executable it would still read.
    CHECK_FALSE(refuses({ "g++", "-DCONFIG=\"/etc/app.conf\"", "-c", "a.cpp", "-o", "a.o" }));
    CHECK_FALSE(refuses({ "cl", "/DCONFIG=C:\\app\\x.conf", "/c", "a.cpp", "/Foa.obj" }));

    // The property the `/D` assertion used to carry is still worth holding, so it moves to
    // a `/`-led option that is genuinely unaccounted for: the introducer is skipped before
    // the separator is looked for, so an MSVC compile is not refused wholesale for spelling
    // its options with `/` -- but a separator inside an option nothing recognises still
    // refuses. `/AI` names a `#using` directory, is in neither table, and the worker would
    // have to open it. (`/FI` was this case until #1666 made a forced include a row: the
    // dispatch preprocess inlines it.)
    CHECK(refuses({ "cl", "/AIC:\\meta", "/c", "a.cpp", "/Foa.obj" }));
    CHECK_FALSE(refuses({ "cl", "/std:c++20", "/O2", "/EHsc", "/c", "a.cpp", "/Foa.obj" }));
}

TEST_CASE("The GNU header-search flags leave the worker's line and stay on the preprocess lines", "[dispatch]")
{
    // #1661's acceptance. CMake writes `-isystem <dir>` for every SYSTEM include
    // directory, and the line was refused on the directory. They decide where the
    // PREPROCESSOR looks, and the dispatch preprocess has already looked.
    std::vector<std::string> const argv {
        "g++",
        "-O2",
        "-isystem",
        "/deps/glaze/include",
        "-isystem/deps/fmt/include",
        "-iquote",
        "quoted",
        "-idirafter",
        "/after",
        "-isystem-after",
        "/late",
        "-Wall",
        "-c",
        "a.cpp",
        "-o",
        "a.o",
    };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const remote = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    INFO("refused: " << remote.error_or(""));
    REQUIRE(remote.has_value());
    for (auto const* gone: { "-isystem",
                             "/deps/glaze/include",
                             "-isystem/deps/fmt/include",
                             "-iquote",
                             "quoted",
                             "-idirafter",
                             "/after",
                             "-isystem-after",
                             "/late" })
    {
        INFO("argument " << gone);
        CHECK_FALSE(std::ranges::contains(*remote, gone));
    }
    // The control: the code-generation flags around them travel.
    CHECK(std::ranges::contains(*remote, "-O2"));
    CHECK(std::ranges::contains(*remote, "-Wall"));

    // And both preprocess lines keep every one, value included: the key and the
    // dispatched text are still what these directories make them.
    for (auto const& line: { PreprocessCommand(cmd, argv), DispatchPreprocessCommand(cmd, argv) })
        for (auto const* kept: { "-isystem",
                                 "/deps/glaze/include",
                                 "-isystem/deps/fmt/include",
                                 "-iquote",
                                 "quoted",
                                 "-idirafter",
                                 "/after",
                                 "-isystem-after",
                                 "/late" })
        {
            INFO("argument " << kept);
            CHECK(std::ranges::contains(line, kept));
        }
}

TEST_CASE("A forced include leaves the worker's line and stays on the preprocess lines", "[dispatch]")
{
    // #1666's acceptance: Lastrada's DBUpd builds with `/FIpch.h` (PCH off), and every
    // such unit was refused before the lease. The dispatch preprocess inlines the
    // header, so the worker has nothing left to read.
    struct Line
    {
        std::vector<std::string> argv;
        std::vector<std::string_view> gone;
    };
    std::vector<Line> const lines {
        { .argv = { "cl", "/FIpch.h", "/EHsc", "/c", "a.cpp", "/Foa.obj" }, .gone = { "/FIpch.h" } },
        { .argv = { "cl", "/FI", "pch.h", "/EHsc", "/c", "a.cpp", "/Foa.obj" }, .gone = { "/FI", "pch.h" } },
        { .argv = { "clang-cl", "-FIpch.h", "/EHsc", "/c", "a.cpp", "/Foa.obj" }, .gone = { "-FIpch.h" } },
        { .argv = { "g++", "-include", "config.h", "-O2", "-c", "a.cpp", "-o", "a.o" }, .gone = { "-include", "config.h" } },
        { .argv = { "g++", "-includeconfig.h", "-O2", "-c", "a.cpp", "-o", "a.o" }, .gone = { "-includeconfig.h" } },
    };
    for (auto const& [argv, gone]: lines)
    {
        INFO("line starting " << argv.front() << ' ' << argv[1]);
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        REQUIRE(cmd.ParsedOk());
        auto const remote = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
        INFO("refused: " << remote.error_or(""));
        REQUIRE(remote.has_value());
        for (auto const argument: gone)
        {
            INFO("argument " << argument);
            CHECK_FALSE(std::ranges::contains(*remote, argument));
            CHECK(std::ranges::contains(PreprocessCommand(cmd, argv), argument));
            CHECK(std::ranges::contains(DispatchPreprocessCommand(cmd, argv), argument));
        }
        CHECK(std::ranges::contains(*remote, argv.front().starts_with("g++") ? "-O2" : "/EHsc"));
    }
}

TEST_CASE("A precompiled header is still never dispatched beside a forced include", "[dispatch]")
{
    // The PCH rule is untouched by #1666. `-include-pch` is the reader, a longer
    // spelling than `-include`, and it must not be read as a forced include named
    // `-pch`: no preprocess inlines a precompiled header.
    std::vector<std::string> const gnu { "clang++", "-include-pch", "pch.h.pch", "-c", "a.cpp", "-o", "a.o" };
    auto const gnuCmd = ParseCommand(gnu, SlashArguments::OptionsOnly);
    REQUIRE(gnuCmd.ParsedOk());
    auto const refused = RemoteCompileArgs(gnuCmd, gnu, /*targetTriple=*/ {});
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().contains("-include-pch"));
    CHECK(refused.error().contains("precompiled header"));
    // It stays on the key's preprocess line, as it always did.
    CHECK(std::ranges::contains(PreprocessCommand(gnuCmd, gnu), "-include-pch"));

    // clang-cl's `/Yu` is cacheable, and with a forced include beside it the include
    // leaves the line while `/Yu` stays on it -- where the launcher's pre-lease check
    // refuses it by the `Y` row before anything is asked of the fleet.
    std::vector<std::string> const clangCl { "clang-cl", "/FIpch.h", "/Yupch.h", "/c", "a.cpp", "/Foa.obj" };
    auto const clangClCmd = ParseCommand(clangCl, SlashArguments::OptionsOnly);
    REQUIRE(clangClCmd.ParsedOk());
    auto const remote = RemoteCompileArgs(clangClCmd, clangCl, /*targetTriple=*/ {});
    REQUIRE(remote.has_value());
    CHECK_FALSE(std::ranges::contains(*remote, "/FIpch.h"));
    REQUIRE(std::ranges::contains(*remote, "/Yupch.h"));
    CHECK(FindDeniedArgument("/Yupch.h", DriverFamily::Msvc) != nullptr);
    // `/Fp` likewise travels to that check and is refused by its row.
    CHECK(FindDeniedArgument("/Fppch.pch", DriverFamily::Msvc) != nullptr);
}

TEST_CASE("The dispatch preprocess keeps warnings-as-errors, where the key probe drops it", "[dispatch][msvc]")
{
    // #1665's naive fix is refused on purpose, and this pins the refusal. A
    // preprocessor-phase warning is resolved in the dispatch preprocess and never
    // reaches the worker's text, so dropping `/WX` there would let an UNSILENCED one
    // pass on the fleet where the local compile fails (measured; see the declaration).
    std::vector<std::string> const argv { "cl", "/W4", "/WX", "/WX-", "/EHsc", "/c", "a.cpp", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());
    auto const dispatch = DispatchPreprocessCommand(cmd, argv);
    REQUIRE(std::ranges::contains(dispatch, "/WX"));
    auto const remote = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(remote.has_value());
    CHECK(std::ranges::contains(*remote, "/WX"));
    // The control: the key probe drops it, and keeps `/WX-`, which is not a prefix match.
    auto const probe = PreprocessCommand(cmd, argv);
    CHECK_FALSE(std::ranges::contains(probe, "/WX"));
    CHECK(std::ranges::contains(probe, "/WX-"));
}

TEST_CASE("clang-cl dispatches include-rewritten text and cl does not", "[dispatch][msvc][1719]")
{
    // #1719: plain `/E` drops clang's system-header macro context, so a warning clang
    // suppresses there fired on the worker under `/WX`. clang-cl inlines the includes and
    // leaves the macros; `cl` has no such mode and keeps `/E`.
    std::vector<std::string> const clangCl { "clang-cl", "/W3", "/WX", "/c", "a.cpp", "/Foa.obj" };
    auto const clangClLine = DispatchPreprocessCommand(ParseCommand(clangCl, SlashArguments::OptionsOnly), clangCl);
    CHECK(std::ranges::contains(clangClLine, "/E"));
    CHECK(std::ranges::contains(clangClLine, "/clang:-frewrite-includes"));

    std::vector<std::string> const cl { "cl", "/W3", "/WX", "/c", "a.cpp", "/Foa.obj" };
    auto const clLine = DispatchPreprocessCommand(ParseCommand(cl, SlashArguments::OptionsOnly), cl);
    CHECK(std::ranges::contains(clLine, "/E"));
    CHECK_FALSE(std::ranges::contains(clLine, "/clang:-frewrite-includes"));

    // The worker is still told its language and nothing else changes on ITS line: `/TP`, no
    // macro switch (#1481), which is why the prologue below exists.
    std::vector<std::string> const withMacros { "clang-cl", "/DA=1", "/c", "a.cpp", "/Foa.obj" };
    auto const remote =
        RemoteCompileArgs(ParseCommand(withMacros, SlashArguments::OptionsOnly), withMacros, /*targetTriple=*/ {});
    REQUIRE(remote.has_value());
    CHECK(std::ranges::contains(*remote, "/TP"));
    CHECK_FALSE(std::ranges::contains(*remote, "/DA=1"));
}

TEST_CASE("clang-cl's dispatched text carries every macro switch as a directive, in order", "[dispatch][msvc][1719]")
{
    // The definitions a worker compiling unexpanded text needs, and the spellings a driver
    // accepts: bare (= 1), `=`, MSVC's `#` for `=`, an empty value, separated, `/U`, and a
    // pass-through. Order is the command line's, which is how the driver applies them.
    std::vector<std::string> const argv { "clang-cl", "/DA", "-DB=2",        "/DC#3", "/DD=",  "/D",
                                          "E=5",      "/UF", "-clang:-DG=7", "/c",    "a.cpp", "/Foa.obj" };
    auto const prologue = DispatchedMacroPrologue(ParseCommand(argv, SlashArguments::OptionsOnly), argv);
    REQUIRE(prologue.has_value());
    CHECK(*prologue == "#define A 1\n#define B 2\n#define C 3\n#define D \n#define E 5\n#undef F\n#define G 7\n");
}

TEST_CASE("A driver whose dispatched text is expanded needs no prologue", "[dispatch][1719]")
{
    // The control: `cl` and the GNU drivers expand every macro on the client, and a definition
    // reaching their worker would be applied twice (#1481).
    for (std::vector<std::string> const& argv: { std::vector<std::string> { "cl", "/DA=1", "/c", "a.cpp", "/Foa.obj" },
                                                 std::vector<std::string> { "g++", "-DA=1", "-c", "a.cpp", "-o", "a.o" } })
    {
        auto const prologue = DispatchedMacroPrologue(ParseCommand(argv, SlashArguments::OptionsOnly), argv);
        REQUIRE(prologue.has_value());
        CHECK(prologue->empty());
    }
}

TEST_CASE("A separated pass-through macro switch cannot be written as a directive", "[dispatch][msvc][1719]")
{
    // Its value is the next PASS-THROUGH anywhere on the line, not the next argument.
    std::vector<std::string> const argv { "clang-cl", "-clang:-D", "/O2", "-clang:FOO=3", "/c", "a.cpp", "/Foa.obj" };
    CHECK_FALSE(DispatchedMacroPrologue(ParseCommand(argv, SlashArguments::OptionsOnly), argv).has_value());
}

TEST_CASE("A failed preprocess is described by its exit and its first error line", "[dispatch]")
{
    // `cl` echoes the source name first, which says nothing; the error line is the one
    // that let #1665 be read without a manual re-run.
    std::string_view const cl = "s.cpp\r\n"
                                "s.cpp(3): error C2220: the following warning is treated as an error\r\n"
                                "s.cpp(3): warning C4005: 'TRACE': macro redefinition\r\n";
    REQUIRE(DescribeFailedPreprocess(2, cl)
            == "exit 2: s.cpp(3): error C2220: the following warning is treated as an error");
    CHECK(DescribeFailedPreprocess(1, "a.cpp:3:9: error: 'x.h' file not found\n")
          == "exit 1: a.cpp:3:9: error: 'x.h' file not found");
    // No error line at all: the first non-empty line, and with nothing written, the exit alone.
    CHECK(DescribeFailedPreprocess(3, "\nsomething odd\n") == "exit 3: something odd");
    CHECK(DescribeFailedPreprocess(4, "") == "exit 4");
    // It is text a compiler wrote reaching a log, so it is reduced and capped.
    CHECK(DescribeFailedPreprocess(2, std::string(500, 'x') + " error: y").size() < 120);
}

TEST_CASE("RemoteCompileArgs drops a separated flag together with its value")
{
    // The failure this rejects is a stray bare value: dropping `-MF` but keeping
    // `dep.d` would hand the worker a filename it would treat as a second source.
    std::vector<std::string> const argv { "g++", "-MF", "dep.d", "-O2", "-c", "a.cpp", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);
    CHECK(std::ranges::find(remote, "dep.d") == remote.end());
    CHECK(std::ranges::find(remote, "-MF") == remote.end());
    CHECK(std::ranges::find(remote, "-O2") != remote.end());
}

TEST_CASE("RemoteCompileArgs leaves nothing that names a path")
{
    // The security-relevant property, stated as an assertion rather than a hope:
    // every argument naming a filesystem path is removed, so nothing in this list
    // can make the worker read or write somewhere of the client's choosing. The
    // worker separately refuses to take its COMPILER from the client.
    std::vector<std::string> const argv { "clang++", "-Isecret", "-o",  "/etc/passwd", "-MF",  "/tmp/x.d",
                                          "-MT",     "target",   "-O2", "-c",          "a.cpp" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);

    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);
    for (auto const& arg: remote)
    {
        INFO("surviving argument: " << arg);
        CHECK_FALSE(arg.contains('/'));
        CHECK_FALSE(arg.contains('\\'));
        CHECK_FALSE(arg.starts_with('@'));
    }
}

TEST_CASE("RemoteCompileArgs drops the MSVC spellings too")
{
    std::vector<std::string> const argv { "cl", "/std:c++20", "/O2", "/Iinc", "/Foa.obj", "/c", "a.cpp" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);
    CHECK(std::ranges::find(remote, "/std:c++20") != remote.end());
    CHECK(std::ranges::find(remote, "/O2") != remote.end());
    CHECK(std::ranges::find(remote, "/Iinc") == remote.end());
    CHECK(std::ranges::find(remote, "/c") == remote.end());
    CHECK(std::ranges::find(remote, "a.cpp") == remote.end());
}

// --- preprocessing for a remote compile --------------------------------------

TEST_CASE("The dispatch preprocess keeps line markers, as the key's now does")
{
    // Both runs keep them now: a worker's because they tell the compiler which lines came
    // from a system header, the key's because they carry the line structure -- which the
    // key keeps while `KeyedPreprocessedText` drops the paths.
    std::vector<std::string> const argv { "g++", "-O2", "-c", "a.cpp", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const forKey = PreprocessCommand(cmd, argv);
    auto const forWorker = DispatchPreprocessCommand(cmd, argv);

    CHECK(std::ranges::find(forKey, "-P") == forKey.end());
    CHECK(std::ranges::find(forWorker, "-P") == forWorker.end());
    CHECK(std::ranges::find(forWorker, "-E") != forWorker.end());
    // The source still has to be there, or the run preprocesses nothing.
    CHECK(std::ranges::find(forWorker, "a.cpp") != forWorker.end());
    // ...and the object output must not, or the run writes one.
    CHECK(std::ranges::find(forWorker, "-o") == forWorker.end());
}

TEST_CASE("The dispatch preprocess asks for no dependency reporting")
{
    // The key's probe already reported them. Asking again would make this run write
    // a depfile the caller has no use for -- and, worse, over the build's own.
    std::vector<std::string> const argv { "g++", "-MD", "-MF", "dep.d", "-c", "a.cpp", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const forWorker = DispatchPreprocessCommand(cmd, argv);

    CHECK(std::ranges::find(forWorker, "-MD") == forWorker.end());
    CHECK(std::ranges::find(forWorker, "-MF") == forWorker.end());
    CHECK(std::ranges::find(forWorker, "dep.d") == forWorker.end());
}

TEST_CASE("A remote compile is told its input is already preprocessed")
{
    // Keeping the markers fixes system-header warnings and immediately creates a
    // second problem: under -pedantic the markers themselves are a GNU extension,
    // so clang reports -Wgnu-line-marker and -Werror turns that into a failed
    // compile. Naming the language as preprocessed output is what makes the driver
    // expect them -- the same thing ccache and distcc do. Verified end to end:
    // -Wall -Wextra -pedantic -Werror dispatches and returns a byte-identical
    // object, where before it failed and was retried locally.
    std::vector<std::string> const argv { "g++", "-O2", "-c", "a.cpp", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);

    auto const x = std::ranges::find(remote, "-x");
    REQUIRE(x != remote.end());
    REQUIRE(std::next(x) != remote.end());
    CHECK(*std::next(x) == "c++-cpp-output");
}

TEST_CASE("A C source is told the C preprocessed language, not the C++ one")
{
    // `c++-cpp-output` on a C translation unit compiles it as C++, which changes
    // overload resolution, name mangling and what even parses.
    std::vector<std::string> const argv { "gcc", "-O2", "-c", "a.c", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);

    auto const x = std::ranges::find(remote, "-x");
    REQUIRE(x != remote.end());
    CHECK(*std::next(x) == "cpp-output");
}

TEST_CASE("An MSVC remote compile is told its language too, in MSVC's own spelling")
{
    // This used to append nothing, on the reasoning that `/E` emits standard #line
    // and so there is nothing to tell -- true about the MARKERS, and it left the
    // LANGUAGE unstated. The worker writes its scratch file as `tu.cpp` and MSVC
    // reads the language off that extension, so a dispatched `.c` came back
    // compiled as C++: a failed remote compile where C is not valid C++, and an
    // object with C++ mangling under the C key where it is.
    std::vector<std::string> const argv { "cl", "/O2", "/c", "a.cpp", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);

    // Appended LAST, so it overrides a `/TC` the build itself passed.
    REQUIRE_FALSE(remote.empty());
    CHECK(remote.back() == "/TP");
    // And still no GNU spelling, which the driver would reject outright.
    CHECK(std::ranges::find(remote, "-x") == remote.end());
}

TEST_CASE("An MSVC C translation unit is told /TC")
{
    std::vector<std::string> const argv { "cl", "/O2", "/c", "a.c", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);

    REQUIRE_FALSE(remote.empty());
    CHECK(remote.back() == "/TC");
}

TEST_CASE("A language the driver has no spelling for is refused, and says so")
{
    // Objective-C is a GNU-driver language: an MSVC driver compiles no such thing,
    // so there is no flag that would make this work and sending it anyway is how a
    // job comes back compiled as something else.
    std::vector<std::string> const argv { "cl", "/c", "a.m", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE_FALSE(parsed.has_value());
    CHECK(parsed.error().contains("Objective-C"));

    // The same source IS dispatchable to a GNU driver.
    std::vector<std::string> const gnu { "clang", "-c", "a.m", "-o", "a.o" };
    auto const gnuCmd = ParseCommand(gnu, SlashArguments::OptionsOnly);
    auto const gnuParsed = RemoteCompileArgs(gnuCmd, gnu, /*targetTriple=*/ {});
    REQUIRE(gnuParsed.has_value());
    CHECK(Unwrap(gnuParsed).back() == "objective-c-cpp-output");
}

TEST_CASE("An extension whose language depends on the driver is never guessed at")
{
    // `.C` is C++ to a GNU driver and C to an MSVC one, so the extension does not
    // answer the question and a guess would hand a worker the wrong language.
    std::vector<std::string> const argv { "g++", "-c", "a.C", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE_FALSE(parsed.has_value());
    CHECK(parsed.error().contains("a.C"));
}

TEST_CASE("A compile that writes a second artefact is not cacheable")
{
    // What a hit reproduces is the object and the dependency record, so a compile
    // that also writes a BMI or a precompiled header cannot be replayed: the second
    // artefact is afterwards missing, which fails loudly, or left over from a
    // previous build, which does not.
    //
    // Every spelling here is the FUSED one, deliberately -- that is how a build
    // writes them, and matching only the bare form would have caught the shape
    // nobody uses.
    for (auto const& argv: { std::vector<std::string> { "cl", "/c", "/Ycpch.h", "a.cpp", "/Foa.obj" },
                             std::vector<std::string> { "cl", "/c", "/interface", "a.cpp", "/Foa.obj" },
                             std::vector<std::string> { "cl", "/c", "/ifcOutputa.ifc", "a.cpp", "/Foa.obj" },
                             std::vector<std::string> { "clang++", "-c", "-fmodule-output=a.pcm", "a.cpp", "-o", "a.o" } })
    {
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        INFO("flag: " << argv[2]);
        CHECK(cmd.sideArtefact);
        CHECK_FALSE(cmd.ParsedOk());
    }

    // And an ordinary compile is untouched.
    for (auto const& argv: { std::vector<std::string> { "cl", "/c", "/O2", "a.cpp", "/Foa.obj" },
                             std::vector<std::string> { "g++", "-c", "-O2", "a.cpp", "-o", "a.o" } })
    {
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        INFO("flag: " << argv[2]);
        CHECK_FALSE(cmd.sideArtefact);
        CHECK(cmd.ParsedOk());
    }
}

TEST_CASE("A compile that reads a module interface is neither cached nor dispatched", "[launcher][1802]")
{
    // #1802: a translation unit that `import`s a module reads its BMI, which neither the
    // preprocessed text (it keeps `import m;` verbatim) nor clang's depfile names. Keyed, the
    // consumer was served the object built against the OLD interface, with exit 0.
    struct Row
    {
        std::vector<std::string> argv;
        std::string_view flag; ///< The argument a worker must refuse as well.
    };
    auto const rows = std::to_array<Row>({
        { .argv = { "clang++", "-std=c++20", "-fmodule-file=m=m.pcm", "-c", "a.cpp", "-o", "a.o" },
          .flag = "-fmodule-file=m=m.pcm" },
        { .argv = { "clang++", "-std=c++20", "-fmodule-file=m.pcm", "-c", "a.cpp", "-o", "a.o" },
          .flag = "-fmodule-file=m.pcm" },
        { .argv = { "clang++", "-std=c++20", "-fprebuilt-module-path=build", "-c", "a.cpp", "-o", "a.o" },
          .flag = "-fprebuilt-module-path=build" },
        // `-Xclang` hands clang's frontend the next argument, which is examined on its own.
        { .argv = { "clang++", "-Xclang", "-fmodule-file=m=m.pcm", "-c", "a.cpp", "-o", "a.o" },
          .flag = "-fmodule-file=m=m.pcm" },
        { .argv = { "clang++", "-fmodules", "-c", "a.cpp", "-o", "a.o" }, .flag = "-fmodules" },
        // GCC finds a BMI through its module mapper, or in `gcm.cache/` once modules are on.
        { .argv = { "g++", "-std=c++20", "-fmodule-mapper=a.modmap", "-c", "a.cpp", "-o", "a.o" },
          .flag = "-fmodule-mapper=a.modmap" },
        { .argv = { "g++", "-std=c++20", "-fmodules-ts", "-c", "a.cpp", "-o", "a.o" }, .flag = "-fmodules-ts" },
        { .argv = { "g++", "-std=c++20", "-fmodules", "-c", "a.cpp", "-o", "a.o" }, .flag = "-fmodules" },
        // clang-cl's pass-through is judged as what it carries, by the driver it hands it to.
        { .argv = { "clang-cl", "/c", "/clang:-fmodule-file=m=m.pcm", "a.cpp", "/Foa.obj" },
          .flag = "/clang:-fmodule-file=m=m.pcm" },
        // MSVC's spellings, with an introducer of either kind.
        { .argv = { "cl", "/c", "/std:c++20", "/reference", "m=m.ifc", "a.cpp", "/Foa.obj" }, .flag = "/reference" },
        { .argv = { "cl", "/c", "/std:c++20", "-reference", "m.ifc", "a.cpp", "/Foa.obj" }, .flag = "-reference" },
        { .argv = { "cl", "/c", "/std:c++20", "/ifcSearchDir", "ifc", "a.cpp", "/Foa.obj" }, .flag = "/ifcSearchDir" },
        { .argv = { "cl", "/c", "/std:c++20", "/ifcMap", "map.toml", "a.cpp", "/Foa.obj" }, .flag = "/ifcMap" },
        { .argv = { "cl", "/c", "/std:c++20", "/headerUnit", "a.h=a.h.ifc", "a.cpp", "/Foa.obj" }, .flag = "/headerUnit" },
        { .argv = { "cl", "/c", "/std:c++20", "/headerUnit:quote", "a.h=a.h.ifc", "a.cpp", "/Foa.obj" },
          .flag = "/headerUnit:quote" },
        { .argv = { "cl", "/c", "/std:c++20", "-headerUnit:angle", "vector=vector.ifc", "a.cpp", "/Foa.obj" },
          .flag = "-headerUnit:angle" },
    });
    for (auto const& row: rows)
    {
        CAPTURE(row.argv);
        auto const cmd = Parse(row.argv);
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.notCacheable == NotCacheable::ReadsModuleInterface);
        CHECK(DescribeNotCacheable(cmd).contains("reads a C++ module interface"));
        // A worker refuses the argument whatever its operator allows, so no dispatch reads a BMI.
        auto const& driver = DriverOf(cmd.flavor);
        std::vector<std::string> const allowed { std::string { row.flag } };
        CHECK(FindDeniedArgument(row.flag, driver.family) != nullptr);
        CHECK_FALSE(IsAcceptableJobArgument(row.flag, driver, allowed));
    }

    // Controls: a header module map names no BMI, and neither does turning modules off.
    for (auto const& argv:
         { std::vector<std::string> { "clang++", "-fmodule-map-file=a.modulemap", "-c", "a.cpp", "-o", "a.o" },
           std::vector<std::string> { "clang++", "-fno-modules", "-c", "a.cpp", "-o", "a.o" },
           std::vector<std::string> { "g++", "-std=c++20", "-c", "a.cpp", "-o", "a.o" },
           std::vector<std::string> { "cl", "/c", "/std:c++20", "a.cpp", "/Foa.obj" } })
    {
        CAPTURE(argv);
        CHECK(Parse(argv).ParsedOk());
    }
}

TEST_CASE("A module interface named inside a response file is refused too", "[launcher][1802]")
{
    // CMake's shape: the BMI reaches the consumer through `@<object>.modmap`. The launcher
    // parses the EXPANDED line, so the refusal must hold there -- and the line without the file
    // is the control that stays cacheable.
    auto const read = [](std::string_view path) -> std::optional<std::string> {
        if (path == "main.cpp.o.modmap")
            return std::string { "-fmodule-file=m=CMakeFiles/app.dir/m.pcm\n" };
        if (path == "main.cpp.obj.modmap")
            return std::string { "-reference \"m=CMakeFiles/app.dir/m.ifc\"\n" };
        return std::nullopt;
    };
    for (auto const& argv: {
             std::vector<std::string> { "clang++", "-std=c++20", "@main.cpp.o.modmap", "-c", "main.cpp", "-o", "main.o" },
             std::vector<std::string> { "cl", "/c", "/std:c++20", "@main.cpp.obj.modmap", "main.cpp", "/Fomain.obj" },
         })
    {
        CAPTURE(argv);
        auto const family = DriverOf(ClassifyCompiler(argv.front())).family;
        auto const expanded = ExpandResponseFiles(argv, family, read);
        REQUIRE(expanded.has_value());
        auto const cmd = Parse(*expanded);
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.notCacheable == NotCacheable::ReadsModuleInterface);
        CHECK(DescribeNotCacheable(cmd).contains("reads a C++ module interface"));

        std::vector<std::string> without = argv;
        std::erase_if(without, [](std::string const& arg) { return arg.starts_with('@'); });
        CHECK(Parse(without).ParsedOk());
    }
}

TEST_CASE("cl's shared-PDB debug formats are not cacheable, and clang-cl's same spellings are", "[cmdline][pdb]")
{
    // `cl /Zi` and `/ZI` write the translation unit's types into a PDB SHARED across the
    // target, and the object only refers to it. A hit restores the object and leaves that
    // PDB without this TU's types: a debugger that cannot see them, under a green build.
    for (auto const* flag: { "/Zi", "-Zi", "/ZI", "-ZI" })
    {
        auto const cl = Parse({ "cl.exe", "/nologo", "/c", flag, "/Foa.obj", "a.cpp" });
        INFO("cl " << flag);
        CHECK(cl.sideArtefact);
        CHECK_FALSE(cl.ParsedOk());
    }

    // clang-cl reads the same spellings as `/Z7` -- debug info INSIDE the object -- so a
    // hit reproduces everything the compile wrote. Refusing it would un-cache every
    // clang-cl build CMake configures with its default `-Zi`, for nothing.
    for (auto const* flag: { "/Zi", "-Zi", "/ZI", "-ZI" })
    {
        auto const clangCl = Parse({ "clang-cl.exe", "/nologo", "/c", flag, "/Foa.obj", "a.cpp" });
        INFO("clang-cl " << flag);
        CHECK_FALSE(clangCl.sideArtefact);
        CHECK(clangCl.ParsedOk());
    }

    // A later `/Z7` does not rescue the line: which one `cl` obeys is its own override
    // rule, and a model more permissive than the driver produces wrong agreement.
    CHECK(Parse({ "cl.exe", "/c", "/Zi", "/Z7", "/Foa.obj", "a.cpp" }).sideArtefact);

    // The control: `/Z7` alone is the embedded format and stays cacheable.
    auto const embedded = Parse({ "cl.exe", "/c", "/Z7", "/Foa.obj", "a.cpp" });
    CHECK_FALSE(embedded.sideArtefact);
    CHECK(embedded.ParsedOk());
}

TEST_CASE("A compile that USES a precompiled header is not cacheable either", "[cmdline][pch]")
{
    // Measured with cl 19.51.36252 and link 14.51.36252 over a two-build /Yc + /Yu
    // reproduction: a `cl /Yu` object carries `-INCLUDE:__@@_PchSym_...`, a symbol
    // whose name differs per checkout, and an `LF_PRECOMP` record naming the ABSOLUTE
    // path of the pch.obj it was compiled against. The key hashes the header's text
    // and neither of those, so the same key was a hit in both builds:
    //   - replayed into another checkout, the link FAILED with LNK2011 and LNK1120,
    //     while the same checkout compiled directly linked clean;
    //   - replayed into the same checkout after its PCH was rebuilt, the link exited 0
    //     with LNK4206 and dropped the translation unit's debug info, in silence.
    // Every spelling, fused (how a build writes it) and bare.
    for (auto const* flag: { "/Yupch.h", "-Yupch.h", "/Yu", "-Yu" })
    {
        auto const cmd = Parse({ "cl.exe", "/nologo", "/c", flag, "/Fppch.pch", "/Foa.obj", "a.cpp" });
        INFO("cl " << flag);
        CHECK(cmd.sideArtefact);
        CHECK_FALSE(cmd.ParsedOk());
    }

    // `/Y-` makes `cl` ignore `/Yu` wherever it appears, and the launcher deliberately
    // does not model that: getting it wrong costs a wrong hit, not modelling it costs a
    // local compile of a line nobody writes. Err narrow.
    CHECK(Parse({ "cl.exe", "/c", "/Yupch.h", "/Y-", "/Foa.obj", "a.cpp" }).sideArtefact);

    // clang-cl measured clean under the same reproduction (clang 22.1.3): its `/Yu`
    // object has no `LF_PRECOMP` record and no `__@@_PchSym_` directive, and every
    // replay linked and ran. So the refusal is `cl`'s alone, and this is what makes the
    // scoping a checked fact rather than a row's comment.
    for (auto const* flag: { "/Yupch.h", "-Yupch.h", "/Yu", "-Yu" })
    {
        auto const clangCl = Parse({ "clang-cl.exe", "/nologo", "/c", flag, "/Fppch.pch", "/Foa.obj", "a.cpp" });
        INFO("clang-cl " << flag);
        CHECK_FALSE(clangCl.sideArtefact);
        CHECK(clangCl.ParsedOk());
    }

    // The neighbours that must survive: a bare `/Y-` or `/Yd` is not `/Yu`.
    for (auto const* flag: { "/Y-", "/Yd" })
    {
        auto const neighbour = Parse({ "cl.exe", "/c", flag, "/Foa.obj", "a.cpp" });
        INFO("cl " << flag);
        CHECK_FALSE(neighbour.sideArtefact);
        CHECK(neighbour.ParsedOk());
    }
}

TEST_CASE("A module interface unit is not cacheable, by extension")
{
    // Recognised so it can be refused with its reason said out loud. Before this
    // they were not in IsSourceSuffix at all, so the line fell through as "no
    // source file found" and was passed through in silence -- and adding `.ixx`
    // there, the obvious way to "support modules", would have started replaying
    // objects whose BMI nobody reproduced.
    for (auto const& source: { std::string { "m.ixx" },
                               std::string { "m.cppm" },
                               std::string { "m.ccm" },
                               std::string { "m.cxxm" },
                               std::string { "m.mxx" } })
    {
        std::vector<std::string> const argv { "clang++", "-c", source, "-o", "m.o" };
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        INFO("source: " << source);
        CHECK(cmd.source == source); // recognised, not ignored
        CHECK(cmd.sideArtefact);
        CHECK_FALSE(cmd.ParsedOk());
    }
}

TEST_CASE("A `++` driver compiles .c as C++, and the worker is told so")
{
    // "g++ treats .c, .h and .i files as C++ source files instead of C source
    // files", in as many words. Taking the language off the extension alone would
    // tell a worker to compile as C what this machine compiles as C++ -- a wrong
    // object rather than a failed one, stored under the key for everybody.
    std::vector<std::string> const argv { "g++", "-c", "a.c", "-o", "a.o" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    CHECK(Unwrap(parsed).back() == "c++-cpp-output");

    // The same source through the C driver is C, which is the whole point of the
    // column: `gcc` and `g++` are one Flavor and disagree about this.
    std::vector<std::string> const c { "gcc", "-c", "a.c", "-o", "a.o" };
    auto const cCmd = ParseCommand(c, SlashArguments::OptionsOnly);
    auto const cParsed = RemoteCompileArgs(cCmd, c, /*targetTriple=*/ {});
    REQUIRE(cParsed.has_value());
    CHECK(Unwrap(cParsed).back() == "cpp-output");

    // Version suffixes and .exe are recognised here exactly as ClassifyCompiler
    // recognises them, because it is the same table walked for another column.
    for (auto const& spelling: { std::string { "g++-14" }, std::string { "clang++" }, std::string { "c++" } })
    {
        std::vector<std::string> const each { spelling, "-c", "a.c", "-o", "a.o" };
        auto const eachCmd = ParseCommand(each, SlashArguments::OptionsOnly);
        auto const eachParsed = RemoteCompileArgs(eachCmd, each, /*targetTriple=*/ {});
        INFO("driver: " << spelling);
        REQUIRE(eachParsed.has_value());
        CHECK(Unwrap(eachParsed).back() == "c++-cpp-output");
    }
}

TEST_CASE("A language the build named is restated to the worker, not refused")
{
    // #232. CMake emits `/TP` on EVERY C++ source it compiles with MSVC, and this
    // used to be a refusal -- so no CMake + MSVC translation unit was dispatchable
    // at all. The fleet cached normally and distributed nothing, with every
    // scheduler counter reading zero because no lease was ever requested.
    //
    // The refusal was the best answer available to a table that recorded only THAT
    // a language was named, never WHICH. Now the row carries the language, so the
    // flag is folded into the language and dropped -- and what the launcher appends
    // says the same thing and more: "this text is preprocessed C++" rather than
    // "this source is C++".
    struct Case
    {
        std::vector<std::string> argv;
        std::string_view spelling; ///< The appended flag that must end the line.
        std::string_view value;    ///< Its value for a GNU driver; empty for MSVC.
    };

    // Every case names a language the EXTENSION contradicts, which is the whole
    // point: if the flag were ignored rather than read, the appended spelling would
    // be the extension's answer and the worker would compile the wrong language.
    for (auto const& [argv, spelling, value]:
         { Case { .argv = { "cl", "/c", "/TP", "a.c", "/Foa.obj" }, .spelling = "/TP", .value = "" },
           Case { .argv = { "cl", "/c", "/TC", "a.cpp", "/Foa.obj" }, .spelling = "/TC", .value = "" },
           Case { .argv = { "g++", "-c", "-x", "c", "a.cpp", "-o", "a.o" }, .spelling = "-x", .value = "cpp-output" },
           Case { .argv = { "clang", "-c", "-xc++", "a.c", "-o", "a.o" }, .spelling = "-x", .value = "c++-cpp-output" } })
    {
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
        INFO("driver: " << argv.front() << " selector: " << spelling);
        REQUIRE(parsed.has_value());
        auto const& out = Unwrap(parsed);

        if (value.empty())
        {
            CHECK(out.back() == spelling);
            // ONE occurrence: the build's own copy was dropped rather than
            // forwarded, so the worker is not handed the language twice.
            CHECK(std::ranges::count(out, spelling) == 1);
        }
        else
        {
            REQUIRE(out.size() >= 2);
            CHECK(out.back() == value);
            CHECK(out.at(out.size() - 2) == spelling);
            CHECK(std::ranges::count(out, spelling) == 1);
            // The separated form's value went with it. Left behind, a bare `c++`
            // is an argument the worker would try to open as a file.
            CHECK(std::ranges::count(out, "c++") == 0);
            CHECK(std::ranges::count(out, "c") == 0);
        }
    }
}

TEST_CASE("A language selector this launcher cannot restate is still refused")
{
    // The half that must not change. `-x assembler` has no `SourceLanguage`, so
    // there is no "this text is preprocessed <language>" to append -- and guessing
    // hands back an object nobody asked for, which is worse than a local compile.
    for (auto const& argv: { std::vector<std::string> { "g++", "-c", "-x", "assembler", "a.cpp", "-o", "a.o" },
                             std::vector<std::string> { "clang", "-c", "-xc-header", "a.c", "-o", "a.o" } })
    {
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
        INFO("argv: " << argv.at(2));
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().contains("names the input language itself"));
    }

    // `/Tc` and `/Tp` name a FILE as well, and with a bare name they carry no
    // separator -- so the path filter would have let them past to a worker that
    // has no such file.
    std::vector<std::string> const named { "cl", "/c", "/Tcother.c", "/Foa.obj", "a.c" };
    auto const namedCmd = ParseCommand(named, SlashArguments::OptionsOnly);
    CHECK_FALSE(RemoteCompileArgs(namedCmd, named, /*targetTriple=*/ {}).has_value());
}

TEST_CASE("A CMake-shaped MSVC command line is dispatchable")
{
    // The shape that actually broke, written the way CMake writes it rather than
    // the way a test author would. The hand-written argv above is what let #232
    // through review: the refusal reads as correct on a minimal line, and CMake
    // puts `/TP` on every C++ source it compiles.
    std::vector<std::string> const argv { "cl",
                                          "/nologo",
                                          "/TP",
                                          "-DWIN32",
                                          "-D_WINDOWS",
                                          "-DNDEBUG",
                                          "/EHsc",
                                          "/O2",
                                          "/MD",
                                          "-std:c++23",
                                          "/showIncludes",
                                          "/FoCMakeFiles\tgt.dir\a.cpp.obj",
                                          "/FdCMakeFiles\tgt.dir\tgt.pdb",
                                          "/FS",
                                          "/c",
                                          "a.cpp" };

    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const& out = Unwrap(parsed);

    // Dispatchable, and the language survives as the appended spelling.
    CHECK(out.back() == "/TP");
    CHECK(std::ranges::count(out, "/TP") == 1);

    // The flags that change generated code still travel; the object path and the
    // source do not, because both are the worker's to name.
    CHECK(std::ranges::count(out, "/EHsc") == 1);
    CHECK(std::ranges::count(out, "-std:c++23") == 1);
    CHECK(std::ranges::count(out, "a.cpp") == 0);
    CHECK(std::ranges::none_of(out, [](std::string const& a) { return a.starts_with("/Fo"); }));

    // `/Fd` names a path on THIS machine, and under /Z7 nothing writes a PDB at
    // all, so it is dropped rather than refused. It was the second of the two
    // blockers: with `/TP` handled, this one alone still made every CMake + MSVC
    // compile fall back to a local build.
    CHECK(std::ranges::none_of(out, [](std::string const& a) { return a.starts_with("/Fd"); }));
}

TEST_CASE("A language selector that names its language owns no following argument")
{
    // `/TP` was dropped as a folded language selector AND took the next argument with it,
    // under a rule written for the separated `-x c++` form. CMake writes `/TP` first and a
    // `-D` next, which is dropped from a dispatched line anyway -- so the swallow hid there,
    // and surfaced only on a line whose `/TP` was followed by a warning or code-generation
    // flag: `/TP /W4 /WX` reached the worker as `/WX` alone and compiled at the default level
    // what the client compiled at `/W4`. Measured: a `/W4 /WX` template warning that fails
    // the local compile passed on the worker, and the object was served.
    for (auto const* selector: { "/TP", "-TP", "/TC", "-TC" })
    {
        std::vector<std::string> const argv { "cl", "/nologo", selector, "/W4", "/WX", "/EHsc", "/c", "a.cpp", "/Foa.obj" };
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
        INFO("selector: " << selector);
        REQUIRE(parsed.has_value());
        auto const& out = Unwrap(parsed);
        CHECK(std::ranges::contains(out, "/W4"));
        CHECK(std::ranges::contains(out, "/WX"));
        CHECK(std::ranges::contains(out, "/EHsc"));
    }

    // The control: the separated `-x` form DOES own its value, which must not reach a worker
    // as a bare word it would open as a file -- and the flag after the value still travels.
    std::vector<std::string> const gnu { "g++", "-x", "c++", "-Wall", "-c", "a.c", "-o", "a.o" };
    auto const gnuCmd = ParseCommand(gnu, SlashArguments::OptionsOnly);
    auto const gnuOut = RemoteCompileArgs(gnuCmd, gnu, /*targetTriple=*/ {});
    REQUIRE(gnuOut.has_value());
    CHECK_FALSE(std::ranges::contains(Unwrap(gnuOut), "c++"));
    CHECK(std::ranges::contains(Unwrap(gnuOut), "-Wall"));
}

TEST_CASE("A compile writing a shared PDB is not dispatched")
{
    // `/Fd` is dropped because with `/Z7` nothing writes a PDB. Say `/Zi` and one
    // IS written -- a second artefact beside the object, and only the object comes
    // back. `cmake/portable/CompileCache.cmake` rewrites `/Zi` to `/Z7` whenever a
    // launcher is active for this very reason, so this guards the build that
    // reached the launcher another way.
    for (auto const& flag: { "/Zi", "/ZI", "-Zi" })
    {
        std::vector<std::string> const argv { "cl", "/nologo", "/TP", flag, "/FdX.pdb", "/c", "a.cpp" };
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
        INFO("flag: " << flag);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().contains("shared PDB"));
    }
}

TEST_CASE("clang-cl's /Zi is dispatched as /Z7, and cl's never is", "[dispatch][msvc][1602]")
{
    // #1602: clang-cl documents `/Zi` as "Like /Z7" -- debug info in the object, the one
    // artefact a worker returns -- so a clang-cl `/Zi` build was cached and never distributed.
    // It travels as `/Z7`, the spelling the worker already admits.
    for (auto const& flag: { "/Zi", "-Zi" })
    {
        INFO("flag: " << flag);
        std::vector<std::string> const argv { "clang-cl", "/nologo", flag, "/FdX.pdb", "/c", "a.cpp" };
        auto const remote = RemoteCompileArgs(ParseCommand(argv, SlashArguments::OptionsOnly), argv, /*targetTriple=*/ {});
        INFO("refused: " << remote.error_or(""));
        REQUIRE(remote.has_value());
        CHECK(std::ranges::contains(*remote, "/Z7"));
        CHECK_FALSE(std::ranges::contains(*remote, std::string { flag }));
        // The worker's own check, so the rewritten line is one it accepts.
        for (auto const& arg: *remote)
            CHECK(IsAcceptableJobArgument(arg, DriverOf(Flavor::ClangCl)));
    }

    // The controls: `/ZI` stays refused under clang-cl, which does not document it, and every
    // spelling stays refused under `cl`, where it writes a shared PDB.
    std::vector<std::string> const editAndContinue { "clang-cl", "/ZI", "/c", "a.cpp" };
    CHECK_FALSE(
        RemoteCompileArgs(ParseCommand(editAndContinue, SlashArguments::OptionsOnly), editAndContinue, {}).has_value());
    std::vector<std::string> const cl { "cl", "/Zi", "/c", "a.cpp" };
    CHECK_FALSE(RemoteCompileArgs(ParseCommand(cl, SlashArguments::OptionsOnly), cl, {}).has_value());
}

TEST_CASE("A module interface unit is never dispatched, whatever the driver")
{
    // It writes a BMI beside the object and a dispatched compile carries back only
    // the object, so the BMI would be missing (a loud failure) or left over from a
    // previous build (a quiet wrong one).
    for (auto const& source: { std::string { "m.ixx" }, std::string { "m.cppm" } })
    {
        std::vector<std::string> const argv { "clang++", "-c", source, "-o", "m.o" };
        auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
        auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().contains("BMI"));
    }
}

// --- MappedCompileDirectory --------------------------------------------------

TEST_CASE("MappedCompileDirectory answers nothing when the build maps nothing")
{
    // The load-bearing case, and the whole argument against the worker choosing a
    // token of its own: a build that asked for no mapping must get back an object
    // recording no invented directory. Nothing here is what carries that to the
    // worker (#506).
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-o", "a.o", "-O2", "-g" };
    CHECK_FALSE(MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/ci/build").has_value());
}

TEST_CASE("MappedCompileDirectory answers nothing when no rule reaches this directory")
{
    // A rule mapping the SOURCE tree says nothing about a working directory outside
    // it. Reporting its replacement anyway would have the worker record a directory
    // this compile never records.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-fdebug-prefix-map=/home/ci/src=../.." };
    CHECK_FALSE(MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/ci/build").has_value());
}

TEST_CASE("MappedCompileDirectory reads the build-tree rule this project emits")
{
    // The shape `_pace_debug_prefix_map_rules` produces: source rule first, build-tree
    // rule last, the working directory being the build tree. Measured on gcc 14 and
    // clang 20, such a compile records `.` as its `DW_AT_comp_dir`.
    std::vector<std::string> const argv {
        "g++", "-c", "a.cpp", "-fdebug-prefix-map=/home/ci/src=../../..", "-fdebug-prefix-map=/home/ci/out/build/x=."
    };
    auto const mapped = MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/ci/out/build/x");
    REQUIRE(mapped.has_value());
    CHECK(Unwrap(mapped).replacement == ".");
    // The directory travels beside it, because a worker needs both halves of a rule.
    CHECK(Unwrap(mapped).directory == "/home/ci/out/build/x");
}

TEST_CASE("MappedCompileDirectory follows the LAST matching rule, not the first")
{
    // Both drivers honour the last match -- measured, two rules over one directory
    // giving the second replacement. Not a detail: `_pace_debug_prefix_map_rules` emits
    // the source rule first and the build-tree rule last SO THAT the build tree wins,
    // so a first-match model would predict the source rule's replacement for every
    // build this project does.
    std::vector<std::string> const argv {
        "g++", "-c", "a.cpp", "-fdebug-prefix-map=/home/ci=A", "-fdebug-prefix-map=/home/ci=B"
    };
    auto const mapped = MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/ci");
    REQUIRE(mapped.has_value());
    CHECK(Unwrap(mapped).replacement == "B");
}

TEST_CASE("MappedCompileDirectory keeps the tail below a mapped root")
{
    // A recursive make runs the compiler in a subdirectory of the build tree, so the
    // rule matches a PREFIX and the remainder survives. Measured: `/root=.` with a
    // working directory of `/root/sub/deeper` gives `./sub/deeper` on both drivers.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-fdebug-prefix-map=/home/ci/build=." };
    auto const mapped = MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/ci/build/sub/deeper");
    REQUIRE(mapped.has_value());
    CHECK(Unwrap(mapped).replacement == "./sub/deeper");
    CHECK(Unwrap(mapped).directory == "/home/ci/build/sub/deeper");
}

TEST_CASE("MappedCompileDirectory matches a BYTE prefix, as the drivers do")
{
    // Not a path prefix. Measured on gcc 14 and clang 20:
    // `-fdebug-prefix-map=/tmp/work=X` against a working directory of `/tmp/worker`
    // yields `Xer`. Modelling it as a component-boundary match would read better and
    // would make this client predict a replacement neither compiler writes, which is
    // exactly the disagreement the field exists to end.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-fdebug-prefix-map=/tmp/work=X" };
    auto const mapped = MappedCompileDirectory(argv, DriverFamily::Gnu, "/tmp/worker");
    REQUIRE(mapped.has_value());
    CHECK(Unwrap(mapped).replacement == "Xer");
}

TEST_CASE("MappedCompileDirectory splits a rule where GCC splits it")
{
    // The launcher follows gcc, which cuts `<from>=<to>` at the LAST separator, so a
    // mapped root containing one still isolates the whole root. `MatchPathValueFlag`
    // owns that rule; this asserts it is the rule reaching the replacement too.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-fdebug-prefix-map=/home/a=b/build=." };
    auto const mapped = MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/a=b/build");
    REQUIRE(mapped.has_value());
    CHECK(Unwrap(mapped).replacement == ".");
}

TEST_CASE("MappedCompileDirectory reports a rule that maps a root to nothing")
{
    // `-fdebug-prefix-map=<builddir>=` is a standard reproducible-build spelling and it
    // IS a mapping: the local object records an empty compilation directory. So the
    // directory travels with an empty replacement, and the worker must treat that as a
    // mapping rather than as half a pair -- refusing it there cost such a build
    // distribution entirely.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-fdebug-prefix-map=/home/ci/build=" };
    auto const mapped = MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/ci/build");
    REQUIRE(mapped.has_value());
    CHECK(Unwrap(mapped).directory == "/home/ci/build");
    CHECK(Unwrap(mapped).replacement.empty());
}

// --- MappedByPrefixMapRules, and the source spelling (#800) ------------------

TEST_CASE("A source argument travels as what the client's own compile would RECORD")
{
    // #800. A compiler with debug info on records the name of the file it was handed
    // -- DWARF's `DW_AT_name` -- and both drivers put the line's own
    // `-fdebug-prefix-map` rules through it. The worker maps its scratch path to
    // whatever `sourceName` carries, and `RemoteCompileArgs` drops the client's rules
    // by design, so an ABSOLUTE source matched by a rule recorded the mapped spelling
    // locally and the raw one when dispatched. Same key, two names.
    //
    // Measured on clang 22.1.8, ELF, one TU at `<root>/src/tu.cpp` compiled from
    // `<root>/build` under `-fdebug-prefix-map=<root>=/MAPPED`: local reads
    // `/MAPPED/src/tu.cpp`, dispatched with the raw spelling reads `<root>/src/tu.cpp`,
    // dispatched with this function's answer reads `/MAPPED/src/tu.cpp`.
    std::vector<std::string> const argv { "clang++", "-c", "/home/ci/src/tu.cpp", "-fdebug-prefix-map=/home/ci=/MAPPED" };

    auto const mapped = MappedByPrefixMapRules(argv, DriverFamily::Gnu, "/home/ci/src/tu.cpp");
    REQUIRE(mapped.has_value());
    CHECK(Unwrap(mapped) == "/MAPPED/src/tu.cpp");
}

TEST_CASE("A relative source argument matches no rule, so nothing about it changes")
{
    // The common case, and the reason this is a residual rather than a defect: a build
    // system writing a relative source argument produces a name no absolute rule
    // reaches, on the client and on the worker alike. Asserted so the change above
    // cannot be one that rewrites every dispatched name.
    std::vector<std::string> const argv { "clang++", "-c", "../src/tu.cpp", "-fdebug-prefix-map=/home/ci=/MAPPED" };
    CHECK_FALSE(MappedByPrefixMapRules(argv, DriverFamily::Gnu, "../src/tu.cpp").has_value());
}

TEST_CASE("The source spelling and the compilation directory read the SAME rules")
{
    // One computation, asked twice. It is a function of its own rather than
    // `MappedCompileDirectory`'s body precisely so this holds by construction: a
    // second model of the flag is a second thing to be wrong, and a client predicting
    // a replacement its own driver does not write is #506's disagreement rebuilt in
    // the other direction.
    //
    // The build-tree rule LAST is what this project's own `_pace_debug_prefix_map_rules`
    // emits, so the two rules here are the real arrangement rather than a synthetic
    // one.
    std::vector<std::string> const argv { "g++",
                                          "-c",
                                          "/home/ci/checkout/src/tu.cpp",
                                          "-fdebug-prefix-map=/home/ci/checkout=/pace/src",
                                          "-fdebug-prefix-map=/home/ci/checkout/out/build/x=." };

    auto const directory = MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/ci/checkout/out/build/x");
    REQUIRE(directory.has_value());
    CHECK(Unwrap(directory).replacement == ".");

    // The source lies outside the build tree, so the FIRST rule is the last one that
    // matches it -- the same "last match wins" walk reaching a different answer for a
    // different path, which is what makes one function correct for both.
    auto const source = MappedByPrefixMapRules(argv, DriverFamily::Gnu, "/home/ci/checkout/src/tu.cpp");
    REQUIRE(source.has_value());
    CHECK(Unwrap(source) == "/pace/src/src/tu.cpp");
}

TEST_CASE("MappedCompileDirectory ignores a rule with no replacement")
{
    // `-fdebug-prefix-map=/abs` is malformed and the driver says so; it maps nothing,
    // so it must not read as a mapping to the empty string -- which would travel as
    // "this client maps nothing" and be indistinguishable from a build with no rule at
    // all, while meaning something different.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-fdebug-prefix-map=/home/ci/build" };
    CHECK_FALSE(MappedCompileDirectory(argv, DriverFamily::Gnu, "/home/ci/build").has_value());
}

TEST_CASE("MappedCompileDirectory reads no rule on an MSVC line")
{
    // `/` introduces an option under a Windows layout, and the prefix-map row is
    // GNU-only because neither COFF driver honours such a flag. A line carrying the
    // spelling anyway must not make this client promise a mapping its own compiler
    // will not perform.
    std::vector<std::string> const argv { "cl.exe", "/c", "a.cpp", "-fdebug-prefix-map=C:/ci/build=." };
    CHECK_FALSE(MappedCompileDirectory(argv, DriverFamily::Msvc, "C:/ci/build").has_value());
}

// --- CompilerWorkingDirectory ------------------------------------------------

TEST_CASE("CompilerWorkingDirectory falls back to the resolved directory in every unusable case")
{
    // Each row was measured against gcc 14 and clang 20 -- see the table on the
    // declaration -- and each one is a spelling the driver ignored, leaving
    // `DW_AT_comp_dir` at getcwd(3)'s answer. A test that only covered the symlink case
    // would let this function trust any `PWD` at all, which is the shape that puts a
    // directory nothing is in on the wire.
    //
    // **Every row here must reach the guard it names.** Two of them did not: written
    // against a `/tmp/real/build` that does not exist on the test host, they fell back
    // through `equivalent`'s ERROR path whichever guard was deleted, so the relative-PWD
    // rule and the empty-directory rule were both asserted by rows that could not fail.
    // The directories are real now, and the two rows that turn on a guard are separated
    // out below.
    Pace::Testing::ScratchDirectory const scratch { "pace-cc-cwdfallback" };
    auto const& base = scratch.Path();
    std::filesystem::create_directories(base / "build");
    std::filesystem::create_directories(base / "other");
    auto const physical = (base / "build").string();

    CHECK(CompilerWorkingDirectory(physical, "") == physical);
    CHECK(CompilerWorkingDirectory(physical, "/nonexistent/xyz") == physical);

    // A real, absolute directory that is simply not this one. `equivalent` succeeds and
    // answers false, so this is the only row that exercises the identity test itself.
    CHECK(CompilerWorkingDirectory(physical, (base / "other").string()) == physical);

    std::filesystem::remove_all(base);
}

TEST_CASE("CompilerWorkingDirectory consults PWD only for a POSIX-rooted spelling")
{
    // The guard, asserted with no filesystem and no symlink privilege, because the
    // symlink cases above cannot run everywhere and this rule holds everywhere.
    //
    // `path::is_absolute()` is the same test on POSIX and strictly MORE permissive on a
    // Windows layout: it admits `D:/work` and `\\host\share`, for neither of which does
    // any Windows driver read `PWD`. Predicting from one would send a worker a mapping
    // the local compile never applied -- #506's asymmetry, rebuilt by its own fix. Rows
    // that cannot exist on the running platform are still meaningful: the question is
    // what the SPELLING is, and these strings carry it.
    CHECK(CompilerWorkingDirectory("/tmp/real/build", "D:/other/build") == "/tmp/real/build");
    CHECK(CompilerWorkingDirectory("/tmp/real/build", "//host/share/build") == "/tmp/real/build");
    CHECK(CompilerWorkingDirectory("/tmp/real/build", "C:build") == "/tmp/real/build");
}

TEST_CASE("CompilerWorkingDirectory refuses a relative PWD that names this very directory")
{
    // The row this replaces could not fail. `equivalent` resolves a RELATIVE path
    // against the calling process's own working directory, so the input that reaches
    // the rooted-path guard has to be relative AND name the same directory as
    // `physicalDirectory` -- which means this process's cwd, and nothing else.
    //
    // Without the guard, `equivalent(".", cwd)` is true and the function returns `"."`
    // as a compilation directory. That is not merely wrong, it is the one answer that
    // would be accepted by the byte-prefix test downstream against a relative rule and
    // then sent to a worker. Measured, both drivers ignore a relative `PWD`.
    std::error_code ec;
    auto const cwd = std::filesystem::current_path(ec);
    REQUIRE_FALSE(ec);

    CHECK(CompilerWorkingDirectory(cwd.string(), ".") == cwd.string());
    CHECK(CompilerWorkingDirectory(cwd.string(), "") == cwd.string());
}

TEST_CASE("CompilerWorkingDirectory has no answer without a physical directory")
{
    // Also a guard that a `/tmp/real/build` row could not reach: with the empty-physical
    // half deleted, `equivalent(pwd, "")` errors and the fallback returns `""` anyway,
    // so the assertion held either way. An EXISTING `PWD` is what separates them --
    // the guard must fire before the identity test can succeed against nothing.
    Pace::Testing::ScratchDirectory const scratch { "pace-cc-cwdempty" };
    auto const& base = scratch.Path();
    std::filesystem::create_directories(base);

    CHECK(CompilerWorkingDirectory("", base.string()).empty());

    std::filesystem::remove_all(base);
}

TEST_CASE("CompilerWorkingDirectory reads PWD from the environment through its one-argument form")
{
    // The overload BOTH call sites use, and it had no test: every other case drives the
    // two-argument form. Its two parameters are `std::string_view`, so a swapped pair or
    // the wrong variable name in the wrapper is type-checked, silent, and would leave
    // the launcher predicting a directory from nothing.
    Pace::Testing::ScratchDirectory const scratch { "pace-cc-cwdenv" };
    auto const& base = scratch.Path();
    std::filesystem::create_directories(base / "real" / "build");

    auto const unfollowable = Pace::Testing::MakeFollowableLink(base / "real", base / "link");
    // Created AND followable, or skipped with the reason (#1735).
    INFO(unfollowable.value_or(std::string {}));
    if (unfollowable)
    {
        std::filesystem::remove_all(base);
        SKIP("symlinks unavailable on this host, so PWD cannot be made to differ from the resolved path");
    }

    auto const physical = (base / "real" / "build").string();
    auto const logical = (base / "link" / "build").string();

    {
        Pace::Testing::ScopedEnv const pwd { "PWD", logical };
#if defined(_WIN32)
        // A Windows layout spells this `C:\...`, which carries a root NAME, and no
        // Windows driver consults `PWD` -- libiberty's `getpwd()` gates on a leading
        // `/` and LLVM does the `PWD` dance only in `Unix/Path.inc`. So the honest
        // expectation here is the RESOLVED directory, and asserting it is what stops
        // the guard being loosened to `is_absolute()` by someone reading only the
        // POSIX case.
        CHECK(CompilerWorkingDirectory(physical) == physical);
#else
        CHECK(CompilerWorkingDirectory(physical) == logical);
#endif
    }
    {
        // And a `PWD` naming somewhere else is ignored on every platform, so the
        // wrapper cannot be passing the variable through unread.
        Pace::Testing::ScopedEnv const pwd { "PWD", (base / "real").string() };
        CHECK(CompilerWorkingDirectory(physical) == physical);
    }

    std::filesystem::remove_all(base);
}

TEST_CASE("CompilerWorkingDirectory keeps the symlinked spelling a driver reports")
{
    // #506's macOS failure, in one call. `current_path()` is getcwd(3) and resolves
    // every link, while both drivers report and prefix-match `$PWD` when it names the
    // same directory -- so on a build reached through a link the rule on the line
    // spells the link, the resolved cwd does not match it, and the client concludes
    // that a build which maps perfectly well maps nothing. It then sends no mapping and
    // the dispatched object keeps the WORKER's directory while the local one is `.`.
    //
    // The same arrangement as `AnchorWorkingDirectory`'s test, and for the same reason:
    // macOS's `/var` is a symlink, so `$TMPDIR` is where CI meets this.
    Pace::Testing::ScratchDirectory const scratch { "pace-cc-logicalcwd" };
    auto const& base = scratch.Path();
    std::filesystem::create_directories(base / "real" / "build");

    auto const unfollowable = Pace::Testing::MakeFollowableLink(base / "real", base / "link");
    // Created AND followable, or skipped with the reason (#1735).
    INFO(unfollowable.value_or(std::string {}));
    if (unfollowable)
    {
        // Symlinks need a privilege or developer mode on Windows. The rule is
        // unconditional; only this way of demonstrating it is not -- so this is SKIPPED
        // and not a pass. `SUCCEED` here would report green for the one property the
        // change exists to establish, on every host that cannot make a link.
        // `catch_discover_tests` carries `SKIP_RETURN_CODE 4`, so ctest scores it as
        // a skip rather than as a failure -- exactly, under the Catch2 the top-level
        // CMakeLists pins, where any failure exits 42 and never 4 (#1128 is the 3.6.0
        // exit code under which it was not). It is what makes SKIP usable here at all.
        std::filesystem::remove_all(base);
        SKIP("symlinks unavailable on this host");
    }

    auto const physical = (base / "real" / "build").string();
    auto const logical = (base / "link" / "build").string();
    REQUIRE(physical != logical);

    // The whole point: a different spelling of the same directory is KEPT -- on a
    // POSIX layout. A Windows one carries a root name, no Windows driver reads `PWD`,
    // and the resolved directory is then the right answer; see the one-argument case
    // above for why that is a rule rather than a limitation.
#if defined(_WIN32)
    CHECK(CompilerWorkingDirectory(physical, logical) == physical);
#else
    CHECK(CompilerWorkingDirectory(physical, logical) == logical);
#endif

    // A real directory that is not this one is not kept -- the driver checks identity
    // rather than existence, and `equivalent` is that check.
    std::filesystem::create_directories(base / "real" / "decoy");
    CHECK(CompilerWorkingDirectory(physical, (base / "real" / "decoy").string()) == physical);

    // And end to end through the consumer, which is where the bug actually bit: the
    // build's rule names the directory the way the shell reached it, so the resolved
    // spelling matches nothing and the pair never travels. This half is POSIX-only
    // because the mechanism is -- see above -- and a Windows `-fdebug-prefix-map` is
    // a GNU-layout driver on a host whose drivers do not read `PWD`.
    std::vector<std::string> const argv { "g++", "-c", "a.cpp", "-g", "-fdebug-prefix-map=" + logical + "=." };
    CHECK_FALSE(MappedCompileDirectory(argv, DriverFamily::Gnu, physical).has_value());

#if !defined(_WIN32)
    auto const mapped = MappedCompileDirectory(argv, DriverFamily::Gnu, CompilerWorkingDirectory(physical, logical));
    REQUIRE(mapped.has_value());
    // `Unwrap`, not `mapped->`: the pinned clang-tidy reports a bare `operator->` as
    // `bugprone-unchecked-optional-access` whatever the `REQUIRE` one line above
    // established, and neither MSVC nor GCC says a word about it.
    auto const& pair = Pace::Testing::Unwrap(mapped);
    CHECK(pair.directory == logical);
    CHECK(pair.replacement == ".");
#endif

    std::filesystem::remove_all(base);
}

// --- clang-cl's pass-through, read by the launcher's own checks (#1680) -----------------

TEST_CASE("A module output spelled through clang-cl's pass-through is not cached (#1680)", "[launcher][cmdline][msvc]")
{
    // clang-cl hands `/clang:-fmodule-output=x.pcm` to the clang driver, which writes the module
    // file beside the object. Judged by its whole spelling it matched no side-artefact row, so the
    // compile was cached and a hit restored the object without the BMI the build named.
    auto const& clangCl = DriverOf(Flavor::ClangCl);
    for (auto const* wrapped: { "/clang:-fmodule-output=x.pcm", "-clang:-fmodule-output=x.pcm" })
    {
        INFO("argument " << wrapped);
        CHECK(ProducesSideArtefact(wrapped, clangCl));
        auto const cmd = Parse({ "clang-cl.exe", "/c", wrapped, "/Foa.obj", "a.cpp" });
        CHECK(cmd.sideArtefact);
        CHECK_FALSE(cmd.ParsedOk());
    }

    // The control: a pass-through that writes nothing else stays cacheable, so the refusal above
    // is the inner argument's and not the prefix's.
    CHECK_FALSE(ProducesSideArtefact("-clang:-std=c++23", clangCl));
    auto const plain = Parse({ "clang-cl.exe", "/c", "-clang:-std=c++23", "/Foa.obj", "a.cpp" });
    CHECK(plain.ParsedOk());
    CHECK_FALSE(plain.sideArtefact);

    // And a GNU driver has no such prefix: there `-clang:` is not unwrapped at all.
    CHECK_FALSE(ProducesSideArtefact("-clang:-fmodule-output=x.pcm", DriverOf(Flavor::Clang)));
}

TEST_CASE("A macro switch spelled through clang-cl's pass-through leaves only the worker's line (#1680)",
          "[launcher][cmdline][msvc]")
{
    // #1481's rule, through the pass-through spelling. A clang-cl worker compiles its text under
    // `/TP`, which preprocesses it AGAIN, so a definition reaching it re-expands identifiers the
    // client's source had `#undef`ed -- measured as a silent miscompile (see `MatchMacroFlag`).
    std::vector<std::string> const argv { "clang-cl.exe",      "/c",  "-clang:-DFOO=2", "/clang:-UBAR",
                                          "-clang:-std=c++23", "/O2", "/Foa.obj",       "a.cpp" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const remote = Unwrap(parsed);
    for (auto const* gone: { "-clang:-DFOO=2", "/clang:-UBAR" })
    {
        INFO("macro switch " << gone);
        CHECK_FALSE(std::ranges::contains(remote, gone));
    }
    // The pass-throughs that decide generated code survive -- a fix that dropped every
    // `-clang:` argument satisfies the assertions above and fails these.
    for (auto const* kept: { "-clang:-std=c++23", "/O2" })
    {
        INFO("flag " << kept);
        CHECK(std::ranges::contains(remote, kept));
    }

    // And both PREPROCESS lines keep them: the key's, and the one producing the text the worker
    // is handed. Dropping one there compiles a different program under this program's key.
    for (auto const& line: { PreprocessCommand(cmd, argv), DispatchPreprocessCommand(cmd, argv) })
        for (auto const* macro: { "-clang:-DFOO=2", "/clang:-UBAR" })
        {
            INFO("macro switch " << macro);
            CHECK(std::ranges::contains(line, macro));
        }
}

TEST_CASE("A pass-through macro switch with a separated value is not dispatched, and still cached (#1680)",
          "[launcher][cmdline][msvc]")
{
    // clang-cl hands the clang driver its pass-throughs IN ORDER, so the value of `-clang:-D` is the
    // next `-clang:` argument ANYWHERE on the line -- measured, this line defines FOO=3. Dropping
    // "the next argument" would have taken `/O2` off the worker's line and left `-clang:FOO=3` on it.
    std::vector<std::string> const argv { "clang-cl.exe", "/c", "-clang:-D", "/O2", "a.cpp", "-clang:FOO=3", "/Foa.obj" };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    // Cacheable: the key and a local compile read the whole line, as the driver does.
    REQUIRE(cmd.ParsedOk());
    CHECK_FALSE(cmd.separatedPassThrough);

    auto const remote = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE_FALSE(remote.has_value());
    CHECK(remote.error().contains("-clang:-D"));

    // The fused form beside it is dispatched, which is the control that the refusal is the shape's.
    std::vector<std::string> const fused { "clang-cl.exe", "/c", "-clang:-DFOO=3", "/O2", "a.cpp", "/Foa.obj" };
    CHECK(RemoteCompileArgs(ParseCommand(fused, SlashArguments::OptionsOnly), fused, /*targetTriple=*/ {}).has_value());
}

TEST_CASE("A real clang-cl worker re-expands no definition the client's source had undefined (#1680)",
          "[launcher][cmdline][msvc]")
{
    // The defect end to end, on the driver it lives in. The client preprocesses with its own
    // dispatch line; the worker's compile under `/TP` preprocesses that text AGAIN, with the line
    // `RemoteCompileArgs` hands it. A definition left on that line re-expands an identifier the
    // source had `#undef`ed: `return x` becomes `return y`, which compiles -- measured at /O2, the
    // worker's `f()` returned 5 where the client's returned 1, and the object was accepted.
    Pace::Testing::ScratchDirectory const scratch { "pace-cc-pass-through-macro" };
    auto const runner = MakeProcessRunner();
    auto const source = scratch.Path() / "tu.cpp";
    std::ofstream { source } << "#undef x\nint f() { int x = 1; { int y = 5; return x; } }\n";

    std::optional<std::string> driver;
    for (auto const* candidate: { "clang-cl.exe", "clang-cl" })
        if (runner->RunCaptureSplit(std::vector<std::string> { candidate, "/nologo", "/E", source.string() }).exitCode == 0)
        {
            driver = candidate;
            break;
        }
    if (!driver.has_value())
        SKIP("no clang-cl on this host can preprocess");
    REQUIRE(driver.has_value());
    auto const& clangCl = Unwrap(driver);

    // Relative to this process's working directory, because a POSIX absolute path begins with `/`,
    // which an MSVC-family driver line reads as an option: the parse would find no source.
    auto const sourceArg = std::filesystem::proximate(source).string();
    std::vector<std::string> const argv { clangCl, "/c", "/O2", "-clang:-Dx=y", "/Fotu.obj", sourceArg };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());

    auto const clientText = runner->RunCaptureSplit(DispatchPreprocessCommand(cmd, argv));
    REQUIRE(clientText.exitCode == 0);
    REQUIRE(clientText.out.contains("return x"));

    auto const parsed = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(parsed.has_value());
    auto const text = scratch.Path() / "job.cpp";
    std::ofstream { text, std::ios::binary } << clientText.out;

    // The worker's own preprocess of that text, under exactly the dispatched line.
    auto const workerPreprocess = [&](std::vector<std::string> extra) {
        std::vector<std::string> line { clangCl, "/nologo", "/E" };
        line.insert(line.end(), Unwrap(parsed).begin(), Unwrap(parsed).end());
        line.insert(line.end(), extra.begin(), extra.end());
        line.push_back(std::filesystem::proximate(text).string());
        return runner->RunCaptureSplit(line);
    };
    auto const worker = workerPreprocess({});
    REQUIRE(worker.exitCode == 0);
    CHECK(worker.out.contains("return x"));
    CHECK_FALSE(worker.out.contains("return y"));

    // The positive control: the same probe DOES see a definition that rides the worker's line, so
    // the green above is this line's and not a probe that cannot fail. Since #1719 the dispatched
    // text keeps the source's own `#undef x` (clang-cl's text is include-rewritten, not expanded),
    // so the control defines an identifier the source never undefines.
    auto const control = workerPreprocess({ "-clang:-Dy=z" });
    REQUIRE(control.exitCode == 0);
    CHECK(control.out.contains("int z = 5"));
}

TEST_CASE("A real clang-cl worker compiles under /WX what the client compiles, macros and all (#1719)",
          "[launcher][cmdline][msvc][1719]")
{
    // #1719 end to end on the driver it lives in: a macro defined in a SYSTEM header declares an
    // override without `override`, which clang suppresses only while it still knows where the
    // macro came from. The worker compiles the dispatched text -- the prologue the client writes,
    // then the include-rewritten text -- under the dispatched line, and must succeed under `/WX`
    // where the client's own compile does. The control is plain `/E` text, which fails.
    Pace::Testing::ScratchDirectory const scratch { "pace-cc-rewrite-includes" };
    auto const runner = MakeProcessRunner();
    scratch.Write("sys/framework.h", "#pragma once\n#define DECLARE_GETTER virtual int Get() const;\n");
    scratch.Write("tu.cpp",
                  "#include <framework.h>\n"
                  "struct Base { virtual ~Base() = default; virtual int Get() const; virtual void Other(); };\n"
                  "struct Derived : Base { DECLARE_GETTER void Other() override; };\n"
                  "int value = VALUE;\n");
    // The probe asks only whether a clang-cl RUNS: the unit above needs its system include
    // directory, which the probe does not pass.
    scratch.Write("probe.cpp", "int probe;\n");

    std::optional<std::string> driver;
    for (auto const* candidate: { "clang-cl.exe", "clang-cl" })
        if (runner
                ->RunCaptureSplit(
                    std::vector<std::string> { candidate, "/nologo", "/E", (scratch.Path() / "probe.cpp").string() })
                .exitCode
            == 0)
        {
            driver = candidate;
            break;
        }
    if (!driver.has_value())
        SKIP("no clang-cl on this host can preprocess");
    auto const& clangCl = Unwrap(driver);

    auto const rel = [](std::filesystem::path const& path) {
        return std::filesystem::proximate(path).string();
    };
    std::vector<std::string> const argv { clangCl,
                                          "/c",
                                          "/W3",
                                          "/WX",
                                          "-imsvc" + rel(scratch.Path() / "sys"),
                                          "/DVALUE=7",
                                          "/Fo" + rel(scratch.Path() / "client.obj"),
                                          rel(scratch.Path() / "tu.cpp") };
    auto const cmd = ParseCommand(argv, SlashArguments::OptionsOnly);
    REQUIRE(cmd.ParsedOk());
    REQUIRE(runner->RunCaptureSplit(argv).exitCode == 0); // the client's own compile

    auto const remote = RemoteCompileArgs(cmd, argv, /*targetTriple=*/ {});
    REQUIRE(remote.has_value());
    auto const prologue = DispatchedMacroPrologue(cmd, argv);
    REQUIRE(prologue.has_value());
    auto const workerCompile = [&](std::string const& text, std::string_view name) {
        auto const job = scratch.Path() / std::format("{}.cpp", name);
        std::ofstream { job, std::ios::binary } << text;
        std::vector<std::string> line { clangCl, "/nologo", "/c" };
        line.insert(line.end(), Unwrap(remote).begin(), Unwrap(remote).end());
        line.push_back("/Fo" + rel(scratch.Path() / std::format("{}.obj", name)));
        line.push_back(rel(job));
        return runner->RunCaptureSplit(line);
    };

    auto const dispatched = runner->RunCaptureSplit(DispatchPreprocessCommand(cmd, argv));
    REQUIRE(dispatched.exitCode == 0);
    auto const worker = workerCompile(*prologue + dispatched.out, "worker");
    INFO(worker.out << worker.err);
    CHECK(worker.exitCode == 0);

    // The control: the same unit, sent as plain `/E` text, fails on the worker under `/WX`.
    std::vector<std::string> plain { clangCl,     "/nologo",
                                     "/E",        "/W3",
                                     "/WX",       "-imsvc" + rel(scratch.Path() / "sys"),
                                     "/DVALUE=7", rel(scratch.Path() / "tu.cpp") };
    auto const expanded = runner->RunCaptureSplit(plain);
    REQUIRE(expanded.exitCode == 0);
    CHECK(workerCompile(expanded.out, "plain").exitCode != 0);
}

// ---------------------------------------------------------------------------
// What the key cannot see (#1688, #1689, #1691, #1692, #1697, #1700)

TEST_CASE("A compile writing a GNU side file is not cached", "[cmdline][1691]")
{
    for (auto const* flag:
         { "-gsplit-dwarf", "-ftime-trace", "-ftime-trace=t.json", "-fstack-usage", "-save-temps", "-save-temps=obj" })
    {
        INFO("flag: " << flag);
        auto const cmd = Parse({ "g++", "-c", flag, "a.cpp", "-o", "a.o" });
        CHECK(cmd.sideArtefact);
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.gcnoPath.empty());
    }
    // The control: debug info IN the object is still cached.
    CHECK(Parse({ "g++", "-c", "-g", "a.cpp", "-o", "a.o" }).ParsedOk());
}

TEST_CASE("A gcov coverage compile is cached, and names the notes file a hit restores", "[cmdline][1796]")
{
    // The value carries the `.gcno` beside the object (#1796), so the line is cacheable --
    // and the flag STILL writes a second artefact, which is what keeps it off a worker.
    for (auto const* compiler: { "g++", "gcc", "clang++", "clang" })
    {
        for (auto const* flag: { "--coverage", "-coverage", "-ftest-coverage" })
        {
            INFO(compiler << " " << flag);
            auto const cmd = Parse({ compiler, "-c", flag, "src/a.cpp", "-o", "obj/a.cpp.o" });
            CHECK(cmd.ParsedOk());
            CHECK_FALSE(cmd.sideArtefact);
            CHECK(cmd.uncacheable.empty());
            CHECK(cmd.gcnoPath == "obj/a.cpp.gcno");
            CHECK(ProducesSideArtefact(flag, DriverOf(cmd.flavor)));
        }
    }
    // `-fprofile-arcs` alone writes no notes: the control that the path follows the FLAG.
    auto const arcs = Parse({ "g++", "-c", "-fprofile-arcs", "a.cpp", "-o", "a.o" });
    CHECK(arcs.ParsedOk());
    CHECK(arcs.gcnoPath.empty());
}

TEST_CASE("The coverage notes are named from the object path's last extension", "[cmdline][1796]")
{
    // Measured on gcc 16 and clang 22, which agree when nothing moves the file.
    struct Row
    {
        std::string_view object;
        std::string_view notes;
    };
    for (auto const& row: std::to_array<Row>({
             { .object = "d/x.cpp.o", .notes = "d/x.cpp.gcno" },
             { .object = "x.o", .notes = "x.gcno" },
             { .object = "x", .notes = "x.gcno" },
             { .object = "d.dir/x", .notes = "d.dir/x.gcno" },
             { .object = R"(d.dir\x.obj)", .notes = R"(d.dir\x.gcno)" },
             { .object = "/abs/build/CMakeFiles/t.dir/a.cpp.o", .notes = "/abs/build/CMakeFiles/t.dir/a.cpp.gcno" },
         }))
    {
        INFO(row.object);
        CHECK(GcovNotesPathFor(row.object) == std::optional<std::string> { row.notes });
    }
    // A dotfile is where the two disagree -- `-o .x` writes `.x.gcno` under gcc 16 and
    // `.gcno` under clang 22 -- so no path is named, and the line is not cached.
    for (auto const* object: { ".x", "d/.x", R"(d\.x)" })
    {
        INFO(object);
        CHECK_FALSE(GcovNotesPathFor(object).has_value());
    }
    // A dotfile WITH an extension has a stem both agree on.
    CHECK(GcovNotesPathFor("d/.x.o") == std::optional<std::string> { "d/.x.gcno" });
    for (auto const* compiler: { "g++", "clang++" })
    {
        INFO(compiler);
        auto const cmd = Parse({ compiler, "-c", "--coverage", "a.cpp", "-o", "obj/.x" });
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.gcnoPath.empty());
        CHECK(cmd.uncacheable.contains("dotfile"));
    }
}

TEST_CASE("Whether a compile writes coverage notes is read as the compilers read it", "[cmdline][1796]")
{
    // Measured on gcc 16 and clang 22: `-ftest-coverage` / `-fno-test-coverage` are last-wins,
    // while `--coverage` and `-coverage` write the notes wherever `-fno-test-coverage` stands,
    // and `-fno-profile-arcs` takes nothing away. A line misread as writing notes would store
    // whatever `.gcno` an earlier build left at the path beside a fresh object.
    struct Row
    {
        std::vector<std::string> flags;
        bool notes;
    };
    for (auto const& row: std::to_array<Row>({
             { .flags = { "-fprofile-arcs", "-ftest-coverage", "-fno-test-coverage" }, .notes = false },
             { .flags = { "-ftest-coverage", "-fno-test-coverage" }, .notes = false },
             { .flags = { "-fno-test-coverage", "-ftest-coverage" }, .notes = true },
             { .flags = { "-ftest-coverage", "-fno-test-coverage", "-ftest-coverage" }, .notes = true },
             { .flags = { "--coverage", "-fno-test-coverage" }, .notes = true },
             { .flags = { "-coverage", "-fno-test-coverage" }, .notes = true },
             { .flags = { "-fno-test-coverage", "--coverage" }, .notes = true },
             { .flags = { "--coverage", "-fno-profile-arcs" }, .notes = true },
             { .flags = { "-fno-test-coverage" }, .notes = false },
         }))
    {
        for (auto const* compiler: { "g++", "clang++" })
        {
            std::vector<std::string> argv { compiler, "-c", "a.cpp", "-o", "a.o" };
            argv.insert(argv.end(), row.flags.begin(), row.flags.end());
            auto const cmd = Parse(argv);
            INFO(compiler << " " << row.flags.size() << " flags, last " << row.flags.back());
            CHECK(cmd.ParsedOk());
            CHECK(cmd.gcnoPath == (row.notes ? "a.gcno" : ""));
        }
    }
}

TEST_CASE("A coverage compile whose notes an argument moves is not cached, and says which", "[cmdline][1796]")
{
    struct Row
    {
        std::vector<std::string> extra;
        std::string_view named;
    };
    for (auto const& row: std::to_array<Row>({
             { .extra = { "-fprofile-note=/tmp/n.gcno" }, .named = "-fprofile-note" },
             { .extra = { "-dumpdir", "aux/" }, .named = "-dumpdir" },
             { .extra = { "-dumpbase", "a" }, .named = "-dumpbase" },
             { .extra = { "-dumpbase-ext", ".cpp" }, .named = "-dumpbase" },
         }))
    {
        INFO(row.named);
        std::vector<std::string> argv { "g++", "-c", "--coverage", "a.cpp", "-o", "a.o" };
        argv.insert(argv.end(), row.extra.begin(), row.extra.end());
        auto const cmd = Parse(argv);
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.notCacheable == NotCacheable::UncacheableFlag);
        CHECK(cmd.uncacheable.starts_with(row.named));
        CHECK(cmd.gcnoPath.empty());
        CHECK(DescribeNotCacheable(cmd).contains("coverage notes"));

        // The control: without coverage the same argument moves nothing a hit restores.
        std::vector<std::string> plain { "g++", "-c", "a.cpp", "-o", "a.o" };
        plain.insert(plain.end(), row.extra.begin(), row.extra.end());
        CHECK(Parse(plain).uncacheable.empty());
    }
    // `-fprofile-dir` leaves the notes beside the object, so it moves nothing this table
    // answers for. (What it embeds in the object is the root-binding scan's question.)
    CHECK(Parse({ "g++", "-c", "--coverage", "-fprofile-dir=prof", "a.cpp", "-o", "a.o" }).ParsedOk());
}

TEST_CASE("Coverage spellings a hit cannot restore stay side-artefact compiles", "[cmdline][1796]")
{
    // A cc1 option that names the notes file, and the coverage flag carried through a
    // clang-cl pass-through, whose notes nothing measured where clang-cl writes.
    CHECK(Parse({ "clang++", "-c", "-Xclang", "-coverage-notes-file=n.gcno", "a.cpp", "-o", "a.o" }).sideArtefact);
    auto const passed = Parse({ "clang-cl", "/c", "/clang:--coverage", "a.cpp", "/Foa.obj" });
    CHECK(passed.sideArtefact);
    CHECK_FALSE(passed.ParsedOk());
    CHECK(passed.gcnoPath.empty());
}

TEST_CASE("clang-cl's coverage flags write notes beside the object, and are not cached", "[cmdline]")
{
    // `clang-cl --coverage /c a.cpp /Foa.obj` writes `a.gcno` (measured, clang-cl 22), and the
    // GNU-only rows let the line through: a hit restored `a.obj` without its notes.
    for (auto const* flag: { "--coverage", "-coverage" })
    {
        INFO(flag);
        auto const cmd = Parse({ "clang-cl", "/c", flag, "a.cpp", "/Foa.obj" });
        CHECK(cmd.sideArtefact);
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.gcnoPath.empty());
        CHECK(ProducesSideArtefact(flag, DriverOf(Flavor::ClangCl)));
    }
    // `cl` is not clang-cl, and the spelling means nothing to it a hit cannot reproduce.
    CHECK_FALSE(ProducesSideArtefact("-coverage", DriverOf(Flavor::Cl)));
    // clang-cl ignores `-ftest-coverage` (measured): no notes, so nothing to refuse.
    CHECK(Parse({ "clang-cl", "/c", "-ftest-coverage", "a.cpp", "/Foa.obj" }).ParsedOk());
}

TEST_CASE("A coverage compile is never dispatched", "[cmdline][1796]")
{
    // A worker returns the object alone, so the notes would be missing or another build's --
    // refused by the launcher before it asks for a lease.
    std::vector<std::string> const argv { "g++", "--coverage", "-c", "a.cpp", "-o", "a.o" };
    auto const remote = RemoteCompileArgs(Parse(argv), argv, {});
    REQUIRE_FALSE(remote.has_value());
    CHECK(remote.error().contains("coverage notes"));

    // The control: the same line without coverage is dispatchable.
    std::vector<std::string> const plain { "g++", "-c", "a.cpp", "-o", "a.o" };
    CHECK(RemoteCompileArgs(Parse(plain), plain, {}).has_value());
}

TEST_CASE("A clang module interface unit is cached, and names the BMI a hit restores", "[cmdline][1796]")
{
    // What CMake 4.3 hands clang 22 for an interface unit, its `@modmap` expanded: the value
    // carries the BMI beside the object, so the line is cacheable and names the file.
    auto const cmake = Parse({ "clang++",
                               "-std=c++20",
                               "-MD",
                               "-MT",
                               "CMakeFiles/app.dir/m.cppm.o",
                               "-MF",
                               "CMakeFiles/app.dir/m.cppm.o.d",
                               "-x",
                               "c++-module",
                               "-fmodule-output=CMakeFiles/app.dir/m.pcm",
                               "-o",
                               "CMakeFiles/app.dir/m.cppm.o",
                               "-c",
                               "/src/m.cppm" });
    CHECK(cmake.ParsedOk());
    CHECK_FALSE(cmake.sideArtefact);
    CHECK(cmake.uncacheable.empty());
    CHECK(cmake.bmiPath == "CMakeFiles/app.dir/m.pcm");

    // A bare `-fmodule-output` puts it beside the object, for every extension clang compiles
    // as an interface unit and for any source `-x c++-module` makes one.
    struct Row
    {
        std::vector<std::string> argv;
        std::string_view bmi;
    };
    for (auto const& row: std::to_array<Row>({
             { .argv = { "clang++", "-c", "-fmodule-output", "m.cppm", "-o", "d/m.cppm.o" }, .bmi = "d/m.cppm.pcm" },
             { .argv = { "clang++", "-c", "-fmodule-output", "m.ccm", "-o", "d/m.o" }, .bmi = "d/m.pcm" },
             { .argv = { "clang++", "-c", "-fmodule-output", "m.cxxm", "-o", "m" }, .bmi = "m.pcm" },
             { .argv = { "clang-22", "-c", "-fmodule-output", "m.c++m", "-o", "m.o" }, .bmi = "m.pcm" },
             { .argv = { "clang++", "-c", "-x", "c++-module", "m.cpp", "-fmodule-output", "-o", "m.o" }, .bmi = "m.pcm" },
             { .argv = { "clang++", "-c", "-xc++-module", "m.ixx", "-fmodule-output", "-o", "m.o" }, .bmi = "m.pcm" },
             // `-x none` hands the choice back to the extension.
             { .argv = { "clang++", "-c", "-x", "c", "-x", "none", "m.cppm", "-fmodule-output", "-o", "m.o" },
               .bmi = "m.pcm" },
             // A joined spelling wins over a bare one wherever either stands, and the last
             // joined one wins -- measured with clang 22.
             { .argv = { "clang++", "-c", "-fmodule-output=a.pcm", "-fmodule-output", "m.cppm", "-o", "m.o" },
               .bmi = "a.pcm" },
             { .argv = { "clang++", "-c", "-fmodule-output", "-fmodule-output=a.pcm", "m.cppm", "-o", "m.o" },
               .bmi = "a.pcm" },
             { .argv = { "clang++", "-c", "-fmodule-output=a.pcm", "-fmodule-output=b.pcm", "m.cppm", "-o", "m.o" },
               .bmi = "b.pcm" },
         }))
    {
        INFO(row.argv[0] << " ... " << row.argv[3] << " " << row.argv[4]);
        auto const cmd = Parse(row.argv);
        CHECK(cmd.ParsedOk());
        CHECK_FALSE(cmd.sideArtefact);
        CHECK(cmd.bmiPath == row.bmi);
    }
}

TEST_CASE("The BMI beside an object is named from the object path's last extension", "[cmdline][1796]")
{
    // clang 22's bare `-fmodule-output`, measured: the rule the coverage notes follow.
    CHECK(ModuleInterfacePathFor("d/m.cppm.o") == std::optional<std::string> { "d/m.cppm.pcm" });
    CHECK(ModuleInterfacePathFor("m.o") == std::optional<std::string> { "m.pcm" });
    CHECK(ModuleInterfacePathFor("m") == std::optional<std::string> { "m.pcm" });
    CHECK(ModuleInterfacePathFor("d.dir/m") == std::optional<std::string> { "d.dir/m.pcm" });
    CHECK_FALSE(ModuleInterfacePathFor("d/.x").has_value());
}

TEST_CASE("A module interface unit whose BMI a hit could not place is not cached", "[cmdline][1796]")
{
    struct Row
    {
        std::vector<std::string> argv;
        std::string_view because; ///< Part of the reason, or empty for a side-artefact refusal.
    };
    for (auto const& row: std::to_array<Row>({
             // No `-fmodule-output`: clang 22 writes the BMI only under reduced BMIs.
             { .argv = { "clang++", "-c", "m.cppm", "-o", "m.o" }, .because = "without -fmodule-output" },
             { .argv = { "clang++", "-c", "-x", "c++-module", "m.cpp", "-o", "m.o" }, .because = "without -fmodule-output" },
             { .argv = { "clang++", "-c", "-fmodule-output=", "m.cppm", "-o", "m.o" }, .because = "names no file" },
             { .argv = { "clang++", "-c", "-fmodule-output", "m.cppm", "-o", "d/.x" }, .because = "dotfile" },
             // A BMI-only compile writes no object at all.
             { .argv = { "clang++", "--precompile", "m.cppm", "-fmodule-output", "-o", "m.pcm" }, .because = {} },
             { .argv = { "clang++", "-c", "--precompile", "m.cppm", "-o", "m.pcm" }, .because = {} },
             // Not an interface unit to clang, so its module output is a side artefact as before:
             // `.ixx` is no clang extension, `-x c++` overrides `.cppm`, and an `-x` after the
             // source does not reach it.
             { .argv = { "clang++", "-c", "-fmodule-output", "m.ixx", "-o", "m.o" }, .because = {} },
             { .argv = { "clang++", "-c", "-x", "c++", "m.cppm", "-fmodule-output", "-o", "m.o" }, .because = {} },
             { .argv = { "clang++", "-c", "m.cpp", "-x", "c++-module", "-fmodule-output", "-o", "m.o" }, .because = {} },
             { .argv = { "clang++", "-c", "-fmodule-output=a.pcm", "a.cpp", "-o", "a.o" }, .because = {} },
         }))
    {
        auto const cmd = Parse(row.argv);
        INFO(DescribeNotCacheable(cmd));
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.bmiPath.empty());
        if (row.because.empty())
            CHECK(cmd.sideArtefact);
        else
            CHECK(DescribeNotCacheable(cmd).contains(row.because));
    }
}

TEST_CASE("A module interface unit that also reads a BMI stays refused for it", "[cmdline][1796][1802]")
{
    // An interface that imports another module carries `-fmodule-file=` (#1802): it writes
    // a BMI the value can carry and reads one the key cannot see, and the read decides.
    for (auto const* reads: { "-fmodule-file=other=o.pcm", "-fprebuilt-module-path=pcms", "-fmodules" })
    {
        INFO(reads);
        auto const cmd = Parse({ "clang++", "-c", reads, "-fmodule-output=m.pcm", "m.cppm", "-o", "m.o" });
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.notCacheable == NotCacheable::ReadsModuleInterface);
    }
}

TEST_CASE("Only clang's module interface units are cached with their BMI", "[cmdline][1796]")
{
    // GCC writes its interface through a module mapper into `gcm.cache/`, and MSVC through
    // `/interface` and `/ifcOutput`: neither is placed here, so both stay refused -- and a
    // GNU driver NAMED gcc is not read as clang whatever it may turn out to be.
    for (auto const& argv: std::to_array<std::vector<std::string>>({
             { "g++", "-c", "-fmodule-output=m.pcm", "m.cppm", "-o", "m.o" },
             { "c++", "-c", "-fmodule-output", "m.cppm", "-o", "m.o" },
             { "gcc", "-c", "-x", "c++-module", "-fmodule-output=m.pcm", "m.cpp", "-o", "m.o" },
             { "g++", "-c", "-fmodules-ts", "-x", "c++", "m.cppm", "-o", "m.o" },
             { "cl", "/c", "/interface", "/ifcOutputm.ifc", "m.ixx", "/Fom.obj" },
             { "cl", "/c", "m.ixx", "/Fom.obj" },
             { "clang-cl", "/c", "/clang:-fmodule-output=m.pcm", "m.cppm", "/Fom.obj" },
         }))
    {
        INFO(argv.front() << " " << argv[2]);
        auto const cmd = Parse(argv);
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.bmiPath.empty());
    }
}

TEST_CASE("A module interface unit cached with its BMI is never dispatched", "[cmdline][1796]")
{
    // A worker returns the object alone, so the BMI would be missing or another build's.
    std::vector<std::string> const argv { "clang++", "-c", "-fmodule-output=m.pcm", "m.cppm", "-o", "m.o" };
    auto const cmd = Parse(argv);
    REQUIRE(cmd.ParsedOk());
    auto const remote = RemoteCompileArgs(cmd, argv, {});
    REQUIRE_FALSE(remote.has_value());
    CHECK(remote.error().contains("BMI"));
}

TEST_CASE("Only a clang banner is evidence of clang", "[cmdline][1796]")
{
    CHECK(IsClangBanner("clang version 22.1.8 (Fedora 22.1.8-4.fc44)"));
    CHECK(IsClangBanner("Apple clang version 17.0.0 (clang-1700.0.13.5)"));
    CHECK_FALSE(IsClangBanner("g++ (GCC) 16.2.1 20260819 (Red Hat 16.2.1-2)"));
    CHECK_FALSE(IsClangBanner("clang++"));
}

TEST_CASE("A compile depending on what the key cannot see is not cached, and says why", "[cmdline][1688][1692]")
{
    for (auto const* flag: { "-march=native",
                             "-mcpu=native",
                             "-mtune=native",
                             "-fprofile-use",
                             "-fprofile-use=p.gcda",
                             "-fprofile-sample-use=p.prof",
                             "-fauto-profile=p.afdo",
                             "-fprofile-instr-use=p.profdata",
                             "-fplugin=x.so",
                             "-fpass-plugin=x.so",
                             "-specs=my.specs",
                             "--specs=my.specs",
                             "-B/opt/gcc",
                             "-fprofile-prefix-path=/home/ci/co" })
    {
        INFO("flag: " << flag);
        auto const cmd = Parse({ "g++", "-c", flag, "a.cpp", "-o", "a.o" });
        CHECK_FALSE(cmd.ParsedOk());
        CHECK_FALSE(cmd.uncacheable.empty());
        CHECK_FALSE(cmd.sideArtefact);
    }
    // The controls: a NAMED architecture is what the key already hashes, and the clang-cl
    // pass-through of a refused flag is refused too.
    CHECK(Parse({ "g++", "-c", "-march=x86-64-v3", "a.cpp", "-o", "a.o" }).ParsedOk());
    // #1799: `-fprofile-dir` alone leaves a whole path in the object, which the root-binding
    // scan finds; it is stripping a prefix off that path that leaves nothing to find.
    CHECK(Parse({ "g++", "-c", "-fprofile-arcs", "-fprofile-dir=X", "a.cpp", "-o", "a.o" }).ParsedOk());
    CHECK(Parse({ "g++", "-c", "-fprofile-prefix-map=/home/ci/co=.", "a.cpp", "-o", "a.o" }).ParsedOk());
    CHECK_FALSE(Parse({ "clang-cl", "/c", "/clang:-march=native", "a.cpp", "/Foa.obj" }).ParsedOk());
}

TEST_CASE("A -MD without -MF names a depfile the launcher cannot reproduce", "[cmdline][1689]")
{
    auto const unnamed = Parse({ "gcc", "-MMD", "-MP", "-c", "a.c", "-o", "a.o" });
    CHECK_FALSE(unnamed.ParsedOk());
    CHECK(unnamed.uncacheable.contains("-MF"));
    CHECK_FALSE(Parse({ "gcc", "-Wp,-MMD,a.d", "-c", "a.c", "-o", "a.o" }).ParsedOk());
    // The control: CMake's spelling names the file, and is cached.
    auto const named = Parse({ "gcc", "-MD", "-MT", "a.o", "-MF", "a.o.d", "-c", "a.c", "-o", "a.o" });
    CHECK(named.ParsedOk());
    CHECK(named.uncacheable.empty());
}

TEST_CASE("A -x after the source does not decide the dispatched language", "[dispatch][1697]")
{
    // gcc ignores a `-x` after the last input: `gcc -c x.c -x c++` compiles C.
    std::vector<std::string> const trailing { "gcc", "-c", "x.c", "-x", "c++", "-o", "x.o" };
    auto const remote =
        RemoteCompileArgs(ParseCommand(trailing, SlashArguments::OptionsOnly), trailing, /*targetTriple=*/ {});
    REQUIRE(remote.has_value());
    CHECK(std::ranges::contains(*remote, "cpp-output"));
    CHECK_FALSE(std::ranges::contains(*remote, "c++-cpp-output"));

    // The control: one BEFORE the source decides it.
    std::vector<std::string> const leading { "gcc", "-c", "-x", "c++", "x.c", "-o", "x.o" };
    auto const remoteLeading =
        RemoteCompileArgs(ParseCommand(leading, SlashArguments::OptionsOnly), leading, /*targetTriple=*/ {});
    REQUIRE(remoteLeading.has_value());
    CHECK(std::ranges::contains(*remoteLeading, "c++-cpp-output"));
}

TEST_CASE("A depfile's rule is read off -MT, -MQ and -MP", "[dispatch][1696]")
{
    std::vector<std::string> const argv { "g++", "-MD", "-MT", "obj/a.o", "-MQ", "lib$ a.o", "-MP",
                                          "-MF", "a.d", "-c",  "a.cpp",   "-o",  "a.o" };
    auto const rules = DepFileRulesOf(ParseCommand(argv, SlashArguments::OptionsOnly), argv);
    CHECK(rules.targets == std::vector<std::string> { "obj/a.o", R"(lib$$\ a.o)" });
    CHECK(rules.phonyPerDependency);

    // No -MT/-MQ: the object, quoted for make. No -MP: no phony rules.
    std::vector<std::string> const plain { "g++", "-MD", "-MF", "a.d", "-c", "a.cpp", "-o", "my obj.o" };
    auto const defaults = DepFileRulesOf(ParseCommand(plain, SlashArguments::OptionsOnly), plain);
    CHECK(defaults.targets == std::vector<std::string> { R"(my\ obj.o)" });
    CHECK_FALSE(defaults.phonyPerDependency);
}

TEST_CASE("Every -include and every dependency names a .gch candidate, for GNU drivers only", "[cmdline][1700]")
{
    std::vector<std::string> const argv { "g++", "-include", "pch.h", "-includeother.h", "-c", "a.cpp", "-o", "a.o" };
    std::vector<std::string> const deps { "inc/a.hpp" };
    CHECK(ImplicitPrecompiledHeaderCandidates(argv, DriverFamily::Gnu, deps)
          == std::vector<std::string> { "pch.h.gch", "other.h.gch", "inc/a.hpp.gch" });
    CHECK(ImplicitPrecompiledHeaderCandidates(argv, DriverFamily::Msvc, deps).empty());
}

namespace
{

/// @param argv A command line. @param slashes What a leading `/` may mean.
/// @return It parsed under that convention.
ParsedCommand ParseUnder(std::vector<std::string> const& argv, SlashArguments slashes)
{
    return ParseCommand(std::span<std::string const> { argv }, slashes);
}

} // namespace

TEST_CASE("An absolute POSIX source on an MSVC-family line is the source where paths open with a slash",
          "[launcher][msvc][1785]")
{
    // #1785: msvc-wine's cl and clang-cl on Linux, given the absolute source CMake always
    // writes. Read as an option, the line had no source and was passed through uncached
    // in silence. Each row runs under BOTH conventions: the host decides, and each
    // direction must hold on every host this builds on.
    struct Row
    {
        std::string_view what;
        std::vector<std::string> argv;
        std::string_view source;             ///< Under `MayNameAPath`; empty when not cacheable.
        std::optional<NotCacheable> refusal; ///< Under `MayNameAPath`.
    };
    auto const rows = std::to_array<Row>({
        { .what = "cl, absolute source",
          .argv = { "cl", "/nologo", "/c", "/home/u/src/hello.cpp", "/Fohello.obj" },
          .source = "/home/u/src/hello.cpp",
          .refusal = std::nullopt },
        { .what = "clang-cl, absolute source and joined absolute /Fo",
          .argv = { "clang-cl", "/nologo", "/c", "/tmp/pace/src/hello.cpp", "/Fo/tmp/pace/build/hello.obj" },
          .source = "/tmp/pace/src/hello.cpp",
          .refusal = std::nullopt },
        // A path clang-cl itself reads as `/U sers/x.cpp`: not the source, here as there.
        { .what = "a path a macro switch claims",
          .argv = { "clang-cl", "/c", "/Users/me/x.cpp", "/Fox.obj" },
          .source = {},
          .refusal = NotCacheable::NoSource },
        // ...and named after `--`, where clang-cl reads it as the file (CMake's rule).
        { .what = "the same path after --",
          .argv = { "clang-cl", "/c", "/Fox.obj", "--", "/Users/me/x.cpp" },
          .source = "/Users/me/x.cpp",
          .refusal = std::nullopt },
        // `/opt/...` is clang-cl's `/o` with a joined value: an output, not an input.
        { .what = "a path the joined /o claims",
          .argv = { "clang-cl", "/c", "/opt/proj/a.cpp", "/Foa.obj" },
          .source = {},
          .refusal = NotCacheable::NoSource },
        { .what = "the same /opt path after --",
          .argv = { "clang-cl", "/c", "/Foa.obj", "--", "/opt/proj/a.cpp" },
          .source = "/opt/proj/a.cpp",
          .refusal = std::nullopt },
        { .what = "a joined /Tp beside an absolute source",
          .argv = { "cl", "/c", "/abs/a.cpp", "/Tpb.cpp", "/Foa.obj" },
          .source = "/abs/a.cpp",
          .refusal = NotCacheable::SourceThroughSelector },
        { .what = "two absolute sources",
          .argv = { "cl", "/c", "/abs/a.cpp", "/abs/b.cpp", "/Foa.obj" },
          .source = {},
          .refusal = NotCacheable::AmbiguousSource },
        { .what = "an option, not a file",
          .argv = { "cl", "/c", "/std:c++20", "a.cpp", "/Foa.obj" },
          .source = "a.cpp",
          .refusal = std::nullopt },
    });
    for (auto const& row: rows)
    {
        INFO(row.what);
        auto const here = ParseUnder(row.argv, SlashArguments::MayNameAPath);
        CHECK(here.source == row.source);
        CHECK(here.notCacheable == row.refusal);
        CHECK(here.ParsedOk() == !row.refusal.has_value());

        // Under a Windows host, a leading `/` is an option, and the only source is one
        // spelled otherwise or named after `--`: a line cacheable here only through a
        // slash-led source has none there.
        auto const windows = ParseUnder(row.argv, SlashArguments::OptionsOnly);
        auto const slashLedSource =
            !row.refusal.has_value() && row.source.starts_with('/') && !std::ranges::contains(row.argv, "--");
        if (slashLedSource)
        {
            CHECK_FALSE(windows.ParsedOk());
            CHECK(windows.notCacheable == NotCacheable::NoSource);
        }
    }
}

TEST_CASE("A third source does not make an ambiguous line cacheable again", "[launcher][1785]")
{
    // The second source cleared the first; a third used to be taken as THE source.
    auto const cmd = ParseUnder({ "g++", "-c", "a.cpp", "b.cpp", "c.cpp", "-o", "a.o" }, SlashArguments::OptionsOnly);
    CHECK_FALSE(cmd.ParsedOk());
    CHECK(cmd.source.empty());
    CHECK(cmd.notCacheable == NotCacheable::AmbiguousSource);
}

TEST_CASE("Every line that is not cached says why", "[launcher][1785]")
{
    // #1785's second half: the fall-back was silent. One reason per row, and its sentence.
    struct Row
    {
        std::vector<std::string> argv;
        NotCacheable reason;
        std::string_view says;
    };
    auto const rows = std::to_array<Row>({
        { .argv = { "cl", "/c", "a.cpp", "/Foa.obj", "/Yustdafx.h" },
          .reason = NotCacheable::SideArtefact,
          .says = "second artefact" },
        { .argv = { "cl", "/EP", "a.cpp" }, .reason = NotCacheable::PreprocessOnly, .says = "preprocesses" },
        { .argv = { "cl", "a.cpp", "/Fea.exe" }, .reason = NotCacheable::NotCompileOnly, .says = "links" },
        { .argv = { "cl", "/c", "/Foa.obj" }, .reason = NotCacheable::NoSource, .says = "names the source" },
        { .argv = { "g++", "-c", "a.cpp" }, .reason = NotCacheable::NoObjectPath, .says = "object file" },
        { .argv = { "not-a-compiler", "-c", "a.cpp" }, .reason = NotCacheable::UnknownCompiler, .says = "not one" },
    });
    for (auto const& row: rows)
    {
        INFO(row.argv.front() << " ... " << row.says);
        auto const cmd = ParseUnder(row.argv, SlashArguments::OptionsOnly);
        CHECK_FALSE(cmd.ParsedOk());
        CHECK(cmd.notCacheable == row.reason);
        CHECK(DescribeNotCacheable(cmd).contains(row.says));
    }
    auto const cacheable = ParseUnder({ "cl", "/c", "a.cpp", "/Foa.obj" }, SlashArguments::OptionsOnly);
    CHECK(cacheable.ParsedOk());
    CHECK_FALSE(cacheable.notCacheable.has_value());
    CHECK(DescribeNotCacheable(cacheable).empty());
}

TEST_CASE("A source after -- never reaches a worker as a macro switch", "[dispatch][msvc][1785]")
{
    // `/Users/me/x.cpp` is `/U sers/...` to a matcher that does not know it is the source.
    std::vector<std::string> const argv { "clang-cl", "/DA", "/c", "/Fox.obj", "--", "/Users/me/x.cpp" };
    auto const prologue = DispatchedMacroPrologue(ParseUnder(argv, SlashArguments::MayNameAPath), argv);
    REQUIRE(prologue.has_value());
    CHECK(*prologue == "#define A 1\n");
}

TEST_CASE("Where the options end is decided once, by the parse", "[launcher][1785]")
{
    std::vector<std::string> const marked { "clang-cl", "/c", "/Fox.obj", "--", "x.cpp" };
    auto const cmd = ParseUnder(marked, SlashArguments::OptionsOnly);
    REQUIRE(cmd.endOfOptions.has_value());
    CHECK(OptionsEnd(cmd, marked) == 3);

    std::vector<std::string> const unmarked { "cl", "/c", "x.cpp", "/Fox.obj" };
    CHECK(OptionsEnd(ParseUnder(unmarked, SlashArguments::OptionsOnly), unmarked) == unmarked.size());
    // A command nobody parsed, and arguments shorter than the parse saw, never index past the end.
    CHECK(OptionsEnd(ParsedCommand {}, unmarked) == unmarked.size());
    CHECK(OptionsEnd(cmd, std::span<std::string const> { marked }.first(2)) == 2);
}

TEST_CASE("A source after -- is never read as a language selector", "[dispatch][msvc][1785]")
{
    // `/Tcache/x.c` is clang-cl's `/Tc` -- unless it follows `--`, where it is the file. The
    // dispatched language walk went past `--` and refused the job over it.
    std::vector<std::string> const argv { "clang-cl", "/c", "/Fox.obj", "--", "/Tcache/x.c" };
    auto const cmd = ParseUnder(argv, SlashArguments::MayNameAPath);
    REQUIRE(cmd.ParsedOk());
    REQUIRE(cmd.source == "/Tcache/x.c");
    auto const remote = RemoteCompileArgs(cmd, argv, {});
    INFO((remote.has_value() ? std::string { "dispatched" } : remote.error()));
    REQUIRE(remote.has_value());
    CHECK_FALSE(std::ranges::contains(*remote, "/Tcache/x.c"));
    CHECK_FALSE(std::ranges::contains(*remote, "--"));
}

TEST_CASE("A source after -- reaches both preprocess lines verbatim", "[launcher][dispatch][msvc][1785]")
{
    // `/Foobar/unit.cpp` is clang-cl's joined `/Fo` -- unless it follows `--`, where it is
    // the file. Both preprocess builders walked past `--` and dropped it as an output
    // switch, leaving a line with no input at all.
    std::vector<std::string> const argv { "clang-cl", "/c", "/Foa.obj", "--", "/Foobar/unit.cpp" };
    auto const cmd = ParseUnder(argv, SlashArguments::MayNameAPath);
    REQUIRE(cmd.ParsedOk());
    REQUIRE(cmd.source == "/Foobar/unit.cpp");
    auto const tail = std::vector<std::string> { "--", "/Foobar/unit.cpp" };
    auto const endsWithInput = [&tail](std::vector<std::string> const& line) {
        return line.size() >= tail.size() && std::ranges::equal(std::span { line }.last(tail.size()), tail);
    };
    auto const keyed = PreprocessCommand(cmd, argv, {});
    auto const dispatched = DispatchPreprocessCommand(cmd, argv);
    CHECK(endsWithInput(keyed));
    CHECK(endsWithInput(dispatched));
    // The output switch BEFORE `--` is still dropped from both: only the inputs are verbatim.
    CHECK_FALSE(std::ranges::contains(keyed, "/Foa.obj"));
    CHECK_FALSE(std::ranges::contains(dispatched, "/Foa.obj"));
}
