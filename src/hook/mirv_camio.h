#pragma once

#include <fstream>
#include <string>

namespace hinaww {

// ---------------------------------------------------------------------------
// FOV Scaling (1-to-1 with HLAE FovScaling.cpp + mirv_fov_scaling)
// ---------------------------------------------------------------------------
enum class FovScaling {
    Default = 0,
    None,
    AlienSwarm,
    Sdk2013Restricted,
};

FovScaling get_default_fov_scaling();
FovScaling get_fov_scaling();
void set_fov_scaling(FovScaling s);
const char* fov_scaling_to_str(FovScaling s);
bool str_to_fov_scaling(const char* s, FovScaling& out);

double apply_fov_scaling(double width, double height, double fov, FovScaling scaling);
double apply_inverse_fov_scaling(double width, double height, double fov, FovScaling scaling);
double auto_fov_scaling(double width, double height, double fov);
double auto_inverse_fov_scaling(double width, double height, double fov);
double alien_swarm_fov_scaling(double width, double height, double fov);
double alien_swarm_inverse_fov_scaling(double width, double height, double fov);

// ---------------------------------------------------------------------------
// CamIO (.cam v2 format — 1-to-1 with HLAE CamIO.cpp & mirv_camio)
// ---------------------------------------------------------------------------
struct CamData {
    double time = 0.0;
    double x_pos = 0.0;
    double y_pos = 0.0;
    double z_pos = 0.0;
    double x_rot = 0.0; // roll
    double y_rot = 0.0; // pitch
    double z_rot = 0.0; // yaw
    double fov = 90.0;
};

class CamExport {
public:
    explicit CamExport(const std::string& file_path);
    ~CamExport();

    bool is_open() const { return ofs_.is_open() && ofs_.good(); }
    void write_frame(double width, double height, const CamData& data);

private:
    std::ofstream ofs_;
};

class CamImport {
public:
    CamImport(const std::string& file_path, double start_time);
    ~CamImport();

    bool is_bad() const { return bad_; }
    void set_start(double start_time) { start_time_ = start_time; }
    bool get_cam_data(double time, double width, double height, CamData& out);

private:
    enum class ScaleMode { OldNone, OldAlienSwarm, New };

    bool read_data_line(CamData& out);
    double undo_fov_scaling(double width, double height, double fov) const;

    std::ifstream ifs_;
    bool bad_ = false;
    ScaleMode scale_mode_ = ScaleMode::New;
    double start_time_ = 0.0;
    std::streampos data_start_ = 0;
    std::streampos cur_pos_ = 0;
    bool has_last_frame_ = false;
    bool has_final_frame_ = false;
    double first_frame_time_ = 0.0;
    double final_frame_time_ = 0.0;
    CamData last_frame_{};
    CamData next_frame_{};
};

// Global mirv_camio state
class MirvCamIO {
public:
    ~MirvCamIO();
    CamImport* cam_import() const { return import_; }
    CamExport* cam_export() const { return export_; }
    void set_import(CamImport* p);
    void set_export(CamExport* p);
    void shutdown();

private:
    CamImport* import_ = nullptr;
    CamExport* export_ = nullptr;
};

extern MirvCamIO g_mirv_camio;

} // namespace hinaww
