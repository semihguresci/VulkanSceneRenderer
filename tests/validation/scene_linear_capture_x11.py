"""Native X11 visibility controls for the scene-linear capture regression."""

import ctypes as ct
import time


Display = ct.c_void_p
Xid = ct.c_ulong
Bool = ct.c_int
CARDINAL = 6
IS_VIEWABLE = 2
SUBSTRUCTURE_REDIRECT_MASK = 1 << 20
BAD_WINDOW = 3
CLIENT_MESSAGE = 33
Z_PIXMAP = 2
SHAPE_BOUNDING = 0
SHAPE_SET = 0
UNSORTED = 0


class WindowAttributes(ct.Structure):
    _fields_ = [
        ("x", ct.c_int), ("y", ct.c_int), ("width", ct.c_int), ("height", ct.c_int),
        ("border_width", ct.c_int), ("depth", ct.c_int), ("visual", ct.c_void_p),
        ("root", Xid), ("window_class", ct.c_int), ("bit_gravity", ct.c_int),
        ("win_gravity", ct.c_int), ("backing_store", ct.c_int), ("backing_planes", ct.c_ulong),
        ("backing_pixel", ct.c_ulong), ("save_under", Bool), ("colormap", Xid),
        ("map_installed", Bool), ("map_state", ct.c_int), ("all_event_masks", ct.c_long),
        ("your_event_mask", ct.c_long), ("do_not_propagate_mask", ct.c_long),
        ("override_redirect", Bool), ("screen", ct.c_void_p),
    ]


class ClientMessage(ct.Structure):
    _fields_ = [("type", ct.c_int), ("serial", ct.c_ulong), ("send_event", Bool),
                ("display", Display), ("window", Xid), ("message_type", Xid),
                ("format", ct.c_int), ("data", ct.c_long * 5)]


class XEvent(ct.Union):
    _fields_ = [("client", ClientMessage), ("padding", ct.c_long * 24)]


class XError(ct.Structure):
    _fields_ = [("type", ct.c_int), ("display", Display), ("resource", Xid),
                ("serial", ct.c_ulong), ("code", ct.c_ubyte),
                ("request", ct.c_ubyte), ("minor", ct.c_ubyte)]


class XRectangle(ct.Structure):
    _fields_ = [("x", ct.c_short), ("y", ct.c_short),
                ("width", ct.c_ushort), ("height", ct.c_ushort)]


ErrorHandler = ct.CFUNCTYPE(ct.c_int, Display, ct.POINTER(XError))


def bind(library, name, result, *arguments):
    function = getattr(library, name)
    function.restype = result
    function.argtypes = arguments
    return function


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


