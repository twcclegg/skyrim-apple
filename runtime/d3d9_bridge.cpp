// Guest<->host Direct3D 9 bridge: COM object registry and the methods
// that need hand-written marshalling (structures with pointers, locks,
// presentation). Everything else is generated into d3d9_bridge_gen.cpp.
#include <unistd.h>
#include <dirent.h>
#include <SDL2/SDL.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include <ctype.h>
#include <stdarg.h>
#include <functional>
#include <vector>
void shadow_flush(void *obj);
void shadow_forget(void *obj);
#include "d3d9_bridge.h"
#include "motion_path.h"
void bc_forget(void *obj);
bool bc_lock(void *tex, uint32_t sub, uint32_t w, uint32_t h, const RECT *r, DWORD flags, uint32_t out,
             const std::function<HRESULT(D3DLOCKED_RECT *, const RECT *)> &lock, HRESULT *hr);
bool bc_unlock(void *tex, uint32_t sub);
bool bc_surface_target(void *surf, void **tex, uint32_t *sub);
#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <unordered_map>
#include <vector>
#include <map>
#include <algorithm>
#include <string>

// ---------------------------------------------------------------- registry
namespace {
struct IfaceInfo { const char *name = nullptr; uint32_t vtbl = 0; };
IfaceInfo g_ifaces[64];
std::recursive_mutex g_lock;
std::unordered_map<void *, uint32_t> g_host_to_guest;
// Guest COM id -> host object. com_host reads it on every D3D9 call (about 5% of the main thread went to its
// lock), so reads take none: the table grows in chunks that never move and its count only rises. Writers hold
// g_lock as before.
struct ObjTable {
    static constexpr uint32_t kChunk = 4096, kChunks = 4096;
    std::atomic<std::atomic<void *> *> chunks[kChunks] = {};
    std::atomic<uint32_t> count{0};
    ObjTable() { push_back(nullptr); }  // id 0 is never an object
    uint32_t size() const { return count.load(std::memory_order_acquire); }
    std::atomic<void *> &operator[](uint32_t id) {
        return chunks[id / kChunk].load(std::memory_order_acquire)[id % kChunk];
    }
    void push_back(void *host) {
        uint32_t id = count.load(std::memory_order_relaxed);
        if (id / kChunk >= kChunks) rt_fatal("out of guest COM object ids");
        if (!chunks[id / kChunk].load(std::memory_order_relaxed))
            chunks[id / kChunk].store(new std::atomic<void *>[kChunk](), std::memory_order_release);
        (*this)[id].store(host, std::memory_order_release);
        count.store(id + 1, std::memory_order_release);  // the entry is visible before the count covers it
    }
} g_objs;
std::vector<uint32_t> g_free_ids;
}

void com_register_iface(int iface, const char *name, const ShimFn *fns, int n) {
    uint32_t vt = gmalloc(4 * n);
    for (int i = 0; i < n; i++) {
        char buf[96];
        snprintf(buf, sizeof buf, "%s#%d", name, i);
        M32(vt + 4 * i) = rt_thunk(fns[i], strdup(buf));
    }
    g_ifaces[iface].name = name;
    g_ifaces[iface].vtbl = vt;
}

void *com_host(uint32_t g) {
    if (!g) return nullptr;
    uint32_t id = M32(g + 4);
    if (id >= g_objs.size()) rt_fatal("bad guest COM object %08x", g);
    return g_objs[id].load(std::memory_order_acquire);
}

uint32_t com_wrap(void *host, int iface) {
    if (!host) return 0;
    std::lock_guard<std::recursive_mutex> l(g_lock);
    auto it = g_host_to_guest.find(host);
    // A texture level's surface shares its container's refcount, so its
    // wrapper is never forgotten; when the host address is reused by an
    // object of another type, the stale mapping must not be returned.
    if (it != g_host_to_guest.end()) {
        if ((int)M32(it->second + 8) == iface) return it->second;
        g_objs[M32(it->second + 4)] = nullptr;
        g_free_ids.push_back(M32(it->second + 4));
        M32(it->second) = 0xDEAD0000u;
        g_host_to_guest.erase(it);
    }
    uint32_t id;
    if (!g_free_ids.empty()) { id = g_free_ids.back(); g_free_ids.pop_back(); g_objs[id] = host; }
    else { id = (uint32_t)g_objs.size(); g_objs.push_back(host); }
    uint32_t g = gmalloc(16);
    M32(g) = g_ifaces[iface].vtbl;
    M32(g + 4) = id;
    M32(g + 8) = (uint32_t)iface;
    M32(g + 12) = 0;
    g_host_to_guest[host] = g;
    return g;
}

static void com_forget(uint32_t g) {
    std::lock_guard<std::recursive_mutex> l(g_lock);
    uint32_t id = M32(g + 4);
    void *h = g_objs[id];
    shadow_forget(h);
    bc_forget(h);
    g_host_to_guest.erase(h);
    g_objs[id] = nullptr;
    g_free_ids.push_back(id);
    M32(g) = 0xDEAD0000u;
    gfree(g);
}

void com_AddRef(CPU *c) {
    auto *u = (IUnknown *)com_host(ARG(0));
    RET(u->AddRef(), 1);
}

void com_Release(CPU *c) {
    uint32_t g = ARG(0);
    auto *u = (IUnknown *)com_host(g);
    ULONG r = u->Release();
    if (r == 0) com_forget(g);
    RET(r, 1);
}

void com_QueryInterface(CPU *c) {
    auto *u = (IUnknown *)com_host(ARG(0));
    GUID iid;
    memcpy(&iid, GPTR(ARG(1)), sizeof iid);
    void *out = nullptr;
    HRESULT hr = u->QueryInterface(iid, &out);
    if (ARG(2)) M32(ARG(2)) = 0;
    if (SUCCEEDED(hr) && out) {
        int iface = d3d9_iface_from_iid(iid);
        if (iface < 0) iface = (int)M32(ARG(0) + 8); // IUnknown: same object
        M32(ARG(2)) = d3d9_wrap(out, iface);
    }
    RET(hr, 3);
}

int d3d9_iface_from_iid(const GUID &iid) {
#define I(T) if (iid == __uuidof(T)) return IFACE_##T;
    I(IDirect3D9) I(IDirect3DDevice9) I(IDirect3DSwapChain9) I(IDirect3DTexture9) I(IDirect3DCubeTexture9)
    I(IDirect3DVolumeTexture9) I(IDirect3DVolume9) I(IDirect3DSurface9) I(IDirect3DVertexBuffer9)
    I(IDirect3DIndexBuffer9) I(IDirect3DVertexDeclaration9) I(IDirect3DVertexShader9) I(IDirect3DPixelShader9)
    I(IDirect3DStateBlock9) I(IDirect3DQuery9)
#undef I
    if (iid == __uuidof(IDirect3DBaseTexture9)) return IFACE_IDirect3DBaseTexture9;
    return -1;
}

uint32_t d3d9_wrap(void *host, int iface) {
    if (!host) return 0;
    if (iface == IFACE_IDirect3DBaseTexture9) {
        switch (((IDirect3DBaseTexture9 *)host)->GetType()) {
        case D3DRTYPE_CUBETEXTURE: iface = IFACE_IDirect3DCubeTexture9; break;
        case D3DRTYPE_VOLUMETEXTURE: iface = IFACE_IDirect3DVolumeTexture9; break;
        default: iface = IFACE_IDirect3DTexture9; break;
        }
    }
    return com_wrap(host, iface);
}

// ---------------------------------------------------------------- structs
extern "C" int touch_available(void);

static void pp_from_guest(uint32_t g, D3DPRESENT_PARAMETERS *pp) {
    memset(pp, 0, sizeof *pp);
    pp->BackBufferWidth = M32(g + 0);
    pp->BackBufferHeight = M32(g + 4);
    pp->BackBufferFormat = (D3DFORMAT)M32(g + 8);
    pp->BackBufferCount = M32(g + 12);
    pp->MultiSampleType = (D3DMULTISAMPLE_TYPE)M32(g + 16);
    pp->MultiSampleQuality = M32(g + 20);
    pp->SwapEffect = (D3DSWAPEFFECT)M32(g + 24);
    pp->hDeviceWindow = (HWND)platform_window();
    pp->Windowed = TRUE; // the platform layer owns the (fullscreen) window
    pp->EnableAutoDepthStencil = M32(g + 36);
    pp->AutoDepthStencilFormat = (D3DFORMAT)M32(g + 40);
    pp->Flags = M32(g + 44);
    pp->FullScreen_RefreshRateInHz = 0;
    pp->PresentationInterval = M32(g + 52);
    // The VSync menu item controls the touch overlay instead (touch.cpp).
    // Phones always present with vsync; desktop test runs never wait for it.
    if (touch_available())
#ifdef __ANDROID__
        pp->PresentationInterval = D3DPRESENT_INTERVAL_ONE;
#else
        pp->PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
#endif
    if (pp->BackBufferFormat == D3DFMT_UNKNOWN) pp->BackBufferFormat = D3DFMT_X8R8G8B8;
}

static void pp_to_guest(const D3DPRESENT_PARAMETERS *pp, uint32_t g) {
    M32(g + 0) = pp->BackBufferWidth;
    M32(g + 4) = pp->BackBufferHeight;
    M32(g + 8) = pp->BackBufferFormat;
    M32(g + 12) = pp->BackBufferCount;
}

// ---------------------------------------------------------------- IDirect3D9
void B_IDirect3D9_GetAdapterMonitor(CPU *c) { RET(0x00010001u, 2); }

// The game picks its shaders and default quality by GPU vendor. On a vendor
// it does not know (Qualcomm on phones) it compiles shaders at runtime with
// D3DCompiler; as NVIDIA/Intel/AMD it creates ~1700 prebuilt shaders up front,
// which takes minutes on a phone. So the real adapter is reported by default
// (0.1.5 behaviour). save/gpu_vendor.txt or LB_GPU_VENDOR: keep (default),
// intel, nvidia, amd.
static const char *gpu_vendor_choice() {
    static char v[16];
    if (v[0]) return v;
    snprintf(v, sizeof v, "keep");
    const char *e = getenv("LB_GPU_VENDOR");
    if (e && *e) snprintf(v, sizeof v, "%s", e);
    else {
        char path[1100];
        snprintf(path, sizeof path, "%s/gpu_vendor.txt", g_save_dir);
        if (FILE *f = fopen(path, "r")) {
            char w[16] = "";
            if (fscanf(f, "%15s", w) == 1) snprintf(v, sizeof v, "%s", w);
            fclose(f);
        }
    }
    for (char *p = v; *p; p++) *p = (char)tolower((unsigned char)*p);
    return v;
}

static void scene_depth_skip_apply(void);  // LB_SKIP_SCENE_DEPTH, below
void B_IDirect3D9_GetAdapterIdentifier(CPU *c) {
    auto *d3d = (IDirect3D9 *)com_host(ARG(0));
    if (g_d3d_trace) d3d_trace(c, "IDirect3D9::GetAdapterIdentifier", 3);
    auto *id = (D3DADAPTER_IDENTIFIER9 *)GPTR(ARG(3));
    HRESULT hr = d3d->GetAdapterIdentifier(ARG(1), ARG(2), id);
    scene_depth_skip_apply();  // LB_SKIP_SCENE_DEPTH, below: before the renderer's init reads the flag it sets
    const char *v = gpu_vendor_choice();
    if (SUCCEEDED(hr) && id && strcmp(v, "keep")) {
        uint32_t ven = 0x8086, dev = 0x5912;                     // Intel HD 630
        if (!strcmp(v, "nvidia")) ven = 0x10DE, dev = 0x1C82;   // GTX 1050 Ti
        else if (!strcmp(v, "amd")) ven = 0x1002, dev = 0x67DF; // RX 480
        LOG("GPU vendor %04x device %04x reported as %s %04x:%04x", (unsigned)id->VendorId,
            (unsigned)id->DeviceId, v, ven, dev);
        id->VendorId = ven;
        id->DeviceId = dev;
    }
    RET((uint32_t)hr, 4);
}

// Display modes: a fixed list of heights at the aspect ratio chosen in the
// launcher (<save>/display.cfg, "an ad"; "0 0" = the screen's own). The
// launcher offers the same list as "Resolution" and writes the chosen one to
// SkyrimPrefs.ini (the game only accepts a size that is in this list). The
// chosen mode becomes the back buffer, which dxvk scales up to the window,
// letterboxed when its aspect differs from the screen's (see view_rect).
static const uint32_t k_mode_heights[] = {1080, 900, 720, 648, 576, 540, 480, 432, 360, 288, 270, 216, 180, 144, 108};
static int g_aspect_n = -1, g_aspect_d;
static void mode_aspect(int ww, int wh, int64_t *an, int64_t *ad) {
    if (g_aspect_n < 0) {
        g_aspect_n = g_aspect_d = 0;
        char path[1024];
        snprintf(path, sizeof path, "%s/display.cfg", g_save_dir);
        if (FILE *f = fopen(path, "r")) {
            if (fscanf(f, "%d %d", &g_aspect_n, &g_aspect_d) != 2 || g_aspect_n <= 0 || g_aspect_d <= 0)
                g_aspect_n = g_aspect_d = 0;
            fclose(f);
        }
        LOG("display aspect %d:%d", g_aspect_n, g_aspect_d);
    }
    *an = g_aspect_n ? g_aspect_n : ww;
    *ad = g_aspect_n ? g_aspect_d : wh;
}
static uint32_t mode_count(int *ww, int *wh, int64_t *an, int64_t *ad, uint32_t *top) {
    *ww = 1280; *wh = 720;
    SDL_GetWindowSize((SDL_Window *)platform_window(), ww, wh);
    mode_aspect(*ww, *wh, an, ad);
    int64_t t = (int64_t)*ww * *ad / *an;
    *top = (uint32_t)(t < *wh ? t : *wh);
    /* An explicit LB_WINDOW is the largest mode, at its own aspect, whatever the window is: on visionOS the window
     * is the system's, so LB_WINDOW=1280x1024 was not in the list and the game refused to start ("Your display
     * doesn't support the selected resolution", the simulator, 17 Nov). The smaller modes follow at that aspect. */
    static int lw = -1, lh = -1;
    if (lw < 0) {
        lw = lh = 0;
        if (const char *e = getenv("LB_WINDOW")) {
            if (sscanf(e, "%dx%d", &lw, &lh) != 2 || lw < 16 || lh < 16) lw = lh = 0;
        }
    }
    if (lw) { *an = lw; *ad = lh; *top = (uint32_t)lh; }
    uint32_t n = 1;  // the largest size that fits the window
    for (uint32_t h : k_mode_heights) if (h < *top) n++;
    return n;
}
static uint32_t mode_count() { int ww, wh; int64_t an, ad; uint32_t top; return mode_count(&ww, &wh, &an, &ad, &top); }
extern "C" void bridge_scaled_mode(uint32_t i, uint32_t *w, uint32_t *h) {
    int ww, wh;
    int64_t an, ad;
    uint32_t top, k = 0;
    mode_count(&ww, &wh, &an, &ad, &top);
    *h = top;
    *w = (uint32_t)(top * an / ad) & ~1u;
    if (i == 0) return;
    for (uint32_t mh : k_mode_heights) {
        if (mh >= top) continue;
        if (++k == i) { *h = mh; *w = (uint32_t)(mh * an / ad) & ~1u; return; }
    }
}

// The back buffer size (from CreateDevice/Reset) and the part of the window
// it is shown in: as large as fits at its own aspect, centred.
static uint32_t g_bb_w, g_bb_h;
static RECT view_rect() {
    int ww = 1280, wh = 720;
    SDL_GetWindowSize((SDL_Window *)platform_window(), &ww, &wh);
    RECT r = {0, 0, ww, wh};
    if (!g_bb_w || !g_bb_h) return r;
    int64_t w = (int64_t)wh * g_bb_w / g_bb_h, h = wh;
    if (w > ww) { w = ww; h = (int64_t)ww * g_bb_h / g_bb_w; }
    // within a pixel or two of the window: just stretch
    if (ww - w <= 2 && wh - h <= 2) return r;
    r.left = (LONG)((ww - w) / 2);
    r.top = (LONG)((wh - h) / 2);
    r.right = r.left + (LONG)w;
    r.bottom = r.top + (LONG)h;
    return r;
}
// The same rectangle in 0..1 window coordinates, for the touch overlay.
extern "C" void bridge_view_rect(float *x0, float *y0, float *x1, float *y1) {
    int ww = 1280, wh = 720;
    SDL_GetWindowSize((SDL_Window *)platform_window(), &ww, &wh);
    RECT r = view_rect();
    *x0 = (float)r.left / ww; *x1 = (float)r.right / ww;
    *y0 = (float)r.top / wh; *y1 = (float)r.bottom / wh;
}

void B_IDirect3D9_GetAdapterModeCount(CPU *c) { RET(mode_count(), 3); }
void B_IDirect3D9_EnumAdapterModes(CPU *c) {
    /* (this, adapter, format, mode, D3DDISPLAYMODE *) */
    uint32_t i = ARG(3), p = ARG(4);
    if (i >= mode_count()) RET(D3DERR_INVALIDCALL, 5);
    uint32_t w, h;
    bridge_scaled_mode(i, &w, &h);
    M32(p) = w;
    M32(p + 4) = h;
    M32(p + 8) = 60;
    M32(p + 12) = ARG(2) ? ARG(2) : D3DFMT_X8R8G8B8;
    RET(0, 5);
}

// The game sizes its first-run default config from the desktop mode, so
// never let this fail: fall back to the platform window's size.
void B_IDirect3D9_GetAdapterDisplayMode(CPU *c) {
    auto *d3d = (IDirect3D9 *)com_host(ARG(0));
    D3DDISPLAYMODE m = {};
    HRESULT hr = d3d->GetAdapterDisplayMode(ARG(1), &m);
    if (FAILED(hr) || !m.Width || !m.Height) {
        int w = 1280, h = 720;
        SDL_GetWindowSize((SDL_Window *)platform_window(), &w, &h);
        m.Width = (UINT)w;
        m.Height = (UINT)h;
        m.RefreshRate = 60;
        m.Format = D3DFMT_X8R8G8B8;
        LOG("GetAdapterDisplayMode failed (%08x); using %ux%u", (unsigned)hr, m.Width, m.Height);
    }
    if (!m.Format) m.Format = D3DFMT_X8R8G8B8;
    uint32_t p = ARG(2);
    M32(p) = m.Width;
    M32(p + 4) = m.Height;
    M32(p + 8) = m.RefreshRate;
    M32(p + 12) = m.Format;
    RET(0, 3);
}

static void fp_init(IDirect3DDevice9 *d);  // first-person depth, below
static void passes_init(IDirect3DDevice9 *d);  // LB_PASSES, below
static void d3d_passes_reset(IDirect3DDevice9 *d);
static void stereo_mask_present(bool reset);  // eye views' per-eye targets, below
static void stereo_post_present(bool reset);
static void scene_depth_release(void);  // LB_SKIP_SCENE_DEPTH, below
static void stereo_reads_reset(void);  // LB_STEREO_READS, below

void B_IDirect3D9_CreateDevice(CPU *c) {
    auto *d3d = (IDirect3D9 *)com_host(ARG(0));
    D3DPRESENT_PARAMETERS pp;
    pp_from_guest(ARG(5), &pp);
    LOG("CreateDevice %ux%u fmt=%d ds=%d/%d windowed(guest)=%u flags=%x interval=%x",
        pp.BackBufferWidth, pp.BackBufferHeight, pp.BackBufferFormat, pp.EnableAutoDepthStencil,
        pp.AutoDepthStencilFormat, M32(ARG(5) + 32), ARG(4), pp.PresentationInterval);
    IDirect3DDevice9 *dev = nullptr;
    DWORD flags = ARG(4) | D3DCREATE_MULTITHREADED;
    rt_host_affinity_begin();
    HRESULT hr = d3d->CreateDevice(ARG(1), (D3DDEVTYPE)ARG(2), (HWND)platform_window(), flags, &pp, &dev);
    rt_host_affinity_end();
    pp_to_guest(&pp, ARG(5));
    if (SUCCEEDED(hr)) { g_bb_w = pp.BackBufferWidth; g_bb_h = pp.BackBufferHeight; }
    if (SUCCEEDED(hr)) { extern void hud_screen_device(IDirect3DDevice9 *); hud_screen_device(dev); }
    if (SUCCEEDED(hr)) fp_init(dev);
    if (SUCCEEDED(hr)) passes_init(dev);
    if (ARG(6)) M32(ARG(6)) = SUCCEEDED(hr) ? d3d9_wrap(dev, IFACE_IDirect3DDevice9) : 0;
    LOG("CreateDevice -> %08x", (uint32_t)hr);
    RET(hr, 7);
}

// ---------------------------------------------------------------- device
void B_IDirect3DDevice9_GetCreationParameters(CPU *c) {
    auto *d = (IDirect3DDevice9 *)com_host(ARG(0));
    D3DDEVICE_CREATION_PARAMETERS p;
    HRESULT hr = d->GetCreationParameters(&p);
    uint32_t g = ARG(1);
    M32(g) = p.AdapterOrdinal;
    M32(g + 4) = p.DeviceType;
    M32(g + 8) = 0x00010010u;
    M32(g + 12) = p.BehaviorFlags;
    RET(hr, 2);
}

void B_IDirect3DDevice9_CreateAdditionalSwapChain(CPU *c) {
    auto *d = (IDirect3DDevice9 *)com_host(ARG(0));
    D3DPRESENT_PARAMETERS pp;
    pp_from_guest(ARG(1), &pp);
    IDirect3DSwapChain9 *sc = nullptr;
    HRESULT hr = d->CreateAdditionalSwapChain(&pp, &sc);
    pp_to_guest(&pp, ARG(1));
    if (ARG(2)) M32(ARG(2)) = d3d9_wrap(sc, IFACE_IDirect3DSwapChain9);
    RET(hr, 3);
}

static void hud_layer_release(void);  // LB_HUD_LAYER, below
void B_IDirect3DDevice9_Reset(CPU *c) {
    auto *d = (IDirect3DDevice9 *)com_host(ARG(0));
    D3DPRESENT_PARAMETERS pp;
    pp_from_guest(ARG(1), &pp);
    { extern void hud_screen_reset(void); hud_screen_reset(); }
    hud_layer_release();  // default-pool surfaces and the held back buffer: Reset refuses while they live
    // Drop the refs the stereo passes hold on the game's targets first: Reset wants no default-pool resource
    // referenced, and a failed Reset must not leave them held. They are looked for again afterwards.
    stereo_mask_present(true);
    stereo_post_present(true);
    scene_depth_release();  // LB_SKIP_SCENE_DEPTH's own copy is a default-pool texture; made again at the next copy
    stereo_reads_reset();
    rt_host_affinity_begin();
    HRESULT hr = d->Reset(&pp);
    rt_host_affinity_end();
    pp_to_guest(&pp, ARG(1));
    if (SUCCEEDED(hr)) { g_bb_w = pp.BackBufferWidth; g_bb_h = pp.BackBufferHeight; }
    if (SUCCEEDED(hr) && g_d3d_fp) d3d_fp_target(d);  // Reset binds the back buffer again
    if (SUCCEEDED(hr) && g_d3d_passes) d3d_passes_reset(d);  // Reset binds the back buffer and drops the transforms
    LOG("Reset %ux%u -> %08x", pp.BackBufferWidth, pp.BackBufferHeight, (uint32_t)hr);
    RET(hr, 2);
}

// LB_D3DTRACE=from:to[,from:to...] logs every generated bridge call made during those
// frames (counted by Present) to stderr.
int g_d3d_trace;
static int g_frame, g_trace_from = -1;

static void trace_camera_changed(void);
void d3d_trace(CPU *c, const char *name, int nargs) {
    trace_camera_changed();
    if (strstr(name, "Draw")) fprintf(stderr, "D3D %d #%d %s", g_frame, g_d3d_draws, name);
    else fprintf(stderr, "D3D %d %s", g_frame, name);
    for (int i = 1; i <= nargs; i++) fprintf(stderr, " %x", ARG(i));
    if (strstr(name, "ConstantF") && ARG(2))
        for (uint32_t i = 0; i < ARG(3) * 4 && i < 64; i++)
            fprintf(stderr, "%s%g", i % 4 ? " " : " | ", *(float *)GPTR(ARG(2) + 4 * i));
    if (strstr(name, "SetTransform") && ARG(2))
        for (uint32_t i = 0; i < 16; i++)
            fprintf(stderr, "%s%g", i % 4 ? " " : " | ", *(float *)GPTR(ARG(2) + 4 * i));
    // Which shader: FNV-1a 64 of its bytecode and the length in bytes, so it can be found in the game's shader
    // packages (tools/shader_index.py reads them) without the bytecode itself in the log.
    const bool ps = strstr(name, "SetPixelShader") && !strstr(name, "Constant");
    const bool vs = strstr(name, "SetVertexShader") && !strstr(name, "Constant");
    if ((ps || vs) && ARG(1)) {
        void *h = com_host(ARG(1));
        UINT size = 0;
        HRESULT hr = ps ? ((IDirect3DPixelShader9 *)h)->GetFunction(nullptr, &size)
                        : ((IDirect3DVertexShader9 *)h)->GetFunction(nullptr, &size);
        std::vector<uint8_t> code(size);
        if (SUCCEEDED(hr) && size)
            hr = ps ? ((IDirect3DPixelShader9 *)h)->GetFunction(code.data(), &size)
                    : ((IDirect3DVertexShader9 *)h)->GetFunction(code.data(), &size);
        if (SUCCEEDED(hr) && size) {
            uint64_t f = 0xcbf29ce484222325ull;
            for (uint8_t b : code) { f ^= b; f *= 0x100000001b3ull; }
            fprintf(stderr, " fnv %016llx len %u", (unsigned long long)f, size);
        }
    }
    fprintf(stderr, "\n");
}

// LB_BISECT=F: on frame F+2k, skip the k-th draw call of the frame and save
// a screenshot after presenting it (finds which draw produces an artefact).
int g_bisect, g_d3d_draws;
static int g_last_class = -1;      // the class of the draw being made (d3d_passes_draw), for LB_SKIP_CLASS
/* LB_DEPTH_COPY=1: the game redraws the whole scene into an R32F colour target only to have its depth as a texture
 * (the "depth" pass class, a third of a frame's draws). Its values, P33 (1 - near / z), are exactly the hardware depth
 * the main pass already wrote, so instead: at the depth pass's first draw, copy the main pass's depth-stencil into
 * that target (DXVK, every stereo layer), and skip the pass's draws. The first-person depth draws stay. */
static int g_depth_copy = -1;
static IDirect3DSurface9 *g_main_ds;   // the main pass's depth-stencil this frame (held)
static IDirect3DDevice9 *g_pass_device;
static bool g_depth_copied;
extern "C" long dxvk_copy_depth_to_float(void *device, void *depthStencil, void *floatTarget);
// LB_SKIP_SCENE_DEPTH (below): the switch (-1 not read yet), and the depth-stencil bound at this frame's first main-pass
// draw (identity only, never dereferenced; forgotten at Present).
static int g_skip_scene_depth = -1;
static void *g_resz_main_ds;
static bool skip_scene_depth(void);  // reads the switch on first use
static void scene_depth_main_draw(void);
extern "C" void dxvk_stereo_set_view_ui_offsets(const float view0[4], const float view1[4]);
/* Live stereo: the interface (pass class ui: menus, HUD) at LB_STEREO_HUD_DEPTH metres (default 2) instead of at
 * infinity. g_ui_k is each view's clip offset for a point at that depth, set each frame by stereo_after_present. */
static float g_ui_k[2][2];  // [view][x, y]

/* LB_HUD_LAYER=1 (immersive): the interface is drawn on its own. Its draws (the ui pass class: into the back buffer
 * after the final image) go to a transparent RGBA target of the back buffer's size instead, and that target goes to
 * the compositor beside the frame (dxvk_present_tap_set_hud), which shows it as a flat layer ahead of the frame's
 * camera. Then the depth mesh never moves it: before, panning tore the reticle in two (each pixel was placed at the
 * depth of the scene behind it). Stereo HUD offsets are off with it (the layer is drawn once, as a plane).
 *  - Only while the immersive layer has the present tap to itself (skyrim_hud_layer_exclusive, from
 *    ipad/immersive_bridge.mm), decided at each frame's first ui draw. Otherwise the window shows the game, and the
 *    interface stays in the picture as before.
 *  - The game's depth-stencil stays bound: menu and loading-screen models are depth-tested, and the interface may
 *    mask with stencil. It already served draws into the back buffer, so it fits a target of that size; one that
 *    does not (multisampled, or smaller) is swapped for the target's own D24S8 while the target is bound.
 *  - Alpha is coverage. The game blends colour onto the target as it would onto the back buffer, but alpha gets its
 *    own blend (SEPARATEALPHABLENDENABLE): ONE, INVSRCALPHA, or ZERO, ONE when the colour blend is additive
 *    (DESTBLEND ONE). So the target holds the interface's gamma-space colour premultiplied by coverage, and its
 *    coverage in alpha (overlapping layers included), which the compositor puts over the scene. The game's own
 *    separate-alpha states come back at its next draw outside the ui pass, and before Present.
 *  - The target has one layer under multiview (dxvk_stereo_create_mono), so the pass stays mono, as it was into the
 *    back buffer.
 *  - The target is cleared once per frame over its whole area, whatever the game's viewport and scissor rect.
 *    SetRenderTarget resets both, so the game's are put back after each switch, and again when the back buffer is
 *    put back before Present.
 *  - The pass tracking (d3d_passes_target, d3d_fp_target) sees the target as the back buffer. */
static int g_hud_layer = -1;
static std::atomic<bool> g_hud_exclusive{false};
static IDirect3DSurface9 *g_hud_rt, *g_hud_ds;              // the target; its own depth-stencil, made only if needed
static IDirect3DSurface9 *g_hud_saved_rt, *g_hud_saved_ds;  // to put back: the back buffer; a game DS swapped out
static uint32_t g_hud_failed_w, g_hud_failed_h;             // a size the target could not be made at (not retried)
static bool g_hud_used, g_hud_ds_cleared;
static const D3DRENDERSTATETYPE k_hud_blend_states[4] = {D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA,
                                                         D3DRS_DESTBLENDALPHA, D3DRS_BLENDOPALPHA};
static DWORD g_hud_blend_game[4], g_hud_blend_set[4];  // the game's values; the ones forced last
static bool g_hud_blend_on;
extern "C" void dxvk_present_tap_set_hud(void *surface);
extern "C" void dxvk_stereo_create_mono(int on);
/* 1 while the immersive layer has the present tap to itself, 0 otherwise (ipad/immersive_bridge.mm). Any thread. */
extern "C" void skyrim_hud_layer_exclusive(int on) { g_hud_exclusive.store(on != 0, std::memory_order_release); }
static bool hud_layer_on(void) {
#if !defined(__APPLE__)
    return false;  // the present tap is Apple-only
#endif
    if (g_hud_layer < 0) {
        const char *e = getenv("LB_HUD_LAYER");
        g_hud_layer = e && !strcmp(e, "1");
        if (g_hud_layer) LOG("hud layer: the interface is drawn on its own while the immersive layer runs");
    }
    return g_hud_layer == 1;
}
static void hud_target_release(void) {
    if (g_hud_rt) { g_hud_rt->Release(); g_hud_rt = nullptr; }
    if (g_hud_ds) { g_hud_ds->Release(); g_hud_ds = nullptr; }
}
/* Before Reset (default-pool surfaces: Reset refuses while they live): the targets and anything held for the frame.
 * Reset puts every device state back, so nothing is restored. */
static void hud_layer_release(void) {
    hud_target_release();
    if (g_hud_saved_rt) { g_hud_saved_rt->Release(); g_hud_saved_rt = nullptr; }
    if (g_hud_saved_ds) { g_hud_saved_ds->Release(); g_hud_saved_ds = nullptr; }
    g_hud_used = g_hud_blend_on = false;
    g_hud_failed_w = g_hud_failed_h = 0;
}
static IDirect3DSurface9 *hud_create(IDirect3DDevice9 *d, bool depth) {
    IDirect3DSurface9 *s = nullptr;
#if defined(__APPLE__)
    dxvk_stereo_create_mono(1);
#endif
    const HRESULT hr =
        depth ? d->CreateDepthStencilSurface(g_bb_w, g_bb_h, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &s, nullptr)
              : d->CreateRenderTarget(g_bb_w, g_bb_h, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &s, nullptr);
#if defined(__APPLE__)
    dxvk_stereo_create_mono(0);
#endif
    return SUCCEEDED(hr) ? s : nullptr;
}
/* Clear the bound target over its whole area: Clear is limited to the viewport and, when enabled, the scissor rect. */
static void hud_clear(IDirect3DDevice9 *d, DWORD flags) {
    D3DVIEWPORT9 vp;
    RECT sc;
    d->GetViewport(&vp);
    d->GetScissorRect(&sc);
    const D3DVIEWPORT9 full = {0, 0, g_bb_w, g_bb_h, 0.0f, 1.0f};
    const RECT all = {0, 0, (LONG)g_bb_w, (LONG)g_bb_h};
    d->SetViewport(&full);
    d->SetScissorRect(&all);
    d->Clear(0, nullptr, flags, 0x00000000, 1.0f, 0);
    d->SetViewport(&vp);
    d->SetScissorRect(&sc);
}
/* Alpha as coverage for the draw about to go into the target. A state that no longer holds the value forced last
 * was set by the game since, so that is the game's value to put back. (A game that sets exactly the forced value
 * meanwhile gets its earlier one back; the bridge does not hook SetRenderState.) */
static void hud_blend_force(IDirect3DDevice9 *d) {
    DWORD dst = D3DBLEND_ZERO;
    d->GetRenderState(D3DRS_DESTBLEND, &dst);
    const bool add = dst == D3DBLEND_ONE;  // additive: colour added, the scene behind not covered
    const DWORD want[4] = {TRUE, (DWORD)(add ? D3DBLEND_ZERO : D3DBLEND_ONE),
                           (DWORD)(add ? D3DBLEND_ONE : D3DBLEND_INVSRCALPHA), D3DBLENDOP_ADD};
    for (int i = 0; i < 4; i++) {
        DWORD now = 0;
        d->GetRenderState(k_hud_blend_states[i], &now);
        if (!g_hud_blend_on || now != g_hud_blend_set[i]) g_hud_blend_game[i] = now;
        if (now != want[i]) d->SetRenderState(k_hud_blend_states[i], want[i]);
        g_hud_blend_set[i] = want[i];
    }
    g_hud_blend_on = true;
}
static void hud_blend_restore(IDirect3DDevice9 *d) {
    if (!g_hud_blend_on || !d) return;
    for (int i = 0; i < 4; i++) {
        DWORD now = 0;
        d->GetRenderState(k_hud_blend_states[i], &now);
        if (now == g_hud_blend_set[i] && now != g_hud_blend_game[i])
            d->SetRenderState(k_hud_blend_states[i], g_hud_blend_game[i]);
    }
    g_hud_blend_on = false;
}
/* With the target bound: keep the game's depth-stencil if it fits, else use the target's own. */
static void hud_layer_depth(IDirect3DDevice9 *d) {
    IDirect3DSurface9 *ds = nullptr;
    d->GetDepthStencilSurface(&ds);
    if (ds) ds->Release();
    if (!ds || ds == g_hud_ds) return;
    D3DSURFACE_DESC desc;
    if (SUCCEEDED(ds->GetDesc(&desc)) && desc.MultiSampleType == D3DMULTISAMPLE_NONE && desc.Width >= g_bb_w &&
        desc.Height >= g_bb_h)
        return;
    if (!g_hud_ds && !(g_hud_ds = hud_create(d, true))) return;
    if (g_hud_saved_ds) g_hud_saved_ds->Release();
    g_hud_saved_ds = ds;
    ds->AddRef();
    d->SetDepthStencilSurface(g_hud_ds);
    if (!g_hud_ds_cleared) {
        hud_clear(d, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL);
        g_hud_ds_cleared = true;
    }
}
/* At a ui draw: make sure it lands in the target (cleared once per frame), with alpha as coverage. */
static void hud_layer_draw(IDirect3DDevice9 *d) {
    if (!d || !g_bb_w || !g_bb_h) return;
    if (!g_hud_used && !g_hud_exclusive.load(std::memory_order_acquire)) return;
    if (g_hud_rt && !g_hud_used) {
        D3DSURFACE_DESC desc;
        if (FAILED(g_hud_rt->GetDesc(&desc)) || desc.Width != g_bb_w || desc.Height != g_bb_h) hud_target_release();
    }
    if (!g_hud_rt) {
        if (g_hud_failed_w == g_bb_w && g_hud_failed_h == g_bb_h) return;
        if (!(g_hud_rt = hud_create(d, false))) {
            g_hud_failed_w = g_bb_w;
            g_hud_failed_h = g_bb_h;
            LOG("hud layer: could not create a %ux%u target; the interface stays in the picture", g_bb_w, g_bb_h);
            return;
        }
    }
    IDirect3DSurface9 *rt = nullptr;
    d->GetRenderTarget(0, &rt);
    if (rt) rt->Release();
    if (rt != g_hud_rt) {
        if (!g_hud_used) {
            // First ui draw of the frame: remember what to put back.
            g_hud_saved_rt = rt;
            if (g_hud_saved_rt) g_hud_saved_rt->AddRef();
        }
        D3DVIEWPORT9 vp;
        RECT sc;
        d->GetViewport(&vp);
        d->GetScissorRect(&sc);
        d->SetRenderTarget(0, g_hud_rt);
        if (!g_hud_used) {
            hud_clear(d, D3DCLEAR_TARGET);
            g_hud_used = true;
            g_hud_ds_cleared = false;
        }
        d->SetViewport(&vp);
        d->SetScissorRect(&sc);
    }
    hud_layer_depth(d);
    hud_blend_force(d);
}
/* Before Present: name the target for the tap and put the game's targets and states back. */
static void hud_layer_present(IDirect3DDevice9 *d) {
#if defined(__APPLE__)
    dxvk_present_tap_set_hud(g_hud_used ? g_hud_rt : nullptr);
#endif
    if (!g_hud_used) return;
    hud_blend_restore(d);
    IDirect3DSurface9 *rt = nullptr, *ds = nullptr;
    d->GetRenderTarget(0, &rt);
    if (rt) rt->Release();
    d->GetDepthStencilSurface(&ds);
    if (ds) ds->Release();
    if (rt == g_hud_rt && g_hud_saved_rt) {
        D3DVIEWPORT9 vp;
        RECT sc;
        d->GetViewport(&vp);
        d->GetScissorRect(&sc);
        d->SetRenderTarget(0, g_hud_saved_rt);
        d->SetViewport(&vp);
        d->SetScissorRect(&sc);
    }
    if (g_hud_ds && ds == g_hud_ds) d->SetDepthStencilSurface(g_hud_saved_ds);
    if (g_hud_saved_rt) { g_hud_saved_rt->Release(); g_hud_saved_rt = nullptr; }
    if (g_hud_saved_ds) { g_hud_saved_ds->Release(); g_hud_saved_ds = nullptr; }
    g_hud_used = false;
}
static bool g_ui_shift_on;
static bool g_ui_overlay_on;              // the interface's offset on perspective vertices too (stereo_ui_overlay)
static void stereo_ui_overlay(bool on);  // below
static uint32_t g_skip_class_mask;  // LB_SKIP_CLASS=depth,shadow,...: skip every draw of those classes (timing only)
static bool g_skip_rt_on;      // LB_SKIP_RT: draws into targets of the listed sizes are skipped (skip_rt_draw, below)
static bool g_skip_rt_now;     // ... and the draw being made is one of them
static int g_reads_from = -1;  // LB_STEREO_READS: first frame of the read graph (stereo_reads_draw, below); -1 off
static uint32_t g_last_prims;  // the primitive count of the draw being made (d3d_passes_draw), for LB_STEREO_READS
static void stereo_reads_draw(int k, uint32_t prims);
static int g_bisect_from = -1, g_draw_no;
static bool g_bisect_window;  // inside LB_BISECT's 160 frames (g_bisect is also set for LB_SKIP_DRAWS / LB_FP_SKIP)

