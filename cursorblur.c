// cursorblur.c - real motion blur for the Windows mouse cursor.
//
// At rest you see the real Windows cursor, untouched. While the mouse moves, that cursor is hidden and drawn here
// instead: averaged over its recent path, like a camera shutter or a monitor with no gaps between refreshes would show it.
//
//   sampler thread   polls the cursor (position, shape, visibility) every ~0.5 ms while it moves. No global hooks.
//   render threads   one per monitor, each paced by that monitor's own vblank. Every frame shows the path at a fixed
//                    distance in the past, so consecutive frames tile exactly, whatever the refresh rate.
//   main thread      decides who draws the cursor (Windows or us) and keeps the overlay above other windows.
//
// All that is a second process ("cursorblur.exe run"). The one you start only starts it again if it fails.
//
// Build: gcc -O2 -s -mwindows cursorblur.c -o cursorblur.exe -ld3d11 -ldxgi -ldcomp -ldwmapi -lgdi32 -luser32
// Quit:  Ctrl+Alt+Shift+Q
#define INITGUID
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shellapi.h>
#include <d3d11_1.h>
#include <dxgi1_3.h>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#define TAIL_MS   26.0  // how long the blur takes to fade out behind the cursor
#define GAIN      1.6f  // 1 = physically exact brightness; higher makes a fast cursor easier to see
#define SMOOTH_MS 8.0   // the path is averaged over this window: hides whole-pixel and report-timing steps
#define REST_MS   80.0  // still for this long: give the cursor back to Windows

#define DT   0.25       // ms between path points
#define NK   400        // max blur length, in path points
#define PAD  40         // extra path points around the blur, for the smoothing window
#define NS   1024       // cursor samples kept, power of two
#define NI   8192       // max sprite copies per frame
#define NSPR 96         // cursor shapes kept (an animated cursor uses one per frame)
#define BUFS 3

static double qfreq;
static double now(void) { LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart * 1000.0 / qfreq; }

// ---------------------------------------------------------------- DirectComposition, only the calls we use (C vtables)
typedef struct Visual { struct { void *a[15]; HRESULT (WINAPI *SetContent)(struct Visual *, void *);
    HRESULT (WINAPI *AddVisual)(struct Visual *, struct Visual *, BOOL, void *); void *b[2];
    HRESULT (WINAPI *SetCompositeMode)(struct Visual *, int); } *v; } Visual;
typedef struct Target { struct { void *a[3]; HRESULT (WINAPI *SetRoot)(struct Target *, Visual *); } *v; } Target;
typedef struct Comp { struct { void *a[3]; HRESULT (WINAPI *Commit)(struct Comp *); void *b[2];
    HRESULT (WINAPI *CreateTargetForHwnd)(struct Comp *, HWND, BOOL, Target **);
    HRESULT (WINAPI *CreateVisual)(struct Comp *, Visual **); } *v; } Comp;
static const GUID IID_Comp = {0xc37ea93a, 0xe7aa, 0x450d, {0xb1, 0x6f, 0x97, 0x46, 0xcb, 0x04, 0x07, 0xf3}};
HRESULT WINAPI DCompositionCreateDevice(IDXGIDevice *, REFIID, void **);
#define DESTINATION_INVERT 1 // DCOMPOSITION_COMPOSITE_MODE: out = s(1-dst) + (1-s)dst, across windows

// ---------------------------------------------------------------- state shared by the threads
typedef struct { double t; float x, y; int spr; } Samp;           // spr -1: the app is hiding the cursor
typedef struct { float x, y; int spr; } Pt;
typedef struct { float x, y, w; } Inst;                           // one weighted copy of the sprite
typedef struct { HCURSOR id; int step, has; float w, h, hx, hy; ID3D11ShaderResourceView *tex; } Sprite;
typedef struct {
    IDXGIOutput *out; RECT r; HWND wnd; Comp *comp; Target *target; Visual *root, *vis[2];
    IDXGISwapChain2 *sc[2]; ID3D11RenderTargetView *rt[2]; HANDLE ready[2]; RECT used[2][BUFS]; int frame[2], drawn[2], late[2];
    double vb, period, kperiod; float k[NK]; int nk, up, lag, on; // lag: refreshes from Present to the screen
} Mon;

static Samp ring[NS]; static unsigned wr; static SRWLOCK ringLock = SRWLOCK_INIT;
static volatile double lastMove, drew, delay = SMOOTH_MS / 2 + 2, report = 1; // report: learned ms between mouse reports
static Sprite spr[NSPR]; static int nspr;
static Mon mon[16]; static int nmon;
static HANDLE active;                      // set while we draw the cursor
static HANDLE kick;                        // wakes the main thread when one of these changes:
static volatile LONG shown, cleared, lost; // the drawn cursor is on screen / has left it / is a shape we can't draw
static ID3D11Device *dev; static ID3D11DeviceContext1 *ctx; static CRITICAL_SECTION gpu;

// ---------------------------------------------------------------- the path
static void push(Samp s) {
    AcquireSRWLockExclusive(&ringLock); ring[wr++ & (NS - 1)] = s; ReleaseSRWLockExclusive(&ringLock);
}

