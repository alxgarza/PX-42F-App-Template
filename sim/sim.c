/* The PX-42F on a Mac: the app's own code runs against this table instead
 * of the firmware's, on a virtual clock, driven by a key script, and the
 * screen is saved as PNGs -- to try an app, and look at it, without the
 * calculator. Drawing uses the calculator's fonts (sim/fonts, copied from
 * the firmware) and its PNG writer.
 *
 *   build/sim OUT_DIR DRIVE_DIR [WORD...]
 *
 * DRIVE_DIR stands for the calculator's drive ("make sim" copies sim/drive
 * there first); the app's folder is SIM_APP_DIR in it (the Makefile's KIND
 * and NAME). Words, in order:
 *   R0C0 .. R6C5      press that key (down, then up on the next key() call);
 *                     also SIGMA, XEQ, ENTER, BACKSPACE, UP, DOWN, SHIFT, RS
 *   ON                ON: asks "Quit NAME?" as the firmware does (ENTER
 *                     then quits: key() returns PX_KEY_QUIT) -- or, after
 *                     on_key(1), a key like the others (PX_KEY_ON)
 *   QUIT              end the app, as the Sleep Timer does (when it next
 *                     waits for a key: a running program finishes first)
 *   250               let 250 ms pass
 *   shot:NAME         save what show() last sent as OUT_DIR/NAME.png
 *   serial:TEXT       TEXT arrives on the serial port, then Enter (a CR);
 *                     "_" in it stands for a space
 *   type:TEXT         the same, with no Enter after it: keys typed one by one
 *   printer:usb       where prints go, as Settings -> Printer says: the USB
 *   printer:ir        port with a terminal open (as the simulator starts),
 *   printer:off       the HP 82240B (24 characters a line, 1.8 s each, its
 *                     buffer 6 lines), or nowhere
 * Time is virtual: it moves on through the pauses, and by 1 ms each time
 * the app asks for it (millis()) -- an app that computes without waiting
 * still sees time pass, and its key checks still come round.
 * After the last word the app is ended as by QUIT. Sounds, the serial port's
 * output, IR transmissions and printed lines ("print |TEXT|") are printed.
 *
 *   build/sim --live DRIVE_DIR FRAME_FD
 *
 * Live, for sim/live.py: the clock is the computer's, and instead of a script
 * the lines on stdin say what happens -- "down NAME" and "up NAME" (a key, as
 * above, or ON), "serial TEXT" (then a CR), "quit". The screen goes to
 * FRAME_FD each time show() is called (at most every 16 ms, and when the app
 * waits): first the line "W H STRIDE", then messages: "F" and a frame
 * (PX_SCREEN_H rows of PX_SCREEN_STRIDE bytes), "S" and a path on the drive
 * and a newline (that sound starts), "X" (the sound stops). */
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "fonts/font_10x16.h"
#include "fonts/font_6x8.h"
#include "fonts/font_8x12.h"
#include "pngwrite.h"
#include "sim_dec.h"
#include "px.h"
#include "px_draw.h"
#include "ui.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
/* In a web page (sim/web.html, `make web`): live, but the screen and the
 * sounds go to the page's Module.pxEmit and the keys' lines come from its
 * Module.pxLine (-1: none waiting), and waiting gives the page its turn. */
EM_JS(void, web_emit, (int tag, const void *data, int len), { Module.pxEmit(tag, data, len); });
EM_JS(int, web_line, (char *buf, int size), { return Module.pxLine(buf, size); });
#endif

#ifndef SIM_APP_DIR
#define SIM_APP_DIR "/BIN/APPS/APP"
#endif

const px_api_t *px;

static uint8_t screen[PX_SCREEN_H * PX_SCREEN_STRIDE];
static uint8_t shown[PX_SCREEN_H * PX_SCREEN_STRIDE];
static const char *out_dir, *drive_dir;
static char **words;
static int word_count, next_word;
static uint32_t now_ms, word_left_ms;
static int pending_up = -1;
static bool on_is_key;
/* ON as the firmware takes it: a short press asks "Quit NAME?" (SIM_ASK)
 * unless the app took ON as a key, or a dialog is up (there it's a key). */
#define SIM_ASK (-10)
static bool asking;
static uint32_t paused_ms;   /* in dialogs: millis() stands still */
static bool swallow[256];    /* live: keys pressed in a dialog, their letting go not the app's */
static uint32_t seed = 12345;
static FILE *files[PX_FILES_OPEN];
static char serial_in[4096];
static size_t serial_in_len, serial_in_pos;
static bool serial_arrived; /* key() returns PX_KEY_NONE once, for the app to look */

/* Live: what stdin has said and the screen not yet sent. */
#define FRAME_EVERY_MS 16
#define EVENTS_MAX     64
static bool live, input_open = true, quit_asked, frame_dirty;
static int frame_fd;
static struct timespec live_start;
static uint32_t last_frame_ms;
static int events[EVENTS_MAX], event_first, event_count;
static char input_line[1200];
static size_t input_len;

/* The time to print: live, it's the computer's. */
static uint32_t live_clock(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    now_ms = (uint32_t) ((t.tv_sec - live_start.tv_sec) * 1000 + (t.tv_nsec - live_start.tv_nsec) / 1000000);
    return now_ms;
}

static uint32_t stamp(void) {
    return live ? live_clock() : now_ms;
}

/* ----- the screen ----- */

/* One message to the page: a letter, then len bytes. */
static void emit(char tag, const void *data, size_t len) {
#ifdef __EMSCRIPTEN__
    web_emit(tag, data, (int) len);
    return;
#endif
    const uint8_t *p = (const uint8_t *) &tag;
    size_t left = 1;
    for (int part = 0; part < 2; part++) {
        while (left > 0) {
            ssize_t n = write(frame_fd, p, left);
            if (n <= 0) {
                quit_asked = true; /* nobody is looking any more */
                return;
            }
            p += n;
            left -= (size_t) n;
        }
        p = data;
        left = len;
    }
}

