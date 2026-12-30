#pragma once
#include "base.h"
#include "input.h"
#include <stdint.h>

nxinterface IKernelProcess;

enum class DockedMode : uint32_t
{
    Handheld = 0,
    Docked,
};

enum class MemoryLayout : uint32_t
{
    Memory_4Gb = 0,
    Memory_6Gb,
    Memory_8Gb,
};

typedef struct CabinetParameters
{
    uint8_t tag_info[0x58];
    uint8_t register_info[0x100];
    uint8_t cabinet_mode;
} CabinetParameters;

typedef void (CALL *CabinetFinishedFn)(void * user_data, bool success, const char * amiibo_name_utf8);

nxinterface ICabinetApplet
{
    virtual void Close() = 0;
    virtual void ShowCabinetApplet(void * user_data, CabinetFinishedFn on_finished, const CabinetParameters * parameters) = 0;
};

typedef struct ControllerHostParameters
{
    int8_t min_players;
    int8_t max_players;
    bool keep_controllers_connected;
    bool enable_single_mode;
    bool enable_border_color;
    bool enable_explain_text;
    bool allow_pro_controller;
    bool allow_handheld;
    bool allow_dual_joycons;
    bool allow_left_joycon;
    bool allow_right_joycon;
    bool allow_gamecube_controller;
    uint32_t border_color_count;
    uint8_t border_colors[64][4];
    uint32_t explain_text_count;
    char explain_text[64][0x81];
} ControllerHostParameters;

typedef void (CALL *ControllerReconfigureFn)(void * user_data, bool ok);

nxinterface IControllerApplet
{
    virtual void Close() = 0;
    virtual void ReconfigureControllers(void * user_data, ControllerReconfigureFn on_complete, const ControllerHostParameters * parameters) = 0;
};

typedef void (CALL *SimpleFinishedFn)(void * user_data);

nxinterface IErrorApplet
{
    virtual void Close() = 0;
    // The code shows as category-number (e.g. 2168-0002). Category 0 is an application error: the number shows alone, in
    // decimal, and nothing shows when it is 0 too.
    virtual void ShowError(uint32_t error_category, uint32_t error_number, void * user_data, SimpleFinishedFn finished) const = 0;
    virtual void ShowErrorWithTimestamp(uint32_t error_category, uint32_t error_number, int64_t time_unix_seconds, void * user_data, SimpleFinishedFn finished) const = 0;
    virtual void ShowCustomErrorText(uint32_t error_category, uint32_t error_number, const char * dialog_text_utf8, const char * fullscreen_text_utf8, void * user_data, SimpleFinishedFn finished) const = 0;
};

nxinterface IMiiEditApplet
{
    virtual void Close() = 0;
    virtual void ShowMiiEdit(void * user_data, SimpleFinishedFn finished) const = 0;
};

typedef void (CALL *BoolFinishedFn)(void * user_data, bool ok);

nxinterface IParentalControlsApplet
{
    virtual void Close() = 0;
    virtual void VerifyPIN(void * user_data, BoolFinishedFn finished, bool suspend_future_verification_temporarily) = 0;
    virtual void VerifyPINForSettings(void * user_data, BoolFinishedFn finished) = 0;
    virtual void RegisterPIN(void * user_data, SimpleFinishedFn finished) = 0;
    virtual void ChangePIN(void * user_data, SimpleFinishedFn finished) = 0;
};

nxinterface IPhotoViewerApplet
{
    virtual void Close() = 0;
    virtual void ShowPhotosForApplication(uint64_t title_id, void * user_data, SimpleFinishedFn finished) const = 0;
    virtual void ShowAllPhotos(void * user_data, SimpleFinishedFn finished) const = 0;
};

enum class ProfileUiMode : uint32_t
{
    UserSelector = 0,
    UserCreator = 1,
    EnsureNetworkServiceAccountAvailable = 2,
    UserIconEditor = 3,
    UserNicknameEditor = 4,
    UserCreatorForStarter = 5,
    NintendoAccountAuthorizationRequestContext = 6,
    IntroduceExternalNetworkServiceAccount = 7,
    IntroduceExternalNetworkServiceAccountForRegistration = 8,
    NintendoAccountNnidLinker = 9,
    LicenseRequirementsForNetworkService = 10,
    LicenseRequirementsForNetworkServiceWithUserContextImpl = 11,
    UserCreatorForImmediateNaLoginTest = 12,
    UserQualificationPromoter = 13,
};

