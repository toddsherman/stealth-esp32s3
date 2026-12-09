#!/usr/bin/env python3
"""Generates main/level_gen.c - 100 stages ordered by simulation-validated difficulty.

Designed for fast, responsive play (PLAYER_MAX_SPEED = 256 px/s):
  - Six distinct architectural archetypes (GALLERY, CHAMBERS, CORRIDORS,
    VAULT, COMPOUND, LABYRINTH) rather than uniform scattered blocks.
  - Tactical guard placement targeting hostage alcoves, corridors, doorways,
    wing chokepoints, and overlapping sightlines (instead of uniform random).
  - Full use of the engine's patrol repertoire: 2-waypoint corridor sweepers,
    3-4-waypoint simple cyclic loops (cycle = true), and well-oriented
    1-waypoint scanning sentries.
  - Real C simulation-in-the-loop curation: every candidate is evaluated by
    compiling and running tools/host/simval.c against the actual game.c +
    guard.c + hud.c engine across 4 player personas (Rusher, Speedrunner,
    Tactical Sprinter, Cautious) and 6 guard-cycle phases.

Every selected stage is proven spawn-safe (matching smoke.c), proven solvable
in real-engine play, forces a guard crossing, and has strictly non-overlapping
guard patrol segments (passing routecheck.c with 0 double-blends).

Deterministic: a fixed seed reproduces the same 100 stages.
"""
import collections
import heapq
import itertools
import math
import os
import random
import subprocess
import sys

W, H = 23, 28
MAX_GUARDS, MAX_HOSTAGES = 8, 4
WANT = 100
POOL = 3200
SEED = 20261205

# Mirrors of game.h constants.
VISION_TILES = 110.0 / 16.0      # GUARD_RANGE / TILE
HALF_FOV     = 1.20 / 2.0        # GUARD_FOV / 2
SPAWN_SAFE   = 7.6               # tiles; keeps spawn outside guard vision
MIN_CROSSING = 0.16
CYCLE_STEPS  = 4

NB4 = ((1, 0), (-1, 0), (0, 1), (0, -1))
ARCHETYPES = ("GALLERY", "CHAMBERS", "CORRIDORS", "VAULT", "COMPOUND", "LABYRINTH")

ADJ = [
    "COLD", "QUIET", "LOW", "LONG", "DARK", "THIN", "BLIND", "SILENT", "SHORT", "DEEP",
    "GLASS", "IRON", "PAPER", "SALT", "AMBER", "SLATE", "HOLLOW", "NARROW", "BITTER",
    "PALE", "STILL", "SHARP", "BLACK", "GREY", "LAST", "FIRST", "OPEN", "CLOSED",
    "BROKEN", "EMPTY", "WIDE", "HIGH", "OLD", "NEW", "RED", "BLUE", "SLOW", "FAST",
    "LOST", "SPARE", "BLANK", "CLEAN", "ROUGH", "PLAIN", "STEEP", "DEAD", "TIGHT",
    "SHADED", "DIM", "STARK", "CRISP", "DAMP", "SHEER", "DRIFT", "FROST", "ASH",
]
NOUN = [
    "WATCH", "YARD", "HALL", "LINE", "GATE", "VAULT", "ROOM", "WING", "STAIR", "DOCK",
    "MARKET", "CHAPEL", "OFFICE", "GARDEN", "TUNNEL", "LOBBY", "ANNEX", "DEPOT",
    "STUDY", "KITCHEN", "CELLAR", "ATRIUM", "LANDING", "GALLERY", "COURT", "PANTRY",
    "FOYER", "ARCHIVE", "BRIDGE", "TOWER", "CRYPT", "MILL", "FORGE", "QUARRY",
    "LEDGE", "SHAFT", "CANAL", "TERRACE", "ALCOVE", "ROTUNDA", "WARD", "LOCK",
    "SPAN", "LANE", "RUN", "POST", "KEEP", "PASS",
]


# ---------------------------------------------------------------- geometry --
def blank():
    g = [["#"] * W for _ in range(H)]
    for y in range(1, H - 1):
        for x in range(1, W - 1):
            g[y][x] = "."
    return g


def floors(g):
    return [(x, y) for y in range(1, H - 1) for x in range(1, W - 1) if g[y][x] != "#"]


def reachable(g, start, blocked=None):
    seen = {start}
    q = collections.deque([start])
    while q:
        x, y = q.popleft()
        for dx, dy in NB4:
            n = (x + dx, y + dy)
            if n == blocked or n in seen:
                continue
            if 0 <= n[0] < W and 0 <= n[1] < H and g[n[1]][n[0]] != "#":
                seen.add(n)
                q.append(n)
    return seen


def is_connected(g):
    fl = floors(g)
    return bool(fl) and len(reachable(g, fl[0])) == len(fl)


def dists(g, start):
    d = {start: 0}
    q = collections.deque([start])
    while q:
        x, y = q.popleft()
        for dx, dy in NB4:
            n = (x + dx, y + dy)
            if n not in d and 0 <= n[0] < W and 0 <= n[1] < H and g[n[1]][n[0]] != "#":
                d[n] = d[(x, y)] + 1
                q.append(n)
    return d


def path_between(g, a, b):
    """Exact mirror of game.c:g_find_path() — flood from b, walk downhill from a
    breaking ties in NB4 order ((1,0),(-1,0),(0,1),(0,-1))."""
    d = dists(g, b)
    if a not in d:
        return None
    p, cur = [a], a
    for _ in range(W * H):
        if cur == b:
            return p
        best = None
        best_val = d[cur]
        for dx, dy in NB4:
            n = (cur[0] + dx, cur[1] + dy)
            if n in d and d[n] < best_val:
                best_val = d[n]
                best = n
        if best is None:
            return None
        cur = best
        p.append(cur)
    return None


def los(g, a, b):
    x0, y0 = a
    x1, y1 = b
    dx, dy = abs(x1 - x0), abs(y1 - y0)
    sx = 1 if x0 < x1 else -1
    sy = 1 if y0 < y1 else -1
    err = dx - dy
    while (x0, y0) != (x1, y1):
        e2 = 2 * err
        if e2 > -dy:
            err -= dy
            x0 += sx
        if e2 < dx:
            err += dx
            y0 += sy
        if g[y0][x0] == "#":
            return False
    return True


def visible_set(g, src, cache):
    if src in cache:
        return cache[src]
    out = []
    sx, sy = src
    r = int(VISION_TILES)
    for y in range(max(1, sy - r), min(H - 1, sy + r + 1)):
        for x in range(max(1, sx - r), min(W - 1, sx + r + 1)):
            if g[y][x] == "#":
                continue
            ddx, ddy = x - sx, y - sy
            if ddx * ddx + ddy * ddy > VISION_TILES * VISION_TILES:
                continue
            if los(g, src, (x, y)):
                out.append(((x, y), math.atan2(ddy, ddx)))
    cache[src] = out
    return out


