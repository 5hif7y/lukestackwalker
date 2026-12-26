#include "core/disassembler.hpp"
#include "platform/sampler_backend.hpp"
#include "platform/windows/win32_util.hpp"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

static int checks = 0, failures = 0;
#define CHECK(cond, msg) do { checks++; if (!(cond)) { failures++; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, std::string(msg).c_str()); } } while (0)

using lukesw::SamplingBackend;

static lukesw::ProfilerSettings settings_for(const char* exe, const char* args, SamplingBackend kind) {
    lukesw::ProfilerSettings ps;
    ps.attach_to_process = false;
    ps.executable = exe;
    ps.command_line_args = args;
    ps.sampling_start_delay = 0;
    ps.sampling_time = 2;
    ps.sample_freq_hz = 200;
    ps.use_debuginfod = false;
    ps.backend = kind;
    return ps;
}

static lukesw::FunctionSample* find_function(lukesw::ProfileData& profile, const char* name) {
    for (auto& [tid, _] : profile.thread_samples) profile.select_thread(tid, true);
    profile.produce_display_data();
    if (!profile.displayed) return nullptr;
    for (auto* fs : profile.displayed->sorted_function_samples) {
        if (fs->function_name.find(name) != std::string::npos) return fs;
    }
    return nullptr;
}

static void run_suite(const char* exe, bool is_32, SamplingBackend kind) {
    const bool wall = kind == SamplingBackend::Ptrace;
    const std::string tag = std::string(is_32 ? "32-bit " : "64-bit ") + (wall ? "wall: " : "cpu: ");
    lukesw::ProfilerSettings ps = settings_for(exe, "environment", kind);
    ps.environment_variables["LUKESW_TEST"] = "ok";
    lukesw::SamplingProgress progress;
    lukesw::ProfileData profile;
    const bool ok = lukesw::create_sampler_backend(kind)->run(ps, 0, progress, profile, [&](bool err, const std::string& m) {
        std::fprintf(err ? stderr : stdout, "[%s] %s\n", tag.c_str(), m.c_str());
    });
    CHECK(ok, tag + "samples the program");
    CHECK(profile.samples_are_from_x86 == is_32, tag + "knows its word size");
    CHECK(progress.samples_taken.load() >= 30, tag + "takes samples (" + std::to_string(progress.samples_taken.load()) + ")");

    auto* alpha = find_function(profile, "burn_alpha");
    CHECK(alpha, tag + "names burn_alpha");
    if (!alpha) return;
    CHECK(alpha->module_name.find("test_sampler_target_win") != std::string::npos, tag + "names its module");
    CHECK(alpha->file_name.find("test_sampler_target_win.cpp") != std::string::npos, tag + "names its source file");
    CHECK(alpha->min_line >= 14 && alpha->max_line <= 18, tag + "its lines are those of burn_alpha (" + std::to_string(alpha->min_line) + "-" + std::to_string(alpha->max_line) + ")");
    bool from_beta = false;
    for (const auto& caller : alpha->callgraph) from_beta = from_beta || (caller.function_sample && caller.function_sample->function_name.find("burn_beta") != std::string::npos);
    CHECK(from_beta, tag + "burn_beta calls burn_alpha");
    lukesw::DisasmResult code;
    CHECK(lukesw::disassemble_function(profile, alpha->function_name, alpha->module_name, code) && code.max_samples > 0, tag + "disassembles burn_alpha with its hits");

    // Whole stacks: from burn_alpha down to where the thread starts.
    int whole = 0, all = 0, busy = 0;
    for (const auto& [tid, info] : profile.thread_samples) {
        for (const auto& [path, count] : info.folded_stacks) {
            if (path.find("burn_alpha") == std::string::npos) continue;
            all += count;
            if (path.find("worker_entry") != std::string::npos && path.find("BaseThreadInitThunk") != std::string::npos) whole += count;
        }
        if (info.function_samples.count(lukesw::function_key(alpha->module_name, alpha->function_name))) {
            busy++;
            CHECK(info.cpu_time_ms() > 0, tag + "a thread that burns has CPU time");
        }
    }
    CHECK(busy == 2, tag + "both threads that burn are sampled");
    CHECK(all > 0 && whole * 100 >= all * 95, tag + "95% of the stacks are whole (" + std::to_string(whole) + " of " + std::to_string(all) + ")");

    // The thread that waits: wall-clock sees it, CPU time (almost) does not.
    auto* waits = find_function(profile, "wait_here");
    const int waited = waits ? waits->inclusive_count : 0;
    const std::string seen = " (" + std::to_string(waited) + " samples, and " + std::to_string(all) + " of the two that burn)";
    if (wall) {
        CHECK(waited * 4 >= all, tag + "samples the thread that waits as the others" + seen);
    } else {
        CHECK(waited * 10 <= all, tag + "leaves out the thread that waits" + seen);
    }
}

