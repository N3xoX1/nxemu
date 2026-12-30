// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys {

// Patch sets (.nxpatch in a mod's exefs folder), format 1: code patches for the module with the given build id, each
// of which may replace one instruction with several. The format grew out of totk-pc-recomp's patch files
// (recomp/patches.py): their set and site lines read as they are. Fields are separated by spaces; # starts a comment.
//
// The header comes first, before any param, bind, set or site line:
//
//   @nsobid-<build id>                                  the module's build id (trailing zeros may be left out); a file
//                                                       patches one build
//   @nxpatch <format>                                   optional: the format, 1 without the line; a file of a later
//                                                       format than this build reads is ignored
//   @version <text>                                     optional: the game version, shown in logs and the add-ons
//                                                       list; the build id alone decides what applies
//   @requires <feature>...                              optional: what the file's sets read that the emulator
//                                                       provides (Feature). The file is ignored when this build lacks
//                                                       one or does not know its name. A file that reads the patch
//                                                       page names what it reads: frame_step (+0 to +12 and +24),
//                                                       gpu_list_counts (+16 and +20).
//   @changes_shaders                                    optional: the sets change shaders, render states or draws of
//                                                       the game (a resolution, a graphics change), so the shader
//                                                       recipes recorded while they apply are not the game's own and
//                                                       recording stops while the file is enabled. Without it the
//                                                       file keeps recording on (a frame rate, a timing fix), unless
//                                                       its mod.json says otherwise (core/file_sys/code_mods.h).
//   @keeps_shaders                                      optional: says the default out loud (files of older builds,
//                                                       where recording stopped without it).
//
// The body:
//
//   set <name> <env> <default> [ordered] [<param>=<value>[,<value>]...]
//                                                       a patch set, on when <default> is 1; the environment
//                                                       variable <env> (0 or 1) overrides it, - for none. ordered is
//                                                       read and has no effect (recomp's load order of mods). Each
//                                                       condition keeps the set on only while the parameter has one
//                                                       of the listed values (read at game start).
//   site <set> <module> <offset> <original> <word>...   at module offset <offset> (hex, from the start of .text),
//                                                       whose instruction must be <original>, run the words instead
//   param <name> <default> <value>...                   a choice the add-ons list offers (2 to MaxParamValues tokens of
//                                                       letters, digits, '.', '_' and '-'); <default> is one of them;
//                                                       kept per game and mod
//   bind <param> present_rate                           while the file's sets are applied, the game is shown at the
//                                                       value (Hz, a whole number from MinPresentRate to
//                                                       MaxPresentRate) instead of 60 Hz. For a game that steps by
//                                                       the measured frame time (the frame step below): it then runs
//                                                       at that frame rate.
//   bind <param> page <offset>                          the value is written to the patch page at <offset> (hex,
//                                                       4-aligned, from FirstParamOffset) as a 32-bit integer: the
//                                                       value itself when every value of the parameter is a whole
//                                                       number, else the index of the value
//
// A parameter that no set names is live: it can change while the game runs, as only its bindings read it. A file's
// bindings take effect only when every set of the file that is on applied: a game version the file does not patch,
// or a set left out, leaves the game as it is.
//
// Words are the 32-bit values of AArch64 instructions in hex, as a disassembler shows them (not their bytes in
// memory); only 64-bit modules are patched. A word is encoded as if it were at the site, or is one of:
//   @page:x<n>          adrp x<n> to the patch page
//   <branch>@<n>        a b, b.cond, cbz, cbnz, tbz or tbnz (its offset field is ignored) to word <n> of the site,
//                       from 0; <n> equal to the number of words is the branch back after the site. Any word may be
//                       one: a cave can hold loops and skips.
// Otherwise only the last word may branch: a b, bl, b.cond, cbz, tbz (to where its encoding at the site points; to the
// site itself runs the words again from the first), or a br, blr or ret. A site of one word is patched in place; a
// site of more words branches to a cave the loader places in the cave pages after the module, holding the words and
// a branch back to the instruction after the site, so patches never name cave addresses and never share one.
//
// The patch page is the page after the module's .bss, read-write, for values the emulator writes for patches to
// read. At every present the frame step (nxemu-os core/frame_step.h) writes at its start: +0 the step in 30 Hz
// frames, +4 the step in seconds, +8 the step in 60 Hz frames (floats), +12 1 while a video plays, else 0 (a 32-bit
// integer); +16 and +20 count the GPU command lists finished and submitted, +24 holds the whole 60 Hz ticks of the
// frame, fractions carried to the next (32-bit integers). +0 to FirstParamOffset is the emulator's.
// Without a writer (page_written) the loader leaves out sets that read it. The cave pages follow it in the
// same read-write region: Horizon's rtld takes every executable region for a module. With native code execution the
// host runs the caves, so they start on a host page (cave_alignment) after that region, unmapped for the guest and
// executable for the host, as the native code patcher's section is. The patcher rewrites only a cave's svc words,
// so a set is left out when a cave word is another exception, a system instruction or register other than a hint,
// a barrier, NZCV, FPCR or FPSR, or an exclusive: wider than what the patcher rewrites, to stay on the safe side.
//
// A set is applied whole or not at all: it is left out when a site does not hold its original instruction (another
// game version, an IPS or IPSwitch patch changed it), when an earlier set already patched one of its sites, or when
// a word cannot run from a cave. Files are read in the order of their mods' folder names, then their own names, and
// sets in file order: the first set to patch a site keeps it.
//
// Lines of recomp's own runtime: spin, hook, stub, seed and entry are ignored (hints for its code generator); plugin,
// expect, orig and code leave out the set they name, which needs that runtime. Any other line, or an unknown
// directive (@...), makes the file ignored: a later format adds lines only with a higher @nxpatch.
//
// Limits, each logged when hit: MaxFileSize per file, MaxSitesPerFile, MaxWordsPerSite, MaxCaveBytes per module.
class PatchSets
{
public:
    static constexpr uint32_t PageSize = 0x1000;
    static constexpr uint64_t MaxFileSize = 1 << 20;
    static constexpr size_t MaxSitesPerFile = 4096;
    static constexpr size_t MaxWordsPerSite = 64;
    static constexpr uint32_t MaxCaveBytes = 1 << 20;
    static constexpr int Format = 1;
    static constexpr size_t MaxParamsPerFile = 8;
    static constexpr size_t MaxParamValues = 16;
    static constexpr uint32_t MinPresentRate = 20;
    static constexpr uint32_t MaxPresentRate = 240;
    // The frame step writes the start of the patch page (up to +24); parameters go from here
    static constexpr uint32_t FirstParamOffset = 0x40;