// LB_SKIP_DRAWS=F:A-B[,F:A-B...]: on frame F (the frame being drawn, as in LB_SHOT and LB_D3DTRACE: the number its
// Present will have) skip draws A to B, counted from 0 at the frame's first draw (the #n of LB_D3DTRACE's lines).
// With LB_SHOT=F the picture shows what those draws contributed. Experiments only.
struct SkipRange { int frame, from, to; };
static std::vector<SkipRange> g_skip_ranges;
static bool g_skip_ranges_read;
static void skip_ranges_read(void) {
    g_skip_ranges_read = true;
    for (const char *e = getenv("LB_SKIP_DRAWS"); e && *e;) {
        SkipRange r = {};
        int n = sscanf(e, "%d:%d-%d", &r.frame, &r.from, &r.to);
        if (n == 2) r.to = r.from;
        if (n >= 2) g_skip_ranges.push_back(r);
        e = strchr(e, ',');
        if (e) e++;
    }
    if (!g_skip_ranges.empty()) LOG("LB_SKIP_DRAWS: %zu ranges", g_skip_ranges.size());
}
static bool skip_ranges_hit(void) {
    const int frame = g_frame + 1, draw = g_d3d_draws - 1;  // g_d3d_draws already counts this draw
    for (const SkipRange &r : g_skip_ranges)
        if (r.frame == frame && draw >= r.from && draw <= r.to) return true;
    return false;
}
static bool fp_skip_now(void);  // LB_FP_SKIP, below

static bool depth_copy_draw(void);
static bool skip_decide(void);
bool d3d_skip_draw(void) {
    const bool skip = skip_decide();
    // LB_STEREO_READS records only the draws that are made (with g_bisect off, d3d_passes_draw records them all).
    if (g_reads_from >= 0 && !skip) stereo_reads_draw(g_last_class, g_last_prims);
    return skip;
}
static bool skip_decide(void) {
    if (g_depth_copy == 1 && depth_copy_draw()) return true;
    if (g_skip_class_mask && g_last_class >= 0 && (g_skip_class_mask >> g_last_class & 1)) return true;
    if (g_skip_rt_now) return true;
    if (!g_skip_ranges.empty() && skip_ranges_hit()) return true;
    if (fp_skip_now()) return true;
    if (!g_bisect_window) return false;
    int k = g_frame - g_bisect_from;
    return k >= 0 && !(k & 1) && g_draw_no++ == k / 2;
}

static void bisect_present(void) {
    if (g_bisect_from < 0) {
        const char *e = getenv("LB_BISECT");
        g_bisect_from = e ? atoi(e) : 1 << 30;
    }
    int k = g_frame - 1 - g_bisect_from;
    if (k >= 0 && !(k & 1) && g_bisect_window) {
        char cmd[256];
        snprintf(cmd, sizeof cmd, "import -window root %s/skip_%03d.png",
                 getenv("LB_BISECT_DIR") ? getenv("LB_BISECT_DIR") : ".", k / 2);
#if defined(__APPLE__)
#if !TARGET_OS_IPHONE
        if (system(cmd)) {}
#else
        LOG("LB_BISECT screenshot export is unavailable on iOS; rendering continues");
#endif
#else
        if (system(cmd)) {}
#endif
    }
    g_draw_no = 0;
    if (!g_skip_ranges_read) skip_ranges_read();
    static const bool fp_skip = getenv("LB_FP_SKIP") || getenv("LB_STEREO_HYBRID");  // both skip draws
    g_bisect_window = g_frame >= g_bisect_from && g_frame < g_bisect_from + 160;
    g_bisect = g_bisect_window || !g_skip_ranges.empty() || fp_skip || g_skip_class_mask || g_depth_copy == 1 || g_skip_rt_on;
}

// LB_PASSES=1 logs, at each Present, the frame's draw calls and primitives by the kind of pass they belong to, so
// we can tell how much of a frame a second eye would have to draw again (twcclegg/skyrim-apple#23):
//   pass <frame> shadow=<draws>/<prims> mask=.. main=.. depth=.. fp=.. fx=.. post=.. ui=.. other=..
//        overlay=<draws> rt=<changes>
// <frame> is the one in the same frame's "ft" line (LB_FRAMETIMES), the classes add up to its draw count, overlay
// counts the ui draws live stereo placed as the interface through stereo_ui_overlay (the screen blood), and rt
// counts changes of render target 0. LB_PASSES=2 also logs each run of draws of one class into one target, in the
// LB_D3DTRACE frames (without it, the first frame), to check the classes against a real frame:
//   passdbg <frame> <class> <w>x<h> fmt=<D3DFORMAT> ds=<depth-stencil bound> draws=<n> prims=<n>
// and, every frame, a line on the first-person pass (d3d_first_person):
//   fpdbg <frame> runs=<n> mask=<draws> prepass=<draws> colour=<draws> other=<draws> depth=<draws>
//         draws=#<first>-#<last> near=<first-person near plane> [UNEXPECTED]
// Off, it costs one branch per draw call, target change and Clear. g_d3d_passes turns the hooks on: also without
// LB_PASSES when the first-person flag is wanted (LB_FP=1, LB_FP_SKIP, LB_STEREO_EYE_UNITS set, LB_SKIP_CLASS or
// LB_DEPTH_COPY), then with no pass lines, with LB_PASS_STATS (its own lines only), and for the switches that use
// the pass class or the target bound (LB_SKIP_RT, LB_STEREO_READS).
int g_d3d_passes;
static int g_passes_log;  // LB_PASSES: 0 no lines, 1 pass lines, 2 also passdbg and fpdbg lines
enum PassClass {
    PASS_SHADOW, PASS_MASK, PASS_MAIN, PASS_DEPTH, PASS_FP, PASS_FX, PASS_POST, PASS_UI, PASS_OTHER, PASS_COUNT
};
static const char *const k_pass_names[PASS_COUNT] = {"shadow", "mask", "main", "depth", "fp",
                                                     "fx",     "post", "ui",   "other"};
struct PassTotals { int draws; uint32_t prims; };  // per class and frame (a GPU time per class would go here too)
struct PassTarget { void *rt; uint32_t w, h, fmt; bool ds, bb; };  // what draws go to now (rt: identity only)
static PassTarget g_pass_biggest, g_pass_biggest_now;  // the largest non-back-buffer target drawn to: last frame, this one
static int g_pass_draws_last[16];  // draws per pass class last frame (for the late-eyes report)
struct PassFrame {
    PassTotals cls[PASS_COUNT];
    int rt_changes;
    bool seen_main, seen_depth, seen_bb;  // a main / depth / back buffer draw happened this frame
    bool bb_post;                         // every draw since the back buffer was bound was of the post class
    bool seen_ui;                         // an interface (ui) draw went into the back buffer this frame
    // First-person detection (d3d_first_person, below)
    bool fp_late;                         // in the late pass: after its Clear of depth only, until its projection ends
    bool fp_late_confirmed;               // ... and its projection was seen to be the first-person one
    bool fp_proj;                         // the projection set last is the first-person one
    bool overlay_proj;                    // ... the screen blood's camera (near plane 1, neither world nor first person)
    float overlay_near, overlay_world;    // its near plane, and the world camera's when it was set (for the log)
    int overlay_draws;                    // draws placed as the interface by stereo_ui_overlay
    bool fp;                              // fp_late || fp_proj, and a target that allows it
    bool fp_last_draw;                    // the frame's previous draw was a first-person one
    int fp_runs, fp_kind_draws[FP_KINDS]; // runs of consecutive first-person draws; draws by kind (index = kind)
    int fp_first, fp_last;                // frame draw numbers (#n of LB_D3DTRACE) of the first and last of them
};
struct PassRun { int cls; int draws; uint32_t prims; PassTarget t; };  // LB_PASSES=2: draws since the last line
static PassTarget g_pass_target;
static PassFrame g_pass_frame;
static PassRun g_pass_run = {-1, 0, 0, {}};
static bool g_passdbg;

/* First-person draws (twcclegg/skyrim-apple#23, stage 1): the arms, the weapon, the spell hand and the hand's effect,
 * drawn with the game's first-person camera, whose projection has its own near plane (5; the world's is 15). Traced in
 * Riverwood (TESV 1.9.32.0.8, low preset, 1280x720) with empty hands, a sword, and a sword plus Flames, a frame draws
 * the first-person meshes in three places, each time after a SetTransform(D3DTS_PROJECTION) with that near plane:
 *   mask     into the 960x540 pass (the "mask" class), first depth only, then writing red only: the hands in the
 *            screen-space sun-shadow mask (10 draws with a sword: 5 + 5)
 *   prepass  first thing in the main pass on the scene target, colour writes off: the hands' depth, so the world is not
 *            drawn behind them (5 draws). Skipping the late pass leaves flat silhouettes in the clear colour there.
 *   late     after the world's effects and the sun's first occlusion query, still before tone mapping:
 *              Clear(ZBUFFER only, z 1)   on the scene target; its colour (the world) stays
 *              colour  the meshes with lighting, then the hand's effect (Flames: 3 more additive draws)
 *              other   with Flames, one draw into a cleared A8R8G8B8 target of back-buffer size (the fire's)
 *              Clear(ZBUFFER only) on the scene's R32F depth target, which keeps the world's depth (not cleared)
 *              depth   the opaque meshes again (5), writing their depth over the world's
 *            then the scene target with the world's projection again (the sun's second query) and the post chain.
 * The flag is on during the late pass (from its Clear of depth only into a back-buffer-sized target, once the main
 * pass has drawn, until a projection with another near plane or a target that is not back-buffer-sized), and
 * whenever the projection set last has the near plane learnt from the late pass and not the world camera's. So the
 * mask and prepass draws are caught only once a late pass was seen (from the second first-person frame on).
 * Third person has no such Clear and no such projection. The loading screen's model has a Clear of depth only but the
 * world's near plane, and is not counted. The game keeps drawing the first-person pass under menus that show the
 * world (the Tab menu), so the flag is on there too.
 * The flag is set and cleared on the thread making the device calls, between draws, so code on the bridge's draw path
 * (DXVK per-draw state, a stereo shift) can read it for the draw being made. It needs the pass hooks: LB_PASSES,
 * LB_FP=1, LB_FP_SKIP or LB_STEREO_EYE_UNITS; otherwise it is always off. */
static float g_fp_near;                // the first-person near plane, learnt from a late pass (0: not yet)
static void (*g_fp_listener)(int kind);
static void stereo_fp_changed(int kind);  // stereo captures with the eye offset on first-person draws only, below
static bool stereo_skip_fp(void);         // stereo captures: a frame drawn with no first-person draws, below
static void stereo_late_eyes(void);       // eye views, LB_EYE_LATE: the eyes turned toward the head, below
static void stereo_mask_seen(void);       // eye views: the sun-shadow mask given a layer per eye, below
static void stereo_mask_present(bool reset);
static void stereo_post_draw(void);           // eye views: the post chain's per-eye targets given a layer per eye, below
static void stereo_post_present(bool reset);
static void stereo_reads_init(void);                   // LB_STEREO_READS, below
static void stereo_reads_draw(int k, uint32_t prims);
static void stereo_reads_present(void);

// The kind of the first-person draw being made, from the target bound (FP_NONE outside first-person draws).
// With LB_SKIP_SCENE_DEPTH=1 the sun-shadow mask is drawn at the back buffer's size (A8R8G8B8), so the hands' draws into
// it come out as FP_OTHER, not FP_MASK: LB_FP_SKIP=mask then matches nothing, and late or colour also skip them.
static int fp_kind(void) {
    const PassFrame &f = g_pass_frame;
    if (!f.fp) return FP_NONE;
    const PassTarget &t = g_pass_target;
    if (t.w != g_bb_w || t.h != g_bb_h) return FP_MASK;
    if (t.fmt == D3DFMT_R32F) return FP_DEPTH;
    if (t.fmt != D3DFMT_A16B16G16R16F) return FP_OTHER;
    return f.fp_late ? FP_COLOUR : FP_PREPASS;
}
// Called after anything fp_kind() reads has changed (the target, the late-pass flag, the projection). The kind last
// reported is kept here rather than recomputed before the change, since the caller may already have updated the
// target or fp_late, and a change of kind with fp on throughout (colour to depth in the late pass) would be missed.
static int g_fp_kind_reported = FP_NONE;
static void fp_update(void) {
    PassFrame &f = g_pass_frame;
    const PassTarget &t = g_pass_target;
    f.fp = (f.fp_late || f.fp_proj) && t.rt && !t.bb && !hud_screen_in_pass();
    const int now = fp_kind();
    if (now == g_fp_kind_reported) return;
    g_fp_kind_reported = now;
    stereo_fp_changed(now);
    if (g_fp_listener) g_fp_listener(now);
}
bool d3d_first_person(void) { return g_pass_frame.fp; }
extern "C" int skyrim_first_person_pass(void) { return fp_kind(); }
extern "C" void skyrim_first_person_listen(void (*fn)(int kind)) { g_fp_listener = fn; }

// Whether the texture bound to stage 0 is a render target: an earlier pass's output, not a texture the game loaded.
static bool stage0_render_target(void) {
    IDirect3DBaseTexture9 *base = nullptr;
    if (!g_pass_device || FAILED(g_pass_device->GetTexture(0, &base)) || !base) return false;
    D3DSURFACE_DESC desc = {};
    const bool rt = base->GetType() == D3DRTYPE_TEXTURE &&
                    SUCCEEDED(static_cast<IDirect3DTexture9 *>(base)->GetLevelDesc(0, &desc)) &&
                    (desc.Usage & D3DUSAGE_RENDERTARGET);
    base->Release();
    return rt;
}

// Whether the pixel shader bound declares sampler s0, so the draw reads what stage 0 holds: bindings persist across
// draws, and a render target left there by the final image says nothing about a draw that samples only other stages,
// or nothing. Read from the bytecode once per shader (ps_2_0 and later; shader model 1, which has no sampler
// declarations, and the fixed-function pipeline count as not sampling it). Only back-buffer quads after a post draw
// ask, a few shaders a frame.
struct PsSamplesS0 {
    IDirect3DPixelShader9 *ps;  // held, so its address is not reused while it keys the cache
    bool s0;
};
static std::vector<PsSamplesS0> g_ps_s0_cache;
static void ps_s0_forget(void) {
    for (PsSamplesS0 &c : g_ps_s0_cache) c.ps->Release();
    g_ps_s0_cache.clear();
}
static bool ps_declares_s0(const uint32_t *in, size_t count) {
    if (count < 2 || (in[0] >> 16) != 0xFFFF || ((in[0] >> 8) & 0xFF) < 2) return false;
    const uint32_t op_dcl = 31, sampler = 10;
    for (size_t i = 1; i < count;) {
        const uint32_t tok = in[i], op = tok & 0xFFFF;
        if (tok == 0x0000FFFF) break;
        if (op == 0xFFFE) { i += 1 + ((tok >> 16) & 0x7FFF); continue; }  // comment (CTAB...)
        const size_t len = (tok >> 24) & 0xF;
        if (i + 1 + len > count) return false;
        if (op == op_dcl && len == 2) {
            const uint32_t reg = in[i + 2], type = ((reg >> 28) & 7) | ((reg >> 8) & 0x18);
            if (type == sampler && (reg & 0x7FF) == 0) return true;
        }
        i += 1 + len;
    }
    return false;
}
static bool ps_samples_s0(void) {
    IDirect3DPixelShader9 *ps = nullptr;
    if (!g_pass_device || FAILED(g_pass_device->GetPixelShader(&ps)) || !ps) return false;
    for (const PsSamplesS0 &c : g_ps_s0_cache)
        if (c.ps == ps) {
            ps->Release();
            return c.s0;
        }
    UINT size = 0;
    std::vector<uint32_t> code;
    if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size >= 8) {
        code.resize(size / 4);
        if (FAILED(ps->GetFunction(code.data(), &size))) code.clear();
    }
    const bool s0 = !code.empty() && ps_declares_s0(code.data(), code.size());
    if (g_ps_s0_cache.size() >= 256) ps_s0_forget();
    g_ps_s0_cache.push_back({ps, s0});  // keeps the reference GetPixelShader gave
    return s0;
}

// The class of a draw, from the targets bound and what the frame drew before. Sizes are relative to the back
// buffer (CreateDevice/Reset), never absolute. First match wins. "Seen" means it matches the Riverwood frame
// traced with LB_D3DTRACE (docs/perf/LOG.md, 2026-11-10); everything else is unverified, check it with LB_PASSES=2.
//   ui      a menu drawn into the second screen's image (hud_screen.cpp, Android dual screen only), or any other
//           draw into the back buffer: the HUD and menus over the final image (seen: 17 draws after the final image
//           in Riverwood), and the screen blood (live stereo places it as the HUD: stereo_ui_overlay)
//   post    the first draw into the back buffer since it was bound, if it is a quad (<= 2 primitives): the final
//           image (seen in Riverwood; the game also draws one quad into the back buffer earlier in the frame); and
//           each quad right after it, while every draw since the binding has been one, whose pixel shader samples
//           s0 with a render target bound in stage 0: an image-space effect blended over the final image (seen in
//           the boss fight: a blur of a quarter-size target, pixel shader constants Image/BlurOffsets/BlurScale/
//           ColorRange, drawn second; as interface it got the interface's per-eye offset and showed as a shifted
//           copy of the picture). Interface draws sample their own textures, not render targets (no such quad seen
//           in the boss fight's HUD, console, main menu, loading screen, Tab menu, inventory or Escape menu).
//           Neither applies once an interface draw has gone into the back buffer this frame: a quad drawn after the
//           back buffer is bound again then (an interface pass that drew into its own target) stays ui
//   fp      a first-person draw (d3d_first_person, above; seen in Riverwood with empty hands, a sword and Flames),
//           whatever the target: the late pass, and its prepass and mask draws otherwise counted as main and mask
//   depth   an R32F colour target of back-buffer size: the scene's depth drawn again (seen, 638 draws)
//   main    an A16B16G16R16F target of back-buffer size with a depth-stencil bound, before the depth pass (size and
//           format seen, 620 draws; the depth-stencil and "before" unverified)
//   fx      the same target after the depth pass (unverified)
//   shadow  a depth-stencil bound, target not of back-buffer aspect: the 512x1024 shadow map, also the two 512x512
//           targets of the traced frame (unverified)
//   mask    a depth-stencil bound, back-buffer aspect, and either smaller or back-buffer-sized A8R8G8B8 before the
//           main and depth passes: the deferred sun-shadow mask, an A8R8G8B8 target of the back buffer's size times
//           iShadowMaskQuarter/4 with its own D24S8 depth-stencil of that size (seen: 960x660 at 1280x880 with 3, 306
//           draws writing red, sampling the shadow map; 1280x880 with 4, then with the main pass's depth-stencil;
//           skipping it removes the sun's shadows). With an A8R8G8B8 scene target (bFloatPointRenderTarget=0) the
//           main pass before the depth pass is counted here too. Formerly called "refl"; LB_SKIP_CLASS still takes
//           that name.
//   post    no depth-stencil and <= 2 primitives: full-screen quads, the luminance chain and filters (unverified)
//   fx      any other draw into a back-buffer-sized target after the depth pass (unverified)
//   other   the rest
static int pass_class(uint32_t prims) {
    const PassTarget &t = g_pass_target;
    PassFrame &f = g_pass_frame;
    bool bb_size = g_bb_w && t.w == g_bb_w && t.h == g_bb_h;
    int64_t skew = (int64_t)t.w * g_bb_h - (int64_t)t.h * g_bb_w;  // within a pixel of height: back-buffer aspect
    bool bb_aspect = g_bb_w && t.w && (skew < 0 ? -skew : skew) <= (int64_t)g_bb_w;
    bool smaller = t.w < g_bb_w;
    if (hud_screen_in_pass()) return PASS_UI;
    if (t.bb) {
        bool first = !f.seen_bb;
        f.seen_bb = true;
        f.bb_post = !f.seen_ui && prims <= 2 && (first || (f.bb_post && stage0_render_target() && ps_samples_s0()));
        if (!f.bb_post) f.seen_ui = true;
        return f.bb_post ? PASS_POST : PASS_UI;
    }
    if (bb_size && t.fmt == D3DFMT_R32F) {
        f.seen_depth = true;
        return f.fp ? PASS_FP : PASS_DEPTH;
    }
    if (bb_size && t.fmt == D3DFMT_A16B16G16R16F && t.ds) {
        if (f.seen_depth) return f.fp ? PASS_FP : PASS_FX;
        f.seen_main = true;
        return f.fp ? PASS_FP : PASS_MAIN;
    }
    if (f.fp) return PASS_FP;
    if (t.ds && !bb_aspect) return PASS_SHADOW;
    if (t.ds && (smaller || (bb_size && t.fmt == D3DFMT_A8R8G8B8 && !f.seen_main && !f.seen_depth))) return PASS_MASK;
    if (!t.ds && prims <= 2) return PASS_POST;
    if (bb_size && f.seen_depth) return PASS_FX;
    return PASS_OTHER;
}

static void passdbg_flush(void) {
    const PassRun &r = g_pass_run;
    if (r.cls >= 0 && r.draws)
        LOG("passdbg %d %s %ux%u fmt=%u ds=%d draws=%d prims=%u", platform_frame_count(), k_pass_names[r.cls], r.t.w,
            r.t.h, r.t.fmt, r.t.ds ? 1 : 0, r.draws, r.prims);
    g_pass_run = {-1, 0, 0, {}};
}

// LB_PASS_STATS=shadow,fx (class names; any of k_pass_names) says what the draws of those classes are, to count the
// work that grows with the scene (shadow casters, effects). Diagnostic only: every draw of those classes reads back
// state from the device. It turns the pass hooks on, with the same side effects as LB_PASSES=1 (first-person
// detection, which stereo builds use for the first-person draws). Two kinds of lines:
//   passvp <frame> <class> groups=<n> runs=<n> [<w>x<h>/<fmt> vp=<x>,<y>,<w>,<h> <draws>/<prims>]...
//     once per frame and class: each render target 0 and viewport the class drew into (in order of first use), and
//     runs, the number of runs of consecutive draws into one of them (1 when the class never moved)
//   passkind <first>-<last> <class> vs=<hash> ps=<hash> decl=<usages> stride=<n|up<n>> at=<0|1> blend=<0|src.dst>
//            tex0=<0|1> draws=<n> prims=<n> frames=<n>
//     the draws of frames <first> to <last> grouped by what they draw with, written at each frame of
//     LB_PASS_STATS_AT=F[,F...] (frames as in the "pass" line), or every 300 frames without it, then reset.
//     vs/ps hash the shader bytecode (stable across runs for the game's own shaders; for fp, ps is the bridge's
//     rewrite of LB_FP_DEPTH_SCALE, whose bytecode holds the near planes); decl lists the vertex declaration's
//     usages in order (P position, R pre-transformed position (POSITIONT), W blend weights, I blend indices,
//     N normal, S point size, T texcoord, G tangent, B binormal, C colour, F fog, E tessellation factor, D depth,
//     X sample; | where the stream changes), so skinned meshes (W, I) are told from static ones; stride is stream
//     0's, up<n> for the draws that pass their vertices directly (DrawPrimitiveUP, DrawIndexedPrimitiveUP); at is
//     alpha test, blend the blend factors when blending is on.
static uint32_t g_pass_stats_mask;
static std::vector<int> g_pass_stats_at;
static int g_pass_stats_from = -1;
struct PassVp { void *rt; uint32_t w, h, fmt; D3DVIEWPORT9 vp; int draws; uint32_t prims; };
struct PassStatFrame { std::vector<PassVp> vps; int runs = 0, last = -1; };
static PassStatFrame g_pass_stat_frame[PASS_COUNT];
struct PassKind { int draws = 0; uint64_t prims = 0; int frames = 0, last_frame = -1; };
static std::map<std::string, PassKind> g_pass_kinds[PASS_COUNT];

static uint32_t pass_stats_hash(const void *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 16777619u;
    return h;
}
// Shader hashes and declaration strings, cached by object. Each cached object is held (AddRef), so its address is
// not reused by a new shader or declaration while it keys the cache (the bridge releases and re-makes its own
// first-person shaders, and the game may do the same). Emptied at each new device and past 4096 objects. While it
// holds one, the game's last Release of that object returns 1, not 0, as with the first-person depth cache.
static std::unordered_map<IUnknown *, uint32_t> g_pass_stats_shaders;
static std::unordered_map<IUnknown *, std::string> g_pass_stats_decls;
static void pass_stats_forget(void) {
    for (auto &e : g_pass_stats_shaders) e.first->Release();
    for (auto &e : g_pass_stats_decls) e.first->Release();
    g_pass_stats_shaders.clear();
    g_pass_stats_decls.clear();
}
static void pass_stats_room(void) {
    if (g_pass_stats_shaders.size() + g_pass_stats_decls.size() >= 4096) pass_stats_forget();
}
template <class S> static uint32_t pass_stats_shader(S *s) {
    if (!s) return 0;
    auto it = g_pass_stats_shaders.find(s);
    if (it != g_pass_stats_shaders.end()) return it->second;
    UINT n = 0;
    uint32_t h = 1;
    if (SUCCEEDED(s->GetFunction(nullptr, &n)) && n) {
        std::vector<uint8_t> code(n);
        if (SUCCEEDED(s->GetFunction(code.data(), &n))) h = pass_stats_hash(code.data(), n);
    }
    pass_stats_room();
    s->AddRef();
    return g_pass_stats_shaders[s] = h;
}
static const char *pass_stats_decl(IDirect3DVertexDeclaration9 *d) {
    if (!d) return "-";
    auto it = g_pass_stats_decls.find(d);
    if (it != g_pass_stats_decls.end()) return it->second.c_str();
    D3DVERTEXELEMENT9 e[MAXD3DDECLLENGTH + 1];
    UINT n = MAXD3DDECLLENGTH + 1;
    std::string s;
    if (SUCCEEDED(d->GetDeclaration(e, &n))) {
        int stream = 0;
        for (UINT i = 0; i < n && e[i].Stream != 0xFF; i++) {
            static const char k[] = "PWINSTGBERCFDX";  // by D3DDECLUSAGE
            if (e[i].Stream != stream) s += '|';
            stream = e[i].Stream;
            s += e[i].Usage < sizeof k - 1 ? k[e[i].Usage] : '?';
        }
    }
    pass_stats_room();
    d->AddRef();
    return (g_pass_stats_decls[d] = s.empty() ? "?" : s).c_str();
}

static void pass_stats_draw(int k, uint32_t prims, int up_stride) {
    IDirect3DDevice9 *d = g_pass_device;
    if (!d) return;
    const PassTarget &t = g_pass_target;
    D3DVIEWPORT9 vp = {};
    d->GetViewport(&vp);
    PassStatFrame &f = g_pass_stat_frame[k];
    int g = -1;
    for (size_t i = 0; i < f.vps.size(); i++) {
        const PassVp &v = f.vps[i];
        if (v.rt == t.rt && v.vp.X == vp.X && v.vp.Y == vp.Y && v.vp.Width == vp.Width && v.vp.Height == vp.Height) {
            g = (int)i;
            break;
        }
    }
    if (g < 0) {
        f.vps.push_back({t.rt, t.w, t.h, t.fmt, vp, 0, 0});
        g = (int)f.vps.size() - 1;
    }
    if (g != f.last) f.runs++;
    f.last = g;
    f.vps[g].draws++;
    f.vps[g].prims += prims;

    IDirect3DVertexShader9 *vs = nullptr;
    IDirect3DPixelShader9 *ps = nullptr;
    IDirect3DVertexDeclaration9 *decl = nullptr;
    IDirect3DVertexBuffer9 *vb = nullptr;
    IDirect3DBaseTexture9 *tex = nullptr;
    UINT off = 0, stride = 0;
    DWORD at = 0, ab = 0, src = 0, dst = 0;
    d->GetVertexShader(&vs);
    d->GetPixelShader(&ps);
    d->GetVertexDeclaration(&decl);
    d->GetStreamSource(0, &vb, &off, &stride);
    d->GetTexture(0, &tex);
    d->GetRenderState(D3DRS_ALPHATESTENABLE, &at);
    d->GetRenderState(D3DRS_ALPHABLENDENABLE, &ab);
    if (ab) {
        d->GetRenderState(D3DRS_SRCBLEND, &src);
        d->GetRenderState(D3DRS_DESTBLEND, &dst);
    }
    char blend[24] = "0", strides[16], key[200];
    if (ab) snprintf(blend, sizeof blend, "%u.%u", (unsigned)src, (unsigned)dst);
    // a draw that passes its vertices directly doesn't use stream 0: its stride is its own argument
    if (up_stride >= 0) snprintf(strides, sizeof strides, "up%d", up_stride);
    else snprintf(strides, sizeof strides, "%u", vb ? stride : 0);
    // in this order: a cache emptied by a later lookup would leave the declaration string dangling
    const uint32_t vs_hash = pass_stats_shader(vs), ps_hash = pass_stats_shader(ps);
    const char *decl_str = pass_stats_decl(decl);
    snprintf(key, sizeof key, "vs=%08x ps=%08x decl=%s stride=%s at=%d blend=%s tex0=%d", vs_hash, ps_hash, decl_str,
             strides, at ? 1 : 0, blend, tex ? 1 : 0);
    if (vs) vs->Release();
    if (ps) ps->Release();
    if (decl) decl->Release();
    if (vb) vb->Release();
    if (tex) tex->Release();
    PassKind &p = g_pass_kinds[k][key];
    const int frame = platform_frame_count();
    p.draws++;
    p.prims += prims;
    if (p.last_frame != frame) { p.frames++; p.last_frame = frame; }
}

static void pass_stats_present(int frame) {
    if (g_pass_stats_from < 0) g_pass_stats_from = frame;
    for (int k = 0; k < PASS_COUNT; k++) {
        if (!(g_pass_stats_mask & (1u << k))) continue;
        PassStatFrame &f = g_pass_stat_frame[k];
        std::string line;
        char buf[128];
        for (const PassVp &v : f.vps) {
            snprintf(buf, sizeof buf, " %ux%u/%u vp=%u,%u,%u,%u %d/%u", v.w, v.h, v.fmt, (unsigned)v.vp.X,
                     (unsigned)v.vp.Y, (unsigned)v.vp.Width, (unsigned)v.vp.Height, v.draws, v.prims);
            line += buf;
        }
        LOG("passvp %d %s groups=%zu runs=%d%s", frame, k_pass_names[k], f.vps.size(), f.runs, line.c_str());
        f = PassStatFrame();
    }
    const bool dump = g_pass_stats_at.empty() ? frame % 300 == 0
                    : std::find(g_pass_stats_at.begin(), g_pass_stats_at.end(), frame) != g_pass_stats_at.end();
    if (!dump) return;
    for (int k = 0; k < PASS_COUNT; k++) {
        if (!(g_pass_stats_mask & (1u << k))) continue;
        std::vector<std::pair<std::string, PassKind>> rows(g_pass_kinds[k].begin(), g_pass_kinds[k].end());
        // stable: rows with equal primitives keep the map's order, so dumps compare line for line
        std::stable_sort(rows.begin(), rows.end(),
                         [](const auto &a, const auto &b) { return a.second.prims > b.second.prims; });
        for (const auto &r : rows)
            LOG("passkind %d-%d %s %s draws=%d prims=%llu frames=%d", g_pass_stats_from, frame, k_pass_names[k],
                r.first.c_str(), r.second.draws, (unsigned long long)r.second.prims, r.second.frames);
        g_pass_kinds[k].clear();
    }
    g_pass_stats_from = frame + 1;
}

// LB_PASSES_GPU=1 (with LB_PASSES) adds GPU milliseconds per class from Direct3D 9 timestamp queries, which DXVK
// turns into vkCmdWriteTimestamp (MoltenVK: Metal counter sample buffers). A timestamp ("mark") is issued at the
// first change of target or draw of a frame, at each change of render target 0 or depth-stencil, at each change of
// class between draws, and at Present; the time from one mark to the next goes to the class of the first draw after
// the first mark (a span with no draw goes to "other"). The queries are read without flushing a few frames later,
// and each frame gets one line once its last timestamp is in:
//   passgpu <frame> shadow=<ms> mask=.. main=.. depth=.. fp=.. fx=.. post=.. ui=.. other=.. total=<ms>
//           marks=<n> zero=<n>
// <frame> is the one of the frame's "pass" line (tools/bench/bench.py merges the two), total is the sum of the
// classes (first mark to last), marks the timestamps of the frame (past GPU_MARKS the last span takes the rest of
// the frame), zero counts spans that read exactly 0 (the GPU resolves timestamps at encoder boundaries: a class sharing an encoder with the next
// reads 0 and the next absorbs it). GPU idle inside a frame (waiting for the CPU to submit) is counted in the span
// it falls in; the Present blit after the last mark is not counted. LB_PASSES_GPU=2 also logs every span of one
// frame in every 300 ("passgpudbg <frame> <i> <class> <ms>") to see the granularity.
static int g_passes_gpu;
static IDirect3DDevice9 *g_pass_dev;  // the real device (CreateDevice), not AddRef'd
static double g_gpu_tick_ms;          // ms per timestamp tick
enum { GPU_MARKS = 384, GPU_RING = 8, GPU_UNRESOLVED = -1, GPU_END = -2 };
struct GpuFrame {
    IDirect3DQuery9 *q[GPU_MARKS];
    int8_t cls[GPU_MARKS];  // class of the span that starts at mark i
    int marks, frame;
    bool pending;           // issued, waiting to be read
};
static GpuFrame g_gpu_ring[GPU_RING];
static int g_gpu_cur, g_gpu_drops;  // ring slot being recorded, frames dropped unread

static void gpu_mark(int cls) {
    GpuFrame &g = g_gpu_ring[g_gpu_cur];
    if (g.pending) return;  // the ring is full of unread frames: this one goes unmeasured
    if (g.marks >= GPU_MARKS) return;
    IDirect3DQuery9 *&q = g.q[g.marks];
    if (!q) {
        const HRESULT hr = g_pass_dev->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &q);
        if (FAILED(hr) || !q) {  // no timestamps after all: stop, rather than try again at every draw
            LOG("LB_PASSES_GPU: CreateQuery(TIMESTAMP) failed (%08x); GPU time per class off", (uint32_t)hr);
            q = nullptr;
            g_passes_gpu = 0;
            return;
        }
    }
    q->Issue(D3DISSUE_END);
    g.cls[g.marks++] = (int8_t)cls;
}

