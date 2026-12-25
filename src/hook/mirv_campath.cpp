#include "hook/mirv_campath.h"
#include "hook/console.h"
#include "hook/mirv_time.h"
#include "common/string_tools.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace hinaww {

CamPath g_campath;
CampathDrawSettings g_campath_draw;
CameraState g_last_camera;
double g_test_time_override = 0.0;
bool g_use_test_time = false;

namespace {

double current_time() {
#ifdef HINAWW_UNIT_TEST
    if (g_use_test_time) return g_test_time_override;
    return 0.0;
#else
    return g_use_test_time ? g_test_time_override : g_mirv_time.get_time();
#endif
}

double current_curtime() {
#ifdef HINAWW_UNIT_TEST
    if (g_use_test_time) return g_test_time_override;
    return 0.0;
#else
    return g_use_test_time ? g_test_time_override : g_mirv_time.get_cur_time();
#endif
}

bool get_demo_tick(int& tick) {
#ifdef HINAWW_UNIT_TEST
    (void)tick;
    return false;
#else
    return g_mirv_time.get_current_demo_tick(tick);
#endif
}

bool get_demo_time(double& t) {
#ifdef HINAWW_UNIT_TEST
    (void)t;
    return false;
#else
    return g_mirv_time.get_current_demo_time(t);
#endif
}

bool demo_time_from_client_time(double cur_time, double target_client_time, double& out_demo_time) {
    double cur_demo = 0.0;
    if (!get_demo_time(cur_demo)) return false;
    out_demo_time = cur_demo + (target_client_time - cur_time);
    return true;
}

bool demo_tick_from_demo_time(double demo_time, int& out_tick) {
#ifdef HINAWW_UNIT_TEST
    (void)demo_time; (void)out_tick;
    return false;
#else
    return g_mirv_time.get_demo_tick_from_demo_time(0.0, demo_time, out_tick);
#endif
}

std::string format_campath_hms(double time) {
    int int_time = static_cast<int>(std::round(time));
    bool neg = int_time < 0;
    if (neg) int_time = -int_time;
    int hours = int_time / 3600;
    int_time -= hours * 3600;
    int mins = int_time / 60;
    int secs = int_time - mins * 60;
    std::ostringstream oss;
    if (neg) oss << '-';
    oss << std::setfill('0') << std::setw(2);
    if (hours > 0) oss << hours << 'h';
    oss << mins << 'm' << secs << 's';
    return oss.str();
}

} // namespace

bool campath_eval_override(double time, CameraState& cam) {
    if (!g_campath.enabled_get() || !g_campath.can_eval()) return false;
    double eval_t = time - g_campath.offset_get();
    double lo = g_campath.lower_bound();
    double hi = g_campath.upper_bound();

    if (eval_t < lo) {
        if (!g_campath.hold_get()) return false;
        eval_t = lo;
    } else if (eval_t > hi) {
        if (!g_campath.hold_get()) return false;
        eval_t = hi;
    }

    CamPathValue v = g_campath.eval(eval_t);
    auto ang = v.r.to_qr_euler().to_q_euler();
    cam.x = v.x;
    cam.y = v.y;
    cam.z = v.z;
    cam.pitch = ang.pitch;
    cam.yaw = ang.yaw;
    cam.roll = ang.roll;
    cam.fov = v.fov;
    return true;
}

bool campath_save_copy(const std::string& file_path) {
    return g_campath.save(file_path);
}

