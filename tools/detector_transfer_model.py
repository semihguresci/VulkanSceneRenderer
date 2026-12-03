"""Fixed scratch-trained CPU detector for the dataset transfer benchmark."""

from dataclasses import dataclass
from functools import lru_cache
import hashlib
import math
import random
import time

import numpy as np
from PIL import Image


STRIDE = 8
PADDING = 114
SCORE_FLOOR = 0.001
NMS_IOU = 0.55
CANDIDATE_LIMIT = 300
DETECTION_LIMIT = 100
INITIAL_CENTER_PROBABILITY = 0.01
INITIAL_BOX_SIZE = 32
LEARNING_RATE = 0.002
MIN_LEARNING_RATE = 0.0002
WEIGHT_DECAY = 0.0001
BOX_BETA = 1 / 9


@dataclass(frozen=True)
class ImageTransform:
    width: int
    height: int
    left: int
    top: int
    scale_x: float
    scale_y: float

    def to_input(self, box):
        x1, y1, x2, y2 = box
        return (x1 * self.scale_x + self.left, y1 * self.scale_y + self.top,
                x2 * self.scale_x + self.left, y2 * self.scale_y + self.top)

    def to_image(self, boxes):
        boxes[:, (0, 2)] = ((boxes[:, (0, 2)] - self.left) / self.scale_x).clip(0, self.width)
        boxes[:, (1, 3)] = ((boxes[:, (1, 3)] - self.top) / self.scale_y).clip(0, self.height)


@lru_cache(maxsize=256)
def _letterbox(path, width, height, input_size):
    with Image.open(path) as source:
        if source.size != (width, height):
            raise ValueError(f"Image dimensions differ from the manifest for {path.name}")
        scale = input_size / max(width, height)
        resized_width = max(1, round(width * scale))
        resized_height = max(1, round(height * scale))
        resized = source.convert("RGB").resize((resized_width, resized_height), Image.Resampling.BILINEAR)
    left, top = (input_size - resized_width) // 2, (input_size - resized_height) // 2
    pixels = np.full((input_size, input_size, 3), PADDING, dtype=np.uint8)
    pixels[top:top + resized_height, left:left + resized_width] = np.asarray(resized)
    return pixels, ImageTransform(width, height, left, top, resized_width / width, resized_height / height)


def _images(torch, rows, input_size):
    samples = [_letterbox(row["imagePath"], row["width"], row["height"], input_size) for row in rows]
    pixels = torch.from_numpy(np.stack([sample[0] for sample in samples])).permute(0, 3, 1, 2)
    return pixels.to(torch.float32).mul_(2 / 255).sub_(1), [sample[1] for sample in samples]


def _model(torch, class_count):
    nn = torch.nn

    def block(inputs, outputs, stride=1):
        return nn.Sequential(nn.Conv2d(inputs, outputs, 3, stride=stride, padding=1, bias=False),
                             nn.BatchNorm2d(outputs), nn.ReLU(inplace=True))

    class Detector(nn.Module):
        def __init__(self):
            super().__init__()
            self.stem = nn.Sequential(block(3, 16, 2), block(16, 24, 2))
            self.spatial = nn.Sequential(block(24, 32, 2), block(32, 32))
            self.context = nn.Sequential(block(32, 48, 2), block(48, 48), nn.Conv2d(48, 32, 1))
            self.fuse = block(32, 32)
            self.center = nn.Conv2d(32, class_count, 1)
            self.box = nn.Conv2d(32, 4, 1)
            with torch.no_grad():
                self.center.bias.fill_(math.log(INITIAL_CENTER_PROBABILITY / (1 - INITIAL_CENTER_PROBABILITY)))
                self.box.bias[:2].fill_(0.5)
                self.box.bias[2:].fill_(math.log(INITIAL_BOX_SIZE / STRIDE))

        def forward(self, image):
            spatial = self.spatial(self.stem(image))
            context = nn.functional.interpolate(self.context(spatial), scale_factor=2, mode="nearest")
            features = self.fuse(spatial + context)
            return self.center(features), self.box(features)

    return Detector().to(memory_format=torch.channels_last)


def _initialization_digest(model):
    digest = hashlib.sha256()
    for name, value in model.state_dict().items():
        array = value.detach().numpy()
        digest.update(f"{name}:{array.dtype}:{array.shape}\n".encode("ascii"))
        digest.update(array.tobytes())
    return digest.hexdigest()


