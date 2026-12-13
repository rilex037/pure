/* plat.c - platform services: single-instance IPC, app icons, system font lookup,
 * native file open dialog, image clipboard.
 * Windows: named pipe + mutex, resource icons, GetOpenFileNameW, CF_DIB.
 * Linux:   unix socket + flock, procedural GLFW icons, zenity/kdialog, xclip/wl-copy.
 */
#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#endif
#include "player.h"
#ifdef _WIN32
#include <GLFW/glfw3native.h>
#include <commdlg.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#endif

/* ---------------- shared helpers ---------------- */

/* "a\0b\0\0" */
static char *pack_files(char (*files)[PATHLEN], int n, size_t *len)
{
    size_t tot = 1, pos = 0;
    int i;
    char *buf;
    for (i = 0; i < n; i++)
        tot += strlen(files[i]) + 1;
    buf = (char *)calloc(tot, 1);
    if (!buf)
        return NULL;
    for (i = 0; i < n; i++) {
        size_t l = strlen(files[i]);
        memcpy(buf + pos, files[i], l);
        pos += l + 1;
    }
    *len = tot;
    return buf;
}

/* hand a received list to the ui thread */
void plat_post_open(const char *data, size_t len)
{
    Player *p = &g_player;
    char *copy = (char *)calloc(len + 2, 1);
    if (!copy)
        return;
    memcpy(copy, data, len);
    if (p->ipc_lock)
        sys_mutex_lock(p->ipc_lock);
    free(p->ipc_list);
    p->ipc_list = copy;
    p->ipc_len = len;
    if (p->ipc_lock)
        sys_mutex_unlock(p->ipc_lock);
    glfwPostEmptyEvent();
}

#ifndef _WIN32
static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}
#endif

#define IPC_MAX (4u << 20)

static volatile int g_stop;
static SysThread *g_ipc_th;

/* ============================== Windows ============================== */
#ifdef _WIN32

#define PIPE_NAME L"\\\\.\\pipe\\PurePlayer.SingleInstance"

static HANDLE g_mutex, g_pipe;
static HICON g_hbig[2], g_hsmall[2];

static int ipc_thread(void *arg)
{
    (void)arg;
    for (;;) {
        BOOL ok = ConnectNamedPipe(g_pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (g_stop)
            break;
        if (ok) {
            size_t cap = 4096, len = 0;
            char *buf = (char *)malloc(cap);
            while (buf) {
                DWORD got = 0;
                if (len + 4096 > cap) {
                    char *nb;
                    if (cap > IPC_MAX)
                        break;
                    nb = (char *)realloc(buf, cap * 2);
                    if (!nb)
                        break;
                    buf = nb;
                    cap *= 2;
                }
                if (!ReadFile(g_pipe, buf + len, 4096, &got, NULL) || got == 0)
                    break;
                len += got;
            }
            if (buf && len > 0)
                plat_post_open(buf, len);
            free(buf);
        }
        DisconnectNamedPipe(g_pipe);
    }
    return 0;
}

int plat_single_instance(char (*files)[PATHLEN], int n)
{
    g_mutex = CreateMutexW(NULL, TRUE, L"Local\\PurePlayer.SingleInstance");
    if (g_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        int tries;
        size_t len = 0;
        char *buf = pack_files(files, n, &len);
        AllowSetForegroundWindow(ASFW_ANY);
        for (tries = 0; tries < 60 && buf; tries++) {   /* it may still start up */
            HANDLE h = CreateFileW(PIPE_NAME, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                if (n > 0)
                    WriteFile(h, buf, (DWORD)len, &wr, NULL);
                CloseHandle(h);
                break;
            }
            if (GetLastError() == ERROR_PIPE_BUSY)
                WaitNamedPipeW(PIPE_NAME, 500);
            else
                Sleep(100);
        }
        free(buf);
        return 1;
    }
    g_pipe = CreateNamedPipeW(PIPE_NAME, PIPE_ACCESS_INBOUND,
                              PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                              1, 0, 65536, 0, NULL);
    if (g_pipe != INVALID_HANDLE_VALUE)
        g_ipc_th = sys_thread_create(ipc_thread, NULL);
    return 0;
}

void plat_ipc_stop(void)
{
    if (g_ipc_th) {
        HANDLE h;
        g_stop = 1;
        h = CreateFileW(PIPE_NAME, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);                     /* wakes ConnectNamedPipe */
        sys_thread_join(g_ipc_th);
        g_ipc_th = NULL;
    }
    if (g_pipe && g_pipe != INVALID_HANDLE_VALUE)
        CloseHandle(g_pipe);
    if (g_mutex)
        CloseHandle(g_mutex);
}

static int w2u8(const wchar_t *w, char *out, int cap)
{
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL) > 0;
}

