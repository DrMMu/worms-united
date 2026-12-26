/* wide.c - a wider view of the playfield (widescreen).
 *
 * WRMS.EXE draws the playfield 320 pixels wide into a picture of its own (320 x 168 at 0x54b2f0), out of a
 * world of 960 columns, and copies that picture to the screen; the 32 rows below it are the status strip.  The
 * function at 0x4052d1 draws one frame: the sky, the mountains, the water and the landscape first (0x406d51,
 * which composes three layers per band of rows with 0x4302cc), then everything else on top of them, and at the
 * end the copy to the screen (0x4371a7) and the page flip.
 *
 * For a view of W columns the frame is drawn more than once:
 *   - the layers are composed once, W columns wide, by a version of 0x4302cc in C (the layers wrap or are as
 *     wide as the world, so they simply go on to the right);
 *   - the rest of the frame function runs once per 320-column window of the wide view, with the camera moved
 *     to that window and the window's part of the layers as its background.  The windows at the sides are
 *     drawn first, with the screen and the interrupts left alone, and the game's memory is put back after each
 *     of them, so only the last run - the game's own, at its own camera position - counts for the game (a run
 *     changes nothing but the program's data and stack: WIDE_DEBUG=1 lists what it changes);
 *   - the windows together are the wide picture of that frame.  It is kept per screen page and shown in
 *     place of the page for as long as the game does not draw something else there.
 *
 * What the game draws at fixed places of its 320 columns (the clock, the weapon panel, messages, the icons) is
 * left out of the windows at the sides, so it is drawn once, in the game's own window: in the middle of the
 * wide view, except near the ends of the world.  WIDE_DEBUG=2 logs where the windows do not agree.
 *
 * The recompiled functions named here call wrms_hook first (tools/gen_all.py lists them). */
#include <stdlib.h>
#include <string.h>

#include "../rt/rt.h"
#include "hdzoom.h"
#include "wide.h"
#include "wrms.h"

#define VIEW 0x54b2f0u       /* the game's picture of the playfield */
#define VIEW_W 320
#define VIEW_H 168
#define WORLD_W 960
#define CAM_X 0x628b8cu      /* the left column of the view in the world */
#define ZOOM 0x628b88u       /* 0x10000: one to one (the zoomed out views are drawn by another function) */
#define PAGED 0x625510u      /* non-zero: the game draws to the hidden screen page and flips */
#define DATA_LO 0x450000u    /* the program's data and stack: what a run of the frame function may change */
#define DATA_HI 0x671200u

/* the steps of the frame function that draw at fixed places of the screen (or only the status strip, or the
 * palette, or flip the page): not run for the windows at the sides */
static const uint32_t FIXED[] = {
    0x40118au, /* the turn's clock */
    0x401fc8u, /* the teams' energy bars (status strip) */
    0x403c99u, /* a blinking icon */
    0x403f55u, /* an icon at the top */
    0x404a32u, /* the weapon panel */
    0x404c24u, /* the weapon panel's highlight */
    0x4050fcu, /* icons */
    0x4051c1u, /* a blinking icon */
    0x40115cu, /* a marker at the bottom */
    0x410593u, /* the palette */
    0x417f59u, /* the sliding panels over the whole view */
    0x43761fu, /* the line of text at the bottom (messages, the weapon's name) */
    0x4026f3u, /* the teams' energy bars sliding in at the top */
    0x4025a1u, /* the wind (status strip) */
    0x401dc5u, /* the status strip */
    0x4069a1u, /* the page flip */
};

/* steps used with the pointer: they stay in the game's own window.  The other fixed steps draw the HUD, which
 * is moved to the left edge or the middle of the wide view */
static const uint32_t KEEP[] = {
    0x404a32u, /* the weapon panel */
    0x404c24u, /* the weapon panel's highlight */
    0x417f59u, /* the sliding panels over the whole view */
};

/* PASS_BARE: the game's own window once more, without the HUD; where the game's own run differs from it, there
 * is HUD */
enum { PASS_NONE, PASS_SIDE, PASS_OWN, PASS_LAYERS, PASS_BARE };

