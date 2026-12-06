//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
#include <graphic/fb.h>
#include <syscall.h>


#include <base/arch/x86_64/syscalln.h>
#include <graphic/devtype.h>   /* DEV_TYPE_FRAMEBUFFER: 设备类型编号权威 */
#include <graphic/basicdraw.hpp>
#include <graphic/winstyle.h>
#include "sky_style.h"
#include "lua_glue.h"
#include <graphic/flanterm.h>
#include <graphic/kbdshare.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>


#include <base/font/ttf/ttf.h>
#include <mouse/ps2.h>
#include <synthesizer/window.h>
#include <synthesizer/wm_client.h>
/* __thread 消除全局缓冲的非重入问题 (合成器 worker 线程
   并行调用 to_string 时互不踩踏) */
static __thread char intTo_stringOutput[128];

uint64_t TLoad(FrameBuffer *Fb, SkyWinPlacement *place);

/* 临时性能埋点 (synthesizer/window.cpp 提供) */
extern "C" void comp_perf_take(uint64_t* compose_cyc, uint64_t* compose_cnt,
                               uint64_t* band_cyc, uint64_t* band_cnt,
                               uint64_t* lock_miss);

/* Caption glyph painter + sized chrome rasterizer, both defined in loader.cpp */
void SkyPaintCaptionIcons(FrameBuffer* s, int32_t bx0, int32_t by0,
                          int32_t bodyW, int32_t titleH, int maximized);
void SkyPaintChromeSized(FrameBuffer* s, int32_t surfW, int32_t surfH,
                         int32_t bodyW, int32_t bodyH, int restoreGlyph,
                         const char* title, uint32_t paperRGB);

/* Pointer shape for an edge-resize direction bitmask (bit0 L,1 R,2 T,3 B):
   corners get the diagonal double-arrow, pure edges the axis-aligned one. */
static uint32_t cursor_shape_for(uint8_t dir) {
    const bool l = (dir & 1) != 0, r = (dir & 2) != 0;
    const bool t = (dir & 4) != 0, b = (dir & 8) != 0;
    if ((l || r) && (t || b)) return SKY_CURSOR_SIZE_DIAG;
    if (l || r)               return SKY_CURSOR_SIZE_HORZ;
    if (t || b)               return SKY_CURSOR_SIZE_VERT;
    return SKY_CURSOR_ARROW;
}

const char *to_string(uint64_t value)
{
    uint8_t i = 0;
    if (value == 0) {
        intTo_stringOutput[i++] = '0';
        intTo_stringOutput[i] = '\0';
        return intTo_stringOutput;
    }
    while (value > 0) {
        intTo_stringOutput[i++] = (value % 10) + '0';
        value /= 10;
    }
    intTo_stringOutput[i] = '\0';
    uint8_t left = 0;
    uint8_t right = i - 1;
    while (left < right) {
        char temp = intTo_stringOutput[left];
        intTo_stringOutput[left] = intTo_stringOutput[right];
        intTo_stringOutput[right] = temp;
        left++;
        right--;
    }
    return intTo_stringOutput;
}
const char *to_string(int64_t value)
{
    if (value < 0) {
        uint64_t u_val = -value;
        const char* num_str = to_string(u_val);
        uint8_t len = 0;
        while (num_str[len] != '\0') len++;
        for (int8_t j = len; j >= 0; j--) {
            intTo_stringOutput[j + 1] = intTo_stringOutput[j];
        }
        intTo_stringOutput[0] = '-';
        return intTo_stringOutput;
    }
    return to_string((uint64_t)value);
}

/* DrawMousePointer extern 已随 bd.cpp 死函数一并删除 */

/* ---- monotonic TSC frame-pacing helpers -----------------------------------
 * The kernel's uptime_ms is only refreshed by the idle thread, which does
 * not run while this main loop is RUNNABLE, so it cannot pace the cursor.
 * Derive cycles/ms directly from CPUID 0x15 (crystal*num/den) with 0x16
 * (base MHz) and a conservative 3 GHz fallback. */
static inline uint64_t rdtsc64() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t probe_tsc_per_ms() {
    /* 首选**内核用 HPET 校准过**的值 (SysInfo.reserved[0])。
       原来只靠 CPUID 0x15/0x16 猜: QEMU 下这两片经常给出垃圾值, 实测算出
       ~4 cycles/ms (真实 2610428), 于是 scene_gap/clock_gap/idle_gap 全部
       塌成 0 —— 任务栏 (圆角 pill + SDF 文本) 每一轮重活都重绘一遍, 桌面
       直接把一个核烧满, 表现就是"进桌面后整机卡"。 */
    {
        SysInfo* si = (SysInfo*)sys_sysinfo(0);
        if ((int64_t)si >= 0) {
            const uint64_t v = si->reserved[0];
            sys_sysinfo((uint64_t)si);        /* 把映射还给内核 */
            if (v >= 100000ull && v <= 100000000ull) return v;
        }
    }
    uint32_t a, b, c, d;
    a = 0x15; c = 0;                                   /* TSC / crystal ratio */
    __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                                    : "0"(a), "2"(c) : "memory");
    if (a && b && c) return (uint64_t)c * b / a / 1000u;     /* Hz -> /ms    */
    a = 0x16; c = 0;                                   /* processor base MHz */
    __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                                    : "0"(a), "2"(c) : "memory");
    if (a) return (uint64_t)a * 1000u;               /* MHz -> cycles/ms      */
    return 3000000u;                                  /* assume 3 GHz         */
}

const char* to_string(char value)
{
    intTo_stringOutput[0] = value;
    intTo_stringOutput[1] = '\0';
    return intTo_stringOutput;
}

/* ========================================================================== */
/*  Window-manager helpers: acrylic taskbar, clock/power tray, geometry,      */
/*  runtime resize surface and 1:1 client-content mirror.                     */
/* ========================================================================== */

/* Calendar fields the tray shows (Win11-style two-line clock). */
/* 整机物理内存总量 (MiB)。用 SysInfo.mem_total —— 静态值, 不需要实际分配
   或触碰任何页面 (以前试过"探测剩余内存", 那要真分配 24 MiB, 在低内存下
   反而把整机拖进换页)。拿不到时返回 0, 调用方按"内存未知"处理。 */
static uint64_t wm_total_mem_mb(void) {
    SysInfo* si = (SysInfo*)sys_sysinfo(0);
    if ((int64_t)si < 0) return 0;
    uint64_t total = si->mem_total;
    sys_sysinfo((uint64_t)si);          /* 把映射还给内核 */
    return total >> 20;
}

/* 归还控制台窗口在桌面 pagemap 里占的两张共享页 (surface + 协议页)。
   与 loader.cpp 的 TLoad/SpawnWindowedApp 配对 —— 那里只负责映射。
   必须在 UnregisterWindow 之后调用, 并把 place 里的别名清 0: 主循环后面
   还会 `if (place.proto) ...` 轮询 OUT_SEQ, 清掉才不会读已拆的映射。 */
static void wm_console_release(SkyWinPlacement* pl) {
    if (!pl) return;
    const uint64_t pg = 4096UL;
    if (pl->desk_surf && pl->w && pl->h) {
        uint64_t bytes = (uint64_t)pl->w * (uint64_t)pl->h * sizeof(uint32_t);
        bytes = (bytes + pg - 1) & ~(pg - 1);
        sys_munmap(pl->desk_surf, bytes);
    }
    if (pl->proto) sys_munmap(pl->proto, pg);
    pl->desk_surf = 0;
    pl->proto     = 0;
}

struct WmDateTime { int year, month, day, hh, mm; };

