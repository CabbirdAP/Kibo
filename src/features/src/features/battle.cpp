#include "kibo/features/battle.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/native_hooks.hpp"
#include "cabbird/artifact_crypto.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <charconv>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace kibo::battle {
namespace {
using Obj = ManagedObject;
using Json = nlohmann::json;
constexpr std::string_view bw = "Lens.Gameplay.Modules.BigWorld";
constexpr std::array<std::string_view,11> keys{
    "god","multiHit","forceBreak","noSkillCd","infiniteSp","alwaysCrit","stealth","catchNoCd","forceOutBattle","duelWin","monsterPassive"};
struct FieldSpec { std::string name; std::string type; std::size_t size{}; };
struct EntryPattern {
    std::string profile_id;
    std::string source_sha256;
    std::vector<int> bytes;
    bool requires_info{};
};
struct Profile {
    std::vector<EntryPattern> damage_entries;
    std::unordered_map<std::string,FieldSpec> fields;
    int energy{}, critical{};
    float critical_value{};
    std::size_t verify_reset{};
};
std::unique_ptr<const Profile> profile;
struct Feature { bool available{}; double value{}; std::string reason; };
struct Retained {
    void* handle{};
    void* field{};
    int token{-1};
    int integer{};
    bool boolean{};
};
struct BreakTarget {
    void* alive{};void* control{};bool force{},locked{};int cannot{},immune{};
};
struct PassiveTarget {
    void *ai{},*control{};bool threat{},alert{},attack_blocked{},skill_blocked{};
};
using DamageFn = void(*)(Obj*,Obj*,const void*);
using BreakFn = bool(*)(const void*);
using OutputFn = void*(*)(void*,Obj*,Obj*,Obj*,Obj*,int,int,int,const void*);
struct State {
    Il2cpp* api{};
    std::array<Feature,11> features;
    std::unordered_map<std::string,void*> fields;
    std::unordered_map<std::string,const void*> method_cache;
    void *entity_class{},*alive_class{},*control_class{},*player_class{},*damage_class{};
    void *skill_cd_class{},*battle_class{},*duel_class{},*ai_class{},*damage_base_class{},
      *element_system_class{},*weak_class{},*numeric_class{},*pool_class{};
    const void *control_get{},*hero_get{},*god_set{},*stealth_add{},*stealth_remove{},*clear_cd{},*clear_uuid_cd{},*min_cd_set{},
      *property_add{},*property_remove{},*property_data{},*property_value{},*catch_update{},*out_battle{},
      *duel_inside{},*duel_end{},*damage_method{},*break_method{},*output_method{},*pool_get{},*pool_free{},
      *copy_to{},*set_executor{},*set_verify{},*set_collision{},*threat_set{},*alert_set{},*token_set{},*target_set{},*can_attack{},*can_skill{};
    void *god_field{},*main_player{},*stealth_count{},*catch_cd{},*catch_time{},*catch_break{},*one_break{},*damage_target{};
    Retained stealth,crit,cooldown;
    std::vector<BreakTarget> break_targets;
    std::vector<PassiveTarget> passive_targets;
    bool damage_requires_info{true},break_requires_info{true},output_requires_info{true};
    bool multi_enabled{}; int multi_count{2};
    bool god_saved{},god_original{};
    MethodHook damage_hook,break_hook,output_hook;
    DamageFn damage_original{}; BreakFn break_original{}; OutputFn output_original{};
    std::atomic<unsigned> callbacks{};
    DWORD recursion{FLS_OUT_OF_INDEXES};
    unsigned frame{};
};
State* state{};
int Index(std::string_view key) {
    if(key=="multiHitCount") key="multiHit";
    auto it=std::find(keys.begin(),keys.end(),key);
    return it==keys.end()?-1:static_cast<int>(it-keys.begin());
}
Il2cpp& Api() { return *state->api; }
[[noreturn]] void Fail(std::string_view message) { throw std::runtime_error(std::string(message)); }
bool Match(const void* type,std::string_view shape) {
    if(shape=="@int32") return Api().TypeMatches(type,"System.Int32")||Api().TypeMatches(type,"@enum32");
    if(shape=="@int64") return Api().TypeMatches(type,"System.Int64")||Api().TypeMatches(type,"System.UInt64");
    if(shape=="@ref&") return Api().type_is_byref(type)&&!Api().class_is_valuetype(Api().class_from_type(type));
    return !Api().type_is_byref(type)&&Api().TypeMatches(type,shape);
}
const void* Method(void* klass,std::string_view name,std::initializer_list<std::string_view> params,
                   std::string_view result,bool is_static=false) {
    if(!klass)return nullptr;
    std::string cache_key=std::to_string(reinterpret_cast<std::uintptr_t>(klass))+":"+std::string(name)+":"+std::string(result)+(is_static?":S":":I");
    for(auto parameter:params){cache_key+=':';cache_key+=parameter;}
    if(auto hit=state->method_cache.find(cache_key);hit!=state->method_cache.end())
        return hit->second;
    for(auto* current=klass;current;current=Api().class_get_parent(current)) {
        void* iterator{}; const void* found{};
        while(auto* method=Api().class_get_methods(current,&iterator)) {
            unsigned impl{};
            if(name!=Api().method_get_name(method)||params.size()!=Api().method_get_param_count(method)||
               bool(Api().method_get_flags(method,&impl)&0x10)!=is_static||!Match(Api().method_get_return_type(method),result)) continue;
            bool valid=true;unsigned i{};
            for(auto p:params) valid=valid&&Match(Api().method_get_param(method,i++),p);
            if(valid) { if(found) return nullptr;found=method; }
        }
        if(found){state->method_cache.emplace(cache_key,found);return found;}
    }
    state->method_cache.emplace(cache_key,nullptr);return nullptr;
}
Obj* Call(const void* method,Obj* instance,std::initializer_list<const void*> args={}) {
    if(!method) Fail("Recovered managed method shape is unavailable");
    std::string error;
    std::vector<void*> arguments; arguments.reserve(args.size());
    for(auto* argument:args) arguments.push_back(const_cast<void*>(argument));
    auto* value=Api().Invoke(method,instance,arguments.empty()?nullptr:arguments.data(),error);
    if(!error.empty()) Fail(error);
    return value;
}
template<class T> T Unbox(Obj* object) {
    if(!object) Fail("Managed result is null");
    T result{};std::memcpy(&result,Api().object_unbox(object),sizeof(T));return result;
}
template<class T> T Read(Obj* object,void* field) {
    if(!object||!field) Fail("Managed field is unavailable");
    T result{};Api().field_get_value(object,field,&result);return result;
}
template<class T> void Write(Obj* object,void* field,T value) {
    if(!object||!field) Fail("Managed field is unavailable");
    if constexpr(std::is_pointer_v<T>) Api().field_set_value(object,field,value);
    else Api().field_set_value(object,field,&value);
}
Obj* Get(Obj* object,std::string_view property) {
    if(!object) return nullptr;
    auto method=Method(Api().object_get_class(object),std::string("get_")+std::string(property),{},"@ref");
    if(method)return Call(method,object);
    auto* field=Api().FindField(Api().object_get_class(object),property,"@ref",false);
    return field?Read<Obj*>(object,field):nullptr;
}
Obj* Data(Obj* handle) {
    if(!handle) return nullptr;
    auto* entity=Get(handle,"entity");
    return Get(entity,"data");
}
Obj* PlayerData() {
    Obj* handle{};if(state->main_player) Api().field_static_get_value(state->main_player,&handle);
    return Data(handle);
}
Obj* ControlledData() {
    auto* h=state->hero_get?Call(state->hero_get,nullptr):nullptr;
    if(!h&&state->control_get) h=Call(state->control_get,nullptr);
    return h?Data(h):nullptr;
}
Obj* DamageTarget(Obj* system,Obj* executor) {
    // Original 0x180016220 first reads AliveElementSystem.m_aliveData, then
    // falls back to the element's executor handle. The executor can be absent
    // or differ from the system currently consuming the damage element.
    if(system&&state->damage_target) {
        if(auto* victim=Read<Obj*>(system,state->damage_target))return victim;
    }
    return Data(executor);
}
void* Layout(void* klass,std::string_view key) {
    if(!profile||!klass) return nullptr;
    const auto it=profile->fields.find(std::string(key));if(it==profile->fields.end())return nullptr;
    const auto& spec=it->second;
    auto* found=Api().FindField(klass,spec.name,spec.type,false);
    if(found&&spec.size) {
        auto* type=Api().class_from_type(Api().field_get_type(found));std::uint32_t alignment{};
        if(!type||!Api().class_is_valuetype(type)||Api().class_value_size(type,&alignment)!=spec.size)return nullptr;
    }
    return found;
}
void* F(std::string_view key) {
    auto it=state->fields.find(std::string(key));return it==state->fields.end()?nullptr:it->second;
}
bool BindLayout(void* klass,std::initializer_list<std::string_view> names) {
    bool all=true;
    for(auto name:names) {
        auto& field=state->fields[std::string(name)];
        if(!field)field=Layout(klass,name);
        all=all&&field;
    }
    return all;
}
Obj* Held(const Retained& value) { return value.handle?Api().gchandle_get_target(value.handle):nullptr; }
void Release(Retained& value) {
    if(value.handle)Api().gchandle_free(value.handle);value={};
}
void RestoreStealth() {
    if(auto* object=Held(state->stealth))Call(state->stealth_remove,object);
    Release(state->stealth);
}
void RestoreCrit() {
    if(auto* object=Held(state->crit)) {
        if(state->crit.token>=0)Call(state->property_remove,object,{&profile->critical,&state->crit.token});
        if(state->crit.field) {
            auto* data=Call(state->property_data,object,{&profile->critical});
            if(data)Write(data,state->crit.field,state->crit.boolean);
        }
    }
    Release(state->crit);
}
void RestoreCooldown() {
    if(auto* object=Held(state->cooldown))Call(state->min_cd_set,object,{&state->cooldown.integer});
    Release(state->cooldown);
}
void SetGod(bool enable) {
    if(enable&&!state->god_saved) {
        Api().field_static_get_value(state->god_field,&state->god_original);state->god_saved=true;
    }
    const bool value=enable?true:state->god_original;
    if(enable||state->god_saved) {
        Call(state->god_set,nullptr,{const_cast<bool*>(&value)});
        Api().field_static_set_value(state->god_field,const_cast<bool*>(&value));
    }
    if(!enable)state->god_saved=false;
}
void ApplyStealth(Obj* data) {
    auto* control=Get(data,"controlProperty");if(!control)return;
    if(Held(state->stealth)!=control) {
        RestoreStealth();Call(state->stealth_add,control);
        state->stealth.handle=Api().gchandle_new(control,false);
    } else if(Read<int>(control,state->stealth_count)<=0)Call(state->stealth_add,control);
}
void ApplyCrit(Obj* alive) {
    if(Held(state->crit)==alive)return;
    RestoreCrit();auto* data=Call(state->property_data,alive,{&profile->critical});
    auto* limit=data?Layout(Api().object_get_class(data),"propertyUseMaximum"):nullptr;
    if(!limit)Fail("Critical-rate limit field does not match the recovered layout");
    state->crit.handle=Api().gchandle_new(alive,false);state->crit.field=limit;
    state->crit.boolean=Read<bool>(data,limit);Write(data,limit,false);
    float value=profile->critical_value;
    state->crit.token=Unbox<int>(Call(state->property_add,alive,{&profile->critical,&value}));
    if(state->crit.token<0)Fail("Critical-rate modifier was rejected");
}
void ApplyCooldown(Obj* data,Obj* alive) {
    if(Held(state->cooldown)!=alive) {
        RestoreCooldown();state->cooldown.integer=Read<int>(alive,F("aliveMinCd"));
        state->cooldown.handle=Api().gchandle_new(alive,false);
    }
    int zero{};Call(state->min_cd_set,alive,{&zero});Call(state->clear_cd,nullptr,{data});
    auto* uuid_field=Api().FindField(Api().object_get_class(data),"UUID","System.UInt64",false);
    if(state->clear_uuid_cd&&uuid_field){auto uuid=Read<std::uint64_t>(data,uuid_field);Call(state->clear_uuid_cd,nullptr,{&uuid});}
}
void ApplyEnergy(Obj* alive) {
    bool exclude{};Obj* argument{};
    auto* boxed=Call(state->property_value,alive,{&profile->energy,&exclude,argument});
    float value=Unbox<float>(boxed);
    if(std::isfinite(value)&&value>0)Write(alive,F("aliveSp"),value);
}
void ApplyCatch() {
    auto* data=PlayerData();if(!data)return;
    const auto time=Read<float>(data,state->catch_time),cool=Read<float>(data,state->catch_cd);
    Write(data,state->catch_break,false);
    if(time>0.001f||cool>0.001f) {
        float elapsed=std::max(time,cool)+100.0f;Call(state->catch_update,data,{&elapsed});
        Write(data,state->catch_time,0.0f);
    }
}
void ApplyBreak(Obj* data) {
    auto* alive=Get(data,"aliveProperty");auto* control=Get(data,"controlProperty");if(!alive||!control)return;
    auto existing=std::find_if(state->break_targets.begin(),state->break_targets.end(),[&](const BreakTarget& t){return Api().gchandle_get_target(t.alive)==alive;});
    if(existing==state->break_targets.end()) {
        BreakTarget target;target.force=Read<bool>(alive,F("aliveForceBreak"));target.locked=Read<bool>(alive,F("aliveLockBreakWeakPoint"));
        target.cannot=Read<int>(control,F("controlCannotBreak"));target.immune=Read<int>(control,F("controlImmuneWeakPoint"));
        target.alive=Api().gchandle_new(alive,false);target.control=Api().gchandle_new(control,false);
        state->break_targets.push_back(target);
    }
    Write(alive,F("aliveForceBreak"),true);Write(alive,F("aliveLockBreakWeakPoint"),false);
    Write(control,F("controlCannotBreak"),0);Write(control,F("controlImmuneWeakPoint"),0);
}
void RestoreBreak() {
    for(auto& target:state->break_targets) {
        if(auto* alive=Api().gchandle_get_target(target.alive)){Write(alive,F("aliveForceBreak"),target.force);Write(alive,F("aliveLockBreakWeakPoint"),target.locked);}
        if(auto* control=Api().gchandle_get_target(target.control)){Write(control,F("controlCannotBreak"),target.cannot);Write(control,F("controlImmuneWeakPoint"),target.immune);}
        Api().gchandle_free(target.alive);Api().gchandle_free(target.control);
    }
    state->break_targets.clear();
}
void ApplyPassive(Obj* data) {
    auto* ai=Get(data,"aiProperty");auto* control=Get(data,"controlProperty");if(!ai||!control)return;
    auto existing=std::find_if(state->passive_targets.begin(),state->passive_targets.end(),[&](const PassiveTarget& t){return Api().gchandle_get_target(t.ai)==ai;});
    if(existing==state->passive_targets.end()) {
        PassiveTarget target;target.threat=Read<bool>(ai,F("aiThreatDisabled"));target.alert=Read<bool>(ai,F("aiAlertDisabled"));
        target.ai=Api().gchandle_new(ai,false);target.control=Api().gchandle_new(control,false);
        state->passive_targets.push_back(target);
        existing=std::prev(state->passive_targets.end());
    }
    bool allow=false;
    // SetCanAttack requires the skill-slot dictionary, which is null while a
    // monster's ControlProperty is being initialized/recycled. Retry just that
    // counter once it exists; never increment either counter on every tick.
    if (!existing->attack_blocked && Read<Obj*>(control,F("controlSkillSlotFreezeMap"))) {
        Call(state->can_attack,control,{&allow});existing->attack_blocked=true;
    }
    if (!existing->skill_blocked) {
        Call(state->can_skill,control,{&allow});existing->skill_blocked=true;
    }
    bool disabled=true,token=false;
    Call(state->threat_set,ai,{&disabled});Call(state->alert_set,ai,{&disabled});Call(state->token_set,ai,{&token});
    // SetBehaviorTreeTarget dereferences its handle/entity/data and throws on
    // null. Clearing the validated ID storage is the actual empty-target path.
    Write(ai,F("aiBehaviorTreeTarget"),0);
    Write<Obj*>(ai,F("aiTarget"),nullptr);Write<Obj*>(ai,F("aiMoveTarget"),nullptr);
}
void RestorePassive() {
    for(auto& target:state->passive_targets) {
        if(auto* ai=Api().gchandle_get_target(target.ai)) {
            Call(state->threat_set,ai,{&target.threat});Call(state->alert_set,ai,{&target.alert});
            // Target/token clearing is a transient AI action. Let normal AI
            // reacquire them; restoring an old target would revive stale state.
        }
        if(auto* control=Api().gchandle_get_target(target.control)) {
            bool allow=true;
            if(target.attack_blocked) {
                if(Read<Obj*>(control,F("controlSkillSlotFreezeMap")))Call(state->can_attack,control,{&allow});
                target.attack_blocked=false;
            }
            if(target.skill_blocked){Call(state->can_skill,control,{&allow});target.skill_blocked=false;}
        }
        Api().gchandle_free(target.ai);Api().gchandle_free(target.control);
    }
    state->passive_targets.clear();
}

void ApplyMonsterStates() {
    auto getter=Method(state->entity_class,"GetAllMonsters",{},"@ref",true);if(!getter)return;
    auto* list=Call(getter,nullptr);if(!list)return;ManagedRoot root(Api(),list);
    auto* klass=Api().object_get_class(list);auto count=Method(klass,"get_Count",{},"System.Int32");
    auto item=Method(klass,"get_Item",{"System.Int32"},"Lens.Gameplay.Modules.BigWorld.EntityHandle");
    if(!count||!item)Fail("Monster collection metadata contract missing");
    std::array<std::string,2> errors;
    const int n=Unbox<int>(Call(count,list));for(int i=0;i<n;++i) {
        try {
            auto* data=Data(Call(item,root.Get(),{&i}));if(!data)continue;
            if(state->features[2].value&&state->features[2].available)
                try{ApplyBreak(data);}catch(const std::exception& e){errors[0]=e.what();}
            if(state->features[10].value&&state->features[10].available)
                try{ApplyPassive(data);}catch(const std::exception& e){errors[1]=e.what();}
        }catch(const std::exception& e){errors[0]=errors[1]=e.what();}
    }
    if(state->features[2].value)state->features[2].reason=std::move(errors[0]);
    if(state->features[10].value)state->features[10].reason=std::move(errors[1]);
}

struct Callback {
    State* s;
    explicit Callback(State* value):s(value){s->callbacks.fetch_add(1);}
    ~Callback(){s->callbacks.fetch_sub(1);}
};
struct Depth {
    State* s;std::uintptr_t previous;
    Depth(State* value,std::uintptr_t bits):s(value),previous(reinterpret_cast<std::uintptr_t>(FlsGetValue(value->recursion))) {
        if(!FlsSetValue(s->recursion,reinterpret_cast<void*>(previous|bits)))Fail("Battle recursion guard failed");
    }
    ~Depth(){FlsSetValue(s->recursion,reinterpret_cast<void*>(previous));}
};
bool Friendly(Obj* data,Obj* controlled) {
    if(!data||!controlled)return false;
    if(data==controlled)return true;
    const auto id_method=Method(Api().object_get_class(data),"get_entityId",{},"@int32");
    const auto own_method=Method(Api().object_get_class(controlled),"get_entityId",{},"@int32");
    if(id_method&&own_method){const int own=Unbox<int>(Call(own_method,controlled));if(own>0&&Unbox<int>(Call(id_method,data))==own)return true;}
    auto* master=Get(data,"owner");
    if(master&&Data(master)==controlled)return true;
    auto camp=Method(Api().object_get_class(data),"get_campType",{},"@int32");
    auto own_camp=Method(Api().object_get_class(controlled),"get_campType",{},"@int32");
    if(!camp||!own_camp)return false;const int own=Unbox<int>(Call(own_camp,controlled));
    return own!=0&&Unbox<int>(Call(camp,data))==own;
}
Obj* ResolveData(Obj* value) {
    if(!value)return nullptr;
    if(auto* result=Get(value,"data"))return result;
    return Data(value);
}
bool WrongMethodInfo(bool required,const void* actual,const void* expected) {
    // The original AOT detours (0x16220/0x16890/0x15e80) only forward this
    // parameter. Shared interpreter routes require an exact identity instead.
    return required&&actual!=expected;
}
bool BreakDetour(const void* method) {
    auto* s=state;Callback callback(s);
    const auto depth=reinterpret_cast<std::uintptr_t>(FlsGetValue(s->recursion));
    if(!WrongMethodInfo(s->break_requires_info,method,s->break_method)&&s->api->IsGameThread()&&s->features[2].value!=0&&(depth&2))return true;
    return s->break_original(method);
}
void* OutputDetour(void* output,Obj* element,Obj* source,Obj* target,Obj* owner,int a,int b,int c,const void* method) {
    auto* s=state;Callback callback(s);bool called=false;
    auto forward=[&](){called=true;return s->output_original(output,element,source,target,owner,a,b,c,method);};
    if(WrongMethodInfo(s->output_requires_info,method,s->output_method)||!s->api->IsGameThread()||s->features[2].value==0||!element)return forward();
    try {
        auto depth=reinterpret_cast<std::uintptr_t>(FlsGetValue(s->recursion));
        if(depth&2)return forward();
        auto* me=ControlledData();auto* victim=ResolveData(target);
        if(!(Friendly(ResolveData(source),me)||Friendly(ResolveData(owner),me))||!victim||Friendly(victim,me))
            return forward();
        auto* alive=Get(victim,"aliveProperty");if(!alive)return forward();
        ApplyBreak(victim);
        const bool old_element=Read<bool>(element,s->one_break);
        struct RestoreElement { Obj* element;bool old;~RestoreElement(){Write(element,state->one_break,old);} } restore{element,old_element};
        Depth guard(s,2);Write(element,s->one_break,true);
        called=true;return forward();
    } catch(const std::exception&) { return called?output:forward(); }
    catch(...) { ;return called?output:forward(); }
}
struct DamageSnapshot {
    std::array<Obj*,4> handles{};
    std::array<std::byte,40> verify{};
    std::unique_ptr<ManagedRoot> collision;
    int v172{},v724{},v776{};std::uint64_t v184{};
};
Obj* Clone(Obj* source,const DamageSnapshot& snap) {
    // ClassManager.Get takes a System.Type. Obtain that Type via the reflected
    // source object's GetType, so no internal Il2CppClass layout is assumed.
    auto type_get=Method(Api().object_get_class(source),"GetType",{},"System.Type");
    auto* type=Call(type_get,source);
    auto* clone=Call(state->pool_get,nullptr,{type});
    if(!clone)Fail("Damage-element pool returned null");
    bool transferred=false;
    try {
        Call(state->copy_to,source,{&clone});
        if(!clone)Fail("Damage CopyTo returned null");
        Call(state->set_executor,clone,{snap.handles[0],snap.handles[1],snap.handles[2],snap.handles[3]});
        auto verify=snap.verify;std::fill_n(verify.begin(),profile->verify_reset,std::byte{});
        Call(state->set_verify,clone,{verify.data()});
        Call(state->set_collision,clone,{Api().object_unbox(snap.collision->Get())});
        Write(clone,F("damageNumberLayers"),snap.v172);Write(clone,F("damageParentUniqueId"),snap.v184);
        Write(clone,F("damageCriticalRandom"),snap.v724);Write(clone,F("damageCollisionType"),snap.v776);
        for(auto key:{"damageExecuted","damageFree","damageRemote","damageUseShake"})Write(clone,F(key),false);
        transferred=true;return clone;
    } catch(...) { if(!transferred&&clone)Call(state->pool_free,nullptr,{clone});throw; }
}
void DamageDetour(Obj* self,Obj* element,const void* method) {
    // A shared interpreter thunk requires the exact final MethodInfo before
    // treating its untyped slots as objects. Unique AOT entries do not.
    auto* s=state;Callback callback(s);bool called=false;
    auto forward=[&](){called=true;s->damage_original(self,element,method);};
    if(WrongMethodInfo(s->damage_requires_info,method,s->damage_method)||!s->api->IsGameThread()||s->features[1].value<=1||!element)return forward();
    try {
        const auto depth=reinterpret_cast<std::uintptr_t>(FlsGetValue(s->recursion));
        if((depth&1)||Api().object_get_class(element)!=s->damage_class||Read<bool>(element,F("damageRemote")))return forward();
        DamageSnapshot snap;
        const std::array<std::string_view,4> handle_keys{"damageAttacker","damageExecutor","damageSource","damageCreator"};
        for(std::size_t i=0;i<4;++i)snap.handles[i]=Read<Obj*>(element,F(handle_keys[i]));
        auto* me=ControlledData();auto* victim=DamageTarget(self,snap.handles[1]);
        if(!(Friendly(Data(snap.handles[0]),me)||Friendly(Data(snap.handles[2]),me))||!victim||Friendly(victim,me))return forward();
        Api().field_get_value(element,F("damageVerify"),snap.verify.data());auto* collision=Api().field_get_value_object(F("damageCollision"),element);if(!collision)Fail("Damage collision snapshot allocation failed");
        snap.collision=std::make_unique<ManagedRoot>(Api(),collision);
        snap.v172=Read<int>(element,F("damageNumberLayers"));snap.v184=Read<std::uint64_t>(element,F("damageParentUniqueId"));
        snap.v724=Read<int>(element,F("damageCriticalRandom"));snap.v776=Read<int>(element,F("damageCollisionType"));
        ManagedRoot source(Api(),element),victim_root(Api(),victim);
        std::array<std::unique_ptr<ManagedRoot>,4> roots;
        for(std::size_t i=0;i<4;++i)roots[i]=std::make_unique<ManagedRoot>(Api(),snap.handles[i]);
        Depth guard(s,1);called=true;forward();
        const int count=static_cast<int>(s->features[1].value);
        for(int i=1;i<count;++i) {
            auto* victim_data=victim_root.Get();auto* victim_class=Api().object_get_class(victim_data);
            auto alive_state=Method(victim_class,"get_aliveState",{},"Lens.Gameplay.Modules.BigWorld.EEntityAliveState");
            auto* alive_enum=Api().FindField(Api().FindClass(bw,"EEntityAliveState"),"Alive","Lens.Gameplay.Modules.BigWorld.EEntityAliveState",true);
            auto* killed=Api().FindField(victim_class,"IsBeKill","System.Boolean",false);
            if(!alive_state||!alive_enum||!killed)Fail("Damage target lifetime contract missing");
            int alive_value{};Api().field_static_get_value(alive_enum,&alive_value);
            if(Unbox<int>(Call(alive_state,victim_data))!=alive_value||Read<bool>(victim_data,killed))break;
            auto* alive=Get(victim_data,"aliveProperty");
            if(!alive||Read<float>(alive,F("aliveHp"))+Read<float>(alive,F("aliveDamageIndexValue"))<=0)break;
            for(std::size_t h=0;h<4;++h)snap.handles[h]=roots[h]->Get();
            auto* clone=Clone(source.Get(),snap);s->damage_original(self,clone,method);
        }
        return;
    } catch(const std::exception& e) {
        s->features[1].reason=std::string("Multi-hit execution failed: ")+e.what();
        if(!called)forward();
    } catch(...) {
        s->features[1].reason="Native failure during multi-hit execution";
        if(!called)forward();
    }
}
void Mark(int index,bool valid,std::string reason) {
    state->features[index].available=valid;state->features[index].reason=valid?std::string{}:std::move(reason);

}
void MarkMissing(int index,bool valid,std::string reason) {
    // A metadata retry cannot replace a positive contract or turn a partially
    // installed hook into a new installation. Its owner must stop/drain first.
    if(state->features[index].available)return;
    if(index==1&&state->damage_hook.Installed())return;
    if(index==2&&(state->break_hook.Installed()||state->output_hook.Installed()))return;
    Mark(index,valid,std::move(reason));
}
// ABI recognition and per-method route validation are separate checks.
bool ValidateDamageEntry(void* entry,std::string& error) {
    MEMORY_BASIC_INFORMATION memory{};
    if(entry && profile && VirtualQuery(entry,&memory,sizeof(memory))) {
        const auto end=reinterpret_cast<std::uintptr_t>(memory.BaseAddress)+memory.RegionSize;
        const auto profile_id = Api().MatchedProfileId();
        const auto profile_sha256 = Api().MatchedProfileSha256();
        for(const auto& pattern:profile->damage_entries) {
            if (profile_id.starts_with("jp-")) {
                if (pattern.profile_id != profile_id || !cabbird::ConstantTimeHexEqual(
                        pattern.source_sha256, profile_sha256)) continue;
            } else if (!pattern.profile_id.empty()) continue;
            if(reinterpret_cast<std::uintptr_t>(entry)+pattern.bytes.size()>end)continue;
            const auto* actual=static_cast<const unsigned char*>(entry);bool same=true;
            for(std::size_t i=0;i<pattern.bytes.size();++i)if(pattern.bytes[i]>=0&&actual[i]!=pattern.bytes[i]){same=false;break;}
            if(!same)continue;
            state->damage_requires_info=pattern.requires_info;error.clear();return true;
        }
    }
    if(error.empty())error="Damage entry does not match an independently verified native ABI";
    Mark(1,false,error);return false;
}
bool ValidateDamageMethod(std::string& error) {
    MethodDispatch dispatch;
    if(!Api().ResolveMethodDispatch(state->damage_method,dispatch,error)) {Mark(1,false,error);return false;}
    if(!ValidateDamageEntry(dispatch.entry,error))return false;
    if(state->damage_requires_info&&!dispatch.interpreted) {
        error="Shared damage entry has no verified per-method hot dispatch route";
        Mark(1,false,error);return false;
    }
    return true;
}
void* Class(std::string_view name) { return Api().FindClass(bw,name); }
int IntProperty(Obj* object,std::string_view name) {
    if(!object)Fail("Duel entity is unavailable");
    return Unbox<int>(Call(Method(Api().object_get_class(object),std::string("get_")+std::string(name),{},"@int32"),object));
}
bool KillDuelHandle(Obj* handle,int fallback=0) {
    auto* data=Data(handle);if(!data)return false;
    int id=IntProperty(data,"entityId");if(id<=0)id=fallback;
    auto* utility=Class("EntityUtility");
    auto kill=Method(utility,"KillAliveEntity",{"Lens.Gameplay.Modules.BigWorld.EntityHandle","System.Int32"},"System.Void",true);
    if(!kill)return false;Call(kill,nullptr,{handle,&id});return true;
}
bool KillDuelId(int id) {
    if(id<=0)return false;
    auto get=Method(state->entity_class,"GetAliveEntity",{"System.Int32"},"Lens.Gameplay.Modules.BigWorld.EntityHandle",true);
    return get&&KillDuelHandle(Call(get,nullptr,{&id}),id);
}
bool ManagerActive(Obj* manager,Obj* current) {
    if(!manager)return false;if(manager==current)return true;
    auto method=Method(Api().object_get_class(manager),"IsInKiBoDuel",{},"System.Boolean");
    return method&&Unbox<bool>(Call(method,manager));
}
int KillDuelMonsterList() {
    auto get=Method(state->entity_class,"GetAllMonsters",{},"@ref",true);if(!get)return 0;
    auto* list=Call(get,nullptr);if(!list)return 0;ManagedRoot list_root(Api(),list);
    auto* klass=Api().object_get_class(list);auto count=Method(klass,"get_Count",{},"System.Int32");
    auto item=Method(klass,"get_Item",{"System.Int32"},"Lens.Gameplay.Modules.BigWorld.EntityHandle");
    if(!count||!item)return 0;
    std::vector<std::unique_ptr<ManagedRoot>> handles;
    const auto n=Unbox<int>(Call(count,list));
    for(int i=0;i<n;++i)handles.push_back(std::make_unique<ManagedRoot>(Api(),Call(item,list_root.Get(),{&i})));
    std::array<int,3> hostile{};auto* camps=Class("ECampType");std::size_t c{};
    for(auto name:{"Monster","Blue","Monster2"}) {
        auto* field=Api().FindField(camps,name,"Lens.Gameplay.Modules.BigWorld.ECampType",true);
        if(!field)Fail("Duel camp enumeration did not validate");Api().field_static_get_value(field,&hostile[c++]);
    }
    int killed{};
    for(auto& handle:handles){auto* data=Data(handle->Get());if(!data)continue;
        const auto camp=IntProperty(data,"campType");if(std::find(hostile.begin(),hostile.end(),camp)==hostile.end())continue;
        auto* alive=Get(data,"aliveProperty");auto hp=alive?Method(Api().object_get_class(alive),"get_hp",{},"System.Single"):nullptr;
        if(hp&&Unbox<float>(Call(hp,alive))<=0)continue;
        if(KillDuelHandle(handle->Get()))++killed;
    }
    return killed;
}
bool WinDuel(std::string& error) {
    auto* api=Class("KiboDuelAPI");Obj* current{};
    if(auto field=Api().FindField(api,"m_CurKiboDuelMgr","Lens.Gameplay.Modules.BigWorld.IKiboDuelMgr",true))Api().field_static_get_value(field,&current);
    const std::array<std::string_view,4> getters{"get_m_KiboDuelMgr","get_m_KiboRingSimulatorMgr","get_m_NestCoopKiboDuelMgr","get_m_KiboDuelArenaMgr"};
    std::array<std::unique_ptr<ManagedRoot>,4> managers;std::array<bool,4> active{};
    for(std::size_t i=0;i<4;++i){auto method=Method(api,getters[i],{},"@ref",true);auto* manager=method?Call(method,nullptr):nullptr;
        managers[i]=std::make_unique<ManagedRoot>(Api(),manager);active[i]=ManagerActive(manager,current);}
    bool in_duel=false;
    for(auto name:{"IsInKiBoDuel","IsInNestCoop","IsInKiBoArena"}){
        auto method=Method(api,name,{},"System.Boolean",true);if(method&&Unbox<bool>(Call(method,nullptr)))in_duel=true;}
    if(!in_duel&&std::none_of(active.begin(),active.end(),[](bool value){return value;})){error="No pet duel is active";return false;}
    int completed{};bool lose=false;
    if(active[1]){auto* manager=managers[1]->Get();auto method=Method(Api().object_get_class(manager),"ForceEnd",{"System.Boolean"},"System.Void");
        if(method){Call(method,manager,{&lose});++completed;}}
    if(active[0]){auto* manager=managers[0]->Get();auto enemy=Method(Api().object_get_class(manager),"GetEnemyTowerId",{},"System.Int32");
        const int id=enemy?Unbox<int>(Call(enemy,manager)):0;
        if(id>0){auto end=Method(Api().object_get_class(manager),"EndKiboDuel",{"System.Boolean"},"System.Void");
            if(end){Call(end,manager,{&lose});++completed;}else if(KillDuelId(id))++completed;}}
    if(active[2]){auto* manager=managers[2]->Get();auto enemy=Method(Api().object_get_class(manager),"GetBossEntityId",{},"System.Int32");
        if(enemy&&KillDuelId(Unbox<int>(Call(enemy,manager))))++completed;}
    if(active[3]){auto* manager=managers[3]->Get();auto* klass=Api().object_get_class(manager);
        auto player=Method(klass,"GetEnemyPlayerControllingEntity",{},"Lens.Gameplay.Modules.BigWorld.EntityHandle");
        if(player&&KillDuelHandle(Call(player,manager)))++completed;
        auto enemies=Method(klass,"GetEnemyListEnitityId",{},"@ref");auto* list=enemies?Call(enemies,manager):nullptr;
        if(list){ManagedRoot keep(Api(),list);auto* lc=Api().object_get_class(list);
            auto count=Method(lc,"get_Count",{},"System.Int32"),item=Method(lc,"get_Item",{"System.Int32"},"System.Int32");
            if(count&&item){std::vector<int> ids;int n=Unbox<int>(Call(count,list));for(int i=0;i<n;++i)ids.push_back(Unbox<int>(Call(item,keep.Get(),{&i})));
                for(int id:ids)if(KillDuelId(id))++completed;}}}
    // The original falls back to hostile living monsters only after a manager
    // positively confirms a duel, preventing this action outside duel context.
    if(completed==0)completed+=KillDuelMonsterList();
    if(completed==0&&state->duel_end){Call(state->duel_end,nullptr,{&lose});++completed;}
    if(completed==0)error="Active pet duel has no resolved completion route";
    return completed>0;
}

}

