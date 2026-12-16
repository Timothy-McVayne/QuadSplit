// QuadSplit: one tray program. Configures the Virtual Display Driver (monitor count and size in
// vdd_settings.xml, enable/restart, arrangement), then captures the virtual monitors with Windows
// Graphics Capture and draws them 1:1 as a cols x rows grid in a fullscreen topmost window on the
// physical monitor. Draws the mouse pointer itself (capture has no cursor).
// Usage: QuadSplit.exe [on | off | --grid CxR | --install-driver | --uninstall-driver | --list | --selftest]
// Exit: tray menu, Ctrl+Alt+Q, or "QuadSplit.exe off".
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
// From d3dkmthk.h (exported by gdi32); declared here because that header needs kernel-mode types.
extern "C" LONG APIENTRY D3DKMTSetProcessSchedulingPriorityClass(HANDLE process, int priorityClass);
#include <dxgi1_3.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <shellapi.h>
#include <initguid.h>
#include <devguid.h>

using namespace winrt;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;

#define IDC_ARROW_W MAKEINTRESOURCEW(32512)
struct Mon { HMONITOR h; std::wstring name; RECT rc; RECT work; bool primary; };

// Pending repaint area (cell-local pixels; empty = nothing pending). With FLIP_SEQUENTIAL and 2 buffers the back
// buffer holds the frame from two presents ago, so each draw repaints what changed over the last two intervals.
// That needs no buffer index (D3D11 always reports 0) and stays right if a present is skipped.
struct DirtyTracker {
    RECT cur{}, prev{};
    void Add(const RECT& a) { UnionRect(&cur, &cur, &a); }
    RECT Take() { RECT t; UnionRect(&t, &cur, &prev); prev = cur; cur = {}; return t; }
};
// A rect in target coordinates, intersected with the cell at (cx,cy) of size cw x ch, as cell-local coordinates.
static RECT ToCell(const RECT& p, int cx, int cy, int cw, int ch) {
    RECT cell{cx, cy, cx + cw, cy + ch}, x;
    if (!IntersectRect(&x, &p, &cell)) return {};
    return {x.left - cx, x.top - cy, x.right - cx, x.bottom - cy};
}

// True when one rect contains the whole w x h frame.
static bool CoversWhole(const std::vector<RECT>& v, LONG w, LONG h) {
    for (auto& r : v) if (r.left <= 0 && r.top <= 0 && r.right >= w && r.bottom >= h) return true;
    return false;
}

struct Src {
    Mon mon{};
    GraphicsCaptureItem item{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession session{nullptr};
    int cx{}, cy{}; // top-left of this source's cell in the target
    winrt::event_token token{};
    Direct3D11CaptureFrame frame{nullptr}; // the latest frame, held (not copied) until the next one replaces it
    com_ptr<ID3D11Texture2D> ftex;         // its texture
    DirtyTracker dirty;
    bool rar = false;       // session reports ReportAndRender: only the dirty rects of a frame hold valid pixels
    com_ptr<ID3D11Texture2D> tex; // rar only: persistent full copy, built from the valid rects of each partial frame
    bool texStale = false;  // the held frame (ftex) is newer than tex
    winrt::Windows::Graphics::SizeInt32 sz{}; // size of ftex / tex
};

static std::mutex g_mtx; // guards the immediate context, textures and Src::size
static com_ptr<ID3D11Device> g_dev;
static com_ptr<ID3D11DeviceContext> g_ctx;
static IDirect3DDevice g_winrtDev{nullptr};
static HWND g_hwnd;
static std::vector<Mon> g_mons;
enum Stop { Relayout = 1, TurnOff = 2 };
static std::atomic<int> g_req; // set by the tray thread, polled by the compositor
struct Phys { std::wstring name; int w = 0, h = 0, hz = 0; std::wstring path, fname; POINT pos{}; };
static std::wstring g_targetPath; // saved monitorDevicePath, empty = largest
static std::atomic<int> g_inflight; // FrameArrived handlers currently running
static HANDLE g_dirty; // auto-reset; set when any source delivers a new frame
static Phys g_phys;
static std::vector<std::wstring> g_virt; // virtual display names, sorted by display number
static const wchar_t kVddName[] = L"Virtual Display Driver";
static const wchar_t kXml[] = L"C:\\VirtualDisplayDriver\\vdd_settings.xml";
static const wchar_t kTrayCls[] = L"QuadSplitTray";
static std::vector<Src> g_src;
static Mon g_target;
static RECT g_clip;
static RECT g_ptrRect[2]; // pointer rects of the last two draws, newest first, target coords

static BOOL CALLBACK EnumMon(HMONITOR h, HDC, LPRECT, LPARAM) {
    MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
    GetMonitorInfoW(h, &mi);
    g_mons.push_back({h, mi.szDevice, mi.rcMonitor, mi.rcWork, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
    return TRUE;
}

static void PrintMons() {
    for (auto& m : g_mons)
        wprintf(L"%s  (%ld,%ld)-(%ld,%ld)  %ldx%ld%s\n", m.name.c_str(), m.rc.left, m.rc.top, m.rc.right, m.rc.bottom,
                m.rc.right - m.rc.left, m.rc.bottom - m.rc.top, m.primary ? L"  primary" : L"");
}

// Normal mode does no GPU work: it holds the frame and records what changed.
// ReportAndRender: pixels outside a frame's dirty rects are stale, so a whole frame is held (zero copies), but a partial
// one is merged rect by rect into the persistent s.tex. Those copies run on the capture thread with g_ctx under g_mtx,
// like the original per-frame copy did.
static void OnFrame(Src& s, Direct3D11CaptureFramePool const& pool) {
    auto frame = pool.TryGetNextFrame();
    if (!frame) return;
    auto cs = frame.ContentSize();
    auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    com_ptr<ID3D11Texture2D> tex;
    check_hresult(access->GetInterface(guid_of<ID3D11Texture2D>(), tex.put_void()));
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    std::vector<RECT> rects; bool threw = false;
    try { for (auto const& r : frame.DirtyRegions()) rects.push_back({r.X, r.Y, r.X + r.Width, r.Y + r.Height}); } catch (...) { threw = true; }
    if (s.rar && !threw && rects.empty()) { frame.Close(); return; } // nothing was rendered into this buffer
    bool held = true;
    {
        std::lock_guard lk(g_mtx);
        const bool sizeChg = s.sz.Width != (int)d.Width || s.sz.Height != (int)d.Height;
        const bool whole = threw || sizeChg || (s.rar ? (!s.ftex && !s.tex) || CoversWhole(rects, d.Width, d.Height) : rects.empty() || !s.ftex);
        s.sz = {(int)d.Width, (int)d.Height};
        if (whole || !s.rar) {
            if (whole) s.dirty.Add({0, 0, (LONG)d.Width, (LONG)d.Height});
            else for (auto& r : rects) s.dirty.Add(r);
            if (s.frame) s.frame.Close(); // returns the old buffer to the pool
            s.frame = frame; s.ftex = tex;
            s.texStale = true;
        } else {
            D3D11_TEXTURE2D_DESC td{}; if (s.tex) s.tex->GetDesc(&td);
            if (!s.tex || td.Width != d.Width || td.Height != d.Height) {
                D3D11_TEXTURE2D_DESC nd = d; nd.BindFlags = 0; nd.MiscFlags = 0; nd.CPUAccessFlags = 0; nd.Usage = D3D11_USAGE_DEFAULT;
                s.tex = nullptr;
                check_hresult(g_dev->CreateTexture2D(&nd, nullptr, s.tex.put()));
                s.texStale = true;
            }
            if (s.texStale && s.ftex) g_ctx->CopyResource(s.tex.get(), s.ftex.get());
            s.texStale = false;
            for (auto r : rects) { // each rect on its own: the pixels between them are stale
                r.left = std::max<LONG>(r.left, 0); r.top = std::max<LONG>(r.top, 0);
                r.right = std::min<LONG>(r.right, d.Width); r.bottom = std::min<LONG>(r.bottom, d.Height);
                if (IsRectEmpty(&r)) continue;
                D3D11_BOX box{(UINT)r.left, (UINT)r.top, 0, (UINT)r.right, (UINT)r.bottom, 1};
                g_ctx->CopySubresourceRegion(s.tex.get(), 0, r.left, r.top, 0, tex.get(), 0, &box);
                s.dirty.Add(r);
            }
            if (s.frame) { s.frame.Close(); s.frame = nullptr; }
            s.ftex = nullptr;
            held = false;
        }
    }
    if (!held) frame.Close(); // after the copies are queued
    SetEvent(g_dirty);
    // Pool buffers keep the old size until recreated. 3 buffers: we hold one, WGC always has a free one.
    if (cs.Width != s.sz.Width || cs.Height != s.sz.Height)
        pool.Recreate(g_winrtDev, DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, cs);
}

// ---- pointer drawing ----
#define IDC_IBEAM_W MAKEINTRESOURCEW(32513)
static const char kShader[] = R"(
cbuffer C : register(b0) { float4 rect; float2 target; float2 pad; };
Texture2D t : register(t0);
SamplerState s : register(s0);
struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    V o; o.uv = float2(id & 1, id >> 1);
    float2 px = rect.xy + o.uv * rect.zw;
    o.p = float4(px.x / target.x * 2 - 1, 1 - px.y / target.y * 2, 0, 1);
    return o;
}
float4 ps(V i) : SV_Target { return t.Sample(s, i.uv); }
)";

static com_ptr<ID3D11VertexShader> g_vs;
static com_ptr<ID3D11PixelShader> g_ps;
static com_ptr<ID3D11Buffer> g_cb;
static com_ptr<ID3D11SamplerState> g_samp;
static com_ptr<ID3D11BlendState> g_blendColor, g_blendInvert;

static com_ptr<ID3DBlob> Compile(const char* entry, const char* target) {
    com_ptr<ID3DBlob> code, err;
    HRESULT hr = D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, code.put(), err.put());
    if (FAILED(hr)) {
        if (err) fprintf(stderr, "shader error: %s\n", (const char*)err->GetBufferPointer());
        check_hresult(hr);
    }
    return code;
}

