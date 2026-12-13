"""Contract checks for receiver matching without retail cache fixtures."""

from types import SimpleNamespace
import unittest
from unittest.mock import patch

from installer.cache_reader import Budget, Cancelled, SourceError
from installer.receiver_sites import BASE_PATH, ONE, _map_sites, _match_sites, receiver_sites
from installer.map_runtime_placements import FLAG, OBJECT
from installer.source_catalog import MAPS


def base(index, x, bsp=1):
    return (x, 0, 0, index, 0, 10, 0, 0, 0, 4, 0, 0, 0, 0, -1, 0, -1, bsp)


class ReceiverSitesTests(unittest.TestCase):
    def test_reverse_doorways_beyond_half_unit(self):
        entrances = {1: (0, 0, 0), 2: (9 * ONE, 0, 0)}
        exits = {1: (9 * ONE, 0, 55000), 2: (54000, 0, 0)}
        self.assertEqual(_match_sites(0, entrances, exits, []), [])

    def test_receiver_position_is_not_the_landing(self):
        start, landing = (8 * ONE, 0, 0), (-2 * ONE, 0, 0)
        scenery = base(4, -ONE // 2)
        site, = _match_sites(7, {5: start}, {5: landing}, [scenery])
        self.assertEqual(site["exit"], list(landing))
        self.assertEqual(site["position"], list(scenery[:3]))
        self.assertEqual((site["map"], site["usage"], site["scenery_index"]), (7, 5, 4))

    def test_nearby_unrelated_entrance_is_not_a_reverse(self):
        entrances = {1: (0, 0, 0), 2: (10 * ONE, 0, 0)}
        exits = {1: (10 * ONE, 0, 0), 2: (20 * ONE, 0, 0)}
        rows = _match_sites(0, entrances, exits, [base(1, 10 * ONE), base(2, 20 * ONE)])
        self.assertEqual(len(rows), 2)

    def test_missing_ambiguous_distant_or_unused_base_fails(self):
        for bases in ([], [base(1, 0), base(2, 1)], [base(1, 17 * ONE)],
                      [base(1, 0), base(2, 17 * ONE)]):
            with self.subTest(bases=bases), self.assertRaises(SourceError):
                _match_sites(0, {0: (5 * ONE, 0, 0)}, {0: (0, 0, 0)}, bases)

    def test_base_cannot_be_reused(self):
        with self.assertRaises(SourceError):
            _match_sites(0, {0: (5 * ONE, 0, 0), 1: (8 * ONE, 0, 0)},
                         {0: (0, 0, 0), 1: (0, ONE, 0)}, [base(1, 0)])

    def test_zero_bsp_membership_is_skipped(self):
        definitions = SimpleNamespace(enums={"ScenarioNetgameFlagType": {
            "options": ["teleport from", "teleport to"]}})
        reader = SimpleNamespace(tag=lambda _: SimpleNamespace(group_name="scen", name=BASE_PATH))
        flags = bytes(16) + FLAG.pack(5 * ONE, 0, 0, 0, 0, 0, 0, 1, 0)
        flags += FLAG.pack(0, 0, 0, 1, 0, 0, 1, 1, 0)
        objects = bytes(16) + OBJECT.pack(*base(0, 0, bsp=0)) + OBJECT.pack(*base(1, 10))
        with patch("installer.receiver_sites._flags", return_value=(flags,)), \
             patch("installer.receiver_sites._objects", return_value=(objects,)):
            site, = _map_sites(reader, definitions, Budget(5), 6)
        self.assertEqual(site["scenery_index"], 1)

    def test_cache_identity_checked_before_placement_read(self):
        name, edition = MAPS[0]
        selected = {f"{edition}:{name}": {"path": "fixture", "sha256": "a" * 64}}
        reader = SimpleNamespace(sha256="b" * 64, header={"name": name, "kind": 1})
        with patch("installer.receiver_sites.CacheReader", return_value=reader), \
             self.assertRaises(SourceError) as caught:
            receiver_sites(selected, None, Budget(5))
        self.assertEqual(caught.exception.code, "INTEGRITY")

    def test_cancellation_precedes_cache_read(self):
        with self.assertRaises(Cancelled):
            receiver_sites({}, None, Budget(5, cancel=lambda: True))


if __name__ == "__main__":
    unittest.main()
