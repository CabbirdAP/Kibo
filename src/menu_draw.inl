// Included inside namespace kibo after Application::Impl is defined.
// Keeps the recovered menu independent from application initialization/dispatch.
void Application::Draw() {
    try {
        auto& state = *impl_;
        if (state.gameplay_active.load(std::memory_order_acquire)) movement::Draw();
        const bool visible = !state.renderer || state.renderer->MenuVisible();
        state.ui_data_page.store(visible?state.ui_page:-1,std::memory_order_release);
        state.text_input_active.store(visible && ImGui::GetIO().WantTextInput, std::memory_order_release);
        if (!visible) { hotkeys::CancelCapture(); return; }

        float preferred;
        { std::lock_guard lock(state.mutex); preferred = std::clamp(static_cast<float>(Number(state.desired.at("app.uiScale"))), .8f, 1.5f); }
        // 低分辨率兜底：把可用空间折算进布局比例。
        // 只缩小窗口而不缩内容，会让固定行高的导航、卡片与列表挤在一起并溢出到页脚。
        const auto* viewport = ImGui::GetMainViewport();
        // 铺满游戏窗口：只剩几像素的边（4px 四周），内容按可用空间等比放大。
        constexpr float kInset = 4.0f;
        const ImVec2 cover{std::max(320.0f, viewport->WorkSize.x - kInset * 2),
                           std::max(240.0f, viewport->WorkSize.y - kInset * 2)};
        // 窗口占可用区域的比例，可在设置里调；调小后窗口与内容一起等比缩小。
        float fraction;
        { std::lock_guard lock(state.mutex); fraction = std::clamp(static_cast<float>(Number(state.desired.at("app.uiFill"))), .3f, 1.0f); }
        const ImVec2 size{std::max(320.0f, cover.x * fraction), std::max(240.0f, cover.y * fraction)};
        const float fill = std::min(size.x / 1060, size.y / 730);
        const float scale = std::clamp(preferred * fill, .55f, 3.0f);
        if (state.applied_ui_scale == 0) { menu::ApplyStyle(); state.base_style = ImGui::GetStyle(); }
        if (std::abs(state.applied_ui_scale - scale) >= .001f) {
            ImGui::GetStyle() = state.base_style;
            ImGui::GetStyle().ScaleAllSizes(scale);
            ImGui::GetIO().FontGlobalScale = scale;
            state.applied_ui_scale = scale;
        }
        if (size.x != state.ui_last_window_size.x || size.y != state.ui_last_window_size.y) {
            ImGui::SetNextWindowPos({viewport->WorkPos.x + (viewport->WorkSize.x - size.x) * .5f,
                viewport->WorkPos.y + (viewport->WorkSize.y - size.y) * .5f}, ImGuiCond_Always);
            state.ui_last_window_size = size;
        }
        ImGui::SetNextWindowSize(size, ImGuiCond_Always);
        constexpr auto flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoBringToFrontOnFocus;
        if (!ImGui::Begin("##kibo_root", nullptr, flags)) { ImGui::End(); return; }
        bool hide = false, save_configuration = false, load_configuration = false;
        SettingValues configuration;
        {
            std::lock_guard lock(state.mutex);
            const ImVec2 origin = ImGui::GetWindowPos();
            auto* draw = ImGui::GetWindowDrawList();
            const float header = 56 * scale, sidebar = 190 * scale, footer = 32 * scale;
            const float footer_y = size.y - footer;
            auto at = [&](float x, float y) { return menu::Add(origin, {x * scale, y * scale}); };
            auto changed = [&] { ++state.revision; ++state.intent_revision; };
            auto find = [&](std::string_view id) -> const Json* {
                for (const auto& feature : state.features) if (feature.at("id").get_ref<const std::string&>() == id) return &feature;
                return nullptr;
            };
            auto ready_for = [&](const Json& feature) {
                const auto id = feature.at("id").get<std::string>();
                return !state.stop_requested.load(std::memory_order_acquire) &&
                    (feature.value("backend", "") == "app" || (state.ready.load(std::memory_order_acquire) && state.states.at(id).available));
            };
            auto binding = [&](const char* id, bool mode, float width = 0.0f) {
                if (!find(id)) return;
                auto value = state.BindingFor(id, state.desired);
                const auto previous = value;
                const auto size = mode ? ImVec2{86, 26} : menu::InlineBindingSize(id);
                if (!hotkeys::DrawBinding(id, value, mode, width > 0 ? width : size.x, size.y)) return;
                const auto prefix = std::string("hotkey.") + id;
                state.desired.at(prefix + ".vk") = static_cast<double>(value.vk);
                state.desired.at(prefix + ".mod") = static_cast<double>(value.modifiers);
                state.desired.at(prefix + ".hold") = value.hold;
                ++state.revision;
                if (std::string_view(id) == "app.menu" && state.renderer) state.renderer->SetMenuBinding(value);
                if (const auto* feature = find(id); feature->at("kind") == "toggle" && (previous.hold || value.hold)) {
                    state.desired.at(id) = false;
                    ++state.intent_revision;
                }
            };
            auto explanation = [&](const char* id, ImVec2 p, ImVec2 extent) {
                const auto& feature_state = state.states.at(id);
                if (!ImGui::IsWindowHovered() || !ImGui::IsMouseHoveringRect(p, menu::Add(p, extent))) return;
                if (!feature_state.reason.empty() || (!feature_state.output.empty() && feature_state.output != "ok")) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
                    if (!feature_state.reason.empty()) ImGui::TextUnformatted(feature_state.reason.c_str());
                    if (!feature_state.output.empty() && feature_state.output != "ok") ImGui::TextUnformatted(feature_state.output.c_str());
                    ImGui::PopTextWrapPos(); ImGui::EndTooltip();
                }
            };
            auto toggle = [&](const char* id, const char* label, bool with_key = true, float width = 0.0f) {
                const auto* feature = find(id); if (!feature) return;
                ImGui::PushID(id);
                const auto p = ImGui::GetCursorScreenPos();
                if (width <= 0) width = ImGui::CalcItemWidth();
                const float height = (with_key ? 38 : 34) * scale;
                bool value = std::get<bool>(state.desired.at(id));
                ImGui::BeginDisabled(!ready_for(*feature));
                menu::TextAt(menu::Add(p, {0, (with_key ? 11.0f : 9.0f) * scale}), label, value ? menu::text : menu::Mix(menu::text, menu::secondary, .42f));
                ImGui::SetCursorScreenPos(menu::Add(p, {width - 40 * scale, (with_key ? 8.0f : 6.0f) * scale}));
                if (menu::Switch("##tog", value)) { state.desired.at(id) = value; changed(); }
                ImGui::EndDisabled();
                if (with_key) {
                    ImGui::SetCursorScreenPos(menu::Add(p, {width - 203 * scale, 6 * scale}));
                    binding(id, true);
                }
                explanation(id, p, {width, height});
                ImGui::SetCursorScreenPos(p); ImGui::Dummy({width, height});
                ImGui::SetCursorScreenPos(menu::Add(p, {0, height}));
                ImGui::PopID();
            };
            auto number = [&](const char* id, const char* label, const char* format = "%.1f", float minimum = 0.0f, float maximum = 0.0f) {
                const auto* feature = find(id); if (!feature) return;
                ImGui::PushID(id);
                ImGui::BeginDisabled(!ready_for(*feature));
                const auto p = ImGui::GetCursorScreenPos();
                ImGui::PushFont(menu::GetFont(menu::Font::Body)); ImGui::TextUnformatted(label); ImGui::PopFont();
                ImGui::Dummy({0, 2});
                if (feature->value("max", 100.0) > 1000000) {
                    double precise = Number(state.desired.at(id));
                    if (ImGui::InputDouble("##number", &precise, 0, 0, "%.0f")) {
                        precise = std::clamp(std::round(precise), feature->value("min", 0.0), feature->value("max", 100.0));
                        state.desired.at(id) = precise; changed();
                    }
                    ImGui::EndDisabled(); ImGui::PopID(); return;
                }
                float value = static_cast<float>(Number(state.desired.at(id)));
                if (maximum <= minimum) { minimum = feature->value("min", 0.0f); maximum = feature->value("max", 100.0f); }
                if (menu::Slider("##slider", value, minimum, maximum, format, feature->at("kind") == "integer")) {
                    state.desired.at(id) = static_cast<double>(value); changed();
                    if (std::string_view(id) == "movement.targetFps") state.desired.at("movement.unlimitedFps") = false;
                }
                ImGui::Dummy({0, 6});
                ImGui::EndDisabled();
                explanation(id, p, {ImGui::CalcItemWidth(), ImGui::GetCursorScreenPos().y - p.y});
                ImGui::PopID();
            };
            auto intInput = [&](const char* id, const char* label, int minimum, int maximum) {
                const auto* feature = find(id); if (!feature) return;
                ImGui::PushID(id);
                ImGui::BeginDisabled(!ready_for(*feature));
                const auto p = ImGui::GetCursorScreenPos();
                ImGui::PushFont(menu::GetFont(menu::Font::Body)); ImGui::TextUnformatted(label); ImGui::PopFont();
                ImGui::Dummy({0, 2});
                int value = static_cast<int>(std::lround(Number(state.desired.at(id))));
                ImGui::SetNextItemWidth(ImGui::CalcItemWidth());
                if (ImGui::InputInt("##int", &value)) {
                    value = std::clamp(value, minimum, maximum);
                    state.desired.at(id) = static_cast<double>(value);
                    changed();
                }
                ImGui::Dummy({0, 6});
                ImGui::EndDisabled();
                explanation(id, p, {ImGui::CalcItemWidth(), ImGui::GetCursorScreenPos().y - p.y});
                ImGui::PopID();
            };
            auto input = [&](const char* id, const char* hint) {
                const auto* feature = find(id); if (!feature) return;
                std::array<char, 1024> buffer{};
                const auto& value = std::get<std::string>(state.desired.at(id));
                std::copy_n(value.data(), std::min(value.size(), buffer.size() - 1), buffer.data());
                ImGui::PushID(id); ImGui::BeginDisabled(!ready_for(*feature));
                if (ImGui::InputTextWithHint("##text", hint, buffer.data(), buffer.size())) {
                    state.desired.at(id) = std::string(buffer.data()); changed();
                }
                ImGui::EndDisabled(); ImGui::PopID();
            };
            auto action = [&](const char* id, const char* label, bool primary = true, float width = 0.0f, bool with_key = true) {
                const auto* feature = find(id); if (!feature) return;
                const auto p = ImGui::GetCursorScreenPos();
                if (width <= 0) width = ImGui::CalcItemWidth();
                const auto key_size = menu::InlineBindingSize(id);
                ImGui::PushID(id);
                const bool enabled = ready_for(*feature) && state.GateAllows(*feature, state.desired);
                ImGui::BeginDisabled(!enabled);
                if (menu::Button(label, {width - (with_key ? (key_size.x + 6) * scale : 0), 32 * scale}, primary)) state.actions.emplace_back(id);
                ImGui::EndDisabled();
                if (with_key) { ImGui::SetCursorScreenPos(menu::Add(p, {width - key_size.x * scale, (32 - key_size.y) * scale * .5f})); binding(id, false); }
                explanation(id, p, {width, 32 * scale});
                ImGui::SetCursorScreenPos(p); ImGui::Dummy({width, 32 * scale});
                ImGui::SetCursorScreenPos(menu::Add(p, {0, 40 * scale}));
                ImGui::PopID();
            };
            auto action_button = [&](const char* id, const char* label, ImVec2 extent, bool primary = true, ImU32 accent = menu::purple) {
                const auto* feature = find(id); if (!feature) return;
                ImGui::PushID(id); ImGui::BeginDisabled(!ready_for(*feature) || !state.GateAllows(*feature, state.desired));
                if (menu::Button(label, extent, primary, accent)) state.actions.emplace_back(id);
                ImGui::EndDisabled(); ImGui::PopID();
            };
            auto hotkey_row = [&](const char* id, const char* label, bool mode = true) {
                const auto p = ImGui::GetCursorScreenPos();
                const float width = ImGui::CalcItemWidth();
                menu::TextAt(menu::Add(p, {0, 9 * scale}), label);
                ImGui::SetCursorScreenPos(menu::Add(p, {width - (mode ? 147 : 86) * scale, 4 * scale}));
                binding(id, mode);
                ImGui::SetCursorScreenPos(p); ImGui::Dummy({width, 34 * scale});
                ImGui::SetCursorScreenPos(menu::Add(p, {0, 34 * scale}));
            };
            auto rule = [&](float gap = 6.0f) {
                ImGui::Dummy({0, gap}); const auto p = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddLine(p, menu::Add(p, {ImGui::CalcItemWidth(), 0}), menu::separator);
                ImGui::Dummy({0, gap + 1});
            };
            const Json empty = Json::object();
            auto snapshot = [&](const char* key) -> const Json& {
                const auto it = state.ui_snapshot.find(key);
                return it != state.ui_snapshot.end() && it->is_object() ? *it : empty;
            };
            auto integer_value = [](const Json& data, const char* key, std::int64_t fallback = 0) {
                const auto it = data.find(key);
                return it != data.end() && it->is_number_integer() ? it->get<std::int64_t>() : fallback;
            };
            auto boolean_value = [](const Json& data, const char* key, bool fallback = false) {
                const auto it = data.find(key);
                return it != data.end() && it->is_boolean() ? it->get<bool>() : fallback;
            };
            auto collection_available = [&](const Json& item) {
                if (item.contains("available") && item["available"].is_boolean()) return item["available"].get<bool>() ? 1 : 0;
                if (boolean_value(item, "completed") || (item.contains("active") && item["active"].is_boolean() && !item["active"].get<bool>())) return 0;
                if (item.contains("completed") && item["completed"].is_boolean() && item.contains("active") && item["active"].is_boolean()) return 1;
                return -1;
            };
            auto collection_matches = [&](const Json& item, int group, const std::string& keyword, bool only_available) {
                if (group && integer_value(item, "group") != group) return false;
                if (only_available && collection_available(item) != 1) return false;
                if (keyword.empty()) return true;
                auto name = item.value("name", std::string()), needle = keyword;
                auto lower = [](std::string& value) { for (char& c : value) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A')); };
                lower(name); lower(needle);
                return name.find(needle) != std::string::npos || item.at("id").dump().find(keyword) != std::string::npos;
            };
            auto status_text = [&](const char* key) {
                const auto& data = snapshot(key);
                if (data.contains("text") && data["text"].is_string()) menu::SmallText(data["text"].get_ref<const std::string&>().c_str(), menu::cyan);
            };
            bool connected = state.renderer && state.ready.load(std::memory_order_acquire);
            const bool master = std::get<bool>(state.desired.at("app.master"));
            const bool focus = std::get<bool>(state.desired.at("app.storyFocus"));
            const bool extensions = std::get<bool>(state.desired.at("ui.extensions"));

            draw->AddRectFilled(origin, menu::Add(origin, {size.x, header}), menu::panel);
            draw->AddRectFilled(menu::Add(origin, {0, header}), menu::Add(origin, {sidebar, footer_y}), menu::panel);
            draw->AddRectFilled(menu::Add(origin, {0, footer_y}), menu::Add(origin, size), menu::panel);
            draw->AddLine(menu::Add(origin, {0, header}), menu::Add(origin, {size.x, header}), menu::separator);
            draw->AddRectFilledMultiColor(menu::Add(origin, {0, header - 1}), menu::Add(origin, {size.x, header}),
                menu::Alpha(menu::purple, 0), menu::Alpha(menu::purple, 110), menu::Alpha(menu::purple, 110), menu::Alpha(menu::purple, 0));
            draw->AddLine(menu::Add(origin, {sidebar - 1, header}), menu::Add(origin, {sidebar - 1, footer_y}), menu::separator);
            draw->AddLine(menu::Add(origin, {0, footer_y}), menu::Add(origin, {size.x, footer_y}), menu::separator);
            if (menu::product_icon) draw->AddImage(menu::product_icon, at(16, 10), at(52, 46));
            else menu::TextAt(at(25, 19), "K", menu::text, menu::Font::Heading);
            menu::TextAt(at(60, 12), product::name, menu::text, menu::Font::Heading);
            menu::TextAt(at(61, 33), "AZUR PROMILIA", menu::muted, menu::Font::Small);
            {
                // 导航区：先压缩行高尽量放下全部页面，仍放不下才出现滚动条。
                // 下限是 Navigation 的固定 40px 按钮高度；上界是原始 49px 行距。
                const int nav_count = static_cast<int>(sizeof(menu::pages) / sizeof(menu::pages[0]));
                const float nav_space = std::max(1.0f, footer_y - 146 * scale - 72 * scale);
                const float nav_row = std::max(40 * scale, std::min(49 * scale, nav_space / std::max(1, nav_count)));
                const float nav_height = std::max(nav_row * 2, nav_space);
                ImGui::SetCursorScreenPos(at(10, 72));
                ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6 * scale);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{0, 0});
                ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, menu::Alpha(menu::muted, 140));
                ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, menu::Alpha(menu::muted, 210));
                ImGui::BeginChild("##nav_scroll", {sidebar - 18 * scale, nav_height}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
                for (int i = 0; i < nav_count; ++i) {
                    ImGui::SetCursorPosY(i * nav_row);
                    if (menu::Navigation(i, state.ui_page, ImGui::GetCursorScreenPos(), 162 * scale)) {
                        state.ui_page = i; hotkeys::CancelCapture();
                    }
                }
                ImGui::EndChild();
                ImGui::PopStyleColor(3);
                ImGui::PopStyleVar(2);
            }
            state.ui_data_page.store(state.ui_page,std::memory_order_release);
            auto sidebar_switch = [&](const char* id, const char* label, const char* subtitle, float y, ImU32 accent, bool disabled) {
                const auto p = menu::Add(origin, {12 * scale, y});
                bool value = std::get<bool>(state.desired.at(id));
                const bool active = value && !disabled;
                draw->AddRectFilled(p, menu::Add(p, {166 * scale, 44 * scale}), active ? menu::Alpha(accent, 28) : menu::field, 8 * scale);
                draw->AddRect(p, menu::Add(p, {166 * scale, 44 * scale}), active ? menu::Alpha(accent, 135) : menu::separator, 8 * scale, 0, scale);
                ImGui::SetCursorScreenPos(p);
                ImGui::BeginDisabled(disabled);
                if (ImGui::InvisibleButton(id, {166 * scale, 44 * scale})) { state.desired.at(id) = !value; changed(); }
                ImGui::EndDisabled();
                draw->AddCircleFilled(menu::Add(p, {11 * scale, 15 * scale}), 2.5f * scale, active ? accent : disabled ? menu::muted : menu::secondary);
                menu::TextAt(menu::Add(p, {19 * scale, 7 * scale}), label, disabled ? menu::muted : menu::text);
                menu::TextAt(menu::Add(p, {19 * scale, 25 * scale}), subtitle, active ? accent : menu::muted, menu::Font::Small);
                const auto switch_p = menu::Add(p, {124 * scale, 13.5f * scale});
                draw->AddRectFilled(switch_p, menu::Add(switch_p, {32 * scale, 17 * scale}), active ? accent : menu::Alpha(menu::muted, 75), 8.5f * scale);
                draw->AddCircleFilled(menu::Add(switch_p, {(active ? 23.5f : 8.5f) * scale, 8.5f * scale}), 6.5f * scale, IM_COL32(248, 250, 255, 255));
            };
            sidebar_switch("app.storyFocus", "剧情专注", !master ? "总开关已关" : focus ? "防卡死 · 已开启" : "防卡死 · 已关闭",
                footer_y - 146 * scale, menu::amber, !master);
            sidebar_switch("app.master", "全局总开关", master ? "已开启 · 正常运行" : "已关闭 · 官方原版", footer_y - 94 * scale, menu::green, false);
            draw->AddLine(menu::Add(origin, {16 * scale, footer_y - 40 * scale}),
                menu::Add(origin, {174 * scale, footer_y - 40 * scale}), menu::separator);
            menu::TextAt(menu::Add(origin, {18 * scale, footer_y - 28 * scale}), product::version, menu::muted, menu::Font::Small);

            const float close_x = size.x - 16 * scale;
            for (int i = 0; i < 2; ++i) {
                const ImVec2 p = menu::Add(origin, {close_x - i * 32 * scale - 26 * scale, 17 * scale});
                ImGui::SetCursorScreenPos(p);
                if (ImGui::InvisibleButton(i ? "##min" : "##close", {24 * scale, 24 * scale})) hide = true;
                if (ImGui::IsItemHovered()) draw->AddRectFilled(p, menu::Add(p, {24 * scale, 24 * scale}), menu::hover, 5 * scale);
                if (i) draw->AddLine(menu::Add(p, {7 * scale, 14 * scale}), menu::Add(p, {17 * scale, 14 * scale}), menu::secondary, 1.4f * scale);
                else {
                    draw->AddLine(menu::Add(p, {7 * scale, 6 * scale}), menu::Add(p, {17 * scale, 16 * scale}), menu::secondary, 1.4f * scale);
                    draw->AddLine(menu::Add(p, {7 * scale, 16 * scale}), menu::Add(p, {17 * scale, 6 * scale}), menu::secondary, 1.4f * scale);
                }
            }
            const char* connection_text = connected ? "已连接" : "等待连接";
            float pill_right = close_x - 72 * scale;
            auto badge = [&](const char* label, ImU32 color) {
                const float width = menu::TextSize(label, menu::Font::Small).x + 18 * scale;
                const auto p = menu::Add(origin, {pill_right - width, 18 * scale});
                draw->AddRectFilled(p, menu::Add(p, {width, 20 * scale}), menu::Alpha(color, 28), 10 * scale);
                draw->AddRect(p, menu::Add(p, {width, 20 * scale}), menu::Alpha(color, 100), 10 * scale, 0, scale);
                draw->AddCircleFilled(menu::Add(p, {9 * scale, 10 * scale}), 2.5f * scale, color);
                menu::TextAt(menu::Add(p, {16 * scale, 3 * scale}), label, color, menu::Font::Small);
                pill_right -= width + 8 * scale;
            };
            badge(connection_text, connected ? menu::green : menu::amber);
            if (!master) badge("纯净原版", menu::red); else if (focus) badge("剧情专注", menu::amber);
            draw->AddCircleFilled(menu::Add(origin, {18 * scale, footer_y + 16 * scale}), 3 * scale, connected ? menu::green : menu::amber);
            const char* game_status = connected ? "已注入游戏" : state.renderer ? "正在连接游戏" : "等待游戏连接";
            menu::TextAt(menu::Add(origin, {28 * scale, footer_y + 9 * scale}), game_status, menu::secondary, menu::Font::Small);
            char position[96]{};
            if (state.ui_position_valid) std::snprintf(position, sizeof(position), "%.1f , %.1f , %.1f",
                state.ui_position[0], state.ui_position[1], state.ui_position[2]);
            else std::snprintf(position, sizeof(position), "— , — , —");
            menu::TextAt(menu::Add(origin, {168 * scale, footer_y + 9 * scale}), position, menu::muted, menu::Font::Small);
            const auto& command_status = snapshot("commands");
            const std::string command_error = command_status.value("error", "");
            const std::string command_result = command_status.value("result", "");
            const char* footer_status = state.stop_requested.load() ? "已停止" : !command_error.empty() ? command_error.c_str() :
                !state.last_error.empty() ? "运行提示" : !command_result.empty() ? command_result.c_str() :
                !state.ui_configuration_status.empty() ? state.ui_configuration_status.c_str() : "";
            menu::TextAt(menu::Add(origin, {340 * scale, footer_y + 9 * scale}), footer_status,
                state.last_error.empty() ? menu::muted : menu::amber, menu::Font::Small);
            if (!state.last_error.empty() && ImGui::IsMouseHoveringRect(menu::Add(origin, {340 * scale, footer_y}), menu::Add(origin, size)))
                ImGui::SetTooltip("%s", state.last_error.c_str());

            ImGui::SetCursorScreenPos(menu::Add(origin, {sidebar + 22 * scale, header + 18 * scale}));
            const ImVec2 content_size{std::max(1.0f, size.x - sidebar - 44 * scale), std::max(1.0f, footer_y - header - 36 * scale)};
            ImGui::BeginChild("##content", content_size, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
            if (!master || focus) {
                const auto p = ImGui::GetCursorScreenPos(); const float width = ImGui::GetContentRegionAvail().x;
                const char* message = !master ? "全局总开关已关闭 · 当前全部辅助与本地换装拦截均已暂停（完全官方原版状态），打开左下角总开关即可恢复。" :
                    "剧情专注模式（防卡死）运行中 · 已自动暂停自动拾取/剧情跳过/加速/战斗/自动化/传送，仅保留移速/自由移动/换装与视觉项。";
                const ImU32 color = !master ? menu::red : menu::amber;
                const auto measured = menu::GetFont(menu::Font::Small)->CalcTextSizeA(13 * scale, width - 24 * scale, width - 24 * scale, message);
                const ImVec2 extent{width, measured.y + 16 * scale}; auto* banner_draw = ImGui::GetWindowDrawList();
                banner_draw->AddRectFilled(p, menu::Add(p, extent), menu::Alpha(color, 28), 7 * scale);
                banner_draw->AddRect(p, menu::Add(p, extent), menu::Alpha(color, 130), 7 * scale, 0, scale);
                banner_draw->AddText(menu::GetFont(menu::Font::Small), 13 * scale, menu::Add(p, {12 * scale, 8 * scale}), color, message, nullptr, width - 24 * scale);
                ImGui::Dummy(extent); ImGui::SetCursorScreenPos(menu::Add(p, {0, extent.y + 10 * scale}));
            }
            // Content controls follow the original page/card order, rather than catalog grouping.
            switch (state.ui_page) {
            case 0: {
                { menu::Card card("cb_main", "战斗");
                    toggle("battle.god", "无敌"); toggle("battle.stealth", "原生隐身");
                    toggle("battle.multiHit", "多段攻击"); number("battle.multiHitCount", "攻击段数", "%.0f 段", 2, 1024);
                    toggle("battle.forceBreak", "强制破防"); toggle("battle.alwaysCrit", "必定暴击"); rule(6);
                    const auto p = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 8 * scale) * .5f;
                    action("battle.forceOutBattle", "强制脱战", true, width);
                    ImGui::SetCursorScreenPos(menu::Add(p, {width + 8 * scale, 0})); action("battle.duelWin", "奇波对决秒胜", true, width);
                    ImGui::SetCursorScreenPos(menu::Add(p, {0, 40 * scale})); }
                { menu::Card card("cb_res", "资源");
                    toggle("battle.noSkillCd", "技能无冷却"); toggle("battle.catchNoCd", "星结卡零冷却"); toggle("battle.infiniteSp", "无限能量"); }
                { menu::Card card("cb_aura", "杀戮光环");
                    menu::Notice("【高危】通过内置伤害管线秒杀范围内敌对目标，存在服务端检测风险，请酌情开启。");
                    toggle("aura.enabled", "杀戮光环"); number("aura.radius", "作用范围", "%.0f m", 5, 150);
                    number("aura.maxTargets", "单次最大目标", "%.0f 个"); number("aura.interval", "触发间隔", "%.2f s"); rule(4);
                    const auto p = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 12 * scale) * .5f;
                    toggle("aura.killFlash", "击杀闪光奇波", false, width);
                    ImGui::SetCursorScreenPos(menu::Add(p, {width + 12 * scale, 0}));
                    toggle("aura.killColorful", "击杀异色 / 特殊奇波", false, width);
                    ImGui::SetCursorScreenPos(menu::Add(p, {0, 34 * scale}));
                    const auto& aura = snapshot("aura"); const bool active = boolean_value(aura, "active");
                    const auto kills = integer_value(aura, "kills");
                    if (active || kills > 0) {
                        ImGui::Dummy({0, 4});
                        if (active) menu::Badge("运行中", menu::red);
                        if (boolean_value(aura, "countsKnown")) {
                            char count[96]{}; if (active) { ImGui::SameLine(); std::snprintf(count, sizeof(count), "本次击杀 %lld 只", static_cast<long long>(kills)); }
                            else std::snprintf(count, sizeof(count), "已关闭 · 上次击杀 %lld 只", static_cast<long long>(kills));
                            menu::Badge(count, active ? menu::purple : menu::secondary);
                            if (const auto protected_count = integer_value(aura, "protected"); protected_count > 0) {
                                ImGui::SameLine(); std::snprintf(count, sizeof(count), "已保护 %lld 只闪光/异色", static_cast<long long>(protected_count)); menu::Badge(count, menu::amber);
                            }
                        }
                    }
                }
                break;
            }
            case 1: {
                { menu::Card card("mv_free", "自由移动"); toggle("movement.freeMove", "自由移动"); number("movement.flightSpeed", "移动速度", "%.0f m/s", 5, 60); }
                { menu::Card card("mv_speed", "移动速度"); toggle("movement.moveSpeed", "移速倍率"); number("movement.moveMultiplier", "倍率", "%.1f x", 1, 10); toggle("movement.infiniteSprint", "无限冲刺"); }
                break;
            }
            case 2: {
                { menu::Card card("vs_fps");
                    ImGui::PushFont(menu::GetFont(menu::Font::Heading)); ImGui::TextUnformatted("帧率"); ImGui::PopFont(); ImGui::SameLine();
                    char fps[48]{}; std::snprintf(fps, sizeof(fps), "实时 %.0f FPS", ImGui::GetIO().Framerate); menu::Badge(fps, menu::cyan);
                    ImGui::Dummy({0, 4});
                    toggle("movement.fpsUnlock", "解锁帧率"); toggle("movement.unlimitedFps", "无上限", false);
                    number("movement.targetFps", "帧率上限", std::get<bool>(state.desired.at("movement.unlimitedFps")) ? "无上限" : "%.0f FPS"); }
                { menu::Card card("vs_esp", "ESP");
                    toggle("movement.esp", "ESP"); number("movement.espRange", "ESP 最大显示距离", "%.0f m", 30, 500); rule(4);
                    toggle("movement.espBox", "方框", false); toggle("movement.espHp", "血条", false);
                    toggle("movement.espName", "名称", false); toggle("movement.espDist", "距离", false);
                    toggle("movement.espToughness", "韧性条", false); toggle("movement.espChests", "宝箱 / 星瞳探索", false);
                    toggle("movement.espItems", "采集物 / 奇波蛋", false); toggle("movement.espTeleport", "传送点（锚点 + 自定义）", false);
                    toggle("movement.espDirection", "朝向箭头", false); toggle("movement.espShiny", "闪光 / 异色奇波高亮提醒", false);
                    if (extensions && ImGui::CollapsingHeader("更多显示设置（扩展）")) toggle("movement.espMonsters", "怪物", false); }
                { menu::Card card("vs_cam", "视野");
                    toggle("movement.noFade", "去虚化"); rule(4); toggle("movement.fov", "视野 FOV"); number("movement.fovValue", "FOV 角度", "%.0f", 40, 120);
                    rule(4); toggle("utility.noCamera", "屏蔽战斗大招抢镜头"); }
                { menu::Card card("vs_ui", "界面显示");
                    toggle("movement.hideUi", "隐藏 UI"); toggle("utility.hideDamage", "隐藏战斗伤害跳字"); rule(4);
                    toggle("movement.customUid", "自定义 UID");
                    if (!state.ui_uid_loaded) {
                        const auto& value = std::get<std::string>(state.desired.at("movement.customUidText"));
                        state.ui_uid_draft.fill(0); std::copy_n(value.data(), std::min(value.size(), state.ui_uid_draft.size() - 1), state.ui_uid_draft.data()); state.ui_uid_loaded = true;
                    }
                    const auto* uid_feature = find("movement.customUidText");
                    if (uid_feature) {
                        ImGui::Dummy({0, 4});
                        const auto p = ImGui::GetCursorScreenPos();
                        ImGui::BeginDisabled(!ready_for(*uid_feature));
                        ImGui::SetNextItemWidth(card.Width() - 94 * scale);
                        bool apply = ImGui::InputText("##custom_uid", state.ui_uid_draft.data(), state.ui_uid_draft.size(), ImGuiInputTextFlags_EnterReturnsTrue);
                        ImGui::SameLine(0, 8 * scale); apply = menu::Button("应用", {86 * scale, 28 * scale}) || apply;
                        if (apply) { state.desired.at("movement.customUidText") = std::string(state.ui_uid_draft.data()); state.desired.at("movement.customUid") = true; changed(); }
                        ImGui::EndDisabled();
                        ImGui::SetCursorScreenPos(menu::Add(p, {0, 37 * scale}));
                    }
                }
                break;
            }
            case 3: {
                menu::Card card("sk_all", "外观解锁");
                toggle("world.unlockHeroSkins", "英雄皮肤解锁", false); ImGui::Dummy({0, 4}); toggle("world.unlockWardrobe", "主角装扮解锁", false); ImGui::Dummy({0, 4});
                toggle("world.unlockPetSkins", "奇波皮肤解锁", false); ImGui::Dummy({0, 4}); toggle("world.unlockDormSkins", "宿舍换装解锁", false);
                const auto& skins = snapshot("skins");
                constexpr const char* count_keys[]{"heroCount", "petsCount", "dormCount"};
                constexpr const char* known_keys[]{"heroKnown", "petsKnown", "dormKnown"};
                constexpr const char* count_labels[]{"主角", "奇波", "宿舍"};
                constexpr const char* count_units[]{"件", "款", "套"};
                bool first_badge = true;
                for (int i = 0; i < 3; ++i) if (skins.value(known_keys[i], false) && skins.contains(count_keys[i]) && skins[count_keys[i]].is_number()) {
                    if (skins[count_keys[i]].get<int>() <= 0) continue;
                    if (first_badge) ImGui::Dummy({0, 8}); else ImGui::SameLine();
                    char count[80]{}; std::snprintf(count, sizeof(count), "%s %d %s", count_labels[i], skins[count_keys[i]].get<int>(), count_units[i]); menu::Badge(count, menu::green); first_badge = false;
                }
                rule(8); action_button("world.clearLocalSkins", "清空全部本地换装记录", {168 * scale, 30 * scale}, false);
                ImGui::Dummy({0, 6});
                menu::SmallText("开启后直接在游戏官方界面穿戴即可，自动本地拦截发包并写入 skins.cfg，下次登录自动恢复。", menu::muted);
                const auto* dorm = find("world.unlockDormSkins");
                if (extensions && ImGui::CollapsingHeader("更多外观设置（扩展）")) {
                    action("world.restoreWardrobe", "恢复主角装扮", false, 0, false);
                    if (dorm && state.states.at("world.unlockDormSkins").available && std::get<bool>(state.desired.at("world.unlockDormSkins"))) {
                        ImGui::BeginDisabled(!state.GateAllows(*dorm, state.desired)); world_dorm::Draw(); ImGui::EndDisabled();
                    }
                }
                break;
            }
            case 4: {
                { menu::Card card("hero_unlock", "全角色解锁");
                    toggle("world.unlockAllHeroes", "开启全角色解锁", false);
                    const auto& heroes = snapshot("heroes"); const auto total = integer_value(heroes, "total"), unlocked = integer_value(heroes, "unlocked");
                    if (boolean_value(heroes, "countsKnown") && (total > 0 || unlocked > 0)) {
                        ImGui::Dummy({0, 6}); char count[128]{};
                        std::snprintf(count, sizeof(count), "角色 %lld（已有 %lld · 解锁 %lld）", static_cast<long long>(total), static_cast<long long>(integer_value(heroes, "owned")), static_cast<long long>(unlocked));
                        menu::Badge(count, unlocked > 0 ? menu::green : menu::cyan);
                    }
                    if (std::get<bool>(state.desired.at("world.unlockAllHeroes"))) {
                        rule(8); number("world.heroLevel", "角色等级", "%.0f"); number("world.heroRank", "角色突破", "%.0f");
                        number("world.heroStar", "角色星级", "%.0f"); number("world.heroGrade", "角色命座", "%.0f");
                        ImGui::Dummy({0, 6}); action_button("world.refreshHeroes", "立即刷新角色", {136 * scale, 30 * scale});
                    }
                }
                { menu::Card card("hero_boost", "角色属性覆写"); toggle("world.heroMaxLevel", "满级覆写", false); ImGui::Dummy({0, 4}); toggle("world.heroMaxTuning", "满命满破覆写", false); }
                break;
            }
            case 5: {
                { menu::Card card("story_focus", "剧情专注（防卡死）");
                    toggle("app.storyFocus", "开启剧情专注模式（关闭所有干扰剧情的功能）");
                    menu::SmallText("开启后自动暂停：自动拾取、剧情解锁跳过/跳过动画/自动引导/剧情变速/自动播放/自动选对话、游戏速度、战斗修改、自动钓鱼/解密/探索、任务与地图传送、防抢镜头/锁时间/隐藏UI。\n保留不影响剧情的功能：移动速度、无限冲刺、自由移动、全部换装皮肤、解锁帧率/去虚化/FOV/ESP/自定义UID。", focus ? menu::amber : menu::muted); }
                { menu::Card card("story_skip", "剧情跳过");
                    menu::SmallText("⚠ 警告：跳过剧情、自动拾取等功能都有可能导致毁号，请谨慎使用。", menu::amber);
                    ImGui::Dummy({0, 6}); const auto& story = snapshot("story");
                    const bool bulk = boolean_value(story, "bulk");
                    if (boolean_value(story, "ready")) {
                        const auto stuck = integer_value(story, "stuckSeconds", -1);
                        if (stuck >= 5) { char text[128]{}; std::snprintf(text, sizeof(text), "疑似卡住 (%lld 秒) · 建议点下方脱困", static_cast<long long>(stuck)); menu::Badge(text, menu::red); }
                        else if (bulk) menu::Badge("连续跳过运行中", menu::cyan);
                        else if (boolean_value(story, "tutorial")) menu::Badge("检测到教学弹窗", menu::amber);
                        else if (boolean_value(story, "guide")) menu::Badge("检测到操作引导", menu::amber);
                        else if (boolean_value(story, "playing")) menu::Badge("剧情播放中", menu::blue);
                        else menu::Badge("待机中", menu::secondary);
                    }
                    rule(6); toggle("story.storyUnlockSkip", "解锁跳过"); toggle("story.storySkipAnim", "跳过动画与教学");
                    toggle("story.autoGuide", "自动跳过操作引导"); ImGui::Dummy({0, 8});
                    action_button("story.storySkip", "立即跳过", {110 * scale, 32 * scale});
                    ImGui::SameLine(0, 6 * scale); binding("story.storySkip", false, 78); ImGui::SameLine();
                    action_button(bulk ? "story.storyStopSkipAll" : "story.storySkipAll", bulk ? "停止连续跳过" : "连续跳过全部", {136 * scale, 32 * scale}, !bulk);
                    ImGui::SameLine(0, 6 * scale); binding("story.storySkipAll", false, 78);
                }
                { menu::Card card("story_rescue", "卡死脱困与自救");
                    menu::SmallText("遇剧情黑屏、视角/操作锁死、教学或引导卡住、过场后任务物件缺失时使用；6秒内连点两次「剧情卡死脱困」可深度强退死锁剧情。", menu::muted);
                    ImGui::Dummy({0, 8}); action_button("story.skipGuide", "跳过操作引导", {142 * scale, 32 * scale});
                    ImGui::SameLine(0, 6 * scale); binding("story.skipGuide", false, 78); ImGui::SameLine();
                    action_button("story.storyUnstuck", "剧情卡死脱困", {142 * scale, 32 * scale}, true, menu::red);
                    ImGui::SameLine(0, 6 * scale); binding("story.storyUnstuck", false, 78);
                    ImGui::Dummy({0, 6}); action_button("tasks.rescue", "卡任务强制自救（刷新丢失物件并补推）", {292 * scale, 30 * scale}, false);
                    ImGui::SameLine(0, 6 * scale); binding("tasks.rescue", false, 78);
                    if (extensions && ImGui::CollapsingHeader("更多教学操作（扩展）")) {
                        toggle("story.autoTutorial", "自动关闭教学"); action("story.closeTutorial", "关闭教学", false); action("story.dismissOverlays", "解除剧情遮罩", false);
                    }
                }
                { menu::Card card("story_speed", "剧情速度"); toggle("story.storySpeedOn", "剧情速度"); number("story.storySpeedMultiplier", "倍率", "%.1f x", 1, 10); }
                { menu::Card card("story_dialog", "对话"); toggle("story.storyAutoPlay", "自动播放"); toggle("story.storyAutoPick", "自动选对话"); }
                break;
            }
            case 6: {
                const auto& catching = snapshot("catch");
                const bool catchReady = boolean_value(catching, "ready");
                const bool catchEnabled = std::get<bool>(state.desired.at("catch.enabled"));
                constexpr int dexLimit = 5;   // 图鉴未满模式固定 5 只（设置项已移除，避免 .at() 抛异常）
                const auto ballId = integer_value(catching, "ball");
                const auto ballCount = integer_value(catching, "ballCount");
                const auto pointCount = integer_value(catching, "points");
                const auto pointsAge = catching.value("pointsAge", 0.0);
                const auto pointsError = catching.value("pointsError", std::string());
                const auto statusText = catching.value("status", std::string());
                const auto failureText = catching.value("error", std::string());
                {
                    // 所有提示集中在最上方，便于一次截图看全。
                    menu::Card card("ct_status", "运行状态");
                    if (!catchReady) {
                        menu::SmallText("等待游戏世界与捕捉模块就绪", menu::muted);
                        const auto initReason = catching.value("initError", std::string());
                        if (!initReason.empty()) menu::SmallText(initReason.c_str(), menu::amber);
                    } else {
                        char summary[256]{};
                        std::snprintf(summary, sizeof(summary),
                            "星结道具 %lld（%s）· 持有 %lld · 全图奇波点位 %lld · 采样 %.1f 秒前",
                            static_cast<long long>(ballId),
                            catching.value("ballSource", std::string()) == "manual" ? "手动" :
                            catching.value("ballSource", std::string()) == "current" ? "游戏当前" :
                            catching.value("ballSource", std::string()) == "registry" ? "注册表上次" : "未取得",
                            static_cast<long long>(ballCount),
                            static_cast<long long>(pointCount), pointsAge);
                        menu::SmallText(summary, menu::secondary);
                        char phase[192]{};
                        std::snprintf(phase, sizeof(phase), "阶段 %s · 模式 %s · 贴地传送%s",
                            catching.value("phase", std::string("idle")).c_str(),
                            catching.value("mode", std::string("near")) == "map" ? "指定全图" : "附近",
                            world_map::Available("groundTeleport") ? "可用" : "不可用");
                        menu::SmallText(phase, menu::muted);
                        if (catching.contains("target") && catching["target"].is_object()) {
                            const auto& target = catching["target"];
                            char aim[192]{};
                            if (target.contains("dex") && target["dex"].is_number_integer())
                                std::snprintf(aim, sizeof(aim), "当前目标 %s · 已抓 %lld / %d",
                                    target.value("name", std::string("?")).c_str(),
                                    static_cast<long long>(target["dex"].get<std::int64_t>()), dexLimit);
                            else
                                std::snprintf(aim, sizeof(aim), "当前目标 %s · 图鉴次数未知",
                                    target.value("name", std::string("?")).c_str());
                            menu::SmallText(aim, menu::cyan);
                        }
                    }
                    if (catchReady && catching.contains("balls") && catching["balls"].is_array() && !catching["balls"].empty()) {
                        menu::SmallText("背包星结卡（点击设为手动卡）：", menu::muted);
                        {
                            // 按卡片宽度自动换行，卡多也不会挤出边界。
                            const float chipHeight = 22 * scale;
                            const float gap = 6 * scale;
                            const float limit = card.Width();
                            const auto origin2 = ImGui::GetCursorScreenPos();
                            float x = 0.0f, y = 0.0f;
                            int ballIndex = 0;
                            for (const auto& ball : catching["balls"]) {
                                if (!ball.is_object()) continue;
                                const auto id = integer_value(ball, "id");
                                const auto count = integer_value(ball, "count");
                                char chip[128]{};
                                const auto ballName = ball.value("name", std::string());
                                if (ballName.empty())
                                    std::snprintf(chip, sizeof(chip), "星结卡 %lld ×%lld", static_cast<long long>(id), static_cast<long long>(count));
                                else
                                    std::snprintf(chip, sizeof(chip), "%s ×%lld", ballName.c_str(), static_cast<long long>(count));
                                const float chipWidth = std::min(limit, ImGui::CalcTextSize(chip).x + 22 * scale);
                                if (x > 0.0f && x + chipWidth > limit) { x = 0.0f; y += chipHeight + gap; }
                                ImGui::SetCursorScreenPos(menu::Add(origin2, {x, y}));
                                ImGui::PushID(900 + ballIndex++);
                                if (menu::Button(chip, {chipWidth, chipHeight}, false)) {
                                    state.desired.at("catch.ball") = static_cast<double>(id);
                                    changed();
                                }
                                if (ImGui::IsItemHovered()) ImGui::SetTooltip("道具 ID %lld", static_cast<long long>(id));
                                ImGui::PopID();
                                x += chipWidth + gap;
                            }
                            ImGui::SetCursorScreenPos(menu::Add(origin2, {0, y + chipHeight + gap}));
                        }
                    }

                    if (!statusText.empty()) menu::SmallText(statusText.c_str(), catchEnabled ? menu::cyan : menu::muted);
                    if (catchReady && catching.contains("stats") && catching["stats"].is_object()) {
                        const auto& stats = catching["stats"];
                        const auto last = stats.value("last", std::string());
                        char line[320]{};
                        std::snprintf(line, sizeof(line), "捕捉：尝试 %lld · 成功 %lld · 失败 %lld%s%s",
                            static_cast<long long>(integer_value(stats, "attempt")),
                            static_cast<long long>(integer_value(stats, "ok")),
                            static_cast<long long>(integer_value(stats, "fail")),
                            last.empty() ? "" : " · 最近失败：", last.c_str());
                        menu::SmallText(line, integer_value(stats, "fail") > 0 ? menu::amber : menu::muted);
                        {
                            const auto tpCount = integer_value(catching, "tpCount");
                            char tp[96]{};
                            std::snprintf(tp, sizeof(tp), "已传送点位 %lld 个 · 已秒杀 %lld 只",
                                static_cast<long long>(tpCount),
                                static_cast<long long>(integer_value(catching, "killCount")));
                            menu::SmallText(tp, menu::muted);
                        }
                        const auto specialText = catching.value("special", std::string());
                        if (!specialText.empty()) {
                            menu::SmallText(("特殊捕获：" + specialText).c_str(), menu::cyan);
                        }
                    }
                    if (pointCount == 0 && !pointsError.empty()) {
                        const std::string text = "全图点位为空：" + pointsError;
                        menu::SmallText(text.c_str(), menu::amber);
                    }
                    if (!failureText.empty()) menu::SmallText(failureText.c_str(), menu::amber);
                    if (catching.contains("log") && catching["log"].is_array()) {
                        for (const auto& line : catching["log"]) {
                            if (!line.is_string()) continue;
                            menu::SmallText(line.get_ref<const std::string&>().c_str(), menu::muted);
                        }
                    }
                }
                {
                    menu::Card card("ct_mode", "自动星结捕捉（模式选择 + 通用参数）");
                    toggle("catch.enabled", "启用自动捕捉");
                    toggle("catch.resumeTimer", "关闭后再开：延续上一个计时（关掉=清空计时重开）", false);
                    toggle("catch.killOnFull", "满仓转杀怪（关掉 = 满仓放生）", false);
                    toggle("catch.autoRelease", "跑完后按阈值自动放生（调用外部脚本）", false);
                    toggle("catch.autoCraft", "跑完后按阈值自动制作星结卡", false);
                    intInput("catch.releaseThreshold", "奇波数量超过这个值就放生", 0, 600);
                    intInput("catch.craftThreshold", "星结卡低于这个值就制作", 0, 999999);
                    {
                        menu::SmallText("制作脚本命令（{result} 会替换成结果文件路径）", menu::muted);
                        static std::array<char, 512> craft_buf{};
                        const auto& craft_command = std::get<std::string>(state.desired.at("catch.craftCommand"));
                        if (craft_buf[0] == '\0' && !craft_command.empty())
                            std::copy_n(craft_command.data(), std::min(craft_command.size(), craft_buf.size() - 1), craft_buf.data());
                        ImGui::SetNextItemWidth(card.Width() - 6 * scale);
                        if (ImGui::InputTextWithHint("##ctcraftcmd", "python craft_bot.py --once --result {result}", craft_buf.data(), craft_buf.size())) {
                            state.desired.at("catch.craftCommand") = std::string(craft_buf.data());
                            changed();
                        }
                    }
                    {
                        menu::SmallText("放生资质：t1=天赋平平 t2=略有才能 t3=充满潜力 t4=天资出众 t5=天赋异禀", menu::muted);
                        static std::array<char, 64> talents_buf{};
                        const auto& talents = std::get<std::string>(state.desired.at("catch.releaseTalents"));
                        if (talents_buf[0] == '\0' && !talents.empty())
                            std::copy_n(talents.data(), std::min(talents.size(), talents_buf.size() - 1), talents_buf.data());
                        ImGui::SetNextItemWidth(card.Width() - 6 * scale);
                        if (ImGui::InputTextWithHint("##cttalents", "t1,t2", talents_buf.data(), talents_buf.size())) {
                            state.desired.at("catch.releaseTalents") = std::string(talents_buf.data());
                            changed();
                        }
                    }
                    {
                        menu::SmallText("放生脚本命令（{result}/{talents} 会被替换）", menu::muted);
                        static std::array<char, 512> release_buf{};
                        const auto& release_command = std::get<std::string>(state.desired.at("catch.releaseCommand"));
                        if (release_buf[0] == '\0' && !release_command.empty())
                            std::copy_n(release_command.data(), std::min(release_command.size(), release_buf.size() - 1), release_buf.data());
                        ImGui::SetNextItemWidth(card.Width() - 6 * scale);
                        if (ImGui::InputTextWithHint("##ctreleasecmd", "python release_bot.py --once --talents {talents} --result {result}", release_buf.data(), release_buf.size())) {
                            state.desired.at("catch.releaseCommand") = std::string(release_buf.data());
                            changed();
                        }
                    }
                    const bool catchMap = std::get<bool>(state.desired.at("catch.mapMode"));
                    const bool catchDex = std::get<bool>(state.desired.at("catch.dexMode"));
                    const bool catchSpot = std::get<bool>(state.desired.at("catch.spotMode"));
                    const bool catchKill = std::get<bool>(state.desired.at("catch.killMode"));
                    const float modeWidth = (card.Width() - 24 * scale) / 4.0f;
                    if (menu::ChoiceButton("指定全图", {modeWidth, 30 * scale}, catchMap)) {
                        state.desired.at("catch.mapMode") = true;
                        state.desired.at("catch.dexMode") = false;
                        state.desired.at("catch.spotMode") = false;
                        state.desired.at("catch.killMode") = false;
                        changed();
                    }
                    ImGui::SameLine(0, 8 * scale);
                    if (menu::ChoiceButton("图鉴未满", {modeWidth, 30 * scale}, catchDex)) {
                        state.desired.at("catch.mapMode") = false;
                        state.desired.at("catch.dexMode") = true;
                        state.desired.at("catch.spotMode") = false;
                        state.desired.at("catch.killMode") = false;
                        changed();
                    }

                    ImGui::SameLine(0, 8 * scale);
                    if (menu::ChoiceButton("定点捕捉", {modeWidth, 30 * scale}, catchSpot)) {
                        state.desired.at("catch.mapMode") = false;
                        state.desired.at("catch.dexMode") = false;
                        state.desired.at("catch.spotMode") = true;
                        state.desired.at("catch.killMode") = false;
                        changed();
                    }
                    ImGui::SameLine(0, 8 * scale);
                    if (menu::ChoiceButton("定点杀怪", {modeWidth, 30 * scale}, catchKill)) {
                        state.desired.at("catch.mapMode") = false;
                        state.desired.at("catch.dexMode") = false;
                        state.desired.at("catch.spotMode") = false;
                        state.desired.at("catch.killMode") = true;
                        changed();
                    }
                    ImGui::Dummy({0, 4});
                    {
                        const float half = (card.Width() - 8 * scale) * .5f;
                        action_button("catch.exportTargets", "导出奇波名单", {half, 26 * scale}, false);
                        ImGui::SameLine(0, 8 * scale);
                        action_button("catch.importTargets", "导入奇波名单", {half, 26 * scale}, false);
                    }
                    action_button("catch.probeUI", "界面诊断（写 ui-probe.txt）", {card.Width(), 26 * scale}, false);
                    ImGui::Dummy({0, 4});
                    rule(4);
                    number("catch.ball", "星结卡 ID（0=自动取游戏当前）", "%.0f", 0.0f, 99999999.0f);
                    {
                        // 可用星结卡 ID：只走输入框（逗号分隔，留空 = 全部可用）
                        static std::array<char, 200> cards_buf{};
                        const auto& allowed = std::get<std::string>(state.desired.at("catch.balls"));
                        if (cards_buf[0] == '\0' && !allowed.empty())
                            std::copy_n(allowed.data(), std::min(allowed.size(), cards_buf.size() - 1), cards_buf.data());
                        menu::SmallText("可用星结卡 ID（逗号分隔，留空=全部可用）", menu::muted);
                        ImGui::SetNextItemWidth(card.Width() - 6 * scale);
                        if (ImGui::InputTextWithHint("##ctcards", "1000001,1000008", cards_buf.data(), cards_buf.size())) {
                            state.desired.at("catch.balls") = std::string(cards_buf.data());
                            changed();
                        }
                    }
                    number("catch.tpDelay", "瞬移后延迟", "%.1f s", 0.0f, 15.0f);
                    number("catch.capDelay", "两次捕捉间隔", "%.1f s", 0.0f, 60.0f);
                    toggle("catch.allowUnknown", "图鉴次数未知时也尝试", false);
                    toggle("catch.muteToasts", "屏蔽全部游戏提示弹窗", false);
                    toggle("catch.autoEnter", "登录页自动进入游戏", false);
                    rule(4);
                    {
                        const float half_action = (card.Width() - 8 * scale) * .5f;
                        const auto start = ImGui::GetCursorScreenPos();
                        action_button("catch.scan", "刷新附近奇波", {half_action, 30 * scale}, false);
                        ImGui::SetCursorScreenPos(menu::Add(start, {half_action + 8 * scale, 0}));
                        action_button("catch.reset", "重置已访问", {card.Width() - half_action - 8 * scale, 30 * scale}, false);
                        action_button("catch.runRelease", "立即放生（测试）", {half_action, 28 * scale}, false);
                        ImGui::SameLine(0, 8 * scale);
                        action_button("catch.runCraft", "立即制作（测试）", {half_action, 28 * scale}, false);

                    }
                }
                if (std::get<bool>(state.desired.at("catch.mapMode"))) {
                    menu::Card card("ct_map", "指定全图：按名单/图鉴抓全图目标");
                    number("catch.mapRadius", "搜索 / 到达半径", "%.0f m", 5, 120);
                    number("catch.mapWait", "协议等待回执", "%.0f s", 1, 30);
                    toggle("catch.skipBoss", "不抓 BOSS（推荐）", false);
                    toggle("catch.pointOnce", "点位只传一次（落地即标记）", false);
                    toggle("catch.killNonSpecial", "秒杀：指定奇波里的非特殊个体", false);
                    toggle("catch.killDexFull", "秒杀：图鉴已满的奇物", false);
                    toggle("catch.requireCatchable", "先确认可星结再提交（避免弹窗卡死）", false);
                    toggle("catch.killOthers", "秒杀：指定全图里的非目标/非特殊个体", false);
                    toggle("catch.killSkipUnfilled", "秒杀时跳过图鉴未满的（只清已满）", false);
                    toggle("catch.mapUnfilled", "指定全图时也抓图鉴未满的其它奇波", false);
                    toggle("catch.skipAir", "跳过空中奇波（高度差 > 12m）", false);
                }
                if (std::get<bool>(state.desired.at("catch.dexMode"))) {
                    menu::Card card("ct_dex", "图鉴未满：只抓图鉴次数未满的奇波");
                    number("catch.dexRadius", "搜索 / 到达半径", "%.0f m", 5, 120);
                    number("catch.dexWait", "协议等待回执", "%.0f s", 1, 30);
                    toggle("catch.skipBoss", "不抓 BOSS（推荐）", false);
                    toggle("catch.skipAir", "跳过空中奇波（高度差 > 12m）", false);
                }
                if (std::get<bool>(state.desired.at("catch.killMode"))) {
                    menu::Card card("ct_kill", "定点杀怪：到点后清理普通奇波，闪光奇波捕捉");
                    menu::SmallText("点位与定点捕捉共用同一份记录；按 F7 记录当前点，最后一个点之后进入等待。", menu::muted);
                    ImGui::Dummy({0, 4});
                    {
                        const float half = (card.Width() - 8 * scale) * .5f;
                        action_button("catch.recordSpot", "记录当前点（F7）", {half, 30 * scale}, false);
                        ImGui::SameLine(0, 8 * scale);
                        action_button("catch.clearSpots", "清空记录点", {card.Width() - half - 8 * scale, 30 * scale}, false, menu::red);
                        ImGui::Dummy({0, 4});
                        action_button("catch.exportSpots", "导出点位 JSON", {half, 28 * scale}, false);
                        ImGui::SameLine(0, 8 * scale);
                        action_button("catch.importSpots", "导入点位 JSON", {card.Width() - half - 8 * scale, 28 * scale}, false);
                        ImGui::Dummy({0, 4});
                    }
                    if (catchReady) {
                        char line[160]{};
                        std::snprintf(line, sizeof(line), "当前世界 %lld 个点（最后一个是待机点）",
                            static_cast<long long>(integer_value(catching, "spotSpawns")));
                        menu::SmallText(line, menu::secondary);
                        if (catching.contains("spotList") && catching["spotList"].is_array() && !catching["spotList"].empty()) {
                            ImGui::BeginChild("ct_spot_scroll_kill", {0, 150 * scale}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
                            for (const auto& spot : catching["spotList"]) {
                                if (!spot.is_object()) continue;
                                const auto index = integer_value(spot, "index");
                                char row[192]{};
                                std::snprintf(row, sizeof(row), "#%lld   %.0f , %.0f",
                                    static_cast<long long>(index + 1), spot.value("x", 0.0), spot.value("z", 0.0));
                                ImGui::PushID(static_cast<int>(index) + 1000);
                                menu::SmallText(row, menu::muted);
                                ImGui::SameLine();
                                if (menu::Button("删除", {56 * scale, 20 * scale}, false))
                                    state.ui_commands.push_back({{"type", "catch"}, {"action", "deleteSpot"},
                                        {"name", std::to_string(index)}});
                                ImGui::PopID();
                            }
                            ImGui::EndChild();
                        }
                    }
                    number("catch.killRadius", "击杀扫描半径", "%.0f m", 5, 120);
                    toggle("catch.groupKill", "群体击杀（一次拉多只）", false);
                    number("catch.killHits", "每 tick 命中次数", "%.0f 次", 1, 10);
                    toggle("catch.recordSpecialOnly", "特殊个体只记录（不抓不杀）", false);
                    action_button("catch.exportSpecialRecords", "导出特殊记录", {card.Width(), 26 * scale}, false);
                    action_button("catch.clearSpecialRecords", "清空特殊记录", {card.Width(), 26 * scale}, false);
                    menu::SmallText("普通/BOSS 击杀，特殊（非 BOSS）捕捉；跑完同样按阈值放生/制作。", menu::muted);
                    toggle("catch.idleMine", "等待时自动挖矿（当前世界）", false);
                    number("catch.idleMineReturn", "提前返回记录点", "%.0f 秒", 5, 120);
                    action_button("catch.mineTest", "挖矿测试（传送下一个矿）", {card.Width(), 28 * scale}, false);
                }
                if (std::get<bool>(state.desired.at("catch.spotMode"))) {
                    menu::Card card("ct_spot", "定点捕捉：F7 记录 → 到点等加载 → 批量捕捉");
                    menu::SmallText("按 F7 记录刷新点，最后一个是待机点；到点最多等 10 秒加载，抓完等刷新。", menu::muted);
                    ImGui::Dummy({0, 4});
                    {
                        const float half = (card.Width() - 8 * scale) * .5f;
                        action_button("catch.recordSpot", "记录当前点（F7）", {half, 30 * scale}, false);
                        ImGui::SameLine(0, 8 * scale);
                        action_button("catch.clearSpots", "清空记录点", {card.Width() - half - 8 * scale, 30 * scale}, false, menu::red);
                        ImGui::Dummy({0, 4});
                        action_button("catch.exportSpots", "导出点位 JSON", {half, 28 * scale}, false);
                        ImGui::SameLine(0, 8 * scale);
                        action_button("catch.importSpots", "导入点位 JSON", {card.Width() - half - 8 * scale, 28 * scale}, false);
                        ImGui::Dummy({0, 4});
                    }
                    number("catch.spotRadius", "点内扫描半径", "%.0f m", 5, 500);
                    number("catch.spotStagger", "两次投掷间隔", "%.1f s", 0.1, 10);
                    number("catch.spotAttempts", "同一只最多尝试", "%.0f 次", 1, 100);
                    number("catch.spotSettleSeconds", "到点后等待加载", "%.0f 秒", 2, 60);
                    toggle("catch.idleMine", "等待时自动挖矿（当前世界）", false);
                    number("catch.idleMineReturn", "提前返回记录点", "%.0f 秒", 5, 120);
                    action_button("catch.mineTest", "挖矿测试（传送下一个矿）", {card.Width(), 28 * scale}, false);
                    {
                        menu::SmallText("一轮完成后待机（秒，0=立即下一轮）", menu::muted);
                        int wait_value = static_cast<int>(Number(state.desired.at("catch.respawnSeconds")));
                        ImGui::SetNextItemWidth(card.Width() - 6 * scale);
                        if (ImGui::InputInt("##ctspotrespawn", &wait_value, 10, 60)) {
                            wait_value = std::clamp(wait_value, 0, 7200);
                            state.desired.at("catch.respawnSeconds") = static_cast<double>(wait_value);
                            changed();
                        }
                    }
                    toggle("catch.spotBatch", "批量投掷（关掉=一只一只抓）", false);
                    toggle("catch.verifyCapture", "抓到后确认真的进了图鉴", false);
                    if (catchReady) {
                        char line[160]{};
                        std::snprintf(line, sizeof(line), "当前世界 %lld 个点（最后一个是待机点）",
                            static_cast<long long>(integer_value(catching, "spotSpawns")));
                        menu::SmallText(line, menu::secondary);
                        if (catching.contains("spotList") && catching["spotList"].is_array() && !catching["spotList"].empty()) {
                            ImGui::BeginChild("ct_spot_scroll_spot", {0, 150 * scale}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
                            for (const auto& spot : catching["spotList"]) {
                                if (!spot.is_object()) continue;
                                const auto index = integer_value(spot, "index");
                                char row[192]{};
                                std::snprintf(row, sizeof(row), "#%lld   %.0f , %.0f",
                                    static_cast<long long>(index + 1), spot.value("x", 0.0), spot.value("z", 0.0));
                                ImGui::PushID(static_cast<int>(index) + 1000);
                                menu::SmallText(row, menu::muted);
                                ImGui::SameLine();
                                if (menu::Button("删除", {56 * scale, 20 * scale}, false))
                                    state.ui_commands.push_back({{"type", "catch"}, {"action", "deleteSpot"},
                                        {"name", std::to_string(index)}});
                                ImGui::PopID();
                            }
                            ImGui::EndChild();
                        }
                    }
                }
                
                {
                    menu::Card card("ct_list", "附近奇波（点击「添加」加入全图目标）");
                    const bool hasNear = catching.contains("near") && catching["near"].is_array() && !catching["near"].empty();
                    if (!catchReady) menu::SmallText("等待游戏世界与捕捉模块就绪", menu::muted);
                    else if (!hasNear) menu::SmallText("附近 60 米内暂无可捕捉奇波", menu::muted);
                    else {
                        const auto& nearby = catching["near"];
                        ImGui::BeginChild("ct_scroll", {0, 288 * scale}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
                        ImGuiListClipper clipper; clipper.Begin(static_cast<int>(nearby.size()), 30 * scale);
                        while (clipper.Step()) for (int row_index = clipper.DisplayStart; row_index < clipper.DisplayEnd; ++row_index) {
                            const auto& row = nearby[static_cast<std::size_t>(row_index)];
                            auto name = row.value("name", std::string());
                            name += "  #" + std::to_string(integer_value(row, "entityId"));
                        {
                            const auto specialTag = row.value("special", std::string());
                            if (!specialTag.empty()) name += "【" + specialTag + "】";
                        }
                            ImGui::PushID(row.value("uuid", std::string()).c_str());
                            const auto p = ImGui::GetCursorScreenPos();
                            const float width = std::min(card.Width(), ImGui::GetContentRegionAvail().x);
                            const bool boss = boolean_value(row, "boss");
                            const bool catchable = boolean_value(row, "catchable");
                            if (boss) menu::SmallText("[BOSS]", menu::amber); else menu::SmallText("[奇波]", menu::blue);
                            ImGui::SameLine();
                            ImGui::TextUnformatted(name.empty() ? "未识别奇波" : name.c_str());
                            if (row.contains("dex") && row["dex"].is_number_integer()) {
                                const auto caught = row["dex"].get<std::int64_t>();
                                char counted[96]{};
                                if (caught >= dexLimit)
                                    std::snprintf(counted, sizeof(counted), "已抓 %lld / %d · 已满不传送", static_cast<long long>(caught), dexLimit);
                                else if (caught <= 0)
                                    std::snprintf(counted, sizeof(counted), "已抓 0 / %d · 未捕捉", dexLimit);
                                else
                                    std::snprintf(counted, sizeof(counted), "已抓 %lld / %d", static_cast<long long>(caught), dexLimit);
                                ImGui::SameLine();
                                menu::SmallText(counted, caught >= dexLimit ? menu::muted : (caught <= 0 ? menu::secondary : menu::green));
                                if (ImGui::IsItemHovered()) {
                                    const auto source = row.value("dexSrc", std::string());
                                    ImGui::SetTooltip("图鉴数据源：%s · petId %lld · 实体 %lld",
                                        source.empty() ? "未知" : source.c_str(),
                                        static_cast<long long>(integer_value(row, "petId")),
                                        static_cast<long long>(integer_value(row, "entityId")));
                                }
                            }
                            else {
                                char unknown[48]{};
                                std::snprintf(unknown, sizeof(unknown), "已抓 ? / %d", dexLimit);
                                ImGui::SameLine(); menu::SmallText(unknown, menu::muted);
                            }
                            // CanMonsterBeCatch 在多数目标上返回 false（受当前捕捉状态影响），不能当“不可捕捉”显示；
// 只有 BOSS 才提示需要先打残。
                        if (boss) { ImGui::SameLine(); menu::SmallText("BOSS·不抓", menu::amber); }
                            if (row.value("visited", false)) { ImGui::SameLine(); menu::SmallText("已传送", menu::muted); }
                            if (row.contains("dist") && row["dist"].is_number()) {
                                char span[40]{}; std::snprintf(span, sizeof(span), "%.0f m", row["dist"].get<double>());
                                ImGui::SameLine(); menu::SmallText(span, menu::muted);
                            }
                            bool selected = false;
                            if (catching.contains("wanted") && catching["wanted"].is_array())
                                for (const auto& want : catching["wanted"]) if (want.is_string() && want.get_ref<const std::string&>() == name) selected = true;
                            ImGui::SetCursorScreenPos(menu::Add(p, {width - 62 * scale, 0}));
                            ImGui::BeginDisabled(name.empty());
                            if (menu::Button(selected ? "移除" : "添加", {56 * scale, 24 * scale}, false))
                                // 加入目标用“纯名称”，不要带显示用的 #实体ID
                        state.ui_commands.push_back({{"type", "catch"}, {"action", selected ? "removeTarget" : "addTarget"},
                            {"name", row.value("name", std::string())}});
                            ImGui::EndDisabled();
                            ImGui::PopID();
                        }
                        ImGui::EndChild();
                    }
                    if (catching.contains("wanted") && catching["wanted"].is_array() && !catching["wanted"].empty()) {
                        ImGui::Dummy({0, 4});
                        int index = 0;
                        for (const auto& want : catching["wanted"]) {
                            if (!want.is_string()) continue;
                            const auto name = want.get<std::string>();
                            ImGui::PushID(index++);
                            char chip[80]{}; std::snprintf(chip, sizeof(chip), "%s ×", name.c_str());
                            if (menu::Button(chip, {0, 22 * scale}, false)) state.ui_commands.push_back({{"type", "catch"}, {"action", "removeTarget"}, {"name", name}});
                            ImGui::PopID();
                            ImGui::SameLine(0, 6 * scale);
                        }
                        ImGui::NewLine();
                    }
                    static std::array<char, 64> catch_name{};
                    ImGui::SetNextItemWidth(card.Width() - 78 * scale);
                    ImGui::InputTextWithHint("##ctname", "手动输入奇波完整名称（如 苗鸡）", catch_name.data(), catch_name.size());
                    ImGui::SameLine();
                    ImGui::BeginDisabled(catch_name[0] == '\0');
                    if (menu::Button("添加", {68 * scale, 28 * scale})) {
                        state.ui_commands.push_back({{"type", "catch"}, {"action", "addTarget"}, {"name", std::string(catch_name.data())}});
                        catch_name.fill(0);
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine(0, 8 * scale);
                    action_button("catch.exportTargets", "导出名字", {80 * scale, 28 * scale}, false);
                    ImGui::SameLine(0, 8 * scale);
                    action_button("catch.importTargets", "导入名字", {80 * scale, 28 * scale}, false);
                }
                if (catchReady && catching.contains("pointList") && catching["pointList"].is_array() && !catching["pointList"].empty()) {
                    menu::Card card("ct_points", "全图点位（最近 30 个 · 已传送会标记）");
                    const auto& points = catching["pointList"];
                    ImGui::BeginChild("ct_point_scroll", {0, 20 * scale * 8}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
                    ImGuiListClipper clipper;
                    clipper.Begin(static_cast<int>(points.size()), 20 * scale);
                    while (clipper.Step()) for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
                        const auto& point = points[static_cast<std::size_t>(index)];
                        if (!point.is_object()) continue;
                        char line[256]{};
                        std::snprintf(line, sizeof(line), "%s  %.0f m  %s",
                            point.value("name", std::string("?")).c_str(),
                            point.value("dist", 0.0),
                            point.value("visited", false) ? "已传送" : "待传送");
                        menu::SmallText(line, point.value("visited", false) ? menu::muted : menu::cyan);
                    }
                    ImGui::EndChild();
                }
                if (catchReady && catching.contains("tpLog") && catching["tpLog"].is_array() && !catching["tpLog"].empty()) {
                    menu::Card card("ct_tplog", "传送记录（最近 20 个点）");
                    int index = 0;
                    for (const auto& line : catching["tpLog"]) {
                        if (index++ >= 8) break;
                        if (!line.is_string()) continue;
                        menu::SmallText(line.get_ref<const std::string&>().c_str(), menu::muted);
                    }
                }
                {
                    menu::Card card("ct_history", "\u6293\u53d6\u8bb0\u5f55\uff08\u5de6\uff1a\u666e\u901a \u00b7 \u53f3\uff1a\u7279\u6b8a\uff0c\u6700\u8fd1 50 \u6761\uff09");
                    static const Json no_history = Json::array();
                    const auto& rows = (catching.contains("history") && catching["history"].is_array())
                        ? catching["history"] : no_history;
                    const float lineHeight = 20 * scale;
                    const float leftWidth = card.Width() * .58f;
                    const float rightWidth = card.Width() - leftWidth - 10 * scale;
                    auto drawColumn = [&](const char* id, float width, bool specialSide) {
                        ImGui::BeginChild(id, {width, lineHeight * 20}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
                        if (specialSide) menu::SmallText("\u2605 \u7279\u6b8a\u4e2a\u4f53", menu::cyan);
                        else menu::SmallText("\u666e\u901a", menu::muted);
                        int shown = 0;
                        for (const auto& item : rows) {
                            if (!item.is_object()) continue;
                            const auto special = item.value("special", std::string());
                            if (specialSide != !special.empty()) continue;
                            if (++shown > 300) break;
                            const auto t = item.value("t", std::string("--:--:--"));
                            const auto name = item.value("name", std::string("?"));
                            const auto ballName = item.value("ballName", std::string());
                            const bool ok = item.value("ok", false);
                            char line[256]{};
                            std::snprintf(line, sizeof(line), "%s  %s%s  %d\u2192%d  %s  %s",
                                t.c_str(), special.empty() ? "" : "\u2605", name.c_str(),
                                static_cast<int>(integer_value(item, "before")),
                                static_cast<int>(integer_value(item, "after")),
                                ok ? "\u6210\u529f" : "\u5931\u8d25",
                                ballName.empty() ? ("\u5361" + std::to_string(integer_value(item, "ball"))).c_str() : ballName.c_str());
                            ImU32 color = ok ? menu::green : menu::amber;
                            if (!special.empty()) color = menu::cyan;
                            menu::SmallText(line, color);
                        }
                        if (shown == 0) menu::SmallText("\u6682\u65e0", menu::muted);
                        ImGui::EndChild();
                    };
                    drawColumn("ct_hist_left", leftWidth, false);
                    ImGui::SameLine(0, 10 * scale);
                    drawColumn("ct_hist_right", rightWidth, true);
                }
                break;
            }
            case 7: {
                { menu::Card card("tp_tabs"); const float width = (card.Width() - 8 * scale) * .5f;
                    for (int i = 0; i < 2; ++i) {
                        if (i) ImGui::SameLine(0, 8 * scale);
                        if (menu::ChoiceButton(i ? "大世界收集" : "常规与地图", {width, 32 * scale}, i == state.ui_teleport_page)) state.ui_teleport_page = i;
                    }
                }
                if (state.ui_teleport_page == 1) {
                    { menu::Card card("tp_col_ctrl", "大世界收集传送");
                        ImGui::BeginDisabled(!connected); if (menu::Button("扫描全图", {102 * scale, 30 * scale})) state.ui_commands.push_back({{"type", "collection"}, {"action", "refresh"}}); ImGui::EndDisabled(); ImGui::SameLine();
                        action_button("movement.collectNext", "传送到最近", {112 * scale, 30 * scale}); ImGui::SameLine();
                        action_button("movement.collectReset", "重置已传", {88 * scale, 30 * scale}, false); ImGui::SameLine(0, 6 * scale);
                        binding("movement.collectNext", false, 86);
                        ImGui::Dummy({0, 6});
                        toggle("movement.collectAvailable", "仅显示未收集 / 可采集", false);
                        ImGui::Dummy({0, 4});
                        const auto* group = find("movement.collectGroup");
                        if (group) {
                            static constexpr const char* categories[]{"全部", "宝箱", "星瞳探索", "采集物", "奇波蛋", "奇波", "传送点", "钓鱼特殊"};
                            const auto& collection = snapshot("collection");
                            std::array<int, 8> counts{};
                            if (collection.contains("items") && collection["items"].is_array()) for (const auto& item : collection["items"]) {
                                if (std::get<bool>(state.desired.at("movement.collectAvailable")) && collection_available(item) != 1) continue;
                                ++counts[0]; const int category = static_cast<int>(integer_value(item, "group")); if (category > 0 && category < 8) ++counts[category];
                            }
                            const int current = std::clamp(static_cast<int>(Number(state.desired.at("movement.collectGroup"))), 0, 7);
                            const auto start = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 18 * scale) / 4;
                            for (int i = 0; i < 8; ++i) {
                                ImGui::PushID(i); char label[64]{};
                                if (collection.value("ready", false)) std::snprintf(label, sizeof(label), "%s (%d)", categories[i], counts[i]);
                                else std::snprintf(label, sizeof(label), "%s", categories[i]);
                                ImGui::SetCursorScreenPos(menu::Add(start, {(width + 6 * scale) * (i % 4), 37 * scale * (i / 4)}));
                                if (menu::ChoiceButton(label, {width, 28 * scale}, current == i, 6)) {
                                    state.desired.at("movement.collectGroup") = static_cast<double>(i); changed();
                                }
                                ImGui::PopID();
                            }
                            ImGui::SetCursorScreenPos(menu::Add(start, {0, 74 * scale})); ImGui::Dummy({0, 6});
                        }
                        {
                            std::array<char, 64> buffer{}; const auto& keyword = std::get<std::string>(state.desired.at("movement.collectKeyword"));
                            std::copy_n(keyword.data(), std::min(keyword.size(), buffer.size() - 1), buffer.data());
                            ImGui::SetNextItemWidth(card.Width() - 74 * scale);
                            if (ImGui::InputTextWithHint("##colsearch", "按名称或 ID 筛选（如 闪光 / 奇波 / 宝箱 / 铁矿）...", buffer.data(), buffer.size())) { state.desired.at("movement.collectKeyword") = std::string(buffer.data()); changed(); }
                            ImGui::SameLine(); if (menu::Button("清除", {64 * scale, 28 * scale}, false)) { state.desired.at("movement.collectKeyword") = std::string(); changed(); }
                        }
                        const auto& collection = snapshot("collection");
                        if (boolean_value(collection, "ready") && collection.contains("items") && collection["items"].is_array()) {
                            std::size_t filtered = 0; int available = 0; bool known = true;
                            const int selected_group = static_cast<int>(Number(state.desired.at("movement.collectGroup")));
                            const auto& keyword = std::get<std::string>(state.desired.at("movement.collectKeyword"));
                            const bool only_available = std::get<bool>(state.desired.at("movement.collectAvailable"));
                            for (const auto& item : collection["items"]) {
                                const int availability = collection_available(item); if (availability < 0) known = false; else available += availability;
                                if (collection_matches(item, selected_group, keyword, only_available)) ++filtered;
                            }
                            if (known) { char summary[192]{}; std::snprintf(summary, sizeof(summary), "全图共 %zu 个点位 · 可收集 %d 个 · 当前筛选 %zu 个（支持热键连续瞬移下一目标）", collection["items"].size(), available, filtered); menu::SmallText(summary, menu::muted); }
                        }
                        if (extensions && ImGui::CollapsingHeader("雷达设置（扩展）")) {
                            number("radar.category", "目标类别（1 蛋 / 2 特殊 / 3 全部）", "%.0f");
                            toggle("radar.autoTp", "传送到最近结果"); action("radar.scan", "雷达扫描", false); action("radar.results", "读取雷达结果", false);
                        }
                    }
                    { menu::Card card("tp_col_list", "收集点列表（按距离排序）"); const auto& collection = snapshot("collection");
                        if (!collection.contains("items") || collection["items"].empty()) {
                            if (collection.value("scanning", false)) menu::SmallText("正在扫描当前地图...");
                            else menu::SmallText(connected ? "暂未扫描到目标，请点击「扫描全图」" : "进入大世界后自动扫描当前地图全部收集点", menu::muted);
                        }
                        else {
                            std::vector<const Json*> filtered;
                            const int group = static_cast<int>(Number(state.desired.at("movement.collectGroup")));
                            const auto& keyword = std::get<std::string>(state.desired.at("movement.collectKeyword"));
                            const bool only_available = std::get<bool>(state.desired.at("movement.collectAvailable"));
                            for (const auto& item : collection["items"]) {
                                if (!collection_matches(item, group, keyword, only_available)) continue;
                                filtered.push_back(&item);
                            }
                            std::stable_sort(filtered.begin(), filtered.end(), [](const Json* a, const Json* b) {
                                auto distance = [](const Json& item) { return item.contains("distance") && item["distance"].is_number() ? item["distance"].get<double>() : std::numeric_limits<double>::infinity(); };
                                return distance(*a) < distance(*b);
                            });
                            if (filtered.empty()) { menu::SmallText("当前筛选条件下没有匹配的点位", menu::muted); }
                            else {
                            ImGui::BeginChild("col_scroll", {0, 320 * scale}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
                            ImGuiListClipper clipper; clipper.Begin(static_cast<int>(filtered.size()), 30 * scale);
                            while (clipper.Step()) for (int row_index = clipper.DisplayStart; row_index < clipper.DisplayEnd; ++row_index) { const auto& item = *filtered[static_cast<std::size_t>(row_index)];
                            ImGui::PushID(item.at("id").dump().c_str());
                            const auto p = ImGui::GetCursorScreenPos(); const float width = std::min(card.Width(), ImGui::GetContentRegionAvail().x);
                            const auto name = item.value("name", std::string()); const int category = static_cast<int>(integer_value(item, "group"));
                            const bool special = category == 5 && name.starts_with("★");
                            constexpr const char* markers[]{"", "[宝箱]", "[探索]", "[采集]", "[奇波蛋]", "[奇波]", "[传送点]", "[特殊]"};
                            constexpr ImU32 marker_colors[]{0xFFCCBCB4u, 0xFF5CCBF8u, 0xFFF5D668u, 0xFF98E076u, 0xFFCA96F6u, 0xFF70B6FFu, 0xFFFFB28Au, 0xFF66A8F8u};
                            const int marker_index = std::clamp(category, 0, 7);
                            menu::SmallText(special ? "[★闪光]" : markers[marker_index], special ? IM_COL32(255, 215, 64, 255) : marker_colors[marker_index]); ImGui::SameLine();
                            const bool dim = boolean_value(item, "completed") || (item.contains("active") && item["active"].is_boolean() && !item["active"].get<bool>()) || boolean_value(item, "visited");
                            ImGui::PushStyleColor(ImGuiCol_Text, special ? IM_COL32(255, 224, 96, 255) : dim ? menu::muted : menu::text); ImGui::TextUnformatted(name.c_str()); ImGui::PopStyleColor();
                            if (boolean_value(item, "completed")) { ImGui::SameLine(); menu::SmallText("已收集", menu::muted); }
                            else if (boolean_value(item, "visited")) { ImGui::SameLine(); menu::SmallText("已传", menu::amber); }
                            if (item.contains("distance") && item["distance"].is_number()) { char distance[40]{}; const double distance_value = item["distance"].get<double>(); std::snprintf(distance, sizeof(distance), distance_value >= 1000 ? "%.2f km" : "%.0f m", distance_value >= 1000 ? distance_value / 1000 : distance_value); ImGui::SameLine(); menu::SmallText(distance, menu::muted); }
                            ImGui::SetCursorScreenPos(menu::Add(p, {width - 62 * scale, 0}));
                            const auto world = integer_value(item, "worldId", integer_value(item, "world_id", integer_value(collection, "worldId", integer_value(collection, "world_id"))));
                            ImGui::BeginDisabled(!connected || !world);
                            if (menu::Button("传送", {56 * scale, 24 * scale})) state.ui_commands.push_back({{"type", "collection"}, {"action", "teleport"}, {"id", item.at("id")}, {"worldId", world}});
                            ImGui::EndDisabled();
                            ImGui::PopID();
                            }
                            ImGui::EndChild();
                            }
                        }
                    }
                } else {
                    { menu::Card card("tp_map", "地图传送");
                        toggle("world.mapTeleportEnabled", "启用地图传送", false); toggle("world.mapTeleportClose", "传送后自动关闭大地图", false);
                        const auto p = ImGui::GetCursorScreenPos(); menu::SmallText("触发快捷键", menu::secondary);
                        ImGui::SetCursorScreenPos(menu::Add(p, {card.Width() - 86 * scale, 0})); binding("world.mapTeleport", false, 86); ImGui::Dummy({0, 4});
                        menu::SmallText("打开游戏大地图，鼠标指向目标位置按快捷键（默认 T）即可瞬移并自动贴地", menu::muted); }
                    { menu::Card card("tp_coord", "坐标传送");
                        const auto p = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 16 * scale) / 3;
                        for (int i = 0; i < 3; ++i) {
                            constexpr const char* ids[]{"movement.teleportX", "movement.teleportY", "movement.teleportZ"};
                            constexpr const char* labels[]{"X %.1f", "Y %.1f", "Z %.1f"};
                            ImGui::SetCursorScreenPos(menu::Add(p, {(width + 8 * scale) * i, 0}));
                            ImGui::PushID(ids[i]); ImGui::SetNextItemWidth(width); float value = static_cast<float>(Number(state.desired.at(ids[i])));
                            if (ImGui::DragFloat("##coordinate", &value, .1f, -20000, 20000, labels[i])) { state.desired.at(ids[i]) = static_cast<double>(value); changed(); }
                            ImGui::PopID();
                        }
                        ImGui::SetCursorScreenPos(menu::Add(p, {0, 40 * scale}));
                        action_button("movement.teleport", "传送", {110 * scale, 32 * scale}); ImGui::SameLine(0, 8 * scale); binding("movement.teleport", false, 86); ImGui::SameLine();
                        ImGui::PushID("movement.readPosition"); ImGui::BeginDisabled(!state.ui_position_valid);
                        if (menu::Button("读取当前位置", {130 * scale, 32 * scale}, false)) {
                            state.desired.at("movement.teleportX") = state.ui_position[0]; state.desired.at("movement.teleportY") = state.ui_position[1]; state.desired.at("movement.teleportZ") = state.ui_position[2]; changed();
                            state.actions.emplace_back("movement.readPosition");
                        }
                        ImGui::EndDisabled(); ImGui::PopID(); ImGui::Dummy({0, 6});
                        toggle("movement.tpSnapGround", "贴地", false); }
                    { menu::Card card("tp_list", "传送点"); const auto& saved = snapshot("teleportPoints");
                        if (!saved.contains("files") || saved["files"].empty()) menu::SmallText("tp 文件夹为空", menu::muted);
                        else for (const auto& file : saved["files"]) {
                            const std::string id = file.value("id", ""); ImGui::PushID(id.c_str());
                            if (file.contains("points") && file["points"].is_array()) for (std::size_t i = 0; i < file["points"].size(); ++i) {
                                const auto& point = file["points"][i]; ImGui::PushID(static_cast<int>(i));
                                const auto p = ImGui::GetCursorScreenPos(); const float width = card.Width();
                                const auto world = integer_value(snapshot("collection"), "world_id", integer_value(snapshot("puzzles"), "worldId"));
                                const auto scene = integer_value(point, "scene"); const bool other_world = world > 0 && scene > 0 && scene != world;
                                std::string name = point.value("name", std::string()); if (name.empty()) name = file.value("name", id);
                                ImGui::PushStyleColor(ImGuiCol_Text, other_world ? menu::muted : menu::text); ImGui::TextUnformatted(name.c_str()); ImGui::PopStyleColor();
                                if (other_world) { ImGui::SameLine(); char scene_text[32]{}; std::snprintf(scene_text, sizeof(scene_text), "图%lld", static_cast<long long>(scene)); menu::SmallText(scene_text, menu::muted); }
                                ImGui::SameLine(); char coordinates[96]{}; std::snprintf(coordinates, sizeof(coordinates), "%.1f, %.1f, %.1f", point.value("x", 0.0), point.value("y", 0.0), point.value("z", 0.0)); menu::SmallText(coordinates, menu::muted);
                                ImGui::SetCursorScreenPos(menu::Add(p, {width - 90 * scale, 0}));
                                ImGui::BeginDisabled(!connected); if (menu::Button("传送", {56 * scale, 24 * scale})) state.ui_commands.push_back({{"type", "teleportPoints"}, {"action", "teleport"}, {"id", id}, {"point", i}}); ImGui::EndDisabled();
                                ImGui::SetCursorScreenPos(menu::Add(p, {width - 34 * scale + 4, 0})); ImGui::BeginDisabled(!file.value("deletable", false));
                                if (menu::Button("×", {26 * scale, 24 * scale}, false)) state.ui_commands.push_back({{"type", "teleportPoints"}, {"action", "delete"}, {"id", id}});
                                ImGui::EndDisabled(); ImGui::SetCursorScreenPos(p); ImGui::Dummy({width, 24 * scale}); ImGui::PopID();
                            }
                            ImGui::PopID();
                        }
                        ImGui::SetNextItemWidth(card.Width() - 216 * scale);
                        ImGui::InputTextWithHint("##name", "名称", state.ui_teleport_name.data(), state.ui_teleport_name.size()); ImGui::SameLine(0, 8 * scale);
                        ImGui::BeginDisabled(!state.ui_position_valid);
                        if (menu::Button("保存当前坐标", {130 * scale, 30 * scale})) state.ui_commands.push_back({{"type", "teleportPoints"}, {"action", "save"}, {"name", state.ui_teleport_name[0] ? state.ui_teleport_name.data() : "未命名"}});
                        ImGui::EndDisabled(); ImGui::SameLine(0, 8 * scale);
                        if (menu::Button("刷新", {70 * scale, 30 * scale}, false)) state.ui_commands.push_back({{"type", "teleportPoints"}, {"action", "refresh"}});
                        ImGui::Dummy({0, 6}); menu::SmallText(".\\tp", menu::muted);
                        if (saved.contains("error") && saved["error"].is_string() && !saved["error"].get_ref<const std::string&>().empty()) menu::SmallText(saved["error"].get_ref<const std::string&>().c_str(), menu::amber);
                    }
                    { menu::Card card("tp_task", "任务传送");
                        const auto p = ImGui::GetCursorScreenPos(); const float button_width = card.Width() > 212 * scale ? card.Width() - 100 * scale : 160 * scale;
                        action_button("tasks.teleport", "瞬移到任务目标", {button_width, 34 * scale}); ImGui::SetCursorScreenPos(menu::Add(p, {button_width + 8 * scale, 0})); binding("tasks.teleport", false, 92);
                        ImGui::SetCursorScreenPos(menu::Add(p, {0, 43 * scale}));
                        if (extensions && ImGui::CollapsingHeader("任务推进（扩展）")) {
                            action("tasks.begin", "推进当前任务目标", false); action("tasks.stop", "停止任务推进", false); action("tasks.findPosition", "查询任务位置", false);
                        }
                    }
                }
                break;
            }
            case 8: {
                { menu::Card card("wd_time", "世界"); toggle("movement.gameSpeed", "游戏速度"); number("movement.gameMultiplier", "倍率", "%.2f x", .1f, 5); rule(4); toggle("battle.monsterPassive", "怪物不主动攻击"); }
                { menu::Card card("wd_quick", "随身面板与星脉恢复");
                    const auto heal_p = ImGui::GetCursorScreenPos();
                    action_button("utility.starHeal", "随身星脉满血 / 复活全队", {card.Width() - 94 * scale, 34 * scale});
                    ImGui::SetCursorScreenPos(menu::Add(heal_p, {card.Width() - 86 * scale, 0})); binding("utility.starHeal", false, 86);
                    ImGui::SetCursorScreenPos(menu::Add(heal_p, {0, 43 * scale})); rule(6);
                    constexpr const char* ids[]{"utility.page.shop", "utility.page.entrust_shop", "utility.page.cook", "utility.page.mail", "utility.page.formation", "utility.page.pet_box", "utility.page.home_center", "utility.page.home_science", "utility.page.quick_product"};
                    constexpr const char* labels[]{"随身商城", "委托商店", "随身烹饪锅", "随身邮箱", "随身编队", "随身奇波箱", "家园中枢", "家园科技台", "快捷制作台"};
                    const auto p = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 16 * scale) / 3;
                    for (int i = 0; i < 9; ++i) { ImGui::SetCursorScreenPos(menu::Add(p, {(width + 8 * scale) * (i % 3), 39 * scale * (i / 3)})); action_button(ids[i], labels[i], {width, 30 * scale}, false); }
                    ImGui::SetCursorScreenPos(menu::Add(p, {0, 117 * scale})); status_text("quickPanels"); }
                { menu::Card card("wd_env", "大世界环境与地图"); toggle("utility.lockTime", "锁定大世界时间");
                    const auto* time_feature = find("utility.timeMinutes");
                    if (time_feature) {
                        ImGui::BeginDisabled(!ready_for(*time_feature));
                        ImGui::Dummy({0, 4});
                        const auto p = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 24 * scale) / 4;
                        constexpr int times[]{360, 720, 1080, 0};
                        constexpr const char* labels[]{"清晨 06:00", "正午 12:00", "黄昏 18:00", "午夜 00:00"};
                        const int minutes = static_cast<int>(Number(state.desired.at("utility.timeMinutes")));
                        for (int i = 0; i < 4; ++i) {
                            ImGui::SetCursorScreenPos(menu::Add(p, {(width + 8 * scale) * i, 0}));
                            const bool selected = minutes == times[i] && std::get<bool>(state.desired.at("utility.lockTime"));
                            if (menu::ChoiceButton(labels[i], {width, 28 * scale}, selected, 6)) {
                                state.desired.at("utility.timeMinutes") = static_cast<double>(times[i]); state.desired.at("utility.lockTime") = true; changed();
                            }
                        }
                        ImGui::Dummy({0, 4});
                        ImGui::PushFont(menu::GetFont(menu::Font::Body)); ImGui::TextUnformatted("时间点"); ImGui::PopFont(); ImGui::Dummy({0, 2});
                        float hours = minutes / 60.0f; char formatted[24]{}; std::snprintf(formatted, sizeof(formatted), "%02d:%02d", minutes / 60, minutes % 60);
                        if (menu::Slider("##time", hours, 0, 23.95f, formatted)) { state.desired.at("utility.timeMinutes") = static_cast<double>(std::clamp(static_cast<int>(hours * 60 + .5f), 0, 1439)); changed(); }
                        ImGui::Dummy({0, 6});
                        ImGui::EndDisabled();
                    }
                    rule(6);
                    action_button("utility.unlockFog", "点亮全图迷雾", {126 * scale, 30 * scale}); ImGui::SameLine();
                    action_button("utility.cycleWeather", "切换天气", {96 * scale, 30 * scale}, false); ImGui::SameLine(0, 6 * scale); binding("utility.cycleWeather", false, 68); ImGui::SameLine();
                    action_button("utility.toggleGizmos", "采集物轮廓", {102 * scale, 30 * scale}, false); ImGui::SameLine(0, 6 * scale); binding("utility.toggleGizmos", false, 68);
                }
                { menu::Card card("wd_fish", "自动钓鱼"); toggle("fishing.enabled", "自动钓鱼（免等待 / 免 QTE 自动连钓）");
                    const auto& fish = snapshot("fishing"); const auto caught = integer_value(fish, "count");
                    if (std::get<bool>(state.desired.at("fishing.enabled")) || caught > 0) {
                        ImGui::Dummy({0, 6});
                        const std::string note = fish.contains("note") && fish["note"].is_string() ? fish["note"].get<std::string>() : std::string();
                        const char* label = "等待进入钓鱼界面"; ImU32 color = menu::secondary;
                        if (note == "hooked") { label = "已挂钩 · 抛竿后自动连钓"; color = menu::purple; }
                        else if (note == "casting") { label = "自动抛竿中"; color = menu::blue; }
                        else if (note == "success") { label = "连钓运行中"; color = menu::green; }
                        else if (note == "no_bait") { label = "鱼饵不足，已自动停止"; color = menu::amber; }
                        else if (note == "bait_mismatch") { label = "当前鱼饵不匹配钓点"; color = menu::amber; }
                        menu::Badge(label, color);
                        if (caught > 0) { char count[64]{}; std::snprintf(count, sizeof(count), "本次已钓 %lld 条", static_cast<long long>(caught)); ImGui::SameLine(); menu::Badge(count, menu::green); }
                    }
                }
                { menu::Card card("wd_explore", "地图探索与一键日常");
                    const auto& explore = snapshot("exploration"); const bool running = boolean_value(explore, "running");
                    const float half = (card.Width() - 8 * scale) * .5f;
                    action_button("rewards.claim", "一键日常与全奖励", {half, 34 * scale}); ImGui::SameLine(0, 8 * scale);
                    ImGui::BeginDisabled(running); action_button("exploration.waypointsOnly", "解锁全部星脉节点", {half, 34 * scale}); ImGui::EndDisabled();
                    ImGui::Dummy({0, 6}); const auto run_p = ImGui::GetCursorScreenPos();
                    action_button(running ? "exploration.stop" : "exploration.start", running ? "停止自动探索" : "当前地图探索全自动毕业", {card.Width() - 94 * scale, 34 * scale});
                    ImGui::SetCursorScreenPos(menu::Add(run_p, {card.Width() - 86 * scale, 0})); binding("exploration.start", false, 86);
                    ImGui::SetCursorScreenPos(menu::Add(run_p, {0, 43 * scale}));
                    bool status_shown = false;
                    const auto& reward_output = state.states.at("rewards.claim").output; const auto separator = reward_output.find('|');
                    int reward_count = -1;
                    if (separator != std::string::npos) { const auto parsed = std::from_chars(reward_output.data(), reward_output.data() + separator, reward_count); if (parsed.ec != std::errc{} || parsed.ptr != reward_output.data() + separator) reward_count = -1; }
                    if (running || reward_count >= 0) ImGui::Dummy({0, 6});
                    if (running) {
                        constexpr const char* phases[]{"准备中", "星脉节点", "宝箱与星瞳", "玩法解密", "领取探索奖励"};
                        const auto phase = std::clamp<std::int64_t>(integer_value(explore, "phase"), 0, 4); menu::Badge(phases[phase], menu::purple);
                        if (explore.contains("done") && explore["done"].is_number() && explore.contains("total") && explore["total"].is_number()) {
                            char progress[96]{}; const auto skipped = integer_value(explore, "skipped");
                            if (skipped > 0) std::snprintf(progress, sizeof(progress), "%lld / %lld（跳过 %lld）", static_cast<long long>(integer_value(explore, "done")), static_cast<long long>(integer_value(explore, "total")), static_cast<long long>(skipped));
                            else std::snprintf(progress, sizeof(progress), "%lld / %lld", static_cast<long long>(integer_value(explore, "done")), static_cast<long long>(integer_value(explore, "total")));
                            ImGui::SameLine(); menu::Badge(progress, menu::amber);
                        }
                        if (explore.contains("targetName") && explore["targetName"].is_string() && !explore["targetName"].get_ref<const std::string&>().empty()) { ImGui::SameLine(); menu::SmallText(explore["targetName"].get_ref<const std::string&>().c_str(), menu::secondary); }
                        status_shown = true;
                    }
                    if (reward_count >= 0) {
                        const int count = reward_count;
                            if (status_shown) ImGui::SameLine();
                            if (!count) menu::Badge("暂无可领奖励", menu::secondary);
                            else { const auto note = reward_output.substr(separator + 1); const auto label = std::string("已领 ") + std::to_string(count) + " 项" + (note.empty() ? "" : " · " + note); menu::Badge(label.c_str(), menu::green); }
                    }
                    rule(6); number("exploration.stepDelay", "每站间隔（防风控）", "%.1f s", .8f, 6);
                    constexpr const char* ids[]{"exploration.waypoints", "exploration.oculus", "exploration.chests", "exploration.puzzles", "exploration.books", "exploration.autoClaim"};
                    constexpr const char* labels[]{"星脉节点", "星瞳", "免费宝箱", "玩法解密", "沿途书籍语音", "完结自动领奖"};
                    const auto p = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 24 * scale) / 3;
                    for (int i = 0; i < 6; ++i) { ImGui::SetCursorScreenPos(menu::Add(p, {(width + 12 * scale) * (i % 3), 34 * scale * (i / 3)})); toggle(ids[i], labels[i], false, width); }
                    ImGui::SetCursorScreenPos(menu::Add(p, {0, 68 * scale})); }
                { menu::Card card("wd_pick", "自动拾取");
                    menu::SmallText("⚠ 警告：自动拾取、跳过剧情等功能都有可能导致毁号，请谨慎使用。", menu::amber);
                    toggle("pickup.enabled", "自动拾取"); number("pickup.range", "拾取范围", "%.0f m", 3, 70); number("pickup.interval", "拾取间隔", "%.2f s");
                    rule(4);
                    {
                        constexpr const char* ids[]{"pickup.chests", "pickup.oculus", "pickup.breakable", "pickup.books"};
                        constexpr const char* labels[]{"自动开宝箱", "自动吸星瞳", "矿石 / 破坏物", "书籍 / 探索语音"};
                        const auto p = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 12 * scale) * .5f;
                        for (int i = 0; i < 4; ++i) { ImGui::SetCursorScreenPos(menu::Add(p, {(width + 12 * scale) * (i % 2), 34 * scale * (i / 2)})); toggle(ids[i], labels[i], false, width); }
                        ImGui::SetCursorScreenPos(menu::Add(p, {0, 68 * scale}));
                    }
                    rule(4);
                    constexpr const char* ids[]{"pickup.material", "pickup.pet", "pickup.currency", "pickup.building", "pickup.egg", "pickup.equipment", "pickup.quest", "pickup.tool"};
                    constexpr const char* labels[]{"材料 / 料理", "奇波", "货币", "家园建筑", "奇波蛋", "装备", "任务道具", "采集道具"};
                    const auto p = ImGui::GetCursorScreenPos(); const float width = (card.Width() - 36 * scale) / 4;
                    for (int i = 0; i < 8; ++i) { ImGui::SetCursorScreenPos(menu::Add(p, {(width + 12 * scale) * (i % 4), 34 * scale * (i / 4)})); toggle(ids[i], labels[i], false, width); }
                    ImGui::SetCursorScreenPos(menu::Add(p, {0, 68 * scale}));
                    if (extensions && ImGui::CollapsingHeader("更多拾取设置（扩展）")) { toggle("pickup.items", "地图采集物", false); number("pickup.maxSends", "每轮交互数", "%.0f"); } }
                { menu::Card card("wd_puzzle", "大世界自动解密");
                    action_button("world.puzzleSolve", "一键解密附近", {126 * scale, 30 * scale}); ImGui::SameLine(0, 6 * scale); binding("world.puzzleSolve", false, 86); ImGui::SameLine();
                    action_button("world.puzzleList", "刷新附近", {88 * scale, 30 * scale}, false); ImGui::SameLine(); action_button("world.puzzleClearAttempts", "重置跳过", {88 * scale, 30 * scale}, false);
                    toggle("world.autoPuzzle", "靠近自动解密"); toggle("world.puzzleClaimRewards", "自动领取满星 / 分档奖励", false);
                    number("world.puzzleRange", "检测范围", "%.0f m", 10, 120); number("world.puzzleDelay", "结算延时（防风控）", "%.1f s", .3f, 5);
                    menu::SmallText("覆盖一笔画/转环/转光束/推箱子/引路仙灵/跑酷等玩法；靠近加载后按热键或自动延时结算", menu::muted);
                    const auto& puzzles = snapshot("puzzles");
                    if (!puzzles.contains("items") || puzzles["items"].empty()) menu::SmallText("进入大世界后自动检测附近已加载的解密玩法", menu::muted);
                    else {
                        const float height = puzzles["items"].size() > 4 ? 150 * scale : (static_cast<float>(puzzles["items"].size()) * 32 + 6) * scale;
                        ImGui::BeginChild("pz_scroll", {0, height}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
                        for (const auto& item : puzzles["items"]) {
                            const auto id = integer_value(item, "id"); ImGui::PushID(static_cast<int>(id));
                            const auto p = ImGui::GetCursorScreenPos(); const float width = std::min(card.Width(), ImGui::GetContentRegionAvail().x);
                            const bool finished = item.value("finished", false), claimed = item.value("rewardsClaimed", false);
                            const bool settling = item.value("settling", false), running = item.value("running", false);
                            const char* status = settling ? "结算中" : finished ? claimed ? "已完成" : "待领奖" : running ? "进行中" : "未开始";
                            const ImU32 color = settling ? menu::amber : finished ? claimed ? menu::muted : menu::green : running ? menu::purple : menu::secondary;
                            const std::string status_label = std::string("[") + status + "]";
                            menu::SmallText(status_label.c_str(), color); ImGui::SameLine();
                            ImGui::PushStyleColor(ImGuiCol_Text, finished && claimed ? menu::muted : menu::text); ImGui::TextUnformatted(item.value("name", std::string()).c_str()); ImGui::PopStyleColor();
                            if (item.contains("distance") && item["distance"].is_number()) { char distance[32]{}; std::snprintf(distance, sizeof(distance), "%.0f m", item["distance"].get<double>()); ImGui::SetCursorScreenPos(menu::Add(p, {width - 196 * scale, 0})); menu::SmallText(distance, menu::muted); }
                            const auto world = integer_value(item, "worldId", integer_value(puzzles, "worldId"));
                            ImGui::SetCursorScreenPos(menu::Add(p, {width - 136 * scale, 0}));
                            ImGui::BeginDisabled(!connected || !world);
                            if (menu::Button("过去", {50 * scale, 24 * scale}, false)) state.ui_commands.push_back({{"type", "puzzle"}, {"action", "teleport"}, {"id", id}, {"worldmapId", integer_value(item, "worldmapId")}, {"worldId", world}});
                            ImGui::EndDisabled();
                            ImGui::SetCursorScreenPos(menu::Add(p, {width - 86 * scale + 4, 0}));
                            ImGui::BeginDisabled(!connected || (finished && claimed));
                            if (menu::Button(finished ? claimed ? "完成" : "领奖" : "解密", {74 * scale, 24 * scale}))
                                state.ui_commands.push_back({{"type", "puzzle"}, {"action", finished ? "claim" : "solve"}, {"id", id}});
                            ImGui::EndDisabled();
                            ImGui::PopID();
                        }
                        ImGui::EndChild();
                    }
                    if (extensions && ImGui::CollapsingHeader("更多解密操作（扩展）")) {
                        action("world.puzzleCancel", "取消待结算解密", false); number("world.puzzleId", "玩法 ID", "%.0f");
                        action("world.puzzleSolveId", "结算指定玩法 ID", false); number("world.puzzleWorldmapId", "地图对象 ID", "%.0f");
                        action("world.puzzleSolveWorldmap", "结算指定地图对象或附近玩法", false); action("world.puzzleClaimNearby", "领取附近奖励", false);
                        action("world.puzzleActivateNearby", "激活附近机关", false);
                    }
                }
                break;
            }
            case 9: {
                { menu::Card card("hm_auto", "家园自动化");
                    toggle("world.homeAutoWater", "家园自动浇水", false); ImGui::Dummy({0, 4}); toggle("world.homeAutoHarvest", "家园自动收获", false); ImGui::Dummy({0, 4});
                    toggle("world.homeAutoReplant", "家园自动播种", false); ImGui::Dummy({0, 4}); toggle("world.homeAutoRanch", "牧场自动拾取", false); ImGui::Dummy({0, 4});
                    toggle("world.homeAutoCollect", "建筑自动收取", false); ImGui::Dummy({0, 4}); toggle("pickup.home", "家园物件拾取", false); rule(8);
                    action_button("world.homeCollectNow", "一键收取全部产出", {152 * scale, 30 * scale}); ImGui::SameLine(); action_button("world.homeFarmNow", "一键播种 / 浇水 / 收获", {168 * scale, 30 * scale}, false);
                    if (extensions && ImGui::CollapsingHeader("更多播种操作（扩展）")) action("home.plantInventory", "用库存最多的种子播种", false); }
                { menu::Card card("hm_timers", "农田与建筑生产倒计时"); const auto& home = snapshot("home");
                    bool farm_shown = false;
                    if (home.contains("farmGrowing") && home["farmGrowing"].is_number() && home.contains("farmNeedsWater") && home["farmNeedsWater"].is_number() && home.contains("farmReady") && home["farmReady"].is_number() && home.contains("farmEmpty") && home["farmEmpty"].is_number()) {
                        char counts[160]{}; std::snprintf(counts, sizeof(counts), "农田：生长 %d · 需水 %d · 可收 %d · 空地 %d",
                            home["farmGrowing"].get<int>(), home["farmNeedsWater"].get<int>(), home["farmReady"].get<int>(), home["farmEmpty"].get<int>()); menu::Badge(counts, home["farmReady"].get<int>() > 0 ? menu::green : menu::cyan); farm_shown = true;
                    }
                    const auto now_unix = menu::UnixNow();
                    if (const auto finish = integer_value(home, "farmNextUnix"); finish > 0) {
                        if (farm_shown) ImGui::SameLine(); const auto label = std::string("最近成熟 ") + menu::Countdown(finish - now_unix); menu::Badge(label.c_str(), menu::purple);
                    }
                    if (home.contains("ranchDrops") && home["ranchDrops"].is_number() && home.contains("eggs") && home["eggs"].is_number() && (home["ranchDrops"].get<int>() > 0 || home["eggs"].get<int>() > 0)) { ImGui::Dummy({0, 6}); char counts[80]{}; std::snprintf(counts, sizeof(counts), "牧场掉落 %d · 奇波蛋 %d", home["ranchDrops"].get<int>(), home["eggs"].get<int>()); menu::Badge(counts, menu::green); }
                    status_text("home");
                    if (home.contains("production") && home["production"].is_array()) {
                        rule(8);
                        if (home["production"].empty()) menu::SmallText("当前没有进行中的工作台 / 建筑生产队列", menu::muted);
                        else {
                        ImGui::BeginChild("##hm_prod_list", {0, 220 * scale}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
                        for (const auto& item : home["production"]) {
                            const auto p = ImGui::GetCursorScreenPos(); const float width = std::min(card.Width(), ImGui::GetContentRegionAvail().x);
                            const auto finish = integer_value(item, "finishUnix");
                            const bool ready = item.value("canReward", false) || (finish > 0 && finish <= now_unix);
                            const std::string label = ready ? "可收取" : finish ? menu::Countdown(finish - now_unix) : "生产中";
                            const float badge_width = menu::TextSize(label, menu::Font::Small).x + 16;
                            ImGui::TextUnformatted(item.value("name", std::string()).c_str());
                            if (integer_value(item, "total") > 0) { char counts[64]{}; std::snprintf(counts, sizeof(counts), "%lld / %lld", static_cast<long long>(integer_value(item, "amount")), static_cast<long long>(integer_value(item, "total"))); ImGui::SameLine(); menu::Badge(counts, menu::secondary); }
                            ImGui::SetCursorScreenPos(menu::Add(p, {width - badge_width, 0})); menu::Badge(label.c_str(), ready ? menu::green : menu::cyan);
                            ImGui::Dummy({0, 4});
                        }
                        ImGui::EndChild();
                        }
                    } else menu::SmallText("进入大世界或家园后自动同步农田与建筑队列", menu::muted);
                }
                break;
            }
            case 10: {
                { menu::Card card("st_ui", "界面"); number("app.uiScale", "界面缩放", "%.2f x"); number("app.uiFill", "窗口大小", "%.2f"); }
                { menu::Card card("st_key", "热键"); hotkey_row("app.menu", "呼出菜单"); hotkey_row("app.master", "全局总开关"); hotkey_row("app.storyFocus", "剧情专注（防卡死）"); }
                { menu::Card card("st_cfg", "配置");
                    save_configuration = menu::Button("保存配置", {130 * scale, 32 * scale});
                    ImGui::SameLine(0, 10 * scale); load_configuration = menu::Button("加载配置", {130 * scale, 32 * scale}, false);
                    if (save_configuration || load_configuration) configuration = state.desired;
                    ImGui::Dummy({0, 6});
                    const auto path_utf8 = state.settings_path.u8string(); menu::SmallText(std::string(path_utf8.begin(), path_utf8.end()).c_str(), menu::muted);
                    if (!state.ui_configuration_status.empty()) menu::SmallText(state.ui_configuration_status.c_str(), menu::cyan); }
                { menu::Card card("st_about", "关于");
                    auto value = [&](const char* label, const char* content, ImU32 color) {
                        const auto p = ImGui::GetCursorScreenPos(); menu::TextAt(p, label, menu::text);
                        menu::TextAt(menu::Add(p, {card.Width() - menu::TextSize(content).x, 2 * scale}), content, color);
                        ImGui::Dummy({card.Width(), 24 * scale}); ImGui::SetCursorScreenPos(menu::Add(p, {0, 24 * scale}));
                    };
                    value("作者", product::author, menu::purple); value("声明", "由 Cabbird Team 开发", menu::green);
                    value("版本号", product::version, menu::text); value("GitHub", product::repository, menu::cyan); }
                break;
            }
            default: state.ui_page = 0; break;
            }
            ImGui::Dummy({0, 10});
            ImGui::EndChild();
        }
        ImGui::End();
        if (hide && state.renderer) { hotkeys::CancelCapture(); state.renderer->SetMenuVisible(false); }
        if (save_configuration || load_configuration) {
            std::string error;
            bool success = false;
            if (save_configuration) {
                for (const auto& feature : state.features) if (feature.at("kind") == "toggle") {
                    const auto id = feature.at("id").get<std::string>();
                    if (state.BindingFor(id, configuration).hold) configuration.at(id) = false;
                }
                success = Settings::Save(state.settings_path, configuration, error);
            } else success = Settings::Load(state.settings_path, configuration, error);
            std::lock_guard lock(state.mutex);
            state.ui_configuration_status = success ? (save_configuration ? "配置已保存" : "配置已加载") : error;
            if (success && load_configuration) {
                for (const auto& feature : state.features) {
                    if (feature.at("kind") == "action") continue;
                    const auto id = feature.at("id").get<std::string>();
                    const auto found = configuration.find(id);
                    if (found == configuration.end() || found->second.index() != state.desired.at(id).index()) continue;
                    auto value = found->second;
                    if (auto* number = std::get_if<double>(&value)) {
                        if (!std::isfinite(*number)) continue;
                        *number = std::clamp(*number, feature.value("min", *number), feature.value("max", *number));
                        if (feature.at("kind") == "integer") *number = std::round(*number);
                    }
                    if (auto* text = std::get_if<std::string>(&value); text && text->size() > 1023) text->resize(1023);
                    state.desired.at(id) = std::move(value);
                }
                for (const auto& feature : state.features) {
                    if (feature.at("kind") != "toggle" && feature.at("kind") != "action") continue;
                    const auto id = feature.at("id").get<std::string>();
                    const auto prefix = "hotkey." + id;
                    for (const auto* suffix : {".vk", ".mod", ".hold"}) {
                        const auto key = prefix + suffix;
                        const auto found = configuration.find(key);
                        if (found != configuration.end() && found->second.index() == state.desired.at(key).index()) state.desired.at(key) = found->second;
                    }
                    const auto vk = Number(state.desired.at(prefix + ".vk")), modifiers = Number(state.desired.at(prefix + ".mod"));
                    if (!std::isfinite(vk) || vk < 0 || vk > 255 || std::floor(vk) != vk ||
                        !std::isfinite(modifiers) || modifiers < 0 || modifiers > 7 || std::floor(modifiers) != modifiers ||
                        !hotkeys::Valid(state.BindingFor(id, state.desired))) {
                        state.desired.at(prefix + ".vk") = 0.0; state.desired.at(prefix + ".mod") = 0.0; state.desired.at(prefix + ".hold") = false;
                    }
                    if (feature.at("kind") == "action") state.desired.at(prefix + ".hold") = false;
                    else if (std::get<bool>(state.desired.at(prefix + ".hold"))) state.desired.at(id) = false;
                }
                if (const auto found = configuration.find("world.selections"); found != configuration.end() && std::holds_alternative<std::string>(found->second)) state.desired.at("world.selections") = found->second;
                if (const auto found = configuration.find("ui.extensions"); found != configuration.end() && std::holds_alternative<bool>(found->second)) state.desired.at("ui.extensions") = found->second;
                state.ui_uid_loaded = false;
                ++state.revision; ++state.intent_revision;
                if (state.renderer) state.renderer->SetMenuBinding(state.BindingFor("app.menu", state.desired));
            }
        }
    } catch (const std::exception& exception) { impl_->Error(exception.what()); }
    catch (...) { impl_->Error("Render callback failed"); }
}
