# /// script
# requires-python = ">=3.12,<3.14"
# dependencies = ["manifold3d", "numpy", "matplotlib"]
# ///
"""Snap-fit case for the Elecrow ESP32-C3 Mini (DES01655M), no pin headers.

Run:  uv run build_case.py
Writes treadlink-c3-case.3mf (base and lid, laid out for printing) and preview.png.

Board coordinates, seen from the component side with USB at the top:
    x  = mm from the left edge
    yb = mm from the USB edge, towards the buttons
Positions are read from Elecrow's dimension drawing.
"""
import zipfile
from pathlib import Path

import numpy as np
from manifold3d import CrossSection, JoinType, Manifold

# Board
BOARD_W, BOARD_L = 21.6, 25.2
BOARD_R = 3.2                      # corner radius
PCB_T = 1.6                        # assumed: measure it. A thinner board seats, but rattles
USB_X, USB_W, USB_H = 10.8, 9.0, 3.3
USB_OVERHANG = 1.33                # socket sticks out past the board edge
LED = (17.3, 3.6)                  # RGB status LED
PWR_LED = (4.4, 3.6)               # power LED, always on
BUTTONS = [(5.3, 23.3), (16.1, 23.3)]  # BOOT, RESET

# Case
CLEAR = 0.25                       # gap around the board
WALL = 2.2
FLOOR_T = TOP_T = 1.2
UNDER_GAP = 1.2                    # room for solder stubs under the board
ABOVE_H = 4.4                      # room above the PCB (6 mm from its underside)
CAV_R = 2.5                        # below the board's corner radius, so it cannot bind

# Snap joint: the lid lip sits inside the base wall (long sides and button end)
LIP_T, LIP_H, LIP_GAP = 0.84, 2.2, 0.15
RIDGE, RIDGE_L = 0.45, 6.0         # catch = RIDGE - LIP_GAP
SLOT_H, SLOT_L = 0.6, 16.0         # slot that frees a strip of lip to bend sideways

LED_D = 3.0
PWR_D = 2.0
BTN_D = 2.4                        # press with a pen tip or paperclip

PCB_BOT = FLOOR_T + UNDER_GAP
PCB_TOP = PCB_BOT + PCB_T
LID_IN = PCB_TOP + ABOVE_H
HEIGHT = LID_IN + TOP_T
SPLIT = PCB_TOP + 1.5              # where base meets lid
EPS = 0.01
SEG = 64


def Y(yb):
    """Board yb -> model Y (USB end at +Y, so nothing is mirrored)."""
    return BOARD_L - yb


def box(x0, y0, z0, x1, y1, z1):
    return Manifold.cube([x1 - x0, y1 - y0, z1 - z0]).translate([x0, y0, z0])


def rounded(x0, y0, x1, y1, r):
    core = CrossSection.square([x1 - x0 - 2 * r, y1 - y0 - 2 * r]).translate([x0 + r, y0 + r])
    return core.offset(r, JoinType.Round, quality=SEG)


def cav(grow=0.0):
    return rounded(-CLEAR - grow, -CLEAR - grow,
                   BOARD_W + CLEAR + grow, BOARD_L + CLEAR + grow, CAV_R + grow)


def slab(section, z0, z1):
    return section.extrude(z1 - z0).translate([0, 0, z0])


def cyl(x, y, z0, z1, d):
    return Manifold.cylinder(z1 - z0, d / 2, d / 2, SEG).translate([x, y, z0])


def lip_zone(yb):
    """Keeps the snap joint away from the USB end wall (everything beyond board yb)."""
    return box(-10, -10, -1, BOARD_W + 10, Y(yb), HEIGHT + 1)


def side_ridge(side, depth, length):
    """Triangular bar on a long side, starting at the lip's outer face."""
    x = -CLEAR - LIP_T if side < 0 else BOARD_W + CLEAR + LIP_T
    z = SPLIT - LIP_H + 0.55
    y0, y1 = BOARD_L / 2 - length / 2, BOARD_L / 2 + length / 2
    root = x - side * 0.02
    pts = [(px, py, pz) for py in (y0, y1)
           for px, pz in ((root, z - depth), (root, z + depth), (x + side * depth, z))]
    return Manifold.hull_points(pts)