static void flush_frame(void) {
    if (!frame_dirty)
        return;
    frame_dirty = false;
    emit('F', shown, sizeof(shown));
}

static void sim_show(void) {
    memcpy(shown, screen, sizeof(shown));
    if (live) {
        frame_dirty = true;
        if (live_clock() - last_frame_ms >= FRAME_EVERY_MS) {
            last_frame_ms = now_ms;
            flush_frame();
        }
    }
}

static void sim_clear(void) {
    memset(screen, 0, sizeof(screen));
}

static void sim_pixel(int x, int y, int black) {
    if (x < 0 || x >= PX_SCREEN_W || y < 0 || y >= PX_SCREEN_H)
        return;
    uint8_t *byte = &screen[y * PX_SCREEN_STRIDE + x / 8];
    uint8_t mask = (uint8_t) (0x80 >> (x % 8));
    *byte = black ? (uint8_t) (*byte | mask) : (uint8_t) (*byte & ~mask);
}

static int sim_get_pixel(int x, int y) {
    if (x < 0 || x >= PX_SCREEN_W || y < 0 || y >= PX_SCREEN_H)
        return 0;
    return screen[y * PX_SCREEN_STRIDE + x / 8] >> (7 - x % 8) & 1;
}

static void sim_fill(int x, int y, int w, int h, int black) {
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            sim_pixel(i, j, black);
}

static const px_canvas_t screen_canvas = {screen, PX_SCREEN_W, PX_SCREEN_H, PX_SCREEN_STRIDE};

static void sim_box(int x, int y, int w, int h, int t, int black) {
    px_draw_box(&screen_canvas, x, y, w, h, t, black);
}

static void sim_ellipse(int x, int y, int rx, int ry, int t, int black) {
    px_draw_ellipse(&screen_canvas, x, y, rx, ry, t, black);
}

static void sim_thick_line(int x0, int y0, int x1, int y1, int t, int black) {
    px_draw_line(&screen_canvas, x0, y0, x1, y1, t, black);
}

static void sim_polygon(const px_point_t *points, int n, int t, int black) {
    px_draw_polygon(&screen_canvas, points, n, t, black);
}

static void sim_sprite(int x, int y, int w, int h, const uint8_t *bits, const uint8_t *mask, int stride,
                       int mode, int flags) {
    px_draw_sprite(&screen_canvas, x, y, w, h, bits, mask, stride, mode, flags);
}

static void sim_line(int x0, int y0, int x1, int y1, int black) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (1) {
        sim_pixel(x0, y0, black);
        if (x0 == x1 && y0 == y1)
            break;
        int e2 = 2 * err;
        if (e2 >= dy)
            err += dy, x0 += sx;
        if (e2 <= dx)
            err += dx, y0 += sy;
    }
}

static void sim_bitmap(int x, int y, int w, int h, const uint8_t *bits, int stride) {
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            if (bits[j * stride + i / 8] & (0x80 >> (i % 8)))
                sim_pixel(x + i, y + j, 1);
}

/* The chosen fonts are the built-in ones here. */
static const display_font_t *font_by_number(int font) {
    static const display_font_t *const fonts[] = {&font_8x12, &font_10x16, &font_6x8};
    return font >= 0 && font <= PX_FONT_CHOSEN_MINI ? fonts[font % 3] : NULL;
}

/* As the firmware's: each glyph's whole cell, its bits XORed with inverse. */
static int sim_text(int x, int y, const char *s, int font, int inverse) {
    const display_font_t *f = font_by_number(font);
    if (f == NULL)
        return x;
    for (; *s; s++) {
        uint8_t c = (uint8_t) *s;
        if (c >= f->first_char && c <= f->last_char) {
            const uint8_t *glyph = f->data + (c - f->first_char) * f->bytes_per_char;
            for (int bit = 0; bit < f->width * f->height; bit++) {
                int on = (glyph[bit / 8] >> (7 - bit % 8)) & 1;
                sim_pixel(x + bit % f->width, y + bit / f->width, on ^ (inverse != 0));
            }
        }
        x += f->advance;
    }
    return x;
}

static int sim_text_width(const char *s, int font) {
    const display_font_t *f = font_by_number(font);
    return f == NULL ? 0 : (int) strlen(s) * f->advance;
}

static int sim_font_height(int font) {
    const display_font_t *f = font_by_number(font);
    return f == NULL ? 0 : f->height;
}

/* ----- the key script and the clock ----- */

static int key_by_name(const char *w) {
    static const struct {
        const char *name;
        int key;
    } named[] = {
            {"SIGMA", PX_KEY_SIGMA},         {"XEQ", PX_KEY_XEQ},          {"ENTER", PX_KEY_ENTER},
            {"BACKSPACE", PX_KEY_BACKSPACE}, {"UP", PX_KEY_ARROW_UP},      {"DOWN", PX_KEY_ARROW_DN},
            {"SHIFT", PX_KEY_SHIFT},         {"RS", PX_KEY_RS},
    };
    for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++)
        if (strcasecmp(w, named[i].name) == 0)
            return named[i].key;
    int r, c;
    char end;
    if (sscanf(w, "R%dC%d%c", &r, &c, &end) == 2 && r >= 0 && r <= 6 && c >= 0 && c <= 5)
        return PX_KEY(r, c);
    return -1;
}

static bool write_file(void *ctx, const uint8_t *data, size_t len) {
    return fwrite(data, 1, len, ctx) == len;
}

static void save_shot(const char *name) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s.png", out_dir, name);
    FILE *f = fopen(path, "wb");
    if (f == NULL || !png_write_1bit(shown, PX_SCREEN_W, PX_SCREEN_H, PX_SCREEN_STRIDE, write_file, f)) {
        fprintf(stderr, "%s: can't write it\n", path);
        exit(1);
    }
    fclose(f);
    printf("%6u ms  %s\n", now_ms, path);
}

