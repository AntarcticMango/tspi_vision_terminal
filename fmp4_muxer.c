#include "fmp4_muxer.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FMP4_TIMESCALE 90000U

typedef struct mp4_buffer {
    uint8_t *data;
    size_t size;
    size_t capacity;
    int failed;
} mp4_buffer_t;

typedef struct annexb_cursor {
    const uint8_t *data;
    const uint8_t *end;
    const uint8_t *next;
    int raw_pending;
} annexb_cursor_t;

static const uint8_t *find_start_code(const uint8_t *data,
                                      const uint8_t *end,
                                      size_t *start_code_size)
{
    const uint8_t *cursor = data;
    while (cursor + 3 <= end) {
        if (cursor[0] == 0 && cursor[1] == 0 && cursor[2] == 1) {
            *start_code_size = 3;
            return cursor;
        }
        if (cursor + 4 <= end && cursor[0] == 0 && cursor[1] == 0 &&
            cursor[2] == 0 && cursor[3] == 1) {
            *start_code_size = 4;
            return cursor;
        }
        cursor++;
    }
    return NULL;
}

static void annexb_cursor_init(annexb_cursor_t *cursor,
                               const void *data, size_t size)
{
    size_t start_code_size = 0;
    cursor->data = data;
    cursor->end = cursor->data + size;
    cursor->next = find_start_code(cursor->data, cursor->end,
                                   &start_code_size);
    cursor->raw_pending = cursor->next == NULL && size > 0;
}

static int annexb_cursor_next(annexb_cursor_t *cursor,
                              const uint8_t **nal, size_t *nal_size)
{
    const uint8_t *start;
    const uint8_t *end;
    size_t start_code_size = 0;
    size_t next_start_code_size = 0;

    if (cursor->raw_pending) {
        cursor->raw_pending = 0;
        *nal = cursor->data;
        *nal_size = (size_t)(cursor->end - cursor->data);
        return *nal_size > 0;
    }
    if (!cursor->next) return 0;

    start = cursor->next;
    (void)find_start_code(start, cursor->end, &start_code_size);
    *nal = start + start_code_size;
    cursor->next = find_start_code(*nal, cursor->end,
                                   &next_start_code_size);
    end = cursor->next ? cursor->next : cursor->end;
    while (end > *nal && end[-1] == 0) end--;
    *nal_size = (size_t)(end - *nal);
    return 1;
}

int fmp4_parameter_sets_update(fmp4_parameter_sets_t *sets,
                               const void *data, size_t size,
                               int *contains_idr)
{
    annexb_cursor_t cursor;
    const uint8_t *nal;
    size_t nal_size;

    if (!sets || !data || size == 0) return -1;
    if (contains_idr) *contains_idr = 0;
    annexb_cursor_init(&cursor, data, size);
    while (annexb_cursor_next(&cursor, &nal, &nal_size)) {
        uint8_t type;
        if (nal_size == 0) continue;
        type = nal[0] & 0x1f;
        if (type == 7 && nal_size <= sizeof(sets->sps)) {
            memcpy(sets->sps, nal, nal_size);
            sets->sps_size = nal_size;
        } else if (type == 8 && nal_size <= sizeof(sets->pps)) {
            memcpy(sets->pps, nal, nal_size);
            sets->pps_size = nal_size;
        } else if (type == 5 && contains_idr) {
            *contains_idr = 1;
        }
    }
    return 0;
}

int fmp4_parameter_sets_ready(const fmp4_parameter_sets_t *sets)
{
    return sets && sets->sps_size >= 4 && sets->pps_size > 0;
}

static void buffer_reserve(mp4_buffer_t *buffer, size_t extra)
{
    size_t required;
    size_t capacity;
    uint8_t *data;

    if (buffer->failed || extra > SIZE_MAX - buffer->size) {
        buffer->failed = 1;
        return;
    }
    required = buffer->size + extra;
    if (required <= buffer->capacity) return;
    capacity = buffer->capacity ? buffer->capacity : 1024;
    while (capacity < required) {
        if (capacity > SIZE_MAX / 2) {
            capacity = required;
            break;
        }
        capacity *= 2;
    }
    data = realloc(buffer->data, capacity);
    if (!data) {
        buffer->failed = 1;
        return;
    }
    buffer->data = data;
    buffer->capacity = capacity;
}

