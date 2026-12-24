#define _GNU_SOURCE
#include "osd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <dlfcn.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>

// Sets _NET_WM_WINDOW_OPACITY on a single window without flushing.
static void osd_set_window_opacity_nf(OSDContext *osd, Window win, float opacity) {
    // Compute in double and clamp: in float, 1.0f * 0xFFFFFFFF rounds up to 2^32, which overflows
    // uint32_t and wraps to 0 (fully transparent) - a one-frame blink at the start of the fade-out.
    double scaled = (double)opacity * 4294967295.0;
    if (scaled < 0.0) scaled = 0.0;
    if (scaled > 4294967295.0) scaled = 4294967295.0;
    uint32_t val = (uint32_t)scaled;
    XChangeProperty(osd->display, win, osd->atom_net_opacity, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&val, 1);
}

// Sets _NET_WM_WINDOW_OPACITY on all active OSD windows without flushing.
static void osd_set_opacity_nf(OSDContext *osd, float opacity) {
    if (opacity < 0.0f) opacity = 0.0f;
    if (opacity > 1.0f) opacity = 1.0f;
    osd->current_opacity = opacity;

    for (int i = 0; i < osd->active_window_count; i++) {
        if (osd->windows[i]) {
            osd_set_window_opacity_nf(osd, osd->windows[i], opacity);
        }
    }
}

static int query_all_monitors(OSDContext *osd, MonitorRect *out, int max_out) {
    if (!osd || !osd->display || !out || max_out <= 0) return 0;

    int count = 0;
    int min_x = 0, min_y = 0;

    if (osd->randr_available && osd->randr.get_monitors && osd->randr.free_monitors) {
        int major = 0, minor = 0;
        bool has_rr15 = true;
        if (osd->randr.query_version) {
            if (!osd->randr.query_version(osd->display, &major, &minor) ||
                major < 1 || (major == 1 && minor < 5)) {
                has_rr15 = false;
            }
        }
        if (has_rr15) {
            int n = 0;
            Window root = RootWindow(osd->display, osd->screen);
            RandrMonitorInfo *mons = osd->randr.get_monitors(osd->display, root, True, &n);
            if (mons && n > 0) {
                bool found_primary = false;
                for (int i = 0; i < n && count < max_out; i++) {
                    if (mons[i].width <= 0 || mons[i].height <= 0) continue;
                    MonitorRect *r = &out[count];
                    r->x = mons[i].x;
                    r->y = mons[i].y;
                    r->width = mons[i].width;
                    r->height = mons[i].height;
                    r->primary = mons[i].primary ? true : false;
                    r->name[0] = '\0';
                    if (mons[i].name != None) {
                        char *nm = XGetAtomName(osd->display, mons[i].name);
                        if (nm) {
                            strncpy(r->name, nm, sizeof(r->name) - 1);
                            XFree(nm);
                        }
                    }
                    if (r->name[0] == '\0') {
                        snprintf(r->name, sizeof(r->name), "Monitor-%d", count + 1);
                    }
                    if (count == 0 || r->x < min_x) min_x = r->x;
                    if (count == 0 || r->y < min_y) min_y = r->y;
                    if (r->primary) found_primary = true;
                    count++;
                }
                if (count > 0 && !found_primary) {
                    out[0].primary = true;
                }
                osd->randr.free_monitors(mons);
            } else if (mons) {
                osd->randr.free_monitors(mons);
            }
        }
    }

    if (count == 0) {
        out[0].x = 0;
        out[0].y = 0;
        out[0].width = DisplayWidth(osd->display, osd->screen);
        out[0].height = DisplayHeight(osd->display, osd->screen);
        out[0].primary = true;
        strncpy(out[0].name, "default", sizeof(out[0].name) - 1);
        count = 1;
        min_x = 0;
        min_y = 0;
    }

    osd->park_x = min_x - osd->width - 200;
    osd->park_y = min_y - osd->height - 200;
    return count;
}

static bool rect_already_present(const MonitorRect *list, int count, const MonitorRect *cand) {
    for (int i = 0; i < count; i++) {
        if (list[i].x == cand->x && list[i].y == cand->y &&
            list[i].width == cand->width && list[i].height == cand->height) {
            return true;
        }
    }
    return false;
}

