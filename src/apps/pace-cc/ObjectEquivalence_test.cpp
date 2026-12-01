// SPDX-License-Identifier: Apache-2.0
#include "FileBytes.hpp"
#include "IProcessRunner.hpp"
#include "ObjectEquivalence.hpp"
#include "StubCoffTestSupport.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <tests/ScratchPath.hpp>
#include <tests/Unwrap.hpp>

using namespace Pace;
using namespace Pace::Cc;
using namespace Pace::Cc::Test;

namespace
{

/// An MSVC-family driver on this host that can actually COMPILE, if there is one.
///
/// **Presence is not usability**, which is the fourth time this distinction has
/// decided something in this file's history. A probe that asks whether the driver
/// can be STARTED answers a different question: `dist-compile-e2e.ps1` records the
/// case that makes it concrete -- a clang-cl that cannot find an MSVC SDK is on
/// PATH, spawns perfectly, and can build nothing. So can a driver whose toolset was
/// uninstalled from under it.
///
/// The only question that survives both is **did an object appear?**
///
/// (`NotSpawned` is a sound guard for its own question and is used correctly
/// elsewhere -- `ProcessRunner` spawns through `posix_spawnp`, which reports an exec
/// failure back to the parent rather than leaking it as a 127 exit, so a genuinely
/// missing binary does report `NotSpawned` on POSIX. It is simply not an answer
/// about whether the tool WORKS.)
///
/// The translation unit is header-free on purpose, which is what makes this runnable
/// without a developer command prompt -- a bare `cl.exe` with no `INCLUDE` compiles
/// it, and still emits the `.debug$S` and `.chks64` records that make MSVC's output
/// worth testing (measured).
///
/// @param runner How to spawn.
/// @param dir A scratch directory to compile in.
/// @param source The translation unit to compile.
/// @return The driver name, or nothing when none on this host can compile.
[[nodiscard]] std::optional<std::string> FindWorkingMsvcDriver(IProcessRunner& runner,
                                                               std::filesystem::path const& dir,
                                                               std::filesystem::path const& source)
{
    for (auto const* candidate: { "cl.exe", "clang-cl.exe" })
    {
        auto const probe = dir / "probe.obj";
        std::error_code ec;
        std::filesystem::remove(probe, ec);
        std::vector<std::string> const argv { candidate, "/nologo", "/c", "/Fo" + probe.string(), source.string() };
        if (runner.RunCaptureCombined(argv).exitCode == 0 && std::filesystem::exists(probe))
            return std::string { candidate };
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("Two identical objects are identical", "[launcher][verify][object]")
{
    auto const image = BuildCoff(ClSections("CODE"), 1000);
    auto const result = CompareObjectImages(image, image);
    CHECK(result.outcome == ObjectComparison::Identical);
    CHECK(result.detail.empty());
}

TEST_CASE("A COFF object differing only in its clock is the same compile", "[launcher][verify][object]")
{
    // THE regression test for #493, and it is the whole defect: a cached object was
    // produced before the fresh one it is checked against, by construction, so a
    // `memcmp` answered "wrong object" for every hit on Windows. Measured on MSVC
    // 14.51 and clang-cl, two compiles of one translation unit to one object path
    // differ here and nowhere else.
    auto const served = BuildCoff(ClSections("CODE"), 1000);
    auto const fresh = BuildCoff(ClSections("CODE"), 2000);
    REQUIRE(served.size() == fresh.size());

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::EquivalentApartFromVolatile);
    CHECK(result.detail.contains("timestamp"));
}

TEST_CASE("Different code is still caught after the clock is normalised", "[launcher][verify][object]")
{
    // The acceptance clause that matters more than the fix. A verifier that stops
    // crying wolf by no longer looking would pass the case above perfectly, so the
    // guard is shown to BITE -- with the clock differing too, which is the only
    // arrangement a real hit ever presents.
    auto const served = BuildCoff(ClSections("CODE"), 1000);
    auto const corrupted = BuildCoff(ClSections("C0DE"), 2000);
    REQUIRE(served.size() == corrupted.size());

    auto const result = CompareObjectImages(served, corrupted);
    CHECK(result.outcome == ObjectComparison::Different);
    CHECK(result.detail.contains(".text$mn"));
}

TEST_CASE("One byte of code, deep in the object, is caught", "[launcher][verify][object]")
{
    // An object file that differs in one instruction still links, so a comparison
    // that checked a prefix or a length would pass exactly the object worth catching.
    auto code = std::string(8192, 'x');
    auto const served = BuildCoff(ClSections(code), 1000);
    code[5000] = 'y';
    auto const corrupted = BuildCoff(ClSections(code), 1000);

    CHECK(CompareObjectImages(served, corrupted).outcome == ObjectComparison::Different);
}

TEST_CASE("An object built in another checkout is reported, not excused", "[launcher][verify][object]")
{
    // #489: two checkouts on one machine, one key, objects differing only in the
    // absolute path `cl` records in `.debug$S`. Excusing that section would cure
    // #493's false positives by no longer looking -- and would go silent on the
    // case an operator turns verification on to catch.
    //
    // It is reported as a difference of its own kind (#1787), because a foreign build
    // path and stale code are acted on differently and "wrong object" alone names
    // neither. Whether it IS a foreign path is `HitVerification`'s question.
    auto const served = BuildCoff(ClSections("CODE", "C:\\checkout-a\\tu.obj"), 1000);
    auto const fresh = BuildCoff(ClSections("CODE", "C:\\checkout-b\\tu.obj"), 2000);
    REQUIRE(served.size() == fresh.size());

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::PathRecordsOnly);
    CHECK(result.detail.contains(".debug$S"));
    CHECK(result.detail.contains("where the compile happened"));
    CHECK_FALSE(result.detail.contains(".text$mn"));
}

TEST_CASE("A differing source checksum is reported as a place, not as code", "[launcher][verify][object]")
{
    auto const served = BuildCoff(ClSections("CODE", "C:\\build\\tu.obj", "AAAAAAAA"), 1000);
    auto const fresh = BuildCoff(ClSections("CODE", "C:\\build\\tu.obj", "BBBBBBBB"), 1000);

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::PathRecordsOnly);
    CHECK(result.detail.contains(".chks64"));
}

