/* webos-earc-overlay — instant native Wayland + LS2 eARC volume overlay */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <string>
#include <vector>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <glib.h>
#include <glib-unix.h>
#include <json-c/json.h>
#include <luna-service2/lunaservice.h>
#include <signal.h>
#include <wayland-client.h>
#include "webos-shell-client-protocol.h"
#include "sonos_upnp.h"

#define APPID "com.impecabel.sonososd"
#define APP_DIR "/media/developer/apps/usr/palm/applications/" APPID
#define APP_BIN APP_DIR "/webos-sonos-osd"
#define INIT_SCRIPT "/var/lib/webosbrew/init.d/90-webos-sonos-osd"
#define KEYBINDS_DIR "/home/root/.config/lginputhook"
#define KEYBINDS_PATH "/home/root/.config/lginputhook/keybinds.json"
#define LOGF  "/tmp/webos-sonos-osd.log"
#define KEY_REMAP_VOLUP   1236
#define KEY_REMAP_VOLDOWN 1237
#define KEY_REMAP_MUTE    1238
#define W     1920
#define H     1080

static void logmsg(const char *fmt, ...) {
    FILE *f = fopen(LOGF, "a");
    if (!f) return;
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_now);
    fprintf(f, "[%s] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

/* --- Wayland globals --- */
static struct wl_display *dpy;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_webos_shell *webos_shell;
static struct wl_shell *wl_shell_legacy;
static struct wl_surface *surface;
static struct wl_webos_shell_surface *shell_surface;
static struct wl_shell_surface *legacy_shell_surface;
static struct wl_buffer *blank_buffer;
static struct wl_buffer *draw_buffer[2];
static uint32_t *draw_pixels[2];
static int cur_buf = 0;
static int running = 1;

/* --- FreeType2 --- */
static FT_Library g_ft = NULL;
static FT_Face g_face_num = NULL;
static FT_Face g_face_sub = NULL;

/* --- eARC state --- */
static LSHandle *ls = NULL;
static bool g_is_arc_output = false;
static bool g_has_master = false;
static int g_master_vol = -1;
static bool g_muted = false;
static int g_arc_vol = -1;
static int g_last_confirmed_arc = -1;
static int g_arc_step = 2;
static long long g_ignore_arc_until_ms = 0;
static long long g_last_input_ms = 0;
static long long g_last_ev1_ms = 0;
static int g_last_ev1_code = 0;
static int g_pending_opt_steps = 0;
static int g_tx_since_rx = 0;
static int g_last_input_dir = 0;
static bool g_has_evdev = false;
static bool g_direct_sonos = false;
static long long g_last_direct_cmd_ms = 0;
static long long g_last_direct_rep_ms = 0;
static SonosClient g_sonos;
static bool g_sonos_logged = false;
static GMainLoop *g_loop = NULL;
static int g_target_vol = 0;
static bool g_target_mute = false;
static double g_anim_vol = 0.0;
static double g_anim_alpha = 0.0;
static bool g_showing = false;
static bool g_native_vol_visible = false;
static guint g_hide_timer_id = 0;
static guint g_settle_timer_id = 0;
static guint g_anim_timer_id = 0;
static long long g_settle_until_ms = 0;

static long long now_ms() {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
}

/* Pill geometry (bottom-right, translucent native webOS style) */
static char g_ui_style = 'f';
static const int BOX_W = 180;
static const int BOX_H = 280;
static const int BOX_X = W - 62 - BOX_W;
static const int BOX_Y = H - 62 - BOX_H;
static const int DIRTY_PAD = 14;

/* --- Software SDF + FreeType2 renderer --- */
struct Color { uint8_t r, g, b, a; };

static inline void blend_px(uint32_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    if (a == 255) {
        *dst = ((uint32_t)255 << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        return;
    }
    uint32_t d = *dst;
    uint32_t da = (d >> 24) & 0xFF;
    uint32_t dr = (d >> 16) & 0xFF;
    uint32_t dg = (d >> 8) & 0xFF;
    uint32_t db = d & 0xFF;
    uint32_t inv = 255 - a;
    uint32_t oa = a + (da * inv + 127) / 255;
    uint32_t or_ = (r * a + dr * inv + 127) / 255;
    uint32_t og = (g * a + dg * inv + 127) / 255;
    uint32_t ob = (b * a + db * inv + 127) / 255;
    *dst = (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

static inline float sd_round_box(float px, float py, float hx, float hy, float r) {
    float qx = fabsf(px) - hx + r;
    float qy = fabsf(py) - hy + r;
    float ox = qx > 0 ? qx : 0;
    float oy = qy > 0 ? qy : 0;
    float m = qx > qy ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + (m < 0 ? m : 0) - r;
}

static void draw_round_rect(uint32_t *pixels, double x, double y, double w, double h, double r,
                            Color fill, Color border, double border_w) {
    float cx = (float)(x + w * 0.5);
    float cy = (float)(y + h * 0.5);
    float hx = (float)(w * 0.5);
    float hy = (float)(h * 0.5);
    float rad = (float)std::min(r, std::min(w, h) * 0.5);
    float bw = (float)border_w;

    int x0 = std::max(0, (int)floor(x - bw - 2));
    int y0 = std::max(0, (int)floor(y - bw - 2));
    int x1 = std::min(W - 1, (int)ceil(x + w + bw + 2));
    int y1 = std::min(H - 1, (int)ceil(y + h + bw + 2));

    for (int py = y0; py <= y1; py++) {
        uint32_t *row = pixels + py * W;
        float dy = (py + 0.5f) - cy;
        for (int px = x0; px <= x1; px++) {
            float dx = (px + 0.5f) - cx;
            float d = sd_round_box(dx, dy, hx, hy, rad);
            if (fill.a > 0) {
                float cov = std::min(1.0f, std::max(0.0f, 0.5f - d));
                if (cov > 0.0f) {
                    blend_px(&row[px], fill.r, fill.g, fill.b, (uint8_t)(fill.a * cov + 0.5f));
                }
            }
            if (border.a > 0 && bw > 0.0f) {
                float bd = fabsf(d) - bw * 0.5f;
                float cov = std::min(1.0f, std::max(0.0f, 0.5f - bd));
                if (cov > 0.0f) {
                    blend_px(&row[px], border.r, border.g, border.b, (uint8_t)(border.a * cov + 0.5f));
                }
            }
        }
    }
}

static double measure_text(FT_Face f, int px_size, const char *txt) {
    if (!f) return strlen(txt) * px_size * 0.55;
    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)px_size);
    double adv = 0;
    for (const char *p = txt; *p; p++) {
        if (FT_Load_Char(f, (unsigned char)*p, FT_LOAD_DEFAULT) == 0)
            adv += f->glyph->advance.x / 64.0;
    }
    return adv;
}

static void draw_text(uint32_t *pixels, FT_Face f, int px_size, const char *txt,
                      double x, double baseline_y, Color c) {
    if (!f) return;
    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)px_size);
    double pen_x = x;
    for (const char *p = txt; *p; p++) {
        if (FT_Load_Char(f, (unsigned char)*p, FT_LOAD_RENDER) != 0) continue;
        FT_GlyphSlot g = f->glyph;
        int gx = (int)round(pen_x) + g->bitmap_left;
        int gy = (int)round(baseline_y) - g->bitmap_top;
        int bw = (int)g->bitmap.width;
        int bh = (int)g->bitmap.rows;
        for (int row = 0; row < bh; row++) {
            int dy = gy + row;
            if (dy < 0 || dy >= H) continue;
            for (int col = 0; col < bw; col++) {
                int dx = gx + col;
                if (dx < 0 || dx >= W) continue;
                uint8_t ga = g->bitmap.buffer[row * g->bitmap.pitch + col];
                if (ga == 0) continue;
                uint8_t a = (uint8_t)((ga * c.a + 127) / 255);
                blend_px(&pixels[dy * W + dx], c.r, c.g, c.b, a);
            }
        }
        pen_x += g->advance.x / 64.0;
    }
}

static double measure_tabular_cell(FT_Face f, int px_size) {
    if (!f) return px_size * 0.58;
    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)px_size);
    double max_adv = 0;
    for (char ch = '0'; ch <= '9'; ch++) {
        if (FT_Load_Char(f, (unsigned char)ch, FT_LOAD_DEFAULT) == 0) {
            double adv = f->glyph->advance.x / 64.0;
            if (adv > max_adv) max_adv = adv;
        }
    }
    return max_adv > 0 ? max_adv : px_size * 0.58;
}

