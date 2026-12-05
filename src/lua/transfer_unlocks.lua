local function readWorld(worldId, onlyObjectId)
  local gameTpl = L_GameTpl
  local sceneStore = L_SceneStore
  local transferType = L_MapConst and L_MapConst.mapSievingType and L_MapConst.mapSievingType.transfer
  if not gameTpl or not sceneStore or not transferType or type(worldId) ~= "number" or worldId <= 0 then
    return {}
  end

  local marks = gameTpl:getWorldFilterTpl()
  local rows = marks and marks:getTplListByWorldId(worldId, transferType)
  if not rows then return {} end

  local posIds = {}
  for _, row in pairs(rows) do
    local objectId = tonumber(marks:getWorldmapId(row))
    local posId = tonumber(marks:getPosId(row))
    if objectId and objectId > 0 and objectId % 1 == 0 and (not onlyObjectId or onlyObjectId == objectId) then
      if posId and posId > 0 and posId % 1 == 0 then
        local existing = posIds[objectId]
        if existing == nil then
          posIds[objectId] = posId
        elseif existing ~= posId then
          posIds[objectId] = false
        end
      else
        posIds[objectId] = false
      end
    end
  end

  local states = {}
  local cachedUnlocks = sceneStore:getAllUnlockPoint()
  local hasSyncedUnlocks = type(cachedUnlocks) == "table" and next(cachedUnlocks) ~= nil
  for objectId, posId in pairs(posIds) do
    if posId then
      local ok, unlocked = pcall(sceneStore.getPointIsUnlock, sceneStore, posId)
      -- An empty cache may precede the first server sync. Positive results can
      -- still identify default-open points, but negative results are unknown.
      if ok and (unlocked == true or (unlocked == false and hasSyncedUnlocks)) then
        states[objectId] = unlocked
      end
    end
  end
  return states
end

local function read(worldId, onlyObjectId)
  local ok, states = pcall(readWorld, worldId, onlyObjectId)
  return ok and states or {}
end

local function snapshot(worldId)
  local rows = {}
  for objectId, unlocked in pairs(read(worldId)) do
    rows[#rows + 1] = string.format('"%d":%s', objectId, tostring(unlocked))
  end
  return "{" .. table.concat(rows, ",") .. "}"
end

rawset(_G, "__kibo_transfer_unlocks", {read = read, snapshot = snapshot})
return "ok"
