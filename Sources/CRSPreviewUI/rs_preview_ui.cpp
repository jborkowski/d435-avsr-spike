#include "rs_preview_ui.h"

#include <opencv2/core.hpp>
#include <opencv2/highgui.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr float kDisplayMaxM = 1.50f;

constexpr int kOuterLipIdx[] = {
    61, 185, 40, 39, 37, 0, 267, 269, 270, 409,
    291, 375, 321, 405, 314, 17, 84, 181, 91, 146
};
constexpr int kInnerLipIdx[] = {
    78, 191, 80, 81, 82, 13, 312, 311, 310, 415,
    308, 324, 318, 402, 317, 14, 87, 178, 88, 95
};

const std::vector<std::string> kKeyBlendshapes = {
    "jawOpen",
    "mouthPucker",
    "mouthFunnel",
    "mouthClose",
    "mouthSmileLeft",
    "mouthSmileRight",
};

const char* domain_short(int d) {
    switch (d) {
        case 0: return "HW";
        case 1: return "SYS";
        case 2: return "GLOBAL";
        default: return "UNK";
    }
}

const char* warp_mode_label(int mode) {
    switch (mode) {
        case AVSR_WARP_HOMOGRAPHY_3D: return "3D-HOMO";
        case AVSR_WARP_METRIC_SCALE_2D: return "METRIC-2D";
        case AVSR_WARP_SIMILARITY_2D: return "SIM-2D";
        default: return "NONE";
    }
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

void draw_mouth_tile(
    cv::Mat& dst,
    const uint8_t* gray_96,
    bool has_roi,
    const char* title,
    const char* subtitle
) {
    cv::Mat tile(192, 192, CV_8UC3, cv::Scalar(24, 28, 34));
    if (has_roi && gray_96) {
        cv::Mat raw(96, 96, CV_8UC1, const_cast<uint8_t*>(gray_96));
        cv::Mat up;
        cv::resize(raw, up, cv::Size(192, 192), 0, 0, cv::INTER_NEAREST);
        cv::cvtColor(up, tile, cv::COLOR_GRAY2BGR);
        // 88x88 inner crop guide scaled 2x -> 8px margin
        cv::rectangle(tile, cv::Rect(8, 8, 176, 176), cv::Scalar(90, 235, 150), 2);
    } else {
        cv::putText(tile, "No ROI", cv::Point(58, 102),
                    cv::FONT_HERSHEY_SIMPLEX, 0.6, cv::Scalar(130, 140, 155), 1, cv::LINE_AA);
    }
    cv::putText(tile, title, cv::Point(10, 22), cv::FONT_HERSHEY_SIMPLEX, 0.44, cv::Scalar(0, 0, 0), 3, cv::LINE_AA);
    cv::putText(tile, title, cv::Point(10, 22), cv::FONT_HERSHEY_SIMPLEX, 0.44, cv::Scalar(240, 245, 250), 1, cv::LINE_AA);
    cv::putText(tile, subtitle, cv::Point(10, 180), cv::FONT_HERSHEY_SIMPLEX, 0.40, cv::Scalar(0, 0, 0), 3, cv::LINE_AA);
    cv::putText(tile, subtitle, cv::Point(10, 180), cv::FONT_HERSHEY_SIMPLEX, 0.40, cv::Scalar(90, 235, 150), 1, cv::LINE_AA);
    tile.copyTo(dst);
}

} // namespace

struct RSPreviewUI {
    std::string window_title;
    bool show_mesh = false;
    bool show_plane_mask = true;
    cv::Mat last_canvas;
    cv::Mat last_roi_3d;
    cv::Mat last_roi_2d;
    std::string status_banner;
    std::chrono::steady_clock::time_point banner_until{};
};

