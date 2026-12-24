// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "HitVerification.hpp"

#include <Pace/CompileCache/CompileValue.hpp>
#include <Pace/CompileCache/PathCanon.hpp>

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Pace::Cc
{

/// Whether what a hit REPLAYED beside its object is what this compile would have written:
/// the dependency record -- a depfile, or `cl`'s `/showIncludes` notes -- and the compiler's
/// own output ([#1707](https://github.com/LASTRADA-Software/pace/issues/1707)).
///
/// `PACE_VERIFY` compared the object alone, so a hit whose record had lost a header verified as
/// clean: the object is right, and the build then never rebuilds this translation unit when that
/// header changes.
///
/// Both sides are regions in the positional order `CompileValue` stores them in, localized, with
/// the canonical `/showIncludes` marker, so one spelling rule reaches both.

/// What a comparison of two sets of regions found. Two members rather than one answer, because
/// only the first is a fault.
struct ReplayDifference
{
    /// The first file this compile read that the replayed record does not name, as the fresh
    /// record spells it. A header the build system will not watch.
    std::optional<std::string> missingDependency;
    /// The first line of compiler output the two disagree on, or nothing when they agree.
    /// Not a fault by itself: see `HitVerdict::OutputDiffers`.
    std::optional<std::string> output;

    [[nodiscard]] friend bool operator==(ReplayDifference const&, ReplayDifference const&) = default;
};

/// Compare what a hit replayed against what a fresh compile wrote.
///
/// **Only a dependency the replayed record LACKS counts**, never one it names in addition: the
/// extra one costs a rebuild nobody needed, while the missing one is a change the build never
/// sees. Never the translation unit itself, which the build names as the rule's own input whatever the
/// record says. And only the paths this build answers for (`ReplayedDependencyPaths`): toolchain and
/// system headers differ between two machines sharing a cache by design.
///
/// Paths are compared as locations, not as spellings: resolved against @p workingDirectory,
/// `..`-collapsed, and on a Windows layout folded for case and separator. Pure: touches no
/// filesystem.
/// @param served The regions the hit replayed, localized.
/// @param fresh The regions the fresh compile produced, in the same order and spelling.
/// @param source The translation unit, as the command line names it.
/// @param layout This machine's roots.
/// @param workingDirectory What relative paths resolve against.
/// @return What differs.
[[nodiscard]] ReplayDifference CompareReplay(std::span<TextRegion const> served,
                                             std::span<TextRegion const> fresh,
                                             std::string_view source,
                                             PathCanon::Layout const& layout,
                                             std::filesystem::path const& workingDirectory);

/// Fold what the replay comparison found into the object's verdict.
///
/// The more serious finding is the one reported. A `Mismatched` object keeps its verdict and says
/// the record is wrong as well. A record that lacks a dependency outranks every other verdict that
/// comes from a fresh compile that SUCCEEDED, a cross-checkout or nondeterministic object included,
/// since neither excuses it. Differing output replaces only a clean `Matched`.
/// @param object What comparing the objects found.
/// @param replay What comparing the rest found.
/// @return The verdict to report.
[[nodiscard]] HitComparison JudgeReplay(HitComparison object, ReplayDifference const& replay);

} // namespace Pace::Cc
