"""--prepare-shaders: the command line, the guard around the driver's compiler, and what a draw may link.

    python -m unittest tests.test_prepare_shaders

The pieces are cut out of host/hos_main.c and gpu/vk/vk_draw.cpp and compiled into desk programs with stand-ins for the
rest: no renderer, no Vulkan, no game. A compiler on PATH (clang++ or g++, or $CXX); those tests are skipped without one.
"""
import os
import re
import subprocess
import tempfile
import unittest

from tests.test_shader_archive import REPO, VK, compiler


def read(*path):
    with open(os.path.join(REPO, *path), encoding="utf-8") as f:
        return f.read()


def cut(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i) + len(end)]


HOST, DRAW, SHADER, MAIN = (read(*p) for p in (("host", "hos_main.c"), ("gpu", "vk", "vk_draw.cpp"), ("gpu", "vk", "vk_shader.cpp"),
                                               ("gpu", "vk", "vk_main.cpp")))


class Desk(unittest.TestCase):
    def program(self, source, env=None):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        src, exe = os.path.join(d.name, "t.cpp"), os.path.join(d.name, "t.exe")
        with open(src, "w", encoding="utf-8") as f:
            f.write(source)
        cmd = [cxx, "-std=c++20", "-w", src, "-o", exe]
        if os.path.basename(cxx).lower().startswith("g++"):
            cmd[1:1] = ["-static-libgcc", "-static-libstdc++"]
        if os.name != "nt":
            cmd.append("-pthread")
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, "compile failed:\n" + r.stderr)
        env = dict(os.environ, **(env or {}), PATH=os.path.dirname(cxx) + os.pathsep + os.environ.get("PATH", ""))

        def run(*args):
            r = subprocess.run([exe, *args], capture_output=True, text=True, timeout=30, env=env, cwd=d.name)
            self.assertEqual(r.returncode, 0, r.stderr)
            return r.stdout.splitlines()
        return run


class CommandLine(Desk):
    def test_the_flags_stand_in_any_order(self):
        loop = cut(HOST, "    const char *image = NULL;\n    int prepare = 0;", "if (prepare) return prepare_shaders();")
        run = self.program("""#include <cstdio>
#include <cstring>
const char *hos_romfs_dir, *hos_user_dir; int hos_trace;
static int prepare_shaders() { std::printf("prepare %s\\n", hos_romfs_dir ? hos_romfs_dir : "-"); return 0; }
int main(int argc, char **argv) {
""" + loop + """
    std::printf("play %s %s\\n", image ? image : "-", hos_romfs_dir ? hos_romfs_dir : "-");
}
""")
        for args in (["--prepare-shaders", "--romfs", "R"], ["--romfs", "R", "--prepare-shaders"],
                     ["image.bin", "--romfs", "R", "--user", "U", "--console", "--prepare-shaders"],
                     ["--prepare-shaders", "image.bin", "--user", "U", "--romfs", "R"]):
            self.assertEqual(run(*args), ["prepare R"], args)
        self.assertEqual(run("--prepare-shaders"), ["prepare -"])
        self.assertEqual(run("image.bin", "--romfs", "R"), ["play image.bin R"])

    def test_the_three_stages_are_told(self):
        for line in ("@@stage scan Scanning game shaders", ):
            self.assertIn(line, MAIN)
        self.assertRegex(MAIN, r'stage\("translate", "Translating shaders"\);\s+const Prepared prepared = prepare_run\(')
        self.assertRegex(MAIN, r'stage\("warm", "Warming GPU pipelines"\);')


