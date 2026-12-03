"""Score classwise visible boxes on one fixed, fully annotated test split."""

from collections import defaultdict
from statistics import mean


IOU_THRESHOLDS = tuple(value / 100 for value in range(50, 100, 5))
OPERATING_SCORE = .25
MAX_DETECTIONS = 100


def iou(first, second):
    width = max(0, min(first[2], second[2]) - max(first[0], second[0]))
    height = max(0, min(first[3], second[3]) - max(first[1], second[1]))
    intersection = width * height
    union = ((first[2] - first[0]) * (first[3] - first[1]) +
             (second[2] - second[0]) * (second[3] - second[1]) - intersection)
    return intersection / union if union > 0 else 0.0


def match(ranked, ground_truth, threshold):
    matched = set()
    decisions = []
    for image_id, prediction in ranked:
        eligible = ((overlap, index) for index, box in ground_truth.get(image_id, ())
                    if (image_id, index) not in matched
                    for overlap in (iou(prediction["xyxy"], box["xyxy"]),) if overlap >= threshold)
        best = max(eligible, default=None, key=lambda pair: (pair[0], -pair[1]))
        key = (image_id, best[1]) if best is not None else None
        if key is not None:
            matched.add(key)
        decisions.append(key)
    return decisions


def average_precision(decisions, positives):
    """Use the 101-point interpolated precision envelope for one IoU threshold."""
    precision = []
    recall = []
    true_positives = 0
    for rank, decision in enumerate(decisions, 1):
        true_positives += decision is not None
        precision.append(true_positives / rank)
        recall.append(true_positives / positives)
    best = 0.0
    for index in reversed(range(len(precision))):
        best = max(best, precision[index])
        precision[index] = best
    index = 0
    sampled = []
    for point in range(101):
        while index < len(recall) and recall[index] < point / 100:
            index += 1
        sampled.append(precision[index] if index < len(precision) else 0.0)
    return mean(sampled)


def ratio(numerator, denominator):
    return numerator / denominator if denominator else 0.0


def ranked_predictions(test_rows, predictions):
    return {
        row["id"]: sorted(predictions[row["id"]], key=lambda det: -det["score"])[:MAX_DETECTIONS]
        for row in sorted(test_rows, key=lambda item: item["id"])
    }


def score(test_rows, predictions, classes):
    per_image = ranked_predictions(test_rows, predictions)
    ground_truth = {row["id"]: row["boxes"] for row in test_rows}
    per_class = {}
    matched = set()
    false_positives = defaultdict(list)
    for category in classes:
        class_id = category["id"]
        truth = {image_id: [(index, box) for index, box in enumerate(boxes) if box["classId"] == class_id]
                 for image_id, boxes in ground_truth.items()}
        positives = sum(map(len, truth.values()))
        if not positives:
            raise ValueError(f"test split has no object boxes for class {class_id}")
        candidates = sorted(((image_id, det) for image_id, detections in per_image.items()
                             for det in detections if det["classId"] == class_id),
                            key=lambda pair: -pair[1]["score"])
        decisions = {threshold: match(candidates, truth, threshold) for threshold in IOU_THRESHOLDS}
        precision_at_iou = {f"{threshold:.2f}": average_precision(matches, positives)
                            for threshold, matches in decisions.items()}
        operating = [(candidate, decision) for candidate, decision in zip(candidates, decisions[.50], strict=True)
                     if candidate[1]["score"] >= OPERATING_SCORE]
        hits = {decision for _, decision in operating if decision is not None}
        matched.update(hits)
        for (image_id, detection), decision in operating:
            if decision is None:
                false_positives[image_id].append(detection)
        true_positives = len(hits)
        per_class[str(class_id)] = {"name": category["name"], "support": positives, "detections": len(candidates),
                                    "truePositives": true_positives, "falsePositives": len(operating) - true_positives,
                                    "falseNegatives": positives - true_positives,
                                    "precision": ratio(true_positives, len(operating)),
                                    "recall": ratio(true_positives, positives),
                                    "ap50": precision_at_iou["0.50"], "ap50To95": mean(precision_at_iou.values()),
                                    "apByIou": precision_at_iou}
    return {"mAP50": mean(row["ap50"] for row in per_class.values()),
            "mAP50To95": mean(row["ap50To95"] for row in per_class.values()), "perClass": per_class,
            "errors": error_breakdown(test_rows, per_image, matched, false_positives)}


def occlusion_band(box):
    value = box.get("visibility")
    if value is None:
        return "unavailable"
    if value < .50:
        return "severe"
    if value < .85:
        return "partial"
    return "light-or-none"


def describe_miss(box, predictions):
    above_score = [det for det in predictions if det["score"] >= OPERATING_SCORE]
    competing = [(iou(box["xyxy"], det["xyxy"]), det) for det in above_score]
    distinct = [(overlap, det) for overlap, det in competing if det["classId"] != box["classId"] and overlap >= .50]
    near = [(overlap, det) for overlap, det in competing if det["classId"] == box["classId"] and overlap >= .10]
    low_confidence = [(iou(box["xyxy"], det["xyxy"]), det) for det in predictions
                      if det["classId"] == box["classId"] and det["score"] < OPERATING_SCORE]
    if distinct:
        kind, observed = "wrong-class-overlap", distinct
    elif near:
        kind, observed = "localization-or-competing-box", near
    elif any(overlap >= .50 for overlap, _ in low_confidence):
        kind, observed = "below-operating-score", low_confidence
    else:
        return {"reason": "no-overlapping-prediction"}
    overlap, detection = max(observed, key=lambda pair: (pair[0], pair[1]["score"]))
    return {"reason": kind, "prediction": detection, "iou": overlap}


def error_breakdown(rows, predictions, matched, false_positives):
    dimensions = {"lighting": {}, "background": {}, "occlusion": {}}
    examples = []
    chosen = set()
    for row in sorted(rows, key=lambda item: item["id"]):
        image_id = row["id"]
        conditions = row.get("conditions", {})
        image_groups = {name: conditions.get(name, "unavailable") for name in ("lighting", "background")}
        for name, group in image_groups.items():
            bucket = dimensions[name].setdefault(group, {"images": 0, "objects": 0, "matched": 0, "falsePositives": 0})
            bucket["images"] += 1
            bucket["falsePositives"] += len(false_positives.get(image_id, ()))
        for index, box in enumerate(row["boxes"]):
            groups = {**image_groups, "occlusion": occlusion_band(box)}
            is_matched = (image_id, index) in matched
            for name, group in groups.items():
                bucket = dimensions[name].setdefault(group, {"objects": 0, "matched": 0})
                bucket["objects"] += 1
                bucket["matched"] += is_matched
                key = (name, group)
                if not is_matched and key not in chosen:
                    chosen.add(key)
                    examples.append({"dimension": name, "stratum": group, "imageId": image_id,
                                     "scene": row["group"], "conditions": conditions, "reference": box,
                                     **describe_miss(box, predictions[image_id])})
    for strata in dimensions.values():
        for bucket in strata.values():
            bucket["missed"] = bucket["objects"] - bucket["matched"]
            bucket["recall"] = ratio(bucket["matched"], bucket["objects"])
    negatives = sorted(((image_id, det) for image_id, detections in false_positives.items() for det in detections),
                       key=lambda pair: (-pair[1]["score"], pair[0]))[:5]
    return {"strata": dimensions, "representativeMisses": examples,
            "highConfidenceFalsePositives": [{"imageId": image_id, "prediction": det} for image_id, det in negatives]}