bool LoadProfile(const std::filesystem::path& path,std::string& error) {
    error.clear();if(state){error="Battle profile must be loaded before Initialize";return false;}
    try {
        std::ifstream input(path);if(!input)Fail("Battle compatibility profile could not be opened");
        auto j=Json::parse(input);if(j.at("schemaVersion")!=1)Fail("Unsupported battle profile version");
        auto next=std::make_unique<Profile>();
        for(const auto& entry:j.at("nativeEntries").at("damage")) {
            EntryPattern pattern;pattern.requires_info=entry.at("requiresMethodInfo");
            if (const auto evidence = entry.find("jpEvidence"); evidence != entry.end()) {
                pattern.profile_id = evidence->value("id", std::string{});
                pattern.source_sha256 = evidence->value("sourceSha256", std::string{});
            }
            std::istringstream stream(entry.at("pattern").get<std::string>());std::string token;
            while(stream>>token){if(token=="??")pattern.bytes.push_back(-1);else{unsigned value{};auto parsed=std::from_chars(token.data(),token.data()+token.size(),value,16);
                if(token.size()!=2||parsed.ec!=std::errc{}||parsed.ptr!=token.data()+token.size()||value>255)Fail("Invalid damage-entry byte pattern");pattern.bytes.push_back(static_cast<int>(value));}}
            if(pattern.bytes.empty()||pattern.bytes.size()>128)Fail("Invalid damage-entry pattern length");next->damage_entries.push_back(std::move(pattern));
        }
        for(auto it=j.at("fields").begin();it!=j.at("fields").end();++it) {
            auto name=it.value().at("name").get<std::string>();auto size=it.value().value("size",std::size_t{});
            if(name.empty()||size>256)Fail("Battle profile field contract is invalid");
            next->fields.emplace(it.key(),FieldSpec{name,it.value().at("type").get<std::string>(),size});
        }
        next->energy=j.at("propertyIds").at("energyMaximum");next->critical=j.at("propertyIds").at("criticalRate");
        next->critical_value=j.at("criticalRateValue");next->verify_reset=j.at("verifyResetPrefixBytes");
        if(next->verify_reset>40||!std::isfinite(next->critical_value)||next->critical_value<=0)Fail("Battle profile value range is invalid");
        profile=std::move(next);return true;
    } catch(const std::exception& e){error=e.what();profile.reset();return false;}
}

