/* Input for the Switch. The game reads only the mouse and the keyboard (SDL_PollEvent, SDL_GetMouseState,
 * SDL_GetRelativeMouseState, SDL_GetKeyboardState); here touch and the controller are turned into those.
 *
 * The controller: a Steam Input layout (wn_nx_pad.c, a .vdf Steam controller configuration), with a menu set
 * while the game shows the cursor and the battle set while it holds the mouse (SDL_SetRelativeMouseMode), if
 * the layout has both. Touch = move + click; the Switch keyboard opens when an input field takes the focus.
 * The controller is taken away from the game: joystick events never reach it.
 * Touch: the cursor moves first, the button goes down one frame later and up two frames after that.
 * Frames are counted by drained SDL_PollEvent loops (the game drains the queue once per frame).
 *
 * Also built into the x86 nxabi test build. WN_TOUCHTEST injects input, entries separated by ';', times in
 * ms after the first poll:  t,x,y,ms (tap, window pixels)  a,axis,value,ms (joystick axis)
 * b,button,0|1,ms (joystick button)  p|m|r,x,y,ms (mouse press / move / release). WN_INPUT_DEBUG=1 logs mode changes and raw controller events. */
#include <SDL2/SDL.h>
#ifdef __SWITCH__
#include <switch.h>
#endif
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "wn_nx_pad.h"

/* SDL2 Switch joystick layout (libnx HidNpadButton order) */
enum { JB_A, JB_B, JB_X, JB_Y, JB_LSTICK, JB_RSTICK, JB_L, JB_R, JB_ZL, JB_ZR, JB_PLUS, JB_MINUS,
       JB_DLEFT, JB_DUP, JB_DRIGHT, JB_DDOWN, JB_N = 32 };
enum { AX_LX, AX_LY, AX_RX, AX_RY, AX_N = 6 };

#define QN 128
static SDL_Event q[QN];
static int qh, qt;
static int cx = 640, cy = 360, rdx, rdy;   /* virtual cursor, relative motion since the last query */
static uint32_t buttons;                   /* SDL_BUTTON_LMASK ... */
static unsigned frame;
static int inited, debug, relative;
static SDL_Joystick *joy;
static uint32_t last_ticks;
static int16_t axis[AX_N];
static uint8_t jbtn[JB_N];
static uint8_t vkeys[SDL_NUM_SCANCODES];   /* keys held by the controller */
static uint8_t keys[SDL_NUM_SCANCODES];    /* what SDL_GetKeyboardState returns */

typedef struct { unsigned frame; uint8_t button, down; } pend_t;
static pend_t pend[16];
static int npend;

static void push(const SDL_Event *e) {
    if ((qt + 1) % QN == qh) return;
    q[qt] = *e;
    qt = (qt + 1) % QN;
}

/* wn_nx_main.c on the Switch: SDL's window, or the size the deko3d build was given (it has no SDL window) */
void wnx_window_size(int *w, int *h) __attribute__((weak));
static void win_size(int *w, int *h) {
    if (wnx_window_size) { wnx_window_size(w, h); return; }
    SDL_Window *win = SDL_GL_GetCurrentWindow();
    *w = 1280; *h = 720;
    if (win) SDL_GetWindowSize(win, w, h);
}
void wnx_win_size(int *w, int *h) { win_size(w, h); }

/* relative motion (mouse look) is not clamped; the absolute position is */
static void move_by(int dx, int dy) {
    if (!dx && !dy) return;
    int w, h;
    win_size(&w, &h);
    int x = cx + dx, y = cy + dy;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > w - 1) x = w - 1;
    if (y > h - 1) y = h - 1;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_MOUSEMOTION;
    e.motion.timestamp = SDL_GetTicks();
    e.motion.x = x; e.motion.y = y;
    e.motion.xrel = relative ? dx : x - cx;
    e.motion.yrel = relative ? dy : y - cy;
    e.motion.state = buttons;
    rdx += e.motion.xrel; rdy += e.motion.yrel;
    cx = x; cy = y;
    push(&e);
}

static void move_to(int x, int y) { move_by(x - cx, y - cy); }

static void key(SDL_Scancode sc, int down);
static void button(uint8_t b, int down) {
    uint32_t m = SDL_BUTTON(b);
    if (down ? (buttons & m) : !(buttons & m)) return;
    if (down) pad_combo_click();     /* a click combo holds its key with the click (L + click = Ctrl + click, wn_nx_pad.c) */
    buttons = down ? buttons | m : buttons & ~m;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    e.button.timestamp = SDL_GetTicks();
    e.button.button = b;
    e.button.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.button.clicks = 1;
    e.button.x = cx; e.button.y = cy;
    push(&e);
}