static int select_target_monitors(OSDContext *osd, const AppConfig *config,
                                  MonitorRect *targets, int max_targets) {
    MonitorRect all[MAX_OSD_MONITORS];
    int total = query_all_monitors(osd, all, MAX_OSD_MONITORS);
    if (total <= 0) return 0;

    const char *pref = (config && config->monitor[0] != '\0') ? config->monitor : "primary";

    if (strcasecmp(pref, "all") == 0) {
        int n = 0;
        for (int i = 0; i < total && n < max_targets; i++) {
            // Avoid stacking duplicate windows on mirrored monitors with identical geometry.
            if (!rect_already_present(targets, n, &all[i])) {
                targets[n++] = all[i];
            }
        }
        return n > 0 ? n : 0;
    }

    if (strcasecmp(pref, "primary") != 0) {
        for (int i = 0; i < total; i++) {
            if (strcasecmp(all[i].name, pref) == 0) {
                targets[0] = all[i];
                return 1;
            }
        }
    }

    // Default or fallback when the configured monitor is disconnected: primary monitor.
    for (int i = 0; i < total; i++) {
        if (all[i].primary) {
            targets[0] = all[i];
            return 1;
        }
    }

    targets[0] = all[0];
    return 1;
}

static void calculate_coords(const MonitorRect *mon, int win_w, int win_h, const AppConfig *config, int *out_x, int *out_y) {
    int sw = mon->width;
    int sh = mon->height;

    int lx = 0, ly = 0;
    int mx = config->margin_x;
    int my = config->margin_y;

    switch (config->position) {
        case POS_TOP_LEFT:
            lx = mx;
            ly = my;
            break;
        case POS_TOP_CENTER:
            lx = (sw - win_w) / 2;
            ly = my;
            break;
        case POS_TOP_RIGHT:
            lx = sw - win_w - mx;
            ly = my;
            break;
        case POS_MIDDLE_LEFT:
            lx = mx;
            ly = (sh - win_h) / 2;
            break;
        case POS_CENTER:
            lx = (sw - win_w) / 2;
            ly = (sh - win_h) / 2;
            break;
        case POS_MIDDLE_RIGHT:
            lx = sw - win_w - mx;
            ly = (sh - win_h) / 2;
            break;
        case POS_BOTTOM_LEFT:
            lx = mx;
            ly = sh - win_h - my;
            break;
        case POS_BOTTOM_CENTER:
            lx = (sw - win_w) / 2;
            ly = sh - win_h - my;
            break;
        case POS_BOTTOM_RIGHT:
        default:
            lx = sw - win_w - mx;
            ly = sh - win_h - my;
            break;
    }

    if (lx < 0) lx = 0;
    if (ly < 0) ly = 0;
    *out_x = mon->x + lx;
    *out_y = mon->y + ly;
}

static Window create_osd_window(OSDContext *osd, const AppConfig *config) {
    Display *d = osd->display;
    Window root = RootWindow(d, osd->screen);

    XSetWindowAttributes attrs;
    attrs.override_redirect = True;
    attrs.background_pixel = config->bg_color;
    attrs.border_pixel = config->border_on;

    Window win = XCreateWindow(d, root, osd->park_x, osd->park_y, osd->width, osd->height,
                               config->border_width,
                               CopyFromParent, InputOutput,
                               CopyFromParent,
                               CWOverrideRedirect | CWBackPixel | CWBorderPixel,
                               &attrs);
    if (!win) {
        return None;
    }

    XChangeProperty(d, win, osd->atom_net_wm_win_type, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&osd->atom_net_type_notification, 1);
    XChangeProperty(d, win, osd->atom_net_wm_state, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&osd->atom_net_wm_state_above, 1);
    XSelectInput(d, win, ExposureMask | ButtonPressMask);

    // Pre-map the window once, fully transparent and off-screen. Showing the OSD later is then
    // just "draw + move + opacity" in one batched request: no map/unmap round trip and no
    // compositor map animation on each key press (this is what makes it feel instant).
    osd_set_window_opacity_nf(osd, win, 0.0f);
    XMoveWindow(d, win, osd->park_x, osd->park_y);
    XMapWindow(d, win);
    return win;
}

