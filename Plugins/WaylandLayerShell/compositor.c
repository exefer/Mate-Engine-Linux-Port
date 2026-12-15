/*
 * Window, dock and cursor discovery through compositor IPC.
 *
 * Wayland does not let a client inspect other toplevels, so we ask the
 * compositor over its private socket: Hyprland, Sway (i3 IPC) and niri.
 * Snapshots are cached briefly because the C# side asks for many properties
 * per frame. Handles are opaque and stable while the compositor keeps the
 * window. See matelayer.h for the exported API.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <cjson/cJSON.h>

#include "matelayer.h"

#define EXPORT __attribute__((visibility("default")))
#define REFRESH_MS 50
#define CLASS_MAX 128

enum win_kind { WK_CLIENT = 1, WK_LAYER = 2, WK_VIRTUAL_DOCK = 3 };

typedef struct {
    int kind;
    uint64_t raw;
    int pid, x, y, w, h, flags;
    double order;
    char cls[CLASS_MAX];
    uint64_t handle;
} win_entry;

typedef struct {
    win_entry *items;
    int count, cap;
} win_list;

static struct {
    win_entry *items;
    int count, cap;
    uint64_t next_handle;
    int inited;
    int64_t last_refresh;
} G;

static int monitor_sitting;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int push_win(win_list *l, const win_entry *e)
{
    if (l->count == l->cap) {
        int cap = l->cap ? l->cap * 2 : 32;
        win_entry *items = realloc(l->items, (size_t)cap * sizeof(*items));
        if (!items) return 0;
        l->items = items;
        l->cap = cap;
    }
    l->items[l->count++] = *e;
    return 1;
}

static void move_list(win_list *src, win_list *dst)
{
    for (int i = 0; i < src->count; i++)
        if (!push_win(dst, &src->items[i])) break;
}

static void clear_list(win_list *l)
{
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

static uint64_t fnv1a(const char *s)
{
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ull;
    }
    return h;
}

static void copy_class(char *dst, const char *src)
{
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= CLASS_MAX) n = CLASS_MAX - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int connect_unix(const char *path)
{
    struct sockaddr_un addr;
    if (!path || !*path || strlen(path) >= sizeof(addr.sun_path)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int write_all(int fd, const void *data, size_t len)
{
    const char *p = data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_exact(int fd, void *data, size_t len)
{
    char *p = data;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Reads until EOF (for Hyprland) or up to and including the first newline
 * (for niri's line-delimited replies). Returns a NUL-terminated string. */
static char *read_reply(int fd, int stop_at_newline, size_t *out_size)
{
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (len + 1024 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        ssize_t n = recv(fd, buf + len, 1024, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (len > 0) break;         /* timeout with a complete reply */
            free(buf);
            return NULL;
        }
        if (n == 0) break;
        size_t old = len;
        len += (size_t)n;
        if (stop_at_newline) {
            char *nl = memchr(buf + old, '\n', (size_t)n);
            if (nl) { len = (size_t)(nl - buf); break; }
        }
    }
    buf[len] = '\0';
    if (out_size) *out_size = len;
    return buf;
}

static char *socket_request(const char *path, const char *request, int stop_at_newline)
{
    int fd = connect_unix(path);
    if (fd < 0) return NULL;
    char *reply = NULL;
    if (write_all(fd, request, strlen(request)) == 0)
        reply = read_reply(fd, stop_at_newline, NULL);
    close(fd);
    return reply;
}

static const cJSON *jget(const cJSON *o, const char *key)
{
    return cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, key) : NULL;
}

