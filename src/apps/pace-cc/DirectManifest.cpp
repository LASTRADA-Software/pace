// SPDX-License-Identifier: Apache-2.0
#include "DirectManifest.hpp"
#include "KeyDigest.hpp"

#include <Pace/Core/ByteAppender.hpp>
#include <Pace/Core/ByteCursor.hpp>
#include <Pace/Core/WireFields.hpp>
#include <Pace/Platform/NarrowText.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Pace::Cc
{
namespace
{

    /// Manifest wire version. Bumped whenever the encoding changes shape, so an
    /// older launcher rejects a newer manifest instead of misreading it.
    ///
    /// 2 appends the shadow census (#1754): a count, then one field per candidate.
    /// 3 appends the probed includes (#1755) in the same shape.
    constexpr std::uint8_t ManifestVersion = 3;

    /// The fewest wire bytes one census entry can occupy: its length prefix, empty.
    constexpr std::size_t MinCensusBytes = WireFields::FieldPrefixSize;

    /// The fewest wire bytes one encoded entry can occupy: the two length prefixes of
    /// its canonical path and content hash, both empty. Read off `EncodeManifest`'s
    /// loop, and pinned against it by a test that encodes one empty entry and measures
    /// the difference -- so a field added to that loop fails a test rather than quietly
    /// weakening the guard this feeds.
    ///
    /// Spelled with `FieldPrefixSize` rather than a literal 4, which would restate the
    /// framing contract beside the one place it is defined.
    constexpr std::size_t MinEntryBytes = 2 * WireFields::FieldPrefixSize;

    /// Path prefixes whose headers are treated as immutable toolchain content.
    /// Matched case-insensitively: Windows paths reach us in whatever case the
    /// compiler emitted, which is not stable across include-directory spellings.
    constexpr std::array<std::string_view, 4> ToolchainMarkers {
        R"(\windows kits\)",
        R"(\microsoft visual studio\)",
        R"(\vcpkg_installed\)",
        R"(\vcpkg\installed\)",
    };

    /// The markers of a library tree, which the manifest RECORDS even though
    /// `ToolchainMarkers` classifies it as toolchain content for the key (#1694, #1718).
    ///
    /// Asked before `CompilerInstallMarkers`, so a vcpkg tree inside a Visual Studio install
    /// (classic mode under `...\VC\vcpkg\installed\`) is still a library.
    constexpr std::array<std::string_view, 2> LibraryMarkers {
        R"(\vcpkg_installed\)",
        R"(\vcpkg\installed\)",
    };

    /// The markers of a COMPILER's own install: the headers the toolchain stamp -- the
    /// driver's banner and target -- really does cover, because they ship with the binary it
    /// names. Everything else outside the roots is a library a package manager can change
    /// beneath an unchanged compiler, and a manifest that dropped it validated across the
    /// upgrade (#1718: a vcpkg port gained a virtual, and five objects were served without it).
    ///
    /// Erring NARROW is the safe direction: a header missing from this list is hashed on every
    /// direct hit, which costs time; a library wrongly on it is a stale object.
    /// - `\microsoft visual studio\`: the MSVC toolset and its STL, versioned by `cl`'s banner.
    /// - `\windows kits\`: the Windows SDK. WHICH SDK is `INCLUDE`, which the manifest key
    ///   folds (`CompilerEnvironment`), and its version is part of every path below it.
    /// - `\lib\clang\`, `\lib\gcc\`: a clang or gcc driver's resource directory
    ///   (`<prefix>/lib/clang/<ver>/include`, `<prefix>/lib/gcc/<triple>/<ver>/include`).
    /// - `\xcode.app\`, `\commandlinetools\`: Apple's toolchain and the SDKs it ships.
    ///
    /// Deliberately NOT here: `/usr/include` (glibc and every `-dev` package) and
    /// `/usr/include/c++/v1` (libc++, which installs apart from the clang that uses it).
    constexpr std::array<std::string_view, 6> CompilerInstallMarkers {
        R"(\microsoft visual studio\)", R"(\windows kits\)", R"(\lib\clang\)", R"(\lib\gcc\)", R"(\xcode.app\)",
        R"(\commandlinetools\)",
    };

    /// Fold a path to a comparable form: lowercased, with every separator unified.
    ///
    /// The two sides of a prefix test arrive in different spellings — CMake exports
    /// `PACE_SOURCE_DIR` as `D:/Project` (forward slashes) while `cl` emits
    /// includes as `D:\Project\...` (backslashes). Comparing them raw makes every
    /// project header look like it lies outside the root, which silently classifies
    /// the whole manifest as toolchain content and yields an empty manifest.
    [[nodiscard]] std::string ToComparable(std::string_view text)
    {
        std::string out { text };
        // PathCanon's fold, not std::tolower: case-folding decides whether a
        // header lies under a root, and a locale-dependent fold lets two machines
        // classify byte-identical content differently. See PathCanon::AsciiLower.
        std::ranges::transform(out, out.begin(), [](char c) {
            auto const lowered = PathCanon::AsciiLower(c);
            return lowered == '/' ? '\\' : lowered;
        });
        return out;
    }

    /// What a resolved dependency path is to a manifest.
    ///
    /// A three-way answer rather than a bool's two, because "outside
    /// both roots" and "not anchored anywhere" are different facts with opposite
    /// consequences: the first is toolchain content the stamp already covers, the
    /// second is a path this build could not place at all, and conflating them is
    /// what silently dropped every relative path from a manifest.
    enum class PathRole : std::uint8_t
    {
        Project,      ///< Under a root: canonicalizes to a token and is hashed.
        Toolchain,    ///< Covered collectively by the toolchain stamp; dropped.
        NearMissRoot, ///< Under no root and a character-wise prefix of one: covered by
                      ///< NOTHING, so refused rather than dropped -- see the loop below.
        Unanchored,   ///< Neither absolute nor resolvable: has no portable form.
    };

    /// Classify a path that ResolveAgainst has already resolved.
    ///
    /// The anchor is decided FIRST, and that order is load-bearing:
    /// ClassifyAgainstRoots calls every path outside both roots toolchain, and a
    /// relative path lies under no root, so asking it first answers "toolchain" for
    /// every unanchored path and drops it silently. Cc::IsCheckable and
    /// Cc::PortableForm are the two other callers of that classifier and both
    /// already order it this way.
    ///
    /// Switches without a `default:`, as those two do, so a fourth Anchor state is
    /// a compile error here rather than a silent fall-through.
    ///
    /// @param resolved A path as ResolveAgainst returned it.
    /// @param layout   This build's roots.
    /// @return What the manifest should do with it.
    [[nodiscard]] PathRole ClassifyResolved(std::string_view resolved, PathCanon::Layout const& layout)
    {
        if (resolved.empty())
            return PathRole::Unanchored;

        switch (PathCanon::AnchorForLayout(resolved, layout))
        {
            case PathCanon::Anchor::WorkingDirectory:
                // Still relative after ResolveAgainst, so the working directory could
                // not place it and the file it names is unknown.
                return PathRole::Unanchored;
            case PathCanon::Anchor::DriveRelative:
            case PathCanon::Anchor::Absolute:
                // Both fall through to the root tests, siding with the KEY FILTER
                // rather than with the replay guard, which skips a drive-relative
                // path outright. The two differ by what each needs and by what being
                // wrong costs: the guard needs a path to STAT and answers "present"
                // when it cannot, so probing `C:foo` against the wrong anchor would
                // discard every hit carrying it. A manifest entry is OPENED rather
                // than probed, and an unreadable one is a refusal on the recording
                // side (HashFileContents yields nothing -> Unreadable) and a
                // non-validation on the reading side -- safe both ways. So the
                // stronger question is worth asking: under a drive-relative root
                // (`C:src\proj`) such a path canonicalizes to a token that is
                // portable precisely because the consumer substitutes its own root,
                // and dropping it on the anchor alone would silently un-cover a
                // project header, which is the defect this classification exists to
                // close. What must never happen is the branch above -- resolving
                // `C:foo` against the compile's working directory, which is not the
                // directory it is anchored to (issue #65).
                break;
        }
        // One classification, read three ways -- rather than a bool test here
        // and a near-miss test again at whichever arm happens to want it, which is how
        // a marker match came to be overruled by a root test run afterwards.
        switch (ClassifyAgainstRoots(resolved, layout))
        {
            case PathClass::Project:
                return PathRole::Project;
            case PathClass::NearMissRoot:
                return PathRole::NearMissRoot;
            case PathClass::Toolchain:
                break;
        }
        return PathRole::Toolchain;
    }

    /// Whether `marker` occurs in the comparable form of a path.
    /// @param comparable A path folded by `ToComparable`.
    /// @param markers    Markers in the same fold.
    /// @return True when any marker occurs.
    [[nodiscard]] bool CarriesAnyMarker(std::string_view comparable, std::span<std::string_view const> markers)
    {
        return std::ranges::any_of(markers, [comparable](std::string_view marker) { return comparable.contains(marker); });
    }

    /// Whether the toolchain stamp covers a path `ClassifyResolved` called toolchain content, or
    /// the manifest has to record it itself (#1694, #1718). See `CompilerInstallMarkers`.
    /// @param resolved A path `ClassifyResolved` answered `PathRole::Toolchain` for.
    /// @return True only for a compiler's own install, and never for a library tree inside one.
    [[nodiscard]] bool CoveredByStamp(std::string_view resolved)
    {
        auto const comparable = ToComparable(resolved);
        return !CarriesAnyMarker(comparable, LibraryMarkers) && CarriesAnyMarker(comparable, CompilerInstallMarkers);
    }

    /// The spelling a manifest records a LIBRARY header under: its root token where it has one
    /// (a vcpkg tree inside the build tree stays portable), else its absolute path.
    ///
    /// An absolute entry ties the manifest to machines with the same file at the same place, and
    /// that is the right answer rather than a cost: on any other machine it fails validation,
    /// which is a manifest miss and the ordinary preprocessed key -- never a wrong object.
    /// @param resolved A path `ClassifyResolved` answered `PathRole::Toolchain` for.
    /// @param layout   This build's roots.
    /// @return The entry's path, or nothing for a path anchored to no place this machine can
    ///         name again (drive-relative), which the caller refuses.
    [[nodiscard]] std::optional<std::string> LibraryEntryPath(std::string const& resolved, PathCanon::Layout const& layout)
    {
        if (auto token = PathCanon::CanonicalToken(resolved, layout))
            return token;
        if (PathCanon::AnchorForLayout(resolved, layout) == PathCanon::Anchor::Absolute)
            return resolved;
        return std::nullopt;
    }

} // namespace

bool CoveredByToolchainStamp(std::string_view path)
{
    return CoveredByStamp(path);
}

std::string EncodeManifest(DirectManifest const& manifest)
{
    std::string text;
    ByteAppender out { text };
    out.AppendByte(static_cast<std::byte>(ManifestVersion));
    out.AppendField(manifest.toolchainStamp);
    out.AppendField(manifest.objectKey);
    out.AppendCount(manifest.entries.size());
    for (auto const& entry: manifest.entries)
    {
        out.AppendField(entry.canonicalPath);
        out.AppendField(entry.contentHash);
    }
    out.AppendCount(manifest.shadowCensus.size());
    for (auto const& candidate: manifest.shadowCensus)
        out.AppendField(candidate);
    out.AppendCount(manifest.probedIncludes.size());
    for (auto const& probed: manifest.probedIncludes)
        out.AppendField(probed);
    return text;
}

std::expected<DirectManifest, DirectError> DecodeManifest(std::string_view bytes)
{
    ByteCursor cursor { std::as_bytes(std::span { bytes }) };

    std::uint8_t version = 0;
    if (!cursor.ReadU8(version))
        return std::unexpected(DirectError::Malformed);
    if (version != ManifestVersion)
        return std::unexpected(DirectError::UnknownVersion);

    DirectManifest manifest;
    if (!cursor.ReadField(manifest.toolchainStamp) || !cursor.ReadField(manifest.objectKey))
        return std::unexpected(DirectError::Malformed);

    // `ReadCount` rather than `ReadU32` plus a separate check: the count is a claim
    // about bytes this blob must already carry (issue #267), the bytes come off the
    // network -- the launcher fetches this manifest from the cache server, so the
    // number is a peer's rather than its own -- and `ByteCursor` makes stating the
    // per-element bound the only way to obtain a count at all.
    std::uint32_t count = 0;
    if (!cursor.ReadCount(count, MinEntryBytes))
        return std::unexpected(DirectError::Malformed);

    // Reserved from what the BYTES IN HAND could hold, never from the peer's count
    // alone. A real entry costs ~75-110 wire bytes against 64 in memory, so this is a
    // no-op for honest manifests -- which run to hundreds of entries for one C++
    // translation unit, and are worth reserving for -- while a minimum-size hostile
    // blob is clamped to at most its own size rather than eight times it.
    manifest.entries.reserve(std::min<std::size_t>(count, cursor.CapacityFor(sizeof(DirectManifest::Entry))));
    for ([[maybe_unused]] auto const index: std::views::iota(std::uint32_t { 0 }, count))
    {
        DirectManifest::Entry entry;
        if (!cursor.ReadField(entry.canonicalPath) || !cursor.ReadField(entry.contentHash))
            return std::unexpected(DirectError::Malformed);
        manifest.entries.push_back(std::move(entry));
    }

    std::uint32_t censusCount = 0;
    if (!cursor.ReadCount(censusCount, MinCensusBytes))
        return std::unexpected(DirectError::Malformed);
    manifest.shadowCensus.reserve(std::min<std::size_t>(censusCount, cursor.CapacityFor(sizeof(std::string))));
    for ([[maybe_unused]] auto const index: std::views::iota(std::uint32_t { 0 }, censusCount))
    {
        std::string candidate;
        if (!cursor.ReadField(candidate))
            return std::unexpected(DirectError::Malformed);
        manifest.shadowCensus.push_back(std::move(candidate));
    }

    std::uint32_t probedCount = 0;
    if (!cursor.ReadCount(probedCount, MinCensusBytes))
        return std::unexpected(DirectError::Malformed);
    manifest.probedIncludes.reserve(std::min<std::size_t>(probedCount, cursor.CapacityFor(sizeof(std::string))));
    for ([[maybe_unused]] auto const index: std::views::iota(std::uint32_t { 0 }, probedCount))
    {
        std::string probed;
        if (!cursor.ReadField(probed))
            return std::unexpected(DirectError::Malformed);
        manifest.probedIncludes.push_back(std::move(probed));
    }

    // Trailing bytes mean the encoding is not what this version wrote; refuse it
    // rather than silently ignoring a field a newer writer appended.
    // `AtEnd` rather than a remaining-count comparison: a FAILED cursor also has zero
    // bytes remaining, so the subtraction spelling reports a malformed manifest as a
    // clean one.
    if (!cursor.AtEnd())
        return std::unexpected(DirectError::Malformed);

    return manifest;
}

PathClass ClassifyAgainstRoots(std::string_view absolutePath, PathCanon::Layout const& layout)
{
    auto const comparable = ToComparable(absolutePath);

    // A vcpkg tree nested under the build tree is toolchain content even though it
    // is canonicalizable, so the marker check comes first -- and it also settles the
    // near-miss question, which is why the two answers are produced together. A
    // marker match asked about its roots afterwards reports a vendored tree beside
    // the source root (`<root>-deps/vcpkg_installed/...`) as a root spelled almost
    // right, which is a healthy layout told to go and fix a correct root.
    for (auto const marker: ToolchainMarkers)
        if (comparable.contains(marker))
            return PathClass::Toolchain;

    // Anything under a root is project content; anything else has no canonical form,
    // so it cannot be listed per-file and must ride the stamp.
    //
    // `PathCanon::RelateToLayout` rather than a prefix test written here, and it is
    // the same rule `Canonicalize` applies. This used to be a bare
    // `comparable.starts_with(ToComparable(root))` with no segment-boundary check,
    // so under a source root `/home/dev/proj` the sibling `/home/dev/project-x/a.hpp`
    // was project content here and under no root to `Canonicalize` (issue #562).
    // It failed safe -- this test being the more permissive of the two, the extra
    // paths were hashed and revalidated rather than dropped -- but the key filter,
    // the manifest and the replay guard all judge by THIS function so that the
    // three cannot disagree, and they were all three inheriting a disagreement with
    // the canonicalizer that decides whether any of them can name the path at all.
    //
    // Native forms go in: `RelateToLayout` folds its own comparison form, whose
    // boundary byte is `/`. `comparable` above is folded the other way -- to
    // backslash, matching `ToolchainMarkers` -- and is for the marker scan only.
    switch (PathCanon::RelateToLayout(absolutePath, layout))
    {
        case PathCanon::RootRelation::Under:
            return PathClass::Project;
        case PathCanon::RootRelation::NearMiss:
            return PathClass::NearMissRoot;
        case PathCanon::RootRelation::Outside:
            break;
    }
    return PathClass::Toolchain;
}

std::string HashFileContents(std::string_view absolutePath)
{
    std::string const path { absolutePath };
    // std::ifstream rather than std::fopen: the stream owns the handle, so every
    // early return closes it without a hand-written fclose on each path.
    std::ifstream file { path, std::ios::binary };
    if (!file)
        return {};

    MurmurHash3 digest;
    std::array<std::byte, 64 * 1024> buffer {};
    while (file)
    {
        file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        auto const read = static_cast<std::size_t>(file.gcount());
        if (read == 0)
            break;
        digest.Update(std::span<std::byte const> { buffer.data(), read });
    }
    if (file.bad())
        return {};

    // A 128-bit digest, and the byte count no longer has to be carried beside it.
    //
    // This used to be one CRC32C paired with the exact length, on the reasoning
    // that the pairing made "an accidental same-length collision the only way to
    // mistake two headers for each other". True, and still only 32 bits against
    // exactly that case -- which is the one that matters, because a header edit
    // that preserves length is ordinary. This value is what a direct hit
    // revalidates against, so a collision here does not miss: it decides an
    // edited header is unchanged and serves the stale object under a zero exit
    // code. Same defect as issue #63 on the key itself, and fixed with the same
    // digest, which mixes the length in during finalisation anyway.
    //
    // Deliberately distinct from the empty string returned above for a file that
    // could not be read: ValidateManifest compares this value for equality, and
    // an unreadable header must not compare equal to anything, including another
    // unreadable one.
    return digest.ToHex();
}

std::string HashContents(std::span<std::byte const> bytes)
{
    MurmurHash3 digest;
    digest.Update(bytes);
    return digest.ToHex();
}

std::string NormalizePath(std::string_view rawPath)
{
    // Total, and that is a contract rather than defensiveness. `std::filesystem::
    // path`'s narrow constructor THROWS on a host that decodes narrow bytes as
    // UTF-8 when the bytes are not -- `MultiByteToWideChar(CP_UTF8,
    // MB_ERR_INVALID_CHARS, ...)` refuses them -- and this function is on the path
    // of every dependency a compiler reported. A launcher's one promise is that it
    // never fails a build the compiler would have completed, so an unreadable
    // spelling has to come back as itself rather than as std::terminate.
    //
    // It is not where that case is DECIDED: `RootReconciler::Path` reads a tool's
    // path as text before anything else touches it and counts what it could not,
    // and main.cpp declines to cache the compile. This is the guard that keeps the
    // road to that decline from ending in a crash -- including for a path that
    // reached here from a manifest an older launcher stored.
    auto const path = PathFromNarrowText(rawPath);
    if (!path.has_value())
        return std::string { rawPath };
    return path->lexically_normal().make_preferred().string();
}

std::string NormalizeForLayout(std::string_view rawPath, PathCanon::Layout const& layout)
{
    auto path = NormalizePath(rawPath);
    // make_preferred() above answered with the HOST's separator; every test that
    // follows is the LAYOUT's. See the header for the failure this closes.
    if (!PathCanon::IsWindowsLayout(layout))
        std::ranges::replace(path, '\\', '/');
    return path;
}

std::optional<std::string_view> IncludeNotePath(std::string_view line) noexcept
{
    if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);

    // Recognition is PathCanon's, shared with the grammar and the marker rewrite --
    // not a fourth spelling of it. See `PathCanon::IncludeNoteMarkerEnd`.
    auto const markerEnd = PathCanon::IncludeNoteMarkerEnd(line, IncludeNoteMarker);
    if (markerEnd == std::string_view::npos)
        return std::nullopt;

    auto path = line.substr(markerEnd);
    while (!path.empty() && (path.front() == ' ' || path.front() == '\t'))
        path.remove_prefix(1);
    while (!path.empty() && (path.back() == ' ' || path.back() == '\t'))
        path.remove_suffix(1);
    return path;
}

