"""Optional private second pass over verified render banks. No albedo-derived normals."""
import json
import math
from pathlib import Path
import struct
import zlib
from collections import Counter
from fractions import Fraction

import numpy as np

from . import render_runtime as rr
from .cache_reader import SourceError, Budget, CacheReader, ReadLimits
from .pc_cache_reader import PcCacheReader
from .source_world import fields, _block, _dependency
from .gameplay_runtime import _effect_parts
from .source_surface_cache import decode_clut4
from .vista_mask import apply_vista_mask
from .base_materials import apply_base_materials

# Slots 0..9 are weapon IDs. Slot 9 is the terminal burn, never a muzzle flash.
# Each tuple is the source tag, the relationship and the required light tag.
# The fuel rod exhaust is not a muzzle flash.
_BINDINGS = (
    ('pistol/pistol', 'weap', 'assault rifle/muzzle flash'),
    ('assault rifle/assault rifle', 'weap', 'assault rifle/muzzle flash'),
    ('sniper rifle/sniper rifle', 'weap', 'sniper rifle/muzzle flash'),
    ('rocket launcher/rocket launcher', 'weap', 'assault rifle/muzzle flash'),
    ('needler/needler', 'weap', 'needler/muzzle flash'),
    ('plasma rifle/plasma rifle', 'weap', 'plasma rifle/muzzle flash'),
    ('shotgun/shotgun', 'weap', 'assault rifle/muzzle flash'),
    ('plasma pistol/plasma pistol', 'weap', 'plasma pistol/muzzle flash'),
    None,
    ('flamethrower/flame', 'effect', 'flamethrower/effects/burning'),
    ('frag grenade/frag grenade', 'effect', 'frag grenade/explosion'),
    ('plasma grenade/plasma grenade', 'effect', 'plasma grenade/explosion'),
    ('needler/needle', 'super detonation', 'needler/explosion'),
    ('plasma rifle/bolt', 'proj', 'plasma rifle/bolt'),
    ('plasma pistol/bolt', 'proj', 'plasma pistol/plasma'),
    ('plasma rifle/charged bolt', 'proj', 'plasma rifle/charged bolt'),
    ('frag grenade/frag grenade', 'effect', 'frag grenade/effects/grenade quickflash'),
    ('plasma pistol/plasma pistol', 'weap', 'plasma rifle/overcharge'),
    ('vehicles/scorpion/shell explosion', 'effe', 'vehicles/scorpion/shell explosion'),
    ('rocket launcher/rocket', 'effect', 'frag grenade/explosion'),
)
LIGHT_BYTES = 6 * len(_BINDINGS)
MAX_RECORDS = 4096
RECORD = struct.Struct('>3h3bB3B1x14H42b')
assert RECORD.size == 84


def require(ok, message):
    if not ok:
        raise SourceError('INTEGRITY', message)


def _lamp(reader, definitions, tags, slot, binding=None):
    owner, relation, light = binding if binding else _BINDINGS[slot]
    if not binding and relation != 'effe':
        owner, light = 'weapons/' + owner, 'weapons/' + light
    group = 'proj' if relation in ('effect', 'super detonation') else relation
    source = tags.get((owner, group))
    tag = tags.get((light, 'ligh'))
    require(tag and source, 'Expected source light or owner missing')
    kind = definitions.fourcc_struct(source.group)
    if relation in ('weap', 'proj'):
        n, p, stride, layout = _block(reader, definitions, source.address, kind, 'attachments')
        require(n <= 64, 'Source light attachment list too large')
        field = fields(definitions, layout)['type'][0]
        require(any(_dependency(reader, p+j*stride+field) == tag.datum for j in range(n)),
                'Light is not attached to its expected owner')
    else:
        effect = (source.datum if group == 'effe' else
                  _dependency(reader, source.address + fields(definitions, kind)[relation][0]))
        require(any(x['class'] == 'ligh' and x['datum'] == tag.datum
                    for x in _effect_parts(reader, definitions, effect)), 'Unbound detonation light')
    offsets = fields(definitions, 'Light')
    def read(key, fmt):
        return struct.unpack('<'+fmt, reader.read(tag.address + offsets[key][0], struct.calcsize('<'+fmt)))
    radius, = read('radius','f')
    duration, = read('duration','f')
    _, *rgb = read('color upper bound','4f')
    _, *lower = read('color lower bound','4f')
    flags, = read('flags','I')
    falloff, = read('falloff function','H')
    interp, = read('interpolation flags','I')
    require(all(math.isfinite(x) for x in lower), 'Invalid light color range')
    require(all(math.isfinite(x) and x >= 0 for x in (radius,duration,*rgb)), 'Invalid source light')
    require(0 < radius <= 32 and duration <= 255, 'Out-of-range source light')
    record = struct.pack('>H4B', round(radius*128), math.ceil(duration),
                         *(round(min(1,x)*255) for x in rgb))
    return record,dict(slot=slot,datum=tag.datum,path=tag.name,radius=radius,ticks=duration,rgb=rgb,
                       lower=lower,flags=flags,falloff=falloff,interpolation=interp,
                       owner=source.name,relation=relation,source_sha256=reader.sha256)


def _index_lights(reader):
    return {(t.name.replace(chr(92),'/'),t.group_name):t for t in reader.tags
            if t.group_name in ('weap','proj','effe','ligh','vehi')}


def light_bank(reader, definitions, pc_flame=None):
    tags = _index_lights(reader)
    output = bytearray(LIGHT_BYTES)
    provenance = []
    for slot, binding in enumerate(_BINDINGS):
        if not binding:
            continue
        if slot == 9 and reader.header['version'] == 5:
            require(pc_flame is not None, 'Missing PC flame source')
            record, link = pc_flame
        else:
            record, link = _lamp(reader, definitions, tags, slot)
        output[slot*6:slot*6+6] = record
        provenance.append(link)
    return bytes(output), provenance


def _pc_flame(selected, definitions, budget):
    # Match the PC weapon donor used by build_gameplay_bundle for Xbox maps.
    donor = selected['pc:dangercanyon']
    pc = PcCacheReader(donor['path'],limits=ReadLimits(),cancel=lambda:budget.check())
    require(pc.sha256 == donor['sha256'] and pc.header['name'] == 'dangercanyon'
            and pc.header['version'] == 7, 'Unverified PC flame source')
    return _lamp(pc, definitions, _index_lights(pc), 9)


# Filtered banks append ten records after the floor table. Missing PC-only
# vehicle slots in an Xbox map stay empty. Follow the actual mount and trigger
# references as well as checking the light tag attached to the selected owner.
_EXTRA_LIGHTS = (
    ('weapons/frag grenade/frag grenade', 'proj', 'weapons/frag grenade/frag grenade'),
    ('weapons/plasma grenade/plasma grenade', 'proj', 'weapons/plasma grenade/plasma grenade'),
    ('weapons/plasma_cannon/plasma_cannon', 'proj', 'weapons/plasma_cannon/plasma_cannon_exhaust'),
    ('vehicles/warthog/warthog gun', 'weap', 'weapons/assault rifle/muzzle flash'),
    ('vehicles/scorpion/scorpion cannon', 'weap', 'weapons/assault rifle/muzzle flash'),
    ('vehicles/ghost/ghost bolt', 'proj', 'vehicles/ghost/ghost bolt'),
    ('vehicles/rwarthog/rwarthog_gun', 'weap', 'weapons/assault rifle/muzzle flash'),
    ('vehicles/banshee/banshee bolt', 'proj', 'vehicles/banshee/banshee bolt'),
    ('vehicles/banshee/mp_banshee fuel rod', 'proj', 'weapons/fuel rod gun/fuel rod exhaust'),
    ('vehicles/c gun turret/mp gun turret', 'proj', 'vehicles/c gun turret/mp plasma'),
)


def _trigger_source(reader, definitions, tags, weapon, index, vehicle=None):
    source = tags.get((weapon, 'weap'))
    require(source, 'Missing light source weapon')
    if vehicle:
        mount = tags.get((vehicle, 'vehi'))
        require(mount, 'Missing source vehicle')
        n, p, stride, layout = _block(reader, definitions, mount.address, 'Vehicle', 'weapons')
        require(0 < n <= 16, 'Invalid vehicle weapon count')
        offset = fields(definitions, layout)['weapon'][0]
        require(any(_dependency(reader, p+i*stride+offset) == source.datum for i in range(n)),
                'Light source weapon is not mounted on the vehicle')
    n, p, stride, layout = _block(reader, definitions, source.address, 'Weapon', 'triggers')
    require(0 <= index < n <= 4, 'Light source trigger missing')
    offset = fields(definitions, layout)['projectile'][0]
    projectile = reader.tag(_dependency(reader, p+index*stride+offset))
    require(projectile and projectile.group_name == 'proj', 'Light trigger projectile missing')
    return dict(vehicle=vehicle, weapon=source.name, trigger=index, projectile=projectile.name,
                projectile_datum=projectile.datum)


def _fuel_exhaust(selected, definitions, budget):
    donor = selected['pc:dangercanyon']
    pc = PcCacheReader(donor['path'], limits=ReadLimits(), cancel=lambda: budget.check())
    require(pc.sha256 == donor['sha256'] and pc.header['name'] == 'dangercanyon'
            and pc.header['version'] == 7, 'Unverified PC exhaust source')
    tags = _index_lights(pc)
    binding = _EXTRA_LIGHTS[2]
    record, link = _lamp(pc, definitions, tags, 22, binding)
    trigger = _trigger_source(pc, definitions, tags, binding[0], 0)
    require(trigger['projectile_datum'] == tags[binding[0], 'proj'].datum,
            'Fuel rod projectile differs from the attached light owner')
    return record, dict(link, triggers=[trigger])


