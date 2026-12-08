// Desk test: the windowed present rule (vk_present_rules.h). No renderer, no Vulkan, no GPU: compiled and run by
// tests/test_present_rules.py.
#include <cstdio>

#include "vk_present_rules.h"

static int fails;
#define CHECK(x)                                                       \
    do {                                                               \
        if (!(x)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);   \
            fails++;                                                   \
        }                                                              \
    } while (0)

int main() {
    using namespace agvk_present;

    // Exclusive fullscreen: the request stands, exactly as before.
    CHECK(select(0, false, true, true, true, true, true) == kMailbox);
    CHECK(select(0, false, true, true, false, true, true) == kImmediate);   // (AMD: no mailbox)
    CHECK(select(0, false, true, true, false, true, false) == kFifo);       // (no Windows fallback elsewhere)
    CHECK(select(0, false, true, true, false, false, true) == kFifo);
    CHECK(select(1, false, true, true, true, true, true) == kFifo);
    CHECK(select(2, false, true, true, false, true, true) == kImmediate);
    CHECK(select(2, false, true, true, false, false, true) == kFifo);

    // A window: auto is mailbox, FIFO where the driver lacks it, never immediate.
    CHECK(select(0, true, false, true, true, true, true) == kMailbox);
    CHECK(select(0, true, false, true, false, true, true) == kFifo);
    CHECK(select(0, true, false, true, false, true, false) == kFifo);
    CHECK(select(0, true, false, true, false, false, true) == kFifo);
    CHECK(select(1, true, false, true, true, true, true) == kFifo);
    // Uncapped while windowed is held to a synced mode (the HUD's flicker), unless immediate is unavailable.
    CHECK(select(2, true, false, true, true, true, true) == kMailbox);
    CHECK(select(2, true, false, true, false, true, true) == kFifo);
    CHECK(select(2, true, false, true, false, false, true) == kFifo);

    // RX_VK_PRESENT_WINDOWED_SYNC=0: a window keeps the request, and the old Windows fallback.
    CHECK(select(0, true, false, false, true, true, true) == kMailbox);
    CHECK(select(0, true, false, false, false, true, true) == kImmediate);
    CHECK(select(2, true, false, false, false, true, true) == kImmediate);
    CHECK(select(2, true, false, false, false, false, true) == kFifo);
    CHECK(select(1, true, false, false, true, true, true) == kFifo);

    // Exclusive held (whatever the window flag says): as fullscreen, the request stands.
    CHECK(select(2, true, true, true, false, true, true) == kImmediate);
    CHECK(select(0, true, true, true, false, true, true) == kImmediate);

    // The truth table's guarantees, over every combination.
    for (int requested = 0; requested <= 2; requested++)
        for (int windowed = 0; windowed <= 1; windowed++)
            for (int exclusive = 0; exclusive <= 1; exclusive++)
                for (int sync = 0; sync <= 1; sync++)
                    for (int mailbox = 0; mailbox <= 1; mailbox++)
                        for (int immediate = 0; immediate <= 1; immediate++)
                            for (int windows = 0; windows <= 1; windows++) {
                                const Mode m = select(requested, windowed, exclusive, sync, mailbox, immediate, windows);
                                if (!immediate) CHECK(m != kImmediate);
                                if (requested == 1) CHECK(m == kFifo);
                                // (the fix: a composited window with sync on is never given immediate)
                                if (windowed && !exclusive && sync) CHECK(m != kImmediate);
                                if (m == kMailbox) CHECK(mailbox);
                            }

    if (fails) {
        std::printf("%d check(s) failed\n", fails);
        return 1;
    }
    std::printf("ok: present rules\n");
    return 0;
}