static bool is_time(const char *w, long *ms) {
    char *end;
    *ms = strtol(w, &end, 10);
    return end != w && *end == 0;
}

/* Lets up to ms pass (< 0: until a key), taking shots on the way; stops at
 * a key or the end of the script. Returns the ms that passed. */
static int printer_target = PX_PRINTER_USB;

static uint32_t pass_time(int ms) {
    uint32_t passed = 0;
    long t;
    while (next_word < word_count && (ms < 0 || passed < (uint32_t) ms)) {
        const char *w = words[next_word];
        if (strncmp(w, "shot:", 5) == 0) {
            save_shot(w + 5);
            next_word++;
        } else if (strncmp(w, "printer:", 8) == 0) {
            printer_target = strcmp(w + 8, "ir") == 0        ? PX_PRINTER_IR
                             : strcmp(w + 8, "thermal") == 0 ? PX_PRINTER_THERMAL
                             : strcmp(w + 8, "off") == 0     ? PX_PRINTER_OFF
                                                             : PX_PRINTER_USB;
            next_word++;
        } else if (strncmp(w, "serial:", 7) == 0 || strncmp(w, "type:", 5) == 0) {
            bool enter = w[0] == 's';
            for (const char *s = strchr(w, ':') + 1; *s && serial_in_len < sizeof(serial_in) - 1; s++)
                serial_in[serial_in_len++] = *s == '_' ? ' ' : *s;
            if (enter && serial_in_len < sizeof(serial_in))
                serial_in[serial_in_len++] = '\r';
            next_word++;
            serial_arrived = true;
            break;
        } else if (is_time(w, &t)) {
            if (word_left_ms == 0)
                word_left_ms = (uint32_t) t;
            uint32_t step = ms < 0 || (uint32_t) ms - passed >= word_left_ms ? word_left_ms : (uint32_t) ms - passed;
            now_ms += step;
            passed += step;
            word_left_ms -= step;
            if (word_left_ms == 0)
                next_word++;
        } else {
            break;
        }
    }
    return passed;
}

static void push_event(int key) {
    if (event_count < EVENTS_MAX)
        events[(event_first + event_count++) % EVENTS_MAX] = key;
}

/* One line from stdin: "down NAME", "up NAME", "serial TEXT" or "quit". */
static void live_line(char *line) {
    bool down = strncmp(line, "down ", 5) == 0;
    if (down || strncmp(line, "up ", 3) == 0) {
        const char *name = line + (down ? 5 : 3);
        bool on = strcasecmp(name, "ON") == 0;
        int key = on ? PX_KEY_ON : key_by_name(name);
        if (on && !on_is_key && !asking) {
            if (down)
                push_event(SIM_ASK);
        } else if (key >= 0)
            push_event(down ? key : key | PX_KEY_RELEASED);
    } else if (strncmp(line, "serial ", 7) == 0) {
        for (const char *s = line + 7; *s && serial_in_len < sizeof(serial_in) - 1; s++)
            serial_in[serial_in_len++] = *s;
        serial_in[serial_in_len++] = '\r';
        serial_arrived = true;
    } else if (strcmp(line, "quit") == 0) {
        quit_asked = true;
    }
}

/* Live: ms go by (in a page, the page runs meanwhile). */
static void live_wait(int ms) {
#ifdef __EMSCRIPTEN__
    emscripten_sleep((unsigned) (ms > 0 ? ms : 0));
#else
    if (ms > 0)
        usleep((useconds_t) ms * 1000);
#endif
}

/* Waits up to ms (< 0: as long as it takes) for stdin to say something, and
 * acts on the lines that come. */
static void live_input(int ms) {
#ifdef __EMSCRIPTEN__
    /* the page's lines, looked at every 16 ms till one comes or ms are up */
    for (int waited = 0;;) {
        char line[256];
        bool got = false;
        while (web_line(line, sizeof(line)) >= 0) {
            live_line(line);
            got = true;
        }
        if (got || quit_asked || (ms >= 0 && waited >= ms))
            return;
        int step = ms < 0 || ms - waited > 16 ? 16 : ms - waited;
        live_wait(step);
        waited += step;
    }
#endif
    struct pollfd p = {0, POLLIN, 0};
    if (!input_open) {
        live_wait(ms);
        return;
    }
    if (poll(&p, 1, ms) <= 0)
        return;
    char buf[256];
    ssize_t n = read(0, buf, sizeof(buf));
    if (n <= 0) {
        input_open = false;
        quit_asked = true; /* the bridge has gone */
        return;
    }
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            input_line[input_len] = 0;
            live_line(input_line);
            input_len = 0;
        } else if (input_len < sizeof(input_line) - 1) {
            input_line[input_len++] = buf[i];
        }
    }
}

/* key() with the computer's clock: the next event the page sent, or the wait
 * running out. The end of the app is as in the script: only when it waits. */
static int live_key(int wait_ms) {
    uint32_t start = live_clock();
    for (;;) {
        live_input(0);
        if (event_count > 0) {
            int key = events[event_first];
            event_first = (event_first + 1) % EVENTS_MAX;
            event_count--;
            if (key >= 0 && (key & PX_KEY_RELEASED) && swallow[key & 0xFF]) {
                swallow[key & 0xFF] = false;
                continue;
            }
            if (key >= 0 && !(key & PX_KEY_RELEASED) && asking)
                swallow[key & 0xFF] = true;
            return key;
        }
        if (serial_arrived) {
            serial_arrived = false;
            return PX_KEY_NONE;
        }
        if (wait_ms == 0)
            return PX_KEY_NONE;
        if (quit_asked)
            return PX_KEY_QUIT;
        int left = -1;
        if (wait_ms > 0) {
            uint32_t passed = live_clock() - start;
            if (passed >= (uint32_t) wait_ms)
                return PX_KEY_NONE;
            left = wait_ms - (int) passed;
        }
        flush_frame();
        live_input(left);
    }
}

