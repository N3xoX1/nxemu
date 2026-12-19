#include "Arm64Instruction.h"
#include "arm64_reg_name.h"
#include <bit>
#include <common/std_string.h>
#include <yuzu_common/yuzu_assert.h>

enum
{
    AArch64_FeatureNEON = 1 << 0,
    AArch64_Features = AArch64_FeatureNEON,
};

bool Arm64Instruction::IsValidLogicalImmediate(uint64_t Value, uint32_t RegisterSize)
{
    uint64_t N = (Value >> 12) & 1;
    if (RegisterSize == 32 && N != 0)
    {
        return false;
    }
    int32_t len = 31 - (int)std::countl_zero((uint32_t)((N << 6) | (~(Value & 0x3f) & 0x3f)));
    if (len < 0)
    {
        return false;
    }
    uint32_t ImmSize = (1 << len);
    uint32_t S = (Value & 0x3f) & (ImmSize - 1);
    return S != ImmSize - 1;
}

uint64_t Arm64Instruction::DecodeBitMasks(uint64_t Value, uint32_t RegisterSize)
{
    uint32_t N = (Value >> 12) & 1;
    uint32_t immr = (Value >> 6) & 0x3f;
    uint32_t imms = Value & 0x3f;

    uint32_t len = 31 - std::countl_zero((N << 6) | (~imms & 0x3f));
    uint32_t Size = (1 << len);
    uint32_t R = immr & (Size - 1);
    uint32_t S = imms & (Size - 1);
    uint64_t Pattern = (1ULL << (S + 1)) - 1;
    for (uint32_t i = 0; i < R; i++)
    {
        Pattern = ((Pattern & 1) << (Size - 1)) | (Pattern >> 1);
    }

    while (Size != RegisterSize)
    {
        Pattern |= (Pattern << Size);
        Size *= 2;
    }
    return Pattern;
}

bool ARM64ValidDBarrier(Arm64Instruction::Operand::DBarrier Barrier)
{
    Arm64Instruction::Operand::DBarrier Barriers[] = {
        Arm64Instruction::Operand::DBarrier::OSHLD,
        Arm64Instruction::Operand::DBarrier::OSHST,
        Arm64Instruction::Operand::DBarrier::OSH,
        Arm64Instruction::Operand::DBarrier::NSHLD,
        Arm64Instruction::Operand::DBarrier::NSHST,
        Arm64Instruction::Operand::DBarrier::NSH,
        Arm64Instruction::Operand::DBarrier::ISHLD,
        Arm64Instruction::Operand::DBarrier::ISHST,
        Arm64Instruction::Operand::DBarrier::ISH,
        Arm64Instruction::Operand::DBarrier::LD,
        Arm64Instruction::Operand::DBarrier::ST,
        Arm64Instruction::Operand::DBarrier::SY,
    };

    for (uint32_t i = 0, n = sizeof(Barriers) / sizeof(Barriers[0]); i < n; i++)
    {
        if (Barriers[i] == Barrier)
        {
            return true;
        }
    }
    return false;
}

bool ARM64ValidPState(Arm64Instruction::Operand::PState PState)
{
    Arm64Instruction::Operand::PState States[] = {
        Arm64Instruction::Operand::PState::SPSel,
        Arm64Instruction::Operand::PState::DAIFSet,
        Arm64Instruction::Operand::PState::DAIFClr,
        Arm64Instruction::Operand::PState::PAN,
        Arm64Instruction::Operand::PState::UAO,
    };

    for (uint32_t i = 0, n = sizeof(States) / sizeof(States[0]); i < n; i++)
    {
        if (States[i] == PState)
        {
            return true;
        }
    }
    return false;
}

bool ARM64ValidPrefetch(Arm64Instruction::Operand::PRFMV Prefetch)
{
    Arm64Instruction::Operand::PRFMV Prefetchs[] = {
        Arm64Instruction::Operand::PRFMV::PLDL1KEEP,
        Arm64Instruction::Operand::PRFMV::PLDL1STRM,
        Arm64Instruction::Operand::PRFMV::PLDL2KEEP,
        Arm64Instruction::Operand::PRFMV::PLDL2STRM,
        Arm64Instruction::Operand::PRFMV::PLDL3KEEP,
        Arm64Instruction::Operand::PRFMV::PLDL3STRM,
        Arm64Instruction::Operand::PRFMV::PLIL1KEEP,
        Arm64Instruction::Operand::PRFMV::PLIL1STRM,
        Arm64Instruction::Operand::PRFMV::PLIL2KEEP,
        Arm64Instruction::Operand::PRFMV::PLIL2STRM,
        Arm64Instruction::Operand::PRFMV::PLIL3KEEP,
        Arm64Instruction::Operand::PRFMV::PLIL3STRM,
        Arm64Instruction::Operand::PRFMV::PSTL1KEEP,
        Arm64Instruction::Operand::PRFMV::PSTL1STRM,
        Arm64Instruction::Operand::PRFMV::PSTL2KEEP,
        Arm64Instruction::Operand::PRFMV::PSTL2STRM,
        Arm64Instruction::Operand::PRFMV::PSTL3KEEP,
        Arm64Instruction::Operand::PRFMV::PSTL3STRM,
    };

    for (uint32_t i = 0, n = sizeof(Prefetchs) / sizeof(Prefetchs[0]); i < n; i++)
    {
        if (Prefetchs[i] == Prefetch)
        {
            return true;
        }
    }
    return false;
}

bool ARM64Valid32bitReg(Arm64Instruction::Operand::Reg Reg)
{
    if ((Reg >= Arm64Instruction::Operand::Reg::W0 && Reg <= Arm64Instruction::Operand::Reg::W30) ||
        Reg == Arm64Instruction::Operand::Reg::WZR)
    {
        return true;
    }
    if ((Reg >= Arm64Instruction::Operand::Reg::X0 && Reg <= Arm64Instruction::Operand::Reg::X30) ||
        (Reg >= Arm64Instruction::Operand::Reg::V0 && Reg <= Arm64Instruction::Operand::Reg::V31) ||
        (Reg >= Arm64Instruction::Operand::Reg::S0 && Reg <= Arm64Instruction::Operand::Reg::S31) ||
        (Reg >= Arm64Instruction::Operand::Reg::D0 && Reg <= Arm64Instruction::Operand::Reg::D31) ||
        (Reg >= Arm64Instruction::Operand::Reg::Q0 && Reg <= Arm64Instruction::Operand::Reg::Q31) ||
        Reg == Arm64Instruction::Operand::Reg::XZR)
    {
        return false;
    }
    return false;
}

bool ARM64Valid32bitFloatReg(Arm64Instruction::Operand::Reg Reg)
{
    if (Reg >= Arm64Instruction::Operand::Reg::S0 && Reg <= Arm64Instruction::Operand::Reg::S31)
    {
        return true;
    }
    else if ((Reg >= Arm64Instruction::Operand::Reg::Q0 && Reg <= Arm64Instruction::Operand::Reg::Q31) ||
             (Reg >= Arm64Instruction::Operand::Reg::D0 && Reg <= Arm64Instruction::Operand::Reg::D31) ||
             (Reg >= Arm64Instruction::Operand::Reg::X0 && Reg <= Arm64Instruction::Operand::Reg::X30))
    {
        return false;
    }
    return false;
}

bool ARM64Valid64bitReg(Arm64Instruction::Operand::Reg Reg)
{
    if ((Reg >= Arm64Instruction::Operand::Reg::X0 && Reg <= Arm64Instruction::Operand::Reg::X30) ||
        Reg == Arm64Instruction::Operand::Reg::XZR ||
        Reg == Arm64Instruction::Operand::Reg::SP)
    {
        return true;
    }
    if ((Reg >= Arm64Instruction::Operand::Reg::Q0 && Reg <= Arm64Instruction::Operand::Reg::Q31) ||
        (Reg >= Arm64Instruction::Operand::Reg::W0 && Reg <= Arm64Instruction::Operand::Reg::W30) ||
        (Reg >= Arm64Instruction::Operand::Reg::V0 && Reg <= Arm64Instruction::Operand::Reg::V31) ||
        (Reg >= Arm64Instruction::Operand::Reg::Q0 && Reg <= Arm64Instruction::Operand::Reg::Q31) ||
        (Reg >= Arm64Instruction::Operand::Reg::D0 && Reg <= Arm64Instruction::Operand::Reg::D31) ||
        (Reg >= Arm64Instruction::Operand::Reg::S0 && Reg <= Arm64Instruction::Operand::Reg::S31) ||
        Reg == Arm64Instruction::Operand::Reg::WZR)
    {
        return false;
    }
    return false;
}

bool ARM64Valid64bitFloatReg(Arm64Instruction::Operand::Reg Reg)
{
    if (Reg >= Arm64Instruction::Operand::Reg::D0 && Reg <= Arm64Instruction::Operand::Reg::D31)
    {
        return true;
    }
    else if ((Reg >= Arm64Instruction::Operand::Reg::Q0 && Reg <= Arm64Instruction::Operand::Reg::Q31) ||
             (Reg >= Arm64Instruction::Operand::Reg::X0 && Reg <= Arm64Instruction::Operand::Reg::X30) ||
             (Reg >= Arm64Instruction::Operand::Reg::W0 && Reg <= Arm64Instruction::Operand::Reg::W30) ||
             (Reg >= Arm64Instruction::Operand::Reg::S0 && Reg <= Arm64Instruction::Operand::Reg::S31))
    {
        return false;
    }
    return false;
}

bool ARM64ValidVectorReg(Arm64Instruction::Operand::Reg Reg)
{
    if (Reg >= Arm64Instruction::Operand::Reg::V0 && Reg <= Arm64Instruction::Operand::Reg::V31)
    {
        return true;
    }
    return false;
}

bool ARM64ValidSimdReg(Arm64Instruction::Operand::Reg Reg)
{
    if ((Reg >= Arm64Instruction::Operand::Reg::Q0 && Reg <= Arm64Instruction::Operand::Reg::Q31) ||
        (Reg >= Arm64Instruction::Operand::Reg::D0 && Reg <= Arm64Instruction::Operand::Reg::D31) ||
        (Reg >= Arm64Instruction::Operand::Reg::S0 && Reg <= Arm64Instruction::Operand::Reg::S31) ||
        (Reg >= Arm64Instruction::Operand::Reg::H0 && Reg <= Arm64Instruction::Operand::Reg::H31) ||
        (Reg >= Arm64Instruction::Operand::Reg::B0 && Reg <= Arm64Instruction::Operand::Reg::B31))
    {
        return true;
    }
    return false;
}

bool ARM64Valid16bitSimdReg(Arm64Instruction::Operand::Reg Reg)
{
    if (Reg >= Arm64Instruction::Operand::Reg::H0 && Reg <= Arm64Instruction::Operand::Reg::H31)
    {
        return true;
    }
    return false;
}

bool ARM64Valid128bitReg(Arm64Instruction::Operand::Reg Reg)
{
    if (Reg >= Arm64Instruction::Operand::Reg::Q0 && Reg <= Arm64Instruction::Operand::Reg::Q31)
    {
        return true;
    }
    if ((Reg >= Arm64Instruction::Operand::Reg::X0 && Reg <= Arm64Instruction::Operand::Reg::X30) ||
        (Reg >= Arm64Instruction::Operand::Reg::W0 && Reg <= Arm64Instruction::Operand::Reg::W30) ||
        (Reg >= Arm64Instruction::Operand::Reg::D0 && Reg <= Arm64Instruction::Operand::Reg::D31) ||
        Reg == Arm64Instruction::Operand::Reg::XZR || Reg == Arm64Instruction::Operand::Reg::WZR)
    {
        return false;
    }
    return false;
}

#ifdef _MSC_VER
#pragma warning(disable : 4127)
#endif

Arm64Instruction::Arm64Instruction(uint64_t Address, uint32_t Instruction) :
    m_Address(Address),
    m_Opcode(Instruction),
    m_Type(InstructType::INVALID),
    m_UpdateFlags(false),
    m_WriteBack(false),
    m_ConditionCode(Operand::ConditionCode::INVALID),
    m_OperandCount(0)
{
    DecodeInstruction();
}

const Arm64Instruction::Operand & Arm64Instruction::GetOperand(uint32_t Index) const
{
    ASSERT(Index < m_OperandCount);
    return m_Operands[Index];
}

Arm64Instruction::Operand & Arm64Instruction::AddOperand()
{
    // Unchecked on the decode path: no encoding adds more than ARM64_INSTRUCTION_MAX_OPERANDS (checked over all 2^32 words).
    return m_Operands[m_OperandCount++];
}