class Outcome(Desk):
    """vk_main.cpp's part of a preparation and of a start, with each step's result given"""

    def setUp(self):
        prepare = cut(MAIN, "    if (prepare_only()) {\n", "        remove(skipped_path().c_str());\n        return true;\n    }\n")
        play = cut(MAIN, "        const bool update = prepare_is_update();", "        precompile_run(progress);\n")
        self.run_it = self.program("""#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
enum class Prepared { Made, Already, Failed };
constexpr int kWarmFailed = -2;
using Progress = void (*)(size_t, size_t);
struct { bool driver_cache_off = false; } dev;
std::string how;   // what goes wrong, or is so
bool is(const char* w) { return how.find(w) != std::string::npos; }
bool prepare_refused = false, pcache_write_failed = false;
void logf(const char*, ...) {}
void binary_store_clear_large() {}
bool prepare_only() { return !is("play"); }
bool prepare_seed(std::string* why) { return is("noseed") ? (*why = "no archives", false) : true; }
std::string seed_path() { return ""; }
std::string skipped_path() { return "skipped"; }
uint64_t seed_file_stamp(const std::string&) { return 7; }
Prepared prepare_run(Progress, bool) { std::printf("translate\\n"); return is("tfail") ? Prepared::Failed : is("already") ? Prepared::Already : Prepared::Made; }
bool prepared_mark(uint64_t, int n, bool whole) { std::printf("mark %d %s\\n", n, whole ? "whole" : "partial"); return !(whole && is("markfail")); }
bool gpl_usable() { return !is("nogpl"); }
int warm_run(Progress) { return is("wfail") ? kWarmFailed : is("wnone") ? 0 : is("woff") ? -1 : 9; }
void predict_run(Progress p) { std::printf("predict %d\\n", p != nullptr); }
void precompile_run(Progress p) { std::printf("precompile %d\\n", p != nullptr); }
void pipeline_cache_save(bool) { pcache_write_failed = is("pfail"); }
bool prepare_is_update() { return false; }
void state_list_run() {}
bool started_up() {
""" + prepare + """
    const Progress progress = [](size_t, size_t) {};
""" + play + """
    return true;
}
int main(int argc, char** argv) {
    how = argv[1], dev.driver_cache_off = is("cacheoff");
    const bool up = started_up();
    std::printf("start %d\\n", up ? prepare_refused ? 2 : 1 : 0);
}
""")

    def told(self, how):
        return [x for x in self.run_it(how) if not x.startswith(("@@stage", "@@progress"))]

    def test_a_whole_run_is_marked_whole(self):
        self.assertEqual(self.told("ok"), ["mark 0 partial", "translate", "mark 1 partial", "predict 1", "precompile 1", "mark 9 whole", "start 1"])
        self.assertEqual(self.told("already"), ["mark 0 partial", "translate", "mark 1 partial", "precompile 1", "mark 9 whole", "start 1"])
        self.assertEqual(self.told("wnone")[-2:], ["mark 0 whole", "start 1"], "a GPU that does without")
        self.assertEqual(self.told("woff")[-2:], ["mark -1 whole", "start 1"])
        self.assertEqual(self.told("nogpl"), ["mark 0 partial", "translate", "predict 1", "precompile 1", "mark 9 whole", "start 1"])

    def test_nothing_is_predicted_for_a_cache_that_is_off(self):
        self.assertEqual(self.told("cacheoff"), ["mark 0 partial", "translate", "mark 1 partial", "precompile 1", "mark 9 whole", "start 1"])

    def test_a_failure_is_never_ready(self):
        for how, want_marks in (
            ("tfail", ["mark 0 partial"]),
            ("wfail", ["mark 0 partial", "mark 1 partial", "mark 0 partial"]),
            ("pfail", ["mark 0 partial", "mark 1 partial"]),
        ):
            out = self.told(how)
            self.assertEqual([x for x in out if x.startswith("mark")], want_marks, how)
            self.assertTrue(out[-2].startswith("@@error "), out)
            self.assertEqual(out[-1], "start 2", how)
        self.assertEqual(self.told("noseed"), ["@@error no archives", "start 2"])
        self.assertEqual(self.told("markfail")[-1], "start 2")
        self.assertIn("if (r == 2) return 2;", HOST)
        self.assertIn("return r ? r->start(NULL) : 0;", read("host", "rx_backend.c"))

    def test_play_does_not_wait_for_what_a_cancelled_run_left(self):
        self.assertEqual(self.told("play"), ["precompile 1", "start 1"])
        os.environ["RX_VK_PREPARE_AT_START"] = "1"
        self.addCleanup(os.environ.pop, "RX_VK_PREPARE_AT_START")
        # (the program's environment was taken before)
        self.setUp()
        self.assertEqual(self.told("play"), ["translate", "predict 1", "precompile 1", "start 1"])

    def test_what_is_written_is_checked(self):
        put = cut(SHADER, "bool stage_store_put(", "\n}\n")
        self.assertIn("!= o.size()) return stage_store.failed = true, false;", put)
        self.assertIn("bool ok = !stage_store.failed && !ferror(f) &&", cut(SHADER, "bool stage_store_end() {", "\n}\n"))
        run = cut(DRAW, "Prepared prepare_run(", "\n}\n")
        self.assertIn("if (!stage_store_end() || program_cache_failed()) return seed_close(), Prepared::Failed;", run)
        self.assertIn("if (f && fclose(f) == 0 && wrote) return Prepared::Made;", run)


