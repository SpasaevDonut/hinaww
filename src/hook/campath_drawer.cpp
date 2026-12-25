#include "hook/campath_drawer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace hinaww {

CampathDrawer g_campath_drawer;

namespace {

constexpr double kRdpEpsilon = 1.0;
constexpr size_t kMaxSamplesPerInterval = 256;

// Minimal 5x7 bitmap font for digits 0-9 and '-'
constexpr uint8_t kDigitFont[11][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 1
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, // 2
    {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, // 3
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, // 4
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, // 5
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, // 6
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, // 7
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, // 8
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, // 9
    {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}, // -
};

inline void blend_pixel(uint8_t* pixels, int w, int h, size_t pitch, bool is_bgra,
                        int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || y < 0 || x >= w || y >= h || a == 0) return;
    uint8_t* p = pixels + static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * 4;
    uint32_t alpha = a;
    uint32_t inv = 255 - alpha;
    if (is_bgra) {
        p[0] = static_cast<uint8_t>((b * alpha + p[0] * inv) / 255);
        p[1] = static_cast<uint8_t>((g * alpha + p[1] * inv) / 255);
        p[2] = static_cast<uint8_t>((r * alpha + p[2] * inv) / 255);
    } else {
        p[0] = static_cast<uint8_t>((r * alpha + p[0] * inv) / 255);
        p[1] = static_cast<uint8_t>((g * alpha + p[1] * inv) / 255);
        p[2] = static_cast<uint8_t>((b * alpha + p[2] * inv) / 255);
    }
}

void draw_thick_line(uint8_t* pixels, int w, int h, size_t pitch, bool is_bgra,
                     float x0, float y0, float x1, float y1, int thickness,
                     uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    float dx = x1 - x0;
    float dy = y1 - y0;
    float steps = std::max(std::abs(dx), std::abs(dy));
    if (steps < 1.0f) steps = 1.0f;
    if (steps > 4096.0f) return; // guard against huge clipped coords
    float ix = dx / steps;
    float iy = dy / steps;
    int rad = std::max(0, thickness / 2);
    float cx = x0, cy = y0;
    int n = static_cast<int>(steps);
    for (int i = 0; i <= n; ++i) {
        int px = static_cast<int>(std::lround(cx));
        int py = static_cast<int>(std::lround(cy));
        for (int oy = -rad; oy <= rad; ++oy) {
            for (int ox = -rad; ox <= rad; ++ox) {
                blend_pixel(pixels, w, h, pitch, is_bgra, px + ox, py + oy, r, g, b, a);
            }
        }
        cx += ix;
        cy += iy;
    }
}

void draw_number(uint8_t* pixels, int w, int h, size_t pitch, bool is_bgra,
                 int x, int y, int value, int scale,
                 uint8_t r, uint8_t g, uint8_t b) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d", value);
    scale = std::clamp(scale, 1, 8);
    int cx = x;
    for (const char* p = buf; *p; ++p) {
        int glyph = (*p == '-') ? 10 : (*p - '0');
        if (glyph < 0 || glyph > 10) continue;
        for (int row = 0; row < 7; ++row) {
            uint8_t bits = kDigitFont[glyph][row];
            for (int col = 0; col < 5; ++col) {
                if (bits & (1u << (4 - col))) {
                    for (int sy = 0; sy < scale; ++sy) {
                        for (int sx = 0; sx < scale; ++sx) {
                            // Drop shadow for legibility
                            blend_pixel(pixels, w, h, pitch, is_bgra,
                                        cx + col * scale + sx + 1, y + row * scale + sy + 1,
                                        0, 0, 0, 180);
                            blend_pixel(pixels, w, h, pitch, is_bgra,
                                        cx + col * scale + sx, y + row * scale + sy,
                                        r, g, b, 240);
                        }
                    }
                }
            }
        }
        cx += 6 * scale;
    }
}

void on_campath_changed_cb(void* ud) {
    static_cast<CampathDrawer*>(ud)->invalidate();
}

} // namespace

CampathDrawer::CampathDrawer() {
    g_campath.on_changed_add(&on_campath_changed_cb, this);
}

CampathDrawer::~CampathDrawer() {
    g_campath.on_changed_remove(&on_campath_changed_cb, this);
}

