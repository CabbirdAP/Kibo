#include "kibo/native_hooks.hpp"
#include "kibo/il2cpp.hpp"
#include <MinHook.h>
#include <algorithm>
#include <cstdint>
#include <sstream>

namespace kibo {
namespace {
bool Status(MH_STATUS status, const char* operation, std::string& error) {
    if (status == MH_OK) return true;
    error = std::string(operation) + ": " + MH_StatusToString(status);
    return false;
}
struct HookRegistry {
    std::mutex mutex;
    std::vector<MethodHook*> hooks;
};
HookRegistry& Registry() {
    // The payload can be manually mapped. No process-exit destructor may touch
    // metadata after the game's managed runtime has already shut down.
    static auto* registry = new HookRegistry;
    return *registry;
}
}
bool NativeHook::Install(void* target, void* detour, void** original, std::string& error) {
    error.clear();
    if (target_) { error = "Native hook is already installed"; return false; }
    if (!target || !detour || !original) { error = "Native hook arguments are missing"; return false; }
    *original = nullptr;
    const auto initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED)
        return Status(initialized, "Initialize native hooks", error);
    if (!Status(MH_CreateHook(target, detour, original), "Create native hook", error)) return false;
    if (!Status(MH_EnableHook(target), "Enable native hook", error)) {
        MH_RemoveHook(target);
        *original = nullptr;
        return false;
    }
    target_ = target;
    enabled_ = true;
    return true;
}
bool NativeHook::Disable(std::string& error) {
    error.clear();
    if (!target_ || !enabled_) return true;
    if (!Status(MH_DisableHook(target_), "Disable native hook", error)) return false;
    enabled_ = false;
    return true;
}
bool NativeHook::Remove(std::string& error) {
    if (!Disable(error)) return false;
    if (!target_) return true;
    if (!Status(MH_RemoveHook(target_), "Remove native hook", error)) return false;
    target_ = nullptr;
    return true;
}

bool MethodHook::Exchange(Slot& slot, void* expected, void* desired, bool installing, std::string& error) {
    if (slot.restore_protection) {
        DWORD ignored{};
        if (!VirtualProtect(slot.address, sizeof(void*), slot.restore_protection, &ignored)) {
            error = "Restore method slot page protection: " + std::to_string(GetLastError());
            return false;
        }
        slot.restore_protection = 0;
    }
    // Refresh already resolved this method's exact declaring identity and
    // aliases. An owned, unchanged slot needs no writable page or atomic write.
    // ReadProcessMemory also fails safely if a page disappears during refresh.
    if (installing && slot.patched) {
        void* current{};
        SIZE_T read{};
        if (ReadProcessMemory(GetCurrentProcess(), slot.address, &current, sizeof(current), &read) &&
            read == sizeof(current) && current == desired) return true;
    }
    MEMORY_BASIC_INFORMATION memory{};
    const auto address = reinterpret_cast<std::uintptr_t>(slot.address);
    if (address % alignof(void*) || !VirtualQuery(slot.address, &memory, sizeof(memory)) ||
        memory.State != MEM_COMMIT || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || memory.RegionSize < sizeof(void*) ||
        address - reinterpret_cast<std::uintptr_t>(memory.BaseAddress) > memory.RegionSize - sizeof(void*)) {
        error = "Method dispatch slot is not accessible and aligned";
        return false;
    }
    const auto protection = memory.Protect & 0xff;
    if (protection != PAGE_READWRITE && protection != PAGE_WRITECOPY &&
        protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY) {
        const bool executable = protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ;
        if (!VirtualProtect(slot.address, sizeof(void*), executable ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE,
                            &slot.restore_protection)) {
            error = "Make method dispatch slot writable: " + std::to_string(GetLastError());
            return false;
        }
    }
    auto* observed = InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(slot.address), desired, expected);
    const bool exchanged = observed == expected;
    const bool already_owned = installing && observed == desired;
    if (exchanged || already_owned) slot.patched = installing;
    // A newer owner may have replaced the slot. Cleanup must not overwrite it.
    if (!installing && observed != expected) slot.patched = false;
    if (slot.restore_protection) {
        DWORD ignored{};
        if (!VirtualProtect(slot.address, sizeof(void*), slot.restore_protection, &ignored)) {
            error = "Restore method slot page protection: " + std::to_string(GetLastError());
            return false;
        }
        slot.restore_protection = 0;
    }
    if (installing && !exchanged && !already_owned) {
        error = "Method dispatch slot changed during hook installation";
        return false;
    }
    return true;
}

