//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT

// winstyle.h — shared geometry/protocol for the userspace console window.

// The console is a FIXED-SIZE, centered, modern (Win11/Fluent style) window:
// one cool-dark rounded surface (anti-aliased corner radius), a flat caption
// with a close cross, a near-black terminal paper, and a soft drop shadow.

// The ARGB window SURFACE is deliberately larger than the visible body: a
// symmetric SKYWIN_SHADOW margin around the body holds the soft shadow and the
// corner anti-aliasing, so rounded corners and shadow correctly composite
// over the wallpaper (per-pixel alpha). The body itself lives at
// (SKYWIN_SHADOW, SKYWIN_SHADOW) inside the tightly-packed surface, whose
// scanline pitch equals SKYWIN_SURF_W.

// Both desktop/TLoad (which allocates + shares the surface AND paints the
// window decoration) and the hw2 client (which only runs printf into the
// content area) include this header, so the geometry can never drift between
// the two sides.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- visual window body: the rounded rectangle the user sees ----------- */
#define SKYWIN_W          620u   /* body width  (px)                        */
#define SKYWIN_H          400u   /* body height                             */
#define SKYWIN_RADIUS      8u   /* Win11-style corner radius               */
#define SKYWIN_TITLE_H    32u   /* modern caption/title-bar height         */
#define SKYWIN_CAPBTN_W   46u   /* width of EACH caption button (min/max/x) */
#define SKYWIN_BTN_W      SKYWIN_CAPBTN_W
/* Body-local left x of each RIGHT-aligned caption button for a body whose
   width is B (the normal body is SKYWIN_W wide; the maximized surface spans
   the whole work-area width). Right-to-left order matches Win11:
     close    [B-1*BTN, B)
     maximize [B-2*BTN, B-1*BTN)
     minimize [B-3*BTN, B-2*BTN)                                        */
#define SKYWIN_BTN_CLOSE_L(B) ((B) - 1u * SKYWIN_BTN_W)
#define SKYWIN_BTN_MAX_L(B)   ((B) - 2u * SKYWIN_BTN_W)
#define SKYWIN_BTN_MIN_L(B)   ((B) - 3u * SKYWIN_BTN_W)

/* Bottom desktop taskbar height; it hosts the minimized-window restore
   entry on the left and a clock/power tray on the right. A maximized window
   fills the work area ABOVE this bar. */
#define SKYWIN_TASKBAR_H   44u

/* Interactive resize: an invisible hit band this wide around the body edges
   lets the user drag an edge/corner to resize the window (8 directions). The
   client content is a fixed bitmap, so it stays 1:1 crisp in the top-left and
   the body is clamped to these minimums / the work-area maximums. */
#define SKYWIN_RESIZE_BORDER 8u
#define SKYWIN_MIN_W       340u
#define SKYWIN_MIN_H       220u

/* The ARGB surface is larger than the body: a symmetric margin around it    *
 * holds the soft drop shadow and the anti-aliased corner falloff. The body  *
 * starts at (SKYWIN_SHADOW, SKYWIN_SHADOW) inside the tightly-packed surface.*/
#define SKYWIN_SHADOW      26u  /* shadow / anti-alias margin around body   */
#define SKYWIN_SURF_W     (SKYWIN_W + 2u * SKYWIN_SHADOW)
#define SKYWIN_SURF_H     (SKYWIN_H + 2u * SKYWIN_SHADOW)
#define SKYWIN_BODY_X      SKYWIN_SHADOW
#define SKYWIN_BODY_Y      SKYWIN_SHADOW

/* ---- terminal content area, expressed in SURFACE coordinates ----------- */
/* 客户端内容区左右各内缩 1px: body 最外一圈 1px 是 chrome 画的发丝边框
   (SkyPaintChromeSized 里 d > -1 的那一圈)。内容区原本等于整个 body 宽度,
   客户端一填底色就把左右两条边框盖掉 —— 窗口只剩上下边有边框, 两侧是"裸"的。
   内缩后边框四边完整, 客户端只是少 2px 可画宽度 (客户端只读协议页, 不假设
   contentW == bodyW)。 */