static void draw_text_tabular(uint32_t *pixels, FT_Face f, int px_size, const char *txt,
                              double x, double baseline_y, Color c, double cell_w) {
    if (!f) return;
    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)px_size);
    double cell_x = x;
    for (const char *p = txt; *p; p++) {
        if (FT_Load_Char(f, (unsigned char)*p, FT_LOAD_RENDER) == 0) {
            FT_GlyphSlot g = f->glyph;
            double adv = g->advance.x / 64.0;
            double pen_x = cell_x + (cell_w - adv) * 0.5;
            int gx = (int)round(pen_x) + g->bitmap_left;
            int gy = (int)round(baseline_y) - g->bitmap_top;
            int bw = (int)g->bitmap.width;
            int bh = (int)g->bitmap.rows;
            for (int row = 0; row < bh; row++) {
                int dy = gy + row;
                if (dy < 0 || dy >= H) continue;
                for (int col = 0; col < bw; col++) {
                    int dx = gx + col;
                    if (dx < 0 || dx >= W) continue;
                    uint8_t ga = g->bitmap.buffer[row * g->bitmap.pitch + col];
                    if (ga == 0) continue;
                    uint8_t a = (uint8_t)((ga * c.a + 127) / 255);
                    blend_px(&pixels[dy * W + dx], c.r, c.g, c.b, a);
                }
            }
        }
        cell_x += cell_w;
    }
}

static void draw_ring_arc(uint32_t *pixels, double cx, double cy, double r_mid,
                          double half_thick, double start_deg, double end_deg, Color col) {
    if (col.a == 0 || end_deg <= start_deg) return;
    int x0 = std::max(0, (int)floor(cx - r_mid - half_thick - 3));
    int y0 = std::max(0, (int)floor(cy - r_mid - half_thick - 3));
    int x1 = std::min(W - 1, (int)ceil(cx + r_mid + half_thick + 3));
    int y1 = std::min(H - 1, (int)ceil(cy + r_mid + half_thick + 3));
    const double rad2deg = 180.0 / 3.14159265358979323846;
    double sa = start_deg / rad2deg;
    double ea = end_deg / rad2deg;
    double sx = cx + r_mid * cos(sa), sy = cy + r_mid * sin(sa);
    double ex = cx + r_mid * cos(ea), ey = cy + r_mid * sin(ea);

    for (int py = y0; py <= y1; py++) {
        uint32_t *row = pixels + py * W;
        double dy = (py + 0.5) - cy;
        for (int px = x0; px <= x1; px++) {
            double dx = (px + 0.5) - cx;
            double dist = sqrt(dx * dx + dy * dy);
            double d_ring = fabs(dist - r_mid) - half_thick;
            if (d_ring > 1.2) continue;
            double ang = atan2(dy, dx) * rad2deg;
            if (ang < 0) ang += 360.0;
            /* Normalize relative to start_deg */
            double rel = ang - start_deg;
            while (rel < 0) rel += 360.0;
            while (rel >= 360.0) rel -= 360.0;
            double span = end_deg - start_deg;
            double d;
            if (rel <= span) {
                d = d_ring;
            } else {
                double d1 = hypot((px + 0.5) - sx, (py + 0.5) - sy) - half_thick;
                double d2 = hypot((px + 0.5) - ex, (py + 0.5) - ey) - half_thick;
                d = std::min(d1, d2);
            }
            if (d < 0.7f) {
                float cov = d <= -0.7f ? 1.0f : (0.7f - (float)d) / 1.4f;
                uint8_t a = (uint8_t)(col.a * cov);
                if (a > 0) blend_px(&row[px], col.r, col.g, col.b, a);
            }
        }
    }
}

static void draw_line_aa(uint32_t *pixels, double x1, double y1, double x2, double y2,
                         double half_thick, Color col) {
    if (col.a == 0) return;
    int bx0 = std::max(0, (int)floor(std::min(x1, x2) - half_thick - 2));
    int by0 = std::max(0, (int)floor(std::min(y1, y2) - half_thick - 2));
    int bx1 = std::min(W - 1, (int)ceil(std::max(x1, x2) + half_thick + 2));
    int by1 = std::min(H - 1, (int)ceil(std::max(y1, y2) + half_thick + 2));
    double vx = x2 - x1, vy = y2 - y1;
    double len2 = vx * vx + vy * vy;
    if (len2 < 1e-6) return;
    for (int py = by0; py <= by1; py++) {
        uint32_t *row = pixels + py * W;
        double qy = py + 0.5;
        for (int px = bx0; px <= bx1; px++) {
            double qx = px + 0.5;
            double t = ((qx - x1) * vx + (qy - y1) * vy) / len2;
            t = std::max(0.0, std::min(1.0, t));
            double d = hypot(qx - (x1 + t * vx), qy - (y1 + t * vy)) - half_thick;
            if (d < 0.7) {
                float cov = d <= -0.7 ? 1.0f : (float)((0.7 - d) / 1.4);
                uint8_t a = (uint8_t)(col.a * cov);
                if (a > 0) blend_px(&row[px], col.r, col.g, col.b, a);
            }
        }
    }
}

static void draw_speaker_icon(uint32_t *pixels, double cx, double cy, double s,
                              Color col, int waves, bool muted) {
    if (col.a == 0) return;
    /* 6-vertex speaker body silhouette (left box + trapezoid cone) */
    const double poly[6][2] = {
        {cx - 7.5 * s, cy - 3.2 * s},
        {cx - 3.8 * s, cy - 3.2 * s},
        {cx + 0.8 * s, cy - 6.8 * s},
        {cx + 0.8 * s, cy + 6.8 * s},
        {cx - 3.8 * s, cy + 3.2 * s},
        {cx - 7.5 * s, cy + 3.2 * s},
    };
    int bx0 = std::max(0, (int)floor(cx - 8.5 * s));
    int by0 = std::max(0, (int)floor(cy - 7.5 * s));
    int bx1 = std::min(W - 1, (int)ceil(cx + 2.0 * s));
    int by1 = std::min(H - 1, (int)ceil(cy + 7.5 * s));

    for (int py = by0; py <= by1; py++) {
        uint32_t *row = pixels + py * W;
        for (int px = bx0; px <= bx1; px++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++) {
                double qy = py + (sy + 0.5) * 0.25;
                for (int sx = 0; sx < 4; sx++) {
                    double qx = px + (sx + 0.5) * 0.25;
                    bool inside = false;
                    for (int i = 0, j = 5; i < 6; j = i++) {
                        double xi = poly[i][0], yi = poly[i][1];
                        double xj = poly[j][0], yj = poly[j][1];
                        if (((yi > qy) != (yj > qy)) &&
                            (qx < (xj - xi) * (qy - yi) / (yj - yi) + xi)) {
                            inside = !inside;
                        }
                    }
                    if (inside) hits++;
                }
            }
            if (hits > 0) {
                uint8_t a = (uint8_t)((col.a * hits + 8) / 16);
                if (a > 0) blend_px(&row[px], col.r, col.g, col.b, a);
            }
        }
    }

    if (muted) {
        draw_line_aa(pixels, cx + 3.6 * s, cy - 2.6 * s, cx + 8.4 * s, cy + 2.6 * s, 0.85 * s, col);
        draw_line_aa(pixels, cx + 3.6 * s, cy + 2.6 * s, cx + 8.4 * s, cy - 2.6 * s, 0.85 * s, col);
    } else {
        if (waves >= 1) {
            draw_ring_arc(pixels, cx + 0.5 * s, cy, 3.8 * s, 0.78 * s, 320.0, 400.0, col);
        }
        if (waves >= 2) {
            draw_ring_arc(pixels, cx + 0.5 * s, cy, 6.4 * s, 0.78 * s, 316.0, 404.0, col);
        }
        if (waves >= 3) {
            draw_ring_arc(pixels, cx + 0.5 * s, cy, 9.0 * s, 0.78 * s, 313.0, 407.0, col);
        }
    }
}

static void clear_dirty_rect(uint32_t *pixels) {
    int x0 = std::max(0, BOX_X - DIRTY_PAD);
    int y0 = std::max(0, BOX_Y - DIRTY_PAD);
    int x1 = std::min(W, BOX_X + BOX_W + DIRTY_PAD);
    int y1 = std::min(H, BOX_Y + BOX_H + DIRTY_PAD);
    size_t row_bytes = (size_t)(x1 - x0) * 4;
    for (int y = y0; y < y1; y++) {
        memset(pixels + y * W + x0, 0, row_bytes);
    }
}

static inline Color scale_alpha(Color c, double a) {
    c.a = (uint8_t)std::max(0.0, std::min(255.0, c.a * a));
    return c;
}