    // The chosen value of each parameter, by name; a parameter without one keeps its default
    using ParamValues = std::vector<std::pair<std::string, std::string>>;

    // A patch set file, the mod it belongs to and the values chosen for its parameters
    struct File
    {
        VirtualFile file;
        std::string mod;
        ParamValues values;
    };

    // A parameter as a file declares it
    struct Param
    {
        std::string name;
        std::string default_value;
        std::vector<std::string> values;
        // No set names it: it can change while the game runs
        bool live{};
    };

    // What a parameter drives outside the sets (bind line)
    struct Binding
    {
        enum class Kind
        {
            PresentRate,
            Page,
        };
        std::string mod;
        std::string param;
        Kind kind{};
        uint32_t offset{}; // Page: the offset in the patch page
        std::vector<std::string> values;
        std::string value; // the chosen one
        bool live{};
    };

    // The number a binding writes for one of its parameter's values: the value when it is a whole number, else its
    // index; nullopt for a value the parameter does not have
    [[nodiscard]] static std::optional<uint32_t> BindingValue(const Binding & binding, const std::string & value);

    // What the emulator provides for patch sets
    struct Support
    {
        // Something in this build writes the patch page; without it, sets that read the page are left out
        bool page_written{};
        // The host runs the caves (native code execution): leave out sets with a cave word it cannot run there
        bool native_code{};
        // The native code patcher rewrites the caves' svc words
        bool native_svc{};
        uint32_t max_svc_id{};
        // The caves start, and end, on this boundary after the patch page: the host page with native code execution
        uint32_t cave_alignment{PageSize};
        // What this build provides for @requires (Feature bits)
        uint32_t features{};
    };

    // @requires names
    enum Feature : uint32_t
    {
        FrameStep = 1 << 0,     // frame_step: the patch page +0 to +12 and +24, written at every present
        GpuListCounts = 1 << 1, // gpu_list_counts: the patch page +16 and +20, the GPU command lists finished and submitted
    };
    // The Feature bit of a @requires name, 0 for a name this build does not know
    [[nodiscard]] static uint32_t FeatureBit(const std::string & name);

