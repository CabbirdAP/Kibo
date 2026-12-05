#include "kibo/features/catch.hpp"
#include "kibo/menu_input_guard.hpp"
#include "kibo/features/movement.hpp"
#include "kibo/features/world_map.hpp"
#include "kibo/game_snapshot.hpp"
#include "kibo/il2cpp.hpp"
#include "kibo/lua_bridge.hpp"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace kibo::capture {
namespace {
using Json = nlohmann::json;

constexpr ULONGLONG kTickInterval = 200;      // 状态机节拍
constexpr ULONGLONG kGotoTimeout = 9000;      // 一次贴地传送的等待上限
constexpr double kArriveRadius = 6.0;   // 与 Lua 侧 ARRIVE_RADIUS 一致，避免落在 6~8m 又补跳一次
constexpr std::size_t kMaxTargets = 40;
constexpr std::size_t kMaxNameBytes = 64;

struct State {
    Il2cpp* api{};
    LuaBridge* lua{};

    bool initialized{};
    bool bound{};
    std::string init_error;

    bool enabled{};
    int mode{};                    // 0 = 附近，1 = 指定奇波全图
    double radius{35.0};
    int dex_limit{5};   // 固定 5：图鉴未满模式下每物种最多抓 5 只
    int wait_seconds{12};
    bool weaken_boss{true};
    double hp_percent{15.0};
    bool allow_unknown{true};
    int ball_override{};   // >0 时强制使用该星结道具 ID，0 = 自动
    double tp_delay{1.5};  // 瞬移后等待 / 两次瞬移的最小间隔（秒）
    double cap_delay{3.0}; // 两次捕捉之间的间隔（秒）
    bool map_unfilled{false};        // 指定全图也抓图鉴未满的其它奇波
    bool require_catchable{false};   // 提交前用 CanMonsterBeCatch 预检
    bool mute_toasts{true};          // 屏蔽全部游戏提示弹窗
    bool kill_others{false};         // 指定全图：秒杀非目标/图鉴满/非特殊个体
    bool kill_skip_unfilled{true};
    bool skip_special{false};     // 特殊个体只记录，不抓不杀
    int special_mask{0};          // 位掩码：1异色 2闪光 3闪光异色 4星彩 5闪光星彩（0=全部）
    int kill_hits{3};             // 每次 tick 的秒杀命中次数
    double kill_radius{20.0};     // 批量秒杀半径
    bool auto_enter{false};          // 登录页自动进入游戏
    bool point_once{true};           // 到达点位即标记已访问
    bool skip_boss{true};            // BOSS 一律不抓
    bool skip_air{false};            // 跳过高度差过大的空中奇波
    bool kill_non_special{false};    // 秒杀指定奇波里的非特殊个体
    bool kill_dex_full{false};       // 秒杀图鉴已满的奇物
    std::string balls_allowed;  // 允许使用的星结卡 ID（逗号分隔，空 = 全部）

    std::vector<std::string> targets;
    std::string targets_text;
    std::uint64_t targets_revision{};
    // 来自既有全图扫描（game_snapshot）的奇波点位，作为传送目标队列。
    std::string points_text;
    std::size_t point_count{};
    ULONGLONG next_points{};
    std::string points_error;
    ULONGLONG points_at{};
    std::size_t point_total{};
    std::size_t point_group{};
    int world_id{};
    // 游戏把上次使用的星结卡写进 PlayerPrefs（注册表）；GetCurrentCatchBallId 返回 0 时用它兜底。
    int registry_ball{};
    ULONGLONG registry_ball_at{};
    // 点位为空时自动补扫一次全图（等价于点一下“扫描全图”），每个世界冷却 30 秒。
    int auto_scan_world{-1};
    ULONGLONG next_auto_scan{};

    std::string phase{"idle"};
    std::string status;
    std::string error;

    ULONGLONG next_tick{};
    ULONGLONG next_retry{};
    ULONGLONG next_enter{};
    int enter_attempts{};
    int slow_ticks{};
    ULONGLONG pending_since{};
    bool goto_pending{};
    bool arrived{};
    double goto_x{}, goto_y{}, goto_z{};
    ULONGLONG goto_deadline{};

    std::string snapshot{R"({"ready":false})"};
    ULONGLONG snapshot_at{};
    std::string lua_error;

