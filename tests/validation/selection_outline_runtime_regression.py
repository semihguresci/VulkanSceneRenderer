"""Check viewport mesh selection strokes and reference hover."""
from pathlib import Path
import argparse
import json
import os
import subprocess
import numpy as np
from PIL import Image
from gltf_accessor_runtime_regression import Asset,NativeRun,mesh,require
from gltf_texture_formats_runtime_regression import verify_manifest
from gltf_extended_materials_runtime_regression import validation_log_error

CASES=[
 ('landscape',640,360,3,[1,1,1],1),
 ('wide',1280,360,3,[1,1,1],1),
 ('portrait',360,640,3,[1,1,1],1),
 ('square',512,512,3,[1,1,1],1),
 ('nonuniform',640,360,3,[1.6,.6,1],1),
 ('distant',640,360,5,[1,1,1],1),
 ('msaa4',640,360,3,[1,1,1],4)]

def fixture(path,scale):
 a=Asset()
 mesh(a,a.accessor('VEC3',[[-.65,-.45,0],[.65,-.45,0],[.65,.45,0],[-.65,.45,0]]),
      a.accessor('VEC3',[[0,0,1]]*4),a.accessor('VEC2',[[0,1],[1,1],[1,0],[0,0]]))
 a.model['nodes'][0]['scale']=scale
 a.model['materials']=[dict(pbrMetallicRoughness=dict(baseColorFactor=[.015,.04,1,1]),
                           extensions=dict(KHR_materials_unlit={}))]
 a.model['extensionsUsed']=['KHR_materials_unlit'];a.write(path)

def measure(record,w,h,msaa):
 require(record['state']['msaaSamples']==msaa,'Requested MSAA mode did not execute')
 a=np.asarray(Image.open(record['image']).convert('RGB'))
 require(a.shape==(h,w,3),'Wrong capture extent')
 r,g,b=a[:,:,0].astype(float),a[:,:,1].astype(float),a[:,:,2].astype(float)
 fill=(b>120)&(b>2*r)&(b>2*g)
 stroke=(r>120)&(g>60)&(b<100)
 yy,xx=np.where(fill);require(len(xx)>500,'Missing selected rectangle')
 y0,y1,x0,x1=int(yy.min()),int(yy.max()),int(xx.min()),int(xx.max())
 xc,yc=(x0+x1)//2,(y0+y1)//2
 # Median three interior scanlines to avoid rasterized corner samples.
 widths={}
 for name,rows in [('left',[stroke[yc+i,:x0] for i in (-1,0,1)]),
                   ('right',[stroke[yc+i,x1+1:] for i in (-1,0,1)]),
                   ('top',[stroke[:y0,xc+i] for i in (-1,0,1)]),
                   ('bottom',[stroke[y1+1:,xc+i] for i in (-1,0,1)])]:
  widths[name]=float(np.median([np.count_nonzero(row) for row in rows]))
 require(all(width==5 for width in widths.values()) if msaa==1 else
         max(widths.values())-min(widths.values())<=1 and all(4<=width<=6 for width in widths.values()),
         f'Unequal/non-five-pixel outline: {widths}')
 return dict(widthsPixels=widths,fillBounds=[x0,y0,x1,y1],extent=[w,h],msaa=record['state']['msaaSamples'])

