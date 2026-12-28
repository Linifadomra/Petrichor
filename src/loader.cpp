/*
 * Top level Petrichor mod loading & backend deferrance.
 * Copyright (C) 2026 Linifadomra Org.
 *
 * Licensed under the MIT license.
 * See LICENSE for details.
 */

#include "internal.hpp"
#include "petrichor/backend.h"
#include "petrichor/petrichor.h"
#include "archive.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <json.hpp>
#include <mutex>
#include <string>
#include <vector>
#include "petrichor/petrichor_version.hpp"

petrichor::SemVer petrichor::g_host_version = petrichor::SemVer(0,0,0,false);

namespace {

std::vector<IBackend*> s_backends;
std::mutex s_manifests_mutex;
std::vector<PetrichorManifest> s_manifests;
static const petrichor::SemVer PETRICHOR_VERSION = petrichor::SemVer(PETRICHOR_VERSION_STRING);

void store_game_version(IPetrichorHost& host) {
    if (strcmp(host.version(), "unversioned") == 0) {
        petrichor::plog(PetrichorLogLevel::Warn, 
            "%s has no version. Automatic versioning will be unavailable. Ask project developers to fix the issue.", 
            host.project_name());
        petrichor::g_host_version = petrichor::SemVer(0, 0, 0, false);
        return;
    }

    petrichor::g_host_version = petrichor::SemVer(host.version());
    
    if (!petrichor::g_host_version.valid) petrichor::plog(PetrichorLogLevel::Warn, "%s parsed as 0.0.0. Automatic versioning will be unavailable. Ask project developers to fix the issue.", host.project_name());
}

bool isHiddenEntryName(const std::filesystem::path& path) {
    const std::string name = petrichor::plat::path_to_utf8(path.filename());
    return !name.empty() && name[0] == '.';
}

void copyJsonString(const nlohmann::json& doc, const char* key, char* out, size_t outSize) {
    if (!doc.contains(key) || !doc[key].is_string()) return;
    const auto s = doc[key].get<std::string>();
    std::strncpy(out, s.c_str(), outSize - 1);
    out[outSize - 1] = '\0';
}

bool isValidModId(const char* id) {
    if (!id || !id[0]) return false;
    for (const char* p = id; *p; ++p) {
        const unsigned char c = (unsigned char)*p;
        if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) return false;
    }
    if (id[0] == '.') return false;
    return true;
}

bool readManifest(const char* dir, PetrichorManifest& m) {
    const std::filesystem::path base = petrichor::plat::utf8_to_path(dir ? dir : "");
    std::filesystem::path path = base / "mod.json";
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        path = base / "manifest.json";
        f.open(path, std::ios::binary);
    }
    if (!f) return false;

    nlohmann::json doc;
    try {
        f >> doc;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
    if (!doc.is_object()) return false;

    m.id[0] = m.name[0] = m.type[0] = m.entry[0] = '\0';
    copyJsonString(doc, "id", m.id, sizeof(m.id));
    copyJsonString(doc, "name", m.name, sizeof(m.name));
    copyJsonString(doc, "type", m.type, sizeof(m.type));
    copyJsonString(doc, "entry", m.entry, sizeof(m.entry));
    copyJsonString(doc, "author",  m.author,  sizeof(m.author));
    copyJsonString(doc, "version", m.version, sizeof(m.version)); // Package version
    copyJsonString(doc, "hostVersion", m.hostVersion,     sizeof(m.hostVersion)); // Host project version
    copyJsonString(doc, "engineVersion", m.engineVersion,     sizeof(m.engineVersion)); // Petrichor API version
    copyJsonString(doc, "kind", m.kind, sizeof(m.kind));

    // fallback: derive from type if kind not specified
    if (!m.kind[0]) {
        const std::string_view t = m.type;
        if (t == "luau" || t == "lua" || t == "script")
            std::strncpy(m.kind, "code", sizeof(m.kind));
        else
            std::strncpy(m.kind, "asset", sizeof(m.kind));
    }
    // fallback: derive from kind if type not specified
    if (!m.type[0]) {
        const std::string_view k = m.kind;
        if (k == "code")
            std::strncpy(m.type, "luau", sizeof(m.type));
        else
            std::strncpy(m.type, "asset", sizeof(m.type));
    }

    m.desc = doc.value("desc", doc.value("description", ""));

    if (doc.contains("conflicts") && doc["conflicts"].is_array())
        for (const auto& c : doc["conflicts"])
            if (c.is_string()) m.conflicts.push_back(c.get<std::string>());    
    return m.id[0] != '\0';
}