    std::map<std::string, std::string> reasons;
};

// 手工映射的镜像不注册 atexit：全局状态故意不析构，避免进程退出时碰到已销毁的托管元数据。
State* g_state{};

[[noreturn]] void Fail(std::string message) { throw std::runtime_error(std::move(message)); }
void Require(bool ok, std::string message) { if (!ok) Fail(std::move(message)); }

State& S() {
    if (!g_state) g_state = new State;
    return *g_state;
}

std::string Trim(std::string_view text) {
    std::size_t begin{};
    std::size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r')) ++begin;
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) --end;
    return std::string(text.substr(begin, end - begin));
}

std::string Quote(std::string_view value) {
    std::string out{"\""};
    for (const unsigned char byte : value) {
        if (byte == '"' || byte == '\\') { out += '\\'; out += static_cast<char>(byte); }
        else if (byte == '\n') { out += "\\n"; }
        else if (byte == '\r') { out += "\\r"; }
        else if (byte == '\t') { out += "\\t"; }
        else if (byte < 32 || byte == 127) { out += ' '; }
        else out += static_cast<char>(byte);
    }
    out += '"';
    return out;
}

void RefreshTargetsText() {
    auto& self = S();
    std::string text;
    for (const auto& name : self.targets) {
        if (!text.empty()) text += '\n';
        text += name;
    }
    self.targets_text = std::move(text);
}

bool Evaluate(std::string_view source, std::string& result) {
    auto& self = S();
    if (!self.lua) { self.lua_error = "Lua 桥未就绪"; return false; }
    std::string error;
    if (!self.lua->Evaluate(source, result, error)) {
        self.lua_error = error.empty() ? "Lua 调用失败" : error;
        return false;
    }
    self.lua_error.clear();
    return true;
}

bool ParseDirective(const std::string& directive, double& x, double& y, double& z) {
    // goto|x|y|z
    std::array<double, 3> values{};
    auto remaining = std::string_view(directive).substr(5);
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto delimiter = remaining.find('|');
        const auto part = remaining.substr(0, delimiter);
        const auto parsed = std::from_chars(part.data(), part.data() + part.size(), values[i]);
        if (parsed.ec != std::errc{} || parsed.ptr != part.data() + part.size() || !std::isfinite(values[i])) return false;
        if (i + 1 < values.size()) {
            if (delimiter == std::string_view::npos) return false;
            remaining.remove_prefix(delimiter + 1);
        }
    }
    x = values[0];
    y = values[1];
    z = values[2];
    return true;
}

void SetStatus(std::string text) { S().status = std::move(text); }

void RememberError(std::string text) {
    auto& self = S();
    self.error = std::move(text);
    self.next_retry = GetTickCount64() + 1000;
}

// 供 Apply/Set 使用：任何没见过的 key 都拒绝，避免菜单与后端静默错位。
bool Known(std::string_view key) {
    static constexpr std::array<std::string_view, 30> keys{
        "enabled", "nearMode", "mapMode", "dexMode", "radius", "dexLimit",
        "waitSeconds", "weakenBoss", "hpPercent", "allowUnknown", "targets", "ball",
        "tpDelay", "capDelay", "skipAir", "balls", "autoEnter", "skipBoss", "pointOnce", "killNonSpecial", "killDexFull", "mapUnfilled", "requireCatchable", "muteToasts", "killOthers", "killSkipUnfilled", "skipSpecial", "specialMask", "killHits", "killRadius"};
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

bool Goto(double x, double y, double z, std::string& error) {
    auto& self = S();
    if (!world_map::Available("groundTeleport")) {
        error = world_map::Reason("groundTeleport");
        if (error.empty()) error = "贴地传送不可用";
        return false;
    }
    if (world_map::Pending()) { error.clear(); return false; }
    // 单次传送，参数与大世界收集页一致；不再做“采样失败再回退”的二次下发，
    // 那会在 Pending 状态下重复请求，可能把主线程卡住。
    if (!world_map::GroundTeleport(x, y, z, true, 200, error)) return false;
    self.goto_pending = true;
    self.arrived = false;
    self.goto_x = x;
    self.goto_y = y;
    self.goto_z = z;
    self.goto_deadline = GetTickCount64() + kGotoTimeout;
    return true;
}

void PollArrival() {
    auto& self = S();
    if (!self.goto_pending) return;
    double x{}, y{}, z{};
    std::string error;
    const bool known = movement::GetPosition(x, y, z, error);
    if (known) {
        const double dx = x - self.goto_x, dz = z - self.goto_z;
        const double dy = y - self.goto_y;
        if (std::sqrt(dx * dx + dz * dz) <= kArriveRadius && std::fabs(dy) <= 80.0) {
            self.goto_pending = false;
            self.arrived = true;
            SetStatus("已到达目标点");
            return;
        }
    }
    if (GetTickCount64() >= self.goto_deadline) {
        // 超时不重试：交给脚本重新评估（全图模式会把这个点标记为已访问）。
        self.goto_pending = false;
        self.arrived = true;
        SetStatus("传送等待超时，重新评估目标");
    }
}

int RegistryBallId() {
    auto& self = S();
    const auto now = GetTickCount64();
    if (self.registry_ball_at && now < self.registry_ball_at) return self.registry_ball;
    self.registry_ball_at = now + 30000;
    int plain = 0, realtime = 0;
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\manjuu\\AzurPromilia", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t name[512]{};
        DWORD index = 0, type = 0, data = 0, size = 0, length = 0;
        while (true) {
            length = static_cast<DWORD>(std::size(name));
            size = sizeof(data);
            const auto status = RegEnumValueW(key, index++, name, &length, nullptr, &type,
                reinterpret_cast<LPBYTE>(&data), &size);
            if (status == ERROR_NO_MORE_ITEMS) break;
            if (status != ERROR_SUCCESS || type != REG_DWORD) continue;
            const std::wstring_view view{name, length};
            if (view.find(L"LastUsedRealTimePetCatchBallId") != std::wstring_view::npos) realtime = static_cast<int>(data);
            else if (view.find(L"LastUsedPetCatchBallId") != std::wstring_view::npos) plain = static_cast<int>(data);
        }
        RegCloseKey(key);
    }
    self.registry_ball = plain > 0 ? plain : realtime;
    return self.registry_ball;
}

