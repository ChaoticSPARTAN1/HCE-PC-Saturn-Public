"""Unit tests for Phase 2 gameplay rule cooking across all 10 weapons, zoom, and powerups."""

import copy
import math
import unittest

from installer.cache_reader import SourceError
from installer.gameplay_runtime import (
    NTSC_TICKS,
    Q16,
    RETAIL_NEEDLER_SUPERCOMBINE_COUNT,
    WEAPON_BATTERY_FLAG,
    WEAPON_NAMES,
    XBE_SHA256,
    RetailPhysics,
    _flamethrower_burn_rules,
    _needler_rules,
    _plasma_stun_rules,
    _powerups_native,
    _weapon_aim,
    _weapon_native,
    _weapon_zoom,
    render_gameplay_header,
)
from installer.source_catalog import MAPS


def _node(fields_map):
    rows = []
    for name, value in fields_map.items():
        if isinstance(value, tuple) and len(value) == 2 and value[0] == "datum":
            rows.append({"name": name, "values": [{"datum": value[1]}]})
        elif isinstance(value, tuple) and len(value) == 2 and value[0] == "pair":
            rows.append({"name": name, "values": [{"value": value[1][0]}, {"value": value[1][1]}]})
        elif isinstance(value, tuple) and len(value) == 2 and value[0] == "vec":
            rows.append({"name": name, "values": [{"value": list(value[1])}]})
        else:
            rows.append({"name": name, "values": [{"value": value}]})
    return {"fields": rows}


def _jpt(name, *, base=10.0, low=12.0, high=14.0, rad=(0.0, 0.0), core=0.0,
         side=0, flags=0, damage_flags=0, stun=0.0, max_stun=0.0, stun_time=0.0,
         acc=(0.0, 0.0, 0.0), body=1.0, shield=1.0):
    return {
        "class": "jpt!",
        "name": name,
        "data": _node({
            "flags": flags,
            "radius": ("pair", rad),
            "damage side effect": side,
            "damage flags": damage_flags,
            "damage aoe core radius": core,
            "damage lower bound": base,
            "damage upper bound": ("pair", (low, high)),
            "damage stun": stun,
            "damage maximum stun": max_stun,
            "damage stun time": stun_time,
            "damage instantaneous acceleration": ("vec", acc),
            "cyborg armor": body,
            "cyborg energy shield": shield,
        }),
    }


def _health():
    return {
        "body_material": "cyborg armor",
        "shield_material": "cyborg energy shield",
        "raw_body_material": {"body damage multiplier": 1.0, "shield damage multiplier": 1.0},
        "raw_health": {"maximum body vitality": 75.0, "maximum shield vitality": 75.0},
        "acceleration_scale": 0.7,
    }


def _physics():
    return RetailPhysics(XBE_SHA256, 0.003565, 90)


