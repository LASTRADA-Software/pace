// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "CmdLine.hpp"
#include "DirectManifest.hpp"

#include <Pace/CompileCache/PathCanon.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Pace::Cc
{

/// Whether a header the compiler did NOT find last time would be found now (#1754).
///
/// ## The defect
///
/// A direct-mode manifest re-hashes the headers a compile FOUND. It says nothing about the places
/// searched BEFORE each one, so a header created there later -- `src\inc0\a.hpp` in front of
/// `src\inc\a.hpp`, or an `a.hpp` beside the includer, which `#include "..."` searches first --
/// changes what the compiler would read while every recorded hash still matches. The manifest
/// validated and served the object built from the shadowed header. MSVC code bases repeat
/// `pch.h`, `Resource.h` and `stdafx.h` across modules, which is how a new file becomes a shadow.
///
/// ## The census
///
/// The launcher does not see an `#include` spelling, only the path the compiler resolved. So it
/// over-approximates, which is the safe direction: every recorded header `H` lying under a
/// search directory `D` gives a TAIL, `H` relative to `D`; every search directory `S` joined to
/// every tail is a CANDIDATE a compiler might have found instead. The census is the set of
/// candidates that EXIST. A manifest records it, and a later census that names a candidate the
/// recorded one did not is a shadow that appeared -- the manifest is refused, and the ordinary
/// preprocessed key decides.
///
/// Over-approximation costs a manifest miss when a same-named file appears in a directory the
/// compiler would in fact have searched LATER. It never costs a wrong hit, because every place
/// the compiler can search before the recorded header is a candidate:
/// - the command line's include directories (`PathValueRole::IncludeDir`),
/// - the include-search environment (`INCLUDE`, `CPATH`, ...),
/// - and the directory of every recorded header and of the translation unit, which is where a
///   quoted include is looked up first (MSVC searches every open includer's directory).
///
/// ## What it does not see
///
/// A header reached through a spelling that climbs out of its search directory
/// (`#include "../common/x.h"`) has no tail under any search directory but its own, so a shadow
/// of THAT spelling is not a candidate. Recorded rather than solved: closing it needs the
/// `#include` text, which the launcher does not read.
///
/// Directories inside a compiler's own install are not searched for shadows: their contents
/// change only with the compiler, which the toolchain stamp already keys.
///
/// ## A header that was only ASKED about (#1755)
///
/// `__has_include("opt.hpp")` that answered false opens nothing, so the compiler reports nothing
/// and no recorded header has that tail: creating `opt.hpp` later changed the compile and kept the
/// hit. This is the one place the launcher DOES read source text. `ScanIncludeProbes` collects the
/// operands of every `__has_include` and `__has_include_next` in the recorded files, the manifest
/// stores them, and the census takes each as one more tail, joined to every directory -- so a
/// probed header that appears, or one that was there and goes, is a census that differs.
///
/// The scan reads text and expands nothing, which is the safe direction for a LITERAL operand (one
/// in a comment or a dead branch costs a candidate) and no direction at all for any other: an
/// operand that is a macro, or a wrapper's parameter (`#define HAS(x) __has_include(x)`), names a
/// header only after expansion. Such a file is reported `unresolved` and no manifest is recorded
/// over it; the preprocessed key, which evaluates the probe, decides instead. So is a file that
/// hands the operator to another name (`#define HAS __has_include`), whose later `HAS("x.h")`
/// this scan would not recognise, and a file holding a NUL, which is how UTF-16 spells every
/// name and which `cl` reads where this scan cannot.
///
/// What a compiler removes before it reads a directive is removed here too: a backslash-newline,
/// wherever it falls, and a comment between the operator and its parenthesis.
///
/// ## A candidate that goes through a symbolic link (#1792)
///
/// A candidate is present when a compiler could OPEN it, which its name in a listing does not say:
/// a link to nothing has a name, and its target can be created without any listing changing. So a
/// link is followed, and what it leads to -- a file, a directory, which no `#include` opens, or
/// nothing -- is the answer.
///
/// A `..` is resolved the way the layout's filesystem does. POSIX follows a link BEFORE climbing,
/// so `alias/../opt.hpp` lies beside the directory `alias` points at, and does not exist at all
/// when `alias` does not. Win32 collapses `..` by spelling before any link is read. A climb that
/// crossed no link keeps the build's own spelling, or a build under a symlinked prefix would name
/// its candidates outside its own roots.
///
/// It does not reach a probe written in a compiler's own headers, which are not recorded and so
/// not scanned -- nor a wrapper DEFINED there and used in a recorded file.

/// What a compiler finds at a path. Private to this process: neither stored nor sent.
enum class EntryKind : std::uint8_t
{
    Absent,     ///< Nothing it can open, a link to nothing included.
    File,       ///< Something an `#include` can open.
    Directory,  ///< A directory, which an `#include` passes over.
    Unfollowed, ///< The listing alone does not say, as for a link: ask `IDirectoryListing::KindOf`.
};

/// One entry of a directory, as its listing gives it.
struct DirectoryEntry
{
    std::string name; ///< The entry's name, not its path.
    EntryKind kind;   ///< What it is, or `Unfollowed`. Never `Absent`.
};

/// The filesystem questions the census asks. Injected so it is testable without a disk.
class IDirectoryListing
{
  public:
    virtual ~IDirectoryListing() = default;

    /// @param directory An absolute directory path.
    /// @return Its entries, or nothing when it does not exist or cannot be read. No link is
    ///         followed: a directory may hold thousands, and the census asks about a few.
    [[nodiscard]] virtual std::optional<std::vector<DirectoryEntry>> Entries(std::string const& directory) const = 0;

    /// @param path An absolute path.
    /// @return What it leads to with every link followed. Never `Unfollowed`.
    [[nodiscard]] virtual EntryKind KindOf(std::string const& path) const = 0;

    /// @param directory An absolute directory path.
    /// @return The same directory's path with no link in it, or nothing when it is not a directory.
    [[nodiscard]] virtual std::optional<std::string> ResolvedDirectory(std::string const& directory) const = 0;

  protected:
    IDirectoryListing() = default;
    IDirectoryListing(IDirectoryListing const&) = default;
    IDirectoryListing& operator=(IDirectoryListing const&) = default;
    IDirectoryListing(IDirectoryListing&&) = default;
    IDirectoryListing& operator=(IDirectoryListing&&) = default;
};

/// The production listing, over `std::filesystem`.
/// @return A listing of this machine's disk.
[[nodiscard]] std::unique_ptr<IDirectoryListing> MakeDiskDirectoryListing();

/// The directories a compile searches for headers, from its command line and its environment:
/// resolved against @p workingDirectory, in the layout's spelling, deduplicated. The includer
/// directories are not here -- they depend on the headers, and the census adds them.
/// On a POSIX layout a spelling that climbs (`-Ialias/../inc`) is the directory the filesystem
/// resolves it to, for the reason `ShadowCensus` resolves a probe that way (#1792).
/// @param args             The compile arguments, without the compiler.
/// @param family           The driver's family, deciding which spellings are include flags.
/// @param workingDirectory The compile's working directory.
/// @param layout           This build's roots.
/// @param includeSearch    `NAME=value` include-search variables (`CompilerEnvironment`).
/// @param listing          The filesystem.
/// @return The search directories.
[[nodiscard]] std::vector<std::string> HeaderSearchDirectories(std::span<std::string const> args,
                                                               DriverFamily family,
                                                               std::string_view workingDirectory,
                                                               PathCanon::Layout const& layout,
                                                               std::span<std::string const> includeSearch,
                                                               IDirectoryListing const& listing);

/// What one file's text asks `__has_include` about.
struct IncludeProbes
{
    /// The literal operands, without their delimiters, `/`-separated, in the order met.
    std::vector<std::string> tails;

    /// Whether some `__has_include(` here has an operand the text does not spell as a header
    /// name: a macro, a wrapper's parameter, an absolute path or an unterminated one. Also set
    /// when the operator is another macro's replacement list, and when the text holds a NUL.
    /// What it probes cannot be listed, so a manifest over this file would validate across the
    /// probe.
    bool unresolved = false;
};

/// The headers a file's text probes with `__has_include` or `__has_include_next` (#1755).
///
/// A text scan, deliberately: nothing is expanded and no directive is evaluated. `defined
/// __has_include`, `defined(__has_include)` and `#ifdef __has_include` carry no operand and are
/// neither a tail nor unresolved.
/// @param contents The file's contents.
/// @return The operands, and whether any could not be read as a header name.
[[nodiscard]] IncludeProbes ScanIncludeProbes(std::string_view contents);

/// Every candidate shadow of @p headers that exists, in the form a manifest records it: a root
/// token where the candidate has one, else its absolute path. Sorted, deduplicated, and never
/// naming one of @p headers itself.
/// @param headers            The resolved paths a manifest records, the translation unit included.
/// @param probedTails        What those files ask `__has_include` about (`ScanIncludeProbes`), as
///                           the manifest records it. Required: a caller with no probes says so.
/// @param searchDirectories  `HeaderSearchDirectories`' answer.
/// @param layout             This build's roots.
/// @param listing            The filesystem.
/// @return The census.
[[nodiscard]] std::vector<std::string> ShadowCensus(std::span<std::string const> headers,
                                                    std::span<std::string const> probedTails,
                                                    std::span<std::string const> searchDirectories,
                                                    PathCanon::Layout const& layout,
                                                    IDirectoryListing const& listing);

/// The resolved paths a recorded manifest names, localized to this machine: what a census is
/// taken over when the manifest is VALIDATED, as `BuildManifest`'s inputs were when it was recorded.
/// @param manifest The manifest.
/// @param layout   This machine's roots.
/// @return One path per entry, in entry order.
[[nodiscard]] std::vector<std::string> LocalizedEntries(DirectManifest const& manifest, PathCanon::Layout const& layout);

} // namespace Pace::Cc
