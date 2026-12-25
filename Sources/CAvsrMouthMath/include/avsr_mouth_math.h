#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AvsrIntrinsics {
    float fx;
    float fy;
    float ppx;
    float ppy;
    int width;
    int height;
} AvsrIntrinsics;

typedef struct AvsrLandmark2D {
    float x;
    float y;
    float z;
} AvsrLandmark2D;

typedef struct AvsrMathConfig {
    float slab_min_m;
    float slab_max_m;
    int hole_close_px;
    float metric_crop_size_m;
    float rest_mouth_width_m;
    float max_yaw_deg;
    float max_pitch_deg;
    float anchor_ema_tau_sec;
    float plane_ema_tau_sec;
    float plane_hold_grace_sec;
    float norm_mean;
    float norm_std;
} AvsrMathConfig;

typedef enum AvsrWarpMode {
    AVSR_WARP_NONE = 0,
    AVSR_WARP_HOMOGRAPHY_3D = 1,
    AVSR_WARP_METRIC_SCALE_2D = 2,
    AVSR_WARP_SIMILARITY_2D = 3,
} AvsrWarpMode;

typedef struct AvsrMouthResult {
    int has_roi;
    int has_2d_roi;
    int warp_mode;
    int has_pose;
    int pose_ok;
    int plane_inlier_count;
    float yaw_deg;
    float pitch_deg;
    float roll_deg;
    float scale_3d;
    float scale_2d;
    float anchor_z_m[3];
    float plane_center_z_m;
    float plane_normal[3];
    float smoothed_anchors_px[6];
    float quad_3d_px[8];
    int has_quad_3d;
} AvsrMouthResult;

typedef struct AvsrMathState AvsrMathState;

AvsrMathConfig avsr_default_math_config(void);
const int* avsr_outer_lip_indices(int* out_count);
AvsrMathState* avsr_math_create(const AvsrMathConfig* cfg);
void avsr_math_reset(AvsrMathState* st);
void avsr_math_update_config(AvsrMathState* st, const AvsrMathConfig* cfg);
void avsr_math_destroy(AvsrMathState* st);

// Builds an RGBA image suitable for MediaPipe detection.
// When slab_gating_enabled != 0 and z16 != NULL, masks RGB to the
// [slab_min_m, slab_max_m] foreground depth slab (with morphological closing
// to bridge small interior stereo dropouts) before SIMD RGB->RGBA conversion.
// Returns the raw foreground pixel ratio in [0, 1].
float avsr_build_detection_rgba(
    const uint8_t* rgb,
    int width,
    int height,
    int rgb_stride,
    const uint16_t* z16,
    int z16_stride_bytes,
    float depth_scale,
    float slab_min_m,
    float slab_max_m,
    int slab_gating_enabled,
    int hole_close_px,
    uint8_t* out_rgba
);

// Processes lower-face anchors + aligned Z16 depth into:
// - out_roi_96x96_opt (96*96 uint8): primary grayscale mouth ROI (3D homography -> metric 2D -> 2D similarity)
// - out_roi_2d_96x96_opt (96*96 uint8): pure 2D closed-form similarity baseline ROI
// - out_tensor_88x88_opt (88*88 float): normalized tensor (CenterCrop(88), (px/255 - mean) / std)
// - out_plane_sample_mask_opt (W*H uint8): rigid cheek/chin/upper-lip-base plane sample mask
// Returns 1 if a valid ROI was produced, 0 otherwise.
int avsr_process_mouth(
    AvsrMathState* st,
    const uint8_t* rgb,
    int width,
    int height,
    int rgb_stride,
    const uint16_t* z16,
    int z16_stride_bytes,
    float depth_scale,
    const AvsrIntrinsics* intrinsics,
    const AvsrLandmark2D* landmarks,
    int num_landmarks,
    float dt_sec,
    AvsrMouthResult* out_result,
    uint8_t* out_roi_96x96_opt,
    uint8_t* out_roi_2d_96x96_opt,
    float* out_tensor_88x88_opt,
    uint8_t* out_plane_sample_mask_opt
);

#ifdef __cplusplus
}
#endif
