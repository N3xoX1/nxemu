#!/usr/bin/env python3
"""Generates the MiiModel system archive (0x0100000000000802) used when no firmware is installed.

Every mesh and texture is drawn here from simple geometry. Only the container layout (table sizes, slot
counts, attribute encodings, texture formats) follows the console's archive, so that games can read it.

Usage: generate.py <output directory>
Writes mii_model_data.h and mii_model_data.cpp.
"""
import math
import os
import struct
import sys
import zlib

SHAPE_GROUPS = [
    ('beard', 4), ('faceline', 12), ('mask', 12), ('hat_normal', 132), ('hat_cap', 132),
    ('forehead_normal', 132), ('forehead_cap', 132), ('hair_normal', 132), ('hair_cap', 132),
    ('glass', 1), ('nose', 18), ('noseline', 18)]
TEXTURE_GROUPS = [
    ('cap', 132), ('eye', 62), ('eyebrow', 24), ('beard', 2), ('wrinkle', 12), ('makeup', 12),
    ('glass', 20), ('mole', 2), ('mouth', 37), ('mustache', 6), ('noseline', 18)]

# Slots that stand for "none" in their category and hold no data.
SHAPE_EMPTY = {
    'beard': {0}, 'nose': {0, 2},
    'hair_normal': {30}, 'hair_cap': {30},
    'forehead_normal': {13, 33, 34, 37, 100, 107, 112, 115, 119, 120},
    'forehead_cap': {13, 33, 37, 79, 91, 100, 107, 112, 115, 119, 120},
}
HAT_SLOTS = {
    'hat_normal': {9, 26, 34, 46, 57, 61, 77, 78, 84, 97, 109, 114, 126, 130},
    'hat_cap': {9, 84, 97, 130},
}
TEXTURE_EMPTY = {'eyebrow': {23}, 'wrinkle': {0}, 'makeup': {0}, 'glass': {0}, 'mole': {0}, 'mustache': {0}}

FMT_BC4, FMT_BC5, FMT_ASTC4 = 3, 4, 6

# Largest uncompressed shape per group. Games may size their buffers from the console's archive, so no shape
# goes past these.
SHAPE_BUDGET = {
    False: dict(beard=0x6fa, faceline=0xbf0, mask=0x9f8, hat_normal=0x10f0, hat_cap=0x390,
                forehead_normal=0x6d0, forehead_cap=0x420, hair_normal=0x23b8, hair_cap=0x1f70,
                glass=0x4c, nose=0x33c, noseline=0xe4),
    True: dict(beard=0xa4a, faceline=0x18c4, mask=0x12dc, hat_normal=0x6088, hat_cap=0x684,
               forehead_normal=0x1b78, forehead_cap=0xd0c, hair_normal=0x10872, hair_cap=0xb23c,
               glass=0x4c, nose=0xb82, noseline=0xe4),
}

# Texture sizes per group: mid, low, format.
TEX_SIZES = {
    'cap': ((8, 8), (8, 8), FMT_BC4),
    'eye': ((152, 128), (76, 64), FMT_ASTC4),
    'eyebrow': ((144, 128), (72, 64), FMT_BC4),
    'beard': ((64, 128), (32, 64), FMT_BC4),
    'wrinkle': ((64, 128), (32, 64), FMT_BC4),
    'makeup': ((64, 128), (32, 64), FMT_ASTC4),
    'glass': ((256, 256), (128, 128), FMT_BC5),
    'mole': ((64, 64), (32, 32), FMT_BC4),
    'mouth': ((176, 128), (88, 64), FMT_ASTC4),
    'mustache': ((128, 256), (64, 128), FMT_BC4),
    'noseline': ((128, 128), (64, 64), FMT_BC4),
}


def align(value, alignment):
    return (value + alignment - 1) // alignment * alignment


def ceil_div(a, b):
    return (a + b - 1) // b


def norm(v):
    length = math.sqrt(sum(c * c for c in v)) or 1.0
    return tuple(c / length for c in v)


def smooth(t):
    t = max(0.0, min(1.0, t))
    return t * t * (3 - 2 * t)


# Meshes

class Mesh:
    def __init__(self):
        self.p, self.n, self.uv, self.t, self.idx = [], [], [], [], []

    def add(self, p, n, uv=(0.0, 0.0), t=(1.0, 0.0, 0.0)):
        self.p.append(p)
        self.n.append(n)
        self.uv.append(uv)
        self.t.append(t)
        return len(self.p) - 1

    def tri(self, a, b, c):
        self.idx += [a, b, c]

    def merge(self, other):
        base = len(self.p)
        self.p += other.p
        self.n += other.n
        self.uv += other.uv
        self.t += other.t
        self.idx += [i + base for i in other.idx]


def grid(mesh, rows, cols, point, uv=None, tangent=None, flip=False):
    """Adds a (rows+1)x(cols+1) patch of point(s, t); normals come from finite differences."""
    ids = []
    for i in range(rows + 1):
        row = []
        for j in range(cols + 1):
            s, t = i / rows, j / cols
            e = 1e-3
            ds = [a - b for a, b in zip(point(min(1, s + e), t), point(max(0, s - e), t))]
            dt = [a - b for a, b in zip(point(s, min(1, t + e)), point(s, max(0, t - e)))]
            n = norm((ds[1] * dt[2] - ds[2] * dt[1], ds[2] * dt[0] - ds[0] * dt[2], ds[0] * dt[1] - ds[1] * dt[0]))
            if flip:
                n = tuple(-c for c in n)
            row.append(mesh.add(point(s, t), n, uv(s, t) if uv else (0.0, 0.0), tangent(s, t) if tangent else norm(dt)))
        ids.append(row)
    for i in range(rows):
        for j in range(cols):
            a, b, c, d = ids[i][j], ids[i][j + 1], ids[i + 1][j], ids[i + 1][j + 1]
            if flip:
                mesh.tri(a, b, c)
                mesh.tri(c, b, d)
            else:
                mesh.tri(a, c, b)
                mesh.tri(b, c, d)
    return ids


