/* The controls: the saved choice (sdmc:/switch/warband/controls.txt: layout, face buttons by position or by
 * label, mouse speed; an edited layout in controls.vdf) and what the launcher (wn_nx_launcher.c) shows and
 * changes. Layouts: the built-in one (Valve's "Keyboard (WASD) and Mouse"), the same with the d-pad giving the
 * army orders (F1-F4: up = movement orders, then up again = hold, right = follow, down = charge), the layout
 * edited in the launcher, and every Steam controller configuration (.vdf) in sdmc:/switch/warband/controls/. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __SWITCH__
#include <switch.h>
#endif
#include "wn_nx_pad.h"

#ifdef __SWITCH__
#define DIR_ "sdmc:/switch/warband/"
#else
#define DIR_ ""
#endif
static char cfg_path[320], vdf_path[320], dir_path[256];

int wnx_buttons_by_label;      /* wn_nx_input.c: 1 = Switch A is Xbox A (label), 0 = by position */
static char layout[300] = "default";      /* "default", "orders", "edited" or a file in controls/ */
static int mouse_pct = 100, edited, aa_mode = 2, tex_smooth = 0, hd_tex = 1;

static void paths(void) {
    const char *d = getenv("WN_CONTROLS_DIR");      /* Linux test builds */
    snprintf(dir_path, sizeof dir_path, "%s", d ? d : DIR_);
    snprintf(cfg_path, sizeof cfg_path, "%scontrols.txt", dir_path);
    snprintf(vdf_path, sizeof vdf_path, "%scontrols.vdf", dir_path);
}

extern int wnx_nav_on;     /* wn_nx_uinav.c */
extern int wnx_touch_drag, wnx_gyro_pct, wnx_gyro_sx, wnx_gyro_sy;      /* wn_nx_input.c */
static void read_cfg(void) {
    FILE *f = fopen(cfg_path, "r");
    if (!f) return;
    char l[300];
    int aa = -1, ts = -1, gfx = 0, lcombo = 1, list = 0;
    pad_combo_defaults();
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        if (!strncmp(l, "layout=", 7)) snprintf(layout, sizeof layout, "%.200s", l + 7);
        else if (!strncmp(l, "buttons=", 8)) wnx_buttons_by_label = !strcmp(l + 8, "label");
        else if (!strncmp(l, "mouse=", 6)) mouse_pct = atoi(l + 6);
        else if (!strncmp(l, "aa=", 3)) aa = atoi(l + 3);
        else if (!strncmp(l, "texsmooth=", 10)) ts = atoi(l + 10);
        else if (!strncmp(l, "gfx=", 4)) gfx = atoi(l + 4);
        else if (!strncmp(l, "hd=", 3)) hd_tex = atoi(l + 3) != 0;
        else if (!strncmp(l, "menunav=", 8)) wnx_nav_on = atoi(l + 8) != 0;
        else if (!strncmp(l, "touch=", 6)) wnx_touch_drag = atoi(l + 6) != 0;
        else if (!strncmp(l, "gyro=", 5)) wnx_gyro_pct = atoi(l + 5);
        else if (!strncmp(l, "gyro_x=", 7)) wnx_gyro_sx = atoi(l + 7) < 0 ? -1 : 1;
        else if (!strncmp(l, "gyro_y=", 7)) wnx_gyro_sy = atoi(l + 7) < 0 ? -1 : 1;
        else if (!strncmp(l, "lcombo=", 7)) lcombo = atoi(l + 7) != 0;     /* rc5: L combos on / off */
        else if (!strncmp(l, "combos=", 7) || !strncmp(l, "combo=", 6)) {     /* combo=l+up,battle,key_press 1 */
            if (!list) { list = 1; pad_combo_clear(); }
            char m[16], b[16], w[16], act[64];
            if (l[5] == '=' && sscanf(l + 6, "%15[^+]+%15[^,],%15[^,],%63[^\n]", m, b, w, act) == 4)
                pad_combo_set(pad_combo_count(), pad_btn_from_token(m), pad_btn_from_token(b),
                              !strcmp(w, "battle") ? PC_BATTLE : !strcmp(w, "menus") ? PC_MENUS : PC_ALWAYS, act);
        }
    }
    fclose(f);
    if (!list && !lcombo) pad_combo_clear();
    if (gfx >= 2) {      /* graphics settings of before (FXAA + smoothing by default) are not taken: MSAA now */
        if (aa >= 0) aa_mode = aa;
        if (ts >= 0) tex_smooth = ts;
    }
}
static void write_cfg(void) {
    FILE *f = fopen(cfg_path, "w");
    if (!f) return;
    fprintf(f, "layout=%s\nbuttons=%s\nmouse=%d\naa=%d\ntexsmooth=%d\ngfx=2\nhd=%d\nmenunav=%d\ntouch=%d\ngyro=%d\ngyro_x=%d\ngyro_y=%d\ncombos=%d\n", layout, wnx_buttons_by_label ? "label" : "position", mouse_pct, aa_mode, tex_smooth, hd_tex, wnx_nav_on, wnx_touch_drag, wnx_gyro_pct, wnx_gyro_sx, wnx_gyro_sy, pad_combo_count());
    for (int i = 0, m, b, w; i < pad_combo_count(); i++) {
        const char *act;
        pad_combo_get(i, &m, &b, &w, &act);
        fprintf(f, "combo=%s+%s,%s,%s\n", pad_btn_token(m), pad_btn_token(b), w == PC_BATTLE ? "battle" : w == PC_MENUS ? "menus" : "always", act);
    }
    fclose(f);
}

