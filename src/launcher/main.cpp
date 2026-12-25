#include "common/config.h"
#include "common/string_tools.h"
#include "launcher/launcher_core.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#ifdef HINAWW_HAS_GTK4
#include <gtk/gtk.h>
#endif

using namespace hinaww;

namespace {

void print_usage() {
    std::printf(
        "%s v%s — Minimalist Native Linux CS2 Movie-Making Hook Launcher\n\n"
        "Usage: hinaww [options]\n"
        "  (no options)           Launch minimalist GTK4 GUI (falls back to CLI check if headless)\n"
        "  --launch               Launch CS2 with libhinaww.so (-insecure enforced)\n"
        "  --detach               Do not wait for CS2 exit when using --launch\n"
        "  --check                Verify detected CS2, Sniper runtime, hook .so, and system FFmpeg\n"
        "  --cs2-dir <path>       Override CS2 installation directory\n"
        "  --sniper <path>        Override SteamLinuxRuntime_sniper/run path\n"
        "  --hook <path>          Override libhinaww.so path\n"
        "  --ffmpeg <path>        Override system ffmpeg binary path\n"
        "  --record-dir <path>    Override default mirv_streams capture directory\n"
        "  --config-dir <path>    Isolated CS2 moviemaking config parent folder (USRLOCALCSGO)\n"
        "  --no-config-dir        Disable isolated config folder (use default Steam CS2 config)\n"
        "  --log <path>           Override hook log file path\n"
        "  --res <WxH>            Set launch resolution (e.g. 1920x1080 or 1280x720)\n"
        "  --windowed <0|1>       Run windowed (1) or fullscreen (0)\n"
        "  --args \"<flags>\"       Additional CS2 launch arguments\n"
        "  --print-cmd            Print the resolved launch command and exit\n"
        "  --version              Print version and exit\n"
        "  --help, -h             Show this help\n",
        kAppTitle, kAppVersion);
}

void print_env_check(LauncherConfig& cfg) {
    auto chk = check_environment(cfg);
    std::printf("%s v%s — Environment Check\n", kAppTitle, kAppVersion);
    std::printf("  CS2 Install   : [%s] %s\n", chk.cs2_ok ? "OK" : "MISSING",
                cfg.cs2_dir.empty() ? "<not found>" : cfg.cs2_dir.c_str());
    std::printf("  Steam Sniper  : [%s] %s\n", chk.sniper_ok ? "OK" : "MISSING",
                cfg.sniper_run.empty() ? "<not found>" : cfg.sniper_run.c_str());
    std::printf("  Hook Library  : [%s] %s\n", chk.hook_ok ? "OK" : "MISSING",
                cfg.hook_so.empty() ? "<not found>" : cfg.hook_so.c_str());
    std::printf("  System FFmpeg : [%s] %s%s%s\n", chk.ffmpeg_ok ? "OK" : "MISSING",
                cfg.ffmpeg_path.empty() ? "<not found>" : cfg.ffmpeg_path.c_str(),
                cfg.ffmpeg_version.empty() ? "" : " (",
                cfg.ffmpeg_version.empty() ? "" : (cfg.ffmpeg_version + ")").c_str());
    std::printf("  Capture Dir   : %s\n", cfg.record_dir.c_str());
    if (cfg.mmcfg_enabled && !cfg.mmcfg_dir.empty()) {
        std::printf("  Config Folder : [ISOLATED] %s (cfg: %s/cfg)\n",
                    cfg.mmcfg_dir.c_str(), cfg.mmcfg_dir.c_str());
    } else {
        std::printf("  Config Folder : [DISABLED] using default Steam CS2 config\n");
    }
    std::printf("  Log File      : %s\n", cfg.log_path.c_str());
    std::printf("  VAC Safety    : -insecure strictly enforced\n");
}

int run_cli_launch(const LauncherConfig& cfg, bool detach) {
    pid_t pid = 0;
    std::string err;
    if (!launch_cs2_process(cfg, pid, err)) {
        std::fprintf(stderr, "Error: %s\n", err.c_str());
        return 1;
    }
    std::printf("[HINAWW] Launched CS2 (-insecure) PID=%d\n", static_cast<int>(pid));
    std::printf("[HINAWW] Hook log: %s\n", cfg.log_path.c_str());
    if (detach) return 0;

    // Stream hook log while waiting for CS2 process
    std::streampos last_pos = 0;
    while (true) {
        int status = 0;
        pid_t w = waitpid(pid, &status, WNOHANG);

        std::ifstream ifs(cfg.log_path);
        if (ifs.is_open()) {
            ifs.seekg(last_pos);
            std::string line;
            while (std::getline(ifs, line)) {
                std::printf("%s\n", line.c_str());
            }
            std::fflush(stdout);
            ifs.clear();
            last_pos = ifs.tellg();
        }

        if (w == pid) {
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : 0;
            std::printf("[HINAWW] CS2 exited (code=%d)\n", code);
            return code;
        }
        if (w < 0) break;
        usleep(150000);
    }
    return 0;
}

#ifdef HINAWW_HAS_GTK4

struct GuiState {
    LauncherConfig cfg;
    GtkWindow* window = nullptr;
    GtkWidget* entry_cs2 = nullptr;
    GtkWidget* entry_record = nullptr;
    GtkWidget* entry_mmcfg = nullptr;
    GtkWidget* chk_mmcfg = nullptr;
    GtkWidget* btn_mmcfg_browse = nullptr;
    GtkWidget* btn_mmcfg_open = nullptr;
    GtkWidget* entry_ffmpeg = nullptr;
    GtkWidget* entry_width = nullptr;
    GtkWidget* entry_height = nullptr;
    GtkWidget* entry_args = nullptr;
    GtkWidget* chk_windowed = nullptr;
    GtkWidget* chk_console = nullptr;
    GtkWidget* chk_novid = nullptr;
    GtkWidget* btn_launch = nullptr;
    GtkWidget* lbl_status = nullptr;
    GtkTextBuffer* log_buf = nullptr;
    GtkWidget* log_view = nullptr;

