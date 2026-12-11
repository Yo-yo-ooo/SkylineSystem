/*
** SkylineSystem 专用的 luaL_openlibs。
**
** 上游 src/lib_init.c 的 lj_lib_load 无条件引用 luaopen_io / luaopen_os /
** luaopen_package / luaopen_jit。这四个库分别依赖 popen/fork/waitpid、
** getenv/system/setlocale、dlopen/dlsym 与 mcode，freestanding 的用户态
** 一个都提供不了，所以它们整体不进 luajit.so。
**
** 本文件给出等价的 luaL_openlibs，只开桌面沙箱真正用得到的库：
**   base（含 coroutine）/ table / string / math / debug / bit
** 注意 LuaJIT 2.1 是 Lua 5.1 语法，没有独立的 coroutine 库（并进 base），
** 也没有 utf8 库（Lua 5.3 才有）。
**
** SPDX-FileCopyrightText: 2026 Yo-yo-ooo
** SPDX-License-Identifier: MIT
*/

#define lib_init_c
#define LUA_LIB

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include "lj_arch.h"

static const luaL_Reg lj_lib_load[] = {
  { "",			luaopen_base },		/* 含 coroutine */
  { LUA_TABLIBNAME,	luaopen_table },
  { LUA_STRLIBNAME,	luaopen_string },
  { LUA_MATHLIBNAME,	luaopen_math },
  { LUA_DBLIBNAME,	luaopen_debug },
  { LUA_BITLIBNAME,	luaopen_bit },
  { NULL,		NULL }
};

LUALIB_API void luaL_openlibs(lua_State *L)
{
  const luaL_Reg *lib;
  for (lib = lj_lib_load; lib->func; lib++) {
    lua_pushcfunction(L, lib->func);
    lua_pushstring(L, lib->name);
    lua_call(L, 1, 0);
  }
}
