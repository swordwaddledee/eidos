/*
 * sdk/mod_lua.h -- sandboxed Lua code mods (docs/mod-code-lua.md).
 */
#ifndef BW_PORT_MOD_LUA_H
#define BW_PORT_MOD_LUA_H
#include <stddef.h>
#include "types.h"
#include "mod_api.h"
#ifdef __cplusplus
extern "C" {
#endif
int bw_mod_lua_available(void);
int bw_mod_lua_is_script(const char *path);
void *bw_mod_lua_open(const char *path, const char *root, const char *label, char *err, size_t err_size);
int bw_mod_lua_start(void *lua, const BwModHost *host, void **state);
void bw_mod_lua_stop(void *lua);
void bw_mod_lua_close(void *lua);
void bw_mod_lua_tick_all(void);
#ifdef __cplusplus
}
#endif
#endif
