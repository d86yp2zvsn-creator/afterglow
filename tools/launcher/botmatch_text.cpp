// Bot Match menu text patcher (botmatch_text.h): reads the game's Kraken DCX with ooz,
// patches FMG 211/212 mission entries, and writes zlib level-9 DCX files for host/mods.c.
// decoder, the two FMG tables get the missions' texts, and the BND4 is written back as a zlib (level 9) DCX.
// ooz (Powzix, GPL-3.0-or-later) is compiled in unmodified; its own main is renamed and never used.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#include <sys/stat.h>   // (ooz's main uses stat without including it)
#define main ooz_main
#include "kraken.cpp"
#undef main
#pragma clang diagnostic pop
#include "zlib.h"
#include "botmatch_text.h"
#include <algorithm>
#include <map>
#include <set>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#else
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <wchar.h>
#endif

namespace botmatch {

enum { NAME_FMG = 211, INFO_FMG = 212, DCX_HEAD = 0x4c };
static const wchar_t STAMP_FILE[] = L"botmatch.stamp", WRITTEN_FILE[] = L"written.txt", STAGING[] = L"_botmatch.new";
static const char STAMP_VERSION[] = "v1";

// the two missions (full map m10_00, 8 players: you + PCBot_1..7); texts from playDB-CNT 1.5.0 (siko), as the tester
// launcher has them
struct Info { const char *lang; const wchar_t *text; };
struct Mission { int row, text_id; const wchar_t *name; Info info[6]; };
static const Mission MISSIONS[2] = {
    {8000, 10101, L"Bot Match (Solo)", {
        {"en", L"A complete Dusk Battle on the full map: you against 7 CPU players, everyone for themselves. No other players needed.\n\nPlay all 4 phases of a real match, up to the final battle."},
        {"porbr", L"Uma Batalha Crepuscular completa no mapa inteiro: você contra 7 jogadores da CPU, cada um por si. Não precisa de outros jogadores.\n\nJogue as quatro fases de uma partida real, até a batalha final."},
        {"spa", L"Una batalla crepuscular completa en el mapa entero: tú contra 7 jugadores controlados por la CPU, cada uno por su cuenta. No hacen falta otros jugadores.\n\nDisputa las cuatro fases de una partida real, hasta el combate final."},
        {"fra", L"Une bataille crépusculaire complète sur toute la carte : vous contre 7 joueurs contrôlés par l'ordinateur, chacun pour soi. Aucun autre joueur n'est nécessaire.\n\nParticipez aux quatre phases d'une vraie partie, jusqu'à l'ultime bataille."},
        {"deude", L"Eine vollständige Dämmerungsschlacht auf der ganzen Karte: du gegen 7 Computer-Spieler, jeder für sich. Andere Spieler sind nicht nötig.\n\nSpiele alle vier Phasen einer echten Partie bis zur Entscheidungsschlacht."},
        {"itait", L"Una battaglia crepuscolare completa sull'intera mappa: tu contro 7 giocatori controllati dalla CPU, ognuno per sé. Non servono altri giocatori.\n\nGioca tutte le 4 fasi di una vera partita, fino alla battaglia finale."},
    }},
    {8020, 10121, L"Bot Match (Duo)", {
        {"en", L"A complete Dusk Battle on the full map with 7 CPU players, fought in alliances of two. No other players needed.\n\nPlay all 4 phases of a real match, up to the final battle."},
        {"porbr", L"Uma Batalha Crepuscular completa no mapa inteiro com 7 jogadores da CPU, em alianças de dois. Não precisa de outros jogadores.\n\nJogue as quatro fases de uma partida real, até a batalha final."},
        {"spa", L"Una batalla crepuscular completa en el mapa entero con 7 jugadores controlados por la CPU, en alianzas de dos. No hacen falta otros jugadores.\n\nDisputa las cuatro fases de una partida real, hasta el combate final."},
        {"fra", L"Une bataille crépusculaire complète sur toute la carte avec 7 joueurs contrôlés par l'ordinateur, en alliances de deux. Aucun autre joueur n'est nécessaire.\n\nParticipez aux quatre phases d'une vraie partie, jusqu'à l'ultime bataille."},
        {"deude", L"Eine vollständige Dämmerungsschlacht auf der ganzen Karte mit 7 Computer-Spielern, in Zweierbündnissen. Andere Spieler sind nicht nötig.\n\nSpiele alle vier Phasen einer echten Partie bis zur Entscheidungsschlacht."},
        {"itait", L"Una battaglia crepuscolare completa sull'intera mappa con 7 giocatori controllati dalla CPU, in alleanze di due. Non servono altri giocatori.\n\nGioca tutte le 4 fasi di una vera partita, fino alla battaglia finale."},
    }},
};
// the description for a game language folder (engus, porbr, spaes, frafr ...): exact, then its first 3 letters, then en
static const wchar_t *info_for(const Mission &m, const std::string &lang) {
    for (const Info &i : m.info) if (lang == i.lang) return i.text;
    for (const Info &i : m.info) if (lang.size() >= 3 && lang.substr(0, 3) == i.lang) return i.text;
    return m.info[0].text;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void put_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }
static void put_le64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> 8 * i); }

