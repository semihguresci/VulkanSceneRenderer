"""Generate numbered video fixtures with independent PTS and pixel checks."""

import argparse
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import subprocess

from PIL import Image, ImageDraw


WIDTH, HEIGHT = 192, 112
PTS_MS = (120, 160, 240, 280, 400, 440, 600, 640, 680, 800, 840, 960)
DUPLICATE_START_PTS_MS = (120, 120, 120, 160)
COUNTER_CELLS = tuple((24 + 24 * bit, 40) for bit in range(4))
PALETTE = (
    (32, 70, (219, 47, 42)),
    (96, 70, (38, 193, 81)),
    (160, 70, (49, 86, 222)),
    (32, 98, (22, 22, 22)),
    (96, 98, (122, 122, 122)),
    (160, 98, (235, 235, 235)),
)
DIGITS = ("abcdef", "bc", "abdeg", "abcdg", "bcfg", "acdfg", "acdefg", "abc", "abcdefg", "abcdfg")
SEGMENTS = {
    "a": (3, 0, 13, 2), "b": (13, 2, 15, 11), "c": (13, 13, 15, 22),
    "d": (3, 22, 13, 24), "e": (1, 13, 3, 22), "f": (1, 2, 3, 11),
    "g": (3, 11, 13, 13),
}