#define SKYWIN_CONTENT_INSET 1u
#define SKYWIN_CONTENT_X   (SKYWIN_SHADOW + SKYWIN_CONTENT_INSET)
#define SKYWIN_CONTENT_Y   (SKYWIN_SHADOW + SKYWIN_TITLE_H)
#define SKYWIN_CONTENT_W   (SKYWIN_W - 2u * SKYWIN_CONTENT_INSET)
/* The terminal paper is a plain OPAQUE rectangle, so it stops RADIUS rows
   short of the body's bottom edge: otherwise it would paint over the rounded
   bottom corners and square them off. The WM owns those final rows and rounds
   them; both are the same black, so the join is seamless. */
#define SKYWIN_CONTENT_H   (SKYWIN_H - SKYWIN_TITLE_H - SKYWIN_RADIUS)

/* ---- fixed protocol page (client VA 0x400000), one uint64 per slot ------
 * The desktop fills the geometry slots before launch and polls the handshake
 * slots after launch.
 * [0..4] is EXACTLY what the libc flanterm console reads on first printf:
 *   [0] content-area VA in client     [1] content bytes
 *   [2] content width                [3] content height   [4] pitch
 * The pitch is the SURFACE pitch (SKYWIN_SURF_W), because each content row is
 * a window-body-wide run strided across the wider shadow-bearing surface.
 * [5..7] describe the whole window SURFACE (the desktop WM paints the chrome;
 *        kept for protocol completeness):
 *   [5] whole-surface VA in client   [6] SKYWIN_SURF_W    [7] SKYWIN_SURF_H
 * [8..9] are the client -> WM readiness handshake (written by the client):
 *   [8] CLIENT_READY = SKYWIN_READY_MAGIC once the client has finished its
 *       initial surface setup (console context up, or first self-paint done);
 *   [9] OUT_SEQ, console-only: incremented after every rendered character so
 *       the WM can wait until the initial output burst has gone quiet.
 *       Non-console apps (notepad) leave it at 0; READY alone is sufficient. */
#define SKYWIN_PROTO_CONTENT_VA   0u
#define SKYWIN_PROTO_CONTENT_SZ   1u
#define SKYWIN_PROTO_CONTENT_W    2u
#define SKYWIN_PROTO_CONTENT_H    3u
#define SKYWIN_PROTO_PITCH        4u
#define SKYWIN_PROTO_WHOLE_VA     5u
#define SKYWIN_PROTO_WIN_W        6u
#define SKYWIN_PROTO_WIN_H        7u
#define SKYWIN_PROTO_CLIENT_READY 8u
#define SKYWIN_PROTO_OUT_SEQ      9u

/* [10..15] client -> WM command mailbox (optional; settings/installer use it).
 *   [10] command id (SKYWIN_CMD_*), 0 = none
 *   [11..14] 32-byte argument payload (e.g. NUL-terminated "/mp/...lua" path)
 *   [15] sequence counter; a changed non-zero seq means "one command pending".
 * Commands are consumed by the desktop WM, which then clears the cmd slot. */
#define SKYWIN_PROTO_CMD        10u
#define SKYWIN_PROTO_CMD_ARG0   11u
#define SKYWIN_PROTO_CMD_ARG1   12u
#define SKYWIN_PROTO_CMD_ARG2   13u
#define SKYWIN_PROTO_CMD_ARG3   14u
#define SKYWIN_PROTO_CMD_SEQ    15u

/* [16..20] WM -> client 鼠标投递 (2026-11 新增, 客户端页 4 KiB 有余量)。
 * 方向是 **WM 写 / 客户端读** (与 cmd 邮箱相反): 客户端在自己的事件循环里
 * 轮询 [16] mouse_seq, 发现变化就读 [17..20]。
 *   [16] mouse_seq   WM 每投递一个事件 +1 (客户端据此判断"有新事件")
 *   [17] mouse_x     content-local X (像素, 相对内容区左上角)
 *   [18] mouse_y     content-local Y
 *   [19] buttons     按下位图: bit0 左键, bit1 右键, bit2 中键
 *   [20] wheel       自上次事件以来累积的滚轮档数 (正 = 向下/远离用户)
 * 语义要点:
 *   - 只有指针停在**本客户端内容区**时 WM 才写, 不做全局广播 (否则所有
 *     窗口都会收到不属于自己的点击);
 *   - 一次点击的 press/release 是两个事件 (mouse_seq 各 +1), 客户端不要
 *     假设"一个 seq = 一次点击";
 *   - 客户端只读不写这些槽, WM 不读它们, 不存在双方同时写的竞争。 */
