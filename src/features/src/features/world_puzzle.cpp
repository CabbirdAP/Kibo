#include "kibo/features/world_puzzle.hpp"
#include "kibo/features/world_map.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/lua_bridge.hpp"
#include "cabbird/artifact_crypto.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace kibo::world_puzzle {
namespace {
using Obj = ManagedObject;
using Root = std::unique_ptr<ManagedRoot>;
using Objects = std::vector<Root>;
constexpr std::string_view unit_type = "Lens.Gameplay.Modules.Azur.PlayableUnit";
constexpr std::string_view int_list = "System.Collections.Generic.List<System.Int32>";
struct Vec3 { float x{}, y{}, z{}; };
struct Profile {
    std::unordered_set<int> excluded;
    std::unordered_set<int> jp_excluded;
    std::string jp_profile_id;
    std::string jp_source_sha256;
    bool loaded{};
} profile;
std::string profile_error = "Puzzle compatibility profile is not loaded";
struct Bindings {
    void *manager{}, *task_manager{}, *story{}, *dungeon{}, *service{}, *map{};
    void *units{}, *running_units{}, *task_core{}, *task_handles{}, *active_tasks{}, *task_nodes{};
    void *node_complete{}, *conditions{}, *branch_conditions{}, *task_content{}, *entity_complete{}, *task_unit{};
    void *handler_class{}, *condition_class{}, *branch_class{}, *task_object_class{};
    std::array<void*,3> content_classes{}, content_ids{};
    void *entity_data{}, *config_id{};
    const void *get_unit{}, *running{}, *start{}, *start_helper{}, *can_start{}, *finish{}, *finished{}, *has_finished{}, *claimed{}, *claim{};
    const void *id{}, *worldmap_id{}, *position{}, *initialized{}, *reason{}, *config{};
    const void *type{}, *scores{}, *status_rewards{}, *step_rewards{};
    const void *loading{}, *story_playing{}, *dungeon_task{}, *dungeon_instance{}, *dungeon_id{}, *task_objects{};
    const void *hero{}, *main_player{}, *handle_valid{}, *handle_entity{}, *entity_transform{}, *transform_position{}, *entity_id{}, *all_entities{};
    const void *objects_of_type{}, *object_complete{}, *interact{};
    const void *proxy{}, *scene{}, *worldmap_data{}, *spawner_id{}, *spawner_data{}, *spawner_name{}, *language{};
    int worldmap_reason{}, normal_interact{};
    std::array<int,4> mechanism_types{};
};
struct Pending { int phase{}, id{}; std::uint32_t result{}; bool claim{}; std::uint64_t started{}, due{}; };
struct State {
    Il2cpp* api{}; LuaBridge* lua{}; Bindings b;
    bool available{}, automatic{}, claim_rewards{true};
    double range{40}, delay{1.8}; int selected_id{}, selected_worldmap{};
    unsigned frames{}; std::uint64_t last_auto{}, last_claim{};
    Pending pending;
    std::unordered_set<int> attempted;
    std::string error;
};
std::unique_ptr<State> state;
Il2cpp& Api() { return *state->api; }
[[noreturn]] void Fail(std::string message) { throw std::runtime_error(std::move(message)); }
void Game() { if (!state || !state->api->IsGameThread()) Fail("Puzzle operations require the Game domain"); }
void* Class(std::string_view ns, std::string_view name) {
    auto* value=Api().FindClass(ns,name); if(!value) Fail("Puzzle class missing: "+std::string(ns)+"."+std::string(name)); return value;
}
const void* Method(void* klass, std::string_view name, std::initializer_list<std::string_view> args, std::string_view result, bool stat=false) {
    auto* value=Api().FindMethod(klass,name,{args.begin(),args.size()},result,stat);
    if(value) return value;
    Fail("Puzzle method shape mismatch: "+std::string(Api().class_get_name(klass))+"."+std::string(name));
}
void* Field(void* klass, std::string_view name, std::string_view type, bool stat=false) {
    auto* field=Api().FindField(klass,name,type,stat);
    if(!field) Fail("Puzzle field shape mismatch: "+std::string(Api().class_get_name(klass))+"."+std::string(name)); return field;
}
Obj* Call(const void* method, Obj* object=nullptr, std::initializer_list<void*> args={}) {
    std::string error; void* instance=object;
    // IL2CPP runtime_invoke expects unboxed storage for instance value-type methods.
    if(object && Api().class_is_valuetype(Api().object_get_class(object))) instance=Api().object_unbox(object);
    auto* result=Api().Invoke(method,instance,args.size()?const_cast<void**>(args.begin()):nullptr,error);
    if(!error.empty()) Fail(error); return result;
}
template<class T> T Unbox(Obj* object) {
    if(!object) Fail("Puzzle invocation returned no scalar");
    auto* klass=Api().object_get_class(object); std::uint32_t alignment{};
    if(!Api().class_is_valuetype(klass) || Api().class_value_size(klass,&alignment)!=sizeof(T)) Fail("Puzzle scalar size mismatch");
    T value{}; std::memcpy(&value,Api().object_unbox(object),sizeof(T)); return value;
}
template<class T=Obj*> T Read(Obj* object, void* field) {
    T value{}; if(object) Api().field_get_value(object,field,&value); return value;
}
Obj* Static(void* field) { Obj* value{}; Api().field_static_get_value(field,&value); return value; }
Root Keep(Obj* object) { return std::make_unique<ManagedRoot>(Api(),object); }
bool Is(Obj* object,void* klass) {
    for(auto* c=object?Api().object_get_class(object):nullptr;c;c=Api().class_get_parent(c)) if(c==klass) return true; return false;
}
int Enum(void* klass,std::string_view name) {
    if(!Api().class_is_enum(klass) || !Api().TypeMatches(Api().class_enum_basetype(klass),"System.Int32")) Fail("Puzzle enum shape mismatch");
    auto* field=Field(klass,name,"@enum32",true); int value{}; Api().field_static_get_value(field,&value); return value;
}
int Count(Obj* object) {
    if(!object) return 0;
    int count=Unbox<int>(Call(Method(Api().object_get_class(object),"get_Count",{},"System.Int32"),object));
    if(count<0 || count>100000) Fail("Puzzle collection count is invalid"); return count;
}
std::vector<int> Integers(Obj* list, int maximum=100000) {
    std::vector<int> values; if(!list) return values; ManagedRoot hold(Api(),list);
    int count=std::min(Count(list),maximum);
    auto* item=Method(Api().object_get_class(list),"get_Item",{"System.Int32"},"System.Int32");
    values.reserve(count); for(int i=0;i<count;++i) values.push_back(Unbox<int>(Call(item,list,{&i}))); return values;
}
Objects Collect(Obj* collection, int maximum=100000) {
    Objects values; if(!collection) return values; ManagedRoot hold(Api(),collection);
    auto* klass=Api().object_get_class(collection);
    // Dictionary values are read via managed enumerators, without copying its layout.
    if(auto* method=Api().FindMethod(klass,"get_Values",{},"@ref",false)) return Collect(Call(method,collection),maximum);
    auto* indexed=Api().FindMethod(klass,"get_Item",std::array<std::string_view,1>{"System.Int32"},"@ref",false);
    if(indexed) {
        int count=std::min(Count(collection),maximum); values.reserve(count);
        for(int i=0;i<count;++i) if(auto* value=Call(indexed,collection,{&i})) values.push_back(Keep(value));
        return values;
    }
    auto* enumerator_method=Api().FindMethod(klass,"GetEnumerator",{},"@value",false);
    if(!enumerator_method) enumerator_method=Api().FindMethod(klass,"GetEnumerator",{},"@ref",false);
    if(!enumerator_method) Fail("Puzzle collection has no validated enumerator");
    auto* enumerator=Call(enumerator_method,collection); if(!enumerator) return values; ManagedRoot enum_root(Api(),enumerator);
    auto* enum_class=Api().object_get_class(enumerator);
    auto* move=Method(enum_class,"MoveNext",{},"System.Boolean");
    auto* current=Method(enum_class,"get_Current",{},"@ref");
    auto* dispose=Api().FindMethod(enum_class,"Dispose",{},"System.Void",false);
    try { while(static_cast<int>(values.size())<maximum && Unbox<bool>(Call(move,enumerator))) if(auto* value=Call(current,enumerator)) values.push_back(Keep(value)); }
    catch(...) { if(dispose) { try { Call(dispose,enumerator); } catch(...) {} } throw; }
    if(dispose) Call(dispose,enumerator); return values;
}
void Bind() {
    auto& b=state->b;
    auto* world=Class("Lens.Gameplay.Modules.Azur","AzurWorld");
    auto* manager=Class("Lens.Gameplay.Modules.Azur","PlayableUnitManager");
    auto* unit=Class("Lens.Gameplay.Modules.Azur","PlayableUnit");
    auto* helper=Class("Lens.Gameplay.Modules.Azur","PlayableUnitHelper");
    auto* config=Class("Azur.Gameplay.Table","TDPlayable");
    if(!Api().class_is_valuetype(config)) Fail("TDPlayable must be a value type");
    b.manager=Field(world,"<PlayableUnitMgr>k__BackingField","Lens.Gameplay.Modules.Azur.PlayableUnitManager",true);
    b.task_manager=Field(world,"<TaskMgr>k__BackingField","Azur.Gameplay.Task.TaskManager",true);
    b.story=Field(world,"<StoryMgr>k__BackingField","Lens.Gameplay.Story.StoryManager",true);
    b.dungeon=Field(world,"<DungeonMgr>k__BackingField","Azur.Gameplay.Dungeon.DungeonManager",true);
    b.service=Field(world,"<service>k__BackingField","Azur.Gameplay.World.Service.SceneService",true);
    b.units=Field(manager,"m_PlayableUnits","System.Collections.Generic.Dictionary<System.Int32,Lens.Gameplay.Modules.Azur.PlayableUnit>");
    b.running_units=Field(manager,"m_RunningPlayableUnits","System.Collections.Generic.Dictionary<System.Int32,Lens.Gameplay.Modules.Azur.PlayableUnit>");
    b.get_unit=Method(manager,"GetUnit",{"System.Int32"},unit_type);
    b.running=Method(manager,"IsPlayableRunning",{"System.Int32"},"System.Boolean");
    b.start=Method(manager,"TryStartPlayable",{unit_type,"System.Action"},"System.Boolean");
    b.start_helper=Method(helper,"TryStartPlayable",{unit_type,"System.Action<Lens.Gameplay.Modules.Azur.PlayableUnit>"},"System.Boolean",true);
    b.finish=Method(helper,"SetPlayableUnitFinish",{unit_type,"System.Int32","System.Action<Lens.Gameplay.Modules.Azur.PlayableUnit,Lens.Gameplay.Modules.Azur.WorldConst.EPlayableState>","System.UInt32"},"System.Void",true);
    b.finished=Method(helper,"IsFinish",{unit_type},"System.Boolean",true);
    b.has_finished=Method(helper,"HasFinished",{unit_type},"System.Boolean",true);
    b.claimed=Method(helper,"IsAllRewardClaimed",{unit_type},"System.Boolean",true);
    b.claim=Method(helper,"ClaimPlayableFinishRewards",{unit_type,int_list,"System.Int32","System.Action<Lens.Gameplay.Modules.Azur.PlayableUnit,System.Boolean>"},"System.Boolean",true);
    b.can_start=Method(unit,"CheckCanStart",{"System.Boolean"},"System.Boolean");
    b.id=Method(unit,"get_id",{},"System.Int32"); b.worldmap_id=Method(unit,"get_worldmapId",{},"System.Int32");
    b.position=Method(unit,"get_Pos",{},"UnityEngine.Vector3"); b.initialized=Method(unit,"get_initialized",{},"System.Boolean");
    b.reason=Method(unit,"get_createReason",{},"Lens.Gameplay.Modules.Azur.EPlayableCreateReason");
    b.config=Method(unit,"get_Config",{},"Azur.Gameplay.Table.TDPlayable");
    b.type=Method(config,"get_type",{},"System.Int32"); b.scores=Method(config,"get_playScore",{},int_list);
    b.status_rewards=Method(config,"get_statusReward",{},int_list); b.step_rewards=Method(config,"get_stepRewards",{},"System.String");
    b.worldmap_reason=Enum(Class("Lens.Gameplay.Modules.Azur","EPlayableCreateReason"),"Worldmap");
    b.loading=Method(Class("Azur.Gameplay.Flows","GameFlow"),"get_inLoading",{},"System.Boolean",true);
    b.story_playing=Method(Class("Lens.Gameplay.Story","StoryManager"),"get_IsPlaying",{},"System.Boolean");
    auto* dungeon=Class("Azur.Gameplay.Dungeon","DungeonManager");
    b.dungeon_task=Method(dungeon,"IsInDungeonTask",{},"System.Boolean");
    b.dungeon_instance=Method(dungeon,"IsInDungeonTaskInstance",{},"System.Boolean");
    b.dungeon_id=Method(dungeon,"GetCurrentDungeonTaskId",{},"System.Int32");
    auto* tasks=Class("Azur.Gameplay.Task","TaskManager");
    b.task_objects=Method(tasks,"GetTaskObjects",{},"System.Collections.Generic.List<Azur.Gameplay.Task.TaskBaseObject>");
    b.task_core=Field(tasks,"m_taskCore","Azur.Gameplay.Task.TaskCore");
    b.task_handles=Field(Class("Azur.Gameplay.Task","TaskCore"),"m_baseHandleList","System.Collections.Generic.List<Azur.Gameplay.Task.TaskBaseHandle>");
    b.handler_class=Class("Azur.Gameplay.Task","TaskDataHandler");
    b.active_tasks=Field(b.handler_class,"m_taskActiveDic","System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.Task.TaskContainerGroup>");
    b.task_nodes=Field(Class("Azur.Gameplay.Task","TaskContainerGroup"),"m_taskNodeList","System.Collections.Generic.List<Azur.Gameplay.Task.TaskNodeBase>");
    b.node_complete=Field(Class("Azur.Gameplay.Task","TaskNodeBase"),"isComplate","System.Boolean");
    b.condition_class=Class("Azur.Gameplay.Task","TaskConditionNode"); b.branch_class=Class("Azur.Gameplay.Task","TaskBranchConditionNode");
    b.conditions=Field(b.condition_class,"conditionEntities","System.Collections.Generic.List<Azur.Gameplay.Task.TaskEntityBase>");
    b.branch_conditions=Field(b.branch_class,"conditionEntities","System.Collections.Generic.List<Azur.Gameplay.Task.TaskEntityBase>");
    auto* entity_base=Class("Azur.Gameplay.Task","TaskEntityBase");
    b.task_content=Field(entity_base,"m_taskContent","Azur.Gameplay.Task.TaskContentBaseData"); b.entity_complete=Field(entity_base,"m_isComplate","System.Boolean");
    b.task_object_class=Class("Azur.Gameplay.Task","TaskPlayableObject"); b.task_unit=Field(b.task_object_class,"m_PlayableUnit",unit_type);
    const std::array<std::string_view,3> classes{"TaskCondCompletePlayableData","TaskCondPlayableIsFinishData","TaskCondPlayableStepData"};
    for(unsigned i=0;i<classes.size();++i) { b.content_classes[i]=Class("Azur.Gameplay.Task",classes[i]); b.content_ids[i]=Field(b.content_classes[i],i?"<playableID>k__BackingField":"<playableId>k__BackingField","System.Int32"); }
    auto* entities=Class("Lens.Gameplay.Modules.BigWorld","EntityManager");
    b.hero=Method(entities,"get_ControllingHeroEntity",{},"Lens.Gameplay.Modules.BigWorld.EntityHandle",true);
    b.main_player=Method(entities,"get_MainPlayer",{},"Lens.Gameplay.Modules.BigWorld.EntityHandle",true);
    b.all_entities=Method(entities,"GetAllEntities",{},"System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>",true);
    auto* handle=Class("Lens.Gameplay.Modules.BigWorld","EntityHandle");
    b.handle_valid=Method(handle,"IsValid",{},"System.Boolean"); b.handle_entity=Method(handle,"get_entity",{},"Lens.Gameplay.Modules.BigWorld.Entity");
    auto* entity=Class("Lens.Gameplay.Modules.BigWorld","Entity");
    b.entity_data=Field(entity,"data","Lens.Gameplay.Modules.BigWorld.BaseData");
    b.entity_transform=Method(entity,"get_transform",{},"Lens.Gameplay.Modules.BigWorld.RelativeTransform");
    b.transform_position=Method(Class("Lens.Gameplay.Modules.BigWorld","RelativeTransform"),"get_worldPosition",{},"UnityEngine.Vector3");
    auto* data=Class("Lens.Gameplay.Modules.BigWorld","BaseData");
    b.config_id=Field(data,"<configId>k__BackingField","System.Int32"); b.entity_id=Method(data,"get_entityId",{},"System.Int32");
    b.map=Field(Class("Azur.Gameplay.World.Service","SceneService"),"map","Azur.Gameplay.World.Service.Map.MapService");
    auto* map=Class("Azur.Gameplay.World.Service.Map","MapService");
    b.objects_of_type=Method(map,"GetObjectsIdByType",{"Lens.Gameplay.Modules.Azur.EWorldObjectType"},int_list);
    b.object_complete=Method(map,"IsObjectComplete",{"System.Int32"},"System.Boolean");
    b.interact=Method(map,"TryInteractObject",{"System.Int32","System.Int32","System.Boolean","Protocal.Cs.WorldObjInteractType","System.Boolean","Azur.Gameplay.Core.Net.OnNetMsgCallback","System.Int32","System.Int32","Protocal.Cs.ExtWorldContext","System.UInt32","System.UInt32"},"System.Void");
    b.normal_interact=Enum(Class("Protocal.Cs","WorldObjInteractType"),"InteractNormal");
    auto* world_types=Class("Lens.Gameplay.Modules.Azur","EWorldObjectType");
    const std::array<std::string_view,4> names{"PuzzleItem","PuzzleChestItem","PetPuzzleAttrItem","PetPuzzleTalkItem"};
    for(unsigned i=0;i<names.size();++i) b.mechanism_types[i]=Enum(world_types,names[i]);
}
// 0x18000BA10 + 0x180009060: collect task-owned playable IDs before selection.
std::unordered_set<int> TaskIds() {
    auto& b=state->b; std::unordered_set<int> ids;
    auto* manager=Static(b.task_manager); if(!manager) return ids; ManagedRoot manager_root(Api(),manager);
    for(const auto& item:Collect(Call(b.task_objects,manager))) if(Is(item->Get(),b.task_object_class))
        if(auto* unit=Read(item->Get(),b.task_unit)) ids.insert(Unbox<int>(Call(b.id,unit)));
    auto* core=Read(manager,b.task_core);
    for(const auto& handle:Collect(Read(core,b.task_handles),64)) {
        if(!Is(handle->Get(),b.handler_class)) continue;
        for(const auto& group:Collect(Read(handle->Get(),b.active_tasks))) {
            for(const auto& node:Collect(Read(group->Get(),b.task_nodes),32)) {
                if(Read<bool>(node->Get(),b.node_complete)) continue;
                void* conditions=Is(node->Get(),b.condition_class)?b.conditions:Is(node->Get(),b.branch_class)?b.branch_conditions:nullptr;
                if(!conditions) continue;
                for(const auto& entity:Collect(Read(node->Get(),conditions),32)) {
                    if(Read<bool>(entity->Get(),b.entity_complete)) continue;
                    auto* content=Read(entity->Get(),b.task_content);
                    for(unsigned i=0;i<b.content_classes.size();++i)
                        if(Is(content,b.content_classes[i])) ids.insert(Read<int>(content,b.content_ids[i]));
                }
            }
        }
    }
    return ids;
}
bool Blocked() {
    auto& b=state->b;
    if(Unbox<bool>(Call(b.loading))) return true;
    if(auto* story=Static(b.story)) { ManagedRoot root(Api(),story); if(Unbox<bool>(Call(b.story_playing,story))) return true; }
    if(auto* dungeon=Static(b.dungeon)) {
        ManagedRoot root(Api(),dungeon);
        if(Unbox<bool>(Call(b.dungeon_task,dungeon)) || Unbox<bool>(Call(b.dungeon_instance,dungeon)) || Unbox<int>(Call(b.dungeon_id,dungeon))>0) return true;
    }
    return false;
}
bool Finished(Obj* unit) { return Unbox<bool>(Call(state->b.finished,nullptr,{unit})) || Unbox<bool>(Call(state->b.has_finished,nullptr,{unit})); }
bool Claimed(Obj* unit) { return Unbox<bool>(Call(state->b.claimed,nullptr,{unit})); }
bool Running(Obj* manager,int id) { return Unbox<bool>(Call(state->b.running,manager,{&id})); }
bool CanStart(Obj* unit) {
    if(!Unbox<bool>(Call(state->b.initialized,unit))) return false;
    bool tip=false; return Unbox<bool>(Call(state->b.can_start,unit,{&tip}));
}
bool Eligible(Obj* unit,const std::unordered_set<int>& task_ids) {
    if(!unit) return false; auto& b=state->b;
    int id=Unbox<int>(Call(b.id,unit));
    if(id<=0 || task_ids.contains(id) || Unbox<int>(Call(b.worldmap_id,unit))<=0 || Unbox<int>(Call(b.reason,unit))!=b.worldmap_reason) return false;
    auto* config=Call(b.config,unit); if(!config) return false; ManagedRoot root(Api(),config);
    const auto steps=Api().String(Call(b.step_rewards,config));
    // The original skips ASCII whitespace before deciding whether step rewards exist.
    if(steps.find_first_not_of(" \t\r\n")!=std::string::npos) return false;
    return !profile.excluded.contains(Unbox<int>(Call(b.type,config)));
}
Objects Units(Obj* manager) {
    Objects result; std::unordered_set<int> ids;
    for(auto* field:{state->b.running_units,state->b.units}) {
        for(auto& unit:Collect(Read(manager,field)))
            if(ids.insert(Unbox<int>(Call(state->b.id,unit->Get()))).second) result.push_back(std::move(unit));
    }
    return result;
}
Vec3 EntityPosition(Obj* entity) {
    auto* transform=Call(state->b.entity_transform,entity); if(!transform) Fail("Puzzle entity has no transform");
    ManagedRoot root(Api(),transform); return Unbox<Vec3>(Call(state->b.transform_position,transform));
}
Vec3 PlayerPosition() {
    auto& b=state->b;
    for(auto* method:{b.hero,b.main_player}) {
        auto* handle=Call(method); if(!handle) continue; ManagedRoot root(Api(),handle);
        if(!Unbox<bool>(Call(b.handle_valid,handle))) continue;
        if(auto* entity=Call(b.handle_entity,handle)) { ManagedRoot entity_root(Api(),entity); return EntityPosition(entity); }
    }
    Fail("Puzzle player entity is not active");
}
double Distance(Vec3 a,Vec3 b) {
    const double x=double(a.x)-b.x,y=double(a.y)-b.y,z=double(a.z)-b.z; return x*x+y*y+z*z;
}
std::uint32_t FinishResult(Obj* unit) {
    auto* config=Call(state->b.config,unit); if(!config) Fail("Puzzle configuration is unavailable"); ManagedRoot root(Api(),config);
    int result{}; for(int score:Integers(Call(state->b.scores,config),32)) result=std::max(result,score); return static_cast<std::uint32_t>(result);
}
bool Claim(Obj* unit,std::uint64_t now) {
    if(!Finished(unit) || Claimed(unit)) return false;
    if(state->last_claim && now-state->last_claim<850) return false;
    auto* config=Call(state->b.config,unit); if(!config) return false; ManagedRoot config_root(Api(),config);
    auto* rewards=Call(state->b.status_rewards,config); if(!rewards) return false; ManagedRoot rewards_root(Api(),rewards);
    const int count=std::min(Count(rewards),32); if(count<=0) return false;
    auto* klass=Api().object_get_class(rewards);
    auto* ctor=Method(klass,".ctor",{},"System.Void"); auto* add=Method(klass,"Add",{"System.Int32"},"System.Void");
    auto* indices=Api().object_new(klass); if(!indices) Fail("Puzzle reward index allocation failed"); ManagedRoot indices_root(Api(),indices);
    Call(ctor,indices); for(int i=0;i<count;++i) Call(add,indices,{&i});
    int all=-1; bool result=Unbox<bool>(Call(state->b.claim,nullptr,{unit,indices,&all,nullptr}));
    state->last_claim=now; return result;
}
void Finish(Obj* unit,const Pending& pending) {
    int step{}; auto result=pending.result;
    Call(state->b.finish,nullptr,{unit,&step,nullptr,&result});
}
bool Start(Obj* manager,Obj* unit,bool manual,std::uint64_t now) {
    const int id=Unbox<int>(Call(state->b.id,unit));
    if(Finished(unit)) return state->claim_rewards && Claim(unit,now);
    const auto result=FinishResult(unit);
    bool running=Running(manager,id);
    if(running && manual) {
        Pending pending{2,id,result,state->claim_rewards,now,now+650}; Finish(unit,pending);
        state->pending=pending; state->last_auto=now; return true;
    }
    if(!running) {
        if(!CanStart(unit)) return false;
        bool started=false;
        // 0x18007ADA0 falls back to the helper after a rejected or throwing manager call.
        try { started=Unbox<bool>(Call(state->b.start,manager,{unit,nullptr})); }
        catch(const std::exception& e) { state->error=e.what(); }
        if(!started) {
            try { started=Unbox<bool>(Call(state->b.start_helper,nullptr,{unit,nullptr})); }
            catch(const std::exception& e) { state->error=e.what(); }
        }
        if(!started && !Running(manager,id)) return false;
    }
    const double delay=running?std::min(state->delay,0.8):state->delay;
    state->pending={1,id,result,state->claim_rewards,now,now+static_cast<std::uint64_t>(delay*1000)};
    state->last_auto=now; return true;
}
bool ActivateNearby(Vec3 player) {
    auto& b=state->b; auto* service=Static(b.service); if(!service) return false; ManagedRoot service_root(Api(),service);
    auto* map=Read(service,b.map); if(!map) return false; ManagedRoot map_root(Api(),map);
    std::unordered_set<int> ids;
    for(int type:b.mechanism_types) for(int id:Integers(Call(b.objects_of_type,map,{&type}))) if(id>0) ids.insert(id);
    int activated{};
    for(const auto& handle:Collect(Call(b.all_entities),512)) {
        if(!Unbox<bool>(Call(b.handle_valid,handle->Get()))) continue;
        auto* entity=Call(b.handle_entity,handle->Get()); if(!entity) continue; ManagedRoot entity_root(Api(),entity);
        auto* data=Read(entity,b.entity_data); if(!data) continue; ManagedRoot data_root(Api(),data);
        int id=Read<int>(data,b.config_id);
        if(!ids.contains(id) || Unbox<bool>(Call(b.object_complete,map,{&id})) || Distance(EntityPosition(entity),player)>state->range*state->range) continue;
        int entity_id=Unbox<int>(Call(b.entity_id,data)),zero{}; bool no=false; std::uint32_t zero32{}; int interact=b.normal_interact;
        Call(b.interact,map,{&id,&entity_id,&no,&interact,&no,nullptr,&zero,&zero,nullptr,&zero32,&zero32});
        if(++activated==4) break;
    }
    return activated!=0;
}
// Original selection gives any running playable precedence over distance-limited idle ones.
bool Select(Obj* manager,bool manual,int worldmap_id,std::uint64_t now,bool worldmap_lookup=false) {
    const auto tasks=TaskIds(); const Vec3 player=PlayerPosition(); auto units=Units(manager);
    Obj* best{}; double best_distance=state->range*state->range; Obj* best_running{}; double running_distance=INFINITY;
    for(const auto& root:units) {
        auto* unit=root->Get(); if(!Eligible(unit,tasks)) continue;
        const int id=Unbox<int>(Call(state->b.id,unit));
        if(!manual && state->attempted.contains(id)) continue;
        if(Finished(unit) && (!manual || !state->claim_rewards || Claimed(unit))) continue;
        if(worldmap_id>0 && Unbox<int>(Call(state->b.worldmap_id,unit))==worldmap_id) { best=unit; best_running=nullptr; break; }
        const double distance=Distance(Unbox<Vec3>(Call(state->b.position,unit)),player);
        const bool running=Running(manager,id);
        if(!worldmap_lookup && running && distance<running_distance) {
            best_running=unit; running_distance=distance;
            if(!manual) break;
        }
        if(distance<=best_distance && (running || CanStart(unit) || Finished(unit))) { best=unit; best_distance=distance; }
    }
    if(best_running) best=best_running;
    if(!best) return manual && !worldmap_lookup && ActivateNearby(player);
    state->attempted.insert(Unbox<int>(Call(state->b.id,best)));
    return Start(manager,best,manual,now);
}
bool ExplorationBusy() {
    if(!state->lua) return false;
    std::string ready;
    if(!state->lua->Ready(ready)) return false;
    std::string result,error;
    if(!state->lua->Evaluate("local s=rawget(_G,'__kibo_exp'); return (s and s.running) and 'busy' or 'idle'",result,error)) Fail(error);
    return result=="busy";
}
void TickAt(std::uint64_t now) {
    if(Blocked()) { if(state->pending.phase==1) state->pending={}; return; }
    // Player validity is checked before progressing, as in original frame snapshot.
    PlayerPosition();
    auto* manager=Static(state->b.manager); if(!manager) { state->pending={}; return; } ManagedRoot manager_root(Api(),manager);
    auto& pending=state->pending;
    if(pending.phase) {
        if(now-pending.started>11000) { pending={}; return; }
        auto* unit=Call(state->b.get_unit,manager,{&pending.id}); if(!unit) { pending={}; return; } ManagedRoot root(Api(),unit);
        if(pending.phase==2) {
            if(now<pending.due) return;
            if(pending.claim) Claim(unit,now);
            state->last_auto=now; pending={}; return;
        }
        if(!Eligible(unit,TaskIds())) { pending={}; return; }
        if(Finished(unit)) { pending.phase=2; pending.due=now+300; return; }
        if(now>=pending.due && Running(manager,pending.id)) {
            Finish(unit,pending); pending.phase=2; pending.due=now+650; pending.started=now; state->last_auto=now; return;
        }
        if(now-pending.started>4500) pending={};
        return;
    }
    if(!state->automatic || ++state->frames%20 || now-state->last_auto<2500 || world_map::Pending() || ExplorationBusy()) return;
    Select(manager,false,0,now);
}
// Optional display metadata is retried independently from the gameplay bindings.
void BindNames(){
    auto& b=state->b;
    auto bind=[&](const void*& target,std::string_view ns,std::string_view klass,std::string_view name,std::initializer_list<std::string_view> args,std::string_view result,bool stat=false){
        if(!target)if(auto* type=Api().FindClass(ns,klass))target=Api().FindMethod(type,name,{args.begin(),args.size()},result,stat);
    };
    bind(b.proxy,"Lens.Gameplay.Modules.Azur","AzurWorld","get_proxyCenter",{},"Azur.Gameplay.World.Proxy.ProxyManager",true);
    bind(b.scene,"Azur.Gameplay.World.Proxy","ProxyManager","get_curWorldId",{},"System.Int32");
    bind(b.worldmap_data,"Azur.Gameplay.Table","TDWorldmapTable","GetData",{"System.Int32","System.Int32"},"Azur.Gameplay.Table.TDWorldmap",true);
    bind(b.spawner_id,"Azur.Gameplay.Table","TDWorldmap","get_spawnerId",{},"System.Int32");
    bind(b.spawner_data,"Azur.Gameplay.Table","TDWorldSpawnerTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDWorldSpawner",true);
    bind(b.spawner_name,"Azur.Gameplay.Table","TDWorldSpawner","get_name",{},"Lens.Gameplay.Modules.BigWorld.Config.LangString");
    bind(b.language,"Lens.Gameplay.Modules.BigWorld.Config","LangString","get_value",{},"System.String");
}
std::string UnitName(int worldmap_id,int scene){
    auto& b=state->b;
    if(!b.worldmap_data||!b.spawner_id||!b.spawner_data||!b.spawner_name||!b.language)return {};
    auto* map=Call(b.worldmap_data,nullptr,{&worldmap_id,&scene});if(!map)return {};ManagedRoot map_root(Api(),map);
    int spawner_id=Unbox<int>(Call(b.spawner_id,map));if(spawner_id<=0)return {};
    bool log=false;auto* spawner=Call(b.spawner_data,nullptr,{&spawner_id,&log});if(!spawner)return {};ManagedRoot spawner_root(Api(),spawner);
    auto* name=Call(b.spawner_name,spawner);if(!name)return {};ManagedRoot name_root(Api(),name);
    auto* text=Call(b.language,name);if(!text)return {};ManagedRoot text_root(Api(),text);return Api().String(text);
}
constexpr std::array<std::string_view,15> keys{"autoPuzzle","puzzleRange","puzzleDelay","puzzleClaimRewards","puzzleSolve","puzzleId","puzzleSolveId","puzzleWorldmapId","puzzleSolveWorldmap","puzzleClearAttempts","puzzleClaimNearby","puzzleActivateNearby","puzzleCancel","puzzleList","puzzleClaimId"};
}
bool LoadProfile(const std::filesystem::path& path,std::string& error) {
    error.clear(); if(state) { error="Puzzle profile cannot change after initialization"; return false; }
    try {
        std::ifstream input(path); if(!input) Fail("Cannot open puzzle compatibility profile");
        nlohmann::json json; input>>json;
        if(json.at("schemaVersion")!=1 || !json.at("excludedPlayableTypes").is_array() || json.at("excludedPlayableTypes").empty()) Fail("Invalid puzzle compatibility profile");
        Profile next;
        const auto read_excluded = [](const nlohmann::json& values, std::unordered_set<int>& excluded) {
            if(!values.is_array() || values.empty()) Fail("Puzzle excluded types are invalid");
            for(const auto& value:values) {
                if(!value.is_number_integer()) Fail("Puzzle excluded type is not an integer");
                const int type=value.get<int>(); if(type<0 || !excluded.insert(type).second) Fail("Invalid or duplicate puzzle excluded type");
            }
        };
        read_excluded(json.at("excludedPlayableTypes"),next.excluded);
        if(const auto evidence=json.find("jpEvidence");evidence!=json.end()) {
            if(!evidence->is_object()) Fail("JP puzzle build evidence is invalid");
            next.jp_profile_id=evidence->value("id",std::string{});
            next.jp_source_sha256=evidence->value("sourceSha256",std::string{});
            if(!next.jp_profile_id.starts_with("jp-") || next.jp_source_sha256.size()!=64) Fail("JP puzzle build identity is invalid");
            read_excluded(evidence->at("excludedPlayableTypes"),next.jp_excluded);
        }
        next.loaded=true; profile=std::move(next); profile_error.clear(); return true;
    } catch(const std::exception& e) { profile={}; profile_error=error=e.what(); return false; }
}
bool Initialize(Il2cpp& api,std::string& error) {
    error.clear(); if(!api.IsGameThread()) { error="Puzzle initialization requires the Game domain"; return false; }
    if(state&&state->api!=&api) { error="Stop puzzle before replacing its IL2CPP runtime"; return false; }
    if(state&&state->available) return true;
    if(!state) {state=std::make_unique<State>();state->api=&api;}
    // Bind only reads metadata. A failed first attempt owns no game objects or
    // hooks, so rebuild its partial bindings when the game assemblies arrive.
    state->b={};state->error.clear();
    try {
        if(!profile.loaded) Fail(profile_error);
        if(api.IsJapaneseProcess()) {
            if(profile.jp_profile_id!=api.MatchedProfileId() ||
               !cabbird::ConstantTimeHexEqual(profile.jp_source_sha256,api.MatchedProfileSha256()))
                Fail("Puzzle profile does not match the JP GameAssembly.dll build");
            profile.excluded=profile.jp_excluded;
        }
        Bind(); state->available=true; return true;
    }
    catch(const std::exception& e) { state->b={};state->error=error=e.what(); return false; }
}
bool Initialize(Il2cpp& api,LuaBridge& lua,std::string& error) {
    if(state&&state->available&&state->lua&&state->lua!=&lua) {error="Stop puzzle before replacing its Lua bridge";return false;}
    const bool result=Initialize(api,error); if(state&&state->api==&api&&api.IsGameThread()) state->lua=&lua; return result;
}
PuzzleSnapshot ReadSnapshot(){
    PuzzleSnapshot result;
    if(!state){result.error="Puzzle module is not initialized";return result;}
    if(!state->api->IsGameThread()){result.error="Puzzle snapshots require the Game domain";return result;}
    result.available=state->available;result.pending_id=state->pending.phase?state->pending.id:0;result.error=state->error;
    if(!state->available)return result;
    try{
        result.blocked=Blocked();if(result.blocked)return result;
        auto* manager=Static(state->b.manager);if(!manager)Fail("Playable manager is not active");ManagedRoot manager_root(Api(),manager);
        const auto tasks=TaskIds();const auto player=PlayerPosition();const double radius=std::max(120.0,state->range+40);
        int scene{};
        try{
            BindNames();
            if(state->b.proxy&&state->b.scene)if(auto* proxy=Call(state->b.proxy)){ManagedRoot root(Api(),proxy);scene=Unbox<int>(Call(state->b.scene,proxy));}
        }catch(const std::exception&){} // Optional display names cannot invalidate the playable list.
        for(const auto& root:Units(manager)){
            auto* unit=root->Get();if(!Eligible(unit,tasks))continue;
            UnitSnapshot item;item.id=Unbox<int>(Call(state->b.id,unit));item.worldmap_id=Unbox<int>(Call(state->b.worldmap_id,unit));
            item.running=Running(manager,item.id);const auto pos=Unbox<Vec3>(Call(state->b.position,unit));
            item.distance=std::sqrt(Distance(pos,player));if(!item.running&&item.distance>radius)continue;
            item.x=pos.x;item.y=pos.y;item.z=pos.z;item.finished=Finished(unit);item.rewards_claimed=Claimed(unit);
            item.settling=result.pending_id==item.id;item.eligible=true;
            if(auto* config=Call(state->b.config,unit)){ManagedRoot config_root(Api(),config);item.type=Unbox<int>(Call(state->b.type,config));}
            try{item.name=UnitName(item.worldmap_id,scene);}catch(const std::exception&){}
            if(item.name.empty())item.name="解密 "+std::to_string(item.type)+" #"+std::to_string(item.id);
            item.status=item.settling?"结算中":item.finished?(item.rewards_claimed?"已完成":"待领奖"):item.running?"进行中":"未开始";
            result.items.push_back(std::move(item));
        }
        std::sort(result.items.begin(),result.items.end(),[](const auto& a,const auto& b){return a.running!=b.running?a.running:a.distance!=b.distance?a.distance<b.distance:a.id<b.id;});
        result.items_known=true;
    }catch(const std::exception& e){result.items.clear();result.error=e.what();}
    return result;
}
bool ActionForUnit(std::string_view action,int id,std::string& error){
    error.clear();try{
        Game();if(action!="solve"&&action!="claim")Fail("Unknown puzzle unit action");
        if(id<=0)Fail("Select a positive playable ID");if(!state->available)Fail(state->error);
        if(Blocked())Fail("Puzzle action is unavailable during loading, story, or dungeon tasks");
        if(state->pending.phase)Fail("A puzzle is still settling");
        auto* manager=Static(state->b.manager);if(!manager)Fail("Playable manager is not active");ManagedRoot manager_root(Api(),manager);
        auto* unit=Call(state->b.get_unit,manager,{&id});if(!unit)Fail("Playable is no longer active");ManagedRoot root(Api(),unit);
        if(!Eligible(unit,TaskIds()))Fail("Playable is task-owned or excluded by the original puzzle filter");
        const auto now=GetTickCount64();
        if(action=="claim"){
            if(!Finished(unit))Fail("Playable is not finished");if(Claimed(unit))Fail("Playable rewards are already claimed");
            if(!Claim(unit,now))Fail("Playable did not accept the reward request");
        }else{
            if(!Start(manager,unit,true,now))Fail("Playable did not accept the solve request");state->attempted.insert(id);
        }
        ;return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool Owns(std::string_view key) { return std::find(keys.begin(),keys.end(),key)!=keys.end(); }
bool Available(std::string_view key) { return Owns(key) && state && state->available; }
std::string Reason(std::string_view key) {
    if(!Owns(key)) return "Unknown puzzle feature";
    return state?state->error:"Puzzle module is not initialized";
}
bool Set(std::string_view key,double value,std::string& error) {
    error.clear(); try {
        Game(); if(!std::isfinite(value)) Fail("Puzzle setting is not finite");
        if(key=="autoPuzzle") {
            if(value!=0 && value!=1) Fail("Puzzle toggle must be Boolean");
            if(value && !state->available) Fail(state->error);
            if(state->automatic && !value) state->pending={};
            state->automatic=value!=0;
        } else if(key=="puzzleClaimRewards") { if(value!=0 && value!=1) Fail("Puzzle toggle must be Boolean");if(value&&!state->available)Fail(state->error.empty()?"Puzzle metadata is not initialized":state->error);state->claim_rewards=value!=0; }
        else if(key=="puzzleRange") state->range=std::clamp(value,5.0,200.0);
        else if(key=="puzzleDelay") state->delay=std::clamp(value,0.2,8.0);
        else if(key=="puzzleId" || key=="puzzleWorldmapId") {
            if(value<0 || value>2147483647 || std::floor(value)!=value) Fail("Puzzle ID is outside Int32 range");
            (key=="puzzleId"?state->selected_id:state->selected_worldmap)=static_cast<int>(value);
        } else Fail("Unknown puzzle setting");
        ;return true;
    } catch(const std::exception& e) { error=e.what();return false; }
}
bool Action(std::string_view key,std::string& error) {
    if(key=="puzzleSolveId"||key=="puzzleClaimId")return ActionForUnit(key=="puzzleClaimId"?"claim":"solve",state?state->selected_id:0,error);
    error.clear(); try {
        Game();
        if(key=="puzzleCancel") { state->pending={};return true; }
        if(key=="puzzleClearAttempts") { state->attempted.clear();return true; }
        if(!state->available) Fail(state->error);
        if(Blocked()) Fail("Puzzle action is unavailable during loading, story, or dungeon tasks");
        auto* manager=Static(state->b.manager); if(!manager) Fail("Playable manager is not active"); ManagedRoot manager_root(Api(),manager);
        if(key=="puzzleList") {
            const auto tasks=TaskIds(); const auto player=PlayerPosition();
            struct Item { int id,worldmap; double distance; bool running,finished,claimed,pending; };
            std::vector<Item> items;
            for(const auto& unit:Units(manager)) {
                if(!Eligible(unit->Get(),tasks)) continue;
                const int id=Unbox<int>(Call(state->b.id,unit->Get()));
                const bool running=Running(manager,id);
                const double distance=Distance(Unbox<Vec3>(Call(state->b.position,unit->Get())),player);
                if(!running && distance>state->range*state->range) continue;
                const bool finished=Finished(unit->Get());
                items.push_back({id,Unbox<int>(Call(state->b.worldmap_id,unit->Get())),std::sqrt(distance),running,finished,finished&&Claimed(unit->Get()),state->pending.phase!=0&&state->pending.id==id});
            }
            std::sort(items.begin(),items.end(),[](const auto& a,const auto& b){return a.running!=b.running?a.running:a.distance<b.distance;});
            std::ostringstream output; output<<std::fixed<<std::setprecision(1);
            for(const auto& item:items) output<<item.id<<" / map "<<item.worldmap<<" / "<<item.distance<<" m / "<<(item.pending?"pending":item.running?"running":item.claimed?"claimed":item.finished?"reward ready":"ready")<<'\n';
            error=items.empty()?"No eligible nearby puzzles":output.str();return true;
        }
        const auto now=GetTickCount64(); bool done{};
        if(key=="puzzleSolve") done=Select(manager,true,0,now);
        else if(key=="puzzleSolveWorldmap") done=Select(manager,true,state->selected_worldmap,now,true);
        else if(key=="puzzleActivateNearby") done=ActivateNearby(PlayerPosition());
        else if(key=="puzzleClaimNearby") {
            const auto player=PlayerPosition(); const auto tasks=TaskIds();
            for(const auto& unit:Units(manager)) if(Eligible(unit->Get(),tasks) && Distance(Unbox<Vec3>(Call(state->b.position,unit->Get())),player)<=state->range*state->range && Claim(unit->Get(),now)) { done=true; break; }
        } else Fail("Unknown puzzle action");
        if(!done) error="No eligible nearby puzzle accepted the action";return done;
    } catch(const std::exception& e) { error=e.what();return false; }
}
void Tick() {
    if(!state || !state->available || !state->api->IsGameThread() || (!state->automatic && !state->pending.phase)) return;
    try { TickAt(GetTickCount64()); state->error.clear(); } catch(const std::exception& e) { state->pending={}; state->error=e.what(); }
}
bool Stop(std::string& error) {
    error.clear(); if(!state) return true;
    if(!state->api->IsGameThread()) { error="Puzzle cleanup requires the Game domain"; return false; }
    // No game flags/hooks are modified persistently; cancel pending requests and release metadata state.
    state.reset(); return true;
}
}