// Smoothed path at T, T-DT, T-2DT... (n points). A report covers the motion since the previous one, so the cursor
// glides during the last `report` ms before each sample and stands still otherwise.
static int path(double T, Pt *g, int n) {
    float x[NK + 2 * PAD], y[NK + 2 * PAD], cx[NK + 2 * PAD + 1], cy[NK + 2 * PAD + 1];
    short id[NK + 2 * PAD];
    int m = n + 2 * PAD, hb = (int)(SMOOTH_MS / 4 / DT);
    double R = report;
    AcquireSRWLockShared(&ringLock);
    if (!wr) { ReleaseSRWLockShared(&ringLock); return 0; }
    unsigned i = wr - 1, beg = wr > NS ? wr - NS : 0;
    for (int j = 0; j < m; j++) {
        double t = T + (PAD - j) * DT;
        while (i > beg && ring[i & (NS - 1)].t > t) i--;
        Samp a = ring[i & (NS - 1)];
        x[j] = a.x; y[j] = a.y; id[j] = (short)a.spr;
        if (i + 1 < wr && a.t <= t) {
            Samp b = ring[(i + 1) & (NS - 1)];
            double s = b.t - R > a.t ? b.t - R : a.t;
            if (t > s) { float u = (float)((t - s) / (b.t - s)); x[j] += (b.x - a.x) * u; y[j] += (b.y - a.y) * u; }
        }
    }
    ReleaseSRWLockShared(&ringLock);
    for (int pass = 0; pass < 2; pass++) { // two box filters = a triangular window SMOOTH_MS wide
        cx[0] = cy[0] = 0;
        for (int j = 0; j < m; j++) { cx[j + 1] = cx[j] + (x[j] - x[0]); cy[j + 1] = cy[j] + (y[j] - y[0]); }
        float x0 = x[0], y0 = y[0];
        for (int j = 0; j < m; j++) {
            int a = j - hb < 0 ? 0 : j - hb, b = j + hb >= m ? m - 1 : j + hb;
            x[j] = x0 + (cx[b + 1] - cx[a]) / (b - a + 1); y[j] = y0 + (cy[b + 1] - cy[a]) / (b - a + 1);
        }
    }
    for (int j = 0; j < n; j++) g[j] = (Pt){x[j + PAD], y[j + PAD], id[j + PAD]};
    return n;
}

// Shutter curve: a fading tail convolved with a box one refresh wide, which makes the frames of a steady movement add up
// to perfectly even light whatever the tail looks like, and with a short one that softens the front edge.
static void make_kernel(Mon *m) {
    enum { F = 8 }; double d = DT / F; int wide = (int)(m->period / d + .5), soft = (int)(fmin(m->period, 3) / d + .5), nt = (int)(TAIL_MS / d), n = nt + wide + soft;
    if (n > NK * F) n = NK * F;
    double a[NK * F + 1], c[NK * F + 2]; double sum = 0;
    for (int i = 0; i <= n; i++) { double u = 1 - (double)i / nt; a[i] = i < nt ? u * u * u : 0; }
    for (int pass = 0; pass < 2; pass++) {
        int box = pass ? soft : wide; c[0] = 0; for (int i = 0; i <= n; i++) c[i + 1] = c[i] + a[i];
        for (int i = 0; i <= n; i++) a[i] = c[i + 1] - c[i + 1 > box ? i + 1 - box : 0];
    }
    m->nk = n / F; if (m->nk > NK - 1) m->nk = NK - 1;
    for (int j = 0; j < m->nk; j++) { double s = 0; for (int i = 0; i < F; i++) s += a[j * F + i]; m->k[j] = (float)s; sum += s; }
    for (int j = 0; j < m->nk; j++) m->k[j] /= (float)sum;
    m->kperiod = m->period;
}

// ---------------------------------------------------------------- cursor shapes
static float lin(int v) { float c = v / 255.f; return c <= .04045f ? c / 12.92f : powf((c + .055f) / 1.055f, 2.4f); }

static unsigned *draw_on(HDC dc, HCURSOR c, int step, int w, int h, int bg, HBITMAP *out) {
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB}}; unsigned *px;
    *out = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    memset(px, bg, (size_t)w * h * 4);
    HGDIOBJ old = SelectObject(dc, *out); DrawIconEx(dc, 0, 0, c, w, h, step, NULL, DI_NORMAL); GdiFlush();
    SelectObject(dc, old); return px;
}

// Each pixel is stored as the light it gives on a black and on a white background. Averaging those (instead of colour
// and alpha) keeps the blur right in linear light, and a still cursor comes out identical to the original.
static int load_sprite(HCURSOR c, int step) {
    ICONINFO ii; BITMAP bm; static float L[256]; if (!L[255]) for (int i = 0; i < 256; i++) L[i] = lin(i);
    if (!c || !GetIconInfo(c, &ii)) return -1;
    GetObject(ii.hbmColor ? ii.hbmColor : ii.hbmMask, sizeof bm, &bm);
    int w = bm.bmWidth, h = ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2; // mono cursors stack two masks
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    DeleteObject(ii.hbmMask);
    if (w <= 0 || h <= 0 || w > 512 || h > 512) return -1;
    HDC dc = CreateCompatibleDC(NULL); HBITMAP hb, hw;
    unsigned *b = draw_on(dc, c, step, w, h, 0, &hb), *wt = draw_on(dc, c, step, w, h, 255, &hw);
    unsigned short *px = calloc((size_t)w * h * 8, 2), *p = px, *q = px + (size_t)w * h * 4; int has = 0, x0 = w - 1, y0 = h - 1, x1 = 0, y1 = 0;
    for (int i = 0; i < w * h; i++, p += 4, q += 4) {
        int gb = b[i] >> 8 & 255, gw = wt[i] >> 8 & 255, x = i % w, y = i / w;
        if (!(b[i] & 0xffffff) && gw == 255) continue; // empty
        if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
        q[1] = 65535; // the cursor covers this pixel
        if (gb > gw) { q[0] = (unsigned short)((gb - gw) * 257); has |= 2; continue; } // flips what's under it (I-beam)
        for (int k = 0; k < 3; k++) p[k] = (unsigned short)(L[b[i] >> (16 - 8 * k) & 255] * 65535 + .5f);
        p[3] = (unsigned short)((255 - gw) * 257); has |= 1;
    }
    if (!has) x0 = y0 = x1 = y1 = 0;
    int tw = x1 - x0 + 1, th = y1 - y0 + 1; size_t at = ((size_t)y0 * w + x0) * 4; // only the part that has something in it
    D3D11_TEXTURE2D_DESC td = {tw, th, 1, 2, DXGI_FORMAT_R16G16B16A16_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE};
    D3D11_SUBRESOURCE_DATA sd[2] = {{px + at, w * 8, 0}, {px + (size_t)w * h * 4 + at, w * 8, 0}};
    ID3D11Texture2D *t; ID3D11ShaderResourceView *v = NULL;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &td, sd, &t))) {
        ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t, NULL, &v); ID3D11Texture2D_Release(t);
    }
    free(px); DeleteObject(hb); DeleteObject(hw); DeleteDC(dc);
    if (!v) return -1;
    EnterCriticalSection(&gpu);
    int n = nspr++ % NSPR; if (spr[n].tex) ID3D11ShaderResourceView_Release(spr[n].tex);
    spr[n] = (Sprite){c, step, has, (float)tw, (float)th, (float)((int)ii.xHotspot - x0), (float)((int)ii.yHotspot - y0), v};
    LeaveCriticalSection(&gpu);
    return n;
}

