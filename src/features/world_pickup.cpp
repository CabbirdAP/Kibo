#include "kibo/features/world_pickup.hpp"
#include "kibo/features/movement.hpp"
#include "kibo/features/world.hpp"
#include "kibo/features/world_map.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/lua_bridge.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <charconv>
#include <set>
#include <cstring>
#include <iomanip>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>
namespace kibo::pickup {
namespace {
using Obj=ManagedObject;using Method=const void*;
constexpr auto BW="Lens.Gameplay.Modules.BigWorld";
constexpr auto WI="Azur.Gameplay.World.WorldInteract";
Il2cpp* api{};LuaBridge* lua{};
std::map<std::string,Method,std::less<>> methods;
std::map<std::string,std::string,std::less<>> reasons;
struct ClassBinding{std::string namespc,name;void* klass{};};
std::vector<ClassBinding> classes;
void* Class(std::string_view namespc,std::string_view name){
    for(const auto& binding:classes)if(binding.namespc==namespc&&binding.name==name)return binding.klass;
    auto* klass=api->FindClass(namespc,name);
    if(klass)classes.push_back({std::string(namespc),std::string(name),klass});
    return klass;
}
std::string runtime_error;
bool initialized{},enabled{},items{true},breakable{true},chests{true},oculus{true},books{true},home{true},lua_used{};
float range{10},interval{0.5f};unsigned budget{3};ULONGLONG next_tick{};
constexpr std::array<std::string_view,8> keys{"material","pet","currency","building","egg","equipment","quest","tool"};
constexpr std::array<std::string_view,8> enum_names{"CommonItem","Pet","Currency","HomeBuilding","PetEgg","Accessory","TaskItem","CollectionTool"};
std::array<bool,8> filters{true,false,true,false,false,true,false,true};
std::array<int,8> item_types{},chest_world_types{};std::array<int,2> chest_direct{};std::array<int,3> chest_classified{};
std::size_t chest_direct_count{2},chest_classified_count{3},chest_world_type_count{8};
int book_type{},voice_type{},click_reason{},normal_interact{},last_world{};
std::map<int,int> item_categories;
std::map<int,ULONGLONG> item_due,book_due,lua_exclude_due;std::set<int> lua_active_ids;
void* item_class{};void* world_data_class{};void* net_ignore_field{};
std::array<int,3> ignore_codes{};
std::vector<int> owned_errors;
void Require(bool condition,std::string_view message){if(!condition)throw std::runtime_error(std::string(message));}
void Game(){Require(api&&api->IsGameThread(),"Pickup requires the Unity game thread");}
Method M(std::string_view key){auto it=methods.find(key);Require(it!=methods.end()&&it->second,"Pickup metadata is unavailable: "+std::string(key));return it->second;}
Method Resolve(void* klass,std::string_view name,std::initializer_list<std::string_view> args,std::string_view result,bool stat=false){return api->FindMethod(klass,name,std::span(args.begin(),args.size()),result,stat);}
void Bind(std::string key,void* klass,std::string_view name,std::initializer_list<std::string_view> args,std::string_view result,bool stat=false){auto [it,inserted]=methods.try_emplace(std::move(key),nullptr);if(!it->second)it->second=Resolve(klass,name,args,result,stat);}
Obj* Invoke(Method method,Obj* self=nullptr,std::initializer_list<void*> args={}){
    Require(method!=nullptr,"Pickup method is unavailable");void* instance=self;
    if(self&&api->class_is_valuetype(api->object_get_class(self)))instance=api->object_unbox(self);
    std::string error;auto* result=api->Invoke(method,instance,args.size()?const_cast<void**>(args.begin()):nullptr,error);Require(error.empty(),error);return result;
}
Obj* Call(std::string_view key,Obj* self=nullptr,std::initializer_list<void*> args={}){return Invoke(M(key),self,args);}
template<class T>T Unbox(Obj* result){Require(result!=nullptr,"Pickup value was null");auto* c=api->object_get_class(result);std::uint32_t align{};Require(api->class_is_valuetype(c)&&api->class_value_size(c,&align)==sizeof(T),"Pickup value size mismatch");T value{};std::memcpy(&value,api->object_unbox(result),sizeof(T));return value;}
template<class T>T Value(std::string_view key,Obj* self=nullptr,std::initializer_list<void*> args={}){return Unbox<T>(Call(key,self,args));}
void* Field(Obj* self,std::string_view name,std::string_view type){Require(self!=nullptr,"Pickup object is unavailable");auto* f=api->FindField(api->object_get_class(self),name,type,false);Require(f!=nullptr,"Incompatible pickup field: "+std::string(name));return f;}
template<class T>T Read(Obj* self,std::string_view name,std::string_view type){auto* f=Field(self,name,type);auto* c=api->class_from_type(api->field_get_type(f));std::uint32_t align{};Require(api->class_is_valuetype(c)?api->class_value_size(c,&align)==sizeof(T):sizeof(T)==sizeof(Obj*),"Pickup field size mismatch");T value{};api->field_get_value(self,f,&value);return value;}
Obj* Ref(Obj* self,std::string_view name){return Read<Obj*>(self,name,"@ref");}
struct Root{
    void* handle{};Root()=default;explicit Root(Obj* value){Reset(value);}Root(const Root&)=delete;Root&operator=(const Root&)=delete;
    Root(Root&& other)noexcept:handle(std::exchange(other.handle,nullptr)){}Root&operator=(Root&& other)noexcept{if(this!=&other){Reset();handle=std::exchange(other.handle,nullptr);}return *this;}
    ~Root(){Reset();}Obj* Get()const{return handle?api->gchandle_get_target(handle):nullptr;}
    void Reset(Obj* value=nullptr){if(handle)api->gchandle_free(handle);handle=value?api->gchandle_new(value,false):nullptr;Require(!value||handle,"Could not retain pickup object");}
};
Root error_set;
struct Vec3{float x{},y{},z{};};
std::vector<Root> Snapshot(Obj* collection,int limit,bool dictionary=false){
    std::vector<Root> values;if(!collection)return values;Root owner(collection);
    if(dictionary)owner.Reset(Invoke(Resolve(api->object_get_class(collection),"get_Values",{},"@ref"),collection));
    auto* klass=api->object_get_class(owner.Get());auto begin=Resolve(klass,"GetEnumerator",{},"@value");if(!begin)begin=Resolve(klass,"GetEnumerator",{},"@ref");
    Root iterator(Invoke(begin,owner.Get()));Require(iterator.Get()!=nullptr,"Pickup enumerator was null");auto* it_class=api->object_get_class(iterator.Get());
    auto move=Resolve(it_class,"MoveNext",{},"System.Boolean");auto current=Resolve(it_class,"get_Current",{},"@ref");auto dispose=Resolve(it_class,"Dispose",{},"System.Void");
    try{while(static_cast<int>(values.size())<limit&&Unbox<bool>(Invoke(move,iterator.Get())))values.emplace_back(Invoke(current,iterator.Get()));}
    catch(...){if(dispose){try{Invoke(dispose,iterator.Get());}catch(...){}}throw;}
    if(dispose)Invoke(dispose,iterator.Get());return values;
}
bool InstanceOf(Obj* object,void* target){for(auto* c=api->object_get_class(object);c;c=api->class_get_parent(c))if(c==target)return true;return false;}
int EnumValue(void* klass,std::string_view name){Require(klass&&api->TypeMatches(api->class_get_type(klass),"@enum32"),"Pickup enum is not 32-bit");auto* f=api->FindField(klass,name,"@enum32",true);Require(f!=nullptr,"Pickup enum constant is unavailable: "+std::string(name));int value{};api->field_static_get_value(f,&value);return value;}
bool Near(Vec3 a,Vec3 b){const float x=a.x-b.x,y=a.y-b.y,z=a.z-b.z;return x*x+y*y+z*z<=range*range;}
int Category(int config){
    if(auto it=item_categories.find(config);it!=item_categories.end())return it->second;
    for(std::size_t index=0;index<item_types.size();++index){int type=item_types[index];
        try{Root result(Call("itemConfig",nullptr,{&type,&config}));
            if(result.Get()&&Read<int>(result.Get(),"itemId","System.Int32")==config&&Read<int>(result.Get(),"itemBigType","@enum32")==type){item_categories[config]=static_cast<int>(index);return static_cast<int>(index);}}
        catch(const std::exception& e){runtime_error=e.what();}}
    item_categories[config]=-1;return -1;
}
void RestoreErrors(){
    if(auto* set=error_set.Get()){
        auto remove=Resolve(api->object_get_class(set),"Remove",{"System.Int32"},"System.Boolean");
        while(!owned_errors.empty()){int code=owned_errors.back();Invoke(remove,set,{&code});owned_errors.pop_back();}
    }
    error_set.Reset();
}
void FilterErrors(){
    if(!net_ignore_field)return;Obj* object{};api->field_static_get_value(net_ignore_field,&object);if(object==error_set.Get())return;
    RestoreErrors();if(!object)return;error_set.Reset(object);auto add=Resolve(api->object_get_class(object),"Add",{"System.Int32"},"System.Boolean");
    for(int code:ignore_codes)if(Unbox<bool>(Invoke(add,object,{&code})))owned_errors.push_back(code);
}
void StopLua(){
    if(!lua_used)return;std::string error,result;Require(lua&&lua->Ready(error),error);
    Require(lua->Evaluate("local s=rawget(_G,'__kibo_pick'); return s and s.stop() or 'ok'",result,error),error);Require(!result.starts_with("ERR"),result);lua_used=false;
}
void RefreshLuaActive(int city){
    lua_active_ids.clear();if(!lua)return;std::string error,result;if(!lua->Ready(error))return;
    Require(lua->Evaluate("local s=rawget(_G,'__kibo_pick'); if not s then return '' end; if not s.activeIds then return 'ERR pickup activeIds is unavailable' end; return s.activeIds("+std::to_string(city)+")",result,error),error);
    Require(!result.starts_with("ERR"),result);
    for(std::size_t start=0;start<result.size();){const auto comma=result.find(',',start);const auto end=comma==std::string::npos?result.size():comma;int id{};
        const auto parsed=std::from_chars(result.data()+start,result.data()+end,id);Require(parsed.ec==std::errc{}&&parsed.ptr==result.data()+end&&id>0,"Invalid active pickup map ID");lua_active_ids.insert(id);start=end+1;}
}
bool WorldMapBusy(int id,ULONGLONG now){
    if(id<=0)return false;if(lua_active_ids.contains(id))return true;const auto it=lua_exclude_due.find(id);return it!=lua_exclude_due.end()&&now<it->second;
}
unsigned Items(Obj* map,Vec3 position,ULONGLONG now,unsigned limit){
    if(!limit)return 0;Root list(Call("items"));unsigned sent{};
    auto snapshot=Snapshot(list.Get(),256);
    for(auto& handle:snapshot){
        if(sent>=limit)break;try{if(!handle.Get()||!Value<bool>("valid",handle.Get()))continue;
        Root entity(Call("entity",handle.Get()));if(!entity.Get())continue;Root data(Ref(entity.Get(),"data"));if(!data.Get())continue;
        const int id=Read<int>(data.Get(),"<entityId>k__BackingField","System.Int32");if(id<=0)continue;
        if(InstanceOf(entity.Get(),item_class)&&Read<int>(data.Get(),"<registeredID>k__BackingField","System.Int32")>0)continue;
        if(!Near(Value<Vec3>("position",data.Get()),position))continue;
        const int config=Read<int>(data.Get(),"<configId>k__BackingField","System.Int32");if(config<=0)continue;
        const int category=Category(config);if(category>=0&&!filters[category])continue;
        auto it=item_due.find(id);if(it!=item_due.end()&&now<it->second)continue;
        int item_config=config,entity_id=id,zero=0,kind=normal_interact;bool no=false;std::uint32_t zero_u=0;
        const int worldmap=InstanceOf(data.Get(),world_data_class)?Read<int>(data.Get(),"<worldMapId>k__BackingField","System.Int32"):0;
        if(WorldMapBusy(worldmap,now))continue;item_due[id]=now+2000;
        if(worldmap>0)lua_exclude_due[worldmap]=now+2000;
        try{Call("interactItem",map,{&item_config,&entity_id,&no,&kind,&no,nullptr,&zero,&zero,nullptr,&zero_u,&zero_u});++sent;}
        catch(const std::exception& e){runtime_error=e.what();}
        }catch(const std::exception& e){runtime_error=e.what();}
    }
    return sent;
}
bool AutomationBusy(){
    if(world_map::Pending())return true;
    if(!lua)return false;std::string error,result;if(!lua->Ready(error))return false;
    Require(lua->Evaluate("local s=rawget(_G,'__kibo_exp'); return (s and s.running) and 'busy' or 'idle'",result,error),error);
    Require(!result.starts_with("ERR"),result);return result=="busy";
}
bool InDungeon(){
    Root dungeon(Call("dungeon"));return dungeon.Get()&&(Value<bool>("dungeonTask",dungeon.Get())||Value<bool>("dungeonInstance",dungeon.Get())||Value<int>("dungeonId",dungeon.Get())>0);
}
unsigned Interactions(Obj* map,Vec3 position,ULONGLONG now){
    const bool pick_books=books&&Available("books"),pick_chests=chests&&Available("chests");
    if((!pick_books&&!pick_chests)||InDungeon())return 0;Root manager(Call("interactManager"));if(!manager.Get())return 0;
    Root all(Ref(manager.Get(),"m_AllWorldInteracts"));auto snapshot=Snapshot(all.Get(),4096,true);
    for(auto& value:snapshot){try{auto* object=value.Get();if(!object||!Read<bool>(object,"m_IsEnabled","System.Boolean"))continue;
        const int id=Value<int>("sid",object);if(id<=0)continue;auto it=book_due.find(id);if(it!=book_due.end()&&now<it->second)continue;
        const bool can_trigger=Value<bool>("canTrigger",object);const int type=Value<int>("interactType",object);Root action(Ref(object,"m_Action"));
        bool selected=pick_books&&can_trigger&&(type==book_type||type==voice_type);
        if(selected&&type==voice_type&&action.Get()&&Read<bool>(action.Get(),"m_Played","System.Boolean"))selected=false;
        int worldmap=0;
        const bool direct=std::find(chest_direct.begin(),chest_direct.begin()+static_cast<std::ptrdiff_t>(chest_direct_count),type)!=chest_direct.begin()+static_cast<std::ptrdiff_t>(chest_direct_count);
        const bool classified=std::find(chest_classified.begin(),chest_classified.begin()+static_cast<std::ptrdiff_t>(chest_classified_count),type)!=chest_classified.begin()+static_cast<std::ptrdiff_t>(chest_classified_count);
        if(pick_chests&&(direct||classified)){
            Root host(action.Get()?Call("actionHost",action.Get()):nullptr);Root entity(host.Get()?Call("hostEntity",host.Get()):nullptr);Root data(entity.Get()?Ref(entity.Get(),"worldData"):nullptr);
            if(data.Get()){
                worldmap=Read<int>(data.Get(),"<worldMapId>k__BackingField","System.Int32");
                const int world_type=Read<int>(data.Get(),"<worldType>k__BackingField","@enum32");
                const auto end=chest_world_types.begin()+static_cast<std::ptrdiff_t>(chest_world_type_count);
                selected=direct||std::find(chest_world_types.begin(),end,world_type)!=end;
            }else if(direct)selected=can_trigger;
        }
        if(!selected)continue;
        if(worldmap>0){if(WorldMapBusy(worldmap,now)||Value<bool>("objectComplete",map,{&worldmap})||!Value<bool>("objectActive",map,{&worldmap}))continue;}
        else if(!can_trigger)continue;
        if(!Near(Value<Vec3>("interactPosition",object),position))continue;int reason=click_reason;
        book_due[id]=now+3500;if(worldmap>0)lua_exclude_due[worldmap]=now+3500;
        try{if(can_trigger)Call("trigger",object,{&reason});else if(action.Get())Call("actionTrigger",action.Get(),{&reason});else continue;return 1;}
        catch(const std::exception& e){runtime_error=e.what();}
        }catch(const std::exception& e){runtime_error=e.what();}
    }
    return 0;
}
void LuaTick(unsigned remaining){
    if(!lua||!remaining)return;std::string error,result;if(!lua->Ready(error))return;
    std::ostringstream code;code.imbue(std::locale::classic());
    code<<"local s=rawget(_G,'__kibo_pick'); if not s then return 'missing' end ";
    code<<"return s.tick({range="<<std::setprecision(8)<<range<<",items="<<(items&&Available("items")&&(filters[0]||filters[7])?"true":"false")<<",breakable="<<(breakable&&Available("breakable")?"true":"false")<<",chests="<<(chests&&Available("chests")?"true":"false")<<",oculus="<<(oculus&&Available("oculus")?"true":"false")<<",maxSends="<<remaining<<",excludeIds={";
    // The Lua route owns its cache and pending state; exclude every active native request.
    for(const auto& [id,due]:lua_exclude_due){(void)due;code<<'['<<id<<"]=true,";}
    code<<"}})";
    lua_used=true;Require(lua->Evaluate(code.str(),result,error),error);Require(!result.starts_with("ERR"),result);
}
void Cleanup(){StopLua();RestoreErrors();item_due.clear();book_due.clear();lua_exclude_due.clear();lua_active_ids.clear();item_categories.clear();last_world=0;next_tick=0;}
void DiscoverMethods(){
    auto* world=Class("Lens.Gameplay.Modules.Azur","AzurWorld");
    auto* scene=Class("Azur.Gameplay.World.Service","SceneService");
    auto* map=Class("Azur.Gameplay.World.Service.Map","MapService");
    auto* entity_manager=Class(BW,"EntityManager");auto* handle=Class(BW,"EntityHandle");auto* data=Class(BW,"BaseData");
    if(!item_class)item_class=Class(BW,"ItemEntity");if(!world_data_class)world_data_class=Class(BW,"WorldEntityData");
    Bind("world",world,"get_Instance",{},"Lens.Gameplay.Modules.Azur.AzurWorld",true);Bind("city",world,"get_CurWorldId",{},"System.Int32");
    Bind("service",world,"get_service",{},"Azur.Gameplay.World.Service.SceneService",true);Bind("inScene",scene,"get_inScene",{},"System.Boolean");
    Bind("loading",Class("Azur.Gameplay.Flows","GameFlow"),"get_inLoading",{},"System.Boolean",true);
    Bind("forbid",Class("Lens.Framework.Managers","InputManager"),"IsForbid",{},"System.Boolean",true);
    Bind("story",world,"get_StoryMgr",{},"Lens.Gameplay.Story.StoryManager",true);Bind("playing",Class("Lens.Gameplay.Story","StoryManager"),"get_IsPlaying",{},"System.Boolean");
    Bind("homeManager",world,"get_HomeMgr",{},"Lens.Gameplay.Home.HomeManager",true);Bind("inHome",Class("Lens.Gameplay.Home","HomeManager"),"get_isInHome",{},"System.Boolean");
    Bind("items",entity_manager,"GetAllItems",{},"@ref",true);Bind("valid",handle,"IsValid",{},"System.Boolean");Bind("entity",handle,"get_entity",{},"Lens.Gameplay.Modules.BigWorld.Entity");
    Bind("position",data,"GetPosition",{},"UnityEngine.Vector3");
    Bind("itemConfig",Class("Azur.Gameplay.Modules","ItemHelper"),"GetItemConfig",{"@enum32","System.Int32"},"Azur.Gameplay.Modules.GenericItemInfo",true);
    Bind("interactItem",map,"TryInteractObject",{"System.Int32","System.Int32","System.Boolean","@enum32","System.Boolean","Azur.Gameplay.Core.Net.OnNetMsgCallback","System.Int32","System.Int32","Protocal.Cs.ExtWorldContext","System.UInt32","System.UInt32"},"System.Void");
    Bind("dungeon",world,"get_DungeonMgr",{},"Azur.Gameplay.Dungeon.DungeonManager",true);
    auto* dungeon=Class("Azur.Gameplay.Dungeon","DungeonManager");
    Bind("dungeonTask",dungeon,"IsInDungeonTask",{},"System.Boolean");Bind("dungeonInstance",dungeon,"IsInDungeonTaskInstance",{},"System.Boolean");Bind("dungeonId",dungeon,"GetCurrentDungeonTaskId",{},"System.Int32");
    auto* action=Class(WI,"WorldInteractActionBase");
    Bind("actionHost",action,"get_Host",{},"Azur.Gameplay.World.WorldInteract.WorldInteractHost");Bind("actionTrigger",action,"TriggerInteractEvt",{"@enum32"},"System.Void");
    Bind("hostEntity",Class(WI,"WorldInteractHost"),"GetWorldEntity",{},"Lens.Gameplay.Modules.BigWorld.WorldEntity");
    Bind("objectComplete",map,"IsObjectComplete",{"System.Int32"},"System.Boolean");Bind("objectActive",map,"IsObjectActive",{"System.Int32"},"System.Boolean");
    auto* interact=Class(WI,"WorldInteractObject");
    Bind("interactManager",world,"get_InteractMgr",{},"Azur.Gameplay.World.WorldInteract.WorldInteractManager",true);
    Bind("interactType",interact,"GetInteractType",{},"@enum32");Bind("interactPosition",interact,"GetWorldPosition",{},"UnityEngine.Vector3");
    Bind("sid",interact,"GetSID",{},"System.Int32");Bind("canTrigger",interact,"get_CanTrigger",{},"System.Boolean");Bind("trigger",interact,"TriggerInteractEvt",{"@enum32"},"System.Void");
    if(!net_ignore_field)net_ignore_field=api->FindField(Class("Azur.Gameplay.Core.Net","NetDefine"),"NetErrCodeIgnoreSet","@ref",true);
}
std::array<bool,4> optional_ready{};
std::array<std::string,4> optional_errors;
ULONGLONG next_optional_retry{};
void RefreshOptionalCapabilities(){
    auto validate=[&](std::size_t group,auto fn){
        if(optional_ready[group])return;
        try{fn();optional_ready[group]=true;optional_errors[group].clear();}
        catch(const std::exception& e){optional_errors[group]=e.what();}
    };
    validate(0,[&]{
        for(auto key:{"items","valid","entity","position","itemConfig","interactItem"})M(key);
        Require(item_class&&world_data_class,"ItemEntity/WorldEntityData metadata is missing");
        Require(api->FindField(world_data_class,"<worldMapId>k__BackingField","System.Int32",false)!=nullptr,"World-map identity metadata is missing");
        auto* enum_class=api->class_from_type(api->method_get_param(M("itemConfig"),0));auto values=item_types;
        for(std::size_t i=0;i<keys.size();++i)values[i]=EnumValue(enum_class,enum_names[i]);
        const auto interact=EnumValue(api->class_from_type(api->method_get_param(M("interactItem"),3)),"InteractNormal");
        Require(api->FindField(Class(BW,"ItemData"),"<registeredID>k__BackingField","System.Int32",false)!=nullptr,"Item registration field is missing");
        auto* data=Class(BW,"BaseData");
        for(auto name:{"<entityId>k__BackingField","<configId>k__BackingField"})Require(api->FindField(data,name,"System.Int32",false)!=nullptr,"Entity identity field is missing");
        item_types=values;normal_interact=interact;
    });
    validate(1,[&]{
        for(auto key:{"interactManager","interactType","interactPosition","sid","canTrigger","trigger","dungeon","dungeonTask","dungeonInstance","dungeonId"})M(key);
        auto* enum_class=api->class_from_type(api->method_get_return_type(M("interactType")));
        const auto book=EnumValue(enum_class,"pickUpBook"),voice=EnumValue(enum_class,"FoundVoiceOnce");
        const auto reason=EnumValue(api->class_from_type(api->method_get_param(M("trigger"),0)),"BtnClick");
        Require(api->FindField(Class(WI,"FoundVoiceOnceAction"),"m_Played","System.Boolean",false)!=nullptr,"Voice pickup state metadata is missing");
        book_type=book;voice_type=voice;click_reason=reason;
    });
    if(optional_ready[1])validate(2,[&]{
        for(auto key:{"actionHost","actionTrigger","hostEntity","objectComplete","objectActive"})M(key);
        Require(api->FindField(Class(BW,"WorldEntity"),"worldData","Lens.Gameplay.Modules.BigWorld.WorldEntityData",false)!=nullptr,"Chest world data metadata is missing");
        Require(api->FindField(world_data_class,"<worldType>k__BackingField","@enum32",false)!=nullptr,"Chest world type metadata is missing");
        auto direct=chest_direct;auto classified=chest_classified;auto types=chest_world_types;
        auto count=[&](std::string_view key,std::size_t capacity){
            int value{};std::string why;
            if(!api->ProfileInteger(key,value,why)){
                if(api->MatchedProfileId().starts_with("jp-"))Require(false,why);
                return capacity;
            }
            Require(value>0&&static_cast<std::size_t>(value)<=capacity,"Chest classifier count is outside its supported range");
            return static_cast<std::size_t>(value);
        };
        const auto direct_count=count("pickup.chest.direct.count",direct.size());
        const auto classified_count=count("pickup.chest.classified.count",classified.size());
        const auto world_type_count=count("pickup.chest.worldType.count",types.size());
        auto values=[&](auto& array,std::string_view prefix,std::size_t amount){
            for(std::size_t i=0;i<amount;++i){std::string why;Require(api->ProfileInteger(std::string(prefix)+std::to_string(i),array[i],why),why);}
        };
        values(direct,"pickup.chest.direct.",direct_count);
        values(classified,"pickup.chest.classified.",classified_count);
        values(types,"pickup.chest.worldType.",world_type_count);
        chest_direct=direct;chest_classified=classified;chest_world_types=types;
        chest_direct_count=direct_count;chest_classified_count=classified_count;chest_world_type_count=world_type_count;
    });
    validate(3,[&]{M("homeManager");M("inHome");Require(world::Available("pickupRanch"),world::Reason("pickupRanch"));});
    reasons["items"]=optional_errors[0];for(auto key:keys)reasons[std::string(key)]=optional_errors[0];
    reasons["books"]=optional_errors[1];reasons["chests"]=optional_errors[1].empty()?optional_errors[2]:optional_errors[1];
    reasons["home"]=optional_errors[3];
}
void RetryOptionalAt(ULONGLONG now){
    if(!next_optional_retry||now<next_optional_retry)return;next_optional_retry=now+1000;
    const bool pending=std::any_of(optional_ready.begin(),optional_ready.end(),[](bool ready){return !ready;})
        ||std::any_of(methods.begin(),methods.end(),[](const auto& method){return !method.second;})||!net_ignore_field;
    if(!pending)return;
    try{
        const bool missing_metadata=!item_class||!world_data_class||!net_ignore_field||
            std::any_of(methods.begin(),methods.end(),[](const auto& method){return !method.second;});
        if(missing_metadata)DiscoverMethods();
        RefreshOptionalCapabilities();
    }catch(const std::exception&){}
}
}

bool Initialize(Il2cpp& value,LuaBridge& bridge,std::string& error){
    error.clear();
    if(initialized&&(api!=&value||lua!=&bridge)){error="Stop pickup before replacing its runtime";return false;}
    if(!value.IsGameThread()){error="Pickup initialization requires the Unity game thread";return false;}
    if(api!=&value)classes.clear();api=&value;lua=&bridge;
    try{
        Game();if(initialized)return true;methods.clear();reasons.clear();runtime_error.clear();
        item_class=world_data_class=net_ignore_field=nullptr;
        DiscoverMethods();
        for(auto key:{"world","city","service","inScene","loading","forbid","story","playing"})M(key);
        for(auto key:{"enabled","range","interval","maxSends","items","breakable","chests","oculus","books","home"})reasons[key]="";
        for(auto key:keys)reasons[std::string(key)]="";
        optional_ready={};optional_errors={};RefreshOptionalCapabilities();next_optional_retry=GetTickCount64()+1000;
        // These are recovered protocol identifiers, not object offsets or hook layouts.
        ignore_codes={21602,21603,21606};
        initialized=true;return true;
    }catch(const std::exception& e){runtime_error=error=e.what();return false;}
}
bool Set(std::string_view key,double value,std::string& error){
    error.clear();try{
        Game();Require(initialized,"Pickup is not initialized");Require(std::isfinite(value),"Pickup value must be finite");
        const bool disabling=value==0&&(key=="enabled"||key=="items"||key=="breakable"||key=="chests"||key=="oculus"||key=="books"||key=="home"||std::find(keys.begin(),keys.end(),key)!=keys.end());
        Require(disabling||Available(key),Reason(key));
        const bool on=value!=0;
        if(key=="enabled"){enabled=on;next_tick=0;if(!on)Cleanup();}
        else if(key=="range")range=static_cast<float>(std::clamp(value,1.0,70.0));
        else if(key=="interval")interval=static_cast<float>(std::clamp(value,0.0,3.0));
        else if(key=="maxSends")budget=static_cast<unsigned>(std::clamp(value,1.0,8.0));
        else if(key=="items"){items=on;if(!on)StopLua();}else if(key=="breakable"){breakable=on;if(!on)StopLua();}else if(key=="chests"){chests=on;if(!on)StopLua();}else if(key=="oculus"){oculus=on;if(!on)StopLua();}
        else if(key=="books")books=on;else if(key=="home")home=on;
        else{auto it=std::find(keys.begin(),keys.end(),key);Require(it!=keys.end(),"Unknown pickup setting");filters[static_cast<std::size_t>(it-keys.begin())]=on;}
        ;return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool Action(std::string_view,std::string& error){error="Pickup has no immediate action";return false;}
void Tick(){
    if(!initialized||!api->IsGameThread())return;
    RetryOptionalAt(GetTickCount64());
    try{
        if(!enabled){if(lua_used||error_set.Get())Cleanup();return;}
        const auto now=GetTickCount64();if(now<next_tick)return;next_tick=now+static_cast<ULONGLONG>(interval*1000);
        if(AutomationBusy()||Value<bool>("loading")||Value<bool>("forbid"))return;Root story(Call("story"));if(story.Get()&&Value<bool>("playing",story.Get()))return;
        Root world_object(Call("world"));Root service(Call("service"));if(!world_object.Get()||!service.Get()||!Value<bool>("inScene",service.Get()))return;
        const int city=Value<int>("city",world_object.Get());if(city<=0)return;
        if(city!=last_world){item_due.clear();book_due.clear();lua_exclude_due.clear();lua_active_ids.clear();item_categories.clear();last_world=city;}
        double x{},y{},z{};std::string why;if(!movement::GetPosition(x,y,z,why))return;Vec3 position{static_cast<float>(x),static_cast<float>(y),static_cast<float>(z)};
        Root map(Ref(service.Get(),"map"));if(!map.Get())return;FilterErrors();
        std::erase_if(item_due,[&](const auto& pair){return now>=pair.second;});std::erase_if(book_due,[&](const auto& pair){return now>=pair.second;});std::erase_if(lua_exclude_due,[&](const auto& pair){return now>=pair.second;});
        runtime_error.clear();RefreshLuaActive(city);
        unsigned sent=Available("items")?Items(map.Get(),position,now,budget):0;
        if(sent<budget)sent+=Interactions(map.Get(),position,now);
        if(sent<budget&&home&&Available("home")){Root manager(Call("homeManager"));if(manager.Get()&&Value<bool>("inHome",manager.Get())){std::string home_error;unsigned home_sent{};Require(world::PickupRanch(std::min(budget-sent,4u),home_sent,home_error),home_error);sent+=home_sent;}}
        LuaTick(budget-sent);
    }catch(const std::exception& e){runtime_error=e.what();}
}
bool Stop(std::string& error){
    error.clear();if(!api)return true;
    try{Game();enabled=false;Cleanup();methods.clear();classes.clear();reasons.clear();runtime_error.clear();optional_ready={};optional_errors={};next_optional_retry=0;item_class=world_data_class=net_ignore_field=nullptr;initialized=false;api=nullptr;lua=nullptr;return true;}
    catch(const std::exception& e){error=e.what();return false;}
}
bool Available(std::string_view key){auto it=reasons.find(key);return initialized&&it!=reasons.end()&&it->second.empty()&&(key!="home"||world::Available("pickupRanch"));}
std::string Reason(std::string_view key){auto it=reasons.find(key);if(key=="home"&&initialized&&it!=reasons.end()&&it->second.empty()&&!world::Available("pickupRanch"))return world::Reason("pickupRanch");return it==reasons.end()?(!initialized&&!runtime_error.empty()?runtime_error:"Pickup is not initialized or feature is unknown"):it->second.empty()?runtime_error:it->second;}
}
