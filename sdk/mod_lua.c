/*
 * sdk/mod_lua.c -- isolated Lua states, bounded execution and transactional
 * hot reload. See docs/mod-code-lua.md.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include "mod_lua.h"
#include "mod_frame.h"
#include "mod_state.h"

#if defined(EIDOS_HAVE_LUA)
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>

#define LUA_MODS_MAX 16u
#define LUA_EVENT_SLOTS 160u
#define LUA_MEMORY_LIMIT (8u * 1024u * 1024u)
#define LUA_FILE_LIMIT (1024u * 1024u)
#define LUA_STATE_LIMIT (4u * 1024u * 1024u)
#define LUA_STEP_BUDGET 100000u
#define LUA_CALL_DEPTH 8u
#define LUA_HANDLERS_KEY "eidos.event.handlers"
#define LUA_FRAME_KEY "eidos.frame.handler"
#define LUA_MOD_KEY "eidos.mod"

typedef struct LuaHeap { size_t used; } LuaHeap;
typedef struct BwLuaMod {
    char label[96];
    char path[1200];
    char root[1200];
    char ns[96];
    const BwModHost *host;
    lua_State *state;
    LuaHeap heaps[2];
    LuaHeap *active_heap;
    LuaHeap *next_heap;
    unsigned char registered[LUA_EVENT_SLOTS];
    int frame_slot;
    int frame_registered;
    unsigned int call_depth;
    unsigned int budget;
    time_t mtime, failed_mtime;
    off_t file_size, failed_size;
} BwLuaMod;

static BwLuaMod *g_lua_mods[LUA_MODS_MAX];
extern const char *bw_mod_savedata_namespace(void) __attribute__((weak));
extern void bw_mod_savedata_set_namespace(const char *ns) __attribute__((weak));
extern void bw_mod_savedata_set_api(u32 api) __attribute__((weak));

static void copy_text(char *dst, size_t size, const char *src)
{
    size_t n;
    if (!size) return;
    if (!src) { dst[0] = '\0'; return; }
    n = strlen(src);
    if (n >= size) n = size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void *lua_bounded_alloc(void *ud, void *ptr, size_t old_size, size_t new_size)
{
    LuaHeap *heap = (LuaHeap *)ud;
    size_t prior = ptr ? old_size : 0u;
    void *next;
    if (!new_size) {
        if (ptr) {
            free(ptr);
            heap->used = heap->used >= prior ? heap->used - prior : 0u;
        }
        return NULL;
    }
    if (new_size > prior &&
        new_size - prior > LUA_MEMORY_LIMIT -
            (heap->used > LUA_MEMORY_LIMIT ? LUA_MEMORY_LIMIT : heap->used))
        return NULL;
    next = realloc(ptr, new_size);
    if (!next) return NULL;
    heap->used = heap->used - prior + new_size;
    return next;
}

static void lua_log(BwLuaMod *mod, const char *message)
{
    fprintf(stderr, "eidos: mod %s: %s\n",
            mod ? mod->label : "Lua", message ? message : "(no message)");
}

static void lua_budget_hook(lua_State *L, lua_Debug *ar)
{
    BwLuaMod *mod;
    (void)ar;
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_MOD_KEY);
    mod = (BwLuaMod *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    if (!mod || mod->budget < 1000u) {
        luaL_error(L, "instruction budget exceeded");
        return;
    }
    mod->budget -= 1000u;
}

static int lua_call(BwLuaMod *mod, lua_State *L, int nargs, int nresults)
{
    int rc;
    if (mod->call_depth >= LUA_CALL_DEPTH) {
        lua_log(mod, "Lua callback nesting limit exceeded");
        return LUA_ERRRUN;
    }
    mod->call_depth++;
    mod->budget = LUA_STEP_BUDGET;
    lua_sethook(L, lua_budget_hook, LUA_MASKCOUNT, 1000);
    rc = lua_pcall(L, nargs, nresults, 0);
    lua_sethook(L, NULL, 0, 0);
    mod->call_depth--;
    if (rc != LUA_OK) {
        const char *why = lua_tostring(L, -1);
        lua_log(mod, why ? why : "Lua call failed");
        lua_pop(L, 1);
    }
    return rc;
}

static const struct { const char *name; u32 kind; } event_names[] = {
    {"game.new", BW_EVENT_GAME_NEW}, {"save.begin", BW_EVENT_SAVE_BEGIN},
    {"save.done", BW_EVENT_SAVE_DONE}, {"save.load", BW_EVENT_SAVE_LOAD},
    {"game.cleared", BW_EVENT_GAME_CLEARED}, {"route.change", BW_EVENT_ROUTE_CHANGE},
    {"map.warp", BW_EVENT_MAP_WARP}, {"player.step", BW_EVENT_PLAYER_STEP},
    {"trainer.spotted", BW_EVENT_TRAINER_SPOTTED}, {"npc.talk", BW_EVENT_NPC_TALK},
    {"menu.open", BW_EVENT_MENU_OPEN}, {"menu.build", BW_EVENT_MENU_BUILD},
    {"encounter.wild", BW_EVENT_ENCOUNTER_WILD},
    {"encounter.static", BW_EVENT_ENCOUNTER_STATIC},
    {"encounter.trainer", BW_EVENT_ENCOUNTER_TRAINER},
    {"battle.start", BW_EVENT_BATTLE_START}, {"battle.end", BW_EVENT_BATTLE_END},
    {"battle.turn", BW_EVENT_BATTLE_TURN}, {"item.add", BW_EVENT_ITEM_ADD},
    {"item.use", BW_EVENT_ITEM_USE}, {"money.change", BW_EVENT_MONEY_CHANGE},
    {"badge.get", BW_EVENT_BADGE_GET}, {"flag.set", BW_EVENT_FLAG_SET},
    {"script.done", BW_EVENT_SCRIPT_DONE}, {"season.change", BW_EVENT_SEASON_CHANGE},
    {"text_input.done", BW_EVENT_TEXT_INPUT_DONE}, {"world", BW_EVENT_WORLD},
    {"ap", BW_EVENT_AP}, {NULL, 0u}
};

static const char *event_name(u32 kind)
{
    u32 i;
    for (i = 0; event_names[i].name; i++)
        if (event_names[i].kind == kind) return event_names[i].name;
    return "unknown";
}
static int event_kind(const char *name, u32 *kind)
{
    u32 i;
    for (i = 0; event_names[i].name; i++)
        if (!strcmp(event_names[i].name, name)) { *kind = event_names[i].kind; return 0; }
    return -1;
}
static void set_int(lua_State *L, const char *key, lua_Integer value)
{
    lua_pushinteger(L, value); lua_setfield(L, -2, key);
}
static void set_bool(lua_State *L, const char *key, int value)
{
    lua_pushboolean(L, value); lua_setfield(L, -2, key);
}
static void push_event(lua_State *L, const BwEvent *event)
{
    lua_newtable(L);
    set_int(L, "kind", event->kind);
    set_int(L, "size", event->size);
    lua_pushstring(L, event_name(event->kind)); lua_setfield(L, -2, "name");
    switch (event->kind) {
    case BW_EVENT_NPC_TALK:
        if (event->size >= sizeof(BwNpcTalk)) {
            const BwNpcTalk *e = (const BwNpcTalk *)event;
            set_int(L, "zone", e->zone); set_int(L, "object_id", e->object_id);
            set_int(L, "script_id", e->script_id);
        }
        break;
    case BW_EVENT_ROUTE_CHANGE:
        if (event->size >= sizeof(BwRouteChange)) {
            const BwRouteChange *e = (const BwRouteChange *)event;
            set_int(L, "zone", e->zone); set_int(L, "prev_zone", e->prev_zone);
            set_int(L, "season", e->season); set_int(L, "how", e->how);
        }
        break;
    case BW_EVENT_PLAYER_STEP:
        if (event->size >= sizeof(BwPlayerStep)) {
            const BwPlayerStep *e = (const BwPlayerStep *)event;
            set_int(L, "zone", e->zone); set_int(L, "x", e->x);
            set_int(L, "y", e->y); set_int(L, "z", e->z);
            set_int(L, "dir", e->dir); set_int(L, "mode", e->mode);
        }
        break;
    case BW_EVENT_TRAINER_SPOTTED:
        if (event->size >= sizeof(BwTrainerSpotted)) {
            const BwTrainerSpotted *e = (const BwTrainerSpotted *)event;
            set_int(L, "trainer_id", e->trainer_id); set_int(L, "partner_id", e->partner_id);
            set_int(L, "distance", e->distance);
        }
        break;
    case BW_EVENT_ENCOUNTER_TRAINER:
        if (event->size >= sizeof(BwEncounterTrainer)) {
            const BwEncounterTrainer *e = (const BwEncounterTrainer *)event;
            set_int(L, "trainer_id", e->trainer_id); set_int(L, "partner_id", e->partner_id);
            set_int(L, "format", e->format);
        }
        break;
    case BW_EVENT_BATTLE_START:
        if (event->size >= sizeof(BwBattleStart)) {
            const BwBattleStart *e = (const BwBattleStart *)event;
            set_bool(L, "wild", e->wild); set_int(L, "format", e->format);
            set_int(L, "trainer_id", e->trainer_id[0]);
            set_int(L, "partner_id", e->trainer_id[1]);
            set_int(L, "level_adjust", e->level_adjust);
        }
        break;
    case BW_EVENT_BATTLE_END:
        if (event->size >= sizeof(BwBattleEnd)) {
            const BwBattleEnd *e = (const BwBattleEnd *)event;
            set_int(L, "outcome", e->outcome); set_bool(L, "wild", e->wild);
            set_int(L, "trainer_id", e->trainer_id[0]);
            set_int(L, "partner_id", e->trainer_id[1]); set_int(L, "turns", e->turns);
        }
        break;
    case BW_EVENT_SCRIPT_DONE:
        if (event->size >= sizeof(BwScriptDone)) {
            const BwScriptDone *e = (const BwScriptDone *)event;
            set_int(L, "ticket", e->ticket); set_int(L, "script_id", e->script_id);
        }
        break;
    default: break;
    }
}

static BwLuaMod *mod_from_lua(lua_State *L)
{
    return (BwLuaMod *)lua_touserdata(L, lua_upvalueindex(1));
}
static int lua_event_handler(void *state, BwEvent *event);
static void lua_frame_run(u32 slot);
#define LUA_FRAME_FN(n) static void lua_frame_##n(void) { lua_frame_run(n); }
LUA_FRAME_FN(0) LUA_FRAME_FN(1) LUA_FRAME_FN(2) LUA_FRAME_FN(3)
LUA_FRAME_FN(4) LUA_FRAME_FN(5) LUA_FRAME_FN(6) LUA_FRAME_FN(7)
LUA_FRAME_FN(8) LUA_FRAME_FN(9) LUA_FRAME_FN(10) LUA_FRAME_FN(11)
LUA_FRAME_FN(12) LUA_FRAME_FN(13) LUA_FRAME_FN(14) LUA_FRAME_FN(15)
#undef LUA_FRAME_FN
static const BwFrameHandler lua_frame_functions[LUA_MODS_MAX] = {
    lua_frame_0, lua_frame_1, lua_frame_2, lua_frame_3,
    lua_frame_4, lua_frame_5, lua_frame_6, lua_frame_7,
    lua_frame_8, lua_frame_9, lua_frame_10, lua_frame_11,
    lua_frame_12, lua_frame_13, lua_frame_14, lua_frame_15
};

static int l_log(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    const char *s = luaL_tolstring(L, 1, NULL);
    lua_log(m, s); lua_pop(L, 1); return 0;
}
static int l_message(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    const char *s = luaL_checkstring(L, 1);
    if (m->host && m->host->services && m->host->services->message)
        m->host->services->message(s);
    return 0;
}
static int l_popup(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    const char *title = luaL_checkstring(L, 1);
    const char *body = luaL_checkstring(L, 2);
    u32 icon = (u32)luaL_optinteger(L, 3, 0);
    int rc = -1;
    if (m->host && m->host->services && m->host->services->popup)
        rc = m->host->services->popup(title, body, icon);
    lua_pushboolean(L, rc == 0); return 1;
}
static int l_on(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    const char *name = luaL_checkstring(L, 1);
    u32 kind;
    int handlers;
    if (event_kind(name, &kind) != 0 || kind >= LUA_EVENT_SLOTS)
        return luaL_error(L, "unknown or unsupported event '%s'", name);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_HANDLERS_KEY);
    lua_rawgeti(L, -1, (lua_Integer)kind);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1); lua_newtable(L);
        lua_pushvalue(L, -1); lua_rawseti(L, -3, (lua_Integer)kind);
    }
    handlers = lua_absindex(L, -1);
    lua_pushvalue(L, 2);
    lua_rawseti(L, handlers, (lua_Integer)lua_rawlen(L, handlers) + 1);
    lua_pop(L, 2);
    if (!m->registered[kind]) {
        if (!m->host || !m->host->on || m->host->on(kind, lua_event_handler) != 0)
            return luaL_error(L, "could not subscribe to event '%s'", name);
        m->registered[kind] = 1;
    }
    lua_pushboolean(L, 1); return 1;
}
static int l_on_frame(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_pushvalue(L, 1); lua_setfield(L, LUA_REGISTRYINDEX, LUA_FRAME_KEY);
    if (!m->frame_registered && m->host && m->host->services &&
        m->host->services->on_frame && m->frame_slot >= 0) {
        m->host->services->on_frame(lua_frame_functions[m->frame_slot]);
        m->frame_registered = 1;
    }
    lua_pushboolean(L, 1); return 1;
}
static int l_state_load(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    char *buf;
    s32 got;
    if (!m->host || !m->host->services || !m->host->services->state_load) {
        lua_pushnil(L); return 1;
    }
    buf = (char *)malloc(LUA_STATE_LIMIT);
    if (!buf) return luaL_error(L, "out of memory reading mod state");
    got = m->host->services->state_load(buf, LUA_STATE_LIMIT);
    if (got < 0) { free(buf); lua_pushnil(L); return 1; }
    if ((u32)got > LUA_STATE_LIMIT) { free(buf); return luaL_error(L, "saved state exceeds limit"); }
    lua_pushlstring(L, buf, (size_t)got); free(buf); return 1;
}
static int l_state_store(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    size_t size;
    const char *bytes = luaL_checklstring(L, 1, &size);
    int rc = -1;
    if (size > LUA_STATE_LIMIT) return luaL_error(L, "saved state exceeds limit");
    if (m->host && m->host->services && m->host->services->state_store)
        rc = m->host->services->state_store(bytes, (u32)size);
    lua_pushboolean(L, rc == 0); return 1;
}
static int l_state_clear(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    int rc = -1;
    if (m->host && m->host->services && m->host->services->state_clear)
        rc = m->host->services->state_clear();
    lua_pushboolean(L, rc == 0); return 1;
}
static int l_random(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    lua_Integer low = 1, high;
    u32 value;
    if (!m->host || !m->host->services || !m->host->services->rand_next)
        return luaL_error(L, "Eidos random service is unavailable");
    value = m->host->services->rand_next();
    if (lua_gettop(L) == 0) { lua_pushnumber(L, (lua_Number)value / 4294967296.0); return 1; }
    if (lua_gettop(L) == 1) high = luaL_checkinteger(L, 1);
    else { low = luaL_checkinteger(L, 1); high = luaL_checkinteger(L, 2); }
    if (high < low || (u64)(high - low + 1) > 0xFFFFFFFFu)
        return luaL_error(L, "invalid random interval");
    lua_pushinteger(L, low + (lua_Integer)(value % (u32)(high - low + 1))); return 1;
}
static int l_random_seed(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    lua_Integer seed = luaL_checkinteger(L, 1);
    if (m->host && m->host->services && m->host->services->rand_seed)
        m->host->services->rand_seed((u64)seed);
    return 0;
}
static int l_avatar_spawn(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    u32 id = 0;
    if (m->host && m->host->services && m->host->services->avatar_create)
        id = m->host->services->avatar_create((u32)luaL_checkinteger(L, 1),
            (s16)luaL_checkinteger(L, 2), (s16)luaL_checkinteger(L, 3),
            (u8)luaL_optinteger(L, 4, 0));
    lua_pushinteger(L, id); return 1;
}
static int l_avatar_move(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    if (m->host && m->host->services && m->host->services->avatar_move)
        m->host->services->avatar_move((u32)luaL_checkinteger(L, 1),
            (s16)luaL_checkinteger(L, 2), (s16)luaL_checkinteger(L, 3),
            (s16)luaL_checkinteger(L, 4), (u8)luaL_checkinteger(L, 5),
            (u8)luaL_optinteger(L, 6, 0));
    return 0;
}
static int l_avatar_remove(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    if (m->host && m->host->services && m->host->services->avatar_delete)
        m->host->services->avatar_delete((u32)luaL_checkinteger(L, 1));
    return 0;
}
static int safe_lib_name(const char *name)
{
    const char *p;
    size_t n;
    if (!name || strncmp(name, "lib/", 4) || strstr(name, "..") ||
        strchr(name, '\\') || strchr(name, ':') || !name[4]) return 0;
    for (p = name; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-' ||
              *p == '.' || *p == '/')) return 0;
    n = strlen(name);
    return n > 4 && !strcmp(name + n - 4, ".lua");
}
static int read_script(const char *path, char **out, size_t *size_out)
{
    FILE *f = fopen(path, "rb");
    long size;
    char *data;
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) || (size = ftell(f)) < 0 ||
        (unsigned long)size > LUA_FILE_LIMIT || fseek(f, 0, SEEK_SET)) {
        fclose(f); return -1;
    }
    data = (char *)malloc((size_t)size + 1u);
    if (!data) { fclose(f); return -1; }
    if (size && fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data); fclose(f); return -1;
    }
    data[size] = '\0'; fclose(f); *out = data; *size_out = (size_t)size; return 0;
}
static int l_include(lua_State *L)
{
    BwLuaMod *m = mod_from_lua(L);
    const char *rel = luaL_checkstring(L, 1);
    char path[2400], *source;
    size_t size;
    int rc;
    if (!safe_lib_name(rel)) return luaL_error(L, "include must name a .lua file under lib/");
    if (snprintf(path, sizeof(path), "%s/%s", m->root, rel) >= (int)sizeof(path))
        return luaL_error(L, "include path too long");
    if (read_script(path, &source, &size)) return luaL_error(L, "could not read library %s", rel);
    rc = luaL_loadbufferx(L, source, size, rel, "t");
    free(source);
    if (rc != LUA_OK) return lua_error(L);
    return lua_call(m, L, 0, LUA_MULTRET);
}
static void add_function(lua_State *L, BwLuaMod *m, const char *name, lua_CFunction fn)
{
    lua_pushlightuserdata(L, m); lua_pushcclosure(L, fn, 1); lua_setfield(L, -2, name);
}
static int setup_state(BwLuaMod *m, lua_State **out, LuaHeap *heap,
                       char *err, size_t err_size)
{
    lua_State *L;
    char *source;
    size_t source_size;
    int rc;
    heap->used = 0;
    L = lua_newstate(lua_bounded_alloc, heap);
    if (!L) { snprintf(err, err_size, "Lua allocation failed (8 MiB limit)"); return -1; }

    luaL_requiref(L, "_G", luaopen_base, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1); lua_pop(L, 1);

    lua_pushnil(L); lua_setglobal(L, "dofile");
    lua_pushnil(L); lua_setglobal(L, "loadfile");
    lua_pushnil(L); lua_setglobal(L, "load");
    lua_pushnil(L); lua_setglobal(L, "collectgarbage");
    lua_pushnil(L); lua_setglobal(L, "require");
    lua_pushnil(L); lua_setglobal(L, "io");
    lua_pushnil(L); lua_setglobal(L, "os");
    lua_pushnil(L); lua_setglobal(L, "debug");
    lua_pushnil(L); lua_setglobal(L, "package");

    /* Lua's built-in PRNG is not tied to Eidos' deterministic mod RNG. */
    lua_getglobal(L, "math");
    add_function(L, m, "random", l_random);
    add_function(L, m, "randomseed", l_random_seed);
    lua_pop(L, 1);

    lua_pushlightuserdata(L, m); lua_setfield(L, LUA_REGISTRYINDEX, LUA_MOD_KEY);
    lua_newtable(L); lua_setfield(L, LUA_REGISTRYINDEX, LUA_HANDLERS_KEY);
    lua_newtable(L);
    add_function(L, m, "log", l_log);
    add_function(L, m, "message", l_message);
    add_function(L, m, "popup", l_popup);
    add_function(L, m, "on", l_on);
    add_function(L, m, "on_frame", l_on_frame);
    add_function(L, m, "random", l_random);
    add_function(L, m, "random_seed", l_random_seed);
    add_function(L, m, "include", l_include);
    lua_newtable(L);
    add_function(L, m, "load", l_state_load);
    add_function(L, m, "store", l_state_store);
    add_function(L, m, "clear", l_state_clear);
    lua_setfield(L, -2, "state");
    lua_newtable(L);
    add_function(L, m, "spawn", l_avatar_spawn);
    add_function(L, m, "move", l_avatar_move);
    add_function(L, m, "remove", l_avatar_remove);
    lua_setfield(L, -2, "avatar");
    lua_setglobal(L, "eidos");

    if (read_script(m->path, &source, &source_size)) {
        snprintf(err, err_size, "could not read Lua script %s", m->path);
        lua_close(L); return -1;
    }
    rc = luaL_loadbufferx(L, source, source_size, m->path, "t");
    free(source);
    if (rc == LUA_OK) rc = lua_call(m, L, 0, 0);
    if (rc != LUA_OK) {
        const char *why = lua_tostring(L, -1);
        snprintf(err, err_size, "%s", why ? why : "Lua script failed");
        lua_close(L); return -1;
    }
    *out = L; return 0;
}

