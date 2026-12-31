"""Writes a measuring script for the test rig: the given speed-up levels in turn, several times
over, 450 frames each, with pictures of the OTHER eye's view ("twin 1") just before and 12 frames after
every change of level (sw<k>_from<a>_a / sw<k>_to<b>_b) and twice with nothing changed.
usage: make_bench.py <out.rig> <level> <level> ... [rounds=3]"""
import sys
out_path = sys.argv[1]
levels = [int(x) for x in sys.argv[2:] if "=" not in x]
rounds = int(next((x.split("=")[1] for x in sys.argv[2:] if x.startswith("rounds=")), 3))
out = ["# Speed-up levels " + ", ".join(map(str, levels)) + " in turn (make_bench.py); bench_table.py and compare_shots.py read the results.",
       "log bench: settle", "wait 1300", "timing 1", "twin 0", "wait 4", "shot eyes_L", "twin 1", "wait 2", "shot eyes_R", "wait 2", "shot eyes_R2", f"set VR_SpeedUps {levels[0]}", "wait 60"]
k, prev = 0, levels[0]
for r in range(rounds):
    for lv in levels:
        if lv != prev:
            k += 1
            out += [f"shot sw{k}_from{prev}_a", f"set VR_SpeedUps {lv}", "wait 12", f"shot sw{k}_to{lv}_b", "wait 60"]
            prev = lv
        else:
            out += [f"shot same{r}_a", "wait 12", f"shot same{r}_b", "wait 60"]
        out += [f"log bench: level {lv} begins", "wait 450", f"log bench: level {lv} ends"]
out += ["set VR_SpeedUps 0", "twin 0", "timing 0", "wait 60", "log bench: done"]
open(out_path, "w", encoding="ascii", newline="\r\n").write("\n".join(out) + "\n")
print(len(out), "lines")
