"""Deterministic 2D rectangle packer (MaxRects-BSSF) minimizing compacted NPOT atlas area."""

from __future__ import annotations

import math
from dataclasses import dataclass


@dataclass(frozen=True)
class PackItem:
    key: object
    w: int
    h: int


@dataclass(frozen=True)
class PackResult:
    width: int
    height: int
    positions: dict[object, tuple[int, int]]  # key -> (x, y)


def _maxrects_bssf(items: list[tuple[object, int, int]], bin_w: int, bin_h: int) -> dict[object, tuple[int, int]] | None:
    """Packs (key, pw, ph) into bin_w x bin_h using MaxRects Best Short Side Fit. Returns placements or None."""
    # Free rectangles as (x, y, w, h).
    free: list[tuple[int, int, int, int]] = [(0, 0, bin_w, bin_h)]
    placed: dict[object, tuple[int, int]] = {}

    for key, pw, ph in items:
        best_score = None
        best_rect = None
        for fx, fy, fw, fh in free:
            if pw <= fw and ph <= fh:
                leftover_h = fw - pw
                leftover_v = fh - ph
                short_side = leftover_h if leftover_h < leftover_v else leftover_v
                long_side = leftover_v if leftover_h < leftover_v else leftover_h
                score = (short_side, long_side, fy, fx)
                if best_score is None or score < best_score:
                    best_score = score
                    best_rect = (fx, fy, pw, ph)
        if best_rect is None:
            return None

        px, py, rw, rh = best_rect
        px2, py2 = px + rw, py + rh
        placed[key] = (px, py)

        # Split every intersecting free rectangle.
        kept: list[tuple[int, int, int, int]] = []
        created: list[tuple[int, int, int, int]] = []
        for r in free:
            fx, fy, fw, fh = r
            fx2 = fx + fw
            fy2 = fy + fh
            if px >= fx2 or px2 <= fx or py >= fy2 or py2 <= fy:
                kept.append(r)
                continue
            if px > fx:
                created.append((fx, fy, px - fx, fh))
            if px2 < fx2:
                created.append((px2, fy, fx2 - px2, fh))
            if py > fy:
                created.append((fx, fy, fw, py - fy))
            if py2 < fy2:
                created.append((fx, py2, fw, fy2 - py2))

        # Untouched rectangles in `kept` are already mutually non-contained; only newly created
        # splits can be contained in `kept` or in another newly created rectangle.
        if created:
            # Drop splits contained in any untouched rectangle.
            surviving: list[tuple[int, int, int, int]] = []
            for r in created:
                rx, ry, rw2, rh2 = r
                rx2 = rx + rw2
                ry2 = ry + rh2
                contained = False
                for ox, oy, ow, oh in kept:
                    if ox <= rx and oy <= ry and ox + ow >= rx2 and oy + oh >= ry2:
                        contained = True
                        break
                if not contained:
                    surviving.append(r)
            # Prune surviving splits against each other (largest area first).
            if len(surviving) > 1:
                surviving.sort(key=lambda r: -(r[2] * r[3]))
                unique_new: list[tuple[int, int, int, int]] = []
                for r in surviving:
                    rx, ry, rw2, rh2 = r
                    rx2 = rx + rw2
                    ry2 = ry + rh2
                    contained = False
                    for ox, oy, ow, oh in unique_new:
                        if ox <= rx and oy <= ry and ox + ow >= rx2 and oy + oh >= ry2:
                            contained = True
                            break
                    if not contained:
                        unique_new.append(r)
                kept.extend(unique_new)
            else:
                kept.extend(surviving)
        free = kept

    return placed


