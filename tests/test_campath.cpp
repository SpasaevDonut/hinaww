#include "hook/campath_drawer.h"
#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "hook/math_campath.h"
#include "hook/mirv_campath.h"
#include "hook/mirv_camio.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

namespace hinaww {
cs2::EngineClientWrap g_engine_client;
}

using namespace hinaww;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                   \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));         \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (0)

#define CHECK_NEAR(a, b, eps, msg)                                                         \
    do {                                                                                   \
        double _va = (a), _vb = (b);                                                       \
        if (std::fabs(_va - _vb) > (eps)) {                                                \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (got %.6f, expected %.6f)\n",           \
                         __FILE__, __LINE__, (msg), _va, _vb);                             \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (0)

void test_quaternion_and_euler() {
    math::QEulerAngles e(15.0, -45.0, 10.0);
    auto qr = math::QREulerAngles::from_q_euler(e);
    auto q = math::Quaternion::from_qr_euler(qr);
    CHECK_NEAR(q.norm(), 1.0, 1e-6, "quaternion unit norm");
    auto e2 = q.to_qr_euler().to_q_euler();
    CHECK_NEAR(e2.pitch, e.pitch, 1e-4, "euler pitch roundtrip");
    CHECK_NEAR(e2.yaw, e.yaw, 1e-4, "euler yaw roundtrip");
    CHECK_NEAR(e2.roll, e.roll, 1e-4, "euler roll roundtrip");
}

void test_campath_splines_and_commands() {
    std::string sink;
    console::set_test_sink(&sink);
    g_use_test_time = true;

    CHECK(console::dispatch_local("mirv_campath clear"), "clear command");
    CHECK(g_campath.size() == 0, "empty after clear");

    // Add 4 keyframes via mirv_campath add (triggers cubic + sCubic splines!)
    const double pts[4][8] = {
        {10.0,   0.0,   0.0, 100.0,  0.0,   0.0, 0.0, 90.0},
        {12.0, 100.0,  50.0, 110.0,  5.0,  30.0, 0.0, 80.0},
        {14.0, 200.0,   0.0, 120.0, -5.0,  60.0, 5.0, 70.0},
        {16.0, 300.0, -50.0, 100.0,  0.0,  90.0, 0.0, 90.0},
    };
    for (int i = 0; i < 4; ++i) {
        g_test_time_override = pts[i][0];
        g_last_camera.x = pts[i][1];
        g_last_camera.y = pts[i][2];
        g_last_camera.z = pts[i][3];
        g_last_camera.pitch = pts[i][4];
        g_last_camera.yaw = pts[i][5];
        g_last_camera.roll = pts[i][6];
        g_last_camera.fov = pts[i][7];
        CHECK(console::dispatch_local("mirv_campath add"), "mirv_campath add");
    }
    CHECK(g_campath.size() == 4, "4 keyframes added");
    CHECK(g_campath.can_eval(), "can_eval with 4 points");

    // Verify exact pass-through at all 4 keyframes (cubic + sCubic)
    for (int i = 0; i < 4; ++i) {
        auto v = g_campath.eval(pts[i][0]);
        CHECK_NEAR(v.x, pts[i][1], 1e-3, "spline exact keyframe x");
        CHECK_NEAR(v.y, pts[i][2], 1e-3, "spline exact keyframe y");
        CHECK_NEAR(v.z, pts[i][3], 1e-3, "spline exact keyframe z");
        CHECK_NEAR(v.fov, pts[i][7], 1e-3, "spline exact keyframe fov");
        auto ang = v.r.to_qr_euler().to_q_euler();
        CHECK_NEAR(ang.pitch, pts[i][4], 1e-2, "sCubic keyframe pitch");
        CHECK_NEAR(ang.yaw, pts[i][5], 1e-2, "sCubic keyframe yaw");
    }

    // Verify smooth midpoint evaluation
    auto mid = g_campath.eval(13.0);
    CHECK(mid.x > 120.0 && mid.x < 180.0, "cubic midpoint x in range");
    CHECK(mid.fov > 65.0 && mid.fov < 85.0, "cubic midpoint fov in range");

    // Test enabled / hold / offset / override
    CHECK(console::dispatch_local("mirv_campath enabled 1"), "enable campath");
    CHECK(g_campath.enabled_get(), "campath enabled");

    CameraState cam{};
    CHECK(!campath_eval_override(9.0, cam), "before lower bound without hold");
    CHECK(console::dispatch_local("mirv_campath hold 1"), "hold 1");
    CHECK(campath_eval_override(9.0, cam), "before lower bound WITH hold");
    CHECK_NEAR(cam.x, 0.0, 1e-3, "held at first keyframe");

    CHECK(console::dispatch_local("mirv_campath hold 0"), "hold 0");
    CHECK(console::dispatch_local("mirv_campath offset 2.0"), "offset 2.0");
    CHECK(campath_eval_override(12.0, cam), "offset shifted evaluation (t=12 -> 10)");
    CHECK_NEAR(cam.x, 0.0, 1e-3, "offset matches t=10");
    CHECK(console::dispatch_local("mirv_campath offset none"), "reset offset");

    // Test edit start & duration (exact HLAE syntax: edit start abs <t> / delta(+|-)<t>)
    CHECK(console::dispatch_local("mirv_campath edit start abs 20"), "edit start abs 20");
    CHECK_NEAR(g_campath.lower_bound(), 20.0, 1e-5, "lower bound moved to 20");
    CHECK_NEAR(g_campath.upper_bound(), 26.0, 1e-5, "upper bound moved to 26");
    CHECK(console::dispatch_local("mirv_campath edit start DELTA+2"), "case-insensitive DELTA+2");
    CHECK_NEAR(g_campath.lower_bound(), 22.0, 1e-5, "lower bound shifted to 22");
    CHECK(console::dispatch_local("mirv_campath edit start delta-2"), "delta-2");
    CHECK_NEAR(g_campath.lower_bound(), 20.0, 1e-5, "lower bound restored to 20");

    CHECK(console::dispatch_local("mirv_campath edit duration 12"), "edit duration 12");
    CHECK_NEAR(g_campath.duration(), 12.0, 1e-5, "duration scaled to 12");

    // Test interp commands
    CHECK(console::dispatch_local("mirv_campath edit interp position linear"), "interp position linear");
    CHECK(console::dispatch_local("mirv_campath edit interp rotation sLinear"), "interp rotation sLinear");
    CHECK(g_campath.position_interp_get() == CamPath::DI_LINEAR, "pos interp linear");
    CHECK(g_campath.rotation_interp_get() == CamPath::QI_SLINEAR, "rot interp sLinear");
    auto lin_mid = g_campath.eval(22.0); // halfway between 20 and 24
    CHECK_NEAR(lin_mid.x, 50.0, 1e-3, "linear midpoint x == 50");

    // Test select + edit position + edit fov (exact HLAE syntax: select add #<minIdx> #<maxIdx>)
    CHECK(console::dispatch_local("mirv_campath select none"), "select none");
    CHECK(console::dispatch_local("mirv_campath select add #0 #0"), "select add #0 #0");
    CHECK(console::dispatch_local("mirv_campath edit position 10 * *"), "edit position 10 * *");
    CHECK_NEAR(g_campath.eval(20.0).x, 10.0, 1e-3, "point 0 set to x=10");
    CHECK(console::dispatch_local("mirv_campath edit fov 105"), "edit fov 105");
    CHECK_NEAR(g_campath.eval(20.0).fov, 105.0, 1e-3, "point 0 fov updated");

    // Test HLAE XML Save + Load roundtrip
    std::string xml_path = "/tmp/hinaww_test_campath_" + std::to_string(getpid()) + ".xml";
    CHECK(console::dispatch_local("mirv_campath save \"" + xml_path + "\""), "save xml");
    // Exact HLAE behavior: clear with keyframe #0 selected removes only selected keyframe(s)
    CHECK(console::dispatch_local("mirv_campath clear"), "clear selected keyframe #0");
    CHECK(g_campath.size() == 3, "3 keyframes remain after clearing selected #0");
    // With none selected, clear removes all keyframes
    CHECK(console::dispatch_local("mirv_campath select none"), "select none");
    CHECK(console::dispatch_local("mirv_campath clear"), "clear all");
    CHECK(g_campath.size() == 0, "cleared all");
    CHECK(console::dispatch_local("mirv_campath load \"" + xml_path + "\""), "load xml");
    CHECK(g_campath.size() == 4, "4 points reloaded from XML");
    CHECK(g_campath.position_interp_get() == CamPath::DI_LINEAR, "pos interp preserved in XML");
    CHECK(g_campath.rotation_interp_get() == CamPath::QI_SLINEAR, "rot interp preserved in XML");
    CHECK_NEAR(g_campath.eval(20.0).x, 10.0, 1e-3, "XML point 0 x preserved");
    CHECK_NEAR(g_campath.eval(20.0).fov, 105.0, 1e-3, "XML point 0 fov preserved");
    std::remove(xml_path.c_str());

    // Test mirv_campath draw commands
    CHECK(console::dispatch_local("mirv_campath draw enabled 1"), "draw enabled");
    CHECK(console::dispatch_local("mirv_campath draw keyAxis 1"), "draw keyAxis");
    CHECK(console::dispatch_local("mirv_campath draw keyCam 1"), "draw keyCam");
    CHECK(console::dispatch_local("mirv_campath draw keyIndex 32"), "draw keyIndex");
    CHECK(g_campath_draw.enabled && g_campath_draw.key_axis && g_campath_draw.key_cam, "draw flags set");
    CHECK_NEAR(g_campath_draw.key_index, 32.0, 1e-3, "draw keyIndex value");

    // Test mirv_campath print
    sink.clear();
    CHECK(console::dispatch_local("mirv_campath print"), "mirv_campath print");
    CHECK(sink.find("Current gameTime:") != std::string::npos, "print output includes HLAE header/footer");
    console::set_test_sink(nullptr);
}

void test_camio_and_fov_scaling() {
    // Verify AlienSwarm Hor+ FOV scaling roundtrip (16:9)
    double scaled = alien_swarm_fov_scaling(1920.0, 1080.0, 90.0);
    CHECK(scaled > 106.0 && scaled < 107.0, "16:9 90deg -> ~106.26deg");
    double inv = alien_swarm_inverse_fov_scaling(1920.0, 1080.0, scaled);
    CHECK_NEAR(inv, 90.0, 1e-4, "inverse FOV scaling roundtrip");

    // Verify .cam v2 Export + Import roundtrip
    std::string cam_path = "/tmp/hinaww_test_cam_" + std::to_string(getpid()) + ".cam";
    {
        CamExport exp(cam_path);
        CHECK(exp.is_open(), "CamExport opened");
        for (int i = 0; i < 5; ++i) {
            CamData d{};
            d.time = 10.0 + i * 0.5;
            d.x_pos = i * 20.0;
            d.y_pos = i * 10.0;
            d.z_pos = 64.0;
            d.x_rot = 0.0;
            d.y_rot = i * 2.0;
            d.z_rot = i * 15.0;
            d.fov = 90.0;
            exp.write_frame(1920.0, 1080.0, d);
        }
    }
    {
        CamImport imp(cam_path, 100.0); // shifted start time to 100.0
        CHECK(!imp.is_bad(), "CamImport valid");
        CamData out{};
        CHECK(imp.get_cam_data(100.75, 1920.0, 1080.0, out), "CamImport interpolated midpoint");
        CHECK_NEAR(out.x_pos, 30.0, 1e-2, "CamImport interpolated x");
        CHECK_NEAR(out.y_pos, 15.0, 1e-2, "CamImport interpolated y");
        CHECK_NEAR(out.z_rot, 22.5, 1e-1, "CamImport slerp yaw");
        CHECK_NEAR(out.fov, 90.0, 1e-2, "CamImport fov roundtrip");
    }
    std::remove(cam_path.c_str());
}

void test_campath_projection_and_gpu_verts() {
    // 1. 16:9 (1920x1080) with 4:3 base FOV = 90 deg -> Hor+ horizontal FOV = 106.260205 deg
    CameraState cam{};
    cam.x = 0.0; cam.y = 0.0; cam.z = 0.0;
    cam.pitch = 0.0; cam.yaw = 0.0; cam.roll = 0.0;
    cam.fov = 90.0;
    cam.width = 1920; cam.height = 1080;
    cam.aspect_ratio = 1920.0 / 1080.0;

    double m[4][4];
    CampathDrawer::build_world_to_screen(cam, m);

    float sx = 0.0f, sy = 0.0f;
    CHECK(CampathDrawer::world_to_screen(m, 1920, 1080, {100.0, 0.0, 0.0}, sx, sy), "center point visible");
    CHECK_NEAR(sx, 960.0, 1e-3, "center x");
    CHECK_NEAR(sy, 540.0, 1e-3, "center y");

    // Exact right frustum edge at 16:9: tan(half_h) = (16/9)/(4/3) * tan(45) = 4/3
    CHECK(CampathDrawer::world_to_screen(m, 1920, 1080, {100.0, -100.0 * (4.0 / 3.0), 0.0}, sx, sy), "16:9 right edge");
    CHECK_NEAR(sx, 1920.0, 1e-2, "16:9 right edge x == 1920");
    CHECK_NEAR(sy, 540.0, 1e-2, "16:9 right edge y == 540");

    // Exact top frustum edge (Hor+ keeps vertical tan_half_v = 3/4 regardless of aspect!)
    CHECK(CampathDrawer::world_to_screen(m, 1920, 1080, {100.0, 0.0, 75.0}, sx, sy), "16:9 top edge");
    CHECK_NEAR(sx, 960.0, 1e-2, "16:9 top edge x == 960");
    CHECK_NEAR(sy, 0.0, 1e-2, "16:9 top edge y == 0");

    // 2. Ultrawide 1920x810: CS2 ScaleFOVByWidthRatio gives raw_fov = 120.706 deg;
    //    inverse scaling recovers exact 90.0 deg 4:3 base FOV (no double-scaling!)
    const double uw_aspect = 1920.0 / 810.0;
    const double cs2_raw_fov = alien_swarm_fov_scaling(uw_aspect, 1.0, 90.0);
    const double recovered_fov43 = alien_swarm_inverse_fov_scaling(uw_aspect, 1.0, cs2_raw_fov);
    CHECK_NEAR(recovered_fov43, 90.0, 1e-6, "ultrawide inverse FOV recovery");

    cam.width = 1920; cam.height = 810;
    cam.aspect_ratio = uw_aspect;
    cam.fov = recovered_fov43;
    CampathDrawer::build_world_to_screen(cam, m);
    const double expected_tan_h = std::tan(0.5 * cs2_raw_fov * M_PI / 180.0);
    CHECK(CampathDrawer::world_to_screen(m, 1920, 810, {100.0, -100.0 * expected_tan_h, 0.0}, sx, sy), "uw right edge");
    CHECK_NEAR(sx, 1920.0, 1e-2, "ultrawide right edge x == 1920");
    CHECK(CampathDrawer::world_to_screen(m, 1920, 810, {100.0, 0.0, 75.0}, sx, sy), "uw top edge");
    CHECK_NEAR(sy, 0.0, 1e-2, "ultrawide top edge y == 0 (Hor+ invariant)");

    // 3. Exact CS2 w2s matrix passthrough takes precedence when has_w2s is set
    CameraState cam_exact = cam;
    cam_exact.has_w2s = true;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) cam_exact.w2s[r][c] = m[r][c];
    }
    cam_exact.fov = 30.0; // must be ignored when has_w2s == true
    double m2[4][4];
    CampathDrawer::build_world_to_screen(cam_exact, m2);
    CHECK(CampathDrawer::world_to_screen(m2, 1920, 810, {100.0, -100.0 * expected_tan_h, 0.0}, sx, sy), "exact w2s passthrough");
    CHECK_NEAR(sx, 1920.0, 1e-2, "exact w2s preserves CS2 matrix");

    // 4. Near-plane clipping preserves segments crossing behind the camera
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    CHECK(CampathDrawer::project_line_3d(m, 1920, 810, {-50.0, 0.0, 0.0}, {100.0, 0.0, 0.0}, x0, y0, x1, y1),
          "line crossing near plane is clipped instead of dropped");
    CHECK(std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1), "clipped coords finite");

    // 5. GPU vertex list generation produces valid triangles
    g_campath.clear();
    g_campath.add(1.0, CamPathValue(100.0, 0.0, 0.0, 0.0, 0.0, 0.0, 90.0));
    g_campath.add(2.0, CamPathValue(200.0, 50.0, 10.0, 0.0, 15.0, 0.0, 90.0));
    g_campath_draw.enabled = true;
    g_campath_draw.key_axis = true;
    g_campath_draw.key_cam = true;
    g_campath_draw.key_index = 24.0f;
    std::vector<CampathVertex> verts;
    g_campath_drawer.build_gpu_vertices(1920, 810, cam, 1.5, verts);
    CHECK(!verts.empty() && (verts.size() % 3 == 0), "GPU vertices form non-empty triangle list");
    for (const auto& v : verts) {
        CHECK(std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.a), "GPU vertex finite");
    }
    g_campath.clear();
    g_campath_draw.enabled = false;
}

} // namespace

int main() {
    test_quaternion_and_euler();
    test_campath_splines_and_commands();
    test_camio_and_fov_scaling();
    test_campath_projection_and_gpu_verts();

    if (g_failures == 0) {
        std::printf("ALL CAMPATH & CAMIO TESTS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "%d FAILURE(S)\n", g_failures);
    return 1;
}