// ===========================================================================
// mirv_campath console command — 100% 1-to-1 parity with HLAE MirvCampath.cpp
// ===========================================================================
HINAWW_CON_COMMAND(mirv_campath, "Camera path creation, editing, saving, loading, and playback") {
    const int argc = args.argc();
    const char* cmd0 = args.argv(0);

    if (argc >= 2) {
        const char* subcmd = args.argv(1);

        if (iequals(subcmd, "add") && argc == 2) {
            g_campath.add(
                current_time() - g_campath.offset_get(),
                CamPathValue(g_last_camera.x, g_last_camera.y, g_last_camera.z,
                             g_last_camera.pitch, g_last_camera.yaw, g_last_camera.roll,
                             g_last_camera.fov));
            return;
        } else if ((iequals(subcmd, "enabled") || iequals(subcmd, "enable")) && argc == 3) {
            bool enable = std::atoi(args.argv(2)) != 0;
            g_campath.enabled_set(enable);
            if (enable && !g_campath.can_eval()) {
                console::warning(
                    "Warning: Campath enabled but can not be evaluated yet.\n"
                    "Did you add enough points?\n");
            }
            return;
        } else if (iequals(subcmd, "draw")) {
            if (argc >= 3) {
                const char* cmd2 = args.argv(2);
                if (iequals(cmd2, "enabled")) {
                    if (argc >= 4) {
                        g_campath_draw.enabled = std::atoi(args.argv(3)) != 0;
                        return;
                    }
                    console::message(
                        "%s draw enabled 0|1 - enable (1) / disable (0) drawing.\n"
                        "Current value: %s\n",
                        cmd0, g_campath_draw.enabled ? "1 (enabled)" : "0 (disabled)");
                    return;
                } else if (iequals(cmd2, "keyAxis")) {
                    if (argc >= 4) {
                        g_campath_draw.key_axis = std::atoi(args.argv(3)) != 0;
                        return;
                    }
                    console::message(
                        "%s draw keyAxis 0|1 - enable (1) / disable (0) drawing.\n"
                        "Current value: %s\n",
                        cmd0, g_campath_draw.key_axis ? "1 (enabled)" : "0 (disabled)");
                    return;
                } else if (iequals(cmd2, "keyCam")) {
                    if (argc >= 4) {
                        g_campath_draw.key_cam = std::atoi(args.argv(3)) != 0;
                        return;
                    }
                    console::message(
                        "%s draw keyCam 0|1 - enable (1) / disable (0) drawing.\n"
                        "Current value: %s\n",
                        cmd0, g_campath_draw.key_cam ? "1 (enabled)" : "0 (disabled)");
                    return;
                } else if (iequals(cmd2, "keyIndex")) {
                    if (argc >= 4) {
                        g_campath_draw.key_index = static_cast<float>(std::atof(args.argv(3)));
                        return;
                    }
                    console::message(
                        "%s draw keyIndex <fHeight> - The text height.\n"
                        "Current value: %f\n",
                        cmd0, g_campath_draw.key_index);
                    return;
                }
            }
            console::message("%s draw enabled [...] - enable / disable drawing.\n", cmd0);
            console::message("%s draw keyAxis [...] - If to draw axis at keyframes.\n", cmd0);
            console::message("%s draw keyCam [...] - If to draw camera at keyframes.\n", cmd0);
            console::message("%s draw keyIndex [...] - Size of keyframe index to draw.\n", cmd0);
            return;
        } else if (iequals(subcmd, "clear") && argc == 2) {
            g_campath.clear();
            return;
        } else if (iequals(subcmd, "print") && argc == 2) {
            console::message("passed? selected? id : tick[offset](approximate!) , demoTime[offset](approximate!) , gameTime[offset] -> ( x y z ) fov ( pitch yaw roll )\n");
            const double curtime = current_time();
            const double offset = g_campath.offset_get();
            int i = 0;
            for (const auto& kv : g_campath.points()) {
                double time = kv.first;
                const CamPathValue& val = kv.second;
                auto ang = val.r.to_qr_euler().to_q_euler();

                double demo_time = 0.0;
                bool has_demo_time = demo_time_from_client_time(curtime, time, demo_time);

                std::ostringstream line;
                line << (time <= curtime + offset ? "Y" : "n") << ' '
                     << (val.selected ? "Y" : "n") << ' ' << i << " : ";

                int my_tick = 0;
                if (has_demo_time && demo_tick_from_demo_time(demo_time, my_tick)) {
                    line << my_tick;
                    if (offset != 0.0) {
                        int my_tick_ofs = 0;
                        if (demo_tick_from_demo_time(demo_time + offset, my_tick_ofs)) {
                            int d = my_tick_ofs - my_tick;
                            line << (d < 0 ? "" : "+") << d;
                        }
                    }
                } else {
                    line << "n/a";
                }

                line << " , ";
                if (has_demo_time) {
                    line << format_campath_hms(demo_time);
                    if (offset > 0.0) line << '+';
                    if (offset != 0.0) line << format_campath_hms(offset);
                } else {
                    line << "n/a";
                }

                char tail[256];
                if (offset > 0.0) {
                    std::snprintf(tail, sizeof(tail), " , %f+%f -> ( %f  %f  %f ) %f ( %f  %f  %f )\n",
                                  time, offset, val.x, val.y, val.z, val.fov, ang.pitch, ang.yaw, ang.roll);
                } else if (offset < 0.0) {
                    std::snprintf(tail, sizeof(tail), " , %f%f -> ( %f  %f  %f ) %f ( %f  %f  %f )\n",
                                  time, offset, val.x, val.y, val.z, val.fov, ang.pitch, ang.yaw, ang.roll);
                } else {
                    std::snprintf(tail, sizeof(tail), " , %f -> ( %f  %f  %f ) %f ( %f  %f  %f )\n",
                                  time, val.x, val.y, val.z, val.fov, ang.pitch, ang.yaw, ang.roll);
                }
                line << tail;
                console::message("%s", line.str().c_str());
                ++i;
            }

            console::message("----\n");
            if (offset != 0.0) {
                console::message("Current offset: %s%f, ", offset < 0.0 ? "" : "+", offset);
            }
            int cur_tick = 0;
            bool has_tick = get_demo_tick(cur_tick);
            double cur_demo_t = 0.0;
            bool has_dt = has_tick && get_demo_time(cur_demo_t);
            console::message("Current tick: %s, Current demoTime: %s, Current gameTime: %f\n",
                             has_tick ? std::to_string(cur_tick).c_str() : "n/a",
                             has_dt ? format_campath_hms(cur_demo_t).c_str() : "n/a",
                             curtime);
            console::message("Current ( x y z ) fov ( pitch yaw roll ): ( %f  %f  %f ) %f ( %f  %f  %f )\n",
                             g_last_camera.x, g_last_camera.y, g_last_camera.z,
                             g_last_camera.fov, g_last_camera.pitch, g_last_camera.yaw, g_last_camera.roll);
            return;
        } else if (iequals(subcmd, "remove") && argc == 3) {
            int idx = std::atoi(args.argv(2));
            int i = 0;
            for (const auto& kv : g_campath.points()) {
                if (i == idx) {
                    g_campath.remove(kv.first);
                    break;
                }
                ++i;
            }
            return;
        } else if (iequals(subcmd, "load") && argc == 3) {
            bool ok = g_campath.load(args.argv(2));
            if (ok) console::message("Loading campath: OK.\n");
            else console::warning("Loading campath: ERROR.\n");
            return;
        } else if (iequals(subcmd, "save") && argc == 3) {
            bool ok = g_campath.save(args.argv(2));
            if (ok) console::message("Saving campath: OK.\n");
            else console::warning("Saving campath: ERROR.\n");
            return;
        } else if (iequals(subcmd, "edit")) {
            if (argc >= 3) {
                const char* arg2 = args.argv(2);
                if (iequals(arg2, "start")) {
                    if (argc == 3) {
                        g_campath.set_start(current_time() - g_campath.offset_get(), false);
                        return;
                    } else if (argc >= 4) {
                        const char* arg3 = args.argv(3);
                        if (iequals(arg3, "abs") && argc >= 5) {
                            g_campath.set_start(std::atof(args.argv(4)) - g_campath.offset_get(), false);
                            return;
                        } else if (istarts_with(arg3, "delta+") && argc == 4) {
                            g_campath.set_start(std::atof(arg3 + 6), true);
                            return;
                        } else if (istarts_with(arg3, "delta-") && argc == 4) {
                            g_campath.set_start(-std::atof(arg3 + 6), true);
                            return;
                        }
                    }
                } else if (iequals(arg2, "duration") && argc >= 4) {
                    g_campath.set_duration(std::atof(args.argv(3)));
                    return;
                } else if (iequals(arg2, "position") && argc >= 4) {
                    const char* arg3 = args.argv(3);
                    if (iequals(arg3, "current")) {
                        g_campath.set_position(g_last_camera.x, g_last_camera.y, g_last_camera.z);
                        return;
                    } else if (argc >= 6) {
                        const char* arg4 = args.argv(4);
                        const char* arg5 = args.argv(5);
                        g_campath.set_position(std::atof(arg3), std::atof(arg4), std::atof(arg5),
                                               std::strcmp("*", arg3) != 0,
                                               std::strcmp("*", arg4) != 0,
                                               std::strcmp("*", arg5) != 0);
                        return;
                    }
                } else if (iequals(arg2, "angles") && argc >= 4) {
                    const char* arg3 = args.argv(3);
                    if (iequals(arg3, "current")) {
                        g_campath.set_angles(g_last_camera.pitch, g_last_camera.yaw, g_last_camera.roll);
                        return;
                    } else if (argc >= 6) {
                        const char* arg4 = args.argv(4);
                        const char* arg5 = args.argv(5);
                        g_campath.set_angles(std::atof(arg3), std::atof(arg4), std::atof(arg5),
                                             std::strcmp("*", arg3) != 0,
                                             std::strcmp("*", arg4) != 0,
                                             std::strcmp("*", arg5) != 0);
                        return;
                    }
                } else if (iequals(arg2, "fov") && argc >= 4) {
                    const char* arg3 = args.argv(3);
                    if (iequals(arg3, "current")) g_campath.set_fov(g_last_camera.fov);
                    else g_campath.set_fov(std::atof(arg3));
                    return;
                } else if (iequals(arg2, "rotate") && argc >= 6) {
                    g_campath.rotate(std::atof(args.argv(3)), std::atof(args.argv(4)), std::atof(args.argv(5)));
                    return;
                } else if (iequals(arg2, "anchor")) {
                    int ofs = 3;
                    if (ofs < argc) {
                        bool ok = true;
                        double ax = 0, ay = 0, az = 0, ap = 0, ayw = 0, ar = 0;
                        double dx = 0, dy = 0, dz = 0, dp = 0, dyw = 0, dr = 0;
                        const char* cur = args.argv(ofs);
                        if (starts_with(cur, "#")) {
                            int anchor_id = std::atoi(cur + 1);
                            ++ofs;
                            if (anchor_id >= 0 && anchor_id < static_cast<int>(g_campath.size())) {
                                int it_id = 0;
                                for (const auto& kv : g_campath.points()) {
                                    if (it_id == anchor_id) {
                                        ax = kv.second.x; ay = kv.second.y; az = kv.second.z;
                                        auto ang = kv.second.r.to_qr_euler().to_q_euler();
                                        ap = ang.pitch; ayw = ang.yaw; ar = ang.roll;
                                        break;
                                    }
                                    ++it_id;
                                }
                            } else {
                                ok = false;
                            }
                        } else if (ofs + 5 < argc) {
                            ax = std::atof(args.argv(ofs));
                            ay = std::atof(args.argv(ofs + 1));
                            az = std::atof(args.argv(ofs + 2));
                            ap = std::atof(args.argv(ofs + 3));
                            ayw = std::atof(args.argv(ofs + 4));
                            ar = std::atof(args.argv(ofs + 5));
                            ofs += 6;
                        } else {
                            ok = false;
                        }

                        if (ok && ofs < argc) {
                            const char* darg = args.argv(ofs);
                            if (iequals(darg, "current")) {
                                dx = g_last_camera.x; dy = g_last_camera.y; dz = g_last_camera.z;
                                dp = g_last_camera.pitch; dyw = g_last_camera.yaw; dr = g_last_camera.roll;
                                ++ofs;
                            } else if (ofs + 5 < argc) {
                                dx = std::atof(args.argv(ofs));
                                dy = std::atof(args.argv(ofs + 1));
                                dz = std::atof(args.argv(ofs + 2));
                                dp = std::atof(args.argv(ofs + 3));
                                dyw = std::atof(args.argv(ofs + 4));
                                dr = std::atof(args.argv(ofs + 5));
                                ofs += 6;
                            } else {
                                ok = false;
                            }
                            if (ok && ofs == argc) {
                                g_campath.anchor_transform(ax, ay, az, ap, ayw, ar, dx, dy, dz, dp, dyw, dr);
                                return;
                            }
                        }
                    }
                } else if (iequals(arg2, "interp")) {
                    if (argc >= 4) {
                        const char* arg3 = args.argv(3);
                        if (iequals(arg3, "position")) {
                            if (argc >= 5) {
                                CamPath::DoubleInterp v;
                                if (CamPath::double_interp_from_str(args.argv(4), v)) {
                                    g_campath.position_interp_set(v);
                                    return;
                                }
                            }
                            console::message("%s edit interp position default|linear|cubic\nCurrent value: %s\n",
                                             cmd0, CamPath::double_interp_to_str(g_campath.position_interp_get()));
                            return;
                        } else if (iequals(arg3, "rotation")) {
                            if (argc >= 5) {
                                CamPath::QuaternionInterp v;
                                if (CamPath::quat_interp_from_str(args.argv(4), v)) {
                                    g_campath.rotation_interp_set(v);
                                    return;
                                }
                            }
                            console::message("%s edit interp rotation default|sLinear|sCubic\nCurrent value: %s\n",
                                             cmd0, CamPath::quat_interp_to_str(g_campath.rotation_interp_get()));
                            return;
                        } else if (iequals(arg3, "fov")) {
                            if (argc >= 5) {
                                CamPath::DoubleInterp v;
                                if (CamPath::double_interp_from_str(args.argv(4), v)) {
                                    g_campath.fov_interp_set(v);
                                    return;
                                }
                            }
                            console::message("%s edit interp fov default|linear|cubic\nCurrent value: %s\n",
                                             cmd0, CamPath::double_interp_to_str(g_campath.fov_interp_get()));
                            return;
                        }
                    }
                    console::message("%s edit interp position [...]\n%s edit interp rotation [...]\n%s edit interp fov [...]\n",
                                     cmd0, cmd0, cmd0);
                    return;
                }
            }

            console::message("%s edit start - Sets current demo time as new start time for the path [or selected keyframes].\n", cmd0);
            console::message("%s edit start abs <dValue> - Sets a given floating point value as new start time for the path [or selected keyframes].\n", cmd0);
            console::message("%s edit start delta(+|-)<dValue> - Offsets the path [or selected keyframes] by the given <dValue> delta value.\n", cmd0);
            console::message("%s edit duration <dValue> - Set floating point value <dValue> as new duration (in seconds).\n", cmd0);
            console::message("%s edit position current|(<dX>|* <dY>|* <dZ>|*) - Edit position of the path [or selected keyframes].\n", cmd0);
            console::message("%s edit angles current|(<dPitchY>|* <dYawZ>|* <dRollX>|*) - Edit angles of the path [or selected keyframes].\n", cmd0);
            console::message("%s edit fov current|<dFov> - Edit FOV of the path [or selected keyframes].\n", cmd0);
            console::message("%s edit rotate <dPitchY> <dYawZ> <dRollX> - Rotate path [or selected keyframes] around bounding box middle.\n", cmd0);
            console::message("%s edit anchor #<anchorId>|(<anchorX> <anchorY> <anchorZ> <anchorPitchY> <anchorYawZ> <anchorRollX>) current|(<destX> <destY> <destZ> <destPitchY> <destYawZ> <destRollX>)\n", cmd0);
            console::message("%s edit interp [...] - Edit interpolation properties.\n", cmd0);
            return;
        } else if (iequals(subcmd, "select")) {
            if (argc >= 3) {
                const char* cmd2 = args.argv(2);
                if (iequals(cmd2, "all")) { g_campath.select_all(); return; }
                if (iequals(cmd2, "none")) { g_campath.select_none(); return; }
                if (iequals(cmd2, "invert")) { g_campath.select_invert(); return; }

                int idx = 2;
                bool add = false;
                if (iequals(cmd2, "add")) { add = true; ++idx; }

                auto parse_endpoint = [&](const char* a, bool& is_id, int& id_val, double& time_val) {
                    if (starts_with(a, "#")) {
                        is_id = true;
                        id_val = std::atoi(a + 1);
                    } else if (iequals(a, "current")) {
                        is_id = false;
                        time_val = current_time() - g_campath.offset_get();
                    } else if (istarts_with(a, "current+")) {
                        is_id = false;
                        time_val = current_time() - g_campath.offset_get() + std::atof(a + 8);
                    } else if (istarts_with(a, "current-")) {
                        is_id = false;
                        time_val = current_time() - g_campath.offset_get() - std::atof(a + 8);
                    } else {
                        is_id = false;
                        time_val = std::atof(a);
                    }
                };

                if (idx + 2 == argc) {
                    bool from_id = false, to_id = false;
                    int fid = 0, tid = 0;
                    double fval = 0.0, tval = 0.0;
                    parse_endpoint(args.argv(idx), from_id, fid, fval);
                    parse_endpoint(args.argv(idx + 1), to_id, tid, tval);

                    bool ok = true;
                    size_t selected = 0;
                    if (from_id && to_id) {
                        if (!add) g_campath.select_none();
                        selected = g_campath.select_add(static_cast<size_t>(fid), static_cast<size_t>(tid));
                    } else if (!from_id && to_id) {
                        if (!add) g_campath.select_none();
                        selected = g_campath.select_add(fval, static_cast<size_t>(tid));
                    } else if (!from_id && !to_id) {
                        if (!add) g_campath.select_none();
                        selected = g_campath.select_add(fval, tval);
                    } else {
                        ok = false;
                    }

                    if (ok) {
                        console::message("A total of %zu keyframes is selected now.\n", selected);
                        if (selected < 1) {
                            console::warning("WARNING: You have no keyframes selected, thus most operations like mirv_campath clear will think you mean all keyframes (i.e. clear all)!\n");
                        }
                        return;
                    }
                }
            }
            console::message("%s select all - Select all points.\n", cmd0);
            console::message("%s select none - Deselect all points.\n", cmd0);
            console::message("%s select invert - Invert selection.\n", cmd0);
            console::message("%s select [add] #<idBegin> #<idEnd> - Select keyframes by index range.\n", cmd0);
            console::message("%s select [add] current[(+|-)<dOfsMin>]|<dMin> #<count> - Select keyframes from time up to count.\n", cmd0);
            console::message("%s select [add] current[(+|-)<dOfsMin>]|<dMin> current[(+|-)<dOfsMax>]|<dMax> - Select keyframes in time range.\n", cmd0);
            return;
        } else if (iequals(subcmd, "offset")) {
            if (argc == 3) {
                const char* arg2 = args.argv(2);
                if (iequals(arg2, "none")) {
                    g_campath.offset_set(0.0);
                    return;
                }
                if (istarts_with(arg2, "current#")) {
                    std::string s(arg2 + 8);
                    double extra = 0.0;
                    size_t p = s.find('+');
                    if (p != std::string::npos) {
                        extra = std::atof(s.c_str() + p + 1);
                        s = s.substr(0, p);
                    } else if ((p = s.find('-')) != std::string::npos) {
                        extra = -std::atof(s.c_str() + p + 1);
                        s = s.substr(0, p);
                    }
                    int kf = std::atoi(s.c_str());
                    int idx = 0;
                    for (const auto& kv : g_campath.points()) {
                        if (idx == kf) {
                            g_campath.offset_set(extra + current_curtime() - kv.first);
                            return;
                        }
                        ++idx;
                    }
                    console::warning("AFXERROR: Keyframe %i was not found.\n", kf);
                    return;
                }
                if (istarts_with(arg2, "current")) {
                    std::string s(arg2 + 7);
                    double extra = 0.0;
                    size_t p = s.find('+');
                    if (p != std::string::npos) extra = std::atof(s.c_str() + p + 1);
                    else if ((p = s.find('-')) != std::string::npos) extra = -std::atof(s.c_str() + p + 1);
                    if (g_campath.size() < 1) {
                        console::warning("AFXERROR: Campath must not be empty.\n");
                        return;
                    }
                    g_campath.offset_set(extra + current_curtime() - g_campath.lower_bound());
                    return;
                }
                g_campath.offset_set(g_campath.offset_get() + std::atof(arg2));
                return;
            }
            console::message("%s offset none|current[#<iKeyFrameNr>][(+|-)<fSeconds>]|<fSeconds> - Set an offset for the campath.\n", cmd0);
            console::message("Current value: %f\n", g_campath.offset_get());
            return;
        } else if (iequals(subcmd, "hold")) {
            if (argc == 3) {
                g_campath.hold_set(std::atoi(args.argv(2)) != 0);
                return;
            }
            console::message(
                "%s hold 0|1 - Whether to hold the campath at start and end (1) or not (0, default).\n"
                "Current value: %i\n",
                cmd0, g_campath.hold_get() ? 1 : 0);
            return;
        }
    }

    console::message("%s add - Adds current demotime and view as keyframe.\n", cmd0);
    console::message("%s enabled 0|1 - Set whether the camera path is active or not. At least 4 keyframes are required for cubic interpolation!\n", cmd0);
    console::message("%s draw [...] - Controls drawing of the camera path.\n", cmd0);
    console::message("%s clear - Removes all [or all selected] keyframes.\n", cmd0);
    console::message("%s print - Prints detailed information.\n", cmd0);
    console::message("%s remove <id> - Removes a keyframe.\n", cmd0);
    console::message("%s load <fileName> - Loads the campath from the file (XML format).\n", cmd0);
    console::message("%s save <fileName> - Saves the campath to the file (XML format).\n", cmd0);
    console::message("%s edit [...] - Edit properties of the path [or selected keyframes].\n", cmd0);
    console::message("%s select [...] - Keyframe selection.\n", cmd0);
    console::message("%s offset [...] - Offset campath.\n", cmd0);
    console::message("%s hold [...] - Hold campath at start and end.\n", cmd0);
}

