#include "kibo/menu_input_guard.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/native_hooks.hpp"
#include <array>
#include <atomic>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace kibo::menu_input {
namespace {
using Obj = ManagedObject;
struct Vec2 { float x{}, y{}; };
static_assert(sizeof(Vec2) == 8);
enum Id : std::size_t { Force, ForceProperty, ForceQuery, Key, LongKey, Axis, Single,
    UiKey, UiAxis, UiSingle, Activate, Deactivate, Camera, CameraDirect, PhotoCamera,
    PollKey, PollDown, PollUp, Stick, ForceRead, ActiveRead, HookCount };
struct Slot { MethodHook hook; const void* method{}; void* original{}; };
struct State {
    const Il2cpp* api{};
    std::array<Slot, HookCount> slots;
    NativeHook lock_hook, visible_hook;
    void (*set_lock)(int){};
    void (*set_visible)(bool){};
    int (*get_lock)(){};
    bool (*get_visible)(){};
    void (*reset_axes)(){};
    const void *get_player{}, *get_active{};
    std::unique_ptr<ManagedRoot> player;
    std::atomic<Obj*> player_identity{};
    std::atomic_bool applied{}, lock_saved{}, visible_saved{}, force_saved{}, player_saved{};
    std::atomic_int desired_lock{};
    std::atomic_bool desired_visible{}, desired_force{}, desired_active{};
    std::atomic_uint callbacks{};
    DWORD internal_slot{TLS_OUT_OF_INDEXES}, force_slot{TLS_OUT_OF_INDEXES};
    int unlocked_mode{};
    bool bindings{}, installed{}, stopping{}, player_disabled{};
};
// Stable native storage outlives disabled callbacks, including a retrying Stop.
State state;
std::atomic_bool requested{};
std::atomic<ULONGLONG> last_request{};
std::atomic_bool full_reset{};
std::atomic_bool panic_requested{};
// The existing mapper does not initialize PE static TLS. Dynamic Win32 slots
// preserve per-thread reentry state without introducing a .tls directory.
ULONG_PTR DepthOf(DWORD slot) noexcept {
    if (slot == TLS_OUT_OF_INDEXES) return 0;
    const DWORD error = GetLastError();
    const auto depth = reinterpret_cast<ULONG_PTR>(TlsGetValue(slot));
    SetLastError(error);
    return depth;
}
struct Depth {
    DWORD slot;
    ULONG_PTR previous;
    explicit Depth(DWORD value) : slot(value), previous(DepthOf(value)) {
        if (slot != TLS_OUT_OF_INDEXES && !TlsSetValue(slot, reinterpret_cast<void*>(previous + 1)))
            throw std::runtime_error("Menu input reentry state is unavailable");
    }
    ~Depth() { if (slot != TLS_OUT_OF_INDEXES) TlsSetValue(slot, reinterpret_cast<void*>(previous)); }
};
struct Callback { Callback(){state.callbacks.fetch_add(1, std::memory_order_acq_rel);} ~Callback(){state.callbacks.fetch_sub(1, std::memory_order_acq_rel);} };
struct Internal : Depth { Internal() : Depth(state.internal_slot) {} };
struct ForceDepth : Depth { ForceDepth() : Depth(state.force_slot) {} };
bool CursorGate() noexcept { return requested.load(std::memory_order_acquire) || state.applied.load(std::memory_order_acquire); }
bool Gate() noexcept { return !DepthOf(state.internal_slot) && (requested.load(std::memory_order_acquire) || state.applied.load(std::memory_order_acquire)); }
template<class T> T Original(Id id) { return reinterpret_cast<T>(state.slots[id].original); }
bool Match(Id id, const void* method) { return state.slots[id].hook.MatchesMethod(method); }

void LockDetour(int value) {
    Callback active;
    if (CursorGate()) { state.desired_lock.store(value); state.lock_saved.store(true); state.set_lock(state.unlocked_mode); }
    else state.set_lock(value);
}
void VisibleDetour(bool value) {
    Callback active;
    // ImGui draws the sole menu cursor, including its raw-input virtual pointer.
    if (CursorGate()) { state.desired_visible.store(value); state.visible_saved.store(true); state.set_visible(false); }
    else state.set_visible(value);
}
void ForceDetour(bool value, const void* method) {
    Callback active;
    using Fn = void(*)(bool, const void*);
    if (Match(Force, method) && Gate()) {
        state.desired_force.store(value); state.force_saved.store(true);
        ForceDepth depth; Original<Fn>(Force)(true, method);
    } else Original<Fn>(Force)(value, method);
}
void ForcePropertyDetour(Obj* self, bool value, const void* method) {
    Callback active;
    using Fn = void(*)(Obj*, bool, const void*);
    if (Match(ForceProperty, method) && Gate()) {
        if (!DepthOf(state.force_slot)) { state.desired_force.store(value); state.force_saved.store(true); }
        value = true;
    }
    Original<Fn>(ForceProperty)(self, value, method);
}
bool ForceQueryDetour(const void* method) {
    Callback active;
    // Physical menu gates are temporary ownership, not a game/UI request.
    // Exposing them as game state lets a later game frame echo them back through
    // the setters and permanently replace the state we must restore on close.
    return Match(ForceQuery, method) && Gate() && state.force_saved.load() ?
        state.desired_force.load() : Original<bool(*)(const void*)>(ForceQuery)(method);
}
bool ForceReadDetour(Obj* self, const void* method) {
    Callback active;
    return Match(ForceRead, method) && Gate() && state.force_saved.load() ?
        state.desired_force.load() : Original<bool(*)(Obj*, const void*)>(ForceRead)(self, method);
}
bool ActiveReadDetour(Obj* self, const void* method) {
    Callback active;
    return Match(ActiveRead, method) && Gate() && state.player_saved.load() && self == state.player_identity.load() ?
        state.desired_active.load() : Original<bool(*)(Obj*, const void*)>(ActiveRead)(self, method);
}
template<Id id> void KeyDetour(Obj* self, int key, bool down, bool extra, const void* method) {
    Callback active;
    // Releases and cancellation must reach the game's caches. New presses do not.
    if (Match(id, method) && Gate() && down) return;
    Original<void(*)(Obj*, int, bool, bool, const void*)>(id)(self, key, down, extra, method);
}
void AxisDetour(Obj* self, int axis, Vec2 value, const void* method) {
    Callback active;
    if (Match(Axis, method) && Gate()) value = {};
    Original<void(*)(Obj*, int, Vec2, const void*)>(Axis)(self, axis, value, method);
}
void SingleDetour(Obj* self, int axis, float value, const void* method) {
    Callback active;
    if (Match(Single, method) && Gate()) value = 0;
    Original<void(*)(Obj*, int, float, const void*)>(Single)(self, axis, value, method);
}
void UiKeyDetour(int key, bool down, const void* method) {
    Callback active;
    if (Match(UiKey, method) && Gate() && down) return;
    Original<void(*)(int, bool, const void*)>(UiKey)(key, down, method);
}
void UiAxisDetour(int axis, Vec2 value, const void* method) {
    Callback active;
    if (Match(UiAxis, method) && Gate()) value = {};
    Original<void(*)(int, Vec2, const void*)>(UiAxis)(axis, value, method);
}
void UiSingleDetour(int axis, float value, const void* method) {
    Callback active;
    if (Match(UiSingle, method) && Gate()) value = 0;
    Original<void(*)(int, float, const void*)>(UiSingle)(axis, value, method);
}
template<Id id> void PlayerDetour(Obj* self, const void* method) {
    Callback active;
    if (Match(id, method) && Gate() && self == state.player_identity.load()) {
        state.desired_active.store(id == Activate); state.player_saved.store(true);
        if constexpr (id == Activate) return;
    }
    Original<void(*)(Obj*, const void*)>(id)(self, method);
}
template<Id id> float CameraDetour(Obj* self, int axis, const void* method) {
    Callback active;
    return Match(id, method) && CursorGate() ? 0.0f : Original<float(*)(Obj*, int, const void*)>(id)(self, axis, method);
}
template<Id id> bool PollDetour(Obj* key, const void* method) {
    Callback active;
    return Match(id, method) && Gate() ? false : Original<bool(*)(Obj*, const void*)>(id)(key, method);
}
Vec2 StickDetour(const void* method) {
    Callback active;
    return Match(Stick, method) && Gate() ? Vec2{} : Original<Vec2(*)(const void*)>(Stick)(method);
}
void Require(bool condition, std::string_view what) { if (!condition) throw std::runtime_error(std::string(what)); }
Obj* Invoke(const void* method, Obj* instance = nullptr, void** args = nullptr) {
    std::string error;
    auto* result = state.api->Invoke(method, instance, args, error);
    if (!error.empty()) throw std::runtime_error(error);
    return result;
}
bool Boolean(const void* method, Obj* instance = nullptr) {
    auto* result = Invoke(method, instance);
    Require(result != nullptr, "Menu input Boolean result is null");
    ManagedRoot root(*state.api, result);
    auto* value = state.api->object_unbox(root.Get());
    Require(value != nullptr, "Menu input Boolean result cannot be unboxed");
    return *static_cast<bool*>(value);
}
void ForceValue(bool value) { void* args[]{&value}; Invoke(state.slots[Force].method, nullptr, args); }
void Resolve(const Il2cpp& api) {
    auto* manager = api.FindClassInImage("Assembly-CSharp", "Lens.Framework.Managers", "InputManager");
    auto* camera = api.FindClassInImage("Assembly-CSharp", "Lens.Framework.Managers", "VirtualCameraInputProvider");
    auto* photo = api.FindClassInImage("Assembly-CSharp", "Lens.Framework.Managers", "PhotographVirtualCameraInputProvider");
    auto* player = api.FindClass("UnityEngine.InputSystem", "PlayerInput");
    auto* vector = api.FindClass("UnityEngine", "Vector2");
    auto* cursor_mode = api.FindClass("UnityEngine", "CursorLockMode");
    Require(manager && camera && photo && player && vector && cursor_mode, "Menu input metadata is not registered yet");
    auto* none = api.FindField(cursor_mode, "None", "UnityEngine.CursorLockMode", true);
    Require(none != nullptr, "Menu CursorLockMode.None constant is unavailable");
    api.field_static_get_value(none, &state.unlocked_mode);
    std::uint32_t alignment{};
    Require(api.class_is_valuetype(vector) && api.class_value_size(vector, &alignment) == sizeof(Vec2), "Menu input Vector2 ABI is incompatible");
    auto bind = [&](Id id, void* owner, std::string_view name, std::initializer_list<std::string_view> params,
                    std::string_view result, bool is_static) {
        auto& slot = state.slots[id];
        if (!slot.hook.Installed()) slot.method = api.FindMethod(owner, name, std::span(params.begin(), params.size()), result, is_static);
        Require(slot.method != nullptr, "Menu input method unavailable: " + std::string(name));
    };
    bind(Force, manager, "SetForceDisable", {"System.Boolean"}, "System.Void", true);
    bind(ForceProperty, manager, "set_forceDisable", {"System.Boolean"}, "System.Void", false);
    bind(ForceQuery, manager, "IsForceDisable", {}, "System.Boolean", true);
    bind(Key, manager, "OnKeyEvent", {"@enum32", "System.Boolean", "System.Boolean"}, "System.Void", false);
    bind(LongKey, manager, "OnLongKeyEvent", {"@enum32", "System.Boolean", "System.Boolean"}, "System.Void", false);
    bind(Axis, manager, "OnAxisEvent", {"@enum32", "UnityEngine.Vector2"}, "System.Void", false);
    bind(Single, manager, "OnSingleAxisEvent", {"@enum32", "System.Single"}, "System.Void", false);
    bind(UiKey, manager, "OnUITriggerKey", {"@enum32", "System.Boolean"}, "System.Void", true);
    bind(UiAxis, manager, "OnUITriggerAxis", {"@enum32", "UnityEngine.Vector2"}, "System.Void", true);
    bind(UiSingle, manager, "OnUITriggerSingleAxis", {"@enum32", "System.Single"}, "System.Void", true);
    bind(Activate, player, "ActivateInput", {}, "System.Void", false);
    bind(Deactivate, player, "DeactivateInput", {}, "System.Void", false);
    bind(Camera, camera, "GetAxisValue", {"System.Int32"}, "System.Single", false);
    bind(CameraDirect, camera, "MyGetAxisValue", {"System.Int32"}, "System.Single", false);
    bind(PhotoCamera, photo, "GetAxisValue", {"System.Int32"}, "System.Single", false);
    bind(PollKey, manager, "GetKey", {"System.String"}, "System.Boolean", true);
    bind(PollDown, manager, "GetKeyDown", {"System.String"}, "System.Boolean", true);
    bind(PollUp, manager, "GetKeyUp", {"System.String"}, "System.Boolean", true);
    bind(Stick, manager, "GetRStickValue", {}, "UnityEngine.Vector2", true);
    bind(ForceRead, manager, "get_forceDisable", {}, "System.Boolean", false);
    bind(ActiveRead, player, "get_inputIsActive", {}, "System.Boolean", false);
    state.get_player = api.FindMethod(manager, "get_PlayerInput", {}, "UnityEngine.InputSystem.PlayerInput", true);
    state.get_active = state.slots[ActiveRead].method;
    Require(state.get_player && state.get_active, "Menu PlayerInput state getters are not ready");
    Require(api.resolve_icall != nullptr, "Menu input icall resolver is unavailable");
    state.get_lock = reinterpret_cast<int(*)()>(api.resolve_icall("UnityEngine.Cursor::get_lockState()"));
    state.get_visible = reinterpret_cast<bool(*)()>(api.resolve_icall("UnityEngine.Cursor::get_visible()"));
    state.reset_axes = reinterpret_cast<void(*)()>(api.resolve_icall("UnityEngine.Input::ResetInputAxes()"));
    Require(state.get_lock && state.get_visible && state.reset_axes, "Menu Cursor/Input icalls are not ready");
    state.bindings = true;
}
void Install() {
    std::string error;
    for (auto* slot : {&state.internal_slot, &state.force_slot}) {
        if (*slot == TLS_OUT_OF_INDEXES) *slot = TlsAlloc();
        Require(*slot != TLS_OUT_OF_INDEXES, "Menu input reentry slots are unavailable");
    }
    const std::array<void*, HookCount> detours{reinterpret_cast<void*>(ForceDetour), reinterpret_cast<void*>(ForcePropertyDetour),
        reinterpret_cast<void*>(ForceQueryDetour), reinterpret_cast<void*>(KeyDetour<Key>), reinterpret_cast<void*>(KeyDetour<LongKey>),
        reinterpret_cast<void*>(AxisDetour), reinterpret_cast<void*>(SingleDetour), reinterpret_cast<void*>(UiKeyDetour),
        reinterpret_cast<void*>(UiAxisDetour), reinterpret_cast<void*>(UiSingleDetour), reinterpret_cast<void*>(PlayerDetour<Activate>),
        reinterpret_cast<void*>(PlayerDetour<Deactivate>), reinterpret_cast<void*>(CameraDetour<Camera>),
        reinterpret_cast<void*>(CameraDetour<CameraDirect>), reinterpret_cast<void*>(CameraDetour<PhotoCamera>),
        reinterpret_cast<void*>(PollDetour<PollKey>), reinterpret_cast<void*>(PollDetour<PollDown>),
        reinterpret_cast<void*>(PollDetour<PollUp>), reinterpret_cast<void*>(StickDetour),
        reinterpret_cast<void*>(ForceReadDetour), reinterpret_cast<void*>(ActiveReadDetour)};
    for (std::size_t i = 0; i < HookCount; ++i) {
        auto& slot = state.slots[i];
        if (!slot.hook.Installed()) Require(slot.hook.Install(*state.api, slot.method, detours[i], &slot.original, error), error);
        Require(slot.hook.Healthy(), slot.hook.CoverageError());
    }
    auto native = [&](NativeHook& hook, const char* name, void* detour, auto& original) {
        if (hook.Installed()) return;
        auto* target = state.api->resolve_icall(name);
        Require(target != nullptr, std::string("Menu Cursor setter unavailable: ") + name);
        // MinHook publishes this trampoline before enabling the entry patch.
        // A concurrent Cursor caller must never observe a null original.
        Require(hook.Install(target, detour, reinterpret_cast<void**>(&original), error), error);
    };
    native(state.lock_hook, "UnityEngine.Cursor::set_lockState(UnityEngine.CursorLockMode)", reinterpret_cast<void*>(LockDetour), state.set_lock);
    native(state.visible_hook, "UnityEngine.Cursor::set_visible(System.Boolean)", reinterpret_cast<void*>(VisibleDetour), state.set_visible);
    state.installed = true;
}
void RestorePlayer() {
    if (state.player && state.player_saved.load()) {
        Internal own;
        Invoke(state.slots[Activate].method, state.player->Get());   // 一律重新激活，避免还原成 Deactivated
        state.player_saved.store(false);
    }
    state.player_identity.store(nullptr);
    state.player.reset();
    state.player_disabled = false;
}
void CapturePlayer() {
    auto* current = Invoke(state.get_player);
    if (state.player && state.player->Get() == current && state.player_disabled) return;
    ManagedRoot current_root(*state.api, current);
    if (!state.player || state.player->Get() != current) {
        RestorePlayer();
        if (!current_root.Get()) return; // Loading/scene transition: retry on the next Game frame.
        state.player = std::make_unique<ManagedRoot>(*state.api, current_root.Get());
        state.player_identity.store(state.player->Get());
    }
    if (!state.player_saved.load()) {
        state.desired_active.store(Boolean(state.get_active, state.player->Get()));
        state.player_saved.store(true);
    }
    // Deactivate emits canceled callbacks. Do it before forceDisable and let the
    // game's original releases/zeroes run through this guard's dispatch detours.
    Internal own;
    const bool release_gate = Boolean(state.slots[ForceQuery].method) && !state.desired_force.load();
    if (release_gate) ForceValue(false);
    try { Invoke(state.slots[Deactivate].method, state.player->Get()); }
    catch (...) { if (release_gate) ForceValue(true); throw; }
    if (release_gate) ForceValue(true);
    state.player_disabled = true;
}
void Restore() {
    Internal own;
    // 每一项独立兜底：任何一步失败都不能中断其余还原，更不能不还原
    // “输入禁用/光标锁”这两个会直接把玩家锁死的状态。
    if (state.force_saved.load()) {
        try { ForceValue(false); } catch (...) {}   // 一律放开：还原成“禁用”等于永久锁死输入
        state.force_saved.store(false);
    }
    try { RestorePlayer(); } catch (...) {}
    if (state.lock_saved.load()) {
        try { state.set_lock(state.desired_lock.load()); } catch (...) {}
        state.lock_saved.store(false);
    }
    if (state.visible_saved.load()) {
        try { state.set_visible(state.desired_visible.load()); } catch (...) {}
        state.visible_saved.store(false);
    }
    if (state.applied.load()) { try { state.reset_axes(); } catch (...) {} }
    state.applied.store(false, std::memory_order_release);
}
}

