#pragma once

#include "input_console.h"
#include "input_controller.h"
#include "input_devices.h"
#include "input_mapping.h"
#include <array>
#include <memory>
#include <nxemu-module-spec/input.h>
#include <vector>

class AndroidDriver;
class InputEngine;
class InputUpdateEngine;
class KeyboardDriver;
class SDLDriver;
class TouchScreenDriver;
class VirtualGamepad;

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
    void SetVirtualMotionState(uint32_t player, uint64_t deltaMicroseconds, float gyroX, float gyroY, float gyroZ, float accelX, float accelY, float accelZ) override;
    void TouchPressed(uint32_t finger, float x, float y) override;
    void TouchMoved(uint32_t finger, float x, float y) override;
    void TouchReleased(uint32_t finger) override;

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

    struct InputEngineRole
    {
        bool listDevices = false;
        bool mappable = false;
        bool controller = false;
    };

    struct InputEngineEntry
    {
        std::shared_ptr<InputEngine> engine;
        InputEngineRole role;
    };

    void RegisterEngines();
    void UnregisterEngines();
    template <typename Engine>
    Engine * RegisterEngine(const char * name, InputEngineRole role);
    InputEngine * FindMappableEngine(const IParamPackage & params) const;
    void UnloadInputDevices();

    bool m_inputInitialized;
    std::vector<InputEngineEntry> m_engines;
    InputUpdateEngine * m_updateEngine = nullptr;
    KeyboardDriver * m_keyboard = nullptr;
    TouchScreenDriver * m_touchScreen = nullptr;
    VirtualGamepad * m_virtualGamepad = nullptr;
#ifdef HAVE_SDL
    SDLDriver * m_sdl = nullptr;
#endif
#ifdef ANDROID
    AndroidDriver * m_android = nullptr;
#endif
    mutable MappingFactory m_mappingFactory; // GetNextInput is const in the spec but takes from the queue
    std::array<std::unique_ptr<InputController>, INPUT_MAX_PLAYERS> m_controllers;
    InputConsole m_console;
    InputDevices m_devices;
};