def _candidate_widths(w_min: int, total_area: int, max_side: int) -> list[int]:
    """Deterministic set of candidate bin widths around sqrt(total_area) up to max_side."""
    if w_min > max_side:
        return []
    if total_area <= 0:
        return [w_min]
    side = max(w_min, int(math.ceil(math.sqrt(total_area))))
    cands = {w_min, max_side, min(max_side, side)}
    # Aspect-ratio sweep from 0.5x to 2.2x sqrt(area) in ~12 steps.
    for num in (55, 70, 82, 92, 100, 108, 118, 132, 150, 175, 210):
        w = int(math.ceil(side * num / 100.0))
        if w_min <= w <= max_side:
            cands.add(w)
    # Powers of two in range (often align well with uniform sprite grids).
    p = 1
    while p <= max_side:
        if p >= w_min:
            cands.add(p)
        p <<= 1
    ordered = sorted(cands)
    # Deduplicate widths within 2% of an already-kept candidate (preserving w_min and max_side).
    filtered = [ordered[0]]
    for w in ordered[1:-1]:
        if w >= filtered[-1] * 1.02 + 2:
            filtered.append(w)
    if len(ordered) > 1 and ordered[-1] != filtered[-1]:
        filtered.append(ordered[-1])
    return filtered


def pack_rects(
    items: list[PackItem],
    max_side: int = 4096,
    gutter: int = 0,
    max_pixels: int = 0,
) -> PackResult | None:
    """Packs `items` into the smallest-area NPOT rectangle <= max_side x max_side with at least `gutter` pixels
    between adjacent items. Returns PackResult or None if no valid packing fits."""
    if not items:
        return PackResult(1, 1, {})
    if gutter < 0:
        raise ValueError(f"gutter must be >= 0, got {gutter}")
    for it in items:
        if it.w <= 0 or it.h <= 0:
            raise ValueError(f"non-positive item size {it}")
        if it.w > max_side or it.h > max_side:
            return None

    # Special case: single item needs no search or gutter!
    if len(items) == 1:
        it = items[0]
        if max_pixels > 0 and it.w * it.h > max_pixels:
            return None
        return PackResult(it.w, it.h, {it.key: (0, 0)})

    # Padded items for interior spacing; outer trailing gutter is trimmed when computing final bounds.
    padded_map = {it.key: (it.w, it.h) for it in items}
    orderings = [
        # 1. Max side descending, then area descending.
        sorted(items, key=lambda it: (-max(it.w, it.h), -(it.w * it.h), -it.h, -it.w, str(it.key))),
        # 2. Height descending, then width descending (ideal for horizontal animation strips).
        sorted(items, key=lambda it: (-it.h, -it.w, str(it.key))),
        # 3. Area descending, then max side descending.
        sorted(items, key=lambda it: (-(it.w * it.h), -max(it.w, it.h), -it.h, str(it.key))),
    ]

    w_min = max(it.w for it in items)
    total_area = sum((it.w + gutter) * (it.h + gutter) for it in items)
    widths = _candidate_widths(w_min, total_area, max_side)
    # Also include exact sum of widths if <= max_side (single-row strip).
    sum_w = sum(it.w for it in items) + gutter * (len(items) - 1)
    if w_min <= sum_w <= max_side and sum_w not in widths:
        widths.append(sum_w)
        widths.sort()

    best: PackResult | None = None
    best_score = None
    raw_item_area = sum(it.w * it.h for it in items)

    for oi, ordering in enumerate(orderings):
        if oi >= 1 and best is not None and raw_item_area / (best.width * best.height) >= 0.92:
            break
        packed_items = [(it.key, it.w + gutter, it.h + gutter) for it in ordering]
        for cand_w in widths:
            # Allow extra `gutter` slack in bin dimensions so the rightmost/bottommost item's trailing gutter
            # doesn't reject a tight fit within max_side.
            placed = _maxrects_bssf(packed_items, cand_w + gutter, max_side + gutter)
            if placed is None:
                continue
            actual_w = max(x + padded_map[k][0] for k, (x, _) in placed.items())
            actual_h = max(y + padded_map[k][1] for k, (_, y) in placed.items())
            if actual_w > max_side or actual_h > max_side:
                continue
            area = actual_w * actual_h
            if max_pixels > 0 and area > max_pixels:
                continue
            score = (area, max(actual_w, actual_h), actual_w)
            if best_score is None or score < best_score:
                best_score = score
                best = PackResult(actual_w, actual_h, placed)

    return best
