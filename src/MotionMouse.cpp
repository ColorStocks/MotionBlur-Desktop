// MotionMouse - motion blur for your mouse pointer and screen (Windows 10/11)
// g++ -std=c++17 -O2 MotionMouse.cpp -o MotionMouse.exe -lgdi32 -luser32 -lwinmm -ld3d11 -ldxgi -ld3dcompiler -static -mwindows
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <mmsystem.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <string>
#include <vector>

// Settings live in shared memory: the tray engine applies them, the panel edits them
struct Shared {
    std::atomic<bool> enabled, monitorMode, monitorError, quit, saidBye;
    std::atomic<int> strength, trailMs, fps, speed, ghosts;
};
Shared& openShared() {
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(Shared), L"Local\\MotionMouseState");
    void* view = m ? MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)) : nullptr;
    if (!view) ExitProcess(1);
    return *(Shared*)view;
}
Shared& SH = openShared();
std::atomic<bool> running{true};
std::atomic<bool> &enabled = SH.enabled, &monitorMode = SH.monitorMode, &monitorError = SH.monitorError;
std::atomic<int> &strength = SH.strength, &trailMs = SH.trailMs, &fps = SH.fps,
                 &speed = SH.speed, &ghosts = SH.ghosts;

// ───────────── Pointer overlay ─────────────
struct Sprite { int w, h, hx, hy; std::vector<uint32_t> px; };
struct Sample { float x, y; DWORD t; };

HBITMAP makeDib(HDC dc, int w, int h, uint32_t** bits) {
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    return CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)bits, nullptr, 0);
}

// Draw the cursor over black and white to recover its transparency
Sprite capture(HCURSOR cur) {
    Sprite s{32, 32, 0, 0, {}};
    ICONINFO ii{};
    if (GetIconInfo(cur, &ii)) {
        BITMAP bm{};
        GetObject(ii.hbmColor ? ii.hbmColor : ii.hbmMask, sizeof bm, &bm);
        s.w = bm.bmWidth;
        s.h = ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2;
        s.hx = ii.xHotspot; s.hy = ii.yHotspot;
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        DeleteObject(ii.hbmMask);
    }
    HDC dc = CreateCompatibleDC(nullptr);
    uint32_t* bits = nullptr;
    HBITMAP bmp = makeDib(dc, s.w, s.h, &bits);
    HGDIOBJ old = SelectObject(dc, bmp);
    auto draw = [&](int bg) {
        RECT r{0, 0, s.w, s.h};
        FillRect(dc, &r, (HBRUSH)GetStockObject(bg));
        DrawIconEx(dc, 0, 0, cur, s.w, s.h, 0, nullptr, DI_NORMAL);
        GdiFlush();
        return std::vector<uint32_t>(bits, bits + s.w * s.h);
    };
    auto black = draw(BLACK_BRUSH), white = draw(WHITE_BRUSH);
    s.px.resize(black.size());
    for (size_t i = 0; i < black.size(); i++) {
        int a = 255 - ((int)((white[i] >> 8) & 255) - (int)((black[i] >> 8) & 255));
        a = std::min(255, std::max(0, a));
        s.px[i] = ((uint32_t)a << 24) | (black[i] & 0xFFFFFF);
    }
    SelectObject(dc, old); DeleteObject(bmp); DeleteDC(dc);
    return s;
}

// ───────────── MotionMonitor (full screen) ─────────────
using Microsoft::WRL::ComPtr;

const char* SHADER = R"(
Texture2D tex : register(t0); SamplerState sm : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD; };
V vs(uint i : SV_VertexID) {
    V o; o.uv = float2((i << 1) & 2, i & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o;
}
Texture2D<float2> vel : register(t1);
float4 ps(V v) : SV_Target {
    float2 d = vel.Sample(sm, v.uv);        // smooth motion vector for this pixel
    float3 sum = 0; float total = 0;
    for (int i = 0; i < 32; i++) {          // many soft samples = no visible copies
        float t = i / 31.0 - 0.5;
        float w = 1.0 - abs(t) * 1.6;
        sum += tex.SampleLevel(sm, v.uv + d * t, 0).rgb * w; total += w;
    }
    return float4(sum / total, 1);
}
)";

// Block matching: how far did the block at (x0,y0) move since the previous frame?
void findMotion(const std::vector<int>& cur, const std::vector<int>& old, int w, int h,
                int x0, int y0, int bw, int bh, float& vx, float& vy) {
    auto cost = [&](int dx, int dy) {
        int sum = 0, n = 0;
        for (int y = y0; y < y0 + bh; y += 2)
            for (int x = x0; x < x0 + bw; x += 2) {
                int px = x - dx, py = y - dy;
                if (px < 0 || py < 0 || px >= w || py >= h) continue;
                sum += std::abs(cur[y * w + x] - old[py * w + px]); n++;
            }
        return n > 8 ? (float)sum / n : 1e9f;
    };
    vx = vy = 0;
    float still = cost(0, 0);
    if (still < 3) return; // static area (HUD, text) stays sharp
    float best = still * 0.75f; // only accept a clearly better match
    for (int dy = -9; dy <= 9; dy++)
        for (int dx = -9; dx <= 9; dx++) {
            float c = cost(dx, dy) + 0.15f * (std::abs(dx) + std::abs(dy));
            if (c < best) { best = c; vx = (float)dx; vy = (float)dy; }
        }
}

