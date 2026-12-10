#include "software_keyboard.h"
#include "rml_events.h"
#include <nxemu/ui/host/sdl_input.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Tween.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu/ui/i18n/translation.h>
#include <yuzu_common/string_util.h>

namespace
{
// Whether the key types a character, which then comes as a text event. Ctrl, Alt or the system key make a shortcut
// instead; AltGr (right Alt, or Ctrl+Alt on Windows) still types.
bool ProducesText(const SDL_KeyboardEvent & event)
{
    const SDL_Keymod mod = event.mod;
    if ((mod & SDL_KMOD_GUI) != 0 || ((mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT)) != 0 && (mod & (SDL_KMOD_RALT | SDL_KMOD_MODE)) == 0))
    {
        return false;
    }
    const SDL_Keycode key = event.key;
    if ((key & SDLK_SCANCODE_MASK) == 0)
    {
        return key >= SDLK_SPACE && key != SDLK_DELETE;
    }
    switch (key)
    {
    case SDLK_KP_DIVIDE:
    case SDLK_KP_MULTIPLY:
    case SDLK_KP_MINUS:
    case SDLK_KP_PLUS:
        return true;
    default:
        return ((key >= SDLK_KP_1 && key <= SDLK_KP_0) || key == SDLK_KP_PERIOD) && (mod & SDL_KMOD_NUM) != 0;
    }
}

// The firmware draws its keyboard on the console's 1280x720 screen; every length below is in those pixels, which the
// screen's em is set to. Key positions are relative to the keyboard panel, the lower 400 pixels.
constexpr float kScreenWidth = 1280.0f;
constexpr float kScreenHeight = 720.0f;

// Character pages: eleven key columns 96 pixels apart, then a wider one for backspace, return and OK. Each cell is a
// key cap and half the 4 pixel gap around it.
constexpr float kKeyLeft = 52.0f;
constexpr float kKeyPitch = 96.0f;
constexpr float kWideKeyLeft = 1108.0f;
constexpr float kWideKeyWidth = 120.0f;
constexpr float kKeyTop = 13.0f;
constexpr float kRowPitch = 63.75f;
constexpr int kQwertyRows = 5;
constexpr int kQwertyColumns = 12;
constexpr int kPageColumn = 2;

// Number pad: three digit columns and one for backspace and OK, centred.
constexpr float kPadLeft[] = {361.0f, 547.0f, 733.0f, 919.0f};
constexpr float kPadWidth[] = {186.0f, 186.0f, 186.0f, 120.0f};
constexpr float kPadTop = 18.0f;
constexpr float kPadHeight = 72.0f;
constexpr int kPadRows = 4;
constexpr int kPadColumns = 4;

// The four character rows of each page, lower case first; a zero is an empty key.
constexpr const char16_t * kLetterRows[] = {u"1234567890-", u"qwertyuiop/", u"asdfghjkl:'", u"zxcvbnm,.?!"};
constexpr const char16_t * kShiftedLetterRows[] = {u"#£€$%^&*()_", u"QWERTYUIOP@", u"ASDFGHJKL;\"", u"ZXCVBNM<>+="};
constexpr const char16_t * kSymbolRows[] = {u"1234567890-", u"!@#$%^&*()_", u"~`=\\+{}|[]\0", u"<>;:\"',.?/\0"};
constexpr const char16_t * kAccentRows[] = {u"àáâãäåæāăąç", u"ćċčðďǆǳèéêë", u"ēęěğġģħìíîï", u"īįıĳķĺļľł\0\0"};
constexpr const char16_t * kMoreAccentRows[] = {u"ñńņňòóôõöøœ", u"őōŕřšßśşþťţ", u"ùúûüūůűųýÿź", u"żž\0\0\0\0\0\0\0\0\0"};

// The letter pages of the firmware's keyboards, lower case then shifted, read from its own screens.
constexpr const char16_t * kUsShiftedRows[] = {u"#[]$%^&*()_", u"QWERTYUIOP@", u"ASDFGHJKL;\"", u"ZXCVBNM<>+="};
constexpr const char16_t * kFrenchRows[] = {u"1234567890-", u"azertyuiop'", u"qsdfghjklm;", u"wxcvbn,.!?:"};
constexpr const char16_t * kFrenchShiftedRows[] = {u"@%&#*^°+÷=_", u"AZERTYUIOP/", u"QSDFGHJKLM€", u"WXCVBN()«»\""};
constexpr const char16_t * kCanadianFrenchRows[] = {u"1234567890@", u"qwertyuiop'", u"asdfghjkl;:", u"zxcvbnm,.!?"};
constexpr const char16_t * kCanadianFrenchShiftedRows[] = {u"#[]$%&*()_-", u"QWERTYUIOP=", u"ASDFGHJKL+/", u"ZXCVBNM«»\"\\"};
constexpr const char16_t * kGermanRows[] = {u"1234567890ß", u"qwertzuiopü", u"asdfghjklöä", u"yxcvbnm,.-+"};
constexpr const char16_t * kGermanShiftedRows[] = {u"!\"@€%&/()=?", u"QWERTZUIOPÜ", u"ASDFGHJKLÖÄ", u"YXCVBNM;:_*"};
constexpr const char16_t * kSpanishRows[] = {u"1234567890@", u"qwertyuiop\"", u"asdfghjklñ\\", u"zxcvbnm,.-º"};
constexpr const char16_t * kSpanishShiftedRows[] = {u"¡!¿?()$€&=@", u"QWERTYUIOP%", u"ASDFGHJKLÑ/", u"ZXCVBNM;:_ª"};
constexpr const char16_t * kLatinSpanishRows[] = {u"1234567890@", u"qwertyuiop\"", u"asdfghjklñ\\", u"zxcvbnm,.-*"};
constexpr const char16_t * kLatinSpanishShiftedRows[] = {u"¡!¿?()$ºª=#", u"QWERTYUIOP%", u"ASDFGHJKLÑ/", u"ZXCVBNM;:_&"};
constexpr const char16_t * kItalianRows[] = {u"1234567890'", u"qwertyuiop°", u"asdfghjkl@#", u"zxcvbnm,.[]"};
constexpr const char16_t * kItalianShiftedRows[] = {u"!\"£$%&/()=?", u"QWERTYUIOP*", u"ASDFGHJKL€_", u"ZXCVBNM;:+-"};
constexpr const char16_t * kQzertyRows[] = {u"£$\"'(-€@#&)", u"qzertyuiop+", u"asdfghjklm*", u"wxcvbn,;:[]"};
constexpr const char16_t * kQzertyShiftedRows[] = {u"1234567890°", u"QZERTYUIOP=", u"ASDFGHJKLM%", u"WXCVBN?./!-"};
constexpr const char16_t * kDutchRows[] = {u"1234567890-", u"qwertyuiop=", u"asdfghjkl;'", u"zxcvbnm,./\\"};
constexpr const char16_t * kDutchShiftedRows[] = {u"!@#$%^&*()_", u"QWERTYUIOP+", u"ASDFGHJKL:\"", u"ZXCVBNM<>?€"};
constexpr const char16_t * kPortugueseRows[] = {u"1234567890=", u"qwertyuiopº", u"asdfghjklçª", u"zxcvbnm,.-+"};
constexpr const char16_t * kPortugueseShiftedRows[] = {u"!\"#€%&()?[]", u"QWERTYUIOP@", u"ASDFGHJKLÇ*", u"ZXCVBNM;:_£"};
constexpr const char16_t * kRussianRows[] = {u"1234567890ъ", u"йцукенгшщзх", u"фывапролджэ", u"ячсмитьбюё."};
constexpr const char16_t * kRussianShiftedRows[] = {u"!?\":;()-_@Ъ", u"ЙЦУКЕНГШЩЗХ", u"ФЫВАПРОЛДЖЭ", u"ЯЧСМИТЬБЮЁ,"};

// The keyboards the globe key offers, in the firmware's order, each with its letter pages. The symbol and accent pages
// are shared; a keyboard without accents has one key that swaps its letters and the symbols.
struct KeyboardLayout
{
    const char * name;
    const char16_t * const * rows;
    const char16_t * const * shiftedRows;
    bool accents;
};
constexpr KeyboardLayout kLayouts[] = {
    {"English (UK)", kLetterRows, kShiftedLetterRows, true},
    {"English (US)", kLetterRows, kUsShiftedRows, true},
    {"Fran\xC3\xA7" "ais", kFrenchRows, kFrenchShiftedRows, true},
    {"Fran\xC3\xA7" "ais (Canada)", kCanadianFrenchRows, kCanadianFrenchShiftedRows, true},
    {"Deutsch", kGermanRows, kGermanShiftedRows, true},
    {"Espa\xC3\xB1" "ol (Espa\xC3\xB1" "a)", kSpanishRows, kSpanishShiftedRows, true},
    {"Espa\xC3\xB1" "ol (Latinoam\xC3\xA9" "rica)", kLatinSpanishRows, kLatinSpanishShiftedRows, true},
    {"Italiano", kItalianRows, kItalianShiftedRows, true},
    {"Italiano (QZERTY)", kQzertyRows, kQzertyShiftedRows, true},
    {"Nederlands", kDutchRows, kDutchShiftedRows, true},
    {"Portugu\xC3\xAA" "s", kPortugueseRows, kPortugueseShiftedRows, true},
    {"\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9", kRussianRows, kRussianShiftedRows, false},
    {"\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9 (\xD0\xBB\xD0\xB0\xD1\x82\xD0\xB8\xD0\xBD\xD0\xB8\xD1\x86\xD0\xB0)", kLetterRows, kShiftedLetterRows, true},
};
constexpr int kLayoutCount = static_cast<int>(std::size(kLayouts));
// The layout list, in console pixels: one line, the space above its first line, and the height between its rules.
constexpr float kLayoutLine = 61.0f;
constexpr float kLayoutMargin = 40.0f;
constexpr float kLayoutView = 255.0f;

