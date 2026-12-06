#include "lua_fs.h"

#ifdef LUA_RUNTIME_STUB
struct lua_State;

namespace esphome {
namespace lua_runtime {

void register_fs_api(lua_State *) {}

}  // namespace lua_runtime
}  // namespace esphome

#else

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "lua.hpp"
#include "lua_runtime.h"

namespace esphome {
namespace lua_runtime {

static bool stat_path(const char *path, struct stat *st) { return path != nullptr && stat(path, st) == 0; }

static int lua_fs_exists(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
  struct stat st;
  // 读卡器模式下 SD 卡在电脑手里：绝不进 FATFS（见 lua_runtime.h 的闸门说明）。
  StorageGuard storage;
  if (!storage.ok()) luaL_error(L, "%s", LUA_STORAGE_UNAVAILABLE_ERROR);
  lua_pushboolean(L, stat_path(path, &st));
  return 1;
}

static int lua_fs_isdir(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
  struct stat st;
  StorageGuard storage;
  if (!storage.ok()) luaL_error(L, "%s", LUA_STORAGE_UNAVAILABLE_ERROR);
  lua_pushboolean(L, stat_path(path, &st) && S_ISDIR(st.st_mode));
  return 1;
}

static int lua_fs_listdir(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);

  // 先把名字收进 vector，出了闸门再建表：建表要分配内存（可能抛），不能在持锁时抛。
  std::vector<std::string> names;
  {
    StorageGuard storage;
    if (!storage.ok()) luaL_error(L, "%s", LUA_STORAGE_UNAVAILABLE_ERROR);
    DIR *dir = opendir(path);
    if (dir == nullptr) {
      lua_pushnil(L);
      lua_pushfstring(L, "%s", strerror(errno));
      return 2;
    }
    while (dirent *entry = readdir(dir)) {
      const char *name = entry->d_name;
      if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
      names.emplace_back(name);
    }
    closedir(dir);
  }

  lua_newtable(L);
  int index = 1;
  for (const auto &name : names) {
    lua_pushlstring(L, name.c_str(), name.size());
    lua_rawseti(L, -2, index++);
  }
  return 1;
}

void register_fs_api(lua_State *L) {
  lua_newtable(L);
  lua_pushcfunction(L, lua_fs_exists);
  lua_setfield(L, -2, "exists");
  lua_pushcfunction(L, lua_fs_isdir);
  lua_setfield(L, -2, "isdir");
  lua_pushcfunction(L, lua_fs_listdir);
  lua_setfield(L, -2, "listdir");
  lua_setglobal(L, "fs");
}

}  // namespace lua_runtime
}  // namespace esphome

#endif