// ---- DCX ----
static bool kraken(const Bytes &dcx, uint32_t usize, uint32_t csize, Bytes &out, std::string &why) {
    out.assign((size_t)usize + SAFE_SPACE, 0);
    KrakenDecoder *dec = Kraken_Create();
    const byte *src = dcx.data() + DCX_HEAD;
    size_t src_len = csize, dst_len = usize, got = 0;
    bool ok = dec != NULL;
    while (ok && dst_len) {
        byte *base = out.data();
        int at = (int)got;
        // (a 256 KiB block with the restart flag is independent: ooz 7.0 always looks back to the output's start, so it
        // is decoded as if the output began at it, as the tester launcher's dcxkrak does)
        if ((got & 0x3FFFF) == 0 && src_len >= 2 && (src[0] & 0x0F) == 0x0C && (src[0] & 0x80) && (src[1] & 0x7F) == 6)
            base = out.data() + got, at = 0;
        if (!Kraken_DecodeStep(dec, base, at, dst_len, src, src_len) || dec->src_used <= 0 || (size_t)dec->src_used > src_len ||
            dec->dst_used <= 0 || (size_t)dec->dst_used > dst_len) {
            ok = false;
            break;
        }
        src += dec->src_used, src_len -= dec->src_used, dst_len -= dec->dst_used, got += dec->dst_used;
    }
    if (dec) Kraken_Destroy(dec);
    if (!ok || got != usize) { why = "the Kraken data could not be decoded"; return false; }
    out.resize(usize);
    return true;
}

bool un_dcx(const Bytes &dcx, Bytes &out, std::string &why) {
    if (dcx.size() < DCX_HEAD || memcmp(dcx.data(), "DCX\0", 4)) { why = "not a DCX file"; return false; }
    const uint32_t usize = be32(&dcx[0x1c]), csize = be32(&dcx[0x20]);
    if (DCX_HEAD + (size_t)csize > dcx.size() || usize > 256u << 20) { why = "DCX sizes out of range"; return false; }
    if (!memcmp(&dcx[0x28], "DFLT", 4)) {
        out.assign(usize ? usize : 1, 0);
        uLongf n = usize;
        if (uncompress(out.data(), &n, dcx.data() + DCX_HEAD, csize) != Z_OK || n != usize) { why = "the zlib data is damaged"; return false; }
        out.resize(usize);
        return true;
    }
    if (memcmp(&dcx[0x28], "KRAK", 4)) { why = "unknown DCX compression"; return false; }
    return kraken(dcx, usize, csize, out, why);
}

