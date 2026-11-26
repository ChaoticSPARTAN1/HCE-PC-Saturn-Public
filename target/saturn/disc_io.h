#ifndef HC_SATURN_DISC_IO_H
#define HC_SATURN_DISC_IO_H

#include "hc/core.h"

enum { HC_DISC_SECTOR_BYTES = 2048 };

typedef struct {
    void *handle;
    uint32_t bytes;
} HcSaturnDiscFile;

typedef struct {
    HcSaturnDiscFile *file;
    HcStatus (*service)(void *context);
    void *service_context;
    uint16_t sectors_per_service;
} HcSaturnDiscStream;

/* Initialize each file to zero. Run on the master CPU after Jo FS startup.
   The caller serializes data reads, disc audio and other CD-block access. */
HcStatus hc_saturn_disc_open(HcSaturnDiscFile *, const char *root_name);
/* Offset is sector-aligned. The final bytes may be shorter than a sector.
   A read failure can change the scratch buffer but leaves used equal to zero. */
HcStatus hc_saturn_disc_read(void *file, uint32_t offset, uint32_t bytes, HcBuffer *);
/* The service runs between completed CD operations and may abort the staged
   read. It must leave the file, destination and current render snapshot alive. */
HcStatus hc_saturn_disc_stream_read(void *stream, uint32_t offset, uint32_t bytes, HcBuffer *);
void hc_saturn_disc_close(HcSaturnDiscFile *);
/* Returns non-zero if a Saturn physical address lies outside Low/High Work RAM
   (e.g. A-Bus Cart RAM 0x02xxxxxx/0x22xxxxxx) and must bounce through WRAM. */
int hc_saturn_disc_addr_needs_bounce(uintptr_t addr);

#endif
