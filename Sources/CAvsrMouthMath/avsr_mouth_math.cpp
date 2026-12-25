#include "avsr_mouth_math.h"

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace {

// Exact lower-face coordinates from 20words_mean_face.npy (STD_SIZE = 256x256):
//   pt[48] mouth corner viewer-L = (107.168, 157.196)
//   pt[54] mouth corner viewer-R = (152.193, 156.987)
//   pt[33] nose tip              = (128.870, 137.303)
//   mean(48:68) mouth center     = (129.313, 157.823)
const std::array<cv::Point2f, 3> kMeanLowerFace = {
    cv::Point2f(107.168f, 157.196f),
    cv::Point2f(152.193f, 156.987f),
    cv::Point2f(128.870f, 137.303f),
};
const cv::Point2f kMeanMouthCenter(129.313f, 157.823f);

// MediaPipe FaceLandmarker 478-pt indices for lower-face anchors
constexpr int kMpMouthA = 61;
constexpr int kMpMouthB = 291;
constexpr int kMpNoseTip = 4;

// MediaPipe FaceLandmarker outer lip contour (for dynamic cavity exclusion)
constexpr int kOuterLipIdx[] = {
    61, 185, 40, 39, 37, 0, 267, 269, 270, 409,
    291, 375, 321, 405, 314, 17, 84, 181, 91, 146
};

constexpr float kRadToDeg = 180.0f / static_cast<float>(CV_PI);

AvsrMathConfig sanitize_config(const AvsrMathConfig* cfg) {
    AvsrMathConfig out = avsr_default_math_config();
    if (!cfg) return out;
    if (cfg->slab_min_m > 0.0f) out.slab_min_m = cfg->slab_min_m;
    if (cfg->slab_max_m > out.slab_min_m) out.slab_max_m = cfg->slab_max_m;
    out.hole_close_px = cfg->hole_close_px;
    if (out.hole_close_px >= 3 && (out.hole_close_px % 2 == 0)) {
        out.hole_close_px += 1;
    }
    if (cfg->metric_crop_size_m > 0.02f) out.metric_crop_size_m = cfg->metric_crop_size_m;
    if (cfg->rest_mouth_width_m > 0.01f) out.rest_mouth_width_m = cfg->rest_mouth_width_m;
    if (cfg->max_yaw_deg > 0.0f) out.max_yaw_deg = cfg->max_yaw_deg;
    if (cfg->max_pitch_deg > 0.0f) out.max_pitch_deg = cfg->max_pitch_deg;
    if (cfg->anchor_ema_tau_sec >= 0.0f) out.anchor_ema_tau_sec = cfg->anchor_ema_tau_sec;
    if (cfg->plane_ema_tau_sec >= 0.0f) out.plane_ema_tau_sec = cfg->plane_ema_tau_sec;
    if (cfg->plane_hold_grace_sec >= 0.0f) out.plane_hold_grace_sec = cfg->plane_hold_grace_sec;
    out.norm_mean = cfg->norm_mean;
    if (cfg->norm_std > 1e-6f) out.norm_std = cfg->norm_std;
    return out;
}

float ema_alpha(float dt_sec, float tau_sec) {
    if (dt_sec <= 0.0f || tau_sec <= 0.0f) return 1.0f;
    return 1.0f - std::exp(-dt_sec / tau_sec);
}

inline bool is_valid_slab_depth(
    uint16_t raw,
    float depth_scale,
    float slab_min_m,
    float slab_max_m,
    float& out_z
) {
    if (raw == 0) return false;
    const float z = static_cast<float>(raw) * depth_scale;
    if (z < slab_min_m || z > slab_max_m) return false;
    out_z = z;
    return true;
}

cv::Mat wrap_rgb_mat(const uint8_t* rgb_ptr, int width, int height, int rgb_stride) {
    const size_t rgb_step = (rgb_stride > 0) ? static_cast<size_t>(rgb_stride) : static_cast<size_t>(width * 3);
    return cv::Mat(height, width, CV_8UC3, const_cast<uint8_t*>(rgb_ptr), rgb_step);
}

cv::Mat wrap_z16_mat(const uint16_t* z16_ptr, int width, int height, int z16_stride_bytes) {
    const size_t z_step = (z16_stride_bytes > 0)
        ? static_cast<size_t>(z16_stride_bytes)
        : static_cast<size_t>(width) * sizeof(uint16_t);
    return cv::Mat(height, width, CV_16UC1, const_cast<uint16_t*>(z16_ptr), z_step);
}

float median_valid_depth_m(const cv::Mat& z16, float depth_scale, int cx, int cy, float slab_min_m, float slab_max_m, int half = 3) {
    if (z16.empty() || depth_scale <= 0.0f) return 0.0f;
    std::vector<uint16_t> vals;
    vals.reserve(static_cast<size_t>((2 * half + 1) * (2 * half + 1)));
    const int x0 = std::max(0, cx - half);
    const int x1 = std::min(z16.cols - 1, cx + half);
    const int y0 = std::max(0, cy - half);
    const int y1 = std::min(z16.rows - 1, cy + half);
    for (int y = y0; y <= y1; ++y) {
        const uint16_t* row = z16.ptr<uint16_t>(y);
        for (int x = x0; x <= x1; ++x) {
            float z = 0.0f;
            if (is_valid_slab_depth(row[x], depth_scale, slab_min_m, slab_max_m, z)) {
                vals.push_back(row[x]);
            }
        }
    }
    if (vals.empty()) return 0.0f;
    std::nth_element(vals.begin(), vals.begin() + vals.size() / 2, vals.end());
    return static_cast<float>(vals[vals.size() / 2]) * depth_scale;
}

// Exact closed-form least-squares 2D similarity (Umeyama/Procrustes) for 3 points.
// Maps src[i] -> dst[i] with 4 DOF: uniform scale, in-plane roll, tx, ty.
bool solve_similarity_2d_exact(
    const std::array<cv::Point2f, 3>& src,
    const std::array<cv::Point2f, 3>& dst,
    double& out_a,
    double& out_b,
    double& out_tx,
    double& out_ty
) {
    double px_bar = 0.0, py_bar = 0.0;
    double qx_bar = 0.0, qy_bar = 0.0;
    for (int i = 0; i < 3; ++i) {
        px_bar += src[i].x;
        py_bar += src[i].y;
        qx_bar += dst[i].x;
        qy_bar += dst[i].y;
    }
    px_bar /= 3.0;
    py_bar /= 3.0;
    qx_bar /= 3.0;
    qy_bar /= 3.0;

    double denom = 0.0;
    double num_a = 0.0;
    double num_b = 0.0;
    for (int i = 0; i < 3; ++i) {
        const double px = src[i].x - px_bar;
        const double py = src[i].y - py_bar;
        const double qx = dst[i].x - qx_bar;
        const double qy = dst[i].y - qy_bar;
        denom += px * px + py * py;
        num_a += px * qx + py * qy;
        num_b += px * qy - py * qx;
    }
    if (denom < 1e-6) return false;

    out_a = num_a / denom;
    out_b = num_b / denom;
    const double s = std::hypot(out_a, out_b);
    if (!std::isfinite(s) || s < 1e-5 || s > 100.0) return false;

    out_tx = qx_bar - (out_a * px_bar - out_b * py_bar);
    out_ty = qy_bar - (out_b * px_bar + out_a * py_bar);
    return true;
}

cv::Vec3f fit_plane_normal_svd(const std::vector<cv::Vec3f>& pts, cv::Vec3f& out_mean) {
    cv::Vec3d mean_d(0.0, 0.0, 0.0);
    for (const auto& p : pts) {
        mean_d[0] += p[0];
        mean_d[1] += p[1];
        mean_d[2] += p[2];
    }
    const double inv_n = 1.0 / static_cast<double>(pts.size());
    mean_d *= inv_n;
    out_mean = cv::Vec3f(
        static_cast<float>(mean_d[0]),
        static_cast<float>(mean_d[1]),
        static_cast<float>(mean_d[2])
    );

    cv::Mat cov = cv::Mat::zeros(3, 3, CV_64F);
    for (const auto& p : pts) {
        const double dx = p[0] - mean_d[0];
        const double dy = p[1] - mean_d[1];
        const double dz = p[2] - mean_d[2];
        cov.at<double>(0, 0) += dx * dx;
        cov.at<double>(0, 1) += dx * dy;
        cov.at<double>(0, 2) += dx * dz;
        cov.at<double>(1, 1) += dy * dy;
        cov.at<double>(1, 2) += dy * dz;
        cov.at<double>(2, 2) += dz * dz;
    }
    cov.at<double>(1, 0) = cov.at<double>(0, 1);
    cov.at<double>(2, 0) = cov.at<double>(0, 2);
    cov.at<double>(2, 1) = cov.at<double>(1, 2);

    cv::Mat evals, evecs;
    cv::eigen(cov, evals, evecs);
    // cv::eigen returns eigenvectors in descending eigenvalue order; row 2 is smallest (normal).
    cv::Vec3f n(
        static_cast<float>(evecs.at<double>(2, 0)),
        static_cast<float>(evecs.at<double>(2, 1)),
        static_cast<float>(evecs.at<double>(2, 2))
    );
    const float nlen = static_cast<float>(cv::norm(n));
    if (nlen < 1e-6f || !std::isfinite(nlen)) {
        return cv::Vec3f(0.0f, 0.0f, 0.0f);
    }
    n *= (1.0f / nlen);
    // Orient normal toward the camera (negative Z in camera coords).
    if (n[2] > 0.0f) n = -n;
    return n;
}

float quad_signed_area(const std::array<cv::Point2f, 4>& q) {
    float sum = 0.0f;
    for (int i = 0; i < 4; ++i) {
        const auto& a = q[i];
        const auto& b = q[(i + 1) & 3];
        sum += a.x * b.y - b.x * a.y;
    }
    return 0.5f * sum;
}

void draw_oriented_ellipse(
    cv::Mat& mask,
    cv::Point2f center,
    cv::Point2f u_hat,
    float rx,
    float ry,
    uint8_t value
) {
    const double angle_deg = std::atan2(static_cast<double>(u_hat.y), static_cast<double>(u_hat.x)) * 180.0 / CV_PI;
    cv::ellipse(
        mask,
        cv::Point(static_cast<int>(std::lround(center.x)), static_cast<int>(std::lround(center.y))),
        cv::Size(std::max(1, static_cast<int>(std::lround(rx))), std::max(1, static_cast<int>(std::lround(ry)))),
        angle_deg,
        0.0,
        360.0,
        cv::Scalar(value),
        cv::FILLED
    );
}

void compute_normalized_tensor(
    const uint8_t roi_96[96 * 96],
    float norm_mean,
    float norm_std,
    float out_tensor[88 * 88]
) {
    const float inv_255 = 1.0f / 255.0f;
    const float inv_std = 1.0f / norm_std;
    for (int r = 0; r < 88; ++r) {
        const uint8_t* src_row = roi_96 + (r + 4) * 96 + 4;
        float* dst_row = out_tensor + r * 88;
        for (int c = 0; c < 88; ++c) {
            dst_row[c] = (static_cast<float>(src_row[c]) * inv_255 - norm_mean) * inv_std;
        }
    }
}

void warp_similarity_crop_96(
    const cv::Mat& rgb,
    double a,
    double b,
    double tx,
    double ty,
    uint8_t out_gray[96 * 96]
) {
    cv::Mat M(2, 3, CV_64F);
    M.at<double>(0, 0) = a;
    M.at<double>(0, 1) = -b;
    M.at<double>(0, 2) = tx;
    M.at<double>(1, 0) = b;
    M.at<double>(1, 1) = a;
    M.at<double>(1, 2) = ty;

    cv::Mat aligned_rgb;
    cv::warpAffine(rgb, aligned_rgb, M, cv::Size(96, 96), cv::INTER_LINEAR, cv::BORDER_REPLICATE);
    cv::Mat aligned_gray(96, 96, CV_8UC1, out_gray);
    cv::cvtColor(aligned_rgb, aligned_gray, cv::COLOR_RGB2GRAY);
}

} // namespace