Bytes dcx_dflt(const Bytes &data) {
    uLongf n = compressBound((uLong)data.size());
    Bytes packed(n);
    if (compress2(packed.data(), &n, data.data(), (uLong)data.size(), 9) != Z_OK) return Bytes();
    packed.resize(n);
    Bytes h(DCX_HEAD, 0);
    memcpy(&h[0], "DCX\0", 4), put_be32(&h[4], 0x10000), put_be32(&h[8], 0x18), put_be32(&h[0xc], 0x24), put_be32(&h[0x10], 0x44),
        put_be32(&h[0x14], DCX_HEAD);
    memcpy(&h[0x18], "DCS\0", 4), put_be32(&h[0x1c], (uint32_t)data.size()), put_be32(&h[0x20], (uint32_t)n);
    memcpy(&h[0x24], "DCP\0", 4), memcpy(&h[0x28], "DFLT", 4), put_be32(&h[0x2c], 0x20), h[0x30] = 9, h[0x41] = 1, h[0x42] = 1;
    memcpy(&h[0x44], "DCA\0", 4), put_be32(&h[0x48], 8);
    h.insert(h.end(), packed.begin(), packed.end());
    return h;
}

// ---- BND4 / FMG ----
struct Entry { size_t header; int32_t id; uint64_t offset, size; };

static bool bnd_entries(const Bytes &b, std::vector<Entry> &out, std::string &why) {
    if (b.size() < 0x40 || memcmp(b.data(), "BND4", 4)) { why = "the menu text is not a BND4 archive"; return false; }
    const uint32_t count = le32(&b[0xc]);
    for (uint32_t i = 0; i < count; i++) {   // (flags, -1, size, unpacked size, offset u32, id, name offset: format 0x74)
        const size_t at = 0x40 + (size_t)i * 0x24;
        if (at + 0x24 > b.size()) { why = "BND4 entries out of range"; return false; }
        Entry e = {at, (int32_t)le32(&b[at + 0x1c]), le32(&b[at + 0x18]), le64(&b[at + 8])};
        if (e.offset + e.size > b.size()) { why = "a BND4 entry out of range"; return false; }
        out.push_back(e);
    }
    return true;
}

// an FMG (version 2) with {id: text} filled in; every id must already have a slot (BotMatch.cs FmgSet)
static bool fmg_set(const uint8_t *f, size_t n, const std::map<int, std::wstring> &texts, Bytes &out, std::string &why) {
    if (n < 0x28 || f[2] != 2) { why = "unexpected FMG version"; return false; }
    const int32_t groups = (int32_t)le32(f + 0xc), count = (int32_t)le32(f + 0x10);
    const uint64_t table = le64(f + 0x18);
    if (groups < 0 || count < 0 || 0x28 + (uint64_t)groups * 0x10 > n || table + (uint64_t)count * 8 > n) { why = "FMG tables out of range"; return false; }
    std::vector<std::wstring> strings(count);
    std::vector<bool> present(count);
    for (int32_t i = 0; i < count; i++) {
        uint64_t off = le64(f + table + i * 8ull), end = off;
        if (!off) continue;
        while (end + 1 < n && (f[end] || f[end + 1])) end += 2;
        if (end + 1 >= n) { why = "an FMG text runs past its end"; return false; }
        for (uint64_t k = off; k < end; k += 2) strings[i] += (wchar_t)(f[k] | f[k + 1] << 8);
        present[i] = true;
    }
    std::set<int> found;
    for (int32_t g = 0; g < groups; g++) {
        const uint8_t *gp = f + 0x28 + g * 0x10;
        const int32_t index = (int32_t)le32(gp), first = (int32_t)le32(gp + 4), last = (int32_t)le32(gp + 8);
        for (int64_t k = 0; k <= (int64_t)last - first; k++) {
            auto t = texts.find(first + (int)k);
            if (t == texts.end()) continue;
            if (index + k < 0 || index + k >= count) { why = "an FMG group out of range"; return false; }
            strings[index + k] = t->second, present[index + k] = true, found.insert(t->first);
        }
    }
    for (auto &t : texts)
        if (!found.count(t.first)) { why = "the menu text has no slot for text " + std::to_string(t.first); return false; }
    out.assign(f, f + table + count * 8ull);
    for (int32_t i = 0; i < count; i++) {
        if (!present[i]) { put_le64(&out[table + i * 8ull], 0); continue; }
        put_le64(&out[table + i * 8ull], out.size());
        for (wchar_t c : strings[i]) out.push_back((uint8_t)c), out.push_back((uint8_t)(c >> 8));
        out.push_back(0), out.push_back(0);
    }
    put_le32(&out[4], (uint32_t)out.size());
    return true;
}

