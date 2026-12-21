/* The game's menu widgets, read from its memory (rgl_window_manager and the rglWidget_base tree), for moving a
 * selection between them with the controller as the console versions do.
 *   rgl_window_manager (0x20b01e0): +0 / +8 the stack of windows (the top one is the last), +0x18 keyboard focus
 *   rglWidget_base: +0x1a4 position on the screen (x, y), +0x1ac position in its parent, +0x1b4 size,
 *                   +0x1c4 flags (1 hidden, 2 disabled), +0x2e8 parent
 *   rglContainer_widget: +0x3b0 / +0x3b8 its children
 * Classes are told by the C++ type information the vtable points to. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "wn_decls.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WM 0x20b01e0
static inline uint64_t r64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static inline uint32_t r32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static inline float rf(uint64_t a) { return *(volatile float *)(uintptr_t)a; }

/* the class name of an object ("21rglGame_button_widget") and whether rglContainer_widget is among its bases */
static const char *cls(uint64_t obj, int *container) {
    uint64_t vt = r64(obj);
    uint64_t ti = r64(vt - 8);
    const char *name = (const char *)(uintptr_t)r64(ti + 8);
    if (container) {
        *container = 0;
        uint64_t t = ti;
        for (int d = 0; d < 8 && t; d++) {
            const char *n = (const char *)(uintptr_t)r64(t + 8);
            if (!strcmp(n, "19rglContainer_widget")) { *container = 1; break; }
            if (!strcmp(n, "14rglWidget_base")) break;
            t = r64(t + 16);      /* __si_class_type_info: the one base */
        }
    }
    return name;
}

/* ---------------------------------------------------------------- menus with the controller, as on the consoles
 * The d-pad or the left stick moves a selection from item to item (the hidden cursor goes there, so the game itself
 * highlights the item), A presses it, B goes back. On the world map the left stick moves the cursor and the d-pad or
 * L / R choose in the bar at the bottom. The right stick, the touch screen or a mouse take the cursor back. */
#include <math.h>
#include "wn_nx_pad.h"
enum { SC_ESC = 41, SC_TAB = 43, SC_SPACE = 44, SC_LCTRL = 224, SC_P = 19 };
int wnx_nav_on = 1;
void wnx_input_moveto(int x, int y);
void wnx_input_cursor(int *x, int *y);
void wnx_input_button(int b, int down);
void wnx_input_wheel(int y);
void wnx_input_key(int sc, int down);
void wnx_win_size(int *w, int *h);

/* the screen the game shows: the top of game_screen's stack of active windows (a std::deque<int> at +0x100, indices
 * into the array of Game_window * at its start), by class name: "10Map_window", "11Menu_window", ... */
#define SCREENS 0x40f3f80
static uint64_t screen_obj;
static const char *screen_name(void) {
    uint64_t g = (uint64_t)(uintptr_t)S(SCREENS), cur = r64(g + 0x130);
    if (!cur || cur == r64(g + 0x110)) return "";     /* none yet */
    if (cur == r64(g + 0x138)) cur = r64(r64(g + 0x148) - 8) + 512;
    int32_t i = (int32_t)r32(cur - 4);
    if (i < 0 || i > 31) return "";
    uint64_t o = r64(g + 8 * (uint64_t)i);
    screen_obj = o;
    return o ? cls(o, NULL) : "";
}

/* the inventory: what is in a slot. The window keeps its slot widgets in blocks of 96 (0 = the player's side); the
   person shown there is a Troop with 9 things worn (4 arms, head, body, legs, hands, horse) and then the bag */
static uint64_t inv_troop(int blk) {
    uint64_t g = r64((uint64_t)(uintptr_t)S(0x40fde28));
    int32_t i = (int32_t)r32(blk == 0 ? g + 0x74c : screen_obj + 0x18);
    return !g || i < 0 ? 0 : r64(g + 0x141a8) + 0x1070ull * (uint64_t)i;
}
static int item_type(int32_t id) {
    return id < 0 || id >= (int32_t)r32((uint64_t)(uintptr_t)S(0x3114944)) ? 0 : *(uint8_t *)(uintptr_t)(r64((uint64_t)(uintptr_t)S(0x3114948)) + 0xd28ull * (uint64_t)id + 0xcb0);
}
static int bag_slot(uint64_t w, int *blk) {     /* the slot's number in the bag of that side, -1 = not a bag slot */
    for (*blk = 0; *blk < 2; ++*blk)
        for (int i = 0; i < 96; i++) if (r64(screen_obj + 0x1c0 + 0x300ull * (uint64_t)*blk + 8ull * (uint64_t)i) == w) return i;
    return -1;
}
static int worn_slot(uint64_t w) {     /* 0..9 for something the player's person wears */
    for (int i = 0; i < 10; i++) if (r64(screen_obj + 0xdd0 + 8ull * (uint64_t)i) == w) return i;
    return -1;
}

enum { K_BTN, K_IMG, K_SLIDER, K_TEXT, K_SLOT, K_COMBO, K_CHECK };
typedef struct { uint64_t w, scr; int kind; float x0, y0, x1, y1, cx, cy; int vis; } item;     /* pixels, y down */
#define MAXIT 700
static item it[MAXIT];
static int nit;
static int is_map;
static uint64_t done_btn;       /* the last rglGame_button_widget: "Done", "OK" */
#define MAXTAB 6
static uint64_t tabs[MAXTAB];
static int ntabs;
static float map_sx, map_sy, W, H;

static void view_setup(uint64_t wm) {
    int w, h;
    wnx_win_size(&w, &h);
    W = (float)w; H = (float)h;
    /* how the game maps the mouse onto widgets (rglContainer_widget::is_over_widget) */
    map_sx = map_sy = 1.0f;
    uint8_t a = *(volatile uint8_t *)(uintptr_t)(wm + 0x4ea0), b = *(volatile uint8_t *)(uintptr_t)(wm + 0x4ea1), c = *(volatile uint8_t *)(uintptr_t)(wm + 0x4ea2);
    float ph = rf(wm + 0xc00);
    if (ph <= 0.0f) ph = 0.75f;
    if (a && (b || 0.5f >= rf((uint64_t)(uintptr_t)S(0x20c0098)))) {
        float t = c ? rf((uint64_t)(uintptr_t)S(0x14191f8)) : 1.0f, r = W / (H / ph);
        if (t > r) { map_sy = H / (W * ph) * t; } else map_sx = r / t;
    }
}
static float px(float x) { return ((x - 0.5f) / map_sx + 0.5f) * W; }
static float py(float y) { return (1.0f - ((y - 0.375f) / map_sy + 0.375f) / 0.75f) * H; }

