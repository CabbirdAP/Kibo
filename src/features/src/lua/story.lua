
local function SGet(k)
  local v = rawget(_G, k)
  if v ~= nil then return v end
  local ok, res = pcall(function() return _G[k] end)
  return ok and res or nil
end

local S = rawget(_G, "__kibo_story")
if type(S) ~= "table" or S.ver ~= 1 then
  S = {
    ver = 1,
    tutPage = nil,
    tutCb = nil,
    tutAttempts = 0,
    tutClosed = 0,
    guideSkipped = 0,
    guideAttempts = {},
    guideJob = nil,
  }
  rawset(_G, "__kibo_story", S)
end

local function now()
  local ok, v = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  return ok and v or 0
end

local TUT_PAGES = {"pageGuideInfoWindow", "pageGuideBossInfo"}

local function findOpenTutorial()
  local ui = SGet("L_UI")
  if not ui then return nil, nil end
  for _, name in ipairs(TUT_PAGES) do
    local isOpen = false
    pcall(function() isOpen = ui:checkPageOpen(name) == true end)
    if isOpen then
      local page = nil
      pcall(function() page = ui:getPage(name) end)
      if page then return name, page end
    end
  end
  return nil, nil
end

local function isGuideActive()
  local mgr = SGet("L_GuideManager")
  if not mgr then return false end
  local active = false
  pcall(function()
    if mgr.isGuideOnRunning and mgr:isGuideOnRunning() == true then active = true; return end
    local ids = mgr.getRunningGuideIds and mgr:getRunningGuideIds()
    if type(ids) == "table" and #ids > 0 then active = true end
  end)
  return active
end

function S.query()
  local tutName = findOpenTutorial()
  local tut = tutName and 1 or 0
  local guide = isGuideActive() and 1 or 0
  local pend = (type(S.guideJob) == "table" and S.guideJob.active) and 1 or 0
  return string.format("%d|%d|%d|%d|%d", tut, guide, pend, tonumber(S.tutClosed) or 0, tonumber(S.guideSkipped) or 0)
end

-- Gated native close for tutorial popups (never double-invokes finishCallback).
function S.stepTutorial()
  local okAll, ret = pcall(function()
    local name, page = findOpenTutorial()
    if not page then
      if S.tutPage ~= nil then
        S.tutPage = nil
        S.tutCb = nil
        S.tutAttempts = 0
        S.tutClosed = (tonumber(S.tutClosed) or 0) + 1
        return "CLOSED"
      end
      return "NONE"
    end

    local cb = page.finishCallback
    if S.tutPage ~= nil and (S.tutPage ~= page or S.tutCb ~= cb) then
      S.tutClosed = (tonumber(S.tutClosed) or 0) + 1
      S.tutPage = nil
      S.tutCb = nil
      S.tutAttempts = 0
    end

    if page.guideClosing == true then
      S.tutPage = page
      S.tutCb = cb
      return "CLOSING"
    end

    local closeFn = page.methods and page.methods.onClick_closeBtn
    if type(closeFn) ~= "function" then
      return "NONE"
    end

    local gated = (type(page.requestGuideClose) == "function")
    if not gated then
      if S.tutPage == page and S.tutCb == cb then
        return "CLOSING"
      end
      S.tutPage = page
      S.tutCb = cb
      S.tutAttempts = 1
      pcall(closeFn, page)
      return "CLOSING"
    end

    S.tutPage = page
    S.tutCb = cb
    S.tutAttempts = (tonumber(S.tutAttempts) or 0) + 1
    if S.tutAttempts <= 180 then
      pcall(closeFn, page)
    end
    return "CLOSING"
  end)
  return okAll and ret or "NONE"
end

local function closeGuideSkipPage(mgr, tokenId)
  local ui = SGet("L_UI")
  if not ui then return end
  pcall(function()
    if ui:checkPageOpen("pageGuideSkip") and (not mgr or not mgr:isGuideOnRunning()) then
      local page = ui:getPage("pageGuideSkip")
      if page and (page.guideId == nil or page.guideId == tokenId) then
        if page.bind then page.bind.maskActive = false end
        ui:close("pageGuideSkip")
      end
    end
  end)