std::string Arm64Instruction::Name() const
{
    std::string Name;
    switch (m_Type)
    {
    case InstructType::INVALID: break;
    case InstructType::ABS: Name = "abs"; break;
    case InstructType::ADC: Name = m_UpdateFlags ? "adcs" : "adc"; break;
    case InstructType::ADD: Name = m_UpdateFlags ? "adds" : "add"; break;
    case InstructType::ADDHN: Name = "addhn"; break;
    case InstructType::ADDHN2: Name = "addhn2"; break;
    case InstructType::ADDP: Name = "addp"; break;
    case InstructType::ADDV: Name = "addv"; break;
    case InstructType::ADR: Name = "adr"; break;
    case InstructType::ADRP: Name = "adrp"; break;
    case InstructType::AESD: Name = "aesd"; break;
    case InstructType::AESE: Name = "aese"; break;
    case InstructType::AESIMC: Name = "aesimc"; break;
    case InstructType::AESMC: Name = "aesmc"; break;
    case InstructType::AND: Name = m_UpdateFlags ? "ands" : "and"; break;
    case InstructType::ASR: Name = "asr"; break;
    case InstructType::AT: Name = "at"; break;
    case InstructType::B: Name = "b"; break;
    case InstructType::BFI: Name = "bfi"; break;
    case InstructType::BFM: Name = "bfm"; break;
    case InstructType::BFXIL: Name = "bfxil"; break;
    case InstructType::BIC: Name = m_UpdateFlags ? "bics" : "bic"; break;
    case InstructType::BIF: Name = "bif"; break;
    case InstructType::BIT: Name = "bit"; break;
    case InstructType::BL: Name = "bl"; break;
    case InstructType::BLR: Name = "blr"; break;
    case InstructType::BR: Name = "br"; break;
    case InstructType::BRK: Name = "brk"; break;
    case InstructType::BSL: Name = "bsl"; break;
    case InstructType::CBNZ: Name = "cbnz"; break;
    case InstructType::CBZ: Name = "cbz"; break;
    case InstructType::CCMN: Name = "ccmn"; break;
    case InstructType::CCMP: Name = "ccmp"; break;
    case InstructType::CINC: Name = "cinc"; break;
    case InstructType::CLREX: Name = "clrex"; break;
    case InstructType::CLS: Name = "cls"; break;
    case InstructType::CLZ: Name = "clz"; break;
    case InstructType::CMEQ: Name = "cmeq"; break;
    case InstructType::CMGE: Name = "cmge"; break;
    case InstructType::CMGT: Name = "cmgt"; break;
    case InstructType::CMHI: Name = "cmhi"; break;
    case InstructType::CMHS: Name = "cmhs"; break;
    case InstructType::CMLE: Name = "cmle"; break;
    case InstructType::CMLT: Name = "cmlt"; break;
    case InstructType::CMN: Name = "cmn"; break;
    case InstructType::CMP: Name = "cmp"; break;
    case InstructType::CMTST: Name = "cmtst"; break;
    case InstructType::CNT: Name = "cnt"; break;
    case InstructType::CRC32B: Name = "crc32b"; break;
    case InstructType::CRC32CB: Name = "crc32cb"; break;
    case InstructType::CRC32CH: Name = "crc32ch"; break;
    case InstructType::CRC32CW: Name = "crc32cw"; break;
    case InstructType::CRC32CX: Name = "crc32cx"; break;
    case InstructType::CRC32H: Name = "crc32h"; break;
    case InstructType::CRC32W: Name = "crc32w"; break;
    case InstructType::CRC32X: Name = "crc32x"; break;
    case InstructType::CSEL: Name = "csel"; break;
    case InstructType::CSINC: Name = "csinc"; break;
    case InstructType::CSINV: Name = "csinv"; break;
    case InstructType::CSNEG: Name = "csneg"; break;
    case InstructType::DC: Name = "dc"; break;
    case InstructType::DCPS1: Name = "dcps1"; break;
    case InstructType::DCPS2: Name = "dcps2"; break;
    case InstructType::DCPS3: Name = "dcps3"; break;
    case InstructType::DMB: Name = "dmb"; break;
    case InstructType::DRPS: Name = "drps"; break;
    case InstructType::DSB: Name = "dsb"; break;
    case InstructType::DUP: Name = "dup"; break;
    case InstructType::EON: Name = "eon"; break;
    case InstructType::EOR: Name = "eor"; break;
    case InstructType::ERET: Name = "eret"; break;
    case InstructType::EXT: Name = "ext"; break;
    case InstructType::EXTR: Name = "extr"; break;
    case InstructType::FABD: Name = "fabd"; break;
    case InstructType::FABS: Name = "fabs"; break;
    case InstructType::FACGE: Name = "facge"; break;
    case InstructType::FACGT: Name = "facgt"; break;
    case InstructType::FADD: Name = "fadd"; break;
    case InstructType::FADDP: Name = "faddp"; break;
    case InstructType::FCCMP: Name = "fccmp"; break;
    case InstructType::FCCMPE: Name = "fccmpe"; break;
    case InstructType::FCMEQ: Name = "fcmeq"; break;
    case InstructType::FCMGE: Name = "fcmge"; break;
    case InstructType::FCMGT: Name = "fcmgt"; break;
    case InstructType::FCMLE: Name = "fcmle"; break;
    case InstructType::FCMLT: Name = "fcmlt"; break;
    case InstructType::FCMP: Name = "fcmp"; break;
    case InstructType::FCMPE: Name = "fcmpe"; break;
    case InstructType::FCSEL: Name = "fcsel"; break;
    case InstructType::FCVT: Name = "fcvt"; break;
    case InstructType::FCVTAS: Name = "fcvtas"; break;
    case InstructType::FCVTAU: Name = "fcvtau"; break;
    case InstructType::FCVTL: Name = "fcvtl"; break;
    case InstructType::FCVTL2: Name = "fcvtl2"; break;
    case InstructType::FCVTMS: Name = "fcvtms"; break;
    case InstructType::FCVTMU: Name = "fcvtmu"; break;
    case InstructType::FCVTN: Name = "fcvtn"; break;
    case InstructType::FCVTN2: Name = "fcvtn2"; break;
    case InstructType::FCVTNS: Name = "fcvtns"; break;
    case InstructType::FCVTNU: Name = "fcvtnu"; break;
    case InstructType::FCVTPS: Name = "fcvtps"; break;
    case InstructType::FCVTPU: Name = "fcvtpu"; break;
    case InstructType::FCVTXN: Name = "fcvtxn"; break;
    case InstructType::FCVTXN2: Name = "fcvtxn2"; break;
    case InstructType::FCVTZS: Name = "fcvtzs"; break;
    case InstructType::FCVTZU: Name = "fcvtzu"; break;
    case InstructType::FDIV: Name = "fdiv"; break;
    case InstructType::FMADD: Name = "fmadd"; break;
    case InstructType::FMAX: Name = "fmax"; break;
    case InstructType::FMAXNM: Name = "fmaxnm"; break;
    case InstructType::FMAXNMP: Name = "fmaxnmp"; break;
    case InstructType::FMAXNMV: Name = "fmaxnmv"; break;
    case InstructType::FMAXP: Name = "fmaxp"; break;
    case InstructType::FMAXV: Name = "fmaxv"; break;
    case InstructType::FMIN: Name = "fmin"; break;
    case InstructType::FMINNM: Name = "fminnm"; break;
    case InstructType::FMINNMP: Name = "fminnmp"; break;
    case InstructType::FMINNMV: Name = "fminnmv"; break;
    case InstructType::FMINP: Name = "fminp"; break;
    case InstructType::FMINV: Name = "fminv"; break;
    case InstructType::FMLA: Name = "fmla"; break;
    case InstructType::FMLS: Name = "fmls"; break;
    case InstructType::FMOV: Name = "fmov"; break;
    case InstructType::FMSUB: Name = "fmsub"; break;
    case InstructType::FMUL: Name = "fmul"; break;
    case InstructType::FMULX: Name = "fmulx"; break;
    case InstructType::FNEG: Name = "fneg"; break;
    case InstructType::FNMADD: Name = "fnmadd"; break;
    case InstructType::FNMSUB: Name = "fnmsub"; break;
    case InstructType::FNMUL: Name = "fnmul"; break;
    case InstructType::FRECPE: Name = "frecpe"; break;
    case InstructType::FRECPS: Name = "frecps"; break;
    case InstructType::FRECPX: Name = "frecpx"; break;
    case InstructType::FRINTA: Name = "frinta"; break;
    case InstructType::FRINTI: Name = "frinti"; break;
    case InstructType::FRINTM: Name = "frintm"; break;
    case InstructType::FRINTN: Name = "frintn"; break;
    case InstructType::FRINTP: Name = "frintp"; break;
    case InstructType::FRINTX: Name = "frintx"; break;
    case InstructType::FRINTZ: Name = "frintz"; break;
    case InstructType::FRSQRTE: Name = "frsqrte"; break;
    case InstructType::FRSQRTS: Name = "frsqrts"; break;
    case InstructType::FSQRT: Name = "fsqrt"; break;
    case InstructType::FSUB: Name = "fsub"; break;
    case InstructType::HINT: Name = "hint"; break;
    case InstructType::HLT: Name = "hlt"; break;
    case InstructType::HVC: Name = "hvc"; break;
    case InstructType::IC: Name = "ic"; break;
    case InstructType::INS: Name = "ins"; break;
    case InstructType::ISB: Name = "isb"; break;
    case InstructType::LD1: Name = "ld1"; break;
    case InstructType::LD1R: Name = "ld1r"; break;
    case InstructType::LD2: Name = "ld2"; break;
    case InstructType::LD2R: Name = "ld2r"; break;
    case InstructType::LD3: Name = "ld3"; break;
    case InstructType::LD3R: Name = "ld3r"; break;
    case InstructType::LD4: Name = "ld4"; break;
    case InstructType::LD4R: Name = "ld4r"; break;
    case InstructType::LDAR: Name = "ldar"; break;
    case InstructType::LDARB: Name = "ldarb"; break;
    case InstructType::LDARH: Name = "ldarh"; break;
    case InstructType::LDAXP: Name = "ldaxp"; break;
    case InstructType::LDAXR: Name = "ldaxr"; break;
    case InstructType::LDAXRB: Name = "ldaxrb"; break;
    case InstructType::LDAXRH: Name = "ldaxrh"; break;
    case InstructType::LDNP: Name = "ldnp"; break;
    case InstructType::LDP: Name = "ldp"; break;
    case InstructType::LDPSW: Name = "ldpsw"; break;
    case InstructType::LDR: Name = "ldr"; break;
    case InstructType::LDRB: Name = "ldrb"; break;
    case InstructType::LDRH: Name = "ldrh"; break;
    case InstructType::LDRSB: Name = "ldrsb"; break;
    case InstructType::LDRSH: Name = "ldrsh"; break;
    case InstructType::LDRSW: Name = "ldrsw"; break;
    case InstructType::LDTR: Name = "ldtr"; break;
    case InstructType::LDTRB: Name = "ldtrb"; break;
    case InstructType::LDTRH: Name = "ldtrh"; break;
    case InstructType::LDTRSB: Name = "ldtrsb"; break;
    case InstructType::LDTRSH: Name = "ldtrsh"; break;
    case InstructType::LDTRSW: Name = "ldtrsw"; break;
    case InstructType::LDUR: Name = "ldur"; break;
    case InstructType::LDURB: Name = "ldurb"; break;
    case InstructType::LDURH: Name = "ldurh"; break;
    case InstructType::LDURSB: Name = "ldursb"; break;
    case InstructType::LDURSH: Name = "ldursh"; break;
    case InstructType::LDURSW: Name = "ldursw"; break;
    case InstructType::LDXP: Name = "ldxp"; break;
    case InstructType::LDXR: Name = "ldxr"; break;
    case InstructType::LDXRB: Name = "ldxrb"; break;
    case InstructType::LDXRH: Name = "ldxrh"; break;
    case InstructType::LSL: Name = "lsl"; break;
    case InstructType::LSR: Name = "lsr"; break;
    case InstructType::MADD: Name = "madd"; break;
    case InstructType::MLA: Name = "mla"; break;
    case InstructType::MLS: Name = "mls"; break;
    case InstructType::MOV: Name = "mov"; break;
    case InstructType::MOVI: Name = "movi"; break;
    case InstructType::MOVK: Name = "movk"; break;
    case InstructType::MOVN: Name = "movn"; break;
    case InstructType::MOVZ: Name = "movz"; break;
    case InstructType::MRS: Name = "mrs"; break;
    case InstructType::MSR: Name = "msr"; break;
    case InstructType::MSUB: Name = "msub"; break;
    case InstructType::MUL: Name = "mul"; break;
    case InstructType::MVN: Name = "mvn"; break;
    case InstructType::MVNI: Name = "mvni"; break;
    case InstructType::NEG: Name = m_UpdateFlags ? "negs" : "neg"; break;
    case InstructType::NOP: Name = "nop"; break;
    case InstructType::NOT: Name = "not"; break;
    case InstructType::ORN: Name = "orn"; break;
    case InstructType::ORR: Name = "orr"; break;
    case InstructType::PMUL: Name = "pmul"; break;
    case InstructType::PMULL: Name = "pmull"; break;
    case InstructType::PMULL2: Name = "pmull2"; break;
    case InstructType::PRFM: Name = "prfm"; break;
    case InstructType::PRFUM: Name = "prfum"; break;
    case InstructType::RADDHN: Name = "raddhn"; break;
    case InstructType::RADDHN2: Name = "raddhn2"; break;
    case InstructType::RBIT: Name = "rbit"; break;
    case InstructType::RET: Name = "ret"; break;
    case InstructType::REV: Name = "rev"; break;
    case InstructType::REV16: Name = "rev16"; break;
    case InstructType::REV32: Name = "rev32"; break;
    case InstructType::REV64: Name = "rev64"; break;
    case InstructType::ROR: Name = "ror"; break;
    case InstructType::RSHRN: Name = "rshrn"; break;
    case InstructType::RSHRN2: Name = "rshrn2"; break;
    case InstructType::RSUBHN: Name = "rsubhn"; break;
    case InstructType::RSUBHN2: Name = "rsubhn2"; break;
    case InstructType::SABA: Name = "saba"; break;
    case InstructType::SABAL: Name = "sabal"; break;
    case InstructType::SABAL2: Name = "sabal2"; break;
    case InstructType::SABD: Name = "sabd"; break;
    case InstructType::SABDL: Name = "sabdl"; break;
    case InstructType::SABDL2: Name = "sabdl2"; break;
    case InstructType::SADALP: Name = "sadalp"; break;
    case InstructType::SADDL: Name = "saddl"; break;
    case InstructType::SADDL2: Name = "saddl2"; break;
    case InstructType::SADDLP: Name = "saddlp"; break;
    case InstructType::SADDLV: Name = "saddlv"; break;
    case InstructType::SADDW: Name = "saddw"; break;
    case InstructType::SADDW2: Name = "saddw2"; break;
    case InstructType::SBC: Name = m_UpdateFlags ? "sbcs" : "sbc"; break;
    case InstructType::SBFIZ: Name = "sbfiz"; break;
    case InstructType::SBFM: Name = "sbfm"; break;
    case InstructType::SBFX: Name = "sbfx"; break;
    case InstructType::SCVTF: Name = "scvtf"; break;
    case InstructType::SDIV: Name = "sdiv"; break;
    case InstructType::SEV: Name = "sev"; break;
    case InstructType::SEVL: Name = "sevl"; break;
    case InstructType::SHA1C: Name = "sha1c"; break;
    case InstructType::SHA1H: Name = "sha1h"; break;
    case InstructType::SHA1M: Name = "sha1m"; break;
    case InstructType::SHA1P: Name = "sha1p"; break;
    case InstructType::SHA1SU0: Name = "sha1su0"; break;
    case InstructType::SHA1SU1: Name = "sha1su1"; break;
    case InstructType::SHA256H: Name = "sha256h"; break;
    case InstructType::SHA256H2: Name = "sha256h2"; break;
    case InstructType::SHA256SU0: Name = "sha256su0"; break;
    case InstructType::SHA256SU1: Name = "sha256su1"; break;
    case InstructType::SHADD: Name = "shadd"; break;
    case InstructType::SHL: Name = "shl"; break;
    case InstructType::SHLL: Name = "shll"; break;
    case InstructType::SHLL2: Name = "shll2"; break;
    case InstructType::SHRN: Name = "shrn"; break;
    case InstructType::SHRN2: Name = "shrn2"; break;
    case InstructType::SHSUB: Name = "shsub"; break;
    case InstructType::SLI: Name = "sli"; break;
    case InstructType::SMADDL: Name = "smaddl"; break;
    case InstructType::SMAX: Name = "smax"; break;
    case InstructType::SMAXP: Name = "smaxp"; break;
    case InstructType::SMAXV: Name = "smaxv"; break;
    case InstructType::SMC: Name = "smc"; break;
    case InstructType::SMIN: Name = "smin"; break;
    case InstructType::SMINP: Name = "sminp"; break;
    case InstructType::SMINV: Name = "sminv"; break;
    case InstructType::SMLAL: Name = "smlal"; break;
    case InstructType::SMLAL2: Name = "smlal2"; break;
    case InstructType::SMLSL: Name = "smlsl"; break;
    case InstructType::SMLSL2: Name = "smlsl2"; break;
    case InstructType::SMOV: Name = "smov"; break;
    case InstructType::SMSUBL: Name = "smsubl"; break;
    case InstructType::SMULH: Name = "smulh"; break;
    case InstructType::SMULL: Name = "smull"; break;
    case InstructType::SMULL2: Name = "smull2"; break;
    case InstructType::SQABS: Name = "sqabs"; break;
    case InstructType::SQADD: Name = "sqadd"; break;
    case InstructType::SQDMLAL: Name = "sqdmlal"; break;
    case InstructType::SQDMLAL2: Name = "sqdmlal2"; break;
    case InstructType::SQDMLSL: Name = "sqdmlsl"; break;
    case InstructType::SQDMLSL2: Name = "sqdmlsl2"; break;
    case InstructType::SQDMULH: Name = "sqdmulh"; break;
    case InstructType::SQDMULL: Name = "sqdmull"; break;
    case InstructType::SQDMULL2: Name = "sqdmull2"; break;
    case InstructType::SQNEG: Name = "sqneg"; break;
    case InstructType::SQRDMULH: Name = "sqrdmulh"; break;
    case InstructType::SQRSHL: Name = "sqrshl"; break;
    case InstructType::SQRSHRN: Name = "sqrshrn"; break;
    case InstructType::SQRSHRN2: Name = "sqrshrn2"; break;
    case InstructType::SQRSHRUN: Name = "sqrshrun"; break;
    case InstructType::SQRSHRUN2: Name = "sqrshrun2"; break;
    case InstructType::SQSHL: Name = "sqshl"; break;
    case InstructType::SQSHLU: Name = "sqshlu"; break;
    case InstructType::SQSHRN: Name = "sqshrn"; break;
    case InstructType::SQSHRN2: Name = "sqshrn2"; break;
    case InstructType::SQSHRUN: Name = "sqshrun"; break;
    case InstructType::SQSHRUN2: Name = "sqshrun2"; break;
    case InstructType::SQSUB: Name = "sqsub"; break;
    case InstructType::SQXTN: Name = "sqxtn"; break;
    case InstructType::SQXTN2: Name = "sqxtn2"; break;
    case InstructType::SQXTUN: Name = "sqxtun"; break;
    case InstructType::SQXTUN2: Name = "sqxtun2"; break;
    case InstructType::SRHADD: Name = "srhadd"; break;
    case InstructType::SRI: Name = "sri"; break;
    case InstructType::SRSHL: Name = "srshl"; break;
    case InstructType::SRSHR: Name = "srshr"; break;
    case InstructType::SRSRA: Name = "srsra"; break;
    case InstructType::SSHL: Name = "sshl"; break;
    case InstructType::SSHLL: Name = "sshll"; break;
    case InstructType::SSHLL2: Name = "sshll2"; break;
    case InstructType::SSHR: Name = "sshr"; break;
    case InstructType::SSRA: Name = "ssra"; break;
    case InstructType::SSUBL: Name = "ssubl"; break;
    case InstructType::SSUBL2: Name = "ssubl2"; break;
    case InstructType::SSUBW: Name = "ssubw"; break;
    case InstructType::SSUBW2: Name = "ssubw2"; break;
    case InstructType::ST1: Name = "st1"; break;
    case InstructType::ST2: Name = "st2"; break;
    case InstructType::ST3: Name = "st3"; break;
    case InstructType::ST4: Name = "st4"; break;
    case InstructType::STLR: Name = "stlr"; break;
    case InstructType::STLRB: Name = "stlrb"; break;
    case InstructType::STLRH: Name = "stlrh"; break;
    case InstructType::STLXP: Name = "stlxp"; break;
    case InstructType::STLXR: Name = "stlxr"; break;
    case InstructType::STLXRB: Name = "stlxrb"; break;
    case InstructType::STLXRH: Name = "stlxrh"; break;
    case InstructType::STNP: Name = "stnp"; break;
    case InstructType::STP: Name = "stp"; break;
    case InstructType::STR: Name = "str"; break;
    case InstructType::STRB: Name = "strb"; break;
    case InstructType::STRH: Name = "strh"; break;
    case InstructType::STTR: Name = "sttr"; break;
    case InstructType::STTRB: Name = "sttrb"; break;
    case InstructType::STTRH: Name = "sttrh"; break;
    case InstructType::STUR: Name = "stur"; break;
    case InstructType::STURB: Name = "sturb"; break;
    case InstructType::STURH: Name = "sturh"; break;
    case InstructType::STXP: Name = "stxp"; break;
    case InstructType::STXR: Name = "stxr"; break;
    case InstructType::STXRB: Name = "stxrb"; break;
    case InstructType::STXRH: Name = "stxrh"; break;
    case InstructType::SUB: Name = m_UpdateFlags ? "subs" : "sub"; break;
    case InstructType::SUBHN: Name = "subhn"; break;
    case InstructType::SUBHN2: Name = "subhn2"; break;
    case InstructType::SUQADD: Name = "suqadd"; break;
    case InstructType::SVC: Name = "svc"; break;
    case InstructType::SXTB: Name = "sxtb"; break;
    case InstructType::SXTH: Name = "sxth"; break;
    case InstructType::SXTW: Name = "sxtw"; break;
    case InstructType::SYS: Name = "sys"; break;
    case InstructType::SYSL: Name = "sysl"; break;
    case InstructType::TBL: Name = "tbl"; break;
    case InstructType::TBNZ: Name = "tbnz"; break;
    case InstructType::TBX: Name = "tbx"; break;
    case InstructType::TBZ: Name = "tbz"; break;
    case InstructType::TLBI: Name = "tlbi"; break;
    case InstructType::TRN1: Name = "trn1"; break;
    case InstructType::TRN2: Name = "trn2"; break;
    case InstructType::TST: Name = "tst"; break;
    case InstructType::UABA: Name = "uaba"; break;
    case InstructType::UABAL: Name = "uabal"; break;
    case InstructType::UABAL2: Name = "uabal2"; break;
    case InstructType::UABD: Name = "uabd"; break;
    case InstructType::UABDL: Name = "uabdl"; break;
    case InstructType::UABDL2: Name = "uabdl2"; break;
    case InstructType::UADALP: Name = "uadalp"; break;
    case InstructType::UADDL: Name = "uaddl"; break;
    case InstructType::UADDL2: Name = "uaddl2"; break;
    case InstructType::UADDLP: Name = "uaddlp"; break;
    case InstructType::UADDLV: Name = "uaddlv"; break;
    case InstructType::UADDW: Name = "uaddw"; break;
    case InstructType::UADDW2: Name = "uaddw2"; break;
    case InstructType::UBFIZ: Name = "ubfiz"; break;
    case InstructType::UBFM: Name = "ubfm"; break;
    case InstructType::UBFX: Name = "ubfx"; break;
    case InstructType::UCVTF: Name = "ucvtf"; break;
    case InstructType::UDF: Name = "udf"; break;
    case InstructType::UDIV: Name = "udiv"; break;
    case InstructType::UHADD: Name = "uhadd"; break;
    case InstructType::UHSUB: Name = "uhsub"; break;
    case InstructType::UMADDL: Name = "umaddl"; break;
    case InstructType::UMAX: Name = "umax"; break;
    case InstructType::UMAXP: Name = "umaxp"; break;
    case InstructType::UMAXV: Name = "umaxv"; break;
    case InstructType::UMIN: Name = "umin"; break;
    case InstructType::UMINP: Name = "uminp"; break;
    case InstructType::UMINV: Name = "uminv"; break;
    case InstructType::UMLAL: Name = "umlal"; break;
    case InstructType::UMLAL2: Name = "umlal2"; break;
    case InstructType::UMLSL: Name = "umlsl"; break;
    case InstructType::UMLSL2: Name = "umlsl2"; break;
    case InstructType::UMOV: Name = "umov"; break;
    case InstructType::UMSUBL: Name = "umsubl"; break;
    case InstructType::UMULH: Name = "umulh"; break;
    case InstructType::UMULL: Name = "umull"; break;
    case InstructType::UMULL2: Name = "umull2"; break;
    case InstructType::UQADD: Name = "uqadd"; break;
    case InstructType::UQRSHL: Name = "uqrshl"; break;
    case InstructType::UQRSHRN: Name = "uqrshrn"; break;
    case InstructType::UQRSHRN2: Name = "uqrshrn2"; break;
    case InstructType::UQSHL: Name = "uqshl"; break;
    case InstructType::UQSHRN: Name = "uqshrn"; break;
    case InstructType::UQSHRN2: Name = "uqshrn2"; break;
    case InstructType::UQSUB: Name = "uqsub"; break;
    case InstructType::UQXTN: Name = "uqxtn"; break;
    case InstructType::UQXTN2: Name = "uqxtn2"; break;
    case InstructType::URECPE: Name = "urecpe"; break;
    case InstructType::URHADD: Name = "urhadd"; break;
    case InstructType::URSHL: Name = "urshl"; break;
    case InstructType::URSHR: Name = "urshr"; break;
    case InstructType::URSQRTE: Name = "ursqrte"; break;
    case InstructType::URSRA: Name = "ursra"; break;
    case InstructType::USHL: Name = "ushl"; break;
    case InstructType::USHLL: Name = "ushll"; break;
    case InstructType::USHLL2: Name = "ushll2"; break;
    case InstructType::USHR: Name = "ushr"; break;
    case InstructType::USQADD: Name = "usqadd"; break;
    case InstructType::USRA: Name = "usra"; break;
    case InstructType::USUBL: Name = "usubl"; break;
    case InstructType::USUBL2: Name = "usubl2"; break;
    case InstructType::USUBW: Name = "usubw"; break;
    case InstructType::USUBW2: Name = "usubw2"; break;
    case InstructType::UXTB: Name = "uxtb"; break;
    case InstructType::UXTH: Name = "uxth"; break;
    case InstructType::UZP1: Name = "uzp1"; break;
    case InstructType::UZP2: Name = "uzp2"; break;
    case InstructType::WFE: Name = "wfe"; break;
    case InstructType::WFI: Name = "wfi"; break;
    case InstructType::XTN: Name = "xtn"; break;
    case InstructType::XTN2: Name = "xtn2"; break;
    case InstructType::YIELD: Name = "yield"; break;
    case InstructType::ZIP1: Name = "zip1"; break;
    case InstructType::ZIP2: Name = "zip2"; break;
    case InstructType::NGC: Name = "ngc"; break;
    case InstructType::CINV: Name = "cinv"; break;
    case InstructType::CNEG: Name = "cneg"; break;
    case InstructType::CSET: Name = "cset"; break;
    case InstructType::CSETM: Name = "csetm"; break;
    case InstructType::NGCS: Name = "ngcs"; break;
    case InstructType::MNEG: Name = "mneg"; break;
    case InstructType::SMNEGL: Name = "smnegl"; break;
    case InstructType::UMNEGL: Name = "umnegl"; break;
    default:
        Name = "unknown";
    }

    if (m_ConditionCode != Operand::ConditionCode::INVALID && ConditionInName())
    {
        Name += stdstr_f(".%s", ARM64ConditionCodeName(m_ConditionCode));
    }
    return Name;
}

std::string Arm64Instruction::Param() const
{
    std::string Param;
    for (uint32_t i = 0; i < m_OperandCount; i++)
    {
        if (i > 0)
        {
            Param += ", ";
        }
        Param += FormatOperand(i);
    }
    if (m_ConditionCode != Operand::ConditionCode::INVALID && !ConditionInName())
    {
        Param += stdstr_f(", %s", ARM64ConditionCodeName(m_ConditionCode));
    }
    return Param;
}

void Arm64Instruction::DecodeInstruction(void)
{
    static const DecodeFunction GROUPS[16] = {
        &Arm64Instruction::DecodeReserved,
        &Arm64Instruction::DecodeUnallocated,
        &Arm64Instruction::DecodeUnallocated,
        &Arm64Instruction::DecodeUnallocated,
        &Arm64Instruction::DecodeLoadStore,
        &Arm64Instruction::DecodeDataProcessingRegister,
        &Arm64Instruction::DecodeLoadStore,
        &Arm64Instruction::DecodeDataProcessingSimdVector,
        &Arm64Instruction::DecodeDataProcessingImmediate,
        &Arm64Instruction::DecodeDataProcessingImmediate,
        &Arm64Instruction::DecodeBranchExceptionSystem,
        &Arm64Instruction::DecodeBranchExceptionSystem,
        &Arm64Instruction::DecodeLoadStore,
        &Arm64Instruction::DecodeDataProcessingRegister,
        &Arm64Instruction::DecodeLoadStore,
        &Arm64Instruction::DecodeDataProcessingSimdScalarFp,
    };
    const uint32_t op0 = Bits<25, 4>();
    (this->*GROUPS[op0])();
}

void Arm64Instruction::DecodeReserved(void)
{
    if (Bits<16, 16>() == 0)
    {
        m_Type = InstructType::UDF;
        OperandAddImm(Bits<0, 16>());
    }
}

void Arm64Instruction::DecodeUnallocated(void)
{
}

void Arm64Instruction::DecodeLoadStore(void)
{
    if (Bits<24, 6>() == 0b001000)
    {
        DecodeLoadStoreExclusive();
    }
    else if (Bits<27, 3>() == 0b011 && Bits<24, 2>() == 0b00)
    {
        DecodeLoadRegisterLiteral();
    }
    else if (Bits<27, 3>() == 0b101)
    {
        DecodeLoadStorePair();
    }
    else if (Bits<27, 3>() == 0b111)
    {
        DecodeLoadStoreRegister();
    }
    else if (Bits<31, 1>() == 0 && Bits<26, 4>() == 0b0011 && (AArch64_Features & AArch64_FeatureNEON) == 0)
    {
        m_Type = InstructType::INVALID;
    }
    else if (Bits<31, 1>() == 0 && Bits<26, 4>() == 0b0011 && Bits<24, 1>() == 0)
    {
        DecodeAdvSimdLoadStoreMultiple();
    }
    else if (Bits<31, 1>() == 0 && Bits<26, 4>() == 0b0011)
    {
        DecodeAdvSimdLoadStoreSingle();
    }
}

void Arm64Instruction::DecodeDataProcessingRegister(void)
{
    if (Bits<24, 5>() == 0b01010)
    {
        DecodeLogicalShiftedRegister();
    }
    else if (Bits<24, 5>() == 0b01011 && Bits<21, 1>() == 0)
    {
        DecodeAddSubtractShiftedRegister();
    }
    else if (Bits<24, 5>() == 0b01011)
    {
        DecodeAddSubtractExtendedRegister();
    }
    else if (Bits<21, 8>() == 0b11010000)
    {
        DecodeAddSubtractWithCarry();
    }
    else if (Bits<21, 8>() == 0b11010010)
    {
        DecodeConditionalCompare();
    }
    else if (Bits<21, 8>() == 0b11010100)
    {
        DecodeConditionalSelect();
    }
    else if (Bits<30, 1>() == 1 && Bits<21, 8>() == 0b11010110)
    {
        DecodeDataProcessing1Source();
    }
    else if (Bits<30, 1>() == 0 && Bits<21, 8>() == 0b11010110)
    {
        DecodeDataProcessing2Source();
    }
    else if (Bits<24, 5>() == 0b11011)
    {
        DecodeDataProcessing3Source();
    }
}

void Arm64Instruction::DecodeDataProcessingImmediate(void)
{
    if (Bits<24, 2>() == 0b00)
    {
        DecodePcRelativeAddressing();
    }
    else if (Bits<24, 2>() == 0b01)
    {
        DecodeAddSubtractImmediate();
    }
    else if (Bits<23, 3>() == 0b100)
    {
        DecodeLogicalImmediate();
    }
    else if (Bits<23, 3>() == 0b101)
    {
        DecodeMoveWideImmediate();
    }
    else if (Bits<23, 3>() == 0b110)
    {
        DecodeBitfield();
    }
    else
    {
        DecodeExtract();
    }
}

