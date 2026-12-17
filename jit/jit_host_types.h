/* The verified compile entry validates the complete module. This bounded scan
 * supplies register-class hints and raw argument checks by canonical type ID. */
static int read_uleb(const uint8_t **p, const uint8_t *end, uint32_t *out) {
    uint32_t n = 0;
    for (unsigned shift = 0; shift <= 28 && *p < end; shift += 7) {
        unsigned b = *(*p)++;
        if (shift == 28 && b > 15) return 0;
        n |= (b & 127u) << shift;
        if (!(b & 128u)) {
            *out = n;
            return 1;
        }
    }
    return 0;
}

static void fp_types(const uint8_t *wasm, size_t len, uint32_t *types, uint64_t *narrow, int packed) {
    if (len < 8) return;
    const uint8_t *p = wasm + 8, *end = wasm + len;
    while (p < end) {
        unsigned id = *p++;
        uint32_t size, count;
        if (!read_uleb(&p, end, &size) || size > (size_t)(end - p)) return;
        if (id == 0) { p += size; continue; }
        if (id != 1) return;
        end = p + size;
        if (!read_uleb(&p, end, &count) || count > 512) return;
        for (unsigned i = 0; i < count; ++i) {
            if (p == end || *p++ != 0x60) return;
            uint64_t fp[2] = {0}, wide[2] = {0}, mask = 0;
            int small = 1;
            for (unsigned part = 0; part < 2; ++part) {
                uint32_t n;
                if (!read_uleb(&p, end, &n) || n > (size_t)(end - p)) return;
                /* A v128 occupies two integer slots. Keep the host's full narrow
                 * mask even when the native register hint uses fewer bits. */
                unsigned slot = 0, limit = part ? 8u : CW_JIT_MAX_PARAMS;
                for (uint32_t k = 0; small && k < n; ++k) {
                    unsigned slots = p[k] == 0x7b ? 2u : 1u;
                    if (slot + slots > limit) { small = 0; break; }
                    uint64_t bit = UINT64_C(1) << slot;
                    if (p[k] == 0x7d || p[k] == 0x7c) fp[part] |= bit;
                    if (p[k] == 0x7c) wide[part] |= bit;
                    if (!part && (p[k] == 0x7f || p[k] == 0x7d)) mask |= bit;
                    slot += slots;
                }
                if (packed && slot > 8) small = 0;
                p += n;
            }
            narrow[i] = mask;
            if (!small) continue;
            if (packed) {
                types[i] = (uint32_t)(fp[0] | (fp[1] << 8) | (wide[0] << 16) | (wide[1] << 24));
            } else {
                /* Slots 32..63 travel as raw bits via the integer ABI. */
                types[i] = (uint32_t)fp[0];
                types[512 + i] = (uint32_t)wide[0];
                types[1024 + i] = (uint32_t)(fp[1] | (wide[1] << 8));
            }
        }
        return;
    }
}
