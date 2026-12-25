#include "rs_capture_bridge.h"

#include <librealsense2/rs.hpp>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

namespace {

void write_err(char* buf, int len, const std::string& msg) {
    if (!buf || len <= 0) return;
    std::snprintf(buf, static_cast<size_t>(len), "%s", msg.c_str());
}

int to_domain_code(rs2_timestamp_domain d) {
    switch (d) {
        case RS2_TIMESTAMP_DOMAIN_HARDWARE_CLOCK: return 0;
        case RS2_TIMESTAMP_DOMAIN_SYSTEM_TIME: return 1;
        case RS2_TIMESTAMP_DOMAIN_GLOBAL_TIME: return 2;
        default: return -1;
    }
}

uint64_t monotonic_raw_ns() {
#if defined(CLOCK_UPTIME_RAW)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
#endif
}

} // namespace

struct RSCaptureHandle {
    rs2::pipeline pipeline;
    rs2::align align{RS2_STREAM_COLOR};
    rs2::sensor depth_sensor;
    rs2::sensor motion_sensor;
    bool motion_active = false;
    float depth_scale = 0.001f;

    std::mutex cfg_mtx;
    int emitter_enabled = 1;
    int slab_gating_enabled = 1;
    float slab_min_m = 0.25f;
    float slab_max_m = 0.75f;
    int hole_close_px = 15;

    // Last grabbed aligned frames (kept alive until next grab or destroy)
    rs2::video_frame last_rgb{rs2::frame{}};
    rs2::depth_frame last_depth{rs2::frame{}};
    std::vector<uint8_t> detection_rgba_buf;

    bool have_intrinsics = false;
    AvsrIntrinsics color_intrinsics{};

    std::mutex imu_mtx;
    bool imu_valid = false;
    float ax = 0.0f, ay = 0.0f, az = 0.0f;
    float gx = 0.0f, gy = 0.0f, gz = 0.0f;
    int imu_count = 0;
};

namespace {

void apply_slab_config(RSCaptureHandle* h, int enabled, float slab_min_m, float slab_max_m, int hole_close_px) {
    h->slab_gating_enabled = enabled ? 1 : 0;
    if (slab_min_m > 0.0f) h->slab_min_m = slab_min_m;
    if (slab_max_m > h->slab_min_m) h->slab_max_m = slab_max_m;
    h->hole_close_px = hole_close_px;
}

} // namespace

extern "C" {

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
) {
    try {
        auto* h = new RSCaptureHandle();
        h->emitter_enabled = emitter_enabled ? 1 : 0;
        apply_slab_config(h, slab_gating_enabled, slab_min_m, slab_max_m, hole_close_px);

        rs2::config cfg;
        cfg.enable_stream(RS2_STREAM_COLOR, color_w, color_h, RS2_FORMAT_RGB8, fps);
        cfg.enable_stream(RS2_STREAM_DEPTH, depth_w, depth_h, RS2_FORMAT_Z16, fps);

        auto profile = h->pipeline.start(cfg);
        auto dev = profile.get_device();

        h->depth_sensor = dev.first<rs2::depth_sensor>();
        h->depth_scale = h->depth_sensor.as<rs2::depth_sensor>().get_depth_scale();

        if (h->depth_sensor.supports(RS2_OPTION_EMITTER_ENABLED)) {
            h->depth_sensor.set_option(RS2_OPTION_EMITTER_ENABLED, static_cast<float>(h->emitter_enabled));
        }

        // Enable color auto-exposure / white balance
        try {
            auto color_sensor = dev.first<rs2::color_sensor>();
            if (color_sensor.supports(RS2_OPTION_ENABLE_AUTO_EXPOSURE)) {
                color_sensor.set_option(RS2_OPTION_ENABLE_AUTO_EXPOSURE, 1.0f);
            }
            if (color_sensor.supports(RS2_OPTION_ENABLE_AUTO_WHITE_BALANCE)) {
                color_sensor.set_option(RS2_OPTION_ENABLE_AUTO_WHITE_BALANCE, 1.0f);
            }
        } catch (const std::exception&) {}

        // Open IMU directly on the active device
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

        return h;
    } catch (const std::exception& e) {
        write_err(err_buf, err_len, e.what());
        return nullptr;
    }
}