static void push_event(lua_State *L, const BwEvent *event)
{
    lua_newtable(L);
    set_int(L, "kind", event->kind);
    set_int(L, "size", event->size);
    lua_pushstring(L, event_name(event->kind));
    lua_setfield(L, -2, "name");
    switch (event->kind) {
    case BW_EVENT_NPC_TALK:
        if (event->size >= sizeof(BwNpcTalk)) {
            const BwNpcTalk *e = (const BwNpcTalk *)event;
            set_int(L, "zone", e->zone);
            set_int(L, "object_id", e->object_id);
            set_int(L, "script_id", e->script_id);
        }
        break;
    case BW_EVENT_ROUTE_CHANGE:
        if (event->size >= sizeof(BwRouteChange)) {
            const BwRouteChange *e = (const BwRouteChange *)event;
            set_int(L, "zone", e->zone);
            set_int(L, "prev_zone", e->prev_zone);
            set_int(L, "season", e->season);
            set_int(L, "how", e->how);
        }
        break;
    case BW_EVENT_PLAYER_STEP:
        if (event->size >= sizeof(BwPlayerStep)) {
            const BwPlayerStep *e = (const BwPlayerStep *)event;
            set_int(L, "zone", e->zone);
            set_int(L, "x", e->x);
            set_int(L, "y", e->y);
            set_int(L, "z", e->z);
            set_int(L, "dir", e->dir);
            set_int(L, "mode", e->mode);
        }
        break;
    case BW_EVENT_TRAINER_SPOTTED:
        if (event->size >= sizeof(BwTrainerSpotted)) {
            const BwTrainerSpotted *e = (const BwTrainerSpotted *)event;
            set_int(L, "trainer_id", e->trainer_id);
            set_int(L, "partner_id", e->partner_id);
            set_int(L, "distance", e->distance);
        }
        break;
    case BW_EVENT_ENCOUNTER_TRAINER:
        if (event->size >= sizeof(BwEncounterTrainer)) {
            const BwEncounterTrainer *e = (const BwEncounterTrainer *)event;
            set_int(L, "trainer_id", e->trainer_id);
            set_int(L, "partner_id", e->partner_id);
            set_int(L, "format", e->format);
        }
        break;
    case BW_EVENT_BATTLE_START:
        if (event->size >= sizeof(BwBattleStart)) {
            const BwBattleStart *e = (const BwBattleStart *)event;
            set_bool(L, "wild", e->wild);
            set_int(L, "format", e->format);
            set_int(L, "trainer_id", e->trainer_id[0]);
            set_int(L, "partner_id", e->trainer_id[1]);
            set_int(L, "level_adjust", e->level_adjust);
        }
        break;
    case BW_EVENT_BATTLE_END:
        if (event->size >= sizeof(BwBattleEnd)) {
            const BwBattleEnd *e = (const BwBattleEnd *)event;
            set_int(L, "outcome", e->outcome);
            set_bool(L, "wild", e->wild);
            set_int(L, "trainer_id", e->trainer_id[0]);
            set_int(L, "partner_id", e->trainer_id[1]);
            set_int(L, "turns", e->turns);
        }
        break;
    case BW_EVENT_SCRIPT_DONE:
        if (event->size >= sizeof(BwScriptDone)) {
            const BwScriptDone *e = (const BwScriptDone *)event;
            set_int(L, "ticket", e->ticket);
            set_int(L, "script_id", e->script_id);
        }
        break;
    default:
        break;
    }
}