// A draw of class k: the open span takes it, or a new span starts if it was another class.
static void gpu_draw(int k) {
    GpuFrame &g = g_gpu_ring[g_gpu_cur];
    if (!g.marks) { gpu_mark(k); return; }
    int8_t &last = g.cls[g.marks - 1];
    if (last == GPU_UNRESOLVED) last = (int8_t)k;
    else if (last != k) gpu_mark(k);
}

// The target changed: a new span whose class is that of its first draw (one mark for several changes in a row).
static void gpu_target(void) {
    GpuFrame &g = g_gpu_ring[g_gpu_cur];
    if (!g.marks || g.cls[g.marks - 1] != GPU_UNRESOLVED) gpu_mark(GPU_UNRESOLVED);
}

// Reads every frame whose timestamps are all in, oldest first; a frame still out when the ring comes round to it
// again is dropped.
static void gpu_collect(void) {
    for (int n = 1; n <= GPU_RING; n++) {
        GpuFrame &g = g_gpu_ring[(g_gpu_cur + n) % GPU_RING];  // oldest first
        if (!g.pending) continue;
        UINT64 last = 0;
        if (g.q[g.marks - 1]->GetData(&last, sizeof last, 0) != S_OK) return;  // later frames are not in either
        double ms[PASS_COUNT] = {}, total = 0;
        int zero = 0;
        UINT64 prev = 0;
        static int dbg_count;
        bool dbg = g_passes_gpu == 2 && dbg_count++ % 300 == 0;
        for (int i = 0; i < g.marks; i++) {
            UINT64 t = 0;
            if (g.q[i]->GetData(&t, sizeof t, 0) != S_OK) t = prev;
            if (i) {
                double d = t >= prev ? (double)(t - prev) * g_gpu_tick_ms : 0;
                int c = g.cls[i - 1] >= 0 ? g.cls[i - 1] : PASS_OTHER;
                ms[c] += d;
                total += d;
                zero += t == prev;
                if (dbg) LOG("passgpudbg %d %d %s %.4f", g.frame, i - 1, k_pass_names[c], d);
            }
            prev = t;
        }
        char line[512];
        int len = snprintf(line, sizeof line, "passgpu %d", g.frame);
        for (int i = 0; i < PASS_COUNT && len < (int)sizeof line; i++)
            len += snprintf(line + len, sizeof line - len, " %s=%.3f", k_pass_names[i], ms[i]);
        LOG("%s total=%.3f marks=%d zero=%d", line, total, g.marks, zero);
        g.pending = false;
        g.marks = 0;
    }
}

// At Present, before the real one: the frame's last mark, then the next slot.
static void gpu_present(int frame) {
    GpuFrame &g = g_gpu_ring[g_gpu_cur];
    if (g.marks && !g.pending) {
        if (g.marks >= GPU_MARKS) g.marks--;  // the end mark replaces the last span
        gpu_mark(GPU_END);
        g.frame = frame;
        g.pending = g.marks > 1;
        if (!g.pending) g.marks = 0;
    }
    gpu_collect();
    g_gpu_cur = (g_gpu_cur + 1) % GPU_RING;
    GpuFrame &next = g_gpu_ring[g_gpu_cur];
    if (next.pending) {  // still unread after GPU_RING frames: give up on it
        next.pending = false;
        next.marks = 0;
        if (g_gpu_drops++ < 10 || g_gpu_drops % 100 == 0) LOG("passgpu: frame %d dropped unread (%d so far)", next.frame, g_gpu_drops);
    }
}

static void gpu_init(IDirect3DDevice9 *d) {
    const char *e = getenv("LB_PASSES_GPU");
    g_passes_gpu = e ? atoi(e) : 0;
    if (!g_passes_gpu) return;
    g_pass_dev = d;
    IDirect3DQuery9 *fq = nullptr;
    UINT64 freq = 0;
    if (SUCCEEDED(d->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &fq))) {
        fq->Issue(D3DISSUE_END);
        for (int i = 0; i < 100 && fq->GetData(&freq, sizeof freq, D3DGETDATA_FLUSH) == S_FALSE; i++) usleep(1000);
        fq->Release();
    }
    if (!freq) {
        LOG("LB_PASSES_GPU: no timestamp frequency; GPU time per class off");
        g_passes_gpu = 0;
        return;
    }
    g_gpu_tick_ms = 1000.0 / (double)freq;
    LOG("LB_PASSES_GPU=%d: GPU ms per pass class from timestamp queries (%llu ticks per second)", g_passes_gpu,
        (unsigned long long)freq);
}

// The first draw of a run placed as the interface by stereo_ui_overlay: one line per distinct near plane, so a camera
// the rule catches is never silent.
static void overlay_log(void) {
    static std::vector<float> logged;
    const PassFrame &f = g_pass_frame;
    for (float n : logged)
        if (fabsf(n - f.overlay_near) <= 1e-3f * n) return;
    if (logged.size() >= 16) return;
    logged.push_back(f.overlay_near);
    LOG("overlay projection near %g (world %g, first person %g): its interface draws are placed as the HUD",
        f.overlay_near, f.overlay_world, g_fp_near);
}

/* LB_SKIP_RT=WxH[,WxH...] (diagnostic): skip every draw into a render target of one of those sizes (never the back
 * buffer), to see in a screenshot what those targets give the picture. LB_SKIP_RT_FRAME=F skips them on frame F only
 * (numbered as in LB_SHOT and LB_SKIP_DRAWS: the number the frame's Present will have, so LB_SHOT=F shows it; the pass
 * lines call that frame F-1), LB_SKIP_RT_FMT=n only in targets of D3DFORMAT n. The picture is wrong by design.
 * Off by default, and then it costs one branch per draw. Set, it turns the pass hooks on (they know the target bound)
 * and logs "LB_SKIP_RT: skipping draws into <n> target sizes". */
static std::vector<std::pair<uint32_t, uint32_t>> g_skip_rt_sizes;
static int g_skip_rt_frame = -1, g_skip_rt_fmt = -1;
static void skip_rt_init(void) {
    for (const char *e = getenv("LB_SKIP_RT"); e && *e;) {
        unsigned w = 0, h = 0;
        if (sscanf(e, "%ux%u", &w, &h) == 2) g_skip_rt_sizes.push_back({w, h});
        e = strchr(e, ',');
        if (e) e++;
    }
    g_skip_rt_on = !g_skip_rt_sizes.empty();
    if (const char *e = getenv("LB_SKIP_RT_FRAME")) g_skip_rt_frame = atoi(e);
    if (const char *e = getenv("LB_SKIP_RT_FMT")) g_skip_rt_fmt = atoi(e);
    if (g_skip_rt_on) LOG("LB_SKIP_RT: skipping draws into %zu target sizes", g_skip_rt_sizes.size());
}
// At each draw while LB_SKIP_RT is set: whether d3d_skip_draw skips it.
static void skip_rt_draw(void) {
    const PassTarget &t = g_pass_target;
    g_skip_rt_now = false;
    for (const auto &sz : g_skip_rt_sizes) g_skip_rt_now |= !t.bb && t.w == sz.first && t.h == sz.second;
    if (g_skip_rt_frame >= 0 && g_frame + 1 != g_skip_rt_frame) g_skip_rt_now = false;  // as skip_ranges_hit
    if (g_skip_rt_fmt >= 0 && (int)t.fmt != g_skip_rt_fmt) g_skip_rt_now = false;
}

void d3d_passes_draw(uint32_t prims, int up_stride) {
    {
        const PassTarget &t = g_pass_target;
        if (!t.bb && (uint64_t)t.w * t.h > (uint64_t)g_pass_biggest_now.w * g_pass_biggest_now.h) g_pass_biggest_now = t;
    }
    int k = pass_class(prims);
    g_last_class = k;
    if (k == PASS_UI && hud_layer_on()) hud_layer_draw(g_pass_device);
    else if (g_hud_blend_on) hud_blend_restore(g_pass_device);
    if (!hud_layer_on() && (g_ui_k[0][0] != 0 || g_ui_k[1][0] != 0 || g_ui_k[0][1] != 0 || g_ui_k[1][1] != 0) && (k == PASS_UI) != g_ui_shift_on) {
        g_ui_shift_on = k == PASS_UI;
        const float on0[4] = {g_ui_shift_on ? g_ui_k[0][0] : 0.0f, g_ui_shift_on ? g_ui_k[0][1] : 0.0f, 0, 0},
                    on1[4] = {g_ui_shift_on ? g_ui_k[1][0] : 0.0f, g_ui_shift_on ? g_ui_k[1][1] : 0.0f, 0, 0};
        dxvk_stereo_set_view_ui_offsets(on0, on1);
    }
    const bool overlay = g_ui_shift_on && k == PASS_UI && g_pass_frame.overlay_proj;
    if (overlay && !g_ui_overlay_on) overlay_log();
    if (overlay != g_ui_overlay_on) stereo_ui_overlay(overlay);
    if (overlay) g_pass_frame.overlay_draws++;
    if (k == PASS_MAIN && g_depth_copy == 1 && !g_main_ds && g_pass_device) g_pass_device->GetDepthStencilSurface(&g_main_ds);
    if (k == PASS_MAIN && g_skip_scene_depth == 1 && !g_resz_main_ds) scene_depth_main_draw();
    if (k == PASS_MASK) stereo_mask_seen();
    if (prims <= 2) stereo_post_draw();
    g_last_prims = prims;
    if (g_reads_from >= 0 && !g_bisect) stereo_reads_draw(k, prims);  // else from d3d_skip_draw, if not skipped
    if (g_skip_rt_on) skip_rt_draw();
    // The first draws through the eyes' matrices: the mask (world or first-person draws into it), or the main pass.
    if (k == PASS_MASK || k == PASS_MAIN || k == PASS_FP) stereo_late_eyes();
    if (g_passes_gpu) gpu_draw(k);
    if (g_pass_stats_mask & (1u << k)) pass_stats_draw(k, prims, up_stride);
    PassFrame &f = g_pass_frame;
    f.cls[k].draws++;
    f.cls[k].prims += prims;
    if (f.fp) {
        if (!f.fp_runs) f.fp_first = g_d3d_draws - 1;  // g_d3d_draws already counts this draw
        if (!f.fp_last_draw) f.fp_runs++;
        f.fp_last = g_d3d_draws - 1;
        f.fp_kind_draws[fp_kind()]++;
    }
    f.fp_last_draw = f.fp;
    if (!g_passdbg) return;
    PassRun &r = g_pass_run;
    if (k != r.cls || g_pass_target.rt != r.t.rt || g_pass_target.ds != r.t.ds) {
        passdbg_flush();
        r.cls = k;
        r.t = g_pass_target;
    }
    r.draws++;
    r.prims += prims;
}

void d3d_passes_target(IDirect3DDevice9 *d) {
    g_pass_device = d;
    IDirect3DSurface9 *rt = nullptr, *ds = nullptr, *bb = nullptr;
    D3DSURFACE_DESC desc = {};
    d->GetRenderTarget(0, &rt);
    d->GetDepthStencilSurface(&ds);
    d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    IDirect3DSurface9 *seen = rt && rt == g_hud_rt && bb ? bb : rt;  // LB_HUD_LAYER: its target is the back buffer
    if (seen) seen->GetDesc(&desc);
    if ((void *)seen != g_pass_target.rt) g_pass_frame.rt_changes++;
    // Each time the back buffer is bound again its first quad is the final image (post), not the interface: the
    // game also draws a quad into the back buffer earlier in the frame, as a scratch target (Riverwood, frame 2700
    // traced with LB_PASSES=2: a 1-draw run long before the final image and the HUD).
    if ((void *)seen != g_pass_target.rt && seen && seen == bb) g_pass_frame.seen_bb = false;
    if (g_passes_gpu && ((void *)seen != g_pass_target.rt || (ds != nullptr) != g_pass_target.ds)) gpu_target();
    g_pass_target = {seen, desc.Width, desc.Height, (uint32_t)desc.Format, ds != nullptr, seen && seen == bb};
    const PassTarget &t = g_pass_target;
    // the late first-person pass goes on into other back-buffer-sized targets, and ends at any other
    if (g_pass_frame.fp_late && (!seen || t.bb || t.w != g_bb_w || t.h != g_bb_h)) g_pass_frame.fp_late = false;
    fp_update();
    if (rt) rt->Release();
    if (ds) ds->Release();
    if (bb) bb->Release();
}

// After a successful Reset: the device is back to the back buffer and an identity projection, so no first-person pass
// is in progress whatever the frame did before it.
static void d3d_passes_reset(IDirect3DDevice9 *d) {
    g_pass_frame.fp_late = g_pass_frame.fp_proj = g_pass_frame.overlay_proj = false;
    d3d_passes_target(d);
}

// A Clear of depth without colour into a back-buffer-sized target, once the main pass has drawn: the late
// first-person pass may start (d3d_first_person). Its projection confirms it (d3d_passes_projection).
void d3d_passes_clear(uint32_t flags) {
    if (!(flags & D3DCLEAR_ZBUFFER) || (flags & D3DCLEAR_TARGET)) return;
    const PassTarget &t = g_pass_target;
    PassFrame &f = g_pass_frame;
    if (!t.rt || t.bb || !g_bb_w || t.w != g_bb_w || t.h != g_bb_h || !f.seen_main || f.fp_late) return;
    f.fp_late = true;
    f.fp_late_confirmed = false;
    fp_update();
}

// The world camera's near plane (NiCamera W, see game_camera_read below), or 0.
static float world_near(void) {
    uint32_t root = M32(0x1B2E8BC), w = root >= 0x10000 ? M32(root + 0xB8) : 0;
    float v = 0;
    if (w >= 0x10000) memcpy(&v, MEM + w + 0xF8, 4);
    return v;
}

// SetTransform(D3DTS_PROJECTION), m the guest's row-major matrix (row vectors): perspective has _34 = 1, and its near
// plane is -_43 / _33. In the late pass the first projection confirms the pass (a near plane other than the world's)
// and teaches the first-person near plane; a later one with another near plane ends it. Outside it, the projection
// is a first-person one when its near plane is the one learnt.
void d3d_passes_projection(const float *m) {
    PassFrame &f = g_pass_frame;
    const float near_plane = m[11] == 1.0f && m[10] != 0.0f ? -m[14] / m[10] : 0.0f;  // 0: not perspective
    const float world = world_near();
    auto same = [](float a, float b) { return a > 0 && b > 0 && fabsf(a - b) <= 1e-3f * b; };
    if (f.fp_late && !f.fp_late_confirmed) {
        if (near_plane <= 0 || same(near_plane, world)) {
            f.fp_late = false;  // not the first-person camera (the loading screen's model has the world's)
        } else {
            f.fp_late_confirmed = true;
            if (!same(near_plane, g_fp_near)) {
                LOG("first-person near plane %g (world %g)", near_plane, world);
                g_fp_near = near_plane;
            }
        }
    } else if (f.fp_late && !same(near_plane, g_fp_near)) {
        f.fp_late = false;
    }
    f.fp_proj = same(near_plane, g_fp_near) && !same(near_plane, world);
    // The screen blood's camera, traced: near plane 1 (the world's is 15, the first person's 5). Any other camera of
    // the game's own keeps going through the eyes' matrices.
    f.overlay_proj = world > 0 && same(near_plane, 1.0f) && !same(near_plane, world) && !same(near_plane, g_fp_near);
    f.overlay_near = near_plane;
    f.overlay_world = world;
    fp_update();
}

#if defined(__APPLE__)
/* 1 when the device renders single-pass stereo: LB_STEREO_MULTIVIEW=1 and a Vulkan device with multiview and
 * layered rendering. Otherwise DXVK renders mono (dxvk_stereo.h). */
extern "C" int dxvk_stereo_multiview_enabled(void *device);
#endif

/* LB_HIDDEN_DRAWS (diagnostic, off by default): how many of a frame's draws write no pixels at all, per pass class,
 * and, with 2, how many of those were on screen and hidden by depth or stencil (occlusion culling could have skipped
 * the ones hidden by depth; it cannot predict stencil masking, so the hidwin line splits the two by stencil state).
 *   1  Each draw the game makes goes inside its own D3DQUERYTYPE_OCCLUSION query (Issue BEGIN just before the real
 *      draw, END just after): the samples that passed the depth, stencil and alpha tests.
 *   2  Also, just before that, each draw with the depth test or the stencil test on is drawn once more inside a
 *      second query with the depth test, depth writes, stencil and colour writes off (states put back after): its
 *      coverage, the samples it has on screen after clipping, culling and alpha test. That probe changes no pixel,
 *      depth or stencil value. A draw with no samples is then "off" (no coverage: outside the view, back-facing,
 *      alpha-tested away) or hidden by depth or stencil (coverage, but every sample failed the depth or stencil
 *      test). Doubles the GPU's draws.
 * The queries are read without flushing a few frames later, and each frame gets one line once its last query is in:
 *   hid <frame> <class>=<zero>/<measured>/<tiny>/<off> ... unm=<n> lost=<n>
 * for each class that drew: draws with 0 samples / draws measured / draws with 1-63 samples (about 8x8 pixels or
 * less) / draws with 0 samples and no coverage (mode 2; a draw with both the depth and stencil tests off counts as
 * off when it has 0 samples; in mode 1 off is only those). unm counts draws not measured (made while one of the
 * game's own occlusion queries was open, since two active occlusion queries are invalid in Vulkan; or past HID_MAX
 * draws); lost counts queries that gave no result. Every 300 read frames a "hidwin" line per class adds the depth
 * and stencil state of the draws, from GetRenderState at the draw:
 *   hidwin <first>-<last> <class> draws=<n> zero=<n> off=<n> tiny=<n> hidden=<n> hidden_st=<n> hidden_nost=<n>
 *          zoff=<n> zoff_zero=<n> zwoff=<n> nocolor=<n> stencil=<n> stencil_zero=<n> atest=<n> atest_zero=<n>
 *          zfunc=<count per D3DCMPFUNC 0-8>
 * hidden: zero samples but not off (zero - off): in mode 2 hidden by depth or stencil, in mode 1 only that a depth or
 * stencil test was on (on screen or not); hidden_st / hidden_nost: those with the
 * stencil test on / off (hidden_nost is hidden by depth alone). zoff: depth test off; zwoff: depth writes off;
 * nocolor: render target 0's COLORWRITEENABLE is 0 (depth only, unless the draw writes RT1-3, whose masks are not
 * looked at); stencil: stencil test on; zfunc: draws with the depth test on only. Hidden by depth means hidden by the
 * depth written before the draw: the measure depends on the order the game draws in.
 * Stereo: a query covers both eyes, so 0 means 0 samples in both eyes in either mode. The tiny bucket does not: with
 * multiview the DXVK fork reads both view slots and returns their average rounded up (1-63 is per eye), with
 * LB_STEREO_DUP both copies of the draw land in one query and are summed (1-63 is both eyes together). Compare tiny
 * counts only between runs in the same stereo mode.
 * Needs the pass classes, so it turns the pass hooks on (like LB_FP=1, without the per-frame "pass" lines unless
 * LB_PASSES is set too). Off, it costs a test of g_hidden_draws at each hook: three per draw (probe, begin, end),
 * one per IDirect3DQuery9::Issue and one per Present.
 * One device: the switch is read and the device kept on the first CreateDevice only (passes_init), as gpu_init does;
 * Skyrim makes one. The queries (up to HID_RING x HID_MAX x 2) are created as needed and never released, and nothing
 * tears them down if the device goes away. Fine for a diagnostic run, not for a second device. */
int g_hidden_draws;
static IDirect3DDevice9 *g_hid_dev;  // the real device (CreateDevice), not AddRef'd; see "One device" above
enum { HID_MAX = 6144, HID_RING = 8, HID_WINDOW = 300, HID_TINY = 64 };
// HidFrame::z bits
enum { HZ_DEPTH = 1, HZ_ZWRITE = 2, HZ_ATEST = 4, HZ_NOCOLOR = 8, HZ_ZFUNC_SHIFT = 4, HZ_STENCIL = 0x100 };
struct HidFrame {
    IDirect3DQuery9 *q[HID_MAX];   // samples of the draw
    IDirect3DQuery9 *qc[HID_MAX];  // its coverage (mode 2)
    int8_t cls[HID_MAX];
    // bit 0 depth test on, 1 depth write on, 2 alpha test on, 3 no colour writes to RT0, 4-7 D3DZFUNC, 8 stencil on
    uint16_t z[HID_MAX];
    bool probed[HID_MAX];
    int n, frame, unmeasured;
    bool pending;
};
static HidFrame *g_hid_ring;   // HID_RING frames, allocated when the switch is on
static int g_hid_cur, g_hid_drops, g_hid_presents, g_hid_guest_drops;
static IDirect3DQuery9 *g_hid_open;            // the query around the draw being made
static bool g_hid_probed;                      // the draw being made had a coverage probe
// The game's occlusion queries begun and not yet ended, with the Present count at their BEGIN. One left open longer
// than HID_RING Presents (released while begun, or never ended) is dropped at Present with a log line, so it does not
// make every later draw unmeasured (if the game really does keep one open that long, later draws inside it are
// wrapped again, two active occlusion queries; the log line marks where). Keyed by pointer, so a released query's
// address reused by a new one is the same entry (harmless: its next BEGIN/END updates it).
struct HidGuest { IDirect3DQuery9 *q; int since; };
static std::vector<HidGuest> g_hid_guest;
struct HidClass {
    long draws, zero, off, tiny, hidden, hidden_st, zoff, zoff_zero, zwoff, nocolor, stencil, stencil_zero, atest,
        atest_zero, zfunc[9];
};
static HidClass g_hid_win[PASS_COUNT];
static int g_hid_win_frames, g_hid_win_first;
// states the coverage probe turns off, and what it sets them to
static const D3DRENDERSTATETYPE k_hid_states[] = {D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_STENCILENABLE,
    D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1, D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3};
static DWORD g_hid_saved[sizeof k_hid_states / sizeof k_hid_states[0]];

static void hidden_init(IDirect3DDevice9 *d) {
    const char *e = getenv("LB_HIDDEN_DRAWS");
    g_hidden_draws = e ? atoi(e) : 0;
    if (g_hidden_draws != 1 && g_hidden_draws != 2) { g_hidden_draws = 0; return; }
    g_hid_dev = d;
    g_hid_ring = (HidFrame *)calloc(HID_RING, sizeof(HidFrame));
    if (!g_hid_ring) { g_hidden_draws = 0; return; }
    LOG("LB_HIDDEN_DRAWS=%d: each draw in an occlusion query%s; \"hid\" lines give draws with no samples per pass class",
        g_hidden_draws, g_hidden_draws == 2 ? ", with a coverage probe" : "");
}

static bool hidden_measurable(const HidFrame &h) {
    return h.n < HID_MAX && g_hid_guest.empty() && g_last_class >= 0;
}

static IDirect3DQuery9 *hidden_query(IDirect3DQuery9 *&q) {
    if (!q && (FAILED(g_hid_dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &q)) || !q)) {
        LOG("LB_HIDDEN_DRAWS: CreateQuery(OCCLUSION) failed; off");
        q = nullptr;
        g_hidden_draws = 0;
    }
    return q;
}

// Mode 2, before the draw: if it is to be measured and has the depth or stencil test on, start its coverage probe
// (the caller then makes the same draw once more and calls d3d_hidden_probe_done).
bool d3d_hidden_probe(void) {
    g_hid_probed = false;
    if (g_hidden_draws != 2) return false;
    HidFrame &h = g_hid_ring[g_hid_cur];
    if (!hidden_measurable(h)) return false;
    DWORD zen = 0, sten = 0;
    g_hid_dev->GetRenderState(D3DRS_ZENABLE, &zen);
    g_hid_dev->GetRenderState(D3DRS_STENCILENABLE, &sten);
    if (!zen && !sten) return false;
    IDirect3DQuery9 *q = hidden_query(h.qc[h.n]);
    if (!q) return false;
    for (size_t i = 0; i < sizeof k_hid_states / sizeof k_hid_states[0]; i++) {
        g_hid_dev->GetRenderState(k_hid_states[i], &g_hid_saved[i]);
        g_hid_dev->SetRenderState(k_hid_states[i], 0);
    }
    q->Issue(D3DISSUE_BEGIN);
    return true;
}

void d3d_hidden_probe_done(void) {
    HidFrame &h = g_hid_ring[g_hid_cur];
    h.qc[h.n]->Issue(D3DISSUE_END);
    for (size_t i = 0; i < sizeof k_hid_states / sizeof k_hid_states[0]; i++)
        g_hid_dev->SetRenderState(k_hid_states[i], g_hid_saved[i]);
    g_hid_probed = true;
}

void d3d_hidden_begin(void) {
    HidFrame &h = g_hid_ring[g_hid_cur];
    g_hid_open = nullptr;
    if (!hidden_measurable(h)) { h.unmeasured++; return; }
    IDirect3DQuery9 *q = hidden_query(h.q[h.n]);
    if (!q) return;
    DWORD zen = 0, zw = 0, zf = 0, at = 0, cw = 0, sten = 0;
    g_hid_dev->GetRenderState(D3DRS_ZENABLE, &zen);
    g_hid_dev->GetRenderState(D3DRS_ZWRITEENABLE, &zw);
    g_hid_dev->GetRenderState(D3DRS_ZFUNC, &zf);
    g_hid_dev->GetRenderState(D3DRS_ALPHATESTENABLE, &at);
    g_hid_dev->GetRenderState(D3DRS_COLORWRITEENABLE, &cw);  // RT0 only
    g_hid_dev->GetRenderState(D3DRS_STENCILENABLE, &sten);
    h.cls[h.n] = (int8_t)g_last_class;
    h.z[h.n] = (uint16_t)((zen ? HZ_DEPTH : 0) | (zw ? HZ_ZWRITE : 0) | (at ? HZ_ATEST : 0) | ((cw & 0xF) ? 0 : HZ_NOCOLOR)
                          | ((zf & 0xF) << HZ_ZFUNC_SHIFT) | (sten ? HZ_STENCIL : 0));
    h.probed[h.n] = g_hid_probed;
    g_hid_probed = false;
    q->Issue(D3DISSUE_BEGIN);
    g_hid_open = q;
}

void d3d_hidden_end(void) {
    if (!g_hid_open) return;
    g_hid_open->Issue(D3DISSUE_END);
    g_hid_open = nullptr;
    g_hid_ring[g_hid_cur].n++;
}

void d3d_hidden_guest_issue(IDirect3DQuery9 *q, uint32_t flags) {
    if (q->GetType() != D3DQUERYTYPE_OCCLUSION) return;
    auto it = std::find_if(g_hid_guest.begin(), g_hid_guest.end(), [q](const HidGuest &g) { return g.q == q; });
    if (flags & D3DISSUE_BEGIN) {
        if (it == g_hid_guest.end()) g_hid_guest.push_back({q, g_hid_presents});
        else it->since = g_hid_presents;  // BEGIN again restarts the query
    } else if (it != g_hid_guest.end()) {
        g_hid_guest.erase(it);
    }
}

// At Present: forget the game's occlusion queries left begun for more than HID_RING frames (a query that spans a
// Present or two is legal, so not every Present).
static void hidden_guest_present(void) {
    g_hid_presents++;
    for (auto it = g_hid_guest.begin(); it != g_hid_guest.end();) {
        if (g_hid_presents - it->since <= HID_RING) { ++it; continue; }
        if (g_hid_guest_drops++ < 10 || g_hid_guest_drops % 100 == 0)
            LOG("hid: game occlusion query %p begun %d frames ago and not ended; no longer tracked (%d so far)",
                (void *)it->q, g_hid_presents - it->since, g_hid_guest_drops);
        it = g_hid_guest.erase(it);
    }
}

static void hidden_window_log(int last) {
    for (int k = 0; k < PASS_COUNT; k++) {
        const HidClass &w = g_hid_win[k];
        if (!w.draws) continue;
        char zf[128];
        int n = 0;
        for (int i = 0; i < 9 && n < (int)sizeof zf; i++) n += snprintf(zf + n, sizeof zf - n, "%s%ld", i ? "," : "", w.zfunc[i]);
        LOG("hidwin %d-%d %s draws=%ld zero=%ld off=%ld tiny=%ld hidden=%ld hidden_st=%ld hidden_nost=%ld zoff=%ld "
            "zoff_zero=%ld zwoff=%ld nocolor=%ld stencil=%ld stencil_zero=%ld atest=%ld atest_zero=%ld zfunc=%s",
            g_hid_win_first, last, k_pass_names[k], w.draws, w.zero, w.off, w.tiny, w.hidden, w.hidden_st,
            w.hidden - w.hidden_st, w.zoff, w.zoff_zero, w.zwoff, w.nocolor, w.stencil, w.stencil_zero, w.atest,
            w.atest_zero, zf);
    }
    memset(g_hid_win, 0, sizeof g_hid_win);
    g_hid_win_frames = 0;
}

// Reads every frame whose queries are all in, oldest first (the GPU finishes them in order).
static void hidden_collect(void) {
    for (int i = 1; i <= HID_RING; i++) {
        HidFrame &h = g_hid_ring[(g_hid_cur + i) % HID_RING];
        if (!h.pending) continue;
        DWORD v = 0;
        if (h.q[h.n - 1]->GetData(&v, sizeof v, 0) != S_OK) return;  // later frames are not in either
        int zero[PASS_COUNT] = {}, meas[PASS_COUNT] = {}, tiny[PASS_COUNT] = {}, off[PASS_COUNT] = {}, lost = 0;
        if (!g_hid_win_frames) g_hid_win_first = h.frame;
        for (int j = 0; j < h.n; j++) {
            DWORD s = 0, cov = 1;
            if (h.q[j]->GetData(&s, sizeof s, 0) != S_OK) { lost++; continue; }
            if (h.probed[j] && h.qc[j]->GetData(&cov, sizeof cov, 0) != S_OK) { lost++; continue; }
            const int k = h.cls[j];
            const unsigned z = h.z[j];
            // no samples on screen at all (unprobed: no depth or stencil test that could have rejected them)
            const bool none = s == 0 && (h.probed[j] ? cov == 0 : !(z & (HZ_DEPTH | HZ_STENCIL)));
            const unsigned zfunc = (z >> HZ_ZFUNC_SHIFT) & 0xF;
            HidClass &w = g_hid_win[k];
            meas[k]++; w.draws++;
            if (s == 0) { zero[k]++; w.zero++; }
            else if (s < HID_TINY) { tiny[k]++; w.tiny++; }
            if (none) { off[k]++; w.off++; }
            else if (s == 0) { w.hidden++; w.hidden_st += (z & HZ_STENCIL) != 0; }  // hidden by depth or stencil
            if (!(z & HZ_DEPTH)) { w.zoff++; w.zoff_zero += s == 0; }
            if (!(z & HZ_ZWRITE)) w.zwoff++;
            if (z & HZ_STENCIL) { w.stencil++; w.stencil_zero += s == 0; }
            if (z & HZ_ATEST) { w.atest++; w.atest_zero += s == 0; }
            if (z & HZ_NOCOLOR) w.nocolor++;
            if ((z & HZ_DEPTH) && zfunc <= 8) w.zfunc[zfunc]++;
        }
        char line[512];
        int n = snprintf(line, sizeof line, "hid %d", h.frame);
        for (int k = 0; k < PASS_COUNT && n < (int)sizeof line; k++)
            if (meas[k]) n += snprintf(line + n, sizeof line - n, " %s=%d/%d/%d/%d", k_pass_names[k], zero[k], meas[k], tiny[k], off[k]);
        LOG("%s unm=%d lost=%d", line, h.unmeasured, lost);
        h.pending = false;
        h.n = h.unmeasured = 0;
        if (++g_hid_win_frames >= HID_WINDOW) hidden_window_log(h.frame);
    }
}

// At Present, before the real one: this frame's queries are issued; read what is in, then the next slot.
static void hidden_present(int frame) {
    if (!g_hidden_draws || !g_hid_ring) return;
    HidFrame &h = g_hid_ring[g_hid_cur];  // never pending: the slot was cleared when the ring moved on to it
    h.frame = frame;
    h.pending = h.n > 0;
    if (!h.pending) h.unmeasured = 0;
    hidden_guest_present();
    hidden_collect();
    g_hid_cur = (g_hid_cur + 1) % HID_RING;
    HidFrame &next = g_hid_ring[g_hid_cur];
    if (next.pending) {  // still unread after HID_RING frames: give up on it
        next.pending = false;
        next.n = next.unmeasured = 0;
        if (g_hid_drops++ < 10 || g_hid_drops % 100 == 0) LOG("hid: frame %d dropped unread (%d so far)", next.frame, g_hid_drops);
    }
}

// After CreateDevice: reads the switches once and learns the targets the device starts with.
static void flame_init(void);
static void passes_init(IDirect3DDevice9 *d) {
    static bool read;
    if (!read) {
        read = true;
        flame_init();
        const char *e = getenv("LB_PASSES"), *fp = getenv("LB_FP"), *eye = getenv("LB_STEREO_EYE_UNITS");
        g_passes_log = e ? atoi(e) : 0;
        // On by default with single-pass stereo (where the pass would be drawn twice); LB_DEPTH_COPY=0/1 decides.
        // Off by default when DXVK falls back to mono, as in any mono run.
        const char *dc = getenv("LB_DEPTH_COPY"), *mv = getenv("LB_STEREO_MULTIVIEW");
        bool multiview = mv && !strcmp(mv, "1");
#if defined(__APPLE__)
        if (multiview) multiview = dxvk_stereo_multiview_enabled(d) != 0;
#endif
        g_depth_copy = dc ? (atoi(dc) ? 1 : 0) : (multiview ? 1 : 0);
        // LB_SKIP_SCENE_DEPTH removes the pass LB_DEPTH_COPY replaces. Left on, its copy and skip could fire on a stray
        // R32F draw late in the frame and put the late pass's first-person-only depth over the world's copy.
        if (g_depth_copy && skip_scene_depth()) {
            g_depth_copy = 0;
            LOG("LB_DEPTH_COPY: off, LB_SKIP_SCENE_DEPTH=1 removes the pass it copies");
        }
        if (g_depth_copy) LOG("LB_DEPTH_COPY: the R32F depth pass is a copy of the main pass's depth");
        if (const char *sc = getenv("LB_SKIP_CLASS")) {  // timing experiments: the picture is wrong by design
            for (int c = 0; c < PASS_COUNT; c++)
                if (strstr(sc, k_pass_names[c]) || (c == PASS_MASK && strstr(sc, "refl"))) g_skip_class_mask |= 1u << c;
            LOG("LB_SKIP_CLASS=%s: skipping pass classes mask %x", sc, g_skip_class_mask);
        }
        skip_rt_init();
        stereo_reads_init();
        // LB_SKIP_SCENE_DEPTH needs the classes too: the main pass's depth-stencil, and depth draws that should be gone.
        const bool fp_wanted = (fp && atoi(fp)) || getenv("LB_FP_SKIP") || (eye && atof(eye) != 0) || g_fp_flame
                            || g_skip_class_mask || g_depth_copy == 1 || hud_layer_on() || skip_scene_depth();
        if (const char *ps = getenv("LB_PASS_STATS")) {  // diagnostics: what the draws of these classes are
            for (int c = 0; c < PASS_COUNT; c++)
                if (strstr(ps, k_pass_names[c])) g_pass_stats_mask |= 1u << c;
            for (const char *at = getenv("LB_PASS_STATS_AT"); at && *at;) {
                g_pass_stats_at.push_back(atoi(at));
                at = strchr(at, ',');
                if (at) at++;
            }
            LOG("LB_PASS_STATS=%s: classes mask %x, kinds written at %zu frames%s", ps, g_pass_stats_mask,
                g_pass_stats_at.size(), g_pass_stats_at.empty() ? " (every 300)" : "");
        }
        hidden_init(d);  // LB_HIDDEN_DRAWS needs each draw's class
        g_d3d_passes = g_passes_log || fp_wanted || g_pass_stats_mask || g_hidden_draws || g_skip_rt_on
                       || g_reads_from >= 0;  // LB_SKIP_RT and LB_STEREO_READS need the hooks too
        // without an LB_D3DTRACE range, LB_PASSES=2 looks at the first frame
        g_passdbg = g_passes_log == 2 && !getenv("LB_D3DTRACE");
        if (g_passes_log) LOG("LB_PASSES=%d: draws per pass class logged at each Present", g_passes_log);
        else if (fp_wanted)
            LOG("pass classification on (LB_FP, LB_FP_SKIP, LB_STEREO_EYE_UNITS, LB_FP_FLAME_DEPTH, LB_SKIP_CLASS, "
                "LB_DEPTH_COPY, LB_HUD_LAYER or LB_SKIP_SCENE_DEPTH)");
        if (g_d3d_passes) gpu_init(d);
    }
    if (g_pass_stats_mask) pass_stats_forget();  // a new device: let go of the old one's shaders and declarations
    ps_s0_forget();  // a new device: its shaders are new objects
    if (!g_d3d_passes) return;
    d3d_passes_target(d);
    g_pass_frame.rt_changes = 0;
}

