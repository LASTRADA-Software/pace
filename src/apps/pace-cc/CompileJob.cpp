// SPDX-License-Identifier: Apache-2.0
#include "ArgumentDenials.hpp"
#include "CmdLine.hpp"
#include "CompileCorrelation.hpp"
#include "CompileJob.hpp"
#include "ExternalInputArguments.hpp"
#include "FileBytes.hpp"

#include <Pace/CompileCache/PathCanon.hpp>
#include <Pace/Core/PeerText.hpp>
#include <Pace/Protocol/NodeConditionWire.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <ranges>
#include <shared_mutex>
#include <span>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace Pace::Cc
{

namespace
{
    /// Extensions a job's source name may imply, and nothing else.
    ///
    /// A fixed table rather than "take whatever is after the last dot": the value
    /// reaches a compiler's command line, and an extension is one of the few places
    /// a driver will happily accept something surprising. `.S` is here because
    /// preprocessed assembly is a real translation unit a build system produces.
    constexpr std::array<std::string_view, 7> KnownExtensions {
        ".cpp", ".cc", ".cxx", ".c", ".m", ".mm", ".S",
    };

    /// What a name falls back to when the client's cannot be used.
    constexpr std::string_view DefaultStem = "tu";
    constexpr std::string_view DefaultExtension = ".cpp";

    /// The longest stem a client may ask for.
    ///
    /// A real source name is far shorter; the cap is here because the string comes
    /// off a socket and a path has a limit on every platform this runs on.
    constexpr std::size_t MaxStemLength = 64;

    /// Names Windows resolves to a DEVICE rather than to a file, with or without an
    /// extension: `CON.cpp` opens the console.
    ///
    /// Compared case-insensitively against the stem, which is why the table carries
    /// one spelling each. A worker on POSIX is unaffected and checks anyway -- the
    /// scratch file is written by whichever host is doing the compiling, and a rule
    /// that holds only on the host that happens to be running the test is the kind
    /// this repository keeps finding the hard way.
    constexpr std::array<std::string_view, 22> ReservedDeviceNames {
        "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5", "com6", "com7",
        "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9",
    };

    /// Whether a stem may be used as a file name inside the scratch directory.
    /// @param stem The name without its extension.
    /// @return True when it is safe to create.
    [[nodiscard]] bool IsSafeStem(std::string_view stem)
    {
        if (stem.empty() || stem.size() > MaxStemLength || stem.front() == '.')
            return false;
        constexpr std::string_view Allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-";
        if (!std::ranges::all_of(stem, [&](char c) { return Allowed.contains(c); }))
            return false;
        // Folded through PathCanon's byte rule rather than `std::tolower`, which is
        // locale-dependent: under a Turkish locale `std::tolower('I')` is not `i`,
        // so `LPT1` would be reserved on one worker and allowed on the next.
        std::string folded { stem };
        std::ranges::transform(folded, folded.begin(), [](char c) { return PathCanon::AsciiLower(c); });
        return std::ranges::find(ReservedDeviceNames, folded) == ReservedDeviceNames.end();
    }

} // namespace

namespace
{
    /// What may follow an allowlist row's spelling inside the same argument.
    enum class ArgValue : std::uint8_t
    {
        /// Nothing: the argument is the spelling and no more. Every bare switch.
        Bare,
        /// A longer flag name or a fused value may follow, and whatever follows must
        /// carry no path separator.
        ///
        /// This is the OLD shape rule, kept and composed *inside* a row rather than
        /// deleted wholesale. It is what makes a prefix row safe to write at all: a
        /// row-level constraint kills a whole class of value, where a carve-out per
        /// dangerous spelling kills one member per incident. It is not sufficient on
        /// its own -- `-fpass-plugin=x.so` carries no separator either, which is why
        /// the `-f` space is enumerated rather than prefixed -- so it is defence in
        /// depth beneath the allowlist, never a substitute for it.
        NoPathSeparator,
        /// A `<from>=<to>` path-rewrite rule, whose two halves are paths and are allowed
        /// separators: the compiler rewrites the strings it EMBEDS by them and opens neither.
        /// Only a row naming a rewrite the compiler applies to text is this kind, and one
        /// without an `=` is refused, since a driver reads it as no rule at all.
        PrefixMapRule,
    };

    /// One entry in the allowlist of accepted argument shapes.
    ///
    /// The spelling is stored **without its introducer**, and matched against the
    /// argument with one introducer stripped -- the same thing `MatchPathValueFlag`
    /// does, and for the same reason. Every MSVC driver accepts `-` for every option
    /// it spells with `/`, and `clang-cl` is family `Msvc` while routinely being
    /// handed GNU spellings (`-Wall`, `-fno-exceptions`, `-O2`). Storing `/O2` and
    /// `-O2` as two rows would have refused half of those and turned every such build
    /// into a silent local fallback; one introducer-less row covers both.
    ///
    /// **A GNU-spelled row is `Any`, and that is not sloppiness.** `DriverFamily`
    /// cannot tell `cl` from `clang-cl` -- both are `Msvc` -- while `clang-cl` accepts
    /// essentially every GNU-spelled clang option (`-march=`, `-std=c++23`, `-g`,
    /// `-flto`, `-fstrict-aliasing`). Scoping those rows `Gnu` therefore refuses them
    /// on the one driver that does take them, silently, which is the failure this
    /// table must not add. Widening them costs nothing, because a client and a worker
    /// are bound to the same compiler by the FINGERPRINT: a line `cl` would merely
    /// warn about and ignore is one the client's own `cl` also ignored, so both ends
    /// still produce the same object. Rows spelled only by MSVC stay `Msvc`, because
    /// no GNU driver has them at all.
    struct AllowedArg
    {
        std::string_view spelling;                    ///< The flag, without its leading `-` or `/`.
        DriverFamily families { DriverFamily::None }; ///< Which driver families accept this spelling.
        ArgValue value { ArgValue::Bare };            ///< What may follow it.
    };

    /// The flag shapes a distributed compile legitimately carries.
    ///
    /// The accepted set `IsAcceptableJobArgument` describes: code generation,
    /// language, preprocessor-define and diagnostic options -- everything that still
    /// means something once the headers are inlined and the macros expanded. It is
    /// deliberately broader than what `RemoteCompileArgs` emits today, because too
    /// narrow a table is a silent local fallback while too broad a one is the hole
    /// this file exists to close.
    ///
    /// **The `-f` space is enumerated, never prefixed, and that is the load-bearing
    /// decision here.** A blanket `-f` prefix with a carve-out for `-fplugin=` looks
    /// like an allowlist and behaves like a denylist over the largest and most
    /// volatile flag family GCC and Clang have: a new code-loading `-f*` in a future
    /// release would be admitted *by default* until somebody noticed. That is not
    /// hypothetical -- `-fmodule-mapper=|program args` makes GCC spawn a subprocess
    /// (this tree already declares it a module-interface input), and `-fpass-plugin=x.so`
    /// is Clang's new pass-manager plugin loader. Neither begins with `-fplugin`, and
    /// neither carries a path separator, so neither a carve-out on that spelling nor
    /// the shape rule beneath it would have stopped them. Enumeration makes the whole
    /// class fail *closed*: an `-f` flag not listed below is refused, and the cost is
    /// one local compile.
    ///
    /// The prefixes that remain are ones whose non-listed members are a **closed**
    /// set, named as rows of `DeniedArguments` (`ArgumentDenials.hpp`): `-W` (whose only non-warning members
    /// are the three sub-tool passers `-Wa,`/`-Wl,`/`-Wp,`) and `-m` (whose only
    /// pass-through is `-mllvm`, which takes its value as a separate argument that
    /// must itself survive this table). Every other prefix row's spelling ends at the
    /// option's own value separator, so the row names exactly one option and only its
    /// value is open.
    ///
    /// Anything path-valued (`-I`, `-isystem`, `-include`, `-B`, `--sysroot`,
    /// `-specs=`, MSVC `/Fo`, `/FI`, `@response`), every sub-tool pass-through
    /// (`-Xclang`, `-Xassembler`, `-Xlinker`, MSVC `/link`), and every plugin loader
    /// (`-fplugin=`, `-fpass-plugin=`, `/analyze:plugin`) is refused.
    ///
    /// **That class is refused by ROWS and not by absence, and the difference only
    /// became observable with #293.** This paragraph used to say "absent by
    /// construction, and therefore refused", which was true and unenforceable: absence
    /// and refusal are the same answer for exactly as long as nothing else is
    /// consulted, and `--allow-compile-arg` is something else. The rows are
    /// `DeniedArguments`, in `ArgumentDenials.hpp` so the launcher reads them too, and
    /// they are this paragraph made executable: an operator extension cannot reach a
    /// class the prose here has always said is closed.
    /// The extent is spelled out rather than deduced: `std::array`'s deduction guide
    /// folds a `is_same_v` pack over every element, and at this many rows that fold
    /// exceeds Clang's 256-deep expression nesting limit and fails to compile. A
    /// stated extent only diagnoses rows being ADDED, so the `static_assert` below
    /// the table closes the other direction.
    constexpr std::array<AllowedArg, 356> AllowedArgs {
        // -- optimization ------------------------------------------------------
        AllowedArg { .spelling = "O", .families = DriverFamily::Any },
        AllowedArg { .spelling = "O0", .families = DriverFamily::Any },
        AllowedArg { .spelling = "O1", .families = DriverFamily::Any },
        AllowedArg { .spelling = "O2", .families = DriverFamily::Any },
        AllowedArg { .spelling = "O3", .families = DriverFamily::Any },
        AllowedArg { .spelling = "Ofast", .families = DriverFamily::Any },
        AllowedArg { .spelling = "Og", .families = DriverFamily::Any },
        AllowedArg { .spelling = "Os", .families = DriverFamily::Any },
        AllowedArg { .spelling = "Oz", .families = DriverFamily::Any },
        AllowedArg { .spelling = "Od", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Oi", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Oi-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Ot", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Ox", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Oy", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Oy-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Ob0", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Ob1", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Ob2", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Ob3", .families = DriverFamily::Msvc },

        // -- language standard -------------------------------------------------
        AllowedArg { .spelling = "std=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "std:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "ansi", .families = DriverFamily::Any },
        AllowedArg { .spelling = "pedantic", .families = DriverFamily::Any },
        AllowedArg { .spelling = "pedantic-errors", .families = DriverFamily::Any },
        AllowedArg { .spelling = "permissive", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "permissive-", .families = DriverFamily::Msvc },

        // -- preprocessor defines. The value is a macro definition and may be
        // anything but a path, which the shape rule enforces.
        AllowedArg { .spelling = "D", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "U", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "undef", .families = DriverFamily::Any },
        AllowedArg { .spelling = "u", .families = DriverFamily::Msvc },

        // -- warnings. `-W`/`/W` is a prefix because the warning namespace is
        // unbounded; its only non-warning members are the three sub-tool passers
        // rows of `DeniedArguments`, which is a closed set -- there is no fourth sub-tool a GNU
        // driver forwards options to.
        AllowedArg { .spelling = "W", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        // `-w`/`/w` suppresses warnings and is BARE on both families. It was briefly a
        // prefix here so `/wd4996` would match, and that admitted GNU `-wrapper` --
        // the very flag this ticket is about, let back in by a one-letter prefix on
        // the other family's spelling. The MSVC warning-selector prefixes below are
        // therefore MSVC-only and spelled out.
        AllowedArg { .spelling = "w", .families = DriverFamily::Any },
        AllowedArg { .spelling = "wd", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "we", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "wo", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "w1", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "w2", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "w3", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "w4", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        // -- external headers. CMake writes `-external:I<dir> ... -external:W0` on every
        // unit that includes a `SYSTEM` directory. The directories are paths: the client
        // drops them and they are DENIED below, and a worker does not need them, because
        // the dispatch preprocess brackets every header found under one with
        // `#pragma external_header(push)`/`(pop)` and `cl` classifies PREPROCESSED text
        // by those. What decides the warnings is then the level and the template rule,
        // applied on the worker exactly as locally. Measured with cl 19.51, `/W4 /WX`, a
        // header with a C4100, a C4101 and a template C4244, local against the `.i` the
        // worker compiles:
        //
        //   local `-external:I dep -external:W0`             exit 0
        //   worker `.i` with `-external:W0`                   exit 0
        //   worker `.i` with the flag DROPPED                 exit 2, all three warnings
        //   local and worker with `-external:templates-`     exit 2, C4244, identically
        //   local `/I dep -external:anglebrackets -W0`       exit 0; the worker `.i` exits
        //                                                    0 with the flag and without
        //
        // So the level must travel -- a worker dropping it fails under `/WX` a compile the
        // client passed, and one refusing it cost every such unit its distribution --
        // `templates-` must travel for the same reason, and `anglebrackets` is inert on a
        // preprocessed input and travels so a build using it still dispatches. None runs a
        // program or names a path; each value is closed.
        //
        // The rows are `Msvc`, which is clang-cl too, so clang-cl was measured as well rather
        // than assumed: clang-cl 22.1.3, `/W4 /WX`, a header with an unused parameter, an
        // unused local and a narrowing template, local against the worker's `.i`:
        //
        //   local `-external:I dep -external:W0`             exit 0
        //   worker `.i` with `-external:W0`                   exit 0
        //   worker `.i` with the flag DROPPED                 exit 0
        //   local and worker with `templates-`/`anglebrackets`  both rejected under `/WX` as
        //                                                    "argument unused", identically
        //
        // clang-cl's `/E` keeps a header's system-ness as line-marker flag `3` rather than a
        // pragma, so on the worker the level changes nothing and forwarding it is exact; the
        // two rules it does not implement fail on both ends alike, because they travel.
        AllowedArg { .spelling = "external:W", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "external:templates-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "external:anglebrackets", .families = DriverFamily::Msvc },

        // -- machine / architecture. `-m` is a prefix because the ISA feature space
        // is unbounded and grows every release; its only pass-through is `-mllvm`,
        // a row of `DeniedArguments`. `-mllvm` takes its value as a SEPARATE argument, which must
        // itself survive this table, and no LLVM option spelling appears in it.
        AllowedArg { .spelling = "m", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "arch:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "favor:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },

        // -- debug information. Enumerated rather than prefixed: `-gsplit-dwarf`
        // writes a `.dwo` beside the object, and only the object comes back.
        AllowedArg { .spelling = "g", .families = DriverFamily::Any },
        AllowedArg { .spelling = "g0", .families = DriverFamily::Any },
        AllowedArg { .spelling = "g1", .families = DriverFamily::Any },
        AllowedArg { .spelling = "g2", .families = DriverFamily::Any },
        AllowedArg { .spelling = "g3", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ggdb", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ggdb3", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gdwarf-2", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gdwarf-3", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gdwarf-4", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gdwarf-5", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gline-tables-only", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gline-directives-only", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gcolumn-info", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gno-column-info", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gstrict-dwarf", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gno-strict-dwarf", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gpubnames", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ggnu-pubnames", .families = DriverFamily::Any },
        AllowedArg { .spelling = "gcodeview", .families = DriverFamily::Any },
        // What a clang object RECORDS about where it was built (#1681: Lastrada's clang-cl line
        // carries all three). Each value is recorded, never opened, and each row is `.`-shaped
        // (`NoPathSeparator`): a directory the line names would be the client's, not the worker's.
        // Measured with clang 22.1.8, one TU compiled by the client from its build directory
        // (relative `/Fo`, absolute source) against the worker's compile of the client's `/E` text
        // from its own directory into `scratch/job-N` (`/TP /Fo<scratch>/tu.o`):
        //
        //   clang-cl `/Z7`, no flag              LF_BUILDINFO cwd and `-cc1` line differ (two cwd tokens)
        //   `-fdebug-compilation-dir=.`          cwd `.` on BOTH; one `-cc1` token left
        //   `-fcoverage-compilation-dir=.`       only the recorded `-cc1` line moves; `.text`/`.debug$S` identical
        //   `-gno-codeview-command-line`         the `-cc1` line and build tool are gone on BOTH
        //   clang++ `-g` (ELF), no flag          `DW_AT_comp_dir` differs
        //   `-fdebug-compilation-dir=.`          `DW_AT_comp_dir` `.` on BOTH; the CU name is the client's
        //   the other two on ELF                 objects byte-identical to the no-flag pair
        //
        // So each brings the worker's object closer to the client's and none moves it further;
        // `S_OBJNAME` and the scratch source name differ with or without them, the COFF cost the
        // rulebook already accepts. A client that maps its build directory gets with the flag what
        // it got without: the worker's directory rules do not match `.`. gcc has none of the three
        // and refuses each, on a client and a worker alike. `-fcoverage-mapping` stays a `Deny` row,
        // so the coverage directory is inert on any compile this worker runs.
        AllowedArg {
            .spelling = "fdebug-compilation-dir=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "fcoverage-compilation-dir=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "gno-codeview-command-line", .families = DriverFamily::Any },
        AllowedArg { .spelling = "p", .families = DriverFamily::Any },
        AllowedArg { .spelling = "pg", .families = DriverFamily::Any },

        // -- GNU feature flags, ENUMERATED. See the note above: `-f` is never a
        // prefix, because a new code-loading `-f*` must fail closed.
        AllowedArg { .spelling = "fPIC", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fpic", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fPIE", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fpie", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-pic", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-pie", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fexceptions", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-exceptions", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fnon-call-exceptions", .families = DriverFamily::Any },
        AllowedArg { .spelling = "frtti", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-rtti", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fthreadsafe-statics", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-threadsafe-statics", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstrict-aliasing", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-strict-aliasing", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstrict-overflow", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-strict-overflow", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstrict-enums", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-strict-enums", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fomit-frame-pointer", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-omit-frame-pointer", .families = DriverFamily::Any },
        AllowedArg { .spelling = "finline-functions", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-inline-functions", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-inline", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fkeep-inline-functions", .families = DriverFamily::Any },
        AllowedArg { .spelling = "funroll-loops", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-unroll-loops", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ffast-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-fast-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fmath-errno", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-math-errno", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ffinite-math-only", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-finite-math-only", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fsigned-zeros", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-signed-zeros", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ftrapping-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-trapping-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "frounding-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-rounding-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "freciprocal-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-reciprocal-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fassociative-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-associative-math", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fwrapv", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-wrapv", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ftrapv", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstack-protector", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstack-protector-all", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstack-protector-strong", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-stack-protector", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstack-clash-protection", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-stack-clash-protection", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fvisibility-inlines-hidden", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-visibility-inlines-hidden", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdata-sections", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-data-sections", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ffunction-sections", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-function-sections", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fcommon", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-common", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fshort-enums", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-short-enums", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fshort-wchar", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fsigned-char", .families = DriverFamily::Any },
        AllowedArg { .spelling = "funsigned-char", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fchar8_t", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-char8_t", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fconcepts", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fcoroutines", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-coroutines", .families = DriverFamily::Any },
        // C++26 static reflection (P2996), as GCC 16 spells it. A pure language-mode switch: it
        // runs no external code, reads no extra file and writes no extra output. Scoped `Gnu`:
        // neither `cl` nor `clang-cl` has it. Clang 22 rejects it as well, but `Gnu` cannot tell
        // it from GCC, and since the fingerprint binds a job to the client's compiler, a clang
        // worker fails it exactly as the client would.
        //
        // Contracts (P2900) are NOT here: GCC reads a condition's text from the original source
        // file, which a worker does not have (`ExternalInputArguments`). `-fno-contracts` is, as
        // the one way a `-std=c++26` line -- where GCC turns contracts on by default -- stays
        // dispatchable.
        AllowedArg { .spelling = "freflection", .families = DriverFamily::Gnu },
        AllowedArg { .spelling = "fno-contracts", .families = DriverFamily::Gnu },
        AllowedArg { .spelling = "fopenmp", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-openmp", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fopenmp-simd", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fsemantic-interposition", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-semantic-interposition", .families = DriverFamily::Any },
        AllowedArg { .spelling = "flto", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-lto", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ffat-lto-objects", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-fat-lto-objects", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fuse-cxa-atexit", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-use-cxa-atexit", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fsized-deallocation", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-sized-deallocation", .families = DriverFamily::Any },
        AllowedArg { .spelling = "faligned-allocation", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-aligned-allocation", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fasynchronous-unwind-tables", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-asynchronous-unwind-tables", .families = DriverFamily::Any },
        AllowedArg { .spelling = "funwind-tables", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-unwind-tables", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdelete-null-pointer-checks", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-delete-null-pointer-checks", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fms-extensions", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-ms-extensions", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fms-compatibility", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-ms-compatibility", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdelayed-template-parsing", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-delayed-template-parsing", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdeclspec", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-declspec", .families = DriverFamily::Any },
        AllowedArg { .spelling = "felide-constructors", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-elide-constructors", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-implicit-templates", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fgnu-unique", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-gnu-unique", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fplt", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-plt", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fident", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-ident", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fverbose-asm", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-verbose-asm", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fbuiltin", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-builtin", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-builtin-", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fpermissive", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fhosted", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ffreestanding", .families = DriverFamily::Any },
        AllowedArg { .spelling = "foperator-names", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-operator-names", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-access-control", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fnew-ttp-matching", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fexperimental-library", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fmerge-all-constants", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-merge-all-constants", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fjump-tables", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-jump-tables", .families = DriverFamily::Any },
        AllowedArg { .spelling = "ftree-vectorize", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-tree-vectorize", .families = DriverFamily::Any },
        AllowedArg { .spelling = "foptimize-sibling-calls", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-optimize-sibling-calls", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-lifetime-dse", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstrict-vtable-pointers", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-strict-vtable-pointers", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-devirtualize", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdollars-in-identifiers", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-dollars-in-identifiers", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-assume-sane-operator-new", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-autolink", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-rtti-data", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-c++-static-destructors", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fc++-static-destructors", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-stack-check", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fstack-check", .families = DriverFamily::Any },
        // Diagnostics rendering. Cosmetic, and none names a file.
        AllowedArg { .spelling = "fdiagnostics-color", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-diagnostics-color", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdiagnostics-absolute-paths", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdiagnostics-show-option", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-diagnostics-show-option", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdiagnostics-show-template-tree", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-diagnostics-fixit-info", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fdiagnostics-plain-output", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fcaret-diagnostics", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-caret-diagnostics", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fcolor-diagnostics", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-color-diagnostics", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fansi-escape-codes", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fshow-column", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-show-column", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-canonical-system-headers", .families = DriverFamily::Any },
        // Valued `-f` options. Each row's spelling ends at the option's own `=`, so
        // the row names exactly one option and only its value is open.
        AllowedArg { .spelling = "fvisibility=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "fvisibility-inlines-hidden=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "ffp-contract=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "ffp-model=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fcf-protection=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fsanitize=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fno-sanitize=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fsanitize-recover=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "fno-sanitize-recover=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fsanitize-trap=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fno-sanitize-trap=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        // AddressSanitizer's instrumentation switches, which clang's driver writes beside
        // `-fsanitize=address` (`-fsanitize-address-use-after-scope` on every unit of an ASan
        // build, #1677). They change only the code the instrumentation emits: no path, no
        // file, no program. Spellings checked against clang 22's `--help-hidden` rather
        // than inferred; the use-after-return MODE (`runtime`, `always`, `never`) is the one
        // value, and the shape rule keeps it a word.
        AllowedArg { .spelling = "fsanitize-address-use-after-scope", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-sanitize-address-use-after-scope", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fsanitize-address-use-after-return=",
                     .families = DriverFamily::Any,
                     .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fsanitize-address-globals-dead-stripping", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-sanitize-address-globals-dead-stripping", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fsanitize-address-use-odr-indicator", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fno-sanitize-address-use-odr-indicator", .families = DriverFamily::Any },
        AllowedArg { .spelling = "fexcess-precision=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fabi-version=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fabi-compat-version=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "fms-compatibility-version=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fmessage-length=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fmax-errors=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "ferror-limit=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "ftemplate-depth=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "ftemplate-backtrace-limit=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fconstexpr-depth=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fconstexpr-steps=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "fconstexpr-backtrace-limit=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fbracket-depth=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "fmacro-backtrace-limit=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fdiagnostics-color=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fdiagnostics-format=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fexec-charset=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "finput-charset=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fwide-exec-charset=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fstrict-flex-arrays=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "falign-functions=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "falign-loops=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "fpatchable-function-entry=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fopenmp-version=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "flto=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        // The client's own `__FILE__` / `source_location` rewrite: the worker compiles text
        // whose `#line` markers name the client's paths, and applying the client's rule to
        // them is what makes its object the one the client's compile would have written.
        // A clang client sends it behind `-Xclang=` (`CarriedSourcePrefixMap`), and this row
        // then judges what that carries. GNU-only, as the launcher's row is; `-ffile-prefix-map` is not here because it also
        // rewrites debug records, which a worker maps by rules of its own.
        AllowedArg { .spelling = "fmacro-prefix-map=", .families = DriverFamily::Gnu, .value = ArgValue::PrefixMapRule },
        AllowedArg { .spelling = "fvect-cost-model=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },
        AllowedArg {
            .spelling = "fstack-protector-guard=", .families = DriverFamily::Any, .value = ArgValue::NoPathSeparator },

        // -- MSVC code generation ----------------------------------------------
        AllowedArg { .spelling = "EH", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "MD", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "MDd", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "MT", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "MTd", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "MP", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "LD", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "LDd", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GR", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GR-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GS", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GS-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gs", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "Gy", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gy-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gw", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gw-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GF", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GF-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GA", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gd", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gr", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gv", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gz", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GT", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GL", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "GL-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Gm-", .families = DriverFamily::Msvc },
        // `/Z7` and no other debug-info selector. `/Zi` and `/ZI` make MSVC write a
        // PDB BESIDE the object, and only the object comes back -- the same rule that
        // keeps `-gsplit-dwarf` out of the GNU debug rows above, and the same one
        // `RemoteCompileArgs` applies at the other end (`MsvcSharedPdb`), which
        // refuses the whole command line rather than dispatching it. Admitting them
        // here would let a client that skipped that check receive an object whose
        // debug info names a PDB nothing hands back: wrong output rather than a
        // visible fallback, which is the worse of the two answers.
        AllowedArg { .spelling = "Z7", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Za", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Ze", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Zl", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Zg", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Zo", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Zo-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Zs", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Zp", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "Zc:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "RTC", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "fp:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "guard:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "diagnostics:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "errorReport:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "openmp", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "openmp-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "openmp:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "source-charset:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "execution-charset:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "constexpr:", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "vd", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "vm", .families = DriverFamily::Msvc, .value = ArgValue::NoPathSeparator },
        AllowedArg { .spelling = "Qspectre", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Qspectre-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Qpar", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Qpar-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Qfast_transcendentals", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "Qimprecise_fwaits", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "QIntel-jcc-erratum", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "utf-8", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "validate-charset", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "validate-charset-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "nologo", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "bigobj", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "sdl", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "sdl-", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "homeparams", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "hotpatch", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "await", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "J", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "X", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "FC", .families = DriverFamily::Msvc },
        AllowedArg { .spelling = "FS", .families = DriverFamily::Msvc },

        // Clang's "do not warn about arguments this compile did not use", which is a
        // DIAGNOSTIC switch and reaches nothing. `Any` rather than `Gnu` because
        // clang-cl is family `Msvc` and takes it too, and because this project's own
        // `PEDANTIC_COMPILER` presets add it to every clang build -- so a `Gnu`-only
        // row would make the fleet refuse every job it dispatches to itself, visibly
        // in a counter and nowhere else.
        AllowedArg { .spelling = "Qunused-arguments", .families = DriverFamily::Any },

        // -- the compile-only marker. The worker appends its own, but a client that
        // also sent one costs nothing and refusing it would be a pure fallback.
        AllowedArg { .spelling = "c", .families = DriverFamily::Any },
        AllowedArg { .spelling = "pthread", .families = DriverFamily::Any },
        AllowedArg { .spelling = "pipe", .families = DriverFamily::Any },
        AllowedArg { .spelling = "trigraphs", .families = DriverFamily::Any },
        AllowedArg { .spelling = "nostdinc", .families = DriverFamily::Any },
        AllowedArg { .spelling = "nostdinc++", .families = DriverFamily::Any },
    };

    // The other half of the stated extent. Adding a row past it is a compile error
    // already; REMOVING one is not -- the array pads itself with value-initialized
    // rows whose `families` is `None`, which match nothing and shrink the accepted
    // set without a diagnostic. An empty spelling is exactly what such a row has.
    static_assert(std::ranges::none_of(AllowedArgs, [](AllowedArg const& row) { return row.spelling.empty(); }),
                  "AllowedArgs' stated extent must equal its row count -- an empty row is a padded one");

    /// Whether an allowlist row matches an argument.
    /// @param row The row.
    /// @param body The argument with one introducer stripped, known non-empty.
    /// @param family The worker's driver family.
    /// @return True when the row applies and its shape matches.
    [[nodiscard]] bool ArgRowMatches(AllowedArg const& row, std::string_view body, DriverFamily family)
    {
        if (!Overlaps(row.families, family))
            return false;
        if (row.value == ArgValue::Bare)
            return body == row.spelling;
        if (!body.starts_with(row.spelling))
            return false;
        if (row.value == ArgValue::PrefixMapRule)
            return body.substr(row.spelling.size()).contains('=');
        // The shape rule, composed inside the prefix rather than deleted with it.
        return !body.contains('/') && !body.contains('\\');
    }

    /// What the built-in rules say about one argument, before an operator's list is asked.
    ///
    /// Private to this file: never transmitted and never persisted. THREE answers rather
    /// than a `bool`, because a pass-through has to keep the one distinction a `bool`
    /// loses: an inner argument a row REFUSES must stay refused whatever an operator lists,
    /// while one no rule recognises is exactly what `--allow-compile-arg` may extend.
    enum class BuiltInVerdict : std::uint8_t
    {
        Accepted,     ///< A built-in rule admits the argument.
        Refused,      ///< A built-in rule refuses it; no operator entry can re-admit it.
        Unrecognised, ///< No built-in rule speaks for it; only an operator entry can admit it.
    };

    /// The built-in rules' answer for one argument, in the order that makes them safe.
    /// @param arg One argument, as the driver would receive it.
    /// @param driver The driver whose grammar judges it.
    /// @return Whether the table admits, refuses, or does not recognise it.
    [[nodiscard]] BuiltInVerdict JudgeBuiltIn(std::string_view arg, DriverSpec const& driver)
    {
        if (arg.empty())
            return BuiltInVerdict::Accepted; // an empty argument names nothing and reaches no file
        if (arg.starts_with('@'))
            return BuiltInVerdict::Refused; // a response file names a path with no separator in it

        // Asked of the MAINTAINED tables rather than restated as rows here: a flag that
        // makes the compile write a second artefact is refused, because only the object
        // comes back, and so is one that makes it read a module interface, which is a file
        // on the client (#1802). `-fmodule-mapper=|program args` is on the second and makes
        // GCC spawn a subprocess, so this check is load-bearing rather than tidy.
        if (ProducesSideArtefact(arg, driver) || ReadsModuleInterface(arg, driver))
            return BuiltInVerdict::Refused;

        // The language the client states for a preprocessed input, read out of the
        // driver's OWN table rather than copied. A language added to `preprocessedInput`
        // upstream would otherwise make every such job a silent `RejectedArgument`. These
        // spellings include bare value tokens (`c++-cpp-output`) that carry no introducer,
        // so they are matched before the introducer rule below.
        for (auto const& spelling: driver.preprocessedInput)
            if (std::ranges::contains(spelling.flags, arg))
                return BuiltInVerdict::Accepted;

        // The target pin, from the one seam that spells it. Restating `--target=` here
        // would drift from `TargetPinPrefixFor` and refuse every dispatched clang job.
        if (auto const prefix = TargetPinPrefixFor(driver.targetDiscovery); !prefix.empty() && arg.size() > prefix.size()
                                                                            && arg.starts_with(prefix) && !arg.contains('/')
                                                                            && !arg.contains('\\'))
            return BuiltInVerdict::Accepted;

        // One introducer is stripped before the table is consulted, so a row covers `/O2`
        // and `-O2` alike. An argument that introduces no option at all matches nothing:
        // it is a bare word, which on a compiler's command line is an input file.
        auto const introducers = IntroducersOf(driver.family);
        if (introducers.empty() || !introducers.contains(arg.front()))
            return BuiltInVerdict::Refused;
        auto const body = arg.substr(1);

        // The refusals FIRST, so a carve-out cannot be out-voted by an allowlist prefix it
        // also matches: `-Wl,` is a `-W`, and `/analyze:plugin` would be an `/analyze`. The
        // table is the launcher's too, which is how a client learns before it asks for a
        // lease that no worker will run this argument.
        if (FindDeniedArgument(arg, driver.family) != nullptr)
            return BuiltInVerdict::Refused;

        // The carried macro map, the one `-Xclang=` the denial above lets through: judged as the
        // map it carries, and only by the driver whose carrier it is. Any other driver of the
        // family is refused it here, by rule rather than left to an operator's list.
        if (CarriedSourcePrefixMap(arg, driver.family).has_value())
        {
            auto const carried = CarriedSourcePrefixMap(arg, driver);
            return carried.has_value() ? JudgeBuiltIn(*carried, driver) : BuiltInVerdict::Refused;
        }

        // A pass-through is judged by what it passes, under the grammar that will parse
        // it -- and by the WHOLE of this function, refusals included, so an inner argument
        // a row refuses comes back `Refused` and no operator entry can buy it back. The
        // inner argument must introduce an option of its own: a bare word is an input file
        // to that driver too, and an empty one passes nothing worth having.
        //
        // BEFORE the allowlist, and that order is the structure rather than a convention: an
        // `AllowedArgs` row that happened to prefix the pass-through's spelling would
        // otherwise admit `-clang:<anything>` without the inner argument ever being judged.
        if (auto const passed = MatchPassThrough(arg, driver.family); passed.has_value())
        {
            auto const& innerDriver = DriverOf(passed->into);
            if (passed->inner.empty() || !IntroducersOf(innerDriver.family).contains(passed->inner.front()))
                return BuiltInVerdict::Refused;
            return JudgeBuiltIn(passed->inner, innerDriver);
        }

        if (std::ranges::any_of(AllowedArgs, [&](AllowedArg const& row) { return ArgRowMatches(row, body, driver.family); }))
            return BuiltInVerdict::Accepted;

        return BuiltInVerdict::Unrecognised;
    }

} // namespace

JobError JobError::RejectedArgumentNaming(std::string_view argument, std::optional<Flavor> judgedFor)
{
    std::array<std::string, 1> const arguments { std::string { argument } };
    return RejectedArgumentsNaming(arguments, judgedFor);
}

JobError JobError::RejectedArgumentsNaming(std::span<std::string const> arguments, std::optional<Flavor> judgedFor)
{
    constexpr std::string_view Predicate = " not on this worker's accepted-flag list for its driver family";

    std::vector<RefusedArgumentName> subjects;
    std::vector<std::string> names;
    subjects.reserve(arguments.size());
    names.reserve(arguments.size());
    for (auto const& argument: arguments)
    {
        auto named = PrintableArgument(argument);
        // Only while the name IS the argument: a cut or reduced name asked of the rules again is
        // a different argument, which can pass where this one did not.
        subjects.push_back(
            RefusedArgumentName { .argument = named, .judgedFor = named == argument ? judgedFor : std::nullopt });
        names.push_back(std::move(named));
    }

    // One argument keeps the sentence it always had; several are one sentence, cut where the row
    // the node raises from it would be and with the rest counted, so a client's log line stays
    // bounded however many a job carried. `subjects` keeps every one either way.
    auto detail = names.size() == 1
                      ? std::format("argument {} is{}", names.front(), Predicate)
                      : std::format("{} are{}",
                                    ListWithinCeiling("arguments",
                                                      names,
                                                      CompileCacheWire::MaxConditionDetailBytes - Predicate.size()
                                                          - std::string_view { " are" }.size()),
                                    Predicate);

    return JobError { .reason = JobRefusal::RejectedArgument,
                      .detail = std::move(detail),
                      .subjects = std::move(subjects),
                      .killed = std::nullopt };
}

JobError JobError::KilledCompile(Platform::CompileKill kill,
                                 std::string_view sourceName,
                                 std::optional<std::uint64_t> heldBytes)
{
    auto const& row = CompileKillRowFor(kill);
    return JobError { .reason = JobRefusal::CompileKilled,
                      .detail = std::format("the compiler of {} was killed ({}): {}", sourceName, row.word, row.why),
                      .subjects = {},
                      .killed = kill,
                      .killedPeakBytes = heldBytes };
}

bool IsAcceptableJobArgument(std::string_view arg, DriverSpec const& driver, std::span<std::string const> operatorAllowed)
{
    switch (JudgeBuiltIn(arg, driver))
    {
        case BuiltInVerdict::Accepted:
            return true;
        case BuiltInVerdict::Refused:
            return false;
        case BuiltInVerdict::Unrecognised:
            break;
    }

    // Operator extensions, and the ORDER is the security property rather than a
    // preference. A `DeniedArguments` row, a side-artefact flag and an argument that
    // introduces no option all answered `Refused` above -- for a pass-through's INNER
    // argument as much as for the argument itself -- so by here the table has refused
    // nothing and merely failed to RECOGNISE this spelling. That is the only thing a
    // site may extend, which is what "operator entries extend, never replace" means
    // written as code instead of as a comment.
    //
    // **The `DeniedArguments` rows for the program-invoking class exist because of this line.**
    // Until #293 those options were refused by ABSENCE, which is the same answer as
    // *unrecognised* for as long as nothing else is consulted; this is the something
    // else. The table now states them, so an operator naming `-fplugin=evil` is
    // refused by a row rather than admitted by a gap.
    //
    // Whole-argument and exact. A prefix entry would re-admit the very families the
    // `-f` space is enumerated to exclude, and the operator who wanted one flag would
    // have opened a family.
    if (std::ranges::find(operatorAllowed, arg) == operatorAllowed.end())
        return false;

    // And the shape rule applies to an operator's entry exactly as it applies inside
    // an `Allow` prefix. Defence in depth for the one class a configuration file can
    // reach: `--allow-compile-arg` refuses a separator when it is PARSED, so this is
    // the second of two doors, and a value-bearing spelling only ever reaches this
    // function through the wire. `Unrecognised` is only ever said of an argument that
    // opened with one of the family's introducers, which is the one stripped here.
    auto const body = arg.substr(1);
    return !body.contains('/') && !body.contains('\\');
}

std::string SafeSourceName(std::string_view sourceName)
{
    // One component. A colon counts as a separator here even on POSIX: `C:x` is a
    // path on a Windows worker and an ordinary file name nowhere that matters, and
    // the cost of being wrong is a name, while the cost of being right is nothing.
    auto const separator = sourceName.find_last_of("/\\:");
    auto const name = separator == std::string_view::npos ? sourceName : sourceName.substr(separator + 1);

    auto const dot = name.find_last_of('.');
    auto const stem = dot == std::string_view::npos ? name : name.substr(0, dot);
    auto const extension = dot == std::string_view::npos ? std::string_view {} : name.substr(dot);

    auto const safeExtension =
        std::ranges::find(KnownExtensions, extension) != KnownExtensions.end() ? extension : DefaultExtension;

    if (!IsSafeStem(stem))
        return std::string { DefaultStem } + std::string { safeExtension };
    return std::string { stem } + std::string { safeExtension };
}

namespace
{
    /// The longest value this worker will spell into a mapping rule.
    ///
    /// ONE ceiling, and the two-number version it replaced was wrong about which value
    /// it was bounding.
    ///
    /// The reasoning was "a replacement is a relative path a build tree produces, a
    /// directory is an absolute one", so 256 against 4096. That is true of a RULE's
    /// `<to>` and false of what actually arrives here. `MappedCompileDirectory` sends
    /// `<to>` plus the working directory's tail past the matched prefix:
    ///
    ///     .replacement = <to> + workingDirectory.substr(match->value.size())
    ///
    /// so its length tracks the DIRECTORY, not the rule. Mapping at a shallow prefix is
    /// standard reproducible-build practice -- `-fdebug-prefix-map=/home/ci=.` -- and a
    /// deep enough build directory under one then derives a replacement past 256 bytes
    /// while the directory itself is unremarkable. Every COMPILE for that build was then
    /// refused, the client fell back to compiling locally, and the build stopped
    /// distributing entirely. The refusal also blamed a client ARGUMENT for a value this
    /// side derived from one.
    ///
    /// 4096 for both, because the question these guard is command-line length rather
    /// than filesystem length: neither value is ever opened, and the replacement cannot
    /// exceed its directory by more than the rule's own `<to>`. A value at the ceiling
    /// is still spelled into `-fdebug-prefix-map=<from>=<to>` well inside every
    /// platform's argument limit.
    constexpr std::size_t MaxRuleValue = 4096;

    /// The path-mapping row @p family accepts, if it has one.
    ///
    /// Read off the table BEFORE anything is validated against it, so which families
    /// accept the flag, how it is spelled and what separates `<from>` from `<to>` stay
    /// one fact -- and so the separator check below can ask the ROW rather than rely on
    /// an alphabet that happens to omit today's separator. A family with no row is a
    /// worker that cannot express a mapping at all: `cl` has no path-map switch, and
    /// clang-cl's CodeView records are not remapped by one.
    /// @param family This worker's own driver family.
    /// @return The row, or null.
    [[nodiscard]] PathValueFlag const* PrefixMapRowFor(DriverFamily family)
    {
        auto const row = std::ranges::find_if(PathValueFlags(), [family](PathValueFlag const& candidate) {
            return candidate.role == PathValueRole::PrefixMap && Overlaps(candidate.families, family);
        });
        return row == PathValueFlags().end() ? nullptr : &*row;
    }

    /// Whether @p value can be spelled inside a rule built from @p row.
    ///
    /// **Length as well as shape**, and both callers rely on that -- the ceiling used to
    /// be an explicit check beside each caller's own, which is one rule in two places
    /// and left the two callers disagreeing about which came first. A value too long is
    /// unspellable for the same reason a value carrying the separator is: it cannot go
    /// on a command line as this rule.
    ///
    /// The shape rule, spelled the way `IsSafeStem` above spells its own: an explicit
    /// alphabet read from a capturing lambda, and no `<cctype>`. `std::isalnum` is
    /// locale-dependent, which is the exact hazard the note under `IsSafeStem` records
    /// for `std::tolower` -- a rule that answers differently on two workers is how one
    /// machine refuses what the next accepts.
    ///
    /// Two things are why this is not `IsSafeStem` itself. Bytes at or above 0x80 are
    /// ALLOWED, because none of these ever becomes a path here and a build directory
    /// with a non-ASCII component is ordinary; and `/`, `\`, `:` are allowed, which a
    /// name that becomes a file must refuse. `:` because a Windows absolute path begins
    /// `C:\` and a GNU-layout driver on Windows is an ordinary client -- without it,
    /// such a client's own directory was refused before the driver family was even
    /// consulted, so the refusal named the wrong end of the fleet.
    ///
    /// The row's own separator is excluded HERE rather than left to the alphabet, so
    /// the guard cannot fail open when the table grows: `CmdLine.hpp` names the row it
    /// expects next -- `-fprofile-prefix-map`, a `<path>:<something>` spelling -- and
    /// `:` is in that alphabet. gcc cuts `<from>=<to>` at the last separator and clang
    /// at the first, so a value carrying one is a rule the two drivers read differently
    /// (measured: `/tmp/l506b/eq=sign` mapped to `.` gives `.` on gcc 14 and
    /// `sign=.=sign` on clang 20 -- a WRONG compilation directory, not a missing one).
    /// @param value What would go on one side of the rule.
    /// @param row The prefix-map row the rule is built from.
    /// @return True when it can be spelled unambiguously.
    [[nodiscard]] bool SpellableInRule(std::string_view value, PathValueFlag const& row)
    {
        constexpr std::string_view Allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789./\\:_-+~";
        return value.size() <= MaxRuleValue && std::ranges::none_of(value, [&](char c) {
                   return c == row.valueTailSeparator || (static_cast<unsigned char>(c) < 0x80 && !Allowed.contains(c));
               });
    }

    /// `<flag><sep><from><sep><to>`, from the row's own spelling and separator.
    ///
    /// The separator appears twice -- once joining the flag to its value, once inside
    /// that value -- and this spells both from the row's own `valueTailSeparator`. That
    /// is one character for every row the table can currently hold, and it is an
    /// assumption rather than a fact, so `CompileJob_test` pins the join DIRECTLY.
    /// Re-parsing what this emits does not pin it: `StripJoinSeparator` accepts every
    /// character in `JoinSeparators` by design, so a rule joined with `:` parses back
    /// with the same head and the same tail. All five of that guard's assertions passed
    /// with this line broken.
    /// @param row The prefix-map row.
    /// @param from What the compiler will match.
    /// @param to What it will record instead.
    /// @return The argument.
    [[nodiscard]] std::string PrefixMapRule(PathValueFlag const& row, std::string_view from, std::string_view to)
    {
        return std::format("{}{}{}{}{}", row.spelling, row.valueTailSeparator, from, row.valueTailSeparator, to);
    }
} // namespace

std::optional<std::string> WorkerSourceNameRule(std::string_view scratchSourcePath,
                                                std::string_view clientSourceName,
                                                DriverFamily family)
{
    // Nothing to map to. Not reachable from an honest client -- a compile has a source
    // -- but this is a field off a socket and the answer is the same as every other
    // "cannot be spelled" below: no rule, which is what the fleet did before #660.
    if (clientSourceName.empty() || scratchSourcePath.empty())
        return std::nullopt;

    auto const* row = PrefixMapRowFor(family);
    if (row == nullptr)
        return std::nullopt;

    // **A name the CLIENT sent that cannot be spelled: no rule, and no refusal.** That is
    // the difference between this and `WorkerPrefixMapRules` below. That one is honouring
    // a mapping the client ASKED for, so silently skipping it would return an object
    // whose compilation directory disagrees with a locally built one -- #506 itself.
    // Nothing asked for this: it repairs a name the worker's own scratch layout put into
    // the object, and a source file called `my file.cpp` is completely ordinary.
    // Refusing those would stop distributing whole translation units to improve a debug
    // record.
    //
    // The `=` case is the one worth naming, because skipping it is the NARROW choice
    // rather than the lazy one: gcc cuts `<from>=<to>` at the last separator and clang
    // at the first, so such a rule records a name neither machine has -- a wrong recorded
    // name rather than the worker's, which is worse than the defect.
    if (!SpellableInRule(clientSourceName, *row))
        return std::nullopt;

    // **This worker's OWN scratch path failing the same test is a different fault**, and
    // the two were briefly one branch, which is how it comes to be treated as ordinary.
    // A client's odd file name is ordinary; a scratch ROOT carrying a space or an `=` is
    // the operator's `--scratch-root`, and skipping here silently restores `job-N` in
    // every dispatched object this worker produces -- nondeterministically, under one
    // cache key, with nothing counting it.
    //
    // Still skipped rather than refused, because refusing would take a whole machine out
    // of the fleet for a debug record. But it is a startup-time property of a path chosen
    // once, not a per-job accident, so the place to say it is startup, in front of the
    // operator -- which is this repository's own rule about degradation decided per
    // request. That check is
    // [#810](https://github.com/LASTRADA-Software/pace/issues/810); until it lands
    // this is a known silent case, recorded here rather than left looking deliberate.
    if (!SpellableInRule(scratchSourcePath, *row))
        return std::nullopt;

    // **The client's value goes in RAW, and that is the point rather than an oversight.**
    // The left-hand side is `scratchSourcePath`, the sanitized path this compile is
    // actually handed; the right-hand side is what the object should RECORD, which is the
    // client's own spelling and therefore a PATH (#800).
    //
    // **Do not route it through `SafeSourceName`.** That is the plausible wrong repair --
    // the header next door described this field as a base name long after #800 stopped it
    // being one (#907) -- and it fails silently: `SafeSourceName` strips to the last
    // separator, so the object would record `tu.cpp` rather than the client's path, with
    // every test that checks the on-disk FILE NAME still green. The two uses of one value
    // are sanitized differently on purpose.
    //
    // What bounds this half is `SpellableInRule` above plus the payload cap. That is the
    // right SHAPE of defence here because the value never names a file the worker opens:
    // it reaches a command line and then a debug record, where a character restriction is
    // what matters and a path-component check would only destroy the answer.
    return PrefixMapRule(*row, scratchSourcePath, clientSourceName);
}

std::expected<std::optional<std::string>, JobError> WorkerSourcePathRule(std::string_view clientSourcePath,
                                                                         std::string_view replacement,
                                                                         DriverFamily family)
{
    // The client mapping nothing is the ordinary case -- a relative source argument
    // matches no `-fdebug-prefix-map` rule -- and it must not become a refusal or a
    // worker-chosen default, exactly as an absent compilation directory must not.
    if (clientSourcePath.empty() && replacement.empty())
        return std::optional<std::string> {};

    // **Both directions of half a pair are refused here, where a DIRECTORY's are not.**
    // `-fdebug-prefix-map=<builddir>=` maps a build root to nothing and is a standard
    // reproducible-build spelling, so `WorkerPrefixMapRules` reads the directory alone
    // as saying whether a mapping is in force. A source FILE mapped to nothing is not a
    // spelling of anything -- it would make the driver record an empty name -- and a
    // replacement with no left-hand side would map everything.
    if (clientSourcePath.empty() || replacement.empty())
        return std::unexpected(JobError { .reason = JobRefusal::RejectedArgument,
                                          .detail = "a source-path replacement and the path it replaces travel "
                                                    "together; one without the other is half a rule",
                                          .subjects = {},
                                          .killed = std::nullopt });

    // From here on every way of not building a rule is NO RULE, which is
    // `WorkerSourceNameRule`'s answer and not `WorkerPrefixMapRules`'. The client did
    // ask for this one, so the choice is worth stating rather than inheriting: both
    // operands are the CLIENT's own strings, an ordinary source file called
    // `my file.cpp` cannot be spelled inside a rule, and refusing it would stop
    // distributing that translation unit to improve a debug record. What is left when
    // the rule is skipped is the pre-#883 state -- gcc recording the client's raw path,
    // which is the same on every machine that dispatches it -- rather than the
    // nondeterministic `job-N` #660 was about. Neither operand is a property of THIS
    // machine, so there is nothing here for a startup warning to report, which is what
    // #810 pairs with the scratch root.
    auto const* row = PrefixMapRowFor(family);
    if (row == nullptr)
        return std::optional<std::string> {};
    if (!SpellableInRule(clientSourcePath, *row) || !SpellableInRule(replacement, *row))
        return std::optional<std::string> {};

    return std::optional<std::string> { PrefixMapRule(*row, clientSourcePath, replacement) };
}

namespace
{
    /// The longest path `WorkerSourceNameRule` could ever be handed on a worker whose
    /// scratch root is @p root.
    ///
    /// The rule's left-hand side is not the root: it is `<root>/job-<n>/<name>`, built
    /// at `CompileJobRunner::Run` from the job counter and `SafeSourceName`. So the
    /// question "can this root be spelled" is asked about the longest such path, from
    /// the constants that build it, rather than about the root alone.
    ///
    /// It matters for the LENGTH ceiling only. Every byte the worker appends is an
    /// alphanumeric, a `-`, a `.` or a separator, all of which `SpellableInRule`
    /// accepts, so the ROOT is the only thing that can make the SHAPE unspellable --
    /// `CompileJob_test` pins that rather than leaving it as a reading of two
    /// alphabets. A root close enough to the ceiling that the tail crosses it is one
    /// where SOME jobs degrade and others do not, which is worth a warning on its own
    /// and is the conservative direction: warning where nothing would have degraded
    /// costs a line, staying silent where something does is the defect itself.
    /// @param root The claimed scratch root.
    /// @return The longest scratch source path a job on this root could produce.
    [[nodiscard]] std::string LongestScratchSourcePath(std::string_view root)
    {
        // `_nextJob` is a `std::uint64_t`, so twenty digits is the widest `job-<n>`
        // this worker can reach; the longest name is a stem at the cap plus the
        // longest extension the table holds.
        constexpr std::size_t WidestJobNumber = std::numeric_limits<std::uint64_t>::digits10 + 1;
        auto const longestExtension =
            std::ranges::max(KnownExtensions, {}, [](std::string_view extension) { return extension.size(); }).size();
        return std::format("{}/job-{}/{}{}",
                           root,
                           std::string(WidestJobNumber, '9'),
                           std::string(MaxStemLength, 'a'),
                           std::string(longestExtension, 'a'));
    }

    /// Every prefix-map row a job on @p scratchRoot could not be written into.
    ///
    /// The one derivation behind both the startup warnings and the node's condition row, so the
    /// line an operator reads while the node starts and the row they read an hour later cannot
    /// name different flags.
    /// @param scratchRoot The claimed root; empty names none.
    /// @return The rows, in table order.
    [[nodiscard]] std::vector<PathValueFlag const*> UnmappableRows(std::string_view scratchRoot)
    {
        std::vector<PathValueFlag const*> rows;
        if (scratchRoot.empty())
            return rows;

        auto const longest = LongestScratchSourcePath(scratchRoot);
        for (PathValueFlag const& row: PathValueFlags())
            if (row.role == PathValueRole::PrefixMap && !SpellableInRule(longest, row))
                rows.push_back(&row);
        return rows;
    }
} // namespace

std::vector<std::string_view> ScratchRootUnmappableFlags(std::string_view scratchRoot)
{
    std::vector<std::string_view> flags;
    for (auto const* row: UnmappableRows(scratchRoot))
        flags.push_back(row->spelling);
    return flags;
}

std::vector<std::string> ScratchRootMappingWarnings(std::string_view scratchRoot)
{
    std::vector<std::string> warnings;
    for (auto const* const unmappable: UnmappableRows(scratchRoot))
    {
        auto const& row = *unmappable;
        // The FLAG rather than the family, because the flag is what an operator can
        // search for and it names the family unambiguously; there is no family-name
        // table in this tree, and inventing one to render a warning would be a second
        // place for the two to disagree. The separator comes off the row for the same
        // reason every other consumer takes it from there.
        warnings.push_back(
            std::format("this worker's scratch root {} cannot be spelled inside a {} rule, so every object it "
                        "dispatches for a driver taking that flag records the worker's own per-job scratch path "
                        "instead of the client's source name -- different bytes for two dispatches of one "
                        "translation unit, under one cache key. Compiles are unaffected. Point TMPDIR (TEMP on "
                        "Windows) at a path carrying no whitespace, no '{}' and no control character.",
                        scratchRoot,
                        row.spelling,
                        row.valueTailSeparator));
    }
    return warnings;
}

std::expected<std::vector<std::string>, JobError> WorkerPrefixMapRules(std::string_view workerDirectory,
                                                                       std::string_view clientDirectory,
                                                                       std::string_view replacement,
                                                                       DriverFamily family)
{
    // No directory is the client saying it maps nothing, and it is the ONE case that
    // must not become a refusal or a worker-chosen default: a worker that mapped anyway
    // would hand a build that asked for nothing an object naming a directory neither
    // machine has. No rules, and no error.
    //
    // An empty REPLACEMENT is not that case. `-fdebug-prefix-map=<builddir>=` maps a
    // root to nothing and is a standard reproducible-build spelling, so the directory
    // alone is what says whether a mapping is in force. The reverse -- a replacement
    // with no directory -- is genuinely half a rule and is refused: it would map
    // everything.
    if (clientDirectory.empty() && replacement.empty())
        return std::vector<std::string> {};
    if (clientDirectory.empty())
        return std::unexpected(JobError { .reason = JobRefusal::RejectedArgument,
                                          .detail = "a compilation-directory replacement needs the directory it "
                                                    "replaces",
                                          .subjects = {},
                                          .killed = std::nullopt });

    // A family with no row is a worker that cannot honour the request at all. Refused
    // rather than skipped, unlike the source-name rule: a mapping the client ASKED for
    // and did not get is #506, an object whose compilation directory disagrees with a
    // locally built one under the same key.
    auto const* row = PrefixMapRowFor(family);
    if (row == nullptr)
        return std::unexpected(
            JobError { .reason = JobRefusal::SpawnFailed,
                       .detail = "this worker's driver family has no path-mapping switch, so a dispatched object "
                                 "cannot record the compilation directory the client asked for",
                       .subjects = {},
                       .killed = std::nullopt });

    // ALL THREE values, through the same predicate `WorkerSourceNameRule` uses -- two
    // copies of one alphabet is two chances to diverge -- and the two halves are
    // attributed differently on purpose: a value the client sent is the CLIENT's fault,
    // this worker's own directory is the WORKER's. Blaming a client for a property of
    // the machine it was sent to sends an operator to the wrong end of the fleet.
    if (!SpellableInRule(clientDirectory, *row))
        return std::unexpected(JobError::RejectedArgumentNaming(clientDirectory, std::nullopt));
    if (!SpellableInRule(replacement, *row))
        return std::unexpected(JobError::RejectedArgumentNaming(replacement, std::nullopt));
    if (workerDirectory.empty() || !SpellableInRule(workerDirectory, *row))
        return std::unexpected(
            JobError { .reason = JobRefusal::SpawnFailed,
                       .detail = "this worker's own compile directory cannot be spelled inside a mapping rule, so no "
                                 "unambiguous rule exists",
                       .subjects = {},
                       .killed = std::nullopt });

    auto const ruleFor = [&](std::string_view directory) {
        return PrefixMapRule(*row, directory, replacement);
    };

    // **The worker's own rule is DROPPED when it would also match the client's
    // directory**, and that is not a nicety -- it is the difference between a mapped
    // object and a corrupted one.
    //
    // A prefix-map rule appends the unmatched tail, so `<from>` = `/` rewrites
    // `/home/ci/build` to `.home/ci/build` and `/usr/include/...` to `.usr/include/...`
    // -- every absolute path in the object. And `/` is the production value: the shipped
    // `pace-node.service` sets no `WorkingDirectory=`, so systemd starts
    // the node in `/`, and `PosixDaemonHost` calls `chdir("/")` on the daemonize path.
    //
    // Measured on gcc 14.2.0, node in `/`, both rules present with this one last:
    // `DW_AT_comp_dir` came back `.tmp/l506d/client` and every system header read
    // `.usr/include/...`. That is a WRONG object under a correct key -- strictly worse
    // than the unmapped directory #506 is about.
    //
    // Dropping it rather than refusing the job is deliberate. The client's rule still
    // lands, so the gcc case -- where the compile adopts the CLIENT's directory from the
    // preprocessed text -- is fully mapped: measured, `comp_dir` is `.`. What is left
    // is clang on such a node, whose object keeps the worker's directory, which is
    // exactly the pre-#506 state rather than a new defect. Refusing instead would cost
    // every dispatched compile on every node installed from the shipped unit, to buy a
    // case that is no worse than it was.
    //
    // The real repair is a `WorkingDirectory=` in the unit, which is packaging.
    if (clientDirectory.starts_with(workerDirectory))
        return std::vector<std::string> { ruleFor(clientDirectory) };

    // BOTH, to the same replacement. Which directory the object records is the driver's
    // answer rather than the fleet's -- gcc under `-g` puts the CLIENT's into the
    // preprocessed text and the compile adopts it, clang leaves this worker's showing --
    // so mapping both gives one answer either way. The worker's own goes LAST, and by
    // the guard above it cannot contain the client's directory, so the order is free.
    return std::vector<std::string> { ruleFor(clientDirectory), ruleFor(workerDirectory) };
}

CompileJobRunner::CompileJobRunner(IProcessRunner& runner,
                                   std::filesystem::path scratchRoot,
                                   std::map<std::string, std::string> toolchains,
                                   ToolchainSurvey survey):
    _runner { runner },
    _scratchRoot { std::move(scratchRoot) },
    _toolchains { std::move(toolchains) },
    _survey { survey }
{
}

std::vector<std::string> CompileJobRunner::Fingerprints() const
{
    std::shared_lock const guard { _toolchainsMutex };
    std::vector<std::string> out;
    out.reserve(_toolchains.size());
    for (auto const& [fingerprint, compiler]: _toolchains)
        out.push_back(fingerprint);
    return out;
}

std::string CompileJobRunner::CompilerFor(std::string_view fingerprint) const
{
    // The same shared lock `Fingerprints` takes, for the same reason: `Run` and
    // `ReplaceToolchains` may be on other threads, and this is a read.
    std::shared_lock const guard { _toolchainsMutex };
    auto const it = _toolchains.find(std::string { fingerprint });
    return it == _toolchains.end() ? std::string {} : it->second;
}

void CompileJobRunner::ReplaceToolchains(std::map<std::string, std::string> toolchains)
{
    std::unique_lock const guard { _toolchainsMutex };
    _toolchains = std::move(toolchains);
    _survey = ToolchainSurvey::Completed();
}

void CompileJobRunner::ReplaceExtraAllowedArgs(std::vector<std::string> spellings)
{
    std::unique_lock const guard { _extraAllowedArgsMutex };
    _extraAllowedArgs = std::move(spellings);
}

std::expected<CompileOutcome, JobError> CompileJobRunner::Run(CompileJob const& job)
{
    // The compiler comes from THIS worker's configuration, keyed by the fingerprint
    // the client named. The client never names a program. A fingerprint this worker
    // does not have is refused rather than served with a default -- the scheduler
    // should not have sent it, and a client that reached this port directly did not
    // go through scheduling at all.
    //
    // Copied OUT of the map, under the lock, rather than kept as an iterator. The
    // map can be replaced while this job runs -- a node re-surveys when a compiler
    // is patched underneath it (#238) -- and the two uses below are far downstream,
    // after the scratch directory is created and the whole preprocessed source is
    // written. An iterator held across that is a dangling read on the line that
    // decides which program executes. A job already admitted therefore finishes
    // against the compiler it looked up, which is also the honest answer: it is what
    // the client was told it would get.
    std::string compiler;
    {
        std::shared_lock const guard { _toolchainsMutex };
        // Asked BEFORE the lookup, not after it fails, and under the same lock: the
        // two are one fact. A worker still walking its include trees has an empty map
        // for a reason that has nothing to do with the fingerprint it was handed, and
        // reporting `UnknownFingerprint` there tells an operator the fleet is matching
        // the wrong machines when the answer is "this one is still starting" (#365).
        if (!_survey.HasCompleted())
            return std::unexpected(JobError {
                .reason = JobRefusal::ToolchainSurveyInFlight, .detail = {}, .subjects = {}, .killed = std::nullopt });
        auto const found = _toolchains.find(job.fingerprint);
        if (found == _toolchains.end())
            return std::unexpected(
                JobError { .reason = JobRefusal::UnknownFingerprint, .detail = {}, .subjects = {}, .killed = std::nullopt });
        compiler = found->second;
    }

    // Derived from the worker's OWN configured compiler, never from anything the
    // client sent -- the same rule that governs which program runs. Used both to vet
    // the client's arguments against this family's allowlist and to spell the output
    // flag far below, so it is derived once here.
    auto const& driver = DriverOf(ClassifyCompiler(compiler));
    auto const family = driver.family;

    // A compiler this worker cannot classify is a WORKER fault, and it is refused as
    // the job rather than per argument. Two things go wrong otherwise. The allowlist
    // consults `IntroducersOf(None)`, which is empty, so every argument is refused --
    // reported as `RejectedArgument` and counted under it, sending an operator to look
    // at the fleet's *flags* when the answer is this node's `--toolchain`. And a job
    // with an EMPTY argument list has nothing to refuse, so it would sail past the
    // loop and spawn a driver whose command-line dialect this worker does not know.
    // Its OWN reason since #264. `SpawnFailed` was the honest answer while this had
    // no wire code and no counter of its own -- right for the client, which compiles
    // elsewhere either way, and wrong for the operator, who was sent to check a path
    // when the fault is a toolchain this build cannot classify.
    if (family == DriverFamily::None)
        return std::unexpected(JobError { .reason = JobRefusal::CompilerUnclassified,
                                          .detail = "this worker's configured compiler matches no known driver "
                                                    "family, so its command line cannot be built safely",
                                          .subjects = {},
                                          .killed = std::nullopt });

    // Checked again here, on the receiving side, and against an ALLOWLIST -- see
    // `IsAcceptableJobArgument`. The client's filter protects an honest client from
    // dispatching something that would not work; this one protects the worker from a
    // client that is not honest. Trusting the client's check would mean the worker is
    // secured by code running on the caller's machine -- and the client's check is a
    // shape rule that admits every program-invoking option carrying no path
    // separator, which is exactly the surface this must not expose.
    // Copied out under the lock rather than held by reference, for the reason the
    // toolchain lookup copies: a reload may replace the set while this job is still
    // deciding, and a job must be judged by one set rather than by two halves of two.
    std::vector<std::string> extraAllowed;
    {
        std::shared_lock const guard { _extraAllowedArgsMutex };
        extraAllowed = _extraAllowedArgs;
    }
    // EVERY argument, not the first (#1681). Stopping at the first named one argument per
    // refusal, so an operator admitting it met the next only after a reload: four rounds for one
    // clang-cl line. Each refused argument is named once, in the order the job carried them.
    std::vector<std::string> refused;
    std::unordered_set<std::string_view> seen;
    for (auto const& arg: job.args)
        if (!IsAcceptableJobArgument(arg, driver, extraAllowed) && seen.insert(arg).second)
            refused.push_back(arg);
    // And the whole LINE, which no argument decides alone: a compiler that reopens the original
    // source by path (GCC's contracts, on by default under `-std=c++26`) finds none here, and the
    // object it writes is not the client's. No `--allow-compile-arg` reaches this.
    if (auto const* const row = ExternalInputDependence(job.args, driver);
        row != nullptr && seen.insert(row->spelling).second)
        refused.emplace_back(row->spelling);
    if (!refused.empty())
        return std::unexpected(JobError::RejectedArgumentsNaming(refused, driver.flavor));

    // Every path below is the worker's. Nothing the client sent decides where a byte
    // lands -- not the source name, not the object name, not the directory.
    std::error_code ec;
    auto const scratch = _scratchRoot / std::format("job-{}", _nextJob.fetch_add(1, std::memory_order_relaxed));
    std::filesystem::create_directories(scratch, ec);
    if (ec)
        return std::unexpected(
            JobError { .reason = JobRefusal::ScratchUnavailable, .detail = {}, .subjects = {}, .killed = std::nullopt });

    // Removed however this returns, including on a refusal below: a worker that
    // leaked a directory per job would fill its disk in a long-running build.
    class ScratchGuard
    {
      public:
        explicit ScratchGuard(std::filesystem::path path) noexcept:
            _path { std::move(path) }
        {
        }
        ~ScratchGuard()
        {
            std::error_code ignored;
            std::filesystem::remove_all(_path, ignored);
        }
        ScratchGuard(ScratchGuard const&) = delete;
        ScratchGuard& operator=(ScratchGuard const&) = delete;
        ScratchGuard(ScratchGuard&&) = delete;
        ScratchGuard& operator=(ScratchGuard&&) = delete;

      private:
        std::filesystem::path _path;
    };
    ScratchGuard const guard { scratch };

    auto const source = scratch / SafeSourceName(job.sourceName);
    auto const object = scratch / "tu.o";
    {
        std::ofstream out { source, std::ios::binary };
        if (!out)
            return std::unexpected(
                JobError { .reason = JobRefusal::ScratchUnavailable, .detail = {}, .subjects = {}, .killed = std::nullopt });
        out.write(job.preprocessed.data(), static_cast<std::streamsize>(job.preprocessed.size()));
        if (!out.good())
            return std::unexpected(
                JobError { .reason = JobRefusal::ScratchUnavailable, .detail = {}, .subjects = {}, .killed = std::nullopt });
    }

    std::vector<std::string> argv;
    argv.reserve(job.args.size() + 7);
    argv.push_back(compiler);
    argv.insert(argv.end(), job.args.begin(), job.args.end());
    // AFTER the client's arguments, because both GNU drivers honour the LAST matching
    // rule -- so a build that carried a prefix-map of its own could not override the
    // rules this exists to add. Before `-c` and the paths below, which is cosmetic;
    // flag order against the input is not significant to either driver.
    //
    // `current_path()` is this worker's own fact and is asked for at the leaf that
    // already does the filesystem work: the compiler inherits THIS process's directory,
    // because `IProcessRunner` spawns with no directory of its own and every path here
    // is absolute. It is one of the TWO directories a dispatched object can record; the
    // other is the client's, which gcc puts inside the preprocessed text under `-g`.
    // See `WorkerPrefixMapRules` for the measurements and for why both are mapped.
    if (!job.compileDir.empty() || !job.compileDirReplacement.empty())
    {
        // The `error_code` overload, so a filesystem that cannot answer is a refusal
        // rather than an exception thrown on a worker thread. Asked only when a mapping
        // was requested: it is a syscall, and a fleet that maps nothing must not pay it
        // once per job.
        //
        // `SpawnFailed` on the precedent above -- "this worker is broken, compile it
        // elsewhere" -- which is the client's cue to compile locally and get the object
        // it actually wanted. Silently skipping the rules would instead return an object
        // whose compilation directory disagrees with a locally built one under the same
        // key, which is #506 itself.
        std::error_code cwdError;
        auto const compileDirectory = std::filesystem::current_path(cwdError);
        if (cwdError)
            return std::unexpected(JobError { .reason = JobRefusal::SpawnFailed,
                                              .detail = "this worker cannot read its own working directory, so a "
                                                        "dispatched object cannot record the compilation directory "
                                                        "the client asked for",
                                              .subjects = {},
                                              .killed = std::nullopt });

        // Through `CompilerWorkingDirectory` for the same reason the client's side is:
        // the rule this builds has to match what the compiler about to be spawned will
        // report, and that is `$PWD` rather than `getcwd(3)` whenever the two name one
        // directory. A node whose working directory is reached through a symlink would
        // otherwise emit a rule its own driver never matches, and the object would keep
        // the worker's absolute path with every counter reading normal. The
        // measurements are on `CompilerWorkingDirectory`; the child inherits this
        // process's environment, so the `PWD` read here is the one it will see.
        auto rules = WorkerPrefixMapRules(
            CompilerWorkingDirectory(compileDirectory.string()), job.compileDir, job.compileDirReplacement, family);
        if (!rules.has_value())
            // Whichever fault it was, named where it was decided: the refusal knows
            // which of the two values it refused, where a caller reconstructing that
            // from emptiness would name the wrong half.
            return std::unexpected(rules.error());
        argv.insert(argv.end(), std::make_move_iterator(rules->begin()), std::make_move_iterator(rules->end()));
    }

    // **LAST, after the compilation-directory rules, and the order decides whether this
    // works at all** (#660).
    //
    // clang takes `DW_AT_name` from the INPUT FILE PATH, so a dispatched object recorded
    // this worker's scratch -- `job-7/tu.cpp`, a directory that exists on no developer's
    // machine and whose counter advances between two dispatches of the SAME translation
    // unit. Two objects, one cache key, and which bytes win a race. gcc is unaffected:
    // it takes the name from the `#line` marker, so it already records what a local
    // compile does.
    //
    // Both drivers honour the LAST matching rule, and the worker's own directory rule
    // above matches the scratch path whenever the scratch root lies under it. Measured
    // on clang 22.1.8, worker rule `<workerDir>=.` and this one both present: with this
    // rule FIRST the object records `./scratch/job-7/tu.cpp` -- still broken -- and with
    // it LAST, `../src/tu.cpp`, identical to a locally built object's, with
    // `DW_AT_comp_dir` still `.`. Same reading on gcc 16.2.1. Two dispatches under
    // different job numbers then produce byte-identical objects; unmapped they differ.
    //
    // It is emitted independently of the block above, because it answers a different
    // question: that one honours a mapping the client ASKED for, this one repairs a name
    // this worker's own scratch layout put into the object. A build that maps nothing at
    // all still gets a dispatched object naming `job-N`.
    //
    // `source`, not the client's field: the rule's left-hand side must be the path this
    // compile is actually handed, which is the sanitized one. `SafeSourceName` may have
    // renamed it, and mapping the whole path rather than the directory is what makes
    // that irrelevant -- the recorded name is the client's spelling either way.
    // BEFORE the source-NAME rule and AFTER the compilation-directory ones, and the
    // sandwich is what makes all three work together (#883).
    //
    // gcc reads `DW_AT_name` from the `#line` marker, which names the CLIENT's path --
    // a string no rule built from this worker's scratch root can match, which is why
    // #660's rule closes clang and leaves gcc recording the producing checkout. The
    // client sends both halves; this spells the rule.
    //
    // Its replacement is already the answer of every client-side rule applied in order,
    // so it must outrank the compilation-directory rule whenever both match one path --
    // an in-tree build's source lies under its build directory. #660's rule stays LAST
    // for the reason its own block gives.
    auto sourceRootRule = WorkerSourcePathRule(job.sourceRoot, job.sourceRootReplacement, family);
    if (!sourceRootRule.has_value())
        return std::unexpected(sourceRootRule.error());
    if (sourceRootRule->has_value())
        argv.push_back(*std::move(*sourceRootRule));

    auto const sourcePath = source.string();
    if (auto rule = WorkerSourceNameRule(sourcePath, job.sourceName, family); rule.has_value())
        argv.push_back(*std::move(rule));

    // The compile action and the output are the worker's to name, which is why the
    // client's `RemoteCompileArgs` dropped both rather than passing them through.
    //
    // The OUTPUT flag comes from the driver family, because `-o` is not universal:
    // `cl` does not accept it. Hard-coding it meant MSVC quietly wrote `tu.obj`
    // beside the source, exited 0, and this worker then found nothing at the path
    // it had asked for and refused the job as ScratchUnavailable -- so
    // distribution never worked on Windows, and said "storage write failed" about
    // it. `-c` needs no such treatment: MSVC drivers accept `-` for every option,
    // so it means the same to both families.
    //
    // `family` was derived once at lookup from the worker's OWN configured compiler,
    // never from anything the client sent -- the same rule that governs which program
    // runs, and which vetted the arguments above.
    argv.emplace_back("-c");
    argv.push_back(sourcePath);
    // Fused, which both families accept and which is the only form MSVC documents
    // for `/Fo`.
    argv.push_back(std::string { ObjectOutputPrefixFor(family) } + object.string());

    // Recorded HERE, from the vector that is about to be spawned and the text that
    // was just written to scratch -- not in `WorkerProtocol` from the decoded request.
    // That placement is the whole mechanism: at the wire layer two crossed requests are
    // both still pristine, so a digest taken there agrees with whatever it is compared
    // against. Taken from `argv`'s own client slice rather than from `job.args` again,
    // so anything that ever edits the vector between here and the spawn is followed
    // rather than described. See `CompileCorrelation` (#280).
    auto const correlation =
        CompileCorrelation(CorrelatedCompile { .preprocessed = job.preprocessed,
                                               .args = std::span<std::string const> { argv }.subspan(1, job.args.size()),
                                               .fingerprint = job.fingerprint,
                                               .sourceName = job.sourceName,
                                               .compileDir = job.compileDir,
                                               .compileDirReplacement = job.compileDirReplacement,
                                               .sourceRoot = job.sourceRoot,
                                               .sourceRootReplacement = job.sourceRootReplacement });

    auto run = _runner.RunCaptureSplit(argv);
    if (run.exitCode == NotSpawned)
        // The compiler could not be spawned at all. Deliberately NOT reported as a
        // failed compile: the client must be able to tell "this worker is broken"
        // from "your code does not compile", because only the second is its answer.
        return std::unexpected(
            JobError { .reason = JobRefusal::SpawnFailed, .detail = {}, .subjects = {}, .killed = std::nullopt });

    // A compiler that was KILLED answered nothing about the code, so it is refused rather than
    // returned with its 137: as an outcome, a TU that compiles would reach its client as a compiler
    // failure. Its peak rides the refusal as what it HELD -- cut short, a lower bound, which the client
    // settles its admission with so its requeue is charged at least that (#1770); it is never reported as
    // a measurement. Named by `source`'s file name, which is `SafeSourceName`'s output and never the
    // client's bytes.
    if (run.killed.has_value())
        return std::unexpected(JobError::KilledCompile(*run.killed, source.filename().string(), run.peakMemoryBytes));

    CompileOutcome outcome {
        .exitCode = run.exitCode,
        .object = {},
        .stdoutText = std::move(run.out),
        .stderrText = std::move(run.err),
        .correlation = correlation,
        .peakMemoryBytes = run.peakMemoryBytes,
    };
    if (run.exitCode == 0)
    {
        auto bytes = ReadFileBytes(object);
        if (!bytes.has_value())
            // The compiler said it succeeded and produced nothing readable. Refused
            // rather than returned as an empty object, which the client would write
            // to disk and cache.
            return std::unexpected(
                JobError { .reason = JobRefusal::ScratchUnavailable, .detail = {}, .subjects = {}, .killed = std::nullopt });
        outcome.object = *std::move(bytes);
    }
    return outcome;
}

} // namespace Pace::Cc
