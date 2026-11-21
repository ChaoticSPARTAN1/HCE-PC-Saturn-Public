#ifndef HC_COLLISION_WIRE_IMPL_H
#define HC_COLLISION_WIRE_IMPL_H

#include "hc/collision_loader.h"

#define HC_WIRE_LEAF UINT32_C(0x80000000)

enum {
    HC_WIRE_HEADER = 32, HC_WIRE_PACKED_HEADER = 40,
    HC_WIRE_PACKED_PLANE = 18, HC_WIRE_PACKED_NODE = 4, HC_WIRE_CHILD_PAIR = 4,
    HC_WIRE_PLANE_MASK = 0x3fff
};

static inline uint32_t hc_wire_u16(const uint8_t *p) {
    return (uint32_t)p[0] << 8 | p[1];
}

static inline uint32_t hc_wire_u32(const uint8_t *p) {
    return hc_wire_u16(p) << 16 | hc_wire_u16(p+2);
}

static inline int32_t hc_wire_s32(const uint8_t *p) {
    uint32_t value = hc_wire_u32(p);
    return value <= INT32_MAX ? (int32_t)value : -1-(int32_t)(UINT32_MAX-value);
}

static inline uint32_t hc_wire_plane_stride(unsigned version) {
    return version == 3 ? HC_WIRE_PACKED_PLANE : version == 2 ? 20 : 24;
}

static inline uint32_t hc_wire_node_stride(unsigned version) {
    return version == 3 ? HC_WIRE_PACKED_NODE : version == 2 ? 6 : 12;
}

static inline HcCollisionPlane hc_wire_plane(const HcCollisionWireView *view, uint32_t index) {
    unsigned version = view->data[7];
    unsigned stride = hc_wire_plane_stride(version);
    size_t header = version == 3 ? HC_WIRE_PACKED_HEADER : HC_WIRE_HEADER;
    const uint8_t *p = view->data + header + (size_t)index*stride;
    HcCollisionPlane plane = {{hc_wire_s32(p), hc_wire_s32(p+4), hc_wire_s32(p+8)},
                              hc_wire_s32(p+12), 0};
    if (version == 3) {
        const uint8_t *errors = view->data + header + view->plane_count * stride;
        plane.error_q46 = hc_wire_u32(errors + 4u*hc_wire_u16(p+16));
    } else {
        plane.error_q46 = hc_wire_u32(p+16);
        if (version == 1) plane.error_q46 = plane.error_q46 << 32 | hc_wire_u32(p+20);
    }
    return plane;
}

static inline uint32_t hc_wire_child(uint32_t child, uint32_t nodes) {
    if (child == 65535) return UINT32_MAX;
    if (child >= nodes) return HC_WIRE_LEAF | (child-nodes);
    return child;
}

static inline HcCollisionNode hc_wire_node(const HcCollisionWireView *view, uint32_t index) {
    const uint8_t *p = view->data + view->node_offset;
    if (view->data[7] == 3) {
        p += (size_t)index*HC_WIRE_PACKED_NODE;
        uint32_t kind = hc_wire_u16(p), value = hc_wire_u16(p+2);
        uint32_t back, front;
        switch (kind >> 14) {
        case 0:
            back = index+1;
            front = hc_wire_child(value, view->node_count);
            break;
        case 1:
            back = hc_wire_child(value, view->node_count);
            front = index+1;
            break;
        case 2:
            back = UINT32_MAX;
            front = hc_wire_child(value, view->node_count);
            break;
        default:
            p = view->data + view->node_offset + view->node_count*HC_WIRE_PACKED_NODE + value*HC_WIRE_CHILD_PAIR;
            back = hc_wire_child(hc_wire_u16(p), view->node_count);
            front = hc_wire_child(hc_wire_u16(p+2), view->node_count);
            break;
        }
        return (HcCollisionNode){kind & HC_WIRE_PLANE_MASK, back, front};
    }
    if (view->data[7] == 2) {
        p += (size_t)index*6;
        return (HcCollisionNode){hc_wire_u16(p),
            hc_wire_child(hc_wire_u16(p+2), view->node_count),
            hc_wire_child(hc_wire_u16(p+4), view->node_count)};
    }
    p += (size_t)index*12;
    return (HcCollisionNode){hc_wire_u32(p), hc_wire_u32(p+4), hc_wire_u32(p+8)};
}
#endif
