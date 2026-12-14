/* pure_torrent.cpp - Optional libtorrent-rasterbar magnet streaming plugin
 * Exposes PureTorrentPlugin ABI (src/pure_plugin.h) + 127.0.0.1 HTTP Range server. */
#include "../../src/pure_plugin.h"

#include <libtorrent/session.hpp>
#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/download_priority.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/write_resume_data.hpp>
#include <libtorrent/alert_types.hpp>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#define EXPORT_FN __declspec(dllexport)
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#define EXPORT_FN __attribute__((visibility("default")))
#endif

struct PureStreamHandle {
    std::unique_ptr<lt::session> ses;
    lt::torrent_handle th;
    std::string cache_dir;
    std::string hash_hex;
    std::string file_rel_path;
    std::string title;
    std::string http_url;
    int file_index = -1;
    int64_t file_size = 0;
    int piece_length = 0;
    int start_piece = 0;
    int end_piece = 0;

    sock_t listen_sock = BAD_SOCK;
    int port = 0;
    std::atomic<bool> stop{false};
    std::atomic<bool> meta_ready{false};
    std::atomic<int> active_clients{0};
    std::atomic<int> last_prio_piece{-1};
    std::atomic<uint64_t> wait_gen{0};
    std::atomic<int> waiting_piece{-1};
    std::thread srv_thread;
};

static void ensure_dir_rec(const std::string &path) {
    if (path.empty()) return;
    std::string cur;
    for (size_t i = 0; i < path.size(); i++) {
        char c = path[i];
        cur.push_back(c);
        if (c == '/' || c == '\\' || i + 1 == path.size()) {
#ifdef _WIN32
            if (cur.size() > 2 && cur.back() != ':')
                CreateDirectoryA(cur.c_str(), nullptr);
#else
            if (cur.size() > 1)
                mkdir(cur.c_str(), 0755);
#endif
        }
    }
}

static bool is_video_ext(const std::string &name) {
    auto dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot);
    for (char &c : ext) c = (char)std::tolower((unsigned char)c);
    static const char *exts[] = {
        ".mkv", ".mp4", ".avi", ".mov", ".webm", ".m4v", ".ts", ".m2ts", ".flv", ".wmv", ".mpg", ".mpeg"
    };
    for (const char *e : exts)
        if (ext == e) return true;
    return false;
}

static std::string fmt_bytes(int64_t b) {
    char buf[64];
    double v = (double)b;
    if (b >= (int64_t)1024 * 1024 * 1024)
        snprintf(buf, sizeof(buf), "%.2f GB", v / (1024.0 * 1024.0 * 1024.0));
    else if (b >= 1024 * 1024)
        snprintf(buf, sizeof(buf), "%.1f MB", v / (1024.0 * 1024.0));
    else if (b >= 1024)
        snprintf(buf, sizeof(buf), "%.0f KB", v / 1024.0);
    else
        snprintf(buf, sizeof(buf), "%lld B", (long long)b);
    return std::string(buf);
}

static FILE *open_file_utf8(const std::string &path, const char *mode) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    int mlen = MultiByteToWideChar(CP_UTF8, 0, mode, -1, nullptr, 0);
    if (wlen > 0 && mlen > 0) {
        std::vector<wchar_t> wpath((size_t)wlen), wmode((size_t)mlen);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
        MultiByteToWideChar(CP_UTF8, 0, mode, -1, wmode.data(), mlen);
        return _wfopen(wpath.data(), wmode.data());
    }
#endif
    return fopen(path.c_str(), mode);
}

static bool read_file_bytes(const std::string &path, std::vector<char> &out) {
    FILE *fp = open_file_utf8(path, "rb");
    if (!fp) return false;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 32 * 1024 * 1024) {
        fclose(fp);
        return false;
    }
    out.resize((size_t)sz);
    size_t got = fread(out.data(), 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) { out.clear(); return false; }
    return true;
}

