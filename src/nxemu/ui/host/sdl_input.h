#pragma once

#include <SDL3/SDL.h>
#include <nxemu-module-spec/base.h>
#include <string>

nxinterface IOperatingSystem;

void ForwardKeyboardEvent(const SDL_KeyboardEvent& event, IOperatingSystem& os);
// A mouse event SDL made from a touch. RmlUi already turns the touch's finger events into the left button,
// so passing both on would press twice.
bool IsTouchMouseEvent(const SDL_Event& event);
std::string VirtualKeyName(int virtualKey);
