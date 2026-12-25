#include "hook/math_campath.h"
#include "common/string_tools.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace hinaww {
namespace math {

// ---------------------------------------------------------------------------
// Basic Quake / Source math helpers (exact port of AfxMath.cpp)
// ---------------------------------------------------------------------------
double angle_mod_deg(double x) {
    x = std::fmod(x + 180.0, 360.0);
    if (x < 0.0) x += 360.0;
    return x - 180.0;
}

void make_vectors(double r_forward, double r_left, double r_up,
                  double (&out_forward)[3], double (&out_right)[3], double (&out_up)[3]) {
    double angle = r_up * (M_PI * 2.0 / 360.0);
    double sy = std::sin(angle), cy = std::cos(angle);
    angle = r_left * (M_PI * 2.0 / 360.0);
    double sp = std::sin(angle), cp = std::cos(angle);
    angle = r_forward * (M_PI * 2.0 / 360.0);
    double sr = std::sin(angle), cr = std::cos(angle);

    out_forward[0] = cp * cy;
    out_forward[1] = cp * sy;
    out_forward[2] = -sp;

    out_right[0] = (-1.0 * sr * sp * cy + -1.0 * cr * -sy);
    out_right[1] = (-1.0 * sr * sp * sy + -1.0 * cr * cy);
    out_right[2] = -1.0 * sr * cp;

    out_up[0] = (cr * sp * cy + -sr * -sy);
    out_up[1] = (cr * sp * sy + -sr * cy);
    out_up[2] = cr * cp;
}

bool lu_decomposition(const double matrix[4][4], unsigned char out_p[4], unsigned char out_q[4],
                      double out_l[4][4], double out_u[4][4]) {
    for (int i = 0; i < 4; ++i) {
        out_p[i] = static_cast<unsigned char>(i);
        out_q[i] = static_cast<unsigned char>(i);
        for (int j = 0; j < 4; ++j) out_u[i][j] = matrix[i][j];
    }

    for (int n = 0; n < 3; ++n) {
        int t = -1;
        double max_val = 0.0;
        for (int i = n; i < 4; ++i) {
            double tabs = std::abs(out_u[i][n]);
            if (max_val < tabs) {
                t = i;
                max_val = tabs;
            }
        }
        if (t < 0) return false;
        if (n != t) {
            std::swap(out_p[n], out_p[t]);
            for (int i = 0; i < 4; ++i) std::swap(out_u[n][i], out_u[t][i]);
        }
        for (int i = n + 1; i < 4; ++i) {
            out_u[i][n] /= out_u[n][n];
            for (int j = n + 1; j < 4; ++j) {
                out_u[i][j] -= out_u[i][n] * out_u[n][j];
            }
        }
    }

    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < i; ++j) {
            out_l[i][j] = out_u[i][j];
            out_u[i][j] = 0.0;
        }
        out_l[i][i] = 1.0;
        for (int j = i + 1; j < 4; ++j) out_l[i][j] = 0.0;
    }
    return true;
}

void solve_with_lu(const double l[4][4], const double u[4][4], const unsigned char p[4],
                   const unsigned char q[4], const double b[4], double out_x[4]) {
    double y[4];
    for (int i = 0; i < 4; ++i) {
        double sum = 0.0;
        for (int k = 0; k < i; ++k) sum += l[i][k] * y[k];
        y[i] = (b[p[i]] - sum) / l[i][i];
    }
    for (int i = 3; i >= 0; --i) {
        double sum = 0.0;
        for (int k = i + 1; k < 4; ++k) sum += u[i][k] * out_x[q[k]];
        out_x[q[i]] = (y[i] - sum) / u[i][i];
    }
}

// Numerical Recipes cubic spline (identical to HLAE AfxMath.cpp)
void spline(const double x[], const double y[], int n,
            bool y1_natural, double yp1, bool yn_natural, double ypn, double y2[]) {
    std::vector<double> u(static_cast<size_t>(n - 1));
    if (y1_natural) {
        y2[0] = u[0] = 0.0;
    } else {
        y2[0] = -0.5;
        u[0] = (3.0 / (x[1] - x[0])) * ((y[1] - y[0]) / (x[1] - x[0]) - yp1);
    }

    for (int i = 1; i <= n - 2; ++i) {
        double sig = (x[i] - x[i - 1]) / (x[i + 1] - x[i - 1]);
        double p = sig * y2[i - 1] + 2.0;
        y2[i] = (sig - 1.0) / p;
        u[i] = (y[i + 1] - y[i]) / (x[i + 1] - x[i]) - (y[i] - y[i - 1]) / (x[i] - x[i - 1]);
        u[i] = (6.0 * u[i] / (x[i + 1] - x[i - 1]) - sig * u[i - 1]) / p;
    }

    double qn, un;
    if (yn_natural) {
        qn = un = 0.0;
    } else {
        qn = 0.5;
        un = (3.0 / (x[n - 1] - x[n - 2])) * (ypn - (y[n - 1] - y[n - 2]) / (x[n - 1] - x[n - 2]));
    }

    y2[n - 1] = (un - qn * u[n - 2]) / (qn * y2[n - 2] + 1.0);
    for (int k = n - 2; k >= 0; --k) {
        y2[k] = y2[k] * y2[k + 1] + u[k];
    }
}

void splint(const double xa[], const double ya[], const double y2a[], int n, double x, double* y) {
    int klo = 0;
    int khi = n - 1;
    while (khi - klo > 1) {
        int k = (khi + klo) >> 1;
        if (xa[k] > x) khi = k;
        else klo = k;
    }
    double h = xa[khi] - xa[klo];
    if (h == 0.0) {
        *y = ya[klo];
        return;
    }
    double a = (xa[khi] - x) / h;
    double b = (x - xa[klo]) / h;
    *y = a * ya[klo] + b * ya[khi] +
         ((a * a * a - a) * y2a[klo] + (b * b * b - b) * y2a[khi]) * (h * h) / 6.0;
}

