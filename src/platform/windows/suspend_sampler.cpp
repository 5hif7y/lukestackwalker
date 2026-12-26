#include "platform/windows/suspend_sampler.hpp"
#include "platform/windows/win32_util.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <dbghelp.h>
#include <map>
#include <thread>
#include <timeapi.h>
#include <tlhelp32.h>
#include <unordered_map>

namespace lukesw {
namespace {

using Clock = std::chrono::steady_clock;

int64_t ms_since(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

int64_t filetime_ms(const FILETIME& t) {
    return static_cast<int64_t>((static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime) / 10000);
}

// Cycles a thread has to have run for a CPU-time sweep to sample it. Suspending
// a thread that waits makes it run, to stop itself: any less and it would be
// sampled for having been sampled. What is below counts for the next sweeps.
constexpr ULONG64 kRanCycles = 100000;

struct ThreadTrack {
    Handle handle;
    ULONG64 cycles = 0;   // when last sampled
    int64_t kernel0 = 0, user0 = 0;
    Clock::time_point since;
    int64_t alive_ms = 0;
    bool gone = false;    // the handle still tells its times
    std::vector<StackFrame> stack; // when last sampled: what a thread that has not run since still has
};

bool thread_times(HANDLE thread, int64_t& kernel, int64_t& user) {
    FILETIME created, exited, k, u;
    if (!GetThreadTimes(thread, &created, &exited, &k, &u)) return false;
    kernel = filetime_ms(k);
    user = filetime_ms(u);
    return true;
}

// The registers and the stack of one thread, copied while it was suspended.
struct Snapshot {
    bool is_x86 = false;
    WOW64_CONTEXT x86{};
    alignas(16) CONTEXT x64{};
    uint64_t sp = 0;
    std::vector<uint8_t> stack;
    size_t stack_size = 0;
};

// dbghelp is single-threaded and its callbacks carry no user pointer: the one
// sampler that runs keeps here what the memory callback of StackWalk64 reads.
struct UnwindMemory {
    const Snapshot* snapshot = nullptr;
};
UnwindMemory g_unwind;

BOOL CALLBACK read_unwind_memory(HANDLE process, DWORD64 address, PVOID buffer, DWORD size, LPDWORD read) {
    const Snapshot* snap = g_unwind.snapshot;
    // An address of a 32-bit program comes sign-extended from 2 GiB up.
    if (snap && snap->is_x86) address &= 0xffffffffu;
    // The heuristics of dbghelp try any value as an address: sums here may wrap around.
    if (snap && address >= snap->sp && size <= snap->stack_size && address - snap->sp <= snap->stack_size - size) {
        std::memcpy(buffer, snap->stack.data() + (address - snap->sp), size);
        *read = size;
        return TRUE;
    }
    SIZE_T got = 0;
    const BOOL ok = ReadProcessMemory(process, reinterpret_cast<const void*>(address), buffer, size, &got);
    *read = static_cast<DWORD>(got);
    return ok;
}

class Symbols {
public:
    ~Symbols() {
        if (process_) SymCleanup(process_);
    }

    bool init(HANDLE process, const ProfilerSettings& settings, const std::filesystem::path& exe, const LogCallback& log) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS |
                      SYMOPT_INCLUDE_32BIT_MODULES | SYMOPT_NO_PROMPTS);
        std::wstring path;
        auto add = [&path](const std::wstring& entry) {
            if (entry.empty()) return;
            if (!path.empty()) path += L';';
            path += entry;
        };
        for (const auto& dir : settings.debug_info_paths) add(to_wide(dir));
        add(exe.parent_path().wstring());
        // Only the servers the settings name: asking one tells it which programs are profiled.
        if (settings.use_debuginfod && !settings.debuginfod_urls.empty()) {
            add(L"srv*" + to_wide(settings.debuginfod_cache_path) + L"*" + to_wide(settings.debuginfod_urls));
        }
        if (!SymInitializeW(process, path.empty() ? nullptr : path.c_str(), FALSE)) {
            log(true, "SymInitialize failed: " + error_text(GetLastError()));
            return false;
        }
        process_ = process;
        return true;
    }

