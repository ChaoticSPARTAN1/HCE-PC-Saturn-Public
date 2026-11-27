"""Generate hardware-accurate Sega Saturn controller layout diagrams (RC v21).

Outputs clean, zero-metadata PNG diagrams for:
  - assets/ui/controller-mk80117-3d-pad.png    (3D Control Pad / MK-80117)
  - assets/ui/controller-mk80116-standard-pad.png (Standard 6-Button Pad / MK-80116)

Re-run this script whenever controller bindings change so README diagrams stay
in sync with src/input.c and target/saturn/menu_runtime.c.
"""

from __future__ import annotations

import math
import os
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = Path(__file__).resolve().parents[1]
OUT_DIR = ROOT / "assets" / "ui"

# Render at 2x resolution and Lanczos-downsample for crisp anti-aliased Bezier edges.
SCALE = 2
W, H = 1400, 860
SW, SH = W * SCALE, H * SCALE


def load_font(size: int, bold: bool = False, mono: bool = False) -> ImageFont.FreeTypeFont:
    win_fonts = Path(os.environ.get("WINDIR", r"C:\Windows")) / "Fonts"
    candidates = []
    if mono:
        candidates += [win_fonts / ("consolab.ttf" if bold else "consola.ttf")]
    else:
        candidates += [win_fonts / ("segoeuib.ttf" if bold else "segoeui.ttf")]
    candidates += [
        Path("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"),
    ]
    for p in candidates:
        if p.is_file():
            return ImageFont.truetype(str(p), size * SCALE)
    return ImageFont.load_default()


def cubic_bezier(p0, p1, p2, p3, steps: int = 36) -> list[tuple[float, float]]:
    pts = []
    for i in range(steps + 1):
        t = i / steps
        mt = 1.0 - t
        x = (mt**3) * p0[0] + 3 * (mt**2) * t * p1[0] + 3 * mt * (t**2) * p2[0] + (t**3) * p3[0]
        y = (mt**3) * p0[1] + 3 * (mt**2) * t * p1[1] + 3 * mt * (t**2) * p2[1] + (t**3) * p3[1]
        pts.append((x, y))
    return pts


def closed_bezier_poly(segments: list[tuple], steps: int = 36) -> list[tuple[float, float]]:
    pts: list[tuple[float, float]] = []
    for seg in segments:
        curve = cubic_bezier(*seg, steps=steps)
        if pts:
            pts.extend(curve[1:])
        else:
            pts.extend(curve)
    return pts


def transform_pts(pts, cx: float, cy: float, sx: float, sy: float) -> list[tuple[float, float]]:
    return [((cx + x * sx) * SCALE, (cy + y * sy) * SCALE) for x, y in pts]


def mirror_segments_x(right_half_segments: list[tuple]) -> list[tuple]:
    """Mirror a top-to-bottom right-half Bezier contour cleanly across x=0."""
    full = list(right_half_segments)
    for p0, p1, p2, p3 in reversed(right_half_segments):
        full.append(((-p3[0], p3[1]), (-p2[0], p2[1]), (-p1[0], p1[1]), (-p0[0], p0[1])))
    return full


def draw_vertical_gradient(img: Image.Image, top_rgb: tuple[int, int, int], bot_rgb: tuple[int, int, int]) -> None:
    draw = ImageDraw.Draw(img)
    w, h = img.size
    for y in range(h):
        t = y / max(1, h - 1)
        r = int(top_rgb[0] + (bot_rgb[0] - top_rgb[0]) * t)
        g = int(top_rgb[1] + (bot_rgb[1] - top_rgb[1]) * t)
        b = int(top_rgb[2] + (bot_rgb[2] - top_rgb[2]) * t)
        draw.line([(0, y), (w, y)], fill=(r, g, b, 255))


