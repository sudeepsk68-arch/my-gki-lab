#include <android/native_window.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

// Non-trivial copy/dtor matches android::sp<T> ARM64 indirect return ABI (x8).
struct StrongPtr {
    void *ptr;
    StrongPtr() : ptr(nullptr) {}
    StrongPtr(const StrongPtr &o) : ptr(o.ptr) {}
    ~StrongPtr() {}
};

template <typename T>
static bool load_sym(void *lib, const char *sym, T &out) {
    out = reinterpret_cast<T>(dlsym(lib, sym));
    if (!out) {
        printf("FAIL: missing symbol %s\n", sym);
        return false;
    }
    return true;
}

 static ANativeWindow *extract_native_window(void *surface_obj) {
    if (!surface_obj) return nullptr;
    // ANDROID_NATIVE_WINDOW_MAGIC = '_wnd' (0x5f776e64)
    constexpr uint32_t kWinMagic = 0x5f776e64;
    auto *base = reinterpret_cast<uint8_t *>(surface_obj);
    for (size_t off = 0; off <= 256; off += 4) {
        uint32_t magic = 0;
        memcpy(&magic, base + off, sizeof(magic));
        if (magic == kWinMagic) {
            printf("Found ANativeWindow at Surface+%zu\n", off);
            return reinterpret_cast<ANativeWindow *>(base + off);
        }
    }
    printf("Surface header dump:");
    for (size_t off = 0; off < 64; off += 4) {
        uint32_t word = 0;
        memcpy(&word, base + off, sizeof(word));
        printf(" %08x", word);
    }
    printf("\n");
    return nullptr;
}


static void draw_test_frame(ANativeWindow *win, int32_t w, int32_t h) {
    ANativeWindow_Buffer buf{};
    if (ANativeWindow_lock(win, &buf, nullptr) != 0 || !buf.bits) {
        printf("FAIL: ANativeWindow_lock failed\n");
        return;
    }

    auto *px = reinterpret_cast<uint32_t *>(buf.bits);
    for (int32_t y = 0; y < buf.height; ++y) {
        memset(px + y * buf.stride, 0, static_cast<size_t>(buf.width) * sizeof(uint32_t));
    }

    // RGBA_8888 little-endian (ABGR): bright opaque green
    constexpr uint32_t kGreen = 0xFF00FF40;
    constexpr uint32_t kRed   = 0xFF2020FF;

    int32_t cx = buf.width / 2;
    int32_t cy = buf.height / 2;
    int32_t half = 200;
    int32_t thick = 6;

    int32_t x0 = (cx - half > 0) ? cx - half : 0;
    int32_t x1 = (cx + half < buf.width) ? cx + half : buf.width - 1;
    int32_t y0 = (cy - half > 0) ? cy - half : 0;
    int32_t y1 = (cy + half < buf.height) ? cy + half : buf.height - 1;

    // Draw green border box
    for (int32_t y = y0; y <= y1; ++y) {
        bool horiz_edge = (y < y0 + thick) || (y > y1 - thick);
        for (int32_t x = x0; x <= x1; ++x) {
            bool vert_edge = (x < x0 + thick) || (x > x1 - thick);
            if (horiz_edge || vert_edge) {
                px[y * buf.stride + x] = kGreen;
            }
        }
    }

    // Draw red center crosshair
    for (int32_t d = -24; d <= 24; ++d) {
        if (cx + d >= 0 && cx + d < buf.width) {
            px[cy * buf.stride + (cx + d)] = kRed;
            if (cy + 1 < buf.height) px[(cy + 1) * buf.stride + (cx + d)] = kRed;
        }
        if (cy + d >= 0 && cy + d < buf.height) {
            px[(cy + d) * buf.stride + cx] = kRed;
            if (cx + 1 < buf.width) px[(cy + d) * buf.stride + (cx + 1)] = kRed;
        }
    }

    ANativeWindow_unlockAndPost(win);
}

