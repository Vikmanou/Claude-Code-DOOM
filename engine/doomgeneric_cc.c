// doomgeneric backend for Claude Code (/doom plugin).
//
// Features:
//  - Native 320x200 DOOM framebuffer at authentic 35 FPS (no frame-drop judder)
//  - Dual rendering:
//      1) True-pixel Image mode (/dev/shm ping-pong RGB24) for Kitty/Ghostty/iTerm2
//      2) Ward least-squares optimal 22-glyph solid BMP block Raster renderer
//         (4x8 subpixel sampling + <=1020 color-pair palette budgeting) for all terminals
//  - Context-aware input (gameplay, menus, automap, savegame typing, cheat codes,
//    Always-Run toggle, Shift-to-run, opposite-axis cancellation)
//  - Pure-C stereo DMX SFX + DOOM MUS music (cc_sound.c)
//
// stdin commands (one per line):
//   K <name> [shift]   key pressed (e.g. "K up 0", "K w 1", "K space 0")
//   S <cols> <rows>    Raster dimensions in terminal cells
//   M <pixel|raster>   render mode
//   R                  force redraw of current frame
//   A <0|1|2>          audio mute (0=unmute, 1=mute, 2=toggle)
//   Q                  quit cleanly
//
// stdout messages (one per line):
//   C <pixel|raster>               startup capability hint
//   F <cols> <rows> <base64>       Raster frame (cols*rows u32 triplets [cp, fg, bg])
//   I <path> <w> <h> <gen>         Pixel RGB24 frame in /dev/shm
//   T <autorun> <muted> <mode>     status update for hint bar

#define _GNU_SOURCE
#include "doomgeneric.h"
#include "doomkeys.h"
#include "doomstat.h"
#include "i_video.h"
#include "w_wad.h"
#include "z_zone.h"

#include <ctype.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern int saveStringEnter;
extern int CC_IsMuted(void);
extern void CC_SetMuted(int muted);
extern int CC_ToggleMute(void);
extern void CC_ShutdownAudio(void);

static int out_fd = 1;
static int cols = 80, rows = 25;
static int have_size = 0;
static uint32_t start_ms = 0;
static int pixel_mode = 0;
static int force_redraw = 1;
static int autorun = 0;

static char shm_paths[2][128];
static int shm_slot = 0;
static uint32_t shm_gen = 0;
static int shm_created = 0;

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static void write_all(const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(out_fd, p, n);
        if (w <= 0) exit(0);
        p += w;
        n -= (size_t)w;
    }
}

static void emit_status(void)
{
    char buf[96];
    int n = snprintf(buf, sizeof(buf), "T %d %d %s\n",
                     autorun, CC_IsMuted(), pixel_mode ? "pixel" : "raster");
    if (n > 0) write_all(buf, (size_t)n);
}

static void cleanup_shm(void)
{
    if (shm_created) {
        if (shm_paths[0][0]) unlink(shm_paths[0]);
        if (shm_paths[1][0]) unlink(shm_paths[1]);
        shm_created = 0;
    }
}

static void on_exit_cleanup(void)
{
    CC_ShutdownAudio();
    cleanup_shm();
}

static void on_signal(int sig)
{
    (void)sig;
    cleanup_shm();
    _exit(0);
}

// ---- keys & context-aware input --------------------------------------------

#define QSIZE 128
typedef struct {
    unsigned char pressed;
    unsigned char key;
    unsigned char typed;
} key_ev_t;

static key_ev_t queue[QSIZE];
static int qhead, qtail;
static unsigned char last_typed_char = 0;

// Hold timers per DOOM key code (0 = not held, UINT32_MAX = sticky e.g. autorun)
#define STICKY_HOLD 0xFFFFFFFFu
static uint32_t release_at[256];
static uint32_t last_press_at[256];

// Track recent typed letters so typing "iddqd" doesn't open the menu on 'q'
static char cheat_ring[4];
static uint32_t cheat_ring_ms = 0;

static void record_cheat_char(char c)
{
    uint32_t t = now_ms();
    if (t - cheat_ring_ms > 1500) {
        memset(cheat_ring, 0, sizeof(cheat_ring));
    }
    cheat_ring_ms = t;
    cheat_ring[0] = cheat_ring[1];
    cheat_ring[1] = cheat_ring[2];
    cheat_ring[2] = c;
    cheat_ring[3] = 0;
}

static void push_ev(int pressed, unsigned char key, unsigned char typed)
{
    int next = (qtail + 1) % QSIZE;
    if (next == qhead) return;
    queue[qtail].pressed = (unsigned char)pressed;
    queue[qtail].key = key;
    queue[qtail].typed = typed;
    qtail = next;
}

static void release_key_now(unsigned char key)
{
    if (release_at[key] && release_at[key] != STICKY_HOLD) {
        release_at[key] = 0;
        push_ev(0, key, 0);
    }
}

static void cancel_opposite(unsigned char key)
{
    switch (key) {
    case KEY_UPARROW:    release_key_now(KEY_DOWNARROW); break;
    case KEY_DOWNARROW:  release_key_now(KEY_UPARROW); break;
    case KEY_LEFTARROW:  release_key_now(KEY_RIGHTARROW); break;
    case KEY_RIGHTARROW: release_key_now(KEY_LEFTARROW); break;
    case KEY_STRAFE_L:   release_key_now(KEY_STRAFE_R); break;
    case KEY_STRAFE_R:   release_key_now(KEY_STRAFE_L); break;
    default: break;
    }
}

