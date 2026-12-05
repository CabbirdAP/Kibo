#pragma once
#include <imgui.h>
#include <imgui_internal.h>
#include "kibo/menu_glyph_ranges.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace kibo::menu {
// Render-owned resource; created/released together with the ImGui device context.
inline ImTextureID product_icon{};
// Recovered from the original B4C10/B5EC0/B5290/B5BB0 drawing paths.
inline constexpr ImU32 root = IM_COL32(9, 11, 15, 255);
inline constexpr ImU32 panel = IM_COL32(16, 19, 26, 255);
inline constexpr ImU32 card = IM_COL32(23, 27, 37, 255);
inline constexpr ImU32 hover = IM_COL32(30, 35, 47, 255);
inline constexpr ImU32 field = IM_COL32(13, 16, 22, 255);
inline constexpr ImU32 border = IM_COL32(36, 42, 55, 255);
inline constexpr ImU32 separator = IM_COL32(28, 33, 44, 255);
inline constexpr ImU32 purple = IM_COL32(124, 108, 255, 255);
inline constexpr ImU32 purple_wash = IM_COL32(124, 108, 255, 46);
inline constexpr ImU32 purple_dark = IM_COL32(88, 72, 200, 255);
inline constexpr ImU32 cyan = IM_COL32(0, 209, 190, 255);
inline constexpr ImU32 green = IM_COL32(64, 214, 140, 255);
inline constexpr ImU32 amber = IM_COL32(255, 178, 46, 255);
inline constexpr ImU32 red = IM_COL32(255, 92, 118, 255);
inline constexpr ImU32 blue = IM_COL32(86, 160, 255, 255);
inline constexpr ImU32 text = IM_COL32(233, 236, 244, 255);
inline constexpr ImU32 secondary = IM_COL32(138, 147, 168, 255);
inline constexpr ImU32 muted = IM_COL32(92, 100, 120, 255);

enum class Font { Small, Body, Heading, Large };
inline constexpr std::array<float, 4> font_sizes{13, 16, 18, 22};
inline constexpr const char* pages[]{"战斗", "自由移动", "视觉", "皮肤", "角色", "剧情", "捕捉", "传送", "世界", "家园", "设置"};
inline constexpr int icons[]{1, 2, 3, 8, 0, 7, 6, 4, 5, 4, 6};
inline ImVec2 InlineBindingSize(std::string_view id) {
    if (id == "battle.forceOutBattle" || id == "battle.duelWin") return {72, 32};
    if (id == "story.storySkip" || id == "story.storySkipAll" || id == "story.skipGuide" || id == "story.storyUnstuck") return {78, 32};
    if (id == "tasks.rescue") return {78, 30};
    if (id == "movement.collectNext" || id == "world.puzzleSolve") return {86, 30};
    if (id == "movement.teleport") return {86, 32};
    if (id == "tasks.teleport") return {92, 34};
    if (id == "utility.starHeal" || id == "exploration.start") return {86, 34};
    if (id == "utility.cycleWeather" || id == "utility.toggleGizmos") return {68, 30};
    return {86, 26};
}