enum class UserSelectionPurposeHost : uint32_t
{
    General = 0,
    GameCardRegistration = 1,
    EShopLaunch = 2,
    EShopItemShow = 3,
    PicturePost = 4,
    NintendoAccountLinkage = 5,
    SettingsUpdate = 6,
    SaveDataDeletion = 7,
    UserMigration = 8,
    SaveDataTransfer = 9,
};

typedef struct ProfileDisplayHostOptions
{
    bool is_network_service_account_required;
    bool is_skip_enabled;
    bool is_system_or_launcher;
    bool is_registration_permitted;
    bool show_skip_button;
    bool additional_select;
    bool show_user_selector;
    bool is_unqualified_user_selectable;
} ProfileDisplayHostOptions;

typedef struct ProfileSelectHostParameters
{
    ProfileUiMode mode;
    uint8_t invalid_uid_list[8][16];
    ProfileDisplayHostOptions display_options;
    UserSelectionPurposeHost purpose;
} ProfileSelectHostParameters;

typedef void (CALL *ProfileSelectFinishedFn)(void * user_data, bool has_uuid, const uint8_t uuid_bytes[16]);

nxinterface IProfileSelectApplet
{
    virtual void Close() = 0;
    virtual void SelectProfile(void * user_data, ProfileSelectFinishedFn finished, const ProfileSelectHostParameters * parameters) const = 0;
};

enum class SwkbdTypeHost : uint32_t
{
    Normal = 0,
    NumberPad = 1,
    Qwerty = 2,
    Unknown3 = 3,
    Latin = 4,
    SimplifiedChinese = 5,
    TraditionalChinese = 6,
    Korean = 7,
};

enum class SwkbdPasswordModeHost : uint32_t
{
    Disabled = 0,
    Enabled = 1,
};

enum class SwkbdTextDrawTypeHost : uint32_t
{
    Line = 0,
    Box = 1,
    DownloadCode = 2,
};

enum class SwkbdResultHost : uint32_t
{
    Ok = 0,
    Cancel = 1,
};

enum class SwkbdTextCheckResultHost : uint32_t
{
    Success = 0,
    Failure = 1,
    Confirm = 2,
    Silent = 3,
};

enum class SwkbdReplyTypeHost : uint32_t
{
    FinishedInitialize = 0x0,
    Default = 0x1,
    ChangedString = 0x2,
    MovedCursor = 0x3,
    MovedTab = 0x4,
    DecidedEnter = 0x5,
    DecidedCancel = 0x6,
    ChangedStringUtf8 = 0x7,
    MovedCursorUtf8 = 0x8,
    DecidedEnterUtf8 = 0x9,
    UnsetCustomizeDic = 0xA,
    ReleasedUserWordInfo = 0xB,
    UnsetCustomizedDictionaries = 0xC,
    ChangedStringV2 = 0xD,
    MovedCursorV2 = 0xE,
    ChangedStringUtf8V2 = 0xF,
    MovedCursorUtf8V2 = 0x10,
};

typedef struct KeyboardInitializeParameters
{
    uint16_t ok_text[9];
    uint32_t ok_text_unit_count;
    uint16_t header_text[65];
    uint32_t header_text_unit_count;
    uint16_t sub_text[129];
    uint32_t sub_text_unit_count;
    uint16_t guide_text[257];
    uint32_t guide_text_unit_count;
    uint16_t initial_text[0x3EA];
    uint32_t initial_text_unit_count;
    uint16_t left_optional_symbol_key;
    uint16_t right_optional_symbol_key;
    uint32_t max_text_length;
    uint32_t min_text_length;
    int32_t initial_cursor_position;
    SwkbdTypeHost type;
    SwkbdPasswordModeHost password_mode;
    SwkbdTextDrawTypeHost text_draw_type;
    uint32_t key_disable_flags_raw;
    bool use_blur_background;
    bool enable_backspace_button;
    bool enable_return_button;
    bool disable_cancel_button;
} KeyboardInitializeHostParameters;

typedef struct InlineAppearParameters
{
    uint32_t max_text_length;
    uint32_t min_text_length;
    float key_top_scale_x;
    float key_top_scale_y;
    float key_top_translate_x;
    float key_top_translate_y;
    SwkbdTypeHost type;
    uint32_t key_disable_flags_raw;
    bool key_top_as_floating;
    bool enable_backspace_button;
    bool enable_return_button;
    bool disable_cancel_button;
} InlineAppearHostParameters;

