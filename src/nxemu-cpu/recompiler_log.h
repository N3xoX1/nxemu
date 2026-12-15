#pragma once

#include <cstdint>
#include <string>

namespace RecompilerLog
{
bool CanRecord();
void Write(uint32_t coreIndex, bool application, uint64_t startPc, const std::string & blockLog);
void Close();
} // namespace RecompilerLog
