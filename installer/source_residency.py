"""Bounded original-patch sector banks and a transactional host cache model.

The model verifies admission and cold reads. It does not assert GPU ownership,
target DMA completion, publication fences or target timing qualification.
"""
from dataclasses import dataclass
import hashlib
import struct
import zlib

from .cache_reader import Budget, SourceError
from .source_surface_cache import decode_clut4

SECTOR_BYTES = 2048
PATCH_BYTES = 160
PATCHES_PER_SECTOR = 12
HEADER = struct.Struct('>4sI4H2I32s32s')


@dataclass(frozen=True)
class ResidencyLimits:
    patches: int = 100000
    requests: int = 200000
    bank_bytes: int = 32 << 20
    slots: int = 2800
    vram_bytes: int = 452352
    seconds: float = 120.0

    def __post_init__(self):
        import math
        if any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for k, v in vars(self).items() if k != 'seconds') or not isinstance(self.seconds, (int, float)) or isinstance(self.seconds, bool) or not math.isfinite(self.seconds) or not 0 < self.seconds <= 86400:
            raise SourceError('INVALID_ARGUMENT', 'Invalid patch residency limits')


class ResidencyCapacity(SourceError):
    def __init__(self, required):
        super().__init__('CAPACITY', 'Complete required patch union exceeds resident slots')
        self.required_count = required
        self.required_bytes = required * PATCH_BYTES


def _digest(value):
    try:
        result = bytes.fromhex(value)
    except (TypeError, ValueError):
        raise SourceError('INVALID_ARGUMENT', 'Invalid patch-bank SHA256') from None
    if len(result) != 32:
        raise SourceError('INVALID_ARGUMENT', 'Invalid patch-bank SHA256')
    return result


def build_bank(payload, *, payload_sha256, manifest_sha256, limits, cancel=None, progress=None):
    """Store twelve complete 16x16 original CLUT patches per aligned sector."""
    if not isinstance(payload, bytes) or not payload or len(payload) % PATCH_BYTES:
        raise SourceError('INTEGRITY', 'Patch payload is not complete 16x16 CLUT storage')
    count = len(payload) // PATCH_BYTES
    sectors = (count + PATCHES_PER_SECTOR - 1) // PATCHES_PER_SECTOR
    if count > limits.patches or (sectors + 1) * SECTOR_BYTES > limits.bank_bytes:
        raise SourceError('CAPACITY', 'Patch bank exceeds its declared byte or patch bound')
    if hashlib.sha256(payload).digest() != _digest(payload_sha256):
        raise SourceError('INTEGRITY', 'Patch payload hash differs from the retained source manifest')
    budget = Budget(limits.seconds, cancel, progress)
    header = HEADER.pack(b'HCPB', 1, 16, 16, PATCH_BYTES, PATCHES_PER_SECTOR, count, sectors, _digest(payload_sha256), _digest(manifest_sha256))
    result = bytearray(header + struct.pack('>I', zlib.crc32(header)))
    result.extend(bytes(SECTOR_BYTES - len(result)))
    checksums = []
    for sector in range(sectors):
        budget.check(stage='patch-bank',completed=sector,total=sectors)
        first = sector * PATCHES_PER_SECTOR
        block = payload[first * PATCH_BYTES:(first + PATCHES_PER_SECTOR) * PATCH_BYTES]
        for offset in range(0, len(block), PATCH_BYTES):
            patch = block[offset:offset + PATCH_BYTES]
            decode_clut4(patch, width=16, height=16)
            checksums.append(zlib.crc32(patch))
        result.extend(block)
        result.extend(bytes(SECTOR_BYTES - len(block)))
    return bytes(result), tuple(checksums)


@dataclass(frozen=True)
class PatchBank:
    count: int
    sectors: int
    payload_sha256: str
    manifest_sha256: str
    bank_sha256: str
    patch_crc32: tuple


