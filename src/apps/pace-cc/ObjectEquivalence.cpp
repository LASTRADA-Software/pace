// SPDX-License-Identifier: Apache-2.0
#include "ObjectEquivalence.hpp"
#include "ObjectSections.hpp"

#include <Pace/Core/Endian.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <optional>
#include <ranges>
#include <string_view>
#include <vector>

namespace Pace::Cc
{

namespace
{
    /// The `TimeDateStamp` field is four bytes wide in both COFF layouts.
    constexpr std::size_t TimeDateStampWidth = 4;

    /// How many differing offsets to look at when describing a difference.
    ///
    /// Enough to name every section involved in the cases measured (twelve bytes is
    /// the worst of them) with room to spare, and bounded so that two entirely
    /// unrelated objects do not walk a megabyte to say "these differ".
    constexpr std::size_t DescribeBudget = 4096;

    /// Where two images differ, and whether that list is the whole story.
    struct DifferenceMap
    {
        /// The differing offsets, in order.
        std::vector<std::size_t> offsets;
        /// True when the scan REACHED ITS BUDGET with differences still to find, so
        /// `offsets` is a PREFIX.
        ///
        /// **"Reached its budget", never "stopped before the end of the file."** The
        /// two coincide on the failing case and differ on every passing one, which is
        /// why the second spelling passed the case written for it and was wrong
        /// everywhere else: the scan stops one byte past the LAST difference, which is
        /// almost never end-of-file, so `at < left.size()` called every ordinary
        /// comparison truncated and silently disabled the classification this flag
        /// exists to protect.
        ///
        /// Carried rather than inferred from `offsets.size() == DescribeBudget`,
        /// because two conclusions below are only sound over a COMPLETE list: that a
        /// difference is confined to the driver's path records (so the code is
        /// identical), and that a count is a total. Both are stated to an operator as
        /// facts, and a prefix would let each of them be confidently wrong.
        bool truncated { false };
    };

    /// The offsets at which @p left and @p right differ, up to `DescribeBudget`.
    ///
    /// Driven by `std::mismatch` rather than a byte loop, because the equal RUNS are
    /// what dominate: the ordinary Windows hit differs in four bytes of a file that
    /// may be megabytes, and a per-byte compare would walk all of it scalar. This
    /// skips each equal run at `memcmp` speed and stops at the budget.
    ///
    /// @param left One image.
    /// @param right The other, of the same length.
    /// @return The differing offsets, in order, and whether the budget cut them short.
    [[nodiscard]] DifferenceMap DifferingOffsets(std::span<std::byte const> left, std::span<std::byte const> right)
    {
        std::vector<std::size_t> offsets;
        std::size_t at = 0;
        auto truncated = false;
        while (at < left.size())
        {
            auto const tail = left.subspan(at);
            auto const [l, r] = std::ranges::mismatch(tail, right.subspan(at));
            // No further difference: the list is COMPLETE, however far through the
            // images this stopped. Deriving truncation from `at < left.size()` instead
            // called every ordinary comparison truncated -- the scan stops one byte
            // past the last difference, which is almost never the end of the file --
            // and that suppressed the classification these flags exist to protect.
            if (l == tail.end())
                break;
            if (offsets.size() == DescribeBudget)
            {
                truncated = true;
                break;
            }
            at += static_cast<std::size_t>(std::ranges::distance(tail.begin(), l));
            offsets.push_back(at);
            ++at;
        }
        return { .offsets = std::move(offsets), .truncated = truncated };
    }

    /// Sections the MSVC-family drivers fill with a record of WHERE they compiled
    /// rather than WHAT -- debug records, and `cl`'s checksum over them.
    ///
    /// **Not an excuse list.** Nothing here is overlooked; a difference confined to
    /// these answers `PathRecordsOnly`, which `HitVerification` still reports and still
    /// counts as a verify mismatch -- the fresh object is the one linked. It is the list
    /// that lets the verdict say which finding this is -- a hit built at another path,
    /// or different code -- because those are acted on differently and "wrong object"
    /// alone means neither.
    ///
    /// `.debug$T` belongs here as much as `.debug$S`: measured with `cl` 19.51 and
    /// VS's clang-cl under `/Z7`, two checkouts whose roots differ in length differ in
    /// the SIZE of both, because the type records carry `LF_BUILDINFO` -- the working
    /// directory and the source path.
    constexpr std::array<std::string_view, 3> PathRecordSections { ".debug$S", ".debug$T", ".chks64" };

    /// @param name A section name. @return Whether it is one of `PathRecordSections`.
    [[nodiscard]] bool IsPathRecord(std::string_view name) noexcept
    {
        return std::ranges::find(PathRecordSections, name) != PathRecordSections.end();
    }

