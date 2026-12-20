#include <atomic>
#include <pthread.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

static std::atomic<bool> g_stop{ false };
static volatile double g_sink = 0.0;

__attribute__((noinline)) double burn_alpha(int iters) {
    double acc = 1.0;
    for (int i = 1; i <= iters; ++i) {
        acc += std::sin(static_cast<double>(i) * 0.001) * std::cos(static_cast<double>(i) * 0.002);
    }
    return acc;
}

__attribute__((noinline)) void burn_beta(int rounds) {
    double total = 0.0;
    for (int r = 0; r < rounds && !g_stop.load(std::memory_order_relaxed); ++r) {
        total += burn_alpha(2000);
    }
    g_sink = total;
}

__attribute__((noinline)) void worker_entry() {
    while (!g_stop.load(std::memory_order_relaxed)) {
        burn_beta(50);
    }
}

// Threads that live a few milliseconds each, one after another: a sampler has
// to trace them as they are created to sample more than a few.
__attribute__((noinline)) void short_entry() {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(15);
    while (std::chrono::steady_clock::now() < end) burn_alpha(2000);
}

int main(int argc, char** argv) {
    // The main thread ends first (pthread_exit) while a worker burns on: the
    // group leader stays a zombie until the worker ends.
    if (argc > 1 && std::string(argv[1]) == "leader-exit") {
        std::thread([] {
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            while (std::chrono::steady_clock::now() < end) burn_alpha(2000);
        }).detach();
        pthread_exit(nullptr);
    }
    if (argc > 1 && std::string(argv[1]) == "short") {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (std::chrono::steady_clock::now() < end) {
            std::thread t(short_entry);
            t.join();
        }
        return 0;
    }
    std::thread t1(worker_entry);
    std::thread t2(worker_entry);
    std::this_thread::sleep_for(std::chrono::seconds(4));
    g_stop.store(true);
    t1.join();
    t2.join();
    return 0;
}
