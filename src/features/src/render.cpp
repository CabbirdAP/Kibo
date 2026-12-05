#include "kibo/render.hpp"
#include "kibo/hotkeys.hpp"
#include "kibo/menu.hpp"
#include "kibo/menu_input_guard.hpp"
#include "kibo/product_icon.hpp"

#include <Windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdint>
#include <limits>
#include <mutex>
#include <vector>

namespace kibo {
namespace {
using Microsoft::WRL::ComPtr;
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT,
                                             const DXGI_PRESENT_PARAMETERS*);
using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT,
                                           DXGI_FORMAT, UINT);
constexpr UINT kGameMessage = WM_APP + 0x454;
constexpr LPARAM kGameMessageTag = 0x4B49424F;

struct ExclusiveLock {
    explicit ExclusiveLock(SRWLOCK& value) noexcept : lock(&value) { AcquireSRWLockExclusive(lock); }
    ~ExclusiveLock() { ReleaseSRWLockExclusive(lock); }
    SRWLOCK* lock;
};
struct TryLock {
    explicit TryLock(SRWLOCK& value) noexcept : lock(TryAcquireSRWLockExclusive(&value) ? &value : nullptr) {}
    ~TryLock() { if (lock) ReleaseSRWLockExclusive(lock); }
    SRWLOCK* lock;
};
struct OutputTargets {
    explicit OutputTargets(ID3D11DeviceContext* value) noexcept : context(value) {
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, &depth);
    }
    ~OutputTargets() {
        context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, depth);
        for (auto* target : targets) if (target) target->Release();
        if (depth) depth->Release();
    }
    ID3D11DeviceContext* context;
    ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* depth{};
};
struct CurrentContext {
    explicit CurrentContext(ImGuiContext* value) : previous(ImGui::GetCurrentContext()) { ImGui::SetCurrentContext(value); }
    ~CurrentContext() { ImGui::SetCurrentContext(previous); }
    ImGuiContext* previous;
};

ImGuiKey KeyForMessage(WPARAM key, LPARAM flags) noexcept {
    if (key >= '0' && key <= '9') return static_cast<ImGuiKey>(ImGuiKey_0 + key - '0');
    if (key >= 'A' && key <= 'Z') return static_cast<ImGuiKey>(ImGuiKey_A + key - 'A');
    if (key >= VK_F1 && key <= VK_F24) return static_cast<ImGuiKey>(ImGuiKey_F1 + key - VK_F1);
    if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) return static_cast<ImGuiKey>(ImGuiKey_Keypad0 + key - VK_NUMPAD0);
    switch (key) {
    case VK_TAB: return ImGuiKey_Tab;
    case VK_LEFT: return ImGuiKey_LeftArrow;
    case VK_RIGHT: return ImGuiKey_RightArrow;
    case VK_UP: return ImGuiKey_UpArrow;
    case VK_DOWN: return ImGuiKey_DownArrow;
    case VK_PRIOR: return ImGuiKey_PageUp;
    case VK_NEXT: return ImGuiKey_PageDown;
    case VK_HOME: return ImGuiKey_Home;
    case VK_END: return ImGuiKey_End;
    case VK_INSERT: return ImGuiKey_Insert;
    case VK_DELETE: return ImGuiKey_Delete;
    case VK_BACK: return ImGuiKey_Backspace;
    case VK_SPACE: return ImGuiKey_Space;
    case VK_RETURN: return (flags & (1L << 24)) ? ImGuiKey_KeypadEnter : ImGuiKey_Enter;
    case VK_ESCAPE: return ImGuiKey_Escape;
    case VK_OEM_7: return ImGuiKey_Apostrophe;
    case VK_OEM_COMMA: return ImGuiKey_Comma;
    case VK_OEM_MINUS: return ImGuiKey_Minus;
    case VK_OEM_PERIOD: return ImGuiKey_Period;
    case VK_OEM_2: return ImGuiKey_Slash;
    case VK_OEM_1: return ImGuiKey_Semicolon;
    case VK_OEM_PLUS: return ImGuiKey_Equal;
    case VK_OEM_4: return ImGuiKey_LeftBracket;
    case VK_OEM_5: return ImGuiKey_Backslash;
    case VK_OEM_6: return ImGuiKey_RightBracket;
    case VK_OEM_3: return ImGuiKey_GraveAccent;
    case VK_CAPITAL: return ImGuiKey_CapsLock;
    case VK_SCROLL: return ImGuiKey_ScrollLock;
    case VK_NUMLOCK: return ImGuiKey_NumLock;
    case VK_SNAPSHOT: return ImGuiKey_PrintScreen;
    case VK_PAUSE: return ImGuiKey_Pause;
    case VK_DECIMAL: return ImGuiKey_KeypadDecimal;
    case VK_DIVIDE: return ImGuiKey_KeypadDivide;
    case VK_MULTIPLY: return ImGuiKey_KeypadMultiply;
    case VK_SUBTRACT: return ImGuiKey_KeypadSubtract;
    case VK_ADD: return ImGuiKey_KeypadAdd;
    case VK_LSHIFT: return ImGuiKey_LeftShift;
    case VK_RSHIFT: return ImGuiKey_RightShift;
    case VK_SHIFT: return ((flags >> 16) & 0xff) == 0x36 ? ImGuiKey_RightShift : ImGuiKey_LeftShift;
    case VK_LCONTROL: return ImGuiKey_LeftCtrl;
    case VK_RCONTROL: return ImGuiKey_RightCtrl;
    case VK_CONTROL: return (flags & (1L << 24)) ? ImGuiKey_RightCtrl : ImGuiKey_LeftCtrl;
    case VK_LMENU: return ImGuiKey_LeftAlt;
    case VK_RMENU: return ImGuiKey_RightAlt;
    case VK_MENU: return (flags & (1L << 24)) ? ImGuiKey_RightAlt : ImGuiKey_LeftAlt;
    case VK_LWIN: return ImGuiKey_LeftSuper;
    case VK_RWIN: return ImGuiKey_RightSuper;
    case VK_APPS: return ImGuiKey_Menu;
    default: return ImGuiKey_None;
    }
}

