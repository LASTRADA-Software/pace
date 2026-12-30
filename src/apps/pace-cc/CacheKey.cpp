// SPDX-License-Identifier: Apache-2.0
#include "CacheKey.hpp"
#include "CmdLine.hpp"
#include "DependencyProbe.hpp"
#include "KeyDigest.hpp"

#include <Pace/CompileCache/PathCanon.hpp>

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Pace::Cc
{
namespace
{

    /// The characters that introduce a command-line option under `layout`, which
    /// is the one question behind both halves of RelativizeOne: which spellings
    /// of a path-valued flag may match, and which arguments are bare paths.
    ///
    /// The answer comes from the LAYOUT, not from the compiling host. A leading
    /// `/` introduces an option under a Windows layout, but on POSIX it starts an
    /// absolute path; treating it as an option there would leave absolute paths
    /// unrelativized and bake the checkout location into the cache key — the
    /// exact failure that breaks cross-checkout sharing. Matching `/I` there
    /// would split a checkout rooted at `/Infra` into the prefix `/I` plus the
    /// fragment `nfra/...`, which lies under neither root and so comes back
    /// verbatim with the absolute path still embedded in the key.
    ///
    /// Keying off `_WIN32` instead would make a Windows-hosted launcher
    /// mis-handle POSIX paths, and it made the behaviour untestable from the
    /// other platform. `PathCanon::IsWindowsLayout` is the one definition of
    /// "is this a Windows layout", shared with the canonicalizer, so the two
    /// cannot drift apart on a root such as `C:/src/proj`; `IntroducersOf` is
    /// the one definition of what each family's options start with, shared with
    /// the parser.
    ///
    /// @param layout The layout whose path conventions apply.
    /// @return The introducer characters recognised for it.
    [[nodiscard]] std::string_view IntroducersFor(PathCanon::Layout const& layout) noexcept
    {
        return IntroducersOf(PathCanon::IsWindowsLayout(layout) ? DriverFamily::Any : DriverFamily::Gnu);
    }

    /// Reconcile one path's spelling, or leave it alone when no transform was
    /// supplied. Spelled once so the two branches below cannot differ on it.
    /// @param resolve The caller's transform; may be empty.
    /// @param path    The isolated path portion.
    /// @return The reconciled path, or a copy of `path`.
    [[nodiscard]] std::string Reconciled(PathCanon::PathTransform const& resolve, std::string_view path)
    {
        return resolve ? resolve(path) : std::string { path };
    }

    /// One argument split into the part that is a path and the part in front of it.
    struct PathPortion
    {
        std::string_view prefix; ///< The flag and its separator; empty for a bare path.
        std::string_view path;   ///< The path the argument carries.
        /// Whatever followed the path inside the same argument, taken from the
        /// matched row's `valueTailSeparator`; empty for every row without one.
        /// It must survive the rewrite unchanged -- for a prefix-map flag it is
        /// the replacement half, and two machines mapping to different
        /// replacements have to compute different keys.
        std::string_view suffix;
    };

    /// Isolate the path an argument carries, if it carries one.
    ///
    /// Spelled once because two callers need exactly this split and neither may
    /// re-derive it: `RelativizeOne` rewrites the path portion, and
    /// `UnkeyableArgument` classifies it. A second copy of "where does an `-I`
    /// end and its value begin" is precisely how the object output came to be
    /// relativized in its separated spelling and not in its fused one.
    ///
    /// Two shapes, in order:
    ///
    /// - **A fused path-valued flag**: `<flag><path>`, e.g. `/IC:\src\inc` and
    ///   `/FoC:\src\build\u.obj`. Every role qualifies, because every one of these
    ///   values is a path on the producing machine. These args are used for the
    ///   KEY only and never to run a compiler, and the layout does not say which
    ///   driver produced them, so every family's rows are offered. A row matched
    ///   against another family's flag costs nothing — MSVC's `-MTd` (the static
    ///   multithreaded runtime) against the GNU `-MT` row is the case to have in
    ///   mind: the tail is not a path under either root, so canonicalization is a
    ///   no-op and the argument comes back byte-for-byte. A *bare* occurrence,
    ///   whose value is the next argument, carries no path of its own and is
    ///   reported as such — that value arrives on its own iteration as a bare path.
    ///   A row whose value carries a TAIL (`-fdebug-prefix-map=<from>=<to>`)
    ///   arrives already split, because `MatchPathValueFlag` reads that off the
    ///   table row rather than leaving each consumer to cut the value itself.
    /// - **A bare path argument**: a source file or a response path.
    ///
    /// What the LAYOUT decides is which introducers may match, and therefore which
    /// arguments are bare paths at all — see IntroducersFor. A `/`-led spelling
    /// under a POSIX layout must reach the bare-path shape, or a checkout rooted at
    /// `/Infra` is mis-split at `/I`; and `-` introduces an option everywhere, so a
    /// `-`-led argument is never a bare path.
    ///
    /// @param arg    The raw argument.
    /// @param layout The layout whose path conventions apply.
    /// @return The isolated path and its prefix, or nullopt when `arg` carries none.
    [[nodiscard]] std::optional<PathPortion> PathPortionOf(std::string_view arg, PathCanon::Layout const& layout)
    {
        auto const introducers = IntroducersFor(layout);
        if (auto const match = MatchPathValueFlag(arg, introducers, DriverFamily::Any);
            match.has_value() && !match->value.empty())
            return PathPortion { .prefix = match->prefix, .path = match->value, .suffix = match->valueTail };

        if (!arg.empty() && !introducers.contains(arg.front()))
            return PathPortion { .prefix = {}, .path = arg, .suffix = {} };

        return std::nullopt;
    }

    /// Relativize one argument against both roots: if it carries a path that lies
    /// under the source root or the build tree, replace that path with its
    /// canonical token; otherwise return the argument unchanged. PathCanon prefers
    /// the longer-matching root, so a build tree nested under the source root
    /// tokenizes to `<BUILDTREE>`.
    ///
    /// An argument that does not tokenize comes back exactly as written, never in
    /// its reconciled spelling: reconciliation exists to make the ROOT TEST
    /// succeed, and rewriting an argument it did not help would change the key for
    /// a path the cache has no opinion about.
    /// @param arg     The raw argument.
    /// @param layout  The source-root / build-tree layout to relativize against.
    /// @param resolve Optional spelling reconciliation for the isolated path.
    /// @return The (possibly) relativized argument.
    [[nodiscard]] std::string RelativizeOne(std::string_view arg,
                                            PathCanon::Layout const& layout,
                                            PathCanon::PathTransform const& resolve)
    {
        auto const portion = PathPortionOf(arg, layout);
        if (!portion.has_value())
            return std::string { arg };

        auto const path = Reconciled(resolve, portion->path);
        auto const canon = PathCanon::Canonicalize(path, layout);
        if (canon == path)
            return std::string { arg };

        auto out = std::string { portion->prefix } + canon;
        out.append(portion->suffix);
        return out;
    }

} // namespace

std::vector<std::string> RelativizeArgs(std::span<std::string const> args,
                                        std::string_view sourceRoot,
                                        std::string_view buildTree,
                                        PathCanon::PathTransform const& resolve)
{
    return RelativizeArgs(
        args,
        PathCanon::Layout { .sourceRoot = std::string { sourceRoot }, .buildTree = std::string { buildTree } },
        resolve);
}

std::vector<std::string> RelativizeArgs(std::span<std::string const> args,
                                        PathCanon::Layout const& layout,
                                        PathCanon::PathTransform const& resolve)
{
    std::string_view const sourceRoot = layout.sourceRoot;
    std::string_view const buildTree = layout.buildTree;
    std::vector<std::string> out;
    out.reserve(args.size() + 1);
    for (auto const& arg: args)
        out.push_back(RelativizeOne(arg, layout, resolve));

    // A source prefix map rewrites a BUILD-TREE path through whichever rule covers it,
    // so `-ffile-prefix-map=<SRCROOT>/=` turns a generated header into `build/gen.hpp` in
    // one checkout and `out/build/x/gen.hpp` in another. Nothing above records where the
    // build tree sits under the source root -- its paths tokenize as `<BUILDTREE>` -- and
    // a `source_location` in such a header reaches no key text, so two layouts would share
    // a key while their objects name different files, relative and therefore invisible to
    // the root-binding scan. Folded in only when such a map is present, so no other key
    // moves; a leading NUL is a byte no argument can carry.
    auto const introducers = IntroducersFor(layout);
    auto const mapsSource = std::ranges::any_of(args, [introducers](std::string const& arg) {
        auto const match = MatchPathValueFlag(arg, introducers, DriverFamily::Any);
        return match.has_value() && match->flag.role == PathValueRole::SourcePrefixMap;
    });
    if (mapsSource)
    {
        PathCanon::Layout const sourceOnly { .sourceRoot = std::string { sourceRoot }, .buildTree = {} };
        auto const position = buildTree.empty() ? std::string {} : PathCanon::Canonicalize(buildTree, sourceOnly);
        // A build tree outside the source root is recorded as THAT and never by its path,
        // which would put the machine's own location back into the key.
        out.push_back(std::format("{}build-tree-under-source-root={}",
                                  '\0',
                                  position == buildTree ? std::string_view { "(outside)" } : std::string_view { position }));
    }
    return out;
}

std::optional<std::string> UnkeyableArgument(std::span<std::string const> args, PathCanon::Layout const& layout)
{
    for (auto const& arg: args)
    {
        auto const portion = PathPortionOf(arg, layout);
        // Reported as the WHOLE argument rather than as the isolated path: it is
        // what an operator has to find on their own command line to act on the
        // refusal, and `/IC:foo` says which flag carries it while `C:foo` does not.
        if (portion.has_value() && IsDriveRelativeUnderNoRoot(portion->path, layout))
            return std::string { arg };
    }
    return std::nullopt;
}

namespace
{
    /// The blanks that may stand in front of a directive, each of which `cl` copies.
    constexpr std::string_view DirectiveBlanks = " \t\f\v";

    /// A line marker taken apart. Views into the line it was read from.
    struct LineMarker
    {
        std::string_view throughLineNumber; ///< The line as written up to the end of its number.
        std::string_view escapedName;       ///< What stands between the quotes, escapes and all.
        std::string_view flags;             ///< What follows the closing quote.
    };

    /// Take a line that opens with a marker apart.
    /// @param line One line without its terminator, or what follows its leading blanks.
    /// @return The marker, or nullopt when the line opens with none.
    [[nodiscard]] std::optional<LineMarker> ParseMarker(std::string_view line)
    {
        auto rest = line;
        if (!rest.starts_with('#'))
            return std::nullopt;
        rest.remove_prefix(1);
        auto const skipBlanks = [&rest] {
            while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
                rest.remove_prefix(1);
        };
        skipBlanks();
        if (rest.starts_with("line") && rest.size() > 4 && (rest[4] == ' ' || rest[4] == '\t'))
        {
            rest.remove_prefix(4);
            skipBlanks();
        }
        auto const digits = rest.substr(0, rest.find_first_not_of("0123456789"));
        if (digits.empty())
            return std::nullopt;
        rest.remove_prefix(digits.size());
        auto const throughLineNumber = line.substr(0, line.size() - rest.size());
        skipBlanks();
        if (!rest.starts_with('"'))
            return std::nullopt;
        // The path is a C string literal: a backslash escapes the next byte, so `\"` does not
        // end it, and MSVC doubles every separator (`c:\\src\\a.cpp`).
        auto at = std::size_t { 1 };
        while (at < rest.size() && rest[at] != '"')
            at += rest[at] == '\\' ? 2 : 1;
        if (at >= rest.size())
            return std::nullopt;
        return LineMarker { .throughLineNumber = throughLineNumber,
                            .escapedName = rest.substr(1, at - 1),
                            .flags = rest.substr(at + 1) };
    }

    /// A marker's name with its root replaced by the root's token and the rest as spelled.
    ///
    /// The tail is the NAME's own rather than `Canonicalize`'s, which folds separators:
    /// `__builtin_FILE()` puts the name into the object as spelled, so `x/a.h` and `x\a.h`
    /// are two objects.
    /// @param escapedName The name between the marker's quotes.
    /// @param layout This machine's roots.
    /// @return The portable name, or nullopt when it lies under no root.
    [[nodiscard]] std::optional<std::string> RootedMarkerName(std::string_view escapedName, PathCanon::Layout const& layout)
    {
        std::string name;
        name.reserve(escapedName.size());
        while (!escapedName.empty())
        {
            if (escapedName.front() == '\\' && escapedName.size() > 1)
                escapedName.remove_prefix(1);
            name.push_back(escapedName.front());
            escapedName.remove_prefix(1);
        }
        auto const token = PathCanon::CanonicalToken(name, layout);
        if (!token.has_value())
            return std::nullopt;
        auto const slash = token->find('/');
        auto const tailSize = token->size() - slash - 1;
        if (tailSize == 0)
            return std::nullopt;
        auto const rootEnd = name.find_last_not_of("\\/", name.size() - tailSize - 1) + 1;
        return std::format("{}{}", std::string_view { *token }.substr(0, slash), std::string_view { name }.substr(rootEnd));
    }

    /// The marker a line carries, reduced to what the key keeps, or nothing when the line is
    /// kept as it is. `KeyedPreprocessedText` says why the two shapes keep different things.
    /// @param line One line without its terminator, which opens outside every literal.
    /// @param layout This machine's roots.
    /// @return The reduced line, or nullopt.
    [[nodiscard]] std::optional<std::string> ReducedMarker(std::string_view line, PathCanon::Layout const& layout)
    {
        auto const indent = line.substr(0, std::min(line.find_first_not_of(DirectiveBlanks), line.size()));
        auto const marker = ParseMarker(line.substr(indent.size()));
        if (!marker.has_value())
            return std::nullopt;
        if (indent.empty())
            return std::format("{}{}", marker->throughLineNumber, marker->flags);
        // `cl` alone prints an indented marker, and it spells one `#line <n> "<path>"`.
        if (!marker->throughLineNumber.starts_with("#line") || !marker->flags.empty())
            return std::nullopt;
        return RootedMarkerName(marker->escapedName, layout).transform([&](std::string const& name) {
            // Unquoted, so that no name a source spells reads the same.
            return std::format("{}{} {}", indent, marker->throughLineNumber, name);
        });
    }

    /// Whether a line of preprocessed text opens in code, or inside a token begun on an
    /// earlier line -- a raw string literal above all, whose lines are program data however
    /// much one looks like a marker.
    ///
    /// It errs towards "inside": text taken for a marker is a wrong hit, a marker taken for
    /// text a miss.
    class TokenTracker
    {
      public:
        /// @return True when the next line opens in code.
        [[nodiscard]] bool InCode() const noexcept
        {
            return _context == Context::Code;
        }

        /// Read one line.
        /// @param line The line without its terminator.
        void Advance(std::string_view line)
        {
            // Nearly every line of megabytes of text: nothing here can outlast its line.
            if (InCode() && !line.contains("R\"") && !line.contains("/*") && !line.ends_with('\\'))
                return;
            do
                line = Step(line);
            while (!line.empty());
        }

      private:
        /// What the text is inside of. Private to this class: neither stored nor sent.
        enum class Context : std::uint8_t
        {
            Code,
            Comment,   ///< `/* ... */`, which only a build passing `-C` leaves in the text.
            Literal,   ///< An ordinary string or character literal, ended by `_closing` or its line.
            RawString, ///< A raw string literal, ended by `_closing` alone.
        };

        /// The encoding prefixes of a raw string literal, its `R` included.
        static constexpr std::array<std::string_view, 5> RawPrefixes { "R", "u8R", "uR", "UR", "LR" };

        /// Read on from the current context.
        /// @param rest What is left of the line.
        /// @return What is left after it.
        [[nodiscard]] std::string_view Step(std::string_view rest)
        {
            switch (_context)
            {
                case Context::Code:
                    return StepCode(rest);
                case Context::Literal:
                    return StepLiteral(rest);
                case Context::Comment:
                case Context::RawString:
                    break;
            }
            auto const end = rest.find(_closing);
            if (end == std::string_view::npos)
                return {};
            _context = Context::Code;
            return rest.substr(end + _closing.size());
        }

        /// Read an ordinary literal to its end, or to the end of its line.
        [[nodiscard]] std::string_view StepLiteral(std::string_view rest)
        {
            auto at = std::size_t { 0 };
            while (at < rest.size() && !rest.substr(at).starts_with(_closing))
                at += rest[at] == '\\' ? 2 : 1;
            // Past the end only when the last byte is a backslash: `cl` prints a spliced line
            // as written, so the literal goes on in the next one.
            if (at > rest.size())
                return {};
            _context = Context::Code;
            return rest.substr(std::min(at + _closing.size(), rest.size()));
        }

        /// Read one token of code.
        [[nodiscard]] std::string_view StepCode(std::string_view rest)
        {
            if (rest.empty() || rest.starts_with("//"))
                return {};
            if (rest.starts_with("/*"))
                return Enter(Context::Comment, "*/", rest.substr(2));
            if (rest.front() == '"' || rest.front() == '\'')
                return Enter(Context::Literal, rest.substr(0, 1), rest.substr(1));
            if (!IsWordByte(rest.front()))
                return rest.substr(1);

            // A number's digit separators open no character literal.
            auto const isNumber = rest.front() >= '0' && rest.front() <= '9';
            auto size = std::size_t { 1 };
            while (size < rest.size()
                   && (IsWordByte(rest[size])
                       || (isNumber && rest[size] == '\'' && size + 1 < rest.size() && IsWordByte(rest[size + 1]))))
                ++size;
            auto const word = rest.substr(0, size);
            rest.remove_prefix(size);
            if (!rest.starts_with('"') || !std::ranges::contains(RawPrefixes, word))
                return rest;
            auto const open = rest.find('(');
            if (open == std::string_view::npos)
                return rest;
            return Enter(Context::RawString, std::format("){}\"", rest.substr(1, open - 1)), rest.substr(open + 1));
        }

        /// @param byte A byte of the text.
        /// @return Whether it can be part of an identifier or a number.
        [[nodiscard]] static constexpr bool IsWordByte(char byte) noexcept
        {
            return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9')
                   || byte == '_' || byte == '$' || static_cast<unsigned char>(byte) >= 0x80;
        }

        /// Enter a token.
        /// @param context What the text is now inside of.
        /// @param closing What ends it.
        /// @param rest What follows its opening.
        /// @return @p rest.
        [[nodiscard]] std::string_view Enter(Context context, std::string_view closing, std::string_view rest)
        {
            _context = context;
            _closing = closing;
            return rest;
        }

        Context _context { Context::Code };
        std::string _closing;
    };
} // namespace

std::optional<std::string> HostCpuKeyItem(std::string_view listing)
{
    // Both drivers print every argument of every command they would run, each one quoted.
    std::vector<std::string_view> tokens;
    auto rest = listing;
    while (true)
    {
        auto const open = rest.find('"');
        if (open == std::string_view::npos)
            break;
        auto close = open + 1;
        while (close < rest.size() && rest[close] != '"')
            close += rest[close] == '\\' ? 2 : 1;
        if (close >= rest.size())
            break;
        tokens.push_back(rest.substr(open + 1, close - open - 1));
        rest.remove_prefix(close + 1);
    }

    // A token kept on its own, and the switches whose VALUE is kept with them.
    constexpr std::string_view KeptPrefix = "-m";
    constexpr std::array<std::string_view, 4> ValuedSwitches { "--param", "-target-cpu", "-tune-cpu", "-target-feature" };
    std::string kept;
    auto at = std::size_t { 0 };
    while (at < tokens.size())
    {
        auto const token = tokens[at];
        if (std::ranges::contains(ValuedSwitches, token) && at + 1 < tokens.size())
        {
            kept.append(std::format("{} {}\n", token, tokens[at + 1]));
            at += 2;
            continue;
        }
        if (token.starts_with(KeptPrefix))
            kept.append(std::format("{}\n", token));
        ++at;
    }
    if (kept.empty())
        return std::nullopt;
    // A leading NUL is a byte no argument can carry, so the item cannot be mistaken for one.
    return std::format("{}host-cpu\n{}", '\0', kept);
}

std::string KeyedPreprocessedText(std::string_view text, PathCanon::Layout const& layout)
{
    std::string out;
    TokenTracker tracker;
    out.reserve(text.size());
    while (!text.empty())
    {
        auto const end = text.find('\n');
        auto const length = end == std::string_view::npos ? text.size() : end + 1;
        auto const line = text.substr(0, length);
        // The terminator (`\n`, or `\r\n`) is kept as written, so only the marker's path moves.
        // `\r\n` ends with `\n` too, so the two tests sum to 2 for it, 1 for a bare `\n`, 0 for none.
        auto const terminatorSize = std::size_t { line.ends_with('\n') } + std::size_t { line.ends_with("\r\n") };
        auto const body = line.substr(0, line.size() - terminatorSize);
        if (auto const reduced = tracker.InCode() ? ReducedMarker(body, layout) : std::nullopt)
        {
            out.append(*reduced);
            out.append(line.substr(body.size()));
        }
        else
        {
            out.append(line);
            tracker.Advance(body);
        }
        text.remove_prefix(length);
    }
    return out;
}

std::string CacheCompilerId(std::string_view banner, std::string_view targetTriple)
{
    if (targetTriple.empty())
        return std::string { banner };
    return std::format("{}\n{}", banner, targetTriple);
}

std::string ComputeKey(KeyInputs const& inputs)
{
    // The schema tag comes first, and bumping it is what makes a format change
    // safe. Nothing else in this key describes how the stored value is framed or
    // canonicalized, so without it a change to either would leave old entries
    // matching new keys and being served under rules they were not written by --
    // a silent mis-serve, which presents as a mysterious hit-rate collapse rather
    // than as a miss. Bumping re-keys the cache instead, so stale entries simply
    // miss and are rewritten. ComputeManifestKey's tag moves in lock-step; see
    // the reason recorded there.
    //
    // v2 added the dependency path set, which is what makes a moved header a
    // different key rather than a hit whose depfile has to be re-checked (see
    // KeyInputs::dependencyPaths).
    //
    // v3 is the digest itself (issue #63). Until it, this was four CRC32C runs
    // over one blob distinguished only by a leading salt byte. CRC is affine over
    // GF(2): with `A` the per-byte state-update operator and `S_i` the state
    // after salt `i`, quarter_i XOR quarter_j is `A^len(blob) * (S_i XOR S_j)` --
    // a function of the blob's LENGTH and of nothing else about it. So matching
    // one quarter forced all four, and a key that was 128 bits wide carried 32
    // bits of strength. Equal length is not an exotic condition, it is the
    // ordinary shape of a source edit (`return 1;` -> `return 2;`), and the
    // consequence was not a miss but an unrelated translation unit's object file
    // served under a zero exit code. Measured before the fix: one distinct XOR
    // value across 2000 random equal-length blobs, and a full 32-hex-char
    // collision after 86,125 of them -- the birthday bound for the 32 bits it
    // really had, against ~10^5 entries a shared team cache reaches.
    //
    // v3 deliberately did NOT move when RelativizeArgs learned to tokenize a
    // FUSED object-output path, even though that changed the key of every
    // Windows build. That reasoning is kept, because it is the case for NOT
    // bumping and it stands on its own: the tag versions this CONSTRUCTION and
    // the rules the stored value is written under, and neither moved -- the
    // golden vector did not move for that change either, nor did the value's
    // framing or canonicalization. What changed was one input, for the builds
    // whose command line carried a machine-specific string it should never have
    // carried. Old entries stayed correct in their own terms; they simply
    // stopped being addressed, missed, and were rewritten. A bump could not be
    // reached from there -- an old key can only become a new key by a build
    // literally passing the text `<BUILDTREE>`, and a `/Fo` path that was
    // already relative canonicalizes to itself and does not move at all --
    // while it WOULD have invalidated every POSIX entry, where nothing changed.
    // Direct mode needed no bump for the same reason and not by luck:
    // ComputeManifestKey takes the relativized args too, so a manifest key moves
    // exactly where an object key does, in lock-step, for exactly the builds
    // affected.
    //
    // v4 is issue #64. A dependency path is now classified by what it RESOLVES to
    // rather than by whether it was spelled absolutely, so a relative one tokenizes
    // or drops where it used to be hashed verbatim.
    //
    // On its own that would not have required a bump, by exactly the argument
    // above: it re-keys only the translation units that reported such a path, and
    // their keys differ by construction, so a pre-fix entry becomes unreachable
    // rather than servable under rules it was not written by. The bump is taken
    // anyway, and the reason is worth stating precisely because it is NOT the
    // lock-step rule this comment used to cite. `manifest-v4` moved separately,
    // ahead of this, when BuildManifest learned to resolve a relative dependency
    // instead of dropping it -- and that direction of the coupling costs nothing,
    // as ComputeManifestKey records: an unreachable manifest is re-recorded on the
    // next compile. So nothing forced `objkey` here.
    //
    // What decides it is that the two tags disagreeing is a state nobody should
    // have to reason about later. A cache holding v4 manifests that point at v3
    // objects is correct today and is one careless edit from not being, and the
    // cost of removing the question is a single cold rebuild. The fused-output
    // re-key above, which needed no bump of its own, rides along in the same
    // invalidation event rather than ever costing a second.
    //
    // v5 is issue #111, and NOTHING here forced it. The manifest half is what the
    // issue is about — a manifest recorded before #104's refusal keeps direct-
    // hitting a drive-relative compile, and only a re-key retires it; see
    // ComputeManifestKey. This key's construction, the value's framing and its
    // canonicalization are all unmoved, and the golden vector below moved for the
    // tag and for nothing else.
    //
    // It is taken because the paragraph above is not a remark about v4, it is the
    // standing rule, and it decides this case the same way: two tags sitting
    // numerically apart is a state nobody should have to reason about later. A
    // cache holding v5 manifests that point at v4 objects is correct today under
    // the one-way lock-step and is one careless edit from not being, and the cost
    // of removing the question is again a single cold rebuild — one that the
    // manifest bump has already committed every user to paying, so the object half
    // rides in that invalidation event rather than ever costing a second.
    //
    // Issue #111 recommends the opposite — bump `manifest` alone, on the ground
    // that re-keying objects invalidates every entry on every platform for a
    // clang-cl-only exposure — and asks for that recommendation to be followed or
    // explicitly overruled here rather than silently ignored. It is overruled. The
    // asymmetry it cites is real but it is an argument about THIS invalidation
    // event, weighed once; the tags-apart hazard is carried by every reader of
    // this file afterwards, and unlike a cold rebuild it does not expire.
    // v6 retires every value stored before #319. A compile node served this wire
    // without canonicalizing a stored value's text regions, so those values carry
    // the producing checkout's absolute paths -- and a consumer replaying them
    // hands its build system dependencies naming a tree it will never edit, which
    // no later build can invalidate. The bytes are wrong rather than merely old,
    // and nothing in a value says which kind it is, so the tag is what makes them
    // unreachable. Bumped rather than sniffed: a reader that tried to tell a
    // poisoned region from a sound one would have to call a path with no
    // `<SRCROOT>` sentinel suspect, and 92 of the 93 paths a trivial translation
    // unit reports are toolchain headers that correctly have none.
    //
    // v7 retires every value stored before root binding (RootBinding.hpp). An object
    // naming its producer's checkout -- a `__FILE__` under direct mode, any
    // `std::source_location` on any path -- was stored under a key every checkout
    // computes, so those entries serve another checkout's paths and nothing in a value
    // says which of them do. This construction is unchanged and the golden vector below
    // moved for the tag alone; what changed is where a STORE puts a root-bound object and
    // what a FETCH does on meeting its marker, and an older entry was written by neither
    // rule. `manifest-v7` moves with it, in the lock-step ComputeManifestKey describes --
    // and for a second reason of its own, since direct mode is where the defect lived.
    //
    // v8 retires every value stored before the dependency root (`PACE_DEPS_DIR`,
    // `PathCanon::Layout::dependencyRoot`). This construction is unchanged and the golden
    // vector moved for the tag alone; what changed is what a value's text regions may carry
    // -- a `<DEPROOT>` span a launcher of this generation localizes and an older one would
    // replay verbatim -- and the root-bound marker's part names, which gained
    // `dependency-root`. Bumped so the two generations never exchange an entry rather than
    // relying on their keys differing, which they do only for units that read a
    // dependency. `manifest-v9` moves with it, in the lock-step ComputeManifestKey records.
    //
    // v9 retires every object a clang WORKER compiled under a `-fmacro-prefix-map`. Its driver
    // discards that flag on preprocessed input, so `__builtin_FILE()` and every
    // `std::source_location` in such an object name the client's ABSOLUTE path, filed under the
    // key a mapped compile uses (`DriverSpec::preprocessedSourceMapCarrier`). The bytes are wrong
    // rather than merely old and nothing in a value says which ones are -- v6's argument. This
    // construction is unchanged and the golden vector moved for the tag alone; `manifest-v10`
    // moves with it, in the lock-step ComputeManifestKey records.
    //
    // v10 is the line structure. `preprocessed` was `-E -P` / `/EP` output, which collapses
    // blank and comment lines, so a comment inserted above a function kept the key while
    // `source_location`, `__builtin_LINE` and the `-g` line tables moved: the edited file was
    // served the object from before the edit (measured end to end: a HIT whose function
    // reported line 2 where the source said 5). It is now `KeyedPreprocessedText` over output
    // that keeps its markers. Every key moves, so the tag moves with them rather than leaving
    // a v9 cache whose entries no current key can reach to be explained later. `manifest-v12`
    // moves with it, in the lock-step ComputeManifestKey records.
    //
    // v11 retires the objects the root-binding scan stored as portable while they named a
    // checkout: a gcc `-fprofile-dir` object, whose `.gcda` path is mangled (#1799), and a
    // coverage object in a format the walk could not lay out or under a base-64 section name
    // (#1797). The fix judges at STORE time, and a hit never stores, so an entry already filed
    // under a portable key would be served to every checkout for good; nothing in a value says
    // which ones are wrong. v7's argument. This construction is unchanged and the golden vector
    // moved for the tag alone; `manifest-v14` moves with it.
    KeyDigest digest { "objkey-v11" };
    digest.Field(inputs.compilerId);
    digest.Field(inputs.preprocessed);
    for (auto const& arg: inputs.relativizedArgs)
        digest.Item(arg);
    for (auto const& path: inputs.dependencyPaths)
        digest.Path(path);
    return digest.ToHex();
}

} // namespace Pace::Cc
