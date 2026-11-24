#!/usr/bin/env python3
"""FrameMatter Build 4 measured-gate checks. Needs only `build.sh dylib`.

    python3 engine/tests/measured_gate_checks.py [--dylib path]

Covers the four additive wire fields (`overscan_gate=sampled`,
`overscan_gate_depth`, `overscan_gate_seed`, `overscan_gate_sample_divisor`)
and the 135 roll offset. Legacy gates, full-width exposure and the photo
centre must stay exactly where they were.
"""
import argparse
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import spk_ctypes as spk  # noqa: E402

BASE = {
    "film_stock": "kodak_portra_400",
    "print_stock": "kodak_supra_endura",
    "grain_active": False,
    "glare_active": False,
    "auto_exposure": False,
    "overscan_active": True,
    "overscan_format": "135",
    "overscan_gate": "sampled",
    "overscan_fog": 0.0,
    "overscan_leaks": 0.0,
    "overscan_camera_seed": 19,
    "overscan_frame_seed": 5,
    "overscan_gate_seed": 15,
    "overscan_gate_depth": 1.0,
    "overscan_gate_sample_divisor": 1,
    "overscan_roll_offset": 0,
}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--library")
    ap.add_argument("--dylib")
    args = ap.parse_args()
    lib = args.library or args.dylib

    bank_path = Path(__file__).resolve().parents[1] / "resources_product/gate_edges/profiles.json"
    bank = json.loads(bank_path.read_text())
    assert bank["version"] == 1 and bank["samples"] == 1024
    assert len(bank["profiles"]) == 8
    for row in bank["profiles"]:
        a = np.array(row["offsets_mm"])
        assert a.size == 1024 and np.isfinite(a).all() and abs(a).max() < 0.5
        assert abs(a[0]) < 1e-5 and abs(a[-1]) < 1e-5
        assert np.ptp(a) > 0.01

    photo = np.full((480, 720, 3), 0.035, np.float32)
    with spk.Engine(library=lib) as e:
        def render(**extra):
            p = dict(BASE)
            p.update(extra)
            s = e.open(photo, p)
            try:
                image, _ = s.render("full")
                again, _ = s.render("full", reprint=True)
            finally:
                s.close()
            assert np.array_equal(image, again), "reprint rerolled the saved gate"
            return image

        base = render()
        deep = render(overscan_gate_depth=4)
        assert not np.array_equal(base, deep), "depth has no visible effect"
        h, w = base.shape[:2]
        assert np.array_equal(base[h // 3:2 * h // 3, w // 3:2 * w // 3],
                              deep[h // 3:2 * h // 3, w // 3:2 * w // 3]), \
            "depth changed the photo centre"

        square = render(overscan_gate="square")
        assert not np.array_equal(base, square), "measured contour absent"
        assert np.array_equal(render(overscan_gate="square", overscan_gate_depth=1),
                              render(overscan_gate="square", overscan_gate_depth=4)), \
            "depth changed a legacy gate"

        assert not np.array_equal(base, render(overscan_gate_seed=16)), \
            "gate seed does not select another gate"
        assert not np.array_equal(base, render(overscan_gate_sample_divisor=4)), \
            "sample length does not change the gate"

        rolled = render(overscan_roll_offset=2)
        assert not np.array_equal(base, rolled), "roll offset does not move the edge print"

        wide_photo = np.full((350, 695, 3), 0.035, np.float32)
        with e.open(wide_photo, {**BASE, "overscan_format": "135_full_67"}) as s:
            wide1, _ = s.render("full")
        with e.open(wide_photo, {**BASE, "overscan_format": "135_full_67",
                                 "overscan_gate_depth": 4}) as s:
            wide4, _ = s.render("full")
        assert np.array_equal(wide1, wide4), "depth changed full-width exposure"

        for key, value in {
            "overscan_gate_seed": 1.5,
            "overscan_gate_sample_divisor": 1.5,
            "overscan_roll_offset": 0.5,
        }.items():
            p = dict(BASE)
            p[key] = value
            try:
                with e.open(photo, p):
                    pass
            except spk.EngineError:
                pass
            else:
                raise AssertionError(f"{key} accepted a fraction")

    print("PASS measured gate, depth, seed, sample length, roll offset and validation", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