/* Integer source-over used for the taskbar's acrylic darkening. */
static inline uint32_t wm_acrylic_pixel(uint32_t wallpaper) {
    const uint32_t k  = SKY_ACRYLIC_KEEP;
    const uint32_t ik = 255u - k;
    uint32_t wr = (wallpaper >> 16) & 0xFF, wg = (wallpaper >> 8) & 0xFF, wb = wallpaper & 0xFF;
    uint32_t br = (SKY_ACRYLIC_BASE >> 16) & 0xFF,
             bg = (SKY_ACRYLIC_BASE >> 8)  & 0xFF, bb = SKY_ACRYLIC_BASE & 0xFF;
    uint32_t r = (wr * k + br * ik) / 255u;
    uint32_t g = (wg * k + bg * ik) / 255u;
    uint32_t b = (wb * k + bb * ik) / 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

/* Paint the bottom taskbar straight into the wallpaper bitmap (bottom-most
   compositor layer). `cleanBar` is the pristine wallpaper strip; it is
   restored first so repeatedly repainting (clock tick / state change) never
   compounds the acrylic darkening. appState: 0 idle (shown), 1 active
   (minimized), 2 closed (no app entry). */
/* One taskbar pill geometry. Shared by drawing and click hit-testing so the
   click areas can never drift from what is painted. */
struct TBRect {
    int32_t x, w;
    int id, state;          /* id: 0=控制台, >0 客户端序号; -1=溢出指示 */
    const char* title;
    char    text[40];       /* 实际绘制用的（可能被省略号截断的）标题 */
};

/* Lay out pills left-to-right: console first (unless closed), then every
   generic client in spawn order. state: 0 shown, 1 minimized. */
/* 任务栏药丸的最小/最大宽度，以及右侧给时钟预留的宽度。
   原来宽度 = 文字宽 + 34（下限 96），于是 "Skyline Console" 这种长标题
   一个就占 ~200px，开三个窗口就把整条栏塞满、时钟被挤到角落。 */
#define TB_MIN_W        72
#define TB_MAX_W        200
#define TB_GAP          8

/* ---- 开始菜单（Start Menu）-----------------------------------------------
 * 任务栏最左侧固定一个"开始"按钮；点开后注册一个 WM 自绘的 ARGB overlay
 * 窗口（RegisterWindowAuto -> 独占最高 z 的 layer），菜单项直接调用
 * raise_or_spawn() 启动/聚焦应用。菜单打开期间键盘焦点被钉在 WM 自己的
 * reader slot（见 wm_refocus），客户端收不到键，Esc 不会误关应用。
 * 菜单不是普通 WmClient：它没有客户端进程/协议页，surface 由 WM 独占。 */
#define SKY_START_BTN_X    10
#define SKY_START_BTN_W    46
#define SKY_START_MENU_X   10
#define SKY_START_MENU_W  300
#define SKY_START_MENU_H  410
#define SKY_START_ITEM_H   34
#define SKY_START_ITEM_TOP 92
#define SKY_START_ITEMS     8

/* 药丸区从开始按钮右侧开始；所有调用点（绘制 + 命中测试）共用这个宏，
   不会出现"画在 A 处、点在 B 处"的漂移。 */
#define TB_LEFT_MARGIN  (SKY_START_BTN_X + SKY_START_BTN_W + TB_GAP)
#define SKY_TRAY_RESERVE 164

struct StartItem {
    const char* label;
    const char* title;      /* WM 窗口标题（raise_or_spawn 用），nullptr = 非应用项 */
    const char* elf;
    uint32_t    w, h, paper, dx, dy;
    int         kind;       /* 0=应用, 1=Console, 2=About */
    bool        needsWad;
};

static const StartItem kStartItems[SKY_START_ITEMS] = {
    {"Explorer",          "Explorer",  "/mp/explorer.elf",  640u, 460u, 0xFF0F0F12u, 110u, 50u, 0, false},
    {"Notepad",           "Notepad",   "/mp/notepad.elf",   560u, 420u, 0xFF0F0F12u,  90u, 70u, 0, false},
    {"Settings",          "Settings",  "/mp/settings.elf",  620u, 430u, 0xFF121218u,  40u, 40u, 0, false},
    {"Installer / Setup", "Installer", "/mp/installer.elf", 560u, 380u, 0xFF14141Au,  70u, 60u, 0, false},
    {"DOOM",              "DOOM",      "/mp/doom.elf",      640u, 440u, 0xFF000000u, 120u, 60u, 0, true},
    /* 272 而不是 248：contentH = h - TITLE_H(32) - radius(8) - 其余装饰，
     * 248 实测只给 200px，放不下 8px 状态栏 + 25*8=200px 文本屏（末行被裁）。
     * 272 给 224px，状态栏/文本屏都能完整居中显示。 */
    {"DOS Console",       "DOS",       "/mp/dos.elf",       660u, 272u, 0xFF000000u,  90u, 60u, 0, false},
    {"Console",           nullptr,     nullptr,               0u,   0u, 0u,            0u,  0u, 1, false},
    {"About...",          nullptr,     nullptr,               0u,   0u, 0u,            0u,  0u, 2, false},
};

/* 文件级状态：desktop 是单进程，任务栏绘制（文件级函数）与主循环共用。 */
static bool       g_startOpen     = false;
static bool       g_startAbout    = false;
static int        g_startSel      = 0;
static int        g_startPressIdx = -1;
static int32_t    g_startX = 0, g_startY = 0;
static Window     g_startWin;                 /* 全局零初始化 */
static CompLayer* g_startLayer   = nullptr;
static uint32_t*  g_startSurf    = nullptr;

static inline void start_menu_geom(uint32_t H, uint32_t barH,
                                   int32_t* x, int32_t* y) {
    *x = SKY_START_MENU_X;
    *y = (int32_t)H - (int32_t)barH - SKY_START_MENU_H - 8;
    if (*y < 8) *y = 8;
}

static inline bool start_btn_hit(int32_t mx, int32_t my,
                                 uint32_t H, uint32_t barH) {
    return mx >= SKY_START_BTN_X && mx < SKY_START_BTN_X + SKY_START_BTN_W &&
           my >= (int32_t)H - (int32_t)barH && my < (int32_t)H;
}

/* 命中菜单项返回下标 [0, SKY_START_ITEMS)，否则 -1。About 页面没有条目。 */
static inline int start_item_at(int32_t mx, int32_t my,
                                uint32_t H, uint32_t barH) {
    int32_t x = 0, y = 0;
    start_menu_geom(H, barH, &x, &y);
    if (g_startAbout || mx < x || mx >= x + (int32_t)SKY_START_MENU_W ||
        my < y || my >= y + (int32_t)SKY_START_MENU_H)
        return -1;
    const int idx = (my - (y + (int32_t)SKY_START_ITEM_TOP)) /
                    (int32_t)SKY_START_ITEM_H;
    return (idx >= 0 && idx < SKY_START_ITEMS) ? idx : -1;
}

/* 按**字符数**截断（放不下时末尾补 "..."）。
   为什么不用 TTF_GetTextSize 量像素：实测它对同样的字符串报出的宽度
   与实际绘制的宽度相差很大（"Notepad" 报 >166px，实际只有约 70px），
   照它定宽/截断会把三个药丸全顶到上限、标题被截成 "Not..."。
   用固定平均字宽估算既确定又不会溢出。 */
#define TB_CHAR_W 9
static void tb_elide(const char* src, int32_t maxChars, char* out, size_t outsz) {
    if (!out || outsz < 5) return;
    if (!src) { out[0] = 0; return; }
    int32_t n = 0;
    if (maxChars < 1) maxChars = 1;
    while (src[n] && n < maxChars && n < (int32_t)outsz - 1) {
        out[n] = src[n];
        ++n;
    }
    out[n] = 0;
    if (src[n]) {                       /* 还有剩余 -> 加省略号 */
        if (n > (int32_t)outsz - 5) n = (int32_t)outsz - 5;
        if (n < 0) n = 0;
        out[n] = '.'; out[n+1] = '.'; out[n+2] = '.'; out[n+3] = 0;
    }
}

/* 布局药丸：从左到右，控制台在最前（未关闭时），然后按 spawn 顺序的客户端。
   availW 是药丸区可用宽度（已扣除左边距和右侧时钟预留）。
   三层自适应，保证任何情况下都不会盖住时钟、也不会画出屏幕：
     1) 自然宽度（文字 + 34），各自限制在 [TB_MIN_W, TB_MAX_W]；
     2) 总宽超出可用宽 -> 所有药丸取等宽（仍不低于 TB_MIN_W），标题用省略号截断；
     3) 等宽也放不下 -> 只保留放得下的若干个，最后一个显示 "+N" 表示其余窗口。 */
static int tb_layout(TBRect* r, int cap, int consoleHidden, int consoleMinimized,
                     TTF_Font* f, int32_t availW) {
    if (!r || cap <= 0) return 0;

    /* --- 收集条目（控制台 + 客户端） --- */
    struct { const char* title; int id, state; } src[24];
    int ns = 0;
    if (!consoleHidden) {
        src[ns].title = "Skyline Console"; src[ns].id = 0;
        src[ns].state = consoleMinimized ? 1 : 0;   /* 与 wmMode/z/focus 一致 */
        ns++;
    }
    int cc = wm_client_count();
    for (int i = 0; i < cc && ns < 24; i++) {
        WmClient* c = wm_client_by_order(i);
        if (!c) continue;
        src[ns].title = c->title; src[ns].id = i + 1;
        src[ns].state = c->minimized ? 1 : 0;
        ns++;
    }
    if (ns == 0) return 0;

    /* --- 1) 自然宽度（按字符数估算，见 tb_elide 注释） ---
       34 → 46：左侧多了一个 14px 的应用色块图标 + 6px 间距。 */
    (void)f;
    int32_t want[24];
    int64_t total = 0;
    for (int i = 0; i < ns; i++) {
        int32_t len = (int32_t)strlen(src[i].title);
        int32_t pw = len * TB_CHAR_W + 46;
        if (pw < TB_MIN_W) pw = TB_MIN_W;
        if (pw > TB_MAX_W) pw = TB_MAX_W;
        want[i] = pw;
        total += pw + (i ? TB_GAP : 0);
    }

    int n = ns;                     /* 实际要放几个 */
    int32_t w = 0;                  /* 统一宽度（0 表示用各自自然宽） */

    if (total > availW) {
        /* --- 2) 等宽压缩 --- */
        int32_t uni = (availW - TB_GAP * (ns - 1)) / ns;
        if (uni >= TB_MIN_W) {
            w = uni;
            if (w > TB_MAX_W) w = TB_MAX_W;
        } else {
            /* --- 3) 放不下就少放几个，末尾留一个 "+N" 指示 --- */
            int32_t keep = (availW + TB_GAP) / (TB_MIN_W + TB_GAP);
            if (keep < 1) keep = 1;
            if (keep > ns) keep = ns;
            /* 留一格给 "+N"（除非全部放得下） */
            int overflow = ns - keep;
            if (overflow > 0) {
                if (keep > 1) keep -= 1;
                overflow = ns - keep;
            }
            n = keep + (overflow > 0 ? 1 : 0);
            w = TB_MIN_W;
        }
    }

    /* --- 落位 + 截断标题 --- */
    int32_t x = TB_LEFT_MARGIN;
    for (int i = 0; i < n && i < cap; i++) {
        int32_t pw = (w > 0) ? w : want[i];
        if (i == n - 1 && n < ns) {
            /* 溢出指示药丸 */
            int rest = ns - i;
            r[i].x = x; r[i].w = pw; r[i].id = -1; r[i].state = 0;
            r[i].text[0] = '+';
            if (rest >= 10) { r[i].text[1] = (char)('0' + rest / 10); r[i].text[2] = (char)('0' + rest % 10); r[i].text[3] = 0; }
            else { r[i].text[1] = (char)('0' + rest); r[i].text[2] = 0; }
            r[i].title = r[i].text;
        } else {
            r[i].x = x; r[i].w = pw; r[i].id = src[i].id; r[i].state = src[i].state;
            tb_elide(src[i].title, (pw - 46) / TB_CHAR_W, r[i].text, sizeof(r[i].text));
            r[i].title = r[i].text;
        }
        x += pw + TB_GAP;
    }
    return (n < cap) ? n : cap;
}

/* 任务栏最左侧的开始按钮。四格窗口标记用方块画，不依赖字体（缺字体时
   按钮仍可点、状态仍可辨）。打开时边框用 accent 高亮。 */
static void wm_draw_start_button(FrameBuffer* lb, uint32_t H, uint32_t barH) {
    const int32_t x = SKY_START_BTN_X;
    const int32_t y = (int32_t)H - (int32_t)barH + 7;
    const int32_t h = (int32_t)barH - 14;
    BasicDraw b(lb);
    b.DrawRoundedRect(x, y, SKY_START_BTN_W, h, 7,
                      g_startOpen ? 0xFF3A3A42u : 0xFF2A2A30u, true);
    b.DrawRoundedRect(x, y, SKY_START_BTN_W, h, 7,
                      g_startOpen ? SKYRGB_ACCENT : SKYRGB_BORDER, false);
    const uint32_t ic = g_startOpen ? 0xFFFFFFFFu : 0xFFE9E9EFu;
    const int32_t ix = x + 14, iy = y + 10;
    DrawFillRect(lb, ix,       iy,       8u, 8u, ic);
    DrawFillRect(lb, ix + 10,  iy,       8u, 8u, ic);
    DrawFillRect(lb, ix,       iy + 10,  8u, 8u, ic);
    DrawFillRect(lb, ix + 10,  iy + 10,  8u, 8u, ic);
}

/* 重绘开始菜单的 ARGB surface（WM 独占，不经过任何客户端协议页）。
   surface 之外保持全透明，圆角与描边由 BasicDraw 的 SDF 处理。 */
static void wm_paint_start_menu(uint32_t H, uint32_t barH) {
    if (!g_startSurf) return;
    const int32_t W = (int32_t)SKY_START_MENU_W;
    const int32_t MW = (int32_t)SKY_START_MENU_H;
    int32_t x = 0, y = 0;
    start_menu_geom(H, barH, &x, &y);
    g_startX = x; g_startY = y;

    FrameBuffer fb;
    fb.BaseAddress       = g_startSurf;
    fb.BufferSize        = (uint64_t)W * MW * sizeof(uint32_t);
    fb.Width             = (uint64_t)W;
    fb.PixelsPerScanLine = (uint64_t)W;
    fb.Height            = (uint64_t)MW;
    memset(g_startSurf, 0, (size_t)W * MW * sizeof(uint32_t));

    BasicDraw d(&fb);
    d.DrawRoundedRect(0, 0, W, MW, 14, 0xFF1B1F27u, true);
    d.DrawRoundedRect(0, 0, W, MW, 14, 0xFF4A5260u, false);
    /* 顶部 1px 受光高光 + 标题区略亮的底色，让菜单有"面板"而不是"色块" */
    DrawFillRect(&fb, 14, 1, (uint32_t)(W - 28), 1u, 0xFF5A6478u);

    TTF_Font* f = console_font();
    const uint32_t INK    = 0xFFE9E9EFu;
    const uint32_t DIM    = 0xFF9AA0A8u;
    const uint32_t ACCENT = 0xFF60CDFFu;
    const uint32_t SEP    = 0xFF343A45u;
    const uint32_t HILITE = 0xFF2B3644u;
    const uint32_t WARN   = 0xFFF0C674u;

    if (f) {
        TTF_DrawText(&fb, f, 18, 12, "SkylineSystem", INK);
        TTF_DrawText(&fb, f, 18, 38, g_startAbout ? "About" : "Start", ACCENT);
    }
    DrawFillRect(&fb, 16, 64, (uint32_t)(W - 32), 1u, SEP);

    if (g_startAbout) {
        static const char* kAbout[] = {
            "SkylineSystem  (x86_64)",
            "Boot: Limine  |  FS: ext4",
            "User-space WM + compositor",
            "Apps: Explorer, Notepad,",
            "      Settings, Setup, DOOM",
            "Ctrl+Alt+B  open Start menu",
            "Ctrl+Alt+E  open Explorer",
            "Ctrl+Alt+T  open DOS Console",
            "Esc: back",
        };
        const int kAboutN = (int)(sizeof(kAbout) / sizeof(kAbout[0]));
        for (int i = 0; i < kAboutN; i++) {
            if (f) TTF_DrawText(&fb, f, 20, 82 + i * 26,
                                kAbout[i], i == kAboutN - 1 ? WARN : DIM);
            else DrawFillRect(&fb, 20, 86 + i * 26, 12u, 8u, SEP);
        }
    } else {
        if (f) TTF_DrawText(&fb, f, 18, 70, "APPLICATIONS", DIM);
        for (int i = 0; i < SKY_START_ITEMS; i++) {
            const int32_t iy = (int32_t)SKY_START_ITEM_TOP +
                               i * (int32_t)SKY_START_ITEM_H;
            const bool sel = (i == g_startSel);
            if (sel) {
                /* 选中条：圆角高亮 + 左侧圆角 accent 竖条（原来是直角矩形） */
                d.DrawRoundedRect(10, iy, W - 20, 32, 6, HILITE, true);
                d.DrawRoundedRect(10, iy + 6, 3, 20, 1, ACCENT, true);
            }
            /* 图标色块：应用=accent，Console=灰，About=暖黄（圆角小方块） */
            const uint32_t icon = kStartItems[i].kind == 2 ? WARN
                                : kStartItems[i].kind == 1 ? 0xFF7A8494u
                                : ACCENT;
            d.DrawRoundedRect(20, iy + 9, 14, 14, 3, icon, true);
            if (f)
                TTF_DrawText(&fb, f, 48, iy + 5, kStartItems[i].label,
                             sel ? 0xFFFFFFFFu : INK);
        }
    }

    const int32_t fy = MW - 42;
    DrawFillRect(&fb, 16, (uint32_t)fy, (uint32_t)(W - 32), 1u, SEP);
    if (f) {
        TTF_DrawText(&fb, f, 18, fy + 6,
                     g_startAbout ? "Esc: back    Ctrl+Alt+B: close"
                                  : "Up/Down  Enter  Esc    Ctrl+Alt+B",
                     DIM);
    }
}

/* 任务栏药丸左侧的应用色块：按窗口 id 稳定取色（同一个窗口每次都是同一个
   颜色，重启后也不变），溢出指示药丸 (id < 0) 用中性灰。 */
static uint32_t tb_app_color(int32_t id) {
    static const uint32_t kPal[] = {
        0xFF60CDFFu, 0xFF7BD88Fu, 0xFFF0C674u, 0xFFB48EF7u,
        0xFFFF8A65u, 0xFF4DD0C4u, 0xFFF06292u, 0xFF9FA8DAu,
    };
    if (id < 0) return 0xFF7A8494u;
    return kPal[(uint32_t)id % (sizeof(kPal) / sizeof(kPal[0]))];
}

static void wm_draw_taskbar(uint32_t* wall, const uint32_t* cleanBar,
                            uint32_t W, uint32_t H, int appState,
                            const WmDateTime* dt, bool haveClock) {
    if (!wall || !cleanBar) return;   /* cleanBar malloc failure guard */
    FrameBuffer lb;
    lb.BaseAddress       = wall;
    lb.BufferSize        = (uint64_t)W * H * sizeof(uint32_t);
    lb.Width = lb.PixelsPerScanLine = W;
    lb.Height            = H;

    const uint32_t barH = SKYWIN_TASKBAR_H;
    const uint32_t y0   = H - barH;

    /* 1) restore the pristine wallpaper strip, then darken it in place so the
          wallpaper glows through (Win11 acrylic / macOS translucency). */
    memcpy(wall + (uint64_t)y0 * W, cleanBar, (size_t)W * barH * sizeof(uint32_t));
    uint32_t* stripe = wall + (uint64_t)y0 * W;
    for (uint32_t i = 0; i < W * barH; i++) stripe[i] = wm_acrylic_pixel(stripe[i]);
    DrawFillRect(&lb, 0, y0, W, 1, SKYRGB_TB_HILITE);   /* luminous top edge  */

    /* 1b) Start button — fixed left slot; pills start to its right because
           TB_LEFT_MARGIN already accounts for the button width. */
    wm_draw_start_button(&lb, H, barH);

    /* 2) left: one rounded pill per open window (console + generic clients) */
    TTF_Font* f = console_font();
    TBRect rects[12];
    const int32_t pillAvail = (int32_t)W - TB_LEFT_MARGIN - SKY_TRAY_RESERVE;
    int ne = tb_layout(rects, 12, appState == 2, appState == 1, f, pillAvail);
    const int32_t py = (int32_t)y0 + 7, ph = (int32_t)barH - 14;
    for (int i = 0; i < ne; i++) {
        const TBRect* t = &rects[i];
        BasicDraw pill(&lb);
        const bool on = (t->state == 1);
        const uint32_t face = on ? SKYRGB_TBTN_ON : SKYRGB_TBTN_IDLE;
        pill.DrawRoundedRect(t->x, py, t->w, ph, 7, face, true);
        pill.DrawRoundedRect(t->x, py, t->w, ph, 7, on ? SKYRGB_ACCENT : SKYRGB_BORDER, false);
        /* 应用色块图标（14x14 圆角），文字让到它右边 */
        pill.DrawRoundedRect(t->x + 10, py + (ph - 14) / 2, 14, 14, 3,
                             tb_app_color(t->id), true);
        /* Win11 的"运行中/激活"指示：底部居中的一小段 accent 下划线 */
        if (on) {
            const int32_t uw = t->w > 40 ? 18 : 10;
            DrawFillRect(&lb, t->x + (t->w - uw) / 2, py + ph - 3, uw, 2,
                         SKYRGB_ACCENT);
        }
        if (f)
            TTF_DrawText(&lb, f, t->x + 30, py + (ph - 22) / 2,
                         t->title, on ? 0xFFFFFFFFu : SKYRGB_INK);
    }

    /* 3) right tray: Win11-style two-line clock, right aligned */
    TTF_Font* tf = console_font();
    char line1[8] = "", line2[16] = "";
    if (haveClock && dt) {
        line1[0] = (char)('0' + dt->hh / 10); line1[1] = (char)('0' + dt->hh % 10);
        line1[2] = ':';
        line1[3] = (char)('0' + dt->mm / 10); line1[4] = (char)('0' + dt->mm % 10);
        line1[5] = '\0';

        /* second line: YYYY/M/D (unpadded month/day, Win11 CJK locale look) */
        int n = 0;
        const char* ys = to_string((uint64_t)dt->year);
        while (*ys) line2[n++] = *ys++;
        line2[n++] = '/';
        if (dt->month >= 10) { line2[n++] = '1'; line2[n++] = (char)('0' + dt->month - 10); }
        else line2[n++] = (char)('0' + dt->month);
        line2[n++] = '/';
        if (dt->day >= 10) { line2[n++] = (char)('0' + dt->day / 10); line2[n++] = (char)('0' + dt->day % 10); }
        else line2[n++] = (char)('0' + dt->day);
        line2[n] = '\0';
    }

    /* 时钟的宽度用**字符数估算**, 不再调用 TTF_GetTextSize。
       原因: 该函数在字体被绘制过一帧之后就会返回放大约 11 倍的值
       (实测同一字符串: 第一帧 33/72, 之后恒定 371/389, 行高 18→71),
       于是时钟被画到屏幕中间并截断成 ": 5" —— 就是"时间不显示"。
       实测比例约 7px/字符 ("11:10"≈33px、"2026/10/25"≈72px), 用它右对齐
       既准确又不依赖那个会漂移的状态。 */
    /* 时钟度量: 只在**第一次**真正量一次, 之后一直复用。
       原因: TTF_GetTextSize 在第一帧返回正确值 (实测 "11:07"=33px, 行高 18),
       但字体被绘制过一帧之后, 同样的字符串会返回 371px / 行高 71 ——
       lazy glyph 窗口 (ttf_glyf_load) 会就地改写字体数据, 度量随之失真。
       把唯一正确的那次结果缓存下来, 位置就永远是对的。 */
    static int32_t s_w1 = 0, s_w2 = 0, s_th = 0;
    if (s_th == 0 && tf && haveClock) {
        int32_t t1 = 0, t2 = 0, h1 = 0, h2 = 0;
        TTF_GetTextSize(tf, line1, &t1, &h1);
        TTF_GetTextSize(tf, line2, &t2, &h2);
        /* 合理性检查: 只接受"像样"的度量, 荒谬值 (字体状态已坏) 直接丢弃 */
        if (t1 > 0 && t1 < 120 && t2 > 0 && t2 < 200 && h1 > 6 && h1 < 40) {
            s_w1 = t1; s_w2 = t2;
            s_th = h1;
        }
    }
    int32_t w1 = s_w1, w2 = s_w2, th = s_th ? s_th : 15;
    int32_t blockW = w1 > w2 ? w1 : w2;
    int32_t blockH = 2 * th + 2;
    int32_t right  = (int32_t)W - (int32_t)SKY_TRAY_MARGIN;
    int32_t blockTop = (int32_t)y0 + ((int32_t)barH - blockH) / 2;
    (void)blockW;
    if (tf && haveClock) {
        TTF_DrawText(&lb, tf, right - w1, blockTop,             line1, SKYRGB_TRAY_INK);
        TTF_DrawText(&lb, tf, right - w2, blockTop + th + 2,    line2, SKYRGB_TRAY_INK);
    }

    /* 托盘图标：分隔线 + 网络信号条 + 音量喇叭，全部用基本图元画（不依赖
       字体，缺字体时托盘也不会空一块）。位置按时钟块的实际宽度左推，时钟
       本身的位置不变，所以既有门禁/截图采样不受影响。 */
    {
        const int32_t cy   = (int32_t)y0 + (int32_t)barH / 2;
        const int32_t cw   = (haveClock && tf) ? blockW : 72;
        const int32_t sepX = right - cw - 18;
        DrawFillRect(&lb, sepX, (uint32_t)(cy - 9), 1, 18, 0xFF3A3A44u);

        /* 网络：四根递增信号条 */
        const int32_t nx = sepX - 26;
        for (int b = 0; b < 4; b++) {
            const int32_t bh = 4 + b * 3;
            DrawFillRect(&lb, nx + b * 5, (uint32_t)(cy + 7 - bh), 3, (uint32_t)bh,
                         SKYRGB_TRAY_INK);
        }

        /* 音量：喇叭机身 + 喇叭口 + 一道声波 */
        const int32_t vx = nx - 26;
        DrawFillRect(&lb, vx,     (uint32_t)(cy - 3), 4,  6, SKYRGB_TRAY_INK);
        DrawFillRect(&lb, vx + 4, (uint32_t)(cy - 6), 3, 12, SKYRGB_TRAY_INK);
        DrawLine(&lb, vx + 10, cy - 4, vx + 12, cy,     SKYRGB_TRAY_INK);
        DrawLine(&lb, vx + 12, cy,     vx + 10, cy + 4, SKYRGB_TRAY_INK);
    }
}

/* Convert the UTC epoch seconds from SYSCALL_TIME into local civil date/time,
   applying the fixed timezone offset. Day conversion is the Howard Hinnant
   civil-from-days algorithm (era/400-year cycle, no per-year loop). */
static bool wm_read_datetime(WmDateTime* dt) {
    int64_t s = (int64_t)syscall(SYSCALL_TIME, 0, 0, 0, 0, 0, 0);
    if (s < 0) return false;
    int64_t ls = s + (int64_t)SKY_LOCAL_TZ_MIN * 60;
    int64_t days = ls / 86400;
    int64_t rem  = ls % 86400;
    if (rem < 0) { rem += 86400; days -= 1; }
    dt->hh = (int)(rem / 3600);
    dt->mm = (int)((rem / 60) % 60);

    int64_t d   = days + 719468;
    int64_t era = (d >= 0 ? d : d - 146096) / 146097;
    int64_t doe = d - era * 146097;
    int64_t y   = (doe - doe / 1460 + doe / 36524 - doe / 146097) / 365;
    int64_t doy = doe - (365 * y + y / 4 - y / 100);
    int64_t mp  = (5 * doy + 2) / 153;
    dt->day   = (int)(doy - (153 * mp + 2) / 5 + 1);
    dt->month = (int)(mp < 10 ? mp + 3 : mp - 9);
    dt->year  = (int)(y + era * 400 + (dt->month <= 2 ? 1 : 0));
    return true;
}

/* Switch the console window to its rounded NORMAL presentation. When the body
   is still the fixed SKYWIN_W x H it uses the zero-copy shared client surface;
   once it has been resized it uses the WM-owned fixed-pitch rzSurf. Called only
   between synchronous Compose() frames (workers parked on the barrier). */
static void wm_apply_normal(Window* w, const SkyWinPlacement* pl,
                           uint32_t nx, uint32_t ny, uint32_t nw, uint32_t nh,
                           const uint32_t* rzSurf, int32_t rzPitch) {
    w->PosX = nx;  w->PosY = ny;
    if (rzSurf && (nw != SKYWIN_W || nh != SKYWIN_H)) {
        w->SizeX = (uint32_t)rzPitch;
        w->SizeY = nh + 2u * SKYWIN_SHADOW;
        w->FbAddr = (uint64_t)rzSurf;
        w->HasAlpha = 1;
    } else {
        w->SizeX = SKYWIN_SURF_W;
        w->SizeY = SKYWIN_SURF_H;
        w->FbAddr = pl->desk_surf;
        w->HasAlpha = 1;
    }
}

/* Switch the console window to the opaque, full-work-area MAXIMIZED surface. */
static void wm_apply_max(Window* w, const uint32_t* maxSurf,
                        uint32_t mw, uint32_t mh) {
    w->PosX = 0;  w->PosY = 0;
    w->SizeX = mw;  w->SizeY = mh;
    w->FbAddr = (uint64_t)maxSurf;
    w->HasAlpha = 0;
}

/* Mirror the client's fixed terminal bitmap 1:1 into a WM-owned presentation
   surface. No scaling, so glyphs stay crisp: the visible content is clipped to
   CONTENT_W x CONTENT_H (a smaller window crops it, a larger one leaves the
   rest as the already-painted black paper). */
static void wm_mirror_content(uint32_t* dst, int32_t dstPitch,
                              int32_t dx, int32_t dy,
                              int32_t bodyW, int32_t bodyH,
                              const uint32_t* normSurf) {
    /* 内容区左右各内缩 SKYWIN_CONTENT_INSET: 两侧 1px 留给 chrome 的发丝边框,
       否则镜像会把边框盖掉 (dst 侧同样内缩)。 */
    int32_t cw = bodyW - 2 * (int32_t)SKYWIN_CONTENT_INSET;
    if (cw > (int32_t)SKYWIN_CONTENT_W) cw = (int32_t)SKYWIN_CONTENT_W;
    int32_t ch = bodyH - (int32_t)SKYWIN_TITLE_H - SkyWinRadius();
    if (ch > SkyWinContentH()) ch = SkyWinContentH();
    if (cw <= 0 || ch <= 0) return;
    for (int32_t r = 0; r < ch; r++) {
        const uint32_t* sp = normSurf
            + (uint64_t)((int32_t)SKYWIN_CONTENT_Y + r) * SKYWIN_SURF_W
            + SKYWIN_CONTENT_X;
        uint32_t* dp = dst + (uint64_t)(dy + r) * (uint32_t)dstPitch
                     + dx + (int32_t)SKYWIN_CONTENT_INSET;
        memcpy(dp, sp, (size_t)cw * sizeof(uint32_t));
    }
}

/* (Re)paint the fixed-pitch resize surface for a body of nw x nh: clear the
   valid rows so a shrink leaves no stale edge, rasterize the rounded chrome at
   the new size, then mirror the latest client text. */
static void wm_rebuild_resize(uint32_t* rzSurf, int32_t rzPitch,
                              int32_t nw, int32_t nh, const uint32_t* normSurf) {
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const int32_t rows = nh + 2 * M;
    memset(rzSurf, 0, (size_t)rzPitch * (uint32_t)rows * sizeof(uint32_t));
    FrameBuffer rb;
    rb.BaseAddress       = rzSurf;
    rb.BufferSize        = (uint64_t)rzPitch * rows * sizeof(uint32_t);
    rb.Width = rb.PixelsPerScanLine = rzPitch;
    rb.Height            = rows;
    SkyPaintChromeSized(&rb, rzPitch, rows, nw, nh, 0, "Skyline Console",
                        SkyRGBPaper());
    wm_mirror_content(rzSurf, rzPitch, M, M + (int32_t)SKYWIN_TITLE_H,
                      nw, nh, normSurf);
}

/* Cheap LIVE preview painted on every drag step: flat rectangles, square
   corners, caption glyphs and the 1:1 client mirror, but NO per-pixel SDF and
   NO soft shadow. The full rounded/shadowed chrome is rasterized exactly once
   when the drag ends (wm_rebuild_resize). Keeping the drag frame O(area) with
   only linear fills prevents the heavy SDF raster (which on a slow/emulated
   core starves the PS/2 IRQ and drops movement packets, so the drag would
   lag its own cursor) and matches how mainstream WMs show a lightweight
   outline while resizing. */
static void wm_paint_chrome_live(uint32_t* rzSurf, int32_t rzPitch,
                                 int32_t nw, int32_t nh,
                                 const uint32_t* normSurf) {
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const int32_t TH = (int32_t)SKYWIN_TITLE_H;
    const int32_t rows = nh + 2 * M;
    memset(rzSurf, 0, (size_t)rzPitch * (uint32_t)rows * sizeof(uint32_t));
    FrameBuffer lb;
    lb.BaseAddress       = rzSurf;
    lb.BufferSize        = (uint64_t)rzPitch * rows * sizeof(uint32_t);
    lb.Width = lb.PixelsPerScanLine = rzPitch;
    lb.Height            = rows;
    DrawFillRect(&lb, M, M, nw, TH, SkyRGBTitle());                /* title bar */
    DrawFillRect(&lb, M, M + TH, nw, nh - TH, SkyRGBPaper());      /* paper     */
    DrawFillRect(&lb, M, M + TH - 1, nw, 1, SkyRGBSeparator());    /* separator */
    DrawRect(&lb, M, M, nw, nh, SkyRGBBorder());                   /* hair frame*/
    SkyPaintCaptionIcons(&lb, M, M, nw, TH, 0);                    /* glyphs    */
    wm_mirror_content(rzSurf, rzPitch, M, M + TH, nw, nh, normSurf);
}


/* ==========================================================================
   光标线程 (鼠标即图层: 由它独立服务)
   为什么单独开线程: 主循环一次"重活"(整屏合成 10~19ms + 窗口交互/轮询 ~17ms)
   期间完全无法采样鼠标, 指针就会一顿一顿。光标本身只需要重绘它覆盖的那 16 行
   (Compositor::CursorMoveTo), 亚毫秒级 —— 交给独立线程后, 鼠标响应不再取决于
   主线程何时有空。
   并发安全: 所有会写扫描出缓冲或遍历图层/窗口链表的入口都在 Compositor 里
   加了扫描出锁 (CompScanGuard), 光标线程与主线程互斥。
   ========================================================================== */
static volatile ps2_mouse_state_t* g_mouse_page;
/* 主线程发布的"最新光标坐标"（x 高 32 位、y 低 32 位，单条 64 位原子存）。
   光标线程**不直接读内核共享页**：实测同进程内、同一个 VA，主线程能读到
   鼠标更新而 worker 线程长期读到全 0（跨核 TLB/PCID 的陈旧翻译，见
   docs/gui.md）。改由主线程把采样值写到普通 .bss 全局，两个线程共享
   这份内存是稳定的。 */
static volatile int64_t g_mouse_pos;
/* 光标线程的节拍基准: 由 main() 在 probe_tsc_per_ms() 之后发布, 光标线程
   只读。默认 3 GHz 是"主线程还没跑到"时的兜底, 不会用到 (线程在标定之后
   才启动)。 */
static uint64_t g_cursor_tsc_per_ms = 3000000u;

/* 光标 2ms 节拍的"迟到"统计（最终 t1 − due，含 yield 补时）。
 * 单写者 = 光标线程，读侧用原子加载。 */
static volatile uint64_t g_cursor_late_n;
static volatile uint64_t g_cursor_late_sum;
static volatile uint64_t g_cursor_late_max;
/* sleep 返回时相对 due 的迟到（区分"定时器晚醒"与"yield 重新调度"） */
static volatile uint64_t g_cursor_sleep_n;
static volatile uint64_t g_cursor_sleep_sum;
static volatile uint64_t g_cursor_sleep_max;
/* 尾延迟事件计数: >20ms / >50ms，以及前 8 次带时间戳的日志 */
static volatile uint64_t g_cursor_slow20;
static volatile uint64_t g_cursor_slow50;
static volatile uint32_t g_cursor_slow_logs;

extern "C" void CursorThreadEntry() {
    {
        static const char m[] = "[desktop] cursor thread running\n";
        syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)(sizeof(m) - 1), 0, 0, 0, 0);
    }
    int32_t lx = -100000, ly = -100000;
    Compositor& comp = Compositor::Get();
    /* 连续抢锁失败计数。
       "非阻塞丢帧"是对的 (不能自旋占核), 但**不能无限丢**: 主线程一次整屏
       合成要 ~20ms, TryLockScan 只有几微秒的窗口, 密集移动时几乎每帧都失败,
       结果就是光标画不上去 —— 用户看到"鼠标卡死"。
       连续失败到阈值就退化为阻塞版 CursorMoveTo: 它走 LockScan (有界自旋
       + sys_yield 让出), 既不会把核占死, 也保证光标一定被画出来。 */
    uint32_t miss_run = 0;
    uint32_t dbg_samples = 0;
    for (;;) {
        {
            const int64_t packed = __atomic_load_n(&g_mouse_pos, __ATOMIC_ACQUIRE);
            uint32_t s2 = 0;
            int32_t x = (int32_t)(packed >> 32);
            int32_t y = (int32_t)(uint32_t)(packed & 0xFFFFFFFF);
            (void)s2;

            if (x < 0) x = 0;
            if (y < 0) y = 0;
            if (x > 16000) x = 16000;
            if (y > 16000) y = 16000;
            if ((x != lx || y != ly) && dbg_samples < 6u) {
                char b[160];
                int n = snprintf(b, sizeof(b),
                                 "[cursor] pid=%d moved x=%d y=%d lx=%d ly=%d\n",
                                 (int)sys_getpid(), (int)x, (int)y,
                                 (int)lx, (int)ly);
                if (n > 0) syscall(SYS_DBGSOUT, (uint64_t)b, (uint64_t)n, 0, 0, 0, 0);
                dbg_samples++;
            }
            if (x != lx || y != ly) {
                /* 非阻塞: 主线程正在整屏合成时抢不到锁就丢掉这次采样,
                   2ms 后自然重试。**不能**在这里阻塞等锁 —— 自旋会把本核
                   占死, 持锁的主线程反而上不了 CPU, 就是"DOOM 跑一半鼠标
                   卡死"的成因。lx/ly 只在真正画成后推进, 丢采样不会丢位置。 */
                if (comp.CursorMoveToTry(x, y)) {
                    lx = x; ly = y; miss_run = 0;
                } else if (++miss_run >= 4u) {
                    /* 连续 4 次 (≈8ms) 都没抢到 —— 主线程正在长合成。
                       退化为阻塞版, 保证这一次移动被真正画出来。 */
                    comp.CursorMoveTo(x, y);
                    lx = x; ly = y; miss_run = 0;
                }
            }
        }
        /* 2ms 采样 (=500Hz); 真正的上限是鼠标 200Hz 采样率。
           节拍不能只靠 SYSCALL_SLEEP_MS: 内核 Sleep 的实现是"挂进定时器轮
           再 Yield 一次", 被提前调度回来时会直接返回, 于是 2ms 睡眠变成
           几十微秒一次的空转, 白占一个核还把别的线程挤慢。
           做法: 先睡 2ms, 醒来再用 TSC 校验**绝对节拍** —— 睡够了就直接
           继续, 睡不够才用 yield 补剩余 (<2ms)。正常情况零空转。 */
        {
            const uint64_t tick = g_cursor_tsc_per_ms * 2u;
            const uint64_t t0  = rdtsc64();
            const uint64_t due = t0 + tick;
            syscall(SYSCALL_SLEEP_MS, 2, 0, 0, 0, 0, 0);
            const uint64_t t_wake = rdtsc64();
            const uint64_t sl = (t_wake > due) ? (t_wake - due) : 0;
            __atomic_add_fetch(&g_cursor_sleep_n, 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_cursor_sleep_sum, sl, __ATOMIC_RELAXED);
            uint64_t smx = __atomic_load_n(&g_cursor_sleep_max, __ATOMIC_RELAXED);
            while (sl > smx) {
                if (__atomic_compare_exchange_n(&g_cursor_sleep_max, &smx, sl,
                                                false, __ATOMIC_RELAXED,
                                                __ATOMIC_RELAXED))
                    break;
            }
            while (rdtsc64() < due) sys_yield();
            const uint64_t t1 = rdtsc64();
            const uint64_t late = (t1 > due) ? (t1 - due) : 0;
            if (late > g_cursor_tsc_per_ms * 20u) {
                __atomic_add_fetch(&g_cursor_slow20, 1u, __ATOMIC_RELAXED);
                if (late > g_cursor_tsc_per_ms * 50u)
                    __atomic_add_fetch(&g_cursor_slow50, 1u, __ATOMIC_RELAXED);
                const uint32_t seen =
                    __atomic_fetch_add(&g_cursor_slow_logs, 1u, __ATOMIC_RELAXED);
                if (seen < 8u) {
                    char lb[112];
                    const int ln = snprintf(
                        lb, sizeof(lb), "[cursor] late_us=%llu t_ms=%llu\n",
                        (unsigned long long)(late * 1000ull / g_cursor_tsc_per_ms),
                        (unsigned long long)(t1 / g_cursor_tsc_per_ms));
                    if (ln > 0)
                        syscall(SYS_DBGSOUT, (uint64_t)lb, (uint64_t)ln, 0, 0, 0, 0);
                }
            }
            __atomic_add_fetch(&g_cursor_late_n, 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_cursor_late_sum, late, __ATOMIC_RELAXED);
            uint64_t mx = __atomic_load_n(&g_cursor_late_max, __ATOMIC_RELAXED);
            while (late > mx) {
                if (__atomic_compare_exchange_n(&g_cursor_late_max, &mx, late,
                                                false, __ATOMIC_RELAXED,
                                                __ATOMIC_RELAXED))
                    break;
            }
        }
    }
}