bool Initialize(Il2cpp& api,std::string& error) {
    error.clear();
    if(!api.IsGameThread()){error="Battle initialization requires Game thread";return false;}
    if(state&&state->api!=&api) {
        error="Stop the current battle module before replacing its runtime";return false;
    }
    // Hot-update game assemblies may not be registered on the first Unity
    // callback. Never publish a permanently empty State or negative method
    // cache while the core battle classes are still absent.
    std::unique_ptr<State> candidate;
    if(!state) {
        const std::array<std::string_view,4> required{"EntityManager","AliveProperty","ControlProperty","PlayerData"};
        std::array<void*,4> core{};
        std::string missing;
        for(std::size_t i=0;i<required.size();++i) {
            core[i]=api.FindClass(bw,required[i]);
            if(!core[i]) {if(!missing.empty())missing+=", ";missing+=required[i];}
        }
        if(!missing.empty()) {error="Battle metadata is not loaded: "+missing;return false;}
        candidate=std::make_unique<State>();state=candidate.get();state->api=&api;state->features[1].value=1;
        state->entity_class=core[0];state->alive_class=core[1];state->control_class=core[2];state->player_class=core[3];
    }
    try {
        // Missing optional classes/methods can be published after the core
        // metadata. Drop negative lookups, preserving every positive binding,
        // retained object, user value, recursion slot and installed trampoline.
        std::erase_if(state->method_cache,[](const auto& entry){return !entry.second;});
        auto* em=state->entity_class;
        auto* ap=state->alive_class;
        auto* cp=state->control_class;
        auto* pd=state->player_class;
        if(!state->skill_cd_class)state->skill_cd_class=Class("SkillCDManager");
        if(!state->battle_class)state->battle_class=Class("BattleManager");
        if(!state->duel_class)state->duel_class=Class("KiboDuelAPI");
        auto* cd=state->skill_cd_class;auto* bm=state->battle_class;auto* duel=state->duel_class;
        if(!state->control_get)state->control_get=Method(em,"get_ControllingEntity",{},"@ref",true);
        if(!state->hero_get)state->hero_get=Method(em,"get_ControllingHeroEntity",{},"@ref",true);
        if(!state->control_get&&!state->hero_get)Fail("Battle control-entity metadata is not loaded");
        if(!state->main_player)state->main_player=api.FindField(em,"<MainPlayer>k__BackingField","@ref",true);
        if(!state->main_player)state->main_player=api.FindField(em,"MainPlayer","@ref",true);
        if(!state->god_set)state->god_set=Method(em,"SetHeroIgnoreHurt",{"System.Boolean"},"System.Void",true);
        if(!state->god_field)state->god_field=api.FindField(em,"m_IsHeroIgnoreHurt","System.Boolean",true);
        MarkMissing(0,state->god_set&&state->god_field,"EntityManager ignore-hurt method/field contract missing");
        if(!state->stealth_add)state->stealth_add=Method(cp,"AddStealthCounter",{},"System.Void");
        if(!state->stealth_remove)state->stealth_remove=Method(cp,"RemoveStealthCounter",{},"System.Void");
        if(!state->stealth_count)state->stealth_count=api.FindField(cp,"m_stealthCounter","System.Int32",false);
        MarkMissing(6,state->stealth_add&&state->stealth_remove&&state->stealth_count,"ControlProperty stealth counter contract missing");
        if(!state->clear_cd)state->clear_cd=Method(cd,"ClearAllSkillCoolDown",{"@ref"},"System.Void",true);
        if(!state->clear_uuid_cd)state->clear_uuid_cd=Method(cd,"ClearCD",{"System.UInt64"},"System.Void",true);
        if(!state->min_cd_set)state->min_cd_set=Method(ap,"SetSkillMinCdPer",{"System.Int32"},"System.Void");
        const bool min_cd=BindLayout(ap,{"aliveMinCd"});
        MarkMissing(3,state->clear_cd&&state->clear_uuid_cd&&state->min_cd_set&&min_cd,"Skill cooldown methods or profile layout did not validate");
        if(!state->property_value)state->property_value=Method(ap,"GetBattlePropertyCurrentValue",{"@int32","System.Boolean","@ref"},"System.Single");
        const bool energy=BindLayout(ap,{"aliveSp"});
        MarkMissing(4,profile&&state->property_value&&energy,"Energy getter or profile layout did not validate");
        if(!state->property_add)state->property_add=Method(ap,"AddBattlePropertyForceValue",{"@int32","System.Single"},"System.Int32");
        if(!state->property_remove)state->property_remove=Method(ap,"RemoveBattlePropertyForceValue",{"@int32","System.Int32"},"System.Void");
        if(!state->property_data)state->property_data=Method(ap,"GetBattlePropertyData",{"@int32"},"@ref");
        MarkMissing(5,profile&&state->property_add&&state->property_remove&&state->property_data,"Battle-property modifier contract or profile missing");
        if(!state->catch_cd)state->catch_cd=api.FindField(pd,"m_catchCoolDown","System.Single",false);
        if(!state->catch_time)state->catch_time=api.FindField(pd,"<catchCdTime>k__BackingField","System.Single",false);
        if(!state->catch_break)state->catch_break=api.FindField(pd,"CatchCDBreakUpdate","System.Boolean",false);
        if(!state->catch_update)state->catch_update=Method(pd,"UpdateCatchCoolDown",{"System.Single"},"System.Void");
        MarkMissing(7,state->main_player&&state->catch_cd&&state->catch_time&&state->catch_break&&state->catch_update,"PlayerData capture-cooldown contract missing");
        if(!state->out_battle)state->out_battle=Method(bm,"ForceOutBattle",{"@ref"},"System.Void",true);
        MarkMissing(8,state->out_battle,"BattleManager.ForceOutBattle reference argument contract missing");
        if(!state->duel_inside)state->duel_inside=Method(duel,"IsInKiBoDuel",{},"System.Boolean",true);
        if(!state->duel_end)state->duel_end=Method(duel,"EndKiboDuel",{"System.Boolean"},"System.Void",true);
        MarkMissing(9,state->duel_inside&&state->duel_end,"KiboDuelAPI ordinary-duel contract missing");
        if(!state->ai_class)state->ai_class=Class("AIProperty");
        auto* ai=state->ai_class;
        if(!state->threat_set)state->threat_set=Method(ai,"SetThreatDisabled",{"System.Boolean"},"System.Void");
        if(!state->alert_set)state->alert_set=Method(ai,"SetAlertDisabled",{"System.Boolean"},"System.Void");
        if(!state->token_set)state->token_set=Method(ai,"SetHasAttackToken",{"System.Boolean"},"System.Void");
        if(!state->target_set)state->target_set=Method(ai,"SetBehaviorTreeTarget",{"Lens.Gameplay.Modules.BigWorld.EntityHandle"},"System.Void");
        if(!state->can_attack)state->can_attack=Method(cp,"SetCanAttack",{"System.Boolean"},"System.Void");
        if(!state->can_skill)state->can_skill=Method(cp,"SetCanSkill",{"System.Boolean"},"System.Void");
        const bool ai_layout=BindLayout(ai,{"aiTarget","aiMoveTarget","aiThreatDisabled","aiAlertDisabled","aiAttackToken","aiBehaviorTreeTarget"})&&
            BindLayout(cp,{"controlSkillSlotFreezeMap"});
        MarkMissing(10,ai_layout&&state->threat_set&&state->alert_set&&state->token_set&&state->can_attack&&state->can_skill,"Monster AI/control contract did not validate");


        // Original native hooks: 0x180016220 / 0x180015e80 / 0x180016890.
        if(!state->damage_class)state->damage_class=Class("DamageElement");
        if(!state->damage_base_class)state->damage_base_class=Class("DamageElementBase");
        if(!state->element_system_class)state->element_system_class=Class("AliveElementSystem");
        if(!state->weak_class)state->weak_class=Class("WeakBreakSystem");
        auto* damage=state->damage_class;auto* damage_base=state->damage_base_class;
        auto* system=state->element_system_class;auto* weak=state->weak_class;
        if(!state->damage_target)state->damage_target=api.FindField(system,"m_aliveData","Lens.Gameplay.Modules.BigWorld.AliveData",false);
        if(!state->numeric_class)state->numeric_class=api.FindClass("Lens.Framework.Utility","CombatNumericalCalculationUtility");
        if(!state->pool_class)state->pool_class=api.FindClass("Lens.Framework","ClassManager");
        auto* numeric=state->numeric_class;auto* pool=state->pool_class;
        if(!state->damage_method)state->damage_method=Method(system,"OnExecuteDamageElement",{"Lens.Gameplay.Modules.BigWorld.DamageElementBase"},"System.Void");
        if(!state->break_method)state->break_method=Method(weak,"get_UseLocalBreakLogic",{},"System.Boolean",true);
        if(!state->output_method)state->output_method=Method(numeric,"GetOutput",{"@ref","@ref","@ref","@ref","@int32","@int32","@int32"},"@value",true);
        if(!state->one_break)state->one_break=api.FindField(damage_base,"<useOneBreak>k__BackingField","System.Boolean",false);
        if(!state->pool_get)state->pool_get=Method(pool,"Get",{"System.Type"},"@ref",true);
        if(!state->pool_free)state->pool_free=Method(pool,"Free",{"@ref"},"System.Void",true);
        if(!state->copy_to)state->copy_to=Method(damage,"CopyTo",{"@ref&"},"System.Void");
        auto* parent=damage_base?api.class_get_parent(damage_base):nullptr;
        if(!state->set_executor)state->set_executor=Method(parent,"SetExecutor",{"@ref","@ref","@ref","@ref"},"System.Void");
        if(!state->set_verify)state->set_verify=Method(parent,"set_elementVerifyInfo",{"@value"},"System.Void");
        if(!state->set_collision)state->set_collision=Method(damage_base,"SetCurrentCollisionInfo",{"@value"},"System.Void");
        if(!state->features[1].available&&!state->damage_hook.Installed()) {
            const bool damage_layout=BindLayout(damage,{"damageAttacker","damageExecutor","damageSource","damageCreator",
                "damageVerify","damageCollision","damageNumberLayers","damageParentUniqueId","damageCriticalRandom","damageCollisionType",
                "damageExecuted","damageFree","damageRemote","damageUseShake"});
            const bool hp_layout=BindLayout(ap,{"aliveHp","aliveDamageIndexValue"});
            bool clone_shapes=damage_layout&&state->set_verify&&state->set_collision;
            if(clone_shapes)clone_shapes=api.TypeName(api.method_get_param(state->set_verify,0))==api.TypeName(api.field_get_type(F("damageVerify")))&&
                api.TypeName(api.method_get_param(state->set_collision,0))==api.TypeName(api.field_get_type(F("damageCollision")));
            MarkMissing(1,profile&&state->damage_method&&state->damage_target&&state->pool_get&&state->pool_free&&state->copy_to&&state->set_executor&&clone_shapes&&hp_layout,
                 "Multi-hit clone method shapes or recovered field layouts did not validate");
            if(state->features[1].available) {
                std::string entry_error;ValidateDamageMethod(entry_error);
            }
        }
        if(!state->features[2].available&&!state->break_hook.Installed()&&!state->output_hook.Installed()) {
            const bool weak_layout=BindLayout(ap,{"aliveLockBreakWeakPoint","aliveForceBreak"})&&BindLayout(cp,{"controlCannotBreak","controlImmuneWeakPoint"});
            bool output_shape=false;
            if(state->output_method){std::uint32_t alignment{};auto* type=api.class_from_type(api.method_get_return_type(state->output_method));
                const auto size=api.class_value_size(type,&alignment);output_shape=size>8;}
            MarkMissing(2,profile&&state->break_method&&state->output_method&&output_shape&&state->one_break&&weak_layout,
                 "Weakness-break native ABI or field layouts did not validate");
        }
        if(state->recursion==FLS_OUT_OF_INDEXES)state->recursion=FlsAlloc(nullptr);
        if(state->recursion==FLS_OUT_OF_INDEXES){Mark(1,false,"Battle callback FLS allocation failed");Mark(2,false,"Battle callback FLS allocation failed");}
        if(candidate&&std::none_of(state->features.begin(),state->features.end(),[](const Feature& feature){return feature.available;}))
            Fail("Battle metadata has no usable feature contracts yet");
        // Install only on first enable. A validated method shape does not imply
        // the platform can safely create a trampoline at its actual entry.
        candidate.release();
        return true;
    }catch(const std::exception& e){
        error=e.what();
        if(candidate) {
            if(state->recursion!=FLS_OUT_OF_INDEXES)FlsFree(state->recursion);
            state=nullptr;
        }
        return false;
    }catch(...){
        error="Native failure while binding battle metadata";
        if(candidate) {
            if(state->recursion!=FLS_OUT_OF_INDEXES)FlsFree(state->recursion);
            state=nullptr;
        }
        return false;
    }
}

