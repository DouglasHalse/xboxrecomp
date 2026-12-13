/*
 * D3D11 presentation for the framebuffer window (fb_present.c).
 *
 * GDI shows each frame with StretchDIBits on a 16 ms timer, scaled on the
 * CPU. This puts a D3D11 device and a swap chain on the same window and
 * presents the flipped frame through it, vsync-paced. The frame (the guest's
 * A8R8G8B8, i.e. B8G8R8A8 in memory order) is uploaded into its own texture
 * and drawn into a back buffer the size of the window's client area,
 * letterboxed to the frame's aspect ratio on black -- the window can be any
 * size (or borderless fullscreen) without stretching the picture.
 *
 * Opt-in with RECOMP_D3D_PRESENT=1; anything that fails falls back to GDI.
 * Linear filtering, RECOMP_PRESENT_FILTER=point for sharp pixels;
 * RECOMP_PRESENT_VSYNC=0 presents without waiting for the display, as the
 * SDL window does.
 */
#if defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_5.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gpu_present.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

static ID3D11Device             *s_dev;
static ID3D11DeviceContext      *s_ctx;
static IDXGISwapChain           *s_chain;
/* Flip model (DXGI 1.2+): FLIP_DISCARD, three buffers, the frame-latency
 * waitable object, and tearing allowed when the system supports it -- what
 * variable refresh needs in a window and what keeps the compositor from
 * adding a frame. 0 = the old blt-model DISCARD chain (fallback).
 * (SSX3-recomp PR #25) */
static int                       s_flip;
static UINT                      s_chain_flags;  /* ResizeBuffers must repeat them */
static int                       s_tearing;
static HANDLE                    s_latency;      /* frame-latency waitable object */
static LONGLONG                  s_qpc_freq;
static ID3D11RenderTargetView   *s_rtv;
static ID3D11Texture2D          *s_frame;      /* the guest frame, w x h */
static ID3D11ShaderResourceView *s_srv;
static ID3D11SamplerState       *s_samp;
static ID3D11VertexShader       *s_vs;
static ID3D11PixelShader        *s_ps;
static ID3D11PixelShader        *s_ps_gamma;   /* + the title's gamma ramp */
static ID3D11Texture2D          *s_lut;        /* 256 x 1, the ramp (fb_gamma.c) */
static ID3D11ShaderResourceView *s_lut_srv;
static unsigned                  s_lut_serial = ~0u;
static char                      s_capture[MAX_PATH];  /* gpu_present_capture: pending */
static volatile LONG             s_capture_pending;

/* The next presented image (back buffer: letterbox, overlay and gamma
 * included -- what the window shows) as a PNG (path ending in .png) or a
 * 24-bit BMP, written on a thread of its own. RECOMP_SNAP_PRESENTED=1
 * routes the snapshot trigger here (fb_present.c). */
void gpu_present_capture(const char *path)
{
    strncpy(s_capture, path, sizeof s_capture - 1);
    s_capture[sizeof s_capture - 1] = 0;
    InterlockedExchange(&s_capture_pending, 1);
}

/* A captured frame written to disk on its own thread: a PNG (Windows' own
 * encoder, WIC) when the path ends in .png -- compressing 5120x1440 takes
 * a while, and the window thread must not wait for it -- else a BMP. */
typedef struct {
    char path[MAX_PATH];
    uint8_t *px;                        /* BGRA, top-down, w * 4 bytes a row */
    uint32_t w, h;
} CaptureJob;

static int path_is_png(const char *p)
{
    size_t n = strlen(p);
    return n > 4 && !_stricmp(p + n - 4, ".png");
}

static int write_png(const CaptureJob *j)
{
    IWICImagingFactory *fac = NULL;
    IWICStream *st = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *fr = NULL;
    IPropertyBag2 *props = NULL;
    WCHAR wpath[MAX_PATH];
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    uint8_t *bgr = NULL;
    uint32_t stride = j->w * 3, y, x;
    int ok = 0;
    MultiByteToWideChar(CP_ACP, 0, j->path, -1, wpath, MAX_PATH);
    if (!(bgr = (uint8_t *)malloc((size_t)stride * j->h)))
        return 0;
    for (y = 0; y < j->h; y++) {                /* drop the alpha byte */
        const uint8_t *s = j->px + (size_t)y * j->w * 4;
        uint8_t *d = bgr + (size_t)y * stride;
        for (x = 0; x < j->w; x++, s += 4, d += 3) {
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
        }
    }
    if (SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                   &IID_IWICImagingFactory, (void **)&fac))
        && SUCCEEDED(IWICImagingFactory_CreateStream(fac, &st))
        && SUCCEEDED(IWICStream_InitializeFromFilename(st, wpath, GENERIC_WRITE))
        && SUCCEEDED(IWICImagingFactory_CreateEncoder(fac, &GUID_ContainerFormatPng, NULL, &enc))
        && SUCCEEDED(IWICBitmapEncoder_Initialize(enc, (IStream *)st, WICBitmapEncoderNoCache))
        && SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &fr, &props))
        && SUCCEEDED(IWICBitmapFrameEncode_Initialize(fr, props))
        && SUCCEEDED(IWICBitmapFrameEncode_SetSize(fr, j->w, j->h))
        && SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(fr, &fmt))
        && IsEqualGUID(&fmt, &GUID_WICPixelFormat24bppBGR)
        && SUCCEEDED(IWICBitmapFrameEncode_WritePixels(fr, j->h, stride, stride * j->h, bgr))
        && SUCCEEDED(IWICBitmapFrameEncode_Commit(fr))
        && SUCCEEDED(IWICBitmapEncoder_Commit(enc)))
        ok = 1;
    if (props) IPropertyBag2_Release(props);
    if (fr) IWICBitmapFrameEncode_Release(fr);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (st) IWICStream_Release(st);
    if (fac) IWICImagingFactory_Release(fac);
    free(bgr);
    return ok;
}

