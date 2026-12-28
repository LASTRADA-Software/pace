// SPDX-License-Identifier: Apache-2.0
#include "ShadowCensus.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <tests/FollowableLink.hpp>
#include <tests/ScratchPath.hpp>
#include <tests/Unwrap.hpp>

using namespace Pace;
using namespace Pace::Cc;

namespace
{

using Paths = std::vector<std::string>;

/// A disk made of the files and links a case names. A directory exists when something lies under
/// it, and `Entries` answers a directory's immediate children. Paths are compared exactly as given,
/// so a case writes them in the census's own fold (`/`-separated; lower case on a Windows layout).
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

    /// @param link   Where the link is.
    /// @param target The absolute path it points at, which need not exist.
    void AddLink(std::string link, std::string target)
    {
        _links.insert_or_assign(std::move(link), std::move(target));
    }

    [[nodiscard]] std::optional<std::vector<DirectoryEntry>> Entries(std::string const& directory) const override
    {
        ++_listings;
        std::map<std::string, EntryKind> children;
        auto const prefix = AsPrefix(Followed(directory));
        auto const take = [&children, &prefix](std::string_view path, EntryKind kind) {
            if (!path.starts_with(prefix))
                return;
            auto const rest = path.substr(prefix.size());
            auto const slash = rest.find('/');
            children.emplace(rest.substr(0, slash), slash == std::string_view::npos ? kind : EntryKind::Directory);
        };
        for (auto const& file: _files)
            take(file, EntryKind::File);
        for (auto const& link: _links)
            take(link.first, EntryKind::Unfollowed);
        if (children.empty())
            return std::nullopt;
        std::vector<DirectoryEntry> entries;
        entries.reserve(children.size());
        for (auto const& [name, kind]: children)
            entries.push_back({ .name = name, .kind = kind });
        return entries;
    }

    [[nodiscard]] EntryKind KindOf(std::string const& path) const override
    {
        ++_followed;
        return KindAt(Followed(path));
    }

    [[nodiscard]] std::optional<std::string> ResolvedDirectory(std::string const& directory) const override
    {
        auto resolved = Followed(directory);
        if (KindAt(resolved) != EntryKind::Directory)
            return std::nullopt;
        return resolved;
    }

    [[nodiscard]] int Listings() const noexcept
    {
        return _listings;
    }

    /// How many paths were asked about one by one, each of which is a system call on a real disk.
    [[nodiscard]] int FollowedPaths() const noexcept
    {
        return _followed;
    }

  private:
    [[nodiscard]] static std::string AsPrefix(std::string path)
    {
        if (!path.ends_with('/'))
            path += '/';
        return path;
    }

    /// @p path with every link in it replaced by its target.
    [[nodiscard]] std::string Followed(std::string const& path) const
    {
        for (auto const& [link, target]: _links)
            if (path == link || path.starts_with(AsPrefix(link)))
                return Followed(target + path.substr(link.size()));
        return path;
    }

    /// What lies at a path holding no link.
    [[nodiscard]] EntryKind KindAt(std::string const& path) const
    {
        if (_files.contains(path))
            return EntryKind::File;
        auto const holds = [prefix = AsPrefix(path)](std::string_view other) {
            return other.starts_with(prefix);
        };
        bool const isDirectory = std::ranges::any_of(_files, holds) || std::ranges::any_of(_links | std::views::keys, holds);
        return isDirectory ? EntryKind::Directory : EntryKind::Absent;
    }

    std::set<std::string> _files;
    std::map<std::string, std::string> _links;
    mutable int _listings = 0;
    mutable int _followed = 0;
};

// The layout of #1754's reproduction: one checkout, two include directories, `inc0` in front.
PathCanon::Layout const Windows { .sourceRoot = "c:/work/src", .buildTree = "c:/work/build" };
// Not `SearchPath`: `windows.h`, which `ScratchPath.hpp` includes, defines that as a macro.
Paths const IncludeDirs { "c:/work/src/inc0", "c:/work/src/inc" };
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
    auto const recorded = ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk);

    disk.Add("c:/work/src/inc0/a.hpp");
    auto const now = ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk);

    CHECK(now != recorded);
    CHECK(std::ranges::contains(now, std::string { "<SRCROOT>/inc0/a.hpp" }));
}

TEST_CASE("A header created beside the includer changes the census", "[shadow-census][1754]")
{
    // `#include "a.hpp"` searches the includer's own directory first, so `src/a.hpp` shadows
    // `src/inc/a.hpp` without being on any include path.
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk);

    disk.Add("c:/work/src/a.hpp");
    CHECK(ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk) != recorded);
}

