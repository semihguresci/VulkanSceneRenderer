"""Train three equal-budget detector conditions and score one held-out real split."""

import argparse
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
import platform
from statistics import mean, stdev
import sys

from bim_robotics_benchmark_memory import host_identity
from detector_transfer_metrics import IOU_THRESHOLDS, MAX_DETECTIONS, OPERATING_SCORE, score


DATASET_SCHEMA = "container.detector-transfer-dataset"
RESULT_SCHEMA = "container.detector-transfer-result"
CONDITIONS = {"real-only": ("realTrain",), "synthetic-only": ("syntheticTrain",),
              "real-plus-synthetic": ("realTrain", "syntheticTrain")}


def sha256(path):
    value = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def number(value):
    return type(value) in (int, float) and math.isfinite(value)


def positive_int(value):
    return type(value) is int and value > 0


def read_box(row, class_ids, width, height, context):
    if not isinstance(row, dict) or type(row.get("classId")) is not int or row["classId"] not in class_ids:
        raise ValueError(f"{context} has an unknown class ID")
    box = row.get("xyxy")
    if not isinstance(box, list) or len(box) != 4 or not all(map(number, box)):
        raise ValueError(f"{context} requires a finite four-coordinate xyxy box")
    x0, y0, x1, y1 = box
    if not (0 <= x0 < x1 <= width and 0 <= y0 < y1 <= height):
        raise ValueError(f"{context} has a box outside its image or with no area")
    if "visibility" in row and (not number(row["visibility"]) or not 0 <= row["visibility"] <= 1):
        raise ValueError(f"{context} has a visibility fraction outside [0, 1]")
    return row


def read_image_path(parent, value, context):
    if not isinstance(value, str) or not value:
        raise ValueError(f"{context} needs a relative file path")
    relative = Path(value)
    image = (parent / relative).resolve()
    if relative.is_absolute() or not image.is_relative_to(parent) or not image.is_file():
        raise ValueError(f"{context} must refer to an image inside its manifest directory")
    return image


def read_dataset(path):
    payload = json.loads(path.read_bytes())
    if not isinstance(payload, dict) or payload.get("schema") != DATASET_SCHEMA or type(payload.get("version")) is not int or payload["version"] != 1:
        raise ValueError(f"{path} is not a version 1 detector-transfer dataset")
    classes = payload.get("classes")
    if not isinstance(classes, list) or not classes:
        raise ValueError(f"{path} needs a nonempty class taxonomy")
    class_ids = set()
    for row in classes:
        if (not isinstance(row, dict) or not positive_int(row.get("id")) or row["id"] in class_ids
                or not isinstance(row.get("name"), str) or not row["name"].strip()):
            raise ValueError(f"{path} has an invalid or repeated class")
        class_ids.add(row["id"])
    classes = sorted(({"id": row["id"], "name": row["name"]} for row in classes), key=lambda row: row["id"])
    records = payload.get("images")
    if not isinstance(records, list) or not records:
        raise ValueError(f"{path} needs at least one image")

    rows = []
    seen = set()
    image_hashes = {}
    groups = Counter()
    boxes_per_class = Counter()
    images_per_class = Counter()
    for record in records:
        if not isinstance(record, dict):
            raise ValueError(f"{path} has an invalid image record")
        image_id = record.get("id")
        if not isinstance(image_id, str) or not image_id.strip() or image_id in seen:
            raise ValueError(f"{path} has an invalid or repeated image ID")
        seen.add(image_id)
        context = f"{path}, image {image_id}"
        group, width, height = (record.get(field) for field in ("group", "width", "height"))
        if not isinstance(group, str) or not group.strip() or not (positive_int(width) and positive_int(height)):
            raise ValueError(f"{context} requires an acquisition group and positive image dimensions")
        image_path = read_image_path(path.parent, record.get("file"), context)
        image_hashes[image_id] = sha256(image_path)
        boxes = record.get("boxes")
        if not isinstance(boxes, list):
            raise ValueError(f"{context} needs a box list")
        boxes = [read_box(box, class_ids, width, height, context) for box in boxes]
        conditions = record.get("conditions", {})
        if not isinstance(conditions, dict) or any(not isinstance(conditions.get(key, ""), str)
                                                   for key in ("lighting", "background")):
            raise ValueError(f"{context} needs text lighting and background strata")
        groups[group] += 1
        boxes_per_class.update(box["classId"] for box in boxes)
        images_per_class.update({box["classId"] for box in boxes})
        rows.append({**record, "boxes": boxes, "conditions": conditions, "imagePath": image_path})
    if class_ids != boxes_per_class.keys():
        raise ValueError(f"{path} has no examples for classes {sorted(class_ids - boxes_per_class.keys())}")
    rows.sort(key=lambda row: row["id"])
    bound_images = hashlib.sha256()
    for image_id, digest in sorted(image_hashes.items()):
        bound_images.update(json.dumps([image_id, digest], separators=(",", ":")).encode("utf-8") + b"\n")
    metadata = {"manifestSha256": sha256(path), "imageContentSha256": bound_images.hexdigest(),
                "images": len(rows), "uniqueImages": len(set(image_hashes.values())),
                "negativeImages": sum(not row["boxes"] for row in rows), "groups": dict(sorted(groups.items())),
                "boxesPerClass": dict(sorted(boxes_per_class.items())), "imagesPerClass": dict(sorted(images_per_class.items()))}
    if "source" in payload:
        metadata["source"] = payload["source"]
    if "provenance" in payload:
        metadata["provenance"] = payload["provenance"]
    return classes, rows, metadata, set(image_hashes.values())


