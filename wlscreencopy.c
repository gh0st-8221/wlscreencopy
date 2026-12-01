#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define BLUE 0xFF0000FFu
#define MAX_OUTS 8
#define MAX_DMG 48

#pragma pack(push, 1)
typedef struct {
    uint16_t fileType;
    uint32_t fileSize;
    uint16_t reserved1;
    uint16_t reserved2;
    uint32_t dataOffset;
} BMPFileHeader;

typedef struct {
    uint32_t headerSize;
    int32_t  width;
    int32_t  height;
    uint16_t planes;
    uint16_t bpp;
    uint32_t compression;
    uint32_t imageSize;
    int32_t  xPelsPerMeter;
    int32_t  yPelsPerMeter;
    uint32_t clrUsed;
    uint32_t clrImportant;
} BMPInfoHeader;
#pragma pack(pop)

struct out {
    struct wl_output *wl;
    struct zwlr_screencopy_frame_v1 *frame;
    int ok, W, H, stride, scale, configured, cap_state;
    uint32_t fmt, flags;
    int cap_stride, cap_bpp;
    uint8_t *cap_data, *base, *view;
    struct wl_buffer *cap_buf, *view_buf;
    struct wl_surface *surf;
    struct zwlr_layer_surface_v1 *lsurf;
    int dmg_n, dmg_full, dirty;
    int dmg[MAX_DMG][4];
};

static struct out outs[MAX_OUTS];
static int nouts;
static struct out *cur_out, *sel_out;

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct zwlr_screencopy_manager_v1 *sc_mgr;
static struct zwlr_layer_shell_v1 *layer_shell;
static uint32_t sc_ver;

static struct wl_pointer *ptr;
static struct wl_keyboard *kbd;
static struct wl_surface *cursor_surf;
static struct wl_cursor_theme *theme;
static struct wl_cursor *cur_cross, *cur_pencil;
static uint32_t enter_serial;

static struct xkb_context *xkb_ctx;
static struct xkb_keymap *xkb_map;
static struct xkb_state *xkb_st;

static int alt, drawing, selecting, running = 1, canceled;
static int sx, sy, cx, cy, px, py;
static int rx, ry, rw, rh, have_rect;

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline uint32_t *pix(struct out *o, uint8_t *b, int x, int y) {
    return (uint32_t *)(b + (size_t)y * o->stride) + x;
}

static int format_bpp(uint32_t f) {
    switch (f) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
    case WL_SHM_FORMAT_ABGR8888:
    case WL_SHM_FORMAT_XBGR8888:
    case WL_SHM_FORMAT_ARGB2101010:
    case WL_SHM_FORMAT_XRGB2101010:
    case WL_SHM_FORMAT_ABGR2101010:
    case WL_SHM_FORMAT_XBGR2101010:
        return 4;
    case WL_SHM_FORMAT_BGR888:
    case WL_SHM_FORMAT_RGB888:
        return 3;
    default:
        return 0;
    }
}

static void convert_row(uint32_t *d, const uint8_t *s, int w, uint32_t f) {
    const uint32_t *p = (const uint32_t *)s;
    switch (f) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
        for (int i = 0; i < w; i++) d[i] = 0xFF000000u | (p[i] & 0xFFFFFFu);
        break;
    case WL_SHM_FORMAT_ABGR8888:
    case WL_SHM_FORMAT_XBGR8888:
        for (int i = 0; i < w; i++) {
            uint32_t v = p[i];
            d[i] = 0xFF000000u | ((v & 0xff) << 16) | (v & 0xff00) | ((v >> 16) & 0xff);
        }
        break;
    case WL_SHM_FORMAT_ARGB2101010:
    case WL_SHM_FORMAT_XRGB2101010:
        for (int i = 0; i < w; i++) {
            uint32_t v = p[i];
            d[i] = 0xFF000000u | (((v >> 22) & 0xff) << 16) | (((v >> 12) & 0xff) << 8) | ((v >> 2) & 0xff);
        }
        break;
    case WL_SHM_FORMAT_ABGR2101010:
    case WL_SHM_FORMAT_XBGR2101010:
        for (int i = 0; i < w; i++) {
            uint32_t v = p[i];
            d[i] = 0xFF000000u | (((v >> 2) & 0xff) << 16) | (((v >> 12) & 0xff) << 8) | ((v >> 22) & 0xff);
        }
        break;
    case WL_SHM_FORMAT_BGR888:
        for (int i = 0; i < w; i++)
            d[i] = 0xFF000000u | ((uint32_t)s[i * 3] << 16) | ((uint32_t)s[i * 3 + 1] << 8) | s[i * 3 + 2];
        break;
    case WL_SHM_FORMAT_RGB888:
        for (int i = 0; i < w; i++)
            d[i] = 0xFF000000u | ((uint32_t)s[i * 3 + 2] << 16) | ((uint32_t)s[i * 3 + 1] << 8) | s[i * 3];
        break;
    }
}

