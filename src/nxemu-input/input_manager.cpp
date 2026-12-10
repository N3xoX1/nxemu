#include "input_manager.h"
#include "yuzu_input_common/drivers/android.h"
#include "yuzu_input_common/drivers/keyboard.h"
#include "yuzu_input_common/drivers/virtual_gamepad.h"
#include "yuzu_input_common/main.h"
#include <unordered_map>
#include <vector>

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
    m_inputSubsystem(std::make_unique<InputCommon::InputSubsystem>()),
    m_inputInitialized(false)
{
    for (uint32_t player = 0; player < m_controllers.size(); player++)
    {
        m_controllers[player] = std::make_unique<InputModule::InputController>(player);
    }
}

InputManager::~InputManager()
{
    UnloadInputDevices();
    if (m_inputInitialized)
    {
        m_inputSubsystem->Shutdown();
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
        m_inputSubsystem->Initialize();
        m_inputInitialized = true;
    }
    ReloadInputDevices();
}

void InputManager::ReloadInputDevices()
{
    for (std::unique_ptr<InputModule::InputController> & controller : m_controllers)
    {
        controller->ReloadFromSettings();
    }
    m_console.ReloadFromSettings();
    m_devices.ReloadFromSettings();
}

void InputManager::UnloadInputDevices()
{
    for (std::unique_ptr<InputModule::InputController> & controller : m_controllers)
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
    InputCommon::Keyboard * const keyboard = m_inputSubsystem->GetKeyboard();
    if (keyboard == nullptr)
    {
        return;
    }
    keyboard->SetKeyboardModifiers(modifier);
    keyboard->PressKeyboardKey(keyIndex);
    if (keyCode != 0)
    {
        keyboard->PressKey(keyCode);
    }
    m_inputSubsystem->PumpEvents();
}

void InputManager::KeyboardKeyRelease(int modifier, int keyIndex, int keyCode)
{
    InputCommon::Keyboard * const keyboard = m_inputSubsystem->GetKeyboard();
    if (keyboard == nullptr)
    {
        return;
    }
    keyboard->SetKeyboardModifiers(modifier);
    keyboard->ReleaseKeyboardKey(keyIndex);
    if (keyCode != 0)
    {
        keyboard->ReleaseKey(keyCode);
    }
    m_inputSubsystem->PumpEvents();
}

void InputManager::PumpEvents()
{
    m_inputSubsystem->PumpEvents();
}

void InputManager::SetVirtualButtonState(uint32_t player, uint32_t button, bool pressed)
{
    InputCommon::VirtualGamepad * const virtual_gamepad = m_inputSubsystem->GetVirtualGamepad();
    if (virtual_gamepad != nullptr)
    {
        virtual_gamepad->SetButtonState(player, static_cast<int>(button), pressed);
    }
}

void InputManager::SetVirtualAnalogState(uint32_t player, uint32_t stick, float x, float y)
{
    InputCommon::VirtualGamepad * const virtual_gamepad = m_inputSubsystem->GetVirtualGamepad();
    if (virtual_gamepad != nullptr)
    {
        virtual_gamepad->SetStickPosition(player, static_cast<int>(stick), x, y);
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
    return new IParamPackageListImpl(m_inputSubsystem->GetInputDevices());
}

ButtonNames InputManager::GetButtonName(const IParamPackage & param) const
{
    return m_inputSubsystem->GetButtonName(param);
}

bool InputManager::IsController(const IParamPackage & param) const
{
    return m_inputSubsystem->IsController(param);
}

IButtonMappingList * InputManager::GetButtonMappingForDevice(const IParamPackage & device) const
{
    return new IButtonMappingListImpl(m_inputSubsystem->GetButtonMappingForDevice(device));
}

IButtonMappingList * InputManager::GetAnalogMappingForDevice(const IParamPackage & device) const
{
    return new IButtonMappingListImpl(m_inputSubsystem->GetAnalogMappingForDevice(device));
}

IButtonMappingList * InputManager::GetMotionMappingForDevice(const IParamPackage & device) const
{
    return new IButtonMappingListImpl(m_inputSubsystem->GetMotionMappingForDevice(device));
}

void InputManager::BeginMapping(PollingInputType type)
{
    m_inputSubsystem->BeginMapping(type);
}

void InputManager::StopMapping()
{
    m_inputSubsystem->StopMapping();
}

IParamPackage * InputManager::GetNextInput() const
{
    return new IParamPackageImpl(m_inputSubsystem->GetNextInput());
}

void InputManager::RegisterController(void * j_input_device)
{
#ifdef ANDROID
    if (j_input_device == nullptr)
    {
        return;
    }
    InputCommon::Android * android = m_inputSubsystem->GetAndroid();
    if (android != nullptr)
    {
        android->RegisterController((jobject)j_input_device);
    }
#else
    (void)j_input_device;
#endif
}

void InputManager::SetButtonState(const char * guid, int32_t port, int32_t button_id, bool pressed)
{
#ifdef ANDROID
    InputCommon::Android * android = m_inputSubsystem->GetAndroid();
    if (android != nullptr && guid != nullptr)
    {
        android->SetButtonState(guid, static_cast<size_t>(port), button_id, pressed);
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
    InputCommon::Android * android = m_inputSubsystem->GetAndroid();
    if (android != nullptr && guid != nullptr)
    {
        android->SetAxisPosition(guid, static_cast<size_t>(port), axis_id, value);
    }
#else
    (void)guid;
    (void)port;
    (void)axis_id;
    (void)value;
#endif
}
