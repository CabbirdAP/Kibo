-- 星结自动捕捉：附近目标 / 指定奇波全图
-- 设计原则与 Kibo 其余 Lua 模块一致：
--   * 只调用游戏自身的 C# 接口（CS.*）与协议通道（L_Net），不碰内存偏移；
--   * 所有失败都有中文原因，不静默成功；
--   * 状态机由 C++ 每 200ms 驱动一次，本模块不注册定时器、不阻塞主线程。
local function G(k) return rawget(_G, k) end
-- 游戏的 store 大多是元表懒加载的，rawget 取不到时才走一次普通的 _G 访问。
local cacheG = {}
local function GGC(k)
  local value = cacheG[k]
  if value ~= nil then return value end
  value = rawget(_G, k)
  if value == nil then
    local ok, lazy = pcall(function() return _G[k] end)
    value = ok and lazy or nil
  end
  if value ~= nil then cacheG[k] = value end
  return value
end

local function GG(k)
  local value = rawget(_G, k)
  if value ~= nil then return value end
  local ok, lazy = pcall(function() return _G[k] end)
  if ok then return lazy end
  return nil
end

local S = G("__kibo_capture")
if type(S) ~= "table" or S.ver ~= 1 then
  S = {ver = 1}
  rawset(_G, "__kibo_capture", S)
end
S.refl = S.refl or {}
S.visited = S.visited or {}
S.log = S.log or {}
S.cooldown = S.cooldown or {}
S.history = S.history or {}
S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}

local ELEMENT_ID = 705283724          -- 与 aura 相同的技能元素（真实倍率）
local ARRIVE_RADIUS = 6.0             -- 到达判定
local WEAKEN_INTERVAL = 0.45          -- 打残间隔
local MAX_WEAKEN_HITS = 24
local CAPTURE_KEEP_LOG = 6

local function now()
  local ok, v = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  return ok and v or 0
end

local function finite(v)
  return type(v) == "number" and v == v and v ~= math.huge and v ~= -math.huge
end

local function clean(text, limit)
  local s = tostring(text or ""):gsub("[\r\n|]", " ")
  if #s > (limit or 160) then s = s:sub(1, limit or 160) end
  return s
end

local function note(text)
  local stamp = ""
  if os and os.date then stamp = os.date("%H:%M:%S") end
  local row = string.format("%s %s", stamp, clean(text))
  table.insert(S.log, 1, row)
  while #S.log > CAPTURE_KEEP_LOG do table.remove(S.log) end
end

local function num(value, fallback)
  local v = tonumber(value)
  if not v then return fallback end
  return v
end

local function bounded(value, fallback, low, high)
  local v = num(value, fallback)
  if v < low then v = low end
  if v > high then v = high end
  return v
end

local function flag(value)
  if value == true or value == 1 or value == "1" or value == "true" then return true end
  return false
end

local function toNumber(utility, value)
  if type(value) == "number" then return value end
  if value == nil then return nil end
  local ok, r = pcall(function() return utility.GetFloat(value) end)
  if ok and type(r) == "number" then return r end
  return tonumber(value)
end

