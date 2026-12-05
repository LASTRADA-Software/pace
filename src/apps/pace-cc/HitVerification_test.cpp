// SPDX-License-Identifier: Apache-2.0
#include "HitVerification.hpp"
#include "Stats.hpp"
#include "StubCoffTestSupport.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <tests/ScratchPath.hpp>

using namespace Pace;
using namespace Pace::Cc;
using namespace Pace::Cc::Test;

namespace
{

/// A checkout witness for cases that never reach a path-record-only difference.
/// @return False: no debug record names the checkout.
[[nodiscard]] bool NamesNothing(std::span<std::byte const> /*image*/)
{
    return false;
}

/// A checkout witness answering by whether @p image contains @p root anywhere -- a
/// stand-in for `DebugRecordsNameCheckout` over stubs whose only path is in `.debug$S`.
/// @param root The checkout's spelling to look for.
/// @return The witness.
[[nodiscard]] CheckoutWitness NamesRoot(std::string root)
{
    return [root = std::move(root)](std::span<std::byte const> image) {
        auto const text = std::string_view { reinterpret_cast<char const*>(image.data()), image.size() };
        return text.contains(root);
    };
}

/// Write @p bytes to a scratch file.
/// @param dir Where it goes.
/// @param name Its name.
/// @param bytes What it holds.
/// @return The path.
[[nodiscard]] std::filesystem::path WriteFile(std::filesystem::path const& dir,
                                              std::string_view name,
                                              std::string_view bytes)
{
    auto const path = dir / name;
    std::ofstream out { path, std::ios::binary };
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return path;
}

/// How many of @p count keys sample at @p rate.
/// @param count How many distinct keys to try.
/// @param rate The sampling rate.
/// @return The number sampled.
[[nodiscard]] std::size_t SampledOut(std::size_t count, unsigned rate)
{
    std::size_t sampled = 0;
    for (auto const i: std::views::iota(std::size_t { 0 }, count))
        if (ShouldVerifyHit(std::format("objkey-v3:{:016x}", i), rate))
            ++sampled;
    return sampled;
}

/// The sections the file-layer cases use: one, carrying data.
///
/// The builder itself is `StubCoffTestSupport.hpp` -- shared with
/// `ObjectEquivalence_test.cpp`, where the format is asserted. These cases are about
/// reaching the object comparison through the FILE layer, not about COFF.
/// @return One section of data.
[[nodiscard]] std::vector<StubSection> OneCodeSection()
{
    return { { .name = ".text$mn", .data = "CODE-AND-DATA" } };
}

/// An image as a byte string, for `WriteFile`.
/// @param image The bytes.
/// @return The same bytes.
[[nodiscard]] std::string ToString(std::vector<std::byte> const& image)
{
    return std::string { AsStringView(image) };
}

/// A stub object as a byte string, for `WriteFile`.
/// @param timestamp What to put in `TimeDateStamp`.
/// @return The image.
[[nodiscard]] std::string StubCoff(std::uint32_t timestamp)
{
    return ToString(BuildCoff(OneCodeSection(), timestamp));
}

/// Where `StubCoff` puts a byte that is section DATA.
///
/// Derived from the builder's own constants rather than spelled out, so a corruption
/// case cannot quietly start flipping a byte in the header -- part of which the
/// comparison is allowed to overlook, which would make the case pass for the
/// opposite of its stated reason.
constexpr std::size_t CodeByteOffset = StubFirstSectionDataAt(1) + 2;

} // namespace

