/* ui_core.c - GLFW window, input handling, hotkeys, menu, timer, playlist */
#include "player.h"
#include "pure_plugin.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

Player g_player;

static int S_(int v)
{
    return (int)(((int64_t)v * g_player.dpi + (v >= 0 ? 48 : -48)) / 96);
}

/* ---------------- playlist ---------------- */

static void pl_append(Player *p, const char *f)
{
    if (p->pl_n == p->pl_cap) {
        p->pl_cap = p->pl_cap ? p->pl_cap * 2 : 16;
        p->pl = (char (*)[PATHLEN])realloc(p->pl, (size_t)p->pl_cap * PATHLEN);
    }
    if (!p->pl)
        return;
    sys_strlcpy(p->pl[p->pl_n], f, PATHLEN);
    p->pl_n++;
}

/* insert a file at position `at` (clamped), growing the list as needed */
static void pl_insert(Player *p, int at, const char *f)
{
    if (at < 0)
        at = 0;
    if (at > p->pl_n)
        at = p->pl_n;
    int n0 = p->pl_n;
    pl_append(p, f);                    /* grows the buffer, adds at the end */
    if (p->pl_n == n0)
        return;                         /* out of memory */
    if (at < p->pl_n - 1) {
        char tmp[PATHLEN];
        sys_strlcpy(tmp, p->pl[p->pl_n - 1], PATHLEN);
        memmove(p->pl[at + 1], p->pl[at], (size_t)(p->pl_n - 1 - at) * PATHLEN);
        sys_strlcpy(p->pl[at], tmp, PATHLEN);
    }
}

static void set_title(Player *p)
{
    if (p->playing && p->media_title[0]) {
        sys_strlcpy(p->title, p->media_title, sizeof p->title);
    } else if (p->playing && (p->cur_open_path[0] || p->pl_n > 0)) {
        const char *path = p->cur_open_path[0] ? p->cur_open_path : p->pl[p->pl_cur];
        char clean[PATHLEN];
        sys_strlcpy(clean, path, sizeof clean);
        if (strstr(clean, "://")) {
            char *q = strpbrk(clean, "?#");
            if (q) *q = 0;
            size_t cl = strlen(clean);
            while (cl > 0 && clean[cl - 1] == '/') clean[--cl] = 0;
        }
        const char *a = strrchr(clean, '/'), *b = strrchr(clean, '\\');
        const char *f = a > b ? a : b;
        const char *name = (f && f[1]) ? (f + 1) : path;
        sys_strlcpy(p->title, name, sizeof p->title);
    } else {
        sys_strlcpy(p->title, APP_TITLE, sizeof p->title);
    }
    if (p->win)
        glfwSetWindowTitle(p->win, p->title);
}

/* music icon for audio-only files, video icon otherwise (and by default) */
static void set_app_icon(Player *p)
{
    int audio = (p->playing && p->vs < 0);
    if (audio == p->ico_cur)
        return;
    p->ico_cur = audio;
    plat_window_icon(p, audio);
}

/* ---------------- small ui helpers ---------------- */

void ui_toast(Player *p, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->toast, sizeof p->toast, fmt, ap);
    va_end(ap);
    p->toast_until = sys_ticks_ms() + 2200;
    ui_invalidate(p, 0, 3);
}

static void save_state_now(Player *p)
{
    if (p->playing && p->cur_open_path[0]) {
        double pos = ff_pos(p);
        if (pos > 5.0 && (p->resume_pos <= 0.0 || fabs(pos - p->resume_pos) >= 6.0))
            db_save(p, p->cur_open_path, pos, p->dur);
        else
            db_save_settings(p);
    } else {
        db_save_settings(p);
    }
    p->last_db_save = sys_ticks_ms();
}

static void toggle_pause(Player *p)
{
    if (!p->playing) {
        if (p->open_busy)
            ui_toast(p, "Still buffering stream...");
        return;
    }
    if (p->paused && ff_at_end(p))
        ff_seek(p, 0);              /* play after the end = start over */
    ff_set_paused(p, !p->paused);
    ui_invalidate(p, 0, 2);
}

static void do_stop(Player *p)
{
    save_state_now(p);
    ff_seek(p, 0);
    ff_set_paused(p, 1);
    ui_invalidate(p, 1, 1);
}

static void toggle_loop(Player *p)
{
    p->loop_file = !p->loop_file;
    db_save_settings(p);
    ui_invalidate(p, 0, 2);
}

static void toggle_sub(Player *p)
{
    if (!p->playing || p->sub_n <= 0) {
        ui_toast(p, "No embedded subtitles");
        return;
    }
    ff_cycle_sub(p);
    p->sub_pref = p->sub_cur;
    db_save_settings(p);
    if (p->sub_cur >= 0)
        ff_seek(p, ff_pos(p));
    if (p->sub_cur < 0) {
        ui_toast(p, "Subtitles: Off");
    } else {
        const SubTrack *t = &p->sub_tracks[p->sub_cur];
        if (t->title[0] && t->lang[0])
            ui_toast(p, "Subtitles: %s (%s)", t->title, t->lang);
        else if (t->title[0])
            ui_toast(p, "Subtitles: %s", t->title);
        else if (t->lang[0])
            ui_toast(p, "Subtitles: %s", t->lang);
        else
            ui_toast(p, "Subtitles: Track %d", p->sub_cur + 1);
    }
    p->ui_last_sub[0] = 0;
    {
        Rc cap, vid, bar;
        ui_layout(p, &cap, &vid, &bar);
        ui_invalidate_rect(p, &vid);
    }
    ui_invalidate(p, 0, 2);
}

static void set_volume(Player *p, double v)
{
    if (v < 0)
        v = 0;
    if (v > 1)
        v = 1;
    p->volume = v;
    if (v > 0 && p->muted)
        p->muted = 0;
    ff_set_volume(p);
    if (p->dragging != 2)
        db_save_settings(p);
    ui_invalidate(p, 0, 2);
}

static void toggle_mute(Player *p)
{
    p->muted = !p->muted;
    ff_set_volume(p);
    db_save_settings(p);
    ui_invalidate(p, 0, 2);
}

static void do_save(Player *p)
{
    char name[96];
    if (ff_save_frame_png(p, name, 96) == 0)
        ui_toast(p, "Saved to Pictures: %s", name);
    else
        ui_toast(p, "Could not save frame");
}

static void do_copy(Player *p)
{
    if (ff_copy_frame(p) == 0)
        ui_toast(p, "Frame copied to clipboard");
    else
        ui_toast(p, "Copy failed");
}

static void step_frame(Player *p, int back)
{
    ff_set_paused(p, 1);
    if (back)
        ff_step_back(p);
    else
        ff_step_fwd(p);
    ui_invalidate(p, 1, 1);
}

/* show the frame under the knob (called on mouse move and from the timer so
 * the last position is rendered even when the mouse has stopped) */
static void scrub_to_knob(Player *p)
{
    uint64_t now = sys_ticks_ms();
    if (p->stream_handle || strstr(p->cur_open_path, "://") != NULL)
        return;                         /* streams seek once on release, not mid-drag */
    if (p->seek_req || p->seek_pending)
        return;
    if (now - p->last_scrub < 8 || fabs(p->drag_pos - p->scrub_sent) < 0.004)
        return;
    p->scrub_sent = p->drag_pos;
    p->last_scrub = now;
    if (ff_scrub(p, p->drag_pos))
        ui_invalidate(p, 1, 0);
}

static void seek_rel(Player *p, double d)
{
    if (p->playing)
        ff_seek(p, ff_pos(p) + d);
}

/* window coordinates (float, window units) -> client pixels */
static void to_px(const Player *p, float fx, float fy, int *x, int *y)
{
    *x = (int)floorf(fx * p->density);
    *y = (int)floorf(fy * p->density);
}

