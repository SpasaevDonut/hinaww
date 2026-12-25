#include "hook/mirv_cmd.h"
#include "hook/console.h"
#include "hook/math_campath.h"
#include "hook/mirv_time.h"
#include "common/string_tools.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace hinaww {

MirvCmdSystem g_mirv_cmd;

double MirvCmdSystem::Curve::eval(double t01) const {
    if (points.empty()) return 0.0;
    if (points.size() == 1) return points.begin()->second;
    if (cubic && points.size() >= 4) {
        std::vector<double> xs, ys, y2(points.size());
        xs.reserve(points.size());
        ys.reserve(points.size());
        for (const auto& kv : points) {
            xs.push_back(kv.first);
            ys.push_back(kv.second);
        }
        math::spline(xs.data(), ys.data(), static_cast<int>(xs.size()), false, 0.0, false, 0.0, y2.data());
        double out = 0.0;
        math::splint(xs.data(), ys.data(), y2.data(), static_cast<int>(xs.size()), t01, &out);
        return out;
    }
    auto it = points.upper_bound(t01);
    if (it == points.begin()) return it->second;
    if (it == points.end()) return points.rbegin()->second;
    auto prev = std::prev(it);
    double dt = it->first - prev->first;
    double f = dt != 0.0 ? (t01 - prev->first) / dt : 0.0;
    return (1.0 - f) * prev->second + f * it->second;
}

void MirvCmdSystem::add_at_time(double t, const std::string& cmd) {
    Entry e;
    e.start = t;
    e.end = t;
    e.epsilon = true;
    e.command = cmd;
    add_entry(false, std::move(e));
}

void MirvCmdSystem::add_at_tick(double tick, const std::string& cmd) {
    Entry e;
    e.start = tick;
    e.end = tick;
    e.epsilon = true;
    e.command = cmd;
    add_entry(true, std::move(e));
}

void MirvCmdSystem::add_entry(bool by_tick, Entry e) {
    auto& vec = by_tick ? tick_entries_ : time_entries_;
    vec.push_back(std::move(e));
    std::stable_sort(vec.begin(), vec.end(),
                     [](const Entry& a, const Entry& b) { return a.start < b.start; });
}

void MirvCmdSystem::edit_start_time(double new_start) {
    if (time_entries_.empty()) return;
    double delta = new_start - time_entries_.front().start;
    for (auto& e : time_entries_) {
        e.start += delta;
        e.end += delta;
    }
}

void MirvCmdSystem::edit_start_tick(double new_start) {
    if (tick_entries_.empty()) return;
    double delta = new_start - tick_entries_.front().start;
    for (auto& e : tick_entries_) {
        e.start += delta;
        e.end += delta;
    }
}

bool MirvCmdSystem::remove(int index) {
    if (index < 0) return false;
    if (static_cast<size_t>(index) < tick_entries_.size()) {
        tick_entries_.erase(tick_entries_.begin() + index);
        return true;
    }
    size_t ti = static_cast<size_t>(index) - tick_entries_.size();
    if (ti < time_entries_.size()) {
        time_entries_.erase(time_entries_.begin() + static_cast<ptrdiff_t>(ti));
        return true;
    }
    return false;
}

void MirvCmdSystem::clear() {
    tick_entries_.clear();
    time_entries_.clear();
}

void MirvCmdSystem::print() const {
    int idx = 0;
    console::message("index: tick -> command\n");
    for (const auto& e : tick_entries_) {
        if (e.start == e.end) {
            console::message("%i: %f (eps=%i) -> %s\n", idx, e.start, e.epsilon ? 1 : 0, e.command.c_str());
        } else {
            console::message("%i: %f - %f (eps=%i) -> %s\n", idx, e.start, e.end, e.epsilon ? 1 : 0, e.command.c_str());
        }
        ++idx;
    }
    console::message("----\nindex: time -> command\n");
    for (const auto& e : time_entries_) {
        if (e.start == e.end) {
            console::message("%i: %f (eps=%i) -> %s\n", idx, e.start, e.epsilon ? 1 : 0, e.command.c_str());
        } else {
            console::message("%i: %f - %f (eps=%i) -> %s\n", idx, e.start, e.end, e.epsilon ? 1 : 0, e.command.c_str());
        }
        ++idx;
    }
    console::message("----\n");
}

