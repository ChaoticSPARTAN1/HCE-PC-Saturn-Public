"""Verify original-patch bank and bounded host cache transactions."""
import argparse
import hashlib
from itertools import combinations_with_replacement
import json
import re
from pathlib import Path
import struct
import sys
import time

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT))
from installer.cache_reader import Budget,SourceError,checked_path,stamp
from installer.source_residency import (PATCH_BYTES,SECTOR_BYTES,ResidencyLimits,build_bank,
    commit_host_plan,empty_cache,open_bank,plan_residency,read_plan)
from tools.audit_owned_inputs import private_output,write_private

MAX_INPUT_BYTES=32<<20
MAX_CAMERA_VIEWS=64
MAX_TRANSACTIONS=2200
MAX_RETAINED_IDS=2000000


def bounded_input(path,maximum=MAX_INPUT_BYTES):
    path=checked_path(path)
    with path.open('rb') as stream:
        before=stamp(stream)
        if before[2]>maximum:raise SourceError('CAPACITY','Residency input exceeds its file-byte bound')
        data=stream.read(maximum+1)
        if len(data)>maximum:raise SourceError('CAPACITY','Residency input exceeds its read-byte bound')
        if stamp(stream)!=before:raise SourceError('SOURCE_CHANGED','Residency input changed during read')
    return data


def bounded_json(data):
    def reject(_):raise SourceError('INTEGRITY','Nonfinite JSON number in residency input')
    try:value=json.loads(data,parse_constant=reject)
    except (ValueError,UnicodeError,RecursionError):raise SourceError('INTEGRITY','Malformed bounded residency JSON') from None
    if not isinstance(value,dict):raise SourceError('INTEGRITY','Residency JSON root must be an object')
    return value


def validate_requests(manifest,visibility,limits):
    for value,fields in ((manifest,('source_sha256','source_world_sha256','source_pack_sha256','patches_clut4_sha256')),(visibility,('source_sha256','canonical_sha256'))):
        if any(not isinstance(value.get(k),str) or not re.fullmatch('[0-9a-fA-F]{64}',value[k]) for k in fields):raise SourceError('INTEGRITY','Source residency lineage hash is missing or malformed')
    count=manifest.get('unique_patches');mapping=manifest.get('surface_patches');rows=visibility.get('rows')
    if not isinstance(count,int) or isinstance(count,bool) or not 0<count<=limits.patches or not isinstance(mapping,list) or not 0<len(mapping)<=limits.requests or any(not isinstance(p,int) or isinstance(p,bool) or p!=65535 and not 0<=p<count for p in mapping):raise SourceError('INTEGRITY','Invalid bounded source patch mapping')
    if not isinstance(rows,list) or len(rows)>MAX_CAMERA_VIEWS*2:raise SourceError('CAPACITY','Source camera row count exceeds the experiment bound')
    split=[];references=0
    for row in rows:
        if not isinstance(row,dict) or not isinstance(row.get('mode'),int) or row.get('mode') not in (0,1) or isinstance(row.get('mode'),bool) or not isinstance(row.get('admission'),dict):raise SourceError('INTEGRITY','Malformed source camera row')
        surfaces=row['admission'].get('surfaces');spawn=row.get('spawn')
        if not isinstance(surfaces,list) or len(surfaces)>limits.requests or not isinstance(spawn,int) or isinstance(spawn,bool) or spawn<0 or any(not isinstance(s,int) or isinstance(s,bool) or not 0<=s<len(mapping) for s in surfaces):raise SourceError('INTEGRITY','Malformed source camera surface membership')
        references+=len(surfaces)
        if references>MAX_RETAINED_IDS:raise SourceError('CAPACITY','Source camera surface references exceed the experiment bound')
        if row['mode']==1:split.append(row)
    if not split:raise SourceError('MISSING_SOURCE','No split source camera admissions supplied')
    if len(split)>MAX_CAMERA_VIEWS or len(split)*(len(split)+1)//2+3+(count+limits.slots-1)//limits.slots>MAX_TRANSACTIONS:raise SourceError('CAPACITY','Source camera pair count exceeds the transaction bound')
    return split


