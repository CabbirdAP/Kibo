#include "kibo/application.hpp"
#include "kibo/features/battle.hpp"
#include "kibo/features/movement.hpp"
#include "kibo/features/story.hpp"
#include "kibo/features/world.hpp"
#include "kibo/features/world_dorm.hpp"
#include "kibo/features/world_wardrobe.hpp"
#include "kibo/features/world_puzzle.hpp"
#include "kibo/features/world_pickup.hpp"
#include "kibo/features/world_map.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/hotkeys.hpp"
#include "kibo/lua_bridge.hpp"
#include "kibo/game_snapshot.hpp"
#include "kibo/native_hooks.hpp"
#include "kibo/render.hpp"
#include "kibo/settings.hpp"
#include "kibo/skin_records.hpp"
#include "kibo/teleport_points.hpp"
#include "kibo/menu.hpp"
#include "kibo/menu_collection.hpp"
#include "kibo/product.hpp"
#include "kibo/menu_input_guard.hpp"
#include "kibo/telemetry.hpp"
#include "embedded_features.hpp"
#include "embedded_lua.hpp"
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace kibo {
namespace {
using Json = nlohmann::json;

SettingValue ValueFromJson(const Json& value) {
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_string()) return value.get<std::string>();
    return value.get<double>();
}
double Number(const SettingValue& value) {
    if (const auto* boolean = std::get_if<bool>(&value)) return *boolean ? 1.0 : 0.0;
    if (const auto* number = std::get_if<double>(&value)) return *number;
    return 0.0;
}
std::string LuaLiteral(const SettingValue& value) {
    if (const auto* boolean = std::get_if<bool>(&value)) return *boolean ? "true" : "false";
    if (const auto* number = std::get_if<double>(&value)) return Json(*number).dump();
    // Lua accepts decimal byte escapes, unlike JSON's Unicode escapes.
    std::string result = "\"";
    for (const unsigned char byte : std::get<std::string>(value)) {
        if (byte == '"' || byte == '\\') { result += '\\'; result += static_cast<char>(byte); }
        else if (byte < 32 || byte == 127) {
            result += '\\';
            result += static_cast<char>('0' + byte / 100);
            result += static_cast<char>('0' + byte / 10 % 10);
            result += static_cast<char>('0' + byte % 10);
        } else result += static_cast<char>(byte);
    }
    return result + '"';
}
std::string Expand(std::string_view command, const SettingValues& values) {
    std::string result;
    std::size_t offset = 0;
    while (offset < command.size()) {
        const auto start = command.find("${", offset);
        if (start == std::string_view::npos) { result.append(command.substr(offset)); break; }
        result.append(command.substr(offset, start - offset));
        const auto end = command.find('}', start + 2);
        if (end == std::string_view::npos) throw std::runtime_error("Unclosed catalog setting reference");
        const auto key = command.substr(start + 2, end - start - 2);
        const auto found = values.find(key);
        if (found == values.end()) throw std::runtime_error("Unknown catalog setting: " + std::string(key));
        result += LuaLiteral(found->second);
        offset = end + 1;
    }
    return result;
}
std::string_view Script(std::string_view name) {
    for (const auto& source : scripts::all) if (source.name == name) return source.text;
    return {};
}
bool FailureResult(std::string_view result) {
    return result.starts_with("ERR|") || result.starts_with("error|") || result.starts_with("err|") || result == "fail";
}
bool ShouldTrackFeature(const Json& feature) {
    if (const auto flag = feature.find("telemetry"); flag != feature.end() && flag->is_boolean()) {
        return flag->get<bool>();
    }
    const auto id = feature.at("id").get<std::string>();
    if (id.starts_with("app.") || feature.value("bindingOnly", false)) return false;
    const auto kind = feature.at("kind").get<std::string>();
    if (kind == "toggle") {
        return feature.contains("default") && feature["default"].is_boolean() && !feature["default"].get<bool>();
    }
    if (kind == "action") {
        static constexpr std::array<std::string_view, 9> ignored_actions{
            "exploration.stop", "tasks.stop", "story.storyStopSkipAll",
            "world.puzzleCancel", "world.puzzleClearAttempts", "world.puzzleList",
            "movement.collectReset", "movement.readPosition", "radar.results",
        };
        return std::find(ignored_actions.begin(), ignored_actions.end(), std::string_view(id)) == ignored_actions.end();
    }
    return false;
}
}

struct Application::Impl {
    struct Module {
        Json spec;
        bool attempted{};
        bool available{};
        bool stopped{};
        bool gate_active{};
        bool focus_active{};
        bool settings_applied{};
        std::string error;
    };
    struct Schedule { Json spec; ULONGLONG next{}; bool failed{}; unsigned consecutive_errors{}; bool sleeping{}; };
    struct FeatureState {
        bool available{};
        std::string reason, output;
        std::vector<std::string> retries;
    };

    explicit Impl(const std::filesystem::path& root) : runtime_root(root), settings_path(root / L"kibo-settings.json"), teleport_points(root) {
        const auto document = Json::parse(catalog::json);
        auto specifications = Json::array({
            Json{{"id", "app.master"}, {"group", "General"}, {"label", "Master switch"}, {"kind", "toggle"},
                 {"default", true}, {"backend", "app"}, {"key", "master"}, {"gate", "none"}},
            Json{{"id", "app.storyFocus"}, {"group", "General"}, {"label", "Story focus"}, {"kind", "toggle"},
                 {"default", false}, {"backend", "app"}, {"key", "storyFocus"}, {"gate", "none"}},
            Json{{"id", "app.uiScale"}, {"group", "General"}, {"label", "UI scale"}, {"kind", "number"},
                 {"default", 1.0}, {"min", 0.8}, {"max", 1.5}, {"backend", "app"}, {"key", "uiScale"}, {"gate", "none"}},
            Json{{"id", "app.menu"}, {"group", "General"}, {"label", "Menu key"}, {"kind", "action"},
                 {"backend", "app"}, {"key", "menu"}, {"gate", "none"}, {"bindingOnly", true}}
        });
        for (const auto& feature : document.at("features")) specifications.push_back(feature);
        for (const auto& feature : specifications) {
            features.push_back(feature);
            const auto id = feature.at("id").get<std::string>();
            if (feature.at("kind") != "action") desired.emplace(id, ValueFromJson(feature.at("default")));
            states.emplace(id, FeatureState{});
            if (feature.contains("stopAction")) action_gate_states.emplace(id, false);
            if (feature.at("kind") == "toggle" || feature.at("kind") == "action") {
                const auto prefix = "hotkey." + id;
                const auto key = feature.value("key", "");
                desired.emplace(prefix + ".vk", key == "mapTeleport" ? 84.0 : (key == "menu" ? 45.0 : 0.0));
                desired.emplace(prefix + ".mod", 0.0);
                desired.emplace(prefix + ".hold", false);
                hotkey_states.emplace(id, hotkeys::State{});
            }
            const auto group = feature.at("group").get<std::string>();
            if (std::find(groups.begin(), groups.end(), group) == groups.end()) groups.push_back(group);
        }
        desired.emplace("world.selections", std::string("{}"));
        desired.emplace("ui.width", 650.0);
        desired.emplace("ui.height", 620.0);
        desired.emplace("ui.extensions", false);
        desired.emplace("ui.collectionOnlyRare", false);
        for (const auto& module : document.value("modules", Json::array())) modules.push_back({module});
        for (const auto& schedule : document.value("schedules", Json::array())) schedules.push_back({schedule});
    }