static int sim_key_raw(int wait_ms) {
    if (live)
        return live_key(wait_ms);
    if (pending_up >= 0) {
        int key = pending_up;
        pending_up = -1;
        return key | PX_KEY_RELEASED;
    }
    pass_time(wait_ms);
    if (serial_arrived) {
        serial_arrived = false;
        return PX_KEY_NONE;
    }
    /* The end of the script, and QUIT, end the app when it waits for a key
     * (wait_ms != 0), not in a quick look at the keys (0): a program still
     * running finishes what it was doing. */
    if (next_word >= word_count)
        return wait_ms == 0 ? PX_KEY_NONE : PX_KEY_QUIT;
    if (wait_ms == 0 && strcasecmp(words[next_word], "QUIT") == 0)
        return PX_KEY_NONE;
    /* The wait ran out before the next key (a pause, a shot or serial text
     * still to come, at their time). */
    const char *next = words[next_word];
    if (strcasecmp(next, "ON") != 0 && strcasecmp(next, "QUIT") != 0 && key_by_name(next) < 0) {
        long t;
        if (!is_time(next, &t) && strncmp(next, "shot:", 5) != 0 && strncmp(next, "serial:", 7) != 0 && strncmp(next, "type:", 5) != 0) {
            fprintf(stderr, "%s: not a key, a time, a shot or serial text\n", next);
            exit(2);
        }
        return PX_KEY_NONE;
    }
    const char *w = words[next_word++];
    if (strcasecmp(w, "QUIT") == 0)
        return PX_KEY_QUIT;
    if (strcasecmp(w, "ON") == 0 && !on_is_key && !asking)
        return SIM_ASK;
    if (strcasecmp(w, "ON") == 0) {
        pending_up = PX_KEY_ON;
        return PX_KEY_ON;
    }
    int key = key_by_name(w);
    pending_up = key;
    return key;
}

static bool ask_quit(void);

/* key(), with ON's question answered here: STAY goes on waiting. */
static int sim_key(int wait_ms) {
    for (;;) {
        int k = sim_key_raw(wait_ms);
        if (k != SIM_ASK)
            return k;
        if (ask_quit())
            return PX_KEY_QUIT;
        if (wait_ms >= 0)
            return PX_KEY_NONE;
    }
}

static uint32_t sim_millis(void) {
    if (live)
        return live_clock() - paused_ms;
    /* A shot waits for key() or sleep(): millis() mid-drawing would take
     * it before the screen is there. */
    if ((next_word < word_count && strncmp(words[next_word], "shot:", 5) == 0) || pass_time(1) == 0)
        now_ms++; /* at a key: time moves on all the same */
    return now_ms - paused_ms;
}

static void sim_sleep(int ms) {
    if (live) {
        flush_frame();
        live_wait(ms);
        return;
    }
    uint32_t passed = pass_time(ms > 0 ? ms : 0);
    if (ms > 0 && passed < (uint32_t) ms)
        now_ms += (uint32_t) ms - passed; /* at a key: it waits for key() */
}

/* ----- the standard screens (ui.c, the firmware's own), on the sim's screen ----- */

static bool ui_shift;

static int ui_key(void) {
    while (true) {
        int k = sim_key(-1);
        if (k == PX_KEY_QUIT)
            return PX_UI_QUIT;
        if (k < 0 || (k & PX_KEY_RELEASED))
            continue;
        if (k == PX_KEY_SHIFT) {
            ui_shift = !ui_shift;
            return UI_REDRAW;
        }
        if (ui_shift)
            k |= UI_SHIFTED;
        ui_shift = false;
        return k;
    }
}

static int ui_shifted(void) {
    return ui_shift;
}

static void ui_clock(char *buf, int size) {
    snprintf(buf, (size_t) size, "12:00PM");
}

static void ui_beep(void) {
}

static const ui_port_t sim_ui = {sim_fill, sim_text, sim_text_width, sim_show, ui_key, ui_shifted, ui_clock, ui_beep};

static int sim_ui_message(const char *title, const char *const *lines, int count, const char *const *tabs) {
    return ui_message(&sim_ui, title, lines, count, tabs);
}
static int sim_ui_list(px_ui_list_t *list) {
    return ui_list(&sim_ui, list);
}
static int sim_ui_form(px_ui_form_t *form) {
    return ui_form(&sim_ui, form);
}
static int sim_ui_pulldown(int y, int h, const char *const *items, int count, int *choice) {
    return ui_pulldown(&sim_ui, y, h, items, count, choice);
}
static int sim_ui_text(const char *title, const char *prompt, char *text, int max, int chars) {
    return ui_text(&sim_ui, title, prompt, text, max, chars);
}
static int sim_ui_number(const char *title, const char *prompt, int *value, int min, int max) {
    return ui_number(&sim_ui, title, prompt, value, min, max);
}
static int sim_ui_date(const char *title, int *year, int *month, int *day) {
    return ui_date(&sim_ui, title, year, month, day);
}
static int sim_ui_time(const char *title, const char *prompt, int *hours, int *minutes, int *seconds, int flags) {
    return ui_time(&sim_ui, title, prompt, hours, minutes, seconds, flags);
}

static void sim_ui_title(const char *title, const char *right) {
    ui_title(&sim_ui, title, right);
}
static void sim_ui_tabs(const char *const *tabs) {
    ui_tabs(&sim_ui, tabs);
}

static int sim_ui_view(const char *title, const char *text) {
    return ui_view(&sim_ui, title, text);
}