int plat_find_font(char *out, int cap)
{
    static const wchar_t *names[] = { L"\\Fonts\\segoeui.ttf", L"\\Fonts\\tahoma.ttf",
                                      L"\\Fonts\\arial.ttf" };
    wchar_t dir[MAX_PATH], full[MAX_PATH + 40];
    int i;
    if (!GetWindowsDirectoryW(dir, MAX_PATH))
        return 0;
    for (i = 0; i < 3; i++) {
        _snwprintf(full, MAX_PATH + 39, L"%s%s", dir, names[i]);
        full[MAX_PATH + 39] = 0;
        if (GetFileAttributesW(full) != INVALID_FILE_ATTRIBUTES && w2u8(full, out, cap))
            return 1;
    }
    return 0;
}

/* HICON -> straight-alpha BGRA, size in *sz */
static uint32_t *hicon_px(HICON ic, int *sz)
{
    ICONINFO ii;
    BITMAP bm;
    BITMAPINFO bi;
    uint32_t *px = NULL, *mk;
    HDC dc;
    int w, h, i, has = 0;

    if (!ic || !GetIconInfo(ic, &ii))
        return NULL;
    if (!ii.hbmColor || !GetObjectW(ii.hbmColor, sizeof bm, &bm)) {
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        return NULL;
    }
    w = bm.bmWidth;
    h = bm.bmHeight;
    ZeroMemory(&bi, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    px = (uint32_t *)calloc((size_t)w * h, 4);
    mk = (uint32_t *)calloc((size_t)w * h, 4);
    dc = GetDC(NULL);
    if (px && mk && dc) {
        GetDIBits(dc, ii.hbmColor, 0, (UINT)h, px, &bi, DIB_RGB_COLORS);
        for (i = 0; i < w * h; i++)
            if (px[i] >> 24) { has = 1; break; }
        if (!has && ii.hbmMask) {               /* old style icon: AND mask */
            GetDIBits(dc, ii.hbmMask, 0, (UINT)h, mk, &bi, DIB_RGB_COLORS);
            for (i = 0; i < w * h; i++)
                px[i] = (mk[i] & 0xFFFFFF) ? 0 : (px[i] | 0xFF000000u);
        }
    }
    if (dc)
        ReleaseDC(NULL, dc);
    free(mk);
    DeleteObject(ii.hbmColor);
    if (ii.hbmMask)
        DeleteObject(ii.hbmMask);
    *sz = (w == h) ? w : 0;
    if (*sz == 0) {
        free(px);
        return NULL;
    }
    return px;
}

void plat_icons(Player *p)
{
    HINSTANCE hi = GetModuleHandleW(NULL);
    int i, sz = (16 * p->dpi + 48) / 96;
    int bw = GetSystemMetrics(SM_CXICON), bh = GetSystemMetrics(SM_CYICON);
    for (i = 0; i < 2; i++) {
        int got = 0;
        int id = i ? IDI_MUSIC : IDI_VIDEO;
        g_hbig[i] = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(id), IMAGE_ICON, bw, bh,
                                      LR_DEFAULTCOLOR);
        g_hsmall[i] = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(id), IMAGE_ICON, sz, sz,
                                        LR_DEFAULTCOLOR);
        p->ico_px[i] = hicon_px(g_hsmall[i], &got);
        if (p->ico_px[i])
            p->ico_sz = got;
    }
    if (!p->ico_px[0] || !p->ico_px[1])         /* keep both the same size */
        p->ico_sz = p->ico_px[0] || p->ico_px[1] ? p->ico_sz : 0;
}