static void write_file_bytes(const std::string &path, const char *data, size_t len) {
    FILE *fp = open_file_utf8(path, "wb");
    if (!fp) return;
    fwrite(data, 1, len, fp);
    fclose(fp);
}

static std::string to_hex(const char *bytes, size_t n) {
    static const char *hex = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
        unsigned char b = (unsigned char)bytes[i];
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0F]);
    }
    return out;
}

static FILE *open_rb_utf8(const std::string &path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen > 0) {
        std::vector<wchar_t> wpath((size_t)wlen);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
        return _wfopen(wpath.data(), L"rb");
    }
#endif
    return fopen(path.c_str(), "rb");
}

static std::string join_path(const std::string &a, const std::string &b) {
    if (a.empty()) return b;
    char sep =
#ifdef _WIN32
        '\\';
#else
        '/';
#endif
    std::string out = a;
    if (out.back() != '/' && out.back() != '\\')
        out.push_back(sep);
    for (char c : b)
        out.push_back((c == '/' || c == '\\') ? sep : c);
    return out;
}

static bool send_all(sock_t s, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = send(s, buf + off, (int)(len - off), 0);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

struct ClientGuard {
    std::atomic<int> &cnt;
    ~ClientGuard() { cnt.fetch_sub(1); }
};

static void handle_client(PureStreamHandle *h, sock_t cs) {
    ClientGuard guard{h->active_clients};
    uint64_t my_gen = h->wait_gen.load();
#ifdef _WIN32
    DWORD tv = 500;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
#else
    timeval tv{0, 500000};
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    char req[4096];
    int got = recv(cs, req, sizeof(req) - 1, 0);
    if (got <= 0) {
        sock_close(cs);
        return;
    }
    req[got] = 0;

    bool is_head = (strncmp(req, "HEAD ", 5) == 0);
    bool is_get  = (strncmp(req, "GET ", 4) == 0);
    if (!is_head && !is_get) {
        const char *r405 = "HTTP/1.1 405 Method Not Allowed\r\nConnection: close\r\n\r\n";
        send_all(cs, r405, strlen(r405));
        sock_close(cs);
        return;
    }

    int64_t r_start = 0;
    int64_t r_end = h->file_size - 1;
    bool has_range = false;

    const char *rng = strstr(req, "Range:");
    if (!rng) rng = strstr(req, "range:");
    if (rng) {
        const char *eq = strstr(rng, "bytes=");
        if (eq) {
            eq += 6;
            has_range = true;
            if (*eq == '-') {
                int64_t suffix = std::strtoll(eq + 1, nullptr, 10);
                if (suffix > 0 && suffix < h->file_size)
                    r_start = h->file_size - suffix;
            } else {
                char *endp = nullptr;
                r_start = std::strtoll(eq, &endp, 10);
                if (endp && *endp == '-' && std::isdigit((unsigned char)endp[1]))
                    r_end = std::strtoll(endp + 1, nullptr, 10);
            }
        }
    }

    if (r_start < 0) r_start = 0;
    if (r_end >= h->file_size) r_end = h->file_size - 1;
    if (r_start > r_end || h->file_size <= 0) {
        const char *r416 = "HTTP/1.1 416 Range Not Satisfiable\r\nConnection: close\r\n\r\n";
        send_all(cs, r416, strlen(r416));
        sock_close(cs);
        return;
    }

    int64_t content_len = r_end - r_start + 1;
    char hdr[512];
    if (has_range) {
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 206 Partial Content\r\n"
                 "Content-Type: application/octet-stream\r\n"
                 "Accept-Ranges: bytes\r\n"
                 "Content-Range: bytes %lld-%lld/%lld\r\n"
                 "Content-Length: %lld\r\n"
                 "Connection: close\r\n\r\n",
                 (long long)r_start, (long long)r_end, (long long)h->file_size,
                 (long long)content_len);
    } else {
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: application/octet-stream\r\n"
                 "Accept-Ranges: bytes\r\n"
                 "Content-Length: %lld\r\n"
                 "Connection: close\r\n\r\n",
                 (long long)content_len);
    }
    if (!send_all(cs, hdr, strlen(hdr)) || is_head) {
        sock_close(cs);
        return;
    }

    std::string full_path = join_path(h->cache_dir, h->file_rel_path);
    auto ti = h->th.torrent_file();
    if (!ti) {
        sock_close(cs);
        return;
    }

    const int BUF_SZ = 65536;
    std::vector<char> buf(BUF_SZ);
    int64_t cur = r_start;
    FILE *fp = nullptr;

    while (cur <= r_end && !h->stop.load()) {
        int want = (int)std::min<int64_t>(BUF_SZ, r_end - cur + 1);
        lt::peer_request pr = ti->map_file(h->file_index, cur, want);
        int piece = (int)pr.piece;
        int first_miss = -1;
        int scan_end = std::min(h->end_piece, piece + 32);
        for (int sp = piece; sp <= scan_end; sp++) {
            if (!h->th.have_piece(lt::piece_index_t(sp))) {
                first_miss = sp;
                break;
            }
        }
        if (first_miss >= 0) {
            int prev = h->last_prio_piece.load();
            if (prev != first_miss) {
                if (prev >= 0 && std::abs(first_miss - prev) > 4) {
                    int old_end = std::min(h->end_piece, prev + 8);
                    for (int op = prev; op <= old_end; op++)
                        h->th.piece_priority(lt::piece_index_t(op), lt::default_priority);
                    h->th.clear_piece_deadlines();
                }
                h->last_prio_piece.store(first_miss);
                int end_p = std::min(h->end_piece, first_miss + 8);
                for (int p = first_miss; p <= end_p; p++) {
                    h->th.piece_priority(lt::piece_index_t(p), lt::top_priority);
                    h->th.set_piece_deadline(lt::piece_index_t(p), (p - first_miss) * 500);
                }
            }
        }

        if (!h->th.have_piece(lt::piece_index_t(piece))) {
            h->waiting_piece.store(piece);
            while (!h->th.have_piece(lt::piece_index_t(piece)) &&
                   !h->stop.load() && h->wait_gen.load() == my_gen) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (h->waiting_piece.load() == piece)
                h->waiting_piece.store(-1);
        }
        if (h->stop.load() || h->wait_gen.load() != my_gen) break;

        if (!fp) {
            fp = open_rb_utf8(full_path);
            if (!fp) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
        }
#ifdef _WIN32
        _fseeki64(fp, cur, SEEK_SET);
#else
        fseeko(fp, (off_t)cur, SEEK_SET);
#endif
        int max_in_piece = h->piece_length - pr.start;
        int to_read = std::min(want, max_in_piece);
        size_t n = fread(buf.data(), 1, (size_t)to_read, fp);
        if (n == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (!send_all(cs, buf.data(), n))
            break;
        cur += (int64_t)n;
    }

    if (fp) fclose(fp);
    sock_close(cs);
}

