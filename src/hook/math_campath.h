#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace hinaww {
namespace math {

inline constexpr double kEps = 1.0e-6;

double angle_mod_deg(double x);

// Quake coordinate system: X=forward, Y=left, Z=up; right-hand grip rule.
void make_vectors(double r_forward, double r_left, double r_up,
                  double (&out_forward)[3], double (&out_right)[3], double (&out_up)[3]);

bool lu_decomposition(const double matrix[4][4], unsigned char out_p[4], unsigned char out_q[4],
                      double out_l[4][4], double out_u[4][4]);
void solve_with_lu(const double l[4][4], const double u[4][4], const unsigned char p[4],
                   const unsigned char q[4], const double b[4], double out_x[4]);

void spline(const double x[], const double y[], int n,
            bool y1_natural, double yp1, bool yn_natural, double ypn, double y2[]);
void splint(const double xa[], const double ya[], const double y2a[], int n, double x, double* y);

double getang(const double qi[4], const double qf[4], double e[3]);

void qspline_init(int n, int maxit, double tol, const double wi[3], const double wf[3],
                  const double x[], double y[][4],
                  double h[], double dtheta[], double e[][3], double w[][3]);
void qspline_interp(int n, double xi, const double x[], const double y[][4],
                    const double h[], const double dtheta[], const double e[][3], const double w[][3],
                    double q[4], double omega[3], double alpha[3]);

struct Vector3 {
    double x = 0.0, y = 0.0, z = 0.0;

    Vector3() = default;
    Vector3(double vx, double vy, double vz) : x(vx), y(vy), z(vz) {}

    Vector3 operator+(const Vector3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vector3 operator-(const Vector3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vector3 operator*(double s) const { return {x * s, y * s, z * s}; }
    Vector3 operator/(double s) const { return {x / s, y / s, z / s}; }
    Vector3& operator+=(const Vector3& o) { x += o.x; y += o.y; z += o.z; return *this; }
    Vector3& operator-=(const Vector3& o) { x -= o.x; y -= o.y; z -= o.z; return *this; }
    Vector3& operator*=(double s) { x *= s; y *= s; z *= s; return *this; }
    Vector3& operator/=(double s) { x /= s; y /= s; z /= s; return *this; }

    double length() const;
    Vector3 normalize();
};

inline Vector3 operator*(double s, const Vector3& v) { return v * s; }

struct QEulerAngles {
    double pitch = 0.0;
    double yaw = 0.0;
    double roll = 0.0;
    QEulerAngles() = default;
    QEulerAngles(double p, double y, double r) : pitch(p), yaw(y), roll(r) {}
};

struct QREulerAngles {
    double pitch = 0.0;
    double yaw = 0.0;
    double roll = 0.0;
    QREulerAngles() = default;
    QREulerAngles(double p, double y, double r) : pitch(p), yaw(y), roll(r) {}

    static QREulerAngles from_q_euler(QEulerAngles a);
    QEulerAngles to_q_euler() const;
};

struct Quaternion {
    double w = 1.0, x = 0.0, y = 0.0, z = 0.0;

    Quaternion() = default;
    Quaternion(double qw, double qx, double qy, double qz) : w(qw), x(qx), y(qy), z(qz) {}

    static Quaternion from_qr_euler(QREulerAngles a);

    double norm() const;
    Quaternion normalized() const;
    Quaternion conjugate() const { return {w, -x, -y, -z}; }
    double get_ang(const Quaternion& o, Vector3& out_axis) const;
    Quaternion slerp(const Quaternion& o, double t) const;
    QREulerAngles to_qr_euler() const;
};

Quaternion operator+(Quaternion a, Quaternion b);
Quaternion operator*(double s, Quaternion q);
Quaternion operator*(Quaternion a, Quaternion b);
double dot_product(Quaternion a, Quaternion b);

} // namespace math

// ---------------------------------------------------------------------------
// CamPath — 100% 1-to-1 with advancedfx/shared/CamPath
// ---------------------------------------------------------------------------
struct CamPathValue {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
    math::Quaternion r;
    double fov = 90.0;
    bool selected = false;

    CamPathValue() = default;
    CamPathValue(double vx, double vy, double vz, double pitch, double yaw, double roll, double vfov);
    CamPathValue(double vx, double vy, double vz, double qw, double qx, double qy, double qz, double vfov, bool sel);
};

class CamPath {
public:
    enum DoubleInterp {
        DI_DEFAULT = 0,
        DI_LINEAR = 1,
        DI_CUBIC = 2,
        _DI_COUNT = 3,
    };