static void press_doom_key(unsigned char key, unsigned char typed, int is_motion)
{
    uint32_t t = now_ms();

    if (is_motion) {
        cancel_opposite(key);
        if (release_at[key] && release_at[key] != STICKY_HOLD) {
            // Already held (autorepeat): keep smoothly held past next repeat tick.
            release_at[key] = t + 110;
            // Still deliver typed char for cheats if different from action code
            if (typed && typed != key) {
                push_ev(1, typed, typed);
                push_ev(0, typed, 0);
            }
        } else {
            push_ev(1, key, typed);
            // If pressed again within 650 ms (bridging OS initial repeat delay),
            // use smoother hold; otherwise crisp tap hold for aiming accuracy.
            uint32_t dt = t - last_press_at[key];
            uint32_t hold;
            if (key == KEY_LEFTARROW || key == KEY_RIGHTARROW) {
                hold = (dt < 650) ? 160 : 145;
            } else if (key == KEY_FIRE) {
                hold = (dt < 650) ? 150 : 120;
            } else {
                hold = (dt < 650) ? 240 : 210;
            }
            release_at[key] = t + hold;
        }
        last_press_at[key] = t;
    } else {
        // Instant/menu/weapon/toggle key: crisp single pulse
        if (release_at[key] && release_at[key] != STICKY_HOLD) {
            push_ev(0, key, 0);
        }
        push_ev(1, key, typed);
        release_at[key] = t + 65;
        last_press_at[key] = t;
    }
}

static void set_autorun(int on)
{
    autorun = on ? 1 : 0;
    if (autorun) {
        if (!release_at[KEY_RSHIFT])
            push_ev(1, KEY_RSHIFT, 0);
        release_at[KEY_RSHIFT] = STICKY_HOLD;
    } else {
        if (release_at[KEY_RSHIFT]) {
            release_at[KEY_RSHIFT] = 0;
            push_ev(0, KEY_RSHIFT, 0);
        }
    }
    emit_status();
}

static void release_expired(void)
{
    uint32_t t = now_ms();
    for (int k = 0; k < 256; k++) {
        uint32_t exp = release_at[k];
        if (exp && exp != STICKY_HOLD && (int32_t)(t - exp) >= 0) {
            release_at[k] = 0;
            push_ev(0, (unsigned char)k, 0);
        }
    }
}