std::vector<std::string> ParseIncludePaths(std::string_view showIncludesText)
{
    // Recognition lives in IncludeNotePath, not here: SplitIncludeNotes removes
    // exactly the lines this collects, and a rule spelled twice is a rule the two
    // can drift apart on — which for the splitter means a note hashed as source.
    std::vector<std::string> paths;
    std::size_t offset = 0;
    while (offset < showIncludesText.size())
    {
        auto lineEnd = showIncludesText.find('\n', offset);
        if (lineEnd == std::string_view::npos)
            lineEnd = showIncludesText.size();
        auto const line = showIncludesText.substr(offset, lineEnd - offset);
        offset = lineEnd + 1;

        if (auto const path = IncludeNotePath(line); path.has_value() && !path->empty())
            paths.emplace_back(*path);
    }
    return paths;
}

namespace
{
    /// What separates a `/showIncludes` note's prefix from the path it names.
    ///
    /// Two spellings, because the separator is part of the TRANSLATION. MSVC's CJK
    /// catalogues use the full-width colon `U+FF1A`, so a reader searching only for
    /// the ASCII `": "` answers "no note here" for exactly the locales this file
    /// exists to report on -- and prints the sentence issue #692 exists to stop
    /// printing. A synthesised fixture cannot be relied on to find that: whoever
    /// types a Japanese line by hand is as likely to reach for an ASCII colon as
    /// not, which is what happened here, so the second spelling is reasoned about
    /// rather than waited for and pinned by a fixture that uses it deliberately.
    constexpr std::array<std::string_view, 2> IncludeNoteSeparators { ": ", "\xEF\xBC\x9A" };

