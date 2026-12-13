"""Retain source-authoritative multiplayer vehicle chassis, seats, and mounted weapons."""
from fractions import Fraction
import hashlib
import json
import math
import os
import struct

from .build_sources import _catalogue
from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .gameplay_runtime import NTSC_TICKS, _effect_parts
from .map_runtime_vehicle import SOURCES
from .pc_cache_reader import PcCacheReader
from .source_catalog import MAPS
from .source_pose import model_bind, point
from .source_world import fields
from .xiso import _private_output


WARTHOG_VARIANTS = ("HC_WARTHOG_XBOX", "HC_WARTHOG_PC", "HC_ROCKET_WARTHOG")
MULTIPLAYER_VEHICLE_SPECS = {
    ("xbox", "vehicles\\warthog\\warthog"): ("HC_WARTHOG_XBOX", "HC_WARTHOG_XBOX", "HC_VCLASS_WARTHOG"),
    ("pc", "vehicles\\warthog\\mp_warthog"): ("HC_WARTHOG_PC", "HC_WARTHOG_PC", "HC_VCLASS_WARTHOG"),
    ("pc", "vehicles\\rwarthog\\rwarthog"): ("HC_ROCKET_WARTHOG", "HC_ROCKET_WARTHOG", "HC_VCLASS_WARTHOG"),
    ("xbox", "vehicles\\ghost\\ghost_mp"): ("HC_GHOST_XBOX", "HC_GHOST_XBOX", "HC_VCLASS_GHOST"),
    ("pc", "vehicles\\ghost\\ghost_mp"): ("HC_GHOST_PC", "HC_GHOST_PC", "HC_VCLASS_GHOST"),
    ("xbox", "vehicles\\scorpion\\scorpion_mp"): ("HC_SCORPION_XBOX", "HC_SCORPION", "HC_VCLASS_SCORPION"),
    ("pc", "vehicles\\scorpion\\scorpion_mp"): ("HC_SCORPION_PC", "HC_SCORPION", "HC_VCLASS_SCORPION"),
    ("pc", "vehicles\\banshee\\banshee_mp"): ("HC_BANSHEE", "HC_BANSHEE", "HC_VCLASS_BANSHEE"),
    ("pc", "vehicles\\c gun turret\\c gun turret_mp"): ("HC_GUN_TURRET", "HC_GUN_TURRET", "HC_VCLASS_TURRET"),
}
MULTIPLAYER_VARIANTS = tuple(spec[0] for spec in MULTIPLAYER_VEHICLE_SPECS.values())
TRIGGER_MARKERS = ("primary trigger", "secondary trigger")
# Expected marker inventories and the same articulated nodes as _vehicle_node_layout.
# Ghost and Banshee geometry follows the hull as a single rigid part.
MOUNT_LAYOUT = {
    "HC_VCLASS_WARTHOG": ((1,), ("frame gun mount base", "frame gun")),
    "HC_VCLASS_SCORPION": ((1, 1), ("frame turret rotator", "frame cannon")),
    "HC_VCLASS_TURRET": ((3,), ("frame turret", "frame turret end")),
    "HC_VCLASS_GHOST": ((2,), ()),
    "HC_VCLASS_BANSHEE": ((2, 1), ()),
}
MODEL_CLASSES = {"mode", "mod2"}
MAX_MASS_POINTS = 15
MAX_SOURCE_BYTES = 8 << 20
VEHICLE_GRAVITY = 0.003565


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
        if any(isinstance(value, float) and not math.isfinite(value) for value in values):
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

    def optional_tag(self, address, kind, name, classes):
        group, _, _, datum = self.read(address, kind, name, "4I")
        if datum == 0xFFFFFFFF:
            return None
        tag = self.reader.tag(datum)
        if not tag or tag.indexed or not tag.address or tag.group_name not in classes or group != tag.group:
            raise SourceError("MISSING_SOURCE", "Vehicle optional dependency is mistyped")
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
            raise SourceError("MISSING_SOURCE", f"Original vehicle marker '{name}' is missing or ambiguous")
        instances = self.rows(*markers[0], "instances", 32)
        if not instances:
            raise SourceError("MISSING_SOURCE", f"Original vehicle marker '{name}' has no instance")
        return [{field: self.read(*instance, field, fmt) for field, fmt in
                 (("region index", "b"), ("permutation index", "b"), ("node index", "B"),
                  ("translation", "3f"), ("rotation", "4f"))} for instance in instances]

    def _model_transforms(self, model):
        model_kind = self.definitions.fourcc_struct(model.group)
        nodes = self.rows(model.address, model_kind, "nodes", 64)
        names = ("name", "next sibling node index", "first child node index", "parent node index",
                 "default translation", "default rotation", "scale", "rotation", "translation")
        formats = ("32s", "H", "H", "H", "3f", "4f", "f", "9f", "3f")
        values = [{"values": {name: (self.text(*node, name) if name == "name" else self.read(*node, name, fmt))
                              for name, fmt in zip(names, formats)}} for node in nodes]
        transforms, _ = model_bind({"data": {"values": {"nodes": values}}})
        return transforms

    def _resolve_marker_position(self, model, transforms, marker_name):
        marker_instances = self.model_marker(model, marker_name)
        first = marker_instances[0]
        signature = (first["node index"], first["translation"], first["rotation"])
        if any((inst["node index"], inst["translation"], inst["rotation"]) != signature for inst in marker_instances[1:]):
            raise SourceError("UNSUPPORTED_FORMAT", f"Vehicle marker '{marker_name}' differs across permutations")
        if not 0 <= first["node index"] < len(transforms):
            raise SourceError("INTEGRITY", f"Original vehicle marker '{marker_name}' node differs")
        mount = point(transforms[first["node index"]], first["translation"])
        return marker_instances, mount

    def _bind_trigger_markers(self, model, transforms, vehicle_class, weapons):
        counts, pivots = MOUNT_LAYOUT[vehicle_class]
        if len(weapons) != 1 or len(weapons[0]["triggers"]) != len(counts):
            raise SourceError("UNSUPPORTED_FORMAT", "Original vehicle trigger inventory differs")
        kind = self.definitions.fourcc_struct(model.group)
        nodes = self.rows(model.address, kind, "nodes", 64)
        names = [self.text(*node, "name") for node in nodes]
        for name in pivots:
            if names.count(name) != 1:
                raise SourceError("MISSING_SOURCE", "Vehicle articulation node is missing or ambiguous")
        weapons[0]["mount_pivots"] = {
            name: point(transforms[names.index(name)], (0, 0, 0)) for name in pivots
        }
        for trigger, marker, count in zip(weapons[0]["triggers"], TRIGGER_MARKERS, counts):
            instances = self.model_marker(model, marker)
            # Preserve the authored order of multiple barrels within a permutation.
            # Repeated copies for other permutations must describe the same set.
            groups = {}
            for inst in instances:
                node = inst["node index"]
                region = inst["region index"]
                perm = inst["permutation index"]
                if node >= len(transforms) or region != instances[0]["region index"] or perm < 0:
                    raise SourceError("INTEGRITY", "Original vehicle trigger marker binding differs")
                groups.setdefault(perm, []).append((node, inst["translation"], inst["rotation"]))
            primary = groups.get(0, ())
            if len(primary) != count or any(group != primary for group in groups.values()):
                raise SourceError("UNSUPPORTED_FORMAT", "Vehicle trigger markers differ across permutations")
            mounts = [point(transforms[node], xyz) for node, xyz, _ in primary]
            if len(set(map(tuple, mounts))) != count:
                raise SourceError("INTEGRITY", "Duplicate vehicle trigger marker position")
            trigger.update(marker=marker, marker_instances=instances, bind_positions=mounts)

    def physics(self, tag, *, expected_points=None):
        root = {name: self.read(tag.address, "Physics", name, fmt) for name, fmt in
                (("radius", "f"), ("mass", "f"), ("center of mass", "3f"), ("gravity scale", "f"),
                 ("ground friction", "f"), ("ground depth", "f"), ("ground damp fraction", "f"),
                 ("water friction", "f"), ("air friction", "f"), ("xx moment", "f"),
                 ("yy moment", "f"), ("zz moment", "f"))}
        points = []
        for mass_point in self.rows(tag.address, "Physics", "mass points", 64):
            values = {name: self.read(*mass_point, name, fmt) for name, fmt in
                      (("powered mass point", "h"), ("model node", "h"), ("flags", "I"),
                       ("mass", "f"), ("position", "3f"), ("forward", "3f"), ("up", "3f"),
                       ("friction type", "H"), ("friction parallel scale", "f"),
                       ("friction perpendicular scale", "f"), ("radius", "f"))}
            if values["radius"] <= 0 or values["mass"] < 0:
                raise SourceError("INTEGRITY", "Original vehicle mass sphere is invalid")
            points.append({"name": self.text(*mass_point, "name"), **values})
        powered = [{"name": self.text(*mass_point, "name"), "flags": self.read(*mass_point, "flags", "I")}
                   for mass_point in self.rows(tag.address, "Physics", "powered mass points", 16)]
        if root["radius"] != -1 or not points or not powered:
            raise SourceError("UNSUPPORTED_FORMAT", "Vehicle chassis needs another collision representation")
        if expected_points is not None and (len(points) != expected_points or len(powered) != 2):
            raise SourceError("UNSUPPORTED_FORMAT", "Warthog chassis needs another collision representation")
        return {"source": self.binding(tag), "fields": root, "mass_points": points, "powered": powered}

    def _damage_spec(self, tag):
        base = self.read(tag.address, "DamageEffect", "damage lower bound", "f")
        low, high = self.read(tag.address, "DamageEffect", "damage upper bound", "2f")
        inner, outer = self.read(tag.address, "DamageEffect", "radius", "2f")
        core = self.read(tag.address, "DamageEffect", "damage aoe core radius", "f")
        acc = self.read(tag.address, "DamageEffect", "damage instantaneous acceleration", "3f")
        flesh = self.read(tag.address, "DamageEffect", "cyborg armor", "f")
        shield = self.read(tag.address, "DamageEffect", "cyborg energy shield", "f")
        if not (0 <= base <= high and 0 <= low <= high and 0 <= inner <= outer and 0 <= core <= max(outer, 16.0)):
            raise SourceError("INTEGRITY", "Original vehicle weapon damage bounds are invalid")
        return {
            "source": self.binding(tag),
            "damage_base": base, "damage_min": low, "damage_max": high,
            "radius": [inner, outer], "core_radius": core,
            "acceleration": list(acc), "flesh_modifier": flesh, "shield_modifier": shield,
        }

    def _mounted_weapons(self, base):
        weapons = []
        for wrow in self.rows(*base, "weapons", 16):
            wtag = self.tag(*wrow, "weapon", {"weap"})
            magazines = []
            for mg in self.rows(wtag.address, "Weapon", "magazines", 4):
                magazines.append({
                    "rounds_loaded_maximum": self.read(*mg, "rounds loaded maximum", "h"),
                    "reload_time": self.read(*mg, "reload time", "f"),
                    "chamber_time": self.read(*mg, "chamber time", "f"),
                })
            thermal = {
                "overheated_threshold": self.read(wtag.address, "Weapon", "overheated threshold", "f"),
                "heat_recovery_threshold": self.read(wtag.address, "Weapon", "heat recovery threshold", "f"),
                "heat_loss_rate": self.read(wtag.address, "Weapon", "heat loss rate", "f"),
            }
            triggers = []
            for tr in self.rows(wtag.address, "Weapon", "triggers", 4):
                rof_low, rof_high = self.read(*tr, "maximum rate of fire", "2f")
                mag_index = self.read(*tr, "magazine", "h")
                pellets = self.read(*tr, "projectiles per shot", "h")
                spread_min, spread_max = self.read(*tr, "error angle", "2f")
                heat = self.read(*tr, "heat generated per round", "f")
                ptag = self.tag(*tr, "projectile", {"proj"})
                initial_vel = self.read(ptag.address, "Projectile", "initial velocity", "f")
                final_vel = self.read(ptag.address, "Projectile", "final velocity", "f")
                max_range = self.read(ptag.address, "Projectile", "maximum range", "f")
                air_begin, air_end = self.read(ptag.address, "Projectile", "air damage range", "2f")
                gravity_scale = self.read(ptag.address, "Projectile", "air gravity scale", "f")
                coll_radius = self.read(ptag.address, "Projectile", "collision radius", "f")
                effective_range = max_range if max_range > 0 else air_end
                if rof_high > 0:
                    interval_q16 = round(Fraction(NTSC_TICKS) / Fraction(rof_high) * 65536)
                    cadence_source = "maximum rate of fire"
                elif 0 <= mag_index < len(magazines) and magazines[mag_index]["chamber_time"] > 0:
                    interval_q16 = round(Fraction(magazines[mag_index]["chamber_time"]) * NTSC_TICKS * 65536)
                    cadence_source = "magazine.chamber time"
                else:
                    raise SourceError("UNSUPPORTED_FORMAT", f"Mounted weapon '{wtag.name}' lacks fire cadence")
                if not pellets > 0 or not initial_vel > 0 or not effective_range > 0:
                    raise SourceError("INTEGRITY", f"Mounted weapon '{wtag.name}' projectile profile is invalid")
                imp_tag = self.optional_tag(ptag.address, "Projectile", "impact damage", {"jpt!"})
                impact_damage = self._damage_spec(imp_tag) if imp_tag else None
                eff_tag = self.optional_tag(ptag.address, "Projectile", "effect", {"effe"})
                terminal_damage = []
                if eff_tag is not None:
                    for part in _effect_parts(self.reader, self.definitions, eff_tag.datum):
                        if part["class"] != "jpt!":
                            continue
                        jtag = self.reader.tag(part["datum"])
                        if jtag is None:
                            continue
                        spec = self._damage_spec(jtag)
                        if spec["damage_base"] > 0 or spec["damage_max"] > 0:
                            terminal_damage.append({"part": part, **spec})
                if impact_damage is None and not terminal_damage:
                    raise SourceError("MISSING_SOURCE", f"Mounted weapon '{wtag.name}' has no impact or blast damage")
                triggers.append({
                    "rof": [rof_low, rof_high],
                    "interval_q16": interval_q16,
                    "cadence_source": cadence_source,
                    "pellets": pellets,
                    "spread": [spread_min, spread_max],
                    "heat_per_round": heat,
                    "projectile": {
                        "source": self.binding(ptag),
                        "initial_velocity": initial_vel,
                        "final_velocity": final_vel,
                        "maximum_range": max_range,
                        "air_damage_range": [air_begin, air_end],
                        "effective_range": effective_range,
                        "air_gravity_scale": gravity_scale,
                        "collision_radius": coll_radius,
                    },
                    "impact_damage": impact_damage,
                    "terminal_damage": terminal_damage,
                })
            if not triggers:
                raise SourceError("MISSING_SOURCE", f"Mounted weapon '{wtag.name}' has no trigger")
            weapons.append({
                "source": self.binding(wtag),
                "thermal": thermal,
                "magazines": magazines,
                "triggers": triggers,
            })
        return weapons

    def vehicle(self, tag, variant, *, vehicle_id=None, vehicle_class="HC_VCLASS_WARTHOG"):
        base = tag.address, "Vehicle"
        is_warthog = variant in WARTHOG_VARIANTS
        model = self.tag(*base, "model", MODEL_CLASSES)
        phys = self.tag(*base, "physics", {"phys"})
        collision = self.tag(*base, "collision model", {"coll"})
        animation = self.tag(*base, "animation graph", {"antr"})
        acceleration = {name: self.read(*base, name, "f") for name in
                        ("maximum forward speed", "maximum reverse speed", "speed acceleration", "speed deceleration",
                         "maximum left turn", "maximum right turn", "wheel circumference", "turn rate")}
        vtype_index = self.read(*base, "vehicle type", "H")
        vtype_options = self.definitions.enums["VehicleType"]["options"]
        if vtype_index >= len(vtype_options):
            raise SourceError("INTEGRITY", "Vehicle type enum index escapes reviewed layout")
        motion_extra = {
            "vehicle_type": vtype_index,
            "vehicle_type_name": vtype_options[vtype_index],
            "maximum left slide": self.read(*base, "maximum left slide", "f"),
            "maximum right slide": self.read(*base, "maximum right slide", "f"),
            "slide acceleration": self.read(*base, "slide acceleration", "f"),
            "slide deceleration": self.read(*base, "slide deceleration", "f"),
            "pitch auto level": self.read(*base, "pitch auto level", "f"),
            "pitch range": list(self.read(*base, "pitch range", "2f")),
            "fixed gun yaw": self.read(*base, "fixed gun yaw", "f"),
            "fixed gun pitch": self.read(*base, "fixed gun pitch", "f"),
        }
        seat_flag_names = self.definitions.bitfields["UnitSeatFlags"]["fields"]
        driver_flag = 1 << seat_flag_names.index("driver")
        gunner_flag = 1 << seat_flag_names.index("gunner")
        transforms = self._model_transforms(model)
        unit_cam_marker = self.text(*base, "camera marker name")
        unit_cam_bind = None
        if unit_cam_marker:
            try:
                _, unit_cam_bind = self._resolve_marker_position(model, transforms, unit_cam_marker)
            except SourceError:
                unit_cam_bind = None
        unit_track_tags = [self.tag(*track, "track", {"trak"}) for track in self.rows(*base, "camera tracks", 4)]
        unit_tracks = []
        for track in unit_track_tags:
            points = [{name: self.read(*pt, name, fmt) for name, fmt in (("position", "3f"), ("orientation", "4f"))}
                      for pt in self.rows(track.address, "CameraTrack", "control points", 64)]
            if points:
                unit_tracks.append({"source": self.binding(track), "points": points})
        seat_rows = self.rows(*base, "seats", 16)
        seats_out = []
        driver_records = []
        gunner_records = []
        passenger_records = []
        for seat_index, seat in enumerate(seat_rows):
            sflags = self.read(*seat, "flags", "I")
            label = self.text(*seat, "label")
            marker = self.text(*seat, "marker name")
            if not marker:
                raise SourceError("MISSING_SOURCE", "Original vehicle seat marker name is empty")
            track_tags = [self.tag(*track, "track", {"trak"}) for track in self.rows(*seat, "camera tracks", 4)]
            tracks = []
            for track in track_tags:
                points = [{name: self.read(*pt, name, fmt) for name, fmt in (("position", "3f"), ("orientation", "4f"))}
                          for pt in self.rows(track.address, "CameraTrack", "control points", 64)]
                if not points:
                    raise SourceError("MISSING_SOURCE", "Original vehicle camera track is empty")
                tracks.append({"source": self.binding(track), "points": points})
            if not tracks and unit_tracks:
                tracks = list(unit_tracks)
            marker_instances, mount = self._resolve_marker_position(model, transforms, marker)
            seat_cam_marker = self.text(*seat, "camera marker name")
            cam_marker = seat_cam_marker or unit_cam_marker
            cam_bind = None
            if seat_cam_marker:
                try:
                    _, cam_bind = self._resolve_marker_position(model, transforms, seat_cam_marker)
                except SourceError:
                    cam_bind = unit_cam_bind
            elif unit_cam_bind is not None:
                cam_bind = unit_cam_bind
            is_driver = bool(sflags & driver_flag)
            is_gunner = bool(sflags & gunner_flag)
            role = "driver" if is_driver else "gunner" if is_gunner else "passenger"
            record = {
                "seat": seat_index,
                "role": role,
                "label": label,
                "flags": sflags,
                "marker": marker,
                "camera_marker": cam_marker,
                "camera_bind_position": cam_bind,
                "yaw_rate": self.read(*seat, "yaw rate", "f"),
                "pitch_rate": self.read(*seat, "pitch rate", "f"),
                "pitch_auto_level": self.read(*seat, "pitch auto level", "f"),
                "pitch_range": list(self.read(*seat, "pitch range", "2f")),
                "yaw_min": self.read(*seat, "yaw minimum", "f"),
                "yaw_max": self.read(*seat, "yaw maximum", "f"),
                "marker_instances": marker_instances,
                "bind_position": mount,
                "tracks": tracks,
            }
            seats_out.append(record)
            if is_driver:
                driver_records.append(record)
            elif is_gunner:
                gunner_records.append(record)
            else:
                passenger_records.append(record)
        if len(driver_records) != 1:
            raise SourceError("UNSUPPORTED_FORMAT", f"Original vehicle '{variant}' driver seat is missing or ambiguous")
        driver = driver_records[0]
        if is_warthog and (len(driver["tracks"]) != 2 or len(driver["marker_instances"]) != 1):
            raise SourceError("UNSUPPORTED_FORMAT", "Original Warthog driver seat camera or marker inventory differs")
        if not driver["tracks"]:
            raise SourceError("MISSING_SOURCE", f"Original vehicle '{variant}' driver seat has no camera track")
        weapons = self._mounted_weapons(base)
        if not weapons:
            raise SourceError("MISSING_SOURCE", f"Original vehicle '{variant}' has no mounted weapon binding")
        self._bind_trigger_markers(model, transforms, vehicle_class, weapons)
        driver_compat = {
            "seat": driver["seat"],
            "role": driver["role"],
            "label": driver["label"],
            "flags": driver["flags"],
            "marker": driver["marker"],
            "camera_marker": driver["camera_marker"],
            "camera_bind_position": driver["camera_bind_position"],
            "pitch_range": driver["pitch_range"],
            "pitch_auto_level": driver["pitch_auto_level"],
            "yaw_min": driver["yaw_min"],
            "yaw_max": driver["yaw_max"],
            "marker_instances": driver["marker_instances"],
            "bind_position": driver["bind_position"],
            "tracks": driver["tracks"],
            "yaw_rate": driver["yaw_rate"],
            "pitch_rate": driver["pitch_rate"],
        }
        return {
            "variant": variant,
            "vehicle_id": vehicle_id or variant,
            "vehicle_class": vehicle_class,
            "source": self.binding(tag),
            "movement": acceleration,
            "motion_extra": motion_extra,
            "physics": self.physics(phys, expected_points=MAX_MASS_POINTS if is_warthog else None),
            "model": self.binding(model),
            "collision": self.binding(collision),
            "animation": self.binding(animation),
            "bounding_radius": self.read(*base, "bounding radius", "f"),
            "driver": driver_compat,
            "gunner": gunner_records[0] if gunner_records else None,
            "passenger": passenger_records[0] if passenger_records else None,
            "seats": seats_out,
            "weapons": weapons,
        }


