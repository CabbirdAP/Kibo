#pragma once
#include <string>

namespace kibo { class Il2cpp; }
namespace kibo::menu_input {
// Request only publishes menu ownership; safe on Render/window threads.
void Request(bool blocked) noexcept;
// All managed/native game operations and hook lifecycle run on Game.
bool Tick(const Il2cpp& api, bool blocked, std::string& error);
bool Stop(std::string& error);
void Panic() noexcept;
// End 键：请求一次完整复位（关捕捉、取消传送、还原输入、隐藏菜单）。
void RequestFullReset() noexcept;
bool ConsumeFullReset() noexcept;
bool Blocked() noexcept;
}
