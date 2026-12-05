#include "kibo/lua_bridge.hpp"
#include <array>
#include <limits>

namespace kibo {
bool LuaBridge::Bind(Il2cpp& api, std::string& error) {
    error.clear();
    if (!api.IsGameThread()) { error = "Lua initialization requires the Game thread"; return false; }
    api_ = nullptr;
    is_started_ = nullptr;
    do_string_ = nullptr;
    // Both captured CN/Global images put this exact class in Assembly-CSharp.
    // Never bind a same-named tool/shadow type while game registration is pending.
    auto* klass = api.FindClassInImage("Assembly-CSharp", "Lens.Framework.Managers", "LuaManager");
    if (!klass) {
        error = "Assembly-CSharp:Lens.Framework.Managers.LuaManager metadata is not ready: " + api.MetadataSummary();
        return false;
    }
    const auto* started = api.FindMethod(klass, "IsLuaStarted", {}, "System.Boolean", true);
    const std::array<std::string_view, 1> parameters{"System.String"};
    const auto* evaluate = api.FindMethod(klass, "DoString", parameters, "System.Object[]", true);
    if (!started || !evaluate) {
        error = "LuaManager method shapes do not match the recovered contract";
        return false;
    }
    api_ = &api;
    is_started_ = started;
    do_string_ = evaluate;
    return true;
}

bool LuaBridge::Ready(std::string& error) const {
    error.clear();
    if (!api_ || !is_started_) { error = "Lua bridge is not initialized"; return false; }
    if (!api_->IsGameThread()) { error = "Lua readiness requires the Game thread"; return false; }
    ManagedRoot boxed(*api_, api_->Invoke(is_started_, nullptr, nullptr, error));
    if (!error.empty()) return false;
    if (!boxed.Get() || !api_->TypeMatches(api_->class_get_type(api_->object_get_class(boxed.Get())), "System.Boolean")) {
        error = "IsLuaStarted did not return Boolean";
        return false;
    }
    const auto* value = static_cast<const bool*>(api_->object_unbox(boxed.Get()));
    if (!value) { error = "IsLuaStarted Boolean could not be unboxed"; return false; }
    if (!*value) {
        error = "Lua runtime has not started";
        return false;
    }
    return true;
}

bool LuaBridge::Evaluate(std::string_view source, std::string& result, std::string& error) const {
    error.clear();
    result.clear();
    if (!api_ || !do_string_) { error = "Lua bridge is not initialized"; return false; }
    if (!api_->IsGameThread()) { error = "Lua evaluation requires the Game thread"; return false; }
    if (!Ready(error)) return false;
    if (source.size() > (std::numeric_limits<unsigned>::max)()) {
        error = "Lua source exceeds the managed string length limit";
        return false;
    }
    ManagedRoot script(*api_, api_->string_new_len(source.data(), static_cast<unsigned>(source.size())));
    if (!script.Get()) { error = "Managed string allocation failed"; return false; }
    void* arguments[]{script.Get()};
    ManagedRoot response(*api_, api_->Invoke(do_string_, nullptr, arguments, error));
    if (!error.empty()) return false;
    if (!response.Get()) return true;
    if (!api_->TypeMatches(api_->class_get_type(api_->object_get_class(response.Get())), "System.Object[]")) {
        error = "Lua DoString did not return Object[]";
        return false;
    }
    if (api_->ArrayLength(response.Get())) {
        auto* first = api_->ArrayElement(response.Get(), 0, error);
        if (!error.empty()) return false;
        if (first) {
            if (!api_->TypeMatches(api_->class_get_type(api_->object_get_class(first)), "System.String")) {
                error = "Lua result is not a string";
                return false;
            }
            result = api_->String(first);
        }
    }
    return true;
}
}
