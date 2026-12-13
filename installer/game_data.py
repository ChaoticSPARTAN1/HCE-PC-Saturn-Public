"""Compose the currently qualified owned-source Saturn asset cooks."""

import hashlib
import json
import os

from .build_sources import _catalogue, build_source_data
from .cache_reader import Cancelled, SourceError
from .gameplay_actor_colors import build_actor_color_bundle
from .gameplay_ammo_hud import build_ammo_hud_bundle
from .gameplay_ctf_flags import build_ctf_flag_bundle
from .gameplay_effects import build_grenade_effects, build_weapon_effects
from .gameplay_muzzle import build_muzzle_pack
from .gameplay_pickups import build_pickup_sprite_bundle
from .gameplay_proj_shield_fx import build_projectile_fx_pack
from .shield_blood_fx_cook import cook_shield_blood_fx_hcs
from .gameplay_teleporter_fx import build_teleporter_fx_pack
from .gameplay_vehicle_sources import build_vehicle_sources
from .gameplay_vehicle_sprites import build_vehicle_sprite_bundle
from .vehicle_blender import build_vehicle_hybrid_from_backups
from .dependencies import find_blender
from .gameplay_plasma_vent import build_plasma_vent_pack
from .gameplay_player_hud import build_player_hud_bundle
from .gameplay_reticles import build_reticle_bundle
from .gameplay_rifle_display import build_rifle_display_bundle
from .gameplay_runtime import build_gameplay_bundle
from .gameplay_runtime_audio import build_gameplay_sfx_from_sources
from .gameplay_runtime_sprites import build_gameplay_sprite_bundle
from .gameplay_weapon_icons import build_weapon_icon_bundle
from .map_runtime import cook_maps
from .map_runtime_vehicle import build_vehicle_policy
from .multiplayer_audio import build_multiplayer_audio_pack
from .menu_runtime import cook_menu_runtime
from .menu_runtime_mapcards import cook_menu_mapcards
from .render_runtime import cook_render_data
from .skybox_runtime import build_skybox_bundle
from .source_world import load_layouts
from .xiso import _private_output, extract_xbox_executable


def prepare_saturn_maps(*, catalogue, output, dependencies, extraction_manifest=None,
                        cancel=None, progress=None):
    layout = {key: dependencies[key] for key in ("layout_reader", "definitions_root", "layout_manifest")}
    build_source_data(catalogue=catalogue, output=output, **layout,
                      palette_path=dependencies["palette"], extraction_manifest=extraction_manifest,
                      cancel=cancel, progress=progress)
    if progress:
        progress({"stage": "cook-maps", "maps_done": 0, "maps_total": 19})
    return cook_maps(catalogue=catalogue, source_build=output, output=output / "saturn-maps",
                     **layout, cancel=cancel, progress=progress)


