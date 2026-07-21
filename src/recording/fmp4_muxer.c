#include "recording/fmp4_muxer.h"
#include "common/utils.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static void annexb_cursor_init(annexb_cursor_t *cursor,
                               const void *data, size_t size)
{
    int start_code_size = 0;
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
    int start_code_size = 0;
    int next_start_code_size = 0;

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
    put_bytes(buffer, &value, 1);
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
    put_u32(buffer, 0); put_u32(buffer, 0); put_u32(buffer, 0);
    put_u32(buffer, 0x00010000);
    put_u32(buffer, 0); put_u32(buffer, 0); put_u32(buffer, 0);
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
    put_bytes(buffer, "mp42", 4);
    put_bytes(buffer, "avc1", 4);
    box_end(buffer, box);
}

static void write_mvhd(mp4_buffer_t *buffer, int audio_enabled)
{
    size_t box = box_begin(buffer, "mvhd");
    put_u32(buffer, 0);
    put_u32(buffer, 0); put_u32(buffer, 0);
    put_u32(buffer, FMP4_VIDEO_TIMESCALE);
    put_u32(buffer, 0);
    put_u32(buffer, 0x00010000);
    put_u16(buffer, 0x0100); put_u16(buffer, 0);
    put_u32(buffer, 0); put_u32(buffer, 0);
    put_matrix(buffer);
    for (int i = 0; i < 6; i++) put_u32(buffer, 0);
    put_u32(buffer, audio_enabled ? 3 : 2);
    box_end(buffer, box);
}

static void write_tkhd(mp4_buffer_t *buffer, uint32_t track_id,
                       int width, int height, int audio)
{
    size_t box = box_begin(buffer, "tkhd");
    put_u8(buffer, 0); put_u24(buffer, 7);
    put_u32(buffer, 0); put_u32(buffer, 0);
    put_u32(buffer, track_id);
    put_u32(buffer, 0); put_u32(buffer, 0);
    put_u32(buffer, 0); put_u32(buffer, 0);
    put_u16(buffer, 0); put_u16(buffer, 0);
    put_u16(buffer, audio ? 0x0100 : 0); put_u16(buffer, 0);
    put_matrix(buffer);
    put_u32(buffer, (uint32_t)width << 16);
    put_u32(buffer, (uint32_t)height << 16);
    box_end(buffer, box);
}

static void write_mdhd(mp4_buffer_t *buffer, uint32_t timescale)
{
    size_t box = box_begin(buffer, "mdhd");
    put_u32(buffer, 0);
    put_u32(buffer, 0); put_u32(buffer, 0);
    put_u32(buffer, timescale);
    put_u32(buffer, 0);
    put_u16(buffer, 0x55c4); /* und */
    put_u16(buffer, 0);
    box_end(buffer, box);
}

static void write_hdlr(mp4_buffer_t *buffer, const char type[4],
                       const char *name)
{
    size_t box = box_begin(buffer, "hdlr");
    put_u32(buffer, 0); put_u32(buffer, 0);
    put_bytes(buffer, type, 4);
    put_u32(buffer, 0); put_u32(buffer, 0); put_u32(buffer, 0);
    put_bytes(buffer, name, strlen(name) + 1);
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
        put_u8(buffer, 0xfd);
        put_u8(buffer, 0xf8);
        put_u8(buffer, 0xf8);
        put_u8(buffer, 0);
    }
    box_end(buffer, box);
}

