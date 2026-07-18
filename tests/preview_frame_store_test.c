#include "preview_frame_store.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static video_frame_t make_frame(unsigned char value, uint32_t sequence)
{
    video_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.data = malloc(4);
    assert(frame.data != NULL);
    memset(frame.data, value, 4);
    frame.size = 4;
    frame.sequence = sequence;
    return frame;
}

int main(void)
{
    preview_frame_store_t store;
    video_frame_t first = make_frame(1, 1);
    video_frame_t second = make_frame(2, 2);
    video_frame_t output;

    assert(preview_frame_store_init(&store) == 0);
    assert(preview_frame_store_publish(&store, &first) == 0);
    assert(preview_frame_store_publish(&store, &second) == 0);
    assert(preview_frame_store_take(&store, &output) == 0);
    assert(output.sequence == 2);
    assert(output.data[0] == 2);
    video_frame_free(&output);
    video_frame_free(&first);
    video_frame_free(&second);
    preview_frame_store_deinit(&store);
    return 0;
}
