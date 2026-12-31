/*
 * SM7125 system-wide display cutout protection overlay daemon for Droidian (Phosh/Phoc).
 *
 * Mirrors Android ScreenDecorations + config_frontBuiltInDisplayCutoutProtection:
 *   - idle:   renders the small physical punch-hole ring/pill in pure black.
 *   - active: expands to the larger bleed-blocking ring/pill when front camera
 *             (cameraId=1) is open (via org.sm7125.Cutout.FrontCameraChanged).
 *
 * Runs as a click-through wlr-layer-shell overlay surface (empty input region).
 */

#define _GNU_SOURCE

#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define CONFIG_PATH "/usr/lib/droidian/device/sm7125-cutout.conf"
#define STATE_PATH  "/run/sm7125-cutout/active"

#define CUTOUT_PATH  "/org/sm7125/Cutout"
#define CUTOUT_IFACE "org.sm7125.Cutout"

struct rect_spec {
    int x, y, w, h, r;
};

struct shm_buf {
    struct wl_buffer *wl_buf;
    void *data;
    size_t size;
    int width;
    int height;
    bool busy;
};

struct app {
    int panel_w, panel_h;
    struct rect_spec idle;
    struct rect_spec active;

    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_output *output;
    struct zwlr_layer_shell_v1 *layer_shell;

    int out_w, out_h, out_scale;
    int32_t out_transform;

    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    bool configured;
    int log_w, log_h, buf_w, buf_h, buf_scale;
    struct shm_buf bufs[2];

    sd_bus *bus;
    int sig_fd;
    bool front_cam_active;
    bool need_redraw;
    bool quit;
};

static void load_config(struct app *a) {
    a->panel_w = 1080;
    a->panel_h = 2400;
    a->idle = (struct rect_spec){72, 40, 64, 64, 32};
    a->active = (struct rect_spec){54, 22, 100, 100, 50};

    FILE *fp = fopen(CONFIG_PATH, "re");
    if (!fp)
        return;

    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '#' || *p == '\n' || *p == '\0' || *p == '[')
            continue;
        char *eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = '\0';
        int val = atoi(eq + 1);
        if (val < 0)
            continue;
        if (strcmp(p, "panel_w") == 0 && val > 0) a->panel_w = val;
        else if (strcmp(p, "panel_h") == 0 && val > 0) a->panel_h = val;
        else if (strcmp(p, "idle_x") == 0) a->idle.x = val;
        else if (strcmp(p, "idle_y") == 0) a->idle.y = val;
        else if (strcmp(p, "idle_w") == 0 && val > 0) a->idle.w = val;
        else if (strcmp(p, "idle_h") == 0 && val > 0) a->idle.h = val;
        else if (strcmp(p, "idle_r") == 0) a->idle.r = val;
        else if (strcmp(p, "active_x") == 0) a->active.x = val;
        else if (strcmp(p, "active_y") == 0) a->active.y = val;
        else if (strcmp(p, "active_w") == 0 && val > 0) a->active.w = val;
        else if (strcmp(p, "active_h") == 0 && val > 0) a->active.h = val;
        else if (strcmp(p, "active_r") == 0) a->active.r = val;
    }
    fclose(fp);
}

static bool read_initial_active(void) {
    int fd = open(STATE_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char buf[8] = {0};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return (n > 0 && buf[0] == '1');
}

static int create_shm_file(size_t size) {
    int fd = memfd_create("sm7125-cutout", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void shm_buf_release(void *data, struct wl_buffer *wl_buf) {
    (void)wl_buf;
    struct shm_buf *b = data;
    b->busy = false;
}

static const struct wl_buffer_listener shm_buf_listener = {
    .release = shm_buf_release,
};

static void destroy_shm_buf(struct shm_buf *b) {
    if (b->wl_buf) {
        wl_buffer_destroy(b->wl_buf);
        b->wl_buf = NULL;
    }
    if (b->data && b->size > 0) {
        munmap(b->data, b->size);
        b->data = NULL;
    }
    b->size = 0;
    b->width = 0;
    b->height = 0;
    b->busy = false;
}

static void destroy_shm_bufs(struct app *a) {
    destroy_shm_buf(&a->bufs[0]);
    destroy_shm_buf(&a->bufs[1]);
}

static bool create_shm_buf(struct app *a, struct shm_buf *b, int w, int h) {
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    int fd = create_shm_file(size);
    if (fd < 0)
        return false;
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return false;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)size);
    close(fd);
    if (!pool) {
        munmap(data, size);
        return false;
    }
    b->wl_buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!b->wl_buf) {
        munmap(data, size);
        return false;
    }
    wl_buffer_add_listener(b->wl_buf, &shm_buf_listener, b);
    b->data = data;
    b->size = size;
    b->width = w;
    b->height = h;
    b->busy = false;
    return true;
}

