// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <Pace/Core/Bytes.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Pace::Cc::Test
{

/// Building COFF object images for tests, in ONE place.
///
/// Synthetic rather than compiled, because most of what has to be asserted about
/// object equivalence cannot be produced on demand by a compiler: an object whose
/// `.text$mn` differs while everything else matches is what a WRONG object looks
/// like, and no arrangement of flags makes `cl` emit one.
///
/// Shared rather than written per test file for the reason
/// `StubObjectTestSupport.hpp` and `src/tests/ScriptedSocket.hpp` both record: two
/// hand-rolled copies of one layout had already diverged -- one of them set
/// `PointerToSymbolTable` to zero and so exercised the other arm of the consistency
/// check than its own test name claimed -- and one of them hand-recomputed the
/// header and section-header sizes a third time, in a constant meant to point at
/// section DATA. When a layout constant moves, a private copy stops testing what it
/// says it tests and reports nothing.

/// One section of a stub object.
struct StubSection
{
    std::string name;
    std::string data;
};

/// Which of the two COFF header layouts a stub is built to.
enum class StubLayout : std::uint8_t
{
    /// The ordinary `IMAGE_FILE_HEADER`.
    Standard,
    /// `ANON_OBJECT_HEADER_BIGOBJ`, which `cl /bigobj` writes -- a different
    /// structure, whose clock is at offset 8 and whose section count is 32 bits.
    BigObj,
};

/// Bytes the fixed header occupies, and therefore where the section table starts.
/// @param layout Which layout.
/// @return The size.
[[nodiscard]] constexpr std::size_t StubHeaderSize(StubLayout layout) noexcept
{
    return layout == StubLayout::BigObj ? 56U : 20U;
}

/// A COFF section header is forty bytes in both layouts.
inline constexpr std::size_t StubSectionHeaderSize = 40;

/// Bytes one symbol record -- primary or auxiliary -- occupies.
/// @param layout Which layout.
/// @return 18, or 20 on `/bigobj`.
[[nodiscard]] constexpr std::size_t StubSymbolRecordSize(StubLayout layout) noexcept
{
    return layout == StubLayout::BigObj ? 20U : 18U;
}

/// How many symbol records a stub carries.
inline constexpr std::size_t StubSymbolCount = 2;

/// Write @p value into @p bytes at @p at, little-endian, over @p width bytes.
/// @param bytes The image being built.
/// @param at Where the field starts.
/// @param width How wide it is.
/// @param value What to store.
inline void PutLe(std::vector<std::byte>& bytes, std::size_t at, std::size_t width, std::uint64_t value)
{
    // The bound is checked rather than assumed, and it is what keeps GCC quiet: at
    // -O3 it inlines `vector::operator[]` far enough to see a possibly-null data
    // pointer and reports `-Werror=null-dereference`, which clang and MSVC do not.
    // The check is a real precondition too -- a builder writing past its own image
    // is a defect in the builder -- so this is the source fix rather than a silencer.
    if (at + width > bytes.size())
        return;
    for (auto const index: std::views::iota(std::size_t { 0 }, width))
        bytes[at + index] = static_cast<std::byte>((value >> (8U * index)) & 0xFFU);
}

/// One section of a detailed stub object: everything a structural comparison reads.
struct StubCoffSection
{
    std::string name;
    std::string data;
    /// Raw relocation records, ten bytes each, written after the data.
    std::string relocations;
    /// `Characteristics`. With `IMAGE_SCN_LNK_NRELOC_OVFL` set, `NumberOfRelocations` is
    /// written saturated and the first record must carry the real count.
    std::uint32_t characteristics {};
    /// `SizeOfRawData` for a section with NO data in the file -- `.bss`. Ignored when
    /// `data` is not empty.
    std::uint32_t uninitializedSize {};
};

/// `IMAGE_SCN_LNK_NRELOC_OVFL`.
inline constexpr std::uint32_t StubRelocationOverflow = 0x01000000;

/// One relocation record.
/// @param virtualAddress `VirtualAddress` -- or, for an overflowed table's first record, the count.
/// @param symbol `SymbolTableIndex`.
/// @param type `Type`.
/// @return The ten bytes.
[[nodiscard]] inline std::string StubRelocation(std::uint32_t virtualAddress, std::uint32_t symbol, std::uint16_t type)
{
    std::vector<std::byte> bytes(10, std::byte { 0 });
    PutLe(bytes, 0, 4, virtualAddress);
    PutLe(bytes, 4, 4, symbol);
    PutLe(bytes, 8, 2, type);
    return std::string { AsStringView(bytes) };
}

/// One primary symbol record, at @p layout's width.
/// @param name Up to eight characters.
/// @param sectionNumber `SectionNumber`, 1-based.
/// @param storageClass `StorageClass`.
/// @param auxCount `NumberOfAuxSymbols`.
/// @param layout Which layout.
/// @return The record.
[[nodiscard]] inline std::string StubSymbol(std::string_view name,
                                            std::int32_t sectionNumber,
                                            std::uint8_t storageClass,
                                            std::uint8_t auxCount,
                                            StubLayout layout = StubLayout::Standard)
{
    auto const big = layout == StubLayout::BigObj;
    std::vector<std::byte> bytes(StubSymbolRecordSize(layout), std::byte { 0 });
    std::ranges::transform(name | std::views::take(8), bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
    PutLe(bytes, 12, big ? 4 : 2, static_cast<std::uint32_t>(sectionNumber));
    PutLe(bytes, big ? 18 : 16, 1, storageClass);
    PutLe(bytes, big ? 19 : 17, 1, auxCount);
    return std::string { AsStringView(bytes) };
}

/// One section-definition auxiliary record, at @p layout's width.
/// @param length `Length`.
/// @param checksum `CheckSum`.
/// @param number `Number` (the associated section).
/// @param selection `Selection`.
/// @param layout Which layout.
/// @return The record.
[[nodiscard]] inline std::string StubSectionAux(std::uint32_t length,
                                                std::uint32_t checksum,
                                                std::uint16_t number,
                                                std::uint8_t selection,
                                                StubLayout layout = StubLayout::Standard)
{
    std::vector<std::byte> bytes(StubSymbolRecordSize(layout), std::byte { 0 });
    PutLe(bytes, 0, 4, length);
    PutLe(bytes, 8, 4, checksum);
    PutLe(bytes, 12, 2, number);
    PutLe(bytes, 14, 1, selection);
    return std::string { AsStringView(bytes) };
}

/// A section name field as clang spells one whose string-table offset no longer fits seven
/// decimal digits: `//`, then six base-64 digits, most significant first.
/// @param offset The string-table offset.
/// @return The eight characters.
[[nodiscard]] inline std::string StubBase64NameField(std::uint64_t offset)
{
    constexpr std::string_view Digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string field(8, '/');
    for (auto const digit: std::views::iota(std::size_t { 0 }, std::size_t { 6 }))
    {
        field[7 - digit] = Digits[offset % 64];
        offset /= 64;
    }
    return field;
}

/// How a stub spells the string-table offset of a section name longer than eight characters.
enum class StubLongName : std::uint8_t
{
    Decimal, ///< `/4`: what a compiler writes while the offset fits seven digits.
    Base64,  ///< `//AAAAAE`: what clang writes past that (`StubBase64NameField`).
};

/// Build a structurally valid COFF object with relocations and a symbol table.
///
/// Each section's data, then its relocations, in table order; then the symbol records;
/// then the string table, last, opening with its own size.
/// @param sections The sections, in table order.
/// @param symbols The symbol table's records, primary and auxiliary, each at the layout's width.
/// @param timestamp What to put in `TimeDateStamp`.
/// @param layout Which header layout to write.
/// @param version The `/bigobj` version field; ignored for the standard layout.
/// @param longName How a long section name's offset is spelled.
/// @param namesPadding NUL bytes the string table holds before the first long name.
/// @return The image.
[[nodiscard]] inline std::vector<std::byte> BuildCoffDetailed(std::vector<StubCoffSection> const& sections,
                                                              std::vector<std::string> const& symbols,
                                                              std::uint32_t timestamp,
                                                              StubLayout layout = StubLayout::Standard,
                                                              std::uint16_t version = 2,
                                                              StubLongName longName = StubLongName::Decimal,
                                                              std::size_t namesPadding = 0)
{
    auto const big = layout == StubLayout::BigObj;
    auto const tableAt = StubHeaderSize(layout);
    auto const dataAt = tableAt + (StubSectionHeaderSize * sections.size());

    std::size_t payload = 0;
    for (auto const& section: sections)
        payload += section.data.size() + section.relocations.size();
    std::size_t symbolBytes = 0;
    for (auto const& symbol: symbols)
        symbolBytes += symbol.size();

    auto const symbolsAt = dataAt + payload;
    auto const stringsAt = symbolsAt + symbolBytes;
    auto const symbolCount = symbolBytes / StubSymbolRecordSize(layout);

    // A name longer than the eight-byte field is spelled `/<offset>` into the string
    // table, the way a compiler writes `.debug_info` -- so a reader that does not
    // resolve it sees `/4` and cannot tell a debug section from program data.
    std::string longNames(namesPadding, '\0');
    std::vector<std::string> fieldNames;
    for (auto const& section: sections)
    {
        if (section.name.size() <= 8)
        {
            fieldNames.push_back(section.name);
            continue;
        }
        auto const offset = 4 + longNames.size();
        fieldNames.push_back(longName == StubLongName::Base64 ? StubBase64NameField(offset) : "/" + std::to_string(offset));
        longNames += section.name;
        longNames.push_back('\0');
    }

    // The string table opens with its own size, INCLUDING those four bytes, and is
    // the last thing in the file -- which is what makes a truncated object detectable.
    std::vector<std::byte> image(stringsAt + 4 + longNames.size(), std::byte { 0 });
    auto const put = [&image](std::size_t at, std::string_view bytes) {
        std::ranges::transform(bytes, std::next(image.begin(), static_cast<std::ptrdiff_t>(at)), [](char c) {
            return static_cast<std::byte>(c);
        });
    };

    if (big)
    {
        PutLe(image, 0, 2, 0);
        PutLe(image, 2, 2, 0xFFFF);
        PutLe(image, 4, 2, version);
        PutLe(image, 6, 2, 0x8664);
        PutLe(image, 8, 4, timestamp);
        PutLe(image, 44, 4, sections.size());
        PutLe(image, 48, 4, symbolsAt);
        PutLe(image, 52, 4, symbolCount);
    }
    else
    {
        PutLe(image, 0, 2, 0x8664);
        PutLe(image, 2, 2, sections.size());
        PutLe(image, 4, 4, timestamp);
        PutLe(image, 8, 4, symbolsAt);
        PutLe(image, 12, 4, symbolCount);
        PutLe(image, 16, 2, 0);
        PutLe(image, 18, 2, 0);
    }

    auto cursor = dataAt;
    for (auto const index: std::views::iota(std::size_t { 0 }, sections.size()))
    {
        auto const at = tableAt + (StubSectionHeaderSize * index);
        auto const& section = sections[index];
        put(at, std::string_view { fieldNames[index] }.substr(0, 8));
        PutLe(image, at + 16, 4, section.data.empty() ? section.uninitializedSize : section.data.size());
        PutLe(image, at + 20, 4, section.data.empty() ? 0 : cursor);
        put(cursor, section.data);
        cursor += section.data.size();
        if (!section.relocations.empty())
        {
            PutLe(image, at + 24, 4, cursor);
            auto const overflowed = (section.characteristics & StubRelocationOverflow) != 0;
            PutLe(image, at + 32, 2, overflowed ? 0xFFFF : section.relocations.size() / 10);
            put(cursor, section.relocations);
            cursor += section.relocations.size();
        }
        PutLe(image, at + 36, 4, section.characteristics);
    }

    for (auto const& symbol: symbols)
    {
        put(cursor, symbol);
        cursor += symbol.size();
    }

    PutLe(image, stringsAt, 4, 4 + longNames.size());
    put(stringsAt + 4, longNames);
    return image;
}

/// Build a structurally valid COFF object: data only, no relocations, and
/// `StubSymbolCount` empty symbol records.
///
/// @param sections The sections, in file order.
/// @param timestamp What to put in `TimeDateStamp`.
/// @param layout Which header layout to write.
/// @param version The `/bigobj` version field; ignored for the standard layout.
/// @return The image.
[[nodiscard]] inline std::vector<std::byte> BuildCoff(std::vector<StubSection> const& sections,
                                                      std::uint32_t timestamp,
                                                      StubLayout layout = StubLayout::Standard,
                                                      std::uint16_t version = 2)
{
    std::vector<StubCoffSection> detailed;
    std::ranges::transform(sections, std::back_inserter(detailed), [](StubSection const& section) {
        return StubCoffSection {
            .name = section.name, .data = section.data, .relocations = {}, .characteristics = 0, .uninitializedSize = 0
        };
    });
    std::vector<std::string> const symbols(StubSymbolCount, std::string(StubSymbolRecordSize(layout), '\0'));
    return BuildCoffDetailed(detailed, symbols, timestamp, layout, version);
}

/// Where `BuildCoff` puts the first byte of the first section's DATA.
///
/// Derived from the same constants the builder uses rather than spelled out, so a
/// corruption case cannot quietly start flipping a byte in the header -- part of
/// which the comparison is allowed to overlook, which would make such a case pass
/// for the opposite of its stated reason.
/// @param sectionCount How many sections the image has.
/// @param layout Which header layout it was built to.
/// @return The offset of the first section's data.
[[nodiscard]] constexpr std::size_t StubFirstSectionDataAt(std::size_t sectionCount,
                                                           StubLayout layout = StubLayout::Standard) noexcept
{
    return StubHeaderSize(layout) + (StubSectionHeaderSize * sectionCount);
}

/// The sections a `cl` object carries, near enough for these cases.
/// @param code What `.text$mn` holds.
/// @param objectPath What the driver's path record holds.
/// @param sourceHash What the source checksum record holds.
/// @return The sections, in the order `cl` emits them.
[[nodiscard]] inline std::vector<StubSection> ClSections(std::string code,
                                                         std::string objectPath = "C:\\build\\tu.obj",
                                                         std::string sourceHash = "01234567")
{
    return { { .name = ".drectve", .data = "-defaultlib:libcpmt" },
             { .name = ".debug$S", .data = std::move(objectPath) },
             { .name = ".text$mn", .data = std::move(code) },
             { .name = ".chks64", .data = std::move(sourceHash) } };
}

} // namespace Pace::Cc::Test
