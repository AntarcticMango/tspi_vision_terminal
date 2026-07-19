#include "fmp4_muxer.h"

#include <assert.h>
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
    if (argc == 1) assert(unlink(path) == 0);
    puts("fmp4_muxer_test: PASS");
    return 0;
}
