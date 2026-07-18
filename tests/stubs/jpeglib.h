#ifndef TEST_STUB_JPEGLIB_H
#define TEST_STUB_JPEGLIB_H

#include <stddef.h>
#include <stdio.h>

#define TRUE 1

typedef unsigned int JDIMENSION;
typedef unsigned char JSAMPLE;
typedef JSAMPLE *JSAMPROW;
typedef enum { JCS_UNKNOWN, JCS_GRAYSCALE, JCS_RGB } J_COLOR_SPACE;

struct jpeg_common_struct;
typedef struct jpeg_common_struct *j_common_ptr;

struct jpeg_error_mgr {
    void (*error_exit)(j_common_ptr cinfo);
};

struct jpeg_common_struct {
    struct jpeg_error_mgr *err;
};

struct jpeg_compress_struct {
    struct jpeg_error_mgr *err;
    JDIMENSION image_width;
    JDIMENSION image_height;
    int input_components;
    J_COLOR_SPACE in_color_space;
    JDIMENSION next_scanline;
};

struct jpeg_error_mgr *jpeg_std_error(struct jpeg_error_mgr *err);
void jpeg_create_compress(struct jpeg_compress_struct *cinfo);
void jpeg_destroy_compress(struct jpeg_compress_struct *cinfo);
void jpeg_mem_dest(struct jpeg_compress_struct *cinfo,
                   unsigned char **outbuffer,
                   unsigned long *outsize);
void jpeg_set_defaults(struct jpeg_compress_struct *cinfo);
void jpeg_set_quality(struct jpeg_compress_struct *cinfo, int quality, int force_baseline);
void jpeg_start_compress(struct jpeg_compress_struct *cinfo, int write_all_tables);
JDIMENSION jpeg_write_scanlines(struct jpeg_compress_struct *cinfo,
                                JSAMPROW *scanlines,
                                JDIMENSION num_lines);
void jpeg_finish_compress(struct jpeg_compress_struct *cinfo);

#endif
