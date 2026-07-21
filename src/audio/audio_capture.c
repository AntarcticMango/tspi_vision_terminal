#include "audio/audio_capture.h"

#include <alsa/asoundlib.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "common/logger.h"

static void set_last_error(audio_capture_t *capture, const char *message)
{
    pthread_mutex_lock(&capture->mutex);
    snprintf(capture->last_error, sizeof(capture->last_error), "%s",
             message ? message : "unknown audio error");
    pthread_mutex_unlock(&capture->mutex);
}

static int configure_pcm(audio_capture_t *capture, snd_pcm_t *pcm,
                         snd_pcm_uframes_t *period_frames)
{
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    snd_pcm_uframes_t period = capture->encoder.frame_length;
    snd_pcm_uframes_t buffer = period * 4;
    unsigned int rate = (unsigned int)capture->sample_rate;
    int direction = 0;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_hw_params_any(pcm, hw) < 0 ||
        snd_pcm_hw_params_set_access(pcm, hw,
            SND_PCM_ACCESS_RW_INTERLEAVED) < 0 ||
        snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE) < 0 ||
        snd_pcm_hw_params_set_channels(pcm, hw,
            (unsigned int)capture->channels) < 0 ||
        snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &direction) < 0 ||
        rate != (unsigned int)capture->sample_rate ||
        snd_pcm_hw_params_set_period_size_near(pcm, hw, &period,
                                               &direction) < 0 ||
        snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer) < 0 ||
        snd_pcm_hw_params(pcm, hw) < 0) {
        return -1;
    }
    if (snd_pcm_sw_params_current(pcm, sw) < 0 ||
        snd_pcm_sw_params_set_avail_min(pcm, sw, period) < 0 ||
        snd_pcm_sw_params_set_tstamp_mode(pcm, sw,
                                          SND_PCM_TSTAMP_ENABLE) < 0 ||
        snd_pcm_sw_params_set_tstamp_type(
            pcm, sw, SND_PCM_TSTAMP_TYPE_MONOTONIC) < 0) {
        return -1;
    }
    if (snd_pcm_sw_params(pcm, sw) < 0 || snd_pcm_prepare(pcm) < 0 ||
        snd_pcm_start(pcm) < 0) {
        return -1;
    }
    *period_frames = period;
    return 0;
}

