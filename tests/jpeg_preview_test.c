#include "jpeg_preview.h"

#include <assert.h>
#include <linux/videodev2.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    preview_frame_store_t store;
    jpeg_preview_t preview;
    jpeg_preview_config_t config = {
        .source_width = 16,
        .source_height = 16,
        .max_width = 16,
        .max_height = 16,
        .fps = 30,
        .quality = 75,
        .frame_store = &store,
    };
    video_frame_t frame;
    uint8_t *jpeg = NULL;
    size_t jpeg_size = 0;

    memset(&frame, 0, sizeof(frame));
    frame.size = 16 * 16 * 3 / 2;
    frame.data = malloc(frame.size);
    assert(frame.data != NULL);
    memset(frame.data, 128, frame.size);
    frame.width = 16;
    frame.height = 16;
    frame.pixelformat = V4L2_PIX_FMT_NV12;
    frame.num_planes = 1;
    frame.plane_strides[0] = 16;

    assert(preview_frame_store_init(&store) == 0);
    assert(jpeg_preview_init(&preview, &config) == 0);
    assert(jpeg_preview_submit(&preview, &frame) == 0);
    for (int i = 0; i < 100 && !jpeg; i++) {
        if (jpeg_preview_copy_snapshot(&preview, &jpeg, &jpeg_size, NULL) < 0) {
            usleep(10000);
        }
    }
    assert(jpeg != NULL);
    assert(jpeg_size > 4);
    assert(jpeg[0] == 0xff && jpeg[1] == 0xd8);
    assert(jpeg[jpeg_size - 2] == 0xff && jpeg[jpeg_size - 1] == 0xd9);

    free(jpeg);
    video_frame_free(&frame);
    jpeg_preview_deinit(&preview);
    preview_frame_store_deinit(&store);
    return 0;
}