static void InitGfx() {
    auto vb = Compile("vs", "vs_5_0"), pb = Compile("ps", "ps_5_0");
    check_hresult(g_dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, g_vs.put()));
    check_hresult(g_dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, g_ps.put()));
    D3D11_BUFFER_DESC bd{32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    check_hresult(g_dev->CreateBuffer(&bd, nullptr, g_cb.put()));
    D3D11_SAMPLER_DESC sm{}; sm.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; // exact at 1:1, smooth when DPI-scaled
    sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sm.MaxLOD = D3D11_FLOAT32_MAX;
    check_hresult(g_dev->CreateSamplerState(&sm, g_samp.put()));
    D3D11_BLEND_DESC b{};
    auto& rt = b.RenderTarget[0];
    rt.BlendEnable = TRUE; rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD; rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE; rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    check_hresult(g_dev->CreateBlendState(&b, g_blendColor.put()));
    rt.SrcBlend = D3D11_BLEND_INV_DEST_COLOR; rt.DestBlend = D3D11_BLEND_INV_SRC_COLOR;
    rt.SrcBlendAlpha = D3D11_BLEND_ZERO; rt.DestBlendAlpha = D3D11_BLEND_ONE;
    check_hresult(g_dev->CreateBlendState(&b, g_blendInvert.put()));
}

struct CurTex {
    HCURSOR hc{}; int w{}, h{}, hx{}, hy{}; bool mono{}; int inv{};
    com_ptr<ID3D11ShaderResourceView> color, invert;
};

static bool ReadBits(HBITMAP bmp, int w, int h, std::vector<uint32_t>& out) {
    BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    out.assign((size_t)w * h, 0);
    HDC dc = GetDC(nullptr);
    int r = GetDIBits(dc, bmp, 0, h, out.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    return r == h;
}

static com_ptr<ID3D11ShaderResourceView> MakeSrv(const std::vector<uint32_t>& px, int w, int h) {
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{px.data(), (UINT)w * 4};
    com_ptr<ID3D11Texture2D> tex; com_ptr<ID3D11ShaderResourceView> srv;
    check_hresult(g_dev->CreateTexture2D(&d, &sd, tex.put()));
    check_hresult(g_dev->CreateShaderResourceView(tex.get(), nullptr, srv.put()));
    return srv;
}

// shortcut: animated cursors show one frame, animate via DrawIconEx istepIfAniCur if it bothers the user
static bool BuildCursor(HCURSOR hc, CurTex& c) {
    c = CurTex{}; c.hc = hc;
    ICONINFO ii{};
    if (!hc || !GetIconInfo(hc, &ii)) return false;
    bool ok = false;
    BITMAP bm{};
    std::vector<uint32_t> px, inv;
    c.hx = (int)ii.xHotspot; c.hy = (int)ii.yHotspot; c.mono = !ii.hbmColor;
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm)) {
        c.w = bm.bmWidth; c.h = bm.bmHeight;
        ok = ReadBits(ii.hbmColor, c.w, c.h, px);
        if (ok) {
            bool anyAlpha = false;
            for (auto p : px) if (p >> 24) { anyAlpha = true; break; }
            std::vector<uint32_t> mask;
            if (!anyAlpha) { ok = ReadBits(ii.hbmMask, c.w, c.h, mask); inv.assign(px.size(), 0); } // AND bit 0 -> opaque
            for (size_t i = 0; ok && i < px.size(); i++) {
                // No alpha, AND=1 and a non-black color means XOR with the screen (the text I-beam does this).
                if (!anyAlpha && (mask[i] & 0xFF) && (px[i] & 0xFFFFFF)) { inv[i] = 0xFF000000 | px[i]; c.inv++; px[i] = 0; continue; }
                uint32_t p = px[i], a = anyAlpha ? p >> 24 : ((mask[i] & 0xFF) ? 0 : 255);
                uint32_t r = ((p >> 16) & 0xFF) * a / 255, g = ((p >> 8) & 0xFF) * a / 255, b = (p & 0xFF) * a / 255;
                px[i] = a << 24 | r << 16 | g << 8 | b;
            }
        }
    } else if (!ii.hbmColor && GetObjectW(ii.hbmMask, sizeof(bm), &bm)) {
        c.w = bm.bmWidth; c.h = bm.bmHeight / 2;
        std::vector<uint32_t> m;
        ok = ReadBits(ii.hbmMask, c.w, c.h * 2, m);
        px.assign((size_t)c.w * c.h, 0); inv.assign(px.size(), 0);
        for (size_t i = 0; ok && i < px.size(); i++) {
            bool a = m[i] & 0xFF, x = m[i + px.size()] & 0xFF;
            if (!a) px[i] = x ? 0xFFFFFFFF : 0xFF000000;
            else if (x) { inv[i] = 0xFFFFFFFF; c.inv++; }
        }
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (!ok || c.w <= 0 || c.h <= 0) { c.w = c.h = 0; return false; }
    c.color = MakeSrv(px, c.w, c.h);
    if (c.inv) c.invert = MakeSrv(inv, c.w, c.h);
    return true;
}

static CurTex g_cur;

