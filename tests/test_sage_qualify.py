"""Failure-oriented tests for evidence interpretation (no native build needed)."""
import importlib.util
import hashlib
import json
from pathlib import Path
import tempfile
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("qualify", ROOT / "tools/sage_qualify.py")
q = importlib.util.module_from_spec(spec)
spec.loader.exec_module(q)


class EvidenceTests(unittest.TestCase):
    def setUp(self):
        self.profile = q.read_json(ROOT / "qualification/profiles/desktop.json")
        self.frames = [1.0] * self.profile["frames"]
        self.data = dict(native_execution=True, actual_backend="ink", requested_backend="ink",
                         seed=self.profile["seed"], behavior_hash="d602561c87968265",
                         max_image_error_lsb=0, owned_peak_bytes=100, live_blocks_after_cleanup=0,
                         gpu_peak_bytes=4096, trace_overwritten=0, trace_lane_drops=0,
                         corrupt_asset_rejected=True, submit_failure_detected=False)

    def test_mutations_cannot_keep_green(self):
        self.assertTrue(all(q.assess_session(self.data, self.frames, self.profile)[1].values()))
        for field, bad, check in (("actual_backend", "fallback", "native_backend"),
                                  ("native_execution", False, "native_backend"),
                                  ("behavior_hash", "0", "behavior"),
                                  ("max_image_error_lsb", 50, "image"),
                                  ("live_blocks_after_cleanup", 1, "owned_memory"),
                                  ("trace_overwritten", 1, "trace_loss"),
                                  ("submit_failure_detected", True, "submission")):
            with self.subTest(field=field):
                data = dict(self.data, **{field: bad})
                self.assertFalse(q.assess_session(data, self.frames, self.profile)[1][check])
        self.frames[24] = 80
        metrics, checks = q.assess_session(self.data, self.frames, self.profile)
        self.assertEqual(metrics["hitches"], 1)
        self.assertFalse(checks["frame_pacing"])

    def test_missing_samples_are_errors(self):
        for frames in ([], self.frames[:-1], [float("nan")] * 48, [-1] * 48):
            with self.assertRaises(ValueError):
                q.assess_session(self.data, frames, self.profile)

    def test_host_pass_never_qualifies_other_platform_or_production(self):
        ledger, errors = q.validate_ledger(ROOT)
        self.assertFalse(errors)
        tests = {name: "passed" for f in ledger["features"] for name in f["tests"]}
        rows = q.qualify_features(ledger, "linux", tests, {}, {"physics_backend": "jolt"}, "abc", True)
        self.assertTrue(any(r["qualification"] == "validated" for r in rows))
        self.assertTrue(all(r["qualification"] == "unverified" for r in rows if r["platform"] != "linux"))
        self.assertTrue(all(not r["production_qualified"] for r in rows))
        self.assertTrue(all(r["qualification"] == "unverified" for r in rows if r["backend"] == "bullet"))
        dirty = q.qualify_features(ledger, "linux", tests, {}, {"physics_backend": "jolt"}, "abc", False)
        self.assertTrue(all(r["qualification"] == "unverified" for r in dirty))
        tests["sage_m31_test"] = "unverified"
        rows = q.qualify_features(ledger, "linux", tests, {}, {"physics_backend": "jolt"}, "abc", True)
        self.assertEqual(next(r for r in rows if r["feature"] == "sage_trace.cpu" and r["platform"] == "linux")["qualification"], "unverified")

    def test_native_graph_skip_cannot_be_promoted_by_clear_fixture(self):
        ledger, errors = q.validate_ledger(ROOT)
        self.assertFalse(errors)
        meta = {"physics_backend": "jolt"}
        sessions = {"vulkan": {"status": "validated", "same_backend_replay": True}}
        rows = q.qualify_features(ledger, "linux", {"sage_m33_vulkan_test": "unverified"}, sessions, meta, "abc", True)
        row = next(r for r in rows if r["feature"] == "sage_render_graph.vulkan" and r["platform"] == "linux")
        self.assertEqual(row["qualification"], "unverified")
        rows = q.qualify_features(ledger, "linux", {"sage_m33_vulkan_test": "passed"}, {}, meta, "abc", True)
        row = next(r for r in rows if r["feature"] == "sage_render_graph.vulkan" and r["platform"] == "linux")
        self.assertEqual(row["qualification"], "validated")
        self.assertFalse(row["production_qualified"])

    def test_skips_are_not_passing_tests(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "ctest.xml"
            path.write_text('<testsuite><testcase name="good"/><testcase name="absent"><skipped/></testcase><testcase name="bad"><failure/></testcase></testsuite>')
            self.assertEqual(q.ctest_results(path), {"good": "passed", "absent": "unverified", "bad": "failed"})

    def test_uncommitted_source_cannot_enter_implementation_inventory(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "qualification").mkdir()
            (root / "CMakeLists.txt").write_text("set(SAGE_PUBLIC_HEADERS\n)\n")
            (root / "hidden.c").write_text("/* uncommitted */\n")
            feature = dict(id="seed.cpu", owner="seed", implementation_state="implemented", backend="cpu",
                           platforms=["linux"], source=["hidden.c"], tests=[], native_case=None, limits={}, gaps=[])
            ledger = dict(schema_version=1, states=q.STATES, sdk_headers=[], features=[feature],
                          policy=dict(fallback_is_native_validation=False))
            q.write_json(root / "qualification/capabilities.json", ledger)
            _, errors = q.validate_ledger(root)
            self.assertTrue(any("untracked implementation source hidden.c" in e for e in errors))

    def test_unmatched_or_missing_external_runs_remain_unverified(self):
        self.assertEqual(q.compare_reports([])["status"], "unverified")
        protocol = q.read_json(ROOT / "qualification/comparison.json")
        report = {k: "pinned" for k in protocol["required_engine_fields"]}
        scene_path = ROOT / protocol["scene"]
        scene = q.read_json(scene_path)
        report.update(engine="SAGE", engine_version="0.14.0", tool_versions={"compiler": "clang 21.0.0"},
                      scene_sha256=q.digest(scene_path), resolution=scene["resolution"],
                      camera_sha256=hashlib.sha256(json.dumps(scene["camera"], sort_keys=True, separators=(",", ":")).encode()).hexdigest(),
                      quality={k: "disclosed setting" for k in scene["required_disclosures"]},
                      optimization_minutes=30, creator_tasks={k: {"seconds": 12, "success": True} for k in protocol["creator_tasks"]},
                      frame_ms=[10, 11, 12], cold_load_ms=10, warm_load_ms=1,
                      peak_memory_bytes=1024, visual_error=0, temporal_error=0,
                      feature_differences=[], failures=[], artifacts={"trace": hashlib.sha256(b"evidence").hexdigest()})
        with tempfile.TemporaryDirectory() as temp:
            a, b = Path(temp) / "a.json", Path(temp) / "b.json"
            (Path(temp) / "trace").write_bytes(b"evidence")
            q.write_json(a, report)
            report["engine"] = "external engine fixture"
            q.write_json(b, report)
            self.assertEqual(q.compare_reports([a, b])["status"], "matched_inputs")
            report["resolution"] = [100, 100]
            q.write_json(b, report)
            result = q.compare_reports([a, b])
            self.assertIn("unmatched resolution", result["gaps"])
            self.assertFalse(result["parity_claim"])
            del report["tool_versions"]
            q.write_json(b, report)
            self.assertEqual(q.compare_reports([a, b])["status"], "unverified")


if __name__ == "__main__":
    unittest.main()