void Arm64Instruction::DecodeBranchExceptionSystem(void)
{
    if (Bits<29, 2>() == 0)
    {
        DecodeUnconditionalBranchImmediate();
    }
    else if (Bits<29, 2>() == 1 && Bits<25, 1>() == 0)
    {
        DecodeCompareAndBranch();
    }
    else if (Bits<29, 2>() == 1)
    {
        DecodeTestAndBranch();
    }
    else if (Bits<25, 7>() == 0b0101010)
    {
        DecodeConditionalBranch();
    }
    else if (Bits<24, 8>() == 0b11010100)
    {
        DecodeExceptionGeneration();
    }
    else if (Bits<22, 10>() == 0b1101010100)
    {
        DecodeSystem();
    }
    else if (Bits<25, 7>() == 0b1101011)
    {
        DecodeUnconditionalBranchRegister();
    }
}

void Arm64Instruction::DecodeDataProcessingSimdVector(void)
{
    if ((AArch64_Features & AArch64_FeatureNEON) == 0)
    {
        m_Type = InstructType::INVALID;
    }
    else if (Bits<31, 1>() == 0 && Bits<24, 2>() == 0b10 && Bits<21, 1>() == 1 && Bits<10, 1>() == 1)
    {
        DecodeAdvSimdThreeSame();
    }
    else if (Bits<31, 1>() == 0 && Bits<24, 2>() == 0b10 && Bits<21, 1>() == 1 && Bits<10, 2>() == 0)
    {
        DecodeAdvSimdThreeDifferent();
    }
    else if (Bits<31, 1>() == 0 && Bits<24, 2>() == 0b10 && Bits<17, 5>() == 0b10000 && Bits<10, 2>() == 0b10)
    {
        DecodeAdvSimdTwoRegisterMisc();
    }
    else if (Bits<31, 1>() == 0 && Bits<24, 2>() == 0b10 && Bits<17, 5>() == 0b11000 && Bits<10, 2>() == 0b10)
    {
        DecodeAdvSimdAcrossLanes();
    }
    else if (Bits<31, 1>() == 0 && Bits<21, 5>() == 0b10000 && Bits<15, 1>() == 0 && Bits<10, 1>() == 1)
    {
        DecodeAdvSimdCopy();
    }
    else if (Bits<31, 1>() == 0 && Bits<29, 1>() == 0 && Bits<24, 2>() == 0b10 && Bits<21, 1>() == 0 && Bits<15, 1>() == 0 && Bits<10, 2>() == 0b10)
    {
        DecodeAdvSimdPermute();
    }
    else if (Bits<31, 1>() == 0 && Bits<29, 1>() == 0 && Bits<21, 5>() == 0b10000 && Bits<15, 1>() == 0 && Bits<10, 2>() == 0)
    {
        DecodeAdvSimdTableLookup();
    }
    else if (Bits<31, 1>() == 0 && Bits<29, 1>() == 1 && Bits<21, 5>() == 0b10000 && Bits<15, 1>() == 0 && Bits<10, 1>() == 0)
    {
        DecodeAdvSimdExtract();
    }
    else if (Bits<29, 3>() == 0b010 && Bits<22, 4>() == 0b1000 && Bits<14, 8>() == 0b10100001 && Bits<10, 2>() == 0b10)
    {
        DecodeCryptoAes();
    }
    else if (Bits<31, 1>() == 0 && Bits<19, 7>() == 0b1100000 && Bits<10, 1>() == 1)
    {
        DecodeAdvSimdModifiedImmediate();
    }
    else if (Bits<31, 1>() == 0 && Bits<23, 3>() == 0b110 && Bits<19, 4>() != 0 && Bits<10, 1>() == 1)
    {
        DecodeAdvSimdShiftByImmediate();
    }
    else if (Bits<31, 1>() == 0 && Bits<24, 2>() == 0b11 && Bits<22, 2>() != 0 && Bits<10, 1>() == 0)
    {
        DecodeAdvSimdVectorIndexedElement();
    }
}

void Arm64Instruction::DecodeDataProcessingSimdScalarFp(void)
{
    if ((AArch64_Features & AArch64_FeatureNEON) == 0)
    {
        m_Type = InstructType::INVALID;
    }
    else if (Bits<30, 2>() == 0b01 && Bits<24, 5>() == 0b11110 && Bits<21, 1>() == 1 && Bits<10, 1>() == 1)
    {
        DecodeAdvSimdScalarThreeSame();
    }
    else if (Bits<30, 2>() == 0b01 && Bits<24, 5>() == 0b11110 && Bits<21, 1>() == 1 && Bits<10, 2>() == 0)
    {
        DecodeAdvSimdScalarThreeDifferent();
    }
    else if (Bits<30, 2>() == 0b01 && Bits<24, 5>() == 0b11110 && Bits<17, 5>() == 0b10000 && Bits<10, 2>() == 0b10)
    {
        DecodeAdvSimdScalarTwoRegisterMisc();
    }
    else if (Bits<30, 2>() == 0b01 && Bits<24, 5>() == 0b11110 && Bits<17, 5>() == 0b11000 && Bits<10, 2>() == 0b10)
    {
        DecodeAdvSimdScalarPairwise();
    }
    else if (Bits<30, 2>() == 0b01 && Bits<24, 5>() == 0b11110 && Bits<21, 3>() == 0 && Bits<15, 1>() == 0 && Bits<10, 1>() == 1)
    {
        DecodeAdvSimdScalarCopy();
    }
    else if (Bits<30, 2>() == 0b01 && Bits<23, 6>() == 0b111110 && Bits<19, 4>() != 0 && Bits<10, 1>() == 1)
    {
        DecodeAdvSimdScalarShiftByImmediate();
    }
    else if (Bits<30, 2>() == 0b01 && Bits<24, 5>() == 0b11111 && Bits<10, 1>() == 0)
    {
        DecodeAdvSimdScalarIndexedElement();
    }
    else if (Bits<24, 8>() == 0b01011110 && Bits<21, 1>() == 0 && Bits<15, 1>() == 0 && Bits<10, 2>() == 0)
    {
        DecodeCryptoShaThreeRegister();
    }
    else if (Bits<24, 8>() == 0b01011110 && Bits<17, 5>() == 0b10100 && Bits<10, 2>() == 0b10)
    {
        DecodeCryptoShaTwoRegister();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11110 && Bits<21, 1>() == 0)
    {
        DecodeFloatingPointFixedConversion();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11110 && Bits<10, 6>() == 0)
    {
        DecodeFloatingPointIntegerConversion();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11110 && Bits<10, 5>() == 0b10000)
    {
        DecodeFloatingPointDataProcessing1();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11110 && Bits<10, 4>() == 0b1000)
    {
        DecodeFloatingPointCompare();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11110 && Bits<10, 3>() == 0b100)
    {
        DecodeFloatingPointImmediate();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11110 && Bits<10, 2>() == 0b01)
    {
        DecodeFloatingPointConditionalCompare();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11110 && Bits<10, 2>() == 0b10)
    {
        DecodeFloatingPointDataProcessing2();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11110 && Bits<10, 2>() == 0b11)
    {
        DecodeFloatingPointConditionalSelect();
    }
    else if (Bits<30, 1>() == 0 && Bits<24, 5>() == 0b11111)
    {
        DecodeFloatingPointDataProcessing3();
    }
}

namespace
{
using InstructType = Arm64Instruction::InstructType;

// Each register file is a contiguous run of Operand::Reg values.
int64_t SignedImmediate(uint64_t Value, bool Is64Bit)
{
    return Is64Bit ? (int64_t)Value : (int64_t)(int32_t)Value;
}

bool MoveWideCanEncode(uint64_t Value, bool Is64Bit)
{
    const uint64_t RegisterMask = Is64Bit ? ~0ull : 0xFFFFFFFFull;
    for (uint32_t Shift = 0; Shift < (Is64Bit ? 64u : 32u); Shift += 16)
    {
        const uint64_t Outside = RegisterMask & ~(0xFFFFull << Shift);
        if ((Value & Outside) == 0 || (~Value & Outside) == 0)
        {
            return true;
        }
    }
    return false;
}

Arm64Instruction::Operand::Reg RegisterFrom(Arm64Instruction::Operand::Reg First, uint32_t RegNo)
{
    return (Arm64Instruction::Operand::Reg)((uint32_t)First + RegNo);
}

Arm64Instruction::Operand::Reg BaseRegister(uint32_t RegNo)
{
    return RegNo == 31 ? Arm64Instruction::Operand::Reg::SP : RegisterFrom(Arm64Instruction::Operand::Reg::X0, RegNo);
}

const InstructType STRUCTURE[2][5] = {
    {InstructType::INVALID, InstructType::ST1, InstructType::ST2, InstructType::ST3, InstructType::ST4},
    {InstructType::INVALID, InstructType::LD1, InstructType::LD2, InstructType::LD3, InstructType::LD4},
};

const InstructType THREE_SAME_INTEGER[24][2] = {
    {InstructType::SHADD, InstructType::UHADD},
    {InstructType::SQADD, InstructType::UQADD},
    {InstructType::SRHADD, InstructType::URHADD},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::SHSUB, InstructType::UHSUB},
    {InstructType::SQSUB, InstructType::UQSUB},
    {InstructType::CMGT, InstructType::CMHI},
    {InstructType::CMGE, InstructType::CMHS},
    {InstructType::SSHL, InstructType::USHL},
    {InstructType::SQSHL, InstructType::UQSHL},
    {InstructType::SRSHL, InstructType::URSHL},
    {InstructType::SQRSHL, InstructType::UQRSHL},
    {InstructType::SMAX, InstructType::UMAX},
    {InstructType::SMIN, InstructType::UMIN},
    {InstructType::SABD, InstructType::UABD},
    {InstructType::SABA, InstructType::UABA},
    {InstructType::ADD, InstructType::SUB},
    {InstructType::CMTST, InstructType::CMEQ},
    {InstructType::MLA, InstructType::MLS},
    {InstructType::MUL, InstructType::PMUL},
    {InstructType::SMAXP, InstructType::UMAXP},
    {InstructType::SMINP, InstructType::UMINP},
    {InstructType::SQDMULH, InstructType::SQRDMULH},
    {InstructType::ADDP, InstructType::INVALID},
};

const InstructType THREE_SAME_FLOAT[8][2][2] = {
    {{InstructType::FMAXNM, InstructType::FMINNM}, {InstructType::FMAXNMP, InstructType::FMINNMP}},
    {{InstructType::FMLA, InstructType::FMLS}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::FADD, InstructType::FSUB}, {InstructType::FADDP, InstructType::FABD}},
    {{InstructType::FMULX, InstructType::INVALID}, {InstructType::FMUL, InstructType::INVALID}},
    {{InstructType::FCMEQ, InstructType::INVALID}, {InstructType::FCMGE, InstructType::FCMGT}},
    {{InstructType::INVALID, InstructType::INVALID}, {InstructType::FACGE, InstructType::FACGT}},
    {{InstructType::FMAX, InstructType::FMIN}, {InstructType::FMAXP, InstructType::FMINP}},
    {{InstructType::FRECPS, InstructType::FRSQRTS}, {InstructType::FDIV, InstructType::INVALID}},
};

const InstructType SHIFT_BY_IMMEDIATE[32][2] = {
    {InstructType::SSHR, InstructType::USHR},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::SSRA, InstructType::USRA},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::SRSHR, InstructType::URSHR},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::SRSRA, InstructType::URSRA},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::SRI},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::SHL, InstructType::SLI},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::SQSHLU},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::SQSHL, InstructType::UQSHL},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::SHRN, InstructType::SQSHRUN},
    {InstructType::RSHRN, InstructType::SQRSHRUN},
    {InstructType::SQSHRN, InstructType::UQSHRN},
    {InstructType::SQRSHRN, InstructType::UQRSHRN},
    {InstructType::SSHLL, InstructType::USHLL},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::SCVTF, InstructType::UCVTF},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::INVALID, InstructType::INVALID},
    {InstructType::FCVTZS, InstructType::FCVTZU},
};

const InstructType INDEXED_ELEMENT[16][2][2] = {
    {{InstructType::INVALID, InstructType::INVALID}, {InstructType::MLA, InstructType::MLA}},
    {{InstructType::FMLA, InstructType::FMLA}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::SMLAL, InstructType::SMLAL2}, {InstructType::UMLAL, InstructType::UMLAL2}},
    {{InstructType::SQDMLAL, InstructType::SQDMLAL2}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::INVALID, InstructType::INVALID}, {InstructType::MLS, InstructType::MLS}},
    {{InstructType::FMLS, InstructType::FMLS}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::SMLSL, InstructType::SMLSL2}, {InstructType::UMLSL, InstructType::UMLSL2}},
    {{InstructType::SQDMLSL, InstructType::SQDMLSL2}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::MUL, InstructType::MUL}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::FMUL, InstructType::FMUL}, {InstructType::FMULX, InstructType::FMULX}},
    {{InstructType::SMULL, InstructType::SMULL2}, {InstructType::UMULL, InstructType::UMULL2}},
    {{InstructType::SQDMULL, InstructType::SQDMULL2}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::SQDMULH, InstructType::SQDMULH}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::SQRDMULH, InstructType::SQRDMULH}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::INVALID, InstructType::INVALID}, {InstructType::INVALID, InstructType::INVALID}},
    {{InstructType::INVALID, InstructType::INVALID}, {InstructType::INVALID, InstructType::INVALID}},
};
} // namespace

Arm64Instruction::Operand::Vess Arm64Instruction::VectorElement(uint32_t Size)
{
    static const Operand::Vess ELEMENT[4] = {Operand::Vess::B, Operand::Vess::H, Operand::Vess::S, Operand::Vess::D};
    return ELEMENT[Size];
}

Arm64Instruction::Operand::Vas Arm64Instruction::VectorArrangement(uint32_t Size, uint32_t Q)
{
    static const Operand::Vas ARRANGEMENT[4][2] = {
        {Operand::Vas::B8, Operand::Vas::B16},
        {Operand::Vas::H4, Operand::Vas::H8},
        {Operand::Vas::S2, Operand::Vas::S4},
        {Operand::Vas::Invalid, Operand::Vas::D2},
    };
    return ARRANGEMENT[Size][Q];
}

void Arm64Instruction::DecodeAdvSimdThreeSame(void)
{
    const uint32_t Q = Bits<30, 1>();
    const uint32_t U = Bits<29, 1>();
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<11, 5>();

    InstructType Type = InstructType::INVALID;
    Operand::Vas Vas = Operand::Vas::Invalid;
    if (opcode == 0b00011)
    {
        static const InstructType LOGICAL[2][4] = {
            {InstructType::AND, InstructType::BIC, InstructType::ORR, InstructType::ORN},
            {InstructType::EOR, InstructType::BSL, InstructType::BIT, InstructType::BIF},
        };
        Type = LOGICAL[U][size];
        Vas = Q ? Operand::Vas::B16 : Operand::Vas::B8;
        if (Type == InstructType::ORR && Rn() == Rm())
        {
            m_Type = InstructType::MOV;
            OperandAddVectorRegister(Rd(), Vas);
            OperandAddVectorRegister(Rn(), Vas);
            return;
        }
    }
    else if (opcode >= 0b11000)
    {
        static const Operand::Vas ARRANGEMENT[2][2] = {
            {Operand::Vas::S2, Operand::Vas::S4},
            {Operand::Vas::Invalid, Operand::Vas::D2},
        };
        const uint32_t sz = Bits<22, 1>();
        Vas = ARRANGEMENT[sz][Q];
        if (Vas != Operand::Vas::Invalid)
        {
            Type = THREE_SAME_FLOAT[opcode - 0b11000][U][size >> 1];
        }
    }
    else
    {
        const uint32_t ALLOWS_64BIT_ELEMENTS = 1u << 0b00001 | 1u << 0b00101 | 1u << 0b00110 | 1u << 0b00111 | 1u << 0b01000 | 1u << 0b01001 |
                                               1u << 0b01010 | 1u << 0b01011 | 1u << 0b10000 | 1u << 0b10001 | 1u << 0b10111;
        bool Valid = size != 3 || (Q == 1 && ((ALLOWS_64BIT_ELEMENTS >> opcode) & 1) != 0);
        if (opcode == 0b10011 && U == 1 && size != 0)
        {
            Valid = false;
        }
        if (opcode == 0b10110 && size == 0)
        {
            Valid = false;
        }
        if (Valid)
        {
            Type = THREE_SAME_INTEGER[opcode][U];
            Vas = VectorArrangement(size, Q);
        }
    }
    if (Type == InstructType::INVALID)
    {
        return;
    }
    m_Type = Type;
    OperandAddVectorRegister(Rd(), Vas);
    OperandAddVectorRegister(Rn(), Vas);
    OperandAddVectorRegister(Rm(), Vas);
}

void Arm64Instruction::DecodeAdvSimdThreeDifferent(void)
{
    const uint32_t Q = Bits<30, 1>();
    const uint32_t U = Bits<29, 1>();
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<12, 4>();

    static const InstructType THREE_DIFFERENT[16][2][2] = {
        {{InstructType::SADDL, InstructType::SADDL2}, {InstructType::UADDL, InstructType::UADDL2}},
        {{InstructType::SADDW, InstructType::SADDW2}, {InstructType::UADDW, InstructType::UADDW2}},
        {{InstructType::SSUBL, InstructType::SSUBL2}, {InstructType::USUBL, InstructType::USUBL2}},
        {{InstructType::SSUBW, InstructType::SSUBW2}, {InstructType::USUBW, InstructType::USUBW2}},
        {{InstructType::ADDHN, InstructType::ADDHN2}, {InstructType::RADDHN, InstructType::RADDHN2}},
        {{InstructType::SABAL, InstructType::SABAL2}, {InstructType::UABAL, InstructType::UABAL2}},
        {{InstructType::SUBHN, InstructType::SUBHN2}, {InstructType::RSUBHN, InstructType::RSUBHN2}},
        {{InstructType::SABDL, InstructType::SABDL2}, {InstructType::UABDL, InstructType::UABDL2}},
        {{InstructType::SMLAL, InstructType::SMLAL2}, {InstructType::UMLAL, InstructType::UMLAL2}},
        {{InstructType::SQDMLAL, InstructType::SQDMLAL2}, {InstructType::INVALID, InstructType::INVALID}},
        {{InstructType::SMLSL, InstructType::SMLSL2}, {InstructType::UMLSL, InstructType::UMLSL2}},
        {{InstructType::SQDMLSL, InstructType::SQDMLSL2}, {InstructType::INVALID, InstructType::INVALID}},
        {{InstructType::SMULL, InstructType::SMULL2}, {InstructType::UMULL, InstructType::UMULL2}},
        {{InstructType::SQDMULL, InstructType::SQDMULL2}, {InstructType::INVALID, InstructType::INVALID}},
        {{InstructType::PMULL, InstructType::PMULL2}, {InstructType::INVALID, InstructType::INVALID}},
        {{InstructType::INVALID, InstructType::INVALID}, {InstructType::INVALID, InstructType::INVALID}},
    };
    static const Operand::Vas NARROW[4][2] = {
        {Operand::Vas::B8, Operand::Vas::B16},
        {Operand::Vas::H4, Operand::Vas::H8},
        {Operand::Vas::S2, Operand::Vas::S4},
        {Operand::Vas::D1, Operand::Vas::D2},
    };
    static const Operand::Vas WIDE[4] = {Operand::Vas::H8, Operand::Vas::S4, Operand::Vas::D2, Operand::Vas::Q1};

    bool Valid = size != 3;
    if (opcode == 0b1001 || opcode == 0b1011 || opcode == 0b1101)
    {
        Valid = size == 1 || size == 2;
    }
    else if (opcode == 0b1110)
    {
        Valid = size == 0 || size == 3;
    }
    if (!Valid || THREE_DIFFERENT[opcode][U][Q] == InstructType::INVALID)
    {
        return;
    }
    m_Type = THREE_DIFFERENT[opcode][U][Q];
    if (opcode == 0b0001 || opcode == 0b0011)
    {
        OperandAddVectorRegister(Rd(), WIDE[size]);
        OperandAddVectorRegister(Rn(), WIDE[size]);
        OperandAddVectorRegister(Rm(), NARROW[size][Q]);
    }
    else if (opcode == 0b0100 || opcode == 0b0110)
    {
        OperandAddVectorRegister(Rd(), NARROW[size][Q]);
        OperandAddVectorRegister(Rn(), WIDE[size]);
        OperandAddVectorRegister(Rm(), WIDE[size]);
    }
    else
    {
        OperandAddVectorRegister(Rd(), WIDE[size]);
        OperandAddVectorRegister(Rn(), NARROW[size][Q]);
        OperandAddVectorRegister(Rm(), NARROW[size][Q]);
    }
}