typedef HCURSOR (WINAPI *FrameInfo_t)(HCURSOR, LPCWSTR, DWORD, DWORD *, DWORD *); // undocumented: animated cursors
static FrameInfo_t pFrameInfo;

static int sprite_of(HCURSOR c, double t) {
    static HCURSOR last; static int idx = -1, steps; static DWORD rate;
    int step = 0;
    if (c != last || idx < 0 || spr[idx].id != c) {
        DWORD n = 1; rate = 0; steps = pFrameInfo && pFrameInfo(c, NULL, 0, &rate, &n) && n > 1 && n < NSPR / 2 ? (int)n : 1;
        last = c;
    }
    if (steps > 1) step = (int)fmod(t / (1000.0 / 60 * (rate ? rate : 1)), steps);
    if (idx >= 0 && spr[idx].id == c && spr[idx].step == step) return idx;
    for (int i = 0; i < NSPR; i++) if (spr[i].tex && spr[i].id == c && spr[i].step == step) return idx = i;
    return idx = load_sprite(c, step);
}

// ---------------------------------------------------------------- sampling
static Samp cur; // latest sample (sampler thread, and main while it is parked)

static void sample(void) {
    CURSORINFO ci = {sizeof ci}; int ok = GetCursorInfo(&ci);
    double t = now(); Samp s = {t, cur.x, cur.y, -1};
    if (ok) { s.x = (float)ci.ptScreenPos.x; s.y = (float)ci.ptScreenPos.y; }
    if (ok && ci.flags == CURSOR_SHOWING && ci.hCursor && (s.spr = sprite_of(ci.hCursor, t)) < 0) { lost = 1; SetEvent(kick); }
    float d = hypotf(s.x - cur.x, s.y - cur.y); double dt = t - cur.t;
    double want = SMOOTH_MS / 2 + report + 1.2, dd = want - delay, lim = fmin(dt, 5) * .01; // glide, never jump
    delay += dd > lim ? lim : dd < -lim ? -lim : dd;
    if (d == 0 && s.spr == cur.spr) return;
    if (d > 0) lastMove = t;
    if (d >= 2 && dt < 20) report += (fmax(.6, fmin(dt, 16)) - report) * .02; // slower reports only mean slower motion
    if (d > 400) { AcquireSRWLockExclusive(&ringLock); wr = 0; ReleaseSRWLockExclusive(&ringLock); } // warped, not moved
    push(cur = s);
}

static DWORD WINAPI sampler(void *arg) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HANDLE tm = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;) {
        WaitForSingleObject(active, INFINITE);
        sample();
        LARGE_INTEGER due = {.QuadPart = -4000}; // 0.4 ms asks for the finest step the timer has (~0.55 ms)
        SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE); WaitForSingleObject(tm, 5);
    }
    return 0;
}

// ---------------------------------------------------------------- GPU
static const char hlsl[] =
"cbuffer C : register(b0) { float4 view, sp; };\n" // view: 2/size, origin   sp: sprite size, hotspot
"Texture2DArray<float4> tex : register(t0); SamplerState smp : register(s0);\n"
"struct V { float4 p : SV_Position; float2 uv : A; nointerpolation float w : B; };\n"
"V vs(uint id : SV_VertexID, float3 i : I) {\n"
"  float2 c = float2(id & 1, id >> 1) * (sp.xy + 2) - 1, p = i.xy - sp.zw + c - view.zw;\n" // 1 px margin for the soft edge
"  V o; o.p = float4(p.x * view.x - 1, 1 - p.y * view.y, 0, 1); o.uv = c / sp.xy; o.w = i.z; return o; }\n"
"struct O { float4 n : SV_Target0; float2 c : SV_Target1; };\n"
"O add(V i) { O o; o.n = tex.Sample(smp, float3(i.uv, 0)) * i.w; o.c = tex.Sample(smp, float3(i.uv, 1)).rg * i.w; return o; }\n"
"Texture2D<float4> a0 : register(t0); Texture2D<float2> a1 : register(t1);\n"
"float4 full(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
"float4 enc(float4 l) { l = saturate(l); return l <= .0031308 ? l * 12.92 : 1.055 * pow(l, 1 / 2.4) - .055; }\n"
"float gain(float t) { t = saturate(t); return t > 0 ? (1 - pow(1 - t, GAIN)) / t : 0; }\n" // t: share of the time covered. Brightens a thin blur, leaves a still cursor alone
"float4 normal(float4 p : SV_Position) : SV_Target {\n"
"  float4 a = a0[uint2(p.xy)] * gain(a1[uint2(p.xy)].g), e = enc(a); return float4(e.rgb, saturate(a.a + e.g)); }\n"
"float4 invert(float4 p : SV_Position) : SV_Target { float2 a = a1[uint2(p.xy)]; return enc(a.r * gain(a.g)); }\n";

static ID3D11VertexShader *vsSprite, *vsFull; static ID3D11PixelShader *psAdd, *psOut[2];
static ID3D11InputLayout *layout; static ID3D11Buffer *cb, *vb; static ID3D11BlendState *additive;
static ID3D11RasterizerState *raster; static ID3D11SamplerState *sampLin;
static ID3D11RenderTargetView *accRT[2]; static ID3D11ShaderResourceView *accSRV[2]; static UINT accW, accH;
static IDXGIFactory2 *factory; static IDXGIDevice1 *dxgi;

