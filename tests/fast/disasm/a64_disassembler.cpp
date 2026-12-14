#include <cstdint>
#include <cstdio>
#include <iterator>
#include <nxemu-cpu/disasm/Arm64Instruction.h>
#include <string>

namespace
{
struct Vector
{
    uint32_t word;
    const char * name;
    const char * param;
};

constexpr uint64_t PC = 0x0000000080001000;

const Vector VECTORS[] = {
#include "disasm_vectors.inc"
};

const Vector EDGE_VECTORS[] = {
    {0xB2410000, "orr", "x0, x0, #0x8000000000000000"},
    {0xF85F0C20, "ldr", "x0, [x1, #-0x10]!"},
    {0xD5200000, "mrs", "x0, s0_0_c0_c0_0"},
    {0xD5300000, "mrs", "x0, s2_0_c0_c0_0"},
    {0xD5100000, "msr", "s2_0_c0_c0_0, x0"},
    {0x00000000, "udf", "#0"},
    {0x0000ABCD, "udf", "#0xabcd"},
    {0xF8400800, "ldtr", "x0, [x0]"},
    {0xA9400020, "ldp", "x0, x0, [x1]"},
    {0xC87F0020, "ldxp", "x0, x0, [x1]"},
    {0xF8410C21, "ldr", "x1, [x1, #0x10]!"},
    {0xA8C10821, "ldp", "x1, x2, [x1], #0x10"},
    {0x1A9FE7E0, "csinc", "w0, wzr, wzr, al"},
    {0x1A9FF7E0, "csinc", "w0, wzr, wzr, nv"},
    {0x4E209800, "cmeq", "v0.16b, v0.16b, #0"},
    {0xB85544CA, "ldr", "w10, [x6], #-0xac"},
    {0x6E141EC7, "mov", "v7.s[2], v22.s[0]"},
    {0x0E070F52, "dup", "v18.8b, w26"},
    {0x4E1F1C20, "mov", "v0.b[0xf], w1"},
    {0x52B00000, "mov", "w0, #-0x80000000"},
    {0x12840EA1, "mov", "w1, #-0x2076"},
    {0x12BFFFE0, "movn", "w0, #0xffff, lsl #16"},
    {0x92C9357D, "mov", "x29, #-0x49ab00000001"},
    {0xB24133E7, "mov", "x7, #-0x7ffffffffffff001"},
    {0x323657FC, "orr", "w28, wzr, #0xfffffc00"},
};

size_t Check(const Vector & vector)
{
    Arm64Instruction instruction(PC, vector.word);
    std::string name = instruction.Name();
    std::string param = instruction.Param();
    if (name == vector.name && param == vector.param)
    {
        return 0;
    }
    std::printf("%08X: expected \"%s %s\", got \"%s %s\"\n", vector.word, vector.name, vector.param, name.c_str(), param.c_str());
    return 1;
}
} // namespace

int main()
{
    size_t failures = 0;
    for (const Vector & vector : VECTORS)
    {
        failures += Check(vector);
    }
    for (const Vector & vector : EDGE_VECTORS)
    {
        failures += Check(vector);
    }
    std::printf("%zu of %zu words failed\n", failures, std::size(VECTORS) + std::size(EDGE_VECTORS));
    return failures == 0 ? 0 : 1;
}
