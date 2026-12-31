"""Port compatibility verdicts: two runs' facts (gate.collect) compared into PASS / DIFF / FAIL, the --replay and Colab
rows, and the markdown report. Pure: no files, processes, caches or locks; gate.py runs things and imports these by
name (gate.compare, gate.report_md, ... stay importable from gate). docs/gate.md says what each result means.
"""

import re

FRAME = re.compile(r"\bf=(\d+)\b")
SHOT = re.compile(r"shot-(\d+)")
# A Colab row's evidence (colab_result): Linux with the null renderer, so no state hash or screenshots are compared
# with anything; its PASS says less than a local one (docs/gate.md, "Colab").
COLAB_COVERAGE = "reduced"
COLAB_NOTE = "reduced coverage: Colab (Linux, null renderer) compares traces, death frames and exit codes only"


def shot_frame(name):
    m = SHOT.search(name)
    return int(m.group(1)) if m else None


def missing_evidence(f, route):
    """What one run should have left for compare() and didn't, as notes (empty when complete).

    Every run has RADICAL_STATE_HASH=1, so it writes one state record per frame it ran: the route's frames, or, when
    the game called Application.Quit, the frames up to the one it quit in (the icall report's "Frames completed").
    Every frame in route["shots"] must have a screenshot. A run missing any of it can't be called identical to
    another: whatever isn't there wasn't compared."""
    out = []
    frames = {fr for fr, _ in f.get("state", [])}
    expect = f.get("frames_done") if f.get("quit") and f.get("frames_done") is not None else route.get("frames")
    if not frames:
        out.append("no state hash records (state.tsv missing or empty)")
    elif expect is not None:
        lost = sorted(set(range(expect)) - frames)
        if lost:
            out.append(f"state hash records for {expect - len(lost)} of {expect} frames (none from f={lost[0]})")
    got = {shot_frame(n) for n in f.get("shots", {})}
    lost = sorted(set(route.get("shots") or []) - got)
    if lost:
        out.append(f"no shot at {', '.join(str(x) for x in lost)}")
    return out


def validate_expect(expect, where="route"):
    """Validate a route's `expect` value: None/absent, or a list of non-empty strings.

    Guards against writing a scalar string (which would iterate character-by-character and falsely pass) or an empty
    substring (which matches every trace line)."""
    if expect is None:
        return []
    if not isinstance(expect, list) or any(not isinstance(e, str) or not e for e in expect):
        raise ValueError(f"{where}: expect must be a list of non-empty strings, got {expect!r}")
    return expect


def missing_expected(f, route):
    """The route's `expect` lines that a run's traces lack: each entry must be a substring of one trace line (the
    lines the game's `traces` prefixes pick). A route that two broken sides play alike still fails on them."""
    expected = validate_expect(route.get("expect"))
    return [e for e in expected if not any(e in t for t in f.get("traces", []))]


