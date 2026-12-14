#pragma once
#include "base.h"

enum class PadTrigger : uint32_t
{
    LTrigger = 0,
    RTrigger,
    NumTriggers,
};

enum class MouseButton : uint32_t
{
    Left = 0,
    Right,
    Middle,
    Forward,
    Back,
    NumMouseButtons,
};

enum class MouseWheel : uint32_t
{
    X = 0,
    Y,
    NumMouseWheels,
};

enum class KeyboardKey : uint32_t
{
    None = 0,

    A = 4,
    B,
    C,
    D,
    E,
    F,
    G,
    H,
    I,
    J,
    K,
    L,
    M,
    N,
    O,
    P,
    Q,
    R,
    S,
    T,
    U,
    V,
    W,
    X,
    Y,
    Z,
    N1,
    N2,
    N3,
    N4,
    N5,
    N6,
    N7,
    N8,
    N9,
    N0,
    Return,
    Escape,
    Backspace,
    Tab,
    Space,
    Minus,
    Plus,
    OpenBracket,
    CloseBracket,
    Pipe,
    Tilde,
    Semicolon,
    Quote,
    Backquote,
    Comma,
    Period,
    Slash,
    CapsLockKey,

    F1,
    F2,
    F3,
    F4,
    F5,
    F6,
    F7,
    F8,
    F9,
    F10,
    F11,
    F12,

    PrintScreen,
    ScrollLockKey,
    Pause,
    Insert,
    Home,
    PageUp,
    Delete,
    End,
    PageDown,
    Right,
    Left,
    Down,
    Up,

    NumLockKey,
    KPSlash,
    KPAsterisk,
    KPMinus,
    KPPlus,
    KPEnter,
    KP1,
    KP2,
    KP3,
    KP4,
    KP5,
    KP6,
    KP7,
    KP8,
    KP9,
    KP0,
    KPDot,

    Key102,
    Compose,
    Power,
    KPEqual,

    F13,
    F14,
    F15,
    F16,
    F17,
    F18,
    F19,
    F20,
    F21,
    F22,
    F23,
    F24,

    Open,
    Help,
    Properties,
    Front,
    Stop,
    Repeat,
    Undo,
    Cut,
    Copy,
    Paste,
    Find,
    Mute,
    VolumeUp,
    VolumeDown,
    CapsLockActive,
    NumLockActive,
    ScrollLockActive,
    KPComma,

    Ro = 0x87,
    KatakanaHiragana,
    Yen,
    Henkan,
    Muhenkan,
    NumPadCommaPc98,

    HangulEnglish = 0x90,
    Hanja,
    KatakanaKey,
    HiraganaKey,
    ZenkakuHankaku,

    LeftControlKey = 0xE0,
    LeftShiftKey,
    LeftAltKey,
    LeftMetaKey,
    RightControlKey,
    RightShiftKey,
    RightAltKey,
    RightMetaKey,

    MediaPlayPause,
    MediaStopCD,
    MediaPrevious,
    MediaNext,
    MediaEject,
    MediaVolumeUp,
    MediaVolumeDown,
    MediaMute,
    MediaWebsite,
    MediaBack,
    MediaForward,
    MediaStop,
    MediaFind,
    MediaScrollUp,
    MediaScrollDown,
    MediaEdit,
    MediaSleep,
    MediaCoffee,
    MediaRefresh,
    MediaCalculator,

    NumKeyboardKeys,
};

static_assert(static_cast<uint32_t>(KeyboardKey::NumKeyboardKeys) == 0xFC, "Incorrect number of keyboard keys.");

enum class KeyboardModifier : uint32_t
{
    LeftControl = 0,
    LeftShift,
    LeftAlt,
    LeftMeta,
    RightControl,
    RightShift,
    RightAlt,
    RightMeta,
    CapsLock,
    ScrollLock,
    NumLock,
    Katakana,
    Hiragana,
    NumKeyboardMods,
};