// Caller holds g_mtx. Draws the pointer into rtv (tw x th); returns the rect it covers (target coords, empty if none).
static RECT DrawPointer(ID3D11RenderTargetView* rtv, int tw, int th) {
    CURSORINFO ci{}; ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING)) return RECT{};
    POINT p; if (!GetPhysicalCursorPos(&p)) return RECT{};
    size_t q = 0;
    for (; q < g_src.size(); q++) if (PtInRect(&g_src[q].mon.rc, p)) break;
    if (q == g_src.size()) return RECT{};
    if (ci.hCursor != g_cur.hc) BuildCursor(ci.hCursor, g_cur);
    if (!g_cur.color) return RECT{};
    const RECT& rc = g_src[q].mon.rc;
    // The cursor bitmap is at system DPI (the 4K panel's scale); Windows shows it at each monitor's DPI.
    UINT dx = 0, dy = 0; float k = 1;
    if (SUCCEEDED(GetDpiForMonitor(g_src[q].mon.h, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx) k = dx / (float)GetDpiForSystem();
    float cb[8] = {(float)(g_src[q].cx + (p.x - rc.left)) - floorf(g_cur.hx * k), (float)(g_src[q].cy + (p.y - rc.top)) - floorf(g_cur.hy * k),
                   floorf(g_cur.w * k + 0.5f), floorf(g_cur.h * k + 0.5f), (float)tw, (float)th, 0, 0};
    g_ctx->UpdateSubresource(g_cb.get(), 0, nullptr, cb, 0, 0);
    D3D11_VIEWPORT vp{0, 0, (float)tw, (float)th, 0, 1};
    ID3D11RenderTargetView* r = rtv; ID3D11Buffer* b = g_cb.get(); ID3D11SamplerState* s = g_samp.get();
    g_ctx->OMSetRenderTargets(1, &r, nullptr);
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_ctx->VSSetShader(g_vs.get(), nullptr, 0); g_ctx->PSSetShader(g_ps.get(), nullptr, 0);
    g_ctx->VSSetConstantBuffers(0, 1, &b); g_ctx->PSSetSamplers(0, 1, &s);
    const float bf[4]{};
    ID3D11ShaderResourceView* v = g_cur.color.get();
    g_ctx->PSSetShaderResources(0, 1, &v);
    g_ctx->OMSetBlendState(g_blendColor.get(), bf, 0xFFFFFFFF);
    g_ctx->Draw(4, 0);
    if (g_cur.invert) {
        v = g_cur.invert.get();
        g_ctx->PSSetShaderResources(0, 1, &v);
        g_ctx->OMSetBlendState(g_blendInvert.get(), bf, 0xFFFFFFFF);
        g_ctx->Draw(4, 0);
    }
    ID3D11ShaderResourceView* none = nullptr; g_ctx->PSSetShaderResources(0, 1, &none);
    RECT pr{std::max(0, (int)floorf(cb[0])), std::max(0, (int)floorf(cb[1])), std::min(tw, (int)ceilf(cb[0] + cb[2])), std::min(th, (int)ceilf(cb[1] + cb[3]))};
    if (IsRectEmpty(&pr)) pr = {};
    return pr;
}

// ---- pure helpers (shared with the self-test) ----
// New positions for the other physical displays (same order as `others`), then the target last.
// They keep their place relative to the grid anchor; the target goes right of everything.
std::vector<POINT> PlaceOthers(POINT anchor, const std::vector<RECT>& others, int gw) {
    std::vector<POINT> v; long right = gw;
    for (auto& r : others) { v.push_back({r.left - anchor.x, r.top - anchor.y}); right = std::max<long>(right, r.right - anchor.x); }
    v.push_back({right, 0});
    return v;
}

// Positions of all displays after making display `primary` the origin.
std::vector<POINT> Rebase(std::vector<POINT> pos, size_t primary) {
    POINT o = pos[primary];
    for (auto& p : pos) { p.x -= o.x; p.y -= o.y; }
    return pos;
}

static bool Valid(int c, int r, int w, int h) {
    return c >= 1 && c <= 4 && r >= 1 && r <= 4 && c * r >= 2 && w % c == 0 && h % r == 0;
}

// A layout: a unit grid (uc x ur) and screens in those units. Screen 0 is the one at (0,0), the primary.
struct Scr { int x, y, w, h; };
struct Layout { std::wstring key, label; int uc, ur; std::vector<Scr> s; };

static Layout Grid(int c, int r) {
    Layout l{std::to_wstring(c) + L"x" + std::to_wstring(r), std::to_wstring(c) + L" across \u00d7 " + std::to_wstring(r) + L" down", c, r, {}};
    for (int i = 0; i < c * r; i++) l.s.push_back({i % c, i / c, 1, 1});
    return l;
}
static const std::vector<Layout>& Presets() {
    static const std::vector<Layout> v = {Grid(2, 1), Grid(1, 2), Grid(3, 1), Grid(2, 2), Grid(3, 2), Grid(4, 2),
        {L"2+1", L"2 on top, 1 wide below", 2, 2, {{0, 0, 1, 1}, {1, 0, 1, 1}, {0, 1, 2, 1}}},
        {L"1+2", L"1 wide on top, 2 below", 2, 2, {{0, 0, 2, 1}, {0, 1, 1, 1}, {1, 1, 1, 1}}}};
    return v;
}
static bool KnownKey(const std::wstring& key) {
    for (auto& l : Presets()) if (l.key == key) return true;
    int c = 0, r = 0; return swscanf_s(key.c_str(), L"%dx%d", &c, &r) == 2 && Valid(c, r, 0, 0);
}
static Layout FindLayout(const std::wstring& key) {
    for (auto& l : Presets()) if (l.key == key) return l;
    int c = 0, r = 0;
    return swscanf_s(key.c_str(), L"%dx%d", &c, &r) == 2 && Valid(c, r, 0, 0) ? Grid(c, r) : Grid(2, 2);
}
static bool LayoutOk(const Layout& l, int w, int h) { return w % l.uc == 0 && h % l.ur == 0; }

// Pixel rects of the screens within a W x H target, origin (0,0).
std::vector<RECT> LayoutRects(const Layout& l, int W, int H) {
    std::vector<RECT> v; int u = W / l.uc, k = H / l.ur;
    for (auto& s : l.s) v.push_back({s.x * u, s.y * k, (s.x + s.w) * u, (s.y + s.h) * k});
    return v;
}
// The main display: the largest screen; ties go to the earliest (screen 0 is top-left).
int MainScreen(const std::vector<RECT>& rs) {
    int m = 0;
    auto area = [](const RECT& r) { return (long long)(r.right - r.left) * (r.bottom - r.top); };
    for (int i = 1; i < (int)rs.size(); i++) if (area(rs[i]) > area(rs[m])) m = i;
    return m;
}
static std::vector<SIZE> DistinctSizes(const std::vector<RECT>& rs) {
    std::vector<SIZE> v;
    for (auto& r : rs) {
        SIZE z{r.right - r.left, r.bottom - r.top};
        if (std::none_of(v.begin(), v.end(), [&](const SIZE& q) { return q.cx == z.cx && q.cy == z.cy; })) v.push_back(z);
    }
    return v;
}

std::string PatchVddXml(std::string x, int count, const std::vector<SIZE>& sizes, int hz, const std::string& gpu) {
    const std::string nl = x.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    size_t c = x.find("<count>", x.find("<monitors>")), ce = x.find("</count>", c);
    if (c != std::string::npos && ce != std::string::npos) x.replace(c + 7, ce - c - 7, std::to_string(count));
    if (!gpu.empty()) {
        size_t g = x.find("<friendlyname>", x.find("<gpu>")), ge = x.find("</friendlyname>", g);
        if (g != std::string::npos && ge != std::string::npos) x.replace(g + 14, ge - g - 14, gpu); // shortcut: no XML escaping, GPU names have no & < >
    }
    size_t a = x.find("<resolutions>"), b = x.find("</resolutions>", a);
    if (a != std::string::npos && b != std::string::npos) {
        std::string body = "<resolutions>" + nl;
        for (auto& z : sizes)
            body += "        <resolution>" + nl + "            <width>" + std::to_string(z.cx) + "</width>" + nl +
                    "            <height>" + std::to_string(z.cy) + "</height>" + nl +
                    "            <refresh_rate>" + std::to_string(hz) + "</refresh_rate>" + nl + "        </resolution>" + nl;
        x.replace(a, b + 14 - a, body + "    </resolutions>");
    }
    return x;
}

static std::wstring ExeDir() {
    wchar_t p[MAX_PATH]{}; GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s = p; return s.substr(0, s.find_last_of(L'\\') + 1);
}
static std::wstring IniPath() { return ExeDir() + L"QuadSplit.ini"; }
static std::mutex g_layMtx; // the tray thread reads the layout while Configure reloads it
static Layout g_layout = Grid(2, 2);
static Layout g_active; // the layout Configure arranged; main thread only
static Layout CurLayout() { std::lock_guard lk(g_layMtx); return g_layout; }
static void LoadLayout() {
    wchar_t k[64]{}; GetPrivateProfileStringW(L"layout", L"layout", L"", k, 64, IniPath().c_str());
    std::wstring key = k;
    if (key.empty()) { // older ini: cols/rows
        int c = GetPrivateProfileIntW(L"layout", L"cols", 0, IniPath().c_str()), r = GetPrivateProfileIntW(L"layout", L"rows", 0, IniPath().c_str());
        key = std::to_wstring(c) + L"x" + std::to_wstring(r);
    }
    { std::lock_guard lk(g_layMtx); g_layout = FindLayout(key); }
    wchar_t b[512]{}; GetPrivateProfileStringW(L"layout", L"target", L"", b, 512, IniPath().c_str()); g_targetPath = b;
}
static void SaveLayout(const std::wstring& key) {
    WritePrivateProfileStringW(L"layout", L"layout", key.c_str(), IniPath().c_str());
    std::lock_guard lk(g_layMtx); g_layout = FindLayout(key);
}
static void Err(const std::wstring& m) { MessageBoxW(nullptr, m.c_str(), L"QuadSplit", MB_OK | MB_ICONERROR | MB_TOPMOST); }

static int SelfTest() {
    int fails = 0;
    auto chk = [&](const wchar_t* n, bool ok) { wprintf(L"%s: %s\n", ok ? L"PASS" : L"FAIL", n); fails += !ok; };
    auto count = [](const std::string& s, const char* sub) { int n = 0; for (size_t p = 0; (p = s.find(sub, p)) != std::string::npos; p++) n++; return n; };
    check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, g_dev.put(), nullptr, g_ctx.put()));
    InitGfx();
    chk(L"shaders compile", true);
    struct { const wchar_t* n; LPCWSTR id; } cs[] = {{L"IDC_ARROW cursor", IDC_ARROW_W}, {L"IDC_IBEAM cursor", IDC_IBEAM_W}};
    for (auto& c : cs) { CurTex t; chk(c.n, BuildCursor(LoadCursorW(nullptr, c.id), t)); }

    const std::string sample = "<gpu><friendlyname>old</friendlyname></gpu><monitors><count>4</count></monitors><resolutions>"
        "<resolution><width>1</width><height>2</height><refresh_rate>3</refresh_rate></resolution>"
        "<resolution><width>4</width><height>5</height><refresh_rate>6</refresh_rate></resolution>"
        "<resolution><width>7</width><height>8</height><refresh_rate>9</refresh_rate></resolution></resolutions>";
    std::string p1 = PatchVddXml(sample, 6, {{1280, 1080}}, 120, "GPU One");
    chk(L"PatchVddXml count 6, one 1280x1080@120", p1.find("<count>6</count>") != std::string::npos && p1.find("<friendlyname>GPU One</friendlyname>") != std::string::npos && count(p1, "<resolution>") == 1 &&
        p1.find("<width>1280</width>") != std::string::npos && p1.find("<height>1080</height>") != std::string::npos &&
        p1.find("<refresh_rate>120</refresh_rate>") != std::string::npos);
    chk(L"PatchVddXml idempotent", PatchVddXml(p1, 6, {{1280, 1080}}, 120, "GPU One") == p1);
    std::string p2 = PatchVddXml(sample, 3, {{1920, 1080}, {3840, 1080}}, 120, "GPU One");
    chk(L"PatchVddXml two sizes, idempotent", count(p2, "<resolution>") == 2 && p2.find("<width>1920</width>") != std::string::npos &&
        p2.find("<width>3840</width>") != std::string::npos && p2.find("<count>3</count>") != std::string::npos &&
        PatchVddXml(p2, 3, {{1920, 1080}, {3840, 1080}}, 120, "GPU One") == p2);
    auto lr = LayoutRects(FindLayout(L"2+1"), 3840, 2160);
    chk(L"LayoutRects 2+1 on 3840x2160", lr.size() == 3 && lr[0].left == 0 && lr[0].top == 0 && lr[0].right == 1920 && lr[0].bottom == 1080 &&
        lr[1].left == 1920 && lr[1].top == 0 && lr[1].right == 3840 && lr[1].bottom == 1080 &&
        lr[2].left == 0 && lr[2].top == 1080 && lr[2].right == 3840 && lr[2].bottom == 2160);
    chk(L"MainScreen: wide screen in 2+1, top-left in 2x2", MainScreen(lr) == 2 && MainScreen(LayoutRects(FindLayout(L"2x2"), 3840, 2160)) == 0);
    std::ifstream f(kXml, std::ios::binary);
    std::string real((std::istreambuf_iterator<char>(f)), {});
    size_t rs = real.find("<resolutions>"); // patch to the file's own current values (the tray changes them)
    size_t gp = real.find("<friendlyname>", real.find("<gpu>")), gpe = real.find("</friendlyname>", gp);
    std::string gn = gp == std::string::npos || gpe == std::string::npos ? "" : real.substr(gp + 14, gpe - gp - 14);
    auto num = [&](const char* tag, size_t from) { size_t q = real.find(tag, from); return q == std::string::npos ? 0 : atoi(real.c_str() + q + strlen(tag)); };
    DirtyTracker dt; const RECT dr{10, 10, 50, 50}; dt.Add(dr);
    RECT t1 = dt.Take(), t2 = dt.Take(), t3 = dt.Take();
    chk(L"DirtyTracker: a change is repainted in the next two draws, then not", EqualRect(&t1, &dr) && EqualRect(&t2, &dr) && IsRectEmpty(&t3));
    std::vector<RECT> w1{{0, 0, 1920, 1080}}, w2{{0, 0, 1920, 1079}}, w3{{0, 0, 100, 100}, {0, 0, 1920, 1080}};
    chk(L"CoversWhole: full rect yes, one row short no, any covering rect yes", CoversWhole(w1, 1920, 1080) && !CoversWhole(w2, 1920, 1080) && CoversWhole(w3, 1920, 1080));
    RECT c1 = ToCell({100, 50, 150, 90}, 80, 40, 100, 100), c2 = ToCell({60, 30, 100, 60}, 80, 40, 100, 100), c3 = ToCell({0, 0, 10, 10}, 80, 40, 100, 100);
    chk(L"ToCell: pointer rect to cell-local coords", c1.left == 20 && c1.top == 10 && c1.right == 70 && c1.bottom == 50 &&
        c2.left == 0 && c2.top == 0 && c2.right == 20 && c2.bottom == 20 && IsRectEmpty(&c3));
    auto po = PlaceOthers({0, 0}, {{-1920, 0, 0, 1080}}, 3840);
    chk(L"PlaceOthers: other stays (-1920,0), target (3840,0)", po.size() == 2 && po[0].x == -1920 && po[0].y == 0 && po[1].x == 3840 && po[1].y == 0);
    auto rb = Rebase({{0, 0}, {1920, 0}}, 1);
    chk(L"Rebase: second display primary gives (-1920,0) and (0,0)", rb[0].x == -1920 && rb[0].y == 0 && rb[1].x == 0 && rb[1].y == 0);
    std::vector<SIZE> rsz; // every resolution in the file, then re-patch with them
    size_t re = real.find("</resolutions>", rs);
    for (size_t q = real.find("<resolution>", rs); q != std::string::npos && q < re; q = real.find("<resolution>", q + 1)) rsz.push_back({num("<width>", q), num("<height>", q)});
    chk(L"real vdd_settings.xml unchanged by patch to current values", !real.empty() && PatchVddXml(real, num("<count>", real.find("<monitors>")), rsz, num("<refresh_rate>", rs), gn) == real);
    return fails ? 1 : 0;
}

