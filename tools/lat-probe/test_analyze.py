"""Deterministic checks for the row math and best-effort trace alignment."""
import contextlib
import copy
import io
import json
from pathlib import Path
import unittest

import analyze


class AnalyzeTest(unittest.TestCase):
    def setUp(self):
        self.data = json.loads(Path(__file__).with_name("fixture.json").read_text())

    def test_folded_latest_anchor_fallback_and_bounds(self):
        first, second = analyze.samples(self.data)
        self.assertEqual(first["rx_to_task_end"], 20)
        self.assertEqual(first["wait_raf"], 4)
        self.assertEqual(first["accept"], 1)
        self.assertEqual(first["U"], 7)
        self.assertEqual(first["U_cap"], 5)
        self.assertEqual(second["rx_to_task_end"], 22)
        self.assertEqual(second["U"], 11)
        self.assertNotIn("U_cap", second)

    def test_redraw_missing_apply_and_later_reused_seq(self):
        data = copy.deepcopy(self.data)
        data["messages"].append({"seq": 2, "ev_ts": 900, "t_handler": 901, "t_accept_end": 902})
        data["frames"][1].update(seqs=[], t_apply0=None, t_apply1=None)
        a, b = analyze.samples(data)
        self.assertEqual(a["rx_to_task_end"], 20)
        self.assertNotIn("rx_to_task_end", b)
        self.assertIsNone(b["apply"])
        self.assertNotIn("U", b)

    def test_trace_units_nested_tasks_and_present(self):
        rows = analyze.samples(self.data)
        events = [
            {"name": "thread_name", "ph": "M", "pid": 1, "tid": 2, "args": {"name": "CrGpuMain"}},
            {"name": "lat:f1:s", "ts": 1000000},
            {"name": "lat:f1:e", "ts": 1014000},
            {"name": "lat:f2:s", "ts": 1025000},
            {"name": "lat:f2:e", "ts": 1042000},
            {"name": "RunTask", "ph": "X", "pid": 1, "tid": 2, "ts": 1005000, "dur": 3000},
            {"name": "GL", "ph": "X", "pid": 1, "tid": 2, "ts": 1006000, "dur": 1000},
            {"name": "FramePresented", "ts": 1016000},
        ]
        with contextlib.redirect_stderr(io.StringIO()) as out:
            analyze.align_trace(rows, self.data["frames"], events)
        self.assertEqual(rows[0]["gpu_task_ms"], 3)
        self.assertEqual(rows[0]["task_end_to_present"], 2)
        self.assertIn("BEST-EFFORT", out.getvalue())

    def test_zero_calls_has_no_first_call_bound(self):
        frame = self.data["frames"][0]
        frame["calls"] = 0
        self.assertNotIn("U", analyze.samples(self.data)[0])
        frame.update(calls=8, first_cover_ms=1, first_exec_prep_ms=1, first_calls=0)
        self.assertNotIn("U", analyze.samples(self.data)[0])

    def test_first_draw_bound_uses_first_draw_phases(self):
        self.data["frames"][0].update(
            t_apply0=0, t_apply1=2, t_before_draw1=3, t_draw0=3,
            first_cover_ms=1, first_exec_prep_ms=1, first_calls=1,
            cover_ms=3, exec_prep_ms=4, calls=2, gpu_ms=8,
        )
        row = analyze.samples(self.data)[0]
        self.assertEqual(row["before_draw"], 1)
        self.assertEqual(row["U"], 5)
        self.assertEqual(row["U_cap"], 5)
        self.assertEqual(row["cover"], 3)
        self.assertEqual(row["exec_prep"], 4)

    def test_joins_across_drains_from_the_same_origin(self):
        origin = self.data["origin"]
        message = self.data["messages"][1]
        message.update(applied_in_message=True, t_apply0=16, t_apply1=18)
        frame = self.data["frames"][0]
        received = {"origin": origin, "messages": [message], "frames": []}
        drawn = {"origin": origin, "messages": [], "frames": [frame]}

        row, message_apply = analyze.samples(analyze.merge_dumps([received, drawn]))
        self.assertEqual(row["rx_to_handler"], 1)
        self.assertEqual(row["accept"], 1)
        self.assertEqual(row["wait_raf"], 4)
        self.assertEqual(row["rx_to_task_end"], 20)
        self.assertEqual(message_apply["message_apply"], 2)
        with self.assertRaisesRegex(ValueError, "different origins"):
            analyze.merge_dumps([received, {**drawn, "origin": origin + 1}])

    def test_message_apply_is_separate_and_each_joined_message_counts_once(self):
        self.data["messages"][0].update(applied_in_message=True, t_apply0=4, t_apply1=9)
        self.data["messages"][1].update(applied_in_message=True, t_apply0=10, t_apply1=12)
        first, second = self.data["frames"]
        first.update(t_apply0=None, t_apply1=None, seqs=[1, 1, 2])
        second["seqs"].append(1)

        rows = analyze.samples(self.data)
        self.assertIsNone(rows[0]["apply"])
        self.assertNotIn("U", rows[0])
        self.assertEqual([row["message_apply"] for row in rows if "message_apply" in row], [5, 2])


if __name__ == "__main__":
    unittest.main()