void CampathDrawer::build_world_to_screen(const CameraState& cam, double out_m[4][4]) {
    double fwd[3], right[3], up[3];
    math::make_vectors(cam.roll, cam.pitch, cam.yaw, fwd, right, up);

    double aspect = cam.height > 0 ? static_cast<double>(cam.width) / static_cast<double>(cam.height) : (16.0 / 9.0);
    // Hor+ FOV scaling from 4:3 base (matches CS2)
    double fov_rad = cam.fov * (M_PI / 180.0);
    double tan_half_h = (aspect / (4.0 / 3.0)) * std::tan(0.5 * fov_rad);
    double tan_half_v = tan_half_h / aspect;
    double fx = 1.0 / tan_half_h;
    double fy = 1.0 / tan_half_v;

    double zn = cam.near_z > 0.01f ? cam.near_z : 7.0;
    double zf = cam.far_z > zn + 1.0 ? cam.far_z : 28000.0;

    // View basis: X_cam = right, Y_cam = up, Z_cam = forward
    double ex = cam.x, ey = cam.y, ez = cam.z;
    double tx = -(right[0] * ex + right[1] * ey + right[2] * ez);
    double ty = -(up[0] * ex + up[1] * ey + up[2] * ez);
    double tz = -(fwd[0] * ex + fwd[1] * ey + fwd[2] * ez);

    out_m[0][0] = fx * right[0]; out_m[0][1] = fx * right[1]; out_m[0][2] = fx * right[2]; out_m[0][3] = fx * tx;
    out_m[1][0] = fy * up[0];    out_m[1][1] = fy * up[1];    out_m[1][2] = fy * up[2];    out_m[1][3] = fy * ty;
    out_m[2][0] = (zf / (zf - zn)) * fwd[0];
    out_m[2][1] = (zf / (zf - zn)) * fwd[1];
    out_m[2][2] = (zf / (zf - zn)) * fwd[2];
    out_m[2][3] = (zf / (zf - zn)) * tz - (zf * zn / (zf - zn));
    out_m[3][0] = fwd[0];        out_m[3][1] = fwd[1];        out_m[3][2] = fwd[2];        out_m[3][3] = tz;
}

bool CampathDrawer::world_to_screen(const double m[4][4], int width, int height,
                                    const math::Vector3& p, float& out_x, float& out_y) {
    double w = m[3][0] * p.x + m[3][1] * p.y + m[3][2] * p.z + m[3][3];
    if (w < 1.0) return false;
    double cx = (m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z + m[0][3]) / w;
    double cy = (m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z + m[1][3]) / w;
    out_x = static_cast<float>((cx * 0.5 + 0.5) * width);
    out_y = static_cast<float>((0.5 - cy * 0.5) * height);
    return true;
}

void CampathDrawer::rdp_simplify(const std::vector<TrajectoryPt>& src, size_t first, size_t last,
                                 double eps, std::vector<bool>& keep) {
    if (last <= first + 1) return;
    math::Vector3 a(src[first].val.x, src[first].val.y, src[first].val.z);
    math::Vector3 b(src[last].val.x, src[last].val.y, src[last].val.z);
    math::Vector3 ab = b - a;
    double ab_len = ab.length();

    double max_d = 0.0;
    size_t idx = first;
    for (size_t i = first + 1; i < last; ++i) {
        math::Vector3 p(src[i].val.x, src[i].val.y, src[i].val.z);
        double d = 0.0;
        if (ab_len > 1e-9) {
            math::Vector3 ap = p - a;
            double proj = (ap.x * ab.x + ap.y * ab.y + ap.z * ab.z) / (ab_len * ab_len);
            proj = std::clamp(proj, 0.0, 1.0);
            math::Vector3 closest = a + ab * proj;
            d = (p - closest).length();
        } else {
            d = (p - a).length();
        }
        if (d > max_d) {
            max_d = d;
            idx = i;
        }
    }
    if (max_d > eps) {
        keep[idx] = true;
        rdp_simplify(src, first, idx, eps, keep);
        rdp_simplify(src, idx, last, eps, keep);
    }
}

void CampathDrawer::rebuild_if_needed() {
    if (!dirty_) return;
    dirty_ = false;
    keyframes_.clear();
    trajectory_.clear();

    for (const auto& kv : g_campath.points()) {
        keyframes_.push_back({kv.first, kv.second});
    }

    if (g_campath.can_eval() && keyframes_.size() >= 2) {
        std::vector<TrajectoryPt> dense;
        for (size_t k = 0; k + 1 < keyframes_.size(); ++k) {
            double t0 = keyframes_[k].t;
            double t1 = keyframes_[k + 1].t;
            for (size_t s = 0; s < kMaxSamplesPerInterval; ++s) {
                if (k > 0 && s == 0) continue;
                double t = t0 + (t1 - t0) * (static_cast<double>(s) / static_cast<double>(kMaxSamplesPerInterval - 1));
                dense.push_back({t, g_campath.eval(t)});
            }
        }
        if (dense.size() >= 2) {
            std::vector<bool> keep(dense.size(), false);
            keep.front() = true;
            keep.back() = true;
            rdp_simplify(dense, 0, dense.size() - 1, kRdpEpsilon, keep);
            for (size_t i = 0; i < dense.size(); ++i) {
                if (keep[i]) trajectory_.push_back(dense[i]);
            }
        }
    }
}

