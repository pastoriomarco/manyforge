#!/usr/bin/env python3
"""Build the website's overview sections (HTML) from overview_data.py.

usage: overview_html.py <template.html> <VERSION file> <out.html>
Replaces these markers in the template:
  <!-- manyforge:overview-css -->  styles for the generated sections
  <!-- manyforge:pills -->         the header pills (licence, ROS 2, open source)
  <!-- manyforge:overview -->      sections 01-06, interfaces and footnote
  {{VERSION}}                      the release version
The README cards (overview_cards.py) draw the same content as SVG.
"""
import os
import sys
from html import escape as e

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
    RUNTIME,
    SUB,
    TXT,
)

CSS = f"""
.ov {{ --ov-bg: {BG}; --ov-card: {CARD}; --ov-card-hi: {CARD_HI}; --ov-txt: {TXT}; --ov-sub: {SUB};
  --ov-dim: {DIM}; --ov-light: {LIGHT}; --ov-mag: {MAG}; --ov-cyan: {CYAN};
  background: var(--ov-bg) radial-gradient(rgba(255,255,255,0.035) 1.1px, transparent 1.3px) 0 0 / 27px 27px;
  color: var(--ov-txt); padding-block: 4rem; color-scheme: dark }}
.ov-inner {{ display: grid; gap: 3.25rem }}
.ov-sec {{ display: grid; gap: 1.1rem; min-width: 0 }}
.ov-head {{ display: flex; align-items: center; gap: 0.9rem; flex-wrap: wrap }}
.ov-num {{ border: 2px solid var(--c); color: var(--c); border-radius: 99px; padding: 0.2rem 0.75rem;
  font-weight: 700; font-size: 0.95rem; letter-spacing: 0.06em }}
.ov-head h2 {{ font-size: clamp(1.35rem, 2.6vw, 1.85rem); font-weight: 600; color: var(--ov-txt); flex: 1 1 14rem; min-width: 0; letter-spacing: 0 }}
.ov-head h2 b {{ color: {NV} }}
.ov-pill {{ display: inline-block; border-radius: 99px; padding: 0.4rem 0.9rem; font-weight: 700; font-size: 0.85rem;
  background: var(--pb); color: var(--pf); white-space: nowrap }}
.ov-pill.out {{ background: transparent; color: var(--pb); border: 1.5px solid var(--pb) }}
.ov-grid {{ display: grid; grid-template-columns: repeat(auto-fill, minmax(min(100%, 19rem), 1fr)); gap: 0.85rem }}
.ov-card {{ position: relative; display: flex; align-items: center; gap: 1rem; background: var(--ov-card);
  border-radius: 14px; padding: 1rem 1.1rem 1rem 1.4rem; min-width: 0 }}
.ov-card::before {{ content: ""; position: absolute; left: 0; top: 16px; bottom: 16px; width: 4px; border-radius: 2px; background: var(--c) }}
.ov-card h3 {{ font-size: 1.02rem; font-weight: 600; color: var(--ov-txt); letter-spacing: 0 }}
.ov-card p {{ color: var(--ov-sub); font-size: 0.9rem; line-height: 1.4 }}
.ov-card > div {{ min-width: 0 }}
.ov-disc {{ flex: none; width: 3rem; height: 3rem; border-radius: 50%; display: grid; place-items: center;
  color: var(--c); background: color-mix(in srgb, var(--c) 14%, transparent) }}
.ov-disc svg {{ width: 1.55rem; height: 1.55rem }}
.ov-hi {{ padding: 2px; border-radius: 16px; background: linear-gradient(90deg, {MAG}, {CYAN}) }}
.ov-hi .ov-card {{ background: var(--ov-card-hi) }}
.ov-hi .ov-card::before {{ display: none }}
.ov-program {{ display: flex; justify-content: center; align-items: center; gap: 0.75rem; background: var(--ov-card-hi);
  border: 2px solid var(--ov-light); border-radius: 14px; padding: 0.85rem; font-weight: 600; font-size: 1.15rem }}
.ov-program svg {{ width: 1.6rem; height: 1.6rem; color: var(--ov-light) }}
.ov-lanes {{ display: grid; grid-template-columns: repeat(3, minmax(0, 1fr)); gap: 1.1rem }}
.ov-lane {{ display: grid; justify-items: center; text-align: center; gap: 0.25rem; border: 2px solid var(--c);
  background: var(--ov-card); border-radius: 14px; padding: 1rem; position: relative }}
.ov-lane::before, .ov-lane::after {{ content: "↓"; position: absolute; left: 50%; transform: translateX(-50%);
  color: var(--c); font-weight: 700; font-size: 1.2rem; line-height: 1 }}
.ov-lane::before {{ top: -1.45rem }}
.ov-lane::after {{ bottom: -1.45rem }}
.ov-lane strong {{ display: flex; align-items: center; gap: 0.5rem; color: var(--c); font-size: 1.15rem }}
.ov-lane strong svg {{ width: 1.5rem; height: 1.5rem }}
.ov-lane span {{ color: var(--ov-sub); font-size: 0.88rem }}
.ov-stack {{ display: grid; gap: 1.6rem }}
.ov-layer {{ display: flex; justify-content: center; align-items: center; gap: 0.75rem; background: var(--ov-card-hi);
  border: 2px solid var(--ov-light); border-radius: 14px; padding: 0.75rem 1rem; font-weight: 500; text-align: center }}
.ov-dots {{ flex: none; display: grid; grid-template-columns: repeat(3, 7px); gap: 3px }}
.ov-dots i {{ width: 7px; height: 7px; border-radius: 50%; background: var(--ov-light) }}
.ov-pipe {{ display: grid; grid-template-columns: repeat(5, minmax(0, 1fr)); column-gap: 1.6rem; row-gap: 0.4rem }}
.ov-group {{ text-align: center; font-weight: 700; font-size: 0.82rem; color: var(--c); border-top: 2px solid var(--c);
  border-radius: 6px 6px 0 0; padding-top: 0.35rem; margin-inline: 0.3rem }}
.ov-step {{ grid-row: 2; position: relative; display: grid; justify-items: center; text-align: center; gap: 0.3rem;
  background: var(--ov-card); border: 2px solid transparent; border-radius: 14px; padding: 1rem 0.6rem }}
.ov-step.focus {{ background: var(--ov-card-hi); border-color: {NV} }}
.ov-step:not(:last-child)::after {{ content: "→"; position: absolute; right: -1.3rem; top: 50%; transform: translateY(-50%);
  color: {NV}; font-weight: 700 }}
.ov-step .ov-disc {{ --c: {NV} }}
.ov-step h3 {{ font-size: 0.98rem; font-weight: 600; letter-spacing: 0 }}
.ov-step p {{ color: var(--ov-sub); font-size: 0.82rem }}
.ov-step small {{ display: none; color: var(--c); font-weight: 700; font-size: 0.75rem }}
.ov-hw {{ display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 0.85rem }}
.ov-vendor {{ background: var(--ov-card); border-radius: 14px; padding: 1.1rem 1.2rem; display: grid; gap: 0.3rem; align-content: start }}
.ov-vendor.more {{ background: transparent; border: 1.8px dashed var(--ov-dim) }}
.ov-vendor h3 {{ font-size: 1.05rem; font-weight: 700; letter-spacing: 0 }}
.ov-vendor.more h3 {{ color: var(--ov-light) }}
.ov-vendor p {{ color: var(--ov-sub); font-size: 0.88rem }}
.ov-if {{ display: flex; align-items: center; flex-wrap: wrap; gap: 0.6rem }}
.ov-if b {{ margin-right: 0.5rem; font-size: 1.05rem }}
.ov-foot {{ color: var(--ov-dim); font-size: 0.85rem }}
@media (max-width: 760px) {{
  .ov-lanes, .ov-hw {{ grid-template-columns: minmax(0, 1fr) }}
  .ov-lane::before {{ display: none }}
  .ov-lane:not(:last-child)::after {{ display: none }}
  .ov-pipe {{ grid-template-columns: minmax(0, 1fr); row-gap: 1.4rem }}
  .ov-group {{ display: none }}
  .ov-step {{ grid-row: auto; grid-template-columns: auto minmax(0, 1fr); grid-template-areas: "disc small" "disc h3" "disc p";
    justify-items: start; text-align: left; column-gap: 1rem; row-gap: 0.1rem; padding: 0.8rem 1.1rem }}
  .ov-step .ov-disc {{ grid-area: disc; align-self: center }}
  .ov-step small {{ display: block; grid-area: small }}
  .ov-step h3 {{ grid-area: h3 }}
  .ov-step p {{ grid-area: p }}
  .ov-step:not(:last-child)::after {{ content: "↓"; right: auto; left: 2.6rem; top: auto; bottom: -1.3rem; transform: translateX(-50%) }}
}}
"""


