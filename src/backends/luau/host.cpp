/*
 * Luau host central wiring.
 * Copyright (C) 2026 Linifadomra Org.
 *
 * Licensed under the MIT license.
 * See LICENSE for details.
 */

#include "internal.hpp"
#include "petrichor/luau.h"
#include "petrichor/petrichor.h"

#include "prelude_standard_inc.h"
#include "prelude_petrichor_mod_inc.h"
#include "prelude_math_inc.h"
#include "prelude_timer_inc.h"
#include "prelude_json_inc.h"
#include "prelude_random_inc.h"
#include "prelude_hash_inc.h"
#include "prelude_bits_inc.h"
#include "prelude_events_inc.h"
#include "prelude_async_inc.h"

#include "backends/luau/bindings/async.hpp"
#include "backends/luau/bindings/net.hpp"
#include "backends/luau/bindings/storage.hpp"

#include <map>
#include <filesystem>
#include <lua.h>
#include <lualib.h>
#include <luacode.h>

#include <sol/sol.hpp>

#include <cstring>
#include <cstdio>
#include <cstdint>
#include <new>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <vector>

static const struct { const char* name; const unsigned char* src; unsigned int len; } s_prelude_libs[] = {
    { "Petrichor.Standard", standard_luau,      standard_luau_len      },
    { "Petrichor.Math",     math_luau,          math_luau_len          },
    { "Petrichor.Json",     json_luau,          json_luau_len          },
    { "Petrichor.Random",   random_luau,        random_luau_len        },
    { "Petrichor.Hash",     hash_luau,          hash_luau_len          },
    { "Petrichor.Bits",     bits_luau,          bits_luau_len          },
    { "Petrichor.Mod",      petrichor_mod_luau, petrichor_mod_luau_len },
    { "Petrichor.Events",   events_luau,        events_luau_len        },
    { nullptr, nullptr, 0 }
};

namespace {

IPetrichorHost* s_host = nullptr;
lua_State*      s_L    = nullptr;

struct LuauModInstance {
    std::string id;
    int         ref;
    int         thread_ref;
    lua_State*  thread = nullptr;
    std::string dir;
    std::string entry;
    std::string type;
    std::string store_root;
    bool        dirty;
    std::filesystem::file_time_type last_modified;
};

static std::vector<LuauModInstance> s_mods;

using ModuleFactory = int(*)(lua_State*);
std::unordered_map<std::string, ModuleFactory> s_module_registry;

constexpr std::align_val_t kLuauAlignment{16};

static void* allocateAligned(void*, void* block, size_t oldSize, size_t newSize) {
    void* resized = nullptr;
    if (newSize != 0) {
        resized = ::operator new(newSize, kLuauAlignment, std::nothrow);
        if (!resized) return nullptr;
    }
    if (block) {
        if (resized) std::memcpy(resized, block, std::min(oldSize, newSize));
        ::operator delete(block, kLuauAlignment);
    }
    return resized;
}

static int l_load(lua_State* L) {
    size_t srcLen = 0;
    const char* src = luaL_checklstring(L, 1, &srcLen);
    const char* chunkname = lua_isstring(L, 2) ? lua_tostring(L, 2) : "=(load)";

    size_t bcSize = 0;
    char* bytecode = luau_compile(src, srcLen, nullptr, &bcSize);

    int rc = luau_load(L, chunkname, bytecode, bcSize, 0);
    free(bytecode);

    if (rc != LUA_OK) {
        lua_pushnil(L);
        lua_insert(L, -2);
        return 2;
    }

    if (lua_istable(L, 3)) {
        lua_pushvalue(L, 3);
        if (!lua_setfenv(L, -2)) {
            lua_pop(L, 1);
        }
    }

    return 1;
}

static int l_msgh(lua_State* L) {
    lua_getglobal(L, "debug");
    lua_getfield(L, -1, "traceback");
    lua_remove(L, -2);
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 2);
    if (lua_pcall(L, 2, 1, 0) == LUA_OK) return 1;
    lua_pop(L, 1);
    return 1;
}

static int push_msgh(lua_State* L) {
    lua_pushcfunction(L, l_msgh, "msgh");
    return lua_gettop(L);
}

template<typename Fn>
static bool luau_protected(const char* ctx, Fn&& fn) {
    try {
        fn();
        return true;
    } catch (const std::exception& e) {
        petrichor::plog(PetrichorLogLevel::Error, "luau", "exception in %s: %s", ctx, e.what());
    } catch (...) {
        petrichor::plog(PetrichorLogLevel::Error, "luau", "unknown exception in %s", ctx);
    }
    return false;
}