/* ---------------- monitor / fullscreen / window fitting ---------------- */

static GLFWmonitor *monitor_for_window(GLFWwindow *w)
{
    int n = 0, i;
    int wx = 0, wy = 0, ww = 0, wh = 0;
    GLFWmonitor **mons = glfwGetMonitors(&n);
    GLFWmonitor *best = glfwGetPrimaryMonitor();
    int best_area = -1;
    if (!mons || n <= 0)
        return best;
    glfwGetWindowPos(w, &wx, &wy);
    glfwGetWindowSize(w, &ww, &wh);
    for (i = 0; i < n; i++) {
        int mx, my, mw, mh;
        const GLFWvidmode *vm = glfwGetVideoMode(mons[i]);
        if (!vm) continue;
        glfwGetMonitorPos(mons[i], &mx, &my);
        mw = vm->width;
        mh = vm->height;
        int ox = (wx + ww < mx + mw ? wx + ww : mx + mw) - (wx > mx ? wx : mx);
        int oy = (wy + wh < my + mh ? wy + wh : my + mh) - (wy > my ? wy : my);
        if (ox > 0 && oy > 0 && ox * oy > best_area) {
            best_area = ox * oy;
            best = mons[i];
        }
    }
    return best;
}

static void toggle_fullscreen(Player *p)
{
    p->fullscreen = !p->fullscreen;
    p->bars_visible = 1;
    p->last_input = sys_ticks_ms();
    if (p->fullscreen) {
        GLFWmonitor *mon = monitor_for_window(p->win);
        const GLFWvidmode *vm = mon ? glfwGetVideoMode(mon) : NULL;
        glfwGetWindowPos(p->win, &p->win_x, &p->win_y);
        glfwGetWindowSize(p->win, &p->win_w, &p->win_h);
        if (mon && vm)
            glfwSetWindowMonitor(p->win, mon, 0, 0, vm->width, vm->height, vm->refreshRate);
    } else {
        int w = p->win_w > 0 ? p->win_w : 800;
        int h = p->win_h > 0 ? p->win_h : 484;
        glfwSetWindowMonitor(p->win, NULL, p->win_x, p->win_y, w, h, 0);
    }
    ui_invalidate_all(p);
}

static void toggle_maximize(Player *p)
{
    if (p->fullscreen)
        return;
    if (glfwGetWindowAttrib(p->win, GLFW_MAXIMIZED))
        glfwRestoreWindow(p->win);
    else
        glfwMaximizeWindow(p->win);
}

static void set_min_size(Player *p)
{
    glfwSetWindowSizeLimits(p->win,
        (int)(S_(L_MIN_W) / p->density + 0.5f),
        (int)((ui_cap_h(p) + S_(120)) / p->density + 0.5f),
        GLFW_DONT_CARE, GLFW_DONT_CARE);
}

/* resize the window so the video fills it exactly (no black bars) */
static void fit_window(Player *p)
{
    GLFWwindow *h = p->win;
    GLFWmonitor *mon;
    int wax, way, waw, wah;
    float den = p->density;
    if (p->fullscreen ||
        glfwGetWindowAttrib(h, GLFW_MAXIMIZED) ||
        glfwGetWindowAttrib(h, GLFW_ICONIFIED) ||
        p->vw <= 0 || p->vdar <= 0)
        return;
    mon = monitor_for_window(h);
    if (!mon)
        return;
    glfwGetMonitorWorkarea(mon, &wax, &way, &waw, &wah);
    if (waw <= 0 || wah <= 0)
        return;
    int ww = (int)(waw * den);
    int wh = (int)(wah * den);
    int cap = ui_cap_h(p);
    double dar = p->vdar;
    double vh = p->vh, vw = vh * dar;
    double maxw = ww * 0.85, maxh = wh * 0.85 - cap;
    double sc = 1.0;
    if (vw > maxw)
        sc = maxw / vw;
    if (vh * sc > maxh)
        sc = maxh / vh;
    vw *= sc;
    vh *= sc;
    if (vw < S_(640)) {                 /* small videos: show them larger */
        vw = S_(640);
        vh = vw / dar;
        if (vh > maxh) {
            vh = maxh;
            vw = vh * dar;
        }
    }
    if (vw < S_(L_MIN_W)) {
        vw = S_(L_MIN_W);
        vh = vw / dar;
    }
    int W = (int)(vw + 0.5), H = (int)(vh + 0.5) + cap;
    int pw = (int)(W / den + 0.5), ph = (int)(H / den + 0.5);
    int x, y, cw, ch;
    glfwGetWindowPos(h, &x, &y);
    glfwGetWindowSize(h, &cw, &ch);
    x += cw / 2 - pw / 2;
    y += ch / 2 - ph / 2;
    if (x + pw > wax + waw) x = wax + waw - pw;
    if (y + ph > way + wah) y = way + wah - ph;
    if (x < wax) x = wax;
    if (y < way) y = way;
    glfwSetWindowSize(h, pw, ph);
    glfwSetWindowPos(h, x, y);
}

/* ---------------- file opening ---------------- */

static void close_active_stream(Player *p)
{
    if (p->stream_handle && p->stream_api) {
        ((const PureStreamPlugin *)p->stream_api)->close((PureStreamHandle *)p->stream_handle);
        p->stream_handle = NULL;
        p->stream_api = NULL;
    }
}

static void set_open_progress(Player *p, const char *st, int pct)
{
    if (!p->open_lock) return;
    sys_mutex_lock(p->open_lock);
    if (st) sys_strlcpy(p->open_status, st, sizeof p->open_status);
    if (pct >= 0) p->open_pct = pct;
    sys_mutex_unlock(p->open_lock);
}

static void finish_open_media(Player *p, const char *orig_path, const char *stream_title)
{
    if (p->stream_handle || plugin_can_open_uri(orig_path)) {
        sys_strlcpy(p->cur_open_path, orig_path, sizeof p->cur_open_path);
        if (!p->media_title[0] && stream_title && stream_title[0])
            sys_strlcpy(p->media_title, stream_title, sizeof p->media_title);
    }
    if (p->sub_pref >= 0 && p->sub_n > 0)
        ff_select_sub(p, p->sub_pref < p->sub_n ? p->sub_pref : 0);
    if (p->dur >= 600.0) {
        double pos = db_lookup_pos(orig_path);
        if (pos > 5.0 && pos < p->dur - 5.0) {
            double target = pos - 5.0;
            if (target < 0.0) target = 0.0;
            char tb[32];
            p->resume_pos = target;
            ff_seek(p, target);
            ui_fmt_time(tb, sizeof tb, target);
            ui_toast(p, "Resumed at %s", tb);
        }
    }
}

