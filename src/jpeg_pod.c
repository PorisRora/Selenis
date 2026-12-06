// SPDX-License-Identifier: GPL-3.0-or-later
#include "jpeg_pod.h"
#include <limits.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <jerror.h>

#if JMSG_LENGTH_MAX > 256
#error JPEG diagnostic capacity must cover JMSG_LENGTH_MAX
#endif

struct ArbJpegContext;
struct ArbJpegError {
    struct jpeg_error_mgr manager;
    struct ArbJpegContext* owner;
};

struct ArbJpegContext {
    struct jpeg_decompress_struct codec;
    struct ArbJpegError error;
    struct jpeg_progress_mgr progress;
    jmp_buf jump;
    struct ArbJpegResult result;
    struct ArbJpegLimits limits;
    unsigned char* row;
    size_t row_bytes;
};

static void selenis_abort(struct ArbJpegContext* context, enum ArbJpegStatus status,
                     const char* message) {
    context->result.status = status;
    snprintf(context->result.message, sizeof(context->result.message), "%s", message);
    longjmp(context->jump, 1);
}

static void selenis_error(j_common_ptr codec) {
    struct ArbJpegContext* context = ((struct ArbJpegError*)codec->err)->owner;
    context->result.native_error = codec->err->msg_code;
    (*codec->err->format_message)(codec, context->result.message);
    switch (codec->err->msg_code) {
    case JERR_OUT_OF_MEMORY: context->result.status = SELENIS_JPEG_ALLOCATION; break;
    case JERR_IMAGE_TOO_BIG: case JERR_WIDTH_OVERFLOW: case JERR_NO_BACKING_STORE:
        context->result.status = SELENIS_JPEG_BUDGET; break;
    case JERR_BAD_PRECISION: case JERR_SOF_UNSUPPORTED: case JERR_COMPONENT_COUNT:
    case JERR_FRACT_SAMPLE_NOTIMPL: case JERR_CCIR601_NOTIMPL:
    case JERR_CONVERSION_NOTIMPL: case JERR_NOT_COMPILED: case JERR_NOTIMPL:
        context->result.status = SELENIS_JPEG_UNSUPPORTED; break;
    case JERR_FILE_READ: case JERR_FILE_WRITE: case JERR_TFILE_CREATE:
    case JERR_TFILE_READ: case JERR_TFILE_SEEK: case JERR_TFILE_WRITE:
        context->result.status = SELENIS_JPEG_RESOURCE; break;
    case JERR_BAD_COMPONENT_ID: case JERR_BAD_DCT_COEF: case JERR_BAD_HUFF_TABLE:
    case JERR_BAD_J_COLORSPACE: case JERR_BAD_LENGTH: case JERR_BAD_MCU_SIZE:
    case JERR_BAD_PROGRESSION: case JERR_BAD_SAMPLING: case JERR_DAC_INDEX:
    case JERR_DAC_VALUE: case JERR_DHT_INDEX: case JERR_DQT_INDEX:
    case JERR_EMPTY_IMAGE: case JERR_EOI_EXPECTED: case JERR_HUFF_CLEN_OVERFLOW:
    case JERR_HUFF_MISSING_CODE: case JERR_INPUT_EMPTY: case JERR_INPUT_EOF:
#if JPEG_LIB_VERSION >= 70
    case JERR_NO_ARITH_TABLE:
#endif
    case JERR_NO_HUFF_TABLE: case JERR_NO_IMAGE:
    case JERR_NO_QUANT_TABLE: case JERR_NO_SOI: case JERR_SOF_DUPLICATE:
    case JERR_SOF_NO_SOS: case JERR_SOI_DUPLICATE: case JERR_SOS_NO_SOF:
    case JERR_UNKNOWN_MARKER:
        context->result.status = SELENIS_JPEG_MALFORMED; break;
    default: context->result.status = SELENIS_JPEG_INVARIANT; break;
    }
    longjmp(context->jump, 1);
}