def compare(base, cand, route, sides=("base", "candidate")):
    """PASS / DIFF / FAIL, the first differing frame, and notes, for one route's two runs. FAIL when a run failed,
    left incomplete evidence (missing_evidence), or lacks a line in the route's `expect` (missing_expected): a PASS
    means everything the route asks for was there and identical."""
    notes, firsts = [], []
    status = "PASS"
    for side, f in zip(sides, (base, cand)):
        if f["rc"] != 0:
            status = "FAIL"
            notes.append(f"{side} exit {f['rc']}")
        if not f["log_lines"]:
            status = "FAIL"
            notes.append(f"{side} wrote no radical.log")
        lost = missing_evidence(f, route)
        if lost:
            status = "FAIL"
            notes += [f"{side}: {n}" for n in lost]
        missing = missing_expected(f, route)
        if missing:
            status = "FAIL"
            notes.append(f"{side} lacks expected " + ", ".join(f"'{e}'" for e in missing))
    if base["exceptions"] != cand["exceptions"]:
        notes.append(f"exceptions {base['exceptions']}→{cand['exceptions']}")
    tb, tc = base["traces"], cand["traces"]
    if tb != tc:
        for i in range(max(len(tb), len(tc))):
            a = tb[i] if i < len(tb) else None
            b = tc[i] if i < len(tc) else None
            if a != b:
                m = FRAME.search(a or b or "")
                f = int(m.group(1)) if m else None
                if f is not None:
                    firsts.append(f)
                notes.append(f"traces part at line {i + 1}" + (f" (f={f})" if f is not None else "")
                             + f", {len(tb)}→{len(tc)} lines")
                break
    sb, sc = dict(base["state"]), dict(cand["state"])
    state_differs = False
    if sb and sc:  # a side without any is FAIL above
        diff = [f for f in sorted(set(sb) & set(sc)) if sb[f] != sc[f]]
        if diff:
            firsts.append(diff[0])
            notes.append(f"state hash differs from f={diff[0]}")
        elif set(sb) != set(sc):  # one run went on (or stopped) where the other didn't: a game that quit, say
            firsts.append(min(set(sb) ^ set(sc)))
            notes.append(f"state hash frames {len(sb)}→{len(sc)}")
        state_differs = bool(diff) or set(sb) != set(sc)
    shots_b, shots_c = base["shots"], cand["shots"]
    bad = sorted(n for n in set(shots_b) | set(shots_c) if shots_b.get(n) != shots_c.get(n))
    if bad:
        fr = [shot_frame(n) for n in bad if shot_frame(n) is not None]
        if fr:
            firsts.append(min(fr))
        notes.append(f"{len(bad)}/{len(set(shots_b) | set(shots_c))} shots differ ({', '.join(bad[:3])}"
                     + (", ..." if len(bad) > 3 else "") + ")")
    if base["death"] != cand["death"]:
        notes.append(f"death frame {base['death']}→{cand['death']}")
        if base["death"] and cand["death"]:
            firsts.append(min(base["death"], cand["death"]))
    expect = route.get("death")
    if expect and base["death"] != expect:
        notes.append(f"base death {base['death']} ≠ baseline {expect}")
    differs = (tb != tc or bad or base["death"] != cand["death"] or base["exceptions"] != cand["exceptions"]
               or state_differs)
    if status == "PASS" and differs:
        status = "DIFF"
    return {"status": status, "first": min(firsts) if firsts else None, "notes": notes,
            "death": (base["death"], cand["death"]), "expect_death": expect}


def replay_result(facts, game, name, route, n):
    """--replay: every run against the first. PASS when all are identical; else the worst result, the earliest first
    differing frame, and which runs differ."""
    first = facts[(game, name, "run1")]
    status, firsts, notes, deaths = "PASS", [], [], [first["death"]]
    missing = missing_expected(first, route)
    if missing:
        status = "FAIL"
        notes.append("run1 lacks expected " + ", ".join(f"'{e}'" for e in missing))
    for i in range(2, n + 1):
        c = compare(first, facts[(game, name, f"run{i}")], route, sides=("run1", f"run{i}"))
        deaths.append(c["death"][1])
        if c["status"] != "PASS":
            status = "FAIL" if "FAIL" in (status, c["status"]) else "DIFF"
            rem = [n_ for n_ in c["notes"] if not n_.startswith(("base death", "run1 lacks expected"))]
            if rem:
                notes.append(f"run{i}: " + "; ".join(rem))
            if c["first"] is not None:
                firsts.append(c["first"])
    expect = route.get("death")
    if expect and any(d != expect for d in deaths):
        notes.append("deaths " + ", ".join(str(d) for d in deaths) + f" (baseline {expect})")
    return {"status": status, "first": min(firsts) if firsts else None, "notes": notes,
            "death": (first["death"], first["death"] if len(set(deaths)) == 1 else "/".join(map(str, deaths))),
            "expect_death": expect}


def colab_result(rep, r):
    """A Colab A/B's ab-report.json (colab_build.py run --ab) as a row, for route `r`."""
    notes, firsts, status = [], [], "PASS"
    for side in ("base", "pr"):
        if rep[side].get("rc") != 0:
            status = "FAIL"
            notes.append(f"{side} exit {rep[side].get('rc')}")
    ftd = rep.get("first_trace_diff")
    if not rep.get("traces_identical", True) and ftd:
        m = FRAME.search(ftd.get("base") or ftd.get("pr") or "")
        if m:
            firsts.append(int(m.group(1)))
        notes.append(f"traces part at line {ftd.get('line', 0) + 1}" + (f" (f={m.group(1)})" if m else ""))
    bad = [s["shot"] for s in rep.get("shot_results", []) if s.get("status") != "identical"]
    if bad:
        fr = [shot_frame(n) for n in bad if shot_frame(n) is not None]
        if fr:
            firsts.append(min(fr))
        notes.append(f"{len(bad)} shots differ")
    d = rep.get("death_frame", {})
    death = (d.get("base"), d.get("pr"))
    if death[0] != death[1]:
        notes.append(f"death frame {death[0]}→{death[1]}")
    if r.get("death") and death[0] != r["death"]:
        notes.append(f"base death {death[0]} ≠ baseline {r['death']}")
    notes.append(COLAB_NOTE)
    if validate_expect(r.get("expect")):
        notes.append("expect not checked on Colab")
    if status == "PASS" and (bad or not rep.get("traces_identical", True) or death[0] != death[1]):
        status = "DIFF"
    return {"status": status, "first": min(firsts) if firsts else None, "notes": notes, "death": death,
            "expect_death": r.get("death"), "coverage": COLAB_COVERAGE}


