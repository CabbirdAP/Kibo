-- 星结自动捕捉：附近目标 / 指定奇波全图
-- 设计原则与 Kibo 其余 Lua 模块一致：
--   * 只调用游戏自身的 C# 接口（CS.*）与协议通道（L_Net），不碰内存偏移；
--   * 所有失败都有中文原因，不静默成功；
--   * 状态机由 C++ 每 200ms 驱动一次，本模块不注册定时器、不阻塞主线程。
local function G(k) return rawget(_G, k) end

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

local function isMonsterData(d)
  local k = kinds()
  return d.entityType == k.Monster or d.entityType == k.KiBoMonster or d.entityType == k.KiBoBoss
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
  for _, name in ipairs({"PetHandbookStore", "PetStore", "CollectionHandbookStore", "HandbookStore"}) do
    local store = storeFor(name)
    if store then return store, name end
  end
  return nil
end

-- 游戏自己的 Lua store（部分客户端图鉴数据只在这里）
local function luaStoreInfo(petId)
  for _, name in ipairs({"L_PetHandbookStore", "L_PetStore", "L_CollectionHandbookStore", "L_HandbookStore"}) do
    local store = G(name)
    if store then
      local info
      pcall(function()
        local data = store.data or store.m_data
        if data and data[petId] then info = data[petId] end
      end)
      if not info then
        for _, method in ipairs({"getPetInfo", "GetPetInfo", "getInfo", "GetInfo", "getHandbookInfo"}) do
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

local function infoCount(info)
  if info == nil then return nil end
  local candidates = {info.obtainCount, info.obtain_count, info.reportRewardTimes, info.surveyCount, info.catchTimes}
  for _, value in ipairs(candidates) do
    local v = tonumber(value)
    if v and v >= 0 then return v end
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
    value, source = luaStoreInfo(petId)
    if value then
      if key then S.dexCache = S.dexCache or {}; S.dexCache[key] = {value = value, at = t + 60, source = source} end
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
    S.dexCache[key] = {value = value, at = t + 60, source = source}
  end
  return value, source or "unknown"
end

-- 目标扫描 ---------------------------------------------------------------