static volatile int g_want;                /* the width asked for (set from the UI thread); 0: the game's own */
static int g_pass, g_cam, g_left, g_w;     /* the run in progress, its camera, the wide view's left column, width */
static int g_layers_done;
static int g_trim;                         /* columns composed left of the view shown, 0..3 */
static uint8_t g_layers[VIEW_H][WIDE_MAX]; /* the composed layers of this frame */
static uint8_t g_layer_row[VIEW_H];
static uint8_t g_out[VIEW_H][WIDE_MAX];    /* this frame's wide picture */
static uint8_t g_bare[VIEW_H][VIEW_W];     /* the game's own window without the HUD */
static uint8_t g_page[4][VIEW_H][WIDE_MAX];

/* small fixed sprites that go to the left edge of the wide view, kept apart from the playfield: the grenade's tip
 * above the logo and the blinking R of the instant replay.  A rectangle cut out of the HUD would take with it the
 * text or team bars that cross their places in the middle. */
typedef struct {
    int x, y, w, h;
    void (*draw)(void);
    int on; /* drawn in this frame */
    uint8_t pix[18][20], set[18][20];
} Sprite;
static Sprite g_tip = {44, 161, 20, 7, wrms_40115c}, g_replay = {8, 12, 16, 18, wrms_403f55};
static int g_page_w[4], g_page_x[4];
static uint8_t *g_save;
static int g_debug = -1;
static uint32_t g_skip[64];
static int g_nskip;

/* vga.c */
extern int vga_inhibit;       /* writes to the screen and its registers are dropped */
extern int vga_wide_owner;    /* the write in progress is the game's copy of the playfield */
extern uint8_t vga_wide_valid[4];

void wide_set_width(int w)
{
    if (w <= VIEW_W) {
        g_want = 0;
        return;
    }
    if (w > WIDE_MAX) w = WIDE_MAX;
    g_want = w & ~3;
}

int wide_width(void)
{
    return g_want;
}

int wide_page(int page, const uint8_t **rows, int *w, int *x)
{
    page &= 3;
    if (!vga_wide_valid[page] || g_page_w[page] == 0) return 0;
    *rows = &g_page[page][0][0];
    *w = g_page_w[page];
    *x = g_page_x[page];
    return VIEW_H;
}

static void init(void)
{
    const char *e = getenv("WIDE_DEBUG"), *s = getenv("WIDE_SKIP");
    size_t i;
    g_debug = e ? atoi(e) : 0;
    for (i = 0; i < sizeof FIXED / sizeof FIXED[0]; i++) g_skip[g_nskip++] = FIXED[i];
    while (s && *s && g_nskip < 64) { /* debugging: more steps to leave out */
        char *q;
        g_skip[g_nskip++] = (uint32_t)strtoul(s, &q, 16);
        s = *q ? q + 1 : q;
    }
}

/* ---- debugging: what a run of the frame function changes in the guest's memory (WIDE_DEBUG=1) ------------- */
static void debug_changes(void)
{
    static uint8_t *before;
    static int count;
    uint32_t a, lo = 0, n = 0;
    int in = 0, sample = ++count % 64 == 0;
    if (before == NULL) before = (uint8_t *)malloc(RT_MEM_SIZE);
    if (before != NULL && sample) memcpy(before, M, RT_MEM_SIZE);
    g_pass = PASS_OWN;
    PUSH32(0);
    wrms_4052d1();
    g_pass = PASS_NONE;
    if (before == NULL || !sample) return;
    for (a = 0; a < RT_MEM_SIZE; a++) {
        int d = M[a] != before[a];
        if (d && !in) lo = a, in = 1, n = 0;
        if (d)
            n = 0;
        else
            n++;
        if (in && n > 4096) {
            rt_log("wide: the frame changed %06x..%06x", lo, a - n);
            in = 0;
        }
    }
}

/* ---- the layers, W columns wide ---------------------------------------------------------------------------- */
/* 0x4302cc(layer1, layer2, layer3, dest, stride1, stride2, stride3, dest stride, rows, x1, x2, x3): per pixel
 * the first layer whose byte has bit 7 clear (the third as it is).  A layer is read four columns at a time
 * from its x on; a layer narrower than the world starts again at column `stride - 4` (its rows have four
 * columns more than its period). */
