"""Prepare scene-disjoint real T-LESS detector inputs and their matching CAD."""

from __future__ import annotations

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
import io
import json
import math
from pathlib import Path
import statistics
import sys
import tempfile
from threading import Lock
import time
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen
import zipfile


REVISION = "5fd309a04476a842d93abfb584fba9ee7caecdf1"
DOWNLOAD_ROOT = f"https://huggingface.co/datasets/bop-benchmark/tless/resolve/{REVISION}"
PROJECT = "https://cmp.felk.cvut.cz/t-less/"
LICENSE = "https://creativecommons.org/licenses/by/4.0/"
CLASS_IDS = (1, 7, 9)
TRAIN_SCENES = (2, 5, 6, 7, 11, 19)
TEST_SCENES = (8, 9, 12, 17, 18, 20)
TRAIN_IMAGES = 160
TEST_IMAGES = 120
MAX_RANGE_BYTES = 16 * 1024 * 1024
MAX_MEMBER_BYTES = 16 * 1024 * 1024


@dataclass(frozen=True)
class ArchiveSpec:
    filename: str
    size: int
    sha256: str

    @property
    def url(self):
        return f"{DOWNLOAD_ROOT}/{self.filename}"


TEST_ARCHIVE = ArchiveSpec("tless_test_primesense_bop19.zip", 825_276_992,
                           "1a18f6bbfb5ac4ced8529f7a35225adfed88c0f62ef38067933e2b541ef1d00b")
CAD_ARCHIVE = ArchiveSpec("tless_models.zip", 33_468_762,
                          "6a29c59766b8d2af05e62e71739f0ca7243ad81bc3c7f9a24925504a8cb37928")


def require(condition, message):
    if not condition:
        raise ValueError(message)


class RemoteArchive:
    """Seekable read-only ZIP backed by bounded, checked HTTP ranges."""

    def __init__(self, spec):
        self.spec = spec
        self.offset = 0
        self.window = None
        self.received_bytes = 0
        self.counter_lock = Lock()

    def fetch(self, start, end):
        count = end - start
        require(0 <= start < end <= self.spec.size and count <= MAX_RANGE_BYTES,
                f"Invalid or oversized range for {self.spec.filename}: {start}..{end}")
        range_header = f"bytes={start}-{end - 1}"
        request = Request(self.spec.url + "?download=true", headers={"Range": range_header})
        for delay in (0, 0.25, 0.75):
            time.sleep(delay)
            try:
                with urlopen(request, timeout=30) as reply:
                    content_range = f"bytes {start}-{end - 1}/{self.spec.size}"
                    require(reply.status == 206 and reply.headers.get("Content-Range") == content_range,
                            f"Server did not return the exact partial response for {self.spec.filename} {range_header}")
                    data = reply.read(count + 1)
                    require(len(data) == count,
                            f"Short or oversized response for {self.spec.filename} {range_header}")
            except HTTPError as error:
                if error.code not in (429, 500, 502, 503, 504) or delay == 0.75:
                    raise
            except (URLError, TimeoutError):
                if delay == 0.75:
                    raise
            else:
                with self.counter_lock:
                    self.received_bytes += len(data)
                return data

    def seekable(self):
        return True

    def tell(self):
        return self.offset

    def seek(self, offset, whence=io.SEEK_SET):
        position = (0, self.offset, self.spec.size)[whence] + offset
        if position < 0:
            raise OSError("Negative ZIP offset")
        self.offset = position
        return position

    def read(self, length=-1):
        start = self.offset
        end = self.spec.size if length < 0 else min(start + length, self.spec.size)
        if start >= end:
            return b""
        self.offset = end
        if self.window is None:
            return self.fetch(start, end)
        offset, data = self.window
        require(offset <= start < end <= offset + len(data), "ZIP member read crossed its fetched byte range")
        return data[start - offset:end - offset]


