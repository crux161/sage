#!/usr/bin/env python3
"""M31 evidence capture. Python standard library only; never executes imported reports.

The report separates implementation, host test validation, native backend execution,
and production qualification. A successful command does not qualify absent devices.
"""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import signal
import subprocess
import sys
import time
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
STATES = ["planned", "implemented", "integrated", "validated", "production_qualified"]


def read_json(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def write_json(path, value):
    Path(path).write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def digest(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def git(source, *args):
    return subprocess.check_output(["git", "-C", str(source), *args], text=True).strip()


def validate_ledger(source):
    ledger = read_json(source / "qualification/capabilities.json")
    errors, ids = [], set()
    tracked = set(git(source, "ls-files").splitlines())
    if ledger.get("schema_version") != 1 or ledger.get("states") != STATES:
        errors.append("unsupported ledger schema/states")
    cmake = (source / "CMakeLists.txt").read_text()
    inventory = re.search(r"set\(SAGE_PUBLIC_HEADERS\s+(.*?)\n\)", cmake, re.S)
    headers = re.findall(r"include/sage/\S+\.h", inventory.group(1)) if inventory else []
    if sorted(headers) != sorted(ledger["sdk_headers"]):
        errors.append("ledger SDK header inventory differs from CMake")
    for header in ledger["sdk_headers"]:
        if not (source / header).is_file():
            errors.append("missing public header: " + header)
    for feature in ledger["features"]:
        fid = feature.get("id")
        if not fid or fid in ids:
            errors.append("missing/duplicate feature id: " + str(fid))
        ids.add(fid)
        state = feature.get("implementation_state")
        if state not in STATES:
            errors.append(str(fid) + ": unknown implementation state")
        for key in ("owner", "backend", "platforms", "source", "tests", "native_case", "limits", "gaps"):
            if key not in feature:
                errors.append(str(fid) + ": missing " + key)
        if state in ("validated", "production_qualified"):
            errors.append(str(fid) + ": static ledger cannot assert run-specific qualification")
        if state != "planned":
            for path in feature.get("source", []):
                if not (source / path).is_file():
                    errors.append(str(fid) + ": missing source " + path)
                elif path not in tracked:
                    errors.append(str(fid) + ": untracked implementation source " + path)
    if ledger["policy"].get("fallback_is_native_validation") is not False:
        errors.append("fallback cannot establish native validation")
    return ledger, errors


def percentile(values, percent):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * percent / 100) - 1)]


def expected_behavior(seed):
    value = 14695981039346656037
    for i in range(128):
        value = ((value ^ (((i + 1) * seed + [3, 1, 4, 1][i % 4]) & 0xffffffff)) * 1099511628211) & ((1 << 64) - 1)
    return f"{value:016x}"


def assess_session(data, frames, profile):
    """Reject missing/non-finite measurements; never synthesize zero-cost samples."""
    if (len(frames) != profile["frames"] or
            any(type(x) not in (int, float) or not math.isfinite(x) or x < 0 for x in frames)):
        raise ValueError("missing, negative or non-finite frame measurements")
    warm = frames[profile["warmup_frames"]:]
    if not warm:
        raise ValueError("no warm frame measurements")
    metrics = {f"p{p}_ms": percentile(warm, p) for p in (50, 95, 99)}
    metrics.update(cold_frame_ms=frames[0], max_ms=max(warm),
                   hitches=sum(x > profile["hitch_threshold_ms"] for x in warm))
    checks = {
        "native_backend": data["native_execution"] is True and data["actual_backend"] == data["requested_backend"],
        "frame_pacing": metrics["p95_ms"] <= profile["frame_budget_ms"] and metrics["hitches"] <= profile["max_hitches"],
        "cold_frame": frames[0] <= profile["cold_frame_budget_ms"],
        "image": data["max_image_error_lsb"] <= profile["max_image_error_lsb"],
        "behavior": data["seed"] == profile["seed"] and data["behavior_hash"] == expected_behavior(profile["seed"]),
        "owned_memory": data["owned_peak_bytes"] <= profile["owned_peak_budget_bytes"] and data["live_blocks_after_cleanup"] == 0,
        "gpu_memory": data["gpu_peak_bytes"] <= profile["gpu_peak_budget_bytes"],
        "trace_loss": data["trace_overwritten"] <= profile["max_trace_overwritten"] and data["trace_lane_drops"] <= profile["max_trace_lane_drops"],
        "corrupt_asset": data["corrupt_asset_rejected"] is True,
        "submission": data["submit_failure_detected"] is False,
    }
    return metrics, checks