static void wheel(int y) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_MOUSEWHEEL;
    e.wheel.timestamp = SDL_GetTicks();
    e.wheel.y = y;
    e.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
    push(&e);
}

static void key(SDL_Scancode sc, int down) {
    if (vkeys[sc] == (down ? 1 : 0)) return;
    vkeys[sc] = down ? 1 : 0;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.timestamp = SDL_GetTicks();
    e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.keysym.scancode = sc;
    e.key.keysym.sym = SDL_GetKeyFromScancode(sc);
    push(&e);
}

static void later(unsigned frames, uint8_t b, int down) {
    if (npend < 16) pend[npend++] = (pend_t){frame + frames, b, (uint8_t)down};
}

/* a tap: cursor there now, press next frame, release two frames later */
static void tap(int x, int y) {
    move_to(x, y);
    later(1, SDL_BUTTON_LEFT, 1);
    later(3, SDL_BUTTON_LEFT, 0);
}

static void init(void) {
    inited = 1;
    debug = getenv("WN_INPUT_DEBUG") != NULL;
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    if (SDL_InitSubSystem(SDL_INIT_JOYSTICK) == 0 && SDL_NumJoysticks() > 0) joy = SDL_JoystickOpen(0);
    fprintf(stderr, "[wn] input: touch + %s (%d axes, %d buttons)\n", joy ? SDL_JoystickName(joy) : "no joystick",
            joy ? SDL_JoystickNumAxes(joy) : 0, joy ? SDL_JoystickNumButtons(joy) : 0);
    last_ticks = SDL_GetTicks();
}

/* for the benchmark driver (wn_nx_bench.c) and the tour (wn_nx_tour.c) */
void wnx_input_tap(int x, int y) { tap(x, y); }
void wnx_input_rtap(int x, int y) { move_to(x, y); later(1, SDL_BUTTON_RIGHT, 1); later(3, SDL_BUTTON_RIGHT, 0); }
void wnx_input_move(int dx, int dy) { move_by(dx, dy); }
void wnx_input_moveto(int x, int y) { move_to(x, y); }
void wnx_input_wheel(int y) { wheel(y); }
void wnx_input_text(const char *t) {     /* one SDL_TEXTINPUT per character, right now */
    while (*t) {
        unsigned k = 1;
        while (t[k] && ((uint8_t)t[k] & 0xC0) == 0x80) k++;
        SDL_Event e;
        memset(&e, 0, sizeof e);
        e.type = SDL_TEXTINPUT;
        e.text.timestamp = SDL_GetTicks();
        memcpy(e.text.text, t, k);
        push(&e);
        t += k;
    }
}
void wnx_input_key(int sc, int down) { key((SDL_Scancode)sc, down); }
int wnx_input_relative(void) { return relative; }
void wnx_input_cursor(int *x, int *y) { *x = cx; *y = cy; }
void wnx_input_button(int b, int down) { button((uint8_t)b, down); }
void wnx_bench_frame(void) __attribute__((weak));

static void test_input(void) {
    static const char *p;
    static int started;
    static uint32_t t0;
    if (!started) { started = 1; p = getenv("WN_TOUCHTEST"); t0 = SDL_GetTicks(); }
    while (p && *p) {
        char k; int a, b, n = 0; unsigned t;
        if (sscanf(p, "%c,%d,%d,%u%n", &k, &a, &b, &t, &n) != 4) { p = NULL; break; }
        if (SDL_GetTicks() - t0 < t) break;
        SDL_Event e;     /* real SDL events, as the Switch delivers them */
        memset(&e, 0, sizeof e);
        if (k == 't') {
            int w, h;
            win_size(&w, &h);
            e.type = SDL_FINGERDOWN; e.tfinger.x = (float)a / w; e.tfinger.y = (float)b / h;
            SDL_PushEvent(&e);
            e.type = SDL_FINGERUP;
        } else if (k == 'p' || k == 'm' || k == 'r') {     /* mouse press / move / release (drags) */
            if (k != 'r') move_to(a, b);
            if (k != 'm') button(SDL_BUTTON_LEFT, k == 'p');
            fprintf(stderr, "[wn] test input %c %d %d at frame %u\n", k, a, b, frame);
            p += n;
            if (*p == ';') p++;
            continue;
        } else if (k == 'a') {
            e.type = SDL_JOYAXISMOTION; e.jaxis.axis = (uint8_t)a; e.jaxis.value = (int16_t)b;
        } else {
            e.type = b ? SDL_JOYBUTTONDOWN : SDL_JOYBUTTONUP; e.jbutton.button = (uint8_t)a;
        }
        SDL_PushEvent(&e);
        fprintf(stderr, "[wn] test input %c %d %d at frame %u\n", k, a, b, frame);
        p += n;
        if (*p == ';') p++;
    }
}