int patch_menu_bnd(const Bytes &bnd0, const std::string &lang, Bytes &out, std::string &why) {
    std::vector<Entry> list;
    if (!bnd_entries(bnd0, list, why)) return -1;
    std::map<int32_t, Entry> by_id;
    for (const Entry &e : list)
        if (!by_id.emplace(e.id, e).second) { why = "the menu text has two files with id " + std::to_string(e.id); return -1; }
    if (!by_id.count(NAME_FMG) || !by_id.count(INFO_FMG)) return 1;   // (stub languages without the mission tables)
    Bytes bnd = bnd0;
    for (int fmg : {NAME_FMG, INFO_FMG}) {   // (each FMG rebuilt from the original, appended, its entry re-pointed)
        std::map<int, std::wstring> texts;
        for (const Mission &m : MISSIONS) texts[m.text_id] = fmg == NAME_FMG ? m.name : info_for(m, lang);
        const Entry &e = by_id[fmg];
        Bytes data;
        if (!fmg_set(bnd0.data() + e.offset, (size_t)e.size, texts, data, why)) return -1;
        while (bnd.size() % 16) bnd.push_back(0);
        put_le64(&bnd[e.header + 8], data.size()), put_le64(&bnd[e.header + 0x10], data.size()), put_le32(&bnd[e.header + 0x18], (uint32_t)bnd.size());
        bnd.insert(bnd.end(), data.begin(), data.end());
    }
    out.swap(bnd);
    return 0;
}

