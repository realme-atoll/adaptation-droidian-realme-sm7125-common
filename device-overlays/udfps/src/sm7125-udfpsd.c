/*
 * SM7125 optical UDFPS Wayland overlay daemon for Droidian (Phosh / Phoc).
 *
 * Ports the 7-stage frame-synced oppo_display HBM sequence validated on
 * Sailfish OS and Ubuntu Touch to wlr-layer-shell + wl_surface.frame():
 *   ON:  dimlayer_hbm=1, notify_fppress=1 (inclusive dim, no cutout),
 *        commit solid cutout-corner mask + pressed ring, wait for
 *        wl_surface.frame(), then write hbm=1.
 *   OFF: commit clean unmasked frame, wait for wl_surface.frame(), write
 *        hbm=0 and dimlayer_hbm=0, wait for next wl_surface.frame() + 30 ms,
 *        then write notify_fppress=0.
 *
 * Tracks org.droidian.fingerprint over system D-Bus (sd-bus) so the ring
 * only appears during FPSTATE_IDENTIFYING / FPSTATE_ENROLLING / FPSTATE_VERIFYING.
 */

#define _GNU_SOURCE

#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define DIMLAYER_PATH       "/sys/kernel/oppo_display/dimlayer_hbm"
#define FP_PRESS_PATH       "/sys/kernel/oppo_display/notify_fppress"
#define HBM_PATH            "/sys/kernel/oppo_display/hbm"
#define DIM_ALPHA_PATH      "/sys/kernel/oppo_display/dim_alpha"
#define CONFIG_PATH         "/usr/lib/droidian/device/sm7125-udfps.conf"
#define PRESSED_ICON_PATH   "/usr/share/sm7125-udfps/udfps_icon_pressed.png"

#define FPD_SERVICE         "org.droidian.fingerprint"
#define FPD_PATH            "/org/droidian/fingerprint"
#define FPD_IFACE           "org.droidian.fingerprint"

#define FRAME_WAIT_TIMEOUT_MS   800
#define DISARM_COMMIT_DELAY_MS  30
#define RING_COOLDOWN_MS        250
#define DEFAULT_MASK_ALPHA      (194.0 / 255.0)

enum stage {
    STAGE_IDLE = 0,
    STAGE_ARMING,
    STAGE_WAIT_ON,
    STAGE_ACTIVE,
    STAGE_WAIT_OFF,
    STAGE_WAIT_SWAP,
    STAGE_DISARM,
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
    /* Sensor config (portrait panel pixels) */
    int sensor_x;
    int sensor_y;
    int sensor_r;
    int panel_w;
    int panel_h;

    /* Wayland globals */
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_touch *touch;
    struct wl_pointer *pointer;
    struct wl_output *output;
    struct zwlr_layer_shell_v1 *layer_shell;

    /* Output geometry */
    int out_w;
    int out_h;
    int out_scale;
    int32_t out_transform;

    /* Layer surface */
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wl_callback *frame_cb;
    bool configured;
    int logical_size;
    int buf_size;
    int buf_scale;
    int center_local_px;
    struct shm_buf bufs[2];

    /* Pre-rendered ARGB32 assets at buf_size x buf_size */
    cairo_surface_t *icon_src;
    cairo_surface_t *surf_ring;
    cairo_surface_t *surf_pressed;
    cairo_surface_t *surf_mask;

    /* Input state */
    int32_t active_touch_id;
    bool pointer_down;
    double pointer_x;
    double pointer_y;

    /* D-Bus + UI state */
    sd_bus *bus;
    bool fpd_active;
    bool ui_pressed;
    bool need_redraw;
    int64_t cooldown_until_ms;

    /* Event loop plumbing */
    int wake_fd;
    int sig_fd;
    bool quit;

    /* Worker / frame-sync state */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t worker;
    bool worker_started;
    bool exit_worker;
    bool target_pressed;
    bool hbm_on;
    bool delay_disarm;
    bool want_mask;
    double mask_alpha;
    bool committed_mask;
    uint64_t seq;
    uint64_t stage_seq;
    uint64_t mask_req_seq;
    uint64_t committed_seq;
    enum stage stage;
    struct timespec stage_since;
};

static bool is_waiting_on_frame(enum stage s) {
    return s == STAGE_WAIT_ON || s == STAGE_WAIT_OFF || s == STAGE_WAIT_SWAP;
}

static bool is_active_state(const char *s) {
    return s && (strcmp(s, "FPSTATE_IDENTIFYING") == 0 ||
                 strcmp(s, "FPSTATE_ENROLLING") == 0 ||
                 strcmp(s, "FPSTATE_VERIFYING") == 0);
}

static struct timespec now_mono(void) {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts;
}