TEST_CASE("A path record AND different code reads as different code", "[launcher][verify][object]")
{
    // The classification must not be reachable by adding a path difference to a real
    // one: an object that differs in `.text$mn` is a wrong object whatever else it
    // also differs in.
    auto const served = BuildCoff(ClSections("CODE", "C:\\checkout-a\\tu.obj"), 1000);
    auto const fresh = BuildCoff(ClSections("C0DE", "C:\\checkout-b\\tu.obj"), 1000);

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::Different);
    CHECK(result.detail.contains(".text$mn"));
    CHECK_FALSE(result.detail.contains("differ only"));
}

namespace
{

/// The parts of a stub object the structural cases vary, each defaulted to one fixed
/// object. A case copies it and changes ONE thing.
struct ObjectShape
{
    std::string path { R"(C:\checkout-a\build\tu.obj)" };
    std::string types { R"(C:\checkout-a\build)" };
    std::string code { "\xE8\x00\x00\x00\x00\xC3", 6 };
    std::string relocations { StubRelocation(1, 4, 4) };
    std::uint32_t textCharacteristics { 0x60501020 };
    std::uint32_t bssSize { 16 };
    std::uint8_t textSelection { 2 };
    std::uint32_t textChecksum { 0x1234 };
    std::string function { "answer" };
};

/// A `cl /Z7 /Gy`-shaped object: a directive, both debug sections, code with a
/// relocation, a `.bss`, the checksum, and a symbol table with section definitions.
/// @param shape What varies.
/// @param timestamp The clock.
/// @param layout Which header layout.
/// @return The image.
[[nodiscard]] std::vector<std::byte> BuildShaped(ObjectShape const& shape,
                                                 std::uint32_t timestamp,
                                                 StubLayout layout = StubLayout::Standard)
{
    auto const section = [](std::string name, std::string data) {
        return StubCoffSection {
            .name = std::move(name), .data = std::move(data), .relocations = {}, .characteristics = 0, .uninitializedSize = 0
        };
    };
    auto text = section(".text$mn", shape.code);
    text.relocations = shape.relocations;
    text.characteristics = shape.textCharacteristics;
    auto bss = section(".bss", {});
    bss.uninitializedSize = shape.bssSize;

    // Section numbers are 1-based table positions: .debug$S is 2, .debug$T 3, .text$mn 4.
    constexpr std::uint8_t Static = 3;
    constexpr std::uint8_t External = 2;
    auto const debugLength = static_cast<std::uint32_t>(shape.path.size());
    auto const typesLength = static_cast<std::uint32_t>(shape.types.size());
    return BuildCoffDetailed(
        { section(".drectve", "-defaultlib:libcpmt"),
          section(".debug$S", shape.path),
          section(".debug$T", shape.types),
          text,
          bss,
          section(".chks64", "01234567") },
        { StubSymbol(".debug$S", 2, Static, 1, layout),
          StubSectionAux(debugLength, 0xA000 + debugLength, 0, 0, layout),
          StubSymbol(".debug$T", 3, Static, 1, layout),
          StubSectionAux(typesLength, 0xB000 + typesLength, 0, 0, layout),
          StubSymbol(".text$mn", 4, Static, 1, layout),
          StubSectionAux(static_cast<std::uint32_t>(shape.code.size()), shape.textChecksum, 0, shape.textSelection, layout),
          StubSymbol(shape.function, 4, External, 0, layout) },
        timestamp,
        layout);
}

/// The shape a hit built in another checkout has: both debug sections name a root of
/// another LENGTH, so the two images differ in size.
/// @return The shape.
[[nodiscard]] ObjectShape ElsewhereShape()
{
    auto shape = ObjectShape {};
    shape.path = R"(C:\another-checkout-entirely\build\tu.obj)";
    shape.types = R"(C:\another-checkout-entirely\build)";
    return shape;
}

} // namespace