// At Present: the frame's line, then a new frame. LB_PASSES=2 follows the LB_D3DTRACE frames (g_d3d_trace is
// already set for the next one).
// LB_DEPTH_COPY at a depth-pass draw: copy once per frame, then skip. False (draw it) if the copy can't be made.
static bool depth_copy_draw(void) {
    if (g_last_class != PASS_DEPTH) return false;
    if (g_depth_copied) return true;
    IDirect3DSurface9 *rt = nullptr;
    if (!g_pass_device || !g_main_ds || FAILED(g_pass_device->GetRenderTarget(0, &rt)) || !rt) return false;
    const long hr = dxvk_copy_depth_to_float(g_pass_device, g_main_ds, rt);
    rt->Release();
    static int logged;
    if (hr != 0 && logged++ < 3) LOG("LB_DEPTH_COPY: copy failed (hr %08lx); the pass is drawn", (unsigned long)hr);
    if (hr != 0) return false;
    g_depth_copied = true;
    return true;
}

/* LB_SKIP_SCENE_DEPTH=1: no second scene pass for depth, in the game itself rather than at the bridge.
 *
 * TESV 1.9.32 has three ways to give its effects the scene's depth as a texture, chosen once at renderer init
 * (0xC6DBF0) and run per frame by 0xC95070, called from the batch renderer 0xC95280 after the main pass:
 *   NVAPI   (byte 0x1BA75FD) NVIDIA only: NvAPI copies the depth buffer. Our runtime has no nvapi.dll.
 *   RESZ    (byte 0x1BA75FF) AMD and Intel only, when CheckDeviceFormat accepts the 'RESZ' FOURCC: the game creates
 *           an INTZ depth texture (0xC73810), binds it to sampler 0, draws one point with colour and depth writes
 *           off, sets D3DRS_POINTSIZE to 0x7FA05000 and straight back to 1.0; the driver copies the depth buffer
 *           into the texture. DXVK implements it (D3D9DeviceEx::ResolveZ, run when POINTSIZE changes to that value,
 *           so at every resolve here). The game's samplers then get the INTZ texture (0xC74670).
 *   redraw  otherwise (Apple GPUs report vendor 0x106B; NVIDIA without NvAPI): 0xC94C30 draws the whole batch list
 *           again with a depth technique into the back-buffer-sized R32F target (500-790 draws in the runs so far).
 * Who writes the byte (read in the lifted code): 0xC71080 turns the adapter's vendor ID into a class at 0x1BB086C
 * (NVIDIA 1, AMD 2, Intel 3; any other vendor, Apple's included, leaves it 0). 0xC6DBF0 assigns the RESZ byte from its
 * own CheckDeviceFormat('RESZ') result, but only for classes 2 and 3; for class 1 it tries NvAPI, and for class 0 it
 * writes nothing. Those are the only two stores to the byte. So on Apple GPUs the 1 this switch writes after each
 * GetAdapterIdentifier call stays (the game calls it before 0xC6DBF0 reads the byte: the Mac runs saw the depth pass
 * at 0 draws); with LB_GPU_VENDOR=amd or intel the game assigns the byte itself, and DXVK accepts 'RESZ'. The vendor
 * is not changed (it also picks the alpha-to-coverage hack). The first resolve is logged, and depth-pass draws seen
 * with the switch on (the game still redrawing) are logged as a warning.
 *
 * The redraw's main-thread cost: 0.48-0.50 ms per frame on the Linux build (5.4-5.9% of the work), of which
 * 0.40-0.47 ms is left with LB_DEPTH_COPY skipping its draws. Paired on the M5 in live stereo against LB_DEPTH_COPY=1,
 * the median main-thread work per frame fell 0.23-0.55 ms by phase, with no measurable change in GPU time.
 *
 * Side effects:
 *  - The sun-shadow mask pass is drawn at the back buffer's size instead of 3/4 of it, with its own depth-stencil,
 *    and resolved too (a first RESZ, before the main pass draws). Its first-person draws become FP_OTHER (fp_kind).
 *  - The late first-person pass still binds the R32F target but draws nothing into it, so the hands' and weapon's
 *    depth is missing from it (seen on the M5 with a sword drawn). Not handled here.
 *  - In stereo the picture changes in both eyes (on the M5 about 18% of pixels by more than 8 levels at a calm
 *    frame, against 2-6% between runs), from the effects reading the INTZ copy; the cause is not traced.
 *  - LB_DEPTH_COPY is turned off (passes_init).
 * Our own readers of the R32F target (the immersive compositor's depth via the present tap, LB_SHOT's depth dumps,
 * LB_FP_FLAME_DEPTH) get a copy instead. At the frame's first resolve made with the main pass's depth-stencil bound
 * (the one bound at the frame's first PASS_MAIN draw, so the mask pass's earlier resolve never matches), that
 * depth-stencil is copied with dxvk_copy_depth_to_float (every stereo layer, as LB_DEPTH_COPY), once per frame, into
 * an R32F texture of our own at back-buffer size, which is named as the frame's scene depth (d3d_scene_depth_publish).
 * The game's own R32F target is not used: while it was tracked (learnt at creation or bind, forgotten when the guest
 * released it), the M1 in live stereo had no copy target in any frame after the switch to third person, so the game
 * most likely releases it there, and third person never binds it to teach it again. The late
 * first-person pass binds it but draws nothing into it. Our copy costs one more back-buffer-sized R32F texture (two
 * layers with multiview); it is released before Reset and made again at the next copy. With an A8R8G8B8 scene target
 * (bFloatPointRenderTarget=0) no draw is PASS_MAIN, so no resolve matches; that is logged. The copy runs whether or
 * not anything reads it (in the immersive space on the headset something always does).
 * Multiview: the fork's ResolveZ copies only layer 0 until twcclegg/dxvk-native#14 is in the build, so the game's
 * own depth reads see a stale right eye, and the start-up line warns. Remove that warning, and the note in
 * docs/perf/IMMERSIVE_OPTIONS.md, when the dxvk pin includes #14. */
IDirect3DSurface9 *d3d_scene_depth_target(void);    // hud_screen.cpp
void d3d_scene_depth_publish(IDirect3DSurface9 *s);  // hud_screen.cpp
void d3d_scene_depth_reset(void);                    // hud_screen.cpp
// Our own R32F copy of the scene's depth (back-buffer size, render-target usage, so it has the back buffer's stereo
// layers by the same rule as the game's target). Made at the first copy, released before Reset (scene_depth_release)
// and made again after. The guest never sees it.
static IDirect3DTexture9 *g_resz_own_tex;
static IDirect3DSurface9 *g_resz_own;
static uint32_t g_resz_own_w, g_resz_own_h;
static int g_resz_frame;     // resolves this frame
static bool g_resz_matched;  // ... one of them with the main pass's depth-stencil bound
static bool g_resz_copied;   // this frame's copy is done (one per frame)

static void scene_depth_skip_read(void) {
    const char *e = getenv("LB_SKIP_SCENE_DEPTH");
    g_skip_scene_depth = e && atoi(e) ? 1 : 0;
#ifndef GAME_SKYRIM
    g_skip_scene_depth = 0;  // the addresses are TESV 1.9.32's
#endif
    if (!g_skip_scene_depth) return;
    const char *mv = getenv("LB_STEREO_MULTIVIEW");
    // The warning belongs to twcclegg/dxvk-native#14 (ResolveZ copies every layer): drop it once the dxvk pin has it.
    LOG("LB_SKIP_SCENE_DEPTH: the game resolves its depth buffer (RESZ) instead of drawing the scene again%s",
        mv && !strcmp(mv, "1") ? "; WARNING: with multiview the game's own depth reads see a stale right eye unless "
                                 "the DXVK build has twcclegg/dxvk-native#14" : "");
}

static bool skip_scene_depth(void) {
    if (g_skip_scene_depth < 0) scene_depth_skip_read();
    return g_skip_scene_depth == 1;
}

static void scene_depth_skip_apply(void) {
    if (!skip_scene_depth()) return;
#ifdef GAME_SKYRIM
    M8(0x1BA75FF) = 1;  // the renderer's "RESZ available" byte (0xC6DBF0 writes it only on AMD and Intel, see above)
#endif
}

// Release our copy (before Reset, which fails while a default-pool resource is alive, and on a size change).
static void scene_depth_release(void) {
    if (!g_resz_own) return;
    if (d3d_scene_depth_target() == g_resz_own) d3d_scene_depth_reset();
    g_resz_own->Release();
    g_resz_own_tex->Release();
    g_resz_own = nullptr;
    g_resz_own_tex = nullptr;
}

// Our copy at the back buffer's current size, made if needed; null if it can't be made (logged).
static IDirect3DSurface9 *scene_depth_own(IDirect3DDevice9 *d) {
    if (g_resz_own && g_resz_own_w == g_bb_w && g_resz_own_h == g_bb_h) return g_resz_own;
    scene_depth_release();
    static int failed;
    HRESULT hr = d->CreateTexture(g_bb_w, g_bb_h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT,
                                  &g_resz_own_tex, nullptr);
    if (SUCCEEDED(hr)) hr = g_resz_own_tex->GetSurfaceLevel(0, &g_resz_own);
    if (FAILED(hr) || !g_resz_own) {
        if (failed++ % 600 == 0)
            LOG("LB_SKIP_SCENE_DEPTH: can't make the %ux%u R32F depth copy (hr %08x): no depth for the compositor",
                g_bb_w, g_bb_h, (uint32_t)hr);
        if (g_resz_own_tex) g_resz_own_tex->Release();
        g_resz_own_tex = nullptr;
        g_resz_own = nullptr;
        return nullptr;
    }
    g_resz_own_w = g_bb_w;
    g_resz_own_h = g_bb_h;
    static int made;
    if (made++ < 8) LOG("LB_SKIP_SCENE_DEPTH: made the %ux%u R32F depth copy for the compositor", g_bb_w, g_bb_h);
    return g_resz_own;
}

// The game bound an R32F surface as render target 0 (hud_screen.cpp). True when this mode publishes its own copy,
// so the game's target must not replace it as the frame's scene depth (the late first-person pass binds it but
// draws nothing into it, and third person never binds it).
bool d3d_scene_depth_bound(IDirect3DSurface9 *) { return g_skip_scene_depth == 1; }

// The frame's first main-pass draw (d3d_passes_draw): remember its depth-stencil.
static void scene_depth_main_draw(void) {
    IDirect3DSurface9 *ds = nullptr;
    if (!g_pass_device || FAILED(g_pass_device->GetDepthStencilSurface(&ds)) || !ds) return;
    g_resz_main_ds = ds;  // identity only
    ds->Release();
}

// The main pass's resolve: copy the depth-stencil into our R32F copy and name it as this frame's scene depth.
static void scene_depth_copy(IDirect3DDevice9 *d, IDirect3DSurface9 *ds) {
    g_resz_copied = true;  // once per frame, made or not: a later resolve could hold the late pass's first-person depth
    IDirect3DSurface9 *target = scene_depth_own(d);
    static int failed;
    if (!target) return;
    const long hr = dxvk_copy_depth_to_float(d, ds, target);
    if (hr != 0) {
        if (failed++ < 3) LOG("LB_SKIP_SCENE_DEPTH: depth copy for the compositor failed (hr %08lx)", (unsigned long)hr);
        return;
    }
    d3d_scene_depth_publish(target);  // whether or not the game binds the target later this frame
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("LB_SKIP_SCENE_DEPTH: the main pass's depth is copied for the compositor (from frame %d)",
            g_frame + 1);
    }
}

// After the game's SetRenderState(D3DRS_POINTSIZE, RESZ) (generated SetRenderState): DXVK has resolved the bound
// depth-stencil into the INTZ texture. The mask pass resolves its own depth-stencil before the main pass draws; only
// the resolve with the main pass's depth-stencil is the world's.
void d3d_scene_depth_resz(IDirect3DDevice9 *d) {
    if (g_skip_scene_depth != 1) return;
    g_resz_frame++;
    static bool seen;
    if (!seen) {
        seen = true;
        LOG("LB_SKIP_SCENE_DEPTH: the game resolved its depth (RESZ) at frame %d: its depth pass is off", g_frame + 1);
    }
    IDirect3DSurface9 *ds = nullptr;
    if (FAILED(d->GetDepthStencilSurface(&ds)) || !ds) return;
    if ((void *)ds == g_resz_main_ds) {
        g_resz_matched = true;
        if (g_d3d_passes) g_pass_frame.seen_depth = true;  // effects after this point are "fx", as after the redraw
        if (!g_resz_copied) scene_depth_copy(d, ds);
    }
    ds->Release();
}

// At Present (passes_present, before the frame's classes are cleared): warnings about this frame, then a new frame.
static void scene_depth_present(void) {
    if (g_skip_scene_depth != 1) return;
    const int depth_draws = g_d3d_passes ? g_pass_frame.cls[PASS_DEPTH].draws : 0;
    static int warned_draws, warned_unmatched, warned_none;
    if (depth_draws && warned_draws++ % 600 == 0)
        LOG("LB_SKIP_SCENE_DEPTH: WARNING: %d depth-pass draws into the R32F target at frame %d (%d resolves): the game "
            "still draws its depth pass", depth_draws, g_frame, g_resz_frame);
    if (g_resz_frame && !g_resz_matched && warned_unmatched++ % 600 == 0)
        LOG("LB_SKIP_SCENE_DEPTH: %d resolves at frame %d, none with the main pass's depth-stencil bound (%s): no depth "
            "copy for the compositor", g_resz_frame, g_frame, g_resz_main_ds ? "another was" : "no main-pass draw seen");
    if (!g_resz_frame && g_resz_main_ds && warned_none++ % 600 == 0)
        LOG("LB_SKIP_SCENE_DEPTH: frame %d drew a main pass but made no resolve: no fresh depth for the compositor",
            g_frame);
    g_resz_main_ds = nullptr;
    g_resz_frame = 0;
    g_resz_matched = g_resz_copied = false;
}

static void passes_present(void) {
    g_pass_biggest = g_pass_biggest_now;
    g_pass_biggest_now = PassTarget();
    for (int c = 0; c < PASS_COUNT && c < 16; c++) g_pass_draws_last[c] = (int)g_pass_frame.cls[c].draws;
    g_depth_copied = false;
    scene_depth_present();
    if (g_ui_shift_on) {
        static const float zero[4] = {0, 0, 0, 0};
        dxvk_stereo_set_view_ui_offsets(zero, zero);
        g_ui_shift_on = false;
    }
    if (g_ui_overlay_on) stereo_ui_overlay(false);
    if (g_main_ds) { g_main_ds->Release(); g_main_ds = nullptr; }
    stereo_mask_present(false);
    stereo_post_present(false);
    if (g_reads_from >= 0) stereo_reads_present();
    if (!g_d3d_passes) return;
    g_pass_frame.fp_late = g_pass_frame.fp_proj = g_pass_frame.overlay_proj = false;
    fp_update();
    if (g_pass_stats_mask) pass_stats_present(platform_frame_count());
    if (!g_passes_log) { g_pass_frame = PassFrame(); return; }
    passdbg_flush();
    const PassFrame &f = g_pass_frame;
    if (g_passes_log == 2) {
        // Seen in first person: 3 runs (mask, prepass, late), colour >= depth > 0, prepass = depth. Anything with
        // first-person draws but no colour draws, or more than 3 runs, is flagged.
        const int *k = f.fp_kind_draws;
        const bool odd = f.fp_runs && (!k[FP_COLOUR] || k[FP_DEPTH] > k[FP_COLOUR] || f.fp_runs > 3);
        LOG("fpdbg %d runs=%d mask=%d prepass=%d colour=%d other=%d depth=%d draws=#%d-#%d near=%g%s",
            platform_frame_count(), f.fp_runs, k[FP_MASK], k[FP_PREPASS], k[FP_COLOUR], k[FP_OTHER], k[FP_DEPTH],
            f.fp_runs ? f.fp_first : -1, f.fp_runs ? f.fp_last : -1, g_fp_near, odd ? " UNEXPECTED" : "");
    }
    char line[512];
    int n = snprintf(line, sizeof line, "pass %d", platform_frame_count());
    for (int i = 0; i < PASS_COUNT && n < (int)sizeof line; i++)
        n += snprintf(line + n, sizeof line - n, " %s=%d/%u", k_pass_names[i], g_pass_frame.cls[i].draws,
                      g_pass_frame.cls[i].prims);
    LOG("%s overlay=%d rt=%d", line, g_pass_frame.overlay_draws, g_pass_frame.rt_changes);
    if (g_passes_gpu) gpu_present(platform_frame_count());
    g_pass_frame = PassFrame();
    g_passdbg = g_passes_log == 2 && g_d3d_trace;
}

// LB_FP_SKIP=MODE (every frame) or MODE@F[,MODE@F...] (only frames F, numbered as LB_SHOT numbers them): skip
// first-person draws. MODE is all, late (colour, other and depth: the visible pass and its depth), colour (colour and
// other), depth, prepass or mask; several joined by +, e.g. prepass+mask. Experiments: with LB_SHOT the picture
// shows what those draws contribute.
static bool fp_skip_now(void) {
    static int mode = -1;               // every frame: bit per FP_* kind
    static std::map<int, int> frames;   // or per frame
    if (mode < 0) {
        mode = 0;
        auto parse = [](const char *m, const char *end) {
            int bits = 0;
            while (m < end) {
                const char *plus = (const char *)memchr(m, '+', end - m);
                const std::string w(m, plus ? plus : end);
                bits |= w == "all" ? ~0 : w == "late" ? (1 << FP_COLOUR | 1 << FP_OTHER | 1 << FP_DEPTH)
                        : w == "colour" ? (1 << FP_COLOUR | 1 << FP_OTHER) : w == "depth" ? 1 << FP_DEPTH
                        : w == "prepass" ? 1 << FP_PREPASS : w == "mask" ? 1 << FP_MASK : 0;
                m = plus ? plus + 1 : end;
            }
            return bits;
        };
        const char *e = getenv("LB_FP_SKIP");
        for (const char *item = e; item && *item;) {
            const char *comma = strchr(item, ','), *end = comma ? comma : item + strlen(item);
            const char *at = (const char *)memchr(item, '@', end - item);
            if (at) frames[atoi(at + 1)] = parse(item, at);
            else mode = parse(item, end);
            item = comma ? comma + 1 : nullptr;
        }
        if (e) LOG("LB_FP_SKIP: every frame %x, %zu frames listed", mode, frames.size());
    }
    const int k = fp_kind();
    if (k == FP_NONE) return false;
    if (stereo_skip_fp()) return true;
    auto it = frames.find(g_frame + 1);
    return ((it != frames.end() ? it->second : mode) >> k) & 1;
}

// ---------------------------------------------------------------- first-person depth
/* First-person draws (twcclegg/skyrim-apple#23): the arms, the weapon and the spell hand are drawn with the game's
 * first-person camera, whose projection has its own near plane (5; the world's is 15). Traced in Riverwood (TESV
 * 1.9.32.0.8, low preset, 1280x720) with empty hands, a sword, and a sword plus Flames, a frame draws them three
 * times, each after a SetTransform(D3DTS_PROJECTION) with that near plane: into the 960x540 pass (depth, then red
 * only), as a depth-only prepass first in the main pass, and in a late pass after the world's effects, still before
 * tone mapping:
 *   Clear(ZBUFFER only, z 1)  on the scene target (A16B16G16R16F); its colour (the world) stays
 *   the lit meshes, then the hand's effect (Flames: a few additive draws and one into an A8R8G8B8 target)
 *   Clear(ZBUFFER only)       on the scene's R32F depth target, which keeps the world's depth (not cleared)
 *   the opaque meshes again (five draws with a sword), writing their depth over the world's: the FP_DEPTH draws
 * then the world's projection again and the post chain.
 * Only the FP_DEPTH draws matter here. The detector is on during the late pass (from its Clear of depth only into
 * a back-buffer-sized target, once the main pass has drawn, until a projection with another near plane or a target
 * that is not back-buffer-sized) and whenever the projection set last has the near plane learnt from a late pass and
 * not the world camera's. The late pass is confirmed, and the first-person near plane learnt, by the first projection
 * after its Clear: a near plane other than the world's (the loading screen's model has a Clear of depth only but the
 * world's near plane, and is left out). Third person has no such Clear and no such projection. The hooks run on the
 * thread making the device calls, between draws; they are on unless LB_FP_DEPTH_SCALE=0. */
int g_d3d_fp;
struct FpTarget { void *rt; uint32_t w, h, fmt; bool ds, bb; };  // render target 0 now (rt: identity only)
struct FpFrame {
    bool seen_main, seen_depth;  // a draw into the main scene target / the R32F depth target happened this frame
    bool late;                   // in the late pass: after its Clear of depth only, until its projection ends
    bool late_confirmed;         // ... and its projection was seen to be the first-person one
    bool proj;                   // the projection set last is the first-person one
    bool fp;                     // late || proj, and a target that allows it
};
static FpTarget g_fp_target;
static FpFrame g_fp_frame;
static IDirect3DDevice9 *g_fp_device;  // the device the hooks last saw
static float g_fpd_near;                // the first-person near plane, learnt from a late pass (0: not yet)
static float g_proj_p33;               // _33 of the projection set last (0: not perspective)
static float g_world_p33;              // _33 of the last projection with the world camera's near plane (0: none yet)
static bool g_fp_depth_scale;          // LB_FP_DEPTH_SCALE: on unless 0
static std::vector<int> g_fp_depth_scale_off;  // LB_FP_DEPTH_SCALE=off@F,...: frames drawn without it
static void fp_depth_scale_draw(void);
static void fp_depth_scale_restore(void);

// The draw being made is a first-person one into the scene's R32F depth target (FP_DEPTH).
static bool fp_depth_draw_now(void) {
    const FpTarget &t = g_fp_target;
    return g_fp_frame.fp && t.w == g_bb_w && t.h == g_bb_h && t.fmt == D3DFMT_R32F;
}
static void fpd_update(void) {
    FpFrame &f = g_fp_frame;
    const FpTarget &t = g_fp_target;
    f.fp = (f.late || f.proj) && t.rt && !t.bb && !hud_screen_in_pass();
    // FP_DEPTH draws over (whichever call ended them, the target already being the new one): the game's shader back
    if (!fp_depth_draw_now()) fp_depth_scale_restore();
}

// Every Draw*Primitive*, before the draw.
void d3d_fp_draw(void) {
    const FpTarget &t = g_fp_target;
    FpFrame &f = g_fp_frame;
    if (hud_screen_in_pass() || t.bb) return;
    const bool bb_size = g_bb_w && t.w == g_bb_w && t.h == g_bb_h;
    if (bb_size && t.fmt == D3DFMT_R32F) f.seen_depth = true;
    else if (bb_size && t.fmt == D3DFMT_A16B16G16R16F && t.ds && !f.seen_depth) f.seen_main = true;
    if (g_fp_depth_scale && fp_depth_draw_now()) fp_depth_scale_draw();
}

// After render target 0 or the depth-stencil surface changed (also after CreateDevice, Reset, the HUD screen pass).
void d3d_fp_target(IDirect3DDevice9 *d) {
    g_fp_device = d;
    IDirect3DSurface9 *rt = nullptr, *ds = nullptr, *bb = nullptr;
    D3DSURFACE_DESC desc = {};
    d->GetRenderTarget(0, &rt);
    d->GetDepthStencilSurface(&ds);
    d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    IDirect3DSurface9 *seen = rt && rt == g_hud_rt && bb ? bb : rt;  // LB_HUD_LAYER: its target is the back buffer
    if (seen) seen->GetDesc(&desc);
    g_fp_target = {seen, desc.Width, desc.Height, (uint32_t)desc.Format, ds != nullptr, seen && seen == bb};
    const FpTarget &t = g_fp_target;
    // the late pass goes on into other back-buffer-sized targets, and ends at any other
    if (g_fp_frame.late && (!seen || t.bb || t.w != g_bb_w || t.h != g_bb_h)) g_fp_frame.late = false;
    fpd_update();
    if (rt) rt->Release();
    if (ds) ds->Release();
    if (bb) bb->Release();
}

// Before a Clear: one of depth without colour into a back-buffer-sized target, once the main pass has drawn, may
// start the late pass. Its projection confirms it (d3d_fp_projection).
void d3d_fp_clear(uint32_t flags) {
    if (!(flags & D3DCLEAR_ZBUFFER) || (flags & D3DCLEAR_TARGET)) return;
    const FpTarget &t = g_fp_target;
    FpFrame &f = g_fp_frame;
    if (!t.rt || t.bb || !g_bb_w || t.w != g_bb_w || t.h != g_bb_h || !f.seen_main || f.late) return;
    f.late = true;
    f.late_confirmed = false;
    fpd_update();
}

// The world camera's near plane (NiCamera W, see game_camera_read below), or 0.
static float fpd_world_near(void) {
    uint32_t root = M32(0x1B2E8BC), w = root >= 0x10000 ? M32(root + 0xB8) : 0;
    float v = 0;
    if (w >= 0x10000) memcpy(&v, MEM + w + 0xF8, 4);
    return v;
}

// SetTransform(D3DTS_PROJECTION), m the guest's row-major matrix (row vectors): perspective has _34 = 1, and its near
// plane is -_43 / _33. In the late pass the first projection confirms the pass (a near plane other than the world's)
// and teaches the first-person near plane; a later one with another near plane ends it. Outside it, the projection
// is a first-person one when its near plane is the one learnt.
void d3d_fp_projection(const float *m) {
    FpFrame &f = g_fp_frame;
    const float near_plane = m[11] == 1.0f && m[10] != 0.0f ? -m[14] / m[10] : 0.0f;  // 0: not perspective
    const float world = fpd_world_near();
    auto same = [](float a, float b) { return a > 0 && b > 0 && fabsf(a - b) <= 1e-3f * b; };
    g_proj_p33 = near_plane > 0 ? m[10] : 0.0f;
    if (same(near_plane, world)) g_world_p33 = m[10];
    if (f.late && !f.late_confirmed) {
        if (near_plane <= 0 || same(near_plane, world)) {
            f.late = false;  // not the first-person camera (the loading screen's model has the world's)
        } else {
            f.late_confirmed = true;
            if (!same(near_plane, g_fpd_near)) {
                LOG("first-person near plane %g (world %g)", near_plane, world);
                g_fpd_near = near_plane;
            }
        }
    } else if (f.late && !same(near_plane, g_fpd_near)) {
        f.late = false;
    }
    f.proj = same(near_plane, g_fpd_near) && !same(near_plane, world);
    fpd_update();
}

/* First-person depth in the world's encoding. The scene's R32F depth target holds what the game's depth pixel
 * shaders write: clip z / clip w through the projection in use, d = P33 (1 - near / z) with P33 = far / (far - near)
 * (~1.00001). The world's draws use the world camera's near plane (15), the FP_DEPTH draws the first-person camera's
 * (5), so a consumer decoding with one near plane (the immersive compositor, ImmersiveScreen.swift, and the offline
 * tools) puts hands and weapons three times too far. The fix rewrites the value as it is written: for those draws
 * only, the pixel shader bound is swapped for a copy of itself whose colour output x is passed through
 *     d' = A d + B,   A = r P33w / P33fp,   B = P33w (1 - r),   r = world near / first-person near
 * which is exactly P33w (1 - near_world / z): the world's encoding of the same view depth z. Both near planes and
 * P33 come from the projections the game sets (d3d_fp_projection), never fixed numbers. d' < 0 for z below the
 * world's near plane (down to 1 - r at the first-person near plane); R32F keeps it and decoders give
 * z = near_world / (1 - d') as for every other pixel.
 *
 * Only the colour output changes: the vertex shader, clip z/w and so the z-buffer, the depth test between the
 * first-person meshes and clipping stay exactly as the game drew them. Seen in Riverwood and Whiterun (iron sword,
 * Flames, empty hands): the depth draws' pixel shaders are 7-instruction ps_3_0 programs, `rcp r0.x, v0.y;
 * mul oC0.x, r0.x, v0.x; mov oC0.yzw, 1` with an alpha-tested variant (texld, texkill); the same shaders draw the
 * prepass and the shadow-mask pass, which are left alone. The copy is made once per (shader, A, B) by rewriting the
 * bytecode (fp_depth_patch): every write to oC0 goes to a free temporary, and the end gets `mov oC0.yzw, rT` and
 * `mad oC0.x, rT.x, cK.x, cK.y` with A and B in a `def` of a free constant, so no shader constant the game sets is
 * touched. A shader the rewrite does not understand is left as it is (logged once). The game shadows its own shader
 * state (it skips SetPixelShader for the shader it thinks is bound), so the original is bound again as soon as the
 * draws stop being FP_DEPTH (fpd_update), before any other draw. The game's only later reader of the target, the
 * depth-of-field composite, blurs nothing as close as the hands in either encoding.
 *
 * Cost: the hooks run on every draw, target change, Clear and projection (a few compares each); the swap is one
 * GetPixelShader, a search of a few cached shaders and one SetPixelShader per FP_DEPTH draw (five a frame), and one
 * SetPixelShader to put the original back. On by default: every consumer of the depth target then sees one
 * encoding. LB_FP_DEPTH_SCALE=0 turns it off (and the hooks with it); LB_FP_DEPTH_SCALE=off@F[,F...] turns it off
 * only on frames F (numbered as LB_SHOT numbers them), to compare the picture with and without it in one run. */
struct FpDepthPatched {
    IDirect3DPixelShader9 *original;  // held, so its address is not reused while it keys the cache
    IDirect3DPixelShader9 *patched;   // null: the rewrite failed, draw with the original
    float a, b;
};
static std::vector<FpDepthPatched> g_fp_depth_cache;
static IDirect3DPixelShader9 *g_fp_depth_bound_original, *g_fp_depth_bound_patched;  // the swap in force

static void fp_depth_scale_forget(void) {
    for (FpDepthPatched &p : g_fp_depth_cache) {
        if (p.original) p.original->Release();
        if (p.patched) p.patched->Release();
    }
    g_fp_depth_cache.clear();
    g_fp_depth_bound_original = g_fp_depth_bound_patched = nullptr;
}

/* A copy of the ps_2_0+ bytecode `in` (DWORD tokens up to and including the end token) whose colour output 0's x
 * component is a * x + b. Empty if the shader is not one this can rewrite safely: shader model 1, no write to oC0,
 * relative addressing of constants, subroutines (the outputs would be written after main's ret), or no free temporary
 * or constant register. */
static std::vector<uint32_t> fp_depth_patch(const uint32_t *in, size_t count, float a, float b) {
    std::vector<uint32_t> none;
    if (count < 2 || (in[0] >> 16) != 0xFFFF || ((in[0] >> 8) & 0xFF) < 2) return none;
    auto reg_type = [](uint32_t t) { return ((t >> 28) & 7) | ((t >> 8) & 0x18); };
    enum { D3DSPR_TEMP_ = 0, D3DSPR_CONST_ = 2, D3DSPR_COLOROUT_ = 8 };
    const uint32_t op_dcl = 31, op_def = 81, op_defi = 48, op_defb = 47, op_ret = 28, op_label = 30;
    int max_temp = -1, max_const = -1;
    uint32_t written = 0;  // write mask union of the oC0 writes
    size_t end = 0, first_code = 0;
    std::vector<size_t> oc0_dst;  // token indices of oC0 destinations
    for (size_t i = 1; i < count;) {
        const uint32_t tok = in[i], op = tok & 0xFFFF;
        if (tok == 0x0000FFFF) { end = i; break; }
        if (op == 0xFFFE) { i += 1 + ((tok >> 16) & 0x7FFF); continue; }  // comment (CTAB...)
        if (!first_code) first_code = i;
        const size_t len = (tok >> 24) & 0xF;
        if (i + 1 + len > count) return none;
        const uint32_t *arg = in + i + 1;
        if (op == op_ret || op == op_label) return none;  // the end is not main's end
        if (op == op_def || op == op_defi || op == op_defb) {
            if (len && reg_type(arg[0]) == D3DSPR_CONST_ && op == op_def) max_const = std::max(max_const, (int)(arg[0] & 0x7FF));
        } else if (op == op_dcl) {
            // usage token, then the declared register (inputs, samplers): nothing to track
        } else {
            for (size_t j = 0; j < len; j++) {
                const uint32_t t = arg[j], type = reg_type(t), num = t & 0x7FF;
                if (type == D3DSPR_TEMP_) max_temp = std::max(max_temp, (int)num);
                if (type == D3DSPR_CONST_) {
                    max_const = std::max(max_const, (int)num);
                    if (t & (1u << 13)) return none;  // c[a0 + n]: which constants are free is unknown
                }
                if (j == 0 && type == D3DSPR_COLOROUT_ && num == 0) {
                    oc0_dst.push_back(i + 1);
                    written |= (t >> 16) & 0xF;
                }
            }
        }
        i += 1 + len;
    }
    if (!end || oc0_dst.empty() || !(written & 1) || !first_code) return none;
    const uint32_t temp = (uint32_t)(max_temp + 1), konst = (uint32_t)(max_const + 1);
    if (temp >= 12 || konst >= 32) return none;  // stay within every ps_2_0+ limit
    std::vector<uint32_t> out(in, in + end);
    for (size_t at : oc0_dst) out[at] = (out[at] & ~(0x7u << 28) & ~(0x3u << 11) & ~0x7FFu) | temp;  // -> rT
    const uint32_t param = 0x80000000u, oc0 = param | (1u << 11), rt = param | temp, c = param | (2u << 28) | konst;
    uint32_t fa, fb, zero = 0;
    memcpy(&fa, &a, 4);
    memcpy(&fb, &b, 4);
    const uint32_t def[] = {op_def | (5u << 24), c | (0xFu << 16), fa, fb, zero, zero};
    out.insert(out.begin() + first_code, def, def + 6);
    if (written & 0xE) {  // mov oC0.(written but x), rT
        const uint32_t mov[] = {1u | (2u << 24), oc0 | ((written & 0xE) << 16), rt | (0xE4u << 16)};
        out.insert(out.end(), mov, mov + 3);
    }
    // mad oC0.x, rT.x, cK.x, cK.y
    const uint32_t mad[] = {4u | (4u << 24), oc0 | (1u << 16), rt | (0x00u << 16), c | (0x00u << 16), c | (0x55u << 16)};
    out.insert(out.end(), mad, mad + 5);
    out.push_back(0x0000FFFF);
    return out;
}

// Before an FP_DEPTH draw: bind the rewritten copy of the game's pixel shader (fp_depth_patch).
static void fp_depth_scale_draw(void) {
    IDirect3DDevice9 *d = g_fp_device;
    const float world = fpd_world_near();
    if (!d || !g_fp_frame.proj || g_fpd_near <= 0 || world <= g_fpd_near * 1.0001f || g_proj_p33 <= 0) return;
    if (!g_fp_depth_scale_off.empty() &&
        std::find(g_fp_depth_scale_off.begin(), g_fp_depth_scale_off.end(), g_frame + 1) != g_fp_depth_scale_off.end())
        return;
    const float r = world / g_fpd_near, p33w = g_world_p33 > 0 ? g_world_p33 : g_proj_p33;
    const float a = r * p33w / g_proj_p33, b = p33w * (1.0f - r);
    IDirect3DPixelShader9 *ps = nullptr;
    if (FAILED(d->GetPixelShader(&ps)) || !ps) return;
    ps->Release();  // the device still holds it; the cache takes its own reference
    if (ps == g_fp_depth_bound_patched) return;  // still bound from the previous draw (the game skipped a set)
    FpDepthPatched *hit = nullptr;
    for (FpDepthPatched &p : g_fp_depth_cache)
        if (p.original == ps && p.a == a && p.b == b) { hit = &p; break; }
    if (!hit) {
        FpDepthPatched p = {ps, nullptr, a, b};
        ps->AddRef();
        UINT size = 0;
        std::vector<uint32_t> code;
        if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size >= 8) {
            code.resize(size / 4);
            if (FAILED(ps->GetFunction(code.data(), &size))) code.clear();
        }
        const std::vector<uint32_t> patched = code.empty() ? code : fp_depth_patch(code.data(), code.size(), a, b);
        if (patched.empty() || FAILED(d->CreatePixelShader((const DWORD *)patched.data(), &p.patched))) p.patched = nullptr;
        LOG("first-person depth: pixel shader %p (%u bytes) %s, d' = %.6g d %+.6g (near %g -> %g)", (void *)ps, size,
            p.patched ? "rewritten" : "NOT rewritten, its depth stays in the first-person encoding", a, b, g_fpd_near,
            world);
        if (g_fp_depth_cache.size() > 256) fp_depth_scale_forget();  // near planes changing all the time: start over
        g_fp_depth_cache.push_back(p);
        hit = &g_fp_depth_cache.back();
    }
    if (!hit->patched) return;
    d->SetPixelShader(hit->patched);
    g_fp_depth_bound_original = ps;
    g_fp_depth_bound_patched = hit->patched;
}

// The FP_DEPTH draws are over: give the game back the pixel shader it thinks is bound.
static void fp_depth_scale_restore(void) {
    if (!g_fp_depth_bound_patched) return;
    IDirect3DDevice9 *d = g_fp_device;
    IDirect3DPixelShader9 *ps = nullptr;
    if (d && SUCCEEDED(d->GetPixelShader(&ps)) && ps) {
        if (ps == g_fp_depth_bound_patched) d->SetPixelShader(g_fp_depth_bound_original);
        ps->Release();
    }
    g_fp_depth_bound_original = g_fp_depth_bound_patched = nullptr;
}