inline float Scale() { return ImGui::GetIO().FontGlobalScale; }
inline std::int64_t UnixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
inline std::string Countdown(std::int64_t seconds) {
    if (seconds <= 0) return "已完成";
    char countdown[64]{};
    if (seconds >= 3600) std::snprintf(countdown, sizeof(countdown), "%lld:%02lld:%02lld", static_cast<long long>(seconds / 3600),
        static_cast<long long>(seconds % 3600 / 60), static_cast<long long>(seconds % 60));
    else std::snprintf(countdown, sizeof(countdown), "%02lld:%02lld", static_cast<long long>(seconds / 60), static_cast<long long>(seconds % 60));
    return countdown;
}
inline ImVec2 Add(ImVec2 a, ImVec2 b) { return {a.x + b.x, a.y + b.y}; }
inline ImU32 Alpha(ImU32 color, unsigned alpha) { return (color & 0x00ffffffu) | (alpha << 24); }
inline ImU32 Mix(ImU32 from, ImU32 to, float amount) {
    if (amount <= 0) return from;
    if (amount >= 1) return to;
    ImU32 result = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        const int first = static_cast<int>((from >> shift) & 255), last = static_cast<int>((to >> shift) & 255);
        result |= static_cast<ImU32>(first + static_cast<int>(static_cast<float>(last - first) * amount)) << shift;
    }
    return result;
}
inline ImU32 Faded(ImU32 color) {
    return Alpha(color, static_cast<unsigned>(static_cast<float>(color >> 24) * ImGui::GetStyle().Alpha));
}
inline ImFont* GetFont(Font role = Font::Body) {
    auto& fonts = ImGui::GetIO().Fonts->Fonts;
    return fonts.Size >= 4 ? fonts[static_cast<int>(role)] : ImGui::GetFont();
}
inline void TextAt(ImVec2 position, std::string_view value, ImU32 color = text, Font role = Font::Body) {
    ImGui::GetWindowDrawList()->AddText(GetFont(role), font_sizes[static_cast<int>(role)] * Scale(),
        position, Faded(color), value.data(), value.data() + value.size());
}
inline ImVec2 TextSize(std::string_view value, Font role = Font::Body) {
    return GetFont(role)->CalcTextSizeA(font_sizes[static_cast<int>(role)] * Scale(), 100000.0f, 0.0f,
        value.data(), value.data() + value.size());
}
inline void SmallText(const char* value, ImU32 color = secondary) {
    ImGui::PushFont(GetFont(Font::Small));
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextWrapped("%s", value);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}
inline void Badge(const char* value, ImU32 color) {
    const auto p = ImGui::GetCursorScreenPos();
    const auto measured = TextSize(value, Font::Small);
    const ImVec2 extent{measured.x + 16, measured.y + 4};
    auto* d = ImGui::GetWindowDrawList();
    d->AddRectFilled(p, Add(p, extent), Alpha(color, 34), extent.y * .5f);
    d->AddRect(p, Add(p, extent), Alpha(color, 90), extent.y * .5f);
    TextAt(Add(p, {8, 2}), value, color, Font::Small);
    ImGui::Dummy(extent);
}
inline void Notice(const char* value, ImU32 color = red) {
    const float s = Scale();
    const auto p = ImGui::GetCursorScreenPos();
    const float width = ImGui::CalcItemWidth();
    const auto measured = GetFont(Font::Small)->CalcTextSizeA(13 * s, width - 20 * s, width - 20 * s, value);
    const ImVec2 extent{width, measured.y + 14 * s};
    auto* d = ImGui::GetWindowDrawList();
    d->AddRectFilled(p, Add(p, extent), Alpha(color, 28), 6 * s);
    d->AddRect(p, Add(p, extent), Alpha(color, 125), 6 * s, 0, s);
    d->AddText(GetFont(Font::Small), 13 * s, Add(p, {10 * s, 7 * s}), Faded(color), value, nullptr, width - 20 * s);
    ImGui::Dummy(extent);
    ImGui::SetCursorScreenPos(Add(p, {0, extent.y + 8 * s}));
}
inline bool Button(const char* label, ImVec2 size, bool primary = true, ImU32 accent = purple) {
    const bool disabled_primary = primary && (ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, disabled_primary ? hover : primary ? accent : card);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, disabled_primary ? hover : primary ? accent == red ? Alpha(red, 225) : Mix(purple, IM_COL32_WHITE, .14f) : hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, disabled_primary ? hover : primary ? accent == red ? Alpha(red, 190) : purple_dark : field);
    ImGui::PushStyleColor(ImGuiCol_Text, disabled_primary ? muted : primary ? IM_COL32(255, 255, 255, 255) : secondary);
    if (!primary) ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleVar(primary ? 1 : 2);
    ImGui::PopStyleColor(4);
    return clicked;
}
inline bool ChoiceButton(const char* label, ImVec2 size, bool selected, float rounding = 7) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, rounding * Scale());
    ImGui::PushStyleColor(ImGuiCol_Button, selected ? purple : field);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, selected ? purple : hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, purple_dark);
    ImGui::PushStyleColor(ImGuiCol_Text, selected ? IM_COL32_WHITE : text);
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    return clicked;
}