def check_notes(c):
    """A check row's notes: why it failed, or what it built or ran."""
    if c["check"] == "tool tests":
        failed = [s for s in c.get("suites", []) if s["status"] != "PASS"]
        if failed:
            return "; ".join(f"`{s['dir']}`: {s['error']}".replace("|", "\\|") for s in failed)
        return f"{sum(s['ran'] for s in c.get('suites', []))} tests in {len(c.get('suites', []))} folders"
    if c["status"] != "PASS":
        return f"`{c.get('error', '')}`".replace("|", "\\|")
    return c.get("summary", "")


def report_md(rows, meta):
    title = (f"{meta['base']}, {meta['replay']} runs of each route" if meta.get("replay")
             else f"{meta['candidate']} vs {meta['base']}")
    out = [f"### Port compatibility: {title} ({meta['tier']} tier)", "",
           "| Game | Route | Frames | Result | First diff | " + ("Death (each run)" if meta.get("replay")
                                                                  else "Death (base → cand)") + " | Notes |",
           "|---|---|---:|---|---:|---|---|"]
    for m in meta.get("mismatches") or []:
        out[1:1] = ["", f"> **{m}**", ""]
    for r in rows:
        d = r["death"]
        death = "" if d == (None, None) else (f"{d[0]}" if d[0] == d[1] else f"{d[0]} → {d[1]}")
        result = f"**{r['status']}**" + (" (reduced)" if r.get("coverage") == COLAB_COVERAGE else "")
        out.append(f"| {r['game']} | {r['route']} | {r['frames']} | {result} | {'' if r['first'] is None else r['first']} | {death} | "
                   f"{'; '.join(n.replace('|', '\\|') for n in r['notes'])} |")
    if not rows:
        out[2:4] = ["No game runs."]
    checks = meta.get("checks") or []
    if checks:
        out += ["", "| Check | Game | Result | Time | Notes |", "|---|---|---|---:|---|"]
        for c in checks:
            notes = [check_notes(c)]
            if c.get("base"):
                notes.append(f"base: {c['base']}" + (" (the change brought it)" if c["base"] == "PASS" else
                                                     " (not this change's)"))
            out.append(f"| {c['check']} | {c.get('game', '')} | **{c['status']}** | "
                       f"{'cached' if c.get('cached') else str(c.get('seconds', '')) + ' s'} | "
                       f"{'; '.join(n for n in notes if n)} |")
    counts = {s: sum(1 for r in rows if r["status"] == s) for s in ("PASS", "DIFF", "FAIL")}
    reduced = sum(1 for r in rows if r.get("coverage") == COLAB_COVERAGE)
    tool = meta.get("colab_tool")
    failed_checks = sum(1 for c in checks if c["status"] != "PASS")
    out += ["", f"{counts['PASS']} pass, {counts['DIFF']} diff, {counts['FAIL']} fail"
            + (f"; checks {len(checks) - failed_checks} pass, {failed_checks} fail" if checks else "")
            + (f" ({reduced} with reduced coverage: Colab compares traces, death frames and exit codes only)"
               if reduced else "") + f". Runtime: {meta['runtime']}. "
            + (f"Base runs: {meta['base_cache']}. " if meta.get("base_cache") else "")
            + (f"Candidates: {meta['candidate_cache']}. " if meta.get("candidate_cache") else "")
            + (f"Colab tool: {tool['name']} sha256 {tool['sha256'][:16]} ({tool['bytes']} bytes). " if tool else "")
            + f"Generated by `tools/gate/gate.py` ({meta['elapsed']})."]
    out += gpu_cost_md(rows)
    return "\n".join(out) + "\n"


