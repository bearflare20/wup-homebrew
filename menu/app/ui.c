/* The Homebrew Menu's screens, with LVGL's stock widgets and theme. Every screen is a function that builds it from
 * the current state; the screens in use are a stack (B goes back). Work that takes time (scanning, joining,
 * installing) never runs inside an LVGL event: the event defers it to ui_step(), in the menu's main loop. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include "menu.h"
#include "wup_hw.h"
#include "wupfmt.h"
#include "ftpd.h"
#include "catalog.h"
#include "release.h"
#include "version.h"

typedef void (*screen_fn)(lv_obj_t *scr);
static void kb_screen(lv_obj_t *scr);
static lv_obj_t *kb_obj;                           /* the keyboard on screen: its key selection clicks as it moves */
static screen_fn stack[8];
static int depth;                                  /* stack[depth] is showing; 0 = home */
static void (*deferred)(void);
static int home_sel;
static lv_obj_t *status, *battery, *clk;                 /* the title bar's Wi-Fi (and charging) symbols; the battery's charge */

/* Which row has the focus is kept per screen: a screen built again (a setting changed) or returned to (B) shows
   the same row selected, not the first. */
static int focus_at[8], shown = -1;
static int focused_index(void) {
    lv_group_t *g = lv_group_get_default();
    lv_obj_t *f = lv_group_get_focused(g);
    for (uint32_t i = 0; f && i < lv_group_get_obj_count(g); i++) if (lv_group_get_obj_by_index(g, i) == f) return (int)i;
    return 0;
}
static void status_text(void);
static lv_obj_t *bright_row;                       /* (Settings' Brightness row, while it shows) */
static int quiet;                                  /* (focus set by the menu itself: no click) */
static int going;                                  /* how the next show() comes in: 1 on, -1 back, 0 at once (rebuilt) */
static void show(void) {                           /* build stack[depth] again and switch to it */
    quiet = 1;
    lv_group_t *g = lv_group_get_default();
    lv_obj_t *scr = lv_obj_create(NULL);
    if (shown >= 0 && shown <= depth) focus_at[shown] = focused_index();     /* (a screen left by B forgets its row) */
    lv_group_remove_all_objs(g);
    status = battery = clk = 0;
    bright_row = NULL;
    { int remote = 0; for (int k = 0; k <= depth; k++) remote |= remote_owns(stack[k]);
      wup_lvgl_touch_enable(remote); }             /* (the buttons only; the TV remote, and what it opens, is touched) */
    stack[depth](scr);
    status_text();
    lv_obj_t *f = stack[depth] != kb_screen && focus_at[depth] < (int)lv_group_get_obj_count(g) ? lv_group_get_obj_by_index(g, (uint32_t)focus_at[depth]) : 0;
    if (!f && lv_group_get_obj_count(g)) f = lv_group_get_obj_by_index(g, 0);
    if (f && stack[depth] != kb_screen) { lv_group_focus_obj(f); lv_obj_add_state(f, LV_STATE_FOCUS_KEY); }   /* shown selected, as after a button press */
    shown = depth;
    quiet = 0;
    wup_lvgl_load(scr, lv_obj_get_child(scr, 1), going);   /* (fading in, its content sliding in: going on or back) */
    going = 0;
}
/* How screens come in: home's places (Settings, the App Store, Stream, the Netloader, the remote) fade in where they
   are, and fade back to home; the pages within a place slide in from the right, and back from the left */
static void push(screen_fn f) { if (depth < 7) { sound_click(); stack[++depth] = f; focus_at[depth] = 0; going = depth == 1 ? 2 : 1; show(); } }
static void pop(void) { if (depth > 0) { sound_click(); depth--; going = depth == 0 ? 2 : -1; show(); } }
static void on_group_focus(lv_group_t *g) {
    if (!quiet) sound_click();
    lv_obj_t *f = lv_group_get_focused(g);          /* the last row that can be selected: the list shows its end too */
    uint32_t n = lv_group_get_obj_count(g);         /* (rows below it that only show something, like Storage) */
    if (f && n && lv_group_get_obj_by_index(g, n - 1) == f) lv_obj_scroll_to_y(lv_obj_get_parent(f), LV_COORD_MAX, quiet ? LV_ANIM_OFF : LV_ANIM_ON);
}
static void defer(void (*f)(void)) { deferred = f; }
/* Slow work (the network, the flash, a key derived from a password) on a thread of its own, below the screen's in
   priority (now above: see job_start): the screen goes on drawing while it runs, and a spinner keeps turning (it stalled whenever the work ran
   here, between the few times it let the screen draw). While a job runs the screen is drawn about 30 times a second
   and sleeps in between (main.c), so the work has most of the time: a secure connection's setup is quick enough that
   the server waits for it (2.3.3 drew as often as it could, and Software Update's server gave up). The work touches
   nothing of LVGL's; while it runs the menu takes no buttons (but for a quiet one), and its own use of the storage and
   the network pauses (ui_busy: menu_poll, the autojoin). Then `after` runs here, on the screen's thread. A bar's
   progress comes back through job_pct. */
static void (*job_work)(void), (*job_after)(void), (*next_work)(void), (*next_after)(void);
static volatile int job_state, job_pct = -1;      /* job_state: 0 none, 1 working, 2 done */
static int job_quiet, next_quiet;                  /* quiet: the buttons go on working (the look for updates at start) */
int ui_busy(void) { return job_state != 0; }
static void job_entry(void *a) { (void)a; job_work(); job_state = 2; }
static void job_start(void (*work)(void), void (*after)(void), int quiet) {
    if (job_state) { next_work = work; next_after = after; next_quiet = quiet; return; }   /* (after the one running) */
    job_work = work; job_after = after; job_quiet = quiet; job_pct = -1; job_state = 1;
    /* (128 KB: a secure connection needs much of it. Above the screen's thread: it sleeps while it waits (the network,
       the flash), and the screen draws then; below it, a frame being drawn kept it from the flash past the driver's
       100 ms for a write, which counts as time-out: "the files couldn't be written") */
    int h = wup_thread_start(job_entry, 0, 128 * 1024, 1);
    if (h < 0) { work(); job_state = 2; } else wup_thread_detach(h);
}
static void bg(void (*work)(void), void (*after)(void)) { job_start(work, after, 0); }
static void job_finish(void) {                     /* (the screen's thread: a job has ended) */
    job_state = 0;
    if (job_after) job_after();
    if (next_work) { void (*w)(void) = next_work, (*a)(void) = next_after; int q = next_quiet; next_work = 0; job_start(w, a, q); }
}
static void job_wait(void) {                       /* (a quiet one, before something that uses the network or starts an app) */
    while (job_state || next_work) { if (job_state == 2) job_finish(); else wup_sleep(10); }
}

/* ---- the parts of a screen */
#define HUD 20                                     /* the size of everything in the bars: button badges, Wi-Fi, battery */
#define TITLE_H 64                                 /* the title bar's height */
#define HINTS_H 44                                 /* the hint bar's */
/* the hints at the bottom right: "B Back    A Select" -> for each, the button as a round badge, then what it does */
static void hint_bar(lv_obj_t *scr, const char *hints) {
    lv_color_t ink = M.cfg.light ? lv_color_hex(0x202124) : lv_color_hex(0xf2f2f2), paper = M.cfg.light ? lv_color_white() : lv_color_hex(0x15171a);
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, LV_PCT(100), HINTS_H); lv_obj_set_style_pad_hor(bar, 32, 0); lv_obj_set_style_pad_column(bar, 6, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    if (!depth) {                                   /* home: the menu's version at the left */
        lv_obj_t *v = lv_label_create(bar);
        lv_label_set_text(v, "v" MENU_VERSION); lv_obj_set_style_text_font(v, &inter_16, 0); lv_obj_set_style_text_opa(v, LV_OPA_50, 0);
        lv_obj_set_flex_grow(v, 1);
    }
    for (const char *p = hints; *p; ) {
        char key[2] = { *p, 0 }, what[32]; int n = 0;
        p++; while (*p == ' ') p++;
        while (*p && !(p[0] == ' ' && p[1] == ' ') && n < 31) what[n++] = *p++;
        what[n] = 0; while (*p == ' ') p++;
        lv_obj_t *badge = lv_obj_create(bar);
        lv_obj_remove_style_all(badge);
        lv_obj_set_size(badge, HUD, HUD); lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(badge, ink, 0); lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
        if (key[0] == '+' || key[0] == '-') {        /* (drawn, not a glyph: the font's sit low, and small) */
            for (int v = 0; v < (key[0] == '+' ? 2 : 1); v++) {
                lv_obj_t *r = lv_obj_create(badge);
                lv_obj_remove_style_all(r);
                lv_obj_set_size(r, v ? 2 : 10, v ? 10 : 2); lv_obj_set_style_radius(r, 1, 0);
                lv_obj_set_style_bg_color(r, paper, 0); lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0); lv_obj_center(r);
            }
        } else {
            lv_obj_t *k = lv_label_create(badge);
            lv_label_set_text(k, key); lv_obj_set_style_text_font(k, &inter_hud, 0); lv_obj_set_style_text_color(k, paper, 0); lv_obj_align(k, LV_ALIGN_CENTER, 0, 0);
        }
        lv_obj_t *t = lv_label_create(bar);
        lv_label_set_text(t, what); lv_obj_set_style_text_font(t, &inter_16, 0); lv_obj_set_style_text_opa(t, LV_OPA_70, 0);
        lv_obj_set_style_pad_right(t, 16, 0);
    }
}
/* the menu's mark beside its name at home: a rounded tile in the Wii U's blue with a U cut through it (our own drawing,
   in the spirit of the console's; made once, its edges smoothed, the cut showing the bar's colour) */
#define MARK_W 38
#define MARK_H 28                                   /* (the name's capitals are 24 pixels: 2 more above and below, as a
                                                       rounded shape looks smaller than its height) */