int MouseButton(UINT message, WPARAM key) noexcept {
    switch (message) {
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP:
    case WM_NCLBUTTONDOWN: case WM_NCLBUTTONDBLCLK: case WM_NCLBUTTONUP: return 0;
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: case WM_RBUTTONUP:
    case WM_NCRBUTTONDOWN: case WM_NCRBUTTONDBLCLK: case WM_NCRBUTTONUP: return 1;
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: case WM_MBUTTONUP:
    case WM_NCMBUTTONDOWN: case WM_NCMBUTTONDBLCLK: case WM_NCMBUTTONUP: return 2;
    case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK: case WM_XBUTTONUP:
    case WM_NCXBUTTONDOWN: case WM_NCXBUTTONDBLCLK: case WM_NCXBUTTONUP: return GET_XBUTTON_WPARAM(key) == XBUTTON1 ? 3 : 4;
    default: return -1;
    }
}
bool MouseRelease(UINT message) noexcept {
    return message == WM_LBUTTONUP || message == WM_RBUTTONUP ||
        message == WM_MBUTTONUP || message == WM_XBUTTONUP ||
        message == WM_NCLBUTTONUP || message == WM_NCRBUTTONUP ||
        message == WM_NCMBUTTONUP || message == WM_NCXBUTTONUP;
}
bool MouseMessage(UINT message) noexcept {
    return (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) || message == WM_NCMOUSEMOVE ||
        (message >= WM_NCLBUTTONDOWN && message <= WM_NCXBUTTONDBLCLK);
}
bool KeyboardMessage(UINT message) noexcept { return message >= WM_KEYFIRST && message <= WM_KEYLAST; }
std::uint32_t PhysicalKey(const hotkeys::KeyEvent& event, LPARAM flags) noexcept {
    if (event.vk == VK_SHIFT) return ((flags >> 16) & 0xff) == 0x36 ? VK_RSHIFT : VK_LSHIFT;
    if (event.vk == VK_CONTROL) return flags & (1LL << 24) ? VK_RCONTROL : VK_LCONTROL;
    if (event.vk == VK_MENU) return flags & (1LL << 24) ? VK_RMENU : VK_LMENU;
    return event.vk;
}

std::vector<unsigned char> LoadFont() {
    wchar_t directory[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(directory, MAX_PATH);
    if (!length || length >= MAX_PATH) return {};
    constexpr const wchar_t* names[]{L"\\Fonts\\msyh.ttc", L"\\Fonts\\msyhl.ttc",
        L"\\Fonts\\simhei.ttf", L"\\Fonts\\simsun.ttc"};
    for (const auto* name : names) {
        const std::wstring path = std::wstring(directory) + name;
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        LARGE_INTEGER size{};
        std::vector<unsigned char> bytes;
        if (GetFileSizeEx(file, &size) && size.QuadPart > 0 &&
            size.QuadPart <= (std::numeric_limits<int>::max)()) {
            try { bytes.resize(static_cast<std::size_t>(size.QuadPart)); }
            catch (...) { CloseHandle(file); throw; }
            DWORD read{};
            if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size()) bytes.clear();
        }
        CloseHandle(file);
        if (!bytes.empty()) return bytes;
    }
    return {};
}
}

struct RenderBridge::State {
    LogSink log;
    struct Route { void** slot{}; void* original{}; void* replacement{}; };
    struct Input {
        UINT message{}; WPARAM key{}; LPARAM flags{}; unsigned modifiers{};
        RAWMOUSE mouse{}; bool raw_mouse{};
    };
    struct Lease {
        State* state{};
        void* original{};
        explicit Lease(void** slot, bool window = false) noexcept {
            ExclusiveLock guard(routing_lock);
            if (window) original = reinterpret_cast<void*>(fallback_window_proc);
            else for (std::size_t i = 0; i < route_count; ++i) if (routes[i].slot == slot) { original = routes[i].original; break; }
            state = active;
            if (state) ++state->in_flight;
        }
        ~Lease() {
            if (state) {
                ExclusiveLock guard(routing_lock);
                if (--state->in_flight == 0) WakeAllConditionVariable(&drained);
            }
        }
    };

    static SRWLOCK routing_lock;
    static CONDITION_VARIABLE drained;
    static State* active;
    // Retained after Stop: a later hook may still chain through our resident code.
    static std::array<Route, 5> routes;
    static std::size_t route_count;
    static WNDPROC fallback_window_proc;
    static bool restart_blocked; // routing_lock; an external hook still chains through these routes.

    std::mutex lifecycle;
    SRWLOCK render_lock = SRWLOCK_INIT;
    SRWLOCK input_lock = SRWLOCK_INIT;
    SRWLOCK shortcut_lock = SRWLOCK_INIT;
    unsigned in_flight{}; // routing_lock
    std::atomic_bool enabled{}, ready{}, menu{true}, game_posted{}, destroyed{};
    std::atomic<HWND> window{};
    std::atomic_uint menu_binding{VK_INSERT};
    hotkeys::ShortcutState menu_shortcut; // shortcut_lock, Worker and Present.
    std::atomic_bool menu_request{};
    bool owner_menu{}, owns_capture{}; // Window owner thread only.
    std::array<bool, 256> game_keys{}, menu_keys{};
    unsigned game_buttons{}, menu_buttons{};
    std::atomic_bool menu_focused{};
    WNDPROC previous_proc{};
    void (*game_callback)(void*){};
    void (*draw_callback)(void*){};
    void* callback_context{};
    bool game_running{}, game_faulted{}, draw_faulted{};
    bool win32_ready{}, dx11_ready{};
    std::array<Input, 512> input{};
    std::size_t input_count{};
    bool input_reset{};
    unsigned captured_buttons{};
    bool raw_mouse_active{}, virtual_mouse_valid{}; // Render thread only.
    ImVec2 virtual_mouse{};
    std::vector<unsigned char> font;
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> device_context;
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11ShaderResourceView> product_icon;
    ImGuiContext* imgui{};

    static bool WriteSlot(Route& route, bool install) noexcept {
        DWORD protection{};
        if (!VirtualProtect(route.slot, sizeof(void*), PAGE_READWRITE, &protection)) return false;
        void* expected = install ? route.original : route.replacement;
        void* desired = install ? route.replacement : route.original;
        void* observed = InterlockedCompareExchangePointer(
            reinterpret_cast<void* volatile*>(route.slot), desired, expected);
        DWORD ignored{};
        const bool restored = VirtualProtect(route.slot, sizeof(void*), protection, &ignored) != FALSE;
        FlushInstructionCache(GetCurrentProcess(), route.slot, sizeof(void*));
        return observed == expected && restored;
    }

