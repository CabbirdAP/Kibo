local categoryLabels = {
  "ui_moduleMapExplorePanel_01",
  "ui_moduleMapExplorePanel_02",
  "ui_moduleMapExplorePanel_03",
  "ui_moduleMapExplorePanel_04",
}

local fallbackLabels = {"星脉节点与增效设施", "地区玩法", "地区观测", "景观点"}

local function quote(value)
  return '"' .. value:gsub('[%z\1-\31\\"]', function(char)
    return string.format("\\u%04x", char:byte())
  end) .. '"'
end

local function positiveId(value)
  local number = tonumber(value)
  if number and number > 0 and number <= 2147483647 and number % 1 == 0 then return number end
end

local function jsonNumber(value)
  local number = tonumber(value)
  if number == nil or number ~= number or number == math.huge or number == -math.huge then return "null" end
  return tostring(number)
end

local function jsonText(value)
  return type(value) == "string" and value ~= "" and quote(value) or "null"
end

local function areaName(game, sceneId, areaId)
  if not game or not areaId then return nil end
  local ok, name = pcall(function()
    local areas = game:getWorldAreaTpl()
    local row = areas:getTplById(areaId)
    if row and tonumber(areas:getSceneId(row)) == sceneId then return areas:getName(row) end
  end)
  if ok then return name end
end

local function regionSnapshot(game, sceneId, mapId, info, areaId)
  local name = areaName(game, sceneId, areaId)
  local mapName
  if game then
    local cityOk, cityName = pcall(function()
      local cities = game:getWorldCityTpl()
      local row = cities:getTplById(mapId or sceneId)
      if row then return cities:getCity(row) end
    end)
    if cityOk then mapName = cityName end
  end
  local lv = info and tonumber(info.lv)
  local target
  if lv and game then
    local levelOk, required = pcall(function()
      local levels = game:getExploreLevelTpl()
      for _, row in pairs(levels:getExploreRewardTplByMapId(sceneId) or {}) do
        if tonumber(levels:getLv(row)) == lv + 1 then return positiveId(levels:getExp(row)) end
      end
    end)
    if levelOk then target = required end
  end
  return string.format(
    '{"scene_id":%d,"map_id":%s,"map_name":%s,"area_id":%s,"area_name":%s,"level":%s,"experience":%s,"next_level_experience":%s}',
    sceneId, jsonNumber(mapId), jsonText(mapName), jsonNumber(areaId), jsonText(name),
    jsonNumber(lv), jsonNumber(info and info.exp), jsonNumber(target))
end

local overviewTypes = {
  [1] = "waypoints", [2] = "facilities", [3] = "strong_enemies", [4] = "photo_spots",
  [5] = "starlinks", [6] = "waypoints", [8] = "strong_enemies", [9] = "starlinks"
}
local overviewObjects = {
  [18] = "puzzles", [161] = "puzzles", [162] = "puzzles", [101] = "challenges",
  [163] = "umi", [37] = "star_oculi"
}

local function iterInts(values, fn)
  if type(values) == "table" then
    for _, v in pairs(values) do
      local n = tonumber(v)
      if n and fn(n) then return true end
    end
  elseif type(values) == "userdata" then
    local ok, count = pcall(function() return values.Count or values.Length end)
    count = ok and tonumber(count) or 0
    for i = 0, count - 1 do
      local okv, v = pcall(function() return values[i] end)
      local n = okv and tonumber(v) or nil
      if n and fn(n) then return true end
    end
  elseif type(values) == "string" or type(values) == "number" then
    for id in tostring(values):gmatch("%d+") do
      local n = tonumber(id)
      if n and fn(n) then return true end
    end
  end
  return false
end

