-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo
-- SPDX-License-Identifier: MIT
-- ============================================================================
-- desktop.lua —— SkylineSystem 桌面主题脚本（内嵌 Lua 5.4 执行）
-- ----------------------------------------------------------------------------
-- 桌面启动早期加载本文件（/mp/desktop.lua）；若不存在则使用内嵌兜底脚本。
--
-- 预置的壁纸 FrameBuffer 变量：`wallpaper`（同一个 table 也可从 sky.wallpaper 访问）
--   wallpaper.addr        lightuserdata，ARGB 像素首地址
--   wallpaper.addr_u64    同地址的整数形式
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
sky.log("wallpaper addr = " .. fb.addr_u64)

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
    local r = math.floor(((c0 >> 16) & 0xFF) + (((c1 >> 16) & 0xFF) - ((c0 >> 16) & 0xFF)) * k + 0.5)
    local g = math.floor(((c0 >> 8)  & 0xFF) + (((c1 >> 8)  & 0xFF) - ((c0 >> 8)  & 0xFF)) * k + 0.5)
    local b = math.floor(( c0        & 0xFF) + (( c1        & 0xFF) - ( c0        & 0xFF)) * k + 0.5)
    fb.hline(0, y, w, (r << 16) | (g << 8) | b)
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
