import copy
import math
import struct
import types
import unittest

from installer.cache_reader import Cancelled, SourceError, Tag
from installer.source_models import extract_models
from installer.source_animations import AnimationLimits, bind_skeleton, decode_pose, extract_animations, graph_parents
from test_source_models import fixture as model_fixture


def fixture():
    reader, definitions, write, layouts = model_fixture()
    models = extract_models(reader, definitions)
    mv = models["models"][0]["data"]["values"]
    mv["nodes"][0]["values"]["name"] = "root"
    mv["node list checksum"] = 7
    reader.data.extend(bytes(3072)); reader.regions = [(0x90000000, 0, 4096)]
    graph_tag = Tag(4, 0x10004, int.from_bytes(b"antr", "big"), (), "animation", 0x90000320, 0)
    reader.tags += (graph_tag,)
    write(144, "<4I", graph_tag.group, 0, 0, graph_tag.datum)

    def f(name, type_name, size, kind="prim", target=None, count=1, **raw):
        return types.SimpleNamespace(name=name, type=type_name, size=size, kind=kind, struct=target, count=count, raw=raw)
    def block(at, name, target):
        return at, f(name, "TagReflexive", 12, "TagReflexive", target)
    layouts["Globals"] = (24, layouts["Globals"][1] + [block(12, "first person interface", "FPI")])
    layouts["FPI"] = (16, [(0, f("first person hands", "TagDependency", 16, "TagDependency"))])
    layouts["Biped"] = (32, layouts["Biped"][1] + [(16, f("animation graph", "TagDependency", 16, "TagDependency"))])
    definitions.fourcc_struct = lambda group: {int.from_bytes(b"bipd", "big"): "Biped", int.from_bytes(b"antr", "big"): "ModelAnimations"}.get(group, "Model")
    layouts["ModelAnimations"] = (40, [block(0, "nodes", "AnimNode"), block(12, "animations", "Clip"), block(24, "sound references", "Sound")])
    layouts["Sound"] = (16, [])
    layouts["AnimNode"] = (48, [(0, f("name", "TagString", 32)), (32, f("first child node index", "Index", 2)),
                                     (34, f("next sibling node index", "Index", 2)), (36, f("parent node index", "Index", 2))])
    spec = [(0, "name", "TagString", 32), (32, "type", "uint16", 2), (34, "frame count", "uint16", 2),
            (36, "frame size", "uint16", 2), (38, "frame info type", "uint16", 2), (40, "node list checksum", "int32", 4),
            (44, "node count", "uint16", 2), (46, "loop frame index", "Index", 2), (48, "weight", "float", 4),
            (52, "key frame index", "Index", 2), (54, "second key frame index", "Index", 2), (56, "next animation", "Index", 2),
            (58, "flags", "uint16", 2), (60, "sound", "Index", 2), (62, "sound frame index", "Index", 2),
            (64, "left foot frame index", "int8", 1), (65, "right foot frame index", "int8", 1),
            (66, "main animation index", "uint16", 2), (68, "relative weight", "float", 4), (116, "offset to compressed data", "uint32", 4)]
    clip_fields = [(at, f(name, kind, size)) for at, name, kind, size in spec]
    clip_fields += [(at, f(name, "TagDataOffset", 20, "TagDataOffset")) for at, name in ((72, "frame info"), (120, "default data"), (140, "frame data"))]
    clip_fields += [(at, f("node " + name + " flag data", "uint32", 4, count=2)) for at, name in ((92, "transform"), (100, "rotation"), (108, "scale"))]
    layouts["Clip"] = (160, sorted(clip_fields))
    write(800, "<3I", 1, 0x900003c0, 0); write(812, "<3I", 1, 0x9000044c, 0)
    reader.data[960:965] = b"root\0"; write(992, "<3H", 65535, 65535, 0)
    reader.data[1100:1105] = b"idle\0"
    write(1132, "<4Hi2Hf4H2bHf", 0, 2, 12, 0, 7, 1, 0, 1, 0, 0, 65535, 0, 0, 0, 0, 1)
    write(1160, "<2H2bHf", 65535, 0, -1, -1, 0, 1)
    write(1192, "<2I", 1, 0)
    write(1220, "<5I", 12, 0, 0, 0x900005dc, 0)
    write(1240, "<5I", 24, 0, 0, 0x900005e8, 0)
    write(1500, "<4hf", 0, 0, 0, 32767, 1)
    write(1512, "<6f", 1, 2, 3, 4, 5, 6)
    return reader, definitions, models, write