// The byte storage must outlive the atlas (RenderBridge::State owns it).
inline void InstallFonts(void* bytes, int length) {
    if (!bytes || length <= 0) return;
    auto& io = ImGui::GetIO();
    io.Fonts->TexDesiredWidth = 4096;
    for (std::size_t i = 0; i < font_sizes.size(); ++i) {
        ImFontConfig config{};
        config.FontDataOwnedByAtlas = false;
        config.OversampleH = 2;
        config.OversampleV = 1;
        config.PixelSnapH = true;
        config.RasterizerMultiply = 1.06f;
        // 高分辨率下菜单会按比例放大，字图按 2 倍栅格化可在放大后保持清晰（布局尺寸不变）。
        config.RasterizerDensity = 2.0f;
        std::snprintf(config.Name, sizeof(config.Name), "Kibo %gpx", font_sizes[i]);
        auto* font = io.Fonts->AddFontFromMemoryTTF(bytes, length, font_sizes[i], &config,
            original_glyph_ranges);
        if (i == 1 && font) io.FontDefault = font;
    }
}

// Original theme AB240. Named fields avoid depending on the original ImGui ABI.
inline void ApplyStyle() {
    ImGui::StyleColorsDark();
    auto& s = ImGui::GetStyle();
    s.WindowPadding = {0, 0};
    s.WindowRounding = 0;
    s.WindowBorderSize = 0;
    s.ChildRounding = 10;
    s.ChildBorderSize = 1;
    s.PopupRounding = 10;
    s.PopupBorderSize = 1;
    s.FramePadding = {10, 6};
    s.FrameRounding = 7;
    s.FrameBorderSize = 0;
    s.ItemSpacing = {10, 9};
    s.ItemInnerSpacing = {8, 6};
    s.CellPadding = {8, 4};
    s.IndentSpacing = 18;
    s.ScrollbarSize = 10;
    s.ScrollbarRounding = 6;
    s.GrabMinSize = 12;
    s.GrabRounding = 6;
    s.TabRounding = 6;
    s.TabBorderSize = 0;
    s.WindowTitleAlign = {0, .5f};
    s.ButtonTextAlign = {.5f, .5f};
    s.SelectableTextAlign = {0, .5f};
    s.AntiAliasedLines = s.AntiAliasedFill = true;
    auto set = [&](ImGuiCol index, ImU32 color) { s.Colors[index] = ImGui::ColorConvertU32ToFloat4(color); };
    set(ImGuiCol_Text, text); set(ImGuiCol_TextDisabled, muted);
    set(ImGuiCol_WindowBg, root); set(ImGuiCol_ChildBg, 0); set(ImGuiCol_PopupBg, panel);
    set(ImGuiCol_Border, border); set(ImGuiCol_BorderShadow, 0);
    set(ImGuiCol_FrameBg, field); set(ImGuiCol_FrameBgHovered, hover); set(ImGuiCol_FrameBgActive, hover);
    set(ImGuiCol_TitleBg, panel); set(ImGuiCol_TitleBgActive, panel); set(ImGuiCol_TitleBgCollapsed, panel);
    set(ImGuiCol_MenuBarBg, panel); set(ImGuiCol_ScrollbarBg, 0);
    set(ImGuiCol_ScrollbarGrab, IM_COL32(44, 51, 66, 255));
    set(ImGuiCol_ScrollbarGrabHovered, IM_COL32(60, 70, 92, 255)); set(ImGuiCol_ScrollbarGrabActive, purple);
    set(ImGuiCol_CheckMark, purple); set(ImGuiCol_SliderGrab, purple); set(ImGuiCol_SliderGrabActive, cyan);
    set(ImGuiCol_Button, card); set(ImGuiCol_ButtonHovered, hover); set(ImGuiCol_ButtonActive, purple_dark);
    set(ImGuiCol_Header, purple_wash); set(ImGuiCol_HeaderHovered, hover); set(ImGuiCol_HeaderActive, purple_dark);
    set(ImGuiCol_Separator, separator); set(ImGuiCol_SeparatorHovered, IM_COL32(60, 70, 92, 255)); set(ImGuiCol_SeparatorActive, purple);
    set(ImGuiCol_ResizeGrip, 0); set(ImGuiCol_ResizeGripHovered, IM_COL32(60, 70, 92, 255)); set(ImGuiCol_ResizeGripActive, purple);
    set(ImGuiCol_Tab, card); set(ImGuiCol_TabHovered, hover); set(ImGuiCol_TabSelected, purple_dark);
    set(ImGuiCol_TabDimmed, panel); set(ImGuiCol_TabDimmedSelected, hover);
    set(ImGuiCol_PlotLines, cyan); set(ImGuiCol_PlotLinesHovered, purple);
    set(ImGuiCol_PlotHistogram, purple); set(ImGuiCol_PlotHistogramHovered, cyan);
    set(ImGuiCol_TableHeaderBg, card); set(ImGuiCol_TableBorderStrong, border); set(ImGuiCol_TableBorderLight, separator);
    set(ImGuiCol_TableRowBg, 0); set(ImGuiCol_TableRowBgAlt, IM_COL32(255, 255, 255, 5));
    set(ImGuiCol_TextSelectedBg, purple_wash); set(ImGuiCol_DragDropTarget, cyan); set(ImGuiCol_NavHighlight, purple);
}