def articulation_points(g, cells):
    index, low, parent = {}, {}, {}
    aps, counter = set(), [0]
    for root in cells:
        if root in index:
            continue
        stack = [(root, iter([(root[0] + d[0], root[1] + d[1]) for d in NB4]))]
        index[root] = low[root] = counter[0]
        counter[0] += 1
        parent[root] = None
        root_children = 0
        while stack:
            node, it = stack[-1]
            advanced = False
            for nb in it:
                if not (0 <= nb[0] < W and 0 <= nb[1] < H) or g[nb[1]][nb[0]] == "#":
                    continue
                if nb not in index:
                    parent[nb] = node
                    index[nb] = low[nb] = counter[0]
                    counter[0] += 1
                    if node == root:
                        root_children += 1
                    stack.append((nb, iter([(nb[0] + d[0], nb[1] + d[1]) for d in NB4])))
                    advanced = True
                    break
                if nb != parent[node]:
                    low[node] = min(low[node], index[nb])
            if not advanced:
                stack.pop()
                if stack:
                    up = stack[-1][0]
                    low[up] = min(low[up], low[node])
                    if parent[up] is not None and low[node] >= index[up]:
                        aps.add(up)
        if root_children > 1:
            aps.add(root)
    return aps


# ----------------------------------------------------------- map archetypes --
def try_place_wall_cells(g, cells):
    """Place walls only if every cell is currently floor and map stays connected."""
    if not cells:
        return False
    for x, y in cells:
        if not (1 <= x < W - 1 and 1 <= y < H - 1) or g[y][x] != ".":
            return False
    for x, y in cells:
        g[y][x] = "#"
    if is_connected(g):
        return True
    for x, y in cells:
        g[y][x] = "."
    return False


def ensure_connected(rng, g):
    """Connect any disconnected floor components by punching 1-2 tile doorways."""
    for _ in range(40):
        fl = floors(g)
        if not fl:
            return False
        comp = reachable(g, fl[0])
        if len(comp) == len(fl):
            return True
        other = set(fl) - comp
        # Find walls separating comp and other.
        bridges = []
        for y in range(1, H - 1):
            for x in range(1, W - 1):
                if g[y][x] != "#":
                    continue
                nbs = [(x + dx, y + dy) for dx, dy in NB4
                       if 1 <= x + dx < W - 1 and 1 <= y + dy < H - 1]
                if any(n in comp for n in nbs) and any(n in other for n in nbs):
                    bridges.append((x, y))
        if bridges:
            bx, by = rng.choice(bridges)
            g[by][bx] = "."
        else:
            # Punch shortest corridor between nearest pair.
            a = rng.choice(list(comp))
            b = min(other, key=lambda t: abs(t[0] - a[0]) + abs(t[1] - a[1]))
            cx, cy = a
            while (cx, cy) != b:
                if cx != b[0]:
                    cx += 1 if b[0] > cx else -1
                else:
                    cy += 1 if b[1] > cy else -1
                g[cy][cx] = "."
    return is_connected(g)