// ---------------------------------------------------------------------------
// qspline CC0 by James McEnnan (thread-safe refactor, identical math to HLAE)
// ---------------------------------------------------------------------------
namespace {

double unvec(const double a[3], double au[3]) {
    double amag = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (amag > 0.0) {
        au[0] = a[0] / amag;
        au[1] = a[1] / amag;
        au[2] = a[2] / amag;
    } else {
        au[0] = au[1] = au[2] = 0.0;
    }
    return amag;
}

void crossp(const double b[3], const double c[3], double a[3]) {
    a[0] = b[1] * c[2] - b[2] * c[1];
    a[1] = b[2] * c[0] - b[0] * c[2];
    a[2] = b[0] * c[1] - b[1] * c[0];
}

int bd(const double e[3], double dtheta, int flag, const double xin[3], double xout[3]) {
    if (dtheta > kEps) {
        double ca = std::cos(dtheta);
        double sa = std::sin(dtheta);
        double b1, b2;
        if (flag == 0) {
            b1 = 0.5 * dtheta * sa / (1.0 - ca);
            b2 = 0.5 * dtheta;
        } else if (flag == 1) {
            b1 = sa / dtheta;
            b2 = (ca - 1.0) / dtheta;
        } else {
            return -1;
        }
        double b0 = xin[0] * e[0] + xin[1] * e[1] + xin[2] * e[2];
        double temp1[3], temp2[3];
        crossp(e, xin, temp2);
        crossp(temp2, e, temp1);
        for (int i = 0; i < 3; ++i) xout[i] = b0 * e[i] + b1 * temp1[i] + b2 * temp2[i];
    } else {
        for (int i = 0; i < 3; ++i) xout[i] = xin[i];
    }
    return 0;
}

void rf(const double e[3], double dtheta, const double win[3], double rhs[3]) {
    if (dtheta > kEps) {
        double ca = std::cos(dtheta);
        double sa = std::sin(dtheta);
        double temp1[3], temp2[3];
        crossp(e, win, temp2);
        crossp(temp2, e, temp1);
        double dot = win[0] * e[0] + win[1] * e[1] + win[2] * e[2];
        double mag = win[0] * win[0] + win[1] * win[1] + win[2] * win[2];
        double c1 = 1.0 - ca;
        double r0 = 0.5 * (mag - dot * dot) * (dtheta - sa) / c1;
        double r1 = dot * (dtheta * sa - 2.0 * c1) / (dtheta * c1);
        for (int i = 0; i < 3; ++i) rhs[i] = r0 * e[i] + r1 * temp1[i];
    } else {
        for (int i = 0; i < 3; ++i) rhs[i] = 0.0;
    }
}

void rates(int n, int maxit, double tol, const double wi[3], const double wf[3], const double h[],
           double a[], double b[], double c[], const double dtheta[], double e[][3],
           double w[][3], double wprev[][3]) {
    int iter = 0;
    double dw = 0.0;
    double temp1[3], temp2[3];
    do {
        for (int i = 1; i < n - 1; ++i)
            for (int j = 0; j < 3; ++j)
                wprev[i][j] = w[i][j];

        for (int i = 1; i < n - 1; ++i) {
            a[i] = 2.0 / h[i - 1];
            b[i] = 4.0 / h[i - 1] + 4.0 / h[i];
            c[i] = 2.0 / h[i];
            rf(e[i - 1], dtheta[i - 1], wprev[i], temp1);
            for (int j = 0; j < 3; ++j) {
                w[i][j] = 6.0 * (dtheta[i - 1] * e[i - 1][j] / (h[i - 1] * h[i - 1]) +
                                 dtheta[i] * e[i][j] / (h[i] * h[i])) -
                          temp1[j];
            }
        }

        bd(e[0], dtheta[0], 1, wi, temp1);
        bd(e[n - 2], dtheta[n - 2], 0, wf, temp2);
        for (int j = 0; j < 3; ++j) {
            w[1][j] -= a[1] * temp1[j];
            w[n - 2][j] -= c[n - 2] * temp2[j];
        }

        for (int i = 1; i < n - 2; ++i) {
            b[i + 1] -= c[i] * a[i + 1] / b[i];
            for (int j = 0; j < 3; ++j) {
                bd(e[i], dtheta[i], 1, w[i], temp1);
                w[i + 1][j] -= temp1[j] * a[i + 1] / b[i];
            }
        }

        for (int j = 0; j < 3; ++j) w[n - 2][j] /= b[n - 2];

        for (int i = n - 3; i > 0; --i) {
            bd(e[i], dtheta[i], 0, w[i + 1], temp1);
            for (int j = 0; j < 3; ++j) w[i][j] = (w[i][j] - c[i] * temp1[j]) / b[i];
        }

        dw = 0.0;
        for (int i = 1; i < n - 1; ++i)
            for (int j = 0; j < 3; ++j)
                dw += (w[i][j] - wprev[i][j]) * (w[i][j] - wprev[i][j]);
        dw = std::sqrt(dw);
    } while (iter++ < maxit && dw > tol);

    for (int j = 0; j < 3; ++j) {
        w[0][j] = wi[j];
        w[n - 1][j] = wf[j];
    }
}

struct Slew3Coeffs {
    double a[3][3] = {};
    double b[3][3] = {};
    double c[2][3] = {};
    double d[3] = {};
};

void slew3_init_local(Slew3Coeffs& sc, double dt, double dtheta, const double e[3],
                      const double wi[3], const double wf[3]) {
    if (dt <= 0.0) return;
    double sa = std::sin(dtheta);
    double ca = std::cos(dtheta);
    double bvec[3];
    if (dtheta > kEps) {
        double c1 = 0.5 * sa * dtheta / (1.0 - ca);
        double c2 = 0.5 * dtheta;
        double b0 = e[0] * wf[0] + e[1] * wf[1] + e[2] * wf[2];
        double bvec1[3], bvec2[3];
        crossp(e, wf, bvec2);
        crossp(bvec2, e, bvec1);
        for (int i = 0; i < 3; ++i) bvec[i] = b0 * e[i] + c1 * bvec1[i] + c2 * bvec2[i];
    } else {
        for (int i = 0; i < 3; ++i) bvec[i] = wf[i];
    }

    for (int i = 0; i < 3; ++i) {
        sc.b[0][i] = wi[i];
        sc.a[2][i] = e[i] * dtheta;
        sc.b[2][i] = bvec[i];
        sc.a[0][i] = sc.b[0][i] * dt;
        sc.a[1][i] = sc.b[2][i] * dt - 3.0 * sc.a[2][i];
        sc.b[1][i] = (2.0 * sc.a[0][i] + 2.0 * sc.a[1][i]) / dt;
        sc.c[0][i] = (2.0 * sc.b[0][i] + sc.b[1][i]) / dt;
        sc.c[1][i] = (sc.b[1][i] + 2.0 * sc.b[2][i]) / dt;
        sc.d[i] = (sc.c[0][i] + sc.c[1][i]) / dt;
    }
}

void slew3_eval_local(const Slew3Coeffs& sc, double t, double dt, const double qi[4],
                      double q[4], double omega[3], double alpha[3]) {
    if (dt <= 0.0) {
        for (int i = 0; i < 4; ++i) q[i] = qi[i];
        return;
    }
    double x = t / dt;
    double x1_0 = x - 1.0;
    double x1_1 = x1_0 * x1_0;
    double th0[3], th1[3], th2[3];
    for (int i = 0; i < 3; ++i) {
        th0[i] = ((x * sc.a[2][i] + x1_0 * sc.a[1][i]) * x + x1_1 * sc.a[0][i]) * x;
        th1[i] = (x * sc.b[2][i] + x1_0 * sc.b[1][i]) * x + x1_1 * sc.b[0][i];
        th2[i] = x * sc.c[1][i] + x1_0 * sc.c[0][i];
    }
    double u[3];
    double ang = unvec(th0, u);
    double ca = std::cos(0.5 * ang);
    double sa = std::sin(0.5 * ang);

    q[0] = ca * qi[0] + sa * (u[2] * qi[1] - u[1] * qi[2] + u[0] * qi[3]);
    q[1] = ca * qi[1] + sa * (-u[2] * qi[0] + u[0] * qi[2] + u[1] * qi[3]);
    q[2] = ca * qi[2] + sa * (u[1] * qi[0] - u[0] * qi[1] + u[2] * qi[3]);
    q[3] = ca * qi[3] + sa * (-u[0] * qi[0] - u[1] * qi[1] - u[2] * qi[2]);

    if (omega) {
        for (int i = 0; i < 3; ++i) omega[i] = th1[i];
    }
    if (alpha) {
        for (int i = 0; i < 3; ++i) alpha[i] = th2[i];
    }
}

} // namespace