inline bool PillButton(const char* id, const char* label, ImVec2 size, ImU32 accent = purple, bool selected = false, bool capturing = false) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, size);
    auto* draw = ImGui::GetWindowDrawList();
    const bool hovered = ImGui::IsItemHovered();
    const float radius = size.y * .5f;
    const ImU32 fill = capturing ? Alpha(purple, 30) : selected ? accent : hovered ? hover : field;
    const float pulse = static_cast<float>(std::sin(ImGui::GetTime() * 7.0) * .5 + .5);
    const ImU32 stroke = capturing ? Alpha(purple, static_cast<unsigned>((pulse * .45f + .55f) * 255)) : selected ? accent : border;
    draw->AddRectFilled(p, Add(p, size), Faded(fill), radius);
    draw->AddRect(p, Add(p, size), Faded(stroke), radius);
    const auto label_size = TextSize(label, Font::Small);
    TextAt({p.x + (size.x - label_size.x) * .5f, p.y + (size.y - label_size.y) * .5f}, label,
        capturing ? purple : selected ? IM_COL32_WHITE : hovered ? text : secondary, Font::Small);
    return clicked;
}

inline bool Switch(const char* id, bool& value) {
    const float scale = Scale();
    const auto p = ImGui::GetCursorScreenPos();
    const ImVec2 size{40 * scale, 22 * scale};
    const bool changed = ImGui::InvisibleButton(id, size);
    if (changed) value = !value;
    auto* draw = ImGui::GetWindowDrawList();
    auto* storage = ImGui::GetStateStorage();
    const auto key = ImGui::GetID(id);
    float amount = storage->GetFloat(key, value ? 1.0f : 0.0f);
    amount += (static_cast<float>(value) - amount) * std::min(1.0f, ImGui::GetIO().DeltaTime * 16);
    if (std::abs(amount - static_cast<float>(value)) < .002f) amount = value ? 1.0f : 0.0f;
    storage->SetFloat(key, amount);
    auto color = Mix(IM_COL32(38, 44, 57, 255), purple, amount);
    if (ImGui::IsItemHovered()) color = Mix(color, IM_COL32_WHITE, .08f);
    if (ImGui::IsItemActive()) color = Mix(color, IM_COL32_BLACK, .1f);
    draw->AddRectFilled(p, Add(p, size), Faded(color), 11 * scale);
    if (amount > .05f) draw->AddRect(Add(p, {-scale, -scale}), Add(p, {41 * scale, 23 * scale}),
        Faded(Alpha(purple, static_cast<unsigned>(amount * 70))), 12 * scale, 0, 1.2f);
    draw->AddCircleFilled(Add(p, {(11 + amount * 18) * scale, 11 * scale}), 8 * scale, Faded(IM_COL32_WHITE));
    if (amount > .5f) draw->AddCircleFilled(Add(p, {(11 + amount * 18) * scale, 11 * scale}), 3.6f * scale,
        Faded(Alpha(purple, static_cast<unsigned>((amount - .5f) * 400))));
    return changed;
}

