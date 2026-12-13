"""Build the combined Saturn playtest from the local owned-input cook."""

import inspect
import struct
from pathlib import Path
from uuid import uuid4

from .cache_reader import Cancelled, SourceError, checked_path
from .xiso import _private_output

# The combined playtest uses the emulator-qualified 19-map roster.
QUALIFIED_MAPS = tuple(range(19))
QUALIFIED_VIEWMODELS_SHA256 = (
    "7e34e2d9f07873fa4d39a77e2a1933be70485826e5262bf23e1cb7be03c592c0",
    "bf61ea0d67fd464668e9dfb4472519d65efefb5ef232e8d709fdc79c36284165",
    "013e07791756266d39f037c329926d400d1a15f0c2c7e5cd729787944a29561a",
)
SHOTGUN_SOUND_SHA256 = "ffa3d67b15ecf1a3d1f845f8399c41fc42abd7dfed57783300819693fd930616"
SNIPER_SOUND_SHA256 = "19768fe2e09b5240b662a582b880175eb9b71dbb3911f583d7fcdf9c9d76a332"


def build_combined_playtest(*, assets, expected, output, cancel=None, progress=None, player_hud_enabled=True,
                            weapon_effects_enabled=None, impact_effects_enabled=None, plasma_enabled=None,
                            vehicle_preview=None, vehicle_drive=None, profile=False):
    from tools.build_saturn_render_scene import build, installed_frontend, installed_report
    from tools.deploy_sd import package

    def report(stage, done, total=5):
        if progress:
            progress({"stage": stage, "build_done": done, "build_total": total})

    if cancel and cancel():
        raise Cancelled()
    if vehicle_drive is True and vehicle_preview is False:
        raise SourceError("INVALID_ARGUMENT", "Warthog driving requires the native vehicle layer")
    target = _private_output(output)
    # Each attempt has its own private staging name so a cancelled or failed
    # attempt cannot prevent the user from building again.
    staging = _private_output(target.with_name(f"{target.name}.{uuid4().hex}.partial"))
    assets = Path(assets)
    report("build-verify", 0)
    receipt = installed_report(assets / "GAME_DATA.json", expected, "saturn-game-data-v1")
    if receipt.get("status") != "RUNTIME_INPUTS_PREPARED":
        raise SourceError("INTEGRITY", "The selected cook is missing its runtime preparation receipt.")
    reports = receipt.get("reports")
    if not isinstance(reports, dict):
        raise SourceError("INTEGRITY", "The selected cook is missing its report inventory.")

    def component(folder, schema):
        name = folder + "/MANIFEST.json"
        if name not in reports:
            raise SourceError("MISSING_SOURCE", f"The prepared cook is missing {name}.")
        return installed_report(assets / name, reports[name], schema)

    def bank(folder, row, filename):
        if not isinstance(row, dict) or row.get("file") != filename or not row.get("sha256"):
            raise SourceError("INTEGRITY", "The prepared match bank inventory differs.")
        return checked_path(assets / folder / filename), row["sha256"]

    viewmodel_source = component("viewmodels", ("saturn-gameplay-sprites-v2", "saturn-gameplay-sprites-v3"))
    use_unified_banded = isinstance(viewmodel_source.get("unified_banded"), dict)
    if use_unified_banded:
        viewmodel, viewmodel_hash = bank("viewmodels", viewmodel_source["unified_banded"], "MATCHFP.HCB")
    else:
        viewmodel, viewmodel_hash = bank("viewmodels", viewmodel_source, "MATCHFP.HCF")
    fp_arm_mask, fp_arm_mask_hash = (bank("viewmodels", viewmodel_source["fp_arm_masks"], "FPARMS.HCM")
                                     if isinstance(viewmodel_source.get("fp_arm_masks"), dict) else (None, None))
    sound_manifest = component(
        "match-audio",
        ("saturn-gameplay-sfx-v6", "saturn-gameplay-sfx-v7", "saturn-gameplay-sfx-v8"),
    )
    sound, sound_hash = bank("match-audio", sound_manifest, "MATCHSFX.HCA")
    feedback_audio, feedback_audio_hash = (bank("match-audio", sound_manifest["shield_feedback"], "SHIELD.HCA")
                                           if isinstance(sound_manifest.get("shield_feedback"), dict) else (None, None))
    powerup_audio, powerup_audio_hash = (bank("match-audio", sound_manifest["powerups"], "POWERUP.HCA")
                                         if isinstance(sound_manifest.get("powerups"), dict) else (None, None))
    voices = component("multiplayer-audio", "saturn-multiplayer-event-audio-v1")
    voice, voice_hash = bank("multiplayer-audio", voices["resident"], "MATCHVOX.HCV")
    announcer, announcer_hash = (bank("multiplayer-audio", voices["stream"], "MATCHANN.HVA")
                                  if "stream" in voices else (None, None))
    if announcer and player_hud_enabled:
        from .multiplayer_audio import STREAM_CUES
        with announcer.open("rb") as stream:
            if stream.read(16) != struct.pack(">4sIII", b"HCVA", 1, len(QUALIFIED_MAPS), len(STREAM_CUES)):
                raise SourceError("MISSING_SOURCE", "Objective audio changed. Choose Prepare game assets again.")
    hill_fx = hill_hash = None
    ctf_flags = ctf_flags_hash = None
    if announcer and player_hud_enabled and "ctf-flags/MANIFEST.json" in reports:
        ctf_manifest = component("ctf-flags", (
            "saturn-ctf-flag-sprites-v4", "saturn-ctf-flag-sprites-v3",
            "saturn-ctf-flag-sprites-v2", "saturn-ctf-flag-sprites-v1", "saturn-ctf-flags-v1"))
        if ctf_manifest["schema"] != "saturn-ctf-flag-sprites-v4":
            raise SourceError("MISSING_SOURCE", "This preparation lacks flag and skull melee animations. Choose Prepare game assets again.")
        ctf_flags, ctf_flags_hash = bank("ctf-flags", ctf_manifest, "CTFFLAG.HCF")
        if "hill" in ctf_manifest:
            hill_fx, hill_hash = bank("ctf-flags", ctf_manifest["hill"], "HILL.HFX")
    actor_receipt = component("actor-colors", ("saturn-actor-color-sprites-v1", "saturn-actor-color-sprites-v4"))
    actors, actors_hash = bank("actor-colors", actor_receipt, "ACTORCOL.HCC")
    deaths, deaths_hash = (bank("actor-colors", actor_receipt["death"], "ACTORDED.HCC")
                           if "death" in actor_receipt else (None, None))
    reticle, reticle_hash = bank("reticles", component("reticles", "saturn-reticles-v1"), "RETICLE.HUD")
    ammo, ammo_hash = bank("ammo-hud", component("ammo-hud", "saturn-ammo-hud-v1"), "AMMO.HUD")
    rifle, rifle_hash = bank("rifle-display", component("rifle-display", "saturn-rifle-display-v1"), "RIFLE.HUD")
    player_hud = player_hud_hash = None
    if player_hud_enabled:
        player_hud, player_hud_hash = bank(
            "player-hud", component("player-hud", ("saturn-player-hud-v1", "saturn-player-hud-v2",
                                                  "saturn-player-hud-v3", "saturn-player-hud-v4")), "PLAYER.HUD")
    menu = installed_frontend(assets, expected, QUALIFIED_MAPS)
    selected = menu["maps"][0]
    if vehicle_preview is None:
        vehicle_preview = (
            "vehicle-sprites/MANIFEST.json" in reports
            and "vehicles/VEHICLE-SITES.json" in reports
        )
    if vehicle_drive is None:
        vehicle_drive = vehicle_preview and "vehicles/WARTHOG-SOURCES.json" in reports
    if vehicle_drive and not vehicle_preview:
        raise SourceError("INVALID_ARGUMENT", "Warthog driving requires the native vehicle layer")
    vehicle_assets = vehicle_drive_report = None
    report("build-vehicles", 1)
    if vehicle_preview:
        atlas, atlas_sha = bank("vehicle-sprites", component("vehicle-sprites", "saturn-vehicle-sprites-v1"), "VEHICLES.HCS")
        policy_name = "vehicles/VEHICLE-SITES.json"
        if policy_name not in reports:
            raise SourceError("MISSING_SOURCE", "Prepare the original vehicle placement policy")
        policy = installed_report(assets / policy_name, reports[policy_name], "saturn-vehicle-site-policy-v1")
        if policy.get("runtime_manifest_sha256") != reports.get("worlds/saturn-maps/MAP_BUILD.json"):
            raise SourceError("INTEGRITY", "Vehicle placement policy differs from the map cook")
        vehicle_assets = (atlas, atlas_sha, policy)
        if vehicle_drive:
            source_name = "vehicles/WARTHOG-SOURCES.json"
            if source_name not in reports:
                raise SourceError("MISSING_SOURCE", "Prepare the original Warthog driving sources")
            source_sha = reports[source_name]
            source = installed_report(assets / source_name, source_sha, "saturn-warthog-sources-v1")
            vehicle_drive_report = source, source_sha
    effects, effects_hash = selected["effects"]
    weapon_effects = {}
    report("build-effects", 2)
    if weapon_effects_enabled is None:
        weapon_effects_enabled = (
            "muzzle/MANIFEST.json" in reports
            and "weapon-effects/MANIFEST.json" in reports
        )
    effect_schema = "saturn-weapon-effect-source-v1"
    impact_folder = ("impact-effects" if "impact-effects/MANIFEST.json" in reports
                     else "weapon-effects")
    need_firing = (
        weapon_effects_enabled
        or impact_effects_enabled is None
        or (impact_effects_enabled and impact_folder == "weapon-effects")
    )
    firing = (component("weapon-effects", effect_schema)
              if need_firing and "weapon-effects/MANIFEST.json" in reports else {})
    if impact_effects_enabled is None:
        impact_effects_enabled = impact_folder == "impact-effects" or firing.get("impact_materials") is True
    if impact_effects_enabled:
        impact_manifest = component(impact_folder, effect_schema) if impact_folder == "impact-effects" else firing
        impact, impact_hash = bank(impact_folder, impact_manifest, "WEAPON-FX.hsp")
        weapon_effects.update(impact_pack=impact, impact_sha=impact_hash)
    if weapon_effects_enabled:
        tracer, tracer_hash = bank("weapon-effects", firing, "WEAPON-FX.hsp")
        muzzle = component("muzzle", (None, "saturn-muzzle-viewport-spans-v1", "saturn-weap-fx-v1"))
        if muzzle.get("source_sha256") != tracer_hash or not muzzle.get("sha256"):
            raise SourceError("INTEGRITY", "The muzzle and projectile trail sources disagree.")
        muzzle_file = "WEAPFX.HCS" if muzzle.get("schema") == "saturn-weap-fx-v1" else "MUZZLE.hsp"
        weapon_effects.update(tracer_pack=tracer, tracer_sha=tracer_hash,
                              tracer_rules=selected["rules"][0], tracer_rules_sha=selected["rules"][1],
                              muzzle_pack=checked_path(assets / "muzzle" / muzzle_file),
                              muzzle_sha=muzzle["sha256"])
    if plasma_enabled is None:
        plasma_enabled = (
            (use_unified_banded or isinstance(viewmodel_source.get("banded"), dict))
            and isinstance(viewmodel_source.get("plasma_meter_source"), dict)
        )
    if plasma_enabled:
        meter, meter_hash = bank("viewmodels", viewmodel_source.get("plasma_meter_source", {}), "PLASMAMETER.hsp")
        weapon_effects.update(meter_pack=meter, meter_sha=meter_hash,
                              tracer_rules=selected["rules"][0], tracer_rules_sha=selected["rules"][1],
                              charge_audio=True)
        if not use_unified_banded:
            plasma, plasma_hash = bank("viewmodels", viewmodel_source.get("banded", {}), "PLASMAFP.HCB")
            weapon_effects.update(plasma_pack=plasma, plasma_sha=plasma_hash)
    teleporter_pack = teleporter_sha = None
    if "teleporter-fx/MANIFEST.json" in reports:
        teleporter_pack, teleporter_sha = bank(
            "teleporter-fx", component("teleporter-fx", "saturn-teleporter-fx-v1"), "TELEPORT.HCT")
    skybox_pack = skybox_sha = None
    if "skyboxes/MANIFEST.json" in reports:
        skybox_pack, skybox_sha = bank(
            "skyboxes", component("skyboxes", "saturn-skybox-v1"), "SKYBOX.HCB")
    proj_fx_pack = proj_fx_sha = None
    if "proj-fx/MANIFEST.json" in reports:
        proj_fx_pack, proj_fx_sha = bank(
            "proj-fx", component("proj-fx", "saturn-proj-fx-v1"), "PROJFX.HCP")
    shield_fx_pack = shield_fx_sha = None
    if "shield-fx/MANIFEST.json" in reports:
        shield_fx_pack, shield_fx_sha = bank(
            "shield-fx", component("shield-fx", ("saturn-shield-blood-fx-v2", "saturn-shield-fx-v1")), "SHIELDFX.HCS")
    pickups_pack = pickups_sha = None
    if "pickups/MANIFEST.json" in reports:
        pickups_pack, pickups_sha = bank(
            "pickups", component("pickups", "saturn-pickups-v1"), "PICKUPS.HCP")
    vehicle_hybrid_disc = vehicle_hybrid_sha = None
    if vehicle_preview and "vehicle-hybrid/MANIFEST.json" in reports:
        vh = component("vehicle-hybrid", "saturn-vehicle-hybrid-v1")
        if vh.get("binary_file") == "VEHHYBR.HCB" and vh.get("binary_sha256"):
            vehicle_hybrid_disc = checked_path(assets / "vehicle-hybrid/VEHHYBR.HCB")
            vehicle_hybrid_sha = vh["binary_sha256"]
    sound_v7 = sound_manifest.get("schema") in ("saturn-gameplay-sfx-v7", "saturn-gameplay-sfx-v8")
    vm_v3 = viewmodel_source.get("schema") == "saturn-gameplay-sprites-v3"
    shotgun_ok = (viewmodel_hash in QUALIFIED_VIEWMODELS_SHA256 or vm_v3) and (
        sound_hash in (SHOTGUN_SOUND_SHA256, SNIPER_SOUND_SHA256) or sound_v7)
    sniper_ok = (viewmodel_hash in QUALIFIED_VIEWMODELS_SHA256 or vm_v3) and (
        sound_hash == SNIPER_SOUND_SHA256 or sound_v7)
    optional_packs = {}
    if pickups_pack is not None and "pickups_pack" in inspect.signature(build).parameters:
        optional_packs.update(pickups_pack=pickups_pack, pickups_sha=pickups_sha)
    report("build-compile", 3)
    result = build(
        2, stream=True, map_geometry=True, interactive=True, effect_live=True,
        effect_timed=True, span_cull=True, pvs_cache=True, static_view_cache=True,
        sequential_views=True,
        selected=selected, combined_menu=menu,
        effect_pack=effects, effect_sha=effects_hash, viewmodel_pack=viewmodel, viewmodel_sha=viewmodel_hash,
        sound_pack=sound, sound_sha=sound_hash, voice_pack=voice, voice_sha=voice_hash,
        announcer_pack=announcer, announcer_sha=announcer_hash,
        ctf_flags_pack=ctf_flags, ctf_flags_sha=ctf_flags_hash,
        hill_pack=hill_fx, hill_sha=hill_hash,
        combined_shotgun=shotgun_ok, combined_sniper=sniper_ok,
        all_weapons=bool(sniper_ok),
        teleporter_pack=teleporter_pack, teleporter_sha=teleporter_sha,
        skybox_pack=skybox_pack, skybox_sha=skybox_sha,
        proj_fx_pack=proj_fx_pack, proj_fx_sha=proj_fx_sha,
        shield_fx_pack=shield_fx_pack, shield_fx_sha=shield_fx_sha,
        fp_arm_mask_pack=fp_arm_mask, fp_arm_mask_sha=fp_arm_mask_hash,
        feedback_audio_pack=feedback_audio, feedback_audio_sha=feedback_audio_hash,
        powerup_audio_pack=powerup_audio, powerup_audio_sha=powerup_audio_hash,
        compact_rifle_display=True,
        vehicle_hybrid_disc=vehicle_hybrid_disc, vehicle_hybrid_sha=vehicle_hybrid_sha,
        actor_pack=actors, actor_sha=actors_hash, actor_death_pack=deaths, actor_death_sha=deaths_hash,
        reticle_pack=reticle, reticle_sha=reticle_hash, ammo_pack=ammo, ammo_sha=ammo_hash,
        rifle_pack=rifle, rifle_sha=rifle_hash, player_hud_pack=player_hud, player_hud_sha=player_hud_hash,
        output_dir=staging, cancel=cancel, vehicle_assets=vehicle_assets, profile=profile,
        vehicle_drive_report=vehicle_drive_report, **optional_packs, **weapon_effects,
    )
    if cancel and cancel():
        raise Cancelled()
    report("build-package", 4)
    verified = package(staging / "scene.cue", staging / "scene.bin", "combined")
    expected_files = {"scene.cue": result["cue_sha256"], "scene.bin": result["bin_sha256"],
                      "title.bin": result["title_music_sha256"]}
    if {item["name"]: item["sha256"] for item in verified["files"]} != expected_files:
        raise SourceError("INTEGRITY", "The assembled disc differs from its verified build receipt.")
    _private_output(target)
    staging.rename(target)
    return {
        "output": target,
        "map_count": len(result["combined_maps"]),
        "manifest": verified,
        "features": {
            **{key: True for key in ("relief", "baked_only", "source_mips", "near32", "terrain_detail", "placement_priority", "filter_lightmaps") if menu.get(key)},
            "player_hud": bool(player_hud_enabled),
            "weapon_effects": bool(weapon_effects_enabled),
            "impact_effects": bool(impact_effects_enabled),
            "plasma": bool(plasma_enabled),
            "vehicles": bool(vehicle_preview),
            "vehicle_drive": bool(vehicle_drive),
            "vehicle_hybrid": bool(vehicle_hybrid_disc),
            "teleporters": bool(teleporter_pack),
            "skyboxes": bool(skybox_pack),
            "proj_fx": bool(proj_fx_pack),
            "shield_fx": bool(shield_fx_pack),
            "ctf_flags": bool(ctf_flags),
            "hill_fx": bool(hill_fx),
            "all_weapons": bool(sniper_ok),
            **({"pickups": True} if pickups_pack else {}),
        },
    }
