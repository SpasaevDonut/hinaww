#include "hook/mirv_skip.h"
#include "hook/console.h"
#include "hook/mirv_time.h"
#include "common/string_tools.h"

#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <sstream>

namespace hinaww {

void mirv_skip_goto_demo_tick(int target_tick) {
    if (target_tick < 0) target_tick = 0;
    char cmd[64];
    std::snprintf(cmd, sizeof(cmd), "demo_gototick %d", target_tick);
    console::exec_engine_cmd(cmd);
}

static std::string format_hms(double time) {
    if (time < 0.0) time = 0.0;
    int total = static_cast<int>(time);
    int sec = total % 60;
    int mins = (total / 60) % 60;
    int hours = total / 3600;
    std::ostringstream oss;
    oss << std::setfill('0');
    if (hours > 0) oss << std::setw(2) << hours << 'h';
    oss << std::setw(2) << mins << 'm' << std::setw(2) << sec << 's';
    return oss.str();
}

HINAWW_CON_COMMAND(mirv_skip, "Skip demo ticks or time") {
    int argc = args.argc();
    if (argc >= 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "tick")) {
            int cur_tick = 0;
            if (!g_mirv_time.get_current_demo_tick(cur_tick)) {
                console::warning("Error: GetCurrentDemoTick failed!\n");
                return;
            }
            if (argc >= 3) {
                const char* arg2 = args.argv(2);
                if (iequals(arg2, "to") && argc >= 4) {
                    mirv_skip_goto_demo_tick(std::atoi(args.argv(3)));
                    return;
                }
                mirv_skip_goto_demo_tick(cur_tick + std::atoi(arg2));
                return;
            }
            console::message(
                "mirv_skip tick <iValue> - skip approximately integer value <iValue> ticks (negative values skip back).\n"
                "mirv_skip tick to <iValue> - go approximately to demo tick <iValue>\n"
                "Current demo tick: %i\n",
                cur_tick);
            return;
        } else if (iequals(arg1, "time")) {
            double demo_time = 0.0;
            if (!g_mirv_time.get_current_demo_time(demo_time)) {
                console::warning("Error: GetCurrentDemoTime failed!\n");
                return;
            }
            if (argc >= 3) {
                const char* arg2 = args.argv(2);
                if (iequals(arg2, "to") && argc >= 4) {
                    int target_tick = 0;
                    if (!g_mirv_time.get_demo_tick_from_demo_time(g_mirv_time.get_cur_time(), std::atof(args.argv(3)), target_tick)) {
                        console::warning("Error: GetDemoTickFromDemoTime failed!\n");
                        return;
                    }
                    mirv_skip_goto_demo_tick(target_tick);
                    return;
                } else if (iequals(arg2, "toGame") && argc >= 4) {
                    int target_tick = 0;
                    if (!g_mirv_time.get_demo_tick_from_client_time(g_mirv_time.get_cur_time(), std::atof(args.argv(3)), target_tick)) {
                        console::warning("Error: GetDemoTickFromClientTime failed!\n");
                        return;
                    }
                    mirv_skip_goto_demo_tick(target_tick);
                    return;
                }
                double target_time = g_mirv_time.get_cur_time() + std::atof(arg2);
                int target_tick = 0;
                if (!g_mirv_time.get_demo_tick_from_client_time(g_mirv_time.get_cur_time(), target_time, target_tick)) {
                    console::warning("Error: GetDemoTickFromClientTime failed!\n");
                    return;
                }
                mirv_skip_goto_demo_tick(target_tick);
                return;
            }
            std::string hms = format_hms(demo_time);
            console::message(
                "mirv_skip time <dValue> - skip approximately time <dValue> seconds (negative values skip back).\n"
                "mirv_skip time to <dValue> - go approximately to demo time <dValue> seconds\n"
                "mirv_skip time toGame <dValue> - go approximately to game (client) time <dValue> seconds\n"
                "Current demo time in seconds: %f (%s)\n",
                demo_time, hms.c_str());
            return;
        }
    }

    console::message(
        "mirv_skip tick [...] - skip demo ticks\n"
        "mirv_skip time [...] - skip demo time\n");
}

HINAWW_CON_COMMAND_COMPLETER(mirv_skip) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"tick", "time"}, out_suggestions);
        return;
    }
    const char* cmd1 = args.argv(1);
    if (iequals(cmd1, "tick")) {
        console::suggest_candidates(ctx, 2, {"to"}, out_suggestions);
    } else if (iequals(cmd1, "time")) {
        console::suggest_candidates(ctx, 2, {"to", "toGame"}, out_suggestions);
    }
}

} // namespace hinaww