static void server_loop(PureStreamHandle *h) {
    while (!h->stop.load() && h->listen_sock != BAD_SOCK) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(h->listen_sock, &rfds);
        timeval tv{0, 100000};
        int r = select((int)h->listen_sock + 1, &rfds, nullptr, nullptr, &tv);
        if (r > 0 && FD_ISSET(h->listen_sock, &rfds)) {
            sock_t cs = accept(h->listen_sock, nullptr, nullptr);
            if (cs != BAD_SOCK) {
                h->active_clients.fetch_add(1);
                std::thread(handle_client, h, cs).detach();
            }
        }
    }
}

static PureStreamHandle *tor_open(const char *magnet_uri, const char *cache_dir,
                                   char *err_out, int err_cap) {
    if (!magnet_uri || !*magnet_uri) {
        if (err_out && err_cap > 0) snprintf(err_out, (size_t)err_cap, "Empty magnet URI");
        return nullptr;
    }
#ifdef _WIN32
    static bool wsa_ok = false;
    if (!wsa_ok) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        wsa_ok = true;
    }
#endif
    auto *h = new PureStreamHandle();
    h->cache_dir = (cache_dir && *cache_dir) ? cache_dir : "./torrent_cache";
    ensure_dir_rec(h->cache_dir);

    lt::error_code ec;
    lt::add_torrent_params atp = lt::parse_magnet_uri(magnet_uri, ec);
    if (ec) {
        if (err_out && err_cap > 0)
            snprintf(err_out, (size_t)err_cap, "Invalid magnet URI: %s", ec.message().c_str());
        delete h;
        return nullptr;
    }
    auto ih = atp.info_hashes.get_best();
    h->hash_hex = to_hex(ih.data(), ih.size());

    std::string res_path = join_path(h->cache_dir, h->hash_hex + ".resume");
    std::string tor_path = join_path(h->cache_dir, h->hash_hex + ".torrent");
    std::vector<char> rbuf;
    if (read_file_bytes(res_path, rbuf)) {
        lt::error_code rec;
        lt::add_torrent_params ratp = lt::read_resume_data(rbuf, rec);
        if (!rec) {
            if (!ratp.ti) {
                std::vector<char> tbuf;
                if (read_file_bytes(tor_path, tbuf)) {
                    lt::error_code tec;
                    ratp.ti = std::make_shared<lt::torrent_info>(tbuf.data(), (int)tbuf.size(), tec);
                    if (tec) ratp.ti.reset();
                }
            }
            if (ratp.ti)
                atp = std::move(ratp);
        }
    } else {
        std::vector<char> tbuf;
        if (read_file_bytes(tor_path, tbuf)) {
            lt::error_code tec;
            auto ti = std::make_shared<lt::torrent_info>(tbuf.data(), (int)tbuf.size(), tec);
            if (!tec)
                atp.ti = ti;
        }
    }

    atp.save_path = h->cache_dir;
    atp.flags |= lt::torrent_flags::sequential_download;

    lt::settings_pack sp;
    sp.set_int(lt::settings_pack::alert_mask, lt::alert_category::storage);
    sp.set_bool(lt::settings_pack::enable_dht, true);
    sp.set_bool(lt::settings_pack::enable_upnp, false);
    sp.set_bool(lt::settings_pack::enable_natpmp, false);
    sp.set_bool(lt::settings_pack::enable_lsd, false);
    sp.set_int(lt::settings_pack::stop_tracker_timeout, 0);
    h->ses = std::make_unique<lt::session>(sp);
    h->th = h->ses->add_torrent(std::move(atp), ec);
    if (ec || !h->th.is_valid()) {
        if (err_out && err_cap > 0)
            snprintf(err_out, (size_t)err_cap, "Failed to add magnet");
        delete h;
        return nullptr;
    }

    sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == BAD_SOCK) {
        if (err_out && err_cap > 0) snprintf(err_out, (size_t)err_cap, "Socket failed");
        delete h;
        return nullptr;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(ls, (sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, 16) != 0) {
        sock_close(ls);
        if (err_out && err_cap > 0) snprintf(err_out, (size_t)err_cap, "Bind/listen failed");
        delete h;
        return nullptr;
    }
    socklen_t alen = sizeof(addr);
    getsockname(ls, (sockaddr *)&addr, &alen);
    h->listen_sock = ls;
    h->port = (int)ntohs(addr.sin_port);
    h->srv_thread = std::thread(server_loop, h);
    return h;
}