class Warm(Desk):
    """warm_run with a driver and a store that do as they are told"""

    def setUp(self):
        self.run_it = self.program("""#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
constexpr int kWarmFailed = -2, THREAD_PRIORITY_BELOW_NORMAL = 0;
using VkPipeline = int*;
#define VK_NULL_HANDLE nullptr
enum VkPrimitiveTopology { List };
struct NvnState { int nvattr = 0; };
struct Program {};
struct Targets {};
struct SeedLibrary { uint64_t id; };
struct { bool pipeline_binary = true; int device = 0; } dev;
thread_local struct LibBuild { bool capture = false; } lib_build;
size_t opens = 1, room = 100, count = 40, slow = 0, refused = 0;
std::atomic<int> built{0}, returned{0};
struct Store {
    std::atomic<size_t> kept{0};
    std::atomic<bool> full{false};
    bool open(const std::string&, int, bool) { return opens != 0; }
    void close() {}
    bool has(uint64_t) { return false; }
    bool writable() { return !full; }
} library_store;
void logf(const char*, ...) {}
void binary_store_clear_large() {}
void SetThreadDescription(int, const wchar_t*) {}
void SetThreadPriority(int, int) {}
int GetCurrentThread() { return 0; }
void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
std::string prepared_path() { return "prepared.bin"; }
std::string this_driver() { return "1:2:3"; }
std::string library_store_path() { return "lib.bin"; }
int library_store_id() { return 0; }
unsigned jobs_boot_workers() { return 4; }
bool gpl_usable() { return true; }
bool seed_open() { return true; }
void seed_close() {}
bool stage_store_open() { return true; }
bool library_store_reads(const std::vector<SeedLibrary>&) { return true; }
std::vector<SeedLibrary> seed_libraries() {
    std::vector<SeedLibrary> l;
    for (size_t i = 1; i <= count; i++) l.push_back({i});
    return l;
}
bool with_library(const SeedLibrary&, NvnState&, const std::function<void(Program&, const Targets&, VkPrimitiveTopology, int, uint64_t)>& fn) {
    Program p;
    return fn(p, {}, List, 1, 1), true;
}
VkPipeline library_kept(Program&, NvnState&, const Targets&, VkPrimitiveTopology, int, uint64_t) { return nullptr; }
VkPipeline build_graphics(Program&, NvnState&, const Targets&, VkPrimitiveTopology, int) {
    if (++built == 1 && slow) Sleep((int)slow), returned++;
    return new int;
}
bool library_keep(uint64_t, VkPipeline) {
    if (refused) return false;
    if (library_store.kept++ < room) return true;
    return library_store.full = true, false;
}
void vkDestroyPipeline(int, VkPipeline p, void*) { delete p; }
""" + cut(DRAW, "struct WarmGuard {", "\n};\n") + cut(DRAW, "int warm_run(", "\n}\n") + """
// run <opens> <room> <libraries> <ms the first build takes> <none can be kept> <ms to wait after>
int main(int argc, char** argv) {
    opens = atoi(argv[1]), room = atoi(argv[2]), count = atoi(argv[3]), slow = atoi(argv[4]), refused = atoi(argv[5]);
    std::printf("%d\\n", warm_run(nullptr));
    const int then = built;
    Sleep(atoi(argv[6]));
    FILE* f = std::fopen("prepared.bin.skip", "r");
    std::printf("%s returned %d more %d skip %d\\n", then < (int)count ? "stopped" : "all", returned.load(), built - then, f != nullptr);
    std::fflush(stdout), std::_Exit(0);
}
""", {"RX_VK_WARM_STALL_S": "1", "RX_VK_NO_WARM_LIBRARIES": "0"})

    def test_what_is_kept_is_counted(self):
        self.assertEqual(self.run_it("1", "100", "40", "0", "0", "0"), ["40", "all returned 0 more 0 skip 0"])

    def test_a_store_that_does_not_take_them_fails_the_run(self):
        self.assertEqual(self.run_it("0", "100", "40", "0", "0", "0")[0], "-2", "it does not open")
        self.assertEqual(self.run_it("1", "3", "4000", "0", "0", "0"), ["-2", "stopped returned 0 more 0 skip 0"], "it is full")
        self.assertEqual(self.run_it("1", "100", "40", "0", "1", "0")[0], "-2", "nothing was kept")

    def test_a_thread_given_up_ends_when_its_build_returns(self):
        self.assertEqual(self.run_it("1", "100", "40", "2500", "0", "2500"), ["39", "all returned 1 more 0 skip 1"])