bool Set(std::string_view key,double value,std::string& error) {
    error.clear();if(!state||!Api().IsGameThread()){
        error="Battle settings require initialized Game thread";return false;
    }
    const int index=Index(key);if(index<0||index==8||index==9){error="Unknown battle setting";return false;}
    const bool count_setting=key=="multiHitCount";
    if(!std::isfinite(value)||(count_setting&&(value<1||value>1024||std::floor(value)!=value))||(!count_setting&&value!=0&&value!=1)){
        error="Battle setting is outside its declared range";return false;
    }
    const bool next_multi_enabled=index==1&&!count_setting?value!=0:state->multi_enabled;
    const int next_multi_count=count_setting?static_cast<int>(value):state->multi_count;
    if(index==1) value=next_multi_enabled?next_multi_count:1;
    auto& feature=state->features[index];const bool enabled=index==1?value>1:value!=0;
    if((enabled || (index==1&&!count_setting&&next_multi_enabled))&&!Available(key)){
        error=Reason(key);return false;
    }
    try {
        if(index==0)SetGod(enabled);
        if(index==6&&!enabled)RestoreStealth();
        if(index==5&&!enabled)RestoreCrit();
        if(index==3&&!enabled)RestoreCooldown();
        if(index==2&&!enabled)RestoreBreak();
        if(index==10&&!enabled)RestorePassive();
        if(index==1&&enabled&&!state->damage_hook.Installed()) {
            if(!ValidateDamageMethod(error))return false;
            if(!state->damage_hook.Install(Api(),state->damage_method,reinterpret_cast<void*>(DamageDetour),reinterpret_cast<void**>(&state->damage_original),error)){
                Mark(1,false,error);return false;}
        }
        if(index==2&&enabled&&!state->output_hook.Installed()) {
            MethodDispatch break_dispatch,output_dispatch;
            if(!Api().ResolveMethodDispatch(state->break_method,break_dispatch,error)||
               !Api().ResolveMethodDispatch(state->output_method,output_dispatch,error)) {
                Mark(2,false,error);return false;
            }
            state->break_requires_info=break_dispatch.interpreted;
            state->output_requires_info=output_dispatch.interpreted;
            if(!state->break_hook.Install(Api(),state->break_method,reinterpret_cast<void*>(BreakDetour),reinterpret_cast<void**>(&state->break_original),error)){
                Mark(2,false,error);return false;}
            if(!state->output_hook.Install(Api(),state->output_method,reinterpret_cast<void*>(OutputDetour),reinterpret_cast<void**>(&state->output_original),error)){
                Mark(2,false,error);return false;}
        }
        feature.value=value;
        if(index==1){state->multi_enabled=next_multi_enabled;state->multi_count=next_multi_count;}

        return true;
    }catch(const std::exception& e){error=e.what();return false;}
}

