// See shader_archive.h. The formats are described in docs/cgsb-format.md
#include "shader_archive.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <sys/stat.h>
#include <tuple>
#include <unordered_map>

namespace agvk {
namespace fs = std::filesystem;
namespace {

constexpr uint32_t kVersion = 1;   // (a change in what is read or paired: seed files of another version are built again)
constexpr uint32_t kControlSize = 0xd8;
constexpr uint32_t kControlMagic = 0x98761234;
constexpr size_t kMaxFile = 0x7fffff00u;
enum { VS = 0, FS = 1, TCS = 3, TES = 4, CS = 5, TASK = 6, MESH = 7 };

template <class T> T le(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint64_t fnv(const void* p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t*)p)[i]) * 0x100000001b3ull;
    return h;
}
bool ends(const std::string& s, const char* tail) {
    const size_t n = std::strlen(tail);
    return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

// ---- inflate (RFC 1951) ----
struct Bits {
    const uint8_t* p;
    const uint8_t* end;
    uint64_t hold = 0;
    int have = 0;
    bool bad = false;
    void fill(int n) {
        while (have < n) {
            if (p < end) hold |= (uint64_t)*p++ << have;
            else if (have + 8 > 64 || ++past > 8) { bad = true; return; }
            have += 8;
        }
    }
    uint32_t take(int n) {
        if (!n) return 0;
        fill(n);
        const uint32_t v = (uint32_t)(hold & ((1ull << n) - 1));
        hold >>= n, have -= n;
        return v;
    }
    int past = 0;
};
struct Huffman {
    uint16_t count[16]{}, symbol[320]{};
    uint16_t quick[1024]{};   // (symbol << 4 | length of the codes of 10 bits and less; 0: a longer one)
    bool set(const uint8_t* len, int n) {
        std::memset(this, 0, sizeof *this);
        for (int i = 0; i < n; i++) count[len[i]]++;
        count[0] = 0;
        int left = 1;
        uint16_t at[17]{}, code[17]{};
        for (int l = 1; l < 16; l++) {
            left = (left << 1) - count[l];
            if (left < 0) return false;
            at[l + 1] = (uint16_t)(at[l] + count[l]);
            code[l + 1] = (uint16_t)((code[l] + count[l]) << 1);
        }
        for (int i = 0; i < n; i++) {
            const int l = len[i];
            if (!l) continue;
            symbol[at[l]++] = (uint16_t)i;
            const uint32_t c = code[l]++;
            if (l > 10) continue;
            uint32_t r = 0;
            for (int b = 0; b < l; b++) r |= (c >> b & 1) << (l - 1 - b);
            for (uint32_t k = r; k < 1024; k += 1u << l) quick[k] = (uint16_t)(i << 4 | l);
        }
        return true;
    }
    int get(Bits& b) const {
        b.fill(15);
        if (b.bad) return -1;
        if (const uint16_t q = quick[b.hold & 1023]) return b.hold >>= q & 15, b.have -= q & 15, q >> 4;
        int code = 0, first = 0, index = 0;
        for (int l = 1; l < 16; l++) {
            code |= (int)(b.hold >> (l - 1) & 1);
            if (code - count[l] < first) return b.hold >>= l, b.have -= l, symbol[index + (code - first)];
            index += count[l], first = (first + count[l]) << 1, code <<= 1;
        }
        return -1;
    }
};

// ---- the archives ----
struct Stage {
    uint64_t key = 0;
    uint32_t kind = 0, end = 0;
    std::vector<uint8_t> control, code;
    uint64_t in[2]{}, out[2]{};   // (4 bits a generic attribute: what it reads and writes, from its header)
};
struct Entry {
    std::string name;   // (without folder and extension)
    uint32_t stage;     // (in Reader::stages)
    uint32_t kind;
};
struct Container {
    bool nested = false;
    std::vector<Entry> list;
};
struct Program {
    std::array<uint32_t, 6> s;   // (vertex, fragment, TCS, TES, task, mesh: stage + 1, 0 none)
    bool operator<(const Program& o) const { return s < o.s; }
};

struct Reader {
    std::vector<Stage> stages;
    std::unordered_map<uint64_t, uint32_t> index;
    std::vector<Container> containers;
    size_t shaders = 0, refused = 0;

    bool shader(const uint8_t* p, size_t n, uint32_t* out) {
        if (n < 0x48) return false;
        const uint64_t code = le<uint64_t>(p + 0x28), code_n = le<uint64_t>(p + 0x30), ctl = le<uint64_t>(p + 0x38),
                       ctl_n = le<uint64_t>(p + 0x40);
        if (code > n || code_n > n - code || ctl > n || ctl_n > n - ctl || ctl_n < kControlSize || ctl_n > 0x10000) return false;
        const uint8_t* c = p + ctl;
        const uint32_t len = le<uint32_t>(c + 0x38), c1 = le<uint32_t>(c + 0x40), end = le<uint32_t>(c + 0x44);
        const uint16_t kind = le<uint16_t>(c + 0x56);
        if (le<uint32_t>(c) != kControlMagic || !len || end > code_n || c1 > end || len > end || kind > MESH) return false;
        const uint64_t key = fnv(p + code, end, fnv(c, kControlSize));   // (vk_shader.cpp code_key)
        const auto [it, fresh] = index.emplace(key, (uint32_t)stages.size());
        *out = it->second;
        if (!fresh) return true;
        Stage s;
        s.key = key, s.kind = kind, s.end = end;
        s.control.assign(c, c + ctl_n);
        s.code.assign(p + code, p + code + end);
        if (kind != CS && end >= 80) {
            const uint8_t* h = s.code.data();
            if (kind == FS) {
                for (int g = 0; g < 32; g++)
                    for (int k = 0; k < 4; k++)
                        if (h[24 + g] >> (2 * k) & 3) s.in[g / 16] |= 1ull << (g % 16 * 4 + k);
            } else
                std::memcpy(s.in, h + 24, 16), std::memcpy(s.out, h + 54, 16);
        }
        stages.push_back(std::move(s));
        return true;
    }
    bool container(const uint8_t* p, size_t n, bool nested) {
        std::vector<ArchiveEntry> list;
        if (!bnd4_entries(p, n, list)) return false;
        Container c;
        c.nested = nested;
        for (const ArchiveEntry& e : list) {
            const uint8_t* d = p + e.at;
            if (e.size >= 4 && !std::memcmp(d, "BND4", 4)) {
                if (nested || !container(d, e.size, true)) refused++;
            } else if (e.size >= 4 && !std::memcmp(d, "CGSB", 4)) {
                Entry x;
                shaders++;
                if (!shader(d, e.size, &x.stage)) { refused++; continue; }
                x.kind = stages[x.stage].kind;
                x.name = e.name.substr(e.name.find_last_of("\\/") + 1);
                x.name = x.name.substr(0, x.name.rfind('.'));
                c.list.push_back(std::move(x));
            }   // (anything else: material parameters and the like)
        }
        if (!c.list.empty()) containers.push_back(std::move(c));
        return true;
    }
};

// ---- which stages go together: the archives do not say, their order, names and interfaces do (docs/cgsb-format.md) ----
struct Pairer {
    const Reader& r;
    std::set<Program> seen;
    std::vector<Program> programs;

    explicit Pairer(const Reader& from) : r(from) {}

    /// Whether everything `to` reads is written by `from`
    bool fits(uint32_t from, uint32_t to) const {
        const Stage &a = r.stages[from], &b = r.stages[to];
        return !(b.in[0] & ~a.out[0]) && !(b.in[1] & ~a.out[1]);
    }
    void add(const Entry* v, const Entry* f, const Entry* h = nullptr, const Entry* d = nullptr, const Entry* t = nullptr,
             const Entry* m = nullptr) {
        const auto id = [](const Entry* e) { return e ? e->stage + 1 : 0u; };
        const Program p{{id(v), id(f), id(h), id(d), id(t), id(m)}};
        if (seen.insert(p).second) programs.push_back(p);
    }

    using Words = std::map<std::string, int>;
    static std::vector<std::string> split(const std::string& n) {
        // (camel case, acronyms and numbers; a stage prefix of two letters is not a word of the name)
        std::vector<std::string> w;
        size_t i = n.size() > 3 && n[1] == 'S' && n[2] == '_' ? 3 : 0;
        const auto up = [](char c) { return c >= 'A' && c <= 'Z'; };
        const auto low = [](char c) { return c >= 'a' && c <= 'z'; };
        const auto dig = [](char c) { return c >= '0' && c <= '9'; };
        while (i < n.size()) {
            size_t e = i;
            if (dig(n[i])) while (e < n.size() && dig(n[e])) e++;
            else if (low(n[i])) while (e < n.size() && low(n[e])) e++;
            else if (up(n[i])) {
                while (e < n.size() && up(n[e])) e++;
                if (e < n.size() && low(n[e])) {
                    if (e - i > 1) e--;
                    else while (e < n.size() && low(n[e])) e++;
                }
            } else { i++; continue; }
            w.push_back(n.substr(i, e - i));
            i = e;
        }
        return w;
    }
    static Words count(const std::vector<std::string>& w) {
        Words m;
        for (const auto& s : w) m[s]++;
        return m;
    }
    struct Named {
        const Entry* e;
        std::vector<std::string> list;
        Words words;
    };
    static Named named(const Entry& e) {
        Named n{&e, split(e.name), {}};
        n.words = count(n.list);
        return n;
    }
    /// How near b's name is to a's: words of b that a has not (fewest first), then words they share
    static std::pair<int, int> near(const Words& a, const Words& b) {
        int extra = 0, both = 0;
        for (const auto& [w, n] : b) {
            const auto it = a.find(w);
            const int k = it == a.end() ? 0 : std::min(n, it->second);
            both += k, extra += n - k;
        }
        return {-extra, both};
    }
    template <class Ok> static std::vector<const Named*> nearest(const Words& a, const std::vector<Named>& from, bool shared_first, const Ok& ok) {
        std::vector<const Named*> best;
        std::pair<int, int> top{INT32_MIN, INT32_MIN};
        for (const Named& n : from) {
            if (!ok(n)) continue;
            auto k = near(a, n.words);
            if (shared_first) std::swap(k.first, k.second);
            if (k > top) top = k, best.clear();
            if (k == top) best.push_back(&n);
        }
        return best;
    }
    static bool same_but_last(const std::vector<std::string>& a, const std::vector<std::string>& b) {
        return a.size() == b.size() && a.size() > 1 && std::equal(a.begin(), a.end() - 1, b.begin());
    }

    /// An archive of single shaders: every vertex and fragment shader whose interfaces meet; tessellated ones by name as well
    void flat(const Container& c) {
        std::vector<Named> v, f, h, d, t, m;
        for (const Entry& e : c.list) {
            auto* to = e.kind == VS ? &v : e.kind == FS ? &f : e.kind == TCS ? &h : e.kind == TES ? &d : e.kind == TASK ? &t : e.kind == MESH ? &m : nullptr;
            if (to) to->push_back(named(e));
        }
        for (const Named& a : v) {
            add(a.e, nullptr);
            for (const Named& b : f)
                if (fits(a.e->stage, b.e->stage)) add(a.e, b.e);
        }
        std::map<const Named*, std::vector<std::pair<const Entry*, const Entry*>>> before;   // (a TES: its vertex shaders and TCS)
        for (const Named& e : d) {
            auto near_h = nearest(e.words, h, false, [&](const Named& x) { return fits(x.e->stage, e.e->stage); });
            std::vector<const Named*> all = near_h;
            for (const Named& x : h)   // (the patch shapes of one effect: names that differ in their last word)
                if (fits(x.e->stage, e.e->stage) && std::find(all.begin(), all.end(), &x) == all.end() &&
                    std::any_of(near_h.begin(), near_h.end(), [&](const Named* y) { return same_but_last(x.list, y->list); }))
                    all.push_back(&x);
            for (const Named* x : all)
                for (const Named* y : nearest(x->words, v, true, [](const Named&) { return true; })) before[&e].push_back({y->e, x->e});
        }
        for (const Named& b : f)
            for (const Named* e : nearest(b.words, d, false, [&](const Named& x) { return fits(x.e->stage, b.e->stage); }))
                for (const auto& [y, x] : before[e]) add(y, b.e, x, e->e);
        for (const Named& a : m) {
            const auto task = nearest(a.words, t, false, [](const Named& x) { return near({}, x.words).first < 0; });
            const Entry* with = nullptr;
            for (const Named* x : task)
                if (near(a.words, x->words).first == 0) with = x->e;
            add(nullptr, nullptr, nullptr, nullptr, with, a.e);
            for (const Named* b : nearest(a.words, f, true, [&](const Named& x) { return fits(a.e->stage, x.e->stage); }))
                add(nullptr, b->e, nullptr, nullptr, with, a.e);
        }
    }

    static std::string plain(const std::string& n) { return n.substr(0, n.find('@')); }   // (a name without its @variant)
    static std::vector<std::string> passes_of(const std::string& n) {   // (its _words, each without a [tag])
        std::vector<std::string> out;
        const std::string s = plain(n);
        for (size_t u = s.find('_'); u != std::string::npos;) {
            const size_t e = s.find('_', u + 1);
            const std::string w = s.substr(u + 1, e == std::string::npos ? e : e - u - 1);
            if (const std::string t = w.substr(0, w.find('[')); !t.empty()) out.push_back(t);
            u = e;
        }
        return out;
    }

    /// A material's archive: passes in order, each its vertex shaders (with their tessellation) and then its fragment shaders
    void material(const Container& c, const std::map<std::string, std::vector<const Entry*>>& shared) {
        struct Front { const Entry *v, *h, *d; };
        struct Pass { std::vector<const Entry*> v, h, d, f; std::vector<Front> front; };
        std::vector<Pass> passes;
        for (const Entry& e : c.list) {
            if (e.kind == VS && (passes.empty() || !passes.back().f.empty())) passes.emplace_back();
            if (passes.empty()) continue;
            Pass& p = passes.back();
            if (e.kind == VS) p.v.push_back(&e);
            else if (e.kind == FS) p.f.push_back(&e);
            else if (e.kind == TCS) p.h.push_back(&e);
            else if (e.kind == TES) p.d.push_back(&e);
        }
        const auto same = [](const std::vector<const Entry*>& l, const std::string& n) -> const Entry* {
            for (const Entry* e : l)
                if (e->name == n) return e;
            return nullptr;
        };
        for (size_t i = 0; i < passes.size(); i++) {
            Pass& p = passes[i];
            for (const Entry* v : p.v) p.front.push_back({v, same(p.h, v->name), same(p.d, v->name)});
            const auto with = [&](const Front& a, const Entry* f) {
                if (fits((a.d ? a.d : a.v)->stage, f->stage)) add(a.v, f, a.h, a.d);
            };
            for (const Front& a : p.front) {
                add(a.v, nullptr, a.h, a.d);
                for (const Entry* f : p.f) with(a, f);
                if (p.f.empty())   // (a pass with no fragment shader of its own takes the common one of that pass)
                    for (const std::string& w : passes_of(a.v->name))
                        if (const auto it = shared.find(w); it != shared.end())
                            for (const Entry* f : it->second) with(a, f);
            }
            for (size_t k = 0; k < i; k++)   // (a later pass with an earlier one's vertex shaders: its fragment shaders are named after them)
                for (const Front& a : passes[k].front) {
                    std::string stem = plain(a.v->name);
                    if (a.d) stem = stem.substr(0, stem.rfind('_'));
                    if (stem.empty()) continue;
                    for (const Entry* f : p.f)
                        if (f->name.compare(0, stem.size(), stem) == 0) with(a, f);
                }
        }
    }

    static int attributes(const uint64_t in[2]) {
        int n = 0;
        for (int g = 0; g < 32; g++) n += (in[g / 16] >> (g % 16 * 4) & 15) != 0;
        return n;
    }

    void run() {
        std::map<std::string, std::vector<const Entry*>> shared;
        std::vector<const Entry*> screen, fragments;   // (screen: vertex shaders of a position and a coordinate at most)
        for (const Container& c : r.containers) {
            if (c.nested) continue;
            flat(c);
            for (const Entry& e : c.list) {
                const Stage& s = r.stages[e.stage];
                if (e.kind == FS) {
                    fragments.push_back(&e);
                    if (const auto w = passes_of(e.name); !w.empty()) shared[w.back()].push_back(&e);
                } else if (e.kind == VS && attributes(s.in) <= 2) screen.push_back(&e);
            }
        }
        for (const Entry* v : screen)   // (full screen passes borrow them from another archive: only where the interfaces are equal)
            for (const Entry* f : fragments) {
                const Stage &a = r.stages[v->stage], &b = r.stages[f->stage];
                if ((b.in[0] | b.in[1]) && a.out[0] == b.in[0] && a.out[1] == b.in[1]) add(v, f);
            }
        for (const Container& c : r.containers)
            if (c.nested) material(c, shared);
    }
};

struct Archive {
    std::string name;
    fs::path path;
    uint64_t size = 0;
    int64_t time = 0;
};
std::vector<Archive> archives_of(const std::string& romfs) {
    std::vector<Archive> out;
    std::error_code ec;
    for (fs::directory_iterator it(fs::path(romfs) / "shader", ec), last; !ec && it != last; it.increment(ec)) {
        Archive a;
        a.path = it->path();
        const auto u8 = a.path.filename().u8string();
        a.name.assign((const char*)u8.data(), u8.size());
        std::string low = a.name;
        std::transform(low.begin(), low.end(), low.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; });
        if (!ends(low, ".shaderbnd.dcx") && !ends(low, ".shaderbdlebnd.dcx")) continue;
#ifdef _WIN32
        struct _stat64 st;
        if (_wstat64(a.path.c_str(), &st)) continue;
#else
        struct stat st;
        if (::stat(a.path.c_str(), &st)) continue;
#endif
        a.size = (uint64_t)st.st_size, a.time = (int64_t)st.st_mtime;
        out.push_back(std::move(a));
    }
    std::sort(out.begin(), out.end(), [](const Archive& a, const Archive& b) { return a.name < b.name; });
    return out;
}
// (tools/launcher/src/prepare.rs computes the same, to tell whether the shaders are prepared)
uint64_t stamp_of(const std::vector<Archive>& list) {
    if (list.empty()) return 0;
    uint64_t h = fnv(&kVersion, sizeof kVersion);
    for (const Archive& a : list) h = fnv(a.name.c_str(), a.name.size() + 1, h), h = fnv(&a.size, 8, h), h = fnv(&a.time, 8, h);
    return h ? h : 1;
}
FILE* open_file(const fs::path& p, bool write) {
#ifdef _WIN32
    return _wfopen(p.c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(p.c_str(), write ? "wb" : "rb");
#endif
}
bool read_file(const fs::path& p, uint64_t size, std::vector<uint8_t>& out) {
    if (size > kMaxFile) return false;
    FILE* f = open_file(p, false);
    if (!f) return false;
    out.resize((size_t)size);
    const bool ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}
constexpr char kTrailer[9] = "HKSTAMP1";

} // namespace