bool MirvCmdSystem::save(const std::string& path) const {
    XmlNode root;
    root.tag = "commandSystem";
    XmlNode cmds;
    cmds.tag = "commands";

    char buf[64];
    auto fmt = [&](double v) { std::snprintf(buf, sizeof(buf), "%f", v); return std::string(buf); };

    auto emit = [&](const std::vector<Entry>& list, const char* attr_name) {
        for (const auto& e : list) {
            XmlNode c;
            c.tag = "c";
            c.attrs.emplace_back(attr_name, fmt(e.start));
            if (e.start != e.end) c.attrs.emplace_back("end", fmt(e.end));
            if (!e.epsilon) c.attrs.emplace_back("epsilon", "0");
            if (e.formatted) c.attrs.emplace_back("formated", "1");
            for (const auto& cv : e.curves) {
                XmlNode cn;
                cn.tag = "curve";
                if (cv.cubic) cn.attrs.emplace_back("interp", "cubic");
                for (const auto& pt : cv.points) {
                    XmlNode pn;
                    pn.tag = "p";
                    pn.attrs.emplace_back("t", fmt(pt.first));
                    pn.attrs.emplace_back("v", fmt(pt.second));
                    cn.children.push_back(std::move(pn));
                }
                c.children.push_back(std::move(cn));
            }
            XmlNode body;
            body.tag = "body";
            body.text = e.command;
            c.children.push_back(std::move(body));
            cmds.children.push_back(std::move(c));
        }
    };

    emit(tick_entries_, "tick");
    emit(time_entries_, "t");
    root.children.push_back(std::move(cmds));

    std::string dir = parent_directory(path);
    if (!dir.empty()) ensure_directories(dir);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << xml_serialize(root);
    return ofs.good();
}

bool MirvCmdSystem::load(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    XmlNode root;
    if (!xml_parse(oss.str(), root) || root.tag != "commandSystem") return false;
    const XmlNode* cmds = root.find_child("commands");
    if (!cmds) return false;

    clear();
    for (const auto& c : cmds->children) {
        if (c.tag != "c") continue;
        bool is_tick = false;
        double start = 0.0;
        if (auto* a = c.find_attr("tick")) { is_tick = true; start = std::atof(a->c_str()); }
        else if (auto* a = c.find_attr("t")) { is_tick = false; start = std::atof(a->c_str()); }
        else continue;

        Entry e;
        e.start = start;
        e.end = c.find_attr("end") ? std::atof(c.find_attr("end")->c_str()) : start;
        e.epsilon = c.find_attr("epsilon") ? (std::atoi(c.find_attr("epsilon")->c_str()) != 0) : true;
        e.formatted = c.find_attr("formated") ? (std::atoi(c.find_attr("formated")->c_str()) != 0) : false;

        if (const XmlNode* body = c.find_child("body")) e.command = body->text;
        else e.command = c.text;

        for (const auto& ch : c.children) {
            if (ch.tag != "curve") continue;
            Curve cv;
            if (auto* ia = ch.find_attr("interp")) cv.cubic = iequals(*ia, "cubic");
            for (const auto& pt : ch.children) {
                if (pt.tag != "p") continue;
                auto* ta = pt.find_attr("t");
                auto* va = pt.find_attr("v");
                if (ta && va) cv.points[std::atof(ta->c_str())] = std::atof(va->c_str());
            }
            e.curves.push_back(std::move(cv));
        }
        add_entry(is_tick, std::move(e));
    }
    return true;
}

void MirvCmdSystem::on_level_init() {
    last_tick_ = -1.0;
    last_time_ = -1.0;
}

std::string MirvCmdSystem::format_command(const Entry& e, double t01) const {
    if (!e.formatted) return e.command;
    std::string out;
    out.reserve(e.command.size() + 16);
    for (size_t i = 0; i < e.command.size(); ++i) {
        if (e.command[i] == '{') {
            if (i + 1 < e.command.size() && e.command[i + 1] == '{') {
                out.push_back('{');
                ++i;
            } else {
                size_t close = e.command.find('}', i + 1);
                if (close == std::string::npos) break;
                int idx = std::atoi(e.command.substr(i + 1, close - i - 1).c_str());
                if (idx >= 0 && static_cast<size_t>(idx) < e.curves.size()) {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "%f", e.curves[static_cast<size_t>(idx)].eval(t01));
                    out += buf;
                }
                i = close;
            }
        } else if (e.command[i] == '}' && i + 1 < e.command.size() && e.command[i + 1] == '}') {
            out.push_back('}');
            ++i;
        } else {
            out.push_back(e.command[i]);
        }
    }
    return out;
}

