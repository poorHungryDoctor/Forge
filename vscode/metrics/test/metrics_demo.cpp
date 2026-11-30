#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

int main() {
    std::printf("Metrics demo PID: %lu\n", static_cast<unsigned long>(GetCurrentProcessId()));
    std::fflush(stdout);
    std::vector<unsigned char> memory;
    volatile std::uint64_t work = 1;

    for (int second = 1; second <= 30; ++second) {
        memory.resize(static_cast<std::size_t>(second) * 4 * 1024 * 1024);
        for (std::size_t offset = 0; offset < memory.size(); offset += 4096) {
            memory[offset] = static_cast<unsigned char>(second);
        }

        const auto busyUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (std::chrono::steady_clock::now() < busyUntil) {
            work = work * 1664525 + 1013904223;
        }
        std::printf("second %d: allocated %d MiB\n", second, second * 4);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return static_cast<int>(work & 0);
}