static void write_bmp(const CaptureJob *j)
{
    FILE *f = fopen(j->path, "wb");
    uint32_t row = (j->w * 3u + 3u) & ~3u, img = row * j->h, total = 54u + img, y, x;
    uint8_t hdr[54] = {'B', 'M'}, *line;
    if (!f)
        return;
    memcpy(hdr + 2, &total, 4); hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &j->w, 4); memcpy(hdr + 22, &j->h, 4);
    hdr[26] = 1; hdr[28] = 24; memcpy(hdr + 34, &img, 4);
    fwrite(hdr, 1, 54, f);
    line = (uint8_t *)calloc(1, row);
    for (y = j->h; line && y-- > 0;) {          /* BMP rows go bottom-up */
        const uint8_t *src = j->px + (size_t)y * j->w * 4;
        for (x = 0; x < j->w; x++) {
            line[x * 3] = src[x * 4]; line[x * 3 + 1] = src[x * 4 + 1];
            line[x * 3 + 2] = src[x * 4 + 2];
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
}

static DWORD WINAPI capture_write_thread(LPVOID arg)
{
    CaptureJob *j = (CaptureJob *)arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    char final_path[MAX_PATH];
    int png = path_is_png(j->path);
    /* written under a temporary name, renamed when complete: whoever waits
     * for the file (live.ps1 snap) never reads half of it */
    snprintf(final_path, sizeof final_path, "%s", j->path);
    snprintf(j->path, sizeof j->path, "%s.part", final_path);
    if (!png || !write_png(j)) {
        if (png)
            fprintf(stderr, "[FBWIN] PNG encoder failed: %s written as BMP data\n", final_path);
        write_bmp(j);
    }
    MoveFileExA(j->path, final_path, MOVEFILE_REPLACE_EXISTING);
    if (SUCCEEDED(co))
        CoUninitialize();
    free(j->px);
    free(j);
    return 0;
}

static void capture_back_buffer(void)
{
    ID3D11Texture2D *back = NULL, *stg = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    CaptureJob *j;
    if (FAILED(IDXGISwapChain_GetBuffer(s_chain, 0, &IID_ID3D11Texture2D, (void **)&back)))
        return;
    ID3D11Texture2D_GetDesc(back, &td);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &stg))) {
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stg, (ID3D11Resource *)back);
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m))) {
            /* only the copy here; encoding and writing on a thread of its own */
            if ((j = (CaptureJob *)calloc(1, sizeof *j)) != NULL
                && (j->px = (uint8_t *)malloc((size_t)td.Width * 4 * td.Height)) != NULL) {
                uint32_t y;
                snprintf(j->path, sizeof j->path, "%s", s_capture);
                j->w = td.Width;
                j->h = td.Height;
                for (y = 0; y < td.Height; y++)
                    memcpy(j->px + (size_t)y * td.Width * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch,
                           (size_t)td.Width * 4);
                {
                    HANDLE th = CreateThread(NULL, 0, capture_write_thread, j, 0, NULL);
                    if (th)
                        CloseHandle(th);
                    else
                        capture_write_thread(j);
                }
            } else if (j) {
                free(j);
            }
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stg, 0);
        }
        ID3D11Texture2D_Release(stg);
    }
    ID3D11Texture2D_Release(back);
}
static HWND                      s_hwnd;
static uint32_t                  s_w, s_h;      /* frame size */
static uint32_t                  s_bw, s_bh;    /* back buffer (client) size */
static int                       s_vsync = 1;

/* A triangle covering the viewport, from the vertex id; uv 0..1. */
static const char s_hlsl[] =
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V vs(uint i : SV_VertexID) { V o; float2 q = float2((i << 1) & 2, i & 2);\n"
    "  o.uv = q; o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "float4 ps(V i) : SV_Target { return float4(t.Sample(s, i.uv).rgb, 1); }\n"
    "Texture2D lut : register(t1);\n"
    "float4 psg(V i) : SV_Target { int3 c = int3(saturate(t.Sample(s, i.uv).rgb) * 255.0 + 0.5);\n"
    "  return float4(lut.Load(int3(c.r, 0, 0)).r, lut.Load(int3(c.g, 0, 0)).g,\n"
    "                lut.Load(int3(c.b, 0, 0)).b, 1); }\n";

int gpu_present_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_D3D_PRESENT");
        on = e && *e && *e != '0';
    }
    return on;
}

