#include "input_manager.h"
#include "drivers/keyboard.h"
#include "drivers/mouse.h"
#include "drivers/touch_screen.h"
#include "drivers/virtual_amiibo.h"
#include "drivers/virtual_gamepad.h"
#include "input_engine.h"
#include "input_poller.h"
#include "stick_from_buttons.h"
#include <cstring>
#include <unordered_map>
#include <vector>

#ifdef HAVE_LIBUSB
#include "drivers/gc_adapter.h"
#endif
#ifdef HAVE_SDL
#include "drivers/sdl_driver.h"
#include "joycon/joycon.h"
#endif
#ifdef ANDROID
#include "drivers/android.h"
#endif

// Sticks made from keys ease toward their target, so they need a callback every PumpEvents, not only on key changes
class InputUpdateEngine final :
    public InputEngine
{
public:
    explicit InputUpdateEngine(std::string name) :
        InputEngine(std::move(name))
    {
        PreSetController(UPDATE_ENGINE_IDENTIFIER);
    }

    void PumpEvents()
    {
        SetButton(UPDATE_ENGINE_IDENTIFIER, 0, m_lastState);
        m_lastState = !m_lastState;
    }

private:
    static constexpr PadIdentifier UPDATE_ENGINE_IDENTIFIER = {
        .guid = Common::UUID{},
        .port = 0,
        .pad = 0,
    };

    bool m_lastState = false;
};

namespace
{
class IButtonMappingListImpl :
    public IButtonMappingList
{
public:
    template <typename Index>
    explicit IButtonMappingListImpl(const std::unordered_map<Index, Common::ParamPackage> & mappings)
    {
        m_indices.reserve(mappings.size());
        m_params.reserve(mappings.size());
        for (const std::pair<const Index, Common::ParamPackage> & mapping : mappings)
        {
            m_indices.push_back(static_cast<uint32_t>(mapping.first));
            m_params.emplace_back(new IParamPackageImpl(mapping.second));
        }
    }

    ~IButtonMappingListImpl()
    {
        for (IParamPackageImpl * item : m_params)
        {
            item->Release();
        }
    }

    uint32_t GetCount() const override
    {
        return static_cast<uint32_t>(m_indices.size());
    }

    uint32_t GetIndex(uint32_t position) const override
    {
        return m_indices[position];
    }

    IParamPackage & GetParamPackage(uint32_t position) const override
    {
        return *m_params[position];
    }

    void Release() override
    {
        delete this;
    }

private:
    IButtonMappingListImpl(const IButtonMappingListImpl &) = delete;
    IButtonMappingListImpl & operator=(const IButtonMappingListImpl &) = delete;

    std::vector<uint32_t> m_indices;
    std::vector<IParamPackageImpl *> m_params;
};
} // namespace

InputManager::InputManager(ISystemModules & /*modules*/) :
    m_inputInitialized(false)
{
    for (uint32_t player = 0; player < m_controllers.size(); player++)
    {
        m_controllers[player] = std::make_unique<InputController>(player);
    }
}

InputManager::~InputManager()
{
    UnloadInputDevices();
    if (m_inputInitialized)
    {
        UnregisterEngines();
    }
}

uint16_t InputManager::Version() const
{
    return MODULE_INPUT_SPECS_VERSION;
}

void InputManager::InitializeInput()
{
    if (!m_inputInitialized)
    {
        RegisterEngines();
        m_inputInitialized = true;
    }
    ReloadInputDevices();
}

void InputManager::ReloadInputDevices()
{
    for (std::unique_ptr<InputController> & controller : m_controllers)
    {
        controller->ReloadFromSettings();
    }
    m_console.ReloadFromSettings();
    m_devices.ReloadFromSettings();
}

void InputManager::RegisterEngines()
{
#ifdef ANDROID
    // Android offers only controllers as mapping sources
    constexpr bool LIST_KEYBOARD_AND_MOUSE = false;
#else
    constexpr bool LIST_KEYBOARD_AND_MOUSE = true;
#endif

    m_updateEngine = RegisterEngine<InputUpdateEngine>("updater", {});
    m_keyboard = RegisterEngine<KeyboardDriver>("keyboard", {.listDevices = LIST_KEYBOARD_AND_MOUSE, .mappable = true});
    RegisterEngine<MouseDriver>("mouse", {.listDevices = LIST_KEYBOARD_AND_MOUSE, .mappable = true, .controller = true});
    m_touchScreen = RegisterEngine<TouchScreenDriver>("touch", {});
#ifdef HAVE_LIBUSB
    RegisterEngine<GCAdapter>("gcpad", {.listDevices = true, .mappable = true, .controller = true});
#endif
#ifdef ANDROID
    m_android = RegisterEngine<AndroidDriver>("android", {.listDevices = true, .mappable = true, .controller = true});
#endif
    RegisterEngine<VirtualAmiibo>("virtual_amiibo", {});
    m_virtualGamepad = RegisterEngine<VirtualGamepad>("virtual_gamepad", {.controller = true});
#ifdef HAVE_SDL
    // SDL must start before the Joy-Con driver, which uses SDL's HID API
    m_sdl = RegisterEngine<SDLDriver>("sdl", {.listDevices = true, .mappable = true, .controller = true});
    RegisterEngine<Joycons>("joycon", {.listDevices = true, .mappable = true, .controller = true});
#endif

    RegisterInputFactory("analog_from_button", std::make_shared<StickFromButton>());
}