static int sim_ui_view_leave(const char *title, const char *text, const char *leave) {
    return ui_view_leave(&sim_ui, title, text, leave != NULL ? leave : "EXIT");
}

static void sim_ui_menu_draw(const px_ui_menu_t *menu) {
    ui_menu_draw(&sim_ui, menu);
}

static int sim_ui_menu_key(px_ui_menu_t *menu, int key) {
    return ui_menu_key(&sim_ui, menu, key);
}

/* As the firmware's: the app's screen comes back after it, millis() stands
 * still meanwhile, and the keys pressed in it aren't the app's. */
static int sim_ui_dialog(int icon, const char *text, const char *left, const char *right) {
    static uint8_t under[sizeof(screen)];
    memcpy(under, screen, sizeof(screen));
    bool was_asking = asking;
    uint32_t since = stamp();
    asking = true;
    int r = ui_dialog(&sim_ui, icon, text, left, right);
    asking = was_asking;
    paused_ms += stamp() - since;
    if (!live)
        pending_up = -1;
    ui_shift = false;
    if (r != PX_UI_QUIT) {
        memcpy(screen, under, sizeof(screen));
        sim_show();
    }
    return r;
}

static bool ask_quit(void) {
    const char *name = strrchr(SIM_APP_DIR, '/');
    char question[48];
    snprintf(question, sizeof(question), "Quit %.32s?", name != NULL ? name + 1 : SIM_APP_DIR);
    return sim_ui_dialog(PX_UI_ICON_CAUTION, question, "QUIT", "STAY") != PX_UI_BACK;
}

static void sim_datetime(px_datetime_t *now) { /* 2026-10-27 12:00 when the app starts */
    if (live) {
        struct timespec t;
        struct tm tm;
        clock_gettime(CLOCK_REALTIME, &t);
        localtime_r(&t.tv_sec, &tm);
        *now = (px_datetime_t) {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                                tm.tm_min,         tm.tm_sec,     (int32_t) (t.tv_nsec / 1000000), tm.tm_wday};
        return;
    }
    uint32_t s = 12 * 3600 + now_ms / 1000;
    *now = (px_datetime_t) {2026, 10, 27, (int32_t) (s / 3600 % 24), (int32_t) (s / 60 % 60), (int32_t) (s % 60),
                            (int32_t) (now_ms % 1000), 2};
}

static uint32_t sim_random(void) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

/* ----- sound ----- */

static uint32_t sound_end_ms;
static int live_play(const char *path, bool wait);

/* The file a TONE number is: 0-9 are /SOUNDS/TONES, 10 the error sound. */
static const char *tone_path(int tone, char *buf, size_t size) {
    if (tone == 10)
        return "/SOUNDS/ERROR.wav";
    snprintf(buf, size, "/SOUNDS/TONES/TONE%d.wav", tone);
    return buf;
}

static void sim_tone(int tone) {
    char buf[40];
    if (live)
        live_play(tone_path(tone, buf, sizeof(buf)), true);
    else
        printf("%6u ms  tone %d\n", stamp(), tone);
}

static void sim_tone_async(int tone) {
    char buf[40];
    if (live)
        live_play(tone_path(tone, buf, sizeof(buf)), false);
    else
        printf("%6u ms  tone %d, not waiting\n", stamp(), tone);
}

/* A MIDI song "plays" for SIM_MIDI_MS from midi_play(): the simulator has
 * no synthesizer, only the answers midi_status() would give. */
#define SIM_MIDI_MS 20000
static uint32_t midi_start_ms, midi_end_ms;
static bool full_path(const char *path, char *full, size_t size);

static int sim_midi_play(const char *path) {
    char full[1200];
    if (!full_path(path, full, sizeof(full)))
        return PX_MIDI_NOT_FOUND;
    FILE *f = fopen(full, "rb");
    if (f == NULL) {
        printf("%6u ms  midi %s (not found)\n", stamp(), path);
        return PX_MIDI_NOT_FOUND;
    }
    char magic[4] = {0};
    bool ok = fread(magic, 1, 4, f) == 4 && memcmp(magic, "MThd", 4) == 0;
    fclose(f);
    printf("%6u ms  midi %s%s\n", stamp(), path, ok ? "" : " (not a MIDI file)");
    if (!ok)
        return PX_MIDI_NOT_MIDI;
    midi_start_ms = stamp();
    midi_end_ms = midi_start_ms + SIM_MIDI_MS;
    return 0;
}

static void sim_midi_status(px_midi_status_t *st) {
    memset(st, 0, sizeof(*st));
    if (stamp() >= midi_end_ms)
        return;
    st->length_ms = SIM_MIDI_MS;
    st->elapsed_ms = stamp() - midi_start_ms;
    st->channels = 0x0201u << (st->elapsed_ms / 300 % 7) | 0x0200u; /* something moving */
    st->voices = (uint32_t) __builtin_popcount(st->channels) * 2;
}

/* In a script sounds take no time: none is ever still playing (a MIDI
 * song is). */
static int sim_sound_playing(void) {
    return (live && stamp() < sound_end_ms) || stamp() < midi_end_ms;
}

static void sim_sound_stop(void) {
    midi_end_ms = 0;
    if (live && sound_end_ms != 0) {
        sound_end_ms = 0;
        emit('X', NULL, 0);
    }
}

/* ----- files: DRIVE_DIR is the drive ----- */

static bool full_path(const char *path, char *full, size_t size) {
    if (strlen(path) > PX_PATH_MAX || strstr(path, "..") != NULL)
        return false;
    if (path[0] == '/')
        snprintf(full, size, "%s%s", drive_dir, path);
    else
        snprintf(full, size, "%s%s%s%s", drive_dir, SIM_APP_DIR, path[0] ? "/" : "", path);
    return true;
}

static void make_dirs(const char *path) { /* every folder in path, as mkdir -p */
    char p[1200];
    snprintf(p, sizeof(p), "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0755);
            *s = '/';
        }
    mkdir(p, 0755);
}