    /// Whether `text` begins where an absolute path begins.
    ///
    /// Three anchors, because a note names a file on whichever host printed it: a
    /// Windows drive (`C:\`, and `C:/` since a driver may print either separator),
    /// a UNC share (`\\`), and a POSIX root (`/`). Deliberately NOT a general path
    /// test -- what this has to separate is "the line ends by naming a file" from
    /// "the line ends by saying something", and every locale's ordinary diagnostic
    /// ends with prose.
    /// @param text The tail of a line, already trimmed of leading blanks.
    /// @return True when it starts with an absolute-path anchor.
    [[nodiscard]] bool StartsAbsolutePath(std::string_view text) noexcept
    {
        if (text.starts_with('/') || text.starts_with(R"(\\)"))
            return true;
        // A drive letter, its colon, and a separator. `size() > 2` rather than a
        // three-character substring compare: the separator may be either.
        // An ASCII letter test spelled out rather than `std::isalpha`, whose answer
        // for a byte >= 0x80 depends on the global locale -- which is the family of
        // defect this predicate exists to report on.
        auto const letter = [](char c) {
            auto const lower = static_cast<char>(c | 0x20);
            return lower >= 'a' && lower <= 'z';
        };
        return text.size() > 2 && letter(text.front()) && text[1] == ':' && (text[2] == '\\' || text[2] == '/');
    }
} // namespace