void Arm64Instruction::DecodeAdvSimdTwoRegisterMisc(void)
{
    const uint32_t Q = Bits<30, 1>();
    const uint32_t U = Bits<29, 1>();
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<12, 5>();

    static const Operand::Vas WIDE[4] = {Operand::Vas::H8, Operand::Vas::S4, Operand::Vas::D2, Operand::Vas::Invalid};

    if (opcode == 0b10110 || opcode == 0b10111)
    {
        static const Operand::Vas NARROW_FLOAT[2][2] = {
            {Operand::Vas::H4, Operand::Vas::H8},
            {Operand::Vas::S2, Operand::Vas::S4},
        };
        static const Operand::Vas WIDE_FLOAT[2] = {Operand::Vas::S4, Operand::Vas::D2};
        if (size > 1)
        {
            return;
        }
        if (opcode == 0b10110 && U == 0)
        {
            m_Type = Q ? InstructType::FCVTN2 : InstructType::FCVTN;
        }
        else if (opcode == 0b10110 && size == 1)
        {
            m_Type = Q ? InstructType::FCVTXN2 : InstructType::FCVTXN;
        }
        else if (opcode == 0b10111 && U == 0)
        {
            m_Type = Q ? InstructType::FCVTL2 : InstructType::FCVTL;
            OperandAddVectorRegister(Rd(), WIDE_FLOAT[size]);
            OperandAddVectorRegister(Rn(), NARROW_FLOAT[size][Q]);
            return;
        }
        else
        {
            return;
        }
        OperandAddVectorRegister(Rd(), NARROW_FLOAT[size][Q]);
        OperandAddVectorRegister(Rn(), WIDE_FLOAT[size]);
        return;
    }
    if ((opcode >= 0b01100 && opcode <= 0b01111) || opcode >= 0b11000)
    {
        static const InstructType FLOAT[12][2][2] = {
            {{InstructType::INVALID, InstructType::FCMGT}, {InstructType::INVALID, InstructType::FCMGE}},
            {{InstructType::INVALID, InstructType::FCMEQ}, {InstructType::INVALID, InstructType::FCMLE}},
            {{InstructType::INVALID, InstructType::FCMLT}, {InstructType::INVALID, InstructType::INVALID}},
            {{InstructType::INVALID, InstructType::FABS}, {InstructType::INVALID, InstructType::FNEG}},
            {{InstructType::FRINTN, InstructType::FRINTP}, {InstructType::FRINTA, InstructType::INVALID}},
            {{InstructType::FRINTM, InstructType::FRINTZ}, {InstructType::FRINTX, InstructType::FRINTI}},
            {{InstructType::FCVTNS, InstructType::FCVTPS}, {InstructType::FCVTNU, InstructType::FCVTPU}},
            {{InstructType::FCVTMS, InstructType::FCVTZS}, {InstructType::FCVTMU, InstructType::FCVTZU}},
            {{InstructType::FCVTAS, InstructType::URECPE}, {InstructType::FCVTAU, InstructType::URSQRTE}},
            {{InstructType::SCVTF, InstructType::FRECPE}, {InstructType::UCVTF, InstructType::FRSQRTE}},
            {{InstructType::INVALID, InstructType::INVALID}, {InstructType::INVALID, InstructType::INVALID}},
            {{InstructType::INVALID, InstructType::INVALID}, {InstructType::INVALID, InstructType::FSQRT}},
        };
        static const Operand::Vas FLOAT_ARRANGEMENT[2][2] = {
            {Operand::Vas::S2, Operand::Vas::S4},
            {Operand::Vas::Invalid, Operand::Vas::D2},
        };
        const InstructType Type = FLOAT[opcode < 0b11000 ? opcode - 0b01100 : opcode - 0b11000 + 4][U][size >> 1];
        const uint32_t sz = Bits<22, 1>();
        const Operand::Vas Vas = FLOAT_ARRANGEMENT[sz][Q];
        if (Type == InstructType::INVALID || Vas == Operand::Vas::Invalid)
        {
            return;
        }
        if ((Type == InstructType::URECPE || Type == InstructType::URSQRTE) && sz != 0)
        {
            return;
        }
        m_Type = Type;
        OperandAddVectorRegister(Rd(), Vas);
        OperandAddVectorRegister(Rn(), Vas);
        if (opcode <= 0b01110)
        {
            OperandAddFP(0.0, Operand::ImmDisplay::Decimal1);
        }
        return;
    }

    static const InstructType INTEGER[22][2] = {
        {InstructType::REV64, InstructType::REV32},
        {InstructType::REV16, InstructType::INVALID},
        {InstructType::SADDLP, InstructType::UADDLP},
        {InstructType::SUQADD, InstructType::USQADD},
        {InstructType::CLS, InstructType::CLZ},
        {InstructType::CNT, InstructType::MVN},
        {InstructType::SADALP, InstructType::UADALP},
        {InstructType::SQABS, InstructType::SQNEG},
        {InstructType::CMGT, InstructType::CMGE},
        {InstructType::CMEQ, InstructType::CMLE},
        {InstructType::CMLT, InstructType::INVALID},
        {InstructType::ABS, InstructType::NEG},
        {InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID},
        {InstructType::XTN, InstructType::SQXTUN},
        {InstructType::INVALID, InstructType::SHLL},
        {InstructType::SQXTN, InstructType::UQXTN},
        {InstructType::INVALID, InstructType::INVALID},
    };
    static const InstructType UPPER_HALF[3][2] = {
        {InstructType::XTN2, InstructType::SQXTUN2},
        {InstructType::INVALID, InstructType::SHLL2},
        {InstructType::SQXTN2, InstructType::UQXTN2},
    };
    const uint32_t ALLOWS_64BIT_ELEMENTS = 1u << 0b00011 | 1u << 0b00111 | 1u << 0b01000 | 1u << 0b01001 | 1u << 0b01010 | 1u << 0b01011;
    bool Valid = size != 3 || (Q == 1 && ((ALLOWS_64BIT_ELEMENTS >> opcode) & 1) != 0);
    if (opcode == 0b00000 && U == 1 && size == 2)
    {
        Valid = false;
    }
    if (opcode == 0b00001 && size != 0)
    {
        Valid = false;
    }
    if (opcode == 0b00101 && size > U)
    {
        Valid = false;
    }
    InstructType Type = INTEGER[opcode][U];
    if (!Valid || Type == InstructType::INVALID)
    {
        return;
    }
    if (opcode >= 0b10010 && Q == 1)
    {
        Type = UPPER_HALF[opcode - 0b10010][U];
    }
    if (opcode == 0b00101 && size == 1)
    {
        Type = InstructType::RBIT;
    }
    m_Type = Type;
    if (opcode == 0b00010 || opcode == 0b00110)
    {
        static const Operand::Vas PAIRWISE_LONG[3][2] = {
            {Operand::Vas::H4, Operand::Vas::H8},
            {Operand::Vas::S2, Operand::Vas::S4},
            {Operand::Vas::D1, Operand::Vas::D2},
        };
        OperandAddVectorRegister(Rd(), PAIRWISE_LONG[size][Q]);
        OperandAddVectorRegister(Rn(), VectorArrangement(size, Q));
    }
    else if (opcode == 0b00101)
    {
        OperandAddVectorRegister(Rd(), VectorArrangement(0, Q));
        OperandAddVectorRegister(Rn(), VectorArrangement(0, Q));
    }
    else if (opcode == 0b10010 || opcode == 0b10100)
    {
        OperandAddVectorRegister(Rd(), VectorArrangement(size, Q));
        OperandAddVectorRegister(Rn(), WIDE[size]);
    }
    else if (opcode == 0b10011)
    {
        OperandAddVectorRegister(Rd(), WIDE[size]);
        OperandAddVectorRegister(Rn(), VectorArrangement(size, Q));
        OperandAddImm(8 << size, size == 0 ? Operand::ImmDisplay::Default : Operand::ImmDisplay::Decimal);
    }
    else
    {
        OperandAddVectorRegister(Rd(), VectorArrangement(size, Q));
        OperandAddVectorRegister(Rn(), VectorArrangement(size, Q));
        if (opcode >= 0b01000 && opcode <= 0b01010)
        {
            OperandAddImm(0);
        }
    }
}

void Arm64Instruction::DecodeAdvSimdAcrossLanes(void)
{
    const uint32_t Q = Bits<30, 1>();
    const uint32_t U = Bits<29, 1>();
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<12, 5>();

    if (opcode == 0b01100 || opcode == 0b01111)
    {
        const uint32_t sz = Bits<22, 1>();
        if (U == 0 || sz != 0 || Q == 0)
        {
            return;
        }
        if (opcode == 0b01100)
        {
            m_Type = (size >> 1) != 0 ? InstructType::FMINNMV : InstructType::FMAXNMV;
        }
        else
        {
            m_Type = (size >> 1) != 0 ? InstructType::FMINV : InstructType::FMAXV;
        }
        OperandAddFPR32Register(Rd());
        OperandAddVectorRegister(Rn(), Operand::Vas::S4);
        return;
    }

    static const Operand::Vas ARRANGEMENT[3][2] = {
        {Operand::Vas::B8, Operand::Vas::B16},
        {Operand::Vas::H4, Operand::Vas::H8},
        {Operand::Vas::Invalid, Operand::Vas::S4},
    };
    InstructType Type = InstructType::INVALID;
    uint32_t ResultSize = size;
    if (opcode == 0b00011)
    {
        Type = U ? InstructType::UADDLV : InstructType::SADDLV;
        ResultSize = size + 1;
    }
    else if (opcode == 0b01010)
    {
        Type = U ? InstructType::UMAXV : InstructType::SMAXV;
    }
    else if (opcode == 0b11010)
    {
        Type = U ? InstructType::UMINV : InstructType::SMINV;
    }
    else if (opcode == 0b11011 && U == 0)
    {
        Type = InstructType::ADDV;
    }
    if (Type == InstructType::INVALID || size == 3 || ARRANGEMENT[size][Q] == Operand::Vas::Invalid)
    {
        return;
    }
    m_Type = Type;
    OperandAddFPRegister(Rd(), ResultSize);
    OperandAddVectorRegister(Rn(), ARRANGEMENT[size][Q]);
}

void Arm64Instruction::DecodeAdvSimdCopy(void)
{
    const uint32_t Q = Bits<30, 1>();
    const uint32_t op = Bits<29, 1>();
    const uint32_t imm5 = Bits<16, 5>();
    const uint32_t imm4 = Bits<11, 4>();
    if ((imm5 & 0xF) == 0)
    {
        return;
    }

    const uint32_t size = (uint32_t)std::countr_zero(imm5);
    const int32_t index = imm5 >> (size + 1);

    if (op == 1)
    {
        if (Q == 0)
        {
            return;
        }
        m_Type = InstructType::MOV;
        OperandAddVectorRegisterVess(Rd(), VectorElement(size), index);
        OperandAddVectorRegisterVess(Rn(), VectorElement(size), imm4 >> size);
    }
    else if (imm4 == 0b0000 && VectorArrangement(size, Q) != Operand::Vas::Invalid)
    {
        m_Type = InstructType::DUP;
        OperandAddVectorRegister(Rd(), VectorArrangement(size, Q));
        OperandAddVectorRegisterVess(Rn(), VectorElement(size), index);
    }
    else if (imm4 == 0b0001 && VectorArrangement(size, Q) != Operand::Vas::Invalid)
    {
        m_Type = InstructType::DUP;
        OperandAddVectorRegister(Rd(), VectorArrangement(size, Q));
        OperandAddGPRegister(Rn(), size == 3);
    }
    else if (imm4 == 0b0011 && Q == 1)
    {
        m_Type = InstructType::MOV;
        OperandAddVectorRegisterVess(Rd(), VectorElement(size), index);
        OperandAddGPRegister(Rn(), size == 3);
    }
    else if (imm4 == 0b0101 && size < 2 + Q)
    {
        m_Type = InstructType::SMOV;
        OperandAddGPRegister(Rd(), Q == 1);
        OperandAddVectorRegisterVess(Rn(), VectorElement(size), index);
    }
    else if (imm4 == 0b0111 && (Q == 1 ? size == 3 : size < 3))
    {
        m_Type = size >= 2 ? InstructType::MOV : InstructType::UMOV;
        OperandAddGPRegister(Rd(), Q == 1);
        OperandAddVectorRegisterVess(Rn(), VectorElement(size), index);
    }
}

void Arm64Instruction::DecodeAdvSimdPermute(void)
{
    static const InstructType PERMUTE[8] = {
        InstructType::INVALID,
        InstructType::UZP1,
        InstructType::TRN1,
        InstructType::ZIP1,
        InstructType::INVALID,
        InstructType::UZP2,
        InstructType::TRN2,
        InstructType::ZIP2,
    };
    const Operand::Vas Vas = VectorArrangement(Bits<22, 2>(), Bits<30, 1>());
    if (PERMUTE[Bits<12, 3>()] == InstructType::INVALID || Vas == Operand::Vas::Invalid)
    {
        return;
    }
    m_Type = PERMUTE[Bits<12, 3>()];
    OperandAddVectorRegister(Rd(), Vas);
    OperandAddVectorRegister(Rn(), Vas);
    OperandAddVectorRegister(Rm(), Vas);
}

void Arm64Instruction::DecodeAdvSimdTableLookup(void)
{
    const Operand::Vas Vas = Bits<30, 1>() != 0 ? Operand::Vas::B16 : Operand::Vas::B8;
    m_Type = Bits<12, 1>() != 0 ? InstructType::TBX : InstructType::TBL;
    OperandAddVectorRegister(Rd(), Vas);
    for (uint32_t i = 0, n = Bits<13, 2>(); i <= n; i++)
    {
        OperandAddVectorRegister((Rn() + i) % 32, Operand::Vas::B16);
    }
    OperandAddVectorRegister(Rm(), Vas);
}

void Arm64Instruction::DecodeAdvSimdExtract(void)
{
    const uint32_t Q = Bits<30, 1>();
    const uint32_t imm4 = Bits<11, 4>();
    if (Q == 0 && imm4 >= 8)
    {
        return;
    }
    const Operand::Vas Vas = Q != 0 ? Operand::Vas::B16 : Operand::Vas::B8;
    m_Type = InstructType::EXT;
    OperandAddVectorRegister(Rd(), Vas);
    OperandAddVectorRegister(Rn(), Vas);
    OperandAddVectorRegister(Rm(), Vas);
    OperandAddImm(imm4);
}

void Arm64Instruction::DecodeCryptoAes(void)
{
    static const InstructType AES[4] = {InstructType::AESE, InstructType::AESD, InstructType::AESMC, InstructType::AESIMC};
    m_Type = AES[Bits<12, 2>()];
    OperandAddVectorRegister(Rd(), Operand::Vas::B16);
    OperandAddVectorRegister(Rn(), Operand::Vas::B16);
}

void Arm64Instruction::DecodeAdvSimdModifiedImmediate(void)
{
    const uint32_t Q = Bits<30, 1>();
    const uint32_t op = Bits<29, 1>();
    const uint32_t cmode = Bits<12, 4>();
    const uint32_t imm8 = (Bits<16, 3>() << 5) | Bits<5, 5>();
    if (Bits<11, 1>() != 0)
    {
        return;
    }
    if (cmode == 0b1111)
    {
        if (op == 1 && Q == 0)
        {
            return;
        }
        m_Type = InstructType::FMOV;
        OperandAddVectorRegister(Rd(), VectorArrangement(2 + op, Q));
        OperandAddFP(FPImmFloat(imm8));
    }
    else if (cmode == 0b1110)
    {
        m_Type = InstructType::MOVI;
        if (op == 0)
        {
            OperandAddVectorRegister(Rd(), VectorArrangement(0, Q));
            OperandAddImm(imm8, Operand::ImmDisplay::Hex);
            return;
        }
        if (Q == 0)
        {
            OperandAddFPR64Register(Rd());
        }
        else
        {
            OperandAddVectorRegister(Rd(), Operand::Vas::D2);
        }
        OperandAddImm(DecodeAdvSIMDModImmType10((uint8_t)imm8), Operand::ImmDisplay::ZeroExtend);
    }
    else if ((cmode & 0b1110) == 0b1100)
    {
        m_Type = op != 0 ? InstructType::MVNI : InstructType::MOVI;
        OperandAddVectorRegister(Rd(), VectorArrangement(2, Q));
        OperandAddImm(imm8, Operand::ImmDisplay::Hex, Operand::Shift::MSL, (cmode & 1) != 0 ? 16 : 8);
    }
    else
    {
        static const InstructType SHIFTED[2][2] = {
            {InstructType::MOVI, InstructType::ORR},
            {InstructType::MVNI, InstructType::BIC},
        };
        const uint32_t Shift = (cmode & 0b0110) << 2;
        m_Type = SHIFTED[op][cmode & 1];
        OperandAddVectorRegister(Rd(), VectorArrangement((cmode & 0b1000) != 0 ? 1 : 2, Q));
        OperandAddImm(imm8, Operand::ImmDisplay::Hex, Shift != 0 ? Operand::Shift::LSL : Operand::Shift::Invalid, Shift);
    }
}

void Arm64Instruction::DecodeAdvSimdShiftByImmediate(void)
{
    static const InstructType UPPER_HALF[5][2] = {
        {InstructType::SHRN2, InstructType::SQSHRUN2},
        {InstructType::RSHRN2, InstructType::SQRSHRUN2},
        {InstructType::SQSHRN2, InstructType::UQSHRN2},
        {InstructType::SQRSHRN2, InstructType::UQRSHRN2},
        {InstructType::SSHLL2, InstructType::USHLL2},
    };
    const uint32_t Q = Bits<30, 1>();
    const uint32_t U = Bits<29, 1>();
    const uint32_t opcode = Bits<11, 5>();
    const uint32_t size = (uint32_t)std::bit_width(Bits<19, 4>()) - 1;
    const uint32_t esize = 8u << size;
    const uint32_t immhb = Bits<16, 7>();
    const bool NarrowOrLong = opcode >= 0b10000 && opcode <= 0b10100;
    if (SHIFT_BY_IMMEDIATE[opcode][U] == InstructType::INVALID || (size == 3 && (Q == 0 || NarrowOrLong)) || (opcode >= 0b11100 && size < 2))
    {
        return;
    }
    m_Type = NarrowOrLong && Q == 1 ? UPPER_HALF[opcode - 0b10000][U] : SHIFT_BY_IMMEDIATE[opcode][U];
    if (opcode == 0b10100)
    {
        OperandAddVectorRegister(Rd(), VectorArrangement(size + 1, 1));
        OperandAddVectorRegister(Rn(), VectorArrangement(size, Q));
    }
    else if (NarrowOrLong)
    {
        OperandAddVectorRegister(Rd(), VectorArrangement(size, Q));
        OperandAddVectorRegister(Rn(), VectorArrangement(size + 1, 1));
    }
    else
    {
        OperandAddVectorRegister(Rd(), VectorArrangement(size, Q));
        OperandAddVectorRegister(Rn(), VectorArrangement(size, Q));
    }
    const bool LeftShift = opcode == 0b01010 || opcode == 0b01100 || opcode == 0b01110 || opcode == 0b10100;
    OperandAddImm(LeftShift ? immhb - esize : 2 * esize - immhb);
}

void Arm64Instruction::DecodeAdvSimdVectorIndexedElement(void)
{
    const uint32_t Q = Bits<30, 1>();
    const uint32_t U = Bits<29, 1>();
    const uint32_t size = Bits<22, 2>();
    const uint32_t L = Bits<21, 1>();
    const uint32_t opcode = Bits<12, 4>();
    const bool Float = opcode < 0b1100 && (opcode & 0b0011) == 0b0001;
    const bool Long = opcode < 0b1100 && (opcode & 0b0010) != 0;
    if (INDEXED_ELEMENT[opcode][U][Q] == InstructType::INVALID)
    {
        return;
    }
    if (Float ? size < 2 || (size == 3 && (Q == 0 || L == 1)) : size == 0 || size == 3)
    {
        return;
    }
    const uint32_t index = ((Bits<11, 1>() << 2) | Bits<20, 2>()) >> (size - 1);
    const uint32_t ElementReg = size == 1 ? Bits<16, 4>() : Bits<16, 5>();
    m_Type = INDEXED_ELEMENT[opcode][U][Q];
    OperandAddVectorRegister(Rd(), Long ? VectorArrangement(size + 1, 1) : VectorArrangement(size, Q));
    OperandAddVectorRegister(Rn(), VectorArrangement(size, Q));
    OperandAddVectorRegisterVess(ElementReg, VectorElement(size), index);
}

void Arm64Instruction::DecodePcRelativeAddressing(void)
{
    const uint32_t immhi = Bits<5, 19>();
    const uint32_t immlo = Bits<29, 2>();
    const int64_t imm = (int32_t)(((immhi << 2) | immlo) << 11) >> 11;
    if (Bits<31, 1>() == 0)
    {
        m_Type = InstructType::ADR;
        OperandAddGPR64Register(Rd());
        OperandAddImm(m_Address + imm, Operand::ImmDisplay::Hex);
    }
    else
    {
        m_Type = InstructType::ADRP;
        OperandAddGPR64Register(Rd());
        OperandAddImm((imm << 12) + (m_Address & ~0xfffull), Operand::ImmDisplay::Hex);
    }
}

void Arm64Instruction::DecodeAddSubtractImmediate(void)
{
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t op = Bits<30, 1>();
    const uint32_t S = Bits<29, 1>();
    const uint32_t sh = Bits<22, 1>();
    const uint32_t imm12 = Bits<10, 12>();
    if (Bits<23, 1>() != 0)
    {
        return;
    }
    m_Type = op != 0 ? InstructType::SUB : InstructType::ADD;
    if (S != 0)
    {
        m_UpdateFlags = true;
        if (Rd() == 31)
        {
            m_Type = op != 0 ? InstructType::CMP : InstructType::CMN;
        }
        else
        {
            OperandAddGPRegister(Rd(), sf);
        }
    }
    else
    {
        OperandAddGPOrSPRegister(Rd(), sf);
    }
    OperandAddGPOrSPRegister(Rn(), sf);
    if (op == 0 && S == 0 && imm12 == 0 && sh == 0 && (Rd() == 31 || Rn() == 31))
    {
        m_Type = InstructType::MOV;
        return;
    }
    OperandAddImm(imm12, Operand::ImmDisplay::Default, sh != 0 ? Operand::Shift::LSL : Operand::Shift::Invalid, sh != 0 ? 12 : 0);
}

void Arm64Instruction::DecodeLogicalImmediate(void)
{
    static const InstructType LOGICAL[4] = {InstructType::AND, InstructType::ORR, InstructType::EOR, InstructType::AND};
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t opc = Bits<29, 2>();
    const uint32_t size = sf ? 64 : 32;
    const uint32_t N = Bits<22, 1>();
    const uint64_t imm = Bits<10, 13>();
    if ((!sf && N != 0) || !IsValidLogicalImmediate(imm, size))
    {
        return;
    }
    m_Type = LOGICAL[opc];
    if (opc == 0b11)
    {
        m_UpdateFlags = true;
        if (Rd() == 31)
        {
            m_Type = InstructType::TST;
        }
        else
        {
            OperandAddGPRegister(Rd(), sf);
        }
    }
    else
    {
        OperandAddGPOrSPRegister(Rd(), sf);
    }
    const uint64_t Mask = DecodeBitMasks(imm, size);
    if (opc == 0b01 && Rn() == 31 && !MoveWideCanEncode(Mask, sf))
    {
        m_Type = InstructType::MOV;
        OperandAddImm(SignedImmediate(Mask, sf));
        return;
    }
    OperandAddGPRegister(Rn(), sf);
    OperandAddImm(Mask);
}

void Arm64Instruction::DecodeMoveWideImmediate(void)
{
    static const InstructType MOVE_WIDE[4] = {InstructType::MOVN, InstructType::INVALID, InstructType::MOVZ, InstructType::MOVK};
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t opc = Bits<29, 2>();
    const uint32_t hw = Bits<21, 2>();
    if (MOVE_WIDE[opc] == InstructType::INVALID || (!sf && hw >= 2))
    {
        return;
    }
    const uint32_t imm16 = Bits<5, 16>();
    const bool MovePreferred = !(imm16 == 0 && hw != 0) && (opc == 0b10 || sf || imm16 != 0xFFFF);
    m_Type = MOVE_WIDE[opc];
    OperandAddGPRegister(Rd(), sf);
    if (m_Type != InstructType::MOVK && MovePreferred)
    {
        const uint64_t Shifted = (uint64_t)imm16 << (hw << 4);
        m_Type = InstructType::MOV;
        OperandAddImm(SignedImmediate(opc == 0b00 ? ~Shifted : Shifted, sf));
        return;
    }
    OperandAddImm(imm16, Operand::ImmDisplay::Hex, Operand::Shift::LSL, hw << 4);
}