def usb_cut(z0):
    """Window through the USB wall plus a shallow recess for the plug's plastic body."""
    face = BOARD_L + CLEAR + WALL
    window = box(USB_X - USB_W / 2 - 0.25, BOARD_L - 3, z0,
                 USB_X + USB_W / 2 + 0.25, face + 1, PCB_TOP + USB_H + 0.45)
    zc = PCB_TOP + USB_H / 2
    depth = CLEAR + WALL - USB_OVERHANG - 0.07  # floor sits just outside the socket face
    recess = box(USB_X - 6.25, face - depth, zc - 3.5, USB_X + 6.25, face + 1, zc + 3.5)
    return window + recess


def text(label, cx, yb, size):
    from matplotlib.font_manager import FontProperties
    from matplotlib.textpath import TextPath

    path = TextPath((0, 0), label, size=size, prop=FontProperties(family="DejaVu Sans", weight="bold"))
    polys = [p[:-1] for p in path.to_polygons() if len(p) > 3]
    pts = np.vstack(polys)
    mid = (pts.min(0) + pts.max(0)) / 2
    section = CrossSection()
    for poly in polys:  # even-odd fill, so the holes in B, R, a, d and e stay open
        q = poly - mid
        area = np.sum(q[:, 0] * np.roll(q[:, 1], -1) - np.roll(q[:, 0], -1) * q[:, 1])
        ring = CrossSection([q if area > 0 else q[::-1]])
        section = (section - ring) + (ring - section)
    return slab(section.translate([cx, Y(yb)]), HEIGHT - 0.4, HEIGHT + 1)


def make_base():
    base = slab(cav(WALL), 0, SPLIT) - slab(cav(), FLOOR_T, SPLIT + 1)
    # rebate that receives the lid lip
    base -= slab(cav(LIP_T + LIP_GAP), SPLIT - LIP_H - 0.2, SPLIT + 1) ^ lip_zone(2.5)
    for s in (-1, 1):
        base -= side_ridge(s, RIDGE + 0.1, RIDGE_L + 0.6)
    base -= usb_cut(PCB_BOT + 0.7)  # low enough for a 1.0 mm board
    # rails under the long board edges (where the empty pin holes are)
    rails = (box(-CLEAR - EPS, Y(23), FLOOR_T - EPS, 1.2, Y(2), PCB_BOT)
             + box(BOARD_W - 1.2, Y(23), FLOOR_T - EPS, BOARD_W + CLEAR + EPS, Y(2), PCB_BOT))
    return base + rails


def make_lid():
    lid = slab(cav(WALL), SPLIT, HEIGHT) - slab(cav(), SPLIT - 1, LID_IN)
    lid += (slab(cav(LIP_T), SPLIT - LIP_H, SPLIT + EPS)
            - slab(cav(), SPLIT - LIP_H - 1, SPLIT + 1)) ^ lip_zone(3.0)
    y_mid = BOARD_L / 2
    for x0, x1 in ((-CLEAR - LIP_T - EPS, -CLEAR + EPS),
                   (BOARD_W + CLEAR - EPS, BOARD_W + CLEAR + LIP_T + EPS)):
        lid -= box(x0, y_mid - SLOT_L / 2, SPLIT - SLOT_H, x1, y_mid + SLOT_L / 2, SPLIT + 2 * EPS)
    for s in (-1, 1):
        lid += side_ridge(s, RIDGE, RIDGE_L)
    # ribs that hold the board down along the long edges
    # (they hang from the ceiling, clear of the lip so that it can bend)
    lid += box(0.4, Y(20), PCB_TOP + 0.1, 1.4, Y(5), LID_IN + EPS)
    lid += box(BOARD_W - 1.4, Y(20), PCB_TOP + 0.1, BOARD_W - 0.4, Y(5), LID_IN + EPS)
    lid -= usb_cut(SPLIT - LIP_H - 1)
    # countersunk, so the LEDs can be seen at an angle
    for (x, yb), d in ((LED, LED_D), (PWR_LED, PWR_D)):
        lid -= Manifold.cylinder(TOP_T + 2 * EPS, d / 2, d / 2 + 0.9, SEG).translate(
            [x, Y(yb), LID_IN - EPS])
    for x, yb in BUTTONS:
        lid -= cyl(x, Y(yb), LID_IN - 1, HEIGHT + 1, BTN_D)
    lid -= text("PWR", PWR_LED[0], 8.0, 3.4)
    lid -= text("STAT", LED[0], 8.0, 3.4)
    lid -= text("B", BUTTONS[0][0], 19.8, 3.4)
    lid -= text("R", BUTTONS[1][0], 19.8, 3.4)
    lid -= text("mihau", BOARD_W / 2, 12, 3.4)
    # slot at the button end for prying the lid off with a fingernail
    end = Y(BOARD_L) - CLEAR - WALL
    lid -= box(BOARD_W / 2 - 3, end - 1, SPLIT - EPS, BOARD_W / 2 + 3, end + 0.8, SPLIT + 1)
    return lid


