#!/usr/bin/env python3
"""Generate the two stacked README overview cards (1080x1350 each) as SVG.

usage: overview_cards.py <logo.svg> <out_dir>
Writes manyforge-overview-1.svg and manyforge-overview-2.svg; render.sh
also renders them to PNG. Content and palette come from overview_data.py,
which the website's overview sections share.
"""
import os
import re
import sys
from xml.sax.saxutils import escape as e

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from overview_data import ICONS  # noqa: E402
from overview_data import (
    AUTHOR,
    BG,
    BLOCKS,
    CARD,
    CARD_HI,
    CYAN,
    DIM,
    FOOTNOTE,
    HARDWARE,
    HEADER,
    INTERFACES,
    LANES,
    LIGHT,
    MAG,
    NV,
    POSE,
    REPO,
    RUNTIME,
    SANS,
    SUB,
    TXT,
)

LOGO_SRC, OUT = sys.argv[1], sys.argv[2]
logo_inner = re.sub(
    r"<title>.*?</title>",
    "",
    re.search(r"<svg[^>]*>(.*)</svg>", open(LOGO_SRC).read(), re.S).group(1),
    flags=re.S,
)

W, H, M = 1080, 1350, 64
CW = W - 2 * M

out = []


def add(s):
    out.append(s)


def text(x, y, s, size, fill=TXT, weight=400, anchor="start", ls=0):
    add(
        f'<text x="{x:.1f}" y="{y:.1f}" font-family="{SANS}" font-size="{size}" font-weight="{weight}" '
        f'fill="{fill}" text-anchor="{anchor}" letter-spacing="{ls}">{e(s)}</text>'
    )


def icon(name, x, y, size, color, sw=2):
    s = size / 24
    parts = []
    for p in ICONS[name].split("|"):
        if p.startswith("c"):
            cx, cy, r = map(float, p[1:].split(","))
            parts.append(f'<circle cx="{cx}" cy="{cy}" r="{r}"/>')
        elif p.startswith("r"):
            rx, ry, rw, rh = map(float, p[1:].split(","))
            parts.append(f'<rect x="{rx}" y="{ry}" width="{rw}" height="{rh}" rx="1"/>')
        else:
            parts.append(f'<path d="{p}"/>')
    add(
        f'<g transform="translate({x:.1f},{y:.1f}) scale({s:.3f})" fill="none" stroke="{color}" '
        f'stroke-width="{sw}" stroke-linecap="round" stroke-linejoin="round">{"".join(parts)}</g>'
    )


def icon_disc(name, cx, cy, d, color):
    add(
        f'<circle cx="{cx:.1f}" cy="{cy:.1f}" r="{d / 2 + 6:.1f}" fill="{color}" fill-opacity="0.14"/>'
    )
    icon(name, cx - d * 0.32, cy - d * 0.32, d * 0.64, color)


def rect(x, y, w, h, fill=CARD, stroke="none", rx=16, sw=1.5, extra=""):
    add(
        f'<rect x="{x:.1f}" y="{y:.1f}" width="{w:.1f}" height="{h:.1f}" rx="{rx}" fill="{fill}" '
        f'stroke="{stroke}" stroke-width="{sw}" {extra}/>'
    )


def pill_w(label, size, padx):
    return 2 * padx + 0.58 * size * len(label)


def pill(
    x, y, label, bg, fg="#0b0f14", size=18, h=36, padx=16, outline=False, dash=False, anchor="start"
):
    w = pill_w(label, size, padx)
    if anchor == "end":
        x -= w
    d = 'stroke-dasharray="5 4"' if dash else ""
    if outline:
        rect(x, y, w, h, "none", bg, h / 2, 1.8, d)
        text(x + w / 2, y + h / 2 + size * 0.36, label, size, bg, 700, "middle")
    else:
        rect(x, y, w, h, bg, "none", h / 2)
        text(x + w / 2, y + h / 2 + size * 0.36, label, size, fg, 700, "middle")
    return w


def badges(x, y, bs, anchor="start"):
    """bs: [(label, color, outline)]; returns total width"""
    ws = [pill_w(lab, 14, 10) for lab, _, _ in bs]
    total = sum(ws) + 6 * max(0, len(ws) - 1)
    if anchor == "end":
        x -= total
    for (lab, c, o), w in zip(bs, ws):
        pill(x, y, lab, c, size=14, h=26, padx=10, outline=o, dash=o)
        x += w + 6
    return total