static void handle_named_key(const char *name, int shift)
{
    if (!name || !name[0]) return;

    // 1. Savegame string input: pass printable characters literally!
    if (saveStringEnter) {
        if (strcmp(name, "return") == 0) { press_doom_key(KEY_ENTER, 0, 0); return; }
        if (strcmp(name, "backspace") == 0) { press_doom_key(KEY_BACKSPACE, 0, 0); return; }
        if (strcmp(name, "escape") == 0) { press_doom_key(KEY_ESCAPE, 0, 0); return; }
        if (strcmp(name, "space") == 0) { press_doom_key(' ', ' ', 0); return; }
        if (name[1] == 0 && (unsigned char)name[0] >= 32 && (unsigned char)name[0] < 127) {
            unsigned char ch = (unsigned char)name[0];
            if (shift && ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
            press_doom_key(ch, ch, 0);
        }
        return;
    }

    // 2. Named special keys (work in both menus and gameplay)
    if (strcmp(name, "up") == 0) {
        if (shift && !autorun) press_doom_key(KEY_RSHIFT, 0, 1);
        press_doom_key(KEY_UPARROW, 0, !menuactive);
        return;
    }
    if (strcmp(name, "down") == 0) {
        if (shift && !autorun) press_doom_key(KEY_RSHIFT, 0, 1);
        press_doom_key(KEY_DOWNARROW, 0, !menuactive);
        return;
    }
    if (strcmp(name, "left") == 0) {
        if (shift && !autorun) press_doom_key(KEY_RSHIFT, 0, 1);
        press_doom_key(KEY_LEFTARROW, 0, !menuactive);
        return;
    }
    if (strcmp(name, "right") == 0) {
        if (shift && !autorun) press_doom_key(KEY_RSHIFT, 0, 1);
        press_doom_key(KEY_RIGHTARROW, 0, !menuactive);
        return;
    }
    if (strcmp(name, "return") == 0)    { press_doom_key(KEY_ENTER, 0, 0); return; }
    if (strcmp(name, "escape") == 0)    { press_doom_key(KEY_ESCAPE, 0, 0); return; }
    if (strcmp(name, "backspace") == 0) { press_doom_key(KEY_BACKSPACE, 0, 0); return; }
    if (strcmp(name, "tab") == 0)       { press_doom_key(KEY_TAB, 0, 0); return; }
    if (strcmp(name, "space") == 0) {
        if (menuactive || gamestate != GS_LEVEL)
            press_doom_key(KEY_ENTER, 0, 0);
        else
            press_doom_key(KEY_FIRE, 0, 1);
        return;
    }
    if (name[0] == 'f' && isdigit((unsigned char)name[1])) {
        int fn = atoi(name + 1);
        static const unsigned char fkeys[13] = {
            0, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
            KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12
        };
        if (fn >= 1 && fn <= 12) press_doom_key(fkeys[fn], 0, 0);
        return;
    }

    if (name[1] != 0) return;

    unsigned char ch = (unsigned char)tolower((unsigned char)name[0]);

    // 3. Menu mode
    if (menuactive) {
        switch (ch) {
        case 'w': press_doom_key(KEY_UPARROW, 0, 0); return;
        case 's': press_doom_key(KEY_DOWNARROW, 0, 0); return;
        case 'a': press_doom_key(KEY_LEFTARROW, 0, 0); return;
        case 'd': press_doom_key(KEY_RIGHTARROW, 0, 0); return;
        case 'e': press_doom_key(KEY_ENTER, 0, 0); return;
        case 'q':
        case '`': press_doom_key(KEY_ESCAPE, 0, 0); return;
        default:  press_doom_key(ch, ch, 0); return;
        }
    }

    // 4. Gameplay & title/intermission screen
    // Apply temporary Shift-to-run when Shift held with movement keys
    if (shift && !autorun && (ch == 'w' || ch == 's' || ch == 'a' || ch == 'd' || ch == ',' || ch == '.')) {
        press_doom_key(KEY_RSHIFT, 0, 1);
    }

    // Track cheat sequence before handling 'q'
    int is_iddqd_q = (ch == 'q' && strcmp(cheat_ring, "idd") == 0 && (now_ms() - cheat_ring_ms) < 1500);
    if (ch >= 'a' && ch <= 'z') {
        record_cheat_char((char)ch);
    }

    if (is_iddqd_q) {
        press_doom_key('q', 'q', 0);
        return;
    }

    switch (ch) {
    case 'w': press_doom_key(KEY_UPARROW, 'w', 1); return;
    case 's': press_doom_key(KEY_DOWNARROW, 's', 1); return;
    case 'a': press_doom_key(KEY_STRAFE_L, 'a', 1); return;
    case 'd': press_doom_key(KEY_STRAFE_R, 'd', 1); return;
    case ',': press_doom_key(KEY_STRAFE_L, ',', 1); return;
    case '.': press_doom_key(KEY_STRAFE_R, '.', 1); return;
    case 'f':
        if (automapactive) press_doom_key('f', 'f', 0); // Classic automap follow toggle
        else press_doom_key(KEY_FIRE, 'f', 1);
        return;
    case 'e': press_doom_key(KEY_USE, 'e', 0); return;
    case 'q':
    case '`': press_doom_key(KEY_ESCAPE, 0, 0); return;
    case 'm': press_doom_key(KEY_TAB, 'm', 0); return; // Automap (Tab is eaten by full pane)
    case 'r': set_autorun(!autorun); return;
    case 'g':
        if (automapactive) press_doom_key('g', 'g', 0); // Classic automap grid toggle
        else press_doom_key(KEY_F11, 0, 0);             // Classic DOOM gamma cycle (0..4)
        return;
    case 'x':
        CC_ToggleMute();
        emit_status();
        return;
    case 'p': press_doom_key(KEY_PAUSE, 'p', 0); return;
    case '+': press_doom_key(KEY_EQUALS, '=', 0); return;
    default:
        if (ch >= 32 && ch < 127)
            press_doom_key(ch, ch, 0);
        return;
    }
}

unsigned char CC_GetTypedChar(unsigned char key)
{
    (void)key;
    return last_typed_char;
}

static char inbuf[8192];
static int inlen;

static void poll_stdin(void)
{
    for (;;) {
        ssize_t n = read(0, inbuf + inlen, sizeof(inbuf) - 1 - (size_t)inlen);
        if (n == 0) exit(0); // Parent closed stdin
        if (n < 0) break;
        inlen += (int)n;
        if (inlen >= (int)sizeof(inbuf) - 1) inlen = 0;
    }
    char *start = inbuf, *nl;
    inbuf[inlen] = 0;
    while ((nl = memchr(start, '\n', (size_t)(inlen - (start - inbuf))))) {
        *nl = 0;
        if (start[0] == 'K' && start[1] == ' ') {
            char kname[32];
            int sh = 0;
            int got = sscanf(start + 2, "%31s %d", kname, &sh);
            if (got >= 1) {
                // Support legacy numeric key protocol too if ever sent
                if (isdigit((unsigned char)kname[0]) && kname[1] != 0) {
                    int code = atoi(kname);
                    if (code > 0 && code < 256)
                        press_doom_key((unsigned char)code, 0, 1);
                } else {
                    handle_named_key(kname, got >= 2 ? sh : 0);
                }
            }
        } else if (start[0] == 'S' && start[1] == ' ') {
            int a, b;
            if (sscanf(start + 2, "%d %d", &a, &b) == 2 && a > 0 && a <= 512 && b > 0 && b <= 256) {
                if (!have_size || cols != a || rows != b) {
                    cols = a;
                    rows = b;
                    have_size = 1;
                    force_redraw = 1;
                }
            }
        } else if (start[0] == 'M' && start[1] == ' ') {
            int want_pixel = (strcmp(start + 2, "pixel") == 0);
            if (want_pixel != pixel_mode) {
                pixel_mode = want_pixel;
                force_redraw = 1;
                emit_status();
            }
        } else if (start[0] == 'R') {
            force_redraw = 1;
        } else if (start[0] == 'A' && start[1] == ' ') {
            int v = atoi(start + 2);
            if (v == 2) CC_ToggleMute();
            else CC_SetMuted(v);
            emit_status();
        } else if (start[0] == 'Q') {
            exit(0);
        }
        start = nl + 1;
    }
    inlen -= (int)(start - inbuf);
    memmove(inbuf, start, (size_t)inlen);
}

// ---- base64 & encoding helpers ---------------------------------------------

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64(const unsigned char *src, size_t n, char *dst)
{
    char *d = dst;
    size_t i = 0;
    for (; i + 2 < n; i += 3) {
        uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
        *d++ = b64[(v >> 18) & 63];
        *d++ = b64[(v >> 12) & 63];
        *d++ = b64[(v >> 6) & 63];
        *d++ = b64[v & 63];
    }
    if (i < n) {
        uint32_t v = ((uint32_t)src[i] << 16) | (i + 1 < n ? ((uint32_t)src[i + 1] << 8) : 0);
        *d++ = b64[(v >> 18) & 63];
        *d++ = b64[(v >> 12) & 63];
        *d++ = (i + 1 < n) ? b64[(v >> 6) & 63] : '=';
        *d++ = '=';
    }
    return (size_t)(d - dst);
}

static inline void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

// ---- Pixel <Image> renderer (zero-copy /dev/shm RGB24) ---------------------

static void emit_pixel_frame(void)
{
    if (!shm_created) {
        pid_t pid = getpid();
        snprintf(shm_paths[0], sizeof(shm_paths[0]), "/dev/shm/cc-doom-%d-0.rgb", (int)pid);
        snprintf(shm_paths[1], sizeof(shm_paths[1]), "/dev/shm/cc-doom-%d-1.rgb", (int)pid);
        shm_created = 1;
    }

    static unsigned char rgb[DOOMGENERIC_RESX * DOOMGENERIC_RESY * 3];
    const pixel_t *src = DG_ScreenBuffer;
    unsigned char *dst = rgb;
    int total = DOOMGENERIC_RESX * DOOMGENERIC_RESY;
    for (int i = 0; i < total; i++) {
        uint32_t p = src[i];
        dst[0] = (unsigned char)((p >> 16) & 255);
        dst[1] = (unsigned char)((p >> 8) & 255);
        dst[2] = (unsigned char)(p & 255);
        dst += 3;
    }

    shm_slot ^= 1;
    shm_gen++;
    const char *path = shm_paths[shm_slot];
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fd < 0) return;
    size_t rem = sizeof(rgb);
    const unsigned char *p = rgb;
    while (rem) {
        ssize_t w = write(fd, p, rem);
        if (w <= 0) break;
        p += w;
        rem -= (size_t)w;
    }
    close(fd);

    char msg[256];
    int n = snprintf(msg, sizeof(msg), "I %s %d %d %u\n",
                     path, DOOMGENERIC_RESX, DOOMGENERIC_RESY, shm_gen);
    if (n > 0) write_all(msg, (size_t)n);
}