static int async_open_thread(void *arg)
{
    Player *p = (Player *)arg;
    char open_target[PATHLEN];
    char stream_title[512];
    stream_title[0] = 0;
    sys_strlcpy(open_target, p->open_path, sizeof open_target);

    char cache_dir[PATHLEN], err[256], status[256];
    cache_dir[0] = 0;
    const PureStreamPlugin *api = plugin_find_for_uri(p->open_path, cache_dir, sizeof cache_dir);
    if (api) {
        set_open_progress(p, "Connecting...", 0);
        err[0] = 0;
        PureStreamHandle *sh = api->open(p->open_path, cache_dir, err, sizeof err);
        if (!sh) {
            sys_strlcpy(p->open_err, err[0] ? err : "Could not open stream", sizeof p->open_err);
            p->open_rc = -1;
            p->open_done = 1;
            return 0;
        }
        p->stream_api = api;
        p->stream_handle = sh;
        while (!p->open_cancel && !p->quit) {
            int pct = 0;
            status[0] = 0;
            int st = api->poll_ready(sh, open_target, sizeof open_target,
                                     stream_title, sizeof stream_title,
                                     status, sizeof status, &pct);
            if (st == 1)
                break;
            if (st < 0) {
                sys_strlcpy(p->open_err, "Could not open stream", sizeof p->open_err);
                p->open_rc = -1;
                p->open_done = 1;
                return 0;
            }
            set_open_progress(p, status[0] ? status : "Buffering...", pct);
            sys_sleep_ms(60);
        }
        if (p->open_cancel || p->quit) {
            p->open_rc = -1;
            p->open_done = 1;
            return 0;
        }
        set_open_progress(p, "Opening stream...", -1);
    } else {
        set_open_progress(p, "Connecting to stream...", 0);
    }

    int rc = ff_open(p, open_target);
    if (rc < 0)
        sys_strlcpy(p->open_err, "Could not open this stream", sizeof p->open_err);
    else
        sys_strlcpy(p->open_stream_title, stream_title, sizeof p->open_stream_title);
    p->open_rc = rc;
    p->open_done = 1;
    return 0;
}

static void cancel_open_thread(Player *p)
{
    if (p->open_th) {
        p->open_cancel = 1;
        sys_thread_join(p->open_th);
        p->open_th = NULL;
    }
    p->open_busy = 0;
    p->open_done = 0;
    p->open_cancel = 0;
}

static void play_open(Player *p, const char *path)
{
    cancel_open_thread(p);
    save_state_now(p);
    ff_close(p);
    close_active_stream(p);
    p->quit = 0;
    p->buffering = 0;
    p->seek_wait_t0 = 0;

    p->last_db_save = sys_ticks_ms();
    p->resume_pos = 0.0;

    if (plugin_can_open_uri(path) || strstr(path, "://") != NULL) {
        sys_strlcpy(p->open_path, path, sizeof p->open_path);
        p->open_err[0] = 0;
        p->open_stream_title[0] = 0;
        p->open_rc = 0;
        p->open_done = 0;
        p->open_cancel = 0;
        p->open_busy = 1;
        set_open_progress(p, "Connecting...", 0);
        p->open_th = sys_thread_create(async_open_thread, p);
        set_title(p);
        set_app_icon(p);
        ui_invalidate(p, 1, 1);
        return;
    }

    if (ff_open(p, path) < 0)
        ui_toast(p, "Could not open this file");
    else
        finish_open_media(p, path, NULL);
    set_title(p);
    set_app_icon(p);
    ui_invalidate(p, 1, 1);
}

/* Play the given files right now but keep what was played before: they are
 * inserted after the current entry, so Previous goes back to it and Next
 * continues with whatever was queued behind it. */
static void open_list(Player *p, char (*list)[PATHLEN], int n)
{
    int i, at;
    if (n <= 0)
        return;
    if (n == 1 && p->pl_n > 0 && p->playing &&
        sys_strcasecmp(p->pl[p->pl_cur], list[0]) == 0) {
        ff_seek(p, 0);                  /* same file again: just restart it */
        ff_set_paused(p, 0);
        ui_invalidate(p, 1, 1);
        return;
    }
    at = (p->pl_n > 0) ? p->pl_cur + 1 : 0;
    for (i = 0; i < n; i++)
        pl_insert(p, at + i, list[i]);
    p->pl_cur = at;
    play_open(p, p->pl[at]);
}

/* "a\0b\0\0" -> list, then play */
static void open_packed(Player *p, const char *w)
{
    int n = 0, k = 0;
    const char *q;
    char (*list)[PATHLEN];
    for (q = w; *q; q += strlen(q) + 1)
        n++;
    if (n <= 0)
        return;
    list = (char (*)[PATHLEN])calloc((size_t)n, PATHLEN);
    if (!list)
        return;
    for (q = w; *q && k < n; q += strlen(q) + 1)
        sys_strlcpy(list[k++], q, PATHLEN);
    open_list(p, list, k);
    free(list);
}

static void raise_window(Player *p)
{
    if (glfwGetWindowAttrib(p->win, GLFW_ICONIFIED))
        glfwRestoreWindow(p->win);
    glfwFocusWindow(p->win);
}

void ui_drain_ipc(Player *p)
{
    char *buf = NULL;
    if (!p->ipc_lock)
        return;
    sys_mutex_lock(p->ipc_lock);
    if (p->ipc_list) {
        buf = p->ipc_list;
        p->ipc_list = NULL;
        p->ipc_len = 0;
    }
    sys_mutex_unlock(p->ipc_lock);
    if (buf) {
        raise_window(p);
        open_packed(p, buf);
        free(buf);
    }
}

static void open_dialog(Player *p)
{
    char (*list)[PATHLEN] = (char (*)[PATHLEN])calloc(64, PATHLEN);
    int n;
    if (!list)
        return;
    n = plat_open_dialog(p, list, 64);
    if (n > 0) {
        raise_window(p);
        open_list(p, list, n);
    }
    free(list);
}

static void open_url_dialog(Player *p)
{
    char url[PATHLEN];
    url[0] = 0;
    if (plat_url_dialog(p, url, PATHLEN) && url[0]) {
        char list[1][PATHLEN];
        sys_strlcpy(list[0], url, PATHLEN);
        raise_window(p);
        open_list(p, list, 1);
    }
}

/* previous / next entry of the played-files list; no wrap-around */
static int can_go(const Player *p, int dir)
{
    int t = p->pl_cur + dir;
    return p->pl_n > 0 && t >= 0 && t < p->pl_n;
}

static void go_next(Player *p, int dir)
{
    if (!can_go(p, dir))
        return;
    p->pl_cur += dir;
    play_open(p, p->pl[p->pl_cur]);
}

/* ---------------- menu ---------------- */

enum { M_COPY = 1, M_SAVE, M_PLAY, M_FFW, M_FBW, M_SUB, M_LOOP, M_MUTE, M_FULL,
       M_OPEN, M_OPEN_URL, M_PREV, M_NEXT, M_EXIT, M_CTRL };

static void do_menu(Player *p, int id)
{
    switch (id) {
    case M_COPY:  do_copy(p); break;
    case M_SAVE:  do_save(p); break;
    case M_PLAY:  toggle_pause(p); break;
    case M_FFW:   step_frame(p, 0); break;
    case M_FBW:   step_frame(p, 1); break;
    case M_SUB:   toggle_sub(p); break;
    case M_LOOP:  toggle_loop(p); break;
    case M_MUTE:  toggle_mute(p); break;
    case M_FULL:  toggle_fullscreen(p); break;
    case M_OPEN:  open_dialog(p); break;
    case M_OPEN_URL: open_url_dialog(p); break;
    case M_PREV:  go_next(p, -1); break;
    case M_NEXT:  go_next(p, 1); break;
    case M_CTRL:  p->ctl_hidden = !p->ctl_hidden; db_save_settings(p); ui_invalidate_all(p); break;
    case M_EXIT:  p->want_quit = 1; break;
    default: break;
    }
}

/* "label\taccel" */
static void mi_add(Player *p, int id, const char *text, int flags)
{
    MenuItem *m;
    const char *tab;
    if (p->menu_n >= MENU_MAX)
        return;
    m = &p->menu[p->menu_n++];
    memset(m, 0, sizeof *m);
    m->id = id;
    m->flags = flags;
    tab = strchr(text, '\t');
    if (tab) {
        size_t l = (size_t)(tab - text);
        if (l >= sizeof m->label)
            l = sizeof m->label - 1;
        memcpy(m->label, text, l);
        sys_strlcpy(m->accel, tab + 1, sizeof m->accel);
    } else {
        sys_strlcpy(m->label, text, sizeof m->label);
    }
}