double getang(const double qi[4], const double qf[4], double e[3]) {
    double temp[3];
    temp[0] = qi[3] * qf[0] - qi[0] * qf[3] - qi[1] * qf[2] + qi[2] * qf[1];
    temp[1] = qi[3] * qf[1] - qi[1] * qf[3] - qi[2] * qf[0] + qi[0] * qf[2];
    temp[2] = qi[3] * qf[2] - qi[2] * qf[3] - qi[0] * qf[1] + qi[1] * qf[0];
    double ca = qi[0] * qf[0] + qi[1] * qf[1] + qi[2] * qf[2] + qi[3] * qf[3];
    double sa = unvec(temp, e);
    return 2.0 * std::atan2(sa, ca);
}

void qspline_init(int n, int maxit, double tol, const double wi[3], const double wf[3],
                  const double x[], double y[][4],
                  double h[], double dtheta[], double e[][3], double w[][3]) {
    if (n < 4) return;
    std::vector<std::array<double, 3>> wprev(static_cast<size_t>(n));
    std::vector<double> a(static_cast<size_t>(n - 1));
    std::vector<double> b(static_cast<size_t>(n - 1));
    std::vector<double> c(static_cast<size_t>(n - 1));

    for (int i = 0; i < n; ++i)
        for (int j = 0; j < 3; ++j)
            w[i][j] = 0.0;

    for (int i = 0; i < n - 1; ++i) {
        h[i] = x[i + 1] - x[i];
        if (h[i] <= 0.0) return;
    }

    for (int i = 0; i < n - 1; ++i) dtheta[i] = getang(y[i], y[i + 1], e[i]);

    rates(n, maxit, tol, wi, wf, h, a.data(), b.data(), c.data(), dtheta, e, w,
          reinterpret_cast<double (*)[3]>(wprev.data()));
}

void qspline_interp(int n, double xi, const double x[], const double y[][4],
                    const double h[], const double dtheta[], const double e[][3], const double w[][3],
                    double q[4], double omega[3], double alpha[3]) {
    int klo = 0;
    int khi = n - 1;
    while (khi - klo > 1) {
        int k = (khi + klo) >> 1;
        if (x[k] > xi) khi = k;
        else klo = k;
    }
    Slew3Coeffs sc;
    slew3_init_local(sc, h[klo], dtheta[klo], e[klo], w[klo], w[klo + 1]);
    slew3_eval_local(sc, xi - x[klo], h[klo], y[klo], q, omega, alpha);
}

// ---------------------------------------------------------------------------
// Vector3 / Euler / Quaternion
// ---------------------------------------------------------------------------
double Vector3::length() const {
    return std::sqrt(x * x + y * y + z * z);
}

