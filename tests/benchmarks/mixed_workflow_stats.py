"""CPU-only summaries and same-configuration comparisons for the mixed profile."""

import math
from statistics import median

from dataset_capture_benchmark import distribution


SCHEMA = "container.mixed-workflow-baseline"


def check(ok, message):
    if not ok:
        raise ValueError(message)


def summarize(result, cycles):
    workload = result["workload"]
    check(cycles >= 6 and workload["cycles"] == cycles and workload["warmupCycles"] == 1
          and workload["fixtureSha256"] and result["raw"] and result["metrics"]
          and isinstance(result["unavailable"], list), "Incomplete workload or missing observations")
    check([row["cycle"] for row in result["quiescence"]] == list(range(1, cycles + 1)),
          "Missing lifecycle checkpoints")
    metrics = {}
    trends = {}
    for key, values in result["metrics"].items():
        check(key.endswith(("Bytes", "Count", "Ms", "PerSecond")) and isinstance(values, list) and values
              and all(type(x) in (float, int) and math.isfinite(x) and x >= 0 for x in values),
              f"Invalid or missing observations for {key}")
        metrics[key] = distribution(values)
        if key.endswith(("Bytes", "Count")) and len(values) == cycles:
            change = values[-1] - values[0]
            trends[key] = {"first": values[0], "last": values[-1], "delta": change,
                           "monotoneGrowth": change > 0 and all(a <= b for a, b in zip(values, values[1:]))}
    return {"workload": workload, "unavailable": result["unavailable"], "metrics": metrics, "trends": trends}


def profile(run):
    result = {"configuration": run["configuration"], "unmeasured": run["unmeasured"]}
    for name, row in run["summary"].items():
        result[name] = {"workload": row["workload"], "unavailable": row["unavailable"],
                        "samples": {key: stats["count"] for key, stats in row["metrics"].items()}}
    return result


def differences(left, right, path=""):
    if isinstance(left, dict) and isinstance(right, dict):
        for key in sorted(left.keys() | right.keys()):
            field = f"{path}.{key}" if path else key
            if key not in left or key not in right:
                yield field
            else:
                yield from differences(left[key], right[key], field)
    elif left != right:
        yield path


def measurements(run):
    """Gate peaks for resources, medians for timing, and p95 for larger populations."""
    values = {}
    for name, row in run["summary"].items():
        for key, stats in row["metrics"].items():
            if key.endswith(("Bytes", "Count")):
                values[f"{name}.{key}.max"] = stats["max"]
            else:
                values[f"{name}.{key}.median"] = stats["median"]
                if stats["count"] >= 20:
                    values[f"{name}.{key}.p95"] = stats["p95"]
    return values


def budget(key, samples):
    metric = key.split(".")[1]
    center = median(samples)
    # Retained VMA sizes and object counts are deterministic on this workload.
    # Host page totals vary. Allow a small working-set margin between launches.
    floor = 0.10
    if metric.endswith(("Bytes", "Count")):
        floor = 0.02 if metric in {"peakResidentBytes", "idleResidentBytes", "idlePrivateBytes",
                                   "peakCommitBytes", "peakHostBytes"} else 0
    spread = max(abs(x - center) for x in samples)
    margin = max(center * floor, 2 * spread)
    direction = -1 if metric.endswith("PerSecond") else 1
    check(direction == 1 or center > 2 * margin, f"Throughput too noisy to calibrate: {key}")
    return {"samples": samples, "center": center, "maxDeviation": spread,
            "direction": "lower" if direction == 1 else "higher",
            "warn": center + direction * margin, "fail": center + direction * 2 * margin}


def calibrate(runs, reason, previous):
    check(reason.strip(), "Explain this calibration")
    check(len(runs) >= 3 and all(len({r[key] for r in runs}) == len(runs) for key in ("id", "sha256")),
          "Supply at least three independent runs")
    first = runs[0]
    identity = profile(first)
    series = []
    evidence = []
    for run in runs:
        changes = list(differences(identity, profile(run)))
        check(not changes and run["subject"] == first["subject"],
              f"Incompatible qualification, package or profile: {changes}")
        series.append(measurements(run))
        evidence.append({key: run[key] for key in ("id", "run", "sha256", "qualification")})
    return {"schema": SCHEMA, "version": 1, "reason": reason, "previous": previous, "evidence": evidence,
            "profile": identity, "subject": first["subject"],
            "budgets": {key: budget(key, [row[key] for row in series]) for key in series[0]}}


def compare(base, run, build_change=None):
    check(base["schema"] == SCHEMA and base["version"] == 1 and base["reason"].strip()
          and len(base["evidence"]) >= 3 and base["budgets"], "Invalid baseline")
    result = {"subject": run["subject"], "qualification": run["qualification"], "runSha256": run["sha256"],
              "buildChange": build_change, "unmeasured": run["unmeasured"]}
    changes = list(differences(base["profile"], profile(run)))
    if not (build_change or "").strip():
        changes.extend(differences(base["subject"], run["subject"], "subject"))
    if changes:
        return dict(result, status="incompatible", differences=changes)
    check(all(item["id"] != run["id"] and item["sha256"] != run["sha256"] for item in base["evidence"]),
          "Compare an independent run, not a calibration sample")
    actual = measurements(run)
    check(actual.keys() == base["budgets"].keys(), "Missing or unexpected limits")
    deltas, warnings, failures = {}, [], []
    for key, value in actual.items():
        limit = base["budgets"][key]
        samples = limit["samples"]
        check(len(samples) == len(base["evidence"]) and limit == budget(key, samples),
              f"Recalibrate instead of editing {key}")
        center = limit["center"]
        sign = 1 if limit["direction"] == "lower" else -1
        status = "passed"
        if sign * (value - limit["fail"]) > 0:
            status = "failed"
            failures.append(key)
        elif sign * (value - limit["warn"]) > 0:
            status = "warning"
            warnings.append(key)
        deltas[key] = {"status": status, "actual": value, "reference": center, "delta": value - center,
                       "percent": 100 * (value - center) / center if center else None,
                       "warn": limit["warn"], "fail": limit["fail"], "better": limit["direction"]}
    return dict(result, status="failed" if failures else "warning" if warnings else "passed",
                failures=failures, warnings=warnings, deltas=deltas,
                trends={name: row["trends"] for name, row in run["summary"].items()})
