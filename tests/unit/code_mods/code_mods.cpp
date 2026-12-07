// SPDX-License-Identifier: GPL-2.0-or-later
// The hash of the enabled mods' ExeFS patches and cheats that change the game's shaders (nxemu-loader
// core/file_sys/code_mods.h). A modded run's shader cache identity comes from it, so a change to the code those mods
// apply has to change it, and the mods that leave the shaders alone must leave it empty.
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "core/file_sys/code_mods.h"
#include "core/file_sys/vfs/vfs_vector.h"

namespace {

using FileSys::HashCodeMods;
using FileSys::ShaderCapture;

// The hash with every folder's mod.json saying "shader_capture": "off": all its files count
std::string Off(const std::vector<FileSys::VirtualDir> & dirs, bool native_code = false)
{
    return HashCodeMods(dirs, native_code, {}, std::vector<ShaderCapture>(dirs.size(), ShaderCapture::Off));
}

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::abort();
    }
}

FileSys::VirtualFile File(const std::string & name, const std::string & text)
{
    return std::make_shared<FileSys::VectorVfsFile>(std::vector<uint8_t>(text.begin(), text.end()), name);
}

FileSys::VirtualDir Dir(const std::string & name, std::vector<FileSys::VirtualFile> files)
{
    return std::make_shared<FileSys::VectorVfsDirectory>(std::move(files), std::vector<FileSys::VirtualDir>{}, name);
}

void SetEnv(const char * name, const char * value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

} // namespace

