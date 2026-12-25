#pragma once

#include "hook/math_campath.h"
#include "hook/mirv_campath.h"

#include <cstdint>
#include <vector>

namespace hinaww {

// 3D Campath visualizer (renders spline trajectory, keyframe XYZ axes,
// keyframe camera frustums, and keyframe index numbers onto RGBA/BGRA image).
class CampathDrawer {
public:
    CampathDrawer();
    ~CampathDrawer();

    // Compute CS2 View-Projection (World-to-Screen) 4x4 matrix from CameraState.
    static void build_world_to_screen(const CameraState& cam, double out_m[4][4]);

    // Project a world point to pixel coordinates (returns false if behind camera).
    static bool world_to_screen(const double m[4][4], int width, int height,
                                const math::Vector3& world, float& out_x, float& out_y);

    // Draw the active campath directly onto a BGRA/RGBA frame buffer.
    void draw_overlay(uint8_t* pixels, int width, int height, size_t pitch, bool is_bgra,
                      const CameraState& cam, double cur_time);

    void invalidate() { dirty_ = true; }

private:
    struct TrajectoryPt {
        double t;
        CamPathValue val;
    };

    void rebuild_if_needed();
    static void rdp_simplify(const std::vector<TrajectoryPt>& src, size_t first, size_t last,
                             double eps, std::vector<bool>& keep);

    bool dirty_ = true;
    std::vector<TrajectoryPt> keyframes_;
    std::vector<TrajectoryPt> trajectory_;
};

extern CampathDrawer g_campath_drawer;

} // namespace hinaww