static int tor_poll_ready(PureStreamHandle *h,
                          char *http_url_out, int url_cap,
                          char *title_out, int title_cap,
                          char *status_out, int status_cap,
                          int *pct_out) {
    if (!h || !h->th.is_valid()) return -1;
    lt::torrent_status st = h->th.status();

    if (!st.has_metadata) {
        if (pct_out) *pct_out = 0;
        if (status_out && status_cap > 0) {
            if (st.num_peers > 0)
                snprintf(status_out, (size_t)status_cap,
                         "Fetching metadata (%d peers)...", st.num_peers);
            else
                snprintf(status_out, (size_t)status_cap,
                         "Connecting to peers...");
        }
        return 0;
    }

    if (!h->meta_ready.load()) {
        auto ti = h->th.torrent_file();
        if (!ti) return 0;
        const lt::file_storage &fs = ti->files();
        int best_vid = -1, best_any = -1;
        int64_t best_vid_sz = -1, best_any_sz = -1;

        for (int i = 0; i < fs.num_files(); i++) {
            int64_t sz = fs.file_size(lt::file_index_t(i));
            std::string nm = fs.file_name(lt::file_index_t(i)).to_string();
            if (sz > best_any_sz) { best_any_sz = sz; best_any = i; }
            if (is_video_ext(nm) && sz > best_vid_sz) { best_vid_sz = sz; best_vid = i; }
        }
        int chosen = (best_vid >= 0) ? best_vid : best_any;
        if (chosen < 0) return -1;

        std::vector<lt::download_priority_t> prios((size_t)fs.num_files(), lt::dont_download);
        prios[(size_t)chosen] = lt::top_priority;
        h->th.prioritize_files(prios);

        h->file_index = chosen;
        h->file_size = fs.file_size(lt::file_index_t(chosen));
        h->file_rel_path = fs.file_path(lt::file_index_t(chosen));
        h->title = fs.file_name(lt::file_index_t(chosen)).to_string();
        h->piece_length = ti->piece_length();
        h->start_piece = (int)ti->map_file(lt::file_index_t(chosen), 0, 1).piece;
        h->end_piece = (int)ti->map_file(lt::file_index_t(chosen),
                                         std::max<int64_t>(0, h->file_size - 1), 1).piece;

        /* Strictly buffer first chunk first (+ end piece for container cues) */
        h->th.piece_priority(lt::piece_index_t(h->start_piece), lt::top_priority);
        h->th.set_piece_deadline(lt::piece_index_t(h->start_piece), 0);
        if (h->end_piece > h->start_piece) {
            h->th.piece_priority(lt::piece_index_t(h->end_piece), lt::top_priority);
            h->th.set_piece_deadline(lt::piece_index_t(h->end_piece), 500);
        }
        if (h->start_piece + 1 < h->end_piece) {
            h->th.piece_priority(lt::piece_index_t(h->start_piece + 1), lt::top_priority);
            h->th.set_piece_deadline(lt::piece_index_t(h->start_piece + 1), 1000);
        }

        char ubuf[512];
        snprintf(ubuf, sizeof(ubuf), "http://127.0.0.1:%d/stream", h->port);
        h->http_url = ubuf;
        if (!h->hash_hex.empty()) {
            std::string tor_path = join_path(h->cache_dir, h->hash_hex + ".torrent");
            std::vector<char> existing;
            if (!read_file_bytes(tor_path, existing)) {
                lt::create_torrent ct(*ti);
                std::vector<char> out;
                lt::bencode(std::back_inserter(out), ct.generate());
                if (!out.empty())
                    write_file_bytes(tor_path, out.data(), out.size());
            }
        }
        h->meta_ready.store(true);
    }

    int64_t done = std::max(st.total_wanted_done, st.total_payload_download);
    if (done < 0) done = 0;
    if (h->file_size > 0 && done > h->file_size) done = h->file_size;
    double pct_f = (h->file_size > 0) ? (100.0 * (double)done / (double)h->file_size) : 0.0;
    int pct_i = (int)(pct_f + 0.5);
    if (pct_i < 0) pct_i = 0;
    if (pct_i > 100) pct_i = 100;

    if (st.state == lt::torrent_status::checking_files ||
        st.state == lt::torrent_status::checking_resume_data) {
        int cpct = (int)(st.progress * 100.0f + 0.5f);
        if (cpct < 0) cpct = 0;
        if (cpct > 100) cpct = 100;
        if (pct_out) *pct_out = cpct;
        if (status_out && status_cap > 0)
            snprintf(status_out, (size_t)status_cap,
                     "Checking cache %s (%d%%)...", h->title.c_str(), cpct);
        return 0;
    }

    if (!h->th.have_piece(lt::piece_index_t(h->start_piece))) {
        h->th.set_piece_deadline(lt::piece_index_t(h->start_piece), 0);
        if (pct_out) *pct_out = pct_i;
        if (status_out && status_cap > 0) {
            std::string ds = fmt_bytes(done);
            std::string ts = fmt_bytes(h->file_size);
            std::string rs = fmt_bytes(st.download_payload_rate);
            snprintf(status_out, (size_t)status_cap,
                     "Buffering %s  |  %s / %s (%.1f%%)  |  %s/s (%d peers)",
                     h->title.c_str(), ds.c_str(), ts.c_str(), pct_f,
                     rs.c_str(), st.num_peers);
        }
        return 0;
    }

    if (pct_out) *pct_out = pct_i;
    if (status_out && status_cap > 0) {
        std::string ds = fmt_bytes(done);
        std::string ts = fmt_bytes(h->file_size);
        std::string rs = fmt_bytes(st.download_payload_rate);
        snprintf(status_out, (size_t)status_cap,
                 "Buffering %s  |  %s / %s (%.1f%%)  |  %s/s (%d peers)",
                 h->title.c_str(), ds.c_str(), ts.c_str(), pct_f,
                 rs.c_str(), st.num_peers);
    }
    if (http_url_out && url_cap > 0)
        snprintf(http_url_out, (size_t)url_cap, "%s", h->http_url.c_str());
    if (title_out && title_cap > 0)
        snprintf(title_out, (size_t)title_cap, "%s", h->title.c_str());
    if (h->waiting_piece.load() >= 0)
        return 0;
    return 1;
}