class AnimationSourceTests(unittest.TestCase):
    def test_real_channels_raw_values_hierarchy_binding_and_repeat(self):
        reader, definitions, models, _ = fixture()
        result = extract_animations(reader, definitions, models)
        self.assertEqual(result, extract_animations(reader, definitions, models))
        graph = result["graphs"][0]
        self.assertEqual(graph["binding_status"], "BOUND")
        clip = graph["data"]["values"]["animations"][0]
        self.assertEqual(decode_pose(clip, 1)[0]["translation"], (4, 5, 6))
        self.assertEqual(decode_pose(clip, 0)[0]["rotation_raw"], (0, 0, 0, 32767))
        self.assertEqual(decode_pose(clip, 0)[0]["rotation_unit"], (0, 0, 0, 1))
        self.assertFalse(result["runtime_ready"])

    def test_bad_stride_pointer_masks_counts_and_nonfinite_data_fail(self):
        for at, fmt, value in ((1136, "<H", 8), (1144, "<H", 65), (1220, "<I", 11),
                               (1240, "<I", 25), (1232, "<I", 0x90000fff), (1512, "<f", float("nan")),
                               (1156, "<H", 0), (992, "<H", 0), (994, "<H", 0)):
            reader, definitions, models, write = fixture(); write(at, fmt, value)
            with self.subTest(at=at), self.assertRaises(SourceError):
                extract_animations(reader, definitions, models)

    def test_source_event_errors_retained_without_repair(self):
        reader, definitions, models, write = fixture(); write(1146, "<H", 9)
        clip = extract_animations(reader, definitions, models)["graphs"][0]["data"]["values"]["animations"][0]
        self.assertEqual(clip["values"]["loop frame index"], 9)
        self.assertFalse(clip["event_validation"]["bounds_valid"])
        self.assertTrue(clip["pose_validation"]["qualified"])

    def test_compressed_and_zero_quaternion_never_fabricate_pose(self):
        for at, fmt, value, status in ((1158, "<H", 1, "UNSUPPORTED_CODEC"), (1506, "<h", 0, "UNSUPPORTED_ZERO_QUATERNION")):
            reader, definitions, models, write = fixture(); write(at, fmt, value)
            clip = extract_animations(reader, definitions, models)["graphs"][0]["data"]["values"]["animations"][0]
            self.assertEqual(clip["pose_validation"]["status"], status)
            self.assertEqual(clip["pose_validation"]["samples"], [])
            with self.assertRaises(SourceError):
                decode_pose(clip, 0)

    def test_unused_source_mask_bits_preserved_without_extra_nodes(self):
        reader, definitions, models, write = fixture(); write(1192, "<I", 0x80000001)
        clip = extract_animations(reader, definitions, models)["graphs"][0]["data"]["values"]["animations"][0]
        self.assertEqual(clip["unused_mask_bits"]["transform"], 0x40000000)
        self.assertEqual(len(decode_pose(clip, 1)), 1)

    def test_binding_mismatch_explicit_and_pose_channels_separate(self):
        reader, definitions, models, _ = fixture()
        models["models"][0]["data"]["values"]["node list checksum"] = 8
        result = extract_animations(reader, definitions, models)
        self.assertEqual(result["graphs"][0]["bindings"][0]["qualification"]["status"], "CHECKSUM_MISMATCH")
        self.assertEqual(result["graphs"][0]["binding_status"], "EXPLICIT_BINDING_FAILURE")

    def test_missing_graph_nodes_require_checksum_binding(self):
        reader, definitions, models, write = fixture(); write(800, "<3I", 0, 0, 0)
        graph = extract_animations(reader, definitions, models)["graphs"][0]
        self.assertEqual(graph["bindings"][0]["qualification"]["status"], "SOURCE_MODEL_CHECKSUM")
        models["models"][0]["data"]["values"]["node list checksum"] = 8
        graph = extract_animations(reader, definitions, models)["graphs"][0]
        self.assertFalse(graph["bindings"][0]["qualification"]["qualified"])

    def test_composed_first_person_binding_uses_source_attachment(self):
        def node(name, parent, child=65535):
            return {"values": {"name": name, "parent node index": parent, "first child node index": child, "next sibling node index": 65535}}
        graph = {"values": {"nodes": [node("hands", 0, 1), node("weapon", 0)],
                            "animations": [{"values": {"node count": 2, "node list checksum": 99}}]}}
        models = {1: {"datum": 1, "data": {"values": {"nodes": [node("hands", 65535)], "node list checksum": 1}}},
                  2: {"datum": 2, "data": {"values": {"nodes": [node("weapon", 65535)], "node list checksum": 2}}}}
        binding = {"model_dependencies": [{"datum": 1}, {"datum": 2}]}
        result = bind_skeleton(graph, binding, models)
        self.assertTrue(result["qualified"])
        self.assertEqual(result["components"][1]["source_component_attachments"], [{"graph_node": 1, "source_graph_parent": 0}])
        models[2]["data"]["values"]["nodes"][0]["values"]["parent node index"] = 0
        self.assertEqual(bind_skeleton(graph, binding, models)["status"], "NODE_PARENT_MISMATCH")

    def test_shared_topology_requires_complete_source_checksum_anchor(self):
        def node(name, parent, child=65535):
            return {"values": {"name": name, "parent node index": parent, "first child node index": child, "next sibling node index": 65535}}
        graph = {"values": {"nodes": [node("root", 0, 1), node("child", 0)],
                            "animations": [{"values": {"node count": 2, "node list checksum": 7}}]}}
        model = {"datum": 1, "data": {"values": {"nodes": [node("root", 65535, 1), node("child", 0)], "node list checksum": 7}}}
        subset = {"datum": 2, "data": {"values": {"nodes": [node("root", 65535)], "node list checksum": 8}}}
        binding = {"model_dependencies": [{"datum": 1}, {"datum": 2}]}
        result = bind_skeleton(graph, binding, {1: model, 2: subset})
        self.assertEqual(result["status"], "SOURCE_ANCHORED_SHARED_TOPOLOGY")
        self.assertEqual(result["complete_graph_model_anchors"], [1])
        self.assertEqual(result["shared_graph_indices"], [0])
        model["data"]["values"]["node list checksum"] = 99
        self.assertEqual(bind_skeleton(graph, binding, {1: model, 2: subset})["status"], "AMBIGUOUS_MODEL_COMPONENTS")
        model["data"]["values"]["node list checksum"] = 7
        model["data"]["values"]["nodes"][0]["values"]["first child node index"] = 65535
        self.assertEqual(bind_skeleton(graph, binding, {1: model, 2: subset})["status"], "NODE_CHILD_MISMATCH")

    def test_limits_cancel_source_binding_and_frame_bounds(self):
        reader, definitions, models, _ = fixture()
        for limits in (AnimationLimits(structures=1), AnimationLimits(frames=1), AnimationLimits(node_frames=1), AnimationLimits(retained_bytes=1)):
            with self.assertRaises(SourceError):
                extract_animations(reader, definitions, models, limits=limits)
        with self.assertRaises(Cancelled):
            extract_animations(reader, definitions, models, cancel=lambda: True)
        clip = extract_animations(reader, definitions, models)["graphs"][0]["data"]["values"]["animations"][0]
        with self.assertRaises(SourceError):
            decode_pose(clip, 2)
        models["source_sha256"] = "f" * 64
        with self.assertRaises(SourceError):
            extract_animations(reader, definitions, models)


if __name__ == "__main__":
    unittest.main()
