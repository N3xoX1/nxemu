#include "arm64_reg_name.h"
#include <cstdio>

const char * ARM64ExtendName(Arm64Instruction::Operand::Extend Extend)
{
    switch (Extend)
    {
    case Arm64Instruction::Operand::Extend::UXTB: return "uxtb";
    case Arm64Instruction::Operand::Extend::UXTH: return "uxth";
    case Arm64Instruction::Operand::Extend::UXTW: return "uxtw";
    case Arm64Instruction::Operand::Extend::UXTX: return "uxtx";
    case Arm64Instruction::Operand::Extend::SXTB: return "sxtb";
    case Arm64Instruction::Operand::Extend::SXTH: return "sxth";
    case Arm64Instruction::Operand::Extend::SXTW: return "sxtw";
    case Arm64Instruction::Operand::Extend::SXTX: return "sxtx";
    case Arm64Instruction::Operand::Extend::Invalid: break;
    }
    return "Unknown";
}

const char * ARM64RegisterName(Arm64Instruction::Operand::Reg Reg)
{
    switch (Reg)
    {
    case Arm64Instruction::Operand::Reg::W0: return "w0";
    case Arm64Instruction::Operand::Reg::W1: return "w1";
    case Arm64Instruction::Operand::Reg::W2: return "w2";
    case Arm64Instruction::Operand::Reg::W3: return "w3";
    case Arm64Instruction::Operand::Reg::W4: return "w4";
    case Arm64Instruction::Operand::Reg::W5: return "w5";
    case Arm64Instruction::Operand::Reg::W6: return "w6";
    case Arm64Instruction::Operand::Reg::W7: return "w7";
    case Arm64Instruction::Operand::Reg::W8: return "w8";
    case Arm64Instruction::Operand::Reg::W9: return "w9";
    case Arm64Instruction::Operand::Reg::W10: return "w10";
    case Arm64Instruction::Operand::Reg::W11: return "w11";
    case Arm64Instruction::Operand::Reg::W12: return "w12";
    case Arm64Instruction::Operand::Reg::W13: return "w13";
    case Arm64Instruction::Operand::Reg::W14: return "w14";
    case Arm64Instruction::Operand::Reg::W15: return "w15";
    case Arm64Instruction::Operand::Reg::W16: return "w16";
    case Arm64Instruction::Operand::Reg::W17: return "w17";
    case Arm64Instruction::Operand::Reg::W18: return "w18";
    case Arm64Instruction::Operand::Reg::W19: return "w19";
    case Arm64Instruction::Operand::Reg::W20: return "w20";
    case Arm64Instruction::Operand::Reg::W21: return "w21";
    case Arm64Instruction::Operand::Reg::W22: return "w22";
    case Arm64Instruction::Operand::Reg::W23: return "w23";
    case Arm64Instruction::Operand::Reg::W24: return "w24";
    case Arm64Instruction::Operand::Reg::W25: return "w25";
    case Arm64Instruction::Operand::Reg::W26: return "w26";
    case Arm64Instruction::Operand::Reg::W27: return "w27";
    case Arm64Instruction::Operand::Reg::W28: return "w28";
    case Arm64Instruction::Operand::Reg::W29: return "w29";
    case Arm64Instruction::Operand::Reg::W30: return "w30";
    case Arm64Instruction::Operand::Reg::WZR: return "wzr";
    case Arm64Instruction::Operand::Reg::X0: return "x0";
    case Arm64Instruction::Operand::Reg::X1: return "x1";
    case Arm64Instruction::Operand::Reg::X2: return "x2";
    case Arm64Instruction::Operand::Reg::X3: return "x3";
    case Arm64Instruction::Operand::Reg::X4: return "x4";
    case Arm64Instruction::Operand::Reg::X5: return "x5";
    case Arm64Instruction::Operand::Reg::X6: return "x6";
    case Arm64Instruction::Operand::Reg::X7: return "x7";
    case Arm64Instruction::Operand::Reg::X8: return "x8";
    case Arm64Instruction::Operand::Reg::X9: return "x9";
    case Arm64Instruction::Operand::Reg::X10: return "x10";
    case Arm64Instruction::Operand::Reg::X11: return "x11";
    case Arm64Instruction::Operand::Reg::X12: return "x12";
    case Arm64Instruction::Operand::Reg::X13: return "x13";
    case Arm64Instruction::Operand::Reg::X14: return "x14";
    case Arm64Instruction::Operand::Reg::X15: return "x15";
    case Arm64Instruction::Operand::Reg::X16: return "x16";
    case Arm64Instruction::Operand::Reg::X17: return "x17";
    case Arm64Instruction::Operand::Reg::X18: return "x18";
    case Arm64Instruction::Operand::Reg::X19: return "x19";
    case Arm64Instruction::Operand::Reg::X20: return "x20";
    case Arm64Instruction::Operand::Reg::X21: return "x21";
    case Arm64Instruction::Operand::Reg::X22: return "x22";
    case Arm64Instruction::Operand::Reg::X23: return "x23";
    case Arm64Instruction::Operand::Reg::X24: return "x24";
    case Arm64Instruction::Operand::Reg::X25: return "x25";
    case Arm64Instruction::Operand::Reg::X26: return "x26";
    case Arm64Instruction::Operand::Reg::X27: return "x27";
    case Arm64Instruction::Operand::Reg::X28: return "x28";
    case Arm64Instruction::Operand::Reg::X29: return "x29";
    case Arm64Instruction::Operand::Reg::X30: return "x30";
    case Arm64Instruction::Operand::Reg::XZR: return "xzr";
    case Arm64Instruction::Operand::Reg::V0: return "v0";
    case Arm64Instruction::Operand::Reg::V1: return "v1";
    case Arm64Instruction::Operand::Reg::V2: return "v2";
    case Arm64Instruction::Operand::Reg::V3: return "v3";
    case Arm64Instruction::Operand::Reg::V4: return "v4";
    case Arm64Instruction::Operand::Reg::V5: return "v5";
    case Arm64Instruction::Operand::Reg::V6: return "v6";
    case Arm64Instruction::Operand::Reg::V7: return "v7";
    case Arm64Instruction::Operand::Reg::V8: return "v8";
    case Arm64Instruction::Operand::Reg::V9: return "v9";
    case Arm64Instruction::Operand::Reg::V10: return "v10";
    case Arm64Instruction::Operand::Reg::V11: return "v11";
    case Arm64Instruction::Operand::Reg::V12: return "v12";
    case Arm64Instruction::Operand::Reg::V13: return "v13";
    case Arm64Instruction::Operand::Reg::V14: return "v14";
    case Arm64Instruction::Operand::Reg::V15: return "v15";
    case Arm64Instruction::Operand::Reg::V16: return "v16";
    case Arm64Instruction::Operand::Reg::V17: return "v17";
    case Arm64Instruction::Operand::Reg::V18: return "v18";
    case Arm64Instruction::Operand::Reg::V19: return "v19";
    case Arm64Instruction::Operand::Reg::V20: return "v20";
    case Arm64Instruction::Operand::Reg::V21: return "v21";
    case Arm64Instruction::Operand::Reg::V22: return "v22";
    case Arm64Instruction::Operand::Reg::V23: return "v23";
    case Arm64Instruction::Operand::Reg::V24: return "v24";
    case Arm64Instruction::Operand::Reg::V25: return "v25";
    case Arm64Instruction::Operand::Reg::V26: return "v26";
    case Arm64Instruction::Operand::Reg::V27: return "v27";
    case Arm64Instruction::Operand::Reg::V28: return "v28";
    case Arm64Instruction::Operand::Reg::V29: return "v29";
    case Arm64Instruction::Operand::Reg::V30: return "v30";
    case Arm64Instruction::Operand::Reg::V31: return "v31";
    case Arm64Instruction::Operand::Reg::WSP: return "wsp";
    case Arm64Instruction::Operand::Reg::SP: return "sp";
    case Arm64Instruction::Operand::Reg::B0: return "b0";
    case Arm64Instruction::Operand::Reg::B1: return "b1";
    case Arm64Instruction::Operand::Reg::B2: return "b2";
    case Arm64Instruction::Operand::Reg::B3: return "b3";
    case Arm64Instruction::Operand::Reg::B4: return "b4";
    case Arm64Instruction::Operand::Reg::B5: return "b5";
    case Arm64Instruction::Operand::Reg::B6: return "b6";
    case Arm64Instruction::Operand::Reg::B7: return "b7";
    case Arm64Instruction::Operand::Reg::B8: return "b8";
    case Arm64Instruction::Operand::Reg::B9: return "b9";
    case Arm64Instruction::Operand::Reg::B10: return "b10";
    case Arm64Instruction::Operand::Reg::B11: return "b11";
    case Arm64Instruction::Operand::Reg::B12: return "b12";
    case Arm64Instruction::Operand::Reg::B13: return "b13";
    case Arm64Instruction::Operand::Reg::B14: return "b14";
    case Arm64Instruction::Operand::Reg::B15: return "b15";
    case Arm64Instruction::Operand::Reg::B16: return "b16";
    case Arm64Instruction::Operand::Reg::B17: return "b17";
    case Arm64Instruction::Operand::Reg::B18: return "b18";
    case Arm64Instruction::Operand::Reg::B19: return "b19";
    case Arm64Instruction::Operand::Reg::B20: return "b20";
    case Arm64Instruction::Operand::Reg::B21: return "b21";
    case Arm64Instruction::Operand::Reg::B22: return "b22";
    case Arm64Instruction::Operand::Reg::B23: return "b23";
    case Arm64Instruction::Operand::Reg::B24: return "b24";
    case Arm64Instruction::Operand::Reg::B25: return "b25";
    case Arm64Instruction::Operand::Reg::B26: return "b26";
    case Arm64Instruction::Operand::Reg::B27: return "b27";
    case Arm64Instruction::Operand::Reg::B28: return "b28";
    case Arm64Instruction::Operand::Reg::B29: return "b29";
    case Arm64Instruction::Operand::Reg::B30: return "b30";
    case Arm64Instruction::Operand::Reg::B31: return "b31";
    case Arm64Instruction::Operand::Reg::H0: return "h0";
    case Arm64Instruction::Operand::Reg::H1: return "h1";
    case Arm64Instruction::Operand::Reg::H2: return "h2";
    case Arm64Instruction::Operand::Reg::H3: return "h3";
    case Arm64Instruction::Operand::Reg::H4: return "h4";
    case Arm64Instruction::Operand::Reg::H5: return "h5";
    case Arm64Instruction::Operand::Reg::H6: return "h6";
    case Arm64Instruction::Operand::Reg::H7: return "h7";
    case Arm64Instruction::Operand::Reg::H8: return "h8";
    case Arm64Instruction::Operand::Reg::H9: return "h9";
    case Arm64Instruction::Operand::Reg::H10: return "h10";
    case Arm64Instruction::Operand::Reg::H11: return "h11";
    case Arm64Instruction::Operand::Reg::H12: return "h12";
    case Arm64Instruction::Operand::Reg::H13: return "h13";
    case Arm64Instruction::Operand::Reg::H14: return "h14";
    case Arm64Instruction::Operand::Reg::H15: return "h15";
    case Arm64Instruction::Operand::Reg::H16: return "h16";
    case Arm64Instruction::Operand::Reg::H17: return "h17";
    case Arm64Instruction::Operand::Reg::H18: return "h18";
    case Arm64Instruction::Operand::Reg::H19: return "h19";
    case Arm64Instruction::Operand::Reg::H20: return "h20";
    case Arm64Instruction::Operand::Reg::H21: return "h21";
    case Arm64Instruction::Operand::Reg::H22: return "h22";
    case Arm64Instruction::Operand::Reg::H23: return "h23";
    case Arm64Instruction::Operand::Reg::H24: return "h24";
    case Arm64Instruction::Operand::Reg::H25: return "h25";
    case Arm64Instruction::Operand::Reg::H26: return "h26";
    case Arm64Instruction::Operand::Reg::H27: return "h27";
    case Arm64Instruction::Operand::Reg::H28: return "h28";
    case Arm64Instruction::Operand::Reg::H29: return "h29";
    case Arm64Instruction::Operand::Reg::H30: return "h30";
    case Arm64Instruction::Operand::Reg::H31: return "h31";
    case Arm64Instruction::Operand::Reg::S0: return "s0";
    case Arm64Instruction::Operand::Reg::S1: return "s1";
    case Arm64Instruction::Operand::Reg::S2: return "s2";
    case Arm64Instruction::Operand::Reg::S3: return "s3";
    case Arm64Instruction::Operand::Reg::S4: return "s4";
    case Arm64Instruction::Operand::Reg::S5: return "s5";
    case Arm64Instruction::Operand::Reg::S6: return "s6";
    case Arm64Instruction::Operand::Reg::S7: return "s7";
    case Arm64Instruction::Operand::Reg::S8: return "s8";
    case Arm64Instruction::Operand::Reg::S9: return "s9";
    case Arm64Instruction::Operand::Reg::S10: return "s10";
    case Arm64Instruction::Operand::Reg::S11: return "s11";
    case Arm64Instruction::Operand::Reg::S12: return "s12";
    case Arm64Instruction::Operand::Reg::S13: return "s13";
    case Arm64Instruction::Operand::Reg::S14: return "s14";
    case Arm64Instruction::Operand::Reg::S15: return "s15";
    case Arm64Instruction::Operand::Reg::S16: return "s16";
    case Arm64Instruction::Operand::Reg::S17: return "s17";
    case Arm64Instruction::Operand::Reg::S18: return "s18";
    case Arm64Instruction::Operand::Reg::S19: return "s19";
    case Arm64Instruction::Operand::Reg::S20: return "s20";
    case Arm64Instruction::Operand::Reg::S21: return "s21";
    case Arm64Instruction::Operand::Reg::S22: return "s22";
    case Arm64Instruction::Operand::Reg::S23: return "s23";
    case Arm64Instruction::Operand::Reg::S24: return "s24";
    case Arm64Instruction::Operand::Reg::S25: return "s25";
    case Arm64Instruction::Operand::Reg::S26: return "s26";
    case Arm64Instruction::Operand::Reg::S27: return "s27";
    case Arm64Instruction::Operand::Reg::S28: return "s28";
    case Arm64Instruction::Operand::Reg::S29: return "s29";
    case Arm64Instruction::Operand::Reg::S30: return "s30";
    case Arm64Instruction::Operand::Reg::S31: return "s31";
    case Arm64Instruction::Operand::Reg::D0: return "d0";
    case Arm64Instruction::Operand::Reg::D1: return "d1";
    case Arm64Instruction::Operand::Reg::D2: return "d2";
    case Arm64Instruction::Operand::Reg::D3: return "d3";
    case Arm64Instruction::Operand::Reg::D4: return "d4";
    case Arm64Instruction::Operand::Reg::D5: return "d5";
    case Arm64Instruction::Operand::Reg::D6: return "d6";
    case Arm64Instruction::Operand::Reg::D7: return "d7";
    case Arm64Instruction::Operand::Reg::D8: return "d8";
    case Arm64Instruction::Operand::Reg::D9: return "d9";
    case Arm64Instruction::Operand::Reg::D10: return "d10";
    case Arm64Instruction::Operand::Reg::D11: return "d11";
    case Arm64Instruction::Operand::Reg::D12: return "d12";
    case Arm64Instruction::Operand::Reg::D13: return "d13";
    case Arm64Instruction::Operand::Reg::D14: return "d14";
    case Arm64Instruction::Operand::Reg::D15: return "d15";
    case Arm64Instruction::Operand::Reg::D16: return "d16";
    case Arm64Instruction::Operand::Reg::D17: return "d17";
    case Arm64Instruction::Operand::Reg::D18: return "d18";
    case Arm64Instruction::Operand::Reg::D19: return "d19";
    case Arm64Instruction::Operand::Reg::D20: return "d20";
    case Arm64Instruction::Operand::Reg::D21: return "d21";
    case Arm64Instruction::Operand::Reg::D22: return "d22";
    case Arm64Instruction::Operand::Reg::D23: return "d23";
    case Arm64Instruction::Operand::Reg::D24: return "d24";
    case Arm64Instruction::Operand::Reg::D25: return "d25";
    case Arm64Instruction::Operand::Reg::D26: return "d26";
    case Arm64Instruction::Operand::Reg::D27: return "d27";
    case Arm64Instruction::Operand::Reg::D28: return "d28";
    case Arm64Instruction::Operand::Reg::D29: return "d29";
    case Arm64Instruction::Operand::Reg::D30: return "d30";
    case Arm64Instruction::Operand::Reg::D31: return "d31";
    case Arm64Instruction::Operand::Reg::Q0: return "q0";
    case Arm64Instruction::Operand::Reg::Q1: return "q1";
    case Arm64Instruction::Operand::Reg::Q2: return "q2";
    case Arm64Instruction::Operand::Reg::Q3: return "q3";
    case Arm64Instruction::Operand::Reg::Q4: return "q4";
    case Arm64Instruction::Operand::Reg::Q5: return "q5";
    case Arm64Instruction::Operand::Reg::Q6: return "q6";
    case Arm64Instruction::Operand::Reg::Q7: return "q7";
    case Arm64Instruction::Operand::Reg::Q8: return "q8";
    case Arm64Instruction::Operand::Reg::Q9: return "q9";
    case Arm64Instruction::Operand::Reg::Q10: return "q10";
    case Arm64Instruction::Operand::Reg::Q11: return "q11";
    case Arm64Instruction::Operand::Reg::Q12: return "q12";
    case Arm64Instruction::Operand::Reg::Q13: return "q13";
    case Arm64Instruction::Operand::Reg::Q14: return "q14";
    case Arm64Instruction::Operand::Reg::Q15: return "q15";
    case Arm64Instruction::Operand::Reg::Q16: return "q16";
    case Arm64Instruction::Operand::Reg::Q17: return "q17";
    case Arm64Instruction::Operand::Reg::Q18: return "q18";
    case Arm64Instruction::Operand::Reg::Q19: return "q19";
    case Arm64Instruction::Operand::Reg::Q20: return "q20";
    case Arm64Instruction::Operand::Reg::Q21: return "q21";
    case Arm64Instruction::Operand::Reg::Q22: return "q22";
    case Arm64Instruction::Operand::Reg::Q23: return "q23";
    case Arm64Instruction::Operand::Reg::Q24: return "q24";
    case Arm64Instruction::Operand::Reg::Q25: return "q25";
    case Arm64Instruction::Operand::Reg::Q26: return "q26";
    case Arm64Instruction::Operand::Reg::Q27: return "q27";
    case Arm64Instruction::Operand::Reg::Q28: return "q28";
    case Arm64Instruction::Operand::Reg::Q29: return "q29";
    case Arm64Instruction::Operand::Reg::Q30: return "q30";
    case Arm64Instruction::Operand::Reg::Q31: return "q31";
    case Arm64Instruction::Operand::Reg::PC: return "pc";
    case Arm64Instruction::Operand::Reg::TPIDR_EL0: return "tpidr_el0";
    case Arm64Instruction::Operand::Reg::TPIDRRO_EL0: return "tpidrro_el0";
    case Arm64Instruction::Operand::Reg::INVALID: break;
    }
    return "Unknown";
}

