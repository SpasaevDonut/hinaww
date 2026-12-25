#include "hook/mirv_time.h"
#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "common/string_tools.h"

#include <cmath>
#include <cstdlib>

namespace hinaww {

extern cs2::EngineClientWrap g_engine_client;

MirvTime g_mirv_time;

float MirvTime::curtime_get() const {
    return globals_ ? *reinterpret_cast<const float*>(static_cast<const uint8_t*>(globals_) + 12 * 4) : 0.0f;
}

void MirvTime::curtime_set(float value) {
    if (globals_) {
        *reinterpret_cast<float*>(static_cast<uint8_t*>(globals_) + 12 * 4) = value;
    }
}

int MirvTime::framecount_get() const {
    return globals_ ? *reinterpret_cast<const int*>(static_cast<const uint8_t*>(globals_) + 1 * 4) : 0;
}

float MirvTime::frametime_get() const {
    return globals_ ? *reinterpret_cast<const float*>(static_cast<const uint8_t*>(globals_) + 2 * 4) : 0.0f;
}

float MirvTime::absoluteframetime_get() const {
    return globals_ ? *reinterpret_cast<const float*>(static_cast<const uint8_t*>(globals_) + 3 * 4) : 0.0f;
}

float MirvTime::interval_per_tick_get() const {
    return 1.0f / 64.0f;
}

float MirvTime::interpolation_amount_get() const {
    return globals_ ? *reinterpret_cast<const float*>(static_cast<const uint8_t*>(globals_) + 14 * 4) : 0.0f;
}

bool MirvTime::get_current_demo_tick(int& out_tick) const {
    if (g_engine_client) {
        if (void* p = g_engine_client.get_demo_file()) {
            cs2::DemoPlayerWrap dp(p);
            if (dp.is_playing_demo()) {
                out_tick = dp.get_demo_tick();
                return true;
            }
        }
    }
    return false;
}

bool MirvTime::get_current_demo_time(double& out_demo_time) const {
    int tick = 0;
    if (get_current_demo_tick(tick)) {
        out_demo_time = (static_cast<double>(tick) + static_cast<double>(interpolation_amount_get())) *
                        static_cast<double>(interval_per_tick_get());
        return true;
    }
    return false;
}

bool MirvTime::is_paused() const {
    if (g_engine_client) {
        if (void* p = g_engine_client.get_demo_file()) {
            cs2::DemoPlayerWrap dp(p);
            if (dp.is_playing_demo()) return dp.is_demo_paused();
        }
    }
    return paused_;
}

double MirvTime::get_cur_time() const {
    return static_cast<double>(curtime_get());
}

double MirvTime::get_time() const {
    if (mode_ == Mode::ResumePaused) {
        return static_cast<double>(curtime_get()) + paused_time_;
    }
    return static_cast<double>(curtime_get());
}

bool MirvTime::get_demo_tick_from_demo_time(double /*cur_time*/, double target_demo_time, int& out_tick) const {
    double ipt = static_cast<double>(interval_per_tick_get());
    if (ipt <= 0.0) return false;
    out_tick = static_cast<int>(std::floor(target_demo_time / ipt + 0.5));
    return true;
}

bool MirvTime::get_demo_tick_from_client_time(double cur_time, double target_client_time, int& out_tick) const {
    int cur_tick = 0;
    if (!get_current_demo_tick(cur_tick)) return false;
    double ipt = static_cast<double>(interval_per_tick_get());
    if (ipt <= 0.0) return false;
    double dt = target_client_time - cur_time;
    out_tick = cur_tick + static_cast<int>(std::floor(dt / ipt + 0.5));
    return true;
}

void MirvTime::on_frame(double real_dt) {
    float ct = curtime_get();
    bool demo_paused = is_paused();
    paused_ = demo_paused || (ct == last_curtime_);
    last_curtime_ = ct;

    if (mode_ == Mode::ResumePaused && paused_) {
        double dt = (drive_value_ != 0.0f) ? static_cast<double>(drive_value_) : real_dt;
        paused_time_ += dt;
    }
}

void MirvTime::on_level_init() {
    paused_time_ = 0.0;
    last_curtime_ = 0.0f;
}

// ---------------------------------------------------------------------------
// mirv_time console command (1-to-1 with HLAE)
// ---------------------------------------------------------------------------
HINAWW_CON_COMMAND(mirv_time, "Control time behavior (curTime / resumePaused / drive)") {
    int argc = args.argc();
    const char* arg0 = args.argv(0);

    if (argc >= 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "mode")) {
            if (argc >= 3) {
                const char* arg2 = args.argv(2);
                if (iequals(arg2, "curTime")) {
                    g_mirv_time.set_mode(MirvTime::Mode::CurTime);
                    return;
                } else if (iequals(arg2, "resumePaused")) {
                    g_mirv_time.set_mode(MirvTime::Mode::ResumePaused);
                    return;
                }
            }
            console::message(
                "%s mode curTime|resumePaused\n"
                "Current value: %s\n",
                arg0,
                g_mirv_time.mode() == MirvTime::Mode::CurTime ? "curTime" : "resumePaused"
            );
            return;
        } else if (iequals(arg1, "pausedTime")) {
            if (argc >= 3) {
                g_mirv_time.set_paused_time(std::atof(args.argv(2)));
                return;
            }
            console::message(
                "%s pausedTime <fValue>\n"
                "Current value: %f\n",
                arg0, g_mirv_time.paused_time()
            );
            return;
        } else if (iequals(arg1, "drive")) {
            if (argc >= 3) {
                const char* arg2 = args.argv(2);
                if (iequals(arg2, "default")) {
                    g_mirv_time.set_drive_value(0.0f);
                } else {
                    g_mirv_time.set_drive_value(static_cast<float>(std::atof(arg2)));
                }
                return;
            }
            console::message(
                "%s drive default|<fValue> - Drive paused time by fixed delta per frame.\n"
                "Current value: %f\n",
                arg0, g_mirv_time.drive_value()
            );
            return;
        }
    }

    int tick = 0;
    double demo_time = 0.0;
    bool has_demo = g_mirv_time.get_current_demo_tick(tick) && g_mirv_time.get_current_demo_time(demo_time);

    console::message(
        "%s mode curTime|resumePaused - Time mode (current: %s)\n"
        "%s pausedTime [<f>] - Offset time while paused (current: %f)\n"
        "%s drive default|<f> - Fixed step for resumePaused (current: %f)\n"
        "curtime: %f | time: %f | framecount: %d | frametime: %f\n",
        arg0, g_mirv_time.mode() == MirvTime::Mode::CurTime ? "curTime" : "resumePaused",
        arg0, g_mirv_time.paused_time(),
        arg0, g_mirv_time.drive_value(),
        g_mirv_time.curtime_get(), g_mirv_time.get_time(),
        g_mirv_time.framecount_get(), g_mirv_time.frametime_get()
    );
    if (has_demo) {
        console::message("demo tick: %d | demo time: %f\n", tick, demo_time);
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_time) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"mode", "pausedTime", "drive"}, out_suggestions);
        return;
    }
    const char* cmd1 = args.argv(1);
    if (iequals(cmd1, "mode")) {
        console::suggest_candidates(ctx, 2, {"curTime", "resumePaused"}, out_suggestions);
    } else if (iequals(cmd1, "drive")) {
        console::suggest_candidates(ctx, 2, {"default"}, out_suggestions);
    }
}

} // namespace hinaww
