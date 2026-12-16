// GPU profile (vk_gprof.h): a query pool of timestamps per recording slot and command buffer (the recording's, and its upload one).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "vk_gprof.h"

namespace agvk {
namespace {

constexpr int kSlots = 48;                // (vk_replay.cpp's kRecordings)
constexpr uint32_t kQ = 2048;             // timestamps a command buffer can take in a recording
VkQueryPool pool = VK_NULL_HANDLE;       // (pools[0], once made)
// (one pool per command buffer: Metal caps a counter sample buffer at 4096 queries, so one big pool read back zeros)
VkQueryPool pools[kSlots * 2];
int profiled_slots = kSlots;
struct Span {
    std::string label;
    uint32_t qb = 0, qe = 0;              // (its timestamps: a run of a pass shares them with its neighbours)
    int items = 1;
    uint64_t bytes = 0;
    bool nested = false;                  // (a program's run inside a pass: counted by itself, not in the command buffer's total)
    int queue = 0;                        // (the game's queue it came from: its place in game_queues)
    int pos = 0;                          // (RX_VK_GPU_PASSES: its place among the frame's spans, counted from the last present)
};
struct Stream {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint32_t base = 0;                    // (its first query)
    VkQueryPool qp = VK_NULL_HANDLE;
    std::vector<Span> spans;
    uint32_t nq = 0;                      // (timestamps taken)
    uint32_t dirty = kQ;                  // (queries that may hold a result: the next use resets them; all of them before the first)
    int outer = -1;                       // (the open span)
    int run = -1;                         // (the open program run of the open pass, RX_VK_PASS_TIMING=2)
    uint64_t run_key = 0;
};
struct Slot {
    Stream s[2];                          // (0: the recording's command buffer, 1: its upload command buffer)
    bool used = false, up_sent = false;
};
Slot slots[kSlots];
int cur = -1;
struct Agg {
    double ns = 0;
    int64_t n = 0, items = 0;
    uint64_t bytes = 0;
    double pos = 0;                       // (the sum of its spans' places in their frames)
};
std::unordered_map<std::string, Agg> totals[3];   // label -> what its spans took, per command buffer kind (2: the window present)
double active_ns[3], sum_ns[3];                   // (the command buffers' first timestamp to last, and what their spans took)
int64_t recs[3], dropped;
int acc_frames = 0;
constexpr int kGameQueues = 4;
uint64_t game_queues[kGameQueues];                // (the game's queues as they came; the last place takes any more)
int game_queue_now = 0;
std::map<std::string, Agg> by_queue[kGameQueues]; // (of the recordings' command buffers: kind of span -> what it took)
int frame_pos = 0;                                // (the spans begun since the last present)
// the window present (present_image: its own thread's ring of 3 frames; the report reads its totals under win_mu)
constexpr int kWin = 4;
VkQueryPool win_pool = VK_NULL_HANDLE;
bool win_open[kWin], win_pending[kWin];
std::string win_label[kWin];
std::mutex win_mu;

Stream* find(VkCommandBuffer cmd) {
    if (!pool || cur < 0 || !cmd) return nullptr;
    for (Stream& s : slots[cur].s)
        if (s.cmd == cmd) return &s;
    return nullptr;
}
uint32_t stamp(Stream& st, VkCommandBuffer cmd) {
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, st.qp, st.base + st.nq);
    return st.nq++;
}

} // namespace

bool gprof_on() {
    static const bool on = [] {
        const char* a = getenv("RX_VK_PASS_TIMING");
        const char* b = getenv("RX_VK_GPU_PROFILE");
        return (a && atoi(a) != 0) || (b && atoi(b) != 0) || gprof_every_s() > 0;
    }();
    return on;
}
double gprof_every_s() {
    static const double s = [] {
        const char* e = getenv("RX_VK_GPU_PASSES");
        const double v = e ? atof(e) : 0;
        return v > 0 ? v : 0.0;
    }();
    return s;
}
static int level() {
    static const int v = [] {
        const char* a = getenv("RX_VK_PASS_TIMING");
        return a ? atoi(a) : 1;
    }();
    return v;
}

