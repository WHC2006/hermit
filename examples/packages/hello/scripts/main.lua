-- Example Hermit package script (Lua 5.4 sandbox).
local function setting(key, default)
  local v = hermit.settings.get(key, nil)
  if v == nil then return default end
  return v
end

function greet(args)
  local word = setting("greeting", "Hello")
  local who = (args and args.name) or "world"
  return word .. ", " .. who .. "!"
end

function before_tool(hook)
  -- Observation / policy hook example: deny nothing by default.
  hermit.log("before_tool " .. tostring(hook.tool))
  return {action = "allow"}
end

function run(args)
  local who = "world"
  if args and args.args and args.args[1] then who = args.args[1] end
  return greet({name = who})
end