static void write_video_stsd(mp4_buffer_t *buffer, int width, int height,
                             const fmp4_parameter_sets_t *sets)
{
    uint8_t reserved[32] = {0};
    static const char compressor[] = "RK3566 H264";
    size_t stsd = box_begin(buffer, "stsd");
    size_t avc1;
    put_u32(buffer, 0); put_u32(buffer, 1);
    avc1 = box_begin(buffer, "avc1");
    put_bytes(buffer, reserved, 6); put_u16(buffer, 1);
    put_u16(buffer, 0); put_u16(buffer, 0);
    put_u32(buffer, 0); put_u32(buffer, 0); put_u32(buffer, 0);
    put_u16(buffer, (uint16_t)width); put_u16(buffer, (uint16_t)height);
    put_u32(buffer, 0x00480000); put_u32(buffer, 0x00480000);
    put_u32(buffer, 0); put_u16(buffer, 1);
    memset(reserved, 0, sizeof(reserved));
    reserved[0] = (uint8_t)(sizeof(compressor) - 1);
    memcpy(reserved + 1, compressor, sizeof(compressor) - 1);
    put_bytes(buffer, reserved, sizeof(reserved));
    put_u16(buffer, 0x0018); put_u16(buffer, 0xffff);
    write_avcc(buffer, sets);
    box_end(buffer, avc1);
    box_end(buffer, stsd);
}

static void put_descriptor(mp4_buffer_t *buffer, uint8_t tag,
                           const void *payload, size_t payload_size)
{
    uint8_t encoded[4];
    int count = 1;
    size_t value = payload_size;
    if (payload_size > 0x0fffffffU) {
        buffer->failed = 1;
        return;
    }
    while ((value >>= 7) != 0) count++;
    put_u8(buffer, tag);
    for (int i = count - 1; i >= 0; i--) {
        encoded[count - 1 - i] =
            (uint8_t)(((payload_size >> (i * 7)) & 0x7fU) |
                      (i ? 0x80U : 0U));
    }
    put_bytes(buffer, encoded, (size_t)count);
    put_bytes(buffer, payload, payload_size);
}

static void write_esds(mp4_buffer_t *buffer,
                       const fmp4_audio_config_t *audio)
{
    mp4_buffer_t decoder_body = {0};
    mp4_buffer_t decoder_descriptor = {0};
    mp4_buffer_t es_body = {0};
    mp4_buffer_t es_descriptor = {0};
    mp4_buffer_t sl_body = {0};
    size_t box;

    put_u8(&decoder_body, 0x40); /* MPEG-4 Audio */
    put_u8(&decoder_body, 0x15); /* audio stream, upstream=0 */
    put_u24(&decoder_body, 0);
    put_u32(&decoder_body, (uint32_t)audio->bitrate);
    put_u32(&decoder_body, (uint32_t)audio->bitrate);
    put_descriptor(&decoder_body, 0x05, audio->decoder_config,
                   audio->decoder_config_size);
    put_descriptor(&decoder_descriptor, 0x04, decoder_body.data,
                   decoder_body.size);

    put_u16(&es_body, 2); /* ES_ID */
    put_u8(&es_body, 0);
    put_bytes(&es_body, decoder_descriptor.data, decoder_descriptor.size);
    put_u8(&sl_body, 2);
    put_descriptor(&es_body, 0x06, sl_body.data, sl_body.size);
    put_descriptor(&es_descriptor, 0x03, es_body.data, es_body.size);

    box = box_begin(buffer, "esds");
    put_u32(buffer, 0);
    put_bytes(buffer, es_descriptor.data, es_descriptor.size);
    box_end(buffer, box);
    if (decoder_body.failed || decoder_descriptor.failed || es_body.failed ||
        es_descriptor.failed || sl_body.failed) buffer->failed = 1;
    free(decoder_body.data);
    free(decoder_descriptor.data);
    free(es_body.data);
    free(es_descriptor.data);
    free(sl_body.data);
}