static bool ensure_osd_windows(OSDContext *osd, const AppConfig *config, int needed) {
    if (needed > MAX_OSD_MONITORS) needed = MAX_OSD_MONITORS;
    while (osd->window_count < needed) {
        Window win = create_osd_window(osd, config);
        if (!win) break;
        osd->windows[osd->window_count++] = win;
    }
    return osd->window_count > 0;
}

bool osd_init(OSDContext *osd, Display *d, int screen, const AppConfig *config) {
    if (!osd || !d) return false;
    memset(osd, 0, sizeof(*osd));

    osd->display = d;
    osd->screen = screen;
    osd->width = 176;
    osd->height = 42;
    osd->visible = false;
    osd->current_key = KEY_CAPS_LOCK;
    osd->current_state = true;
    osd->current_opacity = 1.0f;
    osd->park_x = -(osd->width + 200);
    osd->park_y = -(osd->height + 200);

    osd->atom_net_opacity = XInternAtom(d, "_NET_WM_WINDOW_OPACITY", False);
    osd->atom_net_wm_win_type = XInternAtom(d, "_NET_WM_WINDOW_TYPE", False);
    osd->atom_net_type_notification = XInternAtom(d, "_NET_WM_WINDOW_TYPE_NOTIFICATION", False);
    osd->atom_net_wm_state = XInternAtom(d, "_NET_WM_STATE", False);
    osd->atom_net_wm_state_above = XInternAtom(d, "_NET_WM_STATE_ABOVE", False);

    // Initialize Cairo and XRandR dynamically
    osd->cairo_available = cairo_api_load(&osd->cairo);
    osd->randr_available = randr_api_load(&osd->randr);

    MonitorRect targets[MAX_OSD_MONITORS];
    int target_count = select_target_monitors(osd, config, targets, MAX_OSD_MONITORS);
    if (target_count < 1) target_count = 1;

    if (!ensure_osd_windows(osd, config, target_count)) {
        fprintf(stderr, "Error: Failed to create OSD window.\n");
        return false;
    }

    osd->pixmap = XCreatePixmap(d, osd->windows[0], osd->width, osd->height, DefaultDepth(d, screen));
    osd->gc = XCreateGC(d, osd->windows[0], 0, NULL);

    char **missing = NULL;
    int missing_count = 0;
    char *def_str = NULL;
    osd->font_title = XCreateFontSet(d,
        "-*-segoe ui-medium-r-*-*-14-*-*-*-*-*-*-*,-*-dejavu sans-medium-r-*-*-14-*-*-*-*-*-*-*,-*-liberation sans-medium-r-*-*-14-*-*-*-*-*-*-*,-*-helvetica-medium-r-*-*-14-*-*-*-*-*-*-*,-*-*-medium-r-*-*-14-*-*-*-*-*-*-*,fixed",
        &missing, &missing_count, &def_str);

    XFlush(d);
    return true;
}

void osd_destroy(OSDContext *osd) {
    if (!osd || !osd->display) return;

    // Do NOT dlclose Cairo or XRandR handles: X11 extensions may register display-close hooks
    // invoked during XCloseDisplay(). Unmapping them can cause a segfault.
    osd->cairo_available = false;
    osd->randr_available = false;

    if (osd->pixmap) {
        XFreePixmap(osd->display, osd->pixmap);
        osd->pixmap = None;
    }
    if (osd->gc) {
        XFreeGC(osd->display, osd->gc);
        osd->gc = NULL;
    }
    if (osd->font_title) {
        XFreeFontSet(osd->display, osd->font_title);
        osd->font_title = NULL;
    }
    for (int i = 0; i < osd->window_count; i++) {
        if (osd->windows[i]) {
            XDestroyWindow(osd->display, osd->windows[i]);
            osd->windows[i] = None;
        }
    }
    osd->window_count = 0;
    osd->active_window_count = 0;
    osd->visible = false;
}