int main(){
    const uint64_t boot_t0 = rdtsc64();
    /* 第一件事: 打开串口自检通道。用固定字符串 (不经过 snprintf), 排除
       "格式化函数本身出问题"导致日志缺失的可能。 */
    {
        static const char probe[] = "[desktop] main reached, start probe\n";
        syscall(SYS_DBGSOUT, (uint64_t)probe, (uint64_t)(sizeof(probe) - 1),
                0, 0, 0, 0);
    }

    /* ---- 帧缓冲初始化 -------------------------------------------------
       MapFB() 走 sys_dev_mmap: 内核把 FB 映射进本进程并返回目标 VA
       (内核日志 "Framebuffer mapped to VADDR: 0x..." 即此); 几何信息走
       GetFBInfo() 的 sys_dev_ioctl。
       这两条路径曾因为系统调用返回值根本回不到用户态而返回全 0, 桌面于是
       在 "framebuffer info failed" 上自杀 —— 根因是 user.asm 收尾写的是
       %rax 而不是帧槽 (见 docs/debug-hang-2026-10-11.md 第 11 节), 已修。
       这里保留逐个字段的兜底: 万一某个字段为 0, 用 ioctl 再取一次。 */
    FrameBuffer fb = GetFBInfo();
    fb.BaseAddress = (void*)MapFB();
    if (fb.Width == 0)
        fb.Width = syscall(SYSCALL_DEV_IOCTL, DEV_TYPE_FRAMEBUFFER, 0, 4, 0, 0, 0);
    if (fb.Height == 0)
        fb.Height = syscall(SYSCALL_DEV_IOCTL, DEV_TYPE_FRAMEBUFFER, 0, 2, 0, 0, 0);
    if (fb.PixelsPerScanLine == 0)
        fb.PixelsPerScanLine = syscall(SYSCALL_DEV_IOCTL, DEV_TYPE_FRAMEBUFFER, 0, 3, 0, 0, 0);
    if (fb.BufferSize == 0)
        fb.BufferSize = syscall(SYSCALL_DEV_IOCTL, DEV_TYPE_FRAMEBUFFER, 0, 1, 0, 0, 0);
    uint64_t FbAddr = (uint64_t)fb.BaseAddress;

    /* 启动自检日志: 桌面进程一旦"自己退了", 日志必须说清是哪一步。
       (实测: PROC 7 曾以 code=1 静默退出, 内核只知道"它调了 sys_exit(1)",
       不知道是 malloc 失败还是 compositor 初始化失败 —— 靠这里点名。) */
    char boot_msg[192];
    int bn = snprintf(boot_msg, sizeof(boot_msg),
                      "[desktop] start: fb=%llx %llux%llu psl=%llu bufsz=%llu\n",
                      (unsigned long long)FbAddr,
                      (unsigned long long)fb.Width,
                      (unsigned long long)fb.Height,
                      (unsigned long long)fb.PixelsPerScanLine,
                      (unsigned long long)fb.BufferSize);
    if (bn > 0) syscall(SYS_DBGSOUT, (uint64_t)boot_msg, (uint64_t)bn, 0, 0, 0, 0);

    /* 所有 "启动失败 -> return 1" 的地方统一走这个报告器: 之前静默退出
       让"桌面为什么没了"完全无法从日志回答。 */
    auto boot_fatal = [&](const char *what, unsigned long long bytes) -> int {
        int n = snprintf(boot_msg, sizeof(boot_msg),
                         "[desktop] FATAL: %s failed (bytes=%llu, %llux%llu) -> exit\n",
                         what, bytes, (unsigned long long)fb.Width,
                         (unsigned long long)fb.Height);
        if (n > 0) syscall(SYS_DBGSOUT, (uint64_t)boot_msg, (uint64_t)n, 0, 0, 0, 0);
        return 1;
    };

    uint32_t scrW = (uint32_t)fb.Width;
    uint32_t scrH = (uint32_t)fb.Height;
    if (scrW == 0 || scrH == 0 || FbAddr == 0)
        return boot_fatal("framebuffer info", (unsigned long long)FbAddr);

    size_t wallBytes = (size_t)scrW * scrH * sizeof(uint32_t);
    uint32_t* wallBuf = (uint32_t*)malloc(wallBytes);
    if (wallBuf == nullptr) {
        /* 降级而不是退出: 壁纸/合成缓冲各约 8MB@1080p, 一次分配失败不应
           让唯一的窗口管理器整体消失。这里退到 1/4 面积再试一次。 */
        wallBuf = (uint32_t*)malloc((wallBytes = wallBytes / 4));
        if (wallBuf == nullptr)
            return boot_fatal("wallpaper malloc", (unsigned long long)wallBytes);
    }

    const uint32_t barH = SKYWIN_TASKBAR_H;

    /* 桌面内嵌 Lua：把壁纸 framebuffer 交给脚本绘制（sky.wallpaper_*），
       C++ 不解析渐变/颜色配置；脚本在创建窗口之前完成绘制。 */
    SkyLuaInit(wallBuf, scrW, scrH);

    /* Pristine copy of just the taskbar strip, so the acrylic layer can be
       repainted every minute without darkening on top of itself. */
    uint32_t* cleanBar = (uint32_t*)malloc((size_t)scrW * barH * sizeof(uint32_t));
    if (cleanBar)
        memcpy(cleanBar, wallBuf + (uint64_t)(scrH - barH) * scrW,
               (size_t)scrW * barH * sizeof(uint32_t));

    Compositor& comp = Compositor::Get();
    if (!comp.Init((FrameBuffer*)&fb)) {
        /* 同样先降级: compositor 的后台缓冲是 malloc 出来的, 失败时
           报告具体字节数, 便于判断是"内存不够"还是"参数非法"。 */
        return boot_fatal("Compositor::Init",
                          (unsigned long long)((uint64_t)scrW * scrH * 4u));
    }

    /* 把壁纸交给合成器当背景层。原来没人调用 SetBackground, 于是每一行都
       先 memset 成黑色、再把壁纸窗口整行 memcpy 上去 —— 每帧白扔一整屏
       (1280x800x4 ≈ 4 MB) 的黑写 + 一次多余拷贝。 */
    comp.SetBackground(wallBuf);

    /* 任务栏行带永远重画: wm_draw_taskbar 是就地改写壁纸缓冲, 增量合成
       必须知道这块区域每帧都可能变 (否则时钟停在旧时间)。 */
    comp.SetDynamicRows((int32_t)(scrH - barH), (int32_t)scrH);

    /* Start compositor workers BEFORE spawning any client app: the other
       cores are idle now, so the pinned workers execute their entry ack
       immediately. The workers just spin until the first frame once windows
       are registered. */
    comp.StartWorkers();

    /* 启动自检: 确认 spawn worker 之后主线程的 TCB 自指针 ([fs:0] 就是运行期
       的 %fs 值) 没有被破坏。
       背景: 动态链接调试期间, 桌面曾在 StartWorkers 之后崩在 malloc 的
       `%fs` 访问上; 真正原因是内核侧 TPOFF64 公式算错 (见
       docs/dynamic-linking-plan.md), 但这条日志在定位过程中很有用,
       留下来作为回归检查 —— 它每进程只打一行。 */
    {
        uint64_t fsv = 0;
        __asm__ volatile("movq %%fs:0, %0" : "=r"(fsv));
        char m[160];
        int k = snprintf(m, sizeof(m),
                         "[desktop] after StartWorkers: fs(tcb)=0x%llx\n",
                         (unsigned long long)fsv);
        if (k > 0) syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)k, 0, 0, 0, 0);
    }

    bn = snprintf(boot_msg, sizeof(boot_msg),
                  "[desktop] compositor up, workspace allocated; spawning console\n");
    if (bn > 0) syscall(SYS_DBGSOUT, (uint64_t)boot_msg, (uint64_t)bn, 0, 0, 0, 0);

    WmDateTime bootDT;
    bool haveClock = wm_read_datetime(&bootDT);
    if (cleanBar)
        wm_draw_taskbar(wallBuf, cleanBar, scrW, scrH, 0, &bootDT, haveClock);

    static Window wallpaperWin;
    wallpaperWin.PosX = wallpaperWin.PosY = 0;
    wallpaperWin.SizeX = scrW;
    wallpaperWin.SizeY = scrH;
    wallpaperWin.FrameStartX = wallpaperWin.FrameStartY = 0;
    wallpaperWin.FrameEndX = scrW;
    wallpaperWin.FrameEndY = scrH;
    wallpaperWin.FbAddr = (uint64_t)wallBuf;

    static SkyWinPlacement place;
    uint64_t consoleSurf = TLoad(&fb, &place);

    /* ---- auto layers: registration order == initial stacking order -----
       Wallpaper first (bottom), console next, then every spawned client —
       no hand-numbered z values anywhere. The console keeps a layer handle
       only for the topmost-hit z comparison in the input loop. */
    comp.RegisterWindowAuto(&wallpaperWin);
    CompLayer* consoleLayer = nullptr;

    static Window consoleWin;
    if (consoleSurf && place.desk_surf) {
        consoleWin.PosX = place.x;
        consoleWin.PosY = place.y;
        consoleWin.SizeX = place.w;
        consoleWin.SizeY = place.h;
        consoleWin.FrameStartX = SKYWIN_CONTENT_X;
        consoleWin.FrameStartY = SKYWIN_CONTENT_Y;
        consoleWin.FrameEndX   = SKYWIN_CONTENT_X + SKYWIN_CONTENT_W;
        consoleWin.FrameEndY   = SKYWIN_CONTENT_Y + SkyWinContentH();
        consoleWin.FbAddr = place.desk_surf;
        consoleWin.HasAlpha = 1;   /* rounded corners + soft drop shadow */
        consoleLayer = comp.RegisterWindowAuto(&consoleWin);
    }

    /* ---- generic windowed clients ---------------------------------------
       Notepad is down to spawn PARAMETERS now: title, body size, paper
       colour, stacking offset. Caption drag / close / click-to-front /
       dead-process cleanup are app-agnostic (wm_client.cpp); adding
       another windowed app is one more wm_client_spawn() line.
       低内存（<80MiB）下优先常驻 Notepad/Settings，DOOM 改为 Ctrl+Alt+D 按需。 */
    const uint64_t bootMemMB = wm_total_mem_mb();
    const bool lowMemMode = (bootMemMB && bootMemMB < 80);
    bool bootHasDoomWad = false;
    /* 低内存下优先桌面应用（Notepad/Settings），DOOM 用 Ctrl+Alt+D 按需独占；
       ≥80MiB 时全部自动启动，保持原行为。 */
    /* 低内存（<80MiB）下把 RAM 留给 DOOM：Notepad/Settings 延迟，
       用户可随时 Ctrl+Alt+N / Ctrl+Alt+S 打开。 */
    if (!lowMemMode) {
        wm_client_spawn(comp, &fb, "/mp/notepad.elf", "Notepad",
                        560u, 420u, 0xFF0F0F12u, 90u, 70u);
    } else {
        char nm[112];
        int nn = snprintf(nm, sizeof(nm),
                          "[desktop] Notepad deferred (mem=%lu MiB; Ctrl+Alt+N)\n",
                          (unsigned long)bootMemMB);
        if (nn > 0) syscall(SYS_DBGSOUT, (uint64_t)nm, (uint64_t)nn, 0, 0, 0, 0);
    }

    /* DOOM (PureDOOM shim). The game is only spawned when an IWAD is
       actually present at /mp/doom.wad (registered) or /mp/doom1.wad
       (shareware) — otherwise the client would I_Error() and exit during
       boot. Body 640x440 leaves the WM a 640x400 content area, i.e. exactly
       2x DOOM's fixed 320x200 framebuffer. Sound and music are hidden:
       there is no audio driver. */
    {
        FILE* wad = fopen("/mp/doom.wad", "rb");
        if (!wad) wad = fopen("/mp/doom1.wad", "rb");
        if (wad) {
            fclose(wad);
            bootHasDoomWad = true;
            /* DOOM 的峰值需求约 25-30 MiB (ELF + 4 MiB zone + 运行时堆)。
               在 64 MiB 的目标机上, 桌面 + 控制台 + 记事本本身只用约 30 MiB,
               整机零 OOM、完全正常; 一旦再拉起 DOOM, 内核就开始连环 OOM,
               DOOM 自己也会因为读盘失败 (lwext4 拿不到块缓冲) 中途退出。
               实测: 不含 DOOM 时 64 MiB 与 56 MiB 都是 OOM=0、无崩溃;
               含 DOOM 需要 84 MiB 才稳定。

               所以默认**不自动启动** DOOM。需要 DOOM 时把下面这个开关改成 1
               (相应地整机内存请给到 84 MiB 以上)。
               注: 曾经尝试过"运行时探测剩余内存再决定", 但那需要在低内存下
               真的分配并触碰 24 MiB, 会把整机拖进剧烈换页 (64 MiB 下
               OOM 4806 次), 反而更糟 —— 故改回编译期开关。 */
#define DESKTOP_ENABLE_DOOM 1
            /* 运行时按**内存总量**决定是否拉起 DOOM, 而不是编译期写死:
               64 MiB 目标机跳过 (否则内核连锁 OOM, DOOM 也会读盘失败),
               >=84 MiB 正常启动。同一份镜像在两种配置下都对, 无需改代码重编。
               阈值 84 MiB 来自实测 (72 MiB 时 37 次 OOM, 96 MiB 完全干净)。 */
            const uint64_t memMB = wm_total_mem_mb();
            (void)memMB;
            /* 不在启动路径自动拉起 DOOM：它的 R_Init/WAD 冷读会把桌面 ready
               推迟数十秒，并在 64MiB 目标机上与桌面应用抢内存。DOOM 改为
               Ctrl+Alt+D 按需启动；低内存下建议先关闭 Notepad/Settings。 */
            {
                char msg[128];
                int mn = snprintf(msg, sizeof(msg),
                                  "[desktop] DOOM on demand (Ctrl+Alt+D, mem=%lu MiB%s)\n",
                                  (unsigned long)wm_total_mem_mb(),
                                  lowMemMode ? ", low-memory" : "");
                if (mn > 0)
                    syscall(SYS_DBGSOUT, (uint64_t)msg, (uint64_t)mn, 0, 0, 0, 0);
            }
            /* 低内存目标机优先保证 DOOM 可运行：Notepad/Settings 已延迟，
               这里自动拉起 DOOM（仍可用 Ctrl+Alt+D 重新聚焦/恢复）。 */
            if (lowMemMode) {
                wm_client_spawn(comp, &fb, "/mp/doom.elf", "DOOM",
                                640u, 440u, 0xFF000000u, 120u, 60u);
            }
        }
    }

    /* 内存分档（与 DOOM zone/启动策略共用；QEMU -m64M 时总量约 56MiB）。 */

    /* ---- Installer / Settings ------------------------------------------------
       Installer 不随桌面自动启动：首启时 Settings 窗口显示 "press I to run
       Installer"，用户按 I（或 Ctrl+Alt+I）再拉起它。这样安装写盘发生在桌面
       完成启动之后，避免与启动期大量并发 FS 读（DOOM WAD/字体/程序加载）
       叠在一起；安装完成后 Settings 重新读 index。
       Settings: 自动拉起并置顶（桌面设置 + .lua 加载界面）。低内存下优先保证
       桌面应用常驻；DOOM 由 Ctrl+Alt+D 按需独占（切换时关闭其它重型窗口）。 */
    WmClient* bootSettingsClient = nullptr;
    if (!lowMemMode) {
        bootSettingsClient =
            wm_client_spawn(comp, &fb, "/mp/settings.elf", "Settings",
                            620u, 430u, 0xFF121218u, 40u, 40u);
    } else {
        char dm[112];
        int dn = snprintf(dm, sizeof(dm),
                          "[desktop] Settings deferred (mem=%lu MiB; Ctrl+Alt+S)\n",
                          (unsigned long)bootMemMB);
        if (dn > 0) syscall(SYS_DBGSOUT, (uint64_t)dm, (uint64_t)dn, 0, 0, 0, 0);
    }

    /* Desktop-owned (NOT shared with the client) full-work-area surface used
       only while maximized: opaque, no rounded shadow margin. The live text is
       mirrored in from the normal shared surface each frame.

       2026-10 内存: 原来在启动时就 malloc 整块 (~4MiB), 但绝大多数会话从不
       最大化。改成**第一次最大化时才分配** —— 64MiB 目标下这 4MiB 是硬开销。 */
    const uint32_t maxW = scrW;
    const uint32_t maxH = scrH - barH;
    uint32_t* maxSurf = nullptr;
    auto ensure_max_surf = [&]() -> uint32_t* {
        if (maxSurf) return maxSurf;
        maxSurf = (uint32_t*)malloc((size_t)maxW * maxH * sizeof(uint32_t));
        if (!maxSurf) return nullptr;
        FrameBuffer mb;
        mb.BaseAddress       = maxSurf;
        mb.BufferSize        = (uint64_t)maxW * maxH * sizeof(uint32_t);
        mb.Width = mb.PixelsPerScanLine = maxW;
        mb.Height            = maxH;
        DrawFillRect(&mb, 0, 0, maxW, SKYWIN_TITLE_H, SkyRGBTitle());
        DrawFillRect(&mb, 0, SKYWIN_TITLE_H, maxW, maxH - SKYWIN_TITLE_H, SkyRGBPaper());
        DrawFillRect(&mb, 0, SKYWIN_TITLE_H - 1, maxW, 1, SkyRGBSeparator());
        TTF_Font* mf = console_font();
        if (mf)
            TTF_DrawText(&mb, mf, 14, (SKYWIN_TITLE_H - 22) / 2,
                         "Skyline Console", SkyRGBInk());
        SkyPaintCaptionIcons(&mb, 0, 0, (int32_t)maxW,
                             (int32_t)SKYWIN_TITLE_H, 1);
        return maxSurf;
    };

    /* WM-owned fixed-pitch surface used after an interactive edge resize. Its
       pitch is the maximum work-area width (plus shadow margin) so a drag that
       changes width never reallocates; unused right-hand columns stay alpha 0
       and are skipped by the alpha blender. */
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const int32_t rzPitch = (int32_t)maxW + 2 * M;
    const int32_t rzCapRows = (int32_t)maxH + 2 * M;
    uint32_t* rzSurf = nullptr;

    for (int warm = 0; warm < 8; warm++) {
        comp.Compose();
        sys_yield();
    }

    MouseInit();

    /* WM-side keyboard channel: map the same shared event ring (the notepad
       app is the text consumer; the WM reads global keys / future focus). */
    static KbdShared* wmKbd = nullptr;
    uint64_t kbdAddr = syscall(SYSCALL_DEV_MMAP, (uint64_t)KBD_DEV_TYPE,
                               0, 0, 0, 0, 0);
    if ((int64_t)kbdAddr > 0) wmKbd = (KbdShared*)kbdAddr;
    int wmKbdSlot = wmKbd ? kbd_reader_register(wmKbd, (int32_t)sys_getpid()) : -1;
    uint64_t wmKbdCursor = wmKbdSlot >= 0 ? kbd_reader_pos(wmKbd, wmKbdSlot) : 0;

    const uint64_t tsc_per_ms = probe_tsc_per_ms();
    g_cursor_tsc_per_ms = tsc_per_ms;   /* 光标线程的 2 ms 节拍基准 */
    const uint64_t move_gap   = 8u   * tsc_per_ms;   /* pointer overlay ~120Hz */
    const uint64_t scene_gap  = 33u  * tsc_per_ms;   /* recompose scene ~30Hz */
    const uint64_t idle_gap   = 50u  * tsc_per_ms;   /* scene refresh, still  */
    const uint64_t chrome_gap = 16u  * tsc_per_ms;   /* live-resize repaint  */
    const uint64_t clock_gap  = 500u * tsc_per_ms;   /* poll RTC at 2 Hz */
    (void)move_gap;   /* 保留的调参常量: 光标/空闲节流已由 CursorThread 接管 */
    (void)idle_gap;

    /* 进桌面耗时 (main 入口 -> 主循环就绪): 把"卡"的入口段单独量化 */
    {
        char pm[160];
        int pn = snprintf(pm, sizeof(pm),
                          "[perf] desktop ready in %llums (fb %llux%llu, barH=%llu)\n",
                          (unsigned long long)((rdtsc64() - boot_t0) / tsc_per_ms),
                          (unsigned long long)scrW, (unsigned long long)scrH,
                          (unsigned long long)barH);
        if (pn > 0) syscall(SYS_DBGSOUT, (uint64_t)pm, (uint64_t)pn, 0, 0, 0, 0);
    }
    /* 桌面就绪: 清掉启动期长关中断对 tick-gap 统计的污染；光标慢事件
     * 也从此开始计数，只看稳定期尾延迟。 */
    syscall(32, 22, 0, 0, 0, 0, 0);
    g_cursor_slow20 = 0;
    g_cursor_slow50 = 0;
    g_cursor_slow_logs = 0;
    uint64_t pf_loops = 0, pf_last_report = 0;

    int32_t prev_x = -100;
    int32_t prev_y = -100;

    int32_t fb_width = (int32_t)fb.Width;
    int32_t fb_height = (int32_t)fb.Height;

    ps2_mouse_state_t *p = (ps2_mouse_state_t*)mouse_addr;

    uint32_t seq1, seq2;
    int32_t mx, my;
    uint64_t last_move  = rdtsc64();   /* 旧主线程贴图路径遗留时间戳 */
    uint64_t last_scene = rdtsc64();   /* 场景节流时间戳 (保留供诊断) */
    uint64_t last_chrome = 0;
    uint64_t last_clock = 0;
    uint64_t last_client_seq = 0;   /* 控制台 OUT_SEQ 监视 (dirty 标记) */
    (void)last_move;    /* 光标已由独立线程贴图, 主线程不再使用 */
    (void)last_scene;

    /* ---- window-manager interaction state ---- */
    enum { WM_NORMAL = 0, WM_MAX = 1, WM_MIN = 2, WM_CLOSED = 3 } wmMode = WM_NORMAL;
    int wm_prior = WM_NORMAL;   /* 最小化先态 */
    uint32_t normX = place.x, normY = place.y;   /* NORMAL surface top-left   */
    uint32_t normW = SKYWIN_W, normH = SKYWIN_H; /* NORMAL body size          */
    bool     prevLeft = false, dragging = false, resizing = false;
    bool     clientResizing = false;   /* a generic client owns the edge drag  */
    WmClient* rzClient = nullptr;      /* the client being resized             */
    int32_t  grabDX = 0, grabDY = 0;
    uint8_t  rzDir = 0;   /* edge resize directions: bit0 L,1 R,2 T,3 B       */
    int32_t  rsX = 0, rsY = 0, rsW = 0, rsH = 0, rsMX = 0, rsMY = 0;
    int      pressHit = 0;   /* 0 none,1 caption,2 min,3 max,4 close,5 tb,6 rz,8 content;
                                generic-client presses are owned by wm_client_* */
    int      tbPressId = -1; /* taskbar pill id under the current press        */
    /* 点击焦点: 按下命中某个窗口时记录它的 pid。焦点不再只看 z 序 ——
       DOOM 一启动就在最上层, 按 z 序它会永久抢走键盘, 于是点开 Console
       敲字却一个都收不到, 表现就是输入卡死。 */
    static uint64_t press_focus_pid = 0;
    uint8_t  ml = 0;         /* left-button snapshot from the seqlock block    */
    uint8_t  mr = 0;         /* right-button snapshot (鼠标投递给客户端用)     */

    /* ---- focus routing (keyboard delivery follows click-to-front) ----
       显式焦点 = 用户最后按下的窗口 (press_focus_pid)；它必须仍可见/未最小化/
       未关闭才有效，否则回退到"最高可见 z"窗口（console 与 client 统一比较
       layer->z）。press edge / 任务栏 restore/raise 都在同一帧调用
       wm_refocus()/wm_focus_immediate()，不再依赖下一帧自愈。 */
    auto wm_focus_pid = [&](uint64_t pid) {
        if (!wmKbd) return;
        if (!pid) { kbd_focus_broadcast(wmKbd); return; }
        int s = kbd_slot_for_pid(wmKbd, (int32_t)pid);
        if (s >= 0) kbd_focus_set_slot(wmKbd, s);
        /* slot not registered yet: leave the current owner, retried next frame */
    };
    /* pid 对应的窗口现在是否可接收键盘焦点（可见、未最小化、未关闭）。 */
    auto wm_pid_focusable = [&](uint64_t pid) -> bool {
        if (!pid) return false;
        if (place.client_pid == pid)
            return (wmMode == WM_NORMAL || wmMode == WM_MAX) &&
                   consoleLayer != nullptr;
        const int nc = wm_client_count();
        for (int i = 0; i < nc; i++) {
            WmClient* c = wm_client_by_order(i);
            if (c && c->place.client_pid == pid)
                return c->used && c->layer != nullptr && !c->minimized;
        }
        return false;
    };
    /* pid 的窗口是否是当前最高可见窗口（console 与 client 统一按 layer->z）。 */
    auto wm_pid_is_top = [&](uint64_t pid) -> bool {
        if (!pid) return false;
        const bool consVis = (wmMode == WM_NORMAL || wmMode == WM_MAX) &&
                             consoleLayer != nullptr;
        WmClient* tc = wm_client_top_visible();
        if (consVis && (!tc || consoleLayer->z >= tc->layer->z))
            return place.client_pid == pid;
        return tc && tc->place.client_pid == pid;
    };
    auto wm_refocus = [&]() {
        if (!wmKbd) return;
        /* 开始菜单打开时把键盘焦点钉在 WM 自己的 reader slot：所有客户端
           （含 console）都收不到键，菜单独占 Up/Down/Enter/Esc，按 Esc 不会
           把当前应用关掉、Enter 不会误触发设置项。关闭菜单后 wm_refocus()
           自动回到"显式焦点 -> 最高可见窗口"的正常路径。 */
        if (g_startOpen) {
            if (wmKbdSlot >= 0) kbd_focus_set_slot(wmKbd, wmKbdSlot);
            return;
        }
        /* 1) 显式焦点优先 —— 但必须仍可见/未最小化/未关闭，否则键盘会留在
              隐藏窗口上（最小化后打不进字 / 关窗后按键丢失）。 */
        if (press_focus_pid != 0) {
            if (wm_pid_focusable(press_focus_pid)) {
                const int fs = kbd_slot_for_pid(wmKbd, (int32_t)press_focus_pid);
                if (fs >= 0) kbd_focus_set_slot(wmKbd, fs);
                /* slot 尚未注册（刚 spawn 的客户端）: 保持当前 owner，
                   下一帧 wm_refocus 会补上，避免焦点闪回其它窗口。 */
                return;
            }
            press_focus_pid = 0;   /* 焦点窗口已最小化/关闭: 立即失效 */
        }
        /* 2) 回退: 最高可见窗口（console 与 client 统一比较 layer->z）。 */
        const bool consVis = (wmMode == WM_NORMAL || wmMode == WM_MAX) &&
                             consoleLayer != nullptr;
        WmClient* tc = wm_client_top_visible();
        if (consVis && (!tc || consoleLayer->z >= tc->layer->z))
            wm_focus_pid(place.client_pid);
        else if (tc)
            wm_focus_pid(tc->place.client_pid);
        else
            kbd_focus_broadcast(wmKbd);
    };
    /* 立即请求焦点: 记录显式焦点并在同一帧设置 kbd_focus_set_slot。 */
    auto wm_focus_immediate = [&](uint64_t pid) {
        press_focus_pid = pid;
        wm_refocus();
        /* 无头门禁用焦点切换证据（只在目标变化时打一行）。 */
        static uint64_t focus_logged = ~0ull;
        if (pid != focus_logged) {
            focus_logged = pid;
            char fm[80];
            int fn = snprintf(fm, sizeof(fm), "[wm] focus pid=%llu\n",
                              (unsigned long long)pid);
            if (fn > 0)
                syscall(SYS_DBGSOUT, (uint64_t)fm, (uint64_t)fn, 0, 0, 0, 0);
        }
    };

    /* 启动时最后 spawn 的 Settings 是初始焦点（WM 会把它置顶）；若它的
       键盘 reader slot 还没注册，wm_refocus 会在后续帧自动补上。 */
    if (bootSettingsClient)
        wm_focus_immediate(bootSettingsClient->place.client_pid);

    /* ---- 全局快捷键（Ctrl+Alt+S/N/I/E/D/T/C/B）：聚焦/拉起各应用/菜单。
       键盘事件环是广播/焦点投递之外的同一份事件，WM 自己始终能收到这些组合键，
       所以即使当前焦点在 Notepad/DOOM 上也能用快捷键切回设置界面。 */
    auto raise_or_spawn = [&](const char* title, const char* elf,
                              uint32_t bw, uint32_t bh, uint32_t paper,
                              uint32_t dx, uint32_t dy) -> bool {
        WmClient* c = wm_client_find_title(title);
        if (!c && elf)
            c = wm_client_spawn(comp, &fb, elf, title, bw, bh, paper, dx, dy);
        if (!c) return false;
        if (c->minimized) {
            bool d = false;
            wm_client_restore(comp, c, fb_width, fb_height, (int32_t)barH, &d);
        }
        comp.RaiseWindow(&c->win);
        wm_focus_immediate(c->place.client_pid);   /* 立即切焦点，不等下一帧 */
        return true;
    };

    /* ---- 开始菜单状态机 --------------------------------------------------
       只捕获 main 作用域的 comp / wallBuf / cleanBar / scrW / scrH / barH 等；
       wmDirty 是每帧局部变量，统一由调用点置位（快捷键走 shortcutDirty）。 */
    auto start_menu_taskbar = [&]() {
        if (!wallBuf || !cleanBar) return;
        WmDateTime sdt;
        const bool have = wm_read_datetime(&sdt);
        const int st = (wmMode == WM_MIN) ? 1 : (wmMode == WM_CLOSED ? 2 : 0);
        wm_draw_taskbar(wallBuf, cleanBar, scrW, scrH, st, &sdt, have);
    };
    auto start_menu_open = [&]() {
        if (g_startOpen) return;
        if (!g_startSurf) {
            g_startSurf = (uint32_t*)malloc((size_t)SKY_START_MENU_W *
                                            SKY_START_MENU_H * sizeof(uint32_t));
            if (!g_startSurf) return;
        }
        g_startOpen = true;
        g_startAbout = false;
        g_startSel = 0;
        wm_paint_start_menu(scrH, (uint32_t)barH);
        g_startWin.PosX = (uint32_t)g_startX;
        g_startWin.PosY = (uint32_t)g_startY;
        g_startWin.SizeX = SKY_START_MENU_W;
        g_startWin.SizeY = SKY_START_MENU_H;
        g_startWin.FrameStartX = 0; g_startWin.FrameStartY = 0;
        g_startWin.FrameEndX = SKY_START_MENU_W;
        g_startWin.FrameEndY = SKY_START_MENU_H;
        g_startWin.FbAddr = (uint64_t)(uintptr_t)g_startSurf;
        g_startWin.HasAlpha = 1;
        g_startLayer = comp.RegisterWindowAuto(&g_startWin);
        if (!g_startLayer) {         /* 注册失败：不留半开状态 */
            g_startOpen = false;
            return;
        }
        start_menu_taskbar();        /* 开始按钮切到高亮态 */
        wm_refocus();                /* 键盘焦点钉在 WM slot（菜单独占按键） */
        comp.ForceFullCompose();
        char m[96];
        int n = snprintf(m, sizeof(m), "[wm] start menu: open items=%d\n",
                         SKY_START_ITEMS);
        if (n > 0)
            syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)m, (uint64_t)n, 0,0,0,0);
    };
    auto start_menu_close = [&]() {
        if (!g_startOpen) return;
        g_startOpen = false;
        g_startAbout = false;
        g_startPressIdx = -1;
        if (g_startLayer) {
            comp.UnregisterWindow(&g_startWin);  /* auto layer 随之退役 */
            g_startLayer = nullptr;
        }
        /* 菜单独占输入：把其它 reader 的消费游标推进到当前 head，丢弃菜单
           期间堆积的按键。否则关闭菜单后旧焦点窗口会"补读"这些 Enter/Esc
           （实测 Settings 把菜单的 Enter 当成"应用主题"、Esc 直接退出）。 */
        if (wmKbd) {
            const uint64_t kh = __atomic_load_n(&wmKbd->head, __ATOMIC_ACQUIRE);
            for (int s = 0; s < (int)KBD_MAX_READERS; s++) {
                if (s == wmKbdSlot) continue;
                if (__atomic_load_n(&wmKbd->consumer[s], __ATOMIC_ACQUIRE) != 0)
                    kbd_reader_setpos(wmKbd, s, kh);
            }
        }
        start_menu_taskbar();
        wm_refocus();                /* 恢复正常焦点路由 */
        comp.ForceFullCompose();
        /* 用本地缓冲 + snprintf 的返回值作为长度（与 open/select 日志同一
           条已验证可输出路径）；直接对字符串常量求 strlen 的写法在这个
           freestanding libc 下实测没有输出。 */
        char cm[80];
        int cn = snprintf(cm, sizeof(cm), "[wm] start menu: close\n");
        if (cn > 0)
            syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)cm, (uint64_t)cn,
                    0,0,0,0);
    };
    auto start_menu_toggle = [&]() -> bool {
        if (g_startOpen) start_menu_close();
        else start_menu_open();
        char tm[96];
        int tn = snprintf(tm, sizeof(tm), "[wm] start menu: toggle %s\n",
                          g_startOpen ? "open" : "close");
        if (tn > 0)
            syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)tm, (uint64_t)tn,
                    0,0,0,0);
        return true;
    };
    auto start_menu_repaint = [&]() {
        wm_paint_start_menu(scrH, (uint32_t)barH);
        comp.ForceFullCompose();
    };
    auto start_menu_activate = [&](int idx) -> bool {
        if (idx < 0 || idx >= SKY_START_ITEMS) return false;
        const StartItem* it = &kStartItems[idx];
        {
            char m[128];
            int n = snprintf(m, sizeof(m),
                             "[wm] start menu: select=%d label=%s\n",
                             idx, it->label);
            if (n > 0)
                syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)m, (uint64_t)n,
                        0,0,0,0);
        }
        if (it->kind == 2) {         /* About：切换页面，不关闭菜单 */
            g_startAbout = !g_startAbout;
            start_menu_repaint();
            return true;
        }
        /* 必须先关菜单再启动：关闭后 wm_refocus 走常规路径，
           raise_or_spawn 的 wm_focus_immediate 才能落到新窗口上。 */
        start_menu_close();
        if (it->kind == 1) {         /* Console：恢复/置顶/聚焦 */
            if (consoleLayer) {
                if (wmMode == WM_MIN) {
                    wmMode = (decltype(wmMode))wm_prior;
                    if (wmMode == WM_MAX && ensure_max_surf())
                        wm_apply_max(&consoleWin, maxSurf, maxW, maxH);
                    else {
                        wmMode = WM_NORMAL;
                        wm_apply_normal(&consoleWin, &place, normX, normY,
                                        normW, normH, rzSurf, rzPitch);
                    }
                    comp.SetVisible(&consoleWin, true);
                }
                comp.RaiseWindow(&consoleWin);
                wm_focus_immediate(place.client_pid);
            }
            char lm[96];
            int ln = snprintf(lm, sizeof(lm),
                              "[wm] start menu: launch=Console\n");
            if (ln > 0)
                syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)lm, (uint64_t)ln,
                        0,0,0,0);
        } else if (it->needsWad && !bootHasDoomWad) {
            char lm[96];
            int ln = snprintf(lm, sizeof(lm),
                              "[wm] start menu: launch=DOOM skipped (no WAD)\n");
            if (ln > 0)
                syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)lm, (uint64_t)ln,
                        0,0,0,0);
        } else {
            raise_or_spawn(it->title, it->elf, it->w, it->h,
                           it->paper, it->dx, it->dy);
            char m[128];
            int n = snprintf(m, sizeof(m), "[wm] start menu: launch=%s\n",
                             it->title);
            if (n > 0)
                syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)m, (uint64_t)n,
                        0,0,0,0);
        }
        return true;
    };

    bool wmForceFullCompose = false;
    (void)wmForceFullCompose;   /* 兼容旧路径的置位: 合成器内部已自行管理整屏标志 */
    comp.SetCursor(0, 0, true);

    /* 重新应用 .lua 主题后，用当前运行期 theme 重绘控制台 chrome；内容区
       像素先保存/恢复，避免把控制台文字抹掉。 */
    auto repaint_console_chrome = [&]() {
        if (!place.desk_surf) return;
        const int32_t surfW = (int32_t)SKYWIN_SURF_W;
        const int32_t surfH = (int32_t)SKYWIN_SURF_H;
        const uint32_t cw = (uint32_t)SKYWIN_CONTENT_W;
        const uint32_t ch = (uint32_t)SkyWinContentH();
        if (cw == 0u || ch == 0u) return;
        uint32_t* base = (uint32_t*)place.desk_surf;
        uint32_t* tmp = (uint32_t*)malloc((size_t)cw * ch * sizeof(uint32_t));
        if (!tmp) return;
        for (uint32_t r = 0; r < ch; r++) {
            const uint32_t* sp = base
                + (uint64_t)(SKYWIN_CONTENT_Y + r) * (uint32_t)surfW
                + SKYWIN_CONTENT_X;
            memcpy(tmp + (uint64_t)r * cw, sp, (size_t)cw * sizeof(uint32_t));
        }
        FrameBuffer s;
        s.BaseAddress       = base;
        s.BufferSize        = (uint64_t)surfW * surfH * sizeof(uint32_t);
        s.Width             = (uint64_t)surfW;
        s.PixelsPerScanLine = (uint64_t)surfW;
        s.Height            = (uint64_t)surfH;
        SkyPaintChromeSized(&s, surfW, surfH, (int32_t)SKYWIN_W,
                            (int32_t)SKYWIN_H, 0, "Skyline Console",
                            SkyRGBPaper());
        for (uint32_t r = 0; r < ch; r++) {
            uint32_t* dp = base
                + (uint64_t)(SKYWIN_CONTENT_Y + r) * (uint32_t)surfW
                + SKYWIN_CONTENT_X;
            memcpy(dp, tmp + (uint64_t)r * cw, (size_t)cw * sizeof(uint32_t));
        }
        free(tmp);
    };

    /* 光标线程: 见 CursorThreadEntry 的说明。必须在 SetCursor 之后启动,
       否则第一帧可能先被线程画一次再被初始化覆盖。 */
    g_mouse_page = p;
    {
        char mm[128];
        int mn = snprintf(mm, sizeof(mm),
                          "[desktop] mouse_addr=0x%llx p=%p g_mouse_page=%p\n",
                          (unsigned long long)mouse_addr, (void*)p,
                          (void*)g_mouse_page);
        if (mn > 0) syscall(SYS_DBGSOUT, (uint64_t)mm, (uint64_t)mn, 0, 0, 0, 0);
    }
    {
        /* hint=0 (固定 CPU0)。试过 hint=UINT64_MAX 让内核按负载选核：
         * DOOM 满载下 cursor 平均 2.2ms / 最大 140ms，比固定 CPU0 的
         * 1.2ms / 150ms 更差，所以保留固定放置。尾延迟的根因在定时器
         * 唤醒被长内核段/关中断段拖住，不是选核。 */
        const long cursor_rc = (long)sys_thread_launch((uint64_t)CursorThreadEntry, 0);
        char cm[96];
        const int cn = snprintf(cm, sizeof(cm),
                                "[desktop] cursor thread launch rc=%ld\n", cursor_rc);
        if (cn > 0)
            syscall(SYS_DBGSOUT, (uint64_t)cm, (uint64_t)cn, 0, 0, 0, 0);
        if (cursor_rc < 0) {
            /* 启动失败就退回主线程贴图 (老路径), 保证光标仍可用 */
            g_mouse_page = nullptr;
        }
    }
    /* 光标位置/可见性是"结构性"状态: 之后的第一次合成必须整屏 (局部行带可能
       根本不含光标所在行, 那样屏幕上就没有箭头)。 */
    wmForceFullCompose = true;

    bool wmShortcutDirty = false;

    for(;;){
        /* take the newest available mouse snapshot (seqlock retry) */
        while (true) {
            seq1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
            if (seq1 & 1) continue;
            mx = p->x;
            my = p->y;
            ml = p->left;
            mr = p->right;
            seq2 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
            if (seq1 == seq2) break;
        }

        if (mx < 0) mx = 0;
        if (my < 0) my = 0;
        if (mx >= fb_width - 16) mx = fb_width - 16;
        if (my >= fb_height - 16) my = fb_height - 16;
        /* 把采样值发布给光标线程（单条 64 位原子存，x 高 32 位 / y 低 32 位）。
           不写回内核共享页 —— 那会和驱动更新竞争（见下）。 */
        __atomic_store_n(&g_mouse_pos,
                         ((int64_t)(uint32_t)mx << 32) | (uint32_t)my,
                         __ATOMIC_RELEASE);
        /* 注意: 这里**不要**把夹紧后的坐标写回共享状态。
           曾经这么做过, 结果是一场竞态: 桌面每个循环都写回, 而驱动随时可能
           刚更新了位置 —— 写回会把新位置覆盖成旧值, 单次移动很容易被抹掉
           (实测光标直接卡在原地不动)。
           死区问题已经在内核侧解决: 驱动累加时就夹紧到 [0, 16384]
           (见 mouse.cpp), 指针不可能再跑到负数或无穷远。 */

        /* Drain the WM keyboard cursor (multi-reader ring; notepad has its
           own). 这里只处理**全局快捷键**；普通文本输入仍由焦点客户端自己
           从同一事件环读取。 */
        if (wmKbd) {
            bool shortcutDirty = false;
            uint64_t kh = __atomic_load_n(&wmKbd->head, __ATOMIC_ACQUIRE);
            wmKbdCursor = kbd_reader_resync(wmKbd, wmKbdCursor);
            while (wmKbdCursor < kh) {
                KbdEvent ke = wmKbd->ring[wmKbdCursor & (KBD_RING_CAP - 1u)];
                if (ke.action == KBD_ACTION_DOWN) {
                    const bool ctrl = (ke.mods & (KBD_MOD_LCTRL | KBD_MOD_RCTRL)) != 0;
                    const bool alt  = (ke.mods & (KBD_MOD_LALT | KBD_MOD_RALT)) != 0;

                    /* 开始菜单独占键盘：wm_refocus 已把焦点钉在 WM 自己的
                       reader slot，客户端不会同时收到这些键（Esc 不会误关
                       应用、Enter 不会误触发设置项）。 */
                    if (g_startOpen && !ctrl && !alt) {
                        switch (ke.key) {
                        case KBD_KEY_UP:
                            g_startSel = (g_startSel + SKY_START_ITEMS - 1) % SKY_START_ITEMS;
                            start_menu_repaint(); shortcutDirty = true; break;
                        case KBD_KEY_DOWN:
                            g_startSel = (g_startSel + 1) % SKY_START_ITEMS;
                            start_menu_repaint(); shortcutDirty = true; break;
                        case KBD_KEY_HOME:
                            g_startSel = 0;
                            start_menu_repaint(); shortcutDirty = true; break;
                        case KBD_KEY_END:
                            g_startSel = SKY_START_ITEMS - 1;
                            start_menu_repaint(); shortcutDirty = true; break;
                        case '\n':
                        case '\r':
                            if (g_startAbout) {
                                g_startAbout = false;
                                start_menu_repaint();
                                shortcutDirty = true;
                            } else {
                                shortcutDirty |= start_menu_activate(g_startSel);
                            }
                            break;
                        case 0x1B:
                            if (g_startAbout) {
                                g_startAbout = false;
                                start_menu_repaint();
                            } else {
                                start_menu_close();
                            }
                            shortcutDirty = true;
                            break;
                        default: break;
                        }
                    }

                    if (ctrl && alt) {
                        const char k = (char)ke.key;
                        if (k == 'b' || k == 'B')
                            shortcutDirty |= start_menu_toggle();
                        else if (k == 'e' || k == 'E') {
                            /* 无鼠标/无头门禁的直达入口；菜单开着时先关掉，
                               否则新窗口的焦点会被菜单的黑洞路由吃掉。 */
                            if (g_startOpen) start_menu_close();
                            shortcutDirty |= raise_or_spawn("Explorer",
                                    "/mp/explorer.elf", 640u, 460u,
                                    0xFF0F0F12u, 110u, 50u);
                        }
                        else if (k == 's' || k == 'S')
                            shortcutDirty |= raise_or_spawn("Settings", "/mp/settings.elf",
                                                            620u, 430u, 0xFF121218u, 40u, 40u);
                        else if (k == 'n' || k == 'N')
                            shortcutDirty |= raise_or_spawn("Notepad", "/mp/notepad.elf",
                                                            560u, 420u, 0xFF0F0F12u, 90u, 70u);
                        else if (k == 'i' || k == 'I')
                            shortcutDirty |= raise_or_spawn("Installer", "/mp/installer.elf",
                                                            560u, 380u, 0xFF14141Au, 70u, 60u);
                        else if ((k == 'd' || k == 'D') && bootHasDoomWad)
                            shortcutDirty |= raise_or_spawn("DOOM", "/mp/doom.elf",
                                                            640u, 440u, 0xFF000000u, 120u, 60u);
                        /* Ctrl+Alt+D 已被 DOOM 占用，DOS 控制台固定用 T。 */
                        else if (k == 't' || k == 'T')
                            shortcutDirty |= raise_or_spawn("DOS", "/mp/dos.elf",
                                                            660u, 272u, 0xFF000000u, 90u, 60u);
                        else if (k == 'c' || k == 'C') {
                            /* 聚焦/恢复 Console（无鼠标时的键盘入口）。 */
                            if (consoleLayer) {
                                if (wmMode == WM_MIN) {
                                    wmMode = (decltype(wmMode))wm_prior;
                                    if (wmMode == WM_MAX && ensure_max_surf()) {
                                        wm_apply_max(&consoleWin, maxSurf, maxW, maxH);
                                    } else {
                                        wmMode = WM_NORMAL;
                                        wm_apply_normal(&consoleWin, &place,
                                                        normX, normY, normW, normH,
                                                        rzSurf, rzPitch);
                                    }
                                    comp.SetVisible(&consoleWin, true);
                                }
                                comp.RaiseWindow(&consoleWin);
                                wm_focus_immediate(place.client_pid);
                                shortcutDirty = true;
                            }
                        } else if (k == 'm' || k == 'M') {
                            /* 切换焦点窗口的最大化状态（键盘可达的最小化/最大化验证）。 */
                            WmClient* fc = wm_client_find_pid(press_focus_pid);
                            if (!fc && press_focus_pid == place.client_pid &&
                                (wmMode == WM_NORMAL || wmMode == WM_MAX)) {
                                if (wmMode == WM_NORMAL && ensure_max_surf()) {
                                    wmMode = WM_MAX;
                                    wm_apply_max(&consoleWin, maxSurf, maxW, maxH);
                                } else if (wmMode == WM_MAX) {
                                    wmMode = WM_NORMAL;
                                    wm_apply_normal(&consoleWin, &place,
                                                    normX, normY, normW, normH,
                                                    rzSurf, rzPitch);
                                }
                                comp.RaiseWindow(&consoleWin);
                                shortcutDirty = true;
                            } else if (fc && !fc->minimized) {
                                bool d = false;
                                wm_client_toggle_max(fc, fb_width, fb_height,
                                                     (int32_t)barH, &d);
                                comp.RaiseWindow(&fc->win);
                                wm_focus_immediate(fc->place.client_pid);
                                shortcutDirty |= d;
                            }
                        } else if (k == 'h' || k == 'H') {
                            /* 最小化焦点窗口：稍后 Ctrl+Alt+<窗口快捷键> 恢复时必须
                               回到最小化前的最大化状态。 */
                            WmClient* fc = wm_client_find_pid(press_focus_pid);
                            if (!fc && press_focus_pid == place.client_pid &&
                                wmMode != WM_MIN) {
                                wm_prior = wmMode;
                                wmMode = WM_MIN;
                                comp.SetVisible(&consoleWin, false);
                                press_focus_pid = 0;
                                wm_refocus();
                                shortcutDirty = true;
                            } else if (fc && !fc->minimized) {
                                wm_client_minimize(comp, fc);
                                if (press_focus_pid == fc->place.client_pid)
                                    press_focus_pid = 0;
                                wm_refocus();
                                shortcutDirty = true;
                            }
                        }
                    }
                }
                wmKbdCursor++;
            }
            if (wmKbdSlot >= 0) kbd_reader_setpos(wmKbd, wmKbdSlot, wmKbdCursor);
            wmShortcutDirty = shortcutDirty;
        }

        uint64_t now = rdtsc64();
        /* ---- 临时性能统计: 每 2s 打出循环速率 / 合成耗时 / 光标耗时 ---- */
        {
            ++pf_loops;
            if (pf_last_report == 0) pf_last_report = now;
            if (now - pf_last_report >= tsc_per_ms * 2000u) {
                uint64_t cc, cn, bc, bn, lm;
                comp_perf_take(&cc, &cn, &bc, &bn, &lm);
                const uint64_t el_ms = (now - pf_last_report) / tsc_per_ms;
                char pm[900];
                const long preq   = (long)syscall(32, 4, 0, 0, 0, 0, 0);
                const long pfire  = (long)syscall(32, 5, 0, 0, 0, 0, 0);
                const long pself  = (long)syscall(32, 6, 0, 0, 0, 0, 0);
                const long pipi   = (long)syscall(32, 7, 0, 0, 0, 0, 0);
                const long pcons  = (long)syscall(32, 8, 0, 0, 0, 0, 0);
                const long ptick  = (long)syscall(32, 9, 0, 0, 0, 0, 0);
                const long wcnt   = (long)syscall(32, 10, 0, 0, 0, 0, 0);
                const long wsum   = (long)syscall(32, 11, 0, 0, 0, 0, 0);
                const long wmax   = (long)syscall(32, 12, 0, 0, 0, 0, 0);
                const long icnt   = (long)syscall(32, 13, 0, 0, 0, 0, 0);
                const long isum   = (long)syscall(32, 14, 0, 0, 0, 0, 0);
                const long imax   = (long)syscall(32, 15, 0, 0, 0, 0, 0);
                const unsigned long long wavg_us =
                    (wcnt > 0 && tsc_per_ms)
                        ? (unsigned long long)((uint64_t)wsum / (uint64_t)wcnt) * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long wmax_us =
                    (wmax > 0 && tsc_per_ms)
                        ? (unsigned long long)wmax * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long iavg_us =
                    (icnt > 0 && tsc_per_ms)
                        ? (unsigned long long)((uint64_t)isum / (uint64_t)icnt) * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long imax_us =
                    (imax > 0 && tsc_per_ms)
                        ? (unsigned long long)imax * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long cln =
                    __atomic_load_n(&g_cursor_late_n, __ATOMIC_RELAXED);
                const unsigned long long cls =
                    __atomic_load_n(&g_cursor_late_sum, __ATOMIC_RELAXED);
                const unsigned long long clm =
                    __atomic_load_n(&g_cursor_late_max, __ATOMIC_RELAXED);
                const unsigned long long cavg_us =
                    (cln > 0 && tsc_per_ms)
                        ? (cls / cln) * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long cmax_us =
                    (clm > 0 && tsc_per_ms)
                        ? clm * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long csn =
                    __atomic_load_n(&g_cursor_sleep_n, __ATOMIC_RELAXED);
                const unsigned long long css =
                    __atomic_load_n(&g_cursor_sleep_sum, __ATOMIC_RELAXED);
                const unsigned long long csm =
                    __atomic_load_n(&g_cursor_sleep_max, __ATOMIC_RELAXED);
                const unsigned long long csavg_us =
                    (csn > 0 && tsc_per_ms) ? (css / csn) * 1000ull / tsc_per_ms : 0ull;
                const unsigned long long csmax_us =
                    (csm > 0 && tsc_per_ms) ? csm * 1000ull / tsc_per_ms : 0ull;
                const unsigned long long slow20 =
                    __atomic_load_n(&g_cursor_slow20, __ATOMIC_RELAXED);
                const unsigned long long slow50 =
                    __atomic_load_n(&g_cursor_slow50, __ATOMIC_RELAXED);
                const long tgc = (long)syscall(32, 19, 0, 0, 0, 0, 0);
                const long tgs = (long)syscall(32, 20, 0, 0, 0, 0, 0);
                const long tgm = (long)syscall(32, 21, 0, 0, 0, 0, 0);
                const unsigned long long tgavg_us =
                    (tgc > 0) ? (unsigned long long)(tgs / tgc) : 0ull;
                const unsigned long long tgmax_us =
                    (tgm > 0) ? (unsigned long long)tgm : 0ull;
                const long ssc = (long)syscall(32, 23, 0, 0, 0, 0, 0);
                unsigned long long sched_ctx = 0, sched_steal = 0, sched_steal_att = 0;
                unsigned long long sched_push = 0, sched_push_att = 0;
                unsigned long long runq[4] = {0, 0, 0, 0};
                for (int sc = 0; sc < 4; sc++) {
                    long sv = (long)syscall(32, 28, sc, 0, 0, 0, 0);
                    if (sv > 0) sched_ctx += (unsigned long long)sv;
                    sv = (long)syscall(32, 29, sc, 0, 0, 0, 0);
                    if (sv > 0) {
                        sched_steal += (unsigned long long)((unsigned long)sv >> 32);
                        sched_steal_att += (unsigned long long)((unsigned long)sv & 0xFFFFFFFFu);
                    }
                    sv = (long)syscall(32, 30, sc, 0, 0, 0, 0);
                    if (sv > 0) {
                        sched_push += (unsigned long long)((unsigned long)sv >> 32);
                        sched_push_att += (unsigned long long)((unsigned long)sv & 0xFFFFFFFFu);
                    }
                    sv = (long)syscall(32, 31, sc, 0, 0, 0, 0);
                    if (sv > 0) runq[sc] = (unsigned long long)((unsigned long)sv >> 32);
                }
                int pn = snprintf(pm, sizeof(pm),
                    "[perf] loops=%llu/s comp=%llu avg_us=%llu | cur=%llu avg_us=%llu lockfail=%llu preempt=%ld/%ld/%ld/%ld/%ld/%ld wake=%llu/%llu ipi=%llu/%llu cursor=%llu/%llu csleep=%llu/%llu slow=%llu/%llu tgap=%llu/%llu sslow=%ld sched=%llu/%llu:%llu/%llu:%llu runq=%llu,%llu,%llu,%llu\n",
                    (unsigned long long)(el_ms ? pf_loops * 1000ull / el_ms : 0),
                    (unsigned long long)cn,
                    (unsigned long long)(cn ? (cc * 1000ull / tsc_per_ms) / cn : 0),
                    (unsigned long long)bn,
                    (unsigned long long)(bn ? (bc * 1000ull / tsc_per_ms) / bn : 0),
                    (unsigned long long)lm, preq, pfire, pself, pipi, pcons, ptick,
                    wavg_us, wmax_us, iavg_us, imax_us, cavg_us, cmax_us,
                    csavg_us, csmax_us, slow20, slow50, tgavg_us, tgmax_us, ssc,
                    sched_ctx, sched_steal, sched_steal_att,
                    sched_push, sched_push_att,
                    runq[0], runq[1], runq[2], runq[3]);
                if (pn > 0) syscall(SYS_DBGSOUT, (uint64_t)pm, (uint64_t)pn, 0, 0, 0, 0);
                pf_loops = 0;
                pf_last_report = now;
            }
        }
        bool moved = (mx != prev_x || my != prev_y);
        /* 损伤行带 (本轮的局部合成区域, 半开区间 [dmg_y0, dmg_y1))。
           哨兵是 INF/-INF 表示"本轮还没有人申报损伤" —— 以前这里是 0,0,
           于是第一个申报者 (wm_clients_poll_output) 的 `top < *py0` 永远
           不成立, 带只能从屏幕顶端长出来, 局部合成因此比整屏还贵。所有
           申报点一律按 min/max 并入, 不再直接覆盖。 */
        int32_t dmg_y0 = 0x7FFFFFFF, dmg_y1 = -1;


        /* ------------------------------------------------------------------
           输入优先 (响应速度的核心): 鼠标位置一有新值就**立刻**贴上光标,
           这一步只是重贴 16x16 方块, 亚毫秒级。

           然后把"重活" (窗口交互、客户端轮询、整屏合成) 限速到 ~30Hz:
           实测重活一段要 10~33ms (合成 10~19ms + 交互/轮询 ~17ms), 如果每轮
           都跑, 鼠标采样就被拖到 30~260ms 一次 —— 手感就是"指针跟不上手"。
           限速后输入链路每轮都走, 采样间隔只取决于空转让出, 通常 1~3ms。
           ------------------------------------------------------------------ */
        /* ---- 鼠标投递给客户端 (P1) --------------------------------------
           **必须放在重活限速之前**: 主线程每轮都读一次鼠标共享页, 如果把
           这段放进 30Hz 重活循环, 两次点击之间的 press/release 可能落在
           同一个 33ms 采样窗口内被合并 —— 双击的第二个按下沿就丢了
           (实测 M2 门禁 2/6 假失败)。这里只在位置/按键**变化**时才写
           协议页, 每轮只是几次整数比较, 开销可忽略。
           坐标由 wm_client_push_mouse() 换算成 content-local; 客户端轮询
           协议页 [16] mouse_seq 取事件。不广播: 其它窗口收不到不属于自己的点击。 */
        {
            static int32_t  lastMx = -1, lastMy = -1;
            static uint32_t lastBtn = 0xFFFFFFFFu;
            static uint64_t lastMlog = 0;
            const uint32_t btn = (uint32_t)((ml ? 1u : 0u) | (mr ? 2u : 0u));
            WmClient* mc = wm_client_hit(mx, my);
            if (!mc) {
                lastMx = -1; lastMy = -1; lastBtn = 0xFFFFFFFFu;
            } else if (mx != lastMx || my != lastMy || btn != lastBtn) {
                const bool btnEdge = (btn != lastBtn);
                lastMx = mx; lastMy = my; lastBtn = btn;
                if (wm_client_push_mouse(mc, mx, my, btn)) {
                    /* 串口打点: 按键沿必打 (门禁用), 纯移动最多 2 Hz, 免得刷屏。 */
                    if (btnEdge || now - lastMlog >= tsc_per_ms * 500u) {
                        char mm[112];
                        int mn = snprintf(mm, sizeof(mm),
                                          "[wm] mouse->client pid=%llu x=%d y=%d btn=%u\n",
                                          (unsigned long long)mc->place.client_pid,
                                          (int)(mx - mc->bodyX),
                                          (int)(my - mc->bodyY - (int32_t)SKYWIN_TITLE_H),
                                          (unsigned)btn);
                        if (mn > 0)
                            syscall(SYS_DBGSOUT, (uint64_t)mm, (uint64_t)mn, 0, 0, 0, 0);
                        lastMlog = now;
                    }
                }
            }
        }

        /* 光标由 CursorThreadEntry 独立线程贴图 (见上面的说明), 主线程不再做,
           这样即使本轮重活跑了几十毫秒, 指针也是跟手的。
           重活限速放在鼠标投递**之后**: 输入事件已经先被采走, 不会被合并。 */
        {
            static uint64_t last_heavy;
            static uint64_t last_frame_compose = 0;
            /* 输入即上屏: 任意客户端刚提交新帧 (OUT_SEQ 变化) 时本轮
               跳过 30Hz 限速直接走完合成, 打完字不必等下一轮重活。
               16ms 冷却把连续渲染客户端 (DOOM) 的新帧合成为 ~60Hz 上限,
               避免重活占满 CPU 又把鼠标采样拖涩。 */
            bool clientFrame = wm_clients_new_frame() != 0;
            if (place.proto) {
                uint64_t cs = *(volatile uint64_t*)(place.proto +
                                                    SKYWIN_PROTO_OUT_SEQ * 8u);
                if (cs != last_client_seq) clientFrame = true;
            }
            if (clientFrame &&
                now - last_frame_compose < 16ull * (uint64_t)tsc_per_ms)
                clientFrame = false;
            if (last_heavy && now - last_heavy < scene_gap && !clientFrame) {
                /* 让出 CPU 等下一轮重活窗口。
                   注意: 这里**不能**换成 SYSCALL_SLEEP_MS —— QEMU 实测该
                   内核的 Sleep 对 1~2ms 的短睡眠不会按时唤醒, 桌面主循环
                   会整体睡死 (loops 归零, DOOM 停在某一帧), 且因线程处于
                   睡眠态不触发 STALL WATCHDOG, 极难定位。
                   yield 虽然空转, 但绝不会丢唤醒。 */
                sys_yield();
                continue;
            }
            if (clientFrame) last_frame_compose = now;
            last_heavy = now;
        }

        /* ---- 开始菜单 hover 高亮 (鼠标可用性) ----------------------------
           菜单打开时, 指针停在哪个条目上就把选中项移过去 —— 键盘 Up/Down
           仍然可用, 两者共用 g_startSel。 */
        if (g_startOpen && !g_startAbout && ml == 0) {
            const int hover = start_item_at(mx, my, scrH, (uint32_t)barH);
            if (hover >= 0 && hover != g_startSel) {
                g_startSel = hover;
                start_menu_repaint();
                wmShortcutDirty = true;
            }
        }


        /* ==================== Window-manager interaction ==================== */
        const bool leftDown = (ml != 0);
        const int32_t th = (int32_t)SKYWIN_TITLE_H;

        /* Current BODY rectangle on screen (the visible rect). */
        int32_t bx, by, bw, bh;
        if (wmMode == WM_MAX) { bx = 0; by = 0; bw = (int32_t)maxW; bh = (int32_t)maxH; }
        else { bx = (int32_t)normX + M; by = (int32_t)normY + M;
               bw = (int32_t)normW;   bh = (int32_t)normH; }

        /* taskbar app-pill hit rectangle (matches wm_draw_taskbar layout) */
        const int32_t tbY0 = fb_height - (int32_t)barH + 7;
        const int32_t tbH  = (int32_t)barH - 14;
        auto inBox = [&](int32_t x0, int32_t y0, int32_t ww, int32_t hh) {
            return mx >= x0 && mx < x0 + ww && my >= y0 && my < y0 + hh;
        };
        /* ---- cursor shape: resize glyphs over (or dragging) an edge band -- */
        {
            uint32_t want = SKY_CURSOR_ARROW;
            if (clientResizing && rzClient)
                want = cursor_shape_for(rzClient->rzDir);
            else if (resizing)
                want = cursor_shape_for(rzDir);
            else if (!leftDown) {
                uint8_t d = 0;
                if (wm_client_edge_at(mx, my, &d) && d) {
                    want = cursor_shape_for(d);
                } else if (wmMode == WM_NORMAL && consoleLayer) {
                    const int32_t OUT = 4, RB = (int32_t)SKYWIN_RESIZE_BORDER;
                    bool spanX = mx >= bx - OUT && mx < bx + bw + OUT;
                    bool spanY = my >= by - OUT && my < by + bh + OUT;
                    uint8_t cd = 0;
                    if (spanY && (mx - bx) >= -OUT && (mx - bx) < RB)      cd |= 1;
                    if (spanY && (bx + bw - 1 - mx) >= -OUT &&
                                 (bx + bw - 1 - mx) < RB)                  cd |= 2;
                    if (spanX && (my - by) >= -OUT && (my - by) < RB)      cd |= 4;
                    if (spanX && (by + bh - 1 - my) >= -OUT &&
                                 (by + bh - 1 - my) < RB)                  cd |= 8;
                    if (cd) want = cursor_shape_for(cd);
                }
            }
            comp.SetCursorShape(want);
        }

        bool wmDirty = wmShortcutDirty;
        wmShortcutDirty = false;

        if (leftDown && !prevLeft) {                 /* press edge: classify  */
            pressHit = 0; rzDir = 0;

            /* 开始按钮 / 开始菜单优先于一切窗口命中测试：菜单是最高 z 的
               overlay，点菜单外部只用于关闭，不穿透到下层窗口。 */
            bool startClaim = false;
            if (start_btn_hit(mx, my, scrH, (uint32_t)barH)) {
                pressHit = 10;                   /* release 时 toggle */
                startClaim = true;
            } else if (g_startOpen) {
                int32_t sx = 0, sy = 0;
                start_menu_geom(scrH, (uint32_t)barH, &sx, &sy);
                if (mx >= sx && mx < sx + (int32_t)SKY_START_MENU_W &&
                    my >= sy && my < sy + (int32_t)SKY_START_MENU_H) {
                    pressHit = 9;
                    g_startPressIdx = start_item_at(mx, my, scrH,
                                                    (uint32_t)barH);
                } else {
                    start_menu_close();
                    pressHit = 8;                /* 吞掉本次点击 */
                    wmDirty = true;
                }
                startClaim = true;
            }

            /* ---- topmost-window hit test --------------------------------
               Every window (console + generic clients) sits on its own
               auto-created layer, so stacking order == layer z. Whichever
               covering window has the HIGHEST z owns the press; a press on
               the visible top window is never stolen from underneath. */
            WmClient* cTop = wm_client_hit(mx, my);

            /* Console grab region = body plus a few px outside (the resize
               band below reaches over the shadow, corners included). */
            const int32_t OUT = 4;
            bool inConsole = (wmMode == WM_NORMAL || wmMode == WM_MAX) &&
                             consoleLayer != nullptr &&
                             mx >= bx - OUT && mx < bx + bw + OUT &&
                             my >= by - OUT && my < by + bh + OUT;
            bool consoleTop = inConsole &&
                              (!cTop || consoleLayer->z >= cTop->layer->z);

            if (!startClaim && consoleTop) {
                /* Win11 click-to-front: a press anywhere on the body (caption,
                   border band or content) raises it above every other window. */
                comp.RaiseWindow(&consoleWin);

                int32_t minL   = bx + bw - 3 * (int32_t)SKYWIN_BTN_W;
                int32_t maxL   = bx + bw - 2 * (int32_t)SKYWIN_BTN_W;
                int32_t closeL = bx + bw - 1 * (int32_t)SKYWIN_BTN_W;
                if      (inBox(closeL, by, (int32_t)SKYWIN_BTN_W, th)) pressHit = 4;
                else if (inBox(maxL,   by, (int32_t)SKYWIN_BTN_W, th)) pressHit = 3;
                else if (inBox(minL,   by, (int32_t)SKYWIN_BTN_W, th)) pressHit = 2;
                else if (wmMode == WM_NORMAL) {
                    /* edge/corner resize band takes precedence over caption  */
                    int32_t dL = mx - bx, dR = bx + bw - 1 - mx;
                    int32_t dT = my - by, dB = by + bh - 1 - my;
                    const int32_t RB = (int32_t)SKYWIN_RESIZE_BORDER;
                    bool spanX = mx >= bx - OUT && mx < bx + bw + OUT;
                    bool spanY = my >= by - OUT && my < by + bh + OUT;
                    bool onL = spanY && dL >= -OUT && dL < RB;
                    bool onR = spanY && dR >= -OUT && dR < RB;
                    bool onT = spanX && dT >= -OUT && dT < RB;
                    bool onB = spanX && dB >= -OUT && dB < RB;
                    if (onL || onR || onT || onB) {
                        rzDir = (uint8_t)((onL?1:0)|(onR?2:0)|(onT?4:0)|(onB?8:0));
                        pressHit = 6;
                        resizing = true;
                        rsX = (int32_t)normX; rsY = (int32_t)normY;
                        rsW = (int32_t)normW; rsH = (int32_t)normH;
                        rsMX = mx; rsMY = my;
                        last_chrome = 0;         /* repaint immediately   */
                    } else if (inBox(bx, by, bw, th)) {
                        pressHit = 1;            /* caption empty area    */
                        /* 点中 Console 标题栏: 抬到所有客户端之上并抢焦点 */
                        press_focus_pid = place.client_pid;
                        comp.RaiseWindow(&consoleWin);
                        dragging = true;
                        grabDX = mx - (int32_t)normX;
                        grabDY = my - (int32_t)normY;
                    }
                }
                /* Plain content press only raised the window; claim it so it
                   cannot fall through to the taskbar. */
                if (pressHit == 0 && mx >= bx && mx < bx + bw &&
                                        my >= by && my < by + bh)
                    pressHit = 8;
                /* 按下（caption/内容/按钮/缩放带任一处）= 立即置顶 + 抢键盘焦点，
                   不再等下一帧 wm_refocus。 */
                wm_focus_immediate(place.client_pid);
            } else if (!startClaim && cTop) {
                /* Generic client press: raise + arm close/drag — all client
                   interaction lives in wm_client.cpp (the old notepad
                   special cases pressHit 7 / 9 used to be inline here).
                   The edge/corner resize band wins over the caption, exactly
                   like the console window. */
                uint8_t dir = 0;
                WmClient* rz = wm_client_edge_at(mx, my, &dir);
                if (rz && dir) {
                    wm_client_resize_begin(rz, mx, my, dir);
                    clientResizing = true;
                    rzClient = rz;
                    /* 按在缩放带也是"按下该窗口": 置顶 + 立即抢焦点。 */
                    comp.RaiseWindow(&rz->win);
                    wm_focus_immediate(rz->place.client_pid);
                } else {
                    wm_client_press(comp, cTop, mx, my);
                    /* 按下客户端窗口 = 切到它: 置顶 + 立即接管键盘。
                       不这样做的话键盘只按 z 序走, 点哪个窗口都换不了焦点。 */
                    if (cTop) {
                        comp.RaiseWindow(&cTop->win);
                        wm_focus_immediate(cTop->place.client_pid);
                    }
                }
            }

            if (pressHit == 0 && !wm_client_pressed() && my >= tbY0 &&
                my < tbY0 + tbH) {
        /* Hit whichever taskbar pill (console + generic clients) is
                   under the pointer; record its window id for the release. */
                TBRect tr[12];
                int nt = tb_layout(tr, 12, wmMode == WM_CLOSED, wmMode == WM_MIN,
                                   console_font(),
                                   (int32_t)scrW - TB_LEFT_MARGIN - SKY_TRAY_RESERVE);
                for (int i = 0; i < nt; i++)
                    if (mx >= tr[i].x && mx < tr[i].x + tr[i].w) {
                        pressHit = 5; tbPressId = tr[i].id; break;
                    }
            }
        }

        if (leftDown && dragging && wmMode == WM_NORMAL) {       /* caption move */
            int32_t nx = mx - grabDX, ny = my - grabDY;
            const int32_t xLo = -((int32_t)normW + 2 * M - 120);
            const int32_t xHi = fb_width  - 120;
            const int32_t yLo = -M;
            const int32_t yHi = fb_height - (int32_t)barH - th - M;
            if (nx < xLo) { nx = xLo; }
            if (nx > xHi) { nx = xHi; }
            if (ny < yLo) { ny = yLo; }
            if (ny > yHi) { ny = yHi; }
            normX = (uint32_t)nx; normY = (uint32_t)ny;
            comp.MoveWindow(&consoleWin, normX, normY);
        }

        /* Generic client caption drags — one shared path for every spawned
           app (replaces the notepad-only noteDrag block). */
        if (leftDown)
            wm_client_drag_all(comp, mx, my, fb_width, fb_height, (int32_t)barH);

        /* Generic-client edge/corner resize (same 8 directions as the
           console). Rate-limited by the caller's compose cadence. */
        if (leftDown && clientResizing && rzClient) {
            bool dirty = false;
            wm_client_resize_drag(rzClient, mx, my, fb_width, fb_height,
                                  (int32_t)barH, &dirty);
            if (dirty) { comp.Compose(); last_scene = now; }
        }

        if (leftDown && resizing && wmMode == WM_NORMAL) {      /* edge resize */
            int32_t dx = mx - rsMX, dy = my - rsMY;
            int32_t nw = rsW, nh = rsH, nx = rsX, ny = rsY;
            if (rzDir & 2) nw = rsW + dx;                       /* right      */
            if (rzDir & 8) nh = rsH + dy;                       /* bottom     */
            if (rzDir & 1) { nw = rsW - dx; nx = rsX + dx; }    /* left       */
            if (rzDir & 4) { nh = rsH - dy; ny = rsY + dy; }    /* top        */
            const int32_t minW = (int32_t)SKYWIN_MIN_W, minH = (int32_t)SKYWIN_MIN_H;
            if (nw < minW) { if (rzDir & 1) nx -= (minW - nw); nw = minW; }
            if (nh < minH) { if (rzDir & 4) ny -= (minH - nh); nh = minH; }
            if (nw > (int32_t)maxW) nw = (int32_t)maxW;
            if (nh > (int32_t)maxH) nh = (int32_t)maxH;
            if (nx < -M) { nw += (nx + M); nx = -M; if (nw < minW) nw = minW; }
            if (ny < -M) { nh += (ny + M); ny = -M; if (nh < minH) nh = minH; }

            normX = (uint32_t)nx; normY = (uint32_t)ny;
            normW = (uint32_t)nw; normH = (uint32_t)nh;
            if (!rzSurf)
                rzSurf = (uint32_t*)malloc((size_t)rzPitch * rzCapRows * sizeof(uint32_t));
            /* Repaint at a bounded rate; the pointer overlay still runs at
               its own 60 Hz, so the hand never stutters between resizes. */
            if (rzSurf && place.desk_surf &&
                (now - last_chrome >= chrome_gap || last_chrome == 0)) {
                wm_paint_chrome_live(rzSurf, rzPitch, nw, nh,
                                     (const uint32_t*)place.desk_surf);
                wm_apply_normal(&consoleWin, &place, normX, normY, normW, normH,
                                rzSurf, rzPitch);
                last_chrome = now;
                comp.Compose();
                last_scene = now;
            }
        }

        if (!leftDown && prevLeft) {                 /* release edge: action  */
            bool fire = false;
            if (pressHit == 10) {
                /* 开始按钮：释放仍在同一按钮上才 toggle。 */
                fire = start_btn_hit(mx, my, scrH, (uint32_t)barH);
            } else if (pressHit == 9) {
                /* 菜单项：按下与释放必须落在同一项上，避免拖动误启动应用。 */
                const int idx = start_item_at(mx, my, scrH, (uint32_t)barH);
                fire = (idx >= 0 && idx == g_startPressIdx);
            } else if (pressHit >= 2 && pressHit <= 4 &&
                (wmMode == WM_NORMAL || wmMode == WM_MAX)) {
                int32_t lx = bx + bw - (5 - pressHit) * (int32_t)SKYWIN_BTN_W;
                fire = inBox(lx, by, (int32_t)SKYWIN_BTN_W, th);
            } else if (pressHit == 5) {
                /* fire only if the release stays inside the same pill. */
                TBRect tr[12];
                int nt = tb_layout(tr, 12, wmMode == WM_CLOSED, wmMode == WM_MIN,
                                   console_font(),
                                   (int32_t)scrW - TB_LEFT_MARGIN - SKY_TRAY_RESERVE);
                for (int i = 0; i < nt; i++)
                    if (tr[i].id == tbPressId && mx >= tr[i].x &&
                        mx < tr[i].x + tr[i].w && my >= tbY0 && my < tbY0 + tbH)
                        fire = true;
            }

            /* Generic-client release (old pressHit 7/9): fire an armed close
               button only if the release is still inside it; every armed
               client drag ends here as well. Runs between Compose() frames,
               so the unregister/kill inside is worker-park safe. */
            bool relDirty = false;
            wm_client_release(comp, mx, my, fb_width, fb_height,
                              (int32_t)barH, &relDirty);
            if (relDirty) wmDirty = true;
            /* 客户端 close/minimize 之后: 若显式焦点窗口已不可见(被关/被最小化),
               立即转移焦点到最高可见窗口, 不等下一轮 wm_refocus。 */
            if (press_focus_pid != 0 && !wm_pid_focusable(press_focus_pid)) {
                press_focus_pid = 0;
                wm_refocus();
            }

            /* Finish a generic-client resize: repaint the real chrome once at
               the release geometry (the drag only showed a flat preview). */
            if (clientResizing && rzClient) {
                bool dirty = false;
                wm_client_resize_end(rzClient, fb_width, fb_height,
                                     (int32_t)barH, &dirty);
                if (dirty) wmDirty = true;
            }
            clientResizing = false;
            rzClient = nullptr;

            /* Finish a live resize at the exact release geometry. */
            if (resizing) {
                if (!rzSurf)
                    rzSurf = (uint32_t*)malloc((size_t)rzPitch * rzCapRows * sizeof(uint32_t));
                if (rzSurf && place.desk_surf) {
                    wm_rebuild_resize(rzSurf, rzPitch, (int32_t)normW, (int32_t)normH,
                                      (const uint32_t*)place.desk_surf);
                    wm_apply_normal(&consoleWin, &place, normX, normY, normW, normH,
                                    rzSurf, rzPitch);
                    wmDirty = true;
                }
            }
            dragging = false;
            resizing = false;

            if (fire) {
                WmDateTime fireDT;
                bool haveDT = wm_read_datetime(&fireDT);
                int tbState = (wmMode == WM_MIN) ? 1 : 0;
                if (pressHit == 10) {                       /* Start button      */
                    start_menu_toggle();
                    wmDirty = true;
                } else if (pressHit == 9) {                  /* Start menu item  */
                    start_menu_activate(g_startPressIdx);
                    wmDirty = true;
                } else if (pressHit == 2) {                  /* minimize         */
                    /* 最小化先态: caption 最小化按钮与任务栏 pill 走同一套
                       wm_prior 记录, 恢复时才能回到 MAX/NORMAL。 */
                    if (wmMode == WM_NORMAL || wmMode == WM_MAX)
                        wm_prior = wmMode;
                    wmMode = WM_MIN;
                    comp.SetVisible(&consoleWin, false);
                    if (press_focus_pid == place.client_pid)
                        press_focus_pid = 0;
                    wm_refocus();   /* 焦点立即转移到下一个可见窗口 */
                    wm_draw_taskbar(wallBuf, cleanBar, scrW, scrH, 1, &fireDT, haveDT);
                    wmDirty = true;
                } else if (pressHit == 4) {                 /* close: kill + unregister */
                    wmMode = WM_CLOSED;
                    /* Audit: signal 9 actually terminates the client; signal 0
                       is only a liveness probe and left the button dead. */
                    if (place.client_pid) sys_kill(place.client_pid, 9);
                    comp.UnregisterWindow(&consoleWin);
                    /* 立刻归还桌面 pagemap 里的两张共享页 (surface + 协议页)。
                       后面 child-exit 事件如果又走到这里, wm_console_release
                       是幂等的 (别名已清 0)。 */
                    wm_console_release(&place);
                    consoleLayer = nullptr;   /* auto layer retired with it */
                    if (press_focus_pid == place.client_pid)
                        press_focus_pid = 0;
                    wm_refocus();   /* 焦点立即转移 (console 已关闭) */
                    wm_draw_taskbar(wallBuf, cleanBar, scrW, scrH, 2, &fireDT, haveDT);
                    wmDirty = true;
                } else if (pressHit == 3 && wmMode != WM_MIN &&
                           (ensure_max_surf())) {    /* maximize toggle  */
                    if (wmMode == WM_NORMAL) {
                        wmMode = WM_MAX;
                        wm_apply_max(&consoleWin, maxSurf, maxW, maxH);
                    } else if (wmMode == WM_MAX) {
                        wmMode = WM_NORMAL;
                        wm_apply_normal(&consoleWin, &place, normX, normY,
                                        normW, normH, rzSurf, rzPitch);
                    }
                    wmDirty = true;
                } else if (pressHit == 5) {                 /* taskbar toggle   */
                    if (tbPressId == 0) {
                        /* Console pill:
                           - 最小化 -> 按 wm_prior 还原到 MAX/NORMAL，raise+立即聚焦；
                           - 可见且已是最上层/焦点 -> 切换为最小化（保存先态）并
                             立即转移焦点；
                           - 可见但被压在后面 -> raise + 立即聚焦（不误最小化）。 */
                        if (wmMode == WM_MIN) {
                            /* restore the pre-minimize mode */
                            if (wm_prior == WM_MAX && maxSurf) {
                                wmMode = WM_MAX;
                                wm_apply_max(&consoleWin, maxSurf, maxW, maxH);
                            } else {
                                wmMode = WM_NORMAL;
                                wm_prior = WM_NORMAL;
                                wm_apply_normal(&consoleWin, &place, normX, normY,
                                                normW, normH, rzSurf, rzPitch);
                            }
                            comp.SetVisible(&consoleWin, true);
                            comp.RaiseWindow(&consoleWin);   /* 恢复即置顶 */
                            wm_focus_immediate(place.client_pid);
                            tbState = 0;
                        } else if (wmMode == WM_NORMAL || wmMode == WM_MAX) {
                            if (wm_pid_is_top(place.client_pid)) {
                                /* 已是焦点/最上层: 切换为最小化 (保存先态) */
                                wm_prior = wmMode;   /* 所有最小化路径都保存 */
                                wmMode = WM_MIN;
                                comp.SetVisible(&consoleWin, false);
                                if (press_focus_pid == place.client_pid)
                                    press_focus_pid = 0;
                                wm_refocus();   /* 焦点立即转移 */
                                tbState = 1;
                            } else {
                                /* 可见但在后面: raise + 立即聚焦 */
                                comp.RaiseWindow(&consoleWin);
                                wm_focus_immediate(place.client_pid);
                                tbState = 0;
                            }
                        }
                        wm_draw_taskbar(wallBuf, cleanBar, scrW, scrH, tbState,
                                        &fireDT, haveDT);
                        wmDirty = true;
                    } else if (tbPressId >= 1) {
                        /* Generic-client pill:
                           - 最小化 -> restore(按 pre_minimized_max 还原几何/最大化)
                             + raise + 立即聚焦；
                           - 可见且已是最上层/焦点 -> 最小化 + 立即转移焦点；
                           - 可见但在后面 -> raise + 立即聚焦。 */
                        WmClient* cc = wm_client_by_order(tbPressId - 1);
                        if (cc) {
                            bool dirty2 = false;
                            if (cc->minimized) {
                                wm_client_restore(comp, cc, fb_width, fb_height,
                                                  (int32_t)barH, &dirty2);
                                comp.RaiseWindow(&cc->win);   /* 恢复即置顶 */
                                wm_focus_immediate(cc->place.client_pid);
                            } else if (wm_pid_is_top(cc->place.client_pid)) {
                                wm_client_minimize(comp, cc);
                                if (press_focus_pid == cc->place.client_pid)
                                    press_focus_pid = 0;
                                wm_refocus();   /* 焦点立即转移 */
                            } else {
                                comp.RaiseWindow(&cc->win);
                                wm_focus_immediate(cc->place.client_pid);
                            }
                            if (dirty2) wmDirty = true;
                        }
                        const int cs = (wmMode == WM_CLOSED) ? 2
                                       : ((wmMode == WM_MIN) ? 1 : 0);
                        wm_draw_taskbar(wallBuf, cleanBar, scrW, scrH, cs,
                                        &fireDT, haveDT);
                        wmDirty = true;
                    }
                }
                /* notepad close (old pressHit 9) was handled above inside
                   wm_client_release() — nothing left to do here. */

                /* 卡死修复: 任务栏切换是点击触发的最重栅格化 (圆角 pill +
                   SDF 文本)。本内核的 IRQ 下半部依赖 idle 线程, 而 WM 主
                   循环可长期 RUNNABLE —— 让出一次, 给 PS/2 鼠标/键盘中断
                   处理喘息, 避免慢速/模拟核心上点击后输入看起来冻死。 */
                sys_yield();
            }
            pressHit = 0;
            tbPressId = -1;
        }
        prevLeft = leftDown;

        /* Keep the mirrored presentation surfaces in step with the client.
           只在客户端**真的产出新内容** (OUT_SEQ 变化) 或几何变化时才搬运。
           原实现在每次重活循环里无条件 memcpy 620x~350x4 ≈ 0.9 MB ——
           内容没变时这一遍完全是白搬的, 而重活循环是 30Hz。 */
        {
            static uint64_t last_mirror_seq  = ~0ull;
            static int32_t  last_mirror_w = -1, last_mirror_h = -1;
            static int      last_mirror_mode = -1;
            uint64_t mseq = 0;
            if (place.proto)
                mseq = *(volatile uint64_t*)(place.proto + SKYWIN_PROTO_OUT_SEQ * 8u);
            const int32_t mw = (wmMode == WM_MAX) ? (int32_t)maxW : (int32_t)normW;
            const int32_t mh = (wmMode == WM_MAX) ? (int32_t)maxH : (int32_t)normH;
            /* place.desk_surf 在控制台窗口销毁时会被 wm_console_release()
               清成 0 —— 这里必须判空, 否则下面 memcpy 的源地址是 NULL
               (内核 #PF)。 */
            if (place.desk_surf &&
                (mseq != last_mirror_seq || wmMode != last_mirror_mode ||
                 mw != last_mirror_w || mh != last_mirror_h)) {
                last_mirror_seq  = mseq;
                last_mirror_mode = wmMode;
                last_mirror_w    = mw;
                last_mirror_h    = mh;
                if (wmMode == WM_MAX && maxSurf)
                    wm_mirror_content(maxSurf, (int32_t)maxW, 0,
                                      (int32_t)SKYWIN_TITLE_H,
                                      (int32_t)maxW, (int32_t)maxH,
                                      (const uint32_t*)place.desk_surf);
                else if (wmMode == WM_NORMAL && rzSurf &&
                         (normW != SKYWIN_W || normH != SKYWIN_H))
                    wm_mirror_content(rzSurf, rzPitch, M, M + th,
                                      (int32_t)normW, (int32_t)normH,
                                      (const uint32_t*)place.desk_surf);
            }
        }

        /* 审计卫生: 实际为 2 Hz (clock_gap = 500ms) */
        if (cleanBar && now - last_clock >= clock_gap) {
            last_clock = now;
            WmDateTime ndt;
            if (wm_read_datetime(&ndt)) {
                int tstate = (wmMode == WM_MIN) ? 1 : (wmMode == WM_CLOSED ? 2 : 0);
                wm_draw_taskbar(wallBuf, cleanBar, scrW, scrH, tstate,
                                &ndt, true);
                /* 只有任务栏条带变了 -> 局部合成即可 */
                {
                    const int32_t ty0 = (int32_t)scrH - (int32_t)barH;
                    const int32_t ty1 = (int32_t)scrH;
                    if (ty0 < dmg_y0) dmg_y0 = ty0;
                    if (ty1 > dmg_y1) dmg_y1 = ty1;
                }
                wmDirty = true;
            }
        }

        /* 分配器健康自检 (排查 "日志停在一行中间" 类整机停摆):
           deferred-free 链表一旦被写坏, 加固后的 walker 会累加这个计数。
           非 0 就说明"堆链表损坏"这个 bug 还存在 (只是不再把桌面打死),
           把计数与坏指针打到串口, 便于定位根因。

           动态链接注意: 这里**不能**用 `extern uint64_t g_alloc_...` 直接读 ——
           那两个变量住在 libsky.so 里, 主程序直接引用会生成 R_X86_64_COPY
           重定位 (链接器在主程序 BSS 里再留一份副本), 于是"读的人"和"写的人"
           看到的不是同一块内存, 计数永远是 0。改为通过导出函数取值。 */
        {
            static uint64_t alloc_check_at = 0;
            static uint64_t alloc_reported = 0;
            if (now - alloc_check_at > tsc_per_ms * 2000) {
                alloc_check_at = now;
                uint64_t corrupt = alloc_scb_list_corrupt_count();
                if (corrupt && corrupt != alloc_reported) {
                    alloc_reported = corrupt;
                    char msg[160];
                    int n = snprintf(msg, sizeof(msg),
                                     "[alloc] deferred-free list corrupt: "
                                     "count=%llu bad_ptr=0x%llx\n",
                                     (unsigned long long)corrupt,
                                     (unsigned long long)alloc_scb_list_bad_ptr_value());
                    if (n > 0)
                        syscall(SYS_DBGSOUT, (uint64_t)msg, (uint64_t)n,
                                0, 0, 0, 0);
                }
            }
        }

        /* 子进程退出事件（syscall 31）：每帧有界 drain，收到即回收窗口。
           不再用 500ms kill(pid,0) 轮询；2s 低频 sweep 只兜底 ring 溢出/丢失。 */
        {
            struct ChildExit { int32_t pid; int32_t code; } ev;
            for (int drains = 0; drains < 16; drains++) {
                int64_t r = (int64_t)syscall(SYSCALL_CHILD_EVENT,
                                             (uint64_t)&ev, 0, 0, 0, 0, 0);
                if (r <= 0) break;
                char cm[96];
                int cn = snprintf(cm, sizeof(cm),
                                  "[wm] child pid=%d code=%d\n",
                                  (int)ev.pid, (int)ev.code);
                if (cn > 0)
                    syscall(SYS_DBGSOUT, (uint64_t)cm, (uint64_t)cn, 0, 0, 0, 0);

                if (!wm_client_reap_pid(comp, ev.pid, &wmDirty)) {
                    if (place.client_pid &&
                        (int32_t)place.client_pid == ev.pid) {
                    comp.UnregisterWindow(&consoleWin);
                        wm_console_release(&place);   /* 归还两张共享页 */
                        place.client_pid = 0;
                        consoleLayer = nullptr;  /* auto layer retired */
                        wmDirty = true;
                    }
                }
                /* 退出窗口若正好是键盘焦点，立即把焦点交给下一个可见窗口。 */
                wm_refocus();
            }
            static uint64_t dead_check_at = 0;
            if (now - dead_check_at > tsc_per_ms * 2000) {
                dead_check_at = now;
                int64_t rConsole = place.client_pid ? sys_kill(place.client_pid, 0) : 1;
                if (place.client_pid && rConsole < 0) {
                    comp.UnregisterWindow(&consoleWin);
                    wm_console_release(&place);
                    place.client_pid = 0;
                    consoleLayer = nullptr;
                    wmDirty = true;
                }
                wm_clients_sweep(comp, &wmDirty);  /* 兜底：事件丢失/溢出 */
            }
        }

        /* 客户端输出立即标记 dirty —— 监视协议页 OUT_SEQ,
           任何新字符触发重合成 (不再依赖 2Hz 时钟, 迟到输出秒上屏);
           任务栏时钟的 2Hz 重合成仍作为空闲兜底 */
        /* 轮询之前 wmDirty 是否已经为真: 为真说明本轮有**结构性**变化
           (点击/窗口增删移动缩放/模式切换), 必须整屏合成; 否则才可以只重绘
           轮询给出的损伤行带。 */
        const bool dirty_pre_polls = wmDirty;

        if (place.proto) {
            uint64_t seq = *(volatile uint64_t *)(place.proto +
                                                  SKYWIN_PROTO_OUT_SEQ * 8u);
            if (seq != last_client_seq) {
                last_client_seq = seq;
                wmDirty = true;
                const int32_t cy0 = (int32_t)consoleWin.PosY - 8;
                const int32_t cy1 = (int32_t)(consoleWin.PosY + consoleWin.SizeY) + 8;
                if (cy0 < dmg_y0) dmg_y0 = cy0;
                if (cy1 > dmg_y1) dmg_y1 = cy1;
            }
        }

        /* Same frame ping for the generic (non-console) clients: DOOM bumps
           OUT_SEQ once per rendered frame, so a continuous-render client is
           recomposed at its own pace instead of the 2 Hz idle fallback. */
        wm_clients_poll_output(&wmDirty, &dmg_y0, &dmg_y1);

        /* ---- client -> WM command mailbox (Settings / Installer) ----------
           Settings 选择 /mp/theme_*.lua 后发 SKYWIN_CMD_LOAD_LUA；这里直接
           重跑 Lua（壁纸 framebuffer + 运行期窗口样式都被脚本更新），然后
           刷新任务栏、重绘所有窗口 chrome 并整屏合成。 */
        {
            WmClient* cmdClient = nullptr;
            uint64_t cmd = 0u;
            char cmdArg[64];
            while (wm_client_poll_command(&cmdClient, &cmd, cmdArg, sizeof(cmdArg))) {
                char log[224];
                if (cmd == SKYWIN_CMD_LOAD_LUA || cmd == SKYWIN_CMD_RELOAD_DESKTOP) {
                    const char* path = (cmd == SKYWIN_CMD_LOAD_LUA)
                                           ? cmdArg : "/mp/desktop.lua";
                    int rc = (cmd == SKYWIN_CMD_LOAD_LUA)
                                 ? SkyLuaLoadConfigFile(path)
                                 : SkyLuaReloadDesktop();
                    int n = snprintf(log, sizeof(log),
                                     "[desktop] theme: load path=%s rc=%d radius=%u\n",
                                     path, rc, (unsigned)g_sky_style.win_radius);
                    if (n > 0)
                        syscall(SYS_DBGSOUT, (uint64_t)log, (uint64_t)n, 0, 0, 0, 0);

                    /* 壁纸/样式已更新：任务栏 acrylic 条带重新取壁纸像素，
                       并重绘所有窗口 chrome（内容区像素保存/恢复）。 */
                    if (cleanBar) {
                        memcpy(cleanBar,
                               wallBuf + (uint64_t)(scrH - barH) * scrW,
                               (size_t)scrW * barH * sizeof(uint32_t));
                        WmDateTime thDT;
                        bool thHave = wm_read_datetime(&thDT);
                        wm_draw_taskbar(wallBuf, cleanBar, scrW, scrH, 0,
                                        &thDT, thHave);
                    }
                    repaint_console_chrome();
                    const int nc = wm_client_count();
                    for (int ci = 0; ci < nc; ci++) {
                        WmClient* wc = wm_client_by_order(ci);
                        if (wc) wm_client_repaint_chrome(wc, &wmDirty);
                    }
                    /* 壁纸内容是在原缓冲里就地改写的（指针不变），必须显式
                       要求整屏重组，否则增量合成会继续显示旧的壁纸行。 */
                    comp.ForceFullCompose();
                    wmDirty = true;
                    /* 局部合成路径也一并封死: 把损伤带铺满整屏, 后面的
                       bandH 判据自然退回 Compose()。 */
                    dmg_y0 = 0;
                    dmg_y1 = (int32_t)fb_height;
                } else if (cmd == SKYWIN_CMD_SPAWN_INSTALLER) {
                    /* 打开 Installer: 已存在则 restore/raise/聚焦, 不存在则 spawn
                       后立即置顶+聚焦 (命令发起后焦点应落在新窗口上)。 */
                    WmClient* inst = wm_client_find_title("Installer");
                    if (!inst) {
                        inst = wm_client_spawn(comp, &fb, "/mp/installer.elf",
                                               "Installer", 560u, 380u,
                                               0xFF14141Au, 70u, 60u);
                    }
                    if (inst) {
                        if (inst->minimized) {
                            bool d = false;
                            wm_client_restore(comp, inst, fb_width, fb_height,
                                              (int32_t)barH, &d);
                        }
                        comp.RaiseWindow(&inst->win);
                        wm_focus_immediate(inst->place.client_pid);
                        wmDirty = true;
                        /* 新窗口出现 = 结构变化, 必须整屏 (局部带会漏掉它) */
                        dmg_y0 = 0;
                        dmg_y1 = (int32_t)fb_height;
                    }
                }
            }
        }

        wm_refocus();   /* keyboard focus tracks the topmost visible window */

        /* 重活段期间到达的新帧必须在这里再查一次。
           循环开头那次 clientFrame 探测发生在窗口交互/上一次合成**之前**;
           键盘若在那几十毫秒里到达, 那次探测已经过期, 不补这一查这一帧就
           得等下一轮 (最坏被 scene_gap 再拦 33 ms)。wm_clients_new_frame()
           是只读探测 (不动 last_seq), 重复调用安全。 */
        if (wm_clients_new_frame() != 0) wmDirty = true;

        /* 合成: 能局部就局部, 不能才整屏。
           整屏 Compose() 有 allow_skip 快路 (静态背景行整行跳过), 所以它
           并不真的搬 4 MB; ComposeRows 没有快路, 逐行都要遍历层。判据因此
           是"损伤带比整屏有内容的行数更窄": 打字的 17 行稳赢, 半屏以上的
           损伤带退回整屏。
           dirty_pre_polls 为真 = 交互段里发生过结构性变化 (拖动/缩放/菜单/
           增删窗口), 必须整屏; 只有"纯客户端内容更新"才允许走行带。 */
        wmForceFullCompose = false;
        if (wmDirty) {
            const int32_t bandH = dmg_y1 - dmg_y0;
            const bool local = (!dirty_pre_polls && bandH > 0 &&
                                bandH <= (int32_t)fb_height / 2);
            /* 合成耗时打点: 每 256 次汇总一行到串口。
               local=1 是"只重画损伤行带", local=0 是整屏 Compose。
               这两列直接回答"局部合成到底省了多少" —— 不用猜。 */
            const uint64_t tc0 = rdtsc64();
            if (local) comp.ComposeRows(dmg_y0, dmg_y1);
            else       comp.Compose();
            static uint64_t cAcc = 0, cN = 0, cLocalN = 0;
            cAcc += rdtsc64() - tc0;
            cN++;
            if (local) cLocalN++;
            if (cN >= 256) {
                char cl[128];
                const int cn = snprintf(
                    cl, sizeof(cl),
                    "[desktop] compose n=%llu local=%llu avg=%llums rows=%d\n",
                    (unsigned long long)cN, (unsigned long long)cLocalN,
                    (unsigned long long)(cAcc / cN / tsc_per_ms),
                    (int)(local ? bandH : 0));
                if (cn > 0)
                    syscall(SYS_DBGSOUT, (uint64_t)cl, (uint64_t)cn, 0, 0, 0, 0);
                cAcc = 0; cN = 0; cLocalN = 0;
            }
            last_scene = rdtsc64();
        }

        if (moved) {
            prev_x = mx;
            prev_y = my;
            /* 只有**几何变化** (拖动/缩放) 才需要强制重组 (光标已在上方贴好)。 */
            if (dragging || resizing || wm_client_any_drag()) {
                comp.Compose();
                last_scene = now;
            }
        } else {
            /* 指针静止: 不重绘 (场景变化有 wmDirty 路径), 让出 CPU。
               同上一处: 不可用 SYSCALL_SLEEP_MS (会睡死且不触发 STALL)。 */
            sys_yield();
        }

    }
    syscall(9, 0, 0, 0, 0, 0, 0);
    return 0;
}