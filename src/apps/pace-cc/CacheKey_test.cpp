// SPDX-License-Identifier: Apache-2.0
#include "CacheKey.hpp"
#include "KeyDigest.hpp"
#include "KeyDigestTestSupport.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <tests/RetiredGenerations.hpp>
#include <tests/Unwrap.hpp>

using namespace Pace::Cc;
using Pace::Cc::Test::DigestQuarters;
using Pace::Cc::Test::SplitMix64;
using Pace::Testing::Generation;
using Pace::Testing::RequireNoRetiredDigest;
using Pace::Testing::Unwrap;

namespace
{
std::vector<std::string> Relativize(std::vector<std::string> const& args,
                                    std::string_view root,
                                    std::string_view buildTree = {})
{
    return RelativizeArgs(std::span<std::string const> { args }, root, buildTree);
}
} // namespace

TEST_CASE("RelativizeArgs reconciles an argument's spelling before testing the roots")
{
    // The argument half of issue #66. A generator can spell an include directory
    // in a form nothing else in the build uses — an 8.3 short component, a `subst`
    // drive — and the launcher's roots are resolved, so without reconciliation the
    // path lies under neither and the checkout location stays in the key.
    auto const dealias = [](std::string_view path) -> std::string {
        constexpr std::string_view Aliased = R"(C:\Users\RUNNER~1\src)";
        constexpr std::string_view Real = R"(C:\Users\runneradmin\src)";
        if (!path.starts_with(Aliased))
            return std::string { path };
        return std::string { Real } + std::string { path.substr(Aliased.size()) };
    };
    std::vector<std::string> const args { R"(/IC:\Users\RUNNER~1\src\inc)", R"(C:\Users\RUNNER~1\src\x.cpp)" };
    std::string_view const root = R"(C:\Users\runneradmin\src)";

    // Without it, both come back exactly as written and neither is portable.
    auto const raw = RelativizeArgs(std::span<std::string const> { args }, root, {});
    CHECK(raw[0] == args[0]);
    CHECK(raw[1] == args[1]);

    auto const out = RelativizeArgs(std::span<std::string const> { args }, root, {}, dealias);
    REQUIRE(out.size() == 2);
    CHECK(out[0] == "/I<SRCROOT>/inc");
    CHECK(out[1] == "<SRCROOT>/x.cpp");
}

TEST_CASE("RelativizeArgs keeps an argument's own spelling when reconciling did not help")
{
    // Reconciliation exists to make the ROOT TEST succeed. An argument it did not
    // place under a root must come back as WRITTEN, not in its reconciled form —
    // otherwise a path the cache has no opinion about changes the key.
    auto const rewriteEverything = [](std::string_view) -> std::string {
        return R"(D:\somewhere\else\x.cpp)";
    };
    std::vector<std::string> const args { R"(C:\elsewhere\x.cpp)", "-DFOO=bar" };
    auto const out = RelativizeArgs(std::span<std::string const> { args }, R"(C:\a\b\src)", {}, rewriteEverything);
    REQUIRE(out.size() == 2);
    CHECK(out[0] == args[0]);
    CHECK(out[1] == "-DFOO=bar"); // an option never reaches the transform at all
}

TEST_CASE("RelativizeArgs tokenizes a source path under the source root")
{
    auto const out = Relativize({ R"(C:\a\b\src\x.cpp)" }, R"(C:\a\b\src)");
    REQUIRE(out.size() == 1);
    CHECK(out[0] == "<SRCROOT>/x.cpp");
}

TEST_CASE("RelativizeArgs tokenizes fused and separate include-dir args")
{
    auto const fused = Relativize({ R"(/IC:\a\b\src\inc)" }, R"(C:\a\b\src)");
    CHECK(fused[0] == "/I<SRCROOT>/inc");

    auto const external = Relativize({ R"(/external:IC:\a\b\src\vendor)" }, R"(C:\a\b\src)");
    CHECK(external[0] == "/external:I<SRCROOT>/vendor");
}

TEST_CASE("RelativizeArgs tokenizes a build-tree include nested under the source root")
{
    // The build tree lives inside the checkout (…\out\build). An include into
    // it must become <BUILDTREE>/… — NOT <SRCROOT>/out/build/… — so the key is
    // stable across checkouts at different roots. This was a real cross-folder
    // caching bug: relativizing only the source root left these absolute.
    auto const out = Relativize(
        { R"(/external:IC:\co\src\out\build\vcpkg_installed\x64\include)" }, R"(C:\co\src)", R"(C:\co\src\out\build)");
    REQUIRE(out.size() == 1);
    CHECK(out[0] == "/external:I<BUILDTREE>/vcpkg_installed/x64/include");
}

TEST_CASE("ComputeKey matches across roots when build-tree includes are present (the cross-folder case)")
{
    auto const dev =
        Relativize({ R"(C:\dev\src\x.cpp)", R"(/external:IC:\dev\src\out\build\vcpkg\include)", R"(/IC:\dev\src\inc)" },
                   R"(C:\dev\src)",
                   R"(C:\dev\src\out\build)");
    auto const ci = Relativize(
        { R"(D:\ci\deep\src\x.cpp)", R"(/external:ID:\ci\deep\src\out\build\vcpkg\include)", R"(/ID:\ci\deep\src\inc)" },
        R"(D:\ci\deep\src)",
        R"(D:\ci\deep\src\out\build)");
    KeyInputs const a { .compilerId = "cl", .preprocessed = "int f();", .relativizedArgs = dev, .dependencyPaths = {} };
    KeyInputs const b { .compilerId = "cl", .preprocessed = "int f();", .relativizedArgs = ci, .dependencyPaths = {} };
    CHECK(ComputeKey(a) == ComputeKey(b));
}

TEST_CASE("RelativizeArgs leaves args outside the source root untouched")
{
    auto const out = Relativize({ "/O2", R"(/IC:\Windows\SDK)" }, R"(C:\a\b\src)");
    CHECK(out[0] == "/O2");
    CHECK(out[1] == R"(/IC:\Windows\SDK)");
}

TEST_CASE("ComputeKey is identical for the same content relativized from different roots")
{
    KeyInputs const fromDev {
        .compilerId = "cl 19.51",
        .preprocessed = "int f(){return 1;}",
        .relativizedArgs = Relativize({ R"(C:\dev\src\x.cpp)", R"(/IC:\dev\src\inc)" }, R"(C:\dev\src)"),
        .dependencyPaths = {},
    };
    KeyInputs const fromCi {
        .compilerId = "cl 19.51",
        .preprocessed = "int f(){return 1;}",
        .relativizedArgs = Relativize({ R"(D:\ci\deep\checkout\src\x.cpp)", R"(/ID:\ci\deep\checkout\src\inc)" },
                                      R"(D:\ci\deep\checkout\src)"),
        .dependencyPaths = {},
    };
    CHECK(ComputeKey(fromDev) == ComputeKey(fromCi));
}

TEST_CASE("ComputeKey differs when the preprocessed content differs")
{
    KeyInputs a { .compilerId = "cl", .preprocessed = "int f(){return 1;}", .relativizedArgs = {}, .dependencyPaths = {} };
    KeyInputs b { .compilerId = "cl", .preprocessed = "int f(){return 2;}", .relativizedArgs = {}, .dependencyPaths = {} };
    CHECK(ComputeKey(a) != ComputeKey(b));
}

TEST_CASE("ComputeKey differs when the compiler identity differs")
{
    KeyInputs a { .compilerId = "cl 19.51", .preprocessed = "x", .relativizedArgs = {}, .dependencyPaths = {} };
    KeyInputs b { .compilerId = "clang-cl 18", .preprocessed = "x", .relativizedArgs = {}, .dependencyPaths = {} };
    CHECK(ComputeKey(a) != ComputeKey(b));
}

TEST_CASE("ComputeKey is a stable 32-hex-char string")
{
    KeyInputs a { .compilerId = "cl", .preprocessed = "hello", .relativizedArgs = { "/c" }, .dependencyPaths = {} };
    auto const k = ComputeKey(a);
    CHECK(k.size() == KeyDigest::HexLength);
    CHECK(k == ComputeKey(a)); // deterministic
}