// ---- Ultra-sharp Ward-optimal 22-glyph solid BMP Raster renderer -----------

#define DEFAULT_COLOR 0x01000000u
#define MAX_PALETTE_PAIRS 1020

typedef struct {
    uint32_t cp;
    uint32_t fg;
    uint32_t bg;
} cell_t;

// Rounded 5-bit per channel quantization (clean perceptual color, compact pair count)
static inline uint32_t quant5(int r, int g, int b)
{
    r = (r + 4); if (r > 255) r = 255;
    g = (g + 4); if (g > 255) g = 255;
    b = (b + 4); if (b > 255) b = 255;
    return ((uint32_t)(r & 0xF8) << 16) | ((uint32_t)(g & 0xF8) << 8) | (uint32_t)(b & 0xF8);
}

static inline uint32_t quant4(uint32_t c)
{
    if (c == DEFAULT_COLOR) return c;
    int r = (int)((c >> 16) & 255) + 8; if (r > 255) r = 255;
    int g = (int)((c >> 8) & 255) + 8;  if (g > 255) g = 255;
    int b = (int)(c & 255) + 8;         if (b > 255) b = 255;
    return ((uint32_t)(r & 0xF0) << 16) | ((uint32_t)(g & 0xF0) << 8) | (uint32_t)(b & 0xF0);
}

static inline int color_dist(uint32_t a, uint32_t b)
{
    int dr = (int)((a >> 16) & 255) - (int)((b >> 16) & 255);
    int dg = (int)((a >> 8) & 255) - (int)((b >> 8) & 255);
    int db = (int)(a & 255) - (int)(b & 255);
    return dr * dr * 2 + dg * dg * 4 + db * db * 3;
}

// Precomputed area-sampling coordinates for 8x8 subpixels per terminal cell
static int cached_cols = 0, cached_rows = 0;
static int sx_bound[512 * 8 + 1];
static int sy_bound[256 * 8 + 1];

// Sharpened 320x200 RGB buffer (light 4-neighbor unsharp mask boosts small-cell legibility)
static uint32_t sharp_buf[DOOMGENERIC_RESX * DOOMGENERIC_RESY];

