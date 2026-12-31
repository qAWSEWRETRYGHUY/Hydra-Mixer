#include "Hotkeys.h"
#include <windows.h>
#include <atomic>
#include <future>
#include <thread>

namespace hydra
{
namespace
{
constexpr int kFirstId = 0x4800;
constexpr UINT kMouseMsg = WM_APP + 0x48;   // posted by the mouse hook: wParam = button (3..5), lParam = JUCE modifier flags
constexpr UINT kKeyMsg = WM_APP + 0x49;     // posted by the keyboard hook: wParam = VK_SCROLL / VK_PAUSE
std::atomic<HWND> hookTarget { nullptr };                  // window that receives hook messages (one Hotkeys instance per app)

// Scroll Lock and Pause never reach JUCE as key presses, so they cannot be captured
// or triggered through the normal path. A low-level keyboard hook watches just these
// two keys; modifiers are ignored, so they also work while Shift is held in a game.
bool isSpecialVk (UINT vk) noexcept { return vk == VK_SCROLL || vk == VK_PAUSE; }
bool isSpecialKey (const juce::KeyPress& k) noexcept
{
    const int code = k.getKeyCode();
    return code == (0x10000 | VK_SCROLL) || code == (0x10000 | VK_PAUSE);
}

LRESULT CALLBACK keyboardHookProc (int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION)
    {
        const auto* kb = (const KBDLLHOOKSTRUCT*) lp;
        if (isSpecialVk (kb->vkCode))
        {
            static std::atomic<bool> scrollDown { false }, pauseDown { false };
            auto& down = kb->vkCode == VK_SCROLL ? scrollDown : pauseDown;
            if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)
            {
                if (! down.exchange (true))   // ignore auto-repeat while held
                    if (HWND target = hookTarget.load())
                        PostMessageW (target, kKeyMsg, (WPARAM) kb->vkCode, 0);
            }
            else if (wp == WM_KEYUP || wp == WM_SYSKEYUP)
                down = false;
        }
    }
    return CallNextHookEx (nullptr, code, wp, lp);
}

LRESULT CALLBACK mouseHookProc (int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && (wp == WM_MBUTTONDOWN || wp == WM_XBUTTONDOWN))
    {
        int button = 3;
        if (wp == WM_XBUTTONDOWN)
            button = HIWORD (((const MSLLHOOKSTRUCT*) lp)->mouseData) == XBUTTON2 ? 5 : 4;
        int mods = 0;
        if (GetAsyncKeyState (VK_CONTROL) & 0x8000) mods |= juce::ModifierKeys::ctrlModifier;
        if (GetAsyncKeyState (VK_MENU) & 0x8000)    mods |= juce::ModifierKeys::altModifier;
        if (GetAsyncKeyState (VK_SHIFT) & 0x8000)   mods |= juce::ModifierKeys::shiftModifier;
        // Keep the hook fast (Windows drops slow hooks): handle it later on the message thread.
        if (HWND target = hookTarget.load())
            PostMessageW (target, kMouseMsg, (WPARAM) button, (LPARAM) mods);
    }
    return CallNextHookEx (nullptr, code, wp, lp);
}

/** JUCE key code -> Windows virtual key (0 = not representable). */
UINT toVirtualKey (const juce::KeyPress& k)
{
    const int code = k.getKeyCode();
    if ((code & 0x10000) != 0) return (UINT) (code & 0xffff);  // JUCE's extendedKeyModifier (F-keys, arrows, numpad...)
    if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9')) return (UINT) code;
    if (code >= 'a' && code <= 'z') return (UINT) (code - 'a' + 'A');
    const SHORT vk = VkKeyScanW ((WCHAR) code);
    return vk == -1 ? 0u : (UINT) LOBYTE (vk);
}

UINT toWinModifiers (const juce::KeyPress& k)
{
    const auto m = k.getModifiers();
    UINT r = MOD_NOREPEAT;
    if (m.isCtrlDown())  r |= MOD_CONTROL;
    if (m.isAltDown())   r |= MOD_ALT;
    if (m.isShiftDown()) r |= MOD_SHIFT;
    return r;
}

bool isFunctionKey (const juce::KeyPress& k)
{
    const int code = k.getKeyCode();
    return code >= juce::KeyPress::F1Key && code <= juce::KeyPress::F24Key;
}
} // namespace

