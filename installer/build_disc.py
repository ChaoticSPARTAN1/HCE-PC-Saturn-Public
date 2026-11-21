"""Build the combined Saturn playtest from the local owned-input cook."""

from pathlib import Path
from uuid import uuid4

from .cache_reader import Cancelled, SourceError, checked_path
from .xiso import _private_output

# The combined playtest uses the emulator-qualified 19-map roster.
QUALIFIED_MAPS = tuple(range(19))
SHOTGUN_VIEWMODELS_SHA256 = "7e34e2d9f07873fa4d39a77e2a1933be70485826e5262bf23e1cb7be03c592c0"
SHOTGUN_SOUND_SHA256 = "ffa3d67b15ecf1a3d1f845f8399c41fc42abd7dfed57783300819693fd930616"


def build_combined_playtest(*, assets, expected, output, cancel=None, player_hud_enabled=True,
                            weapon_effects_enabled=False, impact_effects_enabled=False):
    from tools.build_saturn_render_scene import build, installed_frontend, installed_report
    from tools.deploy_sd import package

    if cancel and cancel():
        raise Cancelled()
    target = _private_output(output)
    # Each attempt has its own private staging name so a cancelled or failed
    # attempt cannot prevent the user from building again.
    staging = _private_output(target.with_name(f"{target.name}.{uuid4().hex}.partial"))
    assets = Path(assets)
    receipt = installed_report(assets / "GAME_DATA.json", expected, "saturn-game-data-v1")
    if receipt.get("status") != "RUNTIME_INPUTS_PREPARED":
        raise SourceError("INTEGRITY", "The selected cook is missing its runtime preparation receipt.")

    def component(folder, schema):
        name = folder + "/MANIFEST.json"
        return installed_report(assets / name, receipt["reports"][name], schema)

    def bank(folder, row, filename):
        if row.get("file") != filename or not row.get("sha256"):
            raise SourceError("INTEGRITY", "The prepared match bank inventory differs.")
        return checked_path(assets / folder / filename), row["sha256"]

    viewmodel, viewmodel_hash = bank(
        "viewmodels", component("viewmodels", ("saturn-gameplay-sprites-v2", "saturn-gameplay-sprites-v3")), "MATCHFP.HCF")
    sound, sound_hash = bank(
        "match-audio", component("match-audio", ("saturn-gameplay-sfx-v6", "saturn-gameplay-sfx-v7")), "MATCHSFX.HCA")
    voices = component("multiplayer-audio", "saturn-multiplayer-event-audio-v1")
    voice, voice_hash = bank("multiplayer-audio", voices["resident"], "MATCHVOX.HCV")
    announcer, announcer_hash = (bank("multiplayer-audio", voices["stream"], "MATCHANN.HVA")
                                  if "stream" in voices else (None, None))
    actors, actors_hash = bank(
        "actor-colors", component("actor-colors", "saturn-actor-color-sprites-v1"), "ACTORCOL.HCC")
    reticle, reticle_hash = bank("reticles", component("reticles", "saturn-reticles-v1"), "RETICLE.HUD")
    ammo, ammo_hash = bank("ammo-hud", component("ammo-hud", "saturn-ammo-hud-v1"), "AMMO.HUD")
    rifle, rifle_hash = bank("rifle-display", component("rifle-display", "saturn-rifle-display-v1"), "RIFLE.HUD")
    player_hud = player_hud_hash = None
    if player_hud_enabled:
        player_hud, player_hud_hash = bank(
            "player-hud", component("player-hud", ("saturn-player-hud-v1", "saturn-player-hud-v2",
                                                  "saturn-player-hud-v3")), "PLAYER.HUD")
    menu = installed_frontend(assets, expected, QUALIFIED_MAPS)
    selected = menu["maps"][0]
    effects, effects_hash = selected["effects"]
    weapon_effects = {}
    if weapon_effects_enabled or impact_effects_enabled:
        firing = component("weapon-effects", "saturn-weapon-effect-source-v1")
        tracer, tracer_hash = bank("weapon-effects", firing, "WEAPON-FX.hsp")
        if impact_effects_enabled:
            weapon_effects.update(impact_pack=tracer, impact_sha=tracer_hash)
    if weapon_effects_enabled:
        muzzle = component("muzzle", (None, "saturn-muzzle-viewport-spans-v1"))
        if muzzle.get("source_sha256") != tracer_hash or not muzzle.get("sha256"):
            raise SourceError("INTEGRITY", "The muzzle and projectile trail sources disagree.")
        weapon_effects.update(tracer_pack=tracer, tracer_sha=tracer_hash,
                              tracer_rules=selected["rules"][0], tracer_rules_sha=selected["rules"][1],
                              muzzle_pack=checked_path(assets / "muzzle/MUZZLE.hsp"),
                              muzzle_sha=muzzle["sha256"])
    result = build(
        2, stream=True, map_geometry=True, interactive=True, effect_live=True,
        effect_timed=True, span_cull=True, pvs_cache=True, static_view_cache=True,
        sequential_views=True,
        selected=selected, combined_menu=menu,
        effect_pack=effects, effect_sha=effects_hash, viewmodel_pack=viewmodel, viewmodel_sha=viewmodel_hash,
        sound_pack=sound, sound_sha=sound_hash, voice_pack=voice, voice_sha=voice_hash,
        announcer_pack=announcer, announcer_sha=announcer_hash,
        combined_shotgun=(viewmodel_hash, sound_hash) == (SHOTGUN_VIEWMODELS_SHA256, SHOTGUN_SOUND_SHA256),
        actor_pack=actors, actor_sha=actors_hash,
        reticle_pack=reticle, reticle_sha=reticle_hash, ammo_pack=ammo, ammo_sha=ammo_hash,
        rifle_pack=rifle, rifle_sha=rifle_hash, player_hud_pack=player_hud, player_hud_sha=player_hud_hash,
        output_dir=staging, cancel=cancel, **weapon_effects,
    )
    if cancel and cancel():
        raise Cancelled()
    verified = package(staging / "scene.cue", staging / "scene.bin", "combined")
    expected_files = {"scene.cue": result["cue_sha256"], "scene.bin": result["bin_sha256"],
                      "title.bin": result["title_music_sha256"]}
    if {item["name"]: item["sha256"] for item in verified["files"]} != expected_files:
        raise SourceError("INTEGRITY", "The assembled disc differs from its verified build receipt.")
    _private_output(target)
    staging.rename(target)
    return {"output": target, "map_count": len(result["combined_maps"]), "manifest": verified}