static void mi_sep(Player *p) { mi_add(p, 0, "", MI_SEP); }

static void menu_close(Player *p)
{
    if (!p->menu_open)
        return;
    p->menu_open = 0;
    ui_invalidate_rect(p, &p->menu_rc);
    p->last_input = sys_ticks_ms();
}

static void show_menu(Player *p, int x, int y, int context)
{
    int frame_ok = (p->playing && p->shown_slot >= 0);
    int fg = frame_ok ? 0 : MI_DISABLED;
    int pg = p->playing ? 0 : MI_DISABLED;
    p->menu_n = 0;
    if (context) {
        mi_add(p, M_COPY, "Copy video frame\tCtrl+C", fg);
        mi_add(p, M_SAVE, "Save frame to Pictures\tS", fg);
        mi_sep(p);
        mi_add(p, M_PLAY, p->paused ? "Play\tSpace" : "Pause\tSpace", pg);
        mi_add(p, M_FFW, "Frame forward\t.", pg);
        mi_add(p, M_FBW, "Frame back\t,", pg);
        mi_sep(p);
        mi_add(p, M_SUB, "Subtitles\tC",
               (p->sub_n > 0 ? 0 : MI_DISABLED) | (p->sub_cur >= 0 ? MI_CHECKED : 0));
        mi_add(p, M_LOOP, "Loop this file", p->loop_file ? MI_CHECKED : 0);
        mi_add(p, M_MUTE, "Mute\tM", p->muted ? MI_CHECKED : 0);
        mi_add(p, M_FULL, "Fullscreen\tF", p->fullscreen ? MI_CHECKED : 0);
        mi_add(p, M_CTRL, "Show controls", p->ctl_hidden ? 0 : MI_CHECKED);
        mi_sep(p);
        mi_add(p, M_OPEN, "Open file...\tO", 0);
        mi_add(p, M_OPEN_URL, "Open URL...\tCtrl+U", 0);
        mi_add(p, M_PREV, "Previous file", can_go(p, -1) ? 0 : MI_DISABLED);
        mi_add(p, M_NEXT, "Next file", can_go(p, 1) ? 0 : MI_DISABLED);
        mi_sep(p);
        mi_add(p, M_EXIT, "Exit", 0);
    } else {
        mi_add(p, M_OPEN, "Open file...\tO", 0);
        mi_add(p, M_OPEN_URL, "Open URL...\tCtrl+U", 0);
        mi_sep(p);
        mi_add(p, M_SAVE, "Save frame to Pictures", fg);
        mi_add(p, M_COPY, "Copy video frame", fg);
        mi_sep(p);
        mi_add(p, M_CTRL, "Show controls", p->ctl_hidden ? 0 : MI_CHECKED);
        mi_add(p, M_LOOP, "Loop this file", p->loop_file ? MI_CHECKED : 0);
        mi_add(p, M_FULL, "Fullscreen\tF", p->fullscreen ? MI_CHECKED : 0);
        mi_sep(p);
        mi_add(p, M_EXIT, "Exit", 0);
    }
    ui_menu_place(p, x, y, !context);
    p->menu_open = 1;
    ui_invalidate_rect(p, &p->menu_rc);
}

static void menu_activate(Player *p, int idx)
{
    int id;
    if (idx < 0 || idx >= p->menu_n)
        return;
    id = p->menu[idx].id;
    menu_close(p);
    do_menu(p, id);
}

static void menu_move(Player *p, int dir)
{
    int i = p->menu_sel, k;
    if (i < 0)
        i = dir > 0 ? -1 : p->menu_n;
    for (k = 0; k < p->menu_n; k++) {
        i += dir;
        if (i >= p->menu_n)
            i = 0;
        if (i < 0)
            i = p->menu_n - 1;
        if (!(p->menu[i].flags & (MI_SEP | MI_DISABLED))) {
            p->menu_sel = i;
            ui_invalidate_rect(p, &p->menu_rc);
            return;
        }
    }
}

/* ---------------- timer ---------------- */