static uint8_t *make_shm(struct out *o, int st, uint32_t format, struct wl_buffer **out) {
    size_t size = (size_t)st * o->H;
    int fd = memfd_create("wlscreencopy", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) { perror("memfd"); exit(1); }
    uint8_t *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { perror("mmap"); exit(1); }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    *out = wl_shm_pool_create_buffer(pool, 0, o->W, o->H, st, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    return m;
}

static void dmg_add(struct out *o, int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > o->W) w = o->W - x;
    if (y + h > o->H) h = o->H - y;
    if (w <= 0 || h <= 0) return;
    o->dirty = 1;
    if (o->dmg_full) return;
    if (o->dmg_n >= MAX_DMG) { o->dmg_full = 1; return; }
    o->dmg[o->dmg_n][0] = x;
    o->dmg[o->dmg_n][1] = y;
    o->dmg[o->dmg_n][2] = w;
    o->dmg[o->dmg_n][3] = h;
    o->dmg_n++;
}

static void present(struct out *o) {
    wl_surface_attach(o->surf, o->view_buf, 0, 0);
    if (o->dmg_full || o->dmg_n == 0)
        wl_surface_damage_buffer(o->surf, 0, 0, o->W, o->H);
    else
        for (int i = 0; i < o->dmg_n; i++)
            wl_surface_damage_buffer(o->surf, o->dmg[i][0], o->dmg[i][1], o->dmg[i][2], o->dmg[i][3]);
    wl_surface_commit(o->surf);
    o->dmg_n = 0;
    o->dmg_full = 0;
    o->dirty = 0;
}

static void stamp(struct out *o, int x, int y) {
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
            int X = x + dx, Y = y + dy;
            if (X < 0 || Y < 0 || X >= o->W || Y >= o->H) continue;
            *pix(o, o->base, X, Y) = BLUE;
            *pix(o, o->view, X, Y) = BLUE;
        }
}

static void draw_line(struct out *o, int x0, int y0, int x1, int y1) {
    int dx = x1 - x0, dy = y1 - y0;
    int n = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
    if (n == 0) stamp(o, x0, y0);
    else for (int i = 0; i <= n; i++) stamp(o, x0 + dx * i / n, y0 + dy * i / n);
    int minx = x0 < x1 ? x0 : x1, miny = y0 < y1 ? y0 : y1;
    dmg_add(o, minx - 1, miny - 1, abs(dx) + 3, abs(dy) + 3);
}

static void strip(struct out *o, int x, int y, int w, int h, int do_xor) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > o->W) w = o->W - x;
    if (y + h > o->H) h = o->H - y;
    if (w <= 0 || h <= 0) return;
    for (int r = 0; r < h; r++) {
        uint32_t *d = pix(o, o->view, x, y + r), *s = pix(o, o->base, x, y + r);
        if (do_xor) for (int i = 0; i < w; i++) d[i] ^= 0x00ffffffu;
        else memcpy(d, s, (size_t)w * 4);
    }
    dmg_add(o, x, y, w, h);
}

static void rect_edges(struct out *o, int x, int y, int w, int h, int do_xor) {
    strip(o, x, y, w + 1, 1, do_xor);
    if (h > 0) strip(o, x, y + h, w + 1, 1, do_xor);
    if (h > 1) {
        strip(o, x, y + 1, 1, h - 1, do_xor);
        if (w > 0) strip(o, x + w, y + 1, 1, h - 1, do_xor);
    }
}

static void set_cursor(int pencil) {
    struct wl_cursor *c = pencil ? cur_pencil : cur_cross;
    if (!ptr || !c || !cursor_surf) return;
    struct wl_cursor_image *img = c->images[0];
    wl_surface_attach(cursor_surf, wl_cursor_image_get_buffer(img), 0, 0);
    wl_surface_damage_buffer(cursor_surf, 0, 0, img->width, img->height);
    wl_surface_commit(cursor_surf);
    wl_pointer_set_cursor(ptr, enter_serial, cursor_surf, img->hotspot_x, img->hotspot_y);
}

static struct out *find_out(struct wl_surface *s) {
    for (int i = 0; i < nouts; i++)
        if (outs[i].surf == s) return &outs[i];
    return NULL;
}

