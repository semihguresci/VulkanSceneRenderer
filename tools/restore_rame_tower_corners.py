"""Restore only the 16 unrepresented parapet walls in the Zenodo Rame Tower sample.

The authors' OBJ has already been cut. These open display surfaces are not solids.
Requires IfcOpenShell and NumPy. Neither source file is modified.
"""
import argparse
from collections import defaultdict
import hashlib
from pathlib import Path

import ifcopenshell
from ifcopenshell.util.placement import get_local_placement
import numpy as np


# IFC STEP wall number -> Edificius OBJ entity, by corner in the roof viewpoint.
# These correspondences are specific to https://zenodo.org/records/10937432.
CORNERS = {
    "front left": {228860: 38, 223093: 24, 216315: 49, 216323: 53},
    "front right": {227913: 7, 227921: 25, 225099: 1, 221318: 16},
    "back left": {207728: 64, 232168: 28, 232160: 27, 234539: 30},
    "back right": {165622: 77, 162112: 84, 166445: 80, 166683: 79},
}
IFC_HASH = "70061585e5cd3ec920f56fc5068dd883b145d31d182e50a5b580d6b3d60487e4"
OBJ_HASH = "abc445308d62d012a632c980a8134a851df7970d0c49d18af684d74129ef0aef"


def verified(path, digest):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"{path} does not match the published Rame Tower pair")
    return data


def obj_faces(data):
    vertices = [None]  # OBJ indices start at one
    faces = {f"Entity_{n}_Mesh_0": [] for group in CORNERS.values() for n in group.values()}
    target = None
    for line in data.decode("latin-1").splitlines():
        if line.startswith("o "):
            target = faces.get(line.split()[1])
        elif line.startswith("v "):
            x, y, z = map(float, line.split()[1:])
            vertices.append((x, -z, y))  # Edificius Y up to IFC Z up
        elif target is not None and line.startswith("f "):
            target.append([vertices[int(v.split("/")[0])] for v in line.split()[1:]])
    return faces


def connected_sets(model, triangles):
    """Split detached patches on each wall by shared geometric edges."""
    points = {}
    faces = []
    edges = defaultdict(list)
    neighbours = defaultdict(set)
    for index, triangle in enumerate(triangles):
        loop = []
        for vertex in triangle:
            key = tuple(vertex.tolist())
            if key not in points:
                points[key] = model.createIfcCartesianPoint(key)
            loop.append(points[key])
        for a, b in zip(loop, loop[1:] + loop[:1]):
            adjacent = edges[tuple(sorted((a.id(), b.id())))]
            for other in adjacent:
                neighbours[other].add(index)
                neighbours[index].add(other)
            adjacent.append(index)
        boundary = model.createIfcFaceOuterBound(model.createIfcPolyLoop(loop), True)
        faces.append(model.createIfcFace([boundary]))
    remaining = set(range(len(faces)))
    while remaining:
        pending = [min(remaining)]
        component = []
        while pending:
            index = pending.pop()
            if index in remaining:
                remaining.remove(index)
                component.append(index)
                pending.extend(neighbours[index] & remaining)
        yield model.createIfcConnectedFaceSet([faces[i] for i in sorted(component)])


def attach(model, wall, mesh):
    if not wall.is_a("IfcWall") or wall.Representation is not None:
        raise ValueError(f"Expected an unrepresented wall at #{wall.id()}")
    placement = get_local_placement(wall.ObjectPlacement)
    triangles = (np.asarray(mesh) - placement[:3, 3]) @ placement[:3, :3]
    if abs(triangles[:, :, 2].min()) > 1e-6:
        raise ValueError(f"OBJ base disagrees with placement of #{wall.id()}")
    surface = model.createIfcFaceBasedSurfaceModel(list(connected_sets(model, triangles)))
    model.createIfcStyledItem(surface, [model.by_id(39)], None)  # adjacent masonry style
    body = model.createIfcShapeRepresentation(model.by_id(23), "Body", "SurfaceModel", [surface])
    wall.Representation = model.createIfcProductDefinitionShape(
        None, "Display surface from the companion OBJ. Not a quantity solid.", [body])
    # The eight crown notches already exist in the OBJ. Keep their placements,
    # GUIDs and void relationships, without asking readers to cut them again.
    for relation in wall.HasOpenings:
        opening = relation.RelatedOpeningElement
        for shape in opening.Representation.Representations:
            if shape.RepresentationIdentifier == "Body":
                if len(model.get_inverse(shape)) != 1:
                    raise ValueError(f"Shared opening representation #{shape.id()}")
                shape.RepresentationIdentifier = "Reference"
    return len(triangles)


def restore(ifc, obj, output):
    if output.exists():
        raise FileExistsError(output)
    original = verified(ifc, IFC_HASH)
    meshes = obj_faces(verified(obj, OBJ_HASH))
    model = ifcopenshell.file.from_string(original.decode("ascii"))
    for name, group in CORNERS.items():
        total = sum(attach(model, model.by_id(wall), meshes[f"Entity_{n}_Mesh_0"])
                    for wall, n in group.items())
        print(f"{name} - {len(group)} walls - {total} triangles")
    model.header.file_name.name = output.name
    model.header.file_description.description = (
        "Rame Tower display copy with 16 OBJ wall surfaces. Source doi:10.5281/zenodo.10937432",
        "Josefina Garcia-Leon, Patrizia Murrieri and Manuel Torres Picazo. CC BY 4.0",)
    with output.open("xb") as stream:
        stream.write(model.to_string().encode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ifc", type=Path)
    parser.add_argument("obj", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    restore(args.ifc, args.obj, args.output)