    static HRESULT STDMETHODCALLTYPE Present(IDXGISwapChain* swap, UINT interval, UINT flags) noexcept {
        Lease lease(*reinterpret_cast<void***>(swap) + 8);
        try { if (lease.state && !(flags & DXGI_PRESENT_TEST)) lease.state->Frame(swap); }
        catch (...) { if (lease.state) lease.state->log(LogLevel::error, "Render callback failed"); }
        try { return lease.original ? reinterpret_cast<PresentFn>(lease.original)(swap, interval, flags) : DXGI_ERROR_INVALID_CALL; }
        catch (...) { return E_FAIL; }
    }
    static HRESULT STDMETHODCALLTYPE Present1(IDXGISwapChain1* swap, UINT interval, UINT flags,
                                              const DXGI_PRESENT_PARAMETERS* parameters) noexcept {
        Lease lease(*reinterpret_cast<void***>(swap) + 22);
        try { if (lease.state && !(flags & DXGI_PRESENT_TEST)) lease.state->Frame(swap); }
        catch (...) { if (lease.state) lease.state->log(LogLevel::error, "Render callback failed"); }
        try { return lease.original ? reinterpret_cast<Present1Fn>(lease.original)(swap, interval, flags, parameters) : DXGI_ERROR_INVALID_CALL; }
        catch (...) { return E_FAIL; }
    }
    static HRESULT STDMETHODCALLTYPE Resize(IDXGISwapChain* swap, UINT count, UINT width,
                                            UINT height, DXGI_FORMAT format, UINT flags) noexcept {
        Lease lease(*reinterpret_cast<void***>(swap) + 13);
        try {
            if (!lease.original) return DXGI_ERROR_INVALID_CALL;
            const auto original = reinterpret_cast<ResizeFn>(lease.original);
            if (!lease.state) return original(swap, count, width, height, format, flags);
            ExclusiveLock guard(lease.state->render_lock);
            if (lease.state->chain.Get() == swap) lease.state->target.Reset();
            return original(swap, count, width, height, format, flags);
        } catch (...) { return E_FAIL; }
    }

    void Wake() noexcept {
        const HWND current = window.load(std::memory_order_acquire);
        if (!enabled.load(std::memory_order_acquire) || !current || destroyed.load() || game_posted.exchange(true)) return;
        if (!PostMessageW(current, kGameMessage, reinterpret_cast<WPARAM>(this), kGameMessageTag)) game_posted.store(false);
    }