def section(y, num, title, color, tag=None):
    rect(M, y, 56, 36, "none", color, 18, 2)
    text(M + 28, y + 25, num, 18, color, 700, "middle", 1)
    text(M + 76, y + 29, title, 34, TXT, 600)
    if tag:
        pill(W - M, y, tag[0], tag[1], tag[2], 17, 36, 14, anchor="end")


def card(x, y, w, h, ic, title, sub, color, ts=26, ss=20, fill=CARD, bar=True):
    rect(x, y, w, h, fill)
    if bar:
        rect(x, y + 18, 4, h - 36, color, "none", 2)
    d = 44 if h >= 86 else 36
    icon_disc(ic, x + 26 + d / 2, y + h / 2, d, color)
    tx = x + 26 + d + 24
    if sub:
        text(tx, y + h / 2 - 5, title, ts, TXT, 600)
        text(tx, y + h / 2 + ss + 6, sub, ss, SUB)
    else:
        text(tx, y + h / 2 + ts * 0.36, title, ts, TXT, 600)


def grid(y, items, cols, h, gap, color, **kw):
    w = (CW - gap * (cols - 1)) / cols
    for i, (ic, t, s) in enumerate(items):
        r, c = divmod(i, cols)
        card(M + c * (w + gap), y + r * (h + gap), w, h, ic, t, s, color, **kw)
    rows = (len(items) + cols - 1) // cols
    return y + rows * (h + gap) - gap


