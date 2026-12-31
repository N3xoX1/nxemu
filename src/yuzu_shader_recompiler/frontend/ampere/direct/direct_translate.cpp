// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include <vector>

#include <fmt/format.h>

#include "yuzu_shader_recompiler/frontend/ampere/direct/ampere_code.h"
#include "yuzu_shader_recompiler/frontend/ampere/direct/translate.h"
#include "yuzu_shader_recompiler/frontend/ampere/direct/visitor.h"
#include "yuzu_shader_recompiler/frontend/maxwell/location.h"
#include "yuzu_shader_recompiler/object_pool.h"

namespace Shader::Ampere {

void Visitor::Unsupported(const char* what) const {
    throw NotImplementedException("Ampere {:03x} at {:#x}: {} [{:08x} {:08x} {:08x} {:08x}]", Opcode(),
                                  CodeOffset(index), what, insn.words[0], insn.words[1], insn.words[2],
                                  insn.words[3]);
}

IR::U32 Visitor::X(IR::Reg reg) {
    if (reg == IR::Reg::RZ) {
        return ir.Imm32(0);
    }
    return ir.GetReg(reg);
}

void Visitor::X(IR::Reg reg, const IR::U32& value) {
    if (reg != IR::Reg::RZ) {
        ir.SetReg(reg, value);
    }
}

IR::F32 Visitor::F(IR::Reg reg) {
    if (reg == IR::Reg::RZ) {
        return ir.Imm32(0.0f);
    }
    return ir.BitCast<IR::F32>(X(reg));
}

void Visitor::F(IR::Reg reg, const IR::F32& value) {
    X(reg, ir.BitCast<IR::U32>(value));
}

IR::Reg Visitor::Next(IR::Reg reg, int count) {
    if (reg == IR::Reg::RZ) {
        return reg;
    }
    const uint32_t raw = static_cast<uint32_t>(reg);
    if (raw >= UNIFORM_REG_BASE) {
        // A uniform pair or vector ending past UR62 reads URZ
        return raw + count >= UNIFORM_REG_BASE + URZ ? IR::Reg::RZ : static_cast<IR::Reg>(raw + count);
    }
    return raw + count >= 255 ? IR::Reg::RZ : static_cast<IR::Reg>(raw + count);
}

IR::U64 Visitor::L(IR::Reg reg) {
    return IR::U64{ir.PackUint2x32(ir.CompositeConstruct(X(reg), X(Next(reg))))};
}

void Visitor::L(IR::Reg reg, const IR::U64& value) {
    const IR::Value words{ir.UnpackUint2x32(value)};
    X(reg, IR::U32{ir.CompositeExtract(words, 0)});
    X(Next(reg), IR::U32{ir.CompositeExtract(words, 1)});
}

IR::U1 Visitor::Pred(const PredOperand& pred) {
    if (pred.index == 7) {
        return ir.Imm1(!pred.negated);
    }
    return ir.GetPred(pred.Pred(), pred.negated);
}

void Visitor::SetPred(uint32_t index_bit, const IR::U1& value, bool uniform) {
    const uint32_t pred = Bits(index_bit, 3);
    if (pred != 7) {
        ir.SetPred(PredOperand{pred, false, uniform}.Pred(), value);
    }
}

Operand Visitor::OperandA() const {
    Operand operand;
    operand.kind = Operand::Kind::Reg;
    operand.reg = RegAt(24);
    operand.abs = Bit(73);
    operand.neg = Bit(72);
    return operand;
}

namespace {

Operand RegisterOperand(IR::Reg reg, bool abs, bool neg) {
    Operand operand;
    operand.kind = Operand::Kind::Reg;
    operand.reg = reg;
    operand.abs = abs;
    operand.neg = neg;
    return operand;
}

} // Anonymous namespace

// Forms (bits 9-11), after Mesa NAK's encode_alu_base:
//   1: B register at 32, C register at 64      5: B constant buffer at 32, C register at 64
//   2: B register at 64, C immediate at 32     6: B uniform register at 32, C register at 64
//   3: B register at 64, C constant buffer     7: B register at 64, C uniform register at 32
//   4: B immediate at 32, C register at 64
// The negate and absolute bits belong to the field: 62-63 for bits 32-63, 74-75 for bits 64-71.
Operand Visitor::OperandB() const {
    const bool uniform = IsUniform();
    const auto at32 = [&] {
        switch (Form()) {
        case 1:
            return RegisterOperand(RegAt(32), Bit(62), Bit(63));
        case 4: {
            Operand operand;
            operand.kind = Operand::Kind::Imm;
            operand.imm = Bits(32, 32);
            return operand;
        }
        case 5: {
            Operand operand;
            operand.kind = Operand::Kind::Cbuf;
            operand.bank_indexed = Bit(91) && !uniform;
            operand.reg = operand.bank_indexed ? UReg(32) : IR::Reg::RZ;
            operand.bank = Bits(54, 5);
            operand.offset = Bits(38, 16);
            operand.abs = Bit(62);
            operand.neg = Bit(63);
            return operand;
        }
        case 6:
            return RegisterOperand(UReg(32), Bit(62), Bit(63));
        default:
            Unsupported("operand B form");
        }
    };
    switch (Form()) {
    case 1:
    case 4:
    case 5:
    case 6:
        return at32();
    case 2:
    case 3:
    case 7:
        return RegisterOperand(RegAt(64), Bit(74), Bit(75));
    default:
        Unsupported("operand form");
    }
}

Operand Visitor::OperandC() const {
    const bool uniform = IsUniform();
    switch (Form()) {
    case 1:
    case 4:
    case 5:
    case 6:
        return RegisterOperand(RegAt(64), Bit(74), Bit(75));
    case 2: {
        Operand operand;
        operand.kind = Operand::Kind::Imm;
        operand.imm = Bits(32, 32);
        return operand;
    }
    case 3: {
        Operand operand;
        operand.kind = Operand::Kind::Cbuf;
        operand.bank_indexed = Bit(91) && !uniform;
        operand.reg = operand.bank_indexed ? UReg(32) : IR::Reg::RZ;
        operand.bank = Bits(54, 5);
        operand.offset = Bits(38, 16);
        operand.abs = Bit(62);
        operand.neg = Bit(63);
        return operand;
    }
    case 7:
        return RegisterOperand(UReg(32), Bit(62), Bit(63));
    default:
        Unsupported("operand form");
    }
}

IR::U32 Visitor::CbufValue(const Operand& operand, uint32_t extra_offset) {
    const IR::U32 bank = operand.bank_indexed ? X(operand.reg) : ir.Imm32(operand.bank);
    return ir.GetCbuf(bank, ir.Imm32(operand.offset + extra_offset));
}

IR::U32 Visitor::Value(const Operand& operand) {
    switch (operand.kind) {
    case Operand::Kind::Reg:
        return X(operand.reg);
    case Operand::Kind::Imm:
        return ir.Imm32(operand.imm);
    case Operand::Kind::Cbuf:
        return CbufValue(operand);
    }
    Unsupported("operand kind");
}

IR::F32 Visitor::FloatValue(const Operand& operand) {
    IR::F32 value;
    switch (operand.kind) {
    case Operand::Kind::Reg:
        value = F(operand.reg);
        break;
    case Operand::Kind::Imm:
        return ir.Imm32(std::bit_cast<float>(operand.imm));
    case Operand::Kind::Cbuf:
        value = ir.BitCast<IR::F32>(CbufValue(operand));
        break;
    }
    if (!operand.abs && !operand.neg) {
        return value;
    }
    // The sign modifiers only change the sign bit: a denormal stays a denormal unless the
    // instruction itself flushes. Host absolute value and negation may flush, so use bit operations.
    IR::U32 bits = ir.BitCast<IR::U32>(value);
    if (operand.abs) {
        bits = ir.BitwiseAnd(bits, ir.Imm32(0x7fffffffu));
    }
    if (operand.neg) {
        bits = ir.BitwiseXor(bits, ir.Imm32(0x80000000u));
    }
    return ir.BitCast<IR::F32>(bits);
}

IR::FpRounding Visitor::Rounding(uint32_t bit) const {
    switch (Bits(bit, 2)) {
    case 0:
        return IR::FpRounding::RN;
    case 1:
        return IR::FpRounding::RM;
    case 2:
        return IR::FpRounding::RP;
    default:
        return IR::FpRounding::RZ;
    }
}

void Visitor::Translate() {
    switch (Opcode()) {
    // Control flow is in the graph; these run nothing of their own
    case 0x947: // BRA
    case 0x949: // BRX
    case 0x958: // BRXU
    case 0x944: // CALL
    case 0x950: // RET
    case 0x95b: // KILL
        return;
    case 0x94d:
        return EXIT();

    case 0x202: case 0x802: case 0xa02: case 0xc02: // MOV
    case 0x882: case 0xc82:                         // UMOV
        return MOV();
    case 0x207: case 0x807: case 0xa07: case 0xc07: // SEL
    case 0x287: case 0x887:                         // USEL
        return SEL();
    case 0x208: case 0x808: case 0xa08: case 0xc08:
        return FSEL();

    case 0x221: case 0x421: case 0x621: case 0x821: case 0xa21: case 0xc21: case 0xe21:
        return FADD();
    case 0x220: case 0x820: case 0xa20: case 0xc20:
        return FMUL();
    case 0x223: case 0x423: case 0x623: case 0x823: case 0xa23: case 0xc23: case 0xe23:
        return FFMA();
    case 0x209: case 0x809: case 0xa09: case 0xc09:
        return FMNMX();
    case 0x20b: case 0x80b: case 0xa0b: case 0xc0b:
        return FSETP();
    case 0x20a: case 0x80a: case 0xa0a: case 0xc0a:
        return FSET();
    case 0x308: case 0x908: case 0xb08: case 0xd08:
        return MUFU();
    case 0x307: case 0x907: case 0xb07: case 0xd07:
        return FRND();
    case 0x305: case 0x905: case 0xb05: case 0xd05:
        return F2I();
    case 0x306: case 0x906: case 0xb06: case 0xd06:
        return I2F();
    case 0x245: case 0x845: case 0xa45: case 0xc45:
        return I2FP();
    case 0x304: case 0x904: case 0xb04: case 0xd04:
        return F2F();
    case 0x23e: case 0x83e: case 0xa3e: case 0xc3e:
        return F2FP();
    case 0x243:
        return F2IP();
    case 0x822:
        return FSWZADD();
    case 0x230: case 0x430: case 0x630: case 0x830: case 0xa30: case 0xc30:
        return HADD2();
    case 0x232: case 0x432: case 0x632: case 0x832: case 0xa32: case 0xc32:
        return HMUL2();
    case 0x231: case 0x431: case 0x631: case 0x831: case 0xa31: case 0xc31:
        return HFMA2();
    case 0x240: case 0x440: case 0x640: case 0x840: case 0xa40: case 0xc40:
        return HMNMX2();
    case 0x234: case 0x434: case 0x634: case 0x834: case 0xa34: case 0xc34:
        return HSETP2();
    case 0x23c:
        return HMMA();
    case 0x23a:
        return MOVM();

    case 0x210: case 0x410: case 0x610: case 0x810: case 0xa10: case 0xc10: case 0xe10: // IADD3
    case 0x290: case 0x890:                                                             // UIADD3
        return IADD3();
    case 0x224: case 0x424: case 0x624: case 0x824: case 0xa24: case 0xc24: case 0xe24: // IMAD
    case 0x2a4: case 0x4a4: case 0x8a4:                                                 // UIMAD
        return IMAD();
    case 0x225: case 0x425: case 0x625: case 0x825: case 0xa25: case 0xc25: case 0xe25: // IMAD.WIDE
    case 0x2a5: case 0x8a5:                                                             // UIMAD.WIDE
        return IMAD_WIDE();
    case 0x227: case 0x427: case 0x627: case 0x827: case 0xa27: case 0xc27:
        return IMAD_HI();
    case 0x217: case 0x817: case 0xa17: case 0xc17:
        return IMNMX();
    case 0x213: case 0x813: case 0xa13: case 0xc13:
        return IABS();
    case 0x20c: case 0x80c: case 0xa0c: case 0xc0c: // ISETP
    case 0x28c: case 0x88c:                         // UISETP
        return ISETP();
    case 0x212: case 0x412: case 0x612: case 0x812: case 0xa12: case 0xc12: case 0xe12: // LOP3
    case 0x292: case 0x892:                                                             // ULOP3
        return LOP3();
    case 0x219: case 0x419: case 0x619: case 0x819: case 0xa19: case 0xc19: case 0xe19: // SHF
    case 0x299: case 0x499: case 0x899:                                                 // USHF
        return SHF();
    case 0x211: case 0x411: case 0x611: case 0x811: case 0xa11: case 0xc11: case 0xe11: // LEA
    case 0x291: case 0x891:                                                             // ULEA
        return LEA();
    case 0x216: case 0x416: case 0x616: case 0x816: case 0xa16: case 0xc16: case 0xe16: // PRMT
    case 0x296: case 0x896:                                                             // UPRMT
        return PRMT();
    case 0x21a: case 0x81a: case 0xa1a: case 0xc1a: // SGXT
    case 0x29a: case 0x89a:                         // USGXT
        return SGXT();
    case 0x309: case 0x909: case 0xb09: case 0xd09: // POPC
    case 0x2bf:                                     // UPOPC
        return POPC();
    case 0x300: case 0x900: case 0xb00: case 0xd00: // FLO
    case 0x2bd:                                     // UFLO
        return FLO();
    case 0x301: case 0x901: case 0xb01: case 0xd01: // BREV
    case 0x2be:                                     // UBREV
        return BREV();
    case 0x81c:
        return PLOP3();
    case 0x89c:
        return UPLOP3();
    case 0x803:
        return P2R();
    case 0x804:
        return R2P();
    case 0x883:
        return UP2UR();
    case 0x805:
        return CS2R();
    case 0x919: case 0x9c3:
        return S2R();
    case 0x3c2:
        return R2UR();
    case 0x806: case 0x886:
        return VOTE();
    case 0x389: case 0x589: case 0x989: case 0xf89:
        return SHFL();
    case 0x3c4:
        return REDUX();

    case 0xb82:
        return LDC();
    case 0xab9: case 0xabb:
        return ULDC();
    case 0x381: case 0x981:
        return LDG();
    case 0x386: case 0x986:
        return STG();
    case 0x983:
        return LDL();
    case 0x387: case 0x987:
        return STL();
    case 0x984:
        return LDS();
    case 0x83b:
        return LDSM();
    case 0x388: case 0x988:
        return STS();
    case 0x3a8: case 0x9a8: case 0x3a9:
        return ATOMG();
    case 0x98e:
        return RED();
    case 0x992:
        return MEMBAR();
    case 0xb1d:
        return BAR();

    case 0x326: case 0x526:
        return IPA();
    case 0x321:
        return ALD();
    case 0x322:
        return AST();
    case 0x923:
        return ISBERD();
    case 0x927:
        return ISBEWR();

    case 0xb60: case 0xf60: case 0x361:
        return TEX();
    case 0xb66: case 0xf66: case 0x367:
        return TLD();
    case 0xb63: case 0xf63: case 0x364:
        return TLD4();
    case 0xb69: case 0xf69: case 0x36a:
        return TMML();
    case 0xb6c:
        return TXD();
    case 0xb6f: case 0xf6f: case 0x370:
        return TXQ();
    case 0xb97: case 0xb9d:
        return SULD();
    case 0xb9b:
        return SUST();
    default:
        break;
    }
    if (IsNoOp(insn)) {
        return;
    }
    Unsupported("unknown opcode");
}

void Translate(Environment& env, IR::Block* block, uint32_t location_begin, uint32_t location_end) {
    if (location_begin == location_end) {
        return;
    }
    const uint32_t begin = InstructionIndex(location_begin);
    const uint32_t end = InstructionIndex(location_end);
    for (uint32_t i = begin; i != end; ++i) {
        const Instruction inst = ReadAmpereInstruction(env, i);
        if (Guard(inst).IsNever()) {
            continue;
        }
        Visitor visitor{env, *block, inst, i};
        visitor.Translate();
    }
}

namespace {

/// What a dry run needs of an environment: the code, the header and the stage
class DryRunEnvironment final : public Environment {
public:
    DryRunEnvironment(std::span<const Instruction> instructions, Stage stage_, const ProgramHeader& header) {
        code.resize(AMPERE_CODE_START / 8 + instructions.size() * 2);
        for (size_t i = 0; i < instructions.size(); ++i) {
            const auto& words = instructions[i].words;
            code[AMPERE_CODE_START / 8 + i * 2] = words[0] | (uint64_t{words[1]} << 32);
            code[AMPERE_CODE_START / 8 + i * 2 + 1] = words[2] | (uint64_t{words[3]} << 32);
        }
        sph = header;
        stage = stage_;
        start_address = AMPERE_CODE_START;
    }