IBackend* backendFor(const char* type) {
    for (auto* b : s_backends)
        if (b->handles(type)) return b;
    return nullptr;
}

void remove_temps(IPetrichorHost& host) {
    const char* tmpRoot = host.temp_dir();
    if (!tmpRoot || tmpRoot[0] == '\0') {
        petrichor::plog(PetrichorLogLevel::Warn, "mod", "temp_dir() returned empty, skipping cleanup");
        return;
    }

    const std::filesystem::path root = petrichor::plat::utf8_to_path(tmpRoot);
    if (!root.is_absolute()) {
        petrichor::plog(PetrichorLogLevel::Warn, "mod", "temp_dir() returned non-absolute path '%s', skipping cleanup", tmpRoot);
        return;
    }

    const std::filesystem::path petrichorTemp = root / "petrichor";
    std::error_code ec;
    std::filesystem::remove_all(petrichorTemp, ec);
    if (ec) petrichor::plog(PetrichorLogLevel::Warn, "mod", "failed to clean temp dir '%s': %s",
                            petrichor::plat::path_to_utf8(petrichorTemp).c_str(), ec.message().c_str());
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    return text;
}

std::vector<std::string> normalizeExts(const std::vector<std::string>& formats) {
    std::vector<std::string> exts;
    exts.reserve(formats.size());
    for (const auto& f : formats) {
        if (f.empty()) continue;
        std::string e = lower(f);
        if (e[0] != '.') e = "." + e;
        exts.push_back(std::move(e));
    }
    return exts;
}

bool resolveEntry(IPetrichorHost& host, const std::filesystem::directory_entry& entry,
                   const std::vector<std::string>& exts, const std::string& extsDisplay,
                   std::string& outDir, PetrichorManifest& outManifest) {
    namespace fs = std::filesystem;
    if (isHiddenEntryName(entry.path())) return false;
    std::string dir = petrichor::plat::path_to_utf8(entry.path());

    auto matchesFormat = [&exts](const std::string& extension) {
        std::string e = lower(extension);
        return std::find(exts.begin(), exts.end(), e) != exts.end();
    };

    if (!exts.empty() && matchesFormat(petrichor::plat::path_to_utf8(entry.path().extension()))) {
        const char* tmpRoot = host.temp_dir();
        if (!tmpRoot || !tmpRoot[0]) {
            petrichor::plog(PetrichorLogLevel::Error, "mod", "archive: host temp_dir() is empty, refusing to extract '%s'", dir.c_str());
            return false;
        }
        const std::filesystem::path extractRoot = petrichor::plat::utf8_to_path(tmpRoot) / "petrichor";
        std::string extractedDir = archive_extract(dir.c_str(), petrichor::plat::path_to_utf8(extractRoot).c_str());
        if (extractedDir.empty()) {
            petrichor::plog(PetrichorLogLevel::Error, "mod", "failed to extract '%s'", dir.c_str());
            return false;
        }
        dir = extractedDir;
    } else if (!entry.is_directory()) {
        petrichor::plog(PetrichorLogLevel::Warn, "mod", "unexpected file in mods folder: '%s'. file format should be one of: '%s'", dir.c_str(), extsDisplay.c_str());
        return false;
    }

    PetrichorManifest m = {};
    if (!readManifest(dir.c_str(), m)) return false;
    outDir = dir;
    outManifest = m;
    return true;
}

