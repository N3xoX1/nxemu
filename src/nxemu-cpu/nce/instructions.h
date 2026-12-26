// SPDX-FileCopyrightText: Copyright © 2020 Skyline Team and Contributors
// SPDX-License-Identifier: MPL-2.0

#pragma once

#include "common/bit_field.h"
#include <cstdint>

namespace Core::NCE {

enum SystemRegister : uint32_t {
    TpidrEl0 = 0x5E82,
    TpidrroEl0 = 0x5E83,
    CntfrqEl0 = 0x5F00,
    CntpctEl0 = 0x5F01,
    CntvctEl0 = 0x5F02,
    CtrEl0 = 0x5801,
};

// https://developer.arm.com/documentation/ddi0596/2021-12/Base-Instructions/SVC--Supervisor-Call-
union SVC {
    constexpr explicit SVC(uint32_t raw_) : raw{raw_} {}

    constexpr bool Verify() {
        return (this->GetSig0() == 0x1 && this->GetSig1() == 0x6A0);
    }

    constexpr uint32_t GetSig0() {
        return decltype(sig0)::ExtractValue(raw);
    }

    constexpr uint32_t GetValue() {
        return decltype(value)::ExtractValue(raw);
    }

    constexpr uint32_t GetSig1() {
        return decltype(sig1)::ExtractValue(raw);
    }

    uint32_t raw;

private:
    BitField<0, 5, uint32_t> sig0;   // 0x1
    BitField<5, 16, uint32_t> value; // 16-bit immediate
    BitField<21, 11, uint32_t> sig1; // 0x6A0
};
static_assert(sizeof(SVC) == sizeof(uint32_t));
static_assert(SVC(0xD40000C1).Verify());
static_assert(SVC(0xD40000C1).GetValue() == 0x6);

// https://developer.arm.com/documentation/ddi0596/2021-12/Base-Instructions/MRS--Move-System-Register-
union MRS {
    constexpr explicit MRS(uint32_t raw_) : raw{raw_} {}

    constexpr bool Verify() {
        return (this->GetSig() == 0xD53);
    }

    constexpr uint32_t GetRt() {
        return decltype(rt)::ExtractValue(raw);
    }

    constexpr uint32_t GetSystemReg() {
        return decltype(system_reg)::ExtractValue(raw);
    }

    constexpr uint32_t GetSig() {
        return decltype(sig)::ExtractValue(raw);
    }

    uint32_t raw;

private:
    BitField<0, 5, uint32_t> rt;          // destination register
    BitField<5, 15, uint32_t> system_reg; // source system register
    BitField<20, 12, uint32_t> sig;       // 0xD53
};
static_assert(sizeof(MRS) == sizeof(uint32_t));
static_assert(MRS(0xD53BE020).Verify());
static_assert(MRS(0xD53BE020).GetSystemReg() == CntpctEl0);
static_assert(MRS(0xD53BE020).GetRt() == 0x0);

// https://developer.arm.com/documentation/ddi0596/2021-12/Base-Instructions/MSR--register---Move-general-purpose-register-to-System-Register-
union MSR {
    constexpr explicit MSR(uint32_t raw_) : raw{raw_} {}

    constexpr bool Verify() {
        return this->GetSig() == 0xD51;
    }

    constexpr uint32_t GetRt() {
        return decltype(rt)::ExtractValue(raw);
    }

    constexpr uint32_t GetSystemReg() {
        return decltype(system_reg)::ExtractValue(raw);
    }

    constexpr uint32_t GetSig() {
        return decltype(sig)::ExtractValue(raw);
    }

    uint32_t raw;

private:
    BitField<0, 5, uint32_t> rt;          // source register
    BitField<5, 15, uint32_t> system_reg; // destination system register
    BitField<20, 12, uint32_t> sig;       // 0xD51
};
static_assert(sizeof(MSR) == sizeof(uint32_t));
static_assert(MSR(0xD51BD040).Verify());
static_assert(MSR(0xD51BD040).GetSystemReg() == TpidrEl0);
static_assert(MSR(0xD51BD040).GetRt() == 0x0);

// https://developer.arm.com/documentation/ddi0596/2021-12/Base-Instructions/LDXR--Load-Exclusive-Register-
// https://developer.arm.com/documentation/ddi0596/2021-12/Base-Instructions/LDXP--Load-Exclusive-Pair-of-Registers-
// https://developer.arm.com/documentation/ddi0596/2021-12/Base-Instructions/STXR--Store-Exclusive-Register-
// https://developer.arm.com/documentation/ddi0596/2021-12/Base-Instructions/STXP--Store-Exclusive-Pair-of-registers-
union Exclusive {
    constexpr explicit Exclusive(uint32_t raw_) : raw{raw_} {}

    constexpr bool Verify() {
        if (this->GetSig() != 0x10) {
            return false;
        }
        // Reject the unallocated encodings too: data kept in .text matches them (the low word
        // of a double in a .NET NativeAOT constant table did), and patching it corrupts the data.
        const bool pair = (decltype(l)::ExtractValue(raw) & 1) != 0;
        const bool load = (decltype(l)::ExtractValue(raw) & 2) != 0;
        if (pair && (decltype(size)::ExtractValue(raw) & 2) == 0) {
            // Pairs only exist for 32 and 64 bit registers.
            return false;
        }
        if (!pair && decltype(rt2)::ExtractValue(raw) != 0b11111) {
            return false;
        }
        // Loads have no status register.
        return !load || decltype(rs)::ExtractValue(raw) == 0b11111;
    }

    constexpr uint32_t GetSig() {
        return decltype(sig)::ExtractValue(raw);
    }

    constexpr uint32_t AsOrdered() {
        return raw | decltype(o0)::FormatValue(1);
    }

    uint32_t raw;

private:
    BitField<0, 5, uint32_t> rt;    // memory operand
    BitField<5, 5, uint32_t> rn;    // register operand 1
    BitField<10, 5, uint32_t> rt2;  // register operand 2
    BitField<15, 1, uint32_t> o0;   // ordered
    BitField<16, 5, uint32_t> rs;   // status register
    BitField<21, 2, uint32_t> l;    // operation type
    BitField<23, 7, uint32_t> sig;  // 0x10
    BitField<30, 2, uint32_t> size; // size
};
static_assert(Exclusive(0xC85FFC00).Verify());  // ldaxr x0, [x0]
static_assert(Exclusive(0x885FFD00).Verify());  // ldaxr w0, [x8]
static_assert(Exclusive(0x8809FD01).Verify());  // stlxr w9, w1, [x8]
static_assert(Exclusive(0xC87F0440).Verify());  // ldxp x0, x1, [x2]
static_assert(Exclusive(0xC8200440).Verify());  // stxp w0, x0, x1, [x2]
static_assert(!Exclusive(0x083126E9).Verify()); // byte pair: low word of the double 151.77
static_assert(!Exclusive(0x885EFD00).Verify()); // load with a status register
static_assert(Exclusive(0xC85FFC00).AsOrdered() == 0xC85FFC00);
static_assert(Exclusive(0xC85F7C00).AsOrdered() == 0xC85FFC00);
static_assert(Exclusive(0xC8200440).AsOrdered() == 0xC8208440);

} // namespace Core::NCE
