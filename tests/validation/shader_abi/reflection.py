"""Read the subset of Slang 1.1 and SPIR-V 1.6 used by the raster ABI inventory.

Slang supplies source names, sizes and alignments. Follow the actual entry
point's SPIR-V variable and type IDs for physical layout and descriptor facts.
A live block qualifies its entire declared layout, including unused members
that survive compilation. This reader does not infer individual field reads.
"""

import struct


# SPIR-V core instruction, decoration and storage class numbers.
OP_NAME, OP_MEMBER_NAME, OP_ENTRY_POINT = 5, 6, 15
INT, FLOAT, VECTOR, MATRIX, IMAGE, SAMPLER = 21, 22, 23, 24, 25, 26
ARRAY, RUNTIME_ARRAY, STRUCT, POINTER = 28, 29, 30, 32
CONSTANT, VARIABLE, DECORATE, MEMBER_DECORATE = 43, 59, 71, 72
BLOCK, ROW_MAJOR, COL_MAJOR, ARRAY_STRIDE, MATRIX_STRIDE = 2, 4, 5, 6, 7
BINDING, DESCRIPTOR_SET, OFFSET = 33, 34, 35
UNIFORM_CONSTANT, UNIFORM, PUSH_CONSTANT, STORAGE_BUFFER, PHYSICAL = 0, 2, 9, 12, 5349


def _check(fact, expected, actual):
    if type(expected) is not type(actual) or expected != actual:
        raise ValueError(f"{fact}: expected {expected!r}, got {actual!r}")


def _literal(words):
    raw = struct.pack(f"<{len(words)}I", *words)
    end = raw.index(b"\0")
    return raw[:end].decode("utf-8"), end // 4 + 1


def _unique(items):
    result = {}
    for item in items:
        name = item["name"]
        if not isinstance(name, str) or not name or name in result:
            raise ValueError(f"invalid or duplicate reflection name {name!r}")
        result[name] = item
    return result


def _uniform(layout):
    [size] = layout["sizes"]
    _check("layout category", "uniform", size["kind"])
    value, alignment = size["value"], size["alignment"]
    if (type(value) is not int or value <= 0 or type(alignment) is not int
            or alignment <= 0 or alignment & (alignment - 1)):
        raise ValueError(f"invalid uniform size {value} or alignment {alignment}")
    return value, alignment