static inline int clamp255(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static void sharpen_framebuffer(void)
{
    const int W = DOOMGENERIC_RESX;
    const int H = DOOMGENERIC_RESY;
    const pixel_t *src = DG_ScreenBuffer;

    // Copy borders unchanged
    memcpy(sharp_buf, src, (size_t)W * sizeof(uint32_t));
    memcpy(sharp_buf + (H - 1) * W, src + (H - 1) * W, (size_t)W * sizeof(uint32_t));

    for (int y = 1; y < H - 1; y++) {
        const pixel_t *row = src + y * W;
        const pixel_t *up = row - W;
        const pixel_t *dn = row + W;
        uint32_t *dst = sharp_buf + y * W;
        dst[0] = row[0];
        dst[W - 1] = row[W - 1];
        for (int x = 1; x < W - 1; x++) {
            uint32_t c = row[x];
            uint32_t u = up[x], d = dn[x], l = row[x - 1], r = row[x + 1];

            int cr = (int)((c >> 16) & 255);
            int cg = (int)((c >> 8) & 255);
            int cb = (int)(c & 255);

            int nr = (int)((u >> 16) & 255) + (int)((d >> 16) & 255) +
                     (int)((l >> 16) & 255) + (int)((r >> 16) & 255);
            int ng = (int)((u >> 8) & 255) + (int)((d >> 8) & 255) +
                     (int)((l >> 8) & 255) + (int)((r >> 8) & 255);
            int nb = (int)(u & 255) + (int)(d & 255) +
                     (int)(l & 255) + (int)(r & 255);

            // Subtle unsharp amount (3/16): sharpens silhouettes & HUD digits without haloing
            int or_ = clamp255(cr + (((cr << 2) - nr) * 3) / 16);
            int og_ = clamp255(cg + (((cg << 2) - ng) * 3) / 16);
            int ob_ = clamp255(cb + (((cb << 2) - nb) * 3) / 16);
            dst[x] = ((uint32_t)or_ << 16) | ((uint32_t)og_ << 8) | (uint32_t)ob_;
        }
    }
}

static void update_sample_bounds(int c, int r)
{
    if (c == cached_cols && r == cached_rows) return;
    cached_cols = c;
    cached_rows = r;
    int subw = c * 8;
    int subh = r * 8;
    for (int i = 0; i <= subw; i++)
        sx_bound[i] = (i * DOOMGENERIC_RESX) / subw;
    for (int i = 0; i <= subh; i++)
        sy_bound[i] = (i * DOOMGENERIC_RESY) / subh;
}

// Evaluate Ward score for 64 subpixels (8x8):
// 64 * Delta = (2*(64*r1 - n1*tr)^2 + 4*(64*g1 - n1*tg)^2 + 3*(64*b1 - n1*tb)^2) / (n1*(64-n1))
static inline int64_t ward_score(int r1, int g1, int b1, int n1, int tr, int tg, int tb)
{
    int64_t dr = (int64_t)64 * r1 - (int64_t)n1 * tr;
    int64_t dg = (int64_t)64 * g1 - (int64_t)n1 * tg;
    int64_t db = (int64_t)64 * b1 - (int64_t)n1 * tb;
    int64_t denom = (int64_t)n1 * (64 - n1);
    return (dr * dr * 2 + dg * dg * 4 + db * db * 3) / denom;
}

// Quadrant bitmasks (bit 0=TL, 1=TR, 2=BL, 3=BR)
static const uint32_t quadrant_cp[16] = {
    0x0020, 0x2598, 0x259D, 0x2580, 0x2596, 0x258C, 0x259E, 0x259B,
    0x2597, 0x259A, 0x2590, 0x259C, 0x2584, 0x2599, 0x259F, 0x2588,
};

// Vertical eighth blocks: left k/8 for k = 1..7 (U+258F down to U+2589)
static const uint32_t vert_eighth_cp[8] = {
    0x0020, 0x258F, 0x258E, 0x258D, 0x258C, 0x258B, 0x258A, 0x2589
};

static inline void render_cell(int x, int y, cell_t *out)
{
    int row_r[8] = {0}, row_g[8] = {0}, row_b[8] = {0};
    int col_r[8] = {0}, col_g[8] = {0}, col_b[8] = {0};
    int q_r[4] = {0}, q_g[4] = {0}, q_b[4] = {0};
    int min_r = 255, max_r = 0;
    int min_g = 255, max_g = 0;
    int min_b = 255, max_b = 0;

    int bx = x * 8;
    int by = y * 8;

    for (int sy = 0; sy < 8; sy++) {
        int y0 = sy_bound[by + sy];
        int y1 = sy_bound[by + sy + 1];
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > DOOMGENERIC_RESY) y1 = DOOMGENERIC_RESY;
        int qy = (sy >= 4) ? 2 : 0;

        for (int sx = 0; sx < 8; sx++) {
            int x0 = sx_bound[bx + sx];
            int x1 = sx_bound[bx + sx + 1];
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > DOOMGENERIC_RESX) x1 = DOOMGENERIC_RESX;

            int sr = 0, sg = 0, sb = 0, n = 0;
            for (int py = y0; py < y1; py++) {
                const uint32_t *row = sharp_buf + py * DOOMGENERIC_RESX;
                for (int px = x0; px < x1; px++) {
                    uint32_t p = row[px];
                    sr += (int)((p >> 16) & 255);
                    sg += (int)((p >> 8) & 255);
                    sb += (int)(p & 255);
                    n++;
                }
            }
            if (n > 1) {
                sr /= n;
                sg /= n;
                sb /= n;
            }

            if (sr < min_r) min_r = sr;
            if (sr > max_r) max_r = sr;
            if (sg < min_g) min_g = sg;
            if (sg > max_g) max_g = sg;
            if (sb < min_b) min_b = sb;
            if (sb > max_b) max_b = sb;

            row_r[sy] += sr; row_g[sy] += sg; row_b[sy] += sb;
            col_r[sx] += sr; col_g[sx] += sg; col_b[sx] += sb;
            int qi = qy + (sx >> 2);
            q_r[qi] += sr; q_g[qi] += sg; q_b[qi] += sb;
        }
    }

    int tr = q_r[0] + q_r[1] + q_r[2] + q_r[3];
    int tg = q_g[0] + q_g[1] + q_g[2] + q_g[3];
    int tb = q_b[0] + q_b[1] + q_b[2] + q_b[3];

    // Early-out for flat cells: saves CPU and cuts color-pair count dramatically
    int spread = (max_r - min_r) * 2 + (max_g - min_g) * 4 + (max_b - min_b) * 3;
    if (spread < 54) {
        uint32_t bg = quant5(tr >> 6, tg >> 6, tb >> 6);
        out->cp = 0x0020;
        out->fg = DEFAULT_COLOR;
        out->bg = bg;
        return;
    }

    int64_t best_score = -1;
    int best_kind = 0; // 0 = quadrant (mask 1..14), 1 = horiz eighth (1..7), 2 = vert eighth (1..7)
    int best_id = 0;
    int best_r1 = 0, best_g1 = 0, best_b1 = 0, best_n1 = 32;

    // 1. Test 7 unique quadrant partitions (symmetric complements share identical Ward score)
    static const int q_masks[7] = { 1, 2, 4, 8, 3, 5, 9 };
    for (int i = 0; i < 7; i++) {
        int m = q_masks[i];
        int r1 = 0, g1 = 0, b1 = 0, n1 = 0;
        if (m & 1) { r1 += q_r[0]; g1 += q_g[0]; b1 += q_b[0]; n1 += 16; }
        if (m & 2) { r1 += q_r[1]; g1 += q_g[1]; b1 += q_b[1]; n1 += 16; }
        if (m & 4) { r1 += q_r[2]; g1 += q_g[2]; b1 += q_b[2]; n1 += 16; }
        if (m & 8) { r1 += q_r[3]; g1 += q_g[3]; b1 += q_b[3]; n1 += 16; }
        int64_t sc = ward_score(r1, g1, b1, n1, tr, tg, tb);
        if (sc > best_score) {
            best_score = sc;
            best_kind = 0;
            best_id = m;
            best_r1 = r1; best_g1 = g1; best_b1 = b1; best_n1 = n1;
        }
    }

    // 2. Test 6 horizontal eighth splits (bottom k/8 for k = 1,2,3,5,6,7; k=4 already in quadrants)
    int acc_r = 0, acc_g = 0, acc_b = 0;
    for (int k = 1; k <= 7; k++) {
        int sy = 8 - k;
        acc_r += row_r[sy];
        acc_g += row_g[sy];
        acc_b += row_b[sy];
        if (k == 4) continue;
        int n1 = k * 8;
        int64_t sc = ward_score(acc_r, acc_g, acc_b, n1, tr, tg, tb);
        if (sc > best_score) {
            best_score = sc;
            best_kind = 1;
            best_id = k;
            best_r1 = acc_r; best_g1 = acc_g; best_b1 = acc_b; best_n1 = n1;
        }
    }

    // 3. Test 6 vertical eighth splits (left k/8 for k = 1,2,3,5,6,7; k=4 already in quadrants)
    acc_r = 0; acc_g = 0; acc_b = 0;
    for (int k = 1; k <= 7; k++) {
        int sx = k - 1;
        acc_r += col_r[sx];
        acc_g += col_g[sx];
        acc_b += col_b[sx];
        if (k == 4) continue;
        int n1 = k * 8;
        int64_t sc = ward_score(acc_r, acc_g, acc_b, n1, tr, tg, tb);
        if (sc > best_score) {
            best_score = sc;
            best_kind = 2;
            best_id = k;
            best_r1 = acc_r; best_g1 = acc_g; best_b1 = acc_b; best_n1 = n1;
        }
    }

    int n0 = 64 - best_n1;
    uint32_t fg = quant5(best_r1 / best_n1, best_g1 / best_n1, best_b1 / best_n1);
    uint32_t bg = quant5((tr - best_r1) / n0, (tg - best_g1) / n0, (tb - best_b1) / n0);

    // If quantized colors collapse (or nearly identical), emit a flat solid space cell
    if (fg == bg || color_dist(fg, bg) < 420) {
        out->cp = 0x0020;
        out->fg = DEFAULT_COLOR;
        out->bg = quant5(tr >> 6, tg >> 6, tb >> 6);
        return;
    }

    if (best_kind == 0) {
        // Canonicalize quadrant so fg < bg (cuts unique color pairs in half!)
        int mask = best_id;
        if (fg > bg) {
            uint32_t tmp = fg; fg = bg; bg = tmp;
            mask ^= 15;
        }
        out->cp = quadrant_cp[mask];
        out->fg = fg;
        out->bg = bg;
    } else if (best_kind == 1) {
        // Horizontal eighth blocks U+2581..U+2587
        out->cp = (uint32_t)(0x2580 + best_id);
        out->fg = fg;
        out->bg = bg;
    } else {
        // Vertical eighth blocks U+258F..U+2589
        out->cp = vert_eighth_cp[best_id];
        out->fg = fg;
        out->bg = bg;
    }
}

