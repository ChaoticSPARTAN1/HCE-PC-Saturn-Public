"""Retain source-authoritative Warthog chassis and authored driver bindings."""
import hashlib
import json
import math
import os
import struct

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_runtime import NTSC_TICKS
from .map_runtime_vehicle import SOURCES
from .pc_cache_reader import PcCacheReader
from .source_catalog import MAPS
from .source_world import fields
from .xiso import _private_output


WARTHOG_VARIANTS = ("HC_WARTHOG_XBOX", "HC_WARTHOG_PC", "HC_ROCKET_WARTHOG")
MODEL_CLASSES = {"mode", "mod2"}
MAX_SOURCE_BYTES = 2 << 20


def _sha(data):
    return hashlib.sha256(data).hexdigest()


class VehicleSource:
    def __init__(self, reader, definitions):
        self.reader = reader
        self.definitions = definitions

    def read(self, address, kind, name, fmt):
        offset, field = fields(self.definitions, kind)[name]
        size = struct.calcsize("<" + fmt)
        if size != field.size * field.count:
            raise SourceError("UNSUPPORTED_FORMAT", "Vehicle tag field layout differs")
        values = struct.unpack("<" + fmt, self.reader.read(address + offset, size))
        if any(isinstance(value,float) and not math.isfinite(value) for value in values):
            raise SourceError("INTEGRITY", "Vehicle source field is non-finite")
        return values[0] if len(values) == 1 else values

    def rows(self, address, kind, name, maximum):
        offset, field = fields(self.definitions, kind)[name]
        stride = self.definitions.size(field.struct)
        count, pointer = self.reader.block(address + offset, stride, maximum=maximum)
        return [(pointer + stride * i, field.struct) for i in range(count)]

    def text(self, address, kind, name):
        return self.read(address, kind, name, "32s").split(b"\0", 1)[0].decode("ascii")

    def tag(self, address, kind, name, classes):
        group, _, _, datum = self.read(address, kind, name, "4I")
        tag = self.reader.tag(datum)
        if not tag or tag.indexed or not tag.address or tag.group_name not in classes or group != tag.group:
            raise SourceError("MISSING_SOURCE", "Vehicle dependency is not a matching original local tag")
        return tag

    def binding(self, tag):
        kind = self.definitions.fourcc_struct(tag.group)
        if not kind:
            raise SourceError("MISSING_SOURCE", "Original vehicle dependency has no reviewed layout")
        return {"datum": tag.datum, "path": tag.name, "class": tag.group_name,
                "root_sha256": _sha(self.reader.read(tag.address, self.definitions.size(kind)))}

    def model_marker(self, model, name):
        kind = self.definitions.fourcc_struct(model.group)
        markers = [row for row in self.rows(model.address, kind, "markers", 512)
                   if self.text(*row, "name") == name]
        if len(markers) != 1:
            raise SourceError("MISSING_SOURCE", "Original Warthog driver marker is missing or ambiguous")
        instances = self.rows(*markers[0], "instances", 32)
        if not instances:
            raise SourceError("MISSING_SOURCE", "Original Warthog driver marker has no instance")
        return [{field: self.read(*instance, field, fmt) for field, fmt in
                 (("region index", "b"), ("permutation index", "b"), ("node index", "B"),
                  ("translation", "3f"), ("rotation", "4f"))} for instance in instances]

    def physics(self, tag):
        root = {name: self.read(tag.address, "Physics", name, fmt) for name, fmt in
                (("radius", "f"), ("mass", "f"), ("center of mass", "3f"), ("gravity scale", "f"),
                 ("ground friction", "f"), ("ground depth", "f"), ("ground damp fraction", "f"),
                 ("water friction", "f"), ("air friction", "f"), ("xx moment", "f"),
                 ("yy moment", "f"), ("zz moment", "f"))}
        points = []
        for point in self.rows(tag.address, "Physics", "mass points", 32):
            values = {name: self.read(*point, name, fmt) for name, fmt in
                      (("powered mass point", "h"), ("model node", "h"), ("flags", "I"),
                       ("mass", "f"), ("position", "3f"), ("forward", "3f"), ("up", "3f"),
                       ("friction type", "H"), ("friction parallel scale", "f"),
                       ("friction perpendicular scale", "f"), ("radius", "f"))}
            if values["radius"] <= 0 or values["mass"] < 0:
                raise SourceError("INTEGRITY", "Original Warthog mass sphere is invalid")
            points.append({"name": self.text(*point, "name"), **values})
        powered = [{"name": self.text(*point, "name"), "flags": self.read(*point, "flags", "I")}
                   for point in self.rows(tag.address, "Physics", "powered mass points", 16)]
        if root["radius"] != -1 or len(points) != 15 or len(powered) != 2:
            raise SourceError("UNSUPPORTED_FORMAT", "Warthog chassis needs another collision representation")
        return {"source": self.binding(tag), "fields": root, "mass_points": points, "powered": powered}

    def vehicle(self, tag, variant):
        base = tag.address, "Vehicle"
        model = self.tag(*base, "model", MODEL_CLASSES)
        phys = self.tag(*base, "physics", {"phys"})
        collision = self.tag(*base, "collision model", {"coll"})
        animation = self.tag(*base, "animation graph", {"antr"})
        acceleration = {name: self.read(*base, name, "f") for name in
                        ("maximum forward speed", "maximum reverse speed", "speed acceleration", "speed deceleration",
                         "maximum left turn", "maximum right turn", "wheel circumference", "turn rate")}
        driver_flag = 1 << self.definitions.bitfields["UnitSeatFlags"]["fields"].index("driver")
        seats = self.rows(*base, "seats", 16)
        drivers = [(index, seat) for index, seat in enumerate(seats) if self.read(*seat,"flags","I") & driver_flag]
        if len(drivers) != 1:
            raise SourceError("UNSUPPORTED_FORMAT", "Original Warthog driver seat is missing or ambiguous")
        seat_index, seat = drivers[0]
        marker = self.text(*seat, "marker name")
        track_tags = [self.tag(*track, "track", {"trak"}) for track in self.rows(*seat,"camera tracks",4)]
        if len(track_tags) != 2 or not marker:
            raise SourceError("UNSUPPORTED_FORMAT", "Original Warthog driver seat camera inventory differs")
        tracks = []
        for track in track_tags:
            points = [{name: self.read(*point,name,fmt) for name, fmt in (("position","3f"),("orientation","4f"))}
                      for point in self.rows(track.address,"CameraTrack","control points",64)]
            if not points:
                raise SourceError("MISSING_SOURCE", "Original Warthog camera track is empty")
            tracks.append({"source":self.binding(track),"points":points})
        return {"variant":variant,"source":self.binding(tag),"movement":acceleration,"physics":self.physics(phys),
                "model":self.binding(model),"collision":self.binding(collision),"animation":self.binding(animation),
                "driver":{"seat":seat_index,"flags":self.read(*seat,"flags","I"),"marker":marker,
                          "marker_instances":self.model_marker(model,marker),"tracks":tracks}}