typedef struct InlineTextHostParameters
{
    uint16_t input_text[0x3EA];
    uint32_t input_text_unit_count;
    int32_t cursor_position;
} InlineTextHostParameters;

typedef void (CALL *SwkbdSubmitNormalFn)(void * user_data, uint32_t result_raw, const uint16_t * text_utf16, uint32_t text_utf16_unit_count, bool confirmed);
typedef void (CALL *SwkbdSubmitInlineFn)(void * user_data, uint32_t reply_raw, const uint16_t * text_utf16, uint32_t text_utf16_unit_count, int32_t cursor);

nxinterface ISoftwareKeyboardApplet
{
    virtual void Close() = 0;
    virtual void InitializeKeyboard(bool is_inline, const KeyboardInitializeParameters * initialize_parameters, void * user_data_normal, SwkbdSubmitNormalFn submit_normal, void * user_data_inline, SwkbdSubmitInlineFn submit_inline) = 0;
    virtual void ShowNormalKeyboard() const = 0;
    virtual void ShowTextCheckDialog(uint32_t text_check_result_raw, const uint16_t * message_utf16, uint32_t message_utf16_unit_count) const = 0;
    virtual void ShowInlineKeyboard(const InlineAppearHostParameters * appear_parameters) const = 0;
    virtual void HideInlineKeyboard() const = 0;
    virtual void InlineTextChanged(const InlineTextHostParameters * text_parameters) const = 0;
    virtual void ExitKeyboard() const = 0;
};

enum class WebExitReasonHost : uint32_t
{
    EndButtonPressed = 0,
    BackButtonPressed = 1,
    ExitRequested = 2,
    CallbackURL = 3,
    WindowClosed = 4,
    ErrorDialog = 7,
};

typedef void (CALL *ExtractRomFsFn)(void * user_data);
typedef void (CALL *OpenWebPageFn)(void * user_data, uint32_t exit_reason_raw, const char * last_url_utf8);

nxinterface IWebBrowserApplet
{
    virtual void Close() = 0;
    virtual void OpenLocalWebPage(const char * local_url_utf8, void * extract_user_data, ExtractRomFsFn extract_romfs, void * open_user_data, OpenWebPageFn open_callback) const = 0;
    virtual void OpenExternalWebPage(const char * external_url_utf8, void * user_data, OpenWebPageFn callback) const = 0;
};

enum class StorageId : uint8_t 
{
    None = 0,
    Host = 1,
    GameCard = 2,
    NandSystem = 3,
    NandUser = 4,
    SdCard = 5,
};

// This is nn::hid::NpadIdType
enum class NpadIdType : uint32_t
{
    Player1 = 0x0,
    Player2 = 0x1,
    Player3 = 0x2,
    Player4 = 0x3,
    Player5 = 0x4,
    Player6 = 0x5,
    Player7 = 0x6,
    Player8 = 0x7,
    Other = 0x10,
    Handheld = 0x20,

    Invalid = 0xFFFFFFFF,
};

// This is nn::hid::NpadStyleIndex
enum class NpadStyleIndex : uint8_t {
    None = 0,
    Fullkey = 3,
    Handheld = 4,
    HandheldNES = 4,
    JoyconDual = 5,
    JoyconLeft = 6,
    JoyconRight = 7,
    GameCube = 8,
    Pokeball = 9,
    NES = 10,
    SNES = 12,
    N64 = 13,
    SegaGenesis = 14,
    SystemExt = 32,
    System = 33,
    MaxNpadType = 34,
};

// This is nn::hid::NpadStyleSet
enum class NpadStyleSet : uint32_t {
    None = 0,
    Fullkey = 1U << 0,
    Handheld = 1U << 1,
    JoyDual = 1U << 2,
    JoyLeft = 1U << 3,
    JoyRight = 1U << 4,
    Gc = 1U << 5,
    Palma = 1U << 6,
    Lark = 1U << 7,
    HandheldLark = 1U << 8,
    Lucia = 1U << 9,
    Lagoon = 1U << 10,
    Lager = 1U << 11,
    SystemExt = 1U << 29,
    System = 1U << 30,

    All = 0xFFFFFFFFU,
};

struct PerfStatsResults
{
    /// System FPS (LCD VBlanks) in Hz
    double system_fps;
    /// Average game FPS (GPU frame renders) in Hz
    double average_game_fps;
    /// Walltime per system frame, in seconds, excluding any waits
    double frametime;
    /// Ratio of walltime / emulated time elapsed
    double emulation_speed;
    /// Longest time between two game frames since the last reset, in seconds; 0 when not measured
    double longest_game_frame;
};

