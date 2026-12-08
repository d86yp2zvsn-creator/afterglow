// (windows) svg_icon: draws branding/afterglow-sigil.svg with Windows' own Direct2D SVG support (no window, no extra
// tool) into the game's icon: a .ico with PNG images from 16 to 256 px, and a 256 px PNG (display_sdl.c's afterglow.png).
// Usage: svg_icon <in.svg> <out.ico> [<out.png>]. scripts/win_build.py builds and runs it; exit code 0 = both written.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d2d1_3.h>
#include <shlwapi.h>
#include <wincodec.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

template <class T> struct Com {   // (releases on scope exit)
    T *p = nullptr;
    ~Com() { if (p) p->Release(); }
    T **operator&() { return &p; }
    T *operator->() const { return p; }
    operator T *() const { return p; }
};

const UINT kSizes[] = {16, 20, 24, 32, 40, 48, 64, 128, 256};

bool fail(const char *what, HRESULT hr) {
    fprintf(stderr, "svg_icon: %s failed (0x%08lx)\n", what, (unsigned long)hr);
    return false;
}

// one size: the SVG drawn into a straight-alpha BGRA bitmap, encoded as PNG bytes
bool render_png(IWICImagingFactory *wic, ID2D1Factory *d2d, IStream *svg, UINT size, std::vector<uint8_t> &png) {
    HRESULT hr;
    Com<IWICBitmap> bmp;
    if (FAILED(hr = wic->CreateBitmap(size, size, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)))
        return fail("CreateBitmap", hr);
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    Com<ID2D1RenderTarget> rt;
    if (FAILED(hr = d2d->CreateWicBitmapRenderTarget(bmp, props, &rt))) return fail("CreateWicBitmapRenderTarget", hr);
    Com<ID2D1DeviceContext5> dc;
    if (FAILED(hr = rt->QueryInterface(IID_PPV_ARGS(&dc)))) return fail("ID2D1DeviceContext5 (Windows 10 1703 or newer)", hr);
    LARGE_INTEGER zero = {};
    svg->Seek(zero, STREAM_SEEK_SET, nullptr);
    Com<ID2D1SvgDocument> doc;
    if (FAILED(hr = dc->CreateSvgDocument(svg, D2D1::SizeF((FLOAT)size, (FLOAT)size), &doc)))
        return fail("CreateSvgDocument", hr);
    Com<ID2D1SvgElement> root;
    doc->GetRoot(&root);
    const D2D1_SVG_LENGTH len = {(FLOAT)size, D2D1_SVG_LENGTH_UNITS_NUMBER};   // (the file says 1024: drawn at this size)
    if (root) root->SetAttributeValue(L"width", len), root->SetAttributeValue(L"height", len);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    dc->DrawSvgDocument(doc);
    if (FAILED(hr = rt->EndDraw())) return fail("EndDraw", hr);

    Com<IWICFormatConverter> straight;   // (PNG keeps straight alpha)
    if (FAILED(hr = wic->CreateFormatConverter(&straight)) ||
        FAILED(hr = straight->Initialize(bmp, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                         WICBitmapPaletteTypeCustom)))
        return fail("format conversion", hr);
    Com<IStream> mem;
    if (FAILED(hr = CreateStreamOnHGlobal(nullptr, TRUE, &mem))) return fail("CreateStreamOnHGlobal", hr);
    Com<IWICBitmapEncoder> enc;
    Com<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) ||
        FAILED(hr = enc->Initialize(mem, WICBitmapEncoderNoCache)) || FAILED(hr = enc->CreateNewFrame(&frame, nullptr)) ||
        FAILED(hr = frame->Initialize(nullptr)) || FAILED(hr = frame->SetSize(size, size)) ||
        FAILED(hr = frame->SetPixelFormat(&fmt)) || FAILED(hr = frame->WriteSource(straight, nullptr)) ||
        FAILED(hr = frame->Commit()) || FAILED(hr = enc->Commit()))
        return fail("PNG encoding", hr);
    if (!IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA)) return fail("PNG pixel format", E_UNEXPECTED);
    ULARGE_INTEGER end = {};
    mem->Seek(zero, STREAM_SEEK_CUR, &end);
    HGLOBAL h = nullptr;
    if (FAILED(hr = GetHGlobalFromStream(mem, &h))) return fail("GetHGlobalFromStream", hr);
    const uint8_t *bytes = (const uint8_t *)GlobalLock(h);
    if (!bytes) return fail("GlobalLock", E_FAIL);
    png.assign(bytes, bytes + end.QuadPart);
    GlobalUnlock(h);
    return !png.empty();
}

bool write_file(const wchar_t *path, const std::vector<uint8_t> &data) {   // (beside it first, then moved into place)
    const std::wstring tmp = std::wstring(path) + L".tmp";
    FILE *f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return fail("opening the output", HRESULT_FROM_WIN32(GetLastError()));
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    if (fclose(f) != 0 || !ok) return DeleteFileW(tmp.c_str()), fail("writing the output", E_FAIL);
    if (!MoveFileExW(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING)) return fail("MoveFileExW", HRESULT_FROM_WIN32(GetLastError()));
    return true;
}

void put16(std::vector<uint8_t> &v, unsigned x) { v.push_back((uint8_t)x), v.push_back((uint8_t)(x >> 8)); }
void put32(std::vector<uint8_t> &v, uint32_t x) { put16(v, x & 0xffff), put16(v, x >> 16); }

}  // namespace

int wmain(int argc, wchar_t **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: svg_icon <in.svg> <out.ico> [<out.png>]\n");
        return 2;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
    int rc = 1;
    {
        HRESULT hr;
        Com<IWICImagingFactory> wic;
        Com<ID2D1Factory> d2d;
        Com<IStream> svg;
        if (FAILED(hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
            fail("WIC", hr);
        else if (FAILED(hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d)))
            fail("D2D1CreateFactory", hr);
        else if (FAILED(hr = SHCreateStreamOnFileEx(argv[1], STGM_READ | STGM_SHARE_DENY_WRITE, 0, FALSE, nullptr, &svg)))
            fail("opening the SVG", hr);
        else {
            const size_t n = sizeof kSizes / sizeof kSizes[0];
            std::vector<std::vector<uint8_t>> pngs(n);
            bool ok = true;
            for (size_t i = 0; i < n && ok; i++) ok = render_png(wic, d2d, svg, kSizes[i], pngs[i]);
            if (ok) {   // ICONDIR, one ICONDIRENTRY per size (0 = 256), then the PNGs
                std::vector<uint8_t> ico;
                put16(ico, 0), put16(ico, 1), put16(ico, (unsigned)n);
                uint32_t at = (uint32_t)(6 + 16 * n);
                for (size_t i = 0; i < n; i++) {
                    ico.push_back((uint8_t)(kSizes[i] & 0xff)), ico.push_back((uint8_t)(kSizes[i] & 0xff));
                    ico.push_back(0), ico.push_back(0);
                    put16(ico, 1), put16(ico, 32), put32(ico, (uint32_t)pngs[i].size()), put32(ico, at);
                    at += (uint32_t)pngs[i].size();
                }
                for (const auto &p : pngs) ico.insert(ico.end(), p.begin(), p.end());
                ok = write_file(argv[2], ico) && (argc < 4 || write_file(argv[3], pngs[n - 1]));
            }
            if (ok) rc = 0;
        }
    }
    CoUninitialize();
    return rc;
}