class ZipSubset:
    def __init__(self, archive, remote):
        self.archive = archive
        self.remote = remote
        self.lock = Lock()
        infos = sorted(archive.infolist(), key=lambda entry: entry.header_offset)
        self.members = {entry.filename: entry for entry in infos}
        require(len(self.members) == len(infos), "ZIP archive contains repeated member paths")
        self.next_offset = {a.header_offset: b.header_offset for a, b in zip(infos, infos[1:])}
        if infos:
            # zipfile obtains this file position from the validated central directory footer.
            self.next_offset[infos[-1].header_offset] = archive.start_dir

    def read(self, name):
        require(name in self.members, f"Missing required ZIP member {name}")
        entry = self.members[name]
        require(not entry.is_dir() and entry.file_size <= MAX_MEMBER_BYTES, f"Invalid ZIP member size or type: {name}")
        if self.remote is None:
            return self.archive.read(entry)
        # Fetch one complete compressed member outside the lock, then let
        # zipfile check the local path, stream boundaries, decompression and CRC.
        start = entry.header_offset
        raw = self.remote.fetch(start, self.next_offset[start])
        with self.lock:
            self.remote.window = (start, raw)
            try:
                return self.archive.read(entry)
            finally:
                self.remote.window = None


@contextmanager
def open_subset(spec, local):
    if local is None:
        remote = RemoteArchive(spec)
        with zipfile.ZipFile(remote) as archive:
            yield ZipSubset(archive, remote)
        return
    with local.open("rb") as stream:
        require(local.stat().st_size == spec.size, f"{local} has unexpected size for {spec.filename}")
        digest = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
        require(digest.hexdigest() == spec.sha256, f"{local} does not match the published T-LESS archive SHA-256")
        stream.seek(0)
        with zipfile.ZipFile(stream) as archive:
            yield ZipSubset(archive, None)


def receipt(spec, subset):
    return {"file": spec.filename, "url": spec.url, "byteSize": spec.size, "sha256": spec.sha256,
            "sha256Verification": "published Git LFS pointer at pinned revision" if subset.remote else "computed locally",
            "downloadedBytes": subset.remote.received_bytes if subset.remote else 0}