def _extra_lights(reader, definitions, fuel):
    tags = _index_lights(reader)
    pc = reader.header['version'] == 7
    mounts = {
        23: ('warthog/mp_warthog' if pc else 'warthog/warthog', 'warthog/warthog gun', (0,)),
        24: ('scorpion/scorpion_mp', 'scorpion/scorpion cannon', (0, 1)),
        25: ('ghost/ghost_mp', 'ghost/mp_ghost gun' if pc else 'ghost/ghost gun', (0,)),
        26: ('rwarthog/rwarthog', 'rwarthog/rwarthog_gun', (0,)),
        27: ('banshee/banshee_mp', 'banshee/mp_banshee gun', (0,)),
        28: ('banshee/banshee_mp', 'banshee/mp_banshee gun', (1,)),
        29: ('c gun turret/c gun turret_mp', 'c gun turret/mp gun turret gun', (0,)),
    }
    records = bytearray(6 * len(_EXTRA_LIGHTS))
    links = []
    for index, binding in enumerate(_EXTRA_LIGHTS):
        slot = index + len(_BINDINGS)
        if slot >= 26 and not pc:
            continue
        if slot == 22:
            require(fuel, 'Missing verified fuel rod exhaust')
            record, link = fuel
        else:
            record, link = _lamp(reader, definitions, tags, slot, binding)
        if slot in mounts:
            vehicle, weapon, indices = mounts[slot]
            triggers = [_trigger_source(reader, definitions, tags, 'vehicles/'+weapon, i, 'vehicles/'+vehicle)
                        for i in indices]
            if binding[1] == 'proj':
                require(triggers[0]['projectile_datum'] == tags[binding[0], 'proj'].datum,
                        'Mounted projectile does not carry the expected light')
            else:
                require(binding[0] == 'vehicles/'+weapon, 'Wrong mounted muzzle light')
            if slot in (24, 26):
                projectile = 'vehicles/scorpion/tank shell' if slot == 24 else 'weapons/rocket launcher/rocket'
                require(tags.get((projectile, 'proj')) and
                        triggers[0]['projectile_datum'] == tags[projectile, 'proj'].datum,
                        'Unverified vehicle detonation projectile')
                if slot == 24:
                    shell = tags[projectile, 'proj']
                    off = fields(definitions, 'Projectile')['effect'][0]
                    effect = reader.tag(_dependency(reader, shell.address+off))
                    require(effect and effect.group_name == 'effe' and
                            effect.name.replace(chr(92), '/') == 'vehicles/scorpion/shell explosion',
                            'Unverified vehicle detonation effect')
            link['triggers'] = triggers
        records[index*6:index*6+6] = record
        links.append(link)
    return bytes(records), links


def axis(vertex,key):
    if key in vertex:
        return vertex[key]
    bits = vertex[key+'_packed']
    return [((bits >> shift) & mask)/mask - ((bits >> (shift+width)) & 1)
            for shift,width,mask in ((0,10,1023),(11,10,1023),(22,9,511))]


def portal_sources(reader, definitions, budget):
    from .map_runtime_placements import _objects, OBJECT
    from .gameplay_teleporter_fx import (TELEPORTER_SCENERY_PATH, TELEPORTER_SHADER_PATH,
                                         RECEIVER_SCENERY, RECEIVER_CONE)
    from .receiver_sites import _map_sites
    from .source_catalog import MAPS
    tags = {(t.name, t.group_name):t for t in reader.tags}
    lights = []
    for path, material, kind in ((TELEPORTER_SCENERY_PATH, TELEPORTER_SHADER_PATH, 'sotr'),
                                  (RECEIVER_SCENERY, TELEPORTER_SHADER_PATH, 'sotr'),
                                  (RECEIVER_SCENERY, RECEIVER_CONE, 'schi')):
        tag = tags.get((material, kind))
        obj = tags.get((path, 'scen'))
        if not tag or not obj:
            continue
        schema = fields(definitions,definitions.fourcc_struct(tag.group))
        power, = struct.unpack('<f',reader.read(tag.address+schema['power'][0],4))
        rgb = struct.unpack('<3f',reader.read(tag.address+schema['color of emitted light'][0],12))
        require(all(math.isfinite(x) and 0<=x<=65535 for x in (power,*rgb)), 'Invalid portal emission')
        if not power or not any(rgb):
            continue
        if path == RECEIVER_SCENERY:
            index = next(i for i,(name,_) in enumerate(MAPS) if name==reader.header['name'])
            positions = [r['position'] for r in _map_sites(reader, definitions, budget, index)]
        else:
            data,_,_ = _objects(reader,definitions,65535,budget)
            positions = [r[:3] for r in OBJECT.iter_unpack(data[16:]) if r[5]==obj.datum]
        lights.extend(dict(position=[v/65536 for v in point],datum=obj.datum,shader=tag.datum,
                           power=power,rgb=rgb) for point in positions)
    return lights


def _highlight_normals(world, size):
    """Average the direction seen by a bilinear footprint inside this opaque patch."""
    cols, rows = size
    grid = world.reshape(rows, cols, 3)
    # The two separable [1,2,1] passes integrate the four adjacent half-texel
    # samples. Do not fetch a different face across an edge. Shorter vectors
    # reduce the highlight where the source normals disagree.
    x = np.pad(grid, ((0, 0), (1, 1), (0, 0)), mode='edge')
    y = np.pad(x[:, :-2] + 2 * grid + x[:, 2:], ((1, 1), (0, 0), (0, 0)), mode='edge')
    return ((y[:-2] + 2 * y[1:-1] + y[2:]) / 16).reshape(-1, 3)


def patch_record(patch, verts, uv, plane, dirs, spec, portals, stats, normal_mips=None, *, patch_size=(16,8)):
    # Sample the very same triangle or merged quad as its cooked base and lightmap.
    sampler = rr._quad_pixels if len(verts)==4 else rr._pixels
    sample = np.asarray(list(sampler(plane,uv,wrap=True,patch_size=patch_size)),dtype=float)
    pixels = np.frombuffer(patch[32:],dtype=np.uint8)
    indices = np.column_stack([pixels>>4,pixels&15]).ravel()
    keep = indices != 0
    if not keep.any() or not np.all(sample[keep,3]):
        return None
    n = sample[keep,:3]/127.5-1
    if not np.isfinite(n).all() or np.min(n[:,2]) < -0.05 or np.min(np.sum(n*n,axis=1)) < 0.5:
        return None
    filtered_valid = False
    if normal_mips:
        filtered = _footprint_pixels(uv, patch_size, ((plane, normal_mips, 1, None),))[0][keep]
        candidate = filtered / 127.5 - 1
        # Only replace a valid normal with a valid sample from its own retained chain.
        if (np.isfinite(candidate).all() and np.min(candidate[:,2]) >= -0.05 and
                np.min(np.sum(candidate*candidate,axis=1)) >= 0.5):
            n = candidate
            filtered_valid = True
            stats['filtered_normals'] += 1
    basis = np.mean([[axis(v,k) for k in ('tangent','binormal','normal')] for v in verts],axis=0)
    norms = np.linalg.norm(basis,axis=1)
    if min(norms)<0.2:
        return None
    basis /= norms[:,None]
    normal = basis[2]
    world = n @ basis
    length = np.linalg.norm(world,axis=1)
    if min(length)<0.2:
        return None
    world /= length[:,None]
    base = np.frombuffer(patch[:32],dtype='>u2').astype(int)
    palette = ((base[:,None] >> np.arange(0,15,5)) & 31)
    rgb = palette[indices[keep]].astype(float)
    # Preserve baked irradiance for a flat normal. Use the Jo diffuse response
    # relative to that reference, including its grazing-angle terminator.
    light = np.full_like(rgb,64.)
    reference = np.full(3,64.)
    best = 0.
    key = np.zeros(3)
    tint = np.zeros(3)
    for color, direction in dirs:
        front = float(normal @ direction)
        if front <= 0:
            continue
        weight = 224*min(1,front*4)*color
        light += np.maximum(0,world@direction)[:,None]*weight
        reference += front*weight
        score = front*float(np.sum(weight))
        if score>best:
            key,tint,best = direction,color,score
    point = np.mean([v['position'] for v in verts],axis=0)
    if portals:
        # An isotropic approximation affects relief only. Preserve the original
        # lightmap for flat normals, and discard terms smaller than one RGB555 step.
        for source in portals:
            delta = np.asarray(source['position'])-point
            r2 = float(delta@delta)
            if r2<=1e-8: continue
            gain = source['power']/(4*math.pi*r2)
            if gain<1/31: continue
            ray = delta/math.sqrt(r2)
            front = float(normal @ ray)
            if front<=0: continue
            weight = np.asarray(source['rgb'])*min(1,gain)*224*min(1,front*4)
            light += np.maximum(0,world@ray)[:,None]*weight
            reference += front*weight
            stats['portal_contributions']+=1
            if front*sum(weight)>best:
                key,tint,best = ray,weight/224,front*sum(weight)
    shaded = np.clip(np.rint(rgb*light/reference),0,31).astype(int)
    # Quantize jointly by color and normal. Each lookup index owns one world normal.
    feature = np.column_stack([shaded,world*(4 if best else 0.25)])
    chosen = [int(np.argmin(np.sum((feature-feature.mean(axis=0))**2,axis=1)))]
    err = np.full(len(world),np.inf)
    assignment = np.zeros(len(world),dtype=int)
    for j in range(14):
        distance = np.sum((feature-feature[chosen[j]])**2,axis=1)
        closer = distance < err
        err[closer] = distance[closer]
        assignment[closer] = j
        if err.max() < 0.01:
            break
        chosen.append(int(err.argmax()))
    counts = np.maximum(1,np.bincount(assignment,minlength=14))
    mean = np.array([np.bincount(assignment,weights=v,minlength=14)/counts for v in feature.T]).T
    result = np.zeros(16,dtype=int)
    used = np.unique(assignment)+1
    result[used] = 32768 + (np.rint(mean[used-1,:3]).astype(int) @ [1,32,1024])
    normal_table = mean[:,3:]
    normal_table /= np.maximum(1e-6,np.linalg.norm(normal_table,axis=1))[:,None]
    if filtered_valid and best and spec and keep.all():
        # Preserve palette assignments and baked colors. Average only the
        # response vectors for the existing entries, retaining their length.
        vectors = _highlight_normals(world, patch_size)
        normal_table = np.array([np.bincount(assignment, weights=v, minlength=14)
                                 for v in vectors.T]).T / counts[:, None]
    indices[keep] = assignment+1
    encoded = struct.pack('>16H',*result)+(indices[::2]*16+indices[1::2]).tobytes()
    center = np.rint(point*128).astype(int)
    if np.max(np.abs(center))>32767:
        return None
    record = RECORD.pack(*center,*np.rint(key*127).astype(int),round(spec*96),
                         *np.rint(np.minimum(1,tint)*255).astype(int),*result[1:15],
                         *np.rint(normal_table*127).astype(int).ravel())
    return encoded, record, float(np.var(world,axis=0).sum()), bool(best)



def _light_scale(verts):
    """Use the highest precision that fits every vertex in a signed short."""
    points=np.asarray([v['position'] for v in verts])
    require(points.shape in ((3,3),(4,3)) and np.isfinite(points).all(),'Invalid light geometry')
    extent=float(np.max(np.abs(points)))
    for shift in range(8):
        if round(extent*(128>>shift))<=32767:
            return shift
    raise SourceError('CAPACITY','Surface exceeds the lighting coordinate range')