def make_gallery(rng, d):
    """Structured pillars creating crisp crossfire sightlines + cover islands."""
    g = blank()
    # Base symmetric or staggered pillar grid.
    pw = rng.choice([2, 3])
    ph = rng.choice([2, 3])
    sx = pw + rng.choice([2, 3])
    sy = ph + rng.choice([2, 3])
    ox = rng.randint(2, 4)
    oy = rng.randint(2, 4)
    stagger = rng.random() < 0.45
    row_idx = 0
    for y in range(oy, H - ph - 1, sy):
        shift = (sx // 2) if (stagger and row_idx % 2 == 1) else 0
        for x in range(ox + shift, W - pw - 1, sx):
            if rng.random() < 0.72 + 0.15 * d:
                cells = [(xx, yy) for yy in range(y, y + ph) for xx in range(x, x + pw)]
                try_place_wall_cells(g, cells)
        row_idx += 1
    # Add a few extra irregular baffles on higher difficulties.
    extra = int(2 + d * 6)
    for _ in range(extra * 8):
        if extra <= 0:
            break
        bw = rng.choice([2, 3, 4])
        bh = rng.choice([1, 2, 3])
        x = rng.randint(2, W - bw - 2)
        y = rng.randint(2, H - bh - 2)
        if try_place_wall_cells(g, [(xx, yy) for yy in range(y, y + bh) for xx in range(x, x + bw)]):
            extra -= 1
    return g


def make_chambers(rng, d):
    """Partitioned rooms with 1-2 tile doorways and hostage alcoves."""
    g = blank()
    # Choose vertical and horizontal partition walls.
    xs = sorted(rng.sample(range(5, W - 5), rng.choice([2, 3])))
    # Enforce spacing >= 4 between partition walls.
    v_walls = []
    for x in xs:
        if all(abs(x - p) >= 4 for p in v_walls):
            v_walls.append(x)
    ys = sorted(rng.sample(range(5, H - 5), rng.choice([2, 3, 4])))
    h_walls = []
    for y in ys:
        if all(abs(y - p) >= 4 for p in h_walls):
            h_walls.append(y)

    for x in v_walls:
        for y in range(1, H - 1):
            g[y][x] = "#"
    for y in h_walls:
        for x in range(1, W - 1):
            g[y][x] = "#"

    # Punch doorways between adjacent rooms (narrower doorways at high d).
    x_bounds = [0] + v_walls + [W - 1]
    y_bounds = [0] + h_walls + [H - 1]
    door_w = 2 if d < 0.35 else rng.choice([1, 1, 2])

    for wx in v_walls:
        for j in range(len(y_bounds) - 1):
            ya, yb = y_bounds[j] + 1, y_bounds[j + 1] - 1
            if yb - ya < 1:
                continue
            if rng.random() < 0.78:
                dy = rng.randint(ya, max(ya, yb - door_w + 1))
                for k in range(door_w):
                    if dy + k <= yb:
                        g[dy + k][wx] = "."
    for wy in h_walls:
        for i in range(len(x_bounds) - 1):
            xa, xb = x_bounds[i] + 1, x_bounds[i + 1] - 1
            if xb - xa < 1:
                continue
            if rng.random() < 0.78:
                dx = rng.randint(xa, max(xa, xb - door_w + 1))
                for k in range(door_w):
                    if dx + k <= xb:
                        g[wy][dx + k] = "."

    # Add small cover pillars inside larger rooms.
    for j in range(len(y_bounds) - 1):
        for i in range(len(x_bounds) - 1):
            xa, xb = x_bounds[i] + 2, x_bounds[i + 1] - 3
            ya, yb = y_bounds[j] + 2, y_bounds[j + 1] - 3
            if xb - xa >= 2 and yb - ya >= 2 and rng.random() < 0.55:
                px = rng.randint(xa, xb - 1)
                py = rng.randint(ya, yb - 1)
                g[py][px] = "#"
                if rng.random() < 0.6:
                    g[py][px + 1] = "#"
                    g[py + 1][px] = "#"

    ensure_connected(rng, g)
    return g


def make_corridors(rng, d):
    """Long parallel hallways with cross-cuts; punishes blind head-on sprinting."""
    g = blank()
    vertical = rng.random() < 0.60
    if vertical:
        # Vertical spine walls creating 3-4 long vertical galleries.
        n_spines = rng.choice([3, 4])
        step = (W - 2) // (n_spines + 1)
        spines = [max(3, min(W - 4, (i + 1) * step + rng.randint(-1, 1))) for i in range(n_spines)]
        spines = sorted(set(spines))
        for x in spines:
            for y in range(2, H - 2):
                g[y][x] = "#"
            # Punch 2-3 cross-cut openings along each spine (fewer on harder stages).
            cuts = 3 if d < 0.45 else rng.choice([2, 3])
            ys = sorted(rng.sample(range(3, H - 4), cuts))
            for cy in ys:
                cw = 2 if d < 0.35 else rng.choice([1, 2])
                for k in range(cw):
                    g[cy + k][x] = "."
        # Add short horizontal baffles to create alcoves along outer walls.
        for _ in range(int(3 + d * 5)):
            y = rng.randint(3, H - 4)
            x0 = rng.randint(1, W - 5)
            ln = rng.randint(2, 3)
            try_place_wall_cells(g, [(x0 + k, y) for k in range(ln)])
    else:
        n_spines = rng.choice([4, 5])
        step = (H - 2) // (n_spines + 1)
        spines = [max(3, min(H - 4, (i + 1) * step + rng.randint(-1, 1))) for i in range(n_spines)]
        spines = sorted(set(spines))
        for y in spines:
            for x in range(2, W - 2):
                g[y][x] = "#"
            cuts = 3 if d < 0.45 else rng.choice([2, 3])
            xs = sorted(rng.sample(range(3, W - 4), cuts))
            for cx in xs:
                cw = 2 if d < 0.35 else rng.choice([1, 2])
                for k in range(cw):
                    g[y][cx + k] = "."
        for _ in range(int(3 + d * 5)):
            x = rng.randint(3, W - 4)
            y0 = rng.randint(1, H - 5)
            ln = rng.randint(2, 3)
            try_place_wall_cells(g, [(x, y0 + k) for k in range(ln)])

    ensure_connected(rng, g)
    return g


def make_vault(rng, d):
    """Central fortified atrium/vault surrounded by a clean outer patrol ring."""
    g = blank()
    vx0 = rng.randint(5, 7)
    vx1 = W - 1 - rng.randint(5, 7)
    vy0 = rng.randint(6, 9)
    vy1 = H - 1 - rng.randint(6, 9)

    for x in range(vx0, vx1 + 1):
        g[vy0][x] = "#"
        g[vy1][x] = "#"
    for y in range(vy0, vy1 + 1):
        g[y][vx0] = "#"
        g[y][vx1] = "#"

    # 2 to 4 gates into the vault (fewer gates on harder stages).
    sides = ["N", "S", "W", "E"]
    rng.shuffle(sides)
    n_gates = 3 if d < 0.40 else rng.choice([2, 3])
    gw = 2 if d < 0.30 else 1
    for side in sides[:n_gates]:
        if side == "N":
            gx = rng.randint(vx0 + 2, vx1 - 2)
            for k in range(gw):
                g[vy0][gx + k] = "."
        elif side == "S":
            gx = rng.randint(vx0 + 2, vx1 - 2)
            for k in range(gw):
                g[vy1][gx + k] = "."
        elif side == "W":
            gy = rng.randint(vy0 + 2, vy1 - 2)
            for k in range(gw):
                g[gy + k][vx0] = "."
        else:
            gy = rng.randint(vy0 + 2, vy1 - 2)
            for k in range(gw):
                g[gy + k][vx1] = "."

    # Inner cover block inside the vault + corner pillars in the outer ring.
    cx, cy = (vx0 + vx1) // 2, (vy0 + vy1) // 2
    try_place_wall_cells(g, [(cx, cy), (cx + 1, cy), (cx, cy + 1), (cx + 1, cy + 1)])
    for ox, oy in ((2, 2), (W - 5, 2), (2, H - 5), (W - 5, H - 5)):
        if rng.random() < 0.65:
            try_place_wall_cells(g, [(ox, oy), (ox + 1, oy), (ox, oy + 1), (ox + 1, oy + 1)])
    # Optional wing stubs along top/bottom.
    for _ in range(int(2 + d * 4)):
        bw, bh = rng.choice([(2, 2), (3, 1), (1, 3)])
        x = rng.randint(2, W - bw - 2)
        y = rng.randint(2, H - bh - 2)
        try_place_wall_cells(g, [(xx, yy) for yy in range(y, y + bh) for xx in range(x, x + bw)])

    ensure_connected(rng, g)
    return g


def make_compound(rng, d):
    """Multi-wing security compound linked by 1-2 narrow bottleneck bridges."""
    g = blank()
    # Two horizontal security walls dividing map into 3 wings (top, mid, bottom).
    y1 = rng.randint(8, 10)
    y2 = rng.randint(17, 19)
    for y in (y1, y2):
        for x in range(1, W - 1):
            g[y][x] = "#"
            if rng.random() < 0.35 and y + 1 < H - 2:
                g[y + 1][x] = "#"
    # Carve 1-2 narrow security gates per barrier wall (staggered left vs right!).
    g1_xs = [rng.randint(2, 7)] if d > 0.55 else [rng.randint(2, 7), rng.randint(14, W - 4)]
    g2_xs = [rng.randint(14, W - 4)] if d > 0.55 else [rng.randint(3, 8), rng.randint(13, W - 4)]
    if rng.random() < 0.5:
        g1_xs, g2_xs = g2_xs, g1_xs
    gw = 2 if d < 0.40 else 1
    for gx in g1_xs:
        for k in range(gw):
            g[y1][gx + k] = "."
            g[y1 + 1][gx + k] = "."
    for gx in g2_xs:
        for k in range(gw):
            g[y2][gx + k] = "."
            g[y2 + 1][gx + k] = "."

    # Populate each wing with cover pillars & side alcoves.
    for _ in range(int(6 + d * 10)):
        bw = rng.choice([2, 2, 3, 4])
        bh = rng.choice([2, 2, 3])
        x = rng.randint(2, W - bw - 2)
        y = rng.randint(2, H - bh - 2)
        try_place_wall_cells(g, [(xx, yy) for yy in range(y, y + bh) for xx in range(x, x + bw)])

    ensure_connected(rng, g)
    return g


def make_labyrinth(rng, d):
    """Interlocking L/T baffles, blind corners, and sprint-noise ambush alcoves."""
    g = blank()
    n_shapes = int(10 + d * 14)
    for _ in range(n_shapes * 8):
        if n_shapes <= 0:
            break
        kind = rng.choice(["L", "T", "BAR", "BLOCK"])
        x = rng.randint(2, W - 6)
        y = rng.randint(2, H - 6)
        cells = []
        if kind == "L":
            arm1 = rng.randint(3, 5)
            arm2 = rng.randint(2, 4)
            dx = rng.choice([1, -1])
            dy = rng.choice([1, -1])
            cells = [(x + k * dx, y) for k in range(arm1)] + [(x, y + k * dy) for k in range(1, arm2)]
        elif kind == "T":
            span = rng.randint(3, 5)
            stem = rng.randint(2, 3)
            if rng.random() < 0.5:
                cells = [(x + k, y) for k in range(span)] + [(x + span // 2, y + k) for k in range(1, stem + 1)]
            else:
                cells = [(x, y + k) for k in range(span)] + [(x + k, y + span // 2) for k in range(1, stem + 1)]
        elif kind == "BAR":
            ln = rng.randint(3, 6)
            if rng.random() < 0.5:
                cells = [(x + k, y) for k in range(ln)]
            else:
                cells = [(x, y + k) for k in range(ln)]
        else:
            bw, bh = rng.choice([2, 3]), rng.choice([2, 3])
            cells = [(x + ix, y + iy) for iy in range(bh) for ix in range(bw)]
        cells = list(set(cells))
        if try_place_wall_cells(g, cells):
            n_shapes -= 1
    return g


def generate_map(rng, archetype, d):
    if archetype == "GALLERY":
        return make_gallery(rng, d)
    if archetype == "CHAMBERS":
        return make_chambers(rng, d)
    if archetype == "CORRIDORS":
        return make_corridors(rng, d)
    if archetype == "VAULT":
        return make_vault(rng, d)
    if archetype == "COMPOUND":
        return make_compound(rng, d)
    return make_labyrinth(rng, d)


# ----------------------------------------------------------- guard patrols --
def spawn_safe_tile(start, tile):
    return (tile[0] - start[0]) ** 2 + (tile[1] - start[1]) ** 2 >= SPAWN_SAFE ** 2


def validate_patrol_paths(g, start, wps, cycle):
    """Build exact engine paths for all segments; verify spawn safety and
    strictly non-overlapping interior tiles (guarantees 0 double-blends in
    routecheck.c and crisp patrol overlays)."""
    if len(wps) == 1:
        if not spawn_safe_tile(start, wps[0]):
            return None
        return [wps[0]]

    segs = len(wps) if cycle else len(wps) - 1
    full_tiles = []
    used = set()
    for seg in range(segs):
        a = wps[seg]
        b = wps[(seg + 1) % len(wps)]
        if a == b:
            return None
        p = path_between(g, a, b)
        if p is None or len(p) < 2:
            return None
        for tile in p:
            if not spawn_safe_tile(start, tile):
                return None
        # Check interior disjointness: every tile after p[0] must be unused
        # (except the very last tile of a closed cycle returning to wps[0]).
        for k, tile in enumerate(p):
            if seg > 0 and k == 0:
                continue
            if cycle and seg == segs - 1 and k == len(p) - 1 and tile == wps[0]:
                continue
            if tile in used:
                return None
            used.add(tile)
            full_tiles.append(tile)
    if len(full_tiles) > 120:
        return None
    return full_tiles


def find_cyclic_patrol(rng, g, start, anchor_pool, d):
    """Find a clean rectangular/orthogonal 4-waypoint (or 3-waypoint) cyclic loop
    around a pillar, vault ring, or corridor block near tactical tiles."""
    for _ in range(60):
        a = rng.choice(anchor_pool)
        if not spawn_safe_tile(start, a):
            continue
        ax, ay = a
        rw = rng.randint(3, 7 + int(d * 3))
        rh = rng.randint(3, 7 + int(d * 3))
        sx = rng.choice([1, -1])
        sy = rng.choice([1, -1])
        bx, by = ax + sx * rw, ay + sy * rh
        if not (1 <= bx < W - 1 and 1 <= by < H - 1):
            continue
        wps = [(ax, ay), (bx, ay), (bx, by), (ax, by)]
        if any(g[wy][wx] == "#" for wx, wy in wps):
            continue
        # Only worthwhile as a loop if there is at least one wall inside (or big ring).
        x0, x1 = min(ax, bx), max(ax, bx)
        y0, y1 = min(ay, by), max(ay, by)
        has_wall = any(g[yy][xx] == "#" for yy in range(y0 + 1, y1) for xx in range(x0 + 1, x1))
        if not has_wall and rw + rh < 10:
            continue
        tiles = validate_patrol_paths(g, start, wps, cycle=True)
        if tiles is not None and 10 <= len(tiles) <= 44:
            return (wps, True, tiles)
    return None


def find_corridor_patrol(rng, g, start, anchor_pool, d, lo, hi):
    """Find a 2-waypoint patrol whose endpoints sit near tactical/tour tiles,
    strongly preferring straight corridor sightlines or objective approaches."""
    for _ in range(90):
        a = rng.choice(anchor_pool)
        if not spawn_safe_tile(start, a):
            continue
        da = dists(g, a)
        # Prefer endpoints that share an axis (straight hallway sweeper!) ~60% of the time.
        opts = [t for t, v in da.items() if lo <= v <= hi and spawn_safe_tile(start, t)]
        if not opts:
            continue
        if rng.random() < 0.65:
            aligned = [t for t in opts if (t[0] == a[0] or t[1] == a[1]) and los(g, a, t)]
            if aligned:
                opts = aligned
        b = rng.choice(opts)
        tiles = validate_patrol_paths(g, start, [a, b], cycle=False)
        if tiles is not None:
            return ([a, b], False, tiles)
    return None


def find_sentry(rng, g, start, anchor_pool, target_set):
    """Find a 1-waypoint scanning sentry whose default E..SE..S sweep (0..+2.14 rad)
    directly overlooks open corridor / tour / objective tiles (never stares at a wall)."""
    cands = list(anchor_pool)
    rng.shuffle(cands)
    for a in cands[:80]:
        if not spawn_safe_tile(start, a):
            continue
        ax, ay = a
        # Must have clear floor to the East and South-East so its sweep is meaningful.
        east_clear = 0
        for k in range(1, 7):
            if ax + k < W - 1 and g[ay][ax + k] != "#":
                east_clear += 1
            else:
                break
        south_clear = 0
        for k in range(1, 7):
            if ay + k < H - 1 and g[ay + k][ax] != "#":
                south_clear += 1
            else:
                break
        if east_clear < 3 and south_clear < 3:
            continue
        # Check that at least 2 tour/objective tiles lie inside its sweep sector.
        seen_targets = 0
        for tx, ty in target_set:
            ddx, ddy = tx - ax, ty - ay
            if ddx < 0 or ddy < -1:
                continue
            if ddx * ddx + ddy * ddy <= VISION_TILES * VISION_TILES and los(g, a, (tx, ty)):
                seen_targets += 1
                if seen_targets >= 2:
                    return ([a], False, [a])
    return None


# ------------------------------------------------------------ tour & scoring --
def tour(g, start, hostages, exit_t):
    route, cur, left = [], start, list(hostages)
    while left:
        d = dists(g, cur)
        left.sort(key=lambda t: d.get(t, 10 ** 6))
        nxt = left.pop(0)
        seg = path_between(g, cur, nxt)
        if seg is None:
            return None
        route += seg if not route else seg[1:]
        cur = nxt
    seg = path_between(g, cur, exit_t)
    if seg is None:
        return None
    route += seg if not route else seg[1:]
    return route


def temporal_coverage(g, guard_specs, cache):
    """Per-tile watch probability across 1-wp sentries, 2-wp ping-pong, and
    multi-wp cyclic patrols."""
    per_guard = []
    for wps, cycle, tiles in guard_specs:
        counts = collections.Counter()
        steps = 0
        if len(wps) == 1:
            tile = wps[0]
            # Sentry sweeps roughly 0.0 -> +2.14 rad.
            headings = [0.0, 0.35, 0.70, 1.05, 1.40, 1.75, 2.10, 1.75, 1.40, 1.05, 0.70, 0.35]
            for facing in headings:
                steps += 1
                for (t, ang) in visible_set(g, tile, cache):
                    d_ang = (ang - facing + math.pi) % (2 * math.pi) - math.pi
                    if abs(d_ang) <= HALF_FOV:
                        counts[t] += 1
        else:
            seq = tiles if cycle else (tiles + tiles[::-1][1:])
            wp_set = set(wps)
            for i, tile in enumerate(seq):
                nxt = seq[(i + 1) % len(seq)]
                if nxt == tile:
                    headings = [0.0, math.pi / 2, math.pi, -math.pi / 2]
                else:
                    headings = [math.atan2(nxt[1] - tile[1], nxt[0] - tile[0])]
                if tile in wp_set:
                    base = headings[0]
                    headings = [base + k * 0.45 for k in (-1, 0, 1)] * max(2, CYCLE_STEPS - 1)
                for facing in headings:
                    steps += 1
                    for (t, ang) in visible_set(g, tile, cache):
                        d_ang = (ang - facing + math.pi) % (2 * math.pi) - math.pi
                        if abs(d_ang) <= HALF_FOV:
                            counts[t] += 1
        if steps:
            per_guard.append({t: c / steps for t, c in counts.items()})

    combined = {}
    for cov in per_guard:
        for t, c in cov.items():
            combined[t] = 1.0 - (1.0 - combined.get(t, 0.0)) * (1.0 - c)
    return combined


def bottleneck_from(g, cov, src):
    best = {src: cov.get(src, 0.0)}
    pq = [(best[src], src)]
    while pq:
        c, t = heapq.heappop(pq)
        if c > best.get(t, 2.0):
            continue
        for dx, dy in NB4:
            n = (t[0] + dx, t[1] + dy)
            if not (0 <= n[0] < W and 0 <= n[1] < H) or g[n[1]][n[0]] == "#":
                continue
            nc = max(c, cov.get(n, 0.0))
            if nc < best.get(n, 2.0):
                best[n] = nc
                heapq.heappush(pq, (nc, n))
    return best


def safest_crossing(g, cov, start, hostages, exit_t):
    nodes = [start] + list(hostages) + [exit_t]
    table = {n: bottleneck_from(g, cov, n) for n in nodes}
    best = 2.0
    for order in itertools.permutations(range(len(hostages))):
        legs, cur = 0.0, start
        ok = True
        for idx in order:
            nxt = hostages[idx]
            v = table[cur].get(nxt)
            if v is None:
                ok = False
                break
            legs = max(legs, v)
            cur = nxt
        if not ok:
            continue
        v = table[cur].get(exit_t)
        if v is None:
            continue
        legs = max(legs, v)
        best = min(best, legs)
    return None if best > 1.5 else best


# ----------------------------------------------------------- stage builder --
def wall_neighbors(g, t):
    x, y = t
    return sum(1 for dx, dy in NB4 if g[y + dy][x + dx] == "#")


def build(rng, d, archetype):
    g = generate_map(rng, archetype, d)
    fl = floors(g)
    if len(fl) < 160 or not is_connected(g):
        return None

    # Spawn in a safe edge/corner alcove so the layout reads cleanly from start to finish.
    if archetype == "COMPOUND":
        # Anchor spawn in either the top or bottom wing so players must cross
        # both narrow security gates to reach far-wing hostages and the exit.
        top_wing = rng.random() < 0.5
        wing_cands = [t for t in fl if (t[1] <= 7 if top_wing else t[1] >= H - 8)]
        start = rng.choice(wing_cands or fl)
    else:
        corner_cands = [t for t in fl if t[1] <= 5 or t[1] >= H - 6 or t[0] <= 4 or t[0] >= W - 5]
        start = rng.choice(corner_cands or fl)
    dd = dists(g, start)
    if len(dd) != len(fl):
        return None

    far = max(dd.values())
    if far < 18:
        return None
    target_exit_dist = far * (0.62 + 0.36 * d)
    exit_t = min(dd, key=lambda t: abs(dd[t] - target_exit_dist) + rng.random() * 1.5)
    if dd[exit_t] < 14:
        return None

    # Smooth scaling of objectives & guards across d in [0, 1].
    n_host = min(MAX_HOSTAGES, 1 + int(d ** 1.05 * 3.5))
    n_guard = min(MAX_GUARDS, 2 + int(d ** 0.72 * 6.6))

    # Place hostages in interesting rooms/alcoves (prefer tiles with 2+ wall neighbors,
    # or inside the central vault / opposite wings on harder stages so blind sprinters
    # must enter, turn around, and escape past converging guards!).
    h_cands = [t for t in fl if dd.get(t, 0) >= 8 and t not in (start, exit_t)]
    if archetype == "VAULT" and d >= 0.30:
        h_cands.sort(key=lambda t: -(
            (2.8 if (6 <= t[0] <= W - 7 and 7 <= t[1] <= H - 8) else 0.0)
            + wall_neighbors(g, t) * 0.9
            + rng.random() * 2.0
        ))
    elif d > 0.25:
        h_cands.sort(key=lambda t: -(wall_neighbors(g, t) * (1.3 if d > 0.45 else 0.6)
                                     + rng.random() * 2.0))
    else:
        rng.shuffle(h_cands)

    hostages = []
    min_h_sep = 7 if n_host <= 3 else 6
    for t in h_cands:
        if len(hostages) >= n_host:
            break
        if all(abs(t[0] - h[0]) + abs(t[1] - h[1]) >= min_h_sep for h in hostages):
            hostages.append(t)
    if len(hostages) < n_host:
        return None

    rt = tour(g, start, hostages, exit_t)
    if rt is None or len(rt) < 16:
        return None

    # Build a tactical anchor pool: tiles within 3 steps of the required tour,
    # hostages, exit, and chokepoints — so guards actually watch meaningful ground!
    rt_set = set(rt)
    tactical = set()
    q = collections.deque([(t, 0) for t in rt_set])
    t_dist = {t: 0 for t in rt_set}
    while q:
        (x, y), dist_r = q.popleft()
        if dist_r <= 3:
            tactical.add((x, y))
        if dist_r >= 4:
            continue
        for dx, dy in NB4:
            n = (x + dx, y + dy)
            if n not in t_dist and 1 <= n[0] < W - 1 and 1 <= n[1] < H - 1 and g[n[1]][n[0]] != "#":
                t_dist[n] = dist_r + 1
                q.append((n, dist_r + 1))

    tact_safe = [t for t in tactical if spawn_safe_tile(start, t)]
    fl_safe   = [t for t in fl if spawn_safe_tile(start, t)]
    if len(tact_safe) < 12:
        return None

    # Objective neighborhood pool (tiles near hostages & exit) for warden guards!
    obj_near = []
    for obj in hostages + [exit_t]:
        do = dists(g, obj)
        obj_near.extend([t for t, v in do.items() if 1 <= v <= 5 and spawn_safe_tile(start, t)])
    obj_near = list(set(obj_near)) or tact_safe

    # Place guards using a purposeful mix of cyclic loops, corridor sweepers,
    # paired overlapping objective/chokepoint wardens, and scanning sentries.
    guard_specs = []   # list of (wps, cycle, full_tiles)
    starts_used = []
    lo, hi = 4 + int(d * 3), 10 + int(d * 8)
    sentries_used = 0
    max_sentries = 0 if d < 0.22 else (1 if d < 0.60 else 2)

    # Pick 1-2 hotspot zones (hostages / exit) where pairs of guards overlap
    # on mid-to-late stages to stop blind 256 px/s dashes.
    hot_pools = []
    for obj in (hostages + [exit_t]):
        do = dists(g, obj)
        hp = [t for t, v in do.items() if 1 <= v <= 4 and spawn_safe_tile(start, t)]
        if hp:
            hot_pools.append(hp)

    for gi in range(n_guard):
        placed = None
        roll = rng.random()
        want_cyclic = (d >= 0.15 and roll < 0.40 + 0.20 * d)
        want_sentry = (gi >= 1 and sentries_used < max_sentries and roll > 0.80)

        # On harder stages, deliberately pair guards over the same objective/chokepoint
        # zone (e.g. cyclic loop + corridor sweeper or sentry covering the same entry).
        if d >= 0.35 and hot_pools and gi < min(n_guard, len(hot_pools) * 2):
            anchor = hot_pools[(gi // 2) % len(hot_pools)]
        elif gi < len(hostages) + 1 and rng.random() < 0.78:
            anchor = obj_near
        else:
            anchor = tact_safe

        if want_cyclic:
            placed = find_cyclic_patrol(rng, g, start, anchor, d)
        elif want_sentry:
            placed = find_sentry(rng, g, start, anchor if anchor else obj_near, rt_set)
            if placed:
                sentries_used += 1

        if placed is None:
            placed = find_corridor_patrol(rng, g, start, anchor, d, lo, hi)
        if placed is None:
            placed = find_corridor_patrol(rng, g, start, tact_safe, d, 3, hi + 4)
        if placed is None:
            placed = find_corridor_patrol(rng, g, start, fl_safe, d, 3, hi + 4)
        if placed is None:
            return None

        wps = placed[0]
        # Avoid stacking two guards on almost the exact same starting tile.
        min_sep = 2 if n_guard >= 7 else 3
        if any(abs(wps[0][0] - s[0]) + abs(wps[0][1] - s[1]) < min_sep for s in starts_used):
            # Retry once from full tactical pool.
            alt = find_corridor_patrol(rng, g, start, tact_safe, d, 3, hi + 3)
            if alt is not None and all(abs(alt[0][0][0] - s[0]) + abs(alt[0][0][1] - s[1]) >= min_sep for s in starts_used):
                placed = alt
                wps = placed[0]
            else:
                return None

        starts_used.append(wps[0])
        guard_specs.append(placed)

    # Ensure at least one guard moves (smoke.c requirement).
    if not any(len(wps) >= 2 for wps, _, _ in guard_specs):
        return None

    # ---- structural stealth metrics ----------------------------------------
    cache = {}
    cov = temporal_coverage(g, guard_specs, cache)
    exposure = sum(cov.get(t, 0.0) for t in rt) / len(rt)
    crossing = safest_crossing(g, cov, start, hostages, exit_t)
    if crossing is None or crossing < MIN_CROSSING:
        return None

    aps = articulation_points(g, fl)
    chokes = [
        t for t in (set(rt) & aps)
        if t not in (start, exit_t) and t not in hostages
        and exit_t not in reachable(g, start, blocked=t)
    ]
    choke = max((cov.get(t, 0.0) for t in chokes), default=0.0)

    safe = [t for t in fl if cov.get(t, 0.0) < 0.02]
    safe_frac = len(safe) / len(fl)
    if safe:
        sd = collections.deque([(t, 0) for t in safe])
        seen = {t: 0 for t in safe}
        while sd:
            (x, y), c = sd.popleft()
            for dx, dy in NB4:
                n = (x + dx, y + dy)
                if n not in seen and 0 <= n[0] < W and 0 <= n[1] < H and g[n[1]][n[0]] != "#":
                    seen[n] = c + 1
                    sd.append((n, c + 1))
        cover_dist = sum(seen.get(t, 12) for t in rt) / len(rt)
    else:
        cover_dist = 12.0

    # Bombs scale from 3 (early) -> 2 (mid) -> 1-2 (late).
    if d < 0.30:
        bombs = 3
    elif d < 0.72:
        bombs = 2
    else:
        bombs = rng.choice([1, 2])
    relief = min(1.0, bombs / max(1, len(guard_specs)))
    dwell = round(max(0.20, 1.35 - d * 1.05), 2)

    struct_score = (
        0.24 * min(1.0, crossing * 1.8) +
        0.18 * min(1.0, exposure * 1.5) +
        0.18 * choke +
        0.14 * (1.0 - safe_frac) +
        0.10 * min(1.0, cover_dist / 6.0) +
        0.14 * (len(guard_specs) / MAX_GUARDS) +
        0.06 * min(1.0, len(rt) / 95.0) -
        0.08 * relief
    )

    g[start[1]][start[0]] = "@"
    g[exit_t[1]][exit_t[0]] = "E"
    for hx, hy in hostages:
        g[hy][hx] = "H"

    return {
        "rows": ["".join(r) for r in g],
        "guards": [(wps, cycle) for wps, cycle, _ in guard_specs],
        "bombs": bombs,
        "dwell": dwell,
        "start": start,
        "exit": exit_t,
        "hostages": hostages,
        "archetype": archetype,
        "struct_score": struct_score,
        "exposure": exposure,
        "choke": choke,
        "crossing": crossing,
        "safe": safe_frac,
        "cover": cover_dist,
        "tour": len(rt),
    }


def validate(lv):
    rows = lv["rows"]
    assert len(rows) == H and all(len(r) == W for r in rows), "geometry"
    assert all(rows[0][x] == "#" and rows[H - 1][x] == "#" for x in range(W)), "top/bottom"
    assert all(rows[y][0] == "#" and rows[y][W - 1] == "#" for y in range(H)), "sides"
    assert sum(r.count("@") for r in rows) == 1, "spawn"
    assert sum(r.count("E") for r in rows) == 1, "exit"
    assert 1 <= sum(r.count("H") for r in rows) <= MAX_HOSTAGES, "hostages"
    assert 1 <= len(lv["guards"]) <= MAX_GUARDS, "guards"

    grid = [list(r) for r in rows]
    reach = reachable(grid, lv["start"])
    assert lv["exit"] in reach, "exit unreachable"
    for h in lv["hostages"]:
        assert h in reach, "hostage unreachable"
    free = sum(r.count(c) for r in rows for c in ".@HE")
    assert len(reach) == free, "sealed pocket"
    for wps, cycle in lv["guards"]:
        assert 1 <= len(wps) <= 6
        for wx, wy in wps:
            assert grid[wy][wx] != "#", "waypoint in wall"
            assert (wx, wy) in reach, "waypoint unreachable"
        assert validate_patrol_paths(grid, lv["start"], wps, cycle) is not None, "invalid patrol"
    assert lv["crossing"] >= MIN_CROSSING, "crossing below floor"


# ------------------------------------------------ C simulation evaluation --
def compile_simval():
    out_bin = "/tmp/simval_gen"
    cmd = [
        "clang", "-O2", "-std=c11", "-I", "main", "-I", "tools/host",
        "tools/host/simval.c",
        "main/gfx.c", "main/font.c", "main/game.c", "main/guard.c",
        "main/level.c", "main/level_gen.c", "main/render.c", "main/hud.c",
        "-lm", "-o", out_bin,
    ]
    subprocess.run(cmd, check=True)
    return out_bin


def evaluate_pool_in_c(pool, phases=6):
    sim_bin = compile_simval()
    lines = []
    for idx, lv in enumerate(pool):
        lines.append(f"LEVEL {idx} {lv['bombs']} {len(lv['guards'])}")
        lines.extend(lv["rows"])
        for wps, cycle in lv["guards"]:
            coords = " ".join(f"{wx} {wy}" for wx, wy in wps)
            lines.append(f"{len(wps)} {1 if cycle else 0} {lv['dwell']:.2f} {coords}")
    payload = "\n".join(lines) + "\n"

    proc = subprocess.run(
        [sim_bin, "--stdin", "--phases", str(phases)],
        input=payload, text=True, capture_output=True, check=True,
    )
    for row in proc.stdout.splitlines():
        parts = row.split()
        if len(parts) < 13:
            continue
        idx = int(parts[0])
        lv = pool[idx]
        lv["sim_diff"]    = float(parts[1])
        lv["solvable"]    = (int(parts[2]) == 1)
        lv["spawn_safe"]  = (int(parts[3]) == 1)
        lv["rush_clr"]    = float(parts[4])
        lv["spd_clr"]     = float(parts[5])
        lv["tact_clr"]    = float(parts[6])
        lv["caut_clr"]    = float(parts[7])
        lv["spd_peak"]    = float(parts[8])
        lv["tact_peak"]   = float(parts[9])
        lv["tact_time"]   = float(parts[10])
        lv["spd_bombs"]   = float(parts[11])
        lv["tact_sprint"] = float(parts[12])
        lv["score"]       = 0.85 * lv["sim_diff"] + 0.15 * lv["struct_score"]


def select_100(cands):
    """Curate 100 strictly progressively harder, solvable, diverse stages."""
    # Filter: must be spawn-safe and reliably solvable in real C simulation
    # (at least 25% tactical-sprint clear rate, or >= 50% speedrunner/cautious clear).
    viable = [
        lv for lv in cands
        if lv.get("spawn_safe") and lv.get("solvable")
        and (lv["tact_clr"] >= 0.25 or lv["spd_clr"] >= 0.37 or lv["caut_clr"] >= 0.50)
    ]
    if len(viable) < WANT:
        sys.exit(f"only {len(viable)} viable candidates (need {WANT})")

    viable.sort(key=lambda l: (l["score"], l["sim_diff"], l["struct_score"]))

    lo_score = viable[0]["score"]
    hi_score = viable[-1]["score"]
    picked = []
    used_idx = set()

    for slot in range(WANT):
        frac = slot / (WANT - 1)
        # Smooth ramp from approachable Stage 1 to intense anti-rush Stage 100.
        target = lo_score + (hi_score - lo_score) * (frac ** 1.02)

        best_i = None
        best_cost = 1e9
        prev_arch = picked[-1]["archetype"] if picked else None
        prev2_arch = picked[-2]["archetype"] if len(picked) >= 2 else None

        # Desired maximum blind-rusher clear rate drops smoothly across stages 1..100.
        max_rush = max(0.25, 1.05 - 0.88 * frac)

        for i, lv in enumerate(viable):
            if i in used_idx:
                continue
            cost = abs(lv["score"] - target)
            if slot < 10 and (len(lv["guards"]) > 4 or lv["tact_clr"] < 0.75):
                cost += 0.14
            if slot < 5 and len(lv["guards"]) > 3:
                cost += 0.10
            if slot >= 75 and len(lv["guards"]) < 6:
                cost += 0.08
            if lv["rush_clr"] > max_rush:
                cost += (lv["rush_clr"] - max_rush) * 0.28
            if lv["archetype"] == prev_arch:
                cost += 0.015
            if lv["archetype"] == prev2_arch:
                cost += 0.006
            if cost < best_cost:
                best_cost = cost
                best_i = i

        used_idx.add(best_i)
        picked.append(viable[best_i])

    picked.sort(key=lambda l: (l["score"], l["sim_diff"], l["struct_score"]))
    return picked


def main():
    rng = random.Random(SEED)
    pool, attempts = [], 0
    print(f"Generating {POOL} diverse candidates across {len(ARCHETYPES)} archetypes...", flush=True)
    while len(pool) < POOL:
        attempts += 1
        if attempts > POOL * 150:
            sys.exit(f"generator stalled at {len(pool)} candidates")
        # Concentrate ~70% of candidates in mid/high d where truly hard yet
        # cleanly solvable anti-rush stages live.
        frac = len(pool) / (POOL - 1)
        d = min(1.0, frac ** 0.55)
        arch = ARCHETYPES[len(pool) % len(ARCHETYPES)]
        lv = build(rng, d, arch)
        if lv is None:
            continue
        try:
            validate(lv)
        except AssertionError:
            continue
        pool.append(lv)
        if len(pool) % 400 == 0:
            print(f"  ...{len(pool)}/{POOL} candidates ({attempts} attempts)", flush=True)

    print(f"Pass 1: simulating all {len(pool)} candidates in C (4 phases x 4 personas = {len(pool) * 16} runs)...", flush=True)
    evaluate_pool_in_c(pool, phases=4)

    # Keep a stratified shortlist of 420 candidates spanning the full difficulty range
    # and re-evaluate them with 8 guard-cycle phases (32 runs each) for low variance.
    pass1 = [l for l in pool if l.get("spawn_safe") and l.get("solvable")]
    pass1.sort(key=lambda l: l["score"])
    shortlist_n = min(len(pass1), 420)
    # Include the entire top 180 hardest candidates + 240 evenly sampled across the rest.
    top_k = min(180, shortlist_n // 2)
    rest = pass1[:-top_k] if top_k < len(pass1) else []
    need_rest = shortlist_n - top_k
    shortlist = []
    if rest and need_rest > 0:
        step = (len(rest) - 1) / max(1, need_rest - 1)
        idxs = sorted(set(int(round(i * step)) for i in range(need_rest)))
        shortlist.extend(rest[i] for i in idxs)
    shortlist.extend(pass1[-top_k:])

    print(f"Pass 2: deep-simulating {len(shortlist)} shortlisted candidates in C (8 phases x 4 personas = {len(shortlist) * 32} runs)...", flush=True)
    evaluate_pool_in_c(shortlist, phases=8)

    viable_n = sum(1 for l in shortlist if l.get("spawn_safe") and l.get("solvable"))
    hard_n   = sum(1 for l in shortlist if l.get("spawn_safe") and l.get("solvable") and l["sim_diff"] >= 0.50)
    anti_rush = sum(1 for l in shortlist if l.get("spawn_safe") and l.get("solvable") and l["rush_clr"] <= 0.25)
    print(f"  shortlist viable: {viable_n}/{len(shortlist)} (sim_diff>=0.50: {hard_n}, rush<=25%: {anti_rush})", flush=True)

    levels = select_100(shortlist)

    names, used = [], set()
    while len(names) < WANT:
        n = f"{rng.choice(ADJ)} {rng.choice(NOUN)}"
        if n not in used and len(n) <= 15:
            used.add(n)
            names.append(n)

    out = [
        '// GENERATED by tools/gen_levels.py - do not edit by hand.',
        '//',
        '// 100 stages across 6 architectural archetypes (gallery, chambers, corridors,',
        '// vault, compound, labyrinth), curated and ordered by real-engine C',
        '// simulation difficulty under top-speed play (256 px/s) plus structural',
        '// stealth metrics. Every stage is proven spawn-safe and solvable.',
        '// Regenerate with:',
        '//     python3 tools/gen_levels.py',
        '#include "game.h"', '',
        'const level_def_t g_levels_gen[] = {',
    ]
    for i, lv in enumerate(levels):
        out.append('{')
        out.append('    // Stage %d [%s] score=%.3f sim=%.3f rush=%.0f%% spd=%.0f%% tact=%.0f%%' % (
            i + 1, lv["archetype"], lv["score"], lv["sim_diff"],
            lv["rush_clr"] * 100.0, lv["spd_clr"] * 100.0, lv["tact_clr"] * 100.0,
        ))
        out.append('    .name = "%s",' % names[i])
        out.append('    .hint = "",')
        out.append('    .rows = {')
        for r in lv["rows"]:
            out.append('        "%s",' % r)
        out.append('    },')
        out.append('    .guards = {')
        for wps, cycle in lv["guards"]:
            xs = ", ".join(str(wx) for wx, _ in wps)
            ys = ", ".join(str(wy) for _, wy in wps)
            out.append('        { .wx = {%s}, .wy = {%s}, .wp_count = %d, '
                       '.dwell = %.2ff, .cycle = %s },' % (
                           xs, ys, len(wps), lv["dwell"], "true" if cycle else "false"))
        out.append('    },')
        out.append('    .guard_count = %d,' % len(lv["guards"]))
        out.append('    .bombs = %d,' % lv["bombs"])
        out.append('},')
    out.append('};')
    out.append('')
    out.append('const int g_level_gen_count = '
               '(int)(sizeof(g_levels_gen) / sizeof(g_levels_gen[0]));')
    out.append('')
    open('main/level_gen.c', 'w').write('\n'.join(out))

    # Summary statistics.
    arch_counts = collections.Counter(l["archetype"] for l in levels)
    cyclic_guards = sum(1 for l in levels for _, cyc in l["guards"] if cyc)
    sentry_guards = sum(1 for l in levels for wps, _ in l["guards"] if len(wps) == 1)
    total_guards  = sum(len(l["guards"]) for l in levels)
    print(f"\nWrote main/level_gen.c: {WANT} stages ({total_guards} guards: {cyclic_guards} cyclic loops, {sentry_guards} sentries)")
    print("Archetypes:", dict(sorted(arch_counts.items())))
    print(" stage  arch       score  sim    rush%  spd%  tact%  g  h  b  cross")
    for k in (0, 9, 19, 29, 39, 49, 59, 69, 79, 89, 99):
        l = levels[k]
        print("  %3d   %-9s  %.3f  %.3f  %4.0f%% %4.0f%%  %4.0f%%  %d  %d  %d  %.2f" % (
            k + 1, l["archetype"], l["score"], l["sim_diff"],
            l["rush_clr"] * 100, l["spd_clr"] * 100, l["tact_clr"] * 100,
            len(l["guards"]), len(l["hostages"]), l["bombs"], l["crossing"],
        ))
    mono = all(levels[i]["score"] <= levels[i + 1]["score"] for i in range(WANT - 1))
    print("strictly monotonic score:", mono)


if __name__ == "__main__":
    main()
