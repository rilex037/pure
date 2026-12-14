/* player.h - PurePlayer v2.1.0: native FFmpeg + GLFW + OpenGL + miniaudio (Windows, Linux)
 * Plain C. Zero SDL dependency.
 *
 * Engine (ff.c):        demux/video/audio threads, packet queues, frame slots,
 *                       miniaudio ring-buffer audio-master clock, seeking, PNG export,
 *                       clipboard copy, frame step back/forward.
 * Renderer (gl_render.c): GPU YUV420P -> RGB shader + dirty BGRA UI texture overlay.
 * UI core (ui_core.c):  GLFW window, input, hotkeys, menu, timer, playlist.
 * UI draw (ui_draw.c):  software chrome rasterizer, dark theme, vector icons, text.
 * Platform (plat.c):    single instance IPC, icons, font lookup, file dialog, clipboard.
 */
#ifndef PLAYER_H
#define PLAYER_H

#include <GLFW/glfw3.h>
#include <stdint.h>
#include <stddef.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/imgutils.h>

#include "compat_sys.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_TITLE    "Pure Player"
#define APP_VERSION  "2.1.0"
#define PATHLEN      2048           /* bytes, UTF-8 */

/* layout constants, 96-dpi pixels (scaled at runtime) */
enum { L_BAR_H = 44, L_CAP_H = 34, L_EDGE = 6, L_ICON = 14, L_MIN_W = 420 };

/* resource ids (assets/app.rc, Windows) */
#define IDI_VIDEO  1
#define IDI_MUSIC  2

/* colours: 0xAARRGGBB */
#define PX(r, g, b)  ((uint32_t)(0xFF000000u | ((uint32_t)(r) << 16) | \
                                 ((uint32_t)(g) << 8) | (uint32_t)(b)))
#define COL_VIDEO    PX(0, 0, 0)
#define COL_CAPTION  PX(0, 0, 0)
#define COL_TEXT     PX(238, 238, 236)
#define COL_DIM      PX(160, 160, 158)
#define COL_ACCENT   PX(53, 132, 228)

/* mouse hit ids */
enum {
    HT_NONE = 0,
    HT_CAP_FULL, HT_CAP_MENU, HT_CAP_MIN, HT_CAP_MAX, HT_CAP_CLOSE,
    HT_BAR_PREV, HT_BAR_PLAY, HT_BAR_STOP, HT_BAR_NEXT,
    HT_SEEK, HT_TIME, HT_CC, HT_LOOP, HT_VOL, HT_VOL_TRACK, HT_VIDEO
};

typedef struct { int left, top, right, bottom; } Rc;

/* ---------------- packet queue ---------------- */
typedef struct PktNode {
    AVPacket        pkt;        /* owns one reference */
    struct PktNode *next;
    int             serial;
} PktNode;

typedef struct {
    PktNode *first, *last;
    int      nb, serial;
    size_t   bytes;
} PktQ;

/* ---------------- decoded frame slots ---------------- */
typedef struct {
    AVFrame *yuv;       /* decoded YUV420P frame (for display & history) */
    AVFrame *bgra;      /* optional BGRA frame (for audio cover art or PNG export) */
    double   pts;       /* seconds */
    int      serial;
    int      state;     /* 0 = free, 1 = owned (fifo / shown),
                         * 2 = being filled by the video thread,
                         * 3 = the reserved "view" slot (history display) */
} Slot;

#define SLOT_MAX 8

/* frame history for stepping back: decoded YUV frames, newest at yh_head */
#define YH_MAX 48
#define SUB_MAX 16
#define SUB_Q   32
typedef struct { int stream_idx; char lang[16]; char title[64]; } SubTrack;
typedef struct { char text[512]; double start, end; } SubEnt;
typedef struct { AVFrame *f; double pts; } YEnt;

/* popup menu (drawn by ui_draw.c, driven by ui_core.c) */
#define MENU_MAX 24
enum { MI_CHECKED = 1, MI_DISABLED = 2, MI_SEP = 4 };
typedef struct { int id, flags; char label[40], accel[16]; } MenuItem;