void osd_set_opacity(OSDContext *osd, float opacity) {
    if (!osd || !osd->display || osd->window_count == 0) return;
    osd_set_opacity_nf(osd, opacity);
    XFlush(osd->display);
}

// Draws the current state into the pixmap and copies it to the window (no flush).
static void osd_draw(OSDContext *osd, const AppConfig *config) {
    Display *d = osd->display;
    Pixmap pix = osd->pixmap;
    GC gc = osd->gc;
    int w = osd->width;
    int h = osd->height;

    const char *text = indicator_get_status_text(config, osd->current_key, osd->current_state);

    if (osd->cairo_available) {
        Visual *visual = DefaultVisual(d, osd->screen);
        cairo_surface_t *surf = osd->cairo.xlib_surface_create(d, pix, visual, w, h);
        if (surf) {
            cairo_t *cr = osd->cairo.create(surf);
            if (cr) {
                // 1. Solid background #424242 (matching cli_preview.png)
                double bg_r = ((config->bg_color >> 16) & 0xFF) / 255.0;
                double bg_g = ((config->bg_color >> 8) & 0xFF) / 255.0;
                double bg_b = (config->bg_color & 0xFF) / 255.0;
                osd->cairo.set_source_rgb(cr, bg_r, bg_g, bg_b);
                osd->cairo.rectangle(cr, 0, 0, w, h);
                osd->cairo.fill(cr);

                // 2. Solid border: #4DB434 (Green) if active, #B4344D (Red) if inactive
                unsigned long border_col = osd->current_state ? config->border_on : config->border_off;
                double b_r = ((border_col >> 16) & 0xFF) / 255.0;
                double b_g = ((border_col >> 8) & 0xFF) / 255.0;
                double b_b = (border_col & 0xFF) / 255.0;
                osd->cairo.set_source_rgb(cr, b_r, b_g, b_b);
                double bw = config->border_width > 0 ? (double)config->border_width : 2.0;
                osd->cairo.set_line_width(cr, bw);
                double half_bw = bw / 2.0;
                osd->cairo.rectangle(cr, half_bw, half_bw, w - bw, h - bw);
                osd->cairo.stroke(cr);

                // 3. Status text in Segoe UI font with subpixel anti-aliasing
                if (text && text[0] != '\0') {
                    osd->cairo.select_font_face(cr, "Segoe UI", 0, 0);
                    osd->cairo.set_font_size(cr, 15.0);
                    osd->cairo.set_antialias(cr, 3 /* CAIRO_ANTIALIAS_SUBPIXEL */);

                    cairo_text_extents_t ext;
                    osd->cairo.text_extents(cr, text, &ext);

                    double tx = (w - ext.width) / 2.0 - ext.x_bearing;
                    double ty = (h - ext.height) / 2.0 - ext.y_bearing;

                    double t_r = ((config->text_color >> 16) & 0xFF) / 255.0;
                    double t_g = ((config->text_color >> 8) & 0xFF) / 255.0;
                    double t_b = (config->text_color & 0xFF) / 255.0;
                    osd->cairo.set_source_rgb(cr, t_r, t_g, t_b);
                    osd->cairo.move_to(cr, tx, ty);
                    osd->cairo.show_text(cr, text);
                }

                osd->cairo.destroy(cr);
            }
            osd->cairo.surface_destroy(surf);
        }
    } else {
        // Fallback X11 drawing
        XSetForeground(d, gc, config->bg_color);
        XFillRectangle(d, pix, gc, 0, 0, w, h);

        unsigned long border_col = osd->current_state ? config->border_on : config->border_off;
        XSetForeground(d, gc, border_col);
        XSetLineAttributes(d, gc, config->border_width, LineSolid, CapButt, JoinMiter);
        XDrawRectangle(d, pix, gc, 0, 0, w - 1, h - 1);

        if (osd->font_title && text) {
            XRectangle ink, logical;
            Xutf8TextExtents(osd->font_title, text, strlen(text), &ink, &logical);

            int text_x = (w - logical.width) / 2;
            int text_y = (h + logical.height) / 2 - 2;

            XSetForeground(d, gc, config->text_color);
            Xutf8DrawString(d, pix, osd->font_title, gc, text_x, text_y, text, strlen(text));
        }
    }

    // Copy Pixmap to every active OSD window
    for (int i = 0; i < osd->active_window_count; i++) {
        if (osd->windows[i]) {
            XCopyArea(d, pix, osd->windows[i], gc, 0, 0, w, h, 0, 0);
        }
    }
}