// ---- driver and display configuration ----
// Finds the driver's device. Returns the open device set (caller destroys it) and fills d, or INVALID_HANDLE_VALUE.
static HDEVINFO OpenVdd(SP_DEVINFO_DATA& d) {
    HDEVINFO h = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
    d = {sizeof(d)};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(h, i, &d); i++) {
        wchar_t buf[1024]{};
        if (!SetupDiGetDeviceRegistryPropertyW(h, &d, SPDRP_HARDWAREID, nullptr, (PBYTE)buf, sizeof(buf) - 2 * sizeof(wchar_t), nullptr)) continue;
        for (wchar_t* s = buf; *s; s += wcslen(s) + 1) if (!_wcsicmp(s, L"root\\mttvdd")) return h;
    }
    SetupDiDestroyDeviceInfoList(h);
    return INVALID_HANDLE_VALUE;
}

static bool VddDisabled() {
    SP_DEVINFO_DATA d; HDEVINFO h = OpenVdd(d);
    if (h == INVALID_HANDLE_VALUE) return false;
    ULONG st = 0, pb = 0; CM_Get_DevNode_Status(&st, &pb, d.DevInst, 0);
    SetupDiDestroyDeviceInfoList(h);
    return (st & DN_HAS_PROBLEM) && pb == CM_PROB_DISABLED;
}

// state: DICS_ENABLE, DICS_DISABLE or DICS_PROPCHANGE (restart), via the class installer like Device Manager.
static DWORD g_vddErr; // last VddChange failure: ERROR_NOT_FOUND, ERROR_SUCCESS_REBOOT_REQUIRED or a Win32 code
static bool VddChange(DWORD state) {
    SP_DEVINFO_DATA d; HDEVINFO h = OpenVdd(d);
    if (h == INVALID_HANDLE_VALUE) { g_vddErr = ERROR_NOT_FOUND; return false; }
    SP_PROPCHANGE_PARAMS p{};
    p.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER); p.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
    p.StateChange = state; p.Scope = DICS_FLAG_GLOBAL; p.HwProfile = 0;
    bool ok = SetupDiSetClassInstallParamsW(h, &d, &p.ClassInstallHeader, sizeof(p)) && SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, h, &d);
    g_vddErr = ok ? 0 : GetLastError();
    if (ok) {
        SP_DEVINSTALL_PARAMS_W ip{sizeof(ip)};
        if (SetupDiGetDeviceInstallParamsW(h, &d, &ip) && (ip.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART))) { g_vddErr = ERROR_SUCCESS_REBOOT_REQUIRED; ok = false; }
    }
    SetupDiDestroyDeviceInfoList(h);
    return ok;
}

static void VddErr(const wchar_t* what) {
    Err(g_vddErr == ERROR_NOT_FOUND ? L"Virtual Display Driver (root\\mttvdd) not found. Run QuadSplit.exe --install-driver." :
        g_vddErr == ERROR_SUCCESS_REBOOT_REQUIRED ? L"Windows says a restart is needed to change the virtual display driver." :
        std::wstring(what) + L" failed, error " + std::to_wstring(g_vddErr));
}