def make_board():
    """Simplified board, used only to check that nothing collides."""
    pcb = slab(rounded(0, 0, BOARD_W, BOARD_L, BOARD_R), PCB_BOT, PCB_TOP)
    usb = box(USB_X - USB_W / 2, Y(6), PCB_TOP, USB_X + USB_W / 2, Y(-USB_OVERHANG), PCB_TOP + USB_H)
    parts = pcb + usb
    for x, yb in BUTTONS:
        parts += box(x - 2.2, Y(yb + 1.6), PCB_TOP, x + 2.2, Y(yb - 1.6), PCB_TOP + 2.0)
    parts += box(LED[0] - 1, Y(LED[1] + 1), PCB_TOP, LED[0] + 1, Y(LED[1] - 1), PCB_TOP + 0.9)
    return parts


def write_3mf(path, objects):
    """objects: list of (name, Manifold, (x, y) position on the plate)."""
    resources, items = [], []
    for i, (name, solid, (px, py)) in enumerate(objects, 1):
        mesh = solid.to_mesh()
        verts = "".join(f'<vertex x="{v[0]:.4f}" y="{v[1]:.4f}" z="{v[2]:.4f}"/>'
                        for v in mesh.vert_properties[:, :3])
        tris = "".join(f'<triangle v1="{t[0]}" v2="{t[1]}" v3="{t[2]}"/>' for t in mesh.tri_verts)
        resources.append(f'<object id="{i}" name="{name}" type="model"><mesh><vertices>{verts}'
                         f'</vertices><triangles>{tris}</triangles></mesh></object>')
        items.append(f'<item objectid="{i}" transform="1 0 0 0 1 0 0 0 1 {px} {py} 0"/>')
    model = ('<?xml version="1.0" encoding="UTF-8"?>\n<model unit="millimeter" xml:lang="en-US" '
             'xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02">'
             f'<resources>{"".join(resources)}</resources><build>{"".join(items)}</build></model>')
    types = ('<?xml version="1.0" encoding="UTF-8"?>\n<Types xmlns="http://schemas.openxmlformats.org/'
             'package/2006/content-types"><Default Extension="rels" ContentType="application/'
             'vnd.openxmlformats-package.relationships+xml"/><Default Extension="model" '
             'ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
    rels = ('<?xml version="1.0" encoding="UTF-8"?>\n<Relationships xmlns="http://schemas.openxmlformats.org/'
            'package/2006/relationships"><Relationship Target="/3D/3dmodel.model" Id="rel0" '
            'Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>')
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("[Content_Types].xml", types)
        z.writestr("_rels/.rels", rels)
        z.writestr("3D/3dmodel.model", model)


def on_plate(solid):
    """Move a part so its bounding box starts at the origin."""
    x0, y0, z0 = solid.bounding_box()[:3]
    return solid.translate([-x0, -y0, -z0])


def render(solid, elev, azim, px_per_mm=14):
    """Small depth-buffered orthographic renderer, returns a greyscale image."""
    mesh = solid.to_mesh()
    v = mesh.vert_properties[:, :3].astype(float)
    v -= (v.min(0) + v.max(0)) / 2
    e, a = np.radians(elev), np.radians(azim)
    right = np.array([-np.sin(a), np.cos(a), 0])
    toward = np.array([np.cos(e) * np.cos(a), np.cos(e) * np.sin(a), np.sin(e)])
    up = np.cross(toward, right)
    size = int(42 * px_per_mm)
    xy = np.stack([v @ right, -(v @ up)], 1) * px_per_mm + size / 2
    depth = v @ toward
    img, zbuf = np.ones((size, size)), np.full((size, size), -np.inf)
    light = toward + 0.5 * up - 0.4 * right
    light /= np.linalg.norm(light)
    for t in mesh.tri_verts:
        n = np.cross(v[t[1]] - v[t[0]], v[t[2]] - v[t[0]])
        n /= np.linalg.norm(n) + 1e-12
        (x0, y0), (x1, y1), (x2, y2) = xy[t]
        den = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2)
        if abs(den) < 1e-9 or n @ toward <= 0:
            continue
        xs = np.arange(int(min(x0, x1, x2)), int(max(x0, x1, x2)) + 2).clip(0, size - 1)
        ys = np.arange(int(min(y0, y1, y2)), int(max(y0, y1, y2)) + 2).clip(0, size - 1)
        gx, gy = np.meshgrid(xs, ys)
        w0 = ((y1 - y2) * (gx - x2) + (x2 - x1) * (gy - y2)) / den
        w1 = ((y2 - y0) * (gx - x2) + (x0 - x2) * (gy - y2)) / den
        w2 = 1 - w0 - w1
        z = w0 * depth[t[0]] + w1 * depth[t[1]] + w2 * depth[t[2]]
        hit = (w0 >= -1e-6) & (w1 >= -1e-6) & (w2 >= -1e-6) & (z > zbuf[gy, gx])
        zbuf[gy[hit], gx[hit]] = z[hit]
        img[gy[hit], gx[hit]] = 0.15 + 0.7 * max(n @ light, 0)
    # darken depth steps so edges and shallow lettering stay visible
    d = np.where(np.isfinite(zbuf), zbuf, -20)
    step = np.hypot(*np.gradient(d))
    img[step > 0.12] *= 0.45
    return img