TEST_CASE("An unrelated new file leaves the census unchanged", "[shadow-census][1754]")
{
    // The precision half: a census over every file name would refuse every manifest whose
    // directory gained a `.cpp`, which is most of them during active development.
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk);

    disk.Add("c:/work/src/inc0/b.hpp");
    disk.Add("c:/work/src/other.cpp");
    CHECK(ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk) == recorded);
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
    auto const before = ShadowCensus(recorded, NoProbes, IncludeDirs, Windows, disk);

    disk.Add("c:/work/src/inc0/detail/x.hpp");
    CHECK(ShadowCensus(recorded, NoProbes, IncludeDirs, Windows, disk) != before);
}

TEST_CASE("A Windows layout compares case-insensitively", "[shadow-census][1754]")
{
    // The compiler's spelling and the layout's differ in case on Windows; the census must not
    // read that as a different header, or every hit would be refused.
    Paths const mixedCase { "C:/Work/Src/Main.cpp", "C:/Work/Src/Inc/A.hpp" };
    auto disk = ReproDisk();
    CHECK(ShadowCensus(mixedCase, NoProbes, IncludeDirs, Windows, disk)
          == ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk));

    disk.Add("c:/work/src/inc0/a.hpp");
    CHECK_FALSE(ShadowCensus(mixedCase, NoProbes, IncludeDirs, Windows, disk).empty());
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
    (void) ShadowCensus(recorded, NoProbes, IncludeDirs, Windows, disk);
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
    CHECK(Slashed(HeaderSearchDirectories(args, DriverFamily::Msvc, "c:/work/build", Windows, {}, ReproDisk()))
          == Paths { "c:/work/src/inc0", "c:/work/src/inc", "c:/work/ext" });
}

TEST_CASE("The include-search environment adds its directories", "[shadow-census][1756]")
{
    Paths const environment { "INCLUDE=c:/sdk/one;c:/sdk/two" };
    CHECK(Slashed(HeaderSearchDirectories(
              Paths { "/c", "a.cpp" }, DriverFamily::Msvc, "c:/work/build", Windows, environment, ReproDisk()))
          == Paths { "c:/sdk/one", "c:/sdk/two" });
}

TEST_CASE("A GNU path list splits on colons", "[shadow-census]")
{
    PathCanon::Layout const posix { .sourceRoot = "/work/src", .buildTree = "/work/build" };
    Paths const environment { "CPATH=/opt/a/include:/opt/b/include" };
    CHECK(HeaderSearchDirectories(Paths { "-c", "a.cpp" }, DriverFamily::Gnu, "/work/build", posix, environment, ReproDisk())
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
    auto const recorded = ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk);
    auto const withoutProbes = ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk);

    disk.Add("c:/work/src/inc/opt.hpp");
    auto const now = ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk);

    CHECK(now != recorded);
    CHECK(std::ranges::contains(now, std::string { "<SRCROOT>/inc/opt.hpp" }));
    // What distinguishes: the same new file is invisible to a census that was not told the probe.
    CHECK(ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk) == withoutProbes);
}

TEST_CASE("A probed header appearing beside the includer changes the census", "[shadow-census][1755]")
{
    // A quoted probe looks beside the file that asks first, which is on no include path.
    Paths const probed { "opt.hpp" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk);

    disk.Add("c:/work/src/opt.hpp");
    CHECK(ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk) != recorded);
}

TEST_CASE("A probed header that goes away changes the census", "[shadow-census][1755]")
{
    // The other direction: a probe that answered TRUE without the header being included leaves
    // no entry to re-hash, so its deletion is seen only here.
    Paths const probed { "opt.hpp" };
    FakeDisk const before { { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp", "c:/work/src/inc/opt.hpp" } };
    FakeDisk const after { { "c:/work/src/main.cpp", "c:/work/src/inc/a.hpp" } };

    auto const recorded = ShadowCensus(Recorded, probed, IncludeDirs, Windows, before);
    CHECK(recorded == Paths { "<SRCROOT>/inc/opt.hpp" });
    CHECK(ShadowCensus(Recorded, probed, IncludeDirs, Windows, after) != recorded);
}

TEST_CASE("A probe with nothing changed leaves the census unchanged", "[shadow-census][1755]")
{
    // The precision half: an unrelated new file must not cost the manifest.
    Paths const probed { "opt.hpp", "sys/feature.h" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk);

    disk.Add("c:/work/src/inc/other.hpp");
    disk.Add("c:/work/src/inc/sys/unrelated.h");
    CHECK(ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk) == recorded);
}

TEST_CASE("A probe that climbs out of its directory is resolved", "[shadow-census][1755]")
{
    // `__has_include("../config/opt.hpp")` asked from `src/inc` names `src/config/opt.hpp`. A
    // header's tail cannot say this (#1754's recorded gap); an operand can, because it was read.
    Paths const probed { "../config/opt.hpp" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk);

    disk.Add("c:/work/src/config/opt.hpp");
    auto const now = ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk);
    CHECK(now != recorded);
    CHECK(std::ranges::contains(now, std::string { "<SRCROOT>/config/opt.hpp" }));
}

