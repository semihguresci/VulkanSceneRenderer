# Detector transfer on held-out T-LESS images

This experiment measures 2D detection of physical T-LESS parts 01, 07 and
09. It trains a compact detector on real images, renderer-generated images,
and an equal mixture of the two, then scores all three on the same real
holdout. The shared label is the original T-LESS object ID. Boxes use visible
pixels in top-left XYXY coordinates with exclusive right and bottom edges.

## Real data and split

T-LESS is distributed under CC BY 4.0. The preparation tool reads the BOP19
Primesense subset and the corresponding official CAD models at revision
`5fd309a04476a842d93abfb584fba9ee7caecdf1`. It saves original RGB observations,
the three selected models, and a `source.json` receipt with archive and
member fingerprints. The remote path reads selected ZIP members. If you
already have the archives, supply `--test-archive` and `--model-archive` to
verify and read complete local ZIPs. [T-LESS release and license](https://bop.felk.cvut.cz/datasets/) · [Pinned BOP archives](https://huggingface.co/datasets/bop-benchmark/tless/tree/5fd309a04476a842d93abfb584fba9ee7caecdf1)

| Split | RGB images | Whole acquisition scenes |
| --- | ---: | --- |
| Real training | 160 | 02, 05, 06, 07, 11, 19 |
| Real holdout | 120 | 08, 09, 12, 17, 18, 20 |
| Synthetic training | 192 | Four rendered layouts, paired occluder conditions, eight angles and three lighting/background profiles |

The real train and holdout use disjoint scenes from the published BOP19
Primesense subset. The counts, splits, taxonomy and training settings were
fixed before training. Each real split includes a negative scene. All
selected visible instances in a sampled image are annotated. The runner
rejects reused acquisition groups and held-out RGB files that also occur in
training, including byte-identical copies with different filenames.

Synthetic inputs use the same CAD shapes in scripted Vulkan sensor-camera
views. The exporter reads native UINT instance masks to derive the visible
boxes and converts scene-linear RGB to display RGB. Matching clear and
occluder views establish which foreground fixtures reduced object
visibility. The capture receipt records the CAD digests and RGB counts.

## Repeat the experiment

Use a Vulkan-capable renderer build including its compiled shaders. The
detector and its Python dependencies are optional tools. This run used
Python 3.13, Pillow 12.1.1, NumPy 2.4.3, and CPU PyTorch 2.9.1.

```powershell
python -m pip install Pillow==12.1.1 NumPy==2.4.3
python -m pip install torch==2.9.1 --index-url https://download.pytorch.org/whl/cpu
cmake --build out/build/windows-release --config Release --target VulkanSceneRenderer

$data = 'out/detector-transfer/tless'
$renderer = 'out/build/windows-release/VulkanSceneRenderer.exe'
python -B tools/prepare_tless_detector_inputs.py --output $data
python -B tools/render_tless_detector_inputs.py --models "$data/cad" `
  --classes "$data/real-train.json" --renderer $renderer --output "$data/synthetic" `
  --seed 465 --width 448 --height 336 --views 8 --validation
python -B tools/run_detector_transfer.py --real-train "$data/real-train.json" `
  --real-test "$data/real-test.json" --synthetic-train "$data/synthetic/synthetic-train.json" `
  --output "$data/evaluation" --seeds 17,29,43 --steps 500 --batch-size 8 --input-size 192 --threads 4
```

Training can also use local inputs supplied as version 1
`container.detector-transfer-dataset` manifests. Each manifest declares
`classes` as ID/name pairs and an `images` array. Image entries carry an
ID, an acquisition `group`, a relative `file` path, `width`, `height`, and
`boxes` with `classId` and `xyxy`. Use an empty box list for negative
images. Optional box `visibility` and image `conditions.lighting` and
`conditions.background` populate the error breakdown. The three manifests
must share a taxonomy, and every class must be present in each split.

## Training and scoring

Each seed starts all three conditions with the same scratch weights. Every
trial uses 500 AdamW updates, batches of eight images and 192 × 192 RGB
letterboxing. Combined batches draw four real and four synthetic images.
It measures replacing half the image draws with synthetic examples within
the same training budget. The report retains initialization hashes, the
architecture, optimizer settings, exposure counts and inference settings.

AP uses a 101-point precision envelope at class-specific visible-box IoU
thresholds from 0.50 to 0.95 in increments of 0.05. mAP averages the three
classes equally. Per-class operating precision and recall use score 0.25
and IoU 0.50. Test annotations stay outside the training and inference
inputs. Per-trial predictions, metrics and representative misses are written
beside `results.json` and `summary.json`.

The error report groups misses by image luminance, background contrast
outside visible annotated boxes, and the BOP visibility fraction of each
target. Luminance and contrast cutoffs come from real training images.
These are image statistics for diagnosing errors. Occlusion bands use
visible fractions below 0.50, from 0.50 to below 0.85, and at least 0.85.
Each band records its support and representative image IDs.

## Measured result

The nine trials ran on a Ryzen 9 3900X under Windows 11 with four CPU
threads per trial. The Vulkan renderer generated the synthetic inputs from
three CAD models and recorded 567 visible boxes. The holdout contained 436
boxes. The three seeds used identical initialization across conditions.
[Machine-readable results and per-class metrics](../tests/benchmarks/results/tless-detector-transfer-windows.json)

| Training inputs | mAP50 | mAP50–95 |
| --- | ---: | ---: |
| Real only | 2.58 ± 0.95 | 0.62 ± 0.26 |
| Synthetic only | 0.10 ± 0.09 | 0.02 ± 0.01 |
| Real plus synthetic | 2.74 ± 0.51 | 0.81 ± 0.29 |

Values are percentages, shown as mean ± sample standard deviation over the
three seeds. Combined training gained 0.15 AP50 points on average with a
smaller gain than the run-to-run spread. Synthetic-only scores were lowest.
Held-out accuracy stayed low across all three conditions. A separate
real-only in-sample check on seed 17 reached 99.34 AP50, indicating that the
detector fit its training images. The median visible box covered 5.84% of
a real training image, 1.68% of a synthetic image and 1.08% of a held-out
image.

| Training inputs | Part 01 P/R | Part 07 P/R | Part 09 P/R |
| --- | ---: | ---: | ---: |
| Real only | 24.44 / 0.95 | 0.00 / 0.00 | 22.22 / 1.67 |
| Synthetic only | 1.71 / 6.12 | 0.32 / 2.22 | 0.30 / 5.00 |
| Real plus synthetic | 13.85 / 1.37 | 0.00 / 0.00 | 24.44 / 5.00 |

The per-class values are mean operating precision and recall percentages.
The test set contains 316 boxes for part 01 and 60 each for parts 07 and
09. Repeating seed 17 produced byte-identical predictions and identical
losses and metrics in all three conditions. Re-evaluating the nine saved
prediction sets with COCOeval 2.0.11 on
the explicitly fixed IoU and recall grids agreed to floating-point rounding.
[COCO detection evaluation](https://cocodataset.org/#detection-eval)

| Representative errors, combined seed 17 | Missed / labelled boxes | Example |
| --- | ---: | --- |
| Lower image luminance | 46 / 51 | Scene 09, frame 000011 had a part 01 overlap below IoU 0.50 |
| Higher background contrast | 191 / 193 | Scene 09, frame 000118 had no overlapping part 01 prediction |
| Severe occlusion | 104 / 104 | Scene 09, frame 000217 had no overlapping part 01 prediction |

The strata overlap, and each miss can appear in more than one category.
The counts reflect the joint conditions in each selected scene.