/* ---------------- global player state ---------------- */
typedef struct Player {
    /* playlist */
    char   (*pl)[PATHLEN];
    int     pl_n, pl_cur, pl_cap;

    /* ffmpeg */
    AVFormatContext *fmt;
    int      vs, as;            /* stream indexes, -1 = none */
    AVCodecContext *vctx, *actx;
    AVStream *vst, *ast;
    struct SwsContext *sws_yuv; /* fallback converter if source != YUV420P */
    struct SwrContext *swr;
    int      vw, vh;            /* video size, 0 = audio only */
    AVFrame *cover;             /* BGRA cover art of an audio file, or NULL */

    /* threads */
    SysThread *th[3];           /* demux, video, audio */
    volatile int quit;

    /* sync / serial */
    int      serial_gen, cur_serial;
    volatile int seek_req;
    double   seek_target;
    volatile int seek_pending;  /* first frame of current seek not yet shown */
    volatile int eof;
    volatile int video_done, audio_done;
    double   dur;
    double   last_vpts;         /* video-thread only */

    /* audio master clock (miniaudio pull ring buffer) */
    int      has_audio;
    void    *ma_dev;            /* ma_device* */
    int      ma_init;
    SysMutex *audio_lock;
    uint8_t *ring;
    int      ring_cap;          /* bytes */
    int      ring_r, ring_w, ring_used;
    int      sample_rate;
    int      aq_max;            /* max bytes queued (~300 ms) */
    double   audio_base;
    volatile uint64_t frames_written;
    volatile uint64_t frames_played;
    volatile int audio_reset_pending;
    double   audio_target;
    int      audio_started;
    uint8_t *aubuf;             /* swresample output, audio thread only */
    int      aubuf_cap;
    double   aclk_est;
    uint64_t aclk_t;
    int      aclk_valid;

    /* no-audio fallback clock (perf counter) */
    double   sys_base;
    uint64_t sys_t0_ticks;
    uint64_t pc_freq;
    volatile int paused;
    volatile int clock_sys;
    double   pend_target;

    /* queues and slots (guarded by lock) */
    SysMutex *lock;
    PktQ     pqv, pqa;

    Slot     slot[SLOT_MAX];
    int      slot_n;
    int      fifo[SLOT_MAX];
    int      fifo_n, fifo_r;
    double  *kf;
    int      kf_n;
    YEnt     yh[YH_MAX];
    int      yh_cap, yh_n, yh_head;
    int      yh_pos;
    int      view_slot;
    int      shown_slot;

    /* ui state (ui thread only) */
    GLFWwindow *win;
    float    density;
    int      playing;
    int      loop_file;
    double   volume;            /* 0..1 */
    int      muted;
    int      fullscreen;
    int      want_quit;
    uint64_t last_input;
    uint64_t vol_show_until;
    int      bars_visible, mouse_tracked;
    int      hover, hover_down;
    int      dragging;          /* 0 none, 1 seek, 2 volume */
    double   drag_pos;
    int      pre_click_paused;
    int      dpi;
    int      ui_last_cur, ui_last_playing, ui_last_q;
    char     time_txt[64];
    int      time_w;
    char     toast[192];
    uint64_t toast_until;
    char     title[512];
    int      cursor_hidden;

    /* popup menu */
    int      menu_open, menu_sel;
    MenuItem menu[MENU_MAX];
    int      menu_n;
    Rc       menu_rc;

    void    *fnt_cap, *fnt_bar, *fnt_hint, *fnt_sub;

    /* video geometry / seek state */
    double   vdar, vfd;
    volatile int media_gen;
    volatile int seek_mode, pend_mode;
    int      pend_slot;
    volatile int stepped;

    int      ctl_hidden;
    int      scrub_was_paused;
    uint64_t last_scrub;
    double   scrub_sent;
    int      last_mx, last_my;
    int      ui_last_gen;
    int      ui_last_n;

    /* saved windowed geometry for fullscreen restore */
    int      win_x, win_y, win_w, win_h;

    /* IPC pending open list */
    SysMutex *ipc_lock;
    char    *ipc_list;
    size_t   ipc_len;

    /* embedded subtitles */
    SubTrack sub_tracks[SUB_MAX];
    int      sub_n;
    int      sub_cur;           /* -1 = off, 0..sub_n-1 = active track */
    int      sub_pref;          /* persistent CC preference (-1 = off) */
    char     cur_open_path[PATHLEN];
    char     media_title[512];
    uint64_t last_db_save;
    double   resume_pos;
    void    *stream_handle;
    const void *stream_api;

    /* non-blocking stream / plugin open */
    SysMutex  *open_lock;
    SysThread *open_th;
    volatile int open_busy;
    volatile int open_done;
    volatile int open_cancel;
    volatile int buffering;
    volatile int seek_abort;
    uint64_t     seek_wait_t0;
    int      open_rc;
    int      open_pct;
    char     open_status[256];
    char     open_err[256];
    char     open_path[PATHLEN];
    char     open_stream_title[512];
    int      ss;                /* active subtitle stream index, -1 = none */
    AVCodecContext *sctx;
    SubEnt   sub_q[SUB_Q];
    int      sub_q_n;
    char     ui_last_sub[1024];

    /* playback speed & WSOLA time-stretching */
    double   speed, speed_target;
    int      wsola_init, wsola_out_r, wsola_out_n;
    double   wsola_frac;
    int16_t  wsola_prev[512 * 2];
    int16_t  wsola_out[2048 * 2];
    int      lmb_down, lmb_sped_up, lmb_dragged, lmb_click_toggled;
    int      lmb_x0, lmb_y0;
    uint64_t lmb_down_t, speed_t;

    /* app icons, BGRA ico_sz x ico_sz: [0] video, [1] music */
    int      ico_sz;
    uint32_t *ico_px[2];
    int      ico_cur;
} Player;

