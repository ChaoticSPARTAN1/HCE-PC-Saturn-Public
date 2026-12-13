#ifndef HC_SATURN_SURFACE_LIGHT_H
#define HC_SATURN_SURFACE_LIGHT_H

#include <stdbool.h>
#include <stdint.h>

/* The same Q7 coordinates select both the cropped texture and its light sample. */
typedef struct { uint8_t b,c; } PackedPatchCoord;
typedef struct { int16_t vertex[4][3]; } HcLightGeometry;

_Static_assert(sizeof(HcLightGeometry)==24, "Light geometry layout");

/* Sample a short event at its peak on the first shared presentation.
   A late presentation must never wrap the fade or restart its clock. */
static inline unsigned hc_light_gain(unsigned age, unsigned duration, bool first,
                                      unsigned latch_limit)
{
    if (first && age < latch_limit && duration < latch_limit) return 256u;
    if (!duration) return age ? 0u : 256u;
    if (age >= duration) return 0u;
    return ((duration - age) << 8) / duration;
}

/* Each source has its own world direction. Reject the back side per
   normal before summing, including where a bolt overlaps a muzzle.
   At most four pulses plus the co-located quickflash contribute.
   Even 5 * 3 * 128 * 128 * 255 * 31 fits an unsigned 32-bit product. */
typedef struct {
    int direction[3];
    unsigned rgb[3], slots;
} HcSurfaceLamp;

static inline unsigned hc_surface_energy(const HcSurfaceLamp *lamps, unsigned count,
                                         const int8_t normal[3], unsigned energy[3])
{
    unsigned slots = 0;
    energy[0] = energy[1] = energy[2] = 0;
    if (!count) return 0;
    if (count == 1) {
        const int *d = lamps->direction;
        int dot = normal[0]*d[0] + normal[1]*d[1] + normal[2]*d[2];
        if (dot <= 0) return 0;
        energy[0] = (unsigned)dot * lamps->rgb[0];
        energy[1] = (unsigned)dot * lamps->rgb[1];
        energy[2] = (unsigned)dot * lamps->rgb[2];
        return lamps->slots;
    }
    for (unsigned i = 0; i < count; ++i) {
        const int *d = lamps[i].direction;
        int dot = normal[0]*d[0] + normal[1]*d[1] + normal[2]*d[2];
        if (dot <= 0) continue;
        slots |= lamps[i].slots;
        energy[0] += (unsigned)dot * lamps[i].rgb[0];
        energy[1] += (unsigned)dot * lamps[i].rgb[1];
        energy[2] += (unsigned)dot * lamps[i].rgb[2];
    }
    return slots;
}

/* Map the center of a cropped VDP1 strip back to the source surface.
   Triangles carry barycentric B,C. Quads carry bilinear U,V. The maximum
   sum of weights is 2^16 and vertex magnitudes never exceed 32767. */
static inline bool hc_crop_center(const HcLightGeometry *face,
                                  const PackedPatchCoord *corners,
                                  bool quad, int16_t point[3])
{
    if (face->vertex[0][0]==INT16_MIN) return false;
    int b=0,c=0;
    for (unsigned i=0;i<4;++i) {
        b+=corners[i].b;
        c+=corners[i].c;
    }
    int w[4];
    if (quad) {
        int u=(b+1)>>1, v=(c+1)>>1;
        w[0]=(256-u)*(256-v); w[1]=u*(256-v);
        w[2]=u*v; w[3]=(256-u)*v;
    } else {
        w[0]=512-b-c; w[1]=b; w[2]=c; w[3]=0;
    }
    for (unsigned i=0;i<3;++i) {
        int sum=0;
        for (unsigned j=0;j<4;++j) sum+=w[j]*face->vertex[j][i];
        point[i]=(int16_t)(sum>>(quad ? 16 : 9));
    }
    return true;
}
#endif