inline bool Slider(const char* id, float& value, float minimum, float maximum, const char* format, bool integer = false) {
    const float scale = Scale();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    char formatted[96]{};
    std::snprintf(formatted, sizeof(formatted), format, value);
    const float width = ImGui::CalcItemWidth();
    const float value_width = TextSize(formatted, Font::Small).x;
    const float track_width = std::max(60 * scale, width - value_width - 10 * scale);
    const float height = std::max(16 * scale, ImGui::GetFontSize());
    auto* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiID item_id = window->GetID(id);
    const ImRect bounds(p, Add(p, {width, height}));
    ImGui::ItemSize(bounds);
    if (!ImGui::ItemAdd(bounds, item_id)) return false;
    bool hovered = false, held = false;
    ImGui::ButtonBehavior(ImRect(p, Add(p, {track_width, height})), item_id, &hovered, &held);
    bool changed = false;
    if (held && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const float fraction = std::clamp((ImGui::GetIO().MousePos.x - p.x) / track_width, 0.0f, 1.0f);
        const float next = minimum + fraction * (maximum - minimum);
        const float rounded = integer ? std::round(next) : next;
        changed = value != rounded;
        value = rounded;
    }
    if (ImGui::IsItemFocused()) {
        const float step = integer ? 1.0f : (maximum - minimum) / 100.0f;
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) { value = std::max(minimum, value - step); changed = true; }
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) { value = std::min(maximum, value + step); changed = true; }
    }
    const float amount = maximum > minimum ? std::clamp((value - minimum) / (maximum - minimum), 0.0f, 1.0f) : 0;
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(Add(p, {0, 4 * scale}), Add(p, {track_width, 10 * scale}), Faded(IM_COL32(44, 51, 66, 255)), 3 * scale);
    draw->AddRectFilled(Add(p, {0, 4 * scale}), Add(p, {track_width * amount, 10 * scale}), Faded(purple), 3 * scale);
    const float radius = (hovered || held ? 8.0f : 6.5f) * scale;
    const auto center = Add(p, {track_width * amount, 7 * scale});
    draw->AddCircleFilled(center, radius + 2 * scale, Faded(Alpha(purple, 60)));
    draw->AddCircleFilled(center, radius, Faded(IM_COL32_WHITE));
    draw->AddCircleFilled(center, radius - 2.5f * scale, Faded(purple));
    std::snprintf(formatted, sizeof(formatted), format, value);
    TextAt(Add(p, {width - value_width, .5f * scale}), formatted, secondary, Font::Small);
    if (changed) ImGui::MarkItemEdited(item_id);
    return changed;
}

// Original B72D0/B74F0 use an auto-height group and paint the card behind it.
class Card final {
public:
    explicit Card(const char* id, const char* title = nullptr, const char* subtitle = nullptr)
        : start_(ImGui::GetCursorScreenPos()), width_(ImGui::GetContentRegionAvail().x), draw_(ImGui::GetWindowDrawList()) {
        ImGui::PushID(id);
        splitter_.Split(draw_, 2);
        splitter_.SetCurrentChannel(draw_, 1);
        ImGui::SetCursorScreenPos(Add(start_, {18 * Scale(), 16 * Scale()}));
        ImGui::BeginGroup();
        ImGui::PushItemWidth(width_ - 36 * Scale());
        if (title && *title) {
            ImGui::PushFont(GetFont(Font::Heading));
            ImGui::TextUnformatted(title);
            ImGui::PopFont();
        }
        if (subtitle && *subtitle) SmallText(subtitle, muted);
        ImGui::Dummy({0, 4 * Scale()});
    }
    ~Card() {
        ImGui::PopItemWidth();
        ImGui::EndGroup();
        const float height = ImGui::GetItemRectMax().y - start_.y + 16 * Scale();
        splitter_.SetCurrentChannel(draw_, 0);
        for (int i = 4; i >= 1; --i) {
            const float margin = static_cast<float>(i) * 1.6f;
            draw_->AddRectFilled(Add(start_, {-margin, 1 - margin}),
                Add(start_, {width_ + margin, height + margin + 1}), IM_COL32(0, 0, 0, 8), 10 * Scale() + margin);
        }
        draw_->AddRectFilled(start_, Add(start_, {width_, height}), Faded(card), 10 * Scale());
        draw_->AddRectFilledMultiColor(Add(start_, {10 * Scale(), 0}), Add(start_, {width_ - 10 * Scale(), 1}),
            IM_COL32(255, 255, 255, 14), IM_COL32(255, 255, 255, 14), IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 0));
        draw_->AddRect(start_, Add(start_, {width_, height}), Faded(border), 10 * Scale());
        splitter_.Merge(draw_);
        ImGui::SetCursorScreenPos(start_);
        ImGui::Dummy({width_, height});
        ImGui::SetCursorScreenPos(Add(start_, {0, height + 12 * Scale()}));
        ImGui::PopID();
    }
    Card(const Card&) = delete;
    Card& operator=(const Card&) = delete;
    float Width() const { return width_ - 36 * Scale(); }
private:
    ImVec2 start_;
    float width_;
    ImDrawList* draw_;
    ImDrawListSplitter splitter_;
};