    void Queue(UINT message, WPARAM key, LPARAM flags) noexcept {
        unsigned modifiers{};
        if (GetKeyState(VK_CONTROL) & 0x8000) modifiers |= 1;
        if (GetKeyState(VK_SHIFT) & 0x8000) modifiers |= 2;
        if (GetKeyState(VK_MENU) & 0x8000) modifiers |= 4;
        if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) modifiers |= 8;
        ExclusiveLock guard(input_lock);
        if (input_count && (message == WM_MOUSEMOVE || message == WM_NCMOUSEMOVE)) {
            auto& last = input[input_count - 1];
            if (!last.raw_mouse && last.message == message) {
                last = {message, key, flags, modifiers};
                return;
            }
        }
        if (input_count == input.size()) { input_count = 0; input_reset = true; }
        input[input_count++] = {message, key, flags, modifiers};
    }

    void QueueMouse(const RAWMOUSE& mouse) noexcept {
        ExclusiveLock guard(input_lock);
        // Motion can arrive at several kHz. Preserve button/wheel ordering,
        // while retaining only one accumulated motion sample between edges.
        if (input_count && !mouse.usButtonFlags) {
            auto& last = input[input_count - 1];
            if (last.raw_mouse && !last.mouse.usButtonFlags && last.mouse.usFlags == mouse.usFlags) {
                if (mouse.usFlags & MOUSE_MOVE_ABSOLUTE) last.mouse = mouse;
                else {
                    auto sum = [](LONG a, LONG b) {
                        return static_cast<LONG>(std::clamp<long long>(static_cast<long long>(a) + b,
                            (std::numeric_limits<LONG>::min)(), (std::numeric_limits<LONG>::max)()));
                    };
                    last.mouse.lLastX = sum(last.mouse.lLastX, mouse.lLastX);
                    last.mouse.lLastY = sum(last.mouse.lLastY, mouse.lLastY);
                }
                return;
            }
        }
        if (input_count == input.size()) { input_count = 0; input_reset = true; }
        Input event{}; event.mouse = mouse; event.raw_mouse = true;
        input[input_count++] = event;
    }

    bool OwnsInput() const noexcept {
        return enabled.load(std::memory_order_acquire) && ready.load(std::memory_order_acquire) && menu.load(std::memory_order_acquire);
    }

    void PublishMenuRequest() noexcept {
        const bool requested = OwnsInput();
        if (menu_request.exchange(requested, std::memory_order_acq_rel) != requested)
            menu_input::Request(requested);
    }

    void ReleaseMenuCapture(HWND hwnd) noexcept {
        captured_buttons = 0;
        if (owns_capture && GetCapture() == hwnd) ReleaseCapture();
        owns_capture = false;
    }

    void CaptureMenuButton(HWND hwnd, unsigned bit, bool released) noexcept {
        if (released) {
            captured_buttons &= ~bit;
            if (!captured_buttons) ReleaseMenuCapture(hwnd);
        } else if (menu_focused.load(std::memory_order_acquire)) {
            captured_buttons |= bit;
            // Do not claim capture already owned by the game or another window.
            if (!GetCapture()) {
                SetCapture(hwnd);
                owns_capture = GetCapture() == hwnd;
            }
        }
    }

    void SyncOwnerMenu() noexcept {
        const bool visible = OwnsInput();
        if (owner_menu == visible) return;
        owner_menu = visible;
        {
            ExclusiveLock guard(input_lock);
            input_count = 0;
            input_reset = true;
        }
        if (!visible) {
            ReleaseMenuCapture(window.load(std::memory_order_acquire));
            hotkeys::CancelCapture();
        }
    }

    void MenuChanged() noexcept {
        PublishMenuRequest();
        if (!menu.load(std::memory_order_acquire)) hotkeys::CancelCapture();
        const auto hwnd = window.load(std::memory_order_acquire);
        if (hwnd && GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId()) SyncOwnerMenu();
        Wake();
    }

    void SetMenu(bool visible) noexcept {
        menu.store(visible, std::memory_order_release);
        MenuChanged();
    }

    bool ForwardKey(const hotkeys::KeyEvent& event, LPARAM flags, bool visible) noexcept {
        const auto vk = PhysicalKey(event, flags);
        if (!vk || vk >= game_keys.size()) return !visible;
        if (event.down) {
            if (visible) { menu_keys[vk] = true; return false; }
            if (menu_keys[vk]) return false;
            game_keys[vk] = true;
            return true;
        }
        const bool was_game = game_keys[vk];
        const bool was_menu = menu_keys[vk];
        game_keys[vk] = menu_keys[vk] = false;
        return visible ? was_game : !was_menu || was_game;
    }

    bool ForwardMouse(UINT message, WPARAM key, bool visible) noexcept {
        const int button = MouseButton(message, key);
        if (button < 0) return !visible;
        const unsigned bit = 1u << button;
        if (!MouseRelease(message)) {
            if (visible) { menu_buttons |= bit; return false; }
            if (menu_buttons & bit) return false;
            game_buttons |= bit; return true;
        }
        const bool was_game = (game_buttons & bit) != 0;
        const bool was_menu = (menu_buttons & bit) != 0;
        game_buttons &= ~bit; menu_buttons &= ~bit;
        return visible ? was_game : !was_menu || was_game;
    }

    bool ForwardRawMouse(HWND hwnd, const RAWMOUSE& mouse, bool visible) noexcept {
        constexpr USHORT makes[]{RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_DOWN,
            RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_5_DOWN};
        constexpr USHORT breaks[]{RI_MOUSE_LEFT_BUTTON_UP, RI_MOUSE_RIGHT_BUTTON_UP,
            RI_MOUSE_MIDDLE_BUTTON_UP, RI_MOUSE_BUTTON_4_UP, RI_MOUSE_BUTTON_5_UP};
        unsigned game_makes{};
        bool forward = !visible, release_only = visible && !(mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && mouse.lLastX == 0 && mouse.lLastY == 0 &&
            (mouse.usButtonFlags & (RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) == 0;
        bool game_release = false;
        for (unsigned i = 0; i < 5; ++i) {
            const unsigned bit = 1u << i;
            if (mouse.usButtonFlags & makes[i]) {
                release_only = false;
                if (visible) menu_buttons |= bit;
                else if (menu_buttons & bit) forward = false;
                else game_makes |= bit;
                if (visible) CaptureMenuButton(hwnd, bit, false);
            }
            if (mouse.usButtonFlags & breaks[i]) {
                const bool was_game = (game_buttons & bit) != 0;
                const bool was_menu = (menu_buttons & bit) != 0;
                game_release |= was_game;
                if (!was_game) release_only = false;
                if (!visible && was_menu && !was_game) forward = false;
                game_buttons &= ~bit; menu_buttons &= ~bit;
                if (visible) CaptureMenuButton(hwnd, bit, true);
            }
        }
        // A mixed packet cannot be edited through its OS handle. Forwarding it
        // would leak motion/wheel/presses to the game, so only a clean break for
        // a previously forwarded game button is allowed while the menu owns it.
        if (forward) game_buttons |= game_makes;
        return forward || (release_only && game_release);
    }

    hotkeys::Binding MenuBinding() const noexcept {
        const unsigned packed = menu_binding.load(std::memory_order_acquire);
        return {packed & 0xffU, packed >> 8, false};
    }

    bool MenuShortcutMake(const hotkeys::KeyEvent& event) const noexcept {
        const auto binding = MenuBinding();
        if (!event.down || !event.vk || event.vk != binding.vk) return false;
        const auto frame = hotkeys::ReadShortcutFrame(window.load(std::memory_order_acquire), binding);
        // Routing only. Legacy/Raw messages never advance the shortcut phase or
        // toggle the menu; the shared physical sampler is its sole authority.
        return frame.active && frame.modifiers == binding.modifiers;
    }

    void ToggleMenu() noexcept {
        bool visible = menu.load(std::memory_order_acquire);
        while (!menu.compare_exchange_weak(visible, !visible, std::memory_order_acq_rel)) {}
        MenuChanged();
    }

    void PollMenu() noexcept {
        if (!enabled.load(std::memory_order_acquire) || destroyed.load(std::memory_order_acquire)) return;
        // 紧急放行：End 键走物理采样，游戏已经不吃按键时仍然有效。
        {
            static bool end_down{};
            const bool end_now = (GetAsyncKeyState(VK_END) & 0x8000) != 0;
            if (end_now && !end_down) menu_input::RequestFullReset();
            end_down = end_now;
        }
        bool pressed{};
        {
            ExclusiveLock guard(shortcut_lock);
            const auto binding = MenuBinding();
            const auto frame = hotkeys::ReadShortcutFrame(window.load(std::memory_order_acquire), binding);
            menu_focused.store(frame.active, std::memory_order_relaxed);
            pressed = hotkeys::ShortcutPressed(binding, menu_shortcut, frame, hotkeys::Capturing());
        }
        // 除了绑定的菜单键，Insert 也始终可切换（物理采样）：避免热键被改成 PageUp 后
        // 用户按 Insert 打不开/关不掉菜单，看起来像“游戏无法操控”。
        {
            static bool insert_down{};
            const bool insert_now = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
            if (insert_now && !insert_down && !hotkeys::Capturing()) {
                ToggleMenu();
                insert_down = insert_now;
                return;
            }
            insert_down = insert_now;
        }
        if (pressed) ToggleMenu();
    }

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM key, LPARAM flags) noexcept {
        Lease lease(nullptr, true);
        auto original = reinterpret_cast<WNDPROC>(lease.original);
        try {
            State* self = lease.state;
            if (self && hwnd == self->window.load()) {
                if (message == WM_CANCELMODE || message == WM_KILLFOCUS || (message == WM_ACTIVATEAPP && !key)) {
                    self->ReleaseMenuCapture(hwnd);
                }
                if (message == WM_CAPTURECHANGED) { self->captured_buttons = 0; self->owns_capture = false; }
                if (message == WM_NCDESTROY) {
                    self->destroyed.store(true);
                    self->ready.store(false);
                    self->PublishMenuRequest();
                }
                if (message == kGameMessage && key == reinterpret_cast<WPARAM>(self) && flags == kGameMessageTag) {
                    self->game_posted.store(false);
                    if (self->enabled.load()) self->SyncOwnerMenu();
                    if (self->enabled.load() && !self->game_running && !self->game_faulted && self->game_callback) {
                        self->game_running = true;
                        try { self->game_callback(self->callback_context); }
                        catch (...) { self->game_faulted = true; self->log(LogLevel::error, "Game callback failed"); }
                        self->game_running = false;
                    }
                    return 0;
                }
                if (self->enabled.load()) {
                    self->SyncOwnerMenu();
                    hotkeys::OnWindowMessage(hwnd, message, key, flags);
                    if (message == WM_KILLFOCUS || message == WM_CANCELMODE ||
                        (message == WM_ACTIVATE && LOWORD(key) == WA_INACTIVE) || (message == WM_ACTIVATEAPP && !key)) {
                        self->ReleaseMenuCapture(hwnd);
                        self->menu_focused.store(false);
                        self->game_keys.fill(false); self->menu_keys.fill(false);
                        self->game_buttons = self->menu_buttons = 0;
                        { ExclusiveLock guard(self->input_lock); self->input_count = 0; self->input_reset = true; }
                    }
                    if (message == WM_INPUT) {
                        RAWINPUT raw{};
                        UINT size = sizeof(raw);
                        const UINT read = GetRawInputData(reinterpret_cast<HRAWINPUT>(flags), RID_INPUT,
                            &raw, &size, sizeof(RAWINPUTHEADER));
                        if (read != static_cast<UINT>(-1) && read >= sizeof(RAWINPUTHEADER)) {
                            if (raw.header.dwType == RIM_TYPEKEYBOARD && read >= sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD)) {
                                const auto event = hotkeys::OnRawKeyboard(hwnd, raw.data.keyboard);
                                const LPARAM key_flags = 1 | (static_cast<LPARAM>(raw.data.keyboard.MakeCode) << 16) |
                                    ((raw.data.keyboard.Flags & RI_KEY_E0) ? 1LL << 24 : 0) | (event.down ? 0 : 1LL << 31);
                                if (self->MenuShortcutMake(event)) {
                                    self->ForwardKey(event, key_flags, true);
                                    return DefWindowProcW(hwnd, message, key, flags);
                                }
                                const bool visible = self->OwnsInput();
                                if (visible && self->menu_focused.load()) self->Queue(event.down ? WM_KEYDOWN : WM_KEYUP, event.vk, key_flags);
                                if (!self->ForwardKey(event, key_flags, visible)) return DefWindowProcW(hwnd, message, key, flags);
                            } else if (raw.header.dwType == RIM_TYPEMOUSE && read >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) {
                                constexpr USHORT button_down[]{RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_5_DOWN};
                                constexpr USHORT button_up[]{RI_MOUSE_MIDDLE_BUTTON_UP, RI_MOUSE_BUTTON_4_UP, RI_MOUSE_BUTTON_5_UP};
                                constexpr UINT downs[]{WM_MBUTTONDOWN, WM_XBUTTONDOWN, WM_XBUTTONDOWN};
                                constexpr UINT ups[]{WM_MBUTTONUP, WM_XBUTTONUP, WM_XBUTTONUP};
                                bool shortcut = false;
                                for (unsigned i = 0; i < 3; ++i) for (unsigned release = 0; release < 2; ++release) {
                                    if (!(raw.data.mouse.usButtonFlags & (release ? button_up[i] : button_down[i]))) continue;
                                    const UINT mouse_message = release ? ups[i] : downs[i];
                                    const WPARAM mouse_key = i == 0 ? 0 : MAKEWPARAM(0, i == 1 ? XBUTTON1 : XBUTTON2);
                                    hotkeys::OnWindowMessage(hwnd, mouse_message, mouse_key, 0);
                                    if (self->MenuShortcutMake(hotkeys::DecodeKeyEvent(mouse_message, mouse_key, 0))) {
                                        self->menu_buttons |= 1u << (i + 2); shortcut = true;
                                    }
                                }
                                if (shortcut) return DefWindowProcW(hwnd, message, key, flags);
                                const bool visible = self->OwnsInput();
                                if (visible && self->menu_focused.load()) self->QueueMouse(raw.data.mouse);
                                if (!self->ForwardRawMouse(hwnd, raw.data.mouse, visible)) return DefWindowProcW(hwnd, message, key, flags);
                            } else if (self->OwnsInput()) return DefWindowProcW(hwnd, message, key, flags);
                        } else if (self->OwnsInput()) return DefWindowProcW(hwnd, message, key, flags);
                    } else {
                        const auto event = hotkeys::DecodeKeyEvent(message, key, flags);
                        if (self->MenuShortcutMake(event)) {
                            if (MouseButton(message, key) >= 0) self->ForwardMouse(message, key, true);
                            else self->ForwardKey(event, flags, true);
                            return message == WM_XBUTTONDOWN || message == WM_XBUTTONDBLCLK ? TRUE : 0;
                        }
                    }
                    const bool mouse = MouseMessage(message);
                    const bool keyboard = KeyboardMessage(message);
                    const bool focus = message == WM_SETFOCUS || message == WM_KILLFOCUS;
                    const bool visible = self->OwnsInput();
                    if (focus || (visible && (mouse || keyboard || message == WM_MOUSELEAVE))) self->Queue(message, key, flags);
                    if (message == WM_UNICHAR && key == UNICODE_NOCHAR) return TRUE;
                    if (visible && message == WM_SETCURSOR && LOWORD(flags) == HTCLIENT) {
                        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                        return TRUE;
                    }
                    const int button = MouseButton(message, key);
                    if (visible && button >= 0) self->CaptureMenuButton(hwnd, 1u << button, MouseRelease(message));
                    if (mouse && !self->ForwardMouse(message, key, visible)) return message == WM_XBUTTONDOWN || message == WM_XBUTTONDBLCLK ? TRUE : 0;
                    if (keyboard) {
                        const auto event = hotkeys::DecodeKeyEvent(message, key, flags);
                        // 小键盘/Insert 等按键继续交给上一个 WndProc（Carbird 等覆盖层的热键），
                        // 避免 Kibo 吞掉消息后别的覆盖层收不到。Kibo 自己的热键走 Raw Input，不受影响。
                        if ((event.vk >= VK_NUMPAD0 && event.vk <= VK_DIVIDE) || event.vk == VK_INSERT) {
                            return original ? CallWindowProcW(original, hwnd, message, key, flags)
                                            : DefWindowProcW(hwnd, message, key, flags);
                        }
                        if (!self->ForwardKey(event, flags, visible)) return 0;
                    }
                }
            }
            return original ? CallWindowProcW(original, hwnd, message, key, flags) : DefWindowProcW(hwnd, message, key, flags);
        } catch (...) { return DefWindowProcW(hwnd, message, key, flags); }
    }

    void ApplyInput() {
        std::array<Input, 512> batch{};
        std::size_t count{};
        bool reset{};
        {
            ExclusiveLock guard(input_lock);
            count = input_count;
            for (std::size_t i = 0; i < count; ++i) batch[i] = input[i];
            input_count = 0;
            reset = input_reset;
            input_reset = false;
        }
        ImGuiIO& io = ImGui::GetIO();
        if (reset) {
            io.ClearEventsQueue(); io.ClearInputKeys(); io.ClearInputMouse();
            raw_mouse_active = virtual_mouse_valid = false;
        }
        // Select one mouse provider for this menu session. Legacy and raw input
        // can describe the same physical click/wheel/motion; use raw exclusively
        // after its first packet, including legacy events earlier in this batch.
        for (std::size_t i = 0; i < count; ++i) if (batch[i].raw_mouse) raw_mouse_active = true;
        POINT cursor_position{};
        const bool system_pointer = OwnsInput() && menu_focused.load() &&
            GetCursorPos(&cursor_position) && ScreenToClient(window.load(), &cursor_position);
        if (system_pointer) {
            // Cursor.lockState is None while the menu owns input. Use Windows'
            // accelerated absolute position, instead of also integrating raw deltas.
            virtual_mouse = {static_cast<float>(cursor_position.x), static_cast<float>(cursor_position.y)};
            virtual_mouse_valid = true;
            io.AddMousePosEvent(virtual_mouse.x, virtual_mouse.y);
        }
        auto initialize_pointer = [&] {
            if (virtual_mouse_valid) return;
            virtual_mouse = io.MousePos;
            if (virtual_mouse.x < 0 || virtual_mouse.y < 0 || virtual_mouse.x >= io.DisplaySize.x || virtual_mouse.y >= io.DisplaySize.y)
                virtual_mouse = {io.DisplaySize.x * .5f, io.DisplaySize.y * .5f};
            virtual_mouse_valid = true;
        };
        for (std::size_t i = 0; i < count; ++i) {
            const auto& event = batch[i];
            if (event.raw_mouse) {
                initialize_pointer();
                const auto& mouse = event.mouse;
                if (!system_pointer && (mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                    const bool desktop = (mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
                    const int width = GetSystemMetrics(desktop ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
                    const int height = GetSystemMetrics(desktop ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
                    POINT point{static_cast<LONG>(static_cast<double>(mouse.lLastX) * (width - 1) / 65535.0),
                        static_cast<LONG>(static_cast<double>(mouse.lLastY) * (height - 1) / 65535.0)};
                    if (desktop) { point.x += GetSystemMetrics(SM_XVIRTUALSCREEN); point.y += GetSystemMetrics(SM_YVIRTUALSCREEN); }
                    if (ScreenToClient(window.load(), &point)) virtual_mouse = {static_cast<float>(point.x), static_cast<float>(point.y)};
                } else if (!system_pointer) {
                    virtual_mouse.x += static_cast<float>(mouse.lLastX);
                    virtual_mouse.y += static_cast<float>(mouse.lLastY);
                }
                if (!system_pointer) {
                    virtual_mouse.x = std::clamp(virtual_mouse.x, 0.0f, std::max(0.0f, io.DisplaySize.x - 1));
                    virtual_mouse.y = std::clamp(virtual_mouse.y, 0.0f, std::max(0.0f, io.DisplaySize.y - 1));
                    io.AddMousePosEvent(virtual_mouse.x, virtual_mouse.y);
                }
                constexpr USHORT makes[]{RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_5_DOWN};
                constexpr USHORT breaks[]{RI_MOUSE_LEFT_BUTTON_UP, RI_MOUSE_RIGHT_BUTTON_UP, RI_MOUSE_MIDDLE_BUTTON_UP, RI_MOUSE_BUTTON_4_UP, RI_MOUSE_BUTTON_5_UP};
                for (int button = 0; button < 5; ++button) {
                    if (mouse.usButtonFlags & makes[button]) io.AddMouseButtonEvent(button, true);
                    if (mouse.usButtonFlags & breaks[button]) io.AddMouseButtonEvent(button, false);
                }
                const float wheel = static_cast<float>(static_cast<SHORT>(mouse.usButtonData)) / WHEEL_DELTA;
                if (mouse.usButtonFlags & RI_MOUSE_WHEEL) io.AddMouseWheelEvent(0, wheel);
                if (mouse.usButtonFlags & RI_MOUSE_HWHEEL) io.AddMouseWheelEvent(-wheel, 0);
                continue;
            }
            if (raw_mouse_active && (MouseMessage(event.message) || event.message == WM_MOUSELEAVE)) continue;
            const int button = MouseButton(event.message, event.key);
            if (button >= 0) io.AddMouseButtonEvent(button, !MouseRelease(event.message));
            if (!system_pointer && (event.message == WM_MOUSEMOVE || event.message == WM_NCMOUSEMOVE)) {
                POINT point{GET_X_LPARAM(event.flags), GET_Y_LPARAM(event.flags)};
                if (event.message == WM_MOUSEMOVE || ScreenToClient(window.load(), &point)) {
                    virtual_mouse = {static_cast<float>(point.x), static_cast<float>(point.y)};
                    virtual_mouse_valid = true;
                    io.AddMousePosEvent(virtual_mouse.x, virtual_mouse.y);
                }
            }
            else if (event.message == WM_MOUSELEAVE) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
            else if (event.message == WM_MOUSEWHEEL) io.AddMouseWheelEvent(0, static_cast<float>(GET_WHEEL_DELTA_WPARAM(event.key)) / WHEEL_DELTA);
            else if (event.message == WM_MOUSEHWHEEL) io.AddMouseWheelEvent(-static_cast<float>(GET_WHEEL_DELTA_WPARAM(event.key)) / WHEEL_DELTA, 0);
            else if (event.message == WM_SETFOCUS || event.message == WM_KILLFOCUS) io.AddFocusEvent(event.message == WM_SETFOCUS);
            else if (event.message == WM_CHAR || event.message == WM_SYSCHAR) io.AddInputCharacterUTF16(static_cast<ImWchar16>(event.key));
            else if (event.message == WM_UNICHAR && event.key != UNICODE_NOCHAR) io.AddInputCharacter(static_cast<unsigned>(event.key));
            else if (event.message == WM_KEYDOWN || event.message == WM_SYSKEYDOWN || event.message == WM_KEYUP || event.message == WM_SYSKEYUP) {
                io.AddKeyEvent(ImGuiMod_Ctrl, (event.modifiers & 1) != 0);
                io.AddKeyEvent(ImGuiMod_Shift, (event.modifiers & 2) != 0);
                io.AddKeyEvent(ImGuiMod_Alt, (event.modifiers & 4) != 0);
                io.AddKeyEvent(ImGuiMod_Super, (event.modifiers & 8) != 0);
                const ImGuiKey mapped = KeyForMessage(event.key, event.flags);
                if (mapped != ImGuiKey_None) io.AddKeyEvent(mapped, event.message == WM_KEYDOWN || event.message == WM_SYSKEYDOWN);
            }
        }
        if (!system_pointer && raw_mouse_active && virtual_mouse_valid && OwnsInput() && menu_focused.load())
            io.AddMousePosEvent(virtual_mouse.x, virtual_mouse.y);
    }

    void ReleaseRenderer() noexcept {
        ready.store(false);
        PublishMenuRequest();
        if (imgui) {
            const auto previous = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(imgui);
            if (dx11_ready) ImGui_ImplDX11_Shutdown();
            if (win32_ready) ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext(imgui);
            ImGui::SetCurrentContext(previous == imgui ? nullptr : previous);
        }
        imgui = nullptr;
        win32_ready = dx11_ready = false;
        menu::product_icon = 0;
        product_icon.Reset();
        target.Reset();
        device_context.Reset();
        device.Reset();
        chain.Reset();
    }

    bool Bind(IDXGISwapChain* swap) {
        DXGI_SWAP_CHAIN_DESC description{};
        if (FAILED(swap->GetDesc(&description)) || !description.OutputWindow || !IsWindow(description.OutputWindow)) return false;
        DWORD process{};
        if (!GetWindowThreadProcessId(description.OutputWindow, &process) || process != GetCurrentProcessId()) return false;
        if (FAILED(swap->GetDevice(IID_PPV_ARGS(device.ReleaseAndGetAddressOf())))) return false;
        device->GetImmediateContext(device_context.ReleaseAndGetAddressOf());
        chain = swap;
        CurrentContext restore_context(ImGui::GetCurrentContext());
        imgui = ImGui::CreateContext();
        if (!imgui) { ReleaseRenderer(); return false; }
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
        if (!font.empty()) menu::InstallFonts(font.data(), static_cast<int>(font.size()));
        menu::ApplyStyle();
        win32_ready = ImGui_ImplWin32_Init(description.OutputWindow);
        dx11_ready = win32_ready && ImGui_ImplDX11_Init(device.Get(), device_context.Get());
        if (!dx11_ready) { ReleaseRenderer(); return false; }
        product_icon.Attach(CreateProductIcon(device.Get()));
        menu::product_icon = static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(product_icon.Get()));
        {
            ExclusiveLock guard(routing_lock);
            if (!enabled.load()) { ReleaseRenderer(); return false; }
            SetLastError(ERROR_SUCCESS);
            const LONG_PTR previous = SetWindowLongPtrW(description.OutputWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WindowProc));
            if (!previous && GetLastError() != ERROR_SUCCESS) { ReleaseRenderer(); return false; }
            previous_proc = reinterpret_cast<WNDPROC>(previous);
            fallback_window_proc = previous_proc;
            window.store(description.OutputWindow);
            ready.store(true);
            PublishMenuRequest();
        }
        return true;
    }

    void Frame(IDXGISwapChain* swap) {
        if (!enabled.load() || destroyed.load()) return;
        TryLock guard(render_lock);
        if (!guard.lock || !enabled.load()) return;
        if (!chain && !Bind(swap)) return;
        if (chain.Get() != swap) return;
        // Read-only native sampling must not depend on the game's owner pump:
        // it may be busy, or a later WndProc may stop forwarding our messages.
        // Worker and Present share one physical edge and perform no Game work.
        PollMenu();
        Wake();
        if (draw_faulted) return;
        CurrentContext current(imgui);
        if (!target) {
            ComPtr<ID3D11Texture2D> buffer;
            if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(buffer.GetAddressOf()))) ||
                FAILED(device->CreateRenderTargetView(buffer.Get(), nullptr, target.GetAddressOf()))) return;
        }
        ImGui_ImplDX11_NewFrame();
        // Backend polling and raw motion must not enqueue competing positions.
        // ApplyInput supplies one coordinate source and all native input edges.
        auto& io = ImGui::GetIO();
        const bool accepting = io.AppAcceptingEvents;
        io.SetAppAcceptingEvents(false);
        ImGui_ImplWin32_NewFrame();
        io.SetAppAcceptingEvents(accepting);
        ApplyInput();
        ImGui::GetIO().MouseDrawCursor = menu.load();
        ImGui::NewFrame();
        try { if (draw_callback) draw_callback(callback_context); }
        catch (...) { draw_faulted = true; log(LogLevel::error, "Draw callback failed"); }
        ImGui::Render();
        OutputTargets restore_targets(device_context.Get());
        ID3D11RenderTargetView* render_target = target.Get();
        device_context->OMSetRenderTargets(1, &render_target, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }

    bool Discover(std::string& error) {
        {
            ExclusiveLock guard(routing_lock);
            if (restart_blocked) {
                error = "A previous render hook could not be detached; its forwarding routes must remain unchanged";
                return false;
            }
        }
        // A real QueryInterface is required before accessing IDXGISwapChain1 slot 22.
        // The original image accessed it through an unchecked base-interface table.
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        const wchar_t* class_name = L"KiboReconstructedD3D11Probe";
        WNDCLASSEXW window_class{};
        window_class.cbSize = sizeof(window_class);
        window_class.lpfnWndProc = DefWindowProcW;
        window_class.hInstance = instance;
        window_class.lpszClassName = class_name;
        const ATOM atom = RegisterClassExW(&window_class);
        if (!atom) { error = "Could not register the D3D11 probe window"; return false; }
        const HWND probe = CreateWindowExW(0, class_name, L"", WS_OVERLAPPEDWINDOW,
            0, 0, 100, 100, nullptr, nullptr, instance, nullptr);
        ComPtr<IDXGISwapChain> swap;
        ComPtr<ID3D11Device> probe_device;
        ComPtr<ID3D11DeviceContext> probe_context;
        HRESULT result = E_FAIL;
        if (probe) {
            DXGI_SWAP_CHAIN_DESC description{};
            description.BufferDesc.Width = description.BufferDesc.Height = 100;
            description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            description.SampleDesc.Count = 1;
            description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            description.BufferCount = 2;
            description.OutputWindow = probe;
            description.Windowed = TRUE;
            description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE,
                nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &description,
                swap.GetAddressOf(), probe_device.GetAddressOf(), nullptr, probe_context.GetAddressOf());
        }
        if (SUCCEEDED(result)) {
            ComPtr<IDXGISwapChain1> swap1;
            swap.As(&swap1);
            ExclusiveLock guard(routing_lock);
            if (active) { error = "Another render bridge is already active"; result = E_FAIL; }
            else {
                route_count = 0;
                auto add = [](void** table, std::size_t index, void* replacement) {
                    for (std::size_t i = 0; i < route_count; ++i) if (routes[i].slot == table + index) return;
                    routes[route_count++] = {table + index, table[index], replacement};
                };
                auto** table = *reinterpret_cast<void***>(swap.Get());
                add(table, 8, reinterpret_cast<void*>(&Present));
                add(table, 13, reinterpret_cast<void*>(&Resize));
                if (swap1) {
                    auto** table1 = *reinterpret_cast<void***>(swap1.Get());
                    add(table1, 8, reinterpret_cast<void*>(&Present));
                    add(table1, 13, reinterpret_cast<void*>(&Resize));
                    add(table1, 22, reinterpret_cast<void*>(&Present1));
                }
                active = this;
                for (std::size_t i = 0; i < route_count; ++i) {
                    if (!WriteSlot(routes[i], true)) {
                        for (std::size_t j = 0; j <= i; ++j)
                            if (!WriteSlot(routes[j], false)) restart_blocked = true;
                        active = nullptr;
                        error = "Could not install the D3D11 swap-chain hooks";
                        result = E_FAIL;
                        break;
                    }
                }
            }
        } else error = "Could not create the D3D11 probe swap chain";
        swap.Reset();
        probe_context.Reset();
        probe_device.Reset();
        if (probe) DestroyWindow(probe);
        UnregisterClassW(class_name, instance);
        return SUCCEEDED(result);
    }
};