    std::filesystem::path runtime_root;
    std::filesystem::path settings_path;
    std::string loaded_skin_records;
    bool skin_records_found{}, skin_records_imported{}, skin_records_writable{true};
    std::string skin_records_snapshot;
    std::uint64_t skin_records_revision{}, saved_skin_records_revision{};
    std::string skin_capture_error, skin_import_error, skin_write_error;
    ULONGLONG next_skin_records_save{};
    TeleportPoints teleport_points;
    std::vector<Json> point_file_requests;
    bool point_files_loaded{};
    Il2cpp api;
    LuaBridge lua;
    RenderBridge* renderer{};
    TelemetryClient* telemetry{};
    std::vector<Json> features;
    std::vector<std::string> groups;
    std::vector<Module> modules;
    std::vector<Schedule> schedules;
    std::mutex mutex;
    SettingValues desired;
    SettingValues applied_values;
    std::map<std::string, FeatureState, std::less<>> states;
    std::map<std::string, hotkeys::State, std::less<>> hotkey_states;
    std::map<std::string, bool, std::less<>> action_gate_states;
    std::vector<std::string> actions;
    std::vector<std::string> retry_requests;
    std::uint64_t revision{1};
    std::uint64_t intent_revision{1};
    std::uint64_t saved_revision{1};
    std::uint64_t applied_revision{};
    bool apply_pending{};
    std::string last_error;
    LogSink log;
    void (*stop_handler)(void*){};
    void* stop_context{};
    std::atomic_bool bound{};
    std::atomic_bool ready{};
    std::atomic_bool started{};
    std::atomic_bool stop_requested{};
    std::atomic_bool stopped{};
    std::atomic_bool text_input_active{};
    bool native_initialized{};
    bool game_thread_bound{};
    std::atomic_bool gameplay_active{};
    bool gameplay_observed{};
    std::array<bool, 5> native_backend_ready{};
    std::array<std::string, 5> native_binding_errors;
    bool selections_loaded{};
    bool stop_selections_captured{};
    std::string metadata_error, lua_binding_error, lua_readiness_error, hook_coverage_error, menu_input_error;
    bool battle_stopped{};
    bool movement_stopped{};
    bool world_stopped{};
    bool story_stopped{};
    bool pickup_stopped{};
    bool lua_bound{};
    bool lua_initialized{};
    bool lua_modules_initialized{};
    bool aura_wanted{}, aura_counts_known{};
    std::uint64_t aura_kills{};
    int aura_protected{};
    ULONGLONG next_native_attempt{};
    ULONGLONG next_metadata_attempt{}, next_gameplay_probe{};
    ULONGLONG next_lua_attempt{};
    ULONGLONG next_stop_attempt{};
    ULONGLONG next_selection_capture{};
    ULONGLONG next_settings_save{};
    ULONGLONG next_capability_refresh{};
    ULONGLONG next_apply_attempt{};
    ImGuiStyle base_style;
    float applied_ui_scale{};
    int ui_page{};
    std::atomic_int ui_data_page{};
    std::atomic_bool ui_minimap_guide{false};
    int ui_teleport_page{};
    int ui_overview_scene{};
    menu::CollectionDetailSelection ui_collection_detail;
    menu::MinimapRect ui_minimap{};
    menu::MinimapTarget ui_minimap_target{};
    bool minimap_lua_installed{};
    ULONGLONG next_minimap_poll{};
    ULONGLONG next_minimap_snapshot{};
    ULONGLONG next_minimap_target_pick{};
    ULONGLONG next_ui_capture{};
    int last_ui_capture_page = -1;
    bool was_menu_open{};
    ImVec2 ui_last_window_size{};
    std::array<double, 3> ui_position{};
    bool ui_position_valid{};
    std::string ui_configuration_status;
    Json ui_snapshot = Json::object();
    std::vector<Json> ui_commands;
    std::array<char, 64> ui_teleport_name{};
    std::array<char, 32> ui_uid_draft{};
    bool ui_uid_loaded{};
    bool focus_scope_active{};