static int open_pcm(audio_capture_t *capture,
                    snd_pcm_uframes_t *period_frames)
{
    snd_pcm_t *pcm = NULL;
    int result = snd_pcm_open(&pcm, capture->device,
                              SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
    if (result < 0) {
        set_last_error(capture, snd_strerror(result));
        return -1;
    }
    if (configure_pcm(capture, pcm, period_frames) < 0) {
        set_last_error(capture, "unsupported ALSA capture parameters");
        snd_pcm_close(pcm);
        return -1;
    }
    pthread_mutex_lock(&capture->mutex);
    capture->pcm_handle = pcm;
    capture->connected = 1;
    capture->last_error[0] = '\0';
    pthread_mutex_unlock(&capture->mutex);
    return 0;
}

static int64_t monotonic_us(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000LL + now.tv_nsec / 1000;
}

static int64_t oldest_available_sample_us(snd_pcm_t *pcm, int sample_rate)
{
    snd_pcm_status_t *status;
    snd_htimestamp_t timestamp;
    snd_pcm_sframes_t delay = 0;
    int64_t value;
    snd_pcm_status_alloca(&status);
    if (snd_pcm_status(pcm, status) < 0) return monotonic_us();
    snd_pcm_status_get_htstamp(status, &timestamp);
    delay = snd_pcm_status_get_delay(status);
    value = (int64_t)timestamp.tv_sec * 1000000LL +
            timestamp.tv_nsec / 1000;
    if (delay > 0) value -= (int64_t)delay * 1000000LL / sample_rate;
    return value;
}

static int deliver_packet(audio_capture_t *capture, const uint8_t *packet,
                          size_t packet_size, int64_t start_sample,
                          int64_t anchor_us)
{
    int64_t pts_us;
    int result;
    if (packet_size == 0) return 0;
    if (start_sample < 0) return 0;
    pts_us = anchor_us + start_sample * 1000000LL / capture->sample_rate;
    result = capture->packet_callback(
        capture->packet_opaque, packet, packet_size, pts_us,
        capture->encoder.frame_length);
    pthread_mutex_lock(&capture->mutex);
    if (result < 0) {
        capture->encode_errors++;
        snprintf(capture->last_error, sizeof(capture->last_error),
                 "audio recorder queue rejected AAC packet");
    } else {
        capture->aac_packets++;
        capture->aac_bytes += (unsigned long)packet_size;
    }
    pthread_mutex_unlock(&capture->mutex);
    return result;
}

static int encode_frame(audio_capture_t *capture, const int16_t *pcm,
                        uint8_t *packet, size_t packet_capacity,
                        int64_t anchor_us)
{
    size_t packet_size = 0;
    int64_t start_sample = 0;
    int result = fdk_aac_encoder_encode(
        &capture->encoder, pcm, capture->encoder.frame_length,
        packet, packet_capacity, &packet_size, &start_sample);
    if (result < 0) {
        pthread_mutex_lock(&capture->mutex);
        capture->encode_errors++;
        snprintf(capture->last_error, sizeof(capture->last_error),
                 "FDK-AAC encode failed");
        pthread_mutex_unlock(&capture->mutex);
        return -1;
    }
    if (result > 0 && deliver_packet(capture, packet, packet_size,
                                     start_sample, anchor_us) < 0) return -1;
    return 0;
}

static void flush_encoder(audio_capture_t *capture, uint8_t *packet,
                          size_t packet_capacity, int64_t anchor_us)
{
    for (int i = 0; i < 32; i++) {
        size_t packet_size = 0;
        int64_t start_sample = 0;
        int result = fdk_aac_encoder_flush(
            &capture->encoder, packet, packet_capacity,
            &packet_size, &start_sample);
        if (result <= 0) break;
        if (deliver_packet(capture, packet, packet_size, start_sample,
                           anchor_us) < 0) break;
    }
}

static void *audio_capture_thread(void *opaque)
{
    audio_capture_t *capture = opaque;
    snd_pcm_t *pcm = (snd_pcm_t *)capture->pcm_handle;
    snd_pcm_uframes_t buffer_frames = 0;
    snd_pcm_uframes_t period_frames = 0;
    int16_t *read_buffer = NULL;
    int16_t *frame_buffer = NULL;
    uint8_t *packet = NULL;
    uint32_t frame_fill = 0;
    int64_t anchor_us = 0;

    if (snd_pcm_get_params(pcm, &buffer_frames, &period_frames) < 0 ||
        period_frames == 0) period_frames = capture->encoder.frame_length;
    read_buffer = calloc((size_t)period_frames * capture->channels,
                         sizeof(*read_buffer));
    frame_buffer = calloc((size_t)capture->encoder.frame_length *
                              capture->channels,
                          sizeof(*frame_buffer));
    packet = malloc(capture->encoder.max_output_bytes);
    if (!read_buffer || !frame_buffer || !packet) {
        set_last_error(capture, "audio buffer allocation failed");
        goto done;
    }

    while (atomic_load(&capture->running)) {
        snd_pcm_sframes_t frames;
        int wait_result = snd_pcm_wait(pcm, 100);
        if (!atomic_load(&capture->running)) break;
        if (wait_result == 0) continue;
        if (wait_result < 0) {
            int recovered = snd_pcm_recover(pcm, wait_result, 1);
            if (recovered >= 0) {
                if (snd_pcm_start(pcm) < 0) {
                    set_last_error(capture,
                                   "cannot restart ALSA capture after XRUN");
                    break;
                }
                pthread_mutex_lock(&capture->mutex);
                capture->xruns++;
                pthread_mutex_unlock(&capture->mutex);
                continue;
            }
            set_last_error(capture, snd_strerror(wait_result));
            break;
        }
        int64_t block_start_us = oldest_available_sample_us(
            pcm, capture->sample_rate);
        frames = snd_pcm_readi(pcm, read_buffer, period_frames);
        if (frames == -EAGAIN) continue;
        if (frames < 0) {
            int recovered = snd_pcm_recover(pcm, (int)frames, 1);
            pthread_mutex_lock(&capture->mutex);
            capture->read_errors++;
            if (recovered >= 0) capture->xruns++;
            pthread_mutex_unlock(&capture->mutex);
            if (recovered >= 0) {
                if (snd_pcm_start(pcm) >= 0) continue;
                set_last_error(capture,
                               "cannot restart ALSA capture after XRUN");
                break;
            }
            set_last_error(capture, snd_strerror((int)frames));
            break;
        }
        if (frames == 0) continue;
        if (anchor_us == 0) anchor_us = block_start_us;

        uint32_t consumed = 0;
        while (consumed < (uint32_t)frames) {
            uint32_t available = (uint32_t)frames - consumed;
            uint32_t needed = capture->encoder.frame_length - frame_fill;
            uint32_t copy_frames = available < needed ? available : needed;
            memcpy(frame_buffer + (size_t)frame_fill * capture->channels,
                   read_buffer + (size_t)consumed * capture->channels,
                   (size_t)copy_frames * capture->channels *
                       sizeof(*frame_buffer));
            frame_fill += copy_frames;
            consumed += copy_frames;
            if (frame_fill == capture->encoder.frame_length) {
                if (encode_frame(capture, frame_buffer, packet,
                                 capture->encoder.max_output_bytes,
                                 anchor_us) < 0) goto done;
                frame_fill = 0;
            }
        }
        pthread_mutex_lock(&capture->mutex);
        capture->pcm_frames += (unsigned long)frames;
        pthread_mutex_unlock(&capture->mutex);
    }

    if (anchor_us != 0) {
        if (frame_fill > 0) {
            memset(frame_buffer + (size_t)frame_fill * capture->channels, 0,
                   (size_t)(capture->encoder.frame_length - frame_fill) *
                       capture->channels * sizeof(*frame_buffer));
            (void)encode_frame(capture, frame_buffer, packet,
                               capture->encoder.max_output_bytes, anchor_us);
        }
        flush_encoder(capture, packet, capture->encoder.max_output_bytes,
                      anchor_us);
    }
done:
    free(packet);
    free(frame_buffer);
    free(read_buffer);
    atomic_store(&capture->running, 0);
    pthread_mutex_lock(&capture->mutex);
    capture->connected = 0;
    pthread_mutex_unlock(&capture->mutex);
    return NULL;
}

int audio_capture_init(audio_capture_t *capture,
                       const audio_capture_config_t *config)
{
    fdk_aac_encoder_config_t encoder_config;
    if (!capture || !config || !config->device || !config->device[0] ||
        strlen(config->device) >= AUDIO_CAPTURE_DEVICE_MAX ||
        config->sample_rate < 8000 || config->sample_rate > 65535 ||
        config->channels != 1 ||
        config->bitrate <= 0 || !config->packet_callback) return -1;
    memset(capture, 0, sizeof(*capture));
    if (pthread_mutex_init(&capture->mutex, NULL) != 0) return -1;
    snprintf(capture->device, sizeof(capture->device), "%s", config->device);
    capture->sample_rate = config->sample_rate;
    capture->channels = config->channels;
    capture->bitrate = config->bitrate;
    capture->packet_callback = config->packet_callback;
    capture->packet_opaque = config->packet_opaque;
    encoder_config.sample_rate = config->sample_rate;
    encoder_config.channels = config->channels;
    encoder_config.bitrate = config->bitrate;
    if (fdk_aac_encoder_init(&capture->encoder, &encoder_config) < 0) {
        pthread_mutex_destroy(&capture->mutex);
        return -1;
    }
    capture->initialized = 1;
    return 0;
}

int audio_capture_start(audio_capture_t *capture)
{
    snd_pcm_uframes_t period_frames;
    fdk_aac_encoder_config_t encoder_config;
    if (!capture || !capture->initialized) return -1;
    if (capture->thread_started) {
        if (atomic_load(&capture->running)) return 0;
        if (audio_capture_stop(capture) < 0) return -1;
    }
    pthread_mutex_lock(&capture->mutex);
    encoder_config = capture->encoder.config;
    fdk_aac_encoder_deinit(&capture->encoder);
    if (fdk_aac_encoder_init(&capture->encoder, &encoder_config) < 0) {
        pthread_mutex_unlock(&capture->mutex);
        set_last_error(capture, "FDK-AAC initialization failed");
        return -1;
    }
    pthread_mutex_unlock(&capture->mutex);
    if (open_pcm(capture, &period_frames) < 0) return -1;
    (void)period_frames;
    atomic_store(&capture->running, 1);
    if (pthread_create(&capture->thread, NULL, audio_capture_thread,
                       capture) != 0) {
        atomic_store(&capture->running, 0);
        snd_pcm_close((snd_pcm_t *)capture->pcm_handle);
        pthread_mutex_lock(&capture->mutex);
        capture->pcm_handle = NULL;
        capture->connected = 0;
        pthread_mutex_unlock(&capture->mutex);
        set_last_error(capture, "cannot create audio capture thread");
        return -1;
    }
    capture->thread_started = 1;
    LOG_INFO("audio_capture: started %s S16_LE %d Hz mono AAC %d bps\n",
             capture->device, capture->sample_rate, capture->bitrate);
    return 0;
}

int audio_capture_stop(audio_capture_t *capture)
{
    if (!capture || !capture->initialized) return -1;
    atomic_store(&capture->running, 0);
    if (capture->thread_started) {
        pthread_join(capture->thread, NULL);
        capture->thread_started = 0;
    }
    if (capture->pcm_handle) {
        snd_pcm_close((snd_pcm_t *)capture->pcm_handle);
        capture->pcm_handle = NULL;
    }
    pthread_mutex_lock(&capture->mutex);
    capture->connected = 0;
    pthread_mutex_unlock(&capture->mutex);
    return 0;
}

void audio_capture_deinit(audio_capture_t *capture)
{
    if (!capture || !capture->initialized) return;
    (void)audio_capture_stop(capture);
    fdk_aac_encoder_deinit(&capture->encoder);
    pthread_mutex_destroy(&capture->mutex);
    capture->initialized = 0;
}

void audio_capture_snapshot(audio_capture_t *capture,
                            audio_capture_snapshot_t *snapshot)
{
    if (!snapshot) return;
    memset(snapshot, 0, sizeof(*snapshot));
    if (!capture || !capture->initialized) return;
    pthread_mutex_lock(&capture->mutex);
    snapshot->enabled = 1;
    snapshot->connected = capture->connected;
    snapshot->capturing = atomic_load(&capture->running);
    snapshot->sample_rate = capture->sample_rate;
    snapshot->channels = capture->channels;
    snapshot->bitrate = capture->bitrate;
    snapshot->frame_length = capture->encoder.frame_length;
    snapshot->pcm_frames = capture->pcm_frames;
    snapshot->aac_packets = capture->aac_packets;
    snapshot->aac_bytes = capture->aac_bytes;
    snapshot->xruns = capture->xruns;
    snapshot->read_errors = capture->read_errors;
    snapshot->encode_errors = capture->encode_errors;
    snprintf(snapshot->device, sizeof(snapshot->device), "%s",
             capture->device);
    snprintf(snapshot->last_error, sizeof(snapshot->last_error), "%s",
             capture->last_error);
    pthread_mutex_unlock(&capture->mutex);
}

int audio_capture_is_running(audio_capture_t *capture)
{
    return capture && capture->initialized && atomic_load(&capture->running);
}

const uint8_t *audio_capture_decoder_config(const audio_capture_t *capture,
                                            size_t *size)
{
    if (size) *size = 0;
    if (!capture || !capture->initialized) return NULL;
    if (size) *size = capture->encoder.decoder_config_size;
    return capture->encoder.decoder_config;
}

uint32_t audio_capture_frame_length(const audio_capture_t *capture)
{
    return capture && capture->initialized ? capture->encoder.frame_length : 0;
}