static int64_t now_mono_ms(void) {
    struct timespec ts = now_mono();
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static struct timespec add_ms(struct timespec base, int ms) {
    base.tv_sec += ms / 1000;
    base.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (base.tv_nsec >= 1000000000L) {
        base.tv_sec += 1;
        base.tv_nsec -= 1000000000L;
    }
    return base;
}

static void write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = write(fd, val, strlen(val));
        (void)n;
        close(fd);
    }
}

static int read_sysfs_int(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char buf[32];
    memset(buf, 0, sizeof(buf));
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    return (int)strtol(buf, NULL, 10);
}

static void wake_main(struct app *a) {
    uint64_t one = 1;
    ssize_t n = write(a->wake_fd, &one, sizeof(one));
    (void)n;
}

static void drain_wake(struct app *a) {
    uint64_t v = 0;
    while (read(a->wake_fd, &v, sizeof(v)) > 0) {
    }
}

static void load_config(struct app *a) {
    a->sensor_x = 540;
    a->sensor_y = 2197;
    a->sensor_r = 97;
    a->panel_w = 1080;
    a->panel_h = 2400;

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
        if (val <= 0)
            continue;
        if (strcmp(p, "x") == 0)
            a->sensor_x = val;
        else if (strcmp(p, "y") == 0)
            a->sensor_y = val;
        else if (strcmp(p, "radius") == 0)
            a->sensor_r = val;
        else if (strcmp(p, "panel_width") == 0)
            a->panel_w = val;
        else if (strcmp(p, "panel_height") == 0)
            a->panel_h = val;
    }
    fclose(fp);
}

static void begin_off_locked(struct app *a) {
    a->stage = STAGE_WAIT_OFF;
    a->stage_seq = a->seq;
    a->stage_since = now_mono();
    a->want_mask = false;
    a->mask_req_seq++;
    wake_main(a);
}

static void set_pressed(struct app *a, bool pressed, bool allow_cooldown) {
    bool was_pressed = a->ui_pressed;
    a->ui_pressed = pressed;

    pthread_mutex_lock(&a->mu);
    if (a->target_pressed != pressed) {
        a->target_pressed = pressed;
        a->seq++;

        if (!pressed) {
            if (a->stage == STAGE_ACTIVE || (a->stage == STAGE_WAIT_ON && a->committed_mask)) {
                begin_off_locked(a);
            } else if (a->stage == STAGE_WAIT_ON) {
                a->want_mask = false;
                a->mask_req_seq++;
                a->stage = STAGE_DISARM;
                a->delay_disarm = false;
            }
        } else if (a->stage == STAGE_WAIT_OFF && a->hbm_on) {
            a->stage = STAGE_ACTIVE;
            a->want_mask = true;
            a->mask_req_seq++;
        }
        pthread_cond_signal(&a->cv);
    }
    pthread_mutex_unlock(&a->mu);

    if (pressed) {
        a->cooldown_until_ms = 0;
    } else if (allow_cooldown && was_pressed && a->fpd_active) {
        a->cooldown_until_ms = now_mono_ms() + RING_COOLDOWN_MS;
    } else if (!allow_cooldown) {
        a->cooldown_until_ms = 0;
    }
    a->need_redraw = true;
}