// The keyboard the console's language starts with, as on the console; the languages without one of their own use
// English (US).
int LanguageLayout()
{
    // Indexed by the console language list of the core settings.
    constexpr int kLanguageLayouts[] = {
        1,  // Japanese
        1,  // English (US)
        2,  // French
        4,  // German
        7,  // Italian
        5,  // Spanish
        1,  // Chinese
        1,  // Korean
        9,  // Dutch
        10, // Portuguese
        11, // Russian
        1,  // Taiwanese
        0,  // English (UK)
        3,  // French (Canada)
        6,  // Spanish (Latin America)
        1,  // Simplified Chinese
        1,  // Traditional Chinese
        10, // Portuguese (Brazil)
    };
    const int32_t language = SettingsStore::GetInstance().GetInt(NXCoreSetting::SystemLanguageIndex);
    return language >= 0 && language < static_cast<int32_t>(std::size(kLanguageLayouts)) ? kLanguageLayouts[language] : 1;
}

bool UsesKeyboard(IParamPackage * param)
{
    if (param == nullptr)
    {
        return false;
    }
    const char * text = param->Serialize();
    const bool keyboard = text != nullptr && std::strstr(text, "keyboard") != nullptr;
    param->Release();
    return keyboard;
}

// Whether a connected player has a button or stick on the host keyboard.
bool KeyboardDrivesController(ISystemModules & modules)
{
    IOperatingSystem & os = modules.OperatingSystem();
    for (NpadIdType id : {NpadIdType::Player1, NpadIdType::Player2, NpadIdType::Player3, NpadIdType::Player4, NpadIdType::Player5, NpadIdType::Player6,
                          NpadIdType::Player7, NpadIdType::Player8, NpadIdType::Handheld})
    {
        if (!os.GetEmulatedController(id).IsConnected())
        {
            continue;
        }
        const IInputMapping & pad = AppletMapping(modules, id);
        for (uint32_t index = 0; index < static_cast<uint32_t>(NativeButtonValues::NumButtons); ++index)
        {
            if (UsesKeyboard(pad.GetButtonParam(index)))
            {
                return true;
            }
        }
        for (uint32_t index = 0; index < static_cast<uint32_t>(NativeAnalogValues::NumAnalogs); ++index)
        {
            if (UsesKeyboard(pad.GetStickParam(index)))
            {
                return true;
            }
        }
    }
    return false;
}

// Upper case of the Latin letters on the accent pages.
char16_t Upper(char16_t c)
{
    if ((c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= u'a' && c <= u'z'))
    {
        return static_cast<char16_t>(c - 0x20);
    }
    switch (c)
    {
    case 0xFF: return 0x178;
    case 0x131: return 0x130;
    // The digraphs take their title case, as the console shows them.
    case 0x1C6: return 0x1C5;
    case 0x1F3: return 0x1F2;
    default: break;
    }
    const bool evenUpper = (c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177);
    const bool oddUpper = (c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E);
    if ((evenUpper && (c & 1) != 0) || (oddUpper && (c & 1) == 0))
    {
        return static_cast<char16_t>(c - 1);
    }
    return c;
}

// What a key shows: the digraph letters are drawn as their two letters, which every font has.
std::u16string Label(char16_t c)
{
    switch (c)
    {
    case 0x1C4: return u"DŽ";
    case 0x1C6: return u"dž";
    case 0x1F1: return u"DZ";
    case 0x1F3: return u"dz";
    default: return std::u16string(1, c);
    }
}

// nn::swkbd::KeyDisableFlags
constexpr uint32_t kDisableSpace = 1u << 1;
constexpr uint32_t kDisableAt = 1u << 2;
constexpr uint32_t kDisablePercent = 1u << 3;
constexpr uint32_t kDisableSlash = 1u << 4;
constexpr uint32_t kDisableBackslash = 1u << 5;
constexpr uint32_t kDisableNumbers = 1u << 6;
constexpr uint32_t kDisableUsername = 1u << 8;

std::string Escape(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text)
    {
        switch (c)
        {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c; break;
        }
    }
    return out;
}

bool IsHighSurrogate(char16_t c)
{
    return c >= 0xD800 && c <= 0xDBFF;
}

bool IsLowSurrogate(char16_t c)
{
    return c >= 0xDC00 && c <= 0xDFFF;
}

// The games' text is UTF-16 and counted in its units; a character outside the BMP is two of them.
size_t PreviousCharacter(std::u16string_view text, size_t position)
{
    if (position >= 2 && IsLowSurrogate(text[position - 1]) && IsHighSurrogate(text[position - 2]))
    {
        return position - 2;
    }
    return position > 0 ? position - 1 : 0;
}

size_t NextCharacter(std::u16string_view text, size_t position)
{
    if (position + 1 < text.size() && IsHighSurrogate(text[position]) && IsLowSurrogate(text[position + 1]))
    {
        return position + 2;
    }
    return std::min(position + 1, text.size());
}

// A position that does not fall between the two halves of a character.
size_t CharacterBoundary(std::u16string_view text, size_t position)
{
    position = std::min(position, text.size());
    if (position > 0 && position < text.size() && IsHighSurrogate(text[position - 1]) && IsLowSurrogate(text[position]))
    {
        return position - 1;
    }
    return position;
}

std::string Escape(std::u16string_view text)
{
    // A game can hand over half a character; the conversion would refuse it.
    std::u16string valid;
    valid.reserve(text.size());
    for (size_t index = 0; index < text.size(); index = NextCharacter(text, index))
    {
        const size_t next = NextCharacter(text, index);
        if (next - index == 2 || (!IsHighSurrogate(text[index]) && !IsLowSurrogate(text[index])))
        {
            valid.append(text.substr(index, next - index));
        }
    }
    return Escape(Common::UTF16ToUTF8(valid));
}

std::string Em(float value)
{
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.2fem", value);
    return buffer;
}

std::string LegendItem(const char * action, const std::string & icon, const std::string & label)
{
    return std::string("<div class=\"osk-legend-item\" data-action=\"") + action + "\">" + icon + label + "</div>";
}

std::string LegendText(const std::string & text)
{
    return "<span>" + Escape(text) + "</span>";
}

std::u16string FromHost(const uint16_t * text, uint32_t count)
{
    if (text == nullptr || count == 0)
    {
        return {};
    }
    return std::u16string(reinterpret_cast<const char16_t *>(text), count);
}

SoftwareKeyboard::Config ConfigFromHost(const KeyboardInitializeParameters & parameters)
{
    SoftwareKeyboard::Config config;
    config.okText = FromHost(parameters.ok_text, parameters.ok_text_unit_count);
    config.header = FromHost(parameters.header_text, parameters.header_text_unit_count);
    config.sub = FromHost(parameters.sub_text, parameters.sub_text_unit_count);
    config.guide = FromHost(parameters.guide_text, parameters.guide_text_unit_count);
    config.initial = FromHost(parameters.initial_text, parameters.initial_text_unit_count);
    config.leftSymbol = static_cast<char16_t>(parameters.left_optional_symbol_key);
    config.rightSymbol = static_cast<char16_t>(parameters.right_optional_symbol_key);
    config.maxLength = parameters.max_text_length != 0 ? parameters.max_text_length : 500;
    config.minLength = std::min(parameters.min_text_length, config.maxLength);
    config.cursor = parameters.initial_cursor_position;
    config.type = parameters.type;
    config.password = parameters.password_mode == SwkbdPasswordModeHost::Enabled;
    config.drawType = parameters.text_draw_type;
    config.disableFlags = parameters.key_disable_flags_raw;
    config.backspace = parameters.enable_backspace_button;
    config.returnKey = parameters.enable_return_button;
    config.disableCancel = parameters.disable_cancel_button;
    return config;
}
} // namespace

SoftwareKeyboard::SoftwareKeyboard(Rml::Element * host) :
    m_host(host)
{
    BuildDocument();
}

