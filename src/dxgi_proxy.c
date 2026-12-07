// dxgi_proxy — a Windows-side frame limiter for DXMT games under Wine.
//
// Installed as system32\dxgi.dll in front of DXMT's real dxgi (renamed dxgi_orig.dll).
// Every export forwards to the real DLL. In the target process only (FL_EXE; any
// process when unset) with FL_FPS > 0, the factory's CreateSwapChain* methods are patched
// so that every swapchain's Present/Present1 sleeps *after* presenting, on the game's
// own render thread, until the next frame slot.
//
// Why here and not DXMT's d3d11.preferredMaxFrameRate: DXMT paces at the very end of
// the pipeline (presentDrawable:afterMinimumDuration:), so the game keeps producing
// frames and the 3-frame DXMT queue plus the drawable pool fill up — ~50-80 ms of
// input-to-photon latency at 60 fps. Waiting in Present on the calling thread keeps
// the queue empty: the game wakes, samples input, renders, and that frame is shown
// immediately. The macOS cursor is drawn by WindowServer and is never affected.
//
// Shared-texture flush (FL_SHARED_FLUSH, default on in the target process):
// Wine's Media Foundation writes decoded video frames into D3D11 *shared* textures on a
// separate video device (dxgi_surface_buffer Unlock -> CopySubresourceRegion) and never
// calls Flush. That device never presents, so under DXMT the copy never reaches the GPU
// and the game's render device, which opened the shared texture, only ever sees black
// (e.g. Unity VideoPlayer in Blue Archive). The immediate context's copy methods are
// wrapped so a copy whose destination is a shared texture is flushed right away.
//
// Environment (inherited from the Wine launch script through Steam):
//   FL_FPS        target fps; unset/0 = no frame limiting
//   FL_EXE        process basename(s) to act on, comma-separated (unset or "*" = any)
//   FL_SHARED_FLUSH  1 (default) flush after copies into shared textures, 0 = off
//   FL_SPIN_US    busy-wait tail before the deadline in µs (default 0: measured no gain)
//   FL_SYNC       -1 keep the game's SyncInterval (default), 0/1 force it
//   FL_LOG        Windows path of a log file (optional)
//   FL_REAL_DXGI  path of the real dxgi (default <system32>\dxgi_orig.dll)

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#define INITGUID  // define the IIDs here: linking libdxgi would import ourselves
#include <windows.h>
#include <dxgi1_2.h>
#include <d3d11_1.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <wchar.h>

typedef HRESULT (WINAPI *PFN_CreateFactory)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_CreateFactory2)(UINT, REFIID, void **);
typedef HRESULT (WINAPI *PFN_GetDebug1)(UINT, REFIID, void **);
typedef LONG    (NTAPI  *PFN_NtDelayExecution)(BOOLEAN, PLARGE_INTEGER);

typedef HRESULT (STDMETHODCALLTYPE *PFN_Present)(IDXGISwapChain *, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_Present1)(IDXGISwapChain1 *, UINT, UINT,
                                                   const DXGI_PRESENT_PARAMETERS *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSwapChain)(IDXGIFactory *, IUnknown *,
                                                          DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSwapChainForHwnd)(IDXGIFactory2 *, IUnknown *, HWND,
        const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *,
        IDXGIOutput *, IDXGISwapChain1 **);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSwapChainForCoreWindow)(IDXGIFactory2 *, IUnknown *,
        IUnknown *, const DXGI_SWAP_CHAIN_DESC1 *, IDXGIOutput *, IDXGISwapChain1 **);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSwapChainForComposition)(IDXGIFactory2 *, IUnknown *,
        const DXGI_SWAP_CHAIN_DESC1 *, IDXGIOutput *, IDXGISwapChain1 **);

// vtable slots (IUnknown 0-2, IDXGIObject 3-6, ...)
enum {
    SLOT_FACTORY_CREATE_SWAPCHAIN            = 10,
    SLOT_FACTORY2_CREATE_SWAPCHAIN_HWND      = 15,
    SLOT_FACTORY2_CREATE_SWAPCHAIN_COREWIN   = 16,
    SLOT_FACTORY2_CREATE_SWAPCHAIN_COMPOSE   = 24,
    SLOT_SWAPCHAIN_PRESENT                   = 8,
    SLOT_SWAPCHAIN1_PRESENT1                 = 22,
};

