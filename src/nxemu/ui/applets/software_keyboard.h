#pragma once
#include "applet_input.h"
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <nxemu-module-spec/operating_system.h>
#include <string>
#include <vector>

namespace Rml
{
class Element;
class Event;
} // namespace Rml
union SDL_Event;

// The console's software keyboard, drawn over the game as its firmware applet is: the full keyboard a game opens to ask
// for text, and the inline one a game shows under its own text field. The emulated system calls the
// ISoftwareKeyboardApplet methods from its own threads; everything else runs on the interface thread.
class SoftwareKeyboard final :
    public ISoftwareKeyboardApplet
{
public:
    struct Config
    {
        std::u16string okText;
        std::u16string header;
        std::u16string sub;
        std::u16string guide;
        std::u16string initial;
        char16_t leftSymbol = 0;
        char16_t rightSymbol = 0;
        uint32_t maxLength = 500;
        uint32_t minLength = 0;
        int32_t cursor = 0;
        SwkbdTypeHost type = SwkbdTypeHost::Qwerty;
        bool password = false;
        SwkbdTextDrawTypeHost drawType = SwkbdTextDrawTypeHost::Line;
        uint32_t disableFlags = 0;
        bool backspace = true;
        bool returnKey = false;
        bool disableCancel = false;
    };

    explicit SoftwareKeyboard(Rml::Element * host);
    ~SoftwareKeyboard();

    // ISoftwareKeyboardApplet
    void Close() override;
    void InitializeKeyboard(bool is_inline, const KeyboardInitializeParameters * initialize_parameters, void * user_data_normal, SwkbdSubmitNormalFn submit_normal, void * user_data_inline, SwkbdSubmitInlineFn submit_inline) override;
    void ShowNormalKeyboard() const override;
    void ShowTextCheckDialog(uint32_t text_check_result_raw, const uint16_t * message_utf16, uint32_t message_utf16_unit_count) const override;
    void ShowInlineKeyboard(const InlineAppearHostParameters * appear_parameters) const override;
    void HideInlineKeyboard() const override;
    void InlineTextChanged(const InlineTextHostParameters * text_parameters) const override;
    void ExitKeyboard() const override;

    void Update(ISystemModules * modules);
    // Takes the keyboard and text events while the keyboard is shown. Keys reach the emulated controller as
    // well: one mapped to a controller button works the keyboard through it, as on the console, instead of typing.
    // Desktop only: defined with the other SDL key handling in views/applet_keys.cpp.
    bool HandleEvent(const SDL_Event & event, ISystemModules * modules);
    bool Visible() const { return m_visible; }
    // The emulated system is going away: forget its keyboard without answering it.
    void Abandon();
    // The controller mappings changed: whether the host keyboard plays is read again at the next key.
    void MappingChanged() { m_keyboardPad = -1; }
    // Where the full keyboard's background comes from: capture returns an image source holding the game's last
    // picture, blurred (empty when there is none), and release frees it when the keyboard closes.
    void SetBackdrop(std::function<std::string()> capture, std::function<void(const std::string &)> release);
    // Turns the host's text input on or off while the keyboard shows; returns whether it is on.
    void SetHostTextInput(std::function<bool(bool on)> textInput) { m_hostTextInput = std::move(textInput); }
    // Called on the emulated system's thread after each request it queues, for a host that does not update the
    // applet every frame. Set before the applet is handed to the emulated system.
    void SetWake(std::function<void()> wake) { m_wake = std::move(wake); }

private:
    SoftwareKeyboard(const SoftwareKeyboard &) = delete;
    SoftwareKeyboard & operator=(const SoftwareKeyboard &) = delete;

    enum class Owner
    {
        None,
        Normal,
        Inline,
    };

    // The console's keyboard pages, chosen with the keys beside the space bar.
    enum class Page
    {
        Letters,
        Symbols,
        Accents,
        MoreAccents,
        NumberPad,
    };

    enum class KeyKind
    {
        Char,
        Backspace,
        Return,
        Ok,
        Shift,
        Space,
        Globe,
        Page,
    };

    struct Key
    {
        KeyKind kind = KeyKind::Char;
        char16_t text = 0;
        int row = 0;
        int column = 0;
        int rows = 1;
        int columns = 1;
        Page page = Page::Letters;
    };

    struct Command
    {
        enum class Type
        {
            Initialize,
            ShowNormal,
            TextCheck,
            ShowInline,
            HideInline,
            InlineText,
            Exit,
            Close,
        } type;
        uint64_t generation = 0;
        Config config;
        bool isInline = false;
        uint32_t textCheck = 0;
        std::u16string text;
        int32_t cursor = 0;
    };

    enum class DialogButton
    {
        None,
        Ok,
        Cancel,
    };

    void Push(Command command) const;
    void Apply(const Command & command);
    void Show(Owner owner);
    void Hide();

    void BuildDocument();
    void BuildKeys();
    void Render();
    void RenderText();
    void RenderKeys();
    void RenderLegend();
    void RenderDialog();
    void RenderLayouts();
    void ScrollLayouts(bool slide);

    void Press(AppletButton button);
    void PressKey(size_t index);
    void MoveSelection(int dx, int dy);
    void MoveCursor(int delta);
    void Insert(std::u16string_view text);
    void Backspace();
    void Delete();
    void Accept();
    void Cancel();
    void ToggleShift();
    void SetPage(Page page);
    bool PageHasCase() const;
    void OpenLayouts();
    void CloseLayouts(bool choose);
    void CloseDialog(DialogButton button);

    bool Allowed(char16_t c) const;
    bool KeyEnabled(const Key & key) const;
    bool Waiting() const { return m_waiting; }
    void TextChanged();
    void CursorMoved();
    void SubmitNormal(SwkbdResultHost result, bool confirmed);
    void SubmitInline(SwkbdReplyTypeHost reply);

    Rml::Element * const m_host;
    Rml::Element * m_screen = nullptr;
    Rml::Element * m_top = nullptr;
    Rml::Element * m_bottom = nullptr;
    Rml::Element * m_keysHost = nullptr;
    Rml::Element * m_legend = nullptr;
    Rml::Element * m_header = nullptr;
    Rml::Element * m_sub = nullptr;
    Rml::Element * m_field = nullptr;
    Rml::Element * m_count = nullptr;
    Rml::Element * m_dialog = nullptr;
    Rml::Element * m_dialogText = nullptr;
    Rml::Element * m_dialogButtons = nullptr;
    Rml::Element * m_layouts = nullptr;
    Rml::Element * m_layoutsTitle = nullptr;
    Rml::Element * m_layoutList = nullptr;
    Rml::Element * m_layoutScrollBar = nullptr;
    Rml::Element * m_backdrop = nullptr;

    // Shared with the emulated system's threads.
    mutable std::mutex m_queueMutex;
    mutable std::deque<Command> m_commands;
    mutable std::recursive_mutex m_callbackMutex;
    mutable uint64_t m_generation = 0;
    mutable void * m_normalUser = nullptr;
    mutable SwkbdSubmitNormalFn m_submitNormal = nullptr;
    mutable void * m_inlineUser = nullptr;
    mutable SwkbdSubmitInlineFn m_submitInline = nullptr;
    std::function<void()> m_wake;

    // Interface thread state.
    uint64_t m_shownGeneration = 0;
    Owner m_owner = Owner::None;
    bool m_visible = false;
    bool m_waiting = false;
    Config m_config;
    std::u16string m_text;
    int32_t m_cursor = 0;
    Page m_page = Page::Letters;
    // Shift lasts one letter; caps lock lasts until it is pressed again.
    bool m_shift = false;
    bool m_capsLock = false;
    // The host keyboard's Shift, held down.
    bool m_hostShift = false;
    // Which of the count's two shake animations ran last.
    bool m_countShake = false;
    // B erased text during this press: it does not close the keyboard when the text runs out.
    bool m_backErased = false;
    // The keyboard layout chosen with the globe key, and the list that chooses it.
    int m_layout = 0;
    bool m_layoutsShown = false;
    int m_layoutFocus = 0;
    // Where the layout list is scrolled to: its top, in console pixels.
    float m_layoutScroll = 0.0f;
    // Where the pointer last moved over the keys or the layout list.
    float m_mouseX = -1.0f;
    float m_mouseY = -1.0f;
    std::vector<Key> m_keys;
    std::vector<Rml::Element *> m_keyElements;
    std::vector<std::vector<int>> m_grid;
    int m_row = 0;
    int m_column = 0;
    SwkbdTextCheckResultHost m_dialogKind = SwkbdTextCheckResultHost::Success;
    bool m_dialogShown = false;
    DialogButton m_dialogFocus = DialogButton::Ok;
    std::u16string m_dialogMessage;
    bool m_keysDirty = true;
    AppletScreenFit m_screenFit;
    AppletInput m_input;
    NpadIdType m_legendController = NpadIdType::Invalid;
    NpadStyleIndex m_legendStyle = NpadStyleIndex::None;
    std::function<bool(bool on)> m_hostTextInput;
    bool m_textInput = false;
    // Scan codes of the host keys that pressed a controller button.
    std::set<int> m_controllerKeys;
    bool m_dropText = false;
    // Whether a player plays with the host keyboard (-1: not read yet): then the keyboard only drives the controller.
    int m_keyboardPad = -1;
    // Set once the user picks a layout with the globe key; until then the console language chooses it.
    bool m_layoutPicked = false;
    AppletBackdrop m_backdropImage;
};
