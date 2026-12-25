// SPDX-License-Identifier: Apache-2.0
#include "HitVerification.hpp"
#include "ReplayVerification.hpp"
#include "Stats.hpp"
#include "StreamGrammar.hpp"

#include <Pace/CompileCache/PathCanon.hpp>

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace Pace;
using namespace Pace::Cc;

namespace
{

/// The three regions of a GNU compile's value: stdout, stderr, the depfile.
/// @param diagnostics What the compiler printed on stderr. @param depfile The depfile's text.
/// @return The regions, in stored order.
std::vector<TextRegion> Gnu(std::string diagnostics, std::string depfile)
{
    return { { .grammar = StreamGrammar(Flavor::Gcc), .bytes = {} },
             { .grammar = StreamGrammar(Flavor::Gcc), .bytes = std::move(diagnostics) },
             { .grammar = PathCanon::Grammar::GccDepfile, .bytes = std::move(depfile) } };
}

/// The two regions of a `cl` compile's value, notes and diagnostics together on stdout.
/// @param text The stdout text. @return The regions, in stored order.
std::vector<TextRegion> Cl(std::string text)
{
    return { { .grammar = StreamGrammar(Flavor::Cl), .bytes = std::move(text) },
             { .grammar = StreamGrammar(Flavor::Cl), .bytes = {} } };
}

constexpr auto Source = "/home/dev/proj/a.cpp";
PathCanon::Layout const Posix { .sourceRoot = "/home/dev/proj", .buildTree = "/home/dev/proj/build" };
PathCanon::Layout const Windows { .sourceRoot = R"(D:\Project)", .buildTree = R"(D:\Project\out)" };

} // namespace

TEST_CASE("A replayed depfile that lacks a header this compile read is found", "[launcher][verify][1707]")
{
    auto const served = Gnu({}, "a.o: /home/dev/proj/a.cpp /home/dev/proj/inc/a.h\n");
    auto const fresh = Gnu({}, "a.o: /home/dev/proj/a.cpp /home/dev/proj/inc/a.h /home/dev/proj/inc/new.h\n");

    CHECK(CompareReplay(served, fresh, Source, Posix, "/home/dev/proj/build").missingDependency
          == "/home/dev/proj/inc/new.h");
    // The other way round costs a rebuild and hides nothing, so it is no finding.
    CHECK(CompareReplay(fresh, served, Source, Posix, "/home/dev/proj/build") == ReplayDifference {});
}

TEST_CASE("One dependency under two spellings is one dependency", "[launcher][verify][1707]")
{
    auto const fresh = Gnu({}, "a.o: /home/dev/proj/a.cpp /home/dev/proj/inc/a.h /home/dev/proj/build/gen.h\n");
    // Relative against the working directory, through a `..`, and in another order.
    auto const served = Gnu({}, "a.o: gen.h ../inc/a.h /home/dev/proj/src/../a.cpp\n");
    CHECK(CompareReplay(served, fresh, Source, Posix, "/home/dev/proj/build") == ReplayDifference {});
    // The directory is what makes it so: from another one, the same words name other files.
    CHECK(CompareReplay(served, fresh, Source, Posix, "/home/dev/proj/build/sub").missingDependency.has_value());

    auto const notes = Cl("Note: including file: D:\\Project\\inc/A.h\r\n");
    auto const otherSpelling = Cl("Note: including file:  d:\\project\\src\\..\\INC\\a.h\r\n");
    CHECK(CompareReplay(notes, otherSpelling, R"(D:\Project\a.cpp)", Windows, R"(D:\Project\out)") == ReplayDifference {});
}

TEST_CASE("Only the headers this build answers for are compared", "[launcher][verify][1707]")
{
    // Another machine's system headers, which the cache shares across by design.
    auto const served = Gnu({}, "a.o: /home/dev/proj/a.cpp /usr/include/c++/14/vector\n");
    auto const fresh = Gnu({}, "a.o: /home/dev/proj/a.cpp /opt/gcc/include/c++/14/vector\n");
    CHECK(CompareReplay(served, fresh, Source, Posix, "/home/dev/proj/build") == ReplayDifference {});
}

TEST_CASE("The translation unit is the rule's own input, never a missing dependency", "[launcher][verify][1707]")
{
    // Stored by a compile of the same text under another name.
    auto const served = Gnu({}, "a.o: /home/dev/proj/other/a.cpp /home/dev/proj/inc/a.h\n");
    auto const fresh = Gnu({}, "a.o: ../a.cpp /home/dev/proj/inc/a.h\n");
    CHECK(CompareReplay(served, fresh, Source, Posix, "/home/dev/proj/build") == ReplayDifference {});
}

