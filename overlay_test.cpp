#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/native_window.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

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
    constexpr uint32_t kWinMagic = 0x5f776e64; // '_wnd'
    auto *base = reinterpret_cast<uint8_t *>(surface_obj);
    for (size_t off = 0; off <= 256; off += 4) {
        uint32_t magic = 0;
        memcpy(&magic, base + off, sizeof(magic));
        if (magic == kWinMagic) {
            printf("Found ANativeWindow at Surface+%zu\n", off);
            return reinterpret_cast<ANativeWindow *>(base + off);
        }
    }
    return nullptr;
}

static void fill_rect(int x, int y, int w, int h, float r, float g, float b, float a) {
    glScissor(x, y, w, h);
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
}

static void draw_box(int cx, int cy, int half, int thick, float r, float g, float b, float a) {
    int x0 = cx - half;
    int y0 = cy - half;
    int size = half * 2;
    fill_rect(x0, y0, size, thick, r, g, b, a);
    fill_rect(x0, y0 + size - thick, size, thick, r, g, b, a);
    fill_rect(x0, y0, thick, size, r, g, b, a);
    fill_rect(x0 + size - thick, y0, thick, size, r, g, b, a);
}

int main() {
    void *libbinder = dlopen("/system/lib64/libbinder.so", RTLD_NOW);
    void *libutils  = dlopen("/system/lib64/libutils.so", RTLD_NOW);
    void *libgui    = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    if (!libbinder || !libutils || !libgui) {
        printf("FAIL: dlopen failed: %s\n", dlerror());
        return 1;
    }

    using PsSelfFn = StrongPtr (*)();
    using PsStartPoolFn = void (*)(void *);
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
    using TxSetLayerStackFn = void *(*)(void *, const StrongPtr *, uint32_t);
    using TxSetPosFn = void *(*)(void *, const StrongPtr *, float, float);
    using TxSetCropFn = void *(*)(void *, const StrongPtr *, const int32_t *);
    using TxSetAlphaFn = void *(*)(void *, const StrongPtr *, float);
    using TxSetFlagsFn = void *(*)(void *, const StrongPtr *, uint32_t, uint32_t);
    using TxSetTrustedFn = void *(*)(void *, const StrongPtr *, bool);
    using TxShowFn = void *(*)(void *, const StrongPtr *);
    using TxApplyFn = int32_t (*)(void *, bool, bool);

    PsSelfFn ps_self = nullptr;
    PsStartPoolFn ps_start_pool = nullptr;
    String8CtorFn str8_ctor = nullptr;
    IncStrongFn inc_strong = nullptr;
    SccCtorFn scc_ctor = nullptr;
    MetaCtorFn meta_ctor = nullptr;
    CreateSurfaceCheckedFn create_checked = nullptr;
    GetSurfaceFn get_surface = nullptr;
    TxCtorFn tx_ctor = nullptr;
    TxSetLayerFn tx_set_layer = nullptr;
    TxSetLayerStackFn tx_set_stack = nullptr;
    TxSetPosFn tx_set_pos = nullptr;
    TxSetCropFn tx_set_crop = nullptr;
    TxSetAlphaFn tx_set_alpha = nullptr;
    TxSetFlagsFn tx_set_flags = nullptr;
    TxSetTrustedFn tx_set_trusted = nullptr;
    TxShowFn tx_show = nullptr;
    TxApplyFn tx_apply = nullptr;

    bool ok = true;
    ok &= load_sym(libbinder, "_ZN7android12ProcessState4selfEv", ps_self);
    ok &= load_sym(libbinder, "_ZN7android12ProcessState15startThreadPoolEv", ps_start_pool);
    ok &= load_sym(libutils,  "_ZN7android7String8C1EPKc", str8_ctor);
    ok &= load_sym(libutils,  "_ZNK7android7RefBase9incStrongEPKv", inc_strong);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClientC1Ev", scc_ctor);
    ok &= load_sym(libgui,    "_ZN7android3gui13LayerMetadataC1Ev", meta_ctor);
    ok &= load_sym(
        libgui,
        "_ZN7android21SurfaceComposerClient20createSurfaceCheckedERKNS_7String8EjjiPNS_2spINS_14SurfaceControlEEEiRKNS4_INS_7IBinderEEENS_3gui13LayerMetadataEPj",
        create_checked);
    ok &= load_sym(libgui, "_ZN7android14SurfaceControl10getSurfaceEv", get_surface);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11TransactionC1Ev", tx_ctor);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setLayerERKNS_2spINS_14SurfaceControlEEEi", tx_set_layer);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction13setLayerStackERKNS_2spINS_14SurfaceControlEEENS_2ui10LayerStackE", tx_set_stack);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction11setPositionERKNS_2spINS_14SurfaceControlEEEff", tx_set_pos);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction7setCropERKNS_2spINS_14SurfaceControlEEERKNS_4RectE", tx_set_crop);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setAlphaERKNS_2spINS_14SurfaceControlEEEf", tx_set_alpha);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setFlagsERKNS_2spINS_14SurfaceControlEEEjj", tx_set_flags);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction17setTrustedOverlayERKNS_2spINS_14SurfaceControlEEEb", tx_set_trusted);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction4showERKNS_2spINS_14SurfaceControlEEE", tx_show);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction5applyEbb", tx_apply);
    if (!ok) return 1;

    StrongPtr ps = ps_self();
    if (ps.ptr) ps_start_pool(ps.ptr);

    void *client = calloc(1, 1024);
    scc_ctor(client);
    inc_strong(client, client);

    alignas(8) uint8_t name_buf[64] = {0};
    str8_ctor(name_buf, "kdisp_ovl");

    alignas(16) uint8_t meta_buf[256] = {0};
    meta_ctor(meta_buf);

    // Square 2560x2560 covers full screen in both landscape and portrait
    constexpr uint32_t kW = 2560;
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

    const int32_t crop[4] = {0, 0, static_cast<int32_t>(kW), static_cast<int32_t>(kH)};
    void *tx = calloc(1, 4096);
    tx_ctor(tx);
    tx_set_layer(tx, &sc, 0x7fffffff);
    tx_set_stack(tx, &sc, 0);
    tx_set_pos(tx, &sc, 0.0f, 0.0f);
    tx_set_crop(tx, &sc, crop);
    tx_set_alpha(tx, &sc, 1.0f);
    tx_set_trusted(tx, &sc, true);
    tx_set_flags(tx, &sc, 0, 1);
    tx_show(tx, &sc);
    err = tx_apply(tx, true, false);
    printf("SurfaceControl=%p Transaction apply err=%d\n", sc.ptr, err);

    StrongPtr surf = get_surface(sc.ptr);
    ANativeWindow *win = extract_native_window(surf.ptr);
    if (!win) {
        printf("FAIL: ANativeWindow not found\n");
        return 1;
    }

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr)) {
        printf("FAIL: eglInitialize failed (0x%x)\n", eglGetError());
        return 1;
    }

    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = nullptr;
    EGLint num_cfg = 0;
    if (!eglChooseConfig(dpy, cfg_attribs, &cfg, 1, &num_cfg) || num_cfg < 1) {
        printf("FAIL: eglChooseConfig failed (0x%x)\n", eglGetError());
        return 1;
    }

    EGLint format = 0;
    eglGetConfigAttrib(dpy, cfg, EGL_NATIVE_VISUAL_ID, &format);
    ANativeWindow_setBuffersGeometry(win, kW, kH, format);

    EGLSurface egl_surf = eglCreateWindowSurface(dpy, cfg, win, nullptr);
    if (egl_surf == EGL_NO_SURFACE) {
        printf("FAIL: eglCreateWindowSurface failed (0x%x)\n", eglGetError());
        return 1;
    }

    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext egl_ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attribs);
    if (egl_ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, egl_surf, egl_surf, egl_ctx)) {
        printf("FAIL: eglCreateContext/MakeCurrent failed (0x%x)\n", eglGetError());
        return 1;
    }

    EGLint sw = 0, sh = 0;
    eglQuerySurface(dpy, egl_surf, EGL_WIDTH, &sw);
    eglQuerySurface(dpy, egl_surf, EGL_HEIGHT, &sh);
    printf("EGL GPU Overlay PASS: %dx%d (rendering 8 seconds...)\n", sw, sh);

    glViewport(0, 0, sw, sh);
    for (int f = 0; f < 160; ++f) {
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        glEnable(GL_SCISSOR_TEST);
        // Green box + red crosshair at (1280, 800)
        draw_box(1280, 800, 180, 10, 0.0f, 1.0f, 0.25f, 1.0f);
        fill_rect(1240, 796, 80, 8, 1.0f, 0.1f, 0.1f, 1.0f);
        fill_rect(1276, 760, 8, 80, 1.0f, 0.1f, 0.1f, 1.0f);

        // Cyan box at (800, 1280)
        draw_box(800, 1280, 180, 10, 0.0f, 1.0f, 1.0f, 1.0f);

        // Yellow origin marker near (100, 100)
        fill_rect(100, 100, 90, 90, 1.0f, 1.0f, 0.0f, 1.0f);

        eglSwapBuffers(dpy, egl_surf);
        usleep(50000);
    }

    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(dpy, egl_surf);
    eglDestroyContext(dpy, egl_ctx);
    eglTerminate(dpy);

    void *tx_hide = calloc(1, 4096);
    tx_ctor(tx_hide);
    tx_set_flags(tx_hide, &sc, 1, 1);
    tx_apply(tx_hide, true, false);
    printf("Overlay hidden cleanly (PASS)\n");
    return 0;
}