TEST_CASE("A probed header that was included is an entry, not a census candidate", "[shadow-census][1755]")
{
    // Probed AND included: the entry's hash already watches it, so the census does not name it.
    Paths const probed { "a.hpp" };
    auto const disk = ReproDisk();
    CHECK(ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk).empty());
}

TEST_CASE("A probe is compared without case on a Windows layout", "[shadow-census][1755]")
{
    Paths const probed { "Opt.HPP" };
    auto disk = ReproDisk();
    auto const recorded = ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk);
    disk.Add("c:/work/src/inc/opt.hpp");
    CHECK(ShadowCensus(Recorded, probed, IncludeDirs, Windows, disk) != recorded);
}

// --- #1792: a candidate that goes through a symbolic link ------------------------------------------

namespace
{
PathCanon::Layout const Posix { .sourceRoot = "/work/src", .buildTree = "/work/build" };
Paths const PosixRecorded { "/work/src/main.cpp", "/work/src/inc/a.hpp" };
Paths const PosixIncludeDirs { "/work/src/inc0", "/work/src/inc" };

[[nodiscard]] FakeDisk PosixDisk()
{
    return FakeDisk { { "/work/src/main.cpp", "/work/src/inc/a.hpp", "/work/src/inc0/.keep" } };
}
} // namespace

TEST_CASE("A probed header that is a link to nothing is absent until its target exists", "[shadow-census][1792]")
{
    // `__has_include` answers false for it, and creating the target changes no directory listing
    // the census reads.
    Paths const probed { "opt.hpp" };
    auto disk = PosixDisk();
    disk.AddLink("/work/src/inc/opt.hpp", "/work/generated/opt.hpp");
    auto const recorded = ShadowCensus(PosixRecorded, probed, PosixIncludeDirs, Posix, disk);
    CHECK(recorded.empty());

    disk.Add("/work/generated/opt.hpp");
    CHECK(ShadowCensus(PosixRecorded, probed, PosixIncludeDirs, Posix, disk) == Paths { "<SRCROOT>/inc/opt.hpp" });
}

TEST_CASE("A shadow that is a link to nothing is absent until its target exists", "[shadow-census][1792]")
{
    auto disk = ReproDisk();
    disk.AddLink("c:/work/src/inc0/a.hpp", "c:/work/generated/a.hpp");
    auto const recorded = ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk);
    CHECK(recorded.empty());

    disk.Add("c:/work/generated/a.hpp");
    CHECK(ShadowCensus(Recorded, NoProbes, IncludeDirs, Windows, disk) == Paths { "<SRCROOT>/inc0/a.hpp" });
}

TEST_CASE("A directory with a probed header's name is not the header", "[shadow-census][1792]")
{
    // A compiler passes over it, so a link to one that is later pointed at a file is a header
    // that appeared -- and so is a plain directory replaced by one.
    Paths const probed { "opt.hpp" };
    auto disk = PosixDisk();
    disk.Add("/work/src/inc0/opt.hpp/readme");
    disk.Add("/work/other/readme");
    disk.AddLink("/work/src/inc/opt.hpp", "/work/other");
    CHECK(ShadowCensus(PosixRecorded, probed, PosixIncludeDirs, Posix, disk).empty());
}

TEST_CASE("A header reached through a linked directory is present", "[shadow-census][1792]")
{
    // The control for the cases above: refusing every link would pass them.
    Paths const probed { "detail/opt.hpp" };
    auto disk = PosixDisk();
    disk.Add("/work/other/opt.hpp");
    disk.AddLink("/work/src/inc/detail", "/work/other");
    CHECK(ShadowCensus(PosixRecorded, probed, PosixIncludeDirs, Posix, disk) == Paths { "<SRCROOT>/inc/detail/opt.hpp" });
}

