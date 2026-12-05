#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace kibo { class Il2cpp; }
namespace kibo::movement {
// Game thread only, except where documented and capability queries.
bool Initialize(Il2cpp& api, std::string& error);
bool Set(std::string_view key, double value, std::string& error);
bool SetText(std::string_view key, std::string_view value, std::string& error);
bool Action(std::string_view key, std::string& error);
bool Teleport(double x, double y, double z, std::string& error);
bool GetPosition(double& x, double& y, double& z, std::string& error);
bool TeleportToGround(double x, double z, std::string& error);
void Tick();
bool Stop(std::string& error);
bool Available(std::string_view key);
std::string Reason(std::string_view key);
// Read on the Game thread; no managed calls, false before the first map scan.
bool CollectionVisited(int world_id, int id) noexcept;
// True when the last collectNext target is gone or marked complete.
bool CollectionTargetCleared();
bool MarkCollectionVisited(int world_id, int id) noexcept;
struct CollectionExtra {
    int id{};
    std::string name;
    double x{}, y{}, z{};
    bool available{true}, shiny{};
};
using CollectionExtraValidator = bool(*)(int id, int world_id, double& x, double& y, double& z, std::string& error);
// Replace the current network/radar generation. Publish an empty vector to clear.
// The validator rechecks its token, generation and coordinates at teleport time.
void PublishCollectionExtras(int world_id, std::vector<CollectionExtra> records,
    CollectionExtraValidator validate = nullptr);
// Thread-safe menu ownership signal; independent of ImGui's per-frame capture.
void SetMenuInputBlocked(bool blocked) noexcept;
// Render thread: consumes the last published screen-space snapshot only.
void Draw();
}
