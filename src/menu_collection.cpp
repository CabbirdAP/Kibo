#include "kibo/menu_collection.hpp"
#include "kibo/menu.hpp"

#include <cmath>
#include <limits>
#include <map>
#include <vector>

namespace kibo::menu {
namespace {

using Json = nlohmann::json;

std::string AreaText(const Json& area, const char* key) {
    const auto it = area.find(key);
    return it != area.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

std::string MetricNumber(const Json& metric, const char* key) {
    const auto it = metric.find(key);
    return it != metric.end() && it->is_number_integer() && *it >= 0 ? it->dump() : "—";
}

using MetricLabel = std::pair<const char*, const char*>;
constexpr std::array<MetricLabel, 4> quick{{
    {"puzzles", "奇波解谜"}, {"challenges", "探索挑战"}, {"umi", "乌咪"}, {"star_oculi", "星律"}
}};
constexpr std::array<MetricLabel, 5> extended{{
    {"starlinks", "星结奇波"}, {"waypoints", "星脉激活"}, {"facilities", "建造增效设施"},
    {"strong_enemies", "强敌挑战"}, {"photo_spots", "拍照点"}
}};
constexpr std::array<MetricLabel, 2> resources{{
    {"gatherables", "采集物"}, {"kibo_eggs", "奇波蛋"}
}};
MetricLabel MetricMeta(int metric) {
    if (metric >= 1 && metric <= 4) return quick[metric - 1];
    if (metric >= 5 && metric <= 9) return extended[metric - 5];
    if (metric >= 10 && metric <= 11) return resources[metric - 10];
    return extended[0];
}
ImU32 ResourceTagColor(int metric, std::string_view tag) {
    if (metric == 10) {
        if (tag.find("矿石") != std::string_view::npos) return Mix(text, amber, 0.62f);
        if (tag.find("可破坏") != std::string_view::npos) return Mix(text, blue, 0.62f);
        return Mix(text, green, 0.62f);
    }
    if (tag.find("火") != std::string_view::npos) return Mix(text, IM_COL32(255, 118, 92, 255), 0.62f);
    if (tag.find("冰") != std::string_view::npos) return Mix(text, IM_COL32(130, 226, 255, 255), 0.65f);
    if (tag.find("水") != std::string_view::npos) return Mix(text, blue, 0.62f);
    if (tag.find("木") != std::string_view::npos) return Mix(text, green, 0.62f);
    if (tag.find("风") != std::string_view::npos) return Mix(text, cyan, 0.62f);
    if (tag.find("地") != std::string_view::npos) return Mix(text, amber, 0.62f);
    if (tag.find("雷") != std::string_view::npos) return Mix(text, purple, 0.65f);
    if (tag.find("光") != std::string_view::npos || tag.find("稀有") != std::string_view::npos)
        return Mix(text, IM_COL32(255, 216, 102, 255), 0.68f);
    if (tag.find("暗") != std::string_view::npos) return Mix(text, IM_COL32(196, 134, 255, 255), 0.65f);
    return Mix(text, purple, 0.45f);
}
std::string StripAreaPrefix(std::string name, const std::string& area_name) {
    if (area_name.empty() || !name.starts_with(area_name)) return name;
    std::string trimmed = name.substr(area_name.size());
    bool stripped = true;
    while (stripped) {
        stripped = false;
        for (std::string_view sep : {"·", "・", "：", "-", ":", "_", " "}) {
            if (trimmed.starts_with(sep)) {
                trimmed.erase(0, sep.size());
                stripped = true;
                break;
            }
        }
    }
    return trimmed.empty() ? name : trimmed;
}

template <std::size_t N>
void DrawMetricRow(const std::array<MetricLabel, N>& labels, const Json& metrics, float width, bool featured,
    int first, bool can_select, CollectionDetailSelection& detail, const CollectionControls& controls) {
    const float scale = Scale();
    const float gap = 8 * scale;
    const float height = (featured ? 59.0f : 51.0f) * scale;
    const int columns = std::clamp(static_cast<int>((width + gap) / (86 * scale + gap)), 1, static_cast<int>(N));
    const float column_width = (width - (columns - 1) * gap) / columns;
    const auto origin = ImGui::GetCursorScreenPos();
    auto* draw = ImGui::GetWindowDrawList();
    for (std::size_t i = 0; i < N; ++i) {
        const auto index = static_cast<int>(i);
        const auto start = Add(origin, {(index % columns) * (column_width + gap), (index / columns) * (height + gap)});
        const auto& [key, label] = labels[i];
        const auto item = metrics.find(key);
        const auto count = item == metrics.end() ? std::string("—") : MetricNumber(*item, "count");
        const auto total = item == metrics.end() ? std::string("—") : MetricNumber(*item, "total");
        const std::string value = count == "—" && total == "—" ? "—" : count + " / " + total;
        const auto font = featured ? Font::Large : Font::Heading;
        const int metric = first + index;
        bool hovered = false;
        if (can_select) {
            ImGui::SetCursorScreenPos(start);
            ImGui::PushID(metric);
            if (ImGui::InvisibleButton("##metric", {column_width, height}, ImGuiButtonFlags_EnableNav)) {
                if (detail.metric != metric) {
                    detail.metric = metric;
                    detail.area = 0;
                    controls.command({{"type", "collection"}, {"action", "selectOverviewMetric"}, {"metric", detail.metric}});
                }
            }
            hovered = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::PopID();
        }
        const bool selected = can_select && detail.metric == metric;
        const auto end = Add(start, {column_width, height});
        if (can_select) {
            const ImU32 bg = selected ? purple_wash : hovered ? hover : featured ? Mix(field, card, .45f) : field;
            const ImU32 stroke = selected ? purple : hovered ? Alpha(purple, 190) : Mix(border, IM_COL32_WHITE, .08f);
            draw->AddRectFilled(start, end, Faded(bg), 7 * scale);
            draw->AddRect(start, end, Faded(stroke), 7 * scale, 0, (selected ? 1.5f : 1.0f) * scale);
            if (selected) {
                const float bar_w = std::min(column_width * .36f, 28 * scale);
                draw->AddRectFilled(
                    Add(start, {(column_width - bar_w) * .5f, height - 3 * scale}),
                    Add(start, {(column_width + bar_w) * .5f, height}),
                    Faded(purple), 1.5f * scale);
            }
            const ImVec2 chevron = Add(start, {column_width - 11 * scale, 12 * scale});
            const ImU32 chevron_color = Faded(selected ? purple : hovered ? text : muted);
            if (selected) {
                const ImVec2 pts[3]{{chevron.x - 3 * scale, chevron.y - 1.5f * scale},
                    {chevron.x, chevron.y + 2 * scale}, {chevron.x + 3 * scale, chevron.y - 1.5f * scale}};
                draw->AddPolyline(pts, 3, chevron_color, ImDrawFlags_None, 1.4f * scale);
            } else {
                const ImVec2 pts[3]{{chevron.x - 1.5f * scale, chevron.y - 3 * scale},
                    {chevron.x + 2 * scale, chevron.y}, {chevron.x - 1.5f * scale, chevron.y + 3 * scale}};
                draw->AddPolyline(pts, 3, chevron_color, ImDrawFlags_None, 1.3f * scale);
            }
        } else if (featured) {
            draw->AddRectFilled(start, end, Faded(field), 7 * scale);
        }
        TextAt(Add(start, {(column_width - TextSize(label, Font::Small).x) * .5f, 7 * scale}), label,
            selected || hovered ? text : secondary, Font::Small);
        TextAt(Add(start, {(column_width - TextSize(value, font).x) * .5f, 24 * scale}), value,
            value == "—" ? muted : text, font);
    }
    const int rows = (static_cast<int>(N) + columns - 1) / columns;
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy({width, rows * height + (rows - 1) * gap});
}

void DrawResourceRow(const Json& metrics, float width, bool can_select,
    CollectionDetailSelection& detail, const CollectionControls& controls) {
    const float scale = Scale();
    const float gap = 8 * scale;
    const float height = 34.0f * scale;
    const float column_width = (width - gap) * 0.5f;
    const auto origin = ImGui::GetCursorScreenPos();
    auto* draw = ImGui::GetWindowDrawList();
    constexpr std::array<ImU32, 2> dots{green, purple};
    for (std::size_t i = 0; i < resources.size(); ++i) {
        const int metric = 10 + static_cast<int>(i);
        const auto start = Add(origin, {static_cast<float>(i) * (column_width + gap), 0});
        const auto end = Add(start, {column_width, height});
        const auto& [key, label] = resources[i];
        const auto item = metrics.find(key);
        const auto count = item == metrics.end() ? std::string("—") : MetricNumber(*item, "count");
        const auto total = item == metrics.end() ? std::string("—") : MetricNumber(*item, "total");
        const std::string value = count == "—" && total == "—" ? "—" : count + " / " + total;
        bool hovered = false;
        if (can_select) {
            ImGui::SetCursorScreenPos(start);
            ImGui::PushID(metric);
            if (ImGui::InvisibleButton("##res_metric", {column_width, height}, ImGuiButtonFlags_EnableNav)) {
                if (detail.metric != metric) {
                    detail.metric = metric;
                    detail.area = 0;
                    controls.command({{"type", "collection"}, {"action", "selectOverviewMetric"}, {"metric", detail.metric}});
                }
            }
            hovered = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::PopID();
        }
        const bool selected = can_select && detail.metric == metric;
        if (can_select) {
            const ImU32 bg = selected ? purple_wash : hovered ? hover : field;
            const ImU32 stroke = selected ? purple : hovered ? Alpha(purple, 190) : Mix(border, IM_COL32_WHITE, .08f);
            draw->AddRectFilled(start, end, Faded(bg), 7 * scale);
            draw->AddRect(start, end, Faded(stroke), 7 * scale, 0, (selected ? 1.5f : 1.0f) * scale);
            if (selected) {
                const float bar_w = std::min(column_width * .28f, 28 * scale);
                draw->AddRectFilled(
                    Add(start, {(column_width - bar_w) * .5f, height - 3 * scale}),
                    Add(start, {(column_width + bar_w) * .5f, height}),
                    Faded(purple), 1.5f * scale);
            }
            const ImVec2 chevron = Add(start, {column_width - 12 * scale, height * .5f});
            const ImU32 chevron_color = Faded(selected ? purple : hovered ? text : muted);
            if (selected) {
                const ImVec2 pts[3]{{chevron.x - 3 * scale, chevron.y - 1.5f * scale},
                    {chevron.x, chevron.y + 2 * scale}, {chevron.x + 3 * scale, chevron.y - 1.5f * scale}};
                draw->AddPolyline(pts, 3, chevron_color, ImDrawFlags_None, 1.4f * scale);
            } else {
                const ImVec2 pts[3]{{chevron.x - 1.5f * scale, chevron.y - 3 * scale},
                    {chevron.x + 2 * scale, chevron.y}, {chevron.x - 1.5f * scale, chevron.y + 3 * scale}};
                draw->AddPolyline(pts, 3, chevron_color, ImDrawFlags_None, 1.3f * scale);
            }
        } else {
            draw->AddRectFilled(start, end, Faded(field), 7 * scale);
        }
        const ImU32 dot_color = Mix(text, dots[i], can_select ? 0.65f : 0.25f);
        draw->AddCircleFilled(Add(start, {14 * scale, height * .5f}), 3.2f * scale, Faded(dot_color));
        const auto label_size = TextSize(label, Font::Small);
        TextAt(Add(start, {24 * scale, (height - label_size.y) * .5f}), label,
            selected || hovered ? text : secondary, Font::Small);
        const auto value_size = TextSize(value, Font::Body);
        const float value_right = can_select ? column_width - 24 * scale : column_width - 12 * scale;
        TextAt(Add(start, {value_right - value_size.x, (height - value_size.y) * .5f}), value,
            value == "—" ? muted : text, Font::Body);
    }
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy({width, height});
}

bool DrawAreaOverview(const Json& region, const Json& overview, const Json& catalog,
    int current_scene, int& selected_scene, bool connected, CollectionDetailSelection& detail,
    const CollectionControls& controls) {
    const float scale = Scale();
    Card card("tp_col_region");
    const float width = card.Width();
    const auto origin = ImGui::GetCursorScreenPos();
    const float left_width = std::min(width * .42f, std::clamp(width * .28f, 148 * scale, 224 * scale));
    const float separator_x = left_width + 12 * scale;
    const float metrics_offset = left_width + 24 * scale;
    const float metrics_width = std::max(1.0f, width - metrics_offset);
    auto* draw = ImGui::GetWindowDrawList();

    draw->AddRectFilled(origin, Add(origin, {left_width, 62 * scale}), Faded(field), 8 * scale);
    if (catalog.is_array() && catalog.size() > 1) {
        const int size = static_cast<int>(catalog.size());
        const int original_scene = selected_scene == 0 ? current_scene : selected_scene;
        const auto current = std::find_if(catalog.begin(), catalog.end(), [&](const Json& map) {
            return map.at("scene_id") == original_scene;
        });
        const int index = current == catalog.end() ? -1 : static_cast<int>(std::distance(catalog.begin(), current));
        const auto select = [&](int direction) {
            const int next = index < 0 ? (direction < 0 ? size - 1 : 0) : (index + direction + size) % size;
            selected_scene = catalog[next].at("scene_id").get<int>();
            detail.area = 0;
            controls.command({{"type", "collection"}, {"action", "selectOverviewMap"}, {"sceneId", selected_scene}});
        };
        const ImVec2 arrow_size{24 * scale, 28 * scale};
        ImGui::PushStyleColor(ImGuiCol_Button, Faded(field));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Faded(hover));
        ImGui::SetCursorScreenPos(Add(origin, {4 * scale, 17 * scale}));
        if (ImGui::ArrowButtonEx("##previous_region", ImGuiDir_Left, arrow_size)) select(-1);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("上一大区域");
        ImGui::SetCursorScreenPos(Add(origin, {left_width - 28 * scale, 17 * scale}));
        if (ImGui::ArrowButtonEx("##next_region", ImGuiDir_Right, arrow_size)) select(1);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("下一大区域");
        ImGui::PopStyleColor(2);
    }

    const int shown_scene = selected_scene == 0 ? current_scene : selected_scene;
    const Json no_metrics = Json::object();
    const bool same_map = shown_scene > 0 && overview.value("scene_id", 0) == shown_scene;
    const auto metrics = overview.find("metrics");
    const auto& values = same_map && metrics != overview.end() && metrics->is_object() ? *metrics : no_metrics;
    auto title = AreaText(region, "map_name");
    std::string subtitle;
    bool has_areas = false;
    if (catalog.is_array()) {
        const auto map = std::find_if(catalog.begin(), catalog.end(), [&](const Json& value) {
            return value.at("scene_id") == shown_scene;
        });
        if (map != catalog.end()) {
            title = AreaText(*map, "name");
            has_areas = map->at("area_count") != 0;
            if (!has_areas) subtitle = "暂无分区统计";
        }
    }
    if (title.empty()) title = "等待地图同步";
    const auto center = [&](std::string_view value, float y, ImU32 color, Font font) {
        TextAt(Add(origin, {(left_width - TextSize(value, font).x) * .5f, y * scale}), value, color, font);
    };
    center(title, subtitle.empty() ? 21 : 11, text, Font::Heading);
    if (!subtitle.empty()) center(subtitle, 36, secondary, Font::Small);

    const auto percent = overview.find("exploration_percent");
    const bool has_progress = same_map && percent != overview.end() && percent->is_number()
        && *percent >= 0 && *percent <= 100;
    const std::string progress = has_progress ? std::to_string(static_cast<int>(std::lround(percent->get<double>()))) + "%" : "—";
    TextAt(Add(origin, {10 * scale, 79 * scale}), "总探索度", secondary, Font::Small);
    TextAt(Add(origin, {left_width - TextSize(progress, Font::Large).x - 10 * scale, 74 * scale}), progress,
        has_progress ? purple : muted, Font::Large);
    const auto bar = Add(origin, {10 * scale, 105 * scale});
    const float bar_width = std::max(1.0f, left_width - 20 * scale);
    draw->AddRectFilled(bar, Add(bar, {bar_width, 5 * scale}), Faded(field), 3 * scale);
    if (has_progress && *percent > 0) {
        draw->AddRectFilled(bar, Add(bar, {bar_width * percent->get<float>() / 100, 5 * scale}), Faded(purple), 3 * scale);
    }

    ImGui::SetCursorScreenPos(Add(origin, {metrics_offset, 0}));
    const bool can_select = connected && shown_scene == current_scene && has_areas;
    DrawMetricRow(quick, values, metrics_width, true, 1, can_select, detail, controls);
    ImGui::SetCursorScreenPos({origin.x + metrics_offset, ImGui::GetCursorScreenPos().y});
    DrawMetricRow(extended, values, metrics_width, false, 5, can_select, detail, controls);
    ImGui::SetCursorScreenPos({origin.x + metrics_offset, ImGui::GetCursorScreenPos().y});
    DrawResourceRow(values, metrics_width, can_select, detail, controls);
    const float height = std::max(112 * scale, ImGui::GetCursorScreenPos().y - origin.y);
    const auto divider = Add(origin, {separator_x, 0});
    draw->AddLine(divider, Add(divider, {0, height}), Faded(border));
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy({width, height});
    return can_select;
}

void DrawExplorationDetails(const Json& collection, const Json& official, int world_id, bool connected, bool scanning,
    CollectionDetailSelection& detail, const CollectionControls& controls) {
    const auto label = MetricMeta(detail.metric);
    Card card("tp_col_exploration_details", label.second);
    const float scale = Scale();
    const Json none = Json::array();
    const auto areas = official.find("areas");
    const auto& choices = areas != official.end() && areas->is_array() ? *areas : none;
    if (detail.area != 0 && std::none_of(choices.begin(), choices.end(), [&](const Json& area) {
        return area.value("id", 0) == detail.area;
    })) detail.area = 0;

    const bool detect_mode = detail.metric == 5;
    const bool gather_mode = detail.metric == 10;
    const bool egg_mode = detail.metric == 11;
    static_cast<void>(collection);
    static_cast<void>(scanning);
    const auto data = official.find("details");
    const bool has_details = data != official.end() && data->value("metric", std::string{}) == label.first;
    const Json* raw_items = nullptr;
    if (has_details) {
        const auto found = data->find(detect_mode ? "detect_items" : "items");
        if (found != data->end() && found->is_array()) raw_items = &(*found);
    }

    // Collect unique gatherable names sorted by count descending for metric == 10.
    std::vector<std::pair<std::string, int>> gather_names;
    if (gather_mode && raw_items) {
        std::map<std::string, int> counts;
        for (const auto& item : *raw_items) {
            const auto name = AreaText(item, "name");
            if (!name.empty()) ++counts[name];
        }
        gather_names.assign(counts.begin(), counts.end());
        std::stable_sort(gather_names.begin(), gather_names.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
        if (!detail.gather_name.empty() && !counts.contains(detail.gather_name)) {
            detail.gather_name.clear();
        }
    }

    const auto origin = ImGui::GetCursorScreenPos();
    const float row_h = 28 * scale;
    const float switch_w = 40 * scale;
    const float switch_h = 22 * scale;
    const float label_gap = 8 * scale;
    const float toggle_gap = 12 * scale;
    const auto uncollected_text = TextSize("仅未收集", Font::Small);
    const float uncollected_w = uncollected_text.x + label_gap + switch_w;
    const auto rare_text = TextSize("仅稀有", Font::Small);
    const float rare_w = rare_text.x + label_gap + switch_w;
    const auto guide_text = TextSize("小地图指引", Font::Small);
    const float guide_w = guide_text.x + label_gap + switch_w;

    const float right_w = guide_w + toggle_gap + (detect_mode ? rare_w : uncollected_w);
    const float area_w = std::max(80 * scale, card.Width() - right_w - 12 * scale);

    ImGui::BeginChild("##area_filter", {area_w, 42 * scale}, ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    if (gather_mode) {
        if (ChoiceButton("全部", {TextSize("全部").x + 18 * scale, row_h}, detail.gather_name.empty())) {
            detail.gather_name.clear();
        }
        for (const auto& [name, count] : gather_names) {
            ImGui::SameLine(0, 6 * scale);
            ImGui::PushID(name.c_str());
            if (ChoiceButton(name.c_str(), {TextSize(name).x + 18 * scale, row_h}, detail.gather_name == name)) {
                detail.gather_name = name;
            }
            ImGui::PopID();
        }
    } else if (egg_mode) {
        constexpr std::array<std::pair<int, const char*>, 4> egg_tabs{{{0, "全部"}, {1, "闪耀"}, {2, "奇特"}, {3, "普通"}}};
        for (std::size_t i = 0; i < egg_tabs.size(); ++i) {
            if (i > 0) ImGui::SameLine(0, 6 * scale);
            const auto [mode, title] = egg_tabs[i];
            if (ChoiceButton(title, {TextSize(title).x + 18 * scale, row_h}, detail.egg_filter == mode)) {
                detail.egg_filter = mode;
            }
        }
    } else {
        const auto area_button = [&](int id, const std::string& name) {
            ImGui::PushID(id);
            if (ChoiceButton(name.c_str(), {TextSize(name).x + 18 * scale, row_h}, detail.area == id)) detail.area = id;
            ImGui::PopID();
        };
        area_button(0, "全部");
        for (const auto& area : choices) {
            ImGui::SameLine(0, 6 * scale);
            const int id = area.value("id", 0);
            auto name = AreaText(area, "name");
            area_button(id, name.empty() ? "区域 " + std::to_string(id) : name);
        }
    }
    ImGui::EndChild();

    const auto draw_toggle = [&](float x, const char* id, const char* text_label, ImVec2 text_size, bool& value) {
        TextAt({x, origin.y + (row_h - text_size.y) * .5f}, text_label,
            value ? text : secondary, Font::Small);
        ImGui::SetCursorScreenPos({x + text_size.x + label_gap, origin.y + (row_h - switch_h) * .5f});
        return Switch(id, value);
    };
    if (detect_mode) {
        const float rare_x = origin.x + card.Width() - rare_w;
        if (draw_toggle(rare_x, "##only_rare", "仅稀有", rare_text, detail.rare) && controls.changed) {
            controls.changed();
        }
        draw_toggle(rare_x - toggle_gap - guide_w, "##minimap_guide", "小地图指引", guide_text, detail.minimap_guide);
    } else {
        const float unc_x = origin.x + card.Width() - uncollected_w;
        draw_toggle(unc_x, "##only_uncollected", "仅未收集", uncollected_text, detail.only_uncollected);
        draw_toggle(unc_x - toggle_gap - guide_w, "##minimap_guide", "小地图指引", guide_text, detail.minimap_guide);
    }
    ImGui::SetCursorScreenPos({origin.x, origin.y + 44 * scale});

    const float content_top = ImGui::GetCursorScreenPos().y;
    const float remaining = std::max(140.0f * scale, ImGui::GetContentRegionAvail().y - 16.0f * scale);
    const auto fill_remaining = [&]() {
        const float used = ImGui::GetCursorScreenPos().y - content_top;
        if (remaining > used) ImGui::Dummy({card.Width(), remaining - used});
    };

    if (!has_details) {
        SmallText("等待探索明细同步", secondary);
        fill_remaining();
        return;
    }
    std::vector<const Json*> rows;
    if (raw_items) {
        for (const auto& item : *raw_items) {
            if (gather_mode) {
                if (!detail.gather_name.empty() && AreaText(item, "name") != detail.gather_name) continue;
            } else if (egg_mode) {
                const auto name = AreaText(item, "name");
                const bool is_shiny = name.find("闪耀") != std::string::npos;
                const bool is_special = name.find("奇特") != std::string::npos;
                if (detail.egg_filter == 1 && !is_shiny) continue;
                if (detail.egg_filter == 2 && !is_special) continue;
                if (detail.egg_filter == 3 && (is_shiny || is_special)) continue;
            } else {
                const auto area = item.find("area_id");
                if (detail.area && (area == item.end() || *area != detail.area)) continue;
            }
            if (detect_mode) {
                if (detail.rare && !item.value("rare", false)) continue;
            } else {
                const auto done = item.find("completed");
                if (detail.only_uncollected && (done == item.end() || !done->is_boolean() || *done == true)) continue;
            }
            rows.push_back(&item);
        }
    }
    if (rows.empty()) {
        SmallText(detect_mode ? (detail.rare ? "当前附近没有探测到稀有奇波" : "当前没有探测到奇波点位") :
            detail.only_uncollected ? "没有符合筛选条件的已确认未收集条目" : "当前筛选下没有条目", secondary);
        fill_remaining();
        return;
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Json* a, const Json* b) {
        auto dist = [](const Json& item) {
            const auto it = item.find("distance");
            return it != item.end() && it->is_number() ? it->get<double>() : std::numeric_limits<double>::infinity();
        };
        return dist(*a) < dist(*b);
    });
    const auto status = [&](const Json& item) -> const char* {
        if (item.value("candidate", false)) return "候选";
        const auto done = item.find("completed");
        if (done == item.end() || !done->is_boolean()) return "未知";
        if (detail.metric == 6) return done->get<bool>() ? "已解锁" : "未解锁";
        if (detail.metric == 7) return done->get<bool>() ? "已建造" : "未建造";
        if (detail.metric == 8) return done->get<bool>() ? "已首通" : "未解锁";
        if (detail.metric == 9) return done->get<bool>() ? "已探索" : "未探索";
        if (detail.metric == 5) return done->get<bool>() ? "已星结" : "未星结";
        if (detail.metric == 3) return done->get<bool>() ? "已发现" : "未发现";
        if (detail.metric == 10 || detail.metric == 11) return done->get<bool>() ? "已收集" : "未收集";
        return done->get<bool>() ? "已完成" : "未完成";
    };
    const bool show_tag = detail.metric != 1 && detail.metric != 3 && detail.metric != 4;
    const bool show_area = !egg_mode;
    const bool show_status = !detect_mode;
    const int column_count = 2 + (show_tag ? 1 : 0) + (show_area ? 1 : 0) + (show_status ? 1 : 0) + 1;
    const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
    const char* table_id = detect_mode ? "##detail_detect" : egg_mode ? "##detail_egg" : !show_tag ? "##detail_notag" : "##detail_6";
    if (ImGui::BeginTable(table_id, column_count, flags, {card.Width(), remaining})) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("##name", ImGuiTableColumnFlags_WidthStretch, 2.2f);
        if (show_tag) ImGui::TableSetupColumn(detect_mode ? "变体" : "类型", ImGuiTableColumnFlags_WidthStretch, 1.1f);
        if (show_area) ImGui::TableSetupColumn("小区域", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("距离", ImGuiTableColumnFlags_WidthFixed, 68 * scale);
        if (show_status) ImGui::TableSetupColumn("状态", ImGuiTableColumnFlags_WidthFixed, 56 * scale);
        ImGui::TableSetupColumn("##tp", ImGuiTableColumnFlags_WidthFixed, 30 * scale);
        ImGui::TableHeadersRow();
        auto* draw = ImGui::GetWindowDrawList();
        std::map<int, std::string> area_name_map;
        if (show_area) {
            for (const Json& option : choices) {
                const int cid = option.value("id", 0);
                if (cid != 0) area_name_map.emplace(cid, AreaText(option, "name"));
            }
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(rows.size()));
        while (clipper.Step()) {
        for (int row_idx = clipper.DisplayStart; row_idx < clipper.DisplayEnd; ++row_idx) {
            const auto* row = rows[static_cast<std::size_t>(row_idx)];
            std::string area_name;
            if (show_area) {
                const auto areaId = row->find("area_id");
                if (areaId != row->end() && areaId->is_number_integer()) {
                    if (const auto ait = area_name_map.find(areaId->get<int>()); ait != area_name_map.end()) {
                        area_name = ait->second;
                    }
                }
            }
            const auto raw_name = AreaText(*row, "name");
            const auto tag = AreaText(*row, "tag");
            const bool is_resource_mode = detail.metric == 10 || detail.metric == 11;
            const bool is_candidate = row->value("candidate", false);
            const auto done_it = row->find("completed");
            const bool has_done = done_it != row->end() && done_it->is_boolean();
            const bool is_done = !is_candidate && has_done && done_it->get<bool>();
            const bool is_pending = is_candidate || (!detect_mode && !has_done);
            const bool is_rare_row = detect_mode && row->value("rare", false);

            constexpr ImU32 kGold = IM_COL32(255, 215, 64, 255);
            constexpr ImU32 kStarlight = IM_COL32(255, 130, 220, 255);
            constexpr ImU32 kVariant = IM_COL32(196, 146, 255, 255);
            ImU32 special_color = text;
            bool has_special_color = false;
            if (!is_done) {
                if (is_rare_row) {
                    has_special_color = true;
                    if (tag.find("闪光") != std::string::npos) special_color = kGold;
                    else if (tag.find("星彩") != std::string::npos) special_color = kStarlight;
                    else if (tag.find("异色") != std::string::npos) special_color = kVariant;
                    else special_color = amber;
                } else if (egg_mode) {
                    if (raw_name.find("闪耀") != std::string::npos) { special_color = kGold; has_special_color = true; }
                    else if (raw_name.find("奇特") != std::string::npos) { special_color = kVariant; has_special_color = true; }
                } else if (detail.metric == 8) {
                    if (tag == "头目") { special_color = Mix(text, red, 0.55f); has_special_color = true; }
                    else if (tag == "精英") { special_color = Mix(text, amber, 0.55f); has_special_color = true; }
                }
            }
            const ImU32 row_name_color = is_done ? muted : has_special_color ? special_color : is_pending ? secondary : text;
            const ImU32 row_meta_color = is_done ? muted : is_pending ? secondary : text;

            ImGui::TableNextRow();
            int col = 0;
            ImGui::TableSetColumnIndex(col++);
            const auto name = StripAreaPrefix(raw_name, area_name) + " · " + row->at("id").dump();
            ImGui::PushStyleColor(ImGuiCol_Text, row_name_color);
            ImGui::TextUnformatted(name.c_str());
            ImGui::PopStyleColor();
            if (show_tag) {
                ImGui::TableSetColumnIndex(col++);
                if (is_resource_mode && !tag.empty()) {
                    const ImU32 base_tint = ResourceTagColor(detail.metric, tag);
                    const ImU32 tint = is_done ? Mix(base_tint, muted, 0.60f) : base_tint;
                    const auto cell_pos = ImGui::GetCursorScreenPos();
                    const float line_h = ImGui::GetTextLineHeight();
                    draw->AddCircleFilled(Add(cell_pos, {3.5f * scale, line_h * 0.5f}), 3.0f * scale, Faded(tint));
                    ImGui::SetCursorScreenPos(Add(cell_pos, {11.0f * scale, 0}));
                    ImGui::PushStyleColor(ImGuiCol_Text, tint);
                    ImGui::TextUnformatted(tag.c_str());
                    ImGui::PopStyleColor();
                } else {
                    const ImU32 tag_color = (has_special_color && (is_rare_row || detail.metric == 8)) ? special_color : row_meta_color;
                    ImGui::PushStyleColor(ImGuiCol_Text, tag_color);
                    ImGui::TextUnformatted(tag.empty() ? "—" : tag.c_str());
                    ImGui::PopStyleColor();
                }
            }
            if (show_area) {
                ImGui::TableSetColumnIndex(col++);
                ImGui::PushStyleColor(ImGuiCol_Text, row_meta_color);
                ImGui::TextUnformatted(area_name.empty() ? "—" : area_name.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::TableSetColumnIndex(col++);
            ImGui::PushStyleColor(ImGuiCol_Text, row_meta_color);
            const auto distance = row->find("distance");
            if (distance != row->end() && distance->is_number()) {
                char buf[32]{};
                const double value = distance->get<double>();
                std::snprintf(buf, sizeof(buf), value >= 1000 ? "%.2f km" : "%.0f m", value >= 1000 ? value / 1000 : value);
                ImGui::TextUnformatted(buf);
            } else {
                ImGui::TextUnformatted("—");
            }
            ImGui::PopStyleColor();
            if (show_status) {
                ImGui::TableSetColumnIndex(col++);
                const ImU32 status_color = is_done ? muted : is_pending ? Mix(text, amber, 0.55f) : Mix(text, green, 0.48f);
                ImGui::PushStyleColor(ImGuiCol_Text, status_color);
                ImGui::TextUnformatted(status(*row));
                ImGui::PopStyleColor();
            }
            ImGui::TableSetColumnIndex(col++);
            const auto tp = row->find("teleport_id");
            const bool can_tp = tp != row->end() && tp->is_number_integer() && tp->get<int>() != 0 && world_id > 0;
            if (can_tp) {
                const int tp_id = tp->get<int>();
                const bool last_tp = (tp_id == detail.last_teleported_id && world_id == detail.last_teleported_world);
                ImGui::BeginDisabled(!connected);
                ImGui::PushID(tp_id);
                const ImVec2 btn_size{24 * scale, 20 * scale};
                const auto pos = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##tp", btn_size)) {
                    detail.last_teleported_id = tp_id;
                    detail.last_teleported_world = world_id;
                    controls.command({{"type", "collection"}, {"action", "teleport"}, {"id", tp_id}, {"worldId", world_id}});
                }
                const bool hovered = ImGui::IsItemHovered();
                if (hovered) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::SetTooltip("传送");
                    draw->AddRectFilled(pos, Add(pos, btn_size), Faded(purple_wash), 5 * scale);
                }
                const ImVec2 center = Add(pos, {btn_size.x * .5f, btn_size.y * .5f});
                Icon(4, center, Faded(!connected ? muted : hovered ? purple : last_tp ? amber : secondary));
                ImGui::PopID();
                ImGui::EndDisabled();
            }
        }
        }
        ImGui::EndTable();
    }
}

} // namespace

void DrawCollection(const nlohmann::json& collection, int& overview_scene,
    CollectionDetailSelection& detail, bool connected, const CollectionControls& controls) {
    using Json = nlohmann::json;
    const float scale = Scale();
    auto integer_value = [](const Json& data, const char* key, std::int64_t fallback = 0) {
        const auto it = data.find(key);
        return it != data.end() && it->is_number_integer() ? it->get<std::int64_t>() : fallback;
    };
    const Json empty = Json::object();
    const auto official_value = collection.find("official");
    const auto& official = official_value != collection.end() ? *official_value : empty;
    const auto region = official.find("region");
    if (region != official.end() && region->is_object()) {
        if (detail.metric < 1 || detail.metric > 11) detail.metric = 5;
        const auto overview = official.find("area_overview");
        const auto catalog = official.find("overview_catalog");
        const bool can_inspect = DrawAreaOverview(*region, overview != official.end() && overview->is_object() ? *overview : empty,
            catalog != official.end() ? *catalog : empty,
            static_cast<int>(integer_value(official, "current_overview_scene", integer_value(*region, "scene_id"))),
            overview_scene, connected, detail, controls);
        if (can_inspect) {
            const int world_id = static_cast<int>(integer_value(official, "world_id",
                integer_value(collection, "world_id", integer_value(*region, "scene_id"))));
            const bool scanning = collection.value("scanning", false);
            DrawExplorationDetails(collection, official, world_id, connected, scanning, detail, controls);
            return;
        }
        Card card("tp_col_exploration_notice", "探索明细");
        const float top = ImGui::GetCursorScreenPos().y;
        const float remaining = std::max(140.0f * scale, ImGui::GetContentRegionAvail().y - 16.0f * scale);
        SmallText(connected ? "仅当前所在大区域支持查看探索明细" : "进入大世界后可查看当前区域探索明细", muted);
        const float used = ImGui::GetCursorScreenPos().y - top;
        if (remaining > used) ImGui::Dummy({card.Width(), remaining - used});
        return;
    }
    Card card("tp_col_status", "探索明细");
    const float top = ImGui::GetCursorScreenPos().y;
    const float remaining = std::max(140.0f * scale, ImGui::GetContentRegionAvail().y - 16.0f * scale);
    const std::string official_error = AreaText(official, "error");
    const std::string collection_error = AreaText(collection, "error");
    const std::string& diagnostic = !official_error.empty() ? official_error : collection_error;
    const char* message = !diagnostic.empty() ? "读取官方探索数据失败" : "等待游戏同步官方探索数据";
    SmallText(message, muted);
    if (!diagnostic.empty()) SmallText(diagnostic.c_str(), red);
    const float used = ImGui::GetCursorScreenPos().y - top;
    if (remaining > used) ImGui::Dummy({card.Width(), remaining - used});
}

MinimapTarget FindNearestMinimapTarget(const nlohmann::json& collection, const CollectionDetailSelection& detail,
    const std::array<double, 3>& player_pos, bool player_valid) {
    MinimapTarget out{};
    if (!detail.minimap_guide || !player_valid) return out;
    const auto official = collection.find("official");
    if (official == collection.end() || !official->is_object()) return out;
    const auto details_it = official->find("details");
    if (details_it == official->end() || !details_it->is_object()) return out;
    const auto [metric_key, metric_label] = MetricMeta(detail.metric);
    if (details_it->value("metric", std::string{}) != metric_key) return out;

    const bool detect_mode = detail.metric == 5;
    const bool gather_mode = detail.metric == 10;
    const bool egg_mode = detail.metric == 11;
    const auto items_it = details_it->find(detect_mode ? "detect_items" : "items");
    if (items_it == details_it->end() || !items_it->is_array()) return out;

    const Json* best = nullptr;
    double best_dist2 = std::numeric_limits<double>::infinity();

    auto int_or = [](const Json& obj, const char* key, int fallback = 0) {
        const auto it = obj.find(key);
        return it != obj.end() && it->is_number_integer() ? it->get<int>() : fallback;
    };
    auto double_or = [](const Json& obj, const char* key, double fallback = 0.0) {
        const auto it = obj.find(key);
        return it != obj.end() && it->is_number() ? it->get<double>() : fallback;
    };

    for (const auto& item : *items_it) {
        if (!item.contains("x") || !item.contains("z") || !item["x"].is_number() || !item["z"].is_number()) continue;
        if (gather_mode) {
            if (!detail.gather_name.empty() && AreaText(item, "name") != detail.gather_name) continue;
        } else if (egg_mode) {
            const auto name = AreaText(item, "name");
            const bool is_shiny = name.find("闪耀") != std::string::npos;
            const bool is_special = name.find("奇特") != std::string::npos;
            if (detail.egg_filter == 1 && !is_shiny) continue;
            if (detail.egg_filter == 2 && !is_special) continue;
            if (detail.egg_filter == 3 && (is_shiny || is_special)) continue;
        } else {
            const auto area = item.find("area_id");
            if (detail.area && (area == item.end() || !area->is_number_integer() || area->get<int>() != detail.area)) continue;
        }
        if (detect_mode) {
            if (detail.rare && !item.value("rare", false)) continue;
        } else {
            const auto done = item.find("completed");
            if (done != item.end() && done->is_boolean() && done->get<bool>()) continue;
        }
        const double dx = item["x"].get<double>() - player_pos[0];
        const double dy = double_or(item, "y", player_pos[1]) - player_pos[1];
        const double dz = item["z"].get<double>() - player_pos[2];
        const double d2 = dx * dx + dy * dy + dz * dz;
        if (d2 < best_dist2) {
            best_dist2 = d2;
            best = &item;
        }
    }
    if (!best) return out;

    const std::string raw_name = AreaText(*best, "name");
    const std::string tag = AreaText(*best, "tag");
    constexpr ImU32 kGold = IM_COL32(255, 215, 64, 255);
    constexpr ImU32 kStarlight = IM_COL32(255, 130, 220, 255);
    constexpr ImU32 kVariant = IM_COL32(196, 146, 255, 255);
    ImU32 accent = purple;
    if (detect_mode && best->value("rare", false)) {
        if (tag.find("闪光") != std::string::npos) accent = kGold;
        else if (tag.find("星彩") != std::string::npos) accent = kStarlight;
        else if (tag.find("异色") != std::string::npos) accent = kVariant;
        else accent = amber;
    } else if (egg_mode) {
        if (raw_name.find("闪耀") != std::string::npos) accent = kGold;
        else if (raw_name.find("奇特") != std::string::npos) accent = kVariant;
        else accent = cyan;
    } else if (detail.metric == 8) {
        if (tag == "头目") accent = red;
        else if (tag == "精英") accent = amber;
    } else if (gather_mode) {
        accent = ResourceTagColor(detail.metric, tag);
    }

    out.valid = true;
    out.id = int_or(*best, "teleport_id", 0);
    if (out.id == 0) out.id = int_or(*best, "id", 0);
    out.play_id = int_or(*best, "play_id", 0);
    out.metric = detail.metric;
    out.x = (*best)["x"].get<double>();
    out.y = double_or(*best, "y", player_pos[1]);
    out.z = (*best)["z"].get<double>();
    out.label = raw_name.empty() ? std::string(metric_label) : raw_name;
    out.accent = accent;
    return out;
}

void MarkMinimapTargetCompleted(nlohmann::json& collection, int metric, int id) {
    if (id == 0) return;
    auto official = collection.find("official");
    if (official == collection.end() || !official->is_object()) return;
    auto details_it = official->find("details");
    if (details_it == official->end() || !details_it->is_object()) return;
    const auto [metric_key, metric_label] = MetricMeta(metric);
    static_cast<void>(metric_label);
    if (details_it->value("metric", std::string{}) != metric_key) return;
    auto items_it = details_it->find(metric == 5 ? "detect_items" : "items");
    if (items_it == details_it->end() || !items_it->is_array()) return;
    for (auto& item : *items_it) {
        const auto tit = item.find("teleport_id");
        const auto iit = item.find("id");
        const int tid = (tit != item.end() && tit->is_number_integer()) ? tit->get<int>() : 0;
        const int iid = (iit != item.end() && iit->is_number_integer()) ? iit->get<int>() : 0;
        if (tid == id || iid == id) {
            item["completed"] = true;
            break;
        }
    }
}

void DrawMinimapGuide(const MinimapTarget& target, const std::array<double, 3>& player_pos,
    bool player_valid, const MinimapRect& minimap) {
    if (!target.valid || !minimap.active || minimap.radius <= 10.0f || !player_valid) return;
    auto* draw = ImGui::GetBackgroundDrawList();
    if (!draw) return;
    const float scale = std::max(0.8f, Scale());
    const ImVec2 center{minimap.cx, minimap.cy};
    const float radius = minimap.radius;
    const ImU32 accent = target.accent ? target.accent : purple;

    const double dx = target.x - player_pos[0];
    const double dy = target.y - player_pos[1];
    const double dz = target.z - player_pos[2];
    const double dist3d = std::sqrt(dx * dx + dy * dy + dz * dz);

    // World +X = East (right), +Z = North (up -> negative screen Y).
    constexpr float kWorldRadius = 95.0f;
    const float px_per_m = (radius - 6.0f * scale) / kWorldRadius;
    const float sx = static_cast<float>(dx) * px_per_m;
    const float sy = static_cast<float>(-dz) * px_per_m;
    const float screen_dist = std::sqrt(sx * sx + sy * sy);
    const float max_r = radius - 6.0f * scale;

    if (screen_dist <= max_r) {
        const ImVec2 pt{center.x + sx, center.y + sy};
        if (screen_dist > 10.0f * scale) {
            draw->AddLine(center, pt, Alpha(accent, 115), 1.6f * scale);
        }
        draw->AddCircleFilled(pt, 8.5f * scale, Alpha(accent, 60), 20);
        draw->AddCircle(pt, 7.5f * scale, Alpha(accent, 220), 20, 1.5f * scale);
        draw->AddCircleFilled(pt, 4.0f * scale, accent, 16);
        draw->AddCircleFilled(pt, 1.8f * scale, IM_COL32(255, 255, 255, 235), 12);
    } else if (screen_dist > 0.001f) {
        const float ux = sx / screen_dist;
        const float uy = sy / screen_dist;
        const float px = -uy;
        const float py = ux;
        const ImVec2 rim_inner{center.x + ux * (max_r - 18.0f * scale), center.y + uy * (max_r - 18.0f * scale)};
        const ImVec2 tip{center.x + ux * (radius + 3.0f * scale), center.y + uy * (radius + 3.0f * scale)};
        const ImVec2 base{center.x + ux * (radius - 10.0f * scale), center.y + uy * (radius - 10.0f * scale)};
        const ImVec2 left{base.x + px * 6.5f * scale, base.y + py * 6.5f * scale};
        const ImVec2 right{base.x - px * 6.5f * scale, base.y - py * 6.5f * scale};

        draw->AddLine(rim_inner, base, Alpha(accent, 130), 1.8f * scale);
        draw->AddTriangleFilled(tip, left, right, accent);
        draw->AddTriangle(tip, left, right, IM_COL32(255, 255, 255, 210), 1.2f * scale);
    }

    // Compact label pill directly below the minimap: "目标名 · 42m"
    char dist_buf[32]{};
    if (dist3d >= 1000.0) std::snprintf(dist_buf, sizeof(dist_buf), "%.2f km", dist3d / 1000.0);
    else std::snprintf(dist_buf, sizeof(dist_buf), "%.0f m", dist3d);
    const std::string label = target.label + " · " + dist_buf;

    ImFont* font = GetFont(Font::Small);
    const float font_size = font_sizes[static_cast<int>(Font::Small)] * scale;
    const ImVec2 text_sz = font->CalcTextSizeA(font_size, 100000.0f, 0.0f, label.data(), label.data() + label.size());
    const float pad_x = 9.0f * scale;
    const float pad_y = 4.0f * scale;
    const float dot_space = 10.0f * scale;
    const float pill_w = text_sz.x + pad_x * 2.0f + dot_space;
    const float pill_h = text_sz.y + pad_y * 2.0f;
    const ImVec2 pill_pos{std::max(8.0f, center.x - pill_w * 0.5f), center.y + radius + 8.0f * scale};
    const ImVec2 pill_end{pill_pos.x + pill_w, pill_pos.y + pill_h};

    draw->AddRectFilled(pill_pos, pill_end, Alpha(panel, 215), 7.0f * scale);
    draw->AddRect(pill_pos, pill_end, Alpha(accent, 175), 7.0f * scale, 0, 1.2f * scale);
    draw->AddCircleFilled({pill_pos.x + pad_x + 3.0f * scale, pill_pos.y + pill_h * 0.5f}, 3.2f * scale, accent, 12);
    draw->AddText(font, font_size, {pill_pos.x + pad_x + dot_space, pill_pos.y + pad_y}, text,
        label.data(), label.data() + label.size());
}

}