TEST_CASE("A hit from a checkout of another length is placed in its path records", "[launcher][verify][object][1787]")
{
    // #1787: the roots differ in length, so the images differ in size, and the
    // comparison used to say only "N bytes where this compile produces M". The
    // structure places it: both debug sections, every pointer after them moved, and
    // their section-definition lengths and checksums -- and nothing else.
    for (auto const layout: { StubLayout::Standard, StubLayout::BigObj })
    {
        INFO("bigobj: " << (layout == StubLayout::BigObj));
        auto const served = BuildShaped(ObjectShape {}, 1000, layout);
        auto const fresh = BuildShaped(ElsewhereShape(), 2000, layout);
        REQUIRE(served.size() != fresh.size());

        auto const result = CompareObjectImages(served, fresh);
        INFO(result.detail);
        CHECK(result.outcome == ObjectComparison::PathRecordsOnly);
        CHECK(result.detail.contains(".debug$S and .debug$T"));
    }
}

TEST_CASE("A change outside the path records is still a wrong object at another length", "[launcher][verify][object][1787]")
{
    // Each row changes ONE thing beside the path records, and each must keep the
    // verdict at `Different` and NAME the place. Every region the structural walk
    // compares has a row, so removing any one comparison turns one row red.
    struct Row
    {
        std::string_view what;
        std::string_view named;
        void (*change)(ObjectShape&);
    };
    auto const rows = std::to_array<Row>({
        { .what = "code", .named = ".text$mn", .change = [](ObjectShape& s) { s.code[5] = '\x90'; } },
        { .what = "a relocation's target",
          .named = ".text$mn",
          .change = [](ObjectShape& s) { s.relocations = StubRelocation(1, 5, 4); } },
        { .what = "the .bss size", .named = ".bss", .change = [](ObjectShape& s) { s.bssSize = 32; } },
        { .what = "a section's characteristics",
          .named = ".text$mn",
          .change = [](ObjectShape& s) { s.textCharacteristics = 0x60301020; } },
        { .what = "a COMDAT selection", .named = "the symbol table", .change = [](ObjectShape& s) { s.textSelection = 1; } },
        // Only a PATH RECORD's section definition may differ in its contents fields.
        { .what = "a code section's checksum",
          .named = "the symbol table",
          .change = [](ObjectShape& s) { s.textChecksum = 0x4321; } },
        { .what = "a symbol's name", .named = "the symbol table", .change = [](ObjectShape& s) { s.function = "answer2"; } },
    });
    for (auto const layout: { StubLayout::Standard, StubLayout::BigObj })
    {
        for (auto const& row: rows)
        {
            INFO(row.what << ", bigobj: " << (layout == StubLayout::BigObj));
            auto changed = ElsewhereShape();
            row.change(changed);
            auto const result =
                CompareObjectImages(BuildShaped(ObjectShape {}, 1000, layout), BuildShaped(changed, 2000, layout));
            INFO(result.detail);
            CHECK(result.outcome == ObjectComparison::Different);
            CHECK(result.detail.contains(row.named));
        }
    }
}

