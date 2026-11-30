"""Texture memory per level, from a pack.py run's report.json: the pages each of T2D's 19 levels draws from by the
scene data (the port's scenes.json), their bytes as RGBA 4444 and as RGBA8, and the union with the level's
briefing and HUD scenes it shares pages with. Levels in tools/coverage's order (docs/coverage.md).

Usage: python -I tools/vita-pack/levels.py [work/vita-pack/rgba4444/report.json]
"""

import json
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
# (coverage row, level name, level id); the id is the scene data's key level:<id>.
LEVELS = [
    (0, 'Desert Town', 11), (1, 'Cyberdyne Research', 13), (2, 'Cyberdyne Factory', 12), (3, 'Future War 1', 0),
    (4, 'Future War 2', 4), (5, 'Biker Bar', 1), (6, 'Truck Chase', 2), (7, 'Hospital', 3),
    (8, 'Cyberdyne HQ (level 5)', 5), (9, 'Cyberdyne HQ (level 6)', 6), (10, 'Cyberdyne HQ (level 7)', 7),
    (11, 'Freeway Chase', 8), (12, 'Steel Mill', 9), (13, 'Police Station', 14), (14, 'Future War 4', 15),
    (15, 'Future War 3', 10), (16, 'Future War 1 (story)', 16), (17, 'Future War 2 (story)', 17),
    (18, 'Future War 3 (story)', 18),
]
MB = 1024 * 1024


def main():
    path = Path(sys.argv[1]) if len(sys.argv) > 1 else REPO / 'work' / 'vita-pack' / 'rgba4444' / 'report.json'
    r = json.loads(path.read_text(encoding='utf-8'))
    sizes = r['page_sizes']
    page = r['page']
    out = ['| # | Level (id) | Scenes | Pages | Oversize | MiB as RGBA 4444 | MiB as RGBA8 |', '|---|---|---|---|---|---|---|']
    worst = (0, '')
    for row, name, lid in LEVELS:
        scenes = [s for s in r['per_scene'] if f'level:{lid}' in s['keys']]
        pages = sorted(set().union(*[set(s['pages']) for s in scenes]))
        b2 = sum(sizes[p][0] * sizes[p][1] * 2 for p in pages)
        over = sum(1 for p in pages if tuple(sizes[p]) != (page, page))
        out.append('| %d | %s (%d) | %s | %d | %d | %.0f | %.0f |' % (
            row, name, lid, ', '.join(s['scene'] for s in scenes), len(pages), over, b2 / MB, 2 * b2 / MB))
        worst = max(worst, (b2, name))
    total = sum(w * h * 2 for w, h in sizes)
    out.append('')
    out.append('All %d pages: %.0f MiB as RGBA 4444, %.0f MiB as RGBA8. Worst level: %s, %.0f MiB as RGBA 4444.' % (
        len(sizes), total / MB, 2 * total / MB, worst[1], worst[0] / MB))
    print('\n'.join(out))
    (path.parent / 'levels.md').write_text('\n'.join(out) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