REFERENCE_BACKENDS = {"ray-tracing": "vulkan-ray-tracing-pipeline", "path-tracing": "inline-ray-query"}
REFERENCE_WIDTH, REFERENCE_HEIGHT = 640, 360
REFERENCE_SAMPLES, REFERENCE_SEED = 8, 23
REFERENCE_FRAMES = {"baseline": 4, "selected": 8, "deselected": 12}
REFERENCE_HOVER_FRAMES = {"baseline": 4, "hovered": 8, "exited": 12, "selected": 16, "selected-hovered": 20}
REFERENCE_CENTER = [REFERENCE_WIDTH // 2, REFERENCE_HEIGHT // 2]
REFERENCE_CORNER = [4, 4]


def capture_reference_selection(run, model, sequence, technique, extension, frames, feature):
    import cv2

    kind = "display" if extension == "png" else "scene-linear"
    final = run.output / f"{technique}-{feature}-{kind}.{extension}"
    log = final.with_suffix(f".{extension}.log")
    command = [str(run.renderer), "--model", str(model), "--hidden", "--validation",
               "--render-technique", technique, "--display-mode", "lit", "--width", str(REFERENCE_WIDTH),
               "--height", str(REFERENCE_HEIGHT), "--import-scale", "1", "--msaa", "1", "--no-taa",
               "--no-bloom", "--no-ddgi", "--camera-position", "0", "0", "3", "--camera-target", "0", "0", "0",
               "--camera-fov", "60", "--tone-map", "neutral", "--exposure", "1", "--sky", "plain",
               "--sky-horizon", "0", "0", "0", "--environment-intensity", "0", "--directional-intensity", "0",
               "--fixed-dt", ".016666667", "--path-spp", str(REFERENCE_SAMPLES), "--path-samples",
               str(REFERENCE_SAMPLES), "--path-seed", str(REFERENCE_SEED), "--path-bounces", "2",
               "--editor-layout", str(run.output / "editor-layout.ini"),
               "--review-recovery-dir", str(run.output / "review-recovery"),
               "--capture-sequence", str(sequence), "--screenshot-viewport", "--screenshot", str(final)]
    entry = dict(technique=technique, format=extension, command=command, log=str(log), frames={})
    run.report["captures"].append(entry)
    run.save()
    with log.open("wb") as stream:
        process = subprocess.run(command, cwd=run.renderer.parent, stdout=stream, stderr=subprocess.STDOUT,
                                 timeout=run.timeout, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
                                 env=dict(os.environ, VK_LAYER_SETTINGS_PATH=str(run.output), VK_LOADER_DEBUG="layer"))
    messages = log.read_text(encoding="utf-8", errors="replace")
    require(process.returncode == 0 and not validation_log_error(messages) and
            'Insert instance layer "VK_LAYER_KHRONOS_validation"' in messages, f"Vulkan capture failed: {log}")

    images, states = {}, {}
    for label, frame in frames.items():
        path = (final if frame == max(frames.values())
                else final.with_name(f"{final.stem}.frame-{frame:04d}{final.suffix}"))
        state = json.loads(path.with_suffix(".telemetry.json").read_bytes())
        sidecar = json.loads(Path(f"{path}.capture.json").read_bytes())
        reference, receipt = state["referencePath"], sidecar["referencePath"]
        require(state["technique"] == technique and state["validationEnabled"] and state["msaaSamples"] == 1 and
                Path(state["scene"]["primary"]).resolve() == model and state["scene"]["primaryObjectCount"] == 1 and
                state["build"] == sidecar["build"] and not sidecar["includesUi"] and
                (sidecar["width"], sidecar["height"]) == (REFERENCE_WIDTH, REFERENCE_HEIGHT),
                f"Wrong capture state: {path}")
        require(reference["active"] and reference["backend"] == receipt["backend"] == REFERENCE_BACKENDS[technique] and
                reference["attemptedSamples"] == receipt["attemptedSamplesPerPixel"] ==
                receipt["sampleLimit"] == receipt["samplesPerFrame"] == REFERENCE_SAMPLES and
                receipt["sampleLimitReached"] and receipt["seed"] == REFERENCE_SEED and receipt["display"] == "beauty" and
                not receipt["oidnDisplaySamples"] and not receipt["optixDisplaySamples"] and
                reference["historyResets"] == receipt["historyResets"] and
                reference["rejectedSamples"] == receipt["rejectedSamples"] ==
                reference["unsupportedSamples"] == receipt["unsupportedSamples"] == 0,
                f"Unexpected reference backend or accumulation: {path}: {receipt}")
        if extension == "png":
            require(sidecar["source"] == "viewport" and sidecar["displayMode"] == 0, f"Wrong Lit receipt: {path}")
            with Image.open(path) as image:
                require(image.format == "PNG", f"Expected PNG: {path}")
                pixels = np.asarray(image.convert("RGB"), dtype=np.int16)
        else:
            require(sidecar["source"] == "path-trace-mean" and sidecar["colorSpace"] == "linear-sRGB" and
                    not sidecar["exposureApplied"] and not sidecar["toneMappingApplied"], f"Wrong linear receipt: {path}")
            pixels = cv2.imdecode(np.frombuffer(path.read_bytes(), dtype=np.uint8), cv2.IMREAD_UNCHANGED)
            require(pixels is not None and pixels.dtype == np.float32 and np.isfinite(pixels).all() and
                    pixels.max() > .1, f"Invalid or empty reference radiance: {path}")
        require(pixels.shape == (REFERENCE_HEIGHT, REFERENCE_WIDTH, 3), f"Wrong capture extent: {path}")
        probe = state["depthProbe"]
        interaction = probe["sceneInteraction"]
        gpu, cpu, raw_id = interaction["gpu"], interaction["cpu"], interaction["rawGpuId"]
        selected = state["gui"]["selectedMeshNodeId"]
        if label in ("deselected", "exited"):
            require(probe["pixel"] == REFERENCE_CORNER and probe["opaque"] == 0 and raw_id == 0 and
                    all(route[key] is None for route in (gpu, cpu) for key in ("hit", "selection", "hover")) and
                    selected in (-1, 2**32 - 1), f"Unexpected viewport background probe: {path}: {probe}")
        else:
            hit = gpu["selection"] if gpu else None
            expected_selection = label in ("selected", "selected-hovered")
            require(probe["pixel"] == REFERENCE_CENTER and probe["opaque"] is not None and probe["opaque"] > 0 and raw_id is not None and raw_id > 0 and
                    hit is not None and hit["sourceNode"] == 0 and gpu["hit"]["sourceMesh"] == 0 and
                    hit == cpu["selection"] and gpu["hit"] == cpu["hit"] and
                    ((selected == hit["graphNode"]) if expected_selection else selected in (-1, 2**32 - 1)),
                    f"Viewport did not identify the primary rectangle: {path}: {probe}")
            if label in ("hovered", "selected-hovered"):
                require(gpu["hover"] == cpu["hover"] == hit, f"Unexpected viewport hover target: {path}: {probe}")
        images[label], states[label] = pixels, state
        entry["frames"][label] = dict(image=str(path), revision=state["build"]["revision"],
                                     historyResets=reference["historyResets"], selectedNode=selected, probe=probe)
    return images, states


def reference_mesh_bounds(before):
    red, green, blue = np.moveaxis(before, -1, 0)
    fill = (blue > 120) & (blue > 2 * red) & (blue > 2 * green)
    yy, xx = np.where(fill)
    require(len(xx) > 500, "Missing blue rectangle in matched reference control")
    return int(xx.min()), int(xx.max()), int(yy.min()), int(yy.max())


def reference_stroke(before, selected):
    x0, x1, y0, y1 = reference_mesh_bounds(before)
    xc, yc = (x0 + x1) // 2, (y0 + y1) // 2
    changed = (selected != before).any(axis=-1)
    rim = np.zeros(changed.shape, dtype=bool)
    rim[y0 - 7:y1 + 8, x0 - 7:x1 + 8] = True
    rim[y0 + 2:y1 - 1, x0 + 2:x1 - 1] = False
    red, green, blue = np.moveaxis(selected, -1, 0)
    orange = (red > green + 30) & (green > blue + 18)
    require(not (changed & ~(rim & orange)).any(), "Selected outline changed pixels beyond the orange silhouette")
    widths = {side: int(segment.sum()) for side, segment in (
        ("left", changed[yc, :xc]), ("right", changed[yc, xc:]),
        ("top", changed[:yc, xc]), ("bottom", changed[yc:, xc]))}
    return dict(widthsPixels=widths, outlinePixels=int(changed.sum()),
                passed=all(4 <= width <= 6 for width in widths.values()))


def reference_hover(png, technique):
    before, hovered = png["baseline"], png["hovered"]
    np.testing.assert_array_equal(png["exited"], before, err_msg=f"{technique}: pointer exit left hover ink")
    np.testing.assert_array_equal(png["selected-hovered"], png["selected"],
                                  err_msg=f"{technique}: hover changed the selected object")
    selection = reference_stroke(before, png["selected"])
    require(selection["passed"], f"{technique}: missing selected stroke in the hover control")

    x0, x1, y0, y1 = reference_mesh_bounds(before)
    changed = (hovered != before).any(axis=-1)
    footprint = np.zeros(changed.shape, dtype=bool)
    footprint[y0 - 4:y1 + 5, x0 - 4:x1 + 5] = True
    require(not (changed & ~footprint).any(), f"{technique}: hover escaped the rectangle")
    red, green, blue = np.moveaxis(hovered, -1, 0)
    cyan = (green > red + 20) & (blue > red + 20) & (green > before[:, :, 1] + 8)
    ink = int((changed & cyan).sum())
    return dict(cyanHoverPixels=ink, orangeSelectionPixels=selection["outlinePixels"], passed=ink >= 100)


def run_reference_selection(run, *, hover):
    os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
    model = run.output / "reference-selection.gltf"
    fixture(model, [1, 1, 1])
    feature = "hover" if hover else "selection"
    frames = REFERENCE_HOVER_FRAMES if hover else REFERENCE_FRAMES
    sequence = run.output / f"reference-{feature}.events.json"
    pointer = [(1, "select", REFERENCE_CORNER)]
    if hover:
        pointer.extend(((5, "hover", REFERENCE_CENTER), (9, "hover", REFERENCE_CORNER),
                        (13, "select", REFERENCE_CENTER), (17, "hover", REFERENCE_CENTER)))
    else:
        pointer.extend(((5, "select", REFERENCE_CENTER), (9, "select", REFERENCE_CORNER)))
    events = [{"frame": frame, "viewportPointer": {"action": action, "pixel": pixel}}
              for frame, action, pixel in pointer]
    events.extend({"frame": frame,
                   "depthProbe": REFERENCE_CORNER if label in ("deselected", "exited") else REFERENCE_CENTER}
                  for label, frame in frames.items())
    sequence.write_text(json.dumps(dict(schemaVersion=1, frames=max(frames.values()),
        sampleFrames=list(frames.values()), events=sorted(events, key=lambda event: event["frame"]))),
        encoding="utf-8")
    missing = []
    for technique in REFERENCE_BACKENDS:
        png, png_states = capture_reference_selection(run, model, sequence, technique, "png", frames, feature)
        exr, exr_states = capture_reference_selection(run, model, sequence, technique, "exr", frames, feature)
        states = [*png_states.values(), *exr_states.values()]
        first = states[0]
        require(all(state["camera"]["unjitteredViewProjColumns"] == first["camera"]["unjitteredViewProjColumns"] and
                    state["referencePath"]["historyResets"] == first["referencePath"]["historyResets"]
                    for state in states), f"{technique}: {feature} changed camera or radiance history")
        for stage, pixels in exr.items():
            np.testing.assert_array_equal(pixels.view(np.uint32), exr["baseline"].view(np.uint32),
                                          err_msg=f"{technique}: {stage} changed raw reference radiance")
        if hover:
            result = reference_hover(png, technique)
        else:
            np.testing.assert_array_equal(png["deselected"], png["baseline"], err_msg=f"{technique}: stale selection")
            result = reference_stroke(png["baseline"], png["selected"])
        check = "reference-mesh-hover" if hover else "reference-selection-stroke"
        run.report["checks"].append(dict(technique=technique, check=check,
                                         sceneLinearFramesExact=len(exr), **result))
        run.save()
        print(f"{technique}: primary glTF {feature} {result}", flush=True)
        if not result["passed"]:
            missing.append(technique)
    require(not missing, f"Missing reference mesh {'hover' if hover else 'outline'} in {missing}")


def main():
 p=argparse.ArgumentParser(description=__doc__)
 p.add_argument('--renderer',required=True,type=Path);p.add_argument('--output',required=True,type=Path)
 p.add_argument('--manifest',type=Path);p.add_argument('--case',action='append',choices=[x[0] for x in CASES])
 p.add_argument('--technique',action='append',choices=['deferred-raster','forward-raster'])
 reference_modes=p.add_mutually_exclusive_group()
 reference_modes.add_argument('--reference-only',action='store_true',help='check viewport picks, strokes and raw exports in Ray and Path Tracing')
 reference_modes.add_argument('--reference-hover-only',action='store_true',help='check viewport hover, selection priority and raw exports in Ray and Path Tracing')
 args=p.parse_args()
 reference=args.reference_only or args.reference_hover_only
 if reference and (args.case or args.technique):
  p.error('reference checks run both reference renderers and use their own fixture settings')
 run=NativeRun(args.renderer,args.output,480 if reference else 180)
 if args.manifest:run.report['nativeManifestBefore']=verify_manifest(args.manifest)
 try:
  if reference:
   run_reference_selection(run, hover=args.reference_hover_only)
  techniques = () if reference else args.technique or ['deferred-raster','forward-raster']
  for technique in techniques:
   for name,w,h,d,scale,msaa in CASES:
    if args.case and name not in args.case:continue
    path=run.output/(name+'.gltf');fixture(path,scale)
    actual=run.capture(path,technique+'-'+name,technique,extra=['--width',str(w),'--height',str(h),'--msaa',str(msaa),
        '--camera-position','0','0',str(d)])
    require(not validation_log_error(Path(actual['log']).read_text(encoding='utf-8',errors='replace')),
            f'Vulkan validation failed: {actual["log"]}')
    run.report['checks'].append(dict(case=name,technique=technique,check='equal-horizontal-vertical-stroke',**measure(actual,w,h,msaa)))
    run.save();print('PASS outline',technique,name,run.report['checks'][-1]['widthsPixels'],flush=True)
  if args.manifest:run.report['nativeManifestAfter']=verify_manifest(args.manifest)
  run.finish()
 except Exception as e:run.report['failure']=str(e);raise
 finally:
  run.report.update(captureCount=len(run.report['captures']),checkCount=len(run.report['checks']));run.save()
if __name__=='__main__':main()