bool discoverEntry(IPetrichorHost& host, const std::filesystem::directory_entry& entry,
                    const std::vector<std::string>& exts, const std::string& extsDisplay,
                    PetrichorManifest& outManifest) {
    std::string dir;
    PetrichorManifest m;
    if (!resolveEntry(host, entry, exts, extsDisplay, dir, m)) return false;
    if (PETRICHOR_VERSION.valid && m.engineVersion[0]) {
        auto prVersion = petrichor::SemVer::parse(m.engineVersion);
        if (prVersion > PETRICHOR_VERSION) {
            petrichor::plog(PetrichorLogLevel::Error, "mod",
                "%s requires Petrichor %s, running %s. Skipping...",
                m.id, m.engineVersion, PETRICHOR_VERSION_STRING);
            return false;
        } else if (prVersion.major < PETRICHOR_VERSION.major) {
            int majorBehind = PETRICHOR_VERSION.major - prVersion.major;
            petrichor::plog(PetrichorLogLevel::Warn, "mod",
                "%s was built against Petrichor %s (%d major version(s) behind, running %s). May be unstable.",
                m.id, m.engineVersion, majorBehind, PETRICHOR_VERSION_STRING);
        } else if (prVersion.minor < PETRICHOR_VERSION.minor) {
            int minorBehind = PETRICHOR_VERSION.minor - prVersion.minor;
            petrichor::plog(PetrichorLogLevel::Warn, "mod",
                "%s was built against Petrichor %s (%d minor version(s) behind, running %s).",
                m.id, m.engineVersion, minorBehind, PETRICHOR_VERSION_STRING);
        }
    }

    if (petrichor::g_host_version.valid && m.hostVersion[0]) {
        auto hVersion = petrichor::SemVer::parse(m.hostVersion);
        if (hVersion > petrichor::g_host_version) {
            petrichor::plog(PetrichorLogLevel::Error, "mod",
                "%s requires %s %s, running %s. Skipping...",
                m.id, host.project_name(), m.hostVersion, host.version());
            return false;
        } else if (hVersion.major < petrichor::g_host_version.major) {
            int majorBehind = petrichor::g_host_version.major - hVersion.major;
            petrichor::plog(PetrichorLogLevel::Warn, "mod",
                "%s was built against %s %s (%d major version(s) behind, running %s). May be unstable.",
                m.id, host.project_name(), m.hostVersion, majorBehind, host.version());
        } else if (hVersion.minor < petrichor::g_host_version.minor) {
            int minorBehind = petrichor::g_host_version.minor - hVersion.minor;
            petrichor::plog(PetrichorLogLevel::Warn, "mod",
                "%s was built against %s %s (%d minor version(s) behind, running %s).",
                m.id, host.project_name(), m.hostVersion, minorBehind, host.version());
        }
    }

    IBackend* b = backendFor(m.type);
    if (!b) {
        petrichor::plog(PetrichorLogLevel::Error, "mod", "%s: no backend for type '%s'", m.id, m.type);
        return false;
    }
    if (!b->load(dir.c_str(), m)) return false;
    m.dir = dir;
    outManifest = m;
    return true;
}

