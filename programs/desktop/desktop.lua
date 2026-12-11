-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo
-- SPDX-License-Identifier: MIT
-- ============================================================================
-- desktop.lua —— SkylineSystem 桌面主题脚本（由 lib/bin/luajit.so = LuaJIT 2.1 执行）
-- ----------------------------------------------------------------------------
-- 桌面启动早期加载本文件（/mp/desktop.lua）；若不存在则使用内嵌兜底脚本。
--
-- 预置的壁纸 FrameBuffer 变量：`wallpaper`（同一个 table 也可从 sky.wallpaper 访问）
--   wallpaper.addr        lightuserdata，ARGB 像素首地址
--   wallpaper.addr_u64    同地址的整数形式（仅供打印/调试；LuaJIT 的数值是 double，
--                         超过 2^53 的地址会丢精度，绘制一律用 wallpaper.addr）
--   wallpaper.width       / height          像素
--   wallpaper.pitch_pixels / pitch_bytes    行跨度（tight pitch）
--   wallpaper.bpp = 4     wallpaper.format = "ARGB8888"
--   wallpaper.fill(rgb) / pixel(x,y,rgb) / hline(x,y,len,rgb)
--   wallpaper.vline(x,y,len,rgb) / rect(x,y,w,h,rgb) / size()
--   wallpaper.glow(cx, cy, radius, rgb, strength_pct)   径向加色柔光
--
-- **壁纸完全由本脚本画进这个 framebuffer**（C++ 不解析渐变/颜色配置）。
-- 窗口 chrome 通过 sky.set_window_style 配置。修改后重启桌面生效。
-- ============================================================================

sky.log("desktop.lua file active")

-- 直接使用预置的壁纸 FrameBuffer 变量
local fb = wallpaper
local w, h = fb.width, fb.height
sky.log("wallpaper fb: " .. w .. "x" .. h .. " " .. fb.format ..
        " pitch=" .. fb.pitch_bytes .. " bpp=" .. fb.bpp)
-- LuaJIT 的数值全是 double，直接用 .. 拼一个 64 位地址会变成 1.23e+14 这种
-- 科学计数法；string.format 的 %X 在 LuaJIT 里走 int64，才拿得到精确地址。
sky.log(string.format("wallpaper addr = 0x%X", fb.addr_u64))

-- ---- 壁纸：4 段竖向渐变 + 三团径向柔光 ----------------------------------
-- 渐变逐行一条 hline（768 次调用，实测 ~20ms）；柔光走 wallpaper.glow 原语
-- （C 里做加色混合）。**不要**把柔光拆成"每 4px 一段"的 Lua 循环：1024x768
-- 约 20 万次 Lua→C 调用，QEMU TCG 下每次 ~16us，实测把开机从 6s 拖到 15s。
local den = (h > 1) and (h - 1) or 1

-- 4 段渐变：顶部深海军蓝 → 靛蓝 → 紫 → 底部梅红（比原来的两端渐变多两个
-- 中间色，色带过渡更均匀，不会出现中段发灰）。
local stops = {
    {0.00, 0x0A0F24},
    {0.36, 0x1A2150},
    {0.70, 0x45296A},
    {1.00, 0x7A2F6E},
}

for y = 0, h - 1 do
    local t = y / den
    local i = 1
    while i < #stops and t > stops[i + 1][1] do i = i + 1 end
    local s0 = stops[i]
    local s1 = stops[math.min(i + 1, #stops)]
    local span = s1[1] - s0[1]
    local k = span > 0 and ((t - s0[1]) / span) or 0
    if k < 0 then k = 0 elseif k > 1 then k = 1 end
    local c0, c1 = s0[2], s1[2]
    -- 解释器是 LuaJIT 2.1 (Lua 5.1 语法)，没有 >> << & | 这些位运算符，
    -- 颜色拆解全部走 bit.* 库；通道值提到循环体外面算，避免每行 6 次多余调用。
    local c0r, c0g, c0b = bit.band(bit.rshift(c0, 16), 0xFF), bit.band(bit.rshift(c0, 8), 0xFF), bit.band(c0, 0xFF)
    local c1r, c1g, c1b = bit.band(bit.rshift(c1, 16), 0xFF), bit.band(bit.rshift(c1, 8), 0xFF), bit.band(c1, 0xFF)
    local r = math.floor(c0r + (c1r - c0r) * k + 0.5)
    local g = math.floor(c0g + (c1g - c0g) * k + 0.5)
    local b = math.floor(c0b + (c1b - c0b) * k + 0.5)
    fb.hline(0, y, w, bit.bor(bit.lshift(r, 16), bit.lshift(g, 8), b))
end

-- 径向柔光：glow(cx, cy, 半径, rgb, 最大加色百分比)。衰减 (1 - d²/r²)²，
-- 中心柔和、边缘无硬边；三团叠加出左上冷光 / 右下品红 / 中部淡紫的层次。
fb.glow(math.floor(0.16 * w), math.floor(0.20 * h), math.floor(0.62 * w), 0x3E7BFF, 30)
fb.glow(math.floor(0.86 * w), math.floor(0.78 * h), math.floor(0.55 * w), 0xFF4FA8, 26)
fb.glow(math.floor(0.52 * w), math.floor(0.42 * h), math.floor(0.40 * w), 0x6C5CFF, 14)

-- 任意绘制都由脚本负责，例如左下角色块（不影响门禁采样区域）
-- fb.rect(0, h - 180, 96, 48, 0x1A2C55)

-- ---- 窗口样式 ----------------------------------------------------------
sky.set_window_style{
    corner_radius  = 16,
    title_color    = 0x232A45,
    border_color   = 0x7A88C8,
    separator_color= 0x39406B,
    paper_color    = 0x05060A,
    ink_color      = 0xFFFFFF,
    close_color    = 0xFFCED8,
    shadow_alpha   = 55,
}

local st = sky.get_style()
sky.log(string.format("desktop.lua applied: radius=%d", st.corner_radius))
