/*
 * bluepoint_config.cpp -- Cross-platform INI loader, log rotation, VFS root
 * derivation, and process exit helpers for Windows and Linux.
 */

#include "bluepoint_hle.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static char g_exe_dir[1024] = {0};

static void set_env_if_unset(const char* key, const char* val)
{
    if (!key || !*key) return;
    if (getenv(key) != nullptr) return;
#if defined(_WIN32)
    _putenv_s(key, val ? val : "");
#else
    setenv(key, val ? val : "", 0);
#endif
}

extern "C" int bp_get_exe_dir(char* out_buf, size_t buf_size)
{
    if (!out_buf || buf_size == 0) return 0;
    if (!g_exe_dir[0]) {
#if defined(_WIN32)
        DWORD n = GetModuleFileNameA(NULL, g_exe_dir, (DWORD)(sizeof(g_exe_dir) - 1));
        if (n > 0 && n < sizeof(g_exe_dir)) {
            g_exe_dir[n] = '\0';
            char* slash = strrchr(g_exe_dir, '\\');
            if (!slash) slash = strrchr(g_exe_dir, '/');
            if (slash) *slash = '\0';
        }
#else
        ssize_t n = readlink("/proc/self/exe", g_exe_dir, sizeof(g_exe_dir) - 1);
        if (n > 0) {
            g_exe_dir[n] = '\0';
            char* slash = strrchr(g_exe_dir, '/');
            if (slash) *slash = '\0';
        }
#endif
    }
    if (!g_exe_dir[0]) {
        out_buf[0] = '\0';
        return 0;
    }
    snprintf(out_buf, buf_size, "%s", g_exe_dir);
    return 1;
}

extern "C" int bp_load_ini_file(const char* ini_path)
{
    if (!ini_path || !*ini_path) return 0;
    FILE* f = fopen(ini_path, "r");
    if (!f) return 0;

    int loaded = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == ';' || *p == '#' || *p == '\n' || *p == '\r' || !*p) continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char* val = eq + 1;
        for (char* e = eq - 1; e >= p && (*e == ' ' || *e == '\t'); e--) *e = '\0';
        while (*val == ' ' || *val == '\t') val++;
        size_t len = strlen(val);
        while (len > 0 && (val[len - 1] == '\n' || val[len - 1] == '\r' ||
                           val[len - 1] == ' ' || val[len - 1] == '\t')) {
            val[--len] = '\0';
        }
        if (*p) {
            set_env_if_unset(p, val);
            loaded++;
        }
    }
    fclose(f);
    return loaded;
}

extern "C" void bp_load_sibling_ini(const char* ini_filename)
{
    if (!ini_filename || !*ini_filename) return;
    char dir[1024];
    if (!bp_get_exe_dir(dir, sizeof(dir))) return;
    char path[1200];
#if defined(_WIN32)
    snprintf(path, sizeof(path), "%s\\%s", dir, ini_filename);
#else
    snprintf(path, sizeof(path), "%s/%s", dir, ini_filename);
#endif
    bp_load_ini_file(path);
}

extern "C" void bp_redirect_log_if_set(const char* env_var_name)
{
    if (!env_var_name || !*env_var_name) return;
    const char* lf = getenv(env_var_name);
    if (!lf || !*lf) return;

    char dir[1024];
    bp_get_exe_dir(dir, sizeof(dir));

    char path[2048];
    const bool is_abs = (lf[0] == '/') || (lf[0] == '\\') || (lf[0] && lf[1] == ':');
    if (is_abs || !dir[0]) {
        snprintf(path, sizeof(path), "%s", lf);
    } else {
#if defined(_WIN32)
        snprintf(path, sizeof(path), "%s\\%s", dir, lf);
#else
        snprintf(path, sizeof(path), "%s/%s", dir, lf);
#endif
    }

    /* Rotate previous log to <stem>.prev.log so crash logs survive relaunch. */
    char prev[2100];
    snprintf(prev, sizeof(prev), "%s", path);
    char* dot = strrchr(prev, '.');
    char* sep1 = strrchr(prev, '/');
    char* sep2 = strrchr(prev, '\\');
    char* sep = (sep1 && sep2) ? (sep1 > sep2 ? sep1 : sep2) : (sep1 ? sep1 : sep2);
    if (dot && (!sep || dot > sep)) *dot = '\0';
    strncat(prev, ".prev.log", sizeof(prev) - strlen(prev) - 1);

#if defined(_WIN32)
    MoveFileExA(path, prev, MOVEFILE_REPLACE_EXISTING);
    if (freopen(path, "w", stdout)) {
        _dup2(_fileno(stdout), _fileno(stderr));
        FreeConsole();
    }
#else
    rename(path, prev);
    if (freopen(path, "w", stdout)) {
        dup2(fileno(stdout), fileno(stderr));
    }
#endif
}

extern "C" void bp_derive_vfs_root(const char* elf_path, char* out_buf, size_t buf_size)
{
    if (!out_buf || buf_size == 0) return;
    const char* env = getenv("PS3_VFS_ROOT");
    if (env && *env) {
        snprintf(out_buf, buf_size, "%s", env);
        return;
    }
    snprintf(out_buf, buf_size, "%s", elf_path ? elf_path : "");
    for (char* p = out_buf; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    /* Strip <root>/PS3_GAME/USRDIR/<file>.elf -> <root> */
    for (int i = 0; i < 3; i++) {
        char* slash = strrchr(out_buf, '/');
        if (slash) *slash = '\0';
    }
    if (!out_buf[0]) {
        snprintf(out_buf, buf_size, ".");
    }
}

extern "C" int bp_file_exists(const char* path)
{
    if (!path || !*path) return 0;
#if defined(_WIN32)
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
#else
    struct stat st;
    return (stat(path, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 0;
#endif
}

extern "C" int bp_resolve_default_elf(const char* relative_subpath, char* out_buf, size_t buf_size)
{
    if (!relative_subpath || !out_buf || buf_size == 0) return 0;
    char dir[1024];
    if (!bp_get_exe_dir(dir, sizeof(dir))) return 0;
#if defined(_WIN32)
    snprintf(out_buf, buf_size, "%s\\%s", dir, relative_subpath);
    for (char* p = out_buf; *p; p++) if (*p == '/') *p = '\\';
#else
    snprintf(out_buf, buf_size, "%s/%s", dir, relative_subpath);
#endif
    return bp_file_exists(out_buf);
}

extern "C" void bp_process_exit_now(int code)
{
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32)
    TerminateProcess(GetCurrentProcess(), (UINT)code);
#else
    _exit(code);
#endif
}
