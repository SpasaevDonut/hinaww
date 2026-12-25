#pragma once

#include <cstdint>

namespace hinaww {

class MirvTime {
public:
    enum class Mode {
        CurTime = 0,
        ResumePaused = 1,
    };

    void set_globals(void* globals) { globals_ = globals; }
    void* globals() const { return globals_; }

    float curtime_get() const;
    void curtime_set(float value);
    int framecount_get() const;
    float frametime_get() const;
    float absoluteframetime_get() const;
    float interval_per_tick_get() const;
    float interpolation_amount_get() const;

    bool get_current_demo_tick(int& out_tick) const;
    bool get_current_demo_time(double& out_demo_time) const;

    // 1-to-1 with IMirvCampath_Time
    double get_time() const;
    double get_cur_time() const;
    bool is_paused() const;
    void set_paused_time(double t) { paused_time_ = t; }
    double paused_time() const { return paused_time_; }

    Mode mode() const { return mode_; }
    void set_mode(Mode m) { mode_ = m; }

    float drive_value() const { return drive_value_; }
    void set_drive_value(float v) { drive_value_ = v; }

    bool get_demo_tick_from_demo_time(double cur_time, double target_demo_time, int& out_tick) const;
    bool get_demo_tick_from_client_time(double cur_time, double target_client_time, int& out_tick) const;

    void on_frame(double real_dt);
    void on_level_init();

private:
    void* globals_ = nullptr;
    Mode mode_ = Mode::CurTime;
    double paused_time_ = 0.0;
    float drive_value_ = 0.0f;
    float last_curtime_ = 0.0f;
    bool paused_ = false;
};

extern MirvTime g_mirv_time;

} // namespace hinaww
