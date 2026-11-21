#include "disc_io.h"
#include <jo/jo.h>
#include <limits.h>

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
    uint32_t sector_count;
    int received;

    if (status != HC_OK) return status;

    sector_count = (bytes + HC_DISC_SECTOR_BYTES - 1) / HC_DISC_SECTOR_BYTES;
    buffer->used = 0;
    if (!__jo_fs_seek_sector(file->handle, (int)(offset / HC_DISC_SECTOR_BYTES))) return HC_IO_ERROR;
    received = __jo_fs_read_sectors(file->handle, (int)sector_count, buffer->data, (int)bytes);
    if (received != (int)bytes) return HC_IO_ERROR;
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
