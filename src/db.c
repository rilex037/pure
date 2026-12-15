/* db.c - non-locking atomic key-value & playback-position store
 * Stores state in <exe_dir>/data/pure_state.db using atomic temp-file
 * replacement + read-modify-write merge so multiple open windows never
 * corrupt or overwrite each other's playback history. */
#include "player.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#endif

#define DB_MAX_HIST 10000

typedef struct {
    int64_t ts;
    double  pos;
    double  dur;
    char    path[PATHLEN];
} DbHist;

typedef struct {
    double  vol;
    int     mute;
    int     loop;
    int     sub;
    int     ctl;
    DbHist *hist;
    int     n;
    int     cap;
} DbState;

static int get_db_paths(char *dir_out, int dir_cap, char *db_out, int db_cap)
{
    char exe[PATHLEN];
    exe[0] = 0;
#ifdef _WIN32
    wchar_t wexe[PATHLEN];
    DWORD len = GetModuleFileNameW(NULL, wexe, PATHLEN);
    if (len == 0 || len >= PATHLEN)
        return 0;
    WideCharToMultiByte(CP_UTF8, 0, wexe, -1, exe, PATHLEN, NULL, NULL);
    char *sep = strrchr(exe, '\\');
    char *sep2 = strrchr(exe, '/');
    if (sep2 && (!sep || sep2 > sep)) sep = sep2;
#else
    ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (len <= 0)
        return 0;
    exe[len] = 0;
    char *sep = strrchr(exe, '/');
#endif
    if (!sep)
        return 0;
    *sep = 0;
#ifdef _WIN32
    snprintf(dir_out, (size_t)dir_cap, "%s\\data", exe);
    snprintf(db_out, (size_t)db_cap, "%s\\data\\pure_state.db", exe);
#else
    if (getenv("APPIMAGE") || access(exe, W_OK) != 0) {
        const char *xdg = getenv("XDG_DATA_HOME");
        const char *home = getenv("HOME");
        if (xdg && *xdg)
            snprintf(dir_out, (size_t)dir_cap, "%s/PurePlayer", xdg);
        else if (home && *home)
            snprintf(dir_out, (size_t)dir_cap, "%s/.local/share/PurePlayer", home);
        else
            snprintf(dir_out, (size_t)dir_cap, "/tmp/PurePlayer");
        snprintf(db_out, (size_t)db_cap, "%s/pure_state.db", dir_out);
    } else {
        snprintf(dir_out, (size_t)dir_cap, "%s/data", exe);
        snprintf(db_out, (size_t)db_cap, "%s/data/pure_state.db", exe);
    }
#endif
    return 1;
}

static void ensure_dir(const char *dir_utf8)
{
#ifdef _WIN32
    wchar_t wdir[PATHLEN];
    if (MultiByteToWideChar(CP_UTF8, 0, dir_utf8, -1, wdir, PATHLEN) > 0)
        CreateDirectoryW(wdir, NULL);
#else
    char tmp[PATHLEN];
    snprintf(tmp, sizeof(tmp), "%s", dir_utf8);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
#endif
}

static void escape_path(const char *src, char *dst, int cap)
{
    int i = 0;
    while (*src && i + 2 < cap) {
        unsigned char c = (unsigned char)*src++;
        if (c == '\\')      { dst[i++] = '\\'; dst[i++] = '\\'; }
        else if (c == '\t') { dst[i++] = '\\'; dst[i++] = 't'; }
        else if (c == '\n') { dst[i++] = '\\'; dst[i++] = 'n'; }
        else if (c == '\r') { dst[i++] = '\\'; dst[i++] = 'r'; }
        else                { dst[i++] = (char)c; }
    }
    dst[i] = 0;
}

static void unescape_path(const char *src, char *dst, int cap)
{
    int i = 0;
    while (*src && i + 1 < cap) {
        if (src[0] == '\\' && src[1]) {
            if (src[1] == '\\')      dst[i++] = '\\';
            else if (src[1] == 't')  dst[i++] = '\t';
            else if (src[1] == 'n')  dst[i++] = '\n';
            else if (src[1] == 'r')  dst[i++] = '\r';
            else                     dst[i++] = src[1];
            src += 2;
        } else {
            dst[i++] = *src++;
        }
    }
    dst[i] = 0;
}