static const void *mark(void) {
    static uint8_t px[MARK_W * MARK_H * 3];
    static lv_image_dsc_t d;
    if (d.data) return &d;
    const float rad = 6.0f, cx = MARK_W / 2.0f, r = 6.8f, s = 2.1f, yc = 12.0f;    /* the tile's corners; the U: its
                                                                                        bend's radius, half its stroke */
    uint16_t blue = (uint16_t)((0x00 >> 3) << 11 | (0x96 >> 2) << 5 | 0xc8 >> 3);   /* #0096C8 */
    for (int y = 0; y < MARK_H; y++) for (int x = 0; x < MARK_W; x++) {
        int in = 0;
        for (int sy = 0; sy < 4; sy++) for (int sx = 0; sx < 4; sx++) {   /* (4 x 4 samples a pixel: smooth edges) */
            float fx = x + (sx + 0.5f) / 4, fy = y + (sy + 0.5f) / 4;
            float qx = fx < rad ? rad : fx > MARK_W - rad ? MARK_W - rad : fx, qy = fy < rad ? rad : fy > MARK_H - rad ? MARK_H - rad : fy;
            if ((fx - qx) * (fx - qx) + (fy - qy) * (fy - qy) > rad * rad) continue;   /* outside the tile */
            float dx = fx - cx, dy = fy - yc, u;
            if (fy <= yc) u = (dx < 0 ? -dx : dx) - r;                     /* the U's sides, open at the top */
            else u = __builtin_sqrtf(dx * dx + dy * dy) - r;               /* its bend */
            if ((u < 0 ? -u : u) <= s) continue;                           /* in the U: cut */
            in++;
        }
        ((uint16_t *)px)[y * MARK_W + x] = blue;
        px[MARK_W * MARK_H * 2 + y * MARK_W + x] = (uint8_t)(in * 255 / 16);
    }
    d.header.magic = LV_IMAGE_HEADER_MAGIC; d.header.cf = LV_COLOR_FORMAT_RGB565A8;
    d.header.w = MARK_W; d.header.h = MARK_H; d.header.stride = MARK_W * 2;
    d.data = px; d.data_size = sizeof px;
    return &d;
}
/* Wi-Fi, charging and the battery, on every screen, at the size of the button badges: -> the row holding them */
static lv_obj_t *status_box(lv_obj_t *bar) {
    lv_color_t ink = M.cfg.light ? lv_color_hex(0x202124) : lv_color_hex(0xf2f2f2);
    lv_obj_t *st = lv_obj_create(bar);
    lv_obj_remove_style_all(st); lv_obj_set_size(st, LV_SIZE_CONTENT, 28); lv_obj_set_style_pad_column(st, 10, 0);
    lv_obj_remove_flag(st, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(st, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(st, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    status = lv_label_create(st); lv_label_set_text(status, ""); lv_obj_set_style_text_color(status, ink, 0);
    lv_obj_t *bat = lv_obj_create(st);            /* the battery: a body with its charge inside, and the tip */
    lv_obj_remove_style_all(bat); lv_obj_set_size(bat, 36, HUD - 4);
    lv_obj_t *body = lv_obj_create(bat);
    lv_obj_remove_style_all(body); lv_obj_set_size(body, 32, HUD - 4); lv_obj_set_style_radius(body, 4, 0);
    lv_obj_set_style_border_width(body, 2, 0); lv_obj_set_style_border_color(body, ink, 0); lv_obj_set_style_pad_all(body, 2, 0);
    battery = lv_obj_create(body);
    lv_obj_remove_style_all(battery); lv_obj_set_height(battery, LV_PCT(100)); lv_obj_set_style_radius(battery, 1, 0);
    lv_obj_set_style_bg_color(battery, ink, 0); lv_obj_set_style_bg_opa(battery, LV_OPA_COVER, 0);
    lv_obj_t *tip = lv_obj_create(bat);
    lv_obj_remove_style_all(tip); lv_obj_set_size(tip, 3, 7); lv_obj_align(tip, LV_ALIGN_RIGHT_MID, 0, 0); lv_obj_set_style_radius(tip, 1, 0);
    lv_obj_set_style_bg_color(tip, ink, 0); lv_obj_set_style_bg_opa(tip, LV_OPA_COVER, 0);
    clk = lv_label_create(st); lv_label_set_text(clk, ""); lv_obj_set_style_text_color(clk, ink, 0);   /* the time, once known */
    return st;
}
static lv_obj_t *page(lv_obj_t *scr, const char *title, const char *hints) {
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(scr, 0, 0); lv_obj_set_style_pad_row(scr, 0, 0);
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_remove_style_all(bar);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);         /* (a title bar never scrolls: it was draggable by its clock) */
    lv_obj_set_size(bar, LV_PCT(100), TITLE_H); lv_obj_set_style_pad_hor(bar, 32, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *head = bar;
    if (!depth) {                                   /* home: the mark, then the name */
        head = lv_obj_create(bar);
        lv_obj_remove_style_all(head); lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE); lv_obj_set_size(head, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(head, 12, 0);
        lv_obj_t *m = lv_image_create(head); lv_image_set_src(m, mark());
        lv_obj_set_style_translate_y(m, 0, 0);       /* (half a pixel below the capitals' middle: it looks centred so) */
    }
    lv_obj_t *t = lv_label_create(head);
    lv_label_set_text(t, title); lv_obj_set_style_text_font(t, &inter_32, 0);
    status_box(bar);
    lv_obj_t *list = lv_list_create(scr);
    lv_obj_set_width(list, LV_PCT(100)); lv_obj_set_flex_grow(list, 1);
    lv_obj_set_style_radius(list, 0, 0); lv_obj_set_style_border_width(list, 0, 0); lv_obj_set_style_pad_hor(list, 24, 0);
    /* One fill under the list instead of three: the theme filled the screen (grey), the list (white) and every row
       (white) on each frame of a scroll, and filling was two thirds of the time. Now the screen has the list's colour,
       the list and its rows nothing (a row only when selected or pressed: row), and the two bars the screen's grey */
    lv_color_t back = lv_obj_get_style_bg_color(scr, 0), card = lv_obj_get_style_bg_color(list, 0);
    lv_obj_set_style_bg_color(scr, card, 0);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(bar, back, 0); lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    hint_bar(scr, hints);
    lv_obj_t *hb = lv_obj_get_child(scr, -1);
    lv_obj_set_style_bg_color(hb, back, 0); lv_obj_set_style_bg_opa(hb, LV_OPA_COVER, 0);
    return list;
}
/* a touch screen's bar (the TV remote, remote.c): the title bar as page() makes it, with slots for touch controls:
   left (before the title), after (after it), right (after the status). -> the area below, the whole rest of the
   screen in the list's colour (no hint bar: nothing on these screens is for the buttons) */
lv_obj_t *ui_bar(lv_obj_t *scr, const char *title, lv_obj_t **left, lv_obj_t **after, lv_obj_t **right) {
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(scr, 0, 0); lv_obj_set_style_pad_row(scr, 0, 0);
    lv_color_t back = lv_obj_get_style_bg_color(scr, 0);
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_remove_style_all(bar);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);         /* (a title bar never scrolls: it was draggable by its clock) */
    lv_obj_set_size(bar, LV_PCT(100), TITLE_H);
    lv_obj_set_style_pad_left(bar, left ? 20 : 32, 0); lv_obj_set_style_pad_right(bar, right ? 20 : 32, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_color(bar, back, 0); lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_t *head = lv_obj_create(bar);
    lv_obj_remove_style_all(head); lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE); lv_obj_set_size(head, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(head, 14, 0);
    lv_obj_t *slot;
    if (left) { slot = *left = lv_obj_create(head); lv_obj_remove_style_all(slot); lv_obj_set_size(slot, LV_SIZE_CONTENT, LV_SIZE_CONTENT); }
    lv_obj_t *t = lv_label_create(head);
    lv_label_set_text(t, title); lv_obj_set_style_text_font(t, &inter_32, 0);
    if (after) { slot = *after = lv_obj_create(head); lv_obj_remove_style_all(slot); lv_obj_set_size(slot, LV_SIZE_CONTENT, LV_SIZE_CONTENT); }
    lv_obj_t *st = status_box(bar);
    if (right) {
        lv_obj_set_height(st, 44);                   /* (room for a round button: 28 cut off its top and bottom) */
        slot = *right = lv_obj_create(st); lv_obj_remove_style_all(slot); lv_obj_set_size(slot, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(slot, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(slot, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(slot, 10, 0); lv_obj_set_style_pad_left(slot, 8, 0);
    }
    lv_obj_t *area = lv_obj_create(scr);
    lv_color_t card = lv_obj_get_style_bg_color(area, 0);     /* (the theme's card: the colour lists have) */
    lv_obj_remove_style_all(area);
    lv_obj_set_width(area, LV_PCT(100)); lv_obj_set_flex_grow(area, 1); lv_obj_remove_flag(area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(area, card, 0); lv_obj_set_style_bg_opa(area, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(scr, card, 0);
    return area;
}
void ui_push(ui_screen_fn f) { push(f); }
void ui_pop(void) { pop(); }
void ui_home(void) { if (depth) { sound_click(); depth = 0; going = 2; show(); } }
void ui_defer(void (*f)(void)) { defer(f); }
ui_screen_fn ui_top(void) { return stack[depth]; }
/* a page's list holding one thing in the middle (a wait, an empty home): in the middle of the screen, not of the list.
   The title bar is taller than the hint bar, so the list's middle is (TITLE_H - HINTS_H) / 2 below the screen's */
static void centred(lv_obj_t *list) {
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_bottom(list, lv_obj_get_style_pad_top(list, 0) + TITLE_H - HINTS_H, 0);
}
static lv_obj_t *row(lv_obj_t *list, const void *icon, const char *text, const char *value, lv_event_cb_t cb, void *arg) {
    lv_obj_t *b = lv_list_add_button(list, icon, text);
    lv_obj_set_style_pad_ver(b, 16, 0);
    wup_lvgl_row(b);                               /* (selected: a rounded pill) */
    /* (filled only when selected or pressed: the screen's colour is the list's, page) */
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_FOCUSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_FOCUS_KEY);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
    if (icon && lv_image_src_get_type(icon) == LV_IMAGE_SRC_SYMBOL) {       /* symbols differ in width: one column, so the texts line up */
        lv_obj_t *im = lv_obj_get_child(b, 0);
        lv_obj_set_width(im, 28); lv_image_set_inner_align(im, LV_IMAGE_ALIGN_CENTER);
    }
    if (value) { lv_obj_t *v = lv_label_create(b); lv_label_set_text(v, value); lv_obj_set_style_text_opa(v, LV_OPA_60, 0); }
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, arg); else { lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE); lv_group_remove_obj(b); }
    return b;
}
static void sw_row_icon(lv_obj_t *list, const void *icon, const char *text, int on, lv_event_cb_t cb) {
    lv_obj_t *b = row(list, icon, text, NULL, cb, NULL), *s = lv_switch_create(b);
    lv_group_remove_obj(s); lv_obj_remove_flag(s, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s, 46, 24);                     /* (no taller than the text: every row the same height) */
    lv_obj_set_style_bg_color(s, lv_palette_main(LV_PALETTE_GREEN), LV_PART_INDICATOR | LV_STATE_CHECKED);   /* (blue is the selected row's)*/
    if (on) lv_obj_add_state(s, LV_STATE_CHECKED);
}
static void sw_row(lv_obj_t *list, const char *text, int on, lv_event_cb_t cb) { sw_row_icon(list, NULL, text, on, cb); }
static void note(lv_obj_t *list, const char *text) {
    lv_obj_t *l = lv_label_create(list);
    lv_label_set_text(l, text); lv_obj_set_width(l, LV_PCT(100)); lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(l, &inter_16, 0); lv_obj_set_style_text_opa(l, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(l, 16, 0); lv_obj_set_style_pad_top(l, 8, 0); lv_obj_set_style_pad_bottom(l, 20, 0);
}
static void apply_theme(void) {
    lv_display_t *d = lv_display_get_default();
    lv_display_set_theme(d, lv_theme_default_init(d, lv_palette_main(LV_PALETTE_BLUE), lv_palette_main(LV_PALETTE_RED), !M.cfg.light, &inter_20));
}

/* ---- a keyboard: a Wi-Fi password, a hidden network's name, the file sharing password */
static char kb_title[64], kb_text[160];
static const char *kb_hint = "Password"; static int kb_min = 8, kb_max = 63, kb_or_empty;
static void (*kb_done)(void);
static void kb_event(lv_event_t *e) {
    lv_obj_t *ta = lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_READY) {
        const char *t = lv_textarea_get_text(ta);
        if ((int)strlen(t) < kb_min && !(kb_or_empty && !t[0])) return;   /* (a WPA2 password: 8 or more) */
        strncpy(kb_text, t, sizeof kb_text - 1); kb_text[sizeof kb_text - 1] = 0;
        defer(kb_done);
    } else if (!lv_event_get_param(e)) defer(pop); /* the keyboard's own "put away" key. (B, which LVGL also reports as a
                                                      cancel, is kb_buttons': it deletes, or with nothing typed goes back) */
}
/* The GamePad's buttons type too, as on other consoles' keyboards: B deletes (with nothing typed: back), Y a space, X
   capitals, - symbols, + done, L and R move through the text. Each of those keys carries its button, small, in its
   corner (drawn as the key is: the keyboard has no place for children on its keys). */
static lv_obj_t *kb_ta;
static const char *kb_button(const char *key) {
    static const struct { const char *key, *button; } of[] = { { LV_SYMBOL_BACKSPACE, "B" }, { " ", "Y" }, { "ABC", "X" }, { "abc", "X" }, { "1#", "-" },
                                                               { LV_SYMBOL_OK, "+" }, { LV_SYMBOL_LEFT, "L" }, { LV_SYMBOL_RIGHT, "R" } };
    for (unsigned i = 0; key && i < sizeof of / sizeof of[0]; i++) if (!strcmp(key, of[i].key)) return of[i].button;
    return NULL;
}
static void kb_draw(lv_event_t *e) {
    lv_draw_task_t *t = lv_event_get_draw_task(e);
    lv_draw_dsc_base_t *base = lv_draw_task_get_draw_dsc(t);
    if (!base || base->part != LV_PART_ITEMS || lv_draw_task_get_type(t) != LV_DRAW_TASK_TYPE_FILL) return;
    const char *b = kb_button(lv_buttonmatrix_get_button_text(lv_event_get_target(e), base->id1));
    if (!b) return;
    lv_area_t a, at; lv_draw_task_get_area(t, &a);
    at.x1 = a.x1 + 5; at.y1 = a.y1 + 5; at.x2 = at.x1 + 17; at.y2 = at.y1 + 17;
    lv_draw_rect_dsc_t r; lv_draw_rect_dsc_init(&r);
    r.bg_color = M.cfg.light ? lv_color_hex(0x202124) : lv_color_hex(0xf2f2f2); r.bg_opa = LV_OPA_70; r.radius = LV_RADIUS_CIRCLE;
    lv_draw_rect(base->layer, &r, &at);
    lv_draw_label_dsc_t l; lv_draw_label_dsc_init(&l);
    l.font = &inter_hud; l.color = M.cfg.light ? lv_color_white() : lv_color_hex(0x15171a); l.text = b; l.align = LV_TEXT_ALIGN_CENTER;
    at.y1 += (18 - lv_font_get_line_height(&inter_hud)) / 2;
    lv_draw_label(base->layer, &l, &at);
}
static void kb_buttons(unsigned pressed, unsigned *left) {   /* the buttons that type; *left: what is for the rest of the menu */
    lv_obj_t *kb = kb_obj, *ta = kb_ta;
    *left = pressed & ~(WUP_B | WUP_Y | WUP_X | WUP_MINUS | WUP_PLUS | WUP_L | WUP_R);
    if (pressed & (WUP_B | WUP_Y | WUP_X | WUP_MINUS | WUP_PLUS | WUP_L | WUP_R)) sound_click();
    if (pressed & WUP_B) { if (lv_textarea_get_text(ta)[0]) lv_textarea_delete_char(ta); else *left |= WUP_B; }   /* (nothing typed: back) */
    if (pressed & WUP_Y) lv_textarea_add_char(ta, ' ');
    if (pressed & WUP_L) lv_textarea_cursor_left(ta);
    if (pressed & WUP_R) lv_textarea_cursor_right(ta);
    if (pressed & (WUP_X | WUP_MINUS)) {
        lv_keyboard_mode_t m = lv_keyboard_get_mode(kb), to;
        if (pressed & WUP_X) to = m == LV_KEYBOARD_MODE_TEXT_LOWER ? LV_KEYBOARD_MODE_TEXT_UPPER : LV_KEYBOARD_MODE_TEXT_LOWER;
        else to = m == LV_KEYBOARD_MODE_SPECIAL ? LV_KEYBOARD_MODE_TEXT_LOWER : LV_KEYBOARD_MODE_SPECIAL;
        uint32_t sel = lv_buttonmatrix_get_selected_button(kb);
        lv_keyboard_set_mode(kb, to);
        lv_buttonmatrix_set_selected_button(kb, sel == LV_BUTTONMATRIX_BUTTON_NONE ? 0 : sel);     /* (the selection stays where it was) */
    }
    if (pressed & WUP_PLUS) lv_obj_send_event(kb, LV_EVENT_READY, NULL);
}
static void kb_key(lv_event_t *e) {                 /* a click for every move (held: every repeat) and key typed */
    uint32_t k = lv_event_get_key(e);
    if (k == LV_KEY_UP || k == LV_KEY_DOWN || k == LV_KEY_LEFT || k == LV_KEY_RIGHT || k == LV_KEY_ENTER) sound_click();
}
static int kb_tapped, kb_typed;                    /* a key was touched (its click is made); a character came in */
static void kb_press(lv_event_t *e) {               /* the stylus: a click for every key, the one selected already too */
    lv_indev_t *in = lv_event_get_indev(e);
    if (!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    if (lv_buttonmatrix_get_selected_button(lv_event_get_target(e)) == LV_BUTTONMATRIX_BUTTON_NONE) return;
    sound_click(); kb_tapped = 1;
}
static void kb_insert(lv_event_t *e) { (void)e; kb_typed = 1; }
static void kb_unshift(void) {                      /* capitals are for one character: then small letters again */
    if (lv_keyboard_get_mode(kb_obj) != LV_KEYBOARD_MODE_TEXT_UPPER) return;
    uint32_t sel = lv_buttonmatrix_get_selected_button(kb_obj);
    lv_keyboard_set_mode(kb_obj, LV_KEYBOARD_MODE_TEXT_LOWER);
    if (sel != LV_BUTTONMATRIX_BUTTON_NONE) lv_buttonmatrix_set_selected_button(kb_obj, sel);   /* (the selection stays where it was) */
}
static void kb_screen(lv_obj_t *scr) {
    kb_tapped = kb_typed = 0;
    lv_obj_t *t = lv_label_create(scr);
    lv_label_set_text(t, kb_title); lv_obj_align(t, LV_ALIGN_TOP_LEFT, 32, 20);
    lv_obj_t *ta = kb_ta = lv_textarea_create(scr);
    lv_textarea_set_one_line(ta, true); lv_textarea_set_max_length(ta, (uint32_t)kb_max); lv_textarea_set_placeholder_text(ta, kb_hint);
    lv_obj_set_width(ta, 790); lv_obj_align(ta, LV_ALIGN_TOP_MID, 0, 60);
    lv_group_remove_obj(ta);
    lv_obj_t *kb = kb_obj = lv_keyboard_create(scr);
    lv_obj_set_size(kb, LV_PCT(100), 330);
    lv_keyboard_set_textarea(kb, ta);
    lv_obj_add_event_cb(kb, kb_event, LV_EVENT_READY, ta); lv_obj_add_event_cb(kb, kb_event, LV_EVENT_CANCEL, ta);
    lv_obj_set_style_outline_width(kb, 0, LV_STATE_FOCUS_KEY); lv_obj_set_style_border_width(kb, 0, LV_STATE_FOCUS_KEY);   /* (no focus line: it is all there is) */
    lv_obj_set_style_outline_width(kb, 0, LV_STATE_FOCUSED); lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_add_flag(kb, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS); lv_obj_add_event_cb(kb, kb_draw, LV_EVENT_DRAW_TASK_ADDED, NULL);
    lv_obj_add_event_cb(kb, kb_key, LV_EVENT_KEY, NULL); lv_obj_add_event_cb(kb, kb_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(ta, kb_insert, LV_EVENT_INSERT, NULL);
    lv_group_focus_obj(kb);
    /* the text's cursor: a thin line, blinking, where the next letter goes. (The text box is not what the buttons move
       in, the keyboard is: it is given the state its cursor shows in, and the cursor its look, by hand) */
    lv_obj_add_state(ta, LV_STATE_FOCUSED);
    for (int st = 0; st < 2; st++) {
        lv_style_selector_t c = (lv_style_selector_t)LV_PART_CURSOR | (st ? LV_STATE_FOCUSED : 0);
        lv_obj_set_style_bg_opa(ta, LV_OPA_TRANSP, c);
        lv_obj_set_style_border_side(ta, LV_BORDER_SIDE_LEFT, c); lv_obj_set_style_border_width(ta, 2, c);
        lv_obj_set_style_border_color(ta, lv_palette_main(LV_PALETTE_BLUE), c); lv_obj_set_style_border_opa(ta, LV_OPA_COVER, c);
        lv_obj_set_style_anim_duration(ta, 530, c);        /* (on, off: about a second) */
    }
    lv_buttonmatrix_set_selected_button(kb, 1); lv_obj_add_state(kb, LV_STATE_FOCUS_KEY);   /* a key is selected from the start (the
                                                       keyboard only does that itself when a button press brought it up) */
}
static void ask_text(const char *title, const char *hint, int min, int max, int or_empty, void (*done)(void)) {
    snprintf(kb_title, sizeof kb_title, "%s", title); kb_done = done; memset(kb_text, 0, sizeof kb_text);
    kb_hint = hint; kb_min = min; kb_max = max; kb_or_empty = or_empty;
    if (stack[depth] == kb_screen) show(); else push(kb_screen);     /* (a second question: the keyboard again, empty) */
}
void ui_ask_text(const char *title, const char *hint, int min, int max, void (*done)(void)) { ask_text(title, hint, min, max, 0, done); }
const char *ui_text(void) { return kb_text; }
static void ask_password(const char *title, void (*done)(void)) { ask_text(title, "Password", 8, 63, 0, done); }

/* the network's row: the network joined, or Not Connected */
static const char *net_label(void) {
#ifdef MENU_PREVIEW                                /* (pictures from the emulator, which has no Wi-Fi) */
    return "Home";
#endif
    return M.ip[0] ? M.cfg.ssid : "Not Connected";
}

/* ---- Wi-Fi */
#define MAXN 16
static wifi_net nets[MAXN];
static int nnets = -1, net_pick;                   /* -1: not searched yet, -2: no Wi-Fi. net_pick -1: other */
static wifi_net other;                             /* a network joined by its name: one that hides it */
static const char *fail_why;                       /* how the last try to join went wrong: said in an alert */
static void spinner(lv_obj_t *parent);
/* work in progress, the same everywhere (searching, joining, erasing): the spinner, a title ending in an ellipsis, and
   a quieter line under it, the whole in the middle of the screen. No line: none (hidden, so the spinner and title are
   what is centred; a caller that writes one later shows it). -> the title; *sub, *spin if wanted */
static lv_obj_t *busy(lv_obj_t *l, const char *title, const char *line, lv_obj_t **sub, lv_obj_t **spin) {
    centred(l);
    lv_obj_set_style_pad_row(l, 10, 0);
    spinner(l);
    lv_obj_t *sp = lv_obj_get_child(l, -1); lv_obj_set_style_margin_bottom(sp, 10, 0);
    lv_obj_t *t = lv_label_create(l); lv_obj_set_style_text_font(t, &inter_24, 0); lv_label_set_text(t, title);
    lv_obj_t *s = lv_label_create(l); lv_obj_set_style_text_opa(s, LV_OPA_60, 0); lv_label_set_text(s, line);
    if (!line[0]) lv_obj_add_flag(s, LV_OBJ_FLAG_HIDDEN);
    if (sub) *sub = s;
    if (spin) *spin = sp;
    return t;
}
static void scan_work(void);
static void do_scan(void) {
#ifdef MENU_PREVIEW_SEARCH                         /* (the emulator's radio answers at once: time for a picture) */
    menu_wait(600000);
#endif
#ifdef MENU_PREVIEW                                /* (sample networks: the emulator has none) */
    static const char *const sample[] = { "Home", "Home 5G Guest", "Neighbor" };
    for (nnets = 0; nnets < 3; nnets++) { memset(&nets[nnets], 0, sizeof nets[0]); strcpy(nets[nnets].ssid, sample[nnets]); nets[nnets].secured = nnets < 2; }   /* (Neighbor: open) */
    strcpy(M.cfg.ssid, "Home");
#ifdef MENU_PREVIEW_NOTICE                         /* (a picture of a notice) */
    wup_notice("Connected to \"Home\"", 1);
#endif
#ifdef MENU_PREVIEW_FAIL                           /* (a picture of a join that did not work) */
    wup_alert("Incorrect Password for \"Home 5G Guest\"", NULL, "OK", NULL, NULL, 0);
#endif
    show(); return;
#endif
    bg(scan_work, show);
}
static void scan_work(void) {                      /* (bg) */
    if (menu_radio()) { nnets = -2; return; }
    int n = wifi_scan(nets, MAXN);
    nnets = n > 0 ? n : 0;
}
static void joining_screen(lv_obj_t *scr) {         /* while it joins: no buttons */
    char t[48]; snprintf(t, sizeof t, "Joining %s\xE2\x80\xA6", net_pick < 0 ? other.ssid : nets[net_pick].ssid);
    busy(page(scr, "Wi-Fi", ""), t, "", NULL, NULL);
}
static void wifi_screen(lv_obj_t *scr);
static wifi_net join_net;
static void connect_work(void) {                   /* (bg) */
    fail_why = menu_connect(&join_net, kb_text);   /* (joined: Network shows its name; not: an alert says why) */
    memset(kb_text, 0, sizeof kb_text);
}
static void do_connect(void) {
    wifi_net n = join_net;
    if (fail_why) {
        static char t[64]; int pw = !strcmp(fail_why, "Incorrect Password");
        snprintf(t, sizeof t, pw ? "Incorrect Password for \"%s\"" : "Unable to Join \"%s\"", n.ssid);
        wup_alert(t, pw ? NULL : !strcmp(fail_why, "No Address") ? "The network gave the GamePad no address." : "The GamePad joins 5 GHz networks with WPA2 security.", "OK", NULL, NULL, 0);
    }
    depth--;                                       /* the joining screen goes. Not joined: the list as it was, to try again */
    if (!fail_why && depth > 0 && stack[depth] == wifi_screen) depth--;   /* joined: back to Network, which names it */
    show();
    if (!fail_why) { static char t[56]; snprintf(t, sizeof t, "Connected to \"%s\"", n.ssid); wup_notice(t, 1); }
}
static void start_join(void) {
    if (stack[depth] == kb_screen) depth--;        /* (the keyboard goes) */
    stack[++depth] = joining_screen; focus_at[depth] = 0; going = 1; show();
    join_net = net_pick < 0 ? other : nets[net_pick];
    bg(connect_work, do_connect);
}
/* the network the pad is on: what it was given there, and a way off it (as a console shows its connection) */
static void forget_go(void) {
    menu_forget();
    if (depth > 0) depth--;                        /* (its page goes: the list, searched again) */
    nnets = -1; show();                            /* (no notice: it leaves the list in front of you) */
}
static void on_forget(lv_event_t *e) {
    (void)e; static char t[56]; snprintf(t, sizeof t, "Forget \"%s\"", M.cfg.ssid);
    wup_alert(t, "The GamePad leaves this network and no longer joins it by itself.", "Forget", "Cancel", forget_go, 1);
}
static void on_nothing(lv_event_t *e) { (void)e; }   /* (a row that can be moved to, so the list scrolls, and does nothing) */
static void joined_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, M.cfg.ssid, "B Back    A Select");
    uint32_t ip = 0, mask = 0, gw = 0, dns = 0; static char a[4][20], mac[20], sig[24];
    wup_net_info(&ip, &mask, &gw, &dns);
#ifdef MENU_PREVIEW                                /* (a picture from the emulator, which has no Wi-Fi) */
    ip = 0x1704a8c0; mask = 0x00ffffff; gw = dns = 0x0104a8c0;
#endif
    const uint32_t v[4] = { ip, mask, gw, dns }; static const char *const what[4] = { "IP Address", "Subnet Mask", "Router", "DNS" };
    for (int i = 0; i < 4; i++) {
        snprintf(a[i], sizeof a[i], "%u.%u.%u.%u", (unsigned)(v[i] & 255), (unsigned)(v[i] >> 8 & 255), (unsigned)(v[i] >> 16 & 255), (unsigned)(v[i] >> 24));
        row(l, NULL, what[i], v[i] ? a[i] : "\xE2\x80\x94", on_nothing, NULL);
    }
    uint8_t m[8] __attribute__((aligned(4))) = { 0 }; int rssi = wifi_rssi();
#ifdef MENU_PREVIEW
    rssi = -52;
#endif
    if (!wifi_mac(m)) { snprintf(mac, sizeof mac, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]); row(l, NULL, "Wi-Fi Address", mac, on_nothing, NULL); }
    if (rssi < 0) { snprintf(sig, sizeof sig, "%s (%d dBm)", rssi > -60 ? "Strong" : rssi > -72 ? "Good" : "Weak", rssi); row(l, NULL, "Signal", sig, on_nothing, NULL); }
    row(l, NULL, "Security", M.cfg.secured ? "WPA2" : "None", on_nothing, NULL);
    row(l, LV_SYMBOL_TRASH, "Forget This Network", NULL, on_forget, NULL);
}
static void on_joined(lv_event_t *e) { (void)e; push(joined_screen); }
static const char *wifi_label(const wifi_net *n) {  /* (the list: its security, or why it can't be joined, in a word) */
    static const char *const cant[] = { NULL, "WPA3", "Enterprise", "WEP", "WPA", "Wi-Fi 4+ Only" };
    static const char *const sec[] = { "Open", "WPA2", "WPA2/WPA3" };
    if (n->cant > 0 && n->cant < 6) return cant[n->cant];
    return n->sec >= 0 && n->sec < 3 ? sec[n->sec] : NULL;
}
static void on_net(lv_event_t *e) {
    net_pick = (int)(intptr_t)lv_event_get_user_data(e);
    const wifi_net *n = &nets[net_pick];
    int on_it = M.ip[0] && !strcmp(n->ssid, M.cfg.ssid);
#ifdef MENU_PREVIEW
    on_it = !strcmp(n->ssid, M.cfg.ssid);
#endif
    if (on_it) { push(joined_screen); return; }    /* the one it is on: its page */
    if (n->cant) {                                 /* (the radio cannot: wifi_hw.c, cant_join) */
        static char t[64]; snprintf(t, sizeof t, "Can't Join \"%s\"", n->ssid);
        static const char *const why[] = { "",
            "This network uses WPA3 security, which the GamePad doesn't support. Change the router's security to WPA2 or WPA2/WPA3.",
            "This network requires a username and password, which the GamePad doesn't support.",
            "This network uses WEP security, which the GamePad doesn't support. Change the router's security to WPA2.",
            "This network uses WPA security, which the GamePad doesn't support. Change the router's security to WPA2.",
            "This network only allows newer devices. Turn off the router's \"802.11n only\" or \"802.11ac/ax only\" mode." };
        wup_alert(t, why[n->cant < 6 ? n->cant : 0], "OK", NULL, NULL, 0);
        return;
    }
    if (n->secured) { char t[64]; snprintf(t, sizeof t, "Enter the password for \"%s\"", n->ssid); ask_password(t, start_join); }
    else { kb_text[0] = 0; start_join(); }
}
/* Other...: a network that hides its name. Its name, then its password (none: an open network) */
static void other_pass(void) { other.secured = kb_text[0] != 0; start_join(); }
static void other_name(void) {
    memset(&other, 0, sizeof other); snprintf(other.ssid, sizeof other.ssid, "%s", kb_text); other.ssid_len = (u8)strlen(other.ssid);
    char t[64]; snprintf(t, sizeof t, "Enter the password for \"%s\"", other.ssid);
    ask_text(t, "Password", 8, 63, 1, other_pass);
}
static void on_other(lv_event_t *e) { (void)e; net_pick = -1; ask_text("Enter the network's name", "Network Name", 1, 32, 0, other_name); }
/* a plain spinner: a quarter of a ring turning at one even speed (LVGL's own also grows and shrinks its arc) */
static void spin(void *o, int32_t v) { lv_arc_set_rotation(o, v); }
static void spinner(lv_obj_t *parent) {
    lv_obj_t *a = lv_arc_create(parent);
    lv_obj_set_size(a, 44, 44); lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE); lv_group_remove_obj(a);
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(a, 5, 0); lv_obj_set_style_arc_width(a, 5, LV_PART_INDICATOR);
    lv_arc_set_bg_angles(a, 0, 360); lv_arc_set_angles(a, 0, 90);
    lv_anim_t an; lv_anim_init(&an);
    lv_anim_set_var(&an, a); lv_anim_set_exec_cb(&an, spin); lv_anim_set_values(&an, 0, 360);
    lv_anim_set_duration(&an, 900); lv_anim_set_repeat_count(&an, LV_ANIM_REPEAT_INFINITE); lv_anim_set_path_cb(&an, lv_anim_path_linear);
    lv_anim_start(&an);
}
static void wifi_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Wi-Fi", nnets == -1 ? "" : nnets == -2 ? "B Back" : "B Back    A Join");   /* (none while it searches) */
    if (nnets == -2) {                                  /* the radio did not come up */
        centred(l);
        lv_obj_t *t = lv_label_create(l); lv_label_set_text(t, "Wi-Fi Not Available"); lv_obj_set_style_text_font(t, &inter_24, 0);
        return;
    }
    if (nnets < 0) {
        busy(l, "Searching\xE2\x80\xA6", "", NULL, NULL);
        defer(do_scan);
        return;
    }
    int listed = 0;
    for (int i = 0; i < nnets; i++) {
        int here = M.ip[0] && !strcmp(nets[i].ssid, M.cfg.ssid);
#ifdef MENU_PREVIEW
        here = !strcmp(nets[i].ssid, M.cfg.ssid);
#endif
        listed |= here;
        row(l, here ? LV_SYMBOL_OK : LV_SYMBOL_WIFI, nets[i].ssid, wifi_label(&nets[i]), on_net, (void *)(intptr_t)i);   /* (joined: a checkmark) */
    }
    if (M.ip[0] && !listed) row(l, LV_SYMBOL_OK, M.cfg.ssid, NULL, on_joined, NULL);               /* (joined, and hiding its name) */
    lv_obj_t *o = row(l, LV_SYMBOL_WIFI, "Other\xE2\x80\xA6", NULL, on_other, NULL);
    lv_obj_set_style_opa(lv_obj_get_child(o, 0), LV_OPA_TRANSP, 0);                              /* (no symbol; its name in line with the others) */
    note(l, nnets ? "The GamePad joins 5 GHz networks." : "No networks found. The GamePad uses 5 GHz Wi-Fi only.");
}

/* ---- Settings */
static void file_sharing_screen(lv_obj_t *scr);
static void network_screen(lv_obj_t *scr);
static void system_screen(lv_obj_t *scr);
static void on_update(lv_event_t *e);
static void on_open(lv_event_t *e) { push((screen_fn)lv_event_get_user_data(e)); }
static void on_wifi(lv_event_t *e) { (void)e; nnets = -1; push(wifi_screen); }
static void on_theme(lv_event_t *e) { (void)e; M.cfg.light = !M.cfg.light; menu_save(); apply_theme(); show(); }
static void on_sounds(lv_event_t *e) { (void)e; M.cfg.sound_off = !M.cfg.sound_off; menu_save(); show(); }
/* Brightness: five levels (20 % to 100 %; the setting is kept in tens, an older one shown at its nearest level), as
   five bars rising to the right of the row, those up to the level filled. A bar tapped, left and right (the row
   selected), or A (one up, then round to 1) set it; it changes at once */
static lv_obj_t *bright_bar[5];
static int bright_level(void) { int l = (M.cfg.brightness + 1) / 2; return l < 1 ? 1 : l > 5 ? 5 : l; }
static void bright_paint(void) {
    if (!bright_row) return;
    int on = lv_obj_has_state(bright_row, LV_STATE_FOCUS_KEY) || lv_obj_has_state(bright_row, LV_STATE_FOCUSED);
    for (int i = 0; i < 5; i++) {
        int lit = i < bright_level();
        lv_obj_set_style_bg_color(bright_bar[i], on ? lv_color_white() : lit ? lv_palette_main(LV_PALETTE_BLUE) : lv_palette_main(LV_PALETTE_GREY), 0);
        lv_obj_set_style_bg_opa(bright_bar[i], lit ? LV_OPA_COVER : on ? LV_OPA_40 : LV_OPA_30, 0);
    }
}
static void bright_set(int level) {
    if (level < 1) level = 1; if (level > 5) level = 5;
    if (level == bright_level()) return;
    M.cfg.brightness = (uint8_t)(level * 2); hw_backlight(M.cfg.brightness * 10); menu_save();
    sound_click(); bright_paint();
}
static void on_bright(lv_event_t *e) { (void)e; bright_set(bright_level() == 5 ? 1 : bright_level() + 1); }
static void on_bright_bar(lv_event_t *e) { bright_set((int)(intptr_t)lv_event_get_user_data(e)); }
static void on_bright_state(lv_event_t *e) { (void)e; bright_paint(); }
static void on_share(lv_event_t *e) { (void)e; M.cfg.share_off = !M.cfg.share_off; menu_save(); show(); }
static void share_pw_done(void) { menu_share_password(kb_text); memset(kb_text, 0, sizeof kb_text); pop(); wup_notice("Password Set", 1); }
static void on_share_pw(lv_event_t *e) { (void)e; ask_password("Choose a password for file sharing", share_pw_done); }
static void on_login(lv_event_t *e) {
    if (!M.share_auth && !M.share_pass_set) { on_share_pw(e); return; }        /* "Password" needs one first */
    M.share_auth = !M.share_auth; menu_share_save(); show();
}
static void on_boot(lv_event_t *e) { (void)e; M.cfg.autoboot = !M.cfg.autoboot; menu_save(); show(); }
static void dev_flip(void) { M.cfg.debug_off = !M.cfg.debug_off; menu_save(); show(); }
static void on_dev(lv_event_t *e) {
    (void)e;
    if (M.cfg.debug_off) wup_alert("Turn On Developer Mode", "Tools on your network can then read and change the GamePad's memory and flash.", "Turn On", "Cancel", dev_flip, 0);
    else dev_flip();
}

static void fmt_size(char *t, int cap, uint32_t kb);
static void on_storage(lv_event_t *e);
static void settings_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Settings", "B Back    A Select");
    row(l, LV_SYMBOL_WIFI, "Network", net_label(), on_open, network_screen);
    row(l, LV_SYMBOL_EYE_OPEN, "Appearance", M.cfg.light ? "Light" : "Dark", on_theme, NULL);
    sw_row_icon(l, LV_SYMBOL_VOLUME_MAX, "Sound Effects", !M.cfg.sound_off, on_sounds);
    bright_row = row(l, WUP_SYMBOL_SUN, "Brightness", NULL, on_bright, NULL);
    lv_obj_t *bars = lv_obj_create(bright_row);
    lv_obj_remove_style_all(bars); lv_obj_set_size(bars, 5 * 12 + 4 * 6, 26); lv_obj_remove_flag(bars, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(bars, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(bars, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(bars, 6, 0);
    for (int i = 0; i < 5; i++) {
        lv_obj_t *br = bright_bar[i] = lv_obj_create(bars);
        lv_obj_remove_style_all(br); lv_obj_set_size(br, 12, 10 + i * 4); lv_obj_set_style_radius(br, 4, 0);
        lv_obj_add_flag(br, LV_OBJ_FLAG_CLICKABLE); lv_obj_set_ext_click_area(br, 8);
        lv_obj_add_event_cb(br, on_bright_bar, LV_EVENT_CLICKED, (void *)(intptr_t)(i + 1));
    }
    lv_obj_add_event_cb(bright_row, on_bright_state, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(bright_row, on_bright_state, LV_EVENT_DEFOCUSED, NULL);
    bright_paint();
    { char f[24], v[32]; unsigned size = M.fs_ok ? fs_size_kb() : 0, used = M.fs_ok ? fs_used_kb() : 0;
      fmt_size(f, sizeof f, size > used ? size - used : 0); snprintf(v, sizeof v, "%s Free", f);
      row(l, WUP_SYMBOL_DRIVE, "Storage", M.fs_ok ? v : "Not Available", on_storage, NULL); }
    row(l, LV_SYMBOL_SETTINGS, "System", "", on_open, system_screen);
}
static const char *const region_names[3] = { "Automatic", "Europe", "United States" };   /* (M.cfg.wifi_region) */
static void on_region(lv_event_t *e) {
    const char *was = menu_country();
    M.cfg.wifi_region = (unsigned char)(intptr_t)lv_event_get_user_data(e) & 3; menu_save();
    const char *now = menu_country();
    int up = wifi_country(now) > 0;
    pop();
    if (up && strcmp(was, now)) wup_alert("Region Changed", "Turn the GamePad off and on again to use it.", "OK", NULL, NULL, 0);
}
static void region_screen(lv_obj_t *scr) {
    static const unsigned char order[3] = { 0, 2, 1 };
    lv_obj_t *l = page(scr, "Region", "B Back    A Select");
    for (int i = 0; i < 3; i++) {
        int r = order[i];
        row(l, r == M.cfg.wifi_region ? LV_SYMBOL_OK : LV_SYMBOL_DUMMY, region_names[r], r ? NULL : region_names[menu_europe() ? 1 : 2], on_region, (void *)(intptr_t)r);
        if (r == M.cfg.wifi_region) focus_at[depth] = i;
    }
    note(l, "Automatic uses the region the GamePad was made for. Choose another if you use it elsewhere.");
}
static void network_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Network", "B Back    A Select");
    row(l, LV_SYMBOL_WIFI, "Wi-Fi", net_label(), on_wifi, NULL);
    note(l, "The network the GamePad joins for file sharing, the Netloader and apps.");
    row(l, WUP_SYMBOL_GLOBE, "Region", region_names[M.cfg.wifi_region % 3], on_open, region_screen);
    note(l, "Where you use the GamePad. It sets the Wi-Fi channels.");
    row(l, LV_SYMBOL_DIRECTORY, "File Sharing", M.cfg.share_off ? "Off" : "On", on_open, file_sharing_screen);
    note(l, "Copy apps and files between a computer and the GamePad.");
}
static void file_sharing_screen(lv_obj_t *scr) {
    char f[160];
    lv_obj_t *l = page(scr, "File Sharing", "B Back    A Select");
    sw_row(l, "File Sharing", !M.cfg.share_off, on_share);
    if (M.cfg.share_off) snprintf(f, sizeof f, "Turn on to copy apps and files between a computer and the GamePad over Wi-Fi.");
    else if (!M.ip[0]) snprintf(f, sizeof f, "Join a Wi-Fi network in Network > Wi-Fi to use file sharing.");
    else snprintf(f, sizeof f, "Connect from a computer using FTP at ftp://%s.", M.ip);
    note(l, f);
    row(l, NULL, "Login", M.share_auth ? "Password" : "Anyone", on_login, NULL);
    if (M.share_auth) row(l, NULL, "Password", M.share_pass_set ? "Set" : "Not Set", on_share_pw, NULL);
    note(l, M.share_auth ? "Sign in with the user name \"pad\" and this password." : "Anyone on your network can connect without a password.");
}
static void zone_screen(lv_obj_t *scr);
static void date_time_screen(lv_obj_t *scr);
static void reset_screen(lv_obj_t *scr);
static void on_24h(lv_event_t *e) { (void)e; clock_set_24h(!clock_24h()); show(); }
static void on_ampm(lv_event_t *e) { (void)e; clock_set_ampm(!clock_ampm()); show(); }
static void on_tz_auto(lv_event_t *e) { (void)e; clock_set_auto(!clock_auto()); show(); }
static void on_zone(lv_event_t *e) { clock_set_zone((int)(intptr_t)lv_event_get_user_data(e)); pop(); }
static void date_time_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Date & Time", "B Back    A Select");
    sw_row(l, "24-Hour Time", clock_24h(), on_24h);    /* (the time's format, then its zone with the note under it, last) */
    if (!clock_24h()) sw_row(l, "Show AM/PM", clock_ampm(), on_ampm);
    sw_row(l, "Set Time Zone Automatically", clock_auto(), on_tz_auto);
    row(l, NULL, "Time Zone", clock_zone_name(), clock_auto() ? NULL : on_open, zone_screen);   /* (automatic: shown, not chosen) */
    note(l, clock_auto() ? "The time zone comes from your network's location." : "The date and time are set over Wi-Fi.");
}
static void zone_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Time Zone", "B Back    A Select");
    for (int i = 0; i < clock_nzones; i++) row(l, i == clock_zone() ? LV_SYMBOL_OK : LV_SYMBOL_DUMMY, clock_zones[i].name, NULL, on_zone, (void *)(intptr_t)i);   /* (DUMMY: an empty column, so the names line up) */
    focus_at[depth] = clock_zone() < 0 ? 0 : clock_zone();
}
static void system_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "System", "B Back    A Select");
    menu_refresh_info();
    row(l, LV_SYMBOL_POWER, "Boot", M.cfg.autoboot ? "Autoboot" : "Hold A", on_boot, NULL);
    note(l, M.cfg.autoboot ? "This menu opens every time the GamePad turns on." : "Hold A while turning the GamePad on to open this menu.");
    { char t[40]; if (!clock_text(t, sizeof t, 1)) strcpy(t, "Not Set"); row(l, WUP_SYMBOL_CLOCK, "Date & Time", t, on_open, date_time_screen); }
    row(l, LV_SYMBOL_DOWNLOAD, "Software Update", NULL, on_update, NULL);
    sw_row_icon(l, WUP_SYMBOL_TERMINAL, "Developer Mode", !M.cfg.debug_off, on_dev);
    note(l, "Lets development tools on your network read and change the GamePad's memory and flash. Keep it off unless you need it.");
    row(l, WUP_SYMBOL_CHIP, "Firmware", M.firmware, NULL, NULL);
    row(l, LV_SYMBOL_REFRESH, "Reset", NULL, on_open, reset_screen);
}