static void client_size(uint32_t *w, uint32_t *h)
{
    RECT r;
    GetClientRect(s_hwnd, &r);
    *w = r.right > r.left ? (uint32_t)(r.right - r.left) : 1;
    *h = r.bottom > r.top ? (uint32_t)(r.bottom - r.top) : 1;
}

static int make_rtv(void)
{
    ID3D11Texture2D *back = NULL;
    HRESULT hr = IDXGISwapChain_GetBuffer(s_chain, 0, &IID_ID3D11Texture2D, (void **)&back);
    if (FAILED(hr))
        return 0;
    hr = ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)back, NULL, &s_rtv);
    ID3D11Texture2D_Release(back);
    return SUCCEEDED(hr);
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(s_hlsl, sizeof s_hlsl - 1, "present", NULL, NULL, entry, target,
                            0, 0, &code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "  [D3D] present shader %s: %s\n", entry,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "failed");
        if (err) ID3D10Blob_Release(err);
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    return code;
}

/* The device, then a flip-model swap chain on hwnd. 1 on success; on any
 * failure everything made here is released and 0 returned (the caller then
 * makes the old chain). */
static int create_flip_chain(HWND hwnd)
{
    IDXGIDevice *dd = NULL;
    IDXGIAdapter *ad = NULL;
    IDXGIFactory2 *f2 = NULL;
    IDXGIFactory5 *f5 = NULL;
    IDXGISwapChain1 *sc1 = NULL;
    IDXGISwapChain2 *sc2 = NULL;
    DXGI_SWAP_CHAIN_DESC1 d;
    BOOL tear = FALSE;
    HRESULT hr;

    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                           D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx);
    if (FAILED(hr))
        goto fail;
    if (FAILED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&dd))
        || FAILED(IDXGIDevice_GetAdapter(dd, &ad))
        || FAILED(IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&f2)))
        goto fail;
    if (SUCCEEDED(IDXGIFactory2_QueryInterface(f2, &IID_IDXGIFactory5, (void **)&f5))) {
        if (FAILED(IDXGIFactory5_CheckFeatureSupport(f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                     &tear, sizeof tear)))
            tear = FALSE;
        IDXGIFactory5_Release(f5);
    }
    ZeroMemory(&d, sizeof d);
    d.Width = s_bw; d.Height = s_bh;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 3;
    d.Scaling = DXGI_SCALING_NONE;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
            | (tear ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    hr = IDXGIFactory2_CreateSwapChainForHwnd(f2, (IUnknown *)s_dev, hwnd, &d, NULL, NULL, &sc1);
    if (FAILED(hr)) {
        fprintf(stderr, "  [D3D] flip-model swap chain failed (0x%08lX); using the old one\n",
                (unsigned long)hr);
        goto fail;
    }
    if (SUCCEEDED(IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain2, (void **)&sc2))) {
        IDXGISwapChain2_SetMaximumFrameLatency(sc2, 1);
        s_latency = IDXGISwapChain2_GetFrameLatencyWaitableObject(sc2);
        IDXGISwapChain2_Release(sc2);
    }
    s_chain = (IDXGISwapChain *)sc1;
    s_chain_flags = d.Flags;
    s_tearing = tear;
    IDXGIFactory2_Release(f2);
    IDXGIAdapter_Release(ad);
    IDXGIDevice_Release(dd);
    fprintf(stderr, "  [D3D] flip model, 3 buffers, frame latency 1%s\n",
            tear ? ", tearing allowed (VRR in a window)" : "");
    return 1;
fail:
    if (f2) IDXGIFactory2_Release(f2);
    if (ad) IDXGIAdapter_Release(ad);
    if (dd) IDXGIDevice_Release(dd);
    if (s_ctx) { ID3D11DeviceContext_Release(s_ctx); s_ctx = NULL; }
    if (s_dev) { ID3D11Device_Release(s_dev); s_dev = NULL; }
    return 0;
}

