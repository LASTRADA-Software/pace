// SPDX-License-Identifier: Apache-2.0
#include "ExtraOutputs.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include <tests/ScratchPath.hpp>

using namespace Pace;
using namespace Pace::Cc;

namespace
{
/// @param text Bytes spelled as text. @return Them.
[[nodiscard]] std::vector<std::byte> BytesOf(std::string_view text)
{
    std::vector<std::byte> bytes;
    for (char const c: text)
        bytes.push_back(static_cast<std::byte>(c));
    return bytes;
}

/// @return A parsed coverage compile of `a.cpp` into `obj/a.cpp.o`.
[[nodiscard]] ParsedCommand CoverageCompile()
{
    std::vector<std::string> const argv { "g++", "--coverage", "-c", "a.cpp", "-o", "obj/a.cpp.o" };
    return ParseCommand(argv, SlashArguments::MayNameAPath);
}
} // namespace

TEST_CASE("A coverage compile writes its notes beside the object, and nothing else does", "[launcher][1796]")
{
    auto const files = ExtraOutputFilesOf(CoverageCompile());
    REQUIRE(files.size() == 1);
    CHECK(files.front().kind == ExtraOutputKind::GcovNotes);
    CHECK(files.front().role == OutputRole::CoverageNotes);
    CHECK(files.front().path == "obj/a.cpp.gcno");

    std::vector<std::string> const plain { "g++", "-c", "a.cpp", "-o", "a.o" };
    CHECK(ExtraOutputFilesOf(ParseCommand(plain, SlashArguments::MayNameAPath)).empty());
}

TEST_CASE("A value is placed only when it carries exactly the files the compile writes", "[launcher][1796]")
{
    auto const wanted = ExtraOutputFilesOf(CoverageCompile());
    auto const notes = std::to_array<ExtraOutput>({ { .kind = ExtraOutputKind::GcovNotes, .bytes = BytesOf("NOTES") } });

    SECTION("the notes it writes are placed at the path it writes them to")
    {
        auto const placed = PlaceExtraOutputs(wanted, notes);
        REQUIRE(placed.has_value());
        REQUIRE(placed->size() == 1);
        CHECK(placed->front().role == OutputRole::CoverageNotes);
        CHECK(placed->front().file.path == std::filesystem::path { "obj/a.cpp.gcno" });
        CHECK(placed->front().file.bytes.size() == 5);
    }
    SECTION("a value without the notes is a stale hit: the object must not be restored alone")
    {
        auto const placed = PlaceExtraOutputs(wanted, {});
        REQUIRE_FALSE(placed.has_value());
        CHECK(placed.error() == "the cached value lacks the coverage notes this compile writes beside its object");
    }
    SECTION("notes a compile does not write have nowhere to go: a stale hit")
    {
        auto const placed = PlaceExtraOutputs({}, notes);
        REQUIRE_FALSE(placed.has_value());
        CHECK(placed.error() == "the cached value carries coverage notes this compile does not write");
    }
    SECTION("an ordinary compile and an ordinary value place nothing, and that is a match")
    {
        auto const placed = PlaceExtraOutputs({}, {});
        REQUIRE(placed.has_value());
        CHECK(placed->empty());
    }
}

TEST_CASE("A coverage compile's notes path is emptied before it runs, and only what it wrote is stored", "[launcher][1796]")
{
    // A leftover `.gcno` at the path is an earlier compile's; the compile about to run must be
    // what puts a file there, or the value would pair a fresh object with old notes.
    Testing::ScratchDirectory const scratch { "pace-cc-extra-outputs" };
    auto const notesPath = (scratch / "a.gcno").string();
    std::vector<ExtraOutputFile> const files {
        { .kind = ExtraOutputKind::GcovNotes, .role = OutputRole::CoverageNotes, .path = notesPath }
    };

    SECTION("a leftover is removed, and a missing one is no error")
    {
        scratch.Write("a.gcno", "LEFTOVER NOTES");
        REQUIRE(ClearExtraOutputs(files).has_value());
        CHECK_FALSE(std::filesystem::exists(notesPath));
        CHECK(ClearExtraOutputs(files).has_value());
    }
    SECTION("a compile that wrote no notes after the clear is not stored, and says which")
    {
        scratch.Write("a.gcno", "LEFTOVER NOTES");
        REQUIRE(ClearExtraOutputs(files).has_value());
        auto const read = ReadBackExtraOutputs(files, true);
        REQUIRE_FALSE(read.has_value());
        CHECK(read.error() == std::format("coverage notes missing after compile ({})", notesPath));
    }
    SECTION("notes the compile wrote after the clear are stored")
    {
        REQUIRE(ClearExtraOutputs(files).has_value());
        scratch.Write("a.gcno", "FRESH NOTES");
        auto const read = ReadBackExtraOutputs(files, true);
        REQUIRE(read.has_value());
        REQUIRE(read->size() == 1);
        CHECK(read->front().kind == ExtraOutputKind::GcovNotes);
        CHECK(read->front().bytes == BytesOf("FRESH NOTES"));
    }
    SECTION("a file at the path that was never cleared is not proven the compile's")
    {
        scratch.Write("a.gcno", "LEFTOVER NOTES");
        auto const read = ReadBackExtraOutputs(files, false);
        REQUIRE_FALSE(read.has_value());
        CHECK(read.error().contains("not proven"));
    }
    SECTION("a compile that writes nothing beside its object reads nothing back, cleared or not")
    {
        auto const read = ReadBackExtraOutputs({}, false);
        REQUIRE(read.has_value());
        CHECK(read->empty());
    }
}