bool CarriesUnreadableIncludeNotes(std::string_view showIncludesText) noexcept
{
    std::size_t offset = 0;
    while (offset < showIncludesText.size())
    {
        auto lineEnd = showIncludesText.find('\n', offset);
        if (lineEnd == std::string_view::npos)
            lineEnd = showIncludesText.size();
        auto line = showIncludesText.substr(offset, lineEnd - offset);
        offset = lineEnd + 1;

        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);

        // A line the marker DID match is not evidence of anything wrong, and asking
        // `IncludeNotePath` rather than re-testing the marker keeps this from
        // becoming a second spelling of the recognition rule.
        if (IncludeNotePath(line).has_value())
            continue;

        // The LAST separator, not the first. A note's own prefix contains one in
        // several languages -- German's `Hinweis: Einlesen der Datei:` has two --
        // and a path on Windows contains a colon of its own, so the first is wrong
        // in one direction and a bare colon search is wrong in the other.
        //
        // Both spellings are tried; see `IncludeNoteSeparators` for why there are two.
        std::size_t separator = std::string_view::npos;
        std::size_t width = 0;
        for (auto const candidate: IncludeNoteSeparators)
            if (auto const at = line.rfind(candidate);
                at != std::string_view::npos && (separator == std::string_view::npos || at > separator))
            {
                separator = at;
                width = candidate.size();
            }
        if (separator == std::string_view::npos)
            continue;

        auto tail = line.substr(separator + width);
        while (!tail.empty() && (tail.front() == ' ' || tail.front() == '\t'))
            tail.remove_prefix(1);
        if (StartsAbsolutePath(tail))
            return true;
    }
    return false;
}

namespace
{
    /// Which half of a depfile rule a walk collects.
    enum class RuleSide : std::uint8_t
    {
        Targets,      ///< Before the unescaped `:` — outputs the build system named.
        Dependencies, ///< After it — the files the compiler reported.
    };

    /// Walk a GNU depfile and collect one side of every rule.
    ///
    /// One walker for both sides, because the splice, the rule-separator rule and
    /// the escaping rule are the same question asked twice; a second copy is a
    /// copy that can come to disagree about a drive letter or a `\ ` escape.
    /// @param depFileText The depfile contents.
    /// @param side        Which half to collect.
    /// @return Every path token on that side, in emission order, duplicates kept.
    [[nodiscard]] std::vector<std::string> ParseDepFile(std::string_view depFileText, RuleSide side)
    {
        std::vector<std::string> paths;

        // Splice out line continuations first, so a dependency list wrapped across
        // several lines reads as one rule. Real depfiles wrap aggressively — gcc
        // breaks at ~76 columns — so a parser that ignored this would see only the
        // first handful of headers.
        //
        // The three walks below are `while`s, each with ONE step at its foot and its arms
        // `else`s of each other rather than `continue`s: a continuation or an escape consumes
        // what follows it with an advance of its own, so a counting `for` head would advertise
        // a step these walks do not take -- and in a range-for that advance would move a COPY,
        // which here mis-splits a dependency path on `\ ` and is a wrong cache key.
        std::string spliced;
        spliced.reserve(depFileText.size());
        auto at = std::size_t { 0 };
        while (at < depFileText.size())
        {
            if (depFileText[at] == '\\' && at + 1 < depFileText.size() && depFileText[at + 1] == '\n')
            {
                spliced.push_back(' ');
                ++at; // the newline, consumed
            }
            else if (depFileText[at] == '\\' && at + 2 < depFileText.size() && depFileText[at + 1] == '\r'
                     && depFileText[at + 2] == '\n')
            {
                spliced.push_back(' ');
                at += 2; // the CRLF, consumed
            }
            else
                spliced.push_back(depFileText[at]);
            ++at;
        }

        // Walk each rule: everything before the unescaped ':' is a target (an output,
        // not a dependency); everything after it is a dependency list.
        for (auto const& rule: std::views::split(std::string_view { spliced }, '\n'))
        {
            std::string_view line { rule.begin(), rule.end() };
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);

            // Find the rule separator, skipping ':' that is escaped or part of a
            // Windows drive letter ("C:\..." must not read as a target boundary).
            std::size_t colon = std::string_view::npos;
            auto scan = std::size_t { 0 };
            while (scan < line.size())
            {
                if (line[scan] == '\\')
                    ++scan; // skip the escaped character
                else if (line[scan] == ':')
                {
                    // The letter rule is PathCanon's, so all four drive tests share one
                    // definition; what follows the colon is deliberately not asked, because
                    // the question here is where a rule ends and a drive-relative "C:foo"
                    // is still one token.
                    bool const driveLetter = scan == 1 && PathCanon::IsDriveLetter(line[0]);
                    if (!driveLetter)
                    {
                        colon = scan;
                        break;
                    }
                }
                ++scan;
            }
            if (colon == std::string_view::npos)
                continue; // not a rule line (blank, or a stray continuation remnant)

            auto const deps = line.substr(colon + 1);

            // A phony rule (`header:` with nothing after the colon, which `-MP`
            // emits per header) names a path the COMPILER reported, not one the
            // build system did, so it is not a target for this purpose — the very
            // distinction a caller asking for targets is asking about.
            if (side == RuleSide::Targets && deps.find_first_not_of(" \t") == std::string_view::npos)
                continue;

            auto const span = side == RuleSide::Targets ? line.substr(0, colon) : deps;

            // Split the dependency list on unescaped whitespace. `\ ` is a literal
            // space inside a path, which is ordinary on Windows and in any checkout
            // under a directory with a space in its name.
            std::string current;
            auto const flush = [&paths, &current]() {
                if (!current.empty())
                    paths.push_back(current);
                current.clear();
            };
            auto pos = std::size_t { 0 };
            while (pos < span.size())
            {
                char const c = span[pos];
                if (c == '\\' && pos + 1 < span.size()
                    && (span[pos + 1] == ' ' || span[pos + 1] == '\\' || span[pos + 1] == ':'))
                {
                    current.push_back(span[pos + 1]);
                    ++pos; // the escaped character, consumed
                }
                else if (c == ' ' || c == '\t')
                    flush();
                else
                    current.push_back(c);
                ++pos;
            }
            flush();
        }

