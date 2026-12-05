#pragma once

#include <imgui.h>
#include <nlohmann/json.hpp>

#include <array>
#include <functional>
#include <string>

namespace kibo::menu {

struct MinimapRect {
    bool active{};
    float cx{};
    float cy{};
    float radius{};
};

struct MinimapTarget {
    bool valid{};
    int id{};
    int play_id{};
    int metric{};
    double x{};
    double y{};
    double z{};
    std::string label;
    ImU32 accent{};
};

struct CollectionControls {
    std::function<void(nlohmann::json)> command;
    std::function<void()> changed;
};

struct CollectionDetailSelection {
    int metric = 5;
    int area{};
    std::string gather_name;
    int egg_filter{}; // 0 = 全部, 1 = 闪耀, 2 = 奇特, 3 = 普通
    bool only_uncollected{};
    bool rare = false;
    bool minimap_guide = false;
    int last_teleported_id{};
    int last_teleported_world{};
};

void DrawCollection(const nlohmann::json& collection, int& overview_scene,
    CollectionDetailSelection& detail, bool connected, const CollectionControls& controls);

MinimapTarget FindNearestMinimapTarget(const nlohmann::json& collection, const CollectionDetailSelection& detail,
    const std::array<double, 3>& player_pos, bool player_valid);

void MarkMinimapTargetCompleted(nlohmann::json& collection, int metric, int id);

void DrawMinimapGuide(const MinimapTarget& target, const std::array<double, 3>& player_pos,
    bool player_valid, const MinimapRect& minimap);

}
