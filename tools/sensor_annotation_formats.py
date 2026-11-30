"""Build COCO and YOLO annotations from exact visible sensor instance IDs."""

from collections.abc import Sequence
from dataclasses import dataclass, field


@dataclass(frozen=True, slots=True)
class Category:
    name: str
    coco_id: int
    yolo_index: int


def category_mapping(class_names: dict[int, str]) -> dict[int, Category]:
    """Assign stable dense reader IDs in ascending source semantic ID order."""
    return {
        source_id: Category(name, index + 1, index)
        for index, (source_id, name) in enumerate(sorted(class_names.items()))
    }


@dataclass(slots=True)
class _VisibleMask:
    x_min: int
    y_min: int
    x_end: int = 0
    y_end: int = 0
    last_end: int = 0
    area: int = 0
    counts: list[int] = field(default_factory=list)

    def append(self, column: int, first_y: int, end_y: int, height: int) -> None:
        self.x_end = column + 1
        self.y_min = min(self.y_min, first_y)
        self.y_end = max(self.y_end, end_y)

        start = column * height + first_y
        length = end_y - first_y
        gap = start - self.last_end
        if self.counts and gap == 0:
            self.counts[-1] += length
        else:
            self.counts.extend((gap, length))
        self.last_end = start + length
        self.area += length


def frame_annotations(instance_ids: Sequence[int], width: int, height: int,
                      instance_classes: dict[int, int], categories: dict[int, Category],
                      image_id: int, first_annotation_id: int) -> tuple[list[dict], str]:
    """Return COCO records and detection rows in ascending source instance ID order."""
    if width <= 0 or height <= 0 or len(instance_ids) != width * height:
        raise ValueError(f"Instance raster length does not match image dimensions {width} by {height}")

    masks: dict[int, _VisibleMask] = {}

    def record_run(instance_id: int, column: int, first_y: int, end_y: int) -> None:
        mask = masks.get(instance_id)
        if mask is None:
            mask = masks[instance_id] = _VisibleMask(column, first_y)
        mask.append(column, first_y, end_y, height)

    # Walk the row-major source in COCO's column-major order once. A run's
    # background count jumps over the pixels of every other instance.
    pixel_count = width * height
    for column in range(width):
        active_id, first_y = 0, 0
        for y, offset in enumerate(range(column, pixel_count, width)):
            instance_id = instance_ids[offset]
            if instance_id != active_id:
                if active_id:
                    record_run(active_id, column, first_y, y)
                active_id, first_y = instance_id, y
        if active_id:
            record_run(active_id, column, first_y, height)

    annotations, yolo_rows = [], []
    for annotation_id, (instance_id, mask) in enumerate(sorted(masks.items()), first_annotation_id):
        class_id = instance_classes.get(instance_id)
        if class_id is None:
            raise ValueError(f"Visible instance ID {instance_id} is absent from the label manifest")
        category = categories.get(class_id)
        if category is None:
            raise ValueError(f"Visible instance ID {instance_id} references unknown semantic class {class_id}")
        if mask.last_end < pixel_count:
            mask.counts.append(pixel_count - mask.last_end)

        box_width, box_height = mask.x_end - mask.x_min, mask.y_end - mask.y_min
        annotations.append({
            "id": annotation_id,
            "image_id": image_id,
            "category_id": category.coco_id,
            "instance_id": instance_id,
            "segmentation": {"size": [height, width], "counts": mask.counts},
            "area": mask.area,
            "bbox": [mask.x_min, mask.y_min, box_width, box_height],
            "iscrowd": 0,
        })
        x_center = (mask.x_min + box_width / 2) / width
        y_center = (mask.y_min + box_height / 2) / height
        yolo_rows.append(f"{category.yolo_index} {x_center:.17g} {y_center:.17g} "
                         f"{box_width / width:.17g} {box_height / height:.17g}\n")
    return annotations, "".join(yolo_rows)