static void *worker_loop(void *arg) {
    struct app *a = arg;

    for (;;) {
        enum { JOB_ARM, JOB_DISARM, JOB_FORCE_OFF } job = JOB_DISARM;
        uint64_t seq = 0;

        pthread_mutex_lock(&a->mu);
        while (!a->exit_worker) {
            if (a->stage == STAGE_IDLE && a->target_pressed) {
                a->stage = STAGE_ARMING;
                a->stage_seq = a->seq;
                job = JOB_ARM;
                seq = a->seq;
                break;
            }
            if (a->stage == STAGE_DISARM) {
                if (!a->delay_disarm || a->target_pressed) {
                    job = JOB_DISARM;
                    break;
                }
                struct timespec dl = add_ms(a->stage_since, DISARM_COMMIT_DELAY_MS);
                if (pthread_cond_timedwait(&a->cv, &a->mu, &dl) == ETIMEDOUT) {
                    job = JOB_DISARM;
                    break;
                }
                continue;
            }
            if (is_waiting_on_frame(a->stage)) {
                struct timespec dl = add_ms(a->stage_since, FRAME_WAIT_TIMEOUT_MS);
                if (pthread_cond_timedwait(&a->cv, &a->mu, &dl) == ETIMEDOUT) {
                    job = JOB_FORCE_OFF;
                    break;
                }
                continue;
            }
            pthread_cond_wait(&a->cv, &a->mu);
        }
        if (a->exit_worker) {
            pthread_mutex_unlock(&a->mu);
            return NULL;
        }
        pthread_mutex_unlock(&a->mu);

        if (job == JOB_ARM) {
            write_sysfs(DIMLAYER_PATH, "1");
            write_sysfs(FP_PRESS_PATH, "1");
            int raw_alpha = read_sysfs_int(DIM_ALPHA_PATH);
            double alpha = (raw_alpha > 0 && raw_alpha <= 255) ? (double)raw_alpha / 255.0 : -1.0;

            bool cancelled = false;
            pthread_mutex_lock(&a->mu);
            cancelled = a->exit_worker || !a->target_pressed || a->seq != seq;
            if (cancelled) {
                a->stage = STAGE_DISARM;
                a->delay_disarm = false;
            } else {
                if (alpha > 0.0)
                    a->mask_alpha = alpha;
                a->stage = STAGE_WAIT_ON;
                a->stage_seq = seq;
                a->stage_since = now_mono();
                a->want_mask = true;
                a->mask_req_seq++;
            }
            pthread_mutex_unlock(&a->mu);

            if (cancelled) {
                write_sysfs(DIMLAYER_PATH, "0");
                write_sysfs(FP_PRESS_PATH, "0");
                pthread_mutex_lock(&a->mu);
                a->hbm_on = false;
                a->stage = STAGE_IDLE;
                pthread_mutex_unlock(&a->mu);
                wake_main(a);
            } else {
                wake_main(a);
            }
        } else if (job == JOB_DISARM) {
            write_sysfs(DIMLAYER_PATH, "0");
            write_sysfs(FP_PRESS_PATH, "0");
            pthread_mutex_lock(&a->mu);
            a->delay_disarm = false;
            a->stage = STAGE_IDLE;
            pthread_mutex_unlock(&a->mu);
            wake_main(a);
        } else {
            pthread_mutex_lock(&a->mu);
            if (!is_waiting_on_frame(a->stage)) {
                pthread_mutex_unlock(&a->mu);
                continue;
            }
            a->target_pressed = false;
            a->stage = STAGE_DISARM;
            a->delay_disarm = true;
            a->stage_since = now_mono();
            a->want_mask = false;
            a->mask_req_seq++;
            pthread_mutex_unlock(&a->mu);

            write_sysfs(HBM_PATH, "0");
            write_sysfs(DIMLAYER_PATH, "0");

            pthread_mutex_lock(&a->mu);
            a->hbm_on = false;
            a->stage_since = now_mono();
            pthread_mutex_unlock(&a->mu);
            wake_main(a);
        }
    }
}

/* ---------- SHM buffers & pre-rendered Cairo assets ---------- */

static void shm_buf_release(void *data, struct wl_buffer *wl_buf) {
    (void)wl_buf;
    struct shm_buf *b = data;
    b->busy = false;
}

static const struct wl_buffer_listener shm_buf_listener = {
    .release = shm_buf_release,
};

static void destroy_shm_bufs(struct app *a) {
    for (int i = 0; i < 2; i++) {
        if (a->bufs[i].wl_buf)
            wl_buffer_destroy(a->bufs[i].wl_buf);
        if (a->bufs[i].data && a->bufs[i].data != MAP_FAILED)
            munmap(a->bufs[i].data, a->bufs[i].size);
        memset(&a->bufs[i], 0, sizeof(a->bufs[i]));
    }
}

static bool create_shm_buf(struct app *a, struct shm_buf *b, int w, int h) {
    int stride = w * 4;
    size_t sz = (size_t)stride * (size_t)h;
    int fd = memfd_create("sm7125-udfps", MFD_CLOEXEC);
    if (fd < 0)
        return false;
    if (ftruncate(fd, (off_t)sz) < 0) {
        close(fd);
        return false;
    }
    void *ptr = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return false;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)sz);
    if (!pool) {
        close(fd);
        munmap(ptr, sz);
        return false;
    }
    b->wl_buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!b->wl_buf) {
        munmap(ptr, sz);
        return false;
    }
    wl_buffer_add_listener(b->wl_buf, &shm_buf_listener, b);
    b->data = ptr;
    b->size = sz;
    b->width = w;
    b->height = h;
    b->busy = false;
    return true;
}

static void destroy_assets(struct app *a) {
    if (a->surf_ring) {
        cairo_surface_destroy(a->surf_ring);
        a->surf_ring = NULL;
    }
    if (a->surf_pressed) {
        cairo_surface_destroy(a->surf_pressed);
        a->surf_pressed = NULL;
    }
    if (a->surf_mask) {
        cairo_surface_destroy(a->surf_mask);
        a->surf_mask = NULL;
    }
}

