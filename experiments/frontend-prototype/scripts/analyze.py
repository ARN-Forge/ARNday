"""Per-phase analysis of one measurement run (results/raw/<name>.{jsonl,csv}).

    python scripts/analyze.py <name> [--warmup 10]

Reports
  * frame statistics per orb state and per schedule mode (from page stats),
  * CPU / GPU / memory per phase: visible vs hidden (from host events),
  * memory trend: linear slope of private memory (whole run, and after a
    settling period), per-process-kind growth, JS heap range,
  * adaptive-quality tier changes, protocol counters, round-trip latency.
Writes results/<name>.analysis.json and prints a readable summary.
Standard library only.
"""
import csv
import json
import statistics
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RAW = ROOT / "results" / "raw"


def num(s):
    return float(str(s).replace(",", "."))


def slope_per_min(points):
    """Least-squares slope of (t_seconds, value) in value-units per minute."""
    if len(points) < 3:
        return None
    mx = statistics.fmean(t for t, _ in points)
    my = statistics.fmean(v for _, v in points)
    den = sum((t - mx) ** 2 for t, _ in points)
    if den == 0:
        return None
    return 60 * sum((t - mx) * (v - my) for t, v in points) / den


def main():
    name = sys.argv[1]
    warmup = 10.0
    if "--warmup" in sys.argv:
        warmup = float(sys.argv[sys.argv.index("--warmup") + 1])

    events, stats, tiers, rtts = [], [], [], []
    report = None
    for line in (RAW / f"{name}.jsonl").read_text(encoding="utf-8").splitlines():
        try:
            j = json.loads(line)
        except json.JSONDecodeError:
            continue
        p = j.get("page")
        if p and p.get("type") == "stats":
            p["_t"] = j["tMs"] / 1000
            stats.append(p)
        elif p and p.get("type") == "tier":
            tiers.append((round(j["tMs"] / 1000, 1), p["tier"], p["reason"]))
        elif j.get("host") == "rtt":
            rtts.append(j["ms"])
        elif j.get("host") == "protocol-test-report":
            report = j
        elif j.get("host"):
            events.append((j["tMs"] / 1000, j["host"]))

    # Hidden intervals from host events.
    hidden, start = [], None
    for t, e in events:
        if e == "web-hidden":
            start = t
        elif e == "web-visible" and start is not None:
            hidden.append((start, t))
            start = None
    if start is not None:
        hidden.append((start, float("inf")))

    def is_hidden(t, margin=2.0):
        """Inside a hidden interval, excluding `margin` s after each edge."""
        return any(a + margin <= t <= b for a, b in hidden)

    def near_edge(t, margin=2.0):
        return any(a - 0.5 <= t < a + margin or b - 0.5 <= t < b + margin for a, b in hidden)

    rows = list(csv.DictReader((RAW / f"{name}.csv").open(encoding="utf-8-sig")))
    samples = [dict(t=num(r["t"]), priv=num(r["privateMB"]), ws=num(r["wsMB"]),
                    cpu=num(r["cpuMachinePct"]), core=num(r["cpuOneCorePct"]), gpu=num(r["gpu3dPct"]),
                    kinds=r["privByKind"]) for r in rows]
    steady = [s for s in samples if s["t"] >= warmup]

    def phase(sel):
        xs = [s for s in steady if sel(s)]
        if not xs:
            return None
        gpus = [s["gpu"] for s in xs if s["gpu"] >= 0]
        return dict(samples=len(xs),
                    cpuMachinePct=round(statistics.fmean(s["cpu"] for s in xs), 2),
                    cpuOneCorePct=round(statistics.fmean(s["core"] for s in xs), 1),
                    gpu3dPct=round(statistics.fmean(gpus), 1) if gpus else None,
                    privateMB=round(statistics.fmean(s["priv"] for s in xs), 1))

    out = {"name": name, "durationS": samples[-1]["t"] if samples else 0}
    out["visible"] = phase(lambda s: not is_hidden(s["t"], 0) and not near_edge(s["t"]))
    out["hidden"] = phase(lambda s: is_hidden(s["t"])) if hidden else None
    out["hiddenIntervals"] = len(hidden)

    # Frames per state / schedule (visible windows only, skipping the first window after a resume).
    by_state, by_sched = defaultdict(list), defaultdict(list)
    for p in stats:
        if p["_t"] < warmup or p.get("frames", 0) == 0 or near_edge(p["_t"]):
            continue
        by_state[p["state"]].append(p)
        by_sched[p.get("schedule", "?")].append(p)

    def frames(ps):
        return dict(windows=len(ps),
                    fps=round(statistics.fmean(x["fps"] for x in ps), 2),
                    fpsMin=round(min(x["fps"] for x in ps), 1),
                    p95Ms=round(statistics.fmean(x["p95"] for x in ps), 2),
                    maxMs=round(max(x["max"] for x in ps), 1),
                    latePct=round(statistics.fmean(x["longFramePct"] for x in ps), 3),
                    targetFps=sorted({x.get("targetFps") for x in ps}))

    out["perState"] = {k: frames(v) for k, v in sorted(by_state.items())}
    out["perSchedule"] = {k: frames(v) for k, v in sorted(by_sched.items())}

    # Resume behaviour: first windows after each web-visible event.
    resumes = []
    for _, b in hidden:
        after = [p for p in stats if b < p["_t"] <= b + 3.5 and p.get("frames", 0) > 0]
        if after:
            resumes.append(dict(at=round(b, 1), firstWindowsFps=[round(p["fps"], 1) for p in after],
                                maxFrameMs=round(max(p["max"] for p in after), 1)))
    out["resumes"] = resumes

    # Memory trend.
    pts = [(s["t"], s["priv"]) for s in steady]
    late = [(t, v) for t, v in pts if t >= max(warmup, 600)]
    heap = [p["heapMB"] for p in stats if p.get("heapMB") is not None]
    kinds_first = steady[0]["kinds"] if steady else ""
    kinds_last = steady[-1]["kinds"] if steady else ""
    out["memory"] = dict(
        privateFirstMB=pts[0][1] if pts else None, privateLastMB=pts[-1][1] if pts else None,
        privateMaxMB=max(v for _, v in pts) if pts else None,
        slopeMBperMinAll=round(slope_per_min(pts), 4) if len(pts) > 2 else None,
        slopeMBperMinAfter10min=round(slope_per_min(late), 4) if len(late) > 2 else None,
        jsHeapMinMB=min(heap) if heap else None, jsHeapMaxMB=max(heap) if heap else None,
        jsHeapLastMB=heap[-1] if heap else None,
        kindsFirst=kinds_first, kindsLast=kinds_last)

    # Per-kind slope (renderer / gpu / browser ...).
    per_kind = defaultdict(list)
    for s in steady:
        for part in s["kinds"].split(";"):
            if "=" in part:
                k, v = part.split("=")
                per_kind[k].append((s["t"], num(v)))
    out["memory"]["slopeMBperMinByKindAfter10min"] = {
        k: round(slope_per_min([x for x in v if x[0] >= 600]), 4)
        for k, v in per_kind.items() if len([x for x in v if x[0] >= 600]) > 2}

    out["tierChanges"] = tiers
    if stats:
        last = stats[-1]
        out["protocol"] = last.get("protocol")
        out["lastState"] = last.get("state")
    if report:
        out["protocolTest"] = dict(sentInvalid=report["sentInvalid"], sentValid=report["sentValid"])
    if rtts:
        rtts.sort()
        out["rttMs"] = dict(count=len(rtts), median=round(rtts[len(rtts) // 2], 2),
                            p99=round(rtts[int(len(rtts) * 0.99)], 2), max=round(rtts[-1], 2))

    (ROOT / "results" / f"{name}.analysis.json").write_text(json.dumps(out, indent=2), encoding="utf-8")
    print(json.dumps(out, indent=2))


if __name__ == "__main__":
    main()