TEST_CASE("Only a link a candidate goes through is followed", "[shadow-census][1792]")
{
    // A package manager's include directory can be thousands of links, and following one is a
    // system call on every direct hit.
    Paths const probed { "opt.hpp" };
    auto disk = PosixDisk();
    disk.AddLink("/work/src/inc/opt.hpp", "/work/nowhere");
    disk.AddLink("/work/src/inc/unasked1.hpp", "/work/nowhere");
    disk.AddLink("/work/src/inc/unasked2.hpp", "/work/nowhere");
    (void) ShadowCensus(PosixRecorded, probed, PosixIncludeDirs, Posix, disk);
    CHECK(disk.FollowedPaths() == 1);
}

TEST_CASE("A probe climbing out of a linked search directory lands beside its target", "[shadow-census][1792]")
{
    Paths const search { "/work/src/alias" };
    Paths const probed { "../opt.hpp" };
    auto disk = PosixDisk();
    disk.Add("/work/actual/include/.keep");
    disk.AddLink("/work/src/alias", "/work/actual/include");
    // `inc/a.hpp` is recorded, so `/work/src` is also climbed to, from `inc`. Only the linked
    // directory's own climb is under test here.
    Paths const recordedFiles { "/work/src/main.cpp" };
    auto const recorded = ShadowCensus(recordedFiles, probed, search, Posix, disk);
    CHECK(recorded.empty());

    // The control: where the spelling climbs to, and no compiler looks.
    disk.Add("/work/src/opt.hpp");
    CHECK(ShadowCensus(recordedFiles, probed, search, Posix, disk).empty());

    disk.Add("/work/actual/opt.hpp");
    CHECK(ShadowCensus(recordedFiles, probed, search, Posix, disk) == Paths { "/work/actual/opt.hpp" });
}

TEST_CASE("A probe that climbs out of a link in its own operand lands beside its target", "[shadow-census][1792]")
{
    Paths const search { "/work/src/inc" };
    Paths const probed { "alias/../opt.hpp" };
    Paths const recordedFiles { "/work/src/main.cpp" };
    auto disk = PosixDisk();
    disk.Add("/work/src/actual/include/.keep");
    disk.AddLink("/work/src/inc/alias", "/work/src/actual/include");
    disk.Add("/work/src/inc/opt.hpp"); // the control, as above
    CHECK(ShadowCensus(recordedFiles, probed, search, Posix, disk).empty());

    disk.Add("/work/src/actual/opt.hpp");
    CHECK(ShadowCensus(recordedFiles, probed, search, Posix, disk) == Paths { "<SRCROOT>/actual/opt.hpp" });
}

TEST_CASE("A climb on a Windows layout is resolved by spelling, links or none", "[shadow-census][1792]")
{
    // Win32 collapses `..` before the filesystem reads a link, so the same tree answers the
    // other way round.
    Paths const search { "c:/work/src/alias" };
    Paths const probed { "../opt.hpp" };
    Paths const recordedFiles { "c:/work/src/main.cpp" };
    auto disk = ReproDisk();
    disk.Add("c:/work/actual/include/.keep");
    disk.AddLink("c:/work/src/alias", "c:/work/actual/include");
    disk.Add("c:/work/actual/opt.hpp");
    CHECK(ShadowCensus(recordedFiles, probed, search, Windows, disk).empty());

    disk.Add("c:/work/src/opt.hpp");
    CHECK(ShadowCensus(recordedFiles, probed, search, Windows, disk) == Paths { "<SRCROOT>/opt.hpp" });
}

TEST_CASE("A climb out of a directory that is not there finds nothing", "[shadow-census][1792]")
{
    Paths const search { "/work/src/inc" };
    Paths const probed { "missing/../opt.hpp" };
    Paths const recordedFiles { "/work/src/main.cpp" };
    auto disk = PosixDisk();
    disk.Add("/work/src/inc/opt.hpp");
    CHECK(ShadowCensus(recordedFiles, probed, search, Posix, disk).empty());

    disk.Add("/work/src/inc/missing/.keep");
    CHECK(ShadowCensus(recordedFiles, probed, search, Posix, disk) == Paths { "<SRCROOT>/inc/opt.hpp" });
}

TEST_CASE("A climb under a linked prefix keeps the build's own spelling", "[shadow-census][1792]")
{
    // macOS's `/tmp`: resolved, the candidate would lie under no root, be recorded by an absolute
    // path, and refuse the manifest in every other checkout.
    PathCanon::Layout const linked { .sourceRoot = "/tmp/src", .buildTree = "/tmp/build" };
    Paths const search { "/tmp/src/inc" };
    Paths const probed { "../config/opt.hpp" };
    Paths const recordedFiles { "/tmp/src/main.cpp" };
    FakeDisk disk { { "/private/tmp/src/main.cpp", "/private/tmp/src/inc/.keep", "/private/tmp/src/config/opt.hpp" } };
    disk.AddLink("/tmp", "/private/tmp");
    CHECK(ShadowCensus(recordedFiles, probed, search, linked, disk) == Paths { "<SRCROOT>/config/opt.hpp" });
}