def _mesh_diffuse(data, verts, side):
    """Interpolate the source mesh normals on the same grid as the base texture.

    Each CLUT index can carry one diffuse normal. Leave the specular key,
    highlight strength and tint empty when no bump material was supplied.
    """
    normals=np.asarray([axis(v,'normal') for v in verts],dtype=float)
    shift=_light_scale(verts)
    center=np.rint(np.mean([v['position'] for v in verts],axis=0)*(128>>shift))
    if (not np.isfinite(normals).all() or not np.isfinite(center).all() or
            np.max(np.abs(center))>32767 or np.min(np.linalg.norm(normals,axis=1))<0.2):
        return bytes(RECORD.size)
    u=(np.arange(side)+0.5)/side
    v=u[:,None]
    top=normals[0]+u[:,None]*(normals[1]-normals[0])
    bottom=normals[-1]+u[:,None]*(normals[2]-normals[-1])
    grid=(top+(bottom-top)*v[:,:,None]).reshape(-1,3)
    raw=np.frombuffer(data,dtype=np.uint8,offset=32)
    indices=np.column_stack((raw>>4,raw&15)).ravel()
    sums=np.column_stack([np.bincount(indices,weights=x,minlength=16)[1:15] for x in grid.T])
    lengths=np.linalg.norm(sums,axis=1)
    valid=lengths>1e-6
    if not valid.any():
        return bytes(RECORD.size)
    sums[valid]/=lengths[valid,None]
    sums[~valid]=0
    return RECORD.pack(*center.astype(int),0,0,0,0,0,0,0,*struct.unpack_from('>14H',data,2),
                       *np.rint(127*sums).astype(int).ravel())


def _light_corners(verts):
    """Scaled XYZ vertices in the original order. Repeat the apex for triangles."""
    xyz=np.rint(np.asarray([v['position'] for v in verts])*(128>>_light_scale(verts)))
    if len(verts)==3:
        xyz=np.vstack([xyz,xyz[-1]])
    return xyz.astype('>i2').tobytes()


def _terrain_layers(read, planes, chains):
    """Only the source blended, non-rescaled, double-biased diffuse path."""
    if (read('shader environment type','H')[0]!=1 or read('diffuse flags','H')[0]&1 or
            read('detail map function','H')[0]!=0):
        return None
    layers=[]
    for lane in ('primary detail map','secondary detail map'):
        key=(read(lane,'12xI')[0],0)
        scale=read(lane+' scale','f')[0]
        if key not in planes or not (0 < scale < 65536):
            return None
        layers.append((planes[key],chains.get(key),Fraction(scale),key[0]))
    return tuple(layers)


def _footprint_pixels(uv, size, layers, *, channels=3):
    """Interpolate retained source levels in wrapped UV space at each patch texel."""
    cols,rows=size
    u=(np.arange(cols)+0.5)/cols
    v=(np.arange(rows)+0.5)/rows
    a,b,c,d=np.asarray([uv[0],uv[1],uv[2],uv[-1]],dtype=float)
    top=a+u[:,None]*(b-a)
    bottom=d+u[:,None]*(c-d)
    coords=(top+(bottom-top)*v[:,None,None]).reshape(-1,2)
    du=((b-a)+(c-d-b+a)*v[:,None])/cols
    dv=(bottom-top)/rows

    def bilinear(plane, where):
        w,h,data=plane
        tex=np.frombuffer(data,dtype=np.uint8).reshape(h,w,4)[:,:,:channels]
        sites=where*np.array([w,h])-0.5
        ij=np.floor(sites).astype(np.int64)
        fx,fy=(sites-ij).T
        x,y=ij.T
        left,right=x%w,(x+1)%w
        up,down=y%h,(y+1)%h
        top=tex[up,left]*(1-fx[:,None])+tex[up,right]*fx[:,None]
        bottom=tex[down,left]*(1-fx[:,None])+tex[down,right]*fx[:,None]
        return top+(bottom-top)*fy[:,None]

    def sample(layer):
        bitmap,chain,scale,_=layer
        levels={0:bitmap,**(chain or {})}
        where=coords*float(scale)
        if len(levels)==1:
            return bilinear(bitmap,where)
        # The projected texel footprints vary along a triangular patch. Use
        # the longer derivative and interpolate only between retained levels.
        dims=np.array(bitmap[:2])*float(scale)
        sx=np.linalg.norm(du*dims,axis=1)
        sy=np.linalg.norm(dv*dims,axis=1)
        lod=np.log2(np.maximum(1,np.maximum(sx[:,None],sy))).ravel()
        keys=np.array(sorted(levels))
        lod=np.minimum(lod,keys[-1])
        high=np.clip(np.searchsorted(keys,lod),1,len(keys)-1)
        lower,upper=keys[high-1],keys[high]
        frac=(lod-lower)/(upper-lower)
        result=np.zeros((len(where),channels))
        for key in np.unique(np.concatenate((lower,upper))):
            weight=np.where(lower==key,1-frac,np.where(upper==key,frac,0))
            mask=weight>0
            if mask.any():
                result[mask]+=bilinear(levels[key],where[mask])*weight[mask,None]
        return result
    return tuple(map(sample,layers))


def _terrain_pixels(base_pixels, uv, size, layers):
    """Blend retained source detail mips using base alpha before lightmapping."""
    base=np.asarray(list(base_pixels),dtype=np.float64)
    primary,secondary=_footprint_pixels(uv,size,layers)
    alpha=base[:,3:4]/255
    detail=secondary+(primary-secondary)*alpha
    return np.clip(np.rint(2*base[:,:3]*detail/255),0,255).astype(np.uint8).tolist()


