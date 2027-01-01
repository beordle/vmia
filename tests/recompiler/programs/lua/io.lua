local n="out.tmp" local f=assert(io.open(n,"w")) f:write("line1\nline2\n",42,"\n") f:close() for l in io.lines(n) do print(l) end
local f=io.open(n) print(f:read("l","n")) print(f:seek("set",0),f:read("a")) f:close() print(io.open("nonexist")) print(os.remove(n)) print(type(os.time()),type(os.clock()),os.getenv("NOPE"))
print(os.date("!%Y-%m-%d",0)) print(os.time{year=2020,month=1,day=1,hour=12})