static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                    wl_fixed_t x, wl_fixed_t y) {
    struct out *o = find_out(s);
    if (!o) return;
    cur_out = o;
    enter_serial = serial;
    cx = clampi((int)(wl_fixed_to_double(x) * o->scale), 0, o->W - 1);
    cy = clampi((int)(wl_fixed_to_double(y) * o->scale), 0, o->H - 1);
    set_cursor(alt);
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {}
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    struct out *o = cur_out;
    if (!o) return;
    cx = clampi((int)(wl_fixed_to_double(x) * o->scale), 0, o->W - 1);
    cy = clampi((int)(wl_fixed_to_double(y) * o->scale), 0, o->H - 1);
    if (drawing && sel_out == o) {
        draw_line(o, px, py, cx, cy);
        px = cx; py = cy;
    } else if (selecting && sel_out == o) {
        if (have_rect) rect_edges(o, rx, ry, rw, rh, 0);
        rx = sx < cx ? sx : cx;
        ry = sy < cy ? sy : cy;
        rw = abs(cx - sx);
        rh = abs(cy - sy);
        rect_edges(o, rx, ry, rw, rh, 1);
        have_rect = 1;
    }
}
static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t,
                     uint32_t b, uint32_t st) {
    if (b != BTN_LEFT || !cur_out) return;
    if (st == WL_POINTER_BUTTON_STATE_PRESSED) {
        sel_out = cur_out;
        sx = px = cx; sy = py = cy;
        have_rect = 0;
        if (alt) { drawing = 1; draw_line(sel_out, px, py, px, py); }
        else selecting = 1;
    } else {
        if (drawing) drawing = 0;
        else if (selecting) { selecting = 0; running = 0; }
    }
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {}
static void p_frame(void *d, struct wl_pointer *p) {
    for (int i = 0; i < nouts; i++)
        if (outs[i].ok && outs[i].dirty) present(&outs[i]);
}
static void p_axis_source(void *d, struct wl_pointer *p, uint32_t s) {}
static void p_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void p_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {}

static const struct wl_pointer_listener ptr_l = {
    .enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button,
    .axis = p_axis, .frame = p_frame, .axis_source = p_axis_source,
    .axis_stop = p_axis_stop, .axis_discrete = p_axis_discrete,
};

static void k_keymap(void *d, struct wl_keyboard *k, uint32_t format, int fd, uint32_t size) {
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char *m = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return;
    if (xkb_st) xkb_state_unref(xkb_st);
    if (xkb_map) xkb_keymap_unref(xkb_map);
    xkb_map = xkb_keymap_new_from_string(xkb_ctx, m, XKB_KEYMAP_FORMAT_TEXT_V1, 0);
    munmap(m, size);
    xkb_st = xkb_map ? xkb_state_new(xkb_map) : NULL;
}
static void k_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) {}
static void k_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) {}
static void k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t, uint32_t key, uint32_t st) {
    if (st != WL_KEYBOARD_KEY_STATE_PRESSED || !xkb_st) return;
    if (xkb_state_key_get_one_sym(xkb_st, key + 8) == XKB_KEY_Escape) {
        canceled = 1;
        running = 0;
    }
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep,
                   uint32_t lat, uint32_t lock, uint32_t grp) {
    if (!xkb_st) return;
    xkb_state_update_mask(xkb_st, dep, lat, lock, 0, 0, grp);
    int a = xkb_state_mod_name_is_active(xkb_st, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
    if (a != alt) { alt = a; set_cursor(alt); }
}
static void k_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {}

static const struct wl_keyboard_listener kbd_l = {
    .keymap = k_keymap, .enter = k_enter, .leave = k_leave,
    .key = k_key, .modifiers = k_mods, .repeat_info = k_repeat,
};

static void s_caps(void *d, struct wl_seat *s, uint32_t caps) {
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ptr) {
        ptr = wl_seat_get_pointer(s);
        wl_pointer_add_listener(ptr, &ptr_l, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !kbd) {
        kbd = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(kbd, &kbd_l, NULL);
    }
}
static void s_name(void *d, struct wl_seat *s, const char *n) {}
static const struct wl_seat_listener seat_l = { .capabilities = s_caps, .name = s_name };

static void do_copy(struct out *o, struct zwlr_screencopy_frame_v1 *f) {
    o->cap_bpp = format_bpp(o->fmt);
    if (!o->cap_bpp) {
        fprintf(stderr, "unsupported shm format 0x%x\n", o->fmt);
        o->cap_state = -1;
        return;
    }
    o->cap_data = make_shm(o, o->cap_stride, o->fmt, &o->cap_buf);
    zwlr_screencopy_frame_v1_copy(f, o->cap_buf);
}
static void f_buffer(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t format,
                     uint32_t w, uint32_t h, uint32_t st) {
    struct out *o = d;
    o->fmt = format; o->W = w; o->H = h; o->cap_stride = st;
    if (sc_ver < 3) do_copy(o, f);
}
static void f_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t flags) { ((struct out *)d)->flags = flags; }
static void f_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t hi, uint32_t lo, uint32_t ns) { ((struct out *)d)->cap_state = 1; }
static void f_failed(void *d, struct zwlr_screencopy_frame_v1 *f) { ((struct out *)d)->cap_state = -1; }
static void f_damage(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {}
static void f_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fm, uint32_t w, uint32_t h) {}
static void f_done(void *d, struct zwlr_screencopy_frame_v1 *f) { do_copy(d, f); }