    // Reads the patch set files of the enabled mods for the module with this build id (hex, trailing zeros
    // optional). Deterministic: the layout pass and the load pass see the same reservation.
    PatchSets(const std::vector<VirtualFile> & files, const std::string & build_id, const std::string & module_name, Support support);
    PatchSets(const std::vector<File> & files, const std::string & build_id, const std::string & module_name, Support support);

    // The parameters a patch set file declares, for any build id (the add-ons list). Empty when it has none, or when
    // the file is malformed or of a later format.
    [[nodiscard]] static std::vector<Param> FileParams(const VirtualFile & file);

    // The @version of a patch set file, or empty when it has none (the add-ons list)
    [[nodiscard]] static std::string FileVersion(const VirtualFile & file);

    // Whether a patch set file says @changes_shaders: its sets change the game's shaders, render states or draws, so
    // shader recording stops while it applies (core/file_sys/code_mods.h)
    [[nodiscard]] static bool FileChangesShaders(const VirtualFile & file);

    // Each set a patch set file names and whether its default and environment variable leave it on, a line of
    // "<name>=<0|1>" each, for any build id. Empty when the file has none.
    // values: the chosen parameter values, which turn on or off the sets that name them.
    [[nodiscard]] static std::string FileSetSwitches(const VirtualFile & file, const ParamValues & values = {});

    // True when no set that is on has a site for this module
    [[nodiscard]] bool Empty() const;

    // Bytes to reserve after the module's image: the patch page then the cave pages; 0 when the sets that are on
    // patch in place only and do not read the patch page. The patch page must then start on cave_alignment.
    [[nodiscard]] uint32_t ReservedSize() const;

    // Where the reservation goes after a module image that ends at image_end (module-relative, on a guest page):
    // the patch page, and how much the data segment and the image grow. Without a reservation nothing moves or grows.
    struct Layout
    {
        uint32_t page_offset{};
        uint32_t data_growth{};
        uint32_t image_growth{};
    };
    [[nodiscard]] Layout Reserve(uint32_t image_end) const;

    // The cave pages, from the patch page: where they start and their size (0 without caves)
    [[nodiscard]] uint32_t CaveOffset() const;
    [[nodiscard]] uint32_t CaveSize() const;

    // Logs what reading the files left out (malformed lines, sets that read an unwritten patch page). Kept apart
    // from the constructor, which both loader passes run, so the load pass reports them once.
    void LogProblems() const;

    // Patches the module image (module-relative: offset 0 is the start of .text). page_offset is the patch page,
    // followed by the cave pages. Each set is encoded and checked whole before any of it is written, so a set whose
    // site does not hold its original instruction, or whose word cannot run from a cave, changes nothing. Returns
    // whether an applied set reads the patch page. report: log each set's result (the load pass).
    bool Apply(std::span<uint8_t> image, uint32_t page_offset, bool report = true);

    // After Apply: the bindings of the files whose sets that are on for this module all applied
    [[nodiscard]] const std::vector<Binding> & AppliedBindings() const
    {
        return m_applied_bindings;
    }

private:
    struct Word
    {
        uint32_t value{};
        int page_reg{-1}; // >= 0: adrp x<page_reg>, patch page
        int label{-1};    // >= 0: a branch to word <label> of the site (<branch>@<n>)
    };
    struct Site
    {
        size_t set{};
        uint32_t offset{};
        uint32_t original{};
        std::vector<Word> words;
        int line{};
    };
    struct Set
    {
        std::string name;
        std::string file; // file name, then " (<version>)" when the file has one
        size_t file_index{};
        bool enabled{};
        // On by its switch and parameters; enabled can then still be cleared when the set cannot apply
        bool switched_on{};
        std::vector<Site> sites;
    };
    struct FileState
    {
        std::vector<Binding> bindings;
    };

    void Parse(const File & file, const std::string & build_id, const std::string & module_name);
    // The words of a multi-word site encoded for a cave at cave, then the branch back after the site; nullopt when
    // a word's target is out of its range from there
    static std::optional<std::vector<uint32_t>> CaveWords(const Site & site, uint32_t cave, uint32_t page_offset);
    // The last word is a conditional branch out of the cave, which becomes a skip and a long branch (one word more)
    static bool LongLastBranch(const Site & site);

    std::vector<Set> m_sets;
    std::vector<FileState> m_files;
    std::vector<Binding> m_applied_bindings;
    std::vector<std::string> m_problems;
    uint32_t m_cave_alignment{PageSize};
    bool m_native_code{};
    uint32_t m_features{};
    uint32_t m_cave_bytes{};
    bool m_uses_page{};
};

} // namespace FileSys
