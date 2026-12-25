#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RSCaptureHandle RSCaptureHandle;

typedef struct RSFrameView {
    const uint8_t* rgb_data;
    int width;
    int height;
    int stride;
    double timestamp_ms;
    int timestamp_domain; // 0 = HARDWARE_CLOCK, 1 = SYSTEM_TIME, 2 = GLOBAL_TIME
    float depth_scale;
    int emitter_enabled;
    int imu_valid;
    float ax, ay, az;
    float gx, gy, gz;
    int imu_count;
} RSFrameView;

typedef struct RSLandmark2D {
    float x;
    float y;
    float z;
} RSLandmark2D;

typedef struct RSBlendshape {
    char name[32];
    float score;
} RSBlendshape;

RSCaptureHandle* rs_cv_create(
    int color_w, int color_h,
    int depth_w, int depth_h,
    int fps,
    int emitter_enabled,
    char* err_buf, int err_len
);

// Returns 0 on success, -1 on error (err_buf populated), 1 on timeout.
int rs_cv_grab_frame(
    RSCaptureHandle* h,
    RSFrameView* out_frame,
    int timeout_ms,
    char* err_buf, int err_len
);

// Renders 3-panel UI and returns 0 to continue, 1 to quit.
int rs_cv_process_and_show(
    RSCaptureHandle* h,
    const RSLandmark2D* landmarks, int num_landmarks,
    const RSBlendshape* blendshapes, int num_blendshapes,
    int* out_key
);

void rs_cv_destroy(RSCaptureHandle* h);

#ifdef __cplusplus
}
#endif
