// Minimal TrueType reader and rasterizer, enough to draw UIKit labels without a text engine.
//
// The compositor normally hands text to the host's Paint/Canvas over JNI, but the command-line loader has no host: the
// weak `host_text_draw` is null there and every label came out blank. Android always ships a few TrueType fonts in
// /system/fonts, so this reads one of them directly: the table directory, `cmap` (formats 4 and 12), `loca`/`glyf` for
// outlines (simple and composite glyphs), `hmtx` for advances and `head`/`hhea` for metrics. Outlines are flattened to
// line segments and scan-converted with 4x4 supersampling, which is what makes digit edges look smooth at phone sizes
// instead of stair-stepped.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

// build_apk.sh compiles the loader with -fvisibility=hidden, so every declaration another translation unit calls needs
// default visibility: without it the definition stays local to ttf.cpp, the shared library keeps an undefined reference
// and dlopen fails on the device with "cannot locate symbol _ZN3ttf7advanceERKNS_4FontEjd".
#if defined(__GNUC__)
#define XNUROID_TTF_API __attribute__((visibility("default")))
#else
#define XNUROID_TTF_API
#endif

namespace ttf {

struct Font {
    std::vector<uint8_t> data;
    int units_per_em = 1024;
    int ascender = 0, descender = 0, line_gap = 0;
    int num_glyphs = 0;
    int index_to_loc_format = 0;
    int num_h_metrics = 0;
    const uint8_t* cmap = nullptr;      // the chosen subtable
    uint32_t cmap_format = 0;
    const uint8_t* loca = nullptr;
    const uint8_t* glyf = nullptr;
    int glyf_len = 0;
    const uint8_t* hmtx = nullptr;
    int hmtx_len = 0;
    bool valid = false;
};

// Loads the first of `candidates` that parses (absolute paths). Returns false if none do.
XNUROID_TTF_API bool load(Font& f, const std::vector<const char*>& candidates);

// Advance width of `cp` in pixels at `size` (plus `kerning`-free tracking of zero).
XNUROID_TTF_API double advance(const Font& f, uint32_t cp, double size);

// Rasterizes one code point into an 8-bit coverage bitmap. `xoff`/`yoff` is the offset of the bitmap's top-left from
// the pen position's baseline origin (y grows down, so yoff is negative above the baseline).
XNUROID_TTF_API bool rasterize(const Font& f, uint32_t cp, double size, std::vector<uint8_t>& cov, int& w, int& h, int& xoff,
                               int& yoff);

// Line metrics in pixels at `size`.
XNUROID_TTF_API void metrics(const Font& f, double size, double& ascent, double& descent);

}  // namespace ttf
