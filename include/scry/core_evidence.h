#ifndef SCRY_CORE_EVIDENCE_H
#define SCRY_CORE_EVIDENCE_H

#include "scry/contracts.h"
#include "scry/core_spatial.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    uint8_t *rgba;
} ScryImageBuffer;

typedef struct {
    ScryFrameView frame;
    uint32_t repeat_count;
    char label[64];
} ScryFilmstripItem;

typedef struct {
    uint32_t rows;
    uint32_t cols;
    const char *const *row_labels;
    const char *const *col_labels;
    const ScryFrameView *tiles;
    uint32_t gap_px;
} ScryMatrixSpec;

bool scry_image_buffer_alloc(uint32_t width, uint32_t height, ScryImageBuffer *out_buf);
void scry_image_buffer_free(ScryImageBuffer *buf);
ScryFrameView scry_image_buffer_as_view(const ScryImageBuffer *buf, double backing_scale);

bool scry_evidence_write_png(const ScryFrameView *frame, const char *png_path);
bool scry_evidence_read_png(const char *png_path, ScryImageBuffer *out_buf);

bool scry_evidence_compose_filmstrip(
    const ScryFilmstripItem *items,
    size_t item_count,
    uint32_t gap_px,
    const char *out_png_path,
    ScryImageBuffer *out_image
);

bool scry_evidence_compose_loupe(
    const ScryFrameView *frame,
    ScryRect crop_px,
    uint32_t scale,
    bool draw_grid,
    bool draw_ruler,
    const char *out_png_path,
    ScryImageBuffer *out_image
);

bool scry_evidence_compose_3up_diff(
    const ScryFrameView *before_frame,
    const ScryFrameView *after_frame,
    const ScryFloatMapView *delta_e_map,
    double max_delta_e_scale,
    const char *out_png_path,
    ScryImageBuffer *out_image
);

bool scry_evidence_compose_matrix(
    const ScryMatrixSpec *spec,
    const char *out_png_path,
    ScryImageBuffer *out_image
);

#endif