TEST_CASE("An include directory that climbs out of a link is the one the filesystem finds", "[shadow-census][1792]")
{
    auto disk = PosixDisk();
    disk.Add("/work/actual/include/.keep");
    disk.Add("/work/actual/inc0/.keep");
    disk.AddLink("/work/src/alias", "/work/actual/include");
    Paths const relative { "-Ialias/../inc0", "-c", "main.cpp" };
    CHECK(HeaderSearchDirectories(relative, DriverFamily::Gnu, "/work/src", Posix, {}, disk)
          == Paths { "/work/actual/inc0" });
    Paths const absolute { "-I/work/src/alias/../inc0", "-c", "main.cpp" };
    CHECK(HeaderSearchDirectories(absolute, DriverFamily::Gnu, "/work/build", Posix, {}, disk)
          == Paths { "/work/actual/inc0" });

    // The control: a climb that crosses no link is spelled as the build spells it.
    Paths const plain { "-Iinc/../inc0", "-c", "main.cpp" };
    CHECK(HeaderSearchDirectories(plain, DriverFamily::Gnu, "/work/src", Posix, {}, disk) == Paths { "/work/src/inc0" });
}

TEST_CASE("An include directory that climbs out of a missing one is searched only once it exists", "[shadow-census][1792]")
{
    // The compiler ignores `missing/../inc0` until `missing` is there, and then finds the header.
    Paths const args { "-Imissing/../inc0", "-c", "main.cpp" };
    Paths const probed { "opt.hpp" };
    Paths const recordedFiles { "/work/src/main.cpp" };
    auto disk = PosixDisk();
    disk.Add("/work/src/inc0/opt.hpp");
    auto const census = [&] {
        auto const search = HeaderSearchDirectories(args, DriverFamily::Gnu, "/work/src", Posix, {}, disk);
        return ShadowCensus(recordedFiles, probed, search, Posix, disk);
    };
    CHECK(census().empty());

    disk.Add("/work/src/missing/.keep");
    CHECK(census() == Paths { "<SRCROOT>/inc0/opt.hpp" });
}

TEST_CASE("The disk listing says which entries are links and follows them on request", "[shadow-census][1792]")
{
    Testing::ScratchDirectory const scratch { "shadow-census-links" };
    auto const& root = scratch.Path();
    std::filesystem::create_directories(root / "real" / "sub");
    std::ofstream { root / "real" / "file.hpp" } << "#pragma once\n";
    if (auto const refusal = Testing::MakeFollowableLink(root / "real" / "file.hpp", root / "linked.hpp"))
        SKIP(Testing::Unwrap(refusal));
    std::filesystem::create_symlink(root / "nowhere", root / "dangling.hpp");
    std::filesystem::create_directory_symlink(root / "real" / "sub", root / "alias");

    auto const listing = MakeDiskDirectoryListing();
    auto const at = [&root](std::string_view name) {
        return (root / name).generic_string();
    };

    auto const entries = listing->Entries(root.generic_string());
    REQUIRE(entries.has_value());
    std::map<std::string, EntryKind> kinds;
    for (auto const& entry: Testing::Unwrap(entries))
        kinds.emplace(entry.name, entry.kind);
    CHECK(kinds
          == std::map<std::string, EntryKind> { { "alias", EntryKind::Unfollowed },
                                                { "dangling.hpp", EntryKind::Unfollowed },
                                                { "linked.hpp", EntryKind::Unfollowed },
                                                { "real", EntryKind::Directory } });

    CHECK(listing->KindOf(at("dangling.hpp")) == EntryKind::Absent);
    CHECK(listing->KindOf(at("linked.hpp")) == EntryKind::File);
    CHECK(listing->KindOf(at("alias")) == EntryKind::Directory);
    CHECK(listing->KindOf(at("real/file.hpp")) == EntryKind::File);

    CHECK(listing->ResolvedDirectory(at("alias")) == listing->ResolvedDirectory(at("real/sub")));
    CHECK(listing->ResolvedDirectory(at("alias")).has_value());
    CHECK_FALSE(listing->ResolvedDirectory(at("linked.hpp")).has_value());
    CHECK_FALSE(listing->ResolvedDirectory(at("dangling.hpp")).has_value());
}