static ID3DBlob *compile(const char *entry, const char *model) {
    ID3DBlob *b = NULL, *e = NULL; char g[32]; sprintf(g, "%f", GAIN);
    D3D_SHADER_MACRO mac[] = {{"GAIN", g}, {NULL, NULL}};
    static HRESULT (WINAPI *fn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
    if (!fn) fn = (void *)GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile");
    if (!fn || FAILED(fn(hlsl, sizeof hlsl - 1, NULL, mac, NULL, entry, model, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &e))) {
        OutputDebugStringA(e ? (char *)ID3D10Blob_GetBufferPointer(e) : "no d3dcompiler_47"); return NULL;
    }
    return b;
}
#define CODE(b) ID3D10Blob_GetBufferPointer(b)
#define SIZE(b) ID3D10Blob_GetBufferSize(b)

static int gpu_init(void) {
    ID3D11DeviceContext *c0; IDXGIAdapter *ad; ID3DBlob *b;
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &c0))) return 0;
    if (FAILED(ID3D11DeviceContext_QueryInterface(c0, &IID_ID3D11DeviceContext1, (void **)&ctx))) return 0;
    ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice1, (void **)&dxgi); IDXGIDevice1_SetGPUThreadPriority(dxgi, 7);
    IDXGIDevice1_GetAdapter(dxgi, &ad); IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&factory);
    if (!(b = compile("vs", "vs_4_0"))) return 0;
    ID3D11Device_CreateVertexShader(dev, CODE(b), SIZE(b), NULL, &vsSprite);
    D3D11_INPUT_ELEMENT_DESC il = {"I", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1};
    ID3D11Device_CreateInputLayout(dev, &il, 1, CODE(b), SIZE(b), &layout);
    if (!(b = compile("full", "vs_4_0"))) return 0;
    ID3D11Device_CreateVertexShader(dev, CODE(b), SIZE(b), NULL, &vsFull);
    if (!(b = compile("add", "ps_4_0"))) return 0;
    ID3D11Device_CreatePixelShader(dev, CODE(b), SIZE(b), NULL, &psAdd);
    if (!(b = compile("normal", "ps_4_0"))) return 0;
    ID3D11Device_CreatePixelShader(dev, CODE(b), SIZE(b), NULL, &psOut[0]);
    if (!(b = compile("invert", "ps_4_0"))) return 0;
    ID3D11Device_CreatePixelShader(dev, CODE(b), SIZE(b), NULL, &psOut[1]);
    D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER}; ID3D11Device_CreateBuffer(dev, &bd, NULL, &cb);
    bd = (D3D11_BUFFER_DESC){NI * sizeof(Inst), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE}; ID3D11Device_CreateBuffer(dev, &bd, NULL, &vb);
    D3D11_BLEND_DESC bl = {0}; bl.RenderTarget[0] = (D3D11_RENDER_TARGET_BLEND_DESC){TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 15};
    ID3D11Device_CreateBlendState(dev, &bl, &additive);
    D3D11_RASTERIZER_DESC rd = {D3D11_FILL_SOLID, D3D11_CULL_NONE}; rd.ScissorEnable = TRUE; ID3D11Device_CreateRasterizerState(dev, &rd, &raster);
    D3D11_SAMPLER_DESC sd = {D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_BORDER, D3D11_TEXTURE_ADDRESS_BORDER, D3D11_TEXTURE_ADDRESS_BORDER, 0, 1, D3D11_COMPARISON_NEVER};
    ID3D11Device_CreateSamplerState(dev, &sd, &sampLin);
    return 1;
}

static void acc_init(UINT w, UINT h) { // off-screen sum of all the copies, big enough for any monitor
    DXGI_FORMAT f[2] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT};
    for (int i = 0; i < 2; i++) {
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, f[i], {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE}; ID3D11Texture2D *t;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &t))) return;
        ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)t, NULL, &accRT[i]);
        ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t, NULL, &accSRV[i]); ID3D11Texture2D_Release(t);
    }
    accW = w; accH = h;
}

// Layer 0 blends normally, layer 1 inverts what's behind it. Created on first use: most monitors never need the second.
static int layer_init(Mon *m, int k) {
    if (m->sc[k]) return 1;
    IDXGISwapChain1 *s; ID3D11Texture2D *t;
    DXGI_SWAP_CHAIN_DESC1 sd = {m->r.right - m->r.left, m->r.bottom - m->r.top, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, BUFS,
        DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, DXGI_ALPHA_MODE_PREMULTIPLIED, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT};
    if (FAILED(IDXGIFactory2_CreateSwapChainForComposition(factory, (IUnknown *)dev, &sd, NULL, &s))) return 0;
    IDXGISwapChain1_QueryInterface(s, &IID_IDXGISwapChain2, (void **)&m->sc[k]); IDXGISwapChain1_Release(s);
    IDXGISwapChain2_SetMaximumFrameLatency(m->sc[k], 1); m->ready[k] = IDXGISwapChain2_GetFrameLatencyWaitableObject(m->sc[k]);
    IDXGISwapChain2_GetBuffer(m->sc[k], 0, &IID_ID3D11Texture2D, (void **)&t);
    ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)t, NULL, &m->rt[k]); ID3D11Texture2D_Release(t);
    m->comp->v->CreateVisual(m->comp, &m->vis[k]); m->vis[k]->v->SetContent(m->vis[k], m->sc[k]);
    if (k) m->vis[k]->v->SetCompositeMode(m->vis[k], DESTINATION_INVERT);
    m->root->v->AddVisual(m->root, m->vis[k], FALSE, NULL); m->comp->v->Commit(m->comp);
    return 1;
}

typedef struct { int first, n, spr; } Run; // consecutive copies of the same shape
typedef struct { Inst in[NI]; Run run[NSPR]; int n, runs, has[2]; RECT box; } Frame; // has: something to draw in each layer