int gpu_present_init(HWND hwnd, uint32_t width, uint32_t height)
{
    DXGI_SWAP_CHAIN_DESC sd;
    D3D11_TEXTURE2D_DESC td;
    D3D11_SAMPLER_DESC smp;
    ID3DBlob *vsb, *psb;
    HRESULT hr;
    const char *v = getenv("RECOMP_VSYNC"), *f = getenv("RECOMP_PRESENT_FILTER");
    if (!v) v = getenv("RECOMP_PRESENT_VSYNC");   /* upstream's name */

    if (v && v[0] == '0')
        s_vsync = 0;
    s_hwnd = hwnd;
    s_w = width; s_h = height;
    client_size(&s_bw, &s_bh);
    {
        LARGE_INTEGER qf;
        QueryPerformanceFrequency(&qf);
        s_qpc_freq = qf.QuadPart;
    }
    if (!getenv("RECOMP_PRESENT_FLIP") || getenv("RECOMP_PRESENT_FLIP")[0] != '0')
        s_flip = create_flip_chain(hwnd);
    if (!s_flip) {
        ZeroMemory(&sd, sizeof sd);
        sd.BufferDesc.Width  = s_bw;
        sd.BufferDesc.Height = s_bh;
        sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count  = 1;
        sd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount       = 1;
        sd.OutputWindow      = hwnd;
        sd.Windowed          = TRUE;
        sd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;
        s_chain_flags = 0;

        hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                           NULL, 0, D3D11_SDK_VERSION, &sd,
                                           &s_chain, &s_dev, NULL, &s_ctx);
        if (FAILED(hr)) {
            fprintf(stderr, "  [D3D] device/swap chain failed (0x%08lX); staying on GDI\n",
                    (unsigned long)hr);
            return 0;
        }
    }
    {
        /* Alt+Enter is the window's (borderless fullscreen, fb_present.c),
         * not DXGI's exclusive mode at 640x480. */
        IDXGIFactory *fac = NULL;
        if (SUCCEEDED(IDXGISwapChain_GetParent(s_chain, &IID_IDXGIFactory, (void **)&fac))) {
            IDXGIFactory_MakeWindowAssociation(fac, hwnd, DXGI_MWA_NO_ALT_ENTER);
            IDXGIFactory_Release(fac);
        }
    }
    ZeroMemory(&td, sizeof td);
    td.Width = width; td.Height = height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ZeroMemory(&smp, sizeof smp);
    smp.Filter = (f && (f[0] == 'p' || f[0] == 'P')) ? D3D11_FILTER_MIN_MAG_MIP_POINT
                                                     : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    vsb = compile("vs", "vs_4_0");
    psb = compile("ps", "ps_4_0");
    {
        ID3DBlob *pgb = compile("psg", "ps_4_0");
        D3D11_TEXTURE2D_DESC ld;
        ZeroMemory(&ld, sizeof ld);
        ld.Width = 256; ld.Height = 1; ld.MipLevels = 1; ld.ArraySize = 1;
        ld.Format = DXGI_FORMAT_B8G8R8A8_UNORM; ld.SampleDesc.Count = 1;
        ld.Usage = D3D11_USAGE_DEFAULT; ld.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (!pgb
            || FAILED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(pgb),
                                                     ID3D10Blob_GetBufferSize(pgb), NULL, &s_ps_gamma))
            || FAILED(ID3D11Device_CreateTexture2D(s_dev, &ld, NULL, &s_lut))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_lut, NULL, &s_lut_srv))) {
            /* no GPU gamma: gpu_present_frame_gamma falls back to the CPU */
            if (s_ps_gamma) { ID3D11PixelShader_Release(s_ps_gamma); s_ps_gamma = NULL; }
            if (s_lut_srv) { ID3D11ShaderResourceView_Release(s_lut_srv); s_lut_srv = NULL; }
            if (s_lut) { ID3D11Texture2D_Release(s_lut); s_lut = NULL; }
        }
        if (pgb) ID3D10Blob_Release(pgb);
    }
    if (!vsb || !psb || !make_rtv()
        || FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_frame))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_frame, NULL, &s_srv))
        || FAILED(ID3D11Device_CreateSamplerState(s_dev, &smp, &s_samp))
        || FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsb),
                                                  ID3D10Blob_GetBufferSize(vsb), NULL, &s_vs))
        || FAILED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(psb),
                                                 ID3D10Blob_GetBufferSize(psb), NULL, &s_ps))) {
        fprintf(stderr, "  [D3D] present resources failed; staying on GDI\n");
        if (vsb) ID3D10Blob_Release(vsb);
        if (psb) ID3D10Blob_Release(psb);
        gpu_present_shutdown();
        return 0;
    }
    ID3D10Blob_Release(vsb);
    ID3D10Blob_Release(psb);
    fprintf(stderr, "  [D3D] presenting through D3D11 (%ux%u frame, vsync %s, %s filter)\n",
            width, height, s_vsync ? "on" : "off",
            smp.Filter == D3D11_FILTER_MIN_MAG_MIP_POINT ? "point" : "linear");
    return 1;
}

/* A frame of another size (the renderer's own, higher-resolution image):
 * the texture is recreated at that size first. */
static int present_draw(const uint32_t *pixels, int gamma);

static uint64_t s_present_at_ns;   /* gpu_present_frame_at: hand over at this time */
/* Where the last present's time went, ms: the frame-latency wait, the
 * upload and draw, the wait for its aimed time, the Present call. */