HINAWW_CON_COMMAND_COMPLETER(mirv_campath) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1,
            {"add", "enabled", "draw", "clear", "print", "remove", "load", "save", "edit", "select", "offset", "hold"},
            out_suggestions);
        return;
    }

    const char* cmd1 = args.argv(1);
    if (iequals(cmd1, "enabled") || iequals(cmd1, "enable") || iequals(cmd1, "hold")) {
        console::suggest_candidates(ctx, 2, {"0", "1"}, out_suggestions);
    } else if (iequals(cmd1, "remove")) {
        const size_t n = std::min<size_t>(g_campath.size(), 32);
        std::vector<std::string> ids;
        ids.reserve(n);
        for (size_t i = 0; i < n; ++i) ids.push_back(std::to_string(i));
        console::suggest_candidates(ctx, 2, ids, out_suggestions);
    } else if (iequals(cmd1, "draw")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2, {"enabled", "keyAxis", "keyCam", "keyIndex"}, out_suggestions);
        } else if (ctx.active_arg == 3) {
            const char* cmd2 = args.argv(2);
            if (iequals(cmd2, "enabled") || iequals(cmd2, "keyAxis") || iequals(cmd2, "keyCam")) {
                console::suggest_candidates(ctx, 3, {"0", "1"}, out_suggestions);
            }
        }
    } else if (iequals(cmd1, "edit")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2,
                {"start", "duration", "position", "angles", "fov", "rotate", "anchor", "interp"},
                out_suggestions);
            return;
        }
        const char* cmd2 = args.argv(2);
        if (ctx.active_arg == 3) {
            if (iequals(cmd2, "start")) {
                console::suggest_candidates(ctx, 3, {"abs", "delta+", "delta-"}, out_suggestions);
            } else if (iequals(cmd2, "position") || iequals(cmd2, "angles") || iequals(cmd2, "fov")) {
                console::suggest_candidates(ctx, 3, {"current"}, out_suggestions);
            } else if (iequals(cmd2, "anchor")) {
                const size_t n = std::min<size_t>(g_campath.size(), 32);
                std::vector<std::string> ids;
                ids.reserve(n);
                for (size_t i = 0; i < n; ++i) ids.push_back("#" + std::to_string(i));
                console::suggest_candidates(ctx, 3, ids, out_suggestions);
            } else if (iequals(cmd2, "interp")) {
                console::suggest_candidates(ctx, 3, {"position", "rotation", "fov"}, out_suggestions);
            }
            return;
        }
        if (ctx.active_arg == 4 && iequals(cmd2, "anchor") && starts_with(args.argv(3), "#")) {
            console::suggest_candidates(ctx, 4, {"current"}, out_suggestions);
            return;
        }
        if (ctx.active_arg == 4 && iequals(cmd2, "interp")) {
            const char* cmd3 = args.argv(3);
            if (iequals(cmd3, "position") || iequals(cmd3, "fov")) {
                console::suggest_candidates(ctx, 4, {"default", "linear", "cubic"}, out_suggestions);
            } else if (iequals(cmd3, "rotation")) {
                console::suggest_candidates(ctx, 4, {"default", "sLinear", "sCubic"}, out_suggestions);
            }
        }
    } else if (iequals(cmd1, "select")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2, {"all", "none", "invert", "add", "current"}, out_suggestions);
        } else if (ctx.active_arg == 3) {
            const char* cmd2 = args.argv(2);
            if (!iequals(cmd2, "all") && !iequals(cmd2, "none") && !iequals(cmd2, "invert")) {
                console::suggest_candidates(ctx, 3, {"current"}, out_suggestions);
            }
        } else if (ctx.active_arg == 4 && iequals(args.argv(2), "add")) {
            console::suggest_candidates(ctx, 4, {"current"}, out_suggestions);
        }
    } else if (iequals(cmd1, "offset")) {
        console::suggest_candidates(ctx, 2, {"none", "current"}, out_suggestions);
    }
}

} // namespace hinaww
