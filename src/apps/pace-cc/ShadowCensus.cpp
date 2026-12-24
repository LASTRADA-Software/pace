// SPDX-License-Identifier: Apache-2.0
#include "ShadowCensus.hpp"

#include <Pace/Platform/NarrowText.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <ranges>
#include <set>
#include <string_view>
#include <system_error>

namespace Pace::Cc
{

namespace
{
    /// The production listing.
    class DiskDirectoryListing final: public IDirectoryListing
    {
      public:
        [[nodiscard]] std::optional<std::vector<DirectoryEntry>> Entries(std::string const& directory) const override
        {
            auto const path = PathFromNarrowText(directory);
            if (!path.has_value())
                return std::nullopt;
            std::error_code error;
            std::filesystem::directory_iterator entries { *path, error };
            if (error)
                return std::nullopt;
            std::vector<DirectoryEntry> found;
            for (auto const& entry: entries)
                found.push_back({ .name = PathBytes(entry.path().filename()), .kind = ListedKind(entry) });
            return found;
        }

        [[nodiscard]] EntryKind KindOf(std::string const& path) const override
        {
            auto const native = PathFromNarrowText(path);
            if (!native.has_value())
                return EntryKind::Absent;
            std::error_code error;
            auto const status = std::filesystem::status(*native, error);
            if (!std::filesystem::exists(status))
                return EntryKind::Absent;
            return std::filesystem::is_directory(status) ? EntryKind::Directory : EntryKind::File;
        }

        [[nodiscard]] std::optional<std::string> ResolvedDirectory(std::string const& directory) const override
        {
            auto const path = PathFromNarrowText(directory);
            if (!path.has_value())
                return std::nullopt;
            std::error_code error;
            auto const resolved = std::filesystem::canonical(*path, error);
            if (error || !std::filesystem::is_directory(resolved, error))
                return std::nullopt;
            return PathBytes(resolved);
        }

      private:
        /// What the listing itself says @p entry is, without a system call where it says anything.
        [[nodiscard]] static EntryKind ListedKind(std::filesystem::directory_entry const& entry)
        {
            std::error_code error;
            if (entry.is_symlink(error))
                return EntryKind::Unfollowed;
            if (entry.is_regular_file(error))
                return EntryKind::File;
            return entry.is_directory(error) ? EntryKind::Directory : EntryKind::Unfollowed;
        }
    };

    /// One spelling for every comparison the census makes: `/`-separated, without a trailing
    /// separator, and lower-cased on a Windows layout, whose filesystems fold case.
    [[nodiscard]] std::string Folded(std::string_view path, bool foldCase)
    {
        std::string out { path };
        std::ranges::replace(out, '\\', '/');
        while (out.size() > 1 && out.back() == '/')
            out.pop_back();
        if (foldCase)
            out = PathCanon::AsciiLower(out);
        return out;
    }

    /// The directory part of a folded path; empty for a path with no separator.
    [[nodiscard]] std::string_view ParentOf(std::string_view folded)
    {
        auto const slash = folded.rfind('/');
        return slash == std::string_view::npos ? std::string_view {} : folded.substr(0, slash);
    }

    /// The directory holding a folded absolute path, `/` being its own.
    [[nodiscard]] std::string DirectoryAbove(std::string_view folded)
    {
        auto const parent = ParentOf(folded);
        return std::string { parent.empty() ? std::string_view { "/" } : parent };
    }

    /// `directory/name`, where @p directory may be `/` itself.
    [[nodiscard]] std::string Under(std::string_view directory, std::string_view name)
    {
        std::string path { directory };
        if (!path.ends_with('/'))
            path += '/';
        path += name;
        return path;
    }

    /// Answers "could a compiler open this path" from directory listings, listing each directory
    /// once and following a link only when a candidate goes through it.
    class ListingCache
    {
      public:
        ListingCache(IDirectoryListing const& listing, bool foldCase):
            _listing { listing },
            _foldCase { foldCase }
        {
        }

        /// @param directory A folded directory.
        /// @param tail      A folded `/`-separated relative path.
        /// @return True when `directory/tail` leads to a file, judged one component at a time.
        [[nodiscard]] bool Exists(std::string const& directory, std::string_view tail)
        {
            std::string current = directory;
            auto kind = EntryKind::Directory;
            for (auto const component: tail | std::views::split('/'))
            {
                std::string_view const name { component.begin(), component.end() };
                if (kind != EntryKind::Directory)
                    return false;
                kind = KindIn(current, name);
                current = Under(current, name);
            }
            return kind == EntryKind::File;
        }

