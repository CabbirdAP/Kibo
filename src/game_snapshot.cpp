#include "kibo/game_snapshot.hpp"
#include "kibo/entity_data.hpp"
#include "kibo/features/movement.hpp"
#include "kibo/features/world.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/lua_bridge.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace kibo::game_snapshot {
namespace {
using Json = nlohmann::json;
using Method = const void*;
constexpr auto Azur = "Lens.Gameplay.Modules.Azur";
constexpr auto BigWorld = "Lens.Gameplay.Modules.BigWorld";
constexpr auto MapNamespace = "Azur.Gameplay.World.Service.Map";
constexpr auto Table = "Azur.Gameplay.Table";
constexpr auto ObjectType = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
struct Vec3 { float x{}, y{}, z{}; };
static_assert(sizeof(Vec3) == 12);
struct Category { const char* type; int group; const char* label; };
struct RadarTarget {
    int id{}, object_id{}, world{}, index{};
    std::int64_t sequence{};
    std::uint64_t token{};
    Vec3 position;
    std::string name;
};
// Original 0x180132770 table; resolve enum values instead of assuming client IDs.
constexpr Category Categories[]{
    {"ChestGold",1,"黄金宝箱"}, {"ChestSilver",1,"白银宝箱"}, {"ChestIron",1,"铁宝箱"},
    {"ChestWooden",1,"木宝箱"}, {"Chest",1,"宝箱"}, {"PuzzleChestItem",1,"解谜宝箱"},
    {"ChestEnemies",1,"镇守宝箱"}, {"Oculus",2,"星瞳"}, {"Wumi",2,"呜咪"},
    {"GuideNavigator",2,"引路仙灵"}, {"PuzzleItem",2,"解谜机关"}, {"RepairItem",2,"修复机关"},
    {"PetPuzzleAttrItem",2,"属性解谜"}, {"PetPuzzleTalkItem",2,"对话解谜"}, {"Playable",2,"探索玩法"},
    {"Item",3,"采集物"}, {"BreakableItem",3,"可破坏物"}, {"PlayableBreakableItem",3,"矿石/采集"},
    {"KiboEgg",4,"奇波蛋"}, {"AffixBoss",5,"强敌奇波"}, {"KiboArea",5,"奇波栖息区"},
    {"FixedEnemies",5,"奇波刷新点"}, {"RandomEnemies",5,"野生奇波点"},
    {"TransferPointSmall",6,"传送锚点"}, {"TransferPointSecondary",6,"区域传送点"}, {"STP",6,"星界传送点"},
    {"FishingPoint",7,"钓鱼点"}, {"WildBuffPoint",7,"野外增益"}, {"NestCoopPoint",7,"巢穴点"}
};
struct State {
    Il2cpp* api{};
    std::map<std::pair<std::string,std::string>,void*> classes;
    std::map<std::string,Method> methods;
    Json snapshot = Json::object();
    Json static_items = Json::array();
    Json static_errors = Json::array();
    ULONGLONG next_snapshot{}, next_static{}, static_sampled{};
    int static_world{};
    bool static_ready{};
    bool snapshot_has_map{};
    const LuaBridge* lua{};
    int radar_world{};
    std::int64_t radar_sequence{};
    std::uint64_t radar_token{};
    std::map<int,RadarTarget> radar_targets;
    std::map<int,int> radar_indices;
    std::map<int,std::set<int>> radar_aliases;
} state;
// Never reuse a synthetic ID within this module lifetime: queued old menu rows
// cannot silently target the next scan's first result in the same world.
int next_synthetic=-2000001;
std::set<int> synthetic_ids;
std::uint64_t next_radar_token{};

void Require(bool ok, std::string message) { if (!ok) throw std::runtime_error(std::move(message)); }
bool Finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
double DistanceSquared(Vec3 a,Vec3 b) {
    const double x=double(a.x)-b.x,y=double(a.y)-b.y,z=double(a.z)-b.z;return x*x+y*y+z*z;
}
Json ReadRadar(const LuaBridge& lua);
bool ValidateExtra(int id,int world,double& x,double& y,double& z,std::string& error);
void DropRadarRows() {
    state.radar_targets.clear();state.radar_aliases.clear();
    movement::PublishCollectionExtras(state.radar_world,{},nullptr);
}

class Reader {
public:
    explicit Reader(Il2cpp& runtime) : api(runtime) {}
    Il2cpp& api;
    void* Class(std::string_view ns, std::string_view name) {
        auto key = std::make_pair(std::string(ns),std::string(name));
        if (auto i=state.classes.find(key);i!=state.classes.end()) return i->second;
        auto* klass=api.FindClass(ns,name);
        if (klass) state.classes.emplace(std::move(key),klass); // Never cache a missing late assembly.
        return klass;
    }
    Method Find(void* klass, std::string_view name, std::initializer_list<std::string_view> args,
                std::string_view result, bool stat=false) {
        return api.FindMethod(klass,name,std::span(args.begin(),args.size()),result,stat);
    }
    Method Bind(std::string_view ns,std::string_view klass,std::string_view name,
                std::initializer_list<std::string_view> args,std::string_view result,bool stat=false) {
        std::string key=std::string(ns)+"."+std::string(klass)+"::"+std::string(name)+"(";
        for (auto type:args) { key+=type;key+=';'; }
        key+=")";key+=result;key+=stat?'S':'I';
        if (auto i=state.methods.find(key);i!=state.methods.end()) return i->second;
        auto method=Find(Class(ns,klass),name,args,result,stat);
        if (method) state.methods.emplace(std::move(key),method);
        return method;
    }
    ManagedObject* Call(Method method,ManagedObject* self=nullptr,std::initializer_list<void*> args={}) {
        Require(method!=nullptr,"Snapshot managed method metadata is unavailable");
        void* instance=self;
        if (self) {
            unsigned impl{};
            if ((api.method_get_flags(method,&impl)&0x40u) && !api.class_is_valuetype(api.method_get_class(method))) {
                if (const auto* actual=api.object_get_virtual_method(self,method)) method=actual;
            }
            // Inherited reference methods still receive a boxed reference.
            if (api.class_is_valuetype(api.method_get_class(method))) instance=api.object_unbox(self);
        }
        std::string error;
        auto* result=api.Invoke(method,instance,args.size()?const_cast<void**>(args.begin()):nullptr,error);
        Require(error.empty(),std::move(error));
        return result;
    }
    template<class T> T Value(Method method,ManagedObject* self=nullptr,std::initializer_list<void*> args={}) {
        ManagedRoot root(api,Call(method,self,args));
        Require(root.Get()!=nullptr,"Snapshot managed value is null");
        auto* klass=api.object_get_class(root.Get());std::uint32_t alignment{};
        Require(api.class_is_valuetype(klass) && api.class_value_size(klass,&alignment)==sizeof(T),"Snapshot managed value size mismatch");
        auto* data=api.object_unbox(root.Get());Require(data!=nullptr,"Snapshot managed value cannot be unboxed");
        T result{};std::memcpy(&result,data,sizeof(result));return result;
    }
    template<class T> T Field(ManagedObject* self,std::string_view name,std::string_view type) {
        Require(self!=nullptr,"Snapshot managed field owner is null");
        auto* field=api.FindField(api.object_get_class(self),name,type,false);
        Require(field!=nullptr,"Snapshot field is unavailable: "+std::string(name));
        const auto* field_type=api.field_get_type(field);
        if (api.class_is_valuetype(api.class_from_type(field_type))) {
            std::uint32_t alignment{};
            Require(api.class_value_size(api.class_from_type(field_type),&alignment)==sizeof(T),"Snapshot field value size mismatch");
        } else Require(sizeof(T)==sizeof(void*),"Snapshot reference field size mismatch");
        T result{};api.field_get_value(self,field,&result);return result;
    }
    std::string Text(Method method,ManagedObject* self) {
        if (!method || !self) return {};
        ManagedRoot root(api,Call(method,self));return api.String(root.Get());
    }
    int WorldId() {
        // This is also the original .tp record's scene source (0x18000D360).
        auto proxy_get=Bind(Azur,"AzurWorld","get_proxyCenter",{},"Azur.Gameplay.World.Proxy.ProxyManager",true);
        auto proxy_id=Bind("Azur.Gameplay.World.Proxy","ProxyManager","get_curWorldId",{},"System.Int32");
        if (proxy_get && proxy_id) {
            ManagedRoot proxy(api,Call(proxy_get));
            if (proxy.Get()) {const int id=Value<int>(proxy_id,proxy.Get());if (id>0) return id;}
        }
        ManagedRoot world(api,Call(Bind(Azur,"AzurWorld","get_Instance",{},"Lens.Gameplay.Modules.Azur.AzurWorld",true)));
        Require(world.Get()!=nullptr,"The world is not loaded");
        const int id=Value<int>(Bind(Azur,"AzurWorld","get_CurWorldId",{},"System.Int32"),world.Get());
        Require(id>0,"The current world ID is unavailable");return id;
    }
    ManagedObject* Map() {
        ManagedRoot service(api,Call(Bind(Azur,"AzurWorld","get_service",{},"Azur.Gameplay.World.Service.SceneService",true)));
        Require(service.Get()!=nullptr,"The scene service is unavailable");
        return Field<ManagedObject*>(service.Get(),"map","Azur.Gameplay.World.Service.Map.MapService");
    }
    bool Prepared(ManagedObject* map) {
        auto method=Bind(MapNamespace,"MapService","get_IsScenePrepared",{},"System.Boolean");
        return !method || Value<bool>(method,map);
    }
    ManagedObject* MapManager() {
        auto method=Bind(Azur,"AzurWorld","get_WorldMapMgr",{},"Azur.Gameplay.World.WorldMapMgr",true);
        return method?Call(method):nullptr;
    }
    Vec3 Position(int id,int world,ManagedObject* map,ManagedObject* manager,int* spawner=nullptr) {
        Vec3 position{};bool positioned=false;
        if (manager) {
            auto method=Bind("Azur.Gameplay.World","WorldMapMgr","GetWorldMapCreatePos",{"System.Int32","UnityEngine.Vector3&"},"System.Boolean");
            if (method) positioned=Value<bool>(method,manager,{&id,&position}) && Finite(position);
        }
        auto row_method=Bind(Table,"TDWorldmapTable","GetData",{"System.Int32","System.Int32"},"Azur.Gameplay.Table.TDWorldmap",true);
        if (row_method) {
            ManagedRoot row(api,Call(row_method,nullptr,{&id,&world}));
            if (row.Get() && Value<int>(Bind(Table,"TDWorldmap","get_id",{},"System.Int32"),row.Get())==id &&
                Value<int>(Bind(Table,"TDWorldmap","get_cityId",{},"System.Int32"),row.Get())==world) {
                if (!positioned) position=Value<Vec3>(Bind(Table,"TDWorldmap","get_Position",{},"UnityEngine.Vector3"),row.Get());
                if (spawner) *spawner=Value<int>(Bind(Table,"TDWorldmap","get_spawnerId",{},"System.Int32"),row.Get());
                Require(Finite(position),"Map object coordinates are not finite");return position;
            }
        }
        auto dynamic_method=Bind(MapNamespace,"MapService","GetDynamicData",{"System.Int32"},"Azur.Gameplay.Table.WorldMapObjCfgData");
        if (dynamic_method) {
            ManagedRoot row(api,Call(dynamic_method,map,{&id}));
            if (row.Get() && Field<int>(row.Get(),"worldMapId","System.Int32")==id && Field<int>(row.Get(),"mapId","System.Int32")==world) {
                if (!positioned) position=Field<Vec3>(row.Get(),"pos","UnityEngine.Vector3");
                if (spawner) *spawner=Field<int>(row.Get(),"spawnerId","System.Int32");
                Require(Finite(position),"Dynamic map object coordinates are not finite");return position;
            }
        }
        Require(positioned,"No verified position exists for this map object");return position;
    }
    std::string MapName(int spawner) {
        if (spawner<=0) return {};
        auto method=Bind(Table,"TDWorldSpawnerTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDWorldSpawner",true);
        if (!method) return {};
        bool print_error=false;ManagedRoot row(api,Call(method,nullptr,{&spawner,&print_error}));
        if (!row.Get()) return {};
        auto name=Bind(Table,"TDWorldSpawner","get_name",{},"Lens.Gameplay.Modules.BigWorld.Config.LangString");
        if (!name) return {};
        ManagedRoot localized(api,Call(name,row.Get()));
        return Text(Bind("Lens.Gameplay.Modules.BigWorld.Config","LangString","get_value",{},"System.String"),localized.Get());
    }
    std::string EnemyName(int id) {
        bool print_error=false;
        if (auto method=Bind(Table,"TDEnemyPackTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDEnemyPack",true)) {
            ManagedRoot pack(api,Call(method,nullptr,{&id,&print_error}));
            if (pack.Get() && Value<int>(Bind(Table,"TDEnemyPack","get_id",{},"System.Int32"),pack.Get())==id)
                id=Value<int>(Bind(Table,"TDEnemyPack","get_enemyId",{},"System.Int32"),pack.Get());
        }
        auto enemy_method=Bind(Table,"TDEnemyTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDEnemy",true);
        if (!enemy_method || id<=0) return {};
        ManagedRoot row(api,Call(enemy_method,nullptr,{&id,&print_error}));
        if (!row.Get() || Value<int>(Bind(Table,"TDEnemy","get_id",{},"System.Int32"),row.Get())!=id) return {};
        ManagedRoot localized(api,Call(Bind(Table,"TDEnemy","get_name",{},"Lens.Gameplay.Modules.BigWorld.Config.LangString"),row.Get()));
        return Text(Bind("Lens.Gameplay.Modules.BigWorld.Config","LangString","get_value",{},"System.String"),localized.Get());
    }
    // 图鉴按 petId 索引，而地图对象只带敌人/敌群 id：这里把两者接起来。
    int PetIdOfEnemy(int id) {
        if (id<=0) return 0;
        bool print_error=false;
        if (auto method=Bind(Table,"TDEnemyPackTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDEnemyPack",true)) {
            ManagedRoot pack(api,Call(method,nullptr,{&id,&print_error}));
            if (pack.Get() && Value<int>(Bind(Table,"TDEnemyPack","get_id",{},"System.Int32"),pack.Get())==id)
                id=Value<int>(Bind(Table,"TDEnemyPack","get_enemyId",{},"System.Int32"),pack.Get());
        }
        auto enemy_method=Bind(Table,"TDEnemyTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDEnemy",true);
        if (!enemy_method) return 0;
        ManagedRoot row(api,Call(enemy_method,nullptr,{&id,&print_error}));
        if (!row.Get() || Value<int>(Bind(Table,"TDEnemy","get_id",{},"System.Int32"),row.Get())!=id) return 0;
        return Value<int>(Bind(Table,"TDEnemy","get_petId",{},"System.Int32"),row.Get());
    }
    void CreatureMapInfo(ManagedObject* map,int id,Json& item) {
        auto server_method=Bind(MapNamespace,"MapService","GetServerData",{"System.Int32"},"Azur.Gameplay.World.Service.Map.ObjectServerData");
        if (!server_method) return;
        ManagedRoot server(api,Call(server_method,map,{&id}));if (!server.Get()) return;
        ManagedRoot sync(api,Field<ManagedObject*>(server.Get(),"_syncData","Azur.Gameplay.World.Service.Map.SyncData"));
        if (!sync.Get()) return;
        auto* expected=Class(MapNamespace,"EnemyGroupSync");bool is_group=false;
        for (auto* klass=api.object_get_class(sync.Get());klass;klass=api.class_get_parent(klass))
            if (klass==expected) {is_group=true;break;}
        if (!is_group) return;
        const int special=Value<int>(Bind(MapNamespace,"EnemyGroupSync","get_SpecialType",{},"System.Int32"),sync.Get());
        const int index=Value<int>(Bind(MapNamespace,"EnemyGroupSync","get_SpecialIndex",{},"System.Int32"),sync.Get());
        const int colorful=Value<int>(Bind(MapNamespace,"EnemyGroupSync","get_ColorfulId",{},"System.Int32"),sync.Get());
        const int special_value=Value<int>(Bind(MapNamespace,"EnemyGroupSync","get_SpecialValue",{},"System.Int32"),sync.Get());
        if (special>=0 && special<=5) item["shiny"]=special==2 || special==3 || special==5;
        item["special_type"]=special;item["colorful_id"]=colorful;
        ManagedRoot visible(api,Call(Bind(MapNamespace,"EnemyGroupSync","get_VisibleEnemies",{},"@ref"),sync.Get()));
        int count=visible.Get()?Value<int>(On(visible.Get(),"get_Count",{},"System.Int32"),visible.Get()):0;
        ManagedRoot all(api,count?nullptr:Call(Bind(MapNamespace,"EnemyGroupSync","get_AllEnemies",{},"@ref"),sync.Get()));
        auto* list=count?visible.Get():all.Get();if (!list) return;
        if (!count) count=Value<int>(On(list,"get_Count",{},"System.Int32"),list);
        Require(count>=0 && count<=100000,"Enemy group species count is invalid");
        const auto get=On(list,"get_Item",{"System.Int32"},"System.Int32");
        std::string names;std::set<std::string> seen;int pet_id=0;
        auto append=[&](int i) {
            const int enemy=Value<int>(get,list,{&i});
            if (pet_id<=0) pet_id=PetIdOfEnemy(enemy);
            auto name=EnemyName(enemy);
            if (!name.empty() && seen.insert(name).second) {if (!names.empty()) names+=" / ";names+=name;}
        };
        if (index>=0 && index<count) append(index);
        for (int i=0;i<count && i<16 && seen.size()<2;++i) append(i);
        std::string prefix;
        switch (special) {
            case 1:prefix="★异色 ";break;case 2:prefix="★闪光 ";break;case 3:prefix="★闪光异色 ";break;
            case 4:prefix="★星彩 ";break;case 5:prefix="★闪光星彩 ";break;
            default:if (colorful>0) prefix="★星彩 ";else if (special_value>0) prefix="★特殊 ";break;
        }
        if (pet_id>0) item["pet_id"]=pet_id;
        if (!names.empty()) {item["name"]=prefix+names;item["name_source"]="enemy_group_sync";}
        else if (!prefix.empty() && item["name"].is_string()) item["name"]=prefix+item["name"].get<std::string>();
    }
    Method On(ManagedObject* object,std::string_view name,std::initializer_list<std::string_view> args,std::string_view result) {
        return object?Find(api.object_get_class(object),name,args,result):nullptr;
    }
    Vec3 EntityPosition(ManagedObject* data) {
        ManagedRoot transform(api,Call(On(data,"get_transform",{},"Lens.Gameplay.Modules.BigWorld.RelativeTransform"),data));
        Require(transform.Get()!=nullptr,"Entity transform is unavailable");
        auto p=Value<Vec3>(On(transform.Get(),"get_worldPosition",{},"UnityEngine.Vector3"),transform.Get());
        Require(Finite(p),"Entity coordinates are not finite");return p;
    }
    ManagedObject* EntityData(ManagedObject* handle) {
        Require(handle && Value<bool>(On(handle,"IsValid",{},"System.Boolean"),handle),"The entity handle is no longer valid");
        ManagedRoot entity(api,Call(On(handle,"get_entity",{},"Lens.Gameplay.Modules.BigWorld.Entity"),handle));
        Require(entity.Get()!=nullptr,"The entity is no longer available");
        return ReadEntityBaseData(api,entity.Get());
    }
    Vec3 PlayerPosition() {
        ManagedRoot handle(api,Call(Bind(BigWorld,"EntityManager","get_ControllingEntity",{},"Lens.Gameplay.Modules.BigWorld.EntityHandle",true)));
        ManagedRoot data(api,EntityData(handle.Get()));return EntityPosition(data.Get());
    }
    float HitPoints(ManagedObject* data) {
        ManagedRoot alive(api,Field<ManagedObject*>(data,"<aliveProperty>k__BackingField","Lens.Gameplay.Modules.BigWorld.AliveProperty"));
        Require(alive.Get()!=nullptr,"Entity health is unavailable");
        if (auto method=On(alive.Get(),"get_hp",{},"System.Single")) return Value<float>(method,alive.Get());
        struct MyFloat { std::int64_t value{}; };
        auto value=Value<MyFloat>(On(alive.Get(),"get_hp",{},"Lens.Gameplay.Modules.BigWorld.MyFloat"),alive.Get());
        return Value<float>(Bind(BigWorld,"MyFloat","op_Implicit",{"Lens.Gameplay.Modules.BigWorld.MyFloat"},"System.Single",true),nullptr,{&value});
    }
};

void SelectRuntime(Il2cpp& api) {
    if (state.api!=&api) {DropRadarRows();state=State{};state.api=&api;}
}
Json Item(int id,int world,Vec3 p,int group,std::string name) {
    return {{"id",id},{"world_id",world},{"name",std::move(name)}, {"x",p.x},{"y",p.y},{"z",p.z},
        {"distance",nullptr},{"group",group},{"available",nullptr},{"visited",movement::CollectionVisited(world,id)},{"shiny",nullptr}};
}
void ScanStatic(Reader& r,int world,ManagedObject* map,ManagedObject* manager) {
    auto items=Json::array(),errors=Json::array();std::set<int> seen;
    auto ids=r.Bind(MapNamespace,"MapService","GetObjectsIdByType",{"System.Int32",ObjectType},"@ref");
    auto local_ids=r.Bind(MapNamespace,"MapService","GetObjectsIdByType",{ObjectType},"@ref");
    auto complete=r.Bind(MapNamespace,"MapService","IsObjectComplete",{"System.Int32"},"System.Boolean");
    auto active=r.Bind(MapNamespace,"MapService","IsObjectActive",{"System.Int32"},"System.Boolean");
    Require(ids || local_ids,"Map collection enumeration metadata is unavailable");
    Require(complete && active,"Map collection availability metadata is unavailable");
    auto* enum_class=r.Class(Azur,"EWorldObjectType");Require(enum_class!=nullptr,"Map object type metadata is unavailable");
    for (const auto& category:Categories) {
        auto* field=r.api.FindField(enum_class,category.type,ObjectType,true);
        if (!field) {errors.push_back(std::string("Missing object type: ")+category.type);continue;}
        int type{};r.api.field_static_get_value(field,&type);
        try {
            ManagedRoot list(r.api,ids?r.Call(ids,map,{&world,&type}):r.Call(local_ids,map,{&type}));
            if (!list.Get()) continue;
            const auto count=r.On(list.Get(),"get_Count",{},"System.Int32"),get=r.On(list.Get(),"get_Item",{"System.Int32"},"System.Int32");
            const int total=r.Value<int>(count,list.Get());Require(total>=0 && total<=100000,"Map object count is invalid");
            for (int i=0;i<total;++i) {
                int id=r.Value<int>(get,list.Get(),{&i});
                if (id<=0 || !seen.insert(id).second) continue;
                try {
                    int spawner{};auto p=r.Position(id,world,map,manager,&spawner);
                    std::string name;
                    try {name=r.MapName(spawner);} catch (const std::exception& exception) {if (errors.size()<16) errors.push_back(exception.what());}
                    const bool fallback=name.empty();
                    if (fallback) name=category.label;
                    auto item=Item(id,world,p,category.group,std::move(name));
                    item["type"]=type;item["type_name"]=category.type;item["name_source"]=fallback?"category":"world_spawner";
                    const bool done=r.Value<bool>(complete,map,{&id}),on=r.Value<bool>(active,map,{&id});
                    item["completed"]=done;item["active"]=on;item["available"]=!done && on;
                    if (category.group==5) {
                        try {r.CreatureMapInfo(map,id,item);}catch (const std::exception& exception) {if (errors.size()<16) errors.push_back(exception.what());}
                    }
                    items.push_back(std::move(item));
                } catch (const std::exception& exception) {
                    if (errors.size()<16) errors.push_back(std::to_string(id)+": "+exception.what());
                }
            }
        } catch (const std::exception& exception) {
            if (errors.size()<16) errors.push_back(std::string(category.type)+": "+exception.what());
        }
    }
    state.static_items=std::move(items);state.static_errors=std::move(errors);
    state.static_world=world;state.static_sampled=GetTickCount64();state.static_ready=true;
    state.next_static=state.static_sampled+3000;
}
void AppendCreatures(Reader& r,int world,Json& items,Json& errors) {
    auto method=r.Bind(BigWorld,"EntityManager","GetAllMonsters",{},"@ref",true);
    if (!method) {errors.push_back("Live creature enumeration metadata is unavailable");return;}
    ManagedRoot list(r.api,r.Call(method));if (!list.Get()) return;
    const int count=r.Value<int>(r.On(list.Get(),"get_Count",{},"System.Int32"),list.Get());
    Require(count>=0 && count<=100000,"Live creature count is invalid");
    auto get=r.On(list.Get(),"get_Item",{"System.Int32"},"Lens.Gameplay.Modules.BigWorld.EntityHandle");
    unsigned found{};std::set<int> seen;
    for (int i=0;i<count && found<256;++i) {
        try {
            ManagedRoot handle(r.api,r.Call(get,list.Get(),{&i}));
            if (!handle.Get() || !r.Value<bool>(r.On(handle.Get(),"IsValid",{},"System.Boolean"),handle.Get())) continue;
            ManagedRoot data(r.api,r.EntityData(handle.Get()));if (!data.Get() || !(r.HitPoints(data.Get())>0)) continue;
            const int id=r.Value<int>(r.On(data.Get(),"get_entityId",{},"System.Int32"),data.Get());
            if (id<=0 || !seen.insert(id).second) continue;
            auto p=r.EntityPosition(data.Get());auto name=r.Text(r.On(data.Get(),"get_configName",{},"System.String"),data.Get());
            auto item=Item(-id,world,p,5,std::move(name));item["source"]="live_entity";item["active"]=true;item["completed"]=false;item["available"]=true;
            auto shiny=r.On(data.Get(),"get_IsFlash",{},"System.Boolean");
            if (shiny) item["shiny"]=r.Value<bool>(shiny,data.Get());
            items.push_back(std::move(item));++found;
        } catch (const std::exception& exception) {if (errors.size()<16) errors.push_back(exception.what());}
    }
}
bool RadarMatches(const Json& job,int world) {
    return job.is_object() && state.radar_token && state.radar_world==world &&
        job.value("world",0)==world && job.value("seq",std::int64_t{})==state.radar_sequence &&
        job.value("token",std::uint64_t{})==state.radar_token && !job.value("autoTp",true);
}
void RadarAliases(int a,int b) {
    auto values=state.radar_aliases[a];values.insert(a);values.insert(b);
    if (const auto i=state.radar_aliases.find(b);i!=state.radar_aliases.end()) values.insert(i->second.begin(),i->second.end());
    bool visited=false;
    for (int id:values) if (movement::CollectionVisited(state.radar_world,id)) {visited=true;break;}
    for (int id:values) {state.radar_aliases[id]=values;if (visited) movement::MarkCollectionVisited(state.radar_world,id);}
}
void MergeRadar(Reader& r,const LuaBridge& lua,int world,Json& items,Json& result,bool preserve_aliases=false) {
    if (!state.radar_token || state.radar_world!=world) {
        DropRadarRows();state.radar_token=0;state.radar_sequence=0;state.radar_indices.clear();return;
    }
    const auto job=ReadRadar(lua);
    if (!RadarMatches(job,world)) {
        DropRadarRows();state.radar_token=0;state.radar_sequence=0;state.radar_indices.clear();
        result["radar_error"]="Collection radar request is stale or belongs to another world";return;
    }
    result["scanning"]=job.value("active",false) && !job.value("done",false);
    result["radar_generation"]=state.radar_sequence;
    if (job.contains("msg")) result["radar_text"]=job["msg"];
    if (!job.value("done",false) || job.value("active",false)) {DropRadarRows();return;}
    Require(job.contains("items") && job["items"].is_array(),"Collection radar items are unavailable");
    const auto previous_aliases=preserve_aliases?state.radar_aliases:std::map<int,std::set<int>>{};
    std::set<int> previous_targets;
    if (preserve_aliases) for (const auto& [id,target]:state.radar_targets) {static_cast<void>(target);previous_targets.insert(id);}
    state.radar_targets.clear();state.radar_aliases.clear();
    std::vector<movement::CollectionExtra> extras;
    for (const auto& raw:job["items"]) {
        if (!raw.is_object() || raw.value("kind",0)!=2 || !raw.contains("x") || !raw["x"].is_number() ||
            !raw.contains("y") || !raw["y"].is_number() || !raw.contains("z") || !raw["z"].is_number()) continue;
        const Vec3 p{raw["x"].get<float>(),raw["y"].get<float>(),raw["z"].get<float>()};if (!Finite(p)) continue;
        const int oid=raw.value("oid",0),index=raw.value("index",0);if (index<=0) continue;
        int id=oid;
        if (oid<=0) {
            auto i=state.radar_indices.find(index);
            if (i!=state.radar_indices.end()) id=i->second;
            else {
                while (std::any_of(items.begin(),items.end(),[](const Json& item){return item.value("id",0)==next_synthetic;})) {
                    Require(next_synthetic>std::numeric_limits<int>::min(),"Collection synthetic IDs are exhausted");--next_synthetic;
                }
                Require(next_synthetic>std::numeric_limits<int>::min(),"Collection synthetic IDs are exhausted");
                id=next_synthetic--;synthetic_ids.insert(id);state.radar_indices[index]=id;
            }
        }
        auto name=raw.value("label",std::string{});if (name.empty()) name="闪光奇波";
        if (!name.starts_with("★")) name="★"+name;
        const bool shiny=name.find("闪光")!=std::string::npos;
        RadarTarget target{id,oid,world,index,state.radar_sequence,state.radar_token,p,name};
        state.radar_targets.insert_or_assign(id,std::move(target));
        extras.push_back({id,name,p.x,p.y,p.z,true,shiny});
        auto found=items.end();
        // The hidden-menu refresh publishes raw records to movement, which
        // merges against its real map rows. An empty UI list must not establish
        // new spatial aliases between raw records that the prior list kept apart.
        for (auto i=items.begin();!preserve_aliases && i!=items.end();++i) {
            if (i->value("group",0)!=5) continue;
            const Vec3 other{i->at("x").get<float>(),i->at("y").get<float>(),i->at("z").get<float>()};
            if ((oid>0 && i->value("id",0)==oid) || DistanceSquared(other,p)<64.0) {found=i;break;}
        }
        if (found!=items.end()) {
            const int existing=found->at("id").get<int>();RadarAliases(existing,id);
            if (!found->value("name",std::string{}).starts_with("★")) {(*found)["name"]=name;(*found)["name_source"]="radar";}
            (*found)["completed"]=false;(*found)["active"]=true;(*found)["available"]=true;
            (*found)["radar_generation"]=state.radar_sequence;
            // The original merger preserves existing coordinates and visited.
            if (shiny) (*found)["shiny"]=true;
        } else {
            auto item=Item(id,world,p,5,name);item["source"]="radar";item["active"]=true;item["completed"]=false;item["available"]=true;
            item["shiny"]=shiny;item["radar_generation"]=state.radar_sequence;items.push_back(std::move(item));
            RadarAliases(id,id);
        }
    }
    // A menu-hidden native refresh has no map rows to rebuild base aliases from.
    // Keep those links only while their original radar records remain current.
    // Removed raw/synthetic rows must never be revived through another alias.
    for (const auto& [id,aliases]:previous_aliases) {
        if (previous_targets.contains(id) && !state.radar_targets.contains(id)) continue;
        for (int alias:aliases) if (state.radar_targets.contains(alias)) RadarAliases(id,alias);
    }
    Require(r.WorldId()==world,"The world changed while merging radar results");
    movement::PublishCollectionExtras(world,std::move(extras),ValidateExtra);
}
Json Collection(Reader& r,const LuaBridge& lua) {
    Json result{{"ready",false},{"scanning",false},{"total",nullptr},{"world_id",nullptr},{"items",Json::array()}};
    try {
        const int world=r.WorldId();result["world_id"]=world;
        ManagedRoot map(r.api,r.Map());Require(map.Get()!=nullptr,"The map service is unavailable");
        Require(r.Prepared(map.Get()),"The scene map is still loading");
        ManagedRoot manager(r.api,r.MapManager());
        if (world!=state.static_world || GetTickCount64()>=state.next_static || !state.static_ready) ScanStatic(r,world,map.Get(),manager.Get());
        auto items=state.static_items,errors=state.static_errors;
        AppendCreatures(r,world,items,errors);
        try {MergeRadar(r,lua,world,items,result);}catch (const std::exception& exception) {DropRadarRows();result["radar_error"]=exception.what();}
        Vec3 origin{};bool has_origin=false;
        try {origin=r.PlayerPosition();has_origin=true;}catch (const std::exception& exception) {result["distance_error"]=exception.what();}
        for (auto& item:items) {
            item["visited"]=movement::CollectionVisited(world,item["id"].get<int>());
            if (has_origin) {
                const double dx=item["x"].get<double>()-origin.x,dy=item["y"].get<double>()-origin.y,dz=item["z"].get<double>()-origin.z;
                item["distance"]=std::sqrt(dx*dx+dy*dy+dz*dz);
            }
        }
        std::stable_sort(items.begin(),items.end(),[](const Json& a,const Json& b) {
            if (!a["distance"].is_number()) return false;if (!b["distance"].is_number()) return true;
            return a["distance"].get<double>()<b["distance"].get<double>();
        });
        Require(r.WorldId()==world,"The world changed during collection scanning");
        result["ready"]=true;result["total"]=items.size();result["items"]=std::move(items);
        result["sampled_at_ms"]=state.static_sampled;result["errors"]=std::move(errors);
    } catch (const std::exception& exception) {DropRadarRows();result["error"]=exception.what();}
    return result;
}

// Observational only: no tick/status/start functions are called and no CS access
// occurs. rawget avoids triggering a script table's metatable or lazy loader.
constexpr char LuaStatus[] = R"lua(
local function quote(v)
  return '"' .. v:gsub('[%z\1-\31\\"]', function(c)
    local b=string.byte(c)
    if c=='"' then return '\\"' end
    if c=='\\' then return '\\\\' end
    return string.format('\\u%04x',b)
  end) .. '"'
end
local function scalar(v)
  local t=type(v)
  if t=='boolean' then return v and 'true' or 'false' end
  if t=='number' and v==v and v~=math.huge and v~=-math.huge then return tostring(v) end
  if t=='string' then return quote(v) end
  return 'null'
end
local function section(global, fields)
  local s=rawget(_G,global)
  if type(s)~='table' then return '{"ready":false,"loaded":false}' end
  local parts={'"ready":true','"loaded":true'}
  for _,k in ipairs(fields) do parts[#parts+1]=quote(k)..':'..scalar(rawget(s,k)) end
  if global=='__kibo_fish' then parts[#parts+1]='"hooked":'..(rawget(s,'hooked') and 'true' or 'false') end
  return '{'..table.concat(parts,',')..'}'
end
return '{"fishing":'..section('__kibo_fish',{'wanted','caught','note','epoch'})..
  ',"exploration":'..section('__kibo_exp',{'running','city','idx','done','skipped','total','phase','targetName','state','stepDelay','doBooks','autoClaim'})..
  ',"tasks":'..section('__kibo_task',{'running','task_id','node_id','index','name','req','vein','world_id','epoch'})..'}'
)lua";

constexpr char RadarStatus[] = R"lua(
local function quote(v)
  return '"'..v:gsub('[%z\1-\31\\"]',function(c)
    if c=='"' then return '\\"' end
    if c=='\\' then return '\\\\' end
    return string.format('\\u%04x',string.byte(c))
  end)..'"'
end
local function scalar(v)
  local t=type(v)
  if t=='boolean' then return v and 'true' or 'false' end
  if t=='number' and v==v and v~=math.huge and v~=-math.huge then return tostring(v) end
  if t=='string' then return quote(v) end
  return 'null'
end
local s=rawget(_G,'__kibo_util')
local job=type(s)=='table' and rawget(s,'radar') or nil
if type(job)~='table' then return '{}' end
local fields={}
for _,p in ipairs({{'seq','seq'},{'world','__kibo_collection_world'},{'token','__kibo_collection_token'},
  {'done','done'},{'active','active'},{'autoTp','autoTp'},{'msg','msg'}}) do
  fields[#fields+1]=quote(p[1])..':'..scalar(rawget(job,p[2]))
end
local rows={}
local items=rawget(job,'items')
if type(items)=='table' then
  for i=1,30 do
    local item=rawget(items,i)
    if item==nil then break end
    if type(item)=='table' then
      local values={'"index":'..i}
      for _,k in ipairs({'kind','oid','x','y','z','dist','label'}) do
        values[#values+1]=quote(k)..':'..scalar(rawget(item,k))
      end
      rows[#rows+1]='{'..table.concat(values,',')..'}'
    end
  end
end
fields[#fields+1]='"items":['..table.concat(rows,',')..']'
return '{'..table.concat(fields,',')..'}'
)lua";

Json ReadRadar(const LuaBridge& lua) {
    std::string value,error;
    Require(lua.Evaluate(RadarStatus,value,error),error.empty()?"Radar snapshot Lua evaluation failed":error);
    auto result=Json::parse(value,nullptr,false);Require(result.is_object(),"Radar snapshot did not return a JSON object");return result;
}

Vec3 FreshRadarPosition(Reader& reader,const RadarTarget& target) {
    Require(state.lua && state.radar_token==target.token && state.radar_sequence==target.sequence && state.radar_world==target.world,
            "This collection radar generation has expired; scan again");
    const auto job=ReadRadar(*state.lua);
    Require(RadarMatches(job,target.world) && job.value("done",false) && !job.value("active",true),
            "The collection radar request changed or is still scanning");
    Require(job.contains("items") && job["items"].is_array(),"Current radar results are unavailable");
    for (const auto& raw:job["items"]) {
        if (!raw.is_object() || raw.value("index",0)!=target.index || raw.value("kind",0)!=2 || raw.value("oid",0)!=target.object_id) continue;
        Require(raw.contains("x") && raw["x"].is_number() && raw.contains("y") && raw["y"].is_number() && raw.contains("z") && raw["z"].is_number(),
                "The current radar result has no valid coordinates");
        Vec3 p{raw["x"].get<float>(),raw["y"].get<float>(),raw["z"].get<float>()};
        Require(Finite(p),"Current radar coordinates are not finite");
        Require(target.object_id>0 || DistanceSquared(p,target.position)<64.0,"The synthetic radar result was replaced; scan again");
        Require(reader.WorldId()==target.world,"The world changed while validating the radar target");return p;
    }
    throw std::runtime_error("This target is no longer in the current radar results; scan again");
}

bool ValidateExtra(int id,int world,double& x,double& y,double& z,std::string& error) {
    if (!state.api) {error="Collection runtime is not available";return false;}
    CollectionTarget target;
    if (!ValidateCollectionTarget(*state.api,id,world,target,error)) return false;
    x=target.x;y=target.y;z=target.z;return true;
}

void LuaSnapshot(const LuaBridge& lua,Json& result) {
    std::string value,error;
    if (!lua.Ready(error)) {
        result["status"]={{"lua_ready",false},{"error",error}};
        for (auto name:{"fishing","exploration","tasks"}) result[name]={{"ready",false},{"error",error}};
        return;
    }
    if (!lua.Evaluate(LuaStatus,value,error)) {
        result["status"]={{"lua_ready",true},{"snapshot_ready",false},{"error",error}};
        for (auto name:{"fishing","exploration","tasks"}) result[name]={{"ready",false},{"error",error}};
        return;
    }
    auto parsed=Json::parse(value,nullptr,false);
    if (!parsed.is_object()) {
        result["status"]={{"lua_ready",true},{"error","Lua status snapshot did not return a JSON object"}};return;
    }
    for (auto name:{"fishing","exploration","tasks"}) if (parsed.contains(name) && parsed[name].is_object()) result[name]=std::move(parsed[name]);
    result["status"]={{"lua_ready",true},{"snapshot_ready",true}};
    auto& fishing=result["fishing"];
    if (fishing.value("loaded",false)) {
        if (fishing["caught"].is_number()) fishing["count"]=fishing["caught"];
        if (fishing["note"].is_string()) fishing["text"]=fishing["note"];
    }
    auto& exploration=result["exploration"];
    if (exploration.value("loaded",false)) {
        if (exploration["state"].is_string()) exploration["text"]=exploration["state"];
        if (exploration["done"].is_number() && exploration["total"].is_number() && exploration["total"].get<double>()>0)
            exploration["progress"]=exploration["done"].get<double>()/exploration["total"].get<double>();
    }
}
void SkinSelections(Json& result) {
    Json skins{{"ready",false},{"source","local_selections"}};
    auto selected=Json::parse(world::SaveSelections(),nullptr,false);
    if (selected.is_object() && selected.contains("heroes") && selected.contains("pets")) {
        skins["ready"]=true;skins["selections"]={{"heroes",std::move(selected["heroes"])},{"pets",std::move(selected["pets"])}};
        // Selection persistence does not prove those models were applied.
        skins["applied"]=nullptr;
    } else skins["error"]="Local appearance selections are not available";
    result["skins"]=std::move(skins);
}
}

Json Capture(Il2cpp& api,const LuaBridge& lua,bool collect_map) {
    if (!api.IsGameThread()) return {{"status",{{"error","Game snapshots require the Unity game thread"}}}};
    SelectRuntime(api);const auto now=GetTickCount64();
    if (now<state.next_snapshot&&state.snapshot_has_map==collect_map) return state.snapshot;
    state.next_snapshot=now+500;state.lua=&lua;Reader reader(api);
    Json snapshot{{"sampled_at_ms",now}};
    if(collect_map)snapshot["collection"]=Collection(reader,lua);
    LuaSnapshot(lua,snapshot);SkinSelections(snapshot);
    state.snapshot_has_map=collect_map;state.snapshot=std::move(snapshot);return state.snapshot;
}
void Reset() {DropRadarRows();state=State{};}
bool PreflightBindings(Il2cpp& api,std::string& error) {
    error.clear();
    if (!api.IsGameThread()) {error="Binding preflight requires the Game thread";return false;}
    const auto missing=[&](std::string message) {
        if (!error.empty()) error+="; ";error+=std::move(message);
    };
    const auto require=[&](std::string_view ns,std::string_view type,std::string_view name,
                           std::initializer_list<std::string_view> args,std::string_view result,bool stat=false)->Method {
        auto* klass=api.FindClassInImage("Assembly-CSharp",ns,type);
        const auto method=klass?api.FindMethod(klass,name,std::span(args.begin(),args.size()),result,stat):nullptr;
        if (!method) missing(std::string(ns)+"."+std::string(type)+"::"+std::string(name)+" signature is unavailable");
        return method;
    };
    require(Table,"TDEnemyPackTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDEnemyPack",true);
    require(Table,"TDEnemyPack","get_id",{},"System.Int32");
    require(Table,"TDEnemyPack","get_enemyId",{},"System.Int32");
    require(Table,"TDEnemyTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDEnemy",true);
    require(Table,"TDEnemy","get_id",{},"System.Int32");
    require(Table,"TDEnemy","get_name",{},"Lens.Gameplay.Modules.BigWorld.Config.LangString");
    require(Table,"TDWorldSpawnerTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDWorldSpawner",true);
    require(Table,"TDWorldSpawner","get_name",{},"Lens.Gameplay.Modules.BigWorld.Config.LangString");
    require("Lens.Gameplay.Modules.BigWorld.Config","LangString","get_value",{},"System.String");
    const auto list=[&](Method producer,std::string_view description,std::string_view element) {
        if (!producer) return;
        auto* klass=api.class_from_type(api.method_get_return_type(producer));
        if (!klass) {missing(std::string(description)+" return class is unavailable");return;}
        if (!api.FindMethod(klass,"get_Count",{},"System.Int32",false)) missing(std::string(description)+"::get_Count signature is unavailable");
        const std::array<std::string_view,1> index{"System.Int32"};
        if (!api.FindMethod(klass,"get_Item",index,element,false)) missing(std::string(description)+"::get_Item signature is unavailable");
    };
    list(require(BigWorld,"EntityManager","GetAllMonsters",{},"System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>",true),
         "List<EntityHandle>","Lens.Gameplay.Modules.BigWorld.EntityHandle");
    list(require(Table,"TDHeroTable","GetAllHeroList",{},"System.Collections.Generic.List<System.Int32>",true),
         "List<Int32>","System.Int32");
    return error.empty();
}
bool RefreshCollection(Il2cpp& api,const LuaBridge& lua,std::string& error) {
    error.clear();
    if (!api.IsGameThread()) {error="Collection scans require the Unity game thread";return false;}
    SelectRuntime(api);DropRadarRows();state.lua=&lua;
    state.static_ready=false;state.next_static=state.next_snapshot=0;
    state.static_items=Json::array();state.static_errors=Json::array();
    state.radar_world=0;state.radar_sequence=0;state.radar_token=0;state.radar_indices.clear();
    try {
        Reader reader(api);const int world=reader.WorldId();
        const auto token=++next_radar_token;
        std::string script="local s=rawget(_G,'__kibo_util'); if type(s)~='table' or type(rawget(s,'radarScan'))~='function' then return 'ERR|Collection radar script is not loaded' end "
            "local result=s.radarScan(2,false); if type(result)=='string' and result:sub(1,4)=='ERR|' then return result end "
            "local job=rawget(s,'radar'); if type(job)~='table' or rawget(job,'stype')~=2 then return 'ERR|Collection radar job was not created' end "
            "rawset(job,'autoTp',false); rawset(job,'__kibo_collection_world',"+std::to_string(world)+"); rawset(job,'__kibo_collection_token',"+std::to_string(token)+"); "
            "return 'OK|'..tostring(rawget(job,'seq'))";
        std::string result;
        Require(lua.Evaluate(script,result,error),error.empty()?"Collection radar request failed":error);
        Require(result.starts_with("OK|"),result.starts_with("ERR|")?result.substr(4):"Collection radar returned an incompatible result");
        std::size_t used{};const auto sequence=std::stoll(result.substr(3),&used);
        Require(used==result.size()-3 && sequence>0,"Collection radar generation is invalid");
        Require(reader.WorldId()==world,"The world changed while starting the collection scan");
        state.radar_world=world;state.radar_sequence=sequence;state.radar_token=token;return true;
    } catch (const std::exception& exception) {error=exception.what();return false;}
}
bool RefreshCollectionExtras(Il2cpp& api,std::string& error) {
    error.clear();
    if (!api.IsGameThread()) {error="Collection radar refresh requires the Unity game thread";return false;}
    SelectRuntime(api);
    if (!state.radar_token) {DropRadarRows();return true;}
    try {
        Require(state.lua!=nullptr,"Collection radar Lua bridge is unavailable");
        Reader reader(api);auto items=Json::array(),result=Json::object();
        MergeRadar(reader,*state.lua,reader.WorldId(),items,result,true);return true;
    } catch (const std::exception& exception) {DropRadarRows();error=exception.what();return false;}
}
bool CurrentWorldId(Il2cpp& api,int& world_id,std::string& error) {
    error.clear();world_id=0;
    if (!api.IsGameThread()) {error="Current world access requires the Unity game thread";return false;}
    SelectRuntime(api);
    try {Reader reader(api);world_id=reader.WorldId();return true;}
    catch (const std::exception& exception) {error=exception.what();return false;}
}
bool ValidateCollectionTarget(Il2cpp& api,int id,int world_id,CollectionTarget& target,std::string& error) {
    error.clear();
    if (!api.IsGameThread()) {error="Collection target validation requires the Unity game thread";return false;}
    SelectRuntime(api);
    try {
        Reader reader(api);Require(world_id>0 && reader.WorldId()==world_id,"The collection target belongs to a different world; scan again");
        Require(id!=0 && id!=std::numeric_limits<int>::min(),"The collection target ID is invalid");
        Vec3 position{};const RadarTarget* radar{};
        if (auto i=state.radar_targets.find(id);i!=state.radar_targets.end()) radar=&i->second;
        else if (auto aliases=state.radar_aliases.find(id);aliases!=state.radar_aliases.end()) {
            for (int alias:aliases->second) if (auto found=state.radar_targets.find(alias);found!=state.radar_targets.end()) {radar=&found->second;break;}
        }
        if (radar) position=FreshRadarPosition(reader,*radar);
        else if (synthetic_ids.contains(id)) throw std::runtime_error("This synthetic radar target has expired; scan again");
        else if (id>0) {
            ManagedRoot map(api,reader.Map());Require(map.Get() && reader.Prepared(map.Get()),"The current map is not ready");
            ManagedRoot manager(api,reader.MapManager());position=reader.Position(id,world_id,map.Get(),manager.Get());
        } else {
            int entity_id=-id;
            ManagedRoot handle(api,reader.Call(reader.Bind(BigWorld,"EntityManager","GetEntity",{"System.Int32"},"Lens.Gameplay.Modules.BigWorld.EntityHandle",true),nullptr,{&entity_id}));
            ManagedRoot data(api,reader.EntityData(handle.Get()));Require(reader.HitPoints(data.Get())>0,"The collection creature is no longer alive");
            position=reader.EntityPosition(data.Get());
        }
        Require(reader.WorldId()==world_id,"The world changed while validating this collection target");
        target={id,world_id,position.x,position.y,position.z};return true;
    } catch (const std::exception& exception) {error=exception.what();return false;}
}
bool MarkCollectionVisited(int id,int world_id) noexcept {
    bool ok=movement::MarkCollectionVisited(world_id,id);
    if (state.radar_world==world_id) if (const auto i=state.radar_aliases.find(id);i!=state.radar_aliases.end())
        for (int alias:i->second) if (!movement::MarkCollectionVisited(world_id,alias)) ok=false;
    return ok;
}
}