/* ---------------------------------------------------------------- the controller: a Steam Input layout
 * (wn_nx_pad.c), chosen on the controls screen at the start (wn_nx_setup.c). The Switch buttons stand for an
 * Xbox controller's by position (B bottom = Xbox A, A right = Xbox B, Y left = Xbox X, X top = Xbox Y) or by
 * label, as chosen there. */
static void io_key(int sc, int down) { key((SDL_Scancode)sc, down); }
static void io_button(int b, int down) { button((uint8_t)b, down); }
static void io_mouse(int dx, int dy) { move_by(dx, dy); }
static void open_keyboard(void);
static const pad_io pad_out = {io_key, io_button, wheel, io_mouse, open_keyboard};
void wnx_controls_setup(void);      /* wn_nx_setup.c: the saved choice (on the Switch already done at the start) */
extern int wnx_buttons_by_label;
void wnx_uinav_pad(pad_state *ps, int menu, float dt, uint32_t now) __attribute__((weak));     /* wn_nx_uinav.c */
int wnx_uinav_hides_cursor(void) __attribute__((weak));
int wnx_uinav_rect(float *r) __attribute__((weak));
static void controller(float dt) {
    static int loaded;
    if (!loaded) { loaded = 1; wnx_controls_setup(); }
    pad_state ps;
    memset(&ps, 0, sizeof ps);
    static const uint8_t from[PB_N] = {     /* Xbox position <- SDL Switch button */
        [PB_A] = JB_B, [PB_B] = JB_A, [PB_X] = JB_Y, [PB_Y] = JB_X, [PB_LB] = JB_L, [PB_RB] = JB_R, [PB_LT] = JB_ZL,
        [PB_RT] = JB_ZR, [PB_BACK] = JB_MINUS, [PB_START] = JB_PLUS, [PB_LS] = JB_LSTICK, [PB_RS] = JB_RSTICK,
        [PB_UP] = JB_DUP, [PB_DOWN] = JB_DDOWN, [PB_LEFT] = JB_DLEFT, [PB_RIGHT] = JB_DRIGHT, [PB_CAPTURE] = JB_N - 1};
    for (int i = 0; i < PB_N; i++) ps.b[i] = jbtn[from[i]];
    if (wnx_buttons_by_label) { ps.b[PB_A] = jbtn[JB_A]; ps.b[PB_B] = jbtn[JB_B]; ps.b[PB_X] = jbtn[JB_X]; ps.b[PB_Y] = jbtn[JB_Y]; }
#ifdef WN_DKGL
    {   /* debugging: with debug variants of shaders on the card (dkshaders/var, tools/dk/water_debug.py), both stick
         * clicks together step through them (0 = the real shaders); the clicks then reach nothing else */
        extern int dkgl_debug_nvar(void);
        extern void dkgl_debug_variant(int v);
        static int both, var;
        int n = dkgl_debug_nvar();
        if (n && ps.b[PB_LS] && ps.b[PB_RS]) {
            if (!both) {
                both = 1;
                var = (var + 1) % (n + 1);
                dkgl_debug_variant(var);
                fprintf(stderr, "[dkgl] debug variant %d of %d (%u ms)\n", var, n, (unsigned)SDL_GetTicks());
            }
            ps.b[PB_LS] = ps.b[PB_RS] = 0;
        } else if (both) {
            if (!ps.b[PB_LS] && !ps.b[PB_RS]) both = 0;
            else ps.b[PB_LS] = ps.b[PB_RS] = 0;
        }
    }
#endif
    ps.lx = axis[AX_LX] / 32767.0f; ps.ly = axis[AX_LY] / 32767.0f;
    ps.rx = axis[AX_RX] / 32767.0f; ps.ry = axis[AX_RY] / 32767.0f;
    static int prev_rel = -1;
    if (prev_rel != relative) {
        prev_rel = relative;
        if (debug) fprintf(stderr, "[wn] input mode: %s\n", relative ? "game" : "ui");
    }
    if (wnx_uinav_pad) wnx_uinav_pad(&ps, !relative, dt, SDL_GetTicks());
    pad_frame(&pad_out, &ps, !relative, dt, SDL_GetTicks());
}