static void rebuild_assets(struct app *a, int sz) {
    destroy_assets(a);
    double c = sz * 0.5;
    double r = (double)a->sensor_r;
    double lw = fmax(2.0, round(r * 0.06));

    /* Idle unpressed ring (matches UdfpsOverlay.qml) */
    a->surf_ring = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sz, sz);
    cairo_t *cr = cairo_create(a->surf_ring);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_arc(cr, c, c, r - lw * 0.5, 0, 2.0 * M_PI);
    cairo_set_source_rgba(cr, 0, 0, 0, 0x44 / 255.0);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0xe6 / 255.0);
    cairo_set_line_width(cr, lw);
    cairo_stroke(cr);
    cairo_destroy(cr);

    /* Pressed illumination spot */
    a->surf_pressed = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sz, sz);
    cr = cairo_create(a->surf_pressed);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    if (a->icon_src && cairo_surface_status(a->icon_src) == CAIRO_STATUS_SUCCESS) {
        int iw = cairo_image_surface_get_width(a->icon_src);
        int ih = cairo_image_surface_get_height(a->icon_src);
        if (iw > 0 && ih > 0) {
            cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
            double d = r * 2.0;
            cairo_translate(cr, c - r, c - r);
            cairo_scale(cr, d / (double)iw, d / (double)ih);
            cairo_set_source_surface(cr, a->icon_src, 0, 0);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
            cairo_paint(cr);
        }
    } else {
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        cairo_arc(cr, c, c, r, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, 1, 1, 1, 1);
        cairo_fill(cr);
    }
    cairo_destroy(cr);

    /* Solid black cutout-corner mask (composited at dim_alpha / 255) */
    a->surf_mask = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sz, sz);
    cr = cairo_create(a->surf_mask);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_set_source_rgba(cr, 0, 0, 0, 1);
    cairo_rectangle(cr, c - r, c - r, r * 2.0, r * 2.0);
    cairo_fill(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_DEST_OUT);
    cairo_arc(cr, c, c, fmax(1.0, r - 0.5), 0, 2.0 * M_PI);
    cairo_fill(cr);
    cairo_destroy(cr);
}

/* Map physical portrait sensor coordinates onto current rotated logical output. */
static void compute_overlay_geometry(struct app *a, int *out_left, int *out_top, int *out_log_sz, int *out_scale) {
    int scale = a->out_scale > 0 ? a->out_scale : 1;
    int px_w = a->out_w > 0 ? a->out_w : a->panel_w;
    int px_h = a->out_h > 0 ? a->out_h : a->panel_h;
    int sx = a->sensor_x;
    int sy = a->sensor_y;
    int tx = sx, ty = sy;

    switch (a->out_transform) {
    case WL_OUTPUT_TRANSFORM_90:
        tx = sy;
        ty = px_w - sx;
        break;
    case WL_OUTPUT_TRANSFORM_180:
        tx = px_w - sx;
        ty = px_h - sy;
        break;
    case WL_OUTPUT_TRANSFORM_270:
        tx = px_h - sy;
        ty = sx;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        tx = px_w - sx;
        ty = sy;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        tx = sy;
        ty = sx;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        tx = sx;
        ty = px_h - sy;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        tx = px_h - sy;
        ty = px_w - sx;
        break;
    default:
        tx = sx;
        ty = sy;
        break;
    }

    int d = a->sensor_r * 2;
    int log_sz = (d + scale - 1) / scale;
    int left = (tx - a->sensor_r) / scale;
    int top = (ty - a->sensor_r) / scale;
    *out_left = left;
    *out_top = top;
    *out_log_sz = log_sz;
    *out_scale = scale;
}

static void destroy_layer_surface(struct app *a) {
    if (a->frame_cb) {
        wl_callback_destroy(a->frame_cb);
        a->frame_cb = NULL;
    }
    if (a->layer_surface) {
        zwlr_layer_surface_v1_destroy(a->layer_surface);
        a->layer_surface = NULL;
    }
    if (a->surface) {
        wl_surface_destroy(a->surface);
        a->surface = NULL;
    }
    destroy_shm_bufs(a);
    destroy_assets(a);
    a->configured = false;
    a->buf_size = 0;
    a->logical_size = 0;
}

static void update_input_region(struct app *a) {
    if (!a->surface || !a->compositor)
        return;
    struct wl_region *reg = wl_compositor_create_region(a->compositor);
    if (a->fpd_active && a->logical_size > 0) {
        wl_region_add(reg, 0, 0, a->logical_size, a->logical_size);
    }
    wl_surface_set_input_region(a->surface, reg);
    wl_region_destroy(reg);
}