static void on_timer(Player *p)
{
    if (p->open_busy) {
        if (p->open_done) {
            if (p->open_th) {
                sys_thread_join(p->open_th);
                p->open_th = NULL;
            }
            p->open_busy = 0;
            p->open_done = 0;
            if (p->open_rc < 0) {
                close_active_stream(p);
                ui_toast(p, "%s", p->open_err[0] ? p->open_err : "Could not open stream");
            } else {
                finish_open_media(p, p->open_path, p->open_stream_title);
                fit_window(p);
            }
            set_title(p);
            set_app_icon(p);
            ui_invalidate(p, 1, 1);
        } else {
            ui_invalidate(p, 1, 0);
            return;
        }
    }

    int rep = ff_tick(p);
    uint64_t now = sys_ticks_ms();

    if (p->playing && (p->stream_handle || strstr(p->cur_open_path, "://") != NULL)) {
        static uint64_t last_buf_poll = 0;
        int want_buf = 0;
        int plugin_waiting = 0;
        if ((p->seek_req || p->seek_pending) && p->seek_wait_t0 && (now - p->seek_wait_t0 >= 200))
            want_buf = 1;
        if (p->stream_api && p->stream_handle && (now - last_buf_poll >= 60 || want_buf || p->buffering)) {
            char u[PATHLEN], t[512], st[256];
            int pct = 0;
            st[0] = 0;
            last_buf_poll = now;
            int prc = ((const PureStreamPlugin *)p->stream_api)->poll_ready(
                (PureStreamHandle *)p->stream_handle,
                u, sizeof u, t, sizeof t, st, sizeof st, &pct);
            if (prc == 0 && (p->seek_req || p->seek_pending || p->fifo_n == 0)) {
                plugin_waiting = 1;
                want_buf = 1;
            }
            if (want_buf)
                set_open_progress(p, st[0] ? st : "Buffering...", pct);
        } else if (want_buf && !p->stream_api) {
            set_open_progress(p, "Buffering stream...", 0);
        }
        if (want_buf || (plugin_waiting)) {
            if (!p->buffering) {
                p->buffering = 1;
                ui_invalidate(p, 1, 1);
            } else {
                ui_invalidate(p, 1, 0);
            }
        } else if (p->buffering) {
            p->buffering = 0;
            p->seek_wait_t0 = 0;
            ui_invalidate(p, 1, 1);
        }
    } else if (p->buffering) {
        p->buffering = 0;
        p->seek_wait_t0 = 0;
        ui_invalidate(p, 1, 1);
    }

    if (p->dragging == 1)
        scrub_to_knob(p);

    if (p->playing && !p->paused && ff_eop(p)) {
        if (p->loop_file)
            ff_seek(p, 0);
        else if (can_go(p, 1))
            go_next(p, 1);
        else
            ff_set_paused(p, 1);
        ui_invalidate(p, 1, 1);
    }

    if (p->media_gen != p->ui_last_gen) {       /* new media: fit the window */
        p->ui_last_gen = p->media_gen;
        set_title(p);
        set_app_icon(p);
        fit_window(p);
        ui_invalidate(p, 1, 1);
    }

    if (p->pl_cur != p->ui_last_cur || p->playing != p->ui_last_playing ||
        p->pl_n != p->ui_last_n) {
        p->ui_last_cur = p->pl_cur;
        p->ui_last_playing = p->playing;
        p->ui_last_n = p->pl_n;
        set_title(p);
        set_app_icon(p);
        ui_invalidate(p, 0, 2);         /* prev / next enabled state */
    }

    if (p->playing) {
        int bar_shown = p->fullscreen ? p->bars_visible : !p->ctl_hidden;
        if (bar_shown) {
            double cur = (p->dragging == 1) ? p->drag_pos : ff_pos(p);
            char a[32], b[32], tt[64];
            ui_fmt_time(a, 32, cur);
            if (p->dur > 0) {
                ui_fmt_time(b, 32, p->dur);
                snprintf(tt, sizeof tt, "%s/%s", a, b);
            } else {
                snprintf(tt, sizeof tt, "%s", a);
            }
            int q = (p->dur > 0) ? (int)((cur / p->dur) * 2000.0) : 0;
            if (strcmp(tt, p->time_txt) != 0 || q != p->ui_last_q) {
                sys_strlcpy(p->time_txt, tt, sizeof p->time_txt);
                p->ui_last_q = q;
                ui_invalidate(p, 0, 2);
            }
        }
    }

    if (p->vol_show_until && p->vol_show_until <= now) {
        p->vol_show_until = 0;
        ui_invalidate(p, 0, 2);
    }

    if (p->lmb_down && glfwGetMouseButton(p->win, GLFW_MOUSE_BUTTON_LEFT) != GLFW_PRESS) {
        p->lmb_down = 0;
        p->lmb_sped_up = 0;
        p->speed_target = 1.0;
    }
    if (p->lmb_down && !p->lmb_sped_up && p->playing && !p->paused &&
        now - p->lmb_down_t >= 180) {
        p->lmb_sped_up = 1;
        p->speed_target = 2.0;
    }
    if (!p->playing || p->paused) {
        p->speed_target = 1.0;
        if (p->speed != 1.0)
            ff_set_speed(p, 1.0);
    } else if (fabs(p->speed - p->speed_target) > 1e-4) {
        double dt = p->speed_t ? (double)(now - p->speed_t) / 1000.0 : 0.016;
        if (dt > 0.1) dt = 0.1;
        double rate = (p->speed_target > p->speed) ? (1.0 / 0.35) : (1.0 / 0.30);
        double cur = p->speed;
        if (p->speed_target > cur) {
            cur += rate * dt;
            if (cur > p->speed_target) cur = p->speed_target;
        } else {
            cur -= rate * dt;
            if (cur < p->speed_target) cur = p->speed_target;
        }
        ff_set_speed(p, cur);
        ui_toast(p, "%.1fx", cur);
        p->toast_until = now + 250;
    } else if (p->lmb_sped_up && p->speed > 1.05) {
        ui_toast(p, "%.1fx", p->speed);
        p->toast_until = now + 250;
    }
    p->speed_t = now;

    if (p->toast[0] && now > p->toast_until) {
        p->toast[0] = 0;
        ui_invalidate(p, 0, 3);
    }

    if (p->playing && p->bars_visible && !p->menu_open && !p->dragging &&
        !p->open_busy && !p->buffering && !p->lmb_down) {
        uint64_t idle = now - p->last_input;
        int out_idle = !p->mouse_tracked && idle > 1200;
        int in_idle = p->mouse_tracked && (p->hover == HT_NONE || p->hover == HT_VIDEO) && idle > 2500;
        if (out_idle || in_idle) {
            p->bars_visible = 0;
            ui_invalidate(p, 1, 1);
        }
    }

    {   /* no cursor over a fullscreen picture */
        int hide = p->fullscreen && !p->bars_visible && !p->menu_open;
        if (hide != p->cursor_hidden) {
            glfwSetInputMode(p->win, GLFW_CURSOR, hide ? GLFW_CURSOR_HIDDEN : GLFW_CURSOR_NORMAL);
            p->cursor_hidden = hide;
        }
    }

    if (p->playing && p->sub_cur >= 0) {
        char sub[1024];
        ff_get_sub(p, sub, sizeof sub);
        if (strcmp(sub, p->ui_last_sub) != 0) {
            sys_strlcpy(p->ui_last_sub, sub, sizeof p->ui_last_sub);
            Rc cap, vid, bar;
            ui_layout(p, &cap, &vid, &bar);
            int band = S_(280);
            if (vid.bottom - vid.top > band) vid.top = vid.bottom - band;
            ui_invalidate_rect(p, &vid);
        }
    } else if (p->ui_last_sub[0]) {
        p->ui_last_sub[0] = 0;
        Rc cap, vid, bar;
        ui_layout(p, &cap, &vid, &bar);
        int band = S_(280);
        if (vid.bottom - vid.top > band) vid.top = vid.bottom - band;
        ui_invalidate_rect(p, &vid);
    }

    if (p->playing && !p->paused && now - p->last_db_save >= 300000)
        save_state_now(p);

    if (rep)
        ui_invalidate(p, 1, 0);
}

/* ---------------- borderless window drag & edge resize ---------------- */

static int g_drag_ox, g_drag_oy;
static int g_res_edge;
static int g_res_wx, g_res_wy, g_res_ww, g_res_wh;
static double g_res_sx, g_res_sy;
static GLFWcursor *g_cur_h, *g_cur_v, *g_cur_nwse, *g_cur_nesw;
static uint64_t g_last_click_t;
static int g_last_click_x, g_last_click_y, g_last_click_btn = -1;

static int edge_hit(const Player *p, int x, int y)
{
    int W, H, e, mask = 0;
    if (p->fullscreen || glfwGetWindowAttrib(p->win, GLFW_MAXIMIZED))
        return 0;
    glfwGetFramebufferSize(p->win, &W, &H);
    e = S_(L_EDGE);
    if (x < e) mask |= 1;
    else if (x >= W - e) mask |= 2;
    if (y < e) mask |= 4;
    else if (y >= H - e) mask |= 8;
    return mask;
}

static void update_resize_cursor(Player *p, int mask)
{
    GLFWcursor *cur = NULL;
    if (mask == (1 | 4) || mask == (2 | 8))
        cur = g_cur_nwse;
    else if (mask == (2 | 4) || mask == (1 | 8))
        cur = g_cur_nesw;
    else if (mask & (1 | 2))
        cur = g_cur_h;
    else if (mask & (4 | 8))
        cur = g_cur_v;
    glfwSetCursor(p->win, cur);
}

/* ---------------- events ---------------- */

static void update_scale(Player *p)
{
    int i, fb_w = 0, fb_h = 0, win_w = 0, win_h = 0;
    float xs = 1.0f, ys = 1.0f;
    glfwGetWindowContentScale(p->win, &xs, &ys);
    glfwGetFramebufferSize(p->win, &fb_w, &fb_h);
    glfwGetWindowSize(p->win, &win_w, &win_h);
    p->density = (win_w > 0 && fb_w > 0) ? (float)fb_w / (float)win_w : (xs > 0.5f ? xs : 1.0f);
    if (p->density < 0.5f)
        p->density = 1.0f;
    p->dpi = (int)(96.0f * (xs > 0.5f ? xs : 1.0f) + 0.5f);
    if (p->dpi < 96)
        p->dpi = 96;
    ui_init_fonts(p);
    for (i = 0; i < 2; i++) {
        free(p->ico_px[i]);
        p->ico_px[i] = NULL;
    }
    plat_icons(p);
    set_min_size(p);
    ui_invalidate_all(p);
}

static void end_drag(Player *p)
{
    if (p->dragging == 1 && !p->scrub_was_paused)
        ff_set_paused(p, 0);
    p->dragging = 0;
}

