#include "kibo/features/movement.hpp"
#include "kibo/features/world_map.hpp"
#include "kibo/features/esp_geometry.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/native_hooks.hpp"
#include "kibo/game_snapshot.hpp"
#include "kibo/entity_data.hpp"
#include <imgui.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>
#include <utility>
#include <cctype>
#include <set>
#include <limits>
#include <tuple>

namespace kibo::movement {
namespace {
constexpr auto BW = "Lens.Gameplay.Modules.BigWorld";
constexpr auto MW = "Lens.Gameplay.Modules.BigWorld.CharacterMovement";
constexpr auto AZ = "Lens.Gameplay.Modules.Azur";
constexpr auto PM = "Azur.Gameplay.PlayerModule";
using Vec3 = esp::Vec3;
struct Vec2 { float x{}, y{}; };
struct MyFloat { std::int64_t raw{}; };
static_assert(sizeof(Vec3) == 12 && sizeof(MyFloat) == 8);
Il2cpp* api{};
using Method = const void*;
std::map<std::string, Method, std::less<>> methods;
std::mutex display_mutex;
std::map<std::string, std::string, std::less<>> reasons;
std::map<std::string, bool, std::less<>> capabilities;
struct Mark { float x{}, y{}, top{}; unsigned color{}; std::string label; esp::Rect bounds; bool has_bounds{}; };
struct Display { std::vector<Mark> marks; float width{}, height{}; bool lines{}, boxes{}; };
Display display;
std::atomic<bool> input_captured{};
std::atomic_bool menu_input_blocked{};
std::atomic<bool> initialized{};
bool flying{}, speed_on{}, sprint_on{}, fps_on{}, fov_on{}, hide_ui{}, uid_on{}, esp_on{}, no_fade{};
bool game_speed_on{}; float game_speed{1.5f}; int time_token{-1};
float flight_speed{10}, move_multiplier{2}, fov_value{90}, esp_range{150};
int fps_target{120}; bool fps_unlimited{};
bool esp_monsters{true}, esp_items{true}, esp_lines{}, esp_boxes{true}, esp_names{true}, esp_distance{true};
Vec3 teleport_position{}, flight_position{};
bool tp_snap_ground{true};
LARGE_INTEGER last_tick{}, frequency{};
ULONGLONG next_visual{}, next_uid{}, next_esp{}, next_metadata_retry{};

void Fail(std::string message) { throw std::runtime_error(std::move(message)); }
void Require(bool condition, std::string_view message) { if (!condition) Fail(std::string(message)); }
void Game() { Require(api && api->IsGameThread(), "Movement requires the Unity game thread"); }
Method Resolve(void* klass, std::string_view name, std::initializer_list<std::string_view> params,
               std::string_view result, bool stat = false) {
    // FindMethod already traverses parents and fails closed on ambiguity at the
    // nearest declaring class. A second parent walk could bypass that rejection.
    return api->FindMethod(klass, name, std::span(params.begin(), params.size()), result, stat);
}
Method Bind(std::string key, std::string_view ns, std::string_view klass, std::string_view name,
            std::initializer_list<std::string_view> params, std::string_view result, bool stat = false) {
    if(initialized) {
        const auto previous=methods.find(key);
        if(previous!=methods.end()&&previous->second) return previous->second;
    }
    auto m = Resolve(api->FindClass(ns, klass), name, params, result, stat);
    // An initialization attempt can precede the game's hot-update assemblies.
    // Replace a previous null entry when the next attempt resolves it.
    methods.insert_or_assign(std::move(key), m); return m;
}
Method M(std::string_view key) {
    const auto it = methods.find(key);
    if (it == methods.end() || !it->second) Fail("Missing or ambiguous method: " + std::string(key));
    return it->second;
}
ManagedObject* Call(Method m, ManagedObject* self = nullptr, std::initializer_list<void*> args = {}) {
    Require(m != nullptr, "Managed method is unavailable");
    std::string error;
    void* instance=self;
    if(self && api->class_is_valuetype(api->method_get_class(m))) instance=api->object_unbox(self);
    auto result = api->Invoke(m, instance, args.size() ? const_cast<void**>(args.begin()) : nullptr, error);
    if (!error.empty()) Fail(error);
    return result;
}
ManagedObject* Call(std::string_view key, ManagedObject* self = nullptr, std::initializer_list<void*> args = {}) {
    return Call(M(key), self, args);
}
ManagedObject* Call(const char* key, ManagedObject* self = nullptr, std::initializer_list<void*> args = {}) {
    return Call(std::string_view(key),self,args);
}
template<class T> T Value(Method m, ManagedObject* self = nullptr, std::initializer_list<void*> args = {}) {
    auto* result = Call(m, self, args); Require(result != nullptr, "Managed value was null");
    auto* klass = api->object_get_class(result); std::uint32_t align{};
    Require(api->class_is_valuetype(klass) && api->class_value_size(klass, &align) == sizeof(T), "Managed value size mismatch");
    T value{}; std::memcpy(&value, api->object_unbox(result), sizeof(value)); return value;
}
template<class T> T Value(std::string_view key, ManagedObject* self = nullptr, std::initializer_list<void*> args = {}) {
    return Value<T>(M(key), self, args);
}
template<class T> T Value(const char* key, ManagedObject* self = nullptr, std::initializer_list<void*> args = {}) {
    return Value<T>(std::string_view(key),self,args);
}
void* Field(ManagedObject* self, std::string_view name, std::string_view type) {
    Require(self != nullptr, "Managed object is unavailable");
    auto* field = api->FindField(api->object_get_class(self), name, type, false);
    if (!field) Fail("Incompatible field: " + std::string(name) + " : " + std::string(type));
    return field;
}
template<class T> T Read(ManagedObject* self, std::string_view name, std::string_view type) {
    auto* f = Field(self, name, type); T value{};
    if (auto* klass = api->class_from_type(api->field_get_type(f)); api->class_is_valuetype(klass)) {
        std::uint32_t align{};
        Require(api->class_value_size(klass, &align) == sizeof(T), "Field value size mismatch");
    } else Require(sizeof(T) == sizeof(void*), "Reference field size mismatch");
    api->field_get_value(self, f, &value); return value;
}
ManagedObject* Ref(ManagedObject* self, std::string_view name, std::string_view type) {
    return Read<ManagedObject*>(self, name, type);
}
void Bool(std::string_view key, ManagedObject* self, bool value) { Call(key, self, {&value}); }
bool UnityAlive(ManagedObject* object);
struct Root {
    void* handle{};void* version_field{};std::int32_t version{};
    Root() = default;
    explicit Root(ManagedObject* value) { Reset(value); }
    Root(const Root&) = delete; Root& operator=(const Root&) = delete;
    Root(Root&& other) noexcept : handle(std::exchange(other.handle, nullptr)),version_field(other.version_field),version(other.version) {}
    Root& operator=(Root&& other) noexcept { if (this != &other) { Reset();handle=std::exchange(other.handle,nullptr);version_field=other.version_field;version=other.version; } return *this; }
    ~Root() { Reset(); }
    ManagedObject* Get() const {
        auto* value=handle?api->gchandle_get_target(handle):nullptr;
        // GC rooting does not prevent Lens IClass objects from being recycled.
        if(value && version_field) {std::int32_t current{};api->field_get_value(value,version_field,&current);if(current!=version) return nullptr;}
        return value;
    }
    void Reset(ManagedObject* value = nullptr) {
        if (handle) api->gchandle_free(handle);
        handle = value ? api->gchandle_new(value, false) : nullptr;
        if (value && !handle) Fail("Could not retain managed object");
        version_field=value?api->FindField(api->object_get_class(value),"<version>k__BackingField","System.Int32",false):nullptr;
        if(version_field) api->field_get_value(value,version_field,&version);
    }
};
struct SavedField {
    Root owner; void* field{}; std::vector<std::byte> bytes;
};
std::vector<SavedField> flight_fields;
Root flight_data, flight_entity, flight_movement, flight_character, flight_control;
bool old_ground{}, old_collision{}, old_movement{}, old_gravity{}, old_data_collision{};
struct Player { ManagedObject *entity{}, *data{}, *movement{}; };
Player PlayerNow() {
    Root handle(Call("controlling"));
    Require(handle.Get() && Value<bool>("handle.valid", handle.Get()), "No controlled player in the loaded world");
    auto* entity = Call("handle.entity", handle.Get());
    Require(entity != nullptr, "Controlled entity is unavailable");
    auto* data = ReadEntityBaseData(*api, entity);
    auto* movement = Call("entity.movement", entity);
    Require(data && movement, "Controlled character data or movement is unavailable");
    return {entity, data, movement};
}
template<class T> void HoldField(ManagedObject* self, std::string_view name, std::string_view type, T value) {
    auto previous = Read<T>(self, name, type); auto* field = Field(self, name, type);
    SavedField saved; saved.owner.Reset(self); saved.field = field; saved.bytes.resize(sizeof(T));
    std::memcpy(saved.bytes.data(), &previous, sizeof(T)); flight_fields.push_back(std::move(saved));
    api->field_set_value(self, field, &value);
}
void RestoreFlight() {
    // Roots and IClass versions retain ownership across swaps, not pool reuse.
    const bool owns_character=flight_data.Get()!=nullptr;
    if (auto* movement = flight_movement.Get(); owns_character && UnityAlive(movement)) {
        Vec3 zero{}; Call("movement.velocity", movement, {&zero}); Call("movement.clear", movement);
        Bool("movement.ground", movement, old_ground); Bool("movement.collision", movement, old_collision);
    }
    if (auto* character = flight_character.Get(); owns_character && character) {
        Bool("character.gravity", character, old_gravity); Bool("character.enable", character, old_movement);
    }
    if (auto* data = flight_data.Get()) Bool("data.collision", data, old_data_collision);
    if(owns_character) for (auto it = flight_fields.rbegin(); it != flight_fields.rend(); ++it)
        if (auto* owner = it->owner.Get()) api->field_set_value(owner, it->field, it->bytes.data());
    flight_fields.clear(); flight_data.Reset(); flight_entity.Reset(); flight_movement.Reset();
    flight_character.Reset(); flight_control.Reset();
}
void EnterFlight(const Player& p) {
    Require(flight_fields.empty() && !flight_movement.Get(), "Flight restoration is still pending");
    auto* character = Ref(p.data, "<characterControlProperty>k__BackingField", "Lens.Gameplay.Modules.BigWorld.CharacterControlProperty");
    auto* control = Ref(p.data, "<controlProperty>k__BackingField", "Lens.Gameplay.Modules.BigWorld.ControlProperty");
    auto* move = Ref(p.data, "<moveProperty>k__BackingField", "Lens.Gameplay.Modules.BigWorld.MoveProperty");
    Require(character && control && move, "Controlled character motion properties are unavailable");
    old_ground = Value<bool>("movement.getGround", p.movement);
    old_collision = Value<bool>("movement.getCollision", p.movement);
    old_movement = Value<bool>("character.getEnable", character);
    old_gravity = Value<bool>("character.getGravity", character);
    old_data_collision = Value<bool>("data.getCollision", p.data);
    flight_position = Value<Vec3>("movement.position", p.movement);
    flight_data.Reset(p.data); flight_entity.Reset(p.entity); flight_movement.Reset(p.movement);
    flight_character.Reset(character); flight_control.Reset(control);
    // Original 0x18001e520/0x18000a9e0; names and sizes independently confirmed
    // by AzurPromilia 1.0 metadata. No game object offsets are used here.
    HoldField(move, "<ignoreBarrier>k__BackingField", "System.Boolean", true);
    HoldField(move, "<IsOpenORCA>k__BackingField", "System.Boolean", false);
    HoldField(move, "<gravity>k__BackingField", "Lens.Gameplay.Modules.BigWorld.MyFloat", MyFloat{});
    HoldField(control, "canUseGravityCounter", "System.Int32", Read<std::int32_t>(control,"canUseGravityCounter","System.Int32"));
    Bool("control.gravity", control, false);
    Bool("character.enable", character, false); Bool("character.gravity", character, false);
    Bool("movement.ground", p.movement, false); Bool("movement.collision", p.movement, false);
    Bool("data.collision", p.data, false);
}
void Position(const Player& p, Vec3 target) {
    Require(std::isfinite(target.x) && std::isfinite(target.y) && std::isfinite(target.z), "Coordinates must be finite");
    const auto interpolation = Value<std::int32_t>("movement.getInterpolation", p.movement);
    std::int32_t none{}; Vec3 zero{}; bool update_ground = false;
    Call("movement.interpolation", p.movement, {&none});
    try {
        Call("movement.velocity", p.movement, {&zero}); Call("movement.clear", p.movement);
        Call("movement.setPosition", p.movement, {&target, &update_ground});
        Root manager(Call("world.position")); Require(manager.Get() != nullptr, "Position manager is unavailable");
        std::int32_t source = 128; // Original EPosLedgerSource argument, not an address/layout.
        Call("position.set", manager.Get(), {&source, &target});
        Call("data.position", p.data, {&target});
    } catch (...) { Call("movement.interpolation", p.movement, {const_cast<std::int32_t*>(&interpolation)}); throw; }
    Call("movement.interpolation", p.movement, {const_cast<std::int32_t*>(&interpolation)});
}
Vec3 ManualDestination(const Player& player,Vec3 configured,bool snap=tp_snap_ground) {
    if(!snap) return configured;
    Require(std::isfinite(configured.x)&&std::isfinite(configured.z),"Coordinates must be finite");
    // 0x180011ab0 uses configured X/Z, current Y, SamplePosition radius 500,
    // then VerticalSamplePosition from current Y+300 (20 steps, step 0.5).
    const float y=Value<Vec3>("movement.position",player.movement).y;
    Require(std::isfinite(y),"Current position is not finite");
    M("teleport.sample");M("teleport.vertical");
    Vec3 origin{configured.x,y,configured.z},sampled=origin;float radius=500.f;int areas=-1;
    try {if(Value<bool>("teleport.sample",nullptr,{&origin,&sampled,&radius,&areas}) && std::isfinite(sampled.y)) return sampled;} catch(const std::exception&) {}
    origin.y+=300.f;sampled=origin;int depth=20;float step=.5f;
    try {if(Value<bool>("teleport.vertical",nullptr,{&origin,&sampled,&areas,&depth,&step}) && std::isfinite(sampled.y)) return sampled;} catch(const std::exception&) {}
    return {configured.x,y,configured.z};
}
void FlightTick(const Player& p, float dt) {
    if (p.data != flight_data.Get()) { RestoreFlight(); EnterFlight(p); }
    Vec3 forward{0,0,1}, right{1,0,0};
    Root camera(Call("camera.main"));
    if (camera.Get()) {
        auto* transform = Call("component.transform", camera.Get());
        forward = Value<Vec3>("transform.forward", transform); right = Value<Vec3>("transform.right", transform);
    }
    DWORD foreground_pid{}; GetWindowThreadProcessId(GetForegroundWindow(), &foreground_pid);
    if (foreground_pid == GetCurrentProcessId() && !menu_input_blocked.load(std::memory_order_acquire) &&
        !input_captured.load(std::memory_order_relaxed)) {
        const auto key = [](int code) { return (GetAsyncKeyState(code) & 0x8000) ? 1.f : 0.f; };
        const float f = key('W') - key('S'), r = key('D') - key('A'), u = key(VK_SPACE) - key(VK_CONTROL);
        Vec3 direction{forward.x*f+right.x*r, forward.y*f+right.y*r+u, forward.z*f+right.z*r};
        const float length = std::sqrt(direction.x*direction.x+direction.y*direction.y+direction.z*direction.z);
        if (length > 0.0001f) {
            const float scale = flight_speed * (key(VK_SHIFT) ? 2.f : 1.f) * dt / length;
            flight_position.x += direction.x*scale; flight_position.y += direction.y*scale; flight_position.z += direction.z*scale;
        }
    }
    Position(p, flight_position);
    auto* move = Ref(p.data, "<moveProperty>k__BackingField", "Lens.Gameplay.Modules.BigWorld.MoveProperty");
    Vec3 zero{}; api->field_set_value(move, Field(move, "<Velocity>k__BackingField", "UnityEngine.Vector3"), &zero);
}

Root speed_owner, speed_property; int speed_token{-1}; bool speed_limit_saved{}, speed_old_limit{};
void RestoreSpeed() {
    const bool owns_property=speed_owner.Get()!=nullptr;
    if (speed_token >= 0 && owns_property) { int property=45; Call("speed.remove", speed_owner.Get(), {&property, &speed_token}); }
    speed_token=-1;
    if (owns_property && speed_limit_saved && speed_property.Get())
        api->field_set_value(speed_property.Get(), Field(speed_property.Get(), "<useMaximumValue>k__BackingField", "System.Boolean"), &speed_old_limit);
    speed_limit_saved=false; speed_owner.Reset(); speed_property.Reset();
}
void ApplySpeed(const Player& p) {
    RestoreSpeed(); if (!speed_on || move_multiplier<=1.01f) return;
    auto* alive = Ref(p.data, "<aliveProperty>k__BackingField", "Lens.Gameplay.Modules.BigWorld.AliveProperty");
    Require(alive != nullptr, "AliveProperty is unavailable");
    int property = 45; Root data(Call("speed.data", alive, {&property}));
    Require(data.Get()!=nullptr, "Movement speed property 45 is unavailable");
    const auto ratio = Read<float>(data.Get(), "<ratio>k__BackingField", "System.Single");
    Require(std::isfinite(ratio) && ratio>0, "Movement speed ratio is invalid");
    const float force = (move_multiplier-1.f)*ratio;
    speed_owner.Reset(alive); speed_property.Reset(data.Get());
    speed_old_limit=Read<bool>(data.Get(), "<useMaximumValue>k__BackingField", "System.Boolean");
    const auto maximum=Read<int>(data.Get(), "<maximumValue>k__BackingField", "System.Int32");
    speed_limit_saved=true;
    if (speed_old_limit && force>maximum) { bool no=false; api->field_set_value(data.Get(), Field(data.Get(), "<useMaximumValue>k__BackingField", "System.Boolean"), &no); }
    speed_token=Value<int>("speed.add", alive, {&property, const_cast<float*>(&force)});
    Require(speed_token>=0, "Movement speed force registration failed");
}

std::atomic<bool> fov_override{};
std::atomic<ManagedObject*> fov_target{};
std::atomic<float> desired_fov{90};
std::atomic<unsigned> callbacks{};
struct CallbackLease { CallbackLease(){callbacks.fetch_add(1);} ~CallbackLease(){callbacks.fetch_sub(1);} };
using FovSetter = void(__fastcall*)(ManagedObject*,float,Method);
FovSetter original_fov{}; MethodHook fov_hook; Method fov_method{};
void __fastcall FovDetour(ManagedObject* self, float value, Method method) {
    CallbackLease lease;
    if (fov_hook.MatchesMethod(method) && fov_override.load() && self==fov_target.load()) value=desired_fov.load();
    original_fov(self,value,method);
}
Root fov_camera; float previous_fov{}, previous_focal{}; bool physical_camera{};
void RestoreFov() {
    fov_override=false; fov_target=nullptr;
    if (auto* camera=fov_camera.Get(); UnityAlive(camera)) {
        Call("camera.fov",camera,{&previous_fov});
        if (physical_camera) Call("camera.focal",camera,{&previous_focal});
    }
    fov_camera.Reset(); physical_camera=false;
}
void ApplyFov() {
    Root camera(Call("camera.main")); Require(camera.Get()!=nullptr,"Main camera is unavailable");
    if (!fov_hook.Installed()) {
        std::string error; fov_method=M("camera.fov");
        if (!fov_hook.Install(*api,fov_method,reinterpret_cast<void*>(&FovDetour),reinterpret_cast<void**>(&original_fov),error)) Fail(error);
    }
    if (fov_camera.Get()!=camera.Get()) {
        RestoreFov(); previous_fov=Value<float>("camera.getFov",camera.Get());
        physical_camera=Value<bool>("camera.physical",camera.Get());
        if (physical_camera) previous_focal=Value<float>("camera.getFocal",camera.Get());
        fov_camera.Reset(camera.Get());
    }
    desired_fov=fov_value; fov_target=camera.Get(); fov_override=true;
    Call("camera.fov",camera.Get(),{&fov_value});
    if (physical_camera) {
        const auto sensor=Value<Vec2>("camera.sensor",camera.Get());
        float focal= sensor.y / (2.f*std::tan(fov_value*0.008726646259971648f));
        Call("camera.focal",camera.Get(),{&focal});
    }
}
int previous_fps{},previous_vsync{}; bool fps_saved{};
void ApplyFps() {
    if (!fps_saved) { previous_fps=Value<int>("fps.get"); previous_vsync=Value<int>("vsync.get"); fps_saved=true; }
    int target=fps_unlimited?-1:fps_target, off=0;
    Call("fps.set",nullptr,{&target}); Call("vsync.set",nullptr,{&off});
}
void RestoreFps() {
    if (!fps_saved) return;
    Call("fps.set",nullptr,{&previous_fps}); Call("vsync.set",nullptr,{&previous_vsync}); fps_saved=false;
}
void ApplyTime() {
    for(const auto& [name,size]:std::initializer_list<std::pair<const char*,std::int32_t>>{{"TimeScalePriority",4},{"ECampTypeFilter",4},{"EEntityTypeFilter",8}}) {
        auto* klass=api->FindClass(BW,name);std::uint32_t align{};
        Require(klass && api->class_is_valuetype(klass) && api->class_value_size(klass,&align)==size,"Global time-scale enum ABI is incompatible");
    }
    if(time_token>=0) {Call("time.remove",nullptr,{&time_token});time_token=-1;}
    if(std::abs(game_speed-1.f)<0.01f) return;
    // Exact filter/priority arguments recovered from 0x18001ea20.
    std::int32_t priority=0,camps=255;std::uint64_t entities=0x20000007ed17ed4eULL;bool camera=false;
    time_token=Value<int>("time.add",nullptr,{&game_speed,&priority,&camps,&entities,&camera,nullptr});
    Require(time_token>=0,"Global time-scale registration failed");
}
void RestoreTime() {
    if(time_token>=0) {Call("time.remove",nullptr,{&time_token});time_token=-1;}
}

void ResetCooldown(ManagedObject* cd) {
    if (!cd) return;
    const auto maximum=Read<int>(cd,"chargeMaxCount","System.Int32");
    const auto current=Value<int>("cooldown.getCharge",cd);
    if (maximum>0 && current<maximum) { auto count=maximum; Call("cooldown.charge",cd,{&count}); }
    MyFloat zero{}; Call("cooldown.time",cd,{&zero}); Call("cooldown.notify",cd);
}
Root pet_owner; float pet_max_stamina{};
void SprintTick(const Player& p) {
    auto* skill=Ref(p.data,"<skillProperty>k__BackingField","Lens.Gameplay.Modules.BigWorld.SkillProperty");
    if (skill) for (int slot : {101,102,202,751,755,756,757,758,759}) {
        Root value(Call("skill.slot",skill,{&slot}));
        if (value.Get()) ResetCooldown(Ref(value.Get(),"<coolDown>k__BackingField","Lens.Gameplay.Modules.BigWorld.CoolDown"));
    }
    auto* klass=api->object_get_class(p.data);
    const std::string_view type=api->class_get_name(klass);
    if (type=="MountData" || type=="PetData") {
        auto* cd=Ref(p.data,"<dodgeCoolDown>k__BackingField","Lens.Gameplay.Modules.BigWorld.CoolDown");
        ResetCooldown(cd);
        if (type=="MountData") {
            auto* mount=Ref(p.data,"<mountProperty>k__BackingField","Lens.Gameplay.Modules.BigWorld.BaseMountProperty");
            Require(mount!=nullptr,"Mount stamina property is unavailable");
            float stamina=Read<float>(mount,"<paragliderMaxStamina>k__BackingField","System.Single");
            if (stamina>0) Call("mount.stamina",p.data,{&stamina});
        } else {
            float stamina=Read<float>(p.data,"<paragliderStamina>k__BackingField","System.Single");
            if (pet_owner.Get()!=p.data) { pet_owner.Reset(p.data); pet_max_stamina=stamina; }
            pet_max_stamina=std::max(pet_max_stamina,stamina);
            if (pet_max_stamina>0 && stamina<pet_max_stamina) Call("pet.stamina",p.data,{&pet_max_stamina});
        }
    }
}
using Dodge = void(__fastcall*)(ManagedObject*,std::int32_t,Method);
Dodge original_dodge{}; MethodHook dodge_hook; Method dodge_method{}; std::atomic<bool> prevent_dodge_cooldown{};
using StaminaSetter=void(__fastcall*)(ManagedObject*,float,Method);
StaminaSetter original_mount_stamina{},original_pet_stamina{};
MethodHook mount_stamina_hook,pet_stamina_hook;Method mount_stamina_method{},pet_stamina_method{};
void __fastcall MountStaminaDetour(ManagedObject* self,float value,Method method) {
    CallbackLease lease;
    if(mount_stamina_hook.MatchesMethod(method) && prevent_dodge_cooldown.load() && api->IsGameThread() && self) try {
        auto* property=Ref(self,"<mountProperty>k__BackingField","Lens.Gameplay.Modules.BigWorld.BaseMountProperty");
        const float maximum=property?Read<float>(property,"<paragliderMaxStamina>k__BackingField","System.Single"):0.f;
        const float current=Read<float>(self,"<paragliderStamina>k__BackingField","System.Single");
        value=std::max(value,maximum>0.1f?maximum:current);
    } catch(...) {}
    original_mount_stamina(self,value,method);
}
void __fastcall PetStaminaDetour(ManagedObject* self,float value,Method method) {
    CallbackLease lease;
    if(pet_stamina_hook.MatchesMethod(method) && api->IsGameThread() && self) try {
        const float current=Read<float>(self,"<paragliderStamina>k__BackingField","System.Single");
        if(value>pet_max_stamina && value<100000.f) pet_max_stamina=value;
        if(current>pet_max_stamina && current<100000.f) pet_max_stamina=current;
        if(prevent_dodge_cooldown.load()) value=std::max(value,std::max(current,pet_max_stamina));
    } catch(...) {}
    original_pet_stamina(self,value,method);
}
void __fastcall DodgeDetour(ManagedObject* entity, std::int32_t state, Method method) {
    CallbackLease lease;
    if (!dodge_hook.MatchesMethod(method) || !prevent_dodge_cooldown.load()) original_dodge(entity,state,method);
}
void EnableSprint() {
    std::string error;
    if (!dodge_hook.Installed()) {
        dodge_method=M("mount.dodge");
        if (!dodge_hook.Install(*api,dodge_method,reinterpret_cast<void*>(&DodgeDetour),reinterpret_cast<void**>(&original_dodge),error)) Fail(error);
    }
    if(!mount_stamina_hook.Installed()) {
        mount_stamina_method=M("mount.stamina");
        if(!mount_stamina_hook.Install(*api,mount_stamina_method,reinterpret_cast<void*>(&MountStaminaDetour),reinterpret_cast<void**>(&original_mount_stamina),error)) Fail(error);
    }
    if(!pet_stamina_hook.Installed()) {
        pet_stamina_method=M("pet.stamina");
        if(!pet_stamina_hook.Install(*api,pet_stamina_method,reinterpret_cast<void*>(&PetStaminaDetour),reinterpret_cast<void**>(&original_pet_stamina),error)) Fail(error);
    }
    prevent_dodge_cooldown=true;
}

struct SetterHandle { std::uint64_t data[2]; };
using Fade3 = SetterHandle*(__fastcall*)(SetterHandle*,ManagedObject*,float,int,Method);
using Fade4 = SetterHandle*(__fastcall*)(SetterHandle*,ManagedObject*,float,int,int,Method);
Fade3 original_fade3{}; Fade4 original_fade4{}; MethodHook fade3_hook,fade4_hook; Method fade3_method{},fade4_method{};
std::atomic<bool> prevent_fade{};
SetterHandle* __fastcall Fade3Detour(SetterHandle* out,ManagedObject* renderer,float fade,int layer,Method method) {
    CallbackLease lease; if(fade3_hook.MatchesMethod(method) && prevent_fade && fade<1.f && (layer==9 || layer==23)) fade=1.f;
    return original_fade3(out,renderer,fade,layer,method);
}
SetterHandle* __fastcall Fade4Detour(SetterHandle* out,ManagedObject* renderer,float fade,int layer,int index,Method method) {
    CallbackLease lease; if(fade4_hook.MatchesMethod(method) && prevent_fade && fade<1.f && (layer==9 || layer==23)) fade=1.f;
    return original_fade4(out,renderer,fade,layer,index,method);
}
void EnableNoFade() {
    // Original 0x180015dc0/0x180015e20 disassembly confirms hidden 16-byte
    // result pointer, fade in xmm2, layer in r9d, and unchanged return handle.
    for (auto key : {"fade3","fade4"}) {
        auto* klass=api->class_from_type(api->method_get_return_type(M(key))); std::uint32_t align{};
        Require(api->class_is_valuetype(klass) && api->class_value_size(klass,&align)==sizeof(SetterHandle),"AZSetFade return ABI is incompatible");
    }
    std::string error;
    if (!fade3_hook.Installed()) {
        fade3_method=M("fade3");
        if (!fade3_hook.Install(*api,fade3_method,reinterpret_cast<void*>(&Fade3Detour),reinterpret_cast<void**>(&original_fade3),error)) Fail(error);
    }
    if (!fade4_hook.Installed()) {
        fade4_method=M("fade4");
        if (!fade4_hook.Install(*api,fade4_method,reinterpret_cast<void*>(&Fade4Detour),reinterpret_cast<void**>(&original_fade4),error)) Fail(error);
    }
    prevent_fade=true;
}

Root ui_camera,ui_hud; int previous_mask{}; bool hud_hidden{};
void RestoreUi() {
    if (UnityAlive(ui_camera.Get())) Call("camera.mask",ui_camera.Get(),{&previous_mask});
    ui_camera.Reset();
    if (hud_hidden && ui_hud.Get()) {bool yes=true;auto* reason=api->string_new("KiboHideUI");Call("hud.visible",ui_hud.Get(),{&yes,reason});}
    hud_hidden=false;ui_hud.Reset();
}
void ApplyUi() {
    Root camera(Call("ui.camera")); Require(camera.Get()!=nullptr,"UI camera is unavailable");
    if (ui_camera.Get()!=camera.Get()) { RestoreUi(); previous_mask=Value<int>("camera.getMask",camera.Get()); ui_camera.Reset(camera.Get()); }
    int none{}; Call("camera.mask",camera.Get(),{&none});
    Root hud(Call("world.hud"));
    if(hud.Get()!=ui_hud.Get()) {
        if(hud_hidden && ui_hud.Get()) {bool yes=true;auto* reason=api->string_new("KiboHideUI");Call("hud.visible",ui_hud.Get(),{&yes,reason});}
        hud_hidden=false;ui_hud.Reset(hud.Get());
    }
    if (hud.Get() && !hud_hidden) { bool no=false; auto* reason=api->string_new("KiboHideUI"); Call("hud.visible",hud.Get(),{&no,reason}); hud_hidden=true; }
}

std::string uid_text{"123456789"};
struct Label { Root object; Method get{},set{}; std::string original,replacement,name; };
std::vector<Label> uid_labels;
std::set<std::string> known_uids;
std::atomic<bool> uid_override{};
bool uid_rewriting{}; // Only accessed after the Game-domain check.
using UidSetter=void(__fastcall*)(ManagedObject*,ManagedObject*,Method);
using UidEnable=void(__fastcall*)(ManagedObject*,Method);
UidSetter original_uid_tmp{},original_uid_internal{},original_uid_ui{};
UidEnable original_uid_tmp_enable{},original_uid_tmp_ui_enable{},original_uid_ui_enable{};
MethodHook uid_tmp_hook,uid_internal_hook,uid_ui_hook;
MethodHook uid_tmp_enable_hook,uid_tmp_ui_enable_hook,uid_ui_enable_hook;
Method uid_tmp_method{},uid_internal_method{},uid_ui_method{};
Method uid_tmp_enable_method{},uid_tmp_ui_enable_method{},uid_ui_enable_method{};
struct UidPass { bool before=uid_rewriting; UidPass(){uid_rewriting=true;} ~UidPass(){uid_rewriting=before;} };
bool UnityAlive(ManagedObject* object) { return object && Value<bool>("object.alive",nullptr,{object}); }
std::string ReplaceUid(std::string text, std::string_view object_name) {
    if(text.empty() || text.size()>256) return {};
    std::string lower=text, lower_name(object_name);
    for(auto& c:lower) c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for(auto& c:lower_name) c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto marker=lower.find("uid");
    if(marker==std::string::npos) marker=lower.find("id:");
    if(marker==std::string::npos) marker=lower.find("id\xef\xbc\x9a");
    if(marker==std::string::npos && lower_name.find("uid")==std::string::npos) {
        bool changed=false;
        for(const auto& known:known_uids) for(std::size_t at=0;(at=text.find(known,at))!=std::string::npos;) {
            const auto digit=[](char c){return c>='0' && c<='9';};
            if((at && digit(text[at-1])) || (at+known.size()<text.size() && digit(text[at+known.size()]))) {at+=known.size();continue;}
            text.replace(at,known.size(),uid_text);at+=uid_text.size();changed=true;
        }
        return changed?text:std::string{};
    }
    auto begin=text.find_first_of("0123456789",marker==std::string::npos?0:marker);
    if(begin==std::string::npos) return {};
    auto end=text.find_first_not_of("0123456789",begin);
    if(end==std::string::npos) end=text.size();
    if(end-begin<6) return {};
    const auto found=text.substr(begin,end-begin);
    if(found!=uid_text) known_uids.insert(found);
    text.replace(begin,end-begin,uid_text); return text;
}
void SaveUid(ManagedObject* object,Method get,Method set,const std::string& original,const std::string& replacement,
             const std::string& name) {
    auto previous=std::find_if(uid_labels.begin(),uid_labels.end(),[&](const Label& saved){return saved.object.Get()==object;});
    if(previous==uid_labels.end()) {
        Label saved;saved.object.Reset(object);saved.get=get;saved.set=set;saved.original=original;saved.replacement=replacement;saved.name=name;
        uid_labels.push_back(std::move(saved));
    } else {previous->original=original;previous->replacement=replacement;previous->name=name;}
}
bool HasUidDigits(std::string_view text) {
    if(text.size()>256) return false;
    unsigned digits{};
    for(char c:text) {
        digits=c>='0'&&c<='9'?digits+1:0;
        if(digits>=6) return true;
    }
    return false;
}
void DispatchUid(UidSetter original,const MethodHook& hook,ManagedObject* self,ManagedObject* value,Method method,bool tmp) {
    CallbackLease lease;
    if(!uid_override.load() || !api->IsGameThread() || uid_rewriting || !hook.MatchesMethod(method)) {original(self,value,method);return;}
    UidPass pass;Root replacement;
    try {
        if(self && value && api->string_length(value)<=256) {
            const auto incoming=api->String(value);
            auto text=incoming;
            auto previous=std::find_if(uid_labels.begin(),uid_labels.end(),[&](const Label& saved){return saved.object.Get()==self;});
            if(previous!=uid_labels.end() && text==previous->replacement) text=previous->original;
            std::string name;
            if(previous!=uid_labels.end()) name=previous->name;
            else if(HasUidDigits(text)) name=api->String(Call("object.name",self));
            const auto changed=ReplaceUid(text,name);
            if(!changed.empty()) {
                Method get{},set{};
                if(previous!=uid_labels.end()) {get=previous->get;set=previous->set;}
                else {
                    auto* klass=api->FindClass(tmp?"TMPro":"UnityEngine.UI",tmp?"TMP_Text":"Text");
                    get=Resolve(klass,"get_text",{},"System.String");set=Resolve(klass,"set_text",{"System.String"},"System.Void");
                }
                Require(get && set,"UID text accessors are unavailable");
                SaveUid(self,get,set,text,changed,name);
                if(changed!=incoming) {
                    replacement.Reset(api->string_new_len(changed.data(),static_cast<unsigned>(changed.size())));value=replacement.Get();
                }
            }
        }
    } catch(...) { /* Preserve the game's setter when conversion fails. */ }
    original(self,value,method);
}
void __fastcall UidTmpDetour(ManagedObject* self,ManagedObject* value,Method method) {DispatchUid(original_uid_tmp,uid_tmp_hook,self,value,method,true);}
void __fastcall UidInternalDetour(ManagedObject* self,ManagedObject* value,Method method) {DispatchUid(original_uid_internal,uid_internal_hook,self,value,method,true);}
void __fastcall UidUiDetour(ManagedObject* self,ManagedObject* value,Method method) {DispatchUid(original_uid_ui,uid_ui_hook,self,value,method,false);}
void ObserveUidLabel(ManagedObject* self,bool tmp) {
    UidPass pass;Root owner(self);
    if(!UnityAlive(owner.Get())) return;
    const auto get=M(tmp?"uid.tmpGet":"uid.uiGet"),set=M(tmp?"uid.tmp":"uid.ui");
    const auto incoming=api->String(Call(get,owner.Get()));
    if(!HasUidDigits(incoming)) return;
    auto text=incoming;
    const auto previous=std::find_if(uid_labels.begin(),uid_labels.end(),[&](const Label& saved){return saved.object.Get()==owner.Get();});
    if(previous!=uid_labels.end() && text==previous->replacement) text=previous->original;
    const auto name=api->String(Call("object.name",owner.Get()));
    const auto replacement=ReplaceUid(text,name);
    if(replacement.empty()) return;
    SaveUid(owner.Get(),get,set,text,replacement,name);
    if(incoming!=replacement) {
        Root value(api->string_new_len(replacement.data(),static_cast<unsigned>(replacement.size())));
        Call(set,owner.Get(),{value.Get()});
    }
}
void DispatchUidEnable(UidEnable original,const MethodHook& hook,ManagedObject* self,Method method,bool tmp) {
    CallbackLease lease;
    original(self,method);
    // Serialized/cloned text can become visible without ever calling set_text.
    // Inspect that component on activation, without enumerating the scene.
    if(!uid_override.load() || !api->IsGameThread() || uid_rewriting || !hook.MatchesMethod(method)) return;
    try { if(self) ObserveUidLabel(self,tmp); } catch(...) { /* Keep the original activation successful. */ }
}
void __fastcall UidTmpEnableDetour(ManagedObject* self,Method method) {DispatchUidEnable(original_uid_tmp_enable,uid_tmp_enable_hook,self,method,true);}
void __fastcall UidTmpUiEnableDetour(ManagedObject* self,Method method) {DispatchUidEnable(original_uid_tmp_ui_enable,uid_tmp_ui_enable_hook,self,method,true);}
void __fastcall UidUiEnableDetour(ManagedObject* self,Method method) {DispatchUidEnable(original_uid_ui_enable,uid_ui_enable_hook,self,method,false);}
void EnableUid() {
    struct Entry {const char* key;MethodHook* hook;void* detour;UidSetter* original;Method* method;};
    const Entry entries[]{
        {"uid.tmp",&uid_tmp_hook,reinterpret_cast<void*>(&UidTmpDetour),&original_uid_tmp,&uid_tmp_method},
        {"uid.internal",&uid_internal_hook,reinterpret_cast<void*>(&UidInternalDetour),&original_uid_internal,&uid_internal_method},
        {"uid.ui",&uid_ui_hook,reinterpret_cast<void*>(&UidUiDetour),&original_uid_ui,&uid_ui_method}};
    for(const auto& entry:entries) if(!entry.hook->Installed()) {
        std::string error;*entry.method=M(entry.key);
        if(!entry.hook->Install(*api,*entry.method,entry.detour,reinterpret_cast<void**>(entry.original),error)) Fail(error);
    }
    struct EnableEntry {const char* key;MethodHook* hook;void* detour;UidEnable* original;Method* method;};
    const EnableEntry activations[]{
        {"uid.tmpEnable",&uid_tmp_enable_hook,reinterpret_cast<void*>(&UidTmpEnableDetour),&original_uid_tmp_enable,&uid_tmp_enable_method},
        {"uid.tmpUiEnable",&uid_tmp_ui_enable_hook,reinterpret_cast<void*>(&UidTmpUiEnableDetour),&original_uid_tmp_ui_enable,&uid_tmp_ui_enable_method},
        {"uid.uiEnable",&uid_ui_enable_hook,reinterpret_cast<void*>(&UidUiEnableDetour),&original_uid_ui_enable,&uid_ui_enable_method}};
    for(const auto& entry:activations) if(!entry.hook->Installed()) {
        std::string error;*entry.method=M(entry.key);
        if(!entry.hook->Install(*api,*entry.method,entry.detour,reinterpret_cast<void**>(entry.original),error)) Fail(error);
    }
    uid_override=true;
}
void RestoreUid() {
    uid_override=false;UidPass pass;
    for(auto& label:uid_labels) if(UnityAlive(label.object.Get())) {
        // Do not overwrite a label which the game has since repurposed.
        if(api->String(Call(label.get,label.object.Get()))==label.replacement) {
            auto* original=api->string_new_len(label.original.data(),static_cast<unsigned>(label.original.size()));
            Call(label.set,label.object.Get(),{original});
        }
    }
    uid_labels.clear();known_uids.clear();
}
void ApplyUid() {
    // Bootstrap existing (including inactive) labels once when enabling. Later
    // labels are discovered by the text setters, never a periodic global scan.
    UidPass pass;
    for(auto name:{"TMP_Text","Text"}) {
        auto* klass=api->FindClass(name==std::string_view("Text")?"UnityEngine.UI":"TMPro",name);
        Require(klass!=nullptr,"UI text metadata is unavailable");
        auto* type=api->type_get_object(api->class_get_type(klass)); bool inactive=true;
        Root objects(Call("object.find",nullptr,{type,&inactive}));
        if(!objects.Get()) continue;
        auto get=Resolve(klass,"get_text",{},"System.String");
        auto set=Resolve(klass,"set_text",{"System.String"},"System.Void");
        Require(get && set,"UI text accessors are unavailable");
        for(std::size_t i=0;i<api->ArrayLength(objects.Get());++i) {
            std::string error; auto* object=api->ArrayElement(objects.Get(),i,error); if(!error.empty()) Fail(error);
            if(!UnityAlive(object)) continue;
            auto previous=std::find_if(uid_labels.begin(),uid_labels.end(),[&](const Label& saved){return saved.object.Get()==object;});
            const auto incoming=api->String(Call(get,object));
            auto text=incoming;
            if(previous!=uid_labels.end() && text==previous->replacement) text=previous->original;
            const auto object_name=api->String(Call("object.name",object));
            auto replacement=ReplaceUid(text,object_name);
            if(replacement.empty()) continue;
            SaveUid(object,get,set,text,replacement,object_name);
            if(incoming!=replacement) {
                auto* value=api->string_new_len(replacement.data(),static_cast<unsigned>(replacement.size()));
                Call(set,object,{value});
            }
        }
    }
    std::erase_if(uid_labels,[](const Label& saved){return !UnityAlive(saved.object.Get());});
}
void RefreshUidLabels() {
    UidPass pass;
    for(auto it=uid_labels.begin();it!=uid_labels.end();) {
        auto* object=it->object.Get();
        if(!UnityAlive(object)) {it=uid_labels.erase(it);continue;}
        const auto incoming=api->String(Call(it->get,object));
        auto text=incoming==it->replacement?it->original:incoming;
        auto replacement=ReplaceUid(text,it->name);
        if(replacement.empty()) {it=uid_labels.erase(it);continue;}
        it->original=std::move(text);it->replacement=std::move(replacement);
        // Avoid invalidating TMP geometry/layout for an unchanged override.
        if(incoming!=it->replacement) {
            auto* value=api->string_new_len(it->replacement.data(),static_cast<unsigned>(it->replacement.size()));
            Call(it->set,object,{value});
        }
        ++it;
    }
}

bool esp_hp{},esp_toughness{},esp_shiny{};
bool esp_chests{},esp_teleport{};
struct MapMark { Vec3 position; int group{}; std::string label; int id{}; bool complete{},active{true}; int extra_id{}; };
std::vector<MapMark> map_marks; int map_world{}; ULONGLONG next_map{};
std::map<int,std::set<int>> collect_visited;int collect_group{};bool collect_available{true};std::string collect_keyword;
struct CollectionExtras {
    int world{};
    std::vector<CollectionExtra> records;
    CollectionExtraValidator validate{};
} collection_extras;
bool SameCreature(const MapMark& mark, const CollectionExtra& extra) {
    if(mark.group!=5) return false;
    if(mark.id==extra.id) return true;
    const double x=mark.position.x-extra.x,y=mark.position.y-extra.y,z=mark.position.z-extra.z;
    return x*x+y*y+z*z<64.0;
}
void MergeCollectionExtras(std::vector<MapMark>& candidates,int world) {
    if(collection_extras.world!=world) return;
    auto& visited=collect_visited[world];
    for(const auto& extra:collection_extras.records) {
        if(collect_available&&!extra.available) continue;
        const auto match=std::find_if(candidates.begin(),candidates.end(),[&](const MapMark& mark){return SameCreature(mark,extra);});
        if(match!=candidates.end()) {
            if(visited.contains(match->id)||visited.contains(extra.id)) {visited.insert(match->id);visited.insert(extra.id);}
            if(!match->extra_id) match->extra_id=extra.id;
            if(!extra.name.empty()) match->label=extra.name;
            continue;
        }
        candidates.push_back({{static_cast<float>(extra.x),static_cast<float>(extra.y),static_cast<float>(extra.z)},
            5,extra.name,extra.id,false,extra.available,extra.id});
    }
}
bool bounds_available{};
Root renderer_type;
struct RenderedEntity {
    Root owner,relative,components;
    std::vector<Root> renderers,pending;
    std::size_t component_index{},component_count{};
    ULONGLONG refresh{},seen{};
    bool collecting{};
};
std::map<int, RenderedEntity> rendered_entities;
int renderer_refresh_cursor{};
void RefreshRendererCaches(ULONGLONG now) {
    // List membership is much more expensive than reading existing bounds.
    // Share both hierarchy calls and managed array reads across this ESP pass.
    unsigned scans=4,elements=64;
    auto next=rendered_entities.upper_bound(renderer_refresh_cursor);
    for(std::size_t visited=0;visited<rendered_entities.size() && elements;++visited) {
        if(next==rendered_entities.end()) next=rendered_entities.begin();
        if(next==rendered_entities.end()) break;
        auto current=next++;auto& cached=current->second;
        if(!cached.collecting && (now<cached.refresh || !scans)) continue;
        renderer_refresh_cursor=current->first;
        try {
            if(!cached.collecting) {
                --scans;
                if(!cached.owner.Get() || !cached.relative.Get()) continue;
                Root transform(Call("relative.raw",cached.relative.Get()));
                if(!UnityAlive(transform.Get())) {cached.renderers.clear();cached.refresh=now+1000;continue;}
                if(!renderer_type.Get()) {
                    auto* klass=api->FindClass("UnityEngine","Renderer");
                    Require(klass!=nullptr,"Renderer metadata is unavailable");
                    renderer_type.Reset(api->type_get_object(api->class_get_type(klass)));
                }
                bool inactive=false;
                cached.components.Reset(Call("component.children",transform.Get(),{renderer_type.Get(),&inactive}));
                cached.component_count=api->ArrayLength(cached.components.Get());
                Require(cached.component_count<=512,"Entity renderer count is invalid");
                cached.component_index=0;cached.pending.clear();cached.collecting=true;
            }
            const auto take=std::min<std::size_t>({16,elements,cached.component_count-cached.component_index});
            for(std::size_t i=0;i<take;++i) {
                --elements;
                std::string error;auto* component=api->ArrayElement(cached.components.Get(),cached.component_index,error);
                if(!error.empty()) Fail(error);
                ++cached.component_index;
                if(UnityAlive(component)) cached.pending.emplace_back(component);
            }
            if(cached.component_index==cached.component_count) {
                cached.renderers=std::move(cached.pending);cached.components.Reset();cached.collecting=false;
                cached.refresh=now+1000;
            }
        } catch(...) {
            // Keep the previous valid list on a transient discovery failure.
            cached.components.Reset();cached.pending.clear();cached.collecting=false;cached.refresh=now+1000;
            throw;
        }
    }
}
bool EntityBounds(ManagedObject* data, ManagedObject* relative, Vec3& low, Vec3& high) {
    const auto now=GetTickCount64();
    const int id=Value<int>("data.id",data);
    if(id<=0) return false;
    auto& cached=rendered_entities[id];
    if(cached.owner.Get()!=data || cached.relative.Get()!=relative) {
        // Never display a previous owner's boxes while waiting for our turn.
        cached=RenderedEntity{};cached.owner.Reset(data);cached.relative.Reset(relative);
    }
    cached.seen=now;
    bool found=false;
    for(auto it=cached.renderers.begin();it!=cached.renderers.end();) {
        auto* renderer=it->Get();
        if(!UnityAlive(renderer)) {cached.refresh=0;it=cached.renderers.erase(it);continue;}
        ++it;
        if(!Value<bool>("renderer.enabled",renderer)) continue;
        Root bounds(Call("renderer.bounds",renderer));
        if(!bounds.Get()) continue;
        const auto a=Value<Vec3>("bounds.min",bounds.Get()),b=Value<Vec3>("bounds.max",bounds.Get());
        if(!esp::ValidBounds(a,b)) continue;
        if(!found) {low=a;high=b;found=true;}
        else {
            low={std::min(low.x,a.x),std::min(low.y,a.y),std::min(low.z,a.z)};
            high={std::max(high.x,b.x),std::max(high.y,b.y),std::max(high.z,b.z)};
        }
    }
    return found;
}
std::string MapObjectName(int spawner,int id,std::string_view fallback) {
    if(spawner>0 && methods["spawner.row"] && methods["spawner.name"] && methods["lang.value"]) {
        try {
            bool print_error=false;
            Root row(Call("spawner.row",nullptr,{&spawner,&print_error}));
            if(row.Get()) {
                Root localized(Call("spawner.name",row.Get()));
                if(localized.Get()) {
                    auto name=api->String(Call("lang.value",localized.Get()));
                    if(!name.empty()) return name+" #"+std::to_string(id);
                }
            }
        } catch(const std::exception&) { /* A missing table row retains its type and instance ID. */ }
    }
    return std::string(fallback)+" #"+std::to_string(id);
}
void RefreshMap() {
    Root world(Call("world.instance")); Require(world.Get()!=nullptr,"World is unavailable");
    int city=Value<int>("world.id",world.Get());
    const auto now=GetTickCount64();
    if(city==map_world && now<next_map) return;
    if(city!=map_world && collection_extras.world!=city) collection_extras={};
    map_marks.clear();map_world=city; next_map=now+3000;
    Root service(Call("world.service"));
    auto* map=Ref(service.Get(),"map","Azur.Gameplay.World.Service.Map.MapService");
    Require(map!=nullptr,"World map service is unavailable");
    // Original 0x180132770 table and 0x1800099c0 category selection.
    // Resolve enum constants from metadata so client enum values are not assumed.
    const std::pair<const char*,int> types[]{
        {"ChestGold",1},{"ChestSilver",1},{"ChestIron",1},{"ChestWooden",1},{"Chest",1},
        {"PuzzleChestItem",1},{"ChestEnemies",1},{"Oculus",2},{"Wumi",2},{"GuideNavigator",2},
        {"PuzzleItem",2},{"RepairItem",2},{"PetPuzzleAttrItem",2},{"PetPuzzleTalkItem",2},{"Playable",2},
        {"Item",3},{"BreakableItem",3},{"PlayableBreakableItem",3},{"KiboEgg",4},
        {"AffixBoss",5},{"KiboArea",5},{"FixedEnemies",5},{"RandomEnemies",5},
        {"TransferPointSmall",6},{"TransferPointSecondary",6},{"STP",6},
        {"FishingPoint",7},{"WildBuffPoint",7},{"NestCoopPoint",7}};
    auto* enum_class=api->FindClass(AZ,"EWorldObjectType");
    Require(enum_class!=nullptr,"World object enum is unavailable");
    std::set<int> seen;
    std::vector<MapMark> found;
    for(const auto& [name,group]:types) {
        auto* field=api->FindField(enum_class,name,"Lens.Gameplay.Modules.Azur.EWorldObjectType",true);
        Require(field!=nullptr,"World object enum member is unavailable: "+std::string(name));
        int type{}; api->field_static_get_value(field,&type);
        Root list(Call("map.ids",map,{&city,&type})); if(!list.Get()) continue;
        auto* klass=api->object_get_class(list.Get());
        auto count=Resolve(klass,"get_Count",{},"System.Int32");
        auto item=Resolve(klass,"get_Item",{"System.Int32"},"System.Int32");
        Require(count && item,"Map object list metadata is incompatible");
        const int total=Value<int>(count,list.Get()); Require(total>=0 && total<=100000,"Map object count is invalid");
        for(int i=0;i<total;++i) {
            int id=Value<int>(item,list.Get(),{&i});
            if(id<=0 || !seen.insert(id).second) continue;
            const bool complete=group!=6 && Value<bool>("map.complete",map,{&id}),active=Value<bool>("map.active",map,{&id});
            Root row(Call("map.row",nullptr,{&id,&city}));Vec3 position{};int spawner{};
            if(row.Get() && Value<int>("map.rowId",row.Get())==id && Value<int>("map.city",row.Get())==city) {
                position=Value<Vec3>("map.position",row.Get());
                if(methods["map.spawner"]) spawner=Value<int>("map.spawner",row.Get());
            }
            else {
                Root dynamic(Call("map.dynamic",map,{&id}));if(!dynamic.Get()) continue;
                if(Read<int>(dynamic.Get(),"worldMapId","System.Int32")!=id || Read<int>(dynamic.Get(),"mapId","System.Int32")!=city) continue;
                position=Read<Vec3>(dynamic.Get(),"pos","UnityEngine.Vector3");
                spawner=Read<int>(dynamic.Get(),"spawnerId","System.Int32");
            }
            if(!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) continue;
            found.push_back({position,group,MapObjectName(spawner,id,name),id,complete,active});
        }
    }
    map_marks=std::move(found);
}
void CollectMapEsp(Display& frame,ManagedObject* camera,const Player& player) {
    RefreshMap(); const auto origin=Value<Vec3>("movement.position",player.movement);
    for(const auto& entry:map_marks) {
        if(entry.group!=6 && (entry.complete || !entry.active)) continue;
        if((entry.group<=2 && !esp_chests) || ((entry.group==3 || entry.group==4 || entry.group==7) && !esp_items) ||
            (entry.group==5 && !esp_monsters) || (entry.group==6 && !esp_teleport)) continue;
        auto position=entry.position; const float dx=position.x-origin.x,dy=position.y-origin.y,dz=position.z-origin.z;
        const float distance=std::sqrt(dx*dx+dy*dy+dz*dz); if(distance>esp_range) continue;
        auto screen=Value<Vec3>("camera.project",camera,{&position});
        if(screen.z<=0 || screen.x<0 || screen.y<0 || screen.x>frame.width || screen.y>frame.height) continue;
        Mark mark{screen.x,screen.y,screen.y+16,entry.group==6?IM_COL32(150,170,255,255):IM_COL32(245,205,100,255),{}};
        if(esp_names) mark.label=entry.label;
        if(esp_distance) {char text[40];std::snprintf(text,sizeof(text)," %.0f m",distance);mark.label+=text;}
        frame.marks.push_back(std::move(mark));if(frame.marks.size()>=768) break;
    }
}
float Numeric(ManagedObject* object,std::string_view getter) {
    auto method=Resolve(api->object_get_class(object),getter,{},"System.Single");
    if(method) return Value<float>(method,object);
    method=Resolve(api->object_get_class(object),getter,{},"Lens.Gameplay.Modules.BigWorld.MyFloat");
    Require(method!=nullptr,"Entity numeric property is unavailable: "+std::string(getter));
    auto value=Value<MyFloat>(method,object); return Value<float>("number.float",nullptr,{&value});
}
void AppendCollectionCreatures(std::vector<MapMark>& candidates) {
    Root list(Call("entities.monsters"));if(!list.Get()) return;
    auto* klass=api->object_get_class(list.Get());
    auto count=Resolve(klass,"get_Count",{},"System.Int32"),item=Resolve(klass,"get_Item",{"System.Int32"},"Lens.Gameplay.Modules.BigWorld.EntityHandle");
    Require(count && item,"Creature list metadata is unavailable");
    int size=Value<int>(count,list.Get());Require(size>=0 && size<=100000,"Creature count is invalid");
    for(int i=0;i<size;++i) {
        Root handle(Call(item,list.Get(),{&i}));if(!handle.Get() || !Value<bool>("handle.valid",handle.Get())) continue;
        auto* entity=Call("handle.entity",handle.Get());if(!entity) continue;
        auto* data=ReadEntityBaseData(*api,entity);if(!data) continue;
        auto* alive=Ref(data,"<aliveProperty>k__BackingField","Lens.Gameplay.Modules.BigWorld.AliveProperty");
        if(!alive || Numeric(alive,"get_hp")<=0) continue;
        const int id=Value<int>("data.id",data);if(id<=0) continue;
        auto* transform=Call("data.transform",data);if(!transform) continue;
        auto position=Value<Vec3>("relative.position",transform);
        auto name=api->String(Call("data.name",data));if(name.empty()) name=api->String(Call("relative.name",transform));
        candidates.push_back({position,5,std::move(name),-id,false,true});
    }
}
std::string Lower(std::string value) {for(auto& c:value)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));return value;}
std::string CollectNext() {
    std::string refresh_error;
    if(!game_snapshot::RefreshCollectionExtras(*api,refresh_error)) Fail(refresh_error.empty()?"Radar collection refresh failed":refresh_error);
    next_map=0;RefreshMap();std::vector<MapMark> candidates=map_marks;
    if(!collect_group || collect_group==5) AppendCollectionCreatures(candidates);
    if(!collect_group || collect_group==5) MergeCollectionExtras(candidates,map_world);
    const auto transfer_unlocks=!collect_group || collect_group==6 ?
        game_snapshot::ReadTransferUnlocks(*api,map_world) : std::map<int,bool>{};
    const auto player=PlayerNow();const auto origin=Value<Vec3>("movement.position",player.movement);
    const auto needle=Lower(collect_keyword);const MapMark* selected{};float nearest=std::numeric_limits<float>::infinity();
    for(const auto& entry:candidates) {
        if(collect_visited[map_world].contains(entry.id) || (collect_group && entry.group!=collect_group)) continue;
        if(entry.group==6) {
            const auto unlock=transfer_unlocks.find(entry.id);
            if(unlock==transfer_unlocks.end() || (collect_available && (unlock->second || !entry.active))) continue;
        } else if(collect_available && (entry.complete || !entry.active)) continue;
        if(!needle.empty() && Lower(entry.label).find(needle)==std::string::npos && std::to_string(entry.id).find(needle)==std::string::npos) continue;
        const float x=entry.position.x-origin.x,y=entry.position.y-origin.y,z=entry.position.z-origin.z;
        const float distance=x*x+y*y+z*z;
        if(std::isfinite(distance) && distance<nearest) {nearest=distance;selected=&entry;}
    }
    Require(selected!=nullptr,"No unvisited collection target matches the filters");
    auto target=selected->position;std::string error;
    if(selected->extra_id) {
        Require(collection_extras.world==map_world && collection_extras.validate,"Radar collection target generation is unavailable; scan again");
        double x{},y{},z{};
        if(!collection_extras.validate(selected->extra_id,map_world,x,y,z,error)) Fail(error.empty()?"Radar collection target expired; scan again":error);
        Require(std::isfinite(x)&&std::isfinite(y)&&std::isfinite(z),"Radar collection target coordinates are invalid");
        Root world(Call("world.instance"));
        Require(world.Get() && Value<int>("world.id",world.Get())==map_world,"The world changed while validating the radar collection target");
        target={static_cast<float>(x),static_cast<float>(y),static_cast<float>(z)};
    }
    if(!world_map::GroundTeleport(target.x,target.y,target.z,true,200,error)) Fail(error);
    collect_visited[map_world].insert(selected->id);
    if(selected->extra_id) collect_visited[map_world].insert(selected->extra_id);
    return selected->label+" ("+std::to_string(selected->id)+")";
}
void CollectEsp(Display& frame,ManagedObject* camera,const Player& player,std::string_view list_key,unsigned color) {
    Root list(Call(list_key)); if(!list.Get()) return;
    auto* klass=api->object_get_class(list.Get());
    auto count=Resolve(klass,"get_Count",{},"System.Int32");
    auto item=Resolve(klass,"get_Item",{"System.Int32"},"Lens.Gameplay.Modules.BigWorld.EntityHandle");
    Require(count && item,"Entity list shape is incompatible");
    const auto origin=Value<Vec3>("movement.position",player.movement);
    int size=Value<int>(count,list.Get()); Require(size>=0 && size<=100000,"Entity count is invalid");
    for(int i=0;i<size && frame.marks.size()<512;++i) {
        Root handle(Call(item,list.Get(),{&i}));
        if(!handle.Get() || !Value<bool>("handle.valid",handle.Get())) continue;
        auto* entity=Call("handle.entity",handle.Get()); if(!entity || entity==player.entity) continue;
        auto* data=ReadEntityBaseData(*api,entity);if(!data) continue;
        auto* transform=Call("data.transform",data); if(!transform) continue;
        auto position=Value<Vec3>("relative.position",transform);
        const float dx=position.x-origin.x,dy=position.y-origin.y,dz=position.z-origin.z;
        const float distance=std::sqrt(dx*dx+dy*dy+dz*dz);
        if(!std::isfinite(distance) || distance>esp_range) continue;
        auto screen=Value<Vec3>("camera.project",camera,{&position});
        if(screen.z<=0 || screen.x<0 || screen.y<0 || screen.x>frame.width || screen.y>frame.height) continue;
        Mark mark{screen.x,screen.y,screen.y,color,{}};
        if(esp_boxes && bounds_available) {
            Vec3 low{},high{};
            if(EntityBounds(data,transform,low,high)) {
                mark.has_bounds=esp::ProjectBounds(low,high,[&](Vec3 point){return Value<Vec3>("camera.project",camera,{&point});},mark.bounds);
                if(mark.has_bounds) mark.top=mark.bounds.top;
            }
        }
        if(esp_names) {mark.label=api->String(Call("data.name",data));if(mark.label.empty()) mark.label=api->String(Call("relative.name",transform));}
        if(esp_distance) { char text[40];std::snprintf(text,sizeof(text)," %.0f m",distance);mark.label+=text; }
        if(list_key=="entities.monsters" && (esp_hp || esp_toughness || esp_shiny)) {
            auto* alive=Ref(data,"<aliveProperty>k__BackingField","Lens.Gameplay.Modules.BigWorld.AliveProperty");
            if(alive) {
                char text[80];
                if(esp_hp) { std::snprintf(text,sizeof(text)," HP %.0f",Numeric(alive,"get_hp"));mark.label+=text; }
                if(esp_toughness) { std::snprintf(text,sizeof(text)," W %.0f",Numeric(alive,"get_weaknessPoint"));mark.label+=text; }
            }
            if(esp_shiny) {
                auto flash=Resolve(api->object_get_class(data),"get_IsFlash",{},"System.Boolean");
                if(flash && Value<bool>(flash,data)) { mark.label+=" *";mark.color=IM_COL32(255,210,70,255); }
            }
        }
        frame.marks.push_back(std::move(mark));
    }
}
void ApplyEsp() {
    Root camera(Call("camera.main")); Require(camera.Get()!=nullptr,"Main camera is unavailable");
    auto player=PlayerNow(); Display frame;
    frame.width=static_cast<float>(Value<int>("camera.width",camera.Get()));
    frame.height=static_cast<float>(Value<int>("camera.height",camera.Get()));
    frame.lines=esp_lines; frame.boxes=esp_boxes;
    if(esp_monsters) CollectEsp(frame,camera.Get(),player,"entities.monsters",IM_COL32(255,105,105,255));
    if(esp_items) CollectEsp(frame,camera.Get(),player,"entities.items",IM_COL32(100,220,190,255));
    if(esp_chests || esp_items || esp_teleport) CollectMapEsp(frame,camera.Get(),player);
    const auto now=GetTickCount64();
    std::erase_if(rendered_entities,[&](const auto& entry){return now-entry.second.seen>2000 || !entry.second.owner.Get();});
    if(esp_boxes && bounds_available) RefreshRendererCaches(now);
    std::scoped_lock lock(display_mutex); display=std::move(frame);
}