static void selenis_message(j_common_ptr codec, int level) {
    if (level < 0) {
        struct ArbJpegContext* context = ((struct ArbJpegError*)codec->err)->owner;
        context->result.status = SELENIS_JPEG_MALFORMED;
        context->result.native_error = codec->err->msg_code;
        (*codec->err->format_message)(codec, context->result.message);
        longjmp(context->jump, 1);
    }
}

static void selenis_progress(j_common_ptr codec) {
    struct ArbJpegContext* context = ((struct ArbJpegError*)codec->err)->owner;
    if (context->codec.input_scan_number > 0) {
        context->result.scans = (unsigned)context->codec.input_scan_number;
        if (context->result.scans > context->limits.max_scans)
            selenis_abort(context, SELENIS_JPEG_BUDGET, "JPEG scan count exceeds project limit");
    }
}

static size_t selenis_product(struct ArbJpegContext* context, size_t a, size_t b) {
    if (a && b > SIZE_MAX / a)
        selenis_abort(context, SELENIS_JPEG_BUDGET, "JPEG layout multiplication overflows");
    return a * b;
}

static void selenis_layout(struct ArbJpegContext* context, unsigned width, unsigned height) {
    size_t pixels;
    if (!width || !height)
        selenis_abort(context, SELENIS_JPEG_MALFORMED, "JPEG has zero dimensions");
    if (width > context->limits.max_dimension || height > context->limits.max_dimension)
        selenis_abort(context, SELENIS_JPEG_BUDGET, "JPEG dimension limit exceeded");
    pixels = selenis_product(context, width, height);
    if (pixels > SIZE_MAX / 4 || pixels > context->limits.max_rgba_bytes / 4)
        selenis_abort(context, SELENIS_JPEG_BUDGET, "JPEG RGBA byte limit exceeded");
    context->row_bytes = selenis_product(context, width, 3);
    if (context->row_bytes > context->limits.max_rgba_bytes)
        selenis_abort(context, SELENIS_JPEG_BUDGET, "JPEG row byte limit exceeded");
    context->result.width = width;
    context->result.height = height;
    context->result.bytes = selenis_product(context, pixels, 4);
}

static int selenis_reject(struct ArbJpegResult* result, enum ArbJpegStatus status,
                      const char* message) {
    result->status = status;
    snprintf(result->message, sizeof(result->message), "%s", message);
    return 0;
}

/* Marker framing only: reject oversized SOF before creating the platform decoder.
   Entropy, coefficients and pixels are decoded exclusively by libjpeg. */
static int selenis_preflight(const unsigned char* bytes, size_t count,
                         struct ArbJpegLimits limits, struct ArbJpegResult* result) {
    size_t offset = 2, markers = 0;
    int frame = 0;
    if (count < 2 || bytes[0] != 0xff || bytes[1] != 0xd8)
        return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG SOI is missing");
    while (offset < count) {
        unsigned marker;
        size_t length;
        const unsigned char* payload;
        if (markers == limits.max_header_markers)
            return selenis_reject(result, SELENIS_JPEG_BUDGET, "JPEG header marker count exceeds project limit");
        ++markers;
        if (bytes[offset++] != 0xff)
            return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG header marker prefix is invalid");
        while (offset < count && bytes[offset] == 0xff) ++offset;
        if (offset == count)
            return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG marker is truncated");
        marker = bytes[offset++];
        if (marker == 0 || marker == 0xd8 || marker == 0xd9 || (marker >= 0xd0 && marker <= 0xd7))
            return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG header contains an unexpected standalone marker");
        if (marker == 1) continue;
        if (count - offset < 2)
            return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG segment length is truncated");
        length = (size_t)bytes[offset] * 256 + bytes[offset + 1];
        if (length < 2 || length > count - offset)
            return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG segment exceeds input bounds");
        payload = bytes + offset + 2;
        if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
            size_t width, height, pixels;
            unsigned components;
            if (frame || length < 8)
                return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG SOF is duplicate or truncated");
            height = (size_t)payload[1] * 256 + payload[2];
            width = (size_t)payload[3] * 256 + payload[4];
            components = payload[5];
            if (!width || !height || !components || length != 8 + 3 * (size_t)components)
                return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG SOF layout is invalid");
            if (width > limits.max_dimension || height > limits.max_dimension
                || height > SIZE_MAX / width)
                return selenis_reject(result, SELENIS_JPEG_BUDGET, "JPEG SOF dimension limit exceeded");
            pixels = width * height;
            if (pixels > SIZE_MAX / 4 || pixels > limits.max_rgba_bytes / 4
                || width > SIZE_MAX / 3 || width * 3 > limits.max_rgba_bytes)
                return selenis_reject(result, SELENIS_JPEG_BUDGET, "JPEG SOF row/RGBA byte limit exceeded");
            result->width = (unsigned)width;
            result->height = (unsigned)height;
            if ((marker != 0xc0 && marker != 0xc1 && marker != 0xc2)
                || payload[0] != 8 || (components != 1 && components != 3))
                return selenis_reject(result, SELENIS_JPEG_UNSUPPORTED, "JPEG SOF coding/precision/components are outside project subset");
            frame = 1;
        }
        if (marker == 0xda) {
            if (!frame || length < 6 || !payload[0] || length != 6 + 2 * (size_t)payload[0])
                return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG SOS layout is invalid or precedes SOF");
            return 1;
        }
        offset += length;
    }
    return selenis_reject(result, SELENIS_JPEG_MALFORMED, "JPEG header has no complete SOS");
}

