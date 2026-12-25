#include "rs_opencv_bridge.h"

#include <librealsense2/rs.hpp>
#include <opencv2/calib3d.hpp>
#include <opencv2/core.hpp>
#include <opencv2/highgui.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr const char* kWindowName = "D435i AVSR Spike (Swift + MediaPipe 1.5 + OpenCV C++)";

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

// MediaPipe FaceLandmarker 478-pt indices for lower-face anchors (no eyes/brow)
constexpr int kMpMouthA = 61;
constexpr int kMpMouthB = 291;
constexpr int kMpNoseTip = 4;

// MediaPipe FaceLandmarker outer & inner lip contours
constexpr int kOuterLipIdx[] = {61, 185, 40, 39, 37, 0, 267, 269, 270, 409, 291, 375, 321, 405, 314, 17, 84, 181, 91, 146};
constexpr int kInnerLipIdx[] = {78, 191, 80, 81, 82, 13, 312, 311, 310, 415, 308, 324, 318, 402, 317, 14, 87, 178, 88, 95};

// Depth slab (meters) — comfortably above D435 848x480 MinZ (19.5 cm)
constexpr float kSlabMinM = 0.25f;
constexpr float kSlabMaxM = 0.75f;
constexpr float kDisplayMaxM = 1.50f;
constexpr float kAnchorEmaAlpha = 0.45f;
constexpr float kNormalEmaAlpha = 0.25f;
constexpr float kPoseGateMaxDeg = 25.0f;

// Mouth blendshapes highlighted in the UI
const std::vector<std::string> kKeyBlendshapes = {
    "jawOpen",
    "mouthPucker",
    "mouthFunnel",
    "mouthClose",
    "mouthSmileLeft",
    "mouthSmileRight",
};

void write_err(char* buf, int len, const std::string& msg) {
    if (!buf || len <= 0) return;
    std::snprintf(buf, static_cast<size_t>(len), "%s", msg.c_str());
}

std::string domain_label(int d) {
    switch (d) {
        case 0: return "HARDWARE_CLOCK";
        case 1: return "SYSTEM_TIME";
        case 2: return "GLOBAL_TIME";
        default: return "UNKNOWN";
    }
}

int to_domain_code(rs2_timestamp_domain d) {
    switch (d) {
        case RS2_TIMESTAMP_DOMAIN_HARDWARE_CLOCK: return 0;
        case RS2_TIMESTAMP_DOMAIN_SYSTEM_TIME: return 1;
        case RS2_TIMESTAMP_DOMAIN_GLOBAL_TIME: return 2;
        default: return -1;
    }
}

float median_valid_depth_m(const cv::Mat& z16, float depth_scale, int cx, int cy, int half = 3) {
    std::vector<uint16_t> vals;
    vals.reserve((2 * half + 1) * (2 * half + 1));
    const int x0 = std::max(0, cx - half);
    const int x1 = std::min(z16.cols - 1, cx + half);
    const int y0 = std::max(0, cy - half);
    const int y1 = std::min(z16.rows - 1, cy + half);
    for (int y = y0; y <= y1; ++y) {
        const uint16_t* row = z16.ptr<uint16_t>(y);
        for (int x = x0; x <= x1; ++x) {
            if (row[x] > 0) vals.push_back(row[x]);
        }
    }
    if (vals.empty()) return 0.0f;
    std::nth_element(vals.begin(), vals.begin() + vals.size() / 2, vals.end());
    return static_cast<float>(vals[vals.size() / 2]) * depth_scale;
}

std::string timestamp_tag() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_r(&t, &tm);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y%m%d_%H%M%S");
    return oss.str();
}

} // namespace

struct RSCaptureHandle {
    rs2::pipeline pipeline;
    rs2::align align{RS2_STREAM_COLOR};
    rs2::sensor depth_sensor;
    rs2::sensor motion_sensor;
    bool motion_active = false;
    float depth_scale = 0.001f;
    int emitter_enabled = 0;

    // UI toggles
    bool show_mesh = true;
    bool slab_mask_enabled = true;

    // Last grabbed frames (kept alive between grab and process_and_show)
    rs2::video_frame last_rgb{rs2::frame{}};
    rs2::depth_frame last_depth{rs2::frame{}};
    int last_domain = -1;
    double last_ts_ms = 0.0;
    std::vector<uint8_t> rgba_buf;

    // IMU state protected by mutex
    std::mutex imu_mtx;
    bool imu_valid = false;
    float ax = 0, ay = 0, az = 0;
    float gx = 0, gy = 0, gz = 0;
    int imu_count = 0;