        return paths;
    }
} // namespace

std::vector<std::string> ParseDepFilePaths(std::string_view depFileText)
{
    return ParseDepFile(depFileText, RuleSide::Dependencies);
}

std::vector<std::string> ParseDepFileTargets(std::string_view depFileText)
{
    return ParseDepFile(depFileText, RuleSide::Targets);
}

std::string ResolveAgainst(std::string_view rawPath, std::string_view workingDirectory, PathCanon::Layout const& layout)
{
    // Normalized before anything is decided, for the reason NormalizePath states:
    // a driver echoes a path as resolved, so `..` segments and mixed separators
    // arrive verbatim and unnormalized spellings become distinct entries. Through
    // NormalizeForLayout, so the anchor test below reads the layout's separators
    // rather than this host's.
    auto normalized = NormalizeForLayout(rawPath, layout);
    if (normalized.empty() || workingDirectory.empty())
        return normalized;

    switch (PathCanon::AnchorForLayout(normalized, layout))
    {
        case PathCanon::Anchor::Absolute:
            return normalized;
        case PathCanon::Anchor::DriveRelative:
            // Returned unresolved, deliberately: `C:foo` is anchored to drive C's
            // own current directory, so gluing the compile's working directory in
            // front of it is not a resolution but a different wrong answer
            // (issue #65). ClassifyResolved then puts it to the root tests, exactly
            // as the key filter does.
            return normalized;
        case PathCanon::Anchor::WorkingDirectory:
            break;
    }

    // Joined and normalized again: the join is what collapses a leading `..`
    // against the working directory's last component.
    //
    // Both sides through `PathFromNarrowText`, because `NormalizePath` above is
    // TOTAL: a spelling this host cannot read comes back verbatim, and building a
    // `path` from it here would only move the throw two lines down. Unanchored is
    // the honest answer for such a path -- `ClassifyResolved` reads an empty result
    // as exactly that -- and it is what the caller already handles.
    auto const base = PathFromNarrowText(workingDirectory);
    auto const tail = PathFromNarrowText(normalized);
    if (!base.has_value() || !tail.has_value())
        return {};

    return NormalizeForLayout((*base / *tail).string(), layout);
}

std::string AnchorWorkingDirectory(std::string_view directory, PathCanon::Layout const& layout)
{
    auto normalized = NormalizeForLayout(directory, layout);

    // Same reason as ResolveAgainst's: `NormalizePath` is total, so `normalized`
    // may still be a spelling this host cannot read, and `weakly_canonical`'s
    // error_code overload does not help -- the throw is in the `path` constructor
    // it is handed. Answering with the normalized form is what an unresolvable
    // directory already gets.
    auto const directoryPath = PathFromNarrowText(normalized);
    if (!directoryPath.has_value())
        return normalized;

    std::error_code ec;
    auto const canonicalDirectory = std::filesystem::weakly_canonical(*directoryPath, ec);
    if (ec)
        return normalized;

    // Longest root first, matching CanonicalizeOne's rule: a build tree nested
    // inside the source root must anchor to the build tree, or the tail spliced
    // back below would be relative to the wrong one.
    std::array<std::string const*, 3> roots { &layout.buildTree, &layout.dependencyRoot, &layout.sourceRoot };
    std::ranges::stable_sort(roots, std::ranges::greater {}, [](std::string const* root) { return root->size(); });

    for (auto const* root: roots)
    {
        if (root->empty())
            continue;
        auto const rootPath = PathFromNarrowText(*root);
        if (!rootPath.has_value())
            continue;
        auto const canonicalRoot = std::filesystem::weakly_canonical(*rootPath, ec);
        if (ec)
            continue;

        // lexically_relative, not a string prefix: both sides are now filesystem
        // identities, and this is what says "inside" without another spelling test.
        auto const tail = canonicalDirectory.lexically_relative(canonicalRoot);
        if (tail.empty() || *tail.begin() == "..")
            continue;
        // The ROOT's spelling with the tail appended, never the canonical form: the
        // point is to speak the layout's language, not the filesystem's.
        return NormalizeForLayout((std::filesystem::path { *root } / tail).string(), layout);
    }
    return normalized;
}

std::string DescribeManifestFailure(ManifestFailure const& failure)
{
    // Indexed rather than searched: the table is one row per enumerator in
    // enumerator order, and the `RowsInEnumeratorOrder` static_assert beside
    // FaultTable is what makes that a fact rather than a hope.
    //
    // `Last` is the one value that indexes past the end, being the table's length
    // rather than a fault, so it is answered rather than dereferenced. Nothing
    // constructs a failure carrying it -- which is exactly why the read would go
    // unnoticed if it ever did.
    auto const index = static_cast<std::size_t>(failure.fault);
    auto const label = index < FaultTable.size() ? FaultTable[index].label : std::string_view { "unknown" };
    return std::format("{}: {}", label, failure.path);
}