    /// The section-header fields that say where a section's parts sit in the FILE.
    /// Any size change earlier in the file moves them, so they are never compared; what
    /// they point at is.
    constexpr std::array PlacementFields { CoffSectionHeader.data,
                                           CoffSectionHeader.relocations,
                                           CoffSectionHeader.lineNumbers };

    /// The same, plus the two extents a path record's own contents decide. Only a
    /// path-record section may differ in them, because only its contents may differ.
    constexpr std::array PathRecordHeaderFields { CoffSectionHeader.size,
                                                  CoffSectionHeader.data,
                                                  CoffSectionHeader.relocations,
                                                  CoffSectionHeader.lineNumbers,
                                                  CoffSectionHeader.relocationCount };

    /// @param fields Fields of one record. @return Whether they are in ascending,
    ///        non-overlapping order, which `EqualOutside` walks them in.
    [[nodiscard]] constexpr bool Ascending(std::span<CoffField const> fields) noexcept
    {
        return std::ranges::adjacent_find(
                   fields, [](CoffField const& left, CoffField const& right) { return left.at + left.width > right.at; })
               == fields.end();
    }
    static_assert(Ascending(PlacementFields));
    static_assert(Ascending(PathRecordHeaderFields));

    /// Whether two records of one layout are equal everywhere outside @p skipped.
    /// @param left One record.
    /// @param right The other; a different length is a difference.
    /// @param skipped The fields allowed to differ, ascending.
    [[nodiscard]] bool EqualOutside(std::span<std::byte const> left,
                                    std::span<std::byte const> right,
                                    std::span<CoffField const> skipped)
    {
        if (left.size() != right.size())
            return false;
        std::size_t at = 0;
        for (auto const& field: skipped)
        {
            auto const end = std::min(field.at, left.size());
            if (at < end && !std::ranges::equal(left.subspan(at, end - at), right.subspan(at, end - at)))
                return false;
            at = std::max(at, std::min(field.at + field.width, left.size()));
        }
        return std::ranges::equal(left.subspan(at), right.subspan(at));
    }

    /// A symbol record's `SectionNumber`, signed, at the layout's width.
    /// @param layout The layout. @param record One symbol record, whole.
    [[nodiscard]] std::int64_t SectionNumberOf(CoffLayout const& layout, std::span<std::byte const> record) noexcept
    {
        constexpr std::size_t SectionNumberAt = 12;
        auto const field = record.subspan(SectionNumberAt);
        // Signed in the format, read unsigned and reinterpreted: the special numbers are
        // negative (-1 absolute, -2 debug), and none of them names a section.
        if (layout.symbolSectionNumberWidth == 2)
            return static_cast<std::int16_t>(ReadLittleEndian<std::uint16_t>(field));
        return static_cast<std::int32_t>(ReadLittleEndian<std::uint32_t>(field));
    }

    /// Whether two symbol tables are the same, a path record's CONTENTS fields aside.
    ///
    /// Every record is compared whole except the auxiliary records of a section
    /// definition (`STATIC`, a positive section number) whose section is a path record:
    /// those carry that section's length, relocation count and checksum, which move
    /// with the paths, so only `CoffSectionDefinitionContents` is skipped -- the
    /// associated section and the COMDAT selection are still compared.
    /// @param layout The layout both were read by.
    /// @param served The served image's symbol records.
    /// @param fresh The fresh image's, the same length.
    /// @param pathRecord Per section, by index, whether the FRESH image calls it a path
    ///        record. Sound to take from one side: names are compared too.
    [[nodiscard]] bool SymbolsEqual(CoffLayout const& layout,
                                    std::span<std::byte const> served,
                                    std::span<std::byte const> fresh,
                                    std::vector<bool> const& pathRecord)
    {
        if (served.size() != fresh.size())
            return false;
        auto const width = layout.symbolRecordSize;
        auto const count = fresh.size() / width;
        auto const record = [width](std::span<std::byte const> table, std::size_t index) {
            return table.subspan(index * width, width);
        };
        constexpr std::array ContentsOnly { CoffSectionDefinitionContents };
        std::size_t index = 0;
        while (index < count)
        {
            auto const primary = record(fresh, index);
            if (!std::ranges::equal(record(served, index), primary))
                return false;
            auto const aux = std::to_integer<std::size_t>(primary[layout.symbolAuxCountAt]);
            // Auxiliary records running past the table are no table at all.
            if (aux > count - index - 1)
                return false;
            auto const section = SectionNumberOf(layout, primary);
            auto const definesPathRecord =
                std::to_integer<std::uint8_t>(primary[layout.symbolStorageClassAt]) == CoffStaticStorageClass && section > 0
                && static_cast<std::size_t>(section) <= pathRecord.size()
                && pathRecord[static_cast<std::size_t>(section) - 1];
            for (auto const offset: std::views::iota(std::size_t { 1 }, aux + 1))
            {
                auto const left = record(served, index + offset);
                auto const right = record(fresh, index + offset);
                if (definesPathRecord ? !EqualOutside(left, right, ContentsOnly) : !std::ranges::equal(left, right))
                    return false;
            }
            index += 1 + aux;
        }
        return true;
    }