static void put_bytes(mp4_buffer_t *buffer, const void *data, size_t size)
{
    buffer_reserve(buffer, size);
    if (buffer->failed) return;
    memcpy(buffer->data + buffer->size, data, size);
    buffer->size += size;
}

static void put_u8(mp4_buffer_t *buffer, uint8_t value)
{
    put_bytes(buffer, &value, sizeof(value));
}

static void put_u16(mp4_buffer_t *buffer, uint16_t value)
{
    uint8_t bytes[2] = {(uint8_t)(value >> 8), (uint8_t)value};
    put_bytes(buffer, bytes, sizeof(bytes));
}

static void put_u24(mp4_buffer_t *buffer, uint32_t value)
{
    uint8_t bytes[3] = {
        (uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value
    };
    put_bytes(buffer, bytes, sizeof(bytes));
}

static void put_u32(mp4_buffer_t *buffer, uint32_t value)
{
    uint8_t bytes[4] = {
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8), (uint8_t)value
    };
    put_bytes(buffer, bytes, sizeof(bytes));
}

static void put_u64(mp4_buffer_t *buffer, uint64_t value)
{
    put_u32(buffer, (uint32_t)(value >> 32));
    put_u32(buffer, (uint32_t)value);
}

static size_t box_begin(mp4_buffer_t *buffer, const char type[4])
{
    size_t start = buffer->size;
    put_u32(buffer, 0);
    put_bytes(buffer, type, 4);
    return start;
}

static void patch_u32(mp4_buffer_t *buffer, size_t offset, uint32_t value)
{
    if (buffer->failed || offset + 4 > buffer->size) {
        buffer->failed = 1;
        return;
    }
    buffer->data[offset] = (uint8_t)(value >> 24);
    buffer->data[offset + 1] = (uint8_t)(value >> 16);
    buffer->data[offset + 2] = (uint8_t)(value >> 8);
    buffer->data[offset + 3] = (uint8_t)value;
}

static void box_end(mp4_buffer_t *buffer, size_t start)
{
    size_t size = buffer->size - start;
    if (size > UINT32_MAX) {
        buffer->failed = 1;
        return;
    }
    patch_u32(buffer, start, (uint32_t)size);
}

static void put_matrix(mp4_buffer_t *buffer)
{
    put_u32(buffer, 0x00010000);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0x00010000);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0x40000000);
}

static void write_ftyp(mp4_buffer_t *buffer)
{
    size_t box = box_begin(buffer, "ftyp");
    put_bytes(buffer, "isom", 4);
    put_u32(buffer, 0x00000200);
    put_bytes(buffer, "isom", 4);
    put_bytes(buffer, "iso6", 4);
    put_bytes(buffer, "mp41", 4);
    put_bytes(buffer, "avc1", 4);
    box_end(buffer, box);
}

static void write_mvhd(mp4_buffer_t *buffer)
{
    size_t box = box_begin(buffer, "mvhd");
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, FMP4_TIMESCALE);
    put_u32(buffer, 0);
    put_u32(buffer, 0x00010000);
    put_u16(buffer, 0x0100);
    put_u16(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_matrix(buffer);
    for (int i = 0; i < 6; i++) put_u32(buffer, 0);
    put_u32(buffer, 2);
    box_end(buffer, box);
}

static void write_tkhd(mp4_buffer_t *buffer, int width, int height)
{
    size_t box = box_begin(buffer, "tkhd");
    put_u8(buffer, 0);
    put_u24(buffer, 7);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 1);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u16(buffer, 0);
    put_u16(buffer, 0);
    put_u16(buffer, 0);
    put_u16(buffer, 0);
    put_matrix(buffer);
    put_u32(buffer, (uint32_t)width << 16);
    put_u32(buffer, (uint32_t)height << 16);
    box_end(buffer, box);
}