static HMODULE g_real;
static PFN_CreateFactory  g_CreateDXGIFactory;
static PFN_CreateFactory  g_CreateDXGIFactory1;
static PFN_CreateFactory2 g_CreateDXGIFactory2;
static PFN_GetDebug1      g_DXGIGetDebugInterface1;

static int  g_active;          // this process is the target and FL_FPS > 0
static int  g_flush_active;    // this process is the target and FL_SHARED_FLUSH != 0
static int  g_fps;
static int  g_spin_us = 0;
static int  g_sync = -1;
static char g_log_path[MAX_PATH];

static PFN_NtDelayExecution g_NtDelayExecution;
static LARGE_INTEGER g_qpf;
static LONGLONG g_next_deadline;   // QPC ticks
static LONGLONG g_stat_start;
static unsigned g_stat_frames;
static volatile DWORD g_present_tid;  // thread inside Present (DXMT's Present may call Present1)

static CRITICAL_SECTION g_hook_lock;

// Original methods, keyed by vtable (one swapchain class in practice; a few for safety).
#define MAX_VTBL 8
static struct { void **vtbl; PFN_Present present; PFN_Present1 present1; } g_sc[MAX_VTBL];
static int g_sc_count;
static struct {
    void **vtbl;
    PFN_CreateSwapChain cs;
    PFN_CreateSwapChainForHwnd hwnd;
    PFN_CreateSwapChainForCoreWindow corewin;
    PFN_CreateSwapChainForComposition compose;
} g_fac[MAX_VTBL];
static int g_fac_count;