bool ConsumeFullReset() noexcept { return full_reset.exchange(false, std::memory_order_acq_rel); }
void RequestFullReset() noexcept { full_reset.store(true, std::memory_order_release); Panic(); }
void Panic() noexcept { panic_requested.store(true, std::memory_order_release); }
void Request(bool blocked) noexcept {
    requested.store(blocked, std::memory_order_release);
    last_request.store(GetTickCount64(), std::memory_order_release);
}
bool Blocked() noexcept { return requested.load(std::memory_order_acquire) || state.applied.load(std::memory_order_acquire); }
bool Tick(const Il2cpp& api, bool blocked, std::string& error) {
    error.clear();
    if (!api.IsGameThread()) { error = "Menu input guard requires Game thread"; return false; }
    // 渲染线程超过 1.5 秒没再上报 → 视为失效，强制解封（否则渲染卡住会把按键永久吞掉）
    const auto stamp = last_request.load(std::memory_order_acquire);
    if (blocked && stamp && GetTickCount64() - stamp > 1500) blocked = false;
    Request(blocked);
    state.api = &api;
    try {
        if (panic_requested.exchange(false, std::memory_order_acq_rel)) {
            Restore();
            error = "Menu input panic release";
            return true;
        }
        // 关闭菜单必须最先处理：即使上次 Stop() 只做了一半（stopping 残留），
        // 也不能因此跳过还原，否则玩家会被永久锁输入。
        if (!blocked) {
            if (state.applied.load() || state.force_saved.load() || state.lock_saved.load() || state.visible_saved.load() || state.player_saved.load()) {
                try { Restore(); }
                catch (...) {
                    // 兜底：恢复失败也必须放行游戏输入，否则菜单一关就把玩家锁死。
                    state.applied.store(false, std::memory_order_release);
                    state.force_saved.store(false);
                    state.lock_saved.store(false);
                    state.visible_saved.store(false);
                    state.player_saved.store(false);
                    error = "Menu input restore failed; released without restoring cursor state";
                }
            }
            return true;
        }
        if (state.stopping) { error = "Menu input cleanup is pending"; return false; }
        if (!state.bindings) Resolve(api);
        if (!state.installed) Install();
        for (auto& slot : state.slots) Require(slot.hook.Healthy(), slot.hook.CoverageError());
        if (!state.applied.load()) {
            if (!state.lock_saved.load()) { state.desired_lock.store(state.get_lock()); state.lock_saved.store(true); }
            if (!state.visible_saved.load()) { state.desired_visible.store(state.get_visible()); state.visible_saved.store(true); }
            if (!state.force_saved.load()) { Internal own; state.desired_force.store(Boolean(state.slots[ForceQuery].method)); state.force_saved.store(true); }
            CapturePlayer();
            { Internal own; ForceValue(true); }
            state.set_lock(state.unlocked_mode); state.set_visible(false);
            state.reset_axes();
            state.applied.store(true, std::memory_order_release);
        } else CapturePlayer();
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
    catch (...) { error = "Menu input guard native failure"; return false; }
}
bool Stop(std::string& error) {
    error.clear(); Request(false);
    if (!state.api) return true;
    if (!state.api->IsGameThread()) { error = "Menu input cleanup requires Game thread"; return false; }
    state.stopping = true;
    struct StoppingReset { bool& flag; ~StoppingReset() { flag = false; } } stopping_reset{state.stopping};
    try {
        Restore();
        bool disabled = true;
        for (auto& slot : state.slots) { std::string why; if (!slot.hook.Disable(why)) { disabled = false; error += why + "; "; } }
        for (auto* hook : {&state.lock_hook, &state.visible_hook}) { std::string why; if (!hook->Disable(why)) { disabled = false; error += why + "; "; } }
        if (!disabled) return false;
        if (state.callbacks.load(std::memory_order_acquire)) { error = "Menu input callbacks are draining"; return false; }
        for (auto& slot : state.slots) if (!slot.hook.Remove(error)) return false;
        if (!state.lock_hook.Remove(error) || !state.visible_hook.Remove(error)) return false;
        for (auto* slot : {&state.internal_slot, &state.force_slot}) {
            if (*slot != TLS_OUT_OF_INDEXES) {
                Require(TlsFree(*slot) != FALSE, "Menu input reentry slot cleanup failed");
                *slot = TLS_OUT_OF_INDEXES;
            }
        }
        for (auto& slot : state.slots) { slot.method = nullptr; slot.original = nullptr; }
        state.bindings = state.installed = state.stopping = false;
        state.api = nullptr;
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
    catch (...) { error = "Menu input cleanup native failure"; return false; }
}
}