std::expected<std::string, ManifestFailure> CanonicalSourceToken(std::string_view sourcePath,
                                                                 PathCanon::Layout const& layout,
                                                                 std::string_view workingDirectory)
{
    auto resolved = ResolveAgainst(sourcePath, workingDirectory, layout);
    switch (ClassifyResolved(resolved, layout))
    {
        case PathRole::Unanchored:
            return std::unexpected(ManifestFailure { .fault = ManifestFault::Unanchored, .path = std::move(resolved) });
        case PathRole::Toolchain: {
            // Two different facts arrive here, and reporting them as one would be
            // the misdirection this whole vocabulary exists to remove.
            // `ClassifyAgainstRoots` tests its markers BEFORE any root -- deliberately,
            // so a vendored tree nested under the build tree stays toolchain content
            // -- so this branch is reached both by a path under neither root and by
            // a rooted path that merely looks vendored, which `vcpkg_installed/`
            // inside the build tree is. Calling the second "under no root" sends an
            // operator to fix roots that are already correct.
            //
            // The root question is therefore asked again in this one branch, which
            // is the same correction `PathDisposition::DriveRelative` makes and for
            // the same reason. Canonicalizing IS that question: a token comes out
            // only for a path under a root.
            //
            // The third fact -- a root spelled almost right -- does NOT arrive here:
            // `ClassifyAgainstRoots` separates it, precisely so that a marker match
            // is never re-examined against the roots afterwards and reported as a
            // misspelling. It has its own arm below.
            auto const rooted = PathCanon::CanonicalToken(resolved, layout).has_value();
            return std::unexpected(ManifestFailure {
                .fault = rooted ? ManifestFault::ToolchainLike : ManifestFault::OutsideRoots, .path = std::move(resolved) });
        }
        case PathRole::NearMissRoot:
            // A root spelled almost right, and the remedy is to edit the root rather
            // than to go looking for a file that is exactly where it was put. It used
            // to arrive at the bottom of this function, by falling out of the gap
            // between a character-wise root test in the classifier and a segment-wise
            // one in `Canonicalize`; that gap was itself the defect (issue #562), so
            // the state is asked for rather than inherited from an inconsistency.
            return std::unexpected(ManifestFailure { .fault = ManifestFault::Uncanonical, .path = std::move(resolved) });
        case PathRole::Project:
            break;
    }

    auto token = PathCanon::CanonicalToken(resolved, layout);
    // Answered rather than asserted. `PathRole::Project` means the classifier placed
    // the path under a root, and since issue #562 that is the same
    // `PathCanon::RelateToLayout` the canonicalizer's rule agrees with, so a token
    // comes out -- but the alternative to answering here is a dereference, and the
    // near miss this used to report has its own arm above.
    if (!token.has_value())
        return std::unexpected(ManifestFailure { .fault = ManifestFault::Uncanonical, .path = std::move(resolved) });
    return *std::move(token);
}

std::vector<std::string> ManifestDependencyPaths(std::span<std::string const> reportedPaths,
                                                 std::string_view workingDirectory,
                                                 PathCanon::Layout const& layout)
{
    std::vector<std::string> kept;
    for (auto const& rawPath: reportedPaths)
    {
        auto resolved = ResolveAgainst(rawPath, workingDirectory, layout);
        auto const role = ClassifyResolved(resolved, layout);
        // Exactly the paths `BuildManifest` hashes: project headers, and library headers the
        // stamp does not cover and that have a place to be recorded under.
        bool const hashed =
            role == PathRole::Project
            || (role == PathRole::Toolchain && !CoveredByStamp(resolved) && LibraryEntryPath(resolved, layout).has_value());
        if (hashed && !std::ranges::contains(kept, resolved))
            kept.push_back(std::move(resolved));
    }
    return kept;
}

