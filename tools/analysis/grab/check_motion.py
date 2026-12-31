"""Checks the game's motion picture in a grab set against the cameras the mod recorded.

For each frame after the first: where does each pixel's point land in an earlier frame's camera,
if nothing moved by itself? That is compared with what the game's motion picture says, for the
previous frame (the other eye) and for the frame before that (the same eye). Then the unlit colour
picture is used as a view-independent test: fetch the previous frame's colour where the motion
says the point was, and see how well it matches.

    python check_motion.py <set> [output folder for pictures]
"""
import os
import sys

import numpy as np
from PIL import Image
from scipy.ndimage import map_coordinates

import grab


def camera_prediction(f_now, f_then, depth):
    """Movement in pixels (now - then) and the depth value then, for points that did not move."""
    h, w = depth.shape
    l, r, t, b = f_now["frustum"]
    near = f_now["near"]
    x = np.arange(w, dtype=np.float64)[None, :]
    y = np.arange(h, dtype=np.float64)[:, None]
    tx = l + (x + 0.5) / w * (r - l)
    ty = t - (y + 0.5) / h * (t - b)
    z = np.maximum(depth.astype(np.float64), 1e-9)
    dist = near / z
    wn, wt = f_now["world"].astype(np.float64), f_then["world"].astype(np.float64)
    rel = [wn[3, k] - wt[3, k] + dist * (tx * wn[0, k] + wn[1, k] + ty * wn[2, k]) for k in range(3)]
    side = sum(rel[k] * wt[0, k] for k in range(3))
    fwd = sum(rel[k] * wt[1, k] for k in range(3))
    up = sum(rel[k] * wt[2, k] for k in range(3))
    lt, rt, tt, bt = f_then["frustum"]
    xp = (side / fwd - lt) / (rt - lt) * w - 0.5
    yp = (tt - up / fwd) / (tt - bt) * h - 0.5
    return x - xp, y - yp, near / fwd


def sample(img, xs, ys):
    out = [map_coordinates(img[..., c].astype(np.float32), [ys, xs], order=1, mode="nearest") for c in range(img.shape[2])]
    return np.stack(out, axis=-1)


def save(a, path):
    Image.fromarray((np.clip(a, 0, 1) * 255 + 0.5).astype(np.uint8)).resize((a.shape[1] // 2, a.shape[0] // 2), Image.BILINEAR).save(path)


if __name__ == "__main__":
    n = int(sys.argv[1])
    out = sys.argv[2] if len(sys.argv) > 2 else None
    frames = grab.load_set(n, names={"motion", "depth", "colour"})
    for i in range(1, len(frames)):
        f = frames[i]
        depth = f["pictures"]["depth"]["depth"]
        h, w = depth.shape
        dx, dy, dz = grab.decode_motion(f["pictures"]["motion"])
        gx, gy = dx * w, dy * h
        solid = depth > 0
        print(f"\nframe {i} (stamp {f['stamp']}, eye {f['eye']}): {solid.mean() * 100:.0f}% of the picture is solid world")
        best = None
        for back in (1, 2):
            if i - back < 0:
                continue
            px, py, pz = camera_prediction(f, frames[i - back], depth)
            ex, ey = (gx - px)[solid], (gy - py)[solid]
            err = np.hypot(ex, ey)
            print(f"  against the camera of {back} frame(s) back (eye {frames[i - back]['eye']}): the motion picture differs by "
                  f"median {np.median(err):.2f} px (x {np.median(np.abs(ex)):.2f}, y {np.median(np.abs(ey)):.2f}); "
                  f"within 0.5 px: {(err < 0.5).mean() * 100:.0f}%, within 2 px: {(err < 2).mean() * 100:.0f}%; "
                  f"camera-only movement itself: median {np.median(np.hypot(px, py)[solid]):.1f} px")
            if back == 1:
                best = (px, py, pz)
        px, py, pz = best
        err = np.hypot(gx - px, gy - py)
        # depth change: alpha of the motion picture against the camera's prediction
        ez = (dz - (depth - pz))[solid & (err < 0.5)]
        print(f"  depth change (alpha), where the motion agrees with the camera: differs by median {np.median(np.abs(ez)):.6f} "
              f"(depth values there: median {np.median(depth[solid]):.4f})")

        # Things that moved by themselves: where the game's motion differs from camera-only.
        movers = solid & (err > 2.0)
        print(f"  moved by themselves (motion differs from the camera by more than 2 px): {movers.mean() * 100:.1f}% of the picture")

        # View-independent test with the unlit colour: previous frame's colour fetched where the
        # point was, against this frame's colour. Only where the previous frame's depth agrees
        # that the same surface was there.
        prev = frames[i - 1]
        col_now = f["pictures"]["colour"][..., :3].astype(np.float32)
        col_prev = prev["pictures"]["colour"][..., :3]
        depth_prev = prev["pictures"]["depth"]["depth"]
        xs = np.arange(w, dtype=np.float64)[None, :] + np.zeros((h, 1))
        ys = np.arange(h, dtype=np.float64)[:, None] + np.zeros((1, w))
        results = {}
        # (The motion picture's alpha is NOT a usable depth change: on most of the solid world it
        # holds something else. So "the same surface" is judged by the depth barely changing.)
        for label, mx, my, zexp in (("game's motion", gx, gy, depth), ("camera only", px, py, depth), ("no movement", 0 * gx, 0 * gy, depth)):
            sx, sy = xs - mx, ys - my
            inside = (sx >= 0) & (sx <= w - 1) & (sy >= 0) & (sy <= h - 1)
            fetched = sample(col_prev, sx, sy)
            zprev = map_coordinates(depth_prev, [sy, sx], order=0, mode="nearest")
            same = inside & (np.abs(zprev - zexp) <= np.maximum(0.08 * depth, 0.0005))
            diff = np.abs(fetched - col_now).mean(axis=2)
            results[label] = (diff, same)
        for region_name, region in (("all solid world", solid), ("things that moved by themselves", movers)):
            if region.sum() < 100:
                continue
            line = f"  colour match, {region_name}:"
            for label, (diff, same) in results.items():
                ok = region & same
                line += f"  {label}: error {diff[ok].mean():.2f} of 255 on {ok.sum() / region.sum() * 100:.0f}%;"
            print(line)
        if out:
            os.makedirs(out, exist_ok=True)
            save(np.stack([np.clip(err / 8.0, 0, 1) * solid, movers * 1.0, (~solid) * 0.3], axis=2), os.path.join(out, f"g{n}_f{i}_motion_vs_camera.png"))
            diff_g = results["game's motion"][0] * results["game's motion"][1] * solid
            diff_c = results["camera only"][0] * results["camera only"][1] * solid
            save(np.stack([diff_c / 40.0, diff_g / 40.0, 0 * diff_g], axis=2), os.path.join(out, f"g{n}_f{i}_colour_error_camera_red_game_green.png"))
