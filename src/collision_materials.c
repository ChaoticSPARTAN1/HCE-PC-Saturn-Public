#include "hc/collision_materials.h"
#include <string.h>

enum { HEADER = 32, NODE_BYTES = 20, TERMINAL = 0x8000, MISSING = 0xffff };
#define NORMAL_ONE INT64_C(1073741824)

static uint32_t be16(const uint8_t *p) {
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t *p) {
    return be16(p) << 16 | be16(p+2);
}

static int32_t signed_word(const uint8_t *p) {
    uint32_t word = be32(p);
    return word <= INT32_MAX ? (int32_t)word : -1 - (int32_t)(UINT32_MAX-word);
}

static int valid_child(uint32_t child, uint32_t nodes) {
    return child < nodes || child == MISSING || (child >= TERMINAL && child < TERMINAL + 255);
}

typedef struct {
    unsigned version, children, start_bits, leaf_width, plane_bits, reference_width;
} ContactFormat;

static unsigned bit_width(uint32_t value) {
    if (!value) return 0;
    unsigned width = 1;
    if (value >= 256u) { value >>= 8; width += 8; }
    if (value >= 16u) { value >>= 4; width += 4; }
    if (value >= 4u) { value >>= 2; width += 2; }
    return width + (value >= 2u);
}

static ContactFormat contact_format(const uint8_t *raw) {
    const unsigned version = be32(raw+4);
    const unsigned descriptor = be32(raw+28);
    ContactFormat format = {.version = version, .children = descriptor & 0xffffu,
                            .leaf_width = 32, .reference_width = version == 1 ? 32 : 24};
    if (version == 3) {
        format.start_bits = bit_width(be32(raw+16));
        format.leaf_width = format.start_bits + (descriptor >> 16);
        format.plane_bits = bit_width(be32(raw+8)-1);
        const unsigned child_bits = bit_width(format.children-1);
        if (!format.plane_bits) format.plane_bits = 1;
        format.reference_width = format.plane_bits + 1u + (child_bits ? child_bits : 1u);
    }
    return format;
}

static uint32_t packed_at(const uint8_t *data, uint32_t index, unsigned width) {
    const uint32_t bit = index * width;
    const unsigned shift = bit & 7u;
    const unsigned bytes = (width + shift + 7u) / 8u;
    const uint8_t *p = data + (bit >> 3);
    uint32_t value = (uint32_t)p[0] >> shift;
    for (unsigned i = 1; i < bytes; ++i) value |= (uint32_t)p[i] << (8u*i-shift);
    return value & (UINT32_MAX >> (32u-width));
}

static int padding_zero(const uint8_t *data, uint32_t count, unsigned width) {
    const uint32_t bits = count * width;
    const unsigned used = bits & 7u;
    return !used || !(data[bits >> 3] >> used);
}

static unsigned projection_at(const HcCollisionMaterials *view, uint32_t index, unsigned version) {
    if (version == 1) return view->projections[index];
    const uint32_t bit = 3u*index, shift = bit & 7u;
    const uint8_t *pair = view->projections + (bit >> 3);
    unsigned value = pair[0] >> shift;
    if (shift > 5) value |= (unsigned)pair[1] << (8u-shift);
    return value & 7u;
}

static void leaf_at(const HcCollisionMaterials *view, ContactFormat format, uint32_t index,
                    uint32_t *first, uint32_t *count) {
    if (format.version == 3) {
        const uint32_t record = packed_at(view->leaves, index, format.leaf_width);
        *first = record & ((1u << format.start_bits)-1u);
        *count = record >> format.start_bits;
    } else {
        const uint8_t *record = view->leaves + index*4u;
        *first = be16(record);
        *count = be16(record+2);
    }
}

