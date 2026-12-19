#include "ui/dialogs.hpp"
#include "ui/callgraph_view.hpp"
#include "ui/results_table.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <unistd.h>

namespace lukesw {

namespace {
void refresh_process_list(AppState& app) {
    app.proc_list = enumerate_processes();
    if (app.proc_sort_by_name) {
        std::sort(app.proc_list.begin(), app.proc_list.end(), [](const ProcessEntry& a, const ProcessEntry& b) {
            std::string na = a.name, nb = b.name;
            std::transform(na.begin(), na.end(), na.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            std::transform(nb.begin(), nb.end(), nb.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (na != nb) return na < nb;
            return a.pid < b.pid;
        });
    } else {
        std::sort(app.proc_list.begin(), app.proc_list.end(), [](const ProcessEntry& a, const ProcessEntry& b) {
            return a.pid < b.pid;
        });
    }
    app.proc_selected = -1;
    for (size_t i = 0; i < app.proc_list.size(); ++i) {
        if (!app.config.last_process_name.empty() && app.proc_list[i].name == app.config.last_process_name) {
            app.proc_selected = static_cast<int>(i);
            break;
        }
    }
}

void draw_wizard_modal(AppState& app) {
    if (!nui_ui_begin_modal(app.ui, "Project Setup Wizard", 640, 520, &app.modal_wizard)) return;

    static const char* kPages[2] = { "1. Target Process", "2. Sampling & Symbols" };
    nui_ui_row(app.ui, 1, nullptr, 30);
    nui_ui_tabs(app.ui, kPages, 2, &app.wizard_page);
    nui_ui_space(app.ui, 6);

    const NuiUiTheme* th = nui_ui_get_theme(app.ui);
    if (app.wizard_page == 0) {
        int attach = app.settings.attach_to_process ? 1 : 0;
        if (nui_ui_checkbox(app.ui, "Attach to an existing process", &attach)) {
            app.settings.attach_to_process = (attach != 0);
        }

        nui_ui_begin_disabled(app.ui, attach);
        nui_ui_label_dim(app.ui, "Executable to profile:");
        int pick_row[2] = { 0, 90 };
        nui_ui_row(app.ui, 2, pick_row, 28);
        nui_ui_text_input(app.ui, "wiz_exe", app.wiz_exe, sizeof(app.wiz_exe), "/path/to/binary");
        if (nui_ui_button(app.ui, "Browse...##exe")) {
            if (char* p = nui_wsi_show_open_file_dialog(app.win, "Executable to profile", "All files|*")) {
                std::snprintf(app.wiz_exe, sizeof(app.wiz_exe), "%s", p);
                nui_wsi_free(p);
            }
        }

        nui_ui_row(app.ui, 1, nullptr, 24);
        nui_ui_label_dim(app.ui, "Command line arguments:");
        nui_ui_row(app.ui, 1, nullptr, 28);
        nui_ui_text_input(app.ui, "wiz_args", app.wiz_args, sizeof(app.wiz_args), "--arg1 value");

        nui_ui_row(app.ui, 1, nullptr, 24);
        nui_ui_label_dim(app.ui, "Working directory:");
        nui_ui_row(app.ui, 2, pick_row, 28);
        nui_ui_text_input(app.ui, "wiz_cwd", app.wiz_cwd, sizeof(app.wiz_cwd), "(default: executable folder)");
        if (nui_ui_button(app.ui, "Browse...##cwd")) {
            if (char* p = nui_wsi_show_open_dir_dialog(app.win, "Select working directory")) {
                std::snprintf(app.wiz_cwd, sizeof(app.wiz_cwd), "%s", p);
                nui_wsi_free(p);
            }
        }

        nui_ui_space(app.ui, 4);
        nui_ui_row(app.ui, 1, nullptr, 22);
        nui_ui_label_dim(app.ui, "Environment variables (KEY=VALUE):");
        NuiUiRect cr = nui_ui_content_rect(app.ui);
        NuiUiRect env_box = nui_ui_next_rect(app.ui);
        env_box.h = 76;
        nui_ui_space(app.ui, 50);
        nui_ui_begin_scroll(app.ui, "wiz_env_list", NuiUiRect{ cr.x, env_box.y, cr.w, 76 });
        int idx = 0;
        std::string del_key;
        for (const auto& [k, v] : app.settings.environment_variables) {
            std::string item = k + "=" + v;
            nui_ui_push_id_int(app.ui, idx);
            if (nui_ui_selectable(app.ui, item.c_str(), idx == app.wiz_env_sel)) {
                app.wiz_env_sel = idx;
                std::snprintf(app.wiz_env_input, sizeof(app.wiz_env_input), "%s", item.c_str());
            }
            if (idx == app.wiz_env_sel) del_key = k;
            nui_ui_pop_id(app.ui);
            ++idx;
        }
        nui_ui_end_scroll(app.ui);

        int env_row[3] = { 0, 96, 84 };
        nui_ui_row(app.ui, 3, env_row, 28);
        nui_ui_text_input(app.ui, "wiz_env_in", app.wiz_env_input, sizeof(app.wiz_env_input), "VAR=value");
        if (nui_ui_button(app.ui, "Add/Update") && app.wiz_env_input[0]) {
            std::string s = app.wiz_env_input;
            auto eq = s.find('=');
            std::string k = (eq == std::string::npos) ? s : s.substr(0, eq);
            std::string v = (eq == std::string::npos) ? "" : s.substr(eq + 1);
            if (!k.empty()) app.settings.environment_variables[k] = v;
        }
        if (nui_ui_button(app.ui, "Remove##env") && !del_key.empty()) {
            app.settings.environment_variables.erase(del_key);
            app.wiz_env_sel = -1;
            app.wiz_env_input[0] = 0;
        }
        nui_ui_end_disabled(app.ui);
    } else {
        // Page 2: Sampling & Symbols
        int two_col[2] = { 210, 0 };
        nui_ui_row(app.ui, 2, two_col, 28);
        nui_ui_label(app.ui, "Sampling Backend:");
        static const char* kBackends[2] = {
            "perf_event_open + libdwfl (CPU, low overhead)",
            "ptrace + libdwfl (Wall-clock / blocking)"
        };
        int bk = (app.settings.backend == SamplingBackend::Ptrace) ? 1 : 0;
        if (nui_ui_select(app.ui, "wiz_backend", kBackends, 2, &bk)) {
            app.settings.backend = (bk == 1) ? SamplingBackend::Ptrace : SamplingBackend::PerfEvent;
        }

        int spin_row[3] = { 210, 140, 0 };
        nui_ui_row(app.ui, 3, spin_row, 28);
        nui_ui_label(app.ui, "Sampling Frequency (Hz):");
        nui_ui_spinbox(app.ui, "wiz_freq", &app.settings.sample_freq_hz, 50, 10000, 100);
        nui_ui_label_dim(app.ui, "(perf_event_open)");

        nui_ui_row(app.ui, 3, spin_row, 28);
        nui_ui_label(app.ui, "Stack Copy (bytes):");
        nui_ui_spinbox(app.ui, "wiz_stack_bytes", &app.settings.stack_copy_bytes, 0, ProfilerSettings::STACK_COPY_MAX, 4096);
        nui_ui_label_dim(app.ui, "0 = 8 KiB perf, 32 KiB ptrace");

        nui_ui_row(app.ui, 3, spin_row, 28);
        nui_ui_label(app.ui, "Stack Sampling Depth:");
        nui_ui_spinbox(app.ui, "wiz_depth", &app.settings.sample_depth, 0, 256, 1);
        nui_ui_label_dim(app.ui, "frames (0 = unlimited)");

        int manual = (app.settings.sampling_time == ProfilerSettings::SAMPLINGTIME_MANUALCONTROL) ? 1 : 0;
        nui_ui_row(app.ui, 1, nullptr, 26);
        if (nui_ui_checkbox(app.ui, "Start and stop sampling manually", &manual)) {
            if (manual) {
                app.settings.sampling_start_delay = ProfilerSettings::SAMPLINGTIME_MANUALCONTROL;
                app.settings.sampling_time = ProfilerSettings::SAMPLINGTIME_MANUALCONTROL;
            } else {
                app.settings.sampling_start_delay = 0;
                app.settings.sampling_time = 10;
            }
        }

        nui_ui_begin_disabled(app.ui, manual);
        int delay = manual ? 0 : app.settings.sampling_start_delay;
        int dur = manual ? 10 : app.settings.sampling_time;
        nui_ui_row(app.ui, 3, spin_row, 28);
        nui_ui_label(app.ui, "Start Delay (s):");
        if (nui_ui_spinbox(app.ui, "wiz_delay", &delay, 0, 300, 1) && !manual) app.settings.sampling_start_delay = delay;
        nui_ui_label_dim(app.ui, "seconds");

        nui_ui_row(app.ui, 3, spin_row, 28);
        nui_ui_label(app.ui, "Sample Duration (s):");
        if (nui_ui_spinbox(app.ui, "wiz_dur", &dur, 1, 3600, 1) && !manual) app.settings.sampling_time = dur;
        nui_ui_label_dim(app.ui, "seconds");
        nui_ui_end_disabled(app.ui);

        int stop_out = app.settings.stop_at_pc_outside_modules ? 1 : 0;
        nui_ui_row(app.ui, 1, nullptr, 26);
        if (nui_ui_checkbox(app.ui, "Abort stack walk when PC is outside known modules", &stop_out)) {
            app.settings.stop_at_pc_outside_modules = (stop_out != 0);
        }

        int use_di = app.settings.use_debuginfod ? 1 : 0;
        nui_ui_row(app.ui, 1, nullptr, 26);
        if (nui_ui_checkbox(app.ui, "Enable Arch debuginfod server for system symbols", &use_di)) {
            app.settings.use_debuginfod = (use_di != 0);
        }

        nui_ui_row(app.ui, 2, two_col, 26);
        nui_ui_label_dim(app.ui, "DEBUGINFOD_URLS:");
        nui_ui_text_input(app.ui, "wiz_di_urls", app.wiz_debuginfod_urls, sizeof(app.wiz_debuginfod_urls), "https://debuginfod.archlinux.org");

        int cache_row[3] = { 210, 0, 86 };
        nui_ui_row(app.ui, 3, cache_row, 26);
        nui_ui_label_dim(app.ui, "debuginfod Cache Dir:");
        nui_ui_text_input(app.ui, "wiz_di_cache", app.wiz_debuginfod_cache, sizeof(app.wiz_debuginfod_cache), "~/.cache/debuginfod_client");
        if (nui_ui_button(app.ui, "Browse##dicache")) {
            if (char* p = nui_wsi_show_open_dir_dialog(app.win, "Select debuginfod cache directory")) {
                std::snprintf(app.wiz_debuginfod_cache, sizeof(app.wiz_debuginfod_cache), "%s", p);
                nui_wsi_free(p);
            }
        }
    }

    nui_ui_space(app.ui, 8);
    nui_ui_separator(app.ui);
    int btns[3] = { 0, 96, 96 };
    nui_ui_row(app.ui, 3, btns, 30);
    nui_ui_label_dim(app.ui, th ? "" : "");
    if (nui_ui_button(app.ui, "Cancel##wiz")) {
        app.settings = app.settings_before_wizard;
        app.modal_wizard = 0;
    }
    if (nui_ui_button_ex(app.ui, "OK##wiz", NUI_UI_BUTTON_PRIMARY, nullptr)) {
        app.settings.executable = app.wiz_exe;
        app.settings.command_line_args = app.wiz_args;
        app.settings.current_directory = app.wiz_cwd;
        app.settings.debuginfod_urls = app.wiz_debuginfod_urls;
        app.settings.debuginfod_cache_path = app.wiz_debuginfod_cache;
        if (app.settings.current_directory.empty() && !app.settings.executable.empty()) {
            app.settings.current_directory = std::filesystem::path(app.settings.executable).parent_path().string();
        }
        if (app.settings != app.settings_before_wizard) {
            app.settings.changed = true;
            app_update_title(app);
        }
        app.modal_wizard = 0;
    }

    nui_ui_end_modal(app.ui);
}

void draw_process_picker_modal(AppState& app) {
    if (!nui_ui_begin_modal(app.ui, "Select Process to Profile", 620, 480, &app.modal_process_picker)) return;

    int top_row[3] = { 0, 140, 84 };
    nui_ui_row(app.ui, 3, top_row, 28);
    nui_ui_text_input(app.ui, "proc_filter", app.proc_filter, sizeof(app.proc_filter), "Filter by name, PID, or cmdline...");
    if (nui_ui_checkbox(app.ui, "Sort by name", &app.proc_sort_by_name)) {
        refresh_process_list(app);
    }
    if (nui_ui_button(app.ui, "Refresh")) {
        refresh_process_list(app);
    }

    // Build filtered indices
    std::string filt = app.proc_filter;
    std::transform(filt.begin(), filt.end(), filt.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::vector<int> filtered;
    for (size_t i = 0; i < app.proc_list.size(); ++i) {
        if (filt.empty()) { filtered.push_back(static_cast<int>(i)); continue; }
        std::string hay = std::to_string(app.proc_list[i].pid) + " " + app.proc_list[i].name + " " + app.proc_list[i].cmdline;
        std::transform(hay.begin(), hay.end(), hay.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (hay.find(filt) != std::string::npos) filtered.push_back(static_cast<int>(i));
    }

    NuiUiRect cr = nui_ui_content_rect(app.ui);
    NuiUiRect tbl_anchor = nui_ui_next_rect(app.ui);
    int tbl_h = std::max(120, cr.y + cr.h - tbl_anchor.y - 46);
    static NuiUiColumn pcols[4] = {
        { "PID",     74, NUI_UI_ALIGN_RIGHT },
        { "Process", 160, NUI_UI_ALIGN_LEFT },
        { "Owner",   60, NUI_UI_ALIGN_CENTER },
        { "Command",  0, NUI_UI_ALIGN_LEFT },
    };
    const NuiUiTheme* th = nui_ui_get_theme(app.ui);
    int first = 0, end = 0;
    int accept_now = 0;
    nui_ui_begin_table(app.ui, "proc_table", NuiUiRect{ cr.x, tbl_anchor.y, cr.w, tbl_h },
                       pcols, 4, static_cast<int>(filtered.size()), 24, &first, &end);
    for (int row = first; row < end; ++row) {
        int pi = filtered[static_cast<size_t>(row)];
        const auto& pe = app.proc_list[static_cast<size_t>(pi)];
        nui_ui_push_id_int(app.ui, pi);
        if (nui_ui_table_row(app.ui, row, pi == app.proc_selected)) {
            app.proc_selected = pi;
            if (nui_ui_last_click_was_double(app.ui)) accept_now = 1;
        }
        char pid_buf[32];
        std::snprintf(pid_buf, sizeof(pid_buf), "%u", pe.pid);
        nui_ui_table_text(app.ui, 0, pid_buf, 0);
        nui_ui_table_text(app.ui, 1, pe.name.c_str(), 0);
        nui_ui_table_text(app.ui, 2, pe.owned_by_current_user ? "user" : "other",
                          pe.owned_by_current_user ? th->success : th->warning);
        nui_ui_table_text(app.ui, 3, pe.cmdline.empty() ? pe.name.c_str() : pe.cmdline.c_str(), th->text_dim);
        nui_ui_pop_id(app.ui);
    }
    nui_ui_end_table(app.ui);

    // Bottom buttons
    nui_ui_begin_panel(app.ui, NuiUiRect{ cr.x, tbl_anchor.y + tbl_h + 6, cr.w, 38 }, 0);
    int btns[3] = { 0, 96, 110 };
    nui_ui_row(app.ui, 3, btns, 30);
    nui_ui_label_dim(app.ui, "Tip: user processes work without root under perf_event_open.");
    if (nui_ui_button(app.ui, "Cancel##proc")) app.modal_process_picker = 0;
    if ((nui_ui_button_ex(app.ui, "Attach##proc", NUI_UI_BUTTON_PRIMARY, nullptr) || accept_now) &&
        app.proc_selected >= 0 && app.proc_selected < static_cast<int>(app.proc_list.size())) {
        const auto& chosen = app.proc_list[static_cast<size_t>(app.proc_selected)];
        if (chosen.pid == static_cast<uint32_t>(getpid())) {
            static const char* ok_btn[1] = { "OK" };
            nui_wsi_show_message_box_utf8(app.win, "Error", "Cannot profile myself.", ok_btn, 1);
        } else {
            app.config.last_process_name = chosen.name;
            app.modal_process_picker = 0;
            app_start_profiling(app, chosen.pid);
        }
    }
    nui_ui_end_panel(app.ui);

    nui_ui_end_modal(app.ui);
}

void draw_progress_modal(AppState& app) {
    // Pass open=nullptr so clicking outside doesn't accidentally kill an active profile session
    if (!app.modal_progress) return;
    if (!nui_ui_begin_modal(app.ui, "Profiling Session", 440, 214, nullptr)) return;

    auto& pr = app.progress;
    bool started = pr.started_sampling.load();
    bool paused = pr.sampling_paused.load();
    int samples = pr.samples_taken.load();
    int loaded_mods = pr.loaded_modules.load();
    int total_mods = pr.total_modules.load();
    int left_start = pr.seconds_left_to_start.load();
    int left_prof = pr.seconds_left_to_profile.load();

    float pulse = static_cast<float>((nui_wsi_get_ticks() % 1800)) / 1800.0f;
    char status[256];

    nui_ui_row(app.ui, 1, nullptr, 24);
    if (!started) {
        if (app.settings.sampling_start_delay == ProfilerSettings::SAMPLINGTIME_MANUALCONTROL) {
            nui_ui_progress_indeterminate(app.ui, pulse, 0);
            std::snprintf(status, sizeof(status), "Waiting... press 'Start Sampling' to begin.");
        } else {
            float frac = 1.0f - static_cast<float>(left_start) / static_cast<float>(std::max(1, app.settings.sampling_start_delay));
            nui_ui_progress(app.ui, frac, 0);
            std::snprintf(status, sizeof(status), "Starting in %d seconds...", left_start);
        }
    } else if (samples == 0 && total_mods > 0 && loaded_mods < total_mods) {
        float frac = static_cast<float>(loaded_mods) / static_cast<float>(std::max(1, total_mods));
        nui_ui_progress(app.ui, frac, 0);
        std::snprintf(status, sizeof(status), "Loading debug info: %d of %d modules...", loaded_mods, total_mods);
    } else if (app.settings.sampling_time == ProfilerSettings::SAMPLINGTIME_MANUALCONTROL) {
        nui_ui_progress_indeterminate(app.ui, paused ? 0.0f : pulse, 0);
        std::snprintf(status, sizeof(status), "%s — %d samples collected", paused ? "Paused" : "Sampling", samples);
    } else {
        float frac = 1.0f - static_cast<float>(left_prof) / static_cast<float>(std::max(1, app.settings.sampling_time));
        nui_ui_progress(app.ui, frac, 0);
        std::snprintf(status, sizeof(status), "%s — %d s left, %d samples collected",
                      paused ? "Paused" : "Sampling", left_prof, samples);
    }

    nui_ui_row(app.ui, 1, nullptr, 26);
    nui_ui_label_ex(app.ui, status, nullptr, nui_ui_get_theme(app.ui)->text, NUI_UI_ALIGN_CENTER);
    // Samples the kernel dropped are missing from the profile: say so while it samples.
    const std::string lost = lost_samples_text(pr);
    if (!lost.empty()) {
        const bool warn = lost_samples_pct(pr) > kLostSamplesWarnPct;
        nui_ui_row(app.ui, 1, nullptr, 20);
        nui_ui_label_ex(app.ui, (std::string("Samples ") + lost).c_str(), nullptr,
                        warn ? nui_ui_get_theme(app.ui)->warning : nui_ui_get_theme(app.ui)->text_dim, NUI_UI_ALIGN_CENTER);
    }
    nui_ui_space(app.ui, 10);

    int btns[2] = { 0, 0 };
    nui_ui_row(app.ui, 2, btns, 32);
    if (!started) {
        if (nui_ui_button_ex(app.ui, "Start Sampling", NUI_UI_BUTTON_PRIMARY, nullptr)) {
            pr.started_sampling = true;
        }
        if (nui_ui_button(app.ui, "Cancel")) {
            pr.finished_sampling = true;
            pr.started_sampling = true;
        }
    } else {
        if (nui_ui_button_ex(app.ui, "Stop Sampling", NUI_UI_BUTTON_PRIMARY, nullptr)) {
            pr.finished_sampling = true;
        }
        if (nui_ui_button(app.ui, paused ? "Continue" : "Pause")) {
            pr.sampling_paused = !paused;
        }
    }

    nui_ui_end_modal(app.ui);
}

void draw_abbreviations_modal(AppState& app) {
    if (!nui_ui_begin_modal(app.ui, "Symbol Abbreviations", 520, 360, &app.modal_abbreviations)) return;

    nui_ui_row(app.ui, 1, nullptr, 22);
    nui_ui_label_dim(app.ui, "Configured abbreviations:");
    NuiUiRect cr = nui_ui_content_rect(app.ui);
    NuiUiRect anchor = nui_ui_next_rect(app.ui);
    nui_ui_space(app.ui, 92);

    std::string selected_key;
    nui_ui_begin_scroll(app.ui, "abbr_list", NuiUiRect{ cr.x, anchor.y, cr.w, 118 });
    int idx = 0;
    for (const auto& [k, v] : app.settings.symbol_abbreviations) {
        std::string row = k + "  -->  " + v;
        nui_ui_push_id_int(app.ui, idx);
        if (nui_ui_selectable(app.ui, row.c_str(), idx == app.abbr_sel)) {
            app.abbr_sel = idx;
            std::snprintf(app.abbr_long, sizeof(app.abbr_long), "%s", k.c_str());
            std::snprintf(app.abbr_short, sizeof(app.abbr_short), "%s", v.c_str());
        }
        if (idx == app.abbr_sel) selected_key = k;
        nui_ui_pop_id(app.ui);
        ++idx;
    }
    nui_ui_end_scroll(app.ui);

    nui_ui_row(app.ui, 1, nullptr, 22);
    nui_ui_label_dim(app.ui, "Partial Symbol:");
    nui_ui_row(app.ui, 1, nullptr, 28);
    nui_ui_text_input(app.ui, "abbr_long", app.abbr_long, sizeof(app.abbr_long), "std::__cxx11::basic_string<char>");

    nui_ui_row(app.ui, 1, nullptr, 22);
    nui_ui_label_dim(app.ui, "Abbreviation:");
    nui_ui_row(app.ui, 1, nullptr, 28);
    nui_ui_text_input(app.ui, "abbr_short", app.abbr_short, sizeof(app.abbr_short), "std::string");

    int btns[4] = { 120, 90, 0, 90 };
    nui_ui_row(app.ui, 4, btns, 30);
    if (nui_ui_button(app.ui, "Add / Modify") && app.abbr_long[0]) {
        app.settings.symbol_abbreviations[app.abbr_long] = app.abbr_short;
        app.settings.changed = true;
        rebuild_callgraph_for_active(app);
        app_update_title(app);
    }
    if (nui_ui_button(app.ui, "Delete") && !selected_key.empty()) {
        app.settings.symbol_abbreviations.erase(selected_key);
        app.abbr_sel = -1;
        app.settings.changed = true;
        rebuild_callgraph_for_active(app);
        app_update_title(app);
    }
    (void)nui_ui_next_rect(app.ui);
    if (nui_ui_button_ex(app.ui, "Close", NUI_UI_BUTTON_PRIMARY, nullptr)) {
        app.modal_abbreviations = 0;
    }

    nui_ui_end_modal(app.ui);
}

void draw_find_modal(AppState& app) {
    if (!nui_ui_begin_modal(app.ui, "Find Function", 420, 180, &app.modal_find)) return;
    nui_ui_row(app.ui, 1, nullptr, 28);
    int res = nui_ui_text_input(app.ui, "find_input", app.find_query, sizeof(app.find_query), "Substring in function name...");
    int opts[2] = { 0, 0 };
    nui_ui_row(app.ui, 2, opts, 26);
    nui_ui_checkbox(app.ui, "Case sensitive", &app.find_case_sensitive);
    nui_ui_checkbox(app.ui, "Search down", &app.find_down);

    int btns[3] = { 0, 100, 90 };
    nui_ui_row(app.ui, 3, btns, 30);
    (void)nui_ui_next_rect(app.ui);
    if (nui_ui_button_ex(app.ui, "Find Next", NUI_UI_BUTTON_PRIMARY, nullptr) || (res & NUI_UI_TEXT_SUBMITTED)) {
        find_next_function(app);
    }
    if (nui_ui_button(app.ui, "Close##find")) app.modal_find = 0;
    nui_ui_end_modal(app.ui);
}

void draw_about_modal(AppState& app) {
    if (!nui_ui_begin_modal(app.ui, "About Luke Stackwalker (Arch Linux)", 500, 290, &app.modal_about)) return;
    const NuiUiTheme* th = nui_ui_get_theme(app.ui);
    nui_ui_paragraph(app.ui,
                     "Luke Stackwalker 2.0 (Arch Linux port) — Native CPU Sampling Profiler\n\n"
                     "Original Win32/x64 profiler (v1.0.8, commit 2b21956, wxWidgets 3.2.2.1) by Sami Sallinen (BSD license).\n\n"
                     "Arch Linux Architecture:\n"
                     "• GUI: libnativegui (X11/XWayland, FreeType + HarfBuzz)\n"
                     "• Sampling: perf_event_open + libdwfl (primary) & ptrace + libdwfl\n"
                     "• Symbols: elfutils libdwfl + Arch debuginfod + __cxa_demangle\n"
                     "• Disassembly: Zydis (MIT) | Call Graph: Graphviz (libgvc/libcgraph)",
                     nullptr, th->text);
    nui_ui_space(app.ui, 8);
    int row[2] = { 0, 96 };
    nui_ui_row(app.ui, 2, row, 30);
    (void)nui_ui_next_rect(app.ui);
    if (nui_ui_button_ex(app.ui, "OK##about", NUI_UI_BUTTON_PRIMARY, nullptr)) app.modal_about = 0;
    nui_ui_end_modal(app.ui);
}
} // namespace

void open_wizard_modal(AppState& app) {
    app.settings_before_wizard = app.settings;
    std::snprintf(app.wiz_exe, sizeof(app.wiz_exe), "%s", app.settings.executable.c_str());
    std::snprintf(app.wiz_args, sizeof(app.wiz_args), "%s", app.settings.command_line_args.c_str());
    std::snprintf(app.wiz_cwd, sizeof(app.wiz_cwd), "%s", app.settings.current_directory.c_str());
    std::snprintf(app.wiz_debuginfod_urls, sizeof(app.wiz_debuginfod_urls), "%s", app.settings.debuginfod_urls.c_str());
    std::snprintf(app.wiz_debuginfod_cache, sizeof(app.wiz_debuginfod_cache), "%s", app.settings.debuginfod_cache_path.c_str());
    app.wizard_page = 0;
    app.modal_wizard = 1;
}

void open_process_picker_modal(AppState& app) {
    refresh_process_list(app);
    app.modal_process_picker = 1;
}

void open_abbreviations_modal(AppState& app) {
    std::snprintf(app.abbr_long, sizeof(app.abbr_long), "%s", app.current_function.c_str());
    app.abbr_short[0] = 0;
    app.abbr_sel = -1;
    app.modal_abbreviations = 1;
}

void draw_all_modals(AppState& app) {
    draw_wizard_modal(app);
    draw_process_picker_modal(app);
    draw_progress_modal(app);
    draw_abbreviations_modal(app);
    draw_find_modal(app);
    draw_about_modal(app);
}

} // namespace lukesw