    enum QuaternionInterp {
        QI_DEFAULT = 0,
        QI_SLINEAR = 1,
        QI_SCUBIC = 2,
        _QI_COUNT = 3,
    };

    static bool double_interp_from_str(const char* value, DoubleInterp& out);
    static const char* double_interp_to_str(DoubleInterp value);
    static bool quat_interp_from_str(const char* value, QuaternionInterp& out);
    static const char* quat_interp_to_str(QuaternionInterp value);

    using MapType = std::map<double, CamPathValue>;
    using ChangedFn = void (*)(void* user_data);

    CamPath() = default;

    void enabled_set(bool enable) { enabled_ = enable; }
    bool enabled_get() const { return enabled_; }

    void hold_set(bool hold) { hold_ = hold; }
    bool hold_get() const { return hold_; }

    void offset_set(double value) { offset_ = value; notify_changed(); }
    double offset_get() const { return offset_; }

    void position_interp_set(DoubleInterp value) { pos_interp_ = value; invalidate_cache(); notify_changed(); }
    DoubleInterp position_interp_get() const { return pos_interp_; }

    void rotation_interp_set(QuaternionInterp value) { rot_interp_ = value; invalidate_cache(); notify_changed(); }
    QuaternionInterp rotation_interp_get() const { return rot_interp_; }

    void fov_interp_set(DoubleInterp value) { fov_interp_ = value; invalidate_cache(); notify_changed(); }
    DoubleInterp fov_interp_get() const { return fov_interp_; }

    void add(double time, const CamPathValue& value);
    void remove(double time);
    void clear();

    size_t size() const { return map_.size(); }
    const MapType& points() const { return map_; }
    double lower_bound() const { return map_.empty() ? 0.0 : map_.cbegin()->first; }
    double upper_bound() const { return map_.empty() ? 0.0 : map_.crbegin()->first; }
    double duration() const { return map_.size() < 2 ? 0.0 : (upper_bound() - lower_bound()); }

    bool can_eval() const;
    CamPathValue eval(double t) const;

    // 100% HLAE XML compatible Save / Load
    bool save(const std::string& file_path) const;
    bool load(const std::string& file_path);

    size_t select_all();
    void select_none();
    size_t select_invert();
    size_t select_add(size_t min_idx, size_t max_idx);
    size_t select_add(double min_time, size_t count);
    size_t select_add(double min_time, double max_time);

    void set_start(double t, bool relative = false);
    void set_duration(double t);
    void set_position(double x, double y, double z, bool set_x = true, bool set_y = true, bool set_z = true);
    void set_angles(double pitch, double yaw, double roll, bool set_pitch = true, bool set_yaw = true, bool set_roll = true);
    void set_fov(double fov);
    void rotate(double pitch, double yaw, double roll);
    void anchor_transform(double ax, double ay, double az, double apitch, double ayaw, double aroll,
                          double dx, double dy, double dz, double dpitch, double dyaw, double droll);

    void on_changed_add(ChangedFn fn, void* user_data);
    void on_changed_remove(ChangedFn fn, void* user_data);

private:
    bool has_any_selected() const;
    void invalidate_cache() const { cache_dirty_ = true; }
    void rebuild_cache() const;
    void notify_changed();

    double eval_double_channel(double t, DoubleInterp method,
                               const std::vector<double>& vals,
                               const std::vector<double>& y2) const;
    math::Quaternion eval_quat(double t) const;
    bool eval_selected(double t) const;

    MapType map_;
    double offset_ = 0.0;
    bool enabled_ = false;
    bool hold_ = false;
    DoubleInterp pos_interp_ = DI_DEFAULT;
    QuaternionInterp rot_interp_ = QI_DEFAULT;
    DoubleInterp fov_interp_ = DI_DEFAULT;

    // Cached spline arrays (rebuilt lazily)
    mutable bool cache_dirty_ = true;
    mutable std::vector<double> t_;
    mutable std::vector<double> x_, x2_;
    mutable std::vector<double> y_, y2_;
    mutable std::vector<double> z_, z2_;
    mutable std::vector<double> fov_, fov2_;
    mutable std::vector<math::Quaternion> q_;
    mutable std::vector<std::array<double, 4>> q_y_;
    mutable std::vector<double> q_h_;
    mutable std::vector<double> q_dtheta_;
    mutable std::vector<std::array<double, 3>> q_e_;
    mutable std::vector<std::array<double, 3>> q_w_;

    struct Listener {
        ChangedFn fn;
        void* user_data;
    };
    std::list<Listener> listeners_;
};

} // namespace hinaww