TEST_CASE("A relocation table past 16 bits is compared whole", "[launcher][verify][object][1787]")
{
    // `IMAGE_SCN_LNK_NRELOC_OVFL`: the count field is saturated and the first record
    // carries the real count, itself included. Read as 0xFFFF records the table does
    // not fit, and a walk that compared only that many would miss a later difference.
    auto overflowed = [](std::uint32_t lastTarget) {
        auto shape = ObjectShape {};
        shape.textCharacteristics |= StubRelocationOverflow;
        shape.relocations = StubRelocation(3, 0, 0) + StubRelocation(1, 4, 4) + StubRelocation(2, lastTarget, 4);
        return shape;
    };
    auto const served = BuildShaped(overflowed(4), 1000);

    // Followed: an otherwise path-only difference is still recognised as one...
    auto elsewhere = overflowed(4);
    elsewhere.path = ElsewhereShape().path;
    auto const placed = CompareObjectImages(served, BuildShaped(elsewhere, 2000));
    INFO(placed.detail);
    CHECK(placed.outcome == ObjectComparison::PathRecordsOnly);

    // ...and its LAST record is compared.
    elsewhere.relocations = overflowed(5).relocations;
    auto const caught = CompareObjectImages(served, BuildShaped(elsewhere, 2000));
    INFO(caught.detail);
    CHECK(caught.outcome == ObjectComparison::Different);
    CHECK(caught.detail.contains(".text$mn"));
}

TEST_CASE("A structure that cannot be followed is never path-records-only", "[launcher][verify][object][1787]")
{
    // The strict walk: a served image whose relocation table runs past its end is no
    // structure, and the verdict falls back to the plain difference.
    auto const fresh = BuildShaped(ElsewhereShape(), 2000);
    auto served = BuildShaped(ObjectShape {}, 1000);
    // `.text$mn` is the fourth section header; claim a relocation table far past the end.
    PutLe(served, StubHeaderSize(StubLayout::Standard) + (3 * StubSectionHeaderSize) + 24, 4, 0x7FFFFFF0);
    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::Different);
    CHECK(result.detail.contains("bytes"));
}

TEST_CASE("A shorter object is a difference and says so", "[launcher][verify][object]")
{
    auto const served = BuildCoff(ClSections("CODE"), 1000);
    auto const truncated = std::span<std::byte const> { served }.first(served.size() - 8);

    auto const result = CompareObjectImages(truncated, served);
    CHECK(result.outcome == ObjectComparison::Different);
    CHECK(result.detail.contains("bytes"));
}

TEST_CASE("The clock's offset comes from the layout, not from a constant", "[launcher][verify][object]")
{
    // `/bigobj` is an allowed argument, so such a build is cacheable and reaches the
    // verifier. Its header is a different structure entirely and its clock is at
    // offset 8 -- a comparison that excused offset 4 would excuse the VERSION field
    // there while still reporting every hit as wrong.
    auto const served = BuildCoff(ClSections("CODE"), 1000, StubLayout::BigObj);
    auto const fresh = BuildCoff(ClSections("CODE"), 2000, StubLayout::BigObj);
    CHECK(CompareObjectImages(served, fresh).outcome == ObjectComparison::EquivalentApartFromVolatile);

    // And offset 4 there is NOT excused: it is the version, and two objects differing
    // in it are not the same compile.
    auto other = served;
    other[4] = static_cast<std::byte>(3);
    CHECK(CompareObjectImages(served, other).outcome == ObjectComparison::Different);
}