void Arm64Instruction::DecodeBitfield(void)
{
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t opc = Bits<29, 2>();
    const uint32_t immr = Bits<16, 6>();
    const uint32_t imms = Bits<10, 6>();
    const uint32_t N = Bits<22, 1>();
    const uint32_t datasize = sf ? 64 : 32;
    if (opc == 0b11 || N != (uint32_t)sf || immr >= datasize || imms >= datasize)
    {
        return;
    }

    if (opc == 0b01)
    {
        if (imms < immr)
        {
            m_Type = InstructType::BFI;
            OperandAddGPRegister(Rd(), sf);
            OperandAddGPRegister(Rn(), sf);
            OperandAddImm((datasize - immr) % datasize);
            OperandAddImm(imms + 1);
        }
        else
        {
            m_Type = InstructType::BFXIL;
            OperandAddGPRegister(Rd(), sf);
            OperandAddGPRegister(Rn(), sf);
            OperandAddImm(immr);
            OperandAddImm(imms - immr + 1);
        }
        return;
    }

    const bool Signed = opc == 0b00;
    if (imms == datasize - 1)
    {
        m_Type = Signed ? InstructType::ASR : InstructType::LSR;
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
        OperandAddImm(immr);
    }
    else if (immr == 0 && (imms == 7 || imms == 15 || (Signed && sf && imms == 31)) && (Signed || !sf))
    {
        static const InstructType EXTEND[2][3] = {
            {InstructType::UXTB, InstructType::UXTH, InstructType::INVALID},
            {InstructType::SXTB, InstructType::SXTH, InstructType::SXTW},
        };
        m_Type = EXTEND[Signed][(imms + 1) >> 4];
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPR32Register(Rn());
    }
    else if (!Signed && imms + 1 == immr)
    {
        m_Type = InstructType::LSL;
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
        OperandAddImm(datasize - 1 - imms);
    }
    else if (immr > imms)
    {
        m_Type = Signed ? InstructType::SBFIZ : InstructType::UBFIZ;
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
        OperandAddImm(datasize - immr);
        OperandAddImm(imms + 1);
    }
    else
    {
        m_Type = Signed ? InstructType::SBFX : InstructType::UBFX;
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
        OperandAddImm(immr);
        OperandAddImm(imms - immr + 1);
    }
}

void Arm64Instruction::DecodeExtract(void)
{
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t op21 = Bits<29, 2>();
    const uint32_t N = Bits<22, 1>();
    const uint32_t o0 = Bits<21, 1>();
    const uint32_t imms = Bits<10, 6>();
    if (op21 != 0 || o0 != 0 || N != (uint32_t)sf || (!sf && imms >= 32))
    {
        return;
    }
    if (Rn() == Rm())
    {
        m_Type = InstructType::ROR;
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
    }
    else
    {
        m_Type = InstructType::EXTR;
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
        OperandAddGPRegister(Rm(), sf);
    }
    OperandAddImm(imms);
}