void gprof_begin_recording(int slot, VkCommandBuffer cmd, VkCommandBuffer upload) {
    if (!gprof_on() || slot < 0 || slot >= kSlots) return;
    if (!pool) {
        static bool gave_up;
        if (gave_up) return;
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = kQ;
        // (MoltenVK has ~30 counter buffers; pools past them read 0. RX_VK_PROF_SLOTS=<n>, 14 there: the rest go unprofiled)
        int want = kSlots;
        if (dev.portability) want = 14;
        if (const char* e = getenv("RX_VK_PROF_SLOTS")) want = std::max(1, std::min(kSlots, atoi(e)));
        for (int i = 0; i < want * 2; i++)
            if (vkCreateQueryPool(dev.device, &qi, nullptr, &pools[i]) != VK_SUCCESS) {
                while (i--) vkDestroyQueryPool(dev.device, pools[i], nullptr), pools[i] = VK_NULL_HANDLE;
                gave_up = true;
                logf("vk: GPU pass timing off: a timestamp query pool could not be made");
                return;
            }
        profiled_slots = want;
        pool = pools[0];
        if (want < kSlots) logf("vk: GPU timing on %d of %d recording slots (Metal's counter buffers)", want, kSlots);
        if (gprof_every_s() > 0)
            logf("vk: GPU passes on (RX_VK_GPU_PASSES=%g, RX_VK_PASS_TIMING level %d): every %g s the spans of GPU work are logged "
                 "as 'vk: GPU passes:' lines; the replay records serially while it is on", gprof_every_s(), level(), gprof_every_s());
        else
            logf("vk: GPU pass timing on (RX_VK_PASS_TIMING=%d): every 600 presents the spans of GPU work are logged", level());
    }
    if (slot >= profiled_slots) { cur = -1; return; }
    cur = slot;
    Slot& s = slots[slot];
    s.used = true, s.up_sent = false;
    for (int k = 0; k < 2; k++) {
        Stream& st = s.s[k];
        st.cmd = k ? upload : cmd;
        st.base = 0;
        st.qp = pools[slot * 2 + k];
        st.spans.clear();
        st.outer = st.run = -1;
        if (st.dirty) vkCmdResetQueryPool(st.cmd, st.qp, st.base, st.dirty);   // (an upload command buffer that is not sent resets nothing: its dirty stands)
        st.nq = 0;
    }
}

void gprof_submitted(int slot, bool upload_sent) {
    if (!pool || slot < 0 || slot >= kSlots) return;
    slots[slot].up_sent = upload_sent;
}

bool gprof_begin(VkCommandBuffer cmd) {
    Stream* st = find(cmd);
    if (!st || st->outer >= 0 || st->nq + 4 > kQ) {
        if (st && st->outer < 0) dropped++;
        return false;
    }
    Span sp;
    sp.qb = stamp(*st, cmd);
    sp.queue = game_queue_now;
    sp.pos = frame_pos++;
    st->spans.push_back(std::move(sp));
    st->outer = (int)st->spans.size() - 1;
    return true;
}

void gprof_end(VkCommandBuffer cmd, const std::string& label, int items, uint64_t bytes) {
    Stream* st = find(cmd);
    if (!st || st->outer < 0) return;
    const uint32_t q = stamp(*st, cmd);
    if (st->run >= 0) st->spans[st->run].qe = q, st->run = -1;   // (the pass's last run ends with it)
    Span& sp = st->spans[st->outer];
    sp.qe = q, sp.label = label, sp.items = items, sp.bytes = bytes;
    st->outer = -1;
}

void gprof_run(VkCommandBuffer cmd, uint64_t key) {
    if (level() < 2) return;
    Stream* st = find(cmd);
    if (!st || st->outer < 0) return;
    if (st->run >= 0 && st->run_key == key) {
        st->spans[st->run].items++;
        return;
    }
    if (st->nq + 3 > kQ) return;
    const uint32_t q = stamp(*st, cmd);
    if (st->run >= 0) st->spans[st->run].qe = q;
    Span sp;
    char l[32];
    snprintf(l, sizeof l, "prog %016llx", (unsigned long long)key);
    sp.label = l, sp.qb = q, sp.nested = true;
    st->spans.push_back(std::move(sp));
    st->run = (int)st->spans.size() - 1, st->run_key = key;
}

