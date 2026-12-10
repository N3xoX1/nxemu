#pragma once
#include <nxemu-module-spec/input.h>
#include <string>

namespace InputText
{
std::string Binding(const IInputConfig & input, const IParamPackage & params);
std::string StickDirection(const IInputConfig & input, const IParamPackage & stick, const char * direction);
} // namespace InputText