void Arm64Instruction::DecodeLoadStoreRegister(void)
{
    struct Names
    {
        InstructType Scaled;
        InstructType Unscaled;
        InstructType Unprivileged;
    };
    static const Names INTEGER[4][4] = {
        {
            {InstructType::STRB, InstructType::STURB, InstructType::STTRB},
            {InstructType::LDRB, InstructType::LDURB, InstructType::LDTRB},
            {InstructType::LDRSB, InstructType::LDURSB, InstructType::LDTRSB},
            {InstructType::LDRSB, InstructType::LDURSB, InstructType::LDTRSB},
        },
        {
            {InstructType::STRH, InstructType::STURH, InstructType::STTRH},
            {InstructType::LDRH, InstructType::LDURH, InstructType::LDTRH},
            {InstructType::LDRSH, InstructType::LDURSH, InstructType::LDTRSH},
            {InstructType::LDRSH, InstructType::LDURSH, InstructType::LDTRSH},
        },
        {
            {InstructType::STR, InstructType::STUR, InstructType::STTR},
            {InstructType::LDR, InstructType::LDUR, InstructType::LDTR},
            {InstructType::LDRSW, InstructType::LDURSW, InstructType::LDTRSW},
            {InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        },
        {
            {InstructType::STR, InstructType::STUR, InstructType::STTR},
            {InstructType::LDR, InstructType::LDUR, InstructType::LDTR},
            {InstructType::PRFM, InstructType::PRFUM, InstructType::INVALID},
            {InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        },
    };
    static const Names SIMD_FP[2] = {
        {InstructType::STR, InstructType::STUR, InstructType::INVALID},
        {InstructType::LDR, InstructType::LDUR, InstructType::INVALID},
    };
    const uint32_t size = Bits<30, 2>();
    const bool SimdFp = Bits<26, 1>() != 0;
    const uint32_t opc = Bits<22, 2>();
    const bool UnsignedOffset = Bits<24, 1>() != 0;
    const bool RegisterOffset = !UnsignedOffset && Bits<21, 1>() != 0;
    const uint32_t UNSCALED = 0b00;
    const uint32_t POST_INDEX = 0b01;
    const uint32_t UNPRIVILEGED = 0b10;
    const uint32_t PRE_INDEX = 0b11;
    const uint32_t form = Bits<10, 2>();
    if (RegisterOffset && (form != 0b10 || Bits<14, 1>() == 0))
    {
        return;
    }
    if (SimdFp && size != 0 && opc >= 2)
    {
        return;
    }
    const Names & Name = SimdFp ? SIMD_FP[opc & 1] : INTEGER[size][opc];
    InstructType Type = Name.Scaled;
    if (!UnsignedOffset && !RegisterOffset && form == UNSCALED)
    {
        Type = Name.Unscaled;
    }
    else if (!UnsignedOffset && !RegisterOffset && form == UNPRIVILEGED)
    {
        Type = Name.Unprivileged;
    }
    else if (!UnsignedOffset && !RegisterOffset && Type == InstructType::PRFM)
    {
        Type = InstructType::INVALID;
    }
    if (Type == InstructType::INVALID)
    {
        return;
    }

    const uint32_t scale = SimdFp && opc >= 2 ? 4 : size;
    m_Type = Type;
    if (Type == InstructType::PRFM || Type == InstructType::PRFUM)
    {
        OperandAddPrefetchOperation(Rt());
    }
    else if (SimdFp)
    {
        OperandAddFPRegister(Rt(), scale);
    }
    else
    {
        OperandAddGPRegister(Rt(), opc == 0b10 || (opc < 0b10 && size == 3));
    }

    const int32_t imm9 = (int32_t)(Bits<12, 9>() << 23) >> 23;
    if (UnsignedOffset)
    {
        OperandAddMem64SPRegister(Rn(), Bits<10, 12>() << scale);
    }
    else if (RegisterOffset)
    {
        const uint32_t option = Bits<13, 3>();
        const bool S = Bits<12, 1>() != 0;
        const bool IndexIs64Bit = (option & 1) != 0;
        const bool SignExtend = (option & 0b100) != 0;
        if (!IndexIs64Bit)
        {
            OperandAddMem64Index32(Rn(), Rm(), SignExtend, S, 'w', scale);
        }
        else if (!SignExtend && !S)
        {
            OperandAddMem64Index64(Rn(), Rm(), false, false, 'x', 0);
        }
        else
        {
            OperandAddMem64Index64(Rn(), Rm(), SignExtend, S, 'x', scale);
        }
    }
    else if (form == POST_INDEX)
    {
        OperandAddMem64Register(Rn());
        OperandAddImm(imm9);
        m_WriteBack = true;
    }
    else if (form == PRE_INDEX)
    {
        OperandAddMem64Register(Rn(), imm9, true);
        m_WriteBack = true;
    }
    else
    {
        OperandAddMem64Register(Rn(), imm9);
    }
}

void Arm64Instruction::DecodeLoadStoreExclusive(void)
{
    static const InstructType EXCLUSIVE[4][2][2] = {
        {{InstructType::STXRB, InstructType::STLXRB}, {InstructType::LDXRB, InstructType::LDAXRB}},
        {{InstructType::STXRH, InstructType::STLXRH}, {InstructType::LDXRH, InstructType::LDAXRH}},
        {{InstructType::STXR, InstructType::STLXR}, {InstructType::LDXR, InstructType::LDAXR}},
        {{InstructType::STXR, InstructType::STLXR}, {InstructType::LDXR, InstructType::LDAXR}},
    };
    static const InstructType ORDERED[4][2] = {
        {InstructType::STLRB, InstructType::LDARB},
        {InstructType::STLRH, InstructType::LDARH},
        {InstructType::STLR, InstructType::LDAR},
        {InstructType::STLR, InstructType::LDAR},
    };
    const uint32_t size = Bits<30, 2>();
    const uint32_t o2 = Bits<23, 1>();
    const uint32_t L = Bits<22, 1>();
    const uint32_t o1 = Bits<21, 1>();
    const uint32_t o0 = Bits<15, 1>();
    const bool Is64Bit = size == 3;
    if (o2 != 0)
    {
        if (o1 != 0 || o0 == 0)
        {
            return;
        }
        m_Type = ORDERED[size][L];
        OperandAddGPRegister(Rt(), Is64Bit);
    }
    else if (o1 != 0)
    {
        if (size < 2)
        {
            return;
        }
        if (L != 0)
        {
            m_Type = o0 != 0 ? InstructType::LDAXP : InstructType::LDXP;
        }
        else
        {
            m_Type = o0 != 0 ? InstructType::STLXP : InstructType::STXP;
            OperandAddGPR32Register(Rs());
        }
        OperandAddGPRegister(Rt(), Is64Bit);
        OperandAddGPRegister(Rt2(), Is64Bit);
    }
    else
    {
        m_Type = EXCLUSIVE[size][L][o0];
        if (L == 0)
        {
            OperandAddGPR32Register(Rs());
        }
        OperandAddGPRegister(Rt(), Is64Bit);
    }
    OperandAddMem64Register(Rn());
}

void Arm64Instruction::DecodeLoadStorePair(void)
{
    const uint32_t opc = Bits<30, 2>();
    const bool V = Bits<26, 1>() != 0;
    const uint32_t NO_ALLOCATE = 0b00;
    const uint32_t POST_INDEX = 0b01;
    const uint32_t PRE_INDEX = 0b11;
    const uint32_t form = Bits<23, 2>();
    const uint32_t L = Bits<22, 1>();
    const uint32_t Scale = V ? 2 + opc : 2 + (opc >> 1);
    const int32_t Offset = ((int32_t)(Bits<15, 7>() << 25) >> 25) * (1 << Scale);
    if (opc == 3 || (!V && opc == 1 && (L == 0 || form == NO_ALLOCATE)))
    {
        return;
    }
    if (form == NO_ALLOCATE)
    {
        m_Type = L != 0 ? InstructType::LDNP : InstructType::STNP;
    }
    else
    {
        m_Type = L == 0 ? InstructType::STP : opc == 1 && !V ? InstructType::LDPSW
                                                             : InstructType::LDP;
    }
    if (V)
    {
        OperandAddFPRegister(Rt(), Scale);
        OperandAddFPRegister(Rt2(), Scale);
    }
    else
    {
        OperandAddGPRegister(Rt(), opc != 0);
        OperandAddGPRegister(Rt2(), opc != 0);
    }
    if (form == POST_INDEX)
    {
        OperandAddMem64Register(Rn());
        OperandAddImm(Offset);
        m_WriteBack = true;
    }
    else if (form == PRE_INDEX)
    {
        OperandAddMem64Register(Rn(), Offset, true);
        m_WriteBack = true;
    }
    else
    {
        OperandAddMem64Register(Rn(), Offset);
    }
}

void Arm64Instruction::DecodeAdvSimdLoadStoreMultiple(void)
{
    static const uint8_t REGISTERS[16] = {4, 0, 4, 0, 3, 0, 3, 1, 2, 0, 2, 0, 0, 0, 0, 0};
    const uint32_t Q = Bits<30, 1>();
    const uint32_t opcode = Bits<12, 4>();
    const uint32_t size = Bits<10, 2>();
    const bool PostIndex = Bits<23, 1>() != 0;
    const uint32_t Registers = REGISTERS[opcode];
    const uint32_t Elements = (opcode & 3) == 0 ? Registers : 1;
    if (Bits<21, 1>() != 0 || (!PostIndex && Rm() != 0) || Registers == 0 || (Elements > 1 && size == 3 && Q == 0))
    {
        return;
    }
    m_Type = STRUCTURE[Bits<22, 1>()][Elements];
    const Operand::Vas Vas = size == 3 && Q == 0 ? Operand::Vas::D1 : VectorArrangement(size, Q);
    for (uint32_t i = 0; i < Registers; i++)
    {
        OperandAddVectorRegister((Rt() + i) % 32, Vas);
    }
    OperandAddMem64SPRegister(Rn());
    if (PostIndex)
    {
        OperandAddStructurePostIndex(Registers << (3 + Q));
    }
}

void Arm64Instruction::DecodeAdvSimdLoadStoreSingle(void)
{
    static const InstructType REPLICATE[5] = {InstructType::INVALID, InstructType::LD1R, InstructType::LD2R, InstructType::LD3R, InstructType::LD4R};
    const uint32_t Q = Bits<30, 1>();
    const uint32_t L = Bits<22, 1>();
    const uint32_t opcode = Bits<13, 3>();
    const uint32_t S = Bits<12, 1>();
    const uint32_t size = Bits<10, 2>();
    const bool PostIndex = Bits<23, 1>() != 0;
    const uint32_t Elements = (((opcode & 1) << 1) | Bits<21, 1>()) + 1;
    uint32_t Scale = opcode >> 1;
    if (!PostIndex && Rm() != 0)
    {
        return;
    }
    if (Scale == 3)
    {
        if (L == 0 || S != 0)
        {
            return;
        }
        m_Type = REPLICATE[Elements];
        const Operand::Vas Vas = size == 3 && Q == 0 ? Operand::Vas::D1 : VectorArrangement(size, Q);
        for (uint32_t i = 0; i < Elements; i++)
        {
            OperandAddVectorRegister((Rt() + i) % 32, Vas);
        }
        OperandAddMem64SPRegister(Rn());
        if (PostIndex)
        {
            OperandAddStructurePostIndex(Elements << size);
        }
        return;
    }
    uint32_t Index = 0;
    if (Scale == 0)
    {
        Index = (Q << 3) | (S << 2) | size;
    }
    else if (Scale == 1 && (size & 1) == 0)
    {
        Index = (Q << 2) | (S << 1) | (size >> 1);
    }
    else if (Scale == 2 && size == 0)
    {
        Index = (Q << 1) | S;
    }
    else if (Scale == 2 && size == 1 && S == 0)
    {
        Scale = 3;
        Index = Q;
    }
    else
    {
        return;
    }
    m_Type = STRUCTURE[L][Elements];
    for (uint32_t i = 0; i + 1 < Elements; i++)
    {
        OperandAddVectorRegisterVess((Rt() + i) % 32, VectorElement(Scale), -1);
    }
    OperandAddVectorRegisterVess((Rt() + Elements - 1) % 32, VectorElement(Scale), Index);
    OperandAddMem64SPRegister(Rn());
    if (PostIndex)
    {
        OperandAddStructurePostIndex(Elements << Scale);
    }
}

void Arm64Instruction::OperandAddStructurePostIndex(uint32_t Bytes)
{
    if (Rm() == 31)
    {
        OperandAddImm(Bytes);
    }
    else
    {
        OperandAddGPR64Register(Rm());
    }
    m_WriteBack = true;
}

void Arm64Instruction::DecodeLoadRegisterLiteral(void)
{
    const uint32_t opc = Bits<30, 2>();
    const int64_t imm19 = (int32_t)(Bits<5, 19>() << 13) >> 13;
    if (Bits<26, 1>() != 0)
    {
        if (opc == 0b11)
        {
            return;
        }
        m_Type = InstructType::LDR;
        OperandAddFPRegister(Rt(), opc == 0b10 ? 4 : 2 + opc);
    }
    else if (opc == 0b11)
    {
        m_Type = InstructType::PRFM;
        OperandAddPrefetchOperation(Rt());
    }
    else
    {
        m_Type = opc == 0b10 ? InstructType::LDRSW : InstructType::LDR;
        OperandAddGPRegister(Rt(), opc != 0b00);
    }
    OperandAddImm(imm19 * 4 + m_Address);
}

void Arm64Instruction::DecodeLogicalShiftedRegister(void)
{
    static const InstructType LOGICAL[4][2] = {
        {InstructType::AND, InstructType::BIC},
        {InstructType::ORR, InstructType::ORN},
        {InstructType::EOR, InstructType::EON},
        {InstructType::AND, InstructType::BIC},
    };
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t opc = Bits<29, 2>();
    const uint32_t N = Bits<21, 1>();
    const uint32_t imm6 = Bits<10, 6>();
    const Operand::Shift Shift = DecodeShift(Bits<22, 2>());
    if (!sf && imm6 >= 32)
    {
        return;
    }
    m_Type = LOGICAL[opc][N];
    if (opc == 1 && N == 0 && Rn() == 31 && imm6 == 0 && Shift == Operand::Shift::LSL)
    {
        m_Type = InstructType::MOV;
        OperandAddGPRegister(Rd(), sf);
    }
    else if (opc == 1 && N == 1 && Rn() == 31)
    {
        m_Type = InstructType::MVN;
        OperandAddGPRegister(Rd(), sf);
    }
    else if (opc == 3 && N == 0 && Rd() == 31)
    {
        m_Type = InstructType::TST;
        OperandAddGPRegister(Rn(), sf);
    }
    else
    {
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
    }
    OperandAddGPRegisterShift(Rm(), sf, Shift, imm6);
    m_UpdateFlags = opc == 3;
}

void Arm64Instruction::DecodeAddSubtractShiftedRegister(void)
{
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t op = Bits<30, 1>();
    const uint32_t S = Bits<29, 1>();
    const uint32_t shift = Bits<22, 2>();
    const uint32_t imm6 = Bits<10, 6>();
    if (shift == 3 || (!sf && imm6 >= 32))
    {
        return;
    }
    if (S != 0 && Rd() == 31)
    {
        m_Type = op != 0 ? InstructType::CMP : InstructType::CMN;
        OperandAddGPRegister(Rn(), sf);
    }
    else if (op != 0 && Rn() == 31)
    {
        m_Type = InstructType::NEG;
        OperandAddGPRegister(Rd(), sf);
    }
    else
    {
        m_Type = op != 0 ? InstructType::SUB : InstructType::ADD;
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
    }
    OperandAddGPRegisterShift(Rm(), sf, DecodeShift(shift), imm6);
    m_UpdateFlags = S != 0;
}

void Arm64Instruction::DecodeAddSubtractExtendedRegister(void)
{
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t op = Bits<30, 1>();
    const uint32_t S = Bits<29, 1>();
    const uint32_t option = Bits<13, 3>();
    const uint32_t imm3 = Bits<10, 3>();
    if (Bits<22, 2>() != 0 || imm3 > 4)
    {
        return;
    }
    if (S != 0 && Rd() == 31)
    {
        m_Type = op != 0 ? InstructType::CMP : InstructType::CMN;
    }
    else
    {
        m_Type = op != 0 ? InstructType::SUB : InstructType::ADD;
        if (S != 0)
        {
            OperandAddGPRegister(Rd(), sf);
        }
        else
        {
            OperandAddGPOrSPRegister(Rd(), sf);
        }
    }
    OperandAddGPOrSPRegister(Rn(), sf);
    const bool RmIs64Bit = sf && (option & 3) == 3;
    if (((S == 0 && Rd() == 31) || Rn() == 31) && option == (sf ? 3u : 2u))
    {
        OperandAddGPRegisterShift(Rm(), RmIs64Bit, Operand::Shift::LSL, imm3);
    }
    else if (RmIs64Bit)
    {
        OperandAddGPR64Register(Rm(), DecodeRegExtend(option), imm3);
    }
    else
    {
        OperandAddGPR32Register(Rm(), DecodeRegExtend(option), imm3);
    }
    m_UpdateFlags = S != 0;
}

void Arm64Instruction::DecodeUnconditionalBranchImmediate(void)
{
    const int64_t imm26 = (int32_t)(Bits<0, 26>() << 6) >> 6;
    m_Type = Bits<31, 1>() != 0 ? InstructType::BL : InstructType::B;
    OperandAddImm((imm26 * 4) + m_Address);
}

void Arm64Instruction::DecodeCompareAndBranch(void)
{
    const int64_t imm19 = (int32_t)(Bits<5, 19>() << 13) >> 13;
    m_Type = Bits<24, 1>() != 0 ? InstructType::CBNZ : InstructType::CBZ;
    OperandAddGPRegister(Rt(), Bits<31, 1>() != 0);
    OperandAddImm((imm19 * 4) + m_Address);
}

void Arm64Instruction::DecodeTestAndBranch(void)
{
    const int64_t imm14 = (int32_t)(Bits<5, 14>() << 18) >> 18;
    m_Type = Bits<24, 1>() != 0 ? InstructType::TBNZ : InstructType::TBZ;
    OperandAddGPRegister(Rt(), Bits<31, 1>() != 0);
    OperandAddImm((Bits<31, 1>() << 5) | Bits<19, 5>());
    OperandAddImm((imm14 * 4) + m_Address);
}

void Arm64Instruction::DecodeConditionalBranch(void)
{
    if (Bits<24, 1>() != 0 || Bits<4, 1>() != 0)
    {
        return;
    }
    const int64_t imm19 = (int32_t)(Bits<5, 19>() << 13) >> 13;
    m_Type = InstructType::B;
    m_ConditionCode = (Operand::ConditionCode)(Bits<0, 4>() + 1);
    OperandAddImm((imm19 * 4) + m_Address);
}

void Arm64Instruction::DecodeExceptionGeneration(void)
{
    static const InstructType EXCEPTION[8][4] = {
        {InstructType::INVALID, InstructType::SVC, InstructType::HVC, InstructType::SMC},
        {InstructType::BRK, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        {InstructType::HLT, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::DCPS1, InstructType::DCPS2, InstructType::DCPS3},
        {InstructType::INVALID, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
    };
    const uint32_t opc = Bits<21, 3>();
    const uint32_t imm16 = Bits<5, 16>();
    if (Bits<2, 3>() != 0)
    {
        return;
    }
    m_Type = EXCEPTION[opc][Bits<0, 2>()];
    if (m_Type != InstructType::INVALID && (opc != 5 || imm16 != 0))
    {
        OperandAddImm(imm16, Operand::ImmDisplay::Hex);
    }
}

void Arm64Instruction::DecodeSystem(void)
{
    struct SystemAlias
    {
        uint16_t Encoding;
        InstructType Type;
        Operand::SysReg Register;
        bool HasRt;
    };
    // Keyed by op1:CRn:CRm:op2, as the IC values in Operand::SysReg leave out op0.
    static const SystemAlias SYSTEM_ALIASES[] = {
        {0x0388, InstructType::IC, Operand::SysReg::IC_IALLUIS, false},
        {0x1ba1, InstructType::DC, Operand::SysReg::DC_ZVA, true},
        {0x03a8, InstructType::IC, Operand::SysReg::IC_IALLU, false},
        {0x1ba9, InstructType::IC, Operand::SysReg::IC_IVAU, true},
        {0x03b1, InstructType::DC, Operand::SysReg::DC_IVAC, true},
        {0x03b2, InstructType::DC, Operand::SysReg::DC_ISW, true},
        {0x03c0, InstructType::AT, Operand::SysReg::AT_S1E1R, true},
        {0x03c1, InstructType::AT, Operand::SysReg::AT_S1E1W, true},
        {0x03c2, InstructType::AT, Operand::SysReg::AT_S1E0R, true},
        {0x03c3, InstructType::AT, Operand::SysReg::AT_S1E0W, true},
        {0x23c0, InstructType::AT, Operand::SysReg::AT_S1E2R, true},
        {0x23c1, InstructType::AT, Operand::SysReg::AT_S1E2W, true},
        {0x23c4, InstructType::AT, Operand::SysReg::AT_S12E1R, true},
        {0x23c5, InstructType::AT, Operand::SysReg::AT_S12E1W, true},
        {0x23c6, InstructType::AT, Operand::SysReg::AT_S12E0R, true},
        {0x23c7, InstructType::AT, Operand::SysReg::AT_S12E0W, true},
        {0x33c0, InstructType::AT, Operand::SysReg::AT_S1E3R, true},
        {0x33c1, InstructType::AT, Operand::SysReg::AT_S1E3W, true},
        {0x1bd1, InstructType::DC, Operand::SysReg::DC_CVAC, true},
        {0x03d2, InstructType::DC, Operand::SysReg::DC_CSW, true},
        {0x1bd9, InstructType::DC, Operand::SysReg::DC_CVAU, true},
        {0x1bf1, InstructType::DC, Operand::SysReg::DC_CIVAC, true},
        {0x03f2, InstructType::DC, Operand::SysReg::DC_CISW, true},
        {0x2401, InstructType::TLBI, Operand::SysReg::TLBI_IPAS2E1IS, true},
        {0x2405, InstructType::TLBI, Operand::SysReg::TLBI_IPAS2LE1IS, true},
        {0x0418, InstructType::TLBI, Operand::SysReg::TLBI_VMALLE1IS, false},
        {0x0419, InstructType::TLBI, Operand::SysReg::TLBI_VAE1IS, true},
        {0x041a, InstructType::TLBI, Operand::SysReg::TLBI_ASIDE1IS, true},
        {0x041b, InstructType::TLBI, Operand::SysReg::TLBI_VAAE1IS, true},
        {0x041d, InstructType::TLBI, Operand::SysReg::TLBI_VALE1IS, true},
        {0x041f, InstructType::TLBI, Operand::SysReg::TLBI_VAALE1IS, true},
        {0x2418, InstructType::TLBI, Operand::SysReg::TLBI_ALLE2IS, false},
        {0x2419, InstructType::TLBI, Operand::SysReg::TLBI_VAE2IS, true},
        {0x241c, InstructType::TLBI, Operand::SysReg::TLBI_ALLE1IS, false},
        {0x241d, InstructType::TLBI, Operand::SysReg::TLBI_VALE2IS, true},
        {0x241e, InstructType::TLBI, Operand::SysReg::TLBI_VMALLS12E1IS, false},
        {0x3418, InstructType::TLBI, Operand::SysReg::TLBI_ALLE3IS, false},
        {0x3419, InstructType::TLBI, Operand::SysReg::TLBI_VAE3IS, true},
        {0x341d, InstructType::TLBI, Operand::SysReg::TLBI_VALE3IS, true},
        {0x2421, InstructType::TLBI, Operand::SysReg::TLBI_IPAS2E1, true},
        {0x2425, InstructType::TLBI, Operand::SysReg::TLBI_IPAS2LE1, true},
        {0x0438, InstructType::TLBI, Operand::SysReg::TLBI_VMALLE1, false},
        {0x0439, InstructType::TLBI, Operand::SysReg::TLBI_VAE1, true},
        {0x043a, InstructType::TLBI, Operand::SysReg::TLBI_ASIDE1, true},
        {0x043b, InstructType::TLBI, Operand::SysReg::TLBI_VAAE1, true},
        {0x043d, InstructType::TLBI, Operand::SysReg::TLBI_VALE1, true},
        {0x043f, InstructType::TLBI, Operand::SysReg::TLBI_VAALE1, true},
        {0x2438, InstructType::TLBI, Operand::SysReg::TLBI_ALLE2, false},
        {0x2439, InstructType::TLBI, Operand::SysReg::TLBI_VAE2, true},
        {0x243c, InstructType::TLBI, Operand::SysReg::TLBI_ALLE1, false},
        {0x243d, InstructType::TLBI, Operand::SysReg::TLBI_VALE2, true},
        {0x243e, InstructType::TLBI, Operand::SysReg::TLBI_VMALLS12E1, false},
        {0x3438, InstructType::TLBI, Operand::SysReg::TLBI_ALLE3, false},
        {0x3439, InstructType::TLBI, Operand::SysReg::TLBI_VAE3, true},
        {0x343d, InstructType::TLBI, Operand::SysReg::TLBI_VALE3, true},
    };
    static const InstructType HINTS[6] = {InstructType::NOP, InstructType::YIELD, InstructType::WFE, InstructType::WFI, InstructType::SEV, InstructType::SEVL};
    const uint32_t op0 = Bits<19, 2>();
    const uint32_t op1 = Bits<16, 3>();
    const uint32_t CRn = Bits<12, 4>();
    const uint32_t CRm = Bits<8, 4>();
    const uint32_t op2 = Bits<5, 3>();
    if (Bits<21, 1>() != 0)
    {
        if (op0 != 1)
        {
            m_Type = InstructType::MRS;
            OperandAddGPR64Register(Rt());
            OperandAddMSRSystemRegister((Operand::SysReg)Bits<5, 16>());
        }
        else
        {
            m_Type = InstructType::SYSL;
            OperandAddGPR64Register(Rt());
            OperandAddImm(op1);
            OperandAddCImm(CRn);
            OperandAddCImm(CRm);
            OperandAddImm(op2);
        }
    }
    else if (op0 == 0 && op1 == 3 && CRn == 3 && Rt() == 31 && (op2 == 2 || op2 == 4 || op2 == 5 || op2 == 6))
    {
        if (op2 == 4 || op2 == 5)
        {
            m_Type = op2 == 4 ? InstructType::DSB : InstructType::DMB;
            if (ARM64ValidDBarrier((Operand::DBarrier)CRm))
            {
                OperandAddDBarrier((Operand::DBarrier)CRm);
            }
            else
            {
                OperandAddImm(CRm);
            }
        }
        else
        {
            m_Type = op2 == 2 ? InstructType::CLREX : InstructType::ISB;
            if (CRm != 15)
            {
                OperandAddImm(CRm);
            }
        }
    }
    else if (op0 == 0 && op1 == 3 && CRn == 2 && Rt() == 31)
    {
        const uint32_t imm7 = Bits<5, 7>();
        if (imm7 < 6)
        {
            m_Type = HINTS[imm7];
        }
        else
        {
            m_Type = InstructType::HINT;
            OperandAddImm(imm7, Operand::ImmDisplay::Hex);
        }
    }
    else if (op0 == 0 && CRn == 4 && Rt() == 31)
    {
        const Operand::PState PState = (Operand::PState)((op1 << 3) | op2);
        if (!ARM64ValidPState(PState))
        {
            return;
        }
        m_Type = InstructType::MSR;
        m_UpdateFlags = true;
        OperandAddPState(PState);
        OperandAddImm(CRm);
    }
    else if (op0 != 1)
    {
        m_Type = InstructType::MSR;
        OperandAddMSRSystemRegister((Operand::SysReg)Bits<5, 16>());
        OperandAddGPR64Register(Rt());
    }
    else
    {
        for (const SystemAlias & Alias : SYSTEM_ALIASES)
        {
            if (Alias.Encoding == Bits<5, 14>())
            {
                m_Type = Alias.Type;
                OperandAddMSRSystemRegister(Alias.Register);
                if (Alias.HasRt)
                {
                    OperandAddGPR64Register(Rt());
                }
                return;
            }
        }
        m_Type = InstructType::SYS;
        OperandAddImm(op1);
        OperandAddCImm(CRn);
        OperandAddCImm(CRm);
        OperandAddImm(op2);
        if (Rt() != 31)
        {
            OperandAddGPR64Register(Rt());
        }
    }
}

void Arm64Instruction::DecodeUnconditionalBranchRegister(void)
{
    static const InstructType BRANCH_REGISTER[6] = {InstructType::BR, InstructType::BLR, InstructType::RET, InstructType::INVALID, InstructType::ERET, InstructType::DRPS};
    const uint32_t opc = Bits<21, 4>();
    if (opc > 5 || Bits<16, 5>() != 31 || Bits<10, 6>() != 0 || Bits<0, 5>() != 0 || (opc >= 4 && Rn() != 31))
    {
        return;
    }
    m_Type = BRANCH_REGISTER[opc];
    if (opc < 2 || (opc == 2 && Rn() != 30))
    {
        OperandAddGPR64Register(Rn());
    }
}

void Arm64Instruction::DecodeAddSubtractWithCarry(void)
{
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t op = Bits<30, 1>();
    const uint32_t S = Bits<29, 1>();
    if (Bits<10, 6>() != 0)
    {
        return;
    }
    if (op == 1 && Rn() == 31)
    {
        m_Type = S != 0 ? InstructType::NGCS : InstructType::NGC;
        OperandAddGPRegister(Rd(), sf);
    }
    else
    {
        m_Type = op != 0 ? InstructType::SBC : InstructType::ADC;
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
    }
    OperandAddGPRegister(Rm(), sf);
    m_UpdateFlags = S != 0;
}

void Arm64Instruction::DecodeConditionalCompare(void)
{
    const bool sf = Bits<31, 1>() != 0;
    if (Bits<29, 1>() == 0 || Bits<10, 1>() != 0 || Bits<4, 1>() != 0)
    {
        return;
    }
    m_Type = Bits<30, 1>() != 0 ? InstructType::CCMP : InstructType::CCMN;
    OperandAddGPRegister(Rn(), sf);
    if (Bits<11, 1>() != 0)
    {
        OperandAddImm(Bits<16, 5>());
    }
    else
    {
        OperandAddGPRegister(Rm(), sf);
    }
    OperandAddImm(Bits<0, 4>());
    m_ConditionCode = (Operand::ConditionCode)(Bits<12, 4>() + 1);
    m_UpdateFlags = true;
}

void Arm64Instruction::DecodeConditionalSelect(void)
{
    static const InstructType SELECT[4] = {InstructType::CSEL, InstructType::CSINC, InstructType::CSINV, InstructType::CSNEG};
    static const InstructType ALIAS[4][2] = {
        {InstructType::INVALID, InstructType::INVALID},
        {InstructType::CINC, InstructType::CSET},
        {InstructType::CINV, InstructType::CSETM},
        {InstructType::CNEG, InstructType::CNEG},
    };
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t op = (Bits<30, 1>() << 1) | Bits<10, 1>();
    const uint32_t cond = Bits<12, 4>();
    if (Bits<29, 1>() != 0 || Bits<11, 1>() != 0)
    {
        return;
    }
    const bool AlwaysTrue = (cond >> 1) == 0b111;
    if (op != 0 && Rn() == Rm() && !AlwaysTrue)
    {
        m_Type = ALIAS[op][Rn() == 31];
        OperandAddGPRegister(Rd(), sf);
        if (m_Type != InstructType::CSET && m_Type != InstructType::CSETM)
        {
            OperandAddGPRegister(Rm(), sf);
        }
        m_ConditionCode = (Operand::ConditionCode)((cond ^ 1) + 1);
        return;
    }
    m_Type = SELECT[op];
    OperandAddGPRegister(Rd(), sf);
    OperandAddGPRegister(Rn(), sf);
    OperandAddGPRegister(Rm(), sf);
    m_ConditionCode = (Operand::ConditionCode)(cond + 1);
}

void Arm64Instruction::DecodeDataProcessing1Source(void)
{
    static const InstructType ONE_SOURCE[6][2] = {
        {InstructType::RBIT, InstructType::RBIT},
        {InstructType::REV16, InstructType::REV16},
        {InstructType::REV, InstructType::REV32},
        {InstructType::INVALID, InstructType::REV},
        {InstructType::CLZ, InstructType::CLZ},
        {InstructType::CLS, InstructType::CLS},
    };
    const uint32_t sf = Bits<31, 1>();
    const uint32_t opcode = Bits<10, 6>();
    if (Bits<29, 1>() != 0 || Bits<16, 5>() != 0 || opcode > 0b000101 || ONE_SOURCE[opcode][sf] == InstructType::INVALID)
    {
        return;
    }
    m_Type = ONE_SOURCE[opcode][sf];
    OperandAddGPRegister(Rd(), sf != 0);
    OperandAddGPRegister(Rn(), sf != 0);
}

void Arm64Instruction::DecodeDataProcessing2Source(void)
{
    static const InstructType TWO_SOURCE[24] = {
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::UDIV,
        InstructType::SDIV,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::LSL,
        InstructType::LSR,
        InstructType::ASR,
        InstructType::ROR,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::CRC32B,
        InstructType::CRC32H,
        InstructType::CRC32W,
        InstructType::CRC32X,
        InstructType::CRC32CB,
        InstructType::CRC32CH,
        InstructType::CRC32CW,
        InstructType::CRC32CX,
    };
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t opcode = Bits<10, 6>();
    if (Bits<29, 1>() != 0 || opcode >= 24 || TWO_SOURCE[opcode] == InstructType::INVALID)
    {
        return;
    }
    if (opcode >= 0b010000)
    {
        const bool Data64 = (opcode & 0b11) == 0b11;
        if (Data64 != sf)
        {
            return;
        }
        m_Type = TWO_SOURCE[opcode];
        OperandAddGPR32Register(Rd());
        OperandAddGPR32Register(Rn());
        OperandAddGPRegister(Rm(), sf);
        return;
    }
    m_Type = TWO_SOURCE[opcode];
    OperandAddGPRegister(Rd(), sf);
    OperandAddGPRegister(Rn(), sf);
    OperandAddGPRegister(Rm(), sf);
}

void Arm64Instruction::DecodeDataProcessing3Source(void)
{
    const bool sf = Bits<31, 1>() != 0;
    const uint32_t op31 = Bits<21, 3>();
    const uint32_t o0 = Bits<15, 1>();
    const uint32_t Ra = Bits<10, 5>();
    if (Bits<29, 2>() != 0)
    {
        return;
    }
    if (op31 == 0b000)
    {
        static const InstructType MULTIPLY[2][2] = {
            {InstructType::MADD, InstructType::MUL},
            {InstructType::MSUB, InstructType::MNEG},
        };
        m_Type = MULTIPLY[o0][Ra == 31];
        OperandAddGPRegister(Rd(), sf);
        OperandAddGPRegister(Rn(), sf);
        OperandAddGPRegister(Rm(), sf);
        if (Ra != 31)
        {
            OperandAddGPRegister(Ra, sf);
        }
    }
    else if (sf && (op31 == 0b001 || op31 == 0b101))
    {
        static const InstructType LONG[2][2][2] = {
            {{InstructType::SMADDL, InstructType::SMULL}, {InstructType::SMSUBL, InstructType::SMNEGL}},
            {{InstructType::UMADDL, InstructType::UMULL}, {InstructType::UMSUBL, InstructType::UMNEGL}},
        };
        m_Type = LONG[op31 == 0b101][o0][Ra == 31];
        OperandAddGPR64Register(Rd());
        OperandAddGPR32Register(Rn());
        OperandAddGPR32Register(Rm());
        if (Ra != 31)
        {
            OperandAddGPR64Register(Ra);
        }
    }
    else if (sf && (op31 == 0b010 || op31 == 0b110) && o0 == 0)
    {
        m_Type = op31 == 0b110 ? InstructType::UMULH : InstructType::SMULH;
        OperandAddGPR64Register(Rd());
        OperandAddGPR64Register(Rn());
        OperandAddGPR64Register(Rm());
    }
}

void Arm64Instruction::DecodeAdvSimdScalarThreeSame(void)
{
    const uint32_t U = Bits<29, 1>();
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<11, 5>();
    if (opcode >= 0b11000)
    {
        const bool Scalar = (opcode == 0b11010 && U == 1 && size >= 2) || (opcode == 0b11011 && U == 0) || opcode == 0b11100 || opcode == 0b11101 || (opcode == 0b11111 && U == 0);
        const InstructType Type = THREE_SAME_FLOAT[opcode - 0b11000][U][size >> 1];
        if (!Scalar || Type == InstructType::INVALID)
        {
            return;
        }
        const uint32_t sz = Bits<22, 1>();
        m_Type = Type;
        OperandAddFPRegister(Rd(), 2 + sz);
        OperandAddFPRegister(Rn(), 2 + sz);
        OperandAddFPRegister(Rm(), 2 + sz);
        return;
    }

    const uint32_t ANY_SIZE = 1u << 0b00001 | 1u << 0b00101 | 1u << 0b01001 | 1u << 0b01011;
    const uint32_t ONLY_64BIT = 1u << 0b00110 | 1u << 0b00111 | 1u << 0b01000 | 1u << 0b01010 | 1u << 0b10000 | 1u << 0b10001;
    const bool Valid = ((ANY_SIZE >> opcode) & 1) != 0 || (((ONLY_64BIT >> opcode) & 1) != 0 && size == 3) || (opcode == 0b10110 && (size == 1 || size == 2));
    if (!Valid)
    {
        return;
    }
    m_Type = THREE_SAME_INTEGER[opcode][U];
    OperandAddFPRegister(Rd(), size);
    OperandAddFPRegister(Rn(), size);
    OperandAddFPRegister(Rm(), size);
}

void Arm64Instruction::DecodeAdvSimdScalarThreeDifferent(void)
{
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<12, 4>();
    InstructType Type = InstructType::INVALID;
    if (Bits<29, 1>() == 0 && opcode == 0b1001)
    {
        Type = InstructType::SQDMLAL;
    }
    else if (Bits<29, 1>() == 0 && opcode == 0b1011)
    {
        Type = InstructType::SQDMLSL;
    }
    else if (Bits<29, 1>() == 0 && opcode == 0b1101)
    {
        Type = InstructType::SQDMULL;
    }
    if (Type == InstructType::INVALID || size == 0 || size == 3)
    {
        return;
    }
    m_Type = Type;
    OperandAddFPRegister(Rd(), size + 1);
    OperandAddFPRegister(Rn(), size);
    OperandAddFPRegister(Rm(), size);
}

void Arm64Instruction::DecodeAdvSimdScalarTwoRegisterMisc(void)
{
    const uint32_t U = Bits<29, 1>();
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<12, 5>();
    if (opcode >= 0b11010)
    {
        static const InstructType FLOAT[6][2][2] = {
            {{InstructType::FCVTNS, InstructType::FCVTPS}, {InstructType::FCVTNU, InstructType::FCVTPU}},
            {{InstructType::FCVTMS, InstructType::FCVTZS}, {InstructType::FCVTMU, InstructType::FCVTZU}},
            {{InstructType::FCVTAS, InstructType::INVALID}, {InstructType::FCVTAU, InstructType::INVALID}},
            {{InstructType::SCVTF, InstructType::FRECPE}, {InstructType::UCVTF, InstructType::FRSQRTE}},
            {{InstructType::INVALID, InstructType::INVALID}, {InstructType::INVALID, InstructType::INVALID}},
            {{InstructType::INVALID, InstructType::FRECPX}, {InstructType::INVALID, InstructType::INVALID}},
        };
        const InstructType Type = FLOAT[opcode - 0b11010][U][size >> 1];
        if (Type == InstructType::INVALID)
        {
            return;
        }
        const uint32_t sz = Bits<22, 1>();
        m_Type = Type;
        OperandAddFPRegister(Rd(), 2 + sz);
        OperandAddFPRegister(Rn(), 2 + sz);
    }
    else if (opcode >= 0b01100 && opcode <= 0b01110)
    {
        static const InstructType COMPARE_ZERO[3][2] = {
            {InstructType::FCMGT, InstructType::FCMGE},
            {InstructType::FCMEQ, InstructType::FCMLE},
            {InstructType::FCMLT, InstructType::INVALID},
        };
        const InstructType Type = COMPARE_ZERO[opcode - 0b01100][U];
        if (Type == InstructType::INVALID || size < 2)
        {
            return;
        }
        m_Type = Type;
        OperandAddFPRegister(Rd(), 2 + (size & 1));
        OperandAddFPRegister(Rn(), 2 + (size & 1));
        OperandAddFP(0.0, Operand::ImmDisplay::Decimal1);
    }
    else if (opcode == 0b10110)
    {
        if (U == 0 || size != 1)
        {
            return;
        }
        m_Type = InstructType::FCVTXN;
        OperandAddFPR32Register(Rd());
        OperandAddFPR64Register(Rn());
    }
    else if (opcode == 0b10010 || opcode == 0b10100)
    {
        static const InstructType NARROW[2][2] = {
            {InstructType::INVALID, InstructType::SQXTUN},
            {InstructType::SQXTN, InstructType::UQXTN},
        };
        const InstructType Type = NARROW[opcode == 0b10100][U];
        if (Type == InstructType::INVALID || size == 3)
        {
            return;
        }
        m_Type = Type;
        OperandAddFPRegister(Rd(), size);
        OperandAddFPRegister(Rn(), size + 1);
    }
    else if (opcode < 0b01100)
    {
        static const InstructType INTEGER[12][2] = {
            {InstructType::INVALID, InstructType::INVALID},
            {InstructType::INVALID, InstructType::INVALID},
            {InstructType::INVALID, InstructType::INVALID},
            {InstructType::SUQADD, InstructType::USQADD},
            {InstructType::INVALID, InstructType::INVALID},
            {InstructType::INVALID, InstructType::INVALID},
            {InstructType::INVALID, InstructType::INVALID},
            {InstructType::SQABS, InstructType::SQNEG},
            {InstructType::CMGT, InstructType::CMGE},
            {InstructType::CMEQ, InstructType::CMLE},
            {InstructType::CMLT, InstructType::INVALID},
            {InstructType::ABS, InstructType::NEG},
        };
        const InstructType Type = INTEGER[opcode][U];
        if (Type == InstructType::INVALID || (opcode >= 0b01000 && size != 3))
        {
            return;
        }
        m_Type = Type;
        OperandAddFPRegister(Rd(), size);
        OperandAddFPRegister(Rn(), size);
        if (opcode >= 0b01000 && opcode <= 0b01010)
        {
            OperandAddImm(0);
        }
    }
}

void Arm64Instruction::DecodeAdvSimdScalarPairwise(void)
{
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<12, 5>();
    if (Bits<29, 1>() == 0)
    {
        if (opcode != 0b11011 || size != 3)
        {
            return;
        }
        m_Type = InstructType::ADDP;
        OperandAddFPR64Register(Rd());
        OperandAddVectorRegister(Rn(), Operand::Vas::D2);
        return;
    }

    static const InstructType FLOAT[4][2] = {
        {InstructType::FMAXNMP, InstructType::FMINNMP},
        {InstructType::FADDP, InstructType::INVALID},
        {InstructType::INVALID, InstructType::INVALID},
        {InstructType::FMAXP, InstructType::FMINP},
    };
    if (opcode < 0b01100 || opcode > 0b01111 || FLOAT[opcode - 0b01100][size >> 1] == InstructType::INVALID)
    {
        return;
    }
    const uint32_t sz = Bits<22, 1>();
    m_Type = FLOAT[opcode - 0b01100][size >> 1];
    OperandAddFPRegister(Rd(), 2 + sz);
    OperandAddVectorRegister(Rn(), sz != 0 ? Operand::Vas::D2 : Operand::Vas::S2);
}

void Arm64Instruction::DecodeAdvSimdScalarCopy(void)
{
    const uint32_t imm5 = Bits<16, 5>();
    if (Bits<29, 1>() != 0 || Bits<11, 4>() != 0 || (imm5 & 0xF) == 0)
    {
        return;
    }
    const uint32_t size = (uint32_t)std::countr_zero(imm5);
    m_Type = InstructType::MOV;
    OperandAddFPRegister(Rd(), size);
    OperandAddVectorRegisterVess(Rn(), VectorElement(size), imm5 >> (size + 1));
}

void Arm64Instruction::DecodeAdvSimdScalarShiftByImmediate(void)
{
    const uint32_t U = Bits<29, 1>();
    const uint32_t opcode = Bits<11, 5>();
    const uint32_t size = (uint32_t)std::bit_width(Bits<19, 4>()) - 1;
    const uint32_t esize = 8u << size;
    const uint32_t immhb = Bits<16, 7>();
    const bool Narrow = opcode >= 0b10000 && opcode <= 0b10011;

    const bool HasScalarForm = opcode != 0b10100 && !(U == 0 && (opcode == 0b10000 || opcode == 0b10001));
    if (SHIFT_BY_IMMEDIATE[opcode][U] == InstructType::INVALID || !HasScalarForm)
    {
        return;
    }
    bool Valid = size == 3;
    if (opcode == 0b01100 || opcode == 0b01110)
    {
        Valid = true;
    }
    else if (Narrow)
    {
        Valid = size < 3;
    }
    else if (opcode >= 0b11100)
    {
        Valid = size >= 2;
    }
    if (!Valid)
    {
        return;
    }
    m_Type = SHIFT_BY_IMMEDIATE[opcode][U];
    OperandAddFPRegister(Rd(), size);
    OperandAddFPRegister(Rn(), Narrow ? size + 1 : size);
    const bool LeftShift = opcode == 0b01010 || opcode == 0b01100 || opcode == 0b01110;
    OperandAddImm(LeftShift ? immhb - esize : 2 * esize - immhb);
}

void Arm64Instruction::DecodeAdvSimdScalarIndexedElement(void)
{
    const uint32_t U = Bits<29, 1>();
    const uint32_t size = Bits<22, 2>();
    const uint32_t opcode = Bits<12, 4>();
    const bool Float = opcode < 0b1100 && (opcode & 0b0011) == 0b0001;
    const bool Long = opcode < 0b1100 && (opcode & 0b0010) != 0;
    const uint32_t SATURATING = 1u << 0b0011 | 1u << 0b0111 | 1u << 0b1011 | 1u << 0b1100 | 1u << 0b1101;
    if (INDEXED_ELEMENT[opcode][U][0] == InstructType::INVALID || (!Float && (U != 0 || ((SATURATING >> opcode) & 1) == 0)))
    {
        return;
    }
    if (Float ? size < 2 || (size == 3 && Bits<21, 1>() == 1) : size == 0 || size == 3)
    {
        return;
    }
    const uint32_t index = ((Bits<11, 1>() << 2) | Bits<20, 2>()) >> (size - 1);
    const uint32_t ElementReg = size == 1 ? Bits<16, 4>() : Bits<16, 5>();
    m_Type = INDEXED_ELEMENT[opcode][U][0];
    OperandAddFPRegister(Rd(), Long ? size + 1 : size);
    OperandAddFPRegister(Rn(), size);
    OperandAddVectorRegisterVess(ElementReg, VectorElement(size), index);
}

void Arm64Instruction::DecodeCryptoShaThreeRegister(void)
{
    static const InstructType SHA[8] = {
        InstructType::SHA1C,
        InstructType::SHA1P,
        InstructType::SHA1M,
        InstructType::SHA1SU0,
        InstructType::SHA256H,
        InstructType::SHA256H2,
        InstructType::SHA256SU1,
        InstructType::INVALID,
    };
    const uint32_t opcode = Bits<12, 3>();
    if (Bits<22, 2>() != 0 || SHA[opcode] == InstructType::INVALID)
    {
        return;
    }
    m_Type = SHA[opcode];
    if (opcode == 0b011 || opcode == 0b110)
    {
        OperandAddVectorRegister(Rd(), Operand::Vas::S4);
        OperandAddVectorRegister(Rn(), Operand::Vas::S4);
    }
    else if (opcode < 0b011)
    {
        OperandAddFPR128Register(Rd());
        OperandAddFPR32Register(Rn());
    }
    else
    {
        OperandAddFPR128Register(Rd());
        OperandAddFPR128Register(Rn());
    }
    OperandAddVectorRegister(Rm(), Operand::Vas::S4);
}

void Arm64Instruction::DecodeCryptoShaTwoRegister(void)
{
    const uint32_t opcode = Bits<12, 5>();
    if (Bits<22, 2>() != 0 || opcode > 0b00010)
    {
        return;
    }
    if (opcode == 0b00000)
    {
        m_Type = InstructType::SHA1H;
        OperandAddFPR32Register(Rd());
        OperandAddFPR32Register(Rn());
        return;
    }
    m_Type = opcode == 0b00001 ? InstructType::SHA1SU1 : InstructType::SHA256SU0;
    OperandAddVectorRegister(Rd(), Operand::Vas::S4);
    OperandAddVectorRegister(Rn(), Operand::Vas::S4);
}

void Arm64Instruction::DecodeFloatingPointFixedConversion(void)
{
    const uint32_t sf = Bits<31, 1>();
    const uint32_t type = Bits<22, 2>();
    const uint32_t opcode = Bits<16, 3>();
    const uint32_t fbits = 64 - Bits<10, 6>();
    if (Bits<29, 1>() != 0 || type > 1 || (sf == 0 && fbits > 32))
    {
        return;
    }
    InstructType Type = InstructType::INVALID;
    if (Bits<19, 2>() == 0b00 && (opcode == 0b010 || opcode == 0b011))
    {
        Type = opcode == 0b010 ? InstructType::SCVTF : InstructType::UCVTF;
    }
    else if (Bits<19, 2>() == 0b11 && (opcode == 0b000 || opcode == 0b001))
    {
        Type = opcode == 0b000 ? InstructType::FCVTZS : InstructType::FCVTZU;
    }
    if (Type == InstructType::INVALID)
    {
        return;
    }
    m_Type = Type;
    if (opcode >= 0b010)
    {
        OperandAddFPRegister(Rd(), 2 + type);
        OperandAddGPRegister(Rn(), sf != 0);
    }
    else
    {
        OperandAddGPRegister(Rd(), sf != 0);
        OperandAddFPRegister(Rn(), 2 + type);
    }
    OperandAddImm(fbits);
}

void Arm64Instruction::DecodeFloatingPointIntegerConversion(void)
{
    const uint32_t sf = Bits<31, 1>();
    const uint32_t type = Bits<22, 2>();
    const uint32_t rmode = Bits<19, 2>();
    const uint32_t opcode = Bits<16, 3>();
    if (Bits<29, 1>() != 0)
    {
        return;
    }
    if (opcode >= 0b110)
    {
        if (rmode == 0 && type == sf)
        {
            m_Type = InstructType::FMOV;
            if (opcode == 0b110)
            {
                OperandAddGPRegister(Rd(), sf != 0);
                OperandAddFPRegister(Rn(), 2 + type);
            }
            else
            {
                OperandAddFPRegister(Rd(), 2 + type);
                OperandAddGPRegister(Rn(), sf != 0);
            }
        }
        else if (rmode == 1 && sf == 1 && type == 2)
        {
            m_Type = InstructType::FMOV;
            if (opcode == 0b110)
            {
                OperandAddGPR64Register(Rd());
                OperandAddVectorRegisterVess(Rn(), Operand::Vess::D, 1);
            }
            else
            {
                OperandAddVectorRegisterVess(Rd(), Operand::Vess::D, 1);
                OperandAddGPR64Register(Rn());
            }
        }
        return;
    }

    static const InstructType CONVERT[4][6] = {
        {InstructType::FCVTNS, InstructType::FCVTNU, InstructType::SCVTF, InstructType::UCVTF, InstructType::FCVTAS, InstructType::FCVTAU},
        {InstructType::FCVTPS, InstructType::FCVTPU, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        {InstructType::FCVTMS, InstructType::FCVTMU, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
        {InstructType::FCVTZS, InstructType::FCVTZU, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID, InstructType::INVALID},
    };
    if (type > 1 || CONVERT[rmode][opcode] == InstructType::INVALID)
    {
        return;
    }
    m_Type = CONVERT[rmode][opcode];
    if (opcode == 0b010 || opcode == 0b011)
    {
        OperandAddFPRegister(Rd(), 2 + type);
        OperandAddGPRegister(Rn(), sf != 0);
    }
    else
    {
        OperandAddGPRegister(Rd(), sf != 0);
        OperandAddFPRegister(Rn(), 2 + type);
    }
}

void Arm64Instruction::DecodeFloatingPointDataProcessing1(void)
{
    const uint32_t type = Bits<22, 2>();
    const uint32_t opcode = Bits<15, 6>();
    if (Bits<31, 1>() != 0 || Bits<29, 1>() != 0 || type == 2)
    {
        return;
    }
    if ((opcode & 0b111100) == 0b000100)
    {
        static const uint32_t SIZE[4] = {2, 3, 0, 1};
        const uint32_t opc = Bits<15, 2>();
        if (opc == 2 || opc == type)
        {
            return;
        }
        m_Type = InstructType::FCVT;
        OperandAddFPRegister(Rd(), SIZE[opc]);
        OperandAddFPRegister(Rn(), SIZE[type]);
        return;
    }

    static const InstructType DATA_PROCESSING_1[16] = {
        InstructType::FMOV,
        InstructType::FABS,
        InstructType::FNEG,
        InstructType::FSQRT,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::INVALID,
        InstructType::FRINTN,
        InstructType::FRINTP,
        InstructType::FRINTM,
        InstructType::FRINTZ,
        InstructType::FRINTA,
        InstructType::INVALID,
        InstructType::FRINTX,
        InstructType::FRINTI,
    };
    if (type == 3 || opcode >= 16 || DATA_PROCESSING_1[opcode] == InstructType::INVALID)
    {
        return;
    }
    m_Type = DATA_PROCESSING_1[opcode];
    OperandAddFPRegister(Rd(), 2 + type);
    OperandAddFPRegister(Rn(), 2 + type);
}

void Arm64Instruction::DecodeFloatingPointCompare(void)
{
    const uint32_t type = Bits<22, 2>();
    const uint32_t opcode2 = Bits<0, 5>();
    if (Bits<31, 1>() != 0 || Bits<29, 1>() != 0 || type > 1 || Bits<14, 2>() != 0 || (opcode2 & 0b00111) != 0)
    {
        return;
    }
    const bool SignalOnQuietNaN = (opcode2 & 0b10000) != 0;
    const bool CompareWithZero = (opcode2 & 0b01000) != 0;
    m_Type = SignalOnQuietNaN ? InstructType::FCMPE : InstructType::FCMP;
    OperandAddFPRegister(Rn(), 2 + type);
    if (CompareWithZero)
    {
        OperandAddFP(0.0, Operand::ImmDisplay::Decimal1);
    }
    else
    {
        OperandAddFPRegister(Rm(), 2 + type);
    }
    m_UpdateFlags = true;
}

void Arm64Instruction::DecodeFloatingPointImmediate(void)
{
    const uint32_t type = Bits<22, 2>();
    if (Bits<31, 1>() != 0 || Bits<29, 1>() != 0 || type > 1 || Bits<5, 5>() != 0)
    {
        return;
    }
    m_Type = InstructType::FMOV;
    OperandAddFPRegister(Rd(), 2 + type);
    OperandAddFP(FPImmFloat(Bits<13, 8>()));
}

void Arm64Instruction::DecodeFloatingPointConditionalCompare(void)
{
    const uint32_t type = Bits<22, 2>();
    if (Bits<31, 1>() != 0 || Bits<29, 1>() != 0 || type > 1)
    {
        return;
    }
    m_Type = Bits<4, 1>() != 0 ? InstructType::FCCMPE : InstructType::FCCMP;
    OperandAddFPRegister(Rn(), 2 + type);
    OperandAddFPRegister(Rm(), 2 + type);
    OperandAddImm(Bits<0, 4>(), Operand::ImmDisplay::Unsigned);
    m_ConditionCode = (Operand::ConditionCode)(Bits<12, 4>() + 1);
    m_UpdateFlags = true;
}

void Arm64Instruction::DecodeFloatingPointDataProcessing2(void)
{
    static const InstructType DATA_PROCESSING_2[9] = {
        InstructType::FMUL,
        InstructType::FDIV,
        InstructType::FADD,
        InstructType::FSUB,
        InstructType::FMAX,
        InstructType::FMIN,
        InstructType::FMAXNM,
        InstructType::FMINNM,
        InstructType::FNMUL,
    };
    const uint32_t type = Bits<22, 2>();
    const uint32_t opcode = Bits<12, 4>();
    if (Bits<31, 1>() != 0 || Bits<29, 1>() != 0 || type > 1 || opcode > 0b1000)
    {
        return;
    }
    m_Type = DATA_PROCESSING_2[opcode];
    OperandAddFPRegister(Rd(), 2 + type);
    OperandAddFPRegister(Rn(), 2 + type);
    OperandAddFPRegister(Rm(), 2 + type);
}

void Arm64Instruction::DecodeFloatingPointConditionalSelect(void)
{
    const uint32_t type = Bits<22, 2>();
    if (Bits<31, 1>() != 0 || Bits<29, 1>() != 0 || type > 1)
    {
        return;
    }
    m_Type = InstructType::FCSEL;
    OperandAddFPRegister(Rd(), 2 + type);
    OperandAddFPRegister(Rn(), 2 + type);
    OperandAddFPRegister(Rm(), 2 + type);
    m_ConditionCode = (Operand::ConditionCode)(Bits<12, 4>() + 1);
}

void Arm64Instruction::DecodeFloatingPointDataProcessing3(void)
{
    static const InstructType DATA_PROCESSING_3[2][2] = {
        {InstructType::FMADD, InstructType::FMSUB},
        {InstructType::FNMADD, InstructType::FNMSUB},
    };
    const uint32_t type = Bits<22, 2>();
    if (Bits<31, 1>() != 0 || Bits<29, 1>() != 0 || type > 1)
    {
        return;
    }
    const uint32_t o1 = Bits<21, 1>();
    const uint32_t o0 = Bits<15, 1>();
    m_Type = DATA_PROCESSING_3[o1][o0];
    OperandAddFPRegister(Rd(), 2 + type);
    OperandAddFPRegister(Rn(), 2 + type);
    OperandAddFPRegister(Rm(), 2 + type);
    OperandAddFPRegister(Bits<10, 5>(), 2 + type);
}

std::string Arm64Instruction::FormatInt64(int64_t Value)
{
    enum
    {
        HEX_THRESHOLD = 9
    };
    if (Value >= 0)
    {
        return stdstr_f(Value > HEX_THRESHOLD ? "#0x%llx" : "#%lld", (long long)Value);
    }
    if (Value < -HEX_THRESHOLD)
    {
        return stdstr_f("#-0x%llx", (unsigned long long)(0 - (uint64_t)Value));
    }
    return stdstr_f("#-%lld", (long long)-Value);
}

std::string Arm64Instruction::FormatOperand(uint32_t OperandIndex) const
{
    const Operand & CurrentOperand = m_Operands[OperandIndex];

    if (CurrentOperand.OperandType == Operand::Type::Imm)
    {
        std::string ImmValue;
        if (CurrentOperand.ImmDisplayType == Operand::ImmDisplay::ZeroExtend)
        {
            ImmValue = stdstr_f("#%#016llx", (unsigned long long)CurrentOperand.Imm);
        }
        else if (CurrentOperand.ImmDisplayType == Operand::ImmDisplay::Hex)
        {
            ImmValue = stdstr_f("#%#llx", (unsigned long long)CurrentOperand.Imm);
        }
        else if (CurrentOperand.ImmDisplayType == Operand::ImmDisplay::Decimal)
        {
            ImmValue = stdstr_f("#%lld", (long long)CurrentOperand.Imm);
        }
        else if (CurrentOperand.ImmDisplayType == Operand::ImmDisplay::Unsigned || m_Type == InstructType::AND || m_Type == InstructType::ORR || m_Type == InstructType::EOR || m_Type == InstructType::TST)
        {
            ImmValue = stdstr_f(CurrentOperand.Imm >= 0 && CurrentOperand.Imm <= 9 ? "#%lld" : "#0x%llx", (long long)CurrentOperand.Imm);
        }
        else
        {
            ImmValue = FormatInt64(CurrentOperand.Imm);
        }
        if (CurrentOperand.ShiftType.Type == Operand::Shift::LSL && CurrentOperand.ShiftType.Value > 0)
        {
            return stdstr_f("%s, %s #%d", ImmValue.c_str(), ARM64ShiftName(CurrentOperand.ShiftType.Type), CurrentOperand.ShiftType.Value);
        }
        if (CurrentOperand.ShiftType.Type == Operand::Shift::MSL && CurrentOperand.ShiftType.Value > 0)
        {
            return stdstr_f("%s, %s #%d", ImmValue.c_str(), ARM64ShiftName(CurrentOperand.ShiftType.Type), CurrentOperand.ShiftType.Value);
        }
        return ImmValue;
    }
    if (CurrentOperand.OperandType == Operand::Type::CImm)
    {
        return stdstr_f("c%u", (uint32_t)CurrentOperand.Imm);
    }
    if (CurrentOperand.OperandType == Operand::Type::FP)
    {
        if (CurrentOperand.ImmDisplayType == Operand::ImmDisplay::Decimal1)
        {
            return stdstr_f("#%.1f", CurrentOperand.FP);
        }
        else
        {
            return stdstr_f("#%.8f", CurrentOperand.FP);
        }
    }
    if (CurrentOperand.OperandType == Operand::Type::Reg)
    {
        if (CurrentOperand.Register >= Arm64Instruction::Operand::Reg::V0 && CurrentOperand.Register <= Arm64Instruction::Operand::Reg::V31)
        {
            const char * PreFix = "";
            std::string PostFix;

            if (m_Type == InstructType::TBL || m_Type == InstructType::TBX)
            {
                if (OperandIndex == 1)
                {
                    PreFix = "{";
                }
                if (OperandIndex == 1 && m_OperandCount == 3)
                {
                    PostFix = "}";
                }
                else if (OperandIndex == 2 && m_OperandCount == 4)
                {
                    PostFix = "}";
                }
                else if (OperandIndex == 3 && m_OperandCount == 5)
                {
                    PostFix = "}";
                }
                else if (OperandIndex == 4 && m_OperandCount == 6)
                {
                    PostFix = "}";
                }
            }

            if (m_OperandCount == 2)
            {
                if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::ST1))
                {
                    PreFix = "{";
                    PostFix = "}";
                }
            }
            else if (m_OperandCount == 3)
            {

                if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::ST1) && VectorOperand(m_Operands[0]) && !VectorOperand(m_Operands[1]) && !VectorOperand(m_Operands[2]))
                {
                    PreFix = "{";
                }
                else if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD2 || m_Type == InstructType::LD2R || m_Type == InstructType::ST1 || m_Type == InstructType::ST2) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && !VectorOperand(m_Operands[2]))
                {
                    PreFix = "{";
                }

                if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::ST1) && VectorOperand(m_Operands[0]) && !VectorOperand(m_Operands[1]) && !VectorOperand(m_Operands[2]))
                {
                    PostFix = "}";
                }
                else if (OperandIndex == 1 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD2 || m_Type == InstructType::LD2R || m_Type == InstructType::ST1 || m_Type == InstructType::ST2) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && !VectorOperand(m_Operands[2]))
                {
                    PostFix = "}";
                }
            }
            else if (m_OperandCount == 4)
            {
                if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD3 || m_Type == InstructType::LD3R || m_Type == InstructType::ST1 || m_Type == InstructType::ST3) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && VectorOperand(m_Operands[2]) && !VectorOperand(m_Operands[3]))
                {
                    PreFix = "{";
                }
                else if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD2 || m_Type == InstructType::LD2R || m_Type == InstructType::ST1 || m_Type == InstructType::ST2) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && !VectorOperand(m_Operands[2]) && !VectorOperand(m_Operands[3]))
                {
                    PreFix = "{";
                }

                if (OperandIndex == 2 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD3 || m_Type == InstructType::LD3R || m_Type == InstructType::ST1 || m_Type == InstructType::ST3) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && VectorOperand(m_Operands[2]) && !VectorOperand(m_Operands[3]))
                {
                    PostFix = "}";
                }
                else if (OperandIndex == 1 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD2 || m_Type == InstructType::LD2R || m_Type == InstructType::ST1 || m_Type == InstructType::ST2) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && !VectorOperand(m_Operands[2]) && !VectorOperand(m_Operands[3]))
                {
                    PostFix = "}";
                }
            }
            else if (m_OperandCount == 5)
            {
                if (OperandIndex == 0 && (m_Type == InstructType::LD3 || m_Type == InstructType::LD3R || m_Type == InstructType::ST3))
                {
                    PreFix = "{";
                }
                else if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD4 || m_Type == InstructType::LD4R || m_Type == InstructType::ST1 || m_Type == InstructType::ST4) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && VectorOperand(m_Operands[2]) && VectorOperand(m_Operands[3]) && !VectorOperand(m_Operands[4]))
                {
                    PreFix = "{";
                }
                else if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::ST1) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && VectorOperand(m_Operands[2]) && !VectorOperand(m_Operands[3]) && !VectorOperand(m_Operands[4]))
                {
                    PreFix = "{";
                }

                if (OperandIndex == 2 && (m_Type == InstructType::LD3 || m_Type == InstructType::LD3R || m_Type == InstructType::ST3))
                {
                    PostFix = "}";
                }
                else if (OperandIndex == 2 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::ST1) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && VectorOperand(m_Operands[2]) && !VectorOperand(m_Operands[3]) && !VectorOperand(m_Operands[4]))
                {
                    PostFix = "}";
                }
                else if (OperandIndex == 3 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD4 || m_Type == InstructType::LD4R || m_Type == InstructType::ST1 || m_Type == InstructType::ST4) && VectorOperand(m_Operands[0]) && VectorOperand(m_Operands[1]) && VectorOperand(m_Operands[2]) && VectorOperand(m_Operands[3]) && !VectorOperand(m_Operands[4]))
                {
                    PostFix = "}";
                }
            }
            else if (m_OperandCount == 6)
            {
                if (OperandIndex == 0 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD4 || m_Type == InstructType::LD4R || m_Type == InstructType::ST1 || m_Type == InstructType::ST4))
                {
                    PreFix = "{";
                }

                if (OperandIndex == 3 && (m_Type == InstructType::LD1 || m_Type == InstructType::LD1R || m_Type == InstructType::LD4 || m_Type == InstructType::LD4R || m_Type == InstructType::ST1 || m_Type == InstructType::ST4))
                {
                    PostFix = "}";
                }
            }

            if (CurrentOperand.VectorIndex >= 0)
            {
                PostFix += stdstr_f(CurrentOperand.VectorIndex < 10 ? "[%d]" : "[0x%x]", CurrentOperand.VectorIndex);
            }

            if (CurrentOperand.VessType != Operand::Vess::Invalid)
            {
                return stdstr_f("%s%s.%s%s", PreFix, ARM64RegisterName(CurrentOperand.Register), ARM64VessName(CurrentOperand.VessType), PostFix.c_str());
            }

            if (CurrentOperand.VasType != Operand::Vas::Invalid)
            {
                return stdstr_f("%s%s.%s%s", PreFix, ARM64RegisterName(CurrentOperand.Register), ARM64VasName(CurrentOperand.VasType), PostFix.c_str());
            }
        }
        if ((CurrentOperand.Register >= Arm64Instruction::Operand::Reg::X0 && CurrentOperand.Register <= Arm64Instruction::Operand::Reg::XZR) || (CurrentOperand.Register >= Arm64Instruction::Operand::Reg::W0 && CurrentOperand.Register <= Arm64Instruction::Operand::Reg::WZR))
        {
            if (CurrentOperand.ShiftType.Type != Operand::Shift::Invalid && CurrentOperand.ExtendType == Operand::Extend::Invalid)
            {
                return stdstr_f("%s, %s #%d", ARM64RegisterName(CurrentOperand.Register), ARM64ShiftName(CurrentOperand.ShiftType.Type), CurrentOperand.ShiftType.Value);
            }
            if (CurrentOperand.ExtendType != Operand::Extend::Invalid)
            {
                if (CurrentOperand.ShiftType.Type != Operand::Shift::Invalid)
                {
                    if (CurrentOperand.ShiftType.Type == Operand::Shift::LSL && CurrentOperand.ShiftType.Value > 0)
                    {
                        return stdstr_f("%s, %s #%d", ARM64RegisterName(CurrentOperand.Register), ARM64ExtendName(CurrentOperand.ExtendType), CurrentOperand.ShiftType.Value);
                    }
                    return "Invalid";
                }
                return stdstr_f("%s, %s", ARM64RegisterName(CurrentOperand.Register), ARM64ExtendName(CurrentOperand.ExtendType));
            }
        }
        return stdstr_f("%s", ARM64RegisterName(CurrentOperand.Register));
    }
    if (CurrentOperand.OperandType == Operand::Type::Mem)
    {
        if (CurrentOperand.Mem.Base != Arm64Instruction::Operand::Reg::INVALID)
        {
            bool ShowDisp = CurrentOperand.Mem.Disp != 0 || CurrentOperand.Mem.Pre;
            if (CurrentOperand.Mem.Index == Arm64Instruction::Operand::Reg::INVALID)
            {
                return stdstr_f("[%s%s%s]%s", ARM64RegisterName(CurrentOperand.Mem.Base), ShowDisp ? ", " : "", ShowDisp ? FormatInt64(CurrentOperand.Mem.Disp).c_str() : "", CurrentOperand.Mem.Pre ? "!" : "");
            }
            else if (CurrentOperand.ExtendType != Operand::Extend::Invalid)
            {
                return stdstr_f("[%s, %s%s%s%s%s]", ARM64RegisterName(CurrentOperand.Mem.Base), ARM64RegisterName(CurrentOperand.Mem.Index), CurrentOperand.ExtendType != Operand::Extend::Invalid ? ", " : "", CurrentOperand.ExtendType != Operand::Extend::Invalid ? ARM64ExtendName(CurrentOperand.ExtendType) : "", CurrentOperand.ShiftType.Value != 0 || CurrentOperand.ShiftType.Type != Operand::Shift::Invalid ? " " : "", CurrentOperand.ShiftType.Value != 0 || CurrentOperand.ShiftType.Type != Operand::Shift::Invalid ? FormatInt64(CurrentOperand.ShiftType.Value).c_str() : "");
            }
            else
            {
                return stdstr_f("[%s, %s%s%s%s%s]", ARM64RegisterName(CurrentOperand.Mem.Base), ARM64RegisterName(CurrentOperand.Mem.Index), CurrentOperand.ShiftType.Type != Operand::Shift::Invalid ? ", " : "", CurrentOperand.ShiftType.Type != Operand::Shift::Invalid ? ARM64ShiftName(CurrentOperand.ShiftType.Type) : "", CurrentOperand.ShiftType.Value != 0 || CurrentOperand.ShiftType.Type != Operand::Shift::Invalid ? " " : "", CurrentOperand.ShiftType.Value != 0 || CurrentOperand.ShiftType.Type != Operand::Shift::Invalid ? FormatInt64(CurrentOperand.ShiftType.Value).c_str() : "");
            }
        }
    }
    if (CurrentOperand.OperandType == Operand::Type::Sys)
    {
        return ARM64SysRegName(m_Type, CurrentOperand.SystemReg);
    }
    if (CurrentOperand.OperandType == Operand::Type::PState)
    {
        return ARM64PStateName(CurrentOperand.ProcessorState);
    }
    if (CurrentOperand.OperandType == Operand::Type::Prefetch)
    {
        return ARM64PrefetchName(CurrentOperand.Prefetch);
    }
    if (CurrentOperand.OperandType == Operand::Type::DBarrier)
    {
        return ARM64DBarrierName(CurrentOperand.Barrier);
    }
    return "";
}

