// (afterglow) "Collect my logs": see collect_logs.h. A plain ZIP (deflate through zlib, no ZIP64), written in one pass; each
// entry's sizes and CRC go into its header afterwards.
#include "collect_logs.h"

#include <stdint.h>
#include <string.h>
#include <zlib.h>

namespace collect {

namespace {

const uint64_t ZIP_MAX = 0xF0000000ull;   // (no ZIP64: the zip and every entry stay below 4 GB, with room for the directory)

struct Out {
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t at = 0;
    bool ok = true;
    void put(const void *p, size_t n) {
        DWORD done = 0;
        if (ok && n) ok = WriteFile(h, p, (DWORD)n, &done, NULL) && done == n;
        at += n;
    }
    void u16(unsigned v) {
        const unsigned char b[2] = {(unsigned char)v, (unsigned char)(v >> 8)};
        put(b, 2);
    }
    void u32(uint32_t v) {
        const unsigned char b[4] = {(unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16), (unsigned char)(v >> 24)};
        put(b, 4);
    }
    bool seek(uint64_t to) {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)to;
        return ok = ok && SetFilePointerEx(h, li, NULL, FILE_BEGIN);
    }
};

struct Written {
    std::string name;
    uint32_t crc = 0, csize = 0, usize = 0, offset = 0;
    uint16_t time = 0, date = 0;
};

void dos_time(FILETIME ft, uint16_t &t, uint16_t &d) {
    FILETIME local;
    SYSTEMTIME s;
    if (!FileTimeToLocalFileTime(&ft, &local) || !FileTimeToSystemTime(&local, &s) || s.wYear < 1980)
        s = SYSTEMTIME{1980, 1, 0, 1, 0, 0, 0, 0};
    t = (uint16_t)(s.wHour << 11 | s.wMinute << 5 | s.wSecond / 2);
    d = (uint16_t)((s.wYear - 1980) << 9 | s.wMonth << 5 | s.wDay);
}

struct Deflate {   // (one entry's data: CRC and both sizes as it goes)
    z_stream z = {};
    Out &o;
    uLong crc = crc32(0L, Z_NULL, 0);
    uint64_t in = 0, out = 0;
    bool ok;
    explicit Deflate(Out &to) : o(to) { ok = deflateInit2(&z, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK; }
    ~Deflate() { deflateEnd(&z); }
    void feed(const std::string &s, bool finish) {
        if (!ok) return;
        crc = crc32(crc, (const Bytef *)s.data(), (uInt)s.size());
        in += s.size();
        z.next_in = (Bytef *)s.data(), z.avail_in = (uInt)s.size();
        unsigned char buf[65536];
        for (;;) {
            z.next_out = buf, z.avail_out = sizeof buf;
            const int rc = deflate(&z, finish ? Z_FINISH : Z_NO_FLUSH);
            if (rc == Z_STREAM_ERROR) { ok = false; return; }
            o.put(buf, sizeof buf - z.avail_out);
            out += sizeof buf - z.avail_out;
            if (finish ? rc == Z_STREAM_END : z.avail_out != 0) return;
        }
    }
};

// one entry; false: left out (a missing file), or too big for a zip without ZIP64 (then nothing of it stays)
bool entry(Out &o, const Entry &e, const gamelog::Redact &r, unsigned long long max_bytes, Written &w, bool &too_big) {
    HANDLE f = INVALID_HANDLE_VALUE;
    FILETIME ft;
    LARGE_INTEGER size = {};
    if (!e.path.empty()) {
        f = CreateFileW(e.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                        FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (f == INVALID_HANDLE_VALUE) return false;
        if (!GetFileSizeEx(f, &size) || !GetFileTime(f, NULL, NULL, &ft)) { CloseHandle(f); return false; }
    } else {
        GetSystemTimeAsFileTime(&ft);
    }
    w.name = e.name, w.offset = (uint32_t)o.at;
    dos_time(ft, w.time, w.date);
    o.u32(0x04034b50), o.u16(20), o.u16(0x0800), o.u16(8), o.u16(w.time), o.u16(w.date);   // (0x0800: the name is UTF-8)
    o.u32(0), o.u32(0), o.u32(0), o.u16((unsigned)e.name.size()), o.u16(0);   // (CRC and sizes: below, when known)
    o.put(e.name.data(), e.name.size());
    Deflate d(o);
    if (e.path.empty()) d.feed(e.text, true);
    else {
        bool skip_line = false;   // (a file cut to its end starts at a whole line)
        if ((unsigned long long)size.QuadPart > max_bytes) {
            LARGE_INTEGER from;
            from.QuadPart = size.QuadPart - (LONGLONG)max_bytes;
            SetFilePointerEx(f, from, NULL, FILE_BEGIN);
            skip_line = true;
            d.feed("[launcher] this file has " + std::to_string(size.QuadPart >> 20) + " MB: only its last " +
                   std::to_string(max_bytes >> 20) + " MB are here\r\n", false);
        }
        gamelog::Lines lines;
        std::string buf(1 << 20, '\0');
        DWORD n = 0;
        while (d.ok && o.ok && o.at < ZIP_MAX && d.in < ZIP_MAX && ReadFile(f, &buf[0], (DWORD)buf.size(), &n, NULL) && n) {
            size_t at = 0;
            if (skip_line) {
                const char *nl = (const char *)memchr(buf.data(), '\n', n);
                if (!nl) continue;
                at = nl - buf.data() + 1, skip_line = false;
            }
            d.feed(lines.feed(r, buf.data() + at, n - at, false), false);
        }
        d.feed(lines.feed(r, NULL, 0, true), true);
        CloseHandle(f);
    }
    if (!o.ok) return false;   // (a write failed: the zip is given up)
    if (!d.ok || o.at >= ZIP_MAX || d.in >= ZIP_MAX) {   // (too big for this zip: back to where the entry began)
        too_big = d.ok;
        o.at = w.offset;
        if (o.seek(w.offset)) SetEndOfFile(o.h);
        return false;
    }
    w.crc = (uint32_t)d.crc, w.csize = (uint32_t)d.out, w.usize = (uint32_t)d.in;
    const uint64_t end = o.at;
    o.seek(w.offset + 14);
    o.u32(w.crc), o.u32(w.csize), o.u32(w.usize);
    o.seek(end);
    o.at = end;
    return o.ok;
}

}  // namespace

bool write_zip(const std::wstring &zip, const std::vector<Entry> &entries, const gamelog::Redact &r, unsigned long long max_bytes,
               Result &res) {
    const std::wstring part = zip + L".part";
    Out o;
    o.h = CreateFileW(part.c_str(), GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (o.h == INVALID_HANDLE_VALUE) {
        res.problem = "the zip could not be made (Windows error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    std::vector<Written> done;
    for (const Entry &e : entries) {
        Written w;
        bool too_big = false;
        if (entry(o, e, r, max_bytes, w, too_big)) done.push_back(w), res.put.push_back(e.name);
        else if (too_big) res.problem = "the zip reached its size limit: " + e.name + " and the files after it are left out";
        if (too_big || !o.ok) break;
    }
    const uint64_t cd = o.at;
    for (const Written &w : done) {
        o.u32(0x02014b50), o.u16(20), o.u16(20), o.u16(0x0800), o.u16(8), o.u16(w.time), o.u16(w.date);
        o.u32(w.crc), o.u32(w.csize), o.u32(w.usize), o.u16((unsigned)w.name.size()), o.u16(0), o.u16(0), o.u16(0);
        o.u16(1), o.u32(0), o.u32(w.offset);   // (1: a text file)
        o.put(w.name.data(), w.name.size());
    }
    const uint64_t cd_size = o.at - cd;
    o.u32(0x06054b50), o.u16(0), o.u16(0), o.u16((unsigned)done.size()), o.u16((unsigned)done.size());
    o.u32((uint32_t)cd_size), o.u32((uint32_t)cd), o.u16(0);
    const bool ok = o.ok;
    const DWORD err = GetLastError();
    CloseHandle(o.h);
    if (!ok || !MoveFileExW(part.c_str(), zip.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        res.problem = "the zip could not be written (Windows error " + std::to_string(ok ? GetLastError() : err) + ")";
        DeleteFileW(part.c_str());
        res.put.clear();
        return false;
    }
    return true;
}

}  // namespace collect
