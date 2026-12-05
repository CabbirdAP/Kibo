#include "kibo/features/world_map.hpp"
#include "kibo/features/movement.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/native_hooks.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <vector>

namespace kibo::world_map {
namespace {
// Recovered reference: 0x70370 cursor/map conversion; 0x70010 initial transfer;
// 0x70A30 streaming wait; 0x70C50/0x6ED20/0x6E910 surface/collision sampling.
// Actual game layouts and calls are verified through IL2CPP metadata.
struct Vec2 { float x{}, y{}; };
struct Vec3 { float x{}, y{}, z{}; };
struct Matrix { float columns[16]{}; };
static_assert(sizeof(Vec2)==8 && sizeof(Vec3)==12 && sizeof(Matrix)==64);
Il2cpp* api{};
using Root=std::unique_ptr<ManagedRoot>;
bool ready{}, map_enabled{}, close_map{true}, requires_info{}, exploration_hold{};
std::string init_error, last_error, layout_warning;
struct Bindings {
    const void *shown{}, *page{}, *close{}, *camera{}, *screen_width{}, *screen_height{}, *screen_local{};
    const void *proxy{}, *world_id{}, *area_id{}, *area_data{}, *area_height{}, *local_to_world{};
    const void *position_manager{}, *my_component{}, *manager_check{}, *component_check{}, *out_stuck{};
    const void *vertical_nav{}, *nearest_nav{}, *sample{}, *vertical{}, *align{}, *height{};
    void *page_class{}, *map_rect{}, *map_data{}, *scene{}, *matrix{}, *controller{}, *check{};
    int collision_mask{};
} b;
MethodHook out_stuck_hook;
using OutStuckFn=void(__fastcall*)(ManagedObject*,std::uint64_t,const void*);
OutStuckFn original_out_stuck{};
std::atomic<unsigned> in_flight{};
std::atomic<bool> suppress{};
std::atomic<ManagedObject*> suppression_owner{};
struct Transfer {
    bool active{}, has_height{}, checks_owned{}, original_check{};
    Vec3 target{}, hold{};
    float search_height{200};
    ULONGLONG started{};
    unsigned frame{};
    int world{};
    Root manager, component;
} transfer;

[[noreturn]] void Fail(std::string message) { throw std::runtime_error(std::move(message)); }
void RequireGame() { if(!api || !api->IsGameThread()) Fail("Map teleport requires the Game dispatcher"); }
Root Hold(ManagedObject* value, bool pin=false) {
    if(!value) Fail("Map teleport managed object is unavailable");
    auto root=std::make_unique<ManagedRoot>(*api,value,pin);
    if(!root->Get()) Fail("Cannot retain map teleport object");
    return root;
}
void* Class(std::string_view ns,std::string_view name) {
    if(auto* value=api->FindClass(ns,name))return value;
    // 某些客户端把 Unity 内建值类型放在别的命名空间/已裁剪的转发程序集里，
    // 这里按“唯一简单名”回退；仍有歧义时保持失败，避免拿错类型。
    if(auto* value=api->FindClassUnique(name))return value;
    Fail("Missing map class: "+std::string(ns)+"."+std::string(name));
}
const void* Method(void* klass,std::string_view name,std::initializer_list<std::string_view> args,std::string_view result,bool is_static=false) {
    auto* value=api->FindMethod(klass,name,{args.begin(),args.size()},result,is_static);
    if(!value)Fail("Missing map method signature: "+std::string(name));return value;
}
void* Field(void* klass,std::string_view name,std::string_view type) {
    auto* value=api->FindField(klass,name,type,false);if(!value)Fail("Missing map field/type: "+std::string(name));return value;
}
ManagedObject* Invoke(const void* method,ManagedObject* object=nullptr,std::initializer_list<void*> args={}) {
    std::string error;void* instance=object;
    if(object && api->class_is_valuetype(api->method_get_class(method)))instance=api->object_unbox(object);
    auto* result=api->Invoke(method,instance,const_cast<void**>(args.begin()),error);
    if(!error.empty())Fail(error);return result;
}
template<class T> T Value(ManagedObject* object) {
    if(!object)Fail("Map managed result is null");
    std::uint32_t align{};
    if(api->class_value_size(api->object_get_class(object),&align)!=sizeof(T))Fail("Map managed value size mismatch");
    T result{};std::memcpy(&result,api->object_unbox(object),sizeof(T));return result;
}
ManagedObject* Ref(ManagedObject* object,void* field) {
    ManagedObject* result{};api->field_get_value(object,field,&result);return result;
}
void Layout(void* klass,std::size_t size,std::initializer_list<std::string_view> fields) {
    std::uint32_t align{};
    if(!api->class_is_valuetype(klass) || api->class_value_size(klass,&align)!=size)Fail("Unity value layout size mismatch");
    std::size_t first{},index{};
    for(auto name:fields) {
        const auto offset=api->field_get_offset(Field(klass,name,"System.Single"));
        if(index==0)first=offset;
        if(offset-first!=index*sizeof(float))Fail("Unity value field order mismatch");
        ++index;
    }
}
bool Finite(Vec3 p) {return std::isfinite(p.x)&&std::isfinite(p.y)&&std::isfinite(p.z);}
bool GroundValid(Vec3 p,Vec3 origin,float max_horizontal_squared=400.f) {
    const float x=p.x-origin.x,z=p.z-origin.z;
    return Finite(p)&&p.y>-500&&p.y<2000&&x*x+z*z<max_horizontal_squared;
}
int CurrentWorld() {auto proxy=Hold(Invoke(b.proxy));return Value<int>(Invoke(b.world_id,proxy->Get()));}
Root CurrentComponent(ManagedObject* manager) {
    auto controller=Hold(Ref(manager,b.controller));
    return Hold(Invoke(b.my_component,controller->Get()),true);
}
Vec3 CurrentPosition() {
    double x{},y{},z{};std::string error;
    if(!movement::GetPosition(x,y,z,error))Fail(error);
    Vec3 p{static_cast<float>(x),static_cast<float>(y),static_cast<float>(z)};
    if(!Finite(p))Fail("Current position is not finite");return p;
}
void Move(Vec3 p) {
    std::string error;if(!movement::Teleport(p.x,p.y,p.z,error))Fail(error);
}
void __fastcall OutStuck(ManagedObject* owner,std::uint64_t raw_second,const void* method) {
    struct Flight {Flight(){in_flight.fetch_add(1,std::memory_order_acq_rel);}~Flight(){in_flight.fetch_sub(1,std::memory_order_acq_rel);}} flight;
    // CN shares this thunk with byte-backed enums. Keep the entire GPR slot on
    // passthrough; never canonicalize it to a C++ bool. The profile proves its ABI.
    try {
        const bool matching_method=out_stuck_hook.MatchesMethod(method);
        if(matching_method && api && api->IsGameThread() && suppress.load(std::memory_order_acquire) &&
           owner==suppression_owner.load(std::memory_order_acquire)) return;
    } catch (...) { /* A local callback failure must preserve the original call. */ }
    if(original_out_stuck)original_out_stuck(owner,raw_second,method);
}
void ValidateOutStuck(std::string& error) {
    if(!api->ValidateHookBody(b.out_stuck,"mapOutStuck",error,&requires_info))Fail(error);
    MethodDispatch dispatch;
    if(!api->ResolveMethodDispatch(b.out_stuck,dispatch,error))Fail(error);
    if(requires_info&&!dispatch.interpreted)Fail("Shared PlayerToOutStuck entry has no verified per-method hot dispatch route");
}
void EnsureHook() {
    if(!out_stuck_hook.Healthy())Fail(out_stuck_hook.CoverageError());
    if(out_stuck_hook.Installed())return;
    std::string error;ValidateOutStuck(error);
    if(!out_stuck_hook.Install(*api,b.out_stuck,reinterpret_cast<void*>(&OutStuck),reinterpret_cast<void**>(&original_out_stuck),error))Fail(error);
}
void RestoreChecks() {
    transfer.active=false;
    if(exploration_hold) return; // The independently owned exploration scope remains active.
    suppress.store(false,std::memory_order_release);
    if(transfer.checks_owned) {
        bool original=transfer.original_check;
        // Restore the exact component captured before transfer, even after a world
        // switch; invoking the current PositionManager could change a new owner.
        Invoke(b.component_check,transfer.component->Get(),{&original});
        transfer.checks_owned=false;
    }
    suppression_owner.store(nullptr,std::memory_order_release);
    transfer.component.reset();transfer.manager.reset();
}
void AcquireChecks() {
    if(transfer.checks_owned)return;
    EnsureHook();
    transfer.manager=Hold(Invoke(b.position_manager));
    transfer.component=CurrentComponent(transfer.manager->Get());
    api->field_get_value(transfer.component->Get(),b.check,&transfer.original_check);
    transfer.checks_owned=true;bool off=false;
    Invoke(b.manager_check,transfer.manager->Get(),{&off});
    transfer.world=CurrentWorld();
    suppression_owner.store(transfer.component->Get(),std::memory_order_release);
    suppress.store(true,std::memory_order_release);
}
bool HeightHint(float x,float z,float& output) {
    Vec3 origin{x,0,z};const auto value=Value<float>(Invoke(b.height,nullptr,{&origin}));
    if(!std::isfinite(value)||value<=-500||value>=2000)return false;
    output=value;return true;
}
bool Collision(Vec3 from,float bottom,Vec3& out) {
    if(from.y-bottom<=0.1f)return false;
    if(from.y-bottom<=14.f) {
        for(float y=from.y;y>bottom;y-=1.2f) {
            Vec3 probe{from.x,y,from.z};
            auto result=Value<Vec3>(Invoke(b.align,nullptr,{&probe,&b.collision_mask}));
            if(GroundValid(result,from,16.f)&&result.y<y-0.005f&&result.y>=bottom){out=result;return true;}
        }
    }
    int area=-1;
    int depth=std::clamp(static_cast<int>(std::ceil(from.y-bottom)),2,120);
    float step=.5f;Vec3 result=from;
    if(Value<bool>(Invoke(b.vertical,nullptr,{&from,&result,&area,&depth,&step}))&&
       GroundValid(result,from,16.f)&&result.y>=bottom&&result.y<from.y-.005f){out=result;return true;}
    return false;
}
bool Surface(Vec3 target,float search,bool hint_known,float hint,Vec3& out) {
    Vec3 origin{target.x,0,target.z},result=target;
    if(Value<bool>(Invoke(b.vertical_nav,nullptr,{&origin,&search,&result}))&&GroundValid(result,target)) {out=result;return true;}
    origin={target.x,hint_known?hint:target.y,target.z};result=origin;
    float radius=18.f,precision=1.5f;
    if(Value<bool>(Invoke(b.nearest_nav,nullptr,{&origin,&result,&radius,&precision}))&&GroundValid(result,target)) {out=result;return true;}
    // 0x10C60 resolves NavMeshManager.SamplePosition(Vector3,ref Vector3,
    // Single,Int32), not Physics.Raycast. Use its metadata invocation ABI.
    int all_areas=-1;result=origin;
    if(Value<bool>(Invoke(b.sample,nullptr,{&origin,&result,&search,&all_areas}))&&GroundValid(result,target)) {out=result;return true;}
    return false;
}
bool Sample(Vec3 target,bool known_height,float search,bool require_collision,Vec3& out) {
    if(known_height) {
        if(Collision(target,target.y-3.f,out))return true;
        if(!require_collision){out=target;return true;}
        return false;
    }
    float hint{};const bool hinted=HeightHint(target.x,target.z,hint);
    Vec3 surface=target;
    if(Surface(target,search,hinted,hint,surface)) {
        if(Collision(surface,surface.y-2.4f,out))return true;
        if(!require_collision){out=surface;return true;}
    } else if(hinted) {
        surface={target.x,hint,target.z};
        if(Collision(surface,hint-3.6f,out))return true;
        if(!require_collision){out=surface;return true;}
    } else if(Collision(target,target.y-60.f,out))return true;
    return false;
}
Vec3 Landing(Vec3 target,Vec3 sampled,bool known_height,bool immediate) {
    if(known_height) {
        target.y=(std::fabs(sampled.y-target.y)>3.f||sampled.y<target.y-.5f)?target.y+.55f:sampled.y+.35f;
        return target;
    }
    sampled.y+=immediate?.45f:.55f;return sampled;
}
Vec3 MatrixPoint(const Matrix& m,Vec2 local) {
    return {m.columns[0]*local.x+m.columns[8]*local.y+m.columns[12],
            m.columns[1]*local.x+m.columns[9]*local.y+m.columns[13],
            m.columns[2]*local.x+m.columns[10]*local.y+m.columns[14]};
}
Vec2 CursorPoint() {
    HWND window=GetForegroundWindow();DWORD pid{};GetWindowThreadProcessId(window,&pid);
    if(!window || pid!=GetCurrentProcessId())Fail("The game window must be foreground");
    POINT cursor{};RECT rect{};
    if(!GetCursorPos(&cursor)||!ScreenToClient(window,&cursor)||!GetClientRect(window,&rect))Fail("Cannot read map cursor position");
    const auto width=rect.right-rect.left,height=rect.bottom-rect.top;
    if(width<=0||height<=0||cursor.x<0||cursor.y<0||cursor.x>width||cursor.y>height)Fail("Cursor is outside the game client");
    // Unity 的 Screen 可能拿不到：退化成用窗口客户区尺寸，保证大地图光标传送仍然可用。
    int screen_width=0,screen_height=0;
    if(b.screen_width&&b.screen_height){
        try{screen_width=Value<int>(Invoke(b.screen_width));screen_height=Value<int>(Invoke(b.screen_height));}catch(const std::exception&){}
    }
    if(screen_width<=0||screen_height<=0){screen_width=width;screen_height=height;}
    return {static_cast<float>(cursor.x)*screen_width/width,static_cast<float>(height-cursor.y)*screen_height/height};
}
// RectTransformUtility 在初始化时可能还解析不到（时序问题），调用时再试一次。
bool EnsureScreenLocal() {
    if(b.screen_local)return true;
    try {
        auto* util=Class("UnityEngine","RectTransformUtility");
        b.screen_local=Method(util,"ScreenPointToLocalPointInRectangle",
            {"UnityEngine.RectTransform","UnityEngine.Vector2","UnityEngine.Camera","UnityEngine.Vector2&"},
            "System.Boolean",true);
    } catch(const std::exception&) { b.screen_local=nullptr; }
    return b.screen_local!=nullptr;
}

void MapAction() {
    if(!map_enabled)Fail("Enable map teleport first");
    auto name=Hold(api->string_new("pageBigMap")); // Game page identifier, not UI copy.
    if(!Value<bool>(Invoke(b.shown,nullptr,{name->Get()})))Fail("Open the world map first");
    auto page=Hold(Invoke(b.page,nullptr,{name->Get()}));
    if(api->object_get_class(page->Get())!=b.page_class)Fail("Map page class does not match metadata");
    auto data=Hold(Ref(page->Get(),b.map_data));auto rect=Hold(Ref(page->Get(),b.map_rect));
    int scene{};api->field_get_value(data->Get(),b.scene,&scene);
    const int current=CurrentWorld();if(scene<=0||current<=0||scene!=current)Fail("Map belongs to a different world");
    Root camera;
    try {if(auto* value=Invoke(b.camera))camera=Hold(value);}
    catch(const std::exception&) { /* Overlay maps accept a null camera, as in 0x70370. */ }
    if(!EnsureScreenLocal())Fail("地图光标传送不可用（RectTransformUtility 未绑定），请改用坐标或采集传送");
    Vec2 cursor=CursorPoint(),local{};
    if(!Value<bool>(Invoke(b.screen_local,nullptr,{rect->Get(),&cursor,camera?camera->Get():nullptr,&local})))Fail("Cannot project cursor onto map");
    Vec3 destination{};bool projected=false;
    if(b.local_to_world) {
        Vec3 input{local.x,local.y,0};
        try {destination=Value<Vec3>(Invoke(b.local_to_world,data->Get(),{&input}));projected=Finite(destination);}
        catch(const std::exception&) { /* Original 0x70370 falls back to the validated matrix. */ }
    }
    if(!projected){Matrix matrix{};api->field_get_value(data->Get(),b.matrix,&matrix);destination=MatrixPoint(matrix,local);}
    if(!Finite(destination)||std::fabs(destination.x)>50000||std::fabs(destination.z)>50000)Fail("Map destination is invalid");
    auto area=Value<int>(Invoke(b.area_id,data->Get()));float search=200;
    if(area>0) {
        try {
            bool print_error=false;auto row=Hold(Invoke(b.area_data,nullptr,{&area,&print_error}));
            const float value=Value<float>(Invoke(b.area_height,row->Get()));
            if(std::isfinite(value)&&value>1&&value<2000)search=value;
        } catch(const std::exception&) { /* Original table/height failure uses 200. */ }
    }
    if(close_map){
        bool ignore_animation=true;
        try {Invoke(b.close,nullptr,{name->Get(),nullptr,nullptr,&ignore_animation});}
        catch(const std::exception&) { /* Closing the page is best-effort in the original. */ }
    }
    const auto position=CurrentPosition();std::string error;
    if(!GroundTeleport(destination.x,position.y,destination.z,false,search,error))Fail(error);
}
}
bool Initialize(Il2cpp& bridge,std::string& error) {
    if(ready) {
        if(api!=&bridge) {error="Stop map teleport before replacing its IL2CPP runtime";return false;}
        error.clear();
        if(!api->IsGameThread()) {error="Map teleport initialization requires the Game dispatcher";return false;}
        return true;
    }
    api=&bridge;ready=false;error.clear();
    try {
        RequireGame();
        // Unity 内建值类型的布局自检：只做校验，失败不应连累贴地传送。
        const auto check_layout=[&](const char* space,const char* name,std::size_t size,
                                    std::initializer_list<std::string_view> fields) {
            try {Layout(Class(space,name),size,fields);}
            catch(const std::exception& e) {if(layout_warning.empty())layout_warning=e.what();}
        };
        check_layout("UnityEngine","Vector2",8,{"x","y"});
        check_layout("UnityEngine","Vector3",12,{"x","y","z"});
        check_layout("UnityEngine","Matrix4x4",64,{"m00","m10","m20","m30","m01","m11","m21","m31","m02","m12","m22","m32","m03","m13","m23","m33"});
        auto* ui=Class("Azur.Gameplay.UI","UIManager");
        b.shown=Method(ui,"IsPageShowed",{"System.String"},"System.Boolean",true);
        b.page=Method(ui,"GetPage",{"System.String"},"Azur.Gameplay.UI.Page",true);
        b.close=Method(ui,"Close",{"System.String","Azur.Gameplay.UI.UIOptions","System.Action","System.Boolean"},"System.Void",true);
        b.page_class=Class("Lens.Gameplay.UI","PageBigMap");
        b.map_rect=Field(b.page_class,"m_imgMap","UnityEngine.RectTransform");
        b.map_data=Field(b.page_class,"mapData","Lens.Gameplay.UI.Map.MapBuilderData");
        auto* data=Class("Lens.Gameplay.UI.Map","MapBuilderData");
        b.scene=Field(data,"sceneId","System.Int32");b.matrix=Field(data,"l2WMatrix","UnityEngine.Matrix4x4");
        b.area_id=Method(data,"get_areaId",{},"System.Int32");
        const std::string_view local_args[]{"UnityEngine.Vector3"};
        b.local_to_world=api->FindMethod(data,"LocalToWorld",local_args,"UnityEngine.Vector3",false);
        b.camera=Method(Class("Lens.Framework.Managers","CameraManager"),"get_uiCamera",{},"UnityEngine.Camera",true);
        // UnityEngine.Screen 只被「大地图光标传送」用到；某些客户端里这类
        // 引擎类型取不到，不应连累贴地传送，因此单独降级。
        try {
            auto* screen=Class("UnityEngine","Screen");
            b.screen_width=Method(screen,"get_width",{},"System.Int32",true);
            b.screen_height=Method(screen,"get_height",{},"System.Int32",true);
        } catch(const std::exception& e) {
            b.screen_width=b.screen_height=nullptr;
            if(layout_warning.empty())layout_warning=e.what();
        }
        try {b.screen_local=Method(Class("UnityEngine","RectTransformUtility"),"ScreenPointToLocalPointInRectangle",{"UnityEngine.RectTransform","UnityEngine.Vector2","UnityEngine.Camera","UnityEngine.Vector2&"},"System.Boolean",true);}
        catch(const std::exception&) {b.screen_local=nullptr; /* 仅影响大地图光标传送 */}
        auto* world=Class("Lens.Gameplay.Modules.Azur","AzurWorld");
        b.proxy=Method(world,"get_proxyCenter",{},"Azur.Gameplay.World.Proxy.ProxyManager",true);
        b.world_id=Method(Class("Azur.Gameplay.World.Proxy","ProxyManager"),"get_curWorldId",{},"System.Int32");
        b.area_data=Method(Class("Azur.Gameplay.Table","TDWorldAreaTable"),"GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDWorldArea",true);
        b.area_height=Method(Class("Azur.Gameplay.Table","TDWorldArea"),"get_height",{},"System.Single");
        b.position_manager=Method(world,"get_positionMgr",{},"Azur.Gameplay.PlayerModule.PositionManager",true);
        auto* manager=Class("Azur.Gameplay.PlayerModule","PositionManager");
        b.controller=Field(manager,"m_Controller","Azur.Gameplay.PlayerModule.PositionController");
        b.manager_check=Method(manager,"CheckPlayerPos",{"System.Boolean"},"System.Void");
        b.my_component=Method(Class("Azur.Gameplay.PlayerModule","PositionController"),"get_MyPlayer",{},"Azur.Gameplay.PlayerModule.MyPlayerPositionComponent");
        auto* component=Class("Azur.Gameplay.PlayerModule","MyPlayerPositionComponent");
        b.check=Field(component,"m_check","System.Boolean");
        b.component_check=Method(component,"CheckPlayerPos",{"System.Boolean"},"System.Void");
        b.out_stuck=Method(component,"PlayerToOutStuck",{"System.Boolean"},"System.Void");
        ValidateOutStuck(error);
        if(!api->ProfileInteger("map.collisionMask",b.collision_mask,error))Fail(error);
        auto* nav=Class("Lens.Gameplay.Modules.BigWorld","NavMeshManager");
        b.vertical_nav=Method(nav,"VerticalSamplePositionNavmesh",{"UnityEngine.Vector3","System.Single","UnityEngine.Vector3&"},"System.Boolean",true);
        b.vertical=Method(nav,"VerticalSamplePosition",{"UnityEngine.Vector3","UnityEngine.Vector3&","System.Int32","System.Int32","System.Single"},"System.Boolean",true);
        b.sample=Method(nav,"SamplePosition",{"UnityEngine.Vector3","UnityEngine.Vector3&","System.Single","System.Int32"},"System.Boolean",true);
        b.align=Method(nav,"AlignCollisionPosition",{"UnityEngine.Vector3","System.Int32"},"UnityEngine.Vector3",true);
        auto* scene=Class("Lens.Gameplay.Managers.WorldScene","WorldSceneManager");
        b.nearest_nav=Method(scene,"FindNearestNavGroundPoint",{"UnityEngine.Vector3","UnityEngine.Vector3&","System.Single","System.Single"},"System.Boolean",true);
        b.height=Method(scene,"GetPositionHeightIgnoreWaterDepth",{"UnityEngine.Vector3"},"System.Single",true);
        ready=true;init_error.clear();last_error.clear();return true;
    }catch(const std::exception& e){init_error=error=e.what();return false;}
}
bool Owns(std::string_view key){return key=="mapTeleportEnabled"||key=="mapTeleportClose"||key=="mapTeleport";}
bool Available(std::string_view key){return (Owns(key)||key=="groundTeleport")&&ready&&out_stuck_hook.Healthy();}
std::string Reason(std::string_view key){
    if(!Owns(key)&&key!="groundTeleport")return "Unknown map feature";
    if(!out_stuck_hook.Healthy()) {auto error=out_stuck_hook.CoverageError();return error.empty()?"Map teleport hot-update dispatch coverage was lost":error;}
    // 布局自检/光标传送的降级信息只在使用相应功能时报出，
    // 不挂到“贴地传送”这类仍可用的功能上，避免误导演示成不可用。
    return ready?last_error:init_error;
}
bool Pending(){return transfer.active;}
bool Set(std::string_view key,double value,std::string& error){
    error.clear();
    try{RequireGame();if(!std::isfinite(value))Fail("Map setting must be finite");}
    catch(const std::exception& e){error=e.what();return false;}
    if(key=="mapTeleportClose"){close_map=value!=0;return true;}
    if(key!="mapTeleportEnabled"){error="Unknown map setting";return false;}
    if(value==0){if(!CancelTransfer(error))return false;map_enabled=false;return true;}
    if(!Available(key)){error=Reason(key);if(error.empty())error="Map teleport metadata is not initialized";return false;}
    try{EnsureHook();}catch(const std::exception& e){error=e.what();return false;}
    map_enabled=true;return true;
}
bool Action(std::string_view key,std::string& error){
    error.clear();if(key!="mapTeleport"){error="Unknown map action";return false;}
    try{RequireGame();if(!Available(key))Fail(Reason(key));MapAction();last_error.clear();return true;}
    catch(const std::exception& e){last_error=error=e.what();return false;}
}
bool GroundTeleport(double x,double y,double z,bool has_height,double search_height,std::string& error){
    error.clear();
    try{
        RequireGame();if(!Available("groundTeleport"))Fail(Reason("groundTeleport"));
        if(transfer.active)Fail("A ground teleport is already pending");
        if(transfer.checks_owned)RestoreChecks();
        if(!std::isfinite(x)||!std::isfinite(z)||std::fabs(x)>50000||std::fabs(z)>50000)Fail("Teleport coordinates are invalid");
        if(!std::isfinite(y)||std::fabs(y)>5000)has_height=false;
        const float height=has_height?static_cast<float>(y):CurrentPosition().y;
        const float search=std::isfinite(search_height)&&search_height>1&&search_height<2000?static_cast<float>(search_height):200.f;
        Vec3 target{static_cast<float>(x),height,static_cast<float>(z)},sampled=target;
        if(Sample(target,has_height,search,true,sampled)){Move(Landing(target,sampled,has_height,true));last_error.clear();return true;}
        AcquireChecks();
        float hold{};
        if(has_height)hold=target.y+1.2f;
        else {float hint{};const bool known=HeightHint(target.x,target.z,hint);
            if(Surface(target,search,known,hint,sampled))hold=sampled.y+3.f;
            else hold=known?hint+25.f:std::clamp(target.y+40.f,80.f,180.f);
        }
        transfer.target=target;transfer.hold={target.x,hold,target.z};transfer.has_height=has_height;
        transfer.search_height=search;transfer.world=CurrentWorld();transfer.started=GetTickCount64();transfer.frame=0;
        suppression_owner.store(transfer.component->Get(),std::memory_order_release);
        transfer.active=true;suppress.store(true,std::memory_order_release);
        Move(transfer.hold);last_error.clear();return true;
    }catch(const std::exception& e){
        error=e.what();
        // An existing pending transfer is not ours to cancel when rejecting a new request.
        if(error!="A ground teleport is already pending")try{RestoreChecks();}catch(const std::exception& restore){error+="; restore: ";error+=restore.what();}
        last_error=error;return false;
    }
}
bool CancelTransfer(std::string& error){
    error.clear();
    if(!transfer.active&&!transfer.checks_owned){last_error.clear();return true;}
    try {
        RequireGame();
        RestoreChecks(); // Exploration still owns its snapshot until its own release.
        last_error.clear();return true;
    } catch(const std::exception& e){last_error=error=e.what();return false;}
}
bool SetNoRepatriation(bool enabled,std::string& error){
    error.clear();
    const bool previous_hold=exploration_hold,previous_suppression=suppress.load(std::memory_order_acquire);
    auto* previous_owner=suppression_owner.load(std::memory_order_acquire);
    if(!enabled&&!transfer.checks_owned&&!transfer.active){exploration_hold=false;return true;}
    try {
        RequireGame();
        if(enabled) {
            if(!Available("groundTeleport"))Fail(Reason("groundTeleport"));
            AcquireChecks();exploration_hold=true;
        } else {
            exploration_hold=false;
            if(!transfer.active)RestoreChecks();
        }
        return true;
    } catch(const std::exception& e) {
        error=e.what();
        if(!enabled&&previous_hold){exploration_hold=previous_hold;suppress.store(previous_suppression,std::memory_order_release);suppression_owner.store(previous_owner,std::memory_order_release);}
        if(!exploration_hold&&!transfer.active)try{RestoreChecks();}catch(const std::exception& restore){error+="; restore: ";error+=restore.what();}
        last_error=error;return false;
    }
}
void Tick(){
    if(!transfer.active&&!exploration_hold)return;
    try{
        RequireGame();
        if(!out_stuck_hook.Healthy()) {
            exploration_hold=false;RestoreChecks();last_error=Reason("groundTeleport");return;
        }
        auto manager=Hold(Invoke(b.position_manager));auto current=CurrentComponent(manager->Get());
        if(current->Get()!=transfer.component->Get()||CurrentWorld()!=transfer.world){exploration_hold=false;RestoreChecks();return;}
        if(!transfer.active)return;
        Vec3 sampled=transfer.target;
        if(GetTickCount64()-transfer.started>3500){
            Vec3 probe=transfer.target;
            if(!transfer.has_height)probe.y=transfer.hold.y; // 0x70A30 timeout probes from the streaming hold height.
            if(Sample(probe,transfer.has_height,transfer.search_height,false,sampled)){
                if(transfer.has_height)sampled=transfer.target;sampled.y+=.55f;Move(sampled);
            }
            RestoreChecks();return;
        }
        ++transfer.frame;
        if(transfer.frame%3==0&&Sample(transfer.target,transfer.has_height,transfer.search_height,true,sampled)){
            Move(Landing(transfer.target,sampled,transfer.has_height,false));RestoreChecks();return;
        }
        Move(transfer.hold);
    }catch(const std::exception& e){last_error=e.what();try{RestoreChecks();}catch(const std::exception& restore){last_error+="; restore: ";last_error+=restore.what();}}
}
bool Stop(std::string& error){
    error.clear();map_enabled=false;exploration_hold=false;suppress.store(false,std::memory_order_release);
    try{
        if(out_stuck_hook.Installed()&&!out_stuck_hook.Disable(error))Fail(error);
        if(in_flight.load(std::memory_order_acquire)!=0)Fail("Map callbacks are draining");
        if(transfer.checks_owned){RequireGame();RestoreChecks();}
        if(out_stuck_hook.Installed()&&!out_stuck_hook.Remove(error))Fail(error);
        original_out_stuck=nullptr;transfer={};b={};ready=false;close_map=true;requires_info=false;api=nullptr;
        suppression_owner.store(nullptr,std::memory_order_release);
        init_error="Map teleport is stopped";last_error.clear();return true;
    }catch(const std::exception& e){last_error=error=e.what();return false;}
}
}
