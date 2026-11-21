"""Transactional local world-source conversion; never an installable game."""
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import PIL
from PIL import Image, DdsImagePlugin

from .cache_reader import Budget, CacheReader, ReadLimits, SourceError
from .pc_cache_reader import PcCacheReader
from .provenance import xbox_extraction_lineage
from .source_bitmaps import PixelLimits, load_palette
from .source_catalog import MAPS, REQUIRED
from .source_pack import PackLimits, encode_pack, inspect_pack, prepare_world_pack
from .source_pc_pack import prepare_pc_world_pack
from .source_pc_world import extract_pc_world
from .source_world import WorldLimits, extract_world, load_layouts
from .xiso import _private_output


@dataclass(frozen=True)
class SourceBuildLimits:
    per_pack_bytes: int = 256 << 20
    total_output_bytes: int = 4 << 30
    seconds: float = 1800.0

    def __post_init__(self):
        if any(not isinstance(value,int) or isinstance(value,bool) or value<=0
               for value in (self.per_pack_bytes,self.total_output_bytes)) or not isinstance(self.seconds,(int,float)) or isinstance(self.seconds,bool) or not 0<self.seconds<=86400:
            raise SourceError("INVALID_ARGUMENT", "Invalid source-build limits")


def _catalogue(catalogue):
    if not isinstance(catalogue,dict) or catalogue.get("schema")!="source-catalogue-v1" or catalogue.get("identification_complete") is not True:
        raise SourceError("MISSING_SOURCE", "A complete selected-source catalogue is required")
    sources=catalogue.get("sources")
    if not isinstance(sources,list) or len(sources)>128:
        raise SourceError("INTEGRITY", "Invalid selected-source catalogue")
    result={}
    required={edition+":"+name for name,edition in REQUIRED}
    for row in sources:
        if not isinstance(row,dict):
            raise SourceError("INTEGRITY", "Invalid selected-source row")
        if not isinstance(row.get("key"),str):
            raise SourceError("INTEGRITY", "Selected-source key must be text")
        if row.get("key") not in required:
            continue
        if row["key"] in result or row.get("status")!="IDENTIFIED" or not isinstance(row.get("path"),str) or not isinstance(row.get("sha256"),str) or not re.fullmatch("[0-9a-f]{64}",row["sha256"]):
            raise SourceError("INTEGRITY", "Selected-source identity is missing or duplicated")
        result[row["key"]]=row
    if set(result)!=required:
        raise SourceError("MISSING_SOURCE", "The selected-source catalogue omits required files")
    return result