bool MethodHook::Install(const Il2cpp& api, const void* method, void* detour, void** original, std::string& error) {
    error.clear();
    if (Installed()) { error = "Method hook is already installed"; return false; }
    if (!method || !detour || !original) { error = "Method hook arguments are missing"; return false; }
    MethodDispatch dispatch;
    if (!api.ResolveMethodDispatch(method, dispatch, error)) return false;
    // Publish the dispatch kind before the first slot can reach a callback.
    interpreted_.store(dispatch.interpreted, std::memory_order_release);
    entry_ = dispatch.entry;
    detour_ = detour;
    if (!dispatch.interpreted) {
        if (!native_.Install(dispatch.entry, detour, original, error)) {
            interpreted_.store(true, std::memory_order_release);
            entry_ = detour_ = nullptr;
            return false;
        }
        method_ = method;
        api_ = &api;
        trampoline_ = *original;
        SIZE_T read{};
        if (ReadProcessMemory(GetCurrentProcess(), entry_, native_patch_.data(), native_patch_.size(), &read))
            native_patch_size_ = read;
        active_ = true;
        SetCoverage(true, {});
        Register();
        return true;
    }
    std::vector<Slot> slots;
    slots.reserve(dispatch.slots.size());
    for (auto* address : dispatch.slots) slots.push_back({address, dispatch.entry});
    slots_ = std::move(slots);
    method_ = method;
    declaring_class_ = dispatch.declaring_class;
    api_ = &api;
    entry_ = dispatch.entry;
    detour_ = detour;
    // Publish passthrough before the first slot can reach a callback. Keep it
    // valid on failure too, until the owner has disabled and drained callbacks.
    *original = dispatch.entry;
    trampoline_ = dispatch.entry;
    for (auto& slot : slots_) {
        if (Exchange(slot, dispatch.entry, detour, true, error)) continue;
        const auto install_error = error;
        std::string rollback_error;
        const bool rolled_back = Disable(rollback_error);
        error = install_error;
        if (!rollback_error.empty()) error += "; rollback: " + rollback_error;
        if (rolled_back) {
            slots_.clear();
            method_ = nullptr;
            declaring_class_ = nullptr;
            api_ = nullptr;
            entry_ = nullptr;
            detour_ = nullptr;
            trampoline_ = nullptr;
            SetCoverage(true, {});
        } else {
            // Installed() deliberately remains true while cleanup resources are
            // retained. Owners must not mistake that state for a healthy hook
            // and skip the failed installation on their next enable attempt.
            SetCoverage(false, error);
            Register();
        }
        return false;
    }
    active_ = true;
    SetCoverage(true, {});
    Register();
    return true;
}

bool MethodHook::RestoreSlots(std::string& error) {
    error.clear();
    bool success = true;
    for (auto it = slots_.rbegin(); it != slots_.rend(); ++it) {
        if (!it->patched && !it->restore_protection) continue;
        std::string slot_error;
        if (!Exchange(*it, detour_, it->original, false, slot_error)) {
            if (!error.empty()) error += "; ";
            error += slot_error;
            success = false;
        }
    }
    return success;
}

bool MethodHook::Disable(std::string& error) {
    // A refresh must never reinstall a hook while its owner drains callbacks.
    active_ = false;
    error.clear();
    if (!native_.Disable(error)) return false;
    return RestoreSlots(error);
}

