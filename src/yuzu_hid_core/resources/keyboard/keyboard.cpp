// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/core_timing.h"
#include "nxemu-os/os_settings.h"
#include "yuzu_hid_core/hid_core.h"
#include "yuzu_hid_core/resources/applet_resource.h"
#include "yuzu_hid_core/resources/shared_memory_format.h"
#include "yuzu_hid_core/resources/keyboard/keyboard.h"
#include <cstring>

namespace Service::HID
{

Keyboard::Keyboard(Core::HID::HIDCore & hid_core_) :
    ControllerBase{hid_core_}
{
}

Keyboard::~Keyboard() = default;

void Keyboard::OnInit()
{
}

void Keyboard::OnRelease()
{
}

void Keyboard::OnUpdate(const Core::Timing::CoreTiming & core_timing)
{
    std::scoped_lock shared_lock{*shared_mutex};
    const u64 aruid = applet_resource->GetActiveAruid();
    auto * data = applet_resource->GetAruidData(aruid);

    if (data == nullptr || !data->flag.is_assigned)
    {
        return;
    }

    KeyboardSharedMemoryFormat & shared_memory = data->shared_memory_format->keyboard;

    if (!IsControllerActivated())
    {
        shared_memory.keyboard_lifo.buffer_count = 0;
        shared_memory.keyboard_lifo.buffer_tail = 0;
        return;
    }

    const auto & last_entry = shared_memory.keyboard_lifo.ReadCurrentEntry().state;
    next_state.sampling_number = last_entry.sampling_number + 1;

    if (osSettings.keyboard_enabled)
    {
        InputKeyboardState keyboard_state{};
        hid_core.Input().GetKeyboardState(keyboard_state);

        static_assert(sizeof(next_state.key.key) == sizeof(keyboard_state.keys));
        std::memcpy(next_state.key.key.data(), keyboard_state.keys, sizeof(keyboard_state.keys));
        next_state.modifier.raw = keyboard_state.modifiers;
        next_state.attribute.is_connected.Assign(1);
    }
    else
    {
        next_state.key = {};
        next_state.modifier = {};
        next_state.attribute = {};
    }

    shared_memory.keyboard_lifo.WriteNextEntry(next_state);
}

} // namespace Service::HID