SRWLOCK RenderBridge::State::routing_lock = SRWLOCK_INIT;
CONDITION_VARIABLE RenderBridge::State::drained = CONDITION_VARIABLE_INIT;
RenderBridge::State* RenderBridge::State::active{};
std::array<RenderBridge::State::Route, 5> RenderBridge::State::routes{};
std::size_t RenderBridge::State::route_count{};
WNDPROC RenderBridge::State::fallback_window_proc{};
bool RenderBridge::State::restart_blocked{};

RenderBridge::RenderBridge() : state_(std::make_unique<State>()) {}
RenderBridge::~RenderBridge() { Stop(); }

bool RenderBridge::Start(void (*game_callback)(void*), void (*draw_callback)(void*),
                         void* context, std::string& error) {
    std::lock_guard guard(state_->lifecycle);
    error.clear();
    if (state_->enabled.load()) { error = "The render bridge is already started"; return false; }
    state_->font = LoadFont();
    state_->game_callback = game_callback;
    state_->draw_callback = draw_callback;
    state_->callback_context = context;
    state_->destroyed.store(false);
    state_->game_posted.store(false);
    state_->game_faulted = state_->draw_faulted = false;
    state_->menu_shortcut = {};
    if (!state_->Discover(error)) return false;
    state_->enabled.store(true);
    return true;
}