# ---------------------------------------------------------------- the Vita GPU time estimate (docs/gpu-cost.md)
# Every local run has RADICAL_GPU_COST=1, so it writes work/run/gpu-cost.tsv: one row a frame, est_ms the frame's
# estimated Vita GPU time, top its largest contributors. Over budget is a warning, never a FAIL or a DIFF.
GPU_BUDGET_MS = 14.0  # a 60 Hz frame (16.7 ms) less the time a scene's CPU side and the display need
GPU_SEGMENT_GAP = 15  # frames over budget this close together are one segment
GPU_SEGMENT_MIN = 10  # a segment has at least this many frames over budget; fewer are spikes
GPU_MAX_SEGMENTS = 20


def gpu_cost_summary(rows, budget=GPU_BUDGET_MS):
    """A run's gpu-cost.tsv rows (dicts with frame, est_ms, top) as the facts the report reads: p50, p99, max and its
    frame and contributors, and the frame ranges over budget."""
    est = [(int(r["frame"]), float(r["est_ms"]), r.get("top", "")) for r in rows]
    if not est:
        return None
    vals = sorted(v for _, v, _ in est)

    def q(p):
        return vals[min(len(vals) - 1, int(p * (len(vals) - 1) + 0.5))]

    worst = max(est, key=lambda x: x[1])
    ranges = []
    for f, v, top in est:
        if v <= budget:
            continue
        if ranges and f - ranges[-1]["last"] <= GPU_SEGMENT_GAP:
            r = ranges[-1]
            r["last"], r["over"] = f, r["over"] + 1
            if v > r["peak"]:
                r.update(peak=v, peak_frame=f, top=top)
        else:
            ranges.append({"first": f, "last": f, "over": 1, "peak": v, "peak_frame": f, "top": top})
    segments = [r for r in ranges if r["over"] >= GPU_SEGMENT_MIN]
    segments.sort(key=lambda r: -r["peak"] * r["over"])
    return {"frames": len(est), "budget": budget, "p50": round(q(0.5), 2), "p99": round(q(0.99), 2),
            "max": round(worst[1], 2), "max_frame": worst[0], "top": worst[2],
            "over": sum(r["over"] for r in ranges), "spikes": sum(1 for r in ranges if r["over"] < GPU_SEGMENT_MIN),
            "segments": [{k: (round(v, 2) if isinstance(v, float) else v) for k, v in r.items()}
                         for r in sorted(segments[:GPU_MAX_SEGMENTS], key=lambda r: r["first"])]}


def gpu_cost_compare(base, cand):
    """Warnings for one route: a segment over budget in the candidate that the base doesn't have (no base segment
    within 60 frames of it), or the candidate's p99 or max up by both 10% and 1 ms."""
    if not cand:
        return []
    out = []
    if base:
        for s in cand["segments"]:
            if not any(b["first"] - 60 <= s["last"] and s["first"] <= b["last"] + 60 for b in base["segments"]):
                out.append(f"new segment over {cand['budget']:g} ms: f{s['first']}-{s['last']} (peak {s['peak']} ms)")
        for k in ("p99", "max"):
            if cand[k] > base[k] * 1.1 and cand[k] - base[k] >= 1.0:
                out.append(f"{k} {base[k]} → {cand[k]} ms")
    return out


def gpu_cost_md(rows):
    """The report's section on the estimated Vita GPU time: one row per route that has the estimate."""
    have = [r for r in rows if r.get("gpu_cost")]
    if not have:
        return []
    budget = next(r["gpu_cost"]["cand"]["budget"] for r in have if r["gpu_cost"].get("cand"))
    out = ["", f"#### Estimated Vita GPU time (ms a frame; budget {budget:g} ms; a warning, not a failure)", "",
           "| Game | Route | p50 | p99 | max (frame) | Frames over | Segments over budget | Worst frame's top draws "
           "| Warnings |",
           "|---|---|---:|---:|---:|---:|---|---|---|"]
    for r in have:
        g = r["gpu_cost"]
        b, c = g.get("base"), g.get("cand")
        if not c:
            continue

        def two(k):
            return f"{c[k]}" if not b or b[k] == c[k] else f"{b[k]} → {c[k]}"
        segs = ", ".join(f"f{s['first']}-{s['last']} ({s['peak']})" for s in c["segments"]) or "none"
        if c["spikes"]:
            segs += f"; {c['spikes']} short"
        out.append(f"| {r['game']} | {r['route']} | {two('p50')} | {two('p99')} | {two('max')} (f{c['max_frame']}) | "
                   f"{c['over']} | {segs} | {c['top']} | {'; '.join(g.get('warnings', []))} |")
    return out