Vector3 Vector3::normalize() {
    double l = length();
    if (l != 0.0) *this /= l;
    return *this;
}

QREulerAngles QREulerAngles::from_q_euler(QEulerAngles a) {
    return {M_PI * a.pitch / 180.0, M_PI * a.yaw / 180.0, M_PI * a.roll / 180.0};
}

QEulerAngles QREulerAngles::to_q_euler() const {
    return {180.0 * pitch / M_PI, 180.0 * yaw / M_PI, 180.0 * roll / M_PI};
}

Quaternion operator+(Quaternion a, Quaternion b) {
    return {a.w + b.w, a.x + b.x, a.y + b.y, a.z + b.z};
}

Quaternion operator*(double s, Quaternion q) {
    return {s * q.w, s * q.x, s * q.y, s * q.z};
}

Quaternion operator*(Quaternion a, Quaternion b) {
    return {
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
    };
}

double dot_product(Quaternion a, Quaternion b) {
    return a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
}

Quaternion Quaternion::from_qr_euler(QREulerAngles a) {
    double ph = 0.5 * a.pitch;
    Quaternion q_pitch(std::cos(ph), 0.0, std::sin(ph), 0.0);
    double yh = 0.5 * a.yaw;
    Quaternion q_yaw(std::cos(yh), 0.0, 0.0, std::sin(yh));
    double rh = 0.5 * a.roll;
    Quaternion q_roll(std::cos(rh), std::sin(rh), 0.0, 0.0);
    return q_yaw * q_pitch * q_roll;
}

double Quaternion::norm() const {
    return std::sqrt(w * w + x * x + y * y + z * z);
}

Quaternion Quaternion::normalized() const {
    double n = norm();
    return n != 0.0 ? Quaternion(w / n, x / n, y / n, z / n) : Quaternion();
}

double Quaternion::get_ang(const Quaternion& o, Vector3& out_axis) const {
    double qi[4] = {x, y, z, w};
    double qf[4] = {o.x, o.y, o.z, o.w};
    double axis[3];
    double ang = getang(qi, qf, axis);
    out_axis = Vector3(axis[0], axis[1], axis[2]);
    return ang;
}

Quaternion Quaternion::slerp(const Quaternion& o, double t) const {
    Vector3 axis;
    double dtheta = get_ang(o, axis);
    double half = t * dtheta * 0.5;
    double c = std::cos(half), s = std::sin(half);
    Quaternion dq(c, axis.x * s, axis.y * s, axis.z * s);
    return (*this) * dq;
}

QREulerAngles Quaternion::to_qr_euler() const {
    double sqw = w * w, sqx = x * x, sqy = y * y, sqz = z * z;
    double ssq = sqx + sqy + sqz + sqw;
    double invs = ssq != 0.0 ? 1.0 / ssq : 0.0;
    double m00 = (sqx - sqy - sqz + sqw) * invs;
    double m22 = (-sqx - sqy + sqz + sqw) * invs;
    double m10 = 2.0 * (x * y + z * w) * invs;
    double m20 = 2.0 * (x * z - y * w) * invs;
    double m21 = 2.0 * (y * z + x * w) * invs;

    double sin_pitch = -m20;
    double pitch, yaw, roll;
    if (sin_pitch > 1.0 - kEps) {
        pitch = M_PI / 2.0;
        roll = -2.0 * std::atan2(z * invs, w * invs);
        yaw = 0.0;
    } else if (sin_pitch < -1.0 + kEps) {
        pitch = -M_PI / 2.0;
        roll = 2.0 * std::atan2(z * invs, w * invs);
        yaw = 0.0;
    } else {
        pitch = std::asin(sin_pitch);
        yaw = std::atan2(m10, m00);
        roll = std::atan2(m21, m22);
    }
    return {pitch, yaw, roll};
}

} // namespace math

// ===========================================================================
// CamPathValue & CamPath (100% 1-to-1 parity with HLAE CamPath.cpp)
// ===========================================================================
CamPathValue::CamPathValue(double vx, double vy, double vz, double pitch, double yaw, double roll, double vfov)
    : x(vx), y(vy), z(vz),
      r(math::Quaternion::from_qr_euler(math::QREulerAngles::from_q_euler({pitch, yaw, roll}))),
      fov(vfov), selected(false) {}

CamPathValue::CamPathValue(double vx, double vy, double vz, double qw, double qx, double qy, double qz, double vfov, bool sel)
    : x(vx), y(vy), z(vz), r(qw, qx, qy, qz), fov(vfov), selected(sel) {}

bool CamPath::double_interp_from_str(const char* value, DoubleInterp& out) {
    if (iequals(value, "default")) { out = DI_DEFAULT; return true; }
    if (iequals(value, "linear")) { out = DI_LINEAR; return true; }
    if (iequals(value, "cubic")) { out = DI_CUBIC; return true; }
    return false;
}

const char* CamPath::double_interp_to_str(DoubleInterp value) {
    switch (value) {
        case DI_DEFAULT: return "default";
        case DI_LINEAR: return "linear";
        case DI_CUBIC: return "cubic";
        default: return "[unknown]";
    }
}

bool CamPath::quat_interp_from_str(const char* value, QuaternionInterp& out) {
    if (iequals(value, "default")) { out = QI_DEFAULT; return true; }
    if (iequals(value, "sLinear")) { out = QI_SLINEAR; return true; }
    if (iequals(value, "sCubic")) { out = QI_SCUBIC; return true; }
    return false;
}

const char* CamPath::quat_interp_to_str(QuaternionInterp value) {
    switch (value) {
        case QI_DEFAULT: return "default";
        case QI_SLINEAR: return "sLinear";
        case QI_SCUBIC: return "sCubic";
        default: return "[unknown]";
    }
}