static void render_pill(double bar_vol, int num_vol, bool muted, double alpha) {
    int idx = 1 - cur_buf;
    if (!draw_pixels[idx] || !surface || !draw_buffer[idx]) return;
    uint32_t *px = draw_pixels[idx];
    clear_dirty_rect(px);

    Color none = {0, 0, 0, 0};
    Color bg = scale_alpha({44, 48, 56, 140}, alpha);
    Color fg = scale_alpha({246, 248, 252, 255}, alpha);
    Color track = scale_alpha({255, 255, 255, 48}, alpha);

    int shown_num = muted ? 0 : std::max(0, std::min(100, num_vol));
    double shown_bar = std::max(0.0, std::min(100.0, bar_vol));
    char num_buf[16];
    snprintf(num_buf, sizeof(num_buf), "%d", shown_num);

    if (g_ui_style == 'c') {
        /* C: Native LG +/- translucent pill with tabular number in the middle */
        double pw = 80.0, ph = 216.0;
        double x = W - 62.0 - pw, y = H - 62.0 - ph;
        draw_round_rect(px, x, y, pw, ph, 40, bg, none, 0);

        double cx = x + pw * 0.5;
        Color sym = scale_alpha({228, 232, 240, 235}, alpha);
        /* + icon at top */
        draw_round_rect(px, cx - 10, y + 40 - 1.5, 20, 3.0, 1.5, sym, none, 0);
        draw_round_rect(px, cx - 1.5, y + 40 - 10, 3.0, 20, 1.5, sym, none, 0);
        /* Number in middle */
        double cell_w = measure_tabular_cell(g_face_num, 34);
        double nw = strlen(num_buf) * cell_w;
        draw_text_tabular(px, g_face_num, 34, num_buf, cx - nw * 0.5, y + ph * 0.5 + 12.0, fg, cell_w);
        /* - icon at bottom */
        draw_round_rect(px, cx - 10, y + ph - 40 - 1.5, 20, 3.0, 1.5, sym, none, 0);
    } else if (g_ui_style == 'f') {
        /* F: Translucent circular progress ring + speaker icon in bottom arc gap */
        double pw = 148.0, ph = 148.0;
        double x = W - 62.0 - pw, y = H - 62.0 - ph;
        double cx = x + pw * 0.5, cy = y + ph * 0.5;
        draw_round_rect(px, x, y, pw, ph, 74, bg, none, 0);

        draw_ring_arc(px, cx, cy, 58.0, 3.0, 135.0, 405.0, track);
        if (!muted && shown_bar > 0.2) {
            double end_deg = 135.0 + 270.0 * (shown_bar / 100.0);
            draw_ring_arc(px, cx, cy, 58.0, 3.0, 135.0, end_deg, fg);
        }
        Color num_col = muted ? scale_alpha({246, 248, 252, 140}, alpha) : fg;
        double cell_w = measure_tabular_cell(g_face_num, 42);
        double nw = strlen(num_buf) * cell_w;
        draw_text_tabular(px, g_face_num, 42, num_buf, cx - nw * 0.5, cy + 8.0, num_col, cell_w);

        Color icon_col = muted
            ? scale_alpha({255, 110, 110, 235}, alpha)
            : scale_alpha({238, 242, 248, 235}, alpha);
        int waves = (shown_num > 66) ? 3 : (shown_num > 33 ? 2 : (shown_num > 0 ? 1 : 0));
        draw_speaker_icon(px, cx - 2.0, cy + 48.0, 1.80, icon_col, waves, muted);
    } else {
        /* A: Native LG vertical slider translucent pill */
        double pw = 82.0, ph = 248.0;
        double x = W - 62.0 - pw, y = H - 62.0 - ph;
        draw_round_rect(px, x, y, pw, ph, 41, bg, none, 0);

        double tw = 8.0, th = 138.0;
        double tx = x + (pw - tw) * 0.5;
        double ty = y + 28.0;
        draw_round_rect(px, tx, ty, tw, th, 4.0, track, none, 0);
        if (shown_bar > 0.2) {
            double fh = std::max(tw, th * (shown_bar / 100.0));
            draw_round_rect(px, tx, ty + th - fh, tw, fh, 4.0, fg, none, 0);
        }
        double cell_w = measure_tabular_cell(g_face_num, 32);
        double nw = strlen(num_buf) * cell_w;
        draw_text_tabular(px, g_face_num, 32, num_buf, x + (pw - nw) * 0.5, y + ph - 26.0, fg, cell_w);
    }

    wl_surface_attach(surface, draw_buffer[idx], 0, 0);
    wl_surface_damage(surface, 0, 0, W, H);
    wl_surface_commit(surface);
    if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
        logmsg("earc: wl_display_flush err=%d\n", errno);
    }
    int wlerr = wl_display_get_error(dpy);
    if (wlerr != 0) logmsg("earc: wl_display_get_error=%d\n", wlerr);
    cur_buf = idx;
}

static void attach_blank() {
    if (!surface) return;
    wl_surface_attach(surface, NULL, 0, 0);
    wl_surface_commit(surface);
    wl_display_flush(dpy);
}

static gboolean anim_tick_cb(gpointer data) {
    (void)data;
    double goal_alpha = g_showing ? 1.0 : 0.0;
    double goal_vol = g_target_mute ? 0.0 : (double)g_target_vol;

    if (g_showing) {
        g_anim_alpha = std::min(1.0, g_anim_alpha + 0.16);
    } else {
        g_anim_alpha = std::max(0.0, g_anim_alpha - 0.12);
    }

    double diff = goal_vol - g_anim_vol;
    if (fabs(diff) < 0.08) {
        g_anim_vol = goal_vol;
    } else {
        g_anim_vol += diff * 0.38;
    }

    if (!g_showing && g_anim_alpha <= 0.01) {
        g_anim_alpha = 0.0;
        attach_blank();
        g_anim_timer_id = 0;
        return FALSE;
    }

    render_pill(g_anim_vol, g_target_vol, g_target_mute, g_anim_alpha);

    if (g_showing && g_anim_alpha >= 0.999 && g_anim_vol == goal_vol) {
        g_anim_alpha = 1.0;
        g_anim_timer_id = 0;
        return FALSE;
    }
    return TRUE;
}

static void ensure_anim_running() {
    if (!g_anim_timer_id) {
        g_anim_timer_id = g_timeout_add(16, anim_tick_cb, NULL);
    }
}

static void hide_overlay_now() {
    g_showing = false;
    g_anim_alpha = 0.0;
    if (g_hide_timer_id) {
        g_source_remove(g_hide_timer_id);
        g_hide_timer_id = 0;
    }
    if (g_anim_timer_id) {
        g_source_remove(g_anim_timer_id);
        g_anim_timer_id = 0;
    }
    attach_blank();
}

static void hide_overlay() {
    if (!g_showing && g_anim_alpha <= 0.0) return;
    g_showing = false;
    ensure_anim_running();
}

static gboolean hide_timer_cb(gpointer data) {
    (void)data;
    g_hide_timer_id = 0;
    if (!g_native_vol_visible) {
        hide_overlay();
    }
    return FALSE;
}

static long long g_mute_suppress_until_ms = 0;

static void show_overlay(int vol, bool muted) {
    if (muted || now_ms() < g_mute_suppress_until_ms) {
        if (g_showing) hide_overlay_now();
        return;
    }
    bool was_hidden = (!g_showing && g_anim_alpha <= 0.01);
    g_target_vol = std::max(0, std::min(100, vol));
    g_target_mute = muted;
    g_showing = true;
    if (was_hidden) {
        g_anim_vol = muted ? 0.0 : (double)g_target_vol;
        g_anim_alpha = 0.25;
        render_pill(g_anim_vol, g_target_vol, g_target_mute, g_anim_alpha);
    }
    ensure_anim_running();

    if (g_hide_timer_id) {
        g_source_remove(g_hide_timer_id);
        g_hide_timer_id = 0;
    }
    if (!g_native_vol_visible) {
        g_hide_timer_id = g_timeout_add(1850, hide_timer_cb, NULL);
    }
}

/* --- Luna Service callbacks --- */
static bool g_cec_seen_rx = false;
static guint g_req_status_timer_id = 0;

static gboolean req_status_cb(gpointer data) {
    (void)data;
    g_req_status_timer_id = 0;
    if (ls && g_is_arc_output && g_tx_since_rx > 0) {
        LSError err;
        LSErrorInit(&err);
        if (!LSCallOneReply(ls, "luna://com.webos.service.eim/cec/sendRequestAudioStatus",
                            "{}", NULL, NULL, NULL, &err)) {
            LSErrorFree(&err);
        }
    }
    return FALSE;
}

static void schedule_req_status(guint delay_ms) {
    if (g_req_status_timer_id) g_source_remove(g_req_status_timer_id);
    g_req_status_timer_id = g_timeout_add(delay_ms, req_status_cb, NULL);
}

static gboolean on_sonos_main(gpointer data) {
    SonosUpdate *u = (SonosUpdate *)data;
    if (!g_sonos_logged) {
        g_sonos_logged = true;
        logmsg("earc: sonos active ip=%s tv=%s port=%d\n",
               g_sonos.sonos_ip.c_str(), g_sonos.tv_ip.c_str(), g_sonos.listen_port);
    }
    bool changed = false;
    long long t = now_ms();
    bool direct_busy = (t - g_last_direct_cmd_ms < 250);
    if (u->mute == 0 || u->mute == 1) {
        bool m = (u->mute == 1);
        if (m != g_muted) {
            g_muted = m;
            if (g_muted) hide_overlay_now();
        }
    }
    bool apply_vol = (!direct_busy) || (u->from_direct && g_sonos.pending_delta.load() == 0);
    if (apply_vol) {
        if (u->vol >= 0 && u->vol <= 100) {
            if (g_arc_vol >= 0 && abs(u->vol - g_arc_vol) >= 10) {
                logmsg("earc: volume jump %d -> %d (from_direct=%d)\n",
                       g_arc_vol, u->vol, u->from_direct ? 1 : 0);
            }
            g_last_confirmed_arc = u->vol;
            if (u->vol != g_arc_vol) {
                g_arc_vol = u->vol;
                changed = true;
            }
        }
    }
    if (g_is_arc_output && !g_muted && changed && (g_showing || g_native_vol_visible || (now_ms() - g_last_input_ms < 1500))) {
        show_overlay(g_arc_vol >= 0 ? g_arc_vol : 0, false);
    }
    delete u;
    return FALSE;
}