local function condParts(cond)
  local parts = {}
  if type(cond) == "table" then
    for i = 1, #cond do
      parts[i] = tonumber(cond[i])
    end
  elseif type(cond) == "string" then
    for v in cond:gmatch("[^|]+") do
      parts[#parts + 1] = tonumber(v)
    end
  end
  return parts
end

local function belongsToArea(areaIds, areaId)
  return iterInts(areaIds, function(id) return id == areaId end)
end

local function matchingFacilities(buildings, buildingsByType, row, areaId)
  if not areaId then return nil end
  local parts = condParts(row.condition)
  if parts[1] ~= 13039 or not parts[4] then return nil end
  local subtype = parts[4]
  local matches, seen = {}, {}
  for _, bucket in pairs(buildingsByType or {}) do
    for _, building in pairs(bucket) do
      local bArea = tonumber(building.areaID or building.areaId or (buildings.getAreaId and buildings:getAreaId(building)))
      local bType = tonumber(building.collectionType or (buildings.getCollectionType and buildings:getCollectionType(building)))
      if bArea == areaId and bType == subtype then
        local id = positiveId(building.id or (buildings.getId and buildings:getId(building)))
        if not id then return nil end
        if not seen[id] then
          seen[id] = true
          matches[#matches + 1] = building
        end
      end
    end
  end
  return #matches > 0 and matches or nil
end

-- World map areas confirmed against the CN configuration. The village has no
-- entries in the exploration table.
local overviewScenes = {}
local overviewAreaScenes = {}
local overviewCatalog
do
  local maps = {
    {scene=200, name="夏露露村", areas={}},
    {scene=100, name="新芽山谷", areas={100001,100002,100003,100004,100005}},
    {scene=101, name="弗利斯城邦", areas={101001,101002,101003,101004}}
  }
  local mapRows = {}
  for _, map in ipairs(maps) do
    overviewScenes[map.scene] = #map.areas
    for _, area in ipairs(map.areas) do overviewAreaScenes[area] = map.scene end
    mapRows[#mapRows + 1] = string.format('{"scene_id":%d,"name":%s,"area_count":%d}',
      map.scene, quote(map.name), #map.areas)
  end
  overviewCatalog = '[' .. table.concat(mapRows, ",") .. ']'
end
local detailMetrics = {"puzzles","challenges","umi","star_oculi","starlinks",
  "waypoints","facilities","strong_enemies","photo_spots"}

local function catalogArea(game, sceneId, areaId)
  for _ = 1, 5 do
    if overviewAreaScenes[areaId] == sceneId then return areaId end
    if not areaId then return nil end
    local ok, parent = pcall(function()
      local areas = game:getWorldAreaTpl()
      local row = areas:getTplById(areaId)
      if row and tonumber(areas:getSceneId(row)) == sceneId then return positiveId(row.mainArea) end
    end)
    areaId = ok and parent or nil
  end
end

local function hasCatalogArea(game, scene, areaIds, expected)
  if belongsToArea(areaIds, expected) then return true end
  return iterInts(areaIds, function(id)
    return catalogArea(game, scene, positiveId(id)) == expected
  end)
end

local function kiboId(row, metric)
  local raw = row.kibo
  local id = type(raw) == "table" and positiveId(raw[1]) or positiveId(raw)
  if not id and type(raw) == "string" then id = positiveId(raw:match("%d+")) end
  if not id then
    local parts = condParts(row.condition)
    if metric == "strong_enemies" and parts[1] == 12002 then
      id = positiveId(parts[5])
    elseif metric == "starlinks" and parts[1] == 12040 then
      id = positiveId(parts[3])
    end
  end
  return id
end

local function namedEntry(game, metric, row, name)
  local id = kiboId(row, metric)
  if not id then return name end
  local ok, text = pcall(function()
    local tbl = CS and CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Table
    if metric == "starlinks" then
      local csRow = tbl and tbl.TDPetTable and tbl.TDPetTable.GetData(id, false)
      if csRow and csRow.name and type(csRow.name.value) == "string" and csRow.name.value ~= "" then
        return csRow.name.value
      end
      local pets = game:getPetTpl()
      local pet = pets and pets:getTplById(id)
      if pet then return pets:getName(pet) end
    elseif metric == "strong_enemies" then
      local csRow = tbl and tbl.TDEnemyTable and tbl.TDEnemyTable.GetData(id, false)
      if csRow and csRow.name and type(csRow.name.value) == "string" and csRow.name.value ~= "" then
        return csRow.name.value
      end
    end
  end)
  return ok and type(text) == "string" and text ~= "" and text or name
end

local function bossTeleportMap(game, sceneId)
  local exact, list = {}, {}
  pcall(function()
    local seen = {}
    local function collect(marks, rows)
      for _, row in pairs(rows or {}) do
        local worldId = tonumber(row.worldId or (marks.getWorldId and marks:getWorldId(row)))
        local btype = tonumber(row.bossType or (marks.getBossType and marks:getBossType(row)))
        if worldId == sceneId and (btype == 1 or btype == 2) then
          local objectId = positiveId(row.worldmapId or (marks.getWorldmapId and marks:getWorldmapId(row)))
          local okName, label = pcall(marks.getName, marks, row)
          if objectId and not seen[objectId] and okName and type(label) == "string" and label ~= "" then
            seen[objectId] = true
            exact[tostring(btype) .. ":" .. label] = objectId
            list[#list + 1] = {btype = btype, label = label, id = objectId}
          end
        end
      end
    end
    for _, getter in ipairs({"getWorldFilterMarkTpl", "getWorldFilterTpl"}) do
      if game[getter] then
        local marks = game[getter](game)
        if marks then
          if marks.getTplListByWorldId then
            for _, markType in ipairs({11, 96}) do
              local ok, rows = pcall(marks.getTplListByWorldId, marks, sceneId, markType)
              if ok and rows then collect(marks, rows) end
            end
          end
          if #list == 0 and marks.data then collect(marks, marks.data) end
        end
      end
    end
  end)
  return {exact = exact, list = list}
end

local function findBossTeleport(bossMarks, btype, entryName)
  if not bossMarks or type(entryName) ~= "string" or entryName == "" then return nil end
  local direct = bossMarks.exact[tostring(btype) .. ":" .. entryName]
  if direct then return direct end
  for _, item in ipairs(bossMarks.list or {}) do
    if item.btype == btype and (item.label:find(entryName, 1, true) or entryName:find(item.label, 1, true)) then
      return item.id
    end
  end
end

local excludedChallengeTypes = {[4]=true, [22]=true, [28]=true, [29]=true, [38]=true, [39]=true}
local challengeTypeLabels = {
  [2]="坐骑挑战", [5]="变身挑战", [24]="变身挑战", [26]="变身挑战", [41]="变身挑战",
  [27]="追踪挑战", [32]="追踪挑战"
}

local function playableTypeId(game, world, instance)
  local ok, id = pcall(function()
    local playable = game:getPlayableTpl()
    local expandId = positiveId(world.getExpandId and world:getExpandId(instance) or instance.expandId)
    local config = playable and expandId and playable:getTplById(expandId)
    if config then return positiveId(playable:getType(config)) end
  end)
  return ok and id or nil
end
local cached, remoteCached
local function readConfiguration(game, filters, sceneId, mapId, revision, collectPoints)
  local explore = game:getExploreTpl()
  local world = game:getWorldMapTpl()
  local spawners = game:getWorldSpawnerTpl()
  local buildings = game:getHomeCollectionWorldTpl()
  local domains = game:getDomainTpl()
  local rows = explore:getExploreTplByMapId(mapId)
  local points, groups, entries, areaIds, details = {}, {}, {}, {}, {}
  local detailKeys, photoObjectIds = {}, {}
  local bossMarks = collectPoints and bossTeleportMap(game, sceneId) or {}
  if collectPoints then
    for _, row in pairs(rows or {}) do
      if tonumber(row.exploreType) == 4 then
        local parts = condParts(row.condition)
        if parts[1] == 13059 and parts[2] == sceneId then
          local objectId = positiveId(parts[3])
          if objectId then photoObjectIds[objectId] = true end
        end
      end
    end
  end
  local function addDetail(metric, id, areaId, name, tag, entryId, kind, candidate, teleportId, playId)
    if not collectPoints or not metric or not id or not areaId then return end
    local key = table.concat({metric,kind,id}, ":")
    if detailKeys[key] then return end
    detailKeys[key] = true
    details[#details + 1] = {
      metric=metric, id=id, areaId=areaId, name=name, tag=tag,
      entryId=entryId, kind=kind, candidate=candidate, teleportId=teleportId, playId=playId
    }
  end

  for _, row in pairs(rows or {}) do
    local category = tonumber(explore:getCategory(row))
    local entryId = positiveId(explore:getId(row))
    if entryId and (category == 0 or categoryLabels[category]) then
      local key = categoryLabels[category]
      if key and not groups[category] then
        local label = L_WordsTpl and L_WordsTpl:getValue(key)
        groups[category] = type(label) == "string" and label ~= "" and label ~= key and label
          or fallbackLabels[category]
      end
      local areaId = positiveId(row.areaid)
      if areaId then areaIds[areaId] = true end
      local name = explore:getExploreName(row)
      if type(name) ~= "string" or name == "" then name = tostring(entryId) end
      local total
      local function add(value)
        if not collectPoints then return end
        local id = positiveId(value)
        if not id then return end
        local point = points[id]
        if not point then point = {}; points[id] = point end
        point[category] = name
      end
      local filter = explore:getFiller(row)
      local exploreType = tonumber(row.exploreType)
      local metric = overviewTypes[exploreType]
      local objectTypes = filter == filters.spawner and (explore:getFillerSpawner(row) or {}) or {}
      if exploreType == 7 then
        for _, objectType in pairs(objectTypes) do
          local key = overviewObjects[tonumber(objectType)]
          if not key or (metric and metric ~= key) then metric = nil; break end
          metric = key
        end
      end
      local areaTotal
      if metric and metric ~= "facilities" and exploreType ~= 7 then areaTotal = 1 end
      if areaId and exploreType == 7 and metric then areaTotal = 0 end
      if category == 4 then
        -- The game's sight panel counts each configured sight once.
        total = 1
      elseif filter == filters.spawner then
        total = 0
        for _, objectType in pairs(objectTypes) do
          for _, spawner in pairs(spawners:getAllTplByObjectType(objectType) or {}) do
            local spawnerId = spawners:getId(spawner)
            local available, instances = true, nil
            if collectPoints then
              instances = world:getAllTplBySpawnerId(sceneId, spawnerId)
            else
              available, instances = pcall(world.getAllTplBySpawnerId, world, sceneId, spawnerId)
            end
            if not available and exploreType == 7 then areaTotal = nil end
            for _, instance in ipairs(available and instances or {}) do
              local objectId = positiveId(world:getId(instance))
              add(objectId)
              local ptype = metric == "challenges" and playableTypeId(game, world, instance) or nil
              local skipChallenge = metric == "challenges" and (photoObjectIds[objectId] or (ptype and excludedChallengeTypes[ptype]))
              if collectPoints and exploreType == 7 and metric and areaId and
                  not skipChallenge and
                  (instance.isstory == false or tonumber(instance.isstory) == 0) and
                  hasCatalogArea(game, sceneId, instance.worldAreaIds, areaId) then
                local itemName = name
                local tag
                local kind = "object"
                local playId
                if metric == "puzzles" then
                  local ok, label = pcall(function()
                    local csRow = CS and CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Table
                      and CS.Azur.Gameplay.Table.TDWorldSpawnerTable
                      and CS.Azur.Gameplay.Table.TDWorldSpawnerTable.GetData(spawnerId, false)
                    if not csRow then return nil end
                    if csRow.name and type(csRow.name.value) == "string" and csRow.name.value ~= "" then
                      return csRow.name.value
                    end
                    local fallbackNames = {[999006]="落叶堆"}
                    if fallbackNames[spawnerId] then return fallbackNames[spawnerId] end
                    local eleNames = {[1]="火",[2]="风",[3]="地",[4]="木",[5]="冰",[6]="水",[7]="雷",[8]="光",[9]="暗"}
                    local otNames = {[18]="解谜宝箱",[161]="属性解谜",[162]="息灵解谜"}
                    local ele = eleNames[tonumber(csRow.scanEleType) or 0]
                    local base = otNames[tonumber(csRow.objectType) or 0] or "奇波解谜"
                    return ele and (ele .. "系" .. base) or base
                  end)
                  local resolved = ok and type(label) == "string" and label ~= "" and label or "奇波解谜"
                  itemName = resolved
                  tag = resolved
                elseif metric == "challenges" then
                  kind = "challenge"
                  playId = positiveId(world.getExpandId and world:getExpandId(instance) or instance.expandId)
                  tag = (ptype and (challengeTypeLabels[ptype] or ("玩法 #" .. ptype))) or "探索挑战"
                end
                addDetail(metric, objectId, areaId, itemName, tag, entryId, kind, false, objectId, playId)
              end
              total = total + 1
              if areaTotal ~= nil and exploreType == 7 and not skipChallenge then
                local areaIds, story = instance.worldAreaIds, instance.isstory
                if areaIds == nil or story == nil then
                  areaTotal = nil
                elseif (story == false or tonumber(story) == 0) and hasCatalogArea(game, sceneId, areaIds, areaId) then
                  areaTotal = areaTotal + 1
                end
              end
            end
          end
        end
      elseif filter == filters.collectionBuilding then
        total = 0
        local types = explore:getFillerSpawner(row)
        local buildingType = types and types[1]
        local byType = buildings:getAllTplByType()
        if metric == "facilities" then
          local facilities = matchingFacilities(buildings, byType, row, areaId)
          areaTotal = facilities and #facilities or nil
          for _, facility in ipairs(facilities or {}) do
            local okType, facilityType = pcall(buildings.getName, buildings, facility)
            local okLocal, localName = pcall(buildings.getLocalName, buildings, facility)
            facilityType = okType and type(facilityType) == "string" and facilityType ~= "" and facilityType or name
            local facilityName = facilityType
            if okLocal and type(localName) == "string" and localName ~= "" then
              facilityName = localName .. facilityType
            end
            local teleportId = positiveId(buildings:getWorldMapObjectUnfixed(facility))
            if not teleportId and type(facility.worldMapObjectFixed) == "table" then
              for _, fixed in pairs(facility.worldMapObjectFixed) do
                teleportId = positiveId(fixed[2])
                if teleportId then break end
              end
            end
            addDetail(metric, positiveId(facility.id), areaId, facilityName, facilityType, entryId,
              #facilities == 1 and "mission" or "facility", false, teleportId)
          end
        end
        for _, building in pairs(buildingType and byType[buildingType] or {}) do
          local domain = domains:getTplById(buildings:getDomainId(building))
          if domain and domains:getSceneId(domain) == sceneId then
            total = total + 1
            add(buildings:getWorldMapObjectUnfixed(building))
            for _, fixed in pairs(building.worldMapObjectFixed or {}) do add(fixed[2]) end
          end
        end
      elseif filter == filters.singleCount then
        total = positiveId(explore:getFillerCount(row))
      end
      if collectPoints and metric == "waypoints" then
        local parts = condParts(row.condition)
        if parts[1] == 2500 and parts[3] == sceneId then
          local waypointId = positiveId(parts[4])
          add(waypointId)
          addDetail(metric, waypointId, areaId, name, parts[2] == 26009 and "简易节点" or "星脉节点",
            entryId, "waypoint", false, waypointId)
        end
      elseif collectPoints and (metric == "starlinks" or metric == "photo_spots" or metric == "strong_enemies") then
        local tag
        if metric == "strong_enemies" then tag = exploreType == 8 and "精英" or "头目"
        elseif metric == "starlinks" and exploreType == 9 then tag = "特殊奇波" end
        local entryName = namedEntry(game, metric, row, name)
        local teleportId
        if metric == "photo_spots" then
          local parts = condParts(row.condition)
          if parts[1] == 13059 and parts[2] == sceneId then teleportId = positiveId(parts[3]) end
        elseif metric == "strong_enemies" then
          local btype = exploreType == 8 and 2 or 1
          teleportId = findBossTeleport(bossMarks, btype, entryName)
        end
        addDetail(metric, entryId, areaId, entryName, tag, entryId, "mission", false, teleportId)
      end
      if not collectPoints and areaTotal == 0 then areaTotal = nil end
      entries[#entries + 1] = {
        id = entryId, areaId = areaId, category = category, name = quote(name), total = total,
        metric = metric, areaTotal = areaTotal
      }
    end
  end
  local groupRows, areaRows, sortedAreaIds = {}, {}, {}
  for id in pairs(areaIds) do sortedAreaIds[#sortedAreaIds + 1] = id end
  table.sort(sortedAreaIds)
  for _, id in ipairs(sortedAreaIds) do
    areaRows[#areaRows + 1] = string.format('{"id":%d,"name":%s}', id, jsonText(areaName(game, sceneId, id)))
  end
  for id = 1, #categoryLabels do
    if groups[id] then groupRows[#groupRows + 1] = string.format('{"id":%d,"name":%s}', id, quote(groups[id])) end
  end
  table.sort(entries, function(a, b)
    if a.category ~= b.category then return a.category < b.category end
    return a.id < b.id
  end)
  if collectPoints then
    table.sort(details, function(a, b)
      if a.areaId ~= b.areaId then return a.areaId < b.areaId end
      return a.id < b.id
    end)
    local photoCounts = {}
    for _, item in ipairs(details) do
      if item.metric == "photo_spots" then
        photoCounts[item.areaId] = (photoCounts[item.areaId] or 0) + 1
      end
    end
    local photoIndex = {}
    for _, item in ipairs(details) do
      if item.metric == "photo_spots" and (photoCounts[item.areaId] or 0) > 1 then
        photoIndex[item.areaId] = (photoIndex[item.areaId] or 0) + 1
        item.name = item.name .. " #" .. photoIndex[item.areaId]
      end
    end
  end
  return {sceneId = sceneId, mapId = mapId, revision = revision, points = points,
    entries = entries, details = details, groups = table.concat(groupRows, ","), areas = table.concat(areaRows, ",")}
end

local function csExploreStore()
  local ok, store = pcall(function()
    return CS and CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.UI
      and CS.Lens.Gameplay.UI.worldExplore and CS.Lens.Gameplay.UI.worldExplore.WorldExploreStore
      and CS.Lens.Gameplay.UI.worldExplore.WorldExploreStore.GetStore()
  end)
  return ok and store or nil
end

local function csPlayableStore()
  local ok, store = pcall(function()
    local ui = CS and CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.UI
    if not (ui and ui.StoreManager and ui.PlayableStore and xlua and xlua.get_generic_method) then return nil end
    return xlua.get_generic_method(ui.StoreManager, "GetStore")(ui.PlayableStore)()
  end)
  return ok and store or nil
end

local function exploreInfo(csStore, sceneId)
  if not csStore then return nil end
  local ok, info = pcall(csStore.GetExploreInfo, csStore, sceneId)
  return ok and info or nil
end

local function progress(csStore, entry)
  if not csStore then return nil, nil end
  local ok, mission = pcall(csStore.GetMissionInfoById, csStore, entry.id)
  if not ok then return nil, nil end
  if not mission then return 0, false end
  local done = tonumber(mission.num)
  local complete = mission.complete
  if entry.category == 4 and type(complete) == "boolean" then done = complete and 1 or 0 end
  if done == nil then done = complete == true and 1 or 0 end
  if done ~= 0 then done = positiveId(done) end
  local isComplete
  if entry.areaTotal == 1 then
    isComplete = (complete == true) or (done ~= nil and done > 0)
  elseif type(complete) == "boolean" then
    isComplete = complete
  else
    isComplete = (done ~= nil and done > 0)
  end
  return done, isComplete
end

local function addMetric(overview, entry, done, complete)
  if not entry.metric then return end
  local stat = overview[entry.metric] or {count = 0, total = 0}
  local count = done
  if entry.areaTotal == 1 then
    count = (complete == true or (done ~= nil and done > 0)) and 1 or 0
  end
  local areaTotal = entry.areaTotal
  if count and areaTotal and count > areaTotal then areaTotal = count end
  stat.count = stat.count and count and stat.count + count or nil
  stat.total = stat.total and areaTotal and stat.total + areaTotal or nil
  overview[entry.metric] = stat
end

local function encodeOverview(sceneId, overview, percent)
  local rows = {}
  for key, stat in pairs(overview) do
    rows[#rows + 1] = string.format('"%s":{"count":%s,"total":%s}',
      key, jsonNumber(stat.count), jsonNumber(stat.total))
  end
  return string.format('{"scene_id":%d,"area_count":%s,"exploration_percent":%s,"metrics":{%s}}',
    sceneId, jsonNumber(overviewScenes[sceneId]), jsonNumber(percent), table.concat(rows, ","))
end

local function remoteOverview(game, filters, csStore, sceneId)
  if not game or not filters or not csStore then return {} end
  local info = exploreInfo(csStore, sceneId)
  local mapId = (info and positiveId(info.map_id)) or sceneId
  if not remoteCached or remoteCached.sceneId ~= sceneId or remoteCached.mapId ~= mapId then
    local configuration = readConfiguration(game, filters, sceneId, mapId, 0, false)
    if #configuration.entries == 0 then return {} end
    remoteCached = configuration
  end
  local overview = {}
  for _, entry in ipairs(remoteCached.entries) do
    if overviewAreaScenes[entry.areaId] == sceneId then addMetric(overview, entry, progress(csStore, entry)) end
  end
  return overview
end

local function detailSnapshot(sceneId, metric, rows, missions, objects)
  local out, unlocks, markNames = {}, {}, {}
  local playableStore = metric == "challenges" and csPlayableStore() or nil
  if metric == "waypoints" then
    local transfers = rawget(_G, "__kibo_transfer_unlocks")
    if transfers then unlocks = transfers.read(sceneId) end
    pcall(function()
      local marks = L_GameTpl:getWorldFilterTpl()
      local transferType = L_MapConst.mapSievingType.transfer
      for _, row in pairs(marks:getTplListByWorldId(sceneId, transferType) or {}) do
        local id = positiveId(marks:getWorldmapId(row))
        if id then markNames[id] = marks:getName(row) end
      end
    end)
  end
  for _, item in ipairs(rows) do
    if item.metric == metric then
      local done
      if item.kind == "waypoint" then
        done = unlocks[item.id]
        if type(done) ~= "boolean" then
          local mission = missions[item.entryId]
          if mission and mission.complete == true then done = true
          elseif type(objects[item.id]) == "boolean" then done = objects[item.id]
          elseif mission and type(mission.complete) == "boolean" then done = mission.complete end
        end
      elseif item.kind == "challenge" then
        if playableStore and item.playId then
          local okC, val = pcall(playableStore.CheckIsCompleted, playableStore, item.playId)
          if okC and type(val) == "boolean" then
            done = val
          else
            local okF, fval = pcall(playableStore.CheckIsFinish, playableStore, item.playId)
            if okF and type(fval) == "boolean" then done = fval end
          end
        end
        if type(done) ~= "boolean" then
          local mission = missions[item.entryId]
          if mission and mission.complete == true then done = true
          else done = objects[item.id] end
        end
      elseif item.kind == "object" and not item.candidate then
        local mission = missions[item.entryId]
        if mission and mission.complete == true then done = true
        else done = objects[item.id] end
      elseif item.kind == "facility" then
        local mission = missions[item.entryId]
        if mission and mission.complete == true then done = true
        elseif mission and mission.count == 0 then done = false
        elseif item.teleportId then done = objects[item.teleportId] end
      elseif item.kind == "mission" then
        local mission = missions[item.entryId]
        if mission then
          if type(mission.complete) == "boolean" then done = mission.complete
          elseif mission.count == 0 or mission.count == 1 then done = mission.count == 1 end
        end
      end
      local name = markNames[item.id]
      if type(name) ~= "string" or name == "" then name = item.name end
      out[#out + 1] = string.format('{"id":%d,"area_id":%d,"name":%s,"tag":%s,"completed":%s,"candidate":%s,"teleport_id":%s,"play_id":%s}',
        item.id, item.areaId, quote(name), jsonText(item.tag),
        type(done) == "boolean" and tostring(done) or "null", item.candidate and "true" or "false",
        jsonNumber(item.teleportId), jsonNumber(item.playId))
    end
  end
  return '{"metric":' .. quote(metric) .. ',"items":[' .. table.concat(out, ",") .. ']}'
end

local function rareAreas(sceneId, points)
  local out = {}
  for _, point in ipairs(points) do
    local ok, area = pcall(function()
      return AzurWorld.WorldMapMgr:GetItemAreaIdWithPos(sceneId, Unity.Vector3(point[2], point[3], point[4]))
    end)
    area = ok and catalogArea(L_GameTpl, sceneId, positiveId(area)) or nil
    if area then out[#out + 1] = string.format('"%d":%d', point[1], area) end
  end
  return '{' .. table.concat(out, ",") .. '}'
end

local function computeExplorePercent(overview)
  local doneSum, totalSum = 0, 0
  for _, stat in pairs(overview or {}) do
    if stat.count and stat.total and stat.total > 0 then
      doneSum = doneSum + math.min(stat.count, stat.total)
      totalSum = totalSum + stat.total
    end
  end
  if totalSum > 0 then return math.floor(doneSum * 100 / totalSum + 0.5) end
  return nil
end

local function snapshotInner(sceneId, revision, selectedScene, selectedMetric)
  local game, csStore = L_GameTpl, csExploreStore()
  local filters = L_MapConst and L_MapConst.mapExploreFilter
  local info = exploreInfo(csStore, sceneId)
  local mapId = (info and positiveId(info.map_id))
    or (overviewScenes[sceneId] and overviewScenes[sceneId] > 0 and sceneId or nil)
  local ok, areaId = pcall(function() return AzurWorld.areaManager:GetAreaId() end)
  areaId = ok and positiveId(areaId) or nil
  local region = regionSnapshot(game, sceneId, mapId, info, areaId)
  local currentScene = sceneId == 201 and 200 or sceneId
  if not overviewScenes[selectedScene] then selectedScene = currentScene end
  local overview, percent = {}, nil
  if overviewScenes[selectedScene] and overviewScenes[selectedScene] > 0 then
    if selectedScene ~= sceneId or not mapId then
      local remoteOk, remote = pcall(remoteOverview, game, filters, csStore, selectedScene)
      if remoteOk then overview = remote end
    end
  end
  local base = '{"region":' .. region .. ',"overview_catalog":' .. overviewCatalog ..
    ',"current_overview_scene":' .. jsonNumber(currentScene)
  if not game or not filters or not mapId then
    cached = nil
    percent = computeExplorePercent(overview)
    return base .. ',"area_overview":' .. encodeOverview(selectedScene, overview, percent) .. '}'
  end
  if not cached or cached.sceneId ~= sceneId or cached.mapId ~= mapId or cached.revision ~= revision then
    cached = readConfiguration(game, filters, sceneId, mapId, revision, true)
  end
  local metric = selectedScene == sceneId and detailMetrics[selectedMetric] or nil
  local entries, pointRows, missionStates, objectStates = {}, {}, {}, {}
  for _, entry in ipairs(cached.entries) do
    local done, complete = progress(csStore, entry)
    if metric and metric == entry.metric then
      local allDone = complete == true or (done and entry.areaTotal and entry.areaTotal > 0 and done >= entry.areaTotal)
      missionStates[entry.id] = {count=done, complete=allDone or complete}
    end
    if selectedScene == sceneId and overviewAreaScenes[entry.areaId] == selectedScene then
      addMetric(overview, entry, done, complete)
    end
    entries[#entries + 1] = string.format(
      '{"id":%d,"category":%d,"area_id":%s,"name":%s,"count":%s,"total":%s,"completed":%s}',
      entry.id, entry.category, jsonNumber(entry.areaId), entry.name, jsonNumber(done),
      jsonNumber(entry.total), type(complete) == "boolean" and tostring(complete) or "null")
  end
  local map = AzurWorld and AzurWorld.service and AzurWorld.service.map
  for id, memberships in pairs(cached.points) do
    local labels, categories = {}, {}
    for category = 1, #categoryLabels do
      if memberships[category] then
        categories[#categories + 1] = tostring(category)
        labels[#labels + 1] = quote(memberships[category])
      end
    end
    local completed = "null"
    if map then
      local ok, value = pcall(function()
        local c = map:IsObjectComplete(id)
        if type(c) == "boolean" then return c end
      end)
      if ok and type(value) == "boolean" then
        completed = tostring(value)
        if metric then objectStates[id] = value end
      end
    end
    pointRows[#pointRows + 1] = string.format(
      '{"id":%d,"categories":[%s],"labels":[%s],"completed":%s}',
      id, table.concat(categories, ","), table.concat(labels, ","), completed)
  end
  percent = computeExplorePercent(overview)
  local detail = metric and ',"details":' .. detailSnapshot(sceneId, metric, cached.details, missionStates, objectStates) or ""
  return base .. ',"area_overview":' .. encodeOverview(selectedScene, overview, percent) .. detail ..
    ',"areas":[' .. cached.areas .. '],"groups":[' ..
    cached.groups .. '],"entries":[' ..
    table.concat(entries, ",") .. '],"points":[' .. table.concat(pointRows, ",") .. ']}'
end

local function snapshot(sceneId, revision, selectedScene, selectedMetric)
  local ok, result = pcall(snapshotInner, sceneId, revision, selectedScene, selectedMetric)
  if ok and type(result) == "string" then return result end
  return '{"error":' .. quote(tostring(result or "official_exploration snapshot failed")) .. '}'
end

rawset(_G, "__kibo_official_exploration", {snapshot = snapshot, rareAreas = rareAreas})
return "ok"