static int kind_of(const char *n) {
    if (!strcmp(n, "22rglImage_button_widget")) return K_IMG;
    if (!strcmp(n, "16rglSimple_button") || !strcmp(n, "21rglGame_button_widget") ||
        !strcmp(n, "15rglCombo_button") || !strcmp(n, "24rglHyperlink_text_widget")) return K_BTN;
    if (!strcmp(n, "16rglSlider_widget") || !strcmp(n, "21rglFill_slider_widget")) return K_SLIDER;
    if (!strcmp(n, "11rglText_box") || !strcmp(n, "18rglText_box_simple")) return K_TEXT;
    if (!strcmp(n, "24rglInventory_slot_widget")) return K_SLOT;
    return -1;
}
typedef struct { float x0, y0, x1, y1; } box;     /* widget units, y up */
static void collect(uint64_t w, box clip, uint64_t scr, int depth) {
    if (!w || (r32(w + 0x1c4) & 3)) return;     /* hidden or disabled */
    int cont;
    const char *n = cls(w, &cont);
    float x = rf(w + 0x1a4), y = rf(w + 0x1a8), sx = rf(w + 0x1b4), sy = rf(w + 0x1b8);
    if (!strcmp(n, "15rglScene_widget")) { if (depth == 1 && sx > 0.95f && sy > 0.70f) is_map = 1; return; }
    int k = kind_of(n);
    if (!strcmp(n, "21rglGame_button_widget")) done_btn = w;
    if (!strcmp(n, "21rglTab_control_widget") && ntabs < MAXTAB) { tabs[ntabs++] = w; return; }
    if (!strcmp(n, "21rglCombo_label_widget")) k = K_COMBO;
    if (!strcmp(n, "19rglCheck_box_widget")) k = K_CHECK;
    if (k >= 0) {
        /* the game's hit test: from position + (0x1bc, 0x1c0) to position + size (banners hang below theirs) */
        float ox = rf(w + 0x1bc), oy = rf(w + 0x1c0);
        x += ox; sx -= ox; y += oy; sy -= oy;
        if (sx < 0.004f || sy < 0.004f || nit >= MAXIT) return;
        float mx = x + sx / 2, my = y + sy / 2;
        item *i = &it[nit++];
        *i = (item){w, scr, k, px(x), py(y + sy), px(x + sx), py(y), px(mx), py(my), mx > clip.x0 && mx < clip.x1 && my > clip.y0 && my < clip.y1};
        if (!i->vis && !scr) nit--;     /* off the screen and nothing to scroll */
        return;
    }
    if (!cont || depth > 8) return;
    if (!strncmp(n, "20rglScrollable", 15) || !strncmp(n, "29rglVertical", 13)) {
        if (x > clip.x0) clip.x0 = x;
        if (y > clip.y0) clip.y0 = y;
        if (x + sx < clip.x1) clip.x1 = x + sx;
        if (y + sy < clip.y1) clip.y1 = y + sy;
        scr = w;
    }
    uint64_t b = r64(w + 0x3b0), e = r64(w + 0x3b8);
    if (e < b || (e - b) > 8 * 2000) return;
    for (uint64_t p = b; p < e; p += 8) collect(r64(p), clip, scr, depth + 1);
}

/* the nearest item in a direction (0 up, 1 right, 2 down, 3 left), -1: none */
static int one_list;     /* the options: one row each, whatever its place in the row */
static int nearest(float x0, float y0, float x1, float y1, int dir, int self) {
    int best = -1; float bs = 1e9f;
    float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
    for (int i = 0; i < nit; i++) {
        if (i == self) continue;
        const item *t = &it[i];
        if (!t->vis && (self < 0 || t->scr != it[self].scr)) continue;     /* scrolled away in another list */
        float along, gap, off;
        if (dir == 0 || dir == 2) {
            along = dir == 0 ? cy - t->cy : t->cy - cy;
            gap = t->x0 > x1 ? t->x0 - x1 : x0 > t->x1 ? x0 - t->x1 : 0;
            off = fabsf(t->cx - cx);
        } else {
            along = dir == 3 ? cx - t->cx : t->cx - cx;
            gap = t->y0 > y1 ? t->y0 - y1 : y0 > t->y1 ? y0 - t->y1 : 0;
            off = fabsf(t->cy - cy);
        }
        if (one_list && (dir == 0 || dir == 2)) gap = off = 0;
        if (along < 3.0f || (gap > 0 && gap > along * 2.5f)) continue;
        float s = along + gap * 3.0f + off * 0.2f + (gap > 0 ? W * 0.1f : 0);     /* the same row / column first */
        if (s < bs) { bs = s; best = i; }
    }
    return best;
}
static int is_inv;
static int first_item(void) {     /* the topmost, then the leftmost; in the inventory the first of one's own things */
    int b = -1, k;
    if (is_inv) for (int i = 0; i < nit; i++) if (it[i].kind == K_SLOT && bag_slot(it[i].w, &k) == 0 && !k) return i;
    for (int i = 0; i < nit; i++) {
        if (!it[i].vis) continue;
        if (b < 0 || it[i].cy < it[b].cy - 8 || (it[i].cy < it[b].cy + 8 && it[i].cx < it[b].cx)) b = i;
    }
    return b;
}
static int closest_item(float x, float y) {
    int b = -1; float bs = 1e12f;
    for (int i = 0; i < nit; i++) {
        float dx = it[i].cx - x, dy = it[i].cy - y, s = dx * dx + dy * dy * 4;
        if (it[i].vis && s < bs) { bs = s; b = i; }
    }
    return b;
}

static uint64_t child(uint64_t w, int i) {
    uint64_t b = r64(w + 0x3b0), e = r64(w + 0x3b8);
    return b && b + 8 * (uint64_t)i < e ? r64(b + 8 * (uint64_t)i) : 0;
}
static float mid_x(uint64_t w) { return px(rf(w + 0x1a4) + rf(w + 0x1b4) / 2); }
static float mid_y(uint64_t w) { return py(rf(w + 0x1a8) + rf(w + 0x1b8) / 2); }

static int ord_on, esc_key = SC_ESC;
static int active;               /* the selection drives the cursor */
static int to_load;
static int settle;               /* frames a new window is still laying itself out: stay on its first item */
static const char *win_scr;
static uint64_t sel, win;        /* the selected widget, the window it is in */
static float sel_x, sel_y;
static int set_x = -1, set_y = -1;     /* where the cursor was put last: elsewhere = somebody else moved it */
static float fr[4]; static int fr_on;  /* the frame around the selected item */
static int a_wait, a_down, a_hold;     /* A: frames until the press, pressed, frames it has been down */
static uint32_t reset_until;           /* after a press: a changed list starts again at its first item */
static unsigned layout_sum;
static int rep_dir = -1; static float rep_t;
static int drag;                       /* a slider is held */
static int drag_dir;
static float drag_x;
static int ctrl_seq;                   /* give / take: Ctrl + click */
static int esc_n, fast;
static int clk; static float clk_x, clk_y;     /* a click somewhere else (an arrow, a tab, Done), then back */
static uint64_t clk_q[3]; static int clk_n;     /* clicks that follow */
static void click_at(uint64_t w) { if (w && !clk) { clk = 1; clk_x = mid_x(w); clk_y = mid_y(w); } }