#define SKYWIN_PROTO_MOUSE_SEQ  16u
#define SKYWIN_PROTO_MOUSE_X    17u
#define SKYWIN_PROTO_MOUSE_Y    18u
#define SKYWIN_PROTO_MOUSE_BTN  19u
#define SKYWIN_PROTO_MOUSE_WHEEL 20u

/* [21..23] client -> WM 脏行带 (2026-11 新增, 打字上屏延迟修复)。
 * 方向是 **客户端写 / WM 读**, 消费者是合成器:
 *   [21] dirty_seq  每提交一帧 +1 (release), WM 据此判断"这一帧的带是新的"
 *   [22] dirty_y0   本帧实际改动的**内容坐标**起始行 (含)
 *   [23] dirty_y1   结束行 (不含)
 * 语义要点:
 *   - 只有"我自己窗口里改了几行"的客户端 (notepad 的 render_band) 才写;
 *     不写的客户端三个槽恒为 0, WM 退回整窗行带 —— 老客户端行为不变;
 *   - WM 必须比对 dirty_seq 的**连续性**: 若发现 seq 跳了不止 1 (客户端在两
 *     次合成之间提交过两帧), 单帧的带不再代表全部改动, WM 退回整窗行带。
 *     这条保证"漏一帧也不会留残影";
 *   - 客户端不要假设 WM 已消费: 每次提交都按本帧真实改动重写, 不做累积;
 *   - 与 OUT_SEQ 的关系: 先写 y0/y1, 再 ++dirty_seq, 最后 ++OUT_SEQ。
 *     三个都是 release, WM 读到 OUT_SEQ 变化时带和像素都已就绪。 */
#define SKYWIN_PROTO_DIRTY_SEQ  21u
#define SKYWIN_PROTO_DIRTY_Y0   22u
#define SKYWIN_PROTO_DIRTY_Y1   23u
#define SKYWIN_PROTO_SLOTS      24u
#define SKYWIN_PROTO_PAGE_VA  0x400000UL  /* client fixed .prepad protocol page */

#define SKYWIN_CMD_NONE            0u
#define SKYWIN_CMD_LOAD_LUA        1u  /* arg = /mp/...lua path */
#define SKYWIN_CMD_RELOAD_DESKTOP  2u  /* no arg: reload /mp/desktop.lua */
#define SKYWIN_CMD_SPAWN_INSTALLER 3u  /* no arg: open /mp/installer.elf */
#define SKYWIN_CMD_ARG_BYTES       32u

/* Client-side helper: publish one command into the WM protocol page.
 * `q` is the 16-slot protocol page (client-side page at SKYWIN_PROTO_PAGE_VA). */
static inline void skywin_send_command(volatile uint64_t *q, uint64_t cmd,
                                       const char *arg)
{
    if (!q)
        return;
    uint8_t buf[SKYWIN_CMD_ARG_BYTES];
    for (uint32_t i = 0; i < SKYWIN_CMD_ARG_BYTES; i++)
        buf[i] = 0;
    if (arg) {
        for (uint32_t i = 0; i + 1u < SKYWIN_CMD_ARG_BYTES && arg[i]; i++)
            buf[i] = (uint8_t)arg[i];
    }
    for (uint32_t s = 0; s < (SKYWIN_CMD_ARG_BYTES / 8u); s++) {
        uint64_t v = 0;
        for (uint32_t b = 0; b < 8u; b++)
            v |= (uint64_t)buf[s * 8u + b] << (b * 8u);
        q[SKYWIN_PROTO_CMD_ARG0 + s] = v;
    }
    q[SKYWIN_PROTO_CMD] = cmd;
    __atomic_add_fetch(&q[SKYWIN_PROTO_CMD_SEQ], 1u, __ATOMIC_RELEASE);
}


/* Readiness handshake magic: stored little-endian, so in memory it reads as
   the ASCII word "READY" with 'R' at the lowest byte. */