static void on_sonos_bg(int vol, int mute, bool from_direct, void *ctx) {
    (void)ctx;
    SonosUpdate *u = new SonosUpdate{vol, mute, from_direct};
    g_idle_add(on_sonos_main, u);
}

static bool arc_cb(LSHandle *h, LSMessage *msg, void *ctx) {
    (void)h; (void)ctx;
    const char *p = LSMessageGetPayload(msg);
    static bool logged = false;
    if (!logged || (p && strstr(p, "\"returnValue\":false"))) {
        logged = true;
        logmsg("earc: arc_cb=%s\n", p ? p : "(null)");
    }
    if (!p) return true;
    json_object *root = json_tokener_parse(p);
    if (!root) return true;
    json_object *v = NULL;
    if (json_object_object_get_ex(root, "Volume", &v) && v &&
        json_object_is_type(v, json_type_int)) {
        int vol = json_object_get_int(v);
        if (vol >= 0 && vol <= 100) {
            if (g_last_confirmed_arc < 0) {
                g_last_confirmed_arc = vol;
            }
            /* Once Sonos UPnP or /var/log/cecmessages RX507A is active, ignore slower eim/getArcVolume */
            if (g_sonos.active.load() || g_cec_seen_rx || now_ms() < g_ignore_arc_until_ms) {
                json_object_put(root);
                return true;
            }
            bool had_prev = (g_arc_vol >= 0);
            bool changed = (vol != g_arc_vol);
            g_arc_vol = vol;
            if (g_is_arc_output && (g_showing || (had_prev && changed && (g_native_vol_visible || (now_ms() - g_last_input_ms < 1500))))) {
                show_overlay(g_arc_vol, g_muted);
            }
        }
    }
    json_object_put(root);
    return true;
}

static void query_arc_now() {
    if (!ls) return;
    LSError err;
    LSErrorInit(&err);
    if (!LSCallOneReply(ls, "luna://com.webos.service.eim/getArcVolume",
                        "{}", arc_cb, NULL, NULL, &err)) {
        LSErrorFree(&err);
    }
}

static gboolean settle_timer_cb(gpointer data) {
    (void)data;
    if (!g_is_arc_output || (!g_native_vol_visible && now_ms() > g_settle_until_ms)) {
        g_settle_timer_id = 0;
        return FALSE;
    }
    query_arc_now();
    return TRUE;
}

static void wake_arc_settle() {
    g_settle_until_ms = now_ms() + 1800;
    if (!g_settle_timer_id) {
        g_settle_timer_id = g_timeout_add(120, settle_timer_cb, NULL);
    }
}

static bool fg_win_cb(LSHandle *h, LSMessage *msg, void *ctx) {
    (void)h; (void)ctx;
    const char *p = LSMessageGetPayload(msg);
    static bool logged = false;
    if (!logged || (p && strstr(p, "\"returnValue\":false"))) {
        logged = true;
        logmsg("earc: fg_win_cb=%s\n", p ? p : "(null)");
    }
    if (!p) return true;
    json_object *root = json_tokener_parse(p);
    if (!root) return true;

    bool has_vol_ui = false;
    json_object *wins = NULL;
    if (json_object_object_get_ex(root, "windows", &wins) &&
        json_object_is_type(wins, json_type_array)) {
        size_t n = json_object_array_length(wins);
        for (size_t i = 0; i < n; i++) {
            json_object *w = json_object_array_get_idx(wins, i);
            json_object *aid = NULL;
            if (w && json_object_object_get_ex(w, "appId", &aid) && aid) {
                const char *s = json_object_get_string(aid);
                if (s && strcmp(s, "com.webos.app.volume") == 0) {
                    has_vol_ui = true;
                    break;
                }
            }
        }
    }
    json_object_put(root);

    bool was = g_native_vol_visible;
    g_native_vol_visible = has_vol_ui;
    if (has_vol_ui && !was) {
        if (g_is_arc_output && !g_muted) {
            int display_vol = (g_arc_vol >= 0) ? g_arc_vol : g_master_vol;
            if (display_vol >= 0 && display_vol <= 100) {
                show_overlay(display_vol, false);
            }
            if (!g_sonos.active.load()) {
                query_arc_now();
                wake_arc_settle();
            }
        }
    } else if (!has_vol_ui && was) {
        if (g_hide_timer_id) {
            g_source_remove(g_hide_timer_id);
            g_hide_timer_id = 0;
        }
        if (now_ms() - g_last_input_ms >= 600) {
            hide_overlay();
        } else {
            g_hide_timer_id = g_timeout_add(1850, hide_timer_cb, NULL);
        }
    }
    return true;
}

static bool audio_cb(LSHandle *h, LSMessage *msg, void *ctx) {
    (void)h; (void)ctx;
    const char *p = LSMessageGetPayload(msg);
    static bool logged = false;
    if (!logged || (p && strstr(p, "\"returnValue\":false"))) {
        logged = true;
        logmsg("earc: audio_cb=%s\n", p ? p : "(null)");
    }
    if (!p) return true;
    json_object *root = json_tokener_parse(p);
    if (!root) return true;

    json_object *vs = NULL;
    if (json_object_object_get_ex(root, "volumeStatus", &vs) && vs) {
        json_object *so = NULL, *v = NULL, *m = NULL;
        bool is_arc = false;
        if (json_object_object_get_ex(vs, "soundOutput", &so) && so) {
            const char *s = json_object_get_string(so);
            is_arc = (s && strcmp(s, "external_arc") == 0);
        }
        int mvol = g_master_vol;
        bool muted = g_muted;
        if (json_object_object_get_ex(vs, "volume", &v) && v) {
            mvol = json_object_get_int(v);
        }
        if (json_object_object_get_ex(vs, "muteStatus", &m) && m) {
            muted = json_object_get_boolean(m) != 0;
        }

        bool activity = g_has_master && (mvol != g_master_vol || muted != g_muted);
        bool vol_stepped = g_has_master && (mvol != g_master_vol);
        int step_dir = (mvol > g_master_vol) ? 1 : -1;
        bool became_arc = !g_is_arc_output && is_arc;
        g_is_arc_output = is_arc;
        g_has_master = true;
        g_master_vol = mvol;
        if (!g_has_evdev || now_ms() >= g_ignore_arc_until_ms) {
            g_muted = muted;
        }

        if (!is_arc) {
            if (g_hide_timer_id) { g_source_remove(g_hide_timer_id); g_hide_timer_id = 0; }
            if (g_settle_timer_id) { g_source_remove(g_settle_timer_id); g_settle_timer_id = 0; }
            hide_overlay();
        } else if (became_arc) {
            query_arc_now();
            wake_arc_settle();
        } else if (!g_has_evdev && activity) {
            int display_vol = (g_arc_vol >= 0) ? g_arc_vol : mvol;
            if (vol_stepped && g_arc_vol >= 0) {
                g_ignore_arc_until_ms = now_ms() + 550;
                display_vol = std::max(0, std::min(100, g_arc_vol + step_dir * g_arc_step));
                g_arc_vol = display_vol;
            }
            if (display_vol >= 0 && display_vol <= 100) {
                show_overlay(display_vol, g_muted);
            }
            wake_arc_settle();
        }
    }
    json_object_put(root);
    return true;
}

static bool register_cb(LSHandle *h, LSMessage *msg, void *ctx) {
    (void)h; (void)ctx;
    const char *p = LSMessageGetPayload(msg);
    logmsg("earc: registerApp event: %s\n", p ? p : "(null)");
    if (p && strstr(p, "\"event\":\"close\"") && !strstr(p, "\"userTimeout\"")) running = 0;
    return true;
}

static bool main_cb(LSHandle *h, LSMessage *msg, void *ctx) {
    (void)h; (void)ctx;
    LSError err;
    LSErrorInit(&err);
    LSMessageRespond(msg, "{\"returnValue\":true}", &err);
    return true;
}

/* --- Wayland listeners --- */
static void legacy_ping(void *d, struct wl_shell_surface *s, uint32_t serial) {
    (void)d; wl_shell_surface_pong(s, serial);
}
static void legacy_configure(void *d, struct wl_shell_surface *s, uint32_t e, int32_t w, int32_t h) {
    (void)d; (void)s; (void)e; (void)w; (void)h;
}
static void legacy_popup_done(void *d, struct wl_shell_surface *s) { (void)d; (void)s; }
static const struct wl_shell_surface_listener legacy_shell_listener = {
    legacy_ping, legacy_configure, legacy_popup_done
};