static void transform_point(int x, int y, int px_w, int px_h, int32_t transform, int *ox, int *oy) {
    switch (transform) {
    case WL_OUTPUT_TRANSFORM_90:
        *ox = y;
        *oy = px_w - x;
        break;
    case WL_OUTPUT_TRANSFORM_180:
        *ox = px_w - x;
        *oy = px_h - y;
        break;
    case WL_OUTPUT_TRANSFORM_270:
        *ox = px_h - y;
        *oy = x;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        *ox = px_w - x;
        *oy = y;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        *ox = y;
        *oy = x;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        *ox = x;
        *oy = px_h - y;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        *ox = px_h - y;
        *oy = px_w - x;
        break;
    default:
        *ox = x;
        *oy = y;
        break;
    }
}

static void compute_geometry(struct app *a, int *left, int *top, int *log_w, int *log_h, int *scale) {
    int s = a->out_scale > 0 ? a->out_scale : 1;
    int px_w = a->out_w > 0 ? a->out_w : a->panel_w;
    int px_h = a->out_h > 0 ? a->out_h : a->panel_h;
    const struct rect_spec *r = a->front_cam_active ? &a->active : &a->idle;

    int x0, y0, x1, y1;
    transform_point(r->x, r->y, px_w, px_h, a->out_transform, &x0, &y0);
    transform_point(r->x + r->w, r->y + r->h, px_w, px_h, a->out_transform, &x1, &y1);

    int min_x = x0 < x1 ? x0 : x1;
    int min_y = y0 < y1 ? y0 : y1;
    int w = abs(x1 - x0);
    int h = abs(y1 - y0);

    *left = min_x / s;
    *top = min_y / s;
    *log_w = (w + s - 1) / s;
    *log_h = (h + s - 1) / s;
    *scale = s;
}

static void apply_empty_input_region(struct app *a) {
    if (!a->surface || !a->compositor)
        return;
    struct wl_region *reg = wl_compositor_create_region(a->compositor);
    wl_surface_set_input_region(a->surface, reg);
    wl_region_destroy(reg);
}

static void update_layer_geometry(struct app *a) {
    if (!a->layer_surface)
        return;
    int left, top, lw, lh, scale;
    compute_geometry(a, &left, &top, &lw, &lh, &scale);
    a->buf_scale = scale;
    a->log_w = lw;
    a->log_h = lh;
    zwlr_layer_surface_v1_set_size(a->layer_surface, (uint32_t)lw, (uint32_t)lh);
    zwlr_layer_surface_v1_set_anchor(a->layer_surface,
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_margin(a->layer_surface, top, 0, 0, left);
    zwlr_layer_surface_v1_set_exclusive_zone(a->layer_surface, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        a->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    apply_empty_input_region(a);
}

static void destroy_layer_surface(struct app *a) {
    if (a->layer_surface) {
        zwlr_layer_surface_v1_destroy(a->layer_surface);
        a->layer_surface = NULL;
    }
    if (a->surface) {
        wl_surface_destroy(a->surface);
        a->surface = NULL;
    }
    destroy_shm_bufs(a);
    a->configured = false;
    a->buf_w = 0;
    a->buf_h = 0;
}

static void layer_surface_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                                    uint32_t serial, uint32_t w, uint32_t h) {
    (void)w;
    (void)h;
    struct app *a = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    a->configured = true;
    a->need_redraw = true;
}

static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)ls;
    struct app *a = data;
    destroy_layer_surface(a);
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