class CrashGuard(Desk):
    def setUp(self):
        guard = cut(DRAW, "struct WarmGuard {", "\n};\n")
        self.run_it = self.program("""#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
std::string prepared_path() { return "prepared.bin"; }
std::string driver = "1:2:3";
std::string this_driver() { return driver; }
void logf(const char*, ...) {}
void binary_store_clear_large() {}
""" + guard + """
bool there(const char* n) { if (FILE* f = fopen(n, "r")) return fclose(f), true; return false; }
// run <driver> <id>...: each built on a thread of its own; "x<id>": the process ends while the driver builds it; "s<id>": it never returns,
// "r<id>": it does after it was given up
int main(int argc, char** argv) {
    driver = argv[1];
    WarmGuard g;
    g.open();
    bool dies = false;
    for (int i = 2; i < argc; i++) {
        const char how = strchr("xsr", argv[i][0]) ? argv[i][0] : 0;
        const uint64_t id = strtoull(argv[i] + (how ? 1 : 0), nullptr, 16);
        std::thread([&] {
            if (!g.enter(id)) return (void)std::printf("left out %llx\\n", (unsigned long long)id);
            if (how == 'x') return (void)(dies = true);
            if (how == 's') return g.give_up(id);
            if (how == 'r') return g.give_up(id), g.leave(id);
            std::printf("built %llx\\n", (unsigned long long)id);
            g.leave(id);
        }).join();
    }
    std::fflush(stdout);
    if (dies) std::_Exit(0);   // (no destructor: as a crash)
    g.close();
    std::printf("lock %d skip %d\\n", there("prepared.bin.warming"), there("prepared.bin.skip"));
}
""")

    def test_a_whole_run_leaves_nothing(self):
        self.assertEqual(self.run_it("1:2:3", "a", "b"), ["built a", "built b", "lock 0 skip 0"])

    def test_what_crashes_twice_is_left_out_and_nothing_else(self):
        self.assertEqual(self.run_it("1:2:3", "a", "xb", "xc"), ["built a"])
        self.assertEqual(self.run_it("1:2:3", "a", "c", "xb"), ["built a", "built c"], "once is another chance")
        for _ in range(3):   # (no crash loop: from here every run ends)
            self.assertEqual(self.run_it("1:2:3", "a", "xb", "c"), ["built a", "left out b", "built c", "lock 0 skip 1"])

    def test_another_driver_tries_again(self):
        self.run_it("1:2:3", "xb")
        self.run_it("1:2:3", "xb")
        self.assertEqual(self.run_it("1:2:3", "b")[0], "left out b")
        self.assertEqual(self.run_it("1:2:4", "b"), ["built b", "lock 0 skip 0"])

    def test_a_stuck_build_is_left_out_at_once(self):
        self.assertEqual(self.run_it("1:2:3", "sb"), ["lock 0 skip 1"])
        self.assertEqual(self.run_it("1:2:3", "b")[0], "left out b")

    def test_a_stuck_build_that_came_back_stays_left_out(self):
        self.assertEqual(self.run_it("1:2:3", "rb"), ["lock 0 skip 1"])
        self.assertEqual(self.run_it("1:2:3", "b")[0], "left out b")