    uint64_t ReadInstruction(uint32_t address) override {
        return address / 8 < code.size() ? code[address / 8] : 0;
    }
    bool IsNativeProgram() const override {
        return true;
    }
    bool IsAmpereCode() const override {
        return true;
    }
    uint32_t ReadCbufValue(uint32_t, uint32_t) override {
        return 0;
    }
    TextureType ReadTextureType(uint32_t) override {
        return TextureType::Color2D;
    }
    TexturePixelFormat ReadTexturePixelFormat(uint32_t) override {
        return TexturePixelFormat{};
    }
    bool IsTexturePixelFormatInteger(uint32_t) override {
        return false;
    }
    uint32_t ReadViewportTransformState() override {
        return 0;
    }
    uint32_t TextureBoundBuffer() const override {
        return 0;
    }
    uint32_t LocalMemorySize() const override {
        return 0x10000;
    }
    uint32_t SharedMemorySize() const override {
        return 0x10000;
    }
    std::array<uint32_t, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override {
        return std::nullopt;
    }
    void Dump(uint64_t, uint64_t) override {}

private:
    std::vector<uint64_t> code;
};

} // Anonymous namespace

void CheckTranslatable(std::span<const Instruction> instructions, Stage stage, const ProgramHeader& header) {
    DryRunEnvironment env{instructions, stage, header};
    ObjectPool<IR::Inst> inst_pool;
    IR::Block block{inst_pool};
    for (uint32_t i = 0; i < instructions.size(); ++i) {
        const Instruction& inst = instructions[i];
        if (Guard(inst).IsNever()) {
            continue;
        }
        Visitor visitor{env, block, inst, i};
        visitor.Translate();
    }
}

} // namespace Shader::Ampere