SoftwareKeyboard::~SoftwareKeyboard()
{
    // What holds the background may already be gone; its images go with it.
    m_releaseBackdrop = nullptr;
    Abandon();
}

void SoftwareKeyboard::Push(Command command) const
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    m_commands.push_back(std::move(command));
}

void SoftwareKeyboard::Close()
{
    Command command{Command::Type::Close};
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = m_generation;
        // The game asked the keyboard to go away: a prompt still waiting for an answer is
        // cancelled, which ends the applet, and nothing reaches it from the interface any more.
        if (m_submitNormal != nullptr)
        {
            m_submitNormal(m_normalUser, static_cast<uint32_t>(SwkbdResultHost::Cancel), nullptr, 0, false);
        }
        m_submitNormal = nullptr;
        m_submitInline = nullptr;
        m_normalUser = nullptr;
        m_inlineUser = nullptr;
    }
    Push(std::move(command));
}

void SoftwareKeyboard::InitializeKeyboard(bool is_inline, const KeyboardInitializeParameters * initialize_parameters, void * user_data_normal, SwkbdSubmitNormalFn submit_normal, void * user_data_inline, SwkbdSubmitInlineFn submit_inline)
{
    Command command{Command::Type::Initialize};
    command.isInline = is_inline;
    if (initialize_parameters != nullptr)
    {
        command.config = ConfigFromHost(*initialize_parameters);
    }
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = ++m_generation;
        m_normalUser = user_data_normal;
        m_submitNormal = submit_normal;
        m_inlineUser = user_data_inline;
        m_submitInline = submit_inline;
    }
    Push(std::move(command));
}

void SoftwareKeyboard::ShowNormalKeyboard() const
{
    Command command{Command::Type::ShowNormal};
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = m_generation;
    }
    Push(std::move(command));
}

void SoftwareKeyboard::ShowTextCheckDialog(uint32_t text_check_result_raw, const uint16_t * message_utf16, uint32_t message_utf16_unit_count) const
{
    Command command{Command::Type::TextCheck};
    command.textCheck = text_check_result_raw;
    command.text = FromHost(message_utf16, message_utf16_unit_count);
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = m_generation;
    }
    Push(std::move(command));
}

void SoftwareKeyboard::ShowInlineKeyboard(const InlineAppearHostParameters * appear_parameters) const
{
    Command command{Command::Type::ShowInline};
    if (appear_parameters != nullptr)
    {
        command.config.maxLength = appear_parameters->max_text_length;
        command.config.minLength = appear_parameters->min_text_length;
        command.config.type = appear_parameters->type;
        command.config.disableFlags = appear_parameters->key_disable_flags_raw;
        command.config.backspace = appear_parameters->enable_backspace_button;
        command.config.returnKey = appear_parameters->enable_return_button;
        command.config.disableCancel = appear_parameters->disable_cancel_button;
    }
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = m_generation;
    }
    Push(std::move(command));
}

void SoftwareKeyboard::HideInlineKeyboard() const
{
    Command command{Command::Type::HideInline};
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = m_generation;
    }
    Push(std::move(command));
}

void SoftwareKeyboard::InlineTextChanged(const InlineTextHostParameters * text_parameters) const
{
    if (text_parameters == nullptr)
    {
        return;
    }
    Command command{Command::Type::InlineText};
    command.text = FromHost(text_parameters->input_text, text_parameters->input_text_unit_count);
    command.cursor = text_parameters->cursor_position;
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = m_generation;
    }
    Push(std::move(command));
}

void SoftwareKeyboard::ExitKeyboard() const
{
    Command command{Command::Type::Exit};
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = m_generation;
        m_submitNormal = nullptr;
        m_submitInline = nullptr;
        m_normalUser = nullptr;
        m_inlineUser = nullptr;
    }
    Push(std::move(command));
}

void SoftwareKeyboard::SubmitNormal(SwkbdResultHost result, bool confirmed)
{
    std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
    if (m_submitNormal == nullptr || m_generation != m_shownGeneration)
    {
        return;
    }
    m_submitNormal(m_normalUser, static_cast<uint32_t>(result), reinterpret_cast<const uint16_t *>(m_text.data()), static_cast<uint32_t>(m_text.size()), confirmed);
}

void SoftwareKeyboard::SubmitInline(SwkbdReplyTypeHost reply)
{
    std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
    if (m_submitInline == nullptr || m_generation != m_shownGeneration)
    {
        return;
    }
    m_submitInline(m_inlineUser, static_cast<uint32_t>(reply), reinterpret_cast<const uint16_t *>(m_text.data()), static_cast<uint32_t>(m_text.size()), m_cursor);
}

void SoftwareKeyboard::Abandon()
{
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        ++m_generation;
        m_submitNormal = nullptr;
        m_submitInline = nullptr;
        m_normalUser = nullptr;
        m_inlineUser = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_commands.clear();
    }
    Hide();
}

void SoftwareKeyboard::Apply(const Command & command)
{
    if (command.type == Command::Type::Initialize)
    {
        m_shownGeneration = command.generation;
        m_config = command.config;
        m_text = m_config.initial.substr(0, CharacterBoundary(m_config.initial, m_config.maxLength));
        m_cursor = std::clamp<int32_t>(m_config.cursor, 0, static_cast<int32_t>(m_text.size()));
        m_waiting = false;
        Hide();
        m_owner = command.isInline ? Owner::Inline : Owner::Normal;
        m_visible = false;
        return;
    }
    if (command.generation != m_shownGeneration)
    {
        return;
    }
    switch (command.type)
    {
    case Command::Type::ShowNormal:
        m_waiting = false;
        Show(Owner::Normal);
        break;
    case Command::Type::TextCheck:
        m_dialogKind = static_cast<SwkbdTextCheckResultHost>(command.textCheck);
        m_dialogMessage = command.text;
        if (m_dialogKind == SwkbdTextCheckResultHost::Failure || m_dialogKind == SwkbdTextCheckResultHost::Confirm)
        {
            m_dialogShown = true;
            m_dialogFocus = DialogButton::Ok;
            Show(Owner::Normal);
        }
        else
        {
            m_waiting = false;
        }
        break;
    case Command::Type::ShowInline:
        m_config.maxLength = command.config.maxLength != 0 ? command.config.maxLength : m_config.maxLength;
        m_config.minLength = std::min(command.config.minLength, m_config.maxLength);
        m_config.type = command.config.type;
        m_config.disableFlags = command.config.disableFlags;
        m_config.backspace = command.config.backspace;
        m_config.returnKey = command.config.returnKey;
        m_config.disableCancel = command.config.disableCancel;
        Show(Owner::Inline);
        break;
    case Command::Type::HideInline:
        if (m_owner == Owner::Inline)
        {
            Hide();
            m_owner = Owner::Inline;
        }
        break;
    case Command::Type::InlineText:
        m_text = command.text;
        m_cursor = std::clamp<int32_t>(command.cursor, 0, static_cast<int32_t>(m_text.size()));
        Render();
        break;
    case Command::Type::Exit:
    case Command::Type::Close:
        if (m_owner == Owner::Normal || m_owner == Owner::Inline)
        {
            Hide();
        }
        break;
    default:
        break;
    }
}

void SoftwareKeyboard::Show(Owner owner)
{
    const bool numberPad = m_config.type == SwkbdTypeHost::NumberPad;
    if (!m_visible || m_owner != owner)
    {
        m_page = numberPad ? Page::NumberPad : Page::Letters;
        m_shift = false;
        m_capsLock = false;
        m_layoutsShown = false;
        m_row = 0;
        m_column = 0;
        m_dialogShown = m_dialogShown && owner == Owner::Normal;
        m_input.Reset();
        m_keyboardPad = -1;
        if (!m_layoutPicked)
        {
            // The console's language chooses until the user picks one with the globe key.
            m_layout = LanguageLayout();
        }
    }
    else if ((m_page == Page::NumberPad) != numberPad)
    {
        m_page = numberPad ? Page::NumberPad : Page::Letters;
        m_row = 0;
        m_column = 0;
    }
    if (owner == Owner::Normal && m_backdropSource.empty() && m_captureBackdrop && m_backdrop != nullptr)
    {
        // As on the console, the full keyboard covers the game's last picture, blurred and still.
        m_backdropSource = m_captureBackdrop();
        if (!m_backdropSource.empty())
        {
            m_backdrop->SetAttribute("src", m_backdropSource);
        }
    }
    if (m_backdrop != nullptr)
    {
        m_backdrop->SetClass("shown", owner == Owner::Normal && !m_backdropSource.empty());
    }
    m_owner = owner;
    m_visible = true;
    m_keysDirty = true;
    if (!m_textInput)
    {
        if (SDL_Window * window = SDL_GetKeyboardFocus())
        {
            SDL_StartTextInput(window);
            m_textInput = true;
        }
    }
    Render();
}

void SoftwareKeyboard::SetBackdrop(std::function<std::string()> capture, std::function<void(const std::string &)> release)
{
    m_captureBackdrop = std::move(capture);
    m_releaseBackdrop = std::move(release);
}