static void reference_at(const HcCollisionMaterials *view, ContactFormat format, uint32_t index,
                         uint32_t *designator, uint32_t *child) {
    uint32_t slot;
    if (format.version == 3) {
        const uint32_t record = packed_at(view->references, index, format.reference_width);
        *designator = (record & ((1u << format.plane_bits)-1u)) |
                      (((record >> format.plane_bits) & 1u) << 15);
        slot = record >> (format.plane_bits+1u);
    } else {
        const uint8_t *ref = view->references + index*(format.reference_width/8u);
        *designator = be16(ref);
        if (format.version == 1) {
            *child = be16(ref+2);
            return;
        }
        slot = ref[2];
    }
    *child = slot < format.children ? be16(view->nodes - 2u*format.children + 2u*slot) : UINT32_MAX;
}

HcStatus hc_collision_materials_open(const void *data, size_t bytes, HcCollisionMaterials *out) {
    const uint8_t *raw = data;
    HcCollisionMaterials view;
    uint32_t refs, nodes, version, children, projection_bytes;
    if (!raw || !out) return HC_INVALID_ARGUMENT;
    if (bytes < HEADER || bytes > UINT32_MAX || memcmp(raw, "HCCM", 4) ||
        be32(raw+24) != bytes) return HC_INTEGRITY;
    version = be32(raw+4);
    const uint32_t descriptor = be32(raw+28);
    children = descriptor & 0xffffu;
    if (!((version == 1 && !descriptor) || (version == 2 && descriptor == children) ||
          (version == 3 && descriptor >> 16 && (descriptor >> 16) <= 16)) ||
        (version > 1 && (!children || children > 256)))
        return HC_INTEGRITY;
    view.plane_count = be32(raw+8);
    view.leaf_count = be32(raw+12);
    refs = be32(raw+16);
    nodes = be32(raw+20);
    if (!view.plane_count || view.plane_count > TERMINAL || !view.leaf_count || view.leaf_count >= 65536u ||
        refs >= 65536u || nodes > TERMINAL || children > refs)
        return HC_INTEGRITY;
    const ContactFormat format = contact_format(raw);
    const uint32_t leaf_bytes = (format.leaf_width*view.leaf_count + 7u)/8u;
    const uint32_t reference_bytes = (format.reference_width*refs + 7u)/8u;
    projection_bytes = version > 1 ? (3u*view.plane_count + 7u) / 8u : view.plane_count;
    if (bytes != HEADER + projection_bytes + leaf_bytes + reference_bytes + 2u*children + NODE_BYTES*nodes)
        return HC_INTEGRITY;
    view.projections = raw + HEADER;
    view.leaves = view.projections + projection_bytes;
    view.references = view.leaves + leaf_bytes;
    const uint8_t *child_dictionary = view.references + reference_bytes;
    view.nodes = child_dictionary + 2u*children;
    if (version == 3 && (!padding_zero(view.projections, view.plane_count, 3) ||
        !padding_zero(view.leaves, view.leaf_count, format.leaf_width) ||
        !padding_zero(view.references, refs, format.reference_width))) return HC_INTEGRITY;
    for (uint32_t i = 0; i < view.plane_count; ++i) {
        unsigned flags = projection_at(&view, i, version);
        if (flags >= 7u || (flags & 3u) == 3u) return HC_INTEGRITY;
    }
    for (uint32_t i = 0; i < view.leaf_count; ++i) {
        uint32_t start, count;
        leaf_at(&view, format, i, &start, &count);
        if (start > refs || count > refs-start) return HC_INTEGRITY;
    }
    for (uint32_t i = 0; i < children; ++i) {
        if (!valid_child(be16(child_dictionary+2u*i), nodes)) return HC_INTEGRITY;
    }
    for (uint32_t i = 0; i < refs; ++i) {
        uint32_t designator, child;
        reference_at(&view, format, i, &designator, &child);
        if ((designator & 0x7fffu) >= view.plane_count || !valid_child(child, nodes))
            return HC_INTEGRITY;
    }
    for (uint32_t i = 0; i < nodes; ++i) {
        const uint8_t *node = view.nodes + i*NODE_BYTES;
        int32_t x = signed_word(node), y = signed_word(node+4);
        if (x < -NORMAL_ONE || x > NORMAL_ONE || y < -NORMAL_ONE || y > NORMAL_ONE ||
            !valid_child(be16(node+16), i) || !valid_child(be16(node+18), i)) return HC_INTEGRITY;
    }
    *out = view;
    return HC_OK;
}