struct AvsrMathState {
    AvsrMathConfig cfg{};
    bool ema_init = false;
    std::array<cv::Point2f, 3> ema_pts{};

    bool plane_init = false;
    cv::Vec3f ema_normal{0.0f, 0.0f, -1.0f};
    cv::Vec3f ema_plane_center{0.0f, 0.0f, 0.45f};
    float plane_age_sec = std::numeric_limits<float>::infinity();
    int last_inlier_count = 0;
};

extern "C" {

AvsrMathConfig avsr_default_math_config(void) {
    AvsrMathConfig cfg{};
    cfg.slab_min_m = 0.25f;
    cfg.slab_max_m = 0.75f;
    cfg.hole_close_px = 15;
    cfg.metric_crop_size_m = 0.110f;
    cfg.rest_mouth_width_m = 0.0516f;
    cfg.max_yaw_deg = 25.0f;
    cfg.max_pitch_deg = 25.0f;
    cfg.anchor_ema_tau_sec = 0.06f;
    cfg.plane_ema_tau_sec = 0.20f;
    cfg.plane_hold_grace_sec = 0.25f;
    cfg.norm_mean = 0.421f;
    cfg.norm_std = 0.165f;
    return cfg;
}

const int* avsr_outer_lip_indices(int* out_count) {
    if (out_count) {
        *out_count = static_cast<int>(sizeof(kOuterLipIdx) / sizeof(kOuterLipIdx[0]));
    }
    return kOuterLipIdx;
}

AvsrMathState* avsr_math_create(const AvsrMathConfig* cfg) {
    auto* st = new AvsrMathState();
    st->cfg = sanitize_config(cfg);
    return st;
}

void avsr_math_reset(AvsrMathState* st) {
    if (!st) return;
    st->ema_init = false;
    st->plane_init = false;
    st->ema_normal = cv::Vec3f(0.0f, 0.0f, -1.0f);
    st->ema_plane_center = cv::Vec3f(0.0f, 0.0f, 0.45f);
    st->plane_age_sec = std::numeric_limits<float>::infinity();
    st->last_inlier_count = 0;
}

void avsr_math_update_config(AvsrMathState* st, const AvsrMathConfig* cfg) {
    if (!st) return;
    st->cfg = sanitize_config(cfg);
}

void avsr_math_destroy(AvsrMathState* st) {
    delete st;
}

float avsr_build_detection_rgba(
    const uint8_t* rgb_ptr,
    int width,
    int height,
    int rgb_stride,
    const uint16_t* z16_ptr,
    int z16_stride_bytes,
    float depth_scale,
    float slab_min_m,
    float slab_max_m,
    int slab_gating_enabled,
    int hole_close_px,
    uint8_t* out_rgba
) {
    if (!rgb_ptr || !out_rgba || width <= 0 || height <= 0) return 0.0f;
    cv::Mat rgb = wrap_rgb_mat(rgb_ptr, width, height, rgb_stride);
    cv::Mat rgba(height, width, CV_8UC4, out_rgba);

    if (!slab_gating_enabled || !z16_ptr || depth_scale <= 0.0f || slab_max_m <= slab_min_m) {
        cv::cvtColor(rgb, rgba, cv::COLOR_RGB2RGBA);
        return 1.0f;
    }

    cv::Mat z16 = wrap_z16_mat(z16_ptr, width, height, z16_stride_bytes);

    const float min_f = std::ceil(slab_min_m / depth_scale);
    const float max_f = std::floor(slab_max_m / depth_scale);
    const int min_u16 = std::clamp(static_cast<int>(min_f), 1, 65535);
    const int max_u16 = std::clamp(static_cast<int>(max_f), min_u16, 65535);

    cv::Mat raw_slab;
    cv::inRange(z16, cv::Scalar(min_u16), cv::Scalar(max_u16), raw_slab);
    const int raw_fg_count = cv::countNonZero(raw_slab);
    const float fg_ratio = static_cast<float>(raw_fg_count) / static_cast<float>(width * height);

    cv::Mat gate_mask = raw_slab;
    if (hole_close_px >= 3) {
        const int k = (hole_close_px % 2 == 0) ? (hole_close_px + 1) : hole_close_px;
        cv::Mat kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(k, k));
        cv::morphologyEx(raw_slab, gate_mask, cv::MORPH_CLOSE, kernel);
    }

    cv::Mat masked_rgb = cv::Mat::zeros(height, width, CV_8UC3);
    rgb.copyTo(masked_rgb, gate_mask);
    cv::cvtColor(masked_rgb, rgba, cv::COLOR_RGB2RGBA);
    return fg_ratio;
}