std::expected<DirectManifest, ManifestFailure> BuildManifest(ManifestInputs const& inputs, PathCanon::Layout const& layout)
{
    // Asked FIRST, before the TU is even resolved, because it is the one refusal
    // that is about the compile rather than about a path: nothing was reported, so
    // there is nothing to classify and the manifest that would come out asserts the
    // TU alone -- which revalidates forever and serves its object into any checkout
    // that computes the key (issue #368). This used to be the caller's judgement,
    // spelled as an `includes.empty()` return in `RecordManifest` one translation
    // unit away, which left `BuildManifest` correct only because of a guard nothing
    // in this file could see (issue #512). It is asked here now, and the caller
    // merely states what it saw.
    //
    // `WasObserved()`, never `Paths().empty()`: an observed record naming no path is
    // the honest header-free translation unit, and refusing it would be the same
    // trade `NoProjectDeps` deliberately does not make.
    if (!inputs.reportedDependencies.WasObserved())
        return std::unexpected(ManifestFailure { .fault = ManifestFault::DepsNotObserved, .path = inputs.sourcePath });

    DirectManifest manifest { .toolchainStamp = inputs.toolchainStamp,
                              .objectKey = inputs.objectKey,
                              .entries = {},
                              .shadowCensus = {},
                              .probedIncludes = {} };

    // The TU first, and its absence is fatal rather than merely thin. A manifest
    // that does not name the file being compiled revalidates everything except it,
    // so editing a `.cpp` body while leaving every header untouched replays a stale
    // object forever (issue #49 / issue #51). This used to be the caller's job and
    // therefore a comment; here it is the function's own precondition.
    auto const resolvedSource = ResolveAgainst(inputs.sourcePath, inputs.workingDirectory, layout);
    auto const sourceToken = CanonicalSourceToken(inputs.sourcePath, layout, inputs.workingDirectory);
    if (!sourceToken.has_value())
        return std::unexpected(sourceToken.error());

    // Each entry's hash is the content as of the KEY, taken from `inputs.content`, never the
    // content as of now. A manifest asserts "these hashes reach that object", and this runs
    // after the compile: hashing the disk here recorded whatever a save during the compile had
    // left behind, paired with the object the old content produced -- a stale object served on
    // every later hit (#1650). The content source's own refusal is reported with this path.
    auto const record = [&manifest, &inputs](std::string token,
                                             std::string const& resolved) -> std::expected<void, ManifestFailure> {
        auto hash = inputs.content.HashAsKeyed(resolved);
        if (!hash.has_value())
            return std::unexpected(ManifestFailure { .fault = hash.error(), .path = resolved });
        manifest.entries.push_back({ .canonicalPath = std::move(token), .contentHash = *std::move(hash) });
        return {};
    };

    if (auto const stored = record(*sourceToken, resolvedSource); !stored.has_value())
        return std::unexpected(stored.error());

    // How many reported dependencies survived classification. Counted because
    // dropping ALL of them is not a thin manifest, it is a broken one -- see the
    // refusal below.
    std::size_t recorded = 0;

    // Library headers, recorded only AFTER the project-header refusal below has been asked.
    // Hashing one first would answer `Unreadable` for #319's hollow shape -- every path another
    // checkout's, absent here -- and hide the refusal that names what is actually wrong.
    std::vector<std::pair<std::string, std::string>> libraries;

    for (auto const& rawPath: inputs.reportedDependencies.Paths())
    {
        auto const resolved = ResolveAgainst(rawPath, inputs.workingDirectory, layout);
        switch (ClassifyResolved(resolved, layout))
        {
            case PathRole::Toolchain: {
                // Only the compiler's OWN install is covered by the stamp. Everything else
                // here -- a vcpkg tree, `/usr/include/<lib>`, any prefix outside the roots -- is
                // a library a package manager changes beneath an unchanged compiler, and this
                // arm used to drop it too: the manifest then validated across the upgrade and
                // served objects compiled against the old headers (#1694, #1718).
                if (CoveredByStamp(resolved))
                    continue;
                auto entryPath = LibraryEntryPath(resolved, layout);
                if (!entryPath.has_value())
                    return std::unexpected(ManifestFailure { .fault = ManifestFault::Unanchored, .path = resolved });
                libraries.emplace_back(*std::move(entryPath), resolved);
                // Deliberately NOT counted in `recorded`. The `NoProjectDeps` refusal below
                // exists for a manifest whose every reported path belongs to ANOTHER checkout
                // (#319), and those paths reach this arm: counting them would let such a
                // manifest through, validating against the producer's headers rather than
                // this checkout's.
                break;
            }
            case PathRole::NearMissRoot:
                // REFUSED, not dropped, and it is the one path outside the roots that
                // is. Everything else out here is covered collectively by the
                // toolchain stamp; a near miss is covered by nothing -- it is a
                // project header the roots failed to name -- so dropping it would
                // leave a hit revalidating everything except the file the operator is
                // editing. Refusing costs this TU direct mode until the root is fixed,
                // and the ordinary preprocessed key, which hashes the header's
                // contents into the preprocessed text, still serves it correctly
                // meanwhile. Before issue #562 this refusal happened one branch later,
                // by way of a root test that disagreed with the canonicalizer's; the
                // disagreement is gone and the refusal is not.
                return std::unexpected(ManifestFailure { .fault = ManifestFault::Uncanonical, .path = resolved });
            case PathRole::Unanchored:
                // Refused, not dropped. Reaching here means the path is relative and
                // the working directory could not place it, so the file it names is
                // unknown -- and a dropped project header is the silent stale serve
                // this whole classification exists to prevent. Refusing costs this
                // compile direct mode; the ordinary preprocessed key still serves it.
                return std::unexpected(ManifestFailure { .fault = ManifestFault::Unanchored, .path = resolved });
            case PathRole::Project: {
                auto token = PathCanon::CanonicalToken(resolved, layout);
                // As in CanonicalSourceToken: answered rather than asserted, the two
                // root tests having been one predicate since issue #562, and the near
                // miss it used to report is asked for by name in the arm above.
                if (!token.has_value())
                    return std::unexpected(ManifestFailure { .fault = ManifestFault::Uncanonical, .path = resolved });
                if (auto const stored = record(*std::move(token), resolved); !stored.has_value())
                    return std::unexpected(stored.error());
                ++recorded;
                break;
            }
        }
    }

    // A compile that reported dependencies and kept none of them is refused, and
    // this is the guard that turns #319 from a wrong object into a miss.
    //
    // `ClassifyAgainstRoots` calls every path outside both roots toolchain, so a
    // path belonging to ANOTHER checkout classifies exactly as an SDK header does
    // and is dropped by the `continue` above. That is how the hollow manifest is
    // built: a hit replaying a value whose regions were never canonicalized names
    // the producing tree's headers, `RecordManifest` feeds those paths here, all of
    // them drop, and what is recorded is the TU and nothing else. `ValidateManifest`
    // then re-hashes the TU, finds it unchanged, and serves the object however the
    // headers change -- in this checkout and, because the manifest key is portable,
    // in any other that computes it.
    //
    // The refusal costs a legitimate case: a TU whose only includes are genuinely
    // toolchain headers now loses direct mode, and its manifest was sound. That is
    // the same trade `Unanchored` above already makes and for the same reason --
    // the ordinary preprocessed key still serves the compile, so the cost is a
    // preprocess and the alternative is a wrong object. `recorded`, not
    // `entries.size()`: the TU is always entry one (issue #49 / #51), so a size
    // test would be asking a question about the source rather than the headers.
    //
    // The first clause survives and its meaning has narrowed to what it always
    // should have been. It used to carry two jobs: "some paths were reported" and,
    // by inference, "the empty set I am about to accept is an honest one" -- the
    // second of which this function had no way to know and which was in fact
    // guaranteed a translation unit away (issue #512). `DepsNotObserved` above now
    // answers that, so all this clause still says is that an OBSERVED record naming
    // no path leaves nothing to drop, and a refusal about dropping does not apply.
    if (!inputs.reportedDependencies.Paths().empty() && recorded == 0)
        return std::unexpected(ManifestFailure { .fault = ManifestFault::NoProjectDeps, .path = inputs.sourcePath });

    for (auto& [entryPath, resolved]: libraries)
        if (auto const stored = record(std::move(entryPath), resolved); !stored.has_value())
            return std::unexpected(stored.error());

    // Deduplicate then sort: `/showIncludes` repeats a header once per inclusion
    // site, a GNU depfile names the TU among its own dependencies, and two machines
    // must agree on the order for the derived key to match.
    std::ranges::sort(manifest.entries, [](auto const& a, auto const& b) { return a.canonicalPath < b.canonicalPath; });
    auto const duplicates = std::ranges::unique(
        manifest.entries, [](auto const& a, auto const& b) { return a.canonicalPath == b.canonicalPath; });
    manifest.entries.erase(duplicates.begin(), duplicates.end());

    return manifest;
}

bool ManifestAssertsNothing(DirectManifest const& manifest) noexcept
{
    return manifest.entries.empty();
}

bool ValidateManifest(DirectManifest const& manifest, PathCanon::Layout const& layout, std::string_view toolchainStamp)
{
    // A different toolchain invalidates the whole manifest: its headers are not
    // listed individually, so nothing else here would notice they changed.
    if (manifest.toolchainStamp != toolchainStamp)
        return false;

    // Refused rather than accepted on the stamp alone; the reasoning is on
    // `ManifestAssertsNothing`, which the launcher's note asks the same question of.
    if (ManifestAssertsNothing(manifest))
        return false;

    // HashFileContents returns empty for a deleted or unreadable header, which
    // cannot equal a recorded hash — so removal invalidates the manifest too.
    return std::ranges::all_of(manifest.entries, [&layout](DirectManifest::Entry const& entry) {
        auto const localized = PathCanon::Localize(entry.canonicalPath, layout);
        return HashFileContents(localized) == entry.contentHash;
    });
}

bool TextReferencesVolatileMacro(std::string_view text) noexcept
{
    constexpr std::array<std::string_view, 3> VolatileMacros { "__TIME__", "__DATE__", "__TIMESTAMP__" };
    return std::ranges::any_of(VolatileMacros, [text](std::string_view macro) { return text.contains(macro); });
}