static double s_step_ms[5];   /* [4]: a shared frame's keyed-mutex wait */

void gpu_present_last_steps(double out[5])
{
    int i;
    for (i = 0; i < 5; i++)
        out[i] = s_step_ms[i];
}

uint64_t gpu_present_now_ns(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)s_qpc_freq);
}

/* A high-resolution timer to half a millisecond before, then a spin. */
static void wait_until_ns(uint64_t at_ns)
{
    static HANDLE timer;
    uint64_t now = gpu_present_now_ns();
    if (at_ns <= now)
        return;
    if (at_ns - now > 1000000ull) {
        if (!timer)
            timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */,
                                           TIMER_ALL_ACCESS);
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)((at_ns - now - 500000ull) / 100ull);
            if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
                WaitForSingleObject(timer, INFINITE);
        } else {
            Sleep((DWORD)((at_ns - now) / 1000000ull) - 1);
        }
    }
    while (gpu_present_now_ns() < at_ns)
        YieldProcessor();
}

int gpu_present_frame_at(const uint32_t *pixels, uint32_t width, uint32_t height,
                         int gamma, uint64_t at_ns)
{
    int r;
    s_present_at_ns = at_ns;
    r = gpu_present_frame_gamma(pixels, width, height, gamma);
    s_present_at_ns = 0;
    return r;
}

int gpu_present_glass(uint32_t *present_count, uint64_t *glass_ns)
{
    DXGI_FRAME_STATISTICS st;
    if (!s_chain || !s_flip || FAILED(IDXGISwapChain_GetFrameStatistics(s_chain, &st))
        || !st.SyncQPCTime.QuadPart)
        return 0;
    *present_count = st.PresentCount;
    *glass_ns = (uint64_t)((double)st.SyncQPCTime.QuadPart * 1e9 / (double)s_qpc_freq);
    return 1;
}

uint32_t gpu_present_last_count(void)
{
    UINT n = 0;
    if (s_chain && s_flip)
        IDXGISwapChain_GetLastPresentCount(s_chain, &n);
    return n;
}

int gpu_present_flip_model(void)
{
    return s_flip;
}

int gpu_present_frame_size(const uint32_t *pixels, uint32_t width, uint32_t height)
{
    return gpu_present_frame_gamma(pixels, width, height, 0);
}

/* gamma: apply the title's ramp (fb_gamma.c) in the shader -- for frames
 * the caller has not already put through xbox_FramebufferApplyGamma. The
 * pixels are read before this returns. */
int gpu_present_frame_gamma(const uint32_t *pixels, uint32_t width, uint32_t height, int gamma)
{
    if (!s_dev || !width || !height)
        return 0;
    if (width != s_w || height != s_h) {
        D3D11_TEXTURE2D_DESC td;
        if (s_srv)   { ID3D11ShaderResourceView_Release(s_srv); s_srv = NULL; }
        if (s_frame) { ID3D11Texture2D_Release(s_frame);        s_frame = NULL; }
        ZeroMemory(&td, sizeof td);
        td.Width = width; td.Height = height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_frame))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_frame, NULL, &s_srv)))
            return 0;
        s_w = width; s_h = height;
        fprintf(stderr, "  [D3D] frame size now %ux%u\n", width, height);
    }
    if (gamma && !s_ps_gamma) {
        /* no GPU gamma: the CPU pass on a copy (the pixels are the caller's) */
        extern void xbox_FramebufferApplyGamma(uint32_t *px, size_t n);
        static uint32_t *tmp;
        static size_t cap;
        size_t n = (size_t)width * height;
        if (cap < n) { free(tmp); tmp = (uint32_t *)malloc(n * 4); cap = tmp ? n : 0; }
        if (!tmp)
            return 0;
        memcpy(tmp, pixels, n * 4);
        xbox_FramebufferApplyGamma(tmp, n);
        return present_draw(tmp, 0);
    }
    if (gamma) {
        extern unsigned xbox_FramebufferGammaSerial(void);
        extern unsigned xbox_FramebufferGammaTexels(uint32_t *out256);
        if (xbox_FramebufferGammaSerial() != s_lut_serial) {
            uint32_t t[256];
            s_lut_serial = xbox_FramebufferGammaTexels(t);
            ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_lut, 0, NULL, t, 1024, 0);
        }
    }
    return present_draw(pixels, gamma);
}

int gpu_present_frame(const uint32_t *pixels)
{
    return present_draw(pixels, 0);
}

/* Returns 0 when nothing was shown: the window is occluded or the display
 * is off, and Present does not wait for vsync then -- the caller must pace
 * itself instead of spinning. */
/* The overlay box for the next draw (the F3 counter on a shared frame):
 * pixels, size and place in frame pixels; 0 x 0 = none. */
static ID3D11Texture2D          *s_ovl_tex;
static ID3D11ShaderResourceView *s_ovl_srv;
static uint32_t                  s_ovl_cap_w, s_ovl_cap_h;
static const uint32_t           *s_ovl_px;
static uint32_t                  s_ovl_w, s_ovl_h, s_ovl_x, s_ovl_y;