class Mark(Desk):
    """afterglow_prepared.txt as a start reads it"""

    def setUp(self):
        self.run_it = self.program("""#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
constexpr int kStaleOther = 1, kStaleUnread = 2;
std::string driver, settings = "knobs=A,B\\n";
uint64_t stamp;
std::string this_driver() { return driver; }
uint64_t program_cache_stamp() { return stamp; }
std::string translation_settings() { return settings; }
std::string prepared_mark_path() { return "mark.txt"; }
void logf(const char*, ...) {}
void binary_store_clear_large() {}
""" + cut(DRAW, "void prepared_stale(int why) {", "    return n;\n}\n") + """
// run <translator> <driver> <knob line or -> [text to start the mark with]
int main(int argc, char** argv) {
    stamp = strtoull(argv[1], nullptr, 16), driver = argv[2];
    if (argv[3][0] != '-') settings += std::string("knob=") + argv[3] + "\\n";
    if (argc > 4)
        if (FILE* f = fopen("mark.txt", "w")) fprintf(f, "translator=aa\\ndriver=1:2:3\\nlibraries=9\\nknobs=A,B\\n%s", argv[4]), fclose(f);
    std::printf("%d", prepared_libraries());
    std::ifstream f("mark.txt");
    for (std::string l; std::getline(f, l);)
        if (!l.compare(0, 5, "stale")) std::printf(" %s", l.c_str());
}
""")

    def test_a_setting_put_back_leaves_nothing_stale(self):
        self.assertEqual(self.run_it("aa", "1:2:3", "-"), ["0"], "no mark, and none made")
        self.assertEqual(self.run_it("aa", "1:2:3", "-", ""), ["9"])
        self.assertEqual(self.run_it("bb", "1:2:3", "A=1"), ["0"], "the launcher sees the setting itself")
        self.assertEqual(self.run_it("aa", "1:2:3", "-"), ["9"])

    def test_another_driver_or_translator_is_said_until_it_fits_again(self):
        self.run_it("aa", "1:2:3", "-", "")
        self.assertEqual(self.run_it("aa", "1:2:4", "-"), ["0 stale=1"])
        self.assertEqual(self.run_it("bb", "1:2:3", "-"), ["0 stale=1"])
        self.assertEqual(self.run_it("aa", "1:2:3", "-"), ["9 stale=1 stale=0"])
        self.assertEqual(self.run_it("aa", "1:2:3", "-", "stale=2\n"), ["9 stale=2"], "libraries the driver does not take: until they are made again")