static void write_audio_stsd(mp4_buffer_t *buffer,
                             const fmp4_audio_config_t *audio)
{
    uint8_t reserved[6] = {0};
    size_t stsd = box_begin(buffer, "stsd");
    size_t mp4a;
    put_u32(buffer, 0); put_u32(buffer, 1);
    mp4a = box_begin(buffer, "mp4a");
    put_bytes(buffer, reserved, sizeof(reserved));
    put_u16(buffer, 1);
    put_u16(buffer, 0); put_u16(buffer, 0); put_u32(buffer, 0);
    put_u16(buffer, (uint16_t)audio->channels);
    put_u16(buffer, 16);
    put_u16(buffer, 0); put_u16(buffer, 0);
    put_u32(buffer, (uint32_t)audio->sample_rate << 16);
    write_esds(buffer, audio);
    box_end(buffer, mp4a);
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

static void write_dinf(mp4_buffer_t *buffer)
{
    size_t dinf = box_begin(buffer, "dinf");
    size_t dref = box_begin(buffer, "dref");
    size_t url;
    put_u32(buffer, 0); put_u32(buffer, 1);
    url = box_begin(buffer, "url ");
    put_u8(buffer, 0); put_u24(buffer, 1);
    box_end(buffer, url);
    box_end(buffer, dref);
    box_end(buffer, dinf);
}

static void write_video_minf(mp4_buffer_t *buffer, int width, int height,
                             const fmp4_parameter_sets_t *sets)
{
    size_t minf = box_begin(buffer, "minf");
    size_t vmhd = box_begin(buffer, "vmhd");
    size_t stbl;
    put_u8(buffer, 0); put_u24(buffer, 1);
    put_u16(buffer, 0); put_u16(buffer, 0);
    put_u16(buffer, 0); put_u16(buffer, 0);
    box_end(buffer, vmhd);
    write_dinf(buffer);
    stbl = box_begin(buffer, "stbl");
    write_video_stsd(buffer, width, height, sets);
    write_empty_table(buffer, "stts", 0);
    write_empty_table(buffer, "stsc", 0);
    write_empty_table(buffer, "stsz", 1);
    write_empty_table(buffer, "stco", 0);
    box_end(buffer, stbl);
    box_end(buffer, minf);
}

static void write_audio_minf(mp4_buffer_t *buffer,
                             const fmp4_audio_config_t *audio)
{
    size_t minf = box_begin(buffer, "minf");
    size_t smhd = box_begin(buffer, "smhd");
    size_t stbl;
    put_u32(buffer, 0); put_u16(buffer, 0); put_u16(buffer, 0);
    box_end(buffer, smhd);
    write_dinf(buffer);
    stbl = box_begin(buffer, "stbl");
    write_audio_stsd(buffer, audio);
    write_empty_table(buffer, "stts", 0);
    write_empty_table(buffer, "stsc", 0);
    write_empty_table(buffer, "stsz", 1);
    write_empty_table(buffer, "stco", 0);
    box_end(buffer, stbl);
    box_end(buffer, minf);
}

static void write_trex(mp4_buffer_t *buffer, uint32_t track_id,
                       uint32_t default_duration, uint32_t default_flags)
{
    size_t trex = box_begin(buffer, "trex");
    put_u32(buffer, 0);
    put_u32(buffer, track_id);
    put_u32(buffer, 1);
    put_u32(buffer, default_duration);
    put_u32(buffer, 0);
    put_u32(buffer, default_flags);
    box_end(buffer, trex);
}

static void write_moov(mp4_buffer_t *buffer,
                       const fmp4_muxer_config_t *config,
                       uint32_t video_duration)
{
    const fmp4_audio_config_t *audio = config->audio;
    int audio_enabled = audio && audio->enabled;
    size_t moov = box_begin(buffer, "moov");
    size_t trak;
    size_t mdia;
    size_t mvex;

    write_mvhd(buffer, audio_enabled);
    trak = box_begin(buffer, "trak");
    write_tkhd(buffer, 1, config->width, config->height, 0);
    mdia = box_begin(buffer, "mdia");
    write_mdhd(buffer, FMP4_VIDEO_TIMESCALE);
    write_hdlr(buffer, "vide", "VideoHandler");
    write_video_minf(buffer, config->width, config->height,
                     config->parameter_sets);
    box_end(buffer, mdia);
    box_end(buffer, trak);

    if (audio_enabled) {
        trak = box_begin(buffer, "trak");
        write_tkhd(buffer, 2, 0, 0, 1);
        mdia = box_begin(buffer, "mdia");
        write_mdhd(buffer, (uint32_t)audio->sample_rate);
        write_hdlr(buffer, "soun", "SoundHandler");
        write_audio_minf(buffer, audio);
        box_end(buffer, mdia);
        box_end(buffer, trak);
    }

    mvex = box_begin(buffer, "mvex");
    write_trex(buffer, 1, video_duration, 0x01010000);
    if (audio_enabled) write_trex(buffer, 2, audio->frame_length, 0);
    box_end(buffer, mvex);
    box_end(buffer, moov);
}

static int audio_config_valid(const fmp4_audio_config_t *audio)
{
    if (!audio || !audio->enabled) return 1;
    return audio->sample_rate >= 8000 && audio->sample_rate <= 65535 &&
           audio->channels >= 1 && audio->channels <= 2 &&
           audio->bitrate > 0 && audio->frame_length > 0 &&
           audio->decoder_config_size > 0 &&
           audio->decoder_config_size <= sizeof(audio->decoder_config);
}

int fmp4_muxer_open_av(fmp4_muxer_t *muxer, const char *path,
                       const fmp4_muxer_config_t *config)
{
    mp4_buffer_t buffer = {0};
    uint32_t video_duration;
    int fd;

    if (!muxer || !path || !config || config->width <= 0 ||
        config->width > 65535 || config->height <= 0 ||
        config->height > 65535 || config->fps <= 0 ||
        !fmp4_parameter_sets_ready(config->parameter_sets) ||
        !audio_config_valid(config->audio)) return -1;
    memset(muxer, 0, sizeof(*muxer));
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    muxer->file = fdopen(fd, "wb");
    if (!muxer->file) {
        close(fd);
        unlink(path);
        return -1;
    }
    muxer->fps = config->fps;
    video_duration = FMP4_VIDEO_TIMESCALE / (uint32_t)config->fps;
    if (video_duration == 0) video_duration = 1;
    muxer->video_sample_duration = video_duration;
    muxer->fragment_sequence = 1;
    muxer->timeline_origin_us = config->timeline_origin_us;
    if (config->audio && config->audio->enabled) {
        muxer->audio_enabled = 1;
        muxer->audio_sample_rate = (uint32_t)config->audio->sample_rate;
        muxer->audio_frame_length = config->audio->frame_length;
    }

    write_ftyp(&buffer);
    write_moov(&buffer, config, video_duration);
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

int fmp4_muxer_open(fmp4_muxer_t *muxer, const char *path,
                    int width, int height, int fps,
                    const fmp4_parameter_sets_t *sets)
{
    fmp4_muxer_config_t config = {
        .width = width,
        .height = height,
        .fps = fps,
        .timeline_origin_us = -1,
        .parameter_sets = sets,
        .audio = NULL,
    };
    return fmp4_muxer_open_av(muxer, path, &config);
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

static uint64_t rescale_us(uint64_t microseconds, uint32_t timescale)
{
    uint64_t seconds = microseconds / 1000000U;
    uint64_t remainder = microseconds % 1000000U;
    if (seconds > UINT64_MAX / timescale) return UINT64_MAX;
    return seconds * timescale + remainder * timescale / 1000000U;
}

static int decode_time_for_pts(const fmp4_muxer_t *muxer, int64_t pts_us,
                               uint32_t timescale, uint64_t fallback,
                               uint64_t *decode_time)
{
    if (pts_us < 0 || muxer->timeline_origin_us < 0) {
        *decode_time = fallback;
        return 0;
    }
    if (pts_us < muxer->timeline_origin_us) return 1;
    *decode_time = rescale_us((uint64_t)(pts_us - muxer->timeline_origin_us),
                              timescale);
    return 0;
}

static int write_fragment(fmp4_muxer_t *muxer, uint32_t track_id,
                          const void *sample, size_t sample_size,
                          uint64_t decode_time, uint32_t duration,
                          int include_flags, uint32_t sample_flags)
{
    mp4_buffer_t moof = {0};
    size_t moof_box;
    size_t traf;
    size_t box;
    size_t data_offset_position;
    uint8_t mdat_header[8];
    uint32_t mdat_size;

    if (!muxer || !muxer->file || !sample || sample_size == 0 ||
        sample_size > UINT32_MAX - 8 || duration == 0) return -1;
    moof_box = box_begin(&moof, "moof");
    box = box_begin(&moof, "mfhd");
    put_u32(&moof, 0);
    put_u32(&moof, muxer->fragment_sequence);
    box_end(&moof, box);
    traf = box_begin(&moof, "traf");
    box = box_begin(&moof, "tfhd");
    put_u8(&moof, 0); put_u24(&moof, 0x020000);
    put_u32(&moof, track_id);
    box_end(&moof, box);
    box = box_begin(&moof, "tfdt");
    put_u8(&moof, 1); put_u24(&moof, 0);
    put_u64(&moof, decode_time);
    box_end(&moof, box);
    box = box_begin(&moof, "trun");
    put_u8(&moof, 0);
    put_u24(&moof, include_flags ? 0x000701 : 0x000301);
    put_u32(&moof, 1);
    data_offset_position = moof.size;
    put_u32(&moof, 0);
    put_u32(&moof, duration);
    put_u32(&moof, (uint32_t)sample_size);
    if (include_flags) put_u32(&moof, sample_flags);
    box_end(&moof, box);
    box_end(&moof, traf);
    box_end(&moof, moof_box);
    patch_u32(&moof, data_offset_position, (uint32_t)moof.size + 8);
    if (moof.failed) {
        free(moof.data);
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
        return -1;
    }
    muxer->bytes_written += moof.size + sizeof(mdat_header) + sample_size;
    muxer->fragment_sequence++;
    free(moof.data);
    return 0;
}

int fmp4_muxer_write_annexb_sample_timed(fmp4_muxer_t *muxer,
                                         const void *data, size_t size,
                                         int keyframe, int64_t pts_us)
{
    uint8_t *sample = NULL;
    size_t sample_size = 0;
    uint64_t decode_time;
    int result;
    if (!muxer || !muxer->file || !data || size == 0) return -1;
    result = annexb_to_avcc_sample(data, size, &sample, &sample_size);
    if (result != 0) {
        free(sample);
        return result;
    }
    result = decode_time_for_pts(muxer, pts_us, FMP4_VIDEO_TIMESCALE,
                                 muxer->video_decode_time, &decode_time);
    if (result != 0) {
        free(sample);
        return result;
    }
    if (decode_time < muxer->video_decode_time) {
        decode_time = muxer->video_decode_time;
    }
    result = write_fragment(muxer, 1, sample, sample_size, decode_time,
                            muxer->video_sample_duration, 1,
                            keyframe ? 0x02000000 : 0x01010000);
    if (result == 0) {
        muxer->video_decode_time = decode_time + muxer->video_sample_duration;
    }
    free(sample);
    return result;
}

int fmp4_muxer_write_annexb_sample(fmp4_muxer_t *muxer,
                                   const void *data, size_t size,
                                   int keyframe)
{
    return fmp4_muxer_write_annexb_sample_timed(muxer, data, size,
                                                 keyframe, -1);
}

int fmp4_muxer_write_aac_sample(fmp4_muxer_t *muxer,
                                const void *data, size_t size,
                                int64_t pts_us, uint32_t duration_samples)
{
    uint64_t decode_time;
    int result;
    if (!muxer || !muxer->file || !muxer->audio_enabled || !data ||
        size == 0) return -1;
    if (duration_samples == 0) duration_samples = muxer->audio_frame_length;
    result = decode_time_for_pts(muxer, pts_us, muxer->audio_sample_rate,
                                 muxer->audio_decode_time, &decode_time);
    if (result != 0) return result;
    if (decode_time + duration_samples <= muxer->audio_decode_time) return 1;
    if (decode_time < muxer->audio_decode_time) {
        decode_time = muxer->audio_decode_time;
    }
    result = write_fragment(muxer, 2, data, size, decode_time,
                            duration_samples, 0, 0);
    if (result == 0) {
        muxer->audio_decode_time = decode_time + duration_samples;
    }
    return result;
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
