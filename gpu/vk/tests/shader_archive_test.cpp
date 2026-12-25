// tests/test_shader_archive.py's helper: gpu/vk/shader_archive.cpp with no renderer, no Vulkan and no game.
// Build: clang++ -std=c++20 gpu/vk/tests/shader_archive_test.cpp gpu/vk/shader_archive.cpp gpu/vk/shader_archive_kraken.cpp
//   build <romfs> <seed>: seed_build, one line of its counts; layout <seed>: seed_layout, a line for each stage and program
//   unpack <file.dcx> <out>: dcx_unpack; stop <romfs> <seed>: a build stopped at its first step; pack 0: spv_pack.h
#include <cstdio>
#include <cstring>

#include "../shader_archive.h"
#include "../spv_pack.h"

static std::vector<uint8_t> read(const char* path) {
    std::vector<uint8_t> b;
    if (FILE* f = std::fopen(path, "rb")) {
        uint8_t part[65536];
        for (size_t n; (n = std::fread(part, 1, sizeof part, f)) > 0;) b.insert(b.end(), part, part + n);
        std::fclose(f);
    }
    return b;
}

/// Modules made of anything (words of every size, instructions of every length, a last one cut short) come back as they were
static int pack_test() {
    uint32_t x = 1;
    const auto any = [&] { return x ^= x << 13, x ^= x >> 17, x ^= x << 5, x; };
    for (int round = 0; round < 2000; round++) {
        std::vector<uint32_t> in{0x07230203, 0x10600, 0, any() >> (any() % 32), 0}, out;
        for (uint32_t n = any() % 200; n--;) in.push_back(any() % 3 ? (any() % 20) << 16 | any() % 400 : any() >> (any() % 32));
        in.resize(round < 8 ? (size_t)round : in.size());
        std::vector<uint8_t> o;
        agvk::spv_pack(in, o);
        if (!agvk::spv_unpack(o.data(), o.data() + o.size(), out) || out != in) return std::printf("error round %d\n", round), 1;
        for (size_t cut = 0; cut < o.size(); cut += 1 + o.size() / 16)
            if (agvk::spv_unpack(o.data(), o.data() + cut, out)) return std::printf("error cut %zu\n", cut), 1;
    }
    std::vector<uint32_t> in{0x07230203, 0x10600, 0, 5000, 0};   // (a run of additions, as code has: ids near each other)
    for (uint32_t id = 100; id < 4000; id++) in.insert(in.end(), {5u << 16 | 128, 6, id, id - 1, id - 3});
    std::vector<uint8_t> o;
    agvk::spv_pack(in, o);
    return std::printf("ok %zu of %zu\n", o.size(), in.size() * 4), o.size() * 3 > in.size() * 4;
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string what = argv[1];
    if (what == "pack") return pack_test();
    if ((what == "build" || what == "stop") && argc > 3) {
        size_t last = 0;
        const bool stop = what == "stop";
        const agvk::SeedBuild b = agvk::seed_build(argv[2], argv[3], false, [&](size_t done, size_t total) { return last = done * 100 / total, !stop; });
        if (!b.ok) return std::printf("error %s\n", b.error.c_str()), 1;
        std::printf("ok kept=%d archives=%zu shaders=%zu stages=%zu programs=%zu computes=%zu refused=%zu progress=%zu stamp=%d\n", b.kept, b.archives,
                    b.shaders, b.stages, b.programs, b.computes, b.refused, last, agvk::seed_file_stamp(argv[3]) == agvk::shader_archives_stamp(argv[2]));
        std::printf("stamp %016llx\n", (unsigned long long)agvk::shader_archives_stamp(argv[2]));
        return 0;
    }
    if (what == "layout") {
        std::vector<agvk::SeedSpan> stages;
        std::vector<std::vector<uint32_t>> programs;
        const std::vector<uint8_t> blob = read(argv[2]);
        if (!agvk::seed_layout(blob, stages, programs)) return std::puts("error not a seed"), 1;
        for (const auto& s : stages) std::printf("stage %u %u %02x\n", s.stage, s.bytes, blob[s.code + s.bytes - 1]);
        for (const auto& p : programs) {
            std::printf("program");
            for (const uint32_t s : p) std::printf(" %u", s);
            std::printf("\n");
        }
        return 0;
    }
    if (what == "unpack" && argc > 3) {
        std::vector<uint8_t> out;
        std::string why;
        if (!agvk::dcx_unpack(read(argv[2]), out, why)) return std::printf("error %s\n", why.c_str()), 1;
        FILE* f = std::fopen(argv[3], "wb");
        if (!f) return 2;
        std::fwrite(out.data(), 1, out.size(), f), std::fclose(f);
        return 0;
    }
    return 2;
}