        /// The path `directory/tail` names on a POSIX filesystem, which follows a link before it
        /// climbs out of it.
        /// @param directory An absolute directory, without `..`.
        /// @param tail      A `/`-separated relative path.
        /// @return The path without `.` or `..`, or nothing when it climbs out of something that is
        ///         not a directory, where the filesystem finds nothing either.
        [[nodiscard]] std::optional<std::string> JoinedPhysically(std::string_view directory, std::string_view tail)
        {
            std::string current { directory };
            for (auto const piece: tail | std::views::split('/'))
            {
                std::string_view const component { piece.begin(), piece.end() };
                if (component.empty() || component == ".")
                    continue;
                if (component != "..")
                {
                    current = Under(current, component);
                    continue;
                }
                auto above = PhysicallyAbove(current);
                if (!above.has_value())
                    return std::nullopt;
                current = *std::move(above);
            }
            return current;
        }

      private:
        [[nodiscard]] EntryKind KindIn(std::string const& directory, std::string_view name)
        {
            auto [listed, inserted] = _entries.try_emplace(directory);
            if (inserted)
            {
                if (auto entries = _listing.Entries(directory))
                    for (auto const& entry: *entries)
                        listed->second.emplace(_foldCase ? PathCanon::AsciiLower(entry.name) : entry.name, entry.kind);
            }
            auto const found = listed->second.find(name);
            if (found == listed->second.end())
                return EntryKind::Absent;
            if (found->second == EntryKind::Unfollowed)
                found->second = _listing.KindOf(Under(directory, name));
            return found->second;
        }

        /// The directory `directory/..` is: spelled as @p directory is where that names the same
        /// one, and by its resolved path where a link was crossed.
        [[nodiscard]] std::optional<std::string> PhysicallyAbove(std::string const& directory)
        {
            auto const& resolved = Resolved(directory);
            if (!resolved.has_value())
                return std::nullopt;
            auto physical = DirectoryAbove(*resolved);
            auto spelled = DirectoryAbove(directory);
            return Resolved(spelled) == physical ? std::move(spelled) : std::move(physical);
        }

        [[nodiscard]] std::optional<std::string> const& Resolved(std::string const& directory)
        {
            auto [entry, inserted] = _resolved.try_emplace(directory);
            if (inserted)
                entry->second = _listing.ResolvedDirectory(directory);
            return entry->second;
        }

        IDirectoryListing const& _listing;
        bool _foldCase;
        std::map<std::string, std::map<std::string, EntryKind, std::less<>>, std::less<>> _entries;
        std::map<std::string, std::optional<std::string>, std::less<>> _resolved;
    };

    /// What an absolute directory is anchored to: the text its spelling opens with, and how many
    /// of its leading components `..` can never climb out of.
    struct PathAnchor
    {
        std::string_view prefix; ///< `//` for a UNC path, `/` for a POSIX one, nothing for a drive.
        std::size_t fixed;       ///< Components that stay: server and share, or the drive.
    };

    /// @param directory An absolute, `/`-separated directory.
    [[nodiscard]] constexpr PathAnchor AnchorOf(std::string_view directory) noexcept
    {
        if (directory.starts_with("//"))
            return { .prefix = "//", .fixed = 2 };
        if (directory.starts_with('/'))
            return { .prefix = "/", .fixed = 0 };
        return { .prefix = {}, .fixed = 1 };
    }

    /// `directory/tail` with its `.` and `..` components resolved by spelling. A climb past the
    /// anchor stays there: `/` itself, a drive, or a UNC server and share. This is what Win32
    /// does with a path before any link in it is read; POSIX does not (`JoinedPhysically`, #1792).
    [[nodiscard]] std::string JoinedLexically(std::string_view directory, std::string_view tail)
    {
        auto const anchor = AnchorOf(directory);
        std::vector<std::string_view> kept;
        auto const take = [&kept, &anchor](std::string_view path) {
            for (auto const piece: path | std::views::split('/'))
            {
                std::string_view const component { piece.begin(), piece.end() };
                if (component.empty() || component == ".")
                    continue;
                if (component != "..")
                    kept.push_back(component);
                else if (kept.size() > anchor.fixed)
                    kept.pop_back();
            }
        };
        take(directory);
        take(tail);

        std::string joined { anchor.prefix };
        for (auto const component: kept)
        {
            if (!joined.empty() && !joined.ends_with('/'))
                joined += '/';
            joined += component;
        }
        return joined;
    }

    constexpr std::string_view ProbeName = "__has_include";
    constexpr std::string_view ProbeNextSuffix = "_next";

    [[nodiscard]] constexpr bool IsIdentifierCharacter(char character) noexcept
    {
        return character == '_' || (character >= '0' && character <= '9') || (character >= 'a' && character <= 'z')
               || (character >= 'A' && character <= 'Z');
    }

