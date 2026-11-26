#include "disc_io.h"
#include <jo/jo.h>
#include <limits.h>
#include <string.h>

enum {
    DISC_BOUNCE_BYTES = HC_DISC_SECTOR_BYTES,
    DISC_DIRECT_MAX_SECTORS = 16,
    DISC_DIRECT_MAX_BYTES = DISC_DIRECT_MAX_SECTORS * HC_DISC_SECTOR_BYTES,
    DISC_READ_RETRIES = 3
};

int hc_saturn_disc_addr_needs_bounce(uintptr_t addr) {
    const uint32_t phys = (uint32_t)(addr & (uintptr_t)UINT32_C(0x1FFFFFFF));
    /* A-Bus CS0 Cart RAM (0x02000000..0x03FFFFFF), CS1 (0x04000000..0x04FFFFFF),
       and CS2/B-Bus (0x05000000..0x05FFFFFF) must never receive direct CD-Block
       DMA. Only Low WRAM (0x00200000..0x002FFFFF) and High WRAM (0x06000000+)
       are direct DMA destinations. */
    return phys >= UINT32_C(0x02000000) && phys < UINT32_C(0x06000000);
}

#ifdef __sh__
static void purge_sh2_cache_range(uintptr_t addr, uint32_t bytes) {
    if (addr >= UINT32_C(0x20000000) || !bytes) return;
    uintptr_t cur = addr & ~(uintptr_t)15u;
    const uintptr_t end = addr + bytes;
    for (; cur < end; cur += 16u)
        *(volatile uint32_t *)(UINT32_C(0x40000000) | cur) = 0u;
}
#endif

static void copy_bounce_to_dest(void *dest, const uint32_t *bounce, uint32_t bytes) {
#ifdef __sh__
    const uintptr_t addr = (uintptr_t)dest;
    const uintptr_t uncached = addr | (uintptr_t)UINT32_C(0x20000000);
    const uintptr_t src_uncached = (uintptr_t)bounce | (uintptr_t)UINT32_C(0x20000000);
    volatile uint32_t *d32 = (volatile uint32_t *)uncached;
    const volatile uint32_t *s32 = (const volatile uint32_t *)src_uncached;
    const uint32_t words = bytes / 4u;
    for (uint32_t i = 0u; i < words; ++i)
        d32[i] = s32[i];
    const uint32_t tail = bytes & 3u;
    if (tail) {
        volatile uint8_t *d8 = (volatile uint8_t *)(uncached + words * 4u);
        const volatile uint8_t *s8 = (const volatile uint8_t *)(src_uncached + words * 4u);
        for (uint32_t i = 0u; i < tail; ++i)
            d8[i] = s8[i];
    }
    if (addr < UINT32_C(0x20000000))
        purge_sh2_cache_range(addr, bytes);
#else
    memcpy(dest, bounce, bytes);
#endif
}

static int read_chunk_with_retry(HcSaturnDiscFile *file, uint32_t offset, uint32_t chunk, void *target) {
    const uint32_t sector = offset / HC_DISC_SECTOR_BYTES;
    const uint32_t sector_count = (chunk + HC_DISC_SECTOR_BYTES - 1u) / HC_DISC_SECTOR_BYTES;
    for (unsigned attempt = 0u; attempt < DISC_READ_RETRIES; ++attempt) {
        if (!__jo_fs_seek_sector(file->handle, (int)sector))
            continue;
        if (__jo_fs_read_sectors(file->handle, (int)sector_count, target, (int)chunk) == (int)chunk)
            return 1;
    }
    return 0;
}

static
#ifdef __GNUC__
__attribute__((noinline))
#endif
HcStatus read_bounced(HcSaturnDiscFile *file, uint32_t offset, uint32_t bytes, uint8_t *dest) {
    uint32_t bounce[DISC_BOUNCE_BYTES / sizeof(uint32_t)];
    uint32_t done = 0u;
    while (done < bytes) {
        const uint32_t chunk = (bytes - done) < DISC_BOUNCE_BYTES ? (bytes - done) : DISC_BOUNCE_BYTES;
        if (!read_chunk_with_retry(file, offset + done, chunk, bounce))
            return HC_IO_ERROR;
#ifdef __sh__
        purge_sh2_cache_range((uintptr_t)bounce, chunk);
#endif
        copy_bounce_to_dest(dest + done, bounce, chunk);
        done += chunk;
    }
    return HC_OK;
}

