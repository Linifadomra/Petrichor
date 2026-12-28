/*
 * Per-platform macros & logger implementation
 * Copyright (C) 2026 Linifadomra Org.
 *
 * Licensed under the MIT license.
 * See LICENSE for details.
 */

#include "internal.hpp"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace petrichor {

IPetrichorHost* g_host = nullptr;

namespace {
thread_local std::string s_last_error;
}

void set_last_error(std::string_view msg) {
    s_last_error.assign(msg);
}

void clear_last_error() {
    s_last_error.clear();
}

const std::string& last_error() {
    return s_last_error;
}

void plog(PetrichorLogLevel level, const char* tag, const char* fmt, ...) {
    if (!g_host) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_host->log(level, tag, buf);
}

namespace plat {

#if defined(_WIN32)
void* dynOpen(const char* path) { 
    int len = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    std::wstring wpath(len, 0);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath.data(), len);
    return (void*)LoadLibraryW(wpath.c_str());
}
void* dynSym(void* h, const char* name) { return (void*)GetProcAddress((HMODULE)h, name); }
void  dynClose(void* h) { FreeLibrary((HMODULE)h); }
const char* dynError() { return ""; }
#else
void* dynOpen(const char* path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
void* dynSym(void* h, const char* name) { return dlsym(h, name); }
void  dynClose(void* h) { dlclose(h); }
const char* dynError() { const char* e = dlerror(); return e ? e : ""; }
#endif

std::string wide_to_utf8(const std::wstring& w) {
#if defined(_WIN32)
    if (w.empty()) return {};

    int size = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string out(static_cast<size_t>(size), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), out.data(), size, nullptr, nullptr);
    return out;
#else
    return std::string(w.begin(), w.end());
#endif
}

std::basic_string<fxr_char> to_fxr(const std::string& s) {
#if defined(_WIN32)
    return std::wstring(s.begin(), s.end());
#else
    return s;
#endif
};

std::filesystem::path utf8_to_path(std::string_view s) {
#if defined(_WIN32)
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return std::filesystem::path(std::move(w));
#else
    return std::filesystem::path(s);
#endif
}

std::string path_to_utf8(const std::filesystem::path& p) {
#if defined(_WIN32)
    return wide_to_utf8(p.wstring());
#else
    return p.string();
#endif
}

bool resolve_within(const std::filesystem::path& base_in,
                    std::string_view rel_utf8,
                    bool allow_self,
                    std::filesystem::path& out) {
    if (base_in.empty()) return false;
    if (rel_utf8.empty()) {
        if (!allow_self) return false;
        out = base_in.lexically_normal();
        return true;
    }

    const std::filesystem::path rel = utf8_to_path(rel_utf8);
    if (rel.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory())
        return false;

    const std::filesystem::path norm_rel = rel.lexically_normal();
    size_t real_parts = 0;
    for (const auto& part : norm_rel) {
        if (part == "..") return false;
        if (!part.empty() && part != ".")
            ++real_parts;
    }
    if (real_parts == 0) {
        if (!allow_self) return false;
        out = base_in.lexically_normal();
        return true;
    }
    if (!allow_self) {
        const char last = rel_utf8.back();
#if defined(_WIN32)
        if (last == '/' || last == '\\') return false;
#else
        if (last == '/') return false;
#endif
        const std::filesystem::path fn = norm_rel.filename();
        if (fn.empty() || fn == ".")
            return false;
    }

    out = (base_in / norm_rel).lexically_normal();
    return true;
}

const std::string& exeDir() {
    static std::string dir;
    if (!dir.empty()) return dir;


#if defined(_WIN32)
    wchar_t path[4096];
    if (GetModuleFileNameW(nullptr, path, 4096) == 0) return dir;

    std::wstring w(path);
    dir = wide_to_utf8(w);
#elif defined(__APPLE__)
    char path[4096];
    uint32_t n = sizeof(path);
    if (_NSGetExecutablePath(path, &n) != 0) 
        return dir;  

    dir = path;
#elif defined(__linux__)
    char path[4096];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) 
        return dir;

    path[n] = '\0';
    dir = path;
#endif

    size_t slash = dir.find_last_of("/\\");
    if (slash != std::string::npos)
        dir = dir.substr(0, slash + 1);

    return dir;
}

} // namespace plat
} // namespace petrichor
