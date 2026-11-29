"""Compare the authored USD collider triangles with the native ray witnesses."""

import math

from robotics_usd_roundtrip import check_vector, mesh_triangles, require


def verify_collider_rays(stage, collider_paths, rays):
    """Cast finite, front-face rays through the fixture's metre-scale stage."""
    from pxr import Gf, UsdGeom

    transforms = UsdGeom.XformCache()
    triangles = []
    for source_id, path in collider_paths.items():
        prim = stage.GetPrimAtPath(path)
        require(prim and prim.IsA(UsdGeom.Mesh), f"{path} is not a USD collider mesh")
        mesh, vertices, indices = mesh_triangles(prim, transforms)
        require(mesh.GetOrientationAttr().Get() == UsdGeom.Tokens.rightHanded,
                f"{path} collider must use right-handed triangle winding")
        for face in range(len(indices) // 3):
            a, b, c = (vertices[index] for index in indices[3 * face:3 * face + 3])
            normal = Gf.Cross(b - a, c - a)
            length = normal.GetLength()
            require(math.isfinite(length) and length > 0., f"{path} collider has an invalid triangle at face {face}")
            triangles.append((source_id, str(path), face, (a, b, c), normal / length))

    measured = []
    for witness in rays:
        name = witness["name"]
        label = f"OpenUSD collider ray {name}"
        origin = Gf.Vec3d(*witness["originMeters"])
        direction = Gf.Vec3d(*witness["direction"])
        require(math.isclose(direction.GetLength(), 1., rel_tol=0., abs_tol=1e-9),
                f"{label} must have a unit direction for metric distance")
        ray = Gf.Ray(origin, direction)
        nearest = None
        max_distance = witness["maxDistanceMeters"]
        for source_id, path, face, points, normal in triangles:
            intersects, distance, _, front_facing = ray.Intersect(*points)
            if intersects and front_facing and 0. <= distance <= max_distance:
                if nearest is None or distance < nearest[0]:
                    nearest = (distance, source_id, path, face, normal)

        expected_id = witness["sourceId"]
        expected_path = str(collider_paths[expected_id]) if expected_id is not None else None
        actual_path = nearest[2] if nearest is not None else None
        require(actual_path == expected_path,
                f"{label}: expected {expected_path or 'a miss'}, got {actual_path or 'a miss'}")
        if nearest is None:
            measured.append({"name": name, "sourceId": None, "colliderPath": None, "faceIndex": None,
                             "distanceMeters": None, "positionMeters": None, "normalWorld": None})
            continue

        distance, source_id, path, face, normal = nearest
        position = ray.GetPoint(distance)
        expected_distance = witness["distanceMeters"]
        check_vector((distance,), (expected_distance,), f"{label} distance at {path}")
        check_vector(position, ray.GetPoint(expected_distance), f"{label} position at {path}")
        check_vector(normal, witness["normalWorld"], f"{label} normal at {path}")
        measured.append({"name": name, "sourceId": source_id, "colliderPath": path, "faceIndex": face,
                         "distanceMeters": distance, "positionMeters": list(position), "normalWorld": list(normal)})
    return measured