/* the Switch's software keyboard: the text it returns goes to the game as SDL_TEXTINPUT events (its event loop
 * reads text from those; typing it as key presses did not reach the input fields, and letters are hotkeys) */
static char typing[128];
static unsigned typed, typing_n;
static void open_keyboard(void) {
#ifdef __SWITCH__
    SwkbdConfig kbd;
    char out[64] = {0};
    if (R_FAILED(swkbdCreate(&kbd, 0))) return;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetStringLenMax(&kbd, 48);
    Result rc = swkbdShow(&kbd, out, sizeof out);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return;
    snprintf(typing, sizeof typing, "%s", out);
#else
    const char *t = getenv("WN_KEYBOARD_TEXT");     /* host tests */
    snprintf(typing, sizeof typing, "%s", t ? t : "");
#endif
    if (debug) fprintf(stderr, "[wn] keyboard text \"%s\"\n", typing);
    typed = 0;
    typing_n = (unsigned)strlen(typing);
}
/* the keyboard's text, one character (UTF-8) per frame: the game keeps one SDL_TEXTINPUT event per frame and
 * takes only the first character of it */
static void type_step(void) {
    if (typed >= typing_n) return;
    unsigned k = 1;
    while (typed + k < typing_n && ((uint8_t)typing[typed + k] & 0xC0) == 0x80) k++;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_TEXTINPUT;
    e.text.timestamp = SDL_GetTicks();
    memcpy(e.text.text, typing + typed, k);
    push(&e);
    typed += k;
}

/* once per frame: pending touch clicks, controller state */
uint64_t wnx_text_focus(void) __attribute__((weak));     /* wn_nx_textfocus.c */
static void gyro_step(float dt);
void wnx_uinav_frame(void) __attribute__((weak));
static void per_frame(void) {
    frame++;
    type_step();
    /* an input field took the focus: the keyboard, once the click that gave it has been released */
    static uint64_t focus_seen;
    uint64_t f = wnx_text_focus && !relative ? wnx_text_focus() : 0;
    if (f != focus_seen && !npend) {
        focus_seen = f;
        if (f) {
            if (debug) fprintf(stderr, "[wn] input field focused: keyboard\n");
            open_keyboard();
        }
    }
    for (int i = 0; i < npend;) {
        if (pend[i].frame <= frame) {
            button(pend[i].button, pend[i].down);
            pend[i] = pend[--npend];
        } else i++;
    }
    uint32_t now = SDL_GetTicks();
    float dt = (now - last_ticks) / 1000.0f;
    last_ticks = now;
    if (dt > 0.1f) dt = 0.1f;
    if (!relative) {
        /* the cursor appears in the middle of the screen at the start (the game only follows a mouse it has seen
         * move: before, nothing reacted until the first touch) */
        static int centred;
        if (!centred) { int w, h; win_size(&w, &h); move_to(w / 2, h / 2); centred = 1; }
    }
    controller(dt);
    gyro_step(dt);
    if (wnx_uinav_frame) wnx_uinav_frame();
    test_input();
    if (wnx_bench_frame) wnx_bench_frame();
}

static void translate(const SDL_Event *e) {
    int w, h;
    switch (e->type) {
    case SDL_FINGERDOWN:
        win_size(&w, &h);
        tap((int)(e->tfinger.x * w), (int)(e->tfinger.y * h));
        return;
    case SDL_FINGERMOTION: case SDL_FINGERUP:
        return;
    case SDL_MOUSEMOTION: case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP:
        if (e->motion.which == SDL_TOUCH_MOUSEID) return;
        if (e->type == SDL_MOUSEMOTION) {
            if (relative) move_by(e->motion.xrel, e->motion.yrel);
            else move_to(e->motion.x, e->motion.y);
            return;
        }
        if (!relative) move_to(e->button.x, e->button.y);
        button(e->button.button, e->type == SDL_MOUSEBUTTONDOWN);
        return;
    case SDL_JOYBUTTONDOWN: case SDL_JOYBUTTONUP:
        if (e->jbutton.button < JB_N) jbtn[e->jbutton.button] = e->type == SDL_JOYBUTTONDOWN;
        if (debug && e->type == SDL_JOYBUTTONDOWN) fprintf(stderr, "[wn] joy button %d\n", e->jbutton.button);
        return;
    case SDL_JOYAXISMOTION:
        if (e->jaxis.axis < AX_N) {
            if (debug && (axis[e->jaxis.axis] / 16384) != (e->jaxis.value / 16384))
                fprintf(stderr, "[wn] joy axis %d = %d\n", e->jaxis.axis, e->jaxis.value);
            axis[e->jaxis.axis] = e->jaxis.value;
        }
        return;
    case SDL_JOYHATMOTION: case SDL_JOYBALLMOTION: case SDL_JOYDEVICEADDED: case SDL_JOYDEVICEREMOVED:
    case SDL_CONTROLLERAXISMOTION: case SDL_CONTROLLERBUTTONDOWN: case SDL_CONTROLLERBUTTONUP:
    case SDL_CONTROLLERDEVICEADDED: case SDL_CONTROLLERDEVICEREMOVED: case SDL_CONTROLLERDEVICEREMAPPED:
        return;
    }
    push(e);
}