// ---- Strict <=1020 color-pair palette budgeting ----------------------------
// Claude Code's Raster supports 1024 distinct (fg, bg) pairs per frame.
// Ensuring we never exceed 1020 keeps the HUD, weapon, and scene true-color.

#define HT_SIZE 65536
#define HT_MASK (HT_SIZE - 1)

typedef struct {
    uint32_t gen;
    uint64_t key;    // ((uint64_t)fg << 32) | bg
    int weight;      // frequency * priority (HUD weighted higher)
    int next_idx;    // index in pair_list
} ht_slot_t;

typedef struct {
    uint32_t fg;
    uint32_t bg;
    int weight;
    int remap;       // index in pair_list after capping
} pair_entry_t;

static ht_slot_t ht[HT_SIZE];
static uint32_t ht_cur_gen = 0;
static pair_entry_t *pair_list = NULL;
static int pair_list_cap = 0;

static inline void ht_reset(void)
{
    ht_cur_gen++;
    if (ht_cur_gen == 0) {
        memset(ht, 0, sizeof(ht));
        ht_cur_gen = 1;
    }
}

static inline uint32_t hash_pair(uint32_t fg, uint32_t bg)
{
    uint64_t x = ((uint64_t)fg << 32) | bg;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (uint32_t)x & HT_MASK;
}