void SoftwareKeyboard::ReleaseBackdrop()
{
    if (m_backdropSource.empty())
    {
        return;
    }
    if (m_backdrop != nullptr)
    {
        m_backdrop->SetClass("shown", false);
        m_backdrop->RemoveAttribute("src");
    }
    if (m_releaseBackdrop)
    {
        m_releaseBackdrop(m_backdropSource);
    }
    m_backdropSource.clear();
}

void SoftwareKeyboard::Hide()
{
    if (m_textInput)
    {
        if (SDL_Window * window = SDL_GetKeyboardFocus())
        {
            SDL_StopTextInput(window);
        }
        m_textInput = false;
    }
    m_visible = false;
    m_dialogShown = false;
    m_layoutsShown = false;
    m_waiting = false;
    m_owner = Owner::None;
    // Their key-up now goes to the game by the usual path; kept here, the next press would be taken as still held.
    m_controllerKeys.clear();
    m_dropText = false;
    m_hostShift = false;
    ReleaseBackdrop();
    if (m_screen != nullptr)
    {
        m_screen->SetClass("shown", false);
    }
    if (m_host != nullptr)
    {
        m_host->SetClass("shown", false);
    }
}

void SoftwareKeyboard::Update(ISystemModules * modules)
{
    std::deque<Command> commands;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        commands.swap(m_commands);
    }
    for (const Command & command : commands)
    {
        Apply(command);
    }
    if (!m_visible)
    {
        return;
    }
    if (modules == nullptr)
    {
        // The game was stopped: go at once rather than when its modules are released.
        Abandon();
        return;
    }
    LayoutScreen();
    const std::vector<AppletButton> pressed = m_input.Poll(*modules);
    if (!m_input.Held(AppletButton::B))
    {
        m_backErased = false;
    }
    for (AppletButton button : pressed)
    {
        if (!m_visible)
        {
            break;
        }
        Press(button);
    }
    if (m_visible && (m_input.ActiveController() != m_legendController || m_input.ActiveStyle() != m_legendStyle))
    {
        RenderLegend();
    }
}

void SoftwareKeyboard::BuildDocument()
{
    if (m_host == nullptr)
    {
        return;
    }
    m_host->SetInnerRML(
        "<div id=\"osk-screen\">"
        "<img id=\"osk-backdrop\" />"
        "<div id=\"osk-top\">"
        "<div id=\"osk-header\" />"
        "<div id=\"osk-sub\" />"
        "<div id=\"osk-field\" />"
        "<div id=\"osk-count\" />"
        "<div id=\"osk-underline\" />"
        "<div id=\"osk-top-dim\" />"
        "</div>"
        "<div id=\"osk-bottom\">"
        "<div id=\"osk-keys\" />"
        "<div id=\"osk-legend\" />"
        "</div>"
        "<div id=\"osk-layouts\"><div id=\"osk-layouts-title\" /><div id=\"osk-layouts-rule\" />"
        "<div id=\"osk-layout-view\"><div id=\"osk-layout-list\" /><div id=\"osk-layout-scroll\" /></div>"
        "<div id=\"osk-layouts-rule-bottom\" /></div>"
        "<div id=\"osk-dialog\"><div class=\"osk-dialog-box\"><div id=\"osk-dialog-text\" /><div id=\"osk-dialog-buttons\" /></div></div>"
        "</div>");
    m_screen = m_host->GetElementById("osk-screen");
    m_top = m_host->GetElementById("osk-top");
    m_bottom = m_host->GetElementById("osk-bottom");
    m_keysHost = m_host->GetElementById("osk-keys");
    m_legend = m_host->GetElementById("osk-legend");
    m_header = m_host->GetElementById("osk-header");
    m_sub = m_host->GetElementById("osk-sub");
    m_field = m_host->GetElementById("osk-field");
    m_count = m_host->GetElementById("osk-count");
    m_dialog = m_host->GetElementById("osk-dialog");
    m_dialogText = m_host->GetElementById("osk-dialog-text");
    m_dialogButtons = m_host->GetElementById("osk-dialog-buttons");
    m_backdrop = m_host->GetElementById("osk-backdrop");
    m_layouts = m_host->GetElementById("osk-layouts");
    m_layoutList = m_host->GetElementById("osk-layout-list");
    m_layoutScrollBar = m_host->GetElementById("osk-layout-scroll");
    if (Rml::Element * title = m_host->GetElementById("osk-layouts-title"))
    {
        title->SetInnerRML(Escape(Tr("Select Keyboard")));
    }

    const auto keyIndex = [](Rml::Event & event) -> int {
        Rml::Element * key = UiEvents::ClosestWithClass(event.GetTargetElement(), "osk-key");
        return key != nullptr ? key->GetAttribute<int>("data-key", -1) : -1;
    };
    UiEvents::Listen(m_keysHost, "mousemove", [this, keyIndex](Rml::Event & event) {
        // The keys are rebuilt under a still pointer when the page or the case changes: only a pointer that moves
        // chooses a key.
        const Rml::Vector2f mouse = event.GetUnprojectedMouseScreenPos();
        if (mouse.x == m_mouseX && mouse.y == m_mouseY)
        {
            return;
        }
        m_mouseX = mouse.x;
        m_mouseY = mouse.y;
        const int index = keyIndex(event);
        if (index >= 0 && static_cast<size_t>(index) < m_keys.size() && !m_dialogShown && !m_layoutsShown)
        {
            const Key & key = m_keys[index];
            if (m_grid[m_row][m_column] != index)
            {
                m_row = key.row;
                m_column = key.column;
                RenderKeys();
            }
        }
    });
    UiEvents::Listen(m_keysHost, "click", [this, keyIndex](Rml::Event & event) {
        const int index = keyIndex(event);
        if (index >= 0 && static_cast<size_t>(index) < m_keys.size() && !m_dialogShown && !m_layoutsShown)
        {
            m_row = m_keys[index].row;
            m_column = m_keys[index].column;
            PressKey(static_cast<size_t>(index));
        }
    });
    UiEvents::Listen(m_dialogButtons, "click", [this](Rml::Event & event) {
        Rml::Element * button = UiEvents::ClosestWithClass(event.GetTargetElement(), "osk-dialog-button");
        if (button != nullptr)
        {
            CloseDialog(button->GetId() == "osk-dialog-cancel" ? DialogButton::Cancel : DialogButton::Ok);
        }
    });
    UiEvents::Listen(m_legend, "click", [this](Rml::Event & event) {
        Rml::Element * item = UiEvents::ClosestWithClass(event.GetTargetElement(), "osk-legend-item");
        if (item == nullptr)
        {
            return;
        }
        const std::string action = item->GetAttribute<Rml::String>("data-action", "");
        if (action == "cancel")
        {
            Cancel();
        }
        else if (action == "select")
        {
            Press(AppletButton::A);
        }
        else if (action == "back")
        {
            CloseLayouts(false);
        }
        else if (action == "ok")
        {
            CloseLayouts(true);
        }
        else if (action == "shift")
        {
            ToggleShift();
        }
        else if (action == "left")
        {
            MoveCursor(-1);
        }
        else if (action == "right")
        {
            MoveCursor(1);
        }
    });
    UiEvents::Listen(m_layoutList, "mousemove", [this](Rml::Event & event) {
        // The list slides and is rebuilt under a still pointer: only a pointer that moves takes the focus, or the
        // line under it would take back the focus the controller just moved.
        const Rml::Vector2f mouse = event.GetUnprojectedMouseScreenPos();
        if (mouse.x == m_mouseX && mouse.y == m_mouseY)
        {
            return;
        }
        m_mouseX = mouse.x;
        m_mouseY = mouse.y;
        Rml::Element * item = UiEvents::ClosestWithClass(event.GetTargetElement(), "osk-layout");
        if (item != nullptr && m_layoutsShown)
        {
            const int index = item->GetAttribute<int>("data-layout", 0);
            if (index != m_layoutFocus)
            {
                m_layoutFocus = index;
                RenderLayouts();
            }
        }
    });
    UiEvents::Listen(m_layoutList, "click", [this](Rml::Event & event) {
        Rml::Element * item = UiEvents::ClosestWithClass(event.GetTargetElement(), "osk-layout");
        if (item != nullptr && m_layoutsShown)
        {
            m_layoutFocus = item->GetAttribute<int>("data-layout", 0);
            CloseLayouts(true);
        }
    });
}