def _weapon_fixture(
    name,
    *,
    datum=0xE1740100,
    cache_sha="a" * 64,
    weapon_flags=0,
    zoom_levels=0,
    zoom_range=(0.0, 0.0),
    autoaim=(0.1, 25.0, 0.2, 25.0, 0.0),
    trigger_flags=0,
    rof=(3.5, 3.5),
    acc=1.0,
    dec=1.0,
    pps=1,
    rps=1,
    err=(0.01, 0.02),
    proj_name="weapons\\test\\proj",
    proj_flags=0,
    timer=(0.0, 0.0),
    det_mode=1,
    vel=(10.0, 10.0),
    air_range=(0.0, 100.0),
    max_range=40.0,
    grav=1.0,
    rad=0.0,
    guid=0.0,
    impact=None,
    attached=None,
    terminal=None,
    super_det=None,
    burn_effect=None,
    mag=(12, 60, 120, 12, 0.0, 0),
    reload_frames=60,
    extra_triggers=None,
    has_contrail=False,
):
    weap_tag = {
        "class": "weap",
        "datum": datum,
        "name": name,
        "data": _node({
            "weapon flags": weapon_flags,
            "zoom levels": zoom_levels,
            "zoom magnification range": ("pair", zoom_range),
            "autoaim angle": autoaim[0],
            "autoaim range": autoaim[1],
            "magnetism angle": autoaim[2],
            "magnetism range": autoaim[3],
            "deviation angle": autoaim[4],
        }),
    }
    trig_node = _node({
        "flags": trigger_flags,
        "magazine": 0,
        "maximum rate of fire": ("pair", rof),
        "firing acceleration rate": acc,
        "firing deceleration rate": dec,
        "projectiles per shot": pps,
        "rounds per shot": rps,
        "error angle": ("pair", err),
        "charging time": 0.0,
        "spew time": 0.0,
        "distribution function": 0,
        "distribution angle": 0.0,
        "projectiles between contrails": 2,
    })
    proj_node = _node({
        "flags": proj_flags,
        "timer": ("pair", timer),
        "arming time": 0.0,
        "detonation timer starts": det_mode,
        "initial velocity": vel[0],
        "final velocity": vel[1],
        "air damage range": ("pair", air_range),
        "maximum range": max_range,
        "air gravity scale": grav,
        "collision radius": rad,
        "guided angular velocity": guid,
        "minimum velocity": 0.0,
    })
    attachments = [{"tag": {"class": "cont", "datum": 1, "path": "cont"}}] if has_contrail else []
    triggers = [{
        "tag_fields": trig_node,
        "projectile": {"class": "proj", "name": proj_name, "data": proj_node},
        "impact_damage": impact,
        "attached_damage": attached,
        "terminal_damage": terminal or [],
        "super_detonation_damage": super_det or [],
        "burn_effect": burn_effect,
        "projectile_visuals": {"attachments": attachments},
    }]
    if extra_triggers:
        triggers.extend(extra_triggers)
    magazines = []
    if mag is not None:
        magazines.append({
            "tag_fields": _node({
                "flags": mag[5],
                "rounds loaded maximum": mag[0],
                "rounds total initial": mag[1],
                "rounds reserved maximum": mag[2],
                "rounds reloaded": mag[3],
                "chamber time": mag[4],
                "reload time": reload_frames / NTSC_TICKS if reload_frames else 0.0,
            })
        })
    timing = [{"role": "melee", "frame_count": 40, "key_frame": 5, "animation": 1}]
    if reload_frames:
        timing.append({"role": "reload_empty", "frame_count": reload_frames, "key_frame": 0, "animation": 2})
        timing.append({"role": "reload_full", "frame_count": reload_frames, "key_frame": 0, "animation": 2})
    return {
        "source_cache_sha256": cache_sha,
        "source_map": "test",
        "tag": weap_tag,
        "triggers": triggers,
        "magazines": magazines,
        "melee": _jpt("weapons\\test\\melee", base=40.0, low=50.0, high=60.0),
        "animation_timing": timing,
    }


