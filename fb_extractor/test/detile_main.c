// Checks the X-tile copy in kernel.c (copy_x_tiled_pages) against:
//   - the X-tiling layout by definition, for every size (correctness)
//   - the original byte-by-byte convert_tiled_to_linear, wherever the
//     original was correct (equivalence)
// Appended after the shims and the functions extracted from kernel.c (see the
// Makefile), so it tests the module's own code.
//
// The original bounds-checks against the linear size, so when the height is
// not a multiple of 8 it leaves part of the last tile row zero (black). That
// case is reported, not counted as a failure of the new code.
static double ms(struct timespec a, struct timespec b) { return (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6; }

int main(void) {
    struct { uint32_t w, h, pitch; } c[] = {
        {1920, 1080, 7680}, {1280, 720, 5120}, {1366, 768, 5632},
        {3840, 1080, 15360}, {1600, 900, 6656}, {640, 480, 2560},
    };
    int failed = 0;
    for (unsigned k = 0; k < sizeof c / sizeof *c; k++) {
        uint32_t w = c[k].w, h = c[k].h, p = c[k].pitch;
        size_t sz = (size_t)DIV_ROUND_UP(h, 8) * 8 * p, out = (size_t)w * h * 4;
        uint8_t *src = malloc(sz), *orig = calloc(out, 1), *fast = calloc(out, 1), *def = malloc(out);
        for (size_t i = 0; i < sz; i++) src[i] = (uint8_t)(i * 2654435761u >> 13);
        for (size_t y = 0; y < h; y++)                    /* X tiling, by definition */
            for (size_t xb = 0; xb < (size_t)w * 4; xb++)
                def[y * w * 4 + xb] = src[(y / 8) * (p / 512) * 4096 + (xb / 512) * 4096 + (y % 8) * 512 + xb % 512];
        struct address_space m = { src };
        struct timespec t0, t1, t2;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        convert_tiled_to_linear(src, orig, w, h, p, INTEL_TILING_X);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        int r = copy_x_tiled_pages(&m, sz / PAGE_SIZE, fast, w, h, p);
        clock_gettime(CLOCK_MONOTONIC, &t2);

        int correct = r == 0 && !memcmp(fast, def, out);
        int same_as_orig = !memcmp(fast, orig, out);
        printf("%4ux%-4u pitch %5u: %s, %s  (original %.2f ms, new %.2f ms)\n", w, h, p,
               correct ? "correct" : "WRONG",
               same_as_orig ? "identical to original"
                            : h % 8 ? "differs from original (original leaves last partial tile row black)"
                                    : "DIFFERS FROM ORIGINAL",
               ms(t0, t1), ms(t1, t2));
        if (!correct || (!same_as_orig && h % 8 == 0)) failed++;
        free(src); free(orig); free(fast); free(def);
    }
    printf(failed ? "FAIL\n" : "PASS\n");
    return failed != 0;
}