    // Tells dbghelp of the modules loaded since the last call, and drops those that went.
    void refresh_modules(DWORD pid, SamplingProgress& progress) {
        Handle snapshot;
        for (int attempt = 0; attempt < 10 && !snapshot; ++attempt) {
            snapshot = Handle(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
            if (!snapshot && GetLastError() != ERROR_BAD_LENGTH) return; // not started yet, or gone
        }
        if (!snapshot) return;
        std::map<uint64_t, std::pair<uint32_t, std::wstring>> now;
        MODULEENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Module32FirstW(snapshot.get(), &entry); more; more = Module32NextW(snapshot.get(), &entry)) {
            now[reinterpret_cast<uint64_t>(entry.modBaseAddr)] = { entry.modBaseSize, entry.szExePath };
        }
        bool changed = false;
        for (auto it = modules_.begin(); it != modules_.end();) {
            auto same = now.find(it->first);
            if (same == now.end() || same->second != it->second) {
                SymUnloadModule64(process_, it->first);
                it = modules_.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        for (const auto& [base, module] : now) {
            if (modules_.count(base)) continue;
            SymLoadModuleExW(process_, nullptr, module.second.c_str(), nullptr, base, module.first, nullptr, 0);
            modules_[base] = module;
            changed = true;
        }
        if (changed) {
            frames_.clear();
            progress.total_modules = static_cast<int>(modules_.size());
            progress.loaded_modules = static_cast<int>(modules_.size());
        }
    }

    bool in_a_module(uint64_t pc) const {
        auto module = modules_.upper_bound(pc);
        if (module == modules_.begin()) return false;
        --module;
        return pc < module->first + module->second.first;
    }

    // Modules sampled whose names come from the export table or from nowhere.
    std::vector<std::string> modules_without_symbols() const {
        std::vector<std::string> out;
        for (const auto& [base, _] : sampled_) {
            IMAGEHLP_MODULEW64 info{};
            info.SizeOfStruct = sizeof(info);
            if (!SymGetModuleInfoW64(process_, base, &info)) continue;
            if (info.SymType == SymNone || info.SymType == SymExport || info.SymType == SymDeferred) out.push_back(to_utf8(info.ModuleName));
        }
        return out;
    }

    // Names a frame. The address of a caller is where it returns to, which may be
    // the next line or even the next function: it is looked up one byte before.
    const StackFrame& frame(uint64_t pc, bool is_return) {
        const uint64_t key = pc << 1 | (is_return ? 1 : 0);
        if (auto it = frames_.find(key); it != frames_.end()) return it->second;
        StackFrame out;
        out.pc = pc;
        const uint64_t at = is_return && pc ? pc - 1 : pc;
        if (in_a_module(at)) {
            const auto module = std::prev(modules_.upper_bound(at));
            out.module_name = to_utf8(std::filesystem::path(module->second.second).filename().c_str());
            sampled_[module->first] = true;
        }
        struct {
            SYMBOL_INFOW info;
            wchar_t name[1024];
        } symbol{};
        symbol.info.SizeOfStruct = sizeof(SYMBOL_INFOW);
        symbol.info.MaxNameLen = 1024;
        DWORD64 offset = 0;
        if (SymFromAddrW(process_, at, &offset, &symbol.info)) {
            out.function_name = to_utf8(symbol.info.Name);
            out.sym_start = symbol.info.Address;
            out.sym_size = symbol.info.Size;
        }
        IMAGEHLP_LINEW64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD column = 0;
        if (SymGetLineFromAddrW64(process_, at, &column, &line)) {
            out.file_name = to_utf8(line.FileName);
            out.line_number = static_cast<int>(line.LineNumber);
        }
        if (out.function_name.empty()) {
            char text[32];
            std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(pc));
            out.function_name = text;
        }
        return frames_.emplace(key, std::move(out)).first->second;
    }

    std::vector<uint64_t> unwind(HANDLE thread, Snapshot& snap, int max_depth) {
        std::vector<uint64_t> pcs;
        STACKFRAME64 f{};
        f.AddrPC.Mode = f.AddrFrame.Mode = f.AddrStack.Mode = AddrModeFlat;
        DWORD machine = IMAGE_FILE_MACHINE_AMD64;
        void* context = &snap.x64;
        if (snap.is_x86) {
            machine = IMAGE_FILE_MACHINE_I386;
            context = &snap.x86;
            f.AddrPC.Offset = snap.x86.Eip;
            f.AddrFrame.Offset = snap.x86.Ebp;
            f.AddrStack.Offset = snap.x86.Esp;
        } else {
            f.AddrPC.Offset = snap.x64.Rip;
            f.AddrFrame.Offset = snap.x64.Rbp;
            f.AddrStack.Offset = snap.x64.Rsp;
        }
        const size_t limit = max_depth > 0 ? static_cast<size_t>(max_depth) : 1024;
        g_unwind.snapshot = &snap;
        uint64_t last_sp = 0;
        while (pcs.size() < limit &&
               StackWalk64(machine, process_, thread, &f, context, read_unwind_memory, SymFunctionTableAccess64,
                           SymGetModuleBase64, nullptr)) {
            if (f.AddrPC.Offset == 0) break;
            // A stack that does not go up is a walk that lost its way.
            if (!pcs.empty() && f.AddrStack.Offset < last_sp) break;
            if (!pcs.empty() && f.AddrStack.Offset == last_sp && pcs.back() == f.AddrPC.Offset) break;
            last_sp = f.AddrStack.Offset;
            pcs.push_back(f.AddrPC.Offset);
        }
        g_unwind.snapshot = nullptr;
        return pcs;
    }

private:
    HANDLE process_ = nullptr;
    std::map<uint64_t, std::pair<uint32_t, std::wstring>> modules_; // base -> size, path
    std::map<uint64_t, bool> sampled_;
    std::unordered_map<uint64_t, StackFrame> frames_;
};

// Copies the registers and the stack of a thread, which stays suspended only for that.
// stopped_us: how long. A thread stops itself when it is its turn to run, so on a busy
// system most of the wait is for that turn, and is no time taken from the program.
bool take_snapshot(HANDLE process, HANDLE thread, bool is_x86, Snapshot& snap, double& stopped_us) {
    snap.is_x86 = is_x86;
    snap.stack_size = 0;
    const DWORD count = is_x86 ? Wow64SuspendThread(thread) : SuspendThread(thread);
    if (count == static_cast<DWORD>(-1)) return false;
    bool ok;
    if (is_x86) {
        snap.x86.ContextFlags = WOW64_CONTEXT_CONTROL | WOW64_CONTEXT_INTEGER;
        ok = Wow64GetThreadContext(thread, &snap.x86) != 0;
        snap.sp = snap.x86.Esp;
    } else {
        snap.x64.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        ok = GetThreadContext(thread, &snap.x64) != 0;
        snap.sp = snap.x64.Rsp;
    }
    const auto begin = Clock::now(); // the context is read once it has stopped
    if (ok) {
        SIZE_T got = 0;
        // Past the base of the stack nothing is mapped, and one read across it copies nothing.
        MEMORY_BASIC_INFORMATION region{};
        size_t want = snap.stack.size();
        if (VirtualQueryEx(process, reinterpret_cast<const void*>(snap.sp), &region, sizeof(region))) {
            const uint64_t end = reinterpret_cast<uint64_t>(region.BaseAddress) + region.RegionSize;
            want = static_cast<size_t>(std::min<uint64_t>(want, end - snap.sp));
        }
        if (ReadProcessMemory(process, reinterpret_cast<const void*>(snap.sp), snap.stack.data(), want, &got)) snap.stack_size = got;
    }
    ResumeThread(thread);
    stopped_us = std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
    return ok;
}

// The environment of this process with the variables of the settings, sorted as CreateProcess wants it.
std::wstring environment_block(const ProfilerSettings& settings) {
    auto less = [](const std::wstring& a, const std::wstring& b) { return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN; };
    std::map<std::wstring, std::wstring, decltype(less)> all(less);
    if (wchar_t* mine = GetEnvironmentStringsW()) {
        for (const wchar_t* at = mine; *at; at += wcslen(at) + 1) {
            const std::wstring entry = at;
            const size_t eq = entry.find(L'=', 1); // "=C:=C:\dir" is a variable called "=C:"
            if (eq != std::wstring::npos) all[entry.substr(0, eq)] = entry.substr(eq + 1);
        }
        FreeEnvironmentStringsW(mine);
    }
    for (const auto& [name, value] : settings.environment_variables) all[to_wide(name)] = to_wide(value);
    std::wstring block;
    for (const auto& [name, value] : all) {
        block += name + L'=' + value;
        block += L'\0';
    }
    block += L'\0';
    return block;
}

// A thread that waits for the CPU while it holds another one suspended stops the
// program for as long as the system is busy: it goes first
// while it does. The rest of the sampling only goes before the programs of
// normal priority, or with every core taken it would hardly get to sample; that
// it leaves them time is up to the pause between sweeps.
struct SamplerPriority {
    int before = GetThreadPriority(GetCurrentThread());
    explicit SamplerPriority(int priority) { SetThreadPriority(GetCurrentThread(), priority); }
    ~SamplerPriority() { SetThreadPriority(GetCurrentThread(), before); }
};

struct TimerPeriod { // sleeps of a millisecond instead of 15.6
    TimerPeriod() { timeBeginPeriod(1); }
    ~TimerPeriod() { timeEndPeriod(1); }
};

} // namespace

bool SuspendSampler::run(const ProfilerSettings& settings, uint32_t attach_pid, SamplingProgress& progress,
                         ProfileData& out_profile, const LogCallback& log) {
    progress.reset();
    out_profile.clear();
    auto emit = [&log](bool error, const std::string& text) {
        if (log) log(error, text);
    };
    auto fail = [&](const std::string& text) {
        emit(true, text);
        progress.finished_sampling = true;
        return false;
    };

    // 1. The program: launched, or opened.
    Handle process;
    DWORD pid = attach_pid;
    if (!settings.attach_to_process) {
        std::wstring exe = to_wide(settings.executable);
        std::wstring command = L"\"" + exe + L"\"";
        if (!settings.command_line_args.empty()) command += L" " + to_wide(settings.command_line_args);
        const std::wstring directory = to_wide(settings.current_directory);
        std::wstring environment = environment_block(settings);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION started{};
        // Its own group: the Ctrl+C that stops the sampling is not for it.
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
                            CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP, environment.data(),
                            directory.empty() ? nullptr : directory.c_str(), &startup, &started)) {
            return fail("Cannot start '" + settings.executable + "': " + error_text(GetLastError()));
        }
        CloseHandle(started.hThread);
        process = Handle(started.hProcess);
        pid = started.dwProcessId;
        emit(false, "Started '" + settings.executable + "' as process " + std::to_string(pid) + ".");
    } else {
        if (pid == 0) return fail("No process to attach to.");
        process = Handle(OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | SYNCHRONIZE, FALSE, pid));
        if (!process) return fail("Cannot open process " + std::to_string(pid) + ": " + error_text(GetLastError()));
    }

    BOOL wow64 = FALSE;
    IsWow64Process(process.get(), &wow64);
