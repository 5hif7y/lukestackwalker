#include "ui/app_state.hpp"
#include "ui/callgraph_view.hpp"
#include "ui/code_panel.hpp"
#include "ui/dialogs.hpp"
#include "ui/results_table.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>

namespace lukesw {

namespace {

// Clean 16x16 monochrome inline SVGs for toolbar icons (tinted by libnativegui)
constexpr const char* kSvgOpen =
    "<svg viewBox='0 0 16 16'><path d='M1 3h5l2 2h7v8H1z' fill='#fff'/></svg>";
constexpr const char* kSvgSave =
    "<svg viewBox='0 0 16 16'><path d='M2 2h9l3 3v9H2V2zm2 1v4h6V3H4zm0 6v4h8V9H4z' fill='#fff'/></svg>";
constexpr const char* kSvgSaveProf =
    "<svg viewBox='0 0 16 16'><path d='M2 2h12v12H2V2zm2 8h2v2H4v-2zm3-4h2v6H7V6zm3-2h2v8h-2V4z' fill='#fff'/></svg>";
constexpr const char* kSvgSettings =
    "<svg viewBox='0 0 16 16'><circle cx='8' cy='8' r='3' fill='none' stroke='#fff' stroke-width='2'/><path d='M8 1v2M8 13v2M1 8h2M13 8h2M3 3l1.5 1.5M11.5 11.5L13 13M13 3l-1.5 1.5M4.5 11.5L3 13' stroke='#fff' stroke-width='1.8'/></svg>";
constexpr const char* kSvgRun =
    "<svg viewBox='0 0 16 16'><polygon points='4,2 14,8 4,14' fill='#fff'/></svg>";
constexpr const char* kSvgZoomIn =
    "<svg viewBox='0 0 16 16'><circle cx='7' cy='7' r='5' fill='none' stroke='#fff' stroke-width='1.6'/><path d='M11 11l3.5 3.5M7 4.5v5M4.5 7h5' stroke='#fff' stroke-width='1.6'/></svg>";
constexpr const char* kSvgZoomOut =
    "<svg viewBox='0 0 16 16'><circle cx='7' cy='7' r='5' fill='none' stroke='#fff' stroke-width='1.6'/><path d='M11 11l3.5 3.5M4.5 7h5' stroke='#fff' stroke-width='1.6'/></svg>";

enum MenuCmd {
    CMD_NONE = 0,
    CMD_SAVE_SETTINGS = 100,
    CMD_SAVE_SETTINGS_AS,
    CMD_LOAD_SETTINGS,
    CMD_LOAD_SOURCE,
    CMD_SAVE_PROFILE,
    CMD_LOAD_PROFILE,
    CMD_SAVE_CG_PNG,
    CMD_QUIT,
    CMD_FIND,
    CMD_COPY,
    CMD_PROJECT_SETUP,
    CMD_PROFILE_RUN,
    CMD_ZOOM_IN,
    CMD_ZOOM_OUT,
    CMD_MAXIMIZE,
    CMD_ABBREVIATE,
    CMD_IGNORE_FUNC,
    CMD_SHOW_PCT,
    CMD_SHOW_COUNTS,
    CMD_TOGGLE_THEME,
    CMD_MANUAL,
    CMD_ABOUT,
    CMD_MRU_BASE = 500
};

void apply_theme(AppState& app) {
    NuiUiTheme th = app.config.dark_theme ? nui_ui_default_theme() : nui_ui_light_theme();
    nui_ui_set_global_theme(&th);
    if (app.ui) nui_ui_set_theme(app.ui, &th);
    retokenize_code_views(app);
}

bool confirm_unsaved_profile(AppState& app) {
    if (!app.profile.dirty_unsaved) return true;
    static const char* btns[3] = { "Save", "Discard", "Cancel" };
    int r = nui_wsi_show_message_box_utf8(
        app.win, "Unsaved Profile",
        "The profile data has not been saved.\nDo you want to save before continuing?", btns, 3);
    if (r == 2 || r < 0) return false;
    if (r == 0) {
        if (char* p = nui_wsi_show_save_file_dialog_ex(app.win, "Save Profile Data",
                                                       "Luke Stackwalker data (*.lsd)|*.lsd|All files|*", "lsd")) {
            if (app.profile.save_lsd(p)) {
                app.current_data_file = p;
                app.config.add_mru(p);
                app_update_title(app);
            }
            nui_wsi_free(p);
        }
    }
    return true;
}

void trigger_profile_run(AppState& app) {
    if (app.sampling_running.load()) return;
    if (!app.settings.attach_to_process && app.settings.executable.empty()) {
        static const char* ok[1] = { "OK" };
        nui_wsi_show_message_box_utf8(
            app.win, "Project Not Configured",
            "Set an executable or enable Attach to Process in Profile -> Project Setup first.", ok, 1);
        return;
    }
    if (!confirm_unsaved_profile(app)) return;
    if (app.settings.attach_to_process) {
        open_process_picker_modal(app);
    } else {
        app_start_profiling(app, 0);
    }
}

void dispatch_command(AppState& app, int cmd) {
    if (cmd >= CMD_MRU_BASE && cmd < CMD_MRU_BASE + static_cast<int>(AppConfig::MAX_MRU)) {
        size_t idx = static_cast<size_t>(cmd - CMD_MRU_BASE);
        if (idx < app.config.mru_files.size()) {
            const std::string& p = app.config.mru_files[idx];
            std::string ext = std::filesystem::path(p).extension().string();
            if (ext == ".lsp") app_load_settings_file(app, p);
            else if (ext == ".lsd") app_load_profile_file(app, p);
        }
        return;
    }

    switch (cmd) {
        case CMD_SAVE_SETTINGS:
            if (!app.settings.settings_file_name.empty()) {
                if (app.settings.save_as(app.settings.settings_file_name)) {
                    app.push_log(false, "Saved settings: " + app.settings.settings_file_name);
                    app_update_title(app);
                }
                break;
            }
            [[fallthrough]];
        case CMD_SAVE_SETTINGS_AS:
            if (char* p = nui_wsi_show_save_file_dialog_ex(app.win, "Save Project Settings",
                                                           "Luke Stackwalker project (*.lsp)|*.lsp|All files|*", "lsp")) {
                if (app.settings.save_as(p)) {
                    app.settings.settings_file_name = p;
                    app.config.last_settings_file = p;
                    app.config.add_mru(p);
                    app.push_log(false, std::string("Saved settings: ") + p);
                    app_update_title(app);
                }
                nui_wsi_free(p);
            }
            break;
        case CMD_LOAD_SETTINGS:
            if (char* p = nui_wsi_show_open_file_dialog(app.win, "Load Project Settings",
                                                        "Luke Stackwalker project (*.lsp)|*.lsp|All files|*")) {
                app_load_settings_file(app, p);
                nui_wsi_free(p);
            }
            break;
        case CMD_LOAD_SOURCE:
            if (char* p = nui_wsi_show_open_file_dialog(app.win, "Locate Source File", "All files|*")) {
                if (!app.current_source_file.empty()) {
                    app.settings.source_file_substitutions[app.current_source_file] = p;
                    app.settings.changed = true;
                }
                load_source_document(app, app.current_source_file.empty() ? p : app.current_source_file, p);
                app_update_title(app);
                nui_wsi_free(p);
            }
            break;
        case CMD_SAVE_PROFILE:
            if (char* p = nui_wsi_show_save_file_dialog_ex(app.win, "Save Profile Data",
                                                           "Luke Stackwalker data (*.lsd)|*.lsd|All files|*", "lsd")) {
                if (app.profile.save_lsd(p)) {
                    app.current_data_file = p;
                    app.config.add_mru(p);
                    app.push_log(false, std::string("Saved profile: ") + p);
                    app_update_title(app);
                }
                nui_wsi_free(p);
            }
            break;
        case CMD_LOAD_PROFILE:
            if (!confirm_unsaved_profile(app)) break;
            if (char* p = nui_wsi_show_open_file_dialog(app.win, "Load Profile Data",
                                                        "Luke Stackwalker data (*.lsd)|*.lsd|All files|*")) {
                app_load_profile_file(app, p);
                nui_wsi_free(p);
            }
            break;
        case CMD_SAVE_CG_PNG:
            if (char* p = nui_wsi_show_save_file_dialog_ex(app.win, "Save Call Graph as PNG",
                                                           "PNG image (*.png)|*.png|All files|*", "png")) {
                if (save_callgraph_as_png(app, p)) {
                    app.push_log(false, std::string("Saved call graph PNG: ") + p);
                } else {
                    app.push_log(true, std::string("Failed to save call graph PNG: ") + p);
                }
                nui_wsi_free(p);
            }
            break;
        case CMD_QUIT:
            if (confirm_unsaved_profile(app)) app.quit_requested = 1;
            break;
        case CMD_FIND:
            app.modal_find = 1;
            nui_ui_focus_text(app.ui, "find_input");
            break;
        case CMD_COPY:
            app_copy_selection_or_details(app);
            break;
        case CMD_PROJECT_SETUP:
            open_wizard_modal(app);
            break;
        case CMD_PROFILE_RUN:
            trigger_profile_run(app);
            break;
        case CMD_ZOOM_IN:
            app.cg_zoom = std::min(2.5f, app.cg_zoom * 1.2f);
            break;
        case CMD_ZOOM_OUT:
            app.cg_zoom = std::max(0.25f, app.cg_zoom / 1.2f);
            break;
        case CMD_MAXIMIZE:
            app.maximized_pane = (app.maximized_pane == 0) ? 1 : ((app.maximized_pane + 1) % 4);
            break;
        case CMD_ABBREVIATE:
            open_abbreviations_modal(app);
            break;
        case CMD_IGNORE_FUNC:
            if (app.active_fs) {
                app.active_fs->ignored_from_display = !app.active_fs->ignored_from_display;
                rebuild_callgraph_for_active(app);
            }
            break;
        case CMD_SHOW_PCT:
            app.show_sample_counts = false;
            app.config.show_sample_counts = false;
            rebuild_callgraph_for_active(app);
            break;
        case CMD_SHOW_COUNTS:
            app.show_sample_counts = true;
            app.config.show_sample_counts = true;
            rebuild_callgraph_for_active(app);
            break;
        case CMD_TOGGLE_THEME:
            app.config.dark_theme = !app.config.dark_theme;
            apply_theme(app);
            break;
        case CMD_MANUAL:
            nui_wsi_open_url("https://github.com/5hif7y/lukestackwalker");
            break;
        case CMD_ABOUT:
            app.modal_about = 1;
            break;
        default:
            break;
    }
}

void draw_log_view(AppState& app, NuiUiRect r) {
    const NuiUiTheme* th = nui_ui_get_theme(app.ui);
    nui_gfx_fill_round_rect(app.win, r.x, r.y, r.w, r.h, th->radius, th->panel);

    std::vector<LogEntry> copy;
    bool jump_bottom = false;
    {
        std::lock_guard<std::mutex> lk(app.log_mtx);
        copy = app.logs;
        jump_bottom = app.log_scroll_bottom;
        app.log_scroll_bottom = false;
    }

    int row_h = 19;
    nui_ui_begin_scroll(app.ui, "log_scroll", NuiUiRect{ r.x + 2, r.y + 2, std::max(0, r.w - 4), std::max(0, r.h - 4) });
    for (size_t i = 0; i < copy.size(); ++i) {
        nui_ui_row(app.ui, 1, nullptr, row_h);
        nui_ui_label_ex(app.ui, copy[i].text.c_str(), app.small_font,
                        copy[i].is_error ? th->danger : th->text, NUI_UI_ALIGN_LEFT);
    }
    if (jump_bottom && !copy.empty()) {
        nui_ui_scroll_into_view(app.ui, "log_scroll", static_cast<int>(copy.size()) * (row_h + th->spacing), row_h);
    }
    nui_ui_end_scroll(app.ui);
    nui_gfx_draw_round_rect(app.win, r.x, r.y, r.w, r.h, th->radius, 1, th->border);
}

void draw_main_frame(AppState& app) {
    int ww = 0, wh = 0;
    nui_wsi_get_window_size(app.win, &ww, &wh);
    const NuiUiTheme* th = nui_ui_get_theme(app.ui);

    // Handle global keyboard shortcuts when no modal/text input is active
    bool any_modal = app.modal_wizard || app.modal_process_picker || app.modal_progress ||
                     app.modal_abbreviations || app.modal_find || app.modal_about;
    int pending_cmd = CMD_NONE;
    if (!any_modal && !nui_ui_text_focused(app.ui)) {
        if (nui_ui_key_pressed(app.ui, 'S', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_SAVE_SETTINGS;
        else if (nui_ui_key_pressed(app.ui, 'F', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_FIND;
        else if (nui_ui_key_pressed(app.ui, 'C', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_COPY;
        else if (nui_ui_key_pressed(app.ui, 'R', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_PROJECT_SETUP;
        else if (nui_ui_key_pressed(app.ui, NUI_EVT_KEY_F5, 0))     pending_cmd = CMD_PROFILE_RUN;
        else if (nui_ui_key_pressed(app.ui, 'I', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_ZOOM_IN;
        else if (nui_ui_key_pressed(app.ui, 'O', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_ZOOM_OUT;
        else if (nui_ui_key_pressed(app.ui, 'M', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_MAXIMIZE;
        else if (nui_ui_key_pressed(app.ui, 'A', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_ABBREVIATE;
        else if (nui_ui_key_pressed(app.ui, NUI_EVT_KEY_F2, 0))     pending_cmd = CMD_IGNORE_FUNC;
        else if (nui_ui_key_pressed(app.ui, 'P', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_SHOW_PCT;
        else if (nui_ui_key_pressed(app.ui, 'K', NUI_EVT_MOD_CTRL)) pending_cmd = CMD_SHOW_COUNTS;
        else if (nui_ui_key_pressed(app.ui, NUI_EVT_KEY_F1, 0))     pending_cmd = CMD_MANUAL;
        else if (nui_ui_key_pressed(app.ui, 'X', NUI_EVT_MOD_ALT))  pending_cmd = CMD_QUIT;
    }

    // 1. Menubar (28 px)
    constexpr int kMenuH = 28;
    constexpr int kToolH = 38;
    constexpr int kStatH = 24;

    nui_ui_begin_menubar(app.ui, NuiUiRect{ 0, 0, ww, kMenuH });
    std::vector<NuiUiMenuItem> file_items = {
        { "Save Project Settings...", "Ctrl+S", CMD_SAVE_SETTINGS, 0 },
        { "Save Project Settings As...", nullptr, CMD_SAVE_SETTINGS_AS, 0 },
        { "Load Project Settings...", nullptr, CMD_LOAD_SETTINGS, 0 },
        { nullptr, nullptr, 0, NUI_UI_MENU_SEPARATOR },
        { "Load Source File...", nullptr, CMD_LOAD_SOURCE, 0 },
        { nullptr, nullptr, 0, NUI_UI_MENU_SEPARATOR },
        { "Save Profile Data...", nullptr, CMD_SAVE_PROFILE, 0 },
        { "Load Profile Data...", nullptr, CMD_LOAD_PROFILE, 0 },
        { nullptr, nullptr, 0, NUI_UI_MENU_SEPARATOR },
        { "Save Call Graph as .png...", nullptr, CMD_SAVE_CG_PNG, app.callgraph.nodes.empty() ? NUI_UI_MENU_DISABLED : 0 },
    };
    std::vector<std::string> mru_labels;
    if (!app.config.mru_files.empty()) {
        file_items.push_back({ nullptr, nullptr, 0, NUI_UI_MENU_SEPARATOR });
        mru_labels.reserve(app.config.mru_files.size());
        for (size_t i = 0; i < app.config.mru_files.size(); ++i) {
            mru_labels.push_back(std::to_string(i + 1) + ". " + std::filesystem::path(app.config.mru_files[i]).filename().string());
            file_items.push_back({ mru_labels.back().c_str(), nullptr, CMD_MRU_BASE + static_cast<int>(i), 0 });
        }
    }
    file_items.push_back({ nullptr, nullptr, 0, NUI_UI_MENU_SEPARATOR });
    file_items.push_back({ "Exit", "Alt+X", CMD_QUIT, 0 });

    static const NuiUiMenuItem kEditItems[] = {
        { "Find Function...", "Ctrl+F", CMD_FIND, 0 },
        { "Copy Function Details", "Ctrl+C", CMD_COPY, 0 },
    };
    static const NuiUiMenuItem kProfileItems[] = {
        { "Project Setup...", "Ctrl+R", CMD_PROJECT_SETUP, 0 },
        { "Run Profiling Session", "F5", CMD_PROFILE_RUN, 0 },
    };
    NuiUiMenuItem view_items[] = {
        { "Zoom In Call Graph", "Ctrl+I", CMD_ZOOM_IN, 0 },
        { "Zoom Out Call Graph", "Ctrl+O", CMD_ZOOM_OUT, 0 },
        { "Cycle Maximize / Restore View", "Ctrl+M", CMD_MAXIMIZE, 0 },
        { nullptr, nullptr, 0, NUI_UI_MENU_SEPARATOR },
        { "Symbol Abbreviations...", "Ctrl+A", CMD_ABBREVIATE, 0 },
        { "Ignore / Include Function", "F2", CMD_IGNORE_FUNC, app.active_fs ? 0 : NUI_UI_MENU_DISABLED },
        { nullptr, nullptr, 0, NUI_UI_MENU_SEPARATOR },
        { "Show Samples as Percentages", "Ctrl+P", CMD_SHOW_PCT,
          NUI_UI_MENU_RADIO | (!app.show_sample_counts ? NUI_UI_MENU_CHECKED : 0) },
        { "Show Sample Counts", "Ctrl+K", CMD_SHOW_COUNTS,
          NUI_UI_MENU_RADIO | (app.show_sample_counts ? NUI_UI_MENU_CHECKED : 0) },
        { nullptr, nullptr, 0, NUI_UI_MENU_SEPARATOR },
        { "Dark Theme", nullptr, CMD_TOGGLE_THEME, app.config.dark_theme ? NUI_UI_MENU_CHECKED : 0 },
    };
    static const NuiUiMenuItem kHelpItems[] = {
        { "Documentation / Repo", "F1", CMD_MANUAL, 0 },
        { "About Luke Stackwalker...", nullptr, CMD_ABOUT, 0 },
    };

    if (int c = nui_ui_menu_ex(app.ui, "File", file_items.data(), static_cast<int>(file_items.size()))) pending_cmd = c;
    if (int c = nui_ui_menu_ex(app.ui, "Edit", kEditItems, 2)) pending_cmd = c;
    if (int c = nui_ui_menu_ex(app.ui, "Profile", kProfileItems, 2)) pending_cmd = c;
    if (int c = nui_ui_menu_ex(app.ui, "View", view_items, static_cast<int>(sizeof(view_items) / sizeof(view_items[0])))) pending_cmd = c;
    if (int c = nui_ui_menu_ex(app.ui, "Help", kHelpItems, 2)) pending_cmd = c;
    nui_ui_end_menubar(app.ui);

    // 2. Toolbar (38 px)
    NuiUiRect tb_r = { 0, kMenuH, ww, kToolH };
    nui_gfx_fill_rect_blend(app.win, tb_r.x, tb_r.y, tb_r.w, tb_r.h, th->panel | 0xFF000000u);
    nui_gfx_fill_rect_blend(app.win, tb_r.x, tb_r.y + tb_r.h - 1, tb_r.w, 1, th->border);

    nui_ui_begin_panel(app.ui, NuiUiRect{ 4, kMenuH + 3, ww - 8, kToolH - 6 }, 0);
    int tb_widths[10] = { 32, 32, 32, 32, 76, 32, 32, 66, 340, 0 };
    nui_ui_row(app.ui, 10, tb_widths, 28);

    auto tool_btn = [&](const char* id, NuiImage* ico, const char* tip, int cmd, int style = NUI_UI_BUTTON_NORMAL) {
        // Peek rect indirectly by measuring button after placement
        if (nui_ui_button_ex(app.ui, id, style, ico)) pending_cmd = cmd;
        (void)tip;
    };
    tool_btn("##tb_open", app.ico_open, "Load Project Settings", CMD_LOAD_SETTINGS);
    nui_ui_tooltip(app.ui, NuiUiRect{ 14, kMenuH + 5, 32, 28 }, "Load Project Settings");
    tool_btn("##tb_save", app.ico_save, "Save Project Settings", CMD_SAVE_SETTINGS);
    nui_ui_tooltip(app.ui, NuiUiRect{ 52, kMenuH + 5, 32, 28 }, "Save Project Settings (Ctrl+S)");
    tool_btn("##tb_savep", app.ico_save_prof, "Save Profile Data", CMD_SAVE_PROFILE);
    nui_ui_tooltip(app.ui, NuiUiRect{ 90, kMenuH + 5, 32, 28 }, "Save Profile Data (.lsd)");
    tool_btn("##tb_setup", app.ico_settings, "Project Setup", CMD_PROJECT_SETUP);
    nui_ui_tooltip(app.ui, NuiUiRect{ 128, kMenuH + 5, 32, 28 }, "Project Setup Wizard (Ctrl+R)");
    tool_btn("Run##tb_run", app.ico_run, "Run Profiling Session (F5)", CMD_PROFILE_RUN, NUI_UI_BUTTON_PRIMARY);
    nui_ui_tooltip(app.ui, NuiUiRect{ 166, kMenuH + 5, 76, 28 }, "Run Profiling Session (F5)");
    tool_btn("##tb_zin", app.ico_zoom_in, "Zoom In Call Graph", CMD_ZOOM_IN);
    nui_ui_tooltip(app.ui, NuiUiRect{ 248, kMenuH + 5, 32, 28 }, "Zoom In Call Graph (Ctrl+I)");
    tool_btn("##tb_zout", app.ico_zoom_out, "Zoom Out Call Graph", CMD_ZOOM_OUT);
    nui_ui_tooltip(app.ui, NuiUiRect{ 286, kMenuH + 5, 32, 28 }, "Zoom Out Call Graph (Ctrl+O)");

    nui_ui_label_ex(app.ui, "Threads:", nullptr, th->text_dim, NUI_UI_ALIGN_RIGHT);
    std::vector<const char*> tptrs;
    tptrs.reserve(app.thread_labels.size());
    for (const auto& s : app.thread_labels) tptrs.push_back(s.c_str());
    if (nui_ui_multi_select(app.ui, "threads_combo", tptrs.empty() ? nullptr : tptrs.data(),
                            static_cast<int>(tptrs.size()),
                            app.thread_checked.empty() ? nullptr : app.thread_checked.data())) {
        for (size_t i = 0; i < app.thread_ids.size(); ++i) {
            app.profile.select_thread(app.thread_ids[i], app.thread_checked[i] != 0);
        }
        app.profile.produce_display_data();
        app.active_fs = nullptr;
        app.selected_row = -1;
        app_rebuild_table_rows(app);
    }
    char bk_badge[64];
    std::snprintf(bk_badge, sizeof(bk_badge), "%s",
                  app.settings.backend == SamplingBackend::PerfEvent ? "perf_event" : "ptrace");
    nui_ui_badge(app.ui, bk_badge, th->accent);
    nui_ui_end_panel(app.ui);

    // 3. Main Workspace (Splitters: Top = Table | Code; Bottom = Log / Call Graph)
    NuiUiRect work = { 6, kMenuH + kToolH + 6, std::max(0, ww - 12), std::max(0, wh - kMenuH - kToolH - kStatH - 12) };

    if (app.maximized_pane == 1) {
        draw_results_table(app, work);
    } else if (app.maximized_pane == 2) {
        draw_code_panel(app, work);
    } else if (app.maximized_pane == 3) {
        const int btab_h = 30;
        nui_ui_begin_panel(app.ui, NuiUiRect{ work.x, work.y, work.w, btab_h }, 0);
        std::string cg_tab = app.active_fs ? ("Call Graph: " + app.settings.do_abbreviations(app.active_fs->function_name)) : "Call Graph";
        if (cg_tab.size() > 52) cg_tab = cg_tab.substr(0, 49) + "...";
        const char* btabs[2] = { "Log", cg_tab.c_str() };
        nui_ui_row(app.ui, 1, nullptr, btab_h - 4);
        nui_ui_tabs(app.ui, btabs, 2, &app.bottom_tab);
        nui_ui_end_panel(app.ui);
        NuiUiRect bbody = { work.x, work.y + btab_h, work.w, std::max(0, work.h - btab_h) };
        if (app.bottom_tab == 0) draw_log_view(app, bbody);
        else draw_callgraph_view(app, bbody);
    } else {
        NuiUiRect top_r{}, bot_r{};
        nui_ui_splitter(app.ui, "vsplit", work, NUI_UI_SPLIT_TOP_BOTTOM, &app.vert_split_y, 120, 100, &top_r, &bot_r);

        NuiUiRect left_r{}, right_r{};
        nui_ui_splitter(app.ui, "hsplit", top_r, NUI_UI_SPLIT_LEFT_RIGHT, &app.horz_split_x, 220, 220, &left_r, &right_r);

        draw_results_table(app, left_r);
        draw_code_panel(app, right_r);

        const int btab_h = 30;
        nui_ui_begin_panel(app.ui, NuiUiRect{ bot_r.x, bot_r.y, bot_r.w, btab_h }, 0);
        std::string cg_tab = app.active_fs ? ("Call Graph: " + app.settings.do_abbreviations(app.active_fs->function_name)) : "Call Graph";
        if (cg_tab.size() > 52) cg_tab = cg_tab.substr(0, 49) + "...";
        const char* btabs[2] = { "Log", cg_tab.c_str() };
        nui_ui_row(app.ui, 1, nullptr, btab_h - 4);
        nui_ui_tabs(app.ui, btabs, 2, &app.bottom_tab);
        nui_ui_end_panel(app.ui);

        NuiUiRect bbody = { bot_r.x, bot_r.y + btab_h, bot_r.w, std::max(0, bot_r.h - btab_h) };
        if (app.bottom_tab == 0) draw_log_view(app, bbody);
        else draw_callgraph_view(app, bbody);
    }

    // 4. Status Bar (24 px)
    NuiUiRect sb = { 0, wh - kStatH, ww, kStatH };
    nui_gfx_fill_rect_blend(app.win, sb.x, sb.y, sb.w, sb.h, th->panel | 0xFF000000u);
    nui_gfx_fill_rect_blend(app.win, sb.x, sb.y, sb.w, 1, th->border);
    nui_ui_draw_text(app.ui, NuiUiRect{ 10, sb.y, std::max(0, ww - 20), sb.h },
                     app.status_text.empty() ? "Ready — Press F5 to profile or File -> Load Profile Data (.lsd)" : app.status_text.c_str(),
                     app.small_font, th->text_dim, NUI_UI_ALIGN_LEFT);

    // 5. Modals (always last, drawn on top)
    draw_all_modals(app);

    if (pending_cmd != CMD_NONE) {
        dispatch_command(app, pending_cmd);
    }
}

} // namespace

void app_update_title(AppState& app) {
    std::string title = "Luke Stackwalker";
    if (!app.settings.settings_file_name.empty()) {
        title += " - " + std::filesystem::path(app.settings.settings_file_name).filename().string();
        if (app.settings.changed) title += "*";
    }
    if (!app.current_data_file.empty()) {
        title += " - " + std::filesystem::path(app.current_data_file).filename().string();
    }
    if (!app.current_function.empty()) {
        title += " - " + app.settings.do_abbreviations(app.current_function);
    }
    if (app.win) nui_wsi_set_window_title(app.win, title.c_str());
}

void app_select_caller(AppState& app, Caller* caller) {
    if (!caller || !caller->function_sample) return;
    FunctionSample* fs = caller->function_sample;
    app.current_function = fs->function_name;
    app.current_module = fs->module_name;

    bool got_src = false;
    if (!fs->file_name.empty()) {
        if (app.src_doc.original_path == fs->file_name && app.src_doc.loaded_ok) {
            got_src = true;
        } else {
            auto sub = app.settings.source_file_substitutions.find(fs->file_name);
            std::string open_from = (sub != app.settings.source_file_substitutions.end()) ? sub->second : "";
            got_src = load_source_document(app, fs->file_name, open_from);
        }
        app.current_source_file = fs->file_name;
    } else {
        app.current_source_file.clear();
        load_source_document(app, "");
    }

    int target_line = caller->line_number;
    if (fs == app.active_fs && app.profile.displayed && !fs->file_name.empty()) {
        auto it = app.profile.displayed->line_samples.find(fs->file_name);
        int best_sc = 0;
        if (it != app.profile.displayed->line_samples.end()) {
            // Only the lines the file has: a max_line past them reads nothing.
            const int last = std::min(fs->max_line, static_cast<int>(it->second.line_samples.size()) - 1);
            for (int l = std::max(1, fs->min_line); l <= last; ++l) {
                if (it->second.line_samples[static_cast<size_t>(l)].sample_count > best_sc) {
                    best_sc = it->second.line_samples[static_cast<size_t>(l)].sample_count;
                    target_line = l;
                }
            }
        }
        if (target_line <= 0 && fs->min_line <= fs->max_line) target_line = fs->min_line;
    }

    if (got_src && target_line > 0) {
        app.src_highlight_line = target_line - 1;
        app.src_scroll_to_line = target_line - 1;
    } else {
        app.src_highlight_line = -1;
    }

    bool got_disasm = load_disassembly_for(app, fs->function_name, fs->module_name);
    if (got_disasm && !got_src) app.code_tab = 1;
    else if (got_src && !got_disasm) app.code_tab = 0;

    app_update_title(app);
}

void app_select_row(AppState& app, int row) {
    if (row < 0 || row >= static_cast<int>(app.table_rows.size())) return;
    app.selected_row = row;
    app.active_fs = app.table_rows[static_cast<size_t>(row)];
    rebuild_callgraph_for_active(app);
    if (!app.callgraph.nodes.empty()) app.bottom_tab = 1;
    if (!app.active_fs->callgraph.empty()) {
        app_select_caller(app, &app.active_fs->callgraph.front());
    }

    // Update status bar with per-thread sample breakdown for this function
    std::multimap<int, uint32_t, std::greater<int>> per_thread;
    for (const auto& [tid, tsi] : app.profile.thread_samples) {
        auto it = tsi.function_samples.find(function_key(*app.active_fs));
        if (it != tsi.function_samples.end() && it->second.sample_count > 0) {
            per_thread.emplace(it->second.sample_count, tid);
        }
    }
    std::string st = app.settings.do_abbreviations(app.active_fs->function_name) + " — samples per thread: ";
    bool first = true;
    for (const auto& [cnt, tid] : per_thread) {
        if (!first) st += ", ";
        first = false;
        char b[64];
        std::snprintf(b, sizeof(b), "TID %u: %d", tid, cnt);
        st += b;
    }
    app.status_text = std::move(st);
}

void app_refresh_threads_and_table(AppState& app) {
    app.thread_ids.clear();
    app.thread_labels.clear();
    app.thread_checked.clear();

    std::vector<std::pair<uint32_t, const ThreadSampleInfo*>> sorted_threads;
    for (const auto& [tid, tsi] : app.profile.thread_samples) {
        sorted_threads.emplace_back(tid, &tsi);
    }
    std::sort(sorted_threads.begin(), sorted_threads.end(), [](const auto& a, const auto& b) {
        if (a.second->cpu_time_ms() != b.second->cpu_time_ms()) return a.second->cpu_time_ms() > b.second->cpu_time_ms();
        return a.second->total_samples > b.second->total_samples;
    });

    for (const auto& [tid, tsi] : sorted_threads) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "TID %u [%d samples, %zu funcs, %.2fs CPU]",
                      tid, tsi->total_samples, tsi->sorted_function_samples.size(),
                      static_cast<double>(tsi->cpu_time_ms()) / 1000.0);
        app.thread_ids.push_back(tid);
        app.thread_labels.push_back(buf);
        app.thread_checked.push_back(tsi->selected_for_display ? 1 : 0);
    }
    if (!app.thread_checked.empty() &&
        std::none_of(app.thread_checked.begin(), app.thread_checked.end(), [](int v) { return v != 0; })) {
        app.thread_checked[0] = 1;
        app.profile.select_thread(app.thread_ids[0], true);
        app.profile.produce_display_data();
    }
    app.active_fs = nullptr;
    app.selected_row = -1;
    app_rebuild_table_rows(app);
}

void app_start_profiling(AppState& app, uint32_t attach_pid) {
    if (app.sampler_thread.joinable()) app.sampler_thread.join();
    app.clear_logs();
    app.bottom_tab = 0; // Show live log
    app.progress.reset();
    app.sampling_running = true;
    app.sampling_done_pending = false;
    app.sampling_succeeded = false;
    app.modal_progress = 1;

    ProfilerSettings settings_copy = app.settings;
    apply_sampler_environment(settings_copy);
    app.sampler_thread = std::thread([&app, settings_copy, attach_pid]() {
        auto backend = create_sampler_backend(settings_copy.backend);
        bool ok = backend->run(settings_copy, attach_pid, app.progress, app.pending_profile,
                               [&app](bool err, const std::string& msg) { app.push_log(err, msg); });
        app.sampling_succeeded = ok;
        app.sampling_running = false;
        app.sampling_done_pending = true;
        if (app.win) nui_evt_wakeup(app.win);
    });
}

void app_finish_profiling_on_ui_thread(AppState& app) {
    if (!app.sampling_done_pending.exchange(false)) return;
    if (app.sampler_thread.joinable()) app.sampler_thread.join();
    app.modal_progress = 0;
    if (app.sampling_succeeded.load()) {
        app.profile = std::move(app.pending_profile);
        app.profile.produce_display_data();
        app.current_data_file.clear();
        app_refresh_threads_and_table(app);
    } else {
        app.push_log(true, "Profiling finished without collected samples.");
    }
    app_update_title(app);
}

void app_load_settings_file(AppState& app, const std::string& path) {
    if (!app.settings.load(path)) {
        app.push_log(true, "Failed to load project settings: " + path);
        return;
    }
    app.settings.settings_file_name = path;
    app.config.last_settings_file = path;
    app.config.add_mru(path);
    app.push_log(false, "Loaded project settings: " + path);
    app_update_title(app);
}

void app_load_profile_file(AppState& app, const std::string& path) {
    if (!app.profile.load_lsd(path)) {
        app.push_log(true, "Failed to load profile data: " + path);
        return;
    }
    app.current_data_file = path;
    app.config.add_mru(path);
    app.push_log(false, "Loaded profile data: " + path);
    app_refresh_threads_and_table(app);
    app_update_title(app);
}

void app_copy_selection_or_details(AppState& app) {
    if (app.current_function.empty()) return;
    std::string text = app.current_module + " " + app.current_source_file + " " + app.current_function;
    nui_wsi_set_clipboard_text(app.win, text.c_str());
    app.push_log(false, "Copied to clipboard: " + text);
}

} // namespace lukesw

int main(int argc, char* argv[]) {
    std::string cli_file;
    std::string screenshot_path;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--screenshot" && i + 1 < argc) {
            screenshot_path = argv[++i];
        } else if (cli_file.empty() && a[0] != '-') {
            cli_file = a;
        }
    }

    lukesw::AppState app;
    app.config.load();
    app.show_sample_counts = app.config.show_sample_counts;

    const bool headless = !screenshot_path.empty();
    if (!headless) nui_wsi_enable_high_dpi();

    int init_w = std::clamp(app.config.window_w, 800, 3840);
    int init_h = std::clamp(app.config.window_h, 540, 2160);
    app.win = headless ? nui_gfx_create_canvas(init_w, init_h)
                       : nui_wsi_create_window("Luke Stackwalker", init_w, init_h);
    if (!app.win) {
        std::fprintf(stderr, "Failed to create window/canvas.\n");
        return 1;
    }
    if (!headless) nui_wsi_set_min_window_size(app.win, 760, 480);

    char* ui_path = nui_gfx_find_system_font(NUI_GFX_FONT_UI);
    char* mono_path = nui_gfx_find_system_font(NUI_GFX_FONT_MONO);
    app.ui_font = nui_gfx_load_font(ui_path, 14.0f);
    app.small_font = nui_gfx_load_font(ui_path, 12.0f);
    app.mono_font = nui_gfx_load_font(mono_path ? mono_path : ui_path, 13.0f);
    nui_wsi_free(ui_path);
    nui_wsi_free(mono_path);

    if (!app.ui_font) {
        std::fprintf(stderr, "Failed to load UI font.\n");
        return 1;
    }

    app.ico_open = nui_gfx_load_svg_from_memory(lukesw::kSvgOpen, static_cast<int>(std::strlen(lukesw::kSvgOpen)), 16, 16);
    app.ico_save = nui_gfx_load_svg_from_memory(lukesw::kSvgSave, static_cast<int>(std::strlen(lukesw::kSvgSave)), 16, 16);
    app.ico_save_prof = nui_gfx_load_svg_from_memory(lukesw::kSvgSaveProf, static_cast<int>(std::strlen(lukesw::kSvgSaveProf)), 16, 16);
    app.ico_settings = nui_gfx_load_svg_from_memory(lukesw::kSvgSettings, static_cast<int>(std::strlen(lukesw::kSvgSettings)), 16, 16);
    app.ico_run = nui_gfx_load_svg_from_memory(lukesw::kSvgRun, static_cast<int>(std::strlen(lukesw::kSvgRun)), 16, 16);
    app.ico_zoom_in = nui_gfx_load_svg_from_memory(lukesw::kSvgZoomIn, static_cast<int>(std::strlen(lukesw::kSvgZoomIn)), 16, 16);
    app.ico_zoom_out = nui_gfx_load_svg_from_memory(lukesw::kSvgZoomOut, static_cast<int>(std::strlen(lukesw::kSvgZoomOut)), 16, 16);

    app.ui = nui_ui_create(app.win, app.ui_font, app.small_font);
    lukesw::apply_theme(app);
    app.vert_split_y = (init_h * 3) / 5;
    app.horz_split_x = init_w / 2;

    if (!cli_file.empty()) {
        std::string ext = std::filesystem::path(cli_file).extension().string();
        if (ext == ".lsp") lukesw::app_load_settings_file(app, cli_file);
        else if (ext == ".lsd") lukesw::app_load_profile_file(app, cli_file);
    } else if (!app.config.last_settings_file.empty() && std::filesystem::exists(app.config.last_settings_file)) {
        lukesw::app_load_settings_file(app, app.config.last_settings_file);
    }
    lukesw::app_update_title(app);

    if (headless) {
        do {
            nui_ui_begin(app.ui);
            lukesw::draw_main_frame(app);
        } while (nui_ui_end(app.ui));
        int ok = nui_gfx_save_png(app.win, screenshot_path.c_str());
        nui_ui_destroy(app.ui);
        nui_gfx_free_canvas(app.win);
        return ok ? 0 : 1;
    }

    nui_wsi_show_window(app.win, 1);
    nui_wsi_set_timer(app.win, 1, 250); // periodic UI refresh only when progress modal or caret is active

    auto process_event = [&](const NuiEvent& ev, bool& need_redraw) -> bool {
        if (ev.type == NUI_EVT_TYPE_QUIT) {
            if (lukesw::confirm_unsaved_profile(app)) {
                app.quit_requested = 1;
                return false;
            }
            need_redraw = true;
            return true;
        }
        if (ev.type == NUI_EVT_TYPE_TIMER) {
            if (app.modal_progress || nui_ui_text_focused(app.ui)) need_redraw = true;
            return true;
        }
        nui_ui_handle_event(app.ui, &ev);
        need_redraw = true;
        return true;
    };

    bool dirty = true;
    while (!app.quit_requested) {
        if (app.sampling_done_pending.load()) {
            lukesw::app_finish_profiling_on_ui_thread(app);
            dirty = true;
        }
        if (dirty) {
            int passes = 0;
            do {
                nui_ui_begin(app.ui);
                lukesw::draw_main_frame(app);
            } while (nui_ui_end(app.ui) && ++passes < 4);
            nui_wsi_present(app.win);
            dirty = false;
        }
        if (app.quit_requested) break;

        NuiEvent ev{};
        if (!nui_evt_wait_timeout(&ev, app.modal_progress ? 80 : 250)) {
            if (app.modal_progress || nui_ui_text_focused(app.ui)) dirty = true;
            continue;
        }
        if (!process_event(ev, dirty)) break;
        // Drain and coalesce all queued events (mouse motion, scroll, resize) before painting one frame
        while (nui_evt_poll(&ev)) {
            if (!process_event(ev, dirty)) break;
        }
    }

    // Stop background sampler cleanly if running
    if (app.sampling_running.load()) {
        app.progress.finished_sampling = true;
        app.progress.started_sampling = true;
    }
    if (app.sampler_thread.joinable()) app.sampler_thread.join();

    nui_wsi_get_window_size(app.win, &app.config.window_w, &app.config.window_h);
    app.config.save();

    nui_wsi_kill_timer(app.win, 1);
    nui_ui_destroy(app.ui);
    nui_wsi_destroy_window(app.win);
    nui_gfx_free_image(app.ico_open);
    nui_gfx_free_image(app.ico_save);
    nui_gfx_free_image(app.ico_save_prof);
    nui_gfx_free_image(app.ico_settings);
    nui_gfx_free_image(app.ico_run);
    nui_gfx_free_image(app.ico_zoom_in);
    nui_gfx_free_image(app.ico_zoom_out);
    nui_gfx_free_font(app.ui_font);
    nui_gfx_free_font(app.small_font);
    nui_gfx_free_font(app.mono_font);
    return 0;
}