/* SDL turns touches into events only for its focus window (SDL_switchtouch.c returns early without one), and
 * the deko3d build has no SDL window: read the touch screen here (SDL's video init set it up) and tap for every
 * new finger, as SDL_FINGERDOWN would */
/* controls.txt (wn_nx_setup.c): touch=1 a finger holds the mouse button (drag, sliders, lists, the map), a second
 * finger is a right click, and in battle a finger turns the view; touch=0 a touch is one click as before.
 * gyro=<percent> tilting the console aims while ZL or ZR is held (0 = off); gyro_x / gyro_y = -1 turn an axis round. */
int wnx_touch_drag = 1, wnx_gyro_pct = 100, wnx_gyro_sx = 1, wnx_gyro_sy = 1;
static void poll_touch_direct(void) {
#ifdef __SWITCH__
    static HidTouchScreenState old;
    static int held, held_id, lx, ly, clicking;     /* the first finger: down, its id, where it was, holds the left button */
    HidTouchScreenState now;
    if (SDL_GetKeyboardFocus() || !hidGetTouchScreenStates(&now, 1)) return;
    int w, h;
    win_size(&w, &h);
    if (!wnx_touch_drag) {
        for (int i = 0; i < now.count; i++) {
            int found = 0;
            for (int j = 0; j < old.count; j++) if (old.touches[j].finger_id == now.touches[i].finger_id) { found = 1; break; }
            if (!found) tap((int)now.touches[i].x * w / 1280, (int)now.touches[i].y * h / 720);
        }
        old = now;
        return;
    }
    int first = -1;
    for (int i = 0; i < now.count; i++) if (held && (int)now.touches[i].finger_id == held_id) first = i;
    if (held && first < 0) {     /* the finger left the screen */
        held = 0;
        if (clicking) { clicking = 0; later(2, SDL_BUTTON_LEFT, 0); }
    }
    if (!held && now.count > 0 && old.count == 0) {     /* a new first finger */
        held = 1; held_id = (int)now.touches[0].finger_id; first = 0;
        lx = (int)now.touches[0].x * w / 1280; ly = (int)now.touches[0].y * h / 720;
        if (!relative) { move_to(lx, ly); later(1, SDL_BUTTON_LEFT, 1); clicking = 1; }
    } else if (held) {
        int x = (int)now.touches[first].x * w / 1280, y = (int)now.touches[first].y * h / 720;
        if (relative) move_by((x - lx) * 2, (y - ly) * 2);     /* battle: the finger turns the view */
        else if (x != lx || y != ly) move_to(x, y);
        lx = x; ly = y;
        if (!relative && now.count > old.count && now.count >= 2) {     /* a second finger: right click where the first is */
            if (clicking) { clicking = 0; button(SDL_BUTTON_LEFT, 0); }
            later(1, SDL_BUTTON_RIGHT, 1);
            later(3, SDL_BUTTON_RIGHT, 0);
        }
    }
    old = now;
#endif
}

/* gyro aiming: while the game holds the mouse (battle) and ZL or ZR is down, turning the console moves the view.
 * Left / right is the turn around the vertical (the angular velocity along gravity, so it works however the console
 * is held), up / down the turn around the console's long axis. */