enum class ControllerType : uint32_t
{
    ProController = 0,
    DualJoyconDetached,
    LeftJoycon,
    RightJoycon,
    Handheld,
    GameCube,
    Pokeball,
    NES,
    SNES,
    N64,
    SegaGenesis,
};

enum class NativeButtonValues : uint32_t
{
    A,
    B,
    X,
    Y,
    LStick,
    RStick,
    L,
    R,
    ZL,
    ZR,
    Plus,
    Minus,

    DLeft,
    DUp,
    DRight,
    DDown,

    SLLeft,
    SRLeft,

    Home,
    Screenshot,

    SLRight,
    SRRight,

    NumButtons,
};

enum class NativeMotionValues : uint32_t
{
    MotionLeft,
    MotionRight,

    NumMotions,
};

enum class NativeAnalogValues : uint32_t
{
    LStick,
    RStick,

    NumAnalogs,
};

enum class ButtonNames : uint32_t
{
    Undefined,
    Invalid,
    // Display the engine name instead of a button name
    Engine,
    // Display the button by value instead of a button name
    Value,

    ButtonLeft,
    ButtonRight,
    ButtonDown,
    ButtonUp,
    ButtonA,
    ButtonB,
    ButtonX,
    ButtonY,
    ButtonPlus,
    ButtonMinus,
    ButtonHome,
    ButtonCapture,
    ButtonStickL,
    ButtonStickR,
    TriggerL,
    TriggerZL,
    TriggerSL,
    TriggerR,
    TriggerZR,
    TriggerSR,

    TriggerZ,
    ButtonStart,

    L1,
    L2,
    L3,
    R1,
    R2,
    R3,
    Circle,
    Cross,
    Square,
    Triangle,
    Share,
    Options,
    Home,
    Touch,

    ButtonMouseWheel,
    ButtonBackward,
    ButtonForward,
    ButtonTask,
    ButtonExtra,
};

enum class PollingInputType
{
    None,
    Button,
    Stick,
    Motion,
    Touch
};

// What changed on a controller. The input module reports host input changes (Button to Nfc), the
// operating system reports Connected, Disconnected and Type.
enum class ControllerTriggerType : uint32_t
{
    Button,
    Stick,
    Trigger,
    Motion,
    Color,
    Battery,
    Vibration,
    IrSensor,
    RingController,
    Nfc,
    Connected,
    Disconnected,
    Type,
    All,
};

nxinterface IParamPackage
{
    virtual bool Has(const char * key) const = 0;
    virtual bool GetBool(const char * key, bool default_value) const = 0;
    virtual int32_t GetInt(const char * key, int32_t default_value) const = 0;
    virtual float GetFloat(const char * key, float default_value) const = 0;
    virtual const char * GetString(const char * key, const char * default_value) const = 0;
    virtual void SetFloat(const char * key, float value) = 0;
    virtual const char * Serialize() const = 0;

    virtual void Release() = 0;
};

nxinterface IParamPackageList
{
    virtual uint32_t GetCount() const = 0;
    virtual IParamPackage & GetParamPackage(uint32_t index) const = 0;
    virtual void Release() = 0;
};

nxinterface IButtonMappingList
{
    virtual uint32_t GetCount() const = 0;
    virtual uint32_t GetIndex(uint32_t position) const = 0;
    virtual IParamPackage & GetParamPackage(uint32_t position) const = 0;
    virtual void Release() = 0;
};

struct vec3f_t
{
    float x;
    float y;
    float z;
};

struct ControllerMotion
{
    vec3f_t accel;
    vec3f_t gyro;
    vec3f_t rotation;
    vec3f_t euler;
    vec3f_t orientation[3];
    bool atRest;
};

struct MotionState
{
    ControllerMotion motion[2];
};

struct AnalogProperties
{
    // Anything below this value will be detected as zero
    float deadzone;
    // Anything above this value will be detected as one
    float range;
    // Minimum value to be detected as active
    float threshold;
    // Drift correction applied to the raw data
    float offset;
    bool inverted;
};

struct AnalogStatus
{
    float value;
    float raw_value;
    AnalogProperties properties;
};

