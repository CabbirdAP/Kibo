
local function G(k) return rawget(_G, k) end
local function tvEmpty(v)
  if v == nil then return true end
  if type(v) == "table" then
    if table and type(table.isEmpty) == "function" then
      local ok, r = pcall(table.isEmpty, v)
      if ok then return r end
    end
    return next(v) == nil
  end
  if type(v) == "string" then return v == "" end
  return false
end

local parts = {}

-- 1. 邮件附件
pcall(function()
  local ms = G("L_MailStore")
  if not (ms and ms.getAllMailInfo and ms.req_changeCSProtoFetchMail) then return end
  local hasUnfetched = false
  for _, v in pairs(ms:getAllMailInfo() or {}) do
    if v and v.guid and v.guid ~= 0 and not v.fetch then
      hasUnfetched = true; break
    end
  end
  if hasUnfetched then
    ms:req_changeCSProtoFetchMail({ u64 = 0 })
    parts[#parts + 1] = "邮件"
  end
end)

-- 2. 奇波图鉴课题
pcall(function()
  local cs = G("L_CatalogStore")
  if cs and cs.checkCanGetReward and cs:checkCanGetReward() then
    cs:tryGetReward()
    parts[#parts + 1] = "图鉴"
  end
end)

-- 3. 日常/周常活跃度
pcall(function()
  local ats = G("L_ActivityTaskStore")
  if not ats then return end
  local claimedAct = false
  if ats.data and ats.data.activityTaskList and ats.req_getActivityItemReward then
    local ids = {}
    for _, item in pairs(ats.data.activityTaskList) do
      if item and item.taskId and item.finishState == 1 then
        ids[#ids + 1] = item.taskId
      end
    end
    if #ids > 0 then
      ats:req_getActivityItemReward(ids)
      claimedAct = true
    end
  end
  for idx = 1, 2 do
    pcall(function()
      local list = ats:getActivityRewardListByIndex(idx)
      for _, r in ipairs(list or {}) do
        if r and r.canReward == 1 and r.isFinish == false then
          ats:req_getActivityTaskReward(idx)
          claimedAct = true
          break
        end
      end
    end)
  end
  if claimedAct then parts[#parts + 1] = "活跃" end
end)

-- 4. 帕米短信自动秒回 + 领星石
pcall(function()
  local pts, ptm, gt = G("L_PamiTalkStore"), G("L_PamiTalkManager"), G("L_GameTpl")
  if not (pts and ptm and gt) then return end
  local textTpl = gt:getPamiLetterTextTpl()
  local replyTpl = gt:getPamiLetterReplyTpl()
  local letterMap = pts:getPamiLetterMap() or {}
  local replied, rewarded = 0, 0
  for _, letter in pairs(letterMap) do
    pcall(function()
      if not letter or not letter.mail_id then return end
      if not letter.latest_read and pts.req_pamiTalkReadMail then
        pts:req_pamiTalkReadMail(letter.mail_id)
      end
      for _, talk in ipairs(letter.letterSequnce or {}) do
        if talk.textType == ptm.pamiTalkTextType.Send and textTpl then
          local tcfg = textTpl:getTplById(talk.letterTextId)
          if tcfg and not tvEmpty(textTpl:getReward(tcfg))
             and not ptm:isLetterRewardGot(letter.mail_id, talk.letterTextId) then
            pts:req_pamiTalkGetReward(letter.mail_id, talk.letterTextId)
            rewarded = rewarded + 1
          end
        end
      end
      if ptm:isLetterNotReplyed(letter) and textTpl and replyTpl then
        local seq = letter.letterSequnce
        local lastTalk = seq and seq[#seq]
        local tcfg = lastTalk and textTpl:getTplById(lastTalk.letterTextId)
        local teamId = tcfg and textTpl:getTeamId(tcfg)
        if teamId and not tvEmpty(teamId) then
          for _, rcfg in pairs(replyTpl.data or {}) do
            if replyTpl:getTeamId(rcfg) == teamId then
              local rid = replyTpl:getId(rcfg)
              if rid then
                pts:req_chooseReply(lastTalk.letterTextId, rid)
                replied = replied + 1
                break
              end
            end
          end
        end
      end
    end)
  end
  if replied > 0 or rewarded > 0 then parts[#parts + 1] = "短信" end
end)

-- 5. 成就奖励 + 成就组 + 成就点数里程碑
pcall(function()
  local ach = require("ui.store.achievement.achievementUtil")
  if not (ach and ach.getAchievementList) then return end
  local cnt = 0
  for _, item in pairs(ach.getAchievementList() or {}) do
    if item and item.guid and not item.isReward and (tonumber(item.finishTime) or 0) > 0 then
      ach.req_collectAchievementReward(item.guid)
      cnt = cnt + 1
    end
  end
  pcall(function()
    local gt = G("L_GameTpl")
    local grpTpl = gt and gt.getAchievementGroupTpl and gt:getAchievementGroupTpl()
    if grpTpl and grpTpl.data and ach.getFinishCountOfGroup
       and ach.isAchievementRewardCollect and ach.req_collectAchievementGroupReward then
      for gid, _ in pairs(grpTpl.data) do
        local n = tonumber(gid)
        if n and n > 0 then
          local fin, tot = ach.getFinishCountOfGroup(n)
          if (tonumber(tot) or 0) > 0 and tonumber(fin) == tonumber(tot)
             and not ach.isAchievementRewardCollect(n) then
            ach.req_collectAchievementGroupReward(n)
            cnt = cnt + 1
          end
        end
      end
    end
  end)
  pcall(function()
    if ach.getCurPoint and ach.getAchievementFirstRewardList
       and ach.getHasGetPointRewardList and ach.req_getAchievementPointRewaed then
      local curPt = tonumber(ach.getCurPoint()) or 0
      local rlist = ach.getAchievementFirstRewardList() or {}
      local gotList = ach.getHasGetPointRewardList() or {}
      local gotSet = {}
      if type(gotList) == "userdata" and gotList.Count then
        for i = 0, gotList.Count - 1 do gotSet[tonumber(gotList[i]) or -1] = true end
      else
        for _, v in pairs(gotList) do gotSet[tonumber(v) or -1] = true end
      end
      for idx, cfg in ipairs(rlist) do
        local needPt = cfg and (tonumber(cfg.point) or tonumber(cfg.needPoint)) or 0
        local rid = cfg and tonumber(cfg.id) or idx
        if needPt > 0 and curPt >= needPt and not gotSet[rid] and not gotSet[idx - 1] then
          ach.req_getAchievementPointRewaed(idx - 1)
          cnt = cnt + 1
        end
      end
    end
  end)
  if cnt > 0 then parts[#parts + 1] = "成就" end
end)

-- 6. 区域探索度等级奖励
pcall(function()
  local gt = G("L_GameTpl")
  local exploreLevelTpl = gt and gt.getExploreLevelTpl and gt:getExploreLevelTpl()
  local worldCityTpl = gt and gt.getWorldCityTpl and gt:getWorldCityTpl()
  local csExplore = nil
  pcall(function() csExplore = CS.Lens.Gameplay.UI.worldExplore.WorldExploreStore.GetStore() end)
  local lStore = G("L_WorldExploreStore")
  local lNet, msgCode = G("L_Net"), G("MsgGenCode")
  if not (exploreLevelTpl and (lStore or csExplore)) then return end
  local sceneSet = {}
  if worldCityTpl and worldCityTpl.data then
    for sid, _ in pairs(worldCityTpl.data) do
      if tonumber(sid) and tonumber(sid) > 0 then sceneSet[tonumber(sid)] = true end
    end
  end
  local claimedMaps = 0
  for sceneId, _ in pairs(sceneSet) do
    pcall(function()
      local info = (lStore and lStore.getExploreInfo and lStore:getExploreInfo(sceneId))
        or (csExplore and csExplore:GetExploreInfo(sceneId))
      local lv = info and tonumber(info.lv) or 0
      if lv <= 0 then return end
      local allTpl = exploreLevelTpl:getExploreRewardTplByMapId(sceneId)
      local hasUnclaimed = false
      for _, v in pairs(allTpl or {}) do
        local rlv = tonumber(exploreLevelTpl:getLv(v)) or 0
        local rid = tonumber(exploreLevelTpl:getId(v)) or 0
        local rw = exploreLevelTpl.getReward and exploreLevelTpl:getReward(v)
        local hasRw = (rw == nil and not exploreLevelTpl.getReward) or (type(rw) == "table" and next(rw) ~= nil)
        if rid > 0 and lv >= rlv and hasRw then
          local got = false
          if lStore and lStore.getExploreGotId then got = lStore:getExploreGotId(rid, sceneId) == true
          elseif csExplore and csExplore.GetExploreGotId then got = csExplore:GetExploreGotId(rid, sceneId) == true end
          if not got then hasUnclaimed = true; break end
        end
      end
      if hasUnclaimed then
        if lStore and lStore.req_worldExploreReward then lStore:req_worldExploreReward(sceneId)
        elseif csExplore and csExplore.ReqWorldExploreReward then csExplore:ReqWorldExploreReward(sceneId, function() end)
        elseif lNet and msgCode and msgCode.CSProtoWorldMapExploreReward then
          lNet:sendMessage(msgCode.CSProtoWorldMapExploreReward, { u32 = sceneId })
        end
        claimedMaps = claimedMaps + 1
      end
    end)
  end
  if claimedMaps > 0 then parts[#parts + 1] = "探索" end
end)

-- 7. 奇波对决地区等级奖
pcall(function()
  local pds = G("L_PetDuelStore")
  if not (pds and pds.req_CSProtoKiboDuelGetAreaRearwd and pds.data) then return end
  local cnt = 0
  for areaType, areaInfo in pairs(pds.data.petDuelAreaInfo or {}) do
    if areaInfo and areaInfo.getCompleteLvls then
      for _, lv in ipairs(areaInfo:getCompleteLvls() or {}) do
        pds:req_CSProtoKiboDuelGetAreaRearwd(areaType, lv)
        cnt = cnt + 1
      end
    end
  end
  if cnt > 0 then parts[#parts + 1] = "对决" end
end)

-- 8. 阅读物图鉴一键全读领星石
pcall(function()
  local cls = G("C_LibraryBookStore")
    or (CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.UI and CS.Lens.Gameplay.UI.LibraryBookStore)
  local bookStore = cls and cls.GetStore and cls.GetStore()
  if not bookStore then return end
  local seriesRead = 0
  local gt = G("L_GameTpl")
  local seriesTpl = gt and gt.getLibrarySeriesTpl and gt:getLibrarySeriesTpl()
  if seriesTpl and seriesTpl.data then
    for sid, _ in pairs(seriesTpl.data) do
      local n = tonumber(sid)
      if n and n > 0 and bookStore:IsSeriesContainNew(n) then
        bookStore:ReqBookReadBySeriesId(n)
        seriesRead = seriesRead + 1
      end
    end
  end
  if seriesRead > 0 then parts[#parts + 1] = "阅读" end
end)

-- 9. 世界 Boss 首通宝箱
pcall(function()
  local world = CS.Lens.Gameplay.Modules.Azur.AzurWorld
  local chestMgr = world and world.BossFirstChestMgr
  local lNet, msgCode = G("L_Net"), G("MsgGenCode")
  if chestMgr and chestMgr.GetChestData and lNet and msgCode and msgCode.CSProtoWorldBossChestGetReq then
    local cnt = 0
    for cid = 1, 64 do
      pcall(function()
        local cd = chestMgr:GetChestData(cid)
        if cd and not cd.isReceived and cd:ShouldShow() then
          lNet:sendMessage(msgCode.CSProtoWorldBossChestGetReq, { u32 = cid })
          cnt = cnt + 1
        end
      end)
    end
    if cnt > 0 then parts[#parts + 1] = "首通箱" end
  end
end)

-- 10. 角色好感度奖励
pcall(function()
  local hs, fs = G("L_HeroStore"), G("L_FavorabilityStore")
  if not (hs and hs.getAllHero and hs.getHeroStoreFavorRewards and fs and fs.req_getFavorabilityReward) then return end
  local cnt = 0
  for k, heroData in pairs(hs:getAllHero() or {}) do
    pcall(function()
      local rewards = hs:getHeroStoreFavorRewards(heroData)
      if rewards and #rewards > 0 then
        local hid = (hs.getHeroGuid and hs:getHeroGuid(heroData))
          or (heroData and heroData.guid) or tonumber(k)
        if hid and hid ~= 0 then
          fs:req_getFavorabilityReward(hid)
          cnt = cnt + 1
        end
      end
    end)
  end
  if cnt > 0 then parts[#parts + 1] = "好感" end
end)

-- 11. 区域/奇波委托星级宝箱
pcall(function()
  local eStore = nil
  pcall(function()
    local cls = G("C_EntrustStore")
    if cls and cls.GetStore then eStore = cls.GetStore() end
  end)
  if not eStore then eStore = G("L_EntrustStore") end
  if not (eStore and eStore.getEntrustStarNumByDifficulty and eStore.getCanReceiveRewardIdList
          and eStore.req_getEntrustReward) then return end
  local cnt = 0
  local lc = G("L_Const")
  local etEnum = (lc and lc.EntrustTypeEnum) or { AreaEntrust = 1, PetDuel = 2 }
  pcall(function()
    local s = eStore:getEntrustStarNumByDifficulty(etEnum.PetDuel, 0)
    local rlist = eStore:getCanReceiveRewardIdList(etEnum.PetDuel, s, 0)
    if rlist and ((type(rlist) == "table" and #rlist > 0)
                  or (type(rlist) == "userdata" and (tonumber(rlist.Count) or 0) > 0)) then
      eStore:req_getEntrustReward(rlist); cnt = cnt + 1
    end
  end)
  for diff = 0, 4 do
    pcall(function()
      local s = eStore:getEntrustStarNumByDifficulty(etEnum.AreaEntrust, diff)
      local rlist = eStore:getCanReceiveRewardIdList(etEnum.AreaEntrust, s, diff)
      if rlist and ((type(rlist) == "table" and #rlist > 0)
                    or (type(rlist) == "userdata" and (tonumber(rlist.Count) or 0) > 0)) then
        eStore:req_getEntrustReward(rlist); cnt = cnt + 1
      end
    end)
  end
  if cnt > 0 then parts[#parts + 1] = "委托" end
end)

-- 12. 首次/活动分享星石
pcall(function()
  local ges = G("L_GameEventStore")
  if not ges then return end
  local cnt = 0
  if ges.checkHasGetFirstShareReward and ges.req_CSProtoShareFirstReward then
    for st = 1, 4 do
      pcall(function()
        if ges:checkHasGetFirstShareReward(st) == false then
          ges:req_CSProtoShareFirstReward(st)
          cnt = cnt + 1
        end
      end)
    end
  end
  if ges.getAllGameEventDatas and ges.req_CSProtoActivityRewardAppShare then
    for actId, ev in pairs(ges:getAllGameEventDatas() or {}) do
      pcall(function()
        local ge = ev and ev.getGameEvent and ev:getGameEvent()
        if ge and ge.CheckHasGetShareReward and ge:CheckHasGetShareReward() == false then
          local aid = tonumber(actId) or (ge.activityId and tonumber(ge.activityId)) or 0
          if aid > 0 then
            ges:req_CSProtoActivityRewardAppShare(aid)
            cnt = cnt + 1
          end
        end
      end)
    end
  end
  if cnt > 0 then parts[#parts + 1] = "分享" end
end)

-- 13. 限时活动签到与达标奖励
pcall(function()
  local ges = G("L_GameEventStore")
  if not (ges and ges.getAllGameEventDatas) then return end
  local signCnt, actCnt = 0, 0
  local lc = G("L_Const")
  local arsFinish = (lc and lc.ActivityRewardState and lc.ActivityRewardState.ARS_FINISH) or 1
  for actId, ev in pairs(ges:getAllGameEventDatas() or {}) do
    pcall(function()
      local aid = tonumber(actId) or 0
      local ge = ev and ev.getGameEvent and ev:getGameEvent()
      if not ge then return end
      if ge.checkIfCanReceiveReward and ge:checkIfCanReceiveReward() == true then
        if ge.req_activityDailySign then ge:req_activityDailySign(); signCnt = signCnt + 1
        elseif ge.req_signIn then ge:req_signIn(); signCnt = signCnt + 1 end
      end
      if ges.req_CsProtoActivityReward and ge.getActivityRewards then
        local canIds = {}
        for _, rw in pairs(ge:getActivityRewards() or {}) do
          if rw and tonumber(rw.reward_state) == arsFinish and tonumber(rw.id) then
            canIds[#canIds + 1] = tonumber(rw.id)
          end
        end
        if #canIds > 0 and aid > 0 then
          ges:req_CsProtoActivityReward(aid, canIds)
          actCnt = actCnt + #canIds
        end
      end
    end)
  end
  if signCnt > 0 then parts[#parts + 1] = "签到" end
  if actCnt > 0 then parts[#parts + 1] = "活动" end
end)

-- 14. N日庆典/新手目标达标与总进度大奖
pcall(function()
  local ndCls = G("C_NDaysActivityStore")
    or (CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.UI and CS.Lens.Gameplay.UI.NDaysActivityStore)
  local nd = ndCls and ndCls.GetInstance and ndCls.GetInstance()
  if not nd then return end
  local cnt = 0
  if nd.GetTotalState and tonumber(nd:GetTotalState()) == 1 and nd.ReqTotalReward then
    nd:ReqTotalReward(); cnt = cnt + 1
  end
  if nd.GetDayIds and nd.GetTargetByGroup and nd.GetTargetStateByTargetId and nd.ReqNDayReward then
    local days = nd:GetDayIds()
    if days and tonumber(days.Count) then
      for i = 0, days.Count - 1 do
        local gid = tonumber(days[i])
        if gid then
          local tlist = nd:GetTargetByGroup(gid)
          if tlist and tonumber(tlist.Count) then
            for j = 0, tlist.Count - 1 do
              local tid = tonumber(tlist[j])
              if tid and tonumber(nd:GetTargetStateByTargetId(tid)) == 1 then
                nd:ReqNDayReward(1, tid); cnt = cnt + 1
              end
            end
          end
        end
      end
    end
  end
  if nd.GetRewardIds and nd.GetRewardStateByRewardId and nd.ReqNDayReward then
    local rlist = nd:GetRewardIds()
    if rlist and tonumber(rlist.Count) then
      for i = 0, rlist.Count - 1 do
        local rid = tonumber(rlist[i])
        if rid and tonumber(nd:GetRewardStateByRewardId(rid)) == 1 then
          nd:ReqNDayReward(2, rid); cnt = cnt + 1
        end
      end
    end
  end
  if cnt > 0 then parts[#parts + 1] = "庆典" end
end)

-- 15. 全角色临阶度（突破）奖励
pcall(function()
  local hs, gt, lNet, msgCode = G("L_HeroStore"), G("L_GameTpl"), G("L_Net"), G("MsgGenCode")
  if not (hs and hs.getAllNormalHero and hs.getHeroRank and hs.IsRankRewardGetted and gt) then return end
  local charTpl = gt:getCharDataTpl()
  if not charTpl then return end
  local cnt = 0
  for _, hero in pairs(hs:getAllNormalHero() or {}) do
    pcall(function()
      local cfgId = hs:getHeroConfigId(hero)
      local guid = hs:getHeroGuid(hero)
      local rank = tonumber(hs:getHeroRank(hero)) or 0
      local tpl = cfgId and charTpl:getTplById(cfgId)
      local rlist = tpl and charTpl:getRankReward(tpl)
      if not (guid and rank > 0 and type(rlist) == "table") then return end
      local hasUnclaimed = false
      for _, rw in ipairs(rlist) do
        local needLv = rw and tonumber(rw.level) or 0
        if needLv > 0 and rank >= needLv and not hs:IsRankRewardGetted(hero, needLv) then
          hasUnclaimed = true; break
        end
      end
      if hasUnclaimed then
        if hs.req_heroRankReward then
          hs:req_heroRankReward(guid, 0)
        elseif lNet and msgCode and msgCode.CSProtoHeroRankReward then
          lNet:sendMessage(msgCode.CSProtoHeroRankReward, { hero_id = guid, rank_id = 0 })
        end
        cnt = cnt + 1
      end
    end)
  end
  if cnt > 0 then parts[#parts + 1] = "突破" end
end)

-- 16. 商城 0 元免费礼包（严格校验非现金且价格 == 0 且无消耗）
pcall(function()
  local cnt = 0
  local mss, gt = G("L_MoneyShopStore"), G("L_GameTpl")
  if mss and mss.getShopList and mss.getGoodsInfo and mss.req_buyMoneyShopGoods then
    local msTpl = gt and gt.getMoneyShopTpl and gt:getMoneyShopTpl()
    local goodsTpl = gt and gt.getGoodsPurchaseTpl and gt:getGoodsPurchaseTpl()
    if msTpl and msTpl.data and goodsTpl then
      for shopId, _ in pairs(msTpl.data) do
        pcall(function()
          local sid = tonumber(shopId)
          if not sid then return end
          for _, slotInfo in pairs(mss:getShopList(sid) or {}) do
            local gid = slotInfo and tonumber(slotInfo.goodsId)
            local slotId = slotInfo and tonumber(slotInfo.slotId)
            local gInfo = gid and mss:getGoodsInfo(gid)
            local gCfg = gid and goodsTpl:getTplById(gid)
            if gInfo and gCfg and not gInfo.isSoldOut
               and ((tonumber(gInfo.deadTime) or 0) <= 0 or not gInfo.isExpired) then
              local isCash = goodsTpl.getIsCashGoods and goodsTpl:getIsCashGoods(gCfg)
              local costList = goodsTpl.getCostId and goodsTpl:getCostId(gCfg)
              local price = tonumber(gInfo.currency) or 999999
              if not isCash and price == 0
                 and (type(costList) ~= "table" or #costList == 0) and slotId then
                mss:req_buyMoneyShopGoods(sid, slotId, 1)
                cnt = cnt + 1
              end
            end
          end
        end)
      end
    end
  end
  if cnt > 0 then parts[#parts + 1] = "免费礼包" end
end)

-- 17. 爬塔积分奖励
pcall(function()
  local tStore = G("L_TowerStore") or (CS.Lens.Gameplay.UI and CS.Lens.Gameplay.UI.TowerStore)
  if tStore and tStore.getTowerScoreRewards and tStore.req_CSProtoTowerScoreReward then
    local cnt = 0
    for _, rw in pairs(tStore:getTowerScoreRewards() or {}) do
      if rw and rw.canGet and not rw.isGot and tonumber(rw.id) then
        tStore:req_CSProtoTowerScoreReward(tonumber(rw.id))
        cnt = cnt + 1
      end
    end
    if cnt > 0 then parts[#parts + 1] = "爬塔" end
  end
end)

return tostring(#parts) .. "|" .. table.concat(parts, "/")