// The frame that shows the cursor at time T: copies of its shape along the recent path, weighted by the shutter curve.
static void build(const Mon *m, double T, Frame *f) {
    Pt g[NK]; LONG w = m->r.right - m->r.left, h = m->r.bottom - m->r.top;
    f->n = f->runs = f->has[0] = f->has[1] = 0; f->box = (RECT){w, h, 0, 0};
    if (!path(T, g, m->nk + 1)) return;
    for (int j = 0; j < m->nk; j++) {
        Pt a = g[j], b = g[j + 1]; if (a.spr < 0 || !(m->k[j] > 0)) continue;
        const Sprite *s = &spr[a.spr]; float d = hypotf(b.x - a.x, b.y - a.y); int c = d > .34f ? (int)ceilf(d * 3) : 1; // three copies per pixel: no comb pattern even with a 1 px line
        RECT q = {(LONG)floorf(fminf(a.x, b.x) - s->hx) - 1, (LONG)floorf(fminf(a.y, b.y) - s->hy) - 1,
                  (LONG)ceilf(fmaxf(a.x, b.x) - s->hx + s->w) + 1, (LONG)ceilf(fmaxf(a.y, b.y) - s->hy + s->h) + 1}, all = {0, 0, w, h};
        OffsetRect(&q, -m->r.left, -m->r.top); if (!IntersectRect(&q, &q, &all)) continue;
        if (!f->runs || f->run[f->runs - 1].spr != a.spr) { if (f->runs == NSPR) break; f->run[f->runs++] = (Run){f->n, 0, a.spr}; }
        Run *r = &f->run[f->runs - 1]; Inst *last = &f->in[f->n - 1]; if (c > NI - f->n) c = NI - f->n;
        if (d == 0 && r->n && last->x == a.x && last->y == a.y) last->w += m->k[j]; // standing still: one crisp copy
        else for (int i = 0; i < c; i++, r->n++) { float u = (i + .5f) / c; f->in[f->n++] = (Inst){a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u, m->k[j] / c}; }
        UnionRect(&f->box, &f->box, &q); f->has[0] |= s->has & 1; f->has[1] |= s->has >> 1;
    }
}

static const FLOAT zero[4];