int avsr_process_mouth(
    AvsrMathState* st,
    const uint8_t* rgb_ptr,
    int width,
    int height,
    int rgb_stride,
    const uint16_t* z16_ptr,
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
) {
    if (!st || !out_result) return 0;
    std::memset(out_result, 0, sizeof(*out_result));
    uint8_t roi_primary_buf[96 * 96];
    uint8_t roi_2d_buf[96 * 96];
    uint8_t* roi_primary = out_roi_96x96_opt ? out_roi_96x96_opt : roi_primary_buf;
    uint8_t* roi_2d = out_roi_2d_96x96_opt ? out_roi_2d_96x96_opt : roi_2d_buf;
    if (out_plane_sample_mask_opt && width > 0 && height > 0) {
        std::memset(out_plane_sample_mask_opt, 0, static_cast<size_t>(width) * static_cast<size_t>(height));
    }

    if (!rgb_ptr || width <= 0 || height <= 0 || !landmarks || (num_landmarks != 3 && num_landmarks < 292)) {
        avsr_math_reset(st);
        return 0;
    }

    const AvsrMathConfig& cfg = st->cfg;
    cv::Mat rgb = wrap_rgb_mat(rgb_ptr, width, height, rgb_stride);

    cv::Mat z16;
    const bool have_z16 = (z16_ptr != nullptr && depth_scale > 0.0f);
    if (have_z16) {
        z16 = wrap_z16_mat(z16_ptr, width, height, z16_stride_bytes);
    }

    auto to_px = [&](int idx) -> cv::Point2f {
        return cv::Point2f(landmarks[idx].x * static_cast<float>(width),
                           landmarks[idx].y * static_cast<float>(height));
    };

    cv::Point2f m_a, m_b, nose_raw;
    if (num_landmarks == 3) {
        m_a = to_px(0);
        m_b = to_px(1);
        nose_raw = to_px(2);
    } else {
        m_a = to_px(kMpMouthA);
        m_b = to_px(kMpMouthB);
        nose_raw = to_px(kMpNoseTip);
    }

    // Sort mouth corners by viewer X so index 0 is always viewer-left.
    cv::Point2f mouth_l_raw = (m_a.x <= m_b.x) ? m_a : m_b;
    cv::Point2f mouth_r_raw = (m_a.x <= m_b.x) ? m_b : m_a;
    std::array<cv::Point2f, 3> raw_pts = {mouth_l_raw, mouth_r_raw, nose_raw};

    if (!st->ema_init) {
        st->ema_pts = raw_pts;
        st->ema_init = true;
    } else {
        const float alpha = ema_alpha(dt_sec, cfg.anchor_ema_tau_sec);
        for (int i = 0; i < 3; ++i) {
            st->ema_pts[i].x = alpha * raw_pts[i].x + (1.0f - alpha) * st->ema_pts[i].x;
            st->ema_pts[i].y = alpha * raw_pts[i].y + (1.0f - alpha) * st->ema_pts[i].y;
        }
    }

    const cv::Point2f& mouth_l = st->ema_pts[0];
    const cv::Point2f& mouth_r = st->ema_pts[1];
    const cv::Point2f& nose = st->ema_pts[2];

    for (int i = 0; i < 3; ++i) {
        out_result->smoothed_anchors_px[i * 2] = st->ema_pts[i].x;
        out_result->smoothed_anchors_px[i * 2 + 1] = st->ema_pts[i].y;
    }

    // Sample median valid Z16 depth at each anchor (strictly within slab)
    if (have_z16) {
        for (int i = 0; i < 3; ++i) {
            out_result->anchor_z_m[i] = median_valid_depth_m(
                z16,
                depth_scale,
                static_cast<int>(std::lround(st->ema_pts[i].x)),
                static_cast<int>(std::lround(st->ema_pts[i].y)),
                cfg.slab_min_m,
                cfg.slab_max_m,
                3
            );
        }
    }

    // 1. Closed-form 3-point 4-DOF similarity baseline (pure 2D)
    double a2d = 1.0, b2d = 0.0, tx2d = 0.0, ty2d = 0.0;
    const bool have_2d = solve_similarity_2d_exact(st->ema_pts, kMeanLowerFace, a2d, b2d, tx2d, ty2d);
    if (have_2d) {
        out_result->scale_2d = static_cast<float>(std::hypot(a2d, b2d));
        out_result->roll_deg = static_cast<float>(std::atan2(b2d, a2d) * 180.0 / CV_PI);
        const double crop_x0 = static_cast<double>(kMeanMouthCenter.x) - 48.0;
        const double crop_y0 = static_cast<double>(kMeanMouthCenter.y) - 48.0;
        warp_similarity_crop_96(rgb, a2d, b2d, tx2d - crop_x0, ty2d - crop_y0, roi_2d);
        out_result->has_2d_roi = 1;
    }

    // Compute in-plane mouth-chord basis (u_hat along mL->mR, v_hat pointing down)
    cv::Point2f chord = mouth_r - mouth_l;
    const float chord_len = static_cast<float>(std::hypot(chord.x, chord.y));
    const float W = std::max(24.0f, chord_len);
    cv::Point2f u_hat = (chord_len > 1e-3f) ? (chord * (1.0f / chord_len)) : cv::Point2f(1.0f, 0.0f);
    cv::Point2f v_hat(-u_hat.y, u_hat.x);
    if (v_hat.y < 0.0f) v_hat = -v_hat;
    const cv::Point2f mouth_mid = 0.5f * (mouth_l + mouth_r);

    // 2. Rigid lower-face plane fitting (cheeks + chin + upper-lip-base; excludes open mouth cavity & nose tip)
    const bool have_intr = (intrinsics != nullptr && intrinsics->fx > 1.0f && intrinsics->fy > 1.0f);
    bool fresh_plane = false;
    if (have_z16 && have_intr) {
        // Use a local ROI bounding box for fast mask rasterization
        const int bx0 = std::clamp(static_cast<int>(std::floor(mouth_mid.x - 1.55f * W)), 0, width - 1);
        const int bx1 = std::clamp(static_cast<int>(std::ceil(mouth_mid.x + 1.55f * W)), 0, width - 1);
        const int by0 = std::clamp(static_cast<int>(std::floor(std::min(nose.y, mouth_mid.y) - 0.55f * W)), 0, height - 1);
        const int by1 = std::clamp(static_cast<int>(std::ceil(mouth_mid.y + 1.35f * W)), 0, height - 1);

        if (bx1 > bx0 + 8 && by1 > by0 + 8) {
            const int bw = bx1 - bx0 + 1;
            const int bh = by1 - by0 + 1;
            cv::Mat skin_mask = cv::Mat::zeros(bh, bw, CV_8UC1);
            const cv::Point2f origin(static_cast<float>(bx0), static_cast<float>(by0));

            // Inclusion regions: left cheek, right cheek, chin, upper-lip-base / philtrum strip
            draw_oriented_ellipse(skin_mask, mouth_l - 0.42f * W * u_hat - 0.12f * W * v_hat - origin, u_hat, 0.32f * W, 0.42f * W, 255);
            draw_oriented_ellipse(skin_mask, mouth_r + 0.42f * W * u_hat - 0.12f * W * v_hat - origin, u_hat, 0.32f * W, 0.42f * W, 255);
            draw_oriented_ellipse(skin_mask, mouth_mid + 0.65f * W * v_hat - origin, u_hat, 0.58f * W, 0.34f * W, 255);
            draw_oriented_ellipse(skin_mask, mouth_mid - 0.28f * W * v_hat - origin, u_hat, 0.42f * W, 0.14f * W, 255);

            // Exclusion 1: open mouth & lips (dynamic outer-lip polygon dilated when 478 landmarks are available)
            if (num_landmarks > 415) {
                cv::Mat lip_mask = cv::Mat::zeros(bh, bw, CV_8UC1);
                std::vector<cv::Point> lip_poly;
                lip_poly.reserve(sizeof(kOuterLipIdx) / sizeof(kOuterLipIdx[0]));
                for (int idx : kOuterLipIdx) {
                    const cv::Point2f p = to_px(idx) - origin;
                    lip_poly.emplace_back(static_cast<int>(std::lround(p.x)), static_cast<int>(std::lround(p.y)));
                }
                std::vector<std::vector<cv::Point>> polys = {lip_poly};
                cv::fillPoly(lip_mask, polys, cv::Scalar(255));
                const int dil_r = std::max(6, static_cast<int>(std::lround(0.16f * W)));
                const int dil_k = 2 * dil_r + 1;
                cv::Mat kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(dil_k, dil_k));
                cv::dilate(lip_mask, lip_mask, kernel);
                skin_mask.setTo(cv::Scalar(0), lip_mask);
            } else {
                draw_oriented_ellipse(skin_mask, mouth_mid - origin, u_hat, 0.62f * W, 0.44f * W, 0);
            }

            // Exclusion 2: protruding nose tip
            const int nose_r = std::max(10, static_cast<int>(std::lround(0.42f * W)));
            const cv::Point nose_local(
                static_cast<int>(std::lround(nose.x - origin.x)),
                static_cast<int>(std::lround(nose.y - origin.y))
            );
            cv::circle(skin_mask, nose_local, nose_r, cv::Scalar(0), cv::FILLED);

            if (out_plane_sample_mask_opt) {
                cv::Mat full_mask(height, width, CV_8UC1, out_plane_sample_mask_opt);
                skin_mask.copyTo(full_mask(cv::Rect(bx0, by0, bw, bh)));
            }

            const float fx = intrinsics->fx;
            const float fy = intrinsics->fy;
            const float ppx = intrinsics->ppx;
            const float ppy = intrinsics->ppy;
            const int step = std::max(2, std::min(bw, bh) / 28);

            std::vector<cv::Vec3f> raw_pts3d;
            std::vector<float> z_vals;
            raw_pts3d.reserve(1024);
            z_vals.reserve(1024);

            for (int ly = 0; ly < bh; ly += step) {
                const uint8_t* mrow = skin_mask.ptr<uint8_t>(ly);
                const int v = by0 + ly;
                const uint16_t* zrow = z16.ptr<uint16_t>(v);
                for (int lx = 0; lx < bw; lx += step) {
                    if (mrow[lx] == 0) continue;
                    const int u = bx0 + lx;
                    float z = 0.0f;
                    if (!is_valid_slab_depth(zrow[u], depth_scale, cfg.slab_min_m, cfg.slab_max_m, z)) continue;
                    raw_pts3d.emplace_back(
                        (static_cast<float>(u) - ppx) * z / fx,
                        (static_cast<float>(v) - ppy) * z / fy,
                        z
                    );
                    z_vals.push_back(z);
                }
            }

            if (raw_pts3d.size() >= 24) {
                // Pass 1: median Z band rejection (+/- 6 cm)
                std::nth_element(z_vals.begin(), z_vals.begin() + z_vals.size() / 2, z_vals.end());
                const float z_med = z_vals[z_vals.size() / 2];

                std::vector<cv::Vec3f> pass1;
                pass1.reserve(raw_pts3d.size());
                for (const auto& p : raw_pts3d) {
                    if (std::fabs(p[2] - z_med) <= 0.06f) {
                        pass1.push_back(p);
                    }
                }

                if (pass1.size() >= 24) {
                    cv::Vec3f mean0;
                    cv::Vec3f n0 = fit_plane_normal_svd(pass1, mean0);
                    if (cv::norm(n0) > 0.5f) {
                        // Pass 2: orthogonal plane distance trimming (<= 15 mm)
                        std::vector<cv::Vec3f> inliers;
                        inliers.reserve(pass1.size());
                        for (const auto& p : pass1) {
                            const float dist = std::fabs((p - mean0).dot(n0));
                            if (dist <= 0.015f) {
                                inliers.push_back(p);
                            }
                        }

                        if (inliers.size() >= 20) {
                            cv::Vec3f mean1;
                            cv::Vec3f n1 = fit_plane_normal_svd(inliers, mean1);
                            if (cv::norm(n1) > 0.5f) {
                                if (!st->plane_init) {
                                    st->ema_normal = n1;
                                    st->ema_plane_center = mean1;
                                    st->plane_init = true;
                                } else {
                                    const float palpha = ema_alpha(dt_sec, cfg.plane_ema_tau_sec);
                                    st->ema_normal = palpha * n1 + (1.0f - palpha) * st->ema_normal;
                                    const float elen = static_cast<float>(cv::norm(st->ema_normal));
                                    if (elen > 1e-6f) st->ema_normal *= (1.0f / elen);
                                    if (st->ema_normal[2] > 0.0f) st->ema_normal = -st->ema_normal;
                                    st->ema_plane_center = palpha * mean1 + (1.0f - palpha) * st->ema_plane_center;
                                }
                                st->plane_age_sec = 0.0f;
                                st->last_inlier_count = static_cast<int>(inliers.size());
                                fresh_plane = true;
                                const float raw_yaw = std::atan2(n1[0], -n1[2]) * kRadToDeg;
                                const float raw_pitch = std::atan2(-n1[1], -n1[2]) * kRadToDeg;
                                out_result->pose_ok = (std::fabs(raw_yaw) <= cfg.max_yaw_deg) &&
                                                      (std::fabs(raw_pitch) <= cfg.max_pitch_deg) ? 1 : 0;
                            }
                        }
                    }
                }
            }
        }
    }

    if (!fresh_plane && st->plane_init) {
        st->plane_age_sec += std::max(0.0f, dt_sec);
        if (st->plane_age_sec > cfg.plane_hold_grace_sec) {
            st->plane_init = false;
            st->last_inlier_count = 0;
        }
    }

    const bool have_active_plane = st->plane_init && (st->plane_age_sec <= cfg.plane_hold_grace_sec);
    if (have_active_plane) {
        out_result->has_pose = 1;
        out_result->plane_inlier_count = st->last_inlier_count;
        out_result->plane_center_z_m = st->ema_plane_center[2];
        out_result->plane_normal[0] = st->ema_normal[0];
        out_result->plane_normal[1] = st->ema_normal[1];
        out_result->plane_normal[2] = st->ema_normal[2];
        out_result->yaw_deg = std::atan2(st->ema_normal[0], -st->ema_normal[2]) * kRadToDeg;
        out_result->pitch_deg = std::atan2(-st->ema_normal[1], -st->ema_normal[2]) * kRadToDeg;
        const bool ema_ok = (std::fabs(out_result->yaw_deg) <= cfg.max_yaw_deg) &&
                            (std::fabs(out_result->pitch_deg) <= cfg.max_pitch_deg);
        out_result->pose_ok = fresh_plane ? (out_result->pose_ok && ema_ok ? 1 : 0) : (ema_ok ? 1 : 0);
    }

    // 3. 3D Planar Homography Frontalization (110 mm x 110 mm -> 96x96)
    bool produced_primary = false;
    const cv::Point2f mouth_center_px = mouth_mid + 0.0162f * W * v_hat;

    if (have_active_plane && have_intr) {
        const float fx = intrinsics->fx;
        const float fy = intrinsics->fy;
        const float ppx = intrinsics->ppx;
        const float ppy = intrinsics->ppy;
        const cv::Vec3f& n = st->ema_normal;
        const float d = n.dot(st->ema_plane_center);

        auto intersect_ray = [&](const cv::Point2f& px, cv::Vec3f& out_pt) -> bool {
            const cv::Vec3f r((px.x - ppx) / fx, (px.y - ppy) / fy, 1.0f);
            const float denom = n.dot(r);
            if (denom >= -0.1f) return false;
            const float t = d / denom;
            if (!std::isfinite(t) || t < 0.05f || t > 5.0f) return false;
            out_pt = r * t;
            return true;
        };

        cv::Vec3f M_L, M_R, C;
        if (d < -0.05f &&
            intersect_ray(mouth_l, M_L) &&
            intersect_ray(mouth_r, M_R) &&
            intersect_ray(mouth_center_px, C)) {
            cv::Vec3f vx = M_R - M_L;
            vx -= vx.dot(n) * n;
            const float vx_len = static_cast<float>(cv::norm(vx));
            if (vx_len > 1e-4f) {
                const cv::Vec3f ex = vx * (1.0f / vx_len);
                cv::Vec3f ey = ex.cross(n); // (1,0,0) x (0,0,-1) = (0,1,0) image down
                const float ey_len = static_cast<float>(cv::norm(ey));
                if (ey_len > 1e-4f) {
                    ey *= (1.0f / ey_len);
                    const float half_s = cfg.metric_crop_size_m * 0.5f;
                    const std::array<cv::Vec3f, 4> corners3d = {
                        C - half_s * ex - half_s * ey, // TL
                        C + half_s * ex - half_s * ey, // TR
                        C + half_s * ex + half_s * ey, // BR
                        C - half_s * ex + half_s * ey, // BL
                    };

                    std::array<cv::Point2f, 4> src_quad;
                    bool quad_ok = true;
                    for (int i = 0; i < 4; ++i) {
                        if (corners3d[i][2] <= 0.05f) {
                            quad_ok = false;
                            break;
                        }
                        src_quad[i] = cv::Point2f(
                            fx * corners3d[i][0] / corners3d[i][2] + ppx,
                            fy * corners3d[i][1] / corners3d[i][2] + ppy
                        );
                        if (!std::isfinite(src_quad[i].x) || !std::isfinite(src_quad[i].y)) {
                            quad_ok = false;
                            break;
                        }
                    }

                    if (quad_ok && quad_signed_area(src_quad) > 100.0f) {
                        const std::array<cv::Point2f, 4> dst_quad = {
                            cv::Point2f(-0.5f, -0.5f),
                            cv::Point2f(95.5f, -0.5f),
                            cv::Point2f(95.5f, 95.5f),
                            cv::Point2f(-0.5f, 95.5f),
                        };
                        cv::Mat H = cv::getPerspectiveTransform(src_quad.data(), dst_quad.data());
                        if (!H.empty()) {
                            cv::Mat warped_rgb;
                            cv::warpPerspective(rgb, warped_rgb, H, cv::Size(96, 96), cv::INTER_LINEAR, cv::BORDER_REPLICATE);
                            cv::Mat warped_gray(96, 96, CV_8UC1, roi_primary);
                            cv::cvtColor(warped_rgb, warped_gray, cv::COLOR_RGB2GRAY);

                            const float top_w = static_cast<float>(cv::norm(src_quad[1] - src_quad[0]));
                            const float bot_w = static_cast<float>(cv::norm(src_quad[2] - src_quad[3]));
                            const float avg_w = 0.5f * (top_w + bot_w);
                            out_result->scale_3d = (avg_w > 1e-3f) ? (96.0f / avg_w) : 0.0f;
                            for (int i = 0; i < 4; ++i) {
                                out_result->quad_3d_px[i * 2] = src_quad[i].x;
                                out_result->quad_3d_px[i * 2 + 1] = src_quad[i].y;
                            }
                            out_result->has_quad_3d = 1;
                            out_result->warp_mode = AVSR_WARP_HOMOGRAPHY_3D;
                            produced_primary = true;
                        }
                    }
                }
            }
        }
    }

    // 4. Fallback A: Z16 metric-scale-stabilized 2D similarity
    if (!produced_primary && have_intr) {
        std::vector<float> valid_az;
        for (int i = 0; i < 3; ++i) {
            if (out_result->anchor_z_m[i] >= cfg.slab_min_m && out_result->anchor_z_m[i] <= cfg.slab_max_m) {
                valid_az.push_back(out_result->anchor_z_m[i]);
            }
        }
        if (!valid_az.empty()) {
            std::nth_element(valid_az.begin(), valid_az.begin() + valid_az.size() / 2, valid_az.end());
            const float z_anchor = valid_az[valid_az.size() / 2];
            const double s_metric = (96.0 / static_cast<double>(cfg.metric_crop_size_m)) *
                                    (static_cast<double>(z_anchor) / static_cast<double>(intrinsics->fx));
            const double theta = std::atan2(static_cast<double>(u_hat.y), static_cast<double>(u_hat.x));
            // Map image mouth_center_px -> canvas center (47.5, 47.5) with rotation -theta
            const double a = s_metric * std::cos(-theta);
            const double b = s_metric * std::sin(-theta);
            const double tx = 47.5 - (a * mouth_center_px.x - b * mouth_center_px.y);
            const double ty = 47.5 - (b * mouth_center_px.x + a * mouth_center_px.y);
            warp_similarity_crop_96(rgb, a, b, tx, ty, roi_primary);
            out_result->scale_3d = static_cast<float>(s_metric);
            out_result->warp_mode = AVSR_WARP_METRIC_SCALE_2D;
            produced_primary = true;
        }
    }

    // 5. Fallback B: pure 2D closed-form similarity
    if (!produced_primary && out_result->has_2d_roi) {
        std::memcpy(roi_primary, roi_2d, sizeof(roi_primary_buf));
        out_result->scale_3d = out_result->scale_2d;
        out_result->warp_mode = AVSR_WARP_SIMILARITY_2D;
        produced_primary = true;
    }

    if (!produced_primary) {
        return 0;
    }

    if (out_tensor_88x88_opt) {
        compute_normalized_tensor(roi_primary, cfg.norm_mean, cfg.norm_std, out_tensor_88x88_opt);
    }
    out_result->has_roi = 1;
    return 1;
}

} // extern "C"