/* LB_FP_FLAME_DEPTH=1 or =<units> (off by default): live first-person hybrid, tier A (plans: live-hybrid.md). The
 * hand's effects (Flames: a few billboards blended into the scene colour target in the late first-person pass) write
 * no depth, so the immersive screen's depth reprojection puts them on whatever is behind them, usually the ground.
 * Before each such draw, the same draw is made into the scene's R32F depth target (d3d_scene_depth_target) with a
 * rewritten copy of its pixel shader (flame_patch): colour = the depth of a point <units> in front of the camera in
 * the world's encoding (default 34, the measured distance of the hands), alpha = the original's alpha times its
 * brightest channel, alpha test at 0.25, no blending, depth test as the game set it (so the sword in front still
 * hides the flame) and no depth write. The later first-person depth draws then write the hands over it as before.
 * All state touched is put back before the game's own draw. */
IDirect3DSurface9 *d3d_scene_depth_target(void);  // hud_screen.cpp
int g_fp_flame;
static float g_flame_units;
struct FlamePatched { IDirect3DPixelShader9 *original, *patched; float depth; };
static std::vector<FlamePatched> g_flame_cache;
static int g_flame_draws, g_flame_logged_frame = -1;

static void flame_init(void) {
    static bool read;
    if (read) return;
    read = true;
    const char *e = getenv("LB_FP_FLAME_DEPTH");
    if (!e || !*e || !strcmp(e, "0")) return;
    g_flame_units = atof(e) > 1.0 ? (float)atof(e) : 34.0f;
    g_fp_flame = 1;
    LOG("first-person flame depth stamp on: %g units", g_flame_units);
}

static void flame_forget(void) {
    for (FlamePatched &p : g_flame_cache) {
        if (p.original) p.original->Release();
        if (p.patched) p.patched->Release();
    }
    g_flame_cache.clear();
}

// A copy of ps_2_0+ bytecode whose colour output 0 is (depth, depth, depth, alpha * max(r, g, b)) of the original's
// output. Empty if not rewritable (as fp_depth_patch).
static std::vector<uint32_t> flame_patch(const uint32_t *in, size_t count, float depth) {
    std::vector<uint32_t> none;
    if (count < 2 || (in[0] >> 16) != 0xFFFF || ((in[0] >> 8) & 0xFF) < 2) return none;
    auto reg_type = [](uint32_t t) { return ((t >> 28) & 7) | ((t >> 8) & 0x18); };
    enum { D3DSPR_TEMP_ = 0, D3DSPR_CONST_ = 2, D3DSPR_COLOROUT_ = 8 };
    const uint32_t op_dcl = 31, op_def = 81, op_defi = 48, op_defb = 47, op_ret = 28, op_label = 30;
    int max_temp = -1, max_const = -1;
    size_t end = 0, first_code = 0;
    std::vector<size_t> oc0_dst;
    for (size_t i = 1; i < count;) {
        const uint32_t tok = in[i], op = tok & 0xFFFF;
        if (tok == 0x0000FFFF) { end = i; break; }
        if (op == 0xFFFE) { i += 1 + ((tok >> 16) & 0x7FFF); continue; }
        if (!first_code) first_code = i;
        const size_t len = (tok >> 24) & 0xF;
        if (i + 1 + len > count) return none;
        const uint32_t *arg = in + i + 1;
        if (op == op_ret || op == op_label) return none;
        if (op == op_def || op == op_defi || op == op_defb) {
            if (len && reg_type(arg[0]) == D3DSPR_CONST_ && op == op_def) max_const = std::max(max_const, (int)(arg[0] & 0x7FF));
        } else if (op != op_dcl) {
            for (size_t j = 0; j < len; j++) {
                const uint32_t t = arg[j], type = reg_type(t), num = t & 0x7FF;
                if (type == D3DSPR_TEMP_) max_temp = std::max(max_temp, (int)num);
                if (type == D3DSPR_CONST_) {
                    max_const = std::max(max_const, (int)num);
                    if (t & (1u << 13)) return none;
                }
                if (j == 0 && type == D3DSPR_COLOROUT_ && num == 0) oc0_dst.push_back(i + 1);
            }
        }
        i += 1 + len;
    }
    if (!end || oc0_dst.empty() || !first_code) return none;
    const uint32_t temp = (uint32_t)(max_temp + 1), temp2 = temp + 1, konst = (uint32_t)(max_const + 1);
    if (temp2 >= 12 || konst >= 32) return none;
    std::vector<uint32_t> out(in, in + end);
    for (size_t at : oc0_dst) out[at] = (out[at] & ~(0x7u << 28) & ~(0x3u << 11) & ~0x7FFu) | temp;  // -> rT
    const uint32_t param = 0x80000000u, oc0 = param | (1u << 11), rt = param | temp, ru = param | temp2,
                   c = param | (2u << 28) | konst;
    uint32_t fd, zero = 0;
    memcpy(&fd, &depth, 4);
    const uint32_t def[] = {81u | (5u << 24), c | (0xFu << 16), fd, zero, zero, zero};
    out.insert(out.begin() + first_code, def, def + 6);
    const uint32_t tail[] = {
        11u | (3u << 24), ru | (1u << 16), rt | (0x00u << 16), rt | (0x55u << 16),  // max rU.x, rT.x, rT.y
        11u | (3u << 24), ru | (1u << 16), ru | (0x00u << 16), rt | (0xAAu << 16),  // max rU.x, rU.x, rT.z
        5u | (3u << 24), oc0 | (8u << 16), ru | (0x00u << 16), rt | (0xFFu << 16),   // mul oC0.w, rU.x, rT.w
        1u | (2u << 24), oc0 | (7u << 16), c | (0x00u << 16),                       // mov oC0.xyz, cK.x
    };
    out.insert(out.end(), tail, tail + sizeof tail / sizeof tail[0]);
    out.push_back(0x0000FFFF);
    return out;
}

void d3d_fp_flame_draw(IDirect3DDevice9 *d, int indexed, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
                       uint32_t a5, uint32_t a6) {
    if (!d || fp_kind() != FP_COLOUR) return;
    IDirect3DSurface9 *depth_rt = d3d_scene_depth_target();
    const float world = fpd_world_near(), p33w = g_world_p33;
    if (!depth_rt || world <= 0 || p33w <= 0 || g_flame_units <= world) return;
    DWORD blend = 0;
    d->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
    if (!blend) return;  // the hands and the sword: opaque, their depth comes from the first-person depth draws
    const float depth = p33w * (1.0f - world / g_flame_units);
    IDirect3DPixelShader9 *ps = nullptr;
    if (FAILED(d->GetPixelShader(&ps)) || !ps) return;
    ps->Release();
    FlamePatched *hit = nullptr;
    for (FlamePatched &p : g_flame_cache)
        if (p.original == ps && p.depth == depth) { hit = &p; break; }
    if (!hit) {
        FlamePatched p = {ps, nullptr, depth};
        ps->AddRef();
        UINT size = 0;
        std::vector<uint32_t> code;
        if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size >= 8) {
            code.resize(size / 4);
            if (FAILED(ps->GetFunction(code.data(), &size))) code.clear();
        }
        const std::vector<uint32_t> patched = code.empty() ? code : flame_patch(code.data(), code.size(), depth);
        if (patched.empty() || FAILED(d->CreatePixelShader((const DWORD *)patched.data(), &p.patched))) p.patched = nullptr;
        LOG("first-person flame depth: pixel shader %p (%u bytes) %s, depth %.6g (%g units)", (void *)ps, size,
            p.patched ? "rewritten" : "NOT rewritten, no stamp", depth, g_flame_units);
        if (g_flame_cache.size() > 256) flame_forget();
        g_flame_cache.push_back(p);
        hit = &g_flame_cache.back();
    }
    if (!hit->patched) return;
    IDirect3DSurface9 *rt0 = nullptr;
    if (FAILED(d->GetRenderTarget(0, &rt0)) || !rt0) return;
    D3DVIEWPORT9 vp;
    d->GetViewport(&vp);
    static const D3DRENDERSTATETYPE k_states[] = {D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_ALPHAREF,
                                                  D3DRS_ALPHAFUNC, D3DRS_ZWRITEENABLE, D3DRS_COLORWRITEENABLE,
                                                  D3DRS_SRGBWRITEENABLE};
    DWORD saved[sizeof k_states / sizeof k_states[0]];
    for (size_t i = 0; i < sizeof k_states / sizeof k_states[0]; i++) d->GetRenderState(k_states[i], &saved[i]);
    d->SetRenderTarget(0, depth_rt);
    d->SetViewport(&vp);
    d->SetPixelShader(hit->patched);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
    d->SetRenderState(D3DRS_ALPHAREF, 64);
    d->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    if (indexed) d->DrawIndexedPrimitive((D3DPRIMITIVETYPE)a1, (INT)a2, a3, a4, a5, a6);
    else d->DrawPrimitive((D3DPRIMITIVETYPE)a1, a2, a3);
    d->SetRenderTarget(0, rt0);
    rt0->Release();
    d->SetViewport(&vp);
    d->SetPixelShader(ps);
    for (size_t i = 0; i < sizeof k_states / sizeof k_states[0]; i++) d->SetRenderState(k_states[i], saved[i]);
    g_flame_draws++;
    if (g_flame_logged_frame < 0 || g_frame - g_flame_logged_frame >= 600) {
        g_flame_logged_frame = g_frame;
        LOG("first-person flame depth: %d stamps so far (frame %d)", g_flame_draws, g_frame);
    }
}

// After CreateDevice: reads the switch once and learns the targets the device starts with.
static void fp_init(IDirect3DDevice9 *d) {
    static bool read;
    if (!read) {
        read = true;
        const char *e = getenv("LB_FP_DEPTH_SCALE");
        g_fp_depth_scale = !e || strcmp(e, "0") != 0;
        if (e && !strncmp(e, "off@", 4))
            for (const char *p = e + 4; p && *p;) {
                g_fp_depth_scale_off.push_back(atoi(p));
                p = strchr(p, ',');
                if (p) p++;
            }
        g_d3d_fp = g_fp_depth_scale;
        LOG("first-person depth in the world's encoding: %s%s", g_fp_depth_scale ? "on" : "off (LB_FP_DEPTH_SCALE=0)",
            g_fp_depth_scale_off.empty() ? "" : " (off on the LB_FP_DEPTH_SCALE=off@ frames)");
    }
    fp_depth_scale_forget();  // a new device: shaders made for the old one are gone
    flame_forget();
    if (!g_d3d_fp) return;
    d3d_fp_target(d);
}

// At Present: a new frame.
static void fp_present(void) {
    if (!g_d3d_fp) return;
    g_fp_frame.late = g_fp_frame.proj = false;
    fpd_update();
    g_fp_frame = FpFrame();
}

// LB_SHOT=F[,F...]: write the backbuffer about to be presented on those
// frames to <save>/shot-<frame>.bmp. Off unless set; for headless verification
// where no screen capture permission exists.
// With LB_SHOT, the scene's depth target of the same frame goes to <save>/depth-<frame>.f32: width and height
// as two uint32, then rows of float32 exactly as the game wrote them. Input for trying depth-based stereo off
// the headset (docs/perf/IMMERSIVE_OPTIONS.md).
IDirect3DSurface9 *d3d_scene_depth_target(void);
void d3d_scene_depth_reset(void);
#if defined(__APPLE__)
extern "C" void dxvk_present_tap_set_depth(void *surface);  // DXVK present tap (dxvk_present_tap.h)
extern "C" long dxvk_stereo_get_render_target_data_layer(void *, void *, void *, unsigned);  // dxvk_stereo.h
extern "C" int dxvk_stereo_surface_layers(void *);
#endif

#if defined(__APPLE__)
/* Whether a menu is up (TESV 1.9.32.0.8): the menu manager singleton's menu stack count (+0x9C; 1 is the HUD) and
 * its count of open menus that pause the game (+0xC8). With a menu up the immersive screen gets no depth and
 * shows the frame flat, so menus and their text aren't bent by the scene behind them. Changes are logged with
 * both counts, since only the main menu, console and pause menu were checked. */
static bool menu_open(void) {
    uint32_t mm = M32(0x12E3548);
    if (mm < 0x10000) return false;
    uint32_t open_menus = M32(mm + 0x9C), pause_menus = M32(mm + 0xC8);
    bool open = pause_menus != 0 || open_menus > 1;
    static uint64_t last = ~0ull;
    uint64_t now = ((uint64_t)open_menus << 32) | pause_menus;
    if (now != last) {
        last = now;
        fprintf(stderr, "menus: %u open, %u pausing -> screen %s\n", open_menus, pause_menus, open ? "flat" : "depth");
    }
    return open;
}
extern "C" int skyrim_menu_open(void) { return menu_open() ? 1 : 0; }
#endif

// tag: the file name after "depth-" / "shot-" (the frame number, plus the eye for stereo captures).
static void shot_depth(IDirect3DDevice9 *d, const char *tag) {
    IDirect3DSurface9 *depth = d3d_scene_depth_target(), *copy = nullptr;
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT locked;
    if (!depth) { LOG("LB_SHOT frame %d: no scene depth target seen", g_frame); return; }
    HRESULT hr = depth->GetDesc(&desc);
    if (SUCCEEDED(hr)) hr = d->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &copy, nullptr);
    if (SUCCEEDED(hr)) hr = d->GetRenderTargetData(depth, copy);
    if (SUCCEEDED(hr)) hr = copy->LockRect(&locked, nullptr, D3DLOCK_READONLY);
    if (SUCCEEDED(hr)) {
        char path[1100];
        snprintf(path, sizeof path, "%s/depth-%s.f32", g_save_dir, tag);
        FILE *out = fopen(path, "wb");
        if (out) {
            uint32_t size[2] = {desc.Width, desc.Height};
            fwrite(size, 4, 2, out);
            for (uint32_t y = 0; y < desc.Height; y++) fwrite((const uint8_t *)locked.pBits + (size_t)y * locked.Pitch, 4, desc.Width, out);
            fclose(out);
        }
        copy->UnlockRect();
        LOG("LB_SHOT frame %d depth %ux%u -> %s", g_frame, desc.Width, desc.Height, out ? path : "(open failed)");
#if defined(__APPLE__)
        // Single-pass stereo (LB_STEREO_MULTIVIEW): the second eye's depth, from layer 1, beside it.
        if (dxvk_stereo_surface_layers(depth) == 2 && SUCCEEDED((HRESULT)dxvk_stereo_get_render_target_data_layer(d, depth, copy, 1))
         && SUCCEEDED(copy->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
            snprintf(path, sizeof path, "%s/depth-%s-layer1.f32", g_save_dir, tag);
            FILE *out1 = fopen(path, "wb");
            if (out1) {
                uint32_t size[2] = {desc.Width, desc.Height};
                fwrite(size, 4, 2, out1);
                for (uint32_t y = 0; y < desc.Height; y++) fwrite((const uint8_t *)locked.pBits + (size_t)y * locked.Pitch, 4, desc.Width, out1);
                fclose(out1);
            }
            copy->UnlockRect();
            LOG("LB_SHOT frame %d depth layer 1 -> %s", g_frame, out1 ? path : "(open failed)");
        }
#endif
    } else {
        LOG("LB_SHOT frame %d depth failed: hr %08x", g_frame, (unsigned)hr);
    }
    if (copy) copy->Release();
}

static void shot_write(IDirect3DDevice9 *d, const char *tag, bool depth);

// Whether LB_SHOT names this frame.
static bool shot_frame_wanted(int frame) {
    static int frames[16], count = -1;
    if (count < 0) {
        count = 0;
        const char *e = getenv("LB_SHOT");
        while (e && *e && count < 16) {
            frames[count++] = atoi(e);
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    for (int i = 0; i < count; i++) if (frames[i] == frame) return true;
    return false;
}

// LB_STEREO_ALTERNATE with LB_STEREO_EYE_UNITS set (Apple only): the stereo section below then names LB_SHOT's
// files by eye, so the plain shot is skipped. Read once.
static bool stereo_alternate_env(void) {
#if defined(__APPLE__)
    static const bool on = [] {
        const char *a = getenv("LB_STEREO_ALTERNATE"), *d = getenv("LB_STEREO_EYE_UNITS");
        return a && atoi(a) != 0 && d && atof(d) != 0;
    }();
    return on;
#else
    return false;
#endif
}

static void shot_before_present(IDirect3DDevice9 *d) {
    if (!shot_frame_wanted(g_frame) || stereo_alternate_env()) return;
    char tag[32];
    snprintf(tag, sizeof tag, "%05d", g_frame);
    shot_write(d, tag, true);
}

// The back buffer about to be presented to <save>/shot-<tag>.bmp, and with depth the scene's depth target to
// <save>/depth-<tag>.f32.
static void shot_write_layer(IDirect3DDevice9 *d, const char *tag, bool depth, unsigned layer);
static void shot_write(IDirect3DDevice9 *d, const char *tag, bool depth) {
    shot_write_layer(d, tag, depth, 0);
#if defined(__APPLE__)
    // Stereo back buffer (LB_STEREO_PRESENT): eye 2's picture as shot-<tag>-layer1.bmp
    IDirect3DSurface9 *back = nullptr;
    if (SUCCEEDED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) && back) {
        const bool two = dxvk_stereo_surface_layers(back) == 2;
        back->Release();
        if (two) shot_write_layer(d, tag, false, 1);
    }
#endif
}
static void shot_write_layer(IDirect3DDevice9 *d, const char *tag, bool depth, unsigned layer) {
    if (depth) shot_depth(d, tag);
    IDirect3DSurface9 *back = nullptr, *copy = nullptr;
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT locked;
    HRESULT hr = d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back);
    if (SUCCEEDED(hr)) hr = back->GetDesc(&desc);
    if (SUCCEEDED(hr) && desc.Format != D3DFMT_X8R8G8B8 && desc.Format != D3DFMT_A8R8G8B8) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = d->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &copy, nullptr);
#if defined(__APPLE__)
    if (SUCCEEDED(hr)) hr = layer ? (HRESULT)dxvk_stereo_get_render_target_data_layer(d, back, copy, layer) : d->GetRenderTargetData(back, copy);
#else
    if (SUCCEEDED(hr)) hr = d->GetRenderTargetData(back, copy);
#endif
    if (SUCCEEDED(hr)) hr = copy->LockRect(&locked, nullptr, D3DLOCK_READONLY);
    if (SUCCEEDED(hr)) {
        char path[1100];
        if (layer) snprintf(path, sizeof path, "%s/shot-%s-layer%u.bmp", g_save_dir, tag, layer);
        else snprintf(path, sizeof path, "%s/shot-%s.bmp", g_save_dir, tag);
        FILE *out = fopen(path, "wb");
        uint32_t w = desc.Width, h = desc.Height, row = (w * 3 + 3) & ~3u, size = 54 + row * h;
        uint8_t header[54] = {'B', 'M'};
        auto put = [&](int at, uint32_t v) { memcpy(header + at, &v, 4); };
        put(2, size); put(10, 54); put(14, 40); put(18, w); put(22, h);
        header[26] = 1; header[28] = 24; put(34, row * h);
        if (out) {
            fwrite(header, 1, 54, out);
            std::vector<uint8_t> line(row, 0);
            for (uint32_t y = h; y-- > 0;) {  // BMP rows run bottom-up
                const uint8_t *src = (const uint8_t *)locked.pBits + (size_t)y * locked.Pitch;
                for (uint32_t x = 0; x < w; x++) memcpy(&line[x * 3], src + x * 4, 3);  // BGRX -> BGR
                fwrite(line.data(), 1, row, out);
            }
            fclose(out);
        }
        copy->UnlockRect();
        LOG("LB_SHOT frame %d %ux%u -> %s", g_frame, w, h, out ? path : "(open failed)");
    } else {
        LOG("LB_SHOT frame %d failed: hr %08x", g_frame, (unsigned)hr);
    }
    if (copy) copy->Release();
    if (back) back->Release();
}

#if defined(__APPLE__)
// Skyrim's physics and scripts assume at most 60 fps. DXVK's d3d9.maxFrameRate
// sleeps while holding the D3D9 device lock, which stalled Skyrim's main-thread
// loading behind the loading-screen thread's presents; pace here instead, after
// Present has returned and no DXVK lock is held. LB_MAX_FPS overrides, 0 = off.
//
// Display ticks: in immersive play the visionOS compositor calls skyrim_display_tick() once per display refresh,
// right after taking the newest finished game frame. While ticks arrive and the frame rate asked for is the refresh
// rate divided by a whole number (LB_MAX_FPS=45 at 90 Hz: every second refresh), the game is released on those
// ticks instead of by its own clock. Each frame then starts at the same point of the display's cycle, and one that
// is finished in time is shown for exactly that many refreshes, rather than sometimes one and sometimes three as
// two unsynchronised clocks drift past each other. A frame that runs late is released at once, and counting
// restarts from its tick.
static std::mutex g_tick_lock;
static std::condition_variable g_tick_cv;
static uint64_t g_ticks;
static int64_t g_tick_ns, g_tick_period_ns;

static int64_t pace_now_ns(void) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

extern "C" void skyrim_display_tick(void) {
    const int64_t now = pace_now_ns();
    {
        std::lock_guard<std::mutex> guard(g_tick_lock);
        const int64_t gap = now - g_tick_ns;
        if (g_tick_ns && gap > 0 && gap < 50000000)
            g_tick_period_ns = g_tick_period_ns ? (g_tick_period_ns * 15 + gap) / 16 : gap;
        g_tick_ns = now;
        g_ticks++;
    }
    g_tick_cv.notify_all();
}

// Refreshes per game frame when pacing on display ticks, else 0 (no recent ticks, or no whole-number ratio).
// N refreshes may be up to 15% longer than the interval asked for (a lower frame rate), but not shorter beyond
// clock noise, so LB_MAX_FPS stays a maximum: 45 at 96 Hz stays on the timer instead of running at 48.
static int ticks_per_frame(int64_t interval_ns, int64_t now) {
    if (!g_tick_period_ns || now - g_tick_ns > 100000000) return 0;
    const double ratio = (double)interval_ns / (double)g_tick_period_ns;
    const long n = std::lround(ratio);
    return n >= 1 && ratio - (double)n < 0.02 * (double)n && (double)n - ratio < 0.15 ? (int)n : 0;
}

static void pace_present(void) {
    static std::mutex lock;
    static int64_t interval_ns = -1, next_ns = 0;
    static uint64_t released_tick;
    static int last_mode = -1;
    int64_t wait_ns;
    {
        std::unique_lock<std::mutex> guard(lock);
        if (interval_ns < 0) {
            const char *e = getenv("LB_MAX_FPS");
#if defined(__APPLE__) && defined(TARGET_OS_VISION) && TARGET_OS_VISION
            // Apple Vision Pro: 45 fps on every second 90 Hz refresh (display ticks); the compositor reprojects
            // each frame to the head pose of both refreshes. The budget per game frame is then 22 ms, room for
            // both eyes. LB_MAX_FPS overrides (60, 90, 0 = off).
            int fps = e ? atoi(e) : 45;
#else
            int fps = e ? atoi(e) : 60;
#endif
            interval_ns = fps > 0 ? 1000000000ll / fps : 0;
            LOG("present pacing: %s %d fps (LB_MAX_FPS)", fps > 0 ? "at most" : "off,", fps > 0 ? fps : 0);
        }
        if (!interval_ns) return;
        const int64_t now = pace_now_ns();
        std::unique_lock<std::mutex> ticks(g_tick_lock);
        const int per = ticks_per_frame(interval_ns, now);
        if (per != last_mode) {
            if (per) LOG("present pacing: on display ticks, every %d refreshes", per);
            else if (last_mode > 0) LOG("present pacing: display ticks stopped, back to the timer");
            last_mode = per;
            released_tick = g_ticks;
        }
        if (per) {
            const uint64_t target = released_tick + (uint64_t)per;
            next_ns = 0;
            guard.unlock();  // only the tick lock is held while waiting
            if (g_ticks < target) {
                const auto before = std::chrono::steady_clock::now();
                // The deadline covers a compositor that stops ticking mid-wait.
                g_tick_cv.wait_for(ticks, std::chrono::nanoseconds((per + 2) * g_tick_period_ns),
                                   [&] { return g_ticks >= target; });
                platform_present_slept(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count());
            }
            const uint64_t now_tick = g_ticks;
            ticks.unlock();
            guard.lock();
            released_tick = now_tick;
            return;
        }
        ticks.unlock();
        const int64_t slot = next_ns > now ? next_ns : now;  // no catch-up bursts after stalls
        next_ns = slot + interval_ns;
        wait_ns = slot - now;
    }
    if (wait_ns > 0) {
        const auto before = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::nanoseconds(wait_ns));
        platform_present_slept(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count());
    }
}
#else
static void pace_present(void) {}
#endif

/* The game's main world camera as it was last set up (TESV 1.9.32.0.8; docs/VISION_PRO_PLAN.md, "Game camera
 * addresses"): NiCamera W = *(*(0x1B2E8BC)+0xB8); world rotation +0x54 (3x3, row-major), translation +0x78,
 * frustum tangents l r t b +0xE8, near/far +0xF8. Read at Present, i.e. for the frame being shown. */
struct GameCamera { float rot[9], pos[3], frustum[6]; };  /* 18 floats */
static bool game_camera_read(GameCamera *out) {
    uint32_t root = M32(0x1B2E8BC);
    if (root < 0x10000) return false;
    uint32_t w = M32(root + 0xB8);
    if (w < 0x10000) return false;
    memcpy(out->rot, MEM + w + 0x54, sizeof out->rot);
    memcpy(out->pos, MEM + w + 0x78, sizeof out->pos);
    memcpy(out->frustum, MEM + w + 0xE8, sizeof out->frustum);
    return true;
}

/* LB_D3DTRACE: the world camera's frustum (tangents l r t b, near, far) and the PlayerCamera FOVs, at a call that
 * may start a pass (Clear), and whenever they change between two traced calls. */
static float g_trace_cam[8];
void d3d_trace_camera(const char *why) {
    float v[8] = {};
    uint32_t root = M32(0x1B2E8BC), w = root >= 0x10000 ? M32(root + 0xB8) : 0, pc = M32(0x12E7288);
    if (w >= 0x10000) memcpy(v, MEM + w + 0xE8, 24);
    if (pc >= 0x10000) { memcpy(v + 6, MEM + pc + 0xAC, 4); memcpy(v + 7, MEM + pc + 0xB0, 4); }
    memcpy(g_trace_cam, v, sizeof v);
    fprintf(stderr, "D3D %d camera(%s) l %.4f r %.4f t %.4f b %.4f near %.3f far %.0f fov %.1f/%.1f\n", g_frame, why,
            v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
}
static void trace_camera_changed(void) {
    float v[8] = {};
    uint32_t root = M32(0x1B2E8BC), w = root >= 0x10000 ? M32(root + 0xB8) : 0, pc = M32(0x12E7288);
    if (w >= 0x10000) memcpy(v, MEM + w + 0xE8, 24);
    if (pc >= 0x10000) { memcpy(v + 6, MEM + pc + 0xAC, 4); memcpy(v + 7, MEM + pc + 0xB0, 4); }
    if (memcmp(v, g_trace_cam, sizeof v)) d3d_trace_camera("changed");
}

/* The camera of the frame being presented, for the immersive compositor (ipad/immersive_bridge.mm reads it from
 * the present tap's callback, which runs inside Present on this thread). */
static GameCamera g_frame_camera;
static bool g_frame_camera_valid;
extern "C" int skyrim_frame_camera(float out[18]) {
    if (!g_frame_camera_valid) return 0;
    memcpy(out, &g_frame_camera, sizeof g_frame_camera);
    return 1;
}

/* The eye of the frame being presented, filled at Present from the shift that frame was actually drawn with:
 * -1 left, +1 right, 0 centre (no shift: stereo off, a centre frame, a menu, no camera). k_out, if given, gets the
 * clip-space shift k (DXVK pos.x -= k) applied to that frame. */
static int g_frame_eye;
static float g_frame_eye_k;
extern "C" int skyrim_frame_eye(float *k_out) {
    if (k_out) *k_out = g_frame_eye_k;
    return g_frame_eye;
}

/* The number of the frame being presented, as LB_SHOT numbers it (ipad/tap_shot.mm reads it from the present tap). */
extern "C" int skyrim_present_frame(void) { return g_frame; }

/* LB_FOV: the game's field of view in degrees at its 4:3 reference (65 by default, about 81 degrees across at
 * 16:9), written to PlayerCamera worldFOV (+0xAC) and firstPersonFOV (+0xB0) as the console's fov command
 * does. Head tracking wants it wider than the headset shows.
 *
 * Eye views (LB_EYE_VIEWS=1): the compositor asks for the half-extents (tangents) the game's frustum must reach so
 * both eyes' whole frusta, plus its margin, fit inside it (skyrim_eye_fov_request). With LB_FOV unset or
 * LB_FOV=eyes, the field of view is set from that and the back buffer's aspect: the game's vertical tangent is
 * 0.75 tan(fov/2) and its horizontal one that times the aspect, so tan(fov/2) = max(y, x / aspect) / 0.75. A number
 * in LB_FOV always wins. Without eye views no request is made and nothing changes. Eye views only take effect with
 * live single-pass stereo, so without it (LB_STEREO_MULTIVIEW unset, or DXVK rendering mono) the request is
 * ignored and the game keeps its own field of view. */
static std::atomic<float> g_eye_fov_x{0}, g_eye_fov_y{0};
#if defined(__APPLE__)
static bool stereo_live_multiview(void);
#endif
extern "C" void skyrim_eye_fov_request(float tan_x, float tan_y) {
    g_eye_fov_x = tan_x;
    g_eye_fov_y = tan_y;
}
static void game_fov_apply(void) {
    static float fov = -1;
    static bool from_eyes;
    if (fov < 0) {
        const char *e = getenv("LB_FOV");
        from_eyes = !e || !strcmp(e, "eyes");
        fov = e && !from_eyes ? (float)atof(e) : 0;
    }
    float use = fov;
    if (from_eyes) {
        static float last;
        float x = g_eye_fov_x, y = g_eye_fov_y;
#if defined(__APPLE__)
        if (x > 0 && y > 0 && !stereo_live_multiview()) {
            static bool logged;
            if (!logged) LOG("eye views: no live single-pass stereo; the game keeps its field of view");
            logged = true;
            x = y = 0;
        }
#endif
        if (x > 0 && y > 0 && g_bb_w && g_bb_h) {
            const float t = fmaxf(y, x * (float)g_bb_h / (float)g_bb_w) / 0.75f;
            use = fminf(2.0f * atanf(t) * 57.29578f, 150.0f);
            if (fabsf(use - last) > 0.5f) {
                LOG("eye views: game field of view %.1f degrees (4:3 reference) to cover the eyes: tangents %.3f x %.3f, "
                    "back buffer %ux%u", use, x, y, g_bb_w, g_bb_h);
                last = use;
            }
        } else if (last > 0) {
            use = last;  // keep it through menus and lost tracking, when the compositor stops asking
        }
    }
    uint32_t pc = M32(0x12E7288);
    if (use <= 0 || pc < 0x10000) return;
    memcpy(MEM + pc + 0xAC, &use, 4);
    memcpy(MEM + pc + 0xB0, &use, 4);
}

/* LB_CAMLOG=N: log the world camera every N frames (to check the layout above). */
static void camera_log(void) {
    static int every = -1;
    if (every < 0) every = getenv("LB_CAMLOG") ? atoi(getenv("LB_CAMLOG")) : 0;
    if (every <= 0 || g_frame % every) return;
    GameCamera cam;
    if (!game_camera_read(&cam)) { fprintf(stderr, "cam %d: none\n", g_frame); return; }
    const float *r = cam.rot, *f = cam.frustum;
    uint32_t pc = M32(0x12E7288);
    float fov = 0, fov1 = 0;
    if (pc >= 0x10000) { memcpy(&fov, MEM + pc + 0xAC, 4); memcpy(&fov1, MEM + pc + 0xB0, 4); }
    fprintf(stderr, "cam %d: rot [%.3f %.3f %.3f | %.3f %.3f %.3f | %.3f %.3f %.3f] pos %.1f %.1f %.1f "
            "frustum l %.3f r %.3f t %.3f b %.3f near %.2f far %.0f fov %.1f/%.1f\n", g_frame,
            r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], cam.pos[0], cam.pos[1], cam.pos[2],
            f[0], f[1], f[2], f[3], f[4], f[5], fov, fov1);
}

#if defined(__APPLE__)
/* True two-eye stereo captures (experiment, Mac): render chosen frames from a camera moved sideways, to compare
 * with the compositor's depth reprojection (tools/stereo_capture.py, tools/stereo_compare.py).
 *
 *   LB_STEREO_EYE_UNITS=d   half the eye separation in game units (2.24 = 32 mm at 70 units per metre). Also
 *                           what turns the shader code on inside DXVK (dxvk_stereo.h), so it must be set at launch.
 *   LB_STEREO_FRAMES=list   comma-separated items F, A-B or A-B:S (groups starting at A, A+S, ... up to B; S
 *                           defaults to, and is at least, the group's length). Each base F starts a group of frames,
 *                           each drawn one way and written as <save>/shot-F-<slot>.bmp with stereo-F-<slot>.txt (the
 *                           eye shift and camera used) and, for some, depth-F-<slot>.f32. By default a triplet:
 *                             L  frame F, the left eye     R  F+1, the right eye     C  F+2, the centre (+ depth)
 *   LB_STEREO_PASSES=firstperson
 *                           L and R shift only the first-person draws (d3d_first_person: the mask, prepass and late
 *                           pass, every kind), with no shift for the rest of the frame: hands, weapon and spell
 *                           effect truly per eye over the centre eye's world (twcclegg/skyrim-apple#23 chunk 1.2).
 *                           L and R then write depth too. DXVK reads the same variable: any value but size or all
 *                           keeps its default pass rule (viewports of the back buffer's aspect), which the
 *                           first-person draws meet, the 960x540 mask pass included. The mask is shifted with the
 *                           rest because it is sampled at the hands' screen position when the late pass lights them:
 *                           left at the centre position, the shifted hands would read the world's shadow there.
 *   LB_STEREO_HYBRID=1      each group is six frames of one game moment, for judging the first-person hybrid
 *                           against full true stereo and reprojection (tools/stereo_compare.py --hybrid):
 *                             L, R, C   as above (C with depth)
 *                             FL, FR    the left and right eye on first-person draws only, as with
 *                                       LB_STEREO_PASSES=firstperson (with depth)
 *                             W         the centre with every first-person draw skipped: the world alone (+ depth)
 *                           The game clock is held for the group (as LB_VR180 does: 1 us per frame), so animation,
 *                           effects and eye adaptation should not move between the six frames.
 *   LB_STEREO_HOLD=1        hold the game clock over plain triplets too.
 *
 *   LB_STEREO_ALTERNATE=1   continuous mode for measuring and judging, instead of LB_STEREO_FRAMES (which is then
 *                           ignored): frames render from the left eye when their number is even and from the right
 *                           eye when odd, all the time, with no screenshots. While a menu is open the shift is 0.
 *                           skyrim_frame_eye() reports the eye and shift of the frame being presented. LB_SHOT=F,...
 *                           then writes shot-<base>-<L|R>.bmp, depth-<base>-<L|R>.f32 and stereo-<base>-<L|R>.txt
 *                           per listed frame, base being the even frame of the pair (LB_SHOT=F,F+1 with F even
 *                           gives the L/R pair). tools/stereo_compare.py --shots --base F also needs the centre
 *                           frame: LB_STEREO_CENTRE=F+2 (comma-separated list) renders that frame with no shift as
 *                           eye C (base = frame - 2), so LB_SHOT=F,F+1,F+2 gives a complete triplet.
 *
 * The left eye sits at view-space x = -d. Seen from there a point at view x is at x + d, so its clip x grows by
 * P00*d: it moves right on screen. DXVK applies pos.x -= k, so k = P00 * e with e = -d for the left eye (k < 0,
 * clip x grows) and e = +d for the right eye. P00 = 2 / (tan_right - tan_left) from the world camera's frustum
 * tangents (equal to 1 / tan_right for the game's symmetric frustum). The first-person camera has the same field
 * of view (65, docs/perf/LOG.md 2026-11-14), so the same k is right for its draws.
 *
 * The shift for frame N+1 is set right after frame N's Present returns, so the whole of frame N+1, from its
 * first draw, renders from one eye; on first-person-only frames it is switched on and off as the first-person flag
 * changes (stereo_fp_changed), between draws on the thread making the device calls, which DXVK picks up at the next
 * draw. Without LB_STEREO_EYE_UNITS nothing changes, in DXVK either; with it but no LB_STEREO_FRAMES, the shaders
 * carry the shift with k = 0. */
extern "C" void dxvk_stereo_set_clip_shift(float k);  // DXVK (dxvk_stereo.h)
extern "C" void dxvk_stereo_set_view_clip_matrices(const float view0[16], const float view1[16]);