def sample_scenes(archive, scenes, count):
    base, extra = divmod(count, len(scenes))
    for position, scene in enumerate(scenes):
        wanted = base + (position < extra)
        prefix = f"test_primesense/{scene:06d}/"
        paths = sorted(path for path in archive.members if path.startswith(prefix + "rgb/") and path.endswith(".png"))
        require(len(paths) >= wanted and wanted > 0, f"Insufficient RGB images in acquisition scene {scene}")
        for index in range(wanted):
            # A temporal midpoint in each disjoint equal-count bin.
            path = paths[(2 * index + 1) * len(paths) // (2 * wanted)]
            frame = int(Path(path).stem)
            yield scene, frame, path


def digest_bytes(data):
    return hashlib.sha256(data).hexdigest()


def load_annotations(archive, scene):
    prefix = f"test_primesense/{scene:06d}/"
    files = ("scene_gt.json", "scene_gt_info.json")
    paths = [prefix + filename for filename in files]
    raws = [archive.read(path) for path in paths]
    return [json.loads(data) for data in raws], {path: digest_bytes(data) for path, data in zip(paths, raws, strict=True)}


def bounds_for(ground_truth, visibility, width, height, image):
    all_bounds, selected = [], []
    for target, info in zip(ground_truth, visibility, strict=True):
        fraction = info["visib_fract"]
        require(type(fraction) in (float, int) and math.isfinite(fraction) and 0 <= fraction <= 1,
                f"Invalid BOP visibility for {image}")
        if not fraction:
            continue
        x, y, w, h = info["bbox_visib"]
        # BOP computes width and height as the differences between inclusive
        # extrema of visible mask pixels. Include the last pixel in our edges.
        require(all(type(value) is int for value in (x, y, w, h)) and
                0 <= x <= x + w < width and 0 <= y <= y + h < height,
                f"Invalid visible BOP bounding box for {image}: {(x, y, w, h)}")
        bounds = [x, y, x + w + 1, y + h + 1]
        all_bounds.append(bounds)
        if target["obj_id"] in CLASS_IDS:
            selected.append({"classId": target["obj_id"], "xyxy": bounds, "visibility": fraction})
    return sorted(selected, key=lambda box: (box["classId"], box["xyxy"])), all_bounds


def extract_image(item, archive, annotations, root):
    from PIL import Image, ImageDraw, ImageOps, ImageStat

    scene, frame, member = item
    gt, info = annotations[scene]
    data = archive.read(member)
    with Image.open(io.BytesIO(data)) as source:
        require(source.format == "PNG", f"Expected an original Primesense PNG at {member}")
        width, height = source.size
        boxes, foreground = bounds_for(gt[str(frame)], info[str(frame)], width, height, member)
        luminance = ImageOps.grayscale(source.convert("RGB"))
        brightness = ImageStat.Stat(luminance).mean[0]
        background_mask = Image.new("L", source.size, 255)
        draw = ImageDraw.Draw(background_mask)
        for x0, y0, x1, y1 in foreground:
            draw.rectangle((x0, y0, x1 - 1, y1 - 1), fill=0)
        contrast = ImageStat.Stat(luminance, mask=background_mask).stddev[0] if background_mask.getbbox() else None
    relative = Path("images") / f"scene-{scene:06d}" / f"{frame:06d}.png"
    destination = root / relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(data)
    row = {"id": f"tless-p-{scene:06d}-{frame:06d}", "file": relative.as_posix(),
           "group": f"tless-primesense-scene-{scene:06d}", "width": width, "height": height, "boxes": boxes}
    return row, {"archiveMember": member, "sha256": digest_bytes(data), "meanLuminance8Bit": brightness,
                 "backgroundLuminanceStdDev8Bit": contrast}


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8", newline="\n")


def publish_split(path, pairs, luminance_cutoff, contrast_cutoff):
    classes = [{"id": class_id, "name": f"T-LESS {class_id:02d}"} for class_id in CLASS_IDS]
    images, source_rows = [], {}
    coverage, boxes = Counter(), Counter()
    for row, source in pairs:
        contrast = source["backgroundLuminanceStdDev8Bit"]
        row["conditions"] = {
            "lighting": "lower-luminance" if source["meanLuminance8Bit"] <= luminance_cutoff else "higher-luminance",
            "background": ("no-visible-background" if contrast is None else
                           "lower-contrast" if contrast <= contrast_cutoff else "higher-contrast"),
        }
        coverage.update({box["classId"] for box in row["boxes"]})
        boxes.update(box["classId"] for box in row["boxes"])
        images.append(row)
        source_rows[row["id"]] = source
    require(all(coverage[class_id] >= 30 for class_id in CLASS_IDS), f"Insufficient fixed-split class coverage: {coverage}")
    write_json(path, {"schema": "container.detector-transfer-dataset", "version": 1, "classes": classes, "images": images})
    return {"images": len(images), "imagesByClass": dict(coverage), "boxesByClass": dict(boxes),
            "negativeImages": sum(not row["boxes"] for row in images), "imageSourceEntries": source_rows}


def publish_models(root, models):
    directory = root / "cad"
    directory.mkdir()
    info_path = "models_cad/models_info.json"
    raw_info = models.read(info_path)
    info = json.loads(raw_info)
    source = {"modelsInfo": {"archiveMember": info_path, "sha256": digest_bytes(raw_info)}, "selectedPly": {}}
    for class_id in CLASS_IDS:
        filename = f"obj_{class_id:06d}.ply"
        member = f"models_cad/{filename}"
        data = models.read(member)
        require(data.startswith((b"ply\n", b"ply\r\n")), f"Expected original CAD PLY at {member}")
        (directory / filename).write_bytes(data)
        source["selectedPly"][str(class_id)] = {"archiveMember": member, "sha256": digest_bytes(data),
                                              "byteSize": len(data)}
    write_json(directory / "models_info.json", {str(class_id): info[str(class_id)] for class_id in CLASS_IDS})
    return source


def prepare(root, test, models, workers):
    annotations, annotation_hashes = {}, {}
    scenes = (*TRAIN_SCENES, *TEST_SCENES)
    require(len(set(scenes)) == len(scenes), "Train/test acquisition scenes overlap")
    with ThreadPoolExecutor(max_workers=workers) as pool:
        for scene, (data, hashes) in zip(scenes, pool.map(lambda scene: load_annotations(test, scene), scenes), strict=True):
            annotations[scene] = data
            annotation_hashes.update(hashes)
        train_items = tuple(sample_scenes(test, TRAIN_SCENES, TRAIN_IMAGES))
        test_items = tuple(sample_scenes(test, TEST_SCENES, TEST_IMAGES))
        print(f"Reading {len(train_items)} train and {len(test_items)} test RGB entries from 12 real scenes", flush=True)
        def extract(item):
            return extract_image(item, test, annotations, root)
        train_rows = list(pool.map(extract, train_items))
        test_rows = list(pool.map(extract, test_items))

    luminance = statistics.median(source["meanLuminance8Bit"] for _, source in train_rows)
    contrast = statistics.median(source["backgroundLuminanceStdDev8Bit"] for _, source in train_rows
                                 if source["backgroundLuminanceStdDev8Bit"] is not None)
    train = publish_split(root / "real-train.json", train_rows, luminance, contrast)
    heldout = publish_split(root / "real-test.json", test_rows, luminance, contrast)
    cad = publish_models(root, models)
    provenance = {
        "schema": "container.tless-detector-inputs", "version": 1, "dataset": "T-LESS", "project": PROJECT,
        "citation": "Hodaň et al., T-LESS: An RGB-D Dataset for 6D Pose Estimation of Texture-less Objects, WACV 2017",
        "license": {"name": "CC BY 4.0", "url": LICENSE}, "archiveRevision": REVISION,
        "archives": [receipt(TEST_ARCHIVE, test), receipt(CAD_ARCHIVE, models)],
        "annotationEntriesSha256": annotation_hashes, "cad": {"vertexUnits": "millimetres", **cad},
        "splitSelection": {
            "trainSceneIds": list(TRAIN_SCENES), "testSceneIds": list(TEST_SCENES), "classIds": list(CLASS_IDS),
            "description": "Complete acquisition scene groups are assigned to one split. RGB entries are selected at "
                           "temporal midpoints of equal-count bins per scene. Each split includes one negative scene.",
            "visibility": "BOP scene_gt_info visib_fract. All positive-visibility selected objects are included.",
            "bbox": "BOP bbox_visib stores inclusive extrema as x,y,maxX-x,maxY-y. The exported pixel edges are "
                    "x,y,x+w+1,y+h+1, with exclusive maxima.",
            "bboxSource": "https://github.com/thodan/bop_toolkit/blob/master/scripts/calc_gt_info.py",
        },
        "conditions": {
            "lighting": "Mean 8-bit RGB image luminance after Pillow grayscale conversion; bins split at real-train median.",
            "lightingCutoff": luminance,
            "background": "Standard deviation of 8-bit luminance outside all visible ground-truth bounding boxes, "
                          "including unselected object IDs; bins split at real-train median.",
            "backgroundCutoff": contrast,
        },
        "train": train, "test": heldout,
    }
    write_json(root / "source.json", provenance)
    return provenance


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path, help="New directory for detector manifests, original RGB and CAD")
    parser.add_argument("--test-archive", type=Path, help="Use a complete local pinned BOP19 ZIP instead of partial HTTPS reads")
    parser.add_argument("--model-archive", type=Path, help="Use a complete local pinned models ZIP instead of partial HTTPS reads")
    parser.add_argument("--workers", type=int, default=8, choices=range(1, 17), help="Concurrent compressed member reads")
    args = parser.parse_args(argv)
    try:
        import PIL  # Optional for this data preparation step only.
    except ImportError:
        parser.exit(1, "Install Pillow in the Python environment used for dataset preparation.\n")
    try:
        output = args.output.resolve()
        require(not output.exists(), f"Output directory already exists: {output}")
        output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="tless-preparation-", dir=output.parent) as temp:
            stage = Path(temp) / "dataset"
            stage.mkdir()
            with open_subset(TEST_ARCHIVE, args.test_archive) as test, open_subset(CAD_ARCHIVE, args.model_archive) as models:
                provenance = prepare(stage, test, models, args.workers)
            require(not output.exists(), f"Output directory already exists: {output}")
            stage.rename(output)
    except (OSError, ValueError, zipfile.BadZipFile) as error:
        parser.exit(1, f"T-LESS input preparation failed: {error}\n")
    print(json.dumps({"directory": str(output), "trainImages": provenance["train"]["images"],
                      "testImages": provenance["test"]["images"], "source": str(output / "source.json")}), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