static void put(float x, float y) { set_x = (int)x; set_y = (int)y; wnx_input_moveto(set_x, set_y); }
int wnx_uinav_hides_cursor(void) { return active; }
int wnx_uinav_rect(float *r) { if (!(active || ord_on) || !fr_on) return 0; memcpy(r, fr, sizeof fr); return 1; }
static void drop_all(void) {
    if (a_down) { wnx_input_button(1, 0); a_down = 0; }
    if (drag) { wnx_input_button(1, 0); drag = 0; }
    if (clk) { wnx_input_button(1, 0); clk = 0; clk_n = 0; }
    if (ctrl_seq) { wnx_input_button(1, 0); wnx_input_key(SC_LCTRL, 0); ctrl_seq = 0; }
    if (esc_n) { wnx_input_key(esc_key, 0); esc_n = 0; }
    if (fast) { wnx_input_key(SC_LCTRL, 0); wnx_input_key(SC_SPACE, 0); fast = 0; }
    a_wait = 0;
}

static float slider_x(uint64_t w) {     /* the handle's place in widget units */
    float v = rf(w + 0x304), lo = rf(w + 0x308), hi = rf(w + 0x30c), pad = rf(w + 0x318), len = rf(w + 0x1b4) - 2 * pad;
    return rf(w + 0x1a4) + pad + (hi > lo ? (v - lo) / (hi - lo) : 0) * len;
}

/* called once per frame before the layout sees the buttons; what is used here is taken out of ps */
static int panel(const item *t) {     /* 0 the other side, 1 worn, 2 the bag */
    int blk;
    return t->kind != K_SLOT ? 1 : bag_slot(t->w, &blk) < 0 ? 1 : blk ? 0 : 2;
}
/* the choice of a menu that says so itself: "Leave", "Go back", "Head back"... (English text; otherwise none) */
static int back_choice(int menu) {     /* menu 0: another screen, only a button "Back" */
    static const char *const w[] = {"back", "leave", "go back", "head back", "forget it", "cancel", "farewell", "resume travelling", "back to camp menu", "leave this village alone"};
    for (int i = nit - 1; i >= 0; i--) {
        const char *t = (const char *)(uintptr_t)r64(it[i].w + 0x238);
        int32_t n = (int32_t)r32(it[i].w + 0x244);
        if (it[i].kind != K_BTN || !t || n < 4 || n > 200) continue;
        n = (int32_t)strnlen(t, (size_t)n);
        while (n > 0 && (unsigned char)t[n - 1] <= 32) n--;     /* some texts end in a space or a line end */
        for (unsigned k = 0; k < (menu ? sizeof w / sizeof w[0] : 1); k++) {
            unsigned l = (unsigned)strlen(w[k]);
            if ((unsigned)n < l || strncasecmp(t, w[k], l)) continue;
            if (l == (unsigned)n || t[l] == '.') return i;
        }
    }
    return -1;
}
static void equip(const item *t) {
    int blk, i = bag_slot(t->w, &blk);
    uint64_t tr = inv_troop(0), to = 0;
    if (!tr || (i >= 0 && blk)) return;     /* the other side's things have to be taken first */
    if (i >= 0) {
        int32_t id = (int32_t)r32(tr + 0x2f0 + 8ull * (uint64_t)i);
        int ty = item_type(id), k = ty == 1 ? 8 : ty >= 12 && ty <= 15 ? ty - 8 : (ty >= 2 && ty <= 10) || (ty >= 16 && ty <= 18) ? 0 : -1;
        if (k < 0) return;
        if (k == 0) {     /* arms: a free place, or the same sort of thing, or the first */
            int f = -1, same = -1;
            for (int j = 0; j < 4; j++) {
                int32_t o = (int32_t)r32(tr + 0x1008 + 8ull * (uint64_t)j);
                if (o < 0) { if (f < 0) f = j; } else if (item_type(o) == ty && same < 0) same = j;
            }
            k = f >= 0 ? f : same >= 0 ? same : 0;
        }
        to = r64(screen_obj + 0xdd0 + 8ull * (uint64_t)k);
    } else {
        int k = worn_slot(t->w);
        if (k < 0 || k > 8 || (int32_t)r32(tr + 0x1008 + 8ull * (uint64_t)k) < 0) return;
        for (int j = 0; j < nit && !to; j++) {
            if (it[j].kind != K_SLOT || !it[j].scr || !it[j].vis) continue;
            int b2, n = bag_slot(it[j].w, &b2);
            if (n >= 0 && !b2 && (int32_t)r32(tr + 0x2f0 + 8ull * (uint64_t)n) < 0) to = it[j].w;
        }
    }
    if (!to) return;
    clk_q[0] = to; clk_q[1] = t->w; clk_n = 2;
    click_at(t->w);
}

/* the order menu of a battle: the game's own list on the left ("F1 - Movement orders"...), worked like the console
 * versions' one: d-pad right opens it, up / down choose, A gives the order (or opens the next list), B goes back,
 * L / R whom it is for. The game shows the list after a group's key (0 everyone, 1 infantry, 2 archers, 3 cavalry)
 * and takes F1..F8 for its lines; Escape puts it away. */