static void on_motion(Player *p, int x, int y, double wx_f, double wy_f)
{
    if (p->dragging == 3) {
        int wx, wy;
        glfwGetWindowPos(p->win, &wx, &wy);
        glfwSetWindowPos(p->win, wx + (int)floor(wx_f) - g_drag_ox,
                                 wy + (int)floor(wy_f) - g_drag_oy);
        return;
    }
    if (p->dragging == 4) {
        int wx, wy;
        glfwGetWindowPos(p->win, &wx, &wy);
        double sx = wx + wx_f, sy = wy + wy_f;
        int dx = (int)floor(sx - g_res_sx);
        int dy = (int)floor(sy - g_res_sy);
        int nx = g_res_wx, ny = g_res_wy, nw = g_res_ww, nh = g_res_wh;
        int minw = (int)(S_(L_MIN_W) / p->density + 0.5f);
        int minh = (int)((ui_cap_h(p) + S_(120)) / p->density + 0.5f);
        if (g_res_edge & 1) {
            nw = g_res_ww - dx;
            if (nw < minw) { dx = g_res_ww - minw; nw = minw; }
            nx = g_res_wx + dx;
        } else if (g_res_edge & 2) {
            nw = g_res_ww + dx;
            if (nw < minw) nw = minw;
        }
        if (g_res_edge & 4) {
            nh = g_res_wh - dy;
            if (nh < minh) { dy = g_res_wh - minh; nh = minh; }
            ny = g_res_wy + dy;
        } else if (g_res_edge & 8) {
            nh = g_res_wh + dy;
            if (nh < minh) nh = minh;
        }
        glfwSetWindowPos(p->win, nx, ny);
        glfwSetWindowSize(p->win, nw, nh);
        return;
    }
    if (p->menu_open) {
        int s = ui_menu_hit(p, x, y);
        if (s != p->menu_sel) {
            p->menu_sel = s;
            ui_invalidate_rect(p, &p->menu_rc);
        }
        return;
    }
    if (p->lmb_down && !p->lmb_sped_up && !p->dragging &&
        (abs(x - p->lmb_x0) > S_(5) || abs(y - p->lmb_y0) > S_(5))) {
        p->lmb_down = 0;
        p->lmb_dragged = 1;
        if (!p->fullscreen && !glfwGetWindowAttrib(p->win, GLFW_MAXIMIZED)) {
            p->dragging = 3;
            return;
        }
    }
    if (!p->dragging && x == p->last_mx && y == p->last_my)
        return;                         /* not a real move (e.g. relayout) */
    p->mouse_tracked = 1;
    p->last_mx = x;
    p->last_my = y;
    p->last_input = sys_ticks_ms();
    if (!p->bars_visible) {
        p->bars_visible = 1;
        ui_invalidate(p, 1, 1);
    }
    if (p->dragging == 1 && p->dur > 0) {
        p->drag_pos = ui_seek_frac(p, x) * p->dur;
        scrub_to_knob(p);
        ui_invalidate(p, 0, 2);
    } else if (p->dragging == 2) {
        set_volume(p, ui_vol_frac(p, y));
    } else {
        int em = edge_hit(p, x, y);
        int h = ui_hit(p, x, y);
        update_resize_cursor(p, em);
        if (h != p->hover) {
            p->hover = h;
            ui_invalidate(p, 0, 1);
        }
    }
}

static void on_button_down(Player *p, int button, int x, int y, double wx_f, double wy_f, int clicks)
{
    p->last_input = sys_ticks_ms();
    if (p->menu_open) {
        if (ui_menu_hit(p, x, y) < 0)
            menu_close(p);              /* click outside: just close */
        return;
    }
    if (button != GLFW_MOUSE_BUTTON_LEFT)
        return;

    int em = edge_hit(p, x, y);
    if (em) {
        int wx, wy;
        p->dragging = 4;
        g_res_edge = em;
        glfwGetWindowPos(p->win, &wx, &wy);
        glfwGetWindowSize(p->win, &g_res_ww, &g_res_wh);
        g_res_wx = wx;
        g_res_wy = wy;
        g_res_sx = wx + wx_f;
        g_res_sy = wy + wy_f;
        return;
    }

    int hit = ui_hit(p, x, y);
    if (!p->fullscreen && y < ui_cap_h(p) && hit == HT_NONE) {
        if (clicks >= 2) {
            toggle_maximize(p);
        } else if (!glfwGetWindowAttrib(p->win, GLFW_MAXIMIZED)) {
            p->dragging = 3;
            g_drag_ox = (int)floor(wx_f);
            g_drag_oy = (int)floor(wy_f);
        }
        return;
    }

    switch (hit) {
    case HT_SEEK:
        if (p->playing && p->dur > 0) {
            p->dragging = 1;
            p->scrub_was_paused = p->paused;
            ff_set_paused(p, 1);            /* silent while scrubbing */
            p->drag_pos = ui_seek_frac(p, x) * p->dur;
            p->scrub_sent = -1;
            scrub_to_knob(p);
            ui_invalidate(p, 0, 2);
        }
        break;
    case HT_VOL_TRACK:
        p->dragging = 2;
        set_volume(p, ui_vol_frac(p, y));
        break;
    case HT_VOL:
        toggle_mute(p);
        break;
    case HT_VIDEO:
        if (clicks >= 2) {
            p->lmb_down = 0;
            p->lmb_sped_up = 0;
            p->lmb_dragged = 0;
            p->speed_target = 1.0;
            if (p->lmb_click_toggled) {
                toggle_pause(p);
                p->lmb_click_toggled = 0;
            }
            toggle_fullscreen(p);
        } else {
            p->lmb_down = 1;
            p->lmb_sped_up = 0;
            p->lmb_dragged = 0;
            p->lmb_click_toggled = 0;
            p->lmb_down_t = sys_ticks_ms();
            p->lmb_x0 = x;
            p->lmb_y0 = y;
            g_drag_ox = (int)floor(wx_f);
            g_drag_oy = (int)floor(wy_f);
        }
        break;
    default:
        if (hit != HT_NONE && hit != HT_TIME) {
            p->hover_down = hit;
            ui_invalidate(p, 0, 1);
        }
        break;
    }
}

static void on_button_up(Player *p, int button, int x, int y)
{
    int hit;
    p->last_input = sys_ticks_ms();
    if (p->menu_open) {
        if (button == GLFW_MOUSE_BUTTON_LEFT)
            menu_activate(p, ui_menu_hit(p, x, y));
        return;
    }
    if (button == GLFW_MOUSE_BUTTON_RIGHT) {
        if (ui_hit(p, x, y) == HT_VIDEO)
            show_menu(p, x, y, 1);
        return;
    }
    if (button != GLFW_MOUSE_BUTTON_LEFT)
        return;
    int was_lmb = p->lmb_down;
    int was_sped = p->lmb_sped_up;
    int was_drag = p->lmb_dragged || (p->dragging == 3);
    p->lmb_down = 0;
    p->lmb_sped_up = 0;
    p->lmb_dragged = 0;
    p->speed_target = 1.0;
    hit = ui_hit(p, x, y);
    if (p->dragging) {
        int was = p->dragging;
        p->dragging = 0;
        if (was == 1) {
            ff_seek(p, p->drag_pos);        /* exact final position */
            if (!p->scrub_was_paused)
                ff_set_paused(p, 0);
        } else if (was == 2) {
            db_save_settings(p);
        }
        ui_invalidate(p, 0, 1);
    } else if (was_lmb && !was_sped && !was_drag && hit == HT_VIDEO) {
        if (p->playing) {
            toggle_pause(p);
            p->lmb_click_toggled = 1;
        }
    } else if (hit != HT_NONE && hit != HT_TIME && p->hover_down == hit) {
        switch (hit) {
        case HT_BAR_PREV: go_next(p, -1); break;
        case HT_BAR_PLAY: toggle_pause(p); break;
        case HT_BAR_STOP: do_stop(p); break;
        case HT_BAR_NEXT: go_next(p, 1); break;
        case HT_CC:       toggle_sub(p); break;
        case HT_LOOP:     toggle_loop(p); break;
        case HT_CAP_FULL: toggle_fullscreen(p); break;
        case HT_CAP_MIN:  glfwIconifyWindow(p->win); break;
        case HT_CAP_MAX:  toggle_maximize(p); break;
        case HT_CAP_CLOSE: p->want_quit = 1; break;
        case HT_CAP_MENU: {
            int mx, my;
            ui_menu_anchor(p, &mx, &my);
            show_menu(p, mx, my, 0);
            break;
        }
        default: break;
        }
    }
    p->hover_down = HT_NONE;
    ui_invalidate(p, 0, 1);
}