TEST_CASE("RelativizeArgs tokenizes POSIX absolute paths under either root")
{
    // Regression guard. A leading '/' introduces an option only on Windows; on
    // POSIX it starts an absolute path. Skipping those left the checkout path
    // in the cache key, so two checkouts of identical content at different
    // paths keyed differently and never shared a hit — the exact property this
    // launcher exists to provide.
    std::vector<std::string> const args { "-c", "/home/dev/proj/a.cpp", "-o", "/home/dev/proj/build/a.o" };
    auto const out = RelativizeArgs(args, "/home/dev/proj", "/home/dev/proj/build");

    CHECK(out[1] != "/home/dev/proj/a.cpp"); // rewritten, not passed through
    CHECK_FALSE(out[1].contains("/home/dev"));
    CHECK_FALSE(out[3].contains("/home/dev"));
}

TEST_CASE("Under a Windows layout a leading slash still introduces an option")
{
    // The mirror of the case above, and the reason the decision is made from
    // the layout rather than from the host: MSVC options start with '/', so
    // under a Windows layout they must NOT be mistaken for absolute paths and
    // rewritten. Both directions have to hold on every platform, otherwise the
    // behaviour is only testable on the OS that happens to match.
    std::vector<std::string> const args { "/c", R"(C:\src\proj\a.cpp)", "/Fo", R"(C:\src\proj\build\a.obj)" };
    auto const out = RelativizeArgs(args, R"(C:\src\proj)", R"(C:\src\proj\build)");

    CHECK(out[0] == "/c");    // an option, left alone
    CHECK(out[2] == "/Fo");   // ditto
    CHECK(out[1] != args[1]); // the paths are still tokenized
    CHECK_FALSE(out[1].contains("C:"));
    CHECK_FALSE(out[3].contains("C:"));
}

TEST_CASE("A POSIX checkout whose root starts with /I is not mis-split as an include flag")
{
    // Regression guard. The include-prefix table is scanned before the bare-path
    // branch, so under a POSIX layout `/Infra/proj/a.cpp` used to match the MSVC
    // spelling `/I` and be split into the prefix `/I` plus `nfra/proj/a.cpp` —
    // a fragment under neither root, returned verbatim with the absolute
    // checkout path still in the key. Any root whose first segment begins with
    // a capital I (/Import, /Include) hits this.
    std::vector<std::string> const args { "-c", "/Infra/proj/a.cpp", "-o", "/Infra/proj/build/a.o" };
    auto const out = RelativizeArgs(args, "/Infra/proj", "/Infra/proj/build");

    CHECK(out[1] == "<SRCROOT>/a.cpp");
    CHECK(out[3] == "<BUILDTREE>/a.o");

    // ...and therefore two such checkouts at different roots share a key.
    std::vector<std::string> const other { "-c", "/Infra2/proj/a.cpp", "-o", "/Infra2/proj/build/a.o" };
    CHECK(RelativizeArgs(other, "/Infra2/proj", "/Infra2/proj/build") == out);
}

TEST_CASE("A root whose second byte is a colon is not mistaken for a Windows drive")
{
    // The drive-letter test must require a LETTER before the colon. Keying only
    // off `root[1] == ':'` classified a root like `a:b` as Windows, which turned
    // every leading '/' into an "option" and left absolute paths — and so the
    // checkout location — in the cache key. Only a root whose colon sits at
    // index 1 hits this; a colon deeper in the path was always safe.
    std::vector<std::string> const args { "-c", "/a:b/proj/a.cpp" };
    auto const out = Relativize(args, "a:b", "/a:b/proj");

    // The source path lies under neither root here, but it must still be
    // considered a path rather than skipped as an option.
    CHECK(out[1] == "<BUILDTREE>/a.cpp");
}

TEST_CASE("A drive-letter root spelled with forward slashes is still a Windows layout")
{
    // Pins existing behaviour rather than fixing a bug: this already held, and
    // the point is that it must keep holding now that the predicate moved into
    // PathCanon. CMake hands out `C:/src/proj`, which has no backslash, so a
    // separator-only test would call it POSIX and start rewriting MSVC options
    // as if they were absolute paths.
    std::vector<std::string> const args { "/c", "C:/src/proj/a.cpp" };
    auto const out = Relativize(args, "C:/src/proj");

    CHECK(out[0] == "/c"); // an option, not a path
    CHECK(out[1] == "<SRCROOT>/a.cpp");
}

TEST_CASE("Two POSIX checkouts at different depths relativize identically")
{
    std::vector<std::string> const deep { "-c", "/ci/w/1/s/proj/a.cpp", "-o", "/ci/w/1/s/proj/build/a.o" };
    std::vector<std::string> const shallow { "-c", "/home/a/proj/a.cpp", "-o", "/home/a/proj/build/a.o" };

    auto const fromDeep = RelativizeArgs(deep, "/ci/w/1/s/proj", "/ci/w/1/s/proj/build");
    auto const fromShallow = RelativizeArgs(shallow, "/home/a/proj", "/home/a/proj/build");
    CHECK(fromDeep == fromShallow);

    // ...and therefore produce the same key for identical content.
    KeyInputs const a {
        .compilerId = "g++ 14", .preprocessed = "int main(){}", .relativizedArgs = fromDeep, .dependencyPaths = {}
    };
    KeyInputs const b {
        .compilerId = "g++ 14", .preprocessed = "int main(){}", .relativizedArgs = fromShallow, .dependencyPaths = {}
    };
    CHECK(ComputeKey(a) == ComputeKey(b));
}

TEST_CASE("A different dependency path set is a different key")
{
    // The whole point of issue #56. A header that MOVES without changing a byte
    // leaves the preprocessed text and the arguments identical — line markers are
    // suppressed, so no path reaches either — and until the dependency set was
    // folded in, the key was identical too. The object was still correct and still
    // served; the depfile it came with named a file that no longer exists, and the
    // build never converged.
    KeyInputs before { .compilerId = "g++ 16",
                       .preprocessed = "inline int answer(){return 42;}",
                       .relativizedArgs = { "-c", "<SRCROOT>/t.cpp" },
                       .dependencyPaths = { "<SRCROOT>/inc/old/Hdr.hpp" } };
    KeyInputs after = before;
    after.dependencyPaths = { "<SRCROOT>/inc/new/Hdr.hpp" };

    CHECK(ComputeKey(before) != ComputeKey(after));
}

TEST_CASE("The dependency set is hashed as a list, not concatenated into the args")
{
    // The two lists are adjacent and both hold path-shaped strings, so without a
    // separator of its own a dependency could be read as a trailing argument and
    // two genuinely different compiles would collide.
    KeyInputs const asArg {
        .compilerId = "g++ 16", .preprocessed = "x", .relativizedArgs = { "-c", "<SRCROOT>/a.hpp" }, .dependencyPaths = {}
    };
    KeyInputs const asDependency {
        .compilerId = "g++ 16", .preprocessed = "x", .relativizedArgs = { "-c" }, .dependencyPaths = { "<SRCROOT>/a.hpp" }
    };

    CHECK(ComputeKey(asArg) != ComputeKey(asDependency));
}

TEST_CASE("An empty dependency set still keys stably")
{
    // A probe that reports nothing must not be fatal: the launcher keys with an
    // empty set rather than refusing to cache, so a driver we cannot get
    // dependencies out of still gets a working (if move-blind) cache.
    KeyInputs const inputs { .compilerId = "g++ 16",
                             .preprocessed = "int main(){}",
                             .relativizedArgs = { "-c", "<SRCROOT>/a.cpp" },
                             .dependencyPaths = {} };

    CHECK(ComputeKey(inputs) == ComputeKey(inputs));
    CHECK(ComputeKey(inputs).size() == KeyDigest::HexLength);
}