static int lua_event_handler(void *state, BwEvent *event)
{
    BwLuaMod *m = (BwLuaMod *)state;
    lua_State *L;
    int list;
    size_t i, count;
    int refused = 0;
    if (!m || !m->state || !event || event->kind >= LUA_EVENT_SLOTS)
        return BW_EVENT_CONTINUE;
    L = m->state;
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_HANDLERS_KEY);
    lua_rawgeti(L, -1, (lua_Integer)event->kind);
    if (!lua_istable(L, -1)) { lua_pop(L, 2); return BW_EVENT_CONTINUE; }
    list = lua_absindex(L, -1);
    count = lua_rawlen(L, list);
    for (i = 1; i <= count; i++) {
        lua_rawgeti(L, list, (lua_Integer)i);
        push_event(L, event);
        if (lua_call(m, L, 1, 1) == LUA_OK) {
            if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) refused = 1;
            else if (lua_isstring(L, -1) && !strcmp(lua_tostring(L, -1), "refuse")) refused = 1;
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 2);
    return refused ? BW_EVENT_REFUSE : BW_EVENT_CONTINUE;
}
static void lua_frame_run(u32 slot)
{
    BwLuaMod *m = slot < LUA_MODS_MAX ? g_lua_mods[slot] : NULL;
    if (!m || !m->state) return;
    lua_getfield(m->state, LUA_REGISTRYINDEX, LUA_FRAME_KEY);
    if (!lua_isfunction(m->state, -1)) { lua_pop(m->state, 1); return; }
    (void)lua_call(m, m->state, 0, 0);
}

