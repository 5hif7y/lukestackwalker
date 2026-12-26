#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include "platform/sampler_backend.hpp"
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <list>
#include <string>

namespace {

const char* const kUsage =
    "Usage: lukesw-profiler [-in project.lsp] -out profile.lsd [-pid PID | --exe PATH [--args \"...\"]]\n"
    "                       [--time SECONDS] [--freq HZ] [--backend cpu|wall] [--folded stacks.folded]\n"
    "                       [--stack-bytes 1024..65528] [--symbols DIR]... [--cwd DIR]\n"
    "--backend cpu samples the threads that run, wall every thread, waiting ones included\n"
    "(on Linux also by the name of what does it: perf and ptrace).\n"
    "Ctrl+C stops sampling and saves what was sampled; a second Ctrl+C quits at once.\n";

// What SIGINT stops: the sampling loops of the backends end when it is set.
// An atomic<bool> store is lock-free, so the handler may make it.
lukesw::SamplingProgress* g_progress = nullptr;

void on_interrupt(int) {
    if (!g_progress) return;
    g_progress->stop_requested.store(true);
    g_progress->finished_sampling.store(true);
}

} // namespace

int main(int argc, char* argv[]) {
    std::string in_lsp;
    std::string out_lsd;
    std::string exe_override;
    std::string args_override;
    uint32_t pid = 0;
    int duration_s = -1;
    int freq_hz = -1;
    std::string backend_override;
    std::string out_folded;
    int stack_bytes = 0;
    std::list<std::string> symbol_dirs;
    std::string directory;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        static const char* const kTakesValue[] = {"-in", "--in", "-out", "--out", "-pid", "--pid", "--exe", "--args",
                                                  "--time", "--freq", "--backend", "--folded", "--stack-bytes", "--symbols", "--cwd"};
        bool takes_value = false;
        for (const char* name : kTakesValue) takes_value = takes_value || a == name;
        if (takes_value && i + 1 >= argc) {
            std::fprintf(stderr, "Error: %s needs a value.\n%s", a.c_str(), kUsage);
            return 1;
        }
        if (a == "-in" || a == "--in") {
            in_lsp = argv[++i];
        } else if ((a == "-out" || a == "--out")) {
            out_lsd = argv[++i];
        } else if ((a == "-pid" || a == "--pid")) {
            pid = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (a == "--exe") {
            exe_override = argv[++i];
        } else if (a == "--args") {
            args_override = argv[++i];
        } else if (a == "--time") {
            duration_s = std::atoi(argv[++i]);
        } else if (a == "--freq") {
            freq_hz = std::atoi(argv[++i]);
        } else if (a == "--backend") {
            backend_override = argv[++i];
        } else if (a == "--stack-bytes") {
            stack_bytes = std::atoi(argv[++i]);
            if (stack_bytes < 1024 || stack_bytes > lukesw::ProfilerSettings::STACK_COPY_MAX) {
                std::fprintf(stderr, "Error: --stack-bytes is from 1024 to %d.\n", lukesw::ProfilerSettings::STACK_COPY_MAX);
                return 1;
            }
        } else if (a == "--cwd") {
            directory = argv[++i];
        } else if (a == "--symbols") {
            symbol_dirs.push_back(argv[++i]);
        } else if (a == "--folded") {
            out_folded = argv[++i];
        } else if (a == "-h" || a == "--help") {
            std::printf("%s", kUsage);
            return 0;
        } else {
            std::fprintf(stderr, "Error: unknown argument '%s'.\n%s", a.c_str(), kUsage);
            return 1;
        }
    }
    if (backend_override == "cpu") backend_override = "perf";
    if (backend_override == "wall") backend_override = "ptrace";
    if (!backend_override.empty() && backend_override != "perf" && backend_override != "ptrace") {
        std::fprintf(stderr, "Error: --backend is cpu (perf) or wall (ptrace), not '%s'.\n", backend_override.c_str());
        return 1;
    }

    if (out_lsd.empty()) {
        std::fprintf(stderr, "Error: -out <profile.lsd> is required.\n");
        return 1;
    }

    lukesw::ProfilerSettings ps;
    if (!in_lsp.empty()) {
        if (!ps.load(in_lsp)) {
            std::fprintf(stderr, "Error: failed to load settings file '%s'.\n", in_lsp.c_str());
            return 1;
        }
    }
    if (!exe_override.empty()) {
        ps.attach_to_process = false;
        ps.executable = exe_override;
        ps.command_line_args = args_override;
    }
    if (pid > 0) {
        ps.attach_to_process = true;
    }
    if (duration_s > 0) {
        ps.sampling_start_delay = 0;
        ps.sampling_time = duration_s;
    }
    if (freq_hz > 0) ps.sample_freq_hz = freq_hz;
    if (!directory.empty()) ps.current_directory = directory;
    ps.debug_info_paths.insert(ps.debug_info_paths.end(), symbol_dirs.begin(), symbol_dirs.end());
    if (stack_bytes > 0) ps.stack_copy_bytes = stack_bytes;
    if (backend_override == "perf") ps.backend = lukesw::SamplingBackend::PerfEvent;
    else if (backend_override == "ptrace") ps.backend = lukesw::SamplingBackend::Ptrace;

    if (!ps.attach_to_process && ps.executable.empty()) {
        std::fprintf(stderr, "Error: specify -pid <PID>, --exe <PATH>, or -in <project.lsp>.\n");
        return 1;
    }
    if (ps.sampling_start_delay == lukesw::ProfilerSettings::SAMPLINGTIME_MANUALCONTROL) ps.sampling_start_delay = 0;
    if (ps.sampling_time == lukesw::ProfilerSettings::SAMPLINGTIME_MANUALCONTROL) ps.sampling_time = 5;

    lukesw::apply_sampler_environment(ps);
    auto sampler = lukesw::create_sampler_backend(ps.backend);
    lukesw::SamplingProgress prog;
    lukesw::ProfileData data;
    auto log_cb = [](bool err, const std::string& msg) {
        std::fprintf(err ? stderr : stdout, "%s\n", msg.c_str());
        std::fflush(err ? stderr : stdout);
    };

    g_progress = &prog;
#ifdef _WIN32
    std::signal(SIGINT, on_interrupt); // which the CRT resets: the second Ctrl+C takes the default action
#else
    struct sigaction interrupt = {};
    interrupt.sa_handler = on_interrupt;
    interrupt.sa_flags = SA_RESETHAND; // the second Ctrl+C takes the default action
    sigaction(SIGINT, &interrupt, nullptr);
#endif
    const bool ran = sampler->run(ps, pid, prog, data, log_cb);
    signal(SIGINT, SIG_DFL);
    g_progress = nullptr;
    if (!ran) {
        std::fprintf(stderr, "Profiling failed.\n");
        return 2;
    }
    if (!data.save_lsd(out_lsd)) {
        std::fprintf(stderr, "Error: failed to save '%s'.\n", out_lsd.c_str());
        return 3;
    }
    if (!out_folded.empty()) {
        const int lines = data.save_folded(out_folded);
        if (lines < 0) {
            std::fprintf(stderr, "Error: failed to save '%s'.\n", out_folded.c_str());
            return 3;
        }
        std::printf("%d call paths written to %s\n", lines, out_folded.c_str());
    }
    return 0;
}