int main() {
    void *libutils = dlopen("/system/lib64/libutils.so", RTLD_NOW);
    void *libgui = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    if (!libutils || !libgui) {
        printf("FAIL: dlopen failed: %s\n", dlerror());
        return 1;
    }

    using String8CtorFn = void (*)(void *, const char *);
    using IncStrongFn = void (*)(const void *, const void *);
    using SccCtorFn = void (*)(void *);
    using MetaCtorFn = void (*)(void *);
    using CreateSurfaceCheckedFn = int32_t (*)(
        void *, const void *, uint32_t, uint32_t, int32_t,
        StrongPtr *, int32_t, const StrongPtr *, void *, uint32_t *);
    using GetSurfaceFn = StrongPtr (*)(void *);
    using TxCtorFn = void (*)(void *);
    using TxSetLayerFn = void *(*)(void *, const StrongPtr *, int32_t);
    using TxSetPosFn = void *(*)(void *, const StrongPtr *, float, float);
    using TxSetAlphaFn = void *(*)(void *, const StrongPtr *, float);
    using TxSetFlagsFn = void *(*)(void *, const StrongPtr *, uint32_t, uint32_t);
    using TxApplyFn = int32_t (*)(void *, bool, bool);

    String8CtorFn str8_ctor = nullptr;
    IncStrongFn inc_strong = nullptr;
    SccCtorFn scc_ctor = nullptr;
    MetaCtorFn meta_ctor = nullptr;
    CreateSurfaceCheckedFn create_checked = nullptr;
    GetSurfaceFn get_surface = nullptr;
    GetSurfaceFn create_surface_fallback = nullptr;
    TxCtorFn tx_ctor = nullptr;
    TxSetLayerFn tx_set_layer = nullptr;
    TxSetPosFn tx_set_pos = nullptr;
    TxSetAlphaFn tx_set_alpha = nullptr;
    TxSetFlagsFn tx_set_flags = nullptr;
    TxApplyFn tx_apply = nullptr;

    bool ok = true;
    ok &= load_sym(libutils, "_ZN7android7String8C1EPKc", str8_ctor);
    ok &= load_sym(libutils, "_ZNK7android7RefBase9incStrongEPKv", inc_strong);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClientC1Ev", scc_ctor);
    ok &= load_sym(libgui, "_ZN7android3gui13LayerMetadataC1Ev", meta_ctor);
    ok &= load_sym(
        libgui,
        "_ZN7android21SurfaceComposerClient20createSurfaceCheckedERKNS_7String8EjjiPNS_2spINS_14SurfaceControlEEEiRKNS4_INS_7IBinderEEENS_3gui13LayerMetadataEPj",
        create_checked);
    ok &= load_sym(libgui, "_ZN7android14SurfaceControl10getSurfaceEv", get_surface);
    ok &= load_sym(libgui, "_ZN7android14SurfaceControl13createSurfaceEv", create_surface_fallback);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11TransactionC1Ev", tx_ctor);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setLayerERKNS_2spINS_14SurfaceControlEEEi", tx_set_layer);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction11setPositionERKNS_2spINS_14SurfaceControlEEEff", tx_set_pos);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setAlphaERKNS_2spINS_14SurfaceControlEEEf", tx_set_alpha);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setFlagsERKNS_2spINS_14SurfaceControlEEEjj", tx_set_flags);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction5applyEbb", tx_apply);
    if (!ok) return 1;

    // Heap-allocate SurfaceComposerClient and trigger onFirstRef() via incStrong
    void *client = calloc(1, 1024);
    scc_ctor(client);
    inc_strong(client, client);

    alignas(8) uint8_t name_buf[64] = {0};
    str8_ctor(name_buf, "kdisp_ovl");

    alignas(16) uint8_t meta_buf[256] = {0};
    meta_ctor(meta_buf);

    constexpr uint32_t kW = 1600;
    constexpr uint32_t kH = 2560;
    StrongPtr sc{};
    StrongPtr no_parent{};

    int32_t err = create_checked(
        client, name_buf, kW, kH, WINDOW_FORMAT_RGBA_8888,
        &sc, 0, &no_parent, meta_buf, nullptr);
    if (err != 0 || !sc.ptr) {
        printf("FAIL: createSurfaceChecked err=%d sc=%p\n", err, sc.ptr);
        return 1;
    }
    printf("SurfaceControl created: %p (PASS)\n", sc.ptr);

    // Show overlay on top (z = INT32_MAX, clear eLayerHidden = 0x01)
    void *tx = calloc(1, 4096);
    tx_ctor(tx);
    tx_set_layer(tx, &sc, 0x7fffffff);
    tx_set_pos(tx, &sc, 0.0f, 0.0f);
    tx_set_alpha(tx, &sc, 1.0f);
    tx_set_flags(tx, &sc, 0, 1);
    err = tx_apply(tx, true, false);
    printf("Transaction apply err=%d\n", err);

    StrongPtr surf = get_surface(sc.ptr);
    if (!surf.ptr) {
        surf = create_surface_fallback(sc.ptr);
    }
    if (!surf.ptr) {
        printf("FAIL: SurfaceControl::getSurface returned null\n");
        return 1;
    }

    ANativeWindow *win = extract_native_window(surf.ptr);
    if (!win) {
        printf("FAIL: ANativeWindow magic not found in Surface %p\n", surf.ptr);
        return 1;
    }

    ANativeWindow_setBuffersGeometry(win, kW, kH, WINDOW_FORMAT_RGBA_8888);
    printf("Drawing green box + red crosshair for 8 seconds (try tapping screen)...\n");
    draw_test_frame(win, kW, kH);
    sleep(8);

    // Hide cleanly before exiting
    void *tx_hide = calloc(1, 4096);
    tx_ctor(tx_hide);
    tx_set_flags(tx_hide, &sc, 1, 1);
    tx_apply(tx_hide, true, false);
    printf("Overlay hidden cleanly (PASS)\n");
    return 0;
}