def draw_subtle_grid(img: Image.Image) -> None:
    overlay = Image.new("RGBA", img.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(overlay)
    step = 40 * SCALE
    for x in range(0, img.size[0], step):
        d.line([(x, 0), (x, img.size[1])], fill=(46, 92, 138, 18), width=SCALE)
    for y in range(0, img.size[1], step):
        d.line([(0, y), (img.size[0], y)], fill=(46, 92, 138, 18), width=SCALE)
    img.alpha_composite(overlay)


def draw_shell_with_shading(
    canvas: Image.Image,
    poly_pts: list[tuple[float, float]],
    inner_poly_pts: list[tuple[float, float]] | None = None,
    base_top=(52, 58, 68),
    base_bot=(24, 28, 34),
    rim_color=(104, 118, 136, 235),
) -> None:
    """Render a realistic matte-charcoal Saturn molded plastic shell with drop shadow and bevel."""
    # 1. Soft drop shadow
    shadow = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    sd = ImageDraw.Draw(shadow)
    off_pts = [(x, y + 12 * SCALE) for x, y in poly_pts]
    sd.polygon(off_pts, fill=(0, 4, 10, 175))
    shadow = shadow.filter(ImageFilter.GaussianBlur(radius=14 * SCALE))
    canvas.alpha_composite(shadow)

    # 2. Vertical plastic body gradient masked by outer silhouette
    mask = Image.new("L", canvas.size, 0)
    ImageDraw.Draw(mask).polygon(poly_pts, fill=255)
    ys = [y for _, y in poly_pts]
    y0, y1 = int(min(ys)), int(max(ys))
    grad = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    gd = ImageDraw.Draw(grad)
    span = max(1, y1 - y0)
    for y in range(y0, y1 + 1):
        t = (y - y0) / span
        # Satin plastic specular band near upper third
        sheen = math.exp(-((t - 0.22) / 0.16) ** 2) * 18.0
        r = min(255, int(base_top[0] + (base_bot[0] - base_top[0]) * t + sheen))
        g = min(255, int(base_top[1] + (base_bot[1] - base_top[1]) * t + sheen))
        b = min(255, int(base_top[2] + (base_bot[2] - base_top[2]) * t + sheen * 1.1))
        gd.line([(0, y), (canvas.size[0], y)], fill=(r, g, b, 255))
    body = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    body.paste(grad, (0, 0), mask)
    canvas.alpha_composite(body)

    # 3. Inner molded bevel highlight
    overlay = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    od = ImageDraw.Draw(overlay)
    if inner_poly_pts:
        od.polygon(inner_poly_pts, fill=(36, 41, 49, 130), outline=(72, 82, 96, 110))
    # Crisp outer rim highlight
    od.line(poly_pts + [poly_pts[0]], fill=rim_color, width=int(2.2 * SCALE), joint="curve")
    canvas.alpha_composite(overlay)


def draw_circle(draw: ImageDraw.ImageDraw, cx: float, cy: float, r: float, fill=None, outline=None, width: float = 2.0):
    x0, y0 = (cx - r) * SCALE, (cy - r) * SCALE
    x1, y1 = (cx + r) * SCALE, (cy + r) * SCALE
    draw.ellipse([x0, y0, x1, y1], fill=fill, outline=outline, width=max(1, int(round(width * SCALE))))


def draw_saturn_dpad(canvas: Image.Image, cx: float, cy: float, r: float) -> None:
    """Draw the signature Sega Saturn floating circular 8-way saucer D-pad."""
    ov = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)

    # Recessed circular housing well
    draw_circle(d, cx, cy, r * 1.12, fill=(14, 17, 22, 240), outline=(66, 76, 90, 170), width=1.6)
    # Floating tilted saucer disc
    draw_circle(d, cx, cy + 1.5, r * 0.98, fill=(22, 25, 31, 255))
    draw_circle(d, cx, cy, r * 0.95, fill=(40, 46, 55, 255), outline=(88, 99, 114, 210), width=1.4)
    # Inner dish shading ring
    draw_circle(d, cx, cy, r * 0.78, fill=(32, 37, 45, 255), outline=(58, 66, 78, 160), width=1.0)

    # Signature wide flared Saturn '+' cross ridges
    arm_w = r * 0.34
    arm_l = r * 0.86
    # Vertical ridge
    d.rounded_rectangle(
        [(cx - arm_w) * SCALE, (cy - arm_l) * SCALE, (cx + arm_w) * SCALE, (cy + arm_l) * SCALE],
        radius=int(arm_w * 0.65 * SCALE),
        fill=(50, 57, 68, 255),
        outline=(98, 110, 126, 200),
        width=max(1, int(1.2 * SCALE)),
    )
    # Horizontal ridge
    d.rounded_rectangle(
        [(cx - arm_l) * SCALE, (cy - arm_w) * SCALE, (cx + arm_l) * SCALE, (cy + arm_w) * SCALE],
        radius=int(arm_w * 0.65 * SCALE),
        fill=(50, 57, 68, 255),
        outline=(98, 110, 126, 200),
        width=max(1, int(1.2 * SCALE)),
    )
    # Seamless center intersection fill
    d.rectangle(
        [(cx - arm_w + 1) * SCALE, (cy - arm_w + 1) * SCALE, (cx + arm_w - 1) * SCALE, (cy + arm_w - 1) * SCALE],
        fill=(50, 57, 68, 255),
    )
    # Concave center thumb dimple
    draw_circle(d, cx, cy, r * 0.24, fill=(30, 35, 43, 255), outline=(78, 88, 102, 165), width=1.0)

    # Subtle directional arrow indentations on the 4 arms
    tri = r * 0.14
    off = r * 0.64
    arrow_col = (118, 134, 154, 195)
    # Up
    d.polygon([((cx) * SCALE, (cy - off - tri) * SCALE), ((cx - tri) * SCALE, (cy - off + tri * 0.5) * SCALE), ((cx + tri) * SCALE, (cy - off + tri * 0.5) * SCALE)], fill=arrow_col)
    # Down
    d.polygon([((cx) * SCALE, (cy + off + tri) * SCALE), ((cx - tri) * SCALE, (cy + off - tri * 0.5) * SCALE), ((cx + tri) * SCALE, (cy + off - tri * 0.5) * SCALE)], fill=arrow_col)
    # Left
    d.polygon([((cx - off - tri) * SCALE, (cy) * SCALE), ((cx - off + tri * 0.5) * SCALE, (cy - tri) * SCALE), ((cx - off + tri * 0.5) * SCALE, (cy + tri) * SCALE)], fill=arrow_col)
    # Right
    d.polygon([((cx + off + tri) * SCALE, (cy) * SCALE), ((cx + off - tri * 0.5) * SCALE, (cy - tri) * SCALE), ((cx + off - tri * 0.5) * SCALE, (cy + tri) * SCALE)], fill=arrow_col)

    canvas.alpha_composite(ov)


def draw_analog_thumbpad(canvas: Image.Image, cx: float, cy: float, r: float) -> None:
    """Draw the iconic MK-80117 recessed circular analog thumbpad saucer."""
    ov = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)

    # Deep outer gate bezel
    draw_circle(d, cx, cy, r * 1.18, fill=(12, 15, 20, 245), outline=(86, 138, 184, 210), width=1.8)
    draw_circle(d, cx, cy, r * 1.04, fill=(18, 22, 28, 255), outline=(56, 66, 80, 180), width=1.1)
    # Floating analog thumb cap (smooth satin slate dome with concave center cup)
    draw_circle(d, cx, cy + 1.5, r * 0.88, fill=(14, 18, 24, 255))
    draw_circle(d, cx, cy, r * 0.85, fill=(52, 60, 72, 255), outline=(124, 146, 170, 220), width=1.6)
    draw_circle(d, cx, cy, r * 0.64, fill=(40, 48, 59, 255), outline=(82, 96, 114, 185), width=1.2)
    draw_circle(d, cx, cy, r * 0.42, fill=(32, 38, 48, 255), outline=(66, 80, 96, 160), width=1.0)
    # Subtle top-left rim sheen
    d.arc(
        [(cx - r * 0.78) * SCALE, (cy - r * 0.78) * SCALE, (cx + r * 0.78) * SCALE, (cy + r * 0.78) * SCALE],
        start=205, end=315, fill=(162, 188, 214, 160), width=int(1.8 * SCALE),
    )
    canvas.alpha_composite(ov)


