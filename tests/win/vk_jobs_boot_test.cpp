// gpu/vk/vk_jobs.cpp's RX_VK_PRECOMPILE_WORKERS without the game or a GPU (tests/win/vk_jobs_boot.py runs it once per setting).
//   vk_jobs_boot_test run:  64 jobs (15 ms each) before the presents, presents 1 to 5, 64 jobs after; prints how many distinct
//                           threads ran each batch and the log lines
//   vk_jobs_boot_test late: presents 1 to 5 before any job, then 64 jobs (the pool starts after the boot's present)
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>

#include "vk_jobs.cpp"

namespace agvk {
thread_local bool tl_unit = false;
thread_local const char* tl_unit_failed = nullptr;
void logf(const char* fmt, ...) {
    static std::mutex lmu;
    std::lock_guard lk(lmu);
    va_list ap;
    va_start(ap, fmt);
    printf("log: ");
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}
void ub_thread_off() {}
void draw_stats(int64_t* draws, int64_t* skipped, int64_t* dispatches, int64_t* pipes) {
    *draws = 100, *skipped = 7, *dispatches = 3, *pipes = 11;
}
void draw_stats2(int64_t* passes, int64_t* mesh, double* pipeline_ms) {
    *passes = 5, *mesh = 0, *pipeline_ms = 250;
}
void draw_stats3(int64_t* pending_skips, int64_t* waits, double* wait_ms) {
    *pending_skips = 0, *waits = 2, *wait_ms = 40;
}
}  // namespace agvk

static size_t batch(const char* name) {
    std::mutex m;
    std::set<std::thread::id> ids;
    for (int i = 0; i < 64; i++)
        agvk::jobs_push([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            std::lock_guard lk(m);
            ids.insert(std::this_thread::get_id());
        });
    while (agvk::jobs_pending() > 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::lock_guard lk(m);
    printf("%s: distinct=%zu\n", name, ids.size());
    fflush(stdout);
    return ids.size();
}

int main(int argc, char** argv) {
    const bool late = argc > 1 && !strcmp(argv[1], "late");
    printf("hardware=%u boot_workers=%u\n", std::thread::hardware_concurrency(), agvk::jobs_boot_workers());
    if (!late) batch("first");
    for (int64_t p = 1; p <= 5; p++) {
        printf("present %lld\n", (long long)p);
        fflush(stdout);
        agvk::jobs_presented(p);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));   // (the extra workers end when they next look for work)
    batch("second");
    printf("done\n");
    return 0;
}