void CamPath::add(double time, const CamPathValue& value) {
    map_[time] = value;
    invalidate_cache();
    notify_changed();
}

void CamPath::remove(double time) {
    map_.erase(time);
    invalidate_cache();
    notify_changed();
}

void CamPath::clear() {
    bool select_all = !has_any_selected();
    if (select_all) {
        map_.clear();
    } else {
        for (auto it = map_.begin(); it != map_.end();) {
            if (it->second.selected) it = map_.erase(it);
            else ++it;
        }
    }
    offset_ = 0.0;
    invalidate_cache();
    notify_changed();
}

bool CamPath::has_any_selected() const {
    for (const auto& kv : map_) {
        if (kv.second.selected) return true;
    }
    return false;
}

bool CamPath::can_eval() const {
    size_t sz = map_.size();
    bool pos_ok = (pos_interp_ == DI_LINEAR) ? (sz >= 2) : (sz >= 4);
    bool rot_ok = (rot_interp_ == QI_SLINEAR) ? (sz >= 2) : (sz >= 4);
    bool fov_ok = (fov_interp_ == DI_LINEAR) ? (sz >= 2) : (sz >= 4);
    return sz >= 2 && pos_ok && rot_ok && fov_ok;
}

void CamPath::rebuild_cache() const {
    cache_dirty_ = false;
    const size_t n = map_.size();
    t_.resize(n);
    x_.resize(n); y_.resize(n); z_.resize(n); fov_.resize(n);
    q_.resize(n);
    x2_.assign(n, 0.0); y2_.assign(n, 0.0); z2_.assign(n, 0.0); fov2_.assign(n, 0.0);

    size_t i = 0;
    math::Quaternion q_last;
    q_y_.resize(n);
    for (const auto& kv : map_) {
        t_[i] = kv.first;
        x_[i] = kv.second.x;
        y_[i] = kv.second.y;
        z_[i] = kv.second.z;
        fov_[i] = kv.second.fov;
        q_[i] = kv.second.r;

        math::Quaternion q = kv.second.r;
        if (i > 0 && math::dot_product(q, q_last) < 0.0) q = -1.0 * q;
        q_y_[i] = {q.x, q.y, q.z, q.w};
        q_last = q;
        ++i;
    }

    if (n >= 4) {
        if (pos_interp_ != DI_LINEAR) {
            math::spline(t_.data(), x_.data(), static_cast<int>(n), false, 0.0, false, 0.0, x2_.data());
            math::spline(t_.data(), y_.data(), static_cast<int>(n), false, 0.0, false, 0.0, y2_.data());
            math::spline(t_.data(), z_.data(), static_cast<int>(n), false, 0.0, false, 0.0, z2_.data());
        }
        if (fov_interp_ != DI_LINEAR) {
            math::spline(t_.data(), fov_.data(), static_cast<int>(n), false, 0.0, false, 0.0, fov2_.data());
        }
        if (rot_interp_ != QI_SLINEAR) {
            q_h_.resize(n - 1);
            q_dtheta_.resize(n - 1);
            q_e_.resize(n - 1);
            q_w_.resize(n);
            double wi[3] = {0.0, 0.0, 0.0};
            double wf[3] = {0.0, 0.0, 0.0};
            math::qspline_init(static_cast<int>(n), 2, math::kEps, wi, wf,
                               t_.data(), reinterpret_cast<double (*)[4]>(q_y_.data()),
                               q_h_.data(), q_dtheta_.data(),
                               reinterpret_cast<double (*)[3]>(q_e_.data()),
                               reinterpret_cast<double (*)[3]>(q_w_.data()));
        }
    }
}

double CamPath::eval_double_channel(double t, DoubleInterp method,
                                    const std::vector<double>& vals,
                                    const std::vector<double>& y2) const {
    const size_t n = t_.size();
    if (n == 0) return 0.0;
    if (n == 1) return vals[0];
    if (method == DI_LINEAR) {
        if (t <= t_.front()) return vals.front();
        if (t >= t_.back()) return vals.back();
        auto it = std::upper_bound(t_.begin(), t_.end(), t);
        size_t hi = static_cast<size_t>(it - t_.begin());
        if (hi == 0) return vals[0];
        if (hi >= n) return vals[n - 1];
        size_t lo = hi - 1;
        double dt = t_[hi] - t_[lo];
        double f = dt != 0.0 ? (t - t_[lo]) / dt : 0.0;
        return (1.0 - f) * vals[lo] + f * vals[hi];
    }
    double out = 0.0;
    math::splint(t_.data(), vals.data(), y2.data(), static_cast<int>(n), t, &out);
    return out;
}

math::Quaternion CamPath::eval_quat(double t) const {
    const size_t n = t_.size();
    if (n == 0) return {};
    if (n == 1) return q_[0];
    if (rot_interp_ == QI_SLINEAR) {
        if (t <= t_.front()) return q_.front();
        if (t >= t_.back()) return q_.back();
        auto it = std::upper_bound(t_.begin(), t_.end(), t);
        size_t hi = static_cast<size_t>(it - t_.begin());
        if (hi == 0) return q_[0];
        if (hi >= n) return q_[n - 1];
        size_t lo = hi - 1;
        math::Quaternion q0 = q_[lo];
        math::Quaternion q1 = q_[hi];
        if (math::dot_product(q1, q0) < 0.0) q1 = -1.0 * q1;
        double dt = t_[hi] - t_[lo];
        double f = dt != 0.0 ? (t - t_[lo]) / dt : 0.0;
        return q0.slerp(q1, f);
    }
    double q_out[4] = {0, 0, 0, 1}, dum1[3], dum2[3];
    math::qspline_interp(static_cast<int>(n), t, t_.data(),
                         reinterpret_cast<const double (*)[4]>(q_y_.data()),
                         q_h_.data(), q_dtheta_.data(),
                         reinterpret_cast<const double (*)[3]>(q_e_.data()),
                         reinterpret_cast<const double (*)[3]>(q_w_.data()),
                         q_out, dum1, dum2);
    return math::Quaternion(q_out[3], q_out[0], q_out[1], q_out[2]);
}