static int hook_compose(void)
{
    uint32_t a[13];
    uint32_t period[3], x[3], r, g;
    int i, j, row, cols = g_w;
    if (g_pass != PASS_LAYERS) return 0;
    for (i = 1; i <= 12; i++) a[i] = RD32(R.esp + 4u * (uint32_t)i);
    if ((int32_t)a[9] <= 0) { /* no rows (the original returns at once) */
        R.esp += 4u;
        return 1;
    }
    row = (int)((a[4] - VIEW) / VIEW_W);
    if (a[8] != VIEW_W || (a[4] - VIEW) % VIEW_W != 0 || row < 0 || row + (int)a[9] > VIEW_H) return 0;
    for (i = 0; i < 3; i++) period[i] = a[5 + i] == WORLD_W ? a[5 + i] : a[5 + i] - 4u;
    for (r = 0; r < a[9]; r++) {
        const uint8_t *l1 = M + ((a[1] + r * a[5]) & RT_MEM_MASK), *l2 = M + ((a[2] + r * a[6]) & RT_MEM_MASK),
                      *l3 = M + ((a[3] + r * a[7]) & RT_MEM_MASK);
        uint8_t *o = g_layers[row + (int)r];
        x[0] = a[10];
        x[1] = a[11];
        x[2] = a[12];
        for (g = 0; g < (uint32_t)cols; g += 4) {
            for (j = 0; j < 4; j++) {
                uint8_t b = l1[x[0] + (uint32_t)j];
                if (b & 0x80) {
                    b = l2[x[1] + (uint32_t)j];
                    if (b & 0x80) b = l3[x[2] + (uint32_t)j];
                }
                o[g + (uint32_t)j] = b;
            }
            for (i = 0; i < 3; i++) {
                x[i] += 4;
                if (x[i] > period[i]) x[i] -= period[i];
            }
        }
        g_layer_row[row + (int)r] = 1;
    }
    R.esp += 4u;
    return 1;
}

/* 0x406d51(eax = camera x, edx = camera y): the layers of one frame */
static int hook_layers(void)
{
    int r, d;
    if ((g_pass != PASS_SIDE && g_pass != PASS_OWN && g_pass != PASS_BARE) || g_w == 0) return 0;
    if (!g_layers_done) {
        Cpu regs = R;
        int pass = g_pass;
        memset(g_layer_row, 0, sizeof g_layer_row);
        R.eax = (uint32_t)g_left;
        g_pass = PASS_LAYERS;
        PUSH32(0);
        wrms_406d51();
        g_pass = pass;
        R = regs;
        g_layers_done = 1;
    }
    d = g_cam - g_left;
    for (r = 0; r < VIEW_H; r++)
        if (g_layer_row[r]) memcpy(M + VIEW + (uint32_t)r * VIEW_W, g_layers[r] + d, VIEW_W);
    R.esp += 4u;
    return 1;
}

/* ---- the frame --------------------------------------------------------------------------------------------- */
static void take_window(void)
{
    int r, d = g_cam - g_left;
    if (g_debug & 2) {
        static int left = 200;
        int x0 = 9999, x1 = -1, y0 = 9999, y1 = -1, n = 0, c;
        for (r = 0; r < VIEW_H; r++)
            for (c = 0; c < VIEW_W; c++)
                if (g_out[r][d + c] != 0xFF && g_out[r][d + c] != M[VIEW + (uint32_t)r * VIEW_W + (uint32_t)c]) {
                    n++;
                    if (c < x0) x0 = c;
                    if (c > x1) x1 = c;
                    if (r < y0) y0 = r;
                    if (r > y1) y1 = r;
                }
        if (n && left > 0) {
            left--;
            rt_log("wide: window at %d differs from the others in %d pixels, x %d..%d y %d..%d", d, n, x0 + d, x1 + d,
                   y0, y1);
        }
    }
    for (r = 0; r < VIEW_H; r++) memcpy(g_out[r] + d, M + VIEW + (uint32_t)r * VIEW_W, VIEW_W);
}

static void side_window(int cam, int hd_col, int pass)
{
    Cpu regs = R;
    if (g_save == NULL) g_save = (uint8_t *)malloc(DATA_HI - DATA_LO);
    if (g_save == NULL) return;
    memcpy(g_save, M + DATA_LO, DATA_HI - DATA_LO);
    WR32(CAM_X, (uint32_t)cam);
    g_cam = cam;
    g_pass = pass;
    vga_inhibit++;
    rt_in_irq++; /* no interrupts: rt_poll returns at once */
    if (hd_col >= 0) hdzoom_side(hd_col);
    PUSH32(0);
    wrms_4052d1();
    rt_in_irq--;
    vga_inhibit--;
    if (hd_col >= 0)
        hdzoom_side_done();
    else {
        take_window();
        if (pass == PASS_BARE) {
            int r;
            for (r = 0; r < VIEW_H; r++) memcpy(g_bare[r], M + VIEW + (uint32_t)r * VIEW_W, VIEW_W);
        }
    }
    memcpy(M + DATA_LO, g_save, DATA_HI - DATA_LO);
    R = regs;
}

