local function fib(n) if n < 2 then return n end return fib(n-1) + fib(n-2) end
local t, s = {}, 0
for round = 1, ROUNDS or 40 do
  for i = 1, 3000 do t[i] = (i * 7919 + round) % 1013 end
  table.sort(t)
  local parts = {}
  for i = 1, 300 do parts[#parts+1] = string.format("%d:%s", t[i*10], ("x"):rep(i % 7)) end
  local str = table.concat(parts, ",")
  local n = 0
  for w in str:gmatch("%d+") do n = n + tonumber(w) end
  s = (s + n + fib(18) + #str) % 1000000007
  print(round, s)
end
