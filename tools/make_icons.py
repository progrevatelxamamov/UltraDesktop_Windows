#!/usr/bin/env python3
"""Генератор иконок UltraDesktop: рисует плоские Win10-иконки 32x32
чистым Python (без PIL) и пишет три представления из одного источника:
  osdata/icons/<name>.png    - обычный PNG (RGBA8)
  osdata/icons/<name>.rgba   - сырой RGBA8888, построчно, без заголовка
  kernel/src/gfx/icons.c     - премультиплицированные ARGB-массивы для ядра
Запуск: python3 tools/make_icons.py   (из корня репозитория)
"""
import os
import struct
import zlib

W = H = 32

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def rgba(r, g, b, a=255):
    return (r, g, b, a)


class Canvas:
    def __init__(self):
        self.px = bytearray(W * H * 4)

    def set(self, x, y, c):
        if 0 <= x < W and 0 <= y < H:
            i = (y * W + x) * 4
            self.px[i:i + 4] = bytes(c)

    def blend_rect(self, x, y, w, h, c):
        for yy in range(y, y + h):
            for xx in range(x, x + w):
                self.set(xx, yy, c)

    def rect(self, x, y, w, h, c):
        self.blend_rect(x, y, w, h, c)

    def rrect(self, x, y, w, h, r, c):
        for yy in range(y, y + h):
            for xx in range(x, x + w):
                if (xx < x + r and yy < y + r and
                        (xx - (x + r)) ** 2 + (yy - (y + r)) ** 2 > r * r):
                    continue
                if (xx >= x + w - r and yy < y + r and
                        (xx - (x + w - r - 1)) ** 2 + (yy - (y + r)) ** 2 > r * r):
                    continue
                if (xx < x + r and yy >= y + h - r and
                        (xx - (x + r)) ** 2 + (yy - (y + h - r - 1)) ** 2 > r * r):
                    continue
                if (xx >= x + w - r and yy >= y + h - r and
                        (xx - (x + w - r - 1)) ** 2 +
                        (yy - (y + h - r - 1)) ** 2 > r * r):
                    continue
                self.set(xx, yy, c)

    def rrect_outline(self, x, y, w, h, r, c, t=1):
        self.rrect(x, y, w, t, r, c)
        self.rrect(x, y + h - t, w, t, r, c)
        self.rect(x, y, t, h, c)
        self.rect(x + w - t, y, t, h, c)

    def ellipse(self, cx, cy, rx, ry, c):
        for yy in range(int(cy - ry - 1), int(cy + ry + 2)):
            for xx in range(int(cx - rx - 1), int(cx + rx + 2)):
                if ((xx - cx) / rx) ** 2 + ((yy - cy) / ry) ** 2 <= 1.0:
                    self.set(xx, yy, c)

    def ellipse_ring(self, cx, cy, rx, ry, c, t=1):
        import math
        steps = 128
        for i in range(steps + 1):
            a = 2 * math.pi * i / steps
            x = cx + rx * math.cos(a)
            y = cy + ry * math.sin(a)
            for dy in range(-t, t + 1):
                for dx in range(-t, t + 1):
                    if dx * dx + dy * dy <= t * t:
                        self.set(int(round(x + dx)), int(round(y + dy)), c)

    def circle(self, cx, cy, r, c):
        self.ellipse(cx, cy, r, r, c)

    def disc_hole(self, cx, cy, r):
        for yy in range(int(cy - r - 1), int(cy + r + 2)):
            for xx in range(int(cx - r - 1), int(cx + r + 2)):
                if (xx - cx) ** 2 + (yy - cy) ** 2 <= r * r:
                    self.set(xx, yy, (0, 0, 0, 0))

    def line(self, x0, y0, x1, y1, c, width=1):
        import math
        dist = math.hypot(x1 - x0, y1 - y0) or 1
        steps = int(dist * 2) + 1
        r = width / 2
        for i in range(steps + 1):
            x = x0 + (x1 - x0) * i / steps
            y = y0 + (y1 - y0) * i / steps
            for yy in range(int(y - r - 1), int(y + r + 2)):
                for xx in range(int(x - r - 1), int(x + r + 2)):
                    if (xx - x) ** 2 + (yy - y) ** 2 <= r * r + 0.5:
                        self.set(xx, yy, c)

    def polygon(self, pts, c):
        # скан-строками по чётности
        ys = [p[1] for p in pts]
        for yy in range(min(ys), max(ys) + 1):
            nodes = []
            n = len(pts)
            for i in range(n):
                x0, y0 = pts[i]
                x1, y1 = pts[(i + 1) % n]
                if y0 == y1:
                    continue
                if min(y0, y1) <= yy < max(y0, y1):
                    nodes.append(x0 + (yy - y0) * (x1 - x0) / (y1 - y0))
            nodes.sort()
            for i in range(0, len(nodes) - 1, 2):
                for xx in range(int(nodes[i]), int(nodes[i + 1]) + 1):
                    self.set(xx, yy, c)