static std::vector<std::wstring> ListVirt() {
    std::vector<std::wstring> v;
    DISPLAY_DEVICEW d{sizeof(d)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &d, 0); i++) if (!wcscmp(d.DeviceString, kVddName)) v.push_back(d.DeviceName);
    auto num = [](const std::wstring& s) { return _wtoi(s.c_str() + s.find(L"DISPLAY") + 7); };
    std::sort(v.begin(), v.end(), [&](auto& a, auto& b) { return num(a) < num(b); });
    return v;
}

// After the driver is disabled: make the saved main display primary again.
static void TurnOffNow() {
    if (!VddChange(DICS_DISABLE)) VddErr(L"Disabling the driver");
    for (int t = 0; t < 40 && !ListVirt().empty(); t++) Sleep(250);
    wchar_t want[64]{}; GetPrivateProfileStringW(L"restore", L"primary", L"", want, 64, IniPath().c_str());
    std::vector<std::wstring> names; std::vector<POINT> pos; int pi = -1; bool isPrimary = false;
    DISPLAY_DEVICEW d{sizeof(d)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &d, 0); i++) {
        DEVMODEW dm{}; dm.dmSize = sizeof(dm);
        if (!(d.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) || !EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) continue;
        if (*want && !wcscmp(d.DeviceName, want)) { pi = (int)names.size(); isPrimary = (d.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0; }
        names.push_back(d.DeviceName); pos.push_back({dm.dmPosition.x, dm.dmPosition.y});
    }
    if (pi < 0 || isPrimary) return;
    auto np = Rebase(pos, pi);
    for (size_t k = 0; k < names.size(); k++) {
        DEVMODEW dm{}; dm.dmSize = sizeof(dm); dm.dmFields = DM_POSITION; dm.dmPosition.x = np[k].x; dm.dmPosition.y = np[k].y;
        LONG r = ChangeDisplaySettingsExW(names[k].c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET | ((int)k == pi ? CDS_SET_PRIMARY : 0), nullptr);
        if (r != DISP_CHANGE_SUCCESSFUL) { Err(names[k] + L": restoring the main display failed, code " + std::to_wstring(r)); return; }
    }
    LONG r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL) Err(L"Restoring the main display failed, code " + std::to_wstring(r));
}

// Active physical (non-virtual) displays, via the display config API.
static std::vector<Phys> ListPhys() {
    std::vector<Phys> v; auto virt = ListVirt();
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return v;
    std::vector<DISPLAYCONFIG_PATH_INFO> p(np); std::vector<DISPLAYCONFIG_MODE_INFO> m(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, p.data(), &nm, m.data(), nullptr) != ERROR_SUCCESS) return v;
    for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME s{}; s.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, (UINT32)sizeof(s), p[i].sourceInfo.adapterId, p[i].sourceInfo.id};
        DISPLAYCONFIG_TARGET_DEVICE_NAME t{}; t.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, (UINT32)sizeof(t), p[i].targetInfo.adapterId, p[i].targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&s.header) || DisplayConfigGetDeviceInfo(&t.header)) continue;
        if (std::find(virt.begin(), virt.end(), s.viewGdiDeviceName) != virt.end()) continue;
        DEVMODEW dm{}; dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsW(s.viewGdiDeviceName, ENUM_CURRENT_SETTINGS, &dm)) continue;
        v.push_back({s.viewGdiDeviceName, (int)dm.dmPelsWidth, (int)dm.dmPelsHeight, (int)dm.dmDisplayFrequency,
                     t.monitorDevicePath, t.monitorFriendlyDeviceName, {dm.dmPosition.x, dm.dmPosition.y}});
    }
    return v;
}

// The GPU that drives the monitor with this GDI name, or null.
static com_ptr<IDXGIAdapter1> AdapterFor(const std::wstring& gdi) {
    com_ptr<IDXGIFactory1> f; check_hresult(CreateDXGIFactory1(guid_of<IDXGIFactory1>(), f.put_void()));
    for (UINT a = 0;; a++) {
        com_ptr<IDXGIAdapter1> ad; if (f->EnumAdapters1(a, ad.put()) == DXGI_ERROR_NOT_FOUND) return nullptr;
        for (UINT o = 0;; o++) {
            com_ptr<IDXGIOutput> out; if (ad->EnumOutputs(o, out.put()) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od; out->GetDesc(&od);
            if (gdi == od.DeviceName) return ad;
        }
    }
}

static bool VddInstalled() {
    SP_DEVINFO_DATA d; HDEVINFO h = OpenVdd(d);
    if (h == INVALID_HANDLE_VALUE) return false;
    SetupDiDestroyDeviceInfoList(h);
    return true;
}

// Devcon-style install of the bundled driver in <exe dir>\driver.
static bool InstallDriver() {
    const std::wstring inf = ExeDir() + L"driver\\MttVDD.inf";
    if (GetFileAttributesW(inf.c_str()) == INVALID_FILE_ATTRIBUTES) { Err(L"The driver folder is missing next to QuadSplit.exe (driver\\MttVDD.inf)."); return false; }
    if (GetFileAttributesW(kXml) == INVALID_FILE_ATTRIBUTES) { // the driver reads this when it starts
        CreateDirectoryW(L"C:\\VirtualDisplayDriver", nullptr);
        if (!CopyFileW((ExeDir() + L"driver\\vdd_settings.xml").c_str(), kXml, TRUE)) { Err(L"Cannot copy driver\\vdd_settings.xml, error " + std::to_wstring(GetLastError())); return false; }
    }
    HDEVINFO h = INVALID_HANDLE_VALUE; SP_DEVINFO_DATA d{sizeof(d)}; bool created = false;
    auto fail = [&](const wchar_t* what) {
        DWORD e = GetLastError();
        if (created) SetupDiCallClassInstaller(DIF_REMOVE, h, &d); // leave no half-installed device
        if (h != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(h);
        Err(std::wstring(what) + L" failed, error " + std::to_wstring(e));
        return false;
    };
    if (!VddInstalled()) {
        GUID g; wchar_t cls[MAX_CLASS_NAME_LEN]{};
        if (!SetupDiGetINFClassW(inf.c_str(), &g, cls, MAX_CLASS_NAME_LEN, nullptr)) return fail(L"Reading the driver INF");
        h = SetupDiCreateDeviceInfoList(&g, nullptr);
        if (h == INVALID_HANDLE_VALUE || !SetupDiCreateDeviceInfoW(h, cls, &g, nullptr, nullptr, DICD_GENERATE_ID, &d)) return fail(L"Creating the device");
        if (!SetupDiSetDeviceRegistryPropertyW(h, &d, SPDRP_HARDWAREID, (const BYTE*)L"Root\\MttVDD\0", sizeof(L"Root\\MttVDD\0"))) return fail(L"Setting the hardware id");
        if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, h, &d)) return fail(L"Registering the device");
        created = true;
    }
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, L"Root\\MttVDD", inf.c_str(), INSTALLFLAG_FORCE, &reboot)) return fail(L"Installing the driver");
    if (h != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(h);
    if (reboot) { Err(L"Windows says a restart is needed to change the virtual display driver."); return false; }
    return true;
}