    /// Where two COFF images differ, region by region.
    struct StructuralDifference
    {
        /// Sections whose header, data, relocations or line numbers differ, in table order.
        std::vector<std::string> sections;
        /// Regions that differ and are no path record's contents: the file header, a path
        /// record's own section header beyond its extents, the symbol and string tables.
        std::vector<std::string> elsewhere;
        /// The two do not have the same SHAPE, and this says how; nothing else was compared.
        std::optional<std::string> shape;
    };

    /// Compare two COFF images structurally, so a difference is placed even when one
    /// image is longer than the other.
    ///
    /// The one place a verdict is drawn from the section walk, so the walk is the strict
    /// one: any region either image cannot account for is no comparison at all, and the
    /// caller falls back to saying only that the images differ.
    /// @param layout The layout of the fresh image.
    /// @param served The cache's bytes.
    /// @param fresh The compiler's bytes.
    /// @return What differs, or nothing when either image cannot be followed.
    [[nodiscard]] std::optional<StructuralDifference> CompareCoffStructure(CoffLayout const& layout,
                                                                           std::span<std::byte const> served,
                                                                           std::span<std::byte const> fresh)
    {
        auto const left = ReadCoffStructure(layout, served);
        auto const right = ReadCoffStructure(layout, fresh);
        if (!left.has_value() || !right.has_value())
            return std::nullopt;

        StructuralDifference found;
        if (left->sections.size() != right->sections.size())
        {
            found.shape = std::format("the cached object has {} section(s) where this compile produces {}",
                                      left->sections.size(),
                                      right->sections.size());
            return found;
        }

        auto headerFields = std::array { CoffField { .at = layout.timeDateStampAt, .width = 4 },
                                         CoffField { .at = layout.symbolPointerAt, .width = 4 } };
        std::ranges::sort(headerFields, {}, &CoffField::at);
        if (!EqualOutside(left->header, right->header, headerFields))
            found.elsewhere.emplace_back("the file header");

        std::vector<bool> pathRecord;
        pathRecord.reserve(right->sections.size());
        for (auto const index: std::views::iota(std::size_t { 0 }, right->sections.size()))
        {
            auto const& mine = left->sections[index];
            auto const& theirs = right->sections[index];
            auto const path = IsPathRecord(theirs.name);
            pathRecord.push_back(path);
            auto const headerSame = path ? EqualOutside(mine.header, theirs.header, PathRecordHeaderFields)
                                         : EqualOutside(mine.header, theirs.header, PlacementFields);
            auto const contentsSame = std::ranges::equal(mine.data, theirs.data)
                                      && std::ranges::equal(mine.relocations, theirs.relocations)
                                      && std::ranges::equal(mine.lineNumbers, theirs.lineNumbers);
            // A path record's header differing in what its contents do NOT decide -- its
            // name, its characteristics -- is not a path-record difference: the name tested
            // above is the FRESH one, and a served section of another name or kind at this
            // index must not borrow it.
            if (path && !headerSame)
                found.elsewhere.push_back(std::format("the section header of {}", theirs.name));
            auto const differs = path ? !contentsSame : (!headerSame || !contentsSame);
            if (differs && std::ranges::find(found.sections, theirs.name) == found.sections.end())
                found.sections.push_back(theirs.name);
        }

        if (!SymbolsEqual(layout, left->symbols, right->symbols, pathRecord))
            found.elsewhere.emplace_back("the symbol table");
        if (!std::ranges::equal(left->strings, right->strings))
            found.elsewhere.emplace_back("the string table");
        return found;
    }

    /// Render @p names as `a, b and c`.
    /// @param names What to join; never empty.
    /// @return The rendered list.
    template <typename Name>
    [[nodiscard]] std::string JoinNames(std::vector<Name> const& names)
    {
        std::string out;
        for (auto const index: std::views::iota(std::size_t { 0 }, names.size()))
        {
            if (index != 0)
                out += index + 1 == names.size() ? " and " : ", ";
            out += names[index];
        }
        return out;
    }

