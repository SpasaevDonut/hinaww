#pragma once

#include "hook/math_campath.h"
#include "hook/mirv_campath.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace hinaww {

// Vertex format for zero-latency Vulkan GPU campath overlay rendering
// (NDC coordinates with +Y down, RGBA normalized color).
struct CampathVertex {
    float x = 0.0f;
    float y = 0.0f;
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;
};
static_assert(sizeof(CampathVertex) == 24, "CampathVertex must be tightly packed (24 bytes)");

// 3D Campath visualizer (renders spline trajectory, keyframe XYZ axes,
// keyframe camera frustums, and keyframe index numbers via GPU triangles or CPU fallback).
class CampathDrawer {
public:
    CampathDrawer();
    ~CampathDrawer();

    // Compute CS2 View-Projection (World-to-Screen) 4x4 matrix from CameraState.
    // Uses CS2's exact captured WorldToScreenMatrix when cam.has_w2s is true,
    // otherwise builds the analytic Hor+ 4:3-base-FOV matrix matching CS2.
    static void build_world_to_screen(const CameraState& cam, double out_m[4][4]);

    // Project a world point to pixel coordinates (returns false if behind camera).
    static bool world_to_screen(const double m[4][4], int width, int height,
                                const math::Vector3& world, float& out_x, float& out_y);

    // Clip a 3D line segment against the camera near plane and 2D screen bounds.
    static bool project_line_3d(const double m[4][4], int width, int height,
                                const math::Vector3& a, const math::Vector3& b,
                                float& x0, float& y0, float& x1, float& y1);

    // Build Vulkan NDC triangle list for zero-stall GPU rendering (before Panorama UI).
    void build_gpu_vertices(int width, int height, const CameraState& cam,
                            double cur_time, std::vector<CampathVertex>& out_verts);

    // Draw the active campath directly onto a BGRA/RGBA frame buffer (recording / fallback).
    void draw_overlay(uint8_t* pixels, int width, int height, size_t pitch, bool is_bgra,
                      const CameraState& cam, double cur_time);

    void invalidate() { dirty_.store(true, std::memory_order_release); }

private:
    struct TrajectoryPt {
        double t;
        CamPathValue val;
    };

    void rebuild_if_needed_locked();
    static void rdp_simplify(const std::vector<TrajectoryPt>& src, size_t first, size_t last,
                             double eps, std::vector<bool>& keep);

    template <typename LineFn, typename RectFn>
    void emit_geometry_locked(int width, int height, const CameraState& cam, double cur_time,
                              LineFn&& emit_line, RectFn&& emit_rect);

    std::mutex mutex_;
    std::atomic<bool> dirty_{true};
    std::vector<TrajectoryPt> keyframes_;
    std::vector<TrajectoryPt> trajectory_;
};

extern CampathDrawer g_campath_drawer;

} // namespace hinaww
