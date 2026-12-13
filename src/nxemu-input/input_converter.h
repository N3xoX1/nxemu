// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "device_interface.h"
#include "yuzu_common/common_types.h"
#include <nxemu-module-spec/input.h>

BatteryStatus TransformToBattery(const CallbackStatus & callback);

ButtonStatus TransformToButton(const CallbackStatus & callback);

MotionStatus TransformToMotion(const CallbackStatus & callback);

StickStatus TransformToStick(const CallbackStatus & callback);

TouchStatus TransformToTouch(const CallbackStatus & callback);

TriggerStatus TransformToTrigger(const CallbackStatus & callback);

AnalogStatus TransformToAnalog(const CallbackStatus & callback);

CameraStatus TransformToCamera(const CallbackStatus & callback);

InputNfcStatus TransformToNfc(const CallbackStatus & callback);

InputBodyColor TransformToColor(const CallbackStatus & callback);

void SanitizeAnalog(AnalogStatus & analog, bool clamp_value);

void SanitizeStick(AnalogStatus & analog_x, AnalogStatus & analog_y, bool clamp_value);