static int ord_sel, ord_wait, ord_grp, ord_sub, ord_n;
static int kq[6], kq_n, kq_t;     /* keys to press one after the other */
static void kq_put(int sc) { if (kq_n < 6) kq[kq_n++] = sc; }
static int kq_step(void) {
    if (!kq_n) return 0;
    if (++kq_t == 1) wnx_input_key(kq[0], 1);
    else if (kq_t == 4) wnx_input_key(kq[0], 0);
    else if (kq_t >= 7) { kq_t = 0; memmove(kq, kq + 1, sizeof kq - sizeof kq[0]); kq_n--; }
    return 1;
}
static void kq_drop(void) { if (kq_n && kq_t >= 1 && kq_t < 4) wnx_input_key(kq[0], 0); kq_n = kq_t = 0; ord_on = 0; fr_on = 0; }
static int ord_lines(uint64_t *l) {     /* the list's visible lines, 0 = no list */
    uint64_t wm = (uint64_t)(uintptr_t)S(WM), b = r64(wm), e = r64(wm + 8);
    uint64_t c = e - b == 8 ? child(r64(b), 0) : 0;
    if (!c || strcmp(cls(c, NULL), "19rglContainer_widget") || (r32(c + 0x1c4) & 1) || rf(c + 0x1a4) > 0.01f) return 0;
    int n = 0;
    for (int i = 0; i < 8; i++) { uint64_t w = child(c, i); if (!w || (r32(w + 0x1c4) & 1)) break; l[n++] = w; }
    return n;
}
static void orders(pad_state *ps, const uint8_t *cur, const uint8_t *hit, float dt) {
    static const uint8_t grp_key[4] = {39, 30, 31, 32};
    static float rep;
    fr_on = 0;
    if (strcmp(screen_name(), "15Tactical_window")) { kq_drop(); return; }
    int busy = kq_step();
    if (!ord_on) {
        if (hit[PB_RIGHT] && !busy && !ps->b[PB_LB]) { ord_on = 1; ord_sel = ord_sub = ord_n = 0; ord_grp = 0; ord_wait = 25; kq_put(grp_key[0]); }
        if (!ps->b[PB_LB]) ps->b[PB_RIGHT] = 0;
        return;
    }
    uint64_t l[8];
    int n = ord_lines(l);
    if (busy) ord_wait = 25;
    else if (n) ord_wait = 8;
    else if (!ord_wait || !--ord_wait) { ord_on = 0; }     /* the order is given, or there is nobody to order */
    if (n != ord_n) { ord_n = n; ord_sel = 0; }
    if (n && !busy && ord_on) {
        int d = cur[PB_UP] ? -1 : cur[PB_DOWN] ? 1 : 0, go = 0;
        if (hit[PB_UP] || hit[PB_DOWN]) { go = d; rep = 0.36f; }
        else if (d && (rep -= dt) <= 0) { rep = 0.12f; go = d; }
        ord_sel = (ord_sel + go + n) % n;
        int g = hit[PB_RB] || hit[PB_RIGHT] ? 1 : hit[PB_LB] || hit[PB_LEFT] ? 3 : 0;
        if (g) { ord_grp = (ord_grp + g) & 3; ord_sub = 0; ord_sel = 0; kq_put(41); kq_put(grp_key[ord_grp]); }
        else if (hit[PB_A]) { kq_put(58 + ord_sel); ord_sub = 1; ord_sel = 0; ord_n = 0; }
        else if (hit[PB_B]) { kq_put(41); if (ord_sub) { ord_sub = 0; ord_sel = 0; kq_put(grp_key[ord_grp]); } else ord_on = 0; }
        else {
            uint64_t w = l[ord_sel];
            view_setup((uint64_t)(uintptr_t)S(WM));
            float x = rf(w + 0x1a4), y = rf(w + 0x1a8);
            fr[0] = px(x); fr[1] = py(y + rf(w + 0x1b8)); fr[2] = px(x + rf(w + 0x1b4)); fr[3] = py(y);
            if (fr[0] < 2) fr[0] = 2;
            fr_on = 1;
        }
    }
    ps->b[PB_UP] = ps->b[PB_DOWN] = ps->b[PB_LEFT] = ps->b[PB_RIGHT] = ps->b[PB_LB] = ps->b[PB_RB] = ps->b[PB_A] = ps->b[PB_B] = 0;
}

/* ---------------------------------------------------------------- the camera of the world map
 * Map_window keeps the speeds of its camera: +0x468 / +0x46c over the ground, +0x470 turning, +0x474 distance; the
 * keys, the wheel and a drag only add to them (get_map_camera_input), update_map_camera moves the camera and slows
 * the speeds down again (9.8 per second). The sticks add to them the same way, by how far they are pushed.
 * +0x45c is the angle, +0x464 the distance; in the game +0x748 "the camera follows party +0x744", +0x738 the player's. */
static float stick(float v, float dead) { float a = fabsf(v); return a <= dead ? 0 : (a > 1 ? 1 : (a - dead) / (1 - dead)) * (v < 0 ? -1.0f : 1.0f); }
static void addf(uint64_t a, float v) { *(float *)(uintptr_t)a += v; }
static uint64_t map_cam(uint64_t *game) {
    uint64_t g = r64((uint64_t)(uintptr_t)S(0x40fde28)), m = screen_obj;
    if (!g || !m || r32(g + 0x19630)) return 0;
    float z = rf(m + 0x464);
    if (!(z > 0.5f && z < 1000.0f)) return 0;
    *game = g;
    return m;
}
static int homing;     /* on the way back to the player's party */
static uint64_t party(uint64_t g, uint32_t id) {     /* rglHash_vector<Party> at +0x870 */
    uint64_t h = g + 0x870;
    uint32_t i = id % 0x2717;
    for (int n = 0; n < 1000; n++, i = (i + 0x4f) % 0x2717) if (r32(h + 8ull * i) == id) {
        int32_t k = (int32_t)r32(h + 8ull * i + 4);
        uint64_t t = k < 0 ? 0 : r64(h + 0x138d8);
        uint64_t b = t ? r64(t + 8ull * (uint32_t)(k >> 4)) : 0;
        return b && r32(b + 0x5e10ull * (uint32_t)(k & 15) + 8) == 1 ? b + 0x5e10ull * (uint32_t)(k & 15) : 0;
    }
    return 0;
}
static void map_pan(float x, float y, float dt) {     /* x to the right, y away from the viewer, -1..1 */
    uint64_t g, m = map_cam(&g);
    if (!m || (!x && !y)) return;
    float a = -rf(m + 0x45c), si = sinf(a), co = cosf(a), k = (4.0f + rf(m + 0x464)) * 0.9f * dt;
    homing = 0;
    addf(m + 0x468, (x * co - y * si) * k);
    addf(m + 0x46c, (x * si + y * co) * k);
    *(uint32_t *)(uintptr_t)(g + 0x744) = r32(g + 0x738);
    *(uint8_t *)(uintptr_t)(g + 0x748) = 0;
}
static void map_turn_zoom(float x, float y, float dt) {     /* right turns right, up comes closer */
    uint64_t g, m = map_cam(&g);
    if (!m) return;
    if (fabsf(x) > fabsf(y) * 2.5f) y = 0; else if (fabsf(y) > fabsf(x) * 2.5f) x = 0;     /* one of them at a time, unless both are meant */
    x = stick(x, 0.2f); y = stick(y, 0.2f);
    addf(m + 0x470, x * fabsf(x) * 1.5f * dt);
    addf(m + 0x474, y * fabsf(y) * 1.1f * rf(m + 0x464) * dt);
}
static void map_home(void) {     /* back to the player's party */
    uint64_t g;
    if (!map_cam(&g)) return;
    *(uint32_t *)(uintptr_t)(g + 0x744) = r32(g + 0x738);
    *(uint8_t *)(uintptr_t)(g + 0x748) = 1;
    homing = 1;
}
static void map_homing(float dt) {     /* the game's own way back is slow from far away */
    uint64_t g, m = homing ? map_cam(&g) : 0, p = m ? party(g, r32(g + 0x738)) : 0;
    if (!p) { homing = 0; return; }
    float dx = rf(p + 0x148) - rf(m + 0x43c), dy = rf(p + 0x14c) - rf(m + 0x440), k = 1 - expf(-9.0f * dt);
    if (dx * dx + dy * dy < 0.25f) { homing = 0; return; }
    addf(m + 0x43c, dx * k); addf(m + 0x440, dy * k);
    for (int i = 0; i < 2; i++) { *(float *)(uintptr_t)(m + 0x468 + 4 * i) = 0; *(float *)(uintptr_t)(m + 0x44c + 4 * i) = 0; }
}
static int map_hover(void) {     /* the pointer is on a town or a party (0: the ground, 3: tracks) */
    return r32((uint64_t)(uintptr_t)S(0x19dcd30)) == 1;
}

