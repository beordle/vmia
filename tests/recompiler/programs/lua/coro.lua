local c=coroutine.create(function(a,b) print("in",a,b) local x=coroutine.yield(a+b) print("got",x) local y,z=coroutine.yield(x*2) return y+z end)
print(coroutine.resume(c,1,2)) print(coroutine.resume(c,10)) print(coroutine.resume(c,3,4)) print(coroutine.resume(c)) print(coroutine.status(c))
local g=coroutine.wrap(function() for i=1,5 do coroutine.yield(i) end end) for i=1,5 do io.write(g()," ") end print()
local d=coroutine.create(function() error("inside") end) print(coroutine.resume(d)) print(coroutine.isyieldable(),coroutine.running()~=nil)