class Store(Desk):
    """gpu/vk/library_store.h: the compiled libraries on disk"""

    def setUp(self):
        self.run_it = self.program('#include <cstdlib>\n#include "%s"\n' % os.path.join(VK, "library_store.h").replace("\\", "/") + """
// run <driver> <w|r> <command>...: +<key>:<size> put, ?<key>:<size> what get gives, -<bytes>: cut off the data's end, ~<at>: spoil a byte
std::vector<uint8_t> made(uint64_t key, size_t n) {
    std::vector<uint8_t> d(n);
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)(key * 31 + i * 7);
    return d;
}
int main(int argc, char** argv) {
    agvk::LibraryStore s;
    agvk::LibraryStore::Id id;
    id.b[0] = (uint8_t)atoi(argv[1]);
    std::printf("open %d", s.open("lib.bin", id, argv[2][0] == 'w'));
    std::printf(" count %zu\\n", s.count());
    for (int i = 3; i < argc; i++) {
        unsigned long long key = 0;
        size_t n = 0;
        std::vector<uint8_t> d;
        std::sscanf(argv[i] + 1, "%llu:%zu", &key, &n);
        if (argv[i][0] == '+') std::printf("put %llu %d\\n", key, s.put(key, made(key, n)));
        if (argv[i][0] == '?') std::printf("get %llu %d\\n", key, s.get(key, d) && d == made(key, n));
        if (argv[i][0] == '~') {
            FILE* f = std::fopen("lib.bin", "r+b");
            std::fseek(f, (long)key, SEEK_SET), std::fputc(0xEE, f), std::fclose(f);
        }
        if (argv[i][0] == '-') {
            s.close();
            std::vector<char> b(1 << 16);
            FILE* f = std::fopen("lib.bin", "rb");
            b.resize(std::fread(b.data(), 1, b.size(), f) - (size_t)key), std::fclose(f);
            f = std::fopen("lib.bin", "wb"), std::fwrite(b.data(), 1, b.size(), f), std::fclose(f);
        }
    }
}
""")

    def test_what_is_put_comes_back_and_a_later_run_adds_to_it(self):
        self.assertEqual(self.run_it("1", "r"), ["open 0 count 0"], "nothing there: nothing made")
        self.assertEqual(self.run_it("1", "w", "+1:100", "+2:5000", "+1:100", "?2:5000"),
                         ["open 1 count 0", "put 1 1", "put 2 1", "put 1 0", "get 2 1"])
        self.assertEqual(self.run_it("1", "w", "+3:7", "?1:100"), ["open 1 count 2", "put 3 1", "get 1 1"])
        self.assertEqual(self.run_it("1", "r", "?1:100", "?2:5000", "?3:7", "?4:1", "+4:1"),
                         ["open 1 count 3", "get 1 1", "get 2 1", "get 3 1", "get 4 0", "put 4 0"])

    def test_a_cut_tail_is_dropped_and_written_over(self):
        self.run_it("1", "w", "+1:100", "+2:200", "+3:300", "-150")
        self.assertEqual(self.run_it("1", "r", "?2:200", "?3:300"), ["open 1 count 2", "get 2 1", "get 3 0"])
        self.assertEqual(self.run_it("1", "w", "+3:300", "+4:40"), ["open 1 count 2", "put 3 1", "put 4 1"])
        self.assertEqual(self.run_it("1", "r", "?1:100", "?3:300", "?4:40"), ["open 1 count 4", "get 1 1", "get 3 1", "get 4 1"])

    def test_a_full_disk_ends_the_writing_and_keeps_the_rest(self):
        run = self.program("""#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
size_t left = 1000;
namespace std { size_t some_fwrite(const void* p, size_t s, size_t n, FILE* f) {
    const size_t k = std::min(s * n, left);
    return left -= k, fwrite(p, 1, k, f) / s;
} }
#define fwrite some_fwrite
#include "%s"
int main() {
    agvk::LibraryStore s, back;
    const std::vector<uint8_t> d(300, 5);
    std::vector<uint8_t> got;
    std::printf("%%d", s.open("lib.bin", {}, true));
    for (uint64_t k = 1; k <= 4; k++) std::printf(" %%d", s.put(k, d));
    std::printf(" %%d\\n", s.writable());
    s.close();
    std::printf("%%d", back.open("lib.bin", {}, false));
    std::printf(" %%zu", back.count());
    std::printf(" %%d", back.get(1, got) && got == d);
    std::printf(" %%d", back.get(4, got));
}
""" % os.path.join(VK, "library_store.h").replace("\\", "/"))
        self.assertEqual(run(), ["1 1 1 0 0 0", "1 2 1 0"])

    def test_a_spoilt_entry_is_not_given_out(self):
        self.run_it("1", "w", "+1:100", "+2:200", "~50")
        self.assertEqual(self.run_it("1", "r", "?1:100", "?2:200"), ["open 1 count 2", "get 1 0", "get 2 1"])
        # Rebuilding a corrupted entry appends a fresh record that must win on subsequent loads.
        self.assertEqual(self.run_it("1", "w", "?1:100", "+1:100"), ["open 1 count 2", "get 1 0", "put 1 1"])
        self.assertEqual(self.run_it("1", "r", "?1:100", "?2:200"), ["open 1 count 2", "get 1 1", "get 2 1"])

    def test_another_driver_begins_again(self):
        self.run_it("1", "w", "+1:100")
        self.assertEqual(self.run_it("2", "r", "?1:100"), ["open 0 count 0", "get 1 0"])
        self.assertEqual(self.run_it("1", "r"), ["open 1 count 1"], "(reading left it alone)")
        self.assertEqual(self.run_it("2", "w", "+9:90"), ["open 1 count 0", "put 9 1"])
        self.assertEqual(self.run_it("1", "r"), ["open 0 count 0"])


