#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace kibo { class Il2cpp; class LuaBridge; }
namespace kibo::capture {
// 星结自动捕捉：附近目标 / 指定奇波全图。
// 游戏侧逻辑在 src/lua/catch.lua（__kibo_catch）；这里只负责状态机、贴地传送与 UI 快照。
// 全部接口都在 Unity 游戏线程调用，与其余功能后端一致。
bool Initialize(Il2cpp& api, LuaBridge& lua, std::string& error);
bool Set(std::string_view key, double value, std::string& error);
bool SetText(std::string_view key, std::string_view value, std::string& error);
bool Action(std::string_view key, std::string& error);
// Called by Application while gameplay is inactive (login screen).
void AutoEnter();
void Tick();
bool Stop(std::string& error);
bool Available(std::string_view key);
std::string Reason(std::string_view key);

// UI 读取：返回 {"ready":bool,"phase":...,"near":[...],"wanted":[...],...}
std::string SnapshotJson();
// 当前多选目标的持久化串（换行分隔），由 Application 同步进 catch.targets。
std::string TargetsText();
// 只随界面指令增加；Application 用它判断是否需要把目标写回配置。
std::uint64_t TargetsRevision() noexcept;
// UI 指令：addTarget / removeTarget / clearTargets / scan / reset
bool UiCommand(std::string_view action, std::string_view name, std::string& error);
}
