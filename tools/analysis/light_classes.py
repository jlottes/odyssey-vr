"""Looks at one saved comparison of the two eyes (vr_capture\\twincmp<n>_*.bin) for a fault in the
lighting that shows as light missing in one eye only (reported 12 Dec 2026: the shine on the
character's axe and armour gone in the right eye, on and off, in a cave at night).

The game sorts the screen's 16-pixel tiles into classes by what lights them and draws each class
with a lighting shader of its own. Two things are read from the saved buffers:

1. The light list (PassParams_clusteredLightsEvaluate_LightDataBuffer, 57344 bytes: 512 pairs
   (flags, where the light's record starts), then the records). The mod makes the other eye's
   copy itself and moves each light's place by the eye distance. Any difference between the eyes
   that is not the first three numbers of a light's record is a fault: the kinds of lights are
   spoiled for the other eye.
2. The tiles of each class (DeferredLightingTileCulling_CulledTileIndicesPerClass, 95 classes, and
   how many tiles each has, DrawIndirectPerTileClass, 1900 bytes). A class that holds thousands
   of tiles in one eye and none in the other says the two eyes do not agree on the kinds of
   lights. (The other eye's totals are a little lower where part of its picture is not drawn;
   that part shows as classes of its own, 0, 20 and 38 with one and the same count: no fault.)

    python light_classes.py <vr_capture folder> <n> [more n ...]
"""
import glob
import os
import sys

import numpy as np


def buffers(cap, n, size):
    out = {}
    for eye in "ab":
        files = glob.glob(os.path.join(cap, "twincmp%s_*_buffer_%dbytes_*_%s.bin" % (n, size, eye)))
        if not files:
            return None
        out[eye] = np.fromfile(sorted(files)[0], dtype=np.uint32)
    return out


def light_list(cap, n):
    b = buffers(cap, n, 57344)
    if b is None:
        print("  the light list: the same in both eyes or not saved with this set (nothing to say)")
        return
    a, o = b["a"], b["b"]
    limit = len(a)
    starts, last = [], 0
    for light in range(limit // 2):
        s = int(a[2 * light + 1])
        if s < 2 or s + 3 > limit or (light and s <= last) or 2 * light + 1 >= (starts[0] if starts else limit):
            break
        starts.append(s)
        last = s
    places = set()
    for s in starts:
        places.update((s, s + 1, s + 2))
    differ = np.nonzero(a != o)[0]
    odd = [int(i) for i in differ if int(i) not in places]
    print("  the light list: %d lights (records at %d ... %d); the eyes differ in %d numbers, %d of them not a light's place%s"
          % (len(starts), starts[0] if starts else 0, starts[-1] if starts else 0, len(differ), len(odd),
             "" if not odd else ": numbers " + ", ".join(str(i) for i in odd[:12]) + "  <-- the other eye's list is spoiled there"))
    if odd:
        pair = odd[0] // 2
        print("    (number %d belongs to the pair of light %d: flags %#x, record at %d in the game's eye; %#x, %#x in the other eye)"
              % (odd[0], pair, a[2 * pair], a[2 * pair + 1], o[2 * pair], o[2 * pair + 1]))
        after = len(starts)
        print("    (what follows the last light's pair in the game's eye: %s)" % " ".join("(%#x, %d)" % (a[2 * i], a[2 * i + 1]) for i in range(after, min(after + 4, limit // 2))))


def classes(cap, n):
    args = buffers(cap, n, 1900)
    if args is None:
        print("  the classes' sizes were not saved with this set (the same in both eyes, or no such buffer)")
        return
    count = {eye: args[eye].reshape(-1, 5)[:, 1] for eye in "ab"}
    lines = []
    for c in range(len(count["a"])):
        a, b = int(count["a"][c]), int(count["b"][c])
        if a == 0 and b == 0:
            continue
        mark = ""
        if (a == 0) != (b == 0) and max(a, b) >= 200:
            mark = "  <-- only in one eye"
        lines.append("    class %2d: the game's eye %6d tiles, the other eye %6d%s" % (c, a, b, mark))
    print("  tiles in each lighting class:")
    print("\n".join(lines))


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    for n in sys.argv[2:]:
        print("set %s:" % n)
        light_list(sys.argv[1], n)
        classes(sys.argv[1], n)