local function jsonString(value)
  local s = tostring(value or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("[\r\n\t]", " ")
  return '"' .. s .. '"'
end

-- 全局对象 ---------------------------------------------------------------

local function world() return CS.Lens.Gameplay.Modules.Azur.AzurWorld end
local function bigWorld() return CS.Lens.Gameplay.Modules.BigWorld end
local function entityManager() return bigWorld().EntityManager end
local function catchManager() return world().PetCatchManagerMgr end

local function playerManager()
  for _, getter in ipairs({
    function() return world().PlayerManager end,
    function() return world().PlayerMgr end,
    function() return world().PlayerManagerMgr end,
    function() return world().WorldManager and world().WorldManager.PlayerManager end,
    function() return GG("L_PlayerManager") end,
    function() return CS.Lens.Gameplay.Modules.Azur.AzurWorld.PlayerManager end,
    function() return CS.Lens.Gameplay.Modules.Azur.AzurWorld.PlayerManager.Inst end,
  }) do
    local ok, pm = pcall(getter)
    if ok and pm ~= nil then return pm end
  end
  return nil
end

-- C# 字典（xLua）：先按索引器取，再退回 get_Item
local function dictGet(dict, key)
  if not dict then return nil end
  local value
  pcall(function() value = dict[key] end)
  if value == nil then pcall(function() value = dict:get_Item(key) end) end
  if value == nil then pcall(function() value = dict[tostring(key)] end) end
  return value
end

-- 不同客户端 CanMonsterBeCatch 的参数个数不同（1 参 / 2 参 / 3 参），
-- 这里逐个尝试，任何一个返回布尔就采用。
local function tryCatchable(handle, hero)
  local mgr = catchManager()
  if not mgr or not handle then return false end
  local attempts = {
    function() return mgr:CanMonsterBeCatch(handle, hero) end,
    function() return mgr:CanMonsterBeCatch(handle) end,
    function() return mgr:CanMonsterBeCatch(handle, hero, true) end,
    function() return mgr:CanMonsterBeCatch(handle, hero, false) end,
  }
  for _, call in ipairs(attempts) do
    local ok, value = pcall(call)
    if ok and type(value) == "boolean" then return value end
  end
  return false
end

local function kinds()
  local k = bigWorld().EEntityType
  return k
end

local function entityOf(handle)
  if not handle or not handle:IsValid() then return nil end
  local e = handle.entity
  if not e or not e.data then return nil end
  return e, e.data
end

local function playerData()
  local em = entityManager()
  local _, md = entityOf(em.ControllingHeroEntity)
  if not md then _, md = entityOf(em.MainPlayer) end
  return md
end

local function playerPosition()
  local md = playerData()
  if not md then return nil end
  local p = md:GetPosition()
  if not p then return nil end
  return {x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0}
end

local function distance(a, b)
  if not a or not b then return math.huge end
  local dx, dy, dz = a.x - b.x, a.y - b.y, a.z - b.z
  return math.sqrt(dx * dx + dy * dy + dz * dz)
end

-- 传送/筛选用水平距离：点位常在地面标记，怪可能在半空，3D 距离会误杀
local function distanceXZ(a, b)
  if not a or not b then return math.huge end
  local dx, dz = a.x - b.x, a.z - b.z
  return math.sqrt(dx * dx + dz * dz)
end

-- 名称解析：与 AF/Elaina 相同的四级回退 -------------------------------
local function monsterName(d)
  local name, source
  local function take(fn, tag)
    if name then return end
    local ok, value = pcall(fn)
    if ok and type(value) == "string" and value ~= "" and value ~= "nil" then
      name = value:gsub("<[^>]*>", "")
      source = tag
    end
  end
  take(function() return d.configName end, "entity")
  take(function() return d.config.name.value end, "config")
  take(function() return d.itemConfig.name.value end, "item_config")
  take(function()
    local tpl = L_GameTpl and L_GameTpl:getMonsterTpl()
    local row = tpl and tpl:getTplById(tonumber(d.configId))
    return row and tpl:getName(row)
  end, "monster_template")
  return name or "", source or "unknown", name ~= nil
end

-- 候选是否还能用：visited 永久排除；tpDone 只排除“又要瞬移过去”的重复传送。
local SPECIAL_BITS = {["异色"] = 1, ["闪光"] = 2, ["闪光异色"] = 3, ["星彩"] = 4, ["闪光星彩"] = 5}

local function entityBlocked(row)
  if not row or not row.uuid then return false end
  local key = "e" .. tostring(row.uuid)
  if S.visited[key] then return true end
  if S.skipSpecial and S.skipMarks and S.skipMarks[key] then
    return true   -- 本会话被“只记录”标记过的特殊个体：不抓、不杀、不传送
  end
  if S.tpDone and S.tpDone[key] and (row.distance or 0) > ARRIVE_RADIUS then return true end
  return false
end

-- 特殊类型 → 位（与 SpecialTypeParam 对齐：1 异色 / 2 闪光 / 3 闪光异色 / 4 星彩 / 5 闪光星彩）

local function specialSkipped(row)
  if not S.skipSpecial or not row or not row.special then return false end
  local bit = SPECIAL_BITS[row.special]
  if not bit then return false end
  if not S.specialMask or S.specialMask <= 0 then return true end
  return (S.specialMask % (2 ^ bit)) >= (2 ^ (bit - 1))
end

local function recordManual(row)
  S.manual = S.manual or {}
  local seen = false
  for _, item in ipairs(S.manual) do
    if item.id == row.entity_id then seen = true; break end
  end
  if seen then return end
  table.insert(S.manual, 1, {
    t = os and os.date and os.date("%H:%M:%S") or "--:--:--",
    name = row.name or "?",
    kind = row.special or "特殊",
    x = row.x or 0, z = row.z or 0,
    id = row.entity_id or 0,
  })
  while #S.manual > 50 do table.remove(S.manual) end
  note(string.format("记录特殊个体：%s【%s】", tostring(row.name or ""), tostring(row.special or "")))
end

-- 指定的奇波名字（为空表示不限制）
local function nameAllowed(name)
  local want = S.wanted or {}
  if #want == 0 then return true end
  if not name then return false end
  local text = tostring(name)
  for _, item in ipairs(want) do
    if text:find(item, 1, true) then return true end
  end
  return false
end

-- 特殊个体判定：闪光(IsFlash) / 异色(ColorfulId) / 特殊值(SpecialValue)
-- 特殊个体（与游戏 EnemyGroupSync/SpecialType 一致）：
--   SpecialTypeParam: 1 异色 / 2 闪光 / 3 闪光异色 / 4 星彩 / 5 闪光星彩
--   SpecialParam>0 或 ColorfulId>0 也算特殊；IsFlash 作为兜底。
-- 名字 ★ 前缀（★异色 / ★闪光 / ★闪光异色 / ★星彩 / ★闪光星彩 / ★特殊）
local function starKind(name)
  if not name then return nil end
  local text = tostring(name)
  if text:sub(1, 3) ~= "★" then return nil end
  if text:find("星彩", 1, true) then
    return text:find("闪光", 1, true) and "闪光星彩" or "星彩"
  end
  if text:find("异色", 1, true) then
    return text:find("闪光", 1, true) and "闪光异色" or "异色"
  end
  if text:find("闪光", 1, true) then return "闪光" end
  return "特殊"
end

local SPECIAL_BY_TYPE = {[1]="异色",[2]="闪光",[3]="闪光异色",[4]="星彩",[5]="闪光星彩"}
local function specialKind(d)
  local stype, special, colorful, flash = 0, 0, 0, false
  pcall(function() stype = tonumber(d.SpecialTypeParam) or 0 end)
  if stype == 0 then
    pcall(function()
      local raw = d.SpecialTypeParam
      if raw ~= nil then local ok, v = pcall(function() return tonumber(CS.System.Convert.ToInt32(raw)) end); if ok and v then stype = v end end
    end)
  end
  pcall(function() special = tonumber(d.SpecialParam) or 0 end)
  pcall(function() colorful = tonumber(d.ColorfulId) or 0 end)
  pcall(function() flash = d.IsFlash == true end)
  if SPECIAL_BY_TYPE[stype] then return SPECIAL_BY_TYPE[stype] end
  if colorful > 0 then return "星彩" end
  if special > 0 then return "特殊" end
  if flash then return "闪光" end
  return nil
end

-- 与杀戮光环(aura.lua)一致的敌对判定：怪物且阵营是 Monster/Monster2
local function isHostileMonster(d)
  local ok, BW = pcall(bigWorld)
  if not ok or not BW then return false end
  local kinds, camps = BW.EEntityType, BW.ECampType
  if not kinds or not camps then return false end
  local monster = d.entityType == kinds.Monster or d.entityType == kinds.KiBoMonster or d.entityType == kinds.KiBoBoss
  local hostile = d.campType == camps.Monster or d.campType == camps.Monster2
  return monster and hostile
end

local function isMonsterData(d)
  local ok, k = pcall(kinds)
  if ok and k then
    local t = d.entityType
    for _, field in ipairs({"Monster", "KiBoMonster", "KiBoBoss"}) do
      local value = k[field]
      if value ~= nil and t == value then return true end
    end
  end
  -- 枚举不可用时退化：按枚举字符串或实体字段判断
  local label = tostring(d.entityType or "")
  if label:find("Monster", 1, true) then return true end
  if d.aliveProperty ~= nil and d.configId ~= nil then return true end
  return false
end

local function isBossData(d)
  local k = kinds()
  if d.entityType == k.KiBoBoss then return true end
  local boss = false
  pcall(function() boss = d.IsBoss == true or d.isBoss == true end)
  if boss then return true end
  pcall(function() boss = d.config.isBoss == true end)
  return boss
end

-- 物种 ID：优先 config.petId，退化到敌人表/敌群表推导（野生怪常常没有 config.petId）
local function resolvePetId(d)
  local id = 0
  pcall(function() id = tonumber(d.config and d.config.petId) or 0 end)
  if id <= 0 then pcall(function() id = tonumber(d.petId) or tonumber(d.petID) or tonumber(d.kiboId) or 0 end) end
  local configId = 0
  pcall(function() configId = tonumber(d.configId) or 0 end)
  if id <= 0 and configId > 0 then
    local tables = CS.Azur.Gameplay.Table
    pcall(function()
      local enemy = tables.TDEnemyTable and tables.TDEnemyTable.GetData(configId, false)
      if enemy then id = tonumber(enemy.petId) or tonumber(enemy.petID) or tonumber(enemy.kiboId) or 0 end
    end)
    if id <= 0 then
      pcall(function()
        local pack = tables.TDEnemyPackTable and tables.TDEnemyPackTable.GetData(configId, false)
        local enemyId = pack and tonumber(pack.enemyId) or 0
        if enemyId > 0 then
          local enemy = tables.TDEnemyTable.GetData(enemyId, false)
          if enemy then id = tonumber(enemy.petId) or tonumber(enemy.petID) or tonumber(enemy.kiboId) or 0 end
        end
      end)
    end
  end
  return id
end

-- 图鉴 / 捕捉次数：多来源探测，未知返回 nil ----------------------------
-- infoCount 必须先定义：luaStoreInfo/dexCount 都在它之后使用
local function infoCount(info)
  if info == nil then return nil end
  if type(info) == "number" then return tonumber(info) end
  local candidates = {
    info.obtainCount, info.obtain_count, info.ObtainCount,
    info.reportRewardTimes, info.report_reward_times, info.ReportRewardTimes,
    info.surveyCount, info.survey_count, info.SurveyCount,
    info.catchTimes, info.catch_times, info.CatchTimes,
    info.count, info.num, info.value,
  }
  for _, value in ipairs(candidates) do
    local v = tonumber(value)
    if v and v >= 0 then return v end
  end
  -- 兜底：对象里带 count/times 的数值字段
  local ok, found = pcall(function()
    for key, value in pairs(info) do
      local name = tostring(key):lower()
      if name:find("count", 1, true) or name:find("times", 1, true) then
        local v = tonumber(value)
        if v and v >= 0 then return v end
      end
    end
    return nil
  end)
  if ok then return found end
  return nil
end


-- 图鉴条目：petCatalog[petId] = {obtainCount, reportRewardTimes, lv, exp, rewardedLv, colors, tasks}
local function catalogEntry(petId)
  if not petId or petId <= 0 then return nil end
  local store = GG("L_CatalogStore")
  if not store then return nil end
  local data
  pcall(function() data = store.data end)
  if data == nil then pcall(function() data = store:getData() end) end
  local catalog
  pcall(function() catalog = data and data.petCatalog end)
  if not catalog then return nil end
  local entry
  pcall(function() entry = catalog[petId] end)
  if entry == nil then pcall(function() entry = catalog[tostring(petId)] end) end
  return entry
end

-- 图鉴计数：L_CatalogStore 是懒加载 store，data 可能是属性/方法/不同键名，
-- 这里逐层尝试，命中即返回（探测里见过 data.petCatalogMap[500097]=3）。
local function catalogMapCount(petId)
  if not petId or petId <= 0 then return nil end
  local store = GG("L_CatalogStore")
  if not store then return nil end
  local data
  pcall(function() data = store.data end)
  if data == nil then pcall(function() data = store.m_data end) end
  if data == nil then pcall(function() data = store:getData() end) end
  if data == nil then return nil end
  for _, field in ipairs({"petCatalogMap", "petCatalog", "catalogMap", "petMap"}) do
    local map
    pcall(function() map = data[field] end)
    if map then
      local value
      pcall(function() value = map[petId] end)
      if value == nil then pcall(function() value = map:get(petId) end) end
      if value == nil then pcall(function() value = map:get_Item(petId) end) end
      if value == nil then pcall(function() value = map[tostring(petId)] end) end
      value = tonumber(value)
      if value then return value, "catalogMap" end
    end
  end
  return nil
end

local function storeFor(className)
  local UI = CS.Lens.Gameplay.UI
  local klass = UI[className]
  if not klass then return nil end
  local ok, store = pcall(function()
    return xlua.get_generic_method(UI.StoreManager, "GetStore")(klass)()
  end)
  return ok and store or nil
end

local function storeApi()
  for _, name in ipairs({"CatalogStore", "PetCatalogStore", "PetHandbookStore", "PetStore", "CollectionHandbookStore", "HandbookStore"}) do
    local store = storeFor(name)
    if store then return store, name end
  end
  return nil
end

-- 游戏自己的 Lua store（部分客户端图鉴数据只在这里）
local function luaStoreInfo(petId)
  -- L_CatalogStore 是游戏里的「图鉴」store（含奇波图鉴）；其余为兼容旧命名。
  for _, name in ipairs({"L_CatalogStore", "L_PetHandbookStore", "L_PetStore", "L_CollectionHandbookStore", "L_HandbookStore"}) do
    local store = GG(name)
    if store then
      local info
      pcall(function()
        local data = store.data or store.m_data
        if data and data[petId] then info = data[petId] end
      end)
      if not info then
        for _, method in ipairs({"GetPetCatalogInfo", "getPetCatalogInfo", "GetCatalogInfo", "getCatalogInfo",
                                 "getPetInfo", "GetPetInfo", "getInfo", "GetInfo", "getHandbookInfo"}) do
          pcall(function() info = store[method](store, petId) end)
          if info then break end
        end
      end
      local v = infoCount(info)
      if v then return v, name end
    end
  end
  return nil
end

-- 返回 count, source；count 为 nil 表示无法判定。结果按 petId 缓存 60 秒。
local function dexCount(petId, handle)
  local key = petId and petId > 0 and ("p" .. tostring(petId)) or nil
  local cache = S.dexCache
  local cached = key and cache and cache[key]
  local t = now()
  if cached and t < cached.at then return cached.value, cached.source end
  local value, source
  if petId and petId > 0 then
    -- 真实的「已捕捉次数」在 petCatalog[petId].obtainCount（实测 7），
    -- reportRewardTimes 是已领奖次数，lv 是图鉴等级，三者不能混用。
    -- 与 KiboProbe 同源：PlayerManager.m_PetHandBookInfoDic[petId]
    do
      local pm = playerManager()
      local dict
      if pm then pcall(function() dict = pm.m_PetHandBookInfoDic end) end
      local info = dict and dictGet(dict, petId)
      if info then
        local obtain = tonumber(info.obtainCount)
        if obtain then value, source = obtain, "PetHandBookInfoDic" end
      end
    end
    local entry = catalogEntry(petId)
    if entry then
      local obtain = tonumber(entry.obtainCount)
      if not obtain then pcall(function() obtain = tonumber(entry.obtain_count) end) end
      if obtain then
        value, source = obtain, "petCatalog.obtainCount"
      end
    end
    if not value then value, source = luaStoreInfo(petId) end
    if value then
      if key then S.dexCache = S.dexCache or {}; S.dexCache[key] = {value = value, at = t + 300, source = source} end
      return value, source
    end
    local store = storeApi()
    if store then
      local names = {"getPetInfo", "GetPetInfo", "getInfo", "GetInfo"}
      for _, method in ipairs(names) do
        local ok, info = pcall(function() return store[method](store, petId) end)
        if ok and info then
          local counted = infoCount(info)
          if counted then value, source = counted, "handbook"; break end
        end
      end
    end
  end
  if value == nil and handle then
    local mgr = catchManager()
    if mgr then
      local ok, counted = pcall(function() return mgr.GetTargetMonsterEntityHistoryCatchNum(mgr, handle) end)
      counted = ok and tonumber(counted) or nil
      if counted then value, source = counted, "history" end
    end
  end
  if key and value ~= nil then
    S.dexCache = S.dexCache or {}
    S.dexCache[key] = {value = value, at = t + 300, source = source}
  end
  return value, source or "unknown"
end

-- 目标扫描 ---------------------------------------------------------------

local function rowFromHandle(handle, origin, trusted)
  local e, d = entityOf(handle)
  if not e or not d then return nil end
  if not trusted and not isMonsterData(d) then return nil end
  local id = tonumber(d.entityId)
  if not id or id <= 0 then return nil end
  local p = d:GetPosition()
  if not p then return nil end
  local pos = {x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0}
  local name, source, known = monsterName(d)
  -- 属性只查一次：同一实体 30 秒内复用（闪光/BOSS/可捕捉都是实体自身的属性，
  -- 不会每帧变化；换图或实体重载后由 world 变化统一清空）。
  S.flagsCache = S.flagsCache or {}
  local flags = S.flagsCache[id]
  local tNow = now()
  local special, catchable, boss
  if flags and (tNow - flags.at) < 30 then
    special, catchable, boss = flags.special, flags.catchable, flags.boss
  else
    special = specialKind(d) or starKind(name) or (S.forcedSpecial and S.forcedSpecial[id])
    hostile = isHostileMonster(d)
    catchable = tryCatchable(handle, entityManager().ControllingHeroEntity)
    boss = isBossData(d)
    S.flagsCache[id] = {special = special, catchable = catchable, boss = boss, at = tNow}
  end
  local petId = resolvePetId(d)
  -- 只有可捕捉（或需要打残的 BOSS）才查图鉴次数，避免每轮对全部实体做反射。
  local count, countSource   -- 图鉴延后到 scanNear 里只对最近几个补查
  local hp, totalHp = 0, 0
  pcall(function()
    local ap = d.aliveProperty
    hp = tonumber(ap.hp) or tonumber(ap.Hp) or 0
    totalHp = tonumber(ap.TotalHp) or tonumber(ap.totalHp) or 0
  end)
  return {
    entity_id = id,
    uuid = tostring(d.UUID),
    name = name,
    name_known = known,
    name_source = source,
    pet_id = petId,
    boss = boss,
    special = special,
    hostile = hostile,
    catchable = catchable,
    dex = count,
    dex_source = countSource,
    hp = hp,
    total_hp = totalHp,
    x = pos.x, y = pos.y, z = pos.z,
    distance = distance(origin, pos),
  }
end

local function scanNear(radius)
  S.scanCache = S.scanCache or {}
  local cached = S.scanCache
  local t0 = now()
  if cached.at and (t0 - cached.at) < 2 and (cached.radius or 0) >= radius then
    return cached.rows, nil
  end
  local origin = playerPosition()
  if not origin then return {}, "尚未进入大世界" end
  local em = entityManager()
  local list = nil
  local trusted = false
  pcall(function() list = em.GetAllMonsters() end)
  if list then trusted = true else pcall(function() list = em.GetAllEntities() end) end
  if not list then return {}, "实体表不可用" end
  local count = tonumber(list.Count) or 0
  if count > 60 then count = 60 end   -- 只扫最近的 60 个句柄，降低跨语言调用开销
  local rows = {}
  local budget = 20   -- 每轮最多构建 24 个候选，避免托管调用把主线程拖死
  for i = 0, count - 1 do
    pcall(function()
      -- 先做便宜的坐标距离过滤，再进入昂贵的字段反射（闪光/BOSS/可捕捉/图鉴）
      local near = false
      pcall(function()
        local e, d = entityOf(list[i])
        if e and d then
          local p = d:GetPosition()
          if p then
            local pos = {x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0}
            near = distance(origin, pos) <= radius
          end
        end
      end)
      if near and budget > 0 then
        budget = budget - 1
        local row = rowFromHandle(list[i], origin, trusted)
        if row and row.distance <= radius then rows[#rows + 1] = row end
      end
    end)
  end
  table.sort(rows, function(a, b) return a.distance < b.distance end)
  while #rows > 80 do table.remove(rows) end
  -- 图鉴次数：最近 10 个无条件查询；更远的只有在“搜索/到达半径”内才查，
  -- 其余留空（列表显示 ?），避免对整屏实体做托管查询。
  -- 只记录不抓的特殊个体：在扫描阶段就记录并跳过，否则它们永远不会被选中、
  -- 也就永远记录不到。
  if S.skipSpecial then
    for _, row in ipairs(rows) do
      if specialSkipped(row) then
        recordManual(row)
        if row.uuid then
          S.skipMarks = S.skipMarks or {}
          S.skipMarks["e" .. tostring(row.uuid)] = true
        end
      end
    end
  end

  local radiusLimit = S.radius or 30
  for index, row in ipairs(rows) do
    if index > 10 and (row.distance or 0) > radiusLimit then
      row.dex, row.dex_source = nil, "trimmed"
    elseif row.dex == nil and row.pet_id and row.pet_id > 0 then
      local handle
      pcall(function() handle = entityManager().GetEntity(row.entity_id) end)
      row.dex, row.dex_source = dexCount(row.pet_id, handle)
    end
  end
  S.scanCache.at = t0
  S.scanCache.radius = radius
  S.scanCache.rows = rows
  return rows, nil
end

-- 全图刷新点（静态地图对象） -------------------------------------------
local function worldId()
  local w = world()
  local city = 0
  pcall(function() city = tonumber(w.Instance.CurWorldId) or 0 end)
  if city <= 0 then pcall(function() city = tonumber(w.CurWorldId) or 0 end) end
  return city
end

local function mapService()
  local w = world()
  local service = nil
  pcall(function() service = w.service end)
  if not service then return nil end
  local map = nil
  pcall(function() map = service.map end)
  return map
end

local function typeOfName(name)
  local ok, value = pcall(function() return bigWorld().EWorldObjectType[name] end)
  if ok and value ~= nil then return value end
  return nil
end

-- 全图点位：由 C++ 从既有「大世界收集 / 全图扫描」数据注入。
-- 行格式 name|x|y|z|id|source，id<0 表示当前已加载的活体奇波（-entityId）。
local function parsePoints(text)
  local rows = {}
  for line in tostring(text or ""):gmatch("[^\n]+") do
    local name, x, y, z, id, source = line:match("^([^|]*)|([^|]*)|([^|]*)|([^|]*)|([^|]*)|([^|]*)$")
    if name and #name > 0 then
      local px, py, pz = tonumber(x), tonumber(y), tonumber(z)
      if px and py and pz and finite(px) and finite(py) and finite(pz) then
        rows[#rows + 1] = {
          name = name, x = px, y = py, z = pz,
          object_id = tonumber(id) or 0, source = source or "",
        }
      end
    end
  end
  return rows
end

local function pointKey(row)
  return "p:" .. tostring(row.object_id or 0)
end

-- 最近且未访问的点位；wanted 为空表示任意奇波。
local function pickPoint(wanted, origin, minDistance, staticOnly)
  local liveBest, liveDistance
  local staticBest, staticDistance
  local liveCount, staticCount = 0, 0
  for _, row in ipairs(S.points or {}) do
    if not S.visited[pointKey(row)] then
      local match = (#wanted == 0)
      if not match then
        for _, want in ipairs(wanted) do
          if row.name:find(want, 1, true) then match = true; break end
        end
      end
      if match then
        row.distance = distance(origin, row)
        if minDistance and row.distance < minDistance then match = false end
        local isLive = (row.source == "live_entity") or (tonumber(row.object_id) or 0) < 0
        if staticOnly and isLive then match = false end
        if isLive then
          liveCount = liveCount + 1
          if not liveDistance or row.distance < liveDistance then liveBest, liveDistance = row, row.distance end
        else
          staticCount = staticCount + 1
          if not staticDistance or row.distance < staticDistance then staticBest, staticDistance = row, row.distance end
        end
      end
    end
  end
  S.pointStats = {live = liveCount, placed = staticCount}
  return liveBest or staticBest
end

-- 打残：复用真实伤害元素（BOSS 只能打残，不能捕捉） -------------------
local function structArgument(parameterType)
  local ok, v = pcall(function() return parameterType:GetField("s_default", 80):GetValue(nil) end)
  if ok and v ~= nil then return v end
  return CS.System.Array.CreateInstance(parameterType, 1)[0]
end

local function parseElement(element, config, verify, refl)
  if not refl.parseReady then
    local methods = element:GetType():GetMethods(60)
    for i = 0, methods.Length - 1 do
      local c = methods[i]
      if tostring(c.Name) == "Parse" then
        local n = c:GetParameters().Length
        if n == 3 then refl.parseCurrent = c
        elseif n == 4 and not refl.parseLegacy then refl.parseLegacy = c end
      end
    end
    if refl.parseCurrent then
      local ok, pt = pcall(function() return refl.parseCurrent:GetParameters()[1].ParameterType end)
      if ok and pt then
        local built, v = pcall(structArgument, pt)
        if built then refl.parseArg1 = v; refl.hasParseArg1 = true end
      end
    end
    refl.parseReady = true
  end
  local flags = CS.System.Reflection.BindingFlags.Default
  local cur = refl.parseCurrent
  if cur then
    local args = CS.System.Array.CreateInstance(typeof(CS.System.Object), 3)
    args[0] = config; args[2] = verify
    if refl.hasParseArg1 then args[1] = refl.parseArg1 end
    local ok = pcall(function() return cur:Invoke(element, flags, nil, args, nil) end)
    if ok then return end
    args[1] = nil
    cur:Invoke(element, flags, nil, args, nil)
    return
  end
  local legacy = assert(refl.parseLegacy, "伤害元素 Parse 接口缺失")
  local args = CS.System.Array.CreateInstance(typeof(CS.System.Object), 4)
  args[0] = config; args[3] = verify
  local skill = CS.System.Array.CreateInstance(typeof(CS.System.Int32), 1); skill[0] = 0
  CS.System.Array.Copy(skill, 0, args, 1, 1)
  local src = CS.System.Array.CreateInstance(typeof(CS.System.UInt64), 1); src[0] = 0
  CS.System.Array.Copy(src, 0, args, 2, 1)
  legacy:Invoke(element, flags, nil, args, nil)
end

local function hitOnce(handle, me, md, refl)
  local BW = bigWorld()
  local pool = CS.Lens.Framework.ClassManager
  local config = refl.skillConfig or BW.SkillConfigManager.GetElement(ELEMENT_ID)
  if not (config and config.isValid) then error("技能元素不可用") end
  refl.skillConfig = config
  local damageElemType = refl.damageElemType or typeof(BW.DamageElement)
  refl.damageElemType = damageElemType
  local defaultCollision = refl.defaultCollision or BW.AddElementStruct.DEFAULT.collisionInfo
  refl.defaultCollision = defaultCollision
  local gmVerifyType = CS.Protocal.Cs.SkillVerifyType.SkillVerifyTypeGM
  local TimeUtility = CS.Azur.Gameplay.Core.Misc.TimeUtility

  local element = assert(pool.Get(damageElemType), "伤害元素池为空")
  local handedOff = false
  local ok, err = pcall(function()
    element.isRemote = false
    element.RemoveWhenSwitchClient = false
    element.uniqueId = 0
    element.parentUniqueId = 0
    element:SetExecutor(me, handle, me, nil)
    local verify = CS.CustomBattleVerifyInfo()
    verify.skillVerifyType = gmVerifyType
    verify.opTime = math.floor(TimeUtility.NowMillisecond)
    parseElement(element, config, verify, refl)
    element.numberLayers = 1
    element:SetCurrentCollisionInfo(defaultCollision)
    handedOff = true
    handle.entity:Execute(element)
  end)
  if not handedOff then pcall(function() pool.Free(element) end) end
  if not ok then error(err) end
end

-- 秒杀指定实体：每 tick 打一次，血量为 0 或实体消失即完成
local function killStep()
  local job = S.killing
  if not job then return nil end
  if job.tries >= 30 then return "giveup" end
  local handle
  pcall(function() handle = entityManager().GetEntity(job.entity_id) end)
  if not handle then return "gone" end
  local _, d = entityOf(handle)
  if not d then return "gone" end
  if specialKind(d) or starKind(job.name) then
    S.killing = nil          -- 特殊个体永不秒杀
    return "skipped"
  end
  local hp = 0
  pcall(function() hp = tonumber(d.aliveProperty.hp) or 0 end)
  if hp <= 0 then return "killed" end
  job.tries = job.tries + 1
  local me = entityManager().ControllingHeroEntity
  local ok, err = pcall(hitOnce, handle, me, d, S.refl)
  if not ok then
    S.killError = tostring(err)
    note("秒杀失败：" .. tostring(err))
    return "failed"
  end
  if job.tries % 5 == 0 then
    local hp2 = 0
    pcall(function() hp2 = tonumber(d.aliveProperty.hp) or 0 end)
    note(string.format("秒杀 %s：第 %d 次，HP %d", tostring(job.name or ""), job.tries, hp2))
  end
  return "hitting"
end

local function hpPercent(d, MFU)
  local ap = d and d.aliveProperty
  if not ap then return nil end
  local hp = tonumber(ap.hp)
  local total = tonumber(ap.TotalHp) or tonumber(ap.totalHp)
  if type(hp) ~= "number" then hp = toNumber(MFU, ap.hp) end
  if type(total) ~= "number" then total = toNumber(MFU, ap.TotalHp) end
  if not hp or not total or total <= 0 then return nil end
  return hp / total * 100, hp, total
end

-- 把表/对象的前若干个字段拼成 k=v,k=v（用于探测真实字段名）
local function dumpFields(value, limit)
  local parts = {}
  if value == nil then return "nil" end
  pcall(function()
    for key, field in pairs(value) do
      if #parts >= (limit or 12) then break end
      local ok, text = pcall(tostring, field)
      parts[#parts + 1] = tostring(key) .. "=" .. (ok and text or "?")
    end
  end)
  if #parts == 0 then
    -- 用户数据对象：按常见字段名试读
    for _, name in ipairs({"lv", "level", "obtainCount", "obtain_count", "catchTimes", "count", "num", "exp", "reportRewardTimes", "surveyCount"}) do
      local ok, v = pcall(function() return value[name] end)
      if ok and v ~= nil then parts[#parts + 1] = name .. "=" .. tostring(v) end
    end
  end
  return #parts > 0 and table.concat(parts, ",") or "empty"
end

-- LangString / 普通字符串统一转文本
local function langText(value)
  if value == nil then return nil end
  if type(value) == "string" then return #value > 0 and value or nil end
  local ok, text = pcall(function() return value.value end)
  if ok and type(text) == "string" and #text > 0 then return text end
  local ok2, text2 = pcall(function() return value.Value end)
  if ok2 and type(text2) == "string" and #text2 > 0 then return text2 end
  return nil
end

-- 道具中文名：多来源探测并缓存
-- 道具名查询会触发游戏弹窗（不存在物品类型），暂时停用，统一显示“星结卡<ID>”
local function itemName(_)
  return ""
end

-- 清点背包里的星结卡：先读背包容器，退化到按已知 ID 区间逐个查询。
local function pushBall(list, id, count, force)
  id, count = tonumber(id) or 0, tonumber(count) or 0
  if id <= 0 then return end
  if count <= 0 and not force then return end
  for _, row in ipairs(list) do
    if row.id == id then
      if count > row.count then row.count = count end
      return
    end
  end
  list[#list + 1] = {id = id, count = count, name = itemName(id)}
end

-- 固定要列出来的星结卡（即使背包里数量为 0）
local EXTRA_CARD_IDS = {1000091}

local function ballInventory()
  S.ballCache = S.ballCache or {}
  local tNow = now()
  if S.ballCache.at and (tNow - S.ballCache.at) < 30 and S.ballCache.list then
    return S.ballCache.list
  end
  local list = {}
  local bag = world() and world().BagMgr
  if bag then
    pcall(function()
      local dict = bag.m_items or bag.m_itemDic or bag.items
      if dict and dict.GetEnumerator then
        local it = dict:GetEnumerator()
        while it:MoveNext() do
          local entry = it.Current
          if entry then
            local id = tonumber(entry.Key) or tonumber(entry.value and entry.value.configId)
            local count = tonumber(entry.Value)
            if type(count) ~= "number" and entry.value then
              count = tonumber(entry.value.count) or tonumber(entry.value.num)
            end
            pushBall(list, id, count)
          end
        end
        if it.Dispose then pcall(function() it:Dispose() end) end
      end
    end)
    if #list == 0 then
      if S.cardProbe then
        -- 本会话已探测过：直接用结果，不再重复调用（每次调用都可能弹“不存在物品类型”）
        for _, row in ipairs(S.cardProbe) do list[#list + 1] = {id = row.id, count = row.count, name = row.name} end
      else
        -- 先查已知区间（每会话只查一次，结果缓存）；卡名查询已停用，不会再触发弹窗。
        local ids, seenIds = {}, {}
        for id = 1000001, 1000100 do ids[#ids + 1] = id; seenIds[id] = true end
        for _, id in ipairs(EXTRA_CARD_IDS) do
          if not seenIds[id] then seenIds[id] = true; ids[#ids + 1] = id end
        end
        for id in pairs(S.allowBalls or {}) do
          if not seenIds[id] then seenIds[id] = true; ids[#ids + 1] = id end
        end
        local manual = tonumber(S.ballOverride) or 0
        if manual > 0 and not seenIds[manual] then ids[#ids + 1] = manual end
        table.sort(ids)
        S.cardProbe = {}
        for _, id in ipairs(ids) do
          local n = 0
          pcall(function() n = tonumber(bag:getItemNumByItemId(id)) or 0 end)
          local forced = false
          for _, extra in ipairs(EXTRA_CARD_IDS) do if extra == id then forced = true; break end end
          if n > 0 or forced then
            pushBall(list, id, n, forced)
            S.cardProbe[#S.cardProbe + 1] = {id = id, count = n, name = ""}
          end
        end
      end
    end
  end
  table.sort(list, function(a, b) return a.id < b.id end)
  S.ballCache.at = tNow
  S.ballCache.list = list
  return list
end

-- 捕捉成功率：不同客户端方法名不同，逐个尝试；返回百分比或 nil

-- 只对“闪光类”目标可用的星结卡（闪彩卡 1000091 等）
local FLASH_ONLY_CARDS = {[1000091] = true}

local function cardUsableFor(id, target, forDisplay)
  if not FLASH_ONLY_CARDS[id] then return true end
  if forDisplay then return true end
  if not target then return false end
  local kind = tostring(target.special or "")
  return kind:find("闪光", 1, true) ~= nil
end

-- 选卡：手动指定 > 游戏当前选中 > 注册表里上次使用的卡
local function ballAllowed(id)
  if S.allowAllBalls then return true end
  return (S.allowBalls and S.allowBalls[id]) == true
end

-- 选卡顺序：手动（且被允许）→ 游戏当前（且被允许）→ 允许列表里数量最多的 → 注册表兜底
local function pickBall(target, forDisplay)
  local override = tonumber(S.ballOverride) or 0
  if override > 0 and ballAllowed(override) and cardUsableFor(override, target, forDisplay) then
    return override, "manual"
  end
  local mgr = catchManager()
  if mgr then
    local current = 0
    pcall(function() current = tonumber(mgr:GetCurrentCatchBallId()) or 0 end)
    if current > 0 and ballAllowed(current) and cardUsableFor(current, target, forDisplay) then
      return current, "current"
    end
  end
  local best, bestCount
  for _, row in ipairs(ballInventory()) do
    if ballAllowed(row.id) and row.count > 0 and cardUsableFor(row.id, target, forDisplay) then
      if not bestCount or row.count > bestCount then best, bestCount = row.id, row.count end
    end
  end
  if best then return best, "allowed" end
  local fallback = tonumber(S.ballFallback) or 0
  if fallback > 0 and ballAllowed(fallback) and cardUsableFor(fallback, target, forDisplay) then
    return fallback, "registry"
  end
  return 0, "blocked"
end

-- 捕捉协议（申请卡 → 提交捕获 → 确认结算，失败退卡） -------------------
local function captureState()
  S.cap = S.cap or {stage = "idle"}
  return S.cap
end

local function netApi()
  local L = GG("L_Net")
  if L and L.sendMessage then return L end
  return nil
end

local function send(id, label, payload, callback)
  local net = netApi()
  if not net then return false, "游戏协议通道不可用" end
  local ok, err = pcall(function()
    net:sendMessage(id, payload, callback, nil, {isMask = false})
  end)
  if not ok then return false, tostring(err) end
  note(label .. "：" .. tostring(id))
  return true
end

local function protoIds()
  local ok, ids = pcall(require, "proto.MsgGenCode")
  if not ok or not ids then return nil, "协议表不可用" end
  return ids
end

local function handleOf(row)
  if not row or not row.entity_id then return nil end
  local ok, h = pcall(function() return entityManager().GetEntity(row.entity_id) end)
  return ok and h or nil
end

local function beginCapture(row, waitSeconds)
  local cap = captureState()
  if cap.stage ~= "idle" and cap.stage ~= "done" and cap.stage ~= "failed" then
    return false, "上一次捕捉尚未结束"
  end
  if not row or not row.uuid then return false, "目标无效" end
  local ids, idError = protoIds()
  if not ids then return false, idError end
  if ids.CSProtoCatchPetCard ~= 11223 or ids.CSProtoCatchPet ~= 10714 or ids.CSProtoCatchPetPlayOver ~= 11224 then
    return false, "星结协议版本不匹配"
  end
  local mgr = catchManager()
  if not mgr then return false, "星结管理器不可用" end
  local ball, ballSource = pickBall(row)
  if not ball or ball <= 0 then
    if S.allowAllBalls == false then
      return false, "没有可用的星结卡（允许列表里数量都是 0，或手动卡不在允许列表）"
    end
    return false, "未取到星结卡 ID（可在捕捉页手动填写卡 ID）"
  end
  cap.ball_source = ballSource
  local bag = world().BagMgr
  if bag then
    local have = 0
    pcall(function() have = tonumber(bag:getItemNumByItemId(ball)) or 0 end)
    if have <= 0 then return false, "当前星结道具数量不足" end
    cap.ball_count = have
  end
  local petStore = G("L_PetStore")
  if petStore and petStore.checkPetBoxCanAdd then
    local canAdd = true
    pcall(function() canAdd = petStore:checkPetBoxCanAdd() == true end)
    if not canAdd then note("奇波仓库可能已满，仍尝试提交") end
  end
  local uuid = tonumber(row.uuid)
  if not uuid or math.type(uuid) ~= "integer" or tostring(uuid) ~= row.uuid then
    return false, "目标 UUID 无法无损转换为协议整数"
  end
  local rt = nil
  pcall(function() rt = mgr:GetRealTimePetCatchInstance() end)
  if rt then
    local active = false
    pcall(function() active = rt.IsActive == true end)
    if active then pcall(function() rt:Exit(false) end) end
  end

  S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
  S.stats.attempt = (S.stats.attempt or 0) + 1
  local freshBefore = dexCount(tonumber(row.pet_id) or 0, handleOf(row))
  cap.dex_before = freshBefore or tonumber(row.dex) or 0
  cap.ball_name = itemName(ball)
  cap.stage = "card"
  cap.uuid = uuid
  cap.ball = ball
  cap.key = nil
  cap.deadline = now() + bounded(waitSeconds, 12, 1, 30)
  cap.row = row
  local ok, err = send(ids.CSProtoCatchPetCard, "申请星结卡",
    {client_param = uuid, item_id = ball, is_create = true},
    function(rsp, code)
      if cap.stage ~= "card" then return end
      local c = tonumber(code) or 0
      if c ~= 0 then cap.stage = "failed"; cap.error = "申请星结卡被拒绝（" .. c .. "）"; return end
      if type(rsp) ~= "table" then cap.stage = "failed"; cap.error = "申请星结卡回包为空"; return end
      local key = tonumber(rsp.catch_key)
      if not key or key <= 0 then cap.stage = "failed"; cap.error = "服务器未返回有效星结卡凭据"; return end
      cap.key = key
      cap.stage = "pet"
      cap.deadline = now() + bounded(waitSeconds, 12, 1, 30)
      local em = entityManager()
      local h = em.GetEntity(row.entity_id)
      local _, d = entityOf(h)
      if not d or tostring(d.UUID) ~= row.uuid then
        -- 实体已变化：退还星结卡，避免白扣道具
        cap.stage = "refund"
        send(ids.CSProtoCatchPetCard, "归还未使用星结卡",
          {client_param = uuid, item_id = ball, is_create = false, catch_key = key},
          function() cap.stage = "failed"; cap.error = "目标已离开，星结卡已归还" end)
        return
      end
      local p = d:GetPosition()
      local payload = {
        tar_id = uuid, item_id = ball, catch_key = key,
        day_weather = tonumber(CS.System.Convert.ToInt32(
          CS.Lens.Gameplay.Modules.Azur.GameTime.GetServerPeriod())) or 0,
        position = {x = tonumber(p.x), y = tonumber(p.y), z = tonumber(p.z)},
      }
      send(ids.CSProtoCatchPet, "提交星结捕获", payload, function(rsp2, code2)
        local c2 = tonumber(code2) or 0
        if cap.stage ~= "pet" then return end
        if c2 ~= 0 then cap.stage = "failed"; cap.error = "提交星结被拒绝（" .. c2 .. "）"; return end
        local success = type(rsp2) == "table" and rsp2.success == true
        cap.success = success
        cap.guid = rsp2 and tostring(rsp2.guid or 0) or "0"
        cap.stage = "over"
        cap.deadline = now() + bounded(waitSeconds, 12, 1, 30)
        send(ids.CSProtoCatchPetPlayOver, "确认星结结算",
          {tar_id = uuid, day_weather = tonumber(CS.System.Convert.ToInt32(
            CS.Lens.Gameplay.Modules.Azur.GameTime.GetServerPeriod())) or 0},
          function(_, code3)
            local c3 = tonumber(code3) or 0
            if c3 ~= 0 then
              cap.stage = "done"
              cap.error = "结算确认被拒绝（" .. c3 .. "），捕获结果以服务器为准"
              return
            end
            cap.stage = "done"
            if not success then
              S.history = S.history or {}
              table.insert(S.history, 1, {
                t = os and os.date and os.date("%H:%M:%S") or "--:--:--",
                name = tostring(row and row.name or cap.uuid),
                before = cap.dex_before or 0,
                after = cap.dex_before or 0,
                ok = false,
                ball = cap.ball or 0,
                ballName = cap.ball_name or "",
                special = (cap.row and cap.row.special) or nil,
              })
              while #S.history > 50 do table.remove(S.history) end
            end
            if success then
              local caughtName = tostring(row and row.name or cap.uuid)
              S.dexCache = {}
              local before = tonumber(cap.dex_before) or 0
              local after = before + 1
              local petId = cap.row and tonumber(cap.row.pet_id) or 0
              if petId and petId > 0 then
                local counted = dexCount(petId, nil)
                -- 服务器的图鉴同步可能晚于结算包，读数还是旧值时至少按 +1 记，
                -- 避免历史里出现“3→3”。
                if counted then after = math.max(counted, before + 1) end
              end
              S.history = S.history or {}
              local record = {
                t = os and os.date and os.date("%H:%M:%S") or "--:--:--",
                name = caughtName,
                before = before,
                after = after,
                ok = true,
                ball = cap.ball or 0,
                ballName = cap.ball_name or "",
                special = (cap.row and cap.row.special) or nil,
              }
              table.insert(S.history, 1, record)
              while #S.history > 50 do table.remove(S.history) end
              -- 捕捉后立即强制重读图鉴（必要时 1 秒后重试，最多 5 次）
              if petId and petId > 0 then
                S.dexReflow = {petId = petId, row = record, before = before, tries = 0, at = now() + 1}
              end
              note("星结成功：" .. caughtName)
            else
              cap.error = "服务器返回星结未成功：" .. tostring(row.name or row.uuid)
            end
          end)
      end)
    end)
  if not ok then
    cap.stage = "idle"
    return false, tostring(err)
  end
  return true, nil
end

local function advanceCapture()
  local cap = captureState()
  if cap.stage == "idle" or cap.stage == "done" or cap.stage == "failed" then return nil end
  if now() > (cap.deadline or 0) then
    local stage = cap.stage
    cap.stage = "failed"
    cap.error = "星结协议等待回包超时（" .. tostring(stage) .. "），未重复提交"
    return cap.error
  end
  return nil
end

-- 主状态机 ---------------------------------------------------------------
local function phaseReset()
  S.phase = "idle"
  S.target = nil
  S.weakenHits = 0
  S.nextWeaken = 0
end

local function targetKey(row)
  if not row then return "" end
  if row.uuid then return "u:" .. tostring(row.uuid) end
  if row.object_id then return "p:" .. tostring(row.object_id) end
  return ""
end

-- 返回 row, err, detail。detail 说明“为什么一个都没选出来”，便于界面直接显示。
-- 特殊个体优先：在大范围（默认 150m）内找闪光/异色/星彩，跳过已访问与 BOSS
local function pickSpecial(radius)
  local limit = math.max(radius, 150)
  local rows = scanNear(limit)
  local best, bestDistance
  for _, row in ipairs(rows) do
    local key = row.uuid and ("e" .. tostring(row.uuid)) or nil
    if row.special and not (key and S.visited[key]) and not (row.boss and S.skipBoss) then
      if not bestDistance or (row.distance or 0) < bestDistance then best, bestDistance = row, row.distance or 0 end
    end
  end
  return best
end

-- 只挑图鉴未满的（用于“指定全图也抓未满”这条路径：它必须真正看图鉴，
-- 不能被指定全图模式的 ignoreDex 关掉过滤）
local function pickUnfilled(radius, dexLimit, allowUnknown)
  local rows = scanNear(radius)
  local best, bestDistance
  for _, row in ipairs(rows) do
    local key = row.uuid and ("e" .. tostring(row.uuid)) or nil
    if not entityBlocked(row) and not (row.boss and S.skipBoss) then
      local open
      if row.dex ~= nil then open = row.dex < dexLimit
      else open = allowUnknown and true or false end
      if open and (not bestDistance or (row.distance or 0) < bestDistance) then
        best, bestDistance = row, row.distance or 0
      end
    end
  end
  return best
end

local function pickNear(radius, dexLimit, allowUnknown, weakenBoss)
  local rows, err = scanNear(radius)
  if err then return nil, err end
  local origin = playerPosition()
  local t = now()
  local cooled, full, blocked, airborne = 0, 0, 0, 0
  local specialBest, specialDistance
  local originY = origin and origin.y or 0
  for _, row in ipairs(rows) do
    local entityKey = row.uuid and ("e" .. tostring(row.uuid)) or nil
    local untilTime = S.cooldown[row.uuid]
    if entityBlocked(row) then
      blocked = blocked + 1
    elseif row.boss and S.skipBoss then
      blocked = blocked + 1
    elseif row.special then
      -- 特殊个体无视图鉴上限，且优先级最高
      if not specialDistance or (row.distance or 0) < specialDistance then
        specialBest, specialDistance = row, row.distance or 0
      end
    elseif S.skipAir and math.abs((row.y or originY) - originY) > 12 then
      airborne = airborne + 1
    elseif untilTime and t < untilTime then
      cooled = cooled + 1
    elseif (not row.catchable) and row.boss then
      -- 只有 BOSS 必须先打残；普通奇波即使接口返回不可捕捉也照常尝试（结果由服务器裁决）。
      blocked = blocked + 1
    else
      local dex = row.dex
      local done = false
      if dex ~= nil and not S.ignoreDex then done = dex >= dexLimit end
      if dex == nil and not allowUnknown then done = true end
      if done then full = full + 1 else return row, nil, nil end
    end
  end
  if specialBest then return specialBest end
  -- 先挑“站在这里就能抓”的（≤ ARRIVE_RADIUS），避免刚落地就飞走
  local closeBest, closeDistance
  for _, row in ipairs(rows) do
    local key = row.uuid and ("e" .. tostring(row.uuid)) or nil
    if (row.distance or 0) <= ARRIVE_RADIUS and not entityBlocked(row)
       and not (row.boss and S.skipBoss) then
      local full = (not S.ignoreDex) and row.dex ~= nil and row.dex >= dexLimit
      if not full and (not closeDistance or (row.distance or 0) < closeDistance) then
        closeBest, closeDistance = row, row.distance or 0
      end
    end
  end
  if closeBest then return closeBest end
  if #rows == 0 then return nil, nil, "半径内没有奇波" end
  return nil, nil, string.format("附近 %d 只：冷却 %d · 图鉴已满 %d · 不可捕捉 %d · 空中 %d",
    #rows, cooled, full, blocked, airborne)
end

local function pickSpawn(targets, origin)
  local rows, err = scanSpawnPoints(targets, origin)
  if err then return nil, err, rows end
  for _, row in ipairs(rows) do
    if not S.visited[targetKey(row)] then return row, nil, rows end
  end
  -- 刷新点名称与奇波名对不上时（不同客户端的表结构差异），退化为按刷新点顺序巡点：
  -- 到达后仍会按名称实体匹配，命中才捕捉，未命中的点会被标记为已访问。
  if #rows == 0 then
    local candidates = S.spawnAll or {}
    for _, row in ipairs(candidates) do
      if not S.visited[targetKey(row)] then return row, nil, rows end
    end
  end
  return nil, nil, rows
end

local installToastFilter

function S.tick(mode, radius, dexLimit, waitSeconds, weaken, hpPct, allowUnknown, arrived, targets, points, ballFallback, ballOverride, world, tpDelay, capDelay, skipAir, ballList, skipBoss, pointOnce, killNonSpecial, killDexFull, mapUnfilled, requireCatchable, muteToasts, killOthers, killSkipUnfilled, skipSpecial, specialMask, killHits, killRadius)
  local okAll, ret = pcall(function()
    radius = bounded(radius, 25, 1, 120)
    dexLimit = 5   -- 固定 5：图鉴未满模式每物种抓 5 只；指定全图不受限制
    waitSeconds = bounded(waitSeconds, 12, 1, 30)
    weaken = flag(weaken)
    hpPct = bounded(hpPct, 15, 5, 60)
    allowUnknown = flag(allowUnknown)
    -- C++ 传 0/1；字符串形式也接受，避免调用方改动参数类型后模式静默失效。
    local modeNumber = tonumber(mode)
    if mode == "map" or modeNumber == 1 then mode = "map"
    elseif mode == "dex" or modeNumber == 2 then mode = "dex"
    else mode = "near" end
    S.mode = mode
    local nameList = {}
    for item in tostring(targets or ""):gmatch("[^\n]+") do
      item = item:gsub("^%s+", ""):gsub("%s+$", "")
      if #item > 0 then nameList[#nameList + 1] = item end
    end
    S.wanted = nameList
    S.ignoreDex = (mode == "map")   -- 指定全图：用户显式指定的目标不受图鉴上限限制
    S.points = parsePoints(points)
    S.ballFallback = tonumber(ballFallback) or 0
    S.ballOverride = tonumber(ballOverride) or 0
    S.tpDelay = bounded(tpDelay, 1.5, 0, 15)
    S.capDelay = bounded(capDelay, 3, 0, 60)
    S.skipAir = flag(skipAir)
    S.skipBoss = skipBoss == nil or flag(skipBoss)
    S.radius = radius
    -- 指定全图模式不受“图鉴次数上限”约束（用户点名要抓的就必须抓）
    S.ignoreDex = (mode == "map")
    S.pointOnce = pointOnce == nil or flag(pointOnce)
    S.enabled = true   -- 走到这里说明 C++ 正在驱动捕捉；快照据此决定是否允许扫描
    S.killNonSpecial = flag(killNonSpecial)
    S.killDexFull = flag(killDexFull)
    S.mapUnfilled = flag(mapUnfilled)
    S.requireCatchable = (requireCatchable == nil) or flag(requireCatchable)
    S.muteAllToasts = (muteToasts == nil) or flag(muteToasts)
    S.killOthers = flag(killOthers)
    S.killSkipUnfilled = (killSkipUnfilled == nil) or flag(killSkipUnfilled)
    S.skipSpecial = flag(skipSpecial)
    if not S.skipSpecial then S.skipMarks = {} end   -- 关闭后立刻恢复正常抓取
    S.specialMask = tonumber(specialMask) or 0
    S.killHits = math.max(1, math.min(10, tonumber(killHits) or 3))
    S.killRadius = math.max(5, math.min(60, tonumber(killRadius) or 20))
    if not S.toastFiltered then installToastFilter() end
    S.allowBalls = {}
    local anyAllowed = false
    for token in tostring(ballList or ""):gmatch("[^,%s]+") do
      local id = tonumber(token)
      if id and id > 0 then S.allowBalls[id] = true; anyAllowed = true end
    end
    S.allowAllBalls = not anyAllowed
    local worldNow = tonumber(world) or 0
    if worldNow > 0 and S.world and S.world ~= worldNow then
      -- 换图：上一张图的 visited 不能沿用到新图。
      S.visited = {}
      S.flagsCache = {}
      S.nearMark = {}
      S.tpDone = {}
      S.tpLog = {}
      S.failCount = {}
      S.dexCache = {}
      S.scanCache = {}
      S.snapCache = {}
      S.uiRows = nil
      S.target = nil
      S.phase = "idle"
      S.arrived_at = nil
    end
    if worldNow > 0 then S.world = worldNow end

    -- 1) 进行中的星结协议优先：只观察回包，绝不重复提交。
    local cap = captureState()
    local timeout = advanceCapture()
    if timeout then return "ERR|" .. clean(timeout) end
    if cap.stage == "card" or cap.stage == "pet" or cap.stage == "over" or cap.stage == "refund" then
      return "busy|星结协议：" .. tostring(cap.stage)
    end
    if cap.stage == "failed" then
      S.uiRows = scanNear(60)
      S.dexCache = {}
      local why = cap.error or "星结失败"
      S.capture_after = now() + (S.capDelay or 0)
      if cap.uuid then S.cooldown[tostring(cap.uuid)] = now() + 10 end
      cap.stage = "idle"
      phaseReset()
      return "ERR|" .. clean(why)
    end
    if cap.stage == "done" then
      S.capture_after = now() + (S.capDelay or 0)
      local success = cap.success
      local why = cap.error
      if cap.uuid then
        local key = tostring(cap.uuid)
        S.failCount = S.failCount or {}
        if success then
          S.cooldown[key] = now() + 3
          S.failCount[key] = nil
          S.visited["e" .. key] = true
          S.retry = nil
          S.uiRows = scanNear(60)
        else
          local tries = (S.failCount[key] or 0) + 1
          S.failCount[key] = tries
          local fatal = (why or ""):find("不可星结", 1, true) or (why or ""):find("不可捕捉", 1, true)
                        or (why or ""):find("无法星结", 1, true)
          if fatal then
            S.visited["e" .. key] = true
            S.failCount[key] = nil
            note("服务器判定不可星结，放弃该目标")
          elseif tries < 5 then
            -- 锁定这只：等「两次捕捉间隔」后原地重试，不切换目标
            S.retry = {
              uuid = key,
              entity_id = cap.row and cap.row.entity_id or nil,
              name = cap.row and cap.row.name or "",
              at = now() + (S.capDelay or 3),
              tries = tries,
            }
          else
            S.cooldown[key] = now() + (S.capDelay or 3)
            S.visited["e" .. key] = true           -- 连续 3 次失败才放弃
            S.failCount[key] = nil
          end
        end
      end
      -- 无论成功失败都清空图鉴缓存：下一次扫描改用服务器最新次数，
      -- 否则列表会停留在旧值（之前 TTL 60 秒，看起来像“不刷新”）。
      S.dexCache = {}
      cap.stage = "idle"
      phaseReset()
      S.stats = S.stats or {attempt = 0, ok = 0, fail = 0, last = ""}
      if success then
        S.stats.ok = (S.stats.ok or 0) + 1
        if cap.row and cap.row.special then
          S.specialStats = S.specialStats or {}
          S.specialStats[cap.row.special] = (S.specialStats[cap.row.special] or 0) + 1
        end
        return "idle|星结成功"
      end
      S.stats.fail = (S.stats.fail or 0) + 1
      S.stats.last = clean(why or "星结未成功")
      return "ERR|" .. clean(why or "星结未成功")
    end

    -- 2) 基础状态
    local origin = playerPosition()
    if not origin then return "idle|尚未进入大世界" end
    local em = entityManager()
    local me, md = entityOf(em.ControllingHeroEntity)
    if not md then me, md = entityOf(em.MainPlayer) end
    if not md then return "idle|等待玩家实体" end

    -- 到达后实体 id 可能已变化：丢弃旧目标重新选择。
    if S.dexReflow and now() >= S.dexReflow.at then
      local petId = S.dexReflow.petId
      S.dexCache = S.dexCache or {}
      S.dexCache["p" .. tostring(petId)] = nil
      local value = dexCount(petId, nil)
      if value and value > (S.dexReflow.before or 0) then
        if S.dexReflow.row then S.dexReflow.row.after = value end
        S.dexReflow = nil
      else
        S.dexReflow.tries = (S.dexReflow.tries or 0) + 1
        if S.dexReflow.tries >= 5 then
          S.dexReflow = nil
        else
          S.dexReflow.at = now() + 1
        end
      end
    end
    if arrived then
      -- 传送结束（成功或超时）都把这个点位记为已访问，避免在同一处反复传送。
      if S.target and S.target.object_id and S.pointOnce ~= false then S.visited[pointKey(S.target)] = true end
      -- 活体目标：标记“已传送过”，避免再次把它当瞬移目标；但不禁用捕捉。
      if S.target and S.target.uuid and not S.target.object_id then
        S.tpDone = S.tpDone or {}
        S.tpDone["e" .. tostring(S.target.uuid)] = true
      end
      -- 如果“到达”之后离它还是很远，说明这次传送没成功（被拒/超时），
      -- 必须放弃这只，否则会在同一个目标上反复瞬移（尝试数永远是 0）。
      if S.target and S.target.uuid and not S.target.object_id then
        local here = playerPosition()
        if here and distance(here, S.target) > ARRIVE_RADIUS + 2 then
          S.visited["e" .. tostring(S.target.uuid)] = true
          S.transportFails = (S.transportFails or 0) + 1
          note("传送未到位，放弃目标：" .. tostring(S.target.name or ""))
        end
      end
      -- 注意：活体目标这里不能标记已访问，否则落地后它会被跳过、永远不抓。
      -- 活体的 visited 只在“捕捉成功”或“连续失败 5 次放弃”时才写。
      -- 记录“传送到过哪些点”（点位名 + 坐标，最多 200 条）
      do
        local point = S.target or {}
        S.tpCount = (S.tpCount or 0) + 1
        S.tpLog = S.tpLog or {}
        table.insert(S.tpLog, 1, string.format("%s @ %.0f,%.0f",
          tostring(point.name or "点位"), tonumber(point.x) or 0, tonumber(point.z) or 0))
        while #S.tpLog > 200 do table.remove(S.tpLog) end
      end
      -- 站在这个点上时，6m 内的奇波都视为已传送（同一批不用逐个再跳）
      do
        local origin = playerPosition()
        if origin then
          S.nearMark = S.nearMark or {}
          S.forcedSpecial = S.forcedSpecial or {}
          S.uiRows = scanNear(60)   -- 落地扫一次：界面列表就以这次为准
          local pointKind = starKind(S.target and S.target.name or nil)
          for _, near in ipairs(scanNear(12)) do
            if (near.distance or 999) <= 6 and near.uuid then
              S.nearMark["e" .. tostring(near.uuid)] = true
              if pointKind then S.forcedSpecial[near.entity_id] = pointKind end
            end
          end
        end
      end
      S.target = nil
      S.phase = "idle"
      S.weakenHits = 0
      S.arrived_at = now()
      S.teleport_after = now() + (S.tpDelay or 0)
    end
    if S.teleport_after and now() < S.teleport_after then
      return string.format("busy|已到达，等待瞬移延迟 %.1fs", S.teleport_after - now())
    end

    -- 3) 打残（BOSS 不可直接捕捉）
    if S.phase == "weaken" and S.target then
      local h = em.GetEntity(S.target.entity_id)
      local _, d = entityOf(h)
      if not d then
        S.target = nil
        S.phase = "idle"
      else
        if tryCatchable(h, me) then
          S.phase = "acquire"
        else
          local pct = hpPercent(d, CS.Lens.Gameplay.Utility.MyFloatUtility)
          if pct and pct <= hpPct then
            S.cooldown[S.target.uuid] = now() + 10
            S.target = nil
            S.phase = "idle"
            return "ERR|目标血量已低于打残阈值但仍不可捕捉，换下一个"
          end
          if now() >= (S.nextWeaken or 0) then
            S.nextWeaken = now() + WEAKEN_INTERVAL
            S.weakenHits = (S.weakenHits or 0) + 1
            if S.weakenHits > MAX_WEAKEN_HITS then
              S.cooldown[S.target.uuid] = now() + 10
              S.target = nil
              S.phase = "idle"
              return "ERR|打残次数超限，换下一个目标"
            end
            local okHit, hitErr = pcall(hitOnce, h, me, d, S.refl)
            if not okHit then
              S.target = nil
              S.phase = "idle"
              return "ERR|打残失败：" .. clean(hitErr)
            end
          end
          return "busy|打残 " .. tostring(S.target.name or "") .. "（第 " .. tostring(S.weakenHits or 0) .. " 次）"
        end
      end
    end

    -- 3.5) 捕捉冷却期间原地等待，不要急着瞬移（否则冷却还没结束就已经飞到下一个点）
    if now() < (S.capture_after or 0) and (S.phase == "idle" or S.phase == "acquire") then
      return string.format("busy|等待捕捉间隔 %.1fs", S.capture_after - now())
    end

    -- 3.4) BOSS 保护：附近有 BOSS 时暂停一切动作（不抓、不杀、不瞬移），
    --      避免误入 BOSS 区域被战斗锁住/来回传送。
    if S.skipBoss then
      local bossNear
      for _, near in ipairs(scanNear(25)) do
        if near.boss then bossNear = near; break end
      end
      if bossNear then
        S.target = nil
        S.phase = "idle"
        return string.format("busy|附近有 BOSS（%s），暂停捕捉", tostring(bossNear.name or ""))
      end
    end

    -- 3.5) 批量秒杀：一次把队列里所有目标各打一轮（每 tick 一轮，直至清空）
    if S.killQueue and #S.killQueue > 0 then
      local me = entityManager().ControllingHeroEntity
      local hitsPerTarget = math.max(1, math.min(10, tonumber(S.killHits) or 3))
      local keep, killed, gone, giveup = {}, 0, 0, 0
      local killedSpots = {}
      for _, job in ipairs(S.killQueue) do
        local handle
        pcall(function() handle = entityManager().GetEntity(job.entity_id) end)
        if not handle then
          gone = gone + 1
        else
          local _, d = entityOf(handle)
          local hp = d and tonumber(d.aliveProperty.hp) or 0
          if not d then
            gone = gone + 1
          elseif hp <= 0 then
            killed = killed + 1
            killedSpots[#killedSpots + 1] = {x = job.x, z = job.z}
          else
            for _ = 1, hitsPerTarget do
              local ok = pcall(hitOnce, handle, me, d, S.refl)
              if not ok then note("秒杀失败：" .. tostring(S.killError or "")) break end
              hp = tonumber(d.aliveProperty.hp) or 0
              if hp <= 0 then break end
            end
            if hp <= 0 then
              killed = killed + 1
              killedSpots[#killedSpots + 1] = {x = job.x, z = job.z}
            else
              job.tries = (job.tries or 0) + 1
              if job.tries >= 30 then giveup = giveup + 1 else keep[#keep + 1] = job end
            end
          end
        end
      end
      S.killQueue = keep
      if killed > 0 then
        S.killCount = (S.killCount or 0) + killed
        -- 被清掉的目标附近点位也算“去过”，避免又瞬移回刚清空的地方
        local marks = killedSpots or {}
        for _, spot in ipairs(marks) do
          for _, point in ipairs(S.points or {}) do
            if math.abs((point.x or 0) - (spot.x or 0)) <= 15
               and math.abs((point.z or 0) - (spot.z or 0)) <= 15 then
              S.visited[pointKey(point)] = true
            end
          end
        end
        note(string.format("批量秒杀 %d 只（累计 %d）", killed, S.killCount))
      end
      if giveup > 0 then note(string.format("有 %d 只打满 30 次仍未击杀，已放弃", giveup)) end
      if #keep > 0 then
        return string.format("busy|批量秒杀中，剩余 %d 只", #keep)
      end
    end

    -- 3.6) 有挂起的重试目标：原地等间隔后重试同一只，绝不切换目标
    if S.retry then
      if now() < S.retry.at then
        return string.format("busy|等待重试 %s（第 %d/5 次）%.1fs", S.retry.name, S.retry.tries, S.retry.at - now())
      end
      local handle
      pcall(function() handle = entityManager().GetEntity(S.retry.entity_id) end)
      local fresh = handle and rowFromHandle(handle, origin, true)
      if fresh then
        fresh.dex = fresh.dex or 0
        S.target = fresh
        S.retry = nil
        S.phase = (fresh.distance or 0) > ARRIVE_RADIUS and "idle" or "acquire"
        if S.phase == "idle" then
          return string.format("goto|%.2f|%.2f|%.2f", fresh.x, fresh.y, fresh.z)
        end
      else
        -- 实体已经不在了：放弃这次重试
        S.retry = nil
      end
    end

    -- 4) 选择目标：先看半径内已加载的活体，再退到全图点位
    if S.phase == "idle" or not S.target then
      local row
      if mode == "map" then
        if #nameList == 0 then return "idle|请先选择要捕捉的奇波名称" end
        -- 指定全图只抓“你点名的”奇波：先在同名活体里挑（特殊个体优先 → 未满优先 → 最近），
        -- 不再把未选中的奇波当目标。
        local function matchesWanted(candidate)
          if not candidate.name then return false end
          for _, want in ipairs(nameList) do
            if candidate.name:find(want, 1, true) then return true end
          end
          return false
        end
        local namedRows = {}
        for _, candidate in ipairs(scanNear(math.max(radius, 120))) do
          local key = candidate.uuid and ("e" .. tostring(candidate.uuid)) or nil
          -- 点名目标 + 特殊个体（闪光/异色/星彩）都抓；其它未选中的普通奇波不抓
          local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
          if (matchesWanted(candidate) or candidate.special)
             and not captured and not (candidate.boss and S.skipBoss) then
            namedRows[#namedRows + 1] = candidate
          end
        end
        -- ① 同名里的特殊个体优先抓
        for _, candidate in ipairs(namedRows) do
          if candidate.special and not entityBlocked(candidate)
             and (not row or (candidate.distance or 0) < (row.distance or 0)) then row = candidate end
        end
        -- ② 开关打开时：同名里“非特殊”的直接秒杀（优先于抓未满/任意同名）
        if not row and S.killNonSpecial then
          local victim
          for _, candidate in ipairs(namedRows) do
            local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
            if not candidate.special and not captured
               and (not victim or (candidate.distance or 0) < (victim.distance or 0)) then victim = candidate end
          end
          if victim then
            if (victim.distance or 0) > 20 then
              return string.format("goto|%.2f|%.2f|%.2f", victim.x, victim.y, victim.z)
            end
            S.killQueue = {}
            for _, candidate in ipairs(scanNear(S.killRadius or 20)) do
              local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
              if (not candidate.special) and (not captured) and (candidate.hostile ~= false) and not (candidate.boss and S.skipBoss) then
                for _, want in ipairs(nameList) do
                  if candidate.name and candidate.name:find(want, 1, true) then
                    S.visited["e" .. tostring(candidate.uuid)] = true
                    S.killQueue[#S.killQueue + 1] = {entity_id = candidate.entity_id, name = candidate.name, tries = 0, x = candidate.x, z = candidate.z}
                    break
                  end
                end
              end
            end
            if #S.killQueue > 0 then
              note(string.format("批量秒杀（点名非特殊）：%d 只", #S.killQueue))
              return string.format("busy|批量秒杀 %d 只", #S.killQueue)
            end
          end
        end
        -- ③ 其余情况：抓未满的 / 任意同名
        if not row then
          for _, candidate in ipairs(namedRows) do
            local open = candidate.dex == nil or candidate.dex < 5
            if open and not entityBlocked(candidate)
               and (not row or (candidate.distance or 0) < (row.distance or 0)) then row = candidate end
          end
        end
        if not row then
          for _, candidate in ipairs(namedRows) do
            if not entityBlocked(candidate) then row = candidate; break end
          end
        end
        -- 开关：指定全图时也顺手抓“图鉴未满”的其它奇波
        if not row and S.mapUnfilled then
          row = pickUnfilled(math.max(radius, 60), 5, allowUnknown)
        end
        -- 开关：指定全图里秒杀“非目标 + 非特殊”的其它个体（图鉴满的自然也在内）
        if not row and S.killOthers then
          local victim
          for _, candidate in ipairs(scanNear(math.max(radius, 60))) do
            local isNamed = false
            for _, want in ipairs(nameList) do
              if candidate.name and candidate.name:find(want, 1, true) then isNamed = true; break end
            end
            local dexFull = candidate.dex ~= nil and candidate.dex >= 5
            local keepBecauseUnfilled = S.killSkipUnfilled and not dexFull
            local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
            local killThis = (not candidate.special) and (not captured)
                             and (not (candidate.boss and S.skipBoss))
                             and (not isNamed)             -- 点名的默认不杀
                             and (not keepBecauseUnfilled) -- 图鉴没满的默认不杀
            if killThis then
              if not victim or (candidate.distance or 0) < (victim.distance or 0) then victim = candidate end
            end
          end
          if victim then
            if (victim.distance or 0) > 20 then
              return string.format("goto|%.2f|%.2f|%.2f", victim.x, victim.y, victim.z)
            end
            -- 一次把 20m 内所有符合条件的都收进队列，批量清场
            S.killQueue = {}
            for _, candidate in ipairs(scanNear(S.killRadius or 20)) do
              local captured = candidate.uuid and S.visited["e" .. tostring(candidate.uuid)]
              local named = false
              for _, want in ipairs(nameList) do
                if candidate.name and candidate.name:find(want, 1, true) then named = true; break end
              end
              local dexFull = candidate.dex ~= nil and candidate.dex >= 5
              local keepBecauseUnfilled = S.killSkipUnfilled and not dexFull
              if (not candidate.special) and (not captured) and (candidate.hostile ~= false) and (not (candidate.boss and S.skipBoss))
                 and (not named) and (not keepBecauseUnfilled) and (candidate.distance or 999) <= (S.killRadius or 20) and (candidate.hostile ~= false) then
                S.visited["e" .. tostring(candidate.uuid)] = true
                S.killQueue[#S.killQueue + 1] = {entity_id = candidate.entity_id, name = candidate.name, tries = 0, x = candidate.x, z = candidate.z}
              end
            end
            if #S.killQueue > 0 then
              note(string.format("批量秒杀开始：%d 只", #S.killQueue))
              return string.format("busy|批量秒杀 %d 只", #S.killQueue)
            end
          end
        end
        if not row then row = pickPoint(nameList, origin) end
        if not row then
          -- 还没有同名点位：退到“任意未访问点位”，全图挨个瞬移过去找
          row = pickPoint({}, origin, nil, true)   -- 指定全图漫游时只走刷新点/栖息区
        end
        if not row then
          if #(S.points or {}) > 0 and now() >= (S.rescan_at or 0) then
            S.visited = {}
            S.rescan_at = now() + 5
            return string.format("rescan|目标点位已走完（上一轮 %d 个），重新扫描全图", #(S.points or {}))
          end
          return string.format("idle|全图点位都走过了（%d 个），重新扫描中", #(S.points or {}))
        end
      else
        if S.killDexFull then
          for _, candidate in ipairs(scanNear(radius)) do
            local key = candidate.uuid and ("e" .. tostring(candidate.uuid)) or nil
            if candidate.dex ~= nil and candidate.dex >= dexLimit
               and not (key and S.visited[key]) and not candidate.special
               and (candidate.distance or 999) <= (S.killRadius or 20) and (candidate.hostile ~= false) then
              S.killQueue = {}
              for _, other in ipairs(scanNear(S.killRadius or 20)) do
                local otherKey = other.uuid and ("e" .. tostring(other.uuid)) or nil
                if other.dex ~= nil and other.dex >= dexLimit and not other.special
                   and not (otherKey and S.visited[otherKey]) and (other.hostile ~= false) and not (other.boss and S.skipBoss) then
                  S.visited["e" .. tostring(other.uuid)] = true
                  S.killQueue[#S.killQueue + 1] = {entity_id = other.entity_id, name = other.name, tries = 0, x = other.x, z = other.z}
                end
              end
              if #S.killQueue > 0 then
                note(string.format("批量秒杀（图鉴已满）：%d 只", #S.killQueue))
                return string.format("busy|批量秒杀 %d 只", #S.killQueue)
              end
            end
          end
        end
        local live, err, detail = pickSpecial(radius) ~= nil and pickSpecial(radius) or pickNear(radius, dexLimit, allowUnknown, weaken)
        if err then return "ERR|" .. clean(err) end
        if not live and mode == "dex" then
          -- 半径内没有未满的：先扩一圈（最多 2 倍半径）找，避免为了远处的点位放弃眼前的目标
          live = pickNear(math.min(radius * 2, 120), dexLimit, allowUnknown, weaken)
        end
        row = live
        if not row then
          -- 半径内没有可抓的（包括图鉴已满），就退到全图最近的未访问点位，
          -- 不再因为“25m 内没有”而停在原地。
          row = pickPoint({}, origin, radius)
          if not row then
            phaseReset()
            -- 一轮点位已经全部访问过：清空 visited 并请求重新扫描，形成
            -- “扫描 → 按远近依次瞬移 → 扫完再扫一次”的循环。
            if #(S.points or {}) > 0 and now() >= (S.rescan_at or 0) then
              S.visited = {}
              S.rescan_at = now() + 20
              return string.format("rescan|点位已走完（上一轮 %d 个），重新扫描全图", #(S.points or {}))
            end
            if mode == "dex" then
              return string.format("idle|全图图鉴未满的目标已走完（点位 %d 个）", #(S.points or {}))
            end
            return string.format("idle|没有需要捕捉的奇波（%s；点位 %d 个）",
              detail or "无候选", #(S.points or {}))
          end
        end
      end
      S.target = row
      if (row.distance or 0) > ARRIVE_RADIUS then
        if now() < (S.next_tp_at or 0) then
          return string.format("busy|等待瞬移间隔 %.1fs", S.next_tp_at - now())
        end
        S.next_tp_at = now() + (S.tpDelay or 0)
        S.phase = "travel"
        return string.format("goto|%.2f|%.2f|%.2f", row.x, row.y, row.z)
      end
      if not row.uuid then S.visited[pointKey(row)] = true end
      S.phase = "acquire"
    end

    -- 5) 提交星结：活体目标直接校验；点位目标先按名称（或最近可用）找实体
    local row = S.target
    if not row then return "idle" end
    if not row.uuid or row.object_id then
      -- 点位来自已加载活体（id<0 = -entityId）时直接定位，避免再依赖一次实体扫描。
      if row.object_id and row.object_id < 0 then
        local direct = em.GetEntity(-row.object_id)
        local live = direct and rowFromHandle(direct, origin, true)
        if live and live.catchable ~= false then
          if S.mode ~= "map" or nameAllowed(live.name) or live.special then
            S.target = live
            S.visited[pointKey(row)] = true
            row = live
          else
            -- 指定全图：这个点位上的怪不是点名目标，跳过
            S.visited[pointKey(row)] = true
            S.target = nil
            S.phase = "idle"
            return "idle|点位上的奇波不是指定目标，继续寻找"
          end
        end
      end
      if not row.uuid or row.object_id then
      -- 静态刷新点是一整片区域，落地后用更大的半径找实体；活体点位不需要。
      local rows = scanNear(math.max(radius + 40, 120))
      local match
      if #nameList > 0 then
        for _, candidate in ipairs(rows) do
          if candidate.name_known then
            for _, want in ipairs(nameList) do
              if candidate.name:find(want, 1, true) then match = candidate; break end
            end
          end
          if match then break end
        end
      else
        for _, candidate in ipairs(rows) do
          local full = (not S.ignoreDex) and candidate.dex ~= nil and candidate.dex >= dexLimit
          if not full and (candidate.catchable or not candidate.boss) then match = candidate; break end
        end
        if not match then
          for _, candidate in ipairs(rows) do
            local full = (not S.ignoreDex) and candidate.dex ~= nil and candidate.dex >= dexLimit
            if not full and candidate.boss and weaken then match = candidate; break end
          end
        end
      end
      if not match then
        if now() - (S.arrived_at or 0) < 1.5 then return "busy|等待奇波加载" end
        S.visited[pointKey(row)] = true
        S.target = nil
        S.phase = "idle"
        return "idle|点位附近没有可捕捉的奇波，标记已访问"
      end
      S.target = match
      S.visited[pointKey(row)] = true
      row = match
      end
    end
    local h = em.GetEntity(row.entity_id)
    local _, d = entityOf(h)
    if not d or tostring(d.UUID) ~= tostring(row.uuid) then
      S.target = nil
      S.phase = "idle"
      return "idle|目标实体已变化，重新搜索"
    end
    if specialSkipped(row) then
      recordManual(row)
      S.skipMarks = S.skipMarks or {}
      S.skipMarks["e" .. tostring(row.uuid)] = true
      S.target = nil
      S.phase = "idle"
      return string.format("idle|特殊个体仅记录（%s【%s】）", tostring(row.name or ""), tostring(row.special or ""))
    end
    local catchable = tryCatchable(h, me)
    if not catchable and not row.special and S.requireCatchable ~= false then
      S.visited["e" .. tostring(row.uuid)] = true
      S.target = nil
      S.phase = "idle"
      return string.format("idle|客户端判定不可星结，跳过 %s", tostring(row.name or ""))
    end
    if not catchable and row.boss then
      if weaken then
        S.phase = "weaken"
        S.weakenHits = 0
        S.nextWeaken = 0
        return "busy|BOSS 不可捕捉，开始打残"
      end
      S.cooldown[row.uuid] = now() + 8
      S.target = nil
      S.phase = "idle"
      return "idle|BOSS 需打残，已跳过"
    end
    local current = rowFromHandle(h, origin)
    if current then S.target = current end

    if not S.ignoreDex and not S.target.special and S.target.pet_id and S.target.pet_id > 0 then
      local fresh = dexCount(S.target.pet_id, handleOf(S.target))
      if fresh and fresh >= dexLimit then
        S.visited[pointKey(S.target)] = true
        S.target = nil
        S.phase = "idle"
        return string.format("idle|图鉴已满（%d/%d），跳过", fresh, dexLimit)
      end
    end
    if now() < (S.capture_after or 0) then
      return string.format("busy|等待捕捉间隔 %.1fs", S.capture_after - now())
    end
    local okBegin, beginErr = beginCapture(S.target, waitSeconds)
    if not okBegin then
      if S.target.uuid then
        S.failCount = S.failCount or {}
        local key = tostring(S.target.uuid)
        local tries = (S.failCount[key] or 0) + 1
        S.failCount[key] = tries
        if tries < 5 then
          S.retry = {
            uuid = key,
            entity_id = S.target.entity_id,
            name = S.target.name or "",
            at = now() + (S.capDelay or 3),
            tries = tries,
          }
        else
          S.cooldown[S.target.uuid] = now() + (S.capDelay or 3)
          S.visited["e" .. key] = true               -- 连续 3 次失败才放弃
          S.failCount[key] = nil
        end
      end
      S.target = nil
      S.phase = "idle"
      return "ERR|" .. clean(beginErr)
    end
    return "busy|提交星结：" .. tostring(S.target.name or "")
  end)
  if okAll then return ret end
  return "ERR|" .. clean(ret)
end

function S.snapshot()
  local okAll, ret = pcall(function()
    local origin = playerPosition()
    local rows = {}
    local err
    if origin then
      -- 界面列表只在“事件”上刷新：瞬移落地 / 捕捉结束 / 换图 / 手动刷新 / 首次为空。
      rows = S.uiRows or {}
      if #rows == 0 and S.enabled ~= false then
        rows = scanNear(60)
        S.uiRows = rows
      end
    end
    local near = {}
    for i, row in ipairs(rows) do
      if i > 40 then break end
      near[#near + 1] = string.format(
        '{"name":%s,"uuid":%s,"entityId":%d,"petId":%d,"dist":%.1f,"dex":%s,"dexSrc":%s,"boss":%s,"catchable":%s,"hp":%.0f,"totalHp":%.0f,"visited":%s}',
        jsonString(row.name), jsonString(row.uuid), row.entity_id or 0, row.pet_id or 0, row.distance or 0,
        row.dex ~= nil and tostring(row.dex) or "null",
        jsonString(row.dex_source or ""),
        row.boss and "true" or "false",
        row.catchable and "true" or "false",
        row.hp or 0, row.total_hp or 0, (row.uuid and (S.visited["e" .. tostring(row.uuid)] or (S.tpDone or {})["e" .. tostring(row.uuid)] or (S.nearMark or {})["e" .. tostring(row.uuid)])) and "true" or "false")
    end
    local pointRows = {}
    if origin then
      local sorted = {}
      for _, point in ipairs(S.points or {}) do sorted[#sorted + 1] = point end
      table.sort(sorted, function(a, b) return distance(origin, a) < distance(origin, b) end)
      for index, point in ipairs(sorted) do
        if index > 30 then break end
        pointRows[#pointRows + 1] = string.format(
          '{"name":%s,"dist":%.1f,"visited":%s,"id":%d}',
          jsonString(point.name or ""), distance(origin, point),
          S.visited[pointKey(point)] and "true" or "false",
          tonumber(point.object_id) or 0)
      end
    end
    local ballRows = {}
    for i, row in ipairs(ballInventory()) do
      if i > 10 then break end
      ballRows[#ballRows + 1] = string.format('{"id":%d,"count":%d,"name":%s}', row.id, row.count, jsonString(row.name or ""))
    end
    local targetJson = "null"
    if S.target then
      local kind = (S.target.uuid and not S.target.object_id) and "creature" or "point"
      targetJson = string.format('{"name":%s,"kind":%s,"dex":%s,"dexSrc":%s}',
        jsonString(S.target.name or ""), jsonString(kind),
        S.target.dex ~= nil and tostring(S.target.dex) or "null",
        jsonString(S.target.dex_source or ""))
    end
    local history = {}
    for i, item in ipairs(S.history or {}) do
      if i > 50 then break end
      if type(item) == "table" then
        history[#history + 1] = string.format(
          '{"t":%s,"name":%s,"before":%d,"after":%d,"ok":%s,"ball":%d,"ballName":%s,"special":%s}',
          jsonString(item.t or ""), jsonString(item.name or ""),
          tonumber(item.before) or 0, tonumber(item.after) or 0,
          item.ok and "true" or "false", tonumber(item.ball) or 0,
          jsonString(item.ballName or ""), jsonString(item.special or ""))
      else
        history[#history + 1] = jsonString(tostring(item))
      end
    end
    local wanted = {}
    for _, name in ipairs(S.wanted or {}) do wanted[#wanted + 1] = jsonString(name) end
    local logs = {}
    for _, line in ipairs(S.log or {}) do logs[#logs + 1] = jsonString(line) end
    local cap = captureState()
    -- 未在捕捉时也去读一次当前星结卡，界面才能确认“卡选没选”。
    local ball, ballSource = pickBall(nil, true)
    local ballCount = 0
    if ball > 0 then
      local bag = world().BagMgr
      if bag then pcall(function() ballCount = tonumber(bag:getItemNumByItemId(ball)) or 0 end) end
    end
    return string.format(
      '{"ready":true,"phase":%s,"mode":%s,"ball":%d,"ballCount":%d,"ballSource":%s,"balls":[%s],"target":%s,"history":[%s],"stats":{"attempt":%d,"ok":%d,"fail":%d,"last":%s},"special":%s,"probe":%s,"capStage":%s,"capError":%s,"scanError":%s,"targets":[%s],"near":[%s],"manual":[%s],"killCount":%d,"tpCount":%d,"tpLog":[%s],"pointList":[%s],"log":[%s]}',
      jsonString(S.phase or "idle"), jsonString(S.mode or "near"),
      ball, ballCount, jsonString(ballSource or ""),
      table.concat(ballRows, ","), targetJson, table.concat(history, ","),
      tonumber(S.stats and S.stats.attempt) or 0, tonumber(S.stats and S.stats.ok) or 0,
      tonumber(S.stats and S.stats.fail) or 0, jsonString((S.stats and S.stats.last) or ""),
      jsonString((function()
        local parts = {}
        for kind, count in pairs(S.specialStats or {}) do parts[#parts + 1] = string.format("%s %d", kind, count) end
        table.sort(parts)
        return table.concat(parts, " · ")
      end)()),
      jsonString(S.probeText or ""),
      jsonString(cap.stage or "idle"), jsonString(cap.error or ""),
      jsonString(err or ""),
      table.concat(wanted, ","), table.concat(near, ","),
      (function()
        local out = {}
        for i, item in ipairs(S.manual or {}) do
          if i > 30 then break end
          out[#out + 1] = string.format('{"t":%s,"name":%s,"kind":%s,"x":%.0f,"z":%.0f,"id":%d}',
            jsonString(item.t or ""), jsonString(item.name or ""), jsonString(item.kind or ""),
            tonumber(item.x) or 0, tonumber(item.z) or 0, tonumber(item.id) or 0)
        end
        return table.concat(out, ",")
      end)(),
      tonumber(S.killCount) or 0,
      tonumber(S.tpCount) or 0, (function()
        local out = {}
        for i, line in ipairs(S.tpLog or {}) do
          if i > 20 then break end
          out[#out + 1] = jsonString(line)
        end
        return table.concat(out, ",")
      end)(),
      table.concat(pointRows, ","), table.concat(logs, ","))
  end)
  if okAll then return ret end
  return '{"ready":false,"error":' .. jsonString(tostring(ret)) .. '}'
end

-- 一键探测：把图鉴/背包相关对象是否存在写进日志，便于排查“图鉴未知”
function S.probe()
  local okAll, ret = pcall(function()
    local out = {}
    local function add(key, value) out[#out + 1] = key .. "=" .. tostring(value) end

    -- 1) 关键全局是否存在（rawget / 懒加载）
    for _, name in ipairs({"L_CatalogStore", "L_PetStore", "L_GameTpl", "L_Config", "L_WordsTpl", "L_DataUtil", "L_StoreManager", "L_Net", "L_BagStore"}) do
      local raw = G(name) and "y" or "n"
      local lazy = raw == "y" and "y" or (GG(name) and "y" or "n")
      add(name, raw .. "/" .. lazy)
    end

    -- 2) 最近一只奇波：把所有可能存次数的容器都 dump 出来
    local rows = scanNear(80)
    local row = rows and rows[1]
    if row then
      add("nearest", string.format("%s petId=%s dex=%s src=%s", tostring(row.name), tostring(row.pet_id), tostring(row.dex), tostring(row.dex_source)))
      local petId = tonumber(row.pet_id) or 0
      local store = GG("L_CatalogStore")
      local data
      if store then pcall(function() data = store.data end) end
      if data == nil and store then pcall(function() data = store:getData() end) end
      if data and petId > 0 then
        for _, field in ipairs({"petCatalog", "petAttr", "petCatalogMap", "waitGetRewardInfo", "cachedPetCatalogNew", "petElementAttr"}) do
          local box
          pcall(function() box = data[field] end)
          if box then
            local value
            pcall(function() value = box[petId] end)
            if value == nil then pcall(function() value = box[tostring(petId)] end) end
            add("cat." .. field, value ~= nil and dumpFields(value, 16) or "nil")
          end
        end
      end
      local petStore = GG("L_PetStore")
      if petStore and petStore.getPetCatalogInfo and petId > 0 then
        local info
        pcall(function() info = petStore:getPetCatalogInfo(petId) end)
        add("store.getPetCatalogInfo", dumpFields(info, 16))
      end
    else
      add("nearest", "none")
    end

    -- 3) 捕捉管理器：把所有和 Rate/Catch/Probab 有关的方法与字段列出来
    local mgr = catchManager()
    if mgr then
      local methods = {}
      pcall(function()
        local list = mgr:GetType():GetMethods(60)
        for i = 0, list.Length - 1 do
          local name = tostring(list[i].Name)
          if name:find("Rate") or name:find("Catch") or name:find("Probab") then
            methods[#methods + 1] = name .. "/" .. tostring(list[i]:GetParameters().Length)
          end
        end
      end)
      add("mgr.methods", table.concat(methods, ","))
      local fields = {}
      pcall(function()
        local list = mgr:GetType():GetFields(60)
        for i = 0, list.Length - 1 do
          local name = tostring(list[i].Name)
          if name:find("Rate") or name:find("Catch") or name:find("Ball") then fields[#fields + 1] = name end
        end
      end)
      add("mgr.fields", table.concat(fields, ","))
    end

    -- 4) 模板：卡名（L_GameTpl 的方法挂在元表上，pairs 看不到）
    local game = GG("L_GameTpl")
    if game then
      local mt = getmetatable(game)
      if mt then
        local names = {}
        local index = (type(mt) == "table" and mt.__index) or mt
        pcall(function() for key in pairs(index) do if type(key) == "string" and #names < 24 then names[#names + 1] = key end end end)
        table.sort(names)
        add("tpl.meta", table.concat(names, ","))
      end
      for _, cardId in ipairs({}) do
        local attempts = {}
        pcall(function()
          if game.getItemTpl then
            local tpl = game:getItemTpl()
            if tpl and tpl.getTplById then
              local tplRow = tpl:getTplById(cardId)
              attempts[#attempts + 1] = "getTplById=" .. dumpFields(tplRow, 6)
              if tplRow and tpl.getName then attempts[#attempts + 1] = "name=" .. tostring(tpl:getName(tplRow)) end
            end
          end
        end)
        pcall(function() if game.getItemTplById then attempts[#attempts + 1] = "getItemTplById=" .. dumpFields(game:getItemTplById(cardId), 6) end end)
        pcall(function() if game.getItemName then attempts[#attempts + 1] = "getItemName=" .. tostring(game:getItemName(cardId)) end end)
        add("item" .. tostring(cardId), table.concat(attempts, " ; "))
      end
    end

    local login = {}
    pcall(function()
      for key in pairs(_G) do
        if type(key) == "string" and (key:find("Login") or key:find("Enter") or key:find("Start") or key:find("Loading")) and #login < 16 then
          login[#login + 1] = key
        end
      end
    end)
    table.sort(login)
    add("loginGlobals", table.concat(login, ","))
    local registry = GG("L_ManagerRegistry")
    if registry then
      local keys = {}
      pcall(function() for key in pairs(registry) do if #keys < 20 then keys[#keys + 1] = tostring(key) end end end)
      add("registry", table.concat(keys, ","))
    end

    for _, name in ipairs({"L_WordsTpl", "L_Config", "L_DataUtil", "L_Lang"}) do
      local obj = GG(name)
      if obj then
        local keys = {}
        pcall(function() for key in pairs(obj) do if #keys < 12 then keys[#keys + 1] = tostring(key) end end end)
        local mt = getmetatable(obj)
        if mt then
          local index = (type(mt) == "table" and mt.__index) or mt
          pcall(function() for key in pairs(index) do if #keys < 24 then keys[#keys + 1] = tostring(key) end end end)
        end
        add(name .. ".keys", table.concat(keys, ","))
      end
      local tries = {}
      local words = GG("L_WordsTpl")
      if words then
        for _, method in ipairs({"getWord", "GetWord", "getText", "GetText", "getName", "GetName"}) do
          local fn
          pcall(function() fn = words[method] end)
          if type(fn) == "function" then
            for _, key in ipairs({tostring(1000001), "item_1000001", "1000001_name"}) do
              local ok, value = pcall(function() return fn(words, key) end)
              if ok and value ~= nil then tries[#tries + 1] = method .. "(" .. key .. ")=" .. tostring(value) end
            end
          end
        end
      end
      if #tries > 0 then add(name .. ".try", table.concat(tries, " ; ")) end
    end

    do
      local pm = playerManager()
      add("PlayerManager", pm and "y" or "n")
      if pm then
        local hand, prob
        pcall(function() hand = pm.m_PetHandBookInfoDic end)
        pcall(function() prob = pm.m_serverCatchProbabilityDict end)
        local function sizeOf(dict)
          if not dict then return "nil" end
          local count = -1
          pcall(function() count = dict.Count or dict.count or -1 end)
          return tostring(count)
        end
        add("handbookDict", sizeOf(hand))
        add("probabilityDict", sizeOf(prob))
      end
    end

    do
      local toasts = {}
      pcall(function()
        for key in pairs(_G) do
          if type(key) == "string" and (key:find("Msg") or key:find("Tip") or key:find("Toast") or key:find("Fly")) and #toasts < 20 then
            toasts[#toasts + 1] = key
          end
        end
      end)
      table.sort(toasts)
      add("toastGlobals", table.concat(toasts, ","))
      add("toastWrapped", tostring(S.toastWrapped or 0))
    end

    do
      local codes = {}
      pcall(function()
        local t = typeof(CS.Protocal.Cs.ErrCode)
        local values = CS.System.Enum.GetValues(t)
        for i = 0, values.Length - 1 do
          local v = CS.System.Convert.ToInt32(values:GetValue(i))
          if v == 10885 or (v >= 10800 and v <= 10900) then
            codes[#codes + 1] = tostring(CS.System.Enum.GetName(t, values:GetValue(i))) .. "=" .. tostring(v)
          end
        end
      end)
      add("errCodes", table.concat(codes, ","))
    end

    local text = table.concat(out, " § ")
    S.probeText = text
    note(string.format("探测完成：%d 段（已写入“复制诊断信息”）", #out))
    return "ok|" .. string.format("探测完成：%d 段，点“复制诊断信息”取全文", #out)
  end)
  if okAll then return ret end
  return "ERR|" .. clean(ret)
end

-- 登录页自动进入：逐个尝试常见入口（找不到就返回 had=none，便于探测）
function S.tryEnter()
  local tried = {}
  local function attempt(label, fn)
    local ok, err = pcall(fn)
    tried[#tried + 1] = label .. "=" .. (ok and "ok" or clean(err))
    return ok
  end
  for _, name in ipairs({"L_LoginMgr", "L_LoginManager", "L_LoginStore", "L_PlayerManager", "L_LoadingMediator"}) do
    local obj = GG(name)
    if obj then
      for _, method in ipairs({"EnterGame", "enterGame", "StartGame", "startGame", "EnterWorld", "enterWorld", "OnClickEnter", "Login", "login", "Enter"}) do
        local fn
        pcall(function() fn = obj[method] end)
        if type(fn) == "function" then
          if attempt(name .. "." .. method, function() return fn(obj) end) then
            return "ok|" .. table.concat(tried, ",")
          end
        end
      end
    end
  end
  local cs = CS and CS.Lens and CS.Lens.Gameplay
  if cs then
    for _, path in ipairs({"Login", "Modules.Login", "Modules.Azur"}) do
      pcall(function()
        local mod = cs
        for part in tostring(path):gmatch("[^%.]+") do mod = mod and mod[part] end
        if mod then
          for _, method in ipairs({"EnterGame", "StartGame", "Login"}) do
            local fn = mod[method]
            if type(fn) == "function" then attempt("CS." .. path .. "." .. method, function() return fn() end) end
          end
        end
      end)
    end
  end
  return "ERR|" .. (#tried > 0 and table.concat(tried, ",") or "未找到登录入口")
end

-- 屏蔽捕捉失败时的提示弹窗（例如“战斗单位不存在”）
local TOAST_NAMES = {"L_FlyMsg", "L_FlyMsgMgr", "L_MessageMgr", "L_TipMgr", "L_TipsMgr",
                     "L_ToastMgr", "L_FlyWordMgr", "L_UIManager", "L_MsgBoxMgr", "L_NoticeMgr",
                     "L_MessageBoxMgr", "L_AlertMgr"}
local TOAST_METHODS = {"show", "Show", "showMsg", "ShowMsg", "tip", "Tip", "showTip", "ShowTip",
                       "addMsg", "AddMsg", "fly", "Fly", "showFlyMsg", "ShowFlyMsg",
                       "showMessage", "ShowMessage", "alert", "Alert", "popup", "Popup"}
local BLOCK_WORDS = {
  "战斗单位不存在", "单位不存在", "目标不存在",
  "不可星结", "无法星结", "不可捕捉", "星结失败",
  "不存在物品类型", "物品类型不存在", "物品不存在", "道具不足", "条件不足",
}

function installToastFilter()
  if S.toastFiltered then return end
  local wrapped = 0
  for _, name in ipairs(TOAST_NAMES) do
    local obj = GGC(name)
    if obj then
      for _, method in ipairs(TOAST_METHODS) do
        local fn
        pcall(function() fn = obj[method] end)
        if type(fn) == "function" then
          local ok = pcall(function()
            obj[method] = function(self, text, ...)
              if S.muteAllToasts then return end          -- 全屏蔽：任何提示都不弹
              local message = tostring(text or "")
              for _, word in ipairs(BLOCK_WORDS) do
                if message:find(word, 1, true) then return end
              end
              return fn(self, text, ...)
            end
          end)
          if ok then wrapped = wrapped + 1 end
        end
      end
    end
  end
  -- C# 静态类：Lens.Gameplay.UI.Page.FlyMsgManager（ShowFlyMsg / ShowCommonTip 等）
  local csTargets = {
    {"Lens.Gameplay.UI.Page.FlyMsgManager", {"ShowFlyMsg", "ShowCommonTip", "ShowCommonTips", "OpenCommonTip", "ShowCommonTipFLua"}},
    {"Lens.Gameplay.UI.FlyMsgManager", {"ShowFlyMsg", "ShowCommonTip", "ShowCommonTips", "OpenCommonTip"}},
  }
  for _, target in ipairs(csTargets) do
    local cls
    pcall(function()
      cls = CS
      for part in tostring(target[1]):gmatch("[^%.]+") do cls = cls and cls[part] end
    end)
    if cls then
      for _, method in ipairs(target[2]) do
        local ok = pcall(function()
          cls[method] = function(...) return nil end
        end)
        if ok then wrapped = wrapped + 1 end
      end
    end
  end
  S.toastFiltered = wrapped > 0
  S.toastWrapped = wrapped
  return wrapped
end

-- 未在捕捉时也允许 C++ 推送上下文（卡兜底 / 手动卡 / 世界 ID / 允许列表）
-- 界面“刷新附近奇波”按钮：清缓存，下次快照重扫
function S.refreshUi()
  S.uiRows = nil
  S.scanCache = {}
  S.snapCache = {}
  return "ok"
end

function S.setContext(ballFallback, ballOverride, world, ballList, enabled)
  S.enabled = flag(enabled)
  S.ballFallback = tonumber(ballFallback) or 0
  S.ballOverride = tonumber(ballOverride) or 0
  local worldNow = tonumber(world) or 0
  if worldNow > 0 then S.world = worldNow end
  S.allowBalls = {}
  local anyAllowed = false
  for token in tostring(ballList or ""):gmatch("[^,%s]+") do
    local id = tonumber(token)
    if id and id > 0 then S.allowBalls[id] = true; anyAllowed = true end
  end
  S.allowAllBalls = not anyAllowed
  return "ok"
end

function S.stop()
  local cap = captureState()
  cap.stage = "idle"
  cap.error = nil
  phaseReset()
  S.wanted = {}
  S.cooldown = {}
  return "ok"
end

function S.reset()
  phaseReset()
  S.visited = {}
  S.history = {}
  S.log = {}
  S.cooldown = {}
  S.cap = {stage = "idle"}
  return "ok"
end

return "ok"
