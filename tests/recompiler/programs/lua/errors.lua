print(pcall(error,"boom")) print(type(select(2,pcall(error,{1})))) print(pcall(function() local x=nil; return x.y end)) print(select(2,pcall(function() return 1+{} end)))
print(xpcall(function() error("deep",2) end,function(m) return "H:"..tostring(m) end)) print(select(2,pcall(string.rep))) print(load("x = = 1")) print(pcall(load("return 1,2,3")))
local function r(n) if n==0 then error("end") end r(n-1) end print(pcall(r,50)) print(pcall(string.format,"%d","x"))
local ok,e=pcall(function() local function f() return f()+1 end return f() end) print(ok,(e:gsub("\n.*","")))