void plat_window_icon(Player *p, int music)
{
    HWND hwnd = p->win ? glfwGetWin32Window(p->win) : NULL;
    int i = music ? 1 : 0;
    if (!hwnd)
        return;
    if (g_hbig[i])
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_hbig[i]);
    if (g_hsmall[i])
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_hsmall[i]);
}

int plat_clip_image(Player *p, const uint8_t *bgra, int w, int h, int stride)
{
    HWND hwnd = p->win ? glfwGetWin32Window(p->win) : NULL;
    size_t sz = 40 + (size_t)w * h * 4;
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sz);
    uint8_t *base, *dst;
    BITMAPINFOHEADER *bh;
    int y, x;
    if (!hg)
        return -2;
    base = (uint8_t *)GlobalLock(hg);
    if (!base) {
        GlobalFree(hg);
        return -2;
    }
    bh = (BITMAPINFOHEADER *)base;
    bh->biSize = 40;
    bh->biWidth = w;
    bh->biHeight = h;            /* positive = bottom-up */
    bh->biPlanes = 1;
    bh->biBitCount = 32;
    bh->biCompression = BI_RGB;
    bh->biSizeImage = (DWORD)((size_t)w * h * 4);
    dst = base + 40;
    for (y = 0; y < h; y++) {
        const uint8_t *s = bgra + (size_t)(h - 1 - y) * stride;
        uint8_t *d = dst + (size_t)y * w * 4;
        for (x = 0; x < w; x++) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            d[3] = 0xFF;         /* opaque */
            d += 4;
            s += 4;
        }
    }
    GlobalUnlock(hg);
    if (!OpenClipboard(hwnd)) {
        GlobalFree(hg);
        return -3;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_DIB, hg)) {
        CloseClipboard();
        GlobalFree(hg);
        return -4;
    }
    CloseClipboard();
    return 0;
}

int plat_open_dialog(Player *p, char (*out)[PATHLEN], int max_files)
{
    wchar_t *wbuf = (wchar_t *)calloc(32768, sizeof(wchar_t));
    OPENFILENAMEW ofn;
    int count = 0;
    if (!wbuf)
        return 0;
    ZeroMemory(&ofn, sizeof ofn);
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = p->win ? glfwGetWin32Window(p->win) : NULL;
    ofn.lpstrFilter =
        L"Media files\0*.mp4;*.m4v;*.mkv;*.webm;*.avi;*.mov;*.flv;*.wmv;*.ts;*.mts;*.mpg;*.mpeg;*.3gp;*.ogv;*.m2ts;*.vob;*.mp3;*.flac;*.wav;*.m4a;*.aac;*.opus;*.ogg;*.wma\0"
        L"Video\0*.mp4;*.m4v;*.mkv;*.webm;*.avi;*.mov;*.flv;*.wmv;*.ts;*.mts;*.mpg;*.mpeg;*.3gp;*.ogv;*.m2ts;*.vob\0"
        L"Audio\0*.mp3;*.flac;*.wav;*.m4a;*.aac;*.opus;*.ogg;*.wma\0"
        L"All files\0*.*\0\0";
    ofn.lpstrFile = wbuf;
    ofn.nMaxFile = 32768;
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        wchar_t *dir = wbuf;
        wchar_t *next = dir + wcslen(dir) + 1;
        if (*next == 0) {
            if (count < max_files && w2u8(dir, out[count], PATHLEN))
                count++;
        } else {
            char dir_u8[PATHLEN];
            if (w2u8(dir, dir_u8, sizeof dir_u8)) {
                size_t dlen = strlen(dir_u8);
                int has_sep = (dlen > 0 && (dir_u8[dlen - 1] == '\\' || dir_u8[dlen - 1] == '/'));
                while (*next && count < max_files) {
                    char fn_u8[PATHLEN];
                    if (w2u8(next, fn_u8, sizeof fn_u8)) {
                        size_t flen = strlen(fn_u8);
                        size_t sep = has_sep ? 0 : 1;
                        if (dlen + sep + flen < PATHLEN) {
                            memcpy(out[count], dir_u8, dlen);
                            if (sep) out[count][dlen] = '\\';
                            memcpy(out[count] + dlen + sep, fn_u8, flen + 1);
                            count++;
                        }
                    }
                    next += wcslen(next) + 1;
                }
            }
        }
    }
    free(wbuf);
    return count;
}