def read_inputs(args):
    paths = {"realTrain": args.real_train, "realTest": args.real_test, "syntheticTrain": args.synthetic_train}
    classes = None
    splits, metadata, hashes = {}, {}, {}
    for name, path in paths.items():
        taxonomy, splits[name], metadata[name], hashes[name] = read_dataset(path.resolve())
        if classes is not None and classes != taxonomy:
            raise ValueError(f"{path} class IDs and names differ from the real training taxonomy")
        classes = taxonomy
    overlap = metadata["realTrain"]["groups"].keys() & metadata["realTest"]["groups"].keys()
    if overlap:
        raise ValueError(f"real train and holdout acquisition groups overlap: {sorted(overlap)}")
    if hashes["realTest"] & (hashes["realTrain"] | hashes["syntheticTrain"]):
        raise ValueError("a held-out real image is also present in a training split")
    return classes, splits, metadata


def validate_predictions(predictions, test, class_ids):
    if predictions.keys() != {row["id"] for row in test}:
        raise ValueError("inference did not return exactly the fixed test image IDs")
    for row in test:
        for prediction in predictions[row["id"]]:
            read_box(prediction, class_ids, row["width"], row["height"], f"prediction on {row['id']}")
            confidence = prediction.get("score")
            if not number(confidence) or not 0 <= confidence <= 1:
                raise ValueError(f"prediction on {row['id']} needs a score in [0, 1]")


def distribution(values):
    return {"mean": mean(values), "sampleStdDev": stdev(values) if len(values) > 1 else None,
            "bySeed": values}


def summarize(trials, classes):
    combined = {}
    for name, runs in trials.items():
        per_class = {}
        for category in classes:
            class_id = str(category["id"])
            data = [run["metrics"]["perClass"][class_id] for run in runs]
            per_class[class_id] = {"name": category["name"], "support": data[0]["support"],
                                   **{field: distribution([row[field] for row in data])
                                      for field in ("precision", "recall", "ap50", "ap50To95")}}
        combined[name] = {"mAP50": distribution([run["metrics"]["mAP50"] for run in runs]),
                          "mAP50To95": distribution([run["metrics"]["mAP50To95"] for run in runs]),
                          "perClass": per_class,
                          "trainingSeconds": distribution([run["training"]["trainingSeconds"] for run in runs]),
                          "representativeSeed": runs[0]["seed"], "errorBreakdown": runs[0]["metrics"]["errors"]}
    return combined


def parse_seeds(value):
    try:
        result = [int(token) for token in value.split(",")]
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected a comma-separated seed list") from error
    if not result or len(set(result)) != len(result) or not all(0 <= seed < 2**32 for seed in result):
        raise argparse.ArgumentTypeError("use distinct unsigned 32-bit seeds")
    return result


