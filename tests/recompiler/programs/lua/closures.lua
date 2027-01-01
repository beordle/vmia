local function counter() local c=0 return function() c=c+1 return c end end
local a,b=counter(),counter() a() a() print(a(),b())
local mt={__add=function(x,y) return setmetatable({v=x.v+y.v},getmetatable(x)) end,__tostring=function(x) return "V"..x.v end,__index=function(t,k) return k.."!" end,__lt=function(x,y) return x.v<y.v end,__call=function(s,q) return q*2 end,__len=function() return 77 end,__concat=function(a,b) return "cat" end,__eq=function() return true end}
local x,y=setmetatable({v=1},mt),setmetatable({v=2},mt)
print(tostring(x+y),x.foo,x<y,x(21),#x,x..y,x==y)
print(select('#',1,2,3),select(2,'a','b','c'))
for k,v in ipairs{5,6,7} do io.write(k,'=',v,' ') end print()
local t={} for i=1,50 do t[#t+1]=i*i end print(#t,t[50],table.unpack(t,1,5))
print(table.concat(t,',',1,10)) table.remove(t,1) table.insert(t,3,'z') print(t[1],t[3],#t)