void gprof_queue(uint64_t queue) {
    if (!gprof_on() || !queue) return;
    int i = 0;
    while (i < kGameQueues - 1 && game_queues[i] && game_queues[i] != queue) i++;
    if (!game_queues[i]) game_queues[i] = queue;
    game_queue_now = i;
}

void gprof_collect(int slot) {
    if (!pool || slot < 0 || slot >= kSlots) return;
    Slot& s = slots[slot];
    if (!s.used) return;
    s.used = false;
    const double period = dev.props.limits.timestampPeriod;
    for (int k = 0; k < 2; k++) {
        Stream& st = s.s[k];
        if (k == 0 || s.up_sent) st.dirty = st.nq;   // (the next use resets what this one wrote)
        if (st.spans.empty() || st.nq == 0 || (k && !s.up_sent)) {
            st.spans.clear();
            continue;
        }
        std::vector<uint64_t> t(st.nq);
        // (no WAIT flag: the slot's work is done, its value waited for by the ring itself before the slot is used again)
        if (vkGetQueryPoolResults(dev.device, st.qp, st.base, st.nq, t.size() * 8, t.data(), 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
            st.spans.clear();
            continue;
        }
        uint64_t first = UINT64_MAX, last = 0;
        double sum = 0;
        for (const Span& sp : st.spans) {
            if (sp.label.empty() || sp.qb >= st.nq || sp.qe >= st.nq || t[sp.qe] <= t[sp.qb]) continue;
            const double ns = (double)(t[sp.qe] - t[sp.qb]) * period;
            Agg& a = totals[k][sp.label];
            a.ns += ns, a.n++, a.items += sp.items, a.bytes += sp.bytes, a.pos += sp.pos;
            if (sp.nested) continue;
            if (k == 0) {
                Agg& q = by_queue[sp.queue][sp.label.substr(0, sp.label.find(' '))];
                q.ns += ns, q.n++, q.items += sp.items;
            }
            sum += ns;
            first = std::min(first, t[sp.qb]), last = std::max(last, t[sp.qe]);
        }
        if (last > first) {
            active_ns[k] += (double)(last - first) * period;
            sum_ns[k] += sum;
            recs[k]++;
        }
        st.spans.clear();
    }
}

void gprof_window_begin(int slot, VkCommandBuffer cmd) {
    if (!gprof_on() || slot < 0 || slot >= kWin || !cmd) return;
    if (!win_pool) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = kWin * 2;
        if (vkCreateQueryPool(dev.device, &qi, nullptr, &win_pool) != VK_SUCCESS) win_pool = VK_NULL_HANDLE;
        if (!win_pool) return;
    }
    vkCmdResetQueryPool(cmd, win_pool, (uint32_t)slot * 2, 2);
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, win_pool, (uint32_t)slot * 2);
    win_open[slot] = true, win_pending[slot] = false;
}
void gprof_window_end(int slot, VkCommandBuffer cmd, const char* label) {
    if (!win_pool || slot < 0 || slot >= kWin || !win_open[slot]) return;
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, win_pool, (uint32_t)slot * 2 + 1);
    win_open[slot] = false, win_pending[slot] = true;
    win_label[slot] = label;
}
void gprof_window_collect(int slot) {
    if (!win_pool || slot < 0 || slot >= kWin || !win_pending[slot]) return;
    win_pending[slot] = false;
    uint64_t t[2] = {0, 0};
    // (no WAIT flag: the caller waited for the frame's fence; a pair not written yet is left out)
    if (vkGetQueryPoolResults(dev.device, win_pool, (uint32_t)slot * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    if (t[1] <= t[0]) return;
    const double ns = (double)(t[1] - t[0]) * dev.props.limits.timestampPeriod;
    std::lock_guard lk(win_mu);
    Agg& a = totals[2][win_label[slot]];
    a.ns += ns, a.n++, a.items++;   // (its place: after the frame's spans; the report says "end")
    active_ns[2] += ns, sum_ns[2] += ns, recs[2]++;
}

const char* gprof_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_UNDEFINED: return "none";
    case VK_FORMAT_R8_UNORM: return "r8";
    case VK_FORMAT_R8_SNORM: return "r8sn";
    case VK_FORMAT_R8_UINT: return "r8ui";
    case VK_FORMAT_R8G8_UNORM: return "rg8";
    case VK_FORMAT_R8G8_SNORM: return "rg8sn";
    case VK_FORMAT_R8G8_UINT: return "rg8ui";
    case VK_FORMAT_R8G8B8A8_UNORM: return "rgba8";
    case VK_FORMAT_R8G8B8A8_SNORM: return "rgba8sn";
    case VK_FORMAT_R8G8B8A8_SRGB: return "rgba8srgb";
    case VK_FORMAT_R8G8B8A8_UINT: return "rgba8ui";
    case VK_FORMAT_B8G8R8A8_UNORM: return "bgra8";
    case VK_FORMAT_B8G8R8A8_SRGB: return "bgra8srgb";
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "rgb10a2";
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "bgr10a2";
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: return "rgb10a2ui";
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "r11g11b10f";
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: return "rgb9e5";
    case VK_FORMAT_R5G6B5_UNORM_PACK16: return "r5g6b5";
    case VK_FORMAT_R16_UNORM: return "r16";
    case VK_FORMAT_R16_SFLOAT: return "r16f";
    case VK_FORMAT_R16_UINT: return "r16ui";
    case VK_FORMAT_R16G16_UNORM: return "rg16";
    case VK_FORMAT_R16G16_SNORM: return "rg16sn";
    case VK_FORMAT_R16G16_SFLOAT: return "rg16f";
    case VK_FORMAT_R16G16_UINT: return "rg16ui";
    case VK_FORMAT_R16G16B16A16_UNORM: return "rgba16";
    case VK_FORMAT_R16G16B16A16_SNORM: return "rgba16sn";
    case VK_FORMAT_R16G16B16A16_SFLOAT: return "rgba16f";
    case VK_FORMAT_R16G16B16A16_UINT: return "rgba16ui";
    case VK_FORMAT_R32_SFLOAT: return "r32f";
    case VK_FORMAT_R32_UINT: return "r32ui";
    case VK_FORMAT_R32_SINT: return "r32i";
    case VK_FORMAT_R32G32_SFLOAT: return "rg32f";
    case VK_FORMAT_R32G32_UINT: return "rg32ui";
    case VK_FORMAT_R32G32B32A32_SFLOAT: return "rgba32f";
    case VK_FORMAT_R32G32B32A32_UINT: return "rgba32ui";
    case VK_FORMAT_D16_UNORM: return "d16";
    case VK_FORMAT_X8_D24_UNORM_PACK32: return "d24x8";
    case VK_FORMAT_D32_SFLOAT: return "d32";
    case VK_FORMAT_S8_UINT: return "s8";
    case VK_FORMAT_D24_UNORM_S8_UINT: return "d24s8";
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "d32s8";
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return "bc1";
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return "bc1srgb";
    case VK_FORMAT_BC3_UNORM_BLOCK: return "bc3";
    case VK_FORMAT_BC3_SRGB_BLOCK: return "bc3srgb";
    case VK_FORMAT_BC4_UNORM_BLOCK: return "bc4";
    case VK_FORMAT_BC5_UNORM_BLOCK: return "bc5";
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: return "bc6h";
    case VK_FORMAT_BC7_UNORM_BLOCK: return "bc7";
    case VK_FORMAT_BC7_SRGB_BLOCK: return "bc7srgb";
    default: break;
    }
    static thread_local char b[4][16];
    static thread_local int i;
    char* s = b[i++ & 3];
    snprintf(s, sizeof b[0], "f%d", (int)f);
    return s;
}