    /// Say where two differing images differ, as well as can be told, and which kind of
    /// difference it is.
    ///
    /// @param layout The fresh image's layout, or null when it is not COFF.
    /// @param served The cache's bytes.
    /// @param fresh The compiler's bytes.
    /// @param difference Where same-length images differ by offset, the clock already
    ///        removed; disengaged when the lengths differ.
    /// @return `PathRecordsOnly` or `Different`, with a sentence naming the difference.
    [[nodiscard]] ObjectComparisonResult DescribeDifference(CoffLayout const* layout,
                                                            std::span<std::byte const> served,
                                                            std::span<std::byte const> fresh,
                                                            std::optional<DifferenceMap> const& difference)
    {
        // Where the bytes differ, by offset, for images of one length; for two lengths,
        // the lengths. "at least" when the offset scan was cut short: a capped count
        // rendered as a total is a precise-looking wrong number.
        auto const positions =
            difference.has_value()
                ? std::format("{}{} differing byte(s), first at offset {}",
                              difference->truncated ? "at least " : "",
                              difference->offsets.size(),
                              difference->offsets.front())
                : std::format("the cached object is {} bytes where this compile produces {}", served.size(), fresh.size());
        auto const different = [](std::string detail) {
            return ObjectComparisonResult { .outcome = ObjectComparison::Different, .detail = std::move(detail) };
        };
        if (layout == nullptr)
            return different(positions);

        auto const structure = CompareCoffStructure(*layout, served, fresh);
        if (!structure.has_value())
            return different(positions);
        if (structure->shape.has_value())
            return different(*structure->shape);

        auto const& sections = structure->sections;
        auto const& elsewhere = structure->elsewhere;
        // The one route to the verdict, and every region was compared to reach it: the
        // headers, every section's data, relocations and line numbers, the symbol and
        // string tables. The offset scan's budget plays no part, so a long difference in
        // `.debug$S` cannot push a `.text$mn` one out of sight.
        if (!sections.empty() && elsewhere.empty() && std::ranges::all_of(sections, IsPathRecord))
            return { .outcome = ObjectComparison::PathRecordsOnly,
                     .detail = std::format("the two differ only in {}, the debug records and checksum of where the "
                                           "compile happened; code, data, relocations and symbols are identical",
                                           JoinNames(sections)) };

        std::vector<std::string> places { sections };
        places.insert(places.end(), elsewhere.begin(), elsewhere.end());
        if (places.empty())
            return different(std::format("{}, outside every header, section and table", positions));
        return different(std::format("{}, in {}", positions, JoinNames(places)));
    }
} // namespace

ObjectComparisonResult CompareObjectImages(std::span<std::byte const> served, std::span<std::byte const> fresh)
{
    if (served.size() == fresh.size() && (served.empty() || std::memcmp(served.data(), fresh.data(), served.size()) == 0))
        return { .outcome = ObjectComparison::Identical, .detail = {} };

    // The FRESH image decides which layout applies, and only the fresh one: it is
    // this toolchain's own output, so a format this cannot lay out is this code's
    // blind spot. Deciding from the served image instead would let a damaged or
    // foreign object talk the verifier out of answering, which is the same silence
    // by another route.
    auto const* layout = ChooseCoffLayout(fresh);

    // Before the `/bigobj` refusal, because it does not need a layout: two files of
    // different lengths are not the same compile whatever format they are in, and
    // answering `Unsupported` here would throw away unambiguous evidence of a wrong
    // object -- a truncated cache entry on a toolchain this build cannot lay out
    // would then be reported as "cannot verify" rather than as the finding it is.
    // Where the layout IS known, the structure still places the difference (#1787):
    // a hit from another checkout differs in length whenever the roots do.
    if (served.size() != fresh.size())
        return DescribeDifference(layout, served, fresh, std::nullopt);

    if (layout == nullptr && HasBigObjSignature(fresh))
        return { .outcome = ObjectComparison::Unsupported,
                 .detail = "this compiler writes an MSVC object format this build cannot lay out, so the clock it "
                           "stamps into every object cannot be told apart from a real difference" };

    auto difference = DifferingOffsets(served, fresh);

    // Drop the one normalised region, and only it. A difference reaching past it is a
    // finding -- see PathRecordSections for why that includes the path records.
    if (layout != nullptr)
    {
        auto const stampAt = layout->timeDateStampAt;
        auto const removed = std::ranges::remove_if(difference.offsets, [stampAt](std::size_t offset) {
            return offset >= stampAt && offset < stampAt + TimeDateStampWidth;
        });
        difference.offsets.erase(removed.begin(), removed.end());
    }

    if (difference.offsets.empty())
        return { .outcome = ObjectComparison::EquivalentApartFromVolatile,
                 .detail = "the compiler's timestamp, which every MSVC-family driver stamps into the object header" };

    return DescribeDifference(layout, served, fresh, difference);
}

} // namespace Pace::Cc
