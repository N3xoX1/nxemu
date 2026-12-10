#pragma once

#include "input_console.h"
#include "input_controller.h"
#include "input_devices.h"
#include <array>
#include <memory>
#include <nxemu-module-spec/input.h>

namespace InputCommon
{
class InputSubsystem;
}

class InputManager :
    public IInput,
    public IInputHost,
    public IInputConfig,
    public IInputAndroid
{
public:
    explicit InputManager(ISystemModules & modules);
    ~InputManager();

    // IInput
    uint16_t Version() const override;
    void InitializeInput() override;
    void ReloadInputDevices() override;
    IInputController & Controller(uint32_t player) override;
    void GetConsoleState(InputConsoleState & state) const override;
    void GetKeyboardState(InputKeyboardState & state) const override;
    void GetMouseState(InputMouseState & state) const override;
    IInputHost & Host() override;
    IInputConfig & Config() override;
    IInputAndroid * Android() override;

    // IInputHost
    void KeyboardKeyPress(int modifier, int keyIndex, int keyCode) override;
    void KeyboardKeyRelease(int modifier, int keyIndex, int keyCode) override;
    void PumpEvents() override;
    void SetVirtualButtonState(uint32_t player, uint32_t button, bool pressed) override;
    void SetVirtualAnalogState(uint32_t player, uint32_t stick, float x, float y) override;

    // IInputConfig
    IInputMapping & Mapping(uint32_t player) override;
    IParamPackageList * GetInputDevices() const override;
    ButtonNames GetButtonName(const IParamPackage & param) const override;
    bool IsController(const IParamPackage & param) const override;
    IButtonMappingList * GetButtonMappingForDevice(const IParamPackage & device) const override;
    IButtonMappingList * GetAnalogMappingForDevice(const IParamPackage & device) const override;
    IButtonMappingList * GetMotionMappingForDevice(const IParamPackage & device) const override;
    void BeginMapping(PollingInputType type) override;
    void StopMapping() override;
    IParamPackage * GetNextInput() const override;

    // IInputAndroid
    void RegisterController(void * j_input_device) override;
    void SetButtonState(const char * guid, int32_t port, int32_t button_id, bool pressed) override;
    void SetAxisPosition(const char * guid, int32_t port, int32_t axis_id, float value) override;

private:
    InputManager() = delete;
    InputManager(const InputManager &) = delete;
    InputManager & operator=(const InputManager &) = delete;

    void UnloadInputDevices();

    std::unique_ptr<InputCommon::InputSubsystem> m_inputSubsystem;
    bool m_inputInitialized;
    std::array<std::unique_ptr<InputModule::InputController>, INPUT_MAX_PLAYERS> m_controllers;
    InputModule::InputConsole m_console;
    InputModule::InputDevices m_devices;
};