TEST_CASE("A hit's restored bytes count the files beside the object", "[launcher][1796]")
{
    CompileValue value;
    value.objectBlob = BytesOf("OBJECT");
    value.textRegions.push_back({ .grammar = PathCanon::Grammar::GccDiagnostics, .bytes = "not restored to disk" });
    CHECK(RestoredValueBytes(value) == 6);
    value.extraOutputs.push_back({ .kind = ExtraOutputKind::GcovNotes, .bytes = BytesOf("NOTES") });
    CHECK(RestoredValueBytes(value) == 11);
}

namespace
{
/// @return A parsed clang module interface unit, with coverage, compiled into `obj/m.cppm.o`
///         -- the line that writes BOTH kinds of file beside its object.
[[nodiscard]] ParsedCommand CoveredInterfaceUnit()
{
    std::vector<std::string> const argv { "clang++", "--coverage", "-c",          "-fmodule-output=obj/m.pcm",
                                          "m.cppm",  "-o",         "obj/m.cppm.o" };
    return ParseCommand(argv, SlashArguments::MayNameAPath);
}
} // namespace

TEST_CASE("A module interface unit writes its BMI beside the object, in table order", "[launcher][1796]")
{
    auto const files = ExtraOutputFilesOf(CoveredInterfaceUnit());
    REQUIRE(files.size() == 2);
    CHECK(files[0].kind == ExtraOutputKind::GcovNotes);
    CHECK(files[0].path == "obj/m.cppm.gcno");
    CHECK(files[1].kind == ExtraOutputKind::ClangModuleInterface);
    CHECK(files[1].role == OutputRole::ModuleInterface);
    CHECK(files[1].path == "obj/m.pcm");
    CHECK(OutputRoleName(OutputRole::ModuleInterface) == "module interface (BMI)");
}

TEST_CASE("An interface unit's value without its BMI is a stale hit, never an object alone", "[launcher][1796]")
{
    // The value a generation-8 launcher stored for a `-x c++-module` line it cached without
    // the BMI, or one a foreign producer planted: an importer would read whatever `.pcm` is
    // at the path, from another compile.
    auto const wanted = ExtraOutputFilesOf(CoveredInterfaceUnit());
    auto const notesOnly = std::to_array<ExtraOutput>({ { .kind = ExtraOutputKind::GcovNotes, .bytes = BytesOf("NOTES") } });
    auto const lacking = PlaceExtraOutputs(wanted, notesOnly);
    REQUIRE_FALSE(lacking.has_value());
    CHECK(lacking.error() == "the cached value lacks the module interface (BMI) this compile writes beside its object");

    auto const both = std::to_array<ExtraOutput>({
        { .kind = ExtraOutputKind::ClangModuleInterface, .bytes = BytesOf("CPCH") },
        { .kind = ExtraOutputKind::GcovNotes, .bytes = BytesOf("NOTES") },
    });
    auto const placed = PlaceExtraOutputs(wanted, both);
    REQUIRE(placed.has_value());
    REQUIRE(placed->size() == 2);
    CHECK(placed->at(1).role == OutputRole::ModuleInterface);
    CHECK(placed->at(1).file.path == std::filesystem::path { "obj/m.pcm" });
    CHECK(placed->at(1).file.bytes.size() == 4);

    // And a BMI beside a compile that writes none has nowhere to go.
    auto const stray = PlaceExtraOutputs(ExtraOutputFilesOf(CoverageCompile()), both);
    REQUIRE_FALSE(stray.has_value());
    CHECK(stray.error() == "the cached value carries module interface (BMI) this compile does not write");
}