class GameplayRuntimePhase2Tests(unittest.TestCase):
    def test_zoom_levels_and_bounds_validation(self):
        pistol = _weapon_fixture(
            "weapons\\pistol\\pistol",
            zoom_levels=1, zoom_range=(2.0, 2.0),
            impact=_jpt("weapons\\pistol\\bullet", base=25.0, low=25.0, high=25.0, damage_flags=2),
        )
        native, issues = _weapon_native(pistol, _health(), _physics())
        self.assertEqual(issues, [])
        self.assertEqual((native["zoom_levels"], native["zoom_min_q8"], native["zoom_max_q8"]), (1, 512, 512))
        self.assertEqual(native["ammo_kind"], 0)
        self.assertEqual(native["direct_ready"], 1)
        self.assertEqual(native["weapon_datum"], 0xE1740100)

        sniper = _weapon_fixture(
            "weapons\\sniper rifle\\sniper rifle",
            zoom_levels=2, zoom_range=(2.0, 8.0),
            rof=(2.0, 2.0),
            impact=_jpt("weapons\\sniper rifle\\sniper bullet", base=101.0, low=101.0, high=101.0, damage_flags=2),
        )
        sn, issues = _weapon_native(sniper, _health(), _physics())
        self.assertEqual(issues, [])
        self.assertEqual((sn["zoom_levels"], sn["zoom_min_q8"], sn["zoom_max_q8"]), (2, 512, 2048))

        bad_zoom = _node({"zoom levels": 2, "zoom magnification range": ("pair", (0.5, 8.0))})
        with self.assertRaises(SourceError) as err:
            _weapon_zoom(bad_zoom)
        self.assertEqual(err.exception.code, "UNSUPPORTED_EDITION")

    def test_plasma_rifle_battery_ramp_drag_and_stun(self):
        pr = _weapon_fixture(
            "weapons\\plasma rifle\\plasma rifle",
            weapon_flags=WEAPON_BATTERY_FLAG,
            rof=(7.0, 10.0), acc=0.01851852, dec=0.13333334, rps=0,
            vel=(1.6666667, 0.8333334), air_range=(20.0, 50.0), max_range=0.0, grav=0.0,
            impact=_jpt("weapons\\plasma rifle\\bolt", base=10.0, low=12.0, high=14.0,
                        stun=1.0, max_stun=1.0, stun_time=0.15, body=0.5, shield=2.0),
            mag=(0, 0, 0, 0, 0.0, 0), reload_frames=0,
        )
        native, issues = _weapon_native(pr, _health(), _physics())
        self.assertEqual(issues, [])
        self.assertEqual(native["ammo_kind"], 1)
        self.assertEqual(native["plasma_rifle_ready"], 1)
        self.assertEqual(native["direct_ready"], 0)
        self.assertEqual(native["interval_min_q16"], 3 * Q16)
        self.assertGreater(native["interval_max_q16"], native["interval_min_q16"])
        self.assertEqual(native["range"], 50 * Q16)
        self.assertGreater(native["deceleration_q24"], 0)
        self.assertGreater(native["fire_rate_rise_q24"], 0)
        self.assertGreater(native["fire_rate_fall_q24"], 0)

        movement = _node({"stun turning penalty": 0.8, "stun movement penalty": 0.8})
        stun = _plasma_stun_rules(pr, movement)
        self.assertEqual(stun["stun_ticks"], 4)
        self.assertEqual(stun["turn_scale_q16"], round(0.2 * Q16))
        self.assertEqual(stun["move_scale_q16"], round(0.2 * Q16))

        # Fail closed when stun time is missing/zero
        pr_no_stun = copy.deepcopy(pr)
        pr_no_stun["triggers"][0]["impact_damage"] = _jpt("weapons\\plasma rifle\\bolt", base=10.0, low=12.0, high=14.0)
        _, issues = _weapon_native(pr_no_stun, _health(), _physics())
        self.assertTrue(issues)
        with self.assertRaises(SourceError):
            _plasma_stun_rules(pr_no_stun, movement)

    def test_needler_and_mp_needler_homing_fuse_supercombine_and_aim(self):
        part = {"event": 0, "delay": (0.0, 0.0), "environment": 0, "violence": 0}
        needler = _weapon_fixture(
            "weapons\\needler\\mp_needler",
            rof=(3.0, 10.0), acc=0.06666667, dec=0.22222222,
            vel=(0.1666667, 0.1666667), max_range=25.0, grav=0.0,
            guid=math.radians(100.0), timer=(0.75, 0.75), det_mode=2,
            impact=_jpt("weapons\\needler\\impact damage", base=0.0, low=0.0, high=0.0, body=0.0, shield=0.0),
            attached=_jpt("weapons\\needler\\detonation damage", base=10.0, low=10.0, high=10.0),
            super_det=[{"part": part, "damage": _jpt("weapons\\needler\\explosion", base=40.0, low=60.0, high=60.0,
                                                     rad=(0.5, 1.0), acc=(2.0, 0.0, 0.0))}],
            mag=(20, 80, 80, 20, 0.0, 0), reload_frames=70,
        )
        native, issues = _weapon_native(needler, _health(), _physics())
        self.assertEqual(issues, [])
        self.assertEqual(native["needle_ready"], 1)
        self.assertEqual(native["ammo_kind"], 0)
        self.assertEqual(native["projectile_lifetime_ticks"], 0)
        self.assertEqual(native["interval_min_q16"], 3 * Q16)
        self.assertEqual(native["interval_max_q16"], 10 * Q16)

        nr = _needler_rules(needler, _health(), _physics())
        self.assertEqual(nr["fuse_ticks"], 22)
        self.assertEqual(nr["supercombine_count"], RETAIL_NEEDLER_SUPERCOMBINE_COUNT)
        self.assertGreater(nr["guidance_turn"], 0)
        self.assertEqual(nr["attached_damage"]["maximum"], 10 * Q16)
        self.assertEqual(nr["supercombine_blast"]["damage"]["maximum"], 60 * Q16)

        biped = _node({"autoaim width": 0.08})
        globals_data = {"fields": [{"name": "difficulty", "values": [{"count": 1, "items": [_node({"normal guidance vs player": 0.5})]}]}]}
        aim = _weapon_aim(needler, biped, globals_data, label="needler")
        self.assertEqual(aim["autoaim_range"], 25 * Q16)
        self.assertGreater(aim["autoaim_turn"], 0)

        # Fail closed when supercombine blast is missing
        bad_needler = copy.deepcopy(needler)
        bad_needler["triggers"][0]["super_detonation_damage"] = []
        _, issues = _weapon_native(bad_needler, _health(), _physics())
        self.assertTrue(issues)
        with self.assertRaises(SourceError):
            _needler_rules(bad_needler, _health(), _physics())

    def test_fuel_rod_and_flamethrower_and_plasma_pistol_and_powerups(self):
        part = {"event": 0, "delay": (0.0, 0.0), "environment": 0, "violence": 0}
        fuel_rod = _weapon_fixture(
            "weapons\\plasma_cannon\\plasma_cannon",
            cache_sha="b" * 64,
            weapon_flags=WEAPON_BATTERY_FLAG,
            rof=(2.2, 2.2), rps=0,
            vel=(0.5333334, 0.3333333), air_range=(0.0, 120.0), max_range=0.0, grav=1.1,
            impact=_jpt("weapons\\plasma_cannon\\impact damage", base=20.0, low=28.0, high=30.0),
            terminal=[{"part": part, "damage": _jpt("weapons\\plasma_cannon\\effects\\plasma_cannon_explosion",
                                                    base=60.0, low=85.0, high=90.0, rad=(0.5, 2.0), acc=(4.0, 0.0, 0.0))}],
            mag=(0, 0, 0, 0, 0.0, 0), reload_frames=0,
        )
        fr, issues = _weapon_native(fuel_rod, _health(), _physics(), map_sha256="a" * 64)
        self.assertEqual(issues, [])
        self.assertEqual(fr["fuel_rod_ready"], 1)
        self.assertEqual(fr["terminal_ready"], 0)
        self.assertEqual(fr["ammo_kind"], 1)
        self.assertEqual(fr["range"], 120 * Q16)
        self.assertEqual(fr["weapon_datum"], 0)

        flame = _weapon_fixture(
            "weapons\\flamethrower\\flamethrower",
            rof=(12.0, 12.0), pps=2, rps=2,
            vel=(0.12, 0.0), air_range=(100.0, 100.0), max_range=16.0, grav=0.0, rad=0.5,
            timer=(1.3, 8.0), det_mode=0,
            impact=_jpt("weapons\\flamethrower\\impact damage", base=18.0, low=20.0, high=23.0, rad=(0.4, 0.5)),
            terminal=[{"part": part, "damage": _jpt("weapons\\flamethrower\\explosion", base=10.0, low=12.0, high=13.0,
                                                    rad=(0.4, 0.4), core=0.1)}],
            burn_effect={"source": {"class": "effe", "datum": 9, "path": "weapons\\flamethrower\\effects\\burning"},
                         "durations": [[0.5, 1.5]]},
            mag=(100, 300, 600, 100, 0.0, 0), reload_frames=104,
        )
        fl, issues = _weapon_native(flame, _health(), _physics())
        self.assertEqual(issues, [])
        self.assertEqual(fl["burn_ready"], 1)
        self.assertEqual(fl["ammo_kind"], 0)
        self.assertEqual(fl["projectile_lifetime_ticks"], 39)
        self.assertNotIn("terminal_speed", fl)

        burn = _flamethrower_burn_rules(flame, _health())
        self.assertEqual(burn["duration_ticks"], 39)
        self.assertEqual(burn["tick_interval"], 15)
        self.assertEqual(burn["tick_damage"]["maximum"], 13 * Q16)
        self.assertEqual(burn["radius"], round(0.4 * Q16))

        # Fail closed if burn_effect missing
        bad_flame = copy.deepcopy(flame)
        bad_flame["triggers"][0]["burn_effect"] = None
        _, issues = _weapon_native(bad_flame, _health(), _physics())
        self.assertTrue(issues)
        with self.assertRaises(SourceError):
            _flamethrower_burn_rules(bad_flame, _health())

        # Plasma pistol keeps battery + datum + melee without setting valid_weapon ready flags
        pp = _weapon_fixture(
            "weapons\\plasma pistol\\plasma pistol",
            weapon_flags=WEAPON_BATTERY_FLAG,
            rof=(0.0, 0.0), rps=0,
            extra_triggers=[{"tag_fields": _node({}), "projectile": {"data": _node({})}}],
        )
        pp_row, issues = _weapon_native(pp, _health(), _physics())
        self.assertEqual(issues, [])
        self.assertEqual(pp_row["ammo_kind"], 1)
        self.assertEqual(pp_row["weapon_datum"], 0xE1740100)
        self.assertNotIn("direct_ready", pp_row)

        # Powerups fail closed if health_pack missing
        powerups = {
            "overshield": {"source": {"datum": 100}, "powerup_type": 2, "powerup_time": 60.0},
            "active_camouflage": {"source": {"datum": 200}, "powerup_type": 3, "powerup_time": 45.0},
            "health_pack": {"source": {"datum": 300}, "powerup_type": 5, "powerup_time": 1.0},
        }
        pw = _powerups_native(powerups, _health())
        self.assertEqual(pw["overshield_ticks"], 1800)
        self.assertEqual(pw["camo_ticks"], 1350)
        self.assertEqual(pw["overshield_amount"], 150 * Q16)
        self.assertEqual(pw["health_pack_amount"], 75 * Q16)
        self.assertEqual((pw["health_datum"], pw["overshield_datum"], pw["camo_datum"]), (300, 100, 200))

        del powerups["health_pack"]
        with self.assertRaises(SourceError):
            _powerups_native(powerups, _health())

    def test_render_gameplay_header_emits_phase2_substructs_deterministically(self):
        base_runtime = {
            "biped": {"radius": 1},
            "weapons": [{} for _ in WEAPON_NAMES],
            "tick_hz": 30,
            "respawn_ticks": 90,
            "suicide_penalty_ticks": 0,
            "pickup_radius": 1,
            "grenades": [{"equipment_datum": 1, "radius": 1, "maximum": 4, "initial": 2},
                         {"equipment_datum": 2, "radius": 1, "maximum": 4, "initial": 0}],
            "needler_aim": {"autoaim_range": 1638400, "magnetism_range": 1638400, "target_width": 5243,
                            "player_guidance": 32768, "autoaim_turn": 1092, "magnetism_turn": 2185, "deviation_turn": 1092},
            "needler": {"fuse_ticks": 22, "supercombine_count": 7, "guidance_turn": 546,
                        "attached_damage": {"base": 1, "minimum": 1, "maximum": 1, "flesh_modifier": 1, "shield_modifier": 1},
                        "supercombine_blast": {"damage": {"base": 1, "minimum": 1, "maximum": 1, "flesh_modifier": 1, "shield_modifier": 1},
                                               "inner": 1, "outer": 2, "core": 0, "impulse": 1}},
            "plasma_stun": {"stun_ticks": 4, "turn_scale_q16": 13107, "move_scale_q16": 13107},
            "flamethrower_burn": {"duration_ticks": 39, "tick_interval": 15,
                                  "tick_damage": {"base": 1, "minimum": 1, "maximum": 1, "flesh_modifier": 1, "shield_modifier": 1},
                                  "radius": 26214},
            "powerups": {"overshield_ticks": 1800, "camo_ticks": 1350, "overshield_amount": 9830400,
                         "health_pack_amount": 4915200, "health_datum": 300, "overshield_datum": 100, "camo_datum": 200},
        }
        rows = [{"map": name, "edition": edition, "runtime": copy.deepcopy(base_runtime)} for name, edition in MAPS]
        first = render_gameplay_header(rows)
        second = render_gameplay_header(rows)
        self.assertEqual(first, second)
        text = first.decode("ascii")
        for needle in (
            "static const HcMatchWeaponAim hc_needler_aim_",
            "static const HcMatchNeedleRules hc_needler_",
            "static const HcMatchStunRules hc_plasma_stun_",
            "static const HcMatchBurnRules hc_flamethrower_burn_",
            "static const HcMatchPowerupRules hc_powerups_",
            ".needler_aim = &hc_needler_aim_",
            ".needler = &hc_needler_",
            ".plasma_stun = &hc_plasma_stun_",
            ".flamethrower_burn = &hc_flamethrower_burn_",
            ".powerups = &hc_powerups_",
        ):
            self.assertIn(needle, text)
        # All 19 identical rows deduplicate to 1 static instance per sub-struct.
        self.assertEqual(text.count("static const HcMatchPowerupRules "), 1)


if __name__ == "__main__":
    unittest.main()