/* How long a WAV file lasts, in ms: its data chunk over its byte rate. -1 if
 * it isn't one the page could play either. */
static int wav_ms(const char *full) {
    uint8_t h[12], c[8], fmt[16];
    uint32_t byte_rate = 0;
    int ms = -1;
    FILE *f = fopen(full, "rb");
    if (f == NULL)
        return -1;
    if (fread(h, 1, 12, f) == 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WAVE", 4) == 0) {
        while (fread(c, 1, 8, f) == 8) {
            uint32_t size = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t) c[7] << 24;
            if (memcmp(c, "fmt ", 4) == 0 && size >= 16 && fread(fmt, 1, 16, f) == 16) {
                byte_rate = fmt[8] | fmt[9] << 8 | fmt[10] << 16 | (uint32_t) fmt[11] << 24;
                if (fseek(f, (long) (size - 16 + (size & 1)), SEEK_CUR) != 0)
                    break;
            } else if (memcmp(c, "data", 4) == 0) {
                ms = byte_rate > 0 ? (int) ((uint64_t) size * 1000 / byte_rate) : -1;
                break;
            } else if (fseek(f, (long) (size + (size & 1)), SEEK_CUR) != 0) {
                break;
            }
        }
    }
    fclose(f);
    return ms;
}

/* The page plays the file; the app waits as long as it lasts (wait), or not.
 * A new sound stops the one playing. */
static int live_play(const char *path, bool wait) {
    char full[1200], on_drive[1200];
    int ms;
    if (!full_path(path, full, sizeof(full)) || access(full, R_OK) != 0) {
        printf("%6u ms  play %s (not found)\n", stamp(), path);
        return -1;
    }
    ms = wav_ms(full);
    printf("%6u ms  play %s%s%s\n", stamp(), path, wait ? "" : ", not waiting", ms < 0 ? " (not a WAV file?)" : "");
    snprintf(on_drive, sizeof(on_drive), "%s\n", full + strlen(drive_dir));
    flush_frame();
    emit('S', on_drive, strlen(on_drive));
    sound_end_ms = stamp() + (uint32_t) (ms > 0 ? ms : 0);
    if (wait && ms > 0)
        live_wait(ms);
    return 0;
}

static int sim_play(const char *path) {
    if (live)
        return live_play(path, true);
    char full[1200];
    bool ok = full_path(path, full, sizeof(full)) && access(full, R_OK) == 0;
    printf("%6u ms  play %s%s\n", stamp(), path, ok ? "" : " (not found)");
    return ok ? 0 : -1;
}

static int sim_play_async(const char *path) {
    if (live)
        return live_play(path, false);
    char full[1200];
    bool ok = full_path(path, full, sizeof(full)) && access(full, R_OK) == 0;
    printf("%6u ms  play %s, not waiting%s\n", stamp(), path, ok ? "" : " (not found)");
    return ok ? 0 : -1;
}

static int sim_open(const char *path, const char *mode) {
    char full[1200];
    bool write = strcmp(mode, "w") == 0;
    if ((!write && strcmp(mode, "r") != 0) || !full_path(path, full, sizeof(full)))
        return -1;
    for (int i = 0; i < PX_FILES_OPEN; i++)
        if (files[i] == NULL) {
            if (write) {
                char dir[1200];
                snprintf(dir, sizeof(dir), "%s", full);
                *strrchr(dir, '/') = 0;
                make_dirs(dir);
            }
            files[i] = fopen(full, write ? "wb" : "rb");
            return files[i] != NULL ? i : -1;
        }
    return -1;
}

static int sim_read(int file, void *data, int size) {
    if (file < 0 || file >= PX_FILES_OPEN || files[file] == NULL || size < 0)
        return -1;
    return (int) fread(data, 1, (size_t) size, files[file]);
}

static int sim_write(int file, const void *data, int size) {
    if (file < 0 || file >= PX_FILES_OPEN || files[file] == NULL || size < 0)
        return -1;
    return (int) fwrite(data, 1, (size_t) size, files[file]);
}

static int sim_close(int file) {
    if (file < 0 || file >= PX_FILES_OPEN || files[file] == NULL)
        return -1;
    int r = fclose(files[file]) == 0 ? 0 : -1;
    files[file] = NULL;
    return r;
}

static int sim_load(const char *path, void *data, int size) {
    int f = sim_open(path, "r");
    if (f < 0)
        return -1;
    int n = sim_read(f, data, size);
    sim_close(f);
    return n;
}

static int sim_save(const char *path, const void *data, int size) {
    int f = sim_open(path, "w");
    if (f < 0)
        return -1;
    int ok = sim_write(f, data, size) == size;
    printf("%6u ms  saved %s (%d bytes)\n", stamp(), path, size);
    return sim_close(f) == 0 && ok ? 0 : -1;
}

static int sim_remove(const char *path) {
    char full[1200];
    return full_path(path, full, sizeof(full)) && (remove(full) == 0) ? 0 : -1;
}

static int sim_mkdir(const char *path) {
    char full[1200];
    if (!full_path(path, full, sizeof(full)))
        return -1;
    make_dirs(full);
    return 0;
}

static int compare_names(const void *a, const void *b) {
    return strcasecmp(a, b);
}

static int sim_list(const char *dir, const char *ext, char (*names)[PX_FILE_NAME_MAX + 1], int max) {
    char full[1200];
    if (!full_path(dir, full, sizeof(full)))
        return 0;
    DIR *d = opendir(full);
    int n = 0;
    size_t ext_len = strlen(ext);
    for (struct dirent *e; d != NULL && n < max && (e = readdir(d)) != NULL;) {
        size_t len = strlen(e->d_name);
        if (e->d_name[0] != '.' && len > ext_len && len - ext_len <= PX_FILE_NAME_MAX
            && strcasecmp(e->d_name + len - ext_len, ext) == 0) {
            memcpy(names[n], e->d_name, len - ext_len);
            names[n++][len - ext_len] = 0;
        }
    }
    if (d != NULL)
        closedir(d);
    qsort(names, (size_t) n, sizeof(names[0]), compare_names);
    return n;
}

