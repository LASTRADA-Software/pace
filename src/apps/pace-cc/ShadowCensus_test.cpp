// SPDX-License-Identifier: Apache-2.0
#include "ShadowCensus.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace Pace;
using namespace Pace::Cc;

namespace
{

using Paths = std::vector<std::string>;

/// A disk made of the files a case names. A directory exists when some file lies under it, and
/// `Names` answers a directory's immediate children. Paths are compared exactly as given, so a
/// case writes them in the census's own fold (`/`-separated; lower case on a Windows layout).
class FakeDisk final: public IDirectoryListing
{
  public:
    explicit FakeDisk(std::set<std::string> files):
        _files { std::move(files) }
    {
    }

    void Add(std::string file)
    {
        _files.insert(std::move(file));
    }

    [[nodiscard]] std::optional<std::vector<std::string>> Names(std::string const& directory) const override
    {
        ++_listings;
        std::set<std::string> names;
        auto const prefix = directory.ends_with('/') ? directory : directory + '/';
        for (auto const& file: _files)
        {
            if (!file.starts_with(prefix))
                continue;
            auto const rest = std::string_view { file }.substr(prefix.size());
            names.emplace(rest.substr(0, rest.find('/')));
        }
        if (names.empty())
            return std::nullopt;
        return std::vector<std::string> { names.begin(), names.end() };
    }

    [[nodiscard]] int Listings() const noexcept
    {
        return _listings;
    }

  private:
    std::set<std::string> _files;
    mutable int _listings = 0;
};

// The layout of #1754's reproduction: one checkout, two include directories, `inc0` in front.
PathCanon::Layout const Windows { .sourceRoot = "c:/work/src", .buildTree = "c:/work/build" };
Paths const SearchPath { "c:/work/src/inc0", "c:/work/src/inc" };
Paths const Recorded { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp" };
// What the #1754 cases probe with `__has_include`: nothing.
Paths const NoProbes {};

[[nodiscard]] FakeDisk ReproDisk()
{
    return FakeDisk { { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp", "c:/work/src/inc0/.keep" } };
}

} // namespace

TEST_CASE("A header created in an earlier include directory changes the census", "[shadow-census][1754]")
{
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk);

    disk.Add("c:/work/src/inc0/a.hpp");
    auto const now = ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk);

    CHECK(now != recorded);
    CHECK(std::ranges::contains(now, std::string { "<SRCROOT>/inc0/a.hpp" }));
}

TEST_CASE("A header created beside the includer changes the census", "[shadow-census][1754]")
{
    // `#include "a.hpp"` searches the includer's own directory first, so `src/a.hpp` shadows
    // `src/inc/a.hpp` without being on any include path.
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk);

    disk.Add("c:/work/src/a.hpp");
    CHECK(ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk) != recorded);
}

TEST_CASE("An unrelated new file leaves the census unchanged", "[shadow-census][1754]")
{
    // The precision half: a census over every file name would refuse every manifest whose
    // directory gained a `.cpp`, which is most of them during active development.
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk);

    disk.Add("c:/work/src/inc0/b.hpp");
    disk.Add("c:/work/src/other.cpp");
    CHECK(ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk) == recorded);
}