extern "C" {

RSPreviewUI* rs_preview_create(const char* window_title) {
    auto* ui = new RSPreviewUI();
    ui->window_title = window_title ? window_title : "D435i AVSR Mouth Pipeline";
    cv::namedWindow(ui->window_title, cv::WINDOW_AUTOSIZE);
    return ui;
}

int rs_preview_render(RSPreviewUI* ui, const RSPreviewInput* in) {
    if (!ui || !in || !in->rgb_data || in->width <= 0 || in->height <= 0) return -1;

    const int w = in->width;
    const int ht = in->height;
    const size_t rgb_step = (in->rgb_stride > 0) ? static_cast<size_t>(in->rgb_stride) : static_cast<size_t>(w * 3);
    cv::Mat rgb(ht, w, CV_8UC3, const_cast<uint8_t*>(in->rgb_data), rgb_step);
    cv::Mat bgr;
    cv::cvtColor(rgb, bgr, cv::COLOR_RGB2BGR);

    cv::Mat depth_vis(ht, w, CV_8UC3, cv::Scalar(16, 18, 22));
    if (in->z16_data && in->depth_scale > 0.0f) {
        const size_t z_step = (in->z16_stride_bytes > 0)
            ? static_cast<size_t>(in->z16_stride_bytes)
            : static_cast<size_t>(w) * sizeof(uint16_t);
        cv::Mat z16(ht, w, CV_16UC1, const_cast<uint16_t*>(in->z16_data), z_step);
        cv::Mat depth_m;
        z16.convertTo(depth_m, CV_32F, in->depth_scale);
        cv::Mat valid = (z16 > 0);
        cv::Mat slab_mask = valid & (depth_m >= in->slab_min_m) & (depth_m <= in->slab_max_m);

        cv::Mat clipped, depth_u8;
        cv::min(depth_m, kDisplayMaxM, clipped);
        clipped.convertTo(depth_u8, CV_8U, 255.0 / kDisplayMaxM);
        cv::applyColorMap(depth_u8, depth_vis, cv::COLORMAP_TURBO);
        depth_vis.setTo(cv::Scalar(0, 0, 0), ~valid);
        if (in->slab_gating_enabled) {
            cv::Mat outside = valid & ~slab_mask;
            cv::Mat dim;
            depth_vis.convertTo(dim, -1, 0.22, 0);
            dim.copyTo(depth_vis, outside);
        }
    }

    // Optional translucent cyan overlay for rigid cheek/chin plane sample mask
    if (ui->show_plane_mask && in->plane_sample_mask) {
        cv::Mat mask(ht, w, CV_8UC1, const_cast<uint8_t*>(in->plane_sample_mask));
        cv::Mat tinted;
        bgr.copyTo(tinted);
        tinted.setTo(cv::Scalar(235, 220, 40), mask);
        cv::addWeighted(tinted, 0.35, bgr, 0.65, 0.0, bgr);
    }

    const AvsrMouthResult* m = in->mouth;
    if (in->landmarks && in->num_landmarks > 0) {
        auto to_px = [&](int idx) -> cv::Point {
            return cv::Point(
                static_cast<int>(std::lround(in->landmarks[idx].x * static_cast<float>(w))),
                static_cast<int>(std::lround(in->landmarks[idx].y * static_cast<float>(ht)))
            );
        };

        if (in->num_landmarks > 415) {
            std::vector<cv::Point> outer_pts, inner_pts;
            for (int idx : kOuterLipIdx) outer_pts.push_back(to_px(idx));
            for (int idx : kInnerLipIdx) inner_pts.push_back(to_px(idx));
            cv::polylines(bgr, outer_pts, true, cv::Scalar(220, 60, 255), 2, cv::LINE_AA);
            cv::polylines(bgr, inner_pts, true, cv::Scalar(255, 235, 0), 1, cv::LINE_AA);
            cv::polylines(depth_vis, outer_pts, true, cv::Scalar(220, 60, 255), 2, cv::LINE_AA);
        }

        if (ui->show_mesh) {
            for (int i = 0; i < in->num_landmarks; ++i) {
                cv::Point p = to_px(i);
                if (p.x >= 0 && p.x < w && p.y >= 0 && p.y < ht) {
                    cv::circle(bgr, p, 1, cv::Scalar(200, 220, 255), -1);
                }
            }
        }
    }

    if (m && m->has_roi && in->roi_96x96) {
        ui->last_roi_3d = cv::Mat(96, 96, CV_8UC1, const_cast<uint8_t*>(in->roi_96x96)).clone();
    }
    if (m && m->has_2d_roi && in->roi_2d_96x96) {
        ui->last_roi_2d = cv::Mat(96, 96, CV_8UC1, const_cast<uint8_t*>(in->roi_2d_96x96)).clone();
    }

    if (m && (m->has_roi || m->has_2d_roi)) {
        // Draw projected 110mm x 110mm 3D frontalization quad
        if (m->has_quad_3d) {
            std::vector<cv::Point> quad_pts;
            for (int i = 0; i < 4; ++i) {
                quad_pts.emplace_back(
                    static_cast<int>(std::lround(m->quad_3d_px[i * 2])),
                    static_cast<int>(std::lround(m->quad_3d_px[i * 2 + 1]))
                );
            }
            const cv::Scalar qcol = m->pose_ok ? cv::Scalar(90, 235, 150) : cv::Scalar(70, 90, 255);
            cv::polylines(bgr, quad_pts, true, qcol, 2, cv::LINE_AA);
            cv::polylines(depth_vis, quad_pts, true, qcol, 2, cv::LINE_AA);
        }

        // Draw 3D plane-normal arrow from nose tip
        cv::Point nose_px(
            static_cast<int>(std::lround(m->smoothed_anchors_px[4])),
            static_cast<int>(std::lround(m->smoothed_anchors_px[5]))
        );
        if (m->has_pose) {
            cv::Point tip_px(
                nose_px.x + static_cast<int>(std::lround(m->plane_normal[0] * 110.0f)),
                nose_px.y + static_cast<int>(std::lround(m->plane_normal[1] * 110.0f))
            );
            cv::arrowedLine(bgr, nose_px, tip_px,
                            m->pose_ok ? cv::Scalar(90, 235, 150) : cv::Scalar(70, 90, 255),
                            3, cv::LINE_AA, 0, 0.25);
        }

        const char* labels[3] = {"mL", "mR", "nose"};
        const cv::Scalar colors[3] = {
            cv::Scalar(0, 255, 160),
            cv::Scalar(0, 220, 255),
            cv::Scalar(255, 180, 60),
        };
        for (int i = 0; i < 3; ++i) {
            cv::Point pt(
                static_cast<int>(std::lround(m->smoothed_anchors_px[i * 2])),
                static_cast<int>(std::lround(m->smoothed_anchors_px[i * 2 + 1]))
            );
            cv::circle(bgr, pt, 6, colors[i], -1, cv::LINE_AA);
            cv::circle(bgr, pt, 8, cv::Scalar(0, 0, 0), 2, cv::LINE_AA);
            char txt[48];
            if (m->anchor_z_m[i] > 0.0f) {
                std::snprintf(txt, sizeof(txt), "%s %.1fcm", labels[i], m->anchor_z_m[i] * 100.0f);
            } else {
                std::snprintf(txt, sizeof(txt), "%s --", labels[i]);
            }
            cv::putText(bgr, txt, pt + cv::Point(9, -7), cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(0, 0, 0), 3, cv::LINE_AA);
            cv::putText(bgr, txt, pt + cv::Point(9, -7), cv::FONT_HERSHEY_SIMPLEX, 0.5, colors[i], 1, cv::LINE_AA);
        }
    }

    // Compose canvas: 1280 x 590
    cv::Mat left_color, mid_depth;
    cv::resize(bgr, left_color, cv::Size(640, 360), 0, 0, cv::INTER_AREA);
    cv::resize(depth_vis, mid_depth, cv::Size(640, 360), 0, 0, cv::INTER_AREA);

    cv::Mat canvas(590, 1280, CV_8UC3, cv::Scalar(18, 22, 28));
    left_color.copyTo(canvas(cv::Rect(0, 0, 640, 360)));
    mid_depth.copyTo(canvas(cv::Rect(640, 0, 640, 360)));

    char top_left_lbl[128];
    std::snprintf(top_left_lbl, sizeof(top_left_lbl), "RGB + 3D Quad | SlabGate:%s (fg %.0f%%)",
                  in->slab_gating_enabled ? "ON" : "OFF", in->foreground_ratio * 100.0f);
    cv::putText(canvas, top_left_lbl, cv::Point(12, 26),
                cv::FONT_HERSHEY_SIMPLEX, 0.58, cv::Scalar(255, 255, 255), 2, cv::LINE_AA);

    char top_right_lbl[128];
    std::snprintf(top_right_lbl, sizeof(top_right_lbl), "Aligned Z16 (%.2f-%.2fm) | Emit:%s",
                  in->slab_min_m, in->slab_max_m, in->emitter_enabled ? "ON" : "OFF");
    cv::putText(canvas, top_right_lbl, cv::Point(652, 26),
                cv::FONT_HERSHEY_SIMPLEX, 0.58, cv::Scalar(255, 255, 255), 2, cv::LINE_AA);

    // Side-by-side 96x96 mouth ROIs: 3D Frontalized vs 2D Similarity Only
    char sub3d[64] = "waiting";
    char sub2d[64] = "waiting";
    if (m && m->has_roi) {
        std::snprintf(sub3d, sizeof(sub3d), "%s s=%.3f", warp_mode_label(m->warp_mode), m->scale_3d);
    }
    if (m && m->has_2d_roi) {
        std::snprintf(sub2d, sizeof(sub2d), "2D-SIM s=%.3f", m->scale_2d);
    }
    const char* primary_title = "Primary ROI";
    if (m && m->has_roi) {
        switch (m->warp_mode) {
            case AVSR_WARP_HOMOGRAPHY_3D: primary_title = "3D Frontal (110mm)"; break;
            case AVSR_WARP_METRIC_SCALE_2D: primary_title = "Metric 2D Scale"; break;
            case AVSR_WARP_SIMILARITY_2D: primary_title = "2D Similarity"; break;
            default: break;
        }
    }
    cv::Mat slot_3d = canvas(cv::Rect(12, 376, 192, 192));
    cv::Mat slot_2d = canvas(cv::Rect(216, 376, 192, 192));
    draw_mouth_tile(slot_3d, in->roi_96x96, m && m->has_roi && in->roi_96x96, primary_title, sub3d);
    draw_mouth_tile(slot_2d, in->roi_2d_96x96, m && m->has_2d_roi && in->roi_2d_96x96, "2D Similarity Only", sub2d);

    // Center telemetry panel
    const int tx = 426;
    cv::putText(canvas, "D435i AVSR Mouth Pipeline", cv::Point(tx, 396),
                cv::FONT_HERSHEY_SIMPLEX, 0.60, cv::Scalar(90, 235, 150), 2, cv::LINE_AA);

    char line[160];
    std::snprintf(line, sizeof(line), "Cap:%4.1ffps | Out:%4.1ffps | MP:%d | Emit:%s | Slab:%s",
                  in->capture_fps, in->output_fps, in->num_landmarks,
                  in->emitter_enabled ? "ON" : "OFF", in->slab_gating_enabled ? "ON" : "OFF");
    cv::putText(canvas, line, cv::Point(tx, 424), cv::FONT_HERSHEY_SIMPLEX, 0.45,
                in->num_landmarks > 0 ? cv::Scalar(230, 235, 240) : cv::Scalar(80, 140, 255), 1, cv::LINE_AA);

    std::snprintf(line, sizeof(line), "Clock C:%s D:%s%s",
                  domain_short(in->color_timestamp_domain),
                  domain_short(in->depth_timestamp_domain),
                  in->timestamp_domain_mismatch ? " [MISMATCH!]" : " [MATCH]");
    cv::putText(canvas, line, cv::Point(tx, 450), cv::FONT_HERSHEY_SIMPLEX, 0.46,
                in->timestamp_domain_mismatch ? cv::Scalar(70, 90, 255) : cv::Scalar(195, 230, 210), 1, cv::LINE_AA);

    if (m && m->has_pose) {
        const char* pose_state = m->pose_ok
            ? "OK"
            : (in->pose_gate_enforced ? "GATED (OFF-AXIS)" : "OFF-AXIS");
        std::snprintf(line, sizeof(line), "Pose:%s yaw=%+.1f pitch=%+.1f roll=%+.1f (n=%d)",
                      pose_state,
                      m->yaw_deg, m->pitch_deg, m->roll_deg, m->plane_inlier_count);
        cv::putText(canvas, line, cv::Point(tx, 476), cv::FONT_HERSHEY_SIMPLEX, 0.45,
                    m->pose_ok ? cv::Scalar(90, 235, 150) : cv::Scalar(70, 90, 255), 1, cv::LINE_AA);
    } else if (m && m->has_roi) {
        std::snprintf(line, sizeof(line), "Pose: no Z16 plane (fallback %s) roll=%+.1f",
                      warp_mode_label(m->warp_mode), m->roll_deg);
        cv::putText(canvas, line, cv::Point(tx, 476), cv::FONT_HERSHEY_SIMPLEX, 0.45,
                    cv::Scalar(255, 220, 120), 1, cv::LINE_AA);
    } else {
        cv::putText(canvas, "Pose: waiting for lower-face anchors", cv::Point(tx, 476),
                    cv::FONT_HERSHEY_SIMPLEX, 0.45, cv::Scalar(255, 220, 120), 1, cv::LINE_AA);
    }

    if (in->imu_valid) {
        std::snprintf(line, sizeof(line), "ACCEL:%+5.2f %+5.2f %+5.2f | GYRO:%+5.2f %+5.2f %+5.2f (#%d)",
                      in->ax, in->ay, in->az, in->gx, in->gy, in->gz, in->imu_count);
        cv::putText(canvas, line, cv::Point(tx, 504), cv::FONT_HERSHEY_SIMPLEX, 0.42,
                    cv::Scalar(210, 230, 255), 1, cv::LINE_AA);
    } else {
        cv::putText(canvas, "IMU: waiting / unavailable", cv::Point(tx, 504),
                    cv::FONT_HERSHEY_SIMPLEX, 0.42, cv::Scalar(140, 145, 160), 1, cv::LINE_AA);
    }

    auto now = std::chrono::steady_clock::now();
    if (!ui->status_banner.empty() && now < ui->banner_until) {
        cv::putText(canvas, ui->status_banner, cv::Point(tx, 534),
                    cv::FONT_HERSHEY_SIMPLEX, 0.44, cv::Scalar(90, 235, 150), 1, cv::LINE_AA);
    }

    cv::putText(canvas, "Keys: [q/ESC] quit [s] slab gate [e] emitter [p] plane mask [m] mesh [w] save",
                cv::Point(tx, 566), cv::FONT_HERSHEY_SIMPLEX, 0.40, cv::Scalar(155, 170, 185), 1, cv::LINE_AA);

    // Blendshape bars (right side x: 960..1268)
    const int bx = 960;
    cv::putText(canvas, "BLENDSHAPES", cv::Point(bx, 396),
                cv::FONT_HERSHEY_SIMPLEX, 0.52, cv::Scalar(255, 220, 120), 1, cv::LINE_AA);
    int by = 418;
    for (const auto& name : kKeyBlendshapes) {
        float score = 0.0f;
        if (in->blendshapes) {
            for (int i = 0; i < in->num_blendshapes; ++i) {
                if (name == in->blendshapes[i].name) {
                    score = std::clamp(in->blendshapes[i].score, 0.0f, 1.0f);
                    break;
                }
            }
        }
        cv::putText(canvas, name, cv::Point(bx, by + 11),
                    cv::FONT_HERSHEY_SIMPLEX, 0.40, cv::Scalar(220, 225, 230), 1, cv::LINE_AA);
        cv::Rect bg(bx + 128, by + 2, 134, 11);
        cv::rectangle(canvas, bg, cv::Scalar(48, 56, 68), -1);
        cv::rectangle(canvas, cv::Rect(bg.x, bg.y, static_cast<int>(bg.width * score), bg.height),
                      cv::Scalar(90, 235, 150), -1);
        char pct[16];
        std::snprintf(pct, sizeof(pct), "%.2f", score);
        cv::putText(canvas, pct, cv::Point(bx + 268, by + 11),
                    cv::FONT_HERSHEY_SIMPLEX, 0.39, cv::Scalar(200, 205, 210), 1, cv::LINE_AA);
        by += 25;
    }

    ui->last_canvas = canvas;
    cv::imshow(ui->window_title, canvas);
    const int raw_key = cv::waitKey(1);
    return (raw_key < 0) ? -1 : (raw_key & 0xFF);
}

int rs_preview_save_snapshot(RSPreviewUI* ui, char* out_msg, int out_msg_len) {
    if (!ui || ui->last_canvas.empty()) return 0;
    const std::string ts = timestamp_tag();
    const std::string frame_path = "preview_frame_" + ts + ".png";
    cv::imwrite(frame_path, ui->last_canvas);
    std::string msg = "Saved " + frame_path;
    if (!ui->last_roi_3d.empty()) {
        const std::string p3d = "mouth_3d_96x96_" + ts + ".png";
        cv::imwrite(p3d, ui->last_roi_3d);
        msg += " + " + p3d;
    }
    if (!ui->last_roi_2d.empty()) {
        const std::string p2d = "mouth_2d_96x96_" + ts + ".png";
        cv::imwrite(p2d, ui->last_roi_2d);
        msg += " + " + p2d;
    }
    ui->status_banner = msg;
    ui->banner_until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    if (out_msg && out_msg_len > 0) {
        std::snprintf(out_msg, static_cast<size_t>(out_msg_len), "%s", msg.c_str());
    }
    return 1;
}

void rs_preview_toggle_mesh(RSPreviewUI* ui) {
    if (ui) ui->show_mesh = !ui->show_mesh;
}

void rs_preview_toggle_plane_mask(RSPreviewUI* ui) {
    if (ui) ui->show_plane_mask = !ui->show_plane_mask;
}

void rs_preview_destroy(RSPreviewUI* ui) {
    if (!ui) return;
    try { cv::destroyAllWindows(); } catch (...) {}
    delete ui;
}

} // extern "C"