void SoftwareKeyboard::BuildKeys()
{
    m_keys.clear();
    if (m_page == Page::NumberPad)
    {
        m_grid.assign(kPadRows, std::vector<int>(kPadColumns, -1));
        const char16_t digits[3][3] = {{u'1', u'2', u'3'}, {u'4', u'5', u'6'}, {u'7', u'8', u'9'}};
        for (int row = 0; row < 3; ++row)
        {
            for (int column = 0; column < 3; ++column)
            {
                m_keys.push_back({KeyKind::Char, digits[row][column], row, column});
            }
        }
        if (m_config.leftSymbol != 0)
        {
            m_keys.push_back({KeyKind::Char, m_config.leftSymbol, 3, 0});
        }
        m_keys.push_back({KeyKind::Char, u'0', 3, 1});
        if (m_config.rightSymbol != 0)
        {
            m_keys.push_back({KeyKind::Char, m_config.rightSymbol, 3, 2});
        }
        m_keys.push_back({KeyKind::Backspace, 0, 0, 3});
        m_keys.push_back({KeyKind::Ok, 0, 1, 3, 3, 1});
    }
    else
    {
        m_grid.assign(kQwertyRows, std::vector<int>(kQwertyColumns, -1));
        if (!kLayouts[m_layout].accents && (m_page == Page::Accents || m_page == Page::MoreAccents))
        {
            m_page = Page::Letters;
        }
        const bool upper = m_shift || m_capsLock || m_hostShift;
        const char16_t * const * rows = kLayouts[m_layout].rows;
        switch (m_page)
        {
        case Page::Symbols: rows = kSymbolRows; break;
        case Page::Accents: rows = kAccentRows; break;
        case Page::MoreAccents: rows = kMoreAccentRows; break;
        default: rows = upper ? kLayouts[m_layout].shiftedRows : kLayouts[m_layout].rows; break;
        }
        for (int row = 0; row < 4; ++row)
        {
            for (int column = 0; column < 11; ++column)
            {
                char16_t c = rows[row][column];
                if (upper && (m_page == Page::Accents || m_page == Page::MoreAccents))
                {
                    c = Upper(c);
                }
                m_keys.push_back({KeyKind::Char, c, row, column});
            }
        }
        m_keys.push_back({KeyKind::Backspace, 0, 0, 11});
        m_keys.push_back({KeyKind::Return, u'\n', 1, 11, 2, 1});
        m_keys.push_back({KeyKind::Ok, 0, 3, 11, 2, 1});
        m_keys.push_back({KeyKind::Globe, 0, 4, 0});
        m_keys.push_back({KeyKind::Shift, 0, 4, 1});
        if (kLayouts[m_layout].accents)
        {
            const Page pages[] = {Page::Letters, Page::Symbols, Page::Accents, Page::MoreAccents};
            for (int index = 0; index < 4; ++index)
            {
                Key key{KeyKind::Page, 0, 4, kPageColumn + index};
                key.page = pages[index];
                m_keys.push_back(key);
            }
            m_keys.push_back({KeyKind::Space, u' ', 4, 6, 1, 5});
        }
        else
        {
            // As on the console, a layout without accent pages has one key that swaps letters and symbols,
            // and a wider space bar.
            Key key{KeyKind::Page, 0, 4, kPageColumn};
            key.page = m_page == Page::Symbols ? Page::Letters : Page::Symbols;
            m_keys.push_back(key);
            m_keys.push_back({KeyKind::Space, u' ', 4, kPageColumn + 1, 1, 11 - kPageColumn - 1});
        }
    }
    for (size_t index = 0; index < m_keys.size(); ++index)
    {
        const Key & key = m_keys[index];
        for (int row = key.row; row < key.row + key.rows; ++row)
        {
            for (int column = key.column; column < key.column + key.columns; ++column)
            {
                m_grid[row][column] = static_cast<int>(index);
            }
        }
    }
    m_row = std::min<int>(m_row, static_cast<int>(m_grid.size()) - 1);
    m_column = std::min<int>(m_column, static_cast<int>(m_grid[0].size()) - 1);
    if (m_grid[m_row][m_column] < 0)
    {
        m_row = 0;
        m_column = 0;
    }

    const bool accentPages = m_page == Page::NumberPad || kLayouts[m_layout].accents;
    auto pageLabel = [this](Page page) -> const char * {
        switch (page)
        {
        case Page::Symbols: return "#+=";
        case Page::Accents: return "&#192;&#193;&#194;";
        case Page::MoreAccents: return "&#209;&#323;&#325;";
        default: return kLayouts[m_layout].accents ? "ABC" : "&#1040;&#1041;&#1042;";
        }
    };
    std::string rml;
    for (size_t index = 0; index < m_keys.size(); ++index)
    {
        const Key & key = m_keys[index];
        float left, top, width, height;
        if (m_page == Page::NumberPad)
        {
            left = kPadLeft[key.column];
            width = kPadWidth[key.column];
            top = kPadTop + key.row * kPadHeight;
            height = kPadHeight * key.rows;
        }
        else
        {
            left = key.column < 11 ? kKeyLeft + key.column * kKeyPitch : kWideKeyLeft;
            width = key.column < 11 ? kKeyPitch * key.columns : kWideKeyWidth;
            top = kKeyTop + key.row * kRowPitch;
            height = kRowPitch * key.rows - 0.75f;
        }
        std::string kind;
        std::string content;
        switch (key.kind)
        {
        case KeyKind::Char:
            if (key.text != 0)
            {
                content = "<span class=\"osk-label\">" + Escape(Label(key.text)) + "</span>";
            }
            break;
        case KeyKind::Backspace:
            kind = " osk-dark osk-backspace";
            content = "<img class=\"osk-icon osk-backspace-icon\" src=\"images/osk/backspace.png\" />" + AppletButtonRml("b", "osk-corner");
            break;
        case KeyKind::Return:
            kind = " osk-special";
            content = "<span class=\"osk-label osk-small\">" + Escape(Tr("Return")) + "</span>";
            break;
        case KeyKind::Ok:
            kind = " osk-ok";
            content = "<span class=\"osk-label osk-ok-text\" />" + AppletButtonRml("plus", "osk-corner");
            break;
        case KeyKind::Shift:
            kind = " osk-special osk-shift";
            content = "<div class=\"osk-caps-light\" /><img class=\"osk-icon osk-shift-icon\" src=\"images/osk/shift.png\" />";
            break;
        case KeyKind::Space:
            kind = " osk-special";
            content = "<span class=\"osk-label osk-space\">" + Escape(Tr("Space")) + "</span>" + AppletButtonRml("y", "osk-corner");
            break;
        case KeyKind::Globe:
            kind = " osk-special";
            content = "<img class=\"osk-icon osk-globe-icon\" src=\"images/osk/globe.png\" />";
            break;
        case KeyKind::Page:
            kind = " osk-special osk-page";
            content = std::string("<span class=\"osk-label osk-page-label\">") + pageLabel(key.page) + "</span><div class=\"osk-page-mark\" />";
            break;
        }
        rml += "<div class=\"osk-key" + kind + "\" id=\"osk-key-" + std::to_string(index) + "\" data-key=\"" + std::to_string(index) + "\" style=\"left: " + Em(left) +
               "; top: " + Em(top) + "; width: " + Em(width) + "; height: " + Em(height) + ";\"><div class=\"osk-cap\">" + content + "</div></div>";
    }
    if (accentPages && m_page != Page::NumberPad)
    {
        // The page keys are one strip, split by thin lines.
        for (int index = 1; index < 4; ++index)
        {
            const float x = kKeyLeft + (kPageColumn + index) * kKeyPitch;
            rml += "<div class=\"osk-page-split\" style=\"left: " + Em(x - 2.0f) + "; top: " + Em(kKeyTop + 4 * kRowPitch + 2.0f) + ";\"><div /></div>";
        }
    }
    m_keysHost->SetInnerRML(rml);
    m_keyElements.clear();
    for (size_t index = 0; index < m_keys.size(); ++index)
    {
        m_keyElements.push_back(m_keysHost->GetElementById("osk-key-" + std::to_string(index)));
    }
    m_keysDirty = false;
}

void SoftwareKeyboard::LayoutScreen()
{
    if (m_screen == nullptr || m_host == nullptr)
    {
        return;
    }
    const Rml::Vector2f area = m_host->GetBox().GetSize(Rml::BoxArea::Border);
    if (area.x <= 0.0f || area.y <= 0.0f || (area.x == m_layoutWidth && area.y == m_layoutHeight))
    {
        return;
    }
    m_layoutWidth = area.x;
    m_layoutHeight = area.y;
    // The game keeps the console's 16:9 picture inside the area; the keyboard covers that picture.
    float width = area.x;
    float height = width * kScreenHeight / kScreenWidth;
    if (height > area.y)
    {
        height = area.y;
        width = height * kScreenWidth / kScreenHeight;
    }
    m_screen->SetProperty(Rml::PropertyId::Left, Rml::Property(std::floor((area.x - width) / 2.0f), Rml::Unit::PX));
    m_screen->SetProperty(Rml::PropertyId::Top, Rml::Property(std::floor((area.y - height) / 2.0f), Rml::Unit::PX));
    m_screen->SetProperty(Rml::PropertyId::Width, Rml::Property(std::round(width), Rml::Unit::PX));
    m_screen->SetProperty(Rml::PropertyId::Height, Rml::Property(std::round(height), Rml::Unit::PX));
    // One em is one pixel of the console's screen.
    m_screen->SetProperty(Rml::PropertyId::FontSize, Rml::Property(height / kScreenHeight, Rml::Unit::PX));
}