static void write_mdhd(mp4_buffer_t *buffer)
{
    size_t box = box_begin(buffer, "mdhd");
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, FMP4_TIMESCALE);
    put_u32(buffer, 0);
    put_u16(buffer, 0x55c4); /* und */
    put_u16(buffer, 0);
    box_end(buffer, box);
}

static void write_hdlr(mp4_buffer_t *buffer)
{
    static const char name[] = "VideoHandler";
    size_t box = box_begin(buffer, "hdlr");
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_bytes(buffer, "vide", 4);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_bytes(buffer, name, sizeof(name));
    box_end(buffer, box);
}

static void write_avcc(mp4_buffer_t *buffer,
                       const fmp4_parameter_sets_t *sets)
{
    uint8_t profile = sets->sps[1];
    size_t box = box_begin(buffer, "avcC");
    put_u8(buffer, 1);
    put_u8(buffer, profile);
    put_u8(buffer, sets->sps[2]);
    put_u8(buffer, sets->sps[3]);
    put_u8(buffer, 0xff);
    put_u8(buffer, 0xe1);
    put_u16(buffer, (uint16_t)sets->sps_size);
    put_bytes(buffer, sets->sps, sets->sps_size);
    put_u8(buffer, 1);
    put_u16(buffer, (uint16_t)sets->pps_size);
    put_bytes(buffer, sets->pps, sets->pps_size);
    if (profile == 100 || profile == 110 || profile == 122 ||
        profile == 144) {
        put_u8(buffer, 0xfd); /* 4:2:0 */
        put_u8(buffer, 0xf8); /* 8-bit luma */
        put_u8(buffer, 0xf8); /* 8-bit chroma */
        put_u8(buffer, 0);    /* no SPS extension */
    }
    box_end(buffer, box);
}

