import unittest
import struct
from installer.cache_reader import SourceError
from installer.source_pose import matrix, hierarchy, skin_position, frame_transforms


class SourcePoseTests(unittest.TestCase):
    def test_source_orientation_and_parent_attachment(self):
        q = matrix((0, 0, 1, 1))
        identity = matrix((0, 0, 0, 1))
        # Child translation follows parent rotation; graph order may be child first.
        result = hierarchy([1, 65535], [(identity, (1, 0, 0)), (q, (2, 3, 4))])
        self.assertEqual(result[0][1], (2, 2, 4))

    def test_invalid_hierarchy_and_quaternion(self):
        with self.assertRaises(SourceError): matrix((0, 0, 0, 0))
        with self.assertRaises(SourceError): hierarchy([0], [(matrix((0, 0, 0, 1)), (0, 0, 0))])
        with self.assertRaises(SourceError): hierarchy([2], [(matrix((0, 0, 0, 1)), (0, 0, 0))])

    def test_original_weights_not_replaced(self):
        identity = matrix((0, 0, 0, 1))
        transforms = [(identity, (0, 0, 0)), (identity, (4, 0, 0))]
        vertex = {"position": (2, 0, 0), "weights": (0.25, 0.75), "node_indices": (0, 1)}
        self.assertEqual(skin_position(vertex, transforms), (5, 0, 0))
        vertex["node_indices"] = (0, 65535)
        with self.assertRaises(SourceError): skin_position(vertex, transforms)
        vertex["weights"] = (1, 0)
        self.assertEqual(skin_position(vertex, transforms), (2, 0, 0))

    def test_frame_type_and_bind_admission(self):
        node = {"values": {"name": "root", "parent node index": 65535,
                "first child node index": 65535, "next sibling node index": 65535,
                "default rotation": [0,0,0,1], "default translation": [1,0,0],
                "scale": 1, "rotation": [1,0,0,0,1,0,0,0,1], "translation": [-1,0,0]}}
        model = {"datum": 7,"data": {"values": {"nodes": [node],"node list checksum": 11}}}
        clip = {"values": {"node count": 1,"node list checksum": 11,"type": 0,"frame count": 1,
                "node rotation flag data": [0,0],"node transform flag data": [0,0],
                "node scale flag data": [0,0],"frame size": 0,"flags": 0,
                "offset to compressed data": 0,"frame data": {"raw": ""},
                "default data": {"raw": struct.pack("<4h4f",0,0,0,32767,3,0,0,1).hex()}}}
        graph = {"values": {"nodes": [], "animations": [clip]}}
        binding = {"model_dependencies": [{"datum": 7}]}
        transform = frame_transforms(graph,binding,{7:model},0,0)[7][0]
        self.assertEqual(transform[1], (2,0,0))
        node["values"]["translation"][0] = 0
        with self.assertRaises(SourceError): frame_transforms(graph,binding,{7:model},0,0)
        node["values"]["translation"][0] = -1
        clip["values"]["type"] = 1
        with self.assertRaises(SourceError): frame_transforms(graph,binding,{7:model},0,0)
        clip["values"]["type"] = 0
        with self.assertRaises(SourceError): frame_transforms(graph,binding,{7:model},0,1)


if __name__ == "__main__": unittest.main()
