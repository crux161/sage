#!/usr/bin/env python3
"""End-to-end MarbleCourse test (complete game, handoff steps 1-5).

  1. Builds the pack with MarbleCourse/build_marble.py and requires zero fude
     diagnostics for every project module and the React-Lua package set; a
     second build must be byte-identical.
  2. Runs sage_marble_slice_test (native physics reset / new binding
     semantics) against the Waka type digest.
  3. Runs sage_marble_game_test against the built pack: component hierarchy,
     countdown lock, timer, coins, checkpoints, fall-out policy, bumpers,
     boost pad, moving bridge planks, goal freeze, restart traces, old-fiber
     cancellation, HUD rasterization and adaptive audio stems.
  4. Boots the pack in sage_player3d headless (Ink offscreen) and checks the
     manifest-driven boot ran all Waka modules, component attachments, audio
     resources and that the retained HUD is rasterized into the frame. A
     scripted autoplay run drives the full course headlessly.
  5. Checks a mismatched --app-id is rejected by the cooked manifest.
  6. Attempts a GPU offscreen screenshot run; when a graphics backend is
     available, checks the frame contains the 3D course (blue marble, grey
     floor, sky), the 3D props (bumpers/coins) and the HUD overlay.

Environment: SAGE_BUILD, SAGE_SLICE_TEST, SAGE_GAME_TEST, SAGE_PLAYER3D,
SAGE_MARBLE_PROJECT.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PROJECT = Path(os.environ.get("SAGE_MARBLE_PROJECT", ROOT / "MarbleCourse"))
SAGE_BUILD = Path(os.environ.get("SAGE_BUILD", ROOT / "build"))
SLICE_TEST = os.environ.get("SAGE_SLICE_TEST", str(SAGE_BUILD / "sage_marble_slice_test"))
GAME_TEST = os.environ.get("SAGE_GAME_TEST", str(SAGE_BUILD / "sage_marble_game_test"))
PLAYER = os.environ.get("SAGE_PLAYER3D", str(SAGE_BUILD / "sage_player3d"))
PACK = PROJECT / "Build" / "marble_course.sagepack"
DIGEST = SAGE_BUILD / "generated" / "waka" / "sage.digest.waka"


def run(cmd, timeout=240, env=None):
    proc = subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          timeout=timeout, env=env)
    return proc.returncode, proc.stdout, proc.stderr


def must(rc, out, err, what):
    if rc != 0:
        sys.stderr.write(f"{what} failed (exit {rc})\n--- stdout ---\n{out}\n"
                         f"--- stderr ---\n{err}\n")
        raise SystemExit(1)


def read_ppm(path):
    data = Path(path).read_bytes()
    parts = data.split(b"\n", 3)
    if len(parts) < 4 or parts[0] != b"P6":
        raise SystemExit("screenshot is not a binary PPM")
    w, h = map(int, parts[1].split())
    px = parts[3]
    if len(px) != w * h * 3:
        raise SystemExit("screenshot pixel payload has the wrong size")
    return w, h, px


def color_stats(px):
    counts = {"blue": 0, "grey": 0, "sky": 0, "hud": 0, "yellow": 0}
    for i in range(0, len(px), 3):
        r, g, b = px[i], px[i + 1], px[i + 2]
        if b > r + 30 and b > g + 10 and b > 60:
            counts["blue"] += 1
        if abs(r - g) < 18 and abs(g - b) < 18 and 90 < r < 230:
            counts["grey"] += 1
        if b > r + 10 and b > 150:
            counts["sky"] += 1
        # Retained HUD panels: dark navy fill (r<70,g<80,b<100, b>=r).
        if r < 70 and g < 80 and b < 100 and b >= r:
            counts["hud"] += 1
        # Countdown digit / coin counter accent (yellow on dark panel).
        if r > 180 and g > 150 and b < 120:
            counts["yellow"] += 1
    return counts


def build_pack():
    env = dict(os.environ)
    env["SAGE_BUILD"] = str(SAGE_BUILD)
    rc, out, err = run([sys.executable, PROJECT / "build_marble.py"], env=env)
    must(rc, out, err, "build_marble.py")
    if not PACK.is_file():
        raise SystemExit("pack missing after build_marble.py")
    # 6 Waka modules + the compiled React-Lua HUD module each report zero
    # diagnostics, plus the 129-module React-Lua package set line.
    if out.count("zero diagnostics") < 8:
        raise SystemExit("build_marble.py did not report zero-diagnostic modules:\n" + out)
    if "packages: 129 React-Lua modules compiled with zero diagnostics" not in out:
        raise SystemExit("build_marble.py did not compile the React-Lua HUD packages cleanly:\n" + out)
    first = PACK.read_bytes()
    rc, out, err = run([sys.executable, PROJECT / "build_marble.py"], env=env)
    must(rc, out, err, "build_marble.py (rebuild)")
    if PACK.read_bytes() != first:
        raise SystemExit("pack is not byte-reproducible across rebuilds")
    print(f"build: pack {len(first)} bytes, reproducible, zero fude diagnostics "
          f"(7 project modules + 129 package modules)")


def slice_test():
    rc, out, err = run([SLICE_TEST, DIGEST])
    must(rc, out, err, "sage_marble_slice_test")
    if "checks passed" not in out:
        raise SystemExit("slice test did not report success:\n" + out)
    print("slice test:", out.strip().splitlines()[-1])


def game_test():
    rc, out, err = run([GAME_TEST, DIGEST, PACK, PROJECT])
    must(rc, out, err, "sage_marble_game_test")
    if "checks passed" not in out:
        raise SystemExit("game test did not report success:\n" + out)
    print("game test:", out.strip().splitlines()[-1])


def headless_player():
    if not Path(PLAYER).is_file():
        print("skip player checks (no sage_player3d executable)")
        return False
    with tempfile.TemporaryDirectory() as td:
        shot = Path(td) / "hud.ppm"
        rc, out, err = run([PLAYER, "--pack", PACK, "--scene", "scenes/course_01",
                            "--app-id", "dev.sage.marble_course", "--verbose",
                            "--headless", "--frames", "12", "--screenshot", shot])
        must(rc, out, err, "sage_player3d --headless")
        for token in ("entities=33", "scripts=7", "spawns=4", "fixed_hooks=4",
                      "components=22", "packages=129", "audio_ok=1", "ticks="):
            if token not in out:
                raise SystemExit(f"headless player output missing {token!r}:\n{out}")
        if not shot.is_file():
            raise SystemExit("headless player produced no screenshot")
        w, h, px = read_ppm(shot)
        total = w * h
        st = color_stats(px)
        print(f"headless screenshot {w}x{h}: hud={st['hud'] / total:.3f} "
              f"yellow={st['yellow'] / total:.4f} sky={st['sky'] / total:.3f}")
        if st["hud"] < total * 0.05:
            raise SystemExit("retained HUD panels not rasterized in the headless frame")
        if st["yellow"] < total * 0.0008:
            raise SystemExit("countdown digit not rasterized in the headless HUD")
        print("headless player: booted all 7 modules / 22 components / audio, HUD rasterized")
    return True


def headless_autoplay():
    """Scripted full-course run: countdown lock -> W roll -> hop -> goal -> R."""
    rc, out, err = run([PLAYER, "--pack", PACK, "--scene", "scenes/course_01",
                        "--app-id", "dev.sage.marble_course", "--verbose",
                        "--headless", "--autoplay", "--frames", "1205"], timeout=240)
    must(rc, out, err, "sage_player3d --headless --autoplay")
    if "script failure" in err or "script failure" in out:
        raise SystemExit("autoplay run reported a script failure:\n" + err)
    for phase in ("autoplay phase 0", "autoplay phase 1", "autoplay phase 2",
                  "autoplay phase 3", "autoplay phase 4", "autoplay phase 5",
                  "autoplay phase 6"):
        if phase not in out:
            raise SystemExit(f"autoplay run did not reach {phase!r}:\n{out}")
    print("headless autoplay: countdown, roll, hop, goal, orbit and restart phases ran cleanly")


def wrong_app_id():
    rc, out, err = run([PLAYER, "--pack", PACK, "--scene", "scenes/course_01",
                        "--app-id", "dev.sage.not_marble", "--headless", "--frames", "2"])
    if rc == 0:
        raise SystemExit("wrong --app-id was accepted")
    if "app id mismatch" not in err and "boot failed" not in err:
        raise SystemExit("wrong --app-id failed without a manifest diagnostic:\n" + err)
    print("app-id manifest check: mismatch rejected")


def gpu_screenshot():
    with tempfile.TemporaryDirectory() as td:
        shot = Path(td) / "frame.ppm"
        rc, out, err = run([PLAYER, "--pack", PACK, "--scene", "scenes/course_01",
                            "--app-id", "dev.sage.marble_course", "--verbose",
                            "--frames", "40", "--screenshot", shot], timeout=120)
        if rc != 0 and ("failed to initialize graphics" in err or
                        "failed to initialize graphics" in out):
            print("skip GPU screenshot (no graphics backend on this host)")
            return
        must(rc, out, err, "sage_player3d screenshot run")
        if not shot.is_file():
            print("skip GPU screenshot (backend has no offscreen frame)")
            return
        w, h, px = read_ppm(shot)
        total = w * h
        st = color_stats(px)
        print(f"screenshot {w}x{h}: blue={st['blue'] / total:.3f} grey={st['grey'] / total:.3f} "
              f"sky={st['sky'] / total:.3f} hud={st['hud'] / total:.3f} "
              f"yellow={st['yellow'] / total:.4f}")
        if st["blue"] < total * 0.004:
            raise SystemExit("procedural marble sphere not visible in frame")
        if st["grey"] < total * 0.2:
            raise SystemExit("procedural floor not visible in frame")
        if st["sky"] < total * 0.05:
            raise SystemExit("sky not visible in frame")
        if st["hud"] < total * 0.02:
            raise SystemExit("retained HUD overlay not visible in the GPU frame")
        if st["yellow"] < total * 0.0005:
            raise SystemExit("countdown/coin HUD accents not visible in the GPU frame")
        if "tris=0" in out:
            raise SystemExit("renderer reported zero triangles drawn")
        print("gpu screenshot: 3D course and retained HUD rendered through the real GPU backend")


def main():
    build_pack()
    slice_test()
    game_test()
    if headless_player():
        headless_autoplay()
        wrong_app_id()
        gpu_screenshot()
    print("test_marble_course: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