bool zlib_inflate(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t out_n) {
    static const uint16_t len_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t len_more[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dist_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                                           4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    out.clear();
    if (n < 6 || (in[0] & 15) != 8 || (in[0] << 8 | in[1]) % 31 || in[1] & 0x20) return false;
    out.resize(out_n);
    size_t at = 0;
    Bits b{in + 2, in + n};
    Huffman lit, dist;
    for (bool last = false; !last;) {
        last = b.take(1);
        const uint32_t type = b.take(2);
        if (b.bad || type == 3) return false;
        if (type == 0) {
            b.take(b.have & 7);
            const uint32_t len = b.take(16), inv = b.take(16);
            if (b.bad || (len ^ inv) != 0xffff || len > out_n - at) return false;
            for (uint32_t i = 0; i < len; i++) out[at++] = (uint8_t)b.take(8);
            if (b.bad) return false;
            continue;
        }
        uint8_t len[320]{};
        if (type == 1) {
            for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            lit.set(len, 288);
            std::memset(len, 5, 30);
            dist.set(len, 30);
        } else {
            const int nlit = (int)b.take(5) + 257, ndist = (int)b.take(5) + 1, ncode = (int)b.take(4) + 4;
            for (int i = 0; i < ncode; i++) len[order[i]] = (uint8_t)b.take(3);
            if (b.bad || nlit > 286 || ndist > 30 || !lit.set(len, 19)) return false;
            std::memset(len, 0, sizeof len);
            for (int i = 0; i < nlit + ndist;) {
                const int s = lit.get(b);
                if (s < 0 || s > 18) return false;
                if (s < 16) { len[i++] = (uint8_t)s; continue; }
                if (s == 16 && !i) return false;
                const uint8_t v = s == 16 ? len[i - 1] : 0;
                int k = s == 16 ? 3 + (int)b.take(2) : s == 17 ? 3 + (int)b.take(3) : 11 + (int)b.take(7);
                if (i + k > nlit + ndist) return false;
                while (k--) len[i++] = v;
            }
            uint8_t dl[32]{};
            std::memcpy(dl, len + nlit, (size_t)ndist);
            if (!len[256] || !lit.set(len, nlit) || !dist.set(dl, ndist)) return false;
        }
        for (;;) {
            int s = lit.get(b);
            if (s < 0) return false;
            if (s < 256) {
                if (at == out_n) return false;
                out[at++] = (uint8_t)s;
                continue;
            }
            if (s == 256) break;
            if ((s -= 257) > 28) return false;
            const size_t l = len_base[s] + b.take(len_more[s]);
            const int d = dist.get(b);
            if (d < 0 || d > 29) return false;
            const size_t from = dist_base[d] + b.take(d < 2 ? 0 : d / 2 - 1);
            if (b.bad || from > at || l > out_n - at) return false;
            for (size_t i = 0; i < l; i++, at++) out[at] = out[at - from];
        }
    }
    return at == out_n && !b.bad && b.have >= b.past * 8;
}

bool dcx_unpack(const std::vector<uint8_t>& file, std::vector<uint8_t>& out, std::string& why) {
    if (file.size() < 4 || std::memcmp(file.data(), "DCX\0", 4)) return out = file, true;
    // (big endian: DCX's own header names where DCS, the sizes, and DCP, the codec, are; DCA's header is before the data)
    const uint8_t* p = file.data();
    const size_t n = file.size();
    if (n < 0x4c) return why = "a DCX header that is cut short", false;
    const size_t dcs = be32(p + 8), dcp = be32(p + 12);
    if (dcs > n - 12 || dcp > n - 12 || std::memcmp(p + dcs, "DCS\0", 4) || std::memcmp(p + dcp, "DCP\0", 4))
        return why = "a DCX header of an unknown layout", false;
    const size_t raw = be32(p + dcs + 4), packed = be32(p + dcs + 8), dca = dcp + be32(p + dcp + 8);
    const std::string codec((const char*)p + dcp + 4, 4);
    if (dca > n - 8 || std::memcmp(p + dca, "DCA\0", 4)) return why = "a DCX header of an unknown layout", false;
    const size_t at = dca + be32(p + dca + 4);
    if (at > n || packed > n - at || raw > kMaxFile) return why = "a DCX file that is cut short", false;
    if (codec == "DFLT") return zlib_inflate(p + at, packed, out, raw) || (why = "DFLT data that does not unpack", false);
    if (codec == "KRAK") return kraken_decode(p + at, packed, out, raw) || (why = "KRAK data that does not unpack", false);
    return why = "DCX compression " + codec + " is not supported", false;
}

bool bnd4_entries(const uint8_t* p, size_t n, std::vector<ArchiveEntry>& out) {
    out.clear();
    if (n < 0x40 || std::memcmp(p, "BND4", 4) || p[9]) return false;   // (+9: big endian)
    const uint64_t count = le<uint32_t>(p + 0x0c), head = le<uint64_t>(p + 0x10), size = le<uint64_t>(p + 0x20);
    const bool wide = p[0x30] != 0;
    uint8_t format = p[0x31];   // (0x02 ids, 0x04 and 0x08 names, 0x10 long offsets, 0x20 a raw size beside the stored one)
    if (p[0x0a] && !((format & 1) && !(format & 0x80)))   // (its bits are the other way round unless +0x0a is 0: 0x74 is 0x2e, 0x54 0x2a)
        for (uint8_t f = format, i = format = 0; i < 8; i++) format |= (f >> i & 1) << (7 - i);
    const bool wide_at = format & 0x10;
    const size_t want = 16 + (format & 0x20 ? 8 : 0) + (wide_at ? 8 : 4) + (format & 0x02 ? 4 : 0) + (format & 0x0c ? 4 : 0);
    if (size < want || size > 0x100 || head > n || count > (n - head) / size) return false;
    for (uint64_t i = 0; i < count; i++) {
        const uint8_t* e = p + head + i * size;
        size_t o = 8;
        const uint64_t stored = le<uint64_t>(e + o);
        o += format & 0x20 ? 16 : 8;
        const uint64_t at = wide_at ? le<uint64_t>(e + o) : le<uint32_t>(e + o);
        o += wide_at ? 8 : 4;
        if (format & 0x02) o += 4;
        ArchiveEntry a;
        if (at > n || stored > n - at) return false;
        a.at = (size_t)at, a.size = (size_t)stored;
        if (format & 0x0c)
            for (size_t c = le<uint32_t>(e + o); c + (wide ? 2 : 1) <= n; c += wide ? 2 : 1) {
                const uint32_t ch = wide ? le<uint16_t>(p + c) : p[c];
                if (!ch) break;
                if (!wide || ch < 0x80) a.name += (char)ch;
                else if (ch < 0x800) a.name += (char)(0xc0 | ch >> 6), a.name += (char)(0x80 | (ch & 63));
                else a.name += (char)(0xe0 | ch >> 12), a.name += (char)(0x80 | (ch >> 6 & 63)), a.name += (char)(0x80 | (ch & 63));
            }
        out.push_back(std::move(a));
    }
    return true;
}

uint64_t shader_archives_stamp(const std::string& romfs) { return stamp_of(archives_of(romfs)); }

uint64_t seed_file_stamp(const std::string& path) {
    FILE* f = open_file(fs::path(path), false);
    if (!f) return 0;
    uint8_t head[8], tail[16];
    const bool ok = std::fread(head, 1, 8, f) == 8 && !std::memcmp(head, "HKSEED01", 8) && !std::fseek(f, -16, SEEK_END) &&
                    std::fread(tail, 1, 16, f) == 16 && !std::memcmp(tail, kTrailer, 8);
    std::fclose(f);
    return ok ? le<uint64_t>(tail + 8) : 0;
}

bool seed_layout(const std::vector<uint8_t>& blob, std::vector<SeedSpan>& stages, std::vector<std::vector<uint32_t>>& programs) {
    stages.clear(), programs.clear();
    const size_t n = blob.size();
    if (n < 16 || std::memcmp(blob.data(), "HKSEED01", 8)) return false;
    const uint32_t nprograms = le<uint32_t>(blob.data() + 8), nstages = le<uint32_t>(blob.data() + 12);
    size_t at = 16;
    for (uint32_t i = 0; i < nstages; i++) {
        if (n - at < 20) return false;
        const uint8_t* h = blob.data() + at;   // (a stage: its key, kind, the sizes of its control and code, then both)
        SeedSpan s;
        s.stage = le<uint32_t>(h + 8), s.control_size = le<uint32_t>(h + 12), s.bytes = le<uint32_t>(h + 16);
        s.control = at + 20;
        if (s.control_size > n - s.control || s.bytes > n - s.control - s.control_size) return false;
        s.code = s.control + s.control_size;
        at = s.code + s.bytes;
        stages.push_back(s);
    }
    for (uint32_t i = 0; i < nprograms; i++) {
        if (n - at < 4) return false;
        const uint32_t k = le<uint32_t>(blob.data() + at);
        if (!k || k > 8 || n - at - 4 < k * 4) return false;
        std::vector<uint32_t> list(k);
        for (uint32_t j = 0; j < k; j++)
            if ((list[j] = le<uint32_t>(blob.data() + at + 4 + j * 4)) >= nstages) return false;
        at += 4 + k * 4;
        programs.push_back(std::move(list));
    }
    return true;
}

SeedBuild seed_build(const std::string& romfs, const std::string& out_path, bool again,
                     const std::function<bool(size_t, size_t)>& progress) {
    SeedBuild b;
    const std::vector<Archive> list = archives_of(romfs);
    const uint64_t stamp = stamp_of(list);
    if (!stamp) return b.error = "no shader archives in " + romfs + "/shader", b;
    if (!again && seed_file_stamp(out_path) == stamp) return b.ok = b.kept = true, b;
    Reader r;
    size_t total = 0, done = 0;
    for (const Archive& a : list) total += (size_t)a.size;
    for (const Archive& a : list) {
        std::vector<uint8_t> file, raw;
        std::string why;
        if (progress && !progress(done, total)) return b.error = "stopped", b;
        if (!read_file(a.path, a.size, file)) return b.error = a.name + " does not read", b;
        if (!dcx_unpack(file, raw, why)) return b.error = a.name + ": " + why, b;
        file = {};
        if (!r.container(raw.data(), raw.size(), false)) return b.error = a.name + " is not a BND4 archive", b;
        done += (size_t)a.size;
        b.archives++;
    }
    Pairer pair(r);
    pair.run();
    b.shaders = r.shaders, b.refused = r.refused, b.stages = r.stages.size();
    std::vector<uint8_t> tail;
    const auto put = [](std::vector<uint8_t>& to, const void* p, size_t n) { to.insert(to.end(), (const uint8_t*)p, (const uint8_t*)p + n); };
    uint32_t count = 0;
    const auto program = [&](std::initializer_list<uint32_t> l) {
        uint32_t n = 0, at[8];
        for (const uint32_t s : l)
            if (s) at[n++] = s - 1;
        put(tail, &n, 4), put(tail, at, n * 4);
        count++;
    };
    for (uint32_t i = 0; i < r.stages.size(); i++)
        if (r.stages[i].kind == CS) program({i + 1}), b.computes++;
    for (const Program& p : pair.programs) program({p.s[0], p.s[1], p.s[2], p.s[3], p.s[4], p.s[5]});
    b.programs = count;
    if (!count) return b.error = "no shaders in the archives of " + romfs + "/shader", b;
    // (to a file of its own first: a build cut off half way leaves no seed that looks whole)
    const fs::path to = fs::path(out_path), part = fs::path(out_path + ".part");
    FILE* f = open_file(part, true);
    if (!f) return b.error = out_path + " does not open for writing", b;
    const uint32_t n = (uint32_t)r.stages.size();
    bool ok = std::fwrite("HKSEED01", 1, 8, f) == 8 && std::fwrite(&count, 4, 1, f) == 1 && std::fwrite(&n, 4, 1, f) == 1;
    for (const Stage& s : r.stages) {
        const uint32_t h[3] = {s.kind, (uint32_t)s.control.size(), s.end};
        ok = ok && std::fwrite(&s.key, 8, 1, f) == 1 && std::fwrite(h, 12, 1, f) == 1 &&
             std::fwrite(s.control.data(), 1, s.control.size(), f) == s.control.size() && std::fwrite(s.code.data(), 1, s.end, f) == s.end;
    }
    put(tail, kTrailer, 8), put(tail, &stamp, 8);
    ok = ok && std::fwrite(tail.data(), 1, tail.size(), f) == tail.size();
    ok = std::fclose(f) == 0 && ok;
    std::error_code ec;
    if (ok) fs::rename(part, to, ec);
    if (!ok || ec) return fs::remove(part, ec), b.error = out_path + " does not write (is the disk full?)", b;
    if (progress) progress(total, total);
    return b.ok = true, b;
}

} // namespace agvk