int bw_mod_lua_available(void) { return 1; }
int bw_mod_lua_is_script(const char *path)
{
    const char *dot = path ? strrchr(path, '.') : NULL;
    return dot && !strcmp(dot, ".lua");
}
void *bw_mod_lua_open(const char *path, const char *root, const char *label, char *err, size_t err_size)
{
    BwLuaMod *m;
    u32 slot;
    if (!path || !bw_mod_lua_is_script(path)) {
        if (err && err_size) snprintf(err, err_size, "not a .lua script");
        return NULL;
    }
    for (slot = 0; slot < LUA_MODS_MAX && g_lua_mods[slot]; slot++) {}
    if (slot == LUA_MODS_MAX) {
        if (err && err_size) snprintf(err, err_size, "Lua runtime is full");
        return NULL;
    }
    m = (BwLuaMod *)calloc(1, sizeof(*m));
    if (!m) { if (err && err_size) snprintf(err, err_size, "out of memory"); return NULL; }
    copy_text(m->path, sizeof(m->path), path);
    copy_text(m->label, sizeof(m->label), label);
    copy_text(m->root, sizeof(m->root), path);
    {
        char *slash = strrchr(m->root, '/');
#ifdef _WIN32
        char *back = strrchr(m->root, '\\');
        if (back && (!slash || back > slash)) slash = back;
#endif
        if (slash) *slash = '\0'; else copy_text(m->root, sizeof(m->root), ".");
    }
    m->frame_slot = (int)slot;
    m->active_heap = &m->heaps[0]; m->next_heap = &m->heaps[1];
    g_lua_mods[slot] = m;
    return m;
}
int bw_mod_lua_start(void *lua, const BwModHost *host, void **state)
{
    BwLuaMod *m = (BwLuaMod *)lua;
    struct stat st;
    char err[256];
    if (!m || !host) return -1;
    m->host = host;
    if (bw_mod_savedata_namespace)
        copy_text(m->ns, sizeof(m->ns), bw_mod_savedata_namespace());
    if (setup_state(m, &m->state, m->active_heap, err, sizeof(err))) {
        lua_log(m, err); return -1;
    }
    if (!stat(m->path, &st)) { m->mtime = st.st_mtime; m->file_size = st.st_size; }
    if (state) *state = m;
    return 0;
}
void bw_mod_lua_stop(void *lua)
{
    BwLuaMod *m = (BwLuaMod *)lua;
    if (!m || !m->state) return;
    lua_getglobal(m->state, "on_stop");
    if (lua_isfunction(m->state, -1)) (void)lua_call(m, m->state, 0, 0);
    else lua_pop(m->state, 1);
}
void bw_mod_lua_close(void *lua)
{
    BwLuaMod *m = (BwLuaMod *)lua;
    u32 i;
    if (!m) return;
    for (i = 0; i < LUA_MODS_MAX; i++) if (g_lua_mods[i] == m) g_lua_mods[i] = NULL;
    if (m->state) lua_close(m->state);
    free(m);
}
void bw_mod_lua_tick_all(void)
{
    u32 i;
    for (i = 0; i < LUA_MODS_MAX; i++) {
        BwLuaMod *m = g_lua_mods[i];
        struct stat st;
        lua_State *next = NULL;
        const char *old_ns = NULL;
        char err[256];
        if (!m || !m->state || stat(m->path, &st)) continue;
        if (st.st_mtime == m->mtime && st.st_size == m->file_size) continue;
        if (st.st_mtime == m->failed_mtime && st.st_size == m->failed_size) continue;
        if (bw_mod_savedata_namespace) old_ns = bw_mod_savedata_namespace();
        if (bw_mod_savedata_set_namespace) bw_mod_savedata_set_namespace(m->ns);
        if (bw_mod_savedata_set_api && m->host) bw_mod_savedata_set_api(m->host->api);
        bw_mod_frame_set_registering_state(m);
        if (!setup_state(m, &next, m->next_heap, err, sizeof(err))) {
            lua_State *old = m->state;
            LuaHeap *old_heap = m->active_heap;
            /* A successfully initialized replacement may release old
             * presentation resources before the old VM is discarded. */
            lua_getglobal(old, "on_stop");
            if (lua_isfunction(old, -1)) (void)lua_call(m, old, 0, 0);
            else lua_pop(old, 1);
            m->state = next;
            lua_close(old);
            m->active_heap = m->next_heap; m->next_heap = old_heap;
            m->mtime = st.st_mtime; m->file_size = st.st_size;
            m->failed_mtime = 0; m->failed_size = 0;
            lua_log(m, "script hot reloaded");
        } else {
            m->failed_mtime = st.st_mtime; m->failed_size = st.st_size;
            lua_log(m, err);
        }
        bw_mod_frame_set_registering_state(NULL);
        if (bw_mod_savedata_set_namespace && old_ns)
            bw_mod_savedata_set_namespace(old_ns);
    }
}

#else
int bw_mod_lua_available(void) { return 0; }
int bw_mod_lua_is_script(const char *path)
{
    const char *dot = path ? strrchr(path, '.') : NULL;
    return dot && !strcmp(dot, ".lua");
}
void *bw_mod_lua_open(const char *path, const char *root, const char *label, char *err, size_t err_size)
{
    (void)path; (void)root; (void)label;
    if (err && err_size) snprintf(err, err_size, "this build has no Lua runtime; run python tools/fetch_lua.py and configure again");
    return NULL;
}
int bw_mod_lua_start(void *lua, const BwModHost *host, void **state)
{ (void)lua; (void)host; (void)state; return -1; }
void bw_mod_lua_stop(void *lua) { (void)lua; }
void bw_mod_lua_close(void *lua) { (void)lua; }
void bw_mod_lua_tick_all(void) {}
#endif