// --- issue #63: the key must actually be as wide as it looks -----------------
//
// The two cases below are the regression cover for a construction that produced
// a 32-hex-char key carrying 32 bits of strength. It took four CRC32C digests of
// one blob, distinguished only by a leading salt byte. CRC is affine over GF(2),
// so with `A` the per-byte state-update operator and `S_i` the state after salt
// `i`, quarter_i XOR quarter_j is `A^len(blob) * (S_i XOR S_j)` — a value that
// depends on the blob's LENGTH and on nothing else about it. Matching one quarter
// therefore forced all four, and a collision served an unrelated translation
// unit's object file under a zero exit code.

TEST_CASE("The quarters of a key vary independently for equal-length inputs")
{
    // The direct expression of the defect, and deterministic: no seed luck, no
    // birthday search. Under the salted-CRC construction every one of the six
    // pairwise XORs took exactly ONE value across any number of equal-length
    // inputs.
    //
    // EQUAL LENGTH IS THE WHOLE POINT OF THIS CASE. The broken construction's
    // XOR does vary once the lengths differ — that is precisely what `A^len`
    // means — so relaxing these inputs to varying-length text would leave a test
    // that passes against the bug it exists to catch.
    constexpr std::size_t Samples = 64;

    SplitMix64 source { 63 };
    std::array<std::set<std::uint32_t>, 6> pairwiseXors;
    for ([[maybe_unused]] auto const sample: std::views::iota(std::size_t { 0 }, Samples))
    {
        KeyInputs const inputs {
            .compilerId = "cc-1.0", .preprocessed = source.NextFixedWidthText(), .relativizedArgs = {}, .dependencyPaths = {}
        };
        auto const quarters = DigestQuarters(ComputeKey(inputs));

        std::size_t pair = 0;
        for (auto const i: std::views::iota(std::size_t { 0 }, quarters.size()))
            for (auto const j: std::views::iota(i + 1, quarters.size()))
                pairwiseXors[pair++].insert(quarters[i] ^ quarters[j]);
    }

    for (auto const index: std::views::iota(std::size_t { 0 }, pairwiseXors.size()))
    {
        INFO("quarter pair index " << index);
        CHECK(pairwiseXors[index].size() == Samples);
    }
}

TEST_CASE("Equal-length key inputs survive a birthday-sized collision search")
{
    // What the defect actually cost: a full 32-hex-char key collision between two
    // unrelated translation units, which is a wrong object served with a zero
    // exit code rather than a miss.
    //
    // The sample count is measured, not guessed. With this seed and this input
    // shape the salted-CRC construction produced its first full-key collision at
    // sample index 86,125 — the birthday bound for the 32 bits it really had —
    // so 100,000 makes the pre-fix failure deterministic rather than likely.
    // Against a real 128-bit digest this can never fire: the same bound sits at
    // ~2^64 samples.
    constexpr std::size_t Samples = 100'000;

    SplitMix64 source { 63 };
    std::unordered_set<std::string> keys;
    keys.reserve(Samples);
    for ([[maybe_unused]] auto const sample: std::views::iota(std::size_t { 0 }, Samples))
    {
        KeyInputs const inputs {
            .compilerId = "cc-1.0", .preprocessed = source.NextFixedWidthText(), .relativizedArgs = {}, .dependencyPaths = {}
        };
        keys.insert(ComputeKey(inputs));
    }

    CHECK(keys.size() == Samples);
}

TEST_CASE("ComputeKey's value is pinned, so changing the construction is deliberate")
{
    // A pin. Correctness of the digest underneath is what MurmurHash3_test.cpp's
    // SMHasher verification value covers; what this adds is that the value has
    // not moved since the construction was reviewed.
    //
    // It is a little stronger than the usual golden, which can only ever say
    // "unchanged since someone pasted it": this vector was independently
    // reproduced from the MurmurHash3 specification and the grammar below --
    // kind byte, big-endian u64 length, bytes, per piece -- by a separate
    // implementation. So it pins the whole chain, tag placement and field order
    // and separator kinds and rendering included, not just the digest.
    //
    // That is exactly the job. Every input to this key -- the schema tag, the
    // field order, the separator bytes, the digest, its rendering -- is a thing
    // whose change re-keys every cached object on every machine sharing the
    // cache, and none of them announces itself.
    //
    // IF THIS FAILS, the key construction changed. That is a schema change:
    //   1. bump `objkey-v*` in CacheKey.cpp AND `manifest-v*` in
    //      DirectManifest.cpp, in lock-step -- a manifest stores the object key
    //      by value and its own key never sees the object-key schema, so direct
    //      mode would keep resolving to entries written under the old rules;
    //   2. add the tag you are leaving to `Retired` below. Its digest is what the
    //      NEW construction yields for these inputs under the OLD tag -- which is
    //      NOT, in general, the vector you are about to replace. The two coincide
    //      only when a bump changes nothing but the tag, as v4 -> v5 did; pasting
    //      the outgoing vector after a construction change records a digest this
    //      build can no longer produce, and the row then forbids nothing while
    //      `RequireNoRetiredDigest` still reports the table as populated;
    //   3. only then update this vector.
    // Updating the vector alone leaves old entries matching new keys and being
    // served under rules they were not written by, which is the silent mis-serve
    // the tag exists to prevent -- it presents as a hit-rate collapse, not a miss.
    KeyInputs const inputs { .compilerId = "g++ (GCC) 16.0.0",
                             .preprocessed = "int main() { return 0; }\n",
                             .relativizedArgs = { "-c", "-O2", "<SRCROOT>/src/main.cpp" },
                             .dependencyPaths = { "<SRCROOT>/inc/a.hpp", "<SRCROOT>/inc/b.hpp" } };

    // Computed ONCE and asserted twice. Both assertions have to be about the same
    // key or the second says nothing: the rows below are digests of these exact
    // `inputs`, so a second `ComputeKey(...)` call is a place for the two to come
    // to disagree about what was hashed, and the retirement check would go vacuous
    // in the one edit it exists to catch.
    auto const key = ComputeKey(inputs);
    CHECK(key == "c4af28e014025b81400ec1164b812f98");

    // What the vector alone cannot say: that the tag has not been put BACK. See
    // Generation -- reverting the tag and re-pasting the vector is one edit
    // two hunks apart and leaves the suite green, so each generation this key space
    // has retired is required to stay unreachable in its own right.
    constexpr auto Retired = std::to_array<Generation<std::string_view>>({
        { .key = "objkey-v3", .digest = "65a330c5e6541bf33b2682d642717669" },
        { .key = "objkey-v4", .digest = "a38a64d1e6e4c72f555c7e97ba26bd16" },
        { .key = "objkey-v5", .digest = "b89cce126e819bbb6868c7a6065e01cb" },
        // The v6 -> v7 bump changed nothing but the tag, so this is the outgoing vector.
        { .key = "objkey-v6", .digest = "e7d074ee4bda35d76e6bf65eba71e7b1" },
        // The v7 -> v8 bump (the dependency root) changed nothing but the tag either.
        { .key = "objkey-v7", .digest = "7323057f60d9ffaca969b16ef293ceaa" },
        // The v8 -> v9 bump (a clang worker's dropped macro map) changed nothing but the tag.
        { .key = "objkey-v8", .digest = "e86dc84efc6cb5de598620cc334f4ee7" },
        // The v9 -> v10 bump (the line structure) moved what `preprocessed` holds, not how it is
        // folded, so this is the outgoing vector.
        { .key = "objkey-v9", .digest = "ccb841c6012c541ddf44ebaefe48132b" },
        // The v10 -> v11 bump (root-bound objects stored as portable) changed nothing but the tag.
        { .key = "objkey-v10", .digest = "0fc3b62f1f1ddc380c8517b715d4f018" },
    });
    RequireNoRetiredDigest<std::string_view>(key, Retired);
}

