#include "kibo/hotkeys.hpp"
#include "kibo/menu.hpp"
#include <imgui.h>
#include <atomic>

namespace kibo::hotkeys {
namespace {
std::atomic<HWND> owner_window{};
std::atomic<std::uint32_t> numpad_down{};
std::atomic_bool insert_down{};
std::atomic<std::uint32_t> mouse_pressed{};
std::atomic<std::uint32_t> capture_id{};
std::atomic<std::uint64_t> captured_key{};

bool Modifier(std::uint32_t vk) noexcept {
    return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU ||
        (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_CAPITAL ||
        vk == VK_NUMLOCK || vk == VK_SCROLL;
}
std::uint32_t Modifiers() noexcept {
    return ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 1u : 0u) |
        ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 2u : 0u) |
        ((GetAsyncKeyState(VK_MENU) & 0x8000) ? 4u : 0u);
}
// Native RVA 0x96050 distinguishes the numeric keypad even when NumLock is off.
std::uint32_t MessageKey(WPARAM key, LPARAM flags) noexcept {
    auto vk = static_cast<std::uint32_t>(key);
    const auto scan = static_cast<unsigned>((flags >> 16) & 0xff);
    const bool extended = (flags & (1L << 24)) != 0;
    std::uint32_t numeric{};
    if (!extended) {
        switch (scan) {
        case 0x37: numeric = VK_MULTIPLY; break;
        case 0x47: numeric = VK_NUMPAD7; break;
        case 0x48: numeric = VK_NUMPAD8; break;
        case 0x49: numeric = VK_NUMPAD9; break;
        case 0x4a: numeric = VK_SUBTRACT; break;
        case 0x4b: numeric = VK_NUMPAD4; break;
        case 0x4c: numeric = VK_NUMPAD5; break;
        case 0x4d: numeric = VK_NUMPAD6; break;
        case 0x4e: numeric = VK_ADD; break;
        case 0x4f: numeric = VK_NUMPAD1; break;
        case 0x50: numeric = VK_NUMPAD2; break;
        case 0x51: numeric = VK_NUMPAD3; break;
        case 0x52: numeric = VK_NUMPAD0; break;
        case 0x53: numeric = VK_DECIMAL; break;
        }
    } else if (scan == 0x35) numeric = VK_DIVIDE;
    if (numeric) {
        return numeric;
    }
    if (vk == VK_PROCESSKEY && scan) {
        const auto mapped = MapVirtualKeyW(scan | (extended ? 0xe000u : 0u), MAPVK_VSC_TO_VK_EX);
        if (mapped) vk = mapped;
    }
    return vk;
}
std::uint32_t MouseKey(UINT message, WPARAM key) noexcept {
    if (message == WM_MBUTTONDOWN || message == WM_MBUTTONDBLCLK ||
        message == WM_MBUTTONUP || message == WM_NCMBUTTONDOWN ||
        message == WM_NCMBUTTONDBLCLK || message == WM_NCMBUTTONUP) return VK_MBUTTON;
    if (message == WM_XBUTTONDOWN || message == WM_XBUTTONDBLCLK ||
        message == WM_XBUTTONUP || message == WM_NCXBUTTONDOWN ||
        message == WM_NCXBUTTONDBLCLK || message == WM_NCXBUTTONUP)
        return HIWORD(key) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
    return 0;
}
bool ActiveWindow(HWND window, bool owner_only = true) noexcept {
    DWORD process{};
    const auto thread = window ? GetWindowThreadProcessId(window, &process) : 0;
    const auto foreground = GetForegroundWindow();
    return window && thread && (!owner_only || thread == GetCurrentThreadId()) && process == GetCurrentProcessId() &&
        foreground && (foreground == window || GetAncestor(foreground, GA_ROOT) == window);
}
void Capture(std::uint32_t vk) noexcept {
    const auto id = capture_id.load(std::memory_order_acquire);
    if (!id || !vk || vk > 254 || Modifier(vk) || vk == VK_LBUTTON || vk == VK_RBUTTON) return;
    const std::uint64_t value = (static_cast<std::uint64_t>(id) << 32) | (Modifiers() << 8) | vk;
    std::uint64_t empty{};
    captured_key.compare_exchange_strong(empty, value, std::memory_order_release);
}
}

KeyEvent DecodeKeyEvent(UINT message, WPARAM key, LPARAM flags) noexcept {
    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN || message == WM_KEYUP || message == WM_SYSKEYUP)
        return {MessageKey(key, flags), message == WM_KEYDOWN || message == WM_SYSKEYDOWN,
            (flags & (1LL << 30)) != 0};
    const auto vk = MouseKey(message, key);
    return {vk, vk && message != WM_MBUTTONUP && message != WM_NCMBUTTONUP &&
        message != WM_XBUTTONUP && message != WM_NCXBUTTONUP, false};
}

