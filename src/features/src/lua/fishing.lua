
local function G(k) return rawget(_G, k) end
local S = G("__kibo_fish")
if type(S) ~= "table" or S.ver ~= 1 then
  S = {ver = 1, wanted = false, hooked = nil, origWait = nil, origLoop = nil, caught = 0, note = "off"}
  rawset(_G, "__kibo_fish", S)
end

local function fishEmpty(v)
  if v == nil then return true end
  local tv = type(v)
  if tv == "number" then return v <= 0 end
  if tv == "string" then return v == "" end
  if tv == "boolean" then return not v end
  if tv == "table" then
    local ok, inner = pcall(function() return v.id or v.itemId or v.value end)
    if ok and inner ~= nil then return fishEmpty(inner) end
    return false
  end
  return false
end

local function fishBaitCount(bait)
  if fishEmpty(bait) then return 0 end
  local itemId = tonumber(bait) or bait
  local count = nil
  pcall(function()
    local bag = G("C_BagMgr")
    if bag and bag.getItemNumByItemId then count = tonumber(bag:getItemNumByItemId(itemId)); return end
    local store = G("L_BagStore")
    if store and store.getItemNum then count = tonumber(store:getItemNum(itemId)) end
  end)
  return count
end

local function findFishClass()
  local cls = G("C_PageFishing")
  if type(cls) == "table" then return cls end
  local page = nil
  pcall(function() page = require("ui.pages.fishing.pageFishing") end)
  if type(page) == "table" then return page end
  if package and type(package.pageLoaded) == "table" then
    for k, v in pairs(package.pageLoaded) do
      if type(k) == "string" and k:lower():find("pagefishing", 1, true) and type(v) == "table" then
        return v
      end
    end
  end
  return nil
end

local function hookFishClass(cls)
  if type(cls) ~= "table" then return false end
  local target = rawget(cls, "class") or cls
  if type(target) ~= "table" then return false end
  if S.hooked == target then return true end
  if S.hooked then S.unhook() end
  local origWait = rawget(target, "handleWaitState")
  local origLoop = rawget(target, "handleLoopState")
  if type(origWait) ~= "function" and type(origLoop) ~= "function" then return false end
  local epoch = S.epoch

  S.hooked = target
  S.origWait = origWait
  S.origLoop = origLoop

  S.waitHook = function(self, ...)
    if type(origWait) == "function" then pcall(origWait, self, ...) end
    if not S.wanted or S.epoch ~= epoch then return end
    pcall(function()
      local TM = G("L_TimerManager")
      local FC = G("L_FishingConst")
      local FM = G("L_FishingManager")
      local FS = G("L_FishingStore")
      if not (TM and FC and FM and FS) then return end
      TM:newOrResetTimer(self, "kiboFishWait", function()
        if not S.wanted or S.epoch ~= epoch then return end
        local bait = nil
        pcall(function() bait = FS:getCurBaitId() end)
        local cnt = fishBaitCount(bait)
        if fishEmpty(bait) or (cnt ~= nil and cnt <= 0) then
          S.note = "no_bait"
          pcall(function() self:switchFishingState(FC.State.Cancel) end)
          return
        end
        local okBait = false
        pcall(function() okBait = FM:checkBait(self._pointId) == true end)
        if okBait then
          S.note = "casting"
          pcall(function()
            FS:req_CSProtoFishStart(self._pointId, function(fishId)
              if not S.wanted or S.epoch ~= epoch then return end
              self._getFishId = fishId
              pcall(function() self:switchFishingState(FC.State.Loop) end)
            end)
          end)
        else
          S.note = "bait_mismatch"
          pcall(function() self:switchFishingState(FC.State.Cancel) end)
        end
      end, 0.15)
    end)
  end
  rawset(target, "handleWaitState", S.waitHook)

  S.loopHook = function(self, ...)
    if S.wanted and S.epoch == epoch then
      S.caught = (tonumber(S.caught) or 0) + 1
      S.note = "success"
      local FC = G("L_FishingConst")
      if FC and FC.State then return self:switchFishingState(FC.State.Success) end
    end
    if type(origLoop) == "function" then return origLoop(self, ...) end
  end
  rawset(target, "handleLoopState", S.loopHook)

  return true
end

function S.unhook()
  S.epoch = (S.epoch or 0) + 1
  local target = S.hooked
  if not target then return end
  pcall(function()
    if rawget(target, "handleWaitState") == S.waitHook then rawset(target, "handleWaitState", S.origWait) end
    if rawget(target, "handleLoopState") == S.loopHook then rawset(target, "handleLoopState", S.origLoop) end
  end)
  S.hooked = nil
  S.origWait = nil
  S.origLoop = nil
  S.waitHook, S.loopHook = nil, nil
end

function S.set(on)
  local wasWanted = S.wanted
  S.wanted = (on == true)
  if not S.wanted then
    S.unhook()
    S.note = "off"
    return S.status()
  end
  if not wasWanted then
    S.epoch = (S.epoch or 0) + 1
    S.caught = 0
  end
  local cls = findFishClass()
  if cls and hookFishClass(cls) then
    S.note = "hooked"
  else
    S.note = "waiting_page"
  end
  return S.status()
end

function S.tick()
  if S.wanted then
    local cls = findFishClass()
    if cls then
      local target = rawget(cls, "class") or cls
      if S.hooked ~= target then
        if hookFishClass(cls) and S.note == "waiting_page" then
          S.note = "hooked"
        end
      end
    end
  end
  return S.status()
end

function S.status()
  local h = S.hooked and 1 or 0
  return string.format("%d|%d|%s", h, tonumber(S.caught) or 0, tostring(S.note or "off"))
end

return G("__kibo_fish") and "ok" or "fail"