class ShuffledPool:
    """Draw without replacement until each shuffled pass through a source is exhausted."""

    def __init__(self, rows, seed):
        self.rows = rows
        self.random = random.Random(seed)
        self.remaining = []
        self.exposures = 0
        self.seen = set()

    def take(self, count):
        result = []
        for _ in range(count):
            if not self.remaining:
                self.remaining = list(range(len(self.rows)))
                self.random.shuffle(self.remaining)
            index = self.remaining.pop()
            self.exposures += 1
            self.seen.add(index)
            result.append(self.rows[index])
        return result

    def summarize(self):
        return {"availableImages": len(self.rows), "effectiveExposures": self.exposures,
                "uniqueImagesExposed": len(self.seen)}


def _box_area(box):
    x1, y1, x2, y2 = box["xyxy"]
    return (x2 - x1) * (y2 - y1)


def _heatmap(plane, x, y, radius):
    left, right = max(0, x - radius), min(plane.shape[1], x + radius + 1)
    top, bottom = max(0, y - radius), min(plane.shape[0], y + radius + 1)
    dx, dy = np.arange(left, right) - x, np.arange(top, bottom) - y
    sigma = (2 * radius + 1) / 6
    gaussian = np.exp(-(dy[:, None] ** 2 + dx ** 2) / (2 * sigma ** 2))
    region = plane[top:bottom, left:right]
    np.maximum(region, gaussian, out=region)


def _targets(rows, transforms, class_index, input_size):
    cells = input_size // STRIDE
    centers = np.zeros((len(rows), len(class_index), cells, cells), dtype=np.float32)
    boxes = np.zeros((len(rows), cells, cells, 4), dtype=np.float32)
    assigned = np.zeros((len(rows), cells, cells), dtype=np.bool_)
    collisions = 0
    for index, (row, transform) in enumerate(zip(rows, transforms, strict=True)):
        # A cell has one shared box prediction. Give a colliding center to
        # the smaller object, whose nearby grid positions are less flexible.
        for annotation in sorted(row["boxes"], key=_box_area):
            x1, y1, x2, y2 = transform.to_input(annotation["xyxy"])
            width, height = (x2 - x1) / STRIDE, (y2 - y1) / STRIDE
            center_x, center_y = (x1 + x2) / (2 * STRIDE), (y1 + y2) / (2 * STRIDE)
            x, y = min(cells - 1, int(center_x)), min(cells - 1, int(center_y))
            if assigned[index, y, x]:
                collisions += 1
                continue
            radius = min(3, int(min(width, height) / 4))
            _heatmap(centers[index, class_index[annotation["classId"]]], x, y, radius)
            boxes[index, y, x] = (center_x - x, center_y - y, math.log(width), math.log(height))
            assigned[index, y, x] = True
    return centers, boxes, assigned, collisions


def _loss(torch, predicted_centers, predicted_boxes, centers, boxes, assigned):
    from torch.nn import functional as F

    centers, boxes, assigned = map(torch.from_numpy, (centers, boxes, assigned))
    positive = centers == 1
    probability = predicted_centers.sigmoid()
    positive_loss = F.softplus(-predicted_centers) * (1 - probability).square()
    negative_loss = F.softplus(predicted_centers) * probability.square() * (1 - centers).pow(4)
    normalizer = max(1, int(assigned.sum()))
    center_loss = torch.where(positive, positive_loss, negative_loss).sum() / normalizer
    box_loss = F.smooth_l1_loss(predicted_boxes.permute(0, 2, 3, 1)[assigned], boxes[assigned],
                               beta=BOX_BETA, reduction="sum") / normalizer
    return center_loss, box_loss


def _iou(box, others):
    overlap = np.maximum(0, np.minimum(box[2:], others[:, 2:]) - np.maximum(box[:2], others[:, :2]))
    intersection = overlap[:, 0] * overlap[:, 1]
    box_area = (box[2] - box[0]) * (box[3] - box[1])
    other_areas = (others[:, 2] - others[:, 0]) * (others[:, 3] - others[:, 1])
    return intersection / (box_area + other_areas - intersection)