// Capture the screen, blur it along its motion, show it on top.
// Returns false if this PC does not support it.
template <class F> bool runMonitor(F mouseTick) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)factory.GetAddressOf()))) return false;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    DXGI_OUTPUT_DESC od{};
    bool found = false;
    for (UINT a = 0; !found && factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) == S_OK; a++)
        for (UINT o = 0; !found && adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) == S_OK; o++) {
            output->GetDesc(&od);
            found = od.AttachedToDesktop && od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0;
            if (found) break;
        }
    if (!found) return false;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return false;
    ComPtr<IDXGIOutput1> out1;
    ComPtr<IDXGIOutputDuplication> dup;
    if (FAILED(output.As(&out1)) || FAILED(out1->DuplicateOutput(dev.Get(), &dup))) return false;

    int W = od.DesktopCoordinates.right, H = od.DesktopCoordinates.bottom;
    HWND win = CreateWindowExA(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, "MotionMouseOverlay", "", WS_POPUP,
        0, 0, W, H, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    struct Guard { HWND h; ~Guard() { if (h) DestroyWindow(h); } } guard{win};
    SetLayeredWindowAttributes(win, 0, 255, LWA_ALPHA);
    // Without this we would capture our own output (Windows 10 2004+)
    if (!win || !SetWindowDisplayAffinity(win, 0x11)) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferDesc.Width = W; sd.BufferDesc.Height = H;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 1;
    sd.OutputWindow = win;
    sd.Windowed = TRUE;
    ComPtr<IDXGISwapChain> swap;
    if (FAILED(factory->CreateSwapChain(dev.Get(), &sd, &swap))) return false;
    ComPtr<ID3D11Texture2D> back, full, staging, velTex;
    ComPtr<ID3D11RenderTargetView> backView;
    ComPtr<ID3D11ShaderResourceView> fullRead, velRead;
    if (FAILED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)back.GetAddressOf()))) return false;
    dev->CreateRenderTargetView(back.Get(), nullptr, &backView);

    const int SW = W >> 3, SH = H >> 3, TX = 24, TY = 14; // 1/8 size copy, motion grid
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 4; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &full))) return false;
    td.Width = SW; td.Height = SH; td.MipLevels = 1;
    td.BindFlags = td.MiscFlags = 0;
    td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging))) return false;
    td.Width = TX; td.Height = TY;
    td.Format = DXGI_FORMAT_R32G32_FLOAT;
    td.Usage = D3D11_USAGE_DEFAULT; td.CPUAccessFlags = 0;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &velTex))) return false;
    dev->CreateShaderResourceView(full.Get(), nullptr, &fullRead);
    dev->CreateShaderResourceView(velTex.Get(), nullptr, &velRead);

    ComPtr<ID3DBlob> vb, pb;
    if (FAILED(D3DCompile(SHADER, strlen(SHADER), 0, 0, 0, "vs", "vs_4_0", 0, 0, &vb, 0)) ||
        FAILED(D3DCompile(SHADER, strlen(SHADER), 0, 0, 0, "ps", "ps_4_0", 0, 0, &pb, 0))) return false;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps);
    D3D11_SAMPLER_DESC smd{};
    smd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smd.AddressU = smd.AddressV = smd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> sampler;
    dev->CreateSamplerState(&smd, &sampler);

    D3D11_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->PSSetSamplers(0, 1, sampler.GetAddressOf());

    std::vector<int> cur(SW * SH), old;
    std::vector<float> vel(TX * TY * 2, 0.f), target(TX * TY * 2, 0.f);
    bool shown = false, visible = false;
    DWORD lastNew = timeGetTime();
    while (running && monitorMode && enabled) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessage(&msg);
        DWORD start = timeGetTime();
        mouseTick(start); // the pointer trail stays on top

        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        bool fresh = false;
        HRESULT hr = dup->AcquireNextFrame(0, &info, &res);
        if (SUCCEEDED(hr)) {
            ComPtr<ID3D11Texture2D> frame;
            if (info.LastPresentTime.QuadPart && SUCCEEDED(res.As(&frame))) {
                ctx->CopySubresourceRegion(full.Get(), 0, 0, 0, 0, frame.Get(), 0, nullptr);
                fresh = shown = true;
                lastNew = start;
            }
            dup->ReleaseFrame();
        } else if (hr != DXGI_ERROR_WAIT_TIMEOUT) {
            Sleep(200); // display changed (Alt+Tab, resolution...): restart
            return true;
        }

        if (fresh) {
            ctx->GenerateMips(fullRead.Get());
            ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, full.Get(), 3, nullptr);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                for (int y = 0; y < SH; y++) {
                    const uint8_t* line = (const uint8_t*)m.pData + y * m.RowPitch;
                    for (int x = 0; x < SW; x++)
                        cur[y * SW + x] = (line[x*4] + 2 * line[x*4+1] + line[x*4+2]) / 4;
                }
                ctx->Unmap(staging.Get(), 0);
                if (!old.empty())
                    for (int ty = 0; ty < TY; ty++)
                        for (int tx = 0; tx < TX; tx++) {
                            float vx, vy;
                            findMotion(cur, old, SW, SH, tx * SW / TX, ty * SH / TY,
                                       SW / TX, SH / TY, vx, vy);
                            target[(ty * TX + tx) * 2] = vx * 8 / W;
                            target[(ty * TX + tx) * 2 + 1] = vy * 8 / H;
                        }
                old = cur;
            }
        }
        if (start - lastNew > 60) std::fill(target.begin(), target.end(), 0.f);

        float moving = 0, amount = strength / 100.f * 1.5f;
        std::vector<float> scaled(vel.size());
        for (size_t i = 0; i < vel.size(); i++) {
            vel[i] += (target[i] - vel[i]) * 0.5f; // ease in and out
            scaled[i] = vel[i] * amount;
            moving = std::max(moving, std::abs(vel[i]));
        }
        if (shown && (fresh || moving > 0.0002f)) {
            ctx->UpdateSubresource(velTex.Get(), 0, nullptr, scaled.data(), TX * 8, 0);
            ID3D11ShaderResourceView* views[] = {fullRead.Get(), velRead.Get()};
            ctx->OMSetRenderTargets(1, backView.GetAddressOf(), nullptr);
            ctx->PSSetShaderResources(0, 2, views);
            ctx->Draw(3, 0);
            if (FAILED(swap->Present(0, 0))) return false;
            ID3D11ShaderResourceView* none[] = {nullptr, nullptr};
            ctx->PSSetShaderResources(0, 2, none);
            if (!visible) { ShowWindow(win, SW_SHOWNOACTIVATE); visible = true; }
        }
        DWORD used = timeGetTime() - start, frameMs = 1000 / fps;
        Sleep(used < frameMs ? frameMs - used : 1);
    }
    return true;
}