def draw_face_button(
    canvas: Image.Image,
    cx: float,
    cy: float,
    r: float,
    label: str,
    fill_rgb: tuple[int, int, int],
    ring_rgb: tuple[int, int, int],
    text_rgb: tuple[int, int, int] = (242, 248, 255),
) -> None:
    ov = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    # Recessed bezel
    draw_circle(d, cx, cy + 1.2, r * 1.15, fill=(10, 13, 18, 235), outline=(62, 72, 86, 150), width=1.1)
    # Button body
    draw_circle(d, cx, cy, r, fill=(*fill_rgb, 255), outline=(*ring_rgb, 245), width=2.0)
    # Glossy top highlight arc
    d.arc(
        [(cx - r * 0.76) * SCALE, (cy - r * 0.76) * SCALE, (cx + r * 0.76) * SCALE, (cy + r * 0.76) * SCALE],
        start=210, end=330, fill=(255, 255, 255, 110), width=int(1.6 * SCALE),
    )
    font = load_font(int(round(r * 0.96)), bold=True)
    bbox = d.textbbox((0, 0), label, font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    d.text((cx * SCALE - tw / 2 - bbox[0], cy * SCALE - th / 2 - bbox[1]), label, font=font, fill=(*text_rgb, 255))
    canvas.alpha_composite(ov)


def draw_start_button(canvas: Image.Image, cx: float, cy: float, rx: float, ry: float) -> None:
    ov = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    d.rounded_rectangle(
        [(cx - rx - 3) * SCALE, (cy - ry - 3) * SCALE, (cx + rx + 3) * SCALE, (cy + ry + 3) * SCALE],
        radius=int((ry + 3) * SCALE),
        fill=(12, 15, 20, 240),
        outline=(68, 78, 92, 160),
        width=SCALE,
    )
    d.rounded_rectangle(
        [(cx - rx) * SCALE, (cy - ry) * SCALE, (cx + rx) * SCALE, (cy + ry) * SCALE],
        radius=int(ry * SCALE),
        fill=(56, 63, 74, 255),
        outline=(236, 186, 78, 240),
        width=int(1.8 * SCALE),
    )
    font = load_font(11, bold=True)
    lbl = "START"
    bbox = d.textbbox((0, 0), lbl, font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    d.text((cx * SCALE - tw / 2 - bbox[0], cy * SCALE - th / 2 - bbox[1]), lbl, font=font, fill=(255, 232, 165, 255))
    canvas.alpha_composite(ov)


def draw_callout_box(
    canvas: Image.Image,
    x: float,
    y: float,
    w: float,
    title: str,
    lines: list[tuple[str, tuple[int, int, int]]],
    accent: tuple[int, int, int],
    anchor: tuple[float, float],
    target: tuple[float, float],
    elbow: tuple[float, float] | None = None,
) -> None:
    ov = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)

    title_f = load_font(14, bold=True)
    body_f = load_font(12, bold=False)

    pad_x, pad_y = 12, 9
    line_h = 18
    box_h = pad_y * 2 + 21 + len(lines) * line_h

    # Leader line with crisp elbow + target dot
    pts = [(anchor[0] * SCALE, anchor[1] * SCALE)]
    if elbow is not None:
        pts.append((elbow[0] * SCALE, elbow[1] * SCALE))
    pts.append((target[0] * SCALE, target[1] * SCALE))
    d.line(pts, fill=(*accent, 215), width=int(2.0 * SCALE), joint="curve")
    # Target pin dot
    draw_circle(d, target[0], target[1], 4.2, fill=(*accent, 255), outline=(8, 14, 24, 255), width=1.4)

    # Card background
    d.rounded_rectangle(
        [x * SCALE, y * SCALE, (x + w) * SCALE, (y + box_h) * SCALE],
        radius=8 * SCALE,
        fill=(10, 18, 30, 232),
        outline=(*accent, 215),
        width=int(1.6 * SCALE),
    )
    # Left accent bar
    d.rounded_rectangle(
        [(x + 2) * SCALE, (y + 5) * SCALE, (x + 6) * SCALE, (y + box_h - 5) * SCALE],
        radius=2 * SCALE,
        fill=(*accent, 255),
    )
    d.text(((x + pad_x + 3) * SCALE, (y + pad_y - 1) * SCALE), title, font=title_f, fill=(*accent, 255))
    cur_y = y + pad_y + 21
    for txt, col in lines:
        d.text(((x + pad_x + 3) * SCALE, cur_y * SCALE), txt, font=body_f, fill=(*col, 255))
        cur_y += line_h

    canvas.alpha_composite(ov)


def draw_header_and_footer(canvas: Image.Image, title: str, subtitle: str, badge: str) -> None:
    ov = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    # Top banner bar
    d.rectangle([0, 0, SW, 76 * SCALE], fill=(6, 13, 24, 230))
    d.line([(0, 76 * SCALE), (SW, 76 * SCALE)], fill=(62, 136, 198, 220), width=2 * SCALE)

    f_title = load_font(24, bold=True)
    f_sub = load_font(13, bold=False)
    f_badge = load_font(13, bold=True)
    f_foot = load_font(12, bold=False, mono=True)

    d.text((28 * SCALE, 13 * SCALE), title, font=f_title, fill=(238, 247, 255, 255))
    d.text((28 * SCALE, 46 * SCALE), subtitle, font=f_sub, fill=(142, 184, 218, 255))

    # Top-right RC badge
    bw = 250
    bx = W - bw - 26
    d.rounded_rectangle(
        [bx * SCALE, 19 * SCALE, (bx + bw) * SCALE, 56 * SCALE],
        radius=7 * SCALE,
        fill=(14, 38, 62, 235),
        outline=(84, 198, 240, 235),
        width=int(1.6 * SCALE),
    )
    bb = d.textbbox((0, 0), badge, font=f_badge)
    tw, th = bb[2] - bb[0], bb[3] - bb[1]
    d.text(((bx + bw / 2) * SCALE - tw / 2 - bb[0], 37.5 * SCALE - th / 2 - bb[1]), badge, font=f_badge, fill=(138, 232, 255, 255))

    # Footer bar
    d.rectangle([0, (H - 34) * SCALE, SW, SH], fill=(6, 12, 22, 235))
    d.line([(0, (H - 34) * SCALE), (SW, (H - 34) * SCALE)], fill=(44, 88, 132, 200), width=SCALE)
    foot = "HCE+PC-Saturn Homebrew (RC v21)  |  Both controllers supported in Port 1 or Port 2 in any pairing  |  Per-player presets in OPTIONS"
    d.text((28 * SCALE, (H - 25) * SCALE), foot, font=f_foot, fill=(136, 174, 206, 255))
    canvas.alpha_composite(ov)


def draw_bottom_cards(canvas: Image.Image, cards: list[tuple[str, tuple[int, int, int], list[str]]]) -> None:
    ov = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    n = len(cards)
    margin = 28
    gap = 18
    card_w = (W - margin * 2 - gap * (n - 1)) / n
    y0, y1 = 674, 814
    f_hdr = load_font(14, bold=True)
    f_txt = load_font(12, bold=False)

    for idx, (heading, accent, lines) in enumerate(cards):
        x0 = margin + idx * (card_w + gap)
        x1 = x0 + card_w
        d.rounded_rectangle(
            [x0 * SCALE, y0 * SCALE, x1 * SCALE, y1 * SCALE],
            radius=9 * SCALE,
            fill=(10, 19, 32, 232),
            outline=(*accent, 210),
            width=int(1.6 * SCALE),
        )
        # Top accent stripe
        d.rounded_rectangle(
            [(x0 + 10) * SCALE, (y0 + 2) * SCALE, (x1 - 10) * SCALE, (y0 + 5) * SCALE],
            radius=2 * SCALE,
            fill=(*accent, 255),
        )
        d.text(((x0 + 14) * SCALE, (y0 + 12) * SCALE), heading, font=f_hdr, fill=(*accent, 255))
        cy = y0 + 36
        for line in lines:
            d.text(((x0 + 14) * SCALE, cy * SCALE), line, font=f_txt, fill=(214, 232, 248, 255))
            cy += 20
    canvas.alpha_composite(ov)


def render_mk80117(out_path: Path) -> None:
    """Render hardware-accurate Sega Saturn 3D Control Pad (MK-80117 / Marucon)."""
    img = Image.new("RGBA", (SW, SH), (8, 16, 28, 255))
    draw_vertical_gradient(img, (8, 16, 30), (13, 24, 40))
    draw_subtle_grid(img)
    draw_header_and_footer(
        img,
        "SATURN 3D CONTROL PAD  (MK-80117)",
        "Analog 3D Thumbpad  +  D-Pad Quick Actions (Both Presets)  +  Analog L/R Triggers  +  8-Wedge Radial Wheel",
        "RC v21  •  ANALOG + DIGITAL",
    )

    cx, cy = 700.0, 382.0

    # --- 1. Rear cord pack collar + contoured L/R analog shoulder triggers ---
    ov_back = Image.new("RGBA", img.size, (0, 0, 0, 0))
    db = ImageDraw.Draw(ov_back)
    # Cord exit cable & strain relief
    db.rounded_rectangle(
        [(cx - 10) * SCALE, (cy - 216) * SCALE, (cx + 10) * SCALE, (cy - 172) * SCALE],
        radius=5 * SCALE, fill=(22, 26, 32, 255), outline=(66, 76, 90, 210), width=SCALE,
    )
    # Detachable center cord-pack housing bulge at top center
    db.rounded_rectangle(
        [(cx - 56) * SCALE, (cy - 182) * SCALE, (cx + 56) * SCALE, (cy - 132) * SCALE],
        radius=16 * SCALE, fill=(38, 44, 54, 255), outline=(92, 106, 124, 220), width=int(1.6 * SCALE),
    )
    # Sculpted curved L and R analog triggers emerging from upper-left & upper-right arc
    l_trig = closed_bezier_poly([
        ((-1.08, -0.78), (-0.88, -1.03), (-0.54, -1.08), (-0.34, -0.98)),
        ((-0.34, -0.98), (-0.32, -0.84), (-0.42, -0.74), (-0.58, -0.68)),
        ((-0.58, -0.68), (-0.82, -0.62), (-1.04, -0.64), (-1.08, -0.78)),
    ])
    r_trig = [(-x, y) for x, y in l_trig]
    for trig_pts, accent in ((l_trig, (92, 198, 255)), (r_trig, (255, 114, 92))):
        t_screen = transform_pts(trig_pts, cx, cy, 178.0, 170.0)
        db.polygon(t_screen, fill=(46, 54, 66, 255), outline=(*accent, 240))
        db.line(t_screen + [t_screen[0]], fill=(*accent, 235), width=int(2.2 * SCALE), joint="curve")
    img.alpha_composite(ov_back)

    # --- 2. Iconic MK-80117 round circular "Marucon" shell with subtle lower grip lobes ---
    right_half = [
        # Top center arch to upper-right shoulder
        ((0.00, -0.92), (0.48, -0.92), (0.94, -0.74), (1.18, -0.38)),
        # Wide rounded circular outer cheek swelling into right palm grip
        ((1.18, -0.38), (1.36, -0.06), (1.35, 0.36), (1.14, 0.72)),
        # Right lower grip lobe curving into the gentle lower-center arch
        ((1.14, 0.72), (0.96, 1.00), (0.64, 1.04), (0.36, 0.90)),
        # Smooth shallow concave bridge across bottom center
        ((0.36, 0.90), (0.20, 0.82), (0.10, 0.80), (0.00, 0.80)),
    ]
    outer_pts = transform_pts(closed_bezier_poly(mirror_segments_x(right_half), steps=40), cx, cy, 178.0, 170.0)
    inner_pts = transform_pts(closed_bezier_poly(mirror_segments_x(right_half), steps=40), cx, cy, 166.0, 158.0)
    draw_shell_with_shading(img, outer_pts, inner_pts, base_top=(56, 62, 74), base_bot=(24, 28, 35))

    # --- 3. Sculpted inner contour zones & center badge well (zero trademarks) ---
    ov = Image.new("RGBA", img.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    # Cord-pack seam lines on upper face
    d.line([(cx - 46) * SCALE, (cy - 154) * SCALE, (cx - 42) * SCALE, (cy - 102) * SCALE], fill=(22, 26, 33, 210), width=int(1.6 * SCALE))
    d.line([(cx + 46) * SCALE, (cy - 154) * SCALE, (cx + 42) * SCALE, (cy - 102) * SCALE], fill=(22, 26, 33, 210), width=int(1.6 * SCALE))
    # Subtle top-center embossed label ("3D CONTROL PAD")
    f_emb = load_font(11, bold=True)
    emb_txt = "3D CONTROL PAD"
    eb = d.textbbox((0, 0), emb_txt, font=f_emb)
    d.text((cx * SCALE - (eb[2] - eb[0]) / 2, (cy - 126) * SCALE), emb_txt, font=f_emb, fill=(116, 128, 144, 175))
    # Subtle right 6-button recessed contour oval
    d.ellipse(
        [(cx + 48) * SCALE, (cy - 84) * SCALE, (cx + 210) * SCALE, (cy + 88) * SCALE],
        fill=(28, 33, 41, 130), outline=(70, 80, 94, 120), width=SCALE,
    )
    # Trigger lettering directly on L/R shoulders (clear of callout target pins)
    f_lr = load_font(15, bold=True)
    d.text(((cx - 104) * SCALE, (cy - 166) * SCALE), "L", font=f_lr, fill=(138, 222, 255, 255))
    d.text(((cx + 94) * SCALE, (cy - 166) * SCALE), "R", font=f_lr, fill=(255, 168, 150, 255))
    img.alpha_composite(ov)

    # --- 4. Exact MK-80117 Left Controls: Upper-Left Analog Thumbpad, Lower-Left D-Pad, Lower-Center ○/+ Switch ---
    stick_cx, stick_cy = cx - 122.0, cy - 36.0
    dpad_cx, dpad_cy = cx - 84.0, cy + 72.0
    sw_cx, sw_cy = cx, cy + 44.0
    start_cx, start_cy = cx, cy + 98.0

    draw_analog_thumbpad(img, stick_cx, stick_cy, 46.0)
    draw_saturn_dpad(img, dpad_cx, dpad_cy, 36.0)

    # ○ / + Analog/Digital Mode Slide Switch (lower center, above START)
    ov_sw = Image.new("RGBA", img.size, (0, 0, 0, 0))
    ds = ImageDraw.Draw(ov_sw)
    ds.rounded_rectangle(
        [(sw_cx - 24) * SCALE, (sw_cy - 10) * SCALE, (sw_cx + 24) * SCALE, (sw_cy + 10) * SCALE],
        radius=10 * SCALE, fill=(14, 18, 24, 245), outline=(104, 214, 164, 220), width=int(1.4 * SCALE),
    )
    # Slider nub positioned on ○ (Analog) side
    ds.rounded_rectangle(
        [(sw_cx - 21) * SCALE, (sw_cy - 7) * SCALE, (sw_cx - 2) * SCALE, (sw_cy + 7) * SCALE],
        radius=6 * SCALE, fill=(72, 86, 102, 255), outline=(146, 232, 192, 235), width=SCALE,
    )
    f_sym = load_font(12, bold=True)
    ds.text(((sw_cx - 38) * SCALE, (sw_cy - 9) * SCALE), "O", font=f_sym, fill=(118, 232, 180, 255))
    ds.text(((sw_cx + 29) * SCALE, (sw_cy - 10) * SCALE), "+", font=f_sym, fill=(162, 176, 192, 220))
    img.alpha_composite(ov_sw)

    # START pill button (lower center)
    draw_start_button(img, start_cx, start_cy, 25.0, 10.5)

    # --- 5. Signature Saturn 6-Button Rising Arc (X/Y/Z smaller upper row, A/B/C larger lower row) ---
    btn_x = (cx + 80.0, cy - 26.0)
    btn_y = (cx + 124.0, cy - 46.0)
    btn_z = (cx + 172.0, cy - 54.0)
    btn_a = (cx + 68.0, cy + 34.0)
    btn_b = (cx + 118.0, cy + 16.0)
    btn_c = (cx + 170.0, cy + 8.0)

    # Top row X/Y/Z (smaller, Move on 3D PRECISION / Look on 3D MOVE)
    for (bx, by), lbl in ((btn_x, "X"), (btn_y, "Y"), (btn_z, "Z")):
        draw_face_button(img, bx, by, 17.5, lbl, (54, 64, 80), (118, 198, 255))
    # Bottom row A/B/C (larger)
    draw_face_button(img, btn_a[0], btn_a[1], 21.5, "A", (34, 72, 54), (102, 232, 162))
    draw_face_button(img, btn_b[0], btn_b[1], 21.5, "B", (54, 64, 80), (118, 198, 255))
    draw_face_button(img, btn_c[0], btn_c[1], 21.5, "C", (78, 52, 34), (255, 182, 92))

    # --- 6. Crisp, Zero-Overlap Callout Boxes ---
    W_TXT = (224, 238, 252)
    M_TXT = (164, 194, 222)

    # Left column callouts
    draw_callout_box(
        img, 28, 104, 346,
        "L TRIGGER  (Analog / Digital)",
        [
            ("On-Foot:  Throw Frag / Plasma Grenade", W_TXT),
            ("Vehicle:  Alt Fire (Banshee Rod / Coax)", M_TXT),
        ],
        (92, 198, 255), anchor=(374, 134), elbow=(496, 134), target=(cx - 146, cy - 146),
    )
    draw_callout_box(
        img, 28, 226, 346,
        "ANALOG 3D THUMBPAD",
        [
            ("3D PRECISION (Default):  Smooth 360° Aim", (134, 224, 255)),
            ("3D MOVE Preset:          Analog Move/Strafe", W_TXT),
            ("Hold START:  Aim 8-Wedge Radial Wheel", M_TXT),
        ],
        (110, 210, 255), anchor=(374, 276), elbow=(466, 276), target=(stick_cx - 44, stick_cy),
    )
    draw_callout_box(
        img, 28, 378, 346,
        "8-WAY D-PAD  (RC v20 Quick Actions)",
        [
            ("Active on BOTH 3D PRECISION & 3D MOVE:", (144, 238, 186)),
            ("  Up: Reload / Use / Board   Down: Switch Gun", W_TXT),
            ("  Left: Switch Grenade       Right: Cycle Zoom", W_TXT),
            ("Digital (+) Mode:  Standard Move / Strafe", M_TXT),
        ],
        (96, 226, 162), anchor=(374, 446), elbow=(478, 446), target=(dpad_cx - 34, dpad_cy),
    )
    draw_callout_box(
        img, 28, 540, 346,
        "MODE SWITCH  (O / +)  &  START",
        [
            ("O = Analog 3D Mode   |   + = Digital Fallback", W_TXT),
            ("START Tap: Pause   |   Hold 200ms: Radial Wheel", (255, 214, 120)),
            ("START + Button: Instant Action Chords", M_TXT),
        ],
        (242, 194, 88), anchor=(374, 588), elbow=(620, 588), target=(start_cx - 22, start_cy + 4),
    )

    # Right column callouts (zero crossing lines!)
    draw_callout_box(
        img, 1026, 104, 346,
        "R TRIGGER  (Analog / Digital)",
        [
            ("On-Foot:  Fire Weapon (Hair-Trigger)", W_TXT),
            ("Vehicle:  Primary Fire (Chaingun/Cannon)", M_TXT),
        ],
        (255, 118, 96), anchor=(1026, 134), elbow=(906, 134), target=(cx + 146, cy - 146),
    )
    draw_callout_box(
        img, 1026, 226, 346,
        "X / Y / Z / B  (Move or Aim Diamond)",
        [
            ("3D PRECISION:  Y=Fwd  B=Back  X/Z=Strafe", (134, 224, 255)),
            ("3D MOVE:       Y/B=Pitch  X/Z=Turn Aim", W_TXT),
            ("Chords: START+Y Zoom | +X Grenade | +Z Crouch", M_TXT),
        ],
        (118, 198, 255), anchor=(1026, 282), elbow=(942, 282), target=(btn_z[0] + 18, btn_z[1]),
    )
    draw_callout_box(
        img, 1026, 380, 346,
        "C BUTTON  (Dedicated Melee)",
        [
            ("On-Foot:  Instant Melee Strike (All 10 Guns)", W_TXT),
            ("Chord:    START + C  =  Switch Weapon", (255, 196, 118)),
            ("Vehicle:  E-Brake / Hover Boost", M_TXT),
        ],
        (255, 182, 92), anchor=(1026, 424), elbow=(948, 424), target=(btn_c[0] + 22, btn_c[1] + 2),
    )
    draw_callout_box(
        img, 1026, 534, 346,
        "A BUTTON  (Dedicated Jump)",
        [
            ("On-Foot:  Jump   (Empty mag auto-reloads)", W_TXT),
            ("Chord:    START + A  =  Reload / Use / Board", (144, 238, 186)),
        ],
        (102, 232, 162), anchor=(1026, 574), elbow=(826, 574), target=(btn_a[0] + 8, btn_a[1] + 22),
    )

    # Bottom 3 summary cards
    draw_bottom_cards(img, [
        ("3D PRECISION  (Recommended Default)", (104, 206, 255), [
            "Thumbpad: Smooth 360° Aim   |   Y/B/X/Z: Move & Strafe",
            "D-Pad: Up=Reload/Use  Down=Swap  Left=Gren  Right=Zoom",
            "R=Fire   L=Grenade   A=Jump   C=Melee",
        ]),
        ("3D MOVE  (Alternate Preset in Options)", (118, 232, 174), [
            "Thumbpad: Analog Move & Strafe   |   Y/B/X/Z: Look & Aim",
            "D-Pad: Same 4 Quick Actions (Reload / Swap / Gren / Zoom)",
            "Switch presets per-player in Options -> Controls",
        ]),
        ("HOLD START: 8-WEDGE RADIAL WHEEL", (242, 194, 88), [
            "N: Reload/Use/Board  •  S: Switch Gun  •  W: Swap Gren  •  E: Zoom",
            "NW: Crouch  •  NE: Flashlight  •  SW: Scoreboard  •  SE: Pause",
            "All 8 actions also stay available via Radial Wheel + START chords",
        ]),
    ])

    final = img.resize((W, H), Image.Resampling.LANCZOS)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    # Save with zero metadata/text chunks so package_installer_source strict PNG validator passes
    final.save(out_path, format="PNG", optimize=True)


def render_mk80116(out_path: Path) -> None:
    """Render hardware-accurate Sega Saturn Standard 6-Button Control Pad (MK-80116 Model 2)."""
    img = Image.new("RGBA", (SW, SH), (8, 16, 28, 255))
    draw_vertical_gradient(img, (8, 16, 30), (13, 24, 40))
    draw_subtle_grid(img)
    draw_header_and_footer(
        img,
        "SATURN STANDARD 6-BUTTON PAD  (MK-80116)",
        "Classic Model-2 Ergonomic Layout  +  Dedicated Combat Buttons  +  8-Wedge Quick-Select Radial Wheel",
        "RC v21  •  6-BUTTON DIGITAL",
    )

    cx, cy = 700.0, 384.0

    # --- 1. Top cable strain-relief + sculpted flush L/R shoulder bumpers ---
    ov_back = Image.new("RGBA", img.size, (0, 0, 0, 0))
    db = ImageDraw.Draw(ov_back)
    db.rounded_rectangle(
        [(cx - 9) * SCALE, (cy - 178) * SCALE, (cx + 9) * SCALE, (cy - 116) * SCALE],
        radius=4 * SCALE, fill=(22, 26, 32, 255), outline=(66, 76, 90, 210), width=SCALE,
    )
    # Flush curved Model-2 L and R bumpers wrapping top-outer corners
    l_bump = closed_bezier_poly([
        ((-1.04, -0.58), (-0.88, -0.86), (-0.52, -0.92), (-0.34, -0.84)),
        ((-0.34, -0.84), (-0.33, -0.68), (-0.48, -0.60), (-0.68, -0.56)),
        ((-0.68, -0.56), (-0.88, -0.52), (-1.02, -0.48), (-1.04, -0.58)),
    ])
    r_bump = [(-x, y) for x, y in l_bump]
    for pts, accent in ((l_bump, (92, 198, 255)), (r_bump, (255, 114, 92))):
        s_pts = transform_pts(pts, cx, cy, 224.0, 152.0)
        db.polygon(s_pts, fill=(46, 54, 66, 255), outline=(*accent, 240))
        db.line(s_pts + [s_pts[0]], fill=(*accent, 235), width=int(2.2 * SCALE), joint="curve")
    img.alpha_composite(ov_back)

    # --- 2. Iconic MK-80116 Model-2 Winged-Oval / Rounded Dog-Bone Shell ---
    right_half = [
        # Gently domed top bridge curving into upper-right shoulder
        ((0.00, -0.78), (0.36, -0.78), (0.76, -0.72), (1.02, -0.50)),
        # Rounded right palm grip flaring cleanly outward & downward
        ((1.02, -0.50), (1.26, -0.26), (1.28, 0.24), (1.08, 0.66)),
        # Bottom of right grip rounding cleanly upward into the signature central arch
        ((1.08, 0.66), (0.90, 0.96), (0.58, 0.92), (0.38, 0.66)),
        # Graceful concave Model-2 central bridge arch
        ((0.38, 0.66), (0.24, 0.50), (0.12, 0.46), (0.00, 0.46)),
    ]
    outer_pts = transform_pts(closed_bezier_poly(mirror_segments_x(right_half), steps=40), cx, cy, 224.0, 152.0)
    inner_pts = transform_pts(closed_bezier_poly(mirror_segments_x(right_half), steps=40), cx, cy, 212.0, 141.0)
    draw_shell_with_shading(img, outer_pts, inner_pts, base_top=(56, 62, 74), base_bot=(24, 28, 35))

    # --- 3. Sculpted inner D-pad & 6-button recessed zones + shoulder marks ---
    ov = Image.new("RGBA", img.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    # Left D-pad recessed circle contour
    d.ellipse(
        [(cx - 224) * SCALE, (cy - 76) * SCALE, (cx - 64) * SCALE, (cy + 84) * SCALE],
        fill=(28, 33, 41, 130), outline=(70, 80, 94, 120), width=SCALE,
    )
    # Right 6-button arched recessed contour
    d.ellipse(
        [(cx + 58) * SCALE, (cy - 78) * SCALE, (cx + 236) * SCALE, (cy + 88) * SCALE],
        fill=(28, 33, 41, 130), outline=(70, 80, 94, 120), width=SCALE,
    )
    # Subtle top-center embossed label ("CONTROL PAD")
    f_emb = load_font(11, bold=True)
    emb_txt = "6-BUTTON CONTROL PAD"
    eb = d.textbbox((0, 0), emb_txt, font=f_emb)
    d.text((cx * SCALE - (eb[2] - eb[0]) / 2, (cy - 86) * SCALE), emb_txt, font=f_emb, fill=(116, 128, 144, 175))
    # L / R labels on shoulder bumpers (clear of callout target pins)
    f_lr = load_font(15, bold=True)
    d.text(((cx - 128) * SCALE, (cy - 131) * SCALE), "L", font=f_lr, fill=(138, 222, 255, 255))
    d.text(((cx + 118) * SCALE, (cy - 131) * SCALE), "R", font=f_lr, fill=(255, 168, 150, 255))
    img.alpha_composite(ov)

    # --- 4. Exact MK-80116 Controls ---
    dpad_cx, dpad_cy = cx - 144.0, cy + 4.0
    start_cx, start_cy = cx, cy + 28.0
    draw_saturn_dpad(img, dpad_cx, dpad_cy, 49.0)
    draw_start_button(img, start_cx, start_cy, 26.0, 10.5)

    # Signature Saturn 6-button upward-sweeping arc (X/Y/Z smaller, A/B/C larger)
    btn_x = (cx + 96.0, cy - 22.0)
    btn_y = (cx + 142.0, cy - 42.0)
    btn_z = (cx + 190.0, cy - 50.0)
    btn_a = (cx + 84.0, cy + 38.0)
    btn_b = (cx + 134.0, cy + 20.0)
    btn_c = (cx + 186.0, cy + 12.0)

    for (bx, by), lbl in ((btn_x, "X"), (btn_y, "Y"), (btn_z, "Z")):
        draw_face_button(img, bx, by, 17.5, lbl, (54, 64, 80), (118, 198, 255))
    draw_face_button(img, btn_a[0], btn_a[1], 21.5, "A", (34, 72, 54), (102, 232, 162))
    draw_face_button(img, btn_b[0], btn_b[1], 21.5, "B", (54, 64, 80), (118, 198, 255))
    draw_face_button(img, btn_c[0], btn_c[1], 21.5, "C", (78, 52, 34), (255, 182, 92))

    # --- 5. Callout Boxes ---
    W_TXT = (224, 238, 252)
    M_TXT = (164, 194, 222)

    draw_callout_box(
        img, 28, 110, 340,
        "L SHOULDER  (Grenade / Alt Fire)",
        [
            ("On-Foot:  Throw Frag / Plasma Grenade", W_TXT),
            ("Vehicle:  Alt Fire (Banshee Rod / Coax)", M_TXT),
        ],
        (92, 198, 255), anchor=(368, 140), elbow=(492, 140), target=(cx - 182, cy - 110),
    )
    draw_callout_box(
        img, 28, 290, 340,
        "8-WAY FLOATING D-PAD",
        [
            ("On-Foot:  Move Forward / Back / Strafe", (144, 238, 186)),
            ("Vehicle:  Throttle / Reverse / Steer", W_TXT),
            ("Hold START:  Select Radial Wheel Wedge", M_TXT),
        ],
        (96, 226, 162), anchor=(368, 340), elbow=(460, 340), target=(dpad_cx - 48, dpad_cy),
    )
    draw_callout_box(
        img, 28, 514, 340,
        "START BUTTON  (Wheel + Chords)",
        [
            ("Tap:         Pause Menu", W_TXT),
            ("Hold 200ms:  8-Wedge Radial Action Wheel", (255, 214, 120)),
            ("START+Btn:   Instant Action Chords", M_TXT),
        ],
        (242, 194, 88), anchor=(368, 566), elbow=(700, 566), target=(start_cx, start_cy + 14),
    )

    draw_callout_box(
        img, 1032, 110, 340,
        "R SHOULDER  (Fire Weapon)",
        [
            ("On-Foot:  Fire Weapon (Auto-reloads empty)", W_TXT),
            ("Vehicle:  Primary Fire (Chaingun/Cannon)", M_TXT),
        ],
        (255, 118, 96), anchor=(1032, 140), elbow=(910, 140), target=(cx + 182, cy - 110),
    )
    draw_callout_box(
        img, 1032, 232, 340,
        "X / Y / Z / B  (Look & Aim Diamond)",
        [
            ("Y = Look Up      |   B = Look Down", (134, 224, 255)),
            ("X = Turn Left    |   Z = Turn Right", W_TXT),
            ("Chords: START+Y Zoom | +X Gren | +Z Crouch", M_TXT),
        ],
        (118, 198, 255), anchor=(1032, 286), elbow=(956, 286), target=(btn_z[0] + 18, btn_z[1]),
    )
    draw_callout_box(
        img, 1032, 384, 340,
        "C BUTTON  (Dedicated Melee)",
        [
            ("On-Foot:  Instant Melee Strike (All 10 Guns)", W_TXT),
            ("Chord:    START + C  =  Switch Weapon", (255, 196, 118)),
            ("Vehicle:  E-Brake / Hover Boost", M_TXT),
        ],
        (255, 182, 92), anchor=(1032, 426), elbow=(962, 426), target=(btn_c[0] + 22, btn_c[1] + 2),
    )
    draw_callout_box(
        img, 1032, 536, 340,
        "A BUTTON  (Dedicated Jump)",
        [
            ("On-Foot:  Jump", W_TXT),
            ("Chord:    START + A  =  Reload / Use / Board", (144, 238, 186)),
        ],
        (102, 232, 162), anchor=(1032, 574), elbow=(834, 574), target=(btn_a[0] + 6, btn_a[1] + 22),
    )

    draw_bottom_cards(img, [
        ("ON-FOOT COMBAT", (104, 206, 255), [
            "D-Pad: Move / Strafe   |   X / Y / Z / B: Look & Aim",
            "R: Fire   •   L: Throw Grenade   •   A: Jump   •   C: Melee",
            "Empty magazines auto-reload automatically if reserve ammo > 0",
        ]),
        ("INSTANT START + BUTTON CHORDS", (118, 232, 174), [
            "START + A: Reload / Use / Board / Exit Vehicle",
            "START + C: Switch Weapon   •   START + X: Switch Grenade",
            "START + Y: Cycle Zoom (2x / 10x)   •   START + Z: Toggle Crouch",
        ]),
        ("HOLD START: 8-WEDGE RADIAL WHEEL", (242, 194, 88), [
            "N: Reload/Use/Board  •  S: Switch Gun  •  W: Swap Gren  •  E: Zoom",
            "NW: Crouch  •  NE: Flashlight  •  SW: Scoreboard  •  SE: Pause",
            "Works independently in both 1P Solo and 2P Split-Screen",
        ]),
    ])

    final = img.resize((W, H), Image.Resampling.LANCZOS)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    final.save(out_path, format="PNG", optimize=True)


def main() -> None:
    p_3d = OUT_DIR / "controller-mk80117-3d-pad.png"
    p_std = OUT_DIR / "controller-mk80116-standard-pad.png"
    render_mk80117(p_3d)
    render_mk80116(p_std)
    print(f"Wrote {p_3d} ({p_3d.stat().st_size:,} B)")
    print(f"Wrote {p_std} ({p_std.stat().st_size:,} B)")


if __name__ == "__main__":
    main()