std::string ComputeManifestKey(std::string_view canonicalSource,
                               std::vector<std::string> const& relativizedArgs,
                               std::string_view toolchainStamp,
                               std::span<std::string const> includeSearchEnvironment)
{
    // The tag tracks `objkey-v*` and MUST be bumped with it, even when nothing
    // about the manifest's own shape changed. A manifest stores the object key BY
    // VALUE, and its own key is a function of (canonical source, relativized
    // args, toolchain stamp) — none of which the object-key schema touches — so a
    // manifest written by an older launcher is still found, still validates, and
    // still points at an older object. Direct mode is on by default and
    // short-circuits before the preprocessed path, so without this bump the
    // re-key that `objkey-v*` exists to force never happens on the default path:
    // for v2 that meant the Windows entries written while `/EP /P` sent the
    // preprocessed text to a file — the ones carrying no content from the source
    // at all — kept being served indefinitely.
    //
    // v3 has a second, independent reason, and either alone would require it: the
    // key's own construction changed (issue #63 — four salted CRC32C runs over one
    // blob, which carried 32 bits rather than 128, to a real 128-bit digest). A v2
    // manifest is therefore not merely pointing at a v2 object; its key is not
    // reachable by this build at all.
    //
    // v4 moves this tag ALONE, which the lock-step above permits: the coupling is
    // one-way. An `objkey` bump must drag this tag with it, because a manifest
    // points at an object key BY VALUE and would otherwise keep resolving to a
    // pre-bump object. The reverse costs nothing — an unreachable manifest is
    // re-recorded on the next compile and points at objects that are still valid
    // under whatever tag they were written with — so this tag moving did not
    // require the object key to move. (`objkey` reached v4 separately, for issue
    // #64's dependency-set re-key; see ComputeKey for why it was taken rather than
    // forced.)
    //
    // The bump is required because the defect it retires is invisible to the key.
    // A build whose TU source was absolute but whose header paths were relative
    // (a relative `-I`, or a compile run from the source directory) recorded a
    // manifest naming the TU and nothing else: BuildManifest classified the path
    // against the roots before classifying the anchor, and every relative path
    // lies under no root, so every one of them was dropped as toolchain content.
    // This fix changes neither `canonicalSource` nor the args for such a build, so
    // those manifests keep the same key, keep being found, and keep validating —
    // and a direct hit never reaches RecordManifest, so nothing would ever
    // overwrite one. Edit a dropped header and the stale object is served under a
    // zero exit code, indefinitely. Re-keying is the only thing that retires them.
    //
    // v5 is issue #111, and it is the v4 paragraph's argument reaching a second
    // defect by the same route. Issue #104 refuses to cache a compile carrying a
    // drive-relative path under no root, and asks twice — Cc::KeyDependencySet of
    // the paths the compiler actually opened, and Cc::UnkeyableArgument of the
    // command line. The authoritative ask is the first, and it runs AFTER
    // TryDirectMode; the second runs early enough but can only isolate a path an
    // ARGUMENT carries. So a drive-relative header reaching the compiler by some
    // other route — an `#include "C:foo/x.h"` written out in the translation unit,
    // a fused flag spelling PathValueFlags() does not know — is invisible to the
    // early ask, and the late one never runs because direct mode already answered.
    //
    // Such a manifest is invisible to the key for the same reason the v4 ones
    // were: the refusal changes neither `canonicalSource` nor the args, so the
    // entry keeps its key and keeps being found, and ValidateManifest still
    // validates it because the offending path was dropped from the manifest too
    // and there is nothing left to fail on. A stale object under a zero exit code,
    // through the one door #104 could not close without re-keying. Moving this tag
    // is what closes it, and it retires exactly the pre-#104 population: a launcher
    // carrying the refusal never records such a manifest at all, so nothing writes
    // a v5 entry with the defect in it.
    // v6 is the lock-step half of `objkey-v6` (#319): a manifest points at an
    // object key BY VALUE, so leaving this tag behind would keep resolving to
    // pre-bump objects the object tag has just retired. It also retires the hollow
    // manifests that defect produced -- ones recorded from an uncanonicalized hit,
    // naming the translation unit and not one header, which revalidate on the TU
    // alone and serve their object however the headers move.
    //
    // v7 is the lock-step half of `objkey-v7` (root binding), and it would be required
    // on its own. This key is built from the tokenized source path and the relativized
    // arguments and never sees the spelling `__FILE__` expands to, so two checkouts
    // reach ONE manifest, it validates, and a v6 manifest points straight at the
    // producer's object -- the direct-mode half of the defect, and the default path.
    // Only a re-key makes those manifests unreachable; a v7 manifest points at a
    // portable key, which a root-bound object answers with a marker.
    //
    // v8 is #1650 and moved alone: it retires every manifest recorded before #1650, whose
    // hashes were read after the compile, so an edit saved during it paired the new content
    // with the old object. `objkey` did not move, because the objects under their keys were
    // never the defect.
    //
    // v9 is the lock-step half of `objkey-v8` (the dependency root): a v8 manifest stores
    // an object key of the generation before it.
    //
    // v10 is the lock-step half of `objkey-v9` (a clang worker's dropped macro map): a v9
    // manifest stores an object key of the generation before it.
    //
    // v11 moved alone (#1693, #1694, #1718, #1754, #1756), and every reason it moved is a
    // manifest that validated while its object no longer matched the sources:
    // - it records LIBRARY headers -- a vcpkg tree, `/usr/include/<lib>`, any prefix outside
    //   the roots that is not the compiler's own install -- where v10 dropped them as covered
    //   by the stamp, which covers the compiler and nothing a package manager installs;
    // - it folds the include-search environment (`INCLUDE`, `CPATH`, ...) into this key, so a
    //   moved search path no longer finds the manifest recorded under the old one;
    // - a response file's contents reach it through the expanded argument list.
    // Re-keying is the only thing that retires a v10 manifest: each one keeps its key under the
    // fixed rules and keeps validating, and a direct hit never re-records. `objkey` does not
    // move: the objects are correct under their own keys.
    //
    // v12 is the lock-step half of `objkey-v10` (the line structure): a v11 manifest stores
    // an object key of the generation before it.
    //
    // v13 moved alone (#1755): a v12 manifest recorded nothing about a header its sources only
    // ASKED about, so a `__has_include` that answered false kept validating after the header was
    // created. Re-keying is what retires one, for v11's reason; `objkey` does not move.
    //
    // v14 is the lock-step half of `objkey-v11` (objects the root-binding scan called portable
    // while they named a checkout): a v13 manifest stores an object key of the generation before.
    //
    // v15 moved alone, for two ways a v14 manifest validated when it should not have. Its census
    // counted a link to nothing as a header that is there and resolved a `..` after a link by
    // spelling, so one recorded over either matches the census this build takes AFTER the header
    // appeared (#1792). And it could name a header reached through `link/..` by the path its
    // spelling collapses to and hash the file there, so it validated across an edit to the one
    // the compiler read (#1828). `objkey` does not move: the dependency paths it hashes do, for
    // exactly the compiles this changes.
    KeyDigest digest { "manifest-v15" };
    digest.Field(toolchainStamp);
    digest.Field(canonicalSource);
    for (auto const& arg: relativizedArgs)
        digest.Item(arg);
    // A Field, never an Item, so no argument can spell an environment entry's piece.
    for (auto const& variable: includeSearchEnvironment)
        digest.Field(variable);
    return digest.ToHex();
}

std::string ComputeHeaderStateDigest(std::string_view manifestKey, DirectManifest const& manifest)
{
    // The tag stays at v1 while `objkey`/`manifest` move to v3, deliberately.
    // Those two move in lock-step because each names entries that outlive the
    // other's schema; nothing is stored under this digest at all, so there is no
    // stale entry for a bump to fix and it would be a version with no work to do.
    // The trigger to revisit: the day anything is persisted or sent under this
    // value, it joins the lock-step group.
    KeyDigest digest { "header-state-v1" };
    digest.Field(manifestKey);
    for (auto const& entry: manifest.entries)
    {
        digest.Path(entry.canonicalPath);
        digest.Item(entry.contentHash);
    }
    return digest.ToHex();
}

} // namespace Pace::Cc