//==============================================================================
/** Hidden message-only window that receives WM_HOTKEY on the message thread. */
struct Hotkeys::Window
{
    explicit Window (Hotkeys& o) : owner (o)
    {
        WNDCLASSEXW wc {};
        wc.cbSize = sizeof (wc);
        wc.lpfnWndProc = &Window::proc;
        wc.hInstance = GetModuleHandleW (nullptr);
        wc.lpszClassName = L"HydraMixerHotkeys";
        RegisterClassExW (&wc); // fails harmlessly if already registered
        hwnd = CreateWindowExW (0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        if (hwnd != nullptr)
            SetWindowLongPtrW (hwnd, GWLP_USERDATA, (LONG_PTR) this);
    }

    ~Window()
    {
        if (hwnd != nullptr) DestroyWindow (hwnd);
    }

    static LRESULT CALLBACK proc (HWND h, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_HOTKEY)
            if (auto* self = (Window*) GetWindowLongPtrW (h, GWLP_USERDATA))
            {
                self->owner.onGlobalHotkey ((int) wp);
                return 0;
            }
        if (msg == kKeyMsg)
            if (auto* self = (Window*) GetWindowLongPtrW (h, GWLP_USERDATA))
            {
                self->owner.onSpecialKey ((int) wp);
                return 0;
            }
        if (msg == kMouseMsg)
            if (auto* self = (Window*) GetWindowLongPtrW (h, GWLP_USERDATA))
            {
                self->owner.onMouseButton (juce::KeyPress (Hotkeys::kMouseCodeBase + (int) wp, juce::ModifierKeys ((int) lp), 0));
                return 0;
            }
        return DefWindowProcW (h, msg, wp, lp);
    }

    Hotkeys& owner;
    HWND hwnd = nullptr;
};

//==============================================================================
/** The low-level mouse hook on a thread of its own. Windows calls it for every mouse movement of the whole PC and
    waits for the installing thread: on the message thread, every hang of Hydra's UI made the mouse pointer stutter
    everywhere (seen 25.11.: a missing ASIO driver blocked the UI for 6 of every 9 s). */
struct Hotkeys::MouseHook
{
    MouseHook()
    {
        std::promise<void> ready;
        auto started = ready.get_future();
        thread = std::thread ([this, &ready]
        {
            SetThreadPriority (GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);   // sleeps except for a few us per mouse event
            MSG msg;
            PeekMessageW (&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);   // creates the queue WM_QUIT is posted to
            threadId = GetCurrentThreadId();
            const HHOOK hook = SetWindowsHookExW (WH_MOUSE_LL, &mouseHookProc, GetModuleHandleW (nullptr), 0);
            ready.set_value();
            if (hook == nullptr) return;
            while (GetMessageW (&msg, nullptr, 0, 0) > 0) {}
            UnhookWindowsHookEx (hook);
        });
        started.wait();
    }

    ~MouseHook()
    {
        PostThreadMessageW (threadId, WM_QUIT, 0, 0);
        thread.join();
    }

    std::thread thread;
    DWORD threadId = 0;
};