void SoftwareKeyboard::Render()
{
    if (!m_visible || m_screen == nullptr)
    {
        return;
    }
    if (m_keysDirty)
    {
        BuildKeys();
    }
    m_host->SetClass("shown", true);
    m_screen->SetClass("shown", true);
    m_screen->SetClass("inline", m_owner == Owner::Inline);
    m_screen->SetClass("box", m_config.drawType == SwkbdTextDrawTypeHost::Box && m_owner != Owner::Inline);
    m_screen->SetClass("numpad", m_page == Page::NumberPad);
    m_screen->SetClass("waiting", m_waiting);
    m_screen->SetClass("layouts", m_layoutsShown);
    m_header->SetInnerRML(Escape(m_config.header));
    m_sub->SetInnerRML(Escape(m_config.sub));
    RenderText();
    RenderKeys();
    RenderLegend();
    RenderLayouts();
    RenderDialog();
}

void SoftwareKeyboard::RenderText()
{
    if (m_owner == Owner::Inline)
    {
        return;
    }
    std::u16string shown = m_text;
    size_t cursor = CharacterBoundary(m_text, static_cast<size_t>(std::max<int32_t>(m_cursor, 0)));
    if (m_config.password)
    {
        // One dot per character, whatever its length in UTF-16.
        shown.clear();
        size_t dotsBeforeCursor = 0;
        for (size_t index = 0; index < m_text.size(); index = NextCharacter(m_text, index))
        {
            dotsBeforeCursor += index < cursor ? 1 : 0;
            shown += u'●';
        }
        cursor = dotsBeforeCursor;
    }
    std::string rml;
    if (shown.empty() && !m_config.guide.empty())
    {
        rml = "<span class=\"osk-caret\" /><span class=\"osk-guide\">" + Escape(m_config.guide) + "</span>";
    }
    else
    {
        rml = "<span>" + Escape(std::u16string_view(shown).substr(0, cursor)) + "</span><span class=\"osk-caret\" /><span>" +
              Escape(std::u16string_view(shown).substr(cursor)) + "</span>";
    }
    m_field->SetInnerRML(rml);
    m_count->SetInnerRML(std::to_string(m_text.size()) + "/" + std::to_string(m_config.maxLength));
    // The console shows a full text with a white count.
    m_count->SetClass("full", m_text.size() >= m_config.maxLength);
}

bool SoftwareKeyboard::KeyEnabled(const Key & key) const
{
    switch (key.kind)
    {
    case KeyKind::Backspace:
        return m_config.backspace && m_cursor > 0;
    case KeyKind::Return:
        return m_config.returnKey && m_text.size() < m_config.maxLength;
    case KeyKind::Ok:
        return m_text.size() >= m_config.minLength;
    case KeyKind::Shift:
        return PageHasCase();
    case KeyKind::Globe:
    case KeyKind::Page:
        return true;
    case KeyKind::Space:
    case KeyKind::Char:
        return key.text != 0 && Allowed(key.text);
    }
    return true;
}

bool SoftwareKeyboard::Allowed(char16_t c) const
{
    const uint32_t flags = m_config.disableFlags;
    if (c == u' ' && (flags & kDisableSpace) != 0)
    {
        return false;
    }
    if (c == u'@' && (flags & (kDisableAt | kDisableUsername)) != 0)
    {
        return false;
    }
    if (c == u'%' && (flags & (kDisablePercent | kDisableUsername)) != 0)
    {
        return false;
    }
    if (c == u'/' && (flags & kDisableSlash) != 0)
    {
        return false;
    }
    if (c == u'\\' && (flags & (kDisableBackslash | kDisableUsername)) != 0)
    {
        return false;
    }
    const bool digit = c >= u'0' && c <= u'9';
    if (digit && (flags & kDisableNumbers) != 0)
    {
        return false;
    }
    if (m_config.type == SwkbdTypeHost::NumberPad)
    {
        return digit || (c != 0 && (c == m_config.leftSymbol || c == m_config.rightSymbol));
    }
    if (c == u'\n')
    {
        return m_config.returnKey;
    }
    return c >= 0x20;
}

void SoftwareKeyboard::RenderKeys()
{
    const int selected = m_grid.empty() || m_layoutsShown ? -1 : m_grid[m_row][m_column];
    for (size_t index = 0; index < m_keys.size(); ++index)
    {
        Rml::Element * element = m_keyElements[index];
        if (element == nullptr)
        {
            continue;
        }
        const Key & key = m_keys[index];
        element->SetClass("selected", static_cast<int>(index) == selected && !m_dialogShown);
        element->SetClass("disabled", !KeyEnabled(key));
        if (key.kind == KeyKind::Shift)
        {
            element->SetClass("on", m_shift || m_capsLock || m_hostShift);
            element->SetClass("locked", m_capsLock);
            if (Rml::Element * icon = element->QuerySelector(".osk-shift-icon"))
            {
                icon->SetAttribute("src", m_shift || m_capsLock || m_hostShift ? "images/osk/shift-on.png" : "images/osk/shift.png");
            }
        }
        else if (key.kind == KeyKind::Page)
        {
            element->SetClass("current", key.page == m_page);
        }
        else if (key.kind == KeyKind::Ok)
        {
            if (Rml::Element * label = element->QuerySelector(".osk-ok-text"))
            {
                label->SetInnerRML(m_config.okText.empty() ? Escape(Tr("OK")) : Escape(m_config.okText));
            }
        }
    }
}

void SoftwareKeyboard::RenderLegend()
{
    // The controller in use, with its player lights, then what the buttons do.
    m_legendController = m_input.ActiveController();
    m_legendStyle = m_input.ActiveStyle();
    std::string rml = AppletControllerRml(m_legendController, m_legendStyle) + "<div class=\"osk-legend-spacer\" />";
    if (m_layoutsShown)
    {
        rml += LegendItem("back", AppletButtonRml("b"), LegendText(Tr("Back")));
        rml += LegendItem("ok", AppletButtonRml("a"), LegendText(Tr("OK")));
        m_legend->SetInnerRML(rml);
        return;
    }
    rml += LegendItem("left", AppletButtonRml("l", "osk-shoulder"), "<img class=\"osk-arrow\" src=\"images/osk/arrow-left.png\" />");
    rml += LegendItem("right", AppletButtonRml("r", "osk-shoulder"), "<img class=\"osk-arrow\" src=\"images/osk/arrow-right.png\" />");
    if (PageHasCase())
    {
        const std::string shift = m_capsLock ? Tr("Caps Lock Off") : m_shift ? Tr("Caps Lock") : Tr("Shift");
        rml += LegendItem("shift", "<img class=\"osk-stick\" src=\"images/osk/stick.png\" />", LegendText(shift));
    }
    if (!m_config.disableCancel)
    {
        rml += LegendItem("cancel", AppletButtonRml("x"), LegendText(Tr("Cancel")));
    }
    rml += LegendItem("select", AppletButtonRml("a"), LegendText(Tr("Enter")));
    m_legend->SetInnerRML(rml);
}

void SoftwareKeyboard::RenderLayouts()
{
    m_layouts->SetClass("shown", m_layoutsShown);
    if (!m_layoutsShown)
    {
        return;
    }
    std::string rml;
    for (int index = 0; index < kLayoutCount; ++index)
    {
        std::string classes = "osk-layout";
        if (index == m_layoutFocus)
        {
            classes += " selected";
        }
        if (index == m_layout)
        {
            classes += " current";
        }
        rml += "<div class=\"" + classes + "\" data-layout=\"" + std::to_string(index) + "\"><div class=\"osk-layout-ring\" /><span>" +
               Escape(std::string_view(kLayouts[index].name)) + "</span><div class=\"osk-layout-check\"><img src=\"images/osk/check.png\" /></div></div>";
    }
    m_layoutList->SetInnerRML(rml);
}