thread_local std::string s_active_mod_id;
thread_local std::string s_active_mod_dir;

struct ModContextGuard {
    ModContextGuard(const char* dir, const char* id) {
        m_old_id = s_active_mod_id;
        m_old_dir = s_active_mod_dir;
        s_active_mod_id = id ? id : "";
        s_active_mod_dir = dir ? dir : "";
        s_host->mod_ctx_enter(dir, id);
    }
    ~ModContextGuard() {
        s_active_mod_id = m_old_id;
        s_active_mod_dir = m_old_dir;
        s_host->mod_ctx_exit();
    }
private:
    std::string m_old_id;
    std::string m_old_dir;
};

static void call_mod_method(lua_State* L, sol::table& instance, const char* method,
                            const char* dir, const char* id) {
    ModContextGuard ctx(dir, id);
    sol::protected_function fn = instance[method];
    if (!fn.valid()) return;
    auto result = fn(instance);
    if (!result.valid()) {
        sol::error err = result;
        petrichor::plog(PetrichorLogLevel::Error, "luau", "%s() error: %s", method, err.what());
    }
}

} // namespace

int l_require_log(lua_State* L) {
    sol::state_view lua(L);
    sol::table t = lua.create_table();
    t.set_function("info",  [](std::string tag, std::string msg) { petrichor::plog(PetrichorLogLevel::Info,  tag.c_str(), "%s", msg.c_str()); });
    t.set_function("warn",  [](std::string tag, std::string msg) { petrichor::plog(PetrichorLogLevel::Warn,  tag.c_str(), "%s", msg.c_str()); });
    t.set_function("err",   [](std::string tag, std::string msg) { petrichor::plog(PetrichorLogLevel::Error, tag.c_str(), "%s", msg.c_str()); });
    t.set_function("debug", [](std::string tag, std::string msg) { petrichor::plog(PetrichorLogLevel::Debug, tag.c_str(), "%s", msg.c_str()); });
    sol::stack::push(L, t);
    return 1;
}

/* ASYNC */

int l_async_defer(lua_State* L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    petrichor::async::schedule_step(L, lua_ref(L, 1));
    return 0;
}

int l_async_timer(lua_State* L) {
    float secs = (float)luaL_checknumber(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    petrichor::async::schedule_timer(L, secs, lua_ref(L, 2));
    return 0;
}

int l_require_petrichor_async(lua_State* L) {
    int msgh = push_msgh(L);

    lua_newtable(L);
    auto set = [&](const char* k, lua_CFunction f) {
        lua_pushcfunction(L, f, k); lua_setfield(L, -2, k);
    };
    set("defer", l_async_defer);
    set("timer", l_async_timer);

    size_t bc = 0;
    char* bytecode = luau_compile((const char*)async_luau, async_luau_len, nullptr, &bc);
    int rc = luau_load(L, "Petrichor.Task", bytecode, bc, 0);
    free(bytecode);
    if (rc != LUA_OK) luaL_error(L, "Petrichor.Task: %s", lua_tostring(L, -1));

    lua_insert(L, -2);

    if (lua_pcall(L, 1, 1, msgh) != LUA_OK)
        luaL_error(L, "Petrichor.Task: %s", lua_tostring(L, -1));

    lua_remove(L, msgh);
    return 1;
}

static int l_require_lua_chunk(lua_State* L, const char* name, const unsigned char* src, unsigned int len) {
    if (!petrichor::luau_load_module(L, name, src, len))
        luaL_error(L, "%s: failed to load", name);
    return 1;
}

int l_require_timer(lua_State* L) { return l_require_lua_chunk(L, "Petrichor.Timer", timer_luau, timer_luau_len); }

static void run_prelude(lua_State* L, const char* name, const unsigned char* src, unsigned int len) {
    lua_getfield(L, LUA_REGISTRYINDEX, "_petrichor_modcache");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, "_petrichor_modcache");
    }
    int cache_idx = lua_gettop(L);
    if (!petrichor::luau_load_module(L, name, src, len)) {
        lua_pop(L, 1);
        return;
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, cache_idx, name);
    lua_pop(L, 2);
}

std::vector<std::string> s_mod_dirs;
std::map<std::string, std::string> s_file_module_dirs;