void osd_redraw(OSDContext *osd, const AppConfig *config) {
    if (!osd || !osd->display || !osd->pixmap) return;
    osd_draw(osd, config);
    XFlush(osd->display);
}

void osd_show(OSDContext *osd, const AppConfig *config, LockKeyType key, bool is_on) {
    if (!osd || !osd->display || osd->window_count == 0) return;

    osd->current_key = key;
    osd->current_state = is_on;
    osd->total_duration_ms = config->duration_ms > 0 ? config->duration_ms : 1200;

    // Start the timeline first: the clock must begin at the key press, not after X round trips.
    clock_gettime(CLOCK_MONOTONIC, &osd->show_time);

    // Re-query monitors on every show so hotplugging / layout changes take effect immediately.
    MonitorRect targets[MAX_OSD_MONITORS];
    int target_count = select_target_monitors(osd, config, targets, MAX_OSD_MONITORS);
    if (target_count <= 0) return;

    ensure_osd_windows(osd, config, target_count);
    if (target_count > osd->window_count) target_count = osd->window_count;

    // Compute text length to dynamically size the box if text is longer
    const char *text = indicator_get_status_text(config, key, is_on);
    int target_w = 176;
    if (text) {
        if (osd->cairo_available) {
            Visual *visual = DefaultVisual(osd->display, osd->screen);
            cairo_surface_t *surf = osd->cairo.xlib_surface_create(osd->display, osd->pixmap, visual, osd->width, osd->height);
            if (surf) {
                cairo_t *cr = osd->cairo.create(surf);
                if (cr) {
                    osd->cairo.select_font_face(cr, "Segoe UI", 0, 0);
                    osd->cairo.set_font_size(cr, 15.0);
                    cairo_text_extents_t ext;
                    osd->cairo.text_extents(cr, text, &ext);
                    int needed_w = (int)(ext.width + 36.5);
                    if (needed_w > target_w) target_w = needed_w;
                    osd->cairo.destroy(cr);
                }
                osd->cairo.surface_destroy(surf);
            }
        } else if (osd->font_title) {
            XRectangle ink, logical;
            Xutf8TextExtents(osd->font_title, text, strlen(text), &ink, &logical);
            int needed_w = logical.width + 36;
            if (needed_w > target_w) target_w = needed_w;
        }
    }

    // Resize windows and pixmap if width changed (only happens for longer custom texts)
    if (target_w != osd->width) {
        osd->width = target_w;
        if (osd->pixmap) {
            XFreePixmap(osd->display, osd->pixmap);
            osd->pixmap = XCreatePixmap(osd->display, osd->windows[0], osd->width, osd->height,
                                        DefaultDepth(osd->display, osd->screen));
        }
        for (int i = 0; i < osd->window_count; i++) {
            if (osd->windows[i]) {
                XResizeWindow(osd->display, osd->windows[i], osd->width, osd->height);
            }
        }
    }

    // Park and hide any previously active windows that are no longer targeted.
    for (int i = target_count; i < osd->window_count; i++) {
        if (osd->windows[i]) {
            osd_set_window_opacity_nf(osd, osd->windows[i], 0.0f);
            XMoveWindow(osd->display, osd->windows[i], osd->park_x, osd->park_y);
        }
    }

    osd->active_window_count = target_count;

    // Batch everything into ONE write to the X server, ordered so the compositor never shows a
    // stale frame: 1) paint the new content while still off-screen/transparent,
    // 2) move into place, 3) raise, 4) make opaque last.
    osd_draw(osd, config);
    for (int i = 0; i < osd->active_window_count; i++) {
        int win_x = 0, win_y = 0;
        calculate_coords(&targets[i], osd->width, osd->height, config, &win_x, &win_y);
        XMoveWindow(osd->display, osd->windows[i], win_x, win_y);
        XRaiseWindow(osd->display, osd->windows[i]);
    }
    osd_set_opacity_nf(osd, 1.0f);
    XFlush(osd->display);
    osd->visible = true;

    // Timeout calculation
    if (indicator_is_persistent(config, key, is_on)) {
        osd->hide_time.tv_sec = 0;
        osd->hide_time.tv_nsec = 0;
    } else {
        osd->hide_time = osd->show_time;
        long sec = osd->total_duration_ms / 1000;
        long nsec = (osd->total_duration_ms % 1000) * 1000000L;
        osd->hide_time.tv_sec += sec;
        osd->hide_time.tv_nsec += nsec;
        if (osd->hide_time.tv_nsec >= 1000000000L) {
            osd->hide_time.tv_sec += 1;
            osd->hide_time.tv_nsec -= 1000000000L;
        }
    }
}