DWORD WINAPI overlayThread(LPVOID) {
    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = "MotionMouseOverlay";
    RegisterClassA(&wc);
    HWND win = CreateWindowExA(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, "", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);

    const int W = GetSystemMetrics(SM_CXVIRTUALSCREEN) + 512;
    const int H = GetSystemMetrics(SM_CYVIRTUALSCREEN) + 512;
    HDC dc = CreateCompatibleDC(nullptr);
    uint32_t* buf = nullptr;
    HBITMAP bmp = makeDib(dc, W, H, &buf);
    if (!win || !bmp) { running = false; return 1; }
    SelectObject(dc, bmp);

    std::map<HCURSOR, Sprite> cache;
    std::deque<Sample> hist;
    bool visible = false;
    DWORD lastTop = 0;
    auto mouseTick = [&](DWORD start) {
        CURSORINFO ci{sizeof ci};
        bool ok = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING);
        int count = 0;
        if (ok) {
            float x = (float)ci.ptScreenPos.x, y = (float)ci.ptScreenPos.y;
            if (!hist.empty()) {
                float dt = std::max<DWORD>(1, start - hist.front().t) / 1000.f;
                speed = (int)(std::hypot(x - hist.front().x, y - hist.front().y) / dt);
            }
            hist.push_front({x, y, start});
        } else hist.clear();
        while (!hist.empty() && start - hist.back().t > (DWORD)trailMs) hist.pop_back();

        if (ok && enabled && hist.size() > 1) {
            float length = 0;
            for (size_t i = 1; i < hist.size(); i++)
                length += std::hypot(hist[i].x - hist[i-1].x, hist[i].y - hist[i-1].y);
            if (length > 4) {
                if (cache.size() > 64) cache.clear();
                if (!cache.count(ci.hCursor)) cache[ci.hCursor] = capture(ci.hCursor);
                const Sprite& s = cache[ci.hCursor];

                // Evenly spaced copies along the path travelled
                count = std::min(80, std::max(1, (int)(length / 2)));
                float step = length / count, walked = 0, target = step;
                std::vector<POINT> pts;
                for (size_t i = 1; i < hist.size(); i++) {
                    float dx = hist[i].x - hist[i-1].x, dy = hist[i].y - hist[i-1].y;
                    float seg = std::hypot(dx, dy);
                    while (seg > 0 && target <= walked + seg) {
                        float k = (target - walked) / seg;
                        pts.push_back({(LONG)(hist[i-1].x + dx*k) - s.hx,
                                       (LONG)(hist[i-1].y + dy*k) - s.hy});
                        target += step;
                    }
                    walked += seg;
                }
                if (!pts.empty()) {
                    LONG x0 = pts[0].x, y0 = pts[0].y, x1 = x0, y1 = y0;
                    for (auto& p : pts) {
                        x0 = std::min(x0, p.x); y0 = std::min(y0, p.y);
                        x1 = std::max(x1, p.x); y1 = std::max(y1, p.y);
                    }
                    int bw = std::min<int>(W, x1 - x0 + s.w), bh = std::min<int>(H, y1 - y0 + s.h);
                    for (int r = 0; r < bh; r++) std::fill_n(buf + (size_t)r * W, bw, 0u);

                    float density = std::min(1.f, step * 5 / s.w);
                    for (int i = (int)pts.size() - 1; i >= 0; i--) { // oldest to newest
                        float t = (i + 1.f) / pts.size();
                        int op = (int)(256 * (strength / 100.f) * density * (1.f - t * 0.9f));
                        int ox = pts[i].x - x0, oy = pts[i].y - y0;
                        for (int r = 0; r < s.h && oy + r < bh; r++)
                            for (int c = 0; c < s.w && ox + c < bw; c++) {
                                uint32_t src = s.px[r * s.w + c];
                                if (!(src >> 24)) continue;
                                uint32_t& d = buf[(size_t)(oy + r) * W + ox + c];
                                int inv = 255 - (int)((src >> 24) * op >> 8);
                                uint32_t out = 0;
                                for (int sh = 0; sh < 32; sh += 8) {
                                    int v = (int)(((src >> sh) & 255) * op >> 8)
                                          + (int)((d >> sh) & 255) * inv / 255;
                                    out |= (uint32_t)std::min(255, v) << sh;
                                }
                                d = out;
                            }
                    }
                    POINT pos{x0, y0}, zero{0, 0};
                    SIZE size{bw, bh};
                    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                    UpdateLayeredWindow(win, nullptr, &pos, &size, dc, &zero, 0, &bf, ULW_ALPHA);
                    if (!visible || start - lastTop > 200) { // throttled
                        SetWindowPos(win, HWND_TOPMOST, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                        lastTop = start;
                    }
                    visible = true;
                } else count = 0;
            }
        }
        if (!count && visible) { ShowWindow(win, SW_HIDE); visible = false; }
        ghosts = count;
    };

    while (running) {
        DWORD start = timeGetTime();
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessage(&msg);

        if (monitorMode && enabled) {
            SetWindowDisplayAffinity(win, 0x11); // do not blur the trail twice
            if (!runMonitor(mouseTick)) { monitorError = true; monitorMode = false; }
            SetWindowDisplayAffinity(win, 0);
            continue;
        }
        mouseTick(start);
        DWORD used = timeGetTime() - start, frame = enabled ? 1000 / fps : 50;
        Sleep(used < frame ? frame - used : 1);
    }
    DestroyWindow(win); DeleteDC(dc); DeleteObject(bmp);
    return 0;
}