int rs_cap_grab_frame(
    RSCaptureHandle* h,
    RSCapturedFrameView* out_frame,
    int timeout_ms,
    char* err_buf,
    int err_len
) {
    if (!h || !out_frame) return -1;
    try {
        rs2::frameset frames = h->pipeline.wait_for_frames(static_cast<unsigned int>(timeout_ms));
        const uint64_t host_ns = monotonic_raw_ns();
        frames = h->align.process(frames);

        auto color = frames.get_color_frame();
        auto depth = frames.get_depth_frame();
        if (!color || !depth) return 1;

        h->last_rgb = color;
        h->last_depth = depth;

        if (!h->have_intrinsics) {
            auto vsp = color.get_profile().as<rs2::video_stream_profile>();
            rs2_intrinsics intr = vsp.get_intrinsics();
            h->color_intrinsics.fx = intr.fx;
            h->color_intrinsics.fy = intr.fy;
            h->color_intrinsics.ppx = intr.ppx;
            h->color_intrinsics.ppy = intr.ppy;
            h->color_intrinsics.width = intr.width;
            h->color_intrinsics.height = intr.height;
            h->have_intrinsics = true;
        }

        const int w = color.get_width();
        const int ht = color.get_height();
        const int rgb_stride = color.get_stride_in_bytes();
        const int z16_stride = depth.get_stride_in_bytes();
        const auto* rgb_ptr = static_cast<const uint8_t*>(color.get_data());
        const auto* z16_ptr = static_cast<const uint16_t*>(depth.get_data());

        int emitter_on = 1;
        int slab_on = 1;
        float slab_min = 0.25f;
        float slab_max = 0.75f;
        int hole_close = 15;
        {
            std::lock_guard<std::mutex> lk(h->cfg_mtx);
            emitter_on = h->emitter_enabled;
            slab_on = h->slab_gating_enabled;
            slab_min = h->slab_min_m;
            slab_max = h->slab_max_m;
            hole_close = h->hole_close_px;
        }

        const size_t rgba_bytes = static_cast<size_t>(w) * static_cast<size_t>(ht) * 4u;
        if (h->detection_rgba_buf.size() != rgba_bytes) {
            h->detection_rgba_buf.resize(rgba_bytes);
        }

        const float fg_ratio = avsr_build_detection_rgba(
            rgb_ptr,
            w,
            ht,
            rgb_stride,
            z16_ptr,
            z16_stride,
            h->depth_scale,
            slab_min,
            slab_max,
            slab_on,
            hole_close,
            h->detection_rgba_buf.data()
        );

        const int color_dom = to_domain_code(color.get_frame_timestamp_domain());
        const int depth_dom = to_domain_code(depth.get_frame_timestamp_domain());

        std::memset(out_frame, 0, sizeof(*out_frame));
        out_frame->rgb_data = rgb_ptr;
        out_frame->rgb_stride = rgb_stride;
        out_frame->z16_data = z16_ptr;
        out_frame->z16_stride_bytes = z16_stride;
        out_frame->width = w;
        out_frame->height = ht;
        out_frame->depth_scale = h->depth_scale;
        out_frame->detection_rgba_data = h->detection_rgba_buf.data();
        out_frame->detection_rgba_bytes = static_cast<int>(rgba_bytes);
        out_frame->foreground_ratio = fg_ratio;
        out_frame->intrinsics = h->color_intrinsics;
        out_frame->host_monotonic_ns = host_ns;
        out_frame->color_timestamp_ms = color.get_timestamp();
        out_frame->color_timestamp_domain = color_dom;
        out_frame->depth_timestamp_ms = depth.get_timestamp();
        out_frame->depth_timestamp_domain = depth_dom;
        out_frame->timestamp_domain_mismatch = (color_dom != depth_dom) ? 1 : 0;
        out_frame->emitter_enabled = emitter_on;
        out_frame->slab_gating_enabled = slab_on;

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

int rs_cap_set_emitter(RSCaptureHandle* h, int enabled) {
    if (!h) return 0;
    const int val = enabled ? 1 : 0;
    try {
        if (h->depth_sensor.supports(RS2_OPTION_EMITTER_ENABLED)) {
            h->depth_sensor.set_option(RS2_OPTION_EMITTER_ENABLED, static_cast<float>(val));
            std::lock_guard<std::mutex> lk(h->cfg_mtx);
            h->emitter_enabled = val;
            return 1;
        }
    } catch (const std::exception&) {
        return 0;
    }
    return 0;
}

void rs_cap_set_slab_gating(RSCaptureHandle* h, int enabled, float slab_min_m, float slab_max_m, int hole_close_px) {
    if (!h) return;
    std::lock_guard<std::mutex> lk(h->cfg_mtx);
    apply_slab_config(h, enabled, slab_min_m, slab_max_m, hole_close_px);
}

void rs_cap_destroy(RSCaptureHandle* h) {
    if (!h) return;
    if (h->motion_active) {
        try { h->motion_sensor.stop(); } catch (...) {}
        try { h->motion_sensor.close(); } catch (...) {}
    }
    try { h->pipeline.stop(); } catch (...) {}
    delete h;
}

} // extern "C"