/* ----- serial, infrared, power ----- */

static int sim_serial_write(const void *data, int size) {
    fwrite(data, 1, (size_t) size, stdout);
    return size;
}

static int sim_serial_read(void *data, int size) {
    int n = 0;
    while (n < size && serial_in_pos < serial_in_len)
        ((char *) data)[n++] = serial_in[serial_in_pos++];
    return n;
}

static void sim_ir_send(const px_ir_burst_t *b) {
    printf("%6u ms  IR %u Hz, %d timings:", stamp(), b->carrier_hz, b->count);
    for (int i = 0; i < b->count && i < 8; i++)
        printf(" %u", b->us[i]);
    printf(b->count > 8 ? " ...\n" : "\n");
}

/* ----- printing (version 7) -----
 * The HP 82240B: when each line still in its buffer will have printed. */
#define IR_LINE_MS     1800
#define IR_BUFFER_LINES 6 /* 190 bytes, 29 a text line */
static uint32_t ir_done[IR_BUFFER_LINES];
static int ir_pending;

static int sim_printer(void) {
    return printer_target;
}

static int sim_print_ready(void) {
    while (ir_pending > 0 && ir_done[0] <= stamp()) {
        memmove(ir_done, ir_done + 1, sizeof(ir_done[0]) * (size_t) --ir_pending);
    }
    return printer_target != PX_PRINTER_IR || ir_pending < IR_BUFFER_LINES;
}

/* stop: NULL, or asked while it waits for room. False if it said to stop. */
static bool ir_line(int (*stop)(void)) {
    while (!sim_print_ready()) {
        if (stop != NULL && stop())
            return false;
        sim_sleep(10);
    }
    uint32_t start = ir_pending > 0 && ir_done[ir_pending - 1] > stamp() ? ir_done[ir_pending - 1] : stamp();
    ir_done[ir_pending++] = start + IR_LINE_MS;
    return true;
}

static void print_line(const char *text, int length) {
    printf("%6u ms  print |", stamp());
    for (int i = 0; i < length; i++) {
        unsigned char c = (unsigned char) text[i];
        if (c >= 32 && c < 127)
            putchar(c);
        else
            printf("\\x%02X", c);
    }
    printf("|\n");
}

static int sim_print_text(const char *text, int length) {
    if (printer_target == PX_PRINTER_OFF)
        return -1;
    if (printer_target == PX_PRINTER_USB) {
        print_line(text, length);
        return 0;
    }
    do { /* 24 to a line on the paper; the HP 82240B's pace, not the thermal printer's */
        int n = length < PX_PRINT_COLUMNS ? length : PX_PRINT_COLUMNS;
        if (printer_target == PX_PRINTER_IR)
            ir_line(NULL);
        print_line(text, n);
        text += n;
        length -= n;
    } while (length > 0);
    return 0;
}

/* The screen as it goes to the USB port: 2 x 2 pixels a character. */
static void print_blocks(void) {
    static const char *const quadrant[16] = {" ", "▘", "▝", "▀", "▖", "▌", "▞", "▛",
                                             "▗", "▚", "▐", "▜", "▄", "▙", "▟", "█"};
    for (int y = 0; y < PX_SCREEN_H; y += 2) {
        printf("%6u ms  print |", stamp());
        for (int x = 0; x < PX_SCREEN_W; x += 2) {
            int q = sim_get_pixel(x, y) | sim_get_pixel(x + 1, y) << 1 | sim_get_pixel(x, y + 1) << 2
                    | sim_get_pixel(x + 1, y + 1) << 3;
            fputs(quadrant[q], stdout);
        }
        printf("|\n");
    }
}

static int sim_print_screen(int (*stop)(void)) {
    if (printer_target == PX_PRINTER_OFF)
        return -1;
    if (printer_target == PX_PRINTER_USB || printer_target == PX_PRINTER_THERMAL) {
        print_blocks(); /* the thermal printer prints it dot for dot: the blocks show it */
        return 0;
    }
    printf("%6u ms  print screen on the HP 82240B\n", stamp());
    for (int band = 0; band < (PX_SCREEN_W + 7) / 8; band++) {
        if (!ir_line(stop) || (stop != NULL && stop())) {
            printf("%6u ms  print screen stopped after %d lines\n", stamp(), band + 1);
            return 1;
        }
    }
    printf("%6u ms  print screen sent\n", stamp());
    return 0;
}

static int sim_battery_mv(void) {
    return 4000;
}

static int sim_usb_connected(void) {
    return 0;
}

static void sim_on_key(int on) {
    on_is_key = on != 0;
}

/* The calculator's alarms (version 6): this app's, printed as they're set.
 * They don't ring here -- the calculator rings them, outside apps. */
static struct {
    px_datetime_t when;
    char text[PX_ALARM_TEXT_MAX + 1];
} sim_alarms[32];
static int sim_alarm_count;

