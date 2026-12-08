// Desk test: RX_VK_MIRROR_SKIP_MB's decision (mirror_skip.h). No renderer, no Vulkan, no GPU: compiled and run by
// tests/test_mirror_skip.py.
#include <cstdint>
#include <cstdio>

#include "mirror_skip.h"

static int fails;
#define CHECK(x)                                                       \
    do {                                                               \
        if (!(x)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);   \
            fails++;                                                   \
        }                                                              \
    } while (0)

int main() {
    using namespace agvk::mirrorskip;
    const uint64_t mib = 1ull << 20;

    // Off is the default: no limit set, anything else negative, skips nothing (RX_VK_MIRROR=1 as it is today).
    CHECK(limit_bytes(0) == 0);
    CHECK(limit_bytes(-1) == 0);
    CHECK(limit_bytes(-4096) == 0);
    CHECK(!skips(4 * 1024, 0));
    CHECK(!skips(1, 0));
    CHECK(!skips(4 * mib, limit_bytes(0)));

    // A limit in MB is that many MiB.
    CHECK(limit_bytes(1) == mib);
    CHECK(limit_bytes(8) == 8 * mib);
    CHECK(limit_bytes(4096) == 4096 * mib);

    // "Or less": a pool exactly at the limit is skipped, one byte over is mirrored.
    CHECK(skips(4 * mib, limit_bytes(4)));
    CHECK(skips(4 * mib - 1, limit_bytes(4)));
    CHECK(!skips(4 * mib + 1, limit_bytes(4)));

    // The sizes a pool really has: a 16 MB import is mirrored at 8, a 2 MB texture pool is skipped at 8 and at 4.
    CHECK(!skips(16 * mib, limit_bytes(8)));
    CHECK(skips(2 * mib, limit_bytes(8)));
    CHECK(skips(2 * mib, limit_bytes(4)));
    CHECK(!skips(32 * mib, limit_bytes(4)));

    // An empty pool is never "skipped": mirror_make refuses it before it asks.
    CHECK(!skips(0, limit_bytes(64)));
    CHECK(!skips(0, limit_bytes(1)));

    // The 1 GB rule is a separate refusal: the skip's limit can sit above it and changes nothing there.
    CHECK(skips(1024 * mib, limit_bytes(2048)));
    CHECK(!skips(1025 * mib, limit_bytes(1024)));

    if (fails) {
        std::printf("%d check(s) failed\n", fails);
        return 1;
    }
    std::printf("ok: mirror skip policy\n");
    return 0;
}
