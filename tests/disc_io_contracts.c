#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "disc_io.h"

/* Mock Jo Engine FS backend for host contract tests. */
enum { MOCK_FILE_BYTES = 100003 };

static uint8_t mock_disc_data[MOCK_FILE_BYTES];
static int mock_open_count;
static int mock_open_limit = 3;
static int mock_seek_sector;
static int mock_fail_reads_remaining;
static int mock_read_calls;
static int mock_max_chunk_seen;
static void *mock_forbidden_dest;
static size_t mock_forbidden_len;

typedef struct {
    int used;
    int size;
    int position;
} MockHandle;

static MockHandle mock_handles[4];

int __jo_fs_get_file_id(const char *filename) {
    if (!filename) return -1;
    if (strcmp(filename, "MAP00.HCM") == 0) return 0;
    if (strcmp(filename, "BADSIZE.BIN") == 0) return 1;
    return -1;
}

void *__jo_fs_open(int file_id) {
    if (file_id < 0 || file_id > 1 || mock_open_count >= mock_open_limit) return NULL;
    for (int i = 0; i < 4; ++i) {
        if (!mock_handles[i].used) {
            mock_handles[i].used = 1;
            mock_handles[i].size = (file_id == 0) ? MOCK_FILE_BYTES : 0;
            mock_handles[i].position = 0;
            ++mock_open_count;
            return &mock_handles[i];
        }
    }
    return NULL;
}

void __jo_fs_close(void *handle) {
    MockHandle *h = handle;
    if (h && h->used) {
        h->used = 0;
        --mock_open_count;
    }
}

int __jo_fs_get_file_size(void *handle) {
    MockHandle *h = handle;
    return h ? h->size : -1;
}

bool __jo_fs_seek_sector(void *handle, int sector) {
    MockHandle *h = handle;
    int max_sectors;
    if (!h || !h->used || sector < 0) return false;
    max_sectors = (h->size + HC_DISC_SECTOR_BYTES - 1) / HC_DISC_SECTOR_BYTES;
    if (sector > max_sectors) return false;
    h->position = sector;
    mock_seek_sector = sector;
    return true;
}

int __jo_fs_read_sectors(void *handle, int sector_count, void *buf, int buf_size) {
    MockHandle *h = handle;
    size_t offset, avail, to_copy;
    ++mock_read_calls;
    if (mock_fail_reads_remaining > 0) {
        --mock_fail_reads_remaining;
        return -1;
    }
    if (!h || !h->used || sector_count <= 0 || !buf || buf_size <= 0) return -1;
    if (mock_forbidden_dest) {
        uintptr_t p = (uintptr_t)buf;
        uintptr_t lo = (uintptr_t)mock_forbidden_dest;
        uintptr_t hi = lo + mock_forbidden_len;
        /* In bounced mode, DMA/FS must never write directly to caller's A-Bus destination. */
        assert(p < lo || p >= hi);
    }
    if (buf_size > mock_max_chunk_seen) mock_max_chunk_seen = buf_size;
    offset = (size_t)h->position * HC_DISC_SECTOR_BYTES;
    if (offset >= (size_t)h->size) return 0;
    avail = (size_t)h->size - offset;
    to_copy = (size_t)sector_count * HC_DISC_SECTOR_BYTES;
    if (to_copy > avail) to_copy = avail;
    if (to_copy > (size_t)buf_size) to_copy = (size_t)buf_size;
    memcpy(buf, mock_disc_data + offset, to_copy);
    h->position += sector_count;
    return (int)to_copy;
}

static unsigned stream_service_calls;
static HcStatus stream_service_ok(void *ctx) {
    (void)ctx;
    ++stream_service_calls;
    return HC_OK;
}

static HcStatus stream_service_abort(void *ctx) {
    unsigned *limit = ctx;
    ++stream_service_calls;
    return stream_service_calls >= *limit ? HC_NOT_READY : HC_OK;
}

static void test_addr_classification(void) {
    /* A-Bus Cart RAM (cached & uncached), CS1, CS2/B-Bus must bounce through WRAM. */
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x22400000)) != 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x227FFFFC)) != 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x02400000)) != 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x027FFFFC)) != 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x24FFFFFF)) != 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x25818000)) != 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x25A00000)) != 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x25C00000)) != 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x25E00000)) != 0);
    /* Low WRAM & High WRAM (cached & uncached) are safe direct DMA targets. */
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x00200000)) == 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x002FFFFC)) == 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x20200000)) == 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x06000000)) == 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x060FFFFC)) == 0);
    assert(hc_saturn_disc_addr_needs_bounce(UINT32_C(0x26000000)) == 0);
}