static void write_stsd(mp4_buffer_t *buffer, int width, int height,
                       const fmp4_parameter_sets_t *sets)
{
    uint8_t reserved[32] = {0};
    static const char compressor[] = "RK3566 H264";
    size_t stsd = box_begin(buffer, "stsd");
    size_t avc1;

    put_u32(buffer, 0);
    put_u32(buffer, 1);
    avc1 = box_begin(buffer, "avc1");
    put_bytes(buffer, reserved, 6);
    put_u16(buffer, 1);
    put_u16(buffer, 0);
    put_u16(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u32(buffer, 0);
    put_u16(buffer, (uint16_t)width);
    put_u16(buffer, (uint16_t)height);
    put_u32(buffer, 0x00480000);
    put_u32(buffer, 0x00480000);
    put_u32(buffer, 0);
    put_u16(buffer, 1);
    memset(reserved, 0, sizeof(reserved));
    reserved[0] = (uint8_t)(sizeof(compressor) - 1);
    memcpy(reserved + 1, compressor, sizeof(compressor) - 1);
    put_bytes(buffer, reserved, sizeof(reserved));
    put_u16(buffer, 0x0018);
    put_u16(buffer, 0xffff);
    write_avcc(buffer, sets);
    box_end(buffer, avc1);
    box_end(buffer, stsd);
}

static void write_empty_table(mp4_buffer_t *buffer, const char type[4],
                              int stsz)
{
    size_t box = box_begin(buffer, type);
    put_u32(buffer, 0);
    if (stsz) put_u32(buffer, 0);
    put_u32(buffer, 0);
    box_end(buffer, box);
}

static void write_minf(mp4_buffer_t *buffer, int width, int height,
                       const fmp4_parameter_sets_t *sets)
{
    size_t minf = box_begin(buffer, "minf");
    size_t vmhd = box_begin(buffer, "vmhd");
    size_t dinf;
    size_t dref;
    size_t url;
    size_t stbl;

    put_u8(buffer, 0);
    put_u24(buffer, 1);
    put_u16(buffer, 0);
    put_u16(buffer, 0);
    put_u16(buffer, 0);
    put_u16(buffer, 0);
    box_end(buffer, vmhd);

    dinf = box_begin(buffer, "dinf");
    dref = box_begin(buffer, "dref");
    put_u32(buffer, 0);
    put_u32(buffer, 1);
    url = box_begin(buffer, "url ");
    put_u8(buffer, 0);
    put_u24(buffer, 1);
    box_end(buffer, url);
    box_end(buffer, dref);
    box_end(buffer, dinf);

    stbl = box_begin(buffer, "stbl");
    write_stsd(buffer, width, height, sets);
    write_empty_table(buffer, "stts", 0);
    write_empty_table(buffer, "stsc", 0);
    write_empty_table(buffer, "stsz", 1);
    write_empty_table(buffer, "stco", 0);
    box_end(buffer, stbl);
    box_end(buffer, minf);
}

static void write_moov(mp4_buffer_t *buffer, int width, int height,
                       uint32_t default_duration,
                       const fmp4_parameter_sets_t *sets)
{
    size_t moov = box_begin(buffer, "moov");
    size_t trak;
    size_t mdia;
    size_t mvex;
    size_t trex;

    write_mvhd(buffer);
    trak = box_begin(buffer, "trak");
    write_tkhd(buffer, width, height);
    mdia = box_begin(buffer, "mdia");
    write_mdhd(buffer);
    write_hdlr(buffer);
    write_minf(buffer, width, height, sets);
    box_end(buffer, mdia);
    box_end(buffer, trak);

    mvex = box_begin(buffer, "mvex");
    trex = box_begin(buffer, "trex");
    put_u32(buffer, 0);
    put_u32(buffer, 1);
    put_u32(buffer, 1);
    put_u32(buffer, default_duration);
    put_u32(buffer, 0);
    put_u32(buffer, 0x01010000);
    box_end(buffer, trex);
    box_end(buffer, mvex);
    box_end(buffer, moov);
}

int fmp4_muxer_open(fmp4_muxer_t *muxer, const char *path,
                    int width, int height, int fps,
                    const fmp4_parameter_sets_t *sets)
{
    mp4_buffer_t buffer = {0};
    int fd;

    if (!muxer || !path || width <= 0 || width > 65535 || height <= 0 ||
        height > 65535 || fps <= 0 || !fmp4_parameter_sets_ready(sets)) {
        return -1;
    }
    memset(muxer, 0, sizeof(*muxer));
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    muxer->file = fdopen(fd, "wb");
    if (!muxer->file) {
        close(fd);
        unlink(path);
        return -1;
    }
    muxer->fps = fps;
    muxer->sample_duration = FMP4_TIMESCALE / (uint32_t)fps;
    if (muxer->sample_duration == 0) muxer->sample_duration = 1;
    muxer->fragment_sequence = 1;

    write_ftyp(&buffer);
    write_moov(&buffer, width, height, muxer->sample_duration, sets);
    if (buffer.failed || fwrite(buffer.data, 1, buffer.size, muxer->file) !=
                             buffer.size || fflush(muxer->file) != 0) {
        free(buffer.data);
        fclose(muxer->file);
        memset(muxer, 0, sizeof(*muxer));
        return -1;
    }
    muxer->bytes_written = buffer.size;
    free(buffer.data);
    return 0;
}

static int annexb_to_avcc_sample(const void *data, size_t size,
                                 uint8_t **sample, size_t *sample_size)
{
    annexb_cursor_t cursor;
    mp4_buffer_t buffer = {0};
    const uint8_t *nal;
    size_t nal_size;

    annexb_cursor_init(&cursor, data, size);
    while (annexb_cursor_next(&cursor, &nal, &nal_size)) {
        uint8_t type;
        if (nal_size == 0 || nal_size > UINT32_MAX) continue;
        type = nal[0] & 0x1f;
        if (type == 7 || type == 8 || type == 9) continue;
        put_u32(&buffer, (uint32_t)nal_size);
        put_bytes(&buffer, nal, nal_size);
    }
    if (buffer.failed || buffer.size == 0) {
        free(buffer.data);
        return buffer.failed ? -1 : 1;
    }
    *sample = buffer.data;
    *sample_size = buffer.size;
    return 0;
}

int fmp4_muxer_write_annexb_sample(fmp4_muxer_t *muxer,
                                   const void *data, size_t size,
                                   int keyframe)
{
    mp4_buffer_t moof = {0};
    uint8_t *sample = NULL;
    size_t sample_size = 0;
    size_t moof_box;
    size_t traf;
    size_t box;
    size_t data_offset_position;
    uint8_t mdat_header[8];
    uint32_t mdat_size;
    int conversion_result;

    if (!muxer || !muxer->file || !data || size == 0) return -1;
    conversion_result = annexb_to_avcc_sample(data, size, &sample,
                                              &sample_size);
    if (conversion_result != 0 || sample_size > UINT32_MAX - 8) {
        free(sample);
        return conversion_result != 0 ? conversion_result : -1;
    }

    moof_box = box_begin(&moof, "moof");
    box = box_begin(&moof, "mfhd");
    put_u32(&moof, 0);
    put_u32(&moof, muxer->fragment_sequence);
    box_end(&moof, box);
    traf = box_begin(&moof, "traf");
    box = box_begin(&moof, "tfhd");
    put_u8(&moof, 0);
    put_u24(&moof, 0x020000);
    put_u32(&moof, 1);
    box_end(&moof, box);
    box = box_begin(&moof, "tfdt");
    put_u8(&moof, 1);
    put_u24(&moof, 0);
    put_u64(&moof, muxer->decode_time);
    box_end(&moof, box);
    box = box_begin(&moof, "trun");
    put_u8(&moof, 0);
    put_u24(&moof, 0x000701);
    put_u32(&moof, 1);
    data_offset_position = moof.size;
    put_u32(&moof, 0);
    put_u32(&moof, muxer->sample_duration);
    put_u32(&moof, (uint32_t)sample_size);
    put_u32(&moof, keyframe ? 0x02000000 : 0x01010000);
    box_end(&moof, box);
    box_end(&moof, traf);
    box_end(&moof, moof_box);
    patch_u32(&moof, data_offset_position, (uint32_t)moof.size + 8);
    if (moof.failed) {
        free(moof.data);
        free(sample);
        return -1;
    }

    mdat_size = (uint32_t)sample_size + 8;
    mdat_header[0] = (uint8_t)(mdat_size >> 24);
    mdat_header[1] = (uint8_t)(mdat_size >> 16);
    mdat_header[2] = (uint8_t)(mdat_size >> 8);
    mdat_header[3] = (uint8_t)mdat_size;
    memcpy(mdat_header + 4, "mdat", 4);
    if (fwrite(moof.data, 1, moof.size, muxer->file) != moof.size ||
        fwrite(mdat_header, 1, sizeof(mdat_header), muxer->file) !=
            sizeof(mdat_header) ||
        fwrite(sample, 1, sample_size, muxer->file) != sample_size) {
        free(moof.data);
        free(sample);
        return -1;
    }
    muxer->bytes_written += moof.size + sizeof(mdat_header) + sample_size;
    muxer->fragment_sequence++;
    muxer->decode_time += muxer->sample_duration;
    free(moof.data);
    free(sample);
    return 0;
}

int fmp4_muxer_flush(fmp4_muxer_t *muxer)
{
    int fd;
    if (!muxer || !muxer->file) return -1;
    if (fflush(muxer->file) != 0) return -1;
    fd = fileno(muxer->file);
    if (fdatasync(fd) != 0 && errno != EINVAL) return -1;
    return 0;
}

int fmp4_muxer_close(fmp4_muxer_t *muxer)
{
    int result = 0;
    int fd;
    if (!muxer || !muxer->file) return 0;
    fd = fileno(muxer->file);
    if (fflush(muxer->file) != 0) result = -1;
    if (result == 0 && fsync(fd) != 0 && errno != EINVAL) result = -1;
    if (fclose(muxer->file) != 0) result = -1;
    muxer->file = NULL;
    return result;
}