struct StickStatus
{
    unsigned char uuid[16];
    AnalogStatus x{};
    AnalogStatus y{};
    bool left;
    bool right;
    bool up;
    bool down;
};

struct SticksValues
{
    StickStatus status[(uint32_t)NativeAnalogValues::NumAnalogs];
};

typedef struct
{
    unsigned char uuid[16];
    bool value;
} button_status_t;

typedef void(CALL * ControllerEventCallback)(ControllerTriggerType type, void * user);

enum
{
    // Controllers are indexed like nn::hid::NpadIdType: Player1-8 are 0-7
    INPUT_MAX_PLAYERS = 10,
    INPUT_PLAYER_HANDHELD = 8,
    INPUT_PLAYER_OTHER = 9,

    INPUT_MAX_TOUCH_FINGERS = 16,
    INPUT_KEYBOARD_KEY_BYTES = 32,
    INPUT_MIFARE_BLOCKS = 16,
};

// Which part of a controller a call is for: a single Joy-Con, or every device the controller has
enum class InputDeviceIndex : uint32_t
{
    Left = 0,
    Right = 1,
    Dual = 2,
    All = 3,
};

enum class InputPollingMode : uint32_t
{
    Active,
    Passive,
    NFC,
    IR,
    Ring,
};

enum class InputDriverResult : uint32_t
{
    Success,
    WrongReply,
    Timeout,
    UnsupportedControllerType,
    HandleInUse,
    ErrorReadingData,
    ErrorWritingData,
    NoDeviceDetected,
    InvalidHandle,
    InvalidParameters,
    NotSupported,
    Disabled,
    Delayed,
    Unknown,
};

enum class InputNfcState : uint32_t
{
    Success,
    NewAmiibo,
    WaitingForAmiibo,
    AmiiboRemoved,
    InvalidTagType,
    NotSupported,
    WrongDeviceState,
    WriteFailed,
    Unknown,
};

enum class InputCameraFormat : uint32_t
{
    Size320x240,
    Size160x120,
    Size80x60,
    Size40x30,
    Size20x15,
    None,
};

// This is nn::hid::GyroscopeZeroDriftMode
enum class InputGyroscopeZeroDriftMode : uint32_t
{
    Loose = 0,
    Standard = 1,
    Tight = 2,
};

struct InputStick
{
    int32_t x;
    int32_t y;
};

// Battery level uses nn::hid::NpadBatteryLevel values
struct InputPowerInfo
{
    bool is_powered;
    bool is_charging;
    uint32_t battery_level;
};

// Colours are 0x00RRGGBB. body is 0 when the device does not report its colours.
struct InputBodyColor
{
    uint32_t body;
    uint32_t buttons;
    uint32_t left_grip;
    uint32_t right_grip;
};

// One controller's host input, already converted to the values the Switch reports
struct InputControllerState
{
    uint64_t npad_buttons;     // nn::hid::NpadButton, stick directions applied
    uint32_t debug_pad_buttons; // nn::hid::DebugPadButton
    bool home;
    bool capture;
    InputStick left_stick;     // -0x7FFF..0x7FFF, deadzone and range applied
    InputStick right_stick;
    int32_t left_trigger;      // 0..0x7FFF analog triggers, GameCube controllers only
    int32_t right_trigger;
    bool left_trigger_pressed;
    bool right_trigger_pressed;
    ControllerMotion motion[(uint32_t)NativeMotionValues::NumMotions]; // sensor fusion applied
    InputBodyColor colors[2];  // left, right
    InputPowerInfo battery[3]; // left, right, dual
    float ring_force;
};

struct InputNfcStatus
{
    InputNfcState state;
    uint8_t uuid_length;
    uint8_t protocol;
    uint8_t tag_type;
    uint8_t uuid[10];
};

struct InputMifareData
{
    uint8_t command;
    uint8_t sector;
    uint8_t key[6];
    uint8_t data[16];
};

struct InputMifareRequest
{
    InputMifareData data[INPUT_MIFARE_BLOCKS];
};