int l_require(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);

    int msgh = push_msgh(L);

    lua_getglobal(L, "_petrichor_modcache_local");
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, name);
        if (!lua_isnil(L, -1)) {
            lua_remove(L, -2);
            lua_remove(L, msgh);
            return 1;
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    if (!s_active_mod_id.empty()) {
        for (const auto& mod : s_mods) {
            if (mod.id == s_active_mod_id) {
                if (mod.thread) {
                    lua_getglobal(mod.thread, "_petrichor_modcache_local");
                    if (lua_istable(mod.thread, -1)) {
                        lua_getfield(mod.thread, -1, name);
                        if (!lua_isnil(mod.thread, -1)) {
                            lua_xmove(mod.thread, L, 1);
                            lua_pop(mod.thread, 1);
                            lua_remove(L, msgh);
                            return 1;
                        }
                        lua_pop(mod.thread, 1);
                    }
                    lua_pop(mod.thread, 1);
                }
                break;
            }
        }
    }

    lua_getfield(L, LUA_REGISTRYINDEX, "_petrichor_modcache");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, "_petrichor_modcache");
    }
    int cache_idx = lua_gettop(L);

    lua_getfield(L, -1, name);
    if (!lua_isnil(L, -1)) {
        lua_remove(L, msgh);
        return 1;
    }
    lua_pop(L, 1);

    for (auto* e = s_prelude_libs; e->name; e++) {
        if (strcmp(name, e->name) == 0) {
            size_t bc = 0;
            char* bytecode = luau_compile((const char*)e->src, e->len, nullptr, &bc);
            int rc = luau_load(L, e->name, bytecode, bc, 0);
            free(bytecode);
            if (rc != LUA_OK) luaL_error(L, "prelude compile '%s': %s", name, lua_tostring(L, -1));
            if (lua_pcall(L, 0, 1, msgh) != LUA_OK) luaL_error(L, "prelude load '%s': %s", name, lua_tostring(L, -1));
            lua_pushvalue(L, -1);
            lua_setfield(L, cache_idx, name);
            lua_remove(L, msgh);
            return 1;
        }
    }

    auto it = s_module_registry.find(name);
    if (it != s_module_registry.end()) {
        it->second(L);
    } else {
        std::string rel;
        for (const char* p = name; *p; p++) rel += (*p == '.') ? '/' : *p;
        rel += ".luau";

        FILE* f = nullptr;
        for (const auto& dir : s_mod_dirs) {
            std::string path = dir + "/" + rel;
            f = fopen(path.c_str(), "rb");
            if (f) {
                s_file_module_dirs[name] = dir;
                break;
            }
        }
        if (!f) luaL_error(L, "module '%s' not found", name);

        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        if (sz < 0) { fclose(f); luaL_error(L, "module '%s': cannot read", name); }
        std::string src((size_t)sz, '\0');
        src.resize(fread(&src[0], 1, (size_t)sz, f));
        fclose(f);

        size_t bcSize = 0;
        char* bc = luau_compile(src.c_str(), src.size(), nullptr, &bcSize);
        int rc = luau_load(L, name, bc, bcSize, 0);
        free(bc);
        if (rc != LUA_OK) luaL_error(L, "compile '%s': %s", name, lua_tostring(L, -1));
        if (lua_pcall(L, 0, 1, msgh) != LUA_OK) luaL_error(L, "load '%s': %s", name, lua_tostring(L, -1));
    }

    lua_pushvalue(L, -1);
    lua_setfield(L, cache_idx, name);
    lua_remove(L, msgh);
    return 1;
}

