// The transports do not touch Lua; the stub dmsdk only needs the types
#pragma once
struct lua_State;
typedef int (*lua_CFunction)(lua_State*);
struct luaL_Reg { const char* name; lua_CFunction func; };