static void orders(void) {
    pad_item_set(PAD_UP, "key_press F1, Orders: movement");
    pad_item_set(PAD_RIGHT, "key_press F2, Orders: formation");
    pad_item_set(PAD_DOWN, "key_press F3, Orders: fire");
    pad_item_set(PAD_LEFT, "key_press F4, Orders: other");
}

/* the layout named by `layout` */
static void load(void) {
    edited = 0;
    char p[600];
    int ok = 0;
    if (!strcmp(layout, "edited")) ok = pad_load_file(vdf_path);
    else if (strcmp(layout, "default") && strcmp(layout, "orders")) {
        snprintf(p, sizeof p, "%scontrols/%s", dir_path, layout);
        ok = pad_load_file(p);
    }
    if (!ok) {
        pad_load_text(pad_default_vdf, "built in");
        if (!strcmp(layout, "orders")) orders();
        else if (strcmp(layout, "default")) snprintf(layout, sizeof layout, "default");
    }
    if (mouse_pct < 25) mouse_pct = 25;
    if (mouse_pct > 400) mouse_pct = 400;
    pad_mouse_scale = mouse_pct / 100.0f;
}

/* names of the buttons as printed on the Switch controller, per item */
static const char *item_name(int i) {
    static const char *const pos[PAD_ITEMS] = {"B (bottom)", "A (right)", "Y (left)", "X (top)", "D-pad up", "D-pad right",
        "D-pad down", "D-pad left", "L", "R", "ZL", "ZR", "-", "+", "Left stick click", "Right stick click", "Left stick", "Right stick"};
    static const char *const lab[4] = {"A", "B", "X", "Y"};
    return wnx_buttons_by_label && i < 4 ? lab[i] : pos[i];
}

/* the actions offered for a button (Steam binding text, shown name) */
static const char *const acts[][2] = {
    {"", "(nothing)"}, {"mouse_button LEFT", "Mouse left"}, {"mouse_button RIGHT", "Mouse right"},
    {"mouse_button MIDDLE", "Mouse middle"}, {"mouse_wheel SCROLL_UP", "Wheel up"}, {"mouse_wheel SCROLL_DOWN", "Wheel down"},
    {"controller_action SHOW_KEYBOARD", "Switch keyboard"},
    {"key_press ESCAPE", "Escape - menu"}, {"key_press TAB", "Tab - leave / scores"}, {"key_press SPACE", "Space - jump"}, {"key_press RETURN", "Enter"},
    {"key_press BACKSPACE", "Backspace"}, {"key_press LEFT_SHIFT", "Shift - zoom"}, {"key_press LEFT_CONTROL", "Ctrl"},
    {"key_press LEFT_ALT", "Alt"}, {"key_press UP_ARROW", "Up arrow"}, {"key_press DOWN_ARROW", "Down arrow"},
    {"key_press LEFT_ARROW", "Left arrow"}, {"key_press RIGHT_ARROW", "Right arrow"},
    {"key_press F1", "F1 - orders: movement"}, {"key_press F2", "F2 - orders: formation"}, {"key_press F3", "F3 - orders: fire"}, {"key_press F4", "F4"}, {"key_press F5", "F5"},
    {"key_press F6", "F6"}, {"key_press F7", "F7"}, {"key_press F8", "F8"}, {"key_press F9", "F9"}, {"key_press F10", "F10"},
    {"key_press F11", "F11"}, {"key_press F12", "F12"},
    {"key_press 1", "1"}, {"key_press 2", "2"}, {"key_press 3", "3"}, {"key_press 4", "4"}, {"key_press 5", "5"},
    {"key_press 6", "6"}, {"key_press 7", "7"}, {"key_press 8", "8"}, {"key_press 9", "9"}, {"key_press 0", "0"},
    {"key_press A", "A"}, {"key_press B", "B"}, {"key_press C", "C - character"}, {"key_press D", "D"}, {"key_press E", "E - kick"},
    {"key_press F", "F - use / talk"}, {"key_press G", "G - drop weapon"}, {"key_press H", "H"}, {"key_press I", "I - inventory"}, {"key_press J", "J"},
    {"key_press K", "K"}, {"key_press L", "L"}, {"key_press M", "M"}, {"key_press N", "N"}, {"key_press O", "O"},
    {"key_press P", "P - party"}, {"key_press Q", "Q - quests"}, {"key_press R", "R"}, {"key_press S", "S"}, {"key_press T", "T"},
    {"key_press U", "U"}, {"key_press V", "V"}, {"key_press W", "W"}, {"key_press X", "X - weapon mode"}, {"key_press Y", "Y"},
    {"key_press Z", "Z"}};