def lerp_table(table, y):
    """Catmull-Rom spline through (y, value) nodes, clamped at both ends."""
    if y <= table[0][0]:
        return table[0][1]
    if y >= table[-1][0]:
        return table[-1][1]
    for k in range(len(table) - 1):
        (y1, v1), (y2, v2) = table[k], table[k + 1]
        if y <= y2:
            v0 = table[k - 1][1] if k > 0 else v1 - (v2 - v1)
            v3 = table[k + 2][1] if k + 2 < len(table) else v2 + (v2 - v1)
            t = (y - y1) / (y2 - y1)
            return 0.5 * (2 * v1 + (v2 - v0) * t + (2 * v0 - 5 * v1 + 4 * v2 - v3) * t * t + (3 * v1 - v0 - 3 * v2 + v3) * t ** 3)
    return table[-1][1]


def dome(table, y_from, top):
    """Replaces the nodes above y_from with an elliptical cap closing at top."""
    base = lerp_table(table, y_from)
    nodes = [n for n in table if n[0] < y_from] + [(y_from, base)]
    for k in range(1, 7):
        y = y_from + (top - y_from) * k / 6
        nodes.append((y, max(0.5, base * math.sqrt(max(0.0, 1 - ((y - y_from) / (top - y_from)) ** 2)))))
    return nodes


class Head:
    """Head outline per height y: half-width, front depth and back depth. The face looks to +z, the chin is near
    y = 0."""
    TOP = 67.0

    def __init__(self, jaw=1.0, chin=1.0, cheek=1.0, chin_y=0.0):
        width = [(chin_y + 0, 8.0 * chin), (chin_y + 5, 14.5 * jaw), (chin_y + 10, 19.0 * jaw),
                 (16, 22.5 * jaw * cheek), (28, 26.0 * cheek), (44, 27.0), (52, 25.5),
                 (58, 21.0), (63, 14.0), (self.TOP, 0.5)]
        front = [(chin_y + 0, 15.5), (chin_y + 4, 16.5), (chin_y + 8, 19.6), (14, 22.2), (22, 24.0),
                 (30, 24.6), (44, 24.3), (52, 22.0), (58, 17.5), (63, 10.0), (self.TOP, 0.5)]
        back = [(chin_y + 0, 2.0), (8, 8.0), (16, 15.0), (26, 21.0), (38, 25.0), (48, 25.5), (56, 22.0),
                (62, 15.0), (self.TOP, 0.5)]
        self.width = dome(width, 48.0, self.TOP)
        self.front = dome(front, 46.0, self.TOP)
        self.back = dome(back, 44.0, self.TOP)
        self.bottom = chin_y

    def point(self, y, phi, grow=0.0):
        """phi: 0 front, +pi/2 the +x side, pi back."""
        a = lerp_table(self.width, y) + grow
        f = lerp_table(self.front, y) + grow
        b = lerp_table(self.back, y) + grow
        c, s = math.cos(phi), math.sin(phi)
        depth = f if c >= 0 else b
        k = 2.4  # superellipse, fuller than an ellipse
        sx = math.copysign(abs(s) ** (2 / k), s)
        cz = math.copysign(abs(c) ** (2 / k), c)
        return (a * sx, y, depth * cz)


HEADS = [Head(jaw=j, chin=c, cheek=k, chin_y=cy) for j, c, k, cy in [
    (1.0, 1.0, 1.0, 0.0), (1.08, 1.3, 1.0, 0.0), (0.92, 0.8, 1.0, 0.5), (1.15, 1.6, 1.03, 0.0),
    (0.95, 0.9, 0.97, -1.0), (1.0, 1.2, 1.05, -0.5), (0.9, 0.7, 0.95, 1.0), (1.12, 1.4, 1.0, 0.5),
    (1.0, 0.9, 1.02, -1.5), (1.05, 1.1, 0.98, 0.0), (0.97, 1.0, 1.0, 0.8), (1.1, 1.5, 1.04, -0.8)]]


def faceline_mesh(head, segs):
    m = Mesh()
    rows, cols = max(3, int(9 * segs)), max(8, int(16 * segs))
    y0, y1 = head.bottom, 50.0

    def pt(s, t):
        return head.point(y0 + (y1 - y0) * s, -math.pi + 2 * math.pi * t)

    def uv(s, t):
        return (2 * t, (y1 - pt(s, t)[1]) / (y1 - y0))
    grid(m, rows, cols, pt, uv, flip=True)
    # Close the underside of the jaw so the inside of the head never shows.
    centre = m.add((0.0, y0 + 0.5, 6.0), (0.0, -1.0, 0.0), (1.0, 1.0))
    ring = []
    for j in range(cols + 1):
        p = pt(0, j / cols)
        ring.append(m.add(p, norm((p[0] * 0.3, -1.0, (p[2] - 6.0) * 0.3)), (2 * j / cols, 1.0)))
    for j in range(cols):
        m.tri(centre, ring[j + 1], ring[j])
    return m