def _detections(heatmap, box_map, transform, class_ids, input_size):
    flat = heatmap.ravel()
    candidates = np.flatnonzero(flat >= SCORE_FLOOR)
    # Stable row-major tie breaking keeps a deterministic global top-k.
    order = np.argsort(-flat[candidates], kind="stable")[:CANDIDATE_LIMIT]
    candidates = candidates[order]
    classes, ys, xs = np.unravel_index(candidates, heatmap.shape)
    offsets_x, offsets_y, log_widths, log_heights = box_map[:, ys, xs]
    centers = np.stack((xs + offsets_x, ys + offsets_y), axis=1) * STRIDE
    log_sizes = np.stack((log_widths, log_heights), axis=1)
    half_sizes = np.exp(log_sizes.clip(math.log(1 / STRIDE), math.log(2 * input_size / STRIDE))) * (STRIDE / 2)
    boxes = np.concatenate((centers - half_sizes, centers + half_sizes), axis=1)
    transform.to_image(boxes)
    remaining = np.flatnonzero((boxes[:, 2] > boxes[:, 0]) & (boxes[:, 3] > boxes[:, 1]))
    result = []
    while remaining.size and len(result) < DETECTION_LIMIT:
        index, rest = remaining[0], remaining[1:]
        result.append({"classId": class_ids[classes[index]], "xyxy": boxes[index].tolist(),
                       "score": float(flat[candidates[index]])})
        similar = classes[rest] == classes[index]
        similar[similar] = _iou(boxes[index], boxes[rest[similar]]) > NMS_IOU
        remaining = rest[~similar]
    return result


def _predict(torch, model, test_rows, class_ids, input_size, batch_size):
    model.eval()
    predictions = {}
    with torch.inference_mode():
        for start in range(0, len(test_rows), batch_size):
            rows = test_rows[start:start + batch_size]
            images, transforms = _images(torch, rows, input_size)
            logits, boxes = model(images)
            probabilities = logits.sigmoid()
            maxima = torch.nn.functional.max_pool2d(probabilities, kernel_size=3, stride=1, padding=1)
            probabilities = torch.where(probabilities == maxima, probabilities, 0)
            for row, heatmap, box_map, transform in zip(
                    rows, probabilities.numpy(), boxes.numpy(), transforms, strict=True):
                predictions[row["id"]] = _detections(heatmap, box_map, transform, class_ids, input_size)
    return predictions


def train_and_predict(training_pools, test_rows, class_ids, *, seed, steps, batch_size, input_size, device, threads):
    """Train one fixed-budget trial and predict without consuming test annotations."""
    try:
        import torch
    except ImportError as error:
        raise RuntimeError("Detector transfer training requires the optional CPU PyTorch package") from error
    if device != "cpu":
        raise ValueError("The fixed detector protocol requires device=cpu")
    if steps < 1 or batch_size < 1 or threads < 1:
        raise ValueError("Training steps, batch size and CPU threads must be positive")
    if not 64 <= input_size <= 512 or input_size % 16:
        raise ValueError("Detector input size must be a multiple of 16 between 64 and 512")
    if len(training_pools) not in (1, 2) or not all(training_pools) or batch_size % len(training_pools):
        raise ValueError("Use one training pool or an even batch size with two nonempty training pools")
    if not class_ids or len(set(class_ids)) != len(class_ids):
        raise ValueError("The detector requires unique class IDs")

    old_threads = torch.get_num_threads()
    old_debug_mode = torch.get_deterministic_debug_mode()
    _letterbox.cache_clear()
    torch.set_num_threads(threads)
    torch.use_deterministic_algorithms(True)
    try:
        return _trial(torch, training_pools, test_rows, list(class_ids), seed, steps, batch_size, input_size)
    finally:
        _letterbox.cache_clear()
        torch.set_deterministic_debug_mode(old_debug_mode)
        torch.set_num_threads(old_threads)


