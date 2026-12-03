"""Shared project-owned IFC scene and camera for desktop qualification."""

from pathlib import Path


MODEL = Path(__file__).resolve().parents[1] / "fixtures/measurement/ruler-millimetres.ifc"
WINDOW_SIZE = (1440, 1080)
CAMERA_POSITION = (3.6, 2.4, 8)
CAMERA_TARGET = (3.6, 2.4, -2)
CAMERA_FOV = 43
GUID_A = "1AAAAAAAAAAAAAAAAAAAAA"
GUID_B = "2AAAAAAAAAAAAAAAAAAAAA"
B_VERTICES = ((3.5, 0.875, -2), (4.5, 0.875, -2))
