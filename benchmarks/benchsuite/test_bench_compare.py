#!/usr/bin/env python3
"""Fixture tests for bench_compare.py's JSONL parsing (the C++ writer ->
Python reader -> report path).

The producer (bench_suite.cpp) writes one JSON object per line:
    {"allocator":..., "label":..., "workload":..., "threads":N, "ops":...,
     "checksum_ok":true|false, "reps":[{...}, ...]}
The checksum verdict lives at RECORD level. The reader must:
  * accept a fully-formed record whose record-level checksum_ok is true;
  * REJECT a record whose checksum_ok is false (it must not silently count
    as passing, in run mode and in skip_run/parse-only mode alike);
  * REJECT a record with a missing checksum_ok field;
  * REJECT a malformed JSON line instead of skipping it silently;
  * REJECT a record missing required fields or repetitions;
  * accept multiple records of the same cell (chunked/mixed repetitions);
  * propagate every rejection to the failure list so the CLI exits non-zero.

Run:  python3 test_bench_compare.py
"""
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import bench_compare  # noqa: E402


def make_record(label="FastAlloc", workload="tiny", threads=1, checksum=True,
                drop_checksum=False, reps=None, ops=1000):
    rec = {
        "allocator": "fast", "label": label, "workload": workload,
        "threads": threads, "ops": ops, "cpu": "test", "env": "test",
        "reps": reps if reps is not None else
                [{"ns_per_op": 10.0, "ops_per_sec": 100000000.0, "p50": 9.0,
                  "p99": 20.0, "p999": 30.0, "live_bytes": 0,
                  "rss_start_mb": 1.0, "rss_end_mb": 1.0, "rss_peak_mb": 1.0,
                  "overhead_ratio": -1, "retained_after_free_mb": -1,
                  "retained_after_purge_mb": -1, "alloc_phase_ms": -1,
                  "free_phase_ms": -1, "native_resident_mb": -1,
                  "native_live_mb": -1, "native_cache_mb": -1,
                  "extra_a": 0, "extra_b": 0, "note": ""}],
    }
    if not drop_checksum:
        rec["checksum_ok"] = checksum
    return rec


class Allocator:
    """Duck-typed stand-in for the Alloc probe bench_compare uses."""
    def __init__(self, label):
        self.label = label
        self.key = label.lower()
        self.mode = "fast"
        self.preload = None


