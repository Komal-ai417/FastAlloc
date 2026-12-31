#!/usr/bin/env python3
"""Fixture tests for analyze.py's JSONL parsing (the C++ writer -> Python
reader -> markdown report path).

The producer (bench_suite.cpp) writes one JSON object per line:
    {"allocator":..., "label":..., "workload":..., "threads":N, "ops":...,
     "checksum_ok":true|false, "reps":[{...}, ...]}
The checksum verdict lives at RECORD level. The reader must:
  * accept a fully-formed record whose record-level checksum_ok is true;
  * REJECT a record whose checksum_ok is false — its reps must never be
    averaged into a cell. The regression this guards: a failed 1 ns rep
    beside a valid 100 ns rep used to report 50.5 ns (median of the two),
    flipping a genuine 0.75x loss into an apparent 1.49x win;
  * REJECT a record with a missing checksum_ok field;
  * REJECT a malformed JSON line instead of crashing the whole analyzer;
  * REJECT a record missing required fields or repetitions;
  * accept multiple records of the same cell (chunked/mixed repetitions);
  * list every rejection in the report and exit non-zero, while still
    printing the tables built from the accepted records.

Run:  python3 test_analyze.py
"""
import contextlib
import io
import json
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import analyze  # noqa: E402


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


class AnalyzeCase(unittest.TestCase):
    def setUp(self):
        self.tmp = __import__("tempfile").TemporaryDirectory()
        self.jsonl = Path(self.tmp.name) / "records.jsonl"
        self._old_jsonl = analyze.JSONL

    def tearDown(self):
        analyze.JSONL = self._old_jsonl
        self.tmp.cleanup()

    def write(self, records, raw_tail=None):
        with open(self.jsonl, "w") as fh:
            for rec in records:
                fh.write(json.dumps(rec) + "\n")
            if raw_tail:
                fh.write(raw_tail)

    def load(self):
        return analyze.load(self.jsonl)

    def run_main(self):
        """Run analyze.main() against self.jsonl; returns (exit_code, report)."""
        analyze.JSONL = self.jsonl
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = analyze.main()
        return rc, buf.getvalue()

    # ---- the reported false-speedup regression -------------------------------

    def test_failed_rep_is_never_averaged_into_a_cell(self):
        # The exact scenario: a FAILED 1 ns record followed by a VALID
        # 100 ns record for the same cell used to yield 50.5 ns.
        glibc = make_record(label="glibc", checksum=True,
                            reps=[{"ns_per_op": 75.0}])
        failed = make_record(checksum=False, reps=[{"ns_per_op": 1.0}])
        valid = make_record(checksum=True, reps=[{"ns_per_op": 100.0}])
        self.write([glibc, failed, valid])
        cells, rejected = self.load()
        self.assertEqual(
            analyze.med(cells, "tiny", 1, "FastAlloc"), 100.0)
        self.assertEqual(len(rejected), 1)
        self.assertIn("checksum", rejected[0])

    def test_report_shows_true_ratio_not_the_false_speedup(self):
        glibc = make_record(label="glibc", reps=[{"ns_per_op": 75.0}])
        failed = make_record(checksum=False, reps=[{"ns_per_op": 1.0}])
        valid = make_record(reps=[{"ns_per_op": 100.0}])
        self.write([glibc, failed, valid])
        rc, out = self.run_main()
        self.assertEqual(rc, 1)
        self.assertIn("100.00", out)          # the valid rep alone
        self.assertNotIn("50.50", out)        # the poisoned median
        self.assertIn("0.75x", out)           # genuine ratio
        self.assertIn("LOSS", out)           # genuine verdict (not 1.49x WIN)
        self.assertIn("Rejected records", out)
        self.assertNotIn("1.49x", out)

    def test_failed_latency_percentile_rep_is_excluded(self):
        # Same poisoning through the p50/p99/p999 medians: the failed
        # record's 1.0 ns percentile must not halve the valid 99.0 ns one.
        failed = make_record(checksum=False, reps=[{"ns_per_op": 1.0,
                                                    "p50": 1.0, "p99": 1.0,
                                                    "p999": 1.0}])
        valid = make_record(reps=[{"ns_per_op": 100.0, "p50": 99.0,
                                   "p99": 101.0, "p999": 110.0}])
        self.write([failed, valid])
        cells, rejected = self.load()
        v = cells[("tiny", 1, "FastAlloc")]
        p50 = analyze.median_or_none([r.get("p50") for r in v])
        self.assertEqual(p50, 99.0)
        self.assertEqual(len(rejected), 1)

    # ---- record-level acceptance policy --------------------------------------

    def test_passing_records_are_accepted_without_rejections(self):
        self.write([make_record()])
        cells, rejected = self.load()
        self.assertIn(("tiny", 1, "FastAlloc"), cells)
        self.assertEqual(rejected, [])
        rc, out = self.run_main()
        self.assertEqual(rc, 0)
        self.assertNotIn("Rejected records", out)

    def test_failed_checksum_record_is_rejected(self):
        self.write([make_record(checksum=False)])
        cells, rejected = self.load()
        self.assertEqual(cells, {})
        self.assertTrue(any("checksum" in f for f in rejected))

    def test_missing_checksum_field_is_rejected(self):
        self.write([make_record(drop_checksum=True)])
        cells, rejected = self.load()
        self.assertEqual(cells, {})
        self.assertTrue(rejected)

    def test_malformed_json_line_is_rejected_not_fatal(self):
        self.write([make_record()], raw_tail="{this is not json\n")
        cells, rejected = self.load()
        self.assertIn(("tiny", 1, "FastAlloc"), cells)
        self.assertTrue(any("malformed" in f for f in rejected))

    def test_missing_required_fields_are_rejected(self):
        rec = make_record()
        del rec["reps"]
        self.write([rec])
        cells, rejected = self.load()
        self.assertEqual(cells, {})
        self.assertTrue(rejected)

    def test_empty_reps_is_rejected(self):
        self.write([make_record(reps=[])])
        cells, rejected = self.load()
        self.assertEqual(cells, {})
        self.assertTrue(any("repetitions" in f for f in rejected))

    def test_mixed_repetition_records_accumulate(self):
        rec1 = make_record(reps=[{"ns_per_op": 10.0}])
        rec2 = make_record(reps=[{"ns_per_op": 20.0}, {"ns_per_op": 30.0}])
        self.write([rec1, rec2])
        cells, rejected = self.load()
        self.assertEqual(analyze.med(cells, "tiny", 1, "FastAlloc"), 20.0)
        self.assertEqual(rejected, [])

    def test_failed_mixed_repetition_record_excludes_only_itself(self):
        ok = make_record(workload="tiny", reps=[{"ns_per_op": 10.0}])
        bad = make_record(workload="ramp", checksum=False,
                          reps=[{"ns_per_op": 5.0}])
        self.write([ok, bad])
        cells, rejected = self.load()
        self.assertIn(("tiny", 1, "FastAlloc"), cells)
        self.assertNotIn(("ramp", 1, "FastAlloc"), cells)
        self.assertTrue(any("checksum" in f for f in rejected))

    # ---- per-rep value hygiene ----------------------------------------------

    def test_unusable_rep_values_do_not_poison_the_median(self):
        # A rep without ns_per_op, and a sentinel (-1), must not count.
        rec = make_record(reps=[{"ns_per_op": 100.0}, {},
                                {"ns_per_op": -1}])
        self.write([rec])
        cells, rejected = self.load()
        self.assertEqual(analyze.med(cells, "tiny", 1, "FastAlloc"), 100.0)
        self.assertEqual(rejected, [])

    def test_cell_of_only_unusable_values_reports_missing(self):
        rec = make_record(reps=[{}, {"ns_per_op": -1}])
        self.write([rec])
        cells, rejected = self.load()
        self.assertIsNone(analyze.med(cells, "tiny", 1, "FastAlloc"))
        # and the report renders it as '-', never crashes
        rc, out = self.run_main()
        self.assertEqual(rc, 0)
        self.assertNotIn("nan", out.lower())

    def test_half_populated_percentiles_skip_the_row(self):
        # p50 present but p99/p999 sentinels: the producer writes the three
        # percentiles as a set; a row missing any of them is skipped, not
        # printed with -1.0 sentinels and not crashed on.
        rec = make_record(reps=[{"ns_per_op": 100.0, "p50": 99.0}])
        self.write([rec])
        rc, out = self.run_main()
        self.assertEqual(rc, 0)
        self.assertIn("Latency percentiles", out)
        self.assertNotIn("| 99.0 | -1.0 |", out)
        self.assertNotIn("None", out)


if __name__ == "__main__":
    unittest.main(verbosity=2)