void PublishReason(std::string_view key,std::string error) { std::scoped_lock lock(display_mutex); reasons[std::string(key)]=std::move(error); }
std::string HookCoverage(std::string_view key) {
    const auto failed=[](std::initializer_list<const MethodHook*> hooks) {
        for(auto* hook:hooks) if(!hook->Healthy()) {
            auto reason=hook->CoverageError();return reason.empty()?std::string("Movement hot-update dispatch coverage was lost"):reason;
        }
        return std::string{};
    };
    if(key=="fov"||key=="fovValue") return failed({&fov_hook});
    if(key=="infiniteSprint") return failed({&dodge_hook,&mount_stamina_hook,&pet_stamina_hook});
    if(key=="noFade") return failed({&fade3_hook,&fade4_hook});
    if(key=="customUid"||key=="customUidText") return failed({&uid_tmp_hook,&uid_internal_hook,&uid_ui_hook,
        &uid_tmp_enable_hook,&uid_tmp_ui_enable_hook,&uid_ui_enable_hook});
    return {};
}
template<class F> bool Guard(std::string_view key,std::string& error,F&& body) {
    try { Game(); body(); error.clear(); PublishReason(key,{}); return true; }
    catch(const std::exception& e) { error=e.what(); PublishReason(key,error);return false; }
    catch(...) { error="Native movement operation failed"; PublishReason(key,error);return false; }
}
}