def mask_mesh(head, segs):
    """The face texture is projected straight on. The mesh covers only the face so its rows follow the chin
    closely, and it floats a little above the head."""
    m = Mesh()
    rows, cols = max(8, int(14 * segs)), max(6, int(10 * segs))
    ya, yb = head.bottom - 1.0, 60.0
    xa = 29.0

    def pt(s, t):
        y = yb - (yb - ya) * s
        x = -xa + 2 * xa * t
        yy = min(max(y, head.bottom), Head.TOP - 6)
        a = lerp_table(head.width, yy)
        f = lerp_table(head.front, yy)
        r = min(abs(x) / max(a, 1e-3), 1.6)
        z = f * (1 - r ** 2.4) ** (1 / 2.4) if r <= 1.0 else -(r - 1.0) * 30.0
        if y < head.bottom:
            z -= (head.bottom - y) * 0.6
        return (x, y, z + 0.8)

    def uv(s, t):
        return (0.5 + (-xa + 2 * xa * t) / 100.2, (80.5 - (yb - (yb - ya) * s)) / 100.2)
    grid(m, rows, cols, pt, uv)
    return m


def forehead_mesh(head, segs):
    m = Mesh()
    rows, cols = max(2, int(5 * segs)), max(6, int(16 * segs))

    def pt(s, t):
        return head.point(46.0 + (Head.TOP - 46.0) * s, -math.pi + 2 * math.pi * t)
    grid(m, rows, cols, pt, lambda s, t: (2 * t, 0.0), flip=True)
    return m


# Hair styles: front hairline, fringe at -x and +x, sides, back, crown, width, back depth, detail, spikes.
HAIR_SHORT = (50, 44, 44, 22, 8, 70, 30, -38, 3, 0)
HAIR_BUZZ = (58, 54, 54, 26, 12, 68, 27, -34, 1, 0)
HAIR_SPIKY = (54, 48, 48, 24, 10, 72, 30, -38, 5, 7)
HAIR_LONG = (46, 36, 38, -10, -18, 68, 30, -36, 7, 0)
HAIR_BOB = (48, 40, 40, 8, 6, 70, 31, -37, 6, 0)
HAIR_TAIL = (52, 44, 44, 20, 10, 70, 29, -50, 4, 0)
# Hair types that fall below the ears get one of the long styles.
HAIR_LONG_TYPES = {0, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15, 16, 17, 20, 21, 22, 24, 25, 27, 29, 42, 53, 58, 60,
                   61, 63, 64, 71, 72, 73, 74, 75, 77, 79, 82, 83, 84, 85, 87, 90, 93, 94, 95, 96, 98, 99, 100, 101,
                   102, 105, 106, 108, 110, 112, 116, 117, 120, 123, 124, 125, 128, 129, 130, 131}
# The hair types of the six default Miis each get a different style.
HAIR_DEFAULTS = {68: HAIR_SPIKY, 55: HAIR_BUZZ, 33: HAIR_SHORT, 24: HAIR_LONG, 14: HAIR_BOB, 12: HAIR_TAIL}


def hair_style(index):
    if index in HAIR_DEFAULTS:
        return HAIR_DEFAULTS[index]
    if index in HAIR_LONG_TYPES:
        return (HAIR_LONG, HAIR_BOB, HAIR_TAIL)[index % 3]
    return (HAIR_SHORT, HAIR_BUZZ, HAIR_SPIKY)[index % 3]


class HairStyle:
    def __init__(self, row):
        front, fringe_left, fringe_right, side, back, crown, width, depth, detail, spikes = row
        self.front = max(front, 51)
        self.fringe = (max(fringe_left, 46), max(fringe_right, 46))
        self.side = side
        self.back = back
        self.crown = crown
        self.width = width
        self.depth = depth
        self.detail = detail
        self.spikes = spikes
        self.tail = depth <= -45
        self.long = side < 15
        self.lift = max(0.0, crown - 71.0)

    def hairline(self, phi):
        """Lowest point of the hair at angle phi."""
        a = abs(phi)
        fringe = self.fringe[0] if phi < 0 else self.fringe[1]
        y = self.front + (fringe - self.front) * smooth(a / 0.55)
        if a > 0.85:
            y += (self.side - y) * smooth((a - 0.85) / 0.75)
        if a > 1.6:
            y += (self.back - y) * smooth((a - 1.6) / (math.pi - 1.6))
        return y

    def thickness(self, phi):
        """How far the hair stands off the scalp."""
        c = math.cos(phi)
        scale = 0.45 + 0.55 * min(1.0, self.detail / 6.0)
        front = 2.0
        side = 2.6 + max(0.0, self.width - 27.0) * 0.85
        back = 3.0 + max(0.0, -self.depth - 30.0) * 0.6
        g = (front * c * c + side * (1 - c * c)) if c >= 0 else (back * c * c + side * (1 - c * c))
        return g * scale


def ellipsoid(mesh, centre, radii, segs):
    cx, cy, cz = centre
    rx, ry, rz = radii

    def pt(s, t):
        th, ph = math.pi * s, 2 * math.pi * t
        return (cx + rx * math.sin(th) * math.sin(ph), cy + ry * math.cos(th), cz + rz * math.sin(th) * math.cos(ph))
    part = Mesh()
    grid(part, max(3, int(6 * segs)), max(6, int(10 * segs)), pt,
         tangent=lambda s, t: (math.cos(2 * math.pi * t), 0.0, -math.sin(2 * math.pi * t)))
    mesh.merge(part)