const char* selenis_jpeg_version(void) {
    struct jpeg_error_mgr error;
    jpeg_std_error(&error);
    return error.jpeg_message_table[JMSG_VERSION];
}

struct ArbJpegResult selenis_decode_jpeg_into(const unsigned char* bytes, size_t count,
                                  struct ArbJpegLimits limits, ArbJpegAllocate allocate, void* user) {
    struct ArbJpegContext* context;
    struct ArbJpegResult result;
    memset(&result, 0, sizeof(result));
    if (count > ULONG_MAX) {
        selenis_reject(&result, SELENIS_JPEG_BUDGET, "JPEG encoded size exceeds platform source limit");
        return result;
    }
    if (!bytes || !count || !limits.max_dimension
        || !limits.max_rgba_bytes || !limits.max_scans || !limits.max_header_markers) {
        result.status = SELENIS_JPEG_MALFORMED;
        snprintf(result.message, sizeof(result.message), "invalid JPEG byte/limit request");
        return result;
    }
    if (!selenis_preflight(bytes, count, limits, &result)) return result;
    context = (struct ArbJpegContext*)calloc(1, sizeof(*context));
    if (!context) {
        result.status = SELENIS_JPEG_ALLOCATION;
        return result;
    }
    context->limits = limits;
    context->result = result;
    /* Create may clear client_data; the error manager retains the heap owner. */
    context->codec.err = jpeg_std_error(&context->error.manager);
    context->error.owner = context;
    context->error.manager.error_exit = selenis_error;
    context->error.manager.emit_message = selenis_message;
    context->codec.client_data = context;
    context->progress.progress_monitor = selenis_progress;
    /* Mutable jump state lives in heap POD, not changed automatic locals. */
    if (setjmp(context->jump)) {
        free(context->row);
        if (!allocate) free(context->result.pixels);
        context->result.pixels = NULL;
        context->result.bytes = 0;
        jpeg_destroy_decompress(&context->codec);
        result = context->result;
        free(context);
        return result;
    }
    ++context->result.decoder_calls;
    jpeg_create_decompress(&context->codec);
    context->codec.client_data = context;
    context->codec.progress = &context->progress;
    jpeg_mem_src(&context->codec, bytes, (unsigned long)count);
    if (jpeg_read_header(&context->codec, TRUE) != JPEG_HEADER_OK)
        selenis_abort(context, SELENIS_JPEG_MALFORMED, "JPEG header did not complete");
    if (context->codec.image_width != context->result.width || context->codec.image_height != context->result.height)
        selenis_abort(context, SELENIS_JPEG_INVARIANT, "JPEG decoder dimensions differ from SOF preflight");
    selenis_layout(context, context->codec.image_width, context->codec.image_height);
    if (context->codec.data_precision != 8 || context->codec.arith_code
        || (context->codec.jpeg_color_space != JCS_GRAYSCALE
            && context->codec.jpeg_color_space != JCS_RGB
            && context->codec.jpeg_color_space != JCS_YCbCr)
        || (context->codec.num_components != 1 && context->codec.num_components != 3))
        selenis_abort(context, SELENIS_JPEG_UNSUPPORTED, "JPEG precision/coding/colorspace is outside project subset");
    /* The alpha extension guarantees 0xff in the fourth output byte. */
#ifdef JCS_ALPHA_EXTENSIONS
    const int output_components = 4;
    context->codec.out_color_space = JCS_EXT_RGBA;
#else
    const int output_components = 3;
    context->codec.out_color_space = JCS_RGB;
#endif
    context->codec.dct_method = JDCT_ISLOW;
    context->codec.scale_num = context->codec.scale_denom = 1;
    context->codec.quantize_colors = FALSE;
    jpeg_calc_output_dimensions(&context->codec);
    if (context->codec.output_width != context->result.width
        || context->codec.output_height != context->result.height
        || context->codec.out_color_components != output_components)
        selenis_abort(context, SELENIS_JPEG_INVARIANT, "JPEG output layout differs from header preflight");
    /* Row and RGBA allocations follow checked header/output layouts. */
#ifndef JCS_ALPHA_EXTENSIONS
    context->row = (unsigned char*)malloc(context->row_bytes);
    if (!context->row)
        selenis_abort(context, SELENIS_JPEG_ALLOCATION, "JPEG application allocation failed");
    ++context->result.output_allocations;
#endif
    if (allocate) {
        const struct ArbJpegBuffer buffer = allocate(user, context->result.bytes);
        if (buffer.data && buffer.size < context->result.bytes)
            selenis_abort(context, SELENIS_JPEG_INVARIANT, "JPEG destination is smaller than the checked output layout");
        context->result.pixels = buffer.data;
    } else {
        context->result.pixels = (unsigned char*)malloc(context->result.bytes);
        if (context->result.pixels) ++context->result.output_allocations;
    }
    if (!context->result.pixels)
        selenis_abort(context, SELENIS_JPEG_ALLOCATION, "JPEG application allocation failed");
    if (!jpeg_start_decompress(&context->codec) || context->codec.output_components != output_components
        || context->codec.output_width != context->result.width
        || context->codec.output_height != context->result.height)
        selenis_abort(context, SELENIS_JPEG_INVARIANT, "JPEG decompression did not establish expected output");
    while (context->codec.output_scanline < context->codec.output_height) {
        const size_t row_index = context->codec.output_scanline;
        JSAMPROW rows[1];
        unsigned char* output = context->result.pixels + row_index * context->result.width * 4;
#ifdef JCS_ALPHA_EXTENSIONS
        rows[0] = output;
#else
        rows[0] = context->row;
#endif
        if (jpeg_read_scanlines(&context->codec, rows, 1) != 1)
            selenis_abort(context, SELENIS_JPEG_MALFORMED, "JPEG scanline did not complete");
#ifndef JCS_ALPHA_EXTENSIONS
        for (size_t x = 0; x < context->result.width; ++x) {
            unsigned char* pixel = output + x * 4;
            pixel[0] = context->row[x * 3];
            pixel[1] = context->row[x * 3 + 1];
            pixel[2] = context->row[x * 3 + 2];
            pixel[3] = 255;
        }
#endif
    }
    if (!jpeg_finish_decompress(&context->codec))
        selenis_abort(context, SELENIS_JPEG_MALFORMED, "JPEG end did not complete");
    if (context->codec.src->bytes_in_buffer)
        selenis_abort(context, SELENIS_JPEG_MALFORMED, "JPEG trailing bytes are outside project subset");
    context->result.status = SELENIS_JPEG_OK;
    free(context->row);
    jpeg_destroy_decompress(&context->codec);
    result = context->result;
    free(context);
    return result;
}

struct ArbJpegResult selenis_decode_jpeg(const unsigned char* bytes, size_t count,
                                  struct ArbJpegLimits limits) {
    return selenis_decode_jpeg_into(bytes, count, limits, NULL, NULL);
}