KeyEvent OnRawKeyboard(HWND window, const RAWKEYBOARD& keyboard) noexcept {
    if (!keyboard.VKey || keyboard.VKey == 255) return {};
    const bool down = (keyboard.Flags & RI_KEY_BREAK) == 0;
    const LPARAM flags = 1 | (static_cast<LPARAM>(keyboard.MakeCode) << 16) |
        ((keyboard.Flags & RI_KEY_E0) ? (1LL << 24) : 0) | (down ? 0 : (1LL << 31));
    const UINT message = down ? WM_KEYDOWN : WM_KEYUP;
    OnWindowMessage(window, message, keyboard.VKey, flags);
    return DecodeKeyEvent(message, keyboard.VKey, flags);
}

bool Valid(const Binding& binding) noexcept {
    return binding.modifiers <= 7 && (binding.vk == 0 ||
        (binding.vk <= 254 && !Modifier(binding.vk) && binding.vk != VK_LBUTTON &&
         binding.vk != VK_RBUTTON && binding.vk != VK_ESCAPE &&
         binding.vk != VK_DELETE && binding.vk != VK_BACK));
}
bool Capturing() noexcept { return capture_id.load(std::memory_order_acquire) != 0; }
void CancelCapture() noexcept {
    capture_id.store(0, std::memory_order_release);
    captured_key.store(0, std::memory_order_release);
}

void OnWindowMessage(HWND window, UINT message, WPARAM key, LPARAM flags) noexcept {
    owner_window.store(window, std::memory_order_release);
    if (message == WM_KILLFOCUS || message == WM_CANCELMODE ||
        (message == WM_ACTIVATE && LOWORD(key) == WA_INACTIVE) ||
        (message == WM_ACTIVATEAPP && !key) || message == WM_NCDESTROY) {
        numpad_down.store(0);
        insert_down.store(false);
        mouse_pressed.store(0);
        CancelCapture();
        if (message == WM_NCDESTROY) owner_window.store(nullptr);
        return;
    }
    const bool key_down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    const bool key_up = message == WM_KEYUP || message == WM_SYSKEYUP;
    if (key_down || key_up) {
        const auto vk = MessageKey(key, flags);
        if (vk == VK_INSERT) insert_down.store(key_down, std::memory_order_release);
        if (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE) {
            const auto bit = 1u << (vk - VK_NUMPAD0);
            if (key_down) numpad_down.fetch_or(bit);
            else numpad_down.fetch_and(~bit);
        }
        if (key_down && !(flags & (1L << 30))) Capture(vk);
        return;
    }
    const auto event = DecodeKeyEvent(message, key, flags);
    if (event.vk && event.down) {
        // RVA 0xA67A0 latches these clicks so a press/release between Game frames
        // still produces exactly one action or toggle edge.
        mouse_pressed.fetch_or(1u << (event.vk - VK_MBUTTON));
        Capture(event.vk);
    }
}

bool MatchesPress(const Binding& binding, UINT message, WPARAM key, LPARAM flags) noexcept {
    if (!Valid(binding) || !binding.vk) return false;
    const auto event = DecodeKeyEvent(message, key, flags);
    return event.down && !event.repeat && event.vk == binding.vk && Modifiers() == binding.modifiers;
}

Frame ReadShortcutFrame(HWND window, const Binding& binding) noexcept {
    Frame frame;
    frame.active = ActiveWindow(window, false);
    frame.modifiers = Modifiers();
    if (Valid(binding) && binding.vk)
        frame.down[binding.vk] = (GetAsyncKeyState(static_cast<int>(binding.vk)) & 0x8000) != 0;
    return frame;
}

bool ShortcutPressed(const Binding& binding, ShortcutState& state, const Frame& frame,
                     bool suppressed) noexcept {
    const bool valid = Valid(binding) && binding.vk != 0;
    const bool down = valid && frame.down[binding.vk];
    if (!state.initialized || state.binding != binding) {
        state.binding = binding;
        state.initialized = true;
        state.down = down;
        return false;
    }
    const bool pressed = down && !state.down;
    // Match Cabbird's attached game-window path: always observe the physical
    // phase, then gate the edge. Focus/capture changes cannot replay a held key.
    state.down = down;
    return pressed && frame.active && !suppressed && frame.modifiers == binding.modifiers;
}

Frame ReadFrame() noexcept {
    Frame frame;
    const auto window = owner_window.load(std::memory_order_acquire);
    frame.active = ActiveWindow(window);
    if (!frame.active) {
        mouse_pressed.store(0);
        numpad_down.store(0);
        insert_down.store(false);
        return frame;
    }
    for (std::uint32_t vk = 1; vk < frame.down.size(); ++vk)
        frame.down[vk] = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
    frame.modifiers = (frame.down[VK_CONTROL] ? 1u : 0u) | (frame.down[VK_SHIFT] ? 2u : 0u) |
        (frame.down[VK_MENU] ? 4u : 0u);
    const auto numeric = numpad_down.load();
    for (std::uint32_t vk = VK_NUMPAD0; vk <= VK_DIVIDE; ++vk)
        frame.down[vk] = frame.down[vk] || (numeric & (1u << (vk - VK_NUMPAD0)));
    // The keypad's Insert/Delete aliases must not trigger the dedicated keys.
    if (numeric & 1u) frame.down[VK_INSERT] = insert_down.load(std::memory_order_acquire);
    if (numeric & (1u << (VK_DECIMAL - VK_NUMPAD0))) frame.down[VK_DELETE] = false;
    const auto mouse = mouse_pressed.exchange(0);
    for (std::uint32_t vk = VK_MBUTTON; vk <= VK_XBUTTON2; ++vk)
        frame.pressed[vk] = (mouse & (1u << (vk - VK_MBUTTON))) != 0;
    return frame;
}