bool CamPath::eval_selected(double t) const {
    if (map_.size() < 2) return false;
    auto it_hi = map_.upper_bound(t);
    if (it_hi == map_.begin()) return it_hi->second.selected;
    if (it_hi == map_.end()) return map_.crbegin()->second.selected;
    auto it_lo = std::prev(it_hi);
    if (t <= it_lo->first) return it_lo->second.selected;
    if (t >= it_hi->first) return it_hi->second.selected;
    return it_lo->second.selected && it_hi->second.selected;
}

CamPathValue CamPath::eval(double t) const {
    if (cache_dirty_) rebuild_cache();
    CamPathValue v;
    v.x = eval_double_channel(t, pos_interp_, x_, x2_);
    v.y = eval_double_channel(t, pos_interp_, y_, y2_);
    v.z = eval_double_channel(t, pos_interp_, z_, z2_);
    v.r = eval_quat(t);
    v.fov = eval_double_channel(t, fov_interp_, fov_, fov2_);
    v.selected = eval_selected(t);
    return v;
}

static std::string fmt_double_xml(double v) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%f", v);
    return buf;
}

bool CamPath::save(const std::string& file_path) const {
    std::string dir = parent_directory(file_path);
    if (!dir.empty()) ensure_directories(dir);

    std::ofstream ofs(file_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;

    ofs << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    ofs << "<campath";
    if (pos_interp_ != DI_DEFAULT) ofs << " positionInterp=\"" << double_interp_to_str(pos_interp_) << "\"";
    if (rot_interp_ != QI_DEFAULT) ofs << " rotationInterp=\"" << quat_interp_to_str(rot_interp_) << "\"";
    if (fov_interp_ != DI_DEFAULT) ofs << " fovInterp=\"" << double_interp_to_str(fov_interp_) << "\"";
    if (offset_ != 0.0) ofs << " offset=\"" << fmt_double_xml(offset_) << "\"";
    if (hold_) ofs << " hold=\"\"";
    ofs << ">\n";
    ofs << "\t<points>\n";
    ofs << "\t\t<!--Points are in Quake coordinates, meaning x=forward, y=left, z=up and rotation order is first rx, then ry and lastly rz.\n"
           "Rotation direction follows the right-hand grip rule.\n"
           "rx (roll), ry (pitch), rz(yaw) are the Euler angles in degrees.\n"
           "qw, qx, qy, qz are the quaternion values.\n"
           "When read it is sufficient that either rx, ry, rz OR qw, qx, qy, qz are present.\n"
           "If both are present then qw, qx, qy, qz take precedence.-->\n";

    for (const auto& kv : map_) {
        const double time = kv.first;
        const CamPathValue& val = kv.second;
        math::QEulerAngles ang = val.r.to_qr_euler().to_q_euler();

        ofs << "\t\t<p"
            << " t=\"" << fmt_double_xml(time) << "\""
            << " x=\"" << fmt_double_xml(val.x) << "\""
            << " y=\"" << fmt_double_xml(val.y) << "\""
            << " z=\"" << fmt_double_xml(val.z) << "\""
            << " fov=\"" << fmt_double_xml(val.fov) << "\""
            << " rx=\"" << fmt_double_xml(ang.roll) << "\""
            << " ry=\"" << fmt_double_xml(ang.pitch) << "\""
            << " rz=\"" << fmt_double_xml(ang.yaw) << "\""
            << " qw=\"" << fmt_double_xml(val.r.w) << "\""
            << " qx=\"" << fmt_double_xml(val.r.x) << "\""
            << " qy=\"" << fmt_double_xml(val.r.y) << "\""
            << " qz=\"" << fmt_double_xml(val.r.z) << "\"";
        if (val.selected) ofs << " selected=\"\"";
        ofs << "/>\n";
    }

    ofs << "\t</points>\n";
    ofs << "</campath>\n";
    return ofs.good();
}

bool CamPath::load(const std::string& file_path) {
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string content = oss.str();

    XmlNode root;
    if (!xml_parse(content, root) || root.tag != "campath") return false;

    map_.clear();
    offset_ = 0.0;
    hold_ = false;
    pos_interp_ = DI_DEFAULT;
    rot_interp_ = QI_DEFAULT;
    fov_interp_ = DI_DEFAULT;

    if (auto* a = root.find_attr("positionInterp")) double_interp_from_str(a->c_str(), pos_interp_);
    if (auto* a = root.find_attr("rotationInterp")) quat_interp_from_str(a->c_str(), rot_interp_);
    if (auto* a = root.find_attr("fovInterp")) double_interp_from_str(a->c_str(), fov_interp_);
    if (auto* a = root.find_attr("offset")) offset_ = std::atof(a->c_str());
    hold_ = (root.find_attr("hold") != nullptr);

    if (const XmlNode* pts = root.find_child("points")) {
        for (const XmlNode& ch : pts->children) {
            if (ch.tag != "p") continue;
            auto* t_a = ch.find_attr("t");
            if (!t_a) continue;
            double t = std::atof(t_a->c_str());
            double x = ch.find_attr("x") ? std::atof(ch.find_attr("x")->c_str()) : 0.0;
            double y = ch.find_attr("y") ? std::atof(ch.find_attr("y")->c_str()) : 0.0;
            double z = ch.find_attr("z") ? std::atof(ch.find_attr("z")->c_str()) : 0.0;
            double fov = ch.find_attr("fov") ? std::atof(ch.find_attr("fov")->c_str()) : 90.0;
            bool sel = (ch.find_attr("selected") != nullptr);

            auto* qw_a = ch.find_attr("qw");
            auto* qx_a = ch.find_attr("qx");
            auto* qy_a = ch.find_attr("qy");
            auto* qz_a = ch.find_attr("qz");
            if (qw_a && qx_a && qy_a && qz_a) {
                map_[t] = CamPathValue(x, y, z,
                                       std::atof(qw_a->c_str()), std::atof(qx_a->c_str()),
                                       std::atof(qy_a->c_str()), std::atof(qz_a->c_str()),
                                       fov, sel);
            } else {
                double rx = ch.find_attr("rx") ? std::atof(ch.find_attr("rx")->c_str()) : 0.0;
                double ry = ch.find_attr("ry") ? std::atof(ch.find_attr("ry")->c_str()) : 0.0;
                double rz = ch.find_attr("rz") ? std::atof(ch.find_attr("rz")->c_str()) : 0.0;
                CamPathValue v(x, y, z, ry, rz, rx, fov);
                v.selected = sel;
                map_[t] = v;
            }
        }
    }

    invalidate_cache();
    notify_changed();
    return true;
}

size_t CamPath::select_all() {
    for (auto& kv : map_) kv.second.selected = true;
    notify_changed();
    return map_.size();
}

void CamPath::select_none() {
    for (auto& kv : map_) kv.second.selected = false;
    notify_changed();
}

size_t CamPath::select_invert() {
    size_t sel = 0;
    for (auto& kv : map_) {
        kv.second.selected = !kv.second.selected;
        if (kv.second.selected) ++sel;
    }
    notify_changed();
    return sel;
}

size_t CamPath::select_add(size_t min_idx, size_t max_idx) {
    size_t i = 0, sel = 0;
    for (auto& kv : map_) {
        kv.second.selected = kv.second.selected || (min_idx <= i && i <= max_idx);
        if (kv.second.selected) ++sel;
        ++i;
    }
    notify_changed();
    return sel;
}

size_t CamPath::select_add(double min_time, size_t count) {
    size_t sel = 0;
    for (auto& kv : map_) {
        kv.second.selected = kv.second.selected || (min_time <= kv.first && sel < count);
        if (kv.second.selected) ++sel;
    }
    notify_changed();
    return sel;
}

size_t CamPath::select_add(double min_time, double max_time) {
    size_t sel = 0;
    for (auto& kv : map_) {
        kv.second.selected = kv.second.selected || (min_time <= kv.first && kv.first <= max_time);
        if (kv.second.selected) ++sel;
    }
    notify_changed();
    return sel;
}

void CamPath::set_start(double t, bool relative) {
    if (map_.empty()) return;
    bool select_all = true;
    double first = map_.begin()->first;
    for (const auto& kv : map_) {
        if (kv.second.selected) {
            select_all = false;
            first = kv.first;
            break;
        }
    }
    double delta_t = relative ? t : (t - first);
    MapType tmp;
    for (const auto& kv : map_) {
        if (select_all || kv.second.selected) tmp[kv.first + delta_t] = kv.second;
        else tmp[kv.first] = kv.second;
    }
    map_.swap(tmp);
    invalidate_cache();
    notify_changed();
}

void CamPath::set_duration(double t) {
    if (map_.size() < 2) return;
    bool select_all = true;
    double first = 0.0, last = 0.0;
    for (const auto& kv : map_) {
        if (kv.second.selected) {
            if (select_all) { select_all = false; first = kv.first; last = first; }
            else last = kv.first;
        }
    }
    double old_dur = select_all ? duration() : (last - first);
    double scale = old_dur != 0.0 ? (t / old_dur) : 0.0;

    MapType tmp;
    bool is_first = true;
    double first_t = 0.0;
    for (const auto& kv : map_) {
        if (select_all || kv.second.selected) {
            if (is_first) {
                tmp[kv.first] = kv.second;
                first_t = kv.first;
                is_first = false;
            } else {
                tmp[first_t + scale * (kv.first - first_t)] = kv.second;
            }
        } else {
            tmp[kv.first] = kv.second;
        }
    }
    map_.swap(tmp);
    invalidate_cache();
    notify_changed();
}

void CamPath::set_position(double x, double y, double z, bool set_x, bool set_y, bool set_z) {
    if (map_.empty()) return;
    bool select_all = !has_any_selected();

    double min_x = 0, max_x = 0, min_y = 0, max_y = 0, min_z = 0, max_z = 0;
    bool first = true;
    for (const auto& kv : map_) {
        if (select_all || kv.second.selected) {
            if (first) {
                min_x = max_x = kv.second.x;
                min_y = max_y = kv.second.y;
                min_z = max_z = kv.second.z;
                first = false;
            } else {
                min_x = std::min(min_x, kv.second.x); max_x = std::max(max_x, kv.second.x);
                min_y = std::min(min_y, kv.second.y); max_y = std::max(max_y, kv.second.y);
                min_z = std::min(min_z, kv.second.z); max_z = std::max(max_z, kv.second.z);
            }
        }
    }
    double x0 = 0.5 * (min_x + max_x);
    double y0 = 0.5 * (min_y + max_y);
    double z0 = 0.5 * (min_z + max_z);

    for (auto& kv : map_) {
        if (select_all || kv.second.selected) {
            if (set_x) kv.second.x = x + (kv.second.x - x0);
            if (set_y) kv.second.y = y + (kv.second.y - y0);
            if (set_z) kv.second.z = z + (kv.second.z - z0);
        }
    }
    invalidate_cache();
    notify_changed();
}

void CamPath::set_angles(double pitch, double yaw, double roll, bool set_pitch, bool set_yaw, bool set_roll) {
    if (map_.empty()) return;
    bool select_all = !has_any_selected();
    for (auto& kv : map_) {
        if (select_all || kv.second.selected) {
            if (set_pitch && set_yaw && set_roll) {
                kv.second.r = math::Quaternion::from_qr_euler(
                    math::QREulerAngles::from_q_euler({pitch, yaw, roll}));
            } else {
                auto ang = kv.second.r.to_qr_euler().to_q_euler();
                kv.second.r = math::Quaternion::from_qr_euler(math::QREulerAngles::from_q_euler({
                    set_pitch ? pitch : ang.pitch,
                    set_yaw ? yaw : ang.yaw,
                    set_roll ? roll : ang.roll,
                }));
            }
        }
    }
    invalidate_cache();
    notify_changed();
}

void CamPath::set_fov(double fov) {
    if (map_.empty()) return;
    bool select_all = !has_any_selected();
    for (auto& kv : map_) {
        if (select_all || kv.second.selected) kv.second.fov = fov;
    }
    invalidate_cache();
    notify_changed();
}

static void build_rot_matrix(double pitch, double yaw, double roll, double R[3][3]) {
    double sy = std::sin(yaw * (M_PI / 180.0)), cy = std::cos(yaw * (M_PI / 180.0));
    double sp = std::sin(pitch * (M_PI / 180.0)), cp = std::cos(pitch * (M_PI / 180.0));
    double sr = std::sin(roll * (M_PI / 180.0)), cr = std::cos(roll * (M_PI / 180.0));
    R[0][0] = cy * cp;  R[0][1] = cy * sp * sr - sy * cr;  R[0][2] = cy * sp * cr + sy * sr;
    R[1][0] = sy * cp;  R[1][1] = sy * sp * sr + cy * cr;  R[1][2] = sy * sp * cr - cy * sr;
    R[2][0] = -sp;      R[2][1] = cp * sr;                 R[2][2] = cp * cr;
}

void CamPath::rotate(double pitch, double yaw, double roll) {
    if (map_.empty()) return;
    bool select_all = !has_any_selected();

    double min_x = 0, max_x = 0, min_y = 0, max_y = 0, min_z = 0, max_z = 0;
    bool first = true;
    for (const auto& kv : map_) {
        if (select_all || kv.second.selected) {
            if (first) {
                min_x = max_x = kv.second.x;
                min_y = max_y = kv.second.y;
                min_z = max_z = kv.second.z;
                first = false;
            } else {
                min_x = std::min(min_x, kv.second.x); max_x = std::max(max_x, kv.second.x);
                min_y = std::min(min_y, kv.second.y); max_y = std::max(max_y, kv.second.y);
                min_z = std::min(min_z, kv.second.z); max_z = std::max(max_z, kv.second.z);
            }
        }
    }
    double x0 = 0.5 * (min_x + max_x);
    double y0 = 0.5 * (min_y + max_y);
    double z0 = 0.5 * (min_z + max_z);

    double R[3][3];
    build_rot_matrix(pitch, yaw, roll, R);
    math::Quaternion quat_r = math::Quaternion::from_qr_euler(
        math::QREulerAngles::from_q_euler({pitch, yaw, roll}));

    for (auto& kv : map_) {
        if (select_all || kv.second.selected) {
            double px = kv.second.x - x0;
            double py = kv.second.y - y0;
            double pz = kv.second.z - z0;
            kv.second.x = R[0][0] * px + R[0][1] * py + R[0][2] * pz + x0;
            kv.second.y = R[1][0] * px + R[1][1] * py + R[1][2] * pz + y0;
            kv.second.z = R[2][0] * px + R[2][1] * py + R[2][2] * pz + z0;
            kv.second.r = quat_r * kv.second.r;
        }
    }
    invalidate_cache();
    notify_changed();
}

void CamPath::anchor_transform(double ax, double ay, double az, double apitch, double ayaw, double aroll,
                               double dx, double dy, double dz, double dpitch, double dyaw, double droll) {
    if (map_.empty()) return;
    bool select_all = !has_any_selected();

    math::Quaternion q_anchor = math::Quaternion::from_qr_euler(
        math::QREulerAngles::from_q_euler({apitch, ayaw, aroll}));
    math::Quaternion q_dest = math::Quaternion::from_qr_euler(
        math::QREulerAngles::from_q_euler({dpitch, dyaw, droll}));
    if (math::dot_product(q_dest, q_anchor) < 0.0) q_anchor = -1.0 * q_anchor;
    math::Quaternion quat_r = q_dest * q_anchor.conjugate();
    auto ang = quat_r.to_qr_euler().to_q_euler();

    double R[3][3];
    build_rot_matrix(ang.pitch, ang.yaw, ang.roll, R);

    for (auto& kv : map_) {
        if (select_all || kv.second.selected) {
            double px = kv.second.x - ax;
            double py = kv.second.y - ay;
            double pz = kv.second.z - az;
            kv.second.x = R[0][0] * px + R[0][1] * py + R[0][2] * pz + dx;
            kv.second.y = R[1][0] * px + R[1][1] * py + R[1][2] * pz + dy;
            kv.second.z = R[2][0] * px + R[2][1] * py + R[2][2] * pz + dz;
            kv.second.r = quat_r * kv.second.r;
        }
    }
    invalidate_cache();
    notify_changed();
}

void CamPath::on_changed_add(ChangedFn fn, void* user_data) {
    listeners_.push_back({fn, user_data});
}

void CamPath::on_changed_remove(ChangedFn fn, void* user_data) {
    listeners_.remove_if([&](const Listener& l) { return l.fn == fn && l.user_data == user_data; });
}

void CamPath::notify_changed() {
    auto copy = listeners_;
    for (const auto& l : copy) {
        if (l.fn) l.fn(l.user_data);
    }
}

} // namespace hinaww
