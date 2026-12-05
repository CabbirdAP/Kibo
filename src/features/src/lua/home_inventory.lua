
local okAll, ret = pcall(function()
  local function G(k) return rawget(_G, k) end
  local bag = G("L_BagStore")
  local cbag = G("C_BagMgr")
  local function itemNum(id)
    if not id or id <= 0 then return 0 end
    local n = 0
    if bag and bag.getItemNum then
      local ok, v = pcall(function() return tonumber(bag:getItemNum(id)) end)
      if ok and v and v > 0 then n = v end
    end
    if n <= 0 and cbag and cbag.getItemNumByItemId then
      local ok, v = pcall(function() return tonumber(cbag:getItemNumByItemId(id)) end)
      if ok and v and v > 0 then n = v end
    end
    return n
  end

  local bestId, bestNum = 0, 0
  local gt = G("L_GameTpl")
  local stpl = gt and gt.getHomeSeedsTpl and gt:getHomeSeedsTpl()
  if stpl and stpl.data then
    for sid, cfg in pairs(stpl.data) do
      local id = tonumber(sid) or 0
      if id <= 0 and stpl.getId then
        local ok, v = pcall(function() return tonumber(stpl:getId(cfg)) end)
        if ok and v then id = v end
      end
      if id > 0 then
        local n = itemNum(id)
        if n > bestNum then
          bestNum = n
          bestId = id
        end
      end
    end
  end

  local planted = 0
  if bestId > 0 and bestNum > 0 then
    local W = G("AzurWorld") or (CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
              and CS.Lens.Gameplay.Modules.Azur and CS.Lens.Gameplay.Modules.Azur.AzurWorld)
    local hm = W and W.HomeMgr
    if hm and hm.FastPlantForGm then
      local okP = pcall(function() hm:FastPlantForGm(bestId) end)
      if okP then planted = 1 end
    end
  end
  return tostring(bestId) .. "|" .. tostring(planted)
end)
return (okAll and type(ret) == "string") and ret or "0|0"