def open_bank(data, *, bank_sha256, manifest_sha256, limits, cancel=None):
    """Verify the complete private bank before using it as the host oracle."""
    if not isinstance(data, bytes) or len(data) > limits.bank_bytes or len(data) < SECTOR_BYTES * 2 or len(data) % SECTOR_BYTES:
        raise SourceError('INTEGRITY', 'Invalid source patch-bank storage bound')
    if hashlib.sha256(data).digest() != _digest(bank_sha256):
        raise SourceError('INTEGRITY', 'Patch bank differs from its exact receipt hash')
    magic, version, width, height, stride, per_sector, count, sectors, payload_hash, manifest_hash = HEADER.unpack_from(data)
    if (magic, version, width, height, stride, per_sector) != (b'HCPB', 1, 16, 16, PATCH_BYTES, PATCHES_PER_SECTOR) or not 0 < count <= limits.patches or sectors != (count + 11) // 12 or len(data) != (sectors + 1) * SECTOR_BYTES:
        raise SourceError('INTEGRITY', 'Invalid source patch-bank header or dimensions')
    if manifest_hash != _digest(manifest_sha256) or struct.unpack_from('>I', data, HEADER.size)[0] != zlib.crc32(data[:HEADER.size]) or any(data[HEADER.size + 4:SECTOR_BYTES]):
        raise SourceError('INTEGRITY', 'Patch-bank header lineage, CRC or padding differs')
    budget = Budget(limits.seconds, cancel)
    digest = hashlib.sha256()
    checksums = []
    for sector in range(sectors):
        budget.check()
        take = min(12, count - sector * 12)
        block = data[(sector + 1) * SECTOR_BYTES:(sector + 2) * SECTOR_BYTES]
        if any(block[take * PATCH_BYTES:]):
            raise SourceError('INTEGRITY', 'Source patch-bank sector padding is nonzero')
        digest.update(block[:take * PATCH_BYTES])
        for i in range(take):
            patch = block[i * PATCH_BYTES:(i + 1) * PATCH_BYTES]
            decode_clut4(patch, width=16, height=16)
            checksums.append(zlib.crc32(patch))
    if digest.digest() != payload_hash:
        raise SourceError('INTEGRITY', 'Source patch-bank payload does not match its retained hash')
    return PatchBank(count, sectors, payload_hash.hex(), manifest_hash.hex(), _digest(bank_sha256).hex(), tuple(checksums))


@dataclass(frozen=True)
class CacheState:
    bank_sha256: str
    generation: int
    slots: tuple
    last_use: tuple


@dataclass(frozen=True)
class CachePlan:
    previous: CacheState
    resulting: CacheState
    required_slots: tuple
    loads: tuple
    evictions: tuple
    sectors: tuple


def empty_cache(*, bank, slots, limits):
    if not isinstance(slots, int) or isinstance(slots, bool) or not 0 < slots <= limits.slots or slots * PATCH_BYTES > limits.vram_bytes:
        raise SourceError('CAPACITY', 'Resident patch slots exceed the admitted VRAM extent')
    return CacheState(bank.bank_sha256, 0, (None,) * slots, (0,) * slots)


