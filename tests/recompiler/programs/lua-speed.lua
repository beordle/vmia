local function fib(n) if n<2 then return n end return fib(n-1)+fib(n-2) end
local t={} for i=1,2000000 do t[i]=i*7%1000 end table.sort(t)
local s=0 for i=1,#t do s=s+t[i] end
local p={} for i=1,200000 do p[#p+1]=string.format("%d:%s",i,("x"):rep(i%7)) end
print(fib(32),s,#table.concat(p,","))
