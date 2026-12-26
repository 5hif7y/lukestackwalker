// What test_windows_sampler samples: two threads that burn the CPU in
// burn_alpha, called by burn_beta, and a third that only waits, in wait_here.
// "short" runs threads of 15 ms one after another instead.
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <string>
#include <thread>

static std::atomic<bool> g_stop{ false };
static volatile double g_sink = 0.0;

__declspec(noinline) double burn_alpha(int iters) {
    double acc = 1.0;
    for (int i = 1; i <= iters; ++i) acc += std::sqrt(static_cast<double>(i) + acc) * 0.001;
    return acc;
}

__declspec(noinline) void burn_beta(int rounds) {
    double total = 0.0;
    for (int r = 0; r < rounds && !g_stop.load(std::memory_order_relaxed); ++r) total += burn_alpha(20000);
    g_sink = total;
}

__declspec(noinline) void worker_entry() {
    while (!g_stop.load(std::memory_order_relaxed)) burn_beta(50);
}

__declspec(noinline) void wait_here() {
    while (!g_stop.load()) {
        Sleep(200);
        g_sink = g_sink + 1.0; // no tail call: wait_here stays in the stack
    }
}

static void run_short_threads() {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < end) {
        std::thread([] {
            const auto stop = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
            while (std::chrono::steady_clock::now() < stop) burn_beta(5);
        }).join();
    }
}

int main(int argc, char** argv) {
    char expected[16];
    if (argc > 1 && std::string(argv[1]) == "short") {
        run_short_threads();
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "environment") { // runs only if the profiler passed the variable
        if (GetEnvironmentVariableA("LUKESW_TEST", expected, sizeof(expected)) != 2) return 1;
    }
    std::thread one(worker_entry), two(worker_entry), three(wait_here);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    g_stop.store(true);
    one.join();
    two.join();
    three.join();
    return 0;
}