void osd_hide(OSDContext *osd) {
    if (!osd || !osd->display || osd->window_count == 0) return;
    if (osd->visible) {
        // Keep the windows mapped: just make them transparent and park them off-screen.
        osd_set_opacity_nf(osd, 0.0f);
        for (int i = 0; i < osd->window_count; i++) {
            if (osd->windows[i]) {
                XMoveWindow(osd->display, osd->windows[i], osd->park_x, osd->park_y);
            }
        }
        osd->active_window_count = 0;
        XFlush(osd->display);
        osd->visible = false;
    }
}

bool osd_is_visible(const OSDContext *osd) {
    return osd ? osd->visible : false;
}

void osd_update_animation(OSDContext *osd, const AppConfig *config) {
    if (!osd || !osd->visible) return;
    if (indicator_is_persistent(config, osd->current_key, osd->current_state)) {
        return;
    }

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    long elapsed_ms = (now.tv_sec - osd->show_time.tv_sec) * 1000 +
                      (now.tv_nsec - osd->show_time.tv_nsec) / 1000000L;

    if (elapsed_ms >= osd->total_duration_ms) {
        osd_hide(osd);
        return;
    }

    // Exact Windows CapsLockIndicator timing: 50% solid hold, 50% linear fade-out
    long hold_time = osd->total_duration_ms / 2;

    if (elapsed_ms < hold_time) {
        if (osd->current_opacity != 1.0f) {
            osd_set_opacity(osd, 1.0f);
        }
    } else {
        float progress = (float)(elapsed_ms - hold_time) / (float)(osd->total_duration_ms - hold_time);
        if (progress > 1.0f) progress = 1.0f;
        float opacity = 1.0f - progress;
        osd_set_opacity(osd, opacity);
    }
}

long osd_get_remaining_ms(const OSDContext *osd) {
    if (!osd || !osd->visible) return -1;
    if (osd->hide_time.tv_sec == 0 && osd->hide_time.tv_nsec == 0) {
        return -1; // Persistent
    }

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    long elapsed_ms = (now.tv_sec - osd->show_time.tv_sec) * 1000 +
                      (now.tv_nsec - osd->show_time.tv_nsec) / 1000000L;

    if (elapsed_ms >= osd->total_duration_ms) {
        return 0; // expired
    }

    long hold_time = osd->total_duration_ms / 2;
    if (elapsed_ms < hold_time) {
        long until_fade = hold_time - elapsed_ms;
        return (until_fade > 16) ? 16 : (until_fade > 0 ? until_fade : 1);
    } else {
        long remaining = osd->total_duration_ms - elapsed_ms;
        return (remaining > 16) ? 16 : (remaining > 0 ? remaining : 1);
    }
}

void osd_handle_event(OSDContext *osd, const AppConfig *config, XEvent *ev) {
    if (!osd || !ev) return;

    bool is_osd_win = false;
    for (int i = 0; i < osd->window_count; i++) {
        if (osd->windows[i] && ev->xany.window == osd->windows[i]) {
            is_osd_win = true;
            break;
        }
    }
    if (!is_osd_win) return;

    if (ev->type == Expose && ev->xexpose.count == 0) {
        osd_redraw(osd, config);
    } else if (ev->type == ButtonPress) {
        if (config->dismiss_on_click) {
            osd_hide(osd);
        }
    }
}