namespace petrichor {

lua_State* lua_state() { return s_L; }

void luau_register_module(const char* name, ModuleFactory factory) {
    if (name && factory) s_module_registry[name] = factory;
}

bool luau_load_module(lua_State* L, const char* name, const unsigned char* src, unsigned int len) {
    size_t bc = 0;
    char* bytecode = luau_compile((const char*)src, len, nullptr, &bc);
    int rc = luau_load(L, name, bytecode, bc, 0);
    free(bytecode);
    if (rc != LUA_OK) {
        plog(PetrichorLogLevel::Error, "luau", "compile error in '%s': %s", name, lua_tostring(L, -1));
        lua_pop(L, 1);
        return false;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        plog(PetrichorLogLevel::Error, "luau", "load error in '%s': %s", name, lua_tostring(L, -1));
        lua_pop(L, 1);
        return false;
    }
    return true;
}

bool luau_boot(IPetrichorHost& host) {
    s_host = &host;

    s_L = lua_newstate(allocateAligned, nullptr);
    if (!s_L) return false;

    luaL_openlibs(s_L);

    lua_pushcfunction(s_L, l_load, "load");
    lua_setglobal(s_L, "load");

    lua_pushcfunction(s_L, l_require, "require");
    lua_setglobal(s_L, "require");

    s_module_registry["Petrichor.Log"]   = l_require_log;
    s_module_registry["Petrichor.Task"]  = l_require_petrichor_async;
    s_module_registry["Petrichor.Timer"] = l_require_timer;
    petrichor::net::boot();

    for (auto* e = s_prelude_libs; e->name; e++)
        run_prelude(s_L, e->name, e->src, e->len);

    luaL_sandbox(s_L); // Freezes standard libs to block monkey-patching
    
    plog(PetrichorLogLevel::Info, "luau", "Luau host started");
    return true;
}

bool luau_loadMod(const char* dir, const PetrichorManifest& m, const char* store_root) {
    if (!s_L) return false;

    if (!store_root || store_root[0] == '\0') {
        plog(PetrichorLogLevel::Error, "luau", "overriden 'store_dir()' in IPetrichorHost inherited class not found; refusing to load...", m.id);
        return false;
    }

    const char* id    = m.id;
    const char* type  = m.type;
    const char* entry = m.entry[0] ? m.entry : "main.luau";

    const int base = lua_gettop(s_L);

    lua_State* modL = lua_newthread(s_L);
    const int thread_ref = lua_ref(s_L, -1);
    lua_pop(s_L, 1);
    luaL_sandboxthread(modL);

    bool known = false;
    for (const auto& d : s_mod_dirs)
        if (d == dir) { known = true; break; }
    if (!known) s_mod_dirs.emplace_back(dir);

    const std::string entryFile = std::string(dir) + "/" + entry;
    FILE* f = fopen(entryFile.c_str(), "rb");
    if (!f) {
        if (m.type[0] == '\0' || strcmp(m.type, "asset") == 0 || strcmp(m.kind, "asset") == 0) {
            plog(PetrichorLogLevel::Info, "mod", "loaded asset mod: %s", id);
            lua_unref(s_L, thread_ref);
            lua_settop(s_L, base);
            return true;
        }
        plog(PetrichorLogLevel::Error, "luau", "entry not found: %s", entryFile.c_str());
        lua_unref(s_L, thread_ref);
        lua_settop(s_L, base);
        return false;
    }


    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        plog(PetrichorLogLevel::Error, "luau", "cannot read %s", entryFile.c_str());
        lua_unref(s_L, thread_ref);
        lua_settop(s_L, base);
        return false;
    }
    std::string src(static_cast<size_t>(sz), '\0');
    src.resize(fread(&src[0], 1, static_cast<size_t>(sz), f));
    fclose(f);

    ModContextGuard modCtx(dir, id);

    {
        lua_getglobal(modL, "_petrichor_modcache_local");
        if (!lua_istable(modL, -1)) {
            lua_pop(modL, 1);
            lua_newtable(modL);
        }
        petrichor::storage::require_module(modL, id, dir, store_root);
        lua_setfield(modL, -2, "Petrichor.Storage");

        petrichor::net::require_module(modL, id);
        lua_setfield(modL, -2, "Petrichor.Net");

        lua_setglobal(modL, "_petrichor_modcache_local");
    }

    int msgh = push_msgh(modL);

    size_t bytecodeSize = 0;
    char* bytecode = luau_compile(src.c_str(), src.size(), nullptr, &bytecodeSize);
    const int rc = luau_load(modL, id, bytecode, bytecodeSize, 0);
    free(bytecode);

    if (rc != LUA_OK) {
        plog(PetrichorLogLevel::Error, "luau", "compile error in %s: %s", id, lua_tostring(modL, -1));
        lua_unref(s_L, thread_ref);
        lua_settop(s_L, base);
        return false;
    }
    if (lua_pcall(modL, 0, 1, msgh) != LUA_OK) {
        plog(PetrichorLogLevel::Error, "luau", "runtime error in %s: %s", id, lua_tostring(modL, -1));
        lua_unref(s_L, thread_ref);
        lua_settop(s_L, base);
        return false;
    }
    lua_remove(modL, msgh);