static void update_layer_geometry(struct app *a) {
    if (!a->layer_surface)
        return;
    int left, top, log_sz, scale;
    compute_overlay_geometry(a, &left, &top, &log_sz, &scale);
    a->buf_scale = scale;
    a->logical_size = log_sz;
    a->center_local_px = (log_sz * scale) / 2;
    zwlr_layer_surface_v1_set_size(a->layer_surface, (uint32_t)log_sz, (uint32_t)log_sz);
    zwlr_layer_surface_v1_set_anchor(a->layer_surface,
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_margin(a->layer_surface, top, 0, 0, left);
    zwlr_layer_surface_v1_set_exclusive_zone(a->layer_surface, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(a->layer_surface,
                                                     ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    update_input_region(a);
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
    set_pressed(a, false, false);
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
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "sm7125-udfps");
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

static void on_frame_done(void *data, struct wl_callback *cb, uint32_t time_ms) {
    (void)time_ms;
    struct app *a = data;
    wl_callback_destroy(cb);
    a->frame_cb = NULL;

    bool enable_hbm = false;
    bool disable_hbm = false;
    bool need_clean_swap = false;
    uint64_t action_seq = 0;

    pthread_mutex_lock(&a->mu);
    if (a->stage == STAGE_WAIT_ON && a->committed_mask && a->committed_seq == a->mask_req_seq) {
        if (a->target_pressed && a->seq == a->stage_seq) {
            enable_hbm = true;
            action_seq = a->stage_seq;
        } else {
            begin_off_locked(a);
        }
    } else if (a->stage == STAGE_WAIT_OFF && !a->committed_mask && a->committed_seq == a->mask_req_seq) {
        disable_hbm = true;
    } else if (a->stage == STAGE_WAIT_SWAP) {
        a->stage = STAGE_DISARM;
        a->delay_disarm = true;
        a->stage_since = now_mono();
        pthread_cond_signal(&a->cv);
    }
    pthread_mutex_unlock(&a->mu);

    if (enable_hbm) {
        write_sysfs(HBM_PATH, "1");
        pthread_mutex_lock(&a->mu);
        a->hbm_on = true;
        if (a->exit_worker || !a->target_pressed || a->seq != action_seq) {
            begin_off_locked(a);
        } else {
            a->stage = STAGE_ACTIVE;
        }
        pthread_cond_signal(&a->cv);
        pthread_mutex_unlock(&a->mu);
    } else if (disable_hbm) {
        write_sysfs(HBM_PATH, "0");
        write_sysfs(DIMLAYER_PATH, "0");
        pthread_mutex_lock(&a->mu);
        a->hbm_on = false;
        if (a->stage == STAGE_WAIT_OFF) {
            a->stage = STAGE_WAIT_SWAP;
            a->stage_since = now_mono();
            need_clean_swap = true;
        }
        pthread_cond_signal(&a->cv);
        pthread_mutex_unlock(&a->mu);
    }

    if (need_clean_swap)
        a->need_redraw = true;
}

static const struct wl_callback_listener frame_listener = {
    .done = on_frame_done,
};

static void render_frame(struct app *a) {
    bool want_mask = false;
    uint64_t req_seq = 0;
    double alpha = DEFAULT_MASK_ALPHA;
    enum stage st = STAGE_IDLE;

    pthread_mutex_lock(&a->mu);
    want_mask = a->want_mask;
    req_seq = a->mask_req_seq;
    alpha = a->mask_alpha;
    st = a->stage;
    pthread_mutex_unlock(&a->mu);

    if (!a->fpd_active && st == STAGE_IDLE && !want_mask) {
        destroy_layer_surface(a);
        a->need_redraw = false;
        return;
    }

    if (!ensure_layer_surface(a) || !a->configured)
        return;

    int sz = a->logical_size * a->buf_scale;
    if (sz <= 0)
        return;
    if (sz != a->buf_size) {
        destroy_shm_bufs(a);
        if (!create_shm_buf(a, &a->bufs[0], sz, sz) || !create_shm_buf(a, &a->bufs[1], sz, sz)) {
            destroy_shm_bufs(a);
            return;
        }
        rebuild_assets(a, sz);
        a->buf_size = sz;
    }

    struct shm_buf *b = !a->bufs[0].busy ? &a->bufs[0] : (!a->bufs[1].busy ? &a->bufs[1] : NULL);
    if (!b)
        return;

    bool in_cooldown = (now_mono_ms() < a->cooldown_until_ms);
    bool show_ring = a->fpd_active && !a->ui_pressed && !want_mask && !in_cooldown;
    bool show_pressed = (a->fpd_active && a->ui_pressed) || want_mask;

    cairo_surface_t *dst = cairo_image_surface_create_for_data(
        b->data, CAIRO_FORMAT_ARGB32, sz, sz, sz * 4);
    cairo_t *cr = cairo_create(dst);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    if (show_ring && a->surf_ring) {
        cairo_set_source_surface(cr, a->surf_ring, 0, 0);
        cairo_paint(cr);
    }
    if (show_pressed && a->surf_pressed) {
        cairo_set_source_surface(cr, a->surf_pressed, 0, 0);
        cairo_paint(cr);
    }
    if (want_mask && a->surf_mask) {
        cairo_set_source_surface(cr, a->surf_mask, 0, 0);
        cairo_paint_with_alpha(cr, alpha);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(dst);

    b->busy = true;
    wl_surface_set_buffer_scale(a->surface, a->buf_scale);
    wl_surface_attach(a->surface, b->wl_buf, 0, 0);
    wl_surface_damage_buffer(a->surface, 0, 0, sz, sz);
    update_input_region(a);

    pthread_mutex_lock(&a->mu);
    a->committed_mask = want_mask;
    a->committed_seq = req_seq;
    pthread_mutex_unlock(&a->mu);

    if (a->frame_cb) {
        wl_callback_destroy(a->frame_cb);
        a->frame_cb = NULL;
    }
    if (is_waiting_on_frame(st)) {
        a->frame_cb = wl_surface_frame(a->surface);
        wl_callback_add_listener(a->frame_cb, &frame_listener, a);
    }
    wl_surface_commit(a->surface);
    a->need_redraw = false;
}

/* ---------- Wayland input & output listeners ---------- */

static bool point_in_sensor(struct app *a, wl_fixed_t fx, wl_fixed_t fy) {
    double px = wl_fixed_to_double(fx) * (double)a->buf_scale;
    double py = wl_fixed_to_double(fy) * (double)a->buf_scale;
    double dx = px - (double)a->center_local_px;
    double dy = py - (double)a->center_local_px;
    double r = (double)a->sensor_r;
    return (dx * dx + dy * dy) <= (r * r);
}

static void touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                       struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t;
    (void)serial;
    (void)time;
    struct app *a = data;
    if (!a->fpd_active || surface != a->surface || a->active_touch_id >= 0)
        return;
    if (point_in_sensor(a, x, y)) {
        a->active_touch_id = id;
        set_pressed(a, true, true);
    }
}

static void touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id) {
    (void)t;
    (void)serial;
    (void)time;
    struct app *a = data;
    if (id == a->active_touch_id) {
        a->active_touch_id = -1;
        set_pressed(a, false, true);
    }
}

static void touch_motion(void *data, struct wl_touch *t, uint32_t time,
                         int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t;
    (void)time;
    struct app *a = data;
    if (id == a->active_touch_id && !point_in_sensor(a, x, y)) {
        a->active_touch_id = -1;
        set_pressed(a, false, true);
    }
}

static void touch_frame(void *data, struct wl_touch *t) { (void)data; (void)t; }

static void touch_cancel(void *data, struct wl_touch *t) {
    (void)t;
    struct app *a = data;
    if (a->active_touch_id >= 0) {
        a->active_touch_id = -1;
        set_pressed(a, false, true);
    }
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down,
    .up = touch_up,
    .motion = touch_motion,
    .frame = touch_frame,
    .cancel = touch_cancel,
};

static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)serial;
    struct app *a = data;
    if (surface == a->surface) {
        a->pointer_x = wl_fixed_to_double(x);
        a->pointer_y = wl_fixed_to_double(y);
    }
}