Event Poll(const Binding& binding, State& state, const Frame& frame, bool enabled) noexcept {
    Event event;
    const bool valid = Valid(binding) && binding.vk != 0;
    const bool matches = valid && frame.modifiers == binding.modifiers;
    event.down = matches && frame.down[binding.vk];
    event.active = valid && enabled && frame.active && !Capturing();
    const bool rebound = binding != state.binding;
    if (event.active && !rebound && !state.lost_focus) {
        event.pressed = !state.down && (event.down || (matches && frame.pressed[binding.vk]));
        event.changed = state.down != event.down;
    }
    state.lost_focus = !frame.active;
    state.binding = binding;
    state.down = event.down;
    return event;
}

std::string KeyName(std::uint32_t vk) {
    if (!vk) return "Unbound";
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::string(1, static_cast<char>(vk));
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "Num" + std::to_string(vk - VK_NUMPAD0);
    switch (vk) {
    case VK_MBUTTON: return "Mouse3";
    case VK_XBUTTON1: return "Mouse4";
    case VK_XBUTTON2: return "Mouse5";
    case VK_MULTIPLY: return "Num*";
    case VK_ADD: return "Num+";
    case VK_SUBTRACT: return "Num-";
    case VK_DECIMAL: return "Num.";
    case VK_DIVIDE: return "Num/";
    case VK_CLEAR: return "Num5";
    case VK_INSERT: return "Ins";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "PgUp";
    case VK_NEXT: return "PgDn";
    case VK_SPACE: return "Space";
    case VK_TAB: return "Tab";
    case VK_RETURN: return "Enter";
    }
    const auto scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    LONG flags = static_cast<LONG>(scan << 16);
    if (vk >= VK_PRIOR && vk <= VK_DOWN) flags |= 1L << 24;
    wchar_t name[128]{};
    const auto length = GetKeyNameTextW(flags, name, static_cast<int>(std::size(name)));
    if (length > 0) {
        const auto bytes = WideCharToMultiByte(CP_UTF8, 0, name, length, nullptr, 0, nullptr, nullptr);
        std::string text(static_cast<std::size_t>(bytes), '\0');
        if (bytes > 0 && WideCharToMultiByte(CP_UTF8, 0, name, length, text.data(), bytes, nullptr, nullptr) == bytes)
            return text;
    }
    return "VK " + std::to_string(vk);
}

bool DrawBinding(const char* id, Binding& binding, bool allow_hold, float width, float height) {
    ImGui::PushID(id);
    const auto item = ImGui::GetID("binding");
    bool changed{};
    const float scale = menu::Scale();
    if (allow_hold) {
        if (menu::PillButton("##mode", binding.hold ? "HOLD" : "TOGGLE", {56 * scale, 26 * scale}, menu::cyan, binding.hold)) {
            binding.hold = !binding.hold;
            changed = true;
        }
        ImGui::SameLine(0, 5 * scale);
    }
    const auto current = capture_id.load(std::memory_order_acquire);
    const bool listening = current == item;
    std::string label;
    if (listening) label = "...";
    else {
        if (binding.modifiers & 1) label += "Ctrl+";
        if (binding.modifiers & 2) label += "Shift+";
        if (binding.modifiers & 4) label += "Alt+";
        label += binding.vk ? KeyName(binding.vk) : "未绑定";
    }
    if (menu::PillButton("binding", label.c_str(), {width * scale, height * scale}, menu::purple, false, listening)) {
        if (listening) CancelCapture();
        else { captured_key.store(0); capture_id.store(item, std::memory_order_release); }
    }
    if (capture_id.load(std::memory_order_acquire) == item) {
        const auto pending = captured_key.exchange(0, std::memory_order_acquire);
        if (static_cast<std::uint32_t>(pending >> 32) == item) {
            const auto vk = static_cast<std::uint32_t>(pending & 0xff);
            if (vk != VK_ESCAPE) {
                Binding next = binding;
                if (vk == VK_DELETE || vk == VK_BACK) { next.vk = 0; next.modifiers = 0; }
                else { next.vk = vk; next.modifiers = static_cast<std::uint32_t>((pending >> 8) & 7); }
                if (Valid(next)) { changed = next != binding; binding = next; }
            }
            CancelCapture();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Esc 取消 · Delete / Backspace 清除");
    }
    ImGui::PopID();
    return changed;
}
}