static void log_line(const char *fmt, ...) {
    if (!g_log_path[0]) return;
    FILE *f = fopen(g_log_path, "a");
    if (!f) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fprintf(f, "[%02d:%02d:%02d.%03d pid=%lu] ", st.wHour, st.wMinute, st.wSecond,
            st.wMilliseconds, GetCurrentProcessId());
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int env_int(const char *name, int def) {
    char buf[32];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
    return (n > 0 && n < sizeof buf) ? atoi(buf) : def;
}

static int process_matches(void) {
    char want[1024];
    DWORD n = GetEnvironmentVariableA("FL_EXE", want, sizeof want);
    if (n == 0 || n >= sizeof want || strcmp(want, "*") == 0) return 1;
    char path[MAX_PATH];
    n = GetModuleFileNameA(NULL, path, sizeof path);
    if (n == 0 || n >= sizeof path) return 0;
    const char *base = strrchr(path, '\\');
    base = base ? base + 1 : path;
    for (char *tok = strtok(want, ",;"); tok; tok = strtok(NULL, ",;")) {
        while (*tok == ' ') tok++;
        char *end = tok + strlen(tok);
        while (end > tok && end[-1] == ' ') *--end = '\0';
        if (*tok && _stricmp(base, tok) == 0) return 1;
    }
    return 0;
}

static BOOL patch_slot(void **vtbl, int slot, void *fn) {
    DWORD old;
    if (!VirtualProtect(&vtbl[slot], sizeof(void *), PAGE_READWRITE, &old)) return FALSE;
    vtbl[slot] = fn;
    VirtualProtect(&vtbl[slot], sizeof(void *), old, &old);
    FlushInstructionCache(GetCurrentProcess(), &vtbl[slot], sizeof(void *));
    return TRUE;
}

// ---- pacing ----
// Called after the real Present returns: the next frame starts (and samples input)
// right when we wake, so the wait adds no latency to what ends up on screen.
static void wait_until(LONGLONG deadline) {
    LONGLONG spin = g_qpf.QuadPart * g_spin_us / 1000000;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    LONGLONG remain = deadline - now.QuadPart;
    if (remain > spin && g_NtDelayExecution) {
        LARGE_INTEGER rel;   // negative = relative, in 100 ns units
        rel.QuadPart = -((remain - spin) * 10000000 / g_qpf.QuadPart);
        if (rel.QuadPart < 0) g_NtDelayExecution(FALSE, &rel);
    }
    do {
        YieldProcessor();
        QueryPerformanceCounter(&now);
    } while (now.QuadPart < deadline);
}

static void pace_after_present(void) {
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    LONGLONG period = g_qpf.QuadPart / g_fps;

    if (g_next_deadline == 0 || now.QuadPart > g_next_deadline + period) {
        // first frame or a long stall (loading, alt-tab): resync, never pay back debt
        g_next_deadline = now.QuadPart + period;
    } else {
        if (g_next_deadline > now.QuadPart) wait_until(g_next_deadline);
        g_next_deadline += period;
    }

    g_stat_frames++;
    QueryPerformanceCounter(&now);
    if (g_stat_start == 0) g_stat_start = now.QuadPart;
    LONGLONG el = now.QuadPart - g_stat_start;
    if (el >= g_qpf.QuadPart * 5) {
        log_line("fps=%.2f (target %d)", (double)g_stat_frames * g_qpf.QuadPart / el, g_fps);
        g_stat_frames = 0;
        g_stat_start = now.QuadPart;
    }
}

static int find_sc(void **vtbl) {
    for (int i = 0; i < g_sc_count; i++) if (g_sc[i].vtbl == vtbl) return i;
    return -1;
}

static HRESULT STDMETHODCALLTYPE hook_Present(IDXGISwapChain *sc, UINT sync, UINT flags) {
    int i = find_sc(*(void ***)sc);
    PFN_Present orig = g_sc[i < 0 ? 0 : i].present;
    if (g_present_tid == GetCurrentThreadId() || (flags & DXGI_PRESENT_TEST)) return orig(sc, sync, flags);
    if (g_sync >= 0) sync = (UINT)g_sync;
    g_present_tid = GetCurrentThreadId();
    HRESULT hr = orig(sc, sync, flags);
    g_present_tid = 0;
    pace_after_present();
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_Present1(IDXGISwapChain1 *sc, UINT sync, UINT flags,
                                               const DXGI_PRESENT_PARAMETERS *p) {
    int i = find_sc(*(void ***)sc);
    PFN_Present1 orig = g_sc[i < 0 ? 0 : i].present1;
    if (g_present_tid == GetCurrentThreadId() || (flags & DXGI_PRESENT_TEST)) return orig(sc, sync, flags, p);
    if (g_sync >= 0) sync = (UINT)g_sync;
    g_present_tid = GetCurrentThreadId();
    HRESULT hr = orig(sc, sync, flags, p);
    g_present_tid = 0;
    pace_after_present();
    return hr;
}

// ---- shared-texture flush ----
typedef void (STDMETHODCALLTYPE *PFN_CopySubresourceRegion)(ID3D11DeviceContext *, ID3D11Resource *, UINT,
        UINT, UINT, UINT, ID3D11Resource *, UINT, const D3D11_BOX *);
typedef void (STDMETHODCALLTYPE *PFN_CopyResource)(ID3D11DeviceContext *, ID3D11Resource *, ID3D11Resource *);
typedef void (STDMETHODCALLTYPE *PFN_UpdateSubresource)(ID3D11DeviceContext *, ID3D11Resource *, UINT,
        const D3D11_BOX *, const void *, UINT, UINT);

#define CTX_SLOT(m) ((int)(offsetof(ID3D11DeviceContextVtbl, m) / sizeof(void *)))

typedef void (STDMETHODCALLTYPE *PFN_GetImmediateContext)(ID3D11Device *, ID3D11DeviceContext **);

#define DEV_SLOT(m) ((int)(offsetof(ID3D11DeviceVtbl, m) / sizeof(void *)))

static struct {
    void **vtbl;
    PFN_CopySubresourceRegion csr;
    PFN_CopyResource cr;
    PFN_UpdateSubresource us;
} g_ctx[MAX_VTBL];
static volatile LONG g_ctx_count;
static struct { void **vtbl; PFN_GetImmediateContext gic; } g_dev[MAX_VTBL];
static volatile LONG g_dev_count;
static volatile LONG g_flushes, g_flush_log_tick;

static int find_ctx(void **vtbl) {
    for (int i = 0; i < g_ctx_count; i++) if (g_ctx[i].vtbl == vtbl) return i;
    return -1;
}
#define CTX(self) g_ctx[find_ctx(*(void ***)(self))]

static int find_dev(void **vtbl) {
    for (int i = 0; i < g_dev_count; i++) if (g_dev[i].vtbl == vtbl) return i;
    return -1;
}

static int is_shared_texture(ID3D11Resource *res) {
    if (!res) return 0;
    D3D11_RESOURCE_DIMENSION dim;
    ID3D11Resource_GetType(res, &dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return 0;
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc((ID3D11Texture2D *)res, &d);
    return (d.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                           D3D11_RESOURCE_MISC_SHARED_NTHANDLE)) != 0;
}

static void *g_seen_ctx[4];
static volatile LONG g_seen_ctx_count;

static void log_tex(const char *what, void *who, ID3D11Resource *res) {
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc((ID3D11Texture2D *)res, &d);
    log_line("%s %p tid=%lu tex=%p %ux%u fmt=%u bind=0x%x misc=0x%x usage=%u", what, who,
             GetCurrentThreadId(), (void *)res, d.Width, d.Height, d.Format, d.BindFlags, d.MiscFlags, d.Usage);
}

static void flush_if_shared(ID3D11DeviceContext *ctx, ID3D11Resource *dst) {
    if (!is_shared_texture(dst)) return;
    int seen = 0;
    for (LONG i = 0; i < g_seen_ctx_count && i < 4; i++) if (g_seen_ctx[i] == ctx) seen = 1;
    if (!seen) {
        LONG i = InterlockedIncrement(&g_seen_ctx_count) - 1;
        if (i < 4) { g_seen_ctx[i] = ctx; log_tex("first shared copy on ctx", ctx, dst); }
    }
    ID3D11DeviceContext_Flush(ctx);
    LONG n = InterlockedIncrement(&g_flushes);
    LONG now = (LONG)(GetTickCount64() / 5000);   // at most one log line per 5 s
    LONG last = g_flush_log_tick;
    if (now != last && InterlockedCompareExchange(&g_flush_log_tick, now, last) == last)
        log_line("shared-texture flushes so far: %ld (ctx vtbl=%p)", n, (void *)*(void ***)ctx);
}

static void STDMETHODCALLTYPE hook_CopySubresourceRegion(ID3D11DeviceContext *ctx, ID3D11Resource *dst,
        UINT dsub, UINT x, UINT y, UINT z, ID3D11Resource *src, UINT ssub, const D3D11_BOX *box) {
    CTX(ctx).csr(ctx, dst, dsub, x, y, z, src, ssub, box);
    flush_if_shared(ctx, dst);
}
static void STDMETHODCALLTYPE hook_CopyResource(ID3D11DeviceContext *ctx, ID3D11Resource *dst,
        ID3D11Resource *src) {
    CTX(ctx).cr(ctx, dst, src);
    flush_if_shared(ctx, dst);
}
static void STDMETHODCALLTYPE hook_UpdateSubresource(ID3D11DeviceContext *ctx, ID3D11Resource *dst,
        UINT dsub, const D3D11_BOX *box, const void *data, UINT pitch, UINT dpitch) {
    CTX(ctx).us(ctx, dst, dsub, box, data, pitch, dpitch);
    flush_if_shared(ctx, dst);
}

// Patches one immediate-context class. Entries are published before the slots are
// patched, so a hook never runs without its original.
static void hook_context(ID3D11DeviceContext *ctx) {
    if (!ctx) return;
    void **vtbl = *(void ***)ctx;
    if (find_ctx(vtbl) >= 0) return;
    EnterCriticalSection(&g_hook_lock);
    if (find_ctx(vtbl) < 0 && g_ctx_count < MAX_VTBL) {
        int i = g_ctx_count;
        g_ctx[i].vtbl = vtbl;
        g_ctx[i].csr = (PFN_CopySubresourceRegion)vtbl[CTX_SLOT(CopySubresourceRegion)];
        g_ctx[i].cr  = (PFN_CopyResource)vtbl[CTX_SLOT(CopyResource)];
        g_ctx[i].us  = (PFN_UpdateSubresource)vtbl[CTX_SLOT(UpdateSubresource)];
        MemoryBarrier();
        g_ctx_count = i + 1;
        patch_slot(vtbl, CTX_SLOT(CopySubresourceRegion), (void *)hook_CopySubresourceRegion);
        patch_slot(vtbl, CTX_SLOT(CopyResource),          (void *)hook_CopyResource);
        patch_slot(vtbl, CTX_SLOT(UpdateSubresource),     (void *)hook_UpdateSubresource);
        log_line("hooked d3d11 context vtbl=%p (shared-texture flush)", (void *)vtbl);
    }
    LeaveCriticalSection(&g_hook_lock);
}

// Any device of this class that hands out its immediate context (as Wine's Media
// Foundation does for the video device) gets that context's class hooked too, in case
// it differs from the render device's (e.g. a multithread-protected device).
typedef HRESULT (STDMETHODCALLTYPE *PFN_OpenSharedResource)(ID3D11Device *, HANDLE, REFIID, void **);
typedef HRESULT (STDMETHODCALLTYPE *PFN_OpenSharedResource1)(ID3D11Device1 *, HANDLE, REFIID, void **);
static PFN_OpenSharedResource g_osr;
static PFN_OpenSharedResource1 g_osr1;
static volatile LONG g_osr_logged;

static void log_open(const char *fn, void *dev, HANDLE h, HRESULT hr, void **out) {
    if (InterlockedIncrement(&g_osr_logged) > 20) return;
    log_line("%s dev=%p handle=%p hr=0x%08lx", fn, dev, h, hr);
    if (SUCCEEDED(hr) && out && *out) {
        ID3D11Texture2D *t = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)*out, &IID_ID3D11Texture2D, (void **)&t)) && t) {
            log_tex("  opened on dev", dev, (ID3D11Resource *)t);
            ID3D11Texture2D_Release(t);
        }
    }
}
static HRESULT STDMETHODCALLTYPE hook_OpenSharedResource(ID3D11Device *dev, HANDLE h, REFIID riid, void **out) {
    HRESULT hr = g_osr(dev, h, riid, out);
    log_open("OpenSharedResource", dev, h, hr, out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hook_OpenSharedResource1(ID3D11Device1 *dev, HANDLE h, REFIID riid, void **out) {
    HRESULT hr = g_osr1(dev, h, riid, out);
    log_open("OpenSharedResource1", dev, h, hr, out);
    return hr;
}

// Wine's source reader copies every decoded frame into a texture from its own allocator,
// created without D3D11_RESOURCE_MISC_SHARED even when the app (Unity) asked the video
// processor for shared output. Unity then gets a null handle from GetSharedHandle and
// shows nothing. Textures that a non-render device creates for video (DEFAULT usage,
// SRV-bindable, unshared, single slice) are made shareable here; the flush above then
// makes their contents visible to the render device.
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateTexture2D)(ID3D11Device *, const D3D11_TEXTURE2D_DESC *,
        const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
static PFN_CreateTexture2D g_ct2d;
static ID3D11Device *g_render_dev[4];
static volatile LONG g_render_dev_count, g_forced_shared;

static int is_render_device(ID3D11Device *dev) {
    for (LONG i = 0; i < g_render_dev_count && i < 4; i++) if (g_render_dev[i] == dev) return 1;
    return 0;
}

static HRESULT STDMETHODCALLTYPE hook_CreateTexture2D(ID3D11Device *dev, const D3D11_TEXTURE2D_DESC *d,
        const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out) {
    if (d && out && g_render_dev_count > 0 && !is_render_device(dev) &&
        d->Usage == D3D11_USAGE_DEFAULT && d->CPUAccessFlags == 0 && d->MiscFlags == 0 &&
        d->ArraySize == 1 && d->MipLevels == 1 && d->SampleDesc.Count == 1 &&
        (d->BindFlags & D3D11_BIND_SHADER_RESOURCE) && d->Width >= 64 && d->Height >= 64 &&
        (d->Format == DXGI_FORMAT_B8G8R8A8_UNORM || d->Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
         d->Format == DXGI_FORMAT_R8G8B8A8_UNORM)) {
        D3D11_TEXTURE2D_DESC sd = *d;
        sd.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        HRESULT hr = g_ct2d(dev, &sd, init, out);
        if (SUCCEEDED(hr)) {
            LONG n = InterlockedIncrement(&g_forced_shared);
            if (n <= 8) log_line("made shareable on dev %p: %ux%u fmt=%u bind=0x%x (#%ld)", (void *)dev,
                                 d->Width, d->Height, d->Format, d->BindFlags, n);
            return hr;
        }
        log_line("shareable create failed 0x%08lx, falling back", hr);
    }
    return g_ct2d(dev, d, init, out);
}

static void STDMETHODCALLTYPE hook_GetImmediateContext(ID3D11Device *dev, ID3D11DeviceContext **out) {
    g_dev[find_dev(*(void ***)dev)].gic(dev, out);
    if (out && *out) hook_context(*out);
}

static void hook_device(ID3D11Device *dev) {
    void **vtbl = *(void ***)dev;
    EnterCriticalSection(&g_hook_lock);
    if (find_dev(vtbl) < 0 && g_dev_count < MAX_VTBL) {
        int i = g_dev_count;
        g_dev[i].vtbl = vtbl;
        g_dev[i].gic = (PFN_GetImmediateContext)vtbl[DEV_SLOT(GetImmediateContext)];
        MemoryBarrier();
        g_dev_count = i + 1;
        patch_slot(vtbl, DEV_SLOT(GetImmediateContext), (void *)hook_GetImmediateContext);
        if (!g_osr) {
            g_ct2d = (PFN_CreateTexture2D)vtbl[DEV_SLOT(CreateTexture2D)];
            patch_slot(vtbl, DEV_SLOT(CreateTexture2D), (void *)hook_CreateTexture2D);
            g_osr = (PFN_OpenSharedResource)vtbl[DEV_SLOT(OpenSharedResource)];
            patch_slot(vtbl, DEV_SLOT(OpenSharedResource), (void *)hook_OpenSharedResource);
            ID3D11Device1 *d1 = NULL;
            if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_ID3D11Device1, (void **)&d1)) && d1) {
                if (*(void ***)d1 == vtbl) {
                    int slot = (int)(offsetof(ID3D11Device1Vtbl, OpenSharedResource1) / sizeof(void *));
                    g_osr1 = (PFN_OpenSharedResource1)vtbl[slot];
                    patch_slot(vtbl, slot, (void *)hook_OpenSharedResource1);
                }
                ID3D11Device1_Release(d1);
            }
        }
        log_line("hooked d3d11 device vtbl=%p (render device %p)", (void *)vtbl, (void *)dev);
    }
    LeaveCriticalSection(&g_hook_lock);
}