static void shell_state_changed(void *d, struct wl_webos_shell_surface *s, uint32_t st) {
    (void)d; (void)s; (void)st;
}
static void shell_position_changed(void *d, struct wl_webos_shell_surface *s, int32_t x, int32_t y) {
    (void)d; (void)s; (void)x; (void)y;
}
static void shell_close(void *d, struct wl_webos_shell_surface *s) {
    (void)d; (void)s; running = 0; if (g_loop) g_main_loop_quit(g_loop);
}
static void shell_exposed(void *d, struct wl_webos_shell_surface *s, struct wl_array *r) {
    (void)d; (void)s; (void)r;
}
static void shell_state_about_to_change(void *d, struct wl_webos_shell_surface *s, uint32_t st) {
    (void)d; (void)s; (void)st;
}
static const struct wl_webos_shell_surface_listener shell_surface_listener = {
    shell_state_changed, shell_position_changed, shell_close, shell_exposed, shell_state_about_to_change
};

static void registry_global(void *d, struct wl_registry *r, uint32_t name,
                            const char *iface, uint32_t version) {
    (void)d; (void)version;
    if (!strcmp(iface, wl_compositor_interface.name))
        compositor = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = (wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_webos_shell_interface.name))
        webos_shell = (wl_webos_shell *)wl_registry_bind(r, name, &wl_webos_shell_interface, 1);
    else if (!strcmp(iface, wl_shell_interface.name))
        wl_shell_legacy = (wl_shell *)wl_registry_bind(r, name, &wl_shell_interface, 1);
}
static void registry_global_remove(void *d, struct wl_registry *r, uint32_t name) {
    (void)d; (void)r; (void)name;
}
static const struct wl_registry_listener registry_listener = { registry_global, registry_global_remove };

static struct wl_buffer *make_shm_buffer(const char *shm_name, uint32_t **out_px) {
    int stride = W * 4, size = stride * H;
    int fd = shm_open(shm_name, O_CREAT | O_RDWR, 0600);
    if (fd < 0) return NULL;
    ftruncate(fd, size);
    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, W, H, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    shm_unlink(shm_name);
    close(fd);
    if (mem == MAP_FAILED) return NULL;
    memset(mem, 0, size);
    if (out_px) *out_px = (uint32_t *)mem;
    return buf;
}

static void init_fonts() {
    if (FT_Init_FreeType(&g_ft) != 0) return;
    if (FT_New_Face(g_ft, "/usr/share/fonts/LG_Smart_UI-Bold.ttf", 0, &g_face_num) != 0)
        FT_New_Face(g_ft, "/usr/share/fonts/DroidSans.ttf", 0, &g_face_num);
    if (FT_New_Face(g_ft, "/usr/share/fonts/LG_Display-Regular.ttf", 0, &g_face_sub) != 0)
        FT_New_Face(g_ft, "/usr/share/fonts/DroidSans.ttf", 0, &g_face_sub);
}

/* --- Direct evdev input + /var/log/cecmessages + Wayland GSource --- */
#define BIT_TEST(arr, bit) (((arr)[(bit) / 8] >> ((bit) % 8)) & 1)

static void handle_direct_cmd(char cmd);

static gboolean evdev_io_cb(GIOChannel *src, GIOCondition cond, gpointer data) {
    (void)cond; (void)data;
    int fd = g_io_channel_unix_get_fd(src);
    struct input_event ev[32];
    ssize_t n;
    while ((n = read(fd, ev, sizeof(ev))) > 0) {
        int count = (int)(n / sizeof(struct input_event));
        for (int i = 0; i < count; i++) {
            if (ev[i].type != EV_KEY) continue;
            if (ev[i].code == KEY_REMAP_VOLUP || ev[i].code == KEY_REMAP_VOLDOWN || ev[i].code == KEY_REMAP_MUTE) {
                if (ev[i].code == KEY_REMAP_MUTE) {
                    if (ev[i].value == 1) handle_direct_cmd('m');
                } else if (ev[i].value == 1 || ev[i].value == 2) {
                    handle_direct_cmd(ev[i].code == KEY_REMAP_VOLUP ? '+' : '-');
                }
                continue;
            }
            if (!g_is_arc_output) continue;
            bool is_vol = (ev[i].code == KEY_VOLUMEUP || ev[i].code == KEY_VOLUMEDOWN);
            if (!is_vol && ev[i].code != KEY_MUTE) continue;

            long long t = now_ms();
            if (ev[i].value == 0) {
                if (is_vol && !g_sonos.active.load()) schedule_req_status(150);
                continue;
            }
            if (ev[i].value != 1 && ev[i].value != 2) continue;

            if (is_vol) {
                int dir = (ev[i].code == KEY_VOLUMEUP) ? 1 : -1;
                g_mute_suppress_until_ms = 0;
                g_last_input_ms = t;
                g_last_input_dir = dir;
                g_ignore_arc_until_ms = t + 550;
                if (g_sonos.active.load()) {
                    g_sonos.trigger_fast_poll(1200);
                    if (!g_muted) show_overlay(g_arc_vol >= 0 ? g_arc_vol : 0, false);
                } else {
                    if (g_arc_vol < 0) g_arc_vol = (g_master_vol >= 0) ? g_master_vol : 0;
                    if (ev[i].value == 1 && (ev[i].code != g_last_ev1_code || (t - g_last_ev1_ms >= 80))) {
                        g_last_ev1_code = ev[i].code;
                        g_last_ev1_ms = t;
                        g_arc_vol = std::max(0, std::min(100, g_arc_vol + dir * g_arc_step));
                        g_pending_opt_steps++;
                    }
                    if (!g_muted) show_overlay(g_arc_vol, false);
                    wake_arc_settle();
                }
            } else if (ev[i].code == KEY_MUTE && ev[i].value == 1) {
                if (ev[i].code != g_last_ev1_code || (t - g_last_ev1_ms >= 80)) {
                    g_last_ev1_code = ev[i].code;
                    g_last_ev1_ms = t;
                    g_last_input_ms = 0;
                    g_mute_suppress_until_ms = t + 1200;
                    g_ignore_arc_until_ms = t + 550;
                    if (g_sonos.active.load()) {
                        g_sonos.trigger_fast_poll(1200);
                    } else {
                        g_muted = !g_muted;
                        wake_arc_settle();
                    }
                    hide_overlay_now();
                }
            }
        }
    }
    if (n < 0 && errno != EAGAIN && errno != EINTR) {
        logmsg("earc: evdev_io_cb exit fd=%d errno=%d cond=%d\n", fd, errno, (int)cond);
        return FALSE;
    }
    return TRUE;
}

static void handle_direct_cmd(char cmd) {
    long long t = now_ms();
    if (!g_is_arc_output || !g_sonos.active.load()) {
        if (ls) {
            LSError err; LSErrorInit(&err);
            if (cmd == '+' || cmd == '-') {
                const char *m = (cmd == '+')
                    ? "luna://com.webos.service.audio/master/volumeUp"
                    : "luna://com.webos.service.audio/master/volumeDown";
                if (!LSCallOneReply(ls, m, "{}", NULL, NULL, NULL, &err)) LSErrorFree(&err);
            } else if (cmd == 'm') {
                char payload[64];
                snprintf(payload, sizeof(payload), "{\"muted\":%s}", g_muted ? "false" : "true");
                if (!LSCallOneReply(ls, "luna://com.webos.service.audio/master/setMuted", payload, NULL, NULL, NULL, &err)) LSErrorFree(&err);
            }
        }
        return;
    }

    if (cmd == '+' || cmd == '-') {
        int dir = (cmd == '+') ? 1 : -1;
        g_mute_suppress_until_ms = 0;
        g_last_input_ms = t;
        g_last_input_dir = dir;
        g_last_direct_cmd_ms = t;
        if (g_muted) {
            g_muted = false;
            g_sonos.enqueue_mute(false);
        }
        if (g_arc_vol < 0) g_arc_vol = 0;
        g_arc_vol = std::max(0, std::min(100, g_arc_vol + dir));
        g_sonos.enqueue_volume_delta(dir);
        show_overlay(g_arc_vol, false);
    } else if (cmd == 'm') {
        g_last_input_ms = t;
        g_last_direct_cmd_ms = t;
        g_muted = !g_muted;
        g_sonos.enqueue_mute(g_muted);
        show_overlay(g_arc_vol >= 0 ? g_arc_vol : 0, g_muted);
    }
}

static gboolean cmd_fifo_cb(GIOChannel *src, GIOCondition cond, gpointer data) {
    (void)cond; (void)data;
    int fd = g_io_channel_unix_get_fd(src);
    char buf[128];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '+' || buf[i] == '-' || buf[i] == 'm') {
                handle_direct_cmd(buf[i]);
            } else if (buf[i] == 'a' || buf[i] == 'c' || buf[i] == 'f') {
                g_ui_style = buf[i];
                if (g_is_arc_output && !g_muted) {
                    show_overlay(g_arc_vol >= 0 ? g_arc_vol : 0, false);
                }
            }
        }
    }
    return TRUE;
}

