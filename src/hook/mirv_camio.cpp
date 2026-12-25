#include "hook/mirv_camio.h"
#include "hook/console.h"
#include "hook/math_campath.h"
#include "hook/mirv_time.h"
#include "common/string_tools.h"

#include <cmath>
#include <iomanip>
#include <sstream>

namespace hinaww {

namespace {
FovScaling g_fov_scaling = FovScaling::Default;
} // namespace

FovScaling get_default_fov_scaling() {
    // CS2 uses AlienSwarm (Hor+ from 4:3 base) FOV scaling, same as HLAE Source2
    return FovScaling::AlienSwarm;
}

FovScaling get_fov_scaling() {
    return g_fov_scaling == FovScaling::Default ? get_default_fov_scaling() : g_fov_scaling;
}

void set_fov_scaling(FovScaling s) {
    g_fov_scaling = s;
}

const char* fov_scaling_to_str(FovScaling s) {
    switch (s) {
        case FovScaling::Default: return "default";
        case FovScaling::None: return "none";
        case FovScaling::AlienSwarm: return "alienSwarm";
        case FovScaling::Sdk2013Restricted: return "sdk2013Restricted";
    }
    return "[unknown]";
}

bool str_to_fov_scaling(const char* s, FovScaling& out) {
    if (iequals(s, "none")) { out = FovScaling::None; return true; }
    if (iequals(s, "alienSwarm")) { out = FovScaling::AlienSwarm; return true; }
    if (iequals(s, "sdk2013Restricted")) { out = FovScaling::Sdk2013Restricted; return true; }
    if (iequals(s, "default")) { out = FovScaling::Default; return true; }
    return false;
}

double alien_swarm_fov_scaling(double width, double height, double fov) {
    if (height == 0.0) return fov;
    double ratio = (width / height) / (4.0 / 3.0);
    double half_angle = 0.5 * fov * (2.0 * M_PI / 360.0);
    return 2.0 * std::atan(ratio * std::tan(half_angle)) / (2.0 * M_PI / 360.0);
}

double alien_swarm_inverse_fov_scaling(double width, double height, double fov) {
    if (height == 0.0) return fov;
    double ratio = (width / height) / (4.0 / 3.0);
    double t = std::tan(0.5 * fov * (2.0 * M_PI / 360.0));
    return 2.0 * std::atan(t / ratio) / (2.0 * M_PI / 360.0);
}

static double sdk2013_restricted_fov_scaling(double width, double height, double fov) {
    if (height == 0.0) return fov;
    double ratio = (width / height) / (4.0 / 3.0);
    const double ratio_max = 1.85 / (4.0 / 3.0);
    if (ratio > ratio_max) ratio = ratio_max;
    double half_angle = 0.5 * fov * (2.0 * M_PI / 360.0);
    return 2.0 * std::atan(ratio * std::tan(half_angle)) / (2.0 * M_PI / 360.0);
}

static double sdk2013_restricted_inverse_fov_scaling(double width, double height, double fov) {
    if (height == 0.0) return fov;
    double ratio = (width / height) / (4.0 / 3.0);
    const double ratio_max = 1.85 / (4.0 / 3.0);
    if (ratio > ratio_max) ratio = ratio_max;
    double t = std::tan(0.5 * fov * (2.0 * M_PI / 360.0));
    return 2.0 * std::atan(t / ratio) / (2.0 * M_PI / 360.0);
}

double apply_fov_scaling(double width, double height, double fov, FovScaling scaling) {
    switch (scaling) {
        case FovScaling::AlienSwarm: return alien_swarm_fov_scaling(width, height, fov);
        case FovScaling::Sdk2013Restricted: return sdk2013_restricted_fov_scaling(width, height, fov);
        default: return fov;
    }
}

double apply_inverse_fov_scaling(double width, double height, double fov, FovScaling scaling) {
    switch (scaling) {
        case FovScaling::AlienSwarm: return alien_swarm_inverse_fov_scaling(width, height, fov);
        case FovScaling::Sdk2013Restricted: return sdk2013_restricted_inverse_fov_scaling(width, height, fov);
        default: return fov;
    }
}

double auto_fov_scaling(double width, double height, double fov) {
    return apply_fov_scaling(width, height, fov, get_fov_scaling());
}

double auto_inverse_fov_scaling(double width, double height, double fov) {
    return apply_inverse_fov_scaling(width, height, fov, get_fov_scaling());
}

// ---------------------------------------------------------------------------
// CamExport (.cam v2)
// ---------------------------------------------------------------------------
CamExport::CamExport(const std::string& file_path) {
    std::string dir = parent_directory(file_path);
    if (!dir.empty()) ensure_directories(dir);
    ofs_.open(file_path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (ofs_.is_open()) {
        ofs_ << "advancedfx Cam\n";
        ofs_ << "version 2\n";
        ofs_ << "channels time xPosition yPosition zPosition xRotation yRotation zRotation fov\n";
        ofs_ << "DATA\n";
        ofs_ << std::fixed << std::setprecision(6);
    }
}

CamExport::~CamExport() {
    if (ofs_.is_open()) ofs_.close();
}

void CamExport::write_frame(double width, double height, const CamData& d) {
    if (!ofs_.is_open()) return;
    ofs_ << d.time << ' '
         << d.x_pos << ' ' << d.y_pos << ' ' << d.z_pos << ' '
         << d.x_rot << ' ' << d.y_rot << ' ' << d.z_rot << ' '
         << auto_fov_scaling(width, height, d.fov) << '\n';
}

// ---------------------------------------------------------------------------
// CamImport (.cam v1/v2)
// ---------------------------------------------------------------------------
static void strip_cr(std::string& s) {
    if (!s.empty() && s.back() == '\r') s.pop_back();
}

CamImport::CamImport(const std::string& file_path, double start_time)
    : ifs_(file_path, std::ios::in | std::ios::binary), start_time_(start_time) {
    if (!ifs_.is_open()) {
        bad_ = true;
        return;
    }

    std::string magic;
    if (!std::getline(ifs_, magic, '\n')) {
        bad_ = true;
        return;
    }
    strip_cr(magic);
    if (magic != "advancedfx Cam") {
        bad_ = true;
        return;
    }

    int version = 0;
    std::string line;
    while (std::getline(ifs_, line, '\n')) {
        strip_cr(line);
        std::istringstream iss(line);
        std::string verb;
        iss >> verb;
        if (verb == "DATA") break;
        if (verb == "version") {
            iss >> version;
        } else if (verb == "scaleFov") {
            std::string arg;
            iss >> arg;
            scale_mode_ = (arg == "alienSwarm") ? ScaleMode::OldAlienSwarm : ScaleMode::OldNone;
        }
    }

    if (version < 1 || version > 2) {
        bad_ = true;
        return;
    }
    data_start_ = ifs_.tellg();
}

CamImport::~CamImport() {
    if (ifs_.is_open()) ifs_.close();
}

double CamImport::undo_fov_scaling(double width, double height, double fov) const {
    if (scale_mode_ == ScaleMode::New) return auto_inverse_fov_scaling(width, height, fov);
    if (scale_mode_ == ScaleMode::OldAlienSwarm) return alien_swarm_inverse_fov_scaling(width, height, fov);
    return fov;
}

bool CamImport::read_data_line(CamData& out) {
    std::string line;
    if (!std::getline(ifs_, line, '\n')) return false;
    strip_cr(line);
    std::istringstream iss(line);
    iss >> out.time >> out.x_pos >> out.y_pos >> out.z_pos
        >> out.x_rot >> out.y_rot >> out.z_rot >> out.fov;
    return !iss.fail();
}

bool CamImport::get_cam_data(double time, double width, double height, CamData& out) {
    if (bad_) return false;
    if (time - start_time_ < 0.0) return false;
    if (has_final_frame_ && final_frame_time_ - first_frame_time_ < time - start_time_) return false;

    if (!has_last_frame_) {
        cur_pos_ = ifs_.tellg();
        has_last_frame_ = read_data_line(last_frame_);
        if (!has_last_frame_) return false;
        first_frame_time_ = last_frame_.time;
        next_frame_ = last_frame_;
    }

    // Rewind if time moved backwards
    if (last_frame_.time - first_frame_time_ > time - start_time_) {
        ifs_.clear();
        ifs_.seekg(data_start_, std::ios::beg);
        cur_pos_ = data_start_;
        if (!read_data_line(last_frame_)) return false;
        next_frame_ = last_frame_;
        has_final_frame_ = false;
    }

    while (next_frame_.time - first_frame_time_ < time - start_time_) {
        last_frame_ = next_frame_;
        cur_pos_ = ifs_.tellg();
        if (!read_data_line(next_frame_)) {
            final_frame_time_ = last_frame_.time;
            has_final_frame_ = true;
            return false;
        }
    }

    double org_time = time - start_time_ + first_frame_time_;
    double delta = next_frame_.time - last_frame_.time;
    double t = delta != 0.0 ? ((org_time - last_frame_.time) / delta) : 0.0;

    math::Quaternion q_last = math::Quaternion::from_qr_euler(
        math::QREulerAngles::from_q_euler(math::QEulerAngles(last_frame_.y_rot, last_frame_.z_rot, last_frame_.x_rot)));
    math::Quaternion q_next = math::Quaternion::from_qr_euler(
        math::QREulerAngles::from_q_euler(math::QEulerAngles(next_frame_.y_rot, next_frame_.z_rot, next_frame_.x_rot)));
    if (math::dot_product(q_next, q_last) < 0.0) q_next = -1.0 * q_next;

    math::QEulerAngles rot = q_last.slerp(q_next, t).to_qr_euler().to_q_euler();

    out.time = time;
    out.x_pos = (1.0 - t) * last_frame_.x_pos + t * next_frame_.x_pos;
    out.y_pos = (1.0 - t) * last_frame_.y_pos + t * next_frame_.y_pos;
    out.z_pos = (1.0 - t) * last_frame_.z_pos + t * next_frame_.z_pos;
    out.x_rot = rot.roll;
    out.y_rot = rot.pitch;
    out.z_rot = rot.yaw;
    out.fov = (1.0 - t) * undo_fov_scaling(width, height, last_frame_.fov) +
              t * undo_fov_scaling(width, height, next_frame_.fov);
    return true;
}

// ---------------------------------------------------------------------------
// MirvCamIO global & console commands
// ---------------------------------------------------------------------------
MirvCamIO g_mirv_camio;

MirvCamIO::~MirvCamIO() {
    shutdown();
}

void MirvCamIO::set_import(CamImport* p) {
    delete import_;
    import_ = p;
}

void MirvCamIO::set_export(CamExport* p) {
    delete export_;
    export_ = p;
}

void MirvCamIO::shutdown() {
    delete import_;
    import_ = nullptr;
    delete export_;
    export_ = nullptr;
}

HINAWW_CON_COMMAND(mirv_camio, "Import / export camera motion data (.cam)") {
    int argc = args.argc();
    const char* cmd0 = args.argv(0);

    if (argc >= 2) {
        const char* cmd1 = args.argv(1);
        if (iequals(cmd1, "export")) {
            if (argc >= 3) {
                const char* cmd2 = args.argv(2);
                if (iequals(cmd2, "start") && argc >= 4) {
                    g_mirv_camio.set_export(new CamExport(args.argv(3)));
                    return;
                } else if (iequals(cmd2, "end")) {
                    if (g_mirv_camio.cam_export()) {
                        g_mirv_camio.set_export(nullptr);
                    } else {
                        console::warning("No cam export was active.\n");
                    }
                    return;
                }
            }
            console::message(
                "%s export start <fileName> - Starts exporting to file <fileName>.\n"
                "%s export end - Stops exporting.\n",
                cmd0, cmd0);
            return;
        } else if (iequals(cmd1, "import")) {
            if (argc >= 3) {
                const char* cmd2 = args.argv(2);
                if (iequals(cmd2, "start") && argc >= 4) {
                    auto* imp = new CamImport(args.argv(3),
#ifndef HINAWW_UNIT_TEST
                        g_mirv_time.get_time()
#else
                        0.0
#endif
                    );
                    g_mirv_camio.set_import(imp);
                    if (imp->is_bad()) {
                        console::warning("Error importing CAM file \"%s\"\n", args.argv(3));
                    }
                    return;
                } else if (iequals(cmd2, "end")) {
                    g_mirv_camio.set_import(nullptr);
                    return;
                }
            }
            console::message(
                "%s import start <fileName> - Starts importing cam from file <fileName>.\n"
                "%s import end - Stops importing.\n",
                cmd0, cmd0);
            return;
        }
    }

    console::message(
        "%s export [...] - Controls export of new camera motion data.\n"
        "%s import [...] - Controls import of new camera motion data.\n",
        cmd0, cmd0);
}

HINAWW_CON_COMMAND(mirv_fov_scaling, "Set default FOV scaling") {
    int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        FovScaling fs;
        if (str_to_fov_scaling(args.argv(1), fs)) {
            set_fov_scaling(fs);
        } else {
            console::warning("Error: \"%s\" is not a valid fovScaling.\n", args.argv(1));
        }
        return;
    }
    console::message(
        "%s default|none|alienSwarm|sdk2013Restricted - Set default fov scaling.\n"
        "Current: %s\n"
        "Default: %s\n",
        arg0, fov_scaling_to_str(g_fov_scaling), fov_scaling_to_str(get_default_fov_scaling()));
}

HINAWW_CON_COMMAND_COMPLETER(mirv_camio) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"export", "import"}, out_suggestions);
    } else if (ctx.active_arg == 2 && (iequals(args.argv(1), "export") || iequals(args.argv(1), "import"))) {
        console::suggest_candidates(ctx, 2, {"start", "end"}, out_suggestions);
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_fov_scaling) {
    auto ctx = console::parse_completion_context(args, raw_line);
    console::suggest_candidates(ctx, 1, {"default", "none", "alienSwarm", "sdk2013Restricted"}, out_suggestions);
}

} // namespace hinaww
