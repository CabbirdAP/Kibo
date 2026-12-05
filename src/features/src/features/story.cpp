#include "kibo/features/story.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/lua_bridge.hpp"
#include "kibo/native_hooks.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <sstream>
#include <utility>
#include <vector>

namespace kibo::story {
namespace {
using Obj = ManagedObject;
using Method = const void*;
constexpr auto StoryNs = "Lens.Gameplay.Story";
constexpr auto UiNs = "Azur.Gameplay.UI";
Il2cpp* api{};
LuaBridge* lua{};
std::map<std::string, Method, std::less<>> methods;
std::map<std::string, std::string, std::less<>> reasons;
struct ClassBinding { std::string namespc, name; void* klass{}; };
std::vector<ClassBinding> classes;
void* Class(std::string_view namespc, std::string_view name) {
    for (const auto& binding : classes)
        if (binding.namespc == namespc && binding.name == name) return binding.klass;
    auto* klass = api->FindClass(namespc, name);
    if (klass) classes.push_back({std::string(namespc), std::string(name), klass});
    return klass; // Negative lookups remain retryable as assemblies arrive.
}
std::string runtime_error;
bool initialized{}, unlock{}, skip_animation{}, speed_on{}, auto_play{}, auto_pick{}, transient_skip{};
float speed{1};
std::atomic<unsigned> callbacks{};
struct Callback { Callback(){++callbacks;} ~Callback(){--callbacks;} };
MethodHook manager_skip_hook, page_skip_hook, skip_changed_hook, speed_hook;
using BoolFn = bool(*)(Obj*,Method);
using ChangedFn = void(*)(Obj*,bool,Method);
using SpeedFn = float(*)(Obj*,Method);
BoolFn original_manager_skip{}, original_page_skip{};
ChangedFn original_skip_changed{};
SpeedFn original_speed{};
void Require(bool value, std::string_view message) { if(!value) throw std::runtime_error(std::string(message)); }
void Game(){Require(api&&api->IsGameThread(),"Story requires the Unity game thread");}
Method M(std::string_view key){auto it=methods.find(key);Require(it!=methods.end()&&it->second,"Story method is unavailable: "+std::string(key));return it->second;}
Method Resolve(void* klass,std::string_view name,std::initializer_list<std::string_view> args,std::string_view result,bool stat=false){return api->FindMethod(klass,name,std::span(args.begin(),args.size()),result,stat);}
void Bind(std::string key,void* klass,std::string_view name,std::initializer_list<std::string_view> args,std::string_view result,bool stat=false){auto [it,inserted]=methods.try_emplace(std::move(key),nullptr);if(!it->second)it->second=Resolve(klass,name,args,result,stat);}
Obj* Call(Method m,Obj* self=nullptr,std::initializer_list<void*> args={}){
    Require(m!=nullptr,"Story method is unavailable");std::string error;
    auto* result=api->Invoke(m,self,args.size()?const_cast<void**>(args.begin()):nullptr,error);Require(error.empty(),error);return result;
}
Obj* Call(std::string_view key,Obj* self=nullptr,std::initializer_list<void*> args={}){return Call(M(key),self,args);}
Obj* Call(const char* key,Obj* self=nullptr,std::initializer_list<void*> args={}){return Call(std::string_view(key),self,args);}
template<class T> T Value(Method m,Obj* self=nullptr,std::initializer_list<void*> args={}){
    Obj* result=Call(m,self,args);Require(result!=nullptr,"Story value was null");auto* klass=api->object_get_class(result);std::uint32_t align{};
    Require(api->class_is_valuetype(klass)&&api->class_value_size(klass,&align)==sizeof(T),"Story return value size mismatch");
    T value{};std::memcpy(&value,api->object_unbox(result),sizeof(T));return value;
}
template<class T> T Value(std::string_view key,Obj* self=nullptr,std::initializer_list<void*> args={}){return Value<T>(M(key),self,args);}
template<class T> T Value(const char* key,Obj* self=nullptr,std::initializer_list<void*> args={}){return Value<T>(std::string_view(key),self,args);}
void Bool(std::string_view key,Obj* self,bool value){Call(key,self,{&value});}
void* Field(Obj* self,std::string_view name,std::string_view type){
    Require(self!=nullptr,"Story object is unavailable");auto* field=api->FindField(api->object_get_class(self),name,type,false);
    Require(field!=nullptr,"Incompatible story field: "+std::string(name));return field;
}
template<class T> T Read(Obj* self,std::string_view name,std::string_view type){
    auto* f=Field(self,name,type);auto* klass=api->class_from_type(api->field_get_type(f));std::uint32_t align{};
    Require(api->class_is_valuetype(klass)?api->class_value_size(klass,&align)==sizeof(T):sizeof(T)==sizeof(Obj*),"Story field size mismatch");
    T value{};api->field_get_value(self,f,&value);return value;
}
Obj* Ref(Obj* self,std::string_view name){return Read<Obj*>(self,name,"@ref");}
bool Flag(Obj* self,std::string_view name){return Read<bool>(self,name,"System.Boolean");}
bool Alive(Obj* self){return self&&Value<bool>("unityAlive",nullptr,{self});}
struct Root {
    void* handle{};
    Root()=default;explicit Root(Obj* object){Reset(object);}
    Root(const Root&)=delete;Root& operator=(const Root&)=delete;
    Root(Root&& other) noexcept:handle(std::exchange(other.handle,nullptr)){}
    Root& operator=(Root&& other) noexcept{if(this!=&other){Reset();handle=std::exchange(other.handle,nullptr);}return *this;}
    ~Root(){Reset();}Obj* Get()const{return handle?api->gchandle_get_target(handle):nullptr;}
    void Reset(Obj* object=nullptr){if(handle)api->gchandle_free(handle);handle=object?api->gchandle_new(object,false):nullptr;Require(!object||handle,"Could not retain story object");}
};
struct Context {
    Root manager,controller,section,fragment,page;
    Context(){
        manager.Reset(Call("manager"));
        if(manager.Get())controller.Reset(Ref(manager.Get(),"<controller>k__BackingField"));
        if(controller.Get())section.Reset(Ref(controller.Get(),"m_Section"));
        if(section.Get()&&!Alive(section.Get()))section.Reset();
        if(section.Get())fragment.Reset(Ref(section.Get(),"m_CurrentFragment"));
        if(fragment.Get()&&!Alive(fragment.Get()))fragment.Reset();page.Reset(Call("page"));
    }
};
std::unique_ptr<Context> current;
struct Saved {Root owner;void* field{};std::vector<std::byte> bytes;};
std::vector<Saved> skip_fields;
Root speed_manager,speed_section,play_manager,play_page,last_branch;
float old_manager_speed{},old_section_speed{};
bool speed_saved{},play_saved{},old_auto_play{},bulk{};
ULONGLONG fragment_since{},animation_attempt{},branch_since{},next_auto{},dialog_since{},bulk_started{},bulk_next{},bulk_idle{},bulk_stall{},last_unstuck{};
unsigned bulk_count{};
Root last_dialog,bulk_controller,bulk_fragment;
int state_play{},state_endmask{},state_recover{},state_none{},state_real_end{},fragment_idle{},fragment_done{},kind_branch{},kind_dialog{},kind_video{},kind_show{},kind_alevel{},type_timeline{},dialog_ready{};
std::array<int,5> recovery_reasons{};
struct StallMonitor {bool active{},playing{};int state{};ULONGLONG since{};} stall;
double ObserveStall(bool playing,int state,bool black_mask,bool loading,ULONGLONG now){
    const bool blocked=playing?(state!=state_none&&state!=state_play&&state!=state_real_end):(black_mask&&!loading);
    if(!blocked){stall={};return 0;}
    if(!stall.active||stall.playing!=playing||(playing&&stall.state!=state)||now<stall.since){stall={true,playing,state,now};return 0;}
    const auto elapsed=now-stall.since;return elapsed>=(playing?6000u:5000u)?static_cast<double>(elapsed/1000):0;
}
int EnumValue(void* klass,std::string_view name){
    Require(klass&&api->class_is_enum(klass)&&api->TypeMatches(api->class_get_type(klass),"@enum32"),"Story enum is not Int32");
    auto* f=api->FindField(klass,name,"@enum32",true);Require(f!=nullptr,"Missing story enum constant: "+std::string(name));int value{};api->field_static_get_value(f,&value);return value;
}
int FieldEnum(void* klass,std::string_view field,std::string_view value){auto* f=api->FindField(klass,field,"@enum32",false);Require(f!=nullptr,"Missing story enum field");return EnumValue(api->class_from_type(api->field_get_type(f)),value);}
int FragmentKind(Obj* fragment){auto* method=api->object_get_virtual_method(fragment,M("fragmentType"));Require(method!=nullptr,"Story fragment virtual method is unavailable");return Value<int>(method,fragment);}
bool Playing(const Context& c){return c.manager.Get()&&Value<bool>("playing",c.manager.Get());}
bool PlayState(const Context& c){return Playing(c)&&Value<int>("state",c.manager.Get())==state_play;}
bool Blocked(Obj* section){return !section||Flag(section,"m_IsDestroy")||Flag(section,"m_IsPaused")||Value<bool>("blocked",section);}
bool Eligible(const Context& c){
    auto* s=c.section.Get();auto* f=c.fragment.Get();auto* p=c.page.Get();if(!PlayState(c)||!c.controller.Get()||!s||!f)return false;
    if(Read<float>(c.controller.Get(),"<sectionPlayTime>k__BackingField","System.Single")<0.35f||!Flag(s,"m_IsInitFinished")||Blocked(s))return false;
    if(p&&(Flag(p,"m_IsBranchOpen")||Flag(p,"m_IsUIPause")||Flag(p,"m_ExternalForbidSkip")))return false;
    if(Flag(f,"m_IsDestroy")||Flag(f,"config_IsSkipBreak")||Flag(f,"IsEnding")||Flag(f,"m_IsReadyToEndInterrupted"))return false;
    const auto state=Read<int>(f,"m_fragmentState","@enum32");return state!=fragment_idle&&state!=fragment_done&&FragmentKind(f)!=kind_branch;
}
bool Cinema(const Context& c){return c.section.Get()&&(Ref(c.section.Get(),"m_BPlusTimeline")||Read<int>(c.section.Get(),"StoryType","@enum32")==type_timeline);}
bool Animation(const Context& c){
    if(!c.fragment.Get())return false;const int kind=FragmentKind(c.fragment.Get());
    return Cinema(c)||kind==kind_video||kind==kind_show||kind==kind_alevel||(Ref(c.fragment.Get(),"movieObj")&&kind!=kind_dialog&&kind!=kind_branch);
}
float DesiredSpeed(const Context& c){
    if(!Eligible(c))return 1;float result=skip_animation&&!bulk&&Animation(c)?4.0f:(speed_on?speed:1.0f);
    const int kind=c.fragment.Get()?FragmentKind(c.fragment.Get()):kind_branch;if(Cinema(c)||kind==kind_show||kind==kind_alevel)result=std::min(result,4.0f);return result;
}
template<class T> void SaveWrite(Obj* self,std::string_view name,std::string_view type,T value){
    auto* f=Field(self,name,type);auto it=std::find_if(skip_fields.begin(),skip_fields.end(),[&](auto& saved){return saved.owner.Get()==self&&saved.field==f;});
    if(it==skip_fields.end()){T before=Read<T>(self,name,type);Saved saved;saved.owner.Reset(self);saved.field=f;saved.bytes.resize(sizeof(T));std::memcpy(saved.bytes.data(),&before,sizeof(T));skip_fields.push_back(std::move(saved));}
    api->field_set_value(self,f,&value);
}
void SetSectionSpeed(Obj* section,float value){bool update_audio=true;Call("sectionSpeed",section,{&value,&update_audio});}
void RestoreSkip(){
    for(auto& saved:skip_fields)if(auto* self=saved.owner.Get())api->field_set_value(self,saved.field,saved.bytes.data());
    if(current&&current->page.Get()&&!skip_fields.empty()){
        Root active(Call("page"));if(active.Get()==current->page.Get()){auto* page=current->page.Get();Bool("setSkip",page,Flag(page,"m_canSkip"));Call("skipColor",page);}
    }
    skip_fields.clear();
}
void RestoreSpeed(){
    if(!speed_saved)return;
    if(auto* manager=speed_manager.Get())api->field_set_value(manager,Field(manager,"m_StoredPlaySpeed","System.Single"),&old_manager_speed);
    if(auto* section=speed_section.Get();section&&Alive(section)&&!Flag(section,"m_IsDestroy"))SetSectionSpeed(section,old_section_speed);
    speed_saved=false;speed_manager.Reset();speed_section.Reset();
}
void RestoreAuto(){
    if(!play_saved)return;Root manager(Call("manager"));Root page(Call("page"));
    if(manager.Get()&&manager.Get()==play_manager.Get()){
        if(page.Get()&&page.Get()==play_page.Get())Bool("pageAuto",page.Get(),old_auto_play);else Bool("managerAuto",manager.Get(),old_auto_play);
    }
    play_saved=false;play_manager.Reset();play_page.Reset();
}
void RestoreAll(){RestoreSkip();RestoreSpeed();RestoreAuto();}
void Refresh(){
    auto next=std::make_unique<Context>();
    if(!current||current->manager.Get()!=next->manager.Get()||current->section.Get()!=next->section.Get()||current->fragment.Get()!=next->fragment.Get()||current->page.Get()!=next->page.Get()){
        RestoreAll();current=std::move(next);fragment_since=GetTickCount64();animation_attempt=0;last_branch.Reset();branch_since=0;last_dialog.Reset();dialog_since=0;
    }
}
void Unlock(const Context& c){
    if(!Eligible(c))return;SaveWrite(c.section.Get(),"isSkip","System.Boolean",true);SaveWrite(c.fragment.Get(),"config_IsCanSkip","System.Boolean",true);SaveWrite(c.fragment.Get(),"noSkipDuration","System.Single",0.0f);
    if(auto* p=c.page.Get()){SaveWrite(p,"m_canSkip","System.Boolean",true);Bool("setSkip",p,true);Call("skipColor",p);}
}
void ApplySpeed(const Context& c){
    float desired=DesiredSpeed(c);if(desired<=1.01f){RestoreSpeed();return;}
    if(!speed_saved){speed_manager.Reset(c.manager.Get());speed_section.Reset(c.section.Get());old_manager_speed=Read<float>(c.manager.Get(),"m_StoredPlaySpeed","System.Single");old_section_speed=Read<float>(c.section.Get(),"<playSpeed>k__BackingField","System.Single");speed_saved=true;}
    api->field_set_value(c.manager.Get(),Field(c.manager.Get(),"m_StoredPlaySpeed","System.Single"),&desired);
    if(std::fabs(Read<float>(c.section.Get(),"<playSpeed>k__BackingField","System.Single")-desired)>0.05f)SetSectionSpeed(c.section.Get(),desired);
}
bool ForceSkip(const Context& c){
    if(!Eligible(c))return false;if(c.page.Get())Call("closeSkip",c.page.Get());Unlock(c);
    struct Transient {bool before{transient_skip};Transient(){transient_skip=true;}~Transient(){transient_skip=before;}} transient;
    return Value<bool>("skip",c.manager.Get());
}
bool NextDialog(const Context& c){
    auto* p=c.page.Get();if(!PlayState(c)||!p||Flag(p,"m_IsBranchOpen")||Flag(p,"m_IsUIPause")||Flag(p,"m_ExternalForbidSkip")||Read<int>(p,"m_currState","@enum32")!=dialog_ready)return false;
    Call("nextDialog",p);return true;
}
bool Pick(const Context& c,ULONGLONG now){
    auto* s=c.section.Get();auto* p=c.page.Get();
    if(!PlayState(c)||!s||!p||!Flag(s,"m_IsInitFinished")||Blocked(s)||Flag(p,"m_ExternalForbidSkip")||!Flag(p,"m_IsBranchOpen")||!Flag(p,"m_IsBranchVisible")||Flag(p,"m_IsUIPause")){last_branch.Reset();branch_since=0;return false;}
    Root branch(Ref(p,"m_BranchModule"));if(!branch.Get())return false;Root opts(Call("branchOpts",branch.Get()));if(!opts.Get()||opts.Get()==last_branch.Get())return false;
    if(!branch_since){branch_since=now;return false;}if(now-branch_since<350)return false;
    Root list(Ref(opts.Get(),"textList"));if(!list.Get())return false;auto* klass=api->object_get_class(list.Get());const auto count=Value<int>(Resolve(klass,"get_Count",{},"System.Int32"),list.Get());
    auto item=Resolve(klass,"get_Item",{"System.Int32"},"Azur.Gameplay.Table.StoryBranchOption");Require(item!=nullptr,"Story branch option list shape mismatch");int selected=-1;
    for(int index=0;index<std::min(count,16);++index){Root option(Call(item,list.Get(),{&index}));if(!option.Get()||Flag(option.Get(),"isLocked"))continue;if(selected<0)selected=index;if(!Flag(option.Get(),"isGreyed")){selected=index;break;}}
    if(selected<0)return false;Call("pick",branch.Get(),{&selected});last_branch.Reset(opts.Get());branch_since=0;return true;
}
void Auto(const Context& c,ULONGLONG now){
    if(!c.manager.Get()||!Playing(c))return;
    if(!play_saved){old_auto_play=Value<bool>("isAuto",c.manager.Get());play_manager.Reset(c.manager.Get());play_page.Reset(c.page.Get());play_saved=true;}
    if(!Value<bool>("isAuto",c.manager.Get())){if(c.page.Get())Bool("pageAuto",c.page.Get(),true);else Bool("managerAuto",c.manager.Get(),true);}
    auto* p=c.page.Get();auto* s=c.section.Get();if(now<next_auto||!PlayState(c)||!p||!s||!Flag(s,"m_IsInitFinished")||Blocked(s))return;next_auto=now+350;
    if(Flag(p,"m_IsBranchOpen")||Flag(p,"m_IsUIPause")||Flag(p,"m_isCountdown")||Flag(p,"m_ExternalForbidSkip")||Read<int>(p,"m_SkipPageState","System.Int32")||Read<int>(p,"m_currState","@enum32")!=dialog_ready){last_dialog.Reset();dialog_since=0;return;}
    if(last_dialog.Get()!=c.fragment.Get()||!dialog_since){last_dialog.Reset(c.fragment.Get());dialog_since=now;}
    if(now-dialog_since>=1500){Call("nextDialog",p);dialog_since=now;}else Call("checkAuto",p);
}
int Tutorial(){
    if(!lua)return 0;std::string result,error;if(!lua->Ready(error))return 0;
    if(!lua->Evaluate("local s=rawget(_G,'__kibo_story'); return s and s.stepTutorial() or 'NONE'",result,error))return 0;
    return result=="CLOSED"?2:result=="CLOSING"?1:0;
}
void Bulk(const Context& c,ULONGLONG now){
    if(!bulk)return;if(now-bulk_started>=90000||bulk_count>=100){bulk=false;return;}if(now<bulk_next)return;bulk_next=now+110;
    const int tutorial=Tutorial();if(tutorial){if(tutorial==2)++bulk_count;bulk_idle=bulk_stall=0;return;}
    if(!Playing(c)){if(bulk_controller.Get()){++bulk_count;bulk_controller.Reset();bulk_fragment.Reset();}if(!bulk_idle)bulk_idle=now;if(now-bulk_idle>=2200)bulk=false;return;}
    bulk_idle=0;if(bulk_controller.Get()&&bulk_controller.Get()!=c.controller.Get()){++bulk_count;bulk_controller.Reset();bulk_fragment.Reset();}
    if(c.page.Get()&&Flag(c.page.Get(),"m_IsBranchOpen")){Pick(c,now);bulk_stall=0;return;}
    if(Eligible(c)){bulk_stall=0;if(bulk_controller.Get()!=c.controller.Get()||bulk_fragment.Get()!=c.fragment.Get()||now-animation_attempt>=2400){const bool skipped=ForceSkip(c);bulk_controller.Reset(c.controller.Get());bulk_fragment.Reset(c.fragment.Get());animation_attempt=now;if(!skipped)NextDialog(c);}}
    else if(NextDialog(c)){bulk_stall=0;bulk_next=now+450;}else{if(!bulk_stall)bulk_stall=now;if(now-bulk_stall>=10000)bulk=false;}
}

bool ManagerSkip(Obj* self,Method method){
    Callback guard;
    if(api&&api->IsGameThread()&&manager_skip_hook.MatchesMethod(method)&&(unlock||transient_skip)){
        try{Context c;if(c.manager.Get()==self&&Eligible(c))return true;}catch(...){}
    }
    return original_manager_skip(self,method);
}
bool PageSkip(Obj* self,Method method){
    Callback guard;
    if(api&&api->IsGameThread()&&page_skip_hook.MatchesMethod(method)&&(unlock||transient_skip)){
        try{Context c;if(c.page.Get()==self&&Eligible(c))return true;}catch(...){}
    }
    return original_page_skip(self,method);
}
void SkipChanged(Obj* self,bool value,Method method){
    Callback guard;
    if(api&&api->IsGameThread()&&skip_changed_hook.MatchesMethod(method)&&(unlock||transient_skip)){
        try{Context c;if(c.page.Get()==self&&Eligible(c))value=true;}catch(...){}
    }
    original_skip_changed(self,value,method);
}
float PlaySpeed(Obj* self,Method method){
    Callback guard;
    if(api&&api->IsGameThread()&&speed_hook.MatchesMethod(method)&&(speed_on||skip_animation)){
        try{Context c;if(c.manager.Get()==self){const float value=DesiredSpeed(c);if(value>1.01f)return value;}}catch(...){}
    }
    return original_speed(self,method);
}
void Hook(MethodHook& hook,std::string_view key,void* detour,void** original){
    if(hook.Installed())return;std::string error;Require(hook.Install(*api,M(key),detour,original,error),error);
}
void SkipHooks(){
    Hook(manager_skip_hook,"canSkip",reinterpret_cast<void*>(ManagerSkip),reinterpret_cast<void**>(&original_manager_skip));
    Hook(page_skip_hook,"pageCanSkip",reinterpret_cast<void*>(PageSkip),reinterpret_cast<void**>(&original_page_skip));
    Hook(skip_changed_hook,"skipChanged",reinterpret_cast<void*>(SkipChanged),reinterpret_cast<void**>(&original_skip_changed));
}
void SpeedHook(){Hook(speed_hook,"speed",reinterpret_cast<void*>(PlaySpeed),reinterpret_cast<void**>(&original_speed));}
std::string DispatchFailure(std::string_view key){
    auto reason=[](const MethodHook& hook){if(!hook.Installed()||hook.Healthy())return std::string{};auto error=hook.CoverageError();return error.empty()?std::string("Story method dispatch changed"):error;};
    if(key=="storyUnlockSkip"||key=="storySkipAnim"||key=="storySkip"||key=="storySkipAll"){
        for(const auto* hook:{&manager_skip_hook,&page_skip_hook,&skip_changed_hook})if(auto error=reason(*hook);!error.empty())return error;
    }
    if(key=="storySpeedOn"||key=="storySpeedMultiplier"||key=="storySkipAnim")return reason(speed_hook);
    return {};
}
void Unstuck(){
    bulk=false;stall={};RestoreAll();Context c;const auto now=GetTickCount64();const bool repeat=last_unstuck&&now-last_unstuck<=6000;last_unstuck=now;
    if(c.section.Get()){SetSectionSpeed(c.section.Get(),1);bool paused=false;api->field_set_value(c.section.Get(),Field(c.section.Get(),"m_IsPaused","System.Boolean"),&paused);}
    if(auto* p=c.page.Get()){
        if(Ref(p,"m_DialogWriter")&&Ref(p,"m_BlackWriter")&&Ref(p,"m_SubtitleWriter"))Bool("pause",p,false);
        else{bool paused=false;api->field_set_value(p,Field(p,"m_IsUIPause","System.Boolean"),&paused);}
        Call("closeSkip",p);Call("pageMaskOff",p);Call("pageNewMaskOff",p);Call("blackOff",p);
    }
    Call("maskOff");Call("newMaskOff");
    if(Playing(c)){
        const int state=Value<int>("state",c.manager.Get());
        if((state==state_endmask||state==state_recover)&&c.controller.Get()){
            Call("endMask",c.controller.Get());if(repeat&&Playing(c))Call("realEnd",c.controller.Get());
        }else{
            const bool stopped=!repeat&&c.section.Get()&&Value<bool>("stop",c.manager.Get());
            if(!stopped){Call("cleanQte",c.manager.Get());if(c.controller.Get()){Call("endMask",c.controller.Get());Call("dispose",c.controller.Get());if(Playing(c))Call("realEnd",c.controller.Get());}}
        }
    }
    Root mask(Call("mask"));if(mask.Get()&&Value<bool>("maskShowing",mask.Get())){
        Root reason(api->string_new("KiboUnstuck"));Call("forceMaskClose",mask.Get(),{reason.Get()});
    }
    if(!Playing(c)){Root page(Call("page"));if(page.Get())Call("closePage",page.Get(),{nullptr});}
    for(auto reason:recovery_reasons)Call("clearInput",nullptr,{&reason});
    Bool("forceDisable",nullptr,false);Call("activateInput");
    if(Value<float>("timeScale")<0.05f){float value=1;Call("setTimeScale",nullptr,{&value});}
}
void DiscoverMethods(){
    auto* manager=Class(StoryNs,"StoryManager");auto* controller=Class(StoryNs,"StoryController");
    auto* section=Class(StoryNs,"StorySection");auto* fragment=Class(StoryNs,"StoryFragment");
    auto* page=Class(UiNs,"PageStory");auto* branch=Class(UiNs,"PageStoryBranch");
    auto* mask=Class("Lens.Gameplay.UI.BlackMask","BlackMaskManager");auto* input=Class("Lens.Framework.Managers","InputManager");
    Bind("manager",Class("Lens.Gameplay.Modules.Azur","AzurWorld"),"get_StoryMgr",{},"Lens.Gameplay.Story.StoryManager",true);
    Bind("page",manager,"GetPageStory",{},"Azur.Gameplay.UI.PageStory",true);
    Bind("playing",manager,"get_IsPlaying",{},"System.Boolean");Bind("state",manager,"get_CurrentState",{},"@enum32");
    Bind("canSkip",manager,"CanSkipStory",{},"System.Boolean");Bind("skip",manager,"SkipStory",{},"System.Boolean");
    Bind("stop",manager,"Stop",{},"System.Boolean");Bind("cleanQte",manager,"ForceCleanupQTE",{},"System.Void");
    Bind("isAuto",manager,"IsAutoPlay",{},"System.Boolean");Bind("managerAuto",manager,"SetAutoPlay",{"System.Boolean"},"System.Void");
    Bind("speed",manager,"GetCurrentStoryPlaySpeed",{},"System.Single");
    Bind("maskOff",manager,"StoryScreenMaskOff",{},"System.Void",true);Bind("newMaskOff",manager,"StoryScreenNewMaskOff",{},"System.Void",true);
    Bind("endMask",controller,"ForceCloseEndMask",{},"System.Void");Bind("dispose",controller,"ForceDispose",{},"System.Void");Bind("realEnd",controller,"DoStoryRealEnd",{},"System.Void");
    Bind("sectionSpeed",section,"SetPlaySpeed",{"System.Single","System.Boolean"},"System.Void");Bind("blocked",section,"get_isBlockAutoNext",{},"System.Boolean");
    Bind("fragmentType",fragment,"get_FragmentType",{},"@enum32");
    Bind("pageCanSkip",page,"get_canSkip",{},"System.Boolean");Bind("skipChanged",page,"OnSkipChanged",{"System.Boolean"},"System.Void");
    Bind("setSkip",page,"SetSkipState",{"System.Boolean"},"System.Void");Bind("skipColor",page,"RefreshSkipButtonColor",{},"System.Void");Bind("closeSkip",page,"CheckAndCloseSkipPage",{},"System.Void");
    Bind("pageAuto",page,"SetAutoPlay",{"System.Boolean"},"System.Void");Bind("checkAuto",page,"CheckAuto",{},"System.Void");Bind("nextDialog",page,"DoPlayNextDialog",{},"System.Void");
    Bind("pause",page,"SetUIPause",{"System.Boolean"},"System.Void");Bind("blackOff",page,"HideBlackScreenImmediate",{},"System.Void");
    Bind("pageMaskOff",page,"StoryScreenMaskOff",{},"System.Void");Bind("pageNewMaskOff",page,"StoryScreenNewMaskOff",{},"System.Void");Bind("closePage",page,"PlayHideAnimAndClose",{"System.Action"},"System.Void");
    Bind("branchOpts",branch,"get_opt",{},"Azur.Gameplay.UI.PageStoryBranchParams");Bind("pick",branch,"OnInteractClick",{"System.Int32"},"System.Void");
    Bind("mask",mask,"get_Instance",{},"Lens.Gameplay.UI.BlackMask.BlackMaskManager",true);Bind("maskShowing",mask,"get_IsAnyShowing",{},"System.Boolean");Bind("forceMaskClose",mask,"ForceCloseAll",{"System.String"},"System.Void");
    Bind("loading",Class("Azur.Gameplay.Flows","GameFlow"),"get_inLoading",{},"System.Boolean",true);
    Bind("clearInput",input,"ForceCleanForbidInput",{"@enum32"},"System.Void",true);Bind("forceDisable",input,"SetForceDisable",{"System.Boolean"},"System.Void",true);Bind("activateInput",input,"ActivatePlayerInput",{},"System.Void",true);
    auto* time=Class("UnityEngine","Time");Bind("timeScale",time,"get_timeScale",{},"System.Single",true);Bind("setTimeScale",time,"set_timeScale",{"System.Single"},"System.Void",true);
    Bind("unityAlive",Class("UnityEngine","Object"),"op_Implicit",{"UnityEngine.Object"},"System.Boolean",true);
}
void CheckMethods(std::initializer_list<std::string_view> keys){for(auto key:keys)M(key);}
void Mark(std::initializer_list<std::string_view> keys,const std::string& error){for(auto key:keys)reasons[std::string(key)]=error;}
std::array<bool,5> optional_ready{};
std::array<std::string,5> optional_errors;
ULONGLONG next_optional_retry{};
void RefreshOptionalCapabilities(){
    auto validate=[&](std::size_t group,auto fn){
        if(optional_ready[group])return;
        try{fn();optional_ready[group]=true;optional_errors[group].clear();}
        catch(const std::exception& e){optional_errors[group]=e.what();}
    };
    validate(0,[&]{
        CheckMethods({"canSkip","skip","pageCanSkip","skipChanged","setSkip","skipColor","closeSkip","nextDialog"});
        for(auto key:{"canSkip","pageCanSkip","skipChanged"}){std::string why;Require(api->MethodHookEntry(M(key),why)!=nullptr,why);}
    });
    validate(1,[&]{CheckMethods({"speed","sectionSpeed"});std::string why;Require(api->MethodHookEntry(M("speed"),why)!=nullptr,why);});
    validate(2,[&]{CheckMethods({"isAuto","managerAuto","pageAuto","checkAuto","nextDialog"});});
    validate(3,[&]{
        CheckMethods({"branchOpts","pick"});auto* options=Class("Azur.Gameplay.Table","StoryBranchOption");
        Require(api->FindField(options,"isGreyed","System.Boolean",false)&&api->FindField(options,"isLocked","System.Boolean",false),"Story branch option metadata mismatch");
    });
    validate(4,[&]{
        CheckMethods({"sectionSpeed","stop","cleanQte","endMask","dispose","realEnd","pause","blackOff","maskOff","newMaskOff","pageMaskOff","pageNewMaskOff","closePage","mask","maskShowing","forceMaskClose","clearInput","forceDisable","activateInput","timeScale","setTimeScale"});
        auto* reasons_class=api->class_from_type(api->method_get_param(M("clearInput"),0));
        constexpr std::array<std::string_view,5> names{"PlayStory","PlayNoUIStory","LuaPageForbid","PlayTimeline","TaskPlayCamera"};
        auto values=recovery_reasons;for(std::size_t i=0;i<names.size();++i)values[i]=EnumValue(reasons_class,names[i]);recovery_reasons=values;
    });
    Mark({"storyUnlockSkip","storySkip"},optional_errors[0]);
    Mark({"storySkipAnim"},optional_errors[0].empty()?optional_errors[1]:optional_errors[0]);
    Mark({"storySpeedOn","storySpeedMultiplier"},optional_errors[1]);
    Mark({"storyAutoPlay"},optional_errors[2]);Mark({"storyAutoPick"},optional_errors[3]);
    Mark({"storySkipAll"},optional_errors[0].empty()?optional_errors[3]:optional_errors[0]);
    Mark({"storyUnstuck"},optional_errors[4]);Mark({"storyStopSkipAll"},"");
}
void RetryOptionalAt(ULONGLONG now){
    if(!next_optional_retry||now<next_optional_retry)return;next_optional_retry=now+1000;
    const bool pending=std::any_of(optional_ready.begin(),optional_ready.end(),[](bool ready){return !ready;})
        ||std::any_of(methods.begin(),methods.end(),[](const auto& method){return !method.second;});
    if(!pending)return;
    // Discovery only fills null entries. Successful groups and live hook entries
    // keep their existing metadata, settings, retained objects and restoration data.
    try{
        if(std::any_of(methods.begin(),methods.end(),[](const auto& method){return !method.second;}))DiscoverMethods();
        RefreshOptionalCapabilities();
    }catch(const std::exception&){}
}
}

bool Initialize(Il2cpp& value,std::string& error){
    error.clear();
    if(initialized&&api!=&value){error="Stop story before replacing its IL2CPP runtime";return false;}
    if(!value.IsGameThread()){error="Story initialization requires the Unity game thread";return false;}
    if(api!=&value)classes.clear();api=&value;
    try{
        Game();if(initialized)return true;methods.clear();reasons.clear();runtime_error.clear();
        DiscoverMethods();
        auto* manager=Class(StoryNs,"StoryManager");auto* controller=Class(StoryNs,"StoryController");
        auto* section=Class(StoryNs,"StorySection");auto* fragment=Class(StoryNs,"StoryFragment");auto* page=Class(UiNs,"PageStory");
        CheckMethods({"manager","page","playing","state","blocked","fragmentType","unityAlive"});
        auto* states=api->class_from_type(api->method_get_return_type(M("state")));
        state_play=EnumValue(states,"PlaySectionStart");state_endmask=EnumValue(states,"StoryEndMask");state_recover=EnumValue(states,"RecoverProcessStart");
        state_none=EnumValue(states,"None");state_real_end=EnumValue(states,"StoryRealEnd");
        fragment_idle=FieldEnum(fragment,"m_fragmentState","kIdle");fragment_done=FieldEnum(fragment,"m_fragmentState","kDone");
        auto* kinds=api->class_from_type(api->method_get_return_type(M("fragmentType")));
        kind_dialog=EnumValue(kinds,"kDialog");kind_branch=EnumValue(kinds,"kBranch");kind_video=EnumValue(kinds,"kVideo");kind_show=EnumValue(kinds,"kShow");kind_alevel=EnumValue(kinds,"kALevel");
        type_timeline=FieldEnum(section,"StoryType","TimelineStory");dialog_ready=FieldEnum(page,"m_currState","WAIT_FOR_CLICK");
        using RequiredField=std::pair<std::string_view,std::string_view>;
        // These views must own stable backing storage. An initializer_list held
        // inside a temporary pair does not extend its inner array's lifetime.
        static constexpr std::array<RequiredField,2> manager_fields{{
            {"<controller>k__BackingField","@ref"},{"m_StoredPlaySpeed","System.Single"}}};
        static constexpr std::array<RequiredField,2> controller_fields{{
            {"m_Section","@ref"},{"<sectionPlayTime>k__BackingField","System.Single"}}};
        static constexpr std::array<RequiredField,7> section_fields{{
            {"m_CurrentFragment","@ref"},{"isSkip","System.Boolean"},{"<playSpeed>k__BackingField","System.Single"},
            {"m_IsPaused","System.Boolean"},{"m_IsDestroy","System.Boolean"},{"m_IsInitFinished","System.Boolean"},{"m_BPlusTimeline","@ref"}}};
        static constexpr std::array<RequiredField,7> fragment_fields{{
            {"config_IsSkipBreak","System.Boolean"},{"config_IsCanSkip","System.Boolean"},{"noSkipDuration","System.Single"},
            {"IsEnding","System.Boolean"},{"m_IsReadyToEndInterrupted","System.Boolean"},{"m_IsDestroy","System.Boolean"},{"movieObj","@ref"}}};
        static constexpr std::array<RequiredField,8> page_fields{{
            {"m_IsBranchOpen","System.Boolean"},{"m_IsBranchVisible","System.Boolean"},{"m_IsUIPause","System.Boolean"},
            {"m_ExternalForbidSkip","System.Boolean"},{"m_canSkip","System.Boolean"},{"m_BranchModule","@ref"},
            {"m_isCountdown","System.Boolean"},{"m_SkipPageState","System.Int32"}}};
        const auto check_fields=[&](void* klass,std::string_view owner,std::span<const RequiredField> fields){
            for(auto [name,type]:fields)Require(api->FindField(klass,name,type,false)!=nullptr,
                "Incompatible story metadata field: "+std::string(owner)+"."+std::string(name)+" ("+std::string(type)+", instance)");
        };
        check_fields(manager,"StoryManager",manager_fields);
        check_fields(controller,"StoryController",controller_fields);
        check_fields(section,"StorySection",section_fields);
        check_fields(fragment,"StoryFragment",fragment_fields);
        check_fields(page,"PageStory",page_fields);
        optional_ready={};optional_errors={};RefreshOptionalCapabilities();next_optional_retry=GetTickCount64()+1000;
        initialized=true;return true;
    }catch(const std::exception& e){runtime_error=error=e.what();return false;}
}
bool Initialize(Il2cpp& value,LuaBridge& bridge,std::string& error){
    if(initialized&&lua&&lua!=&bridge){error="Stop story before replacing its Lua bridge";return false;}
    const bool result=Initialize(value,error);if(api==&value&&value.IsGameThread())lua=&bridge;return result;
}
StatusSnapshot ReadSnapshot(){
    StatusSnapshot result;
    if(!api){result.error="Story is not initialized";return result;}
    if(!api->IsGameThread()){result.error="Story snapshots require the Unity game thread";return result;}
    result.available=initialized;result.bulk=bulk;result.skipped=bulk_count;result.error=runtime_error;
    if(!initialized)return result;
    try{
        Context c;result.playing=Playing(c);
        if(c.manager.Get())result.state=Value<int>("state",c.manager.Get());
        if(c.fragment.Get())result.fragment_kind=FragmentKind(c.fragment.Get());
        result.skippable=Eligible(c);
        result.paused=c.section.Get()&&Flag(c.section.Get(),"m_IsPaused");
        result.branch=c.page.Get()&&Flag(c.page.Get(),"m_IsBranchOpen");
        bool black_mask{},loading{};
        const bool idle_observable=methods.contains("mask")&&methods.at("mask")&&methods.contains("maskShowing")&&methods.at("maskShowing")&&methods.contains("loading")&&methods.at("loading");
        if(!result.playing&&idle_observable){Root mask(Call("mask"));black_mask=mask.Get()&&Value<bool>("maskShowing",mask.Get());loading=Value<bool>("loading");}
        if(result.playing||idle_observable)result.stuck_seconds=ObserveStall(result.playing,result.state,black_mask,loading,GetTickCount64());
        else stall={};
        if(lua){
            std::string value,why;
            if(lua->Ready(why)&&lua->Evaluate("local s=rawget(_G,'__kibo_story'); return (s and type(s.query)=='function') and s.query() or ''",value,why)){
                std::istringstream input(value);int tutorial{},guide{},pending{},closed{},skipped{};char a{},b{},csep{},d{};
                if(input>>tutorial>>a>>guide>>b>>pending>>csep>>closed>>d>>skipped;
                   input&&a=='|'&&b=='|'&&csep=='|'&&d=='|'&&(tutorial==0||tutorial==1)&&(guide==0||guide==1)&&(pending==0||pending==1)&&closed>=0&&skipped>=0){
                    result.tutorial_known=true;result.tutorial=tutorial!=0;result.guide=guide!=0;result.guide_pending=pending!=0;
                    result.tutorial_closed=closed;result.guide_skipped=skipped;
                }
            }
        }
        result.text=result.bulk?"连续跳过运行中":result.tutorial?"检测到教学弹窗":result.guide?"检测到操作引导":result.playing?"剧情播放中":"待机中";
    }catch(const std::exception& e){result.error=e.what();}
    return result;
}
bool Set(std::string_view key,double value,std::string& error){
    error.clear();try{
        Game();Require(initialized,"Story is not initialized");Require(std::isfinite(value),"Story value must be finite");const bool enabled=value!=0;
        const bool disabling=!enabled&&(key=="storyUnlockSkip"||key=="storySkipAnim"||key=="storySpeedOn"||key=="storyAutoPlay"||key=="storyAutoPick");
        Require(disabling||Available(key),Reason(key));
        if(key=="storySpeedMultiplier")speed=static_cast<float>(std::clamp(value,1.0,9.9));
        else if(key=="storyUnlockSkip"){if(enabled)SkipHooks();unlock=enabled;}
        else if(key=="storySkipAnim"){if(enabled){SkipHooks();SpeedHook();}skip_animation=enabled;}
        else if(key=="storySpeedOn"){if(enabled)SpeedHook();speed_on=enabled;}
        else if(key=="storyAutoPlay")auto_play=enabled;
        else if(key=="storyAutoPick")auto_pick=enabled;
        else throw std::runtime_error("Unknown story setting");
        if(!unlock&&!skip_animation&&!bulk)RestoreSkip();if(!speed_on&&!skip_animation)RestoreSpeed();if(!auto_play)RestoreAuto();return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool Action(std::string_view key,std::string& error){
    error.clear();try{
        Game();Require(initialized&&Available(key),Reason(key));
        if(key=="storyStopSkipAll"){bulk=false;return true;}
        if(key=="storyUnstuck"){Unstuck();return true;}
        if(key=="storySkipAll"){SkipHooks();bulk=true;bulk_started=GetTickCount64();bulk_next=bulk_idle=bulk_stall=0;bulk_count=0;bulk_controller.Reset();bulk_fragment.Reset();return true;}
        if(key=="storySkip"){if(Tutorial()){;return true;}SkipHooks();Refresh();Require(ForceSkip(*current)||NextDialog(*current),"Current story cannot be skipped or advanced safely");return true;}
        throw std::runtime_error("Unknown story action");
    }catch(const std::exception& e){error=e.what();return false;}
}
void Tick(){
    if(!initialized||!api->IsGameThread())return;
    RetryOptionalAt(GetTickCount64());
    try{
        if(!unlock&&!skip_animation&&!speed_on&&!auto_play&&!auto_pick&&!bulk){RestoreAll();current.reset();return;}
        Refresh();const auto now=GetTickCount64();auto& c=*current;if(unlock)Unlock(c);
        if(skip_animation&&!bulk&&Eligible(c)&&Animation(c)&&!animation_attempt&&now-fragment_since>=350){ForceSkip(c);animation_attempt=now;}
        ApplySpeed(c);if(auto_play)Auto(c,now);if(auto_pick)Pick(c,now);Bulk(c,now);if(!unlock&&!skip_animation&&!bulk)RestoreSkip();
    }catch(const std::exception& e){runtime_error=e.what();}
}
bool Stop(std::string& error){
    error.clear();if(!api)return true;
    try{
        Game();unlock=skip_animation=speed_on=auto_play=auto_pick=bulk=transient_skip=false;
        if(!manager_skip_hook.Disable(error)||!page_skip_hook.Disable(error)||!skip_changed_hook.Disable(error)||!speed_hook.Disable(error))return false;
        Require(callbacks.load()==0,"Story callbacks are still draining");RestoreAll();
        if(!manager_skip_hook.Remove(error)||!page_skip_hook.Remove(error)||!skip_changed_hook.Remove(error)||!speed_hook.Remove(error))return false;
        current.reset();last_branch.Reset();last_dialog.Reset();bulk_controller.Reset();bulk_fragment.Reset();initialized=false;methods.clear();classes.clear();reasons.clear();runtime_error.clear();optional_ready={};optional_errors={};next_optional_retry=0;stall={};speed=1;lua=nullptr;api=nullptr;return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool Available(std::string_view key){auto it=reasons.find(key);return initialized&&it!=reasons.end()&&it->second.empty()&&DispatchFailure(key).empty();}
std::string Reason(std::string_view key){if(auto error=DispatchFailure(key);!error.empty())return error;auto it=reasons.find(key);return it!=reasons.end()?(it->second.empty()?runtime_error:it->second):!initialized&&!runtime_error.empty()?runtime_error:"Story is not initialized or the feature is unknown";}
}