TEST_CASE("Verification is off unless asked for", "[launcher][verify]")
{
    // The default, and it has to be: a verified hit costs a whole compile, so this is
    // for CI, a nightly, or somebody reproducing a report -- never for every build.
    CHECK(ParseVerificationRate("") == VerificationOff);
    CHECK_FALSE(ShouldVerifyHit("any-key", VerificationOff));
    CHECK(SampledOut(1'000, VerificationOff) == 0);
}

TEST_CASE("A rate of one verifies every hit", "[launcher][verify]")
{
    // What somebody reproducing #368 sets. Asserted separately from the modulo below
    // because it is the case a reader checks first and the one a rounding mistake
    // would break.
    CHECK(ParseVerificationRate("1") == 1);
    CHECK(SampledOut(200, 1) == 200);
}

TEST_CASE("The sampled share is about one in the rate", "[launcher][verify]")
{
    // Not an exact count, and it must not be: the whole point of hashing the key is
    // that no counter is shared between the thousands of launcher processes one build
    // spawns, so the rate is statistical rather than exact. What is asserted is the
    // ORDER -- a rule that sampled everything, or nothing, or a tenth of what it was
    // asked for is the failure worth catching, and any of those breaks these bounds.
    constexpr std::size_t Keys = 4'000;
    auto const tenth = SampledOut(Keys, 10);
    CHECK(tenth > Keys / 20);
    CHECK(tenth < Keys / 5);

    // And a rarer rate samples strictly less. Two rates that produced the same share
    // would mean the rate is being ignored, which every bound above would tolerate.
    CHECK(SampledOut(Keys, 100) < tenth);
}

TEST_CASE("Sampling is deterministic, so a reproduction reproduces", "[launcher][verify]")
{
    // The reason this is a hash of the key rather than a draw. `pace-cc` is
    // spawned once per translation unit, so a per-process RNG is seeded thousands of
    // times in one build: the rate would be uncontrollable, and -- worse -- a unit
    // that verified once would not verify again, which is exactly what somebody
    // chasing a wrong object needs it to do.
    for (auto const* key: { "objkey-v3:aaaa", "objkey-v3:bbbb", "objkey-v3:cccc" })
    {
        INFO("key " << key);
        CHECK(ShouldVerifyHit(key, 7) == ShouldVerifyHit(key, 7));
    }

    // Different keys are not all the same answer, which is what a hash that ignored
    // its input would produce and what every bound above would still tolerate.
    std::size_t distinct = 0;
    for (auto const* key: { "a", "b", "c", "d", "e", "f", "g", "h" })
        if (ShouldVerifyHit(key, 2))
            ++distinct;
    CHECK(distinct > 0);
    CHECK(distinct < 8);
}

TEST_CASE("A rate that is not a whole number reads as off", "[launcher][verify]")
{
    // The opposite of how this project treats a malformed FLAG, and deliberate: this
    // variable is set by hand while chasing a bug, and a launcher that refused to
    // compile over a typo in it would break the build it was brought in to look at.
    //
    // The WHOLE value has to parse. `100x` reading as 100 would be the launcher doing
    // something other than what was written, silently.
    CHECK(ParseVerificationRate("100x") == VerificationOff);
    CHECK(ParseVerificationRate("x") == VerificationOff);
    CHECK(ParseVerificationRate("-1") == VerificationOff);
    CHECK(ParseVerificationRate("1.5") == VerificationOff);
    CHECK(ParseVerificationRate(" 10") == VerificationOff);
    CHECK(ParseVerificationRate("0") == VerificationOff);

    CHECK(ParseVerificationRate("100") == 100);
}

TEST_CASE("Identical objects match and differing ones do not", "[launcher][verify]")
{
    Testing::ScratchDirectory const scratch { "hit-verify-compare" };
    auto const& dir = scratch.Path();

    auto const served = WriteFile(dir, "served.o", std::string(4096, '\x7f'));
    auto const same = WriteFile(dir, "same.o", std::string(4096, '\x7f'));
    CHECK(CompareObjectFiles(served, same, NamesNothing).verdict == HitVerdict::Matched);

    // A single byte, deep inside: a comparison that only checked a prefix, or a
    // length, would pass this and is exactly what a wrong object looks like -- an
    // object file that differs in one instruction still links.
    auto differing = std::string(4096, '\x7f');
    differing[3000] = '\x00';
    CHECK(CompareObjectFiles(served, WriteFile(dir, "differs.o", differing), NamesNothing).verdict
          == HitVerdict::Mismatched);

    // A length difference is a mismatch, not an error.
    CHECK(CompareObjectFiles(served, WriteFile(dir, "short.o", std::string(4095, '\x7f')), NamesNothing).verdict
          == HitVerdict::Mismatched);
}

TEST_CASE("A hit whose object differs only in the COFF clock verifies clean", "[launcher][verify]")
{
    // #493, through the file layer this time: the chunked pass finds a difference and
    // hands over to the object comparison rather than answering `Mismatched` on it.
    // Without that handover every Windows hit reported a wrong object, because a
    // cached object is older than the fresh compile it is checked against BY
    // CONSTRUCTION -- which made the one instrument that can see a wrong object
    // useless on the platform where one was observed.
    Testing::ScratchDirectory const scratch { "hit-verify-clock" };
    auto const& dir = scratch.Path();

    auto const served = WriteFile(dir, "served.obj", StubCoff(1000));
    auto const fresh = WriteFile(dir, "fresh.obj", StubCoff(2000));

    auto const clean = CompareObjectFiles(served, fresh, NamesNothing);
    CHECK(clean.verdict == HitVerdict::Matched);
    CHECK_FALSE(clean.detail.empty());

    // And the guard still bites: the same clock difference plus one byte of section
    // data is a wrong object. A verifier that stopped crying wolf by no longer
    // looking would pass the case above and fail this one.
    auto corrupted = StubCoff(2000);
    corrupted[CodeByteOffset] = 'Z';
    auto const caught = CompareObjectFiles(served, WriteFile(dir, "wrong.obj", corrupted), NamesNothing);
    CHECK(caught.verdict == HitVerdict::Mismatched);
    CHECK_FALSE(caught.detail.empty());
}

TEST_CASE("A comparison that could not be made says so rather than guessing", "[launcher][verify]")
{
    // Four states, not two. Read as `Matched` this would report a verification that
    // did not happen; read as `Mismatched` it would fail a build over a full disk.
    // What it means is "ask again", and only a value of its own can say that.
    Testing::ScratchDirectory const scratch { "hit-verify-missing" };
    auto const& dir = scratch.Path();
    auto const present = WriteFile(dir, "present.o", "abc");

    CHECK(CompareObjectFiles(present, dir / "not-here.o", NamesNothing).verdict == HitVerdict::Inconclusive);
    CHECK(CompareObjectFiles(dir / "not-here.o", present, NamesNothing).verdict == HitVerdict::Inconclusive);
}

TEST_CASE("A mismatch is described, and says what was linked", "[launcher][verify]")
{
    // The message IS the product here. A wrong object that is counted and not
    // described is a number somebody has to come back and ask about -- and the second
    // half, that the fresh object was used, is what tells a reader whether the build
    // they are holding is trustworthy.
    auto const line =
        DescribeVerdict({ .verdict = HitVerdict::Mismatched, .comparison = std::nullopt, .detail = {} }, "objkey-v3:abcdef");
    CHECK(line.contains("objkey-v3:abcdef"));
    CHECK(line.contains("WRONG OBJECT"));
    CHECK(line.contains("freshly compiled"));

    // Nothing to say about the two ordinary outcomes -- a line per hit would make the
    // one that matters unreadable. Including when the comparison overlooked a clock,
    // which on Windows is EVERY hit.
    CHECK(DescribeVerdict({ .verdict = HitVerdict::NotChecked, .comparison = std::nullopt, .detail = {} }, "k").empty());
    CHECK(DescribeVerdict({ .verdict = HitVerdict::Matched, .comparison = std::nullopt, .detail = {} }, "k").empty());
    CHECK(DescribeVerdict(
              { .verdict = HitVerdict::Matched, .comparison = std::nullopt, .detail = "the compiler's timestamp" }, "k")
              .empty());

    // And the inconclusive one is described too, because it is not a pass.
    CHECK_FALSE(DescribeVerdict({ .verdict = HitVerdict::Inconclusive, .comparison = std::nullopt, .detail = {} },
                                "objkey-v3:abcdef")
                    .empty());
}

TEST_CASE("What differed is carried into the line, not left to be asked about", "[launcher][verify]")
{
    // `.debug$S` and `.text$mn` mean a foreign build path and stale code, and those
    // are acted on differently -- so a mismatch naming neither makes an operator come
    // back and ask a question the comparison had already answered.
    auto const line = DescribeVerdict(
        { .verdict = HitVerdict::Mismatched, .comparison = std::nullopt, .detail = "3 differing byte(s), in .text$mn" },
        "k");
    CHECK(line.contains(".text$mn"));
    CHECK(line.contains("WRONG OBJECT"));
}

TEST_CASE("A compiler that disagrees with itself is not reported as a wrong object", "[launcher][verify][1758]")
{
    // #1758: cl 19.51 produced 3115232 and 3115231 bytes from one unit on consecutive
    // compiles, and 30 of ~380 verified hits were reported WRONG OBJECT for it.
    HitComparison const served { .verdict = HitVerdict::Mismatched,
                                 .comparison = ObjectComparison::Different,
                                 .detail = "1 differing byte(s), in .text$mn" };
    HitComparison const freshDiffer { .verdict = HitVerdict::Mismatched,
                                      .comparison = ObjectComparison::Different,
                                      .detail = "2 differing byte(s), in .text$mn" };
    auto const confirmed = ConfirmMismatch(served, freshDiffer);
    CHECK(confirmed.verdict == HitVerdict::Nondeterministic);
    CHECK(confirmed.detail.contains("two fresh compiles differ"));

    auto const line = DescribeVerdict(confirmed, "k");
    CHECK(line.contains("NONDETERMINISTIC"));
    CHECK_FALSE(line.contains("WRONG OBJECT"));
    CHECK(OutcomeOfServedHit(confirmed.verdict) == Outcome::Hit);
}

TEST_CASE("Two fresh compiles that agree confirm a wrong object", "[launcher][verify][1758]")
{
    // The distinguishing half: a second compile must not launder a real mismatch. When the
    // compiler reproduces itself the served object's difference is real -- and when the second
    // comparison could not be made, the first verdict stands rather than being withheld.
    HitComparison const served { .verdict = HitVerdict::Mismatched,
                                 .comparison = ObjectComparison::Different,
                                 .detail = "in .text$mn" };
    for (auto const& freshAgain:
         { HitComparison { .verdict = HitVerdict::Matched, .comparison = ObjectComparison::Identical, .detail = {} },
           HitComparison { .verdict = HitVerdict::Matched,
                           .comparison = ObjectComparison::EquivalentApartFromVolatile,
                           .detail = "the compiler's timestamp" },
           HitComparison { .verdict = HitVerdict::Inconclusive, .comparison = std::nullopt, .detail = {} } })
    {
        auto const confirmed = ConfirmMismatch(served, freshAgain);
        CHECK(confirmed.verdict == HitVerdict::Mismatched);
        CHECK(confirmed.detail == "in .text$mn");
        CHECK(DescribeVerdict(confirmed, "k").contains("WRONG OBJECT"));
    }
}

TEST_CASE("Only a mismatch is re-examined", "[launcher][verify][1758]")
{
    HitComparison const freshDiffer { .verdict = HitVerdict::Mismatched,
                                      .comparison = ObjectComparison::Different,
                                      .detail = "x" };
    for (auto const verdict:
         { HitVerdict::NotChecked, HitVerdict::Matched, HitVerdict::Inconclusive, HitVerdict::Unsupported })
        CHECK(ConfirmMismatch({ .verdict = verdict, .comparison = std::nullopt, .detail = {} }, freshDiffer).verdict
              == verdict);
}

TEST_CASE("A toolchain that cannot be compared is not reported as a wrong object", "[launcher][verify]")
{
    // The state that must never read as a finding. An operator who takes "cannot
    // verify" for "your cache is broken" switches verification off, and the class it
    // guards goes invisible again -- which is #493 restated one level up.
    auto const line = DescribeVerdict(
        { .verdict = HitVerdict::Unsupported, .comparison = std::nullopt, .detail = "some format" }, "objkey-v3:abcdef");
    CHECK_FALSE(line.empty());
    CHECK(line.contains("objkey-v3:abcdef"));
    CHECK(line.contains("cannot verify"));
    CHECK_FALSE(line.contains("WRONG OBJECT"));
}

namespace
{

/// The launcher's own filesystem, except that every rename is refused: an atomic write then fails
/// at its last step, after its temp file was written -- a put-back that did not happen.
class RefusingReplace final: public IAtomicWriteFiles
{
  public:
    std::unique_ptr<IFileSink> Create(std::filesystem::path const& path) override
    {
        return _disk->Create(path);
    }

    bool Replace(std::filesystem::path const& /*from*/, std::filesystem::path const& /*to*/) override
    {
        return false;
    }

    void Remove(std::filesystem::path const& path) noexcept override
    {
        _disk->Remove(path);
    }

  private:
    std::unique_ptr<IAtomicWriteFiles> _disk { MakeDiskFiles() };
};

} // namespace

TEST_CASE("A verification put-back keeps the served object aside until it is confirmed back", "[launcher][verify]")
{
    // After a FAILED fresh compile the aside is the only good copy of what the hit served. It goes
    // only once the build's object is confirmed to be that copy again; a put-back that failed keeps
    // it, and the verdict line says where.
    Testing::ScratchDirectory const scratch { "pace-cc-verify-putback" };
    scratch.Write("u.obj.pace-verify", "SERVED OBJECT");
    auto const aside = scratch / "u.obj.pace-verify";
    auto const served = scratch / "u.obj";

    SECTION("confirmed: the build's object is the served one, and the aside is gone")
    {
        auto const disk = MakeDiskFiles();
        auto const result = RestoreServedObject(aside, served, *disk);
        CHECK(result.verdict == HitVerdict::Inconclusive);
        CHECK(result.detail.empty());
        CHECK(ReadFileShared(served) == std::optional<std::string> { "SERVED OBJECT" });
        CHECK_FALSE(std::filesystem::exists(aside));
    }

    SECTION("refused: the aside survives, and the verdict line names it")
    {
        RefusingReplace refusing;
        auto const result = RestoreServedObject(aside, served, refusing);
        CHECK(result.verdict == HitVerdict::Inconclusive);
        CHECK(ReadFileShared(aside) == std::optional<std::string> { "SERVED OBJECT" });
        CHECK_FALSE(std::filesystem::exists(served));
        auto const line = DescribeVerdict(result, "objkey-v3:abcdef");
        CHECK(line.contains("could not verify"));
        CHECK(line.contains(aside.string()));
        CHECK(line.contains("replace"));
    }
}

TEST_CASE("A verification put-back restores every served file, the object last", "[launcher][verify][1796]")
{
    // A coverage hit served an object AND its notes; a failed fresh compile may have clobbered
    // both. Putting back the object alone would leave it beside notes from another compile.
    Testing::ScratchDirectory const scratch { "pace-cc-verify-putback-all" };
    scratch.Write("u.gcno.pace-verify", "SERVED NOTES");
    scratch.Write("u.o.pace-verify", "SERVED OBJECT");
    scratch.Write("u.gcno", "CLOBBERED");
    scratch.Write("u.o", "CLOBBERED");
    auto const files = std::to_array<SetAside>({
        { .aside = scratch / "u.gcno.pace-verify", .served = scratch / "u.gcno" },
        { .aside = scratch / "u.o.pace-verify", .served = scratch / "u.o" },
    });

    SECTION("confirmed: both are the served pair again, and both asides are gone")
    {
        auto const disk = MakeDiskFiles();
        auto const result = RestoreServedOutputs(files, *disk);
        CHECK(result.detail.empty());
        CHECK(ReadFileShared(scratch / "u.gcno") == std::optional<std::string> { "SERVED NOTES" });
        CHECK(ReadFileShared(scratch / "u.o") == std::optional<std::string> { "SERVED OBJECT" });
        CHECK_FALSE(std::filesystem::exists(files[0].aside));
        CHECK_FALSE(std::filesystem::exists(files[1].aside));
    }

    SECTION("the notes refused: the object is not put back either, and both asides are kept")
    {
        RefusingReplace refusing;
        auto const result = RestoreServedOutputs(files, refusing);
        CHECK(result.detail.contains(files[0].aside.string()));
        CHECK(ReadFileShared(files[0].aside) == std::optional<std::string> { "SERVED NOTES" });
        CHECK(ReadFileShared(files[1].aside) == std::optional<std::string> { "SERVED OBJECT" });
        CHECK(ReadFileShared(scratch / "u.o") == std::optional<std::string> { "CLOBBERED" });
    }
}

TEST_CASE("A fresh compile that failed is described as evidence against the entry", "[launcher][verify][1707]")
{
    auto const line = DescribeVerdict(
        { .verdict = HitVerdict::FreshCompileFailed, .comparison = std::nullopt, .detail = "the fresh compile exited 2" },
        "k");
    CHECK(line.contains("VERIFY FAILED"));
    CHECK(line.contains("exited 2"));
    CHECK_FALSE(line.contains("could not verify"));
}

TEST_CASE("A difference only in path records is judged by whose paths they are", "[launcher][verify][1787]")
{
    // #1787. The comparison can say that only the records of WHERE the compile happened
    // differ; only the checkout can say whether that is a hit built elsewhere or a stale
    // one built here. Every combination, because the one kind verdict must need BOTH.
    struct Row
    {
        bool freshNames;
        bool servedNames;
        HitVerdict verdict;
        std::string_view because;
    };
    constexpr auto Rows = std::to_array<Row>({
        { .freshNames = true, .servedNames = false, .verdict = HitVerdict::ForeignBuildPath, .because = {} },
        { .freshNames = true, .servedNames = true, .verdict = HitVerdict::Mismatched, .because = "stale" },
        { .freshNames = false, .servedNames = true, .verdict = HitVerdict::Mismatched, .because = "stale" },
        { .freshNames = false, .servedNames = false, .verdict = HitVerdict::Mismatched, .because = "name no part" },
    });
    for (auto const& row: Rows)
    {
        INFO("fresh names the checkout: " << row.freshNames << ", served: " << row.servedNames);
        auto const judged = JudgePathRecordDifference("the two differ only in .debug$S", row.freshNames, row.servedNames);
        CHECK(judged.verdict == row.verdict);
        CHECK(judged.comparison == ObjectComparison::PathRecordsOnly);
        CHECK(judged.detail.starts_with("the two differ only in .debug$S"));
        if (!row.because.empty())
        {
            CHECK(judged.detail.contains(row.because));
            CHECK(DescribeVerdict(judged, "k").contains("WRONG OBJECT"));
        }
    }
}

TEST_CASE("A hit built in another checkout is reported as such, never as a wrong object", "[launcher][verify][1787]")
{
    HitComparison const foreign { .verdict = HitVerdict::ForeignBuildPath,
                                  .comparison = ObjectComparison::PathRecordsOnly,
                                  .detail = "the two differ only in .debug$S and .chks64" };
    auto const line = DescribeVerdict(foreign, "objkey-v7:abcdef");
    CHECK(line.contains("CROSS-CHECKOUT"));
    CHECK(line.contains("objkey-v7:abcdef"));
    CHECK(line.contains(".debug$S and .chks64"));
    CHECK(line.contains("freshly compiled"));
    CHECK_FALSE(line.contains("WRONG OBJECT"));
    // Not a hit in the log -- the build links the fresh object -- and not a wrong one either.
    CHECK(OutcomeOfServedHit(HitVerdict::ForeignBuildPath) == Outcome::VerifyCrossCheckout);
    // And not re-examined as a mismatch: two compiles at one path cannot speak to another.
    HitComparison const freshDiffer { .verdict = HitVerdict::Mismatched,
                                      .comparison = ObjectComparison::Different,
                                      .detail = "x" };
    CHECK(ConfirmMismatch(foreign, freshDiffer).verdict == HitVerdict::ForeignBuildPath);
}

TEST_CASE("The file layer asks the checkout only about a path-record-only difference", "[launcher][verify][1787]")
{
    // End to end through `CompareObjectFiles`, with roots of DIFFERENT length so the two
    // images differ in size -- the case that read only "N bytes where this compile
    // produces M" before #1787.
    Testing::ScratchDirectory const scratch { "hit-verify-foreign" };
    auto const& dir = scratch.Path();
    auto const served = WriteFile(dir, "served.obj", ToString(BuildCoff(ClSections("CODE", "C:/checkout-a/tu.obj"), 1000)));
    auto const fresh =
        WriteFile(dir, "fresh.obj", ToString(BuildCoff(ClSections("CODE", "C:/checkout-bbbbbb/tu.obj"), 2000)));

    auto const foreign = CompareObjectFiles(served, fresh, NamesRoot("checkout-bbbbbb"));
    CHECK(foreign.verdict == HitVerdict::ForeignBuildPath);
    CHECK(foreign.detail.contains(".debug$S"));

    // The served object names THIS checkout as well: built here, so stale.
    auto const stale = CompareObjectFiles(served, fresh, NamesRoot("checkout-"));
    CHECK(stale.verdict == HitVerdict::Mismatched);
    CHECK(stale.detail.contains("stale"));

    // And code that differs is a wrong object whatever the checkout says.
    auto const wrong = WriteFile(dir, "wrong.obj", ToString(BuildCoff(ClSections("C0DE", "C:/checkout-a/tu.obj"), 1000)));
    auto const caught = CompareObjectFiles(wrong, fresh, NamesRoot("checkout-bbbbbb"));
    CHECK(caught.verdict == HitVerdict::Mismatched);
    CHECK(caught.detail.contains(".text$mn"));
}