class _Spirv:
    """Small declaration reader. Binary validation remains spirv-val's job."""

    def __init__(self, data, entry, stage):
        words = struct.unpack(f"<{len(data) // 4}I", data)
        _check("SPIR-V magic and version", (0x07230203, 0x00010600), words[:2])
        self.names, self.members, self.types, self.constants, self.decorations = {}, {}, {}, {}, {}
        variables, interface = {}, None
        index = 5
        while index < len(words):
            count, opcode = divmod(words[index], 65536)
            if not count or index + count > len(words):
                raise ValueError(f"invalid SPIR-V instruction at word {index}")
            args = words[index + 1:index + count]
            index += count
            if opcode == OP_ENTRY_POINT:
                name, length = _literal(args[2:])
                if interface is not None:
                    raise ValueError("expected a single SPIR-V entry point")
                _check("SPIR-V entry", entry, name)
                _check("SPIR-V stage", {"vertex": 0, "fragment": 4}[stage], args[0])
                interface = set(args[2 + length:])
            elif opcode == OP_NAME:
                self.names[args[0]] = _literal(args[1:])[0]
            elif opcode == OP_MEMBER_NAME:
                self.members[args[:2]] = _literal(args[2:])[0]
            elif opcode in (DECORATE, MEMBER_DECORATE):
                n = 2 if opcode == DECORATE else 3
                if args[n - 1] in (BLOCK, ROW_MAJOR, COL_MAJOR, ARRAY_STRIDE,
                                    MATRIX_STRIDE, BINDING, DESCRIPTOR_SET, OFFSET):
                    if args[:n] in self.decorations:
                        raise ValueError(f"duplicate SPIR-V decoration {args[:n]}")
                    self.decorations[args[:n]] = args[n:]
            elif INT <= opcode <= POINTER:
                self.types[args[0]] = (opcode, *args[1:])
            elif opcode == CONSTANT and len(args) == 3:
                self.constants[args[1]] = args[2]
            elif opcode == VARIABLE and args[2] in (UNIFORM_CONSTANT, UNIFORM, PUSH_CONSTANT, STORAGE_BUFFER):
                variables[args[1]] = args[0], args[2]

        if interface is None:
            raise ValueError("missing SPIR-V entry point")
        self.resources = {}
        for var in interface.intersection(variables):
            name = self.names[var]
            if name in self.resources:
                raise ValueError(f"duplicate SPIR-V resource {name}")
            pointer, declared_storage = variables[var]
            op, storage, target = self.types[pointer]
            _check(f"{name} SPIR-V variable type", POINTER, op)
            _check(f"{name} SPIR-V storage class", declared_storage, storage)
            self.resources[name] = var, storage, target

    def _value(self, key, kind):
        if (*key, kind) not in self.decorations:
            labels = {BINDING: "Binding", DESCRIPTOR_SET: "DescriptorSet", OFFSET: "Offset",
                      ARRAY_STRIDE: "ArrayStride", MATRIX_STRIDE: "MatrixStride"}
            raise ValueError(f"missing SPIR-V {labels[kind]}")
        [value] = self.decorations[(*key, kind)]
        return value

    def _scalar(self, type_id):
        return {(FLOAT, 32): "float32", (INT, 32, 0): "uint32", (INT, 32, 1): "int32"}[self.types[type_id]]

    def _leaf(self, layout, type_id, member):
        kind = layout["kind"]
        op, *args = self.types[type_id]
        if kind == "array":
            # Slang wraps a std140 array in a one-member struct at offset zero.
            if op == STRUCT:
                [array] = args
                _check("array wrapper offset", 0, self._value((type_id, 0), OFFSET))
                type_id = array
                op, *args = self.types[type_id]
            _check("SPIR-V fixed array", ARRAY, op)
            count = self.constants[args[1]]
            stride = self._value((type_id,), ARRAY_STRIDE)
            _check("arrayCount", count, layout["elementCount"])
            _check("arrayStride", stride, layout["uniformStride"])
            element = self._leaf(layout["elementType"], args[0], member)
            if "arrayStride" in element:
                # Preserve inner dimensions. A nested array can have the same
                # byte size as a flat array without the same element layout.
                element = {"element": element}
            return dict(element, arrayCount=count, arrayStride=stride, size=count * stride)
        if kind == "pointer":
            _check("SPIR-V device pointer", (POINTER, PHYSICAL), (op, args[0]))
            _check("pointee", self._scalar(args[1]), {"float": "float32", "uint": "uint32"}[layout["valueType"]])
            return dict(type="uint64", size=8)
        if kind == "scalar":
            _check("scalar type", self._scalar(type_id), layout["scalarType"])
            return dict(type=layout["scalarType"], size=4)
        if kind not in ("matrix", "vector"):
            raise ValueError(f"unsupported member kind {kind!r}")
        scalar = layout["elementType"]["scalarType"]
        if kind == "vector":
            _check("SPIR-V vector", VECTOR, op)
            _check("components", args[1], layout["elementCount"])
            _check("scalar type", self._scalar(args[0]), scalar)
            return dict(type=scalar, components=args[1], size=args[1] * 4)

        # Slang represents a source matrix as its transpose in SPIR-V.
        # RowMajor on this physical type means a column-major host upload.
        _check("SPIR-V matrix", MATRIX, op)
        vector, scalar_id, columns = self.types[args[0]]
        _check("SPIR-V matrix vector", VECTOR, vector)
        _check("scalar type", self._scalar(scalar_id), scalar)
        rows = args[1]
        _check("rows", rows, layout["rowCount"])
        _check("columns", columns, layout["columnCount"])
        orders = [name for key, name in ((ROW_MAJOR, "column"), (COL_MAJOR, "row"))
                  if (*member, key) in self.decorations]
        if len(orders) != 1:
            raise ValueError(f"expected a single matrix major order, got {orders}")
        major = orders[0]
        stride = self._value(member, MATRIX_STRIDE)
        return dict(type=scalar, rows=rows, columns=columns, matrixStride=stride,
                    major=major, size=stride * (columns if major == "column" else rows))

    def _block(self, layout, type_id):
        _check("block kind", "struct", layout["kind"])
        size, alignment = _uniform(layout)
        op, *ids = self.types[type_id]
        _check("SPIR-V block", STRUCT, op)
        fields = _unique(layout["fields"])
        _check("member count", len(ids), len(fields))
        members = {}
        for index, (name, field) in enumerate(fields.items()):
            member = type_id, index
            try:
                binding, value = field["binding"], field["type"]
                _check("member name", self.members[member], name)
                _check("binding kind", "uniform", binding["kind"])
                offset = self._value(member, OFFSET)
                _check("offset", offset, binding["offset"])
                field_size, field_alignment = _uniform(value)
                _check("size", field_size, binding["size"])
                if offset % field_alignment or offset + field_size > size:
                    raise ValueError(f"offset {offset}, size {field_size} incompatible with "
                                     f"alignment {field_alignment} or block size {size}")
                if value["kind"] == "struct":
                    nested = self._block(value, ids[index])
                    for path, leaf in nested["members"].items():
                        members[f"{name}.{path}"] = dict(leaf, offset=offset + leaf["offset"])
                else:
                    leaf = self._leaf(value, ids[index], member)
                    if "arrayStride" in leaf:
                        _check("arrayStride", leaf["arrayStride"], binding["elementStride"])
                    _check("size", leaf["size"], field_size)
                    members[name] = dict(leaf, offset=offset)
            except (KeyError, TypeError, IndexError, ValueError) as error:
                raise ValueError(f"member {name}: {error}") from error
        return dict(name=layout["name"], size=size, alignment=alignment, members=members)

    def descriptor(self, param, expand):
        binding, layout = param["binding"], param["type"]
        var, storage, target = self.resources[param["name"]]
        if binding["kind"] == "pushConstantBuffer":
            _check("push storage", PUSH_CONSTANT, storage)
            record = {"type": "pushConstant"}
        else:
            _check("binding kind", "descriptorTableSlot", binding["kind"])
            slot = self._value((var,), BINDING)
            space = self._value((var,), DESCRIPTOR_SET)
            _check("binding", slot, binding["index"])
            _check("set", space, binding.get("space", 0))
            count = 1
            if layout["kind"] == "array":
                op, *args = self.types[target]
                if op not in (ARRAY, RUNTIME_ARRAY):
                    raise ValueError(f"expected SPIR-V descriptor array, got opcode {op}")
                count = 0 if op == RUNTIME_ARRAY else self.constants[args[1]]
                _check("descriptor count", count, layout["elementCount"])
                target, layout = args[0], layout["elementType"]
            record = dict(set=space, binding=slot, count=count)

        kind = layout["kind"]
        shape = layout.get("baseShape")
        op, *args = self.types[target]
        if storage == UNIFORM_CONSTANT:
            if kind == "samplerState":
                _check("SPIR-V sampler", SAMPLER, op)
                return dict(record, type="sampler")
            if kind != "resource" or shape not in ("texture2D", "textureCube"):
                raise ValueError(f"unsupported descriptor {kind}/{shape}")
            _check("SPIR-V image", IMAGE, op)
            _check("image dimension", {"texture2D": 1, "textureCube": 3}[shape], args[1])
            _check("image array", layout.get("array", False), bool(args[3]))
            _check("multisample", layout.get("multisample", False), bool(args[4]))
            access = layout.get("access", "read")
            _check("image access", {"read": 1, "readWrite": 2}[access], args[5])
            return dict(record, type="sampledImage" if access == "read" else "storageImage")

        _check("SPIR-V block decoration", (), self.decorations.get((target, BLOCK)))
        if storage == STORAGE_BUFFER:
            _check("resource type", ("resource", "structuredBuffer"), (kind, shape))
            _check("SPIR-V storage block", STRUCT, op)
            [array] = args
            _check("buffer offset", 0, self._value((target, 0), OFFSET))
            op, target = self.types[array]
            _check("structured buffer array", RUNTIME_ARRAY, op)
            element = layout["resultType"]
            record.update(type="storageBuffer", arrayStride=self._value((array,), ARRAY_STRIDE))
        elif storage in (UNIFORM, PUSH_CONSTANT):
            _check("resource type", "constantBuffer", kind)
            element = layout["elementType"]
            size, _ = _uniform(element)
            placement = layout["elementVarLayout"]["binding"]
            _check("block size", size, placement["size"])
            _check("block offset", 0, placement["offset"])
            if storage == PUSH_CONSTANT:
                record.update(size=size, offset=placement["offset"])
            else:
                record.update(type="uniformBuffer")
        else:
            raise ValueError(f"unsupported storage class {storage}")
        if expand:
            record["block"] = self._block(element, target)
            if kind == "constantBuffer" and layout["elementVarLayout"]["type"] != element:
                raise ValueError("conflicting Slang elementType and elementVarLayout.type")
        return record


