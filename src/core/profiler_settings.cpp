#include "core/profiler_settings.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace lukesw {

namespace {
constexpr const char* kFileHeaderPrefix = "Luke StackWalker Project file version ";

std::string strip_cr(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

bool read_kv(std::istream& in, const std::string& expected_key, std::string& out_val) {
    std::string line;
    if (!std::getline(in, line)) return false;
    line = strip_cr(std::move(line));
    auto eq = line.find('=');
    if (eq == std::string::npos) return false;
    std::string key = line.substr(0, eq);
    if (key != expected_key) return false;
    out_val = line.substr(eq + 1);
    return true;
}
} // namespace

ProfilerSettings::ProfilerSettings() {
#ifdef _WIN32
    // No server by default: a request names the program profiled. Its .pdb is
    // looked for where the program says and beside it.
    if (const char* urls = std::getenv("LUKESW_SYMBOL_SERVER"); urls && *urls) debuginfod_urls = urls;
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) {
        debuginfod_cache_path = std::string(local) + "\\lukestackwalker\\symbols";
    }
#else
    const char* urls = std::getenv("DEBUGINFOD_URLS");
    if (urls && *urls) debuginfod_urls = urls;
    else debuginfod_urls = "https://debuginfod.archlinux.org";

    const char* xdg_cache = std::getenv("XDG_CACHE_HOME");
    if (xdg_cache && *xdg_cache) {
        debuginfod_cache_path = std::string(xdg_cache) + "/debuginfod_client";
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        debuginfod_cache_path = std::string(home) + "/.cache/debuginfod_client";
    } else {
        debuginfod_cache_path = "/tmp/debuginfod_client";
    }
#endif
}

bool ProfilerSettings::save_as(const std::filesystem::path& path) {
    std::ofstream f(path, std::ios::out | std::ios::trunc);
    if (!f) return false;

    f << kFileHeaderPrefix << CURRENT_VERSION << "\n";
    f << "exe=" << executable << "\n";
    f << "args=" << command_line_args << "\n";
    f << "ndebugPaths=" << debug_info_paths.size() << "\n";
    for (const auto& p : debug_info_paths) f << "debugpath=" << p << "\n";
    f << "sampledepth=" << sample_depth << "\n";
    f << "samplingstartdelay=" << sampling_start_delay << "\n";
    f << "samplingtime=" << sampling_time << "\n";
    f << "currentdirectory=" << current_directory << "\n";
    f << "source substitutions=" << source_file_substitutions.size() << "\n";
    for (const auto& [k, v] : source_file_substitutions) {
        f << "orig.file=" << k << "\n";
        f << "used file=" << v << "\n";
    }
    f << "symbol abbreviations=" << symbol_abbreviations.size() << "\n";
    for (const auto& [k, v] : symbol_abbreviations) {
        f << "partial symbol=" << k << "\n";
        f << "substitute=" << v << "\n";
    }
    f << "useSymbolServer=" << (use_debuginfod ? 1 : 0) << "\n";
    f << "environment variables=" << environment_variables.size() << "\n";
    for (const auto& [k, v] : environment_variables) {
        f << "variable=" << k << "\n";
        f << "value=" << v << "\n";
    }
    f << "attach to process=" << (attach_to_process ? 1 : 0) << "\n";
    f << "abort stack walk if address outside known modules=" << (stop_at_pc_outside_modules ? 1 : 0) << "\n";
    f << "symbol server cache path=" << debuginfod_cache_path << "\n";
    // v10 Linux extensions
    f << "sampling backend=" << (backend == SamplingBackend::PerfEvent ? "perf" : "ptrace") << "\n";
    f << "sample frequency hz=" << sample_freq_hz << "\n";
    f << "include kernel=" << (include_kernel ? 1 : 0) << "\n";
    f << "debuginfod urls=" << debuginfod_urls << "\n";
    // v11
    f << "stack copy bytes=" << stack_copy_bytes << "\n";

    changed = false;
    return f.good();
}

bool ProfilerSettings::load(const std::filesystem::path& path) {
    // A copy reads the file: the numbers are parsed with std::stoi, which
    // throws on a damaged value, and a failure half way keeps nothing of it.
    ProfilerSettings loaded = *this;
    try {
        if (!loaded.read(path)) return false;
    } catch (const std::exception&) {
        return false;
    }
    *this = std::move(loaded);
    return true;
}