static const struct zwlr_screencopy_frame_v1_listener frame_l = {
    .buffer = f_buffer, .flags = f_flags, .ready = f_ready, .failed = f_failed,
    .damage = f_damage, .linux_dmabuf = f_dmabuf, .buffer_done = f_done,
};

static void l_conf(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
    struct out *o = d;
    zwlr_layer_surface_v1_ack_configure(l, serial);
    if (w > 0) {
        o->scale = (o->W + (int)w / 2) / (int)w;
        if (o->scale < 1) o->scale = 1;
    }
    o->configured = 1;
}
static void l_closed(void *d, struct zwlr_layer_surface_v1 *l) { canceled = 1; running = 0; }
static const struct zwlr_layer_surface_v1_listener layer_l = { .configure = l_conf, .closed = l_closed };

static void r_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    if (!strcmp(iface, wl_compositor_interface.name))
        comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name)) {
        if (!seat) {
            seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5);
            wl_seat_add_listener(seat, &seat_l, NULL);
        }
    } else if (!strcmp(iface, wl_output_interface.name)) {
        if (nouts < MAX_OUTS) {
            outs[nouts].wl = wl_registry_bind(r, name, &wl_output_interface, 1);
            outs[nouts].scale = 1;
            nouts++;
        }
    } else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name)) {
        sc_ver = ver < 3 ? ver : 3;
        sc_mgr = wl_registry_bind(r, name, &zwlr_screencopy_manager_v1_interface, sc_ver);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name))
        layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
}
static void r_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_l = { .global = r_global, .global_remove = r_remove };

static void save_region(struct out *o, int x0, int y0, int tw, int th) {
    FILE *f = fopen("/tmp/xscreenshot.bmp", "wb");
    if (!f) return;
    int row_padded = (tw * 3 + 3) & (~3);
    BMPFileHeader fh = {0x4D42, sizeof(BMPFileHeader) + sizeof(BMPInfoHeader) + row_padded * th, 0, 0,
                        sizeof(BMPFileHeader) + sizeof(BMPInfoHeader)};
    BMPInfoHeader ih = {sizeof(BMPInfoHeader), tw, th, 1, 24, 0, row_padded * th, 2835, 2835, 0, 0};
    fwrite(&fh, sizeof fh, 1, f);
    fwrite(&ih, sizeof ih, 1, f);

    unsigned char *row = calloc(1, row_padded);
    for (int y = th - 1; y >= 0; y--) {
        for (int x = 0; x < tw; x++) {
            uint32_t p = *pix(o, o->base, x0 + x, y0 + y);
            row[x * 3 + 0] = p & 0xff;
            row[x * 3 + 1] = (p >> 8) & 0xff;
            row[x * 3 + 2] = (p >> 16) & 0xff;
        }
        fwrite(row, row_padded, 1, f);
    }
    free(row);
    fclose(f);

    unlink("/tmp/xscreenshot.png");
    system("convert /tmp/xscreenshot.bmp /tmp/xscreenshot.png 2>/dev/null || "
           "ffmpeg -y -i /tmp/xscreenshot.bmp /tmp/xscreenshot.png 2>/dev/null");
    if (access("/tmp/xscreenshot.png", F_OK) == 0)
        system("wl-copy -t image/png < /tmp/xscreenshot.png");
    else
        system("wl-copy -t image/bmp < /tmp/xscreenshot.bmp");
}