def icon_folder(cv):
    cv.rrect(3, 9, 26, 18, 2, rgba(249, 168, 37))
    cv.rect(4, 5, 11, 5, rgba(249, 168, 37))
    cv.rrect(2, 12, 28, 16, 2, rgba(255, 202, 40))
    cv.rect(2, 12, 28, 3, rgba(255, 213, 79))


def icon_term(cv):
    cv.rrect(2, 3, 28, 26, 3, rgba(24, 24, 24))
    cv.rrect_outline(2, 3, 28, 26, 3, rgba(90, 90, 90))
    g = rgba(78, 201, 120)
    cv.line(8, 11, 14, 16, g, 2)
    cv.line(14, 16, 8, 21, g, 2)
    cv.rect(16, 20, 8, 2, g)


def icon_hello(cv):
    w = rgba(245, 245, 245)
    cv.rrect(4, 4, 24, 17, 4, w)
    cv.polygon([(9, 20), (16, 20), (9, 27)], w)
    for cx in (10, 16, 22):
        cv.circle(cx, 12, 2, rgba(0, 120, 215))


def icon_cat(cv):
    c = rgba(255, 143, 0)
    cv.ellipse(16, 21, 7, 5.5, c)
    for (x, y) in ((7, 12), (12, 8), (20, 8), (25, 12)):
        cv.ellipse(x, y, 3, 3.8, c)


def icon_ls(cv):
    cv.rrect(7, 2, 18, 28, 2, rgba(250, 250, 250))
    cv.polygon([(25, 2), (25, 8), (19, 2)], rgba(200, 200, 200))
    for i, y in enumerate((9, 15, 21, 26)):
        cv.rect(10, y, 3, 3, rgba(255, 143, 0))
        cv.rect(15, y + 1, 8 - (i % 2) * 3, 2, rgba(90, 120, 160))


def icon_date(cv):
    cv.rrect(4, 6, 24, 23, 2, rgba(250, 250, 250))
    cv.rrect(4, 6, 24, 8, 2, rgba(209, 0, 0))
    cv.rect(9, 3, 3, 7, rgba(120, 120, 120))
    cv.rect(20, 3, 3, 7, rgba(120, 120, 120))
    for y in (17, 22, 27):
        for x in (8, 14, 20, 25):
            cv.circle(x, y, 1, rgba(60, 60, 60))


def icon_env(cv):
    teal = rgba(0, 131, 143)
    cv.polygon([(5, 6), (19, 6), (27, 13), (13, 27), (5, 20)], teal)
    cv.circle(12, 13, 3, rgba(250, 250, 250))
    cv.circle(12, 13, 1.4, rgba(0, 96, 110))


def icon_shm(cv):
    cv.rrect_outline(3, 10, 15, 15, 2, rgba(0, 150, 150), 2)
    cv.rrect(14, 6, 15, 15, 2, rgba(0, 120, 215))
    cv.circle(19, 13, 3, rgba(255, 255, 255))
    cv.circle(26, 18, 3, rgba(255, 255, 255))


def icon_sock(cv):
    gray = rgba(140, 160, 170)
    cv.line(16, 16, 7, 7, gray, 2)
    cv.line(16, 16, 25, 9, gray, 2)
    cv.line(16, 16, 16, 26, gray, 2)
    cv.circle(7, 7, 3.5, rgba(0, 150, 80))
    cv.circle(25, 9, 3.5, rgba(0, 120, 215))
    cv.circle(16, 26, 3.5, rgba(255, 143, 0))
    cv.circle(16, 16, 5, rgba(33, 150, 243))
    cv.circle(16, 16, 2, rgba(255, 255, 255))


def icon_gear(cv):
    import math
    gray = rgba(158, 158, 158)
    for k in range(8):
        a = k * math.pi / 4
        x = 16 + 9.5 * math.cos(a)
        y = 16 + 9.5 * math.sin(a)
        cv.circle(int(x), int(y), 3.2, gray)
    cv.circle(16, 16, 8.5, gray)
    cv.disc_hole(16, 16, 3.6)
    cv.circle(16, 16, 2, rgba(90, 90, 90))