def _area_pixels(plane, uv, size):
    """Integrate the wrapped source color and layer weight over a patch texel."""
    w,h,data=plane
    require(w>0 and h>0 and len(data)==4*w*h,'Invalid color plane')
    cols,rows=size
    a,b,c,d=np.array([uv[0],uv[1],uv[2],uv[-1]],dtype=float)*(w,h)
    # The selected source mip preserves the narrow axis. Increase coverage
    # along elongated edges without enlarging the Saturn texture or palette.
    def taps(first,second,count):
        span=max(np.linalg.norm(first),np.linalg.norm(second))/count
        return 8 if span>4 else 4 if span>1 else 2
    nx=taps(b-a,c-d,cols)
    ny=taps(d-a,c-b,rows)
    u=(np.arange(cols*nx)+0.5)/(cols*nx)
    v=(np.arange(rows*ny)+0.5)/(rows*ny)
    top=a+u[:,None]*(b-a)
    bottom=d+u[:,None]*(c-d)
    sites=top+(bottom-top)*v[:,None,None]
    x,y=np.moveaxis(np.floor(sites).astype(np.int64),-1,0)
    tex=np.frombuffer(data,dtype=np.uint8).reshape(h,w,4)
    samples=tex[y%h,x%w].reshape(rows,ny,cols,nx,4)
    sums=samples.sum(axis=(1,3),dtype=np.uint16)
    return ((sums.reshape(-1,4)+nx*ny//2)//(nx*ny)).tolist()


def _ocean_mips(plane):
    """Integrate original reflection and ripple texels down to the sheet average."""
    w,h,src=plane
    pixels=np.frombuffer(src,dtype=np.uint8).reshape(h,w,4).astype(np.float64)
    levels={}
    while w>1 or h>1:
        if w%2 and w>1 or h%2 and h>1:
            break
        dx,dy=min(w,2),min(h,2)
        w,h=w//dx,h//dy
        pixels=pixels.reshape(h,dy,w,dx,4).mean(axis=(1,3))
        levels[len(levels)+1]=(w,h,np.rint(pixels).astype(np.uint8).tobytes())
    return levels


def _ocean_ripples(reader, definitions, shader, planes):
    """Read the static phase of the source water layers for the adaptive bake."""
    layout = fields(definitions, 'ShaderTransparentWater')
    at = shader.address
    scale, = struct.unpack('<f', reader.read(at + layout['ripple scale'][0], 4))
    datum = _dependency(reader, at + layout['ripple maps'][0])
    count, ptr, stride, name = _block(reader, definitions, at, 'ShaderTransparentWater', 'ripples')
    require(0 < count <= 4 and 0 < scale < 65536, 'Invalid ocean ripple layers')
    offsets = fields(definitions, name)
    levels, result = {}, []
    for i in range(count):
        def unpack(key, fmt):
            return struct.unpack(fmt, reader.read(ptr + i*stride + offsets[key][0], struct.calcsize(fmt)))
        weight, = unpack('contribution factor', '<f')
        offset = unpack('map offset', '<2f')
        repeats, = unpack('map repeats', '<H')
        index, = unpack('map index', '<H')
        require(0 <= weight <= 1 and repeats and (datum, index) in planes
                and all(math.isfinite(x) and abs(x) < 65536 for x in offset),
                'Invalid ocean ripple reference')
        if index not in levels:
            plane = planes[datum, index]
            levels[index] = plane, _ocean_mips(plane)
        if weight:
            result.append((weight, offset, scale * repeats, *levels[index]))
    require(result, 'Missing ocean ripple contribution')
    return result


def _water_normals(mapped, size, ripples):
    """Blend the original channel samples with each layer's UV offset in tile units."""
    total = sum(row[0] for row in ripples)
    result = None
    for weight, offset, repeat, plane, chain in ripples:
        uv = mapped + np.asarray(offset) / repeat
        color, = _footprint_pixels(uv, size, [(plane, chain, repeat, None)])
        if result is None:
            result = color * (weight / total)
        else:
            result += color * (weight / total)
    return result


def _wave_layers(reader, definitions, shader, planes, chains):
    """Read the static four-stage breaking waves on Death Island."""
    kind = definitions.fourcc_struct(shader.group)
    blend = fields(definitions, kind)['framebuffer blend function'][0]
    n, ptr, stride, layout = _block(reader, definitions, shader.address, kind, 'maps 4 stage')
    if n != 4 or reader.read(shader.address + blend, 2) != b'\0\0':
        return None
    indexes = fields(definitions, layout)
    stages = []
    for i, mode in enumerate((2, 9, 9, 0)):
        def get(name, fmt):
            at = ptr + i*stride + indexes[name][0]
            return struct.unpack('<'+fmt, reader.read(at, struct.calcsize('<'+fmt)))[0]
        key = get('map', '12xI'), 0
        scale = get('map u scale', 'f')
        offset = (get('map u offset', 'f'), get('map v offset', 'f'))
        if (key not in planes or get('flags', 'H') or get('color function', 'H') != mode
                or get('alpha function', 'H') != mode or not 0 < scale < 65536
                or get('map v scale', 'f') != scale or not all(map(math.isfinite, offset))):
            return None
        stages.append(((planes[key], chains.get(key), scale, None), np.array(offset)))
    return stages


def _wave_rgba(uv, stages):
    """Sample in source UV space and apply the verified Chicago functions."""
    samples = []
    for layer, delta in stages:
        pixels, = _footprint_pixels(uv + delta / layer[2], (16, 8), [layer], channels=4)
        samples.append(pixels / 255.)
    color = samples[-1]
    for current in samples[2:0:-1]:
        color = color + (current - color) * current[:, 3:]
    return color * samples[0]


def _bed_coordinates(points, corners):
    """Invert the triangle or bilinear quad used for the underlying texture."""
    a, b, c, d = corners[[0, 1, 2, -1], :2]
    e, f, g = b-a, d-a, c-b-d+a
    def det(x, y):
        return x[..., 0]*y[..., 1] - x[..., 1]*y[..., 0]
    area = det(e, f)
    if abs(area) < 1e-10:
        return None
    p = points-a
    v = det(e, p)/area
    if len(corners) == 4:
        # Eliminate u and solve the resulting quadratic for v. Only an
        # unambiguous root with the same winding as the origin is usable.
        k = det(f, g)
        l = det(p, g) + area
        if abs(k) < 1e-12:
            v = np.divide(det(e, p), l, out=np.full_like(v, -1.), where=np.abs(l)>1e-12)
        else:
            disc = l*l - 4*k*det(e, p)
            v = np.where(disc>=0, (l - np.copysign(np.sqrt(np.maximum(0,disc)), area))/(2*k), -1.)
    along = e + v[:, None]*g
    denom = np.sum(along*along, axis=1)
    u = np.divide(np.sum((p-v[:, None]*f)*along, axis=1), denom,
                  out=np.full_like(v, -1.), where=denom>1e-16)
    error = np.max(np.abs(u[:, None]*along+v[:, None]*f-p), axis=1)
    valid = (error<1e-6) & (u>=0) & (u<=1) & (v>=0) & (v<=1)
    return valid, u, v


def _wave_background(xy, bed, patches):
    colors = np.zeros(len(xy), dtype=np.uint16)
    low, high = xy.min(axis=0), xy.max(axis=0)
    for left, right, vertices, pid in bed:
        if left[0]>high[0] or right[0]<low[0] or left[1]>high[1] or right[1]<low[1]:
            continue
        mapped = _bed_coordinates(xy, vertices)
        if mapped is None:
            continue
        valid, u, v = mapped
        ids = np.flatnonzero(valid)
        if not len(ids):
            continue
        patch = np.asarray(decode_clut4(patches[pid], width=16, height=8))
        texels = np.minimum(7, (v[ids]*8).astype(int))*16 + np.minimum(15, (u[ids]*16).astype(int))
        colors[ids] = patch[texels]
    return colors


def _wave_composite(previous, rgba, background):
    # Preserve the existing cutout where a receiver cannot be established.
    active = (background != 0) & (previous != 0)
    shifts = np.array([0,5,10])
    bed = (background[active,None].astype(int) >> shifts) & 31
    mixed = bed + (31*rgba[active,:3] - bed)*rgba[active,3:]
    result = previous.copy()
    result[active] = 0x8000 | np.sum(np.rint(mixed).astype(int) << shifts, axis=1)
    return result, active


def _shore_waves(bsp, reader, definitions, planes, chains, plans, refs, counts,
                 patches, bed, stats, budget):
    """Preblend only the existing unique wave patches over verified beach patches."""
    for m in bsp['materials']:
        shader = reader.tag(m['shader_datum'])
        if not shader or shader.group_name != 'scex' or shader.name != r'levels\b30\shaders\waves':
            continue
        stages = _wave_layers(reader, definitions, shader, planes, chains)
        if not stages:
            continue
        u, v = np.meshgrid((np.arange(16)+.5)/16, (np.arange(8)+.5)/8)
        u, v = u.reshape(-1,1), v.reshape(-1,1)
        weights = np.hstack(((1-u)*(1-v), u*(1-v), u*v, (1-u)*v))
        for s in range(m['first_surface'], m['first_surface']+m['surface_count']):
            budget.check()
            pid = refs[s]
            if pid == 65535 or counts[pid] != 1:
                continue
            verts = [m['vertices'][i] for i in plans[0].by_surface[s].vertices]
            xy = np.asarray([x['position'][:2] for x in verts])
            bg = _wave_background(weights @ xy[[0,1,2,-1]], bed, patches)
            old = np.asarray(decode_clut4(patches[pid], width=16, height=8))
            rgba = _wave_rgba(np.asarray([x['uv'] for x in verts]), stages)
            result, mask = _wave_composite(old, rgba, bg)
            stats['wave_pixels'] += int(np.count_nonzero(old))
            if mask.any():
                patches[pid] = rr.encode_clut4(result.tolist(), width=16, height=8)[0]
                stats['wave_composites'] += 1
                stats['wave_blended'] += int(mask.sum())



def _ocean_projection(world, reader, definitions, planes):
    """Recover the two trimmed sheets as piecewise world XY to water UV maps."""
    trim = rr.death_island_water_trim(world)
    if not trim:
        return None
    bsp = world['bsps'][0]
    faces = []
    height = None
    for first in (trim['shore_first'], trim['distant_first']):
        mat = next(m for m in bsp['materials'] if m['first_surface'] == first)
        shader = reader.tag(mat['shader_datum'])
        spec = rr._water_shader_spec(reader, definitions, shader, planes)
        require(spec is not None, 'Missing original ocean textures')
        spec=(*spec, _ocean_mips(spec[2]), _ocean_ripples(reader, definitions, shader, planes))
        xyz = np.asarray([v['position'] for v in mat['vertices']])
        uv = np.asarray([v['uv'] for v in mat['vertices']])
        if height is None:
            height = xyz[0, 2]
        require(np.isfinite(xyz).all() and np.isfinite(uv).all()
                and np.allclose(xyz[:, 2], height, rtol=0, atol=1e-5),
                'Nonplanar ocean surface')
        for ids in bsp['surfaces'][first:first + mat['surface_count']]:
            xy = xyz[list(ids), :2]
            basis = np.column_stack((xy, np.ones(3)))
            require(abs(np.linalg.det(basis)) > 1e-9, 'Degenerate water triangle')
            faces.append((np.linalg.inv(basis), uv[list(ids)], spec))
    return height, faces


def _ocean_colors(colors, verts, size, ocean):
    """Bake static water on submerged terrain without drawing giant sheet polygons."""
    cols, rows = size
    height, faces = ocean
    a, b, c, d = (np.asarray(verts[i]['position']) for i in (0, 1, 2, -1))
    u = (np.arange(cols) + .5) / cols
    v = (np.arange(rows) + .5) / rows
    top = a + u[:, None] * (b - a)
    bottom = d + u[:, None] * (c - d)
    xyz = (top + (bottom - top) * v[:, None, None]).reshape(-1, 3)
    pending = np.flatnonzero(xyz[:, 2] < height)
    xyz[:, 2] = 1
    for inverse, uv, spec in faces:
        if not len(pending):
            break
        bary = xyz[pending] @ inverse
        hit = bary.min(axis=1) >= -1e-9
        if not hit.any():
            continue
        _, base, reflection, _, tint, _, mean, sky_mips, ripples = spec
        # Project the footprint as well as the center of each sample.
        world=np.array([[*vertex['position'][:2],1] for vertex in verts])
        mapped=world @ inverse @ uv
        reflected_pixels, = _footprint_pixels(mapped, size, [(reflection, sky_mips, 2, None)])
        normals = _water_normals(mapped, size, ripples)
        for idx, (s, t) in zip(pending[hit], bary[hit] @ uv):
            def sample(plane, repeat, wrap):
                w, h, data = plane
                x, dx = (s * w * repeat).as_integer_ratio()
                y, dy = (t * h * repeat).as_integer_ratio()
                return rr._linear_sample(data, w, h, x, dx, y, dy, wrap)
            # The BSP gives water coverage directly. Use the base alpha as a
            # reflection mask, fading to the same shader's mean in the shallows.
            mask = sample(base, 1, False)[3] / 255
            reflected = reflected_pixels[idx]
            rgb = tuple(m + mask * (r - m) for m, r in zip(mean, reflected))
            normal = normals[idx]
            colors[idx] = rr._nearest555(rr._swat_rgb(mean, rgb, tint, normal))
        pending = pending[~hit]




# Nearest representable Saturn channel to a product before dividing by 255.
# Use the same bit replication and lower-code tie break as the base cooker.
_RGB_LEVELS = np.array([rr._expand5(i)*255 for i in range(32)], dtype=np.int64)
_RGB_MID = (_RGB_LEVELS[:-1]+_RGB_LEVELS[1:])//2


def _lit_patch(products, size):
    """Preserve sub-byte lighting through palette selection on opaque surfaces."""
    cols, rows = size
    raw = np.asarray(products, dtype=np.int64)
    require(raw.shape == (cols*rows, 3) and raw.min() >= 0 and raw.max() <= 255*255,
            'Invalid lightmap products')
    shifts = np.array([0, 5, 10])
    # The old palette provides an error ceiling for every texel. Candidate
    # palettes still have 14 opaque entries and no time-dependent dithering.
    rounded = np.searchsorted(_RGB_MID, raw)
    previous = np.searchsorted(_RGB_MID, (raw//255)*255)

    def quantize(channels):
        words = (32768 + channels @ [1, 32, 1024]).tolist()
        encoded, decoded = rr.encode_clut4(words, width=cols, height=rows)
        chosen = np.asarray(decoded)
        diff = _RGB_LEVELS[(chosen[:, None] >> shifts) & 31] - raw
        return encoded, chosen, (diff*diff).sum(axis=1)

    baseline, old, limit = quantize(previous)
    if np.array_equal(rounded, previous) and np.array_equal(old, 32768 + rounded @ [1, 32, 1024]):
        return baseline
    # Use the original palette for complex surfaces where a different
    # representative could lose detail in another part of the same tile.
    if not np.array_equal(rounded, previous):
        candidate, new, cost = quantize(rounded)
        if (np.all(cost <= limit) and np.any(cost < limit) and
                not np.any((old != 0x8000) & (new == 0x8000))):
            return candidate
    palette = np.frombuffer(baseline, dtype='>u2', count=16).astype(np.int64)
    # Use spare slots for source colors formerly merged by truncation.
    free = np.flatnonzero(palette[1:15] == 0) + 1
    if len(free):
        missing, frequency = np.unique(32768 + rounded @ [1, 32, 1024], return_counts=True)
        order = np.argsort(-frequency, kind='stable')
        extra = missing[order][~np.isin(missing[order], palette)][:len(free)]
        palette[free[:len(extra)]] = extra
    valid = np.flatnonzero(palette)
    colors = _RGB_LEVELS[(palette[valid, None] >> shifts) & 31]
    # Squared distances without constructing a texel x color x RGB tensor.
    distance = ((raw*raw).sum(axis=1)[:, None] + (colors*colors).sum(axis=1)
                - 2*(raw @ colors.T))
    distance[(old != 0x8000)[:, None] & (palette[valid] == 0x8000)] = 1 << 40
    best = distance.argmin(axis=1)
    better = distance[np.arange(len(best)), best] < limit
    if not better.any():
        return baseline
    packed = np.frombuffer(baseline, dtype=np.uint8, offset=32)
    ids = np.column_stack((packed >> 4, packed & 15)).ravel()
    ids[better] = valid[best[better]]
    return palette.astype('>u2').tobytes() + ((ids[::2] << 4) | ids[1::2]).tobytes()





def _black_mask(patch):
    palette = np.frombuffer(patch, dtype='>u2', count=16)
    packed = np.frombuffer(patch, dtype=np.uint8, offset=32)
    return palette[np.column_stack((packed >> 4, packed & 15))] == 0x8000


def _guard_relief(shaded, original):
    # Relief clusters color and normal together. Never mix a replacement
    # palette with the old normal indices, even for one darkened texel.
    if 0x8000 in np.frombuffer(shaded[0], dtype='>u2', count=16):
        dark = _black_mask(shaded[0])
        if dark.any():
            prior = original()
            if prior is not None and np.any(dark & ~_black_mask(prior[0])):
                return prior
    return shaded


def _diffuse_response(record, data, pixels):
    """Group the source diffuse color by final CLUT index for transient lights.

    JRLA retains the baked palette at the head of the texture. Replace only
    the redundant lighting copy, after the normal and palette assignment.
    """
    if not any(record):
        return record
    require(record[14:42] == data[2:30], 'Mismatched lighting palette')
    packed = np.frombuffer(data, dtype=np.uint8, offset=32)
    indices = np.stack((packed >> 4, packed & 15), axis=1).ravel()
    require(len(indices) == len(pixels) and indices.min() >= 1 and indices.max() <= 14,
            'Invalid opaque material indices')
    rgb = np.asarray(pixels, dtype=np.int64)[:, :3]
    require(rgb.shape == (len(indices), 3) and rgb.min() >= 0 and rgb.max() <= 255,
            'Invalid diffuse samples')
    counts = np.bincount(indices, minlength=15)[1:]
    response = np.frombuffer(data, dtype='>u2', count=14, offset=2).astype(np.int64)
    live = counts > 0
    response[live] = 0x8000
    for channel in range(3):
        sums = np.bincount(indices, weights=rgb[:, channel], minlength=15)[1:].astype(np.int64)
        scale = 255 * counts[live]
        response[live] |= ((sums[live] * 31 + scale // 2) // scale) << (5 * channel)
    return record[:14] + response.astype('>u2').tobytes() + record[42:]


def near_surface(verts, base, light, chain, lm, baseline, bump, layers=None, filter_lightmaps=False, ocean=None, *, side=32, reference=False):
    """Re-evaluate opaque source materials on the selected grid, preserving UVs."""
    sampler = rr._quad_pixels if len(verts)==4 else rr._pixels
    uv = [tuple(Fraction(v) for v in vertex["uv"]) for vertex in verts]
    diffuse = None
    def sample(size,blend=True,precise=True):
        nonlocal diffuse
        level, plane = rr._source_mip(base, chain, uv, patch_size=size)
        pixels = (_area_pixels(plane,uv,size) if blend and filter_lightmaps and chain
                  else sampler(plane,uv,wrap=True,patch_size=size))
        if layers and blend:
            pixels=_terrain_pixels(pixels,uv,size,layers)
        # Keep the original point-sampled pass for the source identity check.
        # Interpolate baked lighting, with the map's own UVs and edge clamp.
        lamps = sampler(light,lm,wrap=False,linear=filter_lightmaps and blend,patch_size=size)
        if precise and blend and filter_lightmaps and ocean is None:
            if side != 16:
                diffuse = pixels
            products = [(p[0]*q[0], p[1]*q[1], p[2]*q[2]) for p,q in zip(pixels,lamps)]
            if reference:
                return products
            return level, _lit_patch(products, size)
        colors = [rr._nearest555(tuple(p[j]*q[j]//255 for j in range(3))) for p,q in zip(pixels,lamps)]
        if blend and ocean is not None:
            _ocean_colors(colors, verts, size, ocean)
        return level,rr.encode_clut4(colors,width=size[0],height=size[1])[0]
    # Special panel, decal, alpha and emission passes must never be overwritten.
    if sample((16,8),False)[1] != baseline:
        return None
    if reference:
        require(side==64 and filter_lightmaps and ocean is None, 'Invalid detail reference')
        return sample((64,64))
    if side==16:
        return sample((16,8))
    require(side in (32,64),'Invalid detail grid')
    level, data = sample((side,side))
    if bump is not None:
        shaded = patch_record(data,verts,*bump,patch_size=(side,side))
        if shaded is None:
            return None
        if filter_lightmaps and ocean is None:
            def previous():
                legacy = sample((side,side), precise=False)[1]
                if legacy == data:
                    return shaded
                return patch_record(legacy, verts, *bump[:5], Counter(), *bump[6:],
                                    patch_size=(side,side))
            shaded = _guard_relief(shaded, previous)
        data, record = shaded[:2]
    else:
        record = _mesh_diffuse(data,verts,side)
    # Offset 13 is reserved in JRL2. In adaptive records it stores the
    # per-face coordinate shift, shared by both source resolutions.
    shift=_light_scale(verts)
    if shift and any(record):
        center=np.rint(np.mean([v['position'] for v in verts],axis=0)*(128>>shift))
        record=struct.pack('>3h',*center.astype(int))+record[6:13]+bytes([shift])+record[14:]
    if diffuse is not None:
        record = _diffuse_response(record, data, diffuse)
    decode_clut4(data,width=side,height=side)
    require(len(record+data)==116+side*side//2,'Invalid near texture entry')
    return level,record+data


def _gameplay_points(reader, definitions, budget, stats):
    """Only original, verified placements inform the optional tile priority."""
    points = []
    for group in ('player starting locations', 'netgame equipment', 'netgame flags', 'vehicles'):
        count, pointer, stride, kind = _block(reader, definitions, reader.scenario.address, 'Scenario', group)
        require(0 <= count <= 4096 - len(points), 'Invalid detail placement count')
        at = fields(definitions, kind)['position'][0]
        require(0 <= at <= stride - 12, 'Invalid detail placement layout')
        for index in range(count):
            if index % 128 == 0:
                budget.check()
            points.append(struct.unpack('<3f', reader.read(pointer + index * stride + at, 12)))
        stats['priority_' + group.replace(' ', '_')] = count
    require(points and np.isfinite(points).all(), 'Missing or nonfinite detail placements')
    return np.asarray(points, dtype=np.float64)


def _priority_order(candidates, points, budget):
    # Estimate projected area near playable locations using distance to the
    # face bounds. A unit floor prevents a point on a face from dominating.
    # Keep a smaller floor bias so walls near objectives can qualify too.
    if not candidates:
        return []
    positions = [[v['position'] for v in args[0]] for _, _, _, args in candidates]
    lo = np.asarray([np.min(p, axis=0) for p in positions], dtype=np.float64)
    hi = np.asarray([np.max(p, axis=0) for p in positions], dtype=np.float64)
    require(np.isfinite(lo).all() and np.isfinite(hi).all(), 'Invalid detail surface bounds')
    nearest = np.full(len(candidates), np.inf)
    for j, point in enumerate(points):
        if j % 16 == 0:
            budget.check()
        diff = np.maximum(0, np.maximum(lo - point, point - hi))
        nearest = np.minimum(nearest, np.einsum('ij,ij->i', diff, diff))
    return [(area * (2 if up else 1) / (1 + float(d2)), pid, up, args)
            for (area, pid, up, args), d2 in zip(candidates, nearest)]


# Projection coordinates use 16 engine units per world unit in Q16.
# A Q7 region step in the camera coordinate system spans 8192 of these.
_FLOOR_UNIT = (16 * 65536) // 128


def _floor_bounds(points):
    """An inward-rounded Q7 rectangle strictly inside a horizontal convex quad."""
    if len(points)!=4 or len({v[2] for v in points})!=1:
        return None
    x,y=map(sorted,zip(*(v[:2] for v in points)))
    lo_x,lo_y=x[1]//_FLOOR_UNIT+1,y[1]//_FLOOR_UNIT+1
    hi_x,hi_y=(x[2]-1)//_FLOOR_UNIT,(y[2]-1)//_FLOOR_UNIT
    height=-(-points[0][2]//_FLOOR_UNIT)
    if lo_x>=hi_x or lo_y>=hi_y or min(lo_x,lo_y,height)<-32768 or max(hi_x,hi_y,height)>32767:
        return None
    for a,b in zip(points,points[1:]+points[:1]):
        # In source XY an upward-facing map quad has clockwise winding.
        for px in (lo_x*_FLOOR_UNIT,hi_x*_FLOOR_UNIT):
            for py in (lo_y*_FLOOR_UNIT,hi_y*_FLOOR_UNIT):
                if (b[0]-a[0])*(py-a[1]) >= (b[1]-a[1])*(px-a[0]):
                    return None
    return lo_x,lo_y,hi_x,hi_y,height


def _floor_order(hcm, starts, refs, patches, near_ids, budget):
    """Read the actual projected geometry. Never infer a surface from its color."""
    unique=Counter(refs)
    candidates=[]
    boxes=[]
    entries=rr.INDEX_HEADER.unpack_from(hcm)[9]
    for i in range(entries):
        kind,bsp,first,count,off,size,*_=rr.INDEX_ENTRY.unpack_from(hcm,rr.INDEX_HEADER.size+i*rr.INDEX_ENTRY.size)
        if kind!=rr.PROJECTION:
            continue
        budget.check()
        require(bsp+1<len(starts) and off+size<=len(hcm) and size>=rr.GEOMETRY_HEADER.size,
                'Invalid ordering page')
        magic,v,bi,start,n,nv,vs,ps=rr.GEOMETRY_HEADER.unpack_from(hcm,off)
        if v!=4:
            continue
        base=off+rr.GEOMETRY_HEADER.size
        at=base+nv*12
        require(magic==b'HCGP' and bi==bsp and start==first and vs==12 and ps==rr.RUNTIME_QUAD.size
                and at+n*ps==off+size,'Invalid ordering geometry')
        for j in range(n):
            a,b,c,d,_,delta=rr.RUNTIME_QUAD.unpack_from(hcm,at+j*ps)
            k=starts[bsp]+first+delta
            require(delta<count and k<starts[bsp+1] and max(a,b,c,d)<nv,'Invalid ordering face')
            pid=refs[k]
            if pid==65535 or unique[pid]!=1:
                continue
            points=[]
            for vertex in (a,b,c,d):
                x,y,z=struct.unpack_from('>3i',hcm,base+vertex*12)
                points.append((x,z,-y))
            xs,ys,zs=zip(*points)
            boxes.append((pid,min(xs),min(ys),max(xs),max(ys),max(zs),bsp))
            if c==d or pid not in near_ids:
                continue
            rect=_floor_bounds(points)
            if not rect or any((pair&15)==0 or (pair>>4)==0 for pair in patches[pid][32:]):
                continue
            candidates.append((pid,rect,bsp,points[0][2]))
    records=[]
    if candidates:
        ids,x0,y0,x1,y1,z1,bsps=np.asarray(boxes,dtype=np.int64).T
        for pid,rect,bsp,z in candidates:
            budget.check()
            left,bottom,right,top,_=rect
            # The entire primitive must lie beneath the same opaque rectangle.
            inside=((bsps==bsp)&(x0>=left*_FLOOR_UNIT)&(y0>=bottom*_FLOOR_UNIT)&(x1<=right*_FLOOR_UNIT)&
                    (y1<=top*_FLOOR_UNIT)&(z1<z))
            hidden=sorted(int(x) for x in ids[inside])
            if hidden:
                records.append((pid,rect,hidden))
    table=bytearray()
    children=[]
    for pid,rect,hidden in sorted(records,key=lambda t:(-len(t[2]),t[0])):
        if len(table)>=64*16:
            break
        if len(children)+len(hidden)>4096:
            continue
        table.extend(struct.pack('>5h3H',*rect,pid,len(children),len(hidden)))
        children.extend(hidden)
    return (struct.pack('>HH',len(table)//16,len(children))+table+
            struct.pack(f'>{len(children)}H',*children))



def _fallback_light(patch, tile, *, diffuse_response=False):
    """Match each 16 by 8 palette entry to a normal on the same source face.

    A low texel covers two columns and four rows of the verified 32 by 32
    tile. Use only normals referenced under that palette entry and choose
    the one closest to their area-weighted mean. Never transfer color from
    the larger tile. Entry 15 marks an unused or unresolved normal.
    """
    require(len(patch)==96 and len(tile)==628, 'Invalid lighting tile size')
    if not any(tile[:84]):
        return bytes(36)
    def indices(raw, rows, cols):
        b=np.frombuffer(raw,dtype=np.uint8)
        return np.stack((b>>4,b&15),axis=-1).reshape(rows,cols)
    low=indices(patch[32:],8,16)
    high=indices(tile[116:],32,32)
    if low.min()<1 or low.max()>14 or high.min()<1 or high.max()>14:
        return bytes(36)
    if not diffuse_response and tile[14:42] != tile[86:114]:
        return bytes(36)
    if any((a ^ b) & 128 for a,b in zip(tile[14:42:2],tile[86:114:2])):
        return bytes(36)
    normals=np.frombuffer(tile[42:84],dtype=np.int8).reshape(14,3).astype(np.int64)
    pairs=(low.repeat(4,axis=0).repeat(2,axis=1).astype(int)-1)*14+high-1
    counts=np.bincount(pairs.ravel(),minlength=196).reshape(14,14)
    mapping=np.full(14,15,dtype=np.uint8)
    for j in np.flatnonzero(counts.sum(axis=1)):
        if not patch[2*j+2]&128:
            return bytes(36)
        candidates=np.flatnonzero((counts[j]>0)&np.any(normals!=0,axis=1))
        if not len(candidates):
            continue
        delta=normals[candidates]*counts[j].sum()-counts[j]@normals
        mapping[j]=candidates[np.argmin((delta*delta).sum(axis=1))]
    if np.all(mapping==15):
        return bytes(36)
    return patch[2:30]+((mapping[::2]<<4)|mapping[1::2]).tobytes()+bytes(1)


def _response_map(patch, tile):
    """Match baked 16 by 8 slots to diffuse groups with overlapping texels.

    A selector of 15 retains the baked response. Keep the normal mapping
    independent, and leave water, masks and empty entries alone.
    """
    keep = bytes([255]) * 7
    if tile[14:42] == tile[86:114] or not any(tile[:84]):
        return keep
    def indices(raw, rows, cols):
        b = np.frombuffer(raw, dtype=np.uint8)
        return np.stack((b >> 4, b & 15), axis=-1).reshape(rows, cols).astype(np.int64)
    low = indices(patch[32:], 8, 16)
    high = indices(tile[116:], 32, 32)
    if low.min() < 1 or low.max() > 14 or high.min() < 1 or high.max() > 14:
        return keep
    def colors(raw):
        values = np.frombuffer(raw, dtype='>u2').astype(np.int64)
        return np.stack([(values >> shift) & 31 for shift in (0, 5, 10)], axis=1)
    diffuse = colors(tile[14:42])
    baked = colors(patch[2:30])
    pairs = (low.repeat(4, 0).repeat(2, 1) - 1) * 14 + high - 1
    counts = np.bincount(pairs.ravel(), minlength=196).reshape(14, 14)
    weights = counts.sum(axis=1)[:, None]
    target = counts @ diffuse
    prior = ((baked * weights - target) ** 2).sum(axis=1)
    error = ((diffuse[None, :, :] * weights[:, None, :] - target[:, None, :]) ** 2).sum(axis=2)
    error[counts == 0] = np.iinfo(np.int64).max
    best = np.where(error.min(axis=1) < prior, error.argmin(axis=1), 15).astype(np.uint8)
    return ((best[::2] << 4) | best[1::2]).tobytes()


def _fallback_bank(detail, base_bytes, patches, table, stats):
    pad=(-base_bytes)%4
    total=struct.unpack_from('>I',detail,pad)[0]
    ids=struct.unpack_from(f'>{len(patches)}H',detail,pad+4)
    offset=pad+4+((len(table)+3)&~3)
    require(total<=1024 and sorted(i for i in ids if i)==list(range(1,total+1)),
            'Invalid fallback lighting inventory')
    data=bytearray()
    offsets=bytearray(total*2)
    responses=bytearray([255])*(total*7)
    count=0
    for pid,index in enumerate(ids):
        if not index:
            continue
        pos=offset+628*(index-1)
        tile=detail[pos:pos+628]
        responses[(index-1)*7:index*7]=_response_map(patches[pid],tile)
        if table[2*pid] or table[2*pid+1]:
            continue
        row=_fallback_light(patches[pid],tile,diffuse_response=True)
        if any(row):
            data.extend(row)
            count+=1
            struct.pack_into('>H',offsets,(index-1)*2,count)
    stats['fallback_lights']=count
    return struct.pack('>H',count)+offsets+data+responses


def near_bank(pc, base_bytes, candidates, budget, stats, glass=()):
    # The high-resolution pool shares the existing half-megabyte limit.
    pad = bytes((-base_bytes)%4)
    table = bytearray(2*pc)
    capacity = (512*1024-base_bytes-len(pad)-4-len(table)-(-len(table)%4))//628
    require(0 < capacity <= 1024,'Invalid detail pool capacity')
    tiles = bytearray()
    geometry = bytearray()
    ids = []
    close = bytearray()
    zoom_ids = bytearray(2*capacity)
    zoom_count = 0
    for _,pid,up,args in sorted(candidates,key=lambda row:(-row[0],row[1])):
        if len(ids)==capacity:
            break
        budget.check()
        result=near_surface(*args)
        if result is None:
            continue
        level,tile=result
        ids.append(pid)
        tiles.extend(tile)
        geometry.extend(_light_corners(args[0]))
        stats['light_shift_'+str(_light_scale(args[0]))]+=1
        if len(args)>7 and args[7]:
            stats['terrain_count']+=1
        if len(args)>6 and args[6] is None:
            stats['mesh_diffuse' if any(tile[:RECORD.size]) else 'mesh_unavailable']+=1
        struct.pack_into('>H',table,2*pid,len(ids))
        # Second source level for near-plane crops. Never enlarge a cooked tile.
        # Keep the entire original pool, including its ID order, as the fallback.
        if zoom_count < 224:
            fine = near_surface(*args,side=64)
            if fine is not None:
                zoom_count += 1
                struct.pack_into('>H',zoom_ids,(len(ids)-1)*2,zoom_count)
                close.extend(fine[1])
                stats['close_mip_'+str(fine[0])]+=1
                stats['close_upward']+=int(up)
        stats['near_upward']+=int(up)
        stats['near_mip_'+str(level)]+=1
    # Append close glass only after assigning every ordinary surface.
    # These tiles carry alpha and color, with no opaque light response.
    # Never replace a 64-square tile or expand the loaded bank past 1 MiB.
    # A patch ID may be used at several positions. It is safe to share a
    # zero-light tile only if every reference has the same shader and UVs.
    groups = {}
    for item in glass:
        groups.setdefault(item[1], []).append(item)
    panes = []
    for pid, group in groups.items():
        _, _, verts, spec, baseline, references, identity = group[0]
        if len(group) == references and all(row[-1] == identity for row in group):
            panes.append((sum(row[0] for row in group), pid, verts, spec, baseline))
    appended = 0
    for _, pid, verts, spec, baseline in sorted(panes, key=lambda row: (-row[0], row[1])):
        if appended == 20 or len(ids) >= 1024:
            break
        budget.check()
        uv = [tuple(Fraction(v) for v in vertex['uv']) for vertex in verts]
        def sample(size):
            colors = rr._eval_transparent_patch_colors(spec, uv, Counter(), glass_size=size)
            return rr.encode_clut4(colors, width=size[0], height=size[1])[0]
        if sample((16, 8)) != baseline:
            continue
        data = sample((32, 32))
        if not any(data[32:]):
            continue
        ids.append(pid)
        tiles.extend(bytes(RECORD.size) + data)
        geometry.extend(_light_corners(verts))
        struct.pack_into('>H', table, 2*pid, len(ids))
        appended += 1
    if appended:
        zoom_ids.extend(bytes(2 * appended))
        stats['glass_tiles'] = appended
    stats['near_candidates']=len(candidates)
    stats['near_count']=len(ids)
    stats['close_count']=zoom_count
    lookup=zoom_ids[:len(ids)*2]
    return (pad+struct.pack('>I',len(ids))+table+bytes(-len(table)%4)+tiles+
            struct.pack('>I',zoom_count)+lookup+bytes(-len(lookup)%4)+close+geometry)


def _closer_to_source(products, base, candidate):
    """Compare opaque RGB555 texels against the authored light × albedo product.

    Use equal UV footprints and integer arithmetic, including all palette errors.
    Reject candidates with more black area than the existing fallback.
    """
    target = np.asarray(products,dtype=np.int64).reshape(64,64,3)*31
    def error(tile,width,height):
        words = np.asarray(decode_clut4(tile,width=width,height=height),dtype=np.int64)
        texels = words.reshape(height,width).repeat(64//height,0).repeat(64//width,1)
        rgb = ((texels[:,:,None] >> [0,5,10]) & 31)*(255*255)
        return np.abs(rgb-target).sum(), np.count_nonzero((texels & 32767)==0)
    before,black = error(base,16,8)
    after,new_black = error(candidate,32,32)
    return after < before and new_black <= black


def _close_rows(detail, base_bytes, patches):
    """Keep exact 64-square texels. A clear bit repeats the word one row above."""
    start=(-base_bytes)%4
    count=struct.unpack_from('>I',detail,start)[0]
    at=start+4+((2*patches+3)&~3)+628*count
    fine=struct.unpack_from('>I',detail,at)[0]
    at+=4+((2*count+3)&~3)
    require(fine<=min(224,count) and len(detail)==at+2164*fine+24*count,
            'Invalid close texture geometry')
    if not fine:
        return detail
    result=bytearray(4*(fine+1))
    for i in range(fine):
        struct.pack_into('>I',result,4*i,len(result))
        tile=detail[at:at+2164]
        at+=2164
        pixels=tile[116:]
        words=np.frombuffer(pixels,dtype='>u4')
        mask=np.ones(512,dtype=bool)
        mask[8:]=words[8:]!=words[:-8]
        literals=words[mask].tobytes()
        if 64+len(literals)+64<=2048:
            flags=np.packbits(mask.reshape(16,32)[:,::-1],axis=1)
            result.extend(tile[:116]+flags.tobytes()+literals)
        else:
            result.extend(tile)
    struct.pack_into('>I',result,4*fine,len(result))
    if len(result)>=2164*fine:
        return detail
    return detail[:at-2164*fine]+bytes(result)+detail[at:]


def _fill_detail_tail(detail, base_bytes, candidates, budget, stats, patches, free):
    """Append source tiles after glass. Retain all existing indices and close levels."""
    pad = (-base_bytes) % 4
    pc = len(patches)
    count = struct.unpack_from('>I', detail, pad)[0]
    # Tile, geometry, worst case close-table alignment, fallback index,
    # fallback light and seven diffuse response bytes. Never count on padding.
    extra = min(1024-count, free//(628+24+4+2+36+7))
    if extra <= 0:
        return detail
    header = bytearray(detail[:pad+4+((2*pc+3)&~3)])
    start = len(header)
    end = start+628*count
    close = struct.unpack_from('>I',detail,end)[0]
    lookup = bytearray(detail[end+4:end+4+2*count])
    fine = end+4+((2*count+3)&~3)
    geometry = fine+2164*close
    require(len(detail)==geometry+24*count, 'Invalid detail tail geometry')
    tiles = bytearray()
    corners = bytearray()
    added = 0
    examined = 0
    # The first pass already favors the floor. Use the same projected
    # coverage estimate without its upward bonus for the remaining space.
    for score,pid,up,args in sorted(candidates,key=lambda row:(-row[0]/(2 if row[2] else 1),row[1])):
        offset = pad+4+pid*2
        if header[offset] or header[offset+1]:
            continue
        budget.check()
        if args[-1] is not None:
            continue
        if examined >= 4*extra:
            break
        examined += 1
        source = near_surface(*args)
        if source is None:
            continue
        level,tile = source
        require(len(tile)==628, 'Invalid supplementary source tile')
        products = near_surface(*args,side=64,reference=True)
        if products is None or not _closer_to_source(products,patches[pid],tile[RECORD.size:]):
            stats['detail_rejected'] += 1
            continue
        added += 1
        struct.pack_into('>H',header,offset,count+added)
        tiles.extend(tile)
        corners.extend(_light_corners(args[0]))
        lookup.extend(bytes(2))
        stats['near_mip_'+str(level)] += 1
        stats['near_upward'] += int(up)
        stats['light_shift_'+str(_light_scale(args[0]))] += 1
        if args[7]:
            stats['terrain_count'] += 1
        if args[6] is None:
            stats['mesh_diffuse' if any(tile[:RECORD.size]) else 'mesh_unavailable'] += 1
        if added == extra:
            break
    if not added:
        return detail
    struct.pack_into('>I',header,pad,count+added)
    stats['near_count'] = count+added
    stats['supplementary_tiles'] = added
    return (bytes(header)+detail[start:end]+tiles+detail[end:end+4]+lookup+
            bytes(-len(lookup)%4)+detail[fine:]+corners)


def convert_map(root, row, index, selected, definitions, budget, out, pc_flame, near=False, emission=(), terrain=False, priority=False, filter_lightmaps=False, fuel=None):
    name = row['map']
    edition = row['edition']
    require((name,edition)==rr.MAPS[index] and row['file']==f'MAP{index:02d}.HCR','Wrong map order')
    entry = selected[edition+':'+name]
    reader = (CacheReader if edition=='xbox' else PcCacheReader)(entry['path'],limits=ReadLimits(),cancel=lambda:budget.check())
    require(reader.sha256==row['source_sha256']==entry['sha256'],'Changed map input')
    def get(path, digest):
        data=rr._read(root/path,256<<20)
        require(rr._sha(data)==digest,'Changed relief input')
        return data
    map_receipt=rr._read(root/'worlds/saturn-maps/MAP_BUILD.json',8<<20)
    require(rr._sha(map_receipt)==row['map_receipt'],'Changed map inventory')
    manifest=json.loads(map_receipt)['maps'][index]
    require(manifest['map']==name and manifest['source_sha256']==reader.sha256,'Inconsistent geometry')
    world=json.loads(get(f'worlds/canonical/{name}.json',manifest['canonical_sha256']))
    pack=get(f'worlds/worlds/{name}.hcsw',row['pack_sha256'])
    meta=rr.inspect_pack(pack,limit=256<<20)
    require(meta['source_sha256']==reader.sha256==world['source_sha256'] and
            meta['layout_manifest_sha256']==definitions.source_manifest_sha256,'Wrong relief source')
    if edition=='pc':
        require(meta['resource_sha256']==selected['pc:bitmaps']['sha256'],'Wrong shared bitmap cache')
    chains={} if near else None
    planes=rr._planes(pack,meta,mip_chains=chains)
    formats={b['tag_datum']:b['descriptor']['format'] for b in meta['bitmaps']}
    hcm=get(f'worlds/saturn-maps/MAP{index:02d}.HCM',row['map_sha256'])
    plans=rr._map_quad_plans(world,hcm)
    bank=get('render/'+row['file'],row['sha256'])
    magic,version,mid,bc,sc,pc,offset,size,_,source,geometry=rr.HEADER.unpack_from(bank)
    require((magic,version,mid,bc,size,source.hex(),geometry.hex())==
            (b'HCRP0002',2,index,len(plans),len(bank),reader.sha256,row['map_sha256']) and
            pc==row['patches'] and sc==row['source_surfaces'],'Unbound render bank')
    starts=struct.unpack_from(f'>{bc+1}I',bank,rr.HEADER.size)
    refs=struct.unpack_from(f'>{sc}H',bank,rr.HEADER.size+4*(bc+1))
    require(starts[-1]==sc and max((i for i in refs if i!=65535),default=-1)<pc,'Invalid patch IDs')
    counts=Counter(refs)
    patches=[]
    for pid in range(pc):
        q,r=divmod(pid,rr.PATCHES_PER_SECTOR)
        at=offset+2048*q+rr.PATCH_BYTES*r
        patches.append(bank[at:at+rr.PATCH_BYTES])
    offsets=fields(definitions,'ShaderEnvironment')
    mat=fields(definitions,'ScenarioStructureBSPMaterial')
    portals=portal_sources(reader,definitions,budget)
    detail=[]
    glass=[]
    candidates=[]
    bindings={}
    terrain_bindings={}
    stats=Counter()
    vista_stats,vista=apply_vista_mask(name,reader,definitions,world,planes,plans,starts,refs,patches,budget)
    stats.update(vista_stats)
    base_materials=apply_base_materials(reader,definitions,world,planes,plans,starts,refs,patches,budget)
    bed = []
    ocean = _ocean_projection(world, reader, definitions, planes) if near else None
    for bi,bsp in enumerate(world['bsps']):
        for m in bsp['materials']:
            budget.check()
            shader=reader.tag(m['shader_datum'])
            if near and filter_lightmaps and shader and shader.group_name == 'sgla':
                spec = rr._glass_shader_spec(reader, definitions, shader, planes)
                if spec:
                    for surface in range(m['first_surface'], m['first_surface'] + m['surface_count']):
                        pid = refs[starts[bi] + surface]
                        if pid == 65535:
                            continue
                        ids = plans[bi].by_surface[surface].vertices if plans[bi] else bsp['surfaces'][surface]
                        verts = [m['vertices'][j] for j in ids]
                        xyz = np.array([v['position'] for v in verts])
                        area = sum(np.linalg.norm(np.cross(xyz[j] - xyz[0], xyz[j+1] - xyz[0]))
                                   for j in range(1, len(verts)-1))
                        if area > 0:
                            identity = (m['shader_datum'], tuple(tuple(v['uv']) for v in verts))
                            glass.append((area, pid, verts, spec, patches[pid], counts[pid], identity))
            if not shader or shader.group_name!='senv':
                continue
            def read(key,fmt):
                return struct.unpack('<'+fmt,reader.read(shader.address+offsets[key][0],struct.calcsize('<'+fmt)))
            bid,=read('bump map','12xI')
            if bid==0xffffffff and not near:
                continue
            scale=read('bump map scale xy','2f')
            spec,=read('brightness','f')
            plane=planes.get((bid,0))
            if plane is None or formats[bid] not in (10,11,17) or not all(0<k<65536 for k in scale) or not 0<=spec<=1:
                if bid!=0xffffffff: stats['unsupported']+=m['surface_count']
                if not near: continue
                plane=None
            else:
                bindings[shader.name]=dict(bitmap=reader.tag(bid).name,scale=scale,format=formats[bid],brightness=spec)
            base=light=None
            if near and shader.datum not in emission and not (read('shader environment flags','H')[0]&1):
                base_id=read('base map','12xI')[0]
                layers=_terrain_layers(read,planes,chains) if terrain else None
                if layers:
                    terrain_bindings[shader.name]=[(k,float(scale)) for _,_,scale,k in layers]
                base=planes.get((base_id,0))
                page=bsp['lightmaps'][m['lightmap']]['bitmap_index']
                if page>=0: light=planes.get((bsp['lightmaps_bitmap_datum'],page))
            normal_mips=chains.get((bid,0)) if filter_lightmaps and plane and base and light else None
            raw=bytes.fromhex(m['raw'])
            count,=struct.unpack_from('<H',raw,mat['distant light count'][0])
            require(count<=2,'Unsupported BSP lights')
            dirs=[]
            for j in range(count):
                color=np.asarray(struct.unpack_from('<3f',raw,mat[f'distant light {j} color'][0]))
                direction=np.asarray(struct.unpack_from('<3f',raw,mat[f'distant light {j} direction'][0]))
                length=np.linalg.norm(direction)
                if length>0 and np.all(color>=0) and np.isfinite(color).all():
                    dirs.append((color,-direction/length))
            for surface in range(m['first_surface'],m['first_surface']+m['surface_count']):
                if surface%128==0: budget.check()
                pid=refs[starts[bi]+surface]
                if pid==65535: continue
                if counts[pid]!=1:
                    stats['shared_untouched']+=1
                    continue
                ids=plans[bi].by_surface[surface].vertices if plans[bi] else bsp['surfaces'][surface]
                verts=[m['vertices'][i] for i in ids]
                if plane:
                    uv=[tuple(Fraction(x)*Fraction(k) for x,k in zip(v['uv'],scale)) for v in verts]
                filtered=None
                submerged=False
                if base and light:
                    xyz=np.array([v['position'] for v in verts])
                    area=sum(np.linalg.norm(np.cross(xyz[j]-xyz[0],xyz[j+1]-xyz[0])) for j in range(1,len(verts)-1))
                    up=sum(axis(v,'normal')[2] for v in verts)>0.6*len(verts)
                    if area>0:
                        lm=([tuple(Fraction(v,32767) for v in m['lightmap_vertices_packed'][j][1:]) for j in ids]
                            if 'lightmap_vertices_packed' in m else [tuple(Fraction(v) for v in m['lightmap_vertices'][j]['uv']) for j in ids])
                        bump=(uv,plane,dirs,spec,portals,Counter(),normal_mips) if plane else None
                        water = None
                        if (ocean and shader.name in (r'levels\b30\shaders\underwater',
                                                     r'levels\test\deathisland\shaders\deathbeach')
                                and xyz[:, 2].min() < ocean[0]):
                            water = ocean
                            # Do not light the surface of the ocean with the seabed bump map.
                            if xyz[:, 2].max() < ocean[0]:
                                bump = None
                                submerged = True
                        args=(verts,base,light,chains.get((base_id,0)),lm,patches[pid],bump,layers,filter_lightmaps,water)
                        detail.append((area if priority else area*(4 if up else 1),pid,up,args))
                        # Apply the same authored blend to smaller patches before
                        # normal allocation so a resolution change retains the material.
                        if layers or filter_lightmaps or water:
                            small=near_surface(*args,side=16)
                            if small is not None:
                                patches[pid]=small[1]
                                filtered=normal_mips
                                if water:
                                    stats['ocean_fallback']+=1
                                    bed.append((xyz[:,:2].min(axis=0), xyz[:,:2].max(axis=0), xyz, pid))
                                if layers: stats['terrain_fallback']+=1
                                if filter_lightmaps: stats['filtered_lightmaps']+=1
                if plane is None or submerged: continue
                value=patch_record(patches[pid],verts,uv,plane,dirs,spec,portals,stats,filtered)
                if value is None:
                    stats['skipped']+=1
                    continue
                encoded,record,rank,lit=value
                if lit:
                    stats['directional']+=1
                    if decode_clut4(encoded,width=16,height=8)!=decode_clut4(patches[pid],width=16,height=8):
                        stats['changed']+=1
                candidates.append((rank,pid,record,encoded,lit))
    fx,links=light_bank(reader,definitions,pc_flame)
    table=bytearray(2*pc)
    records=bytearray()
    # Bound the optional expansion cache on large maps, leaving room for streamed poses.
    limit=min(MAX_RECORDS, (192*1024-16-LIGHT_BYTES-2*pc)//RECORD.size)
    for n,(_,pid,record,encoded,lit) in enumerate(sorted(candidates,reverse=True)):
        if n<limit:
            struct.pack_into('>H',table,2*pid,n+1)
            records.extend(record)
        if lit or n<limit:
            patches[pid]=encoded
    if bed and filter_lightmaps:
        _shore_waves(world['bsps'][0], reader, definitions, planes, chains, plans,
                     refs, counts, patches, bed, stats, budget)
    payload=rr._encode(index,source.hex(),geometry.hex(),starts,refs,patches)
    rows_saved=0
    body=fx+table+records
    if near:
        if priority:
            points = _gameplay_points(reader, definitions, budget, stats)
            detail = _priority_order(detail, points, budget)
        grid=near_bank(pc,16+len(body),detail,budget,stats,glass)
        if filter_lightmaps:
            fallback=_fallback_bank(grid,16+len(body),patches,table,stats)
        body+=grid
    if filter_lightmaps:
        pos=((16+LIGHT_BYTES+2*pc+len(records)+3)&~3)-16
        ids=struct.unpack_from(f'>{pc}H',body,pos+4)
        order=_floor_order(hcm,starts,refs,patches,{i for i,v in enumerate(ids) if v},budget)
        stats['floor_regions'],stats['floor_links']=struct.unpack_from('>HH',order)
        body+=order
        extra_fx, extra_links = _extra_lights(reader, definitions, fuel)
        if priority:
            # Keep the original floor ordering. Additional tiles may change
            # shading detail, never which faces are drawn or in which order.
            base_bytes = 16+len(body)-len(grid)-len(order)
            free = 1024*1024-16-len(body)-len(extra_fx)-len(fallback)
            rows_saved = len(grid)-len(_close_rows(grid,base_bytes,pc))
            extended = _fill_detail_tail(grid,base_bytes,detail,budget,stats,patches,free+rows_saved)
            if extended is not grid:
                fallback = _fallback_bank(extended,base_bytes,patches,table,stats)
            packed = _close_rows(extended,base_bytes,pc)
            require(len(extended)-len(packed)==rows_saved, 'Inconsistent row packing')
            stats['close_saved_bytes'] = rows_saved
            body = body[:base_bytes-16]+packed+order
        body += extra_fx + fallback
        links.extend(extra_links)
    header=struct.pack('>4sHHHHI',b'JRLC' if rows_saved else b'JRLB' if filter_lightmaps else b'JRL6' if near else b'JRL2',index,pc,len(records)//RECORD.size,RECORD.size,zlib.crc32(body))
    extra=header+body
    extra+=bytes(-len(extra)%2048)
    require(len(extra)<=(1024 if near else 512)*1024,'Lighting budget exceeded')
    def save(suffix, data):
        dest=out/f'MAP{index:02d}.{suffix}'
        with dest.open('xb') as stream: stream.write(data)
        require(rr._sha(dest.read_bytes())==rr._sha(data),'Relief readback failed')
        return rr._sha(data)
    return dict(map=name,edition=edition,source=reader.sha256,base=row['sha256'],render=save('HCR',payload),
                bank=save('HBL',extra),bytes=len(extra),records=len(records)//RECORD.size,stats=dict(stats),
                base_materials=base_materials,bindings=bindings,terrain_bindings=terrain_bindings,lights=links,portals=portals,vista=vista)


def cook(root, catalogue, definitions, out, expected, cancel=None, progress=None, *, near=False, terrain=False, priority=False, filter_lightmaps=False):
    root=Path(root)
    require(type(filter_lightmaps) is bool and (not filter_lightmaps or near is True), 'Invalid lightmap filtering option')
    require(type(priority) is bool and (not priority or near is True), 'Invalid placement priority option')
    require(type(terrain) is bool and (not terrain or near is True),'Invalid terrain option')
    out=rr._private_output(out)
    data=rr._read(root/'render/RENDER_BUILD.json',16<<20)
    require(rr._sha(data)==expected,'Changed render manifest')
    render=json.loads(data)
    require(len(render['maps'])==19,'Expected complete render inventory')
    selected=rr._catalogue(catalogue)
    budget=Budget(1800,cancel,progress)
    pc_flame = _pc_flame(selected, definitions, budget)
    fuel = _fuel_exhaust(selected, definitions, budget) if filter_lightmaps else None
    out.mkdir(parents=True,exist_ok=False)
    rows=[]
    if near:
        require(render.get('source_mips') is True,'Near textures require source mipmaps')
        materials=rr._read(root/'render/MATERIAL_INPUTS.json',64<<20)
        require(rr._sha(materials)==render['material_inputs_sha256'],'Changed material manifest')
        inventory=json.loads(materials)['maps']
    for index,row in enumerate(render['maps']):
        budget.check(stage='cook-render-data',source=row['map'],maps_done=index,maps_total=19)
        emission={s['datum'] for s in inventory[index]['shaders'] if s.get('self_illumination')} if near else set()
        rows.append(convert_map(root,dict(row,map_receipt=render['map_build_sha256']),index,selected,definitions,budget,out,pc_flame,near,emission,terrain,priority,filter_lightmaps,fuel))
    result=dict(schema='saturn-relief-v1',light_version=2,render=expected,maps=rows,cooker=rr._sha(Path(__file__).read_bytes()))
    if filter_lightmaps: result.update(filter_lightmaps=True,lightmap_filter_version=9,diffuse_response_version=1,fallback_light_version=2,attachment_version=1,albedo_filter_version=1)
    if priority: result.update(placement_priority=True,priority_version=1)
    if terrain: result.update(terrain_detail=True,terrain_version=1)
    if near: result.update(near32=True,close_source=64,light_corners=24,light_scale=True)
    result['vista_cooker']=rr._sha(Path(__file__).with_name('vista_mask.py').read_bytes())
    for module in ('base_materials','receiver_sites','gameplay_teleporter_fx'):
        result[module+'_cooker']=rr._sha(Path(__file__).with_name(module+'.py').read_bytes())
    with (out/'MANIFEST.json').open('x',encoding='ascii') as stream:
        json.dump(result,stream,sort_keys=True,indent=2)
    return result