bool Arm64Instruction::ConditionInName() const
{
    return m_Type == InstructType::B;
}

float Arm64Instruction::FPImmFloat(uint32_t Imm)
{
    uint8_t Sign = (Imm >> 7) & 0x1;
    uint8_t Exp = (Imm >> 4) & 0x7;
    uint8_t Mantissa = Imm & 0xf;

    uint32_t Bits = 0;
    Bits |= ((uint32_t)Sign) << 31;
    Bits |= ((Exp & 0x4) != 0 ? 0 : 1) << 30;
    Bits |= ((Exp & 0x4) != 0 ? 0x1f : 0) << 25;
    Bits |= (Exp & 0x3) << 23;
    Bits |= Mantissa << 19;

    return std::bit_cast<float>(Bits);
}

Arm64Instruction::Operand::Shift Arm64Instruction::DecodeShift(uint32_t Op)
{
    switch (Op)
    {
    case 0: return Operand::Shift::LSL;
    case 1: return Operand::Shift::LSR;
    case 2: return Operand::Shift::ASR;
    case 3: return Operand::Shift::ROR;
    }
    return Operand::Shift::Invalid;
}

Arm64Instruction::Operand::Extend Arm64Instruction::DecodeRegExtend(uint32_t Op)
{
    switch (Op)
    {
    case 0: return Operand::Extend::UXTB;
    case 1: return Operand::Extend::UXTH;
    case 2: return Operand::Extend::UXTW;
    case 3: return Operand::Extend::UXTX;
    case 4: return Operand::Extend::SXTB;
    case 5: return Operand::Extend::SXTH;
    case 6: return Operand::Extend::SXTW;
    case 7: return Operand::Extend::SXTX;
    }
    return Operand::Extend::Invalid;
}

