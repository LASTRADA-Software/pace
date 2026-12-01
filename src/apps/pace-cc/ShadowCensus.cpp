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
        [[nodiscard]] std::optional<std::vector<std::string>> Names(std::string const& directory) const override
        {
            auto const path = PathFromNarrowText(directory);
            if (!path.has_value())
                return std::nullopt;
            std::error_code error;
            std::filesystem::directory_iterator entries { *path, error };
            if (error)
                return std::nullopt;
            std::vector<std::string> names;
            for (auto const& entry: entries)
                names.push_back(PathBytes(entry.path().filename()));
            return names;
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

    /// Answers "does this path exist" from directory listings, listing each directory once.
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
        /// @return True when `directory/tail` exists, judged one component at a time.
        [[nodiscard]] bool Exists(std::string const& directory, std::string_view tail)
        {
            std::string current = directory;
            for (auto const component: tail | std::views::split('/'))
            {
                std::string_view const name { component.begin(), component.end() };
                if (!Contains(current, name))
                    return false;
                current += '/';
                current += name;
            }
            return true;
        }

      private:
        [[nodiscard]] bool Contains(std::string const& directory, std::string_view name)
        {
            auto [entry, inserted] = _names.try_emplace(directory);
            if (inserted)
            {
                if (auto listed = _listing.Names(directory))
                    for (auto const& found: *listed)
                        entry->second.insert(_foldCase ? PathCanon::AsciiLower(found) : found);
            }
            return entry->second.contains(std::string { name });
        }

        IDirectoryListing const& _listing;
        bool _foldCase;
        std::map<std::string, std::set<std::string>, std::less<>> _names;
    };

    /// `directory/tail` with its `.` and `..` components resolved by spelling, which is how a
    /// compiler joins a probe's operand to a search directory. A climb past the root stays there.
    [[nodiscard]] std::string JoinedLexically(std::string_view directory, std::string_view tail)
    {
        std::vector<std::string_view> kept;
        auto const take = [&kept](std::string_view path) {
            for (auto const piece: path | std::views::split('/'))
            {
                std::string_view const component { piece.begin(), piece.end() };
                if (component.empty() || component == ".")
                    continue;
                if (component != "..")
                    kept.push_back(component);
                else if (kept.size() > 1)
                    kept.pop_back();
            }
        };
        take(directory);
        take(tail);

        std::string joined;
        if (directory.starts_with('/'))
            joined += '/';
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

    /// @p text with leading blanks and backslash-newline splices removed: what may stand between
    /// `__has_include`, its parenthesis and its operand inside one directive.
    [[nodiscard]] std::string_view WithoutLeadingBlanks(std::string_view text) noexcept
    {
        constexpr std::array<std::string_view, 4> Blanks { " ", "\t", "\\\n", "\\\r\n" };
        bool trimmed = true;
        while (trimmed)
        {
            trimmed = false;
            for (auto const blank: Blanks)
                if (text.starts_with(blank))
                {
                    text.remove_prefix(blank.size());
                    trimmed = true;
                }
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
                                                 std::span<std::string const> includeSearch)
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

    std::vector<std::string> resolved;
    for (auto const& directory: spelled)
    {
        auto absolute = ResolveAgainst(directory, workingDirectory, layout);
        // A directory this machine cannot place is searched by nothing the census can list.
        if (PathCanon::AnchorForLayout(absolute, layout) != PathCanon::Anchor::Absolute)
            continue;
        if (!std::ranges::contains(resolved, absolute))
            resolved.push_back(std::move(absolute));
    }
    return resolved;
}

IncludeProbes ScanIncludeProbes(std::string_view text)
{
    IncludeProbes probes;
    std::size_t at = text.find(ProbeName);
    while (at != std::string_view::npos)
    {
        auto rest = text.substr(at + ProbeName.size());
        bool const startsAName = at == 0 || !IsIdentifierCharacter(text[at - 1]);
        if (rest.starts_with(ProbeNextSuffix))
            rest.remove_prefix(ProbeNextSuffix.size());
        // `__has_include_nextish` or `my__has_include` is another identifier, and a name with no
        // parenthesis after it (`defined __has_include`, `#ifdef`) asks about no header.
        bool const endsAName = rest.empty() || !IsIdentifierCharacter(rest.front());
        rest = WithoutLeadingBlanks(rest);
        if (startsAName && endsAName && rest.starts_with('(') && !IsTheNameADefineDefines(text, at))
        {
            if (auto name = LiteralOperand(WithoutLeadingBlanks(rest.substr(1))))
                probes.tails.push_back(*std::move(name));
            else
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
            auto candidate = JoinedLexically(directory, Folded(tail, foldCase));
            auto const leaf = candidate.rfind('/');
            if (leaf == std::string::npos || folded.contains(candidate)
                || !cache.Exists(candidate.substr(0, leaf), std::string_view { candidate }.substr(leaf + 1)))
                continue;
            auto token = PathCanon::CanonicalToken(candidate, layout);
            census.push_back(token.has_value() ? *std::move(token) : std::move(candidate));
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
