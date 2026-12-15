# Export COCO and YOLO annotations from camera captures

Use Python 3.10 or later to turn a completed calibrated glTF or BIM camera
dataset into display images and visible-instance annotations. The exporter
uses the recorded EXRs and label manifest, so it runs offline on a CPU.

```powershell
python -B tools/export_sensor_annotations.py `
    --dataset out/assembly-camera --output out/assembly-annotations
```

`--dataset` accepts the recording directory or its `dataset.json`. Choose a
new output directory. The exporter validates the frame grid, channel types,
and exact instance-to-class assignments before publishing the export.
`export.json` is the completion record.
The glTF exporter also compares the label and dataset source receipts. The
BIM v1 route checks the recorded `SemanticID` and `InstanceID` pairs.

| Output | Contents |
| --- | --- |
| `images/{train,val,test}/` | Shared sRGB PNGs at the original capture dimensions |
| `annotations/instances_{train,val,test}.json` | COCO images, categories, and visible instance masks for each split |
| `labels/{train,val,test}/` | YOLO detection rows beside the matching image names |
| `dataset.yaml` | Relocatable YOLO image paths and class order |
| `class-map.json` | Exact source class IDs, names, COCO category IDs, and YOLO indices |

COCO image paths are relative to the export directory. COCO category IDs start
at 1 and YOLO class indices start at 0. Both use ascending source semantic ID
order, including classes with no visible examples. Each COCO category includes
`source_category_id`, and each annotation includes the source UINT32
`instance_id`. COCO masks use uncompressed column-major run-length encoding.
[COCO API](https://github.com/cocodataset/cocoapi/blob/master/PythonAPI/pycocotools/coco.py)

## Image and box coordinates

Each output PNG uses the original top-left pixel grid. The conversion clamps
each scene-linear RGB sample to `[0, 1]`, applies the sRGB transfer function,
and rounds to the nearest 8-bit channel value. The images carry an sRGB chunk.

COCO boxes contain `[x, y, width, height]` in pixel-edge coordinates. A visible
pixel at column `x`, row `y` covers `[x, x+1) × [y, y+1)`. A box encloses
exactly the bounds of its visible mask. COCO area is the number of visible
pixels. YOLO writes `class center_x center_y width height` with horizontal
values divided by image width and vertical values divided by image height.
[Ultralytics detection format](https://docs.ultralytics.com/datasets/detect/)

| Recorded case | Export |
| --- | --- |
| Partially occluded object | One visible mask and box across its remaining pixels, including disconnected regions and holes |
| Object clipped by an image edge | Box and mask ending at the visible image boundary |
| One visible pixel | Area 1 and a positive 1×1 pixel box |
| Fully hidden or unlabelled object | No annotation |
| Background-only frame | PNG and COCO image entry with an empty YOLO label file |

### Check a partially hidden part

![Original validation frame with a green foreground panel covering the middle of the left part](images/robotics/annotation-rgb.png)

This 127 × 95 PNG is `images/val/frame-00000000.png` from the
[Dataset Review replay](sensor-camera-datasets.md#monitor-a-capture-and-review-annotations)
at revision `93e667b0`. Open the replay's `visible-annotations` export on
sample `part:0` and toggle **Masks** and **Boxes**. The box for instance
`4027724801` spans 224 pixels, but only 104 belong to its visible mask.
The green panel covers the other 120.

| File in `visible-annotations` | First annotation for the left part |
| --- | --- |
| `annotations/instances_val.json` | COCO category 2, box `[32, 34, 16, 14]`, area 104 |
| `labels/val/frame-00000000.txt` | YOLO class 1, center `(40/127, 41/95)`, size `(16/127, 14/95)` |

## Preserve splits

The exporter reads an optional `splits` object in `dataset.json`, a `split`
field in frame metadata, or an external JSON file supplied with `--splits`.
An external file contains the split object directly. Indices are zero-based
sample indices from the recorded frame names.

```json
{
  "train": [0, 2],
  "validation": [1],
  "test": [3]
}
```

`validation` and `val` both publish to `val`. Assign each recorded frame once
when providing explicit splits. Matching assignments across sources are
accepted, and conflicting or missing assignments fail. A recording with no
split assignments exports to `train` in capture order. Unused splits stay
empty, so add a validation assignment before training if a trainer requires
one.

## Verify an export

The CPU regression covers the image grid, decoded masks and boxes, all three
splits, and mismatched receipts. With `pycocotools` and Ultralytics 8.2.2
available, add `--external-readers` to check the files with both readers.

```powershell
python -B tests/robotics/sensor_annotation_export_tests.py --external-readers
```