nxinterface IDeviceMemory
{
    virtual const uint8_t * BackingBasePointer() const = 0;
    virtual uint64_t BackingSize() const = 0;
    virtual uint8_t * VirtualBasePointer() = 0;
    virtual void EnableDirectMappedAddress() = 0;
    virtual void MarkBackingPinned(uint64_t physical_offset, uint64_t length) const = 0;
    virtual void UnmarkBackingPinned(uint64_t physical_offset, uint64_t length) const = 0;
};

nxinterface ICacheInvalidator
{
    virtual void OnCacheInvalidation(uint64_t address, uint32_t size) = 0;
    // The CPU wrote somewhere in the range, not necessarily all of it
    virtual void OnCoarseCacheInvalidation(uint64_t address, uint32_t size) = 0;
};

typedef void (*ExecuteProgramCallback)(uint32_t program_index, void * userData);
typedef void (*ExitCallback)(void * userData);
typedef bool (*EmulationPrepareCallback)(void * userData);
typedef void (*UserChannelEntryCallback)(const uint8_t * data, uint32_t size, void * userData);

// The Switch side of one controller: whether it is connected and as which style
nxinterface IEmulatedController
{
    virtual void Connect() = 0;
    virtual void Disconnect() = 0;
    virtual bool IsConnected() const = 0;
    virtual NpadStyleIndex GetNpadStyleIndex() const = 0;
    virtual void SetNpadStyleIndex(NpadStyleIndex npad_type) = 0;
    virtual void SaveCurrentConfig() = 0;
    virtual void ReloadFromSettings() = 0;
};

enum
{
    HOST_PROFILE_UUID_SIZE = 16,
    HOST_PROFILE_USERNAME_SIZE = 32,
    HOST_PROFILE_MAX_USERS = 8,
};

typedef struct HostProfileInfo
{
    uint8_t uuid[HOST_PROFILE_UUID_SIZE];
    char username[HOST_PROFILE_USERNAME_SIZE + 1];
} HostProfileInfo;

// A process can only be given the SVCs 0x00..0xBF, on Switch 1 and Switch 2.
enum : uint32_t
{
    FUNCTION_HOOK_SVC_FIRST = 0x4E80,
    FUNCTION_HOOK_SVC_LAST = 0x4EBF,
};

// source is the cheat file's owner (its mod folder); master codes are not listed.
typedef void (*CheatEntryVisitor)(uint32_t id, const char * source, const char * name, bool enabled, void * context);

enum : uint32_t
{
    CHEAT_FILE_TEXT_MAX_BATCH_BYTES = 8 * 1024 * 1024,
};

struct CheatFileText
{
    const char * name;
    const char * text;
    uint32_t size;
    const char * source;   // mod folder that owns the file
    const char * disabled; // names of the cheats saved as off, one per line
};

// A recording of what the player does, frame by frame (docs/input-movies.md)
enum class InputMovieMode : uint32_t
{
    None,
    Record,
    Play,
};

struct InputMovieStatus
{
    InputMovieMode mode;
    bool finished; // the last one was played to its end
    bool can_end;  // the same, or it shows its last frame and has nothing more to press: the game may end now
    bool waits_for_state; // it goes on when the state that it starts with is loaded
    uint64_t frame;
    uint64_t frame_count; // only while playing
    char error[256];      // why the last one stopped before its end, for the user
};