/* Per-eye clip matrices for live single-pass stereo (stage 1 of rendering into the headset's own eye views).
 * Each eye renders the game's scene through its own camera: M = P_eye * V_eye_from_game * inverse(P_game), in
 * column-vector form on D3D clip space (x right, y up, z 0..w, w = view z), applied by DXVK to every perspective
 * vertex of the main passes. View space is the game camera's (x right, y up, z forward, game units).
 *   - P_game: from the game camera's frustum tangents (l r t b at unit distance), near and far.
 *   - P_eye: from the eye's own tangents with the game's near and far (the eye's view of the same scene).
 *   - V_eye_from_game: the eye's pose in the game camera's view space, inverted.
 * skyrim_stereo_set_eyes gives the eyes (from the headset compositor); LB_STEREO_MATRIX=1 on the Mac uses the
 * game's own frustum and +-LB_STEREO_EYE_UNITS sideways, which must equal the plain offset path exactly. */
struct StereoEyes {
    bool set = false;
    float tangents[2][4];     // l r t b per eye, at unit distance
    float eye_pose[2][16];  // column-major, metres, visionOS head space (x right, y up, z back)
    float units_per_metre = 70.0f;
};
static StereoEyes g_stereo_eyes;
static std::mutex g_stereo_eyes_lock;
/* The eyes the frame being drawn was rendered with (set with its matrices after the previous Present), and those of
 * the frame being presented, which the immersive compositor reads through skyrim_frame_eyes from inside Present. */
static StereoEyes g_eyes_drawing, g_eyes_presented;
static std::atomic<bool> g_eyes_given{false};  // g_stereo_eyes.set, for readers outside the lock
/* The eye frusta (l r t b) and eye poses (column-major, metres, head space) this Present's frame was rendered with;
 * 0 when it was not rendered into eye views. Called from the present tap, inside Present. */
extern "C" int skyrim_frame_eyes(float tangents[8], float eye_pose[32]) {
    std::lock_guard<std::mutex> hold(g_stereo_eyes_lock);
    if (!g_eyes_presented.set) return 0;
    memcpy(tangents, g_eyes_presented.tangents, sizeof g_eyes_presented.tangents);
    memcpy(eye_pose, g_eyes_presented.eye_pose, sizeof g_eyes_presented.eye_pose);
    return 1;
}
extern "C" void skyrim_stereo_set_eyes(const float tangents[8], const float eye_pose[32], float units_per_metre) {
    std::lock_guard<std::mutex> hold(g_stereo_eyes_lock);
    memcpy(g_stereo_eyes.tangents, tangents, sizeof g_stereo_eyes.tangents);
    memcpy(g_stereo_eyes.eye_pose, eye_pose, sizeof g_stereo_eyes.eye_pose);
    if (units_per_metre > 0) g_stereo_eyes.units_per_metre = units_per_metre;
    g_stereo_eyes.set = true;
    g_eyes_given = true;
}
/* The compositor stops giving eyes (tracking lost, the immersive space closed): back to the game's own frustum. */
extern "C" void skyrim_stereo_clear_eyes(void) {
    std::lock_guard<std::mutex> hold(g_stereo_eyes_lock);
    g_stereo_eyes.set = false;
    g_eyes_given = false;
}

// Column-major 4x4 helpers (m[c * 4 + r]).
static void mat_mul(float out[16], const float a[16], const float b[16]) {
    float t[16];
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            float v = 0;
            for (int k = 0; k < 4; k++) v += a[k * 4 + r] * b[c * 4 + k];
            t[c * 4 + r] = v;
        }
    memcpy(out, t, sizeof t);
}
// D3D perspective projection, column-vector form: x_c = (2x - (r+l)z)/(r-l), y_c = (2y - (t+b)z)/(t-b),
// z_c = f/(f-n) z - n f/(f-n), w_c = z.
static void proj_d3d(float m[16], float l, float r, float t, float b, float n, float f) {
    memset(m, 0, 16 * sizeof(float));
    m[0] = 2.0f / (r - l);
    m[5] = 2.0f / (t - b);
    m[8] = -(r + l) / (r - l);
    m[9] = -(t + b) / (t - b);
    m[10] = f / (f - n);
    m[11] = 1.0f;
    m[14] = -n * f / (f - n);
}
// Its inverse (exact for the form above).
static void proj_d3d_inverse(float m[16], float l, float r, float t, float b, float n, float f) {
    memset(m, 0, 16 * sizeof(float));
    const float a = f / (f - n), c = -n * f / (f - n);
    m[0] = (r - l) / 2.0f;
    m[5] = (t - b) / 2.0f;
    m[12] = (r + l) / 2.0f;   // x = (x_c (r-l)/2 + w (r+l)/2) ...
    m[13] = (t + b) / 2.0f;
    m[14] = 1.0f;             // z = w_c
    m[11] = 1.0f / c;         // w = (z_c - a w_c) / c
    m[15] = -a / c;
}
/* The two eyes' clip matrices for the game camera `cam`. Returns false without eyes. */
static bool stereo_eye_matrices(const GameCamera &cam, float d_units, const StereoEyes &eyes, float out[2][16],
                                float near_override = 0, float far_scale = 1) {
    const float l = cam.frustum[0], r = cam.frustum[1], t = cam.frustum[2], b = cam.frustum[3];
    const float n = near_override > 0 ? near_override : cam.frustum[4], f = cam.frustum[5];
    if (!(r > l) || !(t > b) || !(n > 0) || !(f > n)) return false;
    float inv_game[16];
    proj_d3d_inverse(inv_game, l, r, t, b, n, f);
    for (int e = 0; e < 2; e++) {
        float p_eye[16], view[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        if (eyes.set) {
            const float *tg = eyes.tangents[e];
            proj_d3d(p_eye, tg[0], tg[1], tg[2], tg[3], n, f * far_scale);
            // Eye pose in head space (visionOS: z back) -> game view space (z forward), in game units: flip z.
            const float *h = eyes.eye_pose[e];
            float pose[16];
            for (int c = 0; c < 4; c++)
                for (int rr = 0; rr < 4; rr++) {
                    float v = h[c * 4 + rr];
                    if ((rr == 2) != (c == 2)) v = -v;  // conjugate by diag(1,1,-1,1)
                    pose[c * 4 + rr] = v;
                }
            pose[12] *= eyes.units_per_metre; pose[13] *= eyes.units_per_metre; pose[14] *= eyes.units_per_metre;
            // view = inverse(pose) for a rigid pose: R^T and -R^T p
            for (int c = 0; c < 3; c++)
                for (int rr = 0; rr < 3; rr++) view[c * 4 + rr] = pose[rr * 4 + c];
            for (int rr = 0; rr < 3; rr++)
                view[12 + rr] = -(view[0 * 4 + rr] * pose[12] + view[1 * 4 + rr] * pose[13] + view[2 * 4 + rr] * pose[14]);
        } else {
            proj_d3d(p_eye, l, r, t, b, n, f);
            view[12] = e == 0 ? d_units : -d_units;  // left eye at x = -d: view x' = x + d
        }
        float m[16];
        mat_mul(m, view, inv_game);
        mat_mul(out[e], p_eye, m);
    }
    return true;
}
/* The live matrices for the next frame: the world's, and the first-person draws' (their projection has its own
 * near plane, 5 against the world's 15: with the world's inverse their eye offset would come out a third of what it
 * should be). stereo_fp_changed switches between them as the first-person draws start and end. */
static float g_live_m_world[2][16], g_live_m_fp[2][16];
static bool g_live_m_valid, g_live_m_fp_valid;
static bool stereo_matrix_mode(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LB_STEREO_MATRIX"); on = e && !strcmp(e, "1"); }
    return on == 1 || g_eyes_given;
}
extern "C" void dxvk_stereo_set_clip_offset(float x, float y, float z, float w);
extern "C" int dxvk_stereo_enabled(void);
extern "C" volatile int g_fake_clock_on;  // kernel32.c (rt_game_ns)
extern "C" volatile uint64_t g_fake_clock_ns;
extern "C" uint64_t rt_game_ns(void);

struct StereoSlot {
    const char *tag;  // file name part after the base frame
    char eye;         // 'L', 'R' or 'C'
    bool fp_only;     // the shift on first-person draws only
    bool skip_fp;     // no first-person draws at all
    bool depth;       // also write the scene's depth target
};
static const StereoSlot k_triplet[] = {
    {"L", 'L', false, false, false}, {"R", 'R', false, false, false}, {"C", 'C', false, false, true}};
static const StereoSlot k_triplet_fp[] = {
    {"L", 'L', true, false, true}, {"R", 'R', true, false, true}, {"C", 'C', false, false, true}};
static const StereoSlot k_hybrid[] = {
    {"L", 'L', false, false, false}, {"R", 'R', false, false, false}, {"C", 'C', false, false, true},
    {"FL", 'L', true, false, true},  {"FR", 'R', true, false, true},  {"W", 'C', false, true, true}};

struct StereoState {
    bool init = false, on = false, alternate = false;
    float d = 0;
    std::vector<int> bases;
    const StereoSlot *slots = k_triplet;
    int group = 3;              // frames per group
    bool hold = false;          // hold the game clock over each group
    uint64_t hold_t0 = 0;       // the held clock's start
    bool holding = false;
    float k_applied = 0;        // the shift the frame being presented was drawn with (first-person draws only on
    bool fp_only = false;       //   fp_only frames)
    bool skip_fp = false;       // the frame being drawn skips its first-person draws
    std::vector<int> centres;   // alternate mode: frames rendered unshifted (LB_STEREO_CENTRE)
    int eye_applied = 0;        // -1/0/+1: the eye the frame being presented was drawn from
    GameCamera cam_applied{};   // the camera k_applied was computed from
    bool cam_applied_valid = false;
};
static StereoState g_stereo;
static bool stereo_live_multiview(void);
static IDirect3DDevice9 *g_stereo_device;  // the presenting device, set before stereo_init

static void stereo_init(void) {
    StereoState &st = g_stereo;
    st.init = true;
    const char *d = getenv("LB_STEREO_EYE_UNITS"), *f = getenv("LB_STEREO_FRAMES");
    const char *alt = getenv("LB_STEREO_ALTERNATE"), *cen = getenv("LB_STEREO_CENTRE");
    st.alternate = alt && atoi(alt) != 0;
    if (!d || atof(d) == 0) return;
    if (st.alternate) {
        st.d = (float)fabs(atof(d));
        for (const char *e = cen; e && *e;) {
            int a = 0;
            if (sscanf(e, "%d", &a) == 1 && st.centres.size() < 256) st.centres.push_back(a);
            e = strchr(e, ',');
            if (e) e++;
        }
        st.on = true;
        LOG("stereo alternate: left eye on even frames, right on odd, eye separation %.3f units (half %.3f each "
            "side), %zu centre frames, DXVK shader shift %s", 2 * st.d, st.d, st.centres.size(),
            dxvk_stereo_enabled() ? "on" : "OFF (LB_STEREO_EYE_UNITS must be set at launch)");
        return;
    }
    if (!d || atof(d) == 0) return;
    if (!f || !*f) {
        // No capture frames: live single-pass stereo (LB_STEREO_MULTIVIEW=1) shifts every frame's eyes.
        if (stereo_live_multiview()) {
            st.d = (float)fabs(atof(d));
            st.on = true;
            LOG("stereo: live single-pass stereo, d %.3f units", st.d);
        }
        return;
    }
    st.d = (float)fabs(atof(d));
    const char *passes = getenv("LB_STEREO_PASSES"), *hybrid = getenv("LB_STEREO_HYBRID"),
               *hold = getenv("LB_STEREO_HOLD");
    if (hybrid && atoi(hybrid)) {
        st.slots = k_hybrid;
        st.group = 6;
        st.hold = true;
    } else if (passes && !strcmp(passes, "firstperson")) {
        st.slots = k_triplet_fp;
    }
    if (hold && atoi(hold)) st.hold = true;
    for (const char *e = f; e && *e;) {
        int a = 0, b = 0, step = st.group, n = 0;
        if (sscanf(e, "%d-%d:%d%n", &a, &b, &step, &n) == 3 || sscanf(e, "%d-%d%n", &a, &b, &n) == 2) {
            if (step < st.group) step = st.group;  // groups must not overlap
            for (int x = a; x <= b && st.bases.size() < 256; x += step) st.bases.push_back(x);
        } else if (sscanf(e, "%d", &a) == 1) {
            st.bases.push_back(a);
        }
        e = strchr(e, ',');
        if (e) e++;
    }
    st.on = !st.bases.empty();
    LOG("stereo capture: d %.3f units, %zu groups of %d (%s%s), DXVK shader shift %s", st.d, st.bases.size(),
        st.group, st.slots == k_hybrid ? "hybrid: L R C FL FR W" : st.slots == k_triplet_fp ? "first person only"
                                                                                            : "L R C",
        st.hold ? ", game clock held" : "",
        dxvk_stereo_enabled() ? "on" : "OFF (LB_STEREO_EYE_UNITS must be set at launch)");
}

// Alternate mode (LB_STEREO_ALTERNATE): every frame is one of these, each written with depth when LB_SHOT lists it.
static const StereoSlot k_alt_slots[] = {
    {"L", 'L', false, false, true}, {"R", 'R', false, false, true}, {"C", 'C', false, false, true}};

// The slot frame renders in a stereo group, with the group's base frame and the slot's index; null if none.
static const StereoSlot *stereo_slot(int frame, int *base, int *index = nullptr) {
    if (g_stereo.alternate) {
        if (index) *index = 0;
        for (int c : g_stereo.centres)
            if (frame == c) { *base = c - 2; return &k_alt_slots[2]; }
        if (frame & 1) { *base = frame - 1; return &k_alt_slots[1]; }
        *base = frame;
        return &k_alt_slots[0];
    }
    for (int b : g_stereo.bases) {
        if (frame >= b && frame < b + g_stereo.group) {
            *base = b;
            if (index) *index = frame - b;
            return &g_stereo.slots[frame - b];
        }
    }
    return nullptr;
}

static void stereo_write_info(const char *tag, const StereoSlot &slot, int base) {
    char path[1100];
    snprintf(path, sizeof path, "%s/stereo-%s.txt", g_save_dir, tag);
    FILE *out = fopen(path, "w");
    if (!out) return;
    const StereoState &st = g_stereo;
    const char eye = slot.eye;
    const float *f = st.cam_applied.frustum;
    const float p00 = st.cam_applied_valid && f[1] != f[0] ? 2.0f / (f[1] - f[0]) : 0.0f;
    fprintf(out, "frame %d\nbase %d\neye %c\nslot %s\neye_units %.6f\neye_x %.6f\nclip_shift_k %.9g\np00 %.9g\n",
            g_frame, base, eye, slot.tag, st.d, eye == 'L' ? -st.d : eye == 'R' ? st.d : 0.0f, st.k_applied, p00);
    fprintf(out, "passes %s\nfirst_person_only %d\nfirst_person_skipped %d\nfirst_person_near %.9g\nclock_held %d\n"
            "menu_open %d\n", slot.fp_only ? "firstperson" : getenv("LB_STEREO_PASSES") ? getenv("LB_STEREO_PASSES")
                                                                                         : "screen",
            slot.fp_only ? 1 : 0, slot.skip_fp ? 1 : 0, g_fp_near, st.holding ? 1 : 0, menu_open() ? 1 : 0);
    // The camera the shift came from (read at the previous Present) and the camera at this Present.
    auto put_cam = [&](const char *name, const GameCamera &c, bool valid) {
        if (!valid) { fprintf(out, "%s none\n", name); return; }
        fprintf(out, "%s_frustum_lrtb_near_far %.9g %.9g %.9g %.9g %.9g %.9g\n", name, c.frustum[0], c.frustum[1],
                c.frustum[2], c.frustum[3], c.frustum[4], c.frustum[5]);
        fprintf(out, "%s_rot", name);
        for (float v : c.rot) fprintf(out, " %.9g", v);
        fprintf(out, "\n%s_pos %.9g %.9g %.9g\n", name, c.pos[0], c.pos[1], c.pos[2]);
    };
    put_cam("cam_used", st.cam_applied, st.cam_applied_valid);
    GameCamera now;
    const bool now_valid = game_camera_read(&now);
    put_cam("cam_present", now, now_valid);
    fclose(out);
}

// Before Present: capture the frame if it belongs to a group.
static void stereo_before_present(IDirect3DDevice9 *d) {
    g_stereo_device = d;
    if (!g_stereo.init) stereo_init();
    if (!g_stereo.on) return;
    int base = 0;
    const StereoSlot *slot = stereo_slot(g_frame, &base);
    if (!slot) return;
    if (g_stereo.alternate && !shot_frame_wanted(g_frame)) return;
    char tag[32];
    snprintf(tag, sizeof tag, "%05d-%s", base, slot->tag);
    shot_write(d, tag, slot->depth);
    stereo_write_info(tag, *slot, base);
    LOG("stereo capture: frame %d slot %s k %.6g%s -> shot-%s.bmp", g_frame, slot->tag, g_stereo.k_applied,
        slot->fp_only ? " (first person only)" : slot->skip_fp ? " (no first person)" : "", tag);
}

/* The per-view clip matrices for the draws being made, from the state that decides them: the interface offset on
 * every vertex while stereo_ui_overlay is on; otherwise, with live per-eye matrices, the first person's for
 * first-person draws (through their own projection's inverse) and the world's for the rest; otherwise identity.
 * Everything that changes one of those inputs calls this, so none of them overwrites another's choice. */
static void stereo_apply_frame_matrices(void) {
    static const float identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    if (g_ui_overlay_on) {
        float m[2][16];
        for (int e = 0; e < 2; e++) {
            memcpy(m[e], identity, sizeof identity);
            m[e][12] = -g_ui_k[e][0];
            m[e][13] = -g_ui_k[e][1];
        }
        dxvk_stereo_set_view_clip_matrices(m[0], m[1]);
    } else if (g_live_m_valid) {
        const bool fp = fp_kind() != FP_NONE && g_live_m_fp_valid;
        dxvk_stereo_set_view_clip_matrices(fp ? g_live_m_fp[0] : g_live_m_world[0], fp ? g_live_m_fp[1] : g_live_m_world[1]);
    } else {
        dxvk_stereo_set_view_clip_matrices(identity, identity);
    }
}

// The first-person flag changed (fp_update): on first-person-only frames the shift follows it.
static void stereo_fp_changed(int kind) {
    const StereoState &st = g_stereo;
    if (st.on && st.fp_only) dxvk_stereo_set_clip_shift(kind != FP_NONE ? st.k_applied : 0.0f);
    if (g_live_m_valid) stereo_apply_frame_matrices();  // kind == fp_kind() here
}
static bool stereo_skip_fp(void) { return g_stereo.skip_fp; }

/* Live stereo: interface draws made while the projection set last is the screen blood's camera (overlay_proj, from
 * d3d_passes_projection: perspective with near plane 1, which is neither the world camera's nor the first person's)
 * get the interface's offset on every vertex. Other cameras of the game's own are left alone; each near plane the rule
 * catches is logged once (overlay_log), and LB_PASSES counts the draws (overlay=). DXVK gives that offset only to
 * vertices with w within 1e-5 of 1; the others count as perspective and go through the eyes' matrices, which undo the
 * world camera's projection. The screen blood is drawn so: its quads (pixel shader constants BloodColor, BloodAlpha)
 * and the glint drawn just before them (FlareColor, FlareHDR: the same quads, scaled slightly about the sun's place on
 * the screen) come from a camera with near plane 1, at w = 1.00001. Through the world's inverse they came out at the
 * world camera's near plane, about 20 cm in front of the eyes, and magnified by the game's field of view over the
 * eye's. The interface draws after them in the frame (the HUD) see the same projection, but their vertices are at
 * w = 1, which the matrices leave alone. As matrices: clip x and y move by the offset times w (the same offset on the
 * screen whatever w is), and the perspective shift is off while they draw (stereo_apply_frame_matrices). Off again,
 * the frame's matrices and shift are put back. */
static void stereo_ui_overlay(bool on) {
    g_ui_overlay_on = on;
    stereo_apply_frame_matrices();
    const StereoState &st = g_stereo;
    dxvk_stereo_set_clip_shift(on || (st.fp_only && fp_kind() == FP_NONE) ? 0.0f : st.k_applied);
}

/* LB_STEREO_MULTIVIEW=1 and the device really renders multiview: DXVK falls back to mono when the Vulkan device
 * lacks multiview or layered rendering (the visionOS simulator). Then the eye offset must not be applied either,
 * or the one picture is the left eye's. Decided at the first Present, when the device is known. */
static bool stereo_live_multiview(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LB_STEREO_MULTIVIEW");
        if (!e || strcmp(e, "1")) on = 0;
        else if (!g_stereo_device) return false;
        else {
            on = dxvk_stereo_multiview_enabled(g_stereo_device) ? 1 : 0;
            if (!on) LOG("stereo: LB_STEREO_MULTIVIEW=1 but the device renders mono (see DXVK's log); no eye offset");
        }
    }
    return on == 1;
}

/* Eye views: the sun-shadow mask per eye. The game draws the sun's shadows into a screen-space mask first (the
 * "mask" pass class: an A8R8G8B8 target of the back buffer's size times iShadowMaskQuarter/4, with its own D24S8
 * depth-stencil), through the scene camera, and the main pass reads it at each pixel's screen position. DXVK gives
 * two layers only to back-buffer-sized targets, so below iShadowMaskQuarter=4 the mask is drawn once, through view
 * 0's (the left eye's) matrices, and the right eye reads shadows placed for the left eye's frustum: with the
 * headset's asymmetric eye frusta, a tilted plane near the face. So when a draw of the mask class goes to a one-layer
 * A8R8G8B8 target smaller than the back buffer with a depth-stencil of its own size, both are noted, and at the next
 * Present, if a main or depth pass followed in that frame, given a second layer (dxvk_stereo_make_layered): from the
 * next frame the pass draws both views, each with its eye's matrices, and the main pass samples each eye's own layer.
 * The candidates are what the pass detector classed as the mask (which itself goes by size, aspect and depth-stencil);
 * a target that does not fit is remembered and passed over, and the search goes on, so a menu or item render that
 * happens to come first does not stop the real mask from being layered.
 * By default only with per-eye matrices (eye views; plain multiview's mono mask is off by the eye separation only).
 * The test is that eye views are set up (stereo_matrix_mode), not that the eyes' matrices are live: those stay off
 * while any menu is open, the loading screen included. Where the eyes stay set through menus (LB_STEREO_TEST_EYES on
 * the Mac), the mask is layered at the world's first frame instead of about 40 frames later, and the mono pipelines
 * for it are never compiled; layered while a menu is open, it is drawn per eye with the plain offset the menus use.
 * The visionOS compositor clears the eyes while a menu or the loading screen has no camera, so there the mask is
 * layered once the world's camera is back, much as before.
 * LB_STEREO_MASK=1 also with plain multiview offsets, =0 never. Costs about one more mask pass of GPU time. */
extern "C" int dxvk_stereo_multiview_enabled(void *device);         // dxvk_stereo.h
extern "C" long dxvk_stereo_make_layered(void *device, void *surface);
static IDirect3DSurface9 *g_mask_pending[2];  // colour target, depth-stencil: to be layered at the next Present
static bool g_mask_done;                      // layered, or multiview off, since the device's last Reset
static void *g_mask_skip;                     // the last mask-class target found not to fit (g_pass_target.rt)
static void stereo_mask_seen(void) {
    if (g_mask_done || g_mask_pending[0] || !g_pass_device || g_pass_target.rt == g_mask_skip) return;
    static int want = -1;  // 0 never, 1 always, 2 with eye views
    if (want < 0) { const char *e = getenv("LB_STEREO_MASK"); want = e && *e ? (atoi(e) ? 1 : 0) : 2; }
    if (!want || (want == 2 && !stereo_matrix_mode())) return;  // eye views may start later
    if (!dxvk_stereo_multiview_enabled(g_pass_device)) { g_mask_done = true; return; }
    IDirect3DSurface9 *rt = nullptr, *ds = nullptr;
    g_pass_device->GetRenderTarget(0, &rt);
    g_pass_device->GetDepthStencilSurface(&ds);
    D3DSURFACE_DESC rd = {}, dd = {};
    if (rt) rt->GetDesc(&rd);
    if (ds) ds->GetDesc(&dd);
    const int rl = rt ? dxvk_stereo_surface_layers(rt) : 0, dl = ds ? dxvk_stereo_surface_layers(ds) : 0;
    if (rl == 2 && dl == 2) {
        g_mask_skip = g_pass_target.rt;  // back-buffer-sized (iShadowMaskQuarter=4): already drawn per eye
    } else if (rt && ds && rl == 1 && rd.Format == D3DFMT_A8R8G8B8 && rd.Width < g_bb_w && dd.Width == rd.Width
               && dd.Height == rd.Height) {
        g_mask_pending[0] = rt;
        g_mask_pending[1] = ds;
        rt = ds = nullptr;
    } else {
        g_mask_skip = g_pass_target.rt;
        static bool logged;
        if (!logged) {
            logged = true;
            LOG("stereo: mask-class target %ux%u fmt %u (%d layers) with depth-stencil %ux%u (%d layers) is not a "
                "shadow mask to layer: passed over (logged once)", rd.Width, rd.Height, (unsigned)rd.Format, rl,
                dd.Width, dd.Height, dl);
        }
    }
    if (rt) rt->Release();
    if (ds) ds->Release();
}
// At Present, or before a Reset (the game may make its targets again: look again, layer nothing now).
static void stereo_mask_present(bool reset) {
    if (reset) { g_mask_done = false; g_mask_skip = nullptr; }
    if (!g_mask_pending[0]) return;
    // Only if a main or depth pass followed: the mask feeds the main pass. A frame with neither (a menu drawing a
    // target that looks like the mask) layers nothing, and the search goes on next frame.
    if (!reset && (g_pass_frame.seen_main || g_pass_frame.seen_depth)) {
        D3DSURFACE_DESC rd = {};
        g_mask_pending[0]->GetDesc(&rd);
        // The depth-stencil first: a two-layer colour target with a one-layer depth-stencil would stay a mono pass
        // whose second layer nobody draws, and the right eye would read that.
        const long hd = dxvk_stereo_make_layered(g_pass_device, g_mask_pending[1]);
        const long hr = hd == 0 ? dxvk_stereo_make_layered(g_pass_device, g_mask_pending[0]) : hd;
        if (hd == 0 && hr == 0)
            LOG("stereo: shadow mask %ux%u and its depth-stencil now drawn per eye (two layers)", rd.Width, rd.Height);
        else
            LOG("stereo: shadow mask %ux%u left mono: layering failed (hr %08lx/%08lx)", rd.Width, rd.Height,
                (unsigned long)hd, (unsigned long)hr);
        g_mask_done = true;
    }
    for (IDirect3DSurface9 *&s : g_mask_pending) { if (s) s->Release(); s = nullptr; }
}

/* Eye views: the post chain's per-eye targets. After the scene the game filters it at a quarter of the back
 * buffer's size, in two one-layer A8R8G8B8 targets (320x220 at 1280x880; Riverwood traced with LB_PASSES=2, frame
 * 2650): a downsample of the HDR scene and a bright-pass blur in both directions (the bloom), which the
 * tone-mapping quad adds over the scene; then a downsample and blur of the tone-mapped picture, which the final
 * quad blends in by depth (the distance blur). DXVK gives two layers only to back-buffer-sized targets, so these
 * passes are mono: they read layer 0 of the scene, the left eye's, and the right eye gets the left eye's bloom and
 * distance blur. Under eye views the eyes' frusta differ so much that this lays a glare and haze over the right eye
 * where the left eye has bright sky (plain multiview's eyes are only a parallax shift apart).
 * The rule follows the data, not the size: a quad (<= 2 primitives) drawn into a one-layer target with no
 * depth-stencil that samples a two-layer texture is noted (made from the eyes' pictures), and so is a quad drawn
 * into such a target from one already noted of the same size and format (the blurs, which ping-pong between the
 * two targets): it joins that target's chain. If a later quad drawn into a two-layer target samples a noted target
 * (read back per eye), its whole chain is given a second layer at the next Present (dxvk_stereo_make_layered), and
 * from then on its passes draw both views, each from its own eye's layer. Layering the chain at one Present leaves
 * no frame in which a two-layer target is drawn from a one-layer one (the right eye's blur from the left eye's
 * picture, and pipelines compiled for that frame only). The luminance chain that sets the eye adaptation reduces
 * the scene to 1x1 through smaller one-layer targets (so in no chain of the bloom's) that only mono passes read,
 * so it stays one value for both eyes, from the left eye's picture, as before.
 * Noting, chaining and reading back all happen within one frame, so every noted target is let go at each Present,
 * layered or not: a target nothing read per eye (the first luminance level, a menu blur, a short-lived effect target)
 * is not kept alive, and the table (16 targets; it logs once if it fills) starts empty each frame.
 * Once a chain has been layered, its size and format are a known kind: an effect that later draws into a new
 * one-layer target of that kind from a two-layer texture (the game makes such targets mid-fight) has it layered
 * at that draw, before the draw is made, so it draws per eye from then on and no mono pipelines are compiled for
 * it. Its old contents are lost. The check is only that the target is not noted this frame, not that this is its
 * first draw: a target of that kind already drawn or cleared earlier in the frame, or one that keeps history across
 * frames, loses that once. A target whose layering failed is not tried again until the next Reset. The kinds are
 * forgotten at a Reset, with everything else.
 * Only samplers 0-7 are looked at (the post shaders use the first few); a read through a higher one is missed,
 * which leaves that target mono. Like the mask, this runs from the pass hooks (d3d_passes_draw), which eye views
 * turn on; with none of them on it does nothing.
 * Same switch and test as the mask: by default once eye views are set up (not once their matrices are live, so the
 * world's first frames, still under a menu, do not draw these passes mono); LB_STEREO_POST=1 also with plain
 * multiview, =0 never. */
struct PostSeen {
    IDirect3DSurface9 *s;  // ref held
    uint32_t w, h, fmt;
    int chain;             // targets drawn from each other at the same size and format share it
    bool wanted;           // read by a two-layer pass since noted: layer its chain at the next Present
};
static PostSeen g_post_seen[16];
static int g_post_n, g_post_chains;
struct PostKind { uint32_t w, h, fmt; };
static PostKind g_post_kinds[4];  // size and format of the targets layered so far, since the last Reset
static int g_post_kinds_n;
static const void *g_post_failed[8];  // targets whose layering failed, since the last Reset: not tried again
static int g_post_failed_n;
static bool post_failed(const void *s) {
    for (int k = 0; k < g_post_failed_n; k++)
        if (g_post_failed[k] == s) return true;
    return false;
}
static void post_fail(const void *s) {
    if (!post_failed(s) && g_post_failed_n < (int)(sizeof g_post_failed / sizeof g_post_failed[0]))
        g_post_failed[g_post_failed_n++] = s;
}
static bool post_known_kind(const PassTarget &t) {
    for (int k = 0; k < g_post_kinds_n; k++)
        if (g_post_kinds[k].w == t.w && g_post_kinds[k].h == t.h && g_post_kinds[k].fmt == t.fmt) return true;
    return false;
}
// The level-0 surfaces of the 2D textures bound to samplers 0-7, refs held; returns how many.
static int bound_texture_surfaces(IDirect3DDevice9 *d, IDirect3DSurface9 *out[8]) {
    int n = 0;
    for (DWORD s = 0; s < 8; s++) {
        IDirect3DBaseTexture9 *bt = nullptr;
        if (FAILED(d->GetTexture(s, &bt)) || !bt) continue;
        if (bt->GetType() == D3DRTYPE_TEXTURE
            && SUCCEEDED(static_cast<IDirect3DTexture9 *>(bt)->GetSurfaceLevel(0, &out[n])) && out[n])
            n++;
        bt->Release();
    }
    return n;
}
static int post_find(const void *s) {
    for (int j = 0; j < g_post_n; j++)
        if ((const void *)g_post_seen[j].s == s) return j;
    return -1;
}
// Notes the current target in `chain` (a new one if < 0); a target already noted has its chain merged into it.
static void post_note(const PassTarget &t, int chain) {
    const int j = post_find(t.rt);
    if (j >= 0) {
        const int old = g_post_seen[j].chain;
        if (chain >= 0 && old != chain)
            for (int i = 0; i < g_post_n; i++)
                if (g_post_seen[i].chain == old) g_post_seen[i].chain = chain;
        return;
    }
    if (post_failed(t.rt)) return;
    if (g_post_n >= (int)(sizeof g_post_seen / sizeof g_post_seen[0])) {
        static bool logged;
        if (!logged) { logged = true; LOG("stereo: post target table full (%d): a later target stays mono", g_post_n); }
        return;
    }
    PostSeen &e = g_post_seen[g_post_n++];
    e.s = static_cast<IDirect3DSurface9 *>(t.rt);
    e.s->AddRef();
    e.w = t.w;
    e.h = t.h;
    e.fmt = t.fmt;
    e.chain = chain >= 0 ? chain : g_post_chains++;
    e.wanted = false;
}
// At each draw of <= 2 primitives.
static void stereo_post_draw(void) {
    const PassTarget &t = g_pass_target;
    if (!t.rt || !g_pass_device) return;
    static int want = -1;  // 0 never, 1 always, 2 with eye views
    if (want < 0) { const char *e = getenv("LB_STEREO_POST"); want = e && *e ? (atoi(e) ? 1 : 0) : 2; }
    if (!want || (want == 2 && !stereo_matrix_mode())) return;
    static IDirect3DDevice9 *checked;
    static bool mv;
    if (checked != g_pass_device) { checked = g_pass_device; mv = dxvk_stereo_multiview_enabled(g_pass_device) != 0; }
    if (!mv) return;
    const int rl = dxvk_stereo_surface_layers(t.rt);
    bool producer = rl == 1 && !t.ds && !t.bb;
    if (!producer && rl != 2) return;
    if (!producer && g_post_n == 0) return;  // a two-layer pass can only want a target noted this frame
    IDirect3DSurface9 *tex[8];
    const int n = bound_texture_surfaces(g_pass_device, tex);
    if (producer && g_post_kinds_n && post_find(t.rt) < 0 && !post_failed(t.rt) && post_known_kind(t)) {
        bool from2 = false;
        for (int i = 0; i < n; i++) from2 |= dxvk_stereo_surface_layers(tex[i]) == 2;
        if (from2) {
            const long hr = dxvk_stereo_make_layered(g_pass_device, t.rt);
            if (hr == 0) {
                LOG("stereo: post target %ux%u (format %u) drawn per eye from this draw on (two layers)", t.w, t.h,
                    t.fmt);
                producer = false;  // now a two-layer pass: what it reads from a chain is wanted
            } else {
                LOG("stereo: post target %ux%u left mono: layering failed (hr %08lx)", t.w, t.h, (unsigned long)hr);
                post_fail(t.rt);
            }
        }
    }
    for (int i = 0; i < n; i++) {
        const int tl = dxvk_stereo_surface_layers(tex[i]);
        const int j = tl == 1 ? post_find(tex[i]) : -1;
        if (producer && tl == 2) {
            post_note(t, -1);
        } else if (producer && j >= 0 && g_post_seen[j].w == t.w && g_post_seen[j].h == t.h
                   && g_post_seen[j].fmt == t.fmt) {
            post_note(t, g_post_seen[j].chain);
        } else if (!producer && j >= 0) {
            g_post_seen[j].wanted = true;
        }
    }
    for (int i = 0; i < n; i++) tex[i]->Release();
}
// At Present (layer what is wanted, let go of everything noted), or before a Reset (also forget the kinds and the
// failures: the game may make its targets again).
static void stereo_post_present(bool reset) {
    if (reset) g_post_kinds_n = g_post_failed_n = 0;
    for (int j = 0; j < g_post_n; j++)
        if (g_post_seen[j].wanted)
            for (int i = 0; i < g_post_n; i++)
                if (g_post_seen[i].chain == g_post_seen[j].chain) g_post_seen[i].wanted = true;
    for (int j = 0; j < g_post_n && !reset; j++) {
        PostSeen &e = g_post_seen[j];
        if (e.wanted) {
            const long hr = dxvk_stereo_make_layered(g_pass_device, e.s);
            if (hr == 0) {
                LOG("stereo: post target %ux%u (format %u) now drawn per eye (two layers)", e.w, e.h, e.fmt);
                const PassTarget k = {nullptr, e.w, e.h, e.fmt, false, false};
                if (!post_known_kind(k) && g_post_kinds_n < (int)(sizeof g_post_kinds / sizeof g_post_kinds[0]))
                    g_post_kinds[g_post_kinds_n++] = {e.w, e.h, e.fmt};
            } else {
                LOG("stereo: post target %ux%u left mono: layering failed (hr %08lx)", e.w, e.h, (unsigned long)hr);
                post_fail(e.s);
            }
        }
    }
    // Let go of every entry: a layered one is only ever a source from now on, and one nothing read per eye this
    // frame is noted again if it is drawn again.
    for (int j = 0; j < g_post_n; j++) {
        g_post_seen[j].s->Release();
        g_post_seen[j] = PostSeen();
    }
    g_post_n = 0;
    g_post_chains = 0;
}