def build_vehicle_sources(*, catalogue, definitions, output, cancel=None, progress=None):
    """Read the exact source variant for every map that carries a Warthog tag."""
    catalog = _catalogue(catalogue)
    target = _private_output(output)
    staged = _private_output(target.with_name(target.name + ".partial"))
    budget = Budget(120,cancel,progress)
    maps = []
    for index, (name, edition) in enumerate(MAPS):
        budget.check(stage="gameplay-vehicles",map=name,maps_done=index,maps_total=len(MAPS))
        expected = catalog[f"{edition}:{name}"]
        reader_class = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_class(expected["path"],limits=ReadLimits(),cancel=cancel)
        if reader.sha256 != expected["sha256"] or reader.header["name"] != name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Warthog source map differs from the owned catalogue")
        decoder = VehicleSource(reader,definitions)
        vehicles = []
        for tag in reader.tags:
            variant = SOURCES.get((edition,tag.name)) if tag.group_name == "vehi" else None
            if variant in WARTHOG_VARIANTS:
                vehicles.append(decoder.vehicle(tag,variant))
        maps.append({"map":name,"edition":edition,"source_sha256":reader.sha256,"vehicles":vehicles})
    manifest = {"schema":"saturn-warthog-sources-v1","maps":maps,"map_count":len(maps),
                "layout_sha256":definitions.source_manifest_sha256,
                "layout_reader_sha256":definitions.reader_sha256}
    data = (json.dumps(manifest,sort_keys=True,separators=(",",":"),allow_nan=False)+"\n").encode("ascii")
    if len(data) > MAX_SOURCE_BYTES:
        raise SourceError("CAPACITY", "Warthog source data exceeds its bound")
    staged.mkdir(parents=True,exist_ok=False)
    path = staged / "WARTHOG-SOURCES.json"
    with path.open("xb") as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())
    budget.check()
    if _sha(path.read_bytes()) != _sha(data):
        raise SourceError("INTEGRITY", "Warthog source output differs after write")
    staged.rename(target)
    return {"map_count":len(maps),"variants":sum(len(row["vehicles"]) for row in maps),"sha256":_sha(data)}


def ground_fixture_header(report, selected, variant):
    """Bind a private conservative chassis fixture to its original map and tags."""
    if report.get("schema") != "saturn-warthog-sources-v1" or report.get("map_count") != len(MAPS):
        raise SourceError("INTEGRITY", "Warthog ground fixture expects the complete source inventory")
    row = report["maps"][selected["index"]]
    if (row["map"],row["edition"],row["source_sha256"]) != (selected["map"],selected["edition"],selected["source_sha256"]):
        raise SourceError("INTEGRITY", "Warthog fixture map differs from the source inventory")
    local = [row for row in row["vehicles"] if row["variant"] == variant]
    if len(local) != 1:
        raise SourceError("MISSING_SOURCE", "Selected map has no unique original Warthog chassis")
    source = local[0]
    motion = source["movement"]
    points = source["physics"]["mass_points"]
    if len(points) != 15:
        raise SourceError("UNSUPPORTED_FORMAT", "Ground fixture requires all original Warthog mass spheres")
    def q16(value):
        return round(value * 65536)
    def angle(degrees):
        return round(degrees * 65536 / 360)
    lines = ['#include "hc/vehicle_motion.h"', "static const HcWarthogRules hc_warthog_source = {", "    .points = {"]
    for point in points:
        coordinates = ",".join(str(q16(value)) for value in point["position"])
        lines.append(f"        {{{{{coordinates}}},{q16(point['radius'])}}},")
    lines += ["    },"]
    for name, key in (("forward_speed", "maximum forward speed"), ("reverse_speed", "maximum reverse speed"),
                      ("acceleration", "speed acceleration"), ("deceleration", "speed deceleration")):
        lines.append(f"    .{name} = {q16(motion[key])},")
    lines += [f"    .left_turn = {angle(motion['maximum left turn'])},",
              f"    .right_turn = {angle(motion['maximum right turn'])},",
              f"    .turn_step = {angle(motion['turn rate'] / NTSC_TICKS)},", "};", ""]
    return "\n".join(lines).encode("ascii")
