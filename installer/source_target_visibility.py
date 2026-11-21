"""Conservative target-matrix visibility with explicit unbounded-path retention.

This reference only prunes the pinned static texture direct-command profile.
Potential near/guard/reconstructed/subdivided paths remain unconditional PVS
exceptions. Overflow returns the entire static PVS, never a truncated scene.
"""
from collections import deque
from dataclasses import dataclass
from itertools import product
import math
from .cache_reader import Budget,SourceError
from .source_frustum import FrustumLimits,prepare_scene
from .source_pack import fixed
from .source_projection import optical_center_guard,project,projection_domain,transform,view_error_units
from .source_visibility import VisibilityCapacity,candidate_union,point_clusters


def surface_pvs_rows(table, *, limits, cancel=None):
    """Precompute exact immutable surface bitsets; retain every always-admit ID."""
    row_bytes=(table.surface_count+7)//8
    if row_bytes*len(table.rows)>limits.output_bytes:
        raise SourceError('CAPACITY','Precomputed source PVS rows exceed the output bound')
    result=bytearray();budget=Budget(limits.seconds,cancel)
    for cluster in range(len(table.rows)):
        budget.check()
        bits=bytearray(row_bytes)
        for surface in candidate_union(table,((cluster,),),capacity=table.surface_count,limits=limits,cancel=cancel):
            bits[surface>>3]|=1<<(surface&7)
        result.extend(bits)
    return bytes(result)


@dataclass(frozen=True)
class TargetScene:
    table: object
    points: tuple
    triangles: tuple
    clusters: tuple
    portals: tuple
    bounds: tuple


@dataclass(frozen=True)
class TargetAdmission:
    status: str
    reason: str
    surfaces: tuple
    direct_surfaces: tuple
    exception_surfaces: tuple
    native_trivial_rejects: int
    pvs_surfaces: int
    portal_steps: int
    subcluster_tests: int
    subcluster_rejects: int
    visible_clusters: tuple
    source_box_radius_q16: int


def prepare_target_scene(bsp,metadata,table,*,limits,cancel=None):
    retained=prepare_scene(bsp,metadata,table,limits=limits,cancel=cancel)
    convert=lambda p:(fixed(p[0],16),fixed(-p[2],16),fixed(p[1],16))
    points=[];triangles=[None]*table.surface_count
    for material in bsp['materials']:
        base=len(points);points.extend(convert(v['position']) for v in material['vertices'])
        for surface in range(material['first_surface'],material['first_surface']+material['surface_count']):
            triangles[surface]=tuple(base+i for i in bsp['surfaces'][surface])
    portals=tuple((front,back,tuple(convert(p) for p in vertices),flags) for front,back,vertices,flags in retained.portals)
    clusters=[]
    for direct,subs,portals_for_cluster in retained.clusters:
        boxes=[]
        for bounds,surfaces in subs:
            native=(bounds[0]*16*65536,bounds[1]*16*65536,-bounds[5]*16*65536,-bounds[4]*16*65536,bounds[2]*16*65536,bounds[3]*16*65536)
            box=tuple(math.floor(v) if i%2==0 else math.ceil(v) for i,v in enumerate(native))
            if any(not -(1<<31)<=v<1<<31 for v in box):raise SourceError('CAPACITY','Source subcluster bounds exceed native coordinate envelope')
            boxes.append((box,surfaces))
        clusters.append((direct,tuple(boxes),portals_for_cluster))
    all_points=points+[p for _,_,vertices,_ in portals for p in vertices]
    all_points.extend(tuple(box[i*2+edge] for i,edge in enumerate(edges))
                      for _,subs,_ in clusters for box,_ in subs for edges in product((0,1),repeat=3))
    bounds=tuple(v for axis in range(3) for v in (min(p[axis] for p in all_points),max(p[axis] for p in all_points)))
    return TargetScene(table,tuple(points),tuple(triangles),tuple(clusters),portals,bounds)


def native_path(codes,*,special_texture_path=False):
    common=codes[0]&codes[1]&codes[2]
    if common&47:return 'NATIVE_REJECT'
    if special_texture_path or (codes[0]|codes[1]|codes[2])&112:return 'EXCEPTION'
    return 'DIRECT'


def rectangle_intersection(first,second):
    result=(max(first[0],second[0]),min(first[1],second[1]),max(first[2],second[2]),min(first[3],second[3]))
    return result if result[0]<=result[1] and result[2]<=result[3] else None


def screen_padding(pd,near,center,right,bottom,errors):
    """Direct-command source drift + divider/floor + one raster pixel.

    Direct vertices are inside the512pixel SDK guard. Two pixels bound the
    initial divider/floor error; the additional allowances cover raster fill
    and outward projection of portal intervals through the same divider.
    """
    depth=near+1-errors[2]
    if depth<=0:return None
    offset=max(center[0]+512,right+512-center[0],center[1]+512,bottom+512-center[1])+2
    numerator=pd*max(errors[:2])+offset*errors[2]*65536
    denominator=depth*65536
    return 5+(numerator+denominator-1)//denominator