def plan_residency(state, required, *, bank, limits, cancel=None):
    """Keep hits; evict only non-required entries. No partial admission or mutation."""
    budget = Budget(limits.seconds, cancel)
    if not isinstance(state, CacheState) or state.bank_sha256 != bank.bank_sha256 or not isinstance(state.slots,tuple) or not isinstance(state.last_use,tuple) or not isinstance(state.generation,int) or isinstance(state.generation,bool) or not 0 <= state.generation < 0xffffffff or not 0 < len(state.slots) <= limits.slots or len(state.slots) != len(state.last_use) or len(state.slots) * PATCH_BYTES > limits.vram_bytes:
        raise SourceError('INVALID_ARGUMENT', 'Invalid immutable resident-cache state')
    occupied = [p for p in state.slots if p is not None]
    if any(not isinstance(p, int) or isinstance(p, bool) or not 0 <= p < bank.count for p in occupied) or len(set(occupied)) != len(occupied) or any(not isinstance(t, int) or isinstance(t, bool) or not 0 <= t <= state.generation for t in state.last_use):
        raise SourceError('INTEGRITY', 'Resident-cache identity or generation is invalid')
    requested = set()
    try:
        iterator=iter(required)
    except TypeError:
        raise SourceError('INVALID_ARGUMENT','Patch requests are not an iterable of source IDs') from None
    for index, patch in enumerate(iterator):
        budget.check()
        if index >= limits.requests:
            raise SourceError('CAPACITY', 'Patch request count exceeds the explicit bound')
        if not isinstance(patch, int) or isinstance(patch, bool) or not 0 <= patch < bank.count:
            raise SourceError('INTEGRITY', 'Requested patch escapes the original source bank')
        requested.add(patch)
    if len(requested) > len(state.slots):
        raise ResidencyCapacity(len(requested))
    lookup = {patch: slot for slot, patch in enumerate(state.slots) if patch is not None}
    available = sorted((slot for slot, patch in enumerate(state.slots) if patch not in requested), key=lambda slot: (state.slots[slot] is not None, state.last_use[slot], slot))
    slots, stamps, loads, evictions, assignments = list(state.slots), list(state.last_use), [], [], []
    for patch in sorted(requested):
        if patch in lookup:
            slot = lookup[patch]
        else:
            slot = available[len(loads)]
            if slots[slot] is not None:
                evictions.append((slots[slot], slot))
            slots[slot] = patch
            loads.append((patch, slot))
        stamps[slot] = state.generation + 1
        assignments.append((patch, slot))
    return CachePlan(state, CacheState(state.bank_sha256, state.generation + 1, tuple(slots), tuple(stamps)), tuple(assignments), tuple(loads), tuple(evictions), tuple(sorted({1 + patch // 12 for patch, _ in loads})))


def _validate_plan(plan, bank, limits):
    if not isinstance(plan,CachePlan) or not isinstance(plan.required_slots,tuple) or not isinstance(plan.loads,tuple) or not isinstance(plan.evictions,tuple) or not isinstance(plan.sectors,tuple) or not isinstance(plan.resulting,CacheState) or len(plan.required_slots)>limits.slots or len(plan.loads)>limits.slots or len(plan.evictions)>limits.slots or len(plan.sectors)>bank.sectors or any(not isinstance(v,tuple) or len(v)!=2 for v in plan.required_slots):
        raise SourceError('INTEGRITY','Invalid host cache transaction descriptor')
    expected=plan_residency(plan.previous,(p for p,_ in plan.required_slots),bank=bank,limits=limits)
    if plan!=expected:
        raise SourceError('INTEGRITY','Host cache transaction differs from complete bounded admission')


def read_plan(plan, read_sector, *, bank, limits, cancel=None):
    """Read each cold sector once and verify every requested original patch.

    Returns host bytes for later upload. Returning bytes does not publish a GPU
    command or qualify a target fence. A failed read leaves immutable state intact.
    """
    _validate_plan(plan,bank,limits)
    if len(plan.loads) > limits.slots or len(plan.sectors) > bank.sectors:
        raise SourceError('CAPACITY', 'Cold patch transaction exceeds declared bounds')
    budget = Budget(limits.seconds, cancel)
    loaded = []
    for sector in plan.sectors:
        budget.check()
        if not 1 <= sector <= bank.sectors:
            raise SourceError('INTEGRITY', 'Cold patch sector escapes the original bank')
        block = read_sector(sector)
        if not isinstance(block, bytes) or len(block) != SECTOR_BYTES:
            raise SourceError('INTEGRITY', 'Cold patch sector read is short or malformed')
        occupied = min(12, bank.count - (sector - 1) * 12)
        if any(block[occupied * PATCH_BYTES:]):
            raise SourceError('INTEGRITY', 'Cold patch sector padding differs')
        for patch, slot in plan.loads:
            if 1 + patch // 12 == sector:
                offset = (patch % 12) * PATCH_BYTES
                payload = block[offset:offset + PATCH_BYTES]
                if zlib.crc32(payload) != bank.patch_crc32[patch]:
                    raise SourceError('INTEGRITY', 'Cold patch differs from the retained source bytes')
                loaded.append((patch, slot, payload))
    if len(loaded) != len(plan.loads):
        raise SourceError('INTEGRITY', 'Cold patch transaction did not load every required entry')
    return tuple(loaded)


def commit_host_plan(state, plan, loaded, *, bank,limits):
    """Apply the complete verified host transaction; no target publication claim."""
    _validate_plan(plan,bank,limits)
    if not isinstance(loaded,(tuple,list)) or len(loaded) != len(plan.loads) or any(not isinstance(v,tuple) or len(v)!=3 or not isinstance(v[0],int) or isinstance(v[0],bool) or not isinstance(v[1],int) or isinstance(v[1],bool) or not isinstance(v[2],bytes) for v in loaded):
        raise SourceError('INTEGRITY', 'Malformed host cache upload transaction')
    if state != plan.previous or {(p, s) for p, s, _ in loaded} != set(plan.loads):
        raise SourceError('INTEGRITY', 'Stale or incomplete host cache transaction')
    for patch, _, data in loaded:
        if len(data) != PATCH_BYTES or zlib.crc32(data) != bank.patch_crc32[patch]:
            raise SourceError('INTEGRITY', 'Host upload bytes differ from the original patch')
    return plan.resulting