static long sim_days(int y, int m, int d) { /* since 1970 */
    y -= m <= 2;
    long era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static int sim_alarm_set(const px_datetime_t *w, const char *text) {
    static const int month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (w->year % 4 == 0 && w->year % 100 != 0) || w->year % 400 == 0;
    size_t n = strnlen(text, PX_ALARM_TEXT_MAX + 1);
    bool ok = n > 0 && n <= PX_ALARM_TEXT_MAX && (unsigned char) text[0] != 94 && w->year >= 1970
              && w->year <= 2199 && w->month >= 1 && w->month <= 12 && w->day >= 1
              && w->day <= month_days[w->month - 1] + (w->month == 2 && leap)
              && w->hour >= 0 && w->hour <= 23 && w->min >= 0 && w->min <= 59 && w->sec >= 0 && w->sec <= 59
              && sim_alarm_count < 32;
    if (ok) {
        px_datetime_t now;
        sim_datetime(&now);
        long at = sim_days(w->year, w->month, w->day) * 86400 + (w->hour * 60 + w->min) * 60 + w->sec;
        ok = at > sim_days(now.year, now.month, now.day) * 86400 + (now.hour * 60 + now.min) * 60 + now.sec;
    }
    printf("%6u ms  alarm %04d-%02d-%02d %02d:%02d:%02d \"%.*s\"%s\n", stamp(), (int) w->year, (int) w->month,
           (int) w->day, (int) w->hour, (int) w->min, (int) w->sec, PX_ALARM_TEXT_MAX, text, ok ? "" : ": refused");
    if (!ok)
        return -1;
    sim_alarms[sim_alarm_count].when = *w;
    snprintf(sim_alarms[sim_alarm_count].text, sizeof(sim_alarms[0].text), "%s", text);
    sim_alarm_count++;
    return 0;
}

static int sim_alarm_clear(void) {
    int n = sim_alarm_count;
    sim_alarm_count = 0;
    printf("%6u ms  alarms cleared: %d\n", stamp(), n);
    return n;
}

static const px_api_t sim_api = {
        .version = PX_APP_API_VERSION,
        .screen = screen,
        .show = sim_show,
        .clear = sim_clear,
        .pixel = sim_pixel,
        .get_pixel = sim_get_pixel,
        .fill = sim_fill,
        .line = sim_line,
        .bitmap = sim_bitmap,
        .text = sim_text,
        .text_width = sim_text_width,
        .font_height = sim_font_height,
        .key = sim_key,
        .millis = sim_millis,
        .sleep = sim_sleep,
        .datetime = sim_datetime,
        .random = sim_random,
        .tone = sim_tone,
        .play = sim_play,
        .tone_async = sim_tone_async,
        .play_async = sim_play_async,
        .sound_playing = sim_sound_playing,
        .sound_stop = sim_sound_stop,
        .load = sim_load,
        .save = sim_save,
        .open = sim_open,
        .read = sim_read,
        .write = sim_write,
        .close = sim_close,
        .remove = sim_remove,
        .mkdir = sim_mkdir,
        .list = sim_list,
        .serial_write = sim_serial_write,
        .serial_read = sim_serial_read,
        .ir_send = sim_ir_send,
        .battery_mv = sim_battery_mv,
        .usb_connected = sim_usb_connected,
        .dec = sim_dec_op,
        .dec_from_int = sim_dec_from_int,
        .dec_to_int = sim_dec_to_int,
        .dec_from_string = sim_dec_from_string,
        .dec_to_string = sim_dec_to_string,
        .dec_cmp = sim_dec_cmp,
        .dec_class = sim_dec_class,
        .on_key = sim_on_key,
        .midi_play = sim_midi_play,
        .midi_status = sim_midi_status,
        .box = sim_box,
        .ellipse = sim_ellipse,
        .thick_line = sim_thick_line,
        .polygon = sim_polygon,
        .alarm_set = sim_alarm_set,
        .alarm_clear = sim_alarm_clear,
        .printer = sim_printer,
        .print_ready = sim_print_ready,
        .print_text = sim_print_text,
        .print_screen = sim_print_screen,
        .sprite = sim_sprite,
        .ui_message = sim_ui_message,
        .ui_list = sim_ui_list,
        .ui_form = sim_ui_form,
        .ui_pulldown = sim_ui_pulldown,
        .ui_text = sim_ui_text,
        .ui_number = sim_ui_number,
        .ui_date = sim_ui_date,
        .ui_time = sim_ui_time,
        .ui_title = sim_ui_title,
        .ui_tabs = sim_ui_tabs,
        .ui_view = sim_ui_view,
        .ui_dialog = sim_ui_dialog,
        .ui_view_leave = sim_ui_view_leave,
        .ui_menu_draw = sim_ui_menu_draw,
        .ui_menu_key = sim_ui_menu_key,
};

int main(int argc, char **argv) {
#ifdef __EMSCRIPTEN__
    if (argc < 2) { /* in a page: its drive is /drive, kept in the browser */
        live = true;
        drive_dir = "/drive";
        make_dirs(drive_dir);
        clock_gettime(CLOCK_MONOTONIC, &live_start);
    } else
#endif
    if (argc == 4 && strcmp(argv[1], "--live") == 0) {
        live = true;
        drive_dir = argv[2];
        frame_fd = atoi(argv[3]);
        make_dirs(drive_dir);
        signal(SIGPIPE, SIG_IGN);
        setvbuf(stdout, NULL, _IONBF, 0);
        clock_gettime(CLOCK_MONOTONIC, &live_start);
        dprintf(frame_fd, "%d %d %d\n", PX_SCREEN_W, PX_SCREEN_H, PX_SCREEN_STRIDE);
    } else if (argc < 3) {
        fprintf(stderr, "usage: %s OUT_DIR DRIVE_DIR [WORD...]\n       %s --live DRIVE_DIR FRAME_FD\n", argv[0],
                argv[0]);
        return 2;
    } else {
        out_dir = argv[1];
        drive_dir = argv[2];
        make_dirs(out_dir);
        make_dirs(drive_dir);
        words = argv + 3;
        word_count = argc - 3;
    }
    px = &sim_api;
    int result = app_main();
    sim_sound_stop(); /* a sound still playing stops when the app ends */
    flush_frame();
    printf("%6u ms  app_main returned %d%s\n", stamp(), result, result == PX_EXIT_OFF ? " (turn off)" : "");
    return 0;
}
