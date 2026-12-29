// SPDX-License-Identifier: GPL-2.0-or-later
// Which SVC immediates the native code patcher traps. The generated code is checked, not run.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "nce/patcher.h"
#include <nxemu-module-spec/operating_system.h>

// The patcher reads the host counter frequency from it, for counter reads this test does not have.
IModuleSettings * g_settings = nullptr;

namespace
{
constexpr uint32_t Switch1MaxSvcId = 0x7F;
constexpr uint32_t Switch2MaxSvcId = 0xBF;
constexpr uint32_t EverySvc = 0xFFFF;
constexpr uint32_t Nop = 0xD503201F;
constexpr uint32_t MovzW2 = 0x52800002;
constexpr uint64_t TextBase = 0x80000000;
constexpr uint32_t FirstPatchedWord = 0x24 / sizeof(uint32_t);
constexpr uint32_t CaveWords = 0x400;

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

uint32_t Svc(uint32_t immediate)
{
    return 0xD4000001 | immediate << 5;
}

uint32_t MovSvcNumber(uint32_t immediate)
{
    return MovzW2 | immediate << 5;
}

bool IsBranch(uint32_t word)
{
    return (word & 0xFC000000) == 0x14000000;
}

struct Module
{
    std::vector<uint32_t> words;
    uint32_t text_words;
};

Module TextOf(const std::vector<uint32_t> & immediates)
{
    Module module;
    module.text_words = static_cast<uint32_t>(FirstPatchedWord + immediates.size() + 1);
    module.words.assign(module.text_words, Nop);
    for (size_t i = 0; i < immediates.size(); ++i)
    {
        module.words[FirstPatchedWord + i] = Svc(immediates[i]);
    }
    return module;
}

Module TextAndCaveOf(uint32_t cave_immediate)
{
    Module module = TextOf({});
    module.words.resize(module.text_words + CaveWords, Nop);
    module.words[module.text_words] = Svc(cave_immediate);
    return module;
}

struct Patched
{
    std::vector<uint32_t> words;
    std::vector<uint32_t> patch;
    Core::NCE::EntryTrampolines trampolines;
};

Patched Patch(uint32_t max_svc_id, const Module & module)
{
    Core::NCE::Patcher patcher{max_svc_id};
    const uint8_t * image = reinterpret_cast<const uint8_t *>(module.words.data());
    const uint64_t image_size = module.words.size() * sizeof(uint32_t);
    const uint64_t text_size = module.text_words * sizeof(uint32_t);
    Check(patcher.PatchText(image, image_size, 0, text_size), "PatchText");
    if (image_size > text_size)
    {
        patcher.PatchCaves(image, 0, text_size, image_size - text_size);
    }
    Patched patched;
    patched.words = module.words;
    Core::NCE::RestartPcs restart_pcs;
    const uint64_t patch_base = TextBase + 0x100000;
    uint8_t * text = reinterpret_cast<uint8_t *>(patched.words.data());
    Check(patcher.RelocateModule(TextBase, patch_base, text, text_size, patched.trampolines, restart_pcs), "RelocateModule");
    patched.patch = patcher.GetInstructions();
    return patched;
}

bool Trapped(const Patched & patched, uint32_t word, uint32_t immediate)
{
    const uint64_t return_address = TextBase + (word + 1) * sizeof(uint32_t);
    const bool stores_number = std::find(patched.patch.begin(), patched.patch.end(), MovSvcNumber(immediate)) != patched.patch.end();
    return IsBranch(patched.words[word]) && patched.trampolines.contains(return_address) && stores_number;
}

bool Untouched(const Patched & patched, uint32_t word, uint32_t immediate)
{
    const uint64_t return_address = TextBase + (word + 1) * sizeof(uint32_t);
    return patched.words[word] == Svc(immediate) && !patched.trampolines.contains(return_address);
}

void Switch2RangeTrapsSvc0x80()
{
    const Patched patched = Patch(Switch2MaxSvcId, TextOf({0x80, 0xBF, 0xC0}));
    Check(Trapped(patched, FirstPatchedWord, 0x80), "Switch 2 range: svc #0x80 is trapped");
    Check(Trapped(patched, FirstPatchedWord + 1, 0xBF), "Switch 2 range: svc #0xBF is trapped");
    Check(Untouched(patched, FirstPatchedWord + 2, 0xC0), "Switch 2 range: svc #0xC0 stays data");
    std::puts("PASS: the Switch 2 range traps svc #0x80 and #0xBF, and leaves #0xC0 as data");
}

void Switch1RangeIsUnchanged()
{
    std::vector<uint32_t> immediates(EverySvc + 1);
    for (uint32_t i = 0; i <= EverySvc; ++i)
    {
        immediates[i] = i;
    }
    const Patched patched = Patch(Switch1MaxSvcId, TextOf(immediates));
    for (uint32_t i = 0; i <= EverySvc; ++i)
    {
        const uint32_t word = FirstPatchedWord + i;
        if (i <= Switch1MaxSvcId)
        {
            Check(Trapped(patched, word, i), "Switch 1 range: svc #0 to #0x7F enter the emulator");
        }
        else
        {
            Check(Untouched(patched, word, i), "Switch 1 range: svc #0x80 to #0xFFFF stay data");
        }
    }
    Check(patched.trampolines.size() == Switch1MaxSvcId + 1, "Switch 1 range: 128 trampolines");
    std::puts("PASS: the Switch 1 range traps exactly svc #0 to #0x7F of all 65536 immediates");
}

void DefaultRangeTrapsEverySvc()
{
    const Patched patched = Patch(EverySvc, TextOf({0x80, 0xC0, 0x4E5A, 0xFFFF}));
    Check(Trapped(patched, FirstPatchedWord, 0x80), "every svc: #0x80");
    Check(Trapped(patched, FirstPatchedWord + 1, 0xC0), "every svc: #0xC0");
    Check(Trapped(patched, FirstPatchedWord + 2, 0x4E5A), "every svc: #0x4E5A");
    Check(Trapped(patched, FirstPatchedWord + 3, 0xFFFF), "every svc: #0xFFFF");
    std::puts("PASS: without a guest OS range every svc enters the emulator");
}

void CavesFollowTheRange()
{
    const Module module = TextAndCaveOf(0x80);
    const Patched switch2 = Patch(Switch2MaxSvcId, module);
    Check(Trapped(switch2, module.text_words, 0x80), "Switch 2 range: cave svc #0x80 is trapped");
    const Patched switch1 = Patch(Switch1MaxSvcId, module);
    Check(Untouched(switch1, module.text_words, 0x80), "Switch 1 range: cave svc #0x80 stays");
    std::puts("PASS: patch set caves follow the same range");
}

void FunctionHooksAreTrappedInCaves()
{
    for (const uint32_t hook : {FUNCTION_HOOK_SVC_FIRST, FUNCTION_HOOK_SVC_LAST})
    {
        const Module cave = TextAndCaveOf(hook);
        Check(Trapped(Patch(Switch1MaxSvcId, cave), cave.text_words, hook), "Switch 1 range: the svc of a function hook in a cave is trapped");
        const Module text = TextOf({hook});
        Check(Untouched(Patch(Switch1MaxSvcId, text), FirstPatchedWord, hook), "the same word in .text stays data");
    }
    const Module past = TextAndCaveOf(FUNCTION_HOOK_SVC_LAST + 1);
    Check(Untouched(Patch(Switch1MaxSvcId, past), past.text_words, FUNCTION_HOOK_SVC_LAST + 1), "a cave svc past the function hooks stays");
    std::puts("PASS: the svc of a function hook is trapped in caves only");
}
} // namespace

int main()
{
    Switch2RangeTrapsSvc0x80();
    Switch1RangeIsUnchanged();
    DefaultRangeTrapsEverySvc();
    CavesFollowTheRange();
    FunctionHooksAreTrappedInCaves();
    return 0;
}