    /// The two spellings of a line splice, which a compiler removes before it reads anything.
    constexpr std::array<std::string_view, 2> Splices { "\\\n", "\\\r\n" };

    /// @p text with every backslash-newline removed, as translation phase 2 leaves it: a splice
    /// may fall inside `__has_include` itself, and after this no directive spans two lines.
    [[nodiscard]] std::string WithoutSplices(std::string_view text)
    {
        std::string joined;
        joined.reserve(text.size());
        while (!text.empty())
        {
            auto const backslash = text.find('\\');
            joined += text.substr(0, backslash);
            if (backslash == std::string_view::npos)
                break;
            text.remove_prefix(backslash);
            std::size_t spliceLength = 0;
            for (auto const spelling: Splices)
                if (text.starts_with(spelling))
                    spliceLength = spelling.size();
            if (spliceLength == 0)
                joined += '\\';
            text.remove_prefix(std::max<std::size_t>(spliceLength, 1));
        }
        return joined;
    }

    /// @p text without the spaces and tabs it opens with.
    [[nodiscard]] constexpr std::string_view WithoutLeadingBlanks(std::string_view text) noexcept
    {
        auto const first = text.find_first_not_of(" \t");
        return first == std::string_view::npos ? std::string_view {} : text.substr(first);
    }

    /// @p text without the blanks and `/* ... */` comments it opens with: what a compiler lets
    /// stand between `__has_include` and its parenthesis. An unterminated comment leaves nothing.
    [[nodiscard]] constexpr std::string_view WithoutLeadingBlanksAndComments(std::string_view text) noexcept
    {
        constexpr std::string_view Opens = "/*";
        constexpr std::string_view Closes = "*/";
        text = WithoutLeadingBlanks(text);
        while (text.starts_with(Opens))
        {
            auto const closed = text.find(Closes, Opens.size());
            if (closed == std::string_view::npos)
                return {};
            text = WithoutLeadingBlanks(text.substr(closed + Closes.size()));
        }
        return text;
    }

    /// @p piece without the spaces and tabs it ends in.
    [[nodiscard]] constexpr std::string_view WithoutTrailingBlanks(std::string_view piece) noexcept
    {
        auto const last = piece.find_last_not_of(" \t");
        return last == std::string_view::npos ? std::string_view {} : piece.substr(0, last + 1);
    }

    /// Whether the name at @p at is the one a `#define` on its line DEFINES, as in the
    /// customary fallback `#define __has_include(x) 0`. That is the operator's own definition
    /// for a compiler without it, not a question about a header: the parenthesis after it
    /// opens a parameter list. Apple's `sys/cdefs.h` carries exactly this line, and it is a
    /// recorded header, so reading it as an unreadable probe refused a manifest for every
    /// translation unit on macOS.
    /// @param text The file's contents.
    /// @param at   Where the name starts.
    [[nodiscard]] bool IsTheNameADefineDefines(std::string_view text, std::size_t at) noexcept
    {
        constexpr std::string_view Directive = "define";

        auto const lineStart = text.rfind('\n', at);
        auto before = text.substr(0, at).substr(lineStart == std::string_view::npos ? 0 : lineStart + 1);
        // Read backwards from the name: blanks, `define`, blanks, `#`, blanks, the line's start.
        auto const spaced = WithoutTrailingBlanks(before);
        if (spaced.size() == before.size() || !spaced.ends_with(Directive))
            return false;
        before = WithoutTrailingBlanks(spaced.substr(0, spaced.size() - Directive.size()));
        return before.ends_with('#') && WithoutTrailingBlanks(before.substr(0, before.size() - 1)).empty();
    }

    /// Whether the name at @p at stands in the replacement list of some OTHER macro, as in
    /// `#define HAS __has_include`: every later `HAS("x.h")` is then a probe this scan cannot see.
    /// @param text The file's contents, splices removed.
    /// @param at   Where the name starts.
    [[nodiscard]] bool IsInAnotherMacrosDefinition(std::string_view text, std::size_t at) noexcept
    {
        constexpr std::string_view Directive = "define";

        auto const lineStart = text.rfind('\n', at);
        auto line = WithoutLeadingBlanks(text.substr(0, at).substr(lineStart == std::string_view::npos ? 0 : lineStart + 1));
        if (!line.starts_with('#'))
            return false;
        line = WithoutLeadingBlanks(line.substr(1));
        return line.starts_with(Directive) && !IsTheNameADefineDefines(text, at);
    }