TEST_CASE("cl's include notes are its dependency record and no part of its output", "[launcher][verify][1707]")
{
    auto const served = Cl("a.cpp\r\nNote: including file: D:\\Project\\inc\\a.h\r\n");
    auto const fresh = Cl("a.cpp\r\nNote: including file: D:\\Project\\inc\\a.h\r\n"
                          "Note: including file:  D:\\Project\\inc\\new.h\r\n");

    auto const difference = CompareReplay(served, fresh, R"(D:\Project\a.cpp)", Windows, R"(D:\Project\out)");
    CHECK(difference.missingDependency == R"(D:\Project\inc\new.h)");
    CHECK(difference.output == std::nullopt);
}

TEST_CASE("Output that differs is named by its first differing line", "[launcher][verify][1707]")
{
    constexpr auto Depfile = "a.o: /home/dev/proj/a.cpp\n";
    auto const quiet = Gnu({}, Depfile);
    auto const one = Gnu("first warning\nsecond warning\n", Depfile);
    auto const other = Gnu("first warning\nsecond notice\n", Depfile);

    CHECK(CompareReplay(one, one, Source, Posix, "/home/dev/proj/build") == ReplayDifference {});
    CHECK(CompareReplay(one, other, Source, Posix, "/home/dev/proj/build").output == "second notice");
    CHECK(CompareReplay(quiet, one, Source, Posix, "/home/dev/proj/build").output == "first warning");
    // The replay said more than this compile does: the line it added is the one named.
    CHECK(CompareReplay(one, quiet, Source, Posix, "/home/dev/proj/build").output == "first warning");
    CHECK(CompareReplay(one, Gnu("first warning\n", Depfile), Source, Posix, "/home/dev/proj/build").output
          == "second warning");
}

TEST_CASE("A record that lacks a dependency rejects the hit whatever its object says", "[launcher][verify][1707]")
{
    ReplayDifference const lacking { .missingDependency = "/p/new.h", .output = "a warning" };
    auto const judged = [&lacking](HitVerdict verdict) {
        return JudgeReplay({ .verdict = verdict, .comparison = std::nullopt, .detail = "object detail" }, lacking);
    };

    for (auto const verdict: { HitVerdict::Matched,
                               HitVerdict::ForeignBuildPath,
                               HitVerdict::Nondeterministic,
                               HitVerdict::Unsupported,
                               HitVerdict::Inconclusive })
    {
        auto const found = judged(verdict);
        CHECK(found.verdict == HitVerdict::WrongDependencies);
        CHECK(found.detail.contains("/p/new.h"));
        // What a clean comparison overlooked -- the clock -- is not this finding's business.
        CHECK(found.detail.contains("object detail") == (verdict != HitVerdict::Matched));
    }

    auto const wrongObject = judged(HitVerdict::Mismatched);
    CHECK(wrongObject.verdict == HitVerdict::Mismatched);
    CHECK(wrongObject.detail.contains("/p/new.h"));
    CHECK(wrongObject.detail.contains("object detail"));

    // No fresh compile succeeded, so there is no record to judge by.
    CHECK(judged(HitVerdict::NotChecked).verdict == HitVerdict::NotChecked);
    CHECK(judged(HitVerdict::FreshCompileFailed).verdict == HitVerdict::FreshCompileFailed);

    auto const line = DescribeVerdict(judged(HitVerdict::Matched), "objkey-v7:abcdef");
    CHECK(line.contains("WRONG DEPENDENCIES"));
    CHECK(line.contains("objkey-v7:abcdef"));
    CHECK(line.contains("/p/new.h"));
    CHECK_FALSE(line.contains("WRONG OBJECT"));
    CHECK(OutcomeOfServedHit(HitVerdict::WrongDependencies) == Outcome::VerifyMismatch);
}

TEST_CASE("Differing output is said and still a hit", "[launcher][verify][1707]")
{
    ReplayDifference const differing { .missingDependency = std::nullopt, .output = "a warning" };
    auto const found = JudgeReplay({ .verdict = HitVerdict::Matched, .comparison = std::nullopt, .detail = {} }, differing);
    CHECK(found.verdict == HitVerdict::OutputDiffers);
    CHECK(OutcomeOfServedHit(found.verdict) == Outcome::Hit);

    auto const line = DescribeVerdict(found, "objkey-v7:abcdef");
    CHECK(line.contains("DIFFERENT OUTPUT"));
    CHECK(line.contains("a warning"));
    CHECK_FALSE(line.contains("WRONG"));

    // It never hides what the object comparison found.
    CHECK(JudgeReplay({ .verdict = HitVerdict::Mismatched, .comparison = std::nullopt, .detail = {} }, differing).verdict
          == HitVerdict::Mismatched);
    // And a hit that reproduced everything stays exactly the clean answer it was.
    CHECK(JudgeReplay({ .verdict = HitVerdict::Matched, .comparison = std::nullopt, .detail = {} }, {}).verdict
          == HitVerdict::Matched);
}