const char * ARM64ShiftName(Arm64Instruction::Operand::Shift Shift)
{
    switch (Shift)
    {
    case Arm64Instruction::Operand::Shift::LSL: return "lsl";
    case Arm64Instruction::Operand::Shift::LSR: return "lsr";
    case Arm64Instruction::Operand::Shift::ASR: return "asr";
    case Arm64Instruction::Operand::Shift::ROR: return "ror";
    case Arm64Instruction::Operand::Shift::MSL: return "msl";
    case Arm64Instruction::Operand::Shift::Invalid: break;
    }
    return "Unknown";
}

const char * ARM64ConditionCodeName(Arm64Instruction::Operand::ConditionCode Code)
{
    switch (Code)
    {
    case Arm64Instruction::Operand::ConditionCode::EQ: return "eq";
    case Arm64Instruction::Operand::ConditionCode::NE: return "ne";
    case Arm64Instruction::Operand::ConditionCode::HS: return "hs";
    case Arm64Instruction::Operand::ConditionCode::LO: return "lo";
    case Arm64Instruction::Operand::ConditionCode::MI: return "mi";
    case Arm64Instruction::Operand::ConditionCode::PL: return "pl";
    case Arm64Instruction::Operand::ConditionCode::VS: return "vs";
    case Arm64Instruction::Operand::ConditionCode::VC: return "vc";
    case Arm64Instruction::Operand::ConditionCode::HI: return "hi";
    case Arm64Instruction::Operand::ConditionCode::LS: return "ls";
    case Arm64Instruction::Operand::ConditionCode::GE: return "ge";
    case Arm64Instruction::Operand::ConditionCode::LT: return "lt";
    case Arm64Instruction::Operand::ConditionCode::GT: return "gt";
    case Arm64Instruction::Operand::ConditionCode::LE: return "le";
    case Arm64Instruction::Operand::ConditionCode::AL: return "al";
    case Arm64Instruction::Operand::ConditionCode::NV: return "nv";
    case Arm64Instruction::Operand::ConditionCode::INVALID: break;
    }
    return "Unknown";
}