namespace {

/// RX_VK_GPU_PASSES: the report of the interval (frames presents over secs seconds); then the totals start again
void report_passes(double secs, int frames) {
    const double f = std::max(frames, 1), mb = 1048576.0;
    // (the window present's totals taken out under its lock: the present thread goes on while this logs; the other two kinds
    // are the replay thread's, this one)
    std::unordered_map<std::string, Agg> win_totals;
    double act[3] = {active_ns[0], active_ns[1], 0}, sum[3] = {sum_ns[0], sum_ns[1], 0};
    {
        std::lock_guard lk(win_mu);
        win_totals.swap(totals[2]);
        act[2] = active_ns[2], sum[2] = sum_ns[2];
        active_ns[2] = sum_ns[2] = 0, recs[2] = 0;
    }
    const std::unordered_map<std::string, Agg>* tot[3] = {&totals[0], &totals[1], &win_totals};
    const double frame_ns = act[0] + act[1] + act[2];
    logf("vk: GPU passes: over %.1f s, %d presents: a frame %.2f ms timed (m %.2f in %.1f command buffers, u %.2f in %.1f, w %.2f), "
         "%.2f ms of it in named spans; spans add up to more than an untimed frame (each timestamp waits for the work before it)",
         secs, frames, frame_ns / f / 1e6, act[0] / f / 1e6, recs[0] / f, act[1] / f / 1e6, recs[1] / f, act[2] / f / 1e6,
         (sum[0] + sum[1] + sum[2]) / f / 1e6);
    struct Row {
        std::string name;
        int k;
        Agg a;
    };
    std::vector<Row> rows, cats, progs;
    std::map<std::string, Agg> by_cat[3];
    for (int k = 0; k < 3; k++)
        for (const auto& [label, a] : *tot[k]) {
            if (label.compare(0, 5, "prog ") == 0) {
                progs.push_back({label, k, a});
                continue;
            }
            rows.push_back({label, k, a});
            Agg& c = by_cat[k][label.substr(0, label.find(' '))];
            c.ns += a.ns, c.n += a.n, c.items += a.items, c.bytes += a.bytes;
        }
    for (int k = 0; k < 3; k++)
        for (const auto& [name, a] : by_cat[k]) cats.push_back({name, k, a});
    const auto by_ns = [](const Row& a, const Row& b) { return a.a.ns > b.a.ns; };
    std::sort(cats.begin(), cats.end(), by_ns);
    std::sort(rows.begin(), rows.end(), by_ns);
    std::sort(progs.begin(), progs.end(), by_ns);
    static const char kc[3] = {'m', 'u', 'w'};
    const double whole = std::max(frame_ns, 1.0);
    for (const Row& c : cats)
        logf("vk: GPU passes: kind %c %s %.3f ms %.1f%% %.1f spans %.1f items %.2f MB", kc[c.k], c.name.c_str(), c.a.ns / f / 1e6,
             100.0 * c.a.ns / whole, c.a.n / f, c.a.items / f, c.a.bytes / f / mb);
    for (size_t i = 0; i < rows.size() && i < 40; i++) {
        const Row& r = rows[i];
        char at[16];
        if (r.k == 2) snprintf(at, sizeof at, "end");
        else snprintf(at, sizeof at, "%.0f", r.a.pos / std::max<int64_t>(r.a.n, 1));
        logf("vk: GPU passes: #%zu %c %.3f ms %.1f%% x%.2f @%s %.1f us %.1f items %.2f MB | %s", i + 1, kc[r.k], r.a.ns / f / 1e6,
             100.0 * r.a.ns / whole, r.a.n / f, at, r.a.ns / std::max<int64_t>(r.a.n, 1) / 1e3, r.a.items / f, r.a.bytes / f / mb,
             r.name.c_str());
    }
    if (rows.size() > 40) {
        double ns = 0;
        for (size_t i = 40; i < rows.size(); i++) ns += rows[i].a.ns;
        logf("vk: GPU passes: the other %zu labels %.3f ms %.1f%%", rows.size() - 40, ns / f / 1e6, 100.0 * ns / whole);
    }
    for (size_t i = 0; i < progs.size() && i < 20; i++) {
        const Row& r = progs[i];
        logf("vk: GPU passes: prog %.3f ms %.1f runs %.1f draws %s", r.a.ns / f / 1e6, r.a.n / f, r.a.items / f, r.name.c_str());
    }
    if (dropped) logf("vk: GPU passes: %lld spans not timed (a command buffer's timestamps ran out)", (long long)dropped);
    logf("vk: GPU passes: end");
    for (int k = 0; k < 2; k++) totals[k].clear(), active_ns[k] = sum_ns[k] = 0, recs[k] = 0;
    dropped = 0;
}

} // namespace