def run(args):
    from detector_transfer_model import train_and_predict

    classes, splits, metadata = read_inputs(args)
    class_ids = [category["id"] for category in classes]
    test = splits["realTest"]
    inputs = [{field: row[field] for field in ("id", "imagePath", "width", "height")} for row in test]
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    trials = {name: [] for name in CONDITIONS}
    initialization = {}
    for seed in args.seeds:
        for name, pools in CONDITIONS.items():
            print(f"Training {name}, seed {seed}, {args.steps} updates", flush=True)
            predictions, training = train_and_predict([splits[pool] for pool in pools], inputs, class_ids,
                                                      seed=seed, steps=args.steps, batch_size=args.batch_size,
                                                      input_size=args.input_size, device="cpu", threads=args.threads)
            expected = initialization.setdefault(seed, training["initializationSha256"])
            if training["initializationSha256"] != expected:
                raise RuntimeError(f"training conditions used different initialization for seed {seed}")
            validate_predictions(predictions, test, class_ids)
            metrics = score(test, predictions, classes)
            identifier = f"{name}-{seed}"
            write_json(output / f"{identifier}-predictions.json", predictions)
            trial = {"seed": seed, "condition": name, "pools": pools, "training": training, "metrics": metrics}
            write_json(output / f"{identifier}.json", trial)
            trials[name].append(trial)
            print(f"{name} seed {seed}: AP50 {metrics['mAP50']:.4f}, AP50–95 {metrics['mAP50To95']:.4f}", flush=True)

    protocol = {"seeds": args.seeds, "gradientUpdates": args.steps, "batchSize": args.batch_size,
                "inputSize": args.input_size, "threads": args.threads, "device": "cpu",
                "initializationSha256": initialization, "conditions": CONDITIONS,
                "iouThresholds": IOU_THRESHOLDS, "precisionRecallScoreThreshold": OPERATING_SCORE,
                "maxDetectionsPerImage": MAX_DETECTIONS,
                "averagePrecision": "101-point interpolated precision, exact-class greedy visible-box IoU matching",
                "testSplit": "one fixed real manifest with disjoint acquisition groups and image SHA-256 from training"}
    first = trials["real-only"][0]["training"]
    summary = {"schema": RESULT_SCHEMA, "version": 1, "classes": classes, "datasets": metadata,
               "host": host_identity(), "pythonVersion": platform.python_version(), "torchVersion": first["torchVersion"],
               "protocol": protocol, "model": first["model"], "preprocess": first["preprocess"],
               "trainingPolicy": {key: value for key, value in first["training"].items()
                                  if key not in ("pools", "imagesPerPoolPerStep", "centerCollisionsSkipped")},
               "inference": first["inference"], "metrics": summarize(trials, classes)}
    write_json(output / "results.json", {**summary, "command": sys.argv,
                                          "trialFiles": [f"{name}-{seed}.json" for name in CONDITIONS for seed in args.seeds]})
    write_json(output / "summary.json", summary)
    print(f"Detector transfer results written to {output}", flush=True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--real-train", type=Path, required=True)
    parser.add_argument("--real-test", type=Path, required=True)
    parser.add_argument("--synthetic-train", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="fresh experiment output directory")
    parser.add_argument("--seeds", type=parse_seeds, default=[17, 29, 43])
    parser.add_argument("--steps", type=int, default=500)
    parser.add_argument("--batch-size", type=int, default=8)
    parser.add_argument("--input-size", type=int, default=192)
    parser.add_argument("--threads", type=int, default=4)
    args = parser.parse_args(argv)
    if (args.steps < 1 or args.batch_size < 2 or args.batch_size % 2 or args.threads < 1
            or not 64 <= args.input_size <= 512 or args.input_size % 16):
        parser.error("use positive steps and threads, an even batch size, and an input size divisible by 16 in [64, 512]")
    try:
        run(args)
    except (OSError, ValueError, RuntimeError) as error:
        print(f"Detector transfer benchmark: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