    pid_t child_pid = 0;
    guint poll_timer = 0;
    std::streampos log_pos = 0;
};

void sync_config_from_ui(GuiState* st) {
    st->cfg.cs2_dir = gtk_editable_get_text(GTK_EDITABLE(st->entry_cs2));
    st->cfg.record_dir = gtk_editable_get_text(GTK_EDITABLE(st->entry_record));
    st->cfg.mmcfg_enabled = gtk_check_button_get_active(GTK_CHECK_BUTTON(st->chk_mmcfg));
    st->cfg.mmcfg_dir = gtk_editable_get_text(GTK_EDITABLE(st->entry_mmcfg));
    st->cfg.ffmpeg_path = gtk_editable_get_text(GTK_EDITABLE(st->entry_ffmpeg));
    st->cfg.width = std::max(320, std::atoi(gtk_editable_get_text(GTK_EDITABLE(st->entry_width))));
    st->cfg.height = std::max(240, std::atoi(gtk_editable_get_text(GTK_EDITABLE(st->entry_height))));
    st->cfg.extra_args = gtk_editable_get_text(GTK_EDITABLE(st->entry_args));
    st->cfg.windowed = gtk_check_button_get_active(GTK_CHECK_BUTTON(st->chk_windowed));
    st->cfg.console = gtk_check_button_get_active(GTK_CHECK_BUTTON(st->chk_console));
    st->cfg.novid = gtk_check_button_get_active(GTK_CHECK_BUTTON(st->chk_novid));
}

void update_mmcfg_sensitivity(GuiState* st) {
    gboolean enabled = gtk_check_button_get_active(GTK_CHECK_BUTTON(st->chk_mmcfg));
    gtk_widget_set_sensitive(st->entry_mmcfg, enabled);
    gtk_widget_set_sensitive(st->btn_mmcfg_browse, enabled);
    gtk_widget_set_sensitive(st->btn_mmcfg_open, enabled);
}

void refresh_status(GuiState* st) {
    sync_config_from_ui(st);
    auto chk = check_environment(st->cfg);
    if (st->child_pid == 0) {
        gtk_widget_set_sensitive(st->btn_launch, chk.all_ok());
        std::string status = std::string("CS2: ") + (chk.cs2_ok ? "OK" : "missing") +
                             "  |  Sniper: " + (chk.sniper_ok ? "OK" : "missing") +
                             "  |  Hook: " + (chk.hook_ok ? "OK" : "missing") +
                             "  |  FFmpeg: " + (chk.ffmpeg_ok
                                                    ? (st->cfg.ffmpeg_version.empty() ? "OK" : st->cfg.ffmpeg_version)
                                                    : "missing");
        gtk_label_set_text(GTK_LABEL(st->lbl_status), status.c_str());
    }
}

void on_mmcfg_toggled(GtkCheckButton*, gpointer data) {
    auto* st = static_cast<GuiState*>(data);
    update_mmcfg_sensitivity(st);
    sync_config_from_ui(st);
}

void on_open_mmcfg_clicked(GtkButton*, gpointer data) {
    auto* st = static_cast<GuiState*>(data);
    sync_config_from_ui(st);
    if (st->cfg.mmcfg_dir.empty()) return;
    std::string cfg_sub = st->cfg.mmcfg_dir + "/cfg";
    ensure_directories(cfg_sub);
    pid_t pid = fork();
    if (pid == 0) {
        execlp("xdg-open", "xdg-open", cfg_sub.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
}

void append_log_text(GuiState* st, const std::string& text) {
    if (text.empty()) return;
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(st->log_buf, &end);
    gtk_text_buffer_insert(st->log_buf, &end, text.c_str(), static_cast<gint>(text.size()));
    gtk_text_buffer_get_end_iter(st->log_buf, &end);
    gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(st->log_view), &end, 0.0, FALSE, 0.0, 1.0);
}

gboolean on_poll_process(gpointer data) {
    auto* st = static_cast<GuiState*>(data);
    if (!st || st->child_pid <= 0) return G_SOURCE_REMOVE;

    // Tail hook log file
    std::ifstream ifs(st->cfg.log_path);
    if (ifs.is_open()) {
        ifs.seekg(st->log_pos);
        std::ostringstream oss;
        oss << ifs.rdbuf();
        std::string chunk = oss.str();
        if (!chunk.empty()) {
            append_log_text(st, chunk);
            ifs.clear();
            st->log_pos = ifs.tellg();
        }
    }

    int status = 0;
    pid_t w = waitpid(st->child_pid, &status, WNOHANG);
    if (w == st->child_pid || w < 0) {
        int code = (w == st->child_pid && WIFEXITED(status)) ? WEXITSTATUS(status) : 0;
        st->child_pid = 0;
        st->poll_timer = 0;
        gtk_button_set_label(GTK_BUTTON(st->btn_launch), "Launch");
        gtk_widget_set_sensitive(st->btn_launch, TRUE);
        std::string msg = "CS2 exited (code " + std::to_string(code) + ").";
        gtk_label_set_text(GTK_LABEL(st->lbl_status), msg.c_str());
        append_log_text(st, "[HINAWW] " + msg + "\n");
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

void on_launch_clicked(GtkButton*, gpointer data) {
    auto* st = static_cast<GuiState*>(data);
    if (st->child_pid > 0) return;

    sync_config_from_ui(st);
    save_launcher_config(st->cfg);

    gtk_text_buffer_set_text(st->log_buf, "", 0);
    st->log_pos = 0;

    pid_t pid = 0;
    std::string err;
    if (!launch_cs2_process(st->cfg, pid, err)) {
        gtk_label_set_text(GTK_LABEL(st->lbl_status), err.c_str());
        append_log_text(st, "[ERROR] " + err + "\n");
        return;
    }

    st->child_pid = pid;
    std::string running_lbl = "Running (PID " + std::to_string(pid) + ")...";
    gtk_button_set_label(GTK_BUTTON(st->btn_launch), running_lbl.c_str());
    gtk_widget_set_sensitive(st->btn_launch, FALSE);
    gtk_label_set_text(GTK_LABEL(st->lbl_status), "CS2 running (-insecure).");
    append_log_text(st, "[HINAWW] Launched PID " + std::to_string(pid) + "\n");
    st->poll_timer = g_timeout_add(250, on_poll_process, st);
}

void on_save_clicked(GtkButton*, gpointer data) {
    auto* st = static_cast<GuiState*>(data);
    refresh_status(st);
    if (save_launcher_config(st->cfg)) {
        gtk_label_set_text(GTK_LABEL(st->lbl_status), "Saved.");
    } else {
        gtk_label_set_text(GTK_LABEL(st->lbl_status), "Failed to save config.");
    }
}

void on_open_captures_clicked(GtkButton*, gpointer data) {
    auto* st = static_cast<GuiState*>(data);
    sync_config_from_ui(st);
    if (st->cfg.record_dir.empty()) return;
    ensure_directories(st->cfg.record_dir);
    pid_t pid = fork();
    if (pid == 0) {
        execlp("xdg-open", "xdg-open", st->cfg.record_dir.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
}

struct BrowseCtx {
    GuiState* st;
    GtkWidget* target_entry;
    bool select_folder;
};

void on_file_dialog_done(GObject* source, GAsyncResult* res, gpointer data) {
    auto* ctx = static_cast<BrowseCtx*>(data);
    auto* dlg = GTK_FILE_DIALOG(source);
    GError* err = nullptr;
    GFile* file = ctx->select_folder ? gtk_file_dialog_select_folder_finish(dlg, res, &err)
                                     : gtk_file_dialog_open_finish(dlg, res, &err);
    if (file) {
        if (char* p = g_file_get_path(file)) {
            gtk_editable_set_text(GTK_EDITABLE(ctx->target_entry), p);
            g_free(p);
            refresh_status(ctx->st);
        }
        g_object_unref(file);
    }
    if (err) g_error_free(err);
    delete ctx;
}

void on_browse_clicked(GtkButton*, gpointer data) {
    auto* proto = static_cast<BrowseCtx*>(data);
    auto* ctx = new BrowseCtx(*proto);
    GtkFileDialog* dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, ctx->select_folder ? "Select Folder" : "Select File");
    if (ctx->select_folder) {
        gtk_file_dialog_select_folder(dlg, ctx->st->window, nullptr, on_file_dialog_done, ctx);
    } else {
        gtk_file_dialog_open(dlg, ctx->st->window, nullptr, on_file_dialog_done, ctx);
    }
    g_object_unref(dlg);
}

void on_entry_changed(GtkEditable*, gpointer data) {
    refresh_status(static_cast<GuiState*>(data));
}

void set_margins(GtkWidget* w, int m) {
    gtk_widget_set_margin_top(w, m);
    gtk_widget_set_margin_bottom(w, m);
    gtk_widget_set_margin_start(w, m);
    gtk_widget_set_margin_end(w, m);
}

GtkWidget* make_group_frame(const char* title, GtkWidget* child) {
    GtkWidget* frame = gtk_frame_new(title);
    set_margins(child, 8);
    gtk_frame_set_child(GTK_FRAME(frame), child);
    return frame;
}

void on_activate(GtkApplication* app, gpointer user_data) {
    auto* st = static_cast<GuiState*>(user_data);

    GtkWidget* win = gtk_application_window_new(app);
    st->window = GTK_WINDOW(win);
    gtk_window_set_title(st->window, "HinaWW — Launch CS2");
    gtk_window_set_default_size(st->window, 580, 480);

    GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    set_margins(root, 10);
    gtk_window_set_child(st->window, root);

    // 1. Paths group
    GtkWidget* paths_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(paths_grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(paths_grid), 6);

    auto add_path_row = [&](int row, const char* label_text, const std::string& initial,
                            bool select_folder, GtkWidget*& out_entry, GtkWidget* extra_btn = nullptr) {
        GtkWidget* lbl = gtk_label_new(label_text);
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        out_entry = gtk_entry_new();
        gtk_editable_set_text(GTK_EDITABLE(out_entry), initial.c_str());
        gtk_widget_set_hexpand(out_entry, TRUE);
        g_signal_connect(out_entry, "changed", G_CALLBACK(on_entry_changed), st);

        GtkWidget* btn = gtk_button_new_with_label("Browse...");
        auto* ctx = new BrowseCtx{st, out_entry, select_folder};
        g_signal_connect(btn, "clicked", G_CALLBACK(on_browse_clicked), ctx);

        gtk_grid_attach(GTK_GRID(paths_grid), lbl, 0, row, 1, 1);
        gtk_grid_attach(GTK_GRID(paths_grid), out_entry, 1, row, 1, 1);
        gtk_grid_attach(GTK_GRID(paths_grid), btn, 2, row, 1, 1);
        if (extra_btn) {
            gtk_grid_attach(GTK_GRID(paths_grid), extra_btn, 3, row, 1, 1);
        }
    };

    GtkWidget* btn_open_cap = gtk_button_new_with_label("Open");
    g_signal_connect(btn_open_cap, "clicked", G_CALLBACK(on_open_captures_clicked), st);

    add_path_row(0, "CS2 folder:", st->cfg.cs2_dir, true, st->entry_cs2);
    add_path_row(1, "Captures:", st->cfg.record_dir, true, st->entry_record, btn_open_cap);
    add_path_row(2, "FFmpeg:", st->cfg.ffmpeg_path, false, st->entry_ffmpeg);
    gtk_box_append(GTK_BOX(root), make_group_frame("Game & Tools", paths_grid));

    // 2. Moviemaking config parent folder group (matches HLAE)
    GtkWidget* mmcfg_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    st->chk_mmcfg = gtk_check_button_new_with_label("Enable (saves CS2 settings & loads exec from <folder>/cfg, disables Steam Cloud)");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(st->chk_mmcfg), st->cfg.mmcfg_enabled);
    g_signal_connect(st->chk_mmcfg, "toggled", G_CALLBACK(on_mmcfg_toggled), st);

    GtkWidget* mmcfg_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    st->entry_mmcfg = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(st->entry_mmcfg), st->cfg.mmcfg_dir.c_str());
    gtk_widget_set_hexpand(st->entry_mmcfg, TRUE);
    g_signal_connect(st->entry_mmcfg, "changed", G_CALLBACK(on_entry_changed), st);

    st->btn_mmcfg_browse = gtk_button_new_with_label("Browse...");
    auto* mmcfg_ctx = new BrowseCtx{st, st->entry_mmcfg, true};
    g_signal_connect(st->btn_mmcfg_browse, "clicked", G_CALLBACK(on_browse_clicked), mmcfg_ctx);

    st->btn_mmcfg_open = gtk_button_new_with_label("Open cfg");
    g_signal_connect(st->btn_mmcfg_open, "clicked", G_CALLBACK(on_open_mmcfg_clicked), st);

    gtk_box_append(GTK_BOX(mmcfg_row), st->entry_mmcfg);
    gtk_box_append(GTK_BOX(mmcfg_row), st->btn_mmcfg_browse);
    gtk_box_append(GTK_BOX(mmcfg_row), st->btn_mmcfg_open);
    gtk_box_append(GTK_BOX(mmcfg_box), st->chk_mmcfg);
    gtk_box_append(GTK_BOX(mmcfg_box), mmcfg_row);
    update_mmcfg_sensitivity(st);
    gtk_box_append(GTK_BOX(root), make_group_frame("Moviemaking config parent folder", mmcfg_box));

    // 3. Graphics & launch toggles group
    GtkWidget* gfx_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* lbl_w = gtk_label_new("Width:");
    st->entry_width = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(st->entry_width), std::to_string(st->cfg.width).c_str());
    gtk_entry_set_max_length(GTK_ENTRY(st->entry_width), 5);
    gtk_widget_set_size_request(st->entry_width, 64, -1);

    GtkWidget* lbl_h = gtk_label_new("Height:");
    st->entry_height = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(st->entry_height), std::to_string(st->cfg.height).c_str());
    gtk_entry_set_max_length(GTK_ENTRY(st->entry_height), 5);
    gtk_widget_set_size_request(st->entry_height, 64, -1);

    st->chk_windowed = gtk_check_button_new_with_label("Windowed");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(st->chk_windowed), st->cfg.windowed);
    st->chk_console = gtk_check_button_new_with_label("-console");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(st->chk_console), st->cfg.console);
    st->chk_novid = gtk_check_button_new_with_label("-novid");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(st->chk_novid), st->cfg.novid);

    gtk_box_append(GTK_BOX(gfx_row), lbl_w);
    gtk_box_append(GTK_BOX(gfx_row), st->entry_width);
    gtk_box_append(GTK_BOX(gfx_row), lbl_h);
    gtk_box_append(GTK_BOX(gfx_row), st->entry_height);
    gtk_box_append(GTK_BOX(gfx_row), st->chk_windowed);
    gtk_box_append(GTK_BOX(gfx_row), st->chk_console);
    gtk_box_append(GTK_BOX(gfx_row), st->chk_novid);
    gtk_box_append(GTK_BOX(root), make_group_frame("Graphics Resolution", gfx_row));

    // 4. Custom command line options group
    GtkWidget* cmd_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget* chk_vac = gtk_check_button_new_with_label("-insecure (prevents joining VAC secured servers)");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(chk_vac), TRUE);
    gtk_widget_set_sensitive(chk_vac, FALSE);

    st->entry_args = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(st->entry_args), "Custom command line options (e.g. +exec movie +playdemo mydemo)");
    gtk_editable_set_text(GTK_EDITABLE(st->entry_args), st->cfg.extra_args.c_str());

    gtk_box_append(GTK_BOX(cmd_box), chk_vac);
    gtk_box_append(GTK_BOX(cmd_box), st->entry_args);
    gtk_box_append(GTK_BOX(root), make_group_frame("Custom command line options", cmd_box));

    // 5. Collapsible plain Log
    GtkWidget* exp = gtk_expander_new("Log");
    GtkWidget* scroll = gtk_scrolled_window_new();
    gtk_widget_set_size_request(scroll, -1, 110);
    gtk_widget_set_vexpand(scroll, TRUE);
    st->log_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(st->log_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(st->log_view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(st->log_view), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(st->log_view), GTK_WRAP_WORD_CHAR);
    st->log_buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->log_view));
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), st->log_view);
    gtk_expander_set_child(GTK_EXPANDER(exp), scroll);
    gtk_box_append(GTK_BOX(root), exp);

    // 6. Bottom bar: plain status + Save + Launch
    GtkWidget* footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    st->lbl_status = gtk_label_new("");
    gtk_widget_set_halign(st->lbl_status, GTK_ALIGN_START);
    gtk_widget_set_hexpand(st->lbl_status, TRUE);

    GtkWidget* btn_save = gtk_button_new_with_label("Save");
    g_signal_connect(btn_save, "clicked", G_CALLBACK(on_save_clicked), st);

    st->btn_launch = gtk_button_new_with_label("Launch");
    g_signal_connect(st->btn_launch, "clicked", G_CALLBACK(on_launch_clicked), st);

    gtk_box_append(GTK_BOX(footer), st->lbl_status);
    gtk_box_append(GTK_BOX(footer), btn_save);
    gtk_box_append(GTK_BOX(footer), st->btn_launch);
    gtk_box_append(GTK_BOX(root), footer);

    refresh_status(st);
    gtk_window_present(st->window);
}

