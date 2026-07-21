#include "fmp4_muxer.h"

#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/tmp/fmp4_muxer_test.mp4";
    const unsigned char extra[] = {
        0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40,
        0, 0, 0, 1, 0x68, 0xeb, 0xec, 0xb2, 0x2c,
    };
    const unsigned char idr[] = {
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21,
    };
    const unsigned char predicted[] = {0, 0, 0, 1, 0x41, 0x9a, 0x20};
    fmp4_parameter_sets_t sets;
    fmp4_muxer_t muxer;
    fmp4_muxer_config_t av_config;
    fmp4_audio_config_t audio;
    const unsigned char aac[] = {0x21, 0x10, 0x04, 0x60};
    int contains_idr;

    memset(&sets, 0, sizeof(sets));
    assert(fmp4_parameter_sets_update(&sets, extra, sizeof(extra),
                                      &contains_idr) == 0);
    assert(fmp4_parameter_sets_ready(&sets));
    assert(fmp4_muxer_open(&muxer, path, 640, 360, 30, &sets) == 0);
    assert(fmp4_muxer_write_annexb_sample(&muxer, idr, sizeof(idr), 1) == 0);
    assert(fmp4_muxer_write_annexb_sample(&muxer, predicted,
                                          sizeof(predicted), 0) == 0);
    assert(fmp4_muxer_close(&muxer) == 0);

    {
        unsigned char *contents;
        long file_size;
        FILE *file;
        assert(unlink(path) == 0);
        memset(&audio, 0, sizeof(audio));
        audio.enabled = 1;
        audio.sample_rate = 48000;
        audio.channels = 1;
        audio.bitrate = 64000;
        audio.frame_length = 1024;
        audio.decoder_config[0] = 0x11;
        audio.decoder_config[1] = 0x88;
        audio.decoder_config_size = 2;
        memset(&av_config, 0, sizeof(av_config));
        av_config.width = 640;
        av_config.height = 360;
        av_config.fps = 30;
        av_config.timeline_origin_us = 1000000;
        av_config.parameter_sets = &sets;
        av_config.audio = &audio;
        assert(fmp4_muxer_open_av(&muxer, path, &av_config) == 0);
        assert(fmp4_muxer_write_annexb_sample_timed(
                   &muxer, idr, sizeof(idr), 1, 1000000) == 0);
        assert(fmp4_muxer_write_aac_sample(
                   &muxer, aac, sizeof(aac), 1000000, 1024) == 0);
        assert(fmp4_muxer_close(&muxer) == 0);
        file = fopen(path, "rb");
        assert(file != NULL);
        assert(fseek(file, 0, SEEK_END) == 0);
        file_size = ftell(file);
        assert(file_size > 0);
        assert(fseek(file, 0, SEEK_SET) == 0);
        contents = malloc((size_t)file_size);
        assert(contents != NULL);
        assert(fread(contents, 1, (size_t)file_size, file) ==
               (size_t)file_size);
        assert(fclose(file) == 0);
        assert(memmem(contents, (size_t)file_size, "vide", 4) != NULL);
        assert(memmem(contents, (size_t)file_size, "soun", 4) != NULL);
        assert(memmem(contents, (size_t)file_size, "mp4a", 4) != NULL);
        assert(memmem(contents, (size_t)file_size, "esds", 4) != NULL);
        free(contents);
        if (argc == 1) assert(unlink(path) == 0);
    }
    puts("fmp4_muxer_test: PASS");
    return 0;
}