/* Draw srv (a w x h frame) letterboxed into the back buffer, the overlay
 * box over it, then wait for the aimed time and present. pixels, when not
 * NULL, are uploaded into srv's texture (s_frame) first. */
static int present_srv(ID3D11ShaderResourceView *srv, uint32_t w, uint32_t h,
                       const uint32_t *pixels, int gamma)
{
    static const float black[4] = {0, 0, 0, 1};
    D3D11_VIEWPORT vp;
    uint32_t cw, ch;
    float sx, sy, sc;
    uint64_t t0, t1, t2, t3;

    if (!s_rtv || !srv)
        return 0;
    t0 = gpu_present_now_ns();
    if (s_latency)
        WaitForSingleObjectEx(s_latency, 100, TRUE);
    t1 = gpu_present_now_ns();
    s_step_ms[0] = (double)(t1 - t0) / 1e6;
    client_size(&cw, &ch);
    if (cw != s_bw || ch != s_bh) {
        /* The window was resized (or went fullscreen): a back buffer its size. */
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        ID3D11RenderTargetView_Release(s_rtv);
        s_rtv = NULL;
        if (FAILED(IDXGISwapChain_ResizeBuffers(s_chain, 0, cw, ch, DXGI_FORMAT_UNKNOWN, s_chain_flags))
            || !make_rtv())
            return 0;
        s_bw = cw; s_bh = ch;
    }
    if (pixels)
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_frame, 0, NULL,
                                              pixels, w * 4, 0);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_rtv, black);
    /* The largest rectangle of the frame's shape that fits, centred. */
    sx = (float)s_bw / (float)w;
    sy = (float)s_bh / (float)h;
    sc = sx < sy ? sx : sy;
    vp.Width = (float)w * sc;
    vp.Height = (float)h * sc;
    vp.TopLeftX = ((float)s_bw - vp.Width) * 0.5f;
    vp.TopLeftY = ((float)s_bh - vp.Height) * 0.5f;
    vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, gamma ? s_ps_gamma : s_ps, NULL, 0);
    {
        ID3D11ShaderResourceView *v[2] = {srv, s_lut_srv};
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, gamma ? 2 : 1, v);
    }
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &s_samp);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    if (s_ovl_px && s_ovl_w && s_ovl_h) {
        /* The overlay box, at its place in the frame, scaled as the frame is. */
        /* Made at the box's exact size: the draw maps the whole texture to
         * it, so a larger one left from a wider box stretched this one. */
        if (s_ovl_w != s_ovl_cap_w || s_ovl_h != s_ovl_cap_h) {
            D3D11_TEXTURE2D_DESC td;
            if (s_ovl_srv) { ID3D11ShaderResourceView_Release(s_ovl_srv); s_ovl_srv = NULL; }
            if (s_ovl_tex) { ID3D11Texture2D_Release(s_ovl_tex); s_ovl_tex = NULL; }
            ZeroMemory(&td, sizeof td);
            td.Width = s_ovl_w; td.Height = s_ovl_h; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            s_ovl_cap_w = s_ovl_cap_h = 0;
            if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_ovl_tex))
                && SUCCEEDED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_ovl_tex,
                                                                   NULL, &s_ovl_srv))) {
                s_ovl_cap_w = s_ovl_w; s_ovl_cap_h = s_ovl_h;
            }
        }
        if (s_ovl_srv) {
            D3D11_BOX box = {0, 0, 0, s_ovl_w, s_ovl_h, 1};
            D3D11_VIEWPORT ov = vp;
            ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_ovl_tex, 0, &box,
                                                  s_ovl_px, s_ovl_w * 4, 0);
            ov.TopLeftX = vp.TopLeftX + (float)s_ovl_x * sc;
            ov.TopLeftY = vp.TopLeftY + (float)s_ovl_y * sc;
            ov.Width = (float)s_ovl_cap_w * sc;
            ov.Height = (float)s_ovl_cap_h * sc;
            ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &ov);
            ID3D11DeviceContext_PSSetShader(s_ctx, s_ps, NULL, 0);
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &s_ovl_srv);
            ID3D11DeviceContext_Draw(s_ctx, 3, 0);
        }
    }
    if (s_capture_pending && InterlockedExchange(&s_capture_pending, 0))
        capture_back_buffer();
    t2 = gpu_present_now_ns();
    s_step_ms[1] = (double)(t2 - t1) / 1e6;
    if (s_present_at_ns)
        wait_until_ns(s_present_at_ns);
    t3 = gpu_present_now_ns();
    s_step_ms[2] = (double)(t3 - t2) / 1e6;
    {
        int ok = IDXGISwapChain_Present(s_chain, (UINT)s_vsync,
                                        !s_vsync && s_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0) == S_OK;
        s_step_ms[3] = (double)(gpu_present_now_ns() - t3) / 1e6;
        return ok;
    }
}