TEST_CASE("Field contents cannot be shifted across a field boundary")
{
    // The framing had to be length-prefixed rather than separator-terminated,
    // and this is the case that forces it. Terminating a value with a byte that
    // can occur INSIDE a value is not a framing at all: while `Field` wrote
    // `value` followed by NUL, these two inputs produced byte-identical blobs
    // and therefore the same key.
    //
    // That is the same silent mis-serve as issue #63 -- two unrelated
    // translation units sharing a cache entry, served with a zero exit code --
    // reached by a different route, and it was reachable rather than
    // theoretical: preprocessed text can carry a raw NUL, and a build system can
    // pass an argument containing 0x01.
    //
    // It is fixed here rather than filed because v3 re-keys the whole cache
    // anyway, so the invalidation is already paid; discovering it later would
    // have cost a v4 for a defect of the class this very change exists to close.
    KeyInputs const shifted {
        .compilerId = std::string { "cc\0d", 4 }, .preprocessed = "x", .relativizedArgs = {}, .dependencyPaths = {}
    };
    KeyInputs const other {
        .compilerId = "cc", .preprocessed = std::string { "d\0x", 3 }, .relativizedArgs = {}, .dependencyPaths = {}
    };

    CHECK(ComputeKey(shifted) != ComputeKey(other));

    // The same shift across the argument and dependency lists, whose separators
    // were 0x01 and 0x02.
    KeyInputs const argSplit {
        .compilerId = "cc", .preprocessed = "x", .relativizedArgs = { std::string { "-a\x01-b", 5 } }, .dependencyPaths = {}
    };
    KeyInputs const argWhole {
        .compilerId = "cc", .preprocessed = "x", .relativizedArgs = { "-a", "-b" }, .dependencyPaths = {}
    };
    CHECK(ComputeKey(argSplit) != ComputeKey(argWhole));

    // And a value must not digest the same when it is fed as a different KIND of
    // piece: an argument and a dependency path are adjacent lists of
    // path-shaped strings.
    KeyInputs const asArg {
        .compilerId = "cc", .preprocessed = "x", .relativizedArgs = { "<SRCROOT>/a.hpp" }, .dependencyPaths = {}
    };
    KeyInputs const asPath {
        .compilerId = "cc", .preprocessed = "x", .relativizedArgs = {}, .dependencyPaths = { "<SRCROOT>/a.hpp" }
    };
    CHECK(ComputeKey(asArg) != ComputeKey(asPath));
}

// --- the object output must be relativized in EITHER spelling ----------------

TEST_CASE("RelativizeArgs tokenizes a fused object-output path on both drivers")
{
    // Regression guard. The separated spellings (`/Fo <path>`, `-o <path>`) reach
    // the bare-path branch, because the value is then an argument of its own — so
    // they were relativized, and the case above ("a leading slash still introduces
    // an option") passed while the fused form was broken. The fused ones went
    // through the flag table, which listed the include-dir prefixes and nothing
    // else, so `/Fo<abs>` came back verbatim with the producing machine's object
    // path still in it.
    //
    // Every build system that drives MSVC writes the fused form, so on Windows
    // this was not an edge case: it was the shape of every compile, and two
    // checkouts at different roots could never share an entry.
    auto const msvc = Relativize({ R"(/FoD:\s\deep\a\b\build\u.obj)" }, R"(D:\s\deep\a\b\src)", R"(D:\s\deep\a\b\build)");
    CHECK(msvc[0] == "/Fo<BUILDTREE>/u.obj");

    auto const gnu = Relativize({ "-o/home/dev/proj/build/u.o" }, "/home/dev/proj", "/home/dev/proj/build");
    CHECK(gnu[0] == "-o<BUILDTREE>/u.o");
}

TEST_CASE("The fused and separated object-output spellings relativize to the same value")
{
    // The property the two tables could not keep: which spelling the build system
    // chose is not a fact about the compilation, so it must not change what the
    // key sees of the object path.
    auto const fused = Relativize({ R"(/FoC:\src\proj\build\a.obj)" }, R"(C:\src\proj)", R"(C:\src\proj\build)");
    auto const separated = Relativize({ "/Fo", R"(C:\src\proj\build\a.obj)" }, R"(C:\src\proj)", R"(C:\src\proj\build)");

    REQUIRE(separated.size() == 2);
    CHECK(fused[0] == "/Fo" + separated[1]);
}

TEST_CASE("A fused object output does not keep two Windows checkouts from sharing a key")
{
    // What the defect actually cost, stated as the property the launcher exists
    // to provide. This is the MSVC mirror of "Two POSIX checkouts at different
    // depths relativize identically", and it failed on every Windows build:
    // `/Fo` carries an absolute path under the build tree, so the deep and the
    // shallow checkout hashed different argument lists for identical content.
    std::vector<std::string> const deep { "/nologo",
                                          "/c",
                                          "/showIncludes",
                                          R"(/FoD:\s\deep\a\b\build\u.obj)",
                                          R"(/ID:\s\deep\a\b\src\inc)",
                                          R"(D:\s\deep\a\b\src\u.cpp)" };
    std::vector<std::string> const shallow { "/nologo",           "/c",
                                             "/showIncludes",     R"(/FoC:\w\build\u.obj)",
                                             R"(/IC:\w\src\inc)", R"(C:\w\src\u.cpp)" };

    auto const fromDeep = RelativizeArgs(deep, R"(D:\s\deep\a\b\src)", R"(D:\s\deep\a\b\build)");
    auto const fromShallow = RelativizeArgs(shallow, R"(C:\w\src)", R"(C:\w\build)");
    CHECK(fromDeep == fromShallow);

    KeyInputs const a {
        .compilerId = "cl 19.51", .preprocessed = "int g(){return 1;}", .relativizedArgs = fromDeep, .dependencyPaths = {}
    };
    KeyInputs const b {
        .compilerId = "cl 19.51", .preprocessed = "int g(){return 1;}", .relativizedArgs = fromShallow, .dependencyPaths = {}
    };
    CHECK(ComputeKey(a) == ComputeKey(b));
}

TEST_CASE("A fused value joined through a separator keeps its separator")
{
    // `-MF=dep.d` is the same flag as `-MFdep.d`; the separator belongs to the
    // flag, not to the path, so it must survive the rewrite rather than be
    // canonicalized as part of the value or dropped from the argument.
    auto const out = Relativize({ "-MF=/home/dev/proj/build/a.d" }, "/home/dev/proj", "/home/dev/proj/build");
    CHECK(out[0] == "-MF=<BUILDTREE>/a.d");
}

TEST_CASE("A relative object output is left exactly as the build system spelled it")
{
    // The complement, and the reason this change re-keys only the builds it has
    // to: a path under neither root canonicalizes to itself, so the argument
    // comes back byte-for-byte and its key does not move.
    auto const msvc = Relativize({ R"(/Fobuild\u.obj)" }, R"(C:\src\proj)", R"(C:\src\proj\build)");
    CHECK(msvc[0] == R"(/Fobuild\u.obj)");

    auto const gnu = Relativize({ "-obuild/u.o" }, "/home/dev/proj", "/home/dev/proj/build");
    CHECK(gnu[0] == "-obuild/u.o");
}

