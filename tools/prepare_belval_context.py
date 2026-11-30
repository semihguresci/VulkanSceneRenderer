"""Convert the pinned ACT Esch CityGML member into the Belval IFC4 context."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
from tempfile import NamedTemporaryFile
from uuid import NAMESPACE_URL, uuid5
from xml.etree.ElementTree import iterparse


GML = "{http://www.opengis.net/gml}"
CITY = "{http://www.opengis.net/citygml/2.0}"
BUILDING = "{http://www.opengis.net/citygml/building/2.0}"
CITYGML_SHA256 = "084acc5ac742ce11c022198909ead930d80d06fa0f100eb47796c3f854baeb51"
SOURCE = "ACT2023v2_bati3d_Esch_sur_Alzette.gml"
RESOURCE = "https://data.public.lu/en/datasets/r/66fa94af-f84e-43ea-bbf4-f82dda8ff5bc"
BOUNDS = (63881, 63067, 64381, 63567)
ORIGIN = (64131, 63317, 300)
IFC_DIGITS = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_$"


def digest(path):
    sha256 = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            sha256.update(block)
    return sha256.hexdigest()


def rings(polygon):
    for boundary in polygon:
        if boundary.tag not in (GML + "exterior", GML + "interior"):
            continue
        values = [float(value) for value in boundary.find(GML + "LinearRing/" + GML + "posList").text.split()]
        # The pinned archive uses the EPSG:2169 axis order Northing/Easting/Up.
        # Confirmed with the same building ID in the Geoportail EN footprint API.
        ring = tuple(zip(values[1::3], values[::3], values[2::3], strict=True))
        if len(ring) < 4 or ring[0] != ring[-1] or not all(map(math.isfinite, values)):
            raise ValueError("Invalid CityGML polygon ring")
        yield ring[:-1]


def buildings(path):
    west, south, east, north = BOUNDS
    events = iterparse(path, events=("start", "end"))
    _, root = next(events)
    if root.tag != CITY + "CityModel":
        raise ValueError("Expected the ACT CityGML 2.0 archive member")
    for event, node in events:
        if event != "end" or node.tag != CITY + "cityObjectMember":
            continue
        building = node.find(BUILDING + "Building")
        if building is not None:
            polygons = [
                polygon
                for surface in building.iter(BUILDING + "lod2MultiSurface")
                for polygon in surface.iter(GML + "Polygon")
            ]
            faces = [tuple(rings(polygon)) for polygon in polygons]
            if any(not face for face in faces):
                raise ValueError("An ACT building has an empty polygon")
            e, n = zip(*(point[:2] for face in faces for ring in face for point in ring), strict=True)
            if min(e) <= east and max(e) >= west and min(n) <= north and max(n) >= south:
                # Keep the entire source shell for an intersecting building.
                yield building.attrib[GML + "id"], faces
        root.remove(node)


def guid(value):
    number = uuid5(NAMESPACE_URL, "https://vulkanscenerenderer.org/belval/" + value).int
    return "'" + "".join(IFC_DIGITS[(number >> shift) & 63] for shift in range(126, -1, -6)) + "'"


def quoted(value):
    return "'" + value.replace("'", "''") + "'"


def values(items):
    return "(" + ",".join(str(item) for item in items) + ")"


def xyz(point):
    return values(f"{coordinate:.6f}" for coordinate in point)


class Ifc:
    def __init__(self):
        self.statements = []

    def add(self, expression):
        reference = f"#{len(self.statements) + 1}"
        self.statements.append(f"{reference}={expression};")
        return reference

    def building(self, source_id, faces, context, placement):
        positions = {}
        indexed = []
        for face in faces:
            loops = []
            for ring in face:
                loops.append(values(positions.setdefault(point, len(positions) + 1) for point in ring))
            if len(loops) == 1:
                indexed.append(self.add(f"IFCINDEXEDPOLYGONALFACE({loops[0]})"))
            else:
                indexed.append(self.add(f"IFCINDEXEDPOLYGONALFACEWITHVOIDS({loops[0]},{values(loops[1:])})"))
        # Whole-metre occurrence origins keep small face details representable
        # when IFC readers store the local vertices as single-precision floats.
        center = tuple(round((min(axis) + max(axis)) * 0.5) for axis in zip(*positions, strict=True))
        relative = tuple(coordinate - origin for coordinate, origin in zip(center, ORIGIN, strict=True))
        object_point = self.add(f"IFCCARTESIANPOINT({xyz(relative)})")
        object_axis = self.add(f"IFCAXIS2PLACEMENT3D({object_point},$,$)")
        object_placement = self.add(f"IFCLOCALPLACEMENT({placement},{object_axis})")
        point_list = values(xyz(tuple(coordinate - origin for coordinate, origin in zip(point, center, strict=True)))
                            for point in positions)
        points = self.add(f"IFCCARTESIANPOINTLIST3D({point_list})")
        surface = self.add(f"IFCPOLYGONALFACESET({points},.F.,{values(indexed)},$)")
        shape = self.add(f"IFCSHAPEREPRESENTATION({context},'Body','Tessellation',({surface}))")
        representation = self.add(f"IFCPRODUCTDEFINITIONSHAPE($,$,({shape}))")
        name = quoted("ACT LoD2 " + source_id)
        return self.add(f"IFCBUILDINGELEMENTPROXY({guid(source_id)},$,{name},'ACT 2023 LoD2 source shell',"
                        f"$,{object_placement},{representation},$,.NOTDEFINED.)")

    def model(self, selected):
        units = self.add("IFCSIUNIT(*,.LENGTHUNIT.,$,.METRE.)")
        assignment = self.add(f"IFCUNITASSIGNMENT(({units}))")
        point = self.add("IFCCARTESIANPOINT((0.,0.,0.))")
        axis = self.add(f"IFCAXIS2PLACEMENT3D({point},$,$)")
        location = self.add(f"IFCLOCALPLACEMENT($,{axis})")
        context = self.add(f"IFCGEOMETRICREPRESENTATIONCONTEXT($,'Model',3,1.E-5,{axis},$)")
        east, north, height = (f"{coordinate:.1f}" for coordinate in ORIGIN)
        crs = self.add(f"IFCPROJECTEDCRS('EPSG:2169','LUREF Luxembourg TM','LUREF',$,'Transverse Mercator',$,{units})")
        self.add(f"IFCMAPCONVERSION({context},{crs},{east},{north},{height},1.,0.,1.)")
        project = self.add(f"IFCPROJECT({guid('project')},$,'Belval ACT building context',$,$,$,$,({context}),{assignment})")
        site = self.add(f"IFCSITE({guid('site')},$,'Belval',$,$,{location},$,$,.ELEMENT.,$,$,$,$,$)")
        self.add(f"IFCRELAGGREGATES({guid('site membership')},$,$,$,{project},({site}))")
        products = [self.building(source, faces, context, location) for source, faces in selected]
        self.add(f"IFCRELCONTAINEDINSPATIALSTRUCTURE({guid('context membership')},$,$,$,{values(products)},{site})")
        return "\n".join([
            "ISO-10303-21;", "HEADER;",
            "FILE_DESCRIPTION(('Derived from ACT Esch 2023 CityGML, 2026-03-25 geometry member'),'2;1');",
            "FILE_NAME('belval-context.ifc','2026-03-25T13:47:54Z',('VulkanSceneRenderer'),"
            "('VulkanSceneRenderer'),'VulkanSceneRenderer','VulkanSceneRenderer','');",
            "FILE_SCHEMA(('IFC4'));", "ENDSEC;", "DATA;",
            *self.statements, "ENDSEC;", "END-ISO-10303-21;", "",
        ])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("citygml", type=Path, help=f"Unpacked {SOURCE} from the ACT municipal ZIP")
    parser.add_argument("output", type=Path, help="Destination IFC4 context")
    args = parser.parse_args()

    if args.citygml.resolve() == args.output.resolve():
        parser.error("Input and output must be separate files")
    source_digest = digest(args.citygml)
    if source_digest != CITYGML_SHA256:
        parser.error("The input hash differs from the pinned ACT CityGML member")
    selected = sorted(buildings(args.citygml))
    if not selected:
        raise ValueError("No ACT buildings intersect the Belval bounds")
    payload = Ifc().model(selected).encode("ascii")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with NamedTemporaryFile(mode="wb", dir=args.output.parent, delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(payload)
        os.replace(temporary, args.output)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
    print(json.dumps({
        "source": SOURCE, "resource": RESOURCE, "sourceSha256": source_digest,
        "sourceAxisOrder": ["northing", "easting", "height"],
        "cropEminNminEmaxNmax": BOUNDS, "ifcOriginEastNorthHeight": ORIGIN,
        "horizontalCrs": "EPSG:2169", "verticalReference": None,
        "buildings": len(selected), "polygons": sum(len(faces) for _, faces in selected),
        "sourceObjectIds": [source for source, _ in selected],
        "ifcSha256": hashlib.sha256(payload).hexdigest(),
    }, indent=2))


if __name__ == "__main__":
    main()