#define NACTS (int)(sizeof acts / sizeof acts[0])

/* "key_press SPACE, Jump" -> "Space (Jump)" */
static const char *pretty(const char *b, char *buf, size_t n) {
    if (!*b) return "(nothing)";
    if (!strcmp(b, "keys")) return "keys (W A S D / arrows)";
    if (!strcmp(b, "mouse")) return "mouse";
    char head[48];
    snprintf(head, sizeof head, "%s", b);
    char *comma = strchr(head, ',');
    if (comma) *comma = 0;
    const char *label = strchr(b, ',');
    const char *name = head;
    for (int i = 0; i < NACTS; i++) if (!strcasecmp(acts[i][0], head)) name = acts[i][1];
    if (!strncmp(name, "key_press ", 10)) name += 10;
    if (label && !strstr(name, " - ")) { while (*++label == ' ') {} snprintf(buf, n, "%s - %s", name, label); }
    else snprintf(buf, n, "%s", name);
    return buf;
}

/* the layouts to choose from: "default", "orders", "edited" (if saved before) and controls/ *.vdf */
static int list_layouts(char names[][128], int max) {
    int n = 0;
    snprintf(names[n++], 128, "default");
    snprintf(names[n++], 128, "orders");
    FILE *f = fopen(vdf_path, "r");
    if (f) { fclose(f); snprintf(names[n++], 128, "edited"); }
    char d[300];
    snprintf(d, sizeof d, "%scontrols", dir_path);
    DIR *dir = opendir(d);
    struct dirent *e;
    while (dir && (e = readdir(dir)) && n < max) {
        size_t l = strlen(e->d_name);
        if (l > 4 && !strcasecmp(e->d_name + l - 4, ".vdf")) snprintf(names[n++], 128, "%s", e->d_name);
    }
    if (dir) closedir(dir);
    return n;
}
static const char *layout_name(const char *l) {
    return !strcmp(l, "default") ? "Steam: Keyboard (WASD) and Mouse" : !strcmp(l, "orders") ? "Steam WASD + d-pad: army orders" :
           !strcmp(l, "edited") ? "My layout (edited here)" : l;
}


/* ---------------------------------------------------------------- for the launcher (wn_nx_setup.h) */
void ctl_init(void) {
    static int done;
    if (done) return;
    done = 1;
    paths();
    read_cfg();
    load();
    fprintf(stderr, "[wn] controls: %s, buttons by %s, mouse %d%%, %d combos\n", layout_name(layout), wnx_buttons_by_label ? "label" : "position", mouse_pct, pad_combo_count());
}
int ctl_layouts(char names[][128], int max) { return list_layouts(names, max); }
const char *ctl_layout(void) { return layout; }
const char *ctl_layout_name(const char *l) { return layout_name(l); }
void ctl_set_layout(const char *l) { snprintf(layout, sizeof layout, "%s", l); load(); }
int ctl_mouse(void) { return mouse_pct; }
void ctl_set_mouse(int pct) {
    mouse_pct = pct < 25 ? 25 : pct > 400 ? 400 : pct;
    pad_mouse_scale = mouse_pct / 100.0f;
}
const char *ctl_item_name(int item) { return item_name(item); }
const char *ctl_item_action(int item, char *buf, size_t n) { return pretty(pad_item_binding(item), buf, n); }
int ctl_nacts(int item) { return item == PAD_LSTICK || item == PAD_RSTICK ? 3 : NACTS; }
const char *ctl_act_name(int item, int i) {
    static const char *const sticks[3] = {"Mouse (cursor / looking around)", "Keys: W A S D (left stick) / arrows (right)", "(nothing)"};
    return item == PAD_LSTICK || item == PAD_RSTICK ? sticks[i] : acts[i][1];
}
int ctl_act_current(int item) {
    const char *b = pad_item_binding(item);
    if (item == PAD_LSTICK || item == PAD_RSTICK) return !strcmp(b, "mouse") ? 0 : !strcmp(b, "keys") ? 1 : 2;
    char head[48];
    snprintf(head, sizeof head, "%s", b);
    if (strchr(head, ',')) *strchr(head, ',') = 0;
    for (int i = 0; i < NACTS; i++) if (!strcasecmp(acts[i][0], head)) return i;
    return 0;
}
void ctl_set_act(int item, int i) {
    static const char *const sticks[3] = {"mouse", "keys", ""};
    pad_item_set(item, item == PAD_LSTICK || item == PAD_RSTICK ? sticks[i] : acts[i][0]);
    edited = 1;
}
static int combos_changed;
void ctl_combos_changed(void) { combos_changed = 1; }
int ctl_edited(void) { return edited || combos_changed; }

