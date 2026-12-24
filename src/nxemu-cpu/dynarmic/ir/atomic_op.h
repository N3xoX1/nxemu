/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <type_traits>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>

namespace Dynarmic::IR
{

enum class AtomicOp : u8
{
    Add,
    Clear,
    Eor,
    Set,
    SignedMax,
    SignedMin,
    UnsignedMax,
    UnsignedMin,
    Swap,
};

template <typename T>
T ApplyAtomicOp(AtomicOp op, T old_value, T operand)
{
    using Signed = std::make_signed_t<T>;
    switch (op)
    {
    case AtomicOp::Add:
        return static_cast<T>(old_value + operand);
    case AtomicOp::Clear:
        return static_cast<T>(old_value & ~operand);
    case AtomicOp::Eor:
        return static_cast<T>(old_value ^ operand);
    case AtomicOp::Set:
        return static_cast<T>(old_value | operand);
    case AtomicOp::SignedMax:
        return static_cast<Signed>(old_value) > static_cast<Signed>(operand) ? old_value : operand;
    case AtomicOp::SignedMin:
        return static_cast<Signed>(old_value) < static_cast<Signed>(operand) ? old_value : operand;
    case AtomicOp::UnsignedMax:
        return old_value > operand ? old_value : operand;
    case AtomicOp::UnsignedMin:
        return old_value < operand ? old_value : operand;
    case AtomicOp::Swap:
        return operand;
    }
    UNREACHABLE();
}

} // namespace Dynarmic::IR
