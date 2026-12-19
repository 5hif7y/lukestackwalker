#pragma once
#include "core/app_config.hpp"
#include "core/callgraph_layout.hpp"
#include "core/disassembler.hpp"
#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include "nui.h"
#include "platform/sampler_backend.hpp"
#include "ui/syntax_lexer.hpp"
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lukesw {

struct LogEntry {
    bool is_error = false;
    std::string text;
};

struct SourceDocument {
    std::string original_path;
    std::string loaded_path;
    std::vector<std::string> lines;
    std::vector<std::vector<NuiUiCodeSpan>> spans;
    SyntaxLang lang = SyntaxLang::Plain;
    bool loaded_ok = false;
    int max_line_samples = 0;
    const FileLineInfo* line_info = nullptr;
};

struct AppState {
    NuiWindow* win = nullptr;
    NuiUiContext* ui = nullptr;
    NuiFont* ui_font = nullptr;
    NuiFont* small_font = nullptr;
    NuiFont* mono_font = nullptr;

    // Toolbar SVG icons
    NuiImage* ico_open = nullptr;
    NuiImage* ico_save = nullptr;
    NuiImage* ico_save_prof = nullptr;
    NuiImage* ico_settings = nullptr;
    NuiImage* ico_run = nullptr;
    NuiImage* ico_zoom_in = nullptr;
    NuiImage* ico_zoom_out = nullptr;

    ProfilerSettings settings;
    ProfilerSettings settings_before_wizard;
    ProfileData profile;
    AppConfig config;

    // Displayed function table state
    std::vector<FunctionSample*> table_rows;
    int selected_row = -1;
    int sort_col = 1; // 0=Function, 1=Samples, 2=Inclusive, 3=SrcFile, 4=Lines, 5=Module
    bool sort_asc = false;
    FunctionSample* active_fs = nullptr;
    std::string current_function;
    std::string current_module;
    std::string current_source_file;
    std::string current_data_file;
    std::string status_text;

    // Thread selector toolbar state
    std::vector<uint32_t> thread_ids;
    std::vector<std::string> thread_labels;
    std::vector<int> thread_checked;

    // Splitters & Tabs
    int vert_split_y = 480;
    int horz_split_x = 560;
    int maximized_pane = 0; // 0=normal, 1=table, 2=code, 3=bottom
    int code_tab = 0;       // 0=Source, 1=Disassembly
    int bottom_tab = 0;     // 0=Log, 1=Call Graph
    bool show_sample_counts = false;

    // Source & Disassembly viewer state
    SourceDocument src_doc;
    DisasmResult disasm;
    std::vector<std::vector<NuiUiCodeSpan>> disasm_spans;
    int src_highlight_line = -1;
    int src_scroll_to_line = -1;
    int src_sx = 0, src_sy = 0;
    int src_sl = -1, src_sc = 0, src_el = -1, src_ec = 0;
    int asm_highlight_line = -1;
    int asm_scroll_to_line = -1;
    int asm_sx = 0, asm_sy = 0;
    int asm_sl = -1, asm_sc = 0, asm_el = -1, asm_ec = 0;

    // Call Graph state
    CallGraphLayout callgraph;
    float cg_zoom = 1.0f;
    int cg_sx = 0, cg_sy = 0;
    bool cg_needs_center = false;

    // Thread-safe log
    std::mutex log_mtx;
    std::vector<LogEntry> logs;
    bool log_scroll_bottom = false;

    // Background profiling session
    std::thread sampler_thread;
    SamplingProgress progress;
    ProfileData pending_profile;
    std::atomic<bool> sampling_running{ false };
    std::atomic<bool> sampling_done_pending{ false };
    std::atomic<bool> sampling_succeeded{ false };

    // Modal state
    int modal_wizard = 0;
    int wizard_page = 0;
    int modal_process_picker = 0;
    int modal_progress = 0;
    int modal_abbreviations = 0;
    int modal_find = 0;
    int modal_about = 0;
    int quit_requested = 0;

    // Dialog scratch buffers
    std::vector<ProcessEntry> proc_list;
    int proc_selected = -1;
    int proc_sort_by_name = 1;
    char proc_filter[128] = {};

    char wiz_exe[512] = {};
    char wiz_args[512] = {};
    char wiz_cwd[512] = {};
    char wiz_env_input[256] = {};
    int wiz_env_sel = -1;
    char wiz_debuginfod_urls[512] = {};
    char wiz_debuginfod_cache[512] = {};
    int wiz_debug_path_sel = -1;

    char abbr_long[256] = {};
    char abbr_short[128] = {};
    int abbr_sel = -1;

    char find_query[128] = {};
    int find_case_sensitive = 0;
    int find_down = 1;

    void push_log(bool is_error, const std::string& msg) {
        std::lock_guard<std::mutex> lk(log_mtx);
        logs.push_back(LogEntry{ is_error, msg });
        log_scroll_bottom = true;
        if (win) nui_evt_wakeup(win);
    }

    void clear_logs() {
        std::lock_guard<std::mutex> lk(log_mtx);
        logs.clear();
    }
};

// Cross-module actions implemented in main_gui.cpp / code_panel.cpp / callgraph_view.cpp
void app_update_title(AppState& app);
void app_refresh_threads_and_table(AppState& app);
void app_rebuild_table_rows(AppState& app);
void app_select_row(AppState& app, int row);
void app_select_caller(AppState& app, Caller* caller);
void app_start_profiling(AppState& app, uint32_t attach_pid);
void app_finish_profiling_on_ui_thread(AppState& app);
void app_load_settings_file(AppState& app, const std::string& path);
void app_load_profile_file(AppState& app, const std::string& path);
void app_copy_selection_or_details(AppState& app);

} // namespace lukesw
