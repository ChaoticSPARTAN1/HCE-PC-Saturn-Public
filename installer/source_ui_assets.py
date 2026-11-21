"""Bounded original UI font retention and schema dependency inventory."""
from collections import Counter
import hashlib
import struct
from types import SimpleNamespace

from .cache_reader import Budget, SourceError, check_span
from .source_world import WorldLimits, fields, _block, transitive_graph


def retain_ui(reader, definitions):
    if reader.header['kind'] != 2 or reader.header['name'] != 'ui':
        raise SourceError('UNSUPPORTED_FORMAT', 'Expected original UI cache')
    budget = Budget(180)
    fonts = []
    chunks = []
    used = 0
    def retain(name, raw):
        nonlocal used
        used += len(raw)
        if used > 128 << 20:
            raise SourceError('CAPACITY', 'UI retention exceeds byte bound')
        chunks.append((name, raw))
        return {'chunk': name, 'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest()}
    for tag in reader.tags:
        budget.check()
        if tag.group_name != 'font':
            continue
        if tag.indexed:
            raise SourceError('UNSUPPORTED_FORMAT', 'Indexed fonts need qualified resource resolution')
        prefix = 'font-%08x' % tag.datum
        root = reader.read(tag.address, definitions.size('Font'))
        count, pointer, stride, _ = _block(reader, definitions, tag.address, 'Font', 'characters')
        if count > 32767 or stride != 20:
            raise SourceError('CAPACITY', 'Font character layout exceeds reviewed bound')
        character_raw = reader.read(pointer, count * stride) if count else b''
        pixel_at = tag.address + fields(definitions, 'Font')['pixels'][0]
        descriptor = reader.read(pixel_at, 20)
        size, flags, file_offset, address, identifier = struct.unpack('<5I', descriptor)
        if size > 8388608 or flags:
            raise SourceError('UNSUPPORTED_FORMAT', 'Unsupported font pixel descriptor')
        pixels = reader.read(address, size) if size else b''
        glyphs = []
        for index in range(count):
            character, advance, width, height, x, y, hardware, offset = struct.unpack_from('<H5hH2xi', character_raw, index * 20)
            if height < 0 or width < 0 and height != 0:
                raise SourceError('INTEGRITY', 'Negative font glyph dimensions')
            # Preserve raw channels; pixel decoding/coverage semantics are separate qualification.
            pixel_size = width * height if height else 0
            check_span(offset, pixel_size, len(pixels), 'font glyph pixel range')
            glyphs.append({'character': character, 'advance': advance, 'width': width, 'height': height,
                           'origin_x': x, 'origin_y': y, 'hardware_index': hardware, 'pixel_offset': offset,
                           'pixel_bytes': pixel_size,
                           'pixel_sha256': hashlib.sha256(pixels[offset:offset + pixel_size]).hexdigest()})
        tables = []
        tc, tp, ts, tk = _block(reader, definitions, tag.address, 'Font', 'character tables')
        if tc > 256:
            raise SourceError('CAPACITY', 'Font character table count exceeds bound')
        for i in range(tc):
            cc, cp, cs, _ = _block(reader, definitions, tp + i * ts, tk, 'character table')
            if cc > 256 or cs != 2:
                raise SourceError('CAPACITY', 'Font lookup exceeds bound')
            raw = reader.read(cp, cc * cs) if cc else b''
            if any(v != 65535 and v >= count for (v,) in struct.iter_unpack('<H', raw)):
                raise SourceError('INTEGRITY', 'Font lookup index escapes character array')
            tables.append(retain(prefix + '-lookup-%03u.bin' % i, raw))
        fonts.append({'datum': tag.datum, 'name': tag.name, 'root': retain(prefix + '-root.bin', root),
                      'metrics': dict(zip(('flags', 'ascending_height', 'descending_height', 'leading_height', 'leading_width', 'encoding', 'cjk_codes'), struct.unpack_from('<I4h2H', root))),
                      'characters': retain(prefix + '-characters.bin', character_raw), 'glyphs': glyphs,
                      'pixel_descriptor': descriptor.hex(), 'pixels': retain(prefix + '-pixels.bin', pixels),
                      'character_tables': tables, 'raster_semantics_qualified': False})
    roots = [t for t in reader.tags if t.group_name in ('DeLa', 'font', 'matg', 'Soul')]
    nodes, edges, gaps = {}, {}, set()
    view = SimpleNamespace(**reader.__dict__)
    view.tag, view.read, view.block = reader.tag, reader.read, reader.block
    for tag in roots:
        budget.check()
        if tag.datum in nodes:
            continue
        view.scenario = tag
        graph = transitive_graph(view, definitions, [], limits=WorldLimits(seconds=120))
        nodes.update((n['datum'], n) for n in graph['nodes'])
        edges.update(((e['from'], e['field'], e['to'], e['address']), e) for e in graph['edges'])
        gaps.update(graph['unresolved'])
    start, size = reader.header['tag_offset'], reader.header['tag_bytes']
    retained_tag_data = retain('source-tag-data.bin', reader.data[start:start + size])
    return {'schema': 'source-ui-retention-v1', 'source_sha256': reader.sha256, 'fonts': fonts,
            'tag_data': retained_tag_data, 'tag_classes': dict(sorted(Counter(t.group_name for t in reader.tags).items())),
            'inventory': [{'datum': t.datum, 'class': t.group_name, 'name': t.name, 'indexed': t.indexed} for t in reader.tags],
            'graph': {'roots': [t.datum for t in roots], 'nodes': sorted(nodes.values(), key=lambda n: n['datum']),
                      'edges': sorted(edges.values(), key=lambda e: (e['from'], e['field'], e['to'])), 'unresolved': sorted(gaps)},
            'runtime_ready': False, 'bitmap_pixel_conversion': 'not run', 'audio_conversion': 'not run',
            'menu_animation_evaluation': 'not run', 'semantic_graph_complete': False,
            'retained_bytes': used}, chunks