bool ProfilerSettings::read(const std::filesystem::path& path) {
    std::ifstream f(path);
    if (!f) return false;

    std::string header;
    if (!std::getline(f, header)) return false;
    header = strip_cr(std::move(header));
    std::string prefix = kFileHeaderPrefix;
    if (header.rfind(prefix, 0) != 0) return false;
    int file_ver = 0;
    try {
        file_ver = std::stoi(header.substr(prefix.size()));
    } catch (...) {
        return false;
    }

    std::string val;
    if (!read_kv(f, "exe", executable)) return false;
    if (!read_kv(f, "args", command_line_args)) return false;

    if (!read_kv(f, "ndebugPaths", val)) return false;
    int n_paths = std::stoi(val);
    debug_info_paths.clear();
    for (int i = 0; i < n_paths; ++i) {
        if (!read_kv(f, "debugpath", val)) return false;
        debug_info_paths.push_back(val);
    }
    if (!read_kv(f, "sampledepth", val)) return false;
    sample_depth = std::stoi(val);
    if (!read_kv(f, "samplingstartdelay", val)) return false;
    sampling_start_delay = std::stoi(val);
    if (!read_kv(f, "samplingtime", val)) return false;
    sampling_time = std::stoi(val);

    if (file_ver >= 2) {
        if (!read_kv(f, "currentdirectory", current_directory)) return false;
    }
    source_file_substitutions.clear();
    if (file_ver >= 3) {
        if (!read_kv(f, "source substitutions", val)) return false;
        int n_subs = std::stoi(val);
        for (int i = 0; i < n_subs; ++i) {
            std::string orig, used;
            if (!read_kv(f, "orig.file", orig)) return false;
            if (!read_kv(f, "used file", used)) return false;
            source_file_substitutions[orig] = used;
        }
    }
    symbol_abbreviations.clear();
    if (file_ver >= 4) {
        if (!read_kv(f, "symbol abbreviations", val)) return false;
        int n_abbr = std::stoi(val);
        for (int i = 0; i < n_abbr; ++i) {
            std::string part, sub;
            if (!read_kv(f, "partial symbol", part)) return false;
            if (!read_kv(f, "substitute", sub)) return false;
            symbol_abbreviations[part] = sub;
        }
    }
    if (file_ver >= 5) {
        if (!read_kv(f, "useSymbolServer", val)) return false;
        use_debuginfod = (std::stoi(val) != 0);
    }
    environment_variables.clear();
    if (file_ver >= 6) {
        if (!read_kv(f, "environment variables", val)) return false;
        int n_vars = std::stoi(val);
        for (int i = 0; i < n_vars; ++i) {
            std::string var, ev;
            if (!read_kv(f, "variable", var)) return false;
            if (!read_kv(f, "value", ev)) return false;
            environment_variables[var] = ev;
        }
    }
    if (file_ver >= 7) {
        if (read_kv(f, "attach to process", val)) attach_to_process = (std::stoi(val) != 0);
    } else {
        attach_to_process = false;
    }
    if (file_ver >= 8) {
        if (read_kv(f, "abort stack walk if address outside known modules", val))
            stop_at_pc_outside_modules = (std::stoi(val) != 0);
    } else {
        stop_at_pc_outside_modules = true;
    }
    if (file_ver >= 9) {
        if (read_kv(f, "symbol server cache path", val) && !val.empty()) {
            debuginfod_cache_path = val;
        }
    }
    if (file_ver >= 10) {
        if (read_kv(f, "sampling backend", val)) {
            backend = (val == "ptrace") ? SamplingBackend::Ptrace : SamplingBackend::PerfEvent;
        }
        if (read_kv(f, "sample frequency hz", val)) sample_freq_hz = std::stoi(val);
        if (read_kv(f, "include kernel", val)) include_kernel = (std::stoi(val) != 0);
        if (read_kv(f, "debuginfod urls", val)) debuginfod_urls = val;
    }
    if (file_ver >= 11) {
        if (read_kv(f, "stack copy bytes", val)) stack_copy_bytes = std::stoi(val);
    }

    changed = false;
    return true;
}

int ProfilerSettings::stack_copy_or(int fallback) const {
    const int bytes = stack_copy_bytes > 0 ? stack_copy_bytes : fallback;
    return std::clamp(bytes, 1024, STACK_COPY_MAX) & ~7;
}

std::string ProfilerSettings::do_abbreviations(std::string input) const {
    for (const auto& [needle, repl] : symbol_abbreviations) {
        if (needle.empty()) continue;
        size_t pos = 0;
        while ((pos = input.find(needle, pos)) != std::string::npos) {
            input.replace(pos, needle.size(), repl);
            pos += repl.size();
        }
    }
    return input;
}

bool ProfilerSettings::operator==(const ProfilerSettings& rhs) const {
    return attach_to_process == rhs.attach_to_process &&
           use_debuginfod == rhs.use_debuginfod &&
           executable == rhs.executable &&
           command_line_args == rhs.command_line_args &&
           current_directory == rhs.current_directory &&
           debug_info_paths == rhs.debug_info_paths &&
           debuginfod_cache_path == rhs.debuginfod_cache_path &&
           debuginfod_urls == rhs.debuginfod_urls &&
           sample_depth == rhs.sample_depth &&
           sampling_start_delay == rhs.sampling_start_delay &&
           sampling_time == rhs.sampling_time &&
           sample_freq_hz == rhs.sample_freq_hz &&
           stack_copy_bytes == rhs.stack_copy_bytes &&
           include_kernel == rhs.include_kernel &&
           backend == rhs.backend &&
           source_file_substitutions == rhs.source_file_substitutions &&
           symbol_abbreviations == rhs.symbol_abbreviations &&
           environment_variables == rhs.environment_variables &&
           stop_at_pc_outside_modules == rhs.stop_at_pc_outside_modules;
}

} // namespace lukesw