static void gyro_step(float dt) {
#ifdef __SWITCH__
    static int state;     /* 0 not tried, 1 running, -1 none */
    static HidSixAxisSensorHandle hnd;
    static float fx, fy;
    if (!wnx_gyro_pct) return;
    if (!state) {
        state = R_SUCCEEDED(hidGetSixAxisSensorHandles(&hnd, 1, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld)) &&
                R_SUCCEEDED(hidStartSixAxisSensor(hnd)) ? 1 : -1;
        fprintf(stderr, "[wn] gyro aiming: %s (%d%%, while ZL or ZR is held)\n", state > 0 ? "on" : "no sensor", wnx_gyro_pct);
    }
    if (state < 0) return;
    if (!relative || !(jbtn[JB_ZL] || jbtn[JB_ZR])) { fx = fy = 0; return; }
    HidSixAxisSensorState s;
    if (!hidGetSixAxisSensorStates(hnd, &s, 1)) return;
    float ax = s.acceleration.x, ay = s.acceleration.y, az = s.acceleration.z;
    float al = ax * ax + ay * ay + az * az;
    float yaw, pitch = s.angular_velocity.x;     /* revolutions per second */
    if (al > 0.25f && al < 2.25f) {
        float inv = 1.0f / __builtin_sqrtf(al);
        yaw = (s.angular_velocity.x * ax + s.angular_velocity.y * ay + s.angular_velocity.z * az) * inv;
    } else yaw = s.angular_velocity.z;
    const float dead = 0.004f;     /* about 1.5 degrees per second: the sensor's noise at rest */
    if (yaw > -dead && yaw < dead) yaw = 0;
    if (pitch > -dead && pitch < dead) pitch = 0;
    float k = 360.0f * 10.0f * wnx_gyro_pct / 100.0f * dt;     /* 10 pixels of mouse per degree at 100% */
    fx += yaw * k * (float)wnx_gyro_sx;
    fy += -pitch * k * (float)wnx_gyro_sy;
    int ix = (int)fx, iy = (int)fy;
    fx -= ix; fy -= iy;
    if (ix || iy) move_by(ix, iy);
#else
    (void)dt;
#endif
}

int wnx_SDL_PollEvent(SDL_Event *out) {
    if (!inited) init();
    if (qh == qt) {
        SDL_Event e;
        poll_touch_direct();
        while (SDL_PollEvent(&e)) translate(&e);
    }
    if (qh == qt) { per_frame(); return 0; }
    if (!out) return 1;
    *out = q[qh];
    qh = (qh + 1) % QN;
    return 1;
}

uint32_t wnx_SDL_GetMouseState(int *x, int *y) {
    if (x) *x = cx;
    if (y) *y = cy;
    return buttons;
}

uint32_t wnx_SDL_GetRelativeMouseState(int *x, int *y) {
    if (x) *x = rdx;
    if (y) *y = rdy;
    rdx = rdy = 0;
    return buttons;
}

const uint8_t *wnx_SDL_GetKeyboardState(int *n) {
    int real_n = 0;
    const uint8_t *real = SDL_GetKeyboardState(&real_n);
    if (real_n > SDL_NUM_SCANCODES) real_n = SDL_NUM_SCANCODES;
    for (int i = 0; i < SDL_NUM_SCANCODES; i++) keys[i] = (i < real_n && real[i]) | vkeys[i];
    if (n) *n = SDL_NUM_SCANCODES;
    return keys;
}

int wnx_SDL_SetRelativeMouseMode(SDL_bool on) {
    relative = on != 0;
    if (debug) fprintf(stderr, "[wn] SDL_SetRelativeMouseMode(%d)\n", relative);
    return SDL_SetRelativeMouseMode(on);
}

/* ---------------------------------------------------------------- cursor
 * The game shows the system cursor in menus (SDL_ShowCursor); the Switch has none, so a small arrow is
 * drawn over the frame before the swap, with fixed-function GL (compatibility profile), all state saved. */
static int cursor_shown = 1;

int wnx_SDL_ShowCursor(int toggle) {
    if (toggle >= 0) cursor_shown = toggle;
    SDL_ShowCursor(toggle);
    return cursor_shown;
}

typedef void (*glfn_v)(void);
typedef void (*glfn_e)(unsigned);
typedef void (*glfn_ii)(unsigned, int *);
typedef void (*glfn_ff)(float, float);
typedef void (*glfn_fff)(float, float, float);
typedef void (*glfn_o)(double, double, double, double, double, double);
typedef void (*glfn_eu)(unsigned, unsigned);
static struct {
    glfn_e PushAttrib_, MatrixMode, Begin, Disable, ActiveTexture, UseProgram;
    glfn_v PopAttrib, PushMatrix, PopMatrix, LoadIdentity, End;
    glfn_ii GetIntegerv;
    glfn_ff Vertex2f;
    glfn_fff Color3f;
    glfn_o Ortho;
    glfn_eu BindFramebuffer;
} gl;
static int gl_state;     /* 0 = not loaded, 1 = ok, -1 = unavailable */