static void UninstallDriver() {
    if (HWND t = FindWindowW(kTrayCls, nullptr)) { // quad mode off first
        PostMessageW(t, WM_APP + 1, 0, 0);
        for (int i = 0; i < 40 && IsWindow(t); i++) Sleep(250);
    }
    std::wstring res; int removed = 0;
    SP_DEVINFO_DATA d;
    for (HDEVINFO h; (h = OpenVdd(d)) != INVALID_HANDLE_VALUE;) {
        bool ok = SetupDiCallClassInstaller(DIF_REMOVE, h, &d); DWORD e = GetLastError();
        SetupDiDestroyDeviceInfoList(h);
        if (!ok) { res += L"Removing the device failed, error " + std::to_wstring(e) + L". "; break; }
        removed++;
    }
    res += std::to_wstring(removed) + L" device(s) removed. ";
    const std::wstring inf = ExeDir() + L"driver\\MttVDD.inf";
    BOOL reboot = FALSE;
    if (GetFileAttributesW(inf.c_str()) == INVALID_FILE_ATTRIBUTES) res += L"driver\\MttVDD.inf is missing, so the driver package was not removed.";
    else if (DiUninstallDriverW(nullptr, inf.c_str(), 0, &reboot)) res += reboot ? L"Driver package removed. A restart is needed." : L"Driver package removed.";
    else res += L"Removing the driver package failed, error " + std::to_wstring(GetLastError()) + L".";
    MessageBoxW(nullptr, res.c_str(), L"QuadSplit", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
}

// Returns false after showing an error.
static bool Configure() {
    LoadLayout();
    // 1. physical target: the saved monitor if connected, else the largest
    auto phys = ListPhys();
    if (phys.empty()) { Err(L"No physical display found."); return false; }
    auto it = std::find_if(phys.begin(), phys.end(), [](const Phys& q) { return !g_targetPath.empty() && q.path == g_targetPath; });
    if (it == phys.end()) it = std::max_element(phys.begin(), phys.end(), [](const Phys& x, const Phys& y) { return x.w * x.h < y.w * y.h; });
    Phys best = *it;
    std::vector<Phys> others;
    for (auto& q : phys) if (&q != &*it) others.push_back(q);
    g_active = CurLayout();
    if (!LayoutOk(g_active, best.w, best.h)) {
        Err(L"Layout \"" + g_active.label + L"\" does not divide " + std::to_wstring(best.w) + L"x" +
            std::to_wstring(best.h) + L". Run QuadSplit.exe --grid 2x2."); return false;
    }
    const auto rects = LayoutRects(g_active, best.w, best.h);
    g_phys = best;
    // grid anchor: where the virtual displays are now, else where the target is
    POINT anchor = best.pos; bool have = false;
    DISPLAY_DEVICEW vd{sizeof(vd)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &vd, 0); i++) {
        DEVMODEW dm{}; dm.dmSize = sizeof(dm);
        if (wcscmp(vd.DeviceString, kVddName) || !(vd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
            !EnumDisplaySettingsW(vd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) continue;
        if (!have) { anchor = {dm.dmPosition.x, dm.dmPosition.y}; have = true; }
        else { anchor.x = std::min<long>(anchor.x, dm.dmPosition.x); anchor.y = std::min<long>(anchor.y, dm.dmPosition.y); }
    }
    // Remember the main display for Turn off whenever it is a physical one (a virtual primary means we arranged it).
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &vd, 0); i++)
        if ((vd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) && wcscmp(vd.DeviceString, kVddName))
            WritePrivateProfileStringW(L"restore", L"primary", vd.DeviceName, IniPath().c_str());
    const int n = (int)rects.size();

    // 2. driver settings
    std::string xml;
    { std::ifstream f(kXml, std::ios::binary); xml.assign(std::istreambuf_iterator<char>(f), {}); }
    if (xml.empty()) { Err(std::wstring(L"Cannot read ") + kXml + L". Run QuadSplit.exe --install-driver."); return false; }
    std::string gpu; // the GPU that drives the target monitor
    if (auto ad = AdapterFor(best.name)) {
        DXGI_ADAPTER_DESC1 dsc{}; ad->GetDesc1(&dsc);
        char b[256]{}; WideCharToMultiByte(CP_UTF8, 0, dsc.Description, -1, b, sizeof(b), nullptr, nullptr); gpu = b;
    }
    // Virtual screens at twice the panel's rate (up to 240): their clocks drift against the panel's, and at equal
    // rates that drift makes frames repeat or drop. At 2x there is always a fresh frame for each panel refresh.
    const int vhz = best.hz * 2 <= 240 ? best.hz * 2 : best.hz;
    std::string patched = PatchVddXml(xml, n, DistinctSizes(rects), vhz, gpu);
    bool changed = patched != xml;
    if (changed) {
        std::ofstream f(kXml, std::ios::binary | std::ios::trunc);
        f.write(patched.data(), patched.size()); f.flush();
        if (!f) { Err(std::wstring(L"Cannot write ") + kXml); return false; }
    }

    // 3. driver: enabling a disabled device loads the new settings; an enabled one needs a restart if they changed
    bool dis = VddDisabled();
    // Disable + enable fully reloads the driver and its settings file (the driver's docs advise this); an in-place restart may not.
    // Also restart when the running count is wrong (e.g. an earlier restart failed after the file was written).
    bool restart = !dis && (changed || ListVirt().size() != (size_t)n);
    if (restart && !VddChange(DICS_DISABLE)) { VddErr(L"Restarting the driver"); return false; }
    if ((dis || restart) && !VddChange(DICS_ENABLE)) { VddErr(L"Enabling the driver"); return false; }

    // 4. wait for exactly n virtual displays
    for (int t = 0; t < 60 && (g_virt = ListVirt()).size() != (size_t)n; t++) Sleep(250);
    if (g_virt.size() != (size_t)n) { Err(L"Timed out waiting for " + std::to_wstring(n) + L" virtual displays."); return false; }

    // 5. arrange
    auto apply = [](const std::wstring& name, DEVMODEW& dm, DWORD fl) {
        LONG r = ChangeDisplaySettingsExW(name.c_str(), &dm, nullptr, fl, nullptr);
        if (r != DISP_CHANGE_SUCCESSFUL) Err(name + L": display change failed, code " + std::to_wstring(r));
        return r == DISP_CHANGE_SUCCESSFUL;
    };
    // The largest screen is the main display; Windows needs the main display at (0,0), so shift everything by its corner.
    const int m = MainScreen(rects);
    const POINT P{rects[m].left, rects[m].top};
    // Stage the new main display first: Windows rejects moving the current main display off (0,0) until another is primary.
    for (int k = 0; k < n; k++) {
        const int i = k == 0 ? m : (k <= m ? k - 1 : k);
        DEVMODEW dm{}; dm.dmSize = sizeof(dm);
        dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
        const RECT& rc = rects[i]; dm.dmPosition.x = rc.left - P.x; dm.dmPosition.y = rc.top - P.y; dm.dmPelsWidth = rc.right - rc.left; dm.dmPelsHeight = rc.bottom - rc.top; dm.dmDisplayFrequency = vhz;
        if (!apply(g_virt[i], dm, CDS_UPDATEREGISTRY | CDS_NORESET | (i == m ? CDS_SET_PRIMARY : 0))) return false;
    }
    std::vector<RECT> orc;
    for (auto& o : others) orc.push_back({o.pos.x, o.pos.y, o.pos.x + o.w, o.pos.y + o.h});
    auto np = PlaceOthers(anchor, orc, best.w);
    others.push_back(best); // target last, matching np
    for (size_t k = 0; k < others.size(); k++) {
        DEVMODEW pm{}; pm.dmSize = sizeof(pm); pm.dmFields = DM_POSITION; pm.dmPosition.x = np[k].x - P.x; pm.dmPosition.y = np[k].y - P.y;
        if (!apply(others[k].name, pm, CDS_UPDATEREGISTRY | CDS_NORESET)) return false;
    }
    LONG r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL) { Err(L"Applying display layout failed, code " + std::to_wstring(r)); return false; }

    // 6. settle, re-enumerate
    Sleep(1000);
    g_mons.clear();
    EnumDisplayMonitors(nullptr, nullptr, EnumMon, 0);
    return true;
}


struct EnumCtx { RECT dest; };