void SoftwareKeyboard::ScrollLayouts(bool slide)
{
    // As on the console, the focused layout stays on the second line and the list slides under it, without passing
    // its first or last layout.
    const float content = kLayoutCount * kLayoutLine + 2 * kLayoutMargin;
    const float lowest = std::min(kLayoutMargin, kLayoutView - kLayoutMargin - kLayoutCount * kLayoutLine);
    const float scroll = std::clamp(kLayoutMargin + kLayoutLine - m_layoutFocus * kLayoutLine, lowest, kLayoutMargin);
    const float thumb = content > kLayoutView ? kLayoutView * kLayoutView / content : 0.0f;
    const float thumbTop = content > kLayoutView ? (kLayoutMargin - scroll) * (kLayoutView - thumb) / (content - kLayoutView) : 0.0f;
    if (m_layoutScrollBar != nullptr)
    {
        m_layoutScrollBar->SetClass("shown", thumb > 0.0f);
        m_layoutScrollBar->SetProperty(Rml::PropertyId::Height, Rml::Property(thumb, Rml::Unit::EM));
    }
    if (slide && scroll == m_layoutScroll)
    {
        return;
    }
    m_layoutScroll = scroll;
    if (slide)
    {
        const Rml::Tween tween(Rml::Tween::Cubic, Rml::Tween::Out);
        m_layoutList->Animate(Rml::PropertyId::Top, Rml::Property(scroll, Rml::Unit::EM), 0.15f, tween);
        if (m_layoutScrollBar != nullptr)
        {
            m_layoutScrollBar->Animate(Rml::PropertyId::Top, Rml::Property(thumbTop, Rml::Unit::EM), 0.15f, tween);
        }
    }
    else
    {
        m_layoutList->SetProperty(Rml::PropertyId::Top, Rml::Property(scroll, Rml::Unit::EM));
        if (m_layoutScrollBar != nullptr)
        {
            m_layoutScrollBar->SetProperty(Rml::PropertyId::Top, Rml::Property(thumbTop, Rml::Unit::EM));
        }
    }
}

void SoftwareKeyboard::RenderDialog()
{
    m_dialog->SetClass("shown", m_dialogShown);
    if (!m_dialogShown)
    {
        return;
    }
    m_dialogText->SetInnerRML(Escape(m_dialogMessage));
    std::string rml;
    if (m_dialogKind == SwkbdTextCheckResultHost::Confirm)
    {
        rml += std::string("<div class=\"osk-dialog-button") + (m_dialogFocus == DialogButton::Cancel ? " selected" : "") + "\" id=\"osk-dialog-cancel\">" +
               Escape(Tr("Cancel")) + "</div>";
    }
    rml += std::string("<div class=\"osk-dialog-button") + (m_dialogFocus == DialogButton::Ok ? " selected" : "") + "\" id=\"osk-dialog-ok\">" + Escape(Tr("OK")) +
           "</div>";
    m_dialogButtons->SetInnerRML(rml);
}

void SoftwareKeyboard::Press(AppletButton button)
{
    if (m_dialogShown)
    {
        switch (button)
        {
        case AppletButton::Left:
        case AppletButton::Right:
            if (m_dialogKind == SwkbdTextCheckResultHost::Confirm)
            {
                m_dialogFocus = m_dialogFocus == DialogButton::Ok ? DialogButton::Cancel : DialogButton::Ok;
                RenderDialog();
            }
            break;
        case AppletButton::A:
            CloseDialog(m_dialogFocus);
            break;
        case AppletButton::B:
            CloseDialog(m_dialogKind == SwkbdTextCheckResultHost::Confirm ? DialogButton::Cancel : DialogButton::Ok);
            break;
        default:
            break;
        }
        return;
    }
    if (m_waiting)
    {
        return;
    }
    if (m_layoutsShown)
    {
        switch (button)
        {
        case AppletButton::Up:
        case AppletButton::Down:
        {
            // The console's list stops at its ends instead of wrapping.
            const int focus = std::clamp(m_layoutFocus + (button == AppletButton::Up ? -1 : 1), 0, kLayoutCount - 1);
            if (focus != m_layoutFocus)
            {
                m_layoutFocus = focus;
                RenderLayouts();
                ScrollLayouts(true);
            }
            break;
        }
        case AppletButton::A:
            CloseLayouts(true);
            break;
        case AppletButton::B:
            CloseLayouts(false);
            break;
        default:
            break;
        }
        return;
    }
    switch (button)
    {
    case AppletButton::A:
        if (!m_grid.empty() && m_grid[m_row][m_column] >= 0)
        {
            PressKey(static_cast<size_t>(m_grid[m_row][m_column]));
        }
        break;
    case AppletButton::B:
        // Held B keeps erasing; once the text is gone, a new press closes the keyboard as on the console.
        if (!m_text.empty())
        {
            Backspace();
            m_backErased = true;
        }
        else if (!m_backErased)
        {
            Cancel();
        }
        break;
    case AppletButton::X:
        Cancel();
        break;
    case AppletButton::Y:
        if (m_page != Page::NumberPad && Allowed(u' '))
        {
            Insert(u" ");
        }
        break;
    case AppletButton::LStick:
    case AppletButton::RStick:
        ToggleShift();
        break;
    case AppletButton::L:
        MoveCursor(-1);
        break;
    case AppletButton::R:
        MoveCursor(1);
        break;
    case AppletButton::Plus:
        Accept();
        break;
    case AppletButton::Left:
        MoveSelection(-1, 0);
        break;
    case AppletButton::Right:
        MoveSelection(1, 0);
        break;
    case AppletButton::Up:
        MoveSelection(0, -1);
        break;
    case AppletButton::Down:
        MoveSelection(0, 1);
        break;
    default:
        break;
    }
}

void SoftwareKeyboard::PressKey(size_t index)
{
    if (index >= m_keys.size() || m_waiting || m_dialogShown)
    {
        return;
    }
    const Key key = m_keys[index];
    if (!KeyEnabled(key))
    {
        return;
    }
    switch (key.kind)
    {
    case KeyKind::Char:
        Insert(std::u16string_view(&key.text, 1));
        // A single shift lasts one letter, as on the console.
        if (m_shift)
        {
            m_shift = false;
            m_keysDirty = true;
            Render();
        }
        break;
    case KeyKind::Globe:
        OpenLayouts();
        break;
    case KeyKind::Page:
        SetPage(key.page);
        break;
    case KeyKind::Space:
    case KeyKind::Return:
        Insert(std::u16string_view(&key.text, 1));
        break;
    case KeyKind::Backspace:
        Backspace();
        break;
    case KeyKind::Ok:
        Accept();
        break;
    case KeyKind::Shift:
        ToggleShift();
        break;
    }
}

void SoftwareKeyboard::MoveSelection(int dx, int dy)
{
    if (m_grid.empty())
    {
        return;
    }
    const int rows = static_cast<int>(m_grid.size());
    const int columns = static_cast<int>(m_grid[0].size());
    const int start = m_grid[m_row][m_column];
    int row = m_row;
    int column = m_column;
    // Step over the other cells of a wide key and over keys that cannot be pressed, wrapping like the console does.
    for (int step = 0; step < rows * columns; ++step)
    {
        row = (row + dy + rows) % rows;
        column = (column + dx + columns) % columns;
        const int index = m_grid[row][column];
        if (index < 0 || index == start)
        {
            continue;
        }
        if (!KeyEnabled(m_keys[index]) && m_keys[index].kind != KeyKind::Ok && m_keys[index].kind != KeyKind::Backspace)
        {
            continue;
        }
        break;
    }
    m_row = row;
    m_column = column;
    RenderKeys();
}

void SoftwareKeyboard::MoveCursor(int delta)
{
    size_t position = CharacterBoundary(m_text, static_cast<size_t>(std::max<int32_t>(m_cursor, 0)));
    for (; delta < 0 && position > 0; ++delta)
    {
        position = PreviousCharacter(m_text, position);
    }
    for (; delta > 0 && position < m_text.size(); --delta)
    {
        position = NextCharacter(m_text, position);
    }
    const int32_t cursor = static_cast<int32_t>(position);
    if (cursor == m_cursor)
    {
        return;
    }
    m_cursor = cursor;
    CursorMoved();
}

void SoftwareKeyboard::Insert(std::u16string_view text)
{
    // Whole characters only: the length limit counts UTF-16 units and never takes half of one.
    std::u16string accepted;
    bool full = false;
    for (size_t index = 0; index < text.size(); index = NextCharacter(text, index))
    {
        const std::u16string_view character = text.substr(index, NextCharacter(text, index) - index);
        const bool halfCharacter = character.size() == 1 && (IsHighSurrogate(character[0]) || IsLowSurrogate(character[0]));
        if (character[0] == u'\r' || halfCharacter || !Allowed(character[0]))
        {
            continue;
        }
        if (m_text.size() + accepted.size() + character.size() > m_config.maxLength)
        {
            full = true;
            break;
        }
        accepted += character;
    }
    if (accepted.empty())
    {
        if (full && m_count != nullptr)
        {
            // As on the console, the count shakes when the text has no room left. Two names for the same
            // animation start it again at each press.
            m_countShake = !m_countShake;
            m_count->SetClass("shake-a", m_countShake);
            m_count->SetClass("shake-b", !m_countShake);
        }
        return;
    }
    const size_t cursor = CharacterBoundary(m_text, static_cast<size_t>(std::max<int32_t>(m_cursor, 0)));
    m_text.insert(cursor, accepted);
    m_cursor = static_cast<int32_t>(cursor + accepted.size());
    TextChanged();
}

void SoftwareKeyboard::Backspace()
{
    const size_t cursor = CharacterBoundary(m_text, static_cast<size_t>(std::max<int32_t>(m_cursor, 0)));
    if (!m_config.backspace || cursor == 0)
    {
        return;
    }
    const size_t start = PreviousCharacter(m_text, cursor);
    m_text.erase(start, cursor - start);
    m_cursor = static_cast<int32_t>(start);
    TextChanged();
}

