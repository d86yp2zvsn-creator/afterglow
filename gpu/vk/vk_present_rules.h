// (afterglow) Which present mode a surface gets: the game paces itself at 240 Hz (HOS_VSYNC_HZ), so a window on a 60 Hz
// composited desktop presented IMMEDIATE tears and its HUD, in the same image, flickers. A surface that is not exclusive
// fullscreen gets a synced mode; RX_VK_PRESENT_WINDOWED_SYNC=0 keeps the request (and the old behaviour) for a window.
#pragma once

namespace agvk_present {

enum Mode : int { kMailbox = 0, kFifo = 1, kImmediate = 2 };

// requested: 0 auto (mailbox), 1 FIFO, 2 immediate. windowed: the surface is not exclusive fullscreen.
// exclusive_held: an exclusive-fullscreen surface is actually held. windows_driver: its mailbox-less fallback (immediate).
constexpr Mode select(int requested, bool windowed, bool exclusive_held, bool windowed_sync, bool has_mailbox,
                      bool has_immediate, bool windows_driver) {
    const bool synced = windowed && !exclusive_held && windowed_sync;
    if (requested == 2 && synced) requested = 0;   // (uncapped while windowed: mailbox, FIFO where the driver lacks it)
    if (requested == 1) return kFifo;
    if (requested == 2) return has_immediate ? kImmediate : kFifo;
    if (has_mailbox) return kMailbox;
    return windows_driver && !synced && has_immediate ? kImmediate : kFifo;   // (a window never falls back to immediate)
}

}  // namespace agvk_present