end

function S.startSkipGuide()
  if type(S.guideJob) == "table" and S.guideJob.active then return S.pollSkipGuide() end
  local okAll, ret = pcall(function()
    local mgr = SGet("L_GuideManager")
    if not mgr then return "ERR|引导管理器未就绪" end
    local trees = mgr:getGuideBevData() or {}
    local tokens, seen = {}, {}
    for _, v in ipairs(mgr:getRunningGuideIds() or {}) do
      local id = tonumber(v)
      if id and id >= 1 and trees[id] and not seen[id] then
        seen[id] = true
        tokens[#tokens + 1] = { id = id, tree = trees[id] }
      end
    end
    if #tokens == 0 then
      closeGuideSkipPage(mgr, nil)
      return "NONE|当前没有运行中的操作引导"
    end
    table.sort(tokens, function(a, b) return a.id < b.id end)
    if #tokens > 64 then
      local cut = {}
      for i = 1, 64 do cut[i] = tokens[i] end
      tokens = cut
    end

    local store = SGet("L_GuideStore")
    local gt = SGet("L_GameTpl")
    local tpl = gt and gt.getGuideGroupTpl and gt:getGuideGroupTpl()
    if not (store and tpl) then return "ERR|引导配置或存档未就绪" end

    local job = {
      active = true,
      mgr = mgr,
      store = store,
      tpl = tpl,
      tokens = tokens,
      idx = 0,
      ended = 0,
      cur = nil,
      startedAt = now(),
      stepAt = now(),
    }
    S.guideJob = job
    return S.pollSkipGuide()
  end)
  if okAll then return ret end
  return "ERR|" .. tostring(ret or "跳过引导失败"):gsub("^.-:%d+:%s*", "")
end

function S.pollSkipGuide()
  local okAll, ret = pcall(function()
    local job = S.guideJob
    if type(job) ~= "table" or not job.active then
      return "IDLE|"
    end
    local mgr = SGet("L_GuideManager")
    if mgr ~= job.mgr then
      job.active = false
      return "DONE|引导状态已切换"
    end
    local function curTree(id)
      local trees = mgr:getGuideBevData()
      return trees and trees[id] or nil
    end

    while true do
      if job.cur == nil then
        job.idx = job.idx + 1
        if job.idx > #job.tokens then
          job.active = false
          S.guideSkipped = (tonumber(S.guideSkipped) or 0) + job.ended
          return string.format("DONE|已跳过 %d 个操作引导", job.ended)
        end
        local tok = job.tokens[job.idx]
        if curTree(tok.id) ~= tok.tree then
          job.ended = job.ended + 1
        else
          local cfg = job.tpl:getTplById(tok.id)
          local noSave = (mgr.isOnDebugMode and mgr:isOnDebugMode() == true)
                         or (cfg and job.tpl.getIsRepeat and job.tpl:getIsRepeat(cfg) == true)
          local saved = (not noSave) and (job.store:isGuideComplete(tok.id, true) == true)
          local att = S.guideAttempts[tok.id]
          if not att or att.job ~= job or att.mgr ~= mgr or att.tree ~= tok.tree or (att.replied and not att.accepted) then
            att = { job = job, mgr = mgr, tree = tok.tree, replied = false, accepted = false, err = nil }
            S.guideAttempts[tok.id] = att
            local function finish(success)
              if S.guideJob ~= job or not job.active or att.replied then return end
              att.replied = true
              att.accepted = (success == true)
              if not att.accepted then return end
              local okF, errF = pcall(function()
                if curTree(tok.id) == tok.tree then
                  mgr:clearAllControl()
                  mgr:forceEndGuide(tok.id)
                  closeGuideSkipPage(mgr, tok.id)
                end
              end)
              if not okF then att.err = tostring(errF) end
            end
            if noSave or saved then
              finish(true)
            else
              job.store:req_updateGuideData(tok.id, 0, finish)
            end
          end
          job.cur = { tok = tok, att = att }
          job.stepAt = now()
        end
      else
        local tok = job.cur.tok
        local att = job.cur.att
        if att.err then
          job.active = false
          return "ERR|跳过引导执行异常"
        end
        if att.replied then
          if not att.accepted then
            job.active = false
            return "ERR|服务端拒绝跳过该引导"
          end
          if curTree(tok.id) ~= tok.tree then
            job.ended = job.ended + 1
            job.cur = nil
          elseif (now() - job.stepAt) >= 1.0 then
            pcall(function()
              mgr:clearAllControl()
              mgr:forceEndGuide(tok.id)
              closeGuideSkipPage(mgr, tok.id)
            end)
            job.ended = job.ended + 1
            job.cur = nil
          else
            return string.format("PENDING|正在结束引导 (%d/%d)", job.idx, #job.tokens)
          end
        else
          if (now() - job.stepAt) >= 8.0 then
            job.active = false
            return "ERR|等待引导确认超时，已安全停止"
          end
          return string.format("PENDING|正在跳过引导 (%d/%d)", job.idx, #job.tokens)
        end
      end
    end
  end)
  if okAll then return ret end
  if type(S.guideJob) == "table" then S.guideJob.active = false end
  return "ERR|引导跳过异常"
end

function S.forceDismissOverlays(closePageStory)
  local dismissed = 0
  local ui = SGet("L_UI")
  if ui then
    for _, name in ipairs(TUT_PAGES) do
      pcall(function()
        if ui:checkPageOpen(name) then
          local page = ui:getPage(name)
          if page and page.methods and type(page.methods.onClick_closeBtn) == "function" then
            pcall(page.methods.onClick_closeBtn, page)
          end
          if ui:checkPageOpen(name) then
            pcall(function() ui:close(name) end)
          end
          dismissed = dismissed + 1
        end
      end)
    end
  end
  local mgr = SGet("L_GuideManager")
  if mgr then
    pcall(function()
      local ids = mgr:getRunningGuideIds() or {}
      if #ids > 0 or (mgr.isGuideOnRunning and mgr:isGuideOnRunning()) then
        local store = SGet("L_GuideStore")
        local gt = SGet("L_GameTpl")
        local tpl = gt and gt.getGuideGroupTpl and gt:getGuideGroupTpl()
        pcall(function() mgr:clearAllControl() end)
        for _, v in ipairs(ids) do
          local id = tonumber(v)
          if id and id >= 1 then
            pcall(function()
              if store and tpl then
                local cfg = tpl:getTplById(id)
                local noSave = (mgr.isOnDebugMode and mgr:isOnDebugMode() == true)
                               or (cfg and tpl.getIsRepeat and tpl:getIsRepeat(cfg) == true)
                if not noSave and not store:isGuideComplete(id, true) then
                  store:req_updateGuideData(id, 0, function() end)
                end
              end
            end)
            pcall(function() mgr:forceEndGuide(id) end)
            dismissed = dismissed + 1
          end
        end
      end
      closeGuideSkipPage(mgr, nil)
    end)
  end
  if ui and closePageStory then
    pcall(function()
      if ui:checkPageOpen("pageStory") then
        ui:close("pageStory")
        dismissed = dismissed + 1
      end
    end)
  end
  S.tutPage = nil
  S.tutCb = nil
  S.tutAttempts = 0
  return tostring(dismissed)
end

function S.stop()
  if type(S.guideJob) == "table" then S.guideJob.active = false end
  S.guideJob = nil
  S.guideAttempts = {}
  S.tutPage, S.tutCb, S.tutAttempts = nil, nil, 0
  return "ok"
end

return rawget(_G, "__kibo_story") and "ok" or "fail"