static void sum(const Mon *m, const Frame *f) { // adds up all the copies, in linear light
    D3D11_VIEWPORT vp = {0, 0, (float)accW, (float)accH, 0, 1}; ID3D11ShaderResourceView *none[2] = {0}; UINT st = sizeof(Inst), off = 0; D3D11_MAPPED_SUBRESOURCE mp;
    if (FAILED(ID3D11DeviceContext1_Map(ctx, (ID3D11Resource *)vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return;
    memcpy(mp.pData, f->in, f->n * sizeof *f->in); ID3D11DeviceContext1_Unmap(ctx, (ID3D11Resource *)vb, 0);
    ID3D11DeviceContext1_PSSetShaderResources(ctx, 0, 2, none);
    for (int i = 0; i < 2; i++) ID3D11DeviceContext1_ClearView(ctx, (ID3D11View *)accRT[i], zero, &f->box, 1);
    ID3D11DeviceContext1_OMSetRenderTargets(ctx, 2, accRT, NULL); ID3D11DeviceContext1_OMSetBlendState(ctx, additive, NULL, ~0u);
    ID3D11DeviceContext1_RSSetState(ctx, raster); ID3D11DeviceContext1_RSSetViewports(ctx, 1, &vp); ID3D11DeviceContext1_RSSetScissorRects(ctx, 1, &f->box);
    ID3D11DeviceContext1_IASetInputLayout(ctx, layout); ID3D11DeviceContext1_IASetVertexBuffers(ctx, 0, 1, &vb, &st, &off); ID3D11DeviceContext1_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext1_VSSetShader(ctx, vsSprite, NULL, 0); ID3D11DeviceContext1_VSSetConstantBuffers(ctx, 0, 1, &cb);
    ID3D11DeviceContext1_PSSetShader(ctx, psAdd, NULL, 0); ID3D11DeviceContext1_PSSetSamplers(ctx, 0, 1, &sampLin);
    for (int i = 0; i < f->runs; i++) {
        const Sprite *s = &spr[f->run[i].spr]; float c[8] = {2.f / accW, 2.f / accH, (float)m->r.left, (float)m->r.top, s->w, s->h, s->hx, s->hy};
        ID3D11DeviceContext1_UpdateSubresource(ctx, (ID3D11Resource *)cb, 0, NULL, c, 0, 0); ID3D11DeviceContext1_PSSetShaderResources(ctx, 0, 1, &s->tex);
        ID3D11DeviceContext1_DrawInstanced(ctx, 4, f->run[i].n, 0, f->run[i].first);
    }
}

static void resolve(const Mon *m, const Frame *f, int layer) { // the sum, as screen colours
    D3D11_VIEWPORT vp = {0, 0, (float)(m->r.right - m->r.left), (float)(m->r.bottom - m->r.top), 0, 1};
    ID3D11DeviceContext1_OMSetRenderTargets(ctx, 1, &m->rt[layer], NULL); ID3D11DeviceContext1_OMSetBlendState(ctx, NULL, NULL, ~0u);
    ID3D11DeviceContext1_RSSetViewports(ctx, 1, &vp); ID3D11DeviceContext1_RSSetScissorRects(ctx, 1, &f->box);
    ID3D11DeviceContext1_IASetInputLayout(ctx, NULL); ID3D11DeviceContext1_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext1_VSSetShader(ctx, vsFull, NULL, 0); ID3D11DeviceContext1_PSSetShader(ctx, psOut[layer], NULL, 0); ID3D11DeviceContext1_PSSetShaderResources(ctx, 0, 2, accSRV);
    ID3D11DeviceContext1_Draw(ctx, 3, 0);
}

static void present(Mon *m, const Frame *f, int layer) {
    RECT *used = m->used[layer], *mine = &used[m->frame[layer] % BUFS], prev = used[(m->frame[layer] + BUFS - 1) % BUFS], dirty;
    ID3D11DeviceContext1_ClearView(ctx, (ID3D11View *)m->rt[layer], zero, mine, 1); // what this buffer showed BUFS frames ago
    SetRectEmpty(mine); if (f->has[layer]) { resolve(m, f, layer); *mine = f->box; }
    int partial = UnionRect(&dirty, &prev, mine) && m->frame[layer] >= BUFS;
    DXGI_PRESENT_PARAMETERS pp = {partial, partial ? &dirty : NULL, NULL, NULL};
    if (SUCCEEDED(IDXGISwapChain2_Present1(m->sc[layer], 1, 0, &pp))) { m->frame[layer]++; if (f->n) drew = now(); }
    m->drawn[layer] = f->has[layer];
}

// Has DWM taken the last frame? If it is behind, skip this one rather than queue it (but never wait forever).
static int ready(Mon *m, int k) {
    if (WaitForSingleObject(m->ready[k], (DWORD)(m->period * .6) + 1) != WAIT_OBJECT_0 && ++m->late[k] < 8) return 0;
    m->late[k] = 0; return 1;
}

static DWORD WINAPI render(void *arg) {
    Mon *m = arg; Frame *f = malloc(sizeof *f);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    layer_init(m, 0); // now, not in the middle of the first movement
    for (;;) {
        if (!m->drawn[0] && !m->drawn[1]) {
            if (m->up) { m->up = 0; if (m->lag > 1) IDXGIOutput_WaitForVBlank(m->out); cleared = 1; SetEvent(kick); }
            WaitForSingleObject(active, INFINITE);
        }
        double t0 = now(); IDXGIOutput_WaitForVBlank(m->out);
        double t = now(), n = floor((t - m->vb) / m->period + .5), e;
        if (t - t0 < .05 && t - m->vb < m->period / 2) { Sleep(1); continue; } // monitor asleep: the wait returns at once
        if (n < 1) n = 1;
        e = t - (m->vb + n * m->period); // follow the vblank grid, not our own wake-up jitter
        if (fabs(e) > m->period * .45 || n > 50) m->vb = t;
        else { m->vb += n * m->period + e * .05; m->period += e * .002 / n; }
        if (fabs(m->period - m->kperiod) > m->kperiod * .002) make_kernel(m);

        if (WaitForSingleObject(active, 0) == WAIT_OBJECT_0) build(m, m->vb - delay, f); else f->n = f->has[0] = f->has[1] = 0;
        int go[2]; for (int k = 0; k < 2; k++) go[k] = (f->has[k] || m->drawn[k]) && layer_init(m, k) && ready(m, k);
        if (!go[0] && !go[1]) continue;
        EnterCriticalSection(&gpu);
        if (f->n) sum(m, f);
        for (int k = 0; k < 2; k++) if (go[k]) present(m, f, k);
        LeaveCriticalSection(&gpu);
        if (f->n && ++m->up > m->lag && !shown) { shown = 1; SetEvent(kick); } // after a stop shorter than a refresh, up just keeps counting
    }
    return 0;
}

// ---------------------------------------------------------------- windows, z-order, games
typedef BOOL (WINAPI *Band_t)(HWND, DWORD *); static Band_t pBand; // undocumented, read-only: z-order band of a window

static int ours(HWND h) { for (int i = 0; i < nmon; i++) if (mon[i].wnd == h) return 1; return 0; }

static void raise_overlay(Mon *m) {
    m->on = 1; SetWindowPos(m->wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOSENDCHANGING);
}

static void hide_overlays(void) { for (int i = 0; i < nmon; i++) if (mon[i].on) { mon[i].on = 0; ShowWindow(mon[i].wnd, SW_HIDE); } }

// Keeps the overlay on top around the cursor: if anything in our own z-order band opened above it, climb over.
// Start, search, notifications... live in bands we can't reach (without UIAccess): returns 1 if the cursor is over one.
static int covered(POINT p) {
    DWORD mine = 1, band; int over = 0;
    for (int k = 0; k < nmon; k++) {
        Mon *m = &mon[k]; RECT z = m->r; InflateRect(&z, 300, 300); // a neighbour gets ready before the cursor arrives
        if (!PtInRect(&z, p)) continue;
        if (!m->on) raise_overlay(m);
        if (!PtInRect(&m->r, p) || !pBand) continue;
        int up = 0; pBand(m->wnd, &mine);
        for (HWND q = m->wnd; !up && (q = GetWindow(q, GW_HWNDPREV));) {
            int cloaked = 0; RECT r; if (ours(q) || !IsWindowVisible(q) || !pBand(q, &band) || band != mine) continue;
            DwmGetWindowAttribute(q, DWMWA_CLOAKED, &cloaked, sizeof cloaked); up = !cloaked && GetWindowRect(q, &r) && !IsRectEmpty(&r);
        }
        if (up) raise_overlay(m);
        // GetWindow and EnumWindows leave the shell's panels out of the list, so ask what is under both ends of the arrow.
        for (int i = 0; i < 2 && mine == 1; i++) { POINT c = {p.x + i * 11, p.y + i * 17}; over |= pBand(GetAncestor(WindowFromPoint(c), GA_ROOT), &band) && band > 1; }
    }
    return over;
}

static int game(POINT p) {
    HWND f = GetForegroundWindow(); char cls[16] = ""; MONITORINFO mi = {sizeof mi}; RECT c, r, u; if (!f) return 0;
    GetWindowRect(f, &r); InflateRect(&r, 8, 8); GetClipCursor(&c);
    if ((c.right - c.left < GetSystemMetrics(SM_CXVIRTUALSCREEN) || c.bottom - c.top < GetSystemMetrics(SM_CYVIRTUALSCREEN)) && UnionRect(&u, &c, &r) && EqualRect(&u, &r)) return 1; // mouse locked inside a window
    if (IsZoomed(f)) return 0; // maximized apps are not games
    GetClassNameA(f, cls, sizeof cls); if (!strcmp(cls, "Progman") || !strcmp(cls, "WorkerW")) return 0; // the desktop
    GetMonitorInfo(MonitorFromWindow(f, MONITOR_DEFAULTTONEAREST), &mi); InflateRect(&r, -8, -8);
    return PtInRect(&mi.rcMonitor, p) && UnionRect(&u, &r, &mi.rcMonitor) && EqualRect(&u, &r); // full screen, where the mouse is
}

static int displayChanged;
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DISPLAYCHANGE) displayChanged = 1;
    if (m == WM_SETTINGCHANGE && w == SPI_SETCURSORS) { EnterCriticalSection(&gpu); for (int i = 0; i < NSPR; i++) spr[i].id = NULL; LeaveCriticalSection(&gpu); }
    return DefWindowProcA(h, m, w, l);
}

static void monitors_init(HINSTANCE hi) {
    IDXGIAdapter1 *ad; IDXGIOutput *o; IDXGIFactory1 *f; UINT mw = 0, mh = 0;
    WNDCLASSA wc = {0, wndproc, 0, 0, hi, 0, 0, 0, 0, "cursorblur"}; RegisterClassA(&wc);
    CreateWindowExA(WS_EX_TOOLWINDOW, "cursorblur", "", WS_POPUP, 0, 0, 0, 0, NULL, NULL, hi, NULL); // hears about display changes even with no monitor
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f))) return;
    for (UINT a = 0; IDXGIFactory1_EnumAdapters1(f, a, &ad) == S_OK; a++)
        for (UINT i = 0; nmon < 16 && IDXGIAdapter1_EnumOutputs(ad, i, &o) == S_OK; i++) {
            DXGI_OUTPUT_DESC d; IDXGIOutput_GetDesc(o, &d); if (!d.AttachedToDesktop) continue;
            Mon *m = &mon[nmon]; DEVMODEW dm = {.dmSize = sizeof dm}; EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &dm);
            m->out = o; m->r = d.DesktopCoordinates; m->period = 1000.0 / (dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60); make_kernel(m);
            UINT w = m->r.right - m->r.left, h = m->r.bottom - m->r.top; if (w > mw) mw = w; if (h > mh) mh = h;
            m->wnd = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, "cursorblur", "", WS_POPUP, m->r.left, m->r.top, w, h, NULL, NULL, hi, NULL);
            SetPropA(m->wnd, "NonRudeHWND", (HANDLE)1); // covers the monitor, but tell the shell it isn't a full-screen app
            if (FAILED(DCompositionCreateDevice((IDXGIDevice *)dxgi, &IID_Comp, (void **)&m->comp)) || FAILED(m->comp->v->CreateTargetForHwnd(m->comp, m->wnd, TRUE, &m->target))) continue;
            m->comp->v->CreateVisual(m->comp, &m->root); m->target->v->SetRoot(m->target, m->root); m->comp->v->Commit(m->comp); nmon++;
        }
    double fast = 1e9; for (int i = 0; i < nmon; i++) fast = fmin(fast, mon[i].period);
    for (int i = 0; i < nmon; i++) mon[i].lag = mon[i].period < fast * 1.02 ? 2 : 1; // DWM composes at the fastest rate: only there it adds a refresh
    acc_init(mw, mh);
}