def _trial(torch, training_pools, test_rows, class_ids, seed, steps, batch_size, input_size):
    with torch.random.fork_rng(devices=[]):
        torch.random.default_generator.manual_seed(seed)
        model = _model(torch, len(class_ids))
    initialization = _initialization_digest(model)
    optimizer = torch.optim.AdamW(model.parameters(), lr=LEARNING_RATE, weight_decay=WEIGHT_DECAY,
                                  betas=(0.9, 0.999), eps=1e-8, foreach=False, fused=False)
    pools = [ShuffledPool(rows, seed) for rows in training_pools]
    per_pool = batch_size // len(pools)
    class_index = {class_id: index for index, class_id in enumerate(class_ids)}
    losses = []
    collision_count = 0
    training_start = time.perf_counter()
    for step in range(steps):
        fraction = step / max(1, steps - 1)
        rate = MIN_LEARNING_RATE + (LEARNING_RATE - MIN_LEARNING_RATE) * (1 + math.cos(math.pi * fraction)) / 2
        optimizer.param_groups[0]["lr"] = rate
        rows = [row for pool in pools for row in pool.take(per_pool)]
        images, transforms = _images(torch, rows, input_size)
        centers, boxes, assigned, collisions = _targets(rows, transforms, class_index, input_size)
        collision_count += collisions
        optimizer.zero_grad(set_to_none=True)
        predicted_centers, predicted_boxes = model(images)
        center_loss, box_loss = _loss(torch, predicted_centers, predicted_boxes, centers, boxes, assigned)
        total_loss = center_loss + box_loss
        total = float(total_loss.detach())
        if not math.isfinite(total):
            raise RuntimeError(f"Nonfinite detector loss at update {step + 1}")
        total_loss.backward()
        optimizer.step()
        losses.append({"step": step + 1, "learningRate": rate, "center": float(center_loss.detach()),
                       "box": float(box_loss.detach()), "total": total})
    training_seconds = time.perf_counter() - training_start
    inference_start = time.perf_counter()
    predictions = _predict(torch, model, test_rows, class_ids, input_size, batch_size)
    return predictions, {
        "seed": seed, "steps": steps, "batchSize": batch_size, "inputSize": input_size,
        "initializationSha256": initialization, "device": "cpu",
        "threads": torch.get_num_threads(), "torchVersion": str(torch.__version__),
        "model": {
            "id": "compact-anchor-free-centers-v1", "parameterCount": sum(p.numel() for p in model.parameters()),
            "classIds": class_ids, "stride": STRIDE,
            "features": "3x3 convolution / batch normalization / ReLU blocks",
            "stem": [[3, 16, 2], [16, 24, 2]],
            "spatial": [[24, 32, 2], [32, 32, 1]],
            "context": [[32, 48, 2], [48, 48, 1]],
            "fusion": "48-to-32 1x1 projection, nearest-neighbor upsample, add spatial features, 32-to-32 block",
            "heads": "1x1 convolution for per-class center logits and class-agnostic xy offsets/log width and height",
            "initialization": "PyTorch layer defaults with fixed center logit and box head biases",
            "initialCenterProbability": INITIAL_CENTER_PROBABILITY, "initialBoxSizePixels": INITIAL_BOX_SIZE,
        },
        "preprocess": {"resize": "RGB bilinear letterbox with rounded dimensions", "paddingRgb": [PADDING] * 3,
                       "normalization": "x * 2/255 - 1", "augmentation": "none"},
        "training": {
            "sampling": "independent seeded permutations per pool, cycled without replacement",
            "imagesPerPoolPerStep": per_pool,
            "centerLoss": "Gaussian heatmap focal loss with exponents 2 and 4",
            "boxLoss": "positive-center smooth L1 over offsets and log sizes", "boxBeta": BOX_BETA,
            "gaussianRadius": "floor(smaller box dimension / 4 feature cells), capped at 3",
            "sameCellPolicy": "smallest box wins", "centerCollisionsSkipped": collision_count,
            "optimizer": "AdamW", "betas": [0.9, 0.999], "epsilon": 1e-8, "weightDecay": WEIGHT_DECAY,
            "learningRate": LEARNING_RATE, "minLearningRate": MIN_LEARNING_RATE, "schedule": "cosine per update",
            "deterministicAlgorithms": True,
            "pools": [pool.summarize() for pool in pools],
        },
        "inference": {
            "centerPeaks": "3x3 local maxima per class", "scoreFloor": SCORE_FLOOR,
            "candidateLimit": CANDIDATE_LIMIT, "classwiseNmsIou": NMS_IOU,
            "boxSizeClampPixels": [1, 2 * input_size],
            "maxDetectionsPerImage": DETECTION_LIMIT,
        },
        "losses": losses, "trainingSeconds": training_seconds,
        "inferenceSeconds": time.perf_counter() - inference_start,
    }