static void tor_close(PureStreamHandle *h) {
    if (!h) return;
    h->stop.store(true);
    if (h->listen_sock != BAD_SOCK) {
        sock_close(h->listen_sock);
        h->listen_sock = BAD_SOCK;
    }
    if (h->srv_thread.joinable())
        h->srv_thread.join();
    while (h->active_clients.load() > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (h->ses && h->th.is_valid()) {
        if (!h->hash_hex.empty() && h->meta_ready.load()) {
            h->th.save_resume_data(lt::torrent_handle::save_info_dict);
            bool saved = false;
            for (int w = 0; w < 15 && !saved; w++) {
                std::vector<lt::alert *> alerts;
                h->ses->pop_alerts(&alerts);
                for (lt::alert *a : alerts) {
                    if (auto *rd = lt::alert_cast<lt::save_resume_data_alert>(a)) {
                        std::vector<char> buf = lt::write_resume_data_buf(rd->params);
                        if (!buf.empty())
                            write_file_bytes(join_path(h->cache_dir, h->hash_hex + ".resume"),
                                             buf.data(), buf.size());
                        saved = true;
                    } else if (lt::alert_cast<lt::save_resume_data_failed_alert>(a)) {
                        saved = true;
                    }
                }
                if (!saved)
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
        }
        h->ses->remove_torrent(h->th);
    }
    h->ses.reset();
    delete h;
}

static int tor_can_open(const char *uri) {
    return uri && strncmp(uri, "magnet:", 7) == 0;
}

static void tor_abort_wait(PureStreamHandle *h) {
    if (h) {
        h->wait_gen.fetch_add(1);
        h->waiting_piece.store(-1);
    }
}

static const PureStreamPlugin g_plugin = {
    PURE_STREAM_PLUGIN_ABI,
    "torrent",
    tor_can_open,
    tor_open,
    tor_poll_ready,
    tor_close,
    tor_abort_wait
};

extern "C" EXPORT_FN const PureStreamPlugin *pure_plugin_entry(void) {
    return &g_plugin;
}
