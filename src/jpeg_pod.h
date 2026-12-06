// SPDX-License-Identifier: GPL-3.0-or-later
// Original libjpeg boundary. No C++ object crosses its jump target.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum ArbJpegStatus {
    SELENIS_JPEG_OK, SELENIS_JPEG_MALFORMED, SELENIS_JPEG_UNSUPPORTED,
    SELENIS_JPEG_BUDGET, SELENIS_JPEG_ALLOCATION, SELENIS_JPEG_RESOURCE, SELENIS_JPEG_INVARIANT
};

struct ArbJpegResult {
    enum ArbJpegStatus status;
    unsigned width, height;
    unsigned char* pixels;
    size_t bytes;
    int native_error;
    unsigned scans;
    unsigned output_allocations;
    unsigned decoder_calls;
    char message[256];
};

struct ArbJpegLimits {
    unsigned max_dimension;
    size_t max_rgba_bytes;
    unsigned max_scans;
    size_t max_header_markers;
};

struct ArbJpegResult selenis_decode_jpeg(const unsigned char* bytes, size_t count,
                                  struct ArbJpegLimits limits);

struct ArbJpegBuffer {
    unsigned char* data;
    size_t size;
};

/* Called after header/layout validation. The caller keeps ownership on success
   and failure. This callback must return normally across the C boundary. */
typedef struct ArbJpegBuffer (*ArbJpegAllocate)(void* user, size_t required);
struct ArbJpegResult selenis_decode_jpeg_into(const unsigned char* bytes, size_t count,
                                  struct ArbJpegLimits limits, ArbJpegAllocate allocate, void* user);
const char* selenis_jpeg_version(void);

#ifdef __cplusplus
}
#endif