void RefreshPoints(ULONGLONG interval) {
    auto& self = S();
    if (!self.api || !self.lua || !self.api->IsGameThread()) return;
    const auto now = GetTickCount64();
    if (now < self.next_points) return;
    self.next_points = now + interval;
    try {
        const auto snapshot = game_snapshot::Capture(*self.api, *self.lua, true);
        std::string text;
        std::size_t rows = 0, group_items = 0, total_items = 0;
        std::string collection_error;
        bool collection_ready = false;
        const auto collection = snapshot.find("collection");
        if (collection != snapshot.end() && collection->is_object()) {
            collection_ready = collection->value("ready", false);
            if (!collection_ready) collection_error = collection->value("error", std::string());
            const auto items = collection->find("items");
            if (items != collection->end() && items->is_array()) {
                total_items = items->size();
                // 先数一遍 group 5 的总数：点位是“按距离排序”的，只取前 N 个会永远
                // 局限在玩家附近。这里按步长抽样，让队列覆盖整张地图。
                std::size_t groupTotal = 0;
                for (const auto& item : *items)
                    if (item.is_object() && item.value("group", 0) == 5) ++groupTotal;
                const std::size_t stride = groupTotal > 600 ? (groupTotal + 599) / 600 : 1;
                std::size_t groupSeen = 0;
                for (const auto& item : *items) {
                    if (!item.is_object()) continue;
                    if (item.value("group", 0) != 5) continue;      // 5 = 奇波 / 强敌 / 栖息区 / 刷新点
                    ++group_items;
                    if (stride > 1 && (groupSeen++ % stride) != 0) continue;
                    if (rows >= 600) continue;
                    auto name = item.value("name", std::string());
                    if (name.empty()) continue;
                    const auto id = item.value("id", 0);
                    const auto x = item.value("x", 0.0), y = item.value("y", 0.0), z = item.value("z", 0.0);
                    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
                    std::replace_if(name.begin(), name.end(),
                        [](char c) { return c == '|' || c == '\n' || c == '\r'; }, ' ');
                    auto source = item.value("source", std::string());
                    std::replace_if(source.begin(), source.end(),
                        [](char c) { return c == '|' || c == '\n' || c == '\r'; }, ' ');
                    char line[384]{};
                    std::snprintf(line, sizeof(line), "%s|%.2f|%.2f|%.2f|%d|%s\n",
                        name.c_str(), x, y, z, id, source.c_str());
                    text += line;
                    ++rows;
                }
            }
        }
        int world{};
        std::string world_error;
        if (game_snapshot::CurrentWorldId(*self.api, world, world_error) && world > 0) {
            if (self.world_id && world != self.world_id) { self.next_points = 0; self.next_tick = GetTickCount64() + 3000; }   // 换图后立刻重扫下一轮
            self.world_id = world;
        }
        self.points_text = std::move(text);
        self.point_group = group_items;
        self.point_count = rows;
        self.points_at = now;
        self.point_total = total_items;
        // 把“为什么是 0”说清楚：未就绪 / 本图无点位 / 有结果但缺奇波分组或坐标。
        if (!collection_ready) {
            self.points_error = collection_error.empty() ? "全图扫描未就绪（场景地图尚未完成加载）"
                                                         : ("全图扫描未就绪：" + collection_error);
        } else if (rows == 0) {
            if (total_items == 0) self.points_error = "本图扫描结果为空（该场景没有可扫描对象）";
            else if (group_items == 0) self.points_error = "扫描到 " + std::to_string(total_items) + " 个对象，但其中没有奇波分组";
            else self.points_error = "奇波分组有 " + std::to_string(group_items) + " 条，但缺少有效坐标或名称";
        } else {
            self.points_error.clear();
        }
    } catch (const std::exception& exception) {
        self.points_error = exception.what();
    } catch (...) {
        self.points_error = "全图扫描异常";
    }
}

