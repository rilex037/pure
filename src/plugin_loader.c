/* plugin_loader.c - Agnostic auto-loader for plugins in <exe_dir>/plugins/ */
#include "player.h"
#include "pure_plugin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>
#endif

#define MAX_PLUGINS 16

typedef struct {
    void *mod;
    const PureStreamPlugin *api;
} LoadedPlugin;

static LoadedPlugin g_plugins[MAX_PLUGINS];
static int g_plugin_n = 0;
static int g_plugins_scanned = 0;

static int get_exe_dir(char *out, int cap)
{
#ifdef _WIN32
    wchar_t wexe[PATHLEN];
    DWORD len = GetModuleFileNameW(NULL, wexe, PATHLEN);
    if (len == 0 || len >= PATHLEN)
        return 0;
    WideCharToMultiByte(CP_UTF8, 0, wexe, -1, out, cap, NULL, NULL);
    char *sep = strrchr(out, '\\');
    char *sep2 = strrchr(out, '/');
    if (sep2 && (!sep || sep2 > sep)) sep = sep2;
#else
    ssize_t len = readlink("/proc/self/exe", out, (size_t)cap - 1);
    if (len <= 0)
        return 0;
    out[len] = 0;
    char *sep = strrchr(out, '/');
#endif
    if (!sep)
        return 0;
    *sep = 0;
    return 1;
}

static void register_module(void *mod, const PureStreamPlugin *api)
{
    if (g_plugin_n >= MAX_PLUGINS || !api ||
        api->abi_version != PURE_STREAM_PLUGIN_ABI ||
        !api->can_open || !api->open || !api->poll_ready || !api->close) {
#ifdef _WIN32
        FreeLibrary((HMODULE)mod);
#else
        dlclose(mod);
#endif
        return;
    }
    g_plugins[g_plugin_n].mod = mod;
    g_plugins[g_plugin_n].api = api;
    g_plugin_n++;
}

static void scan_plugins_once(void)
{
    char dir[PATHLEN];
    if (g_plugins_scanned)
        return;
    g_plugins_scanned = 1;
    if (!get_exe_dir(dir, sizeof(dir)))
        return;

#ifdef _WIN32
    char pattern[PATHLEN + 64];
    wchar_t wpat[PATHLEN + 64];
    snprintf(pattern, sizeof(pattern), "%s\\plugins\\*.dll", dir);
    if (MultiByteToWideChar(CP_UTF8, 0, pattern, -1, wpat, PATHLEN + 64) <= 0)
        return;
    WIN32_FIND_DATAW fd;
    HANDLE hf = FindFirstFileW(wpat, &fd);
    if (hf == INVALID_HANDLE_VALUE)
        return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        char fname[PATHLEN];
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, fname, sizeof(fname), NULL, NULL);
        char full[PATHLEN * 2 + 16];
        wchar_t wfull[PATHLEN * 2 + 16];
        snprintf(full, sizeof(full), "%s\\plugins\\%s", dir, fname);
        if (MultiByteToWideChar(CP_UTF8, 0, full, -1, wfull, PATHLEN * 2 + 16) <= 0)
            continue;
        HMODULE m = LoadLibraryExW(wfull, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m)
            continue;
        PurePluginEntryFn fn = (PurePluginEntryFn)(void *)GetProcAddress(m, "pure_plugin_entry");
        const PureStreamPlugin *api = fn ? fn() : NULL;
        register_module((void *)m, api);
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);
#else
    char pdir[PATHLEN + 32];
    snprintf(pdir, sizeof(pdir), "%s/plugins", dir);
    DIR *dp = opendir(pdir);
    if (!dp)
        return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *ext = strrchr(de->d_name, '.');
        if (!ext || strcmp(ext, ".so") != 0)
            continue;
        char full[PATHLEN * 2 + 16];
        snprintf(full, sizeof(full), "%s/%s", pdir, de->d_name);
        void *m = dlopen(full, RTLD_NOW | RTLD_LOCAL);
        if (!m)
            continue;
        PurePluginEntryFn fn = (PurePluginEntryFn)dlsym(m, "pure_plugin_entry");
        const PureStreamPlugin *api = fn ? fn() : NULL;
        register_module(m, api);
    }
    closedir(dp);
#endif
}

const PureStreamPlugin *plugin_find_for_uri(const char *uri, char *cache_dir_out, int cache_cap)
{
    if (!uri || !*uri)
        return NULL;
    scan_plugins_once();
    for (int i = 0; i < g_plugin_n; i++) {
        if (g_plugins[i].api->can_open(uri)) {
            if (cache_dir_out && cache_cap > 0) {
                char dir[PATHLEN];
                const char *pname = (g_plugins[i].api->name && g_plugins[i].api->name[0])
                                    ? g_plugins[i].api->name : "plugin";
                if (get_exe_dir(dir, sizeof(dir))) {
#ifdef _WIN32
                    snprintf(cache_dir_out, (size_t)cache_cap, "%s\\data\\cache\\%s", dir, pname);
#else
                    if (getenv("APPIMAGE") || access(dir, W_OK) != 0) {
                        const char *xdg = getenv("XDG_CACHE_HOME");
                        const char *home = getenv("HOME");
                        if (xdg && *xdg)
                            snprintf(cache_dir_out, (size_t)cache_cap, "%s/PurePlayer/%s", xdg, pname);
                        else if (home && *home)
                            snprintf(cache_dir_out, (size_t)cache_cap, "%s/.cache/PurePlayer/%s", home, pname);
                        else
                            snprintf(cache_dir_out, (size_t)cache_cap, "/tmp/PurePlayer-cache/%s", pname);
                    } else {
                        snprintf(cache_dir_out, (size_t)cache_cap, "%s/data/cache/%s", dir, pname);
                    }
#endif
                } else {
                    cache_dir_out[0] = 0;
                }
            }
            return g_plugins[i].api;
        }
    }
    return NULL;
}

int plugin_can_open_uri(const char *uri)
{
    return plugin_find_for_uri(uri, NULL, 0) != NULL;
}

void plugin_unload_all(void)
{
    for (int i = 0; i < g_plugin_n; i++) {
        if (g_plugins[i].mod) {
#ifdef _WIN32
            FreeLibrary((HMODULE)g_plugins[i].mod);
#else
            dlclose(g_plugins[i].mod);
#endif
            g_plugins[i].mod = NULL;
        }
        g_plugins[i].api = NULL;
    }
    g_plugin_n = 0;
    g_plugins_scanned = 0;
}