static const char *jstr(const cJSON *o, const char *key)
{
    const cJSON *v = jget(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int jbool(const cJSON *o, const char *key, int def)
{
    const cJSON *v = jget(o, key);
    if (cJSON_IsTrue(v)) return 1;
    if (cJSON_IsFalse(v)) return 0;
    return def;
}

static double jnum(const cJSON *o, const char *key, double def)
{
    const cJSON *v = jget(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static int jint(const cJSON *o, const char *key, int def)
{
    const cJSON *v = jget(o, key);
    return cJSON_IsNumber(v) ? (int)v->valuedouble : def;
}

static int jobj_vec2(const cJSON *o, const char *key, int *x, int *y)
{
    const cJSON *v = jget(o, key);
    if (!cJSON_IsArray(v) || cJSON_GetArraySize(v) < 2) return 0;
    const cJSON *a = cJSON_GetArrayItem(v, 0), *b = cJSON_GetArrayItem(v, 1);
    if (!cJSON_IsNumber(a) || !cJSON_IsNumber(b)) return 0;
    *x = (int)a->valuedouble;
    *y = (int)b->valuedouble;
    return 1;
}

static int jvec2(const cJSON *v, int *x, int *y)
{
    if (!cJSON_IsArray(v) || cJSON_GetArraySize(v) < 2) return 0;
    const cJSON *a = cJSON_GetArrayItem(v, 0), *b = cJSON_GetArrayItem(v, 1);
    if (!cJSON_IsNumber(a) || !cJSON_IsNumber(b)) return 0;
    *x = (int)a->valuedouble;
    *y = (int)b->valuedouble;
    return 1;
}

static void append_synthetic_docks(win_list *out)
{
    if (!monitor_sitting) return;
    int n = ml_monitor_count();
    for (int i = 0; i < n; i++) {
        int x, y, w, h;
        if (!ml_get_monitor(i, &x, &y, &w, &h) || w <= 0 || h <= 0) continue;
        char name[64] = {0};
        ml_monitor_name(i, name, sizeof name);
        win_entry e = {0};
        e.kind = WK_VIRTUAL_DOCK;
        e.raw = name[0] ? fnv1a(name) : (uint64_t)(0x4d41544500000000ull + (uint64_t)i);
        e.pid = 0;
        e.x = x;
        e.y = y + h - 2;
        e.w = w;
        e.h = 100;
        e.flags = ML_WIN_VISIBLE | ML_WIN_DOCK;
        copy_class(e.cls, "mateengine-dock");
        push_win(out, &e);
    }
}

static char *hypr_path(char *buf, size_t len)
{
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!sig || !*sig || !runtime || !*runtime) return NULL;
    int n = snprintf(buf, len, "%s/hypr/%s/.socket.sock", runtime, sig);
    return n > 0 && (size_t)n < len ? buf : NULL;
}

static char *hypr_request(const char *command)
{
    char path[512];
    if (!hypr_path(path, sizeof path)) return NULL;
    return socket_request(path, command, 0);
}

typedef struct {
    int id;
} hypr_mon;

static cJSON *parse_json(const char *text)
{
    if (!text) return NULL;
    return cJSON_Parse(text);
}

static int compare_order(const void *a, const void *b)
{
    const win_entry *wa = a, *wb = b;
    if (wa->order < wb->order) return -1;
    if (wa->order > wb->order) return 1;
    return 0;
}

static void collect_hyprland(win_list *out)
{
    win_list layers = {0}, tiled = {0}, floating = {0};

    /* Layers first (bottom of the stacking order). Real docks and panels have
     * geometry in j/layers; ignore entries at the very top edge. */
    char *text = hypr_request("j/layers");
    cJSON *root = parse_json(text);
    free(text);
    if (cJSON_IsObject(root)) {
        const cJSON *mon;
        cJSON_ArrayForEach(mon, root) {
            const cJSON *levels = jget(mon, "levels");
            if (!cJSON_IsObject(levels)) continue;
            const cJSON *level;
            cJSON_ArrayForEach(level, levels) {
                int lv = atoi(level->string ? level->string : "");
                if (lv != 1 && lv != 2) continue;
                const cJSON *layer;
                cJSON_ArrayForEach(layer, level) {
                    int x, y, w, h, pid;
                    const char *addr = jstr(layer, "address");
                    const char *ns = jstr(layer, "namespace");
                    if (!addr || !ns) continue;
                    x = jint(layer, "x", 0); y = jint(layer, "y", 0);
                    w = jint(layer, "w", 0); h = jint(layer, "h", 0);
                    pid = jint(layer, "pid", 0);
                    if (w <= 0 || h <= 0 || y == 0) continue;
                    win_entry e = {0};
                    e.kind = WK_LAYER;
                    e.raw = strtoull(addr, NULL, 16);
                    e.pid = pid; e.x = x; e.y = y; e.w = w; e.h = h;
                    e.flags = ML_WIN_VISIBLE | ML_WIN_DOCK;
                    copy_class(e.cls, ns);
                    push_win(&layers, &e);
                }
            }
        }
    }
    cJSON_Delete(root);

    append_synthetic_docks(out);
    move_list(&layers, out);

    /* Active workspaces per monitor, so hidden-workspace clients are skipped. */
    int active[64], n_active = 0;
    text = hypr_request("j/monitors");
    root = parse_json(text);
    free(text);
    if (cJSON_IsArray(root)) {
        const cJSON *mon;
        cJSON_ArrayForEach(mon, root) {
            const cJSON *ws = jget(mon, "activeWorkspace");
            if (cJSON_IsNumber(jget(ws, "id")) && n_active < 64)
                active[n_active++] = jint(ws, "id", 0);
        }
    }
    cJSON_Delete(root);

    text = hypr_request("j/clients");
    root = parse_json(text);
    free(text);
    if (cJSON_IsArray(root)) {
        const cJSON *client;
        cJSON_ArrayForEach(client, root) {
            const char *addr = jstr(client, "address");
            int x, y, w, h;
            if (!addr || jbool(client, "hidden", 0)) continue;
            if (!jobj_vec2(client, "at", &x, &y) || !jobj_vec2(client, "size", &w, &h)) continue;
            if (w <= 0 || h <= 0) continue;
            const cJSON *ws = jget(client, "workspace");
            int wsid = jint(ws, "id", 0);
            int pinned = jbool(client, "pinned", 0);
            if (n_active > 0 && !pinned) {
                int found = 0;
                for (int i = 0; i < n_active; i++)
                    if (active[i] == wsid) { found = 1; break; }
                if (!found) continue;
            }
            win_entry e = {0};
            e.kind = WK_CLIENT;
            e.raw = strtoull(addr, NULL, 16);
            e.pid = jint(client, "pid", -1);
            e.x = x; e.y = y; e.w = w; e.h = h;
            e.flags = ML_WIN_VISIBLE;
            int fs = jint(client, "fullscreen", 0);
            if (fs == 2) e.flags |= ML_WIN_FULLSCREEN;
            else if (fs == 1) e.flags |= ML_WIN_MAXIMIZED;
            const char *cls = jstr(client, "initialClass");
            if (!cls || !*cls) cls = jstr(client, "class");
            copy_class(e.cls, cls ? cls : "");
            e.order = -jnum(client, "focusHistoryID", 0);
            push_win(jbool(client, "floating", 0) ? &floating : &tiled, &e);
        }
    }
    cJSON_Delete(root);

    if (floating.count > 1)
        qsort(floating.items, (size_t)floating.count, sizeof(*floating.items), compare_order);
    move_list(&tiled, out);
    move_list(&floating, out);
    clear_list(&layers);
    clear_list(&tiled);
    clear_list(&floating);
}

struct sway_ctx {
    win_list tiled, floating;
};

static void sway_walk(const cJSON *node, int parent_visible, int in_floating, struct sway_ctx *ctx)
{
    if (!cJSON_IsObject(node)) return;

    int visible = parent_visible;
    const cJSON *vis = jget(node, "visible");
    if (cJSON_IsFalse(vis)) visible = 0;
    if (!visible) return;

    const char *type = jstr(node, "type");
    if (type && !strcmp(type, "floating_con")) in_floating = 1;

    const cJSON *pidv = jget(node, "pid");
    const cJSON *rect = jget(node, "rect");
    if (cJSON_IsNumber(pidv) && pidv->valuedouble > 0 && cJSON_IsObject(rect)) {
        int x = jint(rect, "x", 0), y = jint(rect, "y", 0);
        int w = jint(rect, "width", 0), h = jint(rect, "height", 0);
        if (w > 0 && h > 0) {
            win_entry e = {0};
            e.kind = WK_CLIENT;
            double id = jnum(node, "id", 0);
            e.raw = id > 0 ? (uint64_t)id : fnv1a(jstr(node, "name") ? jstr(node, "name") : "");
            e.pid = (int)pidv->valuedouble;
            e.x = x; e.y = y; e.w = w; e.h = h;
            e.flags = ML_WIN_VISIBLE;
            if (jint(node, "fullscreen_mode", 0) > 0) e.flags |= ML_WIN_FULLSCREEN;
            const char *cls = jstr(node, "app_id");
            if (!cls || !*cls) cls = jstr(jget(node, "window_properties"), "class");
            copy_class(e.cls, cls ? cls : "");
            e.order = id;
            push_win(in_floating ? &ctx->floating : &ctx->tiled, &e);
        }
    }

    const cJSON *nodes = jget(node, "nodes");
    if (cJSON_IsArray(nodes)) {
        const cJSON *child;
        cJSON_ArrayForEach(child, nodes) sway_walk(child, visible, in_floating, ctx);
    }
    const cJSON *fl = jget(node, "floating_nodes");
    if (cJSON_IsArray(fl)) {
        const cJSON *child;
        cJSON_ArrayForEach(child, fl) sway_walk(child, visible, 1, ctx);
    }
}

static void collect_sway(win_list *out)
{
    const char *path = getenv("SWAYSOCK");
    if (!path || !*path) return;
    int fd = connect_unix(path);
    if (fd < 0) return;

    struct __attribute__((packed)) {
        char magic[6];
        uint32_t len;
        uint32_t type;
    } hdr = { { 'i', '3', '-', 'i', 'p', 'c' }, 0, 4 };  /* GET_TREE */
    if (write_all(fd, &hdr, sizeof hdr) < 0 ||
        read_exact(fd, &hdr, sizeof hdr) < 0 ||
        memcmp(hdr.magic, "i3-ipc", 6) != 0 || hdr.len > 32u * 1024u * 1024u) {
        close(fd);
        return;
    }
    char *text = malloc((size_t)hdr.len + 1);
    if (!text) { close(fd); return; }
    if (read_exact(fd, text, hdr.len) < 0) {
        free(text); close(fd); return;
    }
    close(fd);
    text[hdr.len] = '\0';

    cJSON *root = parse_json(text);
    free(text);
    if (!cJSON_IsObject(root)) { cJSON_Delete(root); return; }

    append_synthetic_docks(out);
    struct sway_ctx ctx = {0};
    sway_walk(root, 1, 0, &ctx);
    cJSON_Delete(root);
    if (ctx.floating.count > 1)
        qsort(ctx.floating.items, (size_t)ctx.floating.count, sizeof(*ctx.floating.items), compare_order);
    move_list(&ctx.tiled, out);
    move_list(&ctx.floating, out);
    clear_list(&ctx.tiled);
    clear_list(&ctx.floating);
}

struct niri_output {
    char name[64];
    int x, y, w, h;
};

struct niri_workspace {
    double id;
    int x, y, w, h;
    int valid;
};

static char *niri_line(int fd, const char *request)
{
    char line[128];
    snprintf(line, sizeof line, "\"%s\"\n", request);
    if (write_all(fd, line, strlen(line)) < 0) return NULL;
    return read_reply(fd, 1, NULL);
}

static cJSON *niri_ok(const char *text, const char *key)
{
    cJSON *root = parse_json(text);
    if (!root) return NULL;
    const cJSON *ok = jget(root, "Ok");
    const cJSON *val = jget(ok, key);
    if (!val) { cJSON_Delete(root); return NULL; }
    return root;
}

static void collect_niri(win_list *out)
{
    const char *path = getenv("NIRI_SOCKET");
    if (!path || !*path) return;
    int fd = connect_unix(path);
    if (fd < 0) return;

    struct niri_output outputs[16];
    int n_outputs = 0;
    char *text = niri_line(fd, "Outputs");
    cJSON *root = niri_ok(text, "Outputs");
    free(text);
    if (root) {
        const cJSON *outs = jget(jget(root, "Ok"), "Outputs");
        const cJSON *o;
        cJSON_ArrayForEach(o, outs) {
            if (n_outputs >= 16) break;
            const char *name = jstr(o, "name");
            if (!name) name = o->string;
            const cJSON *logical = jget(o, "logical");
            int w = jint(logical, "width", 0), h = jint(logical, "height", 0);
            if (!name || w <= 0 || h <= 0) continue;
            struct niri_output *no = &outputs[n_outputs++];
            snprintf(no->name, sizeof no->name, "%s", name);
            no->x = jint(logical, "x", 0);
            no->y = jint(logical, "y", 0);
            no->w = w; no->h = h;
        }
        cJSON_Delete(root);
    }

    struct niri_workspace workspaces[64];
    int n_ws = 0;
    text = niri_line(fd, "Workspaces");
    root = niri_ok(text, "Workspaces");
    free(text);
    if (root) {
        const cJSON *list = jget(jget(root, "Ok"), "Workspaces");
        const cJSON *w;
        cJSON_ArrayForEach(w, list) {
            if (n_ws >= 64) break;
            if (!jbool(w, "is_active", 0)) continue;
            struct niri_workspace *nw = &workspaces[n_ws];
            memset(nw, 0, sizeof *nw);
            nw->id = jnum(w, "id", -1);
            const char *on = jstr(w, "output");
            for (int i = 0; on && i < n_outputs; i++) {
                if (strcmp(outputs[i].name, on)) continue;
                nw->x = outputs[i].x; nw->y = outputs[i].y;
                nw->w = outputs[i].w; nw->h = outputs[i].h;
                nw->valid = 1;
                break;
            }
            n_ws++;
        }
        cJSON_Delete(root);
    }

    append_synthetic_docks(out);

    win_list tiled = {0}, floating = {0};
    text = niri_line(fd, "Windows");
    root = niri_ok(text, "Windows");
    free(text);
    if (root) {
        const cJSON *list = jget(jget(root, "Ok"), "Windows");
        const cJSON *w;
        cJSON_ArrayForEach(w, list) {
            const cJSON *layout = jget(w, "layout");
            const cJSON *pos = jget(layout, "tile_pos_in_workspace_view");
            const struct niri_workspace *ws = NULL;
            double wsid = jnum(w, "workspace_id", -1);
            for (int i = 0; i < n_ws; i++)
                if (workspaces[i].valid && workspaces[i].id == wsid) { ws = &workspaces[i]; break; }
            if (!ws) continue;
            int px, py, sx = 0, sy = 0, ww, wh;
            if (!jvec2(pos, &px, &py)) continue;
            jobj_vec2(layout, "window_offset_in_tile", &sx, &sy);
            if (!jobj_vec2(layout, "window_size", &ww, &wh) || ww <= 0 || wh <= 0) continue;
            win_entry e = {0};
            e.kind = WK_CLIENT;
            e.raw = (uint64_t)jnum(w, "id", 0);
            e.pid = jint(w, "pid", -1);
            e.x = ws->x + px + sx;
            e.y = ws->y + py + sy;
            e.w = ww; e.h = wh;
            e.flags = ML_WIN_VISIBLE;
            if (ww >= ws->w && wh >= ws->h) e.flags |= ML_WIN_FULLSCREEN;
            const char *app = jstr(w, "app_id");
            copy_class(e.cls, app ? app : "");
            const cJSON *ft = jget(w, "focus_timestamp");
            e.order = jnum(ft, "secs", 0) * 1e9 + jnum(ft, "nanos", 0);
            push_win(jbool(w, "is_floating", 0) ? &floating : &tiled, &e);
        }
        cJSON_Delete(root);
    }
    close(fd);

    if (floating.count > 1)
        qsort(floating.items, (size_t)floating.count, sizeof(*floating.items), compare_order);
    move_list(&tiled, out);
    move_list(&floating, out);
    clear_list(&tiled);
    clear_list(&floating);
}

static void refresh_snapshot(void)
{
    win_list fresh = {0};
    const char *niri = getenv("NIRI_SOCKET");
    const char *sway = getenv("SWAYSOCK");
    const char *hypr = getenv("HYPRLAND_INSTANCE_SIGNATURE");

    if (sway && *sway) collect_sway(&fresh);
    else if (hypr && *hypr) collect_hyprland(&fresh);
    else if (niri && *niri) collect_niri(&fresh);

    for (int i = 0; i < fresh.count; i++) {
        win_entry *e = &fresh.items[i];
        uint64_t handle = 0;
        for (int j = 0; j < G.count; j++) {
            if (G.items[j].kind == e->kind && G.items[j].raw == e->raw) {
                handle = G.items[j].handle;
                break;
            }
        }
        if (!handle) {
            if (!G.next_handle) G.next_handle = 1000;
            handle = G.next_handle++;
        }
        e->handle = handle;
    }

    free(G.items);
    G.items = fresh.items;
    G.count = fresh.count;
    G.cap = fresh.cap;
    G.inited = 1;
    G.last_refresh = now_ms();
}

static void refresh_if_stale(void)
{
    int64_t now = now_ms();
    if (!G.inited || now - G.last_refresh >= REFRESH_MS) refresh_snapshot();
}

static win_entry *find_handle(int64_t handle)
{
    refresh_if_stale();
    for (int i = 0; i < G.count; i++)
        if (G.items[i].handle == (uint64_t)handle) return &G.items[i];
    return NULL;
}

EXPORT int ml_window_count(void)
{
    refresh_if_stale();
    return G.count;
}

EXPORT int ml_window_list(int64_t *handles, int max)
{
    refresh_if_stale();
    int n = G.count < max ? G.count : max;
    for (int i = 0; i < n; i++) handles[i] = (int64_t)G.items[i].handle;
    return n;
}

EXPORT int ml_window_info(int64_t handle, int *pid, int *x, int *y, int *w, int *h, int *flags)
{
    win_entry *e = find_handle(handle);
    if (!e) return 0;
    if (pid) *pid = e->pid;
    if (x) *x = e->x;
    if (y) *y = e->y;
    if (w) *w = e->w;
    if (h) *h = e->h;
    if (flags) *flags = e->flags;
    return 1;
}

EXPORT int ml_window_class(int64_t handle, char *buf, int len)
{
    win_entry *e = find_handle(handle);
    if (!e || !buf || len <= 0) return 0;
    size_t n = strlen(e->cls);
    if (n > (size_t)len - 1) n = (size_t)len - 1;
    memcpy(buf, e->cls, n);
    buf[n] = '\0';
    return (int)n;
}

EXPORT void ml_set_monitor_sitting(int enabled)
{
    enabled = !!enabled;
    if (enabled == monitor_sitting) return;
    monitor_sitting = enabled;
    G.last_refresh = 0;   /* pick up the change on the next query */
}

static struct {
    int64_t next_ms;
    int ok;
    int x, y;
} cursor_cache;

EXPORT int ml_global_cursor(int *x, int *y)
{
    int64_t now = now_ms();
    if (now >= cursor_cache.next_ms) {
        cursor_cache.ok = 0;
        cursor_cache.next_ms = now + 200;
        char path[512];
        if (hypr_path(path, sizeof path)) {
            char *reply = socket_request(path, "cursorpos", 0);
            int cx, cy;
            if (reply && sscanf(reply, "%d,%d", &cx, &cy) == 2) {
                cursor_cache.ok = 1;
                cursor_cache.x = cx;
                cursor_cache.y = cy;
                cursor_cache.next_ms = now + 16;
            }
            free(reply);
        }
    }
    if (!cursor_cache.ok) return 0;
    if (x) *x = cursor_cache.x;
    if (y) *y = cursor_cache.y;
    return 1;
}