const char * ARM64SysRegName(Arm64Instruction::InstructType InstructType, Arm64Instruction::Operand::SysReg Reg)
{
    typedef struct
    {
        const char * Name;
        Arm64Instruction::Operand::SysReg Reg;
    } OperandSysRegNameMap;

    static const OperandSysRegNameMap SysRegPairs[] = {
        {"pan", Arm64Instruction::Operand::SysReg::PAN},
        {"uao", Arm64Instruction::Operand::SysReg::UAO},
        {"osdtrrx_el1", Arm64Instruction::Operand::SysReg::OSDTRRX_EL1},
        {"osdtrtx_el1", Arm64Instruction::Operand::SysReg::OSDTRTX_EL1},
        {"teecr32_el1", Arm64Instruction::Operand::SysReg::TEECR32_EL1},
        {"mdccint_el1", Arm64Instruction::Operand::SysReg::MDCCINT_EL1},
        {"mdscr_el1", Arm64Instruction::Operand::SysReg::MDSCR_EL1},
        {"dbgdtr_el0", Arm64Instruction::Operand::SysReg::DBGDTR_EL0},
        {"oseccr_el1", Arm64Instruction::Operand::SysReg::OSECCR_EL1},
        {"dbgvcr32_el2", Arm64Instruction::Operand::SysReg::DBGVCR32_EL2},
        {"dbgbvr0_el1", Arm64Instruction::Operand::SysReg::DBGBVR0_EL1},
        {"dbgbvr1_el1", Arm64Instruction::Operand::SysReg::DBGBVR1_EL1},
        {"dbgbvr2_el1", Arm64Instruction::Operand::SysReg::DBGBVR2_EL1},
        {"dbgbvr3_el1", Arm64Instruction::Operand::SysReg::DBGBVR3_EL1},
        {"dbgbvr4_el1", Arm64Instruction::Operand::SysReg::DBGBVR4_EL1},
        {"dbgbvr5_el1", Arm64Instruction::Operand::SysReg::DBGBVR5_EL1},
        {"dbgbvr6_el1", Arm64Instruction::Operand::SysReg::DBGBVR6_EL1},
        {"dbgbvr7_el1", Arm64Instruction::Operand::SysReg::DBGBVR7_EL1},
        {"dbgbvr8_el1", Arm64Instruction::Operand::SysReg::DBGBVR8_EL1},
        {"dbgbvr9_el1", Arm64Instruction::Operand::SysReg::DBGBVR9_EL1},
        {"dbgbvr10_el1", Arm64Instruction::Operand::SysReg::DBGBVR10_EL1},
        {"dbgbvr11_el1", Arm64Instruction::Operand::SysReg::DBGBVR11_EL1},
        {"dbgbvr12_el1", Arm64Instruction::Operand::SysReg::DBGBVR12_EL1},
        {"dbgbvr13_el1", Arm64Instruction::Operand::SysReg::DBGBVR13_EL1},
        {"dbgbvr14_el1", Arm64Instruction::Operand::SysReg::DBGBVR14_EL1},
        {"dbgbvr15_el1", Arm64Instruction::Operand::SysReg::DBGBVR15_EL1},
        {"dbgbcr0_el1", Arm64Instruction::Operand::SysReg::DBGBCR0_EL1},
        {"dbgbcr1_el1", Arm64Instruction::Operand::SysReg::DBGBCR1_EL1},
        {"dbgbcr2_el1", Arm64Instruction::Operand::SysReg::DBGBCR2_EL1},
        {"dbgbcr3_el1", Arm64Instruction::Operand::SysReg::DBGBCR3_EL1},
        {"dbgbcr4_el1", Arm64Instruction::Operand::SysReg::DBGBCR4_EL1},
        {"dbgbcr5_el1", Arm64Instruction::Operand::SysReg::DBGBCR5_EL1},
        {"dbgbcr6_el1", Arm64Instruction::Operand::SysReg::DBGBCR6_EL1},
        {"dbgbcr7_el1", Arm64Instruction::Operand::SysReg::DBGBCR7_EL1},
        {"dbgbcr8_el1", Arm64Instruction::Operand::SysReg::DBGBCR8_EL1},
        {"dbgbcr9_el1", Arm64Instruction::Operand::SysReg::DBGBCR9_EL1},
        {"dbgbcr10_el1", Arm64Instruction::Operand::SysReg::DBGBCR10_EL1},
        {"dbgbcr11_el1", Arm64Instruction::Operand::SysReg::DBGBCR11_EL1},
        {"dbgbcr12_el1", Arm64Instruction::Operand::SysReg::DBGBCR12_EL1},
        {"dbgbcr13_el1", Arm64Instruction::Operand::SysReg::DBGBCR13_EL1},
        {"dbgbcr14_el1", Arm64Instruction::Operand::SysReg::DBGBCR14_EL1},
        {"dbgbcr15_el1", Arm64Instruction::Operand::SysReg::DBGBCR15_EL1},
        {"dbgwvr0_el1", Arm64Instruction::Operand::SysReg::DBGWVR0_EL1},
        {"dbgwvr1_el1", Arm64Instruction::Operand::SysReg::DBGWVR1_EL1},
        {"dbgwvr2_el1", Arm64Instruction::Operand::SysReg::DBGWVR2_EL1},
        {"dbgwvr3_el1", Arm64Instruction::Operand::SysReg::DBGWVR3_EL1},
        {"dbgwvr4_el1", Arm64Instruction::Operand::SysReg::DBGWVR4_EL1},
        {"dbgwvr5_el1", Arm64Instruction::Operand::SysReg::DBGWVR5_EL1},
        {"dbgwvr6_el1", Arm64Instruction::Operand::SysReg::DBGWVR6_EL1},
        {"dbgwvr7_el1", Arm64Instruction::Operand::SysReg::DBGWVR7_EL1},
        {"dbgwvr8_el1", Arm64Instruction::Operand::SysReg::DBGWVR8_EL1},
        {"dbgwvr9_el1", Arm64Instruction::Operand::SysReg::DBGWVR9_EL1},
        {"dbgwvr10_el1", Arm64Instruction::Operand::SysReg::DBGWVR10_EL1},
        {"dbgwvr11_el1", Arm64Instruction::Operand::SysReg::DBGWVR11_EL1},
        {"dbgwvr12_el1", Arm64Instruction::Operand::SysReg::DBGWVR12_EL1},
        {"dbgwvr13_el1", Arm64Instruction::Operand::SysReg::DBGWVR13_EL1},
        {"dbgwvr14_el1", Arm64Instruction::Operand::SysReg::DBGWVR14_EL1},
        {"dbgwvr15_el1", Arm64Instruction::Operand::SysReg::DBGWVR15_EL1},
        {"dbgwcr0_el1", Arm64Instruction::Operand::SysReg::DBGWCR0_EL1},
        {"dbgwcr1_el1", Arm64Instruction::Operand::SysReg::DBGWCR1_EL1},
        {"dbgwcr2_el1", Arm64Instruction::Operand::SysReg::DBGWCR2_EL1},
        {"dbgwcr3_el1", Arm64Instruction::Operand::SysReg::DBGWCR3_EL1},
        {"dbgwcr4_el1", Arm64Instruction::Operand::SysReg::DBGWCR4_EL1},
        {"dbgwcr5_el1", Arm64Instruction::Operand::SysReg::DBGWCR5_EL1},
        {"dbgwcr6_el1", Arm64Instruction::Operand::SysReg::DBGWCR6_EL1},
        {"dbgwcr7_el1", Arm64Instruction::Operand::SysReg::DBGWCR7_EL1},
        {"dbgwcr8_el1", Arm64Instruction::Operand::SysReg::DBGWCR8_EL1},
        {"dbgwcr9_el1", Arm64Instruction::Operand::SysReg::DBGWCR9_EL1},
        {"dbgwcr10_el1", Arm64Instruction::Operand::SysReg::DBGWCR10_EL1},
        {"dbgwcr11_el1", Arm64Instruction::Operand::SysReg::DBGWCR11_EL1},
        {"dbgwcr12_el1", Arm64Instruction::Operand::SysReg::DBGWCR12_EL1},
        {"dbgwcr13_el1", Arm64Instruction::Operand::SysReg::DBGWCR13_EL1},
        {"dbgwcr14_el1", Arm64Instruction::Operand::SysReg::DBGWCR14_EL1},
        {"dbgwcr15_el1", Arm64Instruction::Operand::SysReg::DBGWCR15_EL1},
        {"teehbr32_el1", Arm64Instruction::Operand::SysReg::TEEHBR32_EL1},
        {"osdlr_el1", Arm64Instruction::Operand::SysReg::OSDLR_EL1},
        {"dbgprcr_el1", Arm64Instruction::Operand::SysReg::DBGPRCR_EL1},
        {"dbgclaimset_el1", Arm64Instruction::Operand::SysReg::DBGCLAIMSET_EL1},
        {"dbgclaimclr_el1", Arm64Instruction::Operand::SysReg::DBGCLAIMCLR_EL1},
        {"csselr_el1", Arm64Instruction::Operand::SysReg::CSSELR_EL1},
        {"vpidr_el2", Arm64Instruction::Operand::SysReg::VPIDR_EL2},
        {"vmpidr_el2", Arm64Instruction::Operand::SysReg::VMPIDR_EL2},
        {"sctlr_el1", Arm64Instruction::Operand::SysReg::SCTLR_EL1},
        {"sctlr_el12", Arm64Instruction::Operand::SysReg::SCTLR_EL12},
        {"sctlr_el2", Arm64Instruction::Operand::SysReg::SCTLR_EL2},
        {"sctlr_el3", Arm64Instruction::Operand::SysReg::SCTLR_EL3},
        {"actlr_el1", Arm64Instruction::Operand::SysReg::ACTLR_EL1},
        {"actlr_el2", Arm64Instruction::Operand::SysReg::ACTLR_EL2},
        {"actlr_el3", Arm64Instruction::Operand::SysReg::ACTLR_EL3},
        {"cpacr_el1", Arm64Instruction::Operand::SysReg::CPACR_EL1},
        {"cpacr_el12", Arm64Instruction::Operand::SysReg::CPACR_EL12},
        {"hcr_el2", Arm64Instruction::Operand::SysReg::HCR_EL2},
        {"scr_el3", Arm64Instruction::Operand::SysReg::SCR_EL3},
        {"mdcr_el2", Arm64Instruction::Operand::SysReg::MDCR_EL2},
        {"sder32_el3", Arm64Instruction::Operand::SysReg::SDER32_EL3},
        {"cptr_el2", Arm64Instruction::Operand::SysReg::CPTR_EL2},
        {"cptr_el3", Arm64Instruction::Operand::SysReg::CPTR_EL3},
        {"hstr_el2", Arm64Instruction::Operand::SysReg::HSTR_EL2},
        {"hacr_el2", Arm64Instruction::Operand::SysReg::HACR_EL2},
        {"mdcr_el3", Arm64Instruction::Operand::SysReg::MDCR_EL3},
        {"ttbr0_el1", Arm64Instruction::Operand::SysReg::TTBR0_EL1},
        {"ttbr0_el12", Arm64Instruction::Operand::SysReg::TTBR0_EL12},
        {"ttbr0_el2", Arm64Instruction::Operand::SysReg::TTBR0_EL2},
        {"ttbr0_el3", Arm64Instruction::Operand::SysReg::TTBR0_EL3},
        {"ttbr1_el1", Arm64Instruction::Operand::SysReg::TTBR1_EL1},
        {"ttbr1_el12", Arm64Instruction::Operand::SysReg::TTBR1_EL12},
        {"ttbr1_el2", Arm64Instruction::Operand::SysReg::TTBR1_EL2},
        {"tcr_el1", Arm64Instruction::Operand::SysReg::TCR_EL1},
        {"tcr_el12", Arm64Instruction::Operand::SysReg::TCR_EL12},
        {"tcr_el2", Arm64Instruction::Operand::SysReg::TCR_EL2},
        {"tcr_el3", Arm64Instruction::Operand::SysReg::TCR_EL3},
        {"vttbr_el2", Arm64Instruction::Operand::SysReg::VTTBR_EL2},
        {"vtcr_el2", Arm64Instruction::Operand::SysReg::VTCR_EL2},
        {"dacr32_el2", Arm64Instruction::Operand::SysReg::DACR32_EL2},
        {"spsr_el1", Arm64Instruction::Operand::SysReg::SPSR_EL1},
        {"spsr_el12", Arm64Instruction::Operand::SysReg::SPSR_EL12},
        {"spsr_el2", Arm64Instruction::Operand::SysReg::SPSR_EL2},
        {"spsr_el3", Arm64Instruction::Operand::SysReg::SPSR_EL3},
        {"elr_el1", Arm64Instruction::Operand::SysReg::ELR_EL1},
        {"elr_el12", Arm64Instruction::Operand::SysReg::ELR_EL12},
        {"elr_el2", Arm64Instruction::Operand::SysReg::ELR_EL2},
        {"elr_el3", Arm64Instruction::Operand::SysReg::ELR_EL3},
        {"sp_el0", Arm64Instruction::Operand::SysReg::SP_EL0},
        {"sp_el1", Arm64Instruction::Operand::SysReg::SP_EL1},
        {"sp_el2", Arm64Instruction::Operand::SysReg::SP_EL2},
        {"spsel", Arm64Instruction::Operand::SysReg::SPSel},
        {"nzcv", Arm64Instruction::Operand::SysReg::NZCV},
        {"daif", Arm64Instruction::Operand::SysReg::DAIF},
        {"currentel", Arm64Instruction::Operand::SysReg::CurrentEL},
        {"spsr_irq", Arm64Instruction::Operand::SysReg::SPSR_irq},
        {"spsr_abt", Arm64Instruction::Operand::SysReg::SPSR_abt},
        {"spsr_und", Arm64Instruction::Operand::SysReg::SPSR_und},
        {"spsr_fiq", Arm64Instruction::Operand::SysReg::SPSR_fiq},
        {"fpcr", Arm64Instruction::Operand::SysReg::FPCR},
        {"fpsr", Arm64Instruction::Operand::SysReg::FPSR},
        {"dspsr_el0", Arm64Instruction::Operand::SysReg::DSPSR_EL0},
        {"dlr_el0", Arm64Instruction::Operand::SysReg::DLR_EL0},
        {"ifsr32_el2", Arm64Instruction::Operand::SysReg::IFSR32_EL2},
        {"afsr0_el1", Arm64Instruction::Operand::SysReg::AFSR0_EL1},
        {"afsr0_el12", Arm64Instruction::Operand::SysReg::AFSR0_EL12},
        {"afsr0_el2", Arm64Instruction::Operand::SysReg::AFSR0_EL2},
        {"afsr0_el3", Arm64Instruction::Operand::SysReg::AFSR0_EL3},
        {"afsr1_el1", Arm64Instruction::Operand::SysReg::AFSR1_EL1},
        {"afsr1_el12", Arm64Instruction::Operand::SysReg::AFSR1_EL12},
        {"afsr1_el2", Arm64Instruction::Operand::SysReg::AFSR1_EL2},
        {"afsr1_el3", Arm64Instruction::Operand::SysReg::AFSR1_EL3},
        {"esr_el1", Arm64Instruction::Operand::SysReg::ESR_EL1},
        {"esr_el12", Arm64Instruction::Operand::SysReg::ESR_EL12},
        {"esr_el2", Arm64Instruction::Operand::SysReg::ESR_EL2},
        {"esr_el3", Arm64Instruction::Operand::SysReg::ESR_EL3},
        {"fpexc32_el2", Arm64Instruction::Operand::SysReg::FPEXC32_EL2},
        {"far_el1", Arm64Instruction::Operand::SysReg::FAR_EL1},
        {"far_el12", Arm64Instruction::Operand::SysReg::FAR_EL12},
        {"far_el2", Arm64Instruction::Operand::SysReg::FAR_EL2},
        {"far_el3", Arm64Instruction::Operand::SysReg::FAR_EL3},
        {"hpfar_el2", Arm64Instruction::Operand::SysReg::HPFAR_EL2},
        {"par_el1", Arm64Instruction::Operand::SysReg::PAR_EL1},
        {"pmcr_el0", Arm64Instruction::Operand::SysReg::PMCR_EL0},
        {"pmcntenset_el0", Arm64Instruction::Operand::SysReg::PMCNTENSET_EL0},
        {"pmcntenclr_el0", Arm64Instruction::Operand::SysReg::PMCNTENCLR_EL0},
        {"pmovsclr_el0", Arm64Instruction::Operand::SysReg::PMOVSCLR_EL0},
        {"pmselr_el0", Arm64Instruction::Operand::SysReg::PMSELR_EL0},
        {"pmccntr_el0", Arm64Instruction::Operand::SysReg::PMCCNTR_EL0},
        {"pmxevtyper_el0", Arm64Instruction::Operand::SysReg::PMXEVTYPER_EL0},
        {"pmxevcntr_el0", Arm64Instruction::Operand::SysReg::PMXEVCNTR_EL0},
        {"pmuserenr_el0", Arm64Instruction::Operand::SysReg::PMUSERENR_EL0},
        {"pmintenset_el1", Arm64Instruction::Operand::SysReg::PMINTENSET_EL1},
        {"pmintenclr_el1", Arm64Instruction::Operand::SysReg::PMINTENCLR_EL1},
        {"pmovsset_el0", Arm64Instruction::Operand::SysReg::PMOVSSET_EL0},
        {"mair_el1", Arm64Instruction::Operand::SysReg::MAIR_EL1},
        {"mair_el12", Arm64Instruction::Operand::SysReg::MAIR_EL12},
        {"mair_el2", Arm64Instruction::Operand::SysReg::MAIR_EL2},
        {"mair_el3", Arm64Instruction::Operand::SysReg::MAIR_EL3},
        {"amair_el1", Arm64Instruction::Operand::SysReg::AMAIR_EL1},
        {"amair_el12", Arm64Instruction::Operand::SysReg::AMAIR_EL12},
        {"amair_el2", Arm64Instruction::Operand::SysReg::AMAIR_EL2},
        {"amair_el3", Arm64Instruction::Operand::SysReg::AMAIR_EL3},
        {"vbar_el1", Arm64Instruction::Operand::SysReg::VBAR_EL1},
        {"vbar_el12", Arm64Instruction::Operand::SysReg::VBAR_EL12},
        {"vbar_el2", Arm64Instruction::Operand::SysReg::VBAR_EL2},
        {"vbar_el3", Arm64Instruction::Operand::SysReg::VBAR_EL3},
        {"rmr_el1", Arm64Instruction::Operand::SysReg::RMR_EL1},
        {"rmr_el2", Arm64Instruction::Operand::SysReg::RMR_EL2},
        {"rmr_el3", Arm64Instruction::Operand::SysReg::RMR_EL3},
        {"contextidr_el1", Arm64Instruction::Operand::SysReg::CONTEXTIDR_EL1},
        {"contextidr_el12", Arm64Instruction::Operand::SysReg::CONTEXTIDR_EL12},
        {"contextidr_el2", Arm64Instruction::Operand::SysReg::CONTEXTIDR_EL2},
        {"tpidr_el0", Arm64Instruction::Operand::SysReg::TPIDR_EL0},
        {"tpidr_el2", Arm64Instruction::Operand::SysReg::TPIDR_EL2},
        {"tpidr_el3", Arm64Instruction::Operand::SysReg::TPIDR_EL3},
        {"tpidrro_el0", Arm64Instruction::Operand::SysReg::TPIDRRO_EL0},
        {"tpidr_el1", Arm64Instruction::Operand::SysReg::TPIDR_EL1},
        {"cntfrq_el0", Arm64Instruction::Operand::SysReg::CNTFRQ_EL0},
        {"cntvoff_el2", Arm64Instruction::Operand::SysReg::CNTVOFF_EL2},
        {"cntkctl_el1", Arm64Instruction::Operand::SysReg::CNTKCTL_EL1},
        {"cntkctl_el12", Arm64Instruction::Operand::SysReg::CNTKCTL_EL12},
        {"cnthctl_el2", Arm64Instruction::Operand::SysReg::CNTHCTL_EL2},
        {"cntp_tval_el0", Arm64Instruction::Operand::SysReg::CNTP_TVAL_EL0},
        {"cntp_tval_el02", Arm64Instruction::Operand::SysReg::CNTP_TVAL_EL02},
        {"cnthp_tval_el2", Arm64Instruction::Operand::SysReg::CNTHP_TVAL_EL2},
        {"cntps_tval_el1", Arm64Instruction::Operand::SysReg::CNTPS_TVAL_EL1},
        {"cntp_ctl_el0", Arm64Instruction::Operand::SysReg::CNTP_CTL_EL0},
        {"cnthp_ctl_el2", Arm64Instruction::Operand::SysReg::CNTHP_CTL_EL2},
        {"cnthv_ctl_el2", Arm64Instruction::Operand::SysReg::CNTHVCTL_EL2},
        {"cnthv_cval_el2", Arm64Instruction::Operand::SysReg::CNTHV_CVAL_EL2},
        {"cnthv_tval_el2", Arm64Instruction::Operand::SysReg::CNTHV_TVAL_EL2},
        {"cntps_ctl_el1", Arm64Instruction::Operand::SysReg::CNTPS_CTL_EL1},
        {"cntp_cval_el0", Arm64Instruction::Operand::SysReg::CNTP_CVAL_EL0},
        {"cntp_cval_el02", Arm64Instruction::Operand::SysReg::CNTP_CVAL_EL02},
        {"cnthp_cval_el2", Arm64Instruction::Operand::SysReg::CNTHP_CVAL_EL2},
        {"cntps_cval_el1", Arm64Instruction::Operand::SysReg::CNTPS_CVAL_EL1},
        {"cntv_tval_el0", Arm64Instruction::Operand::SysReg::CNTV_TVAL_EL0},
        {"cntv_tval_el02", Arm64Instruction::Operand::SysReg::CNTV_TVAL_EL02},
        {"cntv_ctl_el0", Arm64Instruction::Operand::SysReg::CNTV_CTL_EL0},
        {"cntv_ctl_el02", Arm64Instruction::Operand::SysReg::CNTV_CTL_EL02},
        {"cntv_cval_el0", Arm64Instruction::Operand::SysReg::CNTV_CVAL_EL0},
        {"cntv_cval_el02", Arm64Instruction::Operand::SysReg::CNTV_CVAL_EL02},
        {"pmevcntr0_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR0_EL0},
        {"pmevcntr1_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR1_EL0},
        {"pmevcntr2_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR2_EL0},
        {"pmevcntr3_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR3_EL0},
        {"pmevcntr4_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR4_EL0},
        {"pmevcntr5_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR5_EL0},
        {"pmevcntr6_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR6_EL0},
        {"pmevcntr7_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR7_EL0},
        {"pmevcntr8_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR8_EL0},
        {"pmevcntr9_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR9_EL0},
        {"pmevcntr10_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR10_EL0},
        {"pmevcntr11_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR11_EL0},
        {"pmevcntr12_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR12_EL0},
        {"pmevcntr13_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR13_EL0},
        {"pmevcntr14_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR14_EL0},
        {"pmevcntr15_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR15_EL0},
        {"pmevcntr16_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR16_EL0},
        {"pmevcntr17_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR17_EL0},
        {"pmevcntr18_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR18_EL0},
        {"pmevcntr19_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR19_EL0},
        {"pmevcntr20_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR20_EL0},
        {"pmevcntr21_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR21_EL0},
        {"pmevcntr22_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR22_EL0},
        {"pmevcntr23_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR23_EL0},
        {"pmevcntr24_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR24_EL0},
        {"pmevcntr25_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR25_EL0},
        {"pmevcntr26_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR26_EL0},
        {"pmevcntr27_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR27_EL0},
        {"pmevcntr28_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR28_EL0},
        {"pmevcntr29_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR29_EL0},
        {"pmevcntr30_el0", Arm64Instruction::Operand::SysReg::PMEVCNTR30_EL0},
        {"pmccfiltr_el0", Arm64Instruction::Operand::SysReg::PMCCFILTR_EL0},
        {"pmevtyper0_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER0_EL0},
        {"pmevtyper1_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER1_EL0},
        {"pmevtyper2_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER2_EL0},
        {"pmevtyper3_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER3_EL0},
        {"pmevtyper4_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER4_EL0},
        {"pmevtyper5_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER5_EL0},
        {"pmevtyper6_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER6_EL0},
        {"pmevtyper7_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER7_EL0},
        {"pmevtyper8_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER8_EL0},
        {"pmevtyper9_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER9_EL0},
        {"pmevtyper10_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER10_EL0},
        {"pmevtyper11_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER11_EL0},
        {"pmevtyper12_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER12_EL0},
        {"pmevtyper13_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER13_EL0},
        {"pmevtyper14_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER14_EL0},
        {"pmevtyper15_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER15_EL0},
        {"pmevtyper16_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER16_EL0},
        {"pmevtyper17_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER17_EL0},
        {"pmevtyper18_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER18_EL0},
        {"pmevtyper19_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER19_EL0},
        {"pmevtyper20_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER20_EL0},
        {"pmevtyper21_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER21_EL0},
        {"pmevtyper22_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER22_EL0},
        {"pmevtyper23_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER23_EL0},
        {"pmevtyper24_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER24_EL0},
        {"pmevtyper25_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER25_EL0},
        {"pmevtyper26_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER26_EL0},
        {"pmevtyper27_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER27_EL0},
        {"pmevtyper28_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER28_EL0},
        {"pmevtyper29_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER29_EL0},
        {"pmevtyper30_el0", Arm64Instruction::Operand::SysReg::PMEVTYPER30_EL0},
        {"lorc_el1", Arm64Instruction::Operand::SysReg::LORC_EL1},
        {"lorea_el1", Arm64Instruction::Operand::SysReg::LOREA_EL1},
        {"lorn_el1", Arm64Instruction::Operand::SysReg::LORN_EL1},
        {"lorsa_el1", Arm64Instruction::Operand::SysReg::LORSA_EL1},

        {"trcprgctlr", Arm64Instruction::Operand::SysReg::TRCPRGCTLR},
        {"trcprocselr", Arm64Instruction::Operand::SysReg::TRCPROCSELR},
        {"trcconfigr", Arm64Instruction::Operand::SysReg::TRCCONFIGR},
        {"trcauxctlr", Arm64Instruction::Operand::SysReg::TRCAUXCTLR},
        {"trceventctl0r", Arm64Instruction::Operand::SysReg::TRCEVENTCTL0R},
        {"trceventctl1r", Arm64Instruction::Operand::SysReg::TRCEVENTCTL1R},
        {"trcstallctlr", Arm64Instruction::Operand::SysReg::TRCSTALLCTLR},
        {"trctsctlr", Arm64Instruction::Operand::SysReg::TRCTSCTLR},
        {"trcsyncpr", Arm64Instruction::Operand::SysReg::TRCSYNCPR},
        {"trcccctlr", Arm64Instruction::Operand::SysReg::TRCCCCTLR},
        {"trcbbctlr", Arm64Instruction::Operand::SysReg::TRCBBCTLR},
        {"trctraceidr", Arm64Instruction::Operand::SysReg::TRCTRACEIDR},
        {"trcqctlr", Arm64Instruction::Operand::SysReg::TRCQCTLR},
        {"trcvictlr", Arm64Instruction::Operand::SysReg::TRCVICTLR},
        {"trcviiectlr", Arm64Instruction::Operand::SysReg::TRCVIIECTLR},
        {"trcvissctlr", Arm64Instruction::Operand::SysReg::TRCVISSCTLR},
        {"trcvipcssctlr", Arm64Instruction::Operand::SysReg::TRCVIPCSSCTLR},
        {"trcvdctlr", Arm64Instruction::Operand::SysReg::TRCVDCTLR},
        {"trcvdsacctlr", Arm64Instruction::Operand::SysReg::TRCVDSACCTLR},
        {"trcvdarcctlr", Arm64Instruction::Operand::SysReg::TRCVDARCCTLR},
        {"trcseqevr0", Arm64Instruction::Operand::SysReg::TRCSEQEVR0},
        {"trcseqevr1", Arm64Instruction::Operand::SysReg::TRCSEQEVR1},
        {"trcseqevr2", Arm64Instruction::Operand::SysReg::TRCSEQEVR2},
        {"trcseqrstevr", Arm64Instruction::Operand::SysReg::TRCSEQRSTEVR},
        {"trcseqstr", Arm64Instruction::Operand::SysReg::TRCSEQSTR},
        {"trcextinselr", Arm64Instruction::Operand::SysReg::TRCEXTINSELR},
        {"trccntrldvr0", Arm64Instruction::Operand::SysReg::TRCCNTRLDVR0},
        {"trccntrldvr1", Arm64Instruction::Operand::SysReg::TRCCNTRLDVR1},
        {"trccntrldvr2", Arm64Instruction::Operand::SysReg::TRCCNTRLDVR2},
        {"trccntrldvr3", Arm64Instruction::Operand::SysReg::TRCCNTRLDVR3},
        {"trccntctlr0", Arm64Instruction::Operand::SysReg::TRCCNTCTLR0},
        {"trccntctlr1", Arm64Instruction::Operand::SysReg::TRCCNTCTLR1},
        {"trccntctlr2", Arm64Instruction::Operand::SysReg::TRCCNTCTLR2},
        {"trccntctlr3", Arm64Instruction::Operand::SysReg::TRCCNTCTLR3},
        {"trccntvr0", Arm64Instruction::Operand::SysReg::TRCCNTVR0},
        {"trccntvr1", Arm64Instruction::Operand::SysReg::TRCCNTVR1},
        {"trccntvr2", Arm64Instruction::Operand::SysReg::TRCCNTVR2},
        {"trccntvr3", Arm64Instruction::Operand::SysReg::TRCCNTVR3},
        {"trcimspec0", Arm64Instruction::Operand::SysReg::TRCIMSPEC0},
        {"trcimspec1", Arm64Instruction::Operand::SysReg::TRCIMSPEC1},
        {"trcimspec2", Arm64Instruction::Operand::SysReg::TRCIMSPEC2},
        {"trcimspec3", Arm64Instruction::Operand::SysReg::TRCIMSPEC3},
        {"trcimspec4", Arm64Instruction::Operand::SysReg::TRCIMSPEC4},
        {"trcimspec5", Arm64Instruction::Operand::SysReg::TRCIMSPEC5},
        {"trcimspec6", Arm64Instruction::Operand::SysReg::TRCIMSPEC6},
        {"trcimspec7", Arm64Instruction::Operand::SysReg::TRCIMSPEC7},
        {"trcrsctlr2", Arm64Instruction::Operand::SysReg::TRCRSCTLR2},
        {"trcrsctlr3", Arm64Instruction::Operand::SysReg::TRCRSCTLR3},
        {"trcrsctlr4", Arm64Instruction::Operand::SysReg::TRCRSCTLR4},
        {"trcrsctlr5", Arm64Instruction::Operand::SysReg::TRCRSCTLR5},
        {"trcrsctlr6", Arm64Instruction::Operand::SysReg::TRCRSCTLR6},
        {"trcrsctlr7", Arm64Instruction::Operand::SysReg::TRCRSCTLR7},
        {"trcrsctlr8", Arm64Instruction::Operand::SysReg::TRCRSCTLR8},
        {"trcrsctlr9", Arm64Instruction::Operand::SysReg::TRCRSCTLR9},
        {"trcrsctlr10", Arm64Instruction::Operand::SysReg::TRCRSCTLR10},
        {"trcrsctlr11", Arm64Instruction::Operand::SysReg::TRCRSCTLR11},
        {"trcrsctlr12", Arm64Instruction::Operand::SysReg::TRCRSCTLR12},
        {"trcrsctlr13", Arm64Instruction::Operand::SysReg::TRCRSCTLR13},
        {"trcrsctlr14", Arm64Instruction::Operand::SysReg::TRCRSCTLR14},
        {"trcrsctlr15", Arm64Instruction::Operand::SysReg::TRCRSCTLR15},
        {"trcrsctlr16", Arm64Instruction::Operand::SysReg::TRCRSCTLR16},
        {"trcrsctlr17", Arm64Instruction::Operand::SysReg::TRCRSCTLR17},
        {"trcrsctlr18", Arm64Instruction::Operand::SysReg::TRCRSCTLR18},
        {"trcrsctlr19", Arm64Instruction::Operand::SysReg::TRCRSCTLR19},
        {"trcrsctlr20", Arm64Instruction::Operand::SysReg::TRCRSCTLR20},
        {"trcrsctlr21", Arm64Instruction::Operand::SysReg::TRCRSCTLR21},
        {"trcrsctlr22", Arm64Instruction::Operand::SysReg::TRCRSCTLR22},
        {"trcrsctlr23", Arm64Instruction::Operand::SysReg::TRCRSCTLR23},
        {"trcrsctlr24", Arm64Instruction::Operand::SysReg::TRCRSCTLR24},
        {"trcrsctlr25", Arm64Instruction::Operand::SysReg::TRCRSCTLR25},
        {"trcrsctlr26", Arm64Instruction::Operand::SysReg::TRCRSCTLR26},
        {"trcrsctlr27", Arm64Instruction::Operand::SysReg::TRCRSCTLR27},
        {"trcrsctlr28", Arm64Instruction::Operand::SysReg::TRCRSCTLR28},
        {"trcrsctlr29", Arm64Instruction::Operand::SysReg::TRCRSCTLR29},
        {"trcrsctlr30", Arm64Instruction::Operand::SysReg::TRCRSCTLR30},
        {"trcrsctlr31", Arm64Instruction::Operand::SysReg::TRCRSCTLR31},
        {"trcssccr0", Arm64Instruction::Operand::SysReg::TRCSSCCR0},
        {"trcssccr1", Arm64Instruction::Operand::SysReg::TRCSSCCR1},
        {"trcssccr2", Arm64Instruction::Operand::SysReg::TRCSSCCR2},
        {"trcssccr3", Arm64Instruction::Operand::SysReg::TRCSSCCR3},
        {"trcssccr4", Arm64Instruction::Operand::SysReg::TRCSSCCR4},
        {"trcssccr5", Arm64Instruction::Operand::SysReg::TRCSSCCR5},
        {"trcssccr6", Arm64Instruction::Operand::SysReg::TRCSSCCR6},
        {"trcssccr7", Arm64Instruction::Operand::SysReg::TRCSSCCR7},
        {"trcsscsr0", Arm64Instruction::Operand::SysReg::TRCSSCSR0},
        {"trcsscsr1", Arm64Instruction::Operand::SysReg::TRCSSCSR1},
        {"trcsscsr2", Arm64Instruction::Operand::SysReg::TRCSSCSR2},
        {"trcsscsr3", Arm64Instruction::Operand::SysReg::TRCSSCSR3},
        {"trcsscsr4", Arm64Instruction::Operand::SysReg::TRCSSCSR4},
        {"trcsscsr5", Arm64Instruction::Operand::SysReg::TRCSSCSR5},
        {"trcsscsr6", Arm64Instruction::Operand::SysReg::TRCSSCSR6},
        {"trcsscsr7", Arm64Instruction::Operand::SysReg::TRCSSCSR7},
        {"trcsspcicr0", Arm64Instruction::Operand::SysReg::TRCSSPCICR0},
        {"trcsspcicr1", Arm64Instruction::Operand::SysReg::TRCSSPCICR1},
        {"trcsspcicr2", Arm64Instruction::Operand::SysReg::TRCSSPCICR2},
        {"trcsspcicr3", Arm64Instruction::Operand::SysReg::TRCSSPCICR3},
        {"trcsspcicr4", Arm64Instruction::Operand::SysReg::TRCSSPCICR4},
        {"trcsspcicr5", Arm64Instruction::Operand::SysReg::TRCSSPCICR5},
        {"trcsspcicr6", Arm64Instruction::Operand::SysReg::TRCSSPCICR6},
        {"trcsspcicr7", Arm64Instruction::Operand::SysReg::TRCSSPCICR7},
        {"trcpdcr", Arm64Instruction::Operand::SysReg::TRCPDCR},
        {"trcacvr0", Arm64Instruction::Operand::SysReg::TRCACVR0},
        {"trcacvr1", Arm64Instruction::Operand::SysReg::TRCACVR1},
        {"trcacvr2", Arm64Instruction::Operand::SysReg::TRCACVR2},
        {"trcacvr3", Arm64Instruction::Operand::SysReg::TRCACVR3},
        {"trcacvr4", Arm64Instruction::Operand::SysReg::TRCACVR4},
        {"trcacvr5", Arm64Instruction::Operand::SysReg::TRCACVR5},
        {"trcacvr6", Arm64Instruction::Operand::SysReg::TRCACVR6},
        {"trcacvr7", Arm64Instruction::Operand::SysReg::TRCACVR7},
        {"trcacvr8", Arm64Instruction::Operand::SysReg::TRCACVR8},
        {"trcacvr9", Arm64Instruction::Operand::SysReg::TRCACVR9},
        {"trcacvr10", Arm64Instruction::Operand::SysReg::TRCACVR10},
        {"trcacvr11", Arm64Instruction::Operand::SysReg::TRCACVR11},
        {"trcacvr12", Arm64Instruction::Operand::SysReg::TRCACVR12},
        {"trcacvr13", Arm64Instruction::Operand::SysReg::TRCACVR13},
        {"trcacvr14", Arm64Instruction::Operand::SysReg::TRCACVR14},
        {"trcacvr15", Arm64Instruction::Operand::SysReg::TRCACVR15},
        {"trcacatr0", Arm64Instruction::Operand::SysReg::TRCACATR0},
        {"trcacatr1", Arm64Instruction::Operand::SysReg::TRCACATR1},
        {"trcacatr2", Arm64Instruction::Operand::SysReg::TRCACATR2},
        {"trcacatr3", Arm64Instruction::Operand::SysReg::TRCACATR3},
        {"trcacatr4", Arm64Instruction::Operand::SysReg::TRCACATR4},
        {"trcacatr5", Arm64Instruction::Operand::SysReg::TRCACATR5},
        {"trcacatr6", Arm64Instruction::Operand::SysReg::TRCACATR6},
        {"trcacatr7", Arm64Instruction::Operand::SysReg::TRCACATR7},
        {"trcacatr8", Arm64Instruction::Operand::SysReg::TRCACATR8},
        {"trcacatr9", Arm64Instruction::Operand::SysReg::TRCACATR9},
        {"trcacatr10", Arm64Instruction::Operand::SysReg::TRCACATR10},
        {"trcacatr11", Arm64Instruction::Operand::SysReg::TRCACATR11},
        {"trcacatr12", Arm64Instruction::Operand::SysReg::TRCACATR12},
        {"trcacatr13", Arm64Instruction::Operand::SysReg::TRCACATR13},
        {"trcacatr14", Arm64Instruction::Operand::SysReg::TRCACATR14},
        {"trcacatr15", Arm64Instruction::Operand::SysReg::TRCACATR15},
        {"trcdvcvr0", Arm64Instruction::Operand::SysReg::TRCDVCVR0},
        {"trcdvcvr1", Arm64Instruction::Operand::SysReg::TRCDVCVR1},
        {"trcdvcvr2", Arm64Instruction::Operand::SysReg::TRCDVCVR2},
        {"trcdvcvr3", Arm64Instruction::Operand::SysReg::TRCDVCVR3},
        {"trcdvcvr4", Arm64Instruction::Operand::SysReg::TRCDVCVR4},
        {"trcdvcvr5", Arm64Instruction::Operand::SysReg::TRCDVCVR5},
        {"trcdvcvr6", Arm64Instruction::Operand::SysReg::TRCDVCVR6},
        {"trcdvcvr7", Arm64Instruction::Operand::SysReg::TRCDVCVR7},
        {"trcdvcmr0", Arm64Instruction::Operand::SysReg::TRCDVCMR0},
        {"trcdvcmr1", Arm64Instruction::Operand::SysReg::TRCDVCMR1},
        {"trcdvcmr2", Arm64Instruction::Operand::SysReg::TRCDVCMR2},
        {"trcdvcmr3", Arm64Instruction::Operand::SysReg::TRCDVCMR3},
        {"trcdvcmr4", Arm64Instruction::Operand::SysReg::TRCDVCMR4},
        {"trcdvcmr5", Arm64Instruction::Operand::SysReg::TRCDVCMR5},
        {"trcdvcmr6", Arm64Instruction::Operand::SysReg::TRCDVCMR6},
        {"trcdvcmr7", Arm64Instruction::Operand::SysReg::TRCDVCMR7},
        {"trccidcvr0", Arm64Instruction::Operand::SysReg::TRCCIDCVR0},
        {"trccidcvr1", Arm64Instruction::Operand::SysReg::TRCCIDCVR1},
        {"trccidcvr2", Arm64Instruction::Operand::SysReg::TRCCIDCVR2},
        {"trccidcvr3", Arm64Instruction::Operand::SysReg::TRCCIDCVR3},
        {"trccidcvr4", Arm64Instruction::Operand::SysReg::TRCCIDCVR4},
        {"trccidcvr5", Arm64Instruction::Operand::SysReg::TRCCIDCVR5},
        {"trccidcvr6", Arm64Instruction::Operand::SysReg::TRCCIDCVR6},
        {"trccidcvr7", Arm64Instruction::Operand::SysReg::TRCCIDCVR7},
        {"trcvmidcvr0", Arm64Instruction::Operand::SysReg::TRCVMIDCVR0},
        {"trcvmidcvr1", Arm64Instruction::Operand::SysReg::TRCVMIDCVR1},
        {"trcvmidcvr2", Arm64Instruction::Operand::SysReg::TRCVMIDCVR2},
        {"trcvmidcvr3", Arm64Instruction::Operand::SysReg::TRCVMIDCVR3},
        {"trcvmidcvr4", Arm64Instruction::Operand::SysReg::TRCVMIDCVR4},
        {"trcvmidcvr5", Arm64Instruction::Operand::SysReg::TRCVMIDCVR5},
        {"trcvmidcvr6", Arm64Instruction::Operand::SysReg::TRCVMIDCVR6},
        {"trcvmidcvr7", Arm64Instruction::Operand::SysReg::TRCVMIDCVR7},
        {"trccidcctlr0", Arm64Instruction::Operand::SysReg::TRCCIDCCTLR0},
        {"trccidcctlr1", Arm64Instruction::Operand::SysReg::TRCCIDCCTLR1},
        {"trcvmidcctlr0", Arm64Instruction::Operand::SysReg::TRCVMIDCCTLR0},
        {"trcvmidcctlr1", Arm64Instruction::Operand::SysReg::TRCVMIDCCTLR1},
        {"trcitctrl", Arm64Instruction::Operand::SysReg::TRCITCTRL},
        {"trcclaimset", Arm64Instruction::Operand::SysReg::TRCCLAIMSET},
        {"trcclaimclr", Arm64Instruction::Operand::SysReg::TRCCLAIMCLR},

        {"icc_bpr1_el1", Arm64Instruction::Operand::SysReg::ICC_BPR1_EL1},
        {"icc_bpr0_el1", Arm64Instruction::Operand::SysReg::ICC_BPR0_EL1},
        {"icc_pmr_el1", Arm64Instruction::Operand::SysReg::ICC_PMR_EL1},
        {"icc_ctlr_el1", Arm64Instruction::Operand::SysReg::ICC_CTLR_EL1},
        {"icc_ctlr_el3", Arm64Instruction::Operand::SysReg::ICC_CTLR_EL3},
        {"icc_sre_el1", Arm64Instruction::Operand::SysReg::ICC_SRE_EL1},
        {"icc_sre_el2", Arm64Instruction::Operand::SysReg::ICC_SRE_EL2},
        {"icc_sre_el3", Arm64Instruction::Operand::SysReg::ICC_SRE_EL3},
        {"icc_igrpen0_el1", Arm64Instruction::Operand::SysReg::ICC_IGRPEN0_EL1},
        {"icc_igrpen1_el1", Arm64Instruction::Operand::SysReg::ICC_IGRPEN1_EL1},
        {"icc_igrpen1_el3", Arm64Instruction::Operand::SysReg::ICC_IGRPEN1_EL3},
        {"icc_seien_el1", Arm64Instruction::Operand::SysReg::ICC_SEIEN_EL1},
        {"icc_ap0r0_el1", Arm64Instruction::Operand::SysReg::ICC_AP0R0_EL1},
        {"icc_ap0r1_el1", Arm64Instruction::Operand::SysReg::ICC_AP0R1_EL1},
        {"icc_ap0r2_el1", Arm64Instruction::Operand::SysReg::ICC_AP0R2_EL1},
        {"icc_ap0r3_el1", Arm64Instruction::Operand::SysReg::ICC_AP0R3_EL1},
        {"icc_ap1r0_el1", Arm64Instruction::Operand::SysReg::ICC_AP1R0_EL1},
        {"icc_ap1r1_el1", Arm64Instruction::Operand::SysReg::ICC_AP1R1_EL1},
        {"icc_ap1r2_el1", Arm64Instruction::Operand::SysReg::ICC_AP1R2_EL1},
        {"icc_ap1r3_el1", Arm64Instruction::Operand::SysReg::ICC_AP1R3_EL1},
        {"ich_ap0r0_el2", Arm64Instruction::Operand::SysReg::ICH_AP0R0_EL2},
        {"ich_ap0r1_el2", Arm64Instruction::Operand::SysReg::ICH_AP0R1_EL2},
        {"ich_ap0r2_el2", Arm64Instruction::Operand::SysReg::ICH_AP0R2_EL2},
        {"ich_ap0r3_el2", Arm64Instruction::Operand::SysReg::ICH_AP0R3_EL2},
        {"ich_ap1r0_el2", Arm64Instruction::Operand::SysReg::ICH_AP1R0_EL2},
        {"ich_ap1r1_el2", Arm64Instruction::Operand::SysReg::ICH_AP1R1_EL2},
        {"ich_ap1r2_el2", Arm64Instruction::Operand::SysReg::ICH_AP1R2_EL2},
        {"ich_ap1r3_el2", Arm64Instruction::Operand::SysReg::ICH_AP1R3_EL2},
        {"ich_hcr_el2", Arm64Instruction::Operand::SysReg::ICH_HCR_EL2},
        {"ich_misr_el2", Arm64Instruction::Operand::SysReg::ICH_MISR_EL2},
        {"ich_vmcr_el2", Arm64Instruction::Operand::SysReg::ICH_VMCR_EL2},
        {"ich_vseir_el2", Arm64Instruction::Operand::SysReg::ICH_VSEIR_EL2},
        {"ich_lr0_el2", Arm64Instruction::Operand::SysReg::ICH_LR0_EL2},
        {"ich_lr1_el2", Arm64Instruction::Operand::SysReg::ICH_LR1_EL2},
        {"ich_lr2_el2", Arm64Instruction::Operand::SysReg::ICH_LR2_EL2},
        {"ich_lr3_el2", Arm64Instruction::Operand::SysReg::ICH_LR3_EL2},
        {"ich_lr4_el2", Arm64Instruction::Operand::SysReg::ICH_LR4_EL2},
        {"ich_lr5_el2", Arm64Instruction::Operand::SysReg::ICH_LR5_EL2},
        {"ich_lr6_el2", Arm64Instruction::Operand::SysReg::ICH_LR6_EL2},
        {"ich_lr7_el2", Arm64Instruction::Operand::SysReg::ICH_LR7_EL2},
        {"ich_lr8_el2", Arm64Instruction::Operand::SysReg::ICH_LR8_EL2},
        {"ich_lr9_el2", Arm64Instruction::Operand::SysReg::ICH_LR9_EL2},
        {"ich_lr10_el2", Arm64Instruction::Operand::SysReg::ICH_LR10_EL2},
        {"ich_lr11_el2", Arm64Instruction::Operand::SysReg::ICH_LR11_EL2},
        {"ich_lr12_el2", Arm64Instruction::Operand::SysReg::ICH_LR12_EL2},
        {"ich_lr13_el2", Arm64Instruction::Operand::SysReg::ICH_LR13_EL2},
        {"ich_lr14_el2", Arm64Instruction::Operand::SysReg::ICH_LR14_EL2},
        {"ich_lr15_el2", Arm64Instruction::Operand::SysReg::ICH_LR15_EL2},

        {"pmblimitr_el1", Arm64Instruction::Operand::SysReg::PMBLIMITR_EL1},
        {"pmbptr_el1", Arm64Instruction::Operand::SysReg::PMBPTR_EL1},
        {"pmbsr_el1", Arm64Instruction::Operand::SysReg::PMBSR_EL1},
        {"pmscr_el1", Arm64Instruction::Operand::SysReg::PMSCR_EL1},
        {"pmscr_el12", Arm64Instruction::Operand::SysReg::PMSCR_EL12},
        {"pmscr_el2", Arm64Instruction::Operand::SysReg::PMSCR_EL2},
        {"pmsicr_el1", Arm64Instruction::Operand::SysReg::PMSICR_EL1},
        {"pmsirr_el1", Arm64Instruction::Operand::SysReg::PMSIRR_EL1},
        {"pmsfcr_el1", Arm64Instruction::Operand::SysReg::PMSFCR_EL1},
        {"pmsevfr_el1", Arm64Instruction::Operand::SysReg::PMSEVFR_EL1},
        {"pmslatfr_el1", Arm64Instruction::Operand::SysReg::PMSLATFR_EL1},
    };

    static const OperandSysRegNameMap CycloneRegPairs[] = {
        {"cpm_ioacc_ctl_el3", Arm64Instruction::Operand::SysReg::CPM_IOACC_CTL_EL3},
    };

    static const OperandSysRegNameMap MSRRegPairs[] = {
        {"dbgdtrtx_el0", Arm64Instruction::Operand::SysReg::DBGDTRTX_EL0},
        {"oslar_el1", Arm64Instruction::Operand::SysReg::OSLAR_EL1},
        {"pmswinc_el0", Arm64Instruction::Operand::SysReg::PMSWINC_EL0},

        {"trcoslar", Arm64Instruction::Operand::SysReg::TRCOSLAR},
        {"trclar", Arm64Instruction::Operand::SysReg::TRCLAR},

        {"icc_eoir1_el1", Arm64Instruction::Operand::SysReg::ICC_EOIR1_EL1},
        {"icc_eoir0_el1", Arm64Instruction::Operand::SysReg::ICC_EOIR0_EL1},
        {"icc_dir_el1", Arm64Instruction::Operand::SysReg::ICC_DIR_EL1},
        {"icc_sgi1r_el1", Arm64Instruction::Operand::SysReg::ICC_SGI1R_EL1},
        {"icc_asgi1r_el1", Arm64Instruction::Operand::SysReg::ICC_ASGI1R_EL1},
        {"icc_sgi0r_el1", Arm64Instruction::Operand::SysReg::ICC_SGI0R_EL1}};

    static const OperandSysRegNameMap ATSysRegPairs[] = {
        {"s1e1r", Arm64Instruction::Operand::SysReg::AT_S1E1R},
        {"s1e2r", Arm64Instruction::Operand::SysReg::AT_S1E2R},
        {"s1e3r", Arm64Instruction::Operand::SysReg::AT_S1E3R},
        {"s1e1w", Arm64Instruction::Operand::SysReg::AT_S1E1W},
        {"s1e2w", Arm64Instruction::Operand::SysReg::AT_S1E2W},
        {"s1e3w", Arm64Instruction::Operand::SysReg::AT_S1E3W},
        {"s1e0r", Arm64Instruction::Operand::SysReg::AT_S1E0R},
        {"s1e0w", Arm64Instruction::Operand::SysReg::AT_S1E0W},
        {"s12e1r", Arm64Instruction::Operand::SysReg::AT_S12E1R},
        {"s12e1w", Arm64Instruction::Operand::SysReg::AT_S12E1W},
        {"s12e0r", Arm64Instruction::Operand::SysReg::AT_S12E0R},
        {"s12e0w", Arm64Instruction::Operand::SysReg::AT_S12E0W},
    };

    static const OperandSysRegNameMap DCSysRegPairs[] = {
        {"zva", Arm64Instruction::Operand::SysReg::DC_ZVA},
        {"ivac", Arm64Instruction::Operand::SysReg::DC_IVAC},
        {"isw", Arm64Instruction::Operand::SysReg::DC_ISW},
        {"cvac", Arm64Instruction::Operand::SysReg::DC_CVAC},
        {"csw", Arm64Instruction::Operand::SysReg::DC_CSW},
        {"cvau", Arm64Instruction::Operand::SysReg::DC_CVAU},
        {"civac", Arm64Instruction::Operand::SysReg::DC_CIVAC},
        {"cisw", Arm64Instruction::Operand::SysReg::DC_CISW},
    };

    static const OperandSysRegNameMap ICSysRegPairs[] = {
        {"ialluis", Arm64Instruction::Operand::SysReg::IC_IALLUIS},
        {"iallu", Arm64Instruction::Operand::SysReg::IC_IALLU},
        {"ivau", Arm64Instruction::Operand::SysReg::IC_IVAU},
    };

    static const OperandSysRegNameMap TLBISysRegPairs[] = {
        {"ipas2e1is", Arm64Instruction::Operand::SysReg::TLBI_IPAS2E1IS},
        {"ipas2le1is", Arm64Instruction::Operand::SysReg::TLBI_IPAS2LE1IS},
        {"vmalle1is", Arm64Instruction::Operand::SysReg::TLBI_VMALLE1IS},
        {"alle2is", Arm64Instruction::Operand::SysReg::TLBI_ALLE2IS},
        {"alle3is", Arm64Instruction::Operand::SysReg::TLBI_ALLE3IS},
        {"vae1is", Arm64Instruction::Operand::SysReg::TLBI_VAE1IS},
        {"vae2is", Arm64Instruction::Operand::SysReg::TLBI_VAE2IS},
        {"vae3is", Arm64Instruction::Operand::SysReg::TLBI_VAE3IS},
        {"aside1is", Arm64Instruction::Operand::SysReg::TLBI_ASIDE1IS},
        {"vaae1is", Arm64Instruction::Operand::SysReg::TLBI_VAAE1IS},
        {"alle1is", Arm64Instruction::Operand::SysReg::TLBI_ALLE1IS},
        {"vale1is", Arm64Instruction::Operand::SysReg::TLBI_VALE1IS},
        {"vale2is", Arm64Instruction::Operand::SysReg::TLBI_VALE2IS},
        {"vale3is", Arm64Instruction::Operand::SysReg::TLBI_VALE3IS},
        {"vmalls12e1is", Arm64Instruction::Operand::SysReg::TLBI_VMALLS12E1IS},
        {"vaale1is", Arm64Instruction::Operand::SysReg::TLBI_VAALE1IS},
        {"ipas2e1", Arm64Instruction::Operand::SysReg::TLBI_IPAS2E1},
        {"ipas2le1", Arm64Instruction::Operand::SysReg::TLBI_IPAS2LE1},
        {"vmalle1", Arm64Instruction::Operand::SysReg::TLBI_VMALLE1},
        {"alle2", Arm64Instruction::Operand::SysReg::TLBI_ALLE2},
        {"alle3", Arm64Instruction::Operand::SysReg::TLBI_ALLE3},
        {"vae1", Arm64Instruction::Operand::SysReg::TLBI_VAE1},
        {"vae2", Arm64Instruction::Operand::SysReg::TLBI_VAE2},
        {"vae3", Arm64Instruction::Operand::SysReg::TLBI_VAE3},
        {"aside1", Arm64Instruction::Operand::SysReg::TLBI_ASIDE1},
        {"vaae1", Arm64Instruction::Operand::SysReg::TLBI_VAAE1},
        {"alle1", Arm64Instruction::Operand::SysReg::TLBI_ALLE1},
        {"vale1", Arm64Instruction::Operand::SysReg::TLBI_VALE1},
        {"vale2", Arm64Instruction::Operand::SysReg::TLBI_VALE2},
        {"vale3", Arm64Instruction::Operand::SysReg::TLBI_VALE3},
        {"vmalls12e1", Arm64Instruction::Operand::SysReg::TLBI_VMALLS12E1},
        {"vaale1", Arm64Instruction::Operand::SysReg::TLBI_VAALE1}};

    static const OperandSysRegNameMap MRSRegPairs[] = {
        {"mdccsr_el0", Arm64Instruction::Operand::SysReg::MDCCSR_EL0},
        {"dbgdtrrx_el0", Arm64Instruction::Operand::SysReg::DBGDTRRX_EL0},
        {"mdrar_el1", Arm64Instruction::Operand::SysReg::MDRAR_EL1},
        {"oslsr_el1", Arm64Instruction::Operand::SysReg::OSLSR_EL1},
        {"dbgauthstatus_el1", Arm64Instruction::Operand::SysReg::DBGAUTHSTATUS_EL1},
        {"pmceid0_el0", Arm64Instruction::Operand::SysReg::PMCEID0_EL0},
        {"pmceid1_el0", Arm64Instruction::Operand::SysReg::PMCEID1_EL0},
        {"midr_el1", Arm64Instruction::Operand::SysReg::MIDR_EL1},
        {"ccsidr_el1", Arm64Instruction::Operand::SysReg::CCSIDR_EL1},
        {"clidr_el1", Arm64Instruction::Operand::SysReg::CLIDR_EL1},
        {"ctr_el0", Arm64Instruction::Operand::SysReg::CTR_EL0},
        {"mpidr_el1", Arm64Instruction::Operand::SysReg::MPIDR_EL1},
        {"revidr_el1", Arm64Instruction::Operand::SysReg::REVIDR_EL1},
        {"aidr_el1", Arm64Instruction::Operand::SysReg::AIDR_EL1},
        {"dczid_el0", Arm64Instruction::Operand::SysReg::DCZID_EL0},
        {"id_pfr0_el1", Arm64Instruction::Operand::SysReg::ID_PFR0_EL1},
        {"id_pfr1_el1", Arm64Instruction::Operand::SysReg::ID_PFR1_EL1},
        {"id_dfr0_el1", Arm64Instruction::Operand::SysReg::ID_DFR0_EL1},
        {"id_afr0_el1", Arm64Instruction::Operand::SysReg::ID_AFR0_EL1},
        {"id_mmfr0_el1", Arm64Instruction::Operand::SysReg::ID_MMFR0_EL1},
        {"id_mmfr1_el1", Arm64Instruction::Operand::SysReg::ID_MMFR1_EL1},
        {"id_mmfr2_el1", Arm64Instruction::Operand::SysReg::ID_MMFR2_EL1},
        {"id_mmfr3_el1", Arm64Instruction::Operand::SysReg::ID_MMFR3_EL1},
        {"id_mmfr4_el1", Arm64Instruction::Operand::SysReg::ID_MMFR4_EL1},
        {"id_isar0_el1", Arm64Instruction::Operand::SysReg::ID_ISAR0_EL1},
        {"id_isar1_el1", Arm64Instruction::Operand::SysReg::ID_ISAR1_EL1},
        {"id_isar2_el1", Arm64Instruction::Operand::SysReg::ID_ISAR2_EL1},
        {"id_isar3_el1", Arm64Instruction::Operand::SysReg::ID_ISAR3_EL1},
        {"id_isar4_el1", Arm64Instruction::Operand::SysReg::ID_ISAR4_EL1},
        {"id_isar5_el1", Arm64Instruction::Operand::SysReg::ID_ISAR5_EL1},
        {"id_aa64pfr0_el1", Arm64Instruction::Operand::SysReg::ID_A64PFR0_EL1},
        {"id_aa64pfr1_el1", Arm64Instruction::Operand::SysReg::ID_A64PFR1_EL1},
        {"id_aa64dfr0_el1", Arm64Instruction::Operand::SysReg::ID_A64DFR0_EL1},
        {"id_aa64dfr1_el1", Arm64Instruction::Operand::SysReg::ID_A64DFR1_EL1},
        {"id_aa64afr0_el1", Arm64Instruction::Operand::SysReg::ID_A64AFR0_EL1},
        {"id_aa64afr1_el1", Arm64Instruction::Operand::SysReg::ID_A64AFR1_EL1},
        {"id_aa64isar0_el1", Arm64Instruction::Operand::SysReg::ID_A64ISAR0_EL1},
        {"id_aa64isar1_el1", Arm64Instruction::Operand::SysReg::ID_A64ISAR1_EL1},
        {"id_aa64mmfr0_el1", Arm64Instruction::Operand::SysReg::ID_A64MMFR0_EL1},
        {"id_aa64mmfr1_el1", Arm64Instruction::Operand::SysReg::ID_A64MMFR1_EL1},
        {"id_aa64mmfr2_el1", Arm64Instruction::Operand::SysReg::ID_A64MMFR2_EL1},
        {"lorid_el1", Arm64Instruction::Operand::SysReg::LORID_EL1},
        {"mvfr0_el1", Arm64Instruction::Operand::SysReg::MVFR0_EL1},
        {"mvfr1_el1", Arm64Instruction::Operand::SysReg::MVFR1_EL1},
        {"mvfr2_el1", Arm64Instruction::Operand::SysReg::MVFR2_EL1},
        {"rvbar_el1", Arm64Instruction::Operand::SysReg::RVBAR_EL1},
        {"rvbar_el2", Arm64Instruction::Operand::SysReg::RVBAR_EL2},
        {"rvbar_el3", Arm64Instruction::Operand::SysReg::RVBAR_EL3},
        {"isr_el1", Arm64Instruction::Operand::SysReg::ISR_EL1},
        {"cntpct_el0", Arm64Instruction::Operand::SysReg::CNTPCT_EL0},
        {"cntvct_el0", Arm64Instruction::Operand::SysReg::CNTVCT_EL0},

        {"trcstatr", Arm64Instruction::Operand::SysReg::TRCSTATR},
        {"trcidr8", Arm64Instruction::Operand::SysReg::TRCIDR8},
        {"trcidr9", Arm64Instruction::Operand::SysReg::TRCIDR9},
        {"trcidr10", Arm64Instruction::Operand::SysReg::TRCIDR10},
        {"trcidr11", Arm64Instruction::Operand::SysReg::TRCIDR11},
        {"trcidr12", Arm64Instruction::Operand::SysReg::TRCIDR12},
        {"trcidr13", Arm64Instruction::Operand::SysReg::TRCIDR13},
        {"trcidr0", Arm64Instruction::Operand::SysReg::TRCIDR0},
        {"trcidr1", Arm64Instruction::Operand::SysReg::TRCIDR1},
        {"trcidr2", Arm64Instruction::Operand::SysReg::TRCIDR2},
        {"trcidr3", Arm64Instruction::Operand::SysReg::TRCIDR3},
        {"trcidr4", Arm64Instruction::Operand::SysReg::TRCIDR4},
        {"trcidr5", Arm64Instruction::Operand::SysReg::TRCIDR5},
        {"trcidr6", Arm64Instruction::Operand::SysReg::TRCIDR6},
        {"trcidr7", Arm64Instruction::Operand::SysReg::TRCIDR7},
        {"trcoslsr", Arm64Instruction::Operand::SysReg::TRCOSLSR},
        {"trcpdsr", Arm64Instruction::Operand::SysReg::TRCPDSR},
        {"trcdevaff0", Arm64Instruction::Operand::SysReg::TRCDEVAFF0},
        {"trcdevaff1", Arm64Instruction::Operand::SysReg::TRCDEVAFF1},
        {"trclsr", Arm64Instruction::Operand::SysReg::TRCLSR},
        {"trcauthstatus", Arm64Instruction::Operand::SysReg::TRCAUTHSTATUS},
        {"trcdevarch", Arm64Instruction::Operand::SysReg::TRCDEVARCH},
        {"trcdevid", Arm64Instruction::Operand::SysReg::TRCDEVID},
        {"trcdevtype", Arm64Instruction::Operand::SysReg::TRCDEVTYPE},
        {"trcpidr4", Arm64Instruction::Operand::SysReg::TRCPIDR4},
        {"trcpidr5", Arm64Instruction::Operand::SysReg::TRCPIDR5},
        {"trcpidr6", Arm64Instruction::Operand::SysReg::TRCPIDR6},
        {"trcpidr7", Arm64Instruction::Operand::SysReg::TRCPIDR7},
        {"trcpidr0", Arm64Instruction::Operand::SysReg::TRCPIDR0},
        {"trcpidr1", Arm64Instruction::Operand::SysReg::TRCPIDR1},
        {"trcpidr2", Arm64Instruction::Operand::SysReg::TRCPIDR2},
        {"trcpidr3", Arm64Instruction::Operand::SysReg::TRCPIDR3},
        {"trccidr0", Arm64Instruction::Operand::SysReg::TRCCIDR0},
        {"trccidr1", Arm64Instruction::Operand::SysReg::TRCCIDR1},
        {"trccidr2", Arm64Instruction::Operand::SysReg::TRCCIDR2},
        {"trccidr3", Arm64Instruction::Operand::SysReg::TRCCIDR3},

        {"icc_iar1_el1", Arm64Instruction::Operand::SysReg::ICC_IAR1_EL1},
        {"icc_iar0_el1", Arm64Instruction::Operand::SysReg::ICC_IAR0_EL1},
        {"icc_hppir1_el1", Arm64Instruction::Operand::SysReg::ICC_HPPIR1_EL1},
        {"icc_hppir0_el1", Arm64Instruction::Operand::SysReg::ICC_HPPIR0_EL1},
        {"icc_rpr_el1", Arm64Instruction::Operand::SysReg::ICC_RPR_EL1},
        {"ich_vtr_el2", Arm64Instruction::Operand::SysReg::ICH_VTR_EL2},
        {"ich_eisr_el2", Arm64Instruction::Operand::SysReg::ICH_EISR_EL2},
        {"ich_elsr_el2", Arm64Instruction::Operand::SysReg::ICH_ELSR_EL2},

        {"pmsidr_el1", Arm64Instruction::Operand::SysReg::PMSIDR_EL1},
        {"pmbidr_el1", Arm64Instruction::Operand::SysReg::PMBIDR_EL1},
    };

    if (InstructType == Arm64Instruction::InstructType::MSR)
    {
        for (uint32_t i = 0, n = sizeof(SysRegPairs) / sizeof(SysRegPairs[0]); i < n; i++)
        {
            if (SysRegPairs[i].Reg == Reg)
            {
                return SysRegPairs[i].Name;
            }
        }
        for (uint32_t i = 0, n = sizeof(CycloneRegPairs) / sizeof(CycloneRegPairs[0]); i < n; i++)
        {
            if (CycloneRegPairs[i].Reg == Reg)
            {
                return CycloneRegPairs[i].Name;
            }
        }
        for (uint32_t i = 0, n = sizeof(MSRRegPairs) / sizeof(MSRRegPairs[0]); i < n; i++)
        {
            if (MSRRegPairs[i].Reg == Reg)
            {
                return MSRRegPairs[i].Name;
            }
        }
    }
    else if (InstructType == Arm64Instruction::InstructType::MRS)
    {
        for (uint32_t i = 0, n = sizeof(SysRegPairs) / sizeof(SysRegPairs[0]); i < n; i++)
        {
            if (SysRegPairs[i].Reg == Reg)
            {
                return SysRegPairs[i].Name;
            }
        }
        for (uint32_t i = 0, n = sizeof(CycloneRegPairs) / sizeof(CycloneRegPairs[0]); i < n; i++)
        {
            if (CycloneRegPairs[i].Reg == Reg)
            {
                return CycloneRegPairs[i].Name;
            }
        }
        for (uint32_t i = 0, n = sizeof(MRSRegPairs) / sizeof(MRSRegPairs[0]); i < n; i++)
        {
            if (MRSRegPairs[i].Reg == Reg)
            {
                return MRSRegPairs[i].Name;
            }
        }
    }
    else if (InstructType == Arm64Instruction::InstructType::AT)
    {
        for (uint32_t i = 0, n = sizeof(ATSysRegPairs) / sizeof(ATSysRegPairs[0]); i < n; i++)
        {
            if (ATSysRegPairs[i].Reg == Reg)
            {
                return ATSysRegPairs[i].Name;
            }
        }
    }
    else if (InstructType == Arm64Instruction::InstructType::DC)
    {
        for (uint32_t i = 0, n = sizeof(DCSysRegPairs) / sizeof(DCSysRegPairs[0]); i < n; i++)
        {
            if (DCSysRegPairs[i].Reg == Reg)
            {
                return DCSysRegPairs[i].Name;
            }
        }
    }
    else if (InstructType == Arm64Instruction::InstructType::IC)
    {
        for (uint32_t i = 0, n = sizeof(ICSysRegPairs) / sizeof(ICSysRegPairs[0]); i < n; i++)
        {
            if (ICSysRegPairs[i].Reg == Reg)
            {
                return ICSysRegPairs[i].Name;
            }
        }
    }
    else if (InstructType == Arm64Instruction::InstructType::TLBI)
    {
        for (uint32_t i = 0, n = sizeof(TLBISysRegPairs) / sizeof(TLBISysRegPairs[0]); i < n; i++)
        {
            if (TLBISysRegPairs[i].Reg == Reg)
            {
                return TLBISysRegPairs[i].Name;
            }
        }
    }

    // Every core disassembles at once for the recompiler log.
    thread_local char SysRegName[32];
    const uint32_t Encoding = (uint32_t)Reg;
    const uint32_t op0 = (Encoding >> 14) & 0x3;
    const uint32_t op1 = (Encoding >> 11) & 0x7;
    const uint32_t CRn = (Encoding >> 7) & 0xf;
    const uint32_t CRm = (Encoding >> 3) & 0xf;
    const uint32_t op2 = Encoding & 0x7;
    snprintf(SysRegName, sizeof(SysRegName), "s%u_%u_c%u_c%u_%u", op0, op1, CRn, CRm, op2);
    return SysRegName;
}

const char * ARM64DBarrierName(Arm64Instruction::Operand::DBarrier Barrier)
{
    typedef struct
    {
        const char * Name;
        Arm64Instruction::Operand::DBarrier Barrier;
    } ARM64DBarrierNameMap;

    static const ARM64DBarrierNameMap NameMap[] = {
        {"oshld", Arm64Instruction::Operand::DBarrier::OSHLD},
        {"oshst", Arm64Instruction::Operand::DBarrier::OSHST},
        {"osh", Arm64Instruction::Operand::DBarrier::OSH},
        {"nshld", Arm64Instruction::Operand::DBarrier::NSHLD},
        {"nshst", Arm64Instruction::Operand::DBarrier::NSHST},
        {"nsh", Arm64Instruction::Operand::DBarrier::NSH},
        {"ishld", Arm64Instruction::Operand::DBarrier::ISHLD},
        {"ishst", Arm64Instruction::Operand::DBarrier::ISHST},
        {"ish", Arm64Instruction::Operand::DBarrier::ISH},
        {"ld", Arm64Instruction::Operand::DBarrier::LD},
        {"st", Arm64Instruction::Operand::DBarrier::ST},
        {"sy", Arm64Instruction::Operand::DBarrier::SY},
    };

    for (uint32_t i = 0, n = sizeof(NameMap) / sizeof(NameMap[0]); i < n; i++)
    {
        if (NameMap[i].Barrier == Barrier)
        {
            return NameMap[i].Name;
        }
    }
    return "Unknown";
}

const char * ARM64PrefetchName(Arm64Instruction::Operand::PRFMV Prefetch)
{
    typedef struct
    {
        const char * Name;
        Arm64Instruction::Operand::PRFMV Prefetch;
    } ARM64PRFMVNameMap;

    static const ARM64PRFMVNameMap NameMap[] = {
        {"pldl1keep", Arm64Instruction::Operand::PRFMV::PLDL1KEEP},
        {"pldl1strm", Arm64Instruction::Operand::PRFMV::PLDL1STRM},
        {"pldl2keep", Arm64Instruction::Operand::PRFMV::PLDL2KEEP},
        {"pldl2strm", Arm64Instruction::Operand::PRFMV::PLDL2STRM},
        {"pldl3keep", Arm64Instruction::Operand::PRFMV::PLDL3KEEP},
        {"pldl3strm", Arm64Instruction::Operand::PRFMV::PLDL3STRM},
        {"plil1keep", Arm64Instruction::Operand::PRFMV::PLIL1KEEP},
        {"plil1strm", Arm64Instruction::Operand::PRFMV::PLIL1STRM},
        {"plil2keep", Arm64Instruction::Operand::PRFMV::PLIL2KEEP},
        {"plil2strm", Arm64Instruction::Operand::PRFMV::PLIL2STRM},
        {"plil3keep", Arm64Instruction::Operand::PRFMV::PLIL3KEEP},
        {"plil3strm", Arm64Instruction::Operand::PRFMV::PLIL3STRM},
        {"pstl1keep", Arm64Instruction::Operand::PRFMV::PSTL1KEEP},
        {"pstl1strm", Arm64Instruction::Operand::PRFMV::PSTL1STRM},
        {"pstl2keep", Arm64Instruction::Operand::PRFMV::PSTL2KEEP},
        {"pstl2strm", Arm64Instruction::Operand::PRFMV::PSTL2STRM},
        {"pstl3keep", Arm64Instruction::Operand::PRFMV::PSTL3KEEP},
        {"pstl3strm", Arm64Instruction::Operand::PRFMV::PSTL3STRM},
    };

    for (uint32_t i = 0, n = sizeof(NameMap) / sizeof(NameMap[0]); i < n; i++)
    {
        if (NameMap[i].Prefetch == Prefetch)
        {
            return NameMap[i].Name;
        }
    }
    return "Unknown";
}

const char * ARM64PStateName(Arm64Instruction::Operand::PState State)
{
    typedef struct
    {
        const char * Name;
        Arm64Instruction::Operand::PState State;
    } ARM64PStateNameMap;

    static const ARM64PStateNameMap NameMap[] = {
        {"spsel", Arm64Instruction::Operand::PState::SPSel},
        {"daifset", Arm64Instruction::Operand::PState::DAIFSet},
        {"daifclr", Arm64Instruction::Operand::PState::DAIFClr},
        {"pan", Arm64Instruction::Operand::PState::PAN},
        {"uao", Arm64Instruction::Operand::PState::UAO}};

    for (uint32_t i = 0, n = sizeof(NameMap) / sizeof(NameMap[0]); i < n; i++)
    {
        if (NameMap[i].State == State)
        {
            return NameMap[i].Name;
        }
    }
    return "Unknown";
}

const char * ARM64VasName(Arm64Instruction::Operand::Vas Vas)
{
    switch (Vas)
    {
    case Arm64Instruction::Operand::Vas::B8: return "8b";
    case Arm64Instruction::Operand::Vas::B16: return "16b";
    case Arm64Instruction::Operand::Vas::H4: return "4h";
    case Arm64Instruction::Operand::Vas::H8: return "8h";
    case Arm64Instruction::Operand::Vas::S2: return "2s";
    case Arm64Instruction::Operand::Vas::S4: return "4s";
    case Arm64Instruction::Operand::Vas::D1: return "1d";
    case Arm64Instruction::Operand::Vas::D2: return "2d";
    case Arm64Instruction::Operand::Vas::Q1: return "1q";
    case Arm64Instruction::Operand::Vas::Invalid: break;
    }
    return "Unknown";
}

const char * ARM64VessName(Arm64Instruction::Operand::Vess Vess)
{
    switch (Vess)
    {
    case Arm64Instruction::Operand::Vess::B: return "b";
    case Arm64Instruction::Operand::Vess::H: return "h";
    case Arm64Instruction::Operand::Vess::S: return "s";
    case Arm64Instruction::Operand::Vess::D: return "d";
    case Arm64Instruction::Operand::Vess::Invalid: break;
    }
    return "Unknown";
}