    void Error(std::string error) {
        {
            std::lock_guard lock(mutex);
            if (last_error == error) return;
            last_error = error;
        }
        log(LogLevel::warning, error);
    }
    void InitializationError(std::string& previous, std::string error) {
        if (previous == error) return;
        previous = error;
        Error(std::move(error));
    }
    void ClearInitializationError(std::string& previous) {
        std::lock_guard lock(mutex);
        if (last_error == previous) last_error.clear();
        previous.clear();
    }
    Module* FindModule(std::string_view name) {
        for (auto& module : modules) if (module.spec.value("name", "") == name) return &module;
        return nullptr;
    }
    bool Evaluate(std::string_view source, std::string& result, std::string& error) {
        error.clear();
        result.clear();
        if (source.empty()) { error = "Embedded Lua source is missing"; return false; }
        if (!lua.Evaluate(source, result, error)) return false;
        if (FailureResult(result)) { error = result; return false; }
        return true;
    }
    void RefreshAvailability() {
        std::vector<std::pair<std::string, FeatureState>> observed;
        observed.reserve(features.size());
        for (const auto& feature : features) {
            FeatureState state;
            state.available = feature.value("available", true);
            state.reason = feature.value("reason", "");
            if (state.available) {
                const auto backend = feature.at("backend").get<std::string>();
                const auto key = feature.at("key").get<std::string>();
                if (backend != "app" && !gameplay_active.load(std::memory_order_acquire)) {
                    state.available = false; state.reason = "等待进入游戏世界";
                }
                else if (backend == "app") { state.available = true; state.reason.clear(); }
                else if (backend == "pickup") { state.available = pickup::Available(key); state.reason = pickup::Reason(key); }
                else if (backend == "story") { state.available = story::Available(key); state.reason = story::Reason(key); }
                else if (backend == "battle") { state.available = battle::Available(key); state.reason = battle::Reason(key); }
                else if (backend == "movement") { state.available = movement::Available(key); state.reason = movement::Reason(key); }
                else if (backend == "world") { state.available = world::Available(key); state.reason = world::Reason(key); }
                else if (backend == "lua") {
                    const auto* module = FindModule(feature.value("module", ""));
                    if (module && module->spec.value("initialize", true)) {
                        state.available = module->available;
                        state.reason = module->error;
                    } else {
                        state.available = lua_initialized;
                        state.reason = lua_initialized ? "" : "Lua runtime is not initialized";
                    }
                } else { state.available = false; state.reason = "Unknown feature backend"; }
                if (state.available && feature.contains("requiresBackend")) {
                    const auto dependency = feature.at("requiresBackend").get<std::string>();
                    const auto required = feature.at("requiresKey").get<std::string>();
                    if (dependency == "movement") {
                        state.available = movement::Available(required);
                        if (!state.available) state.reason = movement::Reason(required);
                    } else if (dependency == "map") {
                        state.available = world_map::Available(required);
                        if (!state.available) state.reason = world_map::Reason(required);
                    } else { state.available = false; state.reason = "Unknown capability dependency"; }
                }
            }
            observed.emplace_back(feature.at("id").get<std::string>(), std::move(state));
        }
        std::lock_guard lock(mutex);
        for (auto& [id, current] : observed) {
            auto& published = states.at(id);
            if (published.available != current.available) {
                if (current.available) applied_values.erase(id);
                applied_revision = 0;
            }
            published.available = current.available;
            published.reason = std::move(current.reason);
        }
    }
    void InitializeRuntime(ULONGLONG now) {
        if (native_initialized || now < next_metadata_attempt) return;
        next_metadata_attempt = now + 1000;
        std::string error;
        if (!native_initialized) {
            if(!game_thread_bound){
                if(!api.BindGameThread(error)){InitializationError(metadata_error,error);return;}
                game_thread_bound=true;
                api.AdvanceMetadata();
            }
            if (!api.MetadataReady(error)) {
                InitializationError(metadata_error, error);
                return;
            }
            native_initialized = true;
            ClearInitializationError(metadata_error);
        }
    }
    bool GameplayActive(ULONGLONG now) {
        if (now < next_gameplay_probe) return gameplay_active.load(std::memory_order_acquire);
        next_gameplay_probe = now + 250;
        std::string error;
        const bool active = api.GameplayReady(error);
        const bool changed = gameplay_active.exchange(active, std::memory_order_acq_rel) != active;
        if (changed && active) {
            next_native_attempt = next_lua_attempt = 0;
            next_capability_refresh = next_selection_capture = 0;
            applied_revision = 0;
        }
        if (changed || !gameplay_observed) {
            gameplay_observed = true;
            RefreshAvailability();
        }
        return active;
    }
    void InitializeGame(ULONGLONG now) {
        if (now < next_native_attempt) return;
        next_native_attempt = now + 1000;
        std::string error;
        const auto initialize = [&](std::size_t index, const char* name, auto callback) {
            const bool was_ready = native_backend_ready[index];
            // Only unresolved optional Battle bindings need another full pass.
            // Installed hot-update routes are refreshed separately below.
            if(was_ready){
                if(index!=0)return;
                const bool missing=std::any_of(features.begin(),features.end(),[](const Json& feature){
                    return feature.at("backend")=="battle"&&!battle::Available(feature.at("key").get_ref<const std::string&>());
                });
                if(!missing){ClearInitializationError(native_binding_errors[index]);return;}
            }
            try {
                error.clear();
                const bool initialized = callback(error);
                native_backend_ready[index] = was_ready || initialized;
                if (initialized) {
                    ClearInitializationError(native_binding_errors[index]);
                } else InitializationError(native_binding_errors[index], std::string(name) + ": " +
                    (error.empty() ? "Gameplay bindings are not ready" : error));
            } catch (const std::exception& exception) {
                InitializationError(native_binding_errors[index], std::string(name) + ": " + exception.what());
            } catch (...) { InitializationError(native_binding_errors[index], std::string(name) + ": native initialization failed"); }
        };
        initialize(0, "battle", [&](std::string& detail) { return battle::Initialize(api, detail); });
        initialize(1, "movement", [&](std::string& detail) { return movement::Initialize(api, detail); });
        initialize(2, "world", [&](std::string& detail) { return world::Initialize(api, lua, detail); });
        initialize(3, "story", [&](std::string& detail) { return story::Initialize(api, lua, detail); });
        initialize(4, "pickup", [&](std::string& detail) { return pickup::Initialize(api, lua, detail); });
        if (native_backend_ready[2] && !selections_loaded) {
            std::string selections;
            {
                std::lock_guard lock(mutex);
                selections = std::get<std::string>(desired.at("world.selections"));
            }
            selections_loaded = world::LoadSelections(selections, error);
            if (!selections_loaded && !error.empty()) Error(error);
        }
        if (native_backend_ready[2] && selections_loaded && skin_records_found && !skin_records_imported) {
            error.clear();
            skin_records_imported = world::ImportSkinRecords(loaded_skin_records, error);
            if (skin_records_imported) {
                ClearInitializationError(skin_import_error);
            } else InitializationError(skin_import_error, "skins.cfg: " + error);
        }
        ready.store(lua_initialized || std::any_of(native_backend_ready.begin(), native_backend_ready.end(),
            [](bool value) { return value; }), std::memory_order_release);
        RefreshAvailability();
    }
    void InitializeLua(ULONGLONG now) {
        if (now < next_lua_attempt) return;
        next_lua_attempt = now + 1000;
        std::string error;
        if (!lua_bound) {
            lua_bound = lua.Bind(api, error);
            if (!lua_bound) {
                for (auto& module : modules) module.error = error;
                InitializationError(lua_binding_error, error);
                RefreshAvailability();
                return;
            }
            ClearInitializationError(lua_binding_error);
        }
        if (!lua.Ready(error)) {
            if (lua_initialized) {
                lua_initialized = false;
                lua_modules_initialized = false;
                for (auto& module : modules) {
                    if (!module.spec.value("initialize", true)) continue;
                    module.available = false;
                    module.settings_applied = false;
                    module.error = error;
                }
                RefreshAvailability();
            }
            if (!error.empty()) InitializationError(lua_readiness_error, error);
            return;
        }
        ClearInitializationError(lua_readiness_error);
        game_snapshot::BindLuaBridge(api, lua);
        if (lua_modules_initialized) {
            return;
        }
        const bool resuming = !lua_initialized;
        lua_initialized = true;
        if (resuming) for (auto& schedule : schedules) { schedule.failed = false; schedule.next = 0; schedule.sleeping = false; }
        bool all_available = true;
        for (auto& module : modules) {
            if (!module.spec.value("initialize", true) || module.available) continue;
            bool dependencies_available = true;
            for (const auto& dependency : module.spec.value("dependencies", Json::array())) {
                const auto name = dependency.get<std::string>();
                const auto* required = FindModule(name);
                if (!required || !required->available) {
                    dependencies_available = false;
                    module.error = "Required Lua module is unavailable: " + name;
                    break;
                }
            }
            if (!dependencies_available) { all_available = false; continue; }
            std::string result;
            const auto previous_error = module.error;
            module.available = Evaluate(Script(module.spec.at("name").get<std::string>()), result, module.error);
            // These chunks only define APIs; resources are acquired by later apply/tick/action calls.
            module.attempted = module.available;
            if (module.available) {
                module.settings_applied = false;
                {
                    std::lock_guard lock(mutex);
                    if (!previous_error.empty() && last_error == module.spec.at("name").get<std::string>() + ": " + previous_error)
                        last_error.clear();
                }
            } else {
                all_available = false;
                if (previous_error != module.error) Error(module.spec.at("name").get<std::string>() + ": " + module.error);
            }
        }
        lua_modules_initialized = all_available;
        ready.store(true, std::memory_order_release);
        applied_revision = 0;
        RefreshAvailability();
    }
    hotkeys::Binding BindingFor(std::string_view id, const SettingValues& values) const {
        const auto prefix = "hotkey." + std::string(id);
        return {static_cast<std::uint32_t>(Number(values.at(prefix + ".vk"))),
                static_cast<std::uint32_t>(Number(values.at(prefix + ".mod"))),
                std::get<bool>(values.at(prefix + ".hold"))};
    }
    void PollHotkeys() {
        const auto frame = hotkeys::ReadFrame();
        const bool menu_owns_input = renderer && renderer->MenuOwnsInput();
        const bool input_allowed = !menu_owns_input && !text_input_active.load(std::memory_order_acquire) && !hotkeys::Capturing();
        std::lock_guard lock(mutex);
        for (const auto& feature : features) {
            const auto kind = feature.at("kind").get<std::string>();
            if (kind != "toggle" && kind != "action") continue;
            const auto id = feature.at("id").get<std::string>();
            if (id == "app.menu") continue; // The window owner handles this before Game readiness.
            const auto binding = BindingFor(id, desired);
            const bool master_allows_input = id == "app.master" || std::get<bool>(desired.at("app.master"));
            const auto event = hotkeys::Poll(binding, hotkey_states.at(id), frame,
                input_allowed && master_allows_input && states.at(id).available);
            if (!event.active) {
                // Held features are transient input. Opening the menu must also
                // release a feature that was held before input became exclusive.
                if (kind == "toggle" && binding.hold && std::get<bool>(desired.at(id))) {
                    desired.at(id) = false;
                    ++intent_revision;
                }
                continue;
            }
            if (kind == "action") {
                if (event.pressed && GateAllows(feature, desired)) actions.push_back(id);
            } else {
                auto& stored = desired.at(id);
                const bool previous = std::get<bool>(stored);
                const bool selected = binding.hold ? event.down : (event.pressed ? !previous : previous);
                if (selected != previous) {
                    stored = selected;
                    ++intent_revision;
                    if (!binding.hold) ++revision;
                }
            }
        }
    }
    bool NativeAction(std::string_view backend, std::string_view key, std::string& error) {
        if (backend == "pickup") return pickup::Action(key, error);
        if (backend == "story") return story::Action(key, error);
        if (backend == "battle") return battle::Action(key, error);
        if (backend == "movement") return movement::Action(key, error);
        if (backend == "world") return world::Action(key, error);
        error = "Unknown native action backend";
        return false;
    }
    void UpdateNativeActionGates(const SettingValues& selected) {
        for (const auto& feature : features) {
            if (!feature.contains("stopAction")) continue;
            const auto id = feature.at("id").get<std::string>();
            auto& active = action_gate_states.at(id);
            const bool allowed = GateAllows(feature, selected);
            if (active && !allowed) {
                std::string error;
                if (!NativeAction(feature.at("backend").get<std::string>(), feature.at("stopAction").get<std::string>(), error)) {
                    SetOutput(id, error);
                    continue;
                }
            }
            if (!allowed) active = false;
        }
    }
    void UpdateFocusScope(const SettingValues& selected) {
        const bool allowed = std::get<bool>(selected.at("app.master")) && !std::get<bool>(selected.at("app.storyFocus"));
        if (focus_scope_active && !allowed) {
            std::string error;
            if (!world_map::CancelTransfer(error)) { Error(error); return; }
        }
        focus_scope_active = allowed;
    }
    bool GateAllows(const Json& specification, const SettingValues& values) const {
        const auto gate = specification.value("gate", "master");
        if (gate == "none") return true;
        if (!std::get<bool>(values.at("app.master"))) return false;
        return gate != "focus" || !std::get<bool>(values.at("app.storyFocus"));
    }
    SettingValues EffectiveValues(const SettingValues& selected) {
        auto values = selected;
        std::lock_guard lock(mutex);
        for (const auto& feature : features) {
            if (feature.at("kind") == "action") continue;
            const auto id = feature.at("id").get<std::string>();
            const bool dependency_unavailable = feature.contains("requiresBackend") && !states.at(id).available;
            if (!GateAllows(feature, selected) || dependency_unavailable) values.at(id) = ValueFromJson(feature.at("default"));
        }
        return values;
    }
    void UpdateModuleGates(const SettingValues& selected) {
        for (auto& module : modules) {
            if (!module.available) continue;
            const bool allowed = GateAllows(module.spec, selected);
            const bool focus_allowed = std::get<bool>(selected.at("app.master")) && !std::get<bool>(selected.at("app.storyFocus"));
            if (module.gate_active && !allowed) {
                const auto command = module.spec.value("stop", "");
                std::string result, error;
                bool restored = command.empty() || Evaluate(command, result, error);
                std::string scope_error;
                if (!ResultAction(module.spec.value("stopResultAction", ""), result, scope_error)) {
                    restored = false;
                    if (error.empty()) error = scope_error;
                    else error += "; " + scope_error;
                }
                if (!restored) {
                    Error(module.spec.at("name").get<std::string>() + ": " + error);
                    continue;
                }
            }
            else if (allowed && module.focus_active && !focus_allowed) {
                const auto command = module.spec.value("focusStop", "");
                std::string result, error;
                if (!command.empty() && !Evaluate(command, result, error)) {
                    Error(module.spec.at("name").get<std::string>() + ": " + error);
                    continue;
                }
            }
            if (module.gate_active != allowed) module.settings_applied = false;
            module.gate_active = allowed;
            module.focus_active = focus_allowed;
        }
    }
    bool FeatureAvailable(const Json& feature) {
        std::lock_guard lock(mutex);
        return states.at(feature.at("id").get<std::string>()).available;
    }
    void SetOutput(std::string_view identity, std::string output) {
        std::lock_guard lock(mutex);
        auto found = states.find(identity);
        if (found != states.end()) found->second.output = std::move(output);
    }
    void ResetSchedule(Schedule& schedule) {
        schedule.failed = false;
        schedule.sleeping = false;
        schedule.next = 0;
        schedule.consecutive_errors = 0;
        const auto status = schedule.spec.value("statusFeature", "");
        if (status.empty()) return;
        std::lock_guard lock(mutex);
        auto& display = states.at(status);
        const auto id = schedule.spec.at("id").get<std::string>();
        std::erase(display.retries, id);
        display.output.clear();
    }
    void ResetModuleSchedules(std::string_view module) {
        for (auto& schedule : schedules)
            if (schedule.spec.at("module").get<std::string>() == module && schedule.failed) ResetSchedule(schedule);
    }
    void WakeModuleSchedules(std::string_view module) {
        for (auto& schedule : schedules)
            if (schedule.spec.at("module").get_ref<const std::string&>() == module && schedule.spec.value("sleepWhenIdle", false)) {
                schedule.sleeping = false;
                schedule.next = 0;
            }
    }
    void Apply(const SettingValues& values) {
        apply_pending = false;
        for (const auto& feature : features) {
            if (feature.at("kind") == "action") continue;
            const auto id = feature.at("id").get<std::string>();
            const auto& value = values.at(id);
            const auto previous = applied_values.find(id);
            if (previous != applied_values.end() && previous->second == value) continue;
            const auto backend = feature.at("backend").get<std::string>();
            if (backend == "lua") {
                const auto name = feature.value("module", "");
                ResetModuleSchedules(name);
                if (auto* module = FindModule(name)) module->settings_applied = false;
                applied_values[id] = value;
                if (telemetry && feature.at("kind") == "toggle" && ShouldTrackFeature(feature)) {
                    if (const auto* enabled = std::get_if<bool>(&value); enabled && *enabled)
                        telemetry->ObserveFeature(id);
                }
                continue;
            }
            if (!FeatureAvailable(feature)) continue;
            const auto key = feature.at("key").get<std::string>();
            std::string error;
            bool applied = true;
            if (backend == "pickup") applied = pickup::Set(key, Number(value), error);
            else if (backend == "story") applied = story::Set(key, Number(value), error);
            else if (backend == "battle") applied = battle::Set(key, Number(value), error);
            else if (backend == "movement") {
                if (const auto* text = std::get_if<std::string>(&value)) applied = movement::SetText(key, *text, error);
                else applied = movement::Set(key, Number(value), error);
            } else if (backend == "world") applied = world::Set(key, Number(value), error);
            if (!applied) { apply_pending = true; SetOutput(id, error); }
            else {
                applied_values[id] = value;
                SetOutput(id, {});
                if (telemetry && feature.at("kind") == "toggle" && ShouldTrackFeature(feature)) {
                    if (const auto* enabled = std::get_if<bool>(&value); enabled && *enabled)
                        telemetry->ObserveFeature(id);
                }
            }
        }
        if (!lua_initialized) return;
        for (auto& module : modules) {
            if (!module.available || module.settings_applied || !GateAllows(module.spec, values)) continue;
            const auto command = module.spec.value("apply", "");
            std::string result, error;
            if (!command.empty() && !Evaluate(Expand(command, values), result, error)) {
                apply_pending = true;
                module.error = error;
                Error(module.spec.value("name", "Lua") + ": " + error);
            } else {
                if (!module.error.empty()) {
                    auto resolved = module.spec.value("name", "Lua") + ": " + module.error;
                    ClearInitializationError(resolved);
                }
                module.settings_applied = true;
                module.error.clear();
            }
        }
    }
    void Action(std::string_view identity, const SettingValues& values) {
        const auto found = std::find_if(features.begin(), features.end(), [&](const auto& item) { return item.at("id") == std::string(identity); });
        if (found == features.end()) return;
        if (!FeatureAvailable(*found) || !GateAllows(*found, values)) {
            return;
        }
        const auto& feature = *found;
        const auto backend = feature.at("backend").get<std::string>();
        const auto key = feature.at("key").get<std::string>();
        std::string error, result;
        bool success = false;
        if (backend == "movement" && key == "readPosition") {
            double x{}, y{}, z{};
            success = movement::GetPosition(x, y, z, error);
            if (success) {
                std::lock_guard lock(mutex);
                desired.at("movement.teleportX") = x;
                desired.at("movement.teleportY") = y;
                desired.at("movement.teleportZ") = z;
                ++revision;
                ++intent_revision;
            }
        } else if (backend != "lua") success = NativeAction(backend, key, error);
        else {
            ResetModuleSchedules(feature.value("module", ""));
            WakeModuleSchedules(feature.value("module", ""));
            const auto source = feature.value("executeSource", false)
                ? std::string(Script(feature.at("module").get<std::string>()))
                : Expand(feature.at("command").get<std::string>(), values);
            success = Evaluate(source, result, error);
        }
        if (success && backend != "lua") {
            result = error;
            if (feature.contains("stopAction")) action_gate_states.at(std::string(identity)) = true;
            for (const auto& candidate : features)
                if (candidate.contains("stopAction") && candidate.at("backend") == backend && candidate.at("stopAction") == key)
                    action_gate_states.at(candidate.at("id").get<std::string>()) = false;
        }
        const auto result_action = feature.value("resultAction", "");
        if (success || result_action.starts_with("exploration")) {
            std::string action_error;
            if (!ResultAction(result_action, result, action_error)) {
                success = false;
                if (error.empty()) error = action_error;
                else if (!action_error.empty()) error += "; " + action_error;
            }
        }
        if (success && telemetry && ShouldTrackFeature(feature)) {
            telemetry->ObserveFeature(identity);
        }
        SetOutput(identity, success ? result : error);
    }
    bool ResultAction(std::string_view action, std::string_view result, std::string& error) {
        if (action.empty()) return true;
        if (action == "explorationStart") {
            if (!result.starts_with("ok|")) return world_map::SetNoRepatriation(false, error);
            WakeModuleSchedules("exploration");
            if (world_map::SetNoRepatriation(true, error)) return true;
            std::string ignored, stop_error;
            if (!Evaluate("return __kibo_exp.stop()", ignored, stop_error) && !stop_error.empty()) error += "; " + stop_error;
            return false;
        }
        if (action == "explorationStop" || (action == "explorationTick" && !result.starts_with("run|")))
            return world_map::SetNoRepatriation(false, error);
        if (action == "explorationTick") return true;
        if (action == "taskTeleport") {
            if (!result.starts_with("OK|")) { error = result == "NONE" ? "No tracked task position" : std::string(result); return false; }
            std::array<double, 3> coordinates{};
            auto remaining = result.substr(3);
            for (std::size_t index = 0; index < coordinates.size(); ++index) {
                const auto delimiter = remaining.find('|');
                const auto part = remaining.substr(0, delimiter);
                const auto parsed = std::from_chars(part.data(), part.data() + part.size(), coordinates[index]);
                if (parsed.ec != std::errc{} || parsed.ptr != part.data() + part.size() || !std::isfinite(coordinates[index])) {
                    error = "Task position is invalid"; return false;
                }
                if (index + 1 < coordinates.size()) {
                    if (delimiter == std::string_view::npos) { error = "Task position is incomplete"; return false; }
                    remaining.remove_prefix(delimiter + 1);
                }
            }
            if (std::abs(coordinates[1]) >= 0.01)
                return movement::Teleport(coordinates[0], coordinates[1] + 0.6, coordinates[2], error);
            return movement::TeleportToGround(coordinates[0], coordinates[2], error);
        }
        if (action != "radarTeleport") { error = "Unknown catalog result action"; return false; }
        if (!result.starts_with("DONE|")) return true;
        std::array<double, 5> fields{};
        auto remaining = result.substr(5);
        for (auto& field : fields) {
            const auto delimiter = remaining.find('|');
            if (delimiter == std::string_view::npos) { error = "Radar result has no complete position"; return false; }
            const auto number = remaining.substr(0, delimiter);
            const auto parsed = std::from_chars(number.data(), number.data() + number.size(), field);
            if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size() || !std::isfinite(field)) {
                error = "Radar result contains an invalid coordinate";
                return false;
            }
            remaining.remove_prefix(delimiter + 1);
        }
        if (fields[0] < 1 || fields[1] == 0) return true;
        return world_map::GroundTeleport(fields[2], fields[3], fields[4], true, 200, error);
    }
    void TickLua(const SettingValues& values, ULONGLONG now) {
        if (!lua_initialized) return;
        for (auto& schedule : schedules) {
            if (schedule.failed || schedule.sleeping || now < schedule.next || !GateAllows(schedule.spec, values)) continue;
            const auto enabled = schedule.spec.value("enabled", "");
            if (!enabled.empty()) {
                const auto setting = values.find(enabled);
                if (setting == values.end() || Number(setting->second) == 0) continue;
            }
            if (schedule.spec.contains("enabledAny")) {
                const auto& keys = schedule.spec.at("enabledAny");
                if (std::none_of(keys.begin(), keys.end(), [&](const Json& key) {
                    const auto setting = values.find(key.get_ref<const std::string&>());
                    return setting != values.end() && Number(setting->second) != 0;
                })) continue;
            }
            const auto* module = FindModule(schedule.spec.at("module").get<std::string>());
            if (!module || !module->available) continue;
            double interval = schedule.spec.value("intervalMs", 100.0);
            const auto interval_key = schedule.spec.value("intervalKey", "");
            if (!interval_key.empty()) {
                if (const auto setting = values.find(interval_key); setting != values.end())
                    interval = Number(setting->second) * schedule.spec.value("intervalScale", 1.0);
            }
            schedule.next = now + static_cast<ULONGLONG>(std::max(interval, 1.0));
            std::string result, error;
            if (!Evaluate(Expand(schedule.spec.at("tick").get<std::string>(), values), result, error)) {
                ++schedule.consecutive_errors;
                const auto limit = schedule.spec.value("maxConsecutiveErrors", 0u);
                const auto status = schedule.spec.value("statusFeature", "");
                const auto result_action = schedule.spec.value("resultAction", "");
                const bool terminal_result = result_action == "explorationTick" && FailureResult(result);
                if (!terminal_result && limit && schedule.consecutive_errors < limit) {
                    schedule.next = now + std::max(schedule.spec.value("retryBackoffMs", 1000u), 1u);
                    if (!status.empty()) SetOutput(status, error);
                    continue;
                }
                if (result_action.starts_with("exploration")) {
                    std::string stop_result, stop_error;
                    if (!Evaluate("return __kibo_exp.stop()", stop_result, stop_error) && !stop_error.empty()) error += "; " + stop_error;
                    std::string scope_error;
                    if (!ResultAction("explorationStop", stop_result, scope_error) && !scope_error.empty()) error += "; " + scope_error;
                }
                schedule.failed = true;
                if (!status.empty()) {
                    std::lock_guard lock(mutex);
                    auto& display = states.at(status);
                    display.output = error;
                    display.retries.push_back(schedule.spec.at("id").get<std::string>());
                } else Error(schedule.spec.at("id").get<std::string>() + ": " + error);
            } else {
                schedule.consecutive_errors = 0;
                // An idle action-driven job needs no managed strings, boxed
                // readiness checks or DoString compilation until it is started.
                if (schedule.spec.value("sleepWhenIdle", false) &&
                    (result == "idle" || result == "IDLE" || result.starts_with("IDLE|"))) schedule.sleeping = true;
                for (const auto& id : schedule.spec.value("wakeSchedules", Json::array()))
                    for (auto& pending : schedules)
                        if (pending.spec.at("id") == id) pending.sleeping = false;
                if (schedule.spec.at("id") == "aura.pass") {
                    std::array<int, 3> counts{};
                    auto remaining = std::string_view(result);
                    bool valid = true;
                    for (auto& count : counts) {
                        const auto delimiter = remaining.find('|');
                        const auto field = remaining.substr(0, delimiter);
                        const auto parsed = std::from_chars(field.data(), field.data() + field.size(), count);
                        if (parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size() || delimiter == std::string_view::npos) { valid = false; break; }
                        remaining.remove_prefix(delimiter + 1);
                    }
                    if (valid) {
                        aura_kills += static_cast<std::uint64_t>(std::max(counts[1], 0));
                        aura_protected = std::max(counts[2], 0);
                        aura_counts_known = true;
                    }
                }
                const auto status = schedule.spec.value("statusFeature", "");
                const bool action_ok = ResultAction(schedule.spec.value("resultAction", ""), result, error);
                if (!status.empty() && !action_ok) SetOutput(status, error);
                else if (!status.empty() && !result.empty() && result != "ok" && result != "idle" && result != "off" && result != "pending")
                    SetOutput(status, result);
            }
        }
    }
    void CaptureSelections() {
        // Never replace saved data with empty state before it has been loaded.
        if (!native_backend_ready[2] || !selections_loaded || (skin_records_found && !skin_records_imported)) return;
        const auto snapshot = world::SaveSelections();
        if (snapshot.empty()) return;
        {
            std::lock_guard lock(mutex);
            auto& stored = desired.at("world.selections");
            if (std::get<std::string>(stored) != snapshot) {
                stored = snapshot;
                ++revision;
            }
        }
        if (!skin_records_writable) return;
        std::string records, error;
        if (!world::ExportSkinRecords(records, error)) {
            InitializationError(skin_capture_error, "skins.cfg: " + error);
            return;
        }
        auto document = Json::parse(records);
        {
            std::lock_guard lock(mutex);
            auto flag = [&](const char* id) {
                return std::get<bool>(desired.at(id)) && !BindingFor(id, desired).hold;
            };
            document["unlocks"] = Json{{"heroSkins", flag("world.unlockHeroSkins")},
                {"playerDress", flag("world.unlockWardrobe")}, {"petSkins", flag("world.unlockPetSkins")},
                {"dormSkins", flag("world.unlockDormSkins")}};
            const auto value = document.dump();
            if (skin_records_snapshot != value) { skin_records_snapshot = value; ++skin_records_revision; }
        }
        ClearInitializationError(skin_capture_error);
    }
    void ProcessSkinRecords() {
        const auto now = GetTickCount64();
        if (!stop_requested.load(std::memory_order_acquire) && now < next_skin_records_save) return;
        std::string records;
        std::uint64_t generation{};
        {
            std::lock_guard lock(mutex);
            if (!skin_records_writable || skin_records_revision == saved_skin_records_revision || skin_records_snapshot.empty()) return;
            records = skin_records_snapshot;
            generation = skin_records_revision;
        }
        next_skin_records_save = now + 300;
        std::string error;
        if (!SkinRecords::Save(runtime_root, records, error)) {
            InitializationError(skin_write_error, "skins.cfg: " + error);
            return;
        }
        ClearInitializationError(skin_write_error);
        std::lock_guard lock(mutex);
        saved_skin_records_revision = generation;
    }
    void UiCommandResult(std::string_view source, const std::string& error, const std::string& result = {}) {
        if (!error.empty()) log(LogLevel::warning, std::string(source) + ": " + error);
        std::lock_guard lock(mutex);
        ui_snapshot["commands"] = Json{{"source", source}, {"error", error}, {"result", result}};
    }
    void ProcessUiCommands(const std::vector<Json>& commands, const SettingValues& values) {
        for (const auto& command : commands) {
            const auto type = command.value("type", "");
            const auto action = command.value("action", "");
            std::string error, result;
            try {
                if (type == "teleportPoints" && action != "teleport") {
                    auto request = command;
                    if (action == "save") {
                        double x{}, y{}, z{};
                        int scene{};
                        if (!movement::GetPosition(x, y, z, error) || !game_snapshot::CurrentWorldId(api, scene, error)) {
                            UiCommandResult(type, error); continue;
                        }
                        request["position"] = Json{{"x", x}, {"y", y}, {"z", z}, {"scene", scene}};
                    } else if (action != "delete" && action != "refresh") {
                        UiCommandResult(type, "Unknown teleport point file action"); continue;
                    }
                    {
                        std::lock_guard lock(mutex);
                        point_file_requests.push_back(std::move(request));
                    }
                    continue;
                }
                if (!std::get<bool>(values.at("app.master")) || std::get<bool>(values.at("app.storyFocus"))) {
                    UiCommandResult(type, "当前总开关或剧情专注模式不允许执行此操作"); continue;
                }
                if (type == "teleportPoints" && action == "teleport") {
                    TeleportPoints::Position point;
                    if (teleport_points.Resolve(command.at("id").get<std::string>(), command.value("point", std::size_t{}), point, error)) {
                        int current{};
                        std::string scene_error;
                        if (game_snapshot::CurrentWorldId(api, current, scene_error) && point.scene && point.scene != current)
                            result = "坐标点属于其他地图；已按原版仅应用坐标，未切换地图";
                        if (!movement::Teleport(point.x, point.y, point.z, error)) result.clear();
                    }
                } else if (type == "collection" && action == "selectOverviewMap") {
                    game_snapshot::SelectExplorationMap(command.at("sceneId").get<int>());
                    next_selection_capture = 0;
                    next_ui_capture = 0;
                    next_minimap_snapshot = 0;
                } else if (type == "collection" && action == "selectOverviewMetric") {
                    game_snapshot::SelectExplorationMetric(command.at("metric").get<int>());
                    next_selection_capture = 0;
                    next_ui_capture = 0;
                    next_minimap_snapshot = 0;
                } else if (type == "collection" && action == "refreshExploration") {
                    game_snapshot::RefreshExplorationSnapshot();
                    next_selection_capture = 0;
                    next_ui_capture = 0;
                    next_minimap_snapshot = 0;
                } else if (type == "collection" && action == "refresh") {
                    ResetModuleSchedules("utilities");
                    WakeModuleSchedules("utilities");
                    if (game_snapshot::RefreshCollection(api, lua, error)) result = "已开始扫描";
                    next_selection_capture = 0;
                    next_ui_capture = 0;
                    next_minimap_snapshot = 0;
                } else if (type == "collection" && action == "teleport") {
                    game_snapshot::CollectionTarget point;
                    if (game_snapshot::ValidateCollectionTarget(api, command.at("id").get<int>(), command.at("worldId").get<int>(), point, error)) {
                        if (world_map::GroundTeleport(point.x, point.y, point.z, true, 200, error)) {
                            game_snapshot::MarkCollectionVisited(point.id, point.world_id);
                            next_ui_capture = 0;
                            result = "已提交传送";
                        }
                    }
                } else if (type == "puzzle") {
                    int current{};
                    if (!game_snapshot::CurrentWorldId(api, current, error)) {
                        UiCommandResult(type, error); continue;
                    }
                    if (command.value("worldId", current) != current) error = "地图已改变，请刷新解密列表";
                    else if (action == "teleport") {
                        const auto list = world_puzzle::ReadSnapshot();
                        const auto target = std::find_if(list.items.begin(), list.items.end(), [&](const auto& item) {
                            return item.id == command.at("id").get<int>() && item.worldmap_id == command.at("worldmapId").get<int>();
                        });
                        if (target == list.items.end()) error = "解密目标已不在当前地图列表中";
                        else if (world_map::GroundTeleport(target->x, target->y, target->z, true, 200, error)) result = "已提交传送";
                    } else if (world_puzzle::ActionForUnit(action, command.at("id").get<int>(), error)) result = "已提交";
                } else if (type == "dev" && action == "runDebugLua") {
                    const auto script_path = runtime_root / L"dev" / L"debug.lua";
                    std::ifstream file(script_path, std::ios::binary);
                    if (!file) {
                        error = "未找到 dev/debug.lua";
                    } else if (!lua_initialized) {
                        error = "Lua 运行时尚未就绪";
                    } else {
                        std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
                        if (Evaluate(source, result, error)) {
                            if (result.empty()) result = "执行成功";
                            log(LogLevel::info, "dev/debug.lua: " + result);
                        }
                    }
                } else error = "Unknown UI action";
            } catch (const std::exception& exception) { error = exception.what(); }
            UiCommandResult(type, error, result);
        }
    }
    void ProcessPointFiles() {
        std::vector<Json> requests;
        {
            std::lock_guard lock(mutex);
            requests.swap(point_file_requests);
        }
        if (!point_files_loaded) { requests.insert(requests.begin(), Json{{"action", "refresh"}}); point_files_loaded = true; }
        for (const auto& request : requests) {
            const auto action = request.value("action", "");
            std::string error, result;
            bool saved = false;
            if (action == "refresh") teleport_points.Refresh(error);
            else if (action == "delete") teleport_points.Delete(request.at("id").get<std::string>(), error);
            else if (action == "save") {
                const auto& point = request.at("position");
                TeleportPoints::Position position{point.at("x").get<double>(), point.at("y").get<double>(), point.at("z").get<double>(), point.at("scene").get<std::int32_t>()};
                saved = teleport_points.Save(request.at("name").get<std::string>(), position, error, &result);
            }
            auto snapshot = teleport_points.Snapshot();
            {
                std::lock_guard lock(mutex);
                ui_snapshot["teleportPoints"] = std::move(snapshot);
                if (saved && std::string(ui_teleport_name.data()) == request.at("name").get<std::string>())
                    ui_teleport_name.fill(0);
            }
            if (!error.empty() || action != "refresh") UiCommandResult("teleportPoints", error, result);
        }
    }
    void CaptureUi() {
        const bool menu_open = !renderer || renderer->MenuVisible();
        const bool guide_on = ui_minimap_guide.load(std::memory_order_acquire);
        if (!menu_open && !guide_on) return;
        const ULONGLONG now = GetTickCount64();
        std::array<double, 3> position{};
        std::string error;
        const bool valid = native_backend_ready[1] &&
            movement::GetPosition(position[0], position[1], position[2], error);
        if (guide_on && now >= next_minimap_poll) {
            next_minimap_poll = now + 500;
            int check_id{}, check_play_id{}, check_metric{};
            {
                std::lock_guard lock(mutex);
                if (ui_minimap_target.valid) {
                    check_id = ui_minimap_target.id;
                    check_play_id = ui_minimap_target.play_id;
                    check_metric = ui_minimap_target.metric;
                }
            }
            menu::MinimapRect rect{};
            bool target_done = false;
            std::string mm_out, mm_err;
            static constexpr const char* kInstallMinimapPoll =
                "if not rawget(_G,'__kibo_mm_poll') then "
                "local go,cr,cs,ps "
                "rawset(_G,'__kibo_mm_poll',function(tid,pid,metric) "
                "local ok,res=pcall(function() "
                "if not go or go:Equals(nil) then go=CS.UnityEngine.GameObject.Find('mapMask') cr=nil end "
                "if not go or not go.activeInHierarchy then return '0' end "
                "local sw=CS.UnityEngine.Screen.width local sh=CS.UnityEngine.Screen.height "
                "if not (cr and cr[4]==sw and cr[5]==sh) then "
                "local rt=go:GetComponent(typeof(CS.UnityEngine.RectTransform)) "
                "local cv=go:GetComponentInParent(typeof(CS.UnityEngine.Canvas)) "
                "local cam=cv and (cv.rootCanvas or cv).worldCamera or nil "
                "if not cs then cs=CS.System.Array.CreateInstance(typeof(CS.UnityEngine.Vector3),4) end "
                "rt:GetWorldCorners(cs) "
                "local bl=CS.UnityEngine.RectTransformUtility.WorldToScreenPoint(cam,cs[0]) "
                "local tr=CS.UnityEngine.RectTransformUtility.WorldToScreenPoint(cam,cs[2]) "
                "cr={(bl.x+tr.x)*0.5,sh-(bl.y+tr.y)*0.5,math.abs(tr.x-bl.x)*0.5,sw,sh} end "
                "local done=0 "
                "if tid and tid>0 then "
                "if metric==2 and pid and pid>0 then "
                "if not ps then local ui=CS.Lens.Gameplay.UI "
                "ps=xlua.get_generic_method(ui.StoreManager,'GetStore')(ui.PlayableStore)() end "
                "if ps and ps:CheckIsCompleted(pid) then done=1 end "
                "else "
                "local map=CS.Lens.Gameplay.Modules.Azur.AzurWorld.service.map "
                "if map then "
                "if metric==10 or metric==11 then "
                "if map:IsObjectComplete(tid) or not map:IsObjectActive(tid) then done=1 end "
                "elseif metric~=5 then "
                "if map:IsObjectComplete(tid) then done=1 end "
                "end end end end "
                "return string.format('1|%.1f|%.1f|%.1f|%d',cr[1],cr[2],cr[3],done) "
                "end) return ok and res or '0' end) end";
            if (!minimap_lua_installed) {
                std::string init_out, init_err;
                if (lua.Evaluate(kInstallMinimapPoll, init_out, init_err)) minimap_lua_installed = true;
            }
            const std::string call_script = "local f=rawget(_G,'__kibo_mm_poll') return f and f(" +
                std::to_string(check_id) + "," + std::to_string(check_play_id) + "," +
                std::to_string(check_metric) + ") or '0'";
            if (lua.Evaluate(call_script, mm_out, mm_err) && mm_out.starts_with("1|")) {
                float cx{}, cy{}, r{};
                int done_flag{};
                if (sscanf_s(mm_out.c_str() + 2, "%f|%f|%f|%d", &cx, &cy, &r, &done_flag) >= 3 && r > 10.0f) {
                    rect = {true, cx, cy, r};
                    target_done = (done_flag == 1);
                }
            }
            std::lock_guard lock(mutex);
            ui_minimap = rect;
            if (target_done && check_id > 0) {
                const auto cit = ui_snapshot.find("collection");
                if (cit != ui_snapshot.end() && cit->is_object()) {
                    menu::MarkMinimapTargetCompleted(*cit, check_metric, check_id);
                    ui_minimap_target = menu::FindNearestMinimapTarget(*cit, ui_collection_detail, position, valid);
                }
            }
        }
        if (!menu_open) {
            was_menu_open = false;
            std::lock_guard lock(mutex);
            ui_position = position;
            ui_position_valid = valid;
            if (now >= next_minimap_target_pick) {
                next_minimap_target_pick = now + 400;
                const auto cit = ui_snapshot.find("collection");
                if (cit != ui_snapshot.end() && cit->is_object()) {
                    ui_minimap_target = menu::FindNearestMinimapTarget(*cit, ui_collection_detail, ui_position, ui_position_valid);
                } else {
                    ui_minimap_target = {};
                }
            }
            return;
        }
        const bool just_opened = !was_menu_open;
        was_menu_open = true;
        const int page=ui_data_page.load(std::memory_order_acquire);
        if (!just_opened && now < next_ui_capture && page == last_ui_capture_page) {
            std::lock_guard lock(mutex);
            ui_position = position;
            ui_position_valid = valid;
            return;
        }
        next_ui_capture = (page == 6) ? (std::numeric_limits<ULONGLONG>::max)() : (now + 1500);
        last_ui_capture_page = page;
        const bool all=!renderer;
        auto snapshot = all||page==6||page==7 ? game_snapshot::Capture(api,lua,all||page==6) : Json::object();
        const auto* aura = FindModule("aura");
        snapshot["aura"] = Json{{"active", aura_wanted}, {"countsKnown", aura_counts_known || (aura && aura->available)},
            {"kills", aura_kills}, {"protected", aura_protected}, {"moduleReady", aura && aura->available}};
        const auto story_state = story::ReadSnapshot();
        snapshot["story"] = Json{{"ready", story_state.available}, {"available", story_state.available},
            {"playing", story_state.playing}, {"bulk", story_state.bulk}, {"skipped", story_state.skipped},
            {"text", story_state.text}, {"stuckSeconds", story_state.stuck_seconds},
            {"tutorialKnown", story_state.tutorial_known}, {"tutorial", story_state.tutorial}, {"guide", story_state.guide},
            {"guidePending", story_state.guide_pending}, {"tutorialClosed", story_state.tutorial_closed},
            {"guideSkipped", story_state.guide_skipped}, {"error", story_state.error}};
        if(all||page==6||page==7){
        const auto puzzles = world_puzzle::ReadSnapshot();
        int current_world{};
        std::string world_error;
        const bool world_known = game_snapshot::CurrentWorldId(api, current_world, world_error);
        Json items = Json::array();
        for (const auto& item : puzzles.items) items.push_back(Json{{"id", item.id}, {"worldmapId", item.worldmap_id},
            {"type", item.type}, {"name", item.name}, {"x", item.x}, {"y", item.y}, {"z", item.z},
            {"distance", item.distance}, {"status", item.status}, {"running", item.running}, {"finished", item.finished},
            {"rewardsClaimed", item.rewards_claimed}, {"settling", item.settling}, {"eligible", item.eligible}});
        snapshot["puzzles"] = Json{{"ready", puzzles.available}, {"available", puzzles.available}, {"itemsKnown", puzzles.items_known},
            {"blocked", puzzles.blocked}, {"pendingId", puzzles.pending_id}, {"items", std::move(items)}, {"error", puzzles.error},
            {"worldId", world_known ? Json(current_world) : Json()}};
        }
        if(all||page==8)snapshot["home"] = Json::parse(world::Snapshot());
        if(all||page==4)snapshot["heroes"] = Json::parse(world::HeroSnapshot());
        if(all||page==3||page==8){
        const auto wardrobe = world_wardrobe::ReadSnapshot();
        const auto dorm = world_dorm::ReadSnapshot();
        snapshot["wardrobe"] = Json{{"ready", wardrobe.available}, {"active", wardrobe.active}, {"countsKnown", wardrobe.counts_known},
            {"selectionCount", wardrobe.selection_count}, {"clothingCount", wardrobe.clothing_count},
            {"unlockedCount", wardrobe.unlocked_count}, {"error", wardrobe.error}};
        snapshot["dorm"] = Json{{"ready", dorm.available}, {"active", dorm.active}, {"countsKnown", dorm.counts_known},
            {"selectionCount", dorm.selection_count}, {"heroCount", dorm.hero_count},
            {"backgroundCount", dorm.background_count}, {"error", dorm.error}};
        if(all||page==3){
        const auto pets = Json::parse(world::SkinSnapshot());
        snapshot["skins"] = Json{{"heroKnown", wardrobe.counts_known}, {"heroCount", wardrobe.counts_known ? Json(wardrobe.unlocked_count) : Json()},
            {"petsKnown", pets.value("countsKnown", false)}, {"petsCount", pets.value("petSkinCount", Json())},
            {"dormKnown", dorm.counts_known}, {"dormCount", dorm.counts_known ? Json(dorm.background_count) : Json()}};
        }
        }
        std::lock_guard lock(mutex);
        ui_position = position;
        ui_position_valid = valid;
        for (auto it = snapshot.begin(); it != snapshot.end(); ++it) ui_snapshot[it.key()] = std::move(it.value());
        if (guide_on) {
            const auto cit = ui_snapshot.find("collection");
            if (cit != ui_snapshot.end() && cit->is_object()) {
                ui_minimap_target = menu::FindNearestMinimapTarget(*cit, ui_collection_detail, ui_position, ui_position_valid);
            }
        }
    }
    void StopGame(ULONGLONG now) {
        if (now < next_stop_attempt) return;
        next_stop_attempt = now + 1000;
        bool complete = true;
        std::string error;
        movement::SetMenuInputBlocked(false);
        if (!menu_input::Stop(error)) {
            complete = false;
            Error(error.empty() ? "Menu input restoration failed" : error);
        }
        if (native_initialized) {
            if (!stop_selections_captured) {
                try { CaptureSelections(); }
                catch (const std::exception& exception) { Error(exception.what()); }
                catch (...) { Error("Cannot capture skin selections before stopping"); }
                // Subsequent restoration attempts may already have cleared
                // individual submodules; preserve the pre-restoration capture.
                stop_selections_captured = true;
            }
            const auto restore = [&](bool& restored, auto callback) {
                if (restored) return;
                try {
                    error.clear();
                    restored = callback(error);
                    if (!restored) Error(error);
                } catch (const std::exception& exception) { Error(exception.what()); }
                catch (...) { Error("Native feature restoration failed"); }
            };
            restore(battle_stopped, battle::Stop);
            restore(movement_stopped, movement::Stop);
            restore(world_stopped, world::Stop);
            restore(story_stopped, story::Stop);
            restore(pickup_stopped, pickup::Stop);
            complete = complete && battle_stopped && movement_stopped && world_stopped && story_stopped && pickup_stopped;
        }
        for (auto iterator = modules.rbegin(); iterator != modules.rend(); ++iterator) {
            auto& module = *iterator;
            if (!module.attempted || module.stopped) continue;
            const auto command = module.spec.value("stop", "");
            if (command.empty()) { module.stopped = true; continue; }
            std::string result;
            try {
                module.stopped = Evaluate(command, result, error);
                std::string scope_error;
                if (!ResultAction(module.spec.value("stopResultAction", ""), result, scope_error)) {
                    module.stopped = false;
                    if (error.empty()) error = scope_error;
                    else error += "; " + scope_error;
                }
            }
            catch (const std::exception& exception) { error = exception.what(); }
            catch (...) { error = "Lua module restoration failed"; }
            if (!module.stopped) { complete = false; Error(module.spec.at("name").get<std::string>() + ": " + error); }
        }
        if (complete) { game_snapshot::Reset(); ready.store(false, std::memory_order_release); stopped.store(true, std::memory_order_release); }
    }
};