/** Same idea as MouseHook, for Scroll Lock / Pause. */
struct Hotkeys::KeyboardHook
{
    KeyboardHook()
    {
        std::promise<void> ready;
        auto started = ready.get_future();
        thread = std::thread ([this, &ready]
        {
            SetThreadPriority (GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            MSG msg;
            PeekMessageW (&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
            threadId = GetCurrentThreadId();
            const HHOOK hook = SetWindowsHookExW (WH_KEYBOARD_LL, &keyboardHookProc, GetModuleHandleW (nullptr), 0);
            ready.set_value();
            if (hook == nullptr) return;
            while (GetMessageW (&msg, nullptr, 0, 0) > 0) {}
            UnhookWindowsHookEx (hook);
        });
        started.wait();
    }

    ~KeyboardHook()
    {
        PostThreadMessageW (threadId, WM_QUIT, 0, 0);
        thread.join();
    }

    std::thread thread;
    DWORD threadId = 0;
};

//==============================================================================
Hotkeys::Hotkeys (ParamRegistry& registry) : params (registry)
{
    if (juce::MessageManager::getInstanceWithoutCreating() != nullptr)
        window = std::make_unique<Window> (*this);
}

Hotkeys::~Hotkeys()
{
    unregisterAll();
    mouseCapture = nullptr;
    bindings.clear();
    updateMouseHook();
}

juce::String Hotkeys::describe (const juce::KeyPress& key)
{
    if (key.getKeyCode() == (0x10000 | VK_SCROLL)) return "Scroll Lock";
    if (key.getKeyCode() == (0x10000 | VK_PAUSE))  return "Pause";
    if (! isMouseButton (key)) return key.getTextDescriptionWithIcons();
    juce::String s;
    const auto m = key.getModifiers();
    if (m.isCtrlDown())  s << "Ctrl + ";
    if (m.isAltDown())   s << "Alt + ";
    if (m.isShiftDown()) s << "Shift + ";
    return s + "Mouse " + juce::String (key.getKeyCode() - kMouseCodeBase);
}

void Hotkeys::setMouseCapture (std::function<void (const juce::KeyPress&)> callback)
{
    mouseCapture = std::move (callback);
    updateMouseHook();
}

void Hotkeys::updateMouseHook()
{
    bool mouseNeeded = mouseCapture != nullptr;
    bool keyNeeded = mouseCapture != nullptr;   // capturing: Scroll Lock / Pause must be assignable too
    for (auto& b : bindings)
    {
        mouseNeeded |= b.param != nullptr && isMouseButton (b.key);
        keyNeeded |= b.param != nullptr && isSpecialKey (b.key);
    }
    const bool haveWindow = window != nullptr && window->hwnd != nullptr;
    mouseNeeded &= haveWindow;
    keyNeeded &= haveWindow;

    if ((mouseNeeded || keyNeeded) && haveWindow) hookTarget = window->hwnd;
    if (mouseNeeded && mouseHook == nullptr) mouseHook = std::make_unique<MouseHook>();
    else if (! mouseNeeded && mouseHook != nullptr) mouseHook.reset();
    if (keyNeeded && keyboardHook == nullptr) keyboardHook = std::make_unique<KeyboardHook>();
    else if (! keyNeeded && keyboardHook != nullptr) keyboardHook.reset();
    if (! mouseNeeded && ! keyNeeded) hookTarget = nullptr;
}

void Hotkeys::onSpecialKey (int vk)
{
    const juce::KeyPress key (0x10000 | vk, juce::ModifierKeys(), 0);
    if (mouseCapture != nullptr)
    {
        auto cb = mouseCapture; // the callback may clear the capture
        cb (key);
        return;
    }
    if (suspended) return;
    for (auto& b : bindings)
        if (b.param != nullptr && b.key.getKeyCode() == key.getKeyCode())
        {
            trigger (*b.param);
            return;
        }
}

void Hotkeys::onMouseButton (const juce::KeyPress& key)
{
    if (mouseCapture != nullptr)
    {
        auto cb = mouseCapture; // the callback may clear the capture
        cb (key);
        return;
    }
    if (suspended) return;
    for (auto& b : bindings)
        if (b.param != nullptr && b.key == key)
        {
            trigger (*b.param);
            return;
        }
}

bool Hotkeys::wantsGlobal (const juce::KeyPress& key) noexcept
{
    if (isMouseButton (key)) return true;
    const auto m = key.getModifiers();
    if (m.isCtrlDown() || m.isAltDown() || isFunctionKey (key)) return true;
    // Scroll Lock / Pause alone are also global: nobody types with them, and they make
    // good dedicated mute keys. JUCE extended key codes are the Windows VK | 0x10000.
    const int code = key.getKeyCode();
    return code == (0x10000 | 0x91)   // VK_SCROLL
        || code == (0x10000 | 0x13);  // VK_PAUSE
}

void Hotkeys::trigger (Param& p) noexcept
{
    if (! p.choices.isEmpty())
        p.set ((float) ((juce::roundToInt (p.get()) + 1) % p.choices.size()));
    else
        p.toggle();
}

void Hotkeys::assign (Param& p, const juce::KeyPress& key)
{
    unregisterAll();
    bindings.erase (std::remove_if (bindings.begin(), bindings.end(),
                                    [&] (const Binding& b) { return b.param == &p || b.key == key; }),
                    bindings.end());
    Binding b;
    b.paramId = p.id;
    b.param = &p;
    b.key = key;
    bindings.push_back (b);
    registerAll();
    updateMouseHook();
    ++version;
}

void Hotkeys::remove (const Param* p)
{
    unregisterAll();
    bindings.erase (std::remove_if (bindings.begin(), bindings.end(), [p] (const Binding& b) { return b.param == p; }),
                    bindings.end());
    registerAll();
    updateMouseHook();
    ++version;
}

void Hotkeys::clearAll()
{
    unregisterAll();
    bindings.clear();
    updateMouseHook();
    ++version;
}

void Hotkeys::remapParams (const std::vector<std::pair<Param*, Param*>>& moves)
{
    unregisterAll();
    for (auto& b : bindings)
        for (auto& [from, to] : moves)
            if (b.param == from)
            {
                b.param = to;
                b.paramId = to->id;
                break;
            }
    registerAll();
    ++version;
}

int Hotkeys::countBindings (const std::vector<std::pair<Param*, Param*>>& moves) const
{
    int n = 0;
    for (auto& b : bindings)
        for (auto& m : moves)
            if (b.param == m.first) { ++n; break; }
    return n;
}

juce::KeyPress Hotkeys::getKeyFor (const Param* p) const
{
    for (auto& b : bindings)
        if (b.param == p) return b.key;
    return {};
}

bool Hotkeys::handleLocalKey (const juce::KeyPress& key)
{
    for (auto& b : bindings)
        if (b.param != nullptr && ! b.global && b.key == key)
        {
            trigger (*b.param);
            return true;
        }
    return false;
}

void Hotkeys::setSuspended (bool s)
{
    if (s == suspended) return;
    suspended = s;
    if (s) unregisterAll();
    else   registerAll();
}

namespace
{
// RegisterHotKey only fires on an exact modifier match, so a shortcut like Alt+Add
// stays dead while Shift is held in a game. Register every combination of extra
// Shift/Ctrl/Alt on top of the assigned modifiers as well (8 ids per binding), so
// the shortcut also works with those keys held down.
constexpr int kVariantsPerBinding = 8;

UINT variantModifiers (UINT base, int variant) noexcept
{
    UINT r = base;
    if (variant & 1) r |= MOD_SHIFT;
    if (variant & 2) r |= MOD_CONTROL;
    if (variant & 4) r |= MOD_ALT;
    return r;
}
} // namespace

void Hotkeys::registerAll()
{
    if (suspended || window == nullptr || window->hwnd == nullptr) return;
    for (size_t i = 0; i < bindings.size(); ++i)
    {
        auto& b = bindings[i];
        if (isMouseButton (b.key)) { b.global = b.param != nullptr; continue; } // handled by the mouse hook
        if (isSpecialKey (b.key)) { b.global = b.param != nullptr; continue; }  // handled by the keyboard hook
        const UINT vk = toVirtualKey (b.key);
        b.global = false;
        if (b.param == nullptr || vk == 0 || ! wantsGlobal (b.key)) continue;
        const UINT base = toWinModifiers (b.key);
        for (int v = 0; v < kVariantsPerBinding; ++v)
            if (RegisterHotKey (window->hwnd, kFirstId + (int) i * kVariantsPerBinding + v,
                                variantModifiers (base, v), vk))
                b.global = true;
    }
}

void Hotkeys::unregisterAll()
{
    for (size_t i = 0; i < bindings.size(); ++i)
        if (bindings[i].global && ! isMouseButton (bindings[i].key))
        {
            if (window != nullptr)
                for (int v = 0; v < kVariantsPerBinding; ++v)
                    UnregisterHotKey (window->hwnd, kFirstId + (int) i * kVariantsPerBinding + v);
            bindings[i].global = false;
        }
}

void Hotkeys::onGlobalHotkey (int id)
{
    const int i = (id - kFirstId) / kVariantsPerBinding;
    if (juce::isPositiveAndBelow (i, (int) bindings.size()) && bindings[(size_t) i].param != nullptr)
        trigger (*bindings[(size_t) i].param);
}

//==============================================================================
std::unique_ptr<juce::XmlElement> Hotkeys::toXml() const
{
    auto xml = std::make_unique<juce::XmlElement> ("HOTKEYS");
    for (auto& b : bindings)
    {
        auto* e = xml->createNewChildElement ("KEY");
        e->setAttribute ("param", b.paramId);
        e->setAttribute ("key", isSpecialKey (b.key) ? describe (b.key) : b.key.getTextDescription());
    }
    return xml;
}

void Hotkeys::fromXml (const juce::XmlElement& xml)
{
    unregisterAll();
    bindings.clear();
    for (auto* e : xml.getChildWithTagNameIterator ("KEY"))
    {
        Binding b;
        b.paramId = e->getStringAttribute ("param");
        b.param = params.find (b.paramId);
        const auto desc = e->getStringAttribute ("key");
        if (desc == "Scroll Lock")      b.key = juce::KeyPress (0x10000 | VK_SCROLL, juce::ModifierKeys(), 0);
        else if (desc == "Pause")       b.key = juce::KeyPress (0x10000 | VK_PAUSE, juce::ModifierKeys(), 0);
        else                            b.key = juce::KeyPress::createFromDescription (desc);
        if (b.param != nullptr && b.key.isValid())
            bindings.push_back (b);
    }
    registerAll();
    updateMouseHook();
    ++version;
}
} // namespace hydra