void RenderBridge::Stop() noexcept {
    try {
        std::lock_guard lifecycle(state_->lifecycle);
        hotkeys::CancelCapture();
        state_->enabled.store(false);
        state_->PublishMenuRequest();
        const HWND input_window = state_->window.load();
        if (input_window && !state_->destroyed.load()) {
            // Release capture on its owning thread before restoring the WndProc.
            // No routing/render lock is held while the owner handles this message.
            DWORD_PTR ignored{};
            if (!SendMessageTimeoutW(input_window, WM_CANCELMODE, 0, 0,
                    SMTO_ABORTIFHUNG | SMTO_BLOCK, 1000, &ignored))
                state_->log(LogLevel::error, "the window owner did not acknowledge input cancellation");
        }
        {
            ExclusiveLock guard(State::routing_lock);
            if (State::active != state_.get()) return;
            state_->enabled.store(false);
            state_->ready.store(false);
            for (std::size_t i = 0; i < State::route_count; ++i) {
                if (!State::WriteSlot(State::routes[i], false)) {
                    State::restart_blocked = true;
                    state_->log(LogLevel::error, "a swap-chain hook was replaced or could not be restored; keep the payload mapped");
                }
            }
            const HWND window = state_->window.load();
            if (window && !state_->destroyed.load() && IsWindow(window)) {
                if (GetWindowLongPtrW(window, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&State::WindowProc)) {
                    SetLastError(ERROR_SUCCESS);
                    if (!SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(state_->previous_proc)) && GetLastError()) {
                        State::restart_blocked = true;
                        state_->log(LogLevel::error, "the window procedure could not be restored; keep the payload mapped");
                    }
                } else {
                    State::restart_blocked = true;
                    state_->log(LogLevel::error, "the window procedure was replaced; keep the payload mapped");
                }
            }
            // SleepConditionVariableSRW releases routing_lock while waiting.
            // No render or window callback waits for lifecycle work.
            while (state_->in_flight) SleepConditionVariableSRW(&State::drained, &State::routing_lock, INFINITE, 0);
            State::active = nullptr;
        }
        ExclusiveLock render(state_->render_lock);
        state_->ReleaseRenderer();
        state_->window.store(nullptr);
        state_->previous_proc = nullptr;
        state_->game_callback = state_->draw_callback = nullptr;
        state_->callback_context = nullptr;
        state_->game_posted.store(false);
        state_->input_count = 0;
        state_->input_reset = false;
        state_->captured_buttons = 0;
        state_->owner_menu = state_->owns_capture = false;
        state_->game_keys.fill(false); state_->menu_keys.fill(false);
        state_->game_buttons = state_->menu_buttons = 0;
        state_->raw_mouse_active = state_->virtual_mouse_valid = false;
        state_->menu_focused.store(false);
        state_->font.clear();
    } catch (...) { state_->log(LogLevel::error, "render shutdown failed; keep the payload mapped"); }
}

void RenderBridge::WakeGameThread() noexcept {
    // The existing 20 ms Worker wake also samples while the owner is busy in
    // Game callbacks. No window/input ownership operation runs on this thread.
    state_->PollMenu();
    state_->Wake();
}
bool RenderBridge::WindowReady() const noexcept { return state_->enabled.load(std::memory_order_acquire) && state_->ready.load(std::memory_order_acquire); }
void RenderBridge::SetMenuVisible(bool visible) noexcept { state_->SetMenu(visible); }
bool RenderBridge::MenuVisible() const noexcept { return state_->menu.load(); }
bool RenderBridge::MenuOwnsInput() const noexcept { return state_->OwnsInput(); }
void RenderBridge::SetMenuBinding(const hotkeys::Binding& binding) noexcept {
    if (hotkeys::Valid(binding)) {
        ExclusiveLock guard(state_->shortcut_lock);
        state_->menu_binding.store((binding.vk & 0xffU) | (binding.modifiers << 8), std::memory_order_release);
    }
    state_->Wake();
}
void RenderBridge::SetLogSink(LogSink sink) noexcept { state_->log = sink; }

}
