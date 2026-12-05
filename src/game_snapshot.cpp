#include "kibo/game_snapshot.hpp"
#include "kibo/entity_data.hpp"
#include "kibo/features/movement.hpp"
#include "kibo/features/world.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/lua_bridge.hpp"
#include <algorithm>
#include <array>
#include <charconv>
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
    int id{}, object_id{}, world{}, index{}, kind{};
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
    {"AffixBoss",5,"强敌奇波"}, {"KiboArea",5,"奇波栖息区"},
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
    std::map<int, Json> official_geometry;
    int official_world{};
    ULONGLONG official_revision{}, next_official_config{};
    ULONGLONG next_snapshot{}, next_static{}, static_sampled{};
    int overview_scene{}, overview_metric = 5;
    int static_world{}, static_area_world{};
    std::map<int, int> static_area_ids;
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
LogSink snapshot_log;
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
    Vec3 Position(int id,int world,ManagedObject* map,ManagedObject* manager,int* spawner=nullptr,int* expand_id=nullptr) {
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
                if (expand_id) {
                    if (auto exp_method=Bind(Table,"TDWorldmap","get_expandId",{},"System.Int32"))
                        *expand_id=Value<int>(exp_method,row.Get());
                }
                Require(Finite(position),"Map object coordinates are not finite");return position;
            }
        }
        auto dynamic_method=Bind(MapNamespace,"MapService","GetDynamicData",{"System.Int32"},"Azur.Gameplay.Table.WorldMapObjCfgData");
        if (dynamic_method) {
            ManagedRoot row(api,Call(dynamic_method,map,{&id}));
            if (row.Get() && Field<int>(row.Get(),"worldMapId","System.Int32")==id && Field<int>(row.Get(),"mapId","System.Int32")==world) {
                if (!positioned) position=Field<Vec3>(row.Get(),"pos","UnityEngine.Vector3");
                if (spawner) *spawner=Field<int>(row.Get(),"spawnerId","System.Int32");
                if (expand_id) {
                    try { *expand_id=Field<int>(row.Get(),"expandId","System.Int32"); } catch (const std::exception&) {}
                }
                Require(Finite(position),"Dynamic map object coordinates are not finite");return position;
            }
        }
        Require(positioned,"No verified position exists for this map object");return position;
    }
    std::string MapName(int spawner,int* spawner_type=nullptr,int* object_type=nullptr) {
        if (spawner<=0) return {};
        auto method=Bind(Table,"TDWorldSpawnerTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDWorldSpawner",true);
        if (!method) return {};
        bool print_error=false;ManagedRoot row(api,Call(method,nullptr,{&spawner,&print_error}));
        if (!row.Get()) return {};
        if (spawner_type) {
            if (auto tm=Bind(Table,"TDWorldSpawner","get_type",{},"System.Int32"))
                *spawner_type=Value<int>(tm,row.Get());
        }
        if (object_type) {
            if (auto om=Bind(Table,"TDWorldSpawner","get_objectType",{},"System.Int32"))
                *object_type=Value<int>(om,row.Get());
        }
        auto name=Bind(Table,"TDWorldSpawner","get_name",{},"Lens.Gameplay.Modules.BigWorld.Config.LangString");
        if (!name) return {};
        ManagedRoot localized(api,Call(name,row.Get()));
        return Text(Bind("Lens.Gameplay.Modules.BigWorld.Config","LangString","get_value",{},"System.String"),localized.Get());
    }
    std::string EnemyName(int id) {
        // Low-numbered IDs (<1000) in enemy_pack.json (e.g. pack[1]=角斗蜥, pack[2]=暗焰兽)
        // are test/placeholder rows; real enemy/pack IDs are >= 100000. Rejecting <1000
        // prevents slot indices (0, 1, 2...) from ever mis-resolving to 角斗蜥.
        if (id<1000) return {};
        bool print_error=false;
        auto enemy_method=Bind(Table,"TDEnemyTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDEnemy",true);
        auto lookup_enemy=[&](int enemy_id) -> std::string {
            if (!enemy_method || enemy_id<1000) return {};
            ManagedRoot row(api,Call(enemy_method,nullptr,{&enemy_id,&print_error}));
            if (!row.Get() || Value<int>(Bind(Table,"TDEnemy","get_id",{},"System.Int32"),row.Get())!=enemy_id) return {};
            ManagedRoot localized(api,Call(Bind(Table,"TDEnemy","get_name",{},"Lens.Gameplay.Modules.BigWorld.Config.LangString"),row.Get()));
            return Text(Bind("Lens.Gameplay.Modules.BigWorld.Config","LangString","get_value",{},"System.String"),localized.Get());
        };
        // Follow the official table chain: enemy_pack -> enemyId -> enemy first,
        // avoiding the ID overlap where TDEnemyPack.id != TDEnemyPack.enemyId.
        if (auto method=Bind(Table,"TDEnemyPackTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDEnemyPack",true)) {
            ManagedRoot pack(api,Call(method,nullptr,{&id,&print_error}));
            if (pack.Get() && Value<int>(Bind(Table,"TDEnemyPack","get_id",{},"System.Int32"),pack.Get())==id) {
                if (auto resolved=lookup_enemy(Value<int>(Bind(Table,"TDEnemyPack","get_enemyId",{},"System.Int32"),pack.Get())); !resolved.empty())
                    return resolved;
            }
        }
        return lookup_enemy(id);
    }
    static void ParseDelimitedInts(std::string_view text,std::vector<int>& out) {
        std::size_t i=0;
        while (i<text.size()) {
            while (i<text.size() && (text[i]<'0' || text[i]>'9')) ++i;
            if (i>=text.size()) break;
            int val{};
            auto [ptr,ec]=std::from_chars(text.data()+i,text.data()+text.size(),val);
            if (ec==std::errc{} && val>0) out.push_back(val);
            i=static_cast<std::size_t>(ptr-text.data());
        }
    }
    std::vector<int> ReadEnemyGroupList(int group_id) {
        std::vector<int> packs;
        if (group_id<=0) return packs;
        bool print_error=false;
        auto grp_method=Bind(Table,"TDWorldEnemyGroupTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDWorldEnemyGroup",true);
        if (!grp_method) return packs;
        ManagedRoot row(api,Call(grp_method,nullptr,{&group_id,&print_error}));
        if (!row.Get()) return packs;
        if (auto str_method=Bind(Table,"TDWorldEnemyGroup","get_enemyList",{},"System.String")) {
            ParseDelimitedInts(Text(str_method,row.Get()),packs);
        } else if (auto list_method=Bind(Table,"TDWorldEnemyGroup","get_enemyList",{},"@ref")) {
            ManagedRoot list(api,Call(list_method,row.Get()));
            if (list.Get()) {
                auto count_m=On(list.Get(),"get_Count",{},"System.Int32");
                auto get_m=On(list.Get(),"get_Item",{"System.Int32"},"System.Int32");
                if (count_m && get_m) {
                    const int count=Value<int>(count_m,list.Get());
                    for (int i=0;i<count && i<32;++i) {
                        const int v=Value<int>(get_m,list.Get(),{&i});
                        if (v>0) packs.push_back(v);
                    }
                }
            }
        }
        return packs;
    }
    std::vector<int> ResolveRandomGroupCandidates(int random_id) {
        std::vector<int> group_ids;
        if (random_id<=0) return group_ids;
        bool print_error=false;
        auto rnd_method=Bind(Table,"TDWorldEnemyGroupRandomTable","GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDWorldEnemyGroupRandom",true);
        if (!rnd_method) return group_ids;
        ManagedRoot row(api,Call(rnd_method,nullptr,{&random_id,&print_error}));
        if (!row.Get()) return group_ids;
        auto str_method=Bind(Table,"TDWorldEnemyGroupRandom","get_enemyGroupRandom",{},"System.String");
        if (!str_method) return group_ids;
        // Format: "0#1013,25,1020,10" or "1#1711,100,1020,100|2#..." (pairs of groupId,weight after '#').
        const std::string raw=Text(str_method,row.Get());
        std::size_t pos=0;
        while (pos<raw.size()) {
            const auto bar=raw.find('|',pos);
            const auto seg=std::string_view(raw).substr(pos,bar==std::string::npos?std::string_view::npos:bar-pos);
            const auto hash=seg.find('#');
            const auto body=hash==std::string_view::npos?seg:seg.substr(hash+1);
            std::vector<int> nums;
            ParseDelimitedInts(body,nums);
            for (std::size_t k=0;k<nums.size();k+=2) {
                if (nums[k]>0 && std::find(group_ids.begin(),group_ids.end(),nums[k])==group_ids.end())
                    group_ids.push_back(nums[k]);
            }
            if (bar==std::string::npos) break;
            pos=bar+1;
        }
        return group_ids;
    }
    std::vector<int> GroupEnemyPacks(int expand_id,bool is_random,int sync_group_id=0) {
        if (sync_group_id>0) {
            if (auto packs=ReadEnemyGroupList(sync_group_id); !packs.empty()) return packs;
        }
        if (expand_id<=0) return {};
        if (!is_random) {
            if (auto packs=ReadEnemyGroupList(expand_id); !packs.empty()) return packs;
        }
        for (int gid:ResolveRandomGroupCandidates(expand_id)) {
            if (auto packs=ReadEnemyGroupList(gid); !packs.empty()) return packs;
        }
        if (is_random) return ReadEnemyGroupList(expand_id);
        return {};
    }
    void CreatureMapInfo(ManagedObject* map,int id,int expand_id,std::string_view type_name,Json& item) {
        const bool is_random=(type_name=="RandomEnemies");
        int special{},index{-1},colorful{},special_value{},sync_group_id{};
        std::vector<int> visible_ids,all_ids;
        bool has_sync=false,visible_present=false;
        auto server_method=Bind(MapNamespace,"MapService","GetServerData",{"System.Int32"},"Azur.Gameplay.World.Service.Map.ObjectServerData");
        if (server_method) {
            ManagedRoot server(api,Call(server_method,map,{&id}));
            if (server.Get()) {
                ManagedRoot sync(api,Field<ManagedObject*>(server.Get(),"_syncData","Azur.Gameplay.World.Service.Map.SyncData"));
                if (sync.Get()) {
                    auto* expected=Class(MapNamespace,"EnemyGroupSync");bool is_group=false;
                    for (auto* klass=api.object_get_class(sync.Get());klass;klass=api.class_get_parent(klass))
                        if (klass==expected) {is_group=true;break;}
                    if (is_group) {
                        has_sync=true;
                        special=Value<int>(Bind(MapNamespace,"EnemyGroupSync","get_SpecialType",{},"System.Int32"),sync.Get());
                        index=Value<int>(Bind(MapNamespace,"EnemyGroupSync","get_SpecialIndex",{},"System.Int32"),sync.Get());
                        colorful=Value<int>(Bind(MapNamespace,"EnemyGroupSync","get_ColorfulId",{},"System.Int32"),sync.Get());
                        special_value=Value<int>(Bind(MapNamespace,"EnemyGroupSync","get_SpecialValue",{},"System.Int32"),sync.Get());
                        if (auto hs=Bind(MapNamespace,"EnemyGroupSync","get_HaveSpecial",{},"System.Boolean")) {
                            if (!Value<bool>(hs,sync.Get())) { special=0; special_value=0; }
                        }
                        if (auto gm=Bind(MapNamespace,"EnemyGroupSync","get_GroupId",{},"System.Int32"))
                            sync_group_id=Value<int>(gm,sync.Get());
                        else if (auto egm=Bind(MapNamespace,"EnemyGroupSync","get_EnemyGroupId",{},"System.Int32"))
                            sync_group_id=Value<int>(egm,sync.Get());
                        auto read_int_list=[&](ManagedObject* list,std::vector<int>& out) {
                            if (!list) return;
                            const int count=Value<int>(On(list,"get_Count",{},"System.Int32"),list);
                            if (count>0 && count<=100000) {
                                const auto get=On(list,"get_Item",{"System.Int32"},"System.Int32");
                                for (int i=0;i<count && i<16;++i) out.push_back(Value<int>(get,list,{&i}));
                            }
                        };
                        ManagedRoot visible(api,Call(Bind(MapNamespace,"EnemyGroupSync","get_VisibleEnemies",{},"@ref"),sync.Get()));
                        visible_present=(visible.Get()!=nullptr);
                        read_int_list(visible.Get(),visible_ids);
                        ManagedRoot all(api,Call(Bind(MapNamespace,"EnemyGroupSync","get_AllEnemies",{},"@ref"),sync.Get()));
                        read_int_list(all.Get(),all_ids);
                    }
                }
            }
        }
        // If EnemyGroupSync is present and VisibleEnemies is empty while AllEnemies (or the
        // VisibleEnemies list itself) exists, all creatures in this group are already caught/killed.
        const bool group_empty=has_sync && visible_ids.empty() && (visible_present || !all_ids.empty());
        if (group_empty) {
            item["group_empty"]=true;
            item["available"]=false;
            special=0;
            special_value=0;
        }
        // If a special/rare creature is recorded at SpecialIndex, verify that slot is still
        // present in VisibleEnemies (not already caught/killed).
        bool is_rare=has_sync && !group_empty && ((special>=1 && special<=5) || special_value>0);
        if (is_rare && !visible_ids.empty() && index>=0) {
            bool special_alive=false;
            if (std::find(visible_ids.begin(),visible_ids.end(),index)!=visible_ids.end()) {
                special_alive=true;
            } else if (index<static_cast<int>(all_ids.size()) && all_ids[static_cast<std::size_t>(index)]>=1000) {
                special_alive=std::find(visible_ids.begin(),visible_ids.end(),
                    all_ids[static_cast<std::size_t>(index)])!=visible_ids.end();
            }
            if (!special_alive) {
                is_rare=false;
                special=0;
                special_value=0;
            }
        }
        if (has_sync) {
            if (special>=0 && special<=5) item["shiny"]=special==2 || special==3 || special==5;
            item["special_type"]=special;item["colorful_id"]=colorful;item["special_value"]=special_value;
        }
        const auto& raw_sync_ids=!visible_ids.empty()?visible_ids:all_ids;
        const auto pack_ids=GroupEnemyPacks(expand_id,is_random,sync_group_id);
        std::string names;std::set<std::string> seen;
        const auto resolve_val=[&](int raw) -> std::string {
            if (raw>=1000) return EnemyName(raw);
            if (raw>=0 && raw<static_cast<int>(pack_ids.size())) return EnemyName(pack_ids[static_cast<std::size_t>(raw)]);
            return {};
        };
        const auto append_name=[&](const std::string& name) {
            if (!name.empty() && seen.insert(name).second) {if (!names.empty()) names+=" / ";names+=name;}
        };
        if (has_sync && is_rare && index>=0) {
            std::string rare;
            if (index<static_cast<int>(pack_ids.size())) rare=EnemyName(pack_ids[static_cast<std::size_t>(index)]);
            if (rare.empty() && index<static_cast<int>(raw_sync_ids.size())) rare=resolve_val(raw_sync_ids[static_cast<std::size_t>(index)]);
            append_name(rare);
            if (!names.empty()) item["rare_name"]=names;
        }
        for (int raw:raw_sync_ids) {
            if (seen.size()>=2) break;
            append_name(resolve_val(raw));
        }
        bool from_table=false;
        if (names.empty() && !pack_ids.empty()) {
            from_table=true;
            for (int pid:pack_ids) {
                if (seen.size()>=2) break;
                append_name(EnemyName(pid));
            }
        }
        if (is_rare && !item.contains("rare_name") && !names.empty()) item["rare_name"]=names;
        std::string prefix;
        if (is_rare) {
            switch (special) {
                case 1:prefix="★异色 ";break;case 2:prefix="★闪光 ";break;case 3:prefix="★闪光异色 ";break;
                case 4:prefix="★星彩 ";break;case 5:prefix="★闪光星彩 ";break;
                default:if (special_value>0) prefix="★特殊 ";break;
            }
        }
        if (!names.empty()) {
            item["name"]=prefix+names;
            item["name_source"]=from_table?"enemy_group_table":"enemy_group_sync";
        } else if (!prefix.empty() && item["name"].is_string()) {
            item["name"]=prefix+item["name"].get<std::string>();
        }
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
                    int spawner{},expand_id{},spawner_type{};auto p=r.Position(id,world,map,manager,&spawner,&expand_id);
                    std::string name;
                    try {name=r.MapName(spawner,&spawner_type);} catch (const std::exception& exception) {if (errors.size()<16) errors.push_back(exception.what());}
                    // Empty nest/egg-spawner containers (objectType=3, type=60, empty name) are not
                    // collectible items or actual eggs; live eggs are read from EntityManager + radar.
                    if (category.group==3 && spawner_type==60 && name.empty()) continue;
                    const bool fallback=name.empty();
                    if (fallback) name=category.label;
                    auto item=Item(id,world,p,category.group,std::move(name));
                    item["type"]=type;
                    item["type_name"]=category.type;
                    item["name_source"]=fallback?"category":"world_spawner";
                    const bool on=r.Value<bool>(active,map,{&id});
                    item["active"]=on;
                    if (category.group!=6) {
                        const bool done=r.Value<bool>(complete,map,{&id});
                        item["completed"]=done;item["available"]=!done && on;
                    }
                    if (category.group==5) {
                        try {r.CreatureMapInfo(map,id,expand_id,category.type,item);}
                        catch (const std::exception& exception) {if (errors.size()<16) errors.push_back(exception.what());}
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
    // Read full-map dynamic Kibo Eggs from MapService.m_Server.m_DynamicWorldObj
    // (pure local read, zero network packets, real-time IsObjectActive/IsObjectComplete).
    try {
        ManagedRoot srv(r.api,r.Field<ManagedObject*>(map,"m_Server","Azur.Gameplay.World.Service.Map.ServerMap"));
        if (srv.Get()) {
            ManagedRoot dyn(r.api,r.Field<ManagedObject*>(srv.Get(),"m_DynamicWorldObj","@ref"));
            if (dyn.Get()) {
                auto vals_m=r.On(dyn.Get(),"get_Values",{},"@ref");
                ManagedRoot vals(r.api,vals_m?r.Call(vals_m,dyn.Get()):nullptr);
                if (vals.Get()) {
                    auto begin=r.On(vals.Get(),"GetEnumerator",{},"@value");
                    ManagedRoot en(r.api,begin?r.Call(begin,vals.Get()):nullptr);
                    if (en.Get()) {
                        auto move_next=r.On(en.Get(),"MoveNext",{},"System.Boolean");
                        auto current=r.On(en.Get(),"get_Current",{},"Azur.Gameplay.Table.WorldMapObjCfgData");
                        for (int n=0;move_next && current && n<4096 && r.Value<bool>(move_next,en.Get());++n) {
                            try {
                                ManagedRoot cfg(r.api,r.Call(current,en.Get()));
                                if (!cfg.Get()) continue;
                                int id=r.Field<int>(cfg.Get(),"worldMapId","System.Int32");
                                const int map_id=r.Field<int>(cfg.Get(),"mapId","System.Int32");
                                if (id<=0 || (map_id>0 && map_id!=world) || seen.contains(id)) continue;
                                const Vec3 p=r.Field<Vec3>(cfg.Get(),"pos","UnityEngine.Vector3");
                                if (!Finite(p)) continue;
                                const int spawner=r.Field<int>(cfg.Get(),"spawnerId","System.Int32");
                                int sp_type{},obj_type{-1};
                                std::string name=r.MapName(spawner,&sp_type,&obj_type);
                                if (obj_type!=31 && name.find("奇波蛋")==std::string::npos) continue;
                                seen.insert(id);
                                if (name.empty()) name="奇波蛋";
                                auto item=Item(id,world,p,4,std::move(name));
                                item["type"]=obj_type;
                                item["type_name"]="KiboEgg";
                                item["name_source"]="dynamic_world_obj";
                                item["source"]="dynamic_egg";
                                const bool on=r.Value<bool>(active,map,{&id});
                                const bool done=r.Value<bool>(complete,map,{&id});
                                item["active"]=on;
                                item["completed"]=done;
                                item["available"]=!done && on;
                                items.push_back(std::move(item));
                            } catch (const std::exception&) {}
                        }
                    }
                }
            }
        }
    } catch (const std::exception& exception) {
        if (errors.size()<16) errors.push_back(std::string("dynamic_world_obj: ")+exception.what());
    }
    state.static_items=std::move(items);state.static_errors=std::move(errors);
    state.static_world=world;state.static_sampled=GetTickCount64();state.static_ready=true;
    state.next_static=state.static_sampled+10000;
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
            if (auto shiny=r.On(data.Get(),"get_IsFlash",{},"System.Boolean"))
                item["shiny"]=r.Value<bool>(shiny,data.Get());
            if (auto stype=r.On(data.Get(),"get_SpecialTypeParam",{},"System.Int32"))
                item["special_type"]=r.Value<int>(stype,data.Get());
            if (auto colorful=r.On(data.Get(),"get_ColorfulId",{},"System.Int32"))
                item["colorful_id"]=r.Value<int>(colorful,data.Get());
            if (auto sparam=r.On(data.Get(),"get_SpecialParam",{},"System.Int32"))
                item["special_value"]=r.Value<int>(sparam,data.Get());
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
    int radar_kibos{};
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
        auto name=raw.value("label",std::string{});
        if (name.empty()) name="闪光奇波";
        if (!name.starts_with("★")) name="★"+name;
        ++radar_kibos;
        const bool shiny=name.find("闪光")!=std::string::npos;
        RadarTarget target{id,oid,world,index,2,state.radar_sequence,state.radar_token,p,name};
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
            if (found->value("source",std::string{})!="live_entity") {
                (*found)["name"]=name;
                (*found)["name_source"]="radar";
            }
            (*found)["source"]="radar";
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
    if (!preserve_aliases) {
        result["radar_summary"]={
            {"done",true},
            {"kibos",radar_kibos},
            {"total",radar_kibos}
        };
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
Json OfficialExploration(Reader& reader,const LuaBridge& lua,int world,ManagedObject* map,ManagedObject* manager) {
    if (state.official_world!=world || state.official_revision==0) {
        state.official_world=world;
        ++state.official_revision;
        state.official_geometry.clear();
    }
    std::string output,error;
    const std::string script="local m=rawget(_G,'__kibo_official_exploration'); if not m then return '{\"error\":\"official_exploration module not loaded\"}' end return m.snapshot("+
        std::to_string(world)+","+std::to_string(state.official_revision)+","+
        std::to_string(state.overview_scene)+","+std::to_string(state.overview_metric)+")";
    if (!lua.Evaluate(script,output,error)) return {{"error",error}};
    auto report=Json::parse(output,nullptr,false);
    if (!report.is_object()) return {{"error","Invalid official exploration JSON"}};
    if (!report.contains("groups") || !report.contains("points")) return report;
    auto rows=Json::array();
    Vec3 origin{};
    bool has_origin=false;
    try {origin=reader.PlayerPosition();has_origin=true;} catch (const std::exception&) {}
    for (auto& point:report["points"]) {
        const int id=point.at("id").get<int>();
        try {
            auto previous=state.official_geometry.find(id);
            if (previous==state.official_geometry.end()) {
                int spawner{};
                const auto position=reader.Position(id,world,map,manager,&spawner);
                std::string name;
                try {name=reader.MapName(spawner);} catch (const std::exception&) {}
                const auto& labels=point.at("labels");
                if (name.empty() && !labels.empty()) name=labels.front().get<std::string>();
                previous=state.official_geometry.emplace(id,Item(id,world,position,0,std::move(name))).first;
            }
            auto item=previous->second;
            item["categories"]=std::move(point["categories"]);
            item["completed"]=point["completed"];
            if (item["completed"].is_boolean()) item["available"]=!item["completed"].get<bool>();
            item["visited"]=movement::CollectionVisited(world,id);
            if (has_origin) {
                const Vec3 position{item["x"].get<float>(),item["y"].get<float>(),item["z"].get<float>()};
                item["distance"]=std::sqrt(DistanceSquared(position,origin));
            }
            rows.push_back(std::move(item));
        } catch (const std::exception&) {
            // Metadata can be present in the official totals before a point's coordinates are available.
        }
    }
    report.erase("points");
    report["items"]=std::move(rows);
    report["world_id"]=world;
    if (report.contains("details") && report["details"].is_object() && report["details"].contains("items") &&
        report["details"]["items"].is_array()) {
        for (auto& detail:report["details"]["items"]) {
            const auto tp=detail.find("teleport_id");
            if (tp==detail.end() || !tp->is_number_integer()) continue;
            const int id=tp->get<int>();
            if (id<=0) continue;
            try {
                auto cached=state.official_geometry.find(id);
                Vec3 position{};
                if (cached!=state.official_geometry.end()) {
                    position={cached->second["x"].get<float>(),cached->second["y"].get<float>(),cached->second["z"].get<float>()};
                } else {
                    int spawner{};
                    position=reader.Position(id,world,map,manager,&spawner);
                    state.official_geometry.emplace(id,Item(id,world,position,0,{}));
                }
                detail["x"]=position.x;detail["y"]=position.y;detail["z"]=position.z;
                if (has_origin) detail["distance"]=std::sqrt(DistanceSquared(position,origin));
                detail["visited"]=movement::CollectionVisited(world,id);
            } catch (const std::exception&) {
                detail["teleport_id"]=nullptr;
            }
        }
    }
    return report;
}

struct KiboTarget {
    int id{};
    int priority{}; // 3 = L1 live entity, 2 = L2 radar, 1 = L3 static spawn
    Vec3 pos{};
    std::string name;
    std::string tag;
    bool rare{};
    bool has_distance{};
    double distance{};
    bool has_active{};
    bool active{};
    bool visited{};
    bool is_radar{};
};

void AddStarlinkLiveDetails(const LuaBridge& lua,int world,const Json& items,Json& details,bool has_origin,Vec3 origin) {
    auto int_or=[](const Json& j,const char* k,int def=0) {
        const auto it=j.find(k);
        return it!=j.end() && it->is_number_integer() ? it->get<int>() : def;
    };
    auto bool_or=[](const Json& j,const char* k,bool def=false) {
        const auto it=j.find(k);
        return it!=j.end() && it->is_boolean() ? it->get<bool>() : def;
    };
    auto str_or=[](const Json& j,const char* k) -> std::string {
        const auto it=j.find(k);
        return it!=j.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    auto rare_tag=[&](const Json& item) -> std::string {
        const int kind=int_or(item,"special_type",0);
        switch (kind) {
            case 1: return "异色";
            case 2: return "闪光";
            case 3: return "闪光 · 异色";
            case 4: return "星彩";
            case 5: return "闪光 · 星彩";
            default: break;
        }
        const auto name=str_or(item,"name");
        const bool is_radar=str_or(item,"source")=="radar" || str_or(item,"name_source")=="radar";
        if (is_radar || name.starts_with("★")) {
            std::string tag;
            auto add=[&](const char* part) { if (!tag.empty()) tag+=" · "; tag+=part; };
            if (name.find("闪光")!=std::string::npos || bool_or(item,"shiny",false)) add("闪光");
            if (name.find("异色")!=std::string::npos) add("异色");
            if (name.find("星彩")!=std::string::npos) add("星彩");
            return tag.empty() ? "特殊" : tag;
        }
        if (bool_or(item,"shiny",false)) return "闪光";
        return {};
    };
    auto clean_name=[&](const Json& item) -> std::string {
        auto rname=str_or(item,"rare_name");
        if (!rname.empty()) return rname;
        auto name=str_or(item,"name");
        for (const char* prefix : {"★闪光异色 ","★闪光星彩 ","★闪光 ","★异色 ","★星彩 ","★特殊 ","★"}) {
            const std::size_t len=std::strlen(prefix);
            if (name.starts_with(prefix)) { name.erase(0,len); break; }
        }
        return name.empty() ? "奇波" : name;
    };
    std::set<std::string> special_species;
    if (details.contains("items") && details["items"].is_array()) {
        for (const auto& species:details["items"]) {
            if (str_or(species,"tag")=="特殊奇波") {
                const auto sname=str_or(species,"name");
                if (!sname.empty()) special_species.insert(sname);
            }
        }
    }
    std::vector<KiboTarget> targets;
    targets.reserve(items.size());
    for (const auto& item:items) {
        if (int_or(item,"group",0)!=5) continue;
        const int id=int_or(item,"id",0);
        if (id==0) continue;
        if (!item.contains("x") || !item["x"].is_number() || !item.contains("y") || !item["y"].is_number() ||
            !item.contains("z") || !item["z"].is_number()) continue;
        KiboTarget t;
        t.id=id;
        t.pos={item["x"].get<float>(),item["y"].get<float>(),item["z"].get<float>()};
        const auto source=str_or(item,"source");
        const auto name_source=str_or(item,"name_source");
        t.is_radar=(source=="radar" || name_source=="radar");
        t.priority=(source=="live_entity") ? 3 : (t.is_radar ? 2 : 1);
        if (t.priority==1) {
            if (bool_or(item,"completed",false) || bool_or(item,"group_empty",false)) continue;
            if (item.contains("active") && item["active"].is_boolean() && !item["active"].get<bool>()) continue;
        }
        t.name=clean_name(item);
        const bool is_special_species=std::any_of(special_species.begin(),special_species.end(),
            [&](const std::string& s){ return t.name.find(s)!=std::string::npos; });
        t.tag=rare_tag(item);
        if (is_special_species) t.tag=t.tag.empty() ? std::string("特殊奇波") : ("特殊奇波 · " + t.tag);
        t.rare=!t.tag.empty();
        if (!t.rare) t.tag="普通";
        if (has_origin) {
            t.has_distance=true;
            t.distance=std::sqrt(DistanceSquared(t.pos,origin));
        }
        if (item.contains("active") && item["active"].is_boolean()) {
            t.has_active=true;
            t.active=item["active"].get<bool>();
        }
        t.visited=movement::CollectionVisited(world,id);
        targets.push_back(std::move(t));
    }
    // Sort by trust priority descending (L1 live > L2 radar > L3 static), then merge within 8m.
    std::stable_sort(targets.begin(),targets.end(),[](const KiboTarget& a,const KiboTarget& b) {
        if (a.priority!=b.priority) return a.priority>b.priority;
        if (a.rare!=b.rare) return a.rare>b.rare;
        return a.distance<b.distance;
    });
    std::vector<KiboTarget> merged;
    merged.reserve(targets.size());
    for (auto& t:targets) {
        auto existing=std::find_if(merged.begin(),merged.end(),[&](const KiboTarget& m) {
            return m.id==t.id || DistanceSquared(m.pos,t.pos)<64.0;
        });
        if (existing!=merged.end()) {
            if (!existing->rare && t.rare && t.priority>=2) { existing->rare=true; existing->tag=t.tag; }
            if (t.visited) existing->visited=true;
            continue;
        }
        merged.push_back(std::move(t));
    }
    Json detected=Json::array();
    std::string coords;
    for (const auto& t:merged) {
        if (!coords.empty()) coords+=',';
        coords+="{"+std::to_string(t.id)+","+std::to_string(t.pos.x)+","+std::to_string(t.pos.y)+","+std::to_string(t.pos.z)+"}";
        Json entry{{"id",t.id},{"name",t.name},{"tag",t.tag},
            {"x",t.pos.x},{"y",t.pos.y},{"z",t.pos.z},
            {"rare",t.rare},{"completed",nullptr},{"area_id",nullptr},{"teleport_id",t.id},
            {"visited",t.visited}};
        if (t.has_distance) entry["distance"]=t.distance;
        if (t.has_active) entry["active"]=t.active;
        if (t.is_radar) entry["source"]="radar";
        detected.push_back(std::move(entry));
    }
    if (!coords.empty()) {
        std::string output,error;
        const std::string script="local m=rawget(_G,'__kibo_official_exploration'); return m and m.rareAreas("+
            std::to_string(world)+",{"+coords+"}) or '{}'";
        if (lua.Evaluate(script,output,error)) {
            const auto areas=Json::parse(output,nullptr,false);
            if (areas.is_object()) for (auto& item:detected) {
                if (const auto it=areas.find(item.at("id").dump());it!=areas.end()) item["area_id"]=*it;
            }
        }
    }
    details["detect_items"]=std::move(detected);
}

void AddResourceGroupDetails(const LuaBridge& lua,int world,const Json& items,Json& official,
    int group,const char* metric_name,bool has_origin,Vec3 origin) {
    auto int_or=[](const Json& j,const char* k,int def=0) {
        const auto it=j.find(k);
        return it!=j.end() && it->is_number_integer() ? it->get<int>() : def;
    };
    auto bool_or=[](const Json& j,const char* k,bool def=false) {
        const auto it=j.find(k);
        return it!=j.end() && it->is_boolean() ? it->get<bool>() : def;
    };
    auto str_or=[](const Json& j,const char* k) -> std::string {
        const auto it=j.find(k);
        return it!=j.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    auto contains_any=[](const std::string& text,std::initializer_list<const char*> needles) {
        for (const char* n:needles) if (text.find(n)!=std::string::npos) return true;
        return false;
    };
    auto egg_tag=[&](const std::string& name) -> std::string {
        std::string tier;
        if (name.find("闪耀")!=std::string::npos) tier="闪耀 · ";
        else if (name.find("奇特")!=std::string::npos) tier="奇特 · ";
        if (contains_any(name,{"火","炎","炽","焰","熔","赤"})) return tier+"火系";
        if (contains_any(name,{"冰","霜"})) return tier+"冰系";
        if (contains_any(name,{"水","海","苍","蓝"})) return tier+"水系";
        if (contains_any(name,{"木","草","森","翠","绿","叶","芽"})) return tier+"木系";
        if (contains_any(name,{"风","羽","岚","青"})) return tier+"风系";
        if (contains_any(name,{"地","岩","土","砂","石","褐"})) return tier+"地系";
        if (contains_any(name,{"雷","电"})) return tier+"雷系";
        if (contains_any(name,{"光","星","金","圣","耀"})) return tier+"光系";
        if (contains_any(name,{"暗","影","夜","幽","黑"})) return tier+"暗系";
        if (!tier.empty()) return tier+"地区蛋";
        return "普通奇波蛋";
    };
    if (world!=state.static_area_world) {
        state.static_area_ids.clear();
        state.static_area_world=world;
    }
    struct PendingArea { int id{}; Vec3 pos{}; };
    std::vector<PendingArea> pending;
    Json rows=Json::array();
    for (const auto& item:items) {
        if (int_or(item,"group",0)!=group) continue;
        const int id=int_or(item,"id",0);
        if (id==0) continue;
        if (!item.contains("x") || !item["x"].is_number() || !item.contains("y") || !item["y"].is_number() ||
            !item.contains("z") || !item["z"].is_number()) continue;
        const Vec3 pos{item["x"].get<float>(),item["y"].get<float>(),item["z"].get<float>()};
        auto name=str_or(item,"name");
        const auto type_name=str_or(item,"type_name");
        if (name.empty()) name=(group==4) ? "奇波蛋" : "采集物";
        const auto source=str_or(item,"source");
        std::string tag;
        if (group==3) {
            if (type_name=="PlayableBreakableItem") tag="矿石/采集";
            else if (type_name=="BreakableItem") tag="可破坏物";
            else tag="采集物";
        } else {
            if (source=="static_egg") tag="固定 · "+egg_tag(name);
            else tag=egg_tag(name);
        }
        const bool done=bool_or(item,"completed",false);
        const bool active=!item.contains("active") || !item["active"].is_boolean() || item["active"].get<bool>();
        const bool collected=done || !active;
        if (group==3 && state.static_area_ids.find(id)==state.static_area_ids.end()) {
            pending.push_back({id,pos});
        }
        Json row{{"id",id},{"area_id",nullptr},{"name",std::move(name)},{"tag",std::move(tag)},
            {"x",pos.x},{"y",pos.y},{"z",pos.z},
            {"source",source},{"completed",collected},{"candidate",false},{"teleport_id",id},
            {"visited",movement::CollectionVisited(world,id)}};
        if (has_origin) row["distance"]=std::sqrt(DistanceSquared(pos,origin));
        rows.push_back(std::move(row));
    }
    if (group==3) {
        constexpr std::size_t kChunk=128;
        for (std::size_t offset=0;offset<pending.size();offset+=kChunk) {
            const std::size_t end=std::min(pending.size(),offset+kChunk);
            std::string coords;
            for (std::size_t i=offset;i<end;++i) {
                if (!coords.empty()) coords+=',';
                coords+="{"+std::to_string(pending[i].id)+","+std::to_string(pending[i].pos.x)+","+
                    std::to_string(pending[i].pos.y)+","+std::to_string(pending[i].pos.z)+"}";
                state.static_area_ids[pending[i].id]=0;
            }
            std::string output,error;
            const std::string script="local m=rawget(_G,'__kibo_official_exploration'); return m and m.rareAreas("+
                std::to_string(world)+",{"+coords+"}) or '{}'";
            if (lua.Evaluate(script,output,error)) {
                const auto areas=Json::parse(output,nullptr,false);
                if (areas.is_object()) {
                    for (std::size_t i=offset;i<end;++i) {
                        const auto it=areas.find(std::to_string(pending[i].id));
                        if (it!=areas.end() && it->is_number_integer()) state.static_area_ids[pending[i].id]=it->get<int>();
                    }
                }
            }
        }
        for (auto& row:rows) {
            const auto it=state.static_area_ids.find(row.at("id").get<int>());
            if (it!=state.static_area_ids.end() && it->second>0) row["area_id"]=it->second;
        }
    }
    official["details"]={{"metric",metric_name},{"items",std::move(rows)}};
}

Json Collection(Reader& r,const LuaBridge& lua) {
    Json result{{"ready",false},{"scanning",false},{"total",nullptr},{"world_id",nullptr},{"items",Json::array()}};
    try {
        const int world=r.WorldId();result["world_id"]=world;
        ManagedRoot map(r.api,r.Map());Require(map.Get()!=nullptr,"The map service is unavailable");
        Require(r.Prepared(map.Get()),"The scene map is still loading");
        ManagedRoot manager(r.api,r.MapManager());
        result["official"]=OfficialExploration(r,lua,world,map.Get(),manager.Get());
        const bool needs_live_static = state.overview_metric == 5 || state.overview_metric == 10 || state.overview_metric == 11;
        if (world!=state.static_world || !state.static_ready || (needs_live_static && GetTickCount64()>=state.next_static)) ScanStatic(r,world,map.Get(),manager.Get());
        auto items=state.static_items,errors=state.static_errors;
        AppendCreatures(r,world,items,errors);
        try {MergeRadar(r,lua,world,items,result);}catch (const std::exception& exception) {DropRadarRows();result["radar_error"]=exception.what();}
        const auto transfer_unlocks=ReadTransferUnlocks(r.api,world);
        Vec3 origin{};bool has_origin=false;
        try {origin=r.PlayerPosition();has_origin=true;}catch (const std::exception& exception) {result["distance_error"]=exception.what();}
        if (auto& official=result["official"];official.is_object()) {
            if (official.contains("area_overview") && official["area_overview"].is_object() &&
                official["area_overview"].value("scene_id",0)==world) {
                int gather_done{},gather_total{},egg_done{},egg_total{};
                for (const auto& item:items) {
                    const auto g_it=item.find("group");
                    const int g=(g_it!=item.end() && g_it->is_number_integer()) ? g_it->get<int>() : 0;
                    if (g!=3 && g!=4) continue;
                    const bool done=item.contains("completed") && item["completed"].is_boolean() && item["completed"].get<bool>();
                    const bool active=!item.contains("active") || !item["active"].is_boolean() || item["active"].get<bool>();
                    const bool collected=done || !active;
                    if (g==3) { ++gather_total; if (collected) ++gather_done; }
                    else { ++egg_total; if (collected) ++egg_done; }
                }
                auto& metrics=official["area_overview"]["metrics"];
                if (!metrics.is_object()) metrics=Json::object();
                metrics["gatherables"]={{"count",gather_done},{"total",gather_total}};
                metrics["kibo_eggs"]={{"count",egg_done},{"total",egg_total}};
            }
            if (official.contains("details") && official["details"].is_object() &&
                official["details"].value("metric",std::string{})=="starlinks") {
                AddStarlinkLiveDetails(lua,world,items,official["details"],has_origin,origin);
            } else if (state.overview_metric==10 &&
                official.value("current_overview_scene",0)==world &&
                (state.overview_scene==0 || state.overview_scene==world)) {
                AddResourceGroupDetails(lua,world,items,official,3,"gatherables",has_origin,origin);
            } else if (state.overview_metric==11 &&
                official.value("current_overview_scene",0)==world &&
                (state.overview_scene==0 || state.overview_scene==world)) {
                AddResourceGroupDetails(lua,world,items,official,4,"kibo_eggs",has_origin,origin);
            }
        }
        for (auto& item:items) {
            if (item["group"]==6) {
                const auto mark=transfer_unlocks.find(item["id"].get<int>());
                item["unlocked"]=nullptr;
                if (mark!=transfer_unlocks.end()) {
                    item["unlocked"]=mark->second;
                    item["available"]=!mark->second && item.value("active",false);
                }
            }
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
  {'done','done'},{'active','active'},{'autoTp','autoTp'},{'msg','msg'},{'debug','debug'}}) do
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
        if (!raw.is_object() || raw.value("index",0)!=target.index || raw.value("kind",0)!=target.kind || raw.value("oid",0)!=target.object_id) continue;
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

void SetLogSink(LogSink sink) noexcept { snapshot_log = sink; }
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
void RefreshExplorationSnapshot() noexcept {state.official_world=0;state.next_official_config=state.next_snapshot=0;}
void SelectExplorationMap(int scene_id) noexcept {
    state.overview_scene=scene_id;
    state.next_snapshot=0;
}
void SelectExplorationMetric(int metric) noexcept {
    state.overview_metric=metric;
    state.next_snapshot=0;
}
void BindLuaBridge(Il2cpp& api,const LuaBridge& lua) {
    if (!api.IsGameThread()) return;
    SelectRuntime(api);
    state.lua=&lua;
}
std::map<int,bool> ReadTransferUnlocks(Il2cpp& api,int world_id) {
    if (!api.IsGameThread() || state.api!=&api || !state.lua || world_id<=0) return {};
    const std::string script="local m=rawget(_G,'__kibo_transfer_unlocks'); if not m then return '{}' end return m.snapshot("+
        std::to_string(world_id)+")";
    std::string output,error;
    if (!state.lua->Evaluate(script,output,error)) return {};
    const auto parsed=Json::parse(output,nullptr,false);
    if (!parsed.is_object()) return {};
    std::map<int,bool> states;
    for (const auto& [key,value]:parsed.items()) {
        int id{};
        const auto end=key.data()+key.size();
        const auto number=std::from_chars(key.data(),end,id);
        if (number.ec==std::errc{} && number.ptr==end && id>0 && value.is_boolean())
            states.emplace(id,value.get<bool>());
    }
    return states;
}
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
            ManagedRoot data(api,reader.EntityData(handle.Get()));
            auto* klass=api.object_get_class(data.Get());
            const char* cname=klass && api.class_get_name?api.class_get_name(klass):nullptr;
            if (!cname || std::string_view(cname)!="WorldItemData") {
                Require(reader.HitPoints(data.Get())>0,"The collection creature is no longer alive");
            }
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