def reflect(reflection: dict, spirv: bytes, entry: str, stage: str, blocks: set[str]) -> dict:
    """Return all active descriptors and pushes. Expand only inventoried layouts."""
    context = f"{stage} {entry}"
    try:
        _check("Slang reflection version", "1.1", reflection["version"])
        [point] = reflection["entryPoints"]
        _check("entry", entry, point["name"])
        _check("stage", stage, point["stage"])
        params = _unique(reflection["parameters"])
        bindings = _unique(point["bindings"])
        _check("entry parameters", sorted(params), sorted(bindings))
        module = _Spirv(spirv, entry, stage)
        result = {}
        for name, param in params.items():
            context = f"{stage} {entry} {name}"
            binding = dict(bindings[name]["binding"])
            active = name in module.resources
            # Slang omits 'used' for push constants, even for an optimized-out pc.
            if binding["kind"] != "pushConstantBuffer" or "used" in binding:
                _check("used", int(active), binding.pop("used"))
            _check("entry binding", param["binding"], binding)
            if active:
                result[name] = module.descriptor(param, name in blocks)
        if extra := module.resources.keys() - params.keys():
            raise ValueError(f"unreflected SPIR-V resources {sorted(extra)}")
        return result
    except (KeyError, IndexError, TypeError, ValueError, struct.error) as error:
        raise ValueError(f"{context}: invalid or unsupported reflection: {error}") from error