def projected_bounds(vertices,pd,center,full,errors,*,near=0,padding=2):
    if len(vertices)<3:return full
    if all(p[2]+errors[2]<0 for p in vertices):return None
    if any(p[2]-errors[2]<=near or p[2]+errors[2]>(1<<31)-1 for p in vertices):return full
    extrema=[]
    for axis in range(2):
        pixels=[center[axis]+(((p[axis]+sign*errors[axis])*(pd*65536//(p[2]+depth*errors[2])))>>32) for p in vertices for sign in (-1,1) for depth in (-1,1)]
        extrema.extend((min(pixels)-padding,max(pixels)+padding))
    return rectangle_intersection(full,tuple(extrema))


def query_target_scene(scene,matrix,eye,*,pd,near,split,visibility_limits,limits,capacity,special_texture_path=False,cancel=None,progress=None):
    budget=Budget(limits.seconds,cancel,progress)
    radius,_,optical_center,_=optical_center_guard(matrix,eye)
    projection_domain(matrix,scene.bounds,pd,near)
    source_center=(optical_center[0]/(16*65536),optical_center[2]/(16*65536),-optical_center[1]/(16*65536))
    location=point_clusters(scene.table,source_center,limits=visibility_limits,cancel=cancel)
    if not location.clusters or location.status in ('SOLID','UNASSIGNED'):raise SourceError('NOT_READY','Actual optical center has no qualified source cluster')
    pvs=candidate_union(scene.table,(location.clusters,),capacity=scene.table.surface_count,limits=visibility_limits,cancel=cancel)
    def result(status,reason,surfaces,direct=(),exceptions=(),rejects=0,steps=0,tests=0,rejected_boxes=0,windows=()):
        if len(surfaces)>capacity:raise VisibilityCapacity(len(surfaces))
        return TargetAdmission(status,reason,tuple(sorted(surfaces)),tuple(sorted(direct)),tuple(sorted(exceptions)),rejects,len(pvs),steps,tests,rejected_boxes,tuple(sorted(windows)),radius)
    def fallback(reason):return result('CONSERVATIVE_PVS',reason,pvs)
    if location.status=='AMBIGUOUS':return fallback('Actual optical center lies on source boundary')
    center=(152,39 if split else 83);right=303;bottom=79 if split else 167
    errors=tuple(math.ceil(e) for e in view_error_units(matrix))
    padding=screen_padding(pd,near,center,right,bottom,errors)
    if padding is None or padding>=min(right+1,bottom+1):return fallback('Projection uncertainty spans the viewport')
    full=(-padding,right+padding,-padding,bottom+padding)
    views=[];screen=[];codes=[]
    for index,point in enumerate(scene.points):
        if index%512==0:budget.check()
        value=transform(matrix,point);xy,zc,_=project(value,pd=pd,near=near,center=center,right=right,bottom=bottom)
        sx,sy=xy>>16,xy&65535
        views.append(value);screen.append((sx-65536 if sx&32768 else sx,sy-65536 if sy&32768 else sy));codes.append(zc&127)
    direct=set();exceptions=set(scene.table.always_surfaces);rejects=0
    for surface in pvs:
        if surface in exceptions:continue
        path=native_path(tuple(codes[i] for i in scene.triangles[surface]),special_texture_path=special_texture_path)
        if path=='DIRECT':direct.add(surface)
        elif path=='EXCEPTION':exceptions.add(surface)
        else:rejects+=1
    allowed=0
    for cluster in location.clusters:allowed|=scene.table.rows[cluster]
    windows={cluster:full for cluster in location.clusters};queue=deque(location.clusters);queued=set(location.clusters);portal_cache={};steps=0
    while queue:
        budget.check()
        cluster=queue.popleft();queued.remove(cluster)
        for portal in scene.clusters[cluster][2]:
            steps+=1
            if steps>limits.portal_steps:return fallback('Portal traversal work bound exceeded')
            if portal not in portal_cache:
                portal_cache[portal]=projected_bounds(tuple(transform(matrix,p) for p in scene.portals[portal][2]),pd,center,full,errors,near=near,padding=padding)
            bound=portal_cache[portal]
            if bound is None:continue
            front,back,_,_=scene.portals[portal];other=back if front==cluster else front
            if other==65535 or not allowed&(1<<other):continue
            aperture=rectangle_intersection(windows[cluster],bound)
            if aperture is None:continue
            if other in windows:
                old=windows[other];aperture=(min(old[0],aperture[0]),max(old[1],aperture[1]),min(old[2],aperture[2]),max(old[3],aperture[3]))
            if windows.get(other)!=aperture:
                windows[other]=aperture
                if other not in queued:queue.append(other);queued.add(other)
    admitted=set(exceptions);admitted_direct=set();tests=box_tests=box_rejects=0
    def consider(surface,window):
        nonlocal tests
        tests+=1
        if tests>limits.surface_tests:return False
        if surface not in direct or surface in admitted_direct:return True
        pixels=[screen[i] for i in scene.triangles[surface]]
        bound=(min(p[0] for p in pixels),max(p[0] for p in pixels),min(p[1] for p in pixels),max(p[1] for p in pixels))
        if rectangle_intersection(bound,window) is not None:admitted.add(surface);admitted_direct.add(surface)
        return True
    for cluster,window in windows.items():
        budget.check()
        members,subclusters,_=scene.clusters[cluster]
        for surface in members:
            if not consider(surface,window):return fallback('Surface traversal work bound exceeded')
        for box,members in subclusters:
            box_tests+=1
            corners=tuple(transform(matrix,(x,y,z)) for x in box[:2] for y in box[2:4] for z in box[4:])
            bound=projected_bounds(corners,pd,center,full,(1,1,1),near=near,padding=padding)
            if bound is None or rectangle_intersection(bound,window) is None:box_rejects+=1;continue
            for surface in members:
                if not consider(surface,window):return fallback('Surface traversal work bound exceeded')
    if not admitted.issubset(pvs):raise SourceError('INTEGRITY','Target admission escaped source PVS inventory')
    return result('DIRECT_WITH_EXCEPTIONS','Only pinned direct texture path portal-pruned; all reconstruction paths retained',admitted,admitted_direct,exceptions,rejects,steps,box_tests,box_rejects,windows)
