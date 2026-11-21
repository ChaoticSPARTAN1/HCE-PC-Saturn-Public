"""Bind a selected cache to its explicit original-image extraction receipt."""
import hashlib
import json
import re

from .cache_reader import CacheReader, SourceError, checked_path
from .xiso import XBOX_CACHES


def _sha(value):
    return isinstance(value,str) and re.fullmatch("[0-9a-f]{64}",value) is not None


def xbox_extraction_lineage(reader, manifest_path, *, expected_manifest_sha256=None):
    """Validate supplied receipt/cache binding, without rehashing original media.

    Original-image lifecycle verification belongs to the extraction operation.
    Receipt trust/expected hash is explicit; selecting a folder alone never
    establishes this chain. No adjacent files are searched automatically.
    """
    if not isinstance(reader,CacheReader) or reader.header.get("version")!=5:
        raise SourceError("UNSUPPORTED_EDITION", "Xbox source reader required")
    path=checked_path(manifest_path)
    if not 0<path.stat().st_size<=1<<20:
        raise SourceError("CAPACITY", "Extraction receipt exceeds supported size")
    with path.open("rb") as stream:
        raw=stream.read((1<<20)+1)
    if not 0<len(raw)<=1<<20:
        raise SourceError("CAPACITY", "Extraction receipt changed beyond its byte limit")
    digest=hashlib.sha256(raw).hexdigest()
    if expected_manifest_sha256 is not None and (not _sha(expected_manifest_sha256) or expected_manifest_sha256!=digest):
        raise SourceError("INTEGRITY", "Extraction receipt differs from expected identity")
    def unique(pairs):
        result={}
        for key,value in pairs:
            if key in result:
                raise SourceError("INTEGRITY", "Duplicate extraction receipt key")
            result[key]=value
        return result
    try:
        manifest=json.loads(raw,object_pairs_hook=unique)
    except (ValueError,UnicodeError,RecursionError) as error:
        raise SourceError("INTEGRITY", "Invalid extraction receipt") from error
    if not isinstance(manifest,dict) or manifest.get("schema")!="owned-xbox-extraction-v1" or manifest.get("status")!="VERIFIED_EXTRACTION" or manifest.get("partition_offset")!=0:
        raise SourceError("INTEGRITY", "Unsupported extraction receipt")
    image_bytes=manifest.get("image_bytes")
    if not isinstance(image_bytes,int) or isinstance(image_bytes,bool) or not 0<image_bytes<=64<<30 or not _sha(manifest.get("image_sha256")) or not _sha(manifest.get("extractor_sha256")):
        raise SourceError("INTEGRITY", "Invalid extraction image/tool identity")
    records=manifest.get("files")
    if not isinstance(records,list) or len(records)!=len(XBOX_CACHES):
        raise SourceError("INTEGRITY", "Extraction cache set is incomplete")
    by_name={}
    spans=[]
    for record in records:
        if not isinstance(record,dict):
            raise SourceError("INTEGRITY", "Invalid extracted-cache record")
        name=record.get("output")
        if name not in XBOX_CACHES or name in by_name or record.get("path")!="maps/"+name or not _sha(record.get("sha256")):
            raise SourceError("INTEGRITY", "Invalid extracted-cache name/hash")
        offset,size=record.get("offset"),record.get("bytes")
        if not isinstance(offset,int) or isinstance(offset,bool) or not isinstance(size,int) or isinstance(size,bool) or offset<0 or size<=0 or offset>image_bytes or size>image_bytes-offset:
            raise SourceError("INTEGRITY", "Extracted-cache extent escapes image")
        spans.append((offset,offset+size))
        by_name[name]={key:record[key] for key in ("bytes","offset","output","path","sha256")}
    spans.sort()
    if any(left[1]>right[0] for left,right in zip(spans,spans[1:])):
        raise SourceError("INTEGRITY", "Extracted-cache extents overlap")
    name=reader.header["name"]+".map"
    record=by_name.get(name)
    if record is None or reader.path.name!=name or record["sha256"]!=reader.sha256 or reader.path.stat().st_size!=record["bytes"]:
        raise SourceError("INTEGRITY", "Selected cache differs from extraction receipt")
    return {"cache":record,"extraction_receipt_sha256":digest,
            "extractor_sha256":manifest["extractor_sha256"],"iso_bytes":image_bytes,
            "iso_sha256":manifest["image_sha256"]}