class ParseSuite(unittest.TestCase):
    def setUp(self):
        bench_compare.RUN_FAILURES.clear()
        self.tmp = tempfile.TemporaryDirectory()
        self.jsonl = Path(self.tmp.name) / "records.jsonl"

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, records):
        with open(self.jsonl, "w") as fh:
            for rec in records:
                fh.write(json.dumps(rec) + "\n")

    def parse(self, skip_run=True):
        return bench_compare.phase_suite(
            build=None,  # parse-only mode needs no binary:
            allocs=[Allocator("FastAlloc")],
            threads_list=[1],
            reps=1, ops_scale=1.0,
            jsonl_path=str(self.jsonl), workloads=None, skip_run=skip_run)

    def parse_run_mode(self):
        # Run mode with no workloads to execute (empty allocator list): the
        # parsing path runs exactly as it does after a real campaign. A
        # stand-in binary satisfies the run-mode binary check; it is never
        # invoked because the allocator list is empty.
        (Path(self.tmp.name) / "bench_suite").touch()
        return bench_compare.phase_suite(
            build=Path(self.tmp.name),
            allocs=[],
            threads_list=[1],
            reps=1, ops_scale=1.0,
            jsonl_path=str(self.jsonl), workloads=None, skip_run=False)

    def test_passing_record_is_accepted(self):
        self.write([make_record()])
        cells = self.parse()
        self.assertIn(("tiny", 1, "FastAlloc"), cells)
        self.assertTrue(cells[("tiny", 1, "FastAlloc")]["checksum_ok"])
        self.assertEqual(cells[("tiny", 1, "FastAlloc")]["ns_per_op"], 10.0)
        self.assertFalse(bench_compare.RUN_FAILURES)

    def test_failed_checksum_record_is_rejected_in_skip_run_mode(self):
        # The regression this guards: a record with its top-level
        # checksum_ok changed to false used to parse as true in
        # phase_suite(..., skip_run=True).
        self.write([make_record(checksum=False)])
        cells = self.parse(skip_run=True)
        self.assertEqual(cells, {})
        self.assertTrue(any("checksum" in f for f in bench_compare.RUN_FAILURES))

    def test_failed_checksum_record_is_rejected_in_run_mode(self):
        self.write([make_record(checksum=False)])
        cells = self.parse_run_mode()
        self.assertEqual(cells, {})
        self.assertTrue(any("checksum" in f for f in bench_compare.RUN_FAILURES))

    def test_missing_checksum_field_is_rejected(self):
        self.write([make_record(drop_checksum=True)])
        cells = self.parse()
        self.assertEqual(cells, {})
        self.assertTrue(bench_compare.RUN_FAILURES)

    def test_malformed_json_line_is_rejected_not_skipped(self):
        with open(self.jsonl, "w") as fh:
            fh.write(json.dumps(make_record()) + "\n")
            fh.write("{this is not json\n")
        cells = self.parse()
        # The healthy record still parses; the malformed one is a failure.
        self.assertIn(("tiny", 1, "FastAlloc"), cells)
        self.assertTrue(any("malformed" in f for f in bench_compare.RUN_FAILURES))

    def test_missing_required_fields_are_rejected(self):
        rec = make_record()
        del rec["reps"]
        self.write([rec])
        cells = self.parse()
        self.assertEqual(cells, {})

    def test_empty_reps_is_rejected(self):
        self.write([make_record(reps=[])])
        cells = self.parse()
        self.assertEqual(cells, {})

    def test_mixed_repetition_records_accumulate(self):
        rec1 = make_record(reps=[{"ns_per_op": 10.0}])
        rec2 = make_record(reps=[{"ns_per_op": 20.0}, {"ns_per_op": 30.0}])
        self.write([rec1, rec2])
        cells = self.parse()
        cell = cells[("tiny", 1, "FastAlloc")]
        self.assertEqual(cell["ns_per_op"], 20.0)  # median of {10,20,30}
        self.assertTrue(cell["checksum_ok"])
        self.assertFalse(bench_compare.RUN_FAILURES)

    def test_failed_mixed_repetition_record_excludes_only_itself(self):
        ok = make_record(workload="tiny", reps=[{"ns_per_op": 10.0}])
        bad = make_record(workload="ramp", checksum=False,
                          reps=[{"ns_per_op": 5.0}])
        self.write([ok, bad])
        cells = self.parse()
        self.assertIn(("tiny", 1, "FastAlloc"), cells)
        self.assertNotIn(("ramp", 1, "FastAlloc"), cells)
        self.assertTrue(any("checksum" in f for f in bench_compare.RUN_FAILURES))


class WriterReaderIntegration(unittest.TestCase):
    """The complete C++ writer -> Python reader path, with the real binary
    when it is built (BENCH_SUITE_BIN environment variable or the default
    build location); otherwise the fixture-only check above covers the
    reader and this suite skips with a stated reason."""

    BINARY = os.environ.get("BENCH_SUITE_BIN") or str(
        HERE.parent.parent / "bench_suite")

    def setUp(self):
        bench_compare.RUN_FAILURES.clear()
        self.tmp = tempfile.TemporaryDirectory()
        self.jsonl = Path(self.tmp.name) / "writer.jsonl"

    def tearDown(self):
        self.tmp.cleanup()

    def test_written_records_parse_clean(self):
        if not os.path.exists(self.BINARY):
            self.skipTest(f"bench_suite binary not found at {self.BINARY}")
        import subprocess
        for workload in ("tiny", "realloc-grow"):
            rc = subprocess.run(
                [self.BINARY, "--alloc", "fast", "--label", "FastAlloc",
                 "--workload", workload, "--threads", "1", "--ops", "2000",
                 "--reps", "1", "--json", str(self.jsonl)],
                capture_output=True, text=True, timeout=120).returncode
            self.assertEqual(rc, 0, f"bench_suite {workload} rc={rc}")
        cells = bench_compare.phase_suite(
            build=None, allocs=[Allocator("FastAlloc")], threads_list=[1],
            reps=1, ops_scale=1.0, jsonl_path=str(self.jsonl),
            workloads=None, skip_run=True)
        self.assertIn(("tiny", 1, "FastAlloc"), cells)
        self.assertIn(("realloc-grow", 1, "FastAlloc"), cells)
        self.assertFalse(bench_compare.RUN_FAILURES,
                         str(list(bench_compare.RUN_FAILURES)))
        # Every cell carries a positive op rate: the reader consumed the
        # writer's fields.
        for cell in cells.values():
            self.assertIsNotNone(cell["ns_per_op"])
            self.assertGreater(cell["ns_per_op"], 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