def preview(path, parts):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fig, axes = plt.subplots(2, len(parts), figsize=(14, 10))
    for col, (name, solid) in enumerate(parts):
        for row, (elev, azim) in enumerate([(40, -60), (89.9, -90)]):
            ax = axes[row, col]
            ax.imshow(render(solid, elev, azim), cmap="bone", vmin=0, vmax=1)
            ax.set_axis_off()
        axes[0, col].set_title(name)
    fig.tight_layout()
    fig.savefig(path, dpi=110)


def main():
    here = Path(__file__).resolve().parent
    base, lid, board = make_base(), make_lid(), make_board()

    for name, solid in (("base", base), ("lid", lid)):
        assert solid.status().name == "NoError", (name, solid.status())
        assert len(solid.decompose()) == 1, f"{name} is in {len(solid.decompose())} separate pieces"
    overlaps = {"base/board": base ^ board, "lid/board": lid ^ board, "base/lid": base ^ lid}
    for name, solid in overlaps.items():
        print(f"overlap {name}: {solid.volume():.4f} mm3")
    assert all(s.volume() < 0.01 for s in overlaps.values()), "parts collide"

    base_p = on_plate(base)
    lid_p = on_plate(lid.rotate([180, 0, 0]))  # printed top face down
    write_3mf(here / "treadlink-c3-case.3mf",
              [("base", base_p, (95, 115)), ("lid", lid_p, (135, 115))])
    preview(here / "preview.png",
            [("base (as printed)", base_p), ("lid (as printed)", lid_p), ("lid (from outside)", on_plate(lid))])

    for name, solid in (("base", base_p), ("lid", lid_p)):
        x0, y0, z0, x1, y1, z1 = solid.bounding_box()
        print(f"{name}: {x1 - x0:.1f} x {y1 - y0:.1f} x {z1 - z0:.1f} mm, {solid.volume() / 1000:.2f} cm3")
    print(f"closed case height: {HEIGHT:.1f} mm")


if __name__ == "__main__":
    main()