// ───────────── Terminal UI ─────────────
std::string rgb(int r, int g, int b) {
    return "\x1b[38;2;" + std::to_string(r) + ";" + std::to_string(g) + ";" + std::to_string(b) + "m";
}
std::string wave(float p) { // animated cyan → purple → pink gradient
    float k = (std::sin(p) + 1) / 2;
    return rgb((int)(40 + 215 * k), (int)(220 - 140 * k), 255);
}
std::string repeat(const std::string& s, int n) {
    std::string o; while (n-- > 0) o += s; return o;
}
const std::string RESET = "\x1b[0m", DIM = "\x1b[38;2;110;110;140m";
const int LARG = 68;

std::string row(const std::string& content, int visibleLen) {
    return DIM + " │" + RESET + content + std::string(std::max(0, LARG - visibleLen), ' ')
         + DIM + "│\x1b[K\n" + RESET;
}
std::string logo(float p, bool mon, int reveal) {
    const char* letters = mon ? "MOTIONMONITOR" : "MOTIONMOUSE";
    std::map<char, std::vector<std::string>> f = {
        {'M', {"#...#","##.##","#.#.#","#...#","#...#"}},
        {'O', {".###.","#...#","#...#","#...#",".###."}},
        {'T', {"#####","..#..","..#..","..#..","..#.."}},
        {'I', {"#####","..#..","..#..","..#..","#####"}},
        {'N', {"#...#","##..#","#.#.#","#..##","#...#"}},
        {'U', {"#...#","#...#","#...#","#...#",".###."}},
        {'S', {".####","#....",".###.","....#","####."}},
        {'R', {"####.","#...#","####.","#..#.","#...#"}},
        {'E', {"#####","#....","####.","#....","#####"}}};
    std::string out;
    int shine = (int)(p * 14) % 160;
    for (int r = 0; r < 5; r++) {
        out += mon ? " " : "   ";
        int col = 0;
        for (const char* c = letters; *c; c++) {
            for (int i = 0; i < 6; i++, col++) {
                bool on = i < 5 && f[*c][r][i] == '#';
                if (col >= reveal) out += col < reveal + 2 && r == 4 ? "\x1b[97m▄" : " ";
                else if (!on) out += " ";
                else if (col > reveal - 4) out += "\x1b[97m▓"; // typing edge
                else out += (std::abs(col + r - shine) < 2 ? std::string("\x1b[97m")
                             : wave(p - col * 0.09f + r * 0.2f)) + "█";
            }
        }
        out += "\x1b[K\n";
    }
    return out;
}

std::string stars(float p, int seed) { // twinkling sky
    std::string o;
    for (int i = 0; i < 78; i++) {
        float t = std::sin(p * 1.7f + i * 12.9898f * seed);
        bool star = (i * 37 + seed * 11) % 13 == 0;
        o += star && t > 0 ? wave(p + i * 0.2f) + (t > 0.8f ? "*" : "·") : " ";
    }
    return o + RESET + "\x1b[K\n";
}


struct Preset { const char* name; int strength, trail, fps; };
const Preset PRESETS[] = {{"Soft", 40, 50, 120}, {"Cinema", 65, 90, 60},
                          {"Game", 35, 30, 144}, {"Extreme", 85, 160, 144}};
std::atomic<int>* VALUES[] = {&strength, &trailMs, &fps};
const int LO[] = {10, 20, 60}, HI[] = {100, 200, 240}, STEP[] = {5, 10, 12};

enum Act { TOGGLE, MOUSE, MONITOR, QUIT, PRESET, MINUS, PLUS, BAR, SAVE, DEL, LOAD, STARTUP };
struct Zone { int y, x0, x1; Act act; int arg; };
std::vector<Zone> zones;
int sel = 0;

void set(int id, int v) { *VALUES[id] = std::min(HI[id], std::max(LO[id], v)); }
void apply(int i) { set(0, PRESETS[i].strength); set(1, PRESETS[i].trail); set(2, PRESETS[i].fps); }

// ── Config library: %APPDATA%\MotionMouse\config.ini ──
struct Config { std::string name; int s, t, f, mon; };
std::vector<Config> library;
bool typing = false, deleting = false;
std::string typed;
const size_t MAX_CONFIGS = 12, MAX_NAME = 16;