static BOOL CALLBACK EnumWin(HWND w, LPARAM lp) {
    if (w == g_hwnd || !IsWindowVisible(w)) return TRUE;
    DWORD cloaked = 0;
    DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked || (GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    // Desktop and taskbar windows span or belong to every monitor; never move them.
    wchar_t cls[64]{}; GetClassNameW(w, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcsncmp(cls, L"Shell_", 6)) return TRUE;
    if (MonitorFromWindow(w, MONITOR_DEFAULTTONULL) != g_target.h) return TRUE;
    auto& e = *(EnumCtx*)lp;
    if (IsZoomed(w)) ShowWindow(w, SW_RESTORE);
    SetWindowPos(w, nullptr, e.dest.left, e.dest.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    return TRUE;
}


static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_TIMER) {
        ClipCursor(&g_clip);
        // Re-raise only when a visible window above ours overlaps it: an unneeded z-order change can make DWM
        // drop out of direct flip for a frame, which shows up as a hitch every timer tick.
        RECT me, o, x; GetWindowRect(h, &me);
        for (HWND a = GetWindow(h, GW_HWNDPREV); a; a = GetWindow(a, GW_HWNDPREV))
            if (IsWindowVisible(a) && GetWindowRect(a, &o) && IntersectRect(&x, &me, &o)) {
                SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); break;
            }
        EnumCtx e{{g_src[0].mon.work.left, g_src[0].mon.work.top, 0, 0}};
        EnumWindows(EnumWin, (LPARAM)&e);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static Stop RunCompositor() {
    const Mon* t = nullptr;
    std::vector<Mon> srcs;
    for (auto& m : g_mons) {
        if (m.name == g_phys.name) t = &m;
        else if (std::find(g_virt.begin(), g_virt.end(), m.name) != g_virt.end()) srcs.push_back(m);
    }
    if (!t || srcs.size() != g_active.s.size()) {
        Err(L"Expected the physical display and " + std::to_wstring(g_active.s.size()) + L" virtual monitors, found " + std::to_wstring(srcs.size()) + L" virtual."); return TurnOff;
    }
    g_target = *t;
    std::sort(srcs.begin(), srcs.end(), [](const Mon& a, const Mon& b) {
        return a.rc.top != b.rc.top ? a.rc.top < b.rc.top : a.rc.left < b.rc.left; });
    const int tw = t->rc.right - t->rc.left, th = t->rc.bottom - t->rc.top;
    long minL = LONG_MAX, minT = LONG_MAX;
    for (auto& s : srcs) { minL = std::min(minL, s.rc.left); minT = std::min(minT, s.rc.top); }
    g_clip = {}; // everything except the target, so other physical monitors stay reachable
    for (auto& m : g_mons) if (m.h != t->h) UnionRect(&g_clip, &g_clip, &m.rc);

    g_src.resize(srcs.size()); // no reallocation until teardown: handlers hold Src references
    for (size_t i = 0; i < srcs.size(); i++) {
        int cx = srcs[i].rc.left - minL, cy = srcs[i].rc.top - minT;
        if (cx + (srcs[i].rc.right - srcs[i].rc.left) > tw || cy + (srcs[i].rc.bottom - srcs[i].rc.top) > th) { g_src.clear(); Err(L"Virtual monitor " + srcs[i].name + L" is outside the target."); return TurnOff; }
        g_src[i].mon = srcs[i]; g_src[i].cx = cx; g_src[i].cy = cy;
    }

    WNDCLASSW wc{}; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"QuadSplit"; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW_W);
    RegisterClassW(&wc); // fails harmlessly on re-run
    g_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, wc.lpszClassName,
        L"QuadSplit", WS_POPUP, t->rc.left, t->rc.top, tw, th, nullptr, nullptr, wc.hInstance, nullptr);
    // Taskbar thumbnail Peek hides every other window, which would black out the whole grid.
    BOOL noPeek = TRUE; DwmSetWindowAttribute(g_hwnd, DWMWA_EXCLUDED_FROM_PEEK, &noPeek, sizeof(noPeek));

    // Render on the GPU that drives the target monitor (this PC also has an iGPU), else default.
    auto tAd = AdapterFor(t->name);
    check_hresult(D3D11CreateDevice(tAd.get(), tAd ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, g_dev.put(), nullptr, g_ctx.put()));
    auto dxgiDev = g_dev.as<IDXGIDevice>();
    // Default lets DXGI queue 3 frames (~25 ms at 120 Hz); 1 keeps us at most one frame behind.
    g_dev.as<IDXGIDevice1>()->SetMaximumFrameLatency(1);
    // A game can keep the GPU ~100% busy; our few copies must run ahead of it or frames reach the screen late.
    dxgiDev->SetGPUThreadPriority(7); // needs admin, which QuadSplit always has
    D3DKMTSetProcessSchedulingPriorityClass(GetCurrentProcess(), 4 /* D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH */);
    InitGfx();
    com_ptr<IDXGIAdapter> adapter; check_hresult(dxgiDev->GetAdapter(adapter.put()));
    com_ptr<IDXGIFactory2> factory; check_hresult(adapter->GetParent(guid_of<IDXGIFactory2>(), factory.put_void()));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = tw; sd.Height = th; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; // buffers keep their contents, so only changes are copied
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    com_ptr<IDXGISwapChain1> sc1;
    check_hresult(factory->CreateSwapChainForHwnd(g_dev.get(), g_hwnd, &sd, nullptr, nullptr, sc1.put()));
    auto sc = sc1.as<IDXGISwapChain2>();
    check_hresult(sc->SetMaximumFrameLatency(1));
    HANDLE frameWait = sc->GetFrameLatencyWaitableObject();
    com_ptr<ID3D11Texture2D> bb; check_hresult(sc->GetBuffer(0, guid_of<ID3D11Texture2D>(), bb.put_void()));
    com_ptr<ID3D11RenderTargetView> rtv; check_hresult(g_dev->CreateRenderTargetView(bb.get(), nullptr, rtv.put()));

    com_ptr<::IInspectable> insp;
    check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.get(), insp.put()));
    g_winrtDev = insp.as<IDirect3DDevice>();

    g_ptrRect[0] = g_ptrRect[1] = {};
    g_dirty = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto interop = get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    for (auto& s : g_src) {
        check_hresult(interop->CreateForMonitor(s.mon.h, guid_of<GraphicsCaptureItem>(), put_abi(s.item)));
        s.pool = Direct3D11CaptureFramePool::CreateFreeThreaded(g_winrtDev, DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, s.item.Size());
        s.token = s.pool.FrameArrived([&s](Direct3D11CaptureFramePool const& p, winrt::Windows::Foundation::IInspectable const&) {
            g_inflight++;
            struct G { ~G() { g_inflight--; } } g;
            try { OnFrame(s, p); } catch (...) {}
        });
        s.session = s.pool.CreateCaptureSession(s.item);
        s.session.IsCursorCaptureEnabled(false);
        // Win11 24H2+; else whole frames. ReportAndRender renders only the dirty rects, which lets games be held without copies.
        try { s.session.DirtyRegionMode(GraphicsCaptureDirtyRegionMode::ReportAndRender); }
        catch (...) { try { s.session.DirtyRegionMode(GraphicsCaptureDirtyRegionMode::ReportOnly); } catch (...) {} }
        try { s.rar = s.session.DirtyRegionMode() == GraphicsCaptureDirtyRegionMode::ReportAndRender; } catch (...) {}
        try { s.session.IsBorderRequired(false); } catch (...) {} // needs Win11 / borderless-capture access
        // Ask for every frame instead of the default throttled rate (Win11 24H2+).
        try { s.session.MinUpdateInterval(std::chrono::milliseconds(1)); } catch (...) {}
        s.session.StartCapture();
    }

    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    SetTimer(g_hwnd, 1, 500, nullptr);
    // Raw mouse input wakes the loop on every move, even though our window never has focus.
    RAWINPUTDEVICE rid{0x01, 0x02, RIDEV_INPUTSINK, g_hwnd};
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    // Draw only when a source has a new frame or the pointer changed; an idle desktop costs nothing.
    POINT lastPos{LONG_MIN, LONG_MIN}; HCURSOR lastCur = nullptr; bool lastShow = false;
    bool shown = false; // has a present succeeded yet
    auto pointerState = [](POINT& p, HCURSOR& c, bool& show) {
        CURSORINFO ci{}; ci.cbSize = sizeof(ci);
        show = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING); c = ci.hCursor;
        if (!GetPhysicalCursorPos(&p)) p = {LONG_MIN, LONG_MIN};
    };
    while (!g_req) {
        bool dirty = MsgWaitForMultipleObjects(1, &g_dirty, FALSE, 1000, QS_ALLINPUT) == WAIT_OBJECT_0;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        POINT p; HCURSOR c; bool show;
        pointerState(p, c, show);
        if (!dirty && p.x == lastPos.x && p.y == lastPos.y && c == lastCur && show == lastShow) continue;

        WaitForSingleObject(frameWait, 100); // pace to the display, so the pointer is sampled as late as possible
        {
            std::lock_guard lk(g_mtx);
            bool covered = true; // back buffers start undefined: clear and repaint everything only if a cell would show garbage
            for (auto& s : g_src) covered = covered && (s.ftex || s.tex) && s.sz.Width >= s.mon.rc.right - s.mon.rc.left && s.sz.Height >= s.mon.rc.bottom - s.mon.rc.top;
            if (!covered) { const float black[4]{}; g_ctx->ClearRenderTargetView(rtv.get(), black); }
            std::vector<RECT> pres; // changed areas for Present1, target coords
            auto add = [&](const RECT& r) { if (!IsRectEmpty(&r)) pres.push_back(r); };
            for (auto& s : g_src) {
                ID3D11Texture2D* src = s.ftex ? s.ftex.get() : s.tex.get();
                if (!src) continue; // no frame yet: keeps its pending dirty
                const int mw = s.mon.rc.right - s.mon.rc.left, mh = s.mon.rc.bottom - s.mon.rc.top;
                const RECT clip{0, 0, std::min({(int)s.sz.Width, mw, tw - s.cx}), std::min({(int)s.sz.Height, mh, th - s.cy})};
                RECT area = s.dirty.Take();
                if (!covered) area = clip;
                else for (auto& old : g_ptrRect) { RECT pc = ToCell(old, s.cx, s.cy, mw, mh); UnionRect(&area, &area, &pc); } // erase the last two pointers
                IntersectRect(&area, &area, &clip);
                if (IsRectEmpty(&area)) continue;
                D3D11_BOX box{(UINT)area.left, (UINT)area.top, 0, (UINT)area.right, (UINT)area.bottom, 1};
                g_ctx->CopySubresourceRegion(bb.get(), 0, (UINT)(s.cx + area.left), (UINT)(s.cy + area.top), 0, src, 0, &box);
                add({s.cx + area.left, s.cy + area.top, s.cx + area.right, s.cy + area.bottom});
            }
            add(g_ptrRect[0]); add(g_ptrRect[1]);
            RECT pr = DrawPointer(rtv.get(), tw, th);
            add(pr); g_ptrRect[1] = g_ptrRect[0]; g_ptrRect[0] = pr;
            DXGI_PRESENT_PARAMETERS pp{};
            // The first present of a swapchain must be full (there is no previous frame for dirty rects to refer to).
            if (covered && shown && !pres.empty()) { pp.DirtyRectsCount = (UINT)pres.size(); pp.pDirtyRects = pres.data(); } // else present in full
            HRESULT phr = sc->Present1(1, 0, &pp);
            if (phr == DXGI_ERROR_INVALID_CALL && pp.DirtyRectsCount) { pp = {}; phr = sc->Present1(1, 0, &pp); } // never leave the screen without a frame
            if (SUCCEEDED(phr)) shown = true;
        }
        pointerState(lastPos, lastCur, lastShow);
    }
    rid.dwFlags = RIDEV_REMOVE; rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    // teardown, complete enough to run Configure + compositor again in this process
    ClipCursor(nullptr);
    for (auto& s : g_src) s.pool.FrameArrived(s.token);
    while (g_inflight) Sleep(1);
    for (auto& s : g_src) {
        s.ftex = nullptr; s.tex = nullptr;
        if (s.frame) { s.frame.Close(); s.frame = nullptr; } // release held frames before the pools go
        s.session.Close();
        s.pool.Close();
    }
    g_src.clear();
    rtv = nullptr; bb = nullptr; sc = nullptr; sc1 = nullptr;
    g_ctx->ClearState(); g_ctx->Flush();
    CloseHandle(frameWait);
    CloseHandle(g_dirty); g_dirty = nullptr; // capture handlers are done (g_inflight drained above)
    DestroyWindow(g_hwnd); g_hwnd = nullptr;
    g_cur = CurTex{};
    g_vs = nullptr; g_ps = nullptr; g_cb = nullptr; g_samp = nullptr; g_blendColor = nullptr; g_blendInvert = nullptr;
    g_winrtDev = nullptr; g_ctx = nullptr; g_dev = nullptr;
    return (Stop)g_req.exchange(0);
}