void MirvCmdSystem::evaluate_list(const std::vector<Entry>& list, double last_val, double cur_val,
                                  std::vector<std::string>& out_cmds) const {
    if (last_val < 0.0 || cur_val <= last_val) return;
    for (const auto& e : list) {
        bool hit = false;
        if (e.start == e.end) {
            hit = (last_val < e.start && e.start <= cur_val);
        } else {
            hit = (cur_val >= e.start && last_val <= e.end);
        }
        if (hit) {
            double t01 = (e.end > e.start)
                ? std::clamp((cur_val - e.start) / (e.end - e.start), 0.0, 1.0)
                : 0.0;
            out_cmds.push_back(format_command(e, t01));
        }
    }
}

void MirvCmdSystem::on_frame(bool has_tick, int cur_tick, double cur_time) {
    std::vector<std::string> to_run;
    if (has_tick && cur_tick != 0) {
        double t = static_cast<double>(cur_tick);
        if (enabled && !tick_entries_.empty() && last_tick_ != t) {
            evaluate_list(tick_entries_, last_tick_, t, to_run);
        }
        last_tick_ = t;
    }
    if (enabled && !time_entries_.empty() && last_time_ != cur_time) {
        evaluate_list(time_entries_, last_time_, cur_time, to_run);
    }
    last_time_ = cur_time;

    for (const auto& cmd : to_run) {
        console::exec_engine_cmd(cmd.c_str());
    }
}

// ---------------------------------------------------------------------------
// mirv_cmd console command (1-to-1 with HLAE)
// ---------------------------------------------------------------------------
HINAWW_CON_COMMAND(mirv_cmd, "Schedule console commands by demo tick or game time") {
    int argc = args.argc();
    const char* cmd0 = args.argv(0);

    auto join_tail = [&](int from) {
        std::string s;
        for (int i = from; i < argc; ++i) {
            if (!s.empty()) s.push_back(' ');
            s += args.argv(i);
        }
        return s;
    };

    if (argc >= 2) {
        const char* cmd1 = args.argv(1);
        if (iequals(cmd1, "enabled")) {
            if (argc >= 3) { g_mirv_cmd.enabled = std::atoi(args.argv(2)) != 0; return; }
            console::message("%s enabled 0|1\nCurrent value: %d\n", cmd0, g_mirv_cmd.enabled ? 1 : 0);
            return;
        } else if (iequals(cmd1, "add") && argc >= 3) {
            g_mirv_cmd.add_at_time(g_mirv_time.get_time(), join_tail(2));
            return;
        } else if (iequals(cmd1, "addAt") && argc >= 4) {
            g_mirv_cmd.add_at_time(std::atof(args.argv(2)), join_tail(3));
            return;
        } else if (iequals(cmd1, "addTick") && argc >= 3) {
            int tick = 0;
            g_mirv_time.get_current_demo_tick(tick);
            g_mirv_cmd.add_at_tick(static_cast<double>(tick), join_tail(2));
            return;
        } else if (iequals(cmd1, "addAtTick") && argc >= 4) {
            g_mirv_cmd.add_at_tick(std::atof(args.argv(2)), join_tail(3));
            return;
        } else if (iequals(cmd1, "addCurves") && argc >= 6) {
            bool by_tick = iequals(args.argv(2), "tick");
            if (!by_tick && !iequals(args.argv(2), "time")) {
                console::warning("AFXERROR: Expected time or tick.\n");
                return;
            }
            MirvCmdSystem::Entry e;
            e.start = std::atof(args.argv(3));
            e.end = std::atof(args.argv(4));
            e.formatted = true;
            double inv_d = (e.end - e.start) != 0.0 ? (1.0 / (e.end - e.start)) : 0.0;
            int idx = 5;
            while (idx < argc && std::strcmp(args.argv(idx), "-") == 0) {
                ++idx;
                MirvCmdSystem::Curve cv;
                bool abs_space = false;
                while (idx < argc) {
                    if (istarts_with(args.argv(idx), "interp=")) {
                        cv.cubic = iequals(args.argv(idx) + 7, "cubic");
                        ++idx;
                    } else if (istarts_with(args.argv(idx), "space=")) {
                        abs_space = iequals(args.argv(idx) + 6, "abs");
                        ++idx;
                    } else break;
                }
                int bp = idx;
                while (bp < argc && std::strcmp(args.argv(bp), "-") != 0 && std::strcmp(args.argv(bp), "--") != 0) ++bp;
                if ((bp - idx) & 1) {
                    console::warning("AFXERROR: CurveTime-Value pairs are not balanced.\n");
                    return;
                }
                for (int k = idx; k < bp; k += 2) {
                    double t = std::atof(args.argv(k));
                    if (abs_space) t = (t - e.start) * inv_d;
                    cv.points[t] = std::atof(args.argv(k + 1));
                }
                e.curves.push_back(std::move(cv));
                idx = bp;
            }
            if (idx >= argc || std::strcmp(args.argv(idx), "--") != 0) {
                console::warning("AFXERROR: Commands separator \"--\" not found.\n");
                return;
            }
            e.command = join_tail(idx + 1);
            g_mirv_cmd.add_entry(by_tick, std::move(e));
            return;
        } else if (iequals(cmd1, "edit") && argc >= 4) {
            if (iequals(args.argv(2), "start")) {
                g_mirv_cmd.edit_start_time(std::atof(args.argv(3)));
                return;
            } else if (iequals(args.argv(2), "startTick")) {
                g_mirv_cmd.edit_start_tick(std::atof(args.argv(3)));
                return;
            }
        } else if (iequals(cmd1, "remove") && argc >= 3) {
            if (!g_mirv_cmd.remove(std::atoi(args.argv(2)))) {
                console::warning("Error: Invalid command index.\n");
            }
            return;
        } else if (iequals(cmd1, "clear")) {
            g_mirv_cmd.clear();
            return;
        } else if (iequals(cmd1, "print")) {
            g_mirv_cmd.print();
            return;
        } else if (iequals(cmd1, "save") && argc >= 3) {
            console::message("Saving: %s.\n", g_mirv_cmd.save(args.argv(2)) ? "OK" : "ERROR");
            return;
        } else if (iequals(cmd1, "load") && argc >= 3) {
            console::message("Loading: %s.\n", g_mirv_cmd.load(args.argv(2)) ? "OK" : "ERROR");
            return;
        }
    }

    console::message(
        "%s add <command> - Schedule command at current time.\n"
        "%s addAt <dTime> <command> - Schedule command at given time.\n"
        "%s addTick <command> - Schedule command at current demo tick.\n"
        "%s addAtTick <iTick> <command> - Schedule command at given demo tick.\n"
        "%s addCurves tick|time <begin> <end> - [interp=linear|cubic] [space=rel|abs] <t0> <v0> ... -- <command>\n"
        "%s edit start <dTime> | startTick <iTick>\n"
        "%s remove <index> | clear | print | enabled 0|1 | save <file> | load <file>\n",
        cmd0, cmd0, cmd0, cmd0, cmd0, cmd0, cmd0);
}

