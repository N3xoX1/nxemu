#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Loader::ZstdCallScanner
{
struct DynSymInfo
{
    uint32_t dynstr_offset{};
    uint32_t dynstr_size{};
    uint32_t dynsym_offset{};
    uint32_t dynsym_size{};
};

struct Call
{
    std::string_view name;
    uint32_t offset{};   // Module-relative VA of BL or tail-call B instruction
    uint32_t function{}; // Module-relative VA of guest Zstd function
};

std::vector<Call> Scan(std::span<const uint8_t> text,
                       uint32_t text_va,
                       std::span<const uint8_t> rodata,
                       const DynSymInfo & dynsym);

} // namespace Loader::ZstdCallScanner