class Linking(unittest.TestCase):
    """A draw takes a stage library only from what is kept: a cold one is never compiled where a draw waits"""

    def test_stage_libraries_are_asked_for_and_not_compiled(self):
        part = cut(DRAW, "VkPipeline gpl_part(", "\n}\n")
        self.assertIn("kept = part == 1 || part == 2 ? library_key(", part)
        self.assertIn("made = kept ? library_kept(p, s, at, topo, part, kept) : build_graphics(p, s, at, topo, part);", part)
        # (from its binaries, which leaves nothing to compile, or with the flag that makes the driver refuse to)
        body = cut(DRAW, "VkPipeline library_kept(", "\n}\n")
        self.assertEqual(body.count("build_graphics("), 2)
        self.assertRegex(body, r"lib_build\.from = &binaries;\s+made = build_graphics\(p, s, at, topo, part\);\s+lib_build = \{\};")
        self.assertRegex(body, r"if \(whole && !made\) from\(all\);")
        self.assertIn("if (whole && dev.nvidia_driver && !full && ", body)
        self.assertIn("dp.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY", MAIN)
        self.assertRegex(body, r"lib_build\.cached_only = true;\s+made = build_graphics\(p, s, at, topo, part\);\s+lib_build = \{\};")
        self.assertIn("if (part >= 0 && lib_build.cached_only) ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;", DRAW)
        usable = cut(DRAW, "bool gpl_usable() {", "}")
        for need in ("graphics_pipeline_library", "pipelineCreationCacheControl", "eds3_blend", "eds3_polygon", "eds3_clamp", "eds3_a2c"):
            self.assertIn(need, usable)

    def test_a_store_the_driver_cannot_read_is_made_again(self):
        # NVIDIA's binaries need a dictionary that is in its own cache alone: that cache is kept beside the store from the first
        # preparation on, set before the driver is loaded; and a store that no longer reads is noticed by the next one, and in play
        here = cut(DRAW, "void driver_cache_here() {", "\n}\n")
        self.assertIn('getenv(name) || (!getenv("AFTERGLOW_PREPARE_ONLY") && !library_store_there())', here)
        self.assertRegex(MAIN, r"driver_cache_here\(\);\s+if \(!load_global\(\)\) \{")
        self.assertLess(HOST.index("hos_driver_cache_init(argc, argv);"), HOST.index("hos_display_init();"))
        warm = cut(DRAW, "int warm_run(", "\n}\n")
        self.assertRegex(warm, r"!library_store_reads\(w->list\)\) \{\s+library_store\.close\(\);\s+binary_store_clear_large\(\);\s+remove\(library_store_path\(\)\.c_str\(\)\);")
        self.assertRegex(cut(DRAW, "PipeEntry* graphics_pipeline(", "\n}\n"), r"n >= 32 && \(dev\.pipeline_binary \? st_unread\.load\(\) : n\) >= 32 && n \* 2 > st_links\.load\(\) && !stale_marked\.exchange\(true\)\) \{[^}]*prepared_stale\(kStaleUnread\);")
        # (a library that is only not there yet, a preparation having been stopped, says nothing of the driver)
        self.assertRegex(cut(DRAW, "VkPipeline library_kept(", "\n}\n"), r"st_unread \+= !made;\s+\}\s+if \(made \|\| !allow_cache_fallback\) return made;")
        self.assertIn("library_kept(p, *state, at, topo, part, key, false);", cut(DRAW, "bool library_store_reads(", "\n}\n"))

    def test_the_device_is_as_it_was_for_who_prepares_nothing(self):
        self.assertIn("(binaries ? atoi(binaries) != 0 : prepare_only() || library_store_there()) && dev.graphics_pipeline_library", MAIN)

    def test_a_library_is_known_by_the_state_it_is_built_with(self):
        key = cut(DRAW, "uint64_t library_key(", "\n}\n")
        for part in ("dev.sg32_stages", "kLibraryState", "p.mesh && mesh_optimized()"):
            self.assertIn(part, key)
        self.assertIn("if (amd && !mesh_optimized()) {", DRAW)

    def test_libraries_are_read_ahead_off_the_games_thread(self):
        # nvnProgramSetShaders reaches the renderer, which reads the stages there and the driver's libraries on threads of its own; a
        # draw then finds them by what they are made of, and a library found that way is never destroyed under the draws linked with it
        self.assertRegex(read("host", "nvn_native.c"), r"o->serial = new_serial\(\);\s+rx_nvn_program_set\(o\);")
        self.assertIn("if (vk && vk->nvn_program_set) vk->nvn_program_set(p);", read("host", "rx_backend.c"))
        ahead = cut(DRAW, "void program_ahead(", "\n}\n")
        self.assertRegex(ahead, r"if \(!on \|\| !g \|\| !g->nstage \|\| !gpl_wanted\(\)\) return;")
        self.assertIn("program_borrow(*g, gpl_ahead)", ahead)
        part = cut(DRAW, "VkPipeline gpl_part(", "\n}\n")
        self.assertRegex(part, r"made = kept \? gpl_ahead_find\(kept\) : VK_NULL_HANDLE;")
        self.assertIn("if (!fresh && !ahead) vkDestroyPipeline(dev.device, made, nullptr);", part)

    def test_a_handle_the_shader_computes_makes_no_variant(self):
        # (the translator answers for such a handle itself, so what is bound there cannot change the program; opt-in knob)
        texture = read("gpu", "vk", "eden", "shader_recompiler", "ir_opt", "texture_pass.cpp")
        self.assertEqual(len(re.findall(r"if \(cbuf\.handle_program != ~0U\) return ", texture)), 3)
        answer = cut(SHADER, "uint8_t canonical_answer(", "\n}\n")
        self.assertIn("RX_VK_COMPUTED_HANDLE_CANONICAL", answer)
        self.assertLess(answer.index("handle_program != ~0U"), answer.index("if (strict) return type;"))
        self.assertIn('"RX_VK_COMPUTE_LOCAL_MEM"', SHADER)
        self.assertIn('"RX_VK_COMPUTED_HANDLE_CANONICAL"', SHADER)
        # compute shaders that spill to local memory need +0x68 enabled by default, and SPIR-V
        # emission must not abort if a shader still has local_memory_size == 0 (e.g. =0 override)
        self.assertIn('getenv("RX_VK_COMPUTE_LOCAL_MEM"); return !e || atoi(e) != 0;', SHADER)
        ctx_gs = read("gpu", "vk", "eden", "shader_recompiler", "backend", "spirv", "emit_spirv_context_get_set.cpp")
        self.assertIn("if (!Sirit::ValidId(ctx.local_memory))", cut(ctx_gs, "Id EmitLoadLocal(", "\n}\n"))
        self.assertIn("if (!Sirit::ValidId(ctx.local_memory))", cut(ctx_gs, "void EmitWriteLocal(", "\n}\n"))

    def test_linking_is_on_only_when_prepared(self):
        self.assertIn('gpl_usable() && (e ? atoi(e) != 0 : prepared_libraries() != 0)', cut(DRAW, "bool gpl_wanted() {", "\n}\n"))
        body = cut(DRAW, "int prepared_libraries() {", "\n}\n")
        self.assertIn("if (translator == program_cache_stamp() && same_driver) {", body)

    def test_a_program_translated_in_play_is_cold(self):
        # its stages were not prepared: no library is asked for, and RX_VK_WARM_STANDIN may draw it unoptimized meanwhile
        for pick in ("const Program* program_pick(", "const Program* mesh_program_locked("):
            body = SHADER[SHADER.rindex(pick):]
            body = body[:body.index("\n}\n")]
            self.assertLess(body.index("still_valid(s, *p)"), body.index("p->cold = true;"), pick)
        self.assertNotIn("cold = true", cut(SHADER, "bool stage_compose(", "\n}\n"))
        pipeline = cut(DRAW, "PipeEntry* graphics_pipeline(", "\n}\n")
        self.assertIn("if (gpl_wanted() && !p.fallback && !p.cold) {", pipeline)
        self.assertIn("fast_first_on() || (standin_on() && (p.cold || gpl_wanted()))", pipeline)
        self.assertRegex(cut(DRAW, "bool standin_on() {", "\n}\n"), r"e && atoi\(e\) != 0 && dev\.vk13\.pipelineCreationCacheControl")


if __name__ == "__main__":
    unittest.main()