// This is nn::hid::VibrationValue
struct InputVibration
{
    float low_amplitude;
    float low_frequency;
    float high_amplitude;
    float high_frequency;
};

struct InputConsoleMotion
{
    vec3f_t accel;
    vec3f_t gyro;
    vec3f_t rotation;
    vec3f_t orientation[3];
    float quaternion[4]; // x, y, z, w
    vec3f_t gyro_bias;
    float verticalization_error;
    bool is_at_rest;
};

// This is nn::hid::TouchState without the sampling fields
struct InputTouchFinger
{
    uint64_t last_touch;
    float x;
    float y;
    uint32_t id;
    uint32_t attribute; // nn::hid::TouchAttribute
    bool pressed;
};

struct InputConsoleState
{
    InputConsoleMotion motion;
    InputTouchFinger touch[INPUT_MAX_TOUCH_FINGERS];
};

struct InputKeyboardState
{
    uint8_t keys[INPUT_KEYBOARD_KEY_BYTES]; // nn::hid::KeyboardKey bit per key
    uint32_t modifiers;                      // nn::hid::KeyboardModifier
};

struct InputMouseState
{
    uint32_t buttons; // nn::hid::MouseButton
    float x;          // 0..1 across the screen
    float y;
    int32_t wheel_x;
    int32_t wheel_y;
};

// The Switch controller a player is configured as. Colours are 0x00RRGGBB, 0 when not set.
struct InputPlayerConfig
{
    bool connected;
    ControllerType controller_type;
    uint32_t body_color_left;
    uint32_t body_color_right;
    uint32_t button_color_left;
    uint32_t button_color_right;
};

// The host side of one emulated controller, used by the operating system
nxinterface IInputController
{
    // Read by the operating system
    virtual void GetState(InputControllerState & state) const = 0;
    virtual void StatusUpdate() = 0; // once per npad update, drives motion that needs polling
    virtual uint32_t GetCameraData(uint64_t & sample, InputCameraFormat & format, uint8_t * data, uint32_t dataSize) const = 0;
    virtual void GetNfcStatus(InputNfcStatus & status) const = 0;

    // Sent by the operating system
    virtual bool SetVibration(InputDeviceIndex device, const InputVibration & vibration) = 0;
    virtual bool IsVibrationEnabled(InputDeviceIndex device) const = 0;
    virtual InputDriverResult SetPollingMode(InputDeviceIndex device, InputPollingMode mode) = 0;
    virtual bool SetCameraFormat(InputCameraFormat format) = 0;
    virtual void SetLedPattern(bool led1, bool led2, bool led3, bool led4) = 0;
    virtual void SetGyroscopeZeroDriftMode(InputGyroscopeZeroDriftMode mode) = 0;
    virtual InputNfcState SupportsNfc() const = 0;
    virtual bool StartNfcPolling() = 0;
    virtual bool StopNfcPolling() = 0;
    virtual bool ReadAmiiboData(uint8_t * data, uint32_t dataSize, uint32_t & readSize) = 0;
    virtual bool WriteNfcData(const uint8_t * data, uint32_t dataSize) = 0;
    virtual bool ReadMifareData(const InputMifareRequest & request, InputMifareRequest & outData) = 0;
    virtual bool WriteMifareData(const InputMifareRequest & request) = 0;

    // Called from host input threads
    virtual void RegisterCallback(ControllerEventCallback callback, void * userData) = 0;
    virtual void UnregisterCallback(ControllerEventCallback callback, void * userData) = 0;

    // The settings of this player: the configured controller and the mapping. These change the
    // settings in memory, they are written to disk when the settings are flushed.
    virtual void GetPlayerConfig(InputPlayerConfig & config) const = 0;
    virtual void SetPlayerConfig(const InputPlayerConfig & config) = 0;
    virtual void ReloadFromSettings() = 0; // reloads the mapping and the mapped devices
    virtual void SaveCurrentConfig() = 0;  // stores the mapping
};

