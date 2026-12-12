/*
** 运行时停止信号的共享定义。
**
** lua_runtime 抛出的 "该脚本应该停止" 不是普通错误：脚本用 pcall/xpcall 可以接住
** 任何 Lua 错误，如果它接住后继续执行，停止请求就永远送不到 run_file() 的顶层
** lua_pcall()。所以 lbaselib.c（pcall/xpcall）和 lcorolib.c（coroutine.resume）
** 在捕获到错误后都要问一次 lua_runtime_abort_pending()，为真就把同一类错误重新
** 抛出去，让 unwind 一路走到顶层。
**
** 这个判定由 lua_runtime.cpp 实现，读的是每个 state 的 RtosContext（存在 Lua 的
** extra space 里，脚本不可见）。
**
** 这里只前向声明 lua_State、不 include lua.h：lua_runtime.cpp 是先 include 本文件、
** 再 include lua.hpp 的，如果这里先把 lua.h 拉进来，lua.hpp 的 extern "C" 就会被
** include guard 跳过，整个 Lua C API 变成 C++ 链接，链接期全是 mangle 名。
*/
#ifndef LUA_ABORT_H
#define LUA_ABORT_H

#define LUA_RUNTIME_ABORT_MESSAGE "Lua script aborted because runtime abort was requested"

#ifdef __cplusplus
extern "C" {
#endif

struct lua_State;

/* OTA 进行中 / 单应用 stop_app() / abort_all() 任一成立时返回 1。 */
int lua_runtime_abort_pending(struct lua_State *L);

#ifdef __cplusplus
}
#endif

#endif