void gprof_present() {
    if (!gprof_on()) return;
    frame_pos = 0;
    const double every = gprof_every_s();
    if (every <= 0 || !pool) return;
    using clk = std::chrono::steady_clock;
    static clk::time_point since = clk::now();
    acc_frames++;
    const double secs = std::chrono::duration<double>(clk::now() - since).count();
    if (secs < every) return;
    report_passes(secs, acc_frames);
    acc_frames = 0, since = clk::now();
}

void gprof_report(int frames) {
    if (!pool || gprof_every_s() > 0) return;
    acc_frames += frames;
    if (acc_frames < 600) return;
    const double f = acc_frames, mb = 1048576.0;
    logf("vk: GPU pass timing, %d presents, per frame (each timestamp waits for the GPU to finish what came before it: spans add up to "
         "more than an unprofiled frame; read the shares):", acc_frames);
    logf("vk:   %.2f ms a frame in all (recordings' command buffers + upload command buffers; the present's blit to the window: %.2f ms; "
         "the 'GPU time' line of an unprofiled run counts the first kind only)", (active_ns[0] + active_ns[1]) / f / 1e6,
         active_ns[2] / f / 1e6);
    logf("vk:   recordings' command buffers: %.2f ms from the first timestamp to the last in %.1f a frame (%.2f ms in spans, %.2f ms "
         "between them: glue the spans do not name)", active_ns[0] / f / 1e6, recs[0] / f, sum_ns[0] / f / 1e6,
         (active_ns[0] - sum_ns[0]) / f / 1e6);
    logf("vk:   upload command buffers: %.2f ms in %.1f a frame (%.2f ms in spans, %.2f ms between them: texture uploads and "
         "decodes, the page table, glue)", active_ns[1] / f / 1e6, recs[1] / f, sum_ns[1] / f / 1e6,
         (active_ns[1] - sum_ns[1]) / f / 1e6);
    if (dropped) logf("vk:   %lld spans not timed (a command buffer's timestamps ran out)", (long long)dropped);
    struct Row {
        std::string name;
        int k;
        Agg a;
    };
    std::vector<Row> rows, cats, progs;
    std::map<std::string, Agg> by_cat[2];
    for (int k = 0; k < 2; k++)
        for (const auto& [label, a] : totals[k]) {
            if (label.compare(0, 5, "prog ") == 0) {
                progs.push_back({label, k, a});
                continue;
            }
            rows.push_back({label, k, a});
            Agg& c = by_cat[k][label.substr(0, label.find(' '))];
            c.ns += a.ns, c.n += a.n, c.items += a.items, c.bytes += a.bytes;
        }
    for (int k = 0; k < 2; k++)
        for (const auto& [name, a] : by_cat[k]) cats.push_back({name, k, a});
    const auto by_ns = [](const Row& a, const Row& b) { return a.a.ns > b.a.ns; };
    std::sort(cats.begin(), cats.end(), by_ns);
    std::sort(rows.begin(), rows.end(), by_ns);
    std::sort(progs.begin(), progs.end(), by_ns);
    logf("vk:   by kind (cb: m = recordings' command buffers, u = upload ones; items: draws of a pass, copies of a copy batch):");
    for (const Row& c : cats)
        logf("vk:     %c %-9s %7.3f ms %5.1f%%  %7.1f spans  %8.1f items  %7.2f MB  %7.1f us a span", c.k ? 'u' : 'm', c.name.c_str(),
             c.a.ns / f / 1e6, 100.0 * c.a.ns / std::max(active_ns[c.k], 1.0), c.a.n / f, c.a.items / f, c.a.bytes / f / mb,
             c.a.ns / std::max<int64_t>(c.a.n, 1) / 1e3);
    for (int i = 0; i < kGameQueues; i++) {
        if (by_queue[i].empty()) continue;
        double ns = 0;
        std::string line;
        for (const auto& [name, a] : by_queue[i]) {
            char part[96];
            snprintf(part, sizeof part, "%s %s %.3f ms / %.1f spans / %.1f items", line.empty() ? "" : ",", name.c_str(), a.ns / f / 1e6,
                     a.n / f, a.items / f);
            line += part, ns += a.ns;
        }
        logf("vk:   the game's queue %d (%#llx): %.3f ms:%s", i, (unsigned long long)game_queues[i], ns / f / 1e6, line.c_str());
        by_queue[i].clear();
    }
    // (RX_VK_PASS_TIMING_TOP=<n>: the n first spans, not 25, after a table of the passes by what they draw into: a pass's label
    // names its programs, so the many small ones are each too little for the list; 25 left 3 to 4 of 11.5 ms unnamed)
    static const size_t top = getenv("RX_VK_PASS_TIMING_TOP") ? (size_t)std::max(1, atoi(getenv("RX_VK_PASS_TIMING_TOP"))) : 0;
    if (top) {
        std::map<std::string, Agg> by_shape;
        for (const Row& r : rows)
            if (!r.k && r.name.compare(0, 5, "pass ") == 0) {
                Agg& c = by_shape[r.name.substr(5, r.name.find(", ") - 5)];
                c.ns += r.a.ns, c.n += r.a.n, c.items += r.a.items;
            }
        std::vector<std::pair<std::string, Agg>> shapes(by_shape.begin(), by_shape.end());
        std::sort(shapes.begin(), shapes.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
        logf("vk:   passes by target (ms a frame, passes a frame, us a pass, draws a frame), %zu targets:", shapes.size());
        for (const auto& [name, a] : shapes)
            logf("vk:   target %7.3f ms  %6.1f x  %7.1f us  %8.1f draws  %s", a.ns / f / 1e6, a.n / f,
                 a.ns / std::max<int64_t>(a.n, 1) / 1e3, a.items / f, name.c_str());
    }
    const size_t list = top ? top : 25;
    logf("vk:   the %zu spans that took the most (ms a frame, spans a frame, us a span, items a frame, MB a frame):", list);
    for (size_t i = 0; i < rows.size() && i < list; i++) {
        const Row& r = rows[i];
        logf("vk:   %c %7.3f ms  %6.1f x  %7.1f us  %8.1f items  %6.2f MB  %s", r.k ? 'u' : 'm', r.a.ns / f / 1e6, r.a.n / f,
             r.a.ns / std::max<int64_t>(r.a.n, 1) / 1e3, r.a.items / f, r.a.bytes / f / mb, r.name.c_str());
    }
    if (!progs.empty()) {
        logf("vk:   the 20 programs whose runs of draws took the most (RX_VK_PASS_TIMING=2: a timestamp at each change of program):");
        for (size_t i = 0; i < progs.size() && i < 20; i++) {
            const Row& r = progs[i];
            logf("vk:   %7.3f ms  %6.1f runs  %7.1f us a run  %8.1f draws  %6.2f us a draw  %s", r.a.ns / f / 1e6, r.a.n / f,
                 r.a.ns / std::max<int64_t>(r.a.n, 1) / 1e3, r.a.items / f, r.a.ns / std::max<int64_t>(r.a.items, 1) / 1e3,
                 r.name.c_str());
        }
    }
    {
        std::lock_guard lk(win_mu);
        for (auto& t : totals) t.clear();
        for (int k = 0; k < 3; k++) active_ns[k] = sum_ns[k] = 0, recs[k] = 0;
    }
    dropped = 0;
    acc_frames = 0;
}

} // namespace agvk
