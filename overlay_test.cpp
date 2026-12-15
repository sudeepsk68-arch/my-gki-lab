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