#define GL_PROJECTION 0x1701
#define GL_MODELVIEW 0x1700
#define GL_TEXTURE 0x1702
#define GL_TRIANGLES 0x0004
#define GL_ALL_ATTRIB_BITS 0x000fffff
#define GL_DEPTH_TEST 0x0B71
#define GL_CULL_FACE 0x0B44
#define GL_BLEND 0x0BE2
#define GL_SCISSOR_TEST 0x0C11
#define GL_STENCIL_TEST 0x0B90
#define GL_ALPHA_TEST 0x0BC0
#define GL_LIGHTING 0x0B50
#define GL_FOG 0x0B60
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE0 0x84C0
#define GL_ACTIVE_TEXTURE 0x84E0
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#define GL_VIEWPORT_ 0x0BA2

static void gl_load(void) {
#define L(f, n) if (!(gl.f = (void *)SDL_GL_GetProcAddress(n))) { gl_state = -1; fprintf(stderr, "[wn] cursor: no %s\n", n); return; }
    L(PushAttrib_, "glPushAttrib") L(PopAttrib, "glPopAttrib") L(MatrixMode, "glMatrixMode") L(PushMatrix, "glPushMatrix")
    L(PopMatrix, "glPopMatrix") L(LoadIdentity, "glLoadIdentity") L(Ortho, "glOrtho") L(Begin, "glBegin") L(End, "glEnd")
    L(Vertex2f, "glVertex2f") L(Color3f, "glColor3f") L(Disable, "glDisable") L(ActiveTexture, "glActiveTexture")
    L(UseProgram, "glUseProgram") L(GetIntegerv, "glGetIntegerv") L(BindFramebuffer, "glBindFramebuffer")
#undef L
    gl_state = 1;
}

/* the game's own cursor, Textures/cursor.dds (32x32 BGRA, uncompressed: Warband's spearhead), as the PC version shows
 * it; NULL if not there (then the plain arrow). Pixels top row first, RGBA; hot spot at its tip. */
#ifndef WN_NX_GAMEDIR
#define WN_NX_GAMEDIR ""
#endif
const uint8_t *wnx_cursor_image(int *w, int *h, int *hx, int *hy) {
    static uint8_t px[32 * 32 * 4];
    static int state;      /* 0 not tried, 1 loaded, -1 none */
    if (!state) {
        state = -1;
        FILE *f = fopen(WN_NX_GAMEDIR "Textures/cursor.dds", "rb");
        uint8_t hd[128];
        if (f && fread(hd, 1, 128, f) == 128 && !memcmp(hd, "DDS ", 4)) {
            uint32_t hh, ww, flags, bits, am;
            memcpy(&hh, hd + 12, 4); memcpy(&ww, hd + 16, 4); memcpy(&flags, hd + 80, 4); memcpy(&bits, hd + 88, 4); memcpy(&am, hd + 104, 4);
            uint8_t raw[32 * 32 * 4];
            /* uncompressed 32-bit with alpha (DDPF_RGB | DDPF_ALPHAPIXELS), 32x32, stored bottom row first? DDS is top first */
            if (ww == 32 && hh == 32 && (flags & 0x40) && bits == 32 && fread(raw, 1, sizeof raw, f) == sizeof raw) {
                for (int i = 0; i < 32 * 32; i++) { px[i * 4] = raw[i * 4 + 2]; px[i * 4 + 1] = raw[i * 4 + 1]; px[i * 4 + 2] = raw[i * 4]; px[i * 4 + 3] = raw[i * 4 + 3]; }
                state = 1;
            }
        }
        if (f) fclose(f);
        fprintf(stderr, "[wn] cursor: %s\n", state > 0 ? "the game's (Textures/cursor.dds)" : "the plain arrow (no Textures/cursor.dds)");
    }
    if (state < 0) return NULL;
    *w = 32; *h = 32; *hx = 1; *hy = 2;
    return px;
}

static void arrow(float x, float y, float s) {
    gl.Vertex2f(x, y); gl.Vertex2f(x, y + 18 * s); gl.Vertex2f(x + 12.5f * s, y + 13 * s);
}

