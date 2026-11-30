# /// script
# dependencies = ["pyserial", "matplotlib"]
# ///
"""Live plot of the CSI radar. Run: uv run plot.py [/dev/ttyUSB0]"""
import sys, collections, serial
import matplotlib.pyplot as plt
from matplotlib.animation import FuncAnimation

STATES = ["EMPTY", "PRESENCE", "MOTION", "FALL_CANDIDATE", "FALL_ALERT"]
port = serial.Serial(sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyUSB0", 921600, timeout=0.05)
ratio = collections.deque([0.0] * 300, maxlen=300)
fig, ax = plt.subplots(figsize=(10, 5))
line, = ax.plot(ratio, lw=2)
for y, c in ((1.5, "gold"), (4, "orange"), (7, "red")):
    ax.axhline(y, color=c, ls="--")
title = ax.set_title("waiting...")
ax.set_ylabel("motion score / empty-room baseline")

def update(_):
    while port.in_waiting:
        l = port.readline().decode(errors="replace").strip()
        if l.startswith("#"):
            print(l)
        elif l.startswith("ratio:"):
            d = dict(kv.split(":") for kv in l.split(","))
            ratio.append(float(d["ratio"]))
            title.set_text(f"{STATES[int(d['state'])]}   ({d['pps']} packets/s)")
    line.set_ydata(ratio)
    ax.set_ylim(0, max(8, max(ratio) * 1.1))
    return line, title

anim = FuncAnimation(fig, update, interval=100, cache_frame_data=False)
plt.show()
