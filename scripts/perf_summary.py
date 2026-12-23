"""Summarize complete Shared Engine reporting windows without printing raw log lines."""

import argparse
from collections import defaultdict
from collections.abc import Iterable
import json
from pathlib import Path
import re
from statistics import median


WINDOW = re.compile(
    r"PERF_WIN wins=(\d+) vis=(\d+) focus=\S trames=(\d+) fps=(\d+\.\d+) "
    r"dt_ms\(avg=\S+ p50=\S+ p95=(\d+\.\d+) p99=\S+ max=\S+\) "
    r"pics\(>28ms=\d+ >50ms=(\d+)\).*?RAM_MB\(ws=\S+ priv=(-?\d+)\).*?"
    r"CPU\(proc=(-?\d+\.\d+)% cores=\S+\) elapsed_ms=(\d+) "
)
POSE_EVENT = re.compile(
    r"kind=(initial|snapshot|direct|return|placement|refresh|path|population|uncertain|population_repair|combat_repair) "
    r"tick=(\d+) slot=(\d+) track=(\d+) before=(\d+) after=(\d+) same=([01]) action_ticks=(\d+)"
    r"(?: utc=\S+)?"
)
POSE_FIELDS = "direct returns single multi unknown still_multi clamps holds".split()
FIELDS = {
    "POSE_WORKERS": ["completed", "failed"],
    "POSE_TRACE": ["recorded", "dropped"],
    "POSE_FG": POSE_FIELDS,
    "POSE_BG": POSE_FIELDS,
    "PLAYBACK": "same changed moving unchanged held".split(),
    "SKINS": "immediate queued deduplicated superseded applied skipped suppressed rebuilt failed".split(),
    "COMBAT": "placement unresolved_placement spell_effects factory_repairs host_from_view".split(),
    "SEQUENCER": "matched host_fallback unknown changed_view".split(),
}


def summarize(lines: Iterable[str]) -> list[dict]:
    groups = defaultdict(list)
    sample = None
    window_index = 0
    for line in lines:
        line = line.strip()
        if line.startswith(("PERF_INIT", "diagnostic_session ")):
            window_index += 1
            sample = None
        elif line.startswith("PERF_WIN "):
            window_index += 1
            sample = None
            match = WINDOW.match(line)
            if match:
                wins, vis, frames, fps, p95, slow, memory, cpu, elapsed = match.groups()
                sample = dict(index=window_index, frames=int(frames), fps=float(fps), p95=float(p95), slow=int(slow),
                              memory=int(memory), cpu=float(cpu), elapsed=int(elapsed))
                groups[int(wins), int(vis)].append(sample)
        elif sample is not None:
            label, _, values = line.partition(" ")
            if label == "POSE_EVENT":
                event = POSE_EVENT.fullmatch(values)
                if event:
                    kind, *numbers = event.groups()
                    fields = ("tick", "slot", "track", "before", "after", "same", "action_ticks")
                    sample.setdefault("events", []).append(dict(zip(fields, map(int, numbers)), kind=kind))
            elif label in FIELDS:
                counts = dict(re.findall(r"\b([a-z_]+)=(\d+)\b", values))
                if all(key in counts for key in FIELDS[label]):
                    if label == "POSE_TRACE" and "report" in counts:
                        sample["report"] = int(counts["report"])
                    sample[label] = {key: int(counts[key]) for key in FIELDS[label]}

    result = []
    for (wins, vis), rows in sorted(groups.items()):
        def valid(key):
            return [row[key] for row in rows if row[key] >= 0]

        item = {
            "windows": wins, "visible": vis, "samples": len(rows),
            "frames": sum(valid("frames")), "frames_ge_50ms": sum(valid("slow")),
            "median_window_fps": median(valid("fps")),
            "worst_window_p95_ms": max(valid("p95")),
            "median_process_cpu_pct": median(valid("cpu")) if valid("cpu") else None,
            "peak_private_mb": max(valid("memory"), default=None),
        }
        for label, keys in FIELDS.items():
            complete = [row[label] for row in rows if label in row]
            if complete:
                item[label.lower()] = dict(samples=len(complete))
                item[label.lower()].update({key: sum(row[key] for row in complete) for key in keys})
        item["skin_failure_windows_end_ms"] = [
            row["elapsed"] for row in rows if row.get("SKINS", {}).get("failed")
        ]
        for label in ("COMBAT", "PLAYBACK", "POSE_FG", "POSE_BG"):
            if label.lower() in item:
                item[f"{label.lower()}_activity"] = [
                    {"end_ms": row["elapsed"], **row[label]}
                    for row in rows if any(row.get(label, {}).values())
                ]
        if "pose_trace" in item:
            # A live file can end mid-report. Never draw a chain through a
            # missing event, a visibility-group change or a dropped batch.
            events = []
            single_returns = []
            pending = {}
            last_index = last_elapsed = 0
            last_report = None
            for row in rows:
                report = row.get("report")
                # Legacy batches have no sequence number. They can prove
                # transitions within one batch only.
                if (row["index"] != last_index + 1 or row["elapsed"] <= last_elapsed
                        or last_report is None or report != last_report + 1):
                    pending.clear()
                last_index, last_elapsed, last_report = row["index"], row["elapsed"], report
                trace = row.get("POSE_TRACE")
                batch = row.get("events", [])
                if not trace or len(batch) != trace["recorded"]:
                    pending.clear()
                    continue
                for event in batch:
                    events.append(dict(event, end_ms=row["elapsed"]))
                    if not event["track"]:
                        continue
                    key = event["slot"], event["track"]
                    if (event["kind"] == "snapshot" and event["same"]
                            and event["before"] == event["after"] == 1):
                        continue
                    previous = pending.pop(key, None)
                    if (previous and event["kind"] == "direct" and event["before"] == 1
                            and not event["same"] and event["after"] > 1 and event["tick"] > previous["tick"]):
                        previous["multi_after_ticks"] = event["tick"] - previous["tick"]
                    if event["kind"] == "return" and event["after"] == 1:
                        pending[key] = dict(events[-1])
                        single_returns.append(pending[key])
                if trace["dropped"]:
                    pending.clear()
            item["pose_events"] = events
            item["single_returns"] = single_returns
        result.append(item)
    return result


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="A shared-engine-perf-*.log file or its directory")
    path = parser.parse_args().log
    if path.is_dir():
        path = max(path.glob("shared-engine-perf-*.log"), key=lambda p: p.stat().st_mtime_ns, default=None)
    if not path:
        parser.error("No performance log found")
    with path.open(encoding="utf-8", errors="replace") as lines:
        result = summarize(lines)
    if not result:
        parser.error("No performance window found yet")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