// Hooks the device and immediate-context classes behind a swapchain.
static void hook_context_from_swapchain(IUnknown *sc) {
    ID3D11Device *dev = NULL;
    if (FAILED(IDXGISwapChain_GetDevice((IDXGISwapChain *)sc, &IID_ID3D11Device, (void **)&dev)) || !dev)
        return;
    if (!is_render_device(dev)) {
        LONG i = InterlockedIncrement(&g_render_dev_count) - 1;
        if (i < 4) g_render_dev[i] = dev;   // not AddRef'd: compared by address only
    }
    hook_device(dev);
    ID3D11DeviceContext *ctx = NULL;
    ID3D11Device_GetImmediateContext(dev, &ctx);   // through the hook: hooks the context class
    if (ctx) {
        log_line("swapchain device=%p immediate ctx=%p", (void *)dev, (void *)ctx);
        ID3D11DeviceContext_Release(ctx);
    }
    ID3D11Device_Release(dev);
}

static void hook_swapchain(IUnknown *obj) {
    if (!obj) return;
    void **vtbl = *(void ***)obj;
    EnterCriticalSection(&g_hook_lock);
    if (g_flush_active) hook_context_from_swapchain(obj);
    if (!g_active) { LeaveCriticalSection(&g_hook_lock); return; }
    if (find_sc(vtbl) < 0 && g_sc_count < MAX_VTBL) {
        int i = g_sc_count++;
        g_sc[i].vtbl = vtbl;
        g_sc[i].present = (PFN_Present)vtbl[SLOT_SWAPCHAIN_PRESENT];
        patch_slot(vtbl, SLOT_SWAPCHAIN_PRESENT, (void *)hook_Present);

        IDXGISwapChain1 *sc1 = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface(obj, &IID_IDXGISwapChain1, (void **)&sc1)) && sc1) {
            // Present1 is only patched when it lives in the same vtable we just hooked.
            if (*(void ***)sc1 == vtbl) {
                g_sc[i].present1 = (PFN_Present1)vtbl[SLOT_SWAPCHAIN1_PRESENT1];
                patch_slot(vtbl, SLOT_SWAPCHAIN1_PRESENT1, (void *)hook_Present1);
            }
            IDXGISwapChain1_Release(sc1);
        }
        log_line("hooked swapchain vtbl=%p present1=%s", (void *)vtbl,
                 g_sc[i].present1 ? "yes" : "no");
    }
    LeaveCriticalSection(&g_hook_lock);
}