std::string BuildTickSource() {
    auto& self = S();
    const auto targets = Quote(self.targets_text);
    const auto points = Quote(self.points_text);
    char head[320]{};
    std::snprintf(head, sizeof(head),
        "return __kibo_capture.tick(%d,%.1f,%d,%d,%s,%.1f,%s,%s,",
        self.mode, self.radius, self.dex_limit, self.wait_seconds,
        self.weaken_boss ? "true" : "false", self.hp_percent,
        self.allow_unknown ? "true" : "false",
        self.arrived ? "true" : "false");
    return std::string(head) + targets + "," + points + "," + std::to_string(RegistryBallId()) + "," +
        std::to_string(self.ball_override) + "," + std::to_string(self.world_id) + "," +
        std::to_string(self.tp_delay) + "," + std::to_string(self.cap_delay) + "," +
        (self.skip_air ? "true" : "false") + "," + Quote(self.balls_allowed) + "," +
        (self.skip_boss ? "true" : "false") + "," + (self.point_once ? "true" : "false") + "," +
        (self.kill_non_special ? "true" : "false") + "," + (self.kill_dex_full ? "true" : "false") + "," + (self.map_unfilled ? "true" : "false") + "," + (self.require_catchable ? "true" : "false") + "," + (self.mute_toasts ? "true" : "false") + "," + (self.kill_others ? "true" : "false") + "," + (self.kill_skip_unfilled ? "true" : "false") + "," +
        (self.skip_special ? "true" : "false") + "," + std::to_string(self.special_mask) + "," +
        std::to_string(self.kill_hits) + "," + std::to_string(self.kill_radius) + ")";
}
}   // namespace

bool Initialize(Il2cpp& api, LuaBridge& lua, std::string& error) {
    error.clear();
    auto& self = S();
    if (self.initialized && (self.api != &api || self.lua != &lua)) {
        error = "更换运行时时请先停止捕捉";
        return false;
    }
    if (!api.IsGameThread()) { error = "捕捉初始化必须在 Unity 游戏线程"; return false; }
    self.api = &api;
    self.lua = &lua;
    try {
        std::string ready;
        if (!lua.Evaluate("return type(rawget(_G,'__kibo_capture'))", ready, error)) return false;
        Require(ready == "table", "__kibo_capture 模块未加载（具体 Lua 异常见 kibo.log）");
        self.reasons.clear();
        for (const auto key : {"enabled", "nearMode", "mapMode", "dexMode", "radius", "dexLimit",
                               "waitSeconds", "weakenBoss", "hpPercent", "allowUnknown", "targets", "ball",
                               "tpDelay", "capDelay", "skipAir", "balls", "autoEnter", "skipBoss", "pointOnce", "killNonSpecial", "killDexFull", "mapUnfilled", "requireCatchable", "muteToasts", "killOthers", "killSkipUnfilled", "skipSpecial", "specialMask", "killHits", "killRadius"}) {
            self.reasons[key] = "";
        }
        if (!world_map::Available("groundTeleport")) self.reasons["enabled"] = world_map::Reason("groundTeleport");
        self.bound = true;
        self.initialized = true;
        self.init_error.clear();
        return true;
    } catch (const std::exception& exception) {
        self.init_error = exception.what();
        error = self.init_error;
        return false;
    }
}

