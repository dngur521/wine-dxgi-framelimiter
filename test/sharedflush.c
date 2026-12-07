// sharedflush — checks the proxy's shared-texture flush.
//
// Device A writes into a D3D11 shared texture with CopySubresourceRegion and does NOT
// flush (what Wine's Media Foundation does with decoded video frames); device B opens
// the texture and reads it back. Without the proxy's flush, DXMT shows B a black texture.
//
//   sharedflush.exe          proxy active (FL_EXE is set to this exe before dxgi loads)
//   sharedflush.exe off      FL_SHARED_FLUSH=0, to see the failure it fixes
//                            (also when the exe name contains "_off")
//
// Writes PASS/FAIL to sharedflush.txt and the proxy log to sharedflush.log next to the exe.
//
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <string.h>

typedef HRESULT (WINAPI *PFN_D3D11CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
        const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void **);

static PFN_D3D11CreateDevice pD3D11CreateDevice;

static ID3D11Device *mkdev(ID3D11DeviceContext **ctx) {
    ID3D11Device *d = NULL;
    pD3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                       NULL, 0, D3D11_SDK_VERSION, &d, NULL, ctx);
    return d;
}

static DWORD read_pixel(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex) {
    D3D11_TEXTURE2D_DESC sd; ID3D11Texture2D_GetDesc(tex, &sd);
    sd.BindFlags = 0; sd.MiscFlags = 0; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *st = NULL; DWORD v = 0xdeadbeef;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &sd, NULL, &st))) return v;
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        v = *(DWORD *)m.pData;
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
    return v;
}

int main(int argc, char **argv) {
    char path[MAX_PATH], log[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof path);
    strcpy(log, path);
    char *dot = strrchr(log, '.'); if (dot) strcpy(dot, ".log");
    DeleteFileA(log);
    { char res[MAX_PATH]; strcpy(res, log); strcpy(strrchr(res, '.'), ".txt"); freopen(res, "a", stdout); }
    const char *base = strrchr(path, '\\'); base = base ? base + 1 : path;
    int off = (argc > 1 && !strcmp(argv[1], "off")) || strstr(base, "_off") != NULL;
    SetEnvironmentVariableA("FL_EXE", base);
    SetEnvironmentVariableA("FL_FPS", "0");
    SetEnvironmentVariableA("FL_LOG", log);
    if (off) SetEnvironmentVariableA("FL_SHARED_FLUSH", "0");

    // load only now, so the proxy's DllMain sees the variables above
    HMODULE d3d11 = LoadLibraryA("d3d11.dll"), dxgi = LoadLibraryA("dxgi.dll");
    pD3D11CreateDevice = (PFN_D3D11CreateDevice)GetProcAddress(d3d11, "D3D11CreateDevice");
    PFN_CreateDXGIFactory1 pFactory1 = (PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1");
    if (!pD3D11CreateDevice || !pFactory1) { printf("FAIL: cannot load d3d11/dxgi\n"); return 2; }

    // a swapchain, so the proxy hooks the context class
    ID3D11DeviceContext *ca, *cb;
    ID3D11Device *a = mkdev(&ca), *b = mkdev(&cb);
    if (!a || !b) { printf("FAIL: no d3d11 device\n"); return 2; }
    HWND wnd = CreateWindowA("STATIC", "sharedflush", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, NULL, NULL);
    IDXGIFactory *fac = NULL; pFactory1(&IID_IDXGIFactory, (void **)&fac);
    DXGI_SWAP_CHAIN_DESC scd = {0};
    scd.BufferDesc.Width = 64; scd.BufferDesc.Height = 64; scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1; scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; scd.BufferCount = 2;
    scd.OutputWindow = wnd; scd.Windowed = TRUE; scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain *sc = NULL;
    HRESULT hr = IDXGIFactory_CreateSwapChain(fac, (IUnknown *)a, &scd, &sc);
    if (FAILED(hr)) { printf("FAIL: CreateSwapChain 0x%08lx\n", hr); return 2; }

    // device A: shared texture, filled from a staging texture, no Flush
    D3D11_TEXTURE2D_DESC td = { 64, 64, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_SHARED };
    ID3D11Texture2D *shared = NULL, *src = NULL;
    ID3D11Device_CreateTexture2D(a, &td, NULL, &shared);
    static DWORD px[64 * 64]; for (int i = 0; i < 64 * 64; i++) px[i] = 0xfff08010;
    D3D11_SUBRESOURCE_DATA init = { px, 64 * 4, 0 };
    D3D11_TEXTURE2D_DESC sd = td; sd.MiscFlags = 0;
    ID3D11Device_CreateTexture2D(a, &sd, &init, &src);
    ID3D11DeviceContext_CopySubresourceRegion(ca, (ID3D11Resource *)shared, 0, 0, 0, 0, (ID3D11Resource *)src, 0, NULL);

    // device B: open and read
    IDXGIResource *r = NULL; HANDLE h = NULL; ID3D11Texture2D *opened = NULL;
    ID3D11Texture2D_QueryInterface(shared, &IID_IDXGIResource, (void **)&r);
    IDXGIResource_GetSharedHandle(r, &h);
    ID3D11Device_OpenSharedResource(b, h, &IID_ID3D11Texture2D, (void **)&opened);
    // Flush only submits A's work; give the GPU a moment, as a video player does between frames.
    DWORD got = 0xdeadbeef;
    int ms = 0;
    for (; opened && ms <= 500; ms += 20) {
        got = read_pixel(b, cb, opened);
        if (got == 0xfff08010) break;
        Sleep(20);
    }

    int pass = got == 0xfff08010;
    printf("%s: device B read %08lx (want fff08010) after ~%d ms, shared flush %s\n", pass ? "PASS" : "FAIL",
           got, ms, off ? "off" : "on");
    return pass ? 0 : 1;
}