// ---- factory hooks ----
static int find_fac(void **vtbl) {
    for (int i = 0; i < g_fac_count; i++) if (g_fac[i].vtbl == vtbl) return i;
    return -1;
}
#define FAC(self) g_fac[find_fac(*(void ***)(self))]

static HRESULT STDMETHODCALLTYPE hook_CreateSwapChain(IDXGIFactory *f, IUnknown *dev,
        DXGI_SWAP_CHAIN_DESC *d, IDXGISwapChain **out) {
    HRESULT hr = FAC(f).cs(f, dev, d, out);
    if (SUCCEEDED(hr) && out) hook_swapchain((IUnknown *)*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hook_CreateSwapChainForHwnd(IDXGIFactory2 *f, IUnknown *dev,
        HWND w, const DXGI_SWAP_CHAIN_DESC1 *d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs,
        IDXGIOutput *o, IDXGISwapChain1 **out) {
    HRESULT hr = FAC(f).hwnd(f, dev, w, d, fs, o, out);
    if (SUCCEEDED(hr) && out) hook_swapchain((IUnknown *)*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hook_CreateSwapChainForCoreWindow(IDXGIFactory2 *f, IUnknown *dev,
        IUnknown *win, const DXGI_SWAP_CHAIN_DESC1 *d, IDXGIOutput *o, IDXGISwapChain1 **out) {
    HRESULT hr = FAC(f).corewin(f, dev, win, d, o, out);
    if (SUCCEEDED(hr) && out) hook_swapchain((IUnknown *)*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hook_CreateSwapChainForComposition(IDXGIFactory2 *f, IUnknown *dev,
        const DXGI_SWAP_CHAIN_DESC1 *d, IDXGIOutput *o, IDXGISwapChain1 **out) {
    HRESULT hr = FAC(f).compose(f, dev, d, o, out);
    if (SUCCEEDED(hr) && out) hook_swapchain((IUnknown *)*out);
    return hr;
}

static void hook_factory(void *obj) {
    if ((!g_active && !g_flush_active) || !obj) return;
    IUnknown *unk = (IUnknown *)obj;
    void **vtbl = *(void ***)unk;
    EnterCriticalSection(&g_hook_lock);
    if (find_fac(vtbl) < 0 && g_fac_count < MAX_VTBL) {
        int i = g_fac_count++;
        g_fac[i].vtbl = vtbl;
        g_fac[i].cs = (PFN_CreateSwapChain)vtbl[SLOT_FACTORY_CREATE_SWAPCHAIN];
        patch_slot(vtbl, SLOT_FACTORY_CREATE_SWAPCHAIN, (void *)hook_CreateSwapChain);

        // Factory2 slots are only touched when that interface shares this vtable,
        // so a factory class that stops at IDXGIFactory1 is never written past its end.
        IDXGIFactory2 *f2 = NULL;
        int has2 = 0;
        if (SUCCEEDED(IUnknown_QueryInterface(unk, &IID_IDXGIFactory2, (void **)&f2)) && f2) {
            if (*(void ***)f2 == vtbl) {
                has2 = 1;
                g_fac[i].hwnd    = (PFN_CreateSwapChainForHwnd)vtbl[SLOT_FACTORY2_CREATE_SWAPCHAIN_HWND];
                g_fac[i].corewin = (PFN_CreateSwapChainForCoreWindow)vtbl[SLOT_FACTORY2_CREATE_SWAPCHAIN_COREWIN];
                g_fac[i].compose = (PFN_CreateSwapChainForComposition)vtbl[SLOT_FACTORY2_CREATE_SWAPCHAIN_COMPOSE];
                patch_slot(vtbl, SLOT_FACTORY2_CREATE_SWAPCHAIN_HWND,    (void *)hook_CreateSwapChainForHwnd);
                patch_slot(vtbl, SLOT_FACTORY2_CREATE_SWAPCHAIN_COREWIN, (void *)hook_CreateSwapChainForCoreWindow);
                patch_slot(vtbl, SLOT_FACTORY2_CREATE_SWAPCHAIN_COMPOSE, (void *)hook_CreateSwapChainForComposition);
            }
            IDXGIFactory2_Release(f2);
        }
        log_line("hooked factory vtbl=%p factory2=%d", (void *)vtbl, has2);
    }
    LeaveCriticalSection(&g_hook_lock);
}

// ---- real DLL ----
static BOOL load_real(void) {
    if (g_real) return TRUE;
    WCHAR path[MAX_PATH];
    if (!GetEnvironmentVariableW(L"FL_REAL_DXGI", path, MAX_PATH)) {
        UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (n == 0 || n > MAX_PATH - 20) return FALSE;
        wcscat(path, L"\\dxgi_orig.dll");
    }
    g_real = LoadLibraryW(path);
    if (!g_real) { log_line("cannot load real dxgi (err=%lu)", GetLastError()); return FALSE; }
    g_CreateDXGIFactory      = (PFN_CreateFactory)GetProcAddress(g_real, "CreateDXGIFactory");
    g_CreateDXGIFactory1     = (PFN_CreateFactory)GetProcAddress(g_real, "CreateDXGIFactory1");
    g_CreateDXGIFactory2     = (PFN_CreateFactory2)GetProcAddress(g_real, "CreateDXGIFactory2");
    g_DXGIGetDebugInterface1 = (PFN_GetDebug1)GetProcAddress(g_real, "DXGIGetDebugInterface1");
    return TRUE;
}

HRESULT WINAPI CreateDXGIFactory(REFIID riid, void **out) {
    if (!load_real() || !g_CreateDXGIFactory) return E_FAIL;
    HRESULT hr = g_CreateDXGIFactory(riid, out);
    if (SUCCEEDED(hr) && out) hook_factory(*out);
    return hr;
}
HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void **out) {
    if (!load_real() || !g_CreateDXGIFactory1) return E_FAIL;
    HRESULT hr = g_CreateDXGIFactory1(riid, out);
    if (SUCCEEDED(hr) && out) hook_factory(*out);
    return hr;
}
HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void **out) {
    if (!load_real() || !g_CreateDXGIFactory2) return E_FAIL;
    HRESULT hr = g_CreateDXGIFactory2(flags, riid, out);
    if (SUCCEEDED(hr) && out) hook_factory(*out);
    return hr;
}
HRESULT WINAPI DXGIGetDebugInterface1(UINT flags, REFIID riid, void **out) {
    if (!load_real() || !g_DXGIGetDebugInterface1) return E_NOINTERFACE;
    return g_DXGIGetDebugInterface1(flags, riid, out);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(inst);
    InitializeCriticalSection(&g_hook_lock);
    GetEnvironmentVariableA("FL_LOG", g_log_path, sizeof g_log_path);

    g_fps = env_int("FL_FPS", 0);
    if (g_fps > 1000) g_fps = 1000;
    g_spin_us = env_int("FL_SPIN_US", 0);
    if (g_spin_us < 0) g_spin_us = 0;
    g_sync = env_int("FL_SYNC", -1);
    if (g_sync > 4) g_sync = 4;

    int match = process_matches();
    if (g_fps > 0 && match) {
        g_active = 1;
        QueryPerformanceFrequency(&g_qpf);
        g_NtDelayExecution = (PFN_NtDelayExecution)GetProcAddress(
            GetModuleHandleA("ntdll.dll"), "NtDelayExecution");
        log_line("active: fps=%d spin_us=%d sync=%d", g_fps, g_spin_us, g_sync);
    }
    // Without FL_EXE the proxy would act on every DXGI program, so the flush needs an
    // explicit target (FL_EXE) or an explicit FL_SHARED_FLUSH=1.
    char exe[8];
    int have_exe = GetEnvironmentVariableA("FL_EXE", exe, sizeof exe) > 0;
    int flush = env_int("FL_SHARED_FLUSH", have_exe ? 1 : 0);
    if (flush && match) {
        g_flush_active = 1;
        log_line("active: shared-texture flush");
    }
    return TRUE;
}