bool Action(std::string_view key,std::string& error) {
    error.clear();if(!state||!Api().IsGameThread()){
        error="Battle action requires initialized Game thread";return false;
    }
    const auto index=Index(key);
    if((index!=8&&index!=9)||!state->features[index].available){
        error=index<0?"Unknown battle action":Reason(key);return false;
    }
    try {
        const bool accepted=index==8?(Call(state->out_battle,nullptr,{nullptr}),true):WinDuel(error);
        return accepted;
    }catch(const std::exception& e){error=e.what();return false;}
}

void Tick() {
    if(!state||!Api().IsGameThread())return;
    ++state->frame;
    auto run=[&](int index,auto action){
        if(state->features[index].value==0||!state->features[index].available)return;
        try{action();state->features[index].reason.clear();}catch(const std::exception& e){state->features[index].reason=e.what();}
    };
    if(state->frame%30==0)run(0,[]{SetGod(true);});
    if(state->frame%2==0)run(7,[]{ApplyCatch();});
    if(state->frame%5==0&&(state->features[2].value||state->features[10].value)) {
        try{ApplyMonsterStates();}catch(const std::exception& e){
            if(state->features[2].value){state->features[2].reason=e.what();}
            if(state->features[10].value){state->features[10].reason=e.what();}
        }
    }
    const auto player_feature=[](int index){return state->features[index].value!=0&&state->features[index].available;};
    // Monster-only and disabled features do not need a boxed player handle on
    // every frame. Keep these managed reads behind their actual consumers.
    if(!player_feature(3)&&!player_feature(4)&&!player_feature(5)&&!player_feature(6))return;
    Obj* data{};
    try{data=ControlledData();}catch(const std::exception& e){
        for(int index:{3,4,5,6})if(state->features[index].value){
            state->features[index].reason=std::string("Controlled entity lookup failed: ")+e.what();
        }
        return;
    }catch(...){return;}
    if(!data)return;
    if(state->frame%15==0)run(6,[&]{ApplyStealth(data);});
    if(!player_feature(3)&&!player_feature(4)&&!player_feature(5))return;
    Obj* alive{};try{alive=Get(data,"aliveProperty");}catch(...){return;}
    if(!alive)return;
    run(5,[&]{ApplyCrit(alive);});
    if(state->frame%2==0)run(3,[&]{ApplyCooldown(data,alive);});
    if(state->frame%4==0)run(4,[&]{ApplyEnergy(alive);});
}