int main()
{
    Check(HashCodeMods({}).empty(), "No folders");
    Check(Off({Dir("exefs", {})}).empty(), "Empty folder");

    const std::string patch = Off({Dir("exefs", {File("60fps.nxpatch", "a")})});
    // ActiveProgramContent::code_mods holds 64 characters and a terminator
    Check(patch.size() == 64, "Hash length");
    Check(patch == Off({Dir("exefs", {File("60fps.nxpatch", "a")})}), "Stable");

    Check(patch != Off({Dir("exefs", {File("60fps.nxpatch", "b")})}), "File contents");
    Check(patch != Off({Dir("exefs", {File("other.nxpatch", "a")})}), "File name");
    Check(patch != Off({Dir("cheats", {File("60fps.nxpatch", "a")})}), "Folder kind");
    Check(patch != Off({Dir("exefs", {File("60fps.nxpatch", "a"), File("more.ips", "c")})}), "Another file");

    Check(Off({Dir("exefs", {File("a.ips", "1"), File("b.ips", "2")})}) ==
              Off({Dir("exefs", {File("b.ips", "2"), File("a.ips", "1")})}),
          "Listing order within a folder");

    // The order mods apply in can change what they do
    const auto first = Dir("exefs", {File("a.ips", "1")});
    const auto second = Dir("exefs", {File("b.ips", "2")});
    Check(Off({first, second}) != Off({second, first}), "Mod order");

    // A patch set's environment variable changes the code it applies, not the file
    const auto sets = [](const std::string & text) { return Off({Dir("exefs", {File("60fps.nxpatch", "@nsobid-1\n" + text)})}); };
    const std::string on_by_default = "set fps60 NXEMU_TEST_CODE_MODS 1\n";
    SetEnv("NXEMU_TEST_CODE_MODS", "");
    const std::string set_default = sets(on_by_default);
    SetEnv("NXEMU_TEST_CODE_MODS", "0");
    const std::string set_off = sets(on_by_default);
    Check(set_off != set_default, "Patch set switched off");
    SetEnv("NXEMU_TEST_CODE_MODS", "1");
    Check(sets(on_by_default) == set_default, "Patch set switched to what it already was");

    // Off by default, then switched on
    const std::string off_by_default = "set fps60 NXEMU_TEST_CODE_MODS 0\n";
    SetEnv("NXEMU_TEST_CODE_MODS", "");
    const std::string default_off = sets(off_by_default);
    SetEnv("NXEMU_TEST_CODE_MODS", "1");
    Check(sets(off_by_default) != default_off, "Patch set switched on");

    // Sets with their own variable, and text that is not a set
    SetEnv("NXEMU_TEST_CODE_MODS", "");
    const std::string two_sets = "set fps60 NXEMU_TEST_CODE_MODS 1\nset cloth NXEMU_TEST_CODE_MODS_2 1\n";
    SetEnv("NXEMU_TEST_CODE_MODS_2", "");
    const std::string both_on = sets(two_sets);
    SetEnv("NXEMU_TEST_CODE_MODS_2", "0");
    Check(sets(two_sets) != both_on, "Second patch set switched off");
    const std::string commented = "# set fps60 NXEMU_TEST_CODE_MODS 1\n";
    SetEnv("NXEMU_TEST_CODE_MODS", "");
    const std::string comment_default = sets(commented);
    SetEnv("NXEMU_TEST_CODE_MODS", "0");
    Check(sets(commented) == comment_default, "A set in a comment");

    // Native code execution leaves out sets the host cannot run, so it counts when there are sets, and only then
    const auto patch_dir = Dir("exefs", {File("60fps.nxpatch", "@nsobid-1\n" + on_by_default)});
    Check(Off({patch_dir}, true) != Off({patch_dir}, false), "Native code with patch sets");
    const auto ips_dir = Dir("exefs", {File("a.ips", "1")});
    Check(Off({ips_dir}, true) == Off({ips_dir}, false), "Native code without patch sets");
    Check(Off({}, true).empty(), "Native code without mods");
    // Without a mod.json saying otherwise, only what changes shaders counts: cheats, IPS and patch set files keep the
    // run in the game's own context, so recording stays on
    Check(HashCodeMods({Dir("exefs", {File("60fps.nxpatch", "a"), File("b.ips", "2"), File("c.pchtxt", "3")})}).empty(),
          "Code patches keep the shaders");
    Check(HashCodeMods({Dir("cheats", {File("0123456789ABCDEF.txt", "[Infinite]")})}).empty(), "Cheats keep the shaders");
    const std::string changes = "@nsobid-ab12\n@changes_shaders\nset s - 1\n";
    const std::string changed = HashCodeMods({Dir("exefs", {File("res.nxpatch", changes)})});
    Check(changed.size() == 64, "@changes_shaders: a code mod");
    Check(changed == Off({Dir("exefs", {File("res.nxpatch", changes)})}), "@changes_shaders counts as the whole file");
    Check(HashCodeMods({Dir("exefs", {File("res.nxpatch", changes), File("60fps.nxpatch", "a")})}) == changed,
          "@changes_shaders next to a patch that keeps them");
    Check(HashCodeMods({Dir("exefs", {File("res.nxpatch", "@nsobid-ab12\nset s - 1\n@changes_shaders\n")})}).empty(),
          "@changes_shaders after the header does not count");
    Check(HashCodeMods({Dir("exefs", {File("fps.nxpatch", "@nsobid-ab12\n@keeps_shaders\nset s - 1\n")})}).empty(),
          "@keeps_shaders: the default said out loud");
    Check(!HashCodeMods({Dir("exefs", {File("main", "nso")})}).empty(), "A replaced main module");
    Check(!HashCodeMods({Dir("exefs", {File("subsdk1", "nso")})}).empty(), "A replaced subsdk module");

    // mod.json "shader_capture" decides for the whole mod
    const auto cheats = Dir("cheats", {File("0123456789ABCDEF.txt", "[Infinite]")});
    Check(!HashCodeMods({cheats}, false, {}, {ShaderCapture::Off}).empty(), "\"off\": cheats stop the recording");
    const auto module = Dir("exefs", {File("main", "nso"), File("res.nxpatch", changes)});
    Check(HashCodeMods({module}, false, {}, {ShaderCapture::Keep}).empty(), "\"keep\": nothing counts");
    Check(HashCodeMods({module, cheats}, false, {}, {ShaderCapture::Keep, ShaderCapture::Off}) == Off({cheats}),
          "Each folder follows its own mod");
    return 0;
}
