#pragma once

#include <map>
#include <string>
#include <vector>

namespace hinaww {

// ---------------------------------------------------------------------------
// CommandSystem (mirv_cmd) — 1-to-1 with HLAE CommandSystem
// Supports tick/time scheduling, interval curves ({0}, {1}...), XML save/load.
// ---------------------------------------------------------------------------
class MirvCmdSystem {
public:
    struct Curve {
        bool cubic = false;
        std::map<double, double> points;
        double eval(double t01) const;
    };

    struct Entry {
        double start = 0.0;
        double end = 0.0;
        bool epsilon = true;
        bool formatted = false;
        std::string command;
        std::vector<Curve> curves;
    };

    bool enabled = true;

    void add_at_time(double t, const std::string& cmd);
    void add_at_tick(double tick, const std::string& cmd);
    void add_entry(bool by_tick, Entry e);
    void edit_start_time(double new_start);
    void edit_start_tick(double new_start);
    bool remove(int index);
    void clear();
    void print() const;
    bool save(const std::string& path) const;
    bool load(const std::string& path);

    void on_level_init();
    void on_frame(bool has_tick, int cur_tick, double cur_time);

private:
    std::string format_command(const Entry& e, double t01) const;
    void evaluate_list(const std::vector<Entry>& list, double last_val, double cur_val,
                       std::vector<std::string>& out_cmds) const;

    std::vector<Entry> tick_entries_;
    std::vector<Entry> time_entries_;
    double last_tick_ = -1.0;
    double last_time_ = -1.0;
};

extern MirvCmdSystem g_mirv_cmd;

} // namespace hinaww