static void run_short_threads() {
    auto ps = settings_for(TEST_TARGET_BIN, "short", SamplingBackend::PerfEvent);
    lukesw::SamplingProgress progress;
    lukesw::ProfileData profile;
    CHECK(lukesw::create_sampler_backend(ps.backend)->run(ps, 0, progress, profile, {}), "short threads: samples");
    CHECK(profile.thread_samples.size() >= 5, "short threads: follows them as they are created (" + std::to_string(profile.thread_samples.size()) + ")");
}

static void run_attach() {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION started{};
    std::wstring exe = lukesw::to_wide(TEST_TARGET_BIN), command = L"\"" + exe + L"\"";
    CHECK(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &started), "attach: starts the program");
    lukesw::Handle process(started.hProcess), thread(started.hThread);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto processes = lukesw::enumerate_processes();
    auto it = std::find_if(processes.begin(), processes.end(), [&](const auto& p) { return p.pid == started.dwProcessId; });
    CHECK(it != processes.end() && it->owned_by_current_user && it->name == "test_sampler_target_win.exe", "attach: the program is listed");

    auto ps = settings_for("", "", SamplingBackend::PerfEvent);
    ps.attach_to_process = true;
    lukesw::SamplingProgress progress;
    lukesw::ProfileData profile;
    CHECK(lukesw::create_sampler_backend(ps.backend)->run(ps, started.dwProcessId, progress, profile, {}), "attach: samples");
    CHECK(find_function(profile, "burn_alpha"), "attach: names burn_alpha");
    CHECK(WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT, "attach: the program runs on");
    DWORD code = 1;
    CHECK(WaitForSingleObject(process.get(), 20000) == WAIT_OBJECT_0 && GetExitCodeProcess(process.get(), &code) && code == 0, "attach: and ends well");
}

static void run_errors() {
    std::string said;
    auto keep = [&](bool err, const std::string& m) { if (err) said += m; };
    lukesw::SamplingProgress progress;
    lukesw::ProfileData profile;
    auto ps = settings_for("Z:\\no\\such\\program.exe", "", SamplingBackend::PerfEvent);
    CHECK(!lukesw::create_sampler_backend(ps.backend)->run(ps, 0, progress, profile, keep) && said.find("Cannot start") != std::string::npos, "a program that is not there: says so");
    said.clear();
    ps.attach_to_process = true;
    CHECK(!lukesw::create_sampler_backend(ps.backend)->run(ps, 0x7ffffffc, progress, profile, keep) && said.find("Cannot open") != std::string::npos, "a process that is not there: says so");
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    run_errors();
    run_suite(TEST_TARGET_BIN, sizeof(void*) == 4, SamplingBackend::PerfEvent);
    run_suite(TEST_TARGET_BIN, sizeof(void*) == 4, SamplingBackend::Ptrace);
    if (*TEST_TARGET32_BIN) {
        run_suite(TEST_TARGET32_BIN, true, SamplingBackend::PerfEvent);
        run_suite(TEST_TARGET32_BIN, true, SamplingBackend::Ptrace);
    } else {
        std::printf("no 32-bit target (LUKESW_TEST_TARGET32): its suites are skipped\n");
    }
    run_short_threads();
    run_attach();
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