def build_source_data(*, catalogue, output, layout_reader, definitions_root, layout_manifest,
                      palette_path, extraction_manifest=None, limits=SourceBuildLimits(), cancel=None, progress=None):
    sources=_catalogue(catalogue)
    target=_private_output(output)
    staging=_private_output(target.with_name(target.name+".partial"))
    budget=Budget(limits.seconds,cancel,progress)
    def stopped():
        budget.check()
        return False
    modules=("build_sources.py","cache_reader.py","pc_cache_reader.py","source_catalog.py","source_world.py","tag_layouts.py",
             "source_pc_world.py","source_pack.py","source_pc_pack.py","source_bitmaps.py","source_pc_bitmaps.py",
             "environment_materials.py","provenance.py")
    directory=Path(__file__).parent
    tools={name:hashlib.sha256((directory/name).read_bytes()).hexdigest() for name in modules}
    decoder_paths={"codec":Path(Image.core.__file__),"dds_plugin":Path(DdsImagePlugin.__file__)}
    decoder={"pillow_version":PIL.__version__,**{name+"_sha256":hashlib.sha256(path.read_bytes()).hexdigest()
                                               for name,path in decoder_paths.items()}}
    budget.check(stage="prepare-world-sources",maps_done=0,maps_total=19)
    definitions=load_layouts(reader_path=layout_reader,definition_root=definitions_root,manifest_path=layout_manifest)
    palette=load_palette(palette_path)
    staging.mkdir(parents=True,exist_ok=False)
    (staging/"worlds").mkdir()
    (staging/"canonical").mkdir()
    used=0
    rows=[]
    extraction_hash=catalogue.get("extraction_manifest_sha256")
    def write(path,payload):
        nonlocal used
        if len(payload)>limits.total_output_bytes-used:
            raise SourceError("CAPACITY", "World-source build exceeds total output budget")
        budget.check()
        with path.open("xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        used+=len(payload)
    for number,(name,edition) in enumerate(MAPS):
        budget.check(stage="world-source",source=edition+":"+name,maps_done=number,maps_total=len(MAPS))
        selected=sources[edition+":"+name]
        reader=(CacheReader if edition=="xbox" else PcCacheReader)(selected["path"],limits=ReadLimits(),cancel=stopped)
        if reader.sha256!=selected["sha256"] or reader.header["name"]!=name or reader.header["kind"]!=1:
            raise SourceError("INTEGRITY", "Selected multiplayer source changed after identification")
        world=(extract_world if edition=="xbox" else extract_pc_world)(reader,definitions,limits=WorldLimits(output_bytes=limits.per_pack_bytes),cancel=stopped)
        canonical=(json.dumps(world,sort_keys=True,indent=2,allow_nan=False)+"\n").encode()
        write(staging/"canonical"/(name+".json"),canonical)
        pack_limits=PackLimits(bytes=limits.per_pack_bytes)
        if edition=="xbox":
            pack=prepare_world_pack(reader,definitions,world,limits=pack_limits,pixel_limits=PixelLimits(),palette=palette,cancel=stopped)
            if extraction_manifest is not None:
                lineage=xbox_extraction_lineage(reader,extraction_manifest,expected_manifest_sha256=extraction_hash)
                extraction_hash=lineage["extraction_receipt_sha256"]
                pack.metadata["owned_input_lineage"]=lineage
            else:
                pack.metadata["owned_input_lineage"]={"status":"SELECTED_CACHE_ONLY","source_sha256":reader.sha256}
        else:
            pack=prepare_pc_world_pack(reader,definitions,world,resource_path=sources["pc:bitmaps"]["path"],
                                      expected_resource_sha256=sources["pc:bitmaps"]["sha256"],limits=pack_limits,
                                      palette=palette,cancel=stopped)
        budget.check()
        payload=encode_pack(pack,limit=limits.per_pack_bytes)
        inspected=inspect_pack(payload,limit=limits.per_pack_bytes)
        if inspected.get("source_sha256")!=reader.sha256 or inspected.get("target_ready") is not False:
            raise SourceError("INTEGRITY", "World-source pack identity or qualification differs")
        write(staging/"worlds"/(name+".hcsw"),payload)
        rows.append({"map":name,"edition":edition,"source_sha256":reader.sha256,
                     "canonical_sha256":hashlib.sha256(canonical).hexdigest(),"pack_sha256":hashlib.sha256(payload).hexdigest(),
                     "pack_bytes":len(payload),"counts":pack.metadata["counts"],"target_ready":False})
    for name,digest in tools.items():
        if hashlib.sha256((directory/name).read_bytes()).hexdigest()!=digest:
            raise SourceError("INTEGRITY", "Source conversion code changed during the build")
    for name,path in decoder_paths.items():
        if hashlib.sha256(path.read_bytes()).hexdigest()!=decoder[name+"_sha256"]:
            raise SourceError("INTEGRITY", "Image decoder changed during the build")
    manifest={"schema":"world-source-build-v1","status":"WORLD_SOURCE_DATA_COMPLETE","maps":rows,
              "map_count":len(rows),"tools":tools,"decoder":decoder,"layout_reader_sha256":definitions.reader_sha256,
              "layout_manifest_sha256":definitions.source_manifest_sha256,"data_output_bytes":used,
              "game_ready":False,"target_ready":False,
              "remaining":["Full shader/material/sky/object evaluation and runtime residency",
                           "Actors/viewmodels/vehicles/animation/effects/audio/gameplay/menu conversion",
                           "Target game compilation, image packaging and installation"]}
    budget.check(stage="verify-world-source-output",maps_done=19,maps_total=19)
    for row in rows:
        budget.check(stage="verify-world-source-output",source=row["map"])
        path=staging/"worlds"/(row["map"]+".hcsw")
        digest=hashlib.sha256()
        count=0
        with path.open("rb") as stream:
            while block:=stream.read(1<<20):
                budget.check()
                count+=len(block)
                if count>row["pack_bytes"]:
                    raise SourceError("INTEGRITY", "World-source output grew during readback")
                digest.update(block)
        if count!=row["pack_bytes"] or digest.hexdigest()!=row["pack_sha256"]:
            raise SourceError("INTEGRITY", "World-source output readback differs")
    write(staging/"SOURCE_BUILD.json",(json.dumps(manifest,sort_keys=True,indent=2)+"\n").encode())
    budget.check(stage="complete-world-sources",maps_done=19,maps_total=19)
    root=Path(__file__).resolve().parents[1]
    for path in (staging.resolve(strict=True),target.resolve()):
        if not any(path.is_relative_to((root/name).resolve()) for name in (".private","build")):
            raise SourceError("INVALID_ARGUMENT", "World-source promotion escaped private output")
    if target.exists() or staging.is_symlink() or getattr(staging.lstat(),"st_file_attributes",0)&0x400:
        raise SourceError("INTEGRITY", "World-source destination changed before promotion")
    staging.rename(target)
    return manifest