static int valid_name(const char *name) {
    unsigned stem = 0, extension = 0;
    int dot = 0;

    if (!name) return 0;
    while (*name) {
        unsigned char ch = (unsigned char)*name++;
        if (ch == '.') {
            if (dot || !stem) return 0;
            dot = 1;
        } else {
            if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_')) return 0;
            if (dot ? ++extension > 3 : ++stem > 8) return 0;
        }
    }
    return stem && extension;
}

HcStatus hc_saturn_disc_open(HcSaturnDiscFile *file, const char *root_name) {
    int id, bytes;
    void *handle;

    if (!file || file->handle || !valid_name(root_name)) return HC_INVALID_ARGUMENT;
    id = __jo_fs_get_file_id(root_name);
    if (id < 0) return HC_MISSING_SOURCE;
    handle = __jo_fs_open(id);
    if (!handle) return HC_CAPACITY;
    bytes = __jo_fs_get_file_size(handle);
    if (bytes <= 0 || bytes > INT_MAX - (HC_DISC_SECTOR_BYTES - 1)) {
        __jo_fs_close(handle);
        return HC_INTEGRITY;
    }
    file->handle = handle;
    file->bytes = (uint32_t)bytes;
    return HC_OK;
}

static HcStatus validate_read(const HcSaturnDiscFile *file, uint32_t offset, uint32_t bytes,
                              const HcBuffer *buffer) {
    if (!file || !file->handle || !buffer || !buffer->data || !bytes ||
        offset % HC_DISC_SECTOR_BYTES || ((uintptr_t)buffer->data & 3u)) return HC_INVALID_ARGUMENT;
    if (offset > file->bytes || bytes > file->bytes - offset) return HC_INTEGRITY;
    if (bytes > buffer->capacity) return HC_CAPACITY;
    return HC_OK;
}

HcStatus hc_saturn_disc_read(void *context, uint32_t offset, uint32_t bytes, HcBuffer *buffer) {
    HcSaturnDiscFile *file = context;
    HcStatus status = validate_read(file, offset, bytes, buffer);
    uint32_t done = 0u;
    int use_bounce = 0;

    if (status != HC_OK) return status;

#if defined(__sh__)
    use_bounce = hc_saturn_disc_addr_needs_bounce((uintptr_t)buffer->data);
#elif defined(HC_DISC_TEST_FORCE_BOUNCE)
    use_bounce = 1;
#endif

    buffer->used = 0u;
    if (use_bounce) {
        status = read_bounced(file, offset, bytes, (uint8_t *)buffer->data);
        if (status != HC_OK) return status;
        buffer->used = bytes;
        return HC_OK;
    }
    while (done < bytes) {
        const uint32_t chunk = (bytes - done) < DISC_DIRECT_MAX_BYTES ? (bytes - done) : DISC_DIRECT_MAX_BYTES;
        uint8_t *dst = (uint8_t *)buffer->data + done;
        if (!read_chunk_with_retry(file, offset + done, chunk, dst))
            return HC_IO_ERROR;
#ifdef __sh__
        purge_sh2_cache_range((uintptr_t)dst, chunk);
#endif
        done += chunk;
    }
    buffer->used = bytes;
    return HC_OK;
}

HcStatus hc_saturn_disc_stream_read(void *context, uint32_t offset, uint32_t bytes, HcBuffer *buffer) {
    HcSaturnDiscStream *stream = context;
    uint32_t chunk_limit, done = 0;
    HcStatus status;

    if (!stream || !stream->service || !stream->sectors_per_service) return HC_INVALID_ARGUMENT;
    status = validate_read(stream->file, offset, bytes, buffer);
    if (status != HC_OK) return status;
    chunk_limit = (uint32_t)stream->sectors_per_service * HC_DISC_SECTOR_BYTES;
    buffer->used = 0;
    while (done < bytes) {
        uint32_t chunk = bytes - done < chunk_limit ? bytes - done : chunk_limit;
        HcBuffer part = {(uint8_t *)buffer->data + done, chunk, 0};
        status = hc_saturn_disc_read(stream->file, offset + done, chunk, &part);
        if (status != HC_OK) return status;
        done += chunk;
        status = stream->service(stream->service_context);
        if (status != HC_OK) return status;
    }
    buffer->used = bytes;
    return HC_OK;
}

void hc_saturn_disc_close(HcSaturnDiscFile *file) {
    if (!file || !file->handle) return;
    __jo_fs_close(file->handle);
    file->handle = NULL;
    file->bytes = 0;
}