def command(executable, *args, cwd):
    completed = subprocess.run([str(executable), *map(str, args)], cwd=cwd, check=False,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
    if completed.returncode:
        raise RuntimeError(f"{executable.name} exited {completed.returncode}: "
                           f"{completed.stderr.decode('utf-8', errors='replace')}")
    return completed.stdout


def make_chart(path, frame_id):
    image = Image.new("RGB", (WIDTH, HEIGHT), (10, 10, 10))
    draw = ImageDraw.Draw(image)
    for column, digit in enumerate(f"{frame_id:03d}"):
        for segment in DIGITS[int(digit)]:
            x0, y0, x1, y1 = SEGMENTS[segment]
            x = 70 + 18 * column
            draw.rectangle((x0 + x, y0 + 2, x1 + x, y1 + 2), fill=(240, 240, 240))
    for bit, (x, y) in enumerate(COUNTER_CELLS):
        level = 235 if frame_id & (1 << bit) else 22
        draw.rectangle((x - 8, y - 6, x + 7, y + 5), fill=(level, level, level))
    for x, y, color in PALETTE:
        draw.rectangle((x - 24, y - 10, x + 23, y + 9), fill=color)
    image.save(path)


def probe_media(ffprobe, path):
    def query(*args):
        return json.loads(command(ffprobe, "-v", "error", "-select_streams", "v:0", *args,
                                  "-of", "json", path.name, cwd=path.parent))

    stream, = query("-show_streams")["streams"]
    frames = query("-show_frames")["frames"]
    packets = query("-show_packets")["packets"]
    time_base = Fraction(stream["time_base"])
    pts = [int(frame["pts"]) for frame in frames]
    presentation_order = [value * time_base * 1000 for value in pts]
    assert presentation_order == list(PTS_MS), (path, presentation_order)
    assert len({second - first for first, second in zip(pts, pts[1:])}) > 1, (path, pts)
    assert any(frame["pict_type"] == "B" for frame in frames), (path, frames)
    assert [int(packet["pts"]) for packet in packets] != pts, (path, packets)
    assert sum(frame["key_frame"] == 1 for frame in frames) >= 2, (path, frames)
    assert stream["codec_name"] == "h264" and stream["pix_fmt"] == "yuv420p", stream
    assert (stream["width"], stream["height"]) == (WIDTH, HEIGHT), stream
    assert stream["color_space"] == "bt709" and stream["color_range"] == "tv", stream
    rotation = next((entry["rotation"] for entry in stream.get("side_data_list", [])
                     if "rotation" in entry), 0)
    return {
        "file": path.name,
        "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
        "timeBase": {"numerator": time_base.numerator, "denominator": time_base.denominator},
        "startPts": int(stream["start_pts"]),
        "rotation": rotation,
        "frames": [{"frameId": i, "pts": pts[i], "duration": frame.get("duration"),
                    "pictureType": frame["pict_type"], "keyFrame": bool(frame["key_frame"])}
                   for i, frame in enumerate(frames)],
        "packetPts": [int(packet["pts"]) for packet in packets],
    }


def pixel_id(sample):
    return sum((sum(sample(x, y)) > 3 * 128) << bit for bit, (x, y) in enumerate(COUNTER_CELLS))


def decode_rgb(encoder, path):
    return command(encoder, "-v", "error", "-noautorotate", "-i", path.name, "-map", "0:v:0",
                   "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
                   cwd=path.parent)


def verify_decoded_chart(encoder, path):
    raw = decode_rgb(encoder, path)
    stride = WIDTH * HEIGHT * 3
    assert len(raw) == stride * len(PTS_MS), (path, len(raw))
    for index in range(len(PTS_MS)):
        def sample(x, y):
            position = index * stride + (y * WIDTH + x) * 3
            return raw[position:position + 3]

        assert pixel_id(sample) == index, (path, index)
        for x, y, expected in PALETTE:
            actual = sample(x, y)
            assert max(abs(a - b) for a, b in zip(actual, expected, strict=True)) <= 10, (
                path, index, x, y, actual, expected)


def duplicate_start_clip(encoder, ffprobe, output, charts):
    path = output / "duplicate-start.mkv"
    first, last = DUPLICATE_START_PTS_MS[0], DUPLICATE_START_PTS_MS[-1]
    duplicate_count = len(DUPLICATE_START_PTS_MS) - 1
    command(encoder, "-v", "error", "-framerate", "25", "-i", "charts/chart-%03d.png",
            "-frames:v", len(DUPLICATE_START_PTS_MS),
            "-vf", f"settb=1/1000,setpts='if(lt(N,{duplicate_count}),{first},{last})'",
            "-c:v", "ffv1", "-pix_fmt", "bgr0", "-fps_mode", "passthrough", "-enc_time_base", "1:1000",
            "-avoid_negative_ts", "disabled", path.name, cwd=output)
    probe = json.loads(command(ffprobe, "-v", "error", "-select_streams", "v:0", "-show_frames", "-show_streams",
                               "-show_entries", "stream=codec_name,pix_fmt,width,height,time_base,start_pts:frame=pts",
                               "-of", "json", path.name, cwd=output))
    stream, = probe["streams"]
    assert stream["codec_name"] == "ffv1" and stream["pix_fmt"] == "bgr0", stream
    assert (stream["width"], stream["height"]) == (WIDTH, HEIGHT), stream
    assert stream["time_base"] == "1/1000" and int(stream["start_pts"]) == first, stream
    pts = tuple(int(frame["pts"]) for frame in probe["frames"])
    assert pts == DUPLICATE_START_PTS_MS, pts
    expected_rgb = bytearray()
    for frame_id in range(len(pts)):
        with Image.open(charts / f"chart-{frame_id:03d}.png") as source:
            expected_rgb.extend(source.convert("RGB").tobytes())
    assert decode_rgb(encoder, path) == expected_rgb, path
    return {"file": path.name, "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            "timeBase": {"numerator": 1, "denominator": 1000}, "startPts": first,
            "frames": [{"frameId": i, "pts": pts[i]} for i in range(len(pts))]}


def generate(output, encoder, ffprobe):
    output = output.resolve()
    encoder, ffprobe = encoder.resolve(strict=True), ffprobe.resolve(strict=True)
    output.mkdir(parents=True, exist_ok=False)
    charts = output / "charts"
    charts.mkdir()
    for frame_id in range(len(PTS_MS)):
        make_chart(charts / f"chart-{frame_id:03d}.png", frame_id)
    expression = str(PTS_MS[-1])
    for index, timestamp in reversed(list(enumerate(PTS_MS[:-1]))):
        expression = f"if(eq(N,{index}),{timestamp},{expression})"
    mp4 = output / "vfr-bframes.mp4"
    command(encoder, "-v", "error", "-framerate", "25", "-i", "charts/chart-%03d.png",
            "-vf", f"scale=out_color_matrix=bt709:out_range=tv,format=yuv420p,settb=1/1000,setpts='{expression}'",
            "-an", "-c:v", "libx264", "-threads", "1", "-preset", "medium", "-crf", "12",
            "-x264-params", "keyint=6:min-keyint=6:scenecut=0:bframes=2:b-adapt=0:open-gop=0",
            "-fps_mode", "passthrough", "-enc_time_base", "1:1000", "-video_track_timescale", "1000",
            "-color_range", "tv", "-colorspace", "bt709", "-color_trc", "bt709", "-color_primaries", "bt709",
            "-avoid_negative_ts", "disabled", mp4.name, cwd=output)
    mkv, rotated = output / "vfr-bframes.mkv", output / "rotated.mp4"
    command(encoder, "-v", "error", "-copyts", "-i", mp4.name, "-map", "0:v:0", "-c", "copy",
            "-fflags", "+bitexact", "-avoid_negative_ts", "disabled", mkv.name, cwd=output)
    command(encoder, "-v", "error", "-copyts", "-display_rotation", "90", "-i", mp4.name,
            "-map", "0:v:0", "-c", "copy", "-video_track_timescale", "1000",
            "-avoid_negative_ts", "disabled", rotated.name, cwd=output)
    (output / "bad.mp4").write_bytes(b"not a media file\n")
    manifest = {
        "schemaVersion": 1,
        "width": WIDTH,
        "height": HEIGHT,
        "palette": [{"x": x, "y": y, "rgb": list(color)} for x, y, color in PALETTE],
        "counterCells": [{"x": x, "y": y} for x, y in COUNTER_CELLS],
        "clips": {name: probe_media(ffprobe, path) for name, path in
                  (("mp4", mp4), ("mkv", mkv), ("rotated", rotated))},
    }
    assert manifest["clips"]["rotated"]["rotation"] == 90, manifest["clips"]["rotated"]
    for path in (mp4, mkv, rotated):
        verify_decoded_chart(encoder, path)
    manifest["clips"]["firstDuplicate"] = duplicate_start_clip(encoder, ffprobe, output, charts)
    (output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--encoder", type=Path, required=True, help="FFmpeg CLI with libx264")
    parser.add_argument("--ffprobe", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    generate(args.output, args.encoder, args.ffprobe)
    print(f"Verified reordered H.264 and duplicate-timestamp FFV1 fixtures in {args.output}.")


if __name__ == "__main__":
    main()