/* ---- Frames shared with the Vulkan renderer (no CPU copies) ----
 *
 * The renderer used to read each full-resolution frame back to the CPU, the
 * window thread copied it, and this file uploaded it again: 33 MB three
 * times a frame at 4K, 9-14 ms of upload alone, so presents came late and a
 * VRR display held frames 25-45 ms. Now four textures made here are shared
 * with the renderer (NT handles, a keyed mutex each): it copies each
 * finished frame into the next one on the GPU and the presenter draws from
 * it. The keyed mutex is the hand-over: the renderer takes key 0 and gives
 * back key 1, the presenter takes key 1 and gives back key 0; a published
 * frame the presenter skips is retired (taken and given back) so the
 * renderer can have it again. */
#define SH_N 20        /* at most; 4 unless RECOMP_FPS asks for more than 60 */
static ID3D11Texture2D          *s_sh_tex[SH_N];
static ID3D11ShaderResourceView *s_sh_srv[SH_N];
static IDXGIKeyedMutex          *s_sh_km[SH_N];
static HANDLE                    s_sh_handle[SH_N];
static int                       s_sh_n = 4;     /* made: 4, or SH_N for > 60 FPS */
/* 1 = handed back to the renderer (key 0 released by us, or never shown);
 * the renderer claims a free one before copying into it
 * (gpu_present_shared_claim), so it never waits on one still queued here. */
static volatile LONG             s_sh_free[SH_N];

int gpu_present_shared_claim(int i)
{
    return i >= 0 && i < s_sh_n && InterlockedCompareExchange(&s_sh_free[i], 0, 1) == 1;
}
static uint32_t                  s_sh_w, s_sh_h;
static SRWLOCK                   s_sh_lock = SRWLOCK_INIT;

static void shared_free(void)
{
    int i;
    for (i = 0; i < SH_N; i++) {
        if (s_sh_km[i])     { IDXGIKeyedMutex_Release(s_sh_km[i]);          s_sh_km[i] = NULL; }
        if (s_sh_srv[i])    { ID3D11ShaderResourceView_Release(s_sh_srv[i]); s_sh_srv[i] = NULL; }
        if (s_sh_tex[i])    { ID3D11Texture2D_Release(s_sh_tex[i]);          s_sh_tex[i] = NULL; }
        if (s_sh_handle[i]) { CloseHandle(s_sh_handle[i]);                   s_sh_handle[i] = NULL; }
    }
    s_sh_w = s_sh_h = 0;
}

int gpu_present_shared_make(uint32_t w, uint32_t h, void *handles[20], uint8_t luid[8])
{
    D3D11_TEXTURE2D_DESC td;
    IDXGIDevice *dd = NULL;
    IDXGIAdapter *ad = NULL;
    DXGI_ADAPTER_DESC desc;
    int i, ok = 1;
    if (!s_dev || !s_flip || !w || !h)
        return 0;
    if (FAILED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void **)&dd))
        || FAILED(IDXGIDevice_GetAdapter(dd, &ad)) || FAILED(IDXGIAdapter_GetDesc(ad, &desc))) {
        if (ad) IDXGIAdapter_Release(ad);
        if (dd) IDXGIDevice_Release(dd);
        return 0;
    }
    memcpy(luid, &desc.AdapterLuid, 8);
    IDXGIAdapter_Release(ad);
    IDXGIDevice_Release(dd);
    AcquireSRWLockExclusive(&s_sh_lock);
    shared_free();
    ZeroMemory(&td, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    /* Frames above 60 (RECOMP_FPS > 60 or 0 = unlimited) are published as
     * several images per game frame: more textures in flight. */
    {
        const char *f = getenv("RECOMP_FPS");
        int fps = f && *f ? atoi(f) : 60;
        s_sh_n = fps == 60 ? 4 : SH_N;
    }
    for (i = 0; i < s_sh_n && ok; i++) {
        IDXGIResource1 *r1 = NULL;
        ok = SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_sh_tex[i]))
          && SUCCEEDED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_sh_tex[i],
                                                             NULL, &s_sh_srv[i]))
          && SUCCEEDED(ID3D11Texture2D_QueryInterface(s_sh_tex[i], &IID_IDXGIKeyedMutex,
                                                      (void **)&s_sh_km[i]))
          && SUCCEEDED(ID3D11Texture2D_QueryInterface(s_sh_tex[i], &IID_IDXGIResource1,
                                                      (void **)&r1))
          && SUCCEEDED(IDXGIResource1_CreateSharedHandle(r1, NULL,
                                                         DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                         NULL, &s_sh_handle[i]));
        if (r1)
            IDXGIResource1_Release(r1);
        handles[i] = ok ? s_sh_handle[i] : NULL;
    }
    if (ok) {
        for (i = 0; i < SH_N; i++)
            InterlockedExchange(&s_sh_free[i], 1);
        s_sh_w = w; s_sh_h = h;
    } else {
        shared_free();
        fprintf(stderr, "  [D3D] shared frame textures failed; frames are copied through the CPU\n");
    }
    ReleaseSRWLockExclusive(&s_sh_lock);
    return ok ? s_sh_n : 0;
}