static void on_wheel(Player *p, float dy)
{
    int bar_shown = p->fullscreen ? p->bars_visible : !p->ctl_hidden;
    if (dy == 0.0f || p->menu_open)
        return;
    set_volume(p, p->volume + (dy > 0 ? 0.05 : -0.05));
    p->last_input = sys_ticks_ms();
    if (!p->bars_visible) {
        p->bars_visible = 1;                /* reveal the bar with the popup */
        bar_shown = !p->ctl_hidden;
        ui_invalidate(p, 1, 1);
    }
    if (bar_shown) {                        /* volume popup, 0.5 s after the last tick */
        p->vol_show_until = sys_ticks_ms() + 500;
        ui_invalidate(p, 0, 2);
    } else {                                /* controls hidden: small toast instead */
        ui_toast(p, "Volume %d%%", (int)(p->volume * 100.0 + 0.5));
        p->toast_until = sys_ticks_ms() + 700;
    }
}

static void on_key(Player *p, int key, int action, int mods)
{
    int fresh = (action == GLFW_PRESS);
    int ctrl = (mods & GLFW_MOD_CONTROL) != 0;
    int plain = !(mods & (GLFW_MOD_CONTROL | GLFW_MOD_ALT | GLFW_MOD_SUPER | GLFW_MOD_SHIFT));

    if (action != GLFW_PRESS && action != GLFW_REPEAT)
        return;

    p->last_input = sys_ticks_ms();
    if (p->menu_open) {
        if (key == GLFW_KEY_ESCAPE)
            menu_close(p);
        else if (key == GLFW_KEY_DOWN)
            menu_move(p, 1);
        else if (key == GLFW_KEY_UP)
            menu_move(p, -1);
        else if ((key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER) && fresh)
            menu_activate(p, p->menu_sel);
        return;
    }
    if (!p->bars_visible) {
        p->bars_visible = 1;
        ui_invalidate(p, 1, 1);
    }
    switch (key) {
    case GLFW_KEY_SPACE:
    case GLFW_KEY_K:
        if (fresh)
            toggle_pause(p);
        break;
    case GLFW_KEY_LEFT:  seek_rel(p, -5);  break;
    case GLFW_KEY_RIGHT: seek_rel(p, 5);   break;
    case GLFW_KEY_J:     seek_rel(p, -10); break;
    case GLFW_KEY_L:     seek_rel(p, 10);  break;
    case GLFW_KEY_UP:    set_volume(p, p->volume + 0.05); break;
    case GLFW_KEY_DOWN:  set_volume(p, p->volume - 0.05); break;
    case GLFW_KEY_M:     if (fresh) toggle_mute(p); break;
    case GLFW_KEY_F:
    case GLFW_KEY_F11:   if (fresh) toggle_fullscreen(p); break;
    case GLFW_KEY_S:     if (p->playing && !ctrl && fresh) do_save(p); break;
    case GLFW_KEY_O:     if (fresh) open_dialog(p); break;
    case GLFW_KEY_U:     if (ctrl && fresh) open_url_dialog(p); break;
    case GLFW_KEY_HOME:  ff_seek(p, 0); break;
    case GLFW_KEY_END:   ff_seek(p, p->dur - 0.05); break;
    case GLFW_KEY_ESCAPE:
        if (p->fullscreen)
            toggle_fullscreen(p);
        break;
    case GLFW_KEY_C:
        if (ctrl && p->playing && fresh)
            do_copy(p);
        else if (plain && p->playing && fresh)
            toggle_sub(p);
        break;
    case GLFW_KEY_COMMA:
    case GLFW_KEY_PERIOD:
        if (plain && p->playing)
            step_frame(p, key == GLFW_KEY_COMMA);
        break;
    default:
        if (key >= GLFW_KEY_0 && key <= GLFW_KEY_9 && p->dur > 0)
            ff_seek(p, p->dur * (double)(key - GLFW_KEY_0) / 10.0);
        break;
    }
}

/* ---------------- GLFW callbacks ---------------- */

static void cb_close(GLFWwindow *w) { (void)w; g_player.want_quit = 1; }
static void cb_fb_size(GLFWwindow *w, int width, int height) {
    (void)w; (void)width; (void)height;
    ui_invalidate_all(&g_player);
}
static void cb_scale(GLFWwindow *w, float xs, float ys) {
    (void)w; (void)xs; (void)ys;
    update_scale(&g_player);
}
static void cb_refresh(GLFWwindow *w) {
    (void)w;
    ui_invalidate_all(&g_player);
    ui_paint(&g_player);
}
static void cb_focus(GLFWwindow *w, int focused) {
    (void)w;
    g_player.last_input = sys_ticks_ms();
    if (focused) {
        if (!g_player.bars_visible) {
            g_player.bars_visible = 1;
            ui_invalidate(&g_player, 1, 1);
        }
    } else {
        end_drag(&g_player);
        g_player.mouse_tracked = 0;
    }
}
static void cb_cursor_enter(GLFWwindow *w, int entered) {
    (void)w;
    g_player.mouse_tracked = entered ? 1 : 0;
    g_player.last_input = sys_ticks_ms();
    if (entered) {
        if (!g_player.bars_visible) {
            g_player.bars_visible = 1;
            ui_invalidate(&g_player, 1, 1);
        }
    } else {
        g_player.last_mx = g_player.last_my = -1;
        if (g_player.hover) {
            g_player.hover = HT_NONE;
            g_player.hover_down = HT_NONE;
            ui_invalidate(&g_player, 0, 1);
        }
    }
}
static void cb_cursor_pos(GLFWwindow *w, double xpos, double ypos) {
    int x, y;
    (void)w;
    to_px(&g_player, (float)xpos, (float)ypos, &x, &y);
    on_motion(&g_player, x, y, xpos, ypos);
}
static void cb_mouse_button(GLFWwindow *w, int button, int action, int mods) {
    double xpos = 0, ypos = 0;
    int x, y;
    (void)mods;
    glfwGetCursorPos(w, &xpos, &ypos);
    to_px(&g_player, (float)xpos, (float)ypos, &x, &y);
    if (action == GLFW_PRESS) {
        uint64_t now = sys_ticks_ms();
        int clicks = 1;
        if (button == g_last_click_btn && now - g_last_click_t < 400 &&
            abs(x - g_last_click_x) <= S_(6) && abs(y - g_last_click_y) <= S_(6))
            clicks = 2;
        g_last_click_btn = button;
        g_last_click_t = now;
        g_last_click_x = x;
        g_last_click_y = y;
        on_button_down(&g_player, button, x, y, xpos, ypos, clicks);
    } else if (action == GLFW_RELEASE) {
        on_button_up(&g_player, button, x, y);
    }
}
static void cb_scroll(GLFWwindow *w, double xoff, double yoff) {
    (void)w; (void)xoff;
    on_wheel(&g_player, (float)yoff);
}
static void cb_key(GLFWwindow *w, int key, int scancode, int action, int mods) {
    (void)w; (void)scancode;
    on_key(&g_player, key, action, mods);
}
static void cb_drop(GLFWwindow *w, int count, const char **paths) {
    Player *p = &g_player;
    char (*list)[PATHLEN];
    int i;
    (void)w;
    if (count <= 0 || !paths)
        return;
    list = (char (*)[PATHLEN])calloc((size_t)count, PATHLEN);
    if (!list)
        return;
    for (i = 0; i < count; i++)
        sys_strlcpy(list[i], paths[i], PATHLEN);
    p->last_input = sys_ticks_ms();
    raise_window(p);
    open_list(p, list, count);
    free(list);
}

