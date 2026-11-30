"""Export COCO instance masks and YOLO detection labels from recorded camera frames."""

import argparse
from array import array
import json
import math
import os
from pathlib import Path
import struct
import sys
import tempfile
import zlib

from sensor_annotation_formats import category_mapping, frame_annotations
from sensor_annotation_source import load_recorded_dataset


SPLITS = ("train", "val", "test")


def write_json(path, document):
    with path.open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(document, stream, ensure_ascii=False, indent=2, allow_nan=False)
        stream.write("\n")


def write_png_chunk(stream, kind, payload):
    stream.write(struct.pack(">I", len(payload)))
    stream.write(kind)
    stream.write(payload)
    stream.write(struct.pack(">I", zlib.crc32(payload, zlib.crc32(kind))))


def display_byte(linear):
    if not math.isfinite(linear):
        raise ValueError("nonfinite RGB sample")
    linear = min(1.0, max(0.0, linear))
    srgb = 12.92 * linear if linear <= 0.0031308 else 1.055 * linear ** (1.0 / 2.4) - 0.055
    return int(srgb * 255.0 + 0.5)


def write_display_image(path, frame, rows):
    """Write a top-left sRGB PNG and retain one exact row-major UINT plane."""
    instances = array("I")
    with path.open("xb") as stream:
        stream.write(b"\x89PNG\r\n\x1a\n")
        write_png_chunk(stream, b"IHDR", struct.pack(">IIBBBBB", frame.width, frame.height, 8, 2, 0, 0, 0))
        write_png_chunk(stream, b"sRGB", b"\x00")
        encoder = zlib.compressobj()
        row_count = 0
        for row_count, (red, green, blue, instance_ids) in enumerate(rows, start=1):
            if any(len(channel) != frame.width for channel in (red, green, blue, instance_ids)):
                raise ValueError(f"frame {frame.index}: raster row {row_count - 1} disagrees with the image width")
            try:
                # A leading zero selects the PNG filter method for this row.
                row = b"\0" + bytes(display_byte(value) for pixel in zip(red, green, blue, strict=True) for value in pixel)
            except ValueError as error:
                raise ValueError(f"frame {frame.index}, row {row_count - 1}: {error}") from error
            instances.extend(instance_ids)
            if encoded := encoder.compress(row):
                write_png_chunk(stream, b"IDAT", encoded)
        if row_count != frame.height:
            raise ValueError(f"frame {frame.index}: raster row count disagrees with the image height")
        write_png_chunk(stream, b"IDAT", encoder.flush())
        write_png_chunk(stream, b"IEND", b"")
    return instances


def image_record(frame):
    return {"id": frame.index + 1, "file_name": f"images/{frame.split}/frame-{frame.index:08d}.png",
            "width": frame.width, "height": frame.height, "sample_index": frame.index}


def write_coco_split(staging, source, split, categories, coco_categories, first_annotation_id):
    (staging / "images" / split).mkdir(parents=True)
    (staging / "labels" / split).mkdir(parents=True)
    frames = [frame for frame in source.frames if frame.split == split]
    annotation_path = f"annotations/instances_{split}.json"
    next_annotation_id = first_annotation_id
    with (staging / annotation_path).open("x", encoding="utf-8", newline="\n") as stream:
        fields = {"info": {"description": "Visible instances from Container camera captures"}, "licenses": [],
                  "images": [image_record(frame) for frame in frames], "categories": coco_categories}
        stream.write("{\n")
        for name, value in fields.items():
            stream.write(f'  "{name}": ')
            json.dump(value, stream, ensure_ascii=False, allow_nan=False)
            stream.write(",\n")
        stream.write('  "annotations": [')

        separator = "\n"
        for frame in frames:
            image = image_record(frame)
            instances = write_display_image(staging / image["file_name"], frame, source.read_rows(frame))
            annotations, yolo = frame_annotations(instances, frame.width, frame.height, source.instance_classes,
                                                  categories, image["id"], next_annotation_id)
            next_annotation_id += len(annotations)
            for annotation in annotations:
                stream.write(separator + "    ")
                json.dump(annotation, stream, ensure_ascii=False, allow_nan=False, separators=(",", ":"))
                separator = ",\n"
            labels = staging / "labels" / split / f"frame-{frame.index:08d}.txt"
            labels.write_text(yolo, encoding="utf-8", newline="\n")
        stream.write("\n  ]\n}\n")
    return {"frameCount": len(frames), "annotationCount": next_annotation_id - first_annotation_id,
            "coco": annotation_path}


def write_export(staging, source):
    categories = category_mapping(source.class_names)
    class_map = [
        {"sourceClassId": source_id, "name": category.name, "cocoCategoryId": category.coco_id,
         "yoloClassIndex": category.yolo_index}
        for source_id, category in categories.items()
    ]
    coco_categories = [
        {"id": entry["cocoCategoryId"], "name": entry["name"], "supercategory": "object",
         "source_category_id": entry["sourceClassId"]}
        for entry in class_map
    ]
    (staging / "annotations").mkdir()
    splits = {}
    next_annotation_id = 1
    for split in SPLITS:
        receipt = write_coco_split(staging, source, split, categories, coco_categories, next_annotation_id)
        splits[split] = receipt
        next_annotation_id += receipt["annotationCount"]

    # JSON syntax is a YAML subset. Omitting an absolute root keeps the YOLO
    # descriptor and its adjacent image/label directories relocatable.
    yolo_config = {"train": "images/train", "val": "images/val",
                   "names": [entry["name"] for entry in class_map]}
    if splits["test"]["frameCount"]:
        yolo_config["test"] = "images/test"
    write_json(staging / "dataset.yaml", yolo_config)
    write_json(staging / "class-map.json", class_map)
    write_json(staging / "export.json", {
        "schema": "container.sensor-annotation-export", "version": 1, "sourceKind": source.source_kind,
        "frameCount": len(source.frames), "annotationCount": next_annotation_id - 1,
        "imageOrigin": "top-left", "imageColorSpace": "sRGB", "classMap": "class-map.json",
        "yoloDataset": "dataset.yaml", "splits": splits,
    })
    return next_annotation_id - 1


def export_annotations(dataset, output, splits=None):
    output = Path(output).absolute()
    target = output.parent.resolve() / output.name
    if os.path.lexists(target):
        raise ValueError(f"output directory already exists: {target}")
    source = load_recorded_dataset(Path(dataset), None if splits is None else Path(splits))
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".sensor-annotations-", dir=target.parent) as work:
        staging = Path(work)
        annotation_count = write_export(staging, source)
        # Reserve the destination exclusively after verifying every source
        # frame. Move the completion record last so a failed publication
        # cannot look like a finished export.
        target.mkdir()
        for entry in sorted(staging.iterdir()):
            if entry.name != "export.json":
                entry.rename(target / entry.name)
        (staging / "export.json").rename(target / "export.json")
    return len(source.frames), annotation_count


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", required=True, type=Path, help="recorded sensor-camera directory or dataset.json")
    parser.add_argument("--output", required=True, type=Path, help="new directory for PNGs and annotations")
    parser.add_argument("--splits", type=Path, help="optional JSON mapping of split names to sample indices")
    args = parser.parse_args(argv)
    try:
        frames, annotations = export_annotations(args.dataset, args.output, args.splits)
    except (OSError, ValueError) as error:
        print(f"Sensor annotation export failed: {error}", file=sys.stderr)
        return 1
    print(f"Exported {frames} images and {annotations} visible instances to {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