/* Present shared frame i (w x h), the title's gamma ramp applied when gamma,
 * at at_ns (0 = at once). 0: not shown (the hand-over timed out, occluded). */
int gpu_present_shared_at(int i, uint32_t w, uint32_t h, int gamma, uint64_t at_ns)
{
    int ok = 0;
    if (i < 0 || i >= SH_N)
        return 0;
    if (gamma && s_ps_gamma) {
        extern unsigned xbox_FramebufferGammaSerial(void);
        extern unsigned xbox_FramebufferGammaTexels(uint32_t *out256);
        if (xbox_FramebufferGammaSerial() != s_lut_serial) {
            uint32_t t[256];
            s_lut_serial = xbox_FramebufferGammaTexels(t);
            ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_lut, 0, NULL, t, 1024, 0);
        }
    }
    AcquireSRWLockShared(&s_sh_lock);
    {
        uint64_t k0 = gpu_present_now_ns();
        int got = s_sh_km[i] && w == s_sh_w && h == s_sh_h
                  && IDXGIKeyedMutex_AcquireSync(s_sh_km[i], 1, 100) == S_OK;
        s_step_ms[4] = (double)(gpu_present_now_ns() - k0) / 1e6;
        if (!got) {
            ReleaseSRWLockShared(&s_sh_lock);
            return 0;
        }
    }
    {
        s_present_at_ns = at_ns;
        ok = present_srv(s_sh_srv[i], w, h, NULL, gamma && s_ps_gamma);
        s_present_at_ns = 0;
        IDXGIKeyedMutex_ReleaseSync(s_sh_km[i], 0);
        InterlockedExchange(&s_sh_free[i], 1);
    }
    ReleaseSRWLockShared(&s_sh_lock);
    return ok;
}

/* A published frame the presenter will not show: hand it back. */
void gpu_present_shared_retire(int i)
{
    if (i < 0 || i >= SH_N)
        return;
    AcquireSRWLockShared(&s_sh_lock);
    if (s_sh_km[i] && IDXGIKeyedMutex_AcquireSync(s_sh_km[i], 1, 100) == S_OK) {
        IDXGIKeyedMutex_ReleaseSync(s_sh_km[i], 0);
        InterlockedExchange(&s_sh_free[i], 1);
    }
    ReleaseSRWLockShared(&s_sh_lock);
}

/* The overlay box drawn over the next frames (frame pixels; NULL = none).
 * The pixels must stay valid until the next call. */
void gpu_present_overlay(const uint32_t *px, uint32_t w, uint32_t h, uint32_t x, uint32_t y)
{
    s_ovl_px = px; s_ovl_w = w; s_ovl_h = h; s_ovl_x = x; s_ovl_y = y;
}

static int present_draw(const uint32_t *pixels, int gamma)
{
    if (!pixels)
        return 0;
    return present_srv(s_srv, s_w, s_h, pixels, gamma);
}

void gpu_present_shutdown(void)
{
    if (s_ps)    { ID3D11PixelShader_Release(s_ps);           s_ps = NULL; }
    if (s_ps_gamma) { ID3D11PixelShader_Release(s_ps_gamma);  s_ps_gamma = NULL; }
    if (s_lut_srv) { ID3D11ShaderResourceView_Release(s_lut_srv); s_lut_srv = NULL; }
    if (s_lut)   { ID3D11Texture2D_Release(s_lut);            s_lut = NULL; }
    if (s_vs)    { ID3D11VertexShader_Release(s_vs);          s_vs = NULL; }
    if (s_samp)  { ID3D11SamplerState_Release(s_samp);        s_samp = NULL; }
    if (s_srv)   { ID3D11ShaderResourceView_Release(s_srv);   s_srv = NULL; }
    if (s_frame) { ID3D11Texture2D_Release(s_frame);          s_frame = NULL; }
    if (s_rtv)   { ID3D11RenderTargetView_Release(s_rtv);     s_rtv = NULL; }
    shared_free();
    if (s_ovl_srv) { ID3D11ShaderResourceView_Release(s_ovl_srv); s_ovl_srv = NULL; }
    if (s_ovl_tex) { ID3D11Texture2D_Release(s_ovl_tex); s_ovl_tex = NULL; }
    if (s_latency) { CloseHandle(s_latency);                  s_latency = NULL; }
    if (s_chain) { IDXGISwapChain_Release(s_chain);           s_chain = NULL; }
    if (s_ctx)   { ID3D11DeviceContext_Release(s_ctx);        s_ctx = NULL; }
    if (s_dev)   { ID3D11Device_Release(s_dev);               s_dev = NULL; }
}

int gpu_present_active(void)
{
    return s_rtv != NULL;
}
#endif