uint64_t Arm64Instruction::DecodeAdvSIMDModImmType10(uint8_t Imm)
{
    static const uint32_t Lookup[16] = {
        0x00000000,
        0x000000ff,
        0x0000ff00,
        0x0000ffff,
        0x00ff0000,
        0x00ff00ff,
        0x00ffff00,
        0x00ffffff,
        0xff000000,
        0xff0000ff,
        0xff00ff00,
        0xff00ffff,
        0xffff0000,
        0xffff00ff,
        0xffffff00,
        0xffffffff,
    };
    return Lookup[Imm & 0x0f] | ((uint64_t)Lookup[Imm >> 4] << 32);
}

void Arm64Instruction::OperandAddDBarrier(Arm64Instruction::Operand::DBarrier Barrier)
{
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::DBarrier;
    CurrentOperand.Barrier = Barrier;
    CurrentOperand.ShiftType.Type = Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = 0;
    CurrentOperand.Mem.Base = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Index = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
}

void Arm64Instruction::OperandAddFP(float fp, Operand::ImmDisplay Display)
{
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::FP;
    CurrentOperand.FP = fp;
    CurrentOperand.ShiftType.Type = Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = 0;
    CurrentOperand.Mem.Base = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Index = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Display;
}

void Arm64Instruction::OperandAddImm(int64_t Imm, Operand::ImmDisplay ImmDisplay, Operand::Shift ShiftType, uint32_t ShiftValue)
{
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::Imm;
    CurrentOperand.Imm = Imm;
    CurrentOperand.ShiftType.Type = ShiftType;
    CurrentOperand.ShiftType.Value = ShiftValue;
    CurrentOperand.Mem.Base = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Index = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = ImmDisplay;
}

void Arm64Instruction::OperandAddCImm(int64_t Imm)
{
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::CImm;
    CurrentOperand.Imm = Imm;
    CurrentOperand.ShiftType.Type = Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = 0;
    CurrentOperand.Mem.Base = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Index = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
}

void Arm64Instruction::OperandAddMSRSystemRegister(Operand::SysReg SystemRegister)
{
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::Sys;
    CurrentOperand.SystemReg = SystemRegister;
    CurrentOperand.ShiftType.Type = Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = 0;
    CurrentOperand.Mem.Base = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Index = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
}

void Arm64Instruction::OperandAddPrefetch(Arm64Instruction::Operand::PRFMV Prefetch)
{
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::Prefetch;
    CurrentOperand.Prefetch = Prefetch;
    CurrentOperand.ShiftType.Type = Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = 0;
    CurrentOperand.Mem.Base = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Index = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
}

void Arm64Instruction::OperandAddPState(Arm64Instruction::Operand::PState PState)
{
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::PState;
    CurrentOperand.ProcessorState = PState;
    CurrentOperand.ShiftType.Type = Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = 0;
    CurrentOperand.Mem.Base = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Index = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
}

void Arm64Instruction::OperandAddGPR32SPRegister(uint32_t RegNo, Operand::Extend ExtendType, uint32_t ShiftValue)
{
    OperandAddGPR32Register(RegNo, ExtendType, ShiftValue);
    if (RegNo == 31)
    {
        Operand & CurrentOperand = m_Operands[m_OperandCount - 1];
        CurrentOperand.Register = Arm64Instruction::Operand::Reg::WSP;
    }
}

void Arm64Instruction::OperandAddGPR32Register(uint32_t RegNo, Operand::Extend ExtendType, uint32_t ShiftValue)
{
    if (RegNo > 31)
    {
        return;
    }
    if ((ExtendType == Operand::Extend::UXTW || ExtendType == Operand::Extend::UXTX) && m_OperandCount == 2)
    {
        Arm64Instruction::Operand::Reg Dest = m_Operands[0].OperandType == Operand::Type::Reg ? m_Operands[0].Register : Arm64Instruction::Operand::Reg::INVALID;
        Arm64Instruction::Operand::Reg Src = m_Operands[1].OperandType == Operand::Type::Reg ? m_Operands[1].Register : Arm64Instruction::Operand::Reg::INVALID;

        if ((Dest == Arm64Instruction::Operand::Reg::SP || Src == Arm64Instruction::Operand::Reg::SP) && ExtendType == Operand::Extend::UXTX)
        {
            ExtendType = Operand::Extend::Invalid;
        }
        if ((Dest == Arm64Instruction::Operand::Reg::WSP || Src == Arm64Instruction::Operand::Reg::WSP) && ExtendType == Operand::Extend::UXTW)
        {
            ExtendType = Operand::Extend::Invalid;
        }
    }

    Operand & CurrentOperand = AddRegisterOperand(RegisterFrom(Operand::Reg::W0, RegNo));
    CurrentOperand.ShiftType.Type = ShiftValue > 0 ? Operand::Shift::LSL : Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = ShiftValue;
    CurrentOperand.ExtendType = ExtendType;
}

void Arm64Instruction::OperandAddGPR32RegisterShift(uint32_t RegNo, Operand::Shift ShiftType, uint32_t ShiftValue)
{
    if (RegNo > 31)
    {
        return;
    }
    if (ShiftType == Operand::Shift::LSL && ShiftValue == 0)
    {
        ShiftType = Operand::Shift::Invalid;
    }
    Operand & CurrentOperand = AddRegisterOperand(RegisterFrom(Operand::Reg::W0, RegNo));
    CurrentOperand.ShiftType.Type = ShiftType;
    CurrentOperand.ShiftType.Value = ShiftValue;
}

void Arm64Instruction::OperandAddGPR64SPRegister(uint32_t RegNo, Operand::Extend ExtendType, uint32_t ShiftValue)
{
    OperandAddGPR64Register(RegNo, ExtendType, ShiftValue);
    if (RegNo == 31)
    {
        Operand & CurrentOperand = m_Operands[m_OperandCount - 1];
        CurrentOperand.Register = Arm64Instruction::Operand::Reg::SP;
    }
}

void Arm64Instruction::OperandAddGPR64Register(uint32_t RegNo, Operand::Extend ExtendType, uint32_t ShiftValue)
{
    if (RegNo > 31)
    {
        return;
    }
    Operand & CurrentOperand = AddRegisterOperand(RegisterFrom(Operand::Reg::X0, RegNo));
    CurrentOperand.ShiftType.Type = ShiftValue > 0 ? Operand::Shift::LSL : Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = ShiftValue;
    CurrentOperand.ExtendType = ExtendType;
}

void Arm64Instruction::OperandAddGPR64RegisterShift(uint32_t RegNo, Operand::Shift ShiftType, uint32_t ShiftValue)
{
    if (RegNo > 31)
    {
        return;
    }
    if (ShiftType == Operand::Shift::LSL && ShiftValue == 0)
    {
        ShiftType = Operand::Shift::Invalid;
    }
    Operand & CurrentOperand = AddRegisterOperand(RegisterFrom(Operand::Reg::X0, RegNo));
    CurrentOperand.ShiftType.Type = ShiftType;
    CurrentOperand.ShiftType.Value = ShiftValue;
}

void Arm64Instruction::OperandAddMem64SPRegister(uint32_t RegNo, int32_t Disp)
{
    OperandAddMem64Register(RegNo, Disp);
    if (RegNo == 31)
    {
        Operand & CurrentOperand = m_Operands[m_OperandCount - 1];
        CurrentOperand.Register = Arm64Instruction::Operand::Reg::SP;
    }
}

void Arm64Instruction::OperandAddMem64Register(uint32_t RegNo, int32_t Disp, bool Pre)
{
    if (RegNo > 31)
    {
        return;
    }
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::Mem;
    CurrentOperand.Mem.Base = BaseRegister(RegNo);
    CurrentOperand.Mem.Index = Arm64Instruction::Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = Disp;
    CurrentOperand.Mem.Pre = Pre;
    CurrentOperand.ShiftType.Type = Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
}

void Arm64Instruction::OperandAddMem64Index32(uint32_t RegNo, uint32_t IndexRegNo, bool SignExtend, bool Shift, char RegKind, unsigned Width)
{
    if (RegNo > 31 || IndexRegNo > 31)
    {
        return;
    }

    Operand::Extend Extend = Operand::Extend::Invalid;
    bool IsLSL = !SignExtend && RegKind == 'x';
    if (!IsLSL)
    {
        switch (RegKind)
        {
        case 'b': Extend = SignExtend ? Operand::Extend::SXTB : Operand::Extend::UXTB; break;
        case 'h': Extend = SignExtend ? Operand::Extend::SXTH : Operand::Extend::UXTH; break;
        case 'w': Extend = SignExtend ? Operand::Extend::SXTW : Operand::Extend::UXTW; break;
        case 'x': Extend = SignExtend ? Operand::Extend::SXTX : Operand::Extend::Invalid; break;
        default:
            break; // RegKind is always one of b, h, w, x at the call sites
        }
    }

    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::Mem;
    CurrentOperand.Mem.Base = BaseRegister(RegNo);
    CurrentOperand.Mem.Index = RegisterFrom(Operand::Reg::W0, IndexRegNo);
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = false;
    CurrentOperand.ShiftType.Type = (IsLSL && Width > 0) || Shift ? Operand::Shift::LSL : Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = (IsLSL && Width > 0) || Shift ? Width : 0;
    CurrentOperand.ExtendType = Extend;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
}

void Arm64Instruction::OperandAddMem64Index64(uint32_t RegNo, uint32_t IndexRegNo, bool SignExtend, bool Shift, char RegKind, unsigned Width)
{
    if (RegNo > 31 || IndexRegNo > 31)
    {
        return;
    }

    Operand::Extend Extend = Operand::Extend::Invalid;
    bool IsLSL = !SignExtend && RegKind == 'x';
    if (!IsLSL)
    {
        switch (RegKind)
        {
        case 'b': Extend = SignExtend ? Operand::Extend::SXTB : Operand::Extend::UXTB; break;
        case 'h': Extend = SignExtend ? Operand::Extend::SXTH : Operand::Extend::UXTH; break;
        case 'w': Extend = SignExtend ? Operand::Extend::SXTW : Operand::Extend::UXTW; break;
        case 'x': Extend = SignExtend ? Operand::Extend::SXTX : Operand::Extend::Invalid; break;
        default:
            break; // RegKind is always one of b, h, w, x at the call sites
        }
    }

    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::Mem;
    CurrentOperand.Mem.Base = BaseRegister(RegNo);
    CurrentOperand.Mem.Index = RegisterFrom(Operand::Reg::X0, IndexRegNo);
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = false;
    CurrentOperand.ShiftType.Type = (IsLSL && Width > 0) || Shift ? Operand::Shift::LSL : Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = (IsLSL && Width > 0) || Shift ? Width : 0;
    CurrentOperand.ExtendType = Extend;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
}

void Arm64Instruction::OperandAddPrefetchOperation(uint32_t Value)
{
    if (ARM64ValidPrefetch((Operand::PRFMV)Value))
    {
        OperandAddPrefetch((Operand::PRFMV)Value);
    }
    else
    {
        OperandAddImm(Value);
    }
}

void Arm64Instruction::OperandAddGPRegister(uint32_t RegNo, bool Is64Bit)
{
    if (Is64Bit)
    {
        OperandAddGPR64Register(RegNo);
    }
    else
    {
        OperandAddGPR32Register(RegNo);
    }
}

void Arm64Instruction::OperandAddGPRegisterShift(uint32_t RegNo, bool Is64Bit, Operand::Shift ShiftType, uint32_t ShiftValue)
{
    if (Is64Bit)
    {
        OperandAddGPR64RegisterShift(RegNo, ShiftType, ShiftValue);
    }
    else
    {
        OperandAddGPR32RegisterShift(RegNo, ShiftType, ShiftValue);
    }
}

void Arm64Instruction::OperandAddGPOrSPRegister(uint32_t RegNo, bool Is64Bit)
{
    if (Is64Bit)
    {
        OperandAddGPR64SPRegister(RegNo);
    }
    else
    {
        OperandAddGPR32SPRegister(RegNo);
    }
}

Arm64Instruction::Operand & Arm64Instruction::AddRegisterOperand(Operand::Reg Register)
{
    Operand & CurrentOperand = AddOperand();
    CurrentOperand.OperandType = Operand::Type::Reg;
    CurrentOperand.Register = Register;
    CurrentOperand.ShiftType.Type = Operand::Shift::Invalid;
    CurrentOperand.ShiftType.Value = 0;
    CurrentOperand.Mem.Base = Operand::Reg::INVALID;
    CurrentOperand.Mem.Index = Operand::Reg::INVALID;
    CurrentOperand.Mem.Disp = 0;
    CurrentOperand.Mem.Pre = 0;
    CurrentOperand.ExtendType = Operand::Extend::Invalid;
    CurrentOperand.VasType = Operand::Vas::Invalid;
    CurrentOperand.VessType = Operand::Vess::Invalid;
    CurrentOperand.VectorIndex = -1;
    CurrentOperand.ImmDisplayType = Operand::ImmDisplay::Default;
    return CurrentOperand;
}

void Arm64Instruction::OperandAddFPRegister(uint32_t RegNo, uint32_t Size)
{
    switch (Size)
    {
    case 0: OperandAddFPR8Register(RegNo); break;
    case 1: OperandAddFPR16Register(RegNo); break;
    case 2: OperandAddFPR32Register(RegNo); break;
    case 3: OperandAddFPR64Register(RegNo); break;
    case 4: OperandAddFPR128Register(RegNo); break;
    }
}

void Arm64Instruction::OperandAddFPR8Register(uint32_t RegNo)
{
    if (RegNo > 31)
    {
        return;
    }
    AddRegisterOperand(RegisterFrom(Operand::Reg::B0, RegNo));
}

void Arm64Instruction::OperandAddFPR16Register(uint32_t RegNo)
{
    if (RegNo > 31)
    {
        return;
    }
    AddRegisterOperand(RegisterFrom(Operand::Reg::H0, RegNo));
}

void Arm64Instruction::OperandAddFPR32Register(uint32_t RegNo)
{
    if (RegNo > 31)
    {
        return;
    }
    AddRegisterOperand(RegisterFrom(Operand::Reg::S0, RegNo));
}

void Arm64Instruction::OperandAddFPR64Register(uint32_t RegNo)
{
    if (RegNo > 31)
    {
        return;
    }
    AddRegisterOperand(RegisterFrom(Operand::Reg::D0, RegNo));
}

void Arm64Instruction::OperandAddFPR128Register(uint32_t RegNo)
{
    if (RegNo > 31)
    {
        return;
    }
    AddRegisterOperand(RegisterFrom(Operand::Reg::Q0, RegNo));
}

void Arm64Instruction::OperandAddVectorRegister(uint32_t RegNo, Operand::Vas Vas)
{
    if (RegNo > 31)
    {
        return;
    }
    Operand & CurrentOperand = AddRegisterOperand(RegisterFrom(Operand::Reg::V0, RegNo));
    CurrentOperand.VasType = Vas;
}

void Arm64Instruction::OperandAddVectorRegisterVess(uint32_t RegNo, Operand::Vess Vess, int32_t Index)
{
    if (RegNo > 31)
    {
        return;
    }
    Operand & CurrentOperand = AddRegisterOperand(RegisterFrom(Operand::Reg::V0, RegNo));
    CurrentOperand.VessType = Vess;
    CurrentOperand.VectorIndex = Index;
}

bool Arm64Instruction::VectorOperand(const Arm64Instruction::Operand & CurrentOperand)
{
    if (CurrentOperand.OperandType != Operand::Type::Reg)
    {
        return false;
    }
    if (CurrentOperand.Register >= Arm64Instruction::Operand::Reg::V0 && CurrentOperand.Register <= Arm64Instruction::Operand::Reg::V31)
    {
        return true;
    }
    return false;
}