std::wstring configPath() { // wide chars: user names may have accents
    const wchar_t* base = _wgetenv(L"APPDATA");
    std::wstring dir = std::wstring(base ? base : L".") + L"\\MotionMouse";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\config.ini";
}
std::string serialize() {
    char b[96];
    snprintf(b, sizeof b, "last %d %d %d %d\n", (int)strength, (int)trailMs, (int)fps, (int)monitorMode);
    std::string o = b;
    for (auto& c : library) {
        snprintf(b, sizeof b, "config %d %d %d %d %s\n", c.s, c.t, c.f, c.mon, c.name.c_str());
        o += b;
    }
    return o;
}
void use(const Config& c) {
    set(0, c.s); set(1, c.t); set(2, c.f);
    monitorMode = c.mon != 0; monitorError = false;
}
void loadConfigs() {
    FILE* f = _wfopen(configPath().c_str(), L"r");
    if (!f) return;
    char line[128], name[32];
    while (fgets(line, sizeof line, f)) {
        Config c{};
        if (sscanf(line, "last %d %d %d %d", &c.s, &c.t, &c.f, &c.mon) == 4) use(c);
        else if (sscanf(line, "config %d %d %d %d %16[^\r\n]", &c.s, &c.t, &c.f, &c.mon, name) == 5
                 && library.size() < MAX_CONFIGS) { c.name = name; library.push_back(c); }
    }
    fclose(f);
}
void writeConfigs(const std::string& data) { // temp file first, so it never gets corrupted
    std::wstring path = configPath(), tmp = path + L".tmp";
    if (FILE* f = _wfopen(tmp.c_str(), L"w")) {
        fputs(data.c_str(), f);
        fclose(f);
        MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}
void typeName(WORD key, wchar_t ch) {
    if (key == VK_ESCAPE) typing = false;
    else if (key == VK_BACK) { if (!typed.empty()) typed.pop_back(); }
    else if (key == VK_RETURN && !typed.empty()) {
        Config c{typed, strength, trailMs, fps, monitorMode};
        auto it = std::find_if(library.begin(), library.end(), [&](const Config& x) { return x.name == typed; });
        if (it != library.end()) *it = c;
        else if (library.size() < MAX_CONFIGS) library.push_back(c);
        typing = false;
    } else if (ch < 128 && (isalnum(ch) || ch == ' ' || ch == '-' || ch == '_') && typed.size() < MAX_NAME)
        typed += (char)ch;
}

const wchar_t* RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
std::wstring exePath() {
    wchar_t p[MAX_PATH]{};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return p;
}
bool autostart() {
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, L"MotionMouse", RRF_RT_REG_SZ,
                        nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}
void toggleAutostart() {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr)) return;
    if (autostart()) RegDeleteValueW(k, L"MotionMouse");
    else {
        std::wstring cmd = L"\"" + exePath() + L"\" --startup";
        RegSetValueExW(k, L"MotionMouse", 0, REG_SZ, (const BYTE*)cmd.c_str(),
                       (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(k);
}

void click(const Zone& z, int x) {
    switch (z.act) {
        case TOGGLE: enabled = !enabled; break;
        case MOUSE: monitorMode = false; monitorError = false; break;
        case MONITOR: monitorMode = true; monitorError = false; break;
        case QUIT: running = false; break;
        case STARTUP: toggleAutostart(); break;
        case SAVE: typing = true; deleting = false; typed.clear(); break;
        case DEL: deleting = !deleting; break;
        case LOAD:
            if (deleting) { library.erase(library.begin() + z.arg); deleting = false; }
            else use(library[z.arg]);
            break;
        case PRESET: apply(z.arg); break;
        case MINUS: sel = z.arg; set(sel, *VALUES[sel] - STEP[sel]); break;
        case PLUS: sel = z.arg; set(sel, *VALUES[sel] + STEP[sel]); break;
        case BAR: { // 32 columns: click or drag
            sel = z.arg;
            int c = std::min(31, std::max(0, x - z.x0));
            set(sel, LO[sel] + (HI[sel] - LO[sel]) * c / 31);
        }
    }
}

struct Line { // builds a line and records its clickable zones
    int y, len = 0; std::string s;
    void text(const std::string& t, int width, const std::string& color = RESET) {
        s += color + t + RESET; len += width;
    }
    void text(const std::string& t) { text(t, (int)t.size()); }
    void zone(int width, Act a, int arg = 0) { zones.push_back({y, 2 + len, 2 + len + width - 1, a, arg}); }
    void button(const std::string& name, bool active, Act a, int arg = 0) {
        std::string t = " " + name + " ";
        zone((int)t.size(), a, arg);
        text(t, (int)t.size(), active ? "\x1b[48;2;120;70;220m\x1b[1;97m" : "\x1b[48;2;45;45;65m\x1b[37m");
        text(" ");
    }
};

std::string draw(float p, const std::deque<int>& graph) {
    zones.clear();
    static bool shownMode = false;
    static DWORD since = timeGetTime(); // intro on startup
    static float anim[3] = {0, 0, 0};
    bool mon = monitorMode;
    if (mon != shownMode) { shownMode = mon; since = timeGetTime(); }
    std::string out = "\x1b[H" + stars(p, 1) + logo(p, mon, (int)(timeGetTime() - since) / 14)
                    + stars(p, 2) + DIM + " ╭" + repeat("─", LARG) + "╮\x1b[K\n";
    int y = 8;
    auto put = [&](const Line& l) { out += row(l.s, l.len); y++; };
    auto blank = [&] { put(Line{y}); };

    Line top{y}; top.text("  ");
    top.button(enabled ? "● ON" : "○ OFF", enabled, TOGGLE);
    // ●/○ take 3 bytes but 1 column
    top.len -= 2; zones.back().x1 -= 2;
    top.text("  ");
    top.button("Mouse", !monitorMode, MOUSE);
    top.button("Monitor + Mouse", monitorMode, MONITOR);
    top.text("    ");
    top.button("Close", false, QUIT);
    put(top); blank();

    const char* names[] = {"Intensity", "Mouse trail", "Frame rate"};
    const char* units[] = {"%", "ms", "fps"};
    for (int i = 0; i < 3; i++) {
        Line l{y};
        char t[32];
        snprintf(t, sizeof t, " %s %-13s", sel == i ? ">" : " ", names[i]);
        l.text(t);
        l.zone(3, MINUS, i); l.text("[-]"); l.text(" ");
        int v = *VALUES[i], fill;
        anim[i] += ((v - LO[i]) * 32.f / (HI[i] - LO[i]) - anim[i]) * 0.35f; // easing
        fill = (int)std::lround(anim[i]);
        std::string bar;
        for (int c = 0; c < 32; c++) bar += c < fill ? wave(p + c * 0.12f) + "█" : DIM + "░";
        l.zone(32, BAR, i); l.text(bar, 32); l.text(" ");
        l.zone(3, PLUS, i); l.text("[+]");
        snprintf(t, sizeof t, " %4d %-4s", v, units[i]);
        l.text(t);
        put(l);
    }
    blank();
    Line pr{y}; pr.text("  Presets: ");
    for (int i = 0; i < 4; i++)
        pr.button(PRESETS[i].name, strength == PRESETS[i].strength && trailMs == PRESETS[i].trail
                  && fps == PRESETS[i].fps, PRESET, i);
    put(pr); blank();
    Line au{y}; au.text("  ");
    bool boot = autostart();
    au.button(boot ? "Start with Windows: ON" : "Start with Windows: OFF", boot, STARTUP);
    put(au); blank();
    Line me{y}; me.text("  My configs: ");
    if (typing) me.text("name: " + typed + "_  (Enter saves, Esc cancels)");
    else {
        me.button("Save current", false, SAVE);
        if (!library.empty()) me.button(deleting ? "Click one to delete" : "Delete", deleting, DEL);
    }
    put(me);
    for (size_t i = 0; i < MAX_CONFIGS; i += 3) {
        Line l{y}; l.text("  ");
        for (size_t j = i; j < i + 3 && j < library.size(); j++) {
            const Config& c = library[j];
            bool active = c.s == strength && c.t == trailMs && c.f == fps && (c.mon != 0) == monitorMode;
            l.button(c.name, active, LOAD, (int)j);
        }
        if (i < library.size()) put(l);
    }
    blank();
    Line st{y};
    const char* spin[] = {"|","/","-","\\","|","/","-","\\"};
    st.text("  "); st.text(enabled ? spin[(int)(p * 8) % 8] : "-", 1, wave(p * 2));
    st.text(monitorError ? " Monitor mode is not supported on this PC"
            : " ghosts: " + std::to_string(ghosts) + "   speed: " + std::to_string(speed) + " px/s");
    put(st);
    for (int r = 2; r >= 0; r--) { // speed graph, 3 rows tall
        std::string g;
        for (int i = 0; i < 64; i++) {
            int level = (graph[i] * 6 + 7) / 8 - r * 2;
            g += level >= 2 ? wave(p + i * 0.1f) + "█" : level == 1 ? wave(p + i * 0.1f) + "▄"
                 : r == 0 ? DIM + "_" : std::string(" ");
        }
        Line gl{y}; gl.text("  "); gl.text(g, 64); put(gl);
    }
    out += DIM + " ╰" + repeat("─", LARG) + "╯\x1b[K\n";
    out += "  v1.1.0 | S save | Q closes panel (keeps running in tray)" + RESET + "\x1b[K\n\x1b[J";
    return out;
}

void openConsole() {
    AllocConsole();
    HANDLE con = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE key = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    SetStdHandle(STD_OUTPUT_HANDLE, con);
    SetStdHandle(STD_INPUT_HANDLE, key);
    freopen("CONOUT$", "w", stdout);
    SetConsoleTitleW(L"MotionMouse");
    SetConsoleOutputCP(CP_UTF8);
    DWORD mode = 0;
    GetConsoleMode(con, &mode);
    SetConsoleMode(con, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}

void farewell() {
    const std::string text[] = {
        "MotionMouse will always be here.", "",
        "I am still running in the tray, near the clock.",
        "To close me completely, click ^ , right-click my icon",
        "and choose \"Exit MotionMouse completely\"."};
    int total = 0;
    for (auto& t : text) total += (int)t.size();
    float p = 0;
    auto frame = [&](int logoCols, int chars) {
        std::string o = "\x1b[H" + stars(p, 1) + logo(p, monitorMode, logoCols) + stars(p, 2) + "\x1b[K\n"
                      + "     " + wave(p) + "╭" + repeat("─", 66) + "╮\x1b[K\n";
        int left = chars;
        for (int i = 0; i < 5; i++) {
            int n = std::min((int)text[i].size(), std::max(0, left));
            bool cursor = left > 0 && left < (int)text[i].size();
            left -= (int)text[i].size();
            int pad = (66 - (int)text[i].size()) / 2;
            o += "     " + wave(p + i * 0.3f) + "│" + std::string(pad, ' ')
               + (i == 0 ? "\x1b[1m" + wave(p * 2) : std::string("\x1b[0;97m"))
               + text[i].substr(0, n) + (cursor ? "▄" : "") + RESET
               + std::string(std::max(0, 66 - pad - n - (cursor ? 1 : 0)), ' ')
               + wave(p + i * 0.3f) + "│\x1b[K\n";
        }
        o += "     " + wave(p + 2) + "╰" + repeat("─", 66) + "╯" + RESET + "\x1b[K\n\x1b[J";
        fputs(o.c_str(), stdout); fflush(stdout);
        p += 0.12f;
        Sleep(22);
    };
    printf("\x1b[?25l\x1b[2J\x1b[3J"); // wipe the panel first
    for (int c = 0; c <= 78; c += 3) frame(c, 0);            // logo appears
    for (int n = 0; n <= total; n += 2) frame(82, n);        // text is written
    for (int i = 0; i < 110; i++) frame(82, total);          // time to read
    for (int n = total; n > 0; n -= 4) frame(82, n);         // text vanishes
    for (int c = 78; c >= 0; c -= 3) frame(c, 0);            // logo vanishes
    printf("\x1b[2J");
}

void bootAnimation() {
    const char* steps[] = {"Waking up the pointer", "Loading your configs", "Warming up the blur", "Ready"};
    for (int i = 0; i <= 90 && running; i++) {
        float p = i * 0.13f;
        int bar = i * 50 / 90;
        std::string o = "\x1b[H" + stars(p, 1) + logo(p, monitorMode, i * 2) + stars(p, 2) + "\n      ";
        for (int c = 0; c < 50; c++) o += c < bar ? wave(p + c * 0.12f) + "█" : DIM + "░";
        o += RESET + "\n\n      " + steps[std::min(3, i / 24)] + "\x1b[K\n\x1b[J";
        fputs(o.c_str(), stdout); fflush(stdout);
        Sleep(30);
    }
    Sleep(600);
}

int runPanel(bool boot) {
    openConsole();

    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE), in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0, inMode = 0;
    GetConsoleMode(out, &mode);
    GetConsoleMode(in, &inMode);
    SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    // EXTENDED_FLAGS without QUICK_EDIT: clicks reach the app instead of selecting text
    SetConsoleMode(in, ENABLE_EXTENDED_FLAGS | ENABLE_MOUSE_INPUT | ENABLE_WINDOW_INPUT);
    SetConsoleOutputCP(CP_UTF8);

    loadConfigs();
    std::string saved = serialize();
    DWORD lastSave = 0;
    printf("\x1b[?1049h\x1b[?25l\x1b[2J");
    if (boot) { bootAnimation(); running = false; }

    std::deque<int> graph(64, 0);
    bool held = false;
    int drag = -1, mx = 0, my = 0;
    float p = 0;
    DWORD lastDraw = 0;

    while (running) {
        WaitForSingleObject(in, 40);
        if (SH.quit) running = false;

        // auto-save, so closing the window loses nothing
        if (timeGetTime() - lastSave > 500) {
            std::string data = serialize();
            if (data != saved) { writeConfigs(data); saved = data; }
            lastSave = timeGetTime();
        }

        bool changed = false;
        DWORD n = 0;
        while (GetNumberOfConsoleInputEvents(in, &n) && n) {
            INPUT_RECORD r;
            ReadConsoleInputW(in, &r, 1, &n);
            changed = true;
            if (r.EventType == KEY_EVENT && r.Event.KeyEvent.bKeyDown) {
                WORD k = r.Event.KeyEvent.wVirtualKeyCode;
                if (typing) { typeName(k, r.Event.KeyEvent.uChar.UnicodeChar); continue; }
                if (k == 'S') { typing = true; deleting = false; typed.clear(); continue; }
                if (k == 'Q' || k == VK_ESCAPE) running = false;
                if (k == VK_SPACE) enabled = !enabled;
                if (k == 'M') { monitorMode = !monitorMode; monitorError = false; }
                if (k >= '1' && k <= '4') apply(k - '1');
                if (k == VK_UP) sel = (sel + 2) % 3;
                if (k == VK_DOWN) sel = (sel + 1) % 3;
                if (k == VK_LEFT) set(sel, *VALUES[sel] - STEP[sel]);
                if (k == VK_RIGHT) set(sel, *VALUES[sel] + STEP[sel]);
            }
            if (r.EventType != MOUSE_EVENT) continue;
            const MOUSE_EVENT_RECORD& m = r.Event.MouseEvent;
            if (m.dwEventFlags == MOUSE_WHEELED) { // use the last known position
                int d = (short)HIWORD(m.dwButtonState) > 0 ? 1 : -1;
                for (auto& z : zones)
                    if (z.y == my && (z.act == BAR || z.act == MINUS || z.act == PLUS)) {
                        sel = z.arg; set(sel, *VALUES[sel] + d * STEP[sel]); break;
                    }
                continue;
            }
            mx = m.dwMousePosition.X; my = m.dwMousePosition.Y;
            bool left = m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED;
            if (!left) drag = -1;
            else if (!held) {
                for (size_t i = 0; i < zones.size(); i++)
                    if (zones[i].y == my && mx >= zones[i].x0 && mx <= zones[i].x1) {
                        if (zones[i].act == BAR) drag = (int)i;
                        click(zones[i], mx);
                        break;
                    }
            } else if (drag >= 0) click(zones[drag], mx);
            held = left;
        }

        DWORD now = timeGetTime();
        if (!changed && now - lastDraw < 40) continue;
        if (now - lastDraw >= 40) {
            graph.pop_front();
            graph.push_back(std::min(8, speed / 500));
            p += 0.12f;
            lastDraw = now;
        }
        if (IsIconic(GetConsoleWindow())) continue; // minimized: skip drawing
        std::string screen = draw(p, graph);
        fputs(screen.c_str(), stdout);
        fflush(stdout);
    }

    if (!SH.quit) { // goodbye screen: the engine stays in the tray
        SH.saidBye = true; // mark first: X during the warning must not repeat it
        farewell();
    }
    writeConfigs(serialize());
    printf("%s\x1b[?25h\x1b[?1049l", RESET.c_str());
    SetConsoleMode(out, mode);
    SetConsoleMode(in, inMode);
    return 0;
}

// ───────────── Tray engine ─────────────
const UINT WM_TRAY = WM_APP + 1, WM_OPEN = WM_APP + 2;
NOTIFYICONDATAW nid{};
bool iconAdded = false;
HANDLE panel = nullptr;
UINT taskbarMsg = 0;

void openBye() { // new CMD window with the warning
    std::wstring cmd = L"\"" + exePath() + L"\" --bye";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}
void openPanel(bool boot) {
    if (panel) return;
    SH.saidBye = false;
    std::wstring cmd = L"\"" + exePath() + (boot ? L"\" --boot" : L"\" --panel");
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        panel = pi.hProcess;
    }
}
void balloon() {
    NOTIFYICONDATAW n = nid;
    n.uFlags = NIF_INFO;
    wcscpy(n.szInfoTitle, L"MotionMouse will always be here");
    wcscpy(n.szInfo, L"To close it completely, open ^ and right-click the MotionMouse icon.");
    n.dwInfoFlags = NIIF_USER;
    Shell_NotifyIconW(NIM_MODIFY, &n);
}
void showMenu(HWND w) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"Open panel");
    AppendMenuW(m, MF_STRING | (enabled ? MF_CHECKED : 0), 2, L"Effect enabled\tCtrl+Alt+M");
    AppendMenuW(m, MF_STRING | (autostart() ? MF_CHECKED : 0), 3, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 4, L"Exit MotionMouse completely");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(w);
    int c = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, w, nullptr);
    DestroyMenu(m);
    if (c == 1) openPanel(false);
    if (c == 2) enabled = !enabled;
    if (c == 3) toggleAutostart();
    if (c == 4) DestroyWindow(w);
}
LRESULT CALLBACK trayProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TRAY) {
        if (lp == WM_RBUTTONUP) showMenu(w);
        if (lp == WM_LBUTTONUP) openPanel(false);
    } else if (msg == WM_OPEN) openPanel(false);
    else if (msg == WM_HOTKEY) enabled = !enabled;
    else if (msg == WM_TIMER) {
        if (!iconAdded) iconAdded = Shell_NotifyIconW(NIM_ADD, &nid);
        if (panel && WaitForSingleObject(panel, 0) == WAIT_OBJECT_0) { // panel was closed
            CloseHandle(panel);
            panel = nullptr;
            balloon();
            if (!SH.saidBye) openBye(); // closed with X
        }
    } else if (msg == taskbarMsg) iconAdded = Shell_NotifyIconW(NIM_ADD, &nid);
    else if (msg == WM_DESTROY) PostQuitMessage(0);
    else return DefWindowProcW(w, msg, wp, lp);
    return 0;
}