    if (!lua_istable(modL, -1)) {
        plog(PetrichorLogLevel::Error, "luau", "mod '%s' did not return a class table; skipping. Did you forget to return your class table?", id);
        lua_unref(s_L, thread_ref);
        lua_settop(s_L, base);
        return false;
    }

    sol::state_view lua(modL);
    sol::table mod_table = sol::stack::get<sol::table>(modL, -1);

    static const char* const required[] = { "tick", "shutdown", nullptr };
    for (const char* const* method = required; *method; ++method) {
        if (!mod_table[*method].is<sol::function>()) {
            plog(PetrichorLogLevel::Error, "luau", "mod '%s' missing required method '%s'; skipping. Please prefer mod(\"Name\") to raw metatables.", id, *method);
            lua_unref(s_L, thread_ref);
            lua_settop(s_L, base);
            return false;
        }
    }

    sol::protected_function new_fn = mod_table["new"];
    if (!new_fn.valid()) {
        plog(PetrichorLogLevel::Error, "luau", "mod '%s' class has no .new(); skipping.", id);
        lua_unref(s_L, thread_ref);
        lua_settop(s_L, base);
        return false;
    }
    auto result = new_fn();
    if (!result.valid()) {
        sol::error err = result;
        plog(PetrichorLogLevel::Error, "luau", "mod '%s' new() failed: %s", id, err.what());
        lua_unref(s_L, thread_ref);
        lua_settop(s_L, base);
        return false;
    }

    sol::object instance = result;
    instance.push();
    const int ref = lua_ref(modL, -1);
    lua_pop(modL, 1);

    std::error_code ec;
    s_mods.push_back({
        std::string(id),
        ref,
        thread_ref,
        modL,
        std::string(dir),
        std::string(entry),
        std::string(type),
        std::string(store_root),
        false,
        std::filesystem::last_write_time(entryFile, ec)
    });

    lua_settop(s_L, base);
    plog(PetrichorLogLevel::Info, "luau", "loaded mod: %s", id);
    return true;
}

static void forgetFileModules(const std::string& dir) {
    lua_getfield(s_L, LUA_REGISTRYINDEX, "_petrichor_modcache");
    const bool hasCache = lua_istable(s_L, -1);
    for (auto entry = s_file_module_dirs.begin(); entry != s_file_module_dirs.end();) {
        if (entry->second != dir) {
            ++entry;
            continue;
        }
        if (hasCache) {
            lua_pushnil(s_L);
            lua_setfield(s_L, -2, entry->first.c_str());
        }
        entry = s_file_module_dirs.erase(entry);
    }
    lua_pop(s_L, 1);
}

bool luau_unloadMod(const char* id) {
    if (!s_L) return false;
    auto it = std::find_if(s_mods.begin(), s_mods.end(),
        [id](const LuauModInstance& m) { return m.id == id; });
    if (it == s_mods.end()) return false;

    petrichor::net::cancel_inflight_for_mod(id);
    petrichor::async::cancel_pending_for_thread(it->thread);

    lua_State* L = it->thread;
    luau_protected(it->id.c_str(), [&] {
        lua_rawgeti(L, LUA_REGISTRYINDEX, it->ref);
        sol::state_view lua(L);
        sol::table instance = sol::stack::get<sol::table>(L, -1);
        lua_pop(L, 1);
        call_mod_method(L, instance, "save", it->dir.c_str(), it->id.c_str());
        call_mod_method(L, instance, "shutdown", it->dir.c_str(), it->id.c_str());
    });

    forgetFileModules(it->dir);
    lua_unref(s_L, it->ref);
    lua_unref(s_L, it->thread_ref);
    s_mods.erase(it);
    plog(PetrichorLogLevel::Info, id, "mod unloaded.");
    return true;
}

bool luau_reloadMod(const char* id) {
    const auto it = std::find_if(s_mods.begin(), s_mods.end(),
        [id](const LuauModInstance& m) { return m.id == id; });
    if (it == s_mods.end()) return false;

    const std::string dir        = it->dir;
    const std::string store_root = it->store_root;

    if (!luau_unloadMod(id)) return false;

    for (const auto& m : petrichor_get_mods())
        if (std::strcmp(m.id, id) == 0)
            return luau_loadMod(dir.c_str(), m, store_root.c_str());

    return false;
}