namespace {
void BindRuntimeMetadata() {
    Bind("controlling",BW,"EntityManager","get_ControllingEntity",{},"Lens.Gameplay.Modules.BigWorld.EntityHandle",true);
    Bind("handle.entity",BW,"EntityHandle","get_entity",{},"Lens.Gameplay.Modules.BigWorld.Entity");
    Bind("handle.valid",BW,"EntityHandle","IsValid",{},"System.Boolean");
    Bind("entity.movement",BW,"AliveEntity","get_characterMovement",{},"Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement");
    Bind("movement.position",MW,"CharacterMovement","get_position",{},"UnityEngine.Vector3");
    Bind("movement.setPosition",MW,"CharacterMovement","SetPosition",{"UnityEngine.Vector3","System.Boolean"},"System.Void");
    Bind("movement.velocity",MW,"CharacterMovement","set_velocity",{"UnityEngine.Vector3"},"System.Void");
    Bind("movement.clear",MW,"CharacterMovement","ClearAccumulatedForces",{},"System.Void");
    Bind("movement.getInterpolation",MW,"CharacterMovement","get_interpolation",{},"UnityEngine.RigidbodyInterpolation");
    Bind("movement.interpolation",MW,"CharacterMovement","set_interpolation",{"UnityEngine.RigidbodyInterpolation"},"System.Void");
    Bind("movement.getGround",MW,"CharacterMovement","get_constrainToGround",{},"System.Boolean");
    Bind("movement.ground",MW,"CharacterMovement","set_constrainToGround",{"System.Boolean"},"System.Void");
    Bind("movement.getCollision",MW,"CharacterMovement","get_detectCollisions",{},"System.Boolean");
    Bind("movement.collision",MW,"CharacterMovement","set_detectCollisions",{"System.Boolean"},"System.Void");
    Bind("character.getEnable",BW,"CharacterControlProperty","get_enableMovement",{},"System.Boolean");
    Bind("character.enable",BW,"CharacterControlProperty","EnableMovement",{"System.Boolean"},"System.Void");
    Bind("character.getGravity",BW,"CharacterControlProperty","get_applyGravity",{},"System.Boolean");
    Bind("character.gravity",BW,"CharacterControlProperty","EnableGravity",{"System.Boolean"},"System.Void");
    Bind("control.gravity",BW,"ControlProperty","SetCanUseGravity",{"System.Boolean"},"System.Void");
    Bind("data.getCollision",BW,"BaseData","get_CanBeCollisionChecked",{},"System.Boolean");
    Bind("data.collision",BW,"BaseData","SetCanBeCollisionChecked",{"System.Boolean"},"System.Void");
    Bind("data.position",BW,"BaseData","SetPosition",{"UnityEngine.Vector3"},"System.Void");
    Bind("data.id",BW,"BaseData","get_entityId",{},"System.Int32");
    Bind("data.name",BW,"BaseData","get_configName",{},"System.String");
    Bind("world.position",AZ,"AzurWorld","get_positionMgr",{},"Azur.Gameplay.PlayerModule.PositionManager",true);
    Bind("position.set",PM,"PositionManager","Set",{"Azur.Gameplay.PlayerModule.EPosLedgerSource","UnityEngine.Vector3"},"System.Void");
    Bind("teleport.sample",BW,"NavMeshManager","SamplePosition",{"UnityEngine.Vector3","UnityEngine.Vector3&","System.Single","System.Int32"},"System.Boolean",true);
    Bind("teleport.vertical",BW,"NavMeshManager","VerticalSamplePosition",{"UnityEngine.Vector3","UnityEngine.Vector3&","System.Int32","System.Int32","System.Single"},"System.Boolean",true);
    Bind("speed.data",BW,"AliveProperty","GetBattlePropertyData",{"System.Int32"},"Lens.Gameplay.Modules.BigWorld.BattlePropertyData");
    Bind("speed.add",BW,"AliveProperty","AddBattlePropertyForceValue",{"System.Int32","System.Single"},"System.Int32");
    Bind("speed.remove",BW,"AliveProperty","RemoveBattlePropertyForceValue",{"System.Int32","System.Int32"},"System.Void");
    Bind("camera.main","UnityEngine","Camera","get_main",{},"UnityEngine.Camera",true);
    Bind("component.transform","UnityEngine","Component","get_transform",{},"UnityEngine.Transform");
    Bind("transform.forward","UnityEngine","Transform","get_forward",{},"UnityEngine.Vector3");
    Bind("transform.right","UnityEngine","Transform","get_right",{},"UnityEngine.Vector3");
    Bind("camera.getFov","UnityEngine","Camera","get_fieldOfView",{},"System.Single");
    Bind("camera.fov","UnityEngine","Camera","set_fieldOfView",{"System.Single"},"System.Void");
    Bind("camera.physical","UnityEngine","Camera","get_usePhysicalProperties",{},"System.Boolean");
    Bind("camera.sensor","UnityEngine","Camera","get_sensorSize",{},"UnityEngine.Vector2");
    Bind("camera.getFocal","UnityEngine","Camera","get_focalLength",{},"System.Single");
    Bind("camera.focal","UnityEngine","Camera","set_focalLength",{"System.Single"},"System.Void");
    Bind("fps.get","UnityEngine","Application","get_targetFrameRate",{},"System.Int32",true);
    Bind("fps.set","UnityEngine","Application","set_targetFrameRate",{"System.Int32"},"System.Void",true);
    Bind("vsync.get","UnityEngine","QualitySettings","get_vSyncCount",{},"System.Int32",true);
    Bind("vsync.set","UnityEngine","QualitySettings","set_vSyncCount",{"System.Int32"},"System.Void",true);
    Bind("time.add",BW,"TimeScaleManager","SetGlobalTimeScaleForever",{"System.Single","Lens.Gameplay.Modules.BigWorld.TimeScalePriority","Lens.Gameplay.Modules.BigWorld.ECampTypeFilter","Lens.Gameplay.Modules.BigWorld.EEntityTypeFilter","System.Boolean","System.Action"},"System.Int32",true);
    Bind("time.remove",BW,"TimeScaleManager","RemoveGlobalTimeScale",{"System.Int32"},"System.Void",true);
    Bind("skill.slot",BW,"SkillProperty","GetSkillBySlot",{"System.Int32"},"@ref");
    Bind("cooldown.getCharge",BW,"CoolDown","get_currentChargeCount",{},"System.Int32");
    Bind("cooldown.charge",BW,"CoolDown","set_currentChargeCount",{"System.Int32"},"System.Void");
    Bind("cooldown.time",BW,"CoolDown","SetCurrentCoolTime",{"Lens.Gameplay.Modules.BigWorld.MyFloat"},"System.Void");
    Bind("cooldown.notify",BW,"CoolDown","NotifySkillCooldownChanged",{},"System.Void");
    Bind("mount.stamina",BW,"MountData","SetParagliderStamina",{"System.Single"},"System.Void");
    Bind("pet.stamina",BW,"PetData","SetParagliderStamina",{"System.Single"},"System.Void");
    Bind("mount.dodge",BW,"MountControlUtility","SetDodgeCoolDown",{"Lens.Gameplay.Modules.BigWorld.EntityHandle","Lens.Gameplay.Modules.BigWorld.EFsmStateType"},"System.Void",true);
    auto* fade_class=api->FindClass("Lens.Gameplay.Managers","RendererSetterExtension");
    if(!initialized || !methods["fade3"]) methods["fade3"]=Resolve(fade_class,"AZSetFade",{"UnityEngine.Renderer","System.Single","Lens.Gameplay.Managers.ERenderLayer"},"@value",true);
    if(!initialized || !methods["fade4"]) methods["fade4"]=Resolve(fade_class,"AZSetFade",{"UnityEngine.Renderer","System.Single","Lens.Gameplay.Managers.ERenderLayer","System.Int32"},"@value",true);
    Bind("ui.camera","Lens.Framework.Managers","CameraManager","get_uiCamera",{},"UnityEngine.Camera",true);
    Bind("camera.getMask","UnityEngine","Camera","get_cullingMask",{},"System.Int32");
    Bind("camera.mask","UnityEngine","Camera","set_cullingMask",{"System.Int32"},"System.Void");
    Bind("world.hud",AZ,"AzurWorld","get_HUDMgr",{},"@ref",true);
    auto* hud_class=api->FindClass("Lens.Gameplay.Modules.Azur.WorldHud","WorldHudManager");
    if(!initialized || !methods["hud.visible"]) methods["hud.visible"]=Resolve(hud_class,"SetAllVisible",{"System.Boolean","System.String"},"System.Void");
    Bind("object.alive","UnityEngine","Object","op_Implicit",{"UnityEngine.Object"},"System.Boolean",true);
    Bind("object.name","UnityEngine","Object","get_name",{},"System.String");
    Bind("object.find","UnityEngine","Object","FindObjectsOfType",{"System.Type","System.Boolean"},"UnityEngine.Object[]",true);
    Bind("uid.tmp","TMPro","TMP_Text","set_text",{"System.String"},"System.Void");
    Bind("uid.internal","TMPro","TMP_Text","SetTextInternal",{"System.String"},"System.Void");
    Bind("uid.ui","UnityEngine.UI","Text","set_text",{"System.String"},"System.Void");
    Bind("uid.tmpGet","TMPro","TMP_Text","get_text",{},"System.String");
    Bind("uid.uiGet","UnityEngine.UI","Text","get_text",{},"System.String");
    Bind("uid.tmpEnable","TMPro","TextMeshPro","OnEnable",{},"System.Void");
    Bind("uid.tmpUiEnable","TMPro","TextMeshProUGUI","OnEnable",{},"System.Void");
    Bind("uid.uiEnable","UnityEngine.UI","Text","OnEnable",{},"System.Void");
    Bind("data.transform",BW,"BaseData","get_transform",{},"Lens.Gameplay.Modules.BigWorld.RelativeTransform");
    Bind("relative.position",BW,"RelativeTransform","get_worldPosition",{},"UnityEngine.Vector3");
    Bind("relative.name",BW,"RelativeTransform","get_name",{},"System.String");
    Bind("relative.raw",BW,"RelativeTransform","GetRawTransform",{},"UnityEngine.Transform");
    Bind("component.children","UnityEngine","Component","GetComponentsInChildren",{"System.Type","System.Boolean"},"UnityEngine.Component[]");
    Bind("renderer.bounds","UnityEngine","Renderer","get_bounds",{},"UnityEngine.Bounds");
    Bind("renderer.enabled","UnityEngine","Renderer","get_enabled",{},"System.Boolean");
    Bind("bounds.min","UnityEngine","Bounds","get_min",{},"UnityEngine.Vector3");
    Bind("bounds.max","UnityEngine","Bounds","get_max",{},"UnityEngine.Vector3");
    Bind("camera.project","UnityEngine","Camera","WorldToScreenPoint",{"UnityEngine.Vector3"},"UnityEngine.Vector3");
    Bind("camera.width","UnityEngine","Camera","get_pixelWidth",{},"System.Int32");
    Bind("camera.height","UnityEngine","Camera","get_pixelHeight",{},"System.Int32");
    Bind("entities.monsters",BW,"EntityManager","GetAllMonsters",{},"@ref",true);
    Bind("entities.items",BW,"EntityManager","GetAllItems",{},"@ref",true);
    Bind("number.float",BW,"MyFloat","op_Implicit",{"Lens.Gameplay.Modules.BigWorld.MyFloat"},"System.Single",true);
    Bind("world.instance",AZ,"AzurWorld","get_Instance",{},"Lens.Gameplay.Modules.Azur.AzurWorld",true);
    Bind("world.id",AZ,"AzurWorld","get_CurWorldId",{},"System.Int32");
    Bind("world.service",AZ,"AzurWorld","get_service",{},"Azur.Gameplay.World.Service.SceneService",true);
    Bind("map.ids","Azur.Gameplay.World.Service.Map","MapService","GetObjectsIdByType",{"System.Int32","Lens.Gameplay.Modules.Azur.EWorldObjectType"},"@ref");
    Bind("map.complete","Azur.Gameplay.World.Service.Map","MapService","IsObjectComplete",{"System.Int32"},"System.Boolean");
    Bind("map.active","Azur.Gameplay.World.Service.Map","MapService","IsObjectActive",{"System.Int32"},"System.Boolean");
    Bind("map.row","Azur.Gameplay.Table","TDWorldmapTable","GetData",{"System.Int32","System.Int32"},"Azur.Gameplay.Table.TDWorldmap",true);
    Bind("map.position","Azur.Gameplay.Table","TDWorldmap","get_Position",{},"UnityEngine.Vector3");
    Bind("map.rowId","Azur.Gameplay.Table","TDWorldmap","get_id",{},"System.Int32");
    Bind("map.city","Azur.Gameplay.Table","TDWorldmap","get_cityId",{},"System.Int32");
    Bind("map.spawner","Azur.Gameplay.Table","TDWorldmap","get_spawnerId",{},"System.Int32");
    Bind("spawner.row","Azur.Gameplay.Table","TDWorldSpawnerTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDWorldSpawner",true);
    Bind("spawner.name","Azur.Gameplay.Table","TDWorldSpawner","get_name",{},"Lens.Gameplay.Modules.BigWorld.Config.LangString");
    Bind("lang.value","Lens.Gameplay.Modules.BigWorld.Config","LangString","get_value",{},"System.String");
    Bind("map.dynamic","Azur.Gameplay.World.Service.Map","MapService","GetDynamicData",{"System.Int32"},"Azur.Gameplay.Table.WorldMapObjCfgData");
    {
        std::scoped_lock lock(display_mutex);
        const auto group=[&](std::initializer_list<const char*> keys,std::initializer_list<const char*> required) {
            std::string missing;
            for(auto name:required) if(!methods[name]) {if(!missing.empty()) missing+=", "; missing+=name;}
            for(auto key:keys) {
                capabilities[key]=missing.empty();
                if(!missing.empty()) reasons[key]="Incompatible metadata: "+missing;
                else if(auto previous=reasons.find(key);previous!=reasons.end()&&previous->second.starts_with("Incompatible metadata:")) reasons.erase(previous);
            }
        };
        group({"freeMove","flightSpeed"},{"controlling","handle.valid","handle.entity","entity.movement","movement.position","movement.setPosition","movement.velocity","movement.clear","movement.getGround","movement.ground","movement.getCollision","movement.collision","character.enable","character.gravity","control.gravity","data.collision","position.set"});
        group({"moveSpeed","moveMultiplier"},{"controlling","speed.data","speed.add","speed.remove"});
        group({"infiniteSprint"},{"skill.slot","cooldown.charge","cooldown.time","cooldown.notify","mount.dodge","mount.stamina","pet.stamina"});
        group({"fov","fovValue"},{"camera.main","camera.fov","camera.getFov","camera.physical","camera.sensor","camera.focal"});
        group({"fpsUnlock","targetFps","unlimitedFps"},{"fps.get","fps.set","vsync.get","vsync.set"});
        group({"gameSpeed","gameMultiplier"},{"time.add","time.remove"});
        group({"noFade"},{"fade3","fade4"}); group({"hideUi"},{"ui.camera","camera.getMask","camera.mask","world.hud","hud.visible"});
        group({"customUid","customUidText"},{"object.find","object.name","object.alive","uid.tmp","uid.internal","uid.ui",
            "uid.tmpGet","uid.uiGet","uid.tmpEnable","uid.tmpUiEnable","uid.uiEnable"});
        group({"esp","espRange","espMonsters","espItems","espChests","espTeleport","espBox","espDirection","espName","espDist","espHp","espToughness","espShiny"},{"camera.main","camera.project","camera.width","camera.height","entities.monsters","entities.items","relative.position","relative.name","map.ids","map.row","map.position"});
        group({"espBox"},{"relative.raw","component.children","renderer.bounds","renderer.enabled","bounds.min","bounds.max","object.alive","data.id"});
        bounds_available=capabilities["espBox"];
        if(!capabilities["esp"]) {capabilities["espBox"]=false;reasons["espBox"]=reasons["esp"];}
        group({"teleport","readPosition","teleportX","teleportY","teleportZ"},{"controlling","entity.movement","movement.position","movement.setPosition","world.position","position.set","data.position"});
        group({"tpSnapGround"},{"teleport.sample","teleport.vertical"});
        group({"collectNext","collectReset","collectGroup","collectAvailable","collectKeyword"},{"map.ids","map.row","map.position","map.rowId","map.city","map.dynamic","map.complete","map.active","data.id"});
    }
}
}