/* LB_STEREO_READS=<frame> (diagnostic): a read graph of the one-layer render targets under multiview, to find mono
 * passes whose output a per-eye pass reads. DXVK gives a second layer only to back-buffer-sized targets, so a pass
 * into a smaller target draws one view, from the left eye's layer of what it samples, and a per-eye pass that samples
 * its output gives the right eye the left eye's picture of it. From frame <frame> on, for 8 frames in a row out of
 * every 100, each frame's Present logs:
 *   mvread  <frame> <surface> <w>x<h> fmt=<n> usage=<x> layers=<n> read: <class>=<draws> ... stages=<mask> vpos=<0|1>
 *           | <class>=<draws> ... copy=<n> prims=<n> ds=<0|1> vp=<w>x<h> from2=<0|1>  (or "| not written this frame")
 *     A one-layer render-target or depth-stencil texture sampled by draws into a two-layer target. Before the bar:
 *     the reading draws by pass class, the samplers they read it on (a bit per stage; bits 16-19 are the vertex
 *     samplers) and whether a reading pixel shader declares vPos (screen-position lookups). After it: the draws that
 *     wrote it this frame by class (as colour target 0, or as the depth-stencil for a depth-stencil texture), the
 *     StretchRect copies into it (copy, shown when there are any), the draws' primitives, whether a depth-stencil was
 *     bound, the last draw's viewport, and whether a writer sampled a two-layer texture or copied from one (from2=1:
 *     it was made from the eyes' pictures, so the right eye's half was lost on the way). "not written this frame"
 *     means no draw or StretchRect wrote it in the logged frame: an earlier frame, or a path not followed here
 *     (UpdateSurface, LockRect, colour targets 1-3), may have.
 *   mvwrite <frame> <surface> <w>x<h> fmt=<n> layers=<n> <class>=<draws> ... copy=<n> prims=<n> ds=<0|1> vp=<w>x<h>
 *           from2=<0|1>
 *     A one-layer target written this frame that no draw into a two-layer target sampled; the fields as above.
 *   mvread1 <frame> <surface> <w>x<h> fmt=<n> by <target> <w>x<h> <class>=<draws>
 *     A one-layer render-target texture sampled by draws of one class into a one-layer target (the post chain, and
 *     anything else mono, reading it).
 *   mvread2 <frame> <surface> <w>x<h> fmt=<n> <class>=<with vPos>/<without> ...
 *     A two-layer texture sampled by geometry draws (> 2 primitives) into two-layer targets: per class, the draws whose
 *     pixel shader declares vPos (a per-eye screen lookup) and those without (coordinates from the vertex shader, which
 *     are the game camera's, not the eye's).
 *   mvcopy2 <frame> <surface> <w>x<h> fmt=<n> from <surface> <w>x<h> layers=<n> copies=<n>
 *     A two-layer target written by StretchRect, which copies layer 0 only: its layer 1 (the right eye) keeps what it
 *     had. The source's layers are given.
 *   mvdropped <frame> mvread/mvwrite=<n> mvread1=<n> mvread2=<n> mvcopy2=<n>
 *     Only when a table was full: how many records of each kind the frame could not keep, so the lines above are
 *     not the whole frame.
 * <surface> and <target> are addresses, to match lines within a frame. Every face and level of a texture is one
 * record, named by its level 0 (face +X of a cube), so a write into any of them meets the reads of that texture.
 * A sampler counts only if the pixel shader declares it; the four vertex samplers always count, and without a pixel
 * shader all 16 stages do, so a stale binding can show as a read. ps_1_x shaders declare no samplers, so their reads
 * are missed. layers is read at Present, after stereo_post_present has layered what it wanted this frame. At most 64
 * mvread/mvwrite, 128 mvread1, 64 mvread2 and 32 mvcopy2 entries a frame. Draws that are skipped (LB_DEPTH_COPY,
 * LB_SKIP_RT, LB_SKIP_CLASS, LB_FP_SKIP, ...) are not recorded.
 * Each surface recorded is held (a ref) until the frame's Present, so an address names one surface for the whole
 * frame and nothing reads a surface the game has released (a device Reset drops them first, unlogged); the pixel
 * shaders whose declarations are cached are held for the run, for the same reason (which also keeps the device
 * alive for the run, as each holds it; acceptable for a diagnostic).
 * Off by default, and then it costs one branch per draw and per Present. Set, it turns the pass hooks on (the classes
 * are theirs) and logs "LB_STEREO_READS: read graph of one-layer targets from frame <frame>". The picture is not
 * changed. With LB_STEREO_POST=0 the bloom and distance-blur targets (above) show as mvread lines with from2=1; that
 * is how they were found. With them layered, the one-layer targets per-eye passes still read in Riverwood are the
 * sun's shadow map, a cube map, the 1x1 luminance and, when it is drawn, the water's 512x512 reflection. */
struct ReadRec {
    void *s;
    uint32_t w, h, fmt, usage, stages;
    int rd[PASS_COUNT], wr[PASS_COUNT], wr_copy;
    uint32_t wr_prims;
    bool vpos, wr_ds, wr_from2;
    uint32_t vp_w, vp_h;
};
static std::vector<ReadRec> g_reads;     // mvread / mvwrite
struct Read2Rec { void *s; uint32_t w, h, fmt; int v[PASS_COUNT], nv[PASS_COUNT]; };
static std::vector<Read2Rec> g_reads2;   // mvread2
struct Read1Rec { void *s, *rt; uint32_t w, h, fmt, rw, rh; int k, n; };
static std::vector<Read1Rec> g_reads1;   // mvread1
struct Copy2Rec { void *dst, *src; uint32_t w, h, fmt, sw, sh; int sl, n; };
static std::vector<Copy2Rec> g_copies2;  // mvcopy2
static int g_reads_dropped[4];           // records the tables had no room for this frame: reads, reads1, reads2, copies2
static void reads_hold(void *s) { static_cast<IDirect3DSurface9 *>(s)->AddRef(); }
static void reads_drop(void *s) { static_cast<IDirect3DSurface9 *>(s)->Release(); }
// Appends to line, keeping n inside the buffer however long the text gets.
static void reads_cat(char *line, size_t cap, int &n, const char *fmt, ...) {
    if (n < 0 || (size_t)n >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    const int w = vsnprintf(line + n, cap - n, fmt, ap);
    va_end(ap);
    if (w > 0) n = (size_t)n + (size_t)w >= cap ? (int)cap - 1 : n + w;
}
static bool reads_logged_frame(int frame) {
    return frame >= g_reads_from && (frame - g_reads_from) % 100 <= 7;  // 8 frames in a row, every 100
}
static void stereo_reads_init(void) {
    const char *e = getenv("LB_STEREO_READS");
    if (!e || !*e) return;
    if (atoi(e) < 0) return;
    g_reads_from = atoi(e);
    LOG("LB_STEREO_READS: read graph of one-layer targets from frame %d", g_reads_from);
}
// The surface records are keyed on: level 0 (face +X of a cube) of the texture `s` belongs to, or `s` itself for a
// standalone surface; ref held. *in_texture: whether it belongs to a texture.
static IDirect3DSurface9 *reads_canon(IDirect3DSurface9 *s, bool *in_texture) {
    IUnknown *c = nullptr;
    IDirect3DDevice9 *dev = nullptr;
    IDirect3DSurface9 *out = nullptr;
    // Asked for IUnknown: a standalone surface's container is the device, which logs a warning for an interface it
    // lacks (IDirect3DBaseTexture9).
    if (SUCCEEDED(s->GetContainer(__uuidof(IUnknown), (void **)&c)) && c) {
        s->GetDevice(&dev);
        IDirect3DBaseTexture9 *bt = nullptr;
        if ((void *)c != (void *)dev && SUCCEEDED(c->QueryInterface(__uuidof(IDirect3DBaseTexture9), (void **)&bt))
            && bt) {
            if (bt->GetType() == D3DRTYPE_TEXTURE) static_cast<IDirect3DTexture9 *>(bt)->GetSurfaceLevel(0, &out);
            else if (bt->GetType() == D3DRTYPE_CUBETEXTURE)
                static_cast<IDirect3DCubeTexture9 *>(bt)->GetCubeMapSurface(D3DCUBEMAP_FACE_POSITIVE_X, 0, &out);
            bt->Release();
        }
        if (dev) dev->Release();
        c->Release();
    }
    if (in_texture) *in_texture = out != nullptr;
    if (!out) { out = s; s->AddRef(); }
    return out;
}
static ReadRec *reads_rec(void *s) {
    for (ReadRec &r : g_reads) if (r.s == s) return &r;
    if (g_reads.size() >= 64) { g_reads_dropped[0]++; return nullptr; }
    g_reads.push_back(ReadRec());
    ReadRec &r = g_reads.back();
    r.s = s;
    reads_hold(s);
    D3DSURFACE_DESC d = {};
    static_cast<IDirect3DSurface9 *>(s)->GetDesc(&d);
    r.w = d.Width; r.h = d.Height; r.fmt = (uint32_t)d.Format; r.usage = (uint32_t)d.Usage;
    return &r;
}
// A write by the draw being made into `s` (a canonical surface).
static void reads_write(void *s, int k, uint32_t prims, bool from2) {
    ReadRec *r = reads_rec(s);
    if (!r) return;
    r->wr[k]++;
    r->wr_prims += prims;
    r->wr_ds |= g_pass_target.ds;
    r->wr_from2 |= from2;
    D3DVIEWPORT9 vp = {};
    g_pass_device->GetViewport(&vp);
    r->vp_w = vp.Width; r->vp_h = vp.Height;
}
// Samplers the pixel shader declares (bit per sampler) and whether it declares vPos; all 16 and false without one.
// Cached by shader, each cached shader held so that its address stays its own.
static uint32_t ps_samplers(IDirect3DDevice9 *d, bool *vpos) {
    struct Info { void *ps; uint32_t mask; bool vpos; };
    static std::vector<Info> cache;
    *vpos = false;
    IDirect3DPixelShader9 *ps = nullptr;
    if (FAILED(d->GetPixelShader(&ps)) || !ps) return 0xFFFF;
    for (const Info &i : cache) if (i.ps == ps) { ps->Release(); *vpos = i.vpos; return i.mask; }
    UINT size = 0;
    Info info = {ps, 0, false};
    if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size >= 8) {
        std::vector<uint32_t> tok(size / 4);
        ps->GetFunction(tok.data(), &size);
        for (size_t i = 1; i < tok.size();) {
            const uint32_t t = tok[i], op = t & 0xFFFF;
            if (op == 0xFFFF) break;
            if (op == 0xFFFE) { i += 1 + ((t >> 16) & 0x7FFF); continue; }
            const uint32_t len = (t >> 24) & 0xF;
            if (op == 0x1F && i + 2 < tok.size()) {
                const uint32_t p = tok[i + 2], type = ((p >> 28) & 7) | ((p >> 8) & 0x18), idx = p & 0x7FF;
                if (type == 10 && idx < 16) info.mask |= 1u << idx;  // D3DSPR_SAMPLER
                if (type == 17 && idx == 0) info.vpos = true;        // D3DSPR_MISCTYPE, D3DSMO_POSITION
            }
            i += 1 + len;
        }
    }
    if (cache.size() < 4096) cache.push_back(info);  // keeps the ref GetPixelShader gave
    else ps->Release();
    *vpos = info.vpos;
    return info.mask;
}
// Level-0 surface (face 0 of a cube) of the texture on sampler s, ref held, or null.
static IDirect3DSurface9 *sampler_surface(IDirect3DDevice9 *d, DWORD s) {
    IDirect3DBaseTexture9 *bt = nullptr;
    IDirect3DSurface9 *out = nullptr;
    if (FAILED(d->GetTexture(s, &bt)) || !bt) return nullptr;
    if (bt->GetType() == D3DRTYPE_TEXTURE) static_cast<IDirect3DTexture9 *>(bt)->GetSurfaceLevel(0, &out);
    else if (bt->GetType() == D3DRTYPE_CUBETEXTURE)
        static_cast<IDirect3DCubeTexture9 *>(bt)->GetCubeMapSurface(D3DCUBEMAP_FACE_POSITIVE_X, 0, &out);
    bt->Release();
    return out;
}
// At each draw that is made while LB_STEREO_READS is set (after the skip decision).
static void stereo_reads_draw(int k, uint32_t prims) {
    if (k < 0 || !reads_logged_frame(platform_frame_count())) return;
    const PassTarget &t = g_pass_target;
    if (!t.rt || !g_pass_device || !dxvk_stereo_multiview_enabled(g_pass_device)) return;
    const int rl = dxvk_stereo_surface_layers(t.rt) == 2 ? 2 : 1;  // a cube map (6 layers) is one view too
    IDirect3DSurface9 *rt = reads_canon(static_cast<IDirect3DSurface9 *>(t.rt), nullptr);
    bool vpos = false;
    const uint32_t mask = ps_samplers(g_pass_device, &vpos);
    bool from2 = false;
    for (DWORD s = 0; s < 20; s++) {
        if (s < 16 && !(mask >> s & 1)) continue;
        IDirect3DSurface9 *surf = sampler_surface(g_pass_device, s < 16 ? s : D3DVERTEXTEXTURESAMPLER0 + (s - 16));
        if (!surf) continue;
        const int tl = dxvk_stereo_surface_layers(surf) == 2 ? 2 : 1;
        from2 |= tl == 2;
        D3DSURFACE_DESC d = {};
        surf->GetDesc(&d);
        if (rl == 1 && tl == 1 && (d.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))) {
            Read1Rec *r = nullptr;
            for (Read1Rec &x : g_reads1) if (x.s == surf && x.rt == rt && x.k == k) r = &x;
            if (!r && g_reads1.size() < 128) {
                g_reads1.push_back(Read1Rec{surf, rt, d.Width, d.Height, (uint32_t)d.Format, t.w, t.h, k, 0});
                r = &g_reads1.back();
                reads_hold(surf);
                reads_hold(rt);
            } else if (!r) {
                g_reads_dropped[1]++;
            }
            if (r) r->n++;
        }
        if (rl == 2 && tl == 2 && prims > 2) {
            Read2Rec *r = nullptr;
            for (Read2Rec &x : g_reads2) if (x.s == surf) r = &x;
            if (!r && g_reads2.size() < 64) {
                g_reads2.push_back(Read2Rec());
                r = &g_reads2.back();
                r->s = surf; r->w = d.Width; r->h = d.Height; r->fmt = (uint32_t)d.Format;
                reads_hold(surf);
            } else if (!r) {
                g_reads_dropped[2]++;
            }
            if (r) (vpos ? r->v : r->nv)[k]++;
        }
        if (rl == 2 && tl == 1 && (d.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))) {
            if (ReadRec *r = reads_rec(surf)) { r->rd[k]++; r->stages |= 1u << s; r->vpos |= vpos; }
        }
        surf->Release();
    }
    if (rl == 1 && !t.bb) reads_write(rt, k, prims, from2);
    rt->Release();
    // A depth-stencil texture (a shadow map drawn with a dummy colour target) is written too; the device's own
    // depth buffer and other standalone depth-stencil surfaces are not textures, so nothing samples them.
    if (t.ds) {
        IDirect3DSurface9 *ds = nullptr;
        if (SUCCEEDED(g_pass_device->GetDepthStencilSurface(&ds)) && ds) {
            bool in_texture = false;
            IDirect3DSurface9 *dc = reads_canon(ds, &in_texture);
            if (in_texture && dxvk_stereo_surface_layers(dc) != 2) reads_write(dc, k, prims, from2);
            dc->Release();
            ds->Release();
        }
    }
}
// At each StretchRect while LB_STEREO_READS is set: the copy writes its destination, from its source.
static void stereo_reads_copy(IDirect3DSurface9 *src, IDirect3DSurface9 *dst) {
    if (!src || !dst || !g_pass_device || !reads_logged_frame(platform_frame_count())) return;
    if (!dxvk_stereo_multiview_enabled(g_pass_device)) return;
    IDirect3DSurface9 *s = reads_canon(src, nullptr), *d = reads_canon(dst, nullptr);
    const int sl = dxvk_stereo_surface_layers(s) == 2 ? 2 : 1, dl = dxvk_stereo_surface_layers(d) == 2 ? 2 : 1;
    if (dl == 1) {
        if (ReadRec *r = reads_rec(d)) { r->wr_copy++; r->wr_from2 |= sl == 2; }
    } else {
        Copy2Rec *r = nullptr;
        for (Copy2Rec &x : g_copies2) if (x.dst == d && x.src == s) r = &x;
        if (!r && g_copies2.size() < 32) {
            D3DSURFACE_DESC dd = {}, sd = {};
            d->GetDesc(&dd);
            s->GetDesc(&sd);
            g_copies2.push_back(Copy2Rec{d, s, dd.Width, dd.Height, (uint32_t)dd.Format, sd.Width, sd.Height, sl, 0});
            r = &g_copies2.back();
            reads_hold(d);
            reads_hold(s);
        } else if (!r) {
            g_reads_dropped[3]++;
        }
        if (r) r->n++;
    }
    s->Release();
    d->Release();
}
void d3d_passes_copy(IDirect3DSurface9 *src, IDirect3DSurface9 *dst) {
    if (g_reads_from >= 0) stereo_reads_copy(src, dst);
}
// The writers' part of an mvread or mvwrite line.
static void reads_cat_writers(char *line, size_t cap, int &n, const ReadRec &r) {
    for (int c = 0; c < PASS_COUNT; c++)
        if (r.wr[c]) reads_cat(line, cap, n, " %s=%d", k_pass_names[c], r.wr[c]);
    if (r.wr_copy) reads_cat(line, cap, n, " copy=%d", r.wr_copy);
    reads_cat(line, cap, n, " prims=%u ds=%d vp=%ux%u from2=%d", r.wr_prims, r.wr_ds ? 1 : 0, r.vp_w, r.vp_h,
              r.wr_from2 ? 1 : 0);
}
// At Present while LB_STEREO_READS is set: the frame's lines (none outside the logged frames), then let go.
static void stereo_reads_present(void) {
    const int frame = platform_frame_count();
    for (const Read2Rec &r : g_reads2) {
        char line[512];
        int n = 0;
        reads_cat(line, sizeof line, n, "mvread2 %d %p %ux%u fmt=%u", frame, r.s, r.w, r.h, r.fmt);
        for (int c = 0; c < PASS_COUNT; c++)
            if (r.v[c] || r.nv[c]) reads_cat(line, sizeof line, n, " %s=%d/%d", k_pass_names[c], r.v[c], r.nv[c]);
        LOG("%s", line);
        reads_drop(r.s);
    }
    g_reads2.clear();
    for (const Read1Rec &r : g_reads1) {
        LOG("mvread1 %d %p %ux%u fmt=%u by %p %ux%u %s=%d", frame, r.s, r.w, r.h, r.fmt, r.rt, r.rw, r.rh,
            k_pass_names[r.k], r.n);
        reads_drop(r.s);
        reads_drop(r.rt);
    }
    g_reads1.clear();
    for (const Copy2Rec &r : g_copies2) {
        LOG("mvcopy2 %d %p %ux%u fmt=%u from %p %ux%u layers=%d copies=%d", frame, r.dst, r.w, r.h, r.fmt, r.src, r.sw,
            r.sh, r.sl, r.n);
        reads_drop(r.dst);
        reads_drop(r.src);
    }
    g_copies2.clear();
    for (const ReadRec &r : g_reads) {
        int nr = 0, nw = r.wr_copy;
        for (int c = 0; c < PASS_COUNT; c++) { nr += r.rd[c]; nw += r.wr[c]; }
        char line[768];
        int n = 0;
        if (!nr) {  // written but not read by a two-layer pass
            reads_cat(line, sizeof line, n, "mvwrite %d %p %ux%u fmt=%u layers=%d", frame, r.s, r.w, r.h, r.fmt,
                      dxvk_stereo_surface_layers(r.s));
            reads_cat_writers(line, sizeof line, n, r);
        } else {
            reads_cat(line, sizeof line, n, "mvread %d %p %ux%u fmt=%u usage=%x layers=%d read:", frame, r.s, r.w, r.h,
                      r.fmt, r.usage, dxvk_stereo_surface_layers(r.s));
            for (int c = 0; c < PASS_COUNT; c++)
                if (r.rd[c]) reads_cat(line, sizeof line, n, " %s=%d", k_pass_names[c], r.rd[c]);
            reads_cat(line, sizeof line, n, " stages=%x vpos=%d |", r.stages, r.vpos ? 1 : 0);
            if (nw) reads_cat_writers(line, sizeof line, n, r);
            else reads_cat(line, sizeof line, n, " not written this frame");
        }
        LOG("%s", line);
        reads_drop(r.s);
    }
    g_reads.clear();
    if (g_reads_dropped[0] || g_reads_dropped[1] || g_reads_dropped[2] || g_reads_dropped[3])
        LOG("mvdropped %d mvread/mvwrite=%d mvread1=%d mvread2=%d mvcopy2=%d", frame, g_reads_dropped[0],
            g_reads_dropped[1], g_reads_dropped[2], g_reads_dropped[3]);
    memset(g_reads_dropped, 0, sizeof g_reads_dropped);
}
// At a Reset: let go of the surfaces recorded so far this frame, unlogged (Reset wants none referenced).
static void stereo_reads_reset(void) {
    for (const Read2Rec &r : g_reads2) reads_drop(r.s);
    for (const Read1Rec &r : g_reads1) { reads_drop(r.s); reads_drop(r.rt); }
    for (const Copy2Rec &r : g_copies2) { reads_drop(r.dst); reads_drop(r.src); }
    for (const ReadRec &r : g_reads) reads_drop(r.s);
    g_reads2.clear();
    g_reads1.clear();
    g_copies2.clear();
    g_reads.clear();
    memset(g_reads_dropped, 0, sizeof g_reads_dropped);
}

// After Present: set the eye, and the clock, for the next frame.
/* Eye views, stage 2 of plans/eye-views.md (LB_EYE_LATE=1): the game camera trails the head (head steering is a
 * closed loop on the camera the game last presented, about 10 degrees behind a 27 deg/s sweep on the Mac), and
 * each frame is rendered where its camera points. At the frame's first draw of the sun-shadow mask, of the main
 * pass or of a first-person mesh, whichever comes first (the first draws through the eyes' matrices: the hands may
 * be drawn into the mask before the world; the camera is this frame's by then, since the game culls and draws the
 * sun's shadow maps from it before any of them), the eyes are turned from the
 * camera toward where the head points now (skyrim_head_now), by at most LB_EYE_LATE_MAX degrees each in heading
 * and pitch (default 2: the compositor's default margin, so the eyes stay inside what the game culls for), and the
 * matrices and the eyes this frame reports are redone with them. Turning them at the main pass instead left the
 * mask drawn through the unturned eyes, and the shadows swam with the head. The
 * compositor places each eye's picture by the reported pose, so the picture comes out where the head looks and
 * only the remaining difference is corrected there. g_late_done: once per frame. */
static bool g_late_done;
/* Why late eyes did or didn't apply to a frame, counted per 300 frames and logged while LB_EYE_LATE=1 is requested
 * but inactive (stereo_late_report). LATE_NOT_CALLED: no draw of the frame was classed as the mask, main or
 * first-person pass, so stereo_late_eyes never ran; the frame's largest render target is logged with it, to show
 * what the scene used. */
enum { LATE_APPLIED, LATE_NOT_CALLED, LATE_NO_MATRICES, LATE_NO_EYES, LATE_MENU, LATE_NO_CAMERA, LATE_NO_HEAD,
       LATE_STEEP, LATE_NO_FRUSTUM, LATE_COUNT };
static const char *const k_late_why[LATE_COUNT] = {"applied", "no mask, main or first-person draw",
    "no live eye matrices", "no eyes from the compositor", "menu open", "no world camera",
    "no head pose (steering not anchored)", "camera pitch too steep", "no valid frustum"};
static int g_late_why = LATE_NOT_CALLED;
extern "C" int skyrim_head_now(float *heading, float *pitch);  // platform_sdl.c
static void stereo_late_eyes(void) {
    if (g_late_done) return;
    g_late_done = true;
    g_late_why = LATE_NO_MATRICES;
    static float max_rad = -1;
    if (max_rad < 0) {
        const char *e = getenv("LB_EYE_LATE");
        const char *m = getenv("LB_EYE_LATE_MAX");
        max_rad = e && !strcmp(e, "1") ? (m ? (float)atof(m) : 2.0f) * 0.017453293f : 0.0f;
        if (max_rad > 0) LOG("eye views: late eyes, up to %.1f degrees toward the head", max_rad * 57.29578f);
    }
    if (max_rad <= 0 || !g_live_m_valid) return;
    StereoEyes eyes;
    { std::lock_guard<std::mutex> hold(g_stereo_eyes_lock); eyes = g_eyes_drawing; }
    float heading, pitch;
    GameCamera cam;
    if (!eyes.set) { g_late_why = LATE_NO_EYES; return; }
    if (menu_open()) { g_late_why = LATE_MENU; return; }
    if (!game_camera_read(&cam)) { g_late_why = LATE_NO_CAMERA; return; }
    if (!skyrim_head_now(&heading, &pitch)) { g_late_why = LATE_NO_HEAD; return; }
    g_late_why = LATE_STEEP;
    // Forward is the rotation's first column; heading clockwise from north (+y), as head steering measures it.
    const float game_yaw = atan2f(cam.rot[0], cam.rot[3]), game_pitch = asinf(fmaxf(-1.0f, fminf(1.0f, cam.rot[6])));
    if (fabsf(game_pitch) > 1.2f) return;  // nearly straight up or down: the heading is meaningless
    float dyaw = heading - game_yaw;
    dyaw -= 6.2831853f * floorf((dyaw + 3.1415927f) / 6.2831853f);
    const float dyaw_c = fmaxf(-max_rad, fminf(max_rad, dyaw));
    const float dp_c = fmaxf(-max_rad, fminf(max_rad, pitch - game_pitch));
    // In the camera's frame (x right, y up, z back, as the eye poses): R = Rx(-pitch_cam) Ry(-dyaw) Rx(pitch_cam + dp).
    auto rx = [](float a, float m[9]) { float c = cosf(a), s = sinf(a); float r[9] = {1, 0, 0, 0, c, s, 0, -s, c}; memcpy(m, r, sizeof r); };
    auto ry = [](float a, float m[9]) { float c = cosf(a), s = sinf(a); float r[9] = {c, 0, -s, 0, 1, 0, s, 0, c}; memcpy(m, r, sizeof r); };
    auto mul3 = [](const float a[9], const float b[9], float o[9]) {  // column-major 3x3
        float t[9];
        for (int c = 0; c < 3; c++)
            for (int r = 0; r < 3; r++) t[c * 3 + r] = a[0 * 3 + r] * b[c * 3 + 0] + a[1 * 3 + r] * b[c * 3 + 1] + a[2 * 3 + r] * b[c * 3 + 2];
        memcpy(o, t, sizeof t);
    };
    float a[9], b[9], c[9], rot[9];
    rx(-game_pitch, a); ry(-dyaw_c, b); rx(game_pitch + dp_c, c);
    mul3(a, b, rot); mul3(rot, c, rot);
    for (int e = 0; e < 2; e++) {
        float *p = eyes.eye_pose[e], q[16];
        for (int col = 0; col < 4; col++) {  // R applied to the pose's rotation columns and its position
            for (int r = 0; r < 3; r++)
                q[col * 4 + r] = rot[0 * 3 + r] * p[col * 4 + 0] + rot[1 * 3 + r] * p[col * 4 + 1] + rot[2 * 3 + r] * p[col * 4 + 2];
            q[col * 4 + 3] = p[col * 4 + 3];
        }
        memcpy(p, q, sizeof q);
    }
    // Turning the eyes takes points on the game's far plane (the sky) past it: one at angle a off the camera's axis,
    // turned by d toward the eye's, ends at depth f cos(a - d) / cos a = f (cos d + tan a sin d), largest at the
    // frustum's corner. The eyes' far plane is that much farther (1% more), or the sky is clipped there.
    const float corner = hypotf(fmaxf(-cam.frustum[0], cam.frustum[1]), fmaxf(cam.frustum[2], -cam.frustum[3]));
    const float turn = hypotf(dyaw_c, dp_c);
    const float far_scale = (cosf(turn) + corner * sinf(turn)) * 1.01f;
    float m[2][16];
    if (!stereo_eye_matrices(cam, g_stereo.d, eyes, m, 0, far_scale)) { g_late_why = LATE_NO_FRUSTUM; return; }
    g_late_why = LATE_APPLIED;
    memcpy(g_live_m_world, m, sizeof m);
    g_live_m_fp_valid = g_fp_near > 0 && stereo_eye_matrices(cam, g_stereo.d, eyes, g_live_m_fp, g_fp_near, far_scale);
    stereo_apply_frame_matrices();
    { std::lock_guard<std::mutex> hold(g_stereo_eyes_lock); g_eyes_drawing = eyes; }
    static int logged;
    if (++logged % 300 == 1)
        LOG("eye views: late eyes: head %.2f/%.2f deg from the camera, applied %.2f/%.2f", dyaw * 57.29578f,
            (pitch - game_pitch) * 57.29578f, dyaw_c * 57.29578f, dp_c * 57.29578f);
}

/* LB_STEREO_TEST_EYES (Mac, no headset): feed skyrim_stereo_set_eyes as the compositor would. "game": the game's own
 * frustum for both eyes and +-LB_STEREO_EYE_UNITS sideways at 70 units per metre (must render exactly what the offset
 * path does); "l,r,t,b,separation_m": the left eye's tangents, the right eye's mirrored (-r, -l, t, b), the eyes
 * separation_m apart. */