/* ---- Reset: erase all content and settings; then the GamePad is turned off by hand */
static lv_obj_t *erase_title, *erase_sub, *erase_spin;
static int erase_r;
static void erase_work(void) { erase_r = menu_reset(NULL); }   /* (bg: the spinner turns by itself) */
static void do_erase(void) {
    int r = erase_r;
    lv_obj_add_flag(erase_spin, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(erase_title, r ? "Not Everything Was Erased" : "Erased");
    lv_label_set_text(erase_sub, "You can now turn off the Wii U GamePad");
}
static void erasing_screen(lv_obj_t *scr) {
    erase_title = busy(page(scr, "Reset", ""), "Erasing\xE2\x80\xA6", "Don't turn off the GamePad.", &erase_sub, &erase_spin);
}
static void erase_go(void) { push(erasing_screen); bg(erase_work, do_erase); }
static void on_erase(lv_event_t *e) {
    (void)e;
    wup_alert("Erase All Content and Settings", "Apps, their data, Wi-Fi and all settings are erased. This can't be undone.", "Erase", "Cancel", erase_go, 1);
}
/* ---- Software Update: choose a GitHub release channel, check its tag, then confirm before writing.
   The new kernel and menu run from the next start. */
static release_t rel;
static release_channel upd_channel;
static int upd_err, upd_state;
enum { UPD_CHECKING, UPD_OFFLINE, UPD_CURRENT, UPD_NO_PRERELEASE, UPD_NO_ASSET, UPD_AVAILABLE,
       UPD_INSTALLING, UPD_DONE, UPD_CHECK_FAILED, UPD_INSTALL_FAILED };
static lv_obj_t *upd_bar;
static void upd_progress(int pct) { job_pct = pct; }   /* (bg: the bar is set on the screen's thread, ui_step) */
static void upd_check_work(void) {                 /* (bg) */
    catalog_idle = NULL;
    upd_err = release_check(&rel, upd_channel);
    if (upd_err) upd_state = UPD_CHECK_FAILED;
    else if (!rel.version[0]) upd_state = UPD_NO_PRERELEASE;
    else if (!strcmp(rel.version, MENU_VERSION)) upd_state = UPD_CURRENT;
    else if (!rel.url[0]) upd_state = UPD_NO_ASSET;
    else upd_state = UPD_AVAILABLE;
}
static void upd_check(void) { bg(upd_check_work, show); }
static void upd_install_work(void) { catalog_idle = NULL; upd_err = release_install(&rel, upd_progress); }   /* (bg) */
static void upd_install_done(void) {
    upd_bar = 0;
    upd_state = upd_err ? UPD_INSTALL_FAILED : UPD_DONE;
    show();
}
static void upd_go(void) { upd_state = UPD_INSTALLING; show(); bg(upd_install_work, upd_install_done); }
static void on_upd_install(lv_event_t *e) {
    (void)e;
    char title[sizeof rel.version + 16], message[160];
    snprintf(title, sizeof title, "Install v%s?", rel.version);
    snprintf(message, sizeof message, "This will replace installed version v%s.%s", MENU_VERSION,
             upd_channel == RELEASE_PRERELEASE ? " Pre-releases may be unstable." : "");
    wup_alert(title, message, "Install", "Cancel", upd_go, 0);
}
static void upd_off(void) { menu_wait(3000); wup_power_off(); }   /* (as the Wii U restarts after its update) */
/* one line, centred, as the Wii U's System Update shows each step */
static void upd_say(lv_obj_t *scr, const char *hints, const char *title, const char *line) {
    lv_obj_t *spin;
    busy(page(scr, "Software Update", hints), title, line, NULL, &spin);
    lv_obj_add_flag(spin, LV_OBJ_FLAG_HIDDEN);
}
static void update_screen(lv_obj_t *scr) {
    switch (upd_state) {
    case UPD_CHECKING:
        busy(page(scr, "Software Update", ""), "Checking for Updates\xE2\x80\xA6", "", NULL, NULL);
        defer(upd_check);
        break;
    case UPD_OFFLINE: upd_say(scr, "B Back", "Wi-Fi Not Connected", "Join a network in Settings."); break;
    case UPD_CURRENT: upd_say(scr, "B Back", "Up to Date", "v" MENU_VERSION " is already installed."); break;
    case UPD_NO_PRERELEASE: upd_say(scr, "B Back", "No Pre-release Available", "No pre-release has been published."); break;
    case UPD_NO_ASSET: upd_say(scr, "B Back", "Nothing to Install", "This release has no update package."); break;
    case UPD_AVAILABLE: {
        lv_obj_t *l = page(scr, "Software Update", "B Back    A Select");
        char version[sizeof rel.version + 1];
        snprintf(version, sizeof version, "v%s", rel.version);
        row(l, LV_SYMBOL_DOWNLOAD, upd_channel == RELEASE_PRERELEASE ? "Install Pre-release" : "Install Latest Release",
            version, on_upd_install, NULL);
        note(l, "Installed version: v" MENU_VERSION);
        break;
    }
    case UPD_INSTALLING: {
        lv_obj_t *l = page(scr, "Software Update", "");
        busy(l, "Installing\xE2\x80\xA6", "Don't turn off the GamePad.", NULL, NULL);
        upd_bar = lv_bar_create(l); lv_obj_set_size(upd_bar, 360, 8); lv_bar_set_range(upd_bar, 0, 100); lv_obj_set_style_margin_top(upd_bar, 14, 0);
        break;
    }
    case UPD_DONE: upd_say(scr, "", "Update Complete", "The GamePad will now turn off."); defer(upd_off); break;
    case UPD_CHECK_FAILED: upd_say(scr, "B Back", "Can't Check for Updates", catalog_why(upd_err)); break;
    case UPD_INSTALL_FAILED: upd_say(scr, "B Back", "Couldn't Install", catalog_why(upd_err)); break;
    }
}
static void on_update_release(lv_event_t *e) {
    upd_channel = (release_channel)(intptr_t)lv_event_get_user_data(e);
    upd_state = UPD_CHECKING;
#ifndef MENU_PREVIEW
    if (!M.ip[0]) upd_state = UPD_OFFLINE;
#endif
    push(update_screen);
}
static void update_channels_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Software Update", "B Back    A Select");
    row(l, LV_SYMBOL_DOWNLOAD, "Latest Release", NULL, on_update_release, (void *)(intptr_t)RELEASE_LATEST);
    row(l, LV_SYMBOL_DOWNLOAD, "Pre-release", NULL, on_update_release, (void *)(intptr_t)RELEASE_PRERELEASE);
}
static int st_has_update(const catalog_pkg *p);
/* ---- "something new": once per power-on, on the home screen a few seconds after Wi-Fi has an address, a look for a
   newer wup-homebrew (as Software Update looks) and for updates to installed apps (as the App Store looks). Either
   one lights the HOME button (as Nintendo's firmware lights it for news) and says so once; seen (Software Update or
   the App Store opened), it goes. Kept in the hand-off block while apps run (the kernel turns the light off for them) */