int main(void) {
    HcSaturnDiscFile file = {0};
    static uint32_t dest_words[(MOCK_FILE_BYTES + 15) / 4];
    uint8_t *dest = (uint8_t *)dest_words;

    for (size_t i = 0; i < sizeof(mock_disc_data); ++i)
        mock_disc_data[i] = (uint8_t)((i * 73u + (i >> 8) * 19u + 0x5Au) & 0xFFu);

    test_addr_classification();

    /* Validation of names and sizes. */
    assert(hc_saturn_disc_open(&file, "bad.bin") == HC_INVALID_ARGUMENT);
    assert(hc_saturn_disc_open(&file, "NOEXT") == HC_INVALID_ARGUMENT);
    assert(hc_saturn_disc_open(&file, "MISSING.BIN") == HC_MISSING_SOURCE);
    assert(hc_saturn_disc_open(&file, "BADSIZE.BIN") == HC_INTEGRITY);
    assert(mock_open_count == 0);

    assert(hc_saturn_disc_open(&file, "MAP00.HCM") == HC_OK);
    assert(file.bytes == MOCK_FILE_BYTES);

    /* Read full file (non-sector-aligned, non-4-byte-aligned size) and verify chunking & data. */
    memset(dest, 0xCC, sizeof(dest_words));
    mock_read_calls = 0;
    mock_max_chunk_seen = 0;
#ifdef HC_DISC_TEST_FORCE_BOUNCE
    mock_forbidden_dest = dest;
    mock_forbidden_len = sizeof(dest_words);
#endif
    HcBuffer buf = {dest, sizeof(dest_words), 0};
    assert(hc_saturn_disc_read(&file, 0u, MOCK_FILE_BYTES, &buf) == HC_OK);
    assert(buf.used == MOCK_FILE_BYTES);
    assert(memcmp(dest, mock_disc_data, MOCK_FILE_BYTES) == 0);
#ifdef HC_DISC_TEST_FORCE_BOUNCE
    assert(mock_max_chunk_seen <= HC_DISC_SECTOR_BYTES);
#else
    assert(mock_max_chunk_seen <= 16 * HC_DISC_SECTOR_BYTES);
    assert(mock_read_calls >= 4);
#endif

    /* Small unaligned tail size (5 bytes at sector offset 4096). */
    memset(dest, 0xEE, 64);
    buf = (HcBuffer){dest, 64, 0};
    assert(hc_saturn_disc_read(&file, 4096u, 5u, &buf) == HC_OK);
    assert(buf.used == 5u);
    assert(memcmp(dest, mock_disc_data + 4096u, 5u) == 0);
    assert(dest[5] == 0xEE);

    /* Transient error recovery: fail 2 reads, succeed on 3rd attempt. */
    memset(dest, 0, 4096);
    mock_fail_reads_remaining = 2;
    buf = (HcBuffer){dest, 4096, 0};
    assert(hc_saturn_disc_read(&file, 2048u, 4096u, &buf) == HC_OK);
    assert(buf.used == 4096u);
    assert(memcmp(dest, mock_disc_data + 2048u, 4096u) == 0);

    /* Persistent error fails cleanly with used == 0. */
    mock_fail_reads_remaining = 5;
    buf = (HcBuffer){dest, 4096, 123};
    assert(hc_saturn_disc_read(&file, 2048u, 4096u, &buf) == HC_IO_ERROR);
    assert(buf.used == 0u);
    mock_fail_reads_remaining = 0;

    /* Streamed read services callback between chunks and honors abort. */
    stream_service_calls = 0;
    HcSaturnDiscStream stream = {&file, stream_service_ok, NULL, 2};
    buf = (HcBuffer){dest, 10000, 0};
    assert(hc_saturn_disc_stream_read(&stream, 2048u, 9000u, &buf) == HC_OK);
    assert(buf.used == 9000u);
    assert(stream_service_calls == 3u);
    assert(memcmp(dest, mock_disc_data + 2048u, 9000u) == 0);

    unsigned abort_at = 2u;
    stream_service_calls = 0;
    stream.service = stream_service_abort;
    stream.service_context = &abort_at;
    assert(hc_saturn_disc_stream_read(&stream, 2048u, 9000u, &buf) == HC_NOT_READY);
    assert(buf.used == 0u);

    /* Reject unaligned offset, unaligned dest, out-of-bounds offset. */
    buf = (HcBuffer){dest, 4096, 0};
    assert(hc_saturn_disc_read(&file, 100u, 2048u, &buf) == HC_INVALID_ARGUMENT);
    buf = (HcBuffer){dest + 1, 4096, 0};
    assert(hc_saturn_disc_read(&file, 0u, 2048u, &buf) == HC_INVALID_ARGUMENT);
    buf = (HcBuffer){dest, MOCK_FILE_BYTES + 4096, 0};
    assert(hc_saturn_disc_read(&file, 0u, MOCK_FILE_BYTES + 1u, &buf) == HC_INTEGRITY);

    hc_saturn_disc_close(&file);
    assert(mock_open_count == 0);
#ifdef HC_DISC_TEST_FORCE_BOUNCE
    puts("disc_io_contracts (BOUNCED A-BUS MODE): PASS");
#else
    puts("disc_io_contracts (DIRECT WRAM MODE): PASS");
#endif
    return 0;
}
