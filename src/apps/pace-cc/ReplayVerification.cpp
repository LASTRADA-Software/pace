// SPDX-License-Identifier: Apache-2.0
#include "CacheDecision.hpp"
#include "DependencyProbe.hpp"
#include "ReplayGuard.hpp"
#include "ReplayVerification.hpp"

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace Pace::Cc
{

namespace
{
    /// One spelling per location, so two spellings of one file compare equal.
    /// @param path A dependency path. @param layout Whose conventions apply.
    /// @param workingDirectory What a relative path resolves against.
    /// @return The comparison form; never a path to open.
    [[nodiscard]] std::string LocationOf(std::string_view path,
                                         PathCanon::Layout const& layout,
                                         std::string_view workingDirectory)
    {
        auto const relative = PathCanon::AnchorForLayout(path, layout) == PathCanon::Anchor::WorkingDirectory;
        auto location =
            PathCanon::LexicallyNormal(relative ? std::format("{}/{}", workingDirectory, path) : std::string { path });
        if (PathCanon::IsWindowsLayout(layout))
            std::ranges::transform(
                location, location.begin(), [](char c) { return c == '\\' ? '/' : PathCanon::AsciiLower(c); });
        return location;
    }

    /// The lines of a stream that are the compiler talking: its include notes are the dependency
    /// record, compared as one, and their order and repetition are no finding.
    /// @param region A stream region. @return Its text without the notes.
    [[nodiscard]] std::string OutputOf(TextRegion const& region)
    {
        return PathCanon::CarriesIncludeNotes(region.grammar) ? SplitIncludeNotes(region.bytes).preprocessed : region.bytes;
    }

    /// @param served The replayed text. @param fresh The fresh compile's.
    /// @return The first line they disagree on -- the fresh one, or the replayed one past the
    ///         fresh text's end -- or nothing.
    [[nodiscard]] std::optional<std::string> FirstDifferingLine(std::string_view served, std::string_view fresh)
    {
        if (served == fresh)
            return std::nullopt;
        auto const [servedAt, freshAt] = std::ranges::mismatch(served, fresh);
        auto const offset = static_cast<std::size_t>(freshAt - fresh.begin());
        auto const& text = freshAt == fresh.end() ? served : fresh;
        auto const newline = offset == 0 ? std::string_view::npos : text.rfind('\n', offset - 1);
        auto const start = newline == std::string_view::npos ? 0 : newline + 1;
        auto line = text.substr(start, text.find('\n', start) - start);
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        return std::string { line };
    }
} // namespace

ReplayDifference CompareReplay(std::span<TextRegion const> served,
                               std::span<TextRegion const> fresh,
                               std::string_view source,
                               PathCanon::Layout const& layout,
                               std::filesystem::path const& workingDirectory)
{
    auto const directory = workingDirectory.string();
    std::unordered_set<std::string> replayed { LocationOf(source, layout, directory) };
    for (auto const& path: ReplayedDependencyPaths(served, layout))
        replayed.insert(LocationOf(path, layout, directory));

    ReplayDifference difference;
    for (auto& path: ReplayedDependencyPaths(fresh, layout))
        if (!replayed.contains(LocationOf(path, layout, directory)))
        {
            difference.missingDependency = std::move(path);
            break;
        }

    // The streams come first and the depfile, a file rather than output, after them.
    auto const streams = std::min({ served.size(), fresh.size(), DepFileRegionIndex });
    for (auto const index: std::views::iota(std::size_t { 0 }, streams))
        if (!difference.output.has_value())
            difference.output = FirstDifferingLine(OutputOf(served[index]), OutputOf(fresh[index]));
    return difference;
}

HitComparison JudgeReplay(HitComparison object, ReplayDifference const& replay)
{
    // Nothing was compiled, or what was compiled failed: there is no fresh record to judge by.
    if (object.verdict == HitVerdict::NotChecked || object.verdict == HitVerdict::FreshCompileFailed)
        return object;

    if (replay.missingDependency.has_value())
    {
        auto const lacks = std::format("the replayed dependency record does not name {}", *replay.missingDependency);
        // What a clean object comparison overlooked is no part of this finding.
        auto const objectSays = object.verdict != HitVerdict::Matched && !object.detail.empty();
        object.detail = objectSays ? std::format("{}; {}", lacks, object.detail) : lacks;
        if (object.verdict != HitVerdict::Mismatched)
            object.verdict = HitVerdict::WrongDependencies;
        return object;
    }
    if (replay.output.has_value() && object.verdict == HitVerdict::Matched)
    {
        object.verdict = HitVerdict::OutputDiffers;
        object.detail = std::format("first at: {}", *replay.output);
    }
    return object;
}

} // namespace Pace::Cc
