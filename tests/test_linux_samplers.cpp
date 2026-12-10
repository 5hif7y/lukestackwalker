#include "core/callgraph_layout.hpp"
#include "core/disassembler.hpp"
#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include "platform/sampler_backend.hpp"
#include <cstdio>
#include <string>

static int checks = 0, failures = 0;
#define CHECK(cond, msg) do { checks++; if (!(cond)) { failures++; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg)); } } while (0)

int main() {
    // Verify /proc process enumeration
    auto procs = lukesw::enumerate_processes();
    CHECK(!procs.empty(), "enumerate_processes returns running processes");

    lukesw::ProfilerSettings ps;
    ps.attach_to_process = false;
    ps.executable = TEST_TARGET_BIN;
    ps.sampling_start_delay = 0;
    ps.sampling_time = 1;
    ps.sample_freq_hz = 999;
    ps.sample_depth = 0;
    ps.use_debuginfod = false; // local target already has -g DWARF; keep test fast & offline
    ps.backend = lukesw::SamplingBackend::PerfEvent;

    auto backend = lukesw::create_sampler_backend(lukesw::SamplingBackend::PerfEvent);
    lukesw::SamplingProgress prog;
    lukesw::ProfileData profile;
    auto log_cb = [](bool err, const std::string& msg) {
        std::fprintf(err ? stderr : stdout, "[perf] %s\n", msg.c_str());
    };

    bool ok = backend->run(ps, 0, prog, profile, log_cb);
    CHECK(ok, "PerfEventSampler::run succeeds on multi-threaded target without root");
    CHECK(prog.samples_taken.load() >= 50, "collected >= 50 samples in 1s");
    CHECK(profile.thread_samples.size() >= 2, "captured samples across >= 2 worker threads");

    // Select all threads for unified inspection
    for (auto& [tid, _] : profile.thread_samples) profile.select_thread(tid, true);
    profile.produce_display_data();
    CHECK(profile.displayed != nullptr, "displayed sample info populated");

    lukesw::FunctionSample* alpha_fs = nullptr;
    if (profile.displayed) {
        for (auto* fs : profile.displayed->sorted_function_samples) {
            if (fs->function_name.find("burn_alpha") != std::string::npos) {
                alpha_fs = fs;
                break;
            }
        }
    }
    CHECK(alpha_fs != nullptr, "burn_alpha resolved via libdwfl + __cxa_demangle");
    if (alpha_fs) {
        CHECK(alpha_fs->file_name.find("test_sampler_target.cpp") != std::string::npos,
              "burn_alpha DWARF source filename resolved");
        CHECK(alpha_fs->min_line > 0 && alpha_fs->max_line >= alpha_fs->min_line,
              "burn_alpha DWARF line numbers resolved");

        bool saw_beta_caller = false;
        for (const auto& c : alpha_fs->callgraph) {
            if (c.function_sample && c.function_sample->function_name.find("burn_beta") != std::string::npos) {
                saw_beta_caller = true;
            }
        }
        CHECK(saw_beta_caller, "DWARF CFI unwind found burn_beta calling burn_alpha");

        lukesw::DisasmResult dis;
        CHECK(lukesw::disassemble_function(profile, alpha_fs->function_name, alpha_fs->module_name, dis),
              "Zydis disassembled burn_alpha from ELF bytes");
        CHECK(!dis.lines.empty() && dis.max_samples > 0, "disassembly has instruction-level IP hits");

        lukesw::CallGraphLayout gl;
        CHECK(lukesw::build_callgraph_layout(alpha_fs, profile.displayed, ps, false, gl),
              "Graphviz built call graph for burn_alpha");
        CHECK(gl.nodes.size() >= 2 && gl.edges.size() >= 1, "call graph has >= 2 nodes and >= 1 edge");
    }

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