void loader_run(IPetrichorHost& host, std::vector<std::string> formats) {
    for (auto* b : s_backends)
        if (!b->init(host)) petrichor::plog(PetrichorLogLevel::Error, "mod", "backend '%s' failed to init", b->name());

    const char* modsDir = host.mods_dir();
    namespace fs = std::filesystem;
    const fs::path modsPath = modsDir ? petrichor::plat::utf8_to_path(modsDir) : fs::path();
    std::error_code ec;
    if (!modsDir || !fs::exists(modsPath, ec) || !fs::is_directory(modsPath, ec)) {
        petrichor::plog(PetrichorLogLevel::Warn, "mod", "no mods directory");
        return;
    }

    remove_temps(host);

    const std::vector<std::string> exts = normalizeExts(formats);
    std::string extsDisplay;
    for (size_t i = 0; i < exts.size(); ++i) {
        if (i) extsDisplay += ", ";
        extsDisplay += exts[i];
    }

    std::vector<PetrichorManifest> loaded;
    for (const auto& entry : fs::directory_iterator(modsPath, ec)) {
        if (ec) break;
        PetrichorManifest m;
        if (discoverEntry(host, entry, exts, extsDisplay, m)) {
            loaded.push_back(std::move(m));
        }
    }
    const int count = static_cast<int>(loaded.size());
    {
        std::lock_guard<std::mutex> lock(s_manifests_mutex);
        for (auto& m : loaded) s_manifests.push_back(std::move(m));
    }
    petrichor::plog(PetrichorLogLevel::Info, "mod", "%d mod(s) loaded", count);
}

bool findManifest(const char* id, PetrichorManifest& out) {
    std::lock_guard<std::mutex> lock(s_manifests_mutex);
    for (const auto& m : s_manifests) {
        if (std::strcmp(m.id, id) == 0) {
            out = m;
            return true;
        }
    }
    return false;
}

} // namespace

void petrichor_register_backend(IBackend* b) {
    if (!b) return;
    if (std::find(s_backends.begin(), s_backends.end(), b) == s_backends.end())
        s_backends.push_back(b);
}

void petrichor_run(IPetrichorHost& host, std::vector<std::string> formats) {
    petrichor::clear_last_error();
    petrichor::g_host = &host;
    petrichor::luau_backend_register();
    store_game_version(host);
    loader_run(host,formats);
}

void petrichor_stop(IPetrichorHost& host) {
    for (auto* b : s_backends) b->shutdown();
    {
        std::lock_guard<std::mutex> lock(s_manifests_mutex);
        s_manifests.clear();
    }
    petrichor::clear_last_error();
    remove_temps(host);
    petrichor::g_host = nullptr;
}

void petrichor_tick(IPetrichorHost& host, float delta) {
    (void)host;
    for (auto* b : s_backends) b->tick(delta);
}

bool petrichor_load_mod(const char* id) {
    petrichor::clear_last_error();
    if (!id || !id[0]) {
        petrichor::set_last_error("invalid mod id");
        return false;
    }

    PetrichorManifest manifest;
    if (!findManifest(id, manifest)) {
        petrichor::set_last_error(std::string("mod '") + id + "' not found");
        petrichor::plog(PetrichorLogLevel::Error, "mod", "%s: mod not found", id);
        return false;
    }

    IBackend* b = backendFor(manifest.type);
    if (!b) {
        petrichor::set_last_error(std::string(manifest.id) + ": no backend for type '" + manifest.type + "'");
        petrichor::plog(PetrichorLogLevel::Error, "mod", "%s: no backend for type '%s'", manifest.id, manifest.type);
        return false;
    }

    if (manifest.dir.empty()) {
        petrichor::set_last_error(std::string(manifest.id) + ": mod directory is unknown");
        petrichor::plog(PetrichorLogLevel::Error, "mod", "%s: mod directory is unknown", manifest.id);
        return false;
    }

    if (!b->load(manifest.dir.c_str(), manifest)) {
        if (petrichor::last_error().empty())
            petrichor::set_last_error(std::string("failed to load mod '") + manifest.id + "'");
        return false;
    }

    return true;
}