/* a zoomed-out frame (the zoom between turns), drawn at a higher resolution by hdzoom.c: the windows at the sides
 * run with the camera moved by their distance in the world (columns times the zoom); hdzoom.c keeps their
 * objects and what is drawn over them */
static int hook_frame_zoomed(int x)
{
    uint32_t zoom = RD32(ZOOM);
    int wc, off;
    if (!hdzoom_begin(x, zoom, &wc, &off)) return 0;
    if (off > 0) side_window(x + (int)(((int64_t)(0 - off) * zoom) >> 16), 0, PASS_SIDE);
    if (off + VIEW_W < wc) side_window(x + (int)(((int64_t)(wc - VIEW_W - off) * zoom) >> 16), wc - VIEW_W, PASS_SIDE);
    WR32(CAM_X, (uint32_t)x);
    g_pass = PASS_OWN;
    PUSH32(0);
    wrms_4052d1();
    g_pass = PASS_NONE;
    R.esp += 4u;
    return 1;
}

static int hook_frame(void)
{
    int x, off, w = g_want;
    if (g_pass != PASS_NONE) return 0;
    if (g_debug < 0) init();
    if (g_debug & 1) {
        debug_changes();
        R.esp += 4u;
        return 1;
    }
    g_w = 0;
    x = (int)RD32(CAM_X);
    if (w != 0 && RD32(ZOOM) != 0x10000u && RD32(PAGED) != 0u) return hook_frame_zoomed(x);
    if (w == 0 || RD32(ZOOM) != 0x10000u || RD32(PAGED) == 0u || x < 0 || x > WORLD_W - VIEW_W) return 0;
    g_w = w < WIDE_MAX - 4 ? w : WIDE_MAX - 4;
    g_left = x - (g_w - VIEW_W) / 2;
    if (g_left > WORLD_W - g_w) g_left = WORLD_W - g_w;
    if (g_left < 0) g_left = 0;
    g_trim = g_left & 3; /* the layers are read four columns at a time: compose from the column before */
    g_left -= g_trim;
    if (g_trim) g_w += 4;
    off = x - g_left;
    g_layers_done = 0;
    g_tip.on = g_replay.on = 0;
    if (g_debug & 2) memset(g_out, 0xFF, sizeof g_out);
    if (off > 0) side_window(g_left, -1, PASS_SIDE);
    if (off + VIEW_W < g_w) side_window(g_left + g_w - VIEW_W, -1, PASS_SIDE);
    side_window(x, -1, PASS_BARE); /* last: it lies over the windows at the sides */
    g_cam = x;
    g_pass = PASS_OWN;
    PUSH32(0);
    wrms_4052d1();
    g_pass = PASS_NONE;
    R.esp += 4u;
    return 1;
}

/* a sprite's step in the game's own run of a wide frame: the sprite is taken, not left in the view
 * (hook_view_copy puts it at the left edge).  Drawn over 0x00 and over 0xFF, its pixels are those that come out
 * the same both times.  The game's memory is put back between the two, so the step counts once (the R's blink). */
static int hook_sprite(Sprite *sp)
{
    static int nested;
    uint8_t before[18][20];
    Cpu regs = R;
    int r, c, pass;
    if (nested || g_pass != PASS_OWN || g_w == 0) return 0;
    if (g_save == NULL) g_save = (uint8_t *)malloc(DATA_HI - DATA_LO);
    if (g_save == NULL) return 0;
    for (r = 0; r < sp->h; r++) memcpy(before[r], M + VIEW + (uint32_t)(sp->y + r) * VIEW_W + sp->x, (size_t)sp->w);
    memcpy(g_save, M + DATA_LO, DATA_HI - DATA_LO);
    nested = 1;
    rt_in_irq++; /* no interrupts (rt_poll returns at once): what they do would be lost with the memory put back */
    for (pass = 0; pass < 2; pass++) {
        if (pass) memcpy(M + DATA_LO, g_save, DATA_HI - DATA_LO);
        R = regs;
        for (r = 0; r < sp->h; r++)
            memset(M + VIEW + (uint32_t)(sp->y + r) * VIEW_W + sp->x, pass ? 0xFF : 0, (size_t)sp->w);
        PUSH32(0);
        sp->draw();
        for (r = 0; r < sp->h; r++) {
            const uint8_t *v = M + VIEW + (uint32_t)(sp->y + r) * VIEW_W + sp->x;
            for (c = 0; c < sp->w; c++) {
                if (pass == 0)
                    sp->pix[r][c] = v[c];
                else
                    sp->set[r][c] = v[c] == sp->pix[r][c];
            }
        }
    }
    rt_in_irq--;
    nested = 0;
    for (r = 0; r < sp->h; r++) memcpy(M + VIEW + (uint32_t)(sp->y + r) * VIEW_W + sp->x, before[r], (size_t)sp->w);
    sp->on = 1;
    R.esp += 4u;
    return 1;
}