typedef struct {
    HWND edit;
    int ok;
    int done;
    wchar_t buf[PATHLEN];
} UrlDlgState;

static LRESULT CALLBACK url_dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    UrlDlgState *st = (UrlDlgState *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        st = (UrlDlgState *)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
        break;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK && st) {
            GetWindowTextW(st->edit, st->buf, PATHLEN);
            st->ok = 1;
            st->done = 1;
            DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wp) == IDCANCEL && st) {
            st->ok = 0;
            st->done = 1;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        if (st) { st->ok = 0; st->done = 1; }
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int plat_url_dialog(Player *p, char *out, int cap)
{
    static int reg = 0;
    HINSTANCE hi = GetModuleHandleW(NULL);
    HWND owner = p->win ? glfwGetWin32Window(p->win) : NULL;
    UrlDlgState st;
    memset(&st, 0, sizeof st);
    if (!reg) {
        WNDCLASSW wc;
        ZeroMemory(&wc, sizeof wc);
        wc.lpfnWndProc = url_dlg_proc;
        wc.hInstance = hi;
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.lpszClassName = L"PurePlayerUrlDlg";
        RegisterClassW(&wc);
        reg = 1;
    }
    int w = 480, h = 132, x = 100, y = 100;
    RECT rc;
    if (owner && GetWindowRect(owner, &rc)) {
        x = rc.left + ((rc.right - rc.left) - w) / 2;
        y = rc.top + ((rc.bottom - rc.top) - h) / 2;
    }
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"PurePlayerUrlDlg", L"Open Stream URL",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU,
                               x, y, w, h, owner, NULL, hi, &st);
    if (!dlg)
        return 0;
    HFONT fnt = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HWND lbl = CreateWindowW(L"STATIC", L"Enter media or stream URL (http://, https://, rtsp://):",
                             WS_CHILD | WS_VISIBLE, 14, 12, w - 36, 18, dlg, NULL, hi, NULL);
    st.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                              WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                              14, 34, w - 36, 24, dlg, (HMENU)100, hi, NULL);
    HWND bok = CreateWindowW(L"BUTTON", L"Open",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                             w - 190, 68, 80, 26, dlg, (HMENU)IDOK, hi, NULL);
    HWND bcan = CreateWindowW(L"BUTTON", L"Cancel",
                              WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                              w - 102, 68, 80, 26, dlg, (HMENU)IDCANCEL, hi, NULL);
    SendMessageW(lbl, WM_SETFONT, (WPARAM)fnt, TRUE);
    SendMessageW(st.edit, WM_SETFONT, (WPARAM)fnt, TRUE);
    SendMessageW(bok, WM_SETFONT, (WPARAM)fnt, TRUE);
    SendMessageW(bcan, WM_SETFONT, (WPARAM)fnt, TRUE);

    if (OpenClipboard(dlg)) {
        HANDLE hcb = GetClipboardData(CF_UNICODETEXT);
        if (hcb) {
            const wchar_t *cb = (const wchar_t *)GlobalLock(hcb);
            if (cb && (wcsstr(cb, L"http://") == cb || wcsstr(cb, L"https://") == cb ||
                       wcsstr(cb, L"rtsp://") == cb || wcsstr(cb, L"rtmp://") == cb)) {
                SetWindowTextW(st.edit, cb);
                SendMessageW(st.edit, EM_SETSEL, 0, -1);
            }
            if (cb) GlobalUnlock(hcb);
        }
        CloseClipboard();
    }

    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetFocus(st.edit);

    MSG m;
    while (!st.done && GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN) {
            SendMessageW(dlg, WM_COMMAND, IDOK, 0);
            continue;
        }
        if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) {
            SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
            continue;
        }
        if (!IsDialogMessageW(dlg, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (st.ok && st.buf[0] && w2u8(st.buf, out, cap))
        return out[0] != 0;
    return 0;
}

/* ============================== Linux / other ============================== */
#else

static int g_lockfd = -1, g_srv = -1;
static char g_sock[256], g_lock[256];

static int sock_paths(void)
{
    const char *d = getenv("XDG_RUNTIME_DIR");
    if (!d || !*d)
        d = "/tmp";
    snprintf(g_sock, sizeof g_sock, "%s/pure-player-%u.sock", d, (unsigned)getuid());
    snprintf(g_lock, sizeof g_lock, "%s/pure-player-%u.lock", d, (unsigned)getuid());
    return strlen(g_sock) < sizeof(((struct sockaddr_un *)0)->sun_path);
}

static int sock_connect(void)
{
    struct sockaddr_un sa;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, g_sock, strlen(g_sock) + 1);   /* length checked in sock_paths */
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int ipc_thread(void *arg)
{
    (void)arg;
    while (!g_stop) {
        struct pollfd pf;
        int c;
        pf.fd = g_srv; pf.events = POLLIN; pf.revents = 0;
        if (poll(&pf, 1, 100) <= 0)
            continue;
        c = accept(g_srv, NULL, NULL);
        if (c < 0)
            continue;
        {
            size_t cap = 4096, len = 0;
            char *buf = (char *)malloc(cap);
            while (buf) {
                ssize_t got;
                struct pollfd cp;
                cp.fd = c; cp.events = POLLIN; cp.revents = 0;
                if (poll(&cp, 1, 1000) <= 0)
                    break;
                if (len + 4096 > cap) {
                    char *nb;
                    if (cap > IPC_MAX)
                        break;
                    nb = (char *)realloc(buf, cap * 2);
                    if (!nb)
                        break;
                    buf = nb;
                    cap *= 2;
                }
                got = read(c, buf + len, 4096);
                if (got <= 0)
                    break;
                len += (size_t)got;
            }
            if (buf && len > 0)
                plat_post_open(buf, len);
            free(buf);
        }
        close(c);
    }
    return 0;
}

int plat_single_instance(char (*files)[PATHLEN], int n)
{
    int have_paths = sock_paths();
    if (!have_paths)
        return 0;
    g_lockfd = open(g_lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (g_lockfd >= 0 && flock(g_lockfd, LOCK_EX | LOCK_NB) != 0) {
        /* another instance holds the lock: hand the files over */
        int tries;
        size_t len = 0;
        char *buf = pack_files(files, n, &len);
        for (tries = 0; tries < 60 && buf; tries++) {   /* it may still start up */
            int fd = sock_connect();
            if (fd >= 0) {
                size_t off = 0;
                while (n > 0 && off < len) {
                    ssize_t w = write(fd, buf + off, len - off);
                    if (w <= 0)
                        break;
                    off += (size_t)w;
                }
                close(fd);
                break;
            }
            sys_sleep_ms(100);
        }
        free(buf);
        return 1;
    }
    if (g_lockfd >= 0) {                                /* we are the instance */
        struct sockaddr_un sa;
        g_srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (g_srv >= 0) {
            memset(&sa, 0, sizeof sa);
            sa.sun_family = AF_UNIX;
            memcpy(sa.sun_path, g_sock, strlen(g_sock) + 1);   /* length checked in sock_paths */
            unlink(g_sock);
            if (bind(g_srv, (struct sockaddr *)&sa, sizeof sa) == 0 && listen(g_srv, 8) == 0) {
                g_ipc_th = sys_thread_create(ipc_thread, NULL);
            } else {
                close(g_srv);
                g_srv = -1;
            }
        }
    }
    return 0;
}

void plat_ipc_stop(void)
{
    if (g_ipc_th) {
        g_stop = 1;
        sys_thread_join(g_ipc_th);
        g_ipc_th = NULL;
    }
    if (g_srv >= 0) {
        close(g_srv);
        unlink(g_sock);
        g_srv = -1;
    }
    if (g_lockfd >= 0) {
        close(g_lockfd);
        g_lockfd = -1;
    }
}

int plat_find_font(char *out, int cap)
{
    static const char *fallback[] = {
        "/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    };
    char path[PATHLEN];
    FILE *f = popen("fc-match -f '%{file}' sans:regular 2>/dev/null", "r");
    size_t i;
    if (f) {
        size_t got = fread(path, 1, sizeof path - 1, f);
        pclose(f);
        path[got] = 0;
        if (got > 0 && file_exists(path) && (int)got < cap) {
            strcpy(out, path);
            return 1;
        }
    }
    for (i = 0; i < sizeof fallback / sizeof fallback[0]; i++)
        if (file_exists(fallback[i]) && (int)strlen(fallback[i]) < cap) {
            strcpy(out, fallback[i]);
            return 1;
        }
    return 0;
}

void plat_icons(Player *p)
{
    int i, sz = (16 * p->dpi + 48) / 96;
    for (i = 0; i < 2; i++) {
        p->ico_px[i] = (uint32_t *)calloc((size_t)sz * sz, 4);
        if (p->ico_px[i])
            ui_render_icon(i, sz, p->ico_px[i]);
    }
    p->ico_sz = (p->ico_px[0] && p->ico_px[1]) ? sz : 0;
}

void plat_window_icon(Player *p, int music)
{
    enum { N = 64 };
    uint32_t *px = (uint32_t *)calloc(N * N, 4);
    GLFWimage img;
    int i;
    if (!px || !p->win) {
        free(px);
        return;
    }
    ui_render_icon(music ? 1 : 0, N, px);
    /* ui_render_icon writes 0xAARRGGBB (BGRA bytes); GLFWimage expects RGBA bytes */
    for (i = 0; i < N * N; i++) {
        uint32_t c = px[i];
        uint32_t a = (c >> 24) & 255;
        uint32_t r = (c >> 16) & 255;
        uint32_t g = (c >> 8) & 255;
        uint32_t b = c & 255;
        px[i] = (a << 24) | (b << 16) | (g << 8) | r;
    }
    img.width = N;
    img.height = N;
    img.pixels = (unsigned char *)px;
    glfwSetWindowIcon(p->win, 1, &img);
    free(px);
}

int plat_clip_image(Player *p, const uint8_t *bgra, int w, int h, int stride)
{
    uint8_t *png = NULL;
    size_t n = 0;
    const char *cmd;
    FILE *f;
    int rc;
    (void)p;
    if (ff_png_from_bgra(bgra, w, h, stride, 0, &png, &n) != 0)
        return -3;
    cmd = getenv("WAYLAND_DISPLAY")
        ? "wl-copy -t image/png 2>/dev/null"
        : "xclip -selection clipboard -t image/png 2>/dev/null";
    f = popen(cmd, "w");
    if (!f) {
        free(png);
        return -4;
    }
    if (fwrite(png, 1, n, f) != n) {
        pclose(f);
        free(png);
        return -4;
    }
    rc = pclose(f);
    free(png);
    return (rc == 0) ? 0 : -4;
}

int plat_open_dialog(Player *p, char (*out)[PATHLEN], int max_files)
{
    static const char *cmds[] = {
        "zenity --file-selection --multiple --separator='\n' --title='Open Media' "
        "--file-filter='Media files | *.mp4 *.m4v *.mkv *.webm *.avi *.mov *.flv *.wmv *.ts *.mts *.mpg *.mpeg *.3gp *.ogv *.m2ts *.vob *.mp3 *.flac *.wav *.m4a *.aac *.opus *.ogg *.wma' "
        "--file-filter='All files | *' 2>/dev/null",
        "kdialog --getopenfilename . --multiple --separate-output 2>/dev/null"
    };
    int c, count = 0;
    (void)p;
    for (c = 0; c < 2 && count == 0; c++) {
        FILE *f = popen(cmds[c], "r");
        char line[PATHLEN];
        if (!f)
            continue;
        while (count < max_files && fgets(line, sizeof line, f)) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r'))
                line[--l] = 0;
            if (l > 0) {
                snprintf(out[count], PATHLEN, "%s", line);
                count++;
            }
        }
        pclose(f);
        if (count > 0)
            break;
    }
    return count;
}


int plat_url_dialog(Player *p, char *out, int cap)
{
    static const char *cmds[] = {
        "zenity --entry --title='Open Stream URL' --text='Enter media or stream URL:' 2>/dev/null",
        "kdialog --inputbox 'Enter media or stream URL:' '' --title 'Open Stream URL' 2>/dev/null"
    };
    int c;
    (void)p;
    for (c = 0; c < 2; c++) {
        FILE *f = popen(cmds[c], "r");
        if (!f)
            continue;
        if (fgets(out, cap, f)) {
            size_t l = strlen(out);
            while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r'))
                out[--l] = 0;
            pclose(f);
            if (l > 0)
                return 1;
        } else {
            pclose(f);
        }
    }
    return 0;
}

#endif