bool Initialize(Il2cpp& context,std::string& error) {
    if(initialized && api!=&context) {error="Stop movement before replacing its IL2CPP runtime";return false;}
    api=&context;
    return Guard("initialize",error,[&] {
        if(initialized) return;
        BindRuntimeMetadata();
        std::string missing;
        for(auto key:{"controlling","handle.entity","handle.valid","entity.movement","movement.position",
                      "movement.setPosition","movement.velocity","movement.clear","movement.getInterpolation",
                      "movement.interpolation","data.position","data.id","data.transform","world.position","position.set"}) {
            if(methods[key]) continue;
            if(!missing.empty()) missing+=", ";
            missing+=key;
        }
        Require(missing.empty(),"Movement runtime metadata is not ready: "+missing);
        QueryPerformanceFrequency(&frequency); next_metadata_retry=GetTickCount64()+1000; initialized=true;
    });
}

bool Set(std::string_view key,double value,std::string& error) {
    const bool success=Guard(key,error,[&] {
        auto settings=std::tie(flying,speed_on,sprint_on,fps_on,fov_on,hide_ui,uid_on,esp_on,no_fade,game_speed_on,
            flight_speed,move_multiplier,fov_value,esp_range,game_speed,fps_target,fps_unlimited,
            esp_monsters,esp_items,esp_lines,esp_boxes,esp_names,esp_distance,esp_hp,esp_toughness,esp_shiny,esp_chests,esp_teleport,
            collect_group,collect_available,tp_snap_ground,teleport_position);
        const auto previous=std::apply([](const auto&... values){return std::make_tuple(values...);},settings);
        const bool previous_dodge=prevent_dodge_cooldown.load(),previous_fade=prevent_fade.load(),previous_uid=uid_override.load();
        const bool previous_fov_override=fov_override.load();auto* previous_fov_target=fov_target.load();const float previous_desired_fov=desired_fov.load();
        try {
        Require(initialized,"Movement has not initialized"); Require(std::isfinite(value),"Setting must be finite");
        if(value!=0) {const auto coverage=HookCoverage(key);Require(coverage.empty(),coverage);}
        const bool on=value!=0;
        if(on && (key=="freeMove"||key=="moveSpeed"||key=="infiniteSprint"||key=="fov"||key=="fpsUnlock"||
            key=="gameSpeed"||key=="noFade"||key=="hideUi"||key=="customUid"||key=="esp"))
            Require(Available(key),Reason(key));
        if(key=="freeMove") { if(on && !flying) { try { EnterFlight(PlayerNow()); } catch(...) { RestoreFlight(); throw; } } else if(!on) RestoreFlight(); flying=on; }
        else if(key=="flightSpeed") { Require(value>=0.1 && value<=200,"Flight speed must be 0.1..200"); flight_speed=static_cast<float>(value); }
        else if(key=="moveSpeed") { speed_on=on; try { if(on) ApplySpeed(PlayerNow()); else RestoreSpeed(); } catch(...) { speed_on=false; RestoreSpeed(); throw; } }
        else if(key=="moveMultiplier") { Require(value>=1 && value<=20,"Speed multiplier must be 1..20"); move_multiplier=static_cast<float>(value); if(speed_on) ApplySpeed(PlayerNow()); }
        else if(key=="infiniteSprint") { if(on) { try { EnableSprint(); SprintTick(PlayerNow()); } catch(...) {prevent_dodge_cooldown=false;throw;} } else prevent_dodge_cooldown=false; sprint_on=on; }
        else if(key=="fov") { if(on) {try {ApplyFov();} catch(...) {RestoreFov();throw;}} else RestoreFov(); fov_on=on; }
        else if(key=="fovValue") { Require(value>=10 && value<=150,"FOV must be 10..150"); fov_value=static_cast<float>(value); if(fov_on) ApplyFov(); }
        else if(key=="fpsUnlock") { if(on) {try {ApplyFps();} catch(...) {RestoreFps();throw;}} else RestoreFps(); fps_on=on; }
        else if(key=="targetFps") { Require(value>=30 && value<=360,"FPS must be 30..360"); fps_target=static_cast<int>(value); if(fps_on) ApplyFps(); }
        else if(key=="unlimitedFps") { fps_unlimited=on; if(fps_on) ApplyFps(); }
        else if(key=="gameSpeed") {if(on) {try {ApplyTime();} catch(...) {RestoreTime();throw;}} else RestoreTime();game_speed_on=on;}
        else if(key=="gameMultiplier") {Require(value>=0.1 && value<=10,"Game speed must be 0.1..10");game_speed=static_cast<float>(value);if(game_speed_on) ApplyTime();}
        else if(key=="noFade") { if(on) EnableNoFade(); else prevent_fade=false; no_fade=on; }
        else if(key=="hideUi") { if(on) {try {ApplyUi();} catch(...) {RestoreUi();throw;}} else RestoreUi(); hide_ui=on; }
        else if(key=="customUid") { if(on) {try {EnableUid();if(!uid_on)ApplyUid();else RefreshUidLabels();} catch(...) {RestoreUid();throw;}} else RestoreUid(); uid_on=on; }
        else if(key=="esp") { if(on) ApplyEsp(); else {rendered_entities.clear();renderer_type.Reset();std::scoped_lock lock(display_mutex);display={};} esp_on=on; }
        else if(key=="espRange") { Require(value>=1 && value<=500,"ESP range must be 1..500");esp_range=static_cast<float>(value); }
        else if(key=="espMonsters") esp_monsters=on;
        else if(key=="espItems") esp_items=on;
        else if(key=="espBox") esp_boxes=on;
        else if(key=="espDirection") esp_lines=on;
        else if(key=="espName") esp_names=on;
        else if(key=="espDist") esp_distance=on;
        else if(key=="espHp") esp_hp=on;
        else if(key=="espToughness") esp_toughness=on;
        else if(key=="espShiny") esp_shiny=on;
        else if(key=="espChests") {esp_chests=on;next_map=0;}
        else if(key=="espTeleport") {esp_teleport=on;next_map=0;}
        else if(key=="collectGroup") {Require(value>=0 && value<=7 && value==std::floor(value),"Collection group must be 0..7");collect_group=static_cast<int>(value);}
        else if(key=="collectAvailable") collect_available=on;
        else if(key=="tpSnapGround") tp_snap_ground=on;
        else if(key=="teleportX"||key=="teleportY"||key=="teleportZ") {
            Require(std::fabs(value)<=std::numeric_limits<float>::max(),"Coordinate exceeds the managed Single range");
            auto& coordinate=key=="teleportX"?teleport_position.x:key=="teleportY"?teleport_position.y:teleport_position.z;
            coordinate=static_cast<float>(value);
        }
        else Fail("Unknown movement setting: "+std::string(key));
        } catch(...) {
            settings=previous;
            prevent_dodge_cooldown=previous_dodge;prevent_fade=previous_fade;uid_override=previous_uid;
            desired_fov=previous_desired_fov;
            if(fov_camera.Get()==previous_fov_target){fov_target=previous_fov_target;fov_override=previous_fov_override;}
            else {fov_target=nullptr;fov_override=false;}
            throw;
        }
    });

    return success;
}
bool SetText(std::string_view key,std::string_view value,std::string& error) {
    const bool success=Guard(key,error,[&]{
        if(key=="collectKeyword") {Require(value.size()<=255,"Collection keyword is too long");collect_keyword=value;return;}
        Require(key=="customUidText","Unknown movement text setting");
        Require(!value.empty() && value.size()<=255,"UID must contain 1..255 UTF-8 bytes");
        if(uid_on)Require(Available("customUid"),Reason("customUid"));
        auto previous=uid_text;
        try{uid_text=value;if(uid_on)RefreshUidLabels();}catch(...){uid_text=std::move(previous);throw;}
    });

    return success;
}
bool Teleport(double x,double y,double z,std::string& error) {
    return Guard("teleport",error,[&]{
        Vec3 target{static_cast<float>(x),static_cast<float>(y),static_cast<float>(z)};
        Position(PlayerNow(),target);if(flying) flight_position=target;
    });
}
bool GetPosition(double& x,double& y,double& z,std::string& error) {
    return Guard("readPosition",error,[&]{const auto p=Value<Vec3>("movement.position",PlayerNow().movement);x=p.x;y=p.y;z=p.z;});
}
bool TeleportToGround(double x,double z,std::string& error) {
    return Guard("teleport",error,[&]{
        Require(std::isfinite(x)&&std::isfinite(z),"Coordinates must be finite");
        const auto player=PlayerNow();const auto target=ManualDestination(player,{static_cast<float>(x),0,static_cast<float>(z)},true);
        Position(player,target);if(flying) flight_position=target;
    });
}
bool Action(std::string_view key,std::string& error) {
    std::string output;
    const bool success=Guard(key,error,[&]{
        if(key=="teleport") {const auto player=PlayerNow();const auto target=ManualDestination(player,teleport_position);Position(player,target);if(flying) flight_position=target;}
        else if(key=="readPosition") {
            const auto position=Value<Vec3>("movement.position",PlayerNow().movement);
            char text[128]; std::snprintf(text,sizeof(text),"X %.3f  Y %.3f  Z %.3f",position.x,position.y,position.z);
            output=text;
        } else if(key=="collectNext") output=CollectNext();
        else if(key=="collectReset") {collect_visited[map_world].clear();next_map=0;}
        else Fail("Unknown movement action: "+std::string(key));
    });
    if(success) error=std::move(output); return success;
}
void Tick() {
    if(!initialized || !api->IsGameThread()) return;
    if(GetTickCount64()>=next_metadata_retry) {
        next_metadata_retry=GetTickCount64()+1000;
        if(std::any_of(methods.begin(),methods.end(),[](const auto& item){return !item.second;})) {
            std::string metadata_error;Guard("metadata",metadata_error,[]{BindRuntimeMetadata();});
        }
    }
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    float dt=last_tick.QuadPart?static_cast<float>(double(now.QuadPart-last_tick.QuadPart)/frequency.QuadPart):0.f;
    last_tick=now; if(dt<0 || dt>0.1f) dt=0.016f;
    std::string error;
    if(flying) Guard("freeMove",error,[&]{ FlightTick(PlayerNow(),dt); });
    if(speed_on) Guard("moveSpeed",error,[&]{
        auto p=PlayerNow(); auto* alive=Ref(p.data,"<aliveProperty>k__BackingField","Lens.Gameplay.Modules.BigWorld.AliveProperty");
        if(alive!=speed_owner.Get()) ApplySpeed(p);
    });
    if(sprint_on) Guard("infiniteSprint",error,[&]{ SprintTick(PlayerNow()); });
    if(fov_on) Guard("fov",error,[]{ ApplyFov(); });
    const auto time=GetTickCount64();
    if(time>=next_visual) {
        next_visual=time+250;
        if(fps_on) Guard("fpsUnlock",error,[]{ApplyFps();});
        if(hide_ui) Guard("hideUi",error,[]{ApplyUi();});
    }
    if(uid_on && time>=next_uid) { next_uid=time+1000;Guard("customUid",error,[]{RefreshUidLabels();}); }
    if(esp_on && time>=next_esp) {
        next_esp=time+33;
        if(!Guard("esp",error,[]{ApplyEsp();})) {std::scoped_lock lock(display_mutex);display={};}
    }
}
bool Stop(std::string& error) {
    SetMenuInputBlocked(false);
    if(!api) {error.clear();return true;}
    return Guard("stop",error,[&] {
        flying=speed_on=sprint_on=fps_on=fov_on=hide_ui=uid_on=esp_on=no_fade=game_speed_on=false;
        prevent_dodge_cooldown=false; prevent_fade=false; fov_override=false;uid_override=false;
        RestoreFlight(); RestoreSpeed(); RestoreFov(); RestoreFps(); RestoreTime(); RestoreUi(); RestoreUid(); pet_owner.Reset();
        for(auto* hook:{&fov_hook,&dodge_hook,&mount_stamina_hook,&pet_stamina_hook,&fade3_hook,&fade4_hook,&uid_tmp_hook,&uid_internal_hook,&uid_ui_hook,
            &uid_tmp_enable_hook,&uid_tmp_ui_enable_hook,&uid_ui_enable_hook}) if(!hook->Disable(error)) Fail(error);
        Require(callbacks.load()==0,"Movement callbacks are draining; stop must be retried before unload");
        for(auto* hook:{&fov_hook,&dodge_hook,&mount_stamina_hook,&pet_stamina_hook,&fade3_hook,&fade4_hook,&uid_tmp_hook,&uid_internal_hook,&uid_ui_hook,
            &uid_tmp_enable_hook,&uid_tmp_ui_enable_hook,&uid_ui_enable_hook}) if(!hook->Remove(error)) Fail(error);
        methods.clear();
        {std::scoped_lock lock(display_mutex);display={};capabilities.clear();reasons.clear();}
        map_marks.clear();map_world=0;next_map=0;collect_visited.clear();collection_extras={};collect_keyword.clear();collect_group=0;collect_available=true;
        rendered_entities.clear();renderer_type.Reset();bounds_available=false;
        last_tick={};frequency={};next_visual=next_uid=next_esp=next_metadata_retry=0;pet_max_stamina=0;
        flight_speed=10;move_multiplier=2;fov_value=90;esp_range=150;game_speed=1.5f;fps_target=120;fps_unlimited=false;
        esp_monsters=esp_items=esp_boxes=esp_names=esp_distance=true;
        esp_lines=esp_hp=esp_toughness=esp_shiny=esp_chests=esp_teleport=false;
        teleport_position={};flight_position={};tp_snap_ground=true;uid_text="123456789";uid_rewriting=false;input_captured=false;
        fov_method=dodge_method=mount_stamina_method=pet_stamina_method=fade3_method=fade4_method=uid_tmp_method=uid_internal_method=uid_ui_method=nullptr;
        uid_tmp_enable_method=uid_tmp_ui_enable_method=uid_ui_enable_method=nullptr;
        original_fov=nullptr;original_dodge=nullptr;original_mount_stamina=original_pet_stamina=nullptr;
        original_fade3=nullptr;original_fade4=nullptr;original_uid_tmp=original_uid_internal=original_uid_ui=nullptr;
        original_uid_tmp_enable=original_uid_tmp_ui_enable=original_uid_ui_enable=nullptr;
        initialized=false;api=nullptr;
    });
}
bool CollectionVisited(int world_id, int id) noexcept {
    const auto world=collect_visited.find(world_id);
    return world!=collect_visited.end() && world->second.contains(id);
}
bool MarkCollectionVisited(int world_id, int id) noexcept {
    if(world_id<=0||id==0) return false;
    try {collect_visited[world_id].insert(id);return true;} catch(...) {return false;}
}
void PublishCollectionExtras(int world_id,std::vector<CollectionExtra> records,CollectionExtraValidator validate) {
    if(!api || !api->IsGameThread()) return;
    if(world_id<=0 || records.empty()) {collection_extras={};return;}
    Require(records.size()<=8192,"Radar collection extras exceed their 8192-row bound");
    std::erase_if(records,[](const CollectionExtra& record) {
        return record.id==0||!std::isfinite(record.x)||!std::isfinite(record.y)||!std::isfinite(record.z)||
            std::fabs(record.x)>50000||std::fabs(record.y)>5000||std::fabs(record.z)>50000;
    });
    collection_extras={world_id,std::move(records),validate};
}
bool Available(std::string_view key) {
    bool available{};
    {std::scoped_lock lock(display_mutex);const auto it=capabilities.find(key);available=initialized && it!=capabilities.end() && it->second;}
    return available && HookCoverage(key).empty() && (key!="collectNext" || world_map::Available("groundTeleport"));
}
std::string Reason(std::string_view key) {
    if(auto coverage=HookCoverage(key);!coverage.empty()) return coverage;
    std::string reason;
    {std::scoped_lock lock(display_mutex);const auto it=reasons.find(key);reason=it==reasons.end()?(initialized?"":"Movement has not initialized"):it->second;}
    if(reason.empty() && key=="collectNext" && !world_map::Available("groundTeleport")) reason=world_map::Reason("groundTeleport");
    return reason;
}
void SetMenuInputBlocked(bool blocked) noexcept {
    menu_input_blocked.store(blocked,std::memory_order_release);
}
void Draw() {
    if(!ImGui::GetCurrentContext()) return;
    input_captured=ImGui::GetIO().WantCaptureKeyboard || ImGui::GetIO().WantTextInput;
    std::scoped_lock lock(display_mutex);
    auto* draw=ImGui::GetBackgroundDrawList();
    const auto size=ImGui::GetIO().DisplaySize;
    if(display.width<=0 || display.height<=0) return;
    for(const auto& mark:display.marks) {
        ImVec2 foot{mark.x*size.x/display.width, size.y-mark.y*size.y/display.height};
        ImVec2 top{foot.x,size.y-mark.top*size.y/display.height};
        if(display.lines) draw->AddLine({size.x*0.5f,size.y},foot,mark.color);
        if(display.boxes && mark.has_bounds) draw->AddRect(
            {mark.bounds.left*size.x/display.width,size.y-mark.bounds.top*size.y/display.height},
            {mark.bounds.right*size.x/display.width,size.y-mark.bounds.bottom*size.y/display.height},mark.color);
        if(!mark.label.empty()) draw->AddText({top.x+4,top.y},mark.color,mark.label.c_str());
    }
}
}