def prepare_game_data(*, catalogue, xbox_image, output, dependencies, decoder_tools,
                      extraction_manifest, cancel=None, progress=None, relief=False, source_mips=False, near32=False,
                      terrain=False, priority=False, filter_lightmaps=False):
    if type(filter_lightmaps) is not bool or (filter_lightmaps and near32 is not True):
        raise SourceError("INVALID_ARGUMENT", "Lightmap filtering requires adaptive textures")
    if type(priority) is not bool or (priority and near32 is not True):
        raise SourceError("INVALID_ARGUMENT", "Placement priority requires adaptive textures")
    if type(terrain) is not bool or (terrain and near32 is not True):
        raise SourceError("INVALID_ARGUMENT", "Terrain detail requires adaptive textures")
    if type(near32) is not bool or (near32 and (relief is not True or source_mips is not True)):
        raise SourceError("INVALID_ARGUMENT", "32x32 textures require live lighting and source mipmaps")
    if (type(relief) is not bool and relief != "baked") or type(source_mips) is not bool:
        raise SourceError("INVALID_ARGUMENT", "Invalid map rendering options")
    selected = _catalogue(catalogue)
    xbox_sources = [row for key, row in selected.items() if key.startswith("xbox:")]
    hashes = {row.get("lineage", {}).get("image_sha256") for row in xbox_sources
              if isinstance(row.get("lineage"), dict) and row["lineage"].get("kind") == "fresh-original-disc-extraction"}
    if (len(hashes) != 1 or None in hashes or not extraction_manifest or
        any(not isinstance(row.get("lineage"), dict) or row["lineage"].get("image_sha256") not in hashes
            for row in xbox_sources)):
        raise SourceError("MISSING_SOURCE", "Check the original Xbox backup image before preparing game assets")

    target = _private_output(output)
    staging = _private_output(target.with_name(target.name + ".partial"))
    staging.mkdir(parents=True, exist_ok=False)
    authority = staging / "authority/default.xbe"
    executable = extract_xbox_executable(xbox_image, authority, expected_image_sha256=next(iter(hashes)),
                                         cancel=cancel, progress=progress)
    maps = prepare_saturn_maps(catalogue=catalogue, output=staging / "worlds", dependencies=dependencies,
                               extraction_manifest=extraction_manifest, cancel=cancel, progress=progress)
    layout = {key: dependencies[key] for key in ("layout_reader", "definitions_root", "layout_manifest")}
    definitions = load_layouts(reader_path=layout["layout_reader"], definition_root=layout["definitions_root"],
                               manifest_path=layout["layout_manifest"])
    if progress:
        progress({"stage": "cook-render", "maps_done": 0, "maps_total": 19})
    renderer = cook_render_data(catalogue=catalogue, source_build=staging / "worlds",
                                map_build=staging / "worlds/saturn-maps", definitions=definitions,
                                output=staging / "render", xbox_executable=authority, cancel=cancel, progress=progress,
                                source_mips=source_mips)
    if progress:
        progress({"stage": "cook-gameplay", "maps_done": 0, "maps_total": 19})
    rules = build_gameplay_bundle(catalogue=catalogue, definitions=definitions, xbe_path=authority,
                                  output=staging / "gameplay", cancel=cancel, progress=progress)
    vehicles = build_vehicle_sources(catalogue=catalogue, definitions=definitions,
                                     output=staging / "vehicles", cancel=cancel, progress=progress)
    vehicle_sprites = build_vehicle_sprite_bundle(catalogue=catalogue, definitions=definitions,
        output=staging / "vehicle-sprites", palette=dependencies["palette"], cancel=cancel, progress=progress)
    vehicle_policy = build_vehicle_policy(runtime_root=staging / "worlds/saturn-maps",
        source_build=staging / "worlds", definitions=definitions, cancel=cancel, progress=progress)
    with (staging / "vehicles/VEHICLE-SITES.json").open("x", encoding="ascii", newline="\n") as stream:
        json.dump(vehicle_policy, stream, sort_keys=True, separators=(",", ":"))
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    if progress:
        progress({"stage": "cook-match-audio"})
    sfx = build_gameplay_sfx_from_sources(catalogue=catalogue, definitions=definitions,
                                          gameplay_root=staging / "gameplay", decoder_tools=decoder_tools,
                                          decoded_output=staging / "match-audio-pcm", output=staging / "match-audio",
                                          include_multiplayer=True, cancel=cancel, progress=progress)
    multiplayer_audio = build_multiplayer_audio_pack(decoded_root=staging / "match-audio-pcm",
        output=staging / "multiplayer-audio", cancel=cancel, progress=progress)
    sprites = build_gameplay_sprite_bundle(catalogue=catalogue, definitions=definitions,
                                           output=staging / "viewmodels", palette=dependencies["palette"],
                                           cancel=cancel, progress=progress)
    effects = build_grenade_effects(catalogue=catalogue, definitions=definitions,
                                    gameplay_root=staging / "gameplay", output=staging / "grenade-effects",
                                    palette=dependencies["palette"], cancel=cancel, progress=progress)
    weapon_effects = build_weapon_effects(catalogue=catalogue, definitions=definitions,
        gameplay_root=staging / "gameplay", output=staging / "weapon-effects",
        palette=dependencies["palette"], cancel=cancel, progress=progress)
    proj_fx = build_projectile_fx_pack(
        effect_pack=staging / "weapon-effects/WEAPON-FX.hsp",
        expected_effect_sha=weapon_effects["sha256"],
        output=staging / "proj-fx", cancel=cancel, progress=progress)
    shield_fx = cook_shield_blood_fx_hcs(
        catalogue=catalogue,
        definitions=definitions,
        palette=dependencies["palette"],
        output=staging / "shield-fx", cancel=cancel, progress=progress)
    teleporter_fx = build_teleporter_fx_pack(
        catalogue=catalogue, definitions=definitions,
        output=staging / "teleporter-fx", palette=dependencies["palette"],
        cancel=cancel, progress=progress)
    blender_exe = dependencies.get("blender") or find_blender()
    vehicle_hybrid = None
    if blender_exe:
        vehicle_hybrid = build_vehicle_hybrid_from_backups(
            catalogue=catalogue, definitions=definitions,
            output=staging / "vehicle-hybrid", palette=dependencies["palette"],
            blender=blender_exe, cancel=cancel, progress=progress)
    muzzle = build_muzzle_pack(catalogue=catalogue, definitions=definitions,
        effect_pack=staging / "weapon-effects/WEAPON-FX.hsp", expected_effect_sha=weapon_effects["sha256"],
        output=staging / "muzzle", palette=dependencies["palette"], cancel=cancel, progress=progress)
    vent = build_plasma_vent_pack(catalogue=catalogue, definitions=definitions,
        effect_pack=staging / "weapon-effects/WEAPON-FX.hsp", expected_effect_sha=weapon_effects["sha256"],
        xbe_path=authority, output=staging / "plasma-vent", palette=dependencies["palette"], cancel=cancel, progress=progress)
    actors = build_actor_color_bundle(catalogue=catalogue, definitions=definitions, xbe_path=authority,
                                      output=staging / "actor-colors", palette=dependencies["palette"],
                                      cancel=cancel, progress=progress)
    flags = build_ctf_flag_bundle(catalogue=catalogue, definitions=definitions,
                                 output=staging / "ctf-flags", palette=dependencies["palette"],
                                 cancel=cancel, progress=progress)
    pickups = build_pickup_sprite_bundle(catalogue=catalogue, definitions=definitions,
                                        output=staging / "pickups", palette=dependencies["palette"],
                                        cancel=cancel, progress=progress)
    reticles = build_reticle_bundle(catalogue=catalogue, definitions=definitions,
                                    output=staging / "reticles", palette=dependencies["palette"],
                                    cancel=cancel, progress=progress)
    ammo_hud = build_ammo_hud_bundle(catalogue=catalogue, definitions=definitions,
                                    output=staging / "ammo-hud", palette=dependencies["palette"],
                                    cancel=cancel, progress=progress)
    weapon_icons = build_weapon_icon_bundle(catalogue=catalogue, definitions=definitions,
        output=staging / "weapon-icons", palette=dependencies["palette"], cancel=cancel, progress=progress)
    rifle_display = build_rifle_display_bundle(catalogue=catalogue, definitions=definitions,
        output=staging / "rifle-display", palette=dependencies["palette"], cancel=cancel, progress=progress)
    if progress:
        progress({"stage": "cook-menu"})
    menu = cook_menu_runtime(catalogue=catalogue, output=staging / "menu", **layout,
                             palette_path=dependencies["palette"], decoder_tools=decoder_tools,
                             cancel=cancel, progress=progress)
    cook_menu_mapcards(catalogue=catalogue, xbox_executable=authority, definitions=definitions,
                       output=staging / "menu-cards", cancel=cancel, progress=progress)
    build_player_hud_bundle(catalogue=catalogue, definitions=definitions, output=staging / "player-hud",
                            palette=dependencies["palette"], objectives=True, cancel=cancel, progress=progress)
    skyboxes = build_skybox_bundle(catalogue=catalogue, definitions=definitions, output=staging / "skyboxes",
                                   palette=dependencies["palette"], cancel=cancel, progress=progress)
    reports = ["worlds/saturn-maps/MAP_BUILD.json", "render/RENDER_BUILD.json", "gameplay/MANIFEST.json",
               "match-audio/MANIFEST.json", "viewmodels/MANIFEST.json", "grenade-effects/MANIFEST.json",
               "actor-colors/MANIFEST.json", "reticles/MANIFEST.json", "ammo-hud/MANIFEST.json", "weapon-icons/MANIFEST.json",
               "rifle-display/MANIFEST.json", "weapon-effects/MANIFEST.json", "muzzle/MANIFEST.json", "menu/MENU-RUNTIME.json",
               "menu-cards/MENU-CARDS.json", "plasma-vent/MANIFEST.json", "multiplayer-audio/MANIFEST.json",
               "render/MATERIAL_INPUTS.json", "player-hud/MANIFEST.json", "ctf-flags/MANIFEST.json",
               "pickups/MANIFEST.json",
               "vehicles/WARTHOG-SOURCES.json", "vehicles/VEHICLE-SITES.json", "vehicle-sprites/MANIFEST.json",
               "proj-fx/MANIFEST.json", "shield-fx/MANIFEST.json", "teleporter-fx/MANIFEST.json",
               "skyboxes/MANIFEST.json"]
    if relief:
        from .relief import cook
        digest = hashlib.sha256((staging / "render/RENDER_BUILD.json").read_bytes()).hexdigest()
        cook(staging, catalogue, definitions, staging / "relief", digest, cancel, progress, near=near32, terrain=terrain,
             priority=priority, filter_lightmaps=filter_lightmaps)
        reports.append("relief/MANIFEST.json")
    if vehicle_hybrid is not None:
        reports.append("vehicle-hybrid/MANIFEST.json")
    result = {"schema": "saturn-game-data-v1", "status": "RUNTIME_INPUTS_PREPARED", "game_ready": False,
              "map_count": maps["map_count"], "menu_status": menu["status"],
              "source_mips": source_mips, "near32": near32, "terrain_detail": terrain,
              **({"filter_lightmaps": True} if filter_lightmaps else {}),
              **({"placement_priority": True} if priority else {}), "baked_only": relief == "baked",
              "ladder_face_count": maps["ladder_face_count"], "ladder_map_count": maps["ladder_map_count"],
              "unresolved_render_surfaces": sum(sum(row["unresolved_surfaces"].values()) for row in renderer["maps"]),
              "fixed_emission_lane_surfaces": sum(row["emission"]["fixed_lane_surfaces"] for row in renderer["maps"]),
              "static_emission_pass_surfaces": sum(row["emission"]["static_pass_surfaces"] for row in renderer["maps"]),
              "unresolved_emission_surfaces": sum(row["unresolved_emission_surfaces"] for row in renderer["maps"]),
              "sfx_bank_bytes": sfx["file_bytes"],
              "multiplayer_audio_bytes": multiplayer_audio["bytes"],
              "viewmodel_frames": len(sprites["frames"]),
              "warthog_source_variants": vehicles["variants"],
              "vehicle_sprite_frames": len(vehicle_sprites["variants"]) * vehicle_sprites["directions"],
              "vehicle_hybrid_models": vehicle_hybrid["model_count"] if vehicle_hybrid else 0,
              "grenade_effect_sprites": effects["unique_sprite_payloads"],
              "proj_fx_bytes": proj_fx["bytes"],
              "shield_fx_bytes": shield_fx["bytes"],
              "teleporter_fx_frames": teleporter_fx["total_frames"],
              "skybox_panoramas": len(skyboxes["skies"]),
              "muzzle_entries": muzzle.get("entries", muzzle.get("sprite_count", 0)),
              "plasma_vent_entries": vent["entries"],
              "weapon_effect_sprites": weapon_effects["unique_sprite_payloads"],
              "actor_color_variants": len(actors["colors"]),
              "ctf_flag_sprites": sum(row["kind"] == "flag" for row in flags["rows"]),
              "oddball_sprites": sum(row["kind"] == "ball" for row in flags["rows"]),
              "pickup_sprites_bytes": pickups["bytes"],
              "pickup_slots": pickups["slot_count"],
              "reticle_entries": reticles["entries"],
              "ammo_hud_entries": ammo_hud["entries"],
              "weapon_icon_entries": weapon_icons["entries"],
              "rifle_display_entries": rifle_display["entries"],
              "full_sandbox_ready": rules["full_sandbox_ready"], "retail_executable": executable,
              "reports": {name: hashlib.sha256((staging / name).read_bytes()).hexdigest() for name in reports}}
    with (staging / "GAME_DATA.json").open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(result, stream, sort_keys=True, indent=2)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    _private_output(target)
    if cancel and cancel():
        raise Cancelled()
    staging.rename(target)
    return result