template <typename Engine>
Engine * InputManager::RegisterEngine(const char * name, InputEngineRole role)
{
    std::shared_ptr<Engine> engine = std::make_shared<Engine>(name);
    engine->SetMappingCallback({[this](const MappingData & data) { m_mappingFactory.RegisterInput(data); }});
    RegisterInputFactory(name, std::make_shared<InputFactory>(engine));
    RegisterOutputFactory(name, std::make_shared<OutputFactory>(engine));
    m_engines.push_back({engine, role});
    return engine.get();
}

void InputManager::UnregisterEngines()
{
    UnregisterInputFactory("analog_from_button");

    m_updateEngine = nullptr;
    m_keyboard = nullptr;
    m_touchScreen = nullptr;
    m_virtualGamepad = nullptr;
#ifdef HAVE_SDL
    m_sdl = nullptr;
#endif
#ifdef ANDROID
    m_android = nullptr;
#endif

    for (InputEngineEntry & entry : m_engines)
    {
        UnregisterInputFactory(entry.engine->GetEngineName());
        UnregisterOutputFactory(entry.engine->GetEngineName());
        entry.engine.reset();
    }
    m_engines.clear();
}

InputEngine * InputManager::FindMappableEngine(const IParamPackage & params) const
{
    const char * name = params.GetString("engine", "");
    for (const InputEngineEntry & entry : m_engines)
    {
        if (entry.role.mappable && entry.engine->GetEngineName() == name)
        {
            return entry.engine.get();
        }
    }
    return nullptr;
}

void InputManager::UnloadInputDevices()
{
    for (std::unique_ptr<InputController> & controller : m_controllers)
    {
        controller->UnloadInput();
    }
    m_console.UnloadInput();
    m_devices.UnloadInput();
}

IInputController & InputManager::Controller(uint32_t player)
{
    if (player >= m_controllers.size())
    {
        player = INPUT_PLAYER_OTHER;
    }
    return *m_controllers[player];
}

void InputManager::GetConsoleState(InputConsoleState & state) const
{
    m_console.GetState(state);
}

void InputManager::GetKeyboardState(InputKeyboardState & state) const
{
    m_devices.GetKeyboardState(state);
}

void InputManager::GetMouseState(InputMouseState & state) const
{
    m_devices.GetMouseState(state);
}

IInputHost & InputManager::Host()
{
    return *this;
}

IInputConfig & InputManager::Config()
{
    return *this;
}

IInputAndroid * InputManager::Android()
{
#ifdef ANDROID
    return this;
#else
    return nullptr;
#endif
}

void InputManager::KeyboardKeyPress(int modifier, int keyIndex, int keyCode)
{
    if (m_keyboard == nullptr)
    {
        return;
    }
    m_keyboard->SetKeyboardModifiers(modifier);
    m_keyboard->PressKeyboardKey(keyIndex);
    if (keyCode != 0)
    {
        m_keyboard->PressKey(keyCode);
    }
    PumpEvents();
}

void InputManager::KeyboardKeyRelease(int modifier, int keyIndex, int keyCode)
{
    if (m_keyboard == nullptr)
    {
        return;
    }
    m_keyboard->SetKeyboardModifiers(modifier);
    m_keyboard->ReleaseKeyboardKey(keyIndex);
    if (keyCode != 0)
    {
        m_keyboard->ReleaseKey(keyCode);
    }
    PumpEvents();
}

void InputManager::PumpEvents()
{
    if (m_updateEngine != nullptr)
    {
        m_updateEngine->PumpEvents();
    }
#ifdef HAVE_SDL
    if (m_sdl != nullptr)
    {
        m_sdl->PumpEvents();
    }
#endif
}

void InputManager::SetVirtualButtonState(uint32_t player, uint32_t button, bool pressed)
{
    if (m_virtualGamepad != nullptr)
    {
        m_virtualGamepad->SetButtonState(player, static_cast<int>(button), pressed);
    }
}

void InputManager::SetVirtualAnalogState(uint32_t player, uint32_t stick, float x, float y)
{
    if (m_virtualGamepad != nullptr)
    {
        m_virtualGamepad->SetStickPosition(player, static_cast<int>(stick), x, y);
    }
}