TEST_CASE("A standard object's offset 8 is not excused either", "[launcher][verify][object]")
{
    // The converse of the case above, and the reason the table is read rather than
    // both offsets being tolerated: offset 8 in a standard header is the symbol table
    // pointer, and two objects disagreeing about where their symbols are differ.
    auto const served = BuildCoff(ClSections("CODE"), 1000);
    auto other = served;
    other[8] = static_cast<std::byte>(static_cast<unsigned char>(other[8]) ^ 0x10U);
    CHECK(CompareObjectImages(served, other).outcome == ObjectComparison::Different);
}

TEST_CASE("An MSVC object format this build cannot read refuses by name", "[launcher][verify][object]")
{
    // Four states, and this is the one that must never read as `Different`. A
    // verifier that cannot tell "the cache is wrong" from "objects carry a clock this
    // build cannot find" has to SAY so: reported as a mismatch it is a precise wrong
    // answer, which is worse than none and is how the instrument gets switched off.
    auto const served = BuildCoff(ClSections("CODE"), 1000, StubLayout::BigObj, /*version=*/1);
    auto const fresh = BuildCoff(ClSections("CODE"), 2000, StubLayout::BigObj, /*version=*/1);

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::Unsupported);
    CHECK_FALSE(result.detail.empty());
}

TEST_CASE("An unreadable SERVED object is a finding, not a refusal", "[launcher][verify][object]")
{
    // Which of the two images decides is load-bearing and asymmetric. `fresh` is this
    // toolchain's own output, so a format this cannot lay out is this code's blind
    // spot; `served` came off the wire, and one that will not parse when the fresh
    // one does is a truncated transfer -- a real finding, and one of the few faults
    // distribution can actually introduce.
    auto const fresh = BuildCoff(ClSections("CODE"), 2000);
    std::vector<std::byte> served(fresh.size(), std::byte { 0xAB });

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::Different);
}

TEST_CASE("A served header that claims more than it holds is walked safely", "[launcher][verify][object]")
{
    // The served image's header is whatever a cache handed over, and the section walk
    // reaches it -- only to make a message more specific. A `/bigobj`
    // `NumberOfSections` is a full 32 bits, so a header claiming four billion of them
    // would size a container for four billion and take the process down: a launcher
    // crashing on a corrupt cache entry, from the one code path whose entire job is
    // to describe corruption.
    // `/bigobj` on purpose: its `NumberOfSections` is the 32-bit one, and a standard
    // header's 16-bit field cannot express a count large enough to hurt. A case built
    // on the narrow layout would pass with the guard removed and prove nothing.
    auto const fresh = BuildCoff(ClSections("CODE"), 1000, StubLayout::BigObj);
    auto served = fresh;
    for (auto const at: { 44U, 45U, 46U, 47U })
        served[at] = static_cast<std::byte>(0xFF);

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::Different);
    CHECK_FALSE(result.detail.empty());
}

TEST_CASE("A difference too large to scan does not claim the code is identical", "[launcher][verify][object]")
{
    // The scan stops at a budget, so its offset list can be a PREFIX -- and two of the
    // sentences built from it are claims about bytes nobody looked at.
    //
    // `.debug$S` precedes `.text$mn` in a `cl` object and carries the whole of `/Z7`'s
    // debug info, which a launcher-active build forces. So a genuinely stale object
    // can differ in `.debug$S` by more than the budget and have its `.text$mn`
    // difference fall off the end -- at which point the operator is told the code is
    // identical and sent to hunt for a checkout that is not the problem.
    auto const bulk = std::string(64 * 1024, 'A');
    auto other = bulk;
    std::ranges::fill(other, 'B');
    auto const served = BuildCoff(ClSections("CODE", bulk), 1000);
    auto const fresh = BuildCoff(ClSections("C0DE", other), 1000);
    REQUIRE(served.size() == fresh.size());

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::Different);
    // Still a finding, and still `.debug$S`-flavoured -- but it must NOT assert that
    // the code and data are identical, because the scan never reached them.
    CHECK_FALSE(result.detail.contains("code and data are identical"));
    // And a capped count is rendered as a floor rather than as a total.
    CHECK(result.detail.contains("at least"));
}

