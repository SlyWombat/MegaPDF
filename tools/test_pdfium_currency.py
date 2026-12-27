"""release-readiness 9c's decision, on canned chromiumdash data (#884).

    python3 -m unittest tools/test_pdfium_currency.py
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pdfium_currency import assess  # noqa: E402

# chromiumdash fetch_milestones as it read on 2026-12-27, trimmed to the fields used.
MILESTONES = [
    {"milestone": 161, "pdfium_branch": "8219", "schedule_phase": "beta"},
    {"milestone": 160, "pdfium_branch": "8195", "schedule_phase": "stable_cut"},
    {"milestone": 159, "pdfium_branch": "8154", "schedule_phase": "stable"},
    {"milestone": 158, "pdfium_branch": "8127", "schedule_phase": None},
    {"milestone": 157, "pdfium_branch": "8103", "schedule_phase": None},
    {"milestone": 156, "pdfium_branch": "8078", "schedule_phase": "extended"},
]
# Google moved Stable back from M160 to M159 (2026-12-15).
SERVED = {"Stable": (159, "159.0.7778.205"), "Extended": (156, "156.0.7631.240")}


class Assess(unittest.TestCase):
    def test_ahead_of_stable_in_stable_cut_is_ok_and_checks_the_head(self):
        status, line, head = assess("8195", SERVED, MILESTONES)
        self.assertEqual(status, "OK")
        self.assertTrue(head)
        self.assertIn("M160 (stable_cut), ahead of Stable M159 (chromium/8154)", line)

    def test_ahead_of_stable_in_beta_is_ok(self):
        status, _, head = assess("8219", SERVED, MILESTONES)
        self.assertEqual((status, head), ("OK", True))

    def test_the_stable_branch_is_ok(self):
        served = {"Stable": (160, "160.0.7800.1"), "Extended": (156, "156.0.7631.240")}
        status, line, head = assess("8195", served, MILESTONES)
        self.assertEqual((status, head), ("OK", True))
        self.assertIn("Stable M160", line)

    def test_the_extended_branch_is_ok(self):
        status, line, head = assess("8078", SERVED, MILESTONES)
        self.assertEqual((status, head), ("OK", True))
        self.assertIn("Extended M156", line)

    def test_a_weekly_snapshot_is_not_a_milestone_branch(self):
        status, line, head = assess("7934", SERVED, MILESTONES)
        self.assertEqual((status, head), ("ATTENTION", False))
        self.assertIn("not a supported Chrome milestone branch", line)

    def test_an_older_milestone_google_no_longer_serves(self):
        status, line, head = assess("8127", SERVED, MILESTONES)
        self.assertEqual((status, head), ("ATTENTION", False))
        self.assertIn("M158 (no phase) and Google no longer serves it", line)

    def test_a_missing_phase_field_is_attention(self):
        rows = [dict(m) for m in MILESTONES]
        del rows[1]["schedule_phase"]
        status, line, head = assess("8195", SERVED, rows)
        self.assertEqual((status, head), ("ATTENTION", False))
        self.assertIn("could not read the phase of M160", line)

    def test_stable_cut_but_not_ahead_of_stable_is_attention(self):
        # A phase that says "ahead" on a milestone that is not: trust the numbers.
        served = {"Stable": (161, "161.0.1.1"), "Extended": (156, "156.0.7631.240")}
        status, _, head = assess("8195", served, MILESTONES)
        self.assertEqual((status, head), ("ATTENTION", False))


if __name__ == "__main__":
    unittest.main()