def begin(idx, title):
    out.clear()
    add(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">')
    add(f"<title>{e(title)}</title>")
    add(
        "<defs>"
        '<pattern id="dots" width="27" height="27" patternUnits="userSpaceOnUse">'
        '<circle cx="2" cy="2" r="1.1" fill="#ffffff" fill-opacity="0.035"/></pattern>'
        f'<linearGradient id="hi" x1="0" y1="0" x2="1" y2="0"><stop offset="0" stop-color="{MAG}"/>'
        f'<stop offset="1" stop-color="{CYAN}"/></linearGradient>'
        "</defs>"
    )
    add(f'<rect width="{W}" height="{H}" fill="{BG}"/>')
    add(f'<rect width="{W}" height="{H}" fill="url(#dots)"/>')


def end(path):
    add("</svg>")
    open(path, "w").write("\n".join(out))


# ======================= Card 1: author & build =======================
begin(0, "ManyForge: author and build")
# faint full-logo motif, fully inside the canvas
add(f'<g transform="translate({M},52) scale({88 / 64:.4f})">{logo_inner}</g>')
text(M + 112, 114, HEADER["name"], 64, TXT, 700)
text(M, 200, HEADER["tagline"], 32, TXT, 500)
text(M, 242, HEADER["subline"], 26, SUB)
x = M
for lab, bg, fg in HEADER["pills"]:
    x += pill(x, 268, lab, bg, fg, 18, 38, 16) + 12

y = 356
section(y, AUTHOR["num"], AUTHOR["title"], AUTHOR["color"])
y = grid(y + 62, AUTHOR["items"], 2, 96, 16, AUTHOR["color"], ts=25, ss=19)
y += 16
rect(M - 2, y - 2, CW + 4, 100, "url(#hi)", "none", 18)
card(M, y, CW, 96, *AUTHOR["highlight"][:3], AUTHOR["color"], 25, 19, fill=CARD_HI, bar=False)
y += 96 + 52

section(y, BLOCKS["num"], BLOCKS["title"], BLOCKS["color"])
grid(y + 62, BLOCKS["items"], 2, 78, 12, BLOCKS["color"], ts=24, ss=18)
end(f"{OUT}/manyforge-overview-1.svg")

# ======================= Card 2: run =======================
begin(1, "ManyForge: how it runs")
y = 56
section(y, RUNTIME["num"], RUNTIME["title"], RUNTIME["color"], RUNTIME["tag"])
y = grid(y + 58, RUNTIME["items"], 2, 66, 10, RUNTIME["color"], ts=22, ss=17)
y += 40

section(y, LANES["num"], LANES["title"], LANES["color"])
ph = 58
px, py = M, y + 58
rect(px, py, CW, ph, CARD_HI, LIGHT, 16, 2.2)
icon(LANES["program"][0], W / 2 - 100, py + 13, 32, LIGHT)
text(W / 2 - 58, py + 39, LANES["program"][1], 26, TXT, 600)
lanes = LANES["lanes"]
lw = (CW - 2 * 22) / 3
ly = py + ph + 32
lh = 108
rly = ly + lh + 32


def arrow(cx, y0, y1, col):
    add(
        f'<path d="M{cx:.1f} {y0} V{y1} M{cx - 8:.1f} {y1 - 9} L{cx:.1f} {y1} L{cx + 8:.1f} {y1 - 9}" '
        f'fill="none" stroke="{col}" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"/>'
    )


for i, (name, ic, l1, l2, col) in enumerate(lanes):
    cx = M + i * (lw + 22) + lw / 2
    arrow(cx, py + ph + 6, ly - 6, col)
    arrow(cx, ly + lh + 6, rly - 6, col)
    lx = M + i * (lw + 22)
    rect(lx, ly, lw, lh, CARD, col, 16, 2.2)
    ccx = lx + lw / 2
    gw = 30 + 10 + 0.58 * 26 * len(name)
    icon(ic, ccx - gw / 2, ly + 16, 30, col)
    text(ccx - gw / 2 + 40, ly + 40, name, 26, col, 700)
    text(ccx, ly + 73, l1, 18, SUB, 400, "middle")
    text(ccx, ly + 96, l2, 18, SUB, 400, "middle")
# ROS 2 control layer: thin full-width card with the ROS dots mark
rh = 52
rect(M, rly, CW, rh, CARD_HI, LIGHT, 16, 2.2)
label = LANES["layer"]
tw = 0.5 * 20 * len(label)
gx = W / 2 - (tw + 44) / 2
for r in range(3):
    for c in range(3):
        add(
            f'<circle cx="{gx + 6 + c * 10:.1f}" cy="{rly + rh / 2 - 10 + r * 10:.1f}" r="3.4" fill="{LIGHT}"/>'
        )
text(gx + 44, rly + rh / 2 + 7, label, 20, TXT, 500)
y = rly + rh + 40

section(y, POSE["num"], "", POSE["color"], POSE["tag"])
add(
    f'<text x="{M + 76}" y="{y + 29}" font-family="{SANS}" font-size="34" font-weight="600" fill="{TXT}">'
    f'{e(POSE["title"][0])}<tspan fill="{NV}" font-weight="700">{e(POSE["title"][1])}</tspan></text>'
)
steps = POSE["steps"]
gap = 26
sw_ = (CW - 4 * gap) / 5
gy = y + 58
for s0, s1, lab, col in POSE["groups"]:
    x0 = M + s0 * (sw_ + gap) + 6
    x1 = M + s1 * (sw_ + gap) + sw_ - 6
    text((x0 + x1) / 2, gy + 16, lab, 16, col, 700, "middle")
    add(
        f'<path d="M{x0:.1f} {gy + 32} V{gy + 26} H{x1:.1f} V{gy + 32}" fill="none" stroke="{col}" '
        f'stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/>'
    )
y = gy + 42
for i, (ic, t, s) in enumerate(steps):
    x = M + i * (sw_ + gap)
    rect(
        x,
        y,
        sw_,
        122,
        CARD_HI if i == POSE["focus"] else CARD,
        NV if i == POSE["focus"] else "none",
        16,
        2,
    )
    icon_disc(ic, x + sw_ / 2, y + 36, 34, NV)
    text(x + sw_ / 2, y + 84, t, 20, TXT, 600, "middle")
    text(x + sw_ / 2, y + 107, s, 16, SUB, 400, "middle")
    if i < 4:
        ax = x + sw_ + 5
        add(
            f'<path d="M{ax:.1f} {y + 61} h14 M{ax + 8:.1f} {y + 54} l7 7 -7 7" fill="none" stroke="{NV}" '
            f'stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"/>'
        )
y += 122 + 40

section(y, HARDWARE["num"], HARDWARE["title"], HARDWARE["color"])
y += 56
hw = HARDWARE["vendors"]
gap = 14
cw = (CW - 3 * gap) / 4
for i, (brand, models, dashed) in enumerate(hw):
    x = M + i * (cw + gap)
    if dashed:
        rect(x, y, cw, 132, "none", DIM, 16, 1.8, 'stroke-dasharray="7 6"')
    else:
        rect(x, y, cw, 132)
    text(x + 20, y + 40, brand, 22, LIGHT if dashed else TXT, 700)
    for j, m in enumerate(models):
        text(x + 20, y + 70 + j * 23, m, 17, SUB)
y += 132 + 42

text(M, y, INTERFACES[0], 21, TXT, 600)
x = M + 124
for lab in INTERFACES[1]:
    x += pill(x, y - 25, lab, LIGHT, size=16, h=36, padx=15, outline=True) + 10
text(M, H - 70, FOOTNOTE, 15, DIM)
text(M, H - 34, REPO, 20, LIGHT, 600)
add(f'<g transform="translate({W - M - 40},{H - 68}) scale({40 / 64:.4f})">{logo_inner}</g>')
end(f"{OUT}/manyforge-overview-2.svg")