TEST_CASE("A Mach-O object is not laid out as COFF", "[launcher][verify][object]")
{
    // `IsConsistent` is a plausibility test, not an identification: a 64-bit Mach-O's
    // `NumberOfSections` reads as 0xFEED, its `PointerToSymbolTable` as the CPU
    // subtype and its `NumberOfSymbols` as the file type, so a large enough one
    // satisfies every bound and would be walked as a COFF file -- inventing a section
    // table for the message. macOS is a supported host for this launcher.
    std::vector<std::byte> served(4L * 1024 * 1024, std::byte { 0x11 });
    std::ranges::copy(std::array { std::byte { 0xCF }, std::byte { 0xFA }, std::byte { 0xED }, std::byte { 0xFE } },
                      served.begin());
    auto fresh = served;
    PutLe(fresh, 5, 1, 0x99);

    auto const result = CompareObjectImages(served, fresh);
    CHECK(result.outcome == ObjectComparison::Different);
    CHECK_FALSE(result.detail.contains("section(s)"));
}

TEST_CASE("Nothing is excused in a format that has no clock", "[launcher][verify][object]")
{
    // Measured: clang and GCC objects are byte-identical between two compiles of one
    // translation unit, with and without `-g`, and across source directories. So ELF
    // keeps the strict byte comparison it always had -- normalising a field there
    // would overlook a real difference to fix a problem that platform does not have.
    std::vector<std::byte> served(512, std::byte { 0 });
    std::ranges::copy(std::array { std::byte { 0x7F }, std::byte { 'E' }, std::byte { 'L' }, std::byte { 'F' } },
                      served.begin());
    auto fresh = served;
    PutLe(fresh, 5, 1, 0x99);

    CHECK(CompareObjectImages(served, fresh).outcome == ObjectComparison::Different);
}