nxinterface IOperatingSystem
{
    virtual bool Initialize() = 0;
    virtual void StartEmulationThread(EmulationPrepareCallback prepare, void * userData) = 0;
    virtual void ShutDown() = 0;
    virtual bool IsShuttingDown() const = 0;
    virtual bool IsPoweredOn() const = 0;
    virtual void ShutdownMainProcess() = 0;
    virtual bool SetupCurrentProcess(uint64_t codeSize, const IProgramMetadata & metaData, uint64_t aslr_space_start, uint64_t & baseAddress, uint64_t & processID, bool is_hbl) = 0;
    virtual IKernelProcess * CurrentProcess() = 0;
    virtual void StartApplicationProcess(int32_t priority, int64_t stackSize, uint32_t version, StorageId baseGameStorageId, StorageId updateStorageId, uint8_t * nacpData, uint32_t nacpDataLen) = 0;
    virtual bool LoadModule(const IModuleInfo & module, uint64_t baseAddress) = 0;
    virtual IDeviceMemory & DeviceMemory() = 0;
    virtual void GatherGPUDirtyMemory(ICacheInvalidator * invalidator) = 0;
    virtual uint64_t GetGPUTicks() = 0;
    virtual uint64_t GetProgramId() = 0;
    virtual bool GetExitLocked() const = 0;
    virtual void GameFrameEnd() = 0;
    virtual void RegisterHostThread() = 0;
    virtual IEmulatedController & GetEmulatedController(NpadIdType index) = 0;
    virtual NpadStyleSet GetSupportedStyleTag() const = 0;
    virtual PerfStatsResults GetAndResetPerfStats() = 0;
    virtual void MeasureGameFrames(bool measure) = 0;
    virtual uint32_t GameFrameTimes(float * times, uint32_t maxCount) = 0;
    virtual void SetEmulationPaused(bool paused) = 0;
    virtual bool IsEmulationPaused() const = 0;
    virtual void SetFrontendApplets(ICabinetApplet * cabinet, IControllerApplet * controller, IErrorApplet * error, IMiiEditApplet * mii_edit, IParentalControlsApplet * parental_controls, IPhotoViewerApplet * photo_viewer, IProfileSelectApplet * profile_select, ISoftwareKeyboardApplet * software_keyboard, IWebBrowserApplet * web_browser) = 0;
    virtual uint32_t GetProfileCount() const = 0;
    virtual bool GetProfile(uint32_t index, HostProfileInfo * profile) const = 0;
    virtual bool CreateProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const char * username_utf8, HostProfileInfo * out_profile) = 0;
    virtual bool RenameProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const char * username_utf8) = 0;
    virtual bool RemoveProfile(const uint8_t uuid[HOST_PROFILE_UUID_SIZE]) = 0;
    virtual bool SetProfileImage(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], const uint8_t * image_data, uint32_t image_size) = 0;
    virtual bool GetProfileImagePath(const uint8_t uuid[HOST_PROFILE_UUID_SIZE], char * out_path, uint32_t out_path_size) const = 0;
    virtual void SetApplicationLaunchParameters(int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type) = 0;
    virtual void RegisterExecuteProgramCallback(ExecuteProgramCallback callback, void * userData) = 0;
    virtual void RegisterExitCallback(ExitCallback callback, void * userData) = 0;
    virtual void ExportUserChannel(UserChannelEntryCallback callback, void * userData) = 0;
    virtual void PushUserChannelEntry(const uint8_t * data, uint32_t size) = 0;
    virtual void SetFrameStepAddress(uint64_t address) = 0;
    // Publish CPU writes without announcing a new GPU submission.
    virtual void GatherGPUDirtyMemoryForReadback(ICacheInvalidator * invalidator) = 0;
    // Guest memory the process working set counts more than once (mapped at several addresses)
    virtual uint64_t DuplicateResidentMemory() = 0;
    virtual bool LoadCheats(uint64_t process_id, const uint8_t build_id[32],
                            uint64_t main_address, uint64_t main_size,
                            const CheatFileText * files, uint32_t count, bool reload) = 0;
    virtual void VisitCheats(CheatEntryVisitor visitor, void * context) = 0;
    virtual bool SetCheatEnabled(uint32_t id, bool enabled) = 0;
    // Saves or loads the state of the running game. Takes up to a few seconds: not for the thread of the
    // interface, nor while the game is started, stopped, paused or continued. On failure returns false
    // and writes the reason, for the user.
    virtual bool SaveState(const char * path_utf8, char * error, uint32_t error_size) = 0;
    virtual bool LoadState(const char * path_utf8, char * error, uint32_t error_size) = 0;
    // Before the game is prepared, a movie begins with the game: it also sets the clock and the random numbers that
    // the game starts with. While the game runs, it begins when the next state is saved (Record) or its state is
    // loaded (Play).
    // On failure returns false and writes the reason, for the user.
    virtual bool StartInputMovie(InputMovieMode mode, const char * path_utf8, char * error, uint32_t error_size) = 0;
    virtual void StopInputMovie() = 0;
    virtual void GetInputMovieStatus(InputMovieStatus & status) const = 0;
};

EXPORT IOperatingSystem * CALL CreateOperatingSystem(ISystemModules & modules);
EXPORT void CALL DestroyOperatingSystem(IOperatingSystem * operatingSystem);
