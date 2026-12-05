-- Execute only after the Game scheduler stops accepting new work.
-- Reward claims, movement and planting already accepted by the game cannot be undone.
local errors = {}
local function stop(name, method, argument)
  local state = rawget(_G, name)
  if type(state) ~= "table" or type(state[method]) ~= "function" then return end
  local ok, result = pcall(state[method], argument)
  if not ok or (type(result) == "string" and result:sub(1, 4) == "ERR|") then
    errors[#errors + 1] = name .. ":" .. tostring(result):gsub("[|\r\n]", " ")
  end
end
stop("__kibo_exp", "stop")
stop("__kibo_task", "stop")
stop("__kibo_story", "stop")
stop("__kibo_fish", "set", false)
stop("__kibo_pick", "stop")
stop("__kibo_util", "stop")
stop("__kibo_aura", "stop")
return #errors == 0 and "ok" or ("ERR|" .. table.concat(errors, ";"))