void wnx_uinav_pad(pad_state *ps, int menu, float dt, uint32_t now) {
    static uint8_t prev[PB_N];
    uint8_t cur[PB_N], hit[PB_N];
    memcpy(cur, ps->b, sizeof cur);
    for (int i = 0; i < PB_N; i++) hit[i] = cur[i] && !prev[i];
    memcpy(prev, cur, sizeof prev);
    /* a button held over from a menu into the battle (or back) counts there only after it was let go */
    static uint8_t held[PB_N]; static int last_menu = -1, last_ord;
    if (menu != last_menu || (last_ord && !ord_on)) memcpy(held, cur, sizeof held);
    last_menu = menu; last_ord = ord_on;
    for (int i = 0; i < PB_N; i++) { if (!cur[i]) held[i] = 0; else if (held[i] && wnx_nav_on) { ps->b[i] = 0; hit[i] = 0; } }
    if (!menu || !wnx_nav_on) { if (active || a_down || drag || fast || esc_n) drop_all(); active = 0; sel = win = 0; rep_dir = -1; fr_on = 0; if (!menu && wnx_nav_on) orders(ps, cur, hit, dt); return; }
    if (ord_on || kq_n) kq_drop();

    uint64_t wm = (uint64_t)(uintptr_t)S(WM), b = r64(wm), e = r64(wm + 8);
    nit = 0; is_map = 0; fr_on = 0; done_btn = 0; ntabs = 0;
    uint64_t top = e > b ? r64(e - 8) : 0;
    view_setup(wm);
    if (top) collect(top, (box){0, 0, 1, 0.75f}, 0, 0);
    const char *scr = screen_name();
    if (strcmp(scr, "10Map_window") || e - b > 8) is_map = 0;
    /* lists whose content changes with every choice */
    int tab_now = !strcmp(scr, "14Options_window") ? 0 : !strcmp(scr, "23Graphics_options_window") ? 1 : !strcmp(scr, "15Controls_window") ? 2 : -1;
    int is_opt = tab_now >= 0;
    one_list = tab_now == 0 || tab_now == 1;
    is_inv = !strcmp(scr, "16Inventory_window");
    if (is_inv) {     /* the person's picture is not a choice */
        int k = 0;
        for (int i = 0; i < nit; i++) if (it[i].kind != K_IMG) it[k++] = it[i];
        nit = k;
    }
    int is_list = !strcmp(scr, "11Menu_window") || !strcmp(scr, "19Conversation_window");
    int cx, cy;
    wnx_input_cursor(&cx, &cy);
    if (active && (cx != set_x || cy != set_y) && !drag) active = 0;     /* touched, or the pointer moved */

    /* released keys of last frames */
    if (esc_n && !--esc_n) wnx_input_key(esc_key, 0);
    if (ctrl_seq) {
        ctrl_seq++;
        if (ctrl_seq == 3) wnx_input_button(1, 1);
        else if (ctrl_seq == 6) wnx_input_button(1, 0);
        else if (ctrl_seq == 8) { wnx_input_key(SC_LCTRL, 0); ctrl_seq = 0; }
    }

    /* a direction: the d-pad, the left stick (not on the map) */
    int dir = cur[PB_UP] ? 0 : cur[PB_RIGHT] ? 1 : cur[PB_DOWN] ? 2 : cur[PB_LEFT] ? 3 : -1;
    float ax = fabsf(ps->lx), ay = fabsf(ps->ly);
    if (!is_map && dir < 0) {
        float th = rep_dir >= 0 ? 0.35f : 0.55f;
        if (ax > th || ay > th) dir = ax > ay ? (ps->lx > 0 ? 1 : 3) : (ps->ly > 0 ? 2 : 0);
    }
    int step = 0;
    if (dir != rep_dir) { rep_dir = dir; rep_t = 0.36f; step = dir >= 0; }
    else if (dir >= 0 && (rep_t -= dt) <= 0) { rep_t = 0.10f; step = 1; }

    int bar = 0;
    if (is_map) {     /* L / R: along the bar */
        if (hit[PB_LB]) { step = 1; dir = 3; bar = 1; }
        if (hit[PB_RB]) { step = 1; dir = 1; bar = 1; }
        ps->b[PB_LB] = ps->b[PB_RB] = 0;
        static float mx, my; static int moving;
        if (hit[PB_B]) moving = 0;
        float m = sqrtf(ps->lx * ps->lx + ps->ly * ps->ly);
        if (m > 0.18f) {     /* the left stick: the pointer (back from the bar: from the middle) */
            if (active) { active = 0; sel = 0; mx = W / 2; my = H * 0.45f; moving = 1; }
            else if (!moving) { mx = (float)cx; my = (float)cy; moving = 1; }
            float t = m > 1 ? 1 : (m - 0.18f) / 0.82f, sp = 0.05f * t + 0.95f * t * sqrtf(t);
            float ux = ps->lx / m, uy = ps->ly / m, v = W * 0.80f * sp * (map_hover() ? 0.45f : 1.0f) * dt;
            mx += ux * v; my += uy * v;
            /* at the edge the map moves instead of the pointer (the bar below is not for the pointer) */
            float x0 = W * 0.06f, x1 = W * 0.94f, y0 = H * 0.10f, y1 = H * 0.88f, ex = 0, ey = 0;
            if (mx < x0) { mx = x0; ex = ux < 0 ? ux : 0; } else if (mx > x1) { mx = x1; ex = ux > 0 ? ux : 0; }
            if (my < y0) { my = y0; ey = uy < 0 ? -uy : 0; } else if (my > y1) { my = y1; ey = uy > 0 ? -uy : 0; }
            map_pan(ex * sp * 1.4f, ey * sp * 1.4f, dt);
            wnx_input_moveto((int)mx, (int)my);
        } else moving = 0;
        map_turn_zoom(ps->rx, ps->ry, dt);
        map_homing(dt);
        ps->lx = ps->ly = ps->rx = ps->ry = 0;
        if (step && !active && !bar && dir == 0) step = 0;     /* the bar is at the bottom: down, left, right reach it */
    }
    memset(&ps->b[PB_UP], 0, 4);
    if (!is_map) ps->lx = ps->ly = 0;

    /* the selection: still there? */
    int si = -1;
    for (int i = 0; i < nit; i++) if (it[i].w == sel) si = i;
    unsigned sum = (unsigned)nit;
    for (int i = 0; i < nit; i++) sum = sum * 31 + (unsigned)(int)(it[i].y1 - it[i].y0) + (unsigned)(uintptr_t)(it[i].w >> 4);
    if (top != win || scr != win_scr) {     /* another window */
        if (win && !is_map && nit) { if (a_down) { wnx_input_button(1, 0); a_down = 0; } if (drag) { wnx_input_button(1, 0); drag = 0; } }
        if (is_map && active) wnx_input_moveto((int)(W / 2), (int)(H * 0.45f));     /* the pointer starts in the middle */
        win = top; win_scr = scr; settle = 15;
        si = -1; sel = 0;
        if (!is_map && nit) { active = 1; si = first_item(); }
        else active = 0;
    } else if (!is_map && nit && (active || !layout_sum)) {
        if (si < 0) si = (is_list && now < reset_until) || !sel ? first_item() : closest_item(sel_x, sel_y);
        else if (is_list && sum != layout_sum && now < reset_until && !a_down) si = first_item();
        if (si >= 0 && !active) active = 1;
    } else if (is_map && si < 0 && active) active = 0;
    if (settle > 0) {
        if (nit || is_map) settle--;     /* a conversation's choices come some frames after its window */
        if (step || hit[PB_A]) settle = 0;
        else if (!is_map && nit) { active = 1; si = first_item(); }
    }
    if (sum != layout_sum && now < reset_until) reset_until = 0;
    layout_sum = sum;

    /* L / R: the options' tabs */
    if (is_opt && ntabs > 1 && (hit[PB_LB] || hit[PB_RB])) {
        click_at(tabs[(tab_now + (hit[PB_RB] ? 1 : ntabs - 1)) % ntabs]);
        hit[PB_LB] = hit[PB_RB] = 0;
    }
    /* L / R from a slider: to the panel on that side (left / right move the slider) */
    if (!is_map && active && !drag && si >= 0 && (it[si].kind == K_SLIDER || it[si].kind == K_COMBO) && (hit[PB_LB] || hit[PB_RB])) {
        int n = nearest(it[si].x0, it[si].y0, it[si].x1, it[si].y1, hit[PB_LB] ? 3 : 1, si);
        if (n >= 0) si = n;
        hit[PB_LB] = hit[PB_RB] = 0;
    }

    /* L / R in the inventory: to the other side's things, what is worn, one's own bag */
    if (is_inv && active && si >= 0 && !clk && !a_down && (hit[PB_LB] || hit[PB_RB])) {
        int to = panel(&it[si]) + (hit[PB_RB] ? 1 : -1), n = -1;
        for (int i = 0; i < nit; i++)
            if (it[i].kind == K_SLOT && it[i].vis && panel(&it[i]) == to) {
                float d = fabsf(it[i].cy - it[si].cy) * 4 + fabsf(it[i].cx - it[si].cx);
                if (n < 0 || d < fabsf(it[n].cy - it[si].cy) * 4 + fabsf(it[n].cx - it[si].cx)) n = i;
            }
        if (n >= 0) si = n;
        hit[PB_LB] = hit[PB_RB] = 0;
    }
    if (to_load && !--to_load) {
        int n = -1;
        for (int i = 0; i < nit; i++) if (it[i].cy > H * 0.8f && (n < 0 || it[i].cx > it[n].cx)) n = i;
        if (n >= 0 && active) si = n;
    }
    /* moving it */
    if (step && nit && !a_down && !clk) {
        if (!active) {
            active = 1;
            si = closest_item(is_map ? (dir == 3 ? W : 0) : (float)cx, (float)cy);
            if (is_map && dir == 1) si = closest_item(0, H);
        } else if (si >= 0 && it[si].kind == K_SLIDER && (dir == 1 || dir == 3)) {
            /* the slider's handle is dragged below */
        } else if (si >= 0 && it[si].kind == K_COMBO && (dir == 1 || dir == 3)) {
            click_at(child(it[si].w, dir == 1));     /* its left / right arrow */
        } else if (si >= 0) {
            int n = nearest(it[si].x0, it[si].y0, it[si].x1, it[si].y1, dir, si);
            if (n < 0 && (dir == 0 || dir == 2) && !is_map && !is_inv) {     /* round to the other end of the column */
                const item *t = &it[si];
                float far = 0;
                for (int i = 0; i < nit; i++) {
                    if (!one_list && (it[i].x0 > t->x1 || it[i].x1 < t->x0)) continue;
                    float d = dir == 0 ? it[i].cy - t->cy : t->cy - it[i].cy;
                    if (d > far) { far = d; n = i; }
                }
            }
            if (n >= 0) si = n;
            step = 0;     /* the same press does not also move a slider it came to */
        }
    }

    /* a slider: left / right take its handle and move it: one step for a tap, on and on while held */
    int on_slider = active && si >= 0 && it[si].kind == K_SLIDER;
    if (!drag && on_slider && step && (dir == 1 || dir == 3)) {
        drag = 1; drag_dir = dir == 1 ? 1 : -1;
        drag_x = px(slider_x(it[si].w));
        put(drag_x, it[si].cy);
    } else if (drag) {
        drag++;
        if (!on_slider) { wnx_input_button(1, 0); drag = 0; }
        else {
            const item *t = &it[si];
            float pad = rf(t->w + 0x318), xl = px(rf(t->w + 0x1a4) + pad), xr = px(rf(t->w + 0x1a4) + rf(t->w + 0x1b4) - pad);
            int held = drag_dir == (dir == 1 ? 1 : dir == 3 ? -1 : 0);
            float v = drag == 5 ? (xr - xl) * 0.04f : drag > 26 && held ? (xr - xl) * 0.55f * dt : 0;
            if (drag == 3) wnx_input_button(1, 1);
            if (v > 0) {
                drag_x += drag_dir * v;
                if (drag_x < xl) drag_x = xl;
                if (drag_x > xr) drag_x = xr;
                put(drag_x, t->cy);
            }
            if (drag > 7 && !held) { wnx_input_button(1, 0); drag = 0; }
        }
    }

    if (clk) {
        if (clk == 1) put(clk_x, clk_y);
        else if (clk == 3) { wnx_input_button(1, 1); if (!is_list) reset_until = 0; }
        else if (clk == 6) wnx_input_button(1, 0);
        if (++clk > 7) {
            clk = 0;
            if (clk_n) { uint64_t w = clk_q[0]; clk_q[0] = clk_q[1]; clk_q[1] = clk_q[2]; clk_n--; click_at(w); }
        }
        if (si >= 0) { sel = it[si].w; sel_x = it[si].cx; sel_y = it[si].cy; fr[0] = it[si].x0; fr[1] = it[si].y0; fr[2] = it[si].x1; fr[3] = it[si].y1; fr_on = it[si].kind != K_BTN; }
    } else if (active && si >= 0) {
        item *t = &it[si];
        sel = t->w; sel_x = t->cx; sel_y = t->cy;
        if (!t->vis && t->scr) {     /* scroll it into view: the wheel over the list */
            static uint32_t next;
            float sx = rf(t->scr + 0x1a4), sy = rf(t->scr + 0x1a8), ex = rf(t->scr + 0x1b4), ey = rf(t->scr + 0x1b8);
            put(px(sx + ex / 2), py(sy + ey / 2));
            if ((int32_t)(now - next) >= 0) { next = now + 40; wnx_input_wheel(t->cy < py(sy + ey / 2) ? 1 : -1); }
        } else if (!drag) {
            float x = t->kind == K_SLIDER ? px(slider_x(t->w)) : t->kind == K_CHECK && child(t->w, 0) ? mid_x(child(t->w, 0)) : t->cx;
            if ((int)x != set_x || (int)t->cy != set_y) { put(x, t->cy); if (a_wait) a_wait = 3; }
            fr[0] = t->x0; fr[1] = t->y0; fr[2] = t->x1; fr[3] = t->y1;
            fr_on = t->kind != K_BTN || t->x1 - t->x0 < W * 0.05f || t->y1 - t->y0 > H * 0.12f;
        } else { fr[0] = t->x0; fr[1] = t->y0; fr[2] = t->x1; fr[3] = t->y1; fr_on = 1; }
    } else if (!nit && !is_map && top) {     /* nothing to choose (a text to read): no arrow, A clicks */
        static uint64_t seen;
        if (seen != top || active) { seen = top; set_x = cx; set_y = cy; active = 1; }
        sel = 0;
    }

    /* A */
    if (hit[PB_A] && active && si >= 0 && it[si].kind == K_COMBO) { if (!clk) click_at(child(it[si].w, 1)); }     /* the next choice */
    else if (hit[PB_A] && !a_down && !a_wait && !drag && !ctrl_seq && !clk) a_wait = 2;
    if (a_wait && !--a_wait) { wnx_input_button(1, 1); a_down = 1; a_hold = 0; reset_until = now + 1500; }
    else if (a_down) { a_hold++; if (!cur[PB_A] && a_hold >= 2) {
        wnx_input_button(1, 0); a_down = 0; reset_until = now + 1500;
        if (!strcmp(scr, "16Load_save_window") && si >= 0 && it[si].cy < H * 0.8f) to_load = 12;     /* a slot chosen: on to Load / Save */
    } }
    ps->b[PB_A] = 0;
    /* B: back */
    if (hit[PB_B] && !esc_n) {
        if (is_map) { if (active) { active = 0; sel = 0; wnx_input_moveto((int)(W / 2), (int)(H * 0.45f)); } else { map_home(); wnx_input_moveto((int)(W / 2), (int)(H * 0.45f)); } }
        else if (is_opt && done_btn) click_at(done_btn);     /* the options do not close with Escape */
        else if (!strcmp(scr, "11Menu_window")) { int n = back_choice(1); if (n < 0 && nit == 1) n = 0 /* a page with nothing but "Continue..." */; if (n >= 0 && !clk && !a_down) { click_at(it[n].w); reset_until = now + 1500; } }
        else if (!is_inv && strcmp(scr, "15Tactical_window") && back_choice(0) >= 0) { if (!clk && !a_down) click_at(it[back_choice(0)].w); }     /* some screens ignore Escape */
        else {
            if (is_inv && !a_down && !clk && !ctrl_seq) {     /* Escape is refused while a deal is open: on to "Return", which closes it */
                int n = -1;
                for (int i = 0; i < nit; i++) if (it[i].kind == K_BTN && (n < 0 || it[i].cy > it[n].cy)) n = i;
                if (n >= 0 && active) { sel = it[n].w; sel_x = it[n].cx; sel_y = it[n].cy; }
            }
            esc_key = strcmp(scr, "15Tactical_window") ? SC_ESC : 42 /* Backspace closes the tactical map */; wnx_input_key(esc_key, 1); esc_n = 4; reset_until = now + 1500; }
    }
    ps->b[PB_B] = 0;
    if (!is_map) {
        /* X on an item of the inventory: give / take */
        if (active && si >= 0 && it[si].kind == K_SLOT) {
            if (hit[PB_X] && !ctrl_seq && !a_down) { wnx_input_key(SC_LCTRL, 1); ctrl_seq = 1; }
            ps->b[PB_X] = 0;
            /* Y: put it on / take it off. Click it, the place it belongs, and its old place (for what was there, or for
               the thing itself when the game says no) */
            if (hit[PB_Y] && is_inv && !clk && !a_down && !ctrl_seq) equip(&it[si]);
            ps->b[PB_Y] = 0;
        }
        /* L / R: the list under the selection by a page */
        if (hit[PB_LB]) wnx_input_wheel(3);
        if (hit[PB_RB]) wnx_input_wheel(-3);
        ps->b[PB_LB] = ps->b[PB_RB] = ps->b[PB_LT] = ps->b[PB_RT] = 0;     /* the triggers do not click here */
    } else {
        /* RT: time runs fast while it is held */
        if (cur[PB_RT] && !fast) { fast = 1; wnx_input_key(SC_LCTRL, 1); wnx_input_key(SC_SPACE, 1); }
        else if (!cur[PB_RT] && fast) { fast = 0; wnx_input_key(SC_LCTRL, 0); wnx_input_key(SC_SPACE, 0); }
        ps->b[PB_RT] = 0;
    }
}