HINAWW_CON_COMMAND_COMPLETER(mirv_cmd) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1,
            {"add", "addAt", "addTick", "addAtTick", "addCurves", "edit", "remove", "clear", "print", "enabled", "save", "load"},
            out_suggestions);
        return;
    }

    const char* cmd1 = args.argv(1);
    if (iequals(cmd1, "enabled")) {
        console::suggest_candidates(ctx, 2, {"0", "1"}, out_suggestions);
    } else if (iequals(cmd1, "addCurves")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2, {"tick", "time"}, out_suggestions);
        } else if (ctx.active_arg >= 5) {
            bool after_cmd_sep = false;
            for (int i = 5; i < ctx.active_arg && i < args.argc(); ++i) {
                if (std::strcmp(args.argv(i), "--") == 0) {
                    after_cmd_sep = true;
                    break;
                }
            }
            if (!after_cmd_sep) {
                const bool after_curve_start = (ctx.active_arg > 5 && std::strcmp(args.argv(ctx.active_arg - 1), "-") == 0);
                if (after_curve_start) {
                    console::suggest_candidates(ctx, ctx.active_arg,
                        {"interp=linear", "interp=cubic", "space=rel", "space=abs"}, out_suggestions);
                } else {
                    console::suggest_candidates(ctx, ctx.active_arg,
                        {"-", "--", "interp=linear", "interp=cubic", "space=rel", "space=abs"}, out_suggestions);
                }
            }
        }
    } else if (iequals(cmd1, "edit")) {
        console::suggest_candidates(ctx, 2, {"start", "startTick"}, out_suggestions);
    }
}

} // namespace hinaww