def build_vehicle_sources(*, catalogue, definitions, output, cancel=None, progress=None):
    """Read the exact source variants for every multiplayer vehicle across all 19 maps."""
    catalog = _catalogue(catalogue)
    target = _private_output(output)
    staged = _private_output(target.with_name(target.name + ".partial"))
    budget = Budget(180, cancel, progress)
    maps = []
    all_maps = []
    for index, (name, edition) in enumerate(MAPS):
        budget.check(stage="gameplay-vehicles", map=name, maps_done=index, maps_total=len(MAPS))
        expected = catalog[f"{edition}:{name}"]
        reader_class = CacheReader if edition == "xbox" else PcCacheReader
        reader = reader_class(expected["path"], limits=ReadLimits(), cancel=cancel)
        if reader.sha256 != expected["sha256"] or reader.header["name"] != name or reader.header["kind"] != 1:
            raise SourceError("INTEGRITY", "Vehicle source map differs from the owned catalogue")
        decoder = VehicleSource(reader, definitions)
        warthogs = []
        multiplayer = []
        seen_variants = set()
        for tag in reader.tags:
            spec = MULTIPLAYER_VEHICLE_SPECS.get((edition, tag.name)) if tag.group_name == "vehi" else None
            if spec is None:
                continue
            variant, vehicle_id, vehicle_class = spec
            if variant in seen_variants:
                raise SourceError("INTEGRITY", f"Duplicate multiplayer vehicle variant '{variant}' on {name}")
            seen_variants.add(variant)
            entry = decoder.vehicle(tag, variant, vehicle_id=vehicle_id, vehicle_class=vehicle_class)
            multiplayer.append(entry)
            if variant in WARTHOG_VARIANTS:
                warthogs.append(entry)
        expected_variants = {v for (ed, _), (v, _, _) in MULTIPLAYER_VEHICLE_SPECS.items() if ed == edition}
        if seen_variants != expected_variants:
            raise SourceError("MISSING_SOURCE", f"Map {edition}:{name} is missing multiplayer vehicle sources")
        multiplayer.sort(key=lambda item: MULTIPLAYER_VARIANTS.index(item["variant"]))
        warthogs.sort(key=lambda item: WARTHOG_VARIANTS.index(item["variant"]))
        maps.append({
            "map": name, "edition": edition, "source_sha256": reader.sha256,
            "vehicles": warthogs, "multiplayer_vehicles": multiplayer,
        })
        all_maps.append({
            "map": name, "edition": edition, "source_sha256": reader.sha256,
            "vehicles": multiplayer,
        })
    manifest = {
        "schema": "saturn-warthog-sources-v1", "maps": maps, "map_count": len(maps),
        "layout_sha256": definitions.source_manifest_sha256,
        "layout_reader_sha256": definitions.reader_sha256,
    }
    vehicle_manifest = {
        "schema": "saturn-vehicle-sources-v1", "maps": all_maps, "map_count": len(all_maps),
        "variants": list(MULTIPLAYER_VARIANTS),
        "layout_sha256": definitions.source_manifest_sha256,
        "layout_reader_sha256": definitions.reader_sha256,
    }
    data = (json.dumps(manifest, sort_keys=True, separators=(",", ":"), allow_nan=False) + "\n").encode("ascii")
    vehicle_data = (json.dumps(vehicle_manifest, sort_keys=True, separators=(",", ":"), allow_nan=False) + "\n").encode("ascii")
    if len(data) > MAX_SOURCE_BYTES or len(vehicle_data) > MAX_SOURCE_BYTES:
        raise SourceError("CAPACITY", "Vehicle source data exceeds its bound")
    staged.mkdir(parents=True, exist_ok=False)
    for filename, payload in (("WARTHOG-SOURCES.json", data), ("VEHICLE-SOURCES.json", vehicle_data)):
        path = staged / filename
        with path.open("xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        if _sha(path.read_bytes()) != _sha(payload):
            raise SourceError("INTEGRITY", "Vehicle source output differs after write")
    budget.check()
    staged.rename(target)
    return {
        "map_count": len(maps),
        "variants": sum(len(row["vehicles"]) for row in maps),
        "multiplayer_variants": sum(len(row["multiplayer_vehicles"]) for row in maps),
        "sha256": _sha(data),
        "vehicle_sources_sha256": _sha(vehicle_data),
    }


def _select_hull_points(points):
    if not points:
        raise SourceError("UNSUPPORTED_FORMAT", "Vehicle physics has no mass spheres")
    if len(points) <= MAX_MASS_POINTS:
        return points
    ranked = sorted(
        enumerate(points),
        key=lambda item: (
            max(abs(c) for c in item[1]["position"]) + item[1]["radius"],
            item[1]["radius"],
            -item[0],
        ),
        reverse=True,
    )
    chosen = sorted(idx for idx, _ in ranked[:MAX_MASS_POINTS])
    return [points[idx] for idx in chosen]


def ground_fixture_header(report, selected, variant):
    """Bind a private conservative chassis fixture to its original map and tags."""
    if report.get("schema") != "saturn-warthog-sources-v1" or report.get("map_count") != len(MAPS):
        raise SourceError("INTEGRITY", "Warthog ground fixture expects the complete source inventory")
    row = report["maps"][selected["index"]]
    if (row["map"], row["edition"], row["source_sha256"]) != (selected["map"], selected["edition"], selected["source_sha256"]):
        raise SourceError("INTEGRITY", "Warthog fixture map differs from the source inventory")
    pool = row.get("multiplayer_vehicles", row["vehicles"])
    local = [item for item in pool if item["variant"] == variant]
    if len(local) != 1:
        raise SourceError("MISSING_SOURCE", "Selected map has no unique original vehicle chassis")
    init = vehicle_rules_lines(local[0])
    return "\n".join(('#include "hc/vehicle_motion.h"', "static const HcWarthogRules hc_warthog_source = {",
                      *init, "};", "")).encode("ascii")


def vehicle_rules_lines(source):
    motion = source["movement"]
    vclass = source.get("vehicle_class", "HC_VCLASS_WARTHOG")
    all_points = source["physics"]["mass_points"]
    if vclass == "HC_VCLASS_WARTHOG" and len(all_points) != MAX_MASS_POINTS:
        raise SourceError("UNSUPPORTED_FORMAT", "Ground fixture requires all original Warthog mass spheres")
    points = _select_hull_points(all_points)

    def q16(value):
        return round(value * 65536)

    def angle(degrees):
        return round(degrees * 65536 / 360)

    lines = ["    .points = {"]
    for mass_point in points:
        coordinates = ",".join(str(q16(value)) for value in mass_point["position"])
        lines.append(f"        {{{{{coordinates}}},{q16(mass_point['radius'])}}},")
    lines += ["    },"]

    fwd = motion["maximum forward speed"]
    rev = motion["maximum reverse speed"]
    acc = motion["speed acceleration"]
    dec = motion["speed deceleration"]
    left_turn = motion["maximum left turn"]
    right_turn = motion["maximum right turn"]
    turn_rate = motion["turn rate"]
    wheel_circ = motion["wheel circumference"]
    seat_yaw = source.get("driver", {}).get("yaw_rate", 0.0)
    seat_pitch = source.get("driver", {}).get("pitch_rate", 0.0)

    if vclass == "HC_VCLASS_GHOST":
        if rev <= 0:
            rev = fwd
        if dec <= 0:
            dec = acc
        if left_turn <= 0:
            left_turn = seat_yaw
        if right_turn >= 0:
            right_turn = -seat_yaw
        if turn_rate <= 0:
            turn_rate = seat_yaw
    elif vclass == "HC_VCLASS_SCORPION":
        if left_turn <= 0:
            left_turn = seat_yaw
        if right_turn >= 0:
            right_turn = -seat_yaw
        if turn_rate <= 0:
            turn_rate = seat_yaw
    elif vclass == "HC_VCLASS_BANSHEE":
        left_turn = seat_yaw
        right_turn = -seat_yaw
        turn_rate = seat_yaw

    if vclass != "HC_VCLASS_TURRET":
        lines.extend((
            f"    .forward_speed = {q16(fwd)},",
            f"    .reverse_speed = {q16(rev)},",
            f"    .acceleration = {q16(acc)},",
            f"    .deceleration = {q16(dec)},",
            f"    .left_turn = {angle(left_turn)},",
            f"    .right_turn = {angle(right_turn)},",
            f"    .turn_step = {angle(turn_rate / NTSC_TICKS)},",
        ))
    lines.append(f"    .ground_depth = {q16(source['physics']['fields']['ground depth'])},")
    if vclass != "HC_VCLASS_WARTHOG":
        lines.append(f"    .vehicle_class = {vclass},")
    if len(points) != MAX_MASS_POINTS:
        lines.append(f"    .point_count = {len(points)},")
    if wheel_circ > 0:
        lines.append(f"    .wheel_circumference = {q16(wheel_circ)},")
    if vclass == "HC_VCLASS_GHOST":
        lines.append(f"    .strafe_speed = {q16(fwd)},")
        lines.append(f"    .hover_height = {q16(source['physics']['fields']['ground depth'])},")
    if vclass == "HC_VCLASS_BANSHEE":
        if fwd > 0:
            lines.append(f"    .max_climb_speed = {q16(fwd)},")
        lines.append(f"    .altitude_ceiling = {64 * 65536},")
    if vclass in ("HC_VCLASS_SCORPION", "HC_VCLASS_TURRET") and seat_yaw > 0:
        lines.append(f"    .turret_turn_step = {angle(seat_yaw / NTSC_TICKS)},")
    if seat_pitch > 0:
        lines.append(f"    .pitch_step = {angle(seat_pitch / NTSC_TICKS)},")
    return lines


def warthog_rules_lines(source):
    return vehicle_rules_lines(source)
