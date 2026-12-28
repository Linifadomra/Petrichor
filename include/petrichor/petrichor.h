/*
 * Petrichor public API
 * Copyright (C) 2026 Linifadomra Org.
 *
 * This file is part of Petrichor.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once
#include <stdint.h>
#include <string>
#include <vector>

/**
 * @brief Manifest describing a Petrichor package.
 *
 * Stores metadata loaded from a package manifest, including its identity,
 * version, entry point, author information, compatibility requirements,
 * filesystem location, and dependency conflict list.
 */
struct PetrichorManifest {
    /** Unique package identifier. */
    char id[64];

    /** Human-readable package name. */
    char name[128];

    /** Package kind: "code", "asset", or "mixed". */
    char kind[16];

    /** Package type or category. */
    char type[32];

    /** Relative path to the package entry point. */
    char entry[128];

    /** Package author. */
    char author[128];

    /** Package version string. */
    char version[32];

    /** Host-project version string. */
    char hostVersion[32];

    /** Petrichor engine version string. */
    char engineVersion[32];

    /** Package description. */
    std::string desc;

    /** List of incompatible package IDs. */
    std::vector<std::string> conflicts;

    /** Absolute path to the package's root directory. */
    std::string dir;
};

/**
 * @brief Petrichor logging verbosity level
 */
enum class PetrichorLogLevel : uint8_t { Info = 0, Warn, Error, Debug };

/**
 * @brief Petrichor consumer-level interface.
 *
 * Implemented by the host application and passed to Augment during
 * initialization. Provides logging, memory allocation, symbol
 * resolution, event registration, and access to host-specific
 * services required by modules.
 */
struct IPetrichorHost {
    /**
     * @brief Writes a log message through the host.
     * @param level Log severity.
     * @param tag Source or subsystem name.
     * @param msg Null-terminated message.
     */
    virtual void log(PetrichorLogLevel level, const char* tag, const char* msg) const = 0;

    /** @brief Returns the root directory containing installed packages. */
    virtual const char* mods_dir() const = 0;

    /** @brief Returns the host's temporary working directory. */
    virtual const char* temp_dir() const = 0;

    /**
     * @brief Returns the directory used for persistent package storage.
     *
     * Hosts that do not provide persistent storage should return nullptr.
     */
    virtual const char* store_dir() const { return nullptr; }

    /**
     * @brief Returns the current project version.
     * @return Client version or "unversioned"
     *
     * Hosts should ALWAYS include a version. It is
     * recommended to generate it from your CMake once and
     * use it all over. Used for automatic version checking
     */
    virtual const char* version() const { return "unversioned"; }

    /**
     * @brief Notifies the host that a mod's context is becoming active.
     *
     * Called before invoking into a mod's Luau code (e.g. lifecycle
     * callbacks like tick/save/shutdown), so the host can attribute
     * subsequent behavior (logging, crash reports, stack traces) to the
     * correct mod. Paired with a matching mod_ctx_exit() call once
     * the mod invocation completes.
     *
     * @param dir Filesystem directory of the mod entering context.
     * @param id Unique identifier of the mod entering context.
     */
    virtual void mod_ctx_enter(const char* dir, const char* id) {}

    /**
     * @brief Notifies the host that the current mod context is ending.
     *
     * Called after a mod invocation started by mod_ctx_enter()
     * completes, so the host can clear any active-mod attribution state.
     */
    virtual void mod_ctx_exit() {}

    /**
     * @brief Returns the current project name.
     * @return Project name or "unnamed"
     *
     * Hosts should ALWAYS include a project name. It is
     * used for error outputs. 
     */
    virtual const char* project_name() const { return "unnamed"; }


    /** @brief Virtual destructor. */
    virtual ~IPetrichorHost() = default;
};

/**
 * @brief Starts the Petrichor runtime.
 *
 * Discovers, loads, and initializes packages using the supplied host
 * interface.
 *
 * @param host Host implementation providing runtime services.
 * @param formats Package manifest format identifiers. Defaults to {"prm","zip"}.
 */
void petrichor_run(IPetrichorHost& host, std::vector<std::string> formats = {"prm","zip"});

/**
 * @brief Advances the Petrichor runtime by one frame.
 *
 * Invokes per-frame callbacks for loaded packages.
 *
 * @param host Host implementation.
 * @param delta Elapsed time since the previous tick, in seconds.
 */
void petrichor_tick(IPetrichorHost& host, float delta);

/**
 * @brief Stops the Petrichor runtime.
 *
 * Shuts down loaded packages and releases runtime resources.
 *
 * @param host Host implementation.
 */
void petrichor_stop(IPetrichorHost& host);

/**
 * @brief Loads a discovered package by its identifier.
 *
 * @param id Unique package identifier.
 * @return true if the package was loaded (or is already loaded), false on error.
 */
bool petrichor_load_mod(const char* id);

/**
 * @brief Unloads a package by its identifier.
 *
 * @param id Unique package identifier.
 */
void petrichor_unload_mod(const char* id);

/**
 * @brief Reloads a package by its identifier.
 *
 * Unloads the package if necessary and loads the latest version from disk.
 *
 * @param id Unique package identifier.
 * @return true if the package reloaded cleanly, false on error.
 */
bool petrichor_reload_mod(const char* id);

/**
 * @brief Returns the last error recorded on the calling thread.
 *
 * The returned pointer remains valid until the next Petrichor API call on the
 * calling thread.
 *
 * @return Null-terminated error string, or an empty string if the last operation succeeded.
 */
const char* petrichor_get_last_error();

/**
 * @brief Retrieves packages that have changed on disk.
 *
 * Intended for hot-reload workflows.
 *
 * @return List of changed package identifiers.
 */
std::vector<std::string> petrichor_poll_changes();

/**
 * @brief Re-scans the mods directory for added or removed packages.
 *
 * @param host Host implementation.
 * @param formats Package manifest format identifiers, same as petrichor_run().
 */
void petrichor_rescan_dir(IPetrichorHost& host, std::vector<std::string> formats = {"prm","zip"});

/**
 * @brief Returns metadata for all discovered packages.
 *
 * @return Collection of package manifests.
 */
std::vector<PetrichorManifest> petrichor_get_mods();

#ifdef __cplusplus
struct lua_State;
namespace petrichor {

    /**
     * @brief Factory function used to register a Luau module.
     *
     * The function is expected to push the module value onto the Lua stack
     * and return the number of values pushed.
     */
    using ModuleFactory = int(*)(lua_State*);

    /**
     * @brief Registers a native Luau module.
     *
     * Registered modules become available to scripts through the runtime's
     * module loader.
     *
     * @param name Module name exposed to Luau.
     * @param factory Module factory callback.
     */
    void luau_register_module(const char* name, ModuleFactory factory);

    /**
     * @brief Returns the active Luau state.
     *
     * @return Pointer to the runtime's Lua state, or nullptr if the runtime
     *         is not initialized.
     */
    lua_State* lua_state();

}
#endif