class Capture:
    def __init__(self, out, source):
        self.out, self.source, self.commands = out, source, []

    def run(self, name, command, timeout=120, env=None):
        started = time.monotonic()
        # Child seeds cannot leave core dumps or survive their timeout. Never run a
        # crash/race seed in the Python process or in a game/runtime executable.
        process = subprocess.Popen([str(x) for x in command], cwd=self.source,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   start_new_session=os.name != "nt", env=env)
        timed_out = False
        try:
            stdout, stderr = process.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            if os.name != "nt":
                os.killpg(process.pid, signal.SIGKILL)
            else:
                process.kill()
            stdout, stderr = process.communicate()
        (self.out / (name + ".stdout.log")).write_bytes(stdout)
        (self.out / (name + ".stderr.log")).write_bytes(stderr)
        record = dict(id=name, command=[str(x) for x in command], returncode=process.returncode,
                      timed_out=timed_out, seconds=time.monotonic() - started)
        self.commands.append(record)
        record["stdout"], record["stderr"] = stdout.decode("utf-8", "replace"), stderr.decode("utf-8", "replace")
        return record


def last_json(output):
    for line in reversed(output.splitlines()):
        try:
            value = json.loads(line)
            if isinstance(value, dict):
                return value
        except ValueError:
            pass
    raise ValueError("child produced no JSON result")


def ctest_results(path):
    results = {}
    for case in ET.parse(path).getroot().iter("testcase"):
        results[case.attrib["name"]] = ("failed" if case.find("failure") is not None or case.find("error") is not None
                                        else "unverified" if case.find("skipped") is not None else "passed")
    return results


def qualify_features(ledger, host, tests, sessions, metadata, revision, source_clean):
    rows = []
    for feature in ledger["features"]:
        for target in feature["platforms"]:
            evidence, state, reason = [], "unverified", "platform not executed"
            if target == host:
                case = feature["native_case"]
                reason = "no independently identified native feature execution"
                if case == "ctest.cpu":
                    evidence = ["ctest:" + name for name in feature["tests"]]
                    passed = bool(evidence) and all(tests.get(name) == "passed" for name in feature["tests"])
                    selected = feature["backend"] not in ("jolt", "bullet") or feature["backend"] == metadata["physics_backend"]
                    if passed and selected:
                        state, reason = "validated", "named host tests only; no broader shipping qualification"
                elif case == "ctest.vulkan":
                    evidence = ["ctest:" + name for name in feature["tests"]]
                    if evidence and all(tests.get(name) == "passed" for name in feature["tests"]):
                        state, reason = "validated", "strict-backend native Vulkan fixture only; software Vulkan is API evidence"
                elif case and case.startswith("session."):
                    backend = case.split(".")[1]
                    run = sessions.get(backend, {})
                    if run.get("status") == "validated" and run.get("same_backend_replay") is True:
                        state, evidence = "validated", ["session:" + backend]
                        reason = "32x32 offscreen clear/readback fixture only"
            native = state == "validated"
            if not source_clean and state == "validated":
                state, reason = "unverified", "dirty source run; measurements retained without revision qualification"
            rows.append(dict(feature=feature["id"], backend=feature["backend"], platform=target,
                             implementation_state=feature["implementation_state"], qualification=state,
                             native_execution=True if native else None, fallback=False if native else None, reason=reason,
                             evidence=evidence, revision=revision, production_qualified=False,
                             limits=feature["limits"], gaps=feature["gaps"]))
    return rows