extern Player g_player;

/* ---------------- ff.c ---------------- */
void   ff_init(Player *p);
int    ff_open(Player *p, const char *path_utf8);
void   ff_close(Player *p);
void   ff_shutdown(Player *p);
int    ff_seek(Player *p, double sec);
int    ff_scrub(Player *p, double sec);
double ff_clock(Player *p);
double ff_pos(Player *p);
void   ff_set_paused(Player *p, int pause);
void   ff_set_speed(Player *p, double spd);
void   ff_set_volume(Player *p);
int    ff_step_fwd(Player *p);
int    ff_step_back(Player *p);
int    ff_tick(Player *p);
int    ff_eop(Player *p);
int    ff_at_end(Player *p);
int    ff_save_frame_png(Player *p, char *out_name, int out_cap);
int    ff_copy_frame(Player *p);
int    ff_png_from_bgra(const uint8_t *bgra, int w, int h, int stride,
                        int keep_alpha, uint8_t **out, size_t *outsz);
void   ff_select_sub(Player *p, int idx);
void   ff_cycle_sub(Player *p);
void   ff_get_sub(Player *p, char *out, int cap);

/* ---------------- gl_render.c ---------------- */
int    glr_init(void);
void   glr_free(void);
void   glr_set_video_yuv(const AVFrame *yuv);
void   glr_set_cover_bgra(const uint8_t *bgra, int w, int h, int stride);
void   glr_clear_media(void);
void   glr_upload_ui(const uint32_t *bgra, int w, int h, int x, int y, int rw, int rh, int full);
void   glr_draw(int win_w, int win_h, const Rc *vid_rc, int show_video, int is_cover);

/* ---------------- ui_draw.c ---------------- */
void   ui_init_fonts(Player *p);
void   ui_free_fonts(Player *p);
void   ui_layout(const Player *p, Rc *cap, Rc *video, Rc *bar);
int    ui_cap_h(const Player *p);
int    ui_hit(Player *p, int x, int y);
void   ui_paint(Player *p);
void   ui_invalidate(Player *p, int video, int chrome);
void   ui_invalidate_all(Player *p);
void   ui_invalidate_rect(Player *p, const Rc *r);
void   ui_fmt_time(char *o, int cap, double s);
void   ui_gfx_init(void);
void   ui_gfx_free(void);
double ui_seek_frac(const Player *p, int x);
double ui_vol_frac(const Player *p, int y);
void   ui_menu_anchor(const Player *p, int *x, int *y);
void   ui_menu_place(Player *p, int x, int y, int right_align);
int    ui_menu_hit(const Player *p, int x, int y);
void   ui_render_icon(int music, int size, uint32_t *px);

/* ---------------- ui_core.c ---------------- */
void   ui_toast(Player *p, const char *fmt, ...);
void   ui_drain_ipc(Player *p);

/* ---------------- plat.c ---------------- */
int    plat_single_instance(char (*files)[PATHLEN], int n);
void   plat_ipc_stop(void);
int    plat_find_font(char *out, int cap);
void   plat_post_open(const char *list, size_t len);
void   plat_icons(Player *p);
void   plat_window_icon(Player *p, int music);
int    plat_clip_image(Player *p, const uint8_t *bgra, int w, int h, int stride);
int    plat_open_dialog(Player *p, char (*out)[PATHLEN], int max_files);
int    plat_url_dialog(Player *p, char *out, int cap);

/* ---------------- db.c ---------------- */
void   db_load_settings(Player *p);
double db_lookup_pos(const char *path);
void   db_save_settings(const Player *p);
void   db_save(const Player *p, const char *cur_path, double cur_pos, double cur_dur);

/* ---------------- plugin_loader.c ---------------- */
struct PureStreamPlugin;
const struct PureStreamPlugin *plugin_find_for_uri(const char *uri, char *cache_dir_out, int cache_cap);
int    plugin_can_open_uri(const char *uri);
void   plugin_unload_all(void);

#ifdef __cplusplus
}
#endif
#endif /* PLAYER_H */
