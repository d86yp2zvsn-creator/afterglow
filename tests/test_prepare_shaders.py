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
    def program(self, source):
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
        env = dict(os.environ, PATH=os.path.dirname(cxx) + os.pathsep + os.environ.get("PATH", ""))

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
        self.assertRegex(MAIN, r'stage\("translate", "Translating shaders"\);\s+const bool prepared = prepare_run\(')
        self.assertRegex(MAIN, r'stage\("warm", "Warming GPU pipelines"\);')
        # (the mark of a run under way first: one that is stopped leaves what it made to be used, and says it is not whole)
        body = cut(MAIN, 'stage("warm", "Warming GPU pipelines");', "remove(skipped_path()")
        order = [body.index(x) for x in ("prepared_mark(archives, 1, false);", "warm_run(progress)", "prepared_mark(archives, libraries, true);")]
        self.assertEqual(order, sorted(order))


class CrashGuard(Desk):
    def setUp(self):
        guard = cut(DRAW, "struct WarmGuard {", "\n};\n")
        self.run_it = self.program("""#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
std::string prepared_path() { return "prepared.bin"; }
std::string driver = "1:2:3";
std::string this_driver() { return driver; }
void logf(const char*, ...) {}
""" + guard + """
bool there(const char* n) { if (FILE* f = fopen(n, "r")) return fclose(f), true; return false; }
// run <driver> <id>...: each built on a thread of its own; "x<id>": the process ends while the driver builds it; "s<id>": it never returns
int main(int argc, char** argv) {
    driver = argv[1];
    WarmGuard g;
    g.open();
    bool dies = false;
    for (int i = 2; i < argc; i++) {
        const char how = argv[i][0] == 'x' || argv[i][0] == 's' ? argv[i][0] : 0;
        const uint64_t id = strtoull(argv[i] + (how ? 1 : 0), nullptr, 16);
        std::thread([&] {
            if (!g.enter(id)) return (void)std::printf("left out %llx\\n", (unsigned long long)id);
            if (how == 'x') return (void)(dies = true);
            if (how == 's') return g.give_up(id);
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

    def test_a_spoilt_entry_is_not_given_out(self):
        self.run_it("1", "w", "+1:100", "+2:200")
        self.assertEqual(self.run_it("1", "r", "~50", "?1:100", "?2:200"), ["open 1 count 2", "get 1 0", "get 2 1"])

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
        self.assertRegex(body, r"lib_build\.cached_only = true;\s+made = build_graphics\(p, s, at, topo, part\);\s+lib_build = \{\};")
        self.assertIn("if (part >= 0 && lib_build.cached_only) ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;", DRAW)
        usable = cut(DRAW, "bool gpl_usable() {", "}")
        for need in ("graphics_pipeline_library", "pipelineCreationCacheControl", "eds3_blend", "eds3_polygon", "eds3_clamp", "eds3_a2c"):
            self.assertIn(need, usable)

    def test_a_store_the_driver_cannot_read_is_made_again(self):
        # NVIDIA's binaries need a dictionary that is in its own cache alone: that cache is kept beside the store from the first
        # preparation on, set before the driver is loaded; and a store that no longer reads is noticed by the next one, and in play
        here = cut(DRAW, "void driver_cache_here() {", "\n}\n")
        self.assertIn('getenv(name) || (!getenv("AFTERGLOW_PREPARE_ONLY") && !std::filesystem::exists(library_store_path(), ec))', here)
        self.assertRegex(MAIN, r"driver_cache_here\(\);\s+if \(!load_global\(\)\) \{")
        warm = cut(DRAW, "int warm_run(", "\n}\n")
        self.assertRegex(warm, r"!library_store_reads\(w->list\)\) \{\s+library_store\.close\(\);\s+remove\(library_store_path\(\)\.c_str\(\)\);")
        self.assertRegex(cut(DRAW, "PipeEntry* graphics_pipeline(", "\n}\n"), r"n == 32 && \(dev\.pipeline_binary \? st_unread\.load\(\) : n\) >= 32 && n \* 2 > st_links\.load\(\)\) \{[^}]*prepared_stale\(\);")
        # (a library that is only not there yet, a preparation having been stopped, says nothing of the driver)
        self.assertRegex(cut(DRAW, "VkPipeline library_kept(", "\n}\n"), r"st_unread \+= !made;\s+\}\s+if \(made\) return made;")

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
        # (the translator answers for such a handle itself, so what is bound there cannot change the program)
        texture = read("gpu", "vk", "eden", "shader_recompiler", "ir_opt", "texture_pass.cpp")
        self.assertEqual(len(re.findall(r"if \(cbuf\.handle_program != ~0U\) return ", texture)), 3)
        answer = cut(SHADER, "uint8_t canonical_answer(", "\n}\n")
        self.assertLess(answer.index("handle_program != ~0U"), answer.index("if (strict) return type;"))

    def test_linking_is_on_only_when_prepared(self):
        self.assertIn('gpl_usable() && (e ? atoi(e) != 0 : prepared_libraries() != 0)', cut(DRAW, "bool gpl_wanted() {", "\n}\n"))
        body = cut(DRAW, "int prepared_libraries() {", "\n}\n")
        self.assertIn("translator == program_cache_stamp() && this_driver() == driver", body)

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