void luau_tick(float delta) {
    if (!s_L) return;
    petrichor::async::tick(s_L, delta);
    for (auto& mod : s_mods) {
        lua_State* L = mod.thread;
        ModContextGuard modCtx(mod.dir.c_str(), mod.id.c_str());
        luau_protected(mod.id.c_str(), [&] {
            lua_rawgeti(L, LUA_REGISTRYINDEX, mod.ref);
            sol::state_view lua(L);
            sol::table instance = sol::stack::get<sol::table>(L, -1);
            lua_pop(L, 1);
            sol::protected_function tick_fn = instance["tick"];
            auto result = tick_fn(instance, delta);
            if (!result.valid()) {
                sol::error err = result;
                plog(PetrichorLogLevel::Error, "luau", "tick error in %s: %s", mod.id.c_str(), err.what());
            }
        });
    }
}

void luau_fire_event(const char* event, const char* json_payload) {
    if (!s_L || !event || !event[0]) return;

    luau_protected("fire_event", [&] {
        sol::state_view lua(s_L);

        sol::protected_function require_fn = lua["require"];

        auto events_result = require_fn("Petrichor.Events");
        if (!events_result.valid()) {
            sol::error err = events_result;
            plog(PetrichorLogLevel::Error, "luau", "fire_event: require Events failed: %s. Please inform Petrichor developers.", err.what());
            return;
        }
        sol::table events = events_result;
        sol::protected_function fire_fn = events["fire"];

        sol::object payload(s_L, sol::lua_nil);
        if (json_payload && json_payload[0]) {
            auto json_result = require_fn("Petrichor.Json");
            if (!json_result.valid()) {
                sol::error err = json_result;
                plog(PetrichorLogLevel::Error, "luau", "fire_event: require Json failed: %s. Please inform Petrichor developers.", err.what());
                return;
            }
            sol::table json = json_result;
            sol::protected_function decode_fn = json["decode"];
            auto decoded = decode_fn(json_payload);
            if (!decoded.valid()) {
                sol::error err = decoded;
                plog(PetrichorLogLevel::Error, "luau", "fire_event: json decode failed: %s", err.what());
                return;
            }
            payload = decoded;
        }

        std::string mod_id;
        if (const char* colon = strchr(event, ':')) {
            mod_id.assign(event, colon - event);
        }

        const LuauModInstance* target_mod = nullptr;
        if (!mod_id.empty()) {
            for (const auto& mod : s_mods) {
                if (mod.id == mod_id) {
                    target_mod = &mod;
                    break;
                }
            }
        }

        auto invoke_fire = [&]() {
            auto result = fire_fn(event, payload);
            if (!result.valid()) {
                sol::error err = result;
                plog(PetrichorLogLevel::Error, "luau", "fire_event '%s' failed: %s", event, err.what());
            }
        };

        if (target_mod) {
            ModContextGuard modCtx(target_mod->dir.c_str(), target_mod->id.c_str());
            invoke_fire();
        } else {
            invoke_fire();
        }
    });
}

void luau_stop() {
    if (!s_L) return;
    for (auto& mod : s_mods) {
        lua_State* L = mod.thread;
        ModContextGuard modCtx(mod.dir.c_str(), mod.id.c_str());
        luau_protected(mod.id.c_str(), [&] {
            lua_rawgeti(L, LUA_REGISTRYINDEX, mod.ref);
            sol::state_view lua(L);
            sol::table instance = sol::stack::get<sol::table>(L, -1);
            lua_pop(L, 1);
            call_mod_method(L, instance, "save", mod.dir.c_str(), mod.id.c_str());
            call_mod_method(L, instance, "shutdown", mod.dir.c_str(), mod.id.c_str());
        });
        lua_unref(s_L, mod.ref);
        lua_unref(s_L, mod.thread_ref);
    }
    s_mods.clear();
    petrichor::async::stop(s_L);
    petrichor::net::stop();
    lua_close(s_L);
    s_L     = nullptr;
    s_host  = nullptr;
    s_mod_dirs.clear();
    s_file_module_dirs.clear();
}

std::vector<std::string> luau_poll_changes() {
    std::vector<std::string> changed;
    for (auto& mod : s_mods) {
        const std::string entryFile = mod.dir + "/" + mod.entry;
        std::error_code ec;
        auto mtime = std::filesystem::last_write_time(entryFile, ec);
        if (ec) continue;

        if (mod.dirty) {
            mod.dirty = false;
            changed.push_back(mod.id);
            continue;
        }

        if (mtime != mod.last_modified) {
            mod.last_modified = mtime;
            mod.dirty = true;
        }
    }
    return changed;
}

} // namespace petrichor