// ---- files ----
#ifdef _WIN32
static const wchar_t SEP = L'\\';
#else
static const wchar_t SEP = L'/';
#endif
// <dir> and rel under it: rel is written with '/' and gets this platform's separator (the Windows build joins with "\\")
static std::wstring under(const std::wstring &dir, const wchar_t *rel) {
    std::wstring out = dir;
    if (!out.empty() && out.back() != SEP && out.back() != L'/' && out.back() != L'\\') out += SEP;
    for (const wchar_t *p = rel; *p; p++) out += *p == L'/' ? SEP : *p;
    return out;
}
#ifdef _WIN32
static bool read_file(const std::wstring &path, Bytes &out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart < (256ll << 20);
    if (ok) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = out.empty() || (ReadFile(h, out.data(), (DWORD)out.size(), &got, NULL) && got == out.size());
    }
    CloseHandle(h);
    return ok;
}
static bool make_dirs(const std::wstring &dir) {
    if (dir.empty() || GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    const size_t cut = dir.find_last_of(L"\\/");
    if (cut != std::wstring::npos && cut > 2 && !make_dirs(dir.substr(0, cut))) return false;
    return CreateDirectoryW(dir.c_str(), NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}
static bool write_file(const std::wstring &path, const void *data, size_t n) {
    const size_t cut = path.find_last_of(L"\\/");
    if (cut != std::wstring::npos && !make_dirs(path.substr(0, cut))) return false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = (!n || (WriteFile(h, data, (DWORD)n, &put, NULL) && put == n)) && FlushFileBuffers(h);
    return CloseHandle(h) && ok;
}
static bool is_file(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool is_dir(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
// deletes a folder this code made, without following links out of it
static bool delete_tree(const std::wstring &dir) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName, p = dir + L"\\" + name;
            if (name == L"." || name == L"..") continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) delete_tree(p);
            else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(p.c_str());
            else SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL), DeleteFileW(p.c_str());
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    return RemoveDirectoryW(dir.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
}
static bool move_dir(const std::wstring &from, const std::wstring &to) { return MoveFileExW(from.c_str(), to.c_str(), 0) != 0; }
// the folders in dir (the game's msg\<lang>)
static std::vector<std::wstring> list_dirs(const std::wstring &dir) {
    std::vector<std::wstring> v;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(under(dir, L"*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && name != L"." && name != L"..") v.push_back(name);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    return v;
}
#else
static std::string u8(const std::wstring &w) {   // (a path or a name as UTF-8)
    std::string s;
    for (wchar_t wc : w) {
        const uint32_t c = (uint32_t)wc;
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) s += (char)(0xC0 | (c >> 6)), s += (char)(0x80 | (c & 0x3F));
        else if (c < 0x10000) s += (char)(0xE0 | (c >> 12)), s += (char)(0x80 | ((c >> 6) & 0x3F)), s += (char)(0x80 | (c & 0x3F));
        else s += (char)(0xF0 | (c >> 18)), s += (char)(0x80 | ((c >> 12) & 0x3F)), s += (char)(0x80 | ((c >> 6) & 0x3F)),
                   s += (char)(0x80 | (c & 0x3F));
    }
    return s;
}
static std::wstring wstr(const std::string &s) {   // (UTF-8 back; a byte that is not UTF-8 as itself)
    std::wstring w;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        const int n = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
        if (n && i + (size_t)n >= s.size()) { w += (wchar_t)c, i++; continue; }
        uint32_t v = n == 0 ? c : n == 1 ? (uint32_t)(c & 0x1F) : n == 2 ? (uint32_t)(c & 0x0F) : (uint32_t)(c & 0x07);
        for (int k = 1; k <= n; k++) v = v << 6 | ((unsigned char)s[i + (size_t)k] & 0x3F);
        w += (wchar_t)v, i += (size_t)n + 1;
    }
    return w;
}
static bool read_file(const std::wstring &path, Bytes &out) {
    FILE *f = fopen(u8(path).c_str(), "rb");
    if (!f) return false;
    bool ok = fseek(f, 0, SEEK_END) == 0;
    const long size = ok ? ftell(f) : -1;
    ok = ok && size >= 0 && (uint64_t)size < (256ull << 20);
    if (ok) {
        out.resize((size_t)size);
        ok = fseek(f, 0, SEEK_SET) == 0 && (out.empty() || fread(out.data(), 1, out.size(), f) == out.size());
    }
    fclose(f);
    return ok;
}
static bool make_dirs(const std::wstring &dir) {
    if (dir.empty()) return true;
    struct stat st;
    if (stat(u8(dir).c_str(), &st) == 0) return true;
    const size_t cut = dir.find_last_of(L"\\/");
    if (cut != std::wstring::npos && cut > 0 && !make_dirs(dir.substr(0, cut))) return false;
    return mkdir(u8(dir).c_str(), 0777) == 0 || errno == EEXIST;
}
static bool write_file(const std::wstring &path, const void *data, size_t n) {
    const size_t cut = path.find_last_of(L"\\/");
    if (cut != std::wstring::npos && cut > 0 && !make_dirs(path.substr(0, cut))) return false;
    FILE *f = fopen(u8(path).c_str(), "wb");
    if (!f) return false;
    const bool put = n == 0 || fwrite(data, 1, n, f) == n;
    const bool flushed = fflush(f) == 0 && fsync(fileno(f)) == 0;
    return fclose(f) == 0 && put && flushed;
}
static bool is_file(const std::wstring &p) {
    struct stat st;
    return stat(u8(p).c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
static bool is_dir(const std::wstring &p) {
    struct stat st;
    return stat(u8(p).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
// deletes a folder this code made, without following links out of it
static bool delete_tree8(const std::string &dir) {
    if (DIR *d = opendir(dir.c_str())) {
        while (const dirent *e = readdir(d)) {
            const std::string name = e->d_name;
            if (name == "." || name == "..") continue;
            const std::string p = dir + "/" + name;
            struct stat st;
            if (lstat(p.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) delete_tree8(p);
            else unlink(p.c_str());
        }
        closedir(d);
    }
    return rmdir(dir.c_str()) == 0 || errno == ENOENT;
}
static bool delete_tree(const std::wstring &dir) { return delete_tree8(u8(dir)); }
static bool move_dir(const std::wstring &from, const std::wstring &to) { return rename(u8(from).c_str(), u8(to).c_str()) == 0; }
// the folders in dir (the game's msg/<lang>)
static std::vector<std::wstring> list_dirs(const std::wstring &dir) {
    std::vector<std::wstring> v;
    if (DIR *d = opendir(u8(dir).c_str())) {
        while (const dirent *e = readdir(d)) {
            const std::string name = e->d_name;
            if (name == "." || name == "..") continue;
            struct stat st;
            if (stat((u8(dir) + "/" + name).c_str(), &st) == 0 && S_ISDIR(st.st_mode)) v.push_back(wstr(name));
        }
        closedir(d);
    }
    return v;
}
#endif

static std::string narrow(const std::wstring &w) {
    std::string s;
    for (wchar_t c : w) s += c < 0x80 ? (char)c : '?';
    return s;
}
static uint64_t fnv(const void *p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    return h;
}
static std::string hex64(uint64_t v) {
    char b[17];
    snprintf(b, sizeof b, "%016llx", (unsigned long long)v);
    return b;
}
static std::wstring sibling(const std::wstring &mod, const wchar_t *name) {
    const size_t cut = mod.find_last_of(L"\\/");
    return (cut == std::wstring::npos ? std::wstring() : mod.substr(0, cut + 1)) + name;
}

bool remove(const std::wstring &mod, std::string &why) {
    const std::wstring staging = sibling(mod, STAGING);
    if (is_dir(staging)) delete_tree(staging);
    if (!is_dir(mod)) return true;
    if (!is_file(under(mod, STAMP_FILE))) { why = "the folder " + narrow(mod) + " was not made by this launcher: left as it is"; return false; }
    if (!delete_tree(mod)) { why = "the folder " + narrow(mod) + " could not be removed"; return false; }
    return true;
}

bool install(const std::wstring &romfs, const std::wstring &mod, Result &r) {
    r = Result();
    // the game's languages: msg\<lang>\menu_nt.msgbnd.dcx, in ordinal order
    std::vector<std::wstring> langs;
    for (const std::wstring &name : list_dirs(under(romfs, L"msg")))
        if (is_file(under(romfs, (L"msg/" + name + L"/menu_nt.msgbnd.dcx").c_str()))) langs.push_back(name);
    std::sort(langs.begin(), langs.end());
    std::vector<Bytes> sources(langs.size());
    std::string sig = std::string(STAMP_VERSION) + "\n";
    for (size_t i = 0; i < langs.size(); i++) {
        if (!read_file(under(romfs, (L"msg/" + langs[i] + L"/menu_nt.msgbnd.dcx").c_str()), sources[i])) {
            r.message = "could not read the menu text of " + narrow(langs[i]);
            return false;
        }
        sig += narrow(langs[i]) + " " + std::to_string(sources[i].size()) + " " + hex64(fnv(sources[i].data(), sources[i].size())) + "\n";
    }
    if (langs.empty()) { r.message = "the game's menu text (msg\\<language>\\menu_nt.msgbnd.dcx) was not found in " + narrow(romfs); return false; }
    uint64_t h = fnv(sig.data(), sig.size());
    for (const Mission &m : MISSIONS) {
        h = fnv(m.name, wcslen(m.name) * sizeof(wchar_t), h);
        for (const Info &i : m.info) h = fnv(i.lang, strlen(i.lang), h), h = fnv(i.text, wcslen(i.text) * sizeof(wchar_t), h);
    }
    const std::string wanted = hex64(h);
    if (is_dir(mod) && !is_file(under(mod, STAMP_FILE))) {
        r.message = "the folder " + narrow(mod) + " was not made by this launcher: Bot Match text not written";
        return false;
    }
    {   // unchanged since the last build: nothing to do
        Bytes stamp, written;
        if (read_file(under(mod, STAMP_FILE), stamp) && std::string(stamp.begin(), stamp.end()).substr(0, wanted.size()) == wanted &&
            read_file(under(mod, WRITTEN_FILE), written)) {
            std::string list(written.begin(), written.end()), line;
            int listed = 0, there = 0;
            for (size_t i = 0; i <= list.size(); i++) {
                if (i < list.size() && list[i] != '\r' && list[i] != '\n') { line += list[i]; continue; }
                if (!line.empty()) {
                    listed++;
                    there += is_file(under(mod, (L"romfs/msg/" + std::wstring(line.begin(), line.end()) + L"/menu_nt.msgbnd.dcx").c_str()));
                }
                line.clear();
            }
            if (listed && listed == there) {
                r.written = listed;
                r.message = "Bot Match text up to date (" + std::to_string(listed) + " languages)";
                return true;
            }
        }
    }
    const std::wstring staging = sibling(mod, STAGING);   // ('_': host/mods.c leaves it out while it is incomplete)
    if (is_dir(staging)) delete_tree(staging);
    std::string list;
    for (size_t i = 0; i < langs.size(); i++) {
        Bytes bnd, patched, back;
        std::string why;
        if (!un_dcx(sources[i], bnd, why)) { r.message = narrow(langs[i]) + ": " + why; delete_tree(staging); return false; }
        const int rc = patch_menu_bnd(bnd, narrow(langs[i]), patched, why);
        if (rc == 1) { r.skipped++; continue; }
        if (rc < 0) { r.message = narrow(langs[i]) + ": " + why; delete_tree(staging); return false; }
        const Bytes dcx = dcx_dflt(patched);
        if (dcx.empty() || !un_dcx(dcx, back, why) || back != patched) {
            r.message = narrow(langs[i]) + ": the rebuilt menu text does not read back";
            delete_tree(staging);
            return false;
        }
        if (!write_file(under(staging, (L"romfs/msg/" + langs[i] + L"/menu_nt.msgbnd.dcx").c_str()), dcx.data(), dcx.size())) {
            r.message = "could not write into " + narrow(staging);
            delete_tree(staging);
            return false;
        }
        list += narrow(langs[i]) + "\r\n";
        r.written++;
    }
    if (!r.written) { delete_tree(staging); r.message = "no language of the game has the mission text tables"; return false; }
    const std::string stamp = wanted + "\r\n";
    if (!write_file(under(staging, STAMP_FILE), stamp.data(), stamp.size()) ||
        !write_file(under(staging, WRITTEN_FILE), list.data(), list.size())) {
        delete_tree(staging);
        r.message = "could not write into " + narrow(staging);
        return false;
    }
    if (is_dir(mod) && !delete_tree(mod)) { delete_tree(staging); r.message = "the old " + narrow(mod) + " could not be removed"; return false; }
    if (!move_dir(staging, mod)) { delete_tree(staging); r.message = "could not move the text into " + narrow(mod); return false; }
    r.rebuilt = true;
    r.message = "Bot Match text built from your game files (" + std::to_string(r.written) + " languages" +
                (r.skipped ? ", " + std::to_string(r.skipped) + " without the mission tables" : "") + ")";
    return true;
}

}  // namespace botmatch

// ---- Rust FFI: UTF-32 path code points -> std::wstring (UTF-16 on Windows, UTF-32 on POSIX), UTF-8 message out ----
static std::wstring from_cp(const uint32_t *p) {
    std::wstring w;
    for (; p && *p; p++) {
#ifdef _WIN32
        const uint32_t cp = *p;
        if (cp <= 0xffffu) {
            w += (wchar_t)cp;
        } else {
            const uint32_t v = cp - 0x10000u;
            w += (wchar_t)(0xd800u + (v >> 10));
            w += (wchar_t)(0xdc00u + (v & 0x3ffu));
        }
#else
        w += (wchar_t)*p;
#endif
    }
    return w;
}
extern "C" int ag_botmatch_install(const uint32_t *romfs, const uint32_t *mod, char *msg, size_t n) {
    botmatch::Result r;
    const bool ok = botmatch::install(from_cp(romfs), from_cp(mod), r);
    if (msg && n) snprintf(msg, n, "%s", r.message.c_str());
    return ok ? 1 : 0;
}
extern "C" int ag_botmatch_remove(const uint32_t *mod, char *why, size_t n) {
    std::string problem;
    const bool ok = botmatch::remove(from_cp(mod), problem);
    if (why && n) snprintf(why, n, "%s", problem.c_str());
    return ok ? 1 : 0;
}