int main(void) {
    dpy = wl_display_connect(NULL);
    if (!dpy) { fprintf(stderr, "Cannot connect to the Wayland display\n"); return 1; }
    xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_l, NULL);
    wl_display_roundtrip(dpy);
    wl_display_roundtrip(dpy);

    if (!comp || !shm || !seat || !nouts || !sc_mgr || !layer_shell) {
        fprintf(stderr, "The compositor must support wlr-screencopy and wlr-layer-shell "
                        "(sway, Hyprland, river, ...)\n");
        return 1;
    }

    for (int i = 0; i < nouts; i++) {
        struct out *o = &outs[i];
        o->frame = zwlr_screencopy_manager_v1_capture_output(sc_mgr, 0, o->wl);
        zwlr_screencopy_frame_v1_add_listener(o->frame, &frame_l, o);
    }
    for (;;) {
        int pending = 0;
        for (int i = 0; i < nouts; i++) if (outs[i].cap_state == 0) pending = 1;
        if (!pending || wl_display_dispatch(dpy) == -1) break;
    }

    int usable = 0;
    for (int i = 0; i < nouts; i++) {
        struct out *o = &outs[i];
        if (o->cap_state != 1) continue;
        o->stride = o->W * 4;
        o->base = malloc((size_t)o->stride * o->H);
        for (int y = 0; y < o->H; y++)
            convert_row((uint32_t *)(o->base + (size_t)y * o->stride),
                        o->cap_data + (size_t)y * o->cap_stride, o->W, o->fmt);
        munmap(o->cap_data, (size_t)o->cap_stride * o->H);
        wl_buffer_destroy(o->cap_buf);
        zwlr_screencopy_frame_v1_destroy(o->frame);

        if (o->flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) {
            uint8_t *tmp = malloc(o->stride);
            for (int y = 0; y < o->H / 2; y++) {
                uint8_t *a = o->base + (size_t)y * o->stride;
                uint8_t *b = o->base + (size_t)(o->H - 1 - y) * o->stride;
                memcpy(tmp, a, o->stride); memcpy(a, b, o->stride); memcpy(b, tmp, o->stride);
            }
            free(tmp);
        }

        o->view = make_shm(o, o->stride, WL_SHM_FORMAT_XRGB8888, &o->view_buf);
        memcpy(o->view, o->base, (size_t)o->stride * o->H);
        o->ok = 1;
        usable++;
    }
    if (!usable) { fprintf(stderr, "Screen capture failed\n"); return 1; }

    for (int i = 0; i < nouts; i++) {
        struct out *o = &outs[i];
        if (!o->ok) continue;
        o->surf = wl_compositor_create_surface(comp);
        o->lsurf = zwlr_layer_shell_v1_get_layer_surface(layer_shell, o->surf, o->wl,
                       ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "wlscreencopy");
        zwlr_layer_surface_v1_add_listener(o->lsurf, &layer_l, o);
        zwlr_layer_surface_v1_set_anchor(o->lsurf,
            ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(o->lsurf, -1);
        zwlr_layer_surface_v1_set_keyboard_interactivity(o->lsurf,
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        wl_surface_commit(o->surf);
    }
    for (;;) {
        int pending = 0;
        for (int i = 0; i < nouts; i++) if (outs[i].ok && !outs[i].configured) pending = 1;
        if (!pending || wl_display_dispatch(dpy) == -1) break;
    }

    theme = wl_cursor_theme_load(NULL, 24, shm);
    if (theme) {
        cur_cross = wl_cursor_theme_get_cursor(theme, "crosshair");
        if (!cur_cross) cur_cross = wl_cursor_theme_get_cursor(theme, "cross");
        if (!cur_cross) cur_cross = wl_cursor_theme_get_cursor(theme, "left_ptr");
        cur_pencil = wl_cursor_theme_get_cursor(theme, "pencil");
        if (!cur_pencil) cur_pencil = cur_cross;
    }
    cursor_surf = wl_compositor_create_surface(comp);

    for (int i = 0; i < nouts; i++) {
        struct out *o = &outs[i];
        if (!o->ok) continue;
        wl_surface_set_buffer_scale(o->surf, o->scale);
        o->dmg_full = 1;
        present(o);
    }

    while (running && wl_display_dispatch(dpy) != -1);

    for (int i = 0; i < nouts; i++) {
        if (!outs[i].ok) continue;
        zwlr_layer_surface_v1_destroy(outs[i].lsurf);
        wl_surface_destroy(outs[i].surf);
    }
    wl_display_roundtrip(dpy);

    if (!canceled && sel_out) {
        int x0 = sx < cx ? sx : cx, y0 = sy < cy ? sy : cy;
        int tw = abs(cx - sx), th = abs(cy - sy);
        if (tw > 0 && th > 0) save_region(sel_out, x0, y0, tw, th);
    }

    wl_display_disconnect(dpy);
    return 0;
}