static void put_sprite(const Sprite *sp)
{
    int r, c;
    if (!sp->on) return;
    for (r = 0; r < sp->h; r++)
        for (c = 0; c < sp->w; c++)
            if (sp->set[r][c]) g_out[sp->y + r][g_trim + sp->x + c] = sp->pix[r][c];
}

/* a step of the HUD in the game's own run of a zoomed-out frame: hdzoom.c is told what it draws, so that it stands
 * in the wide picture where it does at one to one.  The step runs once, as ever, and its pixels are those that it
 * changes (as at one to one, where the run without the HUD is compared): zoomed frames have no time to spare for
 * more. */
static int hook_zoom_hud(void (*draw)(void), int left)
{
    static int nested;
    static uint8_t before[VIEW_H * VIEW_W], set[VIEW_H * VIEW_W];
    const uint8_t *view = M + VIEW;
    int i;
    if (nested || g_pass != PASS_OWN || !hdzoom_hud_wanted()) return 0;
    memcpy(before, view, sizeof before);
    nested = 1;
    PUSH32(0);
    draw();
    nested = 0;
    for (i = 0; i < VIEW_H * VIEW_W; i++) set[i] = view[i] != before[i];
    hdzoom_hud_add(before, view, set, left);
    R.esp += 4u;
    return 1;
}

/* 0x4371a7(eax = the picture, edx = a screen page): the game's copy of the playfield to the screen */
static int hook_view_copy(void)
{
    static int nested;
    int page, r, shown, mid;
    if (nested || g_pass != PASS_OWN || g_w == 0 || R.eax != VIEW) return 0;
    page = (int)(((R.edx - 0xA0000u) >> 14) & 3u);
    /* the HUD: what the game's run has and the bare one has not.  The clock goes to the left edge, the rest
     * (team bars, the weapon's name, messages) to the middle; the grenade's tip and the replay's R are put at the left edge last */
    shown = g_w - (g_trim ? 4 : 0);
    mid = g_trim + (shown - VIEW_W) / 2;
    for (r = 0; r < VIEW_H; r++) {
        const uint8_t *v = M + VIEW + (uint32_t)r * VIEW_W;
        int c;
        for (c = 0; c < VIEW_W; c++)
            if (v[c] != g_bare[r][c]) {
                int clock = c < 48 && r >= 128 && r < 154;
                g_out[r][(clock ? g_trim : mid) + c] = v[c];
            }
    }
    put_sprite(&g_tip);
    put_sprite(&g_replay);
    hdzoom_drop_page(page);
    for (r = 0; r < VIEW_H; r++) memcpy(g_page[page][r], g_out[r] + g_trim, (size_t)shown);
    g_page_w[page] = shown;
    g_page_x[page] = g_cam - g_left - g_trim;
    nested = 1;
    vga_wide_owner++;
    PUSH32(0);
    wrms_4371a7();
    vga_wide_owner--;
    nested = 0;
    vga_wide_valid[page] = 1;
    R.esp += 4u;
    return 1;
}

/* ---- the pointer ------------------------------------------------------------------------------------------
 * The game reads the mouse once per frame (0x40686a), adds the motion to its pointer (0x417ce5: 0x461cc4,
 * 0x461cc8, at most 317 and 167) and draws it into its picture of the playfield (0x417dac: 16 x 14 pixels from
 * 0x51c800, 320 a row, 0x80 clear).  At the game's 25 or so frames a second it trails the hand.  Here the game
 * does not draw it; the runtime draws it into every frame it presents (wide_pointer), where the game's pointer is
 * plus the motion the game has not taken in yet, as long as the game draws it (it did in the last 120 ms). */