void SoftwareKeyboard::Delete()
{
    const size_t cursor = CharacterBoundary(m_text, static_cast<size_t>(std::max<int32_t>(m_cursor, 0)));
    if (!m_config.backspace || cursor >= m_text.size())
    {
        return;
    }
    m_text.erase(cursor, NextCharacter(m_text, cursor) - cursor);
    m_cursor = static_cast<int32_t>(cursor);
    TextChanged();
}

void SoftwareKeyboard::TextChanged()
{
    if (m_owner == Owner::Inline)
    {
        SubmitInline(SwkbdReplyTypeHost::ChangedString);
    }
    RenderText();
    RenderKeys();
}

void SoftwareKeyboard::CursorMoved()
{
    if (m_owner == Owner::Inline)
    {
        SubmitInline(SwkbdReplyTypeHost::MovedCursor);
    }
    RenderText();
    RenderKeys();
}

bool SoftwareKeyboard::PageHasCase() const
{
    return m_page == Page::Letters || m_page == Page::Accents || m_page == Page::MoreAccents;
}

void SoftwareKeyboard::ToggleShift()
{
    if (!PageHasCase())
    {
        return;
    }
    // Off, then shift for one letter, then caps lock, then off again.
    if (m_capsLock)
    {
        m_capsLock = false;
    }
    else if (m_shift)
    {
        m_shift = false;
        m_capsLock = true;
    }
    else
    {
        m_shift = true;
    }
    m_keysDirty = true;
    Render();
}

void SoftwareKeyboard::SetPage(Page page)
{
    if (m_page == page)
    {
        return;
    }
    m_page = page;
    m_shift = false;
    m_keysDirty = true;
    Render();
}

void SoftwareKeyboard::OpenLayouts()
{
    m_layoutsShown = true;
    m_layoutFocus = m_layout;
    Render();
    ScrollLayouts(false);
}

void SoftwareKeyboard::CloseLayouts(bool choose)
{
    if (!m_layoutsShown)
    {
        return;
    }
    if (choose)
    {
        m_layout = m_layoutFocus;
        m_layoutPicked = true;
        // The console starts the new layout on its letters, with the first key chosen.
        m_page = Page::Letters;
        m_shift = false;
        m_row = 0;
        m_column = 0;
    }
    m_layoutsShown = false;
    m_keysDirty = true;
    Render();
}

void SoftwareKeyboard::Accept()
{
    if (m_text.size() < m_config.minLength)
    {
        return;
    }
    switch (m_owner)
    {
    case Owner::Normal:
        // The game may check the text before the keyboard closes; it then answers with ExitKeyboard or a dialog.
        m_waiting = true;
        Render();
        SubmitNormal(SwkbdResultHost::Ok, false);
        break;
    case Owner::Inline:
        SubmitInline(SwkbdReplyTypeHost::DecidedEnter);
        break;
    default:
        break;
    }
}

void SoftwareKeyboard::Cancel()
{
    if (m_config.disableCancel)
    {
        return;
    }
    switch (m_owner)
    {
    case Owner::Normal:
        m_waiting = true;
        SubmitNormal(SwkbdResultHost::Cancel, false);
        break;
    case Owner::Inline:
        SubmitInline(SwkbdReplyTypeHost::DecidedCancel);
        break;
    default:
        break;
    }
}

void SoftwareKeyboard::CloseDialog(DialogButton button)
{
    if (!m_dialogShown)
    {
        return;
    }
    m_dialogShown = false;
    const bool confirm = m_dialogKind == SwkbdTextCheckResultHost::Confirm && button == DialogButton::Ok;
    m_waiting = confirm;
    Render();
    if (confirm)
    {
        SubmitNormal(SwkbdResultHost::Ok, true);
    }
}

bool SoftwareKeyboard::HandleEvent(const SDL_Event & event, ISystemModules * modules)
{
    if (!m_visible)
    {
        return false;
    }
    if (m_keyboardPad < 0 && modules != nullptr && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_TEXT_INPUT))
    {
        // Read once per showing and again after the mappings change.
        m_keyboardPad = KeyboardDrivesController(*modules) ? 1 : 0;
        if (m_keyboardPad == 0 && (SDL_GetModState() & SDL_KMOD_CAPS) != 0)
        {
            m_capsLock = true;
            m_keysDirty = true;
            Render();
        }
    }
    // When a player plays with the host keyboard, it only drives the controller: no key types.
    const bool navigationOnly = m_keyboardPad == 1;
    if (!navigationOnly && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP))
    {
        // The host's Shift and Caps Lock show on the keys, as if chosen on screen.
        const bool hostShift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
        const bool capsLock = event.key.key == SDLK_CAPSLOCK && event.type == SDL_EVENT_KEY_DOWN ? (event.key.mod & SDL_KMOD_CAPS) != 0 : m_capsLock;
        if (hostShift != m_hostShift || capsLock != m_capsLock)
        {
            m_hostShift = hostShift;
            m_capsLock = capsLock;
            if (capsLock)
            {
                m_shift = false;
            }
            m_keysDirty = true;
            Render();
        }
    }
    if (event.type == SDL_EVENT_TEXT_INPUT)
    {
        // The text of a key that pressed a controller button.
        if (m_dropText || navigationOnly)
        {
            m_dropText = false;
            return true;
        }
        if (!m_dialogShown && !m_waiting && !m_layoutsShown && event.text.text != nullptr)
        {
            Insert(Common::UTF8ToUTF16(event.text.text));
        }
        return true;
    }
    if (event.type != SDL_EVENT_KEY_DOWN && event.type != SDL_EVENT_KEY_UP)
    {
        return false;
    }
    const SDL_Keycode key = event.key.key;
    if ((key >= SDLK_F1 && key <= SDLK_F12) || (key >= SDLK_F13 && key <= SDLK_F24))
    {
        return false;
    }
    const SDL_Scancode scancode = event.key.scancode;
    if (event.type == SDL_EVENT_KEY_UP)
    {
        if (modules != nullptr)
        {
            ForwardKeyboardEvent(event.key, modules->Input().Host());
        }
        m_controllerKeys.erase(scancode);
        return true;
    }
    if (m_controllerKeys.contains(scancode))
    {
        // Held: the controller repeats it.
        m_dropText = true;
        return true;
    }
    // Without a keyboard player, a key that types goes to the text while there is a text to type in; keys without
    // text, such as the arrows, drive the controller.
    const bool typing = !navigationOnly && !m_dialogShown && !m_waiting && !m_layoutsShown;
    if (modules != nullptr && !event.key.repeat && !(typing && ProducesText(event.key)))
    {
        const std::array<bool, static_cast<size_t>(AppletButton::Count)> before = m_input.ReadButtons(*modules);
        ForwardKeyboardEvent(event.key, modules->Input().Host());
        if (m_input.ReadButtons(*modules) != before)
        {
            m_controllerKeys.insert(scancode);
            m_dropText = true;
            return true;
        }
    }
    m_dropText = false;
    const bool shift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
    if (m_dialogShown)
    {
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE)
        {
            CloseDialog(m_dialogFocus);
        }
        else if (key == SDLK_ESCAPE)
        {
            CloseDialog(m_dialogKind == SwkbdTextCheckResultHost::Confirm ? DialogButton::Cancel : DialogButton::Ok);
        }
        else if (key == SDLK_LEFT || key == SDLK_RIGHT || key == SDLK_TAB)
        {
            Press(AppletButton::Left);
        }
        return true;
    }
    if (m_waiting)
    {
        return true;
    }
    if (m_layoutsShown)
    {
        switch (key)
        {
        case SDLK_UP: Press(AppletButton::Up); break;
        case SDLK_DOWN: Press(AppletButton::Down); break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER: CloseLayouts(true); break;
        case SDLK_ESCAPE: CloseLayouts(false); break;
        default: break;
        }
        return true;
    }
    switch (key)
    {
    case SDLK_BACKSPACE:
        // As B: a new press on an empty text closes the keyboard; a held key only erases.
        if (m_text.empty() && !event.key.repeat)
        {
            Cancel();
        }
        else
        {
            Backspace();
        }
        break;
    case SDLK_DELETE:
        Delete();
        break;
    case SDLK_LEFT:
        MoveCursor(-1);
        break;
    case SDLK_RIGHT:
        MoveCursor(1);
        break;
    case SDLK_HOME:
        MoveCursor(-m_cursor);
        break;
    case SDLK_END:
        MoveCursor(static_cast<int>(m_text.size()) - m_cursor);
        break;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
        if (shift && m_config.returnKey && m_config.drawType == SwkbdTextDrawTypeHost::Box)
        {
            Insert(u"\n");
        }
        else
        {
            Accept();
        }
        break;
    case SDLK_ESCAPE:
        Cancel();
        break;
    default:
        break;
    }
    return true;
}
