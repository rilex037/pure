/* pure_plugin.h - Optional auto-loaded stream/source plugin ABI for PurePlayer
 * Plain C ABI so the core player is completely agnostic to any specific plugin. */
#ifndef PURE_PLUGIN_H
#define PURE_PLUGIN_H

#ifdef __cplusplus
extern "C" {
#endif

#define PURE_STREAM_PLUGIN_ABI 1

typedef struct PureStreamHandle PureStreamHandle;

typedef struct PureStreamPlugin {
    int abi_version;        /* must equal PURE_STREAM_PLUGIN_ABI */
    const char *name;       /* short plugin identifier, e.g. "torrent" */
    /* Returns 1 if this plugin handles the given URI or file path, 0 otherwise */
    int  (*can_open)(const char *uri);
    PureStreamHandle *(*open)(const char *uri, const char *cache_dir,
                              char *err_out, int err_cap);
    /* Returns: 0 = preparing/buffering, 1 = ready (fills stream_url_out & title_out), -1 = error */
    int  (*poll_ready)(PureStreamHandle *h,
                       char *stream_url_out, int url_cap,
                       char *title_out, int title_cap,
                       char *status_out, int status_cap,
                       int *pct_out);
    void (*close)(PureStreamHandle *h);
    void (*abort_wait)(PureStreamHandle *h); /* optional: wake blocked reads on seek */
} PureStreamPlugin;

typedef const PureStreamPlugin *(*PurePluginEntryFn)(void);

#ifdef __cplusplus
}
#endif
#endif /* PURE_PLUGIN_H */