TEST_CASE("UnkeyableArgument refuses a drive-relative path that no root can tokenize")
{
    // Issue #104. `C:foo` resolves against drive C's own current directory, which
    // no cache entry records — so the key filter drops it as toolchain and the
    // replay guard skips it, and a header moved inside it is neither re-keyed nor
    // noticed. The command line is where that is caught before direct mode can
    // serve a manifest an older launcher recorded under the old rules.
    Pace::PathCanon::Layout const windows { .sourceRoot = R"(C:\src\proj)", .buildTree = R"(C:\src\proj\build)" };
    auto const refuse = [&windows](std::vector<std::string> const& args) {
        return UnkeyableArgument(std::span<std::string const> { args }, windows);
    };

    // Fused, in both introducer spellings an MSVC driver accepts. Reported as the
    // whole argument: `/IC:foo` says which flag carries it, `C:foo` does not.
    CHECK(refuse({ "/nologo", R"(/IC:foo)" }) == std::optional<std::string> { R"(/IC:foo)" });
    CHECK(refuse({ R"(-IC:foo\bar)" }) == std::optional<std::string> { R"(-IC:foo\bar)" });

    // Separated: the value is an argument of its own and is reached as a bare path.
    CHECK(refuse({ "/I", R"(C:foo)" }) == std::optional<std::string> { R"(C:foo)" });

    // A bare drive-relative source, which is the other way such a path reaches a
    // driver: a quoted include resolves against the includer's directory, so every
    // header of a drive-relative TU is reported drive-relative too.
    CHECK(refuse({ "/c", R"(C:foo\u.cpp)" }) == std::optional<std::string> { R"(C:foo\u.cpp)" });

    // A bare drive specifier IS the drive's current directory, so it is the
    // degenerate spelling of the same thing rather than a root.
    CHECK(refuse({ "/I", "C:" }) == std::optional<std::string> { "C:" });

    // Every role, not just IncludeDir: filtering by role would be a second list to
    // keep complete, and over-refusing costs only a lost cache.
    CHECK(refuse({ R"(/FoC:foo\u.obj)" }) == std::optional<std::string> { R"(/FoC:foo\u.obj)" });

    // The first one, so an operator is pointed at a single argument to fix.
    CHECK(refuse({ R"(/IC:one)", R"(/IC:two)" }) == std::optional<std::string> { R"(/IC:one)" });
}

TEST_CASE("UnkeyableArgument leaves every path a root can place alone")
{
    Pace::PathCanon::Layout const windows { .sourceRoot = R"(C:\src\proj)", .buildTree = R"(C:\src\proj\build)" };
    auto const refuse = [&windows](std::vector<std::string> const& args) {
        return UnkeyableArgument(std::span<std::string const> { args }, windows);
    };

    // Absolute under a root: the ordinary case, tokenized and keyed.
    CHECK(refuse({ R"(/IC:\src\proj\inc)", R"(C:\src\proj\u.cpp)" }) == std::nullopt);

    // Absolute under NEITHER root. Also neither keyed nor guarded — it is dropped
    // as toolchain and skipped by the same guard — but that is the deliberate
    // toolchain trade the compiler identity covers, not this defect. Refusing it
    // would refuse every compile that reaches a system header.
    CHECK(refuse({ R"(/IC:\Program Files\LLVM\include)" }) == std::nullopt);

    // Relative: resolves against the compile's working directory, which is also
    // the launcher's, so it names the same file on any machine running this build.
    CHECK(refuse({ R"(/Iinc)", R"(src\u.cpp)", R"(/Fobuild\u.obj)" }) == std::nullopt);

    // Not paths at all. `-DX=C:foo` matches no PathValueFlags() row and leads with
    // an introducer, so it is never read as a bare path.
    CHECK(refuse({ "/O2", "/std:c++20", "-Wall", R"(-DX=C:foo)" }) == std::nullopt);
}

TEST_CASE("UnkeyableArgument keeps a drive-relative ROOT working")
{
    // The case that makes this a root test rather than an anchor test. Under a
    // drive-relative root the path canonicalizes to a token that is portable
    // exactly because the consumer substitutes its own root — refusing on the
    // anchor alone would silently un-key a whole layout that works today.
    Pace::PathCanon::Layout const driveRelative { .sourceRoot = R"(C:src\proj)", .buildTree = R"(C:src\proj\build)" };
    std::vector<std::string> const under { R"(/IC:src\proj\inc)", R"(C:src\proj\u.cpp)" };
    CHECK(UnkeyableArgument(std::span<std::string const> { under }, driveRelative) == std::nullopt);

    // And the same layout still refuses one its roots cannot place.
    std::vector<std::string> const outside { R"(/IC:elsewhere\inc)" };
    CHECK(UnkeyableArgument(std::span<std::string const> { outside }, driveRelative)
          == std::optional<std::string> { R"(/IC:elsewhere\inc)" });
}

TEST_CASE("UnkeyableArgument is inert under a POSIX layout")
{
    // `C:foo` is an ordinary relative file name on POSIX — AnchorForLayout says so,
    // and the rule is decided by the LAYOUT and never by the host, so a Windows
    // host must reach the same answer. A `/`-led argument is a path there, not an
    // option, which is why the introducers are the layout's too.
    Pace::PathCanon::Layout const posix { .sourceRoot = "/home/dev/proj", .buildTree = "/home/dev/proj/build" };
    std::vector<std::string> const args { "-IC:foo", "C:foo/u.cpp", "/usr/include/x.h", "-I/Infra/inc" };
    CHECK(UnkeyableArgument(std::span<std::string const> { args }, posix) == std::nullopt);
}

// --- the compiler identity a key is built on --------------------------------

TEST_CASE("A driver with no target to state keys exactly as it always did")
{
    // `cl`, `gcc` and an unknown driver cannot be asked what they generate for, so
    // they state nothing -- and an empty answer must leave the identity BYTE
    // IDENTICAL rather than appending an empty field. Every cache entry those
    // drivers have ever written stays reachable; only the drivers that gained an
    // identity are re-keyed.
    CHECK(CacheCompilerId("g++ (GCC) 14.2.0", /*targetTriple=*/ {}) == "g++ (GCC) 14.2.0");
    CHECK(CacheCompilerId("cl", /*targetTriple=*/ {}) == "cl");
}

TEST_CASE("Two MSVC installs beside one clang-cl are two compiler identities")
{
    // The defect this closes. One `clang-cl.exe` prints one banner, so the banner
    // alone cannot tell the two apart -- while clang derives
    // `-fms-compatibility-version` from whichever MSVC it found and gates
    // version-specific code generation on it.
    constexpr std::string_view Banner = "clang version 22.1.3";

    auto const developerPrompt = CacheCompilerId(Banner, "x86_64-pc-windows-msvc19.51.36252");
    auto const service = CacheCompilerId(Banner, "x86_64-pc-windows-msvc19.33.0");

    CHECK(developerPrompt != service);
    // And neither is the bare banner, or they would collide with entries written
    // before either had an identity.
    CHECK(developerPrompt != std::string { Banner });
    CHECK(service != std::string { Banner });
}

TEST_CASE("The banner and the target are framed, not concatenated")
{
    // Bare concatenation is not a framing: ("ab", "c") and ("a", "bc") would produce
    // one string and therefore one key, so a banner that gained a character where a
    // triple lost one would key alike. The separator is a newline because neither
    // half can contain one -- a banner is a single line by construction and a triple
    // is letters, digits, dots, underscores and dashes.
    CHECK(CacheCompilerId("ab", "c-c") != CacheCompilerId("a", "bc-c"));
    CHECK(CacheCompilerId("clang", "x86_64-pc-linux-gnu") != CacheCompilerId("clangx86_64-pc-linux-gnu", {}));
}

TEST_CASE("The target reaches the object key, so two code generators do not share an entry")
{
    // Everything else held equal: the same driver, the same preprocessed text, the
    // same arguments and the same dependency set. Measured, and this is why the
    // preprocessed text cannot be relied on to carry the difference: two
    // compatibility versions preprocess a TU including <cstdio> to BYTE-IDENTICAL
    // output, because `_MSC_VER` need not survive into it.
    auto keyFor = [](std::string_view triple) {
        return ComputeKey(KeyInputs { .compilerId = CacheCompilerId("clang version 22.1.3", triple),
                                      .preprocessed = "int f(){return 1;}",
                                      .relativizedArgs = { "/O2", "/std:c++17" },
                                      .dependencyPaths = { "<root>/a.hpp" } });
    };

    CHECK(keyFor("x86_64-pc-windows-msvc19.51.36252") != keyFor("x86_64-pc-windows-msvc19.33.0"));
    // A cross-architecture pair is the same hazard reached the other way: one clang
    // version string, two object formats.
    CHECK(keyFor("x86_64-pc-linux-gnu") != keyFor("aarch64-pc-linux-gnu"));
    // And the same target still keys the same, or nothing would ever hit.
    CHECK(keyFor("x86_64-pc-linux-gnu") == keyFor("x86_64-pc-linux-gnu"));
}