#define PTR_X 0x461cc4u
#define PTR_Y 0x461cc8u
#define PTR_PIC 0x51c800u
static uint64_t g_ptr_time;     /* when the game last drew it */
static uint8_t g_ptr_pic[14][16]; /* its picture then (the game builds it there for the drawing) */

int wide_pointer(int page, int *x, int *y, const uint8_t **pic)
{
    int dx, dy, px, py;
    (void)page;
    if (g_ptr_time == 0 || host_time_us() - g_ptr_time > 120000u) return 0; /* the game does not draw it now */
    mouse_unseen(&dx, &dy);
    px = (int)RD32(PTR_X) + dx;
    py = (int)RD32(PTR_Y) + dy;
    *x = px < 0 ? 0 : px > 0x13d ? 0x13d : px;
    *y = py < 0 ? 0 : py > 0xa7 ? 0xa7 : py;
    *pic = &g_ptr_pic[0][0];
    return 1;
}

/* 0x4371a7 for a zoomed-out view: when hdzoom.c made a dense picture of it, the copy runs as the page's owner
 * (as for a wide picture), so the dense picture stands for the page until the game draws something else there */
static int hook_hd_copy(void)
{
    static int nested;
    int page;
    if (nested || R.eax != VIEW) return 0;
    page = (int)(((R.edx - 0xA0000u) >> 14) & 3u);
    if (!hdzoom_view_ready(page)) return 0;
    g_page_w[page] = 0;
    nested = 1;
    vga_wide_owner++;
    PUSH32(0);
    wrms_4371a7();
    vga_wide_owner--;
    nested = 0;
    vga_wide_valid[page] = 1;
    R.esp += 4u;
    return 1;
}

int wrms_hook(uint32_t addr)
{
    static const struct {
        uint32_t addr;
        void (*draw)(void);
        int left;
    } HUD[] = {
        {0x40118au, wrms_40118a, 1}, /* the turn's clock */
        {0x40115cu, wrms_40115c, 1}, /* the grenade's tip */
        {0x403f55u, wrms_403f55, 1}, /* the replay's R */
        {0x403c99u, wrms_403c99, 0}, /* a blinking icon */
        {0x4050fcu, wrms_4050fc, 0}, /* icons */
        {0x4051c1u, wrms_4051c1, 0}, /* a blinking icon */
        {0x43761fu, wrms_43761f, 0}, /* the line of text */
        {0x4026f3u, wrms_4026f3, 0}, /* the teams' energy bars */
    };
    int i;
    for (i = 0; i < (int)(sizeof HUD / sizeof HUD[0]); i++)
        if (HUD[i].addr == addr && hook_zoom_hud(HUD[i].draw, HUD[i].left)) return 1;
    switch (addr) {
    case 0x4052d1u:
        return hook_frame();
    case 0x406d51u:
        return hook_layers();
    case 0x4302ccu:
        return hook_compose();
    case 0x4371a7u:
        if (hook_view_copy()) return 1;
        return hook_hd_copy();
    case 0x40115cu:
        if (hook_sprite(&g_tip)) return 1;
        break; /* the windows without the HUD leave it out (below) */
    case 0x403f55u:
        if (hook_sprite(&g_replay)) return 1;
        break;
    case 0x417dacu: /* the pointer: drawn by the runtime (wide_pointer) */
        if (g_pass != PASS_SIDE && g_pass != PASS_BARE) {
            int r;
            g_ptr_time = host_time_us();
            for (r = 0; r < 14; r++) memcpy(g_ptr_pic[r], M + PTR_PIC + (uint32_t)r * 320u, 16);
        }
        R.esp += 4u;
        return 1;
    case 0x417ce5u: /* the motion read is added to the pointer now */
        if (g_pass != PASS_SIDE && g_pass != PASS_BARE) mouse_seen();
        return 0;
    case 0x432cf0u:
        return hdzoom_compose();
    case 0x4375a1u:
        return hdzoom_sprite();
    default:
        break;
    }
    /* a step of the frame function: in a window at the side, the ones that draw at fixed places are left out */
    if (g_pass == PASS_SIDE || g_pass == PASS_BARE) {
        if (g_pass == PASS_BARE)
            for (i = 0; i < (int)(sizeof KEEP / sizeof KEEP[0]); i++)
                if (KEEP[i] == addr) return 0;
        for (i = 0; i < g_nskip; i++)
            if (g_skip[i] == addr) {
                R.esp += 4u;
                return 1;
            }
    }
    return 0;
}