static void stereo_test_eyes(const GameCamera &cam, float d_units) {
    static int mode = -1;
    static float v[5];
    if (mode < 0) {
        const char *e = getenv("LB_STEREO_TEST_EYES");
        mode = !e ? 0 : !strcmp(e, "game") ? 1 : sscanf(e, "%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5 ? 2 : 0;
    }
    if (!mode || g_eyes_given) return;
    float t[2][4], pose[2][16] = {{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}, {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}};
    float half_m = mode == 1 ? d_units / 70.0f : v[4] / 2;
    const float *f = mode == 1 ? cam.frustum : v;
    t[0][0] = f[0]; t[0][1] = f[1]; t[0][2] = f[2]; t[0][3] = f[3];
    t[1][0] = mode == 1 ? f[0] : -f[1]; t[1][1] = mode == 1 ? f[1] : -f[0]; t[1][2] = f[2]; t[1][3] = f[3];
    pose[0][12] = -half_m;
    pose[1][12] = half_m;
    skyrim_stereo_set_eyes(&t[0][0], &pose[0][0], 70.0f);
    if (mode == 2) {  // as the compositor does: ask for a game frustum holding both eyes plus its 2 degree margin
        float x = 0, y = 0;
        for (int e = 0; e < 2; e++) {
            x = fmaxf(x, tanf(atanf(fmaxf(fabsf(t[e][0]), fabsf(t[e][1]))) + 0.034906585f));
            y = fmaxf(y, tanf(atanf(fmaxf(fabsf(t[e][2]), fabsf(t[e][3]))) + 0.034906585f));
        }
        skyrim_eye_fov_request(x, y);
    }
    LOG("stereo test eyes: L %.3f %.3f %.3f %.3f R %.3f %.3f %.3f %.3f, eyes %.4f m apart", t[0][0], t[0][1], t[0][2],
        t[0][3], t[1][0], t[1][1], t[1][2], t[1][3], 2 * half_m);
}
/* LB_EYE_LATE=1 requested: once per frame (after Present, for the frame just shown) count why late eyes did or
 * didn't apply, and every 300 frames in which they were inactive at least once, say why. */
static void stereo_late_report(void) {
    static int requested = -1, frames, counts[LATE_COUNT];
    if (requested < 0) { const char *e = getenv("LB_EYE_LATE"); requested = e && !strcmp(e, "1"); }
    if (!requested) return;
    counts[g_late_why]++;
    g_late_why = LATE_NOT_CALLED;
    if (++frames < 300) return;
    if (counts[LATE_APPLIED] < frames) {
        char why[512];
        int n = 0;
        for (int i = 1; i < LATE_COUNT && n < (int)sizeof why - 64; i++)
            if (counts[i]) n += snprintf(why + n, sizeof why - n, "%s%s %d", n ? ", " : "", k_late_why[i], counts[i]);
        const PassTarget &b = g_pass_biggest;
        char cls[256];
        int m = 0;
        for (int c = 0; c < PASS_COUNT && c < 16 && m < (int)sizeof cls - 32; c++)
            if (g_pass_draws_last[c]) m += snprintf(cls + m, sizeof cls - m, " %s=%d", k_pass_names[c], g_pass_draws_last[c]);
        LOG("eye views: late eyes requested but inactive in %d of %d frames: %s (largest render target last frame "
            "%ux%u fmt %u ds %d; back buffer %ux%u; draws last frame:%s)", frames - counts[LATE_APPLIED], frames, why,
            b.w, b.h, b.fmt, b.ds ? 1 : 0, g_bb_w, g_bb_h, m ? cls : " none");
    }
    frames = 0;
    memset(counts, 0, sizeof counts);
}
/* LB_STEREO_DEBUG_HUD=X (live multiview, checks only): the interface in view 1 (the right eye) only is moved X in
 * clip units, i.e. left by X/2 of the picture's width (DXVK subtracts it). The left eye is untouched, so a capture
 * shows which eye it really holds. Needs the world camera (in game, not the main menu). */
static float stereo_debug_hud(void) {
    static const float x = [] { const char *e = getenv("LB_STEREO_DEBUG_HUD"); return e ? (float)atof(e) : 0.0f; }();
    return x;
}
static void stereo_after_present(void) {
    StereoState &st = g_stereo;
    if (!st.on) return;
    stereo_late_report();
    { std::lock_guard<std::mutex> hold(g_stereo_eyes_lock); g_eyes_drawing = StereoEyes(); }
    g_late_done = false;
    bool matrices_set = false;
    int base = 0, index = 0;
    const StereoSlot *slot = stereo_slot(g_frame + 1, &base, &index);
    const char eye = slot ? slot->eye : 0;
    float k = 0;
    int ev = 0;
    GameCamera cam;
    const bool menu = st.alternate && menu_open();  // alternate mode: no shift under a menu
    const bool valid = !menu && (eye == 'L' || eye == 'R') && game_camera_read(&cam);
    if (valid) {
        const float l = cam.frustum[0], r = cam.frustum[1];
        if (r > l) { k = 2.0f / (r - l) * (eye == 'L' ? -st.d : st.d); ev = eye == 'L' ? -1 : 1; }
        st.cam_applied = cam;
    } else if (!st.alternate && (eye == 'L' || eye == 'R')) {
        LOG("stereo capture: frame %d eye %c: no world camera, rendering the centre eye", g_frame + 1, eye);
    } else if (!eye && stereo_live_multiview() && game_camera_read(&cam)) {
        // Live single-pass stereo (LB_STEREO_MULTIVIEW=1, no capture frame): view 0 (layer 0) the left eye, view 1
        // mirrored to the right (dxvk_stereo.h), every frame.
        const float l = cam.frustum[0], r = cam.frustum[1];
        float m[2][16];
        static float hud_units = -1;
        if (hud_units < 0) {
            const char *h = getenv("LB_STEREO_HUD_DEPTH");
            hud_units = (h && atof(h) > 0 ? (float)atof(h) : 2.0f) * 70.0f;  // metres at 70 units per metre
        }
        stereo_test_eyes(cam, st.d);
        StereoEyes eyes;
        { std::lock_guard<std::mutex> hold(g_stereo_eyes_lock); eyes = g_stereo_eyes; }
        // Menus are shown on the fixed screen with the plain offset (Present reports no camera for them), so
        // they are rendered that way too.
        const bool use_matrices = stereo_matrix_mode() && !menu_open() && stereo_eye_matrices(cam, st.d, eyes, m);
        memset(g_ui_k, 0, sizeof g_ui_k);
        if (use_matrices && eyes.set) {
            for (int e = 0; e < 2; e++) {
                // Interface vertices skip the matrices, so each eye's own frustum centre is undone first: clip c
                // then points at c times the half-extent from the eye's axis in both eyes. The eye x metres to the
                // side (in the game camera's frame) sees a point D metres away x/D to its left: clip x drops by
                // P00 x / D. DXVK subtracts the offset. (Units per metre cancel.)
                const float *tg = eyes.tangents[e];
                if (!(tg[1] > tg[0]) || !(tg[2] > tg[3])) continue;
                g_ui_k[e][0] = (tg[1] + tg[0]) / (tg[1] - tg[0]) + 2.0f / (tg[1] - tg[0]) * eyes.eye_pose[e][12] / (hud_units / 70.0f);
                g_ui_k[e][1] = (tg[2] + tg[3]) / (tg[2] - tg[3]);
            }
        } else if (r > l) {
            g_ui_k[0][0] = 2.0f / (r - l) * -st.d / hud_units;  // a point hud_units away: clip offset k / w, w = depth
            g_ui_k[1][0] = -g_ui_k[0][0];
        }
        g_ui_k[1][0] += stereo_debug_hud();
        if (use_matrices) {
            { std::lock_guard<std::mutex> hold(g_stereo_eyes_lock); g_eyes_drawing = eyes; }
            memcpy(g_live_m_world, m, sizeof m);
            g_live_m_valid = true;
            g_live_m_fp_valid = g_fp_near > 0 && stereo_eye_matrices(cam, st.d, eyes, g_live_m_fp, g_fp_near);
            stereo_apply_frame_matrices();  // the eyes' cameras (the world's: no draw is first-person between frames)
            matrices_set = true;
        } else if (r > l) {
            k = 2.0f / (r - l) * -st.d;
        }
    }
    if (!matrices_set && g_live_m_valid) {
        // Back to the plain offset: the matrices stay in DXVK until replaced, so reset them.
        g_live_m_valid = g_live_m_fp_valid = false;
        stereo_apply_frame_matrices();
    }
    if (eye) st.cam_applied_valid = valid || (eye == 'C' && game_camera_read(&st.cam_applied));
    st.k_applied = k;
    st.fp_only = slot && slot->fp_only;
    st.skip_fp = slot && slot->skip_fp;
    // The first-person flag is off between frames (passes_present), so a first-person-only frame starts unshifted.
    dxvk_stereo_set_clip_shift(st.fp_only && fp_kind() == FP_NONE ? 0.0f : k);
    if (st.hold) {
        if (slot && (index == 0 || !st.holding)) {
            // Each group holds its own moment: real time at its start, read from the clock rt_game_ns gives when not
            // held (kernel32.c now_ns), since rt_game_ns is the held clock between back-to-back groups (an A-B range
            // steps by the group's length by default). Those jump forward to the next group's moment, as the clock
            // does when let go between groups, rather than going back to the first group's.
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            st.hold_t0 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
            g_fake_clock_ns = st.hold_t0;  // before the switch, so no thread reads a stale held value (or 0)
            st.holding = true;
            g_fake_clock_on = 1;
        } else if (!slot && st.holding) {
            st.holding = false;
            g_fake_clock_on = 0;
        }
        if (st.holding) g_fake_clock_ns = st.hold_t0 + (uint64_t)index * 1000ull;
    }
    st.eye_applied = ev;
}
/* LB_VR180=start:count[:tan] (offline capture, Mac): a stereo 180-degree video, rendered by the game itself.
 *
 * From frame `start`, every block of 16 frames is one video frame (count blocks). Frame 0 of a block advances the
 * game clock by 1/24 s; frames 1..15 render the same moment from rig L, R, C (eyes at x = -e, +e, 0 along the
 * camera's right axis, e = LB_VR180_EYE units, default 2.24 = 32 mm) and faces 0..4 (front, left, right, up, down;
 * square frustum +-tan, default 1.1). Each face frame writes <save>/shot-B-RK.bmp, stereo-B-RK.txt and, for rig C,
 * depth-B-CK.f32 (B = the block's first frame). tools: scratchpad vr180/stitch, vr180/reproject.
 *
 * How: the game recomputes the world camera's rotation and position during its update every frame, then culls and
 * renders. The override is written at BeginScene, after the update and before culling, so the game culls and
 * renders the turned view natively (shadows, LOD, effects), and the first-person arms stay where they are in the
 * world. The eye's offset is not a camera move: first-person geometry is drawn as if the camera stood at the
 * game's own camera position, so a moved camera gives the arms, weapon and spell hand no parallax. Instead DXVK
 * adds the offset to every perspective vertex in clip space (dxvk_stereo_set_clip_offset; it needs
 * LB_STEREO_EYE_UNITS set at launch, and LB_STEREO_PASSES=size so square shadow maps of another size are left
 * alone: keep the face size different from iShadowMapResolution). The game clock (rt_game_ns, kernel32.c) is scripted from `start` on: it moves 1 us per frame within a
 * block, so animation, effects and eye adaptation hold still across the 15 renders.
 *
 * LB_VR180_PENDING=n (default 30): before a block starts, wait while more than n shot-*.bmp files are in the save
 * folder, so a stitcher deleting its inputs keeps disk use bounded. */
struct Vr180 {
    bool init = false, on = false;
    int start = 0, count = 0, pending = 30;
    float tan = 1.1f, e = 2.24f;
    uint64_t t0 = 0;
    float frustum0[6];
    bool have_frustum0 = false;
    int rig_frame = -1;
    GameCamera rig{};
    bool rig_valid = false;
};
static Vr180 g_vr;
static void vr180_init(void) {
    g_vr.init = true;
    const char *e = getenv("LB_VR180");
    if (!e || sscanf(e, "%d:%d:%f", &g_vr.start, &g_vr.count, &g_vr.tan) < 2 || g_vr.count <= 0) return;
    if (const char *x = getenv("LB_VR180_EYE")) g_vr.e = (float)atof(x);
    if (const char *x = getenv("LB_VR180_PENDING")) g_vr.pending = atoi(x);
    g_vr.on = true;
    LOG("vr180: %d blocks from frame %d, tan %.3f, eye %.3f units", g_vr.count, g_vr.start, g_vr.tan, g_vr.e);
}
// Frame f's place: -1 outside, else block index; *slot = 0 (clock frame) or 1..15 (rig*5 + face + 1).
static int vr180_slot(int f, int *slot) {
    if (!g_vr.on || f < g_vr.start || f >= g_vr.start + 16 * g_vr.count) return -1;
    *slot = (f - g_vr.start) % 16;
    return (f - g_vr.start) / 16;
}
static const char kRig[3] = {'L', 'R', 'C'};
// The face basis in rig coordinates (x right, y up, z forward): forward, up, right.
static const float kFace[5][3][3] = {
    {{0, 0, 1}, {0, 1, 0}, {1, 0, 0}},    // front
    {{-1, 0, 0}, {0, 1, 0}, {0, 0, 1}},   // left
    {{1, 0, 0}, {0, 1, 0}, {0, 0, -1}},   // right
    {{0, 1, 0}, {0, 0, -1}, {1, 0, 0}},   // up
    {{0, -1, 0}, {0, 0, 1}, {1, 0, 0}},   // down
};
// At BeginScene of the frame being rendered (g_frame + 1): turn the camera for a face frame.
extern "C++" void vr180_scene_hook(void) {
    if (!g_vr.init) vr180_init();
    if (!g_vr.on) return;
    const int f = g_frame + 1;
    int slot = 0;
    const int block = vr180_slot(f, &slot);
    uint32_t root = M32(0x1B2E8BC), w = root >= 0x10000 ? M32(root + 0xB8) : 0;
    if (w < 0x10000) return;
    if (!g_vr.have_frustum0) { memcpy(g_vr.frustum0, MEM + w + 0xE8, sizeof g_vr.frustum0); g_vr.have_frustum0 = true; }
    if (block < 0 || slot == 0) {
        memcpy(MEM + w + 0xE8, g_vr.frustum0, 4 * 4);  // l r t b back to the game's
        return;
    }
    if (g_vr.rig_frame != f) {  // the game's own camera of this frame, before any override (BeginScene may repeat)
        g_vr.rig_valid = game_camera_read(&g_vr.rig);
        g_vr.rig_frame = f;
    }
    if (!g_vr.rig_valid) return;
    const int rig = (slot - 1) / 5, face = (slot - 1) % 5;
    // Gamebryo camera: world rotation columns are forward, up, right (world coordinates).
    const float *R = g_vr.rig.rot;
    const float F[3] = {R[0], R[3], R[6]}, U[3] = {R[1], R[4], R[7]}, X[3] = {R[2], R[5], R[8]};
    auto world = [&](const float v[3], float out[3]) {
        for (int i = 0; i < 3; i++) out[i] = v[0] * X[i] + v[1] * U[i] + v[2] * F[i];
    };
    float fw[3], up[3], rt[3];
    world(kFace[face][0], fw); world(kFace[face][1], up); world(kFace[face][2], rt);
    const float rot[9] = {fw[0], up[0], rt[0], fw[1], up[1], rt[1], fw[2], up[2], rt[2]};
    const float fr[4] = {-g_vr.tan, g_vr.tan, g_vr.tan, -g_vr.tan};
    memcpy(MEM + w + 0x54, rot, sizeof rot);
    memcpy(MEM + w + 0xE8, fr, sizeof fr);
    (void)block;
}
// Before Present: write the face frame's files.
static void vr180_before_present(IDirect3DDevice9 *d) {
    int slot = 0;
    const int block = vr180_slot(g_frame, &slot);
    if (block < 0 || slot == 0) return;
    const int rig = (slot - 1) / 5, face = (slot - 1) % 5, base = g_vr.start + 16 * block;
    char tag[32];
    snprintf(tag, sizeof tag, "%05d-%c%d", base, kRig[rig], face);
    shot_write(d, tag, rig == 2);
    char path[1100];
    snprintf(path, sizeof path, "%s/stereo-%s.txt", g_save_dir, tag);
    if (FILE *out = fopen(path, "w")) {
        IDirect3DSurface9 *back = nullptr;
        D3DSURFACE_DESC desc{};
        if (SUCCEEDED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back))) { back->GetDesc(&desc); back->Release(); }
        const float *R = g_vr.rig.rot, *P = g_vr.rig.pos;
        fprintf(out, "frame %d\nblock %d\nbase %d\nrig %c\nface %d\ntan %.9g\nnear %.9g\nfar %.9g\neye_x %.9g\n"
                "width %u\nheight %u\nunits_per_metre 70\n", g_frame, block, base, kRig[rig], face, g_vr.tan,
                g_vr.rig.frustum[4], g_vr.rig.frustum[5], rig == 0 ? -g_vr.e : rig == 1 ? g_vr.e : 0.0f,
                desc.Width, desc.Height);
        fprintf(out, "rig_rot %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g\nrig_pos %.9g %.9g %.9g\n", R[0], R[1],
                R[2], R[3], R[4], R[5], R[6], R[7], R[8], P[0], P[1], P[2]);
        fclose(out);
    }
}
static int vr180_pending_shots(void) {
    int n = 0;
    if (DIR *dir = opendir(g_save_dir)) {
        while (struct dirent *ent = readdir(dir))
            if (!strncmp(ent->d_name, "shot-", 5) && strstr(ent->d_name, ".bmp")) n++;
        closedir(dir);
    }
    return n;
}
// After Present: the clock for the next frame, and backpressure before a block starts.
static void vr180_after_present(void) {
    if (!g_vr.init) vr180_init();
    if (!g_vr.on) return;
    const int f = g_frame + 1;
    if (f < g_vr.start) return;
    if (!g_fake_clock_on) { g_vr.t0 = rt_game_ns(); g_fake_clock_ns = g_vr.t0; g_fake_clock_on = 1; }
    const int k = f - g_vr.start;
    if (k % 16 == 0 && k / 16 < g_vr.count && g_vr.pending > 0) {
        for (int waited = 0; vr180_pending_shots() > g_vr.pending; waited++) {
            if (waited % 60 == 0) LOG("vr180: block %d waits for the stitcher (%d shots pending)", k / 16, vr180_pending_shots());
            usleep(500000);
        }
    }
    g_fake_clock_ns = g_vr.t0 + (uint64_t)(k / 16) * 41666667ull + (uint64_t)k * 1000ull;
    {   /* The next frame's eye offset, in the face's view space: t = ex * (rig x axis), and dclip = t * P with the
         * square frustum (P00 = P11 = 1/tan, P23 = 1). For z, P22 = far / (far - near) would be exact, but the sky
         * and clouds are drawn pinned to the far plane (z = w), and that pushes them past it (they vanish from one
         * eye on the left and right faces). Taking P22 as 1 keeps z = w pinned; for everything else the error is
         * (P22 - 1) * tz, about 1e-4 in clip z. */
        int slot = 0;
        const int block = vr180_slot(f, &slot);
        float off[4] = {0, 0, 0, 0};
        if (block >= 0 && slot > 0 && g_vr.have_frustum0) {
            const int rig = (slot - 1) / 5, face = (slot - 1) % 5;
            const float ex = rig == 0 ? -g_vr.e : rig == 1 ? g_vr.e : 0.0f;
            const float tx = ex * kFace[face][2][0], ty = ex * kFace[face][1][0], tz = ex * kFace[face][0][0];
            off[0] = tx / g_vr.tan; off[1] = ty / g_vr.tan; off[2] = tz; off[3] = tz;
        }
        dxvk_stereo_set_clip_offset(off[0], off[1], off[2], off[3]);
    }
    if (k % 16 == 0 && k / 16 < g_vr.count && (k / 16) % 10 == 0) LOG("vr180: block %d of %d", k / 16, g_vr.count);
}
#else
static void stereo_before_present(IDirect3DDevice9 *) {}
static void stereo_after_present(void) {}
static void stereo_fp_changed(int) {}
static void stereo_late_eyes(void) {}
static void stereo_mask_seen(void) {}
static void stereo_mask_present(bool) {}
static void stereo_post_draw(void) {}
static void stereo_post_present(bool) {}
static void stereo_reads_init(void) {}
static void stereo_reads_draw(int, uint32_t) {}
static void stereo_reads_present(void) {}
static void stereo_reads_reset(void) {}
void d3d_passes_copy(IDirect3DSurface9 *, IDirect3DSurface9 *) {}
static bool stereo_skip_fp(void) { return false; }
static void stereo_ui_overlay(bool on) { g_ui_overlay_on = on; }
static void vr180_before_present(IDirect3DDevice9 *) {}
static void vr180_after_present(void) {}
void vr180_scene_hook(void) {}
#endif

void B_IDirect3DDevice9_Present(CPU *c) {
    auto *d = (IDirect3DDevice9 *)com_host(ARG(0));
    static std::vector<std::pair<int, int>> trace_ranges;  // LB_D3DTRACE=from:to[,from:to...]
    if (g_trace_from < 0) {
        g_trace_from = 1 << 30;
        for (const char *e = getenv("LB_D3DTRACE"); e && *e;) {
            int a = 0, b = 0;
            if (sscanf(e, "%d:%d", &a, &b) == 2) trace_ranges.push_back({a, b});
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    g_frame++;
    camera_log();
    g_d3d_trace = 0;
    for (const auto &r : trace_ranges) g_d3d_trace |= g_frame >= r.first && g_frame <= r.second;
    if (g_d3d_trace) fprintf(stderr, "D3D %d Present\n", g_frame);
    extern void touch_draw(IDirect3DDevice9 *d);
    touch_draw(d);
    { extern void hud_screen_present(IDirect3DDevice9 *); hud_screen_present(d); }
    shot_before_present(d);
    fp_present();
    stereo_before_present(d);
    vr180_before_present(d);
    RECT vr = view_rect();
    const RECT *dst = ARG(2) ? (const RECT *)GPTR(ARG(2)) : (vr.left || vr.top) ? &vr : nullptr;
#if defined(__APPLE__)
    // The immersive compositor gets this frame's scene depth with its colour (DXVK present tap). The target is
    // only known to be alive within this frame, so it's named for this Present and forgotten after it.
    /* With a menu up the world camera isn't what's on screen (the journal, for one, renders through another
     * camera), so the frame carries none and the compositor shows it on its fixed screen. */
    g_frame_camera_valid = !menu_open() && game_camera_read(&g_frame_camera);
    { std::lock_guard<std::mutex> hold(g_stereo_eyes_lock); g_eyes_presented = g_frame_camera_valid ? g_eyes_drawing : StereoEyes(); }
    // Where the camera was when, so the compositor can keep the player's movement going between frames.
    motion_camera(motion_now(), g_frame_camera_valid ? g_frame_camera.pos : nullptr);
    g_frame_eye = g_stereo.on ? g_stereo.eye_applied : 0;  // set after the previous Present for this frame
    g_frame_eye_k = g_stereo.on ? g_stereo.k_applied : 0.0f;
    game_fov_apply();
    dxvk_present_tap_set_depth(menu_open() ? nullptr : d3d_scene_depth_target());
    if (hud_layer_on()) hud_layer_present(d);
#endif
    platform_present_draws(g_d3d_draws);
    g_d3d_draws = 0;
    hidden_present(platform_frame_count());  // before passes_present resets the frame's classes
    passes_present();
    platform_present_begin();
    HRESULT hr = d->Present((const RECT *)GPTR(ARG(1)), dst, nullptr, (const RGNDATA *)GPTR(ARG(4)));
    platform_present_end();
#if defined(__APPLE__)
    dxvk_present_tap_set_depth(nullptr);
    if (hud_layer_on()) dxvk_present_tap_set_hud(nullptr);
    d3d_scene_depth_reset();
#endif
    stereo_after_present();
    vr180_after_present();
    pace_present();
    platform_present_hook();
    bisect_present();
    RET(hr, 5);
}

void B_IDirect3DDevice9_GetNPatchMode(CPU *c) {
    auto *d = (IDirect3DDevice9 *)com_host(ARG(0));
    fpush(c, d->GetNPatchMode());
    RET(0, 1);
}

void B_IDirect3DSwapChain9_Present(CPU *c) {
    auto *s = (IDirect3DSwapChain9 *)com_host(ARG(0));
    RECT vr = view_rect();
    const RECT *dst = ARG(2) ? (const RECT *)GPTR(ARG(2)) : (vr.left || vr.top) ? &vr : nullptr;
    HRESULT hr = s->Present((const RECT *)GPTR(ARG(1)), dst, nullptr, (const RGNDATA *)GPTR(ARG(4)), ARG(5));
    pace_present();
    platform_present_hook();
    RET(hr, 6);
}

void B_IDirect3DSwapChain9_GetPresentParameters(CPU *c) {
    auto *s = (IDirect3DSwapChain9 *)com_host(ARG(0));
    D3DPRESENT_PARAMETERS pp;
    HRESULT hr = s->GetPresentParameters(&pp);
    uint32_t g = ARG(1);
    M32(g + 0) = pp.BackBufferWidth;
    M32(g + 4) = pp.BackBufferHeight;
    M32(g + 8) = pp.BackBufferFormat;
    M32(g + 12) = pp.BackBufferCount;
    M32(g + 16) = pp.MultiSampleType;
    M32(g + 20) = pp.MultiSampleQuality;
    M32(g + 24) = pp.SwapEffect;
    M32(g + 28) = 0x00010010u;
    M32(g + 32) = pp.Windowed;
    M32(g + 36) = pp.EnableAutoDepthStencil;
    M32(g + 40) = pp.AutoDepthStencilFormat;
    M32(g + 44) = pp.Flags;
    M32(g + 48) = pp.FullScreen_RefreshRateInHz;
    M32(g + 52) = pp.PresentationInterval;
    RET(hr, 2);
}

// Sources may be system-memory textures written through a persistent lock
// pointer; push those writes to the host first.
void B_IDirect3DDevice9_UpdateTexture(CPU *c) {
    auto *dev = (IDirect3DDevice9 *)com_host(ARG(0));
    auto *src = (IDirect3DBaseTexture9 *)com_host(ARG(1));
    auto *dst = (IDirect3DBaseTexture9 *)com_host(ARG(2));
    shadow_flush(src);
    RET(dev->UpdateTexture(src, dst), 3);
}

void B_IDirect3DDevice9_UpdateSurface(CPU *c) {
    auto *dev = (IDirect3DDevice9 *)com_host(ARG(0));
    auto *src = (IDirect3DSurface9 *)com_host(ARG(1));
    auto *dst = (IDirect3DSurface9 *)com_host(ARG(3));
    shadow_flush(src);
    RET(dev->UpdateSurface(src, (const RECT *)GPTR(ARG(2)), dst, (const POINT *)GPTR(ARG(4))), 5);
}

// ---------------------------------------------------------------- locks
// Guest code cannot address host memory, so every lock hands the guest a
// shadow copy in guest memory and copies it back on unlock.
namespace {
struct Shadow { uint32_t guest; void *host; size_t size; DWORD flags; bool persist; pthread_t th; };
// A resource can be locked several times at once (nested locks of buffer
// ranges, or locks from several threads): every lock keeps its own shadow,
// and an unlock ends the newest one taken by the same thread.
std::map<std::pair<void *, uint32_t>, std::vector<Shadow>> g_shadows;
std::mutex g_shadow_lock;

// System-memory textures keep one guest buffer for their whole life: games
// (and Bink's frame buffers) keep writing through the pointer after unlock,
// which is valid on Windows for D3DPOOL_SYSTEMMEM. The buffer is copied to
// the host object on unlock and again before it is used as an update source.
struct Persist { uint32_t guest; size_t size; std::function<void(const uint8_t *)> upload; };
std::map<std::pair<void *, uint32_t>, Persist> g_persist;

uint32_t shadow_begin(void *obj, uint32_t sub, void *hostbits, size_t size, DWORD flags,
                      std::function<void(const uint8_t *)> upload = nullptr) {
    uint32_t g = 0;
    bool persist = upload != nullptr;
    std::lock_guard<std::mutex> l(g_shadow_lock);
    if (persist) {
        auto it = g_persist.find({obj, sub});
        if (it != g_persist.end() && it->second.size == size) {
            g = it->second.guest; // guest copy is authoritative
        } else {
            if (it != g_persist.end()) gfree(it->second.guest);
            g = gmalloc((uint32_t)size + 16);
            if (!g) rt_fatal("out of guest memory for a %zu byte lock", size);
            memcpy(MEM + g, hostbits, size);
            g_persist[{obj, sub}] = Persist{g, size, upload};
        }
    } else {
        g = gmalloc((uint32_t)size + 16);
        if (!g) rt_fatal("out of guest memory for a %zu byte lock", size);
        if (!(flags & D3DLOCK_DISCARD)) memcpy(MEM + g, hostbits, size);
    }
    g_shadows[{obj, sub}].push_back(Shadow{g, hostbits, size, flags, persist, pthread_self()});
    return g;
}

bool shadow_end(void *obj, uint32_t sub) {
    Shadow s;
    {
        std::lock_guard<std::mutex> l(g_shadow_lock);
        auto it = g_shadows.find({obj, sub});
        if (it == g_shadows.end() || it->second.empty()) return false;
        auto &v = it->second;
        size_t k = v.size() - 1;
        for (size_t j = v.size(); j-- > 0;)
            if (pthread_equal(v[j].th, pthread_self())) { k = j; break; }
        s = v[k];
        v.erase(v.begin() + k);
        if (v.empty()) g_shadows.erase(it);
    }
    if (!(s.flags & D3DLOCK_READONLY)) memcpy(s.host, MEM + s.guest, s.size);
    if (!s.persist) gfree(s.guest);
    return true;
}

// Vertex/index buffers keep a guest mirror of their whole contents. A lock
// hands out the mirror at the locked offset and the unlock copies the locked
// range back, so a NOOVERWRITE lock of a big range that writes only part of
// it leaves the rest intact, without reading the (write-combined) mapping.
std::map<void *, std::pair<uint32_t, uint32_t>> g_bufmirror;  // obj -> guest, size

uint32_t buffer_shadow(void *obj, uint32_t total, uint32_t off, void *hostbits, uint32_t size, DWORD flags) {
    std::lock_guard<std::mutex> l(g_shadow_lock);
    auto it = g_bufmirror.find(obj);
    if (it == g_bufmirror.end() || it->second.second != total) {
        if (it != g_bufmirror.end()) gfree(it->second.first);
        uint32_t g = gmalloc(total + 16);
        if (!g) rt_fatal("out of guest memory for a %u byte buffer", total);
        memset(MEM + g, 0, total);
        // the first lock sees what the buffer holds (zero for a new buffer)
        if (!(flags & D3DLOCK_DISCARD)) memcpy(MEM + g + off, hostbits, size);
        it = g_bufmirror.insert_or_assign(obj, std::make_pair(g, total)).first;
    }
    uint32_t g = it->second.first + off;
    g_shadows[{obj, 0}].push_back(Shadow{g, hostbits, size, flags, true, pthread_self()});
    return g;
}
}

// Pushes guest-side writes made since the last unlock into the host object.
void shadow_flush(void *obj) {
    std::vector<std::pair<const uint8_t *, std::function<void(const uint8_t *)>>> todo;
    {
        std::lock_guard<std::mutex> l(g_shadow_lock);
        for (auto &kv : g_persist)
            if (kv.first.first == obj && !g_shadows.count(kv.first)) todo.push_back({MEM + kv.second.guest, kv.second.upload});
    }
    for (auto &t : todo) t.second(t.first);
}

void shadow_forget(void *obj) {
    std::lock_guard<std::mutex> l(g_shadow_lock);
    auto bm = g_bufmirror.find(obj);
    if (bm != g_bufmirror.end()) { gfree(bm->second.first); g_bufmirror.erase(bm); }
    for (auto it = g_persist.begin(); it != g_persist.end();) {
        if (it->first.first == obj) { gfree(it->second.guest); it = g_persist.erase(it); }
        else ++it;
    }
}

namespace {
bool is_block_format(D3DFORMAT f) {
    switch ((uint32_t)f) {
    case D3DFMT_DXT1: case D3DFMT_DXT2: case D3DFMT_DXT3: case D3DFMT_DXT4: case D3DFMT_DXT5:
    case MAKEFOURCC('A', 'T', 'I', '1'): case MAKEFOURCC('A', 'T', 'I', '2'):
        return true;
    default:
        return false;
    }
}

uint32_t format_bits(D3DFORMAT f) {
    switch ((uint32_t)f) {
    case D3DFMT_A8: case D3DFMT_L8: case D3DFMT_P8: case D3DFMT_A4L4: case D3DFMT_R3G3B2: return 8;
    case D3DFMT_R5G6B5: case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5: case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4:
    case D3DFMT_A8L8: case D3DFMT_L16: case D3DFMT_R16F: case D3DFMT_V8U8: case D3DFMT_A8R3G3B2:
    case D3DFMT_D16: case D3DFMT_D16_LOCKABLE: case D3DFMT_L6V5U5: return 16;
    case D3DFMT_R8G8B8: return 24;
    case D3DFMT_A16B16G16R16: case D3DFMT_A16B16G16R16F: case D3DFMT_G32R32F: case D3DFMT_Q16W16V16U16: return 64;
    case D3DFMT_A32B32G32R32F: return 128;
    default: return 32;
    }
}

// Bytes from the first locked byte to the last: with a rect, pBits points at
// its top-left corner, so the last row ends at its right edge, not a full
// pitch later (copying pitch * h would run past the end of the surface).
size_t rect_bytes(const D3DSURFACE_DESC &desc, const RECT *r, INT pitch) {
    uint32_t h = r ? (uint32_t)(r->bottom - r->top) : desc.Height;
    uint32_t w = r ? (uint32_t)(r->right - r->left) : desc.Width;
    size_t row;
    if (is_block_format(desc.Format)) {
        h = (h + 3) / 4;
        bool b8 = desc.Format == D3DFMT_DXT1 || desc.Format == (D3DFORMAT)MAKEFOURCC('A', 'T', 'I', '1');
        row = (size_t)((w + 3) / 4) * (b8 ? 8 : 16);
    } else {
        row = ((size_t)w * format_bits(desc.Format) + 7) / 8;
    }
    if (!h) return 0;
    if (row > (size_t)pitch) row = (size_t)pitch;
    return (size_t)pitch * (h - 1) + row;
}

void lock_rect_common(CPU *c, void *obj, uint32_t sub, const D3DSURFACE_DESC &desc, HRESULT hr,
                      const D3DLOCKED_RECT &lr, const RECT *r, DWORD flags, uint32_t out,
                      std::function<void(const uint8_t *)> upload = nullptr) {
    if (FAILED(hr)) { M32(out) = 0; M32(out + 4) = 0; return; }
    if (desc.Pool != D3DPOOL_SYSTEMMEM || r) upload = nullptr;
    uint32_t g = shadow_begin(obj, sub, lr.pBits, rect_bytes(desc, r, lr.Pitch), flags, upload);
    M32(out) = (uint32_t)lr.Pitch;
    M32(out + 4) = g;
}
}

void B_IDirect3DSurface9_LockRect(CPU *c) {
    auto *s = (IDirect3DSurface9 *)com_host(ARG(0));
    const RECT *r = (const RECT *)GPTR(ARG(2));
    D3DSURFACE_DESC desc;
    s->GetDesc(&desc);
    void *bt; uint32_t bsub; HRESULT hr;
    if (bc_surface_target(s, &bt, &bsub) &&
        bc_lock(bt, bsub, desc.Width, desc.Height, r, ARG(3), ARG(1),
                [&](D3DLOCKED_RECT *l, const RECT *rr) { return s->LockRect(l, rr, ARG(3)); }, &hr))
        RET(hr, 4);
    D3DLOCKED_RECT lr;
    hr = s->LockRect(&lr, r, ARG(3));
    size_t bytes = rect_bytes(desc, nullptr, lr.Pitch);
    lock_rect_common(c, s, 0, desc, hr, lr, r, ARG(3), ARG(1), [s, bytes](const uint8_t *src) {
        D3DLOCKED_RECT l2;
        if (SUCCEEDED(s->LockRect(&l2, nullptr, 0))) {
            memcpy(l2.pBits, src, bytes);
            s->UnlockRect();
        }
    });
    RET(hr, 4);
}

void B_IDirect3DSurface9_UnlockRect(CPU *c) {
    auto *s = (IDirect3DSurface9 *)com_host(ARG(0));
    void *bt; uint32_t bsub;
    if (bc_surface_target(s, &bt, &bsub)) bc_unlock(bt, bsub);
    shadow_end(s, 0);
    RET(s->UnlockRect(), 1);
}

void B_IDirect3DTexture9_LockRect(CPU *c) {
    auto *t = (IDirect3DTexture9 *)com_host(ARG(0));
    uint32_t level = ARG(1);
    const RECT *r = (const RECT *)GPTR(ARG(3));
    D3DSURFACE_DESC desc;
    t->GetLevelDesc(level, &desc);
    HRESULT hr;
    if (bc_lock(t, level, desc.Width, desc.Height, r, ARG(4), ARG(2),
                [&](D3DLOCKED_RECT *l, const RECT *rr) { return t->LockRect(level, l, rr, ARG(4)); }, &hr))
        RET(hr, 5);
    D3DLOCKED_RECT lr;
    hr = t->LockRect(level, &lr, r, ARG(4));
    size_t bytes = rect_bytes(desc, nullptr, lr.Pitch);
    lock_rect_common(c, t, level, desc, hr, lr, r, ARG(4), ARG(2), [t, level, bytes](const uint8_t *src) {
        D3DLOCKED_RECT l2;
        if (SUCCEEDED(t->LockRect(level, &l2, nullptr, 0))) {
            memcpy(l2.pBits, src, bytes);
            t->UnlockRect(level);
        }
    });
    RET(hr, 5);
}

void B_IDirect3DTexture9_UnlockRect(CPU *c) {
    auto *t = (IDirect3DTexture9 *)com_host(ARG(0));
    bc_unlock(t, ARG(1));
    shadow_end(t, ARG(1));
    RET(t->UnlockRect(ARG(1)), 2);
}

void B_IDirect3DCubeTexture9_LockRect(CPU *c) {
    auto *t = (IDirect3DCubeTexture9 *)com_host(ARG(0));
    uint32_t face = ARG(1), level = ARG(2);
    const RECT *r = (const RECT *)GPTR(ARG(4));
    D3DSURFACE_DESC desc;
    t->GetLevelDesc(level, &desc);
    HRESULT hr;
    if (bc_lock(t, face << 16 | level, desc.Width, desc.Height, r, ARG(5), ARG(3),
                [&](D3DLOCKED_RECT *l, const RECT *rr) { return t->LockRect((D3DCUBEMAP_FACES)face, level, l, rr, ARG(5)); }, &hr))
        RET(hr, 6);
    D3DLOCKED_RECT lr;
    hr = t->LockRect((D3DCUBEMAP_FACES)face, level, &lr, r, ARG(5));
    lock_rect_common(c, t, face << 16 | level, desc, hr, lr, r, ARG(5), ARG(3));
    RET(hr, 6);
}

void B_IDirect3DCubeTexture9_UnlockRect(CPU *c) {
    auto *t = (IDirect3DCubeTexture9 *)com_host(ARG(0));
    bc_unlock(t, ARG(1) << 16 | ARG(2));
    shadow_end(t, ARG(1) << 16 | ARG(2));
    RET(t->UnlockRect((D3DCUBEMAP_FACES)ARG(1), ARG(2)), 3);
}

static void lock_box_common(void *obj, uint32_t sub, const D3DVOLUME_DESC &desc, HRESULT hr,
                            const D3DLOCKED_BOX &lb, const D3DBOX *b, DWORD flags, uint32_t out) {
    if (FAILED(hr)) { M32(out) = M32(out + 4) = M32(out + 8) = 0; return; }
    uint32_t depth = b ? b->Back - b->Front : desc.Depth;
    size_t size = (size_t)lb.SlicePitch * depth;
    uint32_t g = shadow_begin(obj, sub, lb.pBits, size, flags);
    M32(out) = (uint32_t)lb.RowPitch;
    M32(out + 4) = (uint32_t)lb.SlicePitch;
    M32(out + 8) = g;
}

void B_IDirect3DVolumeTexture9_LockBox(CPU *c) {
    auto *t = (IDirect3DVolumeTexture9 *)com_host(ARG(0));
    D3DVOLUME_DESC desc;
    t->GetLevelDesc(ARG(1), &desc);
    D3DLOCKED_BOX lb;
    const D3DBOX *b = (const D3DBOX *)GPTR(ARG(3));
    HRESULT hr = t->LockBox(ARG(1), &lb, b, ARG(4));
    lock_box_common(t, ARG(1), desc, hr, lb, b, ARG(4), ARG(2));
    RET(hr, 5);
}

void B_IDirect3DVolumeTexture9_UnlockBox(CPU *c) {
    auto *t = (IDirect3DVolumeTexture9 *)com_host(ARG(0));
    shadow_end(t, ARG(1));
    RET(t->UnlockBox(ARG(1)), 2);
}

void B_IDirect3DVolume9_LockBox(CPU *c) {
    auto *v = (IDirect3DVolume9 *)com_host(ARG(0));
    D3DVOLUME_DESC desc;
    v->GetDesc(&desc);
    D3DLOCKED_BOX lb;
    const D3DBOX *b = (const D3DBOX *)GPTR(ARG(2));
    HRESULT hr = v->LockBox(&lb, b, ARG(3));
    lock_box_common(v, 0, desc, hr, lb, b, ARG(3), ARG(1));
    RET(hr, 4);
}

void B_IDirect3DVolume9_UnlockBox(CPU *c) {
    auto *v = (IDirect3DVolume9 *)com_host(ARG(0));
    shadow_end(v, 0);
    RET(v->UnlockBox(), 1);
}

template <class B, class D>
static void buffer_lock(CPU *c) {
    auto *b = (B *)com_host(ARG(0));
    uint32_t off = ARG(1), size = ARG(2), flags = ARG(4);
    D desc;
    b->GetDesc(&desc);
    if (off > desc.Size) off = desc.Size;
    if (size == 0 || (uint64_t)off + size > desc.Size) size = desc.Size - off;
    void *p = nullptr;
    HRESULT hr = b->Lock(off, size, &p, flags);
    if (FAILED(hr) || !p) { M32(ARG(3)) = 0; RET(hr, 5); }
    M32(ARG(3)) = buffer_shadow(b, desc.Size, off, p, size, flags);
    RET(hr, 5);
}

template <class B>
static void buffer_unlock(CPU *c) {
    auto *b = (B *)com_host(ARG(0));
    shadow_end(b, 0);
    RET(b->Unlock(), 1);
}

void B_IDirect3DVertexBuffer9_Lock(CPU *c) { buffer_lock<IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC>(c); }
void B_IDirect3DVertexBuffer9_Unlock(CPU *c) { buffer_unlock<IDirect3DVertexBuffer9>(c); }
void B_IDirect3DIndexBuffer9_Lock(CPU *c) { buffer_lock<IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC>(c); }
void B_IDirect3DIndexBuffer9_Unlock(CPU *c) { buffer_unlock<IDirect3DIndexBuffer9>(c); }

// ---------------------------------------------------------------- misc

void B_IDirect3DSurface9_GetContainer(CPU *c) {
    auto *s = (IDirect3DSurface9 *)com_host(ARG(0));
    GUID iid;
    memcpy(&iid, GPTR(ARG(1)), sizeof iid);
    void *out = nullptr;
    HRESULT hr = s->GetContainer(iid, &out);
    int iface = d3d9_iface_from_iid(iid);
    M32(ARG(2)) = SUCCEEDED(hr) && out && iface >= 0 ? d3d9_wrap(out, iface) : 0;
    RET(hr, 3);
}

void B_IDirect3DVolume9_GetContainer(CPU *c) {
    auto *v = (IDirect3DVolume9 *)com_host(ARG(0));
    GUID iid;
    memcpy(&iid, GPTR(ARG(1)), sizeof iid);
    void *out = nullptr;
    HRESULT hr = v->GetContainer(iid, &out);
    int iface = d3d9_iface_from_iid(iid);
    M32(ARG(2)) = SUCCEEDED(hr) && out && iface >= 0 ? d3d9_wrap(out, iface) : 0;
    RET(hr, 3);
}

void B_IDirect3DSurface9_GetDC(CPU *c) { RET(D3DERR_INVALIDCALL, 2); }
void B_IDirect3DSurface9_ReleaseDC(CPU *c) { RET(D3DERR_INVALIDCALL, 2); }

// ---------------------------------------------------------------- entry point
void d3d9_register_vtables(void);

static void shim_Direct3DCreate9(CPU *c) {
    static bool init = false;
    if (!init) { d3d9_register_vtables(); init = true; }
    LOG("Direct3DCreate9(%u)", ARG(0));
    rt_host_affinity_begin();
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    rt_host_affinity_end();
    RET(d3d9_wrap(d3d, IFACE_IDirect3D9), 1);
}

static const ShimDef defs[] = {
    {"d3d9.dll", "Direct3DCreate9", shim_Direct3DCreate9},
    {nullptr, nullptr, nullptr},
};

extern "C" void d3d9_init(void) { rt_register_shims(defs); }