TEST_CASE("A prefix-map flag's root is relativized, so two checkouts still share one key")
{
    // Issue #203, and the assertion is the whole shape the fix takes. The
    // compiler embeds where it was built; `-fdebug-prefix-map` is how it is told
    // not to. But the flag names the producing checkout's absolute root BY
    // CONSTRUCTION -- that is what it is for -- so an argument nothing
    // relativized would put that root into every key and cost exactly the
    // cross-checkout sharing the flag was added to preserve.
    //
    // Measured before the row existed: `RelativizeArgs` returned
    // `-fdebug-prefix-map=/home/ci/checkout-aaa=/pace/src` byte-for-byte.
    // So the fix would have read as a fix, produced correct objects, and turned
    // every cross-checkout hit into a miss -- silently, because a miss is what a
    // cold cache looks like too.
    auto keyFor = [](std::string_view root, std::string_view replacement) {
        std::vector<std::string> args { "-g", "-c" };
        if (!replacement.empty())
            args.emplace_back(std::string { "-fdebug-prefix-map=" } + std::string { root } + "="
                              + std::string { replacement });
        args.emplace_back(std::string { root } + "/tu.cpp");
        return ComputeKey(KeyInputs { .compilerId = "g++ (GCC) 15.2.0",
                                      // Identical across both checkouts: line markers are suppressed, and
                                      // this TU expands no `__FILE__`. A TU that DOES expand it carries the
                                      // difference in this very field, so THIS key tells the two checkouts
                                      // apart -- and only this one. The direct-mode manifest key never sees
                                      // the expansion, and `std::source_location` is filled in by the
                                      // compiler after preprocessing, so it reaches no key at all. Those are
                                      // caught from the OBJECT instead: see RootBinding.hpp.
                                      .preprocessed = "namespace demo{int Add(int a,int b)noexcept{return a+b;}}",
                                      .relativizedArgs = Relativize(args, root),
                                      .dependencyPaths = {} });
    };
    constexpr std::string_view RootA = "/home/ci/checkout-aaa";
    constexpr std::string_view RootB = "/home/ci/checkout-bbb";
    constexpr std::string_view Shared = "/pace/src";

    // The flag itself relativizes: the root becomes the canonical token and the
    // replacement half survives verbatim.
    auto const mapped =
        Relativize({ std::string { "-fdebug-prefix-map=" } + std::string { RootA } + "=" + std::string { Shared } }, RootA);
    REQUIRE(mapped.size() == 1);
    // The token carries a trailing separator, which is `PathCanon::Canonicalize`
    // answering for a bare root rather than anything this row does. It is
    // harmless and it is asserted rather than trimmed: this text only ever
    // reaches the KEY -- the compiler is handed the argument as the build system
    // wrote it -- so what matters is that it is identical on every machine, and
    // trimming it would be a second spelling of one root for no reader.
    CHECK(mapped[0] == "-fdebug-prefix-map=<SRCROOT>/=/pace/src");

    // Two checkouts mapping to the same replacement produce objects that are
    // byte-identical (measured on g++ and clang++; see the rulebook), so they
    // must produce one key. This is the assertion that is red without the row.
    CHECK(keyFor(RootA, Shared) == keyFor(RootB, Shared));

    // Two checkouts mapping to DIFFERENT replacements produce objects that are
    // not, so they must not. Nothing rewrites the replacement half, which is what
    // makes the key enforce "the mapping must be identical on every machine
    // sharing the cache" rather than leaving it as advice.
    CHECK(keyFor(RootA, Shared) != keyFor(RootB, "/somewhere/else"));

    // And a build that passes no mapping is a different command line, not a
    // default, so it shares with neither.
    CHECK(keyFor(RootA, {}) != keyFor(RootA, Shared));

    // What is deliberately NOT asserted, so nobody adds it later believing it was
    // an omission: that two checkouts passing NO mapping key apart. They do not --
    // that is #489, and it is measured, reproduced and knowingly left standing.
    // Closing it means folding the compile location into the key, which costs
    // cross-checkout sharing on every `cl` compile and on every unmapped POSIX
    // one; the project chose the sharing and the mapping instead. The residue is
    // COFF, where no mapping exists, and it is written down in
    // `.agent/rules/compile-cache.md` rather than left to be rediscovered here.
    CHECK(keyFor(RootA, {}) == keyFor(RootB, {}));
}

TEST_CASE("A -march=native is keyed by the CPU the driver resolves it to, and by nothing else")
{
    // #1688: the argument names no CPU, so two machines passing it shared an object built for
    // one of them. The driver's `-###` listing names the CPU; only its target-shaping tokens
    // are keyed, so the paths in it (which differ per machine) do not split the key.
    auto const gcc = [](std::string_view cpu, std::string_view feature, std::string_view prefix) {
        return std::format(
            " \"{0}/libexec/gcc/x86_64-pc-linux-gnu/16/cc1plus\" \"-quiet\" \"{0}/src/a.cpp\" "
            "\"-march={1}\" \"-m{2}\" \"--param\" \"l1-cache-size=32\" \"-mtune={1}\" \"-o\" \"/tmp/cc1.s\"\n",
            prefix,
            cpu,
            feature);
    };
    auto const znver4 = HostCpuKeyItem(gcc("znver4", "avx512f", "/usr"));
    auto const skylake = HostCpuKeyItem(gcc("skylake", "no-avx512f", "/usr"));
    REQUIRE(znver4.has_value());
    REQUIRE(skylake.has_value());
    auto const& znver4Key = Unwrap(znver4);
    CHECK(znver4Key != Unwrap(skylake));
    // The same CPU under another install prefix and another temporary name is one key.
    CHECK(znver4 == HostCpuKeyItem(gcc("znver4", "avx512f", "/opt/gcc-16")));
    CHECK(znver4Key.contains("-march=znver4\n"));
    CHECK(znver4Key.contains("--param l1-cache-size=32\n"));
    CHECK_FALSE(znver4Key.contains("/usr"));

    // clang names its CPU and features as values of `-cc1` switches.
    auto const clang = [](std::string_view cpu, std::string_view feature) {
        return std::format(" \"/usr/bin/clang-22\" \"-cc1\" \"-triple\" \"x86_64-pc-linux-gnu\" \"-target-cpu\" \"{}\" "
                           "\"-target-feature\" \"{}\" \"-tune-cpu\" \"generic\"\n",
                           cpu,
                           feature);
    };
    auto const clangZen = HostCpuKeyItem(clang("znver4", "+avx512f"));
    REQUIRE(clangZen.has_value());
    auto const& clangZenKey = Unwrap(clangZen);
    CHECK(clangZenKey.contains("-target-cpu znver4\n"));
    CHECK(clangZenKey.contains("-target-feature +avx512f\n"));
    CHECK(clangZen != HostCpuKeyItem(clang("znver4", "-avx512f")));

    // A listing naming no target is no answer, and the compile is then not cached.
    CHECK_FALSE(HostCpuKeyItem("clang: error: no such file or directory: 'a.cpp'\n").has_value());
    CHECK_FALSE(HostCpuKeyItem("").has_value());
}