static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface) {
    (void)p; (void)serial; (void)surface;
    struct app *a = data;
    if (a->pointer_down) {
        a->pointer_down = false;
        set_pressed(a, false, true);
    }
}

static void ptr_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)time;
    struct app *a = data;
    a->pointer_x = wl_fixed_to_double(x);
    a->pointer_y = wl_fixed_to_double(y);
    if (a->pointer_down && !point_in_sensor(a, x, y)) {
        a->pointer_down = false;
        set_pressed(a, false, true);
    }
}

static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                       uint32_t button, uint32_t state) {
    (void)p; (void)serial; (void)time; (void)button;
    struct app *a = data;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED && a->fpd_active) {
        if (point_in_sensor(a, wl_fixed_from_double(a->pointer_x),
                            wl_fixed_from_double(a->pointer_y))) {
            a->pointer_down = true;
            set_pressed(a, true, true);
        }
    } else if (state == WL_POINTER_BUTTON_STATE_RELEASED && a->pointer_down) {
        a->pointer_down = false;
        set_pressed(a, false, true);
    }
}

static void ptr_axis(void *data, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v) {
    (void)data; (void)p; (void)t; (void)axis; (void)v;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = ptr_enter,
    .leave = ptr_leave,
    .motion = ptr_motion,
    .button = ptr_button,
    .axis = ptr_axis,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    struct app *a = data;
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !a->touch) {
        a->touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(a->touch, &touch_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && a->touch) {
        wl_touch_destroy(a->touch);
        a->touch = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(a->pointer, &pointer_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && a->pointer) {
        wl_pointer_destroy(a->pointer);
        a->pointer = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_caps,
    .name = seat_name,
};

static void output_geom(void *data, struct wl_output *o, int32_t x, int32_t y,
                        int32_t pw, int32_t ph, int32_t sub, const char *make,
                        const char *model, int32_t transform) {
    (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)model;
    struct app *a = data;
    a->out_transform = transform;
    if (a->layer_surface) {
        update_layer_geometry(a);
        a->need_redraw = true;
    }
}

static void output_mode(void *data, struct wl_output *o, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh) {
    (void)o; (void)refresh;
    struct app *a = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        a->out_w = w;
        a->out_h = h;
        if (a->layer_surface) {
            update_layer_geometry(a);
            a->need_redraw = true;
        }
    }
}

static void output_done(void *data, struct wl_output *o) { (void)data; (void)o; }

static void output_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    struct app *a = data;
    if (factor > 0) {
        a->out_scale = factor;
        if (a->layer_surface) {
            update_layer_geometry(a);
            a->need_redraw = true;
        }
    }
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geom,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver) {
    struct app *a = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        a->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        a->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && !a->seat) {
        a->seat = wl_registry_bind(reg, name, &wl_seat_interface, ver < 4 ? ver : 4);
        wl_seat_add_listener(a->seat, &seat_listener, a);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && !a->output) {
        a->output = wl_registry_bind(reg, name, &wl_output_interface, ver < 2 ? ver : 2);
        wl_output_add_listener(a->output, &output_listener, a);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        a->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
    }
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