int runEngine(bool startup) {
    CreateMutexW(nullptr, TRUE, L"Local\\MotionMouseEngine");
    if (GetLastError() == ERROR_ALREADY_EXISTS) { // already running: just open the panel
        if (HWND w = FindWindowW(L"MotionMouseTray", nullptr)) PostMessageW(w, WM_OPEN, 0, 0);
        return 0;
    }
    SH.quit = false; enabled = true; monitorMode = false; monitorError = false;
    strength = 60; trailMs = 60; fps = 144;
    loadConfigs();

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = trayProc; wc.hInstance = inst; wc.lpszClassName = L"MotionMouseTray";
    RegisterClassW(&wc);
    taskbarMsg = RegisterWindowMessageW(L"TaskbarCreated");
    HWND w = CreateWindowW(wc.lpszClassName, L"MotionMouse", 0, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    nid.cbSize = sizeof nid; nid.hWnd = w; nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wcscpy(nid.szTip, L"MotionMouse 1.1.0");
    iconAdded = Shell_NotifyIconW(NIM_ADD, &nid);
    RegisterHotKey(w, 1, MOD_CONTROL | MOD_ALT, 'M');
    SetTimer(w, 1, 300, nullptr);

    timeBeginPeriod(1);
    HANDLE th = CreateThread(nullptr, 0, overlayThread, nullptr, 0, nullptr);
    openPanel(startup);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }

    SH.quit = true; // the panel closes too
    running = false;
    WaitForSingleObject(th, 2000);
    Shell_NotifyIconW(NIM_DELETE, &nid);
    timeEndPeriod(1);
    return 0;
}

int main(int argc, char** argv) {
    using DpiFn = BOOL(WINAPI*)(HANDLE);
    auto dpi = (DpiFn)(void*)GetProcAddress(GetModuleHandleA("user32"), "SetProcessDpiAwarenessContext");
    if (!dpi || !dpi((HANDLE)-4)) SetProcessDPIAware();
    std::string arg = argc > 1 ? argv[1] : "";
    if (arg == "--bye") { openConsole(); farewell(); return 0; }
    if (arg == "--panel" || arg == "--boot") return runPanel(arg == "--boot");
    return runEngine(arg == "--startup");
}