def icon(name):
    parts = []
    for p in ICONS[name].split("|"):
        if p.startswith("c"):
            cx, cy, r = p[1:].split(",")
            parts.append(f'<circle cx="{cx}" cy="{cy}" r="{r}"/>')
        elif p.startswith("r"):
            x, y, w, h = p[1:].split(",")
            parts.append(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="1"/>')
        else:
            parts.append(f'<path d="{p}"/>')
    return (
        '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" '
        f'stroke-linejoin="round" aria-hidden="true">{"".join(parts)}</svg>'
    )


def pill(label, bg, fg, outline=False):
    return f'<span class="ov-pill{" out" if outline else ""}" style="--pb:{bg};--pf:{fg}">{e(label)}</span>'


def head(sec, title_html=None):
    tag = pill(*sec["tag"]) if sec.get("tag") else ""
    title = title_html if title_html is not None else e(sec["title"])
    return (
        f'<div class="ov-head" style="--c:{sec["color"]}"><span class="ov-num">{sec["num"]}</span>'
        f"<h2>{title}</h2>{tag}</div>"
    )


def card(ic, title, sub, color):
    return (
        f'<div class="ov-card" style="--c:{color}"><span class="ov-disc">{icon(ic)}</span>'
        f"<div><h3>{e(title)}</h3><p>{e(sub)}</p></div></div>"
    )


def grid(sec):
    return (
        '<div class="ov-grid">' + "".join(card(*it, sec["color"]) for it in sec["items"]) + "</div>"
    )


def overview():
    out = []
    a = AUTHOR
    out.append(
        f'<div class="ov-sec">{head(a)}{grid(a)}'
        f'<div class="ov-hi">{card(*a["highlight"], a["color"])}</div></div>'
    )
    out.append(f'<div class="ov-sec">{head(BLOCKS)}{grid(BLOCKS)}</div>')
    out.append(f'<div class="ov-sec">{head(RUNTIME)}{grid(RUNTIME)}</div>')

    ln = LANES
    lanes = "".join(
        f'<div class="ov-lane" style="--c:{col}"><strong>{icon(ic)}{e(name)}</strong>'
        f"<span>{e(l1)}</span><span>{e(l2)}</span></div>"
        for name, ic, l1, l2, col in ln["lanes"]
    )
    dots = '<span class="ov-dots" aria-hidden="true">' + "<i></i>" * 9 + "</span>"
    out.append(
        f'<div class="ov-sec">{head(ln)}<div class="ov-stack">'
        f'<div class="ov-program">{icon(ln["program"][0])}{e(ln["program"][1])}</div>'
        f'<div class="ov-lanes">{lanes}</div>'
        f'<div class="ov-layer">{dots}<span>{e(ln["layer"])}</span></div></div></div>'
    )

    p = POSE
    groups = "".join(
        f'<div class="ov-group" style="--c:{col};grid-column:{s0 + 1} / {s1 + 2}">{e(lab)}</div>'
        for s0, s1, lab, col in p["groups"]
    )
    group_of = {i: (lab, col) for s0, s1, lab, col in p["groups"] for i in range(s0, s1 + 1)}
    steps = "".join(
        f'<div class="ov-step{" focus" if i == p["focus"] else ""}" style="--c:{group_of[i][1]}">'
        f'<small>{e(group_of[i][0])}</small><span class="ov-disc">{icon(ic)}</span>'
        f"<h3>{e(t)}</h3><p>{e(s)}</p></div>"
        for i, (ic, t, s) in enumerate(p["steps"])
    )
    out.append(
        f'<div class="ov-sec">{head(p, e(p["title"][0]) + "<b>" + e(p["title"][1]) + "</b>")}'
        f'<div class="ov-pipe">{groups}{steps}</div></div>'
    )

    hw = HARDWARE
    vendors = "".join(
        f'<div class="ov-vendor{" more" if dashed else ""}"><h3>{e(brand)}</h3>'
        + "".join(f"<p>{e(m)}</p>" for m in models)
        + "</div>"
        for brand, models, dashed in hw["vendors"]
    )
    out.append(f'<div class="ov-sec">{head(hw)}<div class="ov-hw">{vendors}</div></div>')

    label, items = INTERFACES
    out.append(
        f'<div class="ov-if"><b>{e(label)}</b>'
        + "".join(pill(i, LIGHT, LIGHT, outline=True) for i in items)
        + "</div>"
    )
    out.append(f'<p class="ov-foot">{e(FOOTNOTE)}</p>')
    return (
        '<section class="ov" id="overview"><div class="wrap ov-inner">'
        + "".join(out)
        + "</div></section>"
    )


def main():
    template, version_file, dest = sys.argv[1:4]
    html = open(template).read()
    version = open(version_file).read().strip()
    pills = "".join(pill(*p) for p in HEADER["pills"])
    for marker, value in (
        ("<!-- manyforge:overview-css -->", CSS),
        ("<!-- manyforge:pills -->", pills),
        ("<!-- manyforge:overview -->", overview()),
        ("{{VERSION}}", e(version)),
    ):
        if marker not in html:
            sys.exit(f"overview_html.py: marker {marker} missing from {template}")
        html = html.replace(marker, value)
    open(dest, "w").write(html)


if __name__ == "__main__":
    main()
