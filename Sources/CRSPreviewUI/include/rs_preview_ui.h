#pragma once
#include <stdint.h>
#include "avsr_mouth_math.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RSPreviewUI RSPreviewUI;

typedef struct RSPreviewBlendshape {
    char name[32];
    float score;
} RSPreviewBlendshape;

typedef struct RSPreviewInput {
    const uint8_t* rgb_data;
    int rgb_stride;
    const uint16_t* z16_data;
    int z16_stride_bytes;
    int width;
    int height;
    float depth_scale;
    float slab_min_m;
    float slab_max_m;
    int slab_gating_enabled;
    int emitter_enabled;
    float foreground_ratio;

    const AvsrMouthResult* mouth;
    const uint8_t* roi_96x96;        // optional 96*96 primary grayscale ROI
    const uint8_t* roi_2d_96x96;     // optional 96*96 2D baseline grayscale ROI
    const uint8_t* plane_sample_mask; // optional W*H uint8 mask
    const AvsrLandmark2D* landmarks;
    int num_landmarks;
    const RSPreviewBlendshape* blendshapes;
    int num_blendshapes;

    float capture_fps;
    float output_fps;
    int color_timestamp_domain;
    int depth_timestamp_domain;
    int timestamp_domain_mismatch;
    int pose_gate_enforced;

    int imu_valid;
    float ax, ay, az;
    float gx, gy, gz;
    int imu_count;
} RSPreviewInput;

RSPreviewUI* rs_preview_create(const char* window_title);

// Renders diagnostic preview window, polls keyboard, and returns pressed key (or -1 if none).
int rs_preview_render(RSPreviewUI* ui, const RSPreviewInput* input);

// Saves side-by-side 3D/2D 96x96 grayscale ROIs and full preview canvas PNGs.
int rs_preview_save_snapshot(RSPreviewUI* ui, char* out_msg, int out_msg_len);

void rs_preview_toggle_mesh(RSPreviewUI* ui);
void rs_preview_toggle_plane_mask(RSPreviewUI* ui);
void rs_preview_destroy(RSPreviewUI* ui);

#ifdef __cplusplus
}
#endif