    // Color camera intrinsics (for Z16 3D back-projection & plane-normal pose gate)
    bool have_intrinsics = false;
    rs2_intrinsics color_intrinsics{};

    // Causal EMA for 3 lower-face anchor points & 3D plane normal
    bool ema_init = false;
    std::array<cv::Point2f, 3> ema_pts{};
    bool normal_init = false;
    cv::Vec3f ema_normal{0.0f, 0.0f, -1.0f};

    // FPS tracking
    std::chrono::steady_clock::time_point fps_t0 = std::chrono::steady_clock::now();
    int fps_frames = 0;
    float fps = 0.0f;

    // Last raw clean 96x96 grayscale ROI (for saving)
    cv::Mat last_mouth_gray;
    std::string status_banner;
    std::chrono::steady_clock::time_point banner_until{};
};

extern "C" {

RSCaptureHandle* rs_cv_create(
    int color_w, int color_h,
    int depth_w, int depth_h,
    int fps,
    int emitter_enabled,
    char* err_buf, int err_len
) {
    try {
        auto* h = new RSCaptureHandle();
        rs2::config cfg;
        cfg.enable_stream(RS2_STREAM_COLOR, color_w, color_h, RS2_FORMAT_RGB8, fps);
        cfg.enable_stream(RS2_STREAM_DEPTH, depth_w, depth_h, RS2_FORMAT_Z16, fps);

        auto profile = h->pipeline.start(cfg);
        auto dev = profile.get_device();

        h->depth_sensor = dev.first<rs2::depth_sensor>();
        h->depth_scale = h->depth_sensor.as<rs2::depth_sensor>().get_depth_scale();

        h->emitter_enabled = emitter_enabled ? 1 : 0;
        if (h->depth_sensor.supports(RS2_OPTION_EMITTER_ENABLED)) {
            h->depth_sensor.set_option(RS2_OPTION_EMITTER_ENABLED, static_cast<float>(h->emitter_enabled));
        }

        // Enable color auto-exposure / white balance so RGB isn't underexposed
        try {
            auto color_sensor = dev.first<rs2::color_sensor>();
            if (color_sensor.supports(RS2_OPTION_ENABLE_AUTO_EXPOSURE))
                color_sensor.set_option(RS2_OPTION_ENABLE_AUTO_EXPOSURE, 1.0f);
            if (color_sensor.supports(RS2_OPTION_ENABLE_AUTO_WHITE_BALANCE))
                color_sensor.set_option(RS2_OPTION_ENABLE_AUTO_WHITE_BALANCE, 1.0f);
        } catch (const std::exception&) {}

        // Open motion sensor directly on the active device (no second rs2::pipeline!)
        try {
            h->motion_sensor = dev.first<rs2::motion_sensor>();
            auto profiles = h->motion_sensor.get_stream_profiles();
            std::vector<rs2::stream_profile> selected;
            auto pick = [&](rs2_stream st) {
                rs2::stream_profile fallback;
                for (auto& p : profiles) {
                    if (p.stream_type() != st) continue;
                    if (p.is_default()) {
                        selected.push_back(p);
                        return;
                    }
                    if (!fallback) fallback = p;
                }
                if (fallback) selected.push_back(fallback);
            };
            pick(RS2_STREAM_ACCEL);
            pick(RS2_STREAM_GYRO);
            if (!selected.empty()) {
                h->motion_sensor.open(selected);
                h->motion_sensor.start([h](rs2::frame f) {
                    auto st = f.get_profile().stream_type();
                    if (st != RS2_STREAM_ACCEL && st != RS2_STREAM_GYRO) return;
                    auto d = f.as<rs2::motion_frame>().get_motion_data();
                    std::lock_guard<std::mutex> lk(h->imu_mtx);
                    if (st == RS2_STREAM_ACCEL) {
                        h->ax = d.x; h->ay = d.y; h->az = d.z;
                    } else {
                        h->gx = d.x; h->gy = d.y; h->gz = d.z;
                    }
                    h->imu_valid = true;
                    h->imu_count++;
                });
                h->motion_active = true;
            }
        } catch (const std::exception&) {
            h->motion_active = false;
        }

        cv::namedWindow(kWindowName, cv::WINDOW_AUTOSIZE);
        return h;
    } catch (const std::exception& e) {
        write_err(err_buf, err_len, e.what());
        return nullptr;
    }
}

int rs_cv_grab_frame(
    RSCaptureHandle* h,
    RSFrameView* out_frame,
    int timeout_ms,
    char* err_buf, int err_len
) {
    if (!h || !out_frame) return -1;
    try {
        rs2::frameset frames = h->pipeline.wait_for_frames(static_cast<unsigned int>(timeout_ms));
        frames = h->align.process(frames);

        auto color = frames.get_color_frame();
        auto depth = frames.get_depth_frame();
        if (!color || !depth) return 1;

        h->last_rgb = color;
        h->last_depth = depth;
        h->last_domain = to_domain_code(color.get_frame_timestamp_domain());
        h->last_ts_ms = color.get_timestamp();
        if (!h->have_intrinsics) {
            auto vsp = color.get_profile().as<rs2::video_stream_profile>();
            h->color_intrinsics = vsp.get_intrinsics();
            h->have_intrinsics = true;
        }

        const int w = color.get_width();
        const int ht = color.get_height();
        const int stride = color.get_stride_in_bytes();
        const uint8_t* rgb = static_cast<const uint8_t*>(color.get_data());

        out_frame->rgb_data = rgb;
        out_frame->width = w;
        out_frame->height = ht;
        out_frame->stride = stride;
        out_frame->timestamp_ms = h->last_ts_ms;
        out_frame->timestamp_domain = h->last_domain;
        out_frame->depth_scale = h->depth_scale;
        out_frame->emitter_enabled = h->emitter_enabled;

        {
            std::lock_guard<std::mutex> lk(h->imu_mtx);
            out_frame->imu_valid = h->imu_valid ? 1 : 0;
            out_frame->ax = h->ax; out_frame->ay = h->ay; out_frame->az = h->az;
            out_frame->gx = h->gx; out_frame->gy = h->gy; out_frame->gz = h->gz;
            out_frame->imu_count = h->imu_count;
        }
        return 0;
    } catch (const rs2::error& e) {
        std::string msg = e.what();
        if (msg.find("Frame didn't arrive") != std::string::npos) return 1;
        write_err(err_buf, err_len, msg);
        return -1;
    } catch (const std::exception& e) {
        write_err(err_buf, err_len, e.what());
        return -1;
    }
}

int rs_cv_process_and_show(
    RSCaptureHandle* h,
    const RSLandmark2D* landmarks, int num_landmarks,
    const RSBlendshape* blendshapes, int num_blendshapes,
    int* out_key
) {
    if (!h || !h->last_rgb || !h->last_depth) return 0;

    // Update FPS
    h->fps_frames++;
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - h->fps_t0).count();
    if (dt >= 0.5f) {
        h->fps = static_cast<float>(h->fps_frames) / dt;
        h->fps_frames = 0;
        h->fps_t0 = now;
    }

    const int w = h->last_rgb.get_width();
    const int ht = h->last_rgb.get_height();
    const int rgb_stride = h->last_rgb.get_stride_in_bytes();
    cv::Mat rgb(ht, w, CV_8UC3, const_cast<void*>(h->last_rgb.get_data()), static_cast<size_t>(rgb_stride));
    cv::Mat bgr;
    cv::cvtColor(rgb, bgr, cv::COLOR_RGB2BGR);

    cv::Mat z16(h->last_depth.get_height(), h->last_depth.get_width(), CV_16UC1,
                const_cast<void*>(h->last_depth.get_data()));

    // Build depth visualization + foreground slab mask (0.25-0.75 m, non-zero)
    cv::Mat depth_m;
    z16.convertTo(depth_m, CV_32F, h->depth_scale);
    cv::Mat valid = (z16 > 0);
    cv::Mat slab_mask = valid & (depth_m >= kSlabMinM) & (depth_m <= kSlabMaxM);

    cv::Mat depth_u8;
    cv::Mat clipped;
    cv::min(depth_m, kDisplayMaxM, clipped);
    clipped.convertTo(depth_u8, CV_8U, 255.0 / kDisplayMaxM);
    cv::Mat depth_vis;
    cv::applyColorMap(depth_u8, depth_vis, cv::COLORMAP_TURBO);
    depth_vis.setTo(cv::Scalar(0, 0, 0), ~valid);
    if (h->slab_mask_enabled) {
        cv::Mat outside = valid & ~slab_mask;
        cv::Mat dim;
        depth_vis.convertTo(dim, -1, 0.25, 0);
        dim.copyTo(depth_vis, outside);
    }

    // Track 3 lower-face anchors & compute 4-DOF similarity AVSR 96x96 grayscale ROI
    cv::Mat mouth_display(288, 288, CV_8UC3, cv::Scalar(24, 28, 34));
    bool have_roi = false;
    bool have_pose = false;
    bool pose_ok = false;
    float yaw_deg = 0.0f;
    float plane_pitch_deg = 0.0f;
    float anchor_z[3] = {0.0f, 0.0f, 0.0f};
    float scale_est = 0.0f;
    float roll_deg = 0.0f;

    if (landmarks && num_landmarks >= 292) {
        auto to_px = [&](int idx) -> cv::Point2f {
            return cv::Point2f(landmarks[idx].x * static_cast<float>(w),
                               landmarks[idx].y * static_cast<float>(ht));
        };

        cv::Point2f m_a = to_px(kMpMouthA);
        cv::Point2f m_b = to_px(kMpMouthB);
        // Sort by viewer X so index 0 is always viewer-left regardless of mirroring
        cv::Point2f mouth_l = (m_a.x <= m_b.x) ? m_a : m_b;
        cv::Point2f mouth_r = (m_a.x <= m_b.x) ? m_b : m_a;
        cv::Point2f nose = to_px(kMpNoseTip);

        std::array<cv::Point2f, 3> raw_pts = {mouth_l, mouth_r, nose};
        if (!h->ema_init) {
            h->ema_pts = raw_pts;
            h->ema_init = true;
        } else {
            for (int i = 0; i < 3; ++i) {
                h->ema_pts[i].x = kAnchorEmaAlpha * raw_pts[i].x + (1.0f - kAnchorEmaAlpha) * h->ema_pts[i].x;
                h->ema_pts[i].y = kAnchorEmaAlpha * raw_pts[i].y + (1.0f - kAnchorEmaAlpha) * h->ema_pts[i].y;
            }
        }

        // Sample median valid Z16 depth at each anchor
        for (int i = 0; i < 3; ++i) {
            anchor_z[i] = median_valid_depth_m(z16, h->depth_scale,
                                               static_cast<int>(std::lround(h->ema_pts[i].x)),
                                               static_cast<int>(std::lround(h->ema_pts[i].y)), 3);
        }

        // 3D plane-normal pose gate from valid Z16 slab points around lower face
        if (h->have_intrinsics && h->color_intrinsics.fx > 1.0f && h->color_intrinsics.fy > 1.0f) {
            const float min_x = std::min({h->ema_pts[0].x, h->ema_pts[1].x, h->ema_pts[2].x});
            const float max_x = std::max({h->ema_pts[0].x, h->ema_pts[1].x, h->ema_pts[2].x});
            const float min_y = std::min({h->ema_pts[0].y, h->ema_pts[1].y, h->ema_pts[2].y});
            const float max_y = std::max({h->ema_pts[0].y, h->ema_pts[1].y, h->ema_pts[2].y});
            const int pad_x = static_cast<int>(std::max(16.0f, (max_x - min_x) * 0.35f));
            const int pad_y = static_cast<int>(std::max(16.0f, (max_y - min_y) * 0.55f));

            const int gx0 = std::clamp(static_cast<int>(min_x) - pad_x, 0, z16.cols - 1);
            const int gx1 = std::clamp(static_cast<int>(max_x) + pad_x, 0, z16.cols - 1);
            const int gy0 = std::clamp(static_cast<int>(min_y) - pad_y / 2, 0, z16.rows - 1);
            const int gy1 = std::clamp(static_cast<int>(max_y) + pad_y, 0, z16.rows - 1);

            const int step = std::max(2, std::min(gx1 - gx0, gy1 - gy0) / 14);
            std::vector<cv::Vec3f> pts3d;
            pts3d.reserve(400);
            const float fx = h->color_intrinsics.fx;
            const float fy = h->color_intrinsics.fy;
            const float ppx = h->color_intrinsics.ppx;
            const float ppy = h->color_intrinsics.ppy;

            for (int v = gy0; v <= gy1; v += step) {
                const uint16_t* row = z16.ptr<uint16_t>(v);
                for (int u = gx0; u <= gx1; u += step) {
                    const uint16_t raw = row[u];
                    if (raw == 0) continue;
                    const float z = static_cast<float>(raw) * h->depth_scale;
                    if (z < kSlabMinM || z > kSlabMaxM) continue;
                    pts3d.emplace_back((static_cast<float>(u) - ppx) * z / fx,
                                       (static_cast<float>(v) - ppy) * z / fy,
                                       z);
                }
            }

            if (pts3d.size() >= 24) {
                cv::Vec3f mean(0.0f, 0.0f, 0.0f);
                for (const auto& p : pts3d) mean += p;
                mean *= (1.0f / static_cast<float>(pts3d.size()));

                cv::Mat cov = cv::Mat::zeros(3, 3, CV_32F);
                for (const auto& p : pts3d) {
                    cv::Vec3f d = p - mean;
                    for (int r = 0; r < 3; ++r)
                        for (int c = 0; c < 3; ++c)
                            cov.at<float>(r, c) += d[r] * d[c];
                }

                cv::Mat svals, u_mat, vt_mat;
                cv::SVD::compute(cov, svals, u_mat, vt_mat);
                cv::Vec3f n(vt_mat.at<float>(2, 0), vt_mat.at<float>(2, 1), vt_mat.at<float>(2, 2));
                const float nlen = static_cast<float>(cv::norm(n));
                if (nlen > 1e-6f) {
                    n *= (1.0f / nlen);
                    // Orient normal toward the camera (negative Z)
                    if (n[2] > 0.0f) n = -n;

                    if (!h->normal_init) {
                        h->ema_normal = n;
                        h->normal_init = true;
                    } else {
                        h->ema_normal = kNormalEmaAlpha * n + (1.0f - kNormalEmaAlpha) * h->ema_normal;
                        const float elen = static_cast<float>(cv::norm(h->ema_normal));
                        if (elen > 1e-6f) h->ema_normal *= (1.0f / elen);
                    }

                    yaw_deg = std::atan2(h->ema_normal[0], -h->ema_normal[2]) * 180.0f / static_cast<float>(CV_PI);
                    plane_pitch_deg = std::atan2(-h->ema_normal[1], -h->ema_normal[2]) * 180.0f / static_cast<float>(CV_PI);
                    pose_ok = (std::fabs(yaw_deg) <= kPoseGateMaxDeg) && (std::fabs(plane_pitch_deg) <= kPoseGateMaxDeg);
                    have_pose = true;

                    // Draw 3D plane-normal arrow from nose tip
                    cv::Point nose_px(static_cast<int>(std::lround(h->ema_pts[2].x)),
                                      static_cast<int>(std::lround(h->ema_pts[2].y)));
                    cv::Point tip_px(nose_px.x + static_cast<int>(std::lround(h->ema_normal[0] * 110.0f)),
                                     nose_px.y + static_cast<int>(std::lround(h->ema_normal[1] * 110.0f)));
                    cv::arrowedLine(bgr, nose_px, tip_px,
                                    pose_ok ? cv::Scalar(90, 235, 150) : cv::Scalar(70, 90, 255),
                                    3, cv::LINE_AA, 0, 0.25);
                }
            }
        }

        // 4-DOF similarity transform (NOT full 6-DOF affine!) onto 20words_mean_face (256x256)
        std::vector<cv::Point2f> src(h->ema_pts.begin(), h->ema_pts.end());
        std::vector<cv::Point2f> dst(kMeanLowerFace.begin(), kMeanLowerFace.end());
        cv::Mat M = cv::estimateAffinePartial2D(src, dst, cv::noArray(), cv::LMEDS);
        if (!M.empty()) {
            double a = M.at<double>(0, 0);
            double b = M.at<double>(1, 0);
            scale_est = static_cast<float>(std::hypot(a, b));
            roll_deg = static_cast<float>(std::atan2(b, a) * 180.0 / CV_PI);

            cv::Mat aligned_rgb;
            cv::warpAffine(rgb, aligned_rgb, M, cv::Size(256, 256), cv::INTER_LINEAR, cv::BORDER_REPLICATE);
            cv::Mat aligned_gray;
            cv::cvtColor(aligned_rgb, aligned_gray, cv::COLOR_RGB2GRAY);

            // Crop 96x96 centered on canonical mean mouth center (129.313, 157.823)
            int rx = std::clamp(static_cast<int>(std::lround(kMeanMouthCenter.x - 48.0f)), 0, 256 - 96);
            int ry = std::clamp(static_cast<int>(std::lround(kMeanMouthCenter.y - 48.0f)), 0, 256 - 96);
            h->last_mouth_gray = aligned_gray(cv::Rect(rx, ry, 96, 96)).clone();
            have_roi = true;

            cv::Mat upscaled;
            cv::resize(h->last_mouth_gray, upscaled, cv::Size(288, 288), 0, 0, cv::INTER_NEAREST);
            cv::cvtColor(upscaled, mouth_display, cv::COLOR_GRAY2BGR);
            // Draw 88x88 inner crop guide (scaled 3x -> 12px margin each side)
            cv::rectangle(mouth_display, cv::Rect(12, 12, 264, 264), cv::Scalar(90, 235, 150), 2);
            cv::putText(mouth_display, "88x88 AVSR", cv::Point(18, 34),
                        cv::FONT_HERSHEY_SIMPLEX, 0.55, cv::Scalar(90, 235, 150), 1, cv::LINE_AA);
        }

        // Draw bold outer & inner lip contours so tracked lips stand out unmistakably
        if (num_landmarks > 415) {
            std::vector<cv::Point> outer_pts, inner_pts;
            outer_pts.reserve(sizeof(kOuterLipIdx) / sizeof(kOuterLipIdx[0]));
            inner_pts.reserve(sizeof(kInnerLipIdx) / sizeof(kInnerLipIdx[0]));
            for (int idx : kOuterLipIdx) {
                cv::Point2f p = to_px(idx);
                outer_pts.emplace_back(static_cast<int>(std::lround(p.x)), static_cast<int>(std::lround(p.y)));
            }
            for (int idx : kInnerLipIdx) {
                cv::Point2f p = to_px(idx);
                inner_pts.emplace_back(static_cast<int>(std::lround(p.x)), static_cast<int>(std::lround(p.y)));
            }
            cv::polylines(bgr, outer_pts, true, cv::Scalar(220, 60, 255), 3, cv::LINE_AA);
            cv::polylines(bgr, inner_pts, true, cv::Scalar(255, 235, 0), 2, cv::LINE_AA);
            cv::polylines(depth_vis, outer_pts, true, cv::Scalar(220, 60, 255), 2, cv::LINE_AA);
        }

        // Draw optional full 478-pt mesh on color panel
        if (h->show_mesh) {
            for (int i = 0; i < num_landmarks; ++i) {
                int px = static_cast<int>(std::lround(landmarks[i].x * w));
                int py = static_cast<int>(std::lround(landmarks[i].y * ht));
                if (px >= 0 && px < w && py >= 0 && py < ht) {
                    cv::circle(bgr, cv::Point(px, py), 1, cv::Scalar(200, 220, 255), -1);
                }
            }
        }

        // Highlight 3 visor-resilient lower-face anchors with metric depth labels
        const char* labels[3] = {"mL", "mR", "nose"};
        const cv::Scalar colors[3] = {
            cv::Scalar(0, 255, 160),
            cv::Scalar(0, 220, 255),
            cv::Scalar(255, 180, 60),
        };
        for (int i = 0; i < 3; ++i) {
            cv::Point pt(static_cast<int>(std::lround(h->ema_pts[i].x)),
                         static_cast<int>(std::lround(h->ema_pts[i].y)));
            cv::circle(bgr, pt, 7, colors[i], -1, cv::LINE_AA);
            cv::circle(bgr, pt, 9, cv::Scalar(0, 0, 0), 2, cv::LINE_AA);
            cv::circle(depth_vis, pt, 6, colors[i], -1, cv::LINE_AA);

            char txt[48];
            if (anchor_z[i] > 0.0f) {
                std::snprintf(txt, sizeof(txt), "%s %.1fcm", labels[i], anchor_z[i] * 100.0f);
            } else {
                std::snprintf(txt, sizeof(txt), "%s --", labels[i]);
            }
            cv::putText(bgr, txt, pt + cv::Point(10, -8),
                        cv::FONT_HERSHEY_SIMPLEX, 0.55, cv::Scalar(0, 0, 0), 3, cv::LINE_AA);
            cv::putText(bgr, txt, pt + cv::Point(10, -8),
                        cv::FONT_HERSHEY_SIMPLEX, 0.55, colors[i], 1, cv::LINE_AA);
        }
        cv::line(bgr,
                 cv::Point(static_cast<int>(h->ema_pts[0].x), static_cast<int>(h->ema_pts[0].y)),
                 cv::Point(static_cast<int>(h->ema_pts[1].x), static_cast<int>(h->ema_pts[1].y)),
                 cv::Scalar(90, 235, 150), 2, cv::LINE_AA);
    } else {
        h->ema_init = false;
        h->normal_init = false;
        cv::putText(mouth_display, "No face", cv::Point(95, 140),
                    cv::FONT_HERSHEY_SIMPLEX, 0.75, cv::Scalar(130, 140, 155), 2, cv::LINE_AA);
        cv::putText(mouth_display, "detected", cv::Point(92, 170),
                    cv::FONT_HERSHEY_SIMPLEX, 0.75, cv::Scalar(130, 140, 155), 2, cv::LINE_AA);
    }

    // Compose 3-panel canvas: [Color 640x360] [Depth Slab 640x360] | [Mouth 96->288 + HUD 360px]
    cv::Mat left_color, mid_depth;
    cv::resize(bgr, left_color, cv::Size(640, 360), 0, 0, cv::INTER_AREA);
    cv::resize(depth_vis, mid_depth, cv::Size(640, 360), 0, 0, cv::INTER_AREA);

    cv::Mat canvas(580, 1280, CV_8UC3, cv::Scalar(18, 22, 28));
    left_color.copyTo(canvas(cv::Rect(0, 0, 640, 360)));
    mid_depth.copyTo(canvas(cv::Rect(640, 0, 640, 360)));

    // Panel labels
    cv::putText(canvas, "RGB + MediaPipe 1.5 (61/291/4)", cv::Point(12, 26),
                cv::FONT_HERSHEY_SIMPLEX, 0.62, cv::Scalar(255, 255, 255), 2, cv::LINE_AA);
    cv::putText(canvas, h->slab_mask_enabled ? "Aligned Z16 Slab (0.25-0.75m)" : "Aligned Z16 Depth (full)",
                cv::Point(652, 26), cv::FONT_HERSHEY_SIMPLEX, 0.62, cv::Scalar(255, 255, 255), 2, cv::LINE_AA);

    // Bottom strip (y: 360..580): Left = 96x96 AVSR Mouth ROI, Center = Telemetry + IMU, Right = Blendshapes
    cv::Mat roi_small;
    cv::resize(mouth_display, roi_small, cv::Size(200, 200), 0, 0, cv::INTER_NEAREST);
    roi_small.copyTo(canvas(cv::Rect(14, 370, 200, 200)));
    cv::putText(canvas, "96x96 Gray", cv::Point(14, 386),
                cv::FONT_HERSHEY_SIMPLEX, 0.45, cv::Scalar(240, 240, 240), 1, cv::LINE_AA);

    // Snapshot IMU
    bool imu_ok = false;
    float ax = 0, ay = 0, az = 0, gx = 0, gy = 0, gz = 0;
    int imu_count = 0;
    {
        std::lock_guard<std::mutex> lk(h->imu_mtx);
        imu_ok = h->imu_valid;
        ax = h->ax; ay = h->ay; az = h->az;
        gx = h->gx; gy = h->gy; gz = h->gz;
        imu_count = h->imu_count;
    }

    char line[128];
    const int tx = 236;
    cv::putText(canvas, "NATIVE SPIKE (ZERO PYTHON)", cv::Point(tx, 392),
                cv::FONT_HERSHEY_SIMPLEX, 0.62, cv::Scalar(90, 235, 150), 2, cv::LINE_AA);

    std::snprintf(line, sizeof(line), "FPS:%4.1f | MP:%d pts | %s | Emit:%s",
                  h->fps, num_landmarks, domain_label(h->last_domain).c_str(), h->emitter_enabled ? "ON" : "OFF");
    cv::putText(canvas, line, cv::Point(tx, 424), cv::FONT_HERSHEY_SIMPLEX, 0.48,
                num_landmarks > 0 ? cv::Scalar(230, 235, 240) : cv::Scalar(80, 140, 255), 1, cv::LINE_AA);

    if (have_roi && have_pose) {
        std::snprintf(line, sizeof(line), "Warp s=%.3f r=%+.1f | Gate:%s yaw=%+.0f pitch=%+.0f",
                      scale_est, roll_deg, pose_ok ? "OK" : "OFF-AXIS", yaw_deg, plane_pitch_deg);
        cv::putText(canvas, line, cv::Point(tx, 452), cv::FONT_HERSHEY_SIMPLEX, 0.48,
                    pose_ok ? cv::Scalar(90, 235, 150) : cv::Scalar(70, 90, 255), 1, cv::LINE_AA);
    } else if (have_roi) {
        std::snprintf(line, sizeof(line), "Warp s=%.3f r=%+.1f noseZ=%.1fcm | Gate: no Z16",
                      scale_est, roll_deg, anchor_z[2] * 100.0f);
        cv::putText(canvas, line, cv::Point(tx, 452), cv::FONT_HERSHEY_SIMPLEX, 0.48,
                    cv::Scalar(255, 220, 120), 1, cv::LINE_AA);
    } else {
        std::snprintf(line, sizeof(line), "4-DOF Warp: waiting for lower-face anchors");
        cv::putText(canvas, line, cv::Point(tx, 452), cv::FONT_HERSHEY_SIMPLEX, 0.48,
                    cv::Scalar(255, 220, 120), 1, cv::LINE_AA);
    }

    if (imu_ok) {
        float pitch = std::atan2(-az, std::sqrt(ax * ax + ay * ay)) * 180.0f / static_cast<float>(CV_PI);
        float roll = std::atan2(ax, -ay) * 180.0f / static_cast<float>(CV_PI);
        std::snprintf(line, sizeof(line), "ACCEL: %+5.2f %+5.2f %+5.2f m/s2  (P:%+.1f R:%+.1f)",
                      ax, ay, az, pitch, roll);
        cv::putText(canvas, line, cv::Point(tx, 482), cv::FONT_HERSHEY_SIMPLEX, 0.48, cv::Scalar(210, 230, 255), 1, cv::LINE_AA);
        std::snprintf(line, sizeof(line), "GYRO : %+6.3f %+6.3f %+6.3f rad/s  (#%d)",
                      gx, gy, gz, imu_count);
        cv::putText(canvas, line, cv::Point(tx, 508), cv::FONT_HERSHEY_SIMPLEX, 0.48, cv::Scalar(210, 230, 255), 1, cv::LINE_AA);
    } else {
        cv::putText(canvas, "IMU  : waiting / unavailable", cv::Point(tx, 482),
                    cv::FONT_HERSHEY_SIMPLEX, 0.48, cv::Scalar(140, 145, 160), 1, cv::LINE_AA);
    }

    cv::putText(canvas, "Keys: [q/ESC] quit  [m] mesh  [s] slab  [e] emitter  [w] save 96x96 PNG",
                cv::Point(tx, 558), cv::FONT_HERSHEY_SIMPLEX, 0.46, cv::Scalar(155, 170, 185), 1, cv::LINE_AA);

    if (!h->status_banner.empty() && now < h->banner_until) {
        cv::putText(canvas, h->status_banner, cv::Point(tx, 534),
                    cv::FONT_HERSHEY_SIMPLEX, 0.48, cv::Scalar(90, 235, 150), 1, cv::LINE_AA);
    }

    // Blendshape bars (right side x: 860..1260)
    const int bx = 860;
    cv::putText(canvas, "MOUTH BLENDSHAPES", cv::Point(bx, 392),
                cv::FONT_HERSHEY_SIMPLEX, 0.56, cv::Scalar(255, 220, 120), 1, cv::LINE_AA);
    int by = 416;
    for (const auto& name : kKeyBlendshapes) {
        float score = 0.0f;
        for (int i = 0; i < num_blendshapes; ++i) {
            if (name == blendshapes[i].name) {
                score = std::clamp(blendshapes[i].score, 0.0f, 1.0f);
                break;
            }
        }
        cv::putText(canvas, name, cv::Point(bx, by + 12),
                    cv::FONT_HERSHEY_SIMPLEX, 0.44, cv::Scalar(220, 225, 230), 1, cv::LINE_AA);
        cv::Rect bg(bx + 150, by + 2, 200, 12);
        cv::rectangle(canvas, bg, cv::Scalar(48, 56, 68), -1);
        cv::rectangle(canvas, cv::Rect(bg.x, bg.y, static_cast<int>(bg.width * score), bg.height),
                      cv::Scalar(90, 235, 150), -1);
        char pct[16];
        std::snprintf(pct, sizeof(pct), "%.2f", score);
        cv::putText(canvas, pct, cv::Point(bx + 360, by + 12),
                    cv::FONT_HERSHEY_SIMPLEX, 0.42, cv::Scalar(200, 205, 210), 1, cv::LINE_AA);
        by += 26;
    }

    cv::imshow(kWindowName, canvas);
    int key = cv::waitKey(1) & 0xFF;
    if (out_key) *out_key = key;

    if (key == 'q' || key == 27) {
        return 1;
    } else if (key == 'm') {
        h->show_mesh = !h->show_mesh;
    } else if (key == 's') {
        h->slab_mask_enabled = !h->slab_mask_enabled;
    } else if (key == 'e') {
        h->emitter_enabled = h->emitter_enabled ? 0 : 1;
        if (h->depth_sensor.supports(RS2_OPTION_EMITTER_ENABLED)) {
            h->depth_sensor.set_option(RS2_OPTION_EMITTER_ENABLED, static_cast<float>(h->emitter_enabled));
        }
    } else if (key == 'w') {
        std::string ts = timestamp_tag();
        std::string frame_path = "spike_frame_" + ts + ".png";
        cv::imwrite(frame_path, canvas);
        if (!h->last_mouth_gray.empty()) {
            std::string mouth_path = "mouth_96x96_" + ts + ".png";
            cv::imwrite(mouth_path, h->last_mouth_gray);
            h->status_banner = "Saved " + mouth_path + " + " + frame_path;
        } else {
            h->status_banner = "Saved " + frame_path + " (no mouth ROI)";
        }
        h->banner_until = now + std::chrono::seconds(3);
    }

    return 0;
}

void rs_cv_destroy(RSCaptureHandle* h) {
    if (!h) return;
    if (h->motion_active) {
        try { h->motion_sensor.stop(); } catch (...) {}
        try { h->motion_sensor.close(); } catch (...) {}
    }
    try { h->pipeline.stop(); } catch (...) {}
    try { cv::destroyAllWindows(); } catch (...) {}
    delete h;
}

} // extern "C"