int run_gtk_gui(const LauncherConfig& cfg) {
    GuiState st;
    st.cfg = cfg;
    GtkApplication* app = gtk_application_new("io.hinaww.launcher", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), &st);
    int rc = g_application_run(G_APPLICATION(app), 0, nullptr);
    if (st.poll_timer) g_source_remove(st.poll_timer);
    g_object_unref(app);
    return rc;
}

#endif // HINAWW_HAS_GTK4

} // namespace

int main(int argc, char** argv) {
    LauncherConfig cfg = detect_default_config();
    load_launcher_config(cfg);

    bool do_launch = false;
    bool detach = false;
    bool do_check = false;
    bool do_print_cmd = false;
    bool no_gui = false;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need_val = [&](std::string& dst) -> bool {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for %s\n", a.c_str());
                return false;
            }
            dst = argv[++i];
            return true;
        };

        if (a == "--help" || a == "-h") { print_usage(); return 0; }
        if (a == "--version") { std::printf("%s %s\n", kAppTitle, kAppVersion); return 0; }
        if (a == "--launch") { do_launch = true; continue; }
        if (a == "--detach") { detach = true; continue; }
        if (a == "--check") { do_check = true; continue; }
        if (a == "--print-cmd") { do_print_cmd = true; continue; }
        if (a == "--no-gui") { no_gui = true; continue; }
        if (a == "--cs2-dir") { if (!need_val(cfg.cs2_dir)) return 1; continue; }
        if (a == "--sniper") { if (!need_val(cfg.sniper_run)) return 1; continue; }
        if (a == "--hook") { if (!need_val(cfg.hook_so)) return 1; continue; }
        if (a == "--ffmpeg") { if (!need_val(cfg.ffmpeg_path)) return 1; continue; }
        if (a == "--record-dir") { if (!need_val(cfg.record_dir)) return 1; continue; }
        if (a == "--config-dir") {
            if (!need_val(cfg.mmcfg_dir)) return 1;
            cfg.mmcfg_enabled = !cfg.mmcfg_dir.empty();
            continue;
        }
        if (a == "--no-config-dir") { cfg.mmcfg_enabled = false; continue; }
        if (a == "--log") { if (!need_val(cfg.log_path)) return 1; continue; }
        if (a == "--args") { if (!need_val(cfg.extra_args)) return 1; continue; }
        if (a == "--res") {
            std::string r;
            if (!need_val(r)) return 1;
            size_t x = r.find_first_of("xX");
            if (x != std::string::npos) {
                cfg.width = std::atoi(r.substr(0, x).c_str());
                cfg.height = std::atoi(r.substr(x + 1).c_str());
            }
            continue;
        }
        if (a == "--windowed") {
            std::string w;
            if (!need_val(w)) return 1;
            cfg.windowed = (std::atoi(w.c_str()) != 0);
            continue;
        }
        std::fprintf(stderr, "Unknown option: %s (use --help)\n", a.c_str());
        return 1;
    }

    if (do_check) {
        print_env_check(cfg);
        auto chk = check_environment(cfg);
        return chk.all_ok() ? 0 : 1;
    }
    if (do_print_cmd) {
        std::printf("%s\n", format_launch_command(cfg).c_str());
        return 0;
    }
    if (do_launch) {
        return run_cli_launch(cfg, detach);
    }

#ifdef HINAWW_HAS_GTK4
    bool has_display = (std::getenv("WAYLAND_DISPLAY") && *std::getenv("WAYLAND_DISPLAY")) ||
                       (std::getenv("DISPLAY") && *std::getenv("DISPLAY"));
    if (!no_gui && has_display) {
        return run_gtk_gui(cfg);
    }
#endif

    print_env_check(cfg);
    std::printf("\nRun `hinaww --launch` to start CS2, or `hinaww --help` for options.\n");
    return 0;
}