class X11Desktop:
    """Operate on the test renderer and occluder in a private X11 desktop without a window manager."""

    wsi = "X11"

    def __init__(self, width, height, *, window_origin=None, monitor_edge=False):
        self.width, self.height = width, height
        self.display = None
        self.cover = None
        self._errors = []
        self._x = ct.CDLL("libX11.so.6")
        self._bind_xlib()
        self.display = self._x.XOpenDisplay(None)
        require(self.display, "Could not open X11 DISPLAY for the capture test")
        self._handler = ErrorHandler(self._on_error)
        self._previous_handler = self._x.XSetErrorHandler(ct.cast(self._handler, ct.c_void_p))
        try:
            screen = self._x.XDefaultScreen(self.display)
            self.root = self._x.XDefaultRootWindow(self.display)
            root = self._attributes(self.root)
            require(not (root.all_event_masks & SUBSTRUCTURE_REDIRECT_MASK),
                    "The X11 capture test requires a private display without a window manager")
            self.screen_width, self.screen_height = root.width, root.height
            require(2 <= width <= root.width and 2 <= height <= root.height,
                    "The requested renderer extent must fit entirely on the X11 screen")
            self.origin = window_origin if window_origin is not None else (
                (root.width - width) // 2, (root.height - height) // 2)
            x, y = self.origin
            require(0 <= x <= root.width - width and 0 <= y <= root.height - height,
                    "The initial renderer origin must leave the full client extent on screen")

            self.pid_atom = self._atom(b"_NET_WM_PID")
            self.protocols_atom = self._atom(b"WM_PROTOCOLS")
            self.delete_atom = self._atom(b"WM_DELETE_WINDOW")
            self.black = self._x.XBlackPixel(self.display, screen)
            self.cover = self._x.XCreateSimpleWindow(self.display, self.root, 0, 0, 1, 1, 0,
                                                     self.black, self.black)
            require(self.cover, "Could not create the X11 test occluder")
            self._shape = self._bind_shape()
            self.states = ("visible", "covered")
            if self._shape:
                self.states += ("cropped",)
            self.states += ("hidden",)
            if monitor_edge:
                self.states += ("partially-offscreen",)
            self.states += ("restored",)
            self._sync()
        except BaseException:
            self.close()
            raise

    def _bind_xlib(self):
        i, u, p = ct.c_int, ct.c_uint, ct.c_void_p
        pi, pwin = ct.POINTER(i), ct.POINTER(Xid)
        x = self._x
        bind(x, "XOpenDisplay", Display, ct.c_char_p)
        bind(x, "XCloseDisplay", i, Display)
        bind(x, "XDefaultScreen", i, Display)
        bind(x, "XDefaultRootWindow", Xid, Display)
        bind(x, "XGetWindowAttributes", i, Display, Xid, ct.POINTER(WindowAttributes))
        bind(x, "XQueryTree", i, Display, Xid, pwin, pwin, ct.POINTER(pwin), ct.POINTER(u))
        bind(x, "XInternAtom", Xid, Display, ct.c_char_p, Bool)
        bind(x, "XGetWindowProperty", i, Display, Xid, Xid, ct.c_long, ct.c_long, Bool, Xid,
             pwin, pi, pwin, pwin, ct.POINTER(p))
        bind(x, "XFetchName", i, Display, Xid, ct.POINTER(p))
        bind(x, "XFree", i, p)
        bind(x, "XBlackPixel", ct.c_ulong, Display, i)
        bind(x, "XCreateSimpleWindow", Xid, Display, Xid, i, i, u, u, u, ct.c_ulong, ct.c_ulong)
        for name in ("XMapRaised", "XUnmapWindow", "XDestroyWindow", "XClearWindow"):
            bind(x, name, i, Display, Xid)
        bind(x, "XMoveWindow", i, Display, Xid, i, i)
        bind(x, "XMoveResizeWindow", i, Display, Xid, i, i, u, u)
        bind(x, "XTranslateCoordinates", Bool, Display, Xid, Xid, i, i, pi, pi, pwin)
        bind(x, "XGetImage", p, Display, Xid, i, i, u, u, ct.c_ulong, i)
        bind(x, "XGetPixel", ct.c_ulong, p, i, i)
        bind(x, "XDestroyImage", i, p)
        bind(x, "XGetWMProtocols", i, Display, Xid, ct.POINTER(pwin), pi)
        bind(x, "XSendEvent", i, Display, Xid, Bool, ct.c_long, ct.POINTER(XEvent))
        bind(x, "XSync", i, Display, Bool)
        bind(x, "XSetErrorHandler", p, p)

    def _bind_shape(self):
        try:
            shape = ct.CDLL("libXext.so.6")
        except OSError:
            return None
        pi = ct.POINTER(ct.c_int)
        bind(shape, "XShapeQueryExtension", Bool, Display, pi, pi)
        event, error = ct.c_int(), ct.c_int()
        if not shape.XShapeQueryExtension(self.display, ct.byref(event), ct.byref(error)):
            return None
        bind(shape, "XShapeCombineRectangles", None, Display, Xid, ct.c_int, ct.c_int, ct.c_int,
             ct.POINTER(XRectangle), ct.c_int, ct.c_int, ct.c_int)
        bind(shape, "XShapeCombineMask", None, Display, Xid, ct.c_int, ct.c_int, ct.c_int, Xid, ct.c_int)
        bind(shape, "XShapeGetRectangles", ct.POINTER(XRectangle), Display, Xid, ct.c_int, pi, pi)
        return shape

    def _on_error(self, display, event):
        if display == self.display:
            error = event.contents
            self._errors.append((error.code, error.request, error.minor, error.resource))
        elif self._previous_handler:
            return ErrorHandler(self._previous_handler)(display, event)
        return 0

    def _sync(self, *, allow_bad_window=False):
        self._x.XSync(self.display, False)
        errors, self._errors = self._errors, []
        if allow_bad_window:
            errors = [error for error in errors if error[0] != BAD_WINDOW]
        require(not errors, f"X11 request failed (error, request, minor, resource): {errors}")

    def _atom(self, name):
        return self._x.XInternAtom(self.display, name, False)

    def _children(self):
        root, parent, count = Xid(), Xid(), ct.c_uint()
        children = ct.POINTER(Xid)()
        require(self._x.XQueryTree(self.display, self.root, ct.byref(root), ct.byref(parent),
                                   ct.byref(children), ct.byref(count)), "Could not query the X11 root window")
        try:
            return tuple(children[index] for index in range(count.value))
        finally:
            if children:
                self._x.XFree(children)

    def _pid(self, window):
        kind, items, left = Xid(), Xid(), Xid()
        form, data = ct.c_int(), ct.c_void_p()
        status = self._x.XGetWindowProperty(self.display, window, self.pid_atom, 0, 1, False, CARDINAL,
                                            ct.byref(kind), ct.byref(form), ct.byref(items),
                                            ct.byref(left), ct.byref(data))
        try:
            if status == 0 and data and kind.value == CARDINAL and form.value == 32 and items.value == 1 and not left.value:
                # Xlib returns protocol format-32 values in C longs, including on LP64.
                return ct.cast(data, ct.POINTER(ct.c_ulong))[0]
        finally:
            if data:
                self._x.XFree(data)
        return None

    def _title(self, window):
        data = ct.c_void_p()
        found = self._x.XFetchName(self.display, window, ct.byref(data))
        try:
            return ct.string_at(data) if found and data else None
        finally:
            if data:
                self._x.XFree(data)

    def find(self, pid):
        matches = [window for window in self._children()
                   if self._pid(window) == pid and self._title(window) == b"VulkanSceneRenderer"]
        # A root child may disappear between querying the tree and its properties.
        self._sync(allow_bad_window=True)
        require(len(matches) <= 1, f"Multiple renderer windows belong to process {pid}")
        return matches[0] if matches else None

    def _attributes(self, window):
        attributes = WindowAttributes()
        require(self._x.XGetWindowAttributes(self.display, window, ct.byref(attributes)),
                f"Could not query X11 window {window:#x}")
        return attributes

    def _translate(self, source, destination, x, y):
        tx, ty, child = ct.c_int(), ct.c_int(), Xid()
        require(self._x.XTranslateCoordinates(self.display, source, destination, x, y,
                                              ct.byref(tx), ct.byref(ty), ct.byref(child)),
                "The renderer window is on a different X11 screen")
        return tx.value, ty.value, child.value

    def _rect(self, window):
        attributes = self._attributes(window)
        x, y, _ = self._translate(window, self.root, 0, 0)
        return [x, y, attributes.width, attributes.height], attributes.map_state == IS_VIEWABLE

    def _shape_rectangles(self, window):
        count, ordering = ct.c_int(), ct.c_int()
        rectangles = self._shape.XShapeGetRectangles(self.display, window, SHAPE_BOUNDING,
                                                     ct.byref(count), ct.byref(ordering))
        require(rectangles, "Could not measure the renderer's X11 bounding shape")
        try:
            return [[entry.x, entry.y, entry.width, entry.height] for entry in rectangles[:count.value]]
        finally:
            self._x.XFree(rectangles)

    def apply(self, window, state):
        require(state in self.states, f"Unknown X11 test desktop state {state!r}")
        rect, _ = self._rect(window)
        x, y, width, height = rect
        require((width, height) == (self.width, self.height), "Renderer client size differs from the capture extent")
        if state != "covered":
            self._x.XUnmapWindow(self.display, self.cover)
        if self._shape:
            if state == "cropped":
                shape = XRectangle(0, 0, width // 2, height)
                self._shape.XShapeCombineRectangles(self.display, window, SHAPE_BOUNDING, 0, 0,
                                                    ct.byref(shape), 1, SHAPE_SET, UNSORTED)
            else:
                self._shape.XShapeCombineMask(self.display, window, SHAPE_BOUNDING, 0, 0, 0, SHAPE_SET)
        if state in ("visible", "restored", "partially-offscreen"):
            target_x, target_y = self.origin
            if state == "partially-offscreen":
                target_x = self.screen_width - width // 2
            self._x.XMoveWindow(self.display, window, target_x, target_y)
            self._x.XMapRaised(self.display, window)
        elif state == "hidden":
            self._x.XUnmapWindow(self.display, window)
        elif state == "covered":
            self._x.XMoveResizeWindow(self.display, self.cover, x + width // 2, y, width - width // 2, height)
            self._x.XMapRaised(self.display, self.cover)
            self._x.XClearWindow(self.display, self.cover)
        self._sync()
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if self.observe(window, state) is not None:
                return
            time.sleep(.05)
        raise RuntimeError(f"Could not establish {state} on the X11 capture window: {self._rect(window)}")

    def _screen_pixel(self, x, y):
        image = self._x.XGetImage(self.display, self.root, x, y, 1, 1, ct.c_ulong(-1).value, Z_PIXMAP)
        require(image, f"Could not read the X11 root pixel at {(x, y)}")
        try:
            return self._x.XGetPixel(image, 0, 0)
        finally:
            self._x.XDestroyImage(image)

    def observe(self, window, state):
        require(state in self.states, f"Unknown X11 test desktop state {state!r}")
        rect, visible = self._rect(window)
        x, y, width, height = rect
        require((width, height) == (self.width, self.height), "The X11 capture window changed extent")
        points = [(x + width * column // 4, y + height * row // 4)
                  for column in (1, 3) for row in (1, 2, 3)]
        on_screen = [0 <= px < self.screen_width and 0 <= py < self.screen_height for px, py in points]
        # TranslateCoords returns the topmost mapped child at each in-screen
        # root coordinate, including the effect of the child's bounding shape.
        owners = [self._translate(self.root, self.root, px, py)[2] if inside else 0
                  for (px, py), inside in zip(points, on_screen, strict=True)]
        region = None
        if self._shape:
            rectangles = self._shape_rectangles(window)
            bounds = [0, 0, width // 2 if state == "cropped" else width, height]
            if rectangles != [bounds]:
                return None
            if state == "cropped":
                region = bounds

        expected = {
            "visible": [window] * 6,
            "restored": [window] * 6,
            "covered": [window] * 3 + [self.cover] * 3,
            "cropped": [window] * 3 + [0] * 3,
            "hidden": [0] * 6,
            "partially-offscreen": [window] * 3 + [0] * 3,
        }[state]
        expected_screen = [True] * 3 + [False] * 3 if state == "partially-offscreen" else [True] * 6
        if visible != (state != "hidden") or owners != expected or on_screen != expected_screen:
            return None

        evidence = {"clientRect": rect, "windowVisible": visible, "windowRegion": region,
                    "clientProbeOwners": ["renderer" if owner == window else "cover" if owner == self.cover
                                          else "other" for owner in owners]}
        if state == "cropped":
            evidence["visibleClientWidth"] = region[2]
        if state == "partially-offscreen":
            if x + width // 2 != self.screen_width:
                return None
            evidence.update(screenRight=self.screen_width, clientProbeOnScreen=on_screen)
        if state == "covered":
            cover, cover_visible = self._rect(self.cover)
            colors = [self._screen_pixel(px, py) for px, py in points[3:]]
            if not cover_visible or cover != [x + width // 2, y, width - width // 2, height] or colors != [self.black] * 3:
                return None
            evidence.update(coverRect=[cover[0], cover[1], cover[0] + cover[2], cover[1] + cover[3]],
                            coveredDesktopColors=colors)
        return evidence

    def finish(self, window):
        self._x.XUnmapWindow(self.display, self.cover)
        if window:
            protocols, count = ct.POINTER(Xid)(), ct.c_int()
            found = self._x.XGetWMProtocols(self.display, window, ct.byref(protocols), ct.byref(count))
            try:
                accepts_delete = found and self.delete_atom in protocols[:count.value]
            finally:
                if protocols:
                    self._x.XFree(protocols)
            if accepts_delete:
                event = XEvent()
                event.client = ClientMessage(type=CLIENT_MESSAGE, display=self.display, window=window,
                                             message_type=self.protocols_atom, format=32)
                event.client.data[0] = self.delete_atom
                require(self._x.XSendEvent(self.display, window, False, 0, ct.byref(event)),
                        "Could not send WM_DELETE_WINDOW to the test renderer")
            elif not self._errors:
                raise RuntimeError("The X11 test renderer does not advertise WM_DELETE_WINDOW")
        self._sync(allow_bad_window=True)

    def close(self):
        if self.display:
            try:
                if self.cover:
                    self._x.XDestroyWindow(self.display, self.cover)
                self._x.XCloseDisplay(self.display)
            finally:
                self.display = None
                self.cover = None
                self._x.XSetErrorHandler(self._previous_handler)