static void init_cmd_fifo() {
    unlink("/tmp/earc-cmd");
    mkfifo("/tmp/earc-cmd", 0666);
    int fd = open("/tmp/earc-cmd", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    GIOChannel *ch = g_io_channel_unix_new(fd);
    g_io_channel_set_encoding(ch, NULL, NULL);
    g_io_channel_set_close_on_unref(ch, TRUE);
    g_io_add_watch(ch, G_IO_IN, cmd_fifo_cb, NULL);
    g_io_channel_unref(ch);
}

static void init_evdev() {
    int opened = 0;
    for (int i = 0; i < 32; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        uint8_t evbits[(EV_MAX + 7) / 8] = {0};
        uint8_t keybits[(KEY_MAX + 7) / 8] = {0};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0 ||
            !BIT_TEST(evbits, EV_KEY) ||
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) {
            close(fd);
            continue;
        }
        if (!BIT_TEST(keybits, KEY_VOLUMEUP) &&
            !BIT_TEST(keybits, KEY_VOLUMEDOWN) &&
            !BIT_TEST(keybits, KEY_MUTE)) {
            close(fd);
            continue;
        }

        GIOChannel *ch = g_io_channel_unix_new(fd);
        g_io_channel_set_encoding(ch, NULL, NULL);
        g_io_channel_set_close_on_unref(ch, TRUE);
        g_io_add_watch(ch, (GIOCondition)(G_IO_IN | G_IO_ERR | G_IO_HUP), evdev_io_cb, NULL);
        g_io_channel_unref(ch);
        opened++;
    }
    g_has_evdev = (opened > 0);
    g_direct_sonos = false;
    logmsg("earc: evdev opened=%d (readonly)\n", opened);
}

static int g_cec_fd = -1;
static ino_t g_cec_ino = 0;
static std::string g_cec_buf;

static void open_cec_log(bool seek_end) {
    if (g_cec_fd >= 0) { close(g_cec_fd); g_cec_fd = -1; }
    int fd = open("/var/log/cecmessages", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0) g_cec_ino = st.st_ino;
    if (seek_end) lseek(fd, 0, SEEK_END);
    g_cec_fd = fd;
    g_cec_buf.clear();
}

static void handle_cec_line(const char *line) {
    if (g_sonos.active.load()) return;
    /* Track actual CEC volume TX commands sent to soundbar (lockstep during hold) */
    const char *tx = strstr(line, "TX0544");
    if (tx && strlen(tx) >= 8) {
        int dir = 0;
        if (tx[6] == '4' && tx[7] == '1') dir = 1;
        else if (tx[6] == '4' && tx[7] == '2') dir = -1;
        if (dir != 0) {
            g_tx_since_rx++;
            g_last_input_dir = dir;
            g_ignore_arc_until_ms = now_ms() + 550;
            if (g_pending_opt_steps > 0) {
                g_pending_opt_steps--;
            } else if (g_is_arc_output && g_arc_vol >= 0) {
                g_arc_vol = std::max(0, std::min(100, g_arc_vol + dir * g_arc_step));
                show_overlay(g_arc_vol, g_muted);
            }
            return;
        }
    }

    if (strstr(line, "TX0545")) {
        if (g_tx_since_rx > 0) schedule_req_status(120);
        return;
    }

    const char *p = strstr(line, "RX507A");
    if (!p || strlen(p) < 8) return;
    char hex[3] = { p[6], p[7], '\0' };
    char *endp = NULL;
    unsigned long val = strtoul(hex, &endp, 16);
    if (endp != hex + 2) return;

    bool cec_mute = (val & 0x80) != 0;
    int cec_vol = (int)(val & 0x7F);
    if (cec_vol > 100) return;

    g_cec_seen_rx = true;
    if (g_req_status_timer_id) {
        g_source_remove(g_req_status_timer_id);
        g_req_status_timer_id = 0;
    }

    if (g_tx_since_rx == 1 && g_last_confirmed_arc >= 0 && cec_vol != g_last_confirmed_arc) {
        int d = abs(cec_vol - g_last_confirmed_arc);
        if (d >= 1 && d <= 3) g_arc_step = d;
    }
    g_tx_since_rx = 0;
    g_last_confirmed_arc = cec_vol;

    long long t = now_ms();
    bool quiet = (t - g_last_input_ms >= 220);
    bool same_dir = (g_arc_vol >= 0) && ((cec_vol - g_arc_vol) * g_last_input_dir > 0);
    if (g_arc_vol < 0 || quiet || same_dir) {
        if (quiet) g_pending_opt_steps = 0;
        bool had_prev = (g_arc_vol >= 0);
        bool changed = (cec_vol != g_arc_vol) || (cec_mute != g_muted);
        g_arc_vol = cec_vol;
        g_muted = cec_mute;
        if (g_is_arc_output && (g_showing || g_native_vol_visible || (had_prev && changed && (t - g_last_input_ms < 1500)))) {
            show_overlay(g_arc_vol, g_muted);
        }
    }
}

static void drain_cec_log() {
    struct stat st;
    if (stat("/var/log/cecmessages", &st) == 0) {
        if (g_cec_fd < 0 || st.st_ino != g_cec_ino) {
            open_cec_log(false);
        } else if (st.st_size < lseek(g_cec_fd, 0, SEEK_CUR)) {
            lseek(g_cec_fd, 0, SEEK_SET);
            g_cec_buf.clear();
        }
    }
    if (g_cec_fd < 0) return;
    char buf[4096];
    ssize_t n;
    while ((n = read(g_cec_fd, buf, sizeof(buf))) > 0) {
        g_cec_buf.append(buf, (size_t)n);
        size_t pos;
        while ((pos = g_cec_buf.find('\n')) != std::string::npos) {
            std::string line = g_cec_buf.substr(0, pos);
            g_cec_buf.erase(0, pos + 1);
            handle_cec_line(line.c_str());
        }
    }
}

static gboolean cec_inotify_cb(GIOChannel *src, GIOCondition cond, gpointer data) {
    (void)cond; (void)data;
    int fd = g_io_channel_unix_get_fd(src);
    char buf[4096];
    while (read(fd, buf, sizeof(buf)) > 0) {}
    drain_cec_log();
    return TRUE;
}

static void init_cec_log() {
    open_cec_log(true);
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) return;
    inotify_add_watch(ifd, "/var/log", IN_MODIFY | IN_CREATE | IN_MOVED_TO);
    GIOChannel *ch = g_io_channel_unix_new(ifd);
    g_io_channel_set_encoding(ch, NULL, NULL);
    g_io_channel_set_close_on_unref(ch, TRUE);
    g_io_add_watch(ch, G_IO_IN, cec_inotify_cb, NULL);
    g_io_channel_unref(ch);
}

/* --- Optional inputhook log tailing (when 115/114 are set to "ignore" in keybinds.json) --- */
struct HookLogState {
    const char *path;
    int fd;
    ino_t ino;
    std::string buf;
};
static HookLogState g_hook_logs[2] = {
    {"/tmp/lginput-hook-lginput2.log", -1, 0, ""},
    {"/tmp/lginput-hook-micomservice.log", -1, 0, ""}
};
static bool g_hook_ignore_up = false;
static bool g_hook_ignore_down = false;
static bool g_managed_key_up = false;
static bool g_managed_key_down = false;
static bool g_hook_keys_ensured = false;
static bool g_daemon_mode = false;
static int g_missing_app_checks = 0;

static bool is_inputhook_active() {
    return access("/tmp/lginput-hook-lginput2.log", F_OK) == 0 ||
           access("/tmp/lginput-hook-micomservice.log", F_OK) == 0;
}

static bool write_json_file_inplace(const char *path, json_object *root) {
    const char *out = json_object_to_json_string_ext(
        root, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED | JSON_C_TO_STRING_NOSLASHESCAPE);
    if (!out) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t len = strlen(out);
    bool ok = (fwrite(out, 1, len, f) == len) && (fwrite("\n", 1, 1, f) == 1);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return ok;
}

static json_object *read_keybinds_json(bool create_if_missing) {
    FILE *f = fopen(KEYBINDS_PATH, "rb");
    if (!f) {
        if (create_if_missing && errno == ENOENT) {
            return json_object_new_object();
        }
        return NULL;
    }
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    if (n == 0) {
        return create_if_missing ? json_object_new_object() : NULL;
    }
    json_object *root = json_tokener_parse(buf);
    if (!root || !json_object_is_type(root, json_type_object)) {
        if (root) json_object_put(root);
        return NULL;
    }
    return root;
}

static bool keybind_is_ignore(json_object *root, const char *key) {
    json_object *k = NULL, *act = NULL;
    if (!json_object_object_get_ex(root, key, &k) || !k || !json_object_is_type(k, json_type_object))
        return false;
    if (!json_object_object_get_ex(k, "action", &act) || !act)
        return false;
    const char *s = json_object_get_string(act);
    return s && strcmp(s, "ignore") == 0;
}

static void refresh_inputhook_keybinds() {
    g_hook_ignore_up = false;
    g_hook_ignore_down = false;
    json_object *root = read_keybinds_json(false);
    if (!root) return;
    g_hook_ignore_up = keybind_is_ignore(root, "115");
    g_hook_ignore_down = keybind_is_ignore(root, "114");
    json_object_put(root);
}