static unsigned updates;                           /* WUP_HO_UPD_* */
unsigned ui_updates(void) { return updates; }
static void home_led(void) { hw_home_led(updates & (WUP_HO_UPD_MENU | WUP_HO_UPD_APPS) ? 50 : 0); }
static volatile unsigned news_found;
static void news_work(void) {                      /* (bg, quiet) */
    catalog_idle = NULL;
    static release_t r;
    unsigned f = 0;
    if (!release_check(&r, RELEASE_LATEST) && r.url[0] && version_newer(r.version, MENU_VERSION)) f |= WUP_HO_UPD_MENU;
    if (!catalog_load())
        for (int i = 0; i < catalog_count; i++)
            if (!catalog_system(&catalog[i]) && st_has_update(&catalog[i])) { f |= WUP_HO_UPD_APPS; break; }
    news_found = f;
}
static void news_done(void) {
    updates |= news_found;
    home_led();
    unsigned u = updates & (WUP_HO_UPD_MENU | WUP_HO_UPD_APPS);
    if (u) wup_notice_icon(LV_SYMBOL_DOWNLOAD, u == WUP_HO_UPD_MENU ? "Software Update Available" : u == WUP_HO_UPD_APPS ? "App Updates Available" : "Updates Available");
}
static void news_check(void) { updates |= WUP_HO_UPD_CHECKED; job_start(news_work, news_done, 1); }
static void seen(unsigned bit) { if (updates & bit) { updates &= ~bit; home_led(); } }
static void on_update(lv_event_t *e) { (void)e; seen(WUP_HO_UPD_MENU); push(update_channels_screen); }

