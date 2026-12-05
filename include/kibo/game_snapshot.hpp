#pragma once
#include "kibo/log.hpp"
#include <nlohmann/json.hpp>
#include <map>
#include <string>

namespace kibo { class Il2cpp; class LuaBridge; }
namespace kibo::game_snapshot {
void SetLogSink(LogSink sink) noexcept;
// These entry points run only on the verified Unity game thread. Their returned
// JSON contains native values; Render must consume a published copy of it.
nlohmann::json Capture(Il2cpp& api, const LuaBridge& lua, bool collect_map = true);
void Reset();
void RefreshExplorationSnapshot() noexcept;
void SelectExplorationMap(int scene_id) noexcept;
void SelectExplorationMetric(int metric) noexcept;
void BindLuaBridge(Il2cpp& api, const LuaBridge& lua);
// Missing entries are unknown. Keys are world-map object IDs for this world.
std::map<int, bool> ReadTransferUnlocks(Il2cpp& api, int world_id);
// Original collection scan: refresh native rows and start kind-2 radar with
// auto-teleport explicitly disabled. Binds returned jobs to this world/request.
bool RefreshCollection(Il2cpp& api, const LuaBridge& lua, std::string& error);
// The nearest-target action calls this even when the menu is hidden. It polls
// the owned job's native rows without requiring any UI snapshot or Render call.
bool RefreshCollectionExtras(Il2cpp& api, std::string& error);
// Game-thread metadata preflight only. Resolve closed table/list signatures
// without invoking producers, getters, actions, or touching entity state.
bool PreflightBindings(Il2cpp& api, std::string& error);

// CurWorldId is the scene/city used by MapService and TDWorldmapTable, never an
// individual world's object/worldMapId. Negative IDs may also identify radar
// points without object IDs; validation distinguishes them from live creatures.
bool CurrentWorldId(Il2cpp& api, int& world_id, std::string& error);
struct CollectionTarget {
    int id{}, world_id{};
    double x{}, y{}, z{};
};
// Rejects stale rows after a scene change and obtains the current coordinates
// again before the caller queues its existing movement teleport operation.
bool ValidateCollectionTarget(Il2cpp& api, int id, int world_id,
                              CollectionTarget& target, std::string& error);
// Call only after the existing teleport succeeds. Shares movement.collectNext's
// per-world visited set, so selection and automatic next-target skip each other.
bool MarkCollectionVisited(int id, int world_id) noexcept;
}