static void ensure_inputhook_keybinds() {
    if (g_hook_keys_ensured || !g_daemon_mode || geteuid() != 0 || !is_inputhook_active())
        return;
    mkdir("/home/root/.config", 0755);
    mkdir(KEYBINDS_DIR, 0755);
    json_object *root = read_keybinds_json(true);
    if (!root) {
        logmsg("earc: keybinds.json unreadable, leaving untouched\n");
        g_hook_keys_ensured = true;
        return;
    }
    bool changed = false;
    const char *keys[2] = {"115", "114"};
    bool *managed[2] = {&g_managed_key_up, &g_managed_key_down};
    for (int i = 0; i < 2; i++) {
        json_object *existing = NULL;
        if (!json_object_object_get_ex(root, keys[i], &existing) || !existing) {
            json_object *entry = json_object_new_object();
            json_object_object_add(entry, "action", json_object_new_string("ignore"));
            json_object_object_add(root, keys[i], entry);
            *managed[i] = true;
            changed = true;
        } else if (keybind_is_ignore(root, keys[i])) {
            *managed[i] = true;
        } else {
            *managed[i] = false;
        }
    }
    if (changed) {
        if (write_json_file_inplace(KEYBINDS_PATH, root)) {
            logmsg("earc: inputhook keybinds enabled (115=%d 114=%d)\n",
                   g_managed_key_up ? 1 : 0, g_managed_key_down ? 1 : 0);
        } else {
            logmsg("earc: failed to write %s\n", KEYBINDS_PATH);
        }
    }
    json_object_put(root);
    g_hook_keys_ensured = true;
    refresh_inputhook_keybinds();
}

static void restore_inputhook_keybinds() {
    if (!g_managed_key_up && !g_managed_key_down) return;
    json_object *root = read_keybinds_json(false);
    if (root) {
        bool changed = false;
        if (g_managed_key_up && keybind_is_ignore(root, "115")) {
            json_object_object_del(root, "115");
            changed = true;
        }
        if (g_managed_key_down && keybind_is_ignore(root, "114")) {
            json_object_object_del(root, "114");
            changed = true;
        }
        if (changed) {
            if (write_json_file_inplace(KEYBINDS_PATH, root)) {
                logmsg("earc: inputhook keybinds restored\n");
            }
        }
        json_object_put(root);
    }
    g_managed_key_up = false;
    g_managed_key_down = false;
    g_hook_ignore_up = false;
    g_hook_ignore_down = false;
}

static gboolean on_term_signal(gpointer data) {
    (void)data;
    logmsg("earc: received termination signal, cleaning up\n");
    running = 0;
    restore_inputhook_keybinds();
    hide_overlay_now();
    if (g_loop) g_main_loop_quit(g_loop);
    return G_SOURCE_REMOVE;
}

static gboolean self_check_cb(gpointer data) {
    (void)data;
    if (access(APP_BIN, F_OK) != 0 && access(APP_DIR "/appinfo.json", F_OK) != 0) {
        g_missing_app_checks++;
        if (g_missing_app_checks >= 3) {
            logmsg("earc: app uninstalled, restoring keybinds and removing autostart\n");
            restore_inputhook_keybinds();
            unlink("/home/root/.config/webos-sonos-osd.sonos_ip");
            unlink(INIT_SCRIPT);
            hide_overlay_now();
            running = 0;
            if (g_loop) g_main_loop_quit(g_loop);
            return G_SOURCE_REMOVE;
        }
    } else {
        g_missing_app_checks = 0;
    }
    return G_SOURCE_CONTINUE;
}

static void open_hook_log(HookLogState &st, bool seek_end) {
    if (st.fd >= 0) { close(st.fd); st.fd = -1; }
    int fd = open(st.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    struct stat sb;
    if (fstat(fd, &sb) == 0) st.ino = sb.st_ino;
    if (seek_end) lseek(fd, 0, SEEK_END);
    st.fd = fd;
    st.buf.clear();
}

static char parse_hook_line(const char *line) {
    if (strstr(line, "Keybinds reloaded")) {
        refresh_inputhook_keybinds();
        return 0;
    }
    if (!g_hook_ignore_up && !g_hook_ignore_down) return 0;
    /* lginput2: "lginput_uinput_send_button called: keyid=10, state=1 uinput_code=115"
     * micomservice: "write to /dev/uinput: code=115, value=1" */
    bool is_press = (strstr(line, "state=1 ") != NULL || strstr(line, "state=2 ") != NULL ||
                     strstr(line, "value=1") != NULL || strstr(line, "value=2") != NULL);
    if (!is_press) return 0;
    if (g_hook_ignore_up && (strstr(line, "uinput_code=115") != NULL || strstr(line, "code=115,") != NULL)) {
        return '+';
    } else if (g_hook_ignore_down && (strstr(line, "uinput_code=114") != NULL || strstr(line, "code=114,") != NULL)) {
        return '-';
    }
    return 0;
}

static void drain_inputhook_logs() {
    if (!g_hook_keys_ensured && is_inputhook_active()) {
        ensure_inputhook_keybinds();
    }
    for (int i = 0; i < 2; i++) {
        HookLogState &st = g_hook_logs[i];
        struct stat sb;
        if (stat(st.path, &sb) == 0) {
            if (st.fd < 0 || sb.st_ino != st.ino) {
                /* Never replay existing historical keypresses when opening/reopening a log */
                open_hook_log(st, true);
            } else {
                off_t cur = lseek(st.fd, 0, SEEK_CUR);
                if (cur < 0 || sb.st_size < cur) {
                    lseek(st.fd, 0, (sb.st_size <= 256) ? SEEK_SET : SEEK_END);
                    st.buf.clear();
                }
            }
        }
        if (st.fd < 0) continue;
        std::vector<char> cmds;
        char buf[4096];
        ssize_t n;
        while ((n = read(st.fd, buf, sizeof(buf))) > 0) {
            st.buf.append(buf, (size_t)n);
            size_t pos;
            while ((pos = st.buf.find('\n')) != std::string::npos) {
                std::string line = st.buf.substr(0, pos);
                st.buf.erase(0, pos + 1);
                char c = parse_hook_line(line.c_str());
                if (c != 0) cmds.push_back(c);
            }
        }
        if (cmds.size() > 4) {
            logmsg("earc: dropped hook burst (%zu cmds from %s)\n", cmds.size(), st.path);
        } else {
            for (size_t k = 0; k < cmds.size(); k++) {
                handle_direct_cmd(cmds[k]);
            }
        }
    }
}

static gboolean inputhook_inotify_cb(GIOChannel *src, GIOCondition cond, gpointer data) {
    (void)cond; (void)data;
    int fd = g_io_channel_unix_get_fd(src);
    char buf[4096];
    while (read(fd, buf, sizeof(buf)) > 0) {}
    drain_inputhook_logs();
    return TRUE;
}

static void init_inputhook_logs() {
    ensure_inputhook_keybinds();
    refresh_inputhook_keybinds();
    open_hook_log(g_hook_logs[0], true);
    open_hook_log(g_hook_logs[1], true);
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) return;
    inotify_add_watch(ifd, "/tmp", IN_MODIFY | IN_CREATE | IN_MOVED_TO);
    GIOChannel *ch = g_io_channel_unix_new(ifd);
    g_io_channel_set_encoding(ch, NULL, NULL);
    g_io_channel_set_close_on_unref(ch, TRUE);
    g_io_add_watch(ch, G_IO_IN, inputhook_inotify_cb, NULL);
    g_io_channel_unref(ch);
}

struct WaylandGSource {
    GSource base;
    GPollFD pfd;
    struct wl_display *dpy;
};

static gboolean wl_src_prepare(GSource *src, gint *timeout) {
    WaylandGSource *ws = (WaylandGSource *)src;
    *timeout = -1;
    while (wl_display_prepare_read(ws->dpy) != 0) {
        if (wl_display_dispatch_pending(ws->dpy) < 0) {
            running = 0;
            if (g_loop) g_main_loop_quit(g_loop);
            return FALSE;
        }
    }
    if (wl_display_flush(ws->dpy) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(ws->dpy);
        running = 0;
        if (g_loop) g_main_loop_quit(g_loop);
    }
    return FALSE;
}

static gboolean wl_src_check(GSource *src) {
    WaylandGSource *ws = (WaylandGSource *)src;
    if (ws->pfd.revents & G_IO_IN) {
        if (wl_display_read_events(ws->dpy) < 0) {
            running = 0;
            if (g_loop) g_main_loop_quit(g_loop);
            return FALSE;
        }
        return TRUE;
    }
    wl_display_cancel_read(ws->dpy);
    return FALSE;
}

static gboolean wl_src_dispatch(GSource *src, GSourceFunc cb, gpointer data) {
    (void)cb; (void)data;
    WaylandGSource *ws = (WaylandGSource *)src;
    if (wl_display_dispatch_pending(ws->dpy) < 0) {
        running = 0;
        if (g_loop) g_main_loop_quit(g_loop);
    }
    return TRUE;
}

static GSourceFuncs wl_src_funcs = { wl_src_prepare, wl_src_check, wl_src_dispatch, NULL, NULL, NULL };

static bool hb_exec_done = false;
static bool hb_exec_ok = false;

static bool hb_exec_cb(LSHandle *h, LSMessage *msg, void *ctx) {
    (void)h;
    GMainLoop *ml = (GMainLoop *)ctx;
    const char *p = LSMessageGetPayload(msg);
    logmsg("earc: hb_exec_cb=%s\n", p ? p : "(null)");
    if (p && strstr(p, "\"returnValue\":true")) hb_exec_ok = true;
    hb_exec_done = true;
    if (ml) g_main_loop_quit(ml);
    return true;
}