// ---------------------------------------------------------------- who draws the cursor
static BOOL (WINAPI *pMagShow)(BOOL);
static void windows_cursor(int show) { // Windows undoes this by itself if we die
    static int is = 1; BOOL shadow; POINT p; if (is == show) return;
    is = show; pMagShow(show); if (!show) return;
    // That alone may leave it hidden until it moves or changes shape: if it was hidden while still, or while something
    // captures the screen. Setting its shadow and its position to what they already are makes Windows draw it now.
    if (SystemParametersInfoA(SPI_GETCURSORSHADOW, 0, &shadow, 0)) SystemParametersInfoA(SPI_SETCURSORSHADOW, 0, (void *)(INT_PTR)shadow, 0);
    if (GetCursorPos(&p)) SetCursorPos(p.x, p.y);
}

#define START_OVER 2 // exit code
static void restart(void) { windows_cursor(1); ExitProcess(START_OVER); } // new display layout or lost GPU

static int keep_running(void) { // until it is closed on purpose
    static WCHAR me[32768]; GetModuleFileNameW(NULL, me, 32768); DWORD wait = 500;
    MSG m; PostThreadMessageA(GetCurrentThreadId(), WM_NULL, 0, 0); GetMessageA(&m, NULL, 0, 0); // we have started: no busy cursor
    for (;;) {
        SHELLEXECUTEINFOW e = {.cbSize = sizeof e, .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI, .lpFile = me, .lpParameters = L"run", .nShow = SW_SHOWNORMAL};
        DWORD code = 1; double t = now(); // CreateProcess can't start a program with UIAccess
        if (ShellExecuteExW(&e) && e.hProcess) { WaitForSingleObject(e.hProcess, INFINITE); GetExitCodeProcess(e.hProcess, &code); CloseHandle(e.hProcess); }
        if (!code || GetSystemMetrics(SM_SHUTTINGDOWN)) return 0;
        if (code == START_OVER) continue;
        wait = now() - t > 60000 ? 1000 : min(wait * 2, 30000); // it fails as soon as it starts: try less and less often
        Sleep(wait); // at least a second, so that ending both processes at once works
    }
}

static void CALLBACK on_event(HWINEVENTHOOK h, DWORD e, HWND w, LONG obj, LONG ch, DWORD tid, DWORD t) {} // only wakes the main loop

