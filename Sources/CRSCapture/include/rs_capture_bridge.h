#pragma once
#include <stdint.h>
#include "avsr_mouth_math.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RSCaptureHandle RSCaptureHandle;

typedef struct RSCapturedFrameView {
    const uint8_t* rgb_data;
    int rgb_stride;
    const uint16_t* z16_data;
    int z16_stride_bytes;
    int width;
    int height;
    float depth_scale;

    // Slab-gated RGBA buffer prepared in C++ (SIMD RGB->RGBA) BEFORE 2D detection runs.
    const uint8_t* detection_rgba_data;
    int detection_rgba_bytes;
    float foreground_ratio;

    AvsrIntrinsics intrinsics;

    uint64_t host_monotonic_ns;
    double color_timestamp_ms;
    int color_timestamp_domain; // 0 = HARDWARE_CLOCK, 1 = SYSTEM_TIME, 2 = GLOBAL_TIME, -1 = UNKNOWN
    double depth_timestamp_ms;
    int depth_timestamp_domain;
    int timestamp_domain_mismatch;

    int emitter_enabled;
    int slab_gating_enabled;

    int imu_valid;
    float ax, ay, az;
    float gx, gy, gz;
    int imu_count;
} RSCapturedFrameView;

RSCaptureHandle* rs_cap_create(
    int color_w,
    int color_h,
    int depth_w,
    int depth_h,
    int fps,
    int emitter_enabled,
    int slab_gating_enabled,
    float slab_min_m,
    float slab_max_m,
    int hole_close_px,
    char* err_buf,
    int err_len
);

// Returns 0 on success, -1 on error (err_buf populated), 1 on timeout.
int rs_cap_grab_frame(
    RSCaptureHandle* h,
    RSCapturedFrameView* out_frame,
    int timeout_ms,
    char* err_buf,
    int err_len
);

int rs_cap_set_emitter(RSCaptureHandle* h, int enabled);
void rs_cap_set_slab_gating(RSCaptureHandle* h, int enabled, float slab_min_m, float slab_max_m, int hole_close_px);
void rs_cap_destroy(RSCaptureHandle* h);

#ifdef __cplusplus
}
#endif