local function rowFromHandle(handle, origin)
  local e, d = entityOf(handle)
  if not e or not d or not isMonsterData(d) then return nil end
  local id = tonumber(d.entityId)
  if not id or id <= 0 then return nil end
  local p = d:GetPosition()
  if not p then return nil end
  local pos = {x = tonumber(p.x) or 0, y = tonumber(p.y) or 0, z = tonumber(p.z) or 0}
  local name, source, known = monsterName(d)
  local petId = resolvePetId(d)
  local catchable = false
  pcall(function()
    local mgr = catchManager()
    catchable = mgr and mgr:CanMonsterBeCatch(handle, entityManager().ControllingHeroEntity) == true
  end)
  local boss = isBossData(d)
  -- 只有可捕捉（或需要打残的 BOSS）才查图鉴次数，避免每轮对全部实体做反射。
  local count, countSource
  if catchable or boss then count, countSource = dexCount(petId, handle) end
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
  local origin = playerPosition()
  if not origin then return {}, "尚未进入大世界" end
  local em = entityManager()
  local list = nil
  pcall(function() list = em.GetAllMonsters() end)
  if not list then pcall(function() list = em.GetAllEntities() end) end
  if not list then return {}, "实体表不可用" end
  local count = tonumber(list.Count) or 0
  local rows = {}
  for i = 0, count - 1 do
    pcall(function()
      local row = rowFromHandle(list[i], origin)
      if row and row.distance <= radius then rows[#rows + 1] = row end
    end)
  end
  table.sort(rows, function(a, b) return a.distance < b.distance end)
  while #rows > 80 do table.remove(rows) end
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
local function pickPoint(wanted, origin)
  local best, bestDistance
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
        if not bestDistance or row.distance < bestDistance then
          best, bestDistance = row, row.distance
        end
      end
    end
  end
  return best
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
local function itemName(id)
  id = tonumber(id) or 0
  if id <= 0 then return "" end
  S.itemNames = S.itemNames or {}
  if S.itemNames[id] ~= nil then return S.itemNames[id] end
  local name
  local tables = CS.Azur.Gameplay.Table
  pcall(function()
    local row = tables.TDItemTable and tables.TDItemTable.GetData(id, false)
    if row then name = langText(row.name) end
  end)
  if not name then
    pcall(function()
      local tpl = L_GameTpl and L_GameTpl:getItemTpl()
      local row = tpl and tpl:getTplById(id)
      if row then name = langText(tpl:getName(row)) end
    end)
  end
  if not name then
    pcall(function()
      local bagStore = G("L_BagStore")
      if bagStore and bagStore.getItemConfig then
        local cfg = bagStore:getItemConfig(id)
        if cfg then name = langText(cfg.name) end
      end
    end)
  end
  name = name or ""
  S.itemNames[id] = name
  return name
end

-- 清点背包里的星结球：先读背包容器，退化到按已知 ID 区间逐个查询。
local function pushBall(list, id, count)
  id, count = tonumber(id) or 0, tonumber(count) or 0
  if id <= 0 or count <= 0 then return end
  for _, row in ipairs(list) do
    if row.id == id then
      if count > row.count then row.count = count end
      return
    end
  end
  list[#list + 1] = {id = id, count = count, name = itemName(id)}
end

local function ballInventory()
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
      for id = 1000001, 1000032 do
        local n = 0
        pcall(function() n = tonumber(bag:getItemNumByItemId(id)) or 0 end)
        pushBall(list, id, n)
      end
    end
  end
  table.sort(list, function(a, b) return a.id < b.id end)
  return list
end

-- 选球：手动指定 > 游戏当前选中 > 注册表里上次使用的球
local function pickBall()
  local override = tonumber(S.ballOverride) or 0
  if override > 0 then return override, "manual" end
  local mgr = catchManager()
  if mgr then
    local current = 0
    pcall(function() current = tonumber(mgr:GetCurrentCatchBallId()) or 0 end)
    if current > 0 then return current, "current" end
  end
  local fallback = tonumber(S.ballFallback) or 0
  if fallback > 0 then return fallback, "registry" end
  return 0, "none"
end

-- 捕捉协议（申请卡 → 提交捕获 → 确认结算，失败退卡） -------------------
local function captureState()
  S.cap = S.cap or {stage = "idle"}
  return S.cap
end

local function netApi()
  local L = G("L_Net")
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
  local ball, ballSource = pickBall()
  if not ball or ball <= 0 then return false, "未取到星结道具 ID（可在捕捉页手动填写道具 ID）" end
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
    local canAdd = false
    pcall(function() canAdd = petStore:checkPetBoxCanAdd() == true end)
    if not canAdd then return false, "奇波仓库已满" end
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
            if success then
              local caughtName = tostring(row and row.name or cap.uuid)
              S.history = S.history or {}
              table.insert(S.history, 1, string.format("%s %s（球 %s）",
                os and os.date and os.date("%H:%M:%S") or "--:--:--",
                caughtName, (itemName(cap.ball) ~= "" and itemName(cap.ball) or tostring(cap.ball or "?"))))
              while #S.history > 20 do table.remove(S.history) end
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
local function pickNear(radius, dexLimit, allowUnknown, weakenBoss)
  local rows, err = scanNear(radius)
  if err then return nil, err end
  local t = now()
  local cooled, full, blocked = 0, 0, 0
  for _, row in ipairs(rows) do
    local untilTime = S.cooldown[row.uuid]
    if untilTime and t < untilTime then
      cooled = cooled + 1
    elseif (not row.catchable) and row.boss then
      -- 只有 BOSS 必须先打残；普通奇波即使接口返回不可捕捉也照常尝试（结果由服务器裁决）。
      blocked = blocked + 1
    else
      local dex = row.dex
      local done = false
      if dex ~= nil then done = dex >= dexLimit end
      if dex == nil and not allowUnknown then done = true end
      if done then full = full + 1 else return row, nil, nil end
    end
  end
  if #rows == 0 then return nil, nil, "半径内没有奇波" end
  return nil, nil, string.format("附近 %d 只：冷却 %d · 图鉴已满 %d · 不可捕捉 %d", #rows, cooled, full, blocked)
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

function S.tick(mode, radius, dexLimit, waitSeconds, weaken, hpPct, allowUnknown, arrived, targets, points, ballFallback, ballOverride, world, tpDelay, capDelay)
  local okAll, ret = pcall(function()
    radius = bounded(radius, 25, 1, 120)
    dexLimit = bounded(dexLimit, 5, 1, 50)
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
    S.points = parsePoints(points)
    S.ballFallback = tonumber(ballFallback) or 0
    S.ballOverride = tonumber(ballOverride) or 0
    S.tpDelay = bounded(tpDelay, 1.5, 0, 15)
    S.capDelay = bounded(capDelay, 3, 0, 60)
    local worldNow = tonumber(world) or 0
    if worldNow > 0 and S.world and S.world ~= worldNow then
      -- 换图：上一张图的 visited 不能沿用到新图。
      S.visited = {}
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
      if cap.uuid then S.cooldown[tostring(cap.uuid)] = now() + (success and 3 or 10) end
      -- 成功后立刻失效图鉴缓存，下一轮按服务器最新次数判断。
      if success and cap.row and tonumber(cap.row.pet_id) and tonumber(cap.row.pet_id) > 0 then
        S.dexCache = S.dexCache or {}
        S.dexCache["p" .. tostring(cap.row.pet_id)] = nil
      end
      cap.stage = "idle"
      phaseReset()
      if success then return "idle|星结成功" end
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
    if arrived then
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
        local mgr = catchManager()
        local catchable = false
        pcall(function() catchable = mgr:CanMonsterBeCatch(h, me) == true end)
        if catchable then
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

    -- 4) 选择目标：先看半径内已加载的活体，再退到全图点位
    if S.phase == "idle" or not S.target then
      local row
      if mode == "map" then
        if #nameList == 0 then return "idle|请先选择要捕捉的奇波名称" end
        row = pickPoint(nameList, origin)
        if not row then
          if #(S.points or {}) > 0 and now() >= (S.rescan_at or 0) then
            S.visited = {}
            S.rescan_at = now() + 20
            return string.format("rescan|目标点位已走完（上一轮 %d 个），重新扫描全图", #(S.points or {}))
          end
          return string.format("idle|全图没有待处理的奇波点位（点位 %d 个）", #(S.points or {}))
        end
      else
        local live, err, detail = pickNear(radius, dexLimit, allowUnknown, weaken)
        if err then return "ERR|" .. clean(err) end
        row = live
        if not row then
          row = pickPoint({}, origin)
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
      local rows = scanNear(radius + 40)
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
          local full = candidate.dex ~= nil and candidate.dex >= dexLimit
          if not full and (candidate.catchable or not candidate.boss) then match = candidate; break end
        end
        if not match then
          for _, candidate in ipairs(rows) do
            local full = candidate.dex ~= nil and candidate.dex >= dexLimit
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
    local h = em.GetEntity(row.entity_id)
    local _, d = entityOf(h)
    if not d or tostring(d.UUID) ~= tostring(row.uuid) then
      S.target = nil
      S.phase = "idle"
      return "idle|目标实体已变化，重新搜索"
    end
    local mgr = catchManager()
    local catchable = false
    pcall(function() catchable = mgr:CanMonsterBeCatch(h, me) == true end)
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

    if now() < (S.capture_after or 0) then
      return string.format("busy|等待捕捉间隔 %.1fs", S.capture_after - now())
    end
    local okBegin, beginErr = beginCapture(S.target, waitSeconds)
    if not okBegin then
      if S.target.uuid then S.cooldown[S.target.uuid] = now() + 8 end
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
    if origin then rows, err = scanNear(60) end
    local near = {}
    for i, row in ipairs(rows) do
      if i > 40 then break end
      near[#near + 1] = string.format(
        '{"name":%s,"uuid":%s,"entityId":%d,"petId":%d,"dist":%.1f,"dex":%s,"dexSrc":%s,"boss":%s,"catchable":%s,"hp":%.0f,"totalHp":%.0f}',
        jsonString(row.name), jsonString(row.uuid), row.entity_id or 0, row.pet_id or 0, row.distance or 0,
        row.dex ~= nil and tostring(row.dex) or "null",
        jsonString(row.dex_source or ""),
        row.boss and "true" or "false",
        row.catchable and "true" or "false",
        row.hp or 0, row.total_hp or 0)
    end
    local ballRows = {}
    for i, row in ipairs(ballInventory()) do
      if i > 10 then break end
      ballRows[#ballRows + 1] = string.format('{"id":%d,"count":%d,"name":%s}', row.id, row.count, jsonString(row.name or ""))
    end
    local targetJson = "null"
    if S.target then
      targetJson = string.format('{"name":%s,"dex":%s,"dexSrc":%s}',
        jsonString(S.target.name or ""),
        S.target.dex ~= nil and tostring(S.target.dex) or "null",
        jsonString(S.target.dex_source or ""))
    end
    local history = {}
    for i, line in ipairs(S.history or {}) do
      if i > 10 then break end
      history[#history + 1] = jsonString(line)
    end
    local wanted = {}
    for _, name in ipairs(S.wanted or {}) do wanted[#wanted + 1] = jsonString(name) end
    local logs = {}
    for _, line in ipairs(S.log or {}) do logs[#logs + 1] = jsonString(line) end
    local cap = captureState()
    -- 未在捕捉时也去读一次当前星结道具，界面才能确认“球选没选”。
    local ball, ballSource = pickBall()
    local ballCount = 0
    if ball > 0 then
      local bag = world().BagMgr
      if bag then pcall(function() ballCount = tonumber(bag:getItemNumByItemId(ball)) or 0 end) end
    end
    return string.format(
      '{"ready":true,"phase":%s,"mode":%s,"ball":%d,"ballCount":%d,"ballSource":%s,"balls":[%s],"target":%s,"history":[%s],"capStage":%s,"capError":%s,"scanError":%s,"targets":[%s],"near":[%s],"log":[%s]}',
      jsonString(S.phase or "idle"), jsonString(S.mode or "near"),
      ball, ballCount, jsonString(ballSource or ""),
      table.concat(ballRows, ","), targetJson, table.concat(history, ","),
      jsonString(cap.stage or "idle"), jsonString(cap.error or ""),
      jsonString(err or ""),
      table.concat(wanted, ","), table.concat(near, ","), table.concat(logs, ","))
  end)
  if okAll then return ret end
  return '{"ready":false,"error":' .. jsonString(tostring(ret)) .. '}'
end

-- 一键探测：把图鉴/背包相关对象是否存在写进日志，便于排查“图鉴未知”
function S.probe()
  local okAll, ret = pcall(function()
    local lines = {}
    for _, name in ipairs({"L_PetHandbookStore", "L_PetStore", "L_CollectionHandbookStore", "L_HandbookStore", "L_BagStore"}) do
      lines[#lines + 1] = name .. "=" .. (G(name) and "y" or "n")
    end
    local mgr = catchManager()
    lines[#lines + 1] = "mgr=" .. (mgr and "y" or "n")
    if mgr then
      for _, m in ipairs({"GetTargetMonsterEntityHistoryCatchNum", "GetCurrentCatchBallId", "CanMonsterBeCatch"}) do
        local ok, fn = pcall(function() return mgr[m] end)
        lines[#lines + 1] = m .. "=" .. ((ok and fn ~= nil) and "y" or "n")
      end
    end
    local store, storeName = storeApi()
    lines[#lines + 1] = "store=" .. tostring(storeName or "none")
    lines[#lines + 1] = "balls=" .. tostring(#ballInventory())
    local rows = scanNear(40)
    if rows and rows[1] then
      local row = rows[1]
      lines[#lines + 1] = string.format("nearest=%s petId=%s dex=%s src=%s",
        tostring(row.name), tostring(row.pet_id), tostring(row.dex), tostring(row.dex_source))
    else
      lines[#lines + 1] = "nearest=none"
    end
    local text = table.concat(lines, " ")
    note("探测：" .. text)
    return "ok|" .. text
  end)
  if okAll then return ret end
  return "ERR|" .. clean(ret)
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