/* combos: their actions ("hold" ones first; a click combo has only those) */
static const char *const holds[][2] = {{"hold LEFT_CONTROL", "Ctrl + its own action"}, {"hold LEFT_SHIFT", "Shift + its own action"},
                                       {"hold LEFT_ALT", "Alt + its own action"}};
#define NHOLDS 3
int ctl_combo_nacts(int btn) { return btn == PB_CLICK ? NHOLDS : NHOLDS + NACTS; }
const char *ctl_combo_act_name(int i) { return i < NHOLDS ? holds[i][1] : acts[i - NHOLDS][1]; }
const char *ctl_combo_act_bind(int i) { return i < NHOLDS ? holds[i][0] : acts[i - NHOLDS][0]; }
int ctl_combo_act_index(const char *act) {
    for (int i = 0; i < NHOLDS; i++) if (!strcmp(holds[i][0], act)) return i;
    char head[48];
    snprintf(head, sizeof head, "%s", act);
    if (strchr(head, ',')) *strchr(head, ',') = 0;
    for (int i = 0; i < NACTS; i++) if (!strcasecmp(acts[i][0], head)) return NHOLDS + i;
    return -1;
}
const char *ctl_combo_act_text(const char *act, char *buf, size_t n) {
    for (int i = 0; i < NHOLDS; i++) if (!strcmp(holds[i][0], act)) return holds[i][1];
    return pretty(act, buf, n);
}

/* the picture (wn_nx_post.c): anti-aliasing 0 off, 1 FXAA, 2 MSAA 4x; texture smoothing (LOD bias +0.5) */
int ctl_aa(void) { return aa_mode; }
void ctl_set_aa(int v) { aa_mode = (v + 3) % 3; }
int ctl_tex_smooth(void) { return tex_smooth; }
void ctl_set_tex_smooth(int v) { tex_smooth = v != 0; }
int wnx_aa_mode(void) { ctl_init(); return aa_mode; }

/* HD textures: the game takes TexturesHD/ when that folder is next to it (as on the PC). The card keeps it as
 * TexturesHD.off when they are off; the choice renames it before the game starts. 0: not on the card, 1: off, 2: on */
static int hd_folder(void) {
#ifdef __SWITCH__
    struct stat st;
    if (!stat(DIR_ "TexturesHD", &st)) return 2;
    if (!stat(DIR_ "TexturesHD.off", &st)) return 1;
#endif
    return 0;
}
int ctl_hd(void) { return hd_tex; }
int ctl_hd_available(void) { return hd_folder() != 0; }
void ctl_set_hd(int on) { hd_tex = on != 0; }
void ctl_apply_hd(void) {
#ifdef __SWITCH__
    int f = hd_folder();
    if (hd_tex && f == 1 && rename(DIR_ "TexturesHD.off", DIR_ "TexturesHD")) fprintf(stderr, "[wn] HD textures: rename failed\n");
    if (!hd_tex && f == 2 && rename(DIR_ "TexturesHD", DIR_ "TexturesHD.off")) fprintf(stderr, "[wn] HD textures: rename failed\n");
    fprintf(stderr, "[wn] HD textures: %s\n", !f ? "not on the card" : hd_folder() == 2 ? "on" : "off");
    extern void wnx_dc_drop(void);
    wnx_dc_drop();
#endif
}
int wnx_tex_smooth(void) { ctl_init(); return tex_smooth; }
void ctl_save(void) {
    if (edited) {
        pad_save(vdf_path, "My layout");
        snprintf(layout, sizeof layout, "edited");
        edited = 0;
    }
    write_cfg();
}

/* at the start: the saved choice, then the launcher (wn_nx_launcher.c) */
void wnx_controls_setup(void) {
    static int done;
    if (done) return;      /* once: the input layer calls it too (Linux test builds start nothing else) */
    done = 1;
    ctl_init();
    extern void wnx_launcher(void);
    wnx_launcher();
    ctl_apply_hd();
}
