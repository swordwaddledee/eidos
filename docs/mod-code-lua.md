# Lua code mods

A Lua code mod uses the existing manifest code field:

```ini
name = My Lua mod
api = 7
code = scripts/main.lua
```

Eidos identifies .lua scripts separately from .wasm modules and native libraries. The existing WebAssembly and native mod paths remain unchanged.

## Runtime and limits

The runtime is Lua 5.4.9, fetched from the official Lua archive by tools/fetch_lua.py and checked against its published SHA-256. Run the fetch script, then configure Eidos with -DEIDOS_LUA_ROOT=<cache>/lua-5.4.9. A build without the dependency remains usable but reports Lua mods as unavailable.

Each mod has its own Lua state, an 8 MiB allocator limit and a per-call instruction budget. Eidos opens base, table, string, math, UTF-8 and coroutine libraries. It does not expose io, os, debug, package, require, loadfile or dofile. Text helpers can be loaded only from the mod's own lib/ directory with eidos.include("lib/helper.lua").

## Initial Lua API

- eidos.on("npc.talk", function(event) ... end) subscribes to a game event. A callback may return true or "refuse" to refuse an event that allows refusal.
- eidos.on_frame(function() ... end) subscribes to the per-frame callback.
- eidos.message(text) and eidos.popup(title, text, icon) use the existing Eidos UI services.
- eidos.state.load(), eidos.state.store(bytes) and eidos.state.clear() access the mod's own save-scoped data. This data is stored outside the Lua heap and survives reloads.
- eidos.random([low,] high) and eidos.random_seed(seed) use the mod-scoped Eidos random service.
- eidos.avatar.spawn(sprite, x, z, direction), eidos.avatar.move(id, x, y, z, direction, mode) and eidos.avatar.remove(id) use the existing field-avatar service.
- eidos.include("lib/helper.lua") loads a text-only helper from the mod's lib/ folder.

Named event fields are currently provided for npc.talk, route.change, player.step, trainer.spotted, encounter.trainer, battle.start, battle.end and script.done. Every event table also contains name, kind and size.

## Hot reload

At the start of a game frame, Eidos checks the main Lua file's modification time and size. Changed source is loaded into a staging state. The active state is replaced only when parsing and initialization succeed; a failed edit leaves the previous state running. The mod's Eidos saved data is outside the Lua state and is therefore preserved. The watcher currently observes the main file; after changing a file in lib/, save the main Lua file too.
