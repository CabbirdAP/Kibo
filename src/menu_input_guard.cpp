#include "kibo/menu_input_guard.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/native_hooks.hpp"
#include <array>
#include <atomic>
#include <stdexcept>
#include <string_view>

namespace kibo::menu_input {
namespace {
using Obj = ManagedObject;
struct Vec2 { float x{}, y{}; };
static_assert(sizeof(Vec2) == 8);
enum Id : std::size_t { Key, LongKey, Axis, Single,
    UiKey, UiAxis, UiSingle, Camera, CameraDirect, PhotoCamera,
    PollKey, PollDown, PollUp, Stick, HookCount };
struct Slot { MethodHook hook; const void* method{}; void* original{}; };
struct State {
    const Il2cpp* api{};
    std::array<Slot, HookCount> slots;
    NativeHook lock_hook, visible_hook, get_lock_hook, get_visible_hook;
    void (*set_lock)(int){};
    void (*set_visible)(bool){};
    int (*get_lock)(){};
    bool (*get_visible)(){};
    void (*reset_axes)(){};
    std::atomic_bool applied{}, lock_saved{}, visible_saved{};
    std::atomic_int desired_lock{};
    std::atomic_bool desired_visible{};
    std::atomic_uint callbacks{};
    int unlocked_mode{};
    bool bindings{}, installed{}, stopping{};
};
// Stable native storage outlives disabled callbacks, including a retrying Stop.
State state;
std::atomic_bool requested{};

struct Callback {
    Callback() { state.callbacks.fetch_add(1, std::memory_order_acq_rel); }
    ~Callback() { state.callbacks.fetch_sub(1, std::memory_order_acq_rel); }
};
bool Gate() noexcept { return requested.load(std::memory_order_acquire) || state.applied.load(std::memory_order_acquire); }
template<class T> T Original(Id id) { return reinterpret_cast<T>(state.slots[id].original); }
bool Match(Id id, const void* method) { return state.slots[id].hook.MatchesMethod(method); }

void LockDetour(int value) {
    Callback active;
    if (Gate()) { state.desired_lock.store(value); state.lock_saved.store(true); state.set_lock(state.unlocked_mode); }
    else state.set_lock(value);
}
void VisibleDetour(bool value) {
    Callback active;
    // ImGui draws the sole menu cursor, including its raw-input virtual pointer.
    if (Gate()) { state.desired_visible.store(value); state.visible_saved.store(true); state.set_visible(false); }
    else state.set_visible(value);
}
int GetLockDetour() {
    Callback active;
    if (Gate() && state.lock_saved.load()) return state.desired_lock.load();
    return state.get_lock();
}
bool GetVisibleDetour() {
    Callback active;
    if (Gate() && state.visible_saved.load()) return state.desired_visible.load();
    return state.get_visible();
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
template<Id id> float CameraDetour(Obj* self, int axis, const void* method) {
    Callback active;
    return Match(id, method) && Gate() ? 0.0f : Original<float(*)(Obj*, int, const void*)>(id)(self, axis, method);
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

void Resolve(const Il2cpp& api) {
    auto* manager = api.FindClassInImage("Assembly-CSharp", "Lens.Framework.Managers", "InputManager");
    auto* camera = api.FindClassInImage("Assembly-CSharp", "Lens.Framework.Managers", "VirtualCameraInputProvider");
    auto* photo = api.FindClassInImage("Assembly-CSharp", "Lens.Framework.Managers", "PhotographVirtualCameraInputProvider");
    auto* vector = api.FindClass("UnityEngine", "Vector2");
    auto* cursor_mode = api.FindClass("UnityEngine", "CursorLockMode");
    Require(manager && camera && photo && vector && cursor_mode, "Menu input metadata is not registered yet");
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
    // Passive input gating only: mutating InputManager.SetForceDisable or
    // PlayerInput.DeactivateInput while modal game UIs (e.g. Kibo capture
    // result screens) are open can permanently break Unity's UI/InputSystem
    // action maps after the menu closes.
    bind(Key, manager, "OnKeyEvent", {"@enum32", "System.Boolean", "System.Boolean"}, "System.Void", false);
    bind(LongKey, manager, "OnLongKeyEvent", {"@enum32", "System.Boolean", "System.Boolean"}, "System.Void", false);
    bind(Axis, manager, "OnAxisEvent", {"@enum32", "UnityEngine.Vector2"}, "System.Void", false);
    bind(Single, manager, "OnSingleAxisEvent", {"@enum32", "System.Single"}, "System.Void", false);
    bind(UiKey, manager, "OnUITriggerKey", {"@enum32", "System.Boolean"}, "System.Void", true);
    bind(UiAxis, manager, "OnUITriggerAxis", {"@enum32", "UnityEngine.Vector2"}, "System.Void", true);
    bind(UiSingle, manager, "OnUITriggerSingleAxis", {"@enum32", "System.Single"}, "System.Void", true);
    bind(Camera, camera, "GetAxisValue", {"System.Int32"}, "System.Single", false);
    bind(CameraDirect, camera, "MyGetAxisValue", {"System.Int32"}, "System.Single", false);
    bind(PhotoCamera, photo, "GetAxisValue", {"System.Int32"}, "System.Single", false);
    bind(PollKey, manager, "GetKey", {"System.String"}, "System.Boolean", true);
    bind(PollDown, manager, "GetKeyDown", {"System.String"}, "System.Boolean", true);
    bind(PollUp, manager, "GetKeyUp", {"System.String"}, "System.Boolean", true);
    bind(Stick, manager, "GetRStickValue", {}, "UnityEngine.Vector2", true);
    Require(api.resolve_icall != nullptr, "Menu input icall resolver is unavailable");
    state.get_lock = reinterpret_cast<int(*)()>(api.resolve_icall("UnityEngine.Cursor::get_lockState()"));
    state.get_visible = reinterpret_cast<bool(*)()>(api.resolve_icall("UnityEngine.Cursor::get_visible()"));
    state.reset_axes = reinterpret_cast<void(*)()>(api.resolve_icall("UnityEngine.Input::ResetInputAxes()"));
    Require(state.get_lock && state.get_visible && state.reset_axes, "Menu Cursor/Input icalls are not ready");
    state.bindings = true;
}
void Install() {
    std::string error;
    const std::array<void*, HookCount> detours{
        reinterpret_cast<void*>(KeyDetour<Key>), reinterpret_cast<void*>(KeyDetour<LongKey>),
        reinterpret_cast<void*>(AxisDetour), reinterpret_cast<void*>(SingleDetour),
        reinterpret_cast<void*>(UiKeyDetour), reinterpret_cast<void*>(UiAxisDetour),
        reinterpret_cast<void*>(UiSingleDetour), reinterpret_cast<void*>(CameraDetour<Camera>),
        reinterpret_cast<void*>(CameraDetour<CameraDirect>), reinterpret_cast<void*>(CameraDetour<PhotoCamera>),
        reinterpret_cast<void*>(PollDetour<PollKey>), reinterpret_cast<void*>(PollDetour<PollDown>),
        reinterpret_cast<void*>(PollDetour<PollUp>), reinterpret_cast<void*>(StickDetour)};
    for (std::size_t i = 0; i < HookCount; ++i) {
        auto& slot = state.slots[i];
        if (!slot.hook.Installed()) Require(slot.hook.Install(*state.api, slot.method, detours[i], &slot.original, error), error);
        Require(slot.hook.Healthy(), slot.hook.CoverageError());
    }
    auto native = [&](NativeHook& hook, const char* name, void* detour, auto& original) {
        if (hook.Installed()) return;
        auto* target = state.api->resolve_icall(name);
        Require(target != nullptr, std::string("Menu Cursor icall unavailable: ") + name);
        // MinHook publishes this trampoline before enabling the entry patch.
        // A concurrent Cursor caller must never observe a null original.
        Require(hook.Install(target, detour, reinterpret_cast<void**>(&original), error), error);
    };
    native(state.lock_hook, "UnityEngine.Cursor::set_lockState(UnityEngine.CursorLockMode)", reinterpret_cast<void*>(LockDetour), state.set_lock);
    native(state.visible_hook, "UnityEngine.Cursor::set_visible(System.Boolean)", reinterpret_cast<void*>(VisibleDetour), state.set_visible);
    native(state.get_lock_hook, "UnityEngine.Cursor::get_lockState()", reinterpret_cast<void*>(GetLockDetour), state.get_lock);
    native(state.get_visible_hook, "UnityEngine.Cursor::get_visible()", reinterpret_cast<void*>(GetVisibleDetour), state.get_visible);
    state.installed = true;
}
void Restore() {
    const bool was_applied = state.applied.exchange(false, std::memory_order_acq_rel);
    if (state.lock_saved.exchange(false, std::memory_order_acq_rel) && state.set_lock) {
        state.set_lock(state.desired_lock.load(std::memory_order_acquire));
    }
    if (state.visible_saved.exchange(false, std::memory_order_acq_rel) && state.set_visible) {
        state.set_visible(state.desired_visible.load(std::memory_order_acquire));
    }
    if (was_applied && state.reset_axes) {
        state.reset_axes();
    }
}
}

void Request(bool blocked) noexcept { requested.store(blocked, std::memory_order_release); }
bool Blocked() noexcept { return requested.load(std::memory_order_acquire) || state.applied.load(std::memory_order_acquire); }
bool Tick(const Il2cpp& api, bool blocked, std::string& error) {
    error.clear();
    if (!api.IsGameThread()) { error = "Menu input guard requires Game thread"; return false; }
    Request(blocked);
    state.api = &api;
    try {
        if (state.stopping) { error = "Menu input cleanup is pending"; return false; }
        // Closed menus need no managed discovery or state changes.
        if (!blocked) {
            if (state.applied.load() || state.lock_saved.load() || state.visible_saved.load()) Restore();
            return true;
        }
        if (!state.bindings) Resolve(api);
        if (!state.installed) Install();
        for (auto& slot : state.slots) Require(slot.hook.Healthy(), slot.hook.CoverageError());
        if (!state.applied.load()) {
            if (!state.lock_saved.load()) { state.desired_lock.store(state.get_lock()); state.lock_saved.store(true); }
            if (!state.visible_saved.load()) { state.desired_visible.store(state.get_visible()); state.visible_saved.store(true); }
            state.set_lock(state.unlocked_mode);
            state.set_visible(false);
            state.reset_axes();
            state.applied.store(true, std::memory_order_release);
        }
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
    catch (...) { error = "Menu input guard native failure"; return false; }
}
bool Stop(std::string& error) {
    error.clear(); Request(false);
    if (!state.api) return true;
    if (!state.api->IsGameThread()) { error = "Menu input cleanup requires Game thread"; return false; }
    state.stopping = true;
    try {
        Restore();
        bool disabled = true;
        for (auto& slot : state.slots) { std::string why; if (!slot.hook.Disable(why)) { disabled = false; error += why + "; "; } }
        for (auto* hook : {&state.lock_hook, &state.visible_hook, &state.get_lock_hook, &state.get_visible_hook}) { std::string why; if (!hook->Disable(why)) { disabled = false; error += why + "; "; } }
        if (!disabled) return false;
        if (state.callbacks.load(std::memory_order_acquire)) { error = "Menu input callbacks are draining"; return false; }
        for (auto& slot : state.slots) if (!slot.hook.Remove(error)) return false;
        if (!state.lock_hook.Remove(error) || !state.visible_hook.Remove(error) ||
            !state.get_lock_hook.Remove(error) || !state.get_visible_hook.Remove(error)) return false;
        for (auto& slot : state.slots) { slot.method = nullptr; slot.original = nullptr; }
        state.bindings = state.installed = state.stopping = false;
        state.api = nullptr;
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
    catch (...) { error = "Menu input cleanup native failure"; return false; }
}
}
