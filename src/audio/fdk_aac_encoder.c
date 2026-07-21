#include "audio/fdk_aac_encoder.h"

#include <fdk-aac/aacenc_lib.h>

#include <limits.h>
#include <string.h>

static CHANNEL_MODE channel_mode_for_count(int channels)
{
    return channels == 1 ? MODE_1 : MODE_2;
}

static int set_parameter(HANDLE_AACENCODER handle, AACENC_PARAM parameter,
                         UINT value)
{
    return aacEncoder_SetParam(handle, parameter, value) == AACENC_OK ? 0 : -1;
}

int fdk_aac_encoder_init(fdk_aac_encoder_t *encoder,
                         const fdk_aac_encoder_config_t *config)
{
    HANDLE_AACENCODER handle = NULL;
    AACENC_InfoStruct info;
    UINT encoder_delay;
    if (!encoder || !config || config->sample_rate <= 0 ||
        (config->channels != 1 && config->channels != 2) ||
        config->bitrate <= 0) return -1;
    memset(encoder, 0, sizeof(*encoder));
    if (aacEncOpen(&handle, 0, (UINT)config->channels) != AACENC_OK) return -1;
    if (set_parameter(handle, AACENC_AOT, AOT_AAC_LC) < 0 ||
        set_parameter(handle, AACENC_SAMPLERATE,
                      (UINT)config->sample_rate) < 0 ||
        set_parameter(handle, AACENC_CHANNELMODE,
                      (UINT)channel_mode_for_count(config->channels)) < 0 ||
        set_parameter(handle, AACENC_CHANNELORDER, 1) < 0 ||
        set_parameter(handle, AACENC_BITRATEMODE, 0) < 0 ||
        set_parameter(handle, AACENC_BITRATE, (UINT)config->bitrate) < 0 ||
        set_parameter(handle, AACENC_TRANSMUX, TT_MP4_RAW) < 0 ||
        set_parameter(handle, AACENC_AFTERBURNER, 1) < 0 ||
        aacEncEncode(handle, NULL, NULL, NULL, NULL) != AACENC_OK) {
        aacEncClose(&handle);
        return -1;
    }
    memset(&info, 0, sizeof(info));
    if (aacEncInfo(handle, &info) != AACENC_OK || info.frameLength <= 0 ||
        info.maxOutBufBytes <= 0 || info.confSize <= 0 ||
        (size_t)info.confSize > sizeof(encoder->decoder_config)) {
        aacEncClose(&handle);
        return -1;
    }
#if AACENCODER_LIB_VL0 >= 4
    encoder_delay = info.nDelay;
#else
    /* FDK-AAC 0.1.x exposes the same value as encoderDelay. */
    encoder_delay = info.encoderDelay;
#endif
    if (encoder_delay > INT_MAX) {
        aacEncClose(&handle);
        return -1;
    }
    encoder->handle = handle;
    encoder->config = *config;
    encoder->frame_length = (uint32_t)info.frameLength;
    encoder->max_output_bytes = (uint32_t)info.maxOutBufBytes;
    encoder->encoder_delay = (int)encoder_delay;
    encoder->next_output_sample = -(int64_t)encoder_delay;
    memcpy(encoder->decoder_config, info.confBuf, (size_t)info.confSize);
    encoder->decoder_config_size = (size_t)info.confSize;
    return 0;
}

void fdk_aac_encoder_deinit(fdk_aac_encoder_t *encoder)
{
    HANDLE_AACENCODER handle;
    if (!encoder) return;
    handle = (HANDLE_AACENCODER)encoder->handle;
    if (handle) aacEncClose(&handle);
    memset(encoder, 0, sizeof(*encoder));
}

static int encode_call(fdk_aac_encoder_t *encoder, const int16_t *pcm,
                       int num_input_samples, uint8_t *packet,
                       size_t packet_capacity, size_t *packet_size,
                       int64_t *start_sample)
{
    HANDLE_AACENCODER handle;
    AACENC_BufDesc input_desc = {0};
    AACENC_BufDesc output_desc = {0};
    AACENC_InArgs input_args = {0};
    AACENC_OutArgs output_args = {0};
    void *input_buffer = (void *)pcm;
    void *output_buffer = packet;
    INT input_identifier = IN_AUDIO_DATA;
    INT output_identifier = OUT_BITSTREAM_DATA;
    INT input_size;
    INT output_size;
    INT input_element_size = (INT)sizeof(int16_t);
    INT output_element_size = 1;
    AACENC_ERROR result;

    if (!encoder || !encoder->handle || !packet || !packet_size ||
        !start_sample || packet_capacity == 0 || packet_capacity > INT_MAX) {
        return -1;
    }
    handle = (HANDLE_AACENCODER)encoder->handle;
    output_size = (INT)packet_capacity;
    output_desc.numBufs = 1;
    output_desc.bufs = &output_buffer;
    output_desc.bufferIdentifiers = &output_identifier;
    output_desc.bufSizes = &output_size;
    output_desc.bufElSizes = &output_element_size;
    input_args.numInSamples = num_input_samples;

    if (num_input_samples >= 0) {
        if (!pcm || num_input_samples > INT_MAX / (int)sizeof(int16_t)) {
            return -1;
        }
        input_size = num_input_samples * (INT)sizeof(int16_t);
        input_desc.numBufs = 1;
        input_desc.bufs = &input_buffer;
        input_desc.bufferIdentifiers = &input_identifier;
        input_desc.bufSizes = &input_size;
        input_desc.bufElSizes = &input_element_size;
    }
    /*
     * FDK-AAC 0.1.x may inspect the input descriptor while flushing, even
     * though numInSamples is -1.  Keep passing the zero-initialized
     * descriptor instead of NULL, as required by that version's example.
     */
    result = aacEncEncode(handle, &input_desc, &output_desc,
                          &input_args, &output_args);
    if (result == AACENC_ENCODE_EOF) {
        *packet_size = 0;
        return 0;
    }
    if (result != AACENC_OK || output_args.numOutBytes < 0) return -1;
    *packet_size = (size_t)output_args.numOutBytes;
    if (*packet_size == 0) return 0;
    *start_sample = encoder->next_output_sample;
    encoder->next_output_sample += encoder->frame_length;
    return 1;
}

int fdk_aac_encoder_encode(fdk_aac_encoder_t *encoder,
                           const int16_t *pcm, uint32_t frames,
                           uint8_t *packet, size_t packet_capacity,
                           size_t *packet_size, int64_t *start_sample)
{
    if (!encoder || frames != encoder->frame_length ||
        frames > INT_MAX / (uint32_t)encoder->config.channels) return -1;
    return encode_call(encoder, pcm,
                       (int)(frames * (uint32_t)encoder->config.channels),
                       packet, packet_capacity, packet_size, start_sample);
}

int fdk_aac_encoder_flush(fdk_aac_encoder_t *encoder,
                          uint8_t *packet, size_t packet_capacity,
                          size_t *packet_size, int64_t *start_sample)
{
    return encode_call(encoder, NULL, -1, packet, packet_capacity,
                       packet_size, start_sample);
}