TEST_CASE("A real compiler's two objects verify clean, and a corrupted one does not", "[launcher][verify][object][msvc]")
{
    // The synthetic cases above assert the RULE; this one asserts that the rule
    // describes what a compiler emits. Running the verifier on made-up bytes would
    // prove the parser self-consistent and nothing about MSVC -- which is the whole
    // way #493 survived review, as a byte comparison that was never run on Windows.
    Testing::ScratchDirectory const scratch { "object-equivalence-msvc" };
    auto const& dir = scratch.Path();
    auto const source = dir / "tu.cpp";
    {
        // No `#include`, deliberately: a bare driver with no `INCLUDE` compiles this,
        // so the case needs no developer command prompt, and `cl` still writes the
        // `.debug$S` and `.chks64` records that make its output worth testing.
        std::ofstream out { source };
        out << "namespace probe { int Scale(int x) { return (x * 3) + 1; } }\n"
            << "int Entry(int x) { return probe::Scale(x) - 2; }\n";
    }

    auto const runner = MakeProcessRunner();
    auto const found = FindWorkingMsvcDriver(*runner, dir, source);
    if (!found.has_value())
        SKIP("no MSVC-family driver on this host can compile");
    // `Unwrap` rather than `*found`, and the reason is not style: clang-tidy cannot
    // see that Catch2's `SKIP` does not return, so a bare dereference is
    // `bugprone-unchecked-optional-access` and fails the pedantic build.
    REQUIRE(found.has_value());
    auto const& driver = Testing::Unwrap(found);

    auto const object = dir / "tu.obj";
    std::vector<std::string> const argv { driver, "/nologo", "/c", "/Fo" + object.string(), source.string() };

    REQUIRE(runner->RunCaptureCombined(argv).exitCode == 0);
    auto const first = ReadFileBytes(object).value_or(std::vector<std::byte> {});
    REQUIRE_FALSE(first.empty());

    // Over a second, so the two objects carry DIFFERENT clocks. Without the wait both
    // compiles land in the same second and come out byte-identical, and the case then
    // passes without exercising the one thing it exists to demonstrate -- which is
    // how a verifier nothing had ever run on Windows looked correct for so long.
    // `TimeDateStamp` counts whole seconds, so a gap longer than one guarantees it.
    std::this_thread::sleep_for(std::chrono::milliseconds { 1'200 });

    // The same command line again, to the same path -- which is exactly what the
    // verifier does, and why the driver's path records cannot differ.
    REQUIRE(runner->RunCaptureCombined(argv).exitCode == 0);
    auto const second = ReadFileBytes(object).value_or(std::vector<std::byte> {});
    REQUIRE_FALSE(second.empty());

    // Asserted rather than assumed, and separately, because it is the premise of
    // everything below: if a driver ever stops stamping the clock this fails here and
    // says so, instead of the verdict below passing for a reason nobody checked.
    REQUIRE(first.size() == second.size());
    REQUIRE(first != second);

    auto const clean = CompareObjectImages(first, second);
    INFO("clean verdict detail: " << clean.detail);
    CHECK(clean.outcome == ObjectComparison::EquivalentApartFromVolatile);

    // And the guard bites on the same real object. One byte in the back half, which
    // is well past the four the comparison is allowed to overlook.
    auto corrupted = second;
    auto const at = corrupted.size() - (corrupted.size() / 4);
    corrupted[at] = static_cast<std::byte>(static_cast<unsigned char>(corrupted[at]) ^ 0xFFU);
    auto const caught = CompareObjectImages(first, corrupted);
    INFO("corrupted verdict detail: " << caught.detail);
    CHECK(caught.outcome == ObjectComparison::Different);
    CHECK_FALSE(caught.detail.empty());

    // #489 against real output: the same source compiled to ANOTHER object path, which
    // is what a hit served from a second checkout looks like. `cl` records that path in
    // `.debug$S` and hashes the file it opened into `.chks64` (measured); clang-cl
    // records neither and produces the same bytes.
    //
    // So the assertion is per driver, and both branches state a MEASURED fact rather
    // than one branch asserting and the other waving through. Asserting
    // `!= EquivalentApartFromVolatile` for both would be wrong AND flaky on clang-cl:
    // its two objects are then the same compile, so that verdict is correct, and
    // whether it appears at all depends on which side of a one-second boundary the two
    // compiles land -- a case that fails on a correct implementation, occasionally.
    auto const elsewhere = dir / "other" / "tu.obj";
    std::filesystem::create_directories(elsewhere.parent_path());
    std::vector<std::string> const argvElsewhere { driver, "/nologo", "/c", "/Fo" + elsewhere.string(), source.string() };
    REQUIRE(runner->RunCaptureCombined(argvElsewhere).exitCode == 0);
    auto const foreign = ReadFileBytes(elsewhere).value_or(std::vector<std::byte> {});
    REQUIRE_FALSE(foreign.empty());

    auto const crossPath = CompareObjectImages(foreign, second);
    INFO("cross-path verdict detail: " << crossPath.detail);
    if (driver == "cl.exe")
    {
        // #489's case: `cl` writes the object's absolute path into `.debug$S` and the
        // source's hash into `.chks64`, so two output paths are two different images --
        // reported, never excused, and now PLACED (#1787): the two paths differ in
        // length, so the images do too, and the structure still finds every difference
        // in the path records. The corrupted case above is the other half: a byte
        // outside them is still `Different` on the same real output.
        CHECK(crossPath.outcome == ObjectComparison::PathRecordsOnly);
        CHECK(crossPath.detail.contains(".debug$S"));
        CHECK_FALSE(crossPath.detail.contains(".text$mn"));
    }
    else
    {
        // Measured: clang-cl records neither, so a different object path really is the
        // same compile and must not be reported as a wrong object. The converse
        // false positive, and the one a driver-blind assertion would create.
        CHECK(crossPath.outcome != ObjectComparison::Different);
    }
}