TEST_CASE("The keyed text keeps every marker's line and drops its path")
{
    // `-E -P` collapsed blank and comment lines, so a comment inserted above a function left
    // the key unchanged while `source_location`, `__builtin_LINE` and the `-g` line tables
    // moved -- measured on g++ and clang++, one key and two objects. The probe keeps its
    // markers now and the key keeps their line numbers; the paths, which differ per checkout,
    // go.
    SECTION("GNU markers, flags kept, every other byte untouched")
    {
        std::string const in = "# 0 \"/home/a/src/t.cpp\"\n"
                               "# 1 \"/usr/include/c++/16/vector\" 1 3\n"
                               "#pragma GCC diagnostic push\n"
                               "int f() { return 1; }\n"
                               "# 12 \"/home/a/src/t.cpp\" 2\n";
        CHECK(KeyedPreprocessedText(in, {})
              == "# 0\n"
                 "# 1 1 3\n"
                 "#pragma GCC diagnostic push\n"
                 "int f() { return 1; }\n"
                 "# 12 2\n");
    }
    SECTION("MSVC #line, doubled separators and CRLF")
    {
        std::string const in = "#line 1 \"c:\\\\src\\\\t.cpp\"\r\nint g();\r\n#line 40 \"c:\\\\src\\\\t.cpp\"\r\n";
        CHECK(KeyedPreprocessedText(in, {}) == "#line 1\r\nint g();\r\n#line 40\r\n");
    }
    SECTION("an escaped quote does not end the path")
    {
        CHECK(KeyedPreprocessedText("# 3 \"/w/odd\\\"name.h\" 1\n", {}) == "# 3 1\n");
    }
    SECTION("what is not a marker stays verbatim")
    {
        for (std::string_view const line: { "#pragma once\n",
                                            "# not a marker\n",
                                            "#line x \"a\"\n",
                                            "# 7 unquoted\n",
                                            "# 7 \"unterminated\n",
                                            "#define X 1\n",
                                            "  # 5 \"/a\"\n" })
        {
            INFO(line);
            CHECK(KeyedPreprocessedText(line, {}) == line);
        }
    }

    // The property, stated on its own: two checkouts' markers agree, and a moved line does not.
    auto const at = [](std::string_view root, int line) {
        return KeyedPreprocessedText(std::format("# {} \"{}/src/t.cpp\"\nint h();\n", line, root), {});
    };
    CHECK(at("/home/alice/work/fc", 5) == at("/srv/bob/deeper/fc", 5));
    CHECK(at("/home/alice/work/fc", 5) != at("/home/alice/work/fc", 8));
}

TEST_CASE("An indented directive's marker does not put the checkout in the key")
{
    // `cl` copies the blanks in front of a directive in front of the marker it prints for it, so
    // `    #include "h.h"` is announced by `    #line 1 "C:\\a\\src\\h.h"`. Only a marker at column
    // zero was recognised, and the checkout's path stayed in the key: measured on cl 19.44 and
    // 19.51, every unit with an indented `#include` or `#line` missed in a second checkout.
    auto const at = [](std::string_view checkout, std::string_view text) {
        Pace::PathCanon::Layout const layout { .sourceRoot = std::format("C:\\{}", checkout),
                                               .buildTree = std::format("C:\\{}\\build", checkout) };
        std::string spelled { text };
        auto found = spelled.find('@');
        while (found != std::string::npos)
        {
            spelled.replace(found, 1, std::format("C:\\\\{}", checkout));
            found = spelled.find('@');
        }
        return KeyedPreprocessedText(spelled, layout);
    };

    SECTION("two checkouts agree, whatever blanks precede the marker")
    {
        for (std::string_view const blanks: { "    ", "\t", " \t ", "\f", "\v" })
        {
            INFO("blanks of size " << blanks.size());
            auto const text = std::format("#line 1 \"@\\\\src\\\\t.cpp\"\r\n{}#line 1 \"@\\\\src\\\\h.h\"\r\nint h();\r\n"
                                          "#line 2 \"@\\\\src\\\\t.cpp\"\r\n",
                                          blanks);
            CHECK(at("a", text) == at("deeper-b", text));
            CHECK(at("a", text)
                  == std::format("#line 1\r\n{}#line 1 <SRCROOT>\\src\\h.h\r\nint h();\r\n#line 2\r\n", blanks));
        }
        CHECK(at("a", "  #line 7 \"@\\\\build\\\\gen.h\"\n") == "  #line 7 <BUILDTREE>\\gen.h\n");
    }
    SECTION("the line number and the name below the root still decide")
    {
        auto const base = at("a", "  #line 7 \"@\\\\src\\\\x\\\\h.h\"\n");
        CHECK(base != at("a", "  #line 8 \"@\\\\src\\\\x\\\\h.h\"\n"));
        // `__builtin_FILE()` puts the name into the object after the preprocessor has run, as spelled.
        CHECK(base != at("a", "  #line 7 \"@\\\\src\\\\y\\\\h.h\"\n"));
        CHECK(base != at("a", "  #line 7 \"@\\\\src\\\\x/h.h\"\n"));
        CHECK(base != at("a", "  #line 7 \"<SRCROOT>\\\\src\\\\x\\\\h.h\"\n"));
    }
    SECTION("a name under no root is kept verbatim")
    {
        for (std::string_view const line: { "  #line 7 \"gen.y\"\n",
                                            "  #line 7 \"C:\\\\a-sibling\\\\h.h\"\n",
                                            "  #line 7 \"C:\\\\a\\\\h.h\n",
                                            "  #line 7 \"C:\\\\a\\\\h.h\" trailing\n",
                                            "  # 7 \"C:\\\\a\\\\h.h\"\n",
                                            "  #define X \"C:\\\\a\\\\h.h\"\n",
                                            "x #line 7 \"C:\\\\a\\\\h.h\"\n" })
        {
            INFO(line);
            CHECK(at("a", line) == line);
        }
    }
}

TEST_CASE("Text inside a raw string literal is never read as a line marker")
{
    // The bytes of a raw string are program data. Read as a marker, `#line 5 "x1"` lost its name,
    // and a source whose string said "x2" was served the object holding "x1" -- measured on cl.
    Pace::PathCanon::Layout const layout { .sourceRoot = "C:\\a", .buildTree = {} };
    auto const keyed = [&layout](std::string_view text) {
        return KeyedPreprocessedText(text, layout);
    };

    SECTION("kept byte for byte, and the marker after the literal is reduced again")
    {
        for (std::string_view const opening: { "R\"(", "u8R\"(", "LR\"(", "uR\"(", "UR\"(" })
        {
            INFO(opening);
            auto const literal = std::format("auto s = {}\n"
                                             "#line 5 \"C:\\\\a\\\\x\"\n"
                                             "  #line 5 \"C:\\\\a\\\\x\"\r\n"
                                             "# 5 \"/a/x\" 1\n"
                                             ")\";\n",
                                             opening);
            CHECK(keyed(literal + "  #line 9 \"C:\\\\a\\\\h.h\"\n") == literal + "  #line 9 <SRCROOT>\\h.h\n");
        }
    }
    SECTION("only the literal's own delimiter ends it")
    {
        std::string_view constexpr Literal = "auto s = R\"q()\"\n#line 5 \"x\"\n)\" )qq\"\n#line 6 \"x\"\n)q\";\n";
        CHECK(keyed(std::format("{}#line 7 \"x\"\n", Literal)) == std::format("{}#line 7\n", Literal));
    }
    SECTION("two literals on one line, the second left open")
    {
        std::string_view constexpr Literal = "f(R\"(a)\", R\"(\n#line 5 \"x\"\n)\");\n";
        CHECK(keyed(Literal) == Literal);
    }
    SECTION("what only looks like an opening leaves the next marker a marker")
    {
        // A marker mistaken for text costs every checkout its hit, for the rest of the unit.
        for (std::string_view const line: { "auto s = \"R\\\"(\";\n",
                                            "auto s = \"a\" \"R\" \"(\";\n",
                                            "auto c = '\"'; auto d = \"R\";\n",
                                            "auto s = FOOR\"(\";\n",
                                            "auto n = 1'000; auto s = \"x R\";\n",
                                            "auto s = \"/*\";\n",
                                            "// don't R\"(\n",
                                            "/* R\"( */ int a;\n",
                                            "/* open\n R\"(\n*/\n",
                                            "asm it's R\"(\n" })
        {
            INFO(line);
            CHECK(keyed(std::format("{}#line 5 \"x\"\n", line)) == std::format("{}#line 5\n", line));
        }
    }
    SECTION("an apostrophe that separates digits opens no literal")
    {
        std::string_view constexpr Literal = "f(1'000, R\"(\n#line 5 \"x\"\n)\");\n";
        CHECK(keyed(Literal) == Literal);
    }
    SECTION("an ordinary literal continued over a spliced line is text too")
    {
        // `cl` prints the splice as written, so the next line opens inside the literal.
        std::string_view constexpr Literal = "auto s = \"ab\\\n#line 5 \"_x \"c\";\n";
        CHECK(keyed(Literal) == Literal);
        CHECK(keyed("auto s = \"ab\\\r\n#line 5 \"_x \"c\";\r\n") == "auto s = \"ab\\\r\n#line 5 \"_x \"c\";\r\n");
    }
}

