"""Interpret the reviewed external tag schema used by the installer."""

from dataclasses import dataclass
import json
import re


# Sizes are bytes per value, including composite numeric values.
_PRIMITIVE_WIDTHS = {
    name: width
    for width, names in (
        (1, "int8 uint8"),
        (2, "int16 uint16 Index"),
        (4, "int32 uint32 float Angle Fraction TagID TagFourCC Pointer ColorARGBInt Point2DInt ScenarioScriptNodeValue"),
        (8, "Point2D Vector2D Euler2D Rectangle2D"),
        (12, "Point3D Vector3D Euler3D ColorRGB Plane2D"),
        (16, "ColorARGB Quaternion Plane3D"),
        (32, "TagString"),
        (36, "Matrix"),
    )
    for name in names.split()
}
_REFERENCE_WIDTHS = {"TagDataOffset": 20, "TagDependency": 16, "TagReflexive": 12}
_CLASS_CODES = re.compile(rb"\bTAG_FOURCC_([A-Z_]+)\s*=\s*(0x[0-9a-fA-F]+)")


@dataclass(frozen=True)
class LayoutField:
    name: str
    type: str
    kind: str
    size: int
    count: int
    struct: str | None
    raw: dict


class TagLayouts:
    def __init__(self, schema_files, fourcc_header):
        by_kind = {"struct": {}, "enum": {}, "bitfield": {}}
        for payload in schema_files:
            for item in json.loads(payload):
                by_kind[item["type"]][item["name"]] = item
        self.structs = by_kind["struct"]
        self.enums = by_kind["enum"]
        self.bitfields = by_kind["bitfield"]
        classes = {item["class"]: name for name, item in self.structs.items() if "class" in item}
        self._root_by_code = {
            int(value, 16): classes.get(name.decode("ascii").lower())
            for name, value in _CLASS_CODES.findall(fourcc_header)
        }
        self._layouts = {}

    def fourcc_struct(self, fourcc):
        return self._root_by_code.get(fourcc)

    def size(self, name):
        return self.structs[name]["size"]

    def fields(self, name):
        if name in self._layouts:
            return self._layouts[name]
        declaration = self.structs[name]
        parent = declaration.get("inherits")
        layout = list(self.fields(parent)) if parent else []
        offset = self.size(parent) if parent else 0
        for item in declaration.get("fields", ()):
            field = self._field(item)
            layout.append((offset, field))
            offset += field.size * field.count
        if offset != declaration["size"]:
            raise ValueError(f"{name} layout occupies {offset} bytes, expected {declaration['size']}")
        self._layouts[name] = tuple(layout)
        return self._layouts[name]

    def _field(self, item):
        field_type = item["type"]
        name = item.get("name", "")
        count = item.get("count", 1)
        if item.get("bounds"):
            count *= 2
        kind, referent = "prim", None
        if field_type == "pad":
            kind, width, count = "pad", item["size"], 1
        elif field_type in _REFERENCE_WIDTHS:
            kind, width, referent = field_type, _REFERENCE_WIDTHS[field_type], item.get("struct")
        elif field_type in _PRIMITIVE_WIDTHS:
            width = _PRIMITIVE_WIDTHS[field_type]
        elif field_type in self.enums:
            width = 2
        elif field_type in self.bitfields:
            width = self.bitfields[field_type]["width"] // 8
        else:
            kind, width, referent = "struct", self.size(field_type), field_type
        return LayoutField(name, field_type, kind, width, count, referent, item)
