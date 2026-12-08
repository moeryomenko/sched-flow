#!/usr/bin/env python3
"""Fit the diagnostic CPU/completion geometry model from raw JSONL receipts."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import sys


FEATURES = ("segments", "elements", "retries")
COEFFICIENTS = ("A", "B", "C", "D")
STRATUM_KEYS = (
    "arm",
    "cache_protocol",
    "runtime_hooks_compiled",
    "binary_sha256",
    "compiler_flags_sha256",
    "cpu_mask",
    "topology",
    "governor",
    "cgroup_limits",
    "workload_seed",
    "placement",
)
STRATUM_TEXT_KEYS = (
    "arm",
    "cache_protocol",
    "binary_sha256",
    "compiler_flags_sha256",
    "cpu_mask",
    "topology",
    "governor",
    "placement",
)


def _number(record, key):
    value = record.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    if not math.isfinite(value):
        return None
    return value


def _observations(records):
    observations = []
    excluded = []
    for line, record in enumerate(records, 1):
        reason = None
        if not isinstance(record, dict):
            reason = "receipt_not_object"
        elif record.get("status") != "ok":
            reason = "status_not_ok"
        elif record.get("useful_work_check") != "PASS":
            reason = "useful_work_not_verified"
        elif not isinstance(record.get("cohort_id"), str) or not record["cohort_id"]:
            reason = "independent_cohort_id_missing"
        elif not isinstance(record.get("sample_id"), str) or not record["sample_id"]:
            reason = "sample_id_missing"
        elif not isinstance(record.get("analysis_stratum"), dict):
            reason = "analysis_stratum_missing"
        elif (
            any(key not in record["analysis_stratum"] for key in STRATUM_KEYS)
            or any(
                not isinstance(record["analysis_stratum"].get(key), str)
                or not record["analysis_stratum"][key]
                for key in STRATUM_TEXT_KEYS
            )
            or not isinstance(
                record["analysis_stratum"].get("runtime_hooks_compiled"), bool
            )
            or not isinstance(record["analysis_stratum"].get("cgroup_limits"), dict)
            or not record["analysis_stratum"]["cgroup_limits"]
            or isinstance(record["analysis_stratum"].get("workload_seed"), bool)
            or not isinstance(record["analysis_stratum"].get("workload_seed"), int)
        ):
            reason = "analysis_stratum_incomplete"
        elif any(
            key in record and record["analysis_stratum"][key] != record[key]
            for key in ("arm", "cache_protocol", "runtime_hooks_compiled")
        ):
            reason = "analysis_stratum_conflicts_with_receipt"
        else:
            completed = _number(record, "completed_operations")
            segments = _number(record, "actual_segments")
            elements = _number(record, "elements")
            cpu = _number(record, "process_cpu_ns")
            busy = _number(record, "busy_retries")
            full = _number(record, "queue_full_retries")
            values = (completed, segments, elements, cpu, busy, full)
            if any(value is None for value in values):
                reason = "required_work_or_cpu_field_missing"
            elif any(not float(value).is_integer() for value in values):
                reason = "nonintegral_work_or_retry_count"
            elif completed <= 0 or segments <= 0 or elements <= 0 or cpu <= 0:
                reason = "invalid_work_or_cpu_value"
            elif busy < 0 or full < 0:
                reason = "invalid_retry_value"
            else:
                observations.append(
                    {
                        "receipt_line": line,
                        "cohort_id": record["cohort_id"],
                        "sample_id": record["sample_id"],
                        "analysis_stratum": record["analysis_stratum"],
                        "x": [
                            segments / completed,
                            elements,
                            (busy + full) / completed,
                        ],
                        "y": cpu / completed,
                    }
                )
        if reason is not None:
            excluded.append({"receipt_line": line, "reason": reason})
    return observations, excluded


def _correlation(columns):
    result = {}
    maximum = 0.0
    for left in range(len(FEATURES)):
        for right in range(left + 1, len(FEATURES)):
            a = columns[left]
            b = columns[right]
            mean_a = math.fsum(a) / len(a)
            mean_b = math.fsum(b) / len(b)
            centered_a = [value - mean_a for value in a]
            centered_b = [value - mean_b for value in b]
            norm_a = math.sqrt(math.fsum(value * value for value in centered_a))
            norm_b = math.sqrt(math.fsum(value * value for value in centered_b))
            value = None
            if norm_a > 0 and norm_b > 0:
                value = math.fsum(
                    x * y for x, y in zip(centered_a, centered_b, strict=True)
                ) / (norm_a * norm_b)
                maximum = max(maximum, abs(value))
            result[f"{FEATURES[left]}_vs_{FEATURES[right]}"] = value
    return {"pairwise": result, "max_abs_correlation": maximum}


def _fit(observations):
    rows = len(observations)
    columns = [
        [observation["x"][feature] for observation in observations]
        for feature in range(len(FEATURES))
    ]
    means = [math.fsum(column) / rows for column in columns]
    scales = [
        math.sqrt(math.fsum((value - mean) ** 2 for value in column) / rows)
        for column, mean in zip(columns, means, strict=True)
    ]
    collinearity = _correlation(columns)
    if any(scale == 0 for scale in scales):
        return None, collinearity | {"qr_diagonal_ratio": 0.0}

    design = [[1.0] * rows]
    design.extend(
        [(value - mean) / scale for value in column]
        for column, mean, scale in zip(columns, means, scales, strict=True)
    )
    q_columns = []
    upper = [[0.0] * len(design) for _ in design]
    for index, column in enumerate(design):
        residual = list(column)
        for _ in range(2):
            for previous, basis in enumerate(q_columns):
                projection = math.fsum(
                    left * right for left, right in zip(basis, residual, strict=True)
                )
                upper[previous][index] += projection
                residual = [
                    value - projection * unit
                    for value, unit in zip(residual, basis, strict=True)
                ]
        diagonal = math.sqrt(math.fsum(value * value for value in residual))
        upper[index][index] = diagonal
        if diagonal <= 1e-10 * math.sqrt(rows):
            ratio = diagonal / max(value for row in upper for value in row)
            return None, collinearity | {"qr_diagonal_ratio": ratio}
        q_columns.append([value / diagonal for value in residual])

    response = [observation["y"] for observation in observations]
    projected = [
        math.fsum(left * right for left, right in zip(basis, response, strict=True))
        for basis in q_columns
    ]
    scaled = [0.0] * len(design)
    for row in range(len(design) - 1, -1, -1):
        remainder = projected[row] - math.fsum(
            upper[row][column] * scaled[column]
            for column in range(row + 1, len(design))
        )
        scaled[row] = remainder / upper[row][row]

    betas = [scaled[index + 1] / scales[index] for index in range(len(FEATURES))]
    intercept = scaled[0] - math.fsum(
        beta * mean for beta, mean in zip(betas, means, strict=True)
    )
    ratio = min(upper[index][index] for index in range(len(design))) / max(
        upper[index][index] for index in range(len(design))
    )
    coefficients = dict(zip(COEFFICIENTS, [intercept, *betas], strict=True))
    return coefficients, collinearity | {"qr_diagonal_ratio": ratio}


def _predict(coefficients, observation):
    return coefficients["A"] + math.fsum(
        coefficients[name] * observation["x"][index]
        for index, name in enumerate(COEFFICIENTS[1:])
    )


def _error_report(coefficients, observations):
    errors = []
    predictions = []
    for observation in observations:
        predicted = _predict(coefficients, observation)
        error = observation["y"] - predicted
        errors.append(error)
        predictions.append(
            {
                "receipt_line": observation["receipt_line"],
                "observed_ns_per_completion": observation["y"],
                "predicted_ns_per_completion": predicted,
                "residual_ns_per_completion": error,
            }
        )
    return {
        "rows": len(observations),
        "rmse_ns_per_completion": math.sqrt(
            math.fsum(error * error for error in errors) / len(errors)
        ),
        "mae_ns_per_completion": math.fsum(abs(error) for error in errors)
        / len(errors),
        "max_abs_error_ns_per_completion": max(abs(error) for error in errors),
        "predictions": predictions,
    }


def analyze_records(exploratory_records, heldout_records):
    training, training_excluded = _observations(exploratory_records)
    heldout, heldout_excluded = _observations(heldout_records)
    report = {
        "status": "not_run",
        "response": "process_cpu_ns / completed_operations",
        "predictors": {
            "B": "actual_segments / completed_operations",
            "C": "elements per operation",
            "D": "(busy_retries + queue_full_retries) / completed_operations",
            "A": "fixed lifecycle cost per completion",
        },
        "scope": "process CPU fields retain each receipt's documented drain scope; B uses derived configured segment geometry",
        "exploratory": {
            "attempted_receipts": len(exploratory_records),
            "accepted_receipts": len(training),
            "excluded": training_excluded,
        },
        "heldout": {
            "attempted_receipts": len(heldout_records),
            "accepted_receipts": len(heldout),
            "excluded": heldout_excluded,
        },
        "model": None,
    }
    training_cohorts = {row["cohort_id"] for row in training}
    heldout_cohorts = {row["cohort_id"] for row in heldout}
    training_samples = {row["sample_id"] for row in training}
    heldout_samples = {row["sample_id"] for row in heldout}
    report["independence"] = {
        "exploratory_cohorts": sorted(training_cohorts),
        "heldout_cohorts": sorted(heldout_cohorts),
        "disjoint_sample_ids": not bool(training_samples & heldout_samples),
        "compatible_stratum": False,
        "attestation": "caller-provided metadata; not authenticated by this analyzer",
        "duplicate_sample_ids_within_cohort": (
            len(training_samples) != len(training)
            or len(heldout_samples) != len(heldout)
        ),
    }
    if training and heldout:
        training_strata = {
            json.dumps(row["analysis_stratum"], sort_keys=True) for row in training
        }
        heldout_strata = {
            json.dumps(row["analysis_stratum"], sort_keys=True) for row in heldout
        }
        report["independence"]["compatible_stratum"] = (
            len(training_strata) == 1 and training_strata == heldout_strata
        )
    independent = (
        len(training_cohorts) == 1
        and len(heldout_cohorts) == 1
        and training_cohorts.isdisjoint(heldout_cohorts)
        and report["independence"]["disjoint_sample_ids"]
        and not report["independence"]["duplicate_sample_ids_within_cohort"]
        and report["independence"]["compatible_stratum"]
    )
    if training and heldout and not independent:
        report["status"] = "unsupported_independence_or_stratum"
        return report
    if len(training) < len(COEFFICIENTS) + 1 or not heldout:
        return report

    coefficients, collinearity = _fit(training)
    report["model"] = {
        "coefficients": coefficients,
        "training": None,
        "heldout": None,
        "collinearity": collinearity,
        "interpretation": "descriptive regression, not causal attribution",
    }
    if coefficients is None:
        report["status"] = "insufficient_identifiable_geometry"
        return report

    report["model"]["training"] = _error_report(coefficients, training)
    report["model"]["heldout"] = _error_report(coefficients, heldout)
    report["status"] = "ok"
    return report


def _read_jsonl(path):
    data = Path(path).read_bytes()
    records = []
    for line, raw in enumerate(data.splitlines(), 1):
        try:
            records.append(json.loads(raw))
        except (json.JSONDecodeError, UnicodeDecodeError):
            records.append({"_parse_error": line})
    return records, hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--exploratory", required=True, help="exploratory raw receipt JSONL"
    )
    parser.add_argument("--heldout", required=True, help="held-out raw receipt JSONL")
    parser.add_argument("--output", type=Path, help="write report JSON here")
    args = parser.parse_args()
    try:
        exploratory, exploratory_hash = _read_jsonl(args.exploratory)
        heldout, heldout_hash = _read_jsonl(args.heldout)
    except OSError as error:
        parser.error(str(error))
    report = analyze_records(exploratory, heldout)
    report["inputs"] = {
        "exploratory_sha256": exploratory_hash,
        "heldout_sha256": heldout_hash,
    }
    encoded = json.dumps(report, indent=2, sort_keys=True, allow_nan=False) + "\n"
    if args.output:
        args.output.write_text(encoded, encoding="utf-8")
    else:
        sys.stdout.write(encoded)
    return 0 if report["status"] in {"ok", "not_run"} else 2


if __name__ == "__main__":
    raise SystemExit(main())
