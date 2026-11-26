from dataclasses import replace
import hashlib
import struct
import tempfile
from pathlib import Path
import unittest

from installer.cache_reader import Cancelled, SourceError
from installer.source_residency import (HEADER, PATCH_BYTES, SECTOR_BYTES, ResidencyCapacity,
    ResidencyLimits, build_bank, commit_host_plan, empty_cache, open_bank, plan_residency, read_plan)
from installer.source_surface_cache import encode_clut4
from tools.measure_source_residency import MAX_CAMERA_VIEWS,bounded_input,bounded_json,validate_requests


class ResidencyTests(unittest.TestCase):
    def setUp(self):
        self.limits=ResidencyLimits(slots=3,vram_bytes=3*PATCH_BYTES)
        self.payload=b''.join(encode_clut4((0x8001+i,)*256,width=16,height=16)[0] for i in range(15))
        self.manifest=hashlib.sha256(b'bounded technical fixture').hexdigest()
        self.data,self.crcs=build_bank(self.payload,payload_sha256=hashlib.sha256(self.payload).hexdigest(),manifest_sha256=self.manifest,limits=self.limits)
        self.bank=self.open(self.data)
        self.state=empty_cache(bank=self.bank,slots=3,limits=self.limits)
    def open(self,data):
        return open_bank(data,bank_sha256=hashlib.sha256(data).hexdigest(),manifest_sha256=self.manifest,limits=self.limits)
    def plan(self,state,required):
        return plan_residency(state,required,bank=self.bank,limits=self.limits)
    def read(self,plan,reader=None):
        return read_plan(plan,reader or (lambda sector:self.data[sector*SECTOR_BYTES:(sector+1)*SECTOR_BYTES]),bank=self.bank,limits=self.limits)
    def commit(self,state,plan,loaded):
        return commit_host_plan(state,plan,loaded,bank=self.bank,limits=self.limits)
    def test_bank_roundtrip_original_bytes_and_sector_boundary(self):
        self.assertEqual((self.bank.count,self.bank.sectors),(15,2))
        self.assertEqual(self.bank.patch_crc32,self.crcs)
        plan=self.plan(self.state,[11,12,14]);calls=[]
        def read(sector):calls.append(sector);return self.data[sector*2048:(sector+1)*2048]
        loaded=self.read(plan,read)
        self.assertEqual(calls,[1,2])
        for patch,_,data in loaded:self.assertEqual(data,self.payload[patch*160:(patch+1)*160])
    def test_whole_hash_header_lineage_bounds_and_padding_fail(self):
        with self.assertRaises(SourceError):open_bank(self.data,bank_sha256='00'*32,manifest_sha256=self.manifest,limits=self.limits)
        for at in (0,8,HEADER.size,SECTOR_BYTES-1,SECTOR_BYTES+12*160,len(self.data)-1):
            damaged=bytearray(self.data);damaged[at]^=1
            with self.subTest(offset=at),self.assertRaises(SourceError):self.open(bytes(damaged))
        with self.assertRaises(SourceError):self.open(self.data[:-1])
        with self.assertRaises(SourceError):build_bank(self.payload[:-1],payload_sha256='00'*32,manifest_sha256=self.manifest,limits=self.limits)
    def test_hits_remain_and_lru_evicts_only_nonrequired_slots(self):
        first=self.plan(self.state,[0,1,2]);state=self.commit(self.state,first,self.read(first))
        hit=self.plan(state,[1]);self.assertEqual(hit.loads,());state2=self.commit(state,hit,())
        plan=self.plan(state2,[1,3,4])
        self.assertEqual(plan.required_slots,((1,1),(3,0),(4,2)))
        self.assertEqual(plan.evictions,((0,0),(2,2)))
        self.assertEqual(state.slots,(0,1,2))
    def test_capacity_failure_reports_complete_union_without_mutation(self):
        with self.assertRaises(ResidencyCapacity) as error:self.plan(self.state,[0,0,1,2,3])
        self.assertEqual((error.exception.required_count,error.exception.required_bytes),(4,640))
        self.assertEqual(self.state.generation,0)
        with self.assertRaises(SourceError):self.plan(self.state,[self.bank.count])
        with self.assertRaises(SourceError):self.plan(self.state,[True])
    def test_corrupt_short_cancelled_cold_read_never_commits(self):
        plan=self.plan(self.state,[0,12])
        def corrupt(sector):
            block=bytearray(self.data[sector*2048:(sector+1)*2048]);block[0]^=1;return bytes(block)
        with self.assertRaises(SourceError):self.read(plan,corrupt)
        with self.assertRaises(SourceError):self.read(plan,lambda _:b'')
        with self.assertRaises(Cancelled):read_plan(plan,lambda _:b'',bank=self.bank,limits=self.limits,cancel=lambda:True)
        self.assertEqual(self.state.slots,(None,None,None))
        with self.assertRaises(SourceError):self.commit(self.state,plan,())
    def test_wrong_bank_stale_or_forged_transaction_refused(self):
        with self.assertRaises(SourceError):self.plan(replace(self.state,bank_sha256='00'*32),[0])
        plan=self.plan(self.state,[0]);loaded=self.read(plan);state=self.commit(self.state,plan,loaded)
        with self.assertRaises(SourceError):self.commit(state,plan,loaded)
        forged=replace(plan,resulting=replace(plan.resulting,slots=(14,None,None)))
        with self.assertRaises(SourceError):self.read(forged)
        with self.assertRaises(SourceError):self.commit(self.state,forged,loaded)
    def test_limits_generation_and_cancellation_are_bounded(self):
        for limits in (dict(slots=0),dict(seconds=float('inf')),dict(bank_bytes=True)):
            with self.assertRaises(SourceError):ResidencyLimits(**limits)
        with self.assertRaises(SourceError):empty_cache(bank=self.bank,slots=4,limits=self.limits)
        with self.assertRaises(SourceError):self.plan(replace(self.state,generation=0xffffffff),[0])
        with self.assertRaises(Cancelled):plan_residency(self.state,[0],bank=self.bank,limits=self.limits,cancel=lambda:True)
    def test_malformed_descriptors_produce_structured_errors(self):
        with self.assertRaises(SourceError):self.plan(replace(self.state,slots=([0],None,None)),[0])
        with self.assertRaises(SourceError):self.plan(self.state,None)
        plan=self.plan(self.state,[0])
        for value in (None,(),((0,0,'x'*160),),(([0],0,b'x'*160),)):
            with self.subTest(value=value),self.assertRaises(SourceError):self.commit(self.state,plan,value)
        for forged in (replace(plan,required_slots=None),replace(plan,loads=None),replace(plan,sectors=None)):
            with self.assertRaises(SourceError):self.read(forged)
    def test_experiment_file_json_and_pair_expansion_bounds(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'bounded.bin';path.write_bytes(b'x'*17)
            with self.assertRaises(SourceError):bounded_input(path,16)
            self.assertEqual(bounded_input(path,17),b'x'*17)
        for data in (b'[]',b'{',b'{"value":NaN}'):
            with self.assertRaises(SourceError):bounded_json(data)
        manifest={'unique_patches':15,'surface_patches':[0,65535],'source_sha256':'a'*64,'source_world_sha256':'b'*64,'source_pack_sha256':'c'*64,'patches_clut4_sha256':'d'*64}
        row={'mode':1,'spawn':0,'admission':{'surfaces':[0,1]}}
        visibility={'source_sha256':'a'*64,'canonical_sha256':'b'*64,'rows':[row]}
        self.assertEqual(validate_requests(manifest,visibility,self.limits),[row])
        with self.assertRaises(SourceError):validate_requests(manifest,dict(visibility,rows=[row]*(MAX_CAMERA_VIEWS+1)),self.limits)
        with self.assertRaises(SourceError):validate_requests(dict(manifest,unique_patches='15'),visibility,self.limits)


if __name__=='__main__':unittest.main()