Application::Application(const std::filesystem::path& root) : impl_(std::make_unique<Impl>(root)) {}
Application::~Application() = default;

bool Application::Bind(HMODULE game_assembly, std::string& error) {
    try {
        auto& state = *impl_;
        if (!state.api.Bind(game_assembly, error)) { state.Error(error); return false; }
        SettingValues loaded;
        std::string load_error;
        if (!state.api.LoadProfile(state.runtime_root, load_error)) state.Error(load_error);
        load_error.clear();
        if (!Settings::Load(state.settings_path, loaded, load_error)) state.Error(load_error);
        else {
            std::lock_guard lock(state.mutex);
            for (const auto& feature : state.features) {
                if (feature.at("kind") == "action") continue;
                const auto id = feature.at("id").get<std::string>();
                const auto found = loaded.find(id);
                if (found == loaded.end() || found->second.index() != state.desired.at(id).index()) continue;
                auto value = found->second;
                if (auto* number = std::get_if<double>(&value)) {
                    if (!std::isfinite(*number)) continue;
                    *number = std::clamp(*number, feature.value("min", *number), feature.value("max", *number));
                    if (feature.at("kind") == "integer") *number = std::round(*number);
                }
                if (auto* text = std::get_if<std::string>(&value); text && text->size() > 1023) text->resize(1023);
                state.desired.at(id) = std::move(value);
            }
            for (const auto& feature : state.features) {
                if (feature.at("kind") != "toggle" && feature.at("kind") != "action") continue;
                const auto id = feature.at("id").get<std::string>();
                const auto prefix = "hotkey." + id;
                for (const auto* suffix : {".vk", ".mod", ".hold"}) {
                    const auto key = prefix + suffix;
                    const auto found = loaded.find(key);
                    if (found != loaded.end() && found->second.index() == state.desired.at(key).index()) state.desired.at(key) = found->second;
                }
                const auto vk = Number(state.desired.at(prefix + ".vk"));
                const auto modifiers = Number(state.desired.at(prefix + ".mod"));
                if (!std::isfinite(vk) || vk < 0 || vk > 255 || std::floor(vk) != vk ||
                    !std::isfinite(modifiers) || modifiers < 0 || modifiers > 7 || std::floor(modifiers) != modifiers ||
                    !hotkeys::Valid(state.BindingFor(id, state.desired))) {
                    state.desired.at(prefix + ".vk") = 0.0;
                    state.desired.at(prefix + ".mod") = 0.0;
                    state.desired.at(prefix + ".hold") = false;
                }
                if (feature.at("kind") == "action") state.desired.at(prefix + ".hold") = false;
                else if (std::get<bool>(state.desired.at(prefix + ".hold"))) state.desired.at(id) = false;
            }
            if (const auto selections = loaded.find("world.selections"); selections != loaded.end() &&
                std::holds_alternative<std::string>(selections->second)) state.desired.at("world.selections") = selections->second;
            if (const auto extensions = loaded.find("ui.extensions"); extensions != loaded.end() &&
                std::holds_alternative<bool>(extensions->second)) state.desired.at("ui.extensions") = extensions->second;
            for (const auto* key : {"ui.width", "ui.height"}) {
                const auto found = loaded.find(key);
                if (found == loaded.end()) continue;
                if (const auto* value = std::get_if<double>(&found->second); value && std::isfinite(*value))
                    state.desired.at(key) = std::clamp(*value, 250.0, 4000.0);
            }
        }
        // Original startup OR-enables true skin flags after the main settings.
        load_error.clear();
        if (!SkinRecords::Load(state.runtime_root, state.loaded_skin_records, state.skin_records_found, load_error)) {
            state.skin_records_writable = false;
            state.Error("skins.cfg: " + load_error);
        } else if (state.skin_records_found) {
            const auto records = Json::parse(state.loaded_skin_records);
            const auto& flags = records.at("unlocks");
            std::lock_guard lock(state.mutex);
            for (const auto& [key, id] : std::array<std::pair<const char*, const char*>, 4>{{
                {"heroSkins", "world.unlockHeroSkins"}, {"playerDress", "world.unlockWardrobe"},
                {"petSkins", "world.unlockPetSkins"}, {"dormSkins", "world.unlockDormSkins"}}})
                if (flags.at(key).get<bool>()) state.desired.at(id) = true;
        }
        // Missing compatibility data affects only features that require that data.
        load_error.clear();
        battle::LoadProfile(state.runtime_root / L"profile" / L"battle.compatibility.profile.json", load_error);
        load_error.clear();
        world_puzzle::LoadProfile(state.runtime_root / L"profile" / L"puzzle.compatibility.profile.json", load_error);
        if (state.renderer) state.renderer->SetMenuBinding(state.BindingFor("app.menu", state.desired));
        state.bound.store(true, std::memory_order_release);
        return true;
    } catch (const std::exception& exception) { error = exception.what(); impl_->Error(error); return false; }
    catch (...) { error = "Application binding failed"; impl_->Error(error); return false; }
}
void Application::OnGameFrame() {
    try {
        auto& state = *impl_;
        {
            // Commit Game entry and stop-before-entry under one synchronization point.
            // Managed calls and restoration remain outside this mutex.
            std::lock_guard lock(state.mutex);
            if (state.stopped.load(std::memory_order_relaxed) || !state.bound.load(std::memory_order_acquire)) return;
            state.started.store(true, std::memory_order_relaxed);
        }
        const auto now = GetTickCount64();
        if (state.stop_requested.load(std::memory_order_acquire)) { state.StopGame(now); return; }
        const bool metadata_advanced = !state.native_initialized || state.gameplay_active.load(std::memory_order_acquire);
        if (metadata_advanced) state.api.AdvanceMetadata();
        state.InitializeRuntime(now);
        const bool menu_owns_input = state.renderer && state.renderer->MenuOwnsInput();
        movement::SetMenuInputBlocked(menu_owns_input);
        if (!state.native_initialized) {
            return;
        }
        const bool gameplay_active = state.GameplayActive(now);
        std::string menu_input_error;
        // Win32 still owns/routes the title-screen menu. Only an active world
        // needs the managed player/camera input hooks; closed mode also restores
        // any hooks' saved state when a previously active world exits.
        if (menu_input::Tick(state.api, gameplay_active && menu_owns_input, menu_input_error))
            state.ClearInitializationError(state.menu_input_error);
        else state.InitializationError(state.menu_input_error,
            "Menu input guard: " + (menu_input_error.empty() ? std::string("Bindings are not ready") : menu_input_error));
        if (!gameplay_active) { state.PollHotkeys(); return; }
        if (!metadata_advanced) state.api.AdvanceMetadata();
        state.InitializeGame(now);
        state.InitializeLua(now);
        if (state.stop_requested.load(std::memory_order_acquire)) { state.StopGame(now); return; }
        state.PollHotkeys();
        SettingValues values;
        std::vector<std::string> actions;
        std::vector<std::string> retries;
        std::vector<Json> commands;
        std::uint64_t revision;
        {
            std::lock_guard lock(state.mutex);
            values = state.desired;
            revision = state.intent_revision;
            actions.swap(state.actions);
            retries.swap(state.retry_requests);
            commands.swap(state.ui_commands);
        }
        for (const auto& retry : retries)
            for (auto& schedule : state.schedules)
                if (schedule.spec.at("id") == retry) { state.ResetSchedule(schedule); state.applied_revision = 0; }
        state.UpdateModuleGates(values);
        state.UpdateFocusScope(values);
        state.UpdateNativeActionGates(values);
        const bool aura_wanted = std::get<bool>(values.at("aura.enabled"));
        if (aura_wanted && !state.aura_wanted) {
            state.aura_kills = 0;
            state.aura_protected = 0;
            state.aura_counts_known = false;
        }
        state.aura_wanted = aura_wanted;
        values = state.EffectiveValues(values);
        if (revision != state.applied_revision || (state.apply_pending && now >= state.next_apply_attempt)) {
            state.next_apply_attempt = now + 1000;
            state.Apply(values);
            state.applied_revision = revision;
        }
        for (const auto& action : actions) state.Action(action, values);
        state.ProcessUiCommands(commands, values);
        battle::Tick();
        movement::Tick();
        world::Tick();
        story::Tick();
        pickup::Tick();
        state.TickLua(values, now);
        if (now >= state.next_capability_refresh) {
            std::string coverage_error;
            if (!MethodHook::RefreshAll(state.api, coverage_error)) state.InitializationError(state.hook_coverage_error, coverage_error);
            else state.ClearInitializationError(state.hook_coverage_error);
            state.RefreshAvailability();
            state.next_capability_refresh = now + 500;
        }
        if (now >= state.next_selection_capture) {
            state.CaptureSelections();
            state.CaptureUi();
            state.next_selection_capture = now + 500;
        }
    } catch (const std::exception& exception) { impl_->Error(exception.what()); }
    catch (...) { impl_->Error("Game frame callback failed"); }
}
#include "menu_draw.inl"
void Application::WorkerTick() {
    try {
        impl_->ProcessPointFiles();
        impl_->ProcessSkinRecords();
        const auto now = GetTickCount64();
        if (!impl_->stop_requested.load(std::memory_order_acquire) && now < impl_->next_settings_save) return;
        SettingValues values;
        std::uint64_t revision;
        {
            std::lock_guard lock(impl_->mutex);
            revision = impl_->revision;
            if (revision == impl_->saved_revision) return;
            values = impl_->desired;
            // A held key is transient input, never a persisted enabled switch.
            for (const auto& feature : impl_->features) {
                if (feature.at("kind") != "toggle") continue;
                const auto id = feature.at("id").get<std::string>();
                if (impl_->BindingFor(id, values).hold) values.at(id) = false;
            }
        }
        impl_->next_settings_save = now + 300;
        std::string error;
        if (!Settings::Save(impl_->settings_path, values, error)) { impl_->Error(error); return; }
        std::lock_guard lock(impl_->mutex);
        impl_->saved_revision = revision;
    } catch (const std::exception& exception) { impl_->Error(exception.what()); }
    catch (...) { impl_->Error("Settings worker failed"); }
}
bool Application::Ready() const noexcept { return impl_->ready.load(std::memory_order_acquire); }
void Application::RequestStop() noexcept {
    hotkeys::CancelCapture();
    if (impl_->renderer) impl_->renderer->SetMenuVisible(false);
    menu_input::Request(false);
    movement::SetMenuInputBlocked(false);
    try {
        std::lock_guard lock(impl_->mutex);
        impl_->stop_requested.store(true, std::memory_order_release);
        if (!impl_->started.load(std::memory_order_relaxed)) impl_->stopped.store(true, std::memory_order_release);
    } catch (...) {
        // If locking fails, retain the image until a Game callback can confirm stop.
        impl_->stop_requested.store(true, std::memory_order_release);
    }
}
bool Application::Stopped() const noexcept { return impl_->stopped.load(std::memory_order_acquire); }
std::string Application::LastError() const { std::lock_guard lock(impl_->mutex); return impl_->last_error; }
std::string Application::DetectedClientRegion() const {
    const auto id = impl_->api.MatchedProfileId();
    if (id.starts_with("cn")) return "cn";
    if (id.starts_with("global")) return "global";
    if (id.starts_with("jp")) return "jp";
    return "unknown";
}
void Application::SetLogSink(LogSink sink) noexcept { impl_->log = sink; game_snapshot::SetLogSink(sink); }
void Application::SetStopHandler(void (*handler)(void*), void* context) {
    std::lock_guard lock(impl_->mutex);
    impl_->stop_handler = handler;
    impl_->stop_context = context;
}
void Application::SetRenderer(RenderBridge* renderer) noexcept { impl_->renderer = renderer; }
void Application::SetTelemetry(TelemetryClient* telemetry) noexcept { impl_->telemetry = telemetry; }
void Application::ObserveTelemetryFeature(std::string_view feature_id) noexcept {
    if (impl_->telemetry) impl_->telemetry->ObserveFeature(feature_id);
}
}