bool petrichor_reload_mod(const char* id) {
    petrichor::clear_last_error();
    if (!id || !id[0]) {
        petrichor::set_last_error("invalid mod id");
        return false;
    }

    PetrichorManifest manifest;
    if (findManifest(id, manifest)) {
        IBackend* b = backendFor(manifest.type);
        if (!b) {
            petrichor::set_last_error(std::string(manifest.id) + ": no backend for type '" + manifest.type + "'");
            petrichor::plog(PetrichorLogLevel::Error, "mod", "%s: no backend for type '%s'", manifest.id, manifest.type);
            return false;
        }
        if (!b->reload(id)) {
            if (petrichor::last_error().empty())
                petrichor::set_last_error(std::string("failed to reload mod '") + manifest.id + "'");
            return false;
        }
        return true;
    }

    for (auto* b : s_backends) {
        if (b->reload(id)) {
            petrichor::clear_last_error();
            return true;
        }
    }
    if (petrichor::last_error().empty())
        petrichor::set_last_error(std::string("mod '") + id + "' not found");
    return false;
}

const char* petrichor_get_last_error() {
    return petrichor::last_error().c_str();
}

void petrichor_unload_mod(const char* id) {
    if (!id || !id[0]) return;
    for (auto* b : s_backends) b->unload(id);
}

std::vector<PetrichorManifest> petrichor_get_mods() {
    std::lock_guard<std::mutex> lock(s_manifests_mutex);
    return s_manifests;
}

std::vector<std::string> petrichor_poll_changes() {
    return petrichor::luau_poll_changes();
}

void petrichor_rescan_dir(IPetrichorHost& host, std::vector<std::string> formats) {
    const char* modsDir = host.mods_dir();
    namespace fs = std::filesystem;
    const fs::path modsPath = modsDir ? petrichor::plat::utf8_to_path(modsDir) : fs::path();
    std::error_code ec;
    if (!modsDir || !fs::exists(modsPath, ec) || !fs::is_directory(modsPath, ec)) {
        petrichor::plog(PetrichorLogLevel::Warn, "mod", "no mods directory");
        return;
    }

    const std::vector<std::string> exts = normalizeExts(formats);
    std::string extsDisplay;
    for (size_t i = 0; i < exts.size(); ++i) {
        if (i) extsDisplay += ", ";
        extsDisplay += exts[i];
    }

    std::vector<PetrichorManifest> snapshot;
    {
        std::lock_guard<std::mutex> lock(s_manifests_mutex);
        snapshot = s_manifests;
    }

    std::vector<std::string> presentIds;
    std::vector<std::filesystem::directory_entry> newEntries;
    for (const auto& entry : fs::directory_iterator(modsPath, ec)) {
        if (ec) break;
        std::string dir;
        PetrichorManifest m;
        if (!resolveEntry(host, entry, exts, extsDisplay, dir, m)) continue;
        presentIds.push_back(m.id);
        bool alreadyKnown = std::any_of(snapshot.begin(), snapshot.end(),
            [&](const PetrichorManifest& existing) { return std::strcmp(existing.id, m.id) == 0; });
        if (!alreadyKnown) newEntries.push_back(entry);
    }

    int removed = 0;
    std::vector<PetrichorManifest> next;
    next.reserve(snapshot.size());
    for (const auto& old : snapshot) {
        bool stillPresent = std::any_of(presentIds.begin(), presentIds.end(),
            [&](const std::string& id) { return id == old.id; });
        if (stillPresent) {
            next.push_back(old);
        } else {
            for (auto* b : s_backends) b->unload(old.id);
            petrichor::plog(PetrichorLogLevel::Info, "mod", "%s removed from disk, unloaded", old.id);
            removed++;
        }
    }

    int added = 0;
    for (const auto& entry : newEntries) {
        PetrichorManifest m;
        if (discoverEntry(host, entry, exts, extsDisplay, m)) {
            next.push_back(m);
            added++;
        }
    }

    {
        std::lock_guard<std::mutex> lock(s_manifests_mutex);
        s_manifests = std::move(next);
    }
    if (removed || added)
        petrichor::plog(PetrichorLogLevel::Info, "mod", "rescan: %d added, %d removed", added, removed);
}