static void db_state_init(DbState *st)
{
    memset(st, 0, sizeof(*st));
    st->vol = 1.0;
    st->mute = 0;
    st->loop = 0;
    st->sub = -1;
    st->ctl = 1;
}

static void db_state_free(DbState *st)
{
    free(st->hist);
    st->hist = NULL;
    st->n = st->cap = 0;
}

static void db_state_push(DbState *st, int64_t ts, double pos, double dur, const char *path)
{
    if (st->n >= DB_MAX_HIST)
        return;
    if (st->n == st->cap) {
        int nc = st->cap ? st->cap * 2 : 128;
        if (nc > DB_MAX_HIST) nc = DB_MAX_HIST;
        DbHist *nh = (DbHist *)realloc(st->hist, (size_t)nc * sizeof(DbHist));
        if (!nh)
            return;
        st->hist = nh;
        st->cap = nc;
    }
    DbHist *h = &st->hist[st->n++];
    h->ts = ts;
    h->pos = pos;
    h->dur = dur;
    sys_strlcpy(h->path, path, sizeof(h->path));
}

static void db_parse(DbState *st, const char *db_path)
{
    size_t sz = 0;
    uint8_t *raw = sys_load_file(db_path, &sz);
    if (!raw)
        return;
    char *buf = (char *)malloc(sz + 1);
    if (!buf) {
        free(raw);
        return;
    }
    memcpy(buf, raw, sz);
    buf[sz] = 0;
    free(raw);

    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        size_t len = strlen(p);
        if (len > 0 && p[len - 1] == '\r')
            p[--len] = 0;

        if (p[0] == '#' || p[0] == 0) {
            /* skip comment / blank */
        } else if (strncmp(p, "vol=", 4) == 0) {
            double v = atof(p + 4);
            if (v >= 0.0 && v <= 1.0) st->vol = v;
        } else if (strncmp(p, "mute=", 5) == 0) {
            st->mute = atoi(p + 5) ? 1 : 0;
        } else if (strncmp(p, "loop=", 5) == 0) {
            st->loop = atoi(p + 5) ? 1 : 0;
        } else if (strncmp(p, "sub=", 4) == 0) {
            st->sub = atoi(p + 4);
        } else if (strncmp(p, "ctl=", 4) == 0) {
            st->ctl = atoi(p + 4) ? 1 : 0;
        } else if (p[0] == 'P' && p[1] == '\t') {
            char *t1 = p + 2;
            char *t2 = strchr(t1, '\t');
            char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
            char *t4 = t3 ? strchr(t3 + 1, '\t') : NULL;
            if (t2 && t3 && t4) {
                *t2 = *t3 = *t4 = 0;
                int64_t ts = (int64_t)strtoll(t1, NULL, 10);
                double pos = atof(t2 + 1);
                double dur = atof(t3 + 1);
                char path[PATHLEN];
                unescape_path(t4 + 1, path, sizeof(path));
                if (path[0] && pos > 0.0)
                    db_state_push(st, ts, pos, dur, path);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
}

static int path_eq(const char *a, const char *b)
{
#ifdef _WIN32
    return sys_strcasecmp(a, b) == 0;
#else
    return strcmp(a, b) == 0;
#endif
}

void db_load_settings(Player *p)
{
    char dir[PATHLEN], db_path[PATHLEN];
    if (!get_db_paths(dir, sizeof(dir), db_path, sizeof(db_path)))
        return;
    DbState st;
    db_state_init(&st);
    db_parse(&st, db_path);
    p->volume = st.vol;
    p->muted = st.mute;
    p->loop_file = st.loop;
    p->sub_pref = st.sub;
    p->ctl_hidden = !st.ctl;
    db_state_free(&st);
}

double db_lookup_pos(const char *path)
{
    char dir[PATHLEN], db_path[PATHLEN];
    if (!path || !*path)
        return 0.0;
    if (!get_db_paths(dir, sizeof(dir), db_path, sizeof(db_path)))
        return 0.0;
    DbState st;
    db_state_init(&st);
    db_parse(&st, db_path);
    double pos = 0.0;
    for (int i = 0; i < st.n; i++) {
        if (path_eq(st.hist[i].path, path)) {
            pos = st.hist[i].pos;
            break;
        }
    }
    db_state_free(&st);
    return pos;
}

void db_save(const Player *p, const char *cur_path, double cur_pos, double cur_dur)
{
    char dir[PATHLEN], db_path[PATHLEN], tmp_path[PATHLEN + 64];
    if (!get_db_paths(dir, sizeof(dir), db_path, sizeof(db_path)))
        return;
    ensure_dir(dir);

    DbState st;
    db_state_init(&st);
    db_parse(&st, db_path);

    st.vol = p->volume;
    st.mute = p->muted ? 1 : 0;
    st.loop = p->loop_file ? 1 : 0;
    st.sub = p->sub_pref;
    st.ctl = p->ctl_hidden ? 0 : 1;

    if (cur_path && cur_path[0]) {
        int found = -1;
        for (int i = 0; i < st.n; i++) {
            if (path_eq(st.hist[i].path, cur_path)) {
                found = i;
                break;
            }
        }
        int finished = (cur_dur >= 600.0) && (cur_pos >= cur_dur - 5.0);
        int keep_pos = (cur_dur >= 600.0) && (cur_pos > 5.0) && !finished;
        if (found >= 0 && (keep_pos || finished)) {
            memmove(&st.hist[found], &st.hist[found + 1],
                    (size_t)(st.n - found - 1) * sizeof(DbHist));
            st.n--;
        }
        if (keep_pos) {
            if (st.n >= DB_MAX_HIST)
                st.n = DB_MAX_HIST - 1;
            if (st.n == st.cap) {
                int nc = st.cap ? st.cap * 2 : 128;
                if (nc > DB_MAX_HIST) nc = DB_MAX_HIST;
                DbHist *nh = (DbHist *)realloc(st.hist, (size_t)nc * sizeof(DbHist));
                if (nh) {
                    st.hist = nh;
                    st.cap = nc;
                }
            }
            if (st.n < st.cap) {
                memmove(&st.hist[1], &st.hist[0], (size_t)st.n * sizeof(DbHist));
                st.hist[0].ts = (int64_t)time(NULL);
                st.hist[0].pos = cur_pos;
                st.hist[0].dur = cur_dur;
                sys_strlcpy(st.hist[0].path, cur_path, sizeof(st.hist[0].path));
                st.n++;
            }
        }
    }

#ifdef _WIN32
    unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%lu", db_path, pid);

    FILE *f = NULL;
#ifdef _WIN32
    wchar_t wtmp[PATHLEN + 64], wdb[PATHLEN];
    if (MultiByteToWideChar(CP_UTF8, 0, tmp_path, -1, wtmp, PATHLEN + 64) > 0 &&
        MultiByteToWideChar(CP_UTF8, 0, db_path, -1, wdb, PATHLEN) > 0)
        f = _wfopen(wtmp, L"wb");
#else
    f = fopen(tmp_path, "wb");
#endif
    if (f) {
        fprintf(f, "# PurePlayer State v1\n");
        fprintf(f, "vol=%.3f\n", st.vol);
        fprintf(f, "mute=%d\n", st.mute);
        fprintf(f, "loop=%d\n", st.loop);
        fprintf(f, "sub=%d\n", st.sub);
        fprintf(f, "ctl=%d\n", st.ctl);
        char esc[PATHLEN * 2];
        for (int i = 0; i < st.n; i++) {
            escape_path(st.hist[i].path, esc, sizeof(esc));
            fprintf(f, "P\t%lld\t%.3f\t%.3f\t%s\n",
                    (long long)st.hist[i].ts, st.hist[i].pos, st.hist[i].dur, esc);
        }
        fflush(f);
        fclose(f);

#ifdef _WIN32
        int ok = 0;
        for (int tries = 0; tries < 6; tries++) {
            if (MoveFileExW(wtmp, wdb, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                ok = 1;
                break;
            }
            Sleep(2);
        }
        if (!ok)
            DeleteFileW(wtmp);
#else
        if (rename(tmp_path, db_path) != 0)
            unlink(tmp_path);
#endif
    }

    db_state_free(&st);
}

void db_save_settings(const Player *p)
{
    db_save(p, NULL, 0.0, 0.0);
}