uint64_t hc_collision_materials_mask(const HcCollisionMaterials *view) {
    uint64_t mask = 0;
    if (!view || !view->projections) return 0;
    const uint8_t *data = view->projections-HEADER;
    uint32_t refs = be32(data+16), nodes = be32(data+20);
    const ContactFormat format = contact_format(data);
    for (uint32_t i = 0; i < refs; ++i) {
        uint32_t designator, child;
        reference_at(view, format, i, &designator, &child);
        if (child >= TERMINAL && child < TERMINAL+64) mask |= UINT64_C(1) << (child-TERMINAL);
    }
    for (uint32_t i = 0; i < nodes; ++i) {
        const uint8_t *record = view->nodes+i*NODE_BYTES;
        for (unsigned j = 16; j <= 18; j += 2) {
            uint32_t child = be16(record+j);
            if (child >= TERMINAL && child < TERMINAL+64) mask |= UINT64_C(1) << (child-TERMINAL);
        }
    }
    return mask;
}

static uint64_t magnitude(int32_t value) {
    return value < 0 ? (uint64_t)(-(int64_t)value) : (uint64_t)value;
}

static HcStatus material_at(const HcCollisionMaterials *view, uint32_t leaf, uint32_t plane,
                            HcCollisionPoint impact, uint32_t position_error, uint8_t *material) {
    int32_t coordinates[3] = {impact.x, impact.y, impact.z};
    uint32_t first_ref, count;
    unsigned axis, positive;
    if (!view || !view->projections || !material || leaf >= view->leaf_count || plane >= view->plane_count)
        return HC_INVALID_ARGUMENT;
    const ContactFormat format = contact_format(view->projections-HEADER);
    unsigned projection = projection_at(view, plane, format.version);
    axis = projection & 3u;
    positive = projection >> 2;
    leaf_at(view, format, leaf, &first_ref, &count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t designator, child;
        reference_at(view, format, first_ref+i, &designator, &child);
        unsigned first, second;
        int32_t x, y;
        if ((designator & 0x7fffu) != plane) continue;
        first = (axis+1u) % 3u;
        second = (axis+2u) % 3u;
        if (positive == (designator >> 15)) {
            unsigned swap = first;
            first = second;
            second = swap;
        }
        x = coordinates[first];
        y = coordinates[second];
        while (child < TERMINAL) {
            const uint8_t *node = view->nodes + child*NODE_BYTES;
            int32_t nx = signed_word(node), ny = signed_word(node+4);
            int64_t distance = (int64_t)x*nx + (int64_t)y*ny - (int64_t)signed_word(node+8)*NORMAL_ONE;
            int64_t error = (int64_t)(be32(node+12) + (magnitude(nx)+magnitude(ny))*position_error);
            if (error && distance >= -error && distance <= error) return HC_NOT_READY;
            child = be16(node+(distance >= 0 ? 18 : 16));
        }
        if (child == MISSING) continue;
        *material = (uint8_t)(child-TERMINAL);
        return HC_OK;
    }
    return HC_MISSING_SOURCE;
}

HcStatus hc_collision_material_at(const HcCollisionMaterials *view, uint32_t leaf, uint32_t plane,
                                  HcCollisionPoint impact, uint8_t *material) {
    return material_at(view, leaf, plane, impact, 0, material);
}

HcStatus hc_collision_contact_material(const HcCollisionMaterials *view, const HcPointContact *point,
                                       uint8_t *material) {
    if (!point || point->error_q16 > INT32_MAX) return HC_INVALID_ARGUMENT;
    return material_at(view, point->leaf, point->plane, point->position, point->error_q16, material);
}