def hair_mesh(head, index, segs, cap):
    m = Mesh()
    st = HairStyle(hair_style(index))
    locks = 12
    cols = max(2 * locks, int(48 * segs) // (2 * locks) * (2 * locks))
    rows = max(4, int(12 * segs))
    centre = (0.0, 36.0, -1.0)
    lock_depth = 2.0 + 0.4 * min(st.detail, 8)
    top_y = 60.0 if cap else Head.TOP

    def phi_of(t):
        return -math.pi + 2 * math.pi * t

    def low(phi):
        # Below y 34 the edge dips into rounded locks.
        y = st.hairline(phi)
        k = abs(math.sin(locks * phi / 2))
        return y - lock_depth * smooth((34.0 - y) / 10.0) * (1 - k) ** 2

    def surface(s, t, grow):
        phi = phi_of(t)
        y0 = low(phi)
        y = y0 + (top_y - y0) * (s ** 0.8)
        # Long hair hangs straight below the ears; short hair follows the skull down to the nape.
        yy = max(y, 26.0) if st.long else max(y, head.bottom + 3.0)
        p = head.point(min(yy, Head.TOP), phi)
        n = norm((p[0] - centre[0], max(0.0, p[1] - centre[1]) * 1.3, p[2] - centre[2]))
        g = grow * st.thickness(phi)
        crown = grow * (2.6 + 0.5 * st.width / 30.0)
        g += (crown - g) * smooth((s - 0.55) / 0.45)
        if st.long and y < 26.0:
            g *= 1.0 + 0.25 * (26.0 - y) / 30.0
        if not st.long and y < 30.0:
            g *= 0.45 + 0.55 * smooth((y - 4.0) / 26.0)
        lift = 0.0 if cap else st.lift * smooth((s - 0.5) / 0.5) * max(0.0, math.cos(phi))
        bump = 0.35 * math.sin(5 * phi) * math.sin(math.pi * s) * grow
        if st.spikes and not cap:
            bump += 3.0 * grow * max(0.0, math.sin(st.spikes * phi)) ** 2 * smooth((s - 0.35) / 0.4)
        return (p[0] + n[0] * (g + bump), y + n[1] * (g + bump) + lift, p[2] + n[2] * (g + bump))

    def tangent(s, t):
        return (math.cos(phi_of(t)), 0.0, -math.sin(phi_of(t)))
    grid(m, rows, cols, lambda s, t: surface(s, t, 1.0), tangent=tangent, flip=True)

    # A lip rolls the edge back to the scalp so the hair reads as thick.
    def lip_pt(s, t):
        a = surface(0.0, t, 1.0)
        b = surface(0.0, t, 0.15)
        return (a[0] + (b[0] - a[0]) * s, a[1] + (b[1] - a[1]) * s + 1.2 * math.sin(math.pi * s), a[2] + (b[2] - a[2]) * s)
    lip = Mesh()
    grid(lip, 1, cols, lip_pt, tangent=tangent)
    m.merge(lip)
    if st.long:
        # The inside of hair hanging below the face, seen between the hair and the neck.
        inner = Mesh()
        grid(inner, max(2, rows // 2), cols, lambda s, t: surface(s * 0.6, t, 0.15), tangent=tangent)
        m.merge(inner)
    if st.tail and not cap:
        bottom = max(min(st.back, 30.0), -12.0)
        ellipsoid(m, (0.0, (44.0 + bottom) / 2, st.depth + 15.0), (6.0, (48.0 - bottom) / 2 + 2.0, 6.5), segs)
    return m


def hat_mesh(head, segs):
    m = Mesh()
    rows, cols = max(2, int(6 * segs)), max(4, int(16 * segs))

    def pt(s, t):
        y = 56.0 + (Head.TOP + 6 - 56.0) * s
        p = head.point(min(y, Head.TOP), -math.pi + 2 * math.pi * t, 6.0)
        return (p[0], y, p[2])
    grid(m, rows, cols, pt, lambda s, t: (t, s), flip=True)
    return m


def nose_mesh(size, segs):
    """A rounded bump whose back half sinks into the face."""
    m = Mesh()
    rx, ry, rz = 4.2 * size, 6.5 * size, 7.0 * size

    def pt(s, t):
        th = math.pi * s
        ph = -math.pi / 2 + math.pi * t
        return (rx * math.sin(th) * math.sin(ph), 3.0 * size + ry * math.cos(th), rz * math.sin(th) * math.cos(ph) - 1.5)
    grid(m, max(3, int(6 * segs)), max(4, int(8 * segs)), pt, lambda s, t: (0.0, 1.0))
    return m


def quad_mesh(hw, hh, u0, u1, v0, v1):
    m = Mesh()
    a = m.add((hw, -hh, 0.0), (0.0, 0.0, 1.0), (u1, v1))
    b = m.add((hw, hh, 0.0), (0.0, 0.0, 1.0), (u1, v0))
    c = m.add((-hw, -hh, 0.0), (0.0, 0.0, 1.0), (u0, v1))
    d = m.add((-hw, hh, 0.0), (0.0, 0.0, 1.0), (u0, v0))
    m.tri(a, b, c)
    m.tri(c, b, d)
    return m


def beard_mesh(head, kind, segs):
    m = Mesh()
    top = [14.0, 22.0, 30.0][kind % 3]
    span = [0.7, 1.1, 1.5][kind % 3]

    def pt(s, t):
        y = head.bottom - 3 + (top - head.bottom + 3) * s
        return head.point(max(y, head.bottom), -span + 2 * span * t, 1.6 + 2.5 * (1 - s))
    grid(m, max(2, int(5 * segs)), max(4, int(10 * segs)), pt, lambda s, t: (t, s), flip=True)
    return m


def pack_snorm10(v, w=1):
    out = 0
    for i, c in enumerate(v):
        out |= (int(round(max(-1.0, min(1.0, c)) * 511)) & 1023) << (10 * i)
    return out | (w << 30)


def encode_shape(mesh, attrs):
    """attrs enables (position, normal, uv, tangent, colour). Returns the raw data, its table fields and the
    bounding box."""
    n = len(mesh.p)
    blobs = [
        b''.join(struct.pack('<4e', *p, 1.0) for p in mesh.p),
        b''.join(struct.pack('<I', pack_snorm10(norm(v))) for v in mesh.n),
        b''.join(struct.pack('<2e', *uv) for uv in mesh.uv) if attrs[2] else b'',
        b''.join(struct.pack('<4b', *[int(round(c * 127)) for c in norm(t)], 127) for t in mesh.t) if attrs[3] else b'',
        bytes([0, 255, 0, 255]) * n if attrs[4] else b'',
    ]
    raw = bytearray()
    offsets, sizes = [], []
    for blob in blobs:
        if blob:
            raw += bytes(align(len(raw), 8) - len(raw))
            offsets.append(len(raw))
            sizes.append(len(blob))
            raw += blob
        else:
            offsets.append(0)
            sizes.append(0)
    raw += bytes(align(len(raw), 8) - len(raw))
    index_offset = len(raw)
    index = struct.pack('<%dH' % len(mesh.idx), *mesh.idx)
    raw += index
    xs, ys, zs = zip(*mesh.p)
    bbox = (min(xs), min(ys), min(zs), max(xs), max(ys), max(zs))
    return bytes(raw), offsets + sizes + [index_offset, len(index)], bbox


def fitted(build, budget, attrs, q):
    """Lowers the tessellation until the shape fits its budget."""
    while True:
        raw, fields, bbox = encode_shape(build(q), attrs)
        if len(raw) <= budget or q < 0.05:
            assert len(raw) <= budget, (len(raw), budget)
            return raw, fields, bbox
        q *= 0.9


def shape_entry(group, i, base):
    """Returns (build, attributes, cache key) for one slot, or None for an empty one."""
    attrs = (1, 1, 1, 0, 0)
    if group in HAT_SLOTS:
        if i not in HAT_SLOTS[group]:
            return None
        return (lambda q: hat_mesh(base, q)), attrs, (group,)
    if i in SHAPE_EMPTY.get(group, set()):
        return None
    if group == 'beard':
        return (lambda q: beard_mesh(base, i - 1, q)), attrs, (group, i)
    if group == 'faceline':
        return (lambda q: faceline_mesh(HEADS[i % 3], q)), attrs, (group, i % 3)
    if group == 'mask':
        return (lambda q: mask_mesh(HEADS[i % 3], q)), attrs, (group, i % 3)
    if group.startswith('forehead'):
        return (lambda q: forehead_mesh(base, q)), attrs, (group,)
    if group.startswith('hair'):
        return (lambda q: hair_mesh(base, i, q, group == 'hair_cap')), (1, 1, 0, 1, 1), (group, hair_style(i))
    if group == 'glass':
        return (lambda q: quad_mesh(30.0, 15.0, 0.0, 2.0, 0.0, 1.0)), attrs, (group,)
    if group == 'nose':
        return (lambda q: nose_mesh(0.75 + 0.08 * (i % 3), q)), attrs, (group, i % 3)
    return (lambda q: quad_mesh(5.0, 8.0, 0.25, 0.75, 0.1, 0.9)), attrs, (group,)


def build_shape_file(high):
    base = Head()
    budget = SHAPE_BUDGET[high]
    entries = [(group, shape_entry(group, i, base)) for group, count in SHAPE_GROUPS for i in range(count)]
    table_end = 0x6c + len(entries) * 88 + 132 * 72 + 12 * 36
    table, data = bytearray(), bytearray()
    max_sizes, cache, blobs = {}, {}, {}
    for group, entry in entries:
        if entry is None:
            table += bytes(88)
            continue
        build, attrs, key = entry
        if key not in cache:
            quality = (0.75 if high else 1.2) if group.startswith('hair') else 2.0
            cache[key] = fitted(build, budget[group], attrs, quality)
        raw, fields, bbox = cache[key]
        if raw not in blobs:
            compressed = zlib.compress(raw, 9)
            blobs[raw] = (table_end + len(data), len(compressed))
            data += compressed
        offset, compressed_size = blobs[raw]
        table += struct.pack('<III', offset, len(raw), compressed_size) + bytes([6, 8, 0, 0])
        table += struct.pack('<12I', *fields) + struct.pack('<6f', *bbox)
        max_sizes[group] = max(max_sizes.get(group, 0), len(raw))
    transforms = bytearray()
    for _ in range(132):
        # Per hair type: front, side and top accessory positions (translation, rotation).
        transforms += struct.pack('<18f', 0.0, 68.0, 14.0, 0.17, 0.0, 0.0, -23.0, 58.0, 0.0, 0.0, 0.0, 0.79,
                                  0.0, 73.0, -14.0, -0.44, 0.0, 0.0)
    for head in HEADS:
        # Per faceline: hair, nose and beard positions.
        transforms += struct.pack('<9f', 0.0, 0.0, 0.0, 0.0, 24.5, 25.5, 0.0, head.bottom, 1.0)
    header = b'NFSR' + struct.pack('<II', 1, table_end + len(data))
    header += struct.pack('<12I', *[align(max_sizes.get(g, 0x100), 4) for g, _ in SHAPE_GROUPS])
    header += struct.pack('<12I', *[4] * 12)
    assert len(header + table + transforms) == table_end
    return header + table + transforms + data


# Textures

def block_height(rows):
    bh = 16
    while bh > 1 and (8 * bh) // 2 >= rows:
        bh //= 2
    return bh


def swizzle(linear, wbytes, rows):
    """Tegra block-linear layout."""
    bh = block_height(rows)
    gx, gy = ceil_div(wbytes, 64), ceil_div(rows, 8 * bh)
    out = bytearray(gx * gy * 512 * bh)
    for y in range(rows):
        for x in range(wbytes):
            g = (y // (8 * bh)) * 512 * bh * gx + (x // 64) * 512 * bh + ((y % (8 * bh)) // 8) * 512
            a = g + ((x % 64) // 32) * 256 + ((y % 8) // 2) * 64 + ((x % 32) // 16) * 32 + (y % 2) * 16 + (x % 16)
            out[a] = linear[y * wbytes + x]
    return bytes(out)


def bc4_block(vals):
    hi, lo = max(vals), min(vals)
    if hi == lo:
        return bytes([hi, lo, 0, 0, 0, 0, 0, 0])
    palette = [hi, lo] + [((6 - i) * hi + (i + 1) * lo) // 7 for i in range(6)]
    bits = 0
    for i, v in enumerate(vals):
        bits |= min(range(8), key=lambda k: abs(palette[k] - v)) << (3 * i)
    return bytes([hi, lo]) + bits.to_bytes(6, 'little')


def block_values(chan, w, h, bx, by):
    return [chan[min(by * 4 + i // 4, h - 1)][min(bx * 4 + i % 4, w - 1)] for i in range(16)]


def encode_bc4(chan, w, h):
    return b''.join(bc4_block(block_values(chan, w, h, bx, by)) for by in range(ceil_div(h, 4)) for bx in range(ceil_div(w, 4)))


def encode_bc5(r, g, w, h):
    return b''.join(bc4_block(block_values(chan, w, h, bx, by))
                    for by in range(ceil_div(h, 4)) for bx in range(ceil_div(w, 4)) for chan in (r, g))


def astc_block(px):
    """16 RGBA pixels: one partition, LDR RGBA direct endpoints (CEM 12), 4x4 grid of 2-bit weights."""
    if all(p == px[0] for p in px):
        r, g, b, a = (c * 257 for c in px[0])
        return bytes([0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]) + struct.pack('<4H', r, g, b, a)
    best = (-1, 0, 0)
    for i in range(16):
        for j in range(i + 1, 16):
            dist = sum((x - y) ** 2 for x, y in zip(px[i], px[j]))
            if dist > best[0]:
                best = (dist, i, j)
    e0, e1 = list(px[best[1]]), list(px[best[2]])
    if sum(e1[:3]) < sum(e0[:3]):
        e0, e1 = e1, e0
    axis = [b - a for a, b in zip(e0, e1)]
    length = sum(c * c for c in axis) or 1
    weights = [max(0, min(3, int(round(sum((c - o) * d for c, o, d in zip(p, e0, axis)) / length * 3)))) for p in px]
    bits = 0b10 | (2 << 5)  # block mode: 4x4 weight grid, 4 weight levels, one plane
    bits |= 12 << 13
    pos = 17
    for v in (e0[0], e1[0], e0[1], e1[1], e0[2], e1[2], e0[3], e1[3]):
        bits |= v << pos
        pos += 8
    weight_bits = 0
    for i, wv in enumerate(weights):
        weight_bits |= wv << (2 * i)
    for i in range(32):
        if (weight_bits >> i) & 1:
            bits |= 1 << (127 - i)
    return bits.to_bytes(16, 'little')


def encode_astc(rgba, w, h):
    return b''.join(astc_block([tuple(p) for p in block_values(rgba, w, h, bx, by)])
                    for by in range(ceil_div(h, 4)) for bx in range(ceil_div(w, 4)))


def raster(w, h, fn, ss=3):
    """fn(u, v) gives channel coverages in 0..1 for u, v in [0, 1]; supersampled."""
    out = []
    for y in range(h):
        row = []
        for x in range(w):
            acc = None
            for sy in range(ss):
                for sx in range(ss):
                    val = fn((x + (sx + 0.5) / ss) / w, (y + (sy + 0.5) / ss) / h)
                    acc = list(val) if acc is None else [a + b for a, b in zip(acc, val)]
            row.append(tuple(int(round(255 * a / (ss * ss))) for a in acc))
        out.append(row)
    return out


def raster_mask(w, h, fn):
    return [[p[0] for p in row] for row in raster(w, h, lambda u, v: (fn(u, v),))]


BLANK, INK = (0.0, 0.0, 0.0, 0.0), (0.0, 0.0, 0.0, 1.0)


def eye_texture(i, w, h):
    """Channels: G white and highlight, B iris colour, A coverage."""
    width = [0.84, 0.78, 0.72, 0.8, 0.66, 0.74][i % 6]
    height = [0.56, 0.5, 0.6, 0.46, 0.52, 0.58, 0.42][i % 7]
    iris_r = [0.22, 0.2, 0.24, 0.19][(i // 3) % 4]
    peak = [0.0, 0.08, -0.06, 0.12, -0.1][(i // 2) % 5]
    aspect = w / h
    right, mid_y = 0.96, 0.52
    cx = right - width / 2
    line = 0.05
    closed = i % 31 == 30

    def fn(u, v):
        x = (u - cx) / (width / 2)  # -1 outer corner, +1 inner corner
        if closed:
            if abs(x) > 1:
                return BLANK
            return (0.0, 0.0, 0.0, 1.0 if abs((v - mid_y) + 0.12 * (1 - x * x)) < line * 0.9 else 0.0)
        if abs(x) >= 1.08:
            return BLANK
        xs = max(-1.0, min(1.0, x))
        bell = math.sqrt(max(0.0, 1 - xs * xs))
        top = mid_y - height / 2 * bell * (1 + peak * xs) - 0.02
        bottom = mid_y + height / 2 * 0.8 * bell
        if not (top - line < v < bottom + line * 0.6 and abs(x) < 1.05):
            return BLANK
        if not (top < v < bottom and abs(x) < 1):
            return INK
        ix, iy = (u - (cx + 0.04)) * aspect, v - (mid_y + 0.01)
        d = math.hypot(ix, iy) / (iris_r * 0.85)
        if math.hypot(ix + iris_r * 0.32, iy + iris_r * 0.36) < iris_r * 0.2:
            return (0.0, 1.0, 0.0, 1.0)
        if d < 0.48:
            return INK
        if d < 1.0:
            return (0.0, 0.0, 1.0, 1.0)
        return (0.0, 1.0, 0.0, 1.0)
    return raster(w, h, fn)


def eyebrow_texture(i, w, h):
    thick = [0.2, 0.16, 0.24, 0.13][i % 4]
    arch = [0.1, 0.04, 0.16, 0.0, 0.08, 0.2][(i // 4) % 6]
    tail = [0.12, 0.2, 0.06][i % 3]

    def fn(u, v):
        # The game rotates brows itself. Drawn level, they look angry, so the inner end (right edge) sits higher.
        x = (0.9 - u) / 0.8
        if not 0 <= x <= 1:
            return 0.0
        centre = 0.5 - arch * math.sin(math.pi * min(1.0, x * 1.2)) + tail * max(0.0, x - 0.6) / 0.4
        return 1.0 if abs(v - centre) < thick / 2 * (1.0 - 0.6 * x ** 1.5) else 0.0
    return raster_mask(w, h, fn)


def mouth_texture(i, w, h):
    """Channels: R lips, G teeth, B inside of the mouth, A coverage."""
    kind = ['smile', 'open', 'smile', 'line', 'grin', 'open', 'small', 'o', 'flat', 'smile'][i % 10]
    half = [0.34, 0.3, 0.38, 0.26][(i // 10) % 4]
    line = 0.06

    def fn(u, v):
        x = (u - 0.5) / half
        y = v - 0.5
        if kind == 'o':
            d = math.hypot((u - 0.5) * w / h / 0.16, y / 0.17)
            if d > 1:
                return BLANK
            return (1.0 if d > 0.62 else 0.0, 0.0, 0.0, 1.0)
        width = 0.55 if kind == 'small' else 1.0
        if abs(x) > width:
            return BLANK
        xn = x / width
        if kind in ('line', 'flat', 'small'):
            curve = {'line': 0.07, 'flat': 0.0, 'small': 0.05}[kind]
            return (0.0, 0.0, 0.0, 1.0 if abs(y - curve * (1 - xn * xn)) < line / 2 else 0.0)
        depth = {'smile': 0.13, 'open': 0.2, 'grin': 0.16}[kind]
        top = -0.03 + 0.02 * xn * xn
        bottom = top + depth * (1 - xn * xn) ** 0.7
        if not (top - line * 0.6 <= y <= bottom + line * 0.6):
            return BLANK
        if y < top or y > bottom:
            return (1.0, 0.0, 0.0, 1.0)
        if kind != 'smile' and y < top + depth * 0.35:
            return (0.0, 0.0, 1.0, 1.0)
        return INK
    return raster(w, h, fn)


def mustache_texture(i, w, h):
    droop = [0.0, 0.1, -0.06, 0.16, 0.05][(i - 1) % 5]
    thick = [0.07, 0.09, 0.05, 0.08, 0.1][(i - 1) % 5]

    def fn(u, v):
        # Only the right half: the game mirrors it.
        x = (u - 0.5) / 0.48
        if not 0 <= x <= 1:
            return 0.0
        return 1.0 if abs(v - 0.5 - droop * x * x) < thick * (1 - 0.55 * x) else 0.0
    return raster_mask(w, h, fn)


def noseline_texture(i, w, h):
    size = [0.16, 0.2, 0.13][i]

    def fn(u, v):
        x, y = (u - 0.5) / size, (v - 0.62) / size
        return 1.0 if abs(y + 0.35 * x * x) < 0.11 and abs(x) < 0.9 else 0.0
    return raster_mask(w, h, fn)


def glass_texture(i, w, h):
    kind = ['rect', 'round', 'oval', 'cat', 'half'][i]
    thick = 0.03

    def fn(u, v):
        x, y = u - 0.5, v - 0.5
        if kind == 'round':
            d = math.hypot(x, y) / 0.36
        elif kind == 'oval':
            d = math.sqrt((x / 0.4) ** 2 + (y / 0.28) ** 2)
        elif kind == 'cat':
            d = max(abs(x) / 0.4, abs(y + 0.08 * x) / 0.27)
        elif kind == 'half':
            d = max(abs(x) / 0.4, abs(y) / 0.26) + (0.08 if y > 0.05 else 0)
        else:
            d = max(abs(x) / 0.4, abs(y) / 0.27)
        frame = abs(d - 1.0) < thick / 0.33
        if kind == 'half' and y > 0.0 and d > 0.9:
            frame = frame and y < 0.02
        bridge = x > 0.4 and abs(y + 0.05) < thick * 0.8
        return (1.0, 1.0 if (frame or bridge) else 0.0)
    return raster(w, h, fn)


def mole_texture(w, h):
    return raster_mask(w, h, lambda u, v: 1.0 if math.hypot(u - 0.5, v - 0.5) < 0.38 else 0.0)


# A handful of designs per group; every part index points at one of them. The defaults keep their meaning:
# eye 2 and 4 are the default male and female eyes, 60 is closed (blink), mouth 23 is flat and 36 open.
def texture_variant(group, i):
    if group == 'eye':
        return {60: 30, 61: 4}.get(i, i % 5)
    if group == 'mouth':
        return {23: 23, 36: 1}.get(i, [0, 1, 3, 4, 23][i % 5])
    if group == 'eyebrow':
        return {0: 0, 6: 6}.get(i, [0, 1, 2, 3, 6][i % 5])
    if group == 'noseline':
        return i % 3
    if group == 'glass':
        return i % 5
    if group == 'mustache':
        return i
    return 0


def texture_pixels(group, variant, w, h):
    if group == 'eye':
        return eye_texture(variant, w, h)
    if group == 'mouth':
        return mouth_texture(variant, w, h)
    if group == 'eyebrow':
        return eyebrow_texture(variant, w, h)
    if group == 'mustache':
        return mustache_texture(variant, w, h)
    if group == 'noseline':
        return noseline_texture(variant, w, h)
    if group == 'glass':
        return glass_texture(variant, w, h)
    if group == 'mole':
        return mole_texture(w, h)
    if group == 'makeup':
        return [[(0, 0, 0, 0)] * w for _ in range(h)]
    return [[0] * w for _ in range(h)]


def encode_texture(group, i, low, cache):
    mid_size, low_size, fmt = TEX_SIZES[group]
    w, h = low_size if low else mid_size
    key = (group, texture_variant(group, i), w, h)
    if key not in cache:
        px = texture_pixels(group, key[1], w, h)
        if fmt == FMT_BC4:
            blocks, block_bytes = encode_bc4(px, w, h), 8
        elif fmt == FMT_BC5:
            blocks, block_bytes = encode_bc5([[p[0] for p in r] for r in px], [[p[1] for p in r] for r in px], w, h), 16
        else:
            blocks, block_bytes = encode_astc(px, w, h), 16
        cache[key] = (swizzle(blocks, ceil_div(w, 4) * block_bytes, ceil_div(h, 4)), w, h, fmt)
    return cache[key]


def build_texture_file(low, cache):
    entries = []
    for group, count in TEXTURE_GROUPS:
        for i in range(count):
            empty = (group == 'cap' and i not in HAT_SLOTS['hat_normal']) or i in TEXTURE_EMPTY.get(group, set())
            entries.append((group, None if empty else encode_texture(group, i, low, cache)))
    table_end = 0x64 + len(entries) * 28
    table, data = bytearray(), bytearray()
    max_sizes, blobs = {}, {}
    for group, texture in entries:
        if texture is None:
            table += bytes(28)
            continue
        raw, w, h, fmt = texture
        if raw not in blobs:
            compressed = zlib.compress(raw, 9)
            blobs[raw] = (table_end + len(data), len(compressed))
            data += compressed
        offset, compressed_size = blobs[raw]
        table += struct.pack('<III', offset, len(raw), compressed_size) + bytes([6, 8, 0, 0])
        table += struct.pack('<IHHBBH', 0x200, w, h, fmt, 1, 0)
        max_sizes[group] = max(max_sizes.get(group, 0), len(raw))
    header = b'NFTR' + struct.pack('<II', 1, table_end + len(data))
    header += struct.pack('<11I', *[align(max_sizes.get(g, 0x200), 0x200) for g, _ in TEXTURE_GROUPS])
    header += struct.pack('<11I', *[0x200] * 11)
    assert len(header) == 0x64
    return header + table + data


def build_archive():
    cache = {}
    return {
        'SHAPE_HIGH': build_shape_file(True),
        'SHAPE_MID': build_shape_file(False),
        'TEXTURE_LOW': build_texture_file(True, cache),
        'TEXTURE_MID': build_texture_file(False, cache),
    }


def write_sources(directory, archive):
    notice = ('// Generated by tools/mii_model/generate.py; do not edit.\n'
              '// To change it, edit the script and run: '
              'python tools/mii_model/generate.py src/nxemu-loader/core/file_sys/system_archive/data\n')
    with open(os.path.join(directory, 'mii_model_data.h'), 'w', newline='\n') as out:
        out.write(notice + '\n#pragma once\n\n#include <array>\n\nnamespace FileSys::SystemArchive::MiiModelData {\n\n')
        for name, data in archive.items():
            out.write('extern const std::array<unsigned char, %d> %s;\n' % (len(data), name))
        out.write('\n} // namespace FileSys::SystemArchive::MiiModelData\n')
    with open(os.path.join(directory, 'mii_model_data.cpp'), 'w', newline='\n') as out:
        out.write(notice + '\n#include "core/file_sys/system_archive/data/mii_model_data.h"\n\n')
        out.write('namespace FileSys::SystemArchive::MiiModelData {\n')
        for name, data in archive.items():
            out.write('\nconst std::array<unsigned char, %d> %s{{\n' % (len(data), name))
            for start in range(0, len(data), 16):
                out.write('    ' + ', '.join('0x%02X' % b for b in data[start:start + 16]) + ',\n')
            out.write('}};\n')
        out.write('\n} // namespace FileSys::SystemArchive::MiiModelData\n')


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    write_sources(sys.argv[1], build_archive())


if __name__ == '__main__':
    main()