void InputManager::SetVirtualMotionState(uint32_t player, uint64_t deltaMicroseconds, float gyroX, float gyroY, float gyroZ, float accelX, float accelY, float accelZ)
{
    if (m_virtualGamepad != nullptr)
    {
        m_virtualGamepad->SetMotionState(player, deltaMicroseconds, gyroX, gyroY, gyroZ, accelX, accelY, accelZ);
    }
}

void InputManager::TouchPressed(uint32_t finger, float x, float y)
{
    if (m_touchScreen != nullptr)
    {
        m_touchScreen->TouchPressed(x, y, finger);
    }
}

void InputManager::TouchMoved(uint32_t finger, float x, float y)
{
    if (m_touchScreen != nullptr)
    {
        m_touchScreen->TouchMoved(x, y, finger);
    }
}

void InputManager::TouchReleased(uint32_t finger)
{
    if (m_touchScreen != nullptr)
    {
        m_touchScreen->TouchReleased(finger);
    }
}

IInputMapping & InputManager::Mapping(uint32_t player)
{
    if (player >= m_controllers.size())
    {
        player = INPUT_PLAYER_OTHER;
    }
    return *m_controllers[player];
}

IParamPackageList * InputManager::GetInputDevices() const
{
    std::vector<Common::ParamPackage> devices = {
        Common::ParamPackage{{"display", "Any"}, {"engine", "any"}},
    };
    for (const InputEngineEntry & entry : m_engines)
    {
        if (entry.role.listDevices)
        {
            std::vector<Common::ParamPackage> engineDevices = entry.engine->GetInputDevices();
            devices.insert(devices.end(), engineDevices.begin(), engineDevices.end());
        }
    }
    return new IParamPackageListImpl(devices);
}

ButtonNames InputManager::GetButtonName(const IParamPackage & param) const
{
    if (!param.Has("engine") || std::strcmp(param.GetString("engine", ""), "any") == 0)
    {
        return ButtonNames::Undefined;
    }
    InputEngine * engine = FindMappableEngine(param);
    return engine != nullptr ? engine->GetUIName(param) : ButtonNames::Invalid;
}

bool InputManager::IsController(const IParamPackage & param) const
{
    const char * name = param.GetString("engine", "");
    for (const InputEngineEntry & entry : m_engines)
    {
        if (entry.role.controller && entry.engine->GetEngineName() == name)
        {
            return true;
        }
    }
    return false;
}

IButtonMappingList * InputManager::GetButtonMappingForDevice(const IParamPackage & device) const
{
    InputEngine * engine = FindMappableEngine(device);
    return new IButtonMappingListImpl(engine != nullptr ? engine->GetButtonMappingForDevice(device) : ButtonMapping{});
}

IButtonMappingList * InputManager::GetAnalogMappingForDevice(const IParamPackage & device) const
{
    InputEngine * engine = FindMappableEngine(device);
    return new IButtonMappingListImpl(engine != nullptr ? engine->GetAnalogMappingForDevice(device) : AnalogMapping{});
}

IButtonMappingList * InputManager::GetMotionMappingForDevice(const IParamPackage & device) const
{
    InputEngine * engine = FindMappableEngine(device);
    return new IButtonMappingListImpl(engine != nullptr ? engine->GetMotionMappingForDevice(device) : MotionMapping{});
}

void InputManager::BeginMapping(PollingInputType type)
{
    for (InputEngineEntry & entry : m_engines)
    {
        if (entry.role.mappable)
        {
            entry.engine->BeginConfiguration();
        }
    }
    m_mappingFactory.BeginMapping(type);
}

void InputManager::StopMapping()
{
    for (InputEngineEntry & entry : m_engines)
    {
        if (entry.role.mappable)
        {
            entry.engine->EndConfiguration();
        }
    }
    m_mappingFactory.StopMapping();
}

IParamPackage * InputManager::GetNextInput() const
{
    return new IParamPackageImpl(m_mappingFactory.GetNextInput());
}

void InputManager::RegisterController(void * j_input_device)
{
#ifdef ANDROID
    if (j_input_device == nullptr)
    {
        return;
    }
    if (m_android != nullptr)
    {
        m_android->RegisterController((jobject)j_input_device);
    }
#else
    (void)j_input_device;
#endif
}

void InputManager::SetButtonState(const char * guid, int32_t port, int32_t button_id, bool pressed)
{
#ifdef ANDROID
    if (m_android != nullptr && guid != nullptr)
    {
        m_android->SetButtonState(guid, static_cast<size_t>(port), button_id, pressed);
    }
#else
    (void)guid;
    (void)port;
    (void)button_id;
    (void)pressed;
#endif
}

void InputManager::SetAxisPosition(const char * guid, int32_t port, int32_t axis_id, float value)
{
#ifdef ANDROID
    if (m_android != nullptr && guid != nullptr)
    {
        m_android->SetAxisPosition(guid, static_cast<size_t>(port), axis_id, value);
    }
#else
    (void)guid;
    (void)port;
    (void)axis_id;
    (void)value;
#endif
}