bool Set(std::string_view key, double value, std::string& error) {
    error.clear();
    auto& self = S();
    try {
        Require(self.initialized, "捕捉尚未初始化");
        Require(std::isfinite(value), "捕捉参数必须是有限数值");
        Require(Known(key) || key == "scan" || key == "reset", "未知的捕捉设置项");
        const bool disable = value == 0 && (key == "enabled" || key == "nearMode" || key == "mapMode");
        if (!disable) Require(Available(key), Reason(key));
        const bool on = value != 0;
        if (key == "enabled") {
            self.enabled = on;
            self.next_tick = 0;
            self.arrived = false;
            if (!on) {
                std::string ignored;
                Evaluate("return __kibo_capture.stop()", ignored);
                // 关闭时取消任何在途贴地传送，避免 PlayerToOutStuck 抑制残留导致角色失控。
                std::string cancel_error;
                world_map::CancelTransfer(cancel_error);
                self.phase = "idle";
                self.status.clear();
            }
        } else if (key == "nearMode") {
            if (on) self.mode = 0;
        } else if (key == "mapMode") {
            if (on) self.mode = 1;
        } else if (key == "dexMode") {
            if (on) self.mode = 2;
        } else if (key == "ball") self.ball_override = static_cast<int>(std::clamp(value, 0.0, 99999999.0));
        else if (key == "tpDelay") self.tp_delay = std::clamp(value, 0.0, 15.0);
        else if (key == "capDelay") self.cap_delay = std::clamp(value, 0.0, 60.0);
        else if (key == "skipAir") self.skip_air = on;
        else if (key == "autoEnter") self.auto_enter = on;
        else if (key == "skipBoss") self.skip_boss = on;
        else if (key == "pointOnce") self.point_once = on;
        else if (key == "killNonSpecial") self.kill_non_special = on;
        else if (key == "killDexFull") self.kill_dex_full = on;
        else if (key == "mapUnfilled") self.map_unfilled = on;
        else if (key == "requireCatchable") self.require_catchable = on;
        else if (key == "muteToasts") self.mute_toasts = on;
        else if (key == "killOthers") self.kill_others = on;
        else if (key == "killSkipUnfilled") self.kill_skip_unfilled = on;
        else if (key == "skipSpecial") self.skip_special = on;
        else if (key == "specialMask") self.special_mask = static_cast<int>(std::clamp(value, 0.0, 63.0));
        else if (key == "killHits") self.kill_hits = static_cast<int>(std::clamp(value, 1.0, 10.0));
        else if (key == "killRadius") self.kill_radius = std::clamp(value, 5.0, 60.0);
        else if (key == "radius") self.radius = std::clamp(value, 5.0, 120.0);
        else if (key == "waitSeconds") self.wait_seconds = static_cast<int>(std::clamp(value, 1.0, 30.0));
        else if (key == "weakenBoss") self.weaken_boss = on;
        else if (key == "hpPercent") self.hp_percent = std::clamp(value, 5.0, 60.0);
        else if (key == "allowUnknown") self.allow_unknown = on;
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
}

bool SetText(std::string_view key, std::string_view value, std::string& error) {
    error.clear();
    auto& self = S();
    try {
        Require(self.initialized, "捕捉尚未初始化");
        if (key != "targets" && key != "balls") { error = "未知的捕捉文本设置项"; return false; }
        if (key == "balls") {
            self.balls_allowed = Trim(value);
            if (self.balls_allowed.size() > 200) self.balls_allowed.resize(200);
            self.next_tick = 0;
            return true;
        }
        std::vector<std::string> names;
        std::size_t offset = 0;
        std::size_t total = 0;
        while (offset <= value.size()) {
            const auto line_end = value.find('\n', offset);
            const auto line = Trim(value.substr(offset, line_end == std::string_view::npos ? value.size() - offset : line_end - offset));
            if (!line.empty()) {
                auto name = line;
                if (name.size() > kMaxNameBytes) name.resize(kMaxNameBytes);
                // 配置里的字符串在加载时会被截断到 1023 字节，这里留出余量避免半截名字。
                if (total + name.size() + 1 > 900) break;
                if (std::find(names.begin(), names.end(), name) == names.end() && names.size() < kMaxTargets) {
                    total += name.size() + 1;
                    names.push_back(name);
                }
            }
            if (line_end == std::string_view::npos) break;
            offset = line_end + 1;
        }
        self.targets = std::move(names);
        RefreshTargetsText();
        self.next_tick = 0;
        self.next_points = 0;
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
}

bool UiCommand(std::string_view action, std::string_view name, std::string& error) {
    error.clear();
    auto& self = S();
    try {
        Require(self.initialized, "捕捉尚未初始化");
        if (action == "addTarget") {
            auto trimmed = Trim(name);
            if (trimmed.empty()) { error = "请填写奇波名称"; return false; }
            if (trimmed.size() > kMaxNameBytes) trimmed.resize(kMaxNameBytes);
            if (std::find(self.targets.begin(), self.targets.end(), trimmed) != self.targets.end()) return true;
            if (self.targets.size() >= kMaxTargets) { error = "捕捉目标数量已达上限"; return false; }
            self.targets.push_back(std::move(trimmed));
            RefreshTargetsText();
            ++self.targets_revision;
            self.next_tick = 0;
            return true;
        }
        if (action == "removeTarget") {
            const auto trimmed = Trim(name);
            std::erase(self.targets, trimmed);
            RefreshTargetsText();
            ++self.targets_revision;
            self.next_tick = 0;
            return true;
        }
        if (action == "clearTargets") {
            self.targets.clear();
            RefreshTargetsText();
            ++self.targets_revision;
            return true;
        }
        if (action == "teleport") {
            // name 形如 "x|z"，用与收集页相同的贴地传送
            const auto sep = name.find('|');
            if (sep == std::string::npos) { error = "坐标格式错误"; return false; }
            try {
                const double x = std::stod(std::string(name.substr(0, sep)));
                const double z = std::stod(std::string(name.substr(sep + 1)));
                if (!world_map::GroundTeleport(x, 0.0, z, false, 400, error)) {
                    if (error.empty()) error = "传送被拒绝";
                    return false;
                }
                SetStatus("已传送到记录点");
                self.next_tick = GetTickCount64() + 1500;
                return true;
            } catch (const std::exception& exception) { error = exception.what(); return false; }
        }
        if (action == "probe") {
            std::string result;
            if (Evaluate("return __kibo_capture.probe()", result) && result.starts_with("ok|")) SetStatus(result.substr(3));
            else SetStatus(result.empty() ? "探测失败" : result);
            self.snapshot_at = 0;
            return true;
        }
        if (action == "scan") { self.next_tick = 0; self.snapshot_at = 0; SetStatus("已请求刷新附近奇波"); return true; }
        if (action == "reset") {
            self.next_points = 0;
            self.auto_scan_world = -1;
            self.next_auto_scan = 0;
            std::string ignored;
            Evaluate("return __kibo_capture.reset()", ignored);
            self.phase = "idle";
            self.status.clear();
            self.error.clear();
            self.snapshot_at = 0;
            return true;
        }
        error = "未知的捕捉界面指令";
        return false;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
}

bool Action(std::string_view key, std::string& error) {
    return UiCommand(key, {}, error);
}

// Login screen auto enter, called by Application while gameplay_active is false.
void AutoEnter() {
    auto& self = S();
    if (!self.auto_enter) return;
    const auto now = GetTickCount64();
    if (now < self.next_enter) return;
    self.next_enter = now + 1500;
    std::string result;
    if (!Evaluate("return __kibo_capture.tryEnter()", result)) return;
    if (result.starts_with("ok|")) {
        self.enter_attempts = 0;
        SetStatus("auto enter requested");
    } else {
        ++self.enter_attempts;
        if (self.enter_attempts <= 3) SetStatus("auto enter: no entry found");
    }
}

void Tick() {
    auto& self = S();
    if (!self.initialized || !self.api || !self.api->IsGameThread()) return;
    try {
        const auto now = GetTickCount64();
        // 传送在途超时保护：贴地传送会挂 PlayerToOutStuck 抑制位置校正，
        // 若传输一直不结束，角色会被“钉住”无法移动。超过 6 秒强制取消。
        if (world_map::Pending()) {
            if (!self.pending_since) self.pending_since = GetTickCount64();
            else if (GetTickCount64() - self.pending_since > 6000) {
                std::string cancel_error;
                world_map::CancelTransfer(cancel_error);
                self.pending_since = 0;
                SetStatus("传送超时已取消");
            }
        } else {
            self.pending_since = 0;
        }

        if (!self.enabled) {
            self.arrived = false;
            // 关闭状态也把上下文推给 Lua（卡兜底 / 世界 ID），并低频采样点位，
            // 这样界面上的“点位 N”“星结道具”反映的是真实数据状态。
            std::string ignored;
            static ULONGLONG next_context{};
            if (GetTickCount64() < next_context) return;
            next_context = GetTickCount64() + 5000;
            char context[160]{};
            std::snprintf(context, sizeof(context), "return __kibo_capture.setContext(%d,%d,%d,%s,%s)",
                RegistryBallId(), self.ball_override, self.world_id, Quote(self.balls_allowed).c_str(),
                self.enabled ? "true" : "false");
            Evaluate(context, ignored);
            RefreshPoints(30000);   // 关闭状态：30 秒才采样一次，避免无谓遍历
            return;
        }
        if (now < self.next_retry) return;
        if (now < self.next_tick) return;
        self.next_tick = now + kTickInterval;

        PollArrival();

        // 传送在途时不重复下发指令，等落地或超时后再让脚本决策。
        // world_map 自己会有 3.5 秒的抑制窗口，必须以它的状态为准，否则会刷出
        // "A ground teleport is already pending"。
        if (self.goto_pending || world_map::Pending()) { self.phase = "travel"; return; }

        RefreshPoints(3000);

        // 点位为空时自动补扫：0 条点位通常意味着刚进图 / 换图，或还没触发过服务端雷达。
        if (self.point_count == 0 && !self.goto_pending) {
            int world{};
            std::string world_error;
            if (game_snapshot::CurrentWorldId(*self.api, world, world_error) && world > 0
                && (world != self.auto_scan_world || now >= self.next_auto_scan)) {
                std::string scan_error;
                const bool started = game_snapshot::RefreshCollection(*self.api, *self.lua, scan_error);
                self.auto_scan_world = world;
                self.next_auto_scan = now + 30000;
                self.next_points = 0;                       // 立即重建点位
                SetStatus(started ? "点位为空，已自动触发全图扫描"
                                  : (scan_error.empty() ? "自动全图扫描失败" : scan_error));
                if (!started) RememberError(scan_error.empty() ? "自动全图扫描失败" : scan_error);
            }
        }

        std::string directive;
        const auto tick_start = GetTickCount64();
        if (!Evaluate(BuildTickSource(), directive)) {
            RememberError(self.lua_error.empty() ? "捕捉状态机调用失败" : self.lua_error);
            return;
        }
        // 看门狗：单次脚本调用超过 2 秒说明扫描/反射把主线程拖住了，自动停用避免整局卡死。
        {
            const auto tick_cost = GetTickCount64() - tick_start;
            if (tick_cost > 2000) {
                ++self.slow_ticks;
                self.next_tick = GetTickCount64() + 5000;   // 先冷却 5 秒，避免连续拖住主线程
                char message[160]{};
                std::snprintf(message, sizeof(message), "capture tick took %llu ms, pausing 5s (%d)",
                    static_cast<unsigned long long>(tick_cost), self.slow_ticks);
                SetStatus(message);
                if (self.slow_ticks >= 3) {
                    self.enabled = false;                   // 连续三次就彻底停，交给用户手动开
                    SetStatus("capture auto-stopped after repeated slow ticks");
                }
                return;
            }
            if (tick_cost < 500) self.slow_ticks = 0;
        }
        self.error.clear();
        if (directive.starts_with("goto|")) {
            double x{}, y{}, z{};
            if (!ParseDirective(directive, x, y, z)) { RememberError("捕捉目标坐标无效"); return; }
            std::string goto_error;
            if (!Goto(x, y, z, goto_error)) {
                RememberError(goto_error.empty() ? "贴地传送被拒绝" : goto_error);
                self.arrived = true;               // 让脚本重新评估，避免卡死在同一目标
                return;
            }
            self.phase = "travel";
            char text[96]{};
            std::snprintf(text, sizeof(text), "前往目标 %.1f , %.1f , %.1f", x, y, z);
            SetStatus(text);
            self.arrived = false;                  // 已消费本帧的到达标记
            return;
        }
        self.arrived = false;
        if (directive.starts_with("rescan")) {
            // 点位走完：立刻重扫一轮，下一帧按新数据继续。
            self.next_points = 0;
            self.phase = "rescan";
            SetStatus(directive.size() > 7 ? directive.substr(7) : "点位已走完，重新扫描");
            return;
        }
        if (directive.starts_with("busy|")) {
            self.phase = "busy";
            SetStatus(directive.substr(5));
            return;
        }
        if (directive.starts_with("idle")) {
            self.phase = "idle";
            SetStatus(directive.size() > 5 ? directive.substr(5) : "待机");
            return;
        }
        if (directive.starts_with("ERR|")) {
            self.phase = "idle";
            RememberError(directive.substr(4));
            return;
        }
        self.phase = "idle";
        SetStatus(directive);
    } catch (const std::exception& exception) {
        RememberError(exception.what());
    } catch (...) {
        RememberError("捕捉状态机异常");
    }
}

bool Stop(std::string& error) {
    error.clear();
    auto& self = S();
    if (!self.api) return true;
    try {
        if (!self.api->IsGameThread()) { error = "停止捕捉必须在 Unity 游戏线程"; return false; }
        self.enabled = false;
        self.goto_pending = false;
        self.arrived = false;
        std::string ignored;
        Evaluate("return __kibo_capture.stop()", ignored);
        std::string cancel_error;
        world_map::CancelTransfer(cancel_error);
        self.phase = "idle";
        self.status.clear();
        self.error.clear();
        self.lua_error.clear();
        self.reasons.clear();
        self.initialized = false;
        self.bound = false;
        self.api = nullptr;
        self.lua = nullptr;
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
}

bool Available(std::string_view) {
    // 传送是否可用在使用时报给用户：目标就在身边时不需要传送，仍应允许捕捉。
    return S().initialized;
}

std::string Reason(std::string_view key) {
    auto& self = S();
    if (!self.initialized) return self.init_error.empty() ? "捕捉尚未初始化" : self.init_error;
    if ((key == "enabled" || key == "nearMode" || key == "mapMode" || key == "scan" || key == "reset")
        && !world_map::Available("groundTeleport")) {
        auto why = world_map::Reason("groundTeleport");
        return why.empty() ? "贴地传送不可用" : why;
    }
    const auto found = self.reasons.find(std::string(key));
    if (found != self.reasons.end()) return found->second;
    return {};
}

std::string SnapshotJson() {
    auto& self = S();
    const auto now = GetTickCount64();
    if (now < self.snapshot_at) return self.snapshot;
    self.snapshot_at = now + 300;
    if (!self.initialized || !self.lua) {
        Json fallback{{"ready", false}};
        if (!self.init_error.empty()) fallback["initError"] = self.init_error;
        else if (!self.lua_error.empty()) fallback["initError"] = self.lua_error;
        self.snapshot = fallback.dump();
        return self.snapshot;
    }
    std::string text;
    std::string error;
    if (!self.lua->Evaluate("return __kibo_capture.snapshot()", text, error)) {
        Json fallback{{"ready", false}, {"error", error.empty() ? "捕捉快照不可用" : error}};
        self.snapshot = fallback.dump();
        return self.snapshot;
    }
    try {
        auto document = Json::parse(text);
        document["ready"] = true;
        document["enabled"] = self.enabled;
        document["mode"] = self.mode == 1 ? "map" : (self.mode == 2 ? "dex" : "near");
        document["phase"] = self.phase;
        document["status"] = self.status;
        document["error"] = self.error;
        document["dexLimit"] = self.dex_limit;
        document["radius"] = self.radius;
        document["hpPercent"] = self.hp_percent;
        document["weakenBoss"] = self.weaken_boss;
        document["arrived"] = self.arrived;
        document["travel"] = self.goto_pending;
        document["points"] = self.point_count;
        document["ballFallback"] = RegistryBallId();
        document["ballSetting"] = self.ball_override;
        document["tpDelay"] = self.tp_delay;
        document["capDelay"] = self.cap_delay;
        document["skipAir"] = self.skip_air;
        document["autoEnter"] = self.auto_enter;
        document["skipBoss"] = self.skip_boss;
        document["pointOnce"] = self.point_once;
        document["ballsAllowed"] = self.balls_allowed;
        document["pointsError"] = self.points_error;
        document["pointsTotal"] = self.point_total;
    document["pointsGroup"] = self.point_group;
        document["pointsAge"] = self.points_at ? static_cast<double>(now - self.points_at) / 1000.0 : 0.0;
        Json wanted = Json::array();
        for (const auto& name : self.targets) wanted.push_back(name);
        document["wanted"] = std::move(wanted);
        self.snapshot = document.dump();
    } catch (const std::exception& exception) {
        Json fallback{{"ready", false}, {"error", std::string("捕捉快照解析失败: ") + exception.what()}};
        self.snapshot = fallback.dump();
    }
    return self.snapshot;
}

std::string TargetsText() {
    const auto& self = S();
    return self.targets_text;
}

std::uint64_t TargetsRevision() noexcept {
    const auto& self = S();
    return self.targets_revision;
}
}