// Native vector primitives from B7830; the original has no cases for icons 9/10.
inline void Icon(int icon, ImVec2 center, ImU32 color) {
    auto* d = ImGui::GetWindowDrawList();
    const float s = 1.0f; // Original B7830 scales the center, not the icon geometry.
    auto p = [&](float x, float y) { return Add(center, {x * s, y * s}); };
    auto line = [&](float x1, float y1, float x2, float y2, float w = 1.5f) { d->AddLine(p(x1, y1), p(x2, y2), color, w * s); };
    switch (icon) {
    case 0:
        d->AddRectFilled(p(-6.2f, -6.2f), p(-1.6f, -1.6f), color, 1.6f * s);
        d->AddRectFilled(p(1.6f, -6.2f), p(6.2f, -1.6f), color, 1.6f * s);
        d->AddRectFilled(p(-6.2f, 1.6f), p(-1.6f, 6.2f), color, 1.6f * s);
        d->AddRectFilled(p(1.6f, 1.6f), p(6.2f, 6.2f), color, 1.6f * s); break;
    case 1:
        d->AddQuadFilled(p(0, -6.2f), p(5, 0), p(0, 6.2f), p(-5, 0), color);
        d->AddLine(p(0, -4), p(0, 4), IM_COL32(16, 19, 26, 200), 1.4f * s); break;
    case 2:
        d->AddTriangleFilled(p(0, -6.4f), p(5.8f, 2.2f), p(-5.8f, 2.2f), color);
        d->AddRectFilled(p(-2, 1), p(2, 6.4f), color, s); break;
    case 3:
        d->PathArcTo(p(-3.4f, 0), 5.6f * s, -1.15f, 1.15f, 12);
        d->PathArcTo(p(3.4f, 0), 5.6f * s, 1.99159014f, 4.29159021f, 12);
        d->PathStroke(color, ImDrawFlags_Closed, 1.4f * s);
        d->AddCircleFilled(center, 2.4f * s, color); break;
    case 4:
        d->AddCircle(center, 6 * s, color, 20, 1.5f * s);
        d->AddCircleFilled(center, 2.1f * s, color); break;
    case 5:
        d->AddCircle(center, 6 * s, color, 20, 1.5f * s);
        line(-6, 0, 6, 0, 1.2f); line(0, -6, 0, 6, 1); break;
    case 6:
        d->AddCircle(center, 3.6f * s, color, 14, 1.5f * s);
        for (int i = 0; i < 6; ++i) {
            const float a = static_cast<float>(i) * 3.14159265f / 3;
            line(std::cos(a) * 5.2f, std::sin(a) * 5.2f, std::cos(a) * 7.2f, std::sin(a) * 7.2f, 1.8f);
        }
        break;
    case 7:
        d->AddRect(p(-6.2f, -5.4f), p(6.2f, 5.4f), color, 1.5f * s, 0, 1.4f * s);
        line(0, -5.4f, 0, 5.4f, 1.2f);
        line(-4.2f, -2.2f, -1.6f, -2.2f, 1); line(-4.2f, .8f, -1.6f, .8f, 1);
        line(1.6f, -2.2f, 4.2f, -2.2f, 1); line(1.6f, .8f, 4.2f, .8f, 1); break;
    case 8:
        d->AddQuadFilled(p(0, -6.8f), p(2, 0), p(0, 6.8f), p(-2, 0), color);
        d->AddQuadFilled(p(-6.8f, 0), p(0, -2), p(6.8f, 0), p(0, 2), color); break;
    default: break;
    }
}

inline bool Navigation(int index, int selected, ImVec2 position, float width) {
    const float s = Scale();
    ImGui::SetCursorScreenPos(position);
    ImGui::PushID(index);
    const bool clicked = ImGui::InvisibleButton("##navigation", {width, 40 * s});
    auto* d = ImGui::GetWindowDrawList();
    if (index == selected) {
        d->AddRectFilled(position, Add(position, {width, 40 * s}), purple_wash, 8 * s);
        d->AddRectFilled(Add(position, {0, 11 * s}), Add(position, {3 * s, 29 * s}), purple, 1.5f * s);
    } else if (ImGui::IsItemHovered()) d->AddRectFilled(position, Add(position, {width, 40 * s}), IM_COL32(255, 255, 255, 7), 8 * s);
    Icon(icons[index], Add(position, {24 * s, 20 * s}), index == selected ? purple : muted);
    TextAt(Add(position, {44 * s, 12 * s}), pages[index], index == selected ? text : secondary);
    ImGui::PopID();
    return clicked;
}
}