void wnx_input_draw_cursor(void) {
#ifdef WN_DKGL
    extern void dkgl_set_cursor(int, int, int);     /* the deko3d layer blits it onto the frame */
    dkgl_set_cursor(cx, cy, !relative && cursor_shown && !(wnx_uinav_hides_cursor && wnx_uinav_hides_cursor()));
    return;
#endif
    float nr[4];
    int nav_hide = wnx_uinav_hides_cursor && wnx_uinav_hides_cursor(), nav_rect = wnx_uinav_rect && wnx_uinav_rect(nr);
    if (relative) nav_hide = 1;
    if ((nav_hide && !nav_rect) || (!nav_hide && !cursor_shown)) return;
    if (!gl_state) gl_load();
    if (gl_state < 0) return;
    int w, h, prog = 0, fb = 0, tex = 0, vp[4];
    win_size(&w, &h);
    gl.GetIntegerv(GL_CURRENT_PROGRAM, &prog);
    gl.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
    gl.GetIntegerv(GL_ACTIVE_TEXTURE, &tex);
    gl.GetIntegerv(GL_VIEWPORT_, vp);
    gl.PushAttrib_(GL_ALL_ATTRIB_BITS);
    gl.UseProgram(0);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    gl.ActiveTexture(GL_TEXTURE0);
    unsigned off[] = {GL_DEPTH_TEST, GL_CULL_FACE, GL_BLEND, GL_SCISSOR_TEST, GL_STENCIL_TEST, GL_ALPHA_TEST,
                      GL_LIGHTING, GL_FOG, GL_TEXTURE_2D};
    for (unsigned i = 0; i < sizeof off / sizeof off[0]; i++) gl.Disable(off[i]);
    static void (*viewport)(int, int, int, int);
    if (!viewport) viewport = (void *)SDL_GL_GetProcAddress("glViewport");
    viewport(0, 0, w, h);
    gl.MatrixMode(GL_TEXTURE); gl.PushMatrix(); gl.LoadIdentity();
    gl.MatrixMode(GL_PROJECTION); gl.PushMatrix(); gl.LoadIdentity(); gl.Ortho(0, w, h, 0, -1, 1);
    gl.MatrixMode(GL_MODELVIEW); gl.PushMatrix(); gl.LoadIdentity();
    float s = h / 720.0f * 1.4f;
    int iw, ih, hx, hy;
    const uint8_t *img = wnx_cursor_image(&iw, &ih, &hx, &hy);
    gl.Begin(GL_TRIANGLES);
    if (nav_rect) {     /* the frame around the selected item */
        float t = h / 720.0f * 2.0f, x0 = nr[0] - t, y0 = nr[1] - t, x1 = nr[2] + t, y1 = nr[3] + t;
        const float q[4][4] = {{x0, y0, x1, y0 + t}, {x0, y1 - t, x1, y1}, {x0, y0, x0 + t, y1}, {x1 - t, y0, x1, y1}};
        gl.Color3f(0.35f, 0.95f, 0.30f);
        for (int i = 0; i < 4; i++) {
            gl.Vertex2f(q[i][0], q[i][1]); gl.Vertex2f(q[i][2], q[i][1]); gl.Vertex2f(q[i][2], q[i][3]);
            gl.Vertex2f(q[i][0], q[i][1]); gl.Vertex2f(q[i][2], q[i][3]); gl.Vertex2f(q[i][0], q[i][3]);
        }
    }
    if (nav_hide) { } else if (img) {      /* the game's cursor, a quad per opaque pixel */
        float k = h / 720.0f;
        for (int y = 0; y < ih; y++)
            for (int x = 0; x < iw; x++) {
                const uint8_t *p = img + (y * iw + x) * 4;
                if (p[3] < 96) continue;
                float x0 = cx + (x - hx) * k, y0 = cy + (y - hy) * k, x1 = x0 + k, y1 = y0 + k;
                gl.Color3f(p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f);
                gl.Vertex2f(x0, y0); gl.Vertex2f(x1, y0); gl.Vertex2f(x1, y1);
                gl.Vertex2f(x0, y0); gl.Vertex2f(x1, y1); gl.Vertex2f(x0, y1);
            }
    } else {
        gl.Color3f(0, 0, 0); arrow(cx - 1.5f * s, cy - 2.5f * s, s * 1.25f);
        gl.Color3f(1, 1, 1); arrow((float)cx, (float)cy, s);
    }
    gl.End();
    gl.MatrixMode(GL_MODELVIEW); gl.PopMatrix();
    gl.MatrixMode(GL_PROJECTION); gl.PopMatrix();
    gl.MatrixMode(GL_TEXTURE); gl.PopMatrix();
    gl.PopAttrib();
    viewport(vp[0], vp[1], vp[2], vp[3]);
    gl.ActiveTexture((unsigned)tex);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, (unsigned)fb);
    gl.UseProgram((unsigned)prog);
}
