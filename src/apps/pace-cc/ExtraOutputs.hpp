// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "AtomicFile.hpp"
#include "CmdLine.hpp"

#include <Pace/CompileCache/CompileValue.hpp>

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace Pace::Cc
{

/// The files a compile writes BESIDE its object that a hit restores with it (#1796), and
/// the one place a command line's paths meet a stored value's `extraOutputs`.
///
/// **A hit reproduces every file the build names, or it is not a hit** -- the rule
/// `ReproducesDepFile` states for the depfile, one file over. gcov's notes are the first
/// such file: gcc writes one random stamp into the `.gcno` and into the object, so the
/// notes are only usable beside the object they were compiled with. A value lacking a
/// file this compile writes is therefore a STALE hit (recompiled and re-stored), never an
/// object restored alone -- and a value carrying a file this compile does NOT write is
/// one too, since nothing could say where it goes.
///
/// A file kind is a row of one table here: the kind a stored value tags it with, the role
/// a restore names it by, and the `ParsedCommand` field that says where this compile
/// writes it. gcov's notes are one row and a clang module interface unit's BMI another; a
/// `.dwo` would be one more row, and one more kind.

/// One file this compile writes beside its object, which a stored value must carry.
struct ExtraOutputFile
{
    ExtraOutputKind kind { ExtraOutputKind::GcovNotes }; ///< What a stored value tags it with.
    OutputRole role { OutputRole::CoverageNotes };       ///< What a restore, and its diagnostic, call it.
    std::string path;                                    ///< Where this compile writes it.
};

/// The files beside its object that @p cmd writes, in table order.
/// @param cmd A parsed, cacheable command.
/// @return One entry per file it writes; empty for an ordinary compile.
[[nodiscard]] std::vector<ExtraOutputFile> ExtraOutputFilesOf(ParsedCommand const& cmd);

/// Pair what a compile writes with what a stored value carries, as the side files a
/// restore writes before the object.
///
/// One function for the check AND the mapping, so no caller can restore a mapping it did
/// not check: the answer is a STALE hit unless the value carries EXACTLY the kinds @p wanted
/// names -- every one, and no other. A stale hit recompiles and stores again; it never
/// restores the object without the file it was compiled with.
/// @param wanted The files this compile writes, from `ExtraOutputFilesOf`.
/// @param carried What the stored value carries; the result's bytes borrow from it.
/// @return The side files in @p wanted's order, or why the hit is stale, worded for the
///         `STALE HIT (...)` note.
[[nodiscard]] std::expected<std::vector<SideFile>, std::string> PlaceExtraOutputs(std::span<ExtraOutputFile const> wanted,
                                                                                  std::span<ExtraOutput const> carried);

/// Remove every file @p files names, before the compile that is to write them.
///
/// What proves a file read back after the compile is the compile's own (#1796): a build
/// directory routinely holds the `.gcno` of an earlier compile at the very path, and a
/// line that turned out not to write one would otherwise store it beside a fresh object --
/// a pair from two compiles, served to every later hit. Size, time and inode cannot tell
/// the two apart on a coarse filesystem; absence can. Safe, because the compile is about
/// to replace the file: one it does not write is one the build would not have had.
/// @param files The files this compile writes beside its object.
/// @return Nothing, or the first file that could not be removed, and why.
[[nodiscard]] std::expected<void, std::string> ClearExtraOutputs(std::span<ExtraOutputFile const> files);

/// Read back the files a finished compile wrote beside its object, for the stored value.
/// @param files The files this compile writes, from `ExtraOutputFilesOf`.
/// @param cleared Whether `ClearExtraOutputs` emptied their paths before THIS compile ran;
///        without that, a file there is not proven to be this compile's.
/// @return The extra outputs in @p files' order, or why the value must not be stored,
///         worded for the `...; not caching` note.
[[nodiscard]] std::expected<std::vector<ExtraOutput>, std::string> ReadBackExtraOutputs(
    std::span<ExtraOutputFile const> files, bool cleared);

/// The bytes a hit served restores to disk: the object and every file beside it.
///
/// What `--show-stats` reports as a hit's `valueBytes`. Counting the object alone made a
/// coverage hit look as small as its object while it wrote the notes too, and the notes of
/// a large unit are a sizeable fraction of it. The text regions are not counted: they are
/// replayed onto the console or rendered into the depfile, and never were.
/// @param value A decoded value.
/// @return The object's size plus every extra output's.
[[nodiscard]] std::uint64_t RestoredValueBytes(CompileValue const& value) noexcept;

} // namespace Pace::Cc