static int cmp_pair_weight_desc(const void *a, const void *b)
{
    int wa = ((const pair_entry_t *)a)->weight;
    int wb = ((const pair_entry_t *)b)->weight;
    return (wb > wa) - (wb < wa);
}

static int count_unique_pairs(const cell_t *cells, int count, int r_rows, int c_cols)
{
    ht_reset();
    int unique = 0;
    int hud_row = (r_rows * 4) / 5;
    uint32_t gen = ht_cur_gen;

    for (int i = 0; i < count; i++) {
        uint32_t fg = cells[i].fg;
        uint32_t bg = cells[i].bg;
        uint64_t key = ((uint64_t)fg << 32) | bg;
        uint32_t h = hash_pair(fg, bg);
        int w = (i / c_cols >= hud_row) ? 4 : 1;
        for (int probe = 0; probe < HT_SIZE; probe++) {
            if (ht[h].gen != gen) {
                ht[h].gen = gen;
                ht[h].key = key;
                ht[h].weight = w;
                ht[h].next_idx = unique;
                if (unique < pair_list_cap) {
                    pair_list[unique].fg = fg;
                    pair_list[unique].bg = bg;
                    pair_list[unique].weight = w;
                    pair_list[unique].remap = unique;
                }
                unique++;
                break;
            }
            if (ht[h].key == key) {
                ht[h].weight += w;
                if (ht[h].next_idx < pair_list_cap)
                    pair_list[ht[h].next_idx].weight += w;
                break;
            }
            h = (h + 1) & HT_MASK;
        }
        if (unique >= HT_SIZE / 2) break;
    }
    return unique;
}

static void enforce_palette_budget(cell_t *cells, int count, int c_cols, int r_rows)
{
    if (count > pair_list_cap) {
        pair_list_cap = count + 256;
        pair_list = (pair_entry_t *)realloc(pair_list, (size_t)pair_list_cap * sizeof(pair_entry_t));
    }

    int unique = count_unique_pairs(cells, count, r_rows, c_cols);
    if (unique <= MAX_PALETTE_PAIRS) return;

    // Pass 1: Step non-HUD scene colors to 4-bit rounding (imperceptible in motion,
    // slashes unique color pairs by ~60-75% while keeping the HUD at full 5-bit!)
    int hud_start = ((r_rows * 4) / 5) * c_cols;
    for (int i = 0; i < hud_start; i++) {
        cells[i].fg = quant4(cells[i].fg);
        cells[i].bg = quant4(cells[i].bg);
        if (cells[i].cp != 0x0020 && cells[i].fg == cells[i].bg) {
            cells[i].cp = 0x0020;
            cells[i].fg = DEFAULT_COLOR;
        }
    }

    unique = count_unique_pairs(cells, count, r_rows, c_cols);
    if (unique <= MAX_PALETTE_PAIRS) return;

    // Pass 2: Hard-cap to top MAX_PALETTE_PAIRS weighted pairs and remap rare ones
    // to their perceptually nearest pair in the kept palette.
    int capped_unique = (unique < pair_list_cap) ? unique : pair_list_cap;
    qsort(pair_list, (size_t)capped_unique, sizeof(pair_entry_t), cmp_pair_weight_desc);

    ht_reset();
    uint32_t gen = ht_cur_gen;
    for (int i = 0; i < capped_unique; i++) {
        int target = i;
        if (i >= MAX_PALETTE_PAIRS) {
            uint32_t fg = pair_list[i].fg;
            uint32_t bg = pair_list[i].bg;
            int best_d = 0x7fffffff;
            target = 0;
            int is_flat = (fg == DEFAULT_COLOR);
            for (int j = 0; j < MAX_PALETTE_PAIRS; j++) {
                if ((pair_list[j].fg == DEFAULT_COLOR) != is_flat) continue;
                int d = color_dist(bg, pair_list[j].bg);
                if (!is_flat) d += color_dist(fg, pair_list[j].fg);
                if (d < best_d) {
                    best_d = d;
                    target = j;
                    if (d == 0) break;
                }
            }
        }
        uint64_t key = ((uint64_t)pair_list[i].fg << 32) | pair_list[i].bg;
        uint32_t h = hash_pair(pair_list[i].fg, pair_list[i].bg);
        for (int probe = 0; probe < HT_SIZE; probe++) {
            if (ht[h].gen != gen) {
                ht[h].gen = gen;
                ht[h].key = key;
                ht[h].next_idx = target;
                break;
            }
            h = (h + 1) & HT_MASK;
        }
    }

    for (int i = 0; i < count; i++) {
        uint64_t key = ((uint64_t)cells[i].fg << 32) | cells[i].bg;
        uint32_t h = hash_pair(cells[i].fg, cells[i].bg);
        int found = 0;
        for (int probe = 0; probe < HT_SIZE; probe++) {
            if (ht[h].gen != gen) break;
            if (ht[h].key == key) {
                int idx = ht[h].next_idx;
                cells[i].fg = pair_list[idx].fg;
                cells[i].bg = pair_list[idx].bg;
                found = 1;
                break;
            }
            h = (h + 1) & HT_MASK;
        }
        if (!found) {
            cells[i].fg = pair_list[0].fg;
            cells[i].bg = pair_list[0].bg;
        }
    }
}