static bool try_elevate_and_autostart(const std::string &nid) {
    LSError err;
    LSErrorInit(&err);
    LSHandle *tmp_ls = NULL;
    if (!LSRegister(nid.c_str(), &tmp_ls, &err)) {
        LSErrorFree(&err);
        return false;
    }
    GMainLoop *ml = g_main_loop_new(NULL, FALSE);
    LSGmainAttach(tmp_ls, ml, &err);
    const char *cmd =
        "{\"command\":\"mkdir -p /var/lib/webosbrew/init.d && "
        "cp /media/developer/apps/usr/palm/applications/com.impecabel.sonososd/90-webos-sonos-osd "
        "/var/lib/webosbrew/init.d/90-webos-sonos-osd && "
        "chmod 0755 /var/lib/webosbrew/init.d/90-webos-sonos-osd && "
        "/var/lib/webosbrew/init.d/90-webos-sonos-osd\"}";
    hb_exec_done = false;
    hb_exec_ok = false;
    if (LSCallOneReply(tmp_ls, "luna://org.webosbrew.hbchannel.service/exec",
                       cmd, hb_exec_cb, ml, NULL, &err)) {
        guint tid = g_timeout_add(3000, [](gpointer d) -> gboolean {
            g_main_loop_quit((GMainLoop *)d);
            return FALSE;
        }, ml);
        g_main_loop_run(ml);
        if (!hb_exec_done) g_source_remove(tid);
    } else {
        logmsg("earc: hb_exec call err=%s\n", err.message);
        LSErrorFree(&err);
    }
    g_main_loop_unref(ml);
    LSUnregister(tmp_ls, &err);
    return hb_exec_ok;
}

int main(int argc, char **argv) {
    std::string nid = APPID;
    bool daemon_mode = (geteuid() == 0);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--daemon") == 0) {
            daemon_mode = true;
        } else if (strcmp(argv[i], "--style") == 0 && i + 1 < argc) {
            char c = argv[++i][0];
            if (c == 'a' || c == 'c' || c == 'f') g_ui_style = c;
        } else if (argv[i][0] == '{') {
            daemon_mode = false;
            std::string a = argv[i];
            size_t pos;
            if ((pos = a.find("\"nid\":")) != std::string::npos ||
                (pos = a.find("\"appId\":")) != std::string::npos) {
                size_t colon = a.find(':', pos);
                size_t s = a.find('"', colon + 1);
                size_t e = a.find('"', s + 1);
                if (s != std::string::npos && e != std::string::npos)
                    nid = a.substr(s + 1, e - s - 1);
            }
        }
    }
    logmsg("earc: start nid=%s daemon=%d\n", nid.c_str(), daemon_mode ? 1 : 0);
    g_daemon_mode = daemon_mode;
    if (!daemon_mode && try_elevate_and_autostart(nid)) {
        logmsg("earc: elevated via hbchannel, exiting jailed launcher\n");
        return 0;
    }
    if (!getenv("XDG_RUNTIME_DIR")) setenv("XDG_RUNTIME_DIR", "/tmp/xdg", 1);
    if (!getenv("WAYLAND_DISPLAY")) setenv("WAYLAND_DISPLAY", "wayland-0", 1);

    dpy = wl_display_connect(NULL);
    if (!dpy) { logmsg("earc: no wayland display\n"); return 1; }
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(dpy);
    if (!compositor || !shm || !webos_shell) {
        logmsg("earc: missing globals\n");
        return 1;
    }

    surface = wl_compositor_create_surface(compositor);
    /* Click-through: empty input region so it never blocks remote/pointer */
    struct wl_region *empty = wl_compositor_create_region(compositor);
    wl_surface_set_input_region(surface, empty);
    wl_region_destroy(empty);

    if (wl_shell_legacy) {
        legacy_shell_surface = wl_shell_get_shell_surface(wl_shell_legacy, surface);
        wl_shell_surface_add_listener(legacy_shell_surface, &legacy_shell_listener, NULL);
        wl_shell_surface_set_toplevel(legacy_shell_surface);
        wl_shell_surface_set_fullscreen(legacy_shell_surface,
            WL_SHELL_SURFACE_FULLSCREEN_METHOD_DEFAULT, 0, NULL);
    }
    shell_surface = wl_webos_shell_get_shell_surface(webos_shell, surface);
    wl_webos_shell_surface_add_listener(shell_surface, &shell_surface_listener, NULL);
    wl_webos_shell_surface_set_property(shell_surface, "appId", nid.c_str());
    wl_webos_shell_surface_set_property(shell_surface, "displayAffinity", "0");
    wl_webos_shell_surface_set_property(shell_surface, "_WEBOS_APPID", nid.c_str());
    wl_webos_shell_surface_set_property(shell_surface, "_WEBOS_WINDOW_TYPE", "_WEBOS_WINDOW_TYPE_OVERLAY");
    wl_webos_shell_surface_set_property(shell_surface, "needFocus", "false");
    wl_webos_shell_surface_set_state(shell_surface, 3 /* fullscreen */);
    wl_webos_shell_surface_set_key_mask(shell_surface, 0);
    wl_display_roundtrip(dpy);

    blank_buffer = make_shm_buffer("/webos-earc-blank", NULL);
    draw_buffer[0] = make_shm_buffer("/webos-earc-draw0", &draw_pixels[0]);
    draw_buffer[1] = make_shm_buffer("/webos-earc-draw1", &draw_pixels[1]);
    if (!blank_buffer || !draw_buffer[0] || !draw_buffer[1] || !draw_pixels[0] || !draw_pixels[1]) {
        logmsg("earc: shm failed\n");
        return 1;
    }

    /* Commit transparent buffer immediately (hidden at startup) */
    wl_surface_attach(surface, blank_buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, W, H);
    wl_surface_commit(surface);
    wl_display_flush(dpy);

    init_fonts();

    /* Luna Service 2: SAM (if not daemon) + direct audio & eim subscriptions */
    LSError lserr;
    LSErrorInit(&lserr);
    if (!LSRegister(nid.c_str(), &ls, &lserr)) {
        logmsg("earc: LSRegister failed: %s\n", lserr.message);
        return 1;
    }
    g_loop = g_main_loop_new(NULL, FALSE);
    LSGmainAttach(ls, g_loop, &lserr);
    if (!daemon_mode) {
        LSMethod methods[] = {
            { "", main_cb, static_cast<LSMethodFlags>(0) },
            { "launch", main_cb, static_cast<LSMethodFlags>(0) },
            { "relaunch", main_cb, static_cast<LSMethodFlags>(0) },
            { NULL, NULL, static_cast<LSMethodFlags>(0) }
        };
        LSRegisterCategory(ls, "/", methods, NULL, NULL, &lserr);
        LSCall(ls, "luna://com.webos.service.applicationManager/registerApp",
               "{}", register_cb, NULL, NULL, &lserr);
    }

    init_evdev();
    init_cmd_fifo();
    init_cec_log();
    init_inputhook_logs();
    g_sonos.start(on_sonos_bg, NULL);

    if (!LSCall(ls, "luna://com.webos.service.audio/master/getVolume",
                "{\"subscribe\":true}", audio_cb, NULL, NULL, &lserr)) {
        logmsg("earc: audio sub failed: %s\n", lserr.message);
        LSErrorFree(&lserr);
        LSErrorInit(&lserr);
    }
    if (!LSCall(ls, "luna://com.webos.service.eim/getArcVolume",
                "{\"subscribe\":true}", arc_cb, NULL, NULL, &lserr)) {
        logmsg("earc: eim sub failed: %s\n", lserr.message);
        LSErrorFree(&lserr);
        LSErrorInit(&lserr);
    }
    if (!LSCall(ls, "luna://com.webos.surfacemanager/getForegroundWindowInfo",
                "{\"subscribe\":true}", fg_win_cb, NULL, NULL, &lserr)) {
        logmsg("earc: fg_win sub failed: %s\n", lserr.message);
        LSErrorFree(&lserr);
    }

    WaylandGSource *ws = (WaylandGSource *)g_source_new(&wl_src_funcs, sizeof(WaylandGSource));
    ws->dpy = dpy;
    ws->pfd.fd = wl_display_get_fd(dpy);
    ws->pfd.events = G_IO_IN;
    ws->pfd.revents = 0;
    g_source_add_poll(&ws->base, &ws->pfd);
    g_source_attach(&ws->base, NULL);
    g_source_unref(&ws->base);

    g_unix_signal_add(SIGTERM, on_term_signal, NULL);
    g_unix_signal_add(SIGINT, on_term_signal, NULL);
    g_unix_signal_add(SIGHUP, on_term_signal, NULL);
    if (daemon_mode && access(APP_BIN, F_OK) == 0) {
        g_timeout_add_seconds(2, self_check_cb, NULL);
    }

    g_main_loop_run(g_loop);

    restore_inputhook_keybinds();
    hide_overlay_now();
    g_sonos.stop.store(true);
    logmsg("earc: exiting\n");
    return 0;
}