/* ---------------- entry ---------------- */

/* command-line arguments as absolute paths; returns the count (list is
 * calloc'ed, caller frees) */
static int is_uri_arg(const char *s)
{
    const char *c, *q;
    if (!s || !*s)
        return 0;
    if (strstr(s, "://") != NULL || plugin_can_open_uri(s))
        return 1;
    c = strchr(s, ':');
    if (c && (c - s) >= 2) {
        for (q = s; q < c; q++) {
            unsigned char ch = (unsigned char)*q;
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.'))
                return 0;
        }
        return 1;
    }
    return 0;
}

static int cmdline_files(int argc, char **argv, char (**out)[PATHLEN])
{
    int i, n = 0;
    char (*list)[PATHLEN] = NULL;
    *out = NULL;
    if (argc > 1)
        list = (char (*)[PATHLEN])calloc((size_t)argc, PATHLEN);
    if (!list)
        return 0;
    for (i = 1; i < argc; i++) {
        char *dst = list[n];
        if (is_uri_arg(argv[i])) {                   /* a URL / URI: leave it alone */
            sys_strlcpy(dst, argv[i], PATHLEN);
        } else {
#ifdef _WIN32
            if (!_fullpath(dst, argv[i], PATHLEN))
                sys_strlcpy(dst, argv[i], PATHLEN);
#else
            char *rp = realpath(argv[i], NULL);
            sys_strlcpy(dst, rp ? rp : argv[i], PATHLEN);
            free(rp);
#endif
        }
        n++;
    }
    *out = list;
    return n;
}

/* PurePlayer --write-icons DIR : the procedural icons as PNG (Linux desktop files) */
static int write_icons(const char *dir)
{
    static const char *names[2] = { "pure-video.png", "pure-music.png" };
    int i, rc = 0;
    for (i = 0; i < 2; i++) {
        uint32_t *px = (uint32_t *)calloc(256 * 256, 4);
        uint8_t *png = NULL;
        size_t n = 0;
        char path[PATHLEN];
        if (!px)
            return 1;
        ui_render_icon(i, 256, px);
        if (ff_png_from_bgra((const uint8_t *)px, 256, 256, 1024, 1, &png, &n) != 0) {
            rc = 1;
        } else {
            snprintf(path, sizeof path, "%s/%s", dir, names[i]);
            if (!sys_save_file(path, png, n))
                rc = 1;
        }
        free(png);
        free(px);
    }
    return rc;
}

int main(int argc, char **argv)
{
    Player *p = &g_player;
    char (*files)[PATHLEN] = NULL;
    int nfiles, w0, h0;
    GLFWwindow *win;

    if (argc >= 2 && strcmp(argv[1], "--version") == 0) {
        printf("%s %s\n", APP_TITLE, APP_VERSION);
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "--write-icons") == 0)
        return write_icons(argv[2]);

    p->ipc_lock = sys_mutex_create();
    p->open_lock = sys_mutex_create();
    nfiles = cmdline_files(argc, argv, &files);
    if (plat_single_instance(files, nfiles)) {      /* handed over: we are done */
        free(files);
        sys_mutex_destroy(p->ipc_lock);
        return 0;
    }

    if (!glfwInit()) {
        free(files);
        sys_mutex_destroy(p->ipc_lock);
        return 1;
    }

    av_log_set_level(AV_LOG_ERROR);
    avformat_network_init();
    ui_gfx_init();

    ff_init(p);
    p->volume = 1.0;
    p->sub_pref = -1;
    db_load_settings(p);
    p->bars_visible = 1;
    p->hover = HT_NONE;
    p->hover_down = HT_NONE;
    p->shown_slot = -1;
    p->pend_slot = -1;
    p->vs = p->as = -1;
    p->last_mx = p->last_my = -1;
    p->dpi = 96;
    p->density = 1.0f;
    sys_strlcpy(p->title, APP_TITLE, sizeof p->title);

    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 1);
    glfwWindowHint(GLFW_DOUBLEBUFFER, GLFW_TRUE);
    glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_TRUE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);

    win = glfwCreateWindow(800, 484, APP_TITLE, NULL, NULL);
    if (!win) {
        ff_shutdown(p);
        glfwTerminate();
        return 1;
    }
    p->win = win;
    glfwMakeContextCurrent(win);
    glfwSwapInterval(1);
    if (!glr_init()) {
        glfwDestroyWindow(win);
        ff_shutdown(p);
        glfwTerminate();
        return 1;
    }

    g_cur_h = glfwCreateStandardCursor(GLFW_HRESIZE_CURSOR);
    g_cur_v = glfwCreateStandardCursor(GLFW_VRESIZE_CURSOR);
    g_cur_nwse = glfwCreateStandardCursor(GLFW_RESIZE_NWSE_CURSOR);
    g_cur_nesw = glfwCreateStandardCursor(GLFW_RESIZE_NESW_CURSOR);

    glfwSetWindowCloseCallback(win, cb_close);
    glfwSetFramebufferSizeCallback(win, cb_fb_size);
    glfwSetWindowContentScaleCallback(win, cb_scale);
    glfwSetWindowRefreshCallback(win, cb_refresh);
    glfwSetWindowFocusCallback(win, cb_focus);
    glfwSetCursorEnterCallback(win, cb_cursor_enter);
    glfwSetCursorPosCallback(win, cb_cursor_pos);
    glfwSetMouseButtonCallback(win, cb_mouse_button);
    glfwSetScrollCallback(win, cb_scroll);
    glfwSetKeyCallback(win, cb_key);
    glfwSetDropCallback(win, cb_drop);

    update_scale(p);                                /* dpi, fonts, icons */
    w0 = S_(800);
    h0 = ui_cap_h(p) + S_(450);
    glfwSetWindowSize(win, (int)(w0 / p->density + 0.5f), (int)(h0 / p->density + 0.5f));
    plat_window_icon(p, 0);
    glfwShowWindow(win);
    ui_invalidate_all(p);

    if (nfiles > 0)
        open_list(p, files, nfiles);
    free(files);

    {
        uint64_t last_tick = 0;
        while (!p->want_quit && !glfwWindowShouldClose(win)) {
            glfwWaitEventsTimeout(0.01);
            ui_drain_ipc(p);
            if (sys_ticks_ms() - last_tick >= 10) {
                last_tick = sys_ticks_ms();
                on_timer(p);
            }
            ui_paint(p);
        }
    }

    glfwHideWindow(win);
    cancel_open_thread(p);
    save_state_now(p);
    ff_shutdown(p);
    close_active_stream(p);
    plugin_unload_all();
    sys_mutex_destroy(p->open_lock);
    ui_free_fonts(p);
    ui_gfx_free();
    glr_free();
    if (g_cur_h) glfwDestroyCursor(g_cur_h);
    if (g_cur_v) glfwDestroyCursor(g_cur_v);
    if (g_cur_nwse) glfwDestroyCursor(g_cur_nwse);
    if (g_cur_nesw) glfwDestroyCursor(g_cur_nesw);
    free(p->ico_px[0]);
    free(p->ico_px[1]);
    glfwDestroyWindow(win);
    plat_ipc_stop();
    free(p->ipc_list);
    sys_mutex_destroy(p->ipc_lock);
    glfwTerminate();
    return 0;
}