static void reset_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Reset", "B Back    A Select");
    row(l, LV_SYMBOL_TRASH, "Erase All Content and Settings", NULL, on_erase, NULL);
    note(l, "Apps, their data, Wi-Fi and all settings are erased. wup-homebrew itself stays.");
}

/* ---- the Streamer: waits here for a computer's program (libwupstream) to connect, then starts the Streamer the menu
   carries (menu_stream), which has the GamePad to itself; it ends back here (WUP_HO_STREAMER), HOME at home. The waiting
   is the Streamer's own (stream/main.c: the protocol): it says it is here once a second, and takes the first hello. */
static lv_obj_t *str_title, *str_sub, *str_spin;
static int str_sock = -1, str_state;               /* what is shown: 0 nothing yet, 1 no Wi-Fi, 2 joining, 3 ready */
static void str_close(void) { if (str_sock >= 0) close(str_sock); str_sock = -1; str_title = 0; str_state = 0; }
static void str_show(int state, int spin, const char *title, const char *sub) {
    if (state == str_state) return;
    str_state = state;
    if (spin) lv_obj_remove_flag(str_spin, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(str_spin, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(str_title, title); lv_label_set_text(str_sub, sub);
    if (sub[0]) lv_obj_remove_flag(str_sub, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(str_sub, LV_OBJ_FLAG_HIDDEN);
}
static void streamer_step(void);
static void streamer_screen(lv_obj_t *scr) {
    str_title = busy(page(scr, "Stream", "B Back"), "", "", &str_sub, &str_spin);
    str_state = 0;
    streamer_step();
}
static void streamer_step(void) {
    static uint32_t beacon;
    if (!str_title) return;
#ifdef MENU_PREVIEW
    strcpy(M.ip, "192.168.4.104");
    str_show(3, 1, "Ready to Connect", "Open a stream app on your computer."); return;
#endif
    if (!M.ip[0]) {
        if (str_sock >= 0) { close(str_sock); str_sock = -1; }
        if (M.cfg.wifi_saved) str_show(2, 1, "Joining Wi-Fi\xE2\x80\xA6", ""); else str_show(1, 0, "Wi-Fi Not Connected", "Join a network in Settings.");
        return;
    }
    if (str_sock < 0) {
        int one = 1;
        struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(50000), .sin_addr.s_addr = INADDR_ANY };
        str_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (str_sock < 0) return;
        setsockopt(str_sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
        if (bind(str_sock, (struct sockaddr *)&me, sizeof me)) { close(str_sock); str_sock = -1; return; }
        beacon = 0;
        str_show(3, 1, "Ready to Connect", "Open a stream app on your computer.");
    }
    if (!beacon || lv_tick_elaps(beacon) >= 1000) {
        struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(50001), .sin_addr.s_addr = 0xffffffffu };
        sendto(str_sock, "B\3\0", 4, 0, (struct sockaddr *)&to, sizeof to);
        beacon = lv_tick_get(); if (!beacon) beacon = 1;
    }
    unsigned char h[64]; int n;
    while ((n = (int)recv(str_sock, h, sizeof h, MSG_DONTWAIT)) > 0) {
        if (n < 32 || h[0] != 'H' || h[1] != 3) continue;
        close(str_sock); str_sock = -1;                /* (the port is the Streamer's now) */
        const char *err = menu_stream();
        if (err) { str_close(); pop(); wup_alert("Stream Can't Be Opened", err, "OK", NULL, NULL, 0); }
        return;
    }
}

/* ---- the Netloader: an app sent from a computer (tools/wuplink.py). One thing in the middle of the screen: a
   symbol, a line saying what is happening, a smaller one below it, and the bar while an app arrives. */
static lv_obj_t *nl_icon, *nl_title, *nl_sub, *nl_bar;
static int nl_state;
static void nl_show(int spin, const char *title, const char *sub, int bar) {   /* spin: waiting or receiving */
    if (spin) lv_obj_remove_flag(nl_icon, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(nl_icon, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(nl_title, title); lv_label_set_text(nl_sub, sub);
    if (bar) lv_obj_remove_flag(nl_bar, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(nl_bar, LV_OBJ_FLAG_HIDDEN);
    if (sub[0]) lv_obj_remove_flag(nl_sub, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(nl_sub, LV_OBJ_FLAG_HIDDEN);
}
static void nl_waiting(void) {
#ifdef MENU_PREVIEW
    strcpy(M.ip, "192.168.4.104");
#endif
    nl_show(1, "Ready to Receive", M.ip, 0);
#ifdef MENU_PREVIEW_RX                             /* (a picture of an app arriving) */
    nl_show(1, "Receiving\xE2\x80\xA6", "", 1); lv_bar_set_value(nl_bar, 62, LV_ANIM_OFF);
#endif
}
static void netloader_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Netloader", "B Back");
    nl_title = busy(l, "", "", &nl_sub, &nl_icon);    /* (as Wi-Fi's search: the spinner, a title, a line) */
    nl_bar = lv_bar_create(l); lv_obj_set_size(nl_bar, 360, 8); lv_obj_set_style_margin_top(nl_bar, 14, 0);
    nl_state = -1;
#ifndef MENU_PREVIEW
    if (!M.ip[0]) { nl_show(0, "Wi-Fi Not Connected", "Join a network in Settings.", 0); return; }
    if (wuplink_open()) { nl_show(0, "Netloader Not Available", "", 0); return; }
#endif
    nl_waiting();
}
/* An app has arrived: it is kept in /apps and started at once, and after it the menu opens at home. Anything that
   goes wrong (no room, a damaged transfer, not an app) just closes the Netloader: the sender's side says why. */
static void nl_leave(void) { if (stack[depth] == netloader_screen) { wuplink_close(); nl_title = 0; pop(); } }
static void nl_log(const char *why) { wup_log("[menu] netloader: "); wup_log(why); wup_log("\n"); }   /* (the UART log has it) */
static void nl_failed(const char *why) { nl_log(why); nl_leave(); wup_alert("Couldn't Receive the App", why, "OK", NULL, NULL, 0); }
static void nl_finish(void) { const char *err = menu_install_received(1); if (err) nl_failed(err); }
static void netloader_step(void) {
    const wup_status_t *s = wuplink_status();
    if (!nl_title || s->state == WUP_OFF) return;
    if (s->state == WUP_RECEIVING) {
        if (nl_state != WUP_RECEIVING) nl_show(1, "Receiving\xE2\x80\xA6", "", 1);
        lv_bar_set_value(nl_bar, s->total ? (int32_t)((uint64_t)s->done * 100 / s->total) : 0, LV_ANIM_OFF);
    } else if (s->state == WUP_READY && nl_state != WUP_READY) defer(nl_finish);
    else if (s->state == WUP_ERROR) { nl_failed(s->error ? s->error : "The transfer stopped."); return; }
    else if (s->state == WUP_WAITING && nl_state != WUP_WAITING) nl_waiting();
    nl_state = s->state;
}

/* ---- App Store: the apps of every repository (common/catalog.c), opened with + at home: a list, each opening the
   app's page (Install, Update, Remove; developer, version, repository). Y: Repositories,
   the project's own and the person's (added by address) */
static int st_loaded, st_err, st_pick, st_working, st_removing, st_act_err;
static const void *st_img[CATALOG_MAX];            /* each app's icon, made once when the list loads (wup_icon_rounded_src):
                                                      opened from its PNG while drawing, more than four didn't fit LVGL's
                                                      cache and were read and decoded again on every frame of a scroll */
static lv_obj_t *st_bar;
static void st_progress(int pct) { job_pct = pct; }   /* (bg: the bar is set on the screen's thread, ui_step) */
static char st_icon_path[CATALOG_MAX][96];         /* (the icons fetched by the work; made into images after it, here) */
static int st_has_update(const catalog_pkg *p) { return p->installed[0] && version_newer(p->version, p->installed); }
static void st_load_work(void) {                   /* (bg) */
    catalog_idle = NULL;
    memset(st_icon_path, 0, sizeof st_icon_path);
    st_err = catalog_load();
    for (int i = 0; !st_err && i < catalog_count; i++) {
        const char *ic = catalog_system(&catalog[i]) ? NULL : catalog_icon(&catalog[i]);
        if (ic) snprintf(st_icon_path[i], sizeof st_icon_path[i], "%s", ic);
    }
}
static void st_load_done(void) {
    for (int i = 0; i < CATALOG_MAX; i++) {
        wup_icon_free(st_img[i]); st_img[i] = 0;
        if (st_icon_path[i][0]) st_img[i] = wup_icon_rounded_src(st_icon_path[i], 0xffffff);   /* (on white, as at home) */
    }
    st_loaded = 1; show();
}
static void st_load(void) { bg(st_load_work, st_load_done); }
static void st_act_work(void) {                    /* (bg) */
    catalog_idle = NULL;
    catalog_pkg *p = &catalog[st_pick];
    st_act_err = st_removing ? catalog_remove(p) : catalog_install(p, st_progress);
}
static void st_act_done(void) {
    catalog_pkg *p = &catalog[st_pick];
    st_bar = 0; st_working = 0;
    if (!st_act_err) {
        if (st_removing) p->installed[0] = 0; else snprintf(p->installed, sizeof p->installed, "%s", p->version);
        apps_scan();                                   /* (home shows it at once) */
        show();
        char t[80]; snprintf(t, sizeof t, st_removing ? "\"%s\" Removed" : "\"%s\" Installed", p->title);
        wup_notice(t, 1);
        return;
    }
    show();
    wup_alert(st_removing ? "Couldn't Remove" : "Couldn't Install", catalog_why(st_act_err), "OK", NULL, NULL, 0);
}
static void st_start(int remove) { st_removing = remove; st_working = 1; show(); bg(st_act_work, st_act_done); }
static void on_st_install(lv_event_t *e) { (void)e; st_start(0); }
static void st_app_screen(lv_obj_t *scr) {
    catalog_pkg *p = &catalog[st_pick];
    if (st_working) {                                  /* (as the other waits: the spinner, a title, the bar) */
        lv_obj_t *w = page(scr, "App Store", "");
        busy(w, st_removing ? "Removing\xE2\x80\xA6" : "Installing\xE2\x80\xA6", "", NULL, NULL);
        if (!st_removing) { st_bar = lv_bar_create(w); lv_obj_set_size(st_bar, 360, 8); lv_bar_set_range(st_bar, 0, 100); lv_obj_set_style_margin_top(st_bar, 14, 0); }
        return;
    }
    char t[24];
    lv_obj_t *l = page(scr, p->title, "B Back    A Select");
    if (!p->installed[0]) {
        if (p->filesize_kb >= 1024) snprintf(t, sizeof t, "%u.%u MB", p->filesize_kb / 1024, (p->filesize_kb % 1024) * 10 / 1024);
        else snprintf(t, sizeof t, "%u KB", p->filesize_kb);
        row(l, LV_SYMBOL_DOWNLOAD, "Install", t, on_st_install, NULL);
    } else if (st_has_update(p)) row(l, LV_SYMBOL_DOWNLOAD, "Update", p->version, on_st_install, NULL);
    row(l, NULL, "Version", p->installed[0] ? p->installed : p->version, on_nothing, NULL);
    row(l, NULL, "Developer", p->author[0] ? p->author : "\xE2\x80\x94", on_nothing, NULL);
    row(l, NULL, "Repository", catalog_repo_name(p->repo), on_nothing, NULL);
}
static void on_st_app(lv_event_t *e) { st_pick = (int)(intptr_t)lv_event_get_user_data(e); st_working = 0; push(st_app_screen); }

static int repo_pick;
static void repo_remove_go(void) { catalog_repo_remove(repo_pick); st_loaded = 0; show(); }
static void repo_remove(int i) {                    /* asked first */
    if (i < 0 || i >= catalog_repos()) return;
    repo_pick = i;
    char t[96]; snprintf(t, sizeof t, "Remove \"%s\"?", catalog_repo_name(repo_pick));
    wup_alert(t, "Its apps no longer show in the App Store. Apps already installed stay.", "Remove", "Cancel", repo_remove_go, 0);   /* (nothing is deleted: not red) */
}
static void on_repo(lv_event_t *e) { repo_remove((int)(intptr_t)lv_event_get_user_data(e)); }
static void repo_add_done(void) {
    int r = catalog_repo_add(kb_text);
    memset(kb_text, 0, sizeof kb_text);
    pop();
    if (r == 0) { st_loaded = 0; wup_notice("Repository Added", 1); }
    else wup_alert("Couldn't Add the Repository", r == -2 ? "It's in the list already." : r == -3 ? "There can be 8 repositories at most."
                   : "Enter its https:// address.", "OK", NULL, NULL, 0);
}
static void on_repo_add(lv_event_t *e) { (void)e; ask_text("Enter the repository's address", "https://", 4, 150, 0, repo_add_done); }
static void repos_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Repositories", catalog_repos() ? "X Remove    B Back    A Select" : "B Back    A Select");
    for (int i = 0; i < catalog_repos(); i++)
        row(l, WUP_SYMBOL_GLOBE, catalog_repo_name(i), (catalog_repo_failed >> i & 1) ? "Not Reachable" : NULL, on_repo, (void *)(intptr_t)i);
    row(l, LV_SYMBOL_PLUS, "Add Repository\xE2\x80\xA6", NULL, on_repo_add, NULL);
    note(l, "Apps from these repositories appear in the App Store.");
}
static void store_screen(lv_obj_t *scr) {
#ifndef MENU_PREVIEW
    if (!M.ip[0]) {                                    /* (no network: nothing to wait for) */
        lv_obj_t *s1, *sp; busy(page(scr, "App Store", "B Back"), "Wi-Fi Not Connected", "Join a network in Settings.", &s1, &sp);
        lv_obj_add_flag(sp, LV_OBJ_FLAG_HIDDEN); return;
    }
#endif
    if (!st_loaded) { busy(page(scr, "App Store", ""), "Loading\xE2\x80\xA6", "", NULL, NULL); defer(st_load); return; }
    int n = 0;
    for (int i = 0; !st_err && i < catalog_count; i++) n += !catalog_system(&catalog[i]);
    lv_obj_t *l = page(scr, "App Store", n ? "Y Repositories    B Back    A Open" : "Y Repositories    B Back");
    if (st_err || !n) {
        lv_obj_t *s1, *sp;
        busy(l, st_err ? "Can't Load Apps" : "No Apps", st_err ? catalog_why(st_err) : "Add a repository with Y.", &s1, &sp);
        lv_obj_add_flag(sp, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    for (int i = 0; i < catalog_count; i++) {
        const catalog_pkg *p = &catalog[i];
        if (catalog_system(p)) continue;
        char t[200];
        if (p->description[0]) snprintf(t, sizeof t, "%s\n%s", p->title, p->description); else snprintf(t, sizeof t, "%s", p->title);
        row(l, st_img[i] ? st_img[i] : LV_SYMBOL_FILE, t, st_has_update(p) ? "Update" : p->installed[0] ? "Installed" : NULL, on_st_app, (void *)(intptr_t)i);
    }
}
static void store_open(void) { seen(WUP_HO_UPD_APPS); st_loaded = 0; push(store_screen); }

/* ---- home: the installed apps */
#define ICONS 12                                   /* icons kept in memory (12 KB each); apps after that show without */
static const void *icon[ICONS];                    /* made once (wup_icon_rounded: the corners in the icon) and kept while
                                                      the same app is in that place: home is built again often */
static char icon_of[ICONS][64];
static void on_app(lv_event_t *e) {
    home_sel = (int)(intptr_t)lv_event_get_user_data(e);
    job_wait();                                    /* (the look for updates, if it is still going: it uses the storage) */
    const char *err = menu_start(apps_list[home_sel].path);
    if (!err) for (int t = 0; t < 30; t += 10) wup_lvgl_run(10);      /* (the click heard before the menu goes) */
    if (err) { static char t[64]; snprintf(t, sizeof t, "\"%s\" Can't Be Opened", apps_list[home_sel].name); wup_alert(t, err, "OK", NULL, NULL, 0); }
}
static void on_focus(lv_event_t *e) { home_sel = (int)(intptr_t)lv_event_get_user_data(e); }
static void home_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Homebrew Menu", apps_count ? "+ App Store    - Stream    X Settings    A Open" : "+ App Store    - Stream    X Settings");
    for (int i = 0; i < ICONS; i++) {              /* (an app gone, or another in its place: its icon made again) */
        const char *now = i < apps_count && apps_list[i].icon_off ? apps_list[i].path : "";
        if (icon[i] && strcmp(icon_of[i], now)) { wup_icon_free(icon[i]); icon[i] = 0; icon_of[i][0] = 0; }
    }
    for (int i = 0; i < apps_count; i++) {
        char t[140];
        const app_entry_t *a = &apps_list[i];
        if (i < ICONS && a->icon_off && !icon[i]) {
            uint16_t *px = malloc(WUP_ICON * WUP_ICON * 2);
            if (px && apps_load_icon(i, px) && (icon[i] = wup_icon_rounded(px))) snprintf(icon_of[i], sizeof icon_of[i], "%s", a->path);
            free(px);
        }
        const void *img = i < ICONS ? icon[i] : NULL;
        const char *sub = a->description;
        if (sub[0]) snprintf(t, sizeof t, "%s\n%s", a->name, sub); else snprintf(t, sizeof t, "%s", a->name);
        lv_obj_t *b = row(l, img ? img : LV_SYMBOL_FILE, t, a->version, on_app, (void *)(intptr_t)i);
        lv_obj_add_event_cb(b, on_focus, LV_EVENT_FOCUSED, (void *)(intptr_t)i);
    }
    if (!apps_count) {                              /* an empty place for an app, and three words */
        centred(l);
        lv_obj_set_style_pad_row(l, 24, 0);
        lv_obj_t *slot = lv_obj_create(l);
        lv_obj_remove_style_all(slot); lv_obj_set_size(slot, 96, 96); lv_obj_set_style_radius(slot, 22, 0);
        lv_obj_set_style_border_width(slot, 3, 0); lv_obj_set_style_border_color(slot, lv_palette_main(LV_PALETTE_GREY), 0); lv_obj_set_style_border_opa(slot, LV_OPA_50, 0);
        lv_obj_t *plus = lv_label_create(slot);
        lv_label_set_text(plus, LV_SYMBOL_PLUS); lv_obj_set_style_text_font(plus, &inter_32, 0); lv_obj_set_style_text_opa(plus, LV_OPA_50, 0); lv_obj_center(plus);
        lv_obj_t *t = lv_label_create(l);
        lv_label_set_text(t, M.fs_ok ? "No Apps Installed" : "Storage Not Available"); lv_obj_set_style_text_font(t, &inter_24, 0);
    }
}

/* ---- Storage (Settings): how the storage is used, as a bar in colours (apps, their data, the system, free), and the
   apps from the largest, each with its size; an app's page shows its sizes and deletes it with its data (the only
   place apps are deleted: the App Store installs and updates) */
#define C_APPS 0x2196f3
#define C_DATA 0xff9f0a
#define C_SYS  0x8e8e93
static struct { uint32_t app, data; int i; } stor[APPS_MAX];
static int stor_n, stor_pick, stor_deleting, stor_err;
static uint32_t stor_total, stor_used, stor_apps, stor_data;   /* KB */
static char stor_name[32], stor_path[96];
static void fmt_size(char *t, int cap, uint32_t kb) {
    if (!kb) snprintf(t, (size_t)cap, "Zero KB");
    else if (kb >= 1024) snprintf(t, (size_t)cap, "%u.%u MB", (unsigned)(kb / 1024), (unsigned)(kb % 1024 * 10 / 1024));
    else snprintf(t, (size_t)cap, "%u KB", (unsigned)kb);
}
static void stor_compute(void) {
    stor_n = 0; stor_apps = stor_data = 0;
    stor_total = M.fs_ok ? fs_size_kb() : 0; stor_used = M.fs_ok ? fs_used_kb() : 0;
    if (!M.fs_ok) return;
    for (int i = 0; i < apps_count; i++) {
        uint32_t a, d; apps_sizes(i, &a, &d);
        stor[stor_n].app = (a + 1023) / 1024; stor[stor_n].data = (d + 1023) / 1024; stor[stor_n].i = i;
        stor_apps += stor[stor_n].app; stor_data += stor[stor_n].data; stor_n++;
    }
    stor_data += (apps_tree_bytes("/save") + 1023) / 1024;   /* (saves: data too) */
    for (int a = 1; a < stor_n; a++)                       /* (the largest first) */
        for (int b = a; b > 0 && stor[b].app + stor[b].data > stor[b - 1].app + stor[b - 1].data; b--) {
            __typeof__(stor[0]) t = stor[b]; stor[b] = stor[b - 1]; stor[b - 1] = t;
        }
}
static lv_obj_t *dot_label(lv_obj_t *parent, uint32_t colour, const char *text) {   /* the legend: a dot, a word */
    lv_obj_t *g = lv_obj_create(parent);
    lv_obj_remove_style_all(g); lv_obj_set_size(g, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(g, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(g, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(g, 8, 0);
    lv_obj_t *d = lv_obj_create(g);
    lv_obj_remove_style_all(d); lv_obj_set_size(d, 10, 10); lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(d, lv_color_hex(colour), 0); lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_t *l = lv_label_create(g); lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &inter_16, 0); lv_obj_set_style_text_opa(l, LV_OPA_70, 0);
    return g;
}
static void stor_app_screen(lv_obj_t *scr);
static void on_stor_app(lv_event_t *e) { stor_pick = (int)(intptr_t)lv_event_get_user_data(e); push(stor_app_screen); }
static void storage_screen(lv_obj_t *scr) {
    lv_obj_t *l = page(scr, "Storage", stor_n ? "B Back    A Select" : "B Back");
    if (!M.fs_ok) { busy(l, "Storage Not Available", "", NULL, NULL); return; }
    char t[64], a[16], b[16];
    /* the summary: the GamePad, how much is used, the bar, what its colours are */
    lv_obj_t *card = lv_obj_create(l);
    lv_obj_remove_style_all(card); lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT); lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_hor(card, 16, 0); lv_obj_set_style_pad_top(card, 14, 0); lv_obj_set_style_pad_bottom(card, 18, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(card, 12, 0);
    lv_obj_t *top = lv_obj_create(card);
    lv_obj_remove_style_all(top); lv_obj_set_size(top, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_t *name = lv_label_create(top); lv_label_set_text(name, "GamePad"); lv_obj_set_style_text_font(name, &inter_24, 0);
    fmt_size(a, sizeof a, stor_used); fmt_size(b, sizeof b, stor_total);
    snprintf(t, sizeof t, "%s of %s Used", a, b);
    lv_obj_t *used = lv_label_create(top); lv_label_set_text(used, t); lv_obj_set_style_text_opa(used, LV_OPA_60, 0);
    lv_obj_t *bar = lv_obj_create(card);
    lv_obj_remove_style_all(bar); lv_obj_set_size(bar, LV_PCT(100), 20); lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(bar, 6, 0); lv_obj_set_style_clip_corner(bar, true, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(M.cfg.light ? 0xe5e5ea : 0x3a3a3c), 0); lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW); lv_obj_set_style_pad_column(bar, 2, 0);
    uint32_t sys = stor_used > stor_apps + stor_data ? stor_used - stor_apps - stor_data : 0;
    const struct { uint32_t kb, colour; } seg[3] = { { stor_apps, C_APPS }, { stor_data, C_DATA }, { sys, C_SYS } };
    lv_obj_update_layout(l);
    int w = lv_obj_get_content_width(card), total = (int)(stor_total ? stor_total : 1);
    for (int k = 0; k < 3; k++) if (seg[k].kb) {
        int px = (int)((long long)seg[k].kb * w / total); if (px < 4) px = 4;   /* (something there is always seen) */
        lv_obj_t *s = lv_obj_create(bar);
        lv_obj_remove_style_all(s); lv_obj_set_size(s, px, LV_PCT(100));
        lv_obj_set_style_bg_color(s, lv_color_hex(seg[k].colour), 0); lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    }
    lv_obj_t *legend = lv_obj_create(card);
    lv_obj_remove_style_all(legend); lv_obj_set_size(legend, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(legend, LV_FLEX_FLOW_ROW); lv_obj_set_style_pad_column(legend, 22, 0);
    dot_label(legend, C_APPS, "Apps"); dot_label(legend, C_DATA, "Data"); dot_label(legend, C_SYS, "System");
    /* the apps, from the largest */
    if (!stor_n) { note(l, "No apps installed."); return; }
    for (int k = 0; k < stor_n; k++) {
        int i = stor[k].i;
        const void *img = i < ICONS ? icon[i] : NULL;
        fmt_size(a, sizeof a, stor[k].app + stor[k].data);
        char nm[140];                              /* (as at home: the name, its description under it) */
        if (apps_list[i].description[0]) snprintf(nm, sizeof nm, "%s\n%s", apps_list[i].name, apps_list[i].description);
        else snprintf(nm, sizeof nm, "%s", apps_list[i].name);
        row(l, img ? img : LV_SYMBOL_FILE, nm, a, on_stor_app, (void *)(intptr_t)k);
    }
}
static void stor_delete_work(void) {                 /* (bg) */
    stor_err = apps_delete(stor[stor_pick].i);
    catalog_forget_app(stor_path);
}
static void stor_delete_done(void) {
    stor_deleting = 0;
    apps_scan(); if (home_sel >= apps_count) home_sel = 0;
    stor_compute();
    if (stor_err) { show(); wup_alert("Couldn't Delete", "Something went wrong. Try again.", "OK", NULL, NULL, 0); return; }
    depth--; going = -1; show();                    /* (back to Storage, without it) */
    char t[64]; snprintf(t, sizeof t, "\"%s\" Deleted", stor_name);
    wup_notice(t, 1);
}
static void stor_delete_go(void) { stor_deleting = 1; show(); bg(stor_delete_work, stor_delete_done); }
static void on_stor_delete(lv_event_t *e) {
    (void)e; char t[64]; snprintf(t, sizeof t, "Delete \"%s\"?", stor_name);
    wup_alert(t, "The app and its data will be deleted. This can't be undone.", "Delete", "Cancel", stor_delete_go, 1);
}
static void stor_app_screen(lv_obj_t *scr) {
    const app_entry_t *ap = &apps_list[stor[stor_pick].i];
    snprintf(stor_name, sizeof stor_name, "%s", ap->name); snprintf(stor_path, sizeof stor_path, "%s", ap->path);
    if (stor_deleting) { busy(page(scr, stor_name, ""), "Deleting\xE2\x80\xA6", "", NULL, NULL); return; }
    char t[16];
    lv_obj_t *l = page(scr, stor_name, "B Back    A Select");
    row(l, NULL, "Version", ap->version[0] ? ap->version : "\xE2\x80\x94", NULL, NULL);   /* (to read, not to choose) */
    row(l, NULL, "Developer", ap->author[0] ? ap->author : "\xE2\x80\x94", NULL, NULL);
    fmt_size(t, sizeof t, stor[stor_pick].app); row(l, NULL, "App Size", t, NULL, NULL);
    fmt_size(t, sizeof t, stor[stor_pick].data); row(l, NULL, "Documents & Data", t, NULL, NULL);
    lv_obj_t *del = row(l, LV_SYMBOL_TRASH, "Delete App", NULL, on_stor_delete, NULL);
    lv_obj_set_style_margin_top(del, 18, 0);       /* (apart from what it describes) */
    lv_color_t red = lv_palette_main(LV_PALETTE_RED);
    lv_obj_set_style_text_color(del, red, 0);       /* red; selected: white on red */
    static const lv_style_selector_t on[] = { LV_STATE_FOCUS_KEY, LV_STATE_FOCUSED, LV_STATE_PRESSED };
    for (unsigned k = 0; k < 3; k++) { lv_obj_set_style_bg_color(del, red, on[k]); lv_obj_set_style_text_color(del, lv_color_white(), on[k]); }
    note(l, "Deleting the app also deletes its data.");
}
static void on_storage(lv_event_t *e) { (void)e; stor_compute(); push(storage_screen); }

/* ---- the menu's loop */
static void status_text(void) {
    char t[24];
    if (!status) return;
    int p = M.power.percent, on = M.ip[0] != 0, charging = M.power.charging;
#ifdef MENU_PREVIEW                                /* (pictures from the emulator, which has no Wi-Fi) */
    on = 1; p = 66; charging = 0;
#ifdef MENU_PREVIEW_CHARGING
    charging = 1;
#endif
#endif
    snprintf(t, sizeof t, "%s%s%s", on ? LV_SYMBOL_WIFI : "", on && charging ? "  " : "", charging ? LV_SYMBOL_CHARGE : "");
    if (strcmp(lv_label_get_text(status), t)) lv_label_set_text(status, t);
    lv_obj_set_width(battery, p < 0 ? 0 : 2 + p * 22 / 100);      /* (inside the body: 24 pixels at most) */
    {                                              /* low (10 % or less, not on power): the charge red, as an iPhone's. No
                                                      alert: the pad's own power light warns, as on Nintendo's firmware */
        int low = p >= 0 && p <= 10 && !M.power.ac && !charging;
        lv_color_t ink = M.cfg.light ? lv_color_hex(0x202124) : lv_color_hex(0xf2f2f2);
        lv_obj_set_style_bg_color(battery, low ? lv_color_hex(0xff3b30) : ink, 0);
    }
    {                                              /* charging: the bolt alone; not: the battery alone */
        lv_obj_t *whole = lv_obj_get_parent(lv_obj_get_parent(battery));
        if (charging) lv_obj_add_flag(whole, LV_OBJ_FLAG_HIDDEN); else lv_obj_remove_flag(whole, LV_OBJ_FLAG_HIDDEN);
    }
    char c[16]; clock_text(c, sizeof c, 0);
    if (clk && strcmp(lv_label_get_text(clk), c)) { lv_label_set_text(clk, c); if (c[0]) lv_obj_remove_flag(clk, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(clk, LV_OBJ_FLAG_HIDDEN); }
}
void ui_start(int selected, unsigned flags) {
    updates = flags & (WUP_HO_UPD_CHECKED | WUP_HO_UPD_MENU | WUP_HO_UPD_APPS);
    home_led();                                    /* (the kernel turned it off while the app ran) */
    home_sel = selected < apps_count ? selected : 0;
    focus_at[0] = home_sel;
    apply_theme();
    stack[0] = home_screen; depth = 0;
    if (flags & WUP_HO_STREAMER) { stack[1] = streamer_screen; focus_at[1] = 0; depth = 1; }   /* (it ended: ready for the next) */
    sound_init(); lv_group_set_focus_cb(lv_group_get_default(), on_group_focus);
    wup_alert_sound = sound_note;
    show();
    sys_power(&M.power); status_text();
}
int ui_selected(void) { return home_sel; }
void ui_step(void) {
    static unsigned held = ~0u; static int ticks; static char had_ip;
    unsigned b = wup_buttons(), pressed = b & ~held; held = b;
    if (job_state == 2) { held = wup_buttons(); job_finish(); return; }
    if (job_state == 1) {                          /* working: the bar, if it has one; no buttons (but for a quiet job) */
        if (job_pct >= 0) {
            if (upd_bar) lv_bar_set_value(upd_bar, job_pct, LV_ANIM_OFF);
            if (st_bar) lv_bar_set_value(st_bar, job_pct, LV_ANIM_OFF);
        }
        if (!job_quiet) return;
    }
    if (deferred) { void (*f)(void) = deferred; deferred = 0; f(); held = wup_buttons(); return; }
    if (wup_alert_shown()) {                       /* an alert: the buttons are its own */
        if (pressed & (WUP_A | WUP_B | WUP_LEFT | WUP_RIGHT)) sound_click();
        wup_alert_step(pressed);
        return;
    }
    if (remote_owns(stack[depth])) {               /* the TV remote: touch only; TV closes it, B goes back */
        if (pressed & WUP_TV) { ui_home(); return; }
        pressed &= WUP_B;
    }
    if (!depth && (pressed & WUP_TV)) { push(remote_screen); return; }
    if (pressed & WUP_A) sound_click();
    {                                              /* the keyboard: a click for each key the selection moves to (held: each repeat) */
        static uint32_t kb_sel; static int on_kb;
        int here = stack[depth] == kb_screen && kb_obj;
        uint32_t sel = here ? lv_buttonmatrix_get_selected_button(kb_obj) : LV_BUTTONMATRIX_BUTTON_NONE;
        if (here && on_kb && !kb_tapped && sel != kb_sel && sel != LV_BUTTONMATRIX_BUTTON_NONE) sound_click();   /* (not on arriving) */
        kb_sel = sel; on_kb = here; kb_tapped = 0;
    }
    if (stack[depth] == erasing_screen || (stack[depth] == st_app_screen && st_working)) pressed &= ~WUP_B;   /* (no way back while it erases) */
    if (stack[depth] == update_screen) {
        if (upd_state == UPD_INSTALLING || upd_state == UPD_CHECKING || upd_state == UPD_DONE) pressed &= ~WUP_B;
    }
    if (stack[depth] == kb_screen && kb_obj) {
        kb_buttons(pressed, &pressed);              /* the keyboard: B, Y, X, -, +, L and R type */
        if (kb_typed) { kb_typed = 0; kb_unshift(); }
    }
    if (bright_row && stack[depth] == settings_screen && lv_group_get_focused(lv_group_get_default()) == bright_row && (pressed & (WUP_LEFT | WUP_RIGHT)))
        bright_set(bright_level() + (pressed & WUP_RIGHT ? 1 : -1));   /* (Brightness selected: left and right set it) */
    if (pressed & WUP_B) {
        if (stack[depth] == netloader_screen) { wuplink_close(); nl_title = 0; }
        if (stack[depth] == streamer_screen) str_close();
        pop();
    } else if (!depth && (pressed & WUP_X)) push(settings_screen);
    else if (!depth && (pressed & WUP_Y)) push(netloader_screen);
    else if (!depth && (pressed & WUP_MINUS)) push(streamer_screen);
    else if (!depth && (pressed & WUP_PLUS)) store_open();
    else if (stack[depth] == store_screen && st_loaded && (pressed & WUP_Y)) push(repos_screen);
    else if (stack[depth] == repos_screen && (pressed & WUP_X)) repo_remove(focused_index());   /* (the rows: the repositories first) */
    if (stack[depth] == netloader_screen) netloader_step();
    if (stack[depth] == streamer_screen) streamer_step();
    if (++ticks % 100 == 0) {
        sys_power(&M.power); status_text();
    }
    /* apps copied or removed over file sharing appear by themselves: once the transfers are done and a second has
       passed (a program often sends several files) */
    static int changed;
    if (ftpd_apps_changed()) changed = ticks;
    if (changed && !ftpd_busy() && ticks - changed > 100) {
        changed = 0;
        int had = apps_count;
        apps_scan();
        if (!depth) { if (home_sel >= apps_count) home_sel = 0; show(); }
        if (apps_count != had) wup_notice(apps_count > had ? "App Added" : "App Removed", 1);
    }
    static int ip_at;
    if (!(updates & WUP_HO_UPD_CHECKED) && had_ip && !depth && !wup_alert_shown() && ticks - ip_at > 300)
        defer(news_check);                         /* (once per power-on: on the home screen, ~3 s after an address) */
    if (!!M.ip[0] != had_ip) {                      /* connected or lost: what shows the state is built again */
        had_ip = !!M.ip[0];
        ip_at = ticks;
        status_text();
        if (stack[depth] == settings_screen || stack[depth] == network_screen || stack[depth] == file_sharing_screen) show();
    }
}