static void selftest(void) {
    for (int hz = 100; hz <= 400; hz += 100) { // steady motion must leave even light at any refresh rate
        Mon m = {.period = 1000.0 / hz}; make_kernel(&m); double lo = 9, hi = 0;
        for (double ph = 0; ph < m.period; ph += DT) { double s = 0; for (double a = ph; a < m.nk * DT; a += m.period) s += m.k[(int)(a / DT)]; lo = fmin(lo, s); hi = fmax(hi, s); }
        assert(hi / lo < 1.02);
    }
    Pt g[4]; ring[0] = (Samp){0, 0, 0, 0}; ring[1] = (Samp){1000, 0, 0, 0}; ring[2] = (Samp){1001, 100, 0, 0}; wr = 3;
    path(900, g, 1); assert(g[0].x == 0); path(1100, g, 1); assert(g[0].x == 100); path(1000.5, g, 1); assert(fabsf(g[0].x - 50) < 2); wr = 0; // glides through a report
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); qfreq = (double)f.QuadPart; selftest();
    if (!strstr(cmd, "run")) {
        HANDLE mx = CreateMutexA(NULL, FALSE, "cursorblur-single-instance");
        if (!mx || WaitForSingleObject(mx, 0) == WAIT_TIMEOUT) return 0; // no handle: the running one is the installed copy, out of our reach
        return keep_running();
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HMODULE mag = LoadLibraryA("magnification.dll"), u32 = GetModuleHandleA("user32");
    BOOL (WINAPI *magInit)(void) = (void *)GetProcAddress(mag, "MagInitialize"); pMagShow = (void *)GetProcAddress(mag, "MagShowSystemCursor");
    pBand = (Band_t)GetProcAddress(u32, "GetWindowBand"); pFrameInfo = (FrameInfo_t)GetProcAddress(u32, "GetCursorFrameInfo");
    InitializeCriticalSection(&gpu); active = CreateEventA(NULL, TRUE, FALSE, NULL); kick = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!magInit || !pMagShow || !magInit() || !gpu_init()) { MessageBoxA(NULL, "cursorblur needs Direct3D 11 and Windows 10 or later.", "cursorblur", MB_ICONERROR); return 0; }
    monitors_init(hi);
    RegisterHotKey(NULL, 1, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'Q');
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    CreateThread(NULL, 0, sampler, NULL, 0, NULL);
    for (int i = 0; i < nmon; i++) CreateThread(NULL, 0, render, &mon[i], 0, NULL);

    enum { REST, MOVING, LANDING, OFF } st = REST; // OFF: Windows keeps the cursor until it is still again
    POINT p; GetCursorPos(&p); double since = 0, seen = 0, blind = 0, nextGame = 0; int inGame = 0, failed = 0; HWINEVENTHOOK wake = NULL; HMONITOR where = NULL;
    for (;;) {
        // At rest, sleep until Windows says the cursor moved. While it moves, look around every 4 ms or when a render thread has news.
        if (st == REST && !wake) wake = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, NULL, on_event, 0, 0, WINEVENT_OUTOFCONTEXT);
        if (st != REST && wake) { UnhookWinEvent(wake); wake = NULL; }
        if (st == REST) MsgWaitForMultipleObjects(0, NULL, FALSE, 15, QS_ALLINPUT); else WaitForSingleObject(kick, st == OFF ? 25 : 4);
        for (MSG m; PeekMessageA(&m, NULL, 0, 0, PM_REMOVE); DispatchMessageA(&m)) if (m.message == WM_HOTKEY) { windows_cursor(1); return 0; }
        double t = now(); CURSORINFO ci = {sizeof ci}; POINT last = p;
        int visible = GetCursorInfo(&ci) && ci.flags == CURSOR_SHOWING && ci.hCursor; if (ci.flags || ci.ptScreenPos.x || ci.ptScreenPos.y) p = ci.ptScreenPos;
        int dist = abs(p.x - last.x) + abs(p.y - last.y);
        HMONITOR here = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
        if (t >= nextGame || here != where) { inGame = game(p); nextGame = t + 1000; where = here; } // once a second is plenty
        if (visible) seen = t; else blind = t;
        switch (st) {
        case REST:
            if (displayChanged && t - since > 1500) restart();
            if (t - since > 2000) hide_overlays(); // out of the way of videos and games
            if (!dist) break;
            if (inGame || covered(p)) { st = OFF; since = t; break; }
            if (dist > 60) last = p; // noticed late: start from here instead of replaying the way
            AcquireSRWLockExclusive(&ringLock); wr = 0; ReleaseSRWLockExclusive(&ringLock);
            cur = (Samp){t - 1000, (float)last.x, (float)last.y, visible ? sprite_of(ci.hCursor, t) : -1}; push(cur); cur.t = t - 1; push(cur); // it was here until now
            if (!visible) windows_cursor(0); // the app is hiding it (video players do): when it comes back, it's ours
            shown = lost = 0; seen = blind = drew = lastMove = t; SetEvent(active); st = MOVING;
            break;
        case MOVING:
            if (visible && shown) { windows_cursor(0); failed = 0; }
            if (cur.spr < 0 || !spr[cur.spr].has) blind = t; // a blank shape: nothing to draw
            if (visible && t - fmax(drew, blind) > 200) { lost = 1; if (++failed == 3) restart(); } // should be drawing and isn't: did the GPU go away?
            if (inGame || lost || covered(p) || t - seen > 400) { windows_cursor(1); ResetEvent(active); st = OFF; since = t; break; }
            if (t - lastMove < REST_MS) break;
            since = t; st = LANDING; cleared = 0;
            if (cur.spr >= 0 && spr[cur.spr].has & 2) ResetEvent(active); // two inverting cursors cancel out: ours leaves first
            else windows_cursor(1);                                       // anything else: both show the same thing for a moment
            break;
        case LANDING:
            if (WaitForSingleObject(active, 0) == WAIT_OBJECT_0) {
                if (t - lastMove < REST_MS) { windows_cursor(0); st = MOVING; }
                else if (t - since > 12) { ResetEvent(active); since = t; st = REST; }
            } else if (cleared || t - since > 30) { windows_cursor(1); since = t; st = REST; }
            break;
        case OFF:
            if (dist) since = t;
            if (inGame) hide_overlays(); // let full-screen games present directly
            if (!inGame && visible && t - since > REST_MS && !covered(p)) { since = t; st = REST; }
        }
    }
}