static void emit_raster_frame(void)
{
    int c = cols, r = rows;
    int count = c * r;
    size_t raw = (size_t)count * 12;

    static cell_t *cellbuf = NULL;
    static unsigned char *bin = NULL;
    static char *line = NULL;
    static size_t cap = 0;

    if (raw > cap) {
        cap = raw;
        cellbuf = (cell_t *)realloc(cellbuf, (size_t)count * sizeof(cell_t));
        bin = (unsigned char *)realloc(bin, raw);
        line = (char *)realloc(line, (raw * 4) / 3 + 64);
    }

    update_sample_bounds(c, r);
    sharpen_framebuffer();

    cell_t *cp = cellbuf;
    for (int y = 0; y < r; y++) {
        for (int x = 0; x < c; x++, cp++) {
            render_cell(x, y, cp);
        }
    }

    enforce_palette_budget(cellbuf, count, c, r);

    unsigned char *p = bin;
    for (int i = 0; i < count; i++, p += 12) {
        put32(p, cellbuf[i].cp);
        put32(p + 4, cellbuf[i].fg);
        put32(p + 8, cellbuf[i].bg);
    }

    int n = sprintf(line, "F %d %d ", c, r);
    n += (int)base64(bin, raw, line + n);
    line[n++] = '\n';
    write_all(line, (size_t)n);
}

// Fast 64-bit hash of the 320x200 framebuffer to skip redundant idle frames
static uint64_t hash_framebuffer(void)
{
    const uint64_t *p = (const uint64_t *)DG_ScreenBuffer;
    size_t n = (DOOMGENERIC_RESX * DOOMGENERIC_RESY * sizeof(pixel_t)) / sizeof(uint64_t);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t last_fb_hash = 0;
static int have_hash = 0;
static int gamma_applied = 0;

void DG_DrawFrame(void)
{
    poll_stdin();

    // Default to DOOM's authentic gamma level 1 on first frame if config left it at 0,
    // making dark corridors legible on dark terminals (user can still cycle 0..4 with 'g').
    if (!gamma_applied) {
        gamma_applied = 1;
        if (usegamma == 0) {
            usegamma = 1;
            I_SetPalette(W_CacheLumpName("PLAYPAL", PU_CACHE));
        }
    }

    // Wait briefly on startup for the plugin's exact S <cols> <rows> so we never
    // emit a wrong-size frame while the pane is opening.
    if (!have_size && !pixel_mode && (now_ms() - start_ms) < 120) {
        return;
    }

    uint64_t h = hash_framebuffer();
    if (!force_redraw && have_hash && h == last_fb_hash) {
        return;
    }
    last_fb_hash = h;
    have_hash = 1;
    force_redraw = 0;

    if (pixel_mode)
        emit_pixel_frame();
    else
        emit_raster_frame();
}

// ---- platform hooks --------------------------------------------------------

void DG_Init(void) {}

void DG_SleepMs(uint32_t ms) { usleep(ms * 1000u); }

uint32_t DG_GetTicksMs(void) { return now_ms(); }

int DG_GetKey(int *pressed, unsigned char *key)
{
    poll_stdin();
    release_expired();
    if (qhead == qtail) return 0;
    key_ev_t e = queue[qhead];
    qhead = (qhead + 1) % QSIZE;
    *pressed = e.pressed;
    *key = e.key;
    last_typed_char = e.typed;
    return 1;
}

void DG_SetWindowTitle(const char *title) { (void)title; }

static int detect_pixel_terminal(void)
{
    const char *tmux = getenv("TMUX");
    if (tmux && tmux[0]) return 0; // Safe default inside tmux
    const char *kitty = getenv("KITTY_WINDOW_ID");
    if (kitty && kitty[0]) return 1;
    const char *ghostty = getenv("GHOSTTY_RESOURCES_DIR");
    if (ghostty && ghostty[0]) return 1;
    const char *tp = getenv("TERM_PROGRAM");
    if (tp && (strcmp(tp, "ghostty") == 0 || strcmp(tp, "iTerm.app") == 0)) return 1;
    return 0;
}

int main(int argc, char **argv)
{
    // Frames own the real stdout; DOOM's own logs go to stderr.
    out_fd = dup(1);
    dup2(2, 1);
    fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);

#ifdef F_SETPIPE_SZ
    // Raise pipe capacity up to 1 MB so large terminal frames never stall writes.
    fcntl(out_fd, F_SETPIPE_SZ, 1024 * 1024);
#endif

    atexit(on_exit_cleanup);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, on_signal);

    // Announce terminal graphics capability to the plugin (stay in raster until plugin confirms)
    int can_pixel = detect_pixel_terminal();
    const char *cap_msg = can_pixel ? "C pixel\n" : "C raster\n";
    write_all(cap_msg, strlen(cap_msg));

    start_ms = now_ms();
    doomgeneric_Create(argc, argv);
    emit_status();
    for (;;) doomgeneric_Tick();
}