#define SKYWIN_READY_MAGIC ( \
    (uint64_t)'R'         | ((uint64_t)'E' << 8)  | \
    ((uint64_t)'A' << 16) | ((uint64_t)'D' << 24) | \
    ((uint64_t)'Y' << 32))

/* Bounded readiness wait used by the WM after launch; it replaces the old
 * fixed blind yield count. The WM polls the handshake once per sys_yield():
 *   - up to SKYWIN_STARTUP_WAIT_MAX iterations total (a hard cap, so a client
 *     that never signals can never hang the desktop during boot);
 *   - console clients (OUT_SEQ becomes non-zero) mount once OUT_SEQ has stayed
 *     unchanged for SKYWIN_STARTUP_QUIET consecutive samples (burst landed);
 *   - non-console clients (OUT_SEQ stays 0) mount SKYWIN_READY_SETTLE samples
 *     after CLIENT_READY is observed. */
#define SKYWIN_STARTUP_WAIT_MAX  2000u
#define SKYWIN_STARTUP_QUIET       32u
#define SKYWIN_READY_SETTLE         8u

/* Placement returned by TLoad to the desktop compositor. w/h describe the
   whole ARGB SURFACE (body + shadow margin); x/y is its top-left on scanout. */
typedef struct SkyWinPlacement {
    uint64_t desk_surf;   /* desktop-side alias VA of the whole surface    */
    uint64_t client_pid;  /* spawned console process (hw2) pid, for kill   */
    uint32_t w, h;        /* surface size (SKYWIN_SURF_W x SKYWIN_SURF_H)  */
    uint32_t x, y;        /* top-left position on the scanout (centered)   */
    uint64_t proto;       /* desktop-side alias of the client protocol
                             page; WM watches OUT_SEQ here to mark the
                             window dirty on client output */
} SkyWinPlacement;

/* ---- modern dark (Win11/Fluent) palette, 0xAARRGGBB, matches RGB() ------ *
 * One cool-dark rounded surface: a flat caption (no contrast colour bar), a *
 * near-black terminal paper, a 1px luminous hairline rim and a faint caption*
 * /paper separator. The soft drop shadow is emitted per-pixel by the WM      *
 * rasterizer (alpha over the wallpaper), not from a flat colour here.        */
#define SKYRGB_TITLE    0xFF26262Au  /* caption + window face, cool dark grey */
#define SKYRGB_BORDER   0xFF3D3D44u  /* 1px inner hairline on the rounded rim */
#define SKYRGB_SEP      0xFF2E2E33u  /* caption/paper 1px separator          */
#define SKYRGB_PAPER    0xFF000000u  /* terminal paper; matches flanterm bg  */
#define SKYRGB_INK      0xFFECECECu  /* caption glyph, near white            */
#define SKYRGB_CLOSE    0xFFD8D8DEu  /* close cross glyph                    */
#define SKYRGB_TASKBAR  0xFF1C1C20u  /* bottom taskbar strip                 */
#define SKYRGB_TBTN_IDLE 0xFF2A2A30u /* taskbar app button, window shown     */
#define SKYRGB_TBTN_ON  0xFF3A3A42u  /* taskbar app button, minimized/active */
#define SKYRGB_ACCENT   0xFF60CDFFu  /* Fluent active/accent indicator       */
#define SKYRGB_TRAY_INK 0xFFE9E9EFu  /* clock text / power glyph, soft white  */
#define SKYRGB_TB_HILITE 0xFF34343Cu /* 1px luminous hairline on bar's top    */
/* Acrylic taskbar: each bar pixel keeps this much of the wallpaper and mixes
   the rest with a cool-dark fill, so the wallpaper glows through (Win11/macOS
   translucency) instead of sitting behind a flat black strip. */
#define SKY_ACRYLIC_BASE  0xFF1B1B21u
#define SKY_ACRYLIC_KEEP  26u       /* 0..255 wallpaper fraction retained     */
/* Wall-clock display zone. QEMU's CMOS RTC defaults to UTC; shift to local
   civil time here (UTC+8, Asia/Shanghai). Change if the RTC is localtime. */
#define SKY_LOCAL_TZ_MIN  (8 * 60)
#define SKY_TRAY_MARGIN   14u       /* right inset of the clock/power tray    */

#ifdef __cplusplus
}
#endif
