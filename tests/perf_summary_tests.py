import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from scripts.perf_summary import summarize


WINDOW = ("PERF_WIN wins=4 vis=1 focus=B trames=300 fps=60.0 "
          "dt_ms(avg=16.67 p50=16.67 p95=19.00 p99=23.10 max=50.01) "
          "pics(>28ms=1 >50ms=1) target=60 vsync=0 RAM_MB(ws=200 priv=250) "
          "GC_MB(heap=0 used=0) CPU(proc=9.0% cores=72.0%) elapsed_ms=5000 private_ws_mb=130")
SKINS = ("  SKINS immediate=2 queued=3 deduplicated=1 superseded=0 applied=1 skipped=0 "
         "suppressed=7 rebuilt=2 failed=1 utc=2026-01-01")


class SummaryTests(unittest.TestCase):
    def test_groups_visibility_and_keeps_only_numeric_fields(self):
        a, b = summarize(["unknown text", WINDOW, SKINS,
                          "  SEQUENCER matched=1 host_fallback=3 unknown=2 changed_view=0",
                          WINDOW.replace("60.0 ", "30.0 "), "  SKINS immediate=7",
                          WINDOW.replace("vis=1", "vis=2")])
        self.assertEqual((a["samples"], a["median_window_fps"], a["frames_ge_50ms"]), (2, 45, 2))
        self.assertEqual(a["skins"]["samples"], 1)
        self.assertEqual(a["sequencer"]["host_fallback"], 3)
        self.assertEqual(a["skin_failure_windows_end_ms"], [5000])
        self.assertNotIn("unknown text", str(a))
        self.assertNotIn("skins", b)
        self.assertEqual((b["visible"], b["peak_private_mb"]), (2, 250))

    def test_combat_counters_keep_time_and_support_older_logs(self):
        counts = "  COMBAT placement=1 unresolved_placement=0 spell_effects=4 factory_repairs=2 host_from_view=0"
        newer = WINDOW.replace("elapsed_ms=5000", "elapsed_ms=10000")
        row, = summarize([WINDOW, counts, newer, counts, WINDOW, "  COMBAT placement=8"])
        self.assertEqual(row["combat"]["factory_repairs"], 4)
        self.assertEqual(row["combat"]["samples"], 2)
        self.assertEqual([event["end_ms"] for event in row["combat_activity"]], [5000, 10000])
        self.assertNotIn("combat", summarize([WINDOW])[0])

    def test_playback_windows(self):
        counts = "  PLAYBACK same=1 changed=2 moving=1 unchanged=0 held=1"
        row, = summarize([WINDOW, counts, WINDOW, "  PLAYBACK same=9"])
        self.assertEqual(row["playback"]["same"], 1)
        self.assertEqual(row["playback_activity"][0]["end_ms"], 5000)
        self.assertNotIn("playback", summarize([WINDOW])[0])

    def test_foreground_and_background_poses(self):
        fg = "POSE_FG direct=1 returns=2 single=1 multi=2 unknown=0 still_multi=1 clamps=2 holds=0"
        bg = "POSE_BG direct=0 returns=1 single=1 multi=0 unknown=0 still_multi=0 clamps=0 holds=18"
        row, = summarize([WINDOW, fg, bg, WINDOW, "POSE_FG direct=3"])
        self.assertEqual(row["pose_fg"]["still_multi"], 1)
        self.assertEqual(row["pose_fg"]["direct"], 1)
        self.assertEqual(row["pose_bg_activity"][0]["holds"], 18)
        self.assertNotIn("pose_fg", summarize([WINDOW])[0])

    def test_pose_trace_pairs_only_continuous_tracks(self):
        start = "POSE_EVENT kind=return tick=100 slot=2 track=7 before=1 after=1 same=1 action_ticks=16"
        end = "POSE_EVENT kind=direct tick=154 slot=2 track=7 before=1 after=26 same=0 action_ticks=0"
        report = "POSE_TRACE recorded=1 dropped=0 report=1"
        newer = WINDOW.replace("elapsed_ms=5000", "elapsed_ms=10000")
        second = report.replace("report=1", "report=2")
        row, = summarize([WINDOW, start, report, newer, end, second])
        self.assertEqual(row["single_returns"][0]["multi_after_ticks"], 54)
        for gap in ([report.replace("dropped=0", "dropped=1")], [report, WINDOW],
                    [report, WINDOW.replace("vis=1", "vis=2")], [report, "PERF_INIT"]):
            row = summarize([WINDOW, start, *gap, newer, end, second])[0]
            self.assertNotIn("multi_after_ticks", row["single_returns"][0])
        for stamp, event, batch in ((WINDOW, end, second), (newer, end, report),
                                    (newer, end, second.replace("report=2", "report=3")),
                                    (newer, end.replace("track=7", "track=8"), second)):
            row, = summarize([WINDOW, start, report, stamp, event, batch])
            self.assertNotIn("multi_after_ticks", row["single_returns"][0])
        for kind in ("uncertain", "snapshot"):
            interruption = end.replace("direct", kind).replace("tick=154", "tick=111")
            row, = summarize([WINDOW, start, interruption, end, report.replace("recorded=1", "recorded=3")])
            self.assertNotIn("multi_after_ticks", row["single_returns"][0])
        row, = summarize([WINDOW, start + " unexpected", report])
        self.assertEqual(row["pose_events"], [])
        self.assertNotIn("pose_events", summarize([WINDOW])[0])

    def test_pose_repair_markers_and_worker_errors(self):
        marker = "POSE_EVENT kind=population_repair tick=12 slot=1 track=0 before=0 after=0 same=0 action_ticks=0"
        row, = summarize([WINDOW, marker, marker.replace("population", "combat"),
                          "POSE_TRACE recorded=2 dropped=0 report=4", "POSE_WORKERS completed=32 failed=1"])
        self.assertEqual([e["kind"] for e in row["pose_events"]], ["population_repair", "combat_repair"])
        self.assertEqual(row["pose_workers"]["failed"], 1)
        self.assertEqual(row["single_returns"], [])

    def test_missing_metrics_and_incomplete_windows(self):
        self.assertEqual(summarize(["PERF_INIT", SKINS, "PERF_WIN wins=1"]), [])
        row, = summarize([WINDOW.replace("priv=250", "priv=-1").replace("9.0%", "-1.0%"),
                          "PERF_WIN wins=1", SKINS])
        self.assertIsNone(row["peak_private_mb"])
        self.assertIsNone(row["median_process_cpu_pct"])
        self.assertNotIn("skins", row)