#ifdef _WIN64
    const bool is_x86 = wow64 != FALSE;
#else
    // A 32-bit build reads a 32-bit program as its own; the stack of a 64-bit one is out of its reach.
    const bool is_x86 = true;
    BOOL self_wow64 = FALSE;
    IsWow64Process(GetCurrentProcess(), &self_wow64);
    if (self_wow64 && !wow64) return fail("A 32-bit build of the profiler cannot sample a 64-bit program.");
#endif
    out_profile.samples_are_from_x86 = is_x86;

    wchar_t image[MAX_PATH * 4];
    DWORD image_length = static_cast<DWORD>(std::size(image));
    std::filesystem::path exe_path;
    if (QueryFullProcessImageNameW(process.get(), 0, image, &image_length)) exe_path = std::wstring(image, image_length);

    Symbols symbols;
    if (!symbols.init(process.get(), settings, exe_path, [&](bool e, const std::string& m) { emit(e, m); })) {
        progress.finished_sampling = true;
        return false;
    }
    const auto alive = [&] { return WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT; };

    // 2. The delay before sampling.
    TimerPeriod timer;
    if (settings.sampling_start_delay > 0) {
        const auto begin = Clock::now();
        const int64_t delay_ms = static_cast<int64_t>(settings.sampling_start_delay) * 1000;
        while (alive() && !progress.finished_sampling.load()) {
            const int64_t left = delay_ms - ms_since(begin);
            if (left <= 0) break;
            progress.seconds_left_to_start = static_cast<int>((left + 999) / 1000);
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(left, 50)));
        }
    }
    progress.seconds_left_to_start = 0;
    symbols.refresh_modules(pid, progress);

    std::map<DWORD, ThreadTrack> threads;
    auto refresh_threads = [&] {
        Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
        if (!snapshot) return;
        std::map<DWORD, bool> present;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Thread32First(snapshot.get(), &entry); more; more = Thread32Next(snapshot.get(), &entry)) {
            if (entry.th32OwnerProcessID != pid) continue;
            present[entry.th32ThreadID] = true;
            if (threads.count(entry.th32ThreadID)) continue;
            ThreadTrack track;
            track.handle = Handle(OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID));
            if (!track.handle) continue;
            QueryThreadCycleTime(track.handle.get(), &track.cycles);
            thread_times(track.handle.get(), track.kernel0, track.user0);
            track.since = Clock::now();
            threads.emplace(entry.th32ThreadID, std::move(track));
        }
        for (auto& [tid, track] : threads) {
            if (track.gone) continue;
            track.alive_ms = ms_since(track.since);
            track.gone = !present.count(tid);
        }
    };
    refresh_threads();

    // 3. The sweeps.
    const bool manual = settings.sampling_time == ProfilerSettings::SAMPLINGTIME_MANUALCONTROL;
    const auto period = std::chrono::microseconds(std::clamp(1000000 / std::max(1, settings.sample_freq_hz), 1000, 1000000));
    Snapshot snap;
    snap.stack.resize(static_cast<size_t>(settings.stack_copy_or(ProfilerSettings::STACK_COPY_MAX)));
    const auto start = Clock::now();
    auto left_ms = static_cast<int64_t>(settings.sampling_time) * 1000;
    auto slice = start; // since when left_ms counts: pauses do not
    auto last_threads = start, last_modules = start, next = start;
    uint64_t stops = 0, reused = 0, late = 0, sweeps = 0;
    double stopped_total = 0, stopped_max = 0;
    progress.seconds_left_to_profile = settings.sampling_time;
    progress.started_sampling = true;
    const SamplerPriority priority(THREAD_PRIORITY_HIGHEST);

    while (!progress.finished_sampling.load()) {
        if (!alive()) {
            emit(false, "Target process exited.");
            break;
        }
        if (progress.sampling_paused.load()) {
            left_ms -= ms_since(slice);
            while (progress.sampling_paused.load() && !progress.finished_sampling.load() && alive()) std::this_thread::sleep_for(std::chrono::milliseconds(25));
            slice = next = Clock::now();
            continue;
        }
        if (!manual) {
            const int64_t left = left_ms - ms_since(slice);
            progress.seconds_left_to_profile = static_cast<int>(std::max<int64_t>(0, (left + 999) / 1000));
            if (left <= 0) break;
        }
        if (ms_since(last_threads) >= 100) {
            refresh_threads();
            last_threads = Clock::now();
        }
        // While the program starts its modules come in one after another.
        if (ms_since(last_modules) >= (ms_since(start) < 5000 ? 100 : 1000)) {
            symbols.refresh_modules(pid, progress);
            last_modules = Clock::now();
        }

        sweeps++;
        const auto sweep_begin = Clock::now();
        for (auto& [tid, track] : threads) {
            if (track.gone) continue;
            ULONG64 cycles = 0;
            if (!QueryThreadCycleTime(track.handle.get(), &cycles)) continue;
            if (cycles - track.cycles < kRanCycles && (!wall_clock_ || !track.stack.empty())) {
                // It has not run: nothing for CPU time, and for wall-clock the
                // stack it had. A program has many threads that wait, and each
                // would be stopped and unwound at every sweep to see the same.
                if (wall_clock_) {
                    out_profile.record_callstack(tid, track.stack);
                    progress.samples_taken++;
                    reused++;
                }
                continue;
            }
            track.cycles = cycles;
            double stopped_us = 0;
            bool copied;
            {
                const SamplerPriority first(THREAD_PRIORITY_TIME_CRITICAL);
                copied = take_snapshot(process.get(), track.handle.get(), is_x86, snap, stopped_us);
            }
            if (!copied) continue;
            stops++;
            stopped_total += stopped_us;
            stopped_max = std::max(stopped_max, stopped_us);

            // Code of a module not told of yet, as when the program starts.
            if (!symbols.in_a_module(is_x86 ? snap.x86.Eip : snap.x64.Rip) && ms_since(last_modules) >= 10) {
                symbols.refresh_modules(pid, progress);
                last_modules = Clock::now();
            }
            const std::vector<uint64_t> pcs = symbols.unwind(track.handle.get(), snap, settings.sample_depth);
            std::vector<StackFrame> frames;
            frames.reserve(pcs.size());
            for (size_t i = 0; i < pcs.size(); ++i) {
                const StackFrame& frame = symbols.frame(pcs[i], i > 0);
                const bool outside = settings.stop_at_pc_outside_modules && frame.module_name.empty();
                if (!outside || i == 0) frames.push_back(frame);
                if (outside) break;
            }
            if (frames.empty()) continue;
            const StackFrame& top = frames.front();
            if (top.sym_start && !out_profile.has_memory_block(top.sym_start)) {
                std::vector<uint8_t> code(static_cast<size_t>(std::clamp<uint64_t>(top.sym_size, 16, 65536)));
                SIZE_T got = 0;
                if (!ReadProcessMemory(process.get(), reinterpret_cast<const void*>(top.sym_start), code.data(), code.size(), &got)) got = 0;
                code.resize(got);
                out_profile.add_memory_block(top.sym_start, top.function_name, top.module_name, std::move(code));
            }
            out_profile.record_callstack(tid, frames);
            progress.samples_taken++;
            if (wall_clock_) track.stack = std::move(frames);
        }

        next += period;
        const auto now = Clock::now();
        if (next > now) {
            std::this_thread::sleep_until(next);
        } else {
            // Behind: it rests as long as the sweep took, so that it never takes
            // more than half of the time of a core from what it samples.
            late++;
            std::this_thread::sleep_for(std::max<Clock::duration>(period, now - sweep_begin));
            next = Clock::now();
        }
    }

    // 4. The times of each thread. The handle of one that ended still tells them.
    refresh_threads();
    for (auto& [tid, info] : out_profile.thread_samples) {
        auto it = threads.find(tid);
        if (it == threads.end()) continue;
        int64_t kernel = 0, user = 0;
        if (thread_times(it->second.handle.get(), kernel, user)) {
            info.kernel_time_ms = std::max<int64_t>(0, kernel - it->second.kernel0);
            info.user_time_ms = std::max<int64_t>(0, user - it->second.user0);
        }
        info.running_time_ms = it->second.alive_ms;
    }

    const double seconds = std::max(0.001, static_cast<double>(ms_since(start)) / 1000.0);
    const auto samples = static_cast<unsigned long long>(progress.samples_taken.load());
    char summary[400];
    std::snprintf(summary, sizeof(summary),
                  "Done (%s): %llu samples (%llu of threads that had not run) of a %s program in %.2fs, %llu sweeps (%.1f/s, %.0f%% late); "
                  "threads stopped %.1f us per sample on average, %.1f us at most.",
                  name(), samples, static_cast<unsigned long long>(reused), is_x86 ? "32-bit" : "64-bit", seconds, static_cast<unsigned long long>(sweeps),
                  static_cast<double>(sweeps) / seconds, sweeps ? 100.0 * static_cast<double>(late) / static_cast<double>(sweeps) : 0.0,
                  stops ? stopped_total / static_cast<double>(stops) : 0.0, stopped_max);
    emit(false, summary);
    std::string unnamed;
    for (const auto& module : symbols.modules_without_symbols()) unnamed += (unnamed.empty() ? "" : ", ") + module;
    if (!unnamed.empty()) emit(false, "Sampled modules without debug information (names from their exports): " + unnamed + ".");
    progress.finished_sampling = true;
    out_profile.dirty_unsaved = true;
    return samples > 0;
}

std::unique_ptr<ISamplerBackend> create_sampler_backend(SamplingBackend kind) {
    return std::make_unique<SuspendSampler>(kind == SamplingBackend::Ptrace);
}

// Nothing: dbghelp takes the symbol servers through the settings.
void apply_sampler_environment(const ProfilerSettings&) {}

} // namespace lukesw