// The mapping of one emulated controller, edited by the frontend
nxinterface IInputMapping
{
    virtual IParamPackageList * GetMappedDevices() const = 0;
    virtual IParamPackage * GetButtonParam(uint32_t index) const = 0;
    virtual IParamPackage * GetStickParam(uint32_t index) const = 0;
    virtual IParamPackage * GetMotionParam(uint32_t index) const = 0;
    virtual void SetButtonParam(uint32_t index, const IParamPackage & param) = 0;
    virtual void SetStickParam(uint32_t index, const IParamPackage & param) = 0;
    virtual void SetMotionParam(uint32_t index, const IParamPackage & param) = 0;
    virtual void GetButtonsStatus(button_status_t * buttons, uint32_t count) const = 0;
    virtual SticksValues GetSticksValues() const = 0;
};

// Host devices and "press a button" polling, used by the frontend to edit the mapping
nxinterface IInputConfig
{
    virtual IInputMapping & Mapping(uint32_t player) = 0;
    virtual IParamPackageList * GetInputDevices() const = 0;
    virtual ButtonNames GetButtonName(const IParamPackage & param) const = 0;
    virtual bool IsController(const IParamPackage & param) const = 0;
    virtual IButtonMappingList * GetButtonMappingForDevice(const IParamPackage & device) const = 0;
    virtual IButtonMappingList * GetAnalogMappingForDevice(const IParamPackage & device) const = 0;
    virtual IButtonMappingList * GetMotionMappingForDevice(const IParamPackage & device) const = 0;
    virtual void BeginMapping(PollingInputType type) = 0;
    virtual void StopMapping() = 0;
    virtual IParamPackage * GetNextInput() const = 0;
};

// Host input the frontend sends to the module
nxinterface IInputHost
{
    virtual void KeyboardKeyPress(int modifier, int keyIndex, int keyCode) = 0;
    virtual void KeyboardKeyRelease(int modifier, int keyIndex, int keyCode) = 0;
    virtual void PumpEvents() = 0;
    // The on screen gamepad
    virtual void SetVirtualButtonState(uint32_t player, uint32_t button, bool pressed) = 0;
    virtual void SetVirtualAnalogState(uint32_t player, uint32_t stick, float x, float y) = 0;
    // The device's own sensors: gyro in rotations per second, accelerometer in G
    virtual void SetVirtualMotionState(uint32_t player, uint64_t deltaMicroseconds, float gyroX, float gyroY, float gyroZ, float accelX, float accelY, float accelZ) = 0;
    // Positions from 0 to 1 across the emulated touch screen
    virtual void TouchPressed(uint32_t finger, float x, float y) = 0;
    virtual void TouchMoved(uint32_t finger, float x, float y) = 0;
    virtual void TouchReleased(uint32_t finger) = 0;
};

// Gamepads the Android frontend reports
nxinterface IInputAndroid
{
    virtual void RegisterController(void * j_input_device) = 0;
    virtual void SetButtonState(const char * guid, int32_t port, int32_t button_id, bool pressed) = 0;
    virtual void SetAxisPosition(const char * guid, int32_t port, int32_t axis_id, float value) = 0;
};

nxinterface IInput
{
    // The MODULE_INPUT_SPECS_VERSION the module was built with
    virtual uint16_t Version() const = 0;
    // Starts the host drivers and loads the mapped devices
    virtual void InitializeInput() = 0;
    virtual void ReloadInputDevices() = 0;

    // Read by the operating system
    virtual IInputController & Controller(uint32_t player) = 0;
    virtual void GetConsoleState(InputConsoleState & state) const = 0;
    virtual void GetKeyboardState(InputKeyboardState & state) const = 0;
    virtual void GetMouseState(InputMouseState & state) const = 0;

    // Used by the frontend
    virtual IInputHost & Host() = 0;
    virtual IInputConfig & Config() = 0;
    virtual IInputAndroid * Android() = 0; // nullptr when the module is not built for Android
};

EXPORT IInput * CALL CreateInput(ISystemModules & modules);
EXPORT void CALL DestroyInput(IInput * input);