    /// The header name a probe's operand spells, or nothing when it spells none.
    /// @param operand The text after the probe's opening parenthesis.
    [[nodiscard]] std::optional<std::string> LiteralOperand(std::string_view operand)
    {
        if (operand.empty() || (operand.front() != '"' && operand.front() != '<'))
            return std::nullopt;
        char const closing = operand.front() == '"' ? '"' : '>';
        // The operand ends on its own line, or it is not one this scan can read.
        auto const line = operand.substr(0, operand.find('\n'));
        auto const end = line.find(closing, 1);
        if (end == std::string_view::npos || end == 1)
            return std::nullopt;

        std::string name { line.substr(1, end - 1) };
        std::ranges::replace(name, '\\', '/');
        // An absolute operand names one file whatever is searched, which no tail can say.
        bool const absolute =
            name.starts_with('/') || (name.size() >= 2 && PathCanon::IsDriveLetter(name[0]) && name[1] == ':');
        if (absolute)
            return std::nullopt;
        return name;
    }

    /// The entries of a path-list variable's value: `;`-separated when it has one, else
    /// `:`-separated unless the value is a single drive-letter path.
    [[nodiscard]] std::vector<std::string_view> PathListEntries(std::string_view value)
    {
        auto const isDrivePath = value.size() >= 2 && PathCanon::IsDriveLetter(value[0]) && value[1] == ':';
        char const separator = value.contains(';') || isDrivePath ? ';' : ':';
        std::vector<std::string_view> entries;
        for (auto const piece: value | std::views::split(separator))
            if (!piece.empty())
                entries.emplace_back(piece.begin(), piece.end());
        return entries;
    }
} // namespace

std::unique_ptr<IDirectoryListing> MakeDiskDirectoryListing()
{
    return std::make_unique<DiskDirectoryListing>();
}

std::vector<std::string> HeaderSearchDirectories(std::span<std::string const> args,
                                                 DriverFamily family,
                                                 std::string_view workingDirectory,
                                                 PathCanon::Layout const& layout,
                                                 std::span<std::string const> includeSearch,
                                                 IDirectoryListing const& listing)
{
    std::vector<std::string> spelled;
    auto const introducers = IntroducersOf(family);
    std::size_t at = 0;
    while (at < args.size())
    {
        auto const match = MatchPathValueFlag(args[at], introducers, family);
        if (match.has_value() && match->flag.role == PathValueRole::IncludeDir)
        {
            if (!match->value.empty())
                spelled.emplace_back(match->value);
            else if (at + 1 < args.size())
            {
                ++at; // the separated spelling: the directory is the next argument
                spelled.push_back(args[at]);
            }
        }
        ++at;
    }
    for (auto const& variable: includeSearch)
    {
        auto const equals = variable.find('=');
        if (equals == std::string::npos)
            continue;
        for (auto const entry: PathListEntries(std::string_view { variable }.substr(equals + 1)))
            spelled.emplace_back(entry);
    }

    ListingCache cache { listing, PathCanon::IsWindowsLayout(layout) };
    // A spelling that climbs, resolved as the filesystem does. One that resolves to nothing is
    // left to its spelling: no compiler finds a header in it, and a later census asks again.
    auto const climbed = [&](std::string const& directory) -> std::string {
        if (PathCanon::IsWindowsLayout(layout) || !directory.contains(".."))
            return directory;
        std::string_view const base = directory.starts_with('/') ? std::string_view { "/" } : workingDirectory;
        if (base.empty())
            return directory;
        return cache.JoinedPhysically(base, directory).value_or(directory);
    };

    std::vector<std::string> resolved;
    for (auto const& directory: spelled)
    {
        auto absolute = ResolveAgainst(climbed(directory), workingDirectory, layout);
        // A directory this machine cannot place is searched by nothing the census can list.
        if (PathCanon::AnchorForLayout(absolute, layout) != PathCanon::Anchor::Absolute)
            continue;
        if (!std::ranges::contains(resolved, absolute))
            resolved.push_back(std::move(absolute));
    }
    return resolved;
}

IncludeProbes ScanIncludeProbes(std::string_view contents)
{
    IncludeProbes probes;
    // A NUL is what UTF-16 puts between the letters of every name, `__has_include` among them.
    // `cl` reads such a source and this scan cannot, so its probes are unknown rather than absent.
    if (contents.contains('\0'))
    {
        probes.unresolved = true;
        return probes;
    }

    std::string spliced;
    if (std::ranges::any_of(Splices, [contents](std::string_view splice) { return contents.contains(splice); }))
    {
        spliced = WithoutSplices(contents);
        contents = spliced;
    }
    std::string_view const text = contents;

    std::size_t at = text.find(ProbeName);
    while (at != std::string_view::npos)
    {
        auto rest = text.substr(at + ProbeName.size());
        bool const startsAName = at == 0 || !IsIdentifierCharacter(text[at - 1]);
        if (rest.starts_with(ProbeNextSuffix))
            rest.remove_prefix(ProbeNextSuffix.size());
        // `__has_include_nextish` or `my__has_include` is another identifier.
        bool const isTheName = startsAName && (rest.empty() || !IsIdentifierCharacter(rest.front()));
        rest = WithoutLeadingBlanksAndComments(rest);
        if (isTheName && !IsTheNameADefineDefines(text, at))
        {
            if (rest.starts_with('('))
            {
                if (auto name = LiteralOperand(WithoutLeadingBlanks(rest.substr(1))))
                    probes.tails.push_back(*std::move(name));
                else
                    probes.unresolved = true;
            }
            // A name with no parenthesis after it (`defined __has_include`, `#ifdef`) asks about
            // no header -- unless it is what another macro expands to, which asks under that name.
            else if (IsInAnotherMacrosDefinition(text, at))
                probes.unresolved = true;
        }
        at = text.find(ProbeName, at + ProbeName.size());
    }
    return probes;
}

std::vector<std::string> ShadowCensus(std::span<std::string const> headers,
                                      std::span<std::string const> probedTails,
                                      std::span<std::string const> searchDirectories,
                                      PathCanon::Layout const& layout,
                                      IDirectoryListing const& listing)
{
    bool const foldCase = PathCanon::IsWindowsLayout(layout);

    std::set<std::string> folded;
    for (auto const& header: headers)
        folded.insert(Folded(header, foldCase));

    // Every place a compiler might look: the stated search path, and every includer's own
    // directory. A compiler's own install is left out -- its contents move only with the
    // compiler, which the toolchain stamp already keys.
    std::set<std::string> directories;
    auto const consider = [&directories, foldCase](std::string_view directory) {
        if (!directory.empty() && !CoveredByToolchainStamp(directory))
            directories.insert(Folded(directory, foldCase));
    };
    for (auto const& directory: searchDirectories)
        consider(directory);
    for (auto const& header: folded)
        consider(ParentOf(header));

    // Each header's tail under each directory holding it: the spellings that could have found it.
    std::set<std::string> tails;
    for (auto const& header: folded)
        for (auto const& directory: directories)
            if (header.size() > directory.size() + 1 && header.starts_with(directory) && header[directory.size()] == '/')
                tails.insert(header.substr(directory.size() + 1));

    ListingCache cache { listing, foldCase };
    std::vector<std::string> census;
    for (auto const& directory: directories)
        for (auto const& tail: tails)
        {
            std::string candidate = directory;
            candidate += '/';
            candidate += tail;
            if (folded.contains(candidate) || !cache.Exists(directory, tail))
                continue;
            auto token = PathCanon::CanonicalToken(candidate, layout);
            census.push_back(token.has_value() ? *std::move(token) : std::move(candidate));
        }

    // What the recorded files only ASKED about (#1755). Each operand is one more spelling a
    // search could find, joined as the compiler joins it -- so a climbing `"../x.h"` is resolved
    // here, where a header's tail cannot be, because this spelling was read rather than inferred.
    for (auto const& directory: directories)
        for (auto const& tail: probedTails)
        {
            auto const spelling = Folded(tail, foldCase);
            auto candidate = foldCase ? std::optional { JoinedLexically(directory, spelling) }
                                      : cache.JoinedPhysically(directory, spelling);
            if (!candidate.has_value())
                continue;
            auto const leaf = candidate->rfind('/');
            if (leaf == std::string::npos || folded.contains(*candidate))
                continue;
            // A candidate directly under `/` is listed from `/`, which no prefix of it spells.
            if (!cache.Exists(DirectoryAbove(*candidate), std::string_view { *candidate }.substr(leaf + 1)))
                continue;
            auto token = PathCanon::CanonicalToken(*candidate, layout);
            census.push_back(token.has_value() ? *std::move(token) : *std::move(candidate));
        }
    std::ranges::sort(census);
    auto const duplicates = std::ranges::unique(census);
    census.erase(duplicates.begin(), duplicates.end());
    return census;
}

std::vector<std::string> LocalizedEntries(DirectManifest const& manifest, PathCanon::Layout const& layout)
{
    std::vector<std::string> paths;
    paths.reserve(manifest.entries.size());
    for (auto const& entry: manifest.entries)
        paths.push_back(PathCanon::Localize(entry.canonicalPath, layout));
    return paths;
}

} // namespace Pace::Cc