def icon_globe(cv):
    cv.circle(16, 16, 12, rgba(25, 118, 210))
    white = rgba(235, 245, 255)
    cv.ellipse_ring(16, 16, 5, 12, white)
    cv.line(4, 16, 28, 16, white, 1)
    cv.ellipse_ring(16, 10, 10.5, 3.2, white)
    cv.ellipse_ring(16, 22, 10.5, 3.2, white)


def icon_text(cv):
    cv.rrect(8, 2, 17, 28, 2, rgba(250, 250, 250))
    cv.polygon([(25, 2), (25, 8), (19, 2)], rgba(205, 205, 205))
    for i, y in enumerate((11, 16, 21, 26)):
        cv.rect(11, y, 12 - (i % 2) * 4, 2, rgba(70, 90, 120))


ICONS = [
    ("folder", icon_folder),
    ("term", icon_term),
    ("hello", icon_hello),
    ("cat", icon_cat),
    ("ls", icon_ls),
    ("date", icon_date),
    ("env", icon_env),
    ("shm", icon_shm),
    ("sock", icon_sock),
    ("gear", icon_gear),
    ("globe", icon_globe),
    ("text", icon_text),
]


def write_png(path, px):
    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data +
                struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    raw = b""
    stride = W * 4
    for y in range(H):
        raw += b"\x00" + bytes(px[y * stride:(y + 1) * stride])
    data = (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw)) +
            chunk(b"IEND", b""))
    with open(path, "wb") as f:
        f.write(data)


def premul_argb(px):
    out = []
    for i in range(0, len(px), 4):
        r, g, b, a = px[i], px[i + 1], px[i + 2], px[i + 3]
        if a == 0:
            out.append(0)
        elif a == 255:
            out.append((255 << 24) | (r << 16) | (g << 8) | b)
        else:
            out.append((a << 24) | (r * a // 255 << 16) |
                       (g * a // 255 << 8) | (b * a // 255))
    return out


def main():
    icons_dir = os.path.join(ROOT, "osdata", "icons")
    os.makedirs(icons_dir, exist_ok=True)
    c_lines = []
    c_lines.append("/* Автогенерация: tools/make_icons.py - не редактировать руками. */")
    c_lines.append('#include <gfx/icons.h>')
    c_lines.append("")
    table = []
    for name, fn in ICONS:
        cv = Canvas()
        fn(cv)
        write_png(os.path.join(icons_dir, name + ".png"), cv.px)
        with open(os.path.join(icons_dir, name + ".rgba"), "wb") as f:
            f.write(bytes(cv.px))
        vals = premul_argb(cv.px)
        c_lines.append("static const uint32_t ud_icon_%s[%d] = {" %
                       (name, W * H))
        for i in range(0, len(vals), 8):
            c_lines.append("    " + ", ".join("0x%08X" % v
                                               for v in vals[i:i + 8]) + ",")
        c_lines.append("};")
        c_lines.append("")
        table.append(name)
        print("icon", name)
    c_lines.append("const ud_icon_t ud_icons[] = {")
    for name in table:
        c_lines.append('    { "%s", ud_icon_%s, %d, %d },' %
                       (name, name, W, H))
    c_lines.append("};")
    c_lines.append("")
    c_lines.append("const int ud_icons_count = %d;" % len(table))
    c_lines.append("")
    c_lines.append("const ud_icon_t *ud_icon_find(const char *name)")
    c_lines.append("{")
    c_lines.append("    int i;")
    c_lines.append("    if (!name)")
    c_lines.append("        return 0;")
    c_lines.append("    for (i = 0; i < ud_icons_count; i++) {")
    c_lines.append("        const char *a = ud_icons[i].name;")
    c_lines.append("        const char *b = name;")
    c_lines.append("        while (*a && *a == *b) { a++; b++; }")
    c_lines.append("        if (*a == *b)")
    c_lines.append("            return &ud_icons[i];")
    c_lines.append("    }")
    c_lines.append("    return 0;")
    c_lines.append("}")
    c_lines.append("")
    out_c = os.path.join(ROOT, "kernel", "src", "gfx", "icons.c")
    with open(out_c, "w") as f:
        f.write("\n".join(c_lines))
    print("wrote", out_c)


if __name__ == "__main__":
    main()