static void dump(FILE *f, uint64_t w, int depth) {
    int cont;
    const char *n = cls(w, &cont);
    uint32_t fl = r32(w + 0x1c4);
    fprintf(f, "%*s%s abs %.3f,%.3f rel %.3f,%.3f size %.3f,%.3f off %.3f,%.3f flags %x text %d '%.60s'\n", depth * 2, "", n, rf(w + 0x1a4), rf(w + 0x1a8),
            rf(w + 0x1ac), rf(w + 0x1b0), rf(w + 0x1b4), rf(w + 0x1b8), rf(w + 0x1bc), rf(w + 0x1c0), fl, (int)r32(w + 0x244), r64(w + 0x238) ? (const char *)(uintptr_t)r64(w + 0x238) : "");
    if (!cont || depth > 8) return;
    uint64_t b = r64(w + 0x3b0), e = r64(w + 0x3b8);
    if (e < b || (e - b) > 8 * 2000) return;
    for (uint64_t p = b; p < e; p += 8) dump(f, r64(p), depth + 1);
}

#ifndef __SWITCH__
void wnx_uinav_cmd(void);
#endif
void wnx_uinav_frame(void) {
#ifndef __SWITCH__
    wnx_uinav_cmd();
#endif
    static int every = -1, n;
    if (every < 0) { const char *e = getenv("WN_UIDUMP"); every = e ? atoi(e) : 0; }
    if (!every || ++n % every) return;
    uint64_t wm = (uint64_t)(uintptr_t)S(WM);
    uint64_t b = r64(wm), e = r64(wm + 8);
    fprintf(stderr, "[ui] frame %d: %d windows, focus %llx, screen %d x %d\n", n, (int)((e - b) / 8), (unsigned long long)r64(wm + 0x18),
            (int)r32(wm + 0xc38), (int)r32(wm + 0xc3c));
    if (e > b) dump(stderr, r64(e - 8), 1);
    fflush(stderr);
}