static bool ensure_layer_surface(struct app *a) {
    if (a->layer_surface)
        return true;
    if (!a->compositor || !a->layer_shell || !a->shm)
        return false;
    a->surface = wl_compositor_create_surface(a->compositor);
    if (!a->surface)
        return false;
    a->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        a->layer_shell, a->surface, a->output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "sm7125-cutout");
    if (!a->layer_surface) {
        wl_surface_destroy(a->surface);
        a->surface = NULL;
        return false;
    }
    zwlr_layer_surface_v1_add_listener(a->layer_surface, &layer_surface_listener, a);
    update_layer_geometry(a);
    wl_surface_commit(a->surface);
    return true;
}

static void draw_rounded_rect(cairo_t *cr, double w, double h, double r) {
    double rad = fmin(r, fmin(w, h) / 2.0);
    cairo_new_sub_path(cr);
    cairo_arc(cr, w - rad, rad, rad, -M_PI / 2.0, 0.0);
    cairo_arc(cr, w - rad, h - rad, rad, 0.0, M_PI / 2.0);
    cairo_arc(cr, rad, h - rad, rad, M_PI / 2.0, M_PI);
    cairo_arc(cr, rad, rad, rad, M_PI, 3.0 * M_PI / 2.0);
    cairo_close_path(cr);
    cairo_fill(cr);
}

static void render_frame(struct app *a) {
    if (!ensure_layer_surface(a) || !a->configured)
        return;

    int bw = a->log_w * a->buf_scale;
    int bh = a->log_h * a->buf_scale;
    if (bw <= 0 || bh <= 0)
        return;

    if (bw != a->buf_w || bh != a->buf_h) {
        destroy_shm_bufs(a);
        if (!create_shm_buf(a, &a->bufs[0], bw, bh) ||
            !create_shm_buf(a, &a->bufs[1], bw, bh)) {
            destroy_shm_bufs(a);
            return;
        }
        a->buf_w = bw;
        a->buf_h = bh;
    }

    struct shm_buf *b = !a->bufs[0].busy ? &a->bufs[0] : (!a->bufs[1].busy ? &a->bufs[1] : NULL);
    if (!b)
        return;

    const struct rect_spec *spec = a->front_cam_active ? &a->active : &a->idle;
    cairo_surface_t *dst = cairo_image_surface_create_for_data(
        b->data, CAIRO_FORMAT_ARGB32, bw, bh, bw * 4);
    cairo_t *cr = cairo_create(dst);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 1);
    draw_rounded_rect(cr, (double)bw, (double)bh, (double)spec->r);
    cairo_destroy(cr);
    cairo_surface_destroy(dst);

    b->busy = true;
    wl_surface_set_buffer_scale(a->surface, a->buf_scale);
    wl_surface_attach(a->surface, b->wl_buf, 0, 0);
    wl_surface_damage_buffer(a->surface, 0, 0, bw, bh);
    wl_surface_commit(a->surface);
    a->need_redraw = false;
}

static void output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel,
                            const char *make, const char *model, int32_t transform) {
    (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model;
    struct app *a = data;
    if (a->out_transform != transform) {
        a->out_transform = transform;
        if (a->layer_surface) {
            update_layer_geometry(a);
            wl_surface_commit(a->surface);
            a->need_redraw = true;
        }
    }
}

static void output_mode(void *data, struct wl_output *o, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh) {
    (void)o; (void)refresh;
    struct app *a = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        a->out_w = w;
        a->out_h = h;
    }
}

static void output_done(void *data, struct wl_output *o) {
    (void)o;
    struct app *a = data;
    if (a->layer_surface) {
        update_layer_geometry(a);
        wl_surface_commit(a->surface);
    }
    a->need_redraw = true;
}

static void output_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    struct app *a = data;
    if (factor > 0 && a->out_scale != factor) {
        a->out_scale = factor;
        if (a->layer_surface) {
            update_layer_geometry(a);
            wl_surface_commit(a->surface);
            a->need_redraw = true;
        }
    }
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t ver) {
    struct app *a = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        a->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        a->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        a->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && !a->output) {
        a->output = wl_registry_bind(reg, name, &wl_output_interface, ver < 3 ? ver : 3);
        wl_output_add_listener(a->output, &output_listener, a);
    }
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