// ---- tray (own thread, so its menu stays responsive while the compositor renders) ----
static std::atomic<HWND> g_tray;
static UINT g_wmTaskbar;

static void TrayIcon(HWND h, DWORD op) {
    NOTIFYICONDATAW n{sizeof(n)};
    n.hWnd = h; n.uID = 1; n.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE; n.uCallbackMessage = WM_APP;
    n.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512) /* IDI_APPLICATION */);
    swprintf_s(n.szTip, L"QuadSplit: %s", CurLayout().label.c_str());
    Shell_NotifyIconW(op, &n);
}

static std::vector<Phys> g_menuPhys; // tray thread only

static void ShowMenu(HWND h) {
    const Layout cur = CurLayout();
    HMENU m = CreatePopupMenu();
    for (size_t i = 0; i < Presets().size(); i++) {
        auto& l = Presets()[i];
        bool ok = LayoutOk(l, g_phys.w, g_phys.h);
        std::wstring t = l.label;
        if (ok) {
            auto sz = DistinctSizes(LayoutRects(l, g_phys.w, g_phys.h));
            t += L"\t";
            for (size_t k = 0; k < sz.size(); k++) t += (k ? L" + " : L"") + std::to_wstring(sz[k].cx) + L"x" + std::to_wstring(sz[k].cy);
            if (sz.size() == 1) t += L" each";
        }
        if (i == 6) AppendMenuW(m, MF_SEPARATOR, 0, nullptr); // before the mixed layouts
        AppendMenuW(m, MF_STRING | (l.key == cur.key ? MF_CHECKED : 0) | (ok ? 0 : MF_GRAYED), 100 + i, t.c_str());
    }
    g_menuPhys = ListPhys();
    HMENU sub = CreatePopupMenu();
    for (size_t i = 0; i < g_menuPhys.size(); i++) {
        auto& q = g_menuPhys[i];
        std::wstring t = (q.fname.empty() ? q.name : q.fname) + L" (" + std::to_wstring(q.w) + L"x" + std::to_wstring(q.h) + L")";
        AppendMenuW(sub, MF_STRING | (q.path == g_phys.path ? MF_CHECKED : 0), 200 + i, t.c_str());
    }
    AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, L"Display on");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 1, L"Turn off (gaming mode)");
    POINT p; GetCursorPos(&p);
    SetForegroundWindow(h);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, h, nullptr);
    PostMessageW(h, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK TrayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == g_wmTaskbar) { TrayIcon(h, NIM_ADD); return 0; }
    switch (m) {
    case WM_APP: if (LOWORD(l) == WM_LBUTTONUP || LOWORD(l) == WM_RBUTTONUP) ShowMenu(h); return 0;
    case WM_APP + 1: case WM_HOTKEY: g_req = TurnOff; return 0;
    case WM_COMMAND: {
        int id = LOWORD(w);
        if (id == 1) g_req = TurnOff;
        else if (id >= 100) {
            if (id < 100 + (int)Presets().size()) {
                SaveLayout(Presets()[id - 100].key); TrayIcon(h, NIM_MODIFY);
            } else if (id >= 200 && id - 200 < (int)g_menuPhys.size())
                WritePrivateProfileStringW(L"layout", L"target", g_menuPhys[id - 200].path.c_str(), IniPath().c_str());
            else return 0;
            int none = 0; g_req.compare_exchange_strong(none, Relayout);
        }
        return 0;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: TrayIcon(h, NIM_DELETE); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static DWORD WINAPI TrayThread(LPVOID) {
    g_wmTaskbar = RegisterWindowMessageW(L"TaskbarCreated");
    WNDCLASSW wc{}; wc.lpfnWndProc = TrayProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = kTrayCls;
    RegisterClassW(&wc);
    HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, kTrayCls, L"QuadSplit", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    ChangeWindowMessageFilterEx(h, g_wmTaskbar, MSGFLT_ALLOW, nullptr); // we are elevated, Explorer is not
    RegisterHotKey(h, 1, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'Q');
    TrayIcon(h, NIM_ADD);
    g_tray = h;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    return 0;
}

static void AttachConsoleOut() {
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    FILE* f;
    if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_UNKNOWN) freopen_s(&f, "CONOUT$", "w", stdout);
    if (GetFileType(GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_UNKNOWN) freopen_s(&f, "CONOUT$", "w", stderr);
}

int wmain(int argc, wchar_t** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    init_apartment(apartment_type::multi_threaded);
    const std::wstring cmd = argc > 1 ? argv[1] : L"on";

    if (cmd == L"--selftest") { AttachConsoleOut(); return SelfTest(); }
    if (cmd == L"--list") { AttachConsoleOut(); EnumDisplayMonitors(nullptr, nullptr, EnumMon, 0); PrintMons(); return 0; }
    if (cmd == L"--install-driver") {
        if (!InstallDriver()) return 1;
        MessageBoxW(nullptr, L"Virtual Display Driver installed.", L"QuadSplit", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        return 0;
    }
    if (cmd == L"--uninstall-driver") { UninstallDriver(); return 0; }
    if (cmd == L"off") {
        if (HWND t = FindWindowW(kTrayCls, nullptr)) PostMessageW(t, WM_APP + 1, 0, 0);
        else TurnOffNow();
        return 0;
    }
    if (cmd == L"--grid") {
        if (argc < 3 || !KnownKey(argv[2])) { Err(L"Usage: QuadSplit.exe --grid AxD (A screens across by D down, 1 to 4 each, at least 2 screens), or 2+1 or 1+2 for mixed sizes"); return 1; }
        SaveLayout(argv[2]);
    } else if (cmd != L"on") { Err(L"Usage: QuadSplit.exe [on | off | --grid CxR | --install-driver | --uninstall-driver | --list | --selftest]"); return 1; }

    CreateMutexW(nullptr, FALSE, L"QuadSplit.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    if (!VddInstalled() && (MessageBoxW(nullptr, L"The Virtual Display Driver is not installed. QuadSplit includes it (by VirtualDrivers, MIT license). Install it now?",
            L"QuadSplit", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES || !InstallDriver())) return 0;
    LoadLayout(); // for the first tray tooltip
    HANDLE tray = CreateThread(nullptr, 0, TrayThread, nullptr, 0, nullptr);
    for (;;) {
        Stop s = TurnOff; // any error also turns off, which restores the single-monitor desktop
        try { if (Configure()) s = RunCompositor(); }
        catch (winrt::hresult_error const& e) { Err(e.message().c_str()); }
        if (s == TurnOff) break;
    }
    ClipCursor(nullptr);
    TurnOffNow();
    PostMessageW(g_tray, WM_CLOSE, 0, 0);
    WaitForSingleObject(tray, 3000);
    return 0;
}