def run_qualification(args):
    source, build, out = args.source.resolve(), args.build.resolve(), args.out.resolve()
    ledger, errors = validate_ledger(source)
    if errors:
        raise ValueError("; ".join(errors))
    if out.exists() and any(out.iterdir()):
        raise ValueError("output directory must be empty (preserve previous evidence)")
    out.mkdir(parents=True, exist_ok=True)
    # Probe metadata embeds CMake's configured source revision; reject stale builds.
    dirty = git(source, "status", "--porcelain", "--untracked-files=all")
    revision = git(source, "rev-parse", "HEAD")
    if dirty and not args.allow_dirty:
        raise ValueError("source checkout is dirty; use --allow-dirty only for unqualified development measurements")
    profile = read_json(args.profile)
    if profile["resolution"] != [32, 32] or profile["warmup_frames"] < 1:
        raise ValueError("native diagnostic fixture requires 32x32 and at least one warmup frame")
    capture = Capture(out, source)
    binary = build / ("sage_qualify_probe.exe" if os.name == "nt" else "sage_qualify_probe")
    meta_run = capture.run("metadata", [binary, "--metadata"])
    if meta_run["returncode"]:
        raise ValueError("probe metadata failed")
    metadata = last_json(meta_run["stdout"])
    capture.run("cmake-version", ["cmake", "--version"])
    if not metadata["git_sha"] or not revision.startswith(metadata["git_sha"]):
        raise ValueError("stale probe revision; reconfigure and rebuild before qualification")
    failures, tests, sessions, detectors = [], {}, {}, {}
    if not args.skip_tests:
        command = ["ctest", "--test-dir", build, "--output-on-failure", "--output-junit", out / "ctest.xml", "-j", str(args.jobs)]
        if args.ctest_regex:
            command += ["-R", args.ctest_regex]
        result = capture.run("ctest", command, 1800)
        if (out / "ctest.xml").exists():
            tests = ctest_results(out / "ctest.xml")
        if result["returncode"] or not tests or "failed" in tests.values():
            failures.append("host CTest suite")

    def session(name, backend, fault=""):
        directory = out / name
        command = [binary, "--out=" + str(directory), "--backend=" + backend,
                   "--frames=" + str(profile["frames"]), "--seed=" + str(profile["seed"])]
        if fault:
            command.append("--fault=" + fault)
        result = capture.run(name, command)
        data = last_json(result["stdout"])
        if result["returncode"] == 77:
            return dict(status="unverified", reason=data["reason"]), result
        if result["returncode"] not in (0, 4) or result["timed_out"]:
            raise ValueError(name + ": fixture execution failed (see child logs)")
        metrics, checks = assess_session(data, read_json(directory / "frames.json"), profile)
        run = dict(status="validated" if result["returncode"] == 0 and all(checks.values()) else "failed",
                   measurements=data, metrics=metrics, checks=checks, artifact_directory=name,
                   physical_acceleration=backend == "vulkan" and data["device_type"] in (1, 2))
        # JSON must parse; correlation and trace-loss counters must be backed by an artifact.
        trace = read_json(directory / "trace.json")
        if not trace.get("traceEvents") or trace["metadata"]["overwritten"] != data["trace_overwritten"]:
            raise ValueError(name + ": inconsistent trace evidence")
        return run, result

    for backend in ("ink", "vulkan"):
        sessions[backend], _ = session("session-" + backend, backend)
        if sessions[backend]["status"] == "failed" or (backend in args.require_backend and sessions[backend]["status"] != "validated"):
            failures.append("native baseline: " + backend)
        if sessions[backend]["status"] == "validated":
            repeat, _ = session("repeat-" + backend, backend)
            deterministic = (repeat["status"] == "validated" and
                             digest(out / ("repeat-" + backend) / "image.rgba") == digest(out / ("session-" + backend) / "image.rgba"))
            sessions[backend]["same_backend_replay"] = deterministic
            if not deterministic:
                failures.append("same-backend replay: " + backend)
    if all(sessions[b]["status"] == "validated" for b in ("ink", "vulkan")):
        a, b = (out / "session-ink/image.rgba").read_bytes(), (out / "session-vulkan/image.rgba").read_bytes()
        difference = max(abs(x - y) for x, y in zip(a, b)) if len(a) == len(b) == 4096 else 256
        if difference > profile["max_image_error_lsb"]:
            failures.append("cross-backend image agreement")
        sessions["cross_backend_max_error_lsb"] = difference
    for fault, check in (("performance", "frame_pacing"), ("image", "image"), ("behavior", "behavior"), ("device", "submission"), ("corrupt", "corrupt_asset")):
        mutated, result = session("seed-" + fault, "ink", fault)
        detected = ((result["returncode"] == 4 and mutated["measurements"]["corrupt_asset_rejected"]) if fault == "corrupt"
                    else not mutated["checks"][check])
        detectors[fault] = dict(status="detected" if detected else "missed", evidence="seed-" + fault,
                                scope="synthetic post-submit error; not native device loss" if fault == "device" else "diagnostic fixture")
    for fault in ("leak", "allocation", "io"):
        result = capture.run("seed-" + fault, [binary, "--out=" + str(out / ("seed-" + fault)), "--fault=" + fault])
        detected = result["returncode"] == 4 and last_json(result["stdout"]).get("detected") is True
        detectors[fault] = dict(status="detected" if detected else "missed", evidence="seed-" + fault,
                                scope="instrumented allocator/VFS only")
    # A sanitizer is evidence only if its own isolated seed is actually diagnosed.
    sanitizer = metadata["sanitizer"]
    diagnostic_env = os.environ.copy()
    diagnostic_env.update(ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:disable_coredump=1",
                          UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1", TSAN_OPTIONS="halt_on_error=1")
    symbolizer = args.symbolizer or os.environ.get("ASAN_SYMBOLIZER_PATH")
    if symbolizer:
        diagnostic_env["ASAN_SYMBOLIZER_PATH"] = str(symbolizer)
    for seed, option, required, signature in (("crash", "--crash", "address" in sanitizer or "undefined" in sanitizer, r"AddressSanitizer|UndefinedBehaviorSanitizer|runtime error:"),
                                               ("heap", "--heap-error", "address" in sanitizer, r"AddressSanitizer: heap-buffer-overflow"),
                                               ("race", "--race", sanitizer == "thread", r"ThreadSanitizer: data race")):
        if required:
            result = capture.run("seed-" + seed, [binary, option], env=diagnostic_env)
            text = result["stderr"]
            detected = (result["returncode"] != 0 and not result["timed_out"] and re.search(signature, text) is not None)
            symbolized = "sage_qualify_probe.cpp:" in text
            if seed == "crash":
                detected = detected and symbolized
            detectors[seed] = dict(status="detected" if detected else "missed", symbolized=symbolized, evidence="seed-" + seed)
        else:
            detectors[seed] = dict(status="unverified", reason="requires appropriate separate sanitizer build")
    for name, result in detectors.items():
        if result["status"] == "missed":
            failures.append("seed detector: " + name)
    if args.require_sanitizer and sanitizer == "none":
        failures.append("sanitizer build required")
    player = build / ("sage_player.exe" if os.name == "nt" else "sage_player")
    pack = out / "fixture.sagepack"
    cooked = capture.run("package", [binary, "--make-pack=" + str(pack)])
    played = capture.run("packaged-player", [player, "--pack=" + str(pack), "--headless", "--frames=8", "--width=64", "--height=64"]) if cooked["returncode"] == 0 else None
    packaged = bool(played and played["returncode"] == 0 and
                    f"{profile['packaged_entities']} entities, golden CRC32 0x{profile['packaged_crc32']}" in played["stdout"])
    if not packaged:
        failures.append("packaged game")
    host = {"Darwin": "macos", "Linux": "linux", "Windows": "windows"}.get(platform.system(), platform.system().lower())
    report = dict(schema_version=1, revision=revision, source_clean=not dirty,
                  source_status=dirty, build=metadata, host=dict(os=platform.platform(), machine=platform.machine()),
                  profile=profile, ctest=tests, sessions=sessions, detectors=detectors, packaged_game=packaged,
                  failures=failures, coverage_gaps=ledger["coverage_gaps"],
                  feature_platforms=qualify_features(ledger, host, tests, sessions, metadata, revision, not dirty))
    # Hash every input recipe and emitted artifact. Artifact index/report do not hash
    # themselves; report hash is stored in artifacts.json to avoid circular hashes.
    inputs = {str(p.relative_to(source)): digest(p) for p in sorted((source / "qualification").rglob("*")) if p.is_file()}
    inputs["tools/sage_qualify.py"] = digest(Path(__file__))
    write_json(out / "repro.json", dict(revision=revision, source_clean=not dirty, source_status=dirty,
                                      tracked_diff_sha256=hashlib.sha256(subprocess.check_output(["git", "-C", str(source), "diff", "HEAD", "--binary"])).hexdigest(),
                                      probe_sha256=digest(binary), profile_sha256=digest(args.profile),
                                      build_cache_sha256=digest(build / "CMakeCache.txt"), python_version=platform.python_version(),
                                      inputs=inputs, commands=[{k: v for k, v in c.items() if k not in ("stdout", "stderr")} for c in capture.commands],
                                      diagnostic_environment={k: diagnostic_env[k] for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS", "TSAN_OPTIONS")},
                                      reproduce=[sys.executable, str(source / "tools/sage_qualify.py"), *sys.argv[1:]]))
    write_json(out / "report.json", report)
    write_json(out / "artifacts.json", {str(p.relative_to(out)): digest(p) for p in sorted(out.rglob("*")) if p.is_file() and p.name != "artifacts.json"})
    print(json.dumps(dict(report=str(out / "report.json"), failures=failures, tests=len(tests),
                          validated_feature_platforms=sum(r["qualification"] == "validated" for r in report["feature_platforms"]),
                          unverified_feature_platforms=sum(r["qualification"] == "unverified" for r in report["feature_platforms"]))))
    return bool(failures)


def compare_reports(paths, source=ROOT):
    """Validate paired external measurements. Imported JSON is data, never code."""
    protocol = read_json(source / "qualification/comparison.json")
    if len(paths) < 2:
        return dict(status="unverified", gaps=["requires at least two independently captured engine reports"])
    reports, gaps = [read_json(p) for p in paths], []
    scene_path = source / protocol["scene"]
    scene = read_json(scene_path)
    camera_hash = hashlib.sha256(json.dumps(scene["camera"], sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    for index, report in enumerate(reports):
        gaps += [f"report {index}: missing {key}" for key in protocol["required_engine_fields"] if key not in report]
        if gaps:
            continue
        if (not isinstance(report["tool_versions"], dict) or not report["tool_versions"] or
                any(not isinstance(v, str) or not v for v in report["tool_versions"].values()) or
                not report["source_revision"] or not isinstance(report["artifacts"], dict) or not report["artifacts"] or
                not report["engine_version"] or type(report["optimization_minutes"]) not in (int, float) or
                not math.isfinite(report["optimization_minutes"]) or report["optimization_minutes"] < 0):
            gaps.append(f"report {index}: unpinned tools/source/artifacts or missing optimization effort")
        if set(report["creator_tasks"]) != set(protocol["creator_tasks"]):
            gaps.append(f"report {index}: incomplete creator tasks")
        else:
            for task in report["creator_tasks"].values():
                if (not isinstance(task, dict) or type(task.get("success")) is not bool or
                        type(task.get("seconds")) not in (int, float) or not math.isfinite(task["seconds"]) or task["seconds"] < 0):
                    gaps.append(f"report {index}: missing creator task measurements")
        if report["scene_sha256"] != digest(scene_path) or report["camera_sha256"] != camera_hash or report["resolution"] != scene["resolution"]:
            gaps.append(f"report {index}: does not match the original scene recipe")
        if not isinstance(report["quality"], dict) or any(k not in report["quality"] for k in scene["required_disclosures"]):
            gaps.append(f"report {index}: missing quality disclosures")
        if not isinstance(report["feature_differences"], list) or not isinstance(report["failures"], list):
            gaps.append(f"report {index}: differences/failures must be explicit lists")
        for name, expected in report["artifacts"].items():
            artifact = Path(paths[index]).resolve().parent / name
            if not artifact.is_file() or digest(artifact) != expected:
                gaps.append(f"report {index}: missing or changed artifact {name}")
        measurements = report["frame_ms"] + [report[k] for k in ("cold_load_ms", "warm_load_ms", "peak_memory_bytes", "visual_error", "temporal_error")]
        if not report["frame_ms"] or any(type(x) not in (int, float) or not math.isfinite(x) or x < 0 for x in measurements):
            gaps.append(f"report {index}: invalid measurements")
    for key in ("scene_sha256", "camera_sha256", "resolution", "hardware", "driver", "quality"):
        if any(r.get(key) != reports[0].get(key) for r in reports[1:]):
            gaps.append("unmatched " + key)
    if len({r.get("engine") for r in reports}) < 2:
        gaps.append("requires two different engines")
    return dict(status="unverified" if gaps else "matched_inputs", gaps=gaps, parity_claim=False,
                results=reports, note="Self-reported measurements; feature differences and failures remain visible. No engine-wide parity conclusion.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=ROOT)
    sub = parser.add_subparsers(dest="action", required=True)
    sub.add_parser("validate")
    run = sub.add_parser("run")
    run.add_argument("--build", type=Path, required=True)
    run.add_argument("--out", type=Path, required=True)
    run.add_argument("--profile", type=Path, default=ROOT / "qualification/profiles/desktop.json")
    run.add_argument("--allow-dirty", action="store_true")
    run.add_argument("--skip-tests", action="store_true")
    run.add_argument("--ctest-regex")
    run.add_argument("--jobs", type=int, default=4)
    run.add_argument("--require-backend", action="append", choices=("ink", "vulkan"), default=["ink"])
    run.add_argument("--require-sanitizer", action="store_true")
    run.add_argument("--symbolizer")
    comparison = sub.add_parser("compare")
    comparison.add_argument("reports", nargs="*", type=Path)
    args = parser.parse_args()
    try:
        if args.action == "validate":
            ledger, errors = validate_ledger(args.source.resolve())
            print(json.dumps(dict(features=len(ledger["features"]), errors=errors)))
            return bool(errors)
        if args.action == "compare":
            result = compare_reports(args.reports, args.source.resolve())
            print(json.dumps(result, indent=2, allow_nan=False))
            return result["status"] != "matched_inputs"
        return run_qualification(args)
    except (ValueError, KeyError, TypeError, OSError, subprocess.SubprocessError, ET.ParseError) as error:
        print("qualification error: " + str(error), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