bool MethodHook::Remove(std::string& error) {
    if (!Disable(error) || !native_.Remove(error)) return false;
    interpreted_.store(true, std::memory_order_release);
    slots_.clear();
    method_ = nullptr;
    declaring_class_ = nullptr;
    api_ = nullptr;
    entry_ = nullptr;
    detour_ = nullptr;
    trampoline_ = nullptr;
    native_patch_size_ = 0;
    refresh_count_ = refresh_failures_ = 0;
    SetCoverage(true, {});
    Unregister();
    return true;
}

MethodHook::~MethodHook() { Unregister(); }

void MethodHook::Register() {
    if (registered_) return;
    auto& registry = Registry();
    std::lock_guard lock(registry.mutex);
    registry.hooks.push_back(this);
    registered_ = true;
}
void MethodHook::Unregister() {
    if (!registered_) return;
    auto& registry = Registry();
    std::lock_guard lock(registry.mutex);
    std::erase(registry.hooks, this);
    registered_ = false;
}
void MethodHook::SetCoverage(bool healthy, const std::string& error) {
    std::lock_guard lock(coverage_mutex_);
    coverage_error_ = error;
    healthy_.store(healthy, std::memory_order_release);
}
std::string MethodHook::CoverageError() const {
    std::lock_guard lock(coverage_mutex_);
    return coverage_error_;
}
bool MethodHook::Refresh(std::string& error) {
    error.clear();
    if (!api_ || !api_->IsGameThread()) {
        error = "Method hook refresh requires its owning Game thread";
        return false;
    }
    if (!active_) return true;
    ++refresh_count_;
    if (slots_.empty()) return true;
    MethodDispatch dispatch;
    bool valid = api_->ResolveHookDispatch(method_, entry_, detour_, dispatch, error);
    if (valid && (!dispatch.interpreted || dispatch.declaring_class != declaring_class_)) {
        error = "Method dispatch declaring identity changed; owner rebind is required";
        valid = false;
    }
    if (valid) {
        // An alias which this hook installed must still belong to this exact
        // method. A foreign pointer or overwritten vtable MethodInfo is not ours.
        for (const auto& slot : slots_) {
            if (std::find(dispatch.slots.begin(), dispatch.slots.end(), slot.address) == dispatch.slots.end()) {
                error = "Method dispatch alias lost exact ownership; owner rebind is required";
                valid = false;
                break;
            }
        }
    }
    if (valid) {
        for (auto* address : dispatch.slots) {
            if (std::none_of(slots_.begin(), slots_.end(), [&](const Slot& slot) { return slot.address == address; }))
                slots_.push_back({address, entry_});
        }
        for (auto& slot : slots_) {
            if (Exchange(slot, entry_, detour_, true, error)) continue;
            valid = false;
            break;
        }
    }
    if (!valid) {
        ++refresh_failures_;
        const auto failure = error;
        std::string restore_error;
        // Leave a newer owner's value untouched, and stop forwarding through an
        // obsolete partially hooked route. Keep state for cleanup/retry.
        RestoreSlots(restore_error);
        error = failure;
        if (!restore_error.empty()) error += "; restore: " + restore_error;
        SetCoverage(false, error);
        return false;
    }
    SetCoverage(true, {});
    return true;
}
bool MethodHook::RefreshAll(const Il2cpp& api, std::string& error) {
    error.clear();
    if (!api.IsGameThread()) { error = "Method hook refresh requires the Game thread"; return false; }
    auto& registry = Registry();
    std::lock_guard lock(registry.mutex);
    bool success = true;
    for (auto* hook : registry.hooks) {
        if (hook->api_ != &api || !hook->active_) continue;
        std::string hook_error;
        if (hook->Refresh(hook_error)) continue;
        success = false;
        if (!error.empty()) error += "; ";
        std::ostringstream identity;
        identity << "Method dispatch " << hook->method_ << ": " << hook_error;
        error += identity.str();
    }
    return success;
}

}