static int on_front_cam_signal(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    struct app *a = userdata;
    int active = 0;
    if (sd_bus_message_read(m, "b", &active) < 0)
        return 0;
    bool next = (active != 0);
    if (next != a->front_cam_active) {
        a->front_cam_active = next;
        if (a->layer_surface) {
            update_layer_geometry(a);
            wl_surface_commit(a->surface);
        }
        a->need_redraw = true;
    }
    return 0;
}

int main(void) {
    struct app a;
    memset(&a, 0, sizeof(a));
    a.out_scale = 1;
    a.sig_fd = -1;
    load_config(&a);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    a.sig_fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);

    a.display = wl_display_connect(NULL);
    if (!a.display) {
        fprintf(stderr, "sm7125-cutoutd: failed to connect to Wayland display\n");
        return 1;
    }
    a.registry = wl_display_get_registry(a.display);
    wl_registry_add_listener(a.registry, &registry_listener, &a);
    wl_display_roundtrip(a.display);
    wl_display_roundtrip(a.display);

    if (!a.compositor || !a.shm || !a.layer_shell) {
        fprintf(stderr, "sm7125-cutoutd: missing required Wayland globals (zwlr_layer_shell_v1)\n");
        return 1;
    }

    if (sd_bus_open_system(&a.bus) < 0) {
        fprintf(stderr, "sm7125-cutoutd: failed to connect to system D-Bus\n");
        return 1;
    }
    if (sd_bus_match_signal(
            a.bus, NULL, CUTOUT_IFACE, CUTOUT_PATH, CUTOUT_IFACE,
            "FrontCameraChanged", on_front_cam_signal, &a) < 0) {
        fprintf(stderr, "sm7125-cutoutd: failed to subscribe to FrontCameraChanged\n");
    }
    a.front_cam_active = read_initial_active();

    a.need_redraw = true;
    render_frame(&a);
    wl_display_flush(a.display);

    int wl_fd = wl_display_get_fd(a.display);
    while (!a.quit) {
        if (wl_display_dispatch_pending(a.display) < 0)
            break;
        wl_display_flush(a.display);
        int br;
        while ((br = sd_bus_process(a.bus, NULL)) > 0) {
        }
        if (br < 0)
            break;
        if (a.need_redraw) {
            render_frame(&a);
            wl_display_flush(a.display);
        }

        int bus_fd = sd_bus_get_fd(a.bus);
        if (bus_fd < 0)
            break;
        int bus_events = sd_bus_get_events(a.bus);
        struct pollfd pfds[3] = {
            {.fd = wl_fd, .events = POLLIN},
            {.fd = bus_fd, .events = (short)bus_events},
            {.fd = a.sig_fd, .events = POLLIN},
        };
        if (poll(pfds, 3, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pfds[2].revents & POLLIN) {
            a.quit = true;
            break;
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) {
            break;
        }
        if (pfds[0].revents & POLLIN) {
            if (wl_display_dispatch(a.display) < 0)
                break;
        }
        if (pfds[1].revents & (POLLERR | POLLHUP)) {
            break;
        }
        while ((br = sd_bus_process(a.bus, NULL)) > 0) {
        }
        if (br < 0)
            break;
        if (a.need_redraw)
            render_frame(&a);
        wl_display_flush(a.display);
    }

    destroy_layer_surface(&a);
    if (a.bus) sd_bus_unref(a.bus);
    if (a.layer_shell) zwlr_layer_shell_v1_destroy(a.layer_shell);
    if (a.output) wl_output_destroy(a.output);
    if (a.shm) wl_shm_destroy(a.shm);
    if (a.compositor) wl_compositor_destroy(a.compositor);
    if (a.registry) wl_registry_destroy(a.registry);
    wl_display_disconnect(a.display);
    if (a.sig_fd >= 0) close(a.sig_fd);
    return 0;
}