/* ---------- D-Bus tracking for org.droidian.fingerprint ---------- */

static void apply_fpd_state(struct app *a, const char *state) {
    bool active = is_active_state(state);
    if (a->fpd_active == active)
        return;
    a->fpd_active = active;
    if (!active) {
        a->active_touch_id = -1;
        a->pointer_down = false;
        set_pressed(a, false, false);
    } else {
        a->cooldown_until_ms = 0;
        a->need_redraw = true;
    }
}

static void query_initial_fpd_state(struct app *a) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(a->bus, FPD_SERVICE, FPD_PATH, FPD_IFACE,
                               "GetState", &err, &reply, "");
    if (r >= 0) {
        const char *state = NULL;
        if (sd_bus_message_read(reply, "s", &state) >= 0)
            apply_fpd_state(a, state);
    }
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
}

static int on_fpd_state_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    struct app *a = userdata;
    const char *state = NULL;
    if (sd_bus_message_read(m, "s", &state) >= 0)
        apply_fpd_state(a, state);
    return 0;
}

static int on_fpd_terminal_event(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)m; (void)ret_err;
    struct app *a = userdata;
    a->active_touch_id = -1;
    a->pointer_down = false;
    set_pressed(a, false, false);
    return 0;
}

static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    struct app *a = userdata;
    const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) >= 0 &&
        strcmp(name, FPD_SERVICE) == 0) {
        if (!new_owner || new_owner[0] == '\0')
            apply_fpd_state(a, "FPSTATE_IDLE");
        else
            query_initial_fpd_state(a);
    }
    return 0;
}

static bool setup_dbus(struct app *a) {
    if (sd_bus_open_system(&a->bus) < 0)
        return false;
    sd_bus_match_signal(a->bus, NULL, FPD_SERVICE, FPD_PATH, FPD_IFACE,
                        "StateChanged", on_fpd_state_changed, a);
    sd_bus_match_signal(a->bus, NULL, FPD_SERVICE, FPD_PATH, FPD_IFACE,
                        "Identified", on_fpd_terminal_event, a);
    sd_bus_match_signal(a->bus, NULL, FPD_SERVICE, FPD_PATH, FPD_IFACE,
                        "Added", on_fpd_terminal_event, a);
    sd_bus_match_signal(a->bus, NULL, FPD_SERVICE, FPD_PATH, FPD_IFACE,
                        "Aborted", on_fpd_terminal_event, a);
    sd_bus_match_signal(a->bus, NULL, FPD_SERVICE, FPD_PATH, FPD_IFACE,
                        "Failed", on_fpd_terminal_event, a);
    sd_bus_match_signal(a->bus, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                        "org.freedesktop.DBus", "NameOwnerChanged",
                        on_name_owner_changed, a);
    query_initial_fpd_state(a);
    return true;
}