TEST_CASE("A same-named file that already existed is recorded and does not refuse", "[shadow-census][1754]")
{
    // It existed when the compiler chose `inc/a.hpp`, so it is not in front of it -- or the
    // compiler would have read it. Recording it is what keeps the manifest valid.
    FakeDisk const disk {
        { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp", "c:/work/src/inc0/.keep", "c:/work/build/gen/a.hpp" }
    };
    Paths const searchPath { "c:/work/src/inc0", "c:/work/src/inc", "c:/work/build/gen" };
    auto const recorded = ShadowCensus(Recorded, NoProbes, searchPath, Windows, disk);
    CHECK(recorded == Paths { "<BUILDTREE>/gen/a.hpp" });
    CHECK(ShadowCensus(Recorded, NoProbes, searchPath, Windows, disk) == recorded);
}

TEST_CASE("A shadow of a nested spelling is seen", "[shadow-census][1754]")
{
    // `#include "detail/x.hpp"` found under `inc` has the tail `detail/x.hpp`, and its shadow is a
    // whole new subdirectory of `inc0`.
    Paths const recorded { "c:/work/src/main.cpp", "c:/work/src/inc/detail/x.hpp" };
    FakeDisk disk { { "c:/work/src/main.cpp", "c:/work/src/inc/detail/x.hpp", "c:/work/src/inc0/.keep" } };
    auto const before = ShadowCensus(recorded, NoProbes, SearchPath, Windows, disk);

    disk.Add("c:/work/src/inc0/detail/x.hpp");
    CHECK(ShadowCensus(recorded, NoProbes, SearchPath, Windows, disk) != before);
}

TEST_CASE("A Windows layout compares case-insensitively", "[shadow-census][1754]")
{
    // The compiler's spelling and the layout's differ in case on Windows; the census must not
    // read that as a different header, or every hit would be refused.
    Paths const mixedCase { "C:/Work/Src/Main.cpp", "C:/Work/Src/Inc/A.hpp" };
    auto disk = ReproDisk();
    CHECK(ShadowCensus(mixedCase, NoProbes, SearchPath, Windows, disk)
          == ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk));

    disk.Add("c:/work/src/inc0/a.hpp");
    CHECK_FALSE(ShadowCensus(mixedCase, NoProbes, SearchPath, Windows, disk).empty());
}

