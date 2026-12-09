"""Score a guided-test serial log phase by phase against what each phase must show.
Usage: python3 tests/analyze_guided.py <serial log with "# phase" marks and ratio lines>
"""
import re
import sys

STATES = ["EMPTY", "PRESENCE", "MOTION", "FALL_CANDIDATE", "FALL_ALERT"]
# phase index -> (name, states that count as correct)
EXPECT = {
    1: ("empty", {0}),
    2: ("wave hand", {1, 2}),
    3: ("hands away", {0, 1}),
    4: ("sit still by gap", {1, 2}),
    5: ("walk away from gap", {0, 1}),
    6: ("walk through gap", {1, 2}),
    8: ("frozen after fall", {3, 4}),
}

phases, rows, events = [], [], []
for line in open(sys.argv[1], errors="replace"):
    parts = line.split(" ", 1)
    if len(parts) < 2:
        continue
    t, body = float(parts[0]), parts[1].strip()
    m = re.match(r"# phase (\d) (.*)", body)
    if m:
        phases.append((t, int(m[1]), m[2]))
    elif body.startswith("#") and "dbg" not in body:
        events.append((t, body))
    m = re.match(r"ratio:([\d.]+),jitter:([\d.]+),.*state:(\d),pps:(\d+)", body)
    if m:
        rows.append((t, float(m[1]), float(m[2]), int(m[3]), int(m[4])))

# a log can hold several runs: score only the last one (from its last "phase 0")
starts = [i for i, p in enumerate(phases) if p[1] == 0]
if starts:
    phases = phases[starts[-1]:]
    events = [(t, e) for t, e in events if t >= phases[0][0] - 1]
for t, e in events:
    print(f"{t:7.1f} {e[:150]}")
print()
if not phases:
    sys.exit("no '# phase' marks: was the guided test started?")
score = []
for i, (a, idx, name) in enumerate(phases):
    z = phases[i + 1][0] if i + 1 < len(phases) else a + 20
    w = [r for r in rows if a + 1.5 <= r[0] < z]  # skip the first 1.5 s: people are still moving into place
    if not w:
        continue
    cnt = [sum(r[3] == k for r in w) for k in range(5)]
    rs = sorted(r[1] for r in w)
    js = sorted(r[2] for r in w)
    line = (f"{idx} {name[:34]:34s} ratio med {rs[len(rs)//2]:5.2f} max {rs[-1]:5.2f} | jitter med {js[len(js)//2]:.2f} "
            f"| " + " ".join(f"{STATES[k][:4]}{100*cnt[k]//len(w):3d}%" for k in range(5) if cnt[k]))
    if idx in EXPECT:
        exp_name, good = EXPECT[idx]
        ok = sum(cnt[k] for k in good) / len(w)
        score.append((exp_name, ok))
        line += f"  -> {'OK ' if ok >= 0.6 else 'BAD'} {ok*100:.0f}% correct"
    print(line)
print()
alerts = [t for t, e in events if "FALL ALERT" in e]
fall_start = next((a for a, idx, _ in phases if idx == 7), None)
false_alerts = [t for t in alerts if fall_start is None or t < fall_start]
print(f"fall alerts: {len(alerts)} (false, before the fall phase: {len(false_alerts)})")
print("overall:", "PASS" if score and all(ok >= 0.6 for _, ok in score) and not false_alerts else "NEEDS WORK")