TEST_CASE("A source prefix map's root is relativized, and the build tree's place under it is keyed")
{
    // Catch2's own CMake passes `-ffile-prefix-map=<checkout>/=` on every compile, so its
    // objects name no checkout. Unrecognised, the flag reached the key verbatim and no two
    // checkouts of Catch2 ever shared an object: measured, 0 of 107 hits from a second
    // folder, and 107 of 107 once the row existed -- each served object byte-identical to
    // that folder's own uncached compile.
    auto const keyFor = [](std::string_view root, std::string_view build, std::string_view replacement) {
        std::vector<std::string> const args {
            "-O2", std::format("-ffile-prefix-map={}/={}", root, replacement), "-c", std::format("{}/src/tu.cpp", root)
        };
        return ComputeKey(KeyInputs { .compilerId = "g++ (GCC) 15.2.0",
                                      .preprocessed = R"(const char* f(){return "src/tu.cpp";})",
                                      .relativizedArgs = Relativize(args, root, build),
                                      .dependencyPaths = {} });
    };
    constexpr std::string_view RootA = "/home/alice/work/catch2";
    constexpr std::string_view RootB = "/srv/bob/deeper/catch2-copy";

    auto const mapped = Relativize({ std::format("-fmacro-prefix-map={}/=", RootA) }, RootA, std::format("{}/build", RootA));
    REQUIRE_FALSE(mapped.empty());
    CHECK(mapped.front() == "-fmacro-prefix-map=<SRCROOT>/=");

    // Two checkouts, the same mapping, the build tree in the same place: one key. This is
    // the assertion that is red without the rows.
    CHECK(keyFor(RootA, std::format("{}/build", RootA), "") == keyFor(RootB, std::format("{}/build", RootB), ""));

    // The replacement half stays literal, exactly as `-fdebug-prefix-map`'s does.
    CHECK(keyFor(RootA, std::format("{}/build", RootA), "") != keyFor(RootB, std::format("{}/build", RootB), "x/"));

    // The map rewrites a generated header under the build tree to `build/gen.hpp` in one
    // checkout and `out/build/r/gen.hpp` in the other, and a `source_location` there reaches
    // no key text. So where the build tree sits under the source root separates the keys,
    // and a tree outside it is recorded as outside, never by its path.
    CHECK(keyFor(RootA, std::format("{}/build", RootA), "") != keyFor(RootB, std::format("{}/out/build/r", RootB), ""));
    CHECK(keyFor(RootA, "/scratch/a-build", "") == keyFor(RootB, "/elsewhere/b-build", ""));
    CHECK(keyFor(RootA, "/scratch/a-build", "") != keyFor(RootA, std::format("{}/build", RootA), ""));

    // And a line with no source map keys exactly as it did -- the layout item is not
    // appended, so no other build's key moved.
    std::vector<std::string> const plain { "-O2", "-c", std::format("{}/src/tu.cpp", RootA) };
    CHECK(Relativize(plain, RootA, std::format("{}/build", RootA)).size() == plain.size());
}

TEST_CASE("The MSVC-family path maps key their root portably, and their replacement literally (#1757)")
{
    // `/pathmap:<root>=X:\src` (cl) and the clang-cl pass-through maps keyed verbatim, root
    // included: measured by the reporter on pace-cc 0.6.0 and 0.8.0, 0 % hits from a second
    // checkout with the map on, against ~53 % without it.
    constexpr std::string_view RootA = R"(C:\Users\alice\work\proj)";
    constexpr std::string_view RootB = R"(D:\ci\agent-7\deeper\proj-copy)";
    // The build tree sits at `<root>\build` unless a case says otherwise.
    auto const keyFor = [](std::string_view map,
                           std::string_view root,
                           std::string_view to,
                           std::string_view buildUnderRoot = "build") {
        auto const build = std::format(R"({}\{})", root, buildUnderRoot);
        std::vector<std::string> const args { "/O2",
                                              "/experimental:deterministic",
                                              std::format("{}{}={}", map, root, to),
                                              "/c",
                                              std::format(R"({}\src\tu.cpp)", root) };
        return ComputeKey(KeyInputs { .compilerId = "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36260 for x64",
                                      .preprocessed = R"(const char* f(){return "X:\\src\\src\\tu.cpp";})",
                                      .relativizedArgs = Relativize(args, root, build),
                                      .dependencyPaths = {} });
    };
    for (std::string_view const map: { "/pathmap:",
                                       "-pathmap:",
                                       "/clang:-ffile-prefix-map=",
                                       "-clang:-ffile-prefix-map=",
                                       "/clang:-fmacro-prefix-map=",
                                       "-clang:-fmacro-prefix-map=",
                                       "/clang:-fdebug-prefix-map=",
                                       "-clang:-fdebug-prefix-map=" })
    {
        INFO("map " << map);
        auto const relativized = Relativize({ std::format(R"({}{}\src=X:\src)", map, RootA) }, RootA);
        // A source map also appends the build tree's position, so the argument is the FIRST item.
        REQUIRE_FALSE(relativized.empty());
        CHECK(relativized.front() == std::format(R"({}<SRCROOT>/src=X:\src)", map));

        // Two checkouts, one mapping, the build tree in the same place: one key. Red without the rows.
        auto const a = keyFor(map, RootA, R"(X:\src)");
        CHECK(a == keyFor(map, RootB, R"(X:\src)"));
        // The replacement stays literal: two machines mapping to different places key apart.
        CHECK(a != keyFor(map, RootB, R"(Y:\elsewhere)"));
    }

    // A SOURCE map makes where the build tree sits under the root part of the key, as the GNU
    // rows do; `/pathmap` rewrites `__FILE__` (under `/experimental:deterministic`), so it is one.
    CHECK(keyFor("/pathmap:", RootA, R"(X:\src)") != keyFor("/pathmap:", RootB, R"(X:\src)", R"(out\build\x)"));
}

TEST_CASE("A prefix-map value with no replacement is relativized rather than refused")
{
    // `-fdebug-prefix-map=/abs` is malformed and the driver will say so. The
    // launcher must not be the one reporting it: it relativizes what it can and
    // lets the compile fail with the compiler's own diagnostic, which is the
    // message an operator can act on.
    auto const out = Relativize({ std::string { "-fdebug-prefix-map=/home/ci/checkout-aaa" } }, "/home/ci/checkout-aaa");
    REQUIRE(out.size() == 1);
    CHECK(out[0] == "-fdebug-prefix-map=<SRCROOT>/");

    // The split follows GCC, which cuts at the LAST separator, so `<from>` may
    // carry one and `<to>` may not. Here that makes the isolated `<from>`
    // `/home/ci/checkout-aaa=/a`, which is not under the root -- `IsSegmentPrefix`
    // needs a separator after it, not an `=` -- so the argument comes back
    // unchanged.
    //
    // Clang cuts at the FIRST separator instead (measured with a directory named
    // `a=b`), so for a root that itself contains one the launcher isolates a
    // different half than clang uses. What that costs is a MISS: the head lies
    // under no root either way, the argument is unchanged, and two checkouts key
    // apart. It is asserted here so the disagreement is recorded rather than
    // rediscovered, and so nobody "fixes" the split to the other driver without
    // seeing that both directions are wrong for one of them.
    auto const withEquals =
        Relativize({ std::string { "-fdebug-prefix-map=/home/ci/checkout-aaa=/a=b" } }, "/home/ci/checkout-aaa");
    REQUIRE(withEquals.size() == 1);
    CHECK(withEquals[0] == "-fdebug-prefix-map=/home/ci/checkout-aaa=/a=b");
}