def main():
    parser=argparse.ArgumentParser(__doc__)
    for name in ('patch-manifest','patch-payload','target-visibility','output-directory'):parser.add_argument('--'+name,type=Path,required=True)
    parser.add_argument('--slots',type=int,default=2800)
    args=parser.parse_args();out=private_output(args.output_directory/'MANIFEST.json').parent
    if out.exists():raise SourceError('OUTPUT_EXISTS','Choose a new private residency experiment directory')
    limits=ResidencyLimits(slots=args.slots);budget=Budget(limits.seconds);started=time.perf_counter()
    manifest_data=bounded_input(args.patch_manifest);visibility_data=bounded_input(args.target_visibility);payload=bounded_input(args.patch_payload);manifest=bounded_json(manifest_data);visibility=bounded_json(visibility_data);sha=lambda p:hashlib.sha256(bounded_input(p)).hexdigest()
    split=validate_requests(manifest,visibility,limits)
    if type(manifest.get('size')) is not int or manifest['size']!=16 or len(payload)!=manifest['unique_patches']*PATCH_BYTES or visibility.get('source_sha256')!=manifest.get('source_sha256') or visibility.get('canonical_sha256')!=manifest.get('source_world_sha256'):
        raise SourceError('INTEGRITY','Original patch and target visibility lineage differs')
    manifest_hash=hashlib.sha256(manifest_data).hexdigest();visibility_hash=hashlib.sha256(visibility_data).hexdigest();payload_hash=hashlib.sha256(payload).hexdigest()
    data,checksums=build_bank(payload,payload_sha256=manifest['patches_clut4_sha256'],manifest_sha256=manifest_hash,limits=limits,cancel=lambda:(budget.check() or False))
    bank=open_bank(data,bank_sha256=hashlib.sha256(data).hexdigest(),manifest_sha256=manifest_hash,limits=limits,cancel=lambda:(budget.check() or False))
    surface_patches=manifest['surface_patches']
    def requests():
        for index,(first,second) in enumerate(combinations_with_replacement(split,2)):
            budget.check();surfaces=sorted(set(first['admission']['surfaces'])|set(second['admission']['surfaces']))
            patches=sorted({surface_patches[s] for s in surfaces if surface_patches[s]!=65535});missing=[s for s in surfaces if surface_patches[s]==65535]
            label={'kind':'source-camera-pair','spawns':[first['spawn'],second['spawn']],'surfaces':len(surfaces),'unsupported_surfaces':missing}
            yield label,patches
            if index==0:yield label,patches
        for first in range(0,bank.count,args.slots):yield {'kind':'all-source-bank-stress','first':first},range(first,min(first+args.slots,bank.count))
        yield {'kind':'all-source-bank-stress-repeat','first':0},range(min(args.slots,bank.count))
    state=empty_cache(bank=bank,slots=args.slots,limits=limits);rows=[];retained_ids=0
    for label,required in requests():
        budget.check();retained_ids+=len(label.get('unsupported_surfaces',()))
        if len(rows)>=MAX_TRANSACTIONS or retained_ids>MAX_RETAINED_IDS:raise SourceError('CAPACITY','Residency result exceeds its bounded transaction or ID storage')
        plan=plan_residency(state,required,bank=bank,limits=limits);reads=[]
        def read(sector):
            budget.check();reads.append(sector);return data[sector*SECTOR_BYTES:(sector+1)*SECTOR_BYTES]
        loaded=read_plan(plan,read,bank=bank,limits=limits)
        for patch,_,pixels in loaded:
            if pixels!=payload[patch*PATCH_BYTES:(patch+1)*PATCH_BYTES]:raise SourceError('INTEGRITY','Residency experiment changed original patch storage')
        if reads!=list(plan.sectors):raise SourceError('INTEGRITY','Cold transaction repeated or missed a required sector')
        state=commit_host_plan(state,plan,loaded,bank=bank,limits=limits)
        if any(state.slots[slot]!=patch for patch,slot in plan.required_slots):raise SourceError('INTEGRITY','Committed cache omitted a required original patch')
        rows.append(dict(label,generation=state.generation,required_patches=len(required),payload_bytes=len(required)*PATCH_BYTES,hits=len(required)-len(plan.loads),cold_patches=len(plan.loads),evictions=len(plan.evictions),sector_reads=len(reads),io_bytes=len(reads)*SECTOR_BYTES,uploaded_bytes=len(loaded)*PATCH_BYTES))
    if rows[1]['cold_patches'] or rows[1]['sector_reads']:raise SourceError('INTEGRITY','Identical warm view unnecessarily reloaded original patches')
    out.mkdir(parents=True);(out/'PATCHES.BIN').write_bytes(data);(out/'patch-crc32.bin').write_bytes(b''.join(struct.pack('>I',c) for c in checksums))
    report={'schema':'source-residency-host-experiment-v1','source_sha256':manifest['source_sha256'],'source_world_sha256':manifest['source_world_sha256'],'source_pack_sha256':manifest['source_pack_sha256'],'patch_manifest_sha256':manifest_hash,'patch_payload_sha256':payload_hash,'visibility_sha256':visibility_hash,'bank_sha256':sha(out/'PATCHES.BIN'),'bank_bytes':len(data),'data_sectors':bank.sectors,'patch_crc32_sha256':sha(out/'patch-crc32.bin'),'patches':bank.count,'slots':args.slots,'slot_payload_bytes':args.slots*PATCH_BYTES,'available_vram_payload_bytes':limits.vram_bytes,'peak_source_camera_pair_payload_bytes':max(r['payload_bytes'] for r in rows if r['kind']=='source-camera-pair'),'maximum_cold_sector_reads':max(r['sector_reads'] for r in rows),'total_cold_sector_reads':sum(r['sector_reads'] for r in rows),'total_upload_bytes':sum(r['uploaded_bytes'] for r in rows),'total_evictions':sum(r['evictions'] for r in rows),'host_elapsed_seconds':time.perf_counter()-started,'exact_original_patch_bytes_verified':True,'rows':rows,'commands':sys.argv,'limits':{'input_bytes':MAX_INPUT_BYTES,'views':MAX_CAMERA_VIEWS,'transactions':MAX_TRANSACTIONS,'retained_ids':MAX_RETAINED_IDS,'seconds':limits.seconds},'limitations':['Host transaction model only; no native CD read, DMA/VDP1 ownership, palette fence, partial-scene publication or target latency qualification.','Static base/lightmap CLUT patches are explicitly lossy and incomplete; unsupported original shader channels remain open.','Source-camera candidate surfaces are not a measured GPU command count; the unchanged command capacity must be admitted independently.']}
    report['source_hashes']={p:sha(ROOT/p) for p in ('installer/source_residency.py','tools/measure_source_residency.py','tests/test_source_residency.py')}
    write_private(out/'MANIFEST.json',report)
    print('Verified original patch bank:',bank.count,'patches;',len(rows),'complete transactions;',report['total_evictions'],'evictions.')
    print('Peak source-pair payload',report['peak_source_camera_pair_payload_bytes'],'bytes; bank',len(data),'bytes. Native IO/fences remain unqualified.')


if __name__=='__main__':main()