bool Stop(std::string& error) {
    error.clear();if(!state)return true;
    if(!Api().IsGameThread()){error="Battle cleanup requires Game thread";return false;}
    try {
        for(std::size_t i=0;i<state->features.size();++i)state->features[i].value=i==1?1:0;
        // Retain State and trampolines on every cleanup failure so a later Game
        // callback can finish restoration; the host must not unload meanwhile.
        if(!state->damage_hook.Disable(error)||!state->output_hook.Disable(error)||!state->break_hook.Disable(error))return false;
        if(state->callbacks.load()!=0){error="Battle callbacks are still draining";return false;}
        RestoreStealth();RestoreCrit();RestoreCooldown();RestoreBreak();RestorePassive();SetGod(false);
        if(!state->damage_hook.Remove(error)||!state->output_hook.Remove(error)||!state->break_hook.Remove(error))return false;
        if(state->recursion!=FLS_OUT_OF_INDEXES)FlsFree(state->recursion);
        delete state;state=nullptr;return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
namespace {
const MethodHook* LostCoverage(int index) {
    const auto lost=[](const MethodHook& hook){return hook.Installed()&&!hook.Healthy();};
    if(index==1&&lost(state->damage_hook))return &state->damage_hook;
    if(index==2) {
        if(lost(state->break_hook))return &state->break_hook;
        if(lost(state->output_hook))return &state->output_hook;
    }
    return nullptr;
}
}
bool Available(std::string_view key) {
    const auto index=Index(key);
    return state&&index>=0&&state->features[index].available&&!LostCoverage(index);
}
std::string Reason(std::string_view key) {
    const auto index=Index(key);
    if(!state||index<0)return "Battle module is not initialized";
    if(const auto* hook=LostCoverage(index))return hook->CoverageError();
    return state->features[index].reason;
}
}