int main(void) {
    struct app a;
    memset(&a, 0, sizeof(a));
    a.active_touch_id = -1;
    a.out_scale = 1;
    a.mask_alpha = DEFAULT_MASK_ALPHA;

    load_config(&a);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    a.sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    a.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (a.sig_fd < 0 || a.wake_fd < 0)
        return 1;

    pthread_condattr_t cattr;
    pthread_mutex_init(&a.mu, NULL);
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&a.cv, &cattr);
    pthread_condattr_destroy(&cattr);

    a.icon_src = cairo_image_surface_create_from_png(PRESSED_ICON_PATH);

    a.display = wl_display_connect(NULL);
    if (!a.display) {
        fprintf(stderr, "sm7125-udfpsd: failed to connect to Wayland display\n");
        goto out;
    }
    a.registry = wl_display_get_registry(a.display);
    wl_registry_add_listener(a.registry, &reg_listener, &a);
    wl_display_roundtrip(a.display);
    wl_display_roundtrip(a.display);
    if (!a.compositor || !a.shm || !a.layer_shell) {
        fprintf(stderr, "sm7125-udfpsd: missing required Wayland globals (zwlr_layer_shell_v1)\n");
        goto out;
    }

    if (!setup_dbus(&a)) {
        fprintf(stderr, "sm7125-udfpsd: failed to connect to system D-Bus\n");
        goto out;
    }

    /* Reset any stale HBM/dimlayer left over from a previous crash */
    write_sysfs(HBM_PATH, "0");
    write_sysfs(DIMLAYER_PATH, "0");
    write_sysfs(FP_PRESS_PATH, "0");

    if (pthread_create(&a.worker, NULL, worker_loop, &a) == 0)
        a.worker_started = true;
    else
        goto out;

    while (!a.quit) {
        if (a.need_redraw)
            render_frame(&a);

        while (wl_display_prepare_read(a.display) != 0)
            wl_display_dispatch_pending(a.display);
        if (wl_display_flush(a.display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(a.display);
            break;
        }

        int timeout_ms = -1;
        if (a.cooldown_until_ms > 0) {
            int64_t rem = a.cooldown_until_ms - now_mono_ms();
            timeout_ms = rem > 0 ? (int)rem : 0;
        }

        uint64_t bus_usec = UINT64_MAX;
        if (sd_bus_get_timeout(a.bus, &bus_usec) >= 0 && bus_usec != UINT64_MAX) {
            int64_t bus_ms = (int64_t)(bus_usec / 1000ULL);
            int64_t now_us = (int64_t)now_mono_ms() * 1000LL;
            int64_t rel_ms = (bus_ms > now_us / 1000LL) ? (bus_ms - now_us / 1000LL) : 0;
            if (rel_ms > INT_MAX)
                rel_ms = INT_MAX;
            if (timeout_ms < 0 || rel_ms < timeout_ms)
                timeout_ms = (int)rel_ms;
        }

        int r = sd_bus_get_fd(a.bus);
        if (r < 0) {
            wl_display_cancel_read(a.display);
            fprintf(stderr, "sm7125-udfpsd: sd_bus_get_fd failed: %d\n", r);
            break;
        }
        struct pollfd fds[4] = {
            {.fd = wl_display_get_fd(a.display), .events = POLLIN},
            {.fd = r, .events = (short)sd_bus_get_events(a.bus)},
            {.fd = a.wake_fd, .events = POLLIN},
            {.fd = a.sig_fd, .events = POLLIN},
        };

        int pr = poll(fds, 4, timeout_ms);
        if (pr >= 0 && (fds[0].revents & (POLLERR | POLLHUP))) {
            wl_display_cancel_read(a.display);
            break;
        }
        if (pr >= 0 && (fds[0].revents & POLLIN)) {
            if (wl_display_read_events(a.display) < 0 || wl_display_dispatch_pending(a.display) < 0)
                break;
        } else {
            wl_display_cancel_read(a.display);
        }

        if (pr >= 0 && fds[2].revents) {
            drain_wake(&a);
            a.need_redraw = true;
        }

        if (pr >= 0 && (fds[1].revents & (POLLERR | POLLHUP))) {
            fprintf(stderr, "sm7125-udfpsd: system D-Bus disconnected\n");
            break;
        }
        if (pr >= 0) {
            int br;
            while ((br = sd_bus_process(a.bus, NULL)) > 0) {
            }
            if (br < 0) {
                fprintf(stderr, "sm7125-udfpsd: sd_bus_process failed: %d\n", br);
                break;
            }
        }

        if (pr >= 0 && (fds[3].revents & POLLIN)) {
            struct signalfd_siginfo si;
            while (read(a.sig_fd, &si, sizeof(si)) > 0) {
                if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT)
                    a.quit = true;
            }
        }

        if (a.cooldown_until_ms > 0 && now_mono_ms() >= a.cooldown_until_ms) {
            a.cooldown_until_ms = 0;
            a.need_redraw = true;
        }
    }

out:
    if (a.worker_started) {
        pthread_mutex_lock(&a.mu);
        a.exit_worker = true;
        a.target_pressed = false;
        a.seq++;
        a.mask_req_seq++;
        a.stage = STAGE_IDLE;
        pthread_cond_signal(&a.cv);
        pthread_mutex_unlock(&a.mu);
        pthread_join(a.worker, NULL);
    }

    write_sysfs(HBM_PATH, "0");
    write_sysfs(DIMLAYER_PATH, "0");
    write_sysfs(FP_PRESS_PATH, "0");

    destroy_layer_surface(&a);
    if (a.icon_src)
        cairo_surface_destroy(a.icon_src);
    if (a.bus)
        sd_bus_unref(a.bus);
    if (a.touch)
        wl_touch_destroy(a.touch);
    if (a.pointer)
        wl_pointer_destroy(a.pointer);
    if (a.seat)
        wl_seat_destroy(a.seat);
    if (a.output)
        wl_output_destroy(a.output);
    if (a.layer_shell)
        zwlr_layer_shell_v1_destroy(a.layer_shell);
    if (a.shm)
        wl_shm_destroy(a.shm);
    if (a.compositor)
        wl_compositor_destroy(a.compositor);
    if (a.registry)
        wl_registry_destroy(a.registry);
    if (a.display)
        wl_display_disconnect(a.display);
    if (a.wake_fd >= 0)
        close(a.wake_fd);
    if (a.sig_fd >= 0)
        close(a.sig_fd);
    pthread_cond_destroy(&a.cv);
    pthread_mutex_destroy(&a.mu);
    return 0;
}