void CampathDrawer::draw_overlay(uint8_t* pixels, int width, int height, size_t pitch, bool is_bgra,
                                 const CameraState& cam, double cur_time) {
    if (!pixels || width <= 0 || height <= 0 || !g_campath_draw.enabled) return;
    rebuild_if_needed();
    if (keyframes_.empty()) return;

    double w2s[4][4];
    build_world_to_screen(cam, w2s);

    auto draw_3d_line = [&](const math::Vector3& a, const math::Vector3& b, int thick,
                            uint8_t r, uint8_t g, uint8_t bl, uint8_t al) {
        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
        if (!world_to_screen(w2s, width, height, a, x0, y0)) return;
        if (!world_to_screen(w2s, width, height, b, x1, y1)) return;
        draw_thick_line(pixels, width, height, pitch, is_bgra, x0, y0, x1, y1, thick, r, g, bl, al);
    };

    const double eval_t = cur_time - g_campath.offset_get();
    const bool enabled = g_campath.enabled_get();

    // 1. Trajectory spline
    for (size_t i = 0; i + 1 < trajectory_.size(); ++i) {
        const auto& p0 = trajectory_[i];
        const auto& p1 = trajectory_[i + 1];
        bool passed = p0.t <= eval_t;
        uint8_t r = p0.val.selected ? 255 : (enabled ? (passed ? 80 : 40) : 180);
        uint8_t g = p0.val.selected ? 160 : (enabled ? (passed ? 220 : 180) : 180);
        uint8_t b = p0.val.selected ? 40 : (enabled ? (passed ? 100 : 255) : 180);
        draw_3d_line({p0.val.x, p0.val.y, p0.val.z}, {p1.val.x, p1.val.y, p1.val.z}, 3, r, g, b, 220);
    }

    // 2. Keyframe markers, axes, camera frustums, and index digits
    const double cross_r = 36.0;
    const double cam_r = 18.0;
    const int font_scale = std::clamp(static_cast<int>(std::lround(g_campath_draw.key_index / 10.0f)), 1, 6);

    for (size_t i = 0; i < keyframes_.size(); ++i) {
        const auto& kf = keyframes_[i];
        math::Vector3 pos(kf.val.x, kf.val.y, kf.val.z);
        auto ang = kf.val.r.to_qr_euler().to_q_euler();
        double fwd[3], right[3], up[3];
        math::make_vectors(ang.roll, ang.pitch, ang.yaw, fwd, right, up);
        math::Vector3 vf(fwd[0], fwd[1], fwd[2]);
        math::Vector3 vr(right[0], right[1], right[2]);
        math::Vector3 vu(up[0], up[1], up[2]);

        // Cross marker
        uint8_t mr = kf.val.selected ? 255 : 255;
        uint8_t mg = kf.val.selected ? 128 : 255;
        uint8_t mb = kf.val.selected ? 0 : 80;
        draw_3d_line(pos - math::Vector3(10, 0, 0), pos + math::Vector3(10, 0, 0), 2, mr, mg, mb, 230);
        draw_3d_line(pos - math::Vector3(0, 10, 0), pos + math::Vector3(0, 10, 0), 2, mr, mg, mb, 230);
        draw_3d_line(pos - math::Vector3(0, 0, 10), pos + math::Vector3(0, 0, 10), 2, mr, mg, mb, 230);

        // Keyframe XYZ axes (R=forward, G=left, B=up)
        if (g_campath_draw.key_axis) {
            draw_3d_line(pos, pos + vf * cross_r, 2, 255, 60, 60, 230);
            draw_3d_line(pos, pos - vr * cross_r, 2, 60, 255, 60, 230);
            draw_3d_line(pos, pos + vu * cross_r, 2, 60, 140, 255, 230);
        }

        // Keyframe camera frustum pyramid
        if (g_campath_draw.key_cam) {
            double half_w = cam_r * std::tan(0.5 * kf.val.fov * M_PI / 180.0);
            double half_h = half_w * 0.5625;
            math::Vector3 center = pos + vf * cam_r;
            math::Vector3 c0 = center - vr * half_w + vu * half_h;
            math::Vector3 c1 = center + vr * half_w + vu * half_h;
            math::Vector3 c2 = center + vr * half_w - vu * half_h;
            math::Vector3 c3 = center - vr * half_w - vu * half_h;
            draw_3d_line(pos, c0, 2, 255, 220, 80, 220);
            draw_3d_line(pos, c1, 2, 255, 220, 80, 220);
            draw_3d_line(pos, c2, 2, 255, 220, 80, 220);
            draw_3d_line(pos, c3, 2, 255, 220, 80, 220);
            draw_3d_line(c0, c1, 2, 255, 220, 80, 220);
            draw_3d_line(c1, c2, 2, 255, 220, 80, 220);
            draw_3d_line(c2, c3, 2, 255, 220, 80, 220);
            draw_3d_line(c3, c0, 2, 255, 220, 80, 220);
        }

        // Keyframe index label
        if (g_campath_draw.key_index > 0.0f) {
            float sx, sy;
            if (world_to_screen(w2s, width, height, pos + math::Vector3(0, 0, 14), sx, sy)) {
                draw_number(pixels, width, height, pitch, is_bgra,
                            static_cast<int>(sx) + 4, static_cast<int>(sy) - 8,
                            static_cast<int>(i), font_scale,
                            kf.val.selected ? 255 : 255, kf.val.selected ? 160 : 255, kf.val.selected ? 40 : 255);
            }
        }
    }
}

} // namespace hinaww