TEST_CASE("A compiler's own install is not searched for shadows", "[shadow-census][1754]")
{
    // Its contents move only with the compiler, which the toolchain stamp keys -- and listing an
    // SDK directory on every direct hit is a cost with nothing to find.
    FakeDisk disk {
        { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp", "c:/program files (x86)/windows kits/10/include/um/a.hpp" }
    };
    Paths const searchPath { "c:/program files (x86)/windows kits/10/include/um", "c:/work/src/inc" };
    CHECK(ShadowCensus(Recorded, NoProbes, searchPath, Windows, disk).empty());
}

TEST_CASE("Each directory is listed once however many tails it is asked about", "[shadow-census]")
{
    Paths const recorded {
        "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp", "c:/work/src/inc/b.hpp", "c:/work/src/inc/c.hpp"
    };
    FakeDisk const disk {
        { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp", "c:/work/src/inc/b.hpp", "c:/work/src/inc/c.hpp" }
    };
    (void) ShadowCensus(recorded, NoProbes, SearchPath, Windows, disk);
    // src, src/inc, src/inc0 -- and nothing listed twice.
    CHECK(disk.Listings() <= 3);
}

// ---------------------------------------------------------------------------
// HeaderSearchDirectories

namespace
{
/// @p paths with every separator spelled `/`. A Windows layout resolves into backslashes on a
/// Windows host and keeps the forward slashes on a POSIX one (`ResolveAgainst` joins with the
/// host's arithmetic), and which DIRECTORIES were found is the property under test, never the
/// separator the host chose for them.
[[nodiscard]] Paths Slashed(Paths paths)
{
    for (auto& path: paths)
        std::ranges::replace(path, '\\', '/');
    return paths;
}
} // namespace

TEST_CASE("Include directories are read in every spelling, separated or fused", "[shadow-census]")
{
    Paths const args { "/nologo", "/Ic:/work/src/inc0", "/I", "c:/work/src/inc", "/external:Ic:/work/ext", "/c", "a.cpp" };
    CHECK(Slashed(HeaderSearchDirectories(args, DriverFamily::Msvc, "c:/work/build", Windows, {}))
          == Paths { "c:/work/src/inc0", "c:/work/src/inc", "c:/work/ext" });
}

TEST_CASE("The include-search environment adds its directories", "[shadow-census][1756]")
{
    Paths const environment { "INCLUDE=c:/sdk/one;c:/sdk/two" };
    CHECK(
        Slashed(HeaderSearchDirectories(Paths { "/c", "a.cpp" }, DriverFamily::Msvc, "c:/work/build", Windows, environment))
        == Paths { "c:/sdk/one", "c:/sdk/two" });
}

TEST_CASE("A GNU path list splits on colons", "[shadow-census]")
{
    PathCanon::Layout const posix { .sourceRoot = "/work/src", .buildTree = "/work/build" };
    Paths const environment { "CPATH=/opt/a/include:/opt/b/include" };
    CHECK(HeaderSearchDirectories(Paths { "-c", "a.cpp" }, DriverFamily::Gnu, "/work/build", posix, environment)
          == Paths { "/opt/a/include", "/opt/b/include" });
}

// --- #1755: a header the sources only ASKED about -------------------------------------------------

TEST_CASE("A literal __has_include operand is collected, quoted or angled, with or without _next", "[shadow-census][1755]")
{
    auto const probes = ScanIncludeProbes("#if __has_include(\"opt.hpp\")\n"
                                          "#elif __has_include ( <sys/feature.h> )\n"
                                          "#elif __has_include_next(<stdatomic.h>)\n"
                                          "#elif __has_include(\"detail\\win.h\")\n"
                                          "#endif\n");
    CHECK(probes.tails == Paths { "opt.hpp", "sys/feature.h", "stdatomic.h", "detail/win.h" });
    CHECK_FALSE(probes.unresolved);
}

TEST_CASE("Asking whether __has_include exists probes no header", "[shadow-census][1755]")
{
    // The control for the refusal below: every one of these names the operator and none has an
    // operand, so a scan that treated the bare name as unreadable would refuse a manifest for
    // every file carrying the customary feature test.
    auto const probes = ScanIncludeProbes("#ifdef __has_include\n"
                                          "#if defined(__has_include) && defined __has_include\n"
                                          "#if my__has_include(x) || __has_include_nextish(y)\n");
    CHECK(probes.tails.empty());
    CHECK_FALSE(probes.unresolved);
}

TEST_CASE("A #define of __has_include itself is a definition, not a probe", "[shadow-census][1755]")
{
    // Apple's `sys/cdefs.h`, a recorded header on every macOS compile, carries exactly this
    // fallback. Read as a probe with the operand `x`, it refused a manifest for every translation
    // unit there -- found by `dist-compile-e2e` on macOS, not by any case in this file.
    auto const fallback = ScanIncludeProbes("#ifndef __has_include\n"
                                            "#define __has_include(x) 0\n"
                                            "  # \t define\t__has_include_next(x) 0\n"
                                            "#endif\n"
                                            "#if __has_include(<ptrcheck.h>)\n"
                                            "#endif\n");
    CHECK(fallback.tails == Paths { "ptrcheck.h" });
    CHECK_FALSE(fallback.unresolved);

    // The control: a `#define` of ANOTHER name whose body probes a parameter is the wrapper the
    // case below refuses, and so is a probe that merely follows the word `define` in a comment.
    CHECK(ScanIncludeProbes("#define HAS(x) __has_include(x)\n").unresolved);
    CHECK(ScanIncludeProbes("// we define __has_include(x) below\n").unresolved);
    CHECK(ScanIncludeProbes("#if 1\n#define X 1\n#endif\n#if __has_include(Y)\n").unresolved);
}

TEST_CASE("An operand that is not a header name leaves the probes unresolved", "[shadow-census][1755]")
{
    // What a text scan cannot list. Each alone, so a scan reading only one of them is caught.
    CHECK(ScanIncludeProbes("#define HAS(x) __has_include(x)\n").unresolved);
    CHECK(ScanIncludeProbes("#if __has_include(CONFIG_HEADER)\n").unresolved);
    CHECK(ScanIncludeProbes("#if __has_include(\"unterminated.h)\n#endif\n").unresolved);
    CHECK(ScanIncludeProbes("#if __has_include(<unterminated.h\n>)\n").unresolved);
    CHECK(ScanIncludeProbes("#if __has_include(\"/usr/include/x.h\")\n").unresolved);
    CHECK(ScanIncludeProbes("#if __has_include(\"C:/sdk/x.h\")\n").unresolved);
    CHECK(ScanIncludeProbes("#if __has_include(\"\")\n").unresolved);

    // And the literal beside an unreadable one is still collected.
    auto const mixed = ScanIncludeProbes("#if __has_include(<a.h>) && __has_include(B)\n");
    CHECK(mixed.unresolved);
    CHECK(mixed.tails == Paths { "a.h" });
}

TEST_CASE("A probe spliced across lines is read as one", "[shadow-census][1755]")
{
    auto const probes = ScanIncludeProbes("#if __has_include \\\n ( \\\r\n \"opt.hpp\")\n");
    CHECK(probes.tails == Paths { "opt.hpp" });
    CHECK_FALSE(probes.unresolved);
}

TEST_CASE("A comment between __has_include and its parenthesis hides no probe", "[shadow-census][1755]")
{
    auto const probes = ScanIncludeProbes("#if __has_include/**/(\"a.hpp\")\n"
                                          "#if __has_include /* one */ /* two\n lines */ (<b.hpp>)\n");
    CHECK(probes.tails == Paths { "a.hpp", "b.hpp" });
    CHECK_FALSE(probes.unresolved);

    // A comment where the operand should start leaves an operand this scan does not read.
    CHECK(ScanIncludeProbes("#if __has_include( /* which */ \"a.hpp\")\n").unresolved);

    // The control: a comment after a name that asks about no header changes nothing.
    auto const asked = ScanIncludeProbes("#ifdef __has_include /* C++17 */\n#endif\n");
    CHECK(asked.tails.empty());
    CHECK_FALSE(asked.unresolved);
}

TEST_CASE("A splice inside the name __has_include hides no probe", "[shadow-census][1755]")
{
    auto const probes = ScanIncludeProbes("#if __has_\\\ninclude(\"a.hpp\")\n"
                                          "#if __has_include_\\\r\nnext(<b.hpp>)\n");
    CHECK(probes.tails == Paths { "a.hpp", "b.hpp" });
    CHECK_FALSE(probes.unresolved);

    // The control: a backslash that splices nothing stays, and is the path separator it was.
    CHECK(ScanIncludeProbes("#if __has_include(\"sub\\opt.hpp\")\n").tails == Paths { "sub/opt.hpp" });
}

TEST_CASE("__has_include handed to another macro leaves the probes unresolved", "[shadow-census][1755]")
{
    // zstd's `xxhash.h` carries this line; every later `XXH_HAS_INCLUDE(<x.h>)` is a probe the
    // scan cannot recognise by name.
    CHECK(ScanIncludeProbes("#  define XXH_HAS_INCLUDE __has_include\n").unresolved);
    CHECK(ScanIncludeProbes("#define HAS \\\n  __has_include_next\n").unresolved);

    // The controls: the operator's own definition, and a name outside any `#define`.
    auto const asked = ScanIncludeProbes("#define __has_include(x) 0\n"
                                         "#if defined(__has_include) && defined __has_include\n"
                                         "// HAS is __has_include\n");
    CHECK(asked.tails.empty());
    CHECK_FALSE(asked.unresolved);
}

TEST_CASE("A file holding a NUL leaves the probes unresolved", "[shadow-census][1755]")
{
    // UTF-16, which `cl` reads: `__has_include` with a NUL after every letter matches no scan.
    using namespace std::string_view_literals;
    CHECK(ScanIncludeProbes("\xFF\xFE#\0i\0f\0 \0_\0_\0h\0a\0s\0"sv).unresolved);
    CHECK_FALSE(ScanIncludeProbes("#if 1\n#endif\n"sv).unresolved);
}

TEST_CASE("A probe that climbs past a POSIX root stays at the root", "[shadow-census][1755]")
{
    PathCanon::Layout const posix { .sourceRoot = "/work/src", .buildTree = "/work/build" };
    Paths const recordedFiles { "/work/src/main.cpp" };
    Paths const search { "/work/src" };
    Paths const probed { "../../../opt.hpp" };
    FakeDisk disk { { "/work/src/main.cpp" } };
    auto const recorded = ShadowCensus(recordedFiles, probed, search, posix, disk);

    // The control: `/work/opt.hpp` is where a join that keeps one component would look.
    disk.Add("/work/opt.hpp");
    CHECK(ShadowCensus(recordedFiles, probed, search, posix, disk) == recorded);

    disk.Add("/opt.hpp");
    auto const now = ShadowCensus(recordedFiles, probed, search, posix, disk);
    CHECK(now != recorded);
    CHECK(std::ranges::contains(now, std::string { "/opt.hpp" }));
}

TEST_CASE("A probe that climbs in a UNC directory keeps the server and the share", "[shadow-census][1755]")
{
    Paths const search { "//server/share/inc" };
    Paths const probed { "../../../opt.hpp" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, search, Windows, disk);

    // The control: `/server/opt.hpp` is where a join that drops the anchor would look.
    disk.Add("/server/opt.hpp");
    CHECK(ShadowCensus(Recorded, probed, search, Windows, disk) == recorded);

    disk.Add("//server/share/opt.hpp");
    auto const now = ShadowCensus(Recorded, probed, search, Windows, disk);
    CHECK(now != recorded);
    CHECK(std::ranges::contains(now, std::string { "//server/share/opt.hpp" }));
}

TEST_CASE("A probed header that appears changes the census", "[shadow-census][1755]")
{
    // The issue's reproduction: `__has_include("opt.hpp")` answered false, so no recorded header
    // has that tail and the census without probes cannot move.
    Paths const probed { "opt.hpp" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, SearchPath, Windows, disk);
    auto const withoutProbes = ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk);

    disk.Add("c:/work/src/inc/opt.hpp");
    auto const now = ShadowCensus(Recorded, probed, SearchPath, Windows, disk);

    CHECK(now != recorded);
    CHECK(std::ranges::contains(now, std::string { "<SRCROOT>/inc/opt.hpp" }));
    // What distinguishes: the same new file is invisible to a census that was not told the probe.
    CHECK(ShadowCensus(Recorded, NoProbes, SearchPath, Windows, disk) == withoutProbes);
}

TEST_CASE("A probed header appearing beside the includer changes the census", "[shadow-census][1755]")
{
    // A quoted probe looks beside the file that asks first, which is on no include path.
    Paths const probed { "opt.hpp" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, SearchPath, Windows, disk);

    disk.Add("c:/work/src/opt.hpp");
    CHECK(ShadowCensus(Recorded, probed, SearchPath, Windows, disk) != recorded);
}

TEST_CASE("A probed header that goes away changes the census", "[shadow-census][1755]")
{
    // The other direction: a probe that answered TRUE without the header being included leaves
    // no entry to re-hash, so its deletion is seen only here.
    Paths const probed { "opt.hpp" };
    FakeDisk const before { { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp", "c:/work/src/inc/opt.hpp" } };
    FakeDisk const after { { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp" } };

    auto const recorded = ShadowCensus(Recorded, probed, SearchPath, Windows, before);
    CHECK(recorded == Paths { "<SRCROOT>/inc/opt.hpp" });
    CHECK(ShadowCensus(Recorded, probed, SearchPath, Windows, after) != recorded);
}

TEST_CASE("A probe with nothing changed leaves the census unchanged", "[shadow-census][1755]")
{
    // The precision half: an unrelated new file must not cost the manifest.
    Paths const probed { "opt.hpp", "sys/feature.h" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, SearchPath, Windows, disk);

    disk.Add("c:/work/src/inc/other.hpp");
    disk.Add("c:/work/src/inc/sys/unrelated.h");
    CHECK(ShadowCensus(Recorded, probed, SearchPath, Windows, disk) == recorded);
}

TEST_CASE("A probe that climbs out of its directory is resolved", "[shadow-census][1755]")
{
    // `__has_include("../config/opt.hpp")` asked from `src/inc` names `src/config/opt.hpp`. A
    // header's tail cannot say this (#1754's recorded gap); an operand can, because it was read.
    Paths const probed { "../config/opt.hpp" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, SearchPath, Windows, disk);

    disk.Add("c:/work/src/config/opt.hpp");
    auto const now = ShadowCensus(Recorded, probed, SearchPath, Windows, disk);
    CHECK(now != recorded);
    CHECK(std::ranges::contains(now, std::string { "<SRCROOT>/config/opt.hpp" }));
}

TEST_CASE("A probed header that was included is an entry, not a census candidate", "[shadow-census][1755]")
{
    // Probed AND included: the entry's hash already watches it, so the census does not name it.
    Paths const probed { "a.hpp" };
    auto const disk = ReproDisk();
    CHECK(ShadowCensus(Recorded, probed, SearchPath, Windows, disk).empty());
}

TEST_CASE("A probe is compared without case on a Windows layout", "[shadow-census][1755]")
{
    Paths const probed { "Opt.HPP" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, SearchPath, Windows, disk);
    disk.Add("c:/work/src/inc/opt.hpp");
    CHECK(ShadowCensus(Recorded, probed, SearchPath, Windows, disk) != recorded);
}