#ifndef __SWITCH__
#include <SDL2/SDL.h>
#include <unistd.h>
int wnx_SDL_GetDisplayBounds(int i, SDL_Rect *r) { return SDL_GetDisplayBounds(i, r); }
void wnx_input_tap(int x, int y);
void wnx_input_rtap(int x, int y);
void wnx_input_moveto(int x, int y);
void wnx_input_move(int dx, int dy);
void wnx_input_key(int sc, int down);
void wnx_input_text(const char *t);
int wnx_input_relative(void);
/* host test builds: WN_CMD=<file>: commands written there run one per frame (the file is removed when read) */
void wnx_uinav_cmd(void) {
    static const char *path; static int init;
    static char buf[8192], *cur; static int wait_n;
    static int keyup_sc, keyup_n, joyup_b = -1, joyup_n;
    if (!init) { init = 1; path = getenv("WN_CMD"); }
    if (!path) return;
    if (keyup_n && !--keyup_n) wnx_input_key(keyup_sc, 0);
    if (joyup_n && !--joyup_n) { SDL_Event e; memset(&e, 0, sizeof e); e.type = SDL_JOYBUTTONUP; e.jbutton.button = (uint8_t)joyup_b; SDL_PushEvent(&e); }
    if (wait_n > 0) { wait_n--; return; }
    if (!cur || !*cur) {
        FILE *f = fopen(path, "r");
        if (!f) return;
        size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f); unlink(path); cur = buf;
    }
    char *nl = strchr(cur, '\n'); char line[256];
    size_t len = nl ? (size_t)(nl - cur) : strlen(cur);
    snprintf(line, sizeof line, "%.*s", (int)(len < 255 ? len : 255), cur);
    cur += len + (nl ? 1 : 0);
    char c[16] = "", a[200] = ""; int x = 0, y = 0;
    sscanf(line, "%15s %199[^\n]", c, a); sscanf(a, "%d %d", &x, &y);
    if (!strcmp(c, "tap")) wnx_input_tap(x, y);
    else if (!strcmp(c, "rtap")) wnx_input_rtap(x, y);
    else if (!strcmp(c, "moveto")) wnx_input_moveto(x, y);
    else if (!strcmp(c, "move")) wnx_input_move(x, y);
    else if (!strcmp(c, "text")) wnx_input_text(a);
    else if (!strcmp(c, "wait")) wait_n = x;
    else if (!strcmp(c, "key")) { keyup_sc = SDL_GetScancodeFromName(a); wnx_input_key(keyup_sc, 1); keyup_n = 4; wait_n = 6; }
    else if (!strcmp(c, "down")) wnx_input_key(SDL_GetScancodeFromName(a), 1);
    else if (!strcmp(c, "up")) wnx_input_key(SDL_GetScancodeFromName(a), 0);
    else if (!strcmp(c, "joy") || !strcmp(c, "jdown") || !strcmp(c, "jup")) {
        SDL_Event e; memset(&e, 0, sizeof e); e.type = c[1] == 'u' ? SDL_JOYBUTTONUP : SDL_JOYBUTTONDOWN; e.jbutton.button = (uint8_t)x; SDL_PushEvent(&e);
        if (c[1] == 'o') { joyup_b = x; joyup_n = y > 0 ? y : 4; wait_n = joyup_n + 3; }
    } else if (!strcmp(c, "axis")) { SDL_Event e; memset(&e, 0, sizeof e); e.type = SDL_JOYAXISMOTION; e.jaxis.axis = (uint8_t)x; e.jaxis.value = (int16_t)y; SDL_PushEvent(&e); }
    else if (!strcmp(c, "dump")) {
        FILE *f = fopen(a[0] ? a : "/tmp/ui.txt", "w");
        uint64_t wm = (uint64_t)(uintptr_t)S(WM), b = r64(wm), e = r64(wm + 8);
        fprintf(f, "windows %d relative %d focus %llx mouse %.3f,%.3f aspect flags %d %d %d\n", (int)((e - b) / 8), wnx_input_relative(), (unsigned long long)r64(wm + 0x18),
                rf(wm + 0x20), rf(wm + 0x24), *(uint8_t *)(uintptr_t)(wm + 0x4ea0), *(uint8_t *)(uintptr_t)(wm + 0x4ea1), *(uint8_t *)(uintptr_t)(wm + 0x4ea2));
        fprintf(f, "screen %s nav active %d map %d items %d sel %llx at %.0f,%.0f frame %d\n", screen_name(), active, is_map, nit, (unsigned long long)sel, sel_x, sel_y, fr_on);
        if (is_map) {
            uint64_t g = 0, m = map_cam(&g);
            if (m) fprintf(f, "cam at %.2f,%.2f angle %.3f distance %.2f follow %d hover type %d id %d pointer %.0f,%.0f\n", rf(m + 0x43c), rf(m + 0x440), rf(m + 0x45c), rf(m + 0x464),
                           (int)*(uint8_t *)(uintptr_t)(g + 0x748), (int)r32((uint64_t)(uintptr_t)S(0x19dcd30)), (int)r32((uint64_t)(uintptr_t)S(0x19dcd2c)), rf(wm + 0x20) * W, rf(wm + 0x24));
        }
        fprintf(f, "orders on %d group %d line %d of %d\n", ord_on, ord_grp, ord_sel, ord_n);
        if (!strcmp(screen_name(), "16Inventory_window"))
            for (int i = 0; i < nit; i++) if (it[i].kind == K_SLOT) {
                int blk, n = bag_slot(it[i].w, &blk), wn = n < 0 ? worn_slot(it[i].w) : -1;
                uint64_t tr = inv_troop(n < 0 ? 0 : blk);
                int32_t id = !tr || (n < 0 && wn < 0) ? -9 : (int32_t)r32(tr + (n < 0 ? 0x1008 + 8 * wn : 0x2f0 + 8 * n));
                if (id != -1) fprintf(f, "slot side %d bag %d worn %d item %d type %d\n", blk, n, wn, id, id >= 0 ? item_type(id) : -1);
            }
        for (uint64_t p = b; p < e; p += 8) dump(f, r64(p), 0);
        fclose(f);
    } else if (!strcmp(c, "quit")) _exit(0);
}
#endif
