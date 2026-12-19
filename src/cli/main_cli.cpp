#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include "platform/sampler_backend.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

int main(int argc, char* argv[]) {
    std::string in_lsp;
    std::string out_lsd;
    std::string exe_override;
    std::string args_override;
    uint32_t pid = 0;
    int duration_s = -1;
    int freq_hz = -1;
    std::string backend_override;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if ((a == "-in" || a == "--in") && i + 1 < argc) {
            in_lsp = argv[++i];
        } else if ((a == "-out" || a == "--out") && i + 1 < argc) {
            out_lsd = argv[++i];
        } else if ((a == "-pid" || a == "--pid") && i + 1 < argc) {
            pid = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (a == "--exe" && i + 1 < argc) {
            exe_override = argv[++i];
        } else if (a == "--args" && i + 1 < argc) {
            args_override = argv[++i];
        } else if (a == "--time" && i + 1 < argc) {
            duration_s = std::atoi(argv[++i]);
        } else if (a == "--freq" && i + 1 < argc) {
            freq_hz = std::atoi(argv[++i]);
        } else if (a == "--backend" && i + 1 < argc) {
            backend_override = argv[++i];
        } else if (a == "-h" || a == "--help") {
            std::printf("Usage: lukesw-profiler [-in project.lsp] -out profile.lsd [-pid PID | --exe PATH [--args \"...\"]]\n"
                        "                       [--time SECONDS] [--freq HZ] [--backend perf|ptrace]\n");
            return 0;
        }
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

    if (!sampler->run(ps, pid, prog, data, log_cb)) {
        std::fprintf(stderr, "Profiling failed.\n");
        return 2;
    }
    if (!data.save_lsd(out_lsd)) {
        std::fprintf(stderr, "Error: failed to save '%s'.\n", out_lsd.c_str());
        return 3;
    }
    return 0;
}
