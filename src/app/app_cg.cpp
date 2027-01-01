// App mode CoreGraphics and UIImage: bitmap contexts, a CgBI/standard PNG decoder (iOS ships byte-swapped,
// premultiplied "CgBI" PNGs that Android's decoder rejects) and JPEG through Android's AImageDecoder, plus the
// CGGeometry helpers, color spaces, data providers and gradients a 2-D iOS game touches.
#include "app.hpp"
#include "app_car.hpp"
#include "app_text.hpp"

#include <android/imagedecoder.h>
#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <map>
#include <mutex>

// the host's text engine (android_app.cpp); absent in the command-line host
extern "C" int host_text_measure(const uint16_t* text, int len, float size, float* width, float* ascent, float* descent, float* leading) __attribute__((weak));
extern "C" int host_text_draw(const uint16_t* text, int len, float size, uint32_t rgba, uint8_t* dst, int w, int h, float x, float y) __attribute__((weak));

namespace app {

bool color_components(id c, double rgba[4]);   // app_uikit.cpp

namespace {

struct Bitmap {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;   // RGBA8, top-down, premultiplied unless `straight`
    bool straight = false;       // as a plain PNG with alpha holds it; drawing converts it first (image_bitmap)
    int scale = 1;
};

// ---- PNG (standard + Apple CgBI) ----
uint32_t rd_be(const uint8_t* p) { return static_cast<uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

int paeth(int a, int b, int c) {
    int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}
void unfilter(std::vector<uint8_t>& raw, int w, int h, int bpp, int stride) {
    for (int y = 0; y < h; ++y) {
        uint8_t* row = raw.data() + y * (stride + 1);
        uint8_t f = row[0];
        uint8_t* cur = row + 1;
        uint8_t* prev = y ? row - stride : nullptr;
        for (int x = 0; x < stride; ++x) {
            int a = x >= bpp ? cur[x - bpp] : 0;
            int b = prev ? prev[x] : 0;
            int c = (prev && x >= bpp) ? prev[x - bpp] : 0;
            int v = cur[x];
            switch (f) {
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: v += paeth(a, b, c); break;
                default: break;
            }
            cur[x] = static_cast<uint8_t>(v);
        }
    }
}

bool decode_png(const uint8_t* p, size_t n, Bitmap& out) {
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (n < 8 || std::memcmp(p, sig, 8) != 0) return false;
    size_t i = 8;
    int w = 0, h = 0, depth = 0, color = 0;
    bool cgbi = false, interlaced = false;
    std::vector<uint8_t> idat;
    std::vector<uint8_t> palette, trns;
    while (i + 8 <= n) {
        uint32_t len = rd_be(p + i);
        const uint8_t* type = p + i + 4;
        const uint8_t* body = p + i + 8;
        if (i + 12 + len > n) break;
        if (!std::memcmp(type, "CgBI", 4)) cgbi = true;
        else if (!std::memcmp(type, "IHDR", 4)) {
            w = static_cast<int>(rd_be(body)); h = static_cast<int>(rd_be(body + 4));
            depth = body[8]; color = body[9]; interlaced = body[12] != 0;
        } else if (!std::memcmp(type, "PLTE", 4)) {
            palette.assign(body, body + len);
        } else if (!std::memcmp(type, "tRNS", 4)) {
            trns.assign(body, body + len);
        } else if (!std::memcmp(type, "IDAT", 4)) {
            idat.insert(idat.end(), body, body + len);
        } else if (!std::memcmp(type, "IEND", 4)) {
            break;
        }
        i += 12 + len;
    }
    if (w <= 0 || h <= 0 || depth != 8 || interlaced) return false;   // decode_image falls back to the platform decoder
    int channels = color == 2 ? 3 : color == 6 ? 4 : color == 0 ? 1 : color == 4 ? 2 : color == 3 ? 1 : 0;
    if (!channels) return false;
    int stride = w * channels;
    std::vector<uint8_t> raw(static_cast<size_t>(stride + 1) * h);
    z_stream zs{};
    // CgBI stores raw deflate (no zlib header); standard PNG has the 2-byte header
    if (inflateInit2(&zs, cgbi ? -15 : 15) != Z_OK) return false;
    zs.next_in = const_cast<uint8_t*>(idat.data());
    zs.avail_in = static_cast<uInt>(idat.size());
    zs.next_out = raw.data();
    zs.avail_out = static_cast<uInt>(raw.size());
    int zr = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    if (zr != Z_STREAM_END && zs.total_out != raw.size()) { log("PNG: inflate failed (%d)", zr); return false; }
    unfilter(raw, w, h, channels, stride);
    out.w = w;
    out.h = h;
    out.rgba.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = raw.data() + y * (stride + 1) + 1;
        uint8_t* dst = out.rgba.data() + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            uint8_t r, g, b, a = 255;
            if (color == 2) { r = row[x * 3]; g = row[x * 3 + 1]; b = row[x * 3 + 2]; }
            else if (color == 6) { r = row[x * 4]; g = row[x * 4 + 1]; b = row[x * 4 + 2]; a = row[x * 4 + 3]; }
            else if (color == 0) { r = g = b = row[x]; }
            else if (color == 4) { r = g = b = row[x * 2]; a = row[x * 2 + 1]; }
            else {   // palette
                int idx = row[x];
                r = idx * 3 < static_cast<int>(palette.size()) ? palette[idx * 3] : 0;
                g = idx * 3 + 1 < static_cast<int>(palette.size()) ? palette[idx * 3 + 1] : 0;
                b = idx * 3 + 2 < static_cast<int>(palette.size()) ? palette[idx * 3 + 2] : 0;
                a = idx < static_cast<int>(trns.size()) ? trns[idx] : 255;
            }
            if (cgbi) std::swap(r, b);   // CgBI is BGRA; it is also already premultiplied
            dst[x * 4] = r;
            dst[x * 4 + 1] = g;
            dst[x * 4 + 2] = b;
            dst[x * 4 + 3] = a;
            if (a != 255 && !cgbi) out.straight = true;
        }
    }
    return true;
}

bool decode_android(const uint8_t* p, size_t n, Bitmap& out) {
    AImageDecoder* dec = nullptr;
    if (AImageDecoder_createFromBuffer(p, n, &dec) != ANDROID_IMAGE_DECODER_SUCCESS) return false;
    const AImageDecoderHeaderInfo* info = AImageDecoder_getHeaderInfo(dec);
    out.w = AImageDecoderHeaderInfo_getWidth(info);
    out.h = AImageDecoderHeaderInfo_getHeight(info);
    AImageDecoder_setAndroidBitmapFormat(dec, 1 /*RGBA_8888*/);
    size_t stride = AImageDecoder_getMinimumStride(dec);
    out.rgba.resize(stride * out.h);
    int r = AImageDecoder_decodeImage(dec, out.rgba.data(), stride, out.rgba.size());
    AImageDecoder_delete(dec);
    if (r != ANDROID_IMAGE_DECODER_SUCCESS) return false;
    if (stride != static_cast<size_t>(out.w) * 4) {
        std::vector<uint8_t> packed(static_cast<size_t>(out.w) * out.h * 4);
        for (int y = 0; y < out.h; ++y) std::memcpy(packed.data() + static_cast<size_t>(y) * out.w * 4, out.rgba.data() + y * stride, static_cast<size_t>(out.w) * 4);
        out.rgba.swap(packed);
    }
    return true;
}

bool decode_image(const uint8_t* p, size_t n, Bitmap& out) {
    // decode_png is there for Apple's CgBI variant and reads plain 8-bit PNGs on the way; palette depths below 8,
    // 16-bit and interlaced files go to the platform decoder like every other format
    if (n >= 8 && p[0] == 137 && p[1] == 'P' && decode_png(p, n, out)) return true;
    return decode_android(p, n, out);
}

// ---- object storage ----
Class C_UIImage, C_CGImageRef, C_CGColorSpace, C_CGContext, C_CGDataProvider, C_CGColor, C_CGFont, C_CGGradient, C_CGPath;
struct ImageExt : Ext { std::shared_ptr<Bitmap> bmp; int orientation = 0; double scale = 1; id cg = nullptr; ~ImageExt() override { release(cg); } };
struct CGImageExt : Ext { std::shared_ptr<Bitmap> bmp; };

// A path in user space: subpaths of straight segments. Curves and arcs are flattened as they are added, which keeps the
// rasterizer a polygon scan converter (and is what CoreGraphics does internally anyway).
struct Subpath { std::vector<CGPoint> pts; bool closed = false; };
struct Path {
    std::vector<Subpath> subs;
    CGPoint cur{0, 0};
    bool have = false;
};
struct PathExt : Ext { Path p; };

// What CGContextSaveGState keeps. The path is not part of it.
struct DrawState {
    CGAffineTransform ctm{1, 0, 0, 1, 0, 0};
    double fill[4] = {0, 0, 0, 1};
    double stroke[4] = {0, 0, 0, 1};
    double lw = 1, alpha = 1, font_size = 12;
    int cap = 0, join = 0;            // kCGLineCap / kCGLineJoin
    bool clip_on = false;
    std::vector<uint8_t> clip;        // 1 = inside, one byte per pixel, bottom-up rows
};
struct ContextExt : Ext, DrawState {
    Bitmap bmp;
    int bpp = 4;
    bool gray = false;
    uint8_t* user = nullptr;      // the caller's backing store (CGBitmapContextCreate data), kept in sync with bmp
    size_t user_bpr = 0;
    int order = 0;                // byte order of a pixel in the backing store, from the bitmap info (kPixelOrder)
    std::vector<uint8_t> own;     // the backing store of a context made without one, when its order is not RGBA
    CGPoint text_pos{0, 0};
    Path path;                        // the path drawing ops accumulate into
    std::vector<DrawState> saved;
    std::vector<uint8_t> td;          // top-down copy handed to the compositor
    bool td_dirty = true;
    double scale = 1;                 // pixels per point of an image made from a UIKit context
};
// Drawing goes to bmp; a context created over the caller's memory mirrors it there, where the caller reads it.
// Where R, G, B and A sit in a pixel: RGBA (alpha last), BGRA (alpha first, 32-bit little endian: the native iOS
// layout), ARGB (alpha first), ABGR (alpha last, little endian). bmp itself is always RGBA.
const uint8_t kPixelOrder[4][4] = {{0, 1, 2, 3}, {2, 1, 0, 3}, {1, 2, 3, 0}, {3, 2, 1, 0}};
// The other way, before drawing or snapshotting: the app also writes pixels into its buffer directly.
void load_user(ContextExt* e) {
    if (!e->user) return;
    const uint8_t* o = kPixelOrder[e->order];
    for (int y = 0; y < e->bmp.h; ++y) {
        uint8_t* d = e->bmp.rgba.data() + static_cast<size_t>(y) * e->bmp.w * 4;
        const uint8_t* s = e->user + static_cast<size_t>(y) * e->user_bpr;
        if (!e->order) { std::memcpy(d, s, static_cast<size_t>(e->bmp.w) * 4); continue; }
        for (int x = 0; x < e->bmp.w; ++x, d += 4, s += 4) { d[0] = s[o[0]]; d[1] = s[o[1]]; d[2] = s[o[2]]; d[3] = s[o[3]]; }
    }
}
void sync_user(ContextExt* e) {
    if (!e->user) return;
    const uint8_t* o = kPixelOrder[e->order];
    for (int y = 0; y < e->bmp.h; ++y) {
        uint8_t* d = e->user + static_cast<size_t>(y) * e->user_bpr;
        const uint8_t* s = e->bmp.rgba.data() + static_cast<size_t>(y) * e->bmp.w * 4;
        if (!e->order) { std::memcpy(d, s, static_cast<size_t>(e->bmp.w) * 4); continue; }
        for (int x = 0; x < e->bmp.w; ++x, d += 4, s += 4) { d[o[0]] = s[0]; d[o[1]] = s[1]; d[o[2]] = s[2]; d[o[3]] = s[3]; }
    }
}
struct ProviderExt : Ext {
    id data = nullptr;
    // CGDataProviderCreateWithData: the caller's buffer and the callback that gives it back
    void (*free_cb)(void*, const void*, size_t) = nullptr;
    void* free_info = nullptr;
    const void* free_data = nullptr;
    size_t free_size = 0;
    ~ProviderExt() override {
        release(data);
        if (free_cb) free_cb(free_info, free_data, free_size);
    }
};

std::shared_ptr<Bitmap> image_raw(id img);                // the pixels as decoded
std::shared_ptr<Bitmap> image_bitmap(id img);             // premultiplied, for drawing

id make_cgimage(std::shared_ptr<Bitmap> b) {
    if (!b) return nullptr;
    id c = alloc(C_CGImageRef);
    ext_get<CGImageExt>(c)->bmp = b;
    return autorelease(c);
}
id make_uiimage(std::shared_ptr<Bitmap> b, double scale) {
    if (!b) return nullptr;
    id img = alloc(C_UIImage);
    auto* e = ext_get<ImageExt>(img);
    e->bmp = b;
    e->scale = scale;
    return autorelease(img);
}

std::map<std::string, std::weak_ptr<Bitmap>> g_image_cache;
std::mutex g_cache_mu;

std::shared_ptr<Bitmap> load_bitmap_file(const std::string& path) {
    {
        std::lock_guard<std::mutex> l(g_cache_mu);
        auto it = g_image_cache.find(path);
        if (it != g_image_cache.end()) if (auto sp = it->second.lock()) return sp;
    }
    std::string data;
    if (!read_file(path, data)) return nullptr;
    auto b = std::make_shared<Bitmap>();
    if (!decode_image(reinterpret_cast<const uint8_t*>(data.data()), data.size(), *b)) { log("image decode failed: %s", path.c_str()); return nullptr; }
    std::lock_guard<std::mutex> l(g_cache_mu);
    g_image_cache[path] = b;
    return b;
}

// imageNamed: tries @2x/@3x and the device idiom suffix, like UIKit
// A rendition out of Assets.car, converted to the RGBA8 the painter and the GL uploader both read. The catalog keeps
// the stored channel order, so the FourCC decides the swizzle; a format this does not understand is refused rather
// than painted wrong, and the caller falls through to nothing.
static std::shared_ptr<Bitmap> bitmap_from_car(const app_car::CarImage* ci) {
    if (!ci || ci->w <= 0 || ci->h <= 0 || !ci->pixels) return nullptr;
    auto b = std::make_shared<Bitmap>();
    b->w = ci->w;
    b->h = ci->h;
    b->scale = ci->scale > 0 ? ci->scale / 100 : 1;
    b->rgba.resize(static_cast<size_t>(ci->w) * ci->h * 4);
    char f[5] = {0};
    memcpy(f, &ci->pixfmt, 4);
    const size_t n = static_cast<size_t>(ci->w) * ci->h;
    const uint8_t* s = ci->pixels;
    if (ci->bpp == 4 && std::strcmp(f, "BGRA") == 0) {
        for (size_t i = 0; i < n; ++i, s += 4) {
            b->rgba[i * 4 + 0] = s[2]; b->rgba[i * 4 + 1] = s[1]; b->rgba[i * 4 + 2] = s[0]; b->rgba[i * 4 + 3] = s[3];
        }
    } else if (ci->bpp == 4 && std::strcmp(f, "ABGR") == 0) {
        for (size_t i = 0; i < n; ++i, s += 4) {
            b->rgba[i * 4 + 0] = s[3]; b->rgba[i * 4 + 1] = s[2]; b->rgba[i * 4 + 2] = s[1]; b->rgba[i * 4 + 3] = s[0];
        }
    } else if (ci->bpp == 2 && std::strcmp(f, " 8AG") == 0) {
        // 8-bit gray + alpha.
        for (size_t i = 0; i < n; ++i, s += 2) {
            b->rgba[i * 4 + 0] = s[0]; b->rgba[i * 4 + 1] = s[0]; b->rgba[i * 4 + 2] = s[0]; b->rgba[i * 4 + 3] = s[1];
        }
    } else {
        return nullptr;
    }
    return b;
}

static int catalog_count() {
    static const int n = [] {
        const std::string dir = bundle_dir();
        const int count = app_car::load_bundle_dir(dir.c_str());
        log("asset catalog: %d renditions from %s", count, dir.c_str());
        return count;
    }();
    return n;
}

struct DataAssetExt : Ext { id name = nullptr, data = nullptr; ~DataAssetExt() override { release(name); release(data); } };
id image_named(const std::string& name) {
    std::string base = bundle_dir() + "/";
    std::string stem = name, ext;
    size_t dot = name.rfind('.'), slash = name.rfind('/');
    // an extension is a dot in the last path component ("foo.png", "ui/foo.png", but not "ui.v2/foo")
    if (dot != std::string::npos && (slash == std::string::npos || slash < dot)) { stem = name.substr(0, dot); ext = name.substr(dot); }
    if (ext.empty()) ext = ".png";
    double scale = 1;
    std::vector<std::pair<std::string, double>> tries = {{stem + "@2x~iphone" + ext, 2}, {stem + "@2x" + ext, 2},
                                                         {stem + "~iphone" + ext, 1}, {stem + ext, 1}};
    for (auto& [cand, sc] : tries) {
        auto b = load_bitmap_file(base + cand);
        if (b) { scale = sc; return make_uiimage(b, scale); }
    }
    // Most of this app's artwork exists only as asset-catalog renditions (the launch art among them), so imageNamed:
    // has to fall through to Assets.car or every view using one of those images paints nothing.
    const int car_count = catalog_count();
    static const bool trace_img = getenv("LOADER_TRACE_IMAGE") != nullptr;
    if (car_count > 0) {
        if (const app_car::CarImage* ci = app_car::image_named(name.c_str(), 2)) {
            if (auto b = bitmap_from_car(ci)) {
                if (trace_img) log("imageNamed: %s -> Assets.car %dx%d @%dx", name.c_str(), ci->w, ci->h, ci->scale / 100);
                return make_uiimage(b, double(ci->scale > 0 ? ci->scale : 100) / 100.0);
            }
            if (trace_img) log("imageNamed: %s found a rendition in an unsupported pixel format", name.c_str());
        }
    }
    if (trace_img) log("imageNamed: %s unresolved", name.c_str());
    return nullptr;
}

std::shared_ptr<Bitmap> image_raw(id img) {
    if (ImageExt* e = ext_as<ImageExt>(img)) return e->bmp;
    if (CGImageExt* e = ext_as<CGImageExt>(img)) return e->bmp;
    return nullptr;
}
std::mutex g_alpha_mu;                                    // the switch from straight to premultiplied happens in place
std::shared_ptr<Bitmap> image_bitmap(id img) {
    auto b = image_raw(img);
    if (!b) return b;
    std::lock_guard<std::mutex> l(g_alpha_mu);
    if (b->straight) {
        for (size_t i = 0; i + 3 < b->rgba.size(); i += 4)
            for (int k = 0; k < 3; ++k) b->rgba[i + k] = static_cast<uint8_t>((b->rgba[i + k] * b->rgba[i + 3] + 127) / 255);
        b->straight = false;
    }
    return b;
}

}  // namespace

void init_data_asset() {
    Class C = def_class("NSDataAsset", "NSObject");
    def(C, "initWithName:", +[](id self, SEL, id name) -> id {
        uint32_t n = 0;
        const uint8_t* p = catalog_count() > 0 ? app_car::data_named(utf8(name).c_str(), &n) : nullptr;
        if (!p) { log("NSDataAsset: no \"%s\"", utf8(name).c_str()); release(self); return nullptr; }
        auto* e = ext_get<DataAssetExt>(self);
        e->name = send(name, "copy");
        e->data = data_new_nocopy(const_cast<uint8_t*>(p), n, false);   // the catalog stays loaded
        return self;
    });
    def(C, "initWithName:bundle:", +[](id self, SEL, id name, id) -> id { return send(self, "initWithName:", name); });
    def(C, "name", +[](id self, SEL) -> id { return ext_get<DataAssetExt>(self)->name; });
    def(C, "data", +[](id self, SEL) -> id { return ext_get<DataAssetExt>(self)->data; });
}

bool uiimage_bitmap(id img, const uint8_t** rgba, int* w, int* h) {
    auto b = image_bitmap(img);
    if (!b) return false;
    if (rgba) *rgba = b->rgba.data();
    if (w) *w = b->w;
    if (h) *h = b->h;
    return true;
}

}  // namespace app

using namespace app;

// ---------------------------------------------------------------------------------------------------------------
// CGGeometry (C)
// ---------------------------------------------------------------------------------------------------------------
extern "C" {
static CGAffineTransform cg_concat(CGAffineTransform a, CGAffineTransform b) {
    return {a.a * b.a + a.b * b.c, a.a * b.b + a.b * b.d, a.c * b.a + a.d * b.c, a.c * b.b + a.d * b.d, a.tx * b.a + a.ty * b.c + b.tx, a.tx * b.b + a.ty * b.d + b.ty};
}
static CGAffineTransform cg_make_rotation(double r) { return {std::cos(r), std::sin(r), -std::sin(r), std::cos(r), 0, 0}; }
static CGAffineTransform cg_make_scale(double sx, double sy) { return {sx, 0, 0, sy, 0, 0}; }
static CGAffineTransform cg_make_translation(double tx, double ty) { return {1, 0, 0, 1, tx, ty}; }
static CGAffineTransform cg_rotate(CGAffineTransform t, double r) { return cg_concat(cg_make_rotation(r), t); }
static CGAffineTransform cg_scale(CGAffineTransform t, double sx, double sy) { return cg_concat(cg_make_scale(sx, sy), t); }
static CGAffineTransform cg_translate(CGAffineTransform t, double tx, double ty) { return cg_concat(cg_make_translation(tx, ty), t); }
static CGAffineTransform cg_invert(CGAffineTransform t) {
    double det = t.a * t.d - t.b * t.c;
    if (std::fabs(det) < 1e-12) return t;
    double id = 1 / det;
    return {t.d * id, -t.b * id, -t.c * id, t.a * id, (t.c * t.ty - t.d * t.tx) * id, (t.b * t.tx - t.a * t.ty) * id};
}
static CGPoint cg_apply_point(CGPoint p, CGAffineTransform t) { return {p.x * t.a + p.y * t.c + t.tx, p.x * t.b + p.y * t.d + t.ty}; }
static bool cg_equal_transform(CGAffineTransform a, CGAffineTransform b) { return a.a == b.a && a.b == b.b && a.c == b.c && a.d == b.d && a.tx == b.tx && a.ty == b.ty; }
static CGSize cg_apply_size(CGSize s, CGAffineTransform t) { return {s.width * t.a + s.height * t.c, s.width * t.b + s.height * t.d}; }
static CGRect cg_apply_rect(CGRect r, CGAffineTransform t) {
    CGPoint c[4] = {cg_apply_point({r.origin.x, r.origin.y}, t), cg_apply_point({r.origin.x + r.size.width, r.origin.y}, t),
                    cg_apply_point({r.origin.x, r.origin.y + r.size.height}, t), cg_apply_point({r.origin.x + r.size.width, r.origin.y + r.size.height}, t)};
    double minx = c[0].x, miny = c[0].y, maxx = c[0].x, maxy = c[0].y;
    for (int i = 1; i < 4; ++i) { minx = std::min(minx, c[i].x); miny = std::min(miny, c[i].y); maxx = std::max(maxx, c[i].x); maxy = std::max(maxy, c[i].y); }
    return {{minx, miny}, {maxx - minx, maxy - miny}};
}
static CGRect cg_rect_standardize(CGRect r) {
    if (r.size.width < 0) { r.origin.x += r.size.width; r.size.width = -r.size.width; }
    if (r.size.height < 0) { r.origin.y += r.size.height; r.size.height = -r.size.height; }
    return r;
}
static CGRect cg_rect_integral(CGRect r) {
    r = cg_rect_standardize(r);
    double x = std::floor(r.origin.x), y = std::floor(r.origin.y);
    return {{x, y}, {std::ceil(r.origin.x + r.size.width) - x, std::ceil(r.origin.y + r.size.height) - y}};
}
static CGRect cg_rect_inset(CGRect r, double dx, double dy) { return {{r.origin.x + dx, r.origin.y + dy}, {r.size.width - 2 * dx, r.size.height - 2 * dy}}; }
static CGRect cg_rect_offset(CGRect r, double dx, double dy) { return {{r.origin.x + dx, r.origin.y + dy}, r.size}; }
// CGRectNull: origin at infinity. The union with it is the other rectangle, and no intersection gives it back.
static bool cg_rect_is_null(CGRect r) { return std::isinf(r.origin.x) || std::isinf(r.origin.y); }
static CGRect cg_rect_union(CGRect a, CGRect b) {
    if (cg_rect_is_null(a)) return b;
    if (cg_rect_is_null(b)) return a;
    a = cg_rect_standardize(a); b = cg_rect_standardize(b);
    double minx = std::min(a.origin.x, b.origin.x), miny = std::min(a.origin.y, b.origin.y);
    double maxx = std::max(a.origin.x + a.size.width, b.origin.x + b.size.width), maxy = std::max(a.origin.y + a.size.height, b.origin.y + b.size.height);
    return {{minx, miny}, {maxx - minx, maxy - miny}};
}
static CGRect cg_rect_intersection(CGRect a, CGRect b) {
    a = cg_rect_standardize(a); b = cg_rect_standardize(b);
    double x = std::max(a.origin.x, b.origin.x), y = std::max(a.origin.y, b.origin.y);
    double r = std::min(a.origin.x + a.size.width, b.origin.x + b.size.width), bot = std::min(a.origin.y + a.size.height, b.origin.y + b.size.height);
    if (cg_rect_is_null(a) || cg_rect_is_null(b) || r < x || bot < y) return {{INFINITY, INFINITY}, {0, 0}};   // CGRectNull
    return {{x, y}, {r - x, bot - y}};
}
static bool cg_rect_contains_point(CGRect r, CGPoint p) { r = cg_rect_standardize(r); return p.x >= r.origin.x && p.x < r.origin.x + r.size.width && p.y >= r.origin.y && p.y < r.origin.y + r.size.height; }
static bool cg_rect_contains_rect(CGRect a, CGRect b) { return cg_equal_transform({a.origin.x, a.origin.y, a.size.width, a.size.height, 0, 0}, {a.origin.x, a.origin.y, a.size.width, a.size.height, 0, 0}) && cg_rect_contains_point(a, b.origin) && cg_rect_contains_point(a, {b.origin.x + b.size.width - 0.001, b.origin.y + b.size.height - 0.001}); }
static bool cg_rect_intersects(CGRect a, CGRect b) { CGRect i = cg_rect_intersection(a, b); return i.size.width > 0 && i.size.height > 0; }
static bool cg_rect_is_empty(CGRect r) { return r.size.width <= 0 || r.size.height <= 0; }
static bool cg_rect_equal(CGRect a, CGRect b) { return a.origin.x == b.origin.x && a.origin.y == b.origin.y && a.size.width == b.size.width && a.size.height == b.size.height; }
static bool cg_point_equal(CGPoint a, CGPoint b) { return a.x == b.x && a.y == b.y; }
static bool cg_size_equal(CGSize a, CGSize b) { return a.width == b.width && a.height == b.height; }
static double cg_rect_get_min_x(CGRect r) { return std::min(r.origin.x, r.origin.x + r.size.width); }
static double cg_rect_get_min_y(CGRect r) { return std::min(r.origin.y, r.origin.y + r.size.height); }
static double cg_rect_get_max_x(CGRect r) { return std::max(r.origin.x, r.origin.x + r.size.width); }
static double cg_rect_get_max_y(CGRect r) { return std::max(r.origin.y, r.origin.y + r.size.height); }
static double cg_rect_get_mid_x(CGRect r) { return r.origin.x + r.size.width / 2; }
static double cg_rect_get_mid_y(CGRect r) { return r.origin.y + r.size.height / 2; }
static double cg_rect_get_width(CGRect r) { return std::fabs(r.size.width); }
static double cg_rect_get_height(CGRect r) { return std::fabs(r.size.height); }
static int cg_point_from_dict(id, CGPoint*) { return 0; }
static int cg_rect_from_dict(id, CGRect*) { return 0; }
}

// ---------------------------------------------------------------------------------------------------------------
// CoreGraphics objects
// ---------------------------------------------------------------------------------------------------------------
extern "C" {
static void* cg_colorspace_rgb() { return reinterpret_cast<void*>(1); }
static void* cg_colorspace_gray() { return reinterpret_cast<void*>(2); }
static void cg_release_noop(void*) {}
static void* cg_retain_id(void* o) { return retain(static_cast<id>(o)); }
static long cg_colorspace_model(void* cs) { return cs == reinterpret_cast<void*>(2) ? 0 : 1; }
static size_t cg_colorspace_components(void* cs) { return cs == reinterpret_cast<void*>(2) ? 1 : 3; }

static id cg_bitmap_context_create(void* data, size_t w, size_t h, size_t bpc, size_t bpr, void* cs, uint32_t info) {
    id c = alloc(C_CGContext);
    auto* e = ext_get<ContextExt>(c);
    e->bmp.w = static_cast<int>(w);
    e->bmp.h = static_cast<int>(h);
    e->gray = cs == reinterpret_cast<void*>(2);
    e->bmp.rgba.assign(static_cast<size_t>(w) * h * 4, 0);
    // kCGImageAlphaPremultipliedFirst / First / NoneSkipFirst put alpha in front; kCGBitmapByteOrder32Little reverses the bytes
    const uint32_t alpha = info & 0x1f;
    const bool alpha_first = alpha == 2 || alpha == 4 || alpha == 6, little = (info & 0x7000) == 0x2000;
    e->order = e->gray ? 0 : alpha_first ? (little ? 1 : 2) : (little ? 3 : 0);
    if (data && bpc == 8 && bpr >= w * 4 && !e->gray) {   // 8-bit color over the caller's buffer: start from its contents
        e->user = static_cast<uint8_t*>(data);
        e->user_bpr = bpr;
        load_user(e);
    } else if (!data && e->order) {   // CoreGraphics allocates the store: the app reads it through CGBitmapContextGetData
        e->own.assign(static_cast<size_t>(w) * h * 4, 0);
        e->user = e->own.data();
        e->user_bpr = w * 4;
    }
    return c;   // +1 (CoreGraphics create rule)
}
static id cg_bitmap_context_create_image(id ctx) {
    auto* e = ext_as<ContextExt>(ctx);
    if (!e) return nullptr;
    load_user(e);
    auto b = std::make_shared<Bitmap>(e->bmp);
    id img = alloc(C_CGImageRef);
    ext_get<CGImageExt>(img)->bmp = b;
    return img;   // +1
}
static void* cg_bitmap_context_get_data(id ctx) { auto* e = ext_as<ContextExt>(ctx); return !e ? nullptr : e->user ? e->user : e->bmp.rgba.data(); }
static size_t cg_bitmap_context_get_width(id ctx) { auto* e = ext_as<ContextExt>(ctx); return e ? e->bmp.w : 0; }
static size_t cg_bitmap_context_get_height(id ctx) { auto* e = ext_as<ContextExt>(ctx); return e ? e->bmp.h : 0; }
static size_t cg_bitmap_context_get_bpr(id ctx) { auto* e = ext_as<ContextExt>(ctx); return !e ? 0 : e->user ? e->user_bpr : static_cast<size_t>(e->bmp.w) * 4; }

static id cg_provider_with_data(void* info, const void* data, size_t size, void (*release_data)(void*, const void*, size_t)) {
    id p = alloc(C_CGDataProvider);
    auto* e = ext_get<ProviderExt>(p);
    e->data = retain(data_new(data, size));
    e->free_cb = release_data;
    e->free_info = info;
    e->free_data = data;
    e->free_size = size;
    return p;
}
static id cg_provider_with_cfdata(id cfdata) {
    id p = alloc(C_CGDataProvider);
    ext_get<ProviderExt>(p)->data = retain(cfdata);
    return p;
}
static id cg_provider_with_file(const char* path) {
    std::string s;
    if (!read_file(remap_path(path ? path : ""), s)) return nullptr;
    id p = alloc(C_CGDataProvider);
    ext_get<ProviderExt>(p)->data = retain(data_new(s.data(), s.size()));
    return p;
}
static id cg_image_from_png(id provider, void*, bool, int) {
    auto* pe = ext_as<ProviderExt>(provider);
    if (!pe) return nullptr;
    auto b = std::make_shared<Bitmap>();
    if (!decode_png(data_bytes(pe->data), data_len(pe->data), *b)) return nullptr;
    id img = alloc(C_CGImageRef);
    ext_get<CGImageExt>(img)->bmp = b;
    return img;
}
static id cg_image_from_jpeg(id provider, void*, bool, int) {
    auto* pe = ext_as<ProviderExt>(provider);
    if (!pe) return nullptr;
    auto b = std::make_shared<Bitmap>();
    if (!decode_android(data_bytes(pe->data), data_len(pe->data), *b)) return nullptr;
    id img = alloc(C_CGImageRef);
    ext_get<CGImageExt>(img)->bmp = b;
    return img;
}
static size_t cg_image_get_width(id img) { auto b = image_raw(img); return b ? b->w : 0; }
static size_t cg_image_get_height(id img) { auto b = image_raw(img); return b ? b->h : 0; }
static size_t cg_image_get_bpc(id) { return 8; }
static size_t cg_image_get_bpp(id) { return 32; }
static size_t cg_image_get_bpr(id img) { auto b = image_raw(img); return b ? static_cast<size_t>(b->w) * 4 : 0; }
static void* cg_image_get_colorspace(id) { return reinterpret_cast<void*>(1); }
static uint32_t cg_image_get_alpha(id img) { auto b = image_raw(img); return b && b->straight ? 3 : 1; }   // kCGImageAlphaLast, kCGImageAlphaPremultipliedLast
static id cg_image_get_provider(id img) {
    auto b = image_raw(img);
    if (!b) return nullptr;
    std::lock_guard<std::mutex> l(g_alpha_mu);
    id p = alloc(C_CGDataProvider);
    ext_get<ProviderExt>(p)->data = retain(data_new(b->rgba.data(), b->rgba.size()));
    return autorelease(p);
}
static id cg_provider_copy_data(id provider) { auto* e = ext_as<ProviderExt>(provider); return e && e->data ? retain(e->data) : nullptr; }
static id cg_image_create_copy(id img) { auto b = image_raw(img); if (!b) return nullptr; id c = alloc(C_CGImageRef); ext_get<CGImageExt>(c)->bmp = b; return c; }
static id cg_image_create_with_image_in_rect(id img, CGRect r) {
    auto b = image_bitmap(img);
    if (!b) return nullptr;
    int x = std::max(0, static_cast<int>(r.origin.x)), y = std::max(0, static_cast<int>(r.origin.y));
    int w = std::min(static_cast<int>(r.size.width), b->w - x), h = std::min(static_cast<int>(r.size.height), b->h - y);
    if (w <= 0 || h <= 0) return nullptr;
    auto sub = std::make_shared<Bitmap>();
    sub->w = w; sub->h = h; sub->rgba.resize(static_cast<size_t>(w) * h * 4);
    for (int yy = 0; yy < h; ++yy)
        std::memcpy(sub->rgba.data() + static_cast<size_t>(yy) * w * 4, b->rgba.data() + (static_cast<size_t>(y + yy) * b->w + x) * 4, static_cast<size_t>(w) * 4);
    id c = alloc(C_CGImageRef);
    ext_get<CGImageExt>(c)->bmp = sub;
    return c;
}
static void* cg_color_create(void*, const double* comps) { (void)comps; return reinterpret_cast<void*>(0x3); }
static void* cg_color_create_generic_rgb(double, double, double, double) { return reinterpret_cast<void*>(0x3); }
static const double* cg_color_get_components(void*) { static double c[4] = {0, 0, 0, 1}; return c; }
static size_t cg_color_get_count(void*) { return 4; }
static void* cg_font_create(const char*) { return reinterpret_cast<void*>(0x5); }
static void cg_noop() {}
static void cg_context_noop(id, ...) {}
static void cg_draw_image(id ctx, CGRect r, id img) {
    auto* ce = ext_as<ContextExt>(ctx);
    auto b = image_bitmap(img);
    if (!ce || !b) return;
    load_user(ce);
    int dx = static_cast<int>(r.origin.x), dy = static_cast<int>(r.origin.y), dw = static_cast<int>(r.size.width), dh = static_cast<int>(r.size.height);
    for (int y = 0; y < dh; ++y) {
        int ty = dy + y;
        if (ty < 0 || ty >= ce->bmp.h) continue;
        int sy = b->h - 1 - (y * b->h / std::max(dh, 1));   // CoreGraphics y is bottom-up
        for (int x = 0; x < dw; ++x) {
            int tx = dx + x;
            if (tx < 0 || tx >= ce->bmp.w) continue;
            int sx = x * b->w / std::max(dw, 1);
            const uint8_t* s = b->rgba.data() + (static_cast<size_t>(sy) * b->w + sx) * 4;
            uint8_t* d = ce->bmp.rgba.data() + (static_cast<size_t>(ty) * ce->bmp.w + tx) * 4;
            int a = s[3];
            for (int k = 0; k < 3; ++k) d[k] = static_cast<uint8_t>((s[k] * a + d[k] * (255 - a)) / 255);
            d[3] = static_cast<uint8_t>(a + d[3] * (255 - a) / 255);
        }
    }
    sync_user(ce);
}

// CGContextClearRect: transparent black. Texture loaders clear the buffer they malloc'ed before drawing into it;
// without this the transparent parts of the image keep whatever the heap had there.
static void cg_clear_rect(id ctx, CGRect r) {
    auto* e = ext_as<ContextExt>(ctx);
    if (!e) return;
    load_user(e);
    r = cg_rect_standardize(r);
    const double w = e->bmp.w, h = e->bmp.h;
    const int x0 = static_cast<int>(std::clamp(std::floor(r.origin.x), 0.0, w)), x1 = static_cast<int>(std::clamp(std::ceil(r.origin.x + r.size.width), 0.0, w));
    // CoreGraphics y runs up from the bottom row
    const int y0 = static_cast<int>(std::clamp(h - std::ceil(r.origin.y + r.size.height), 0.0, h)), y1 = static_cast<int>(std::clamp(h - std::floor(r.origin.y), 0.0, h));
    for (int y = y0; y < y1 && x1 > x0; ++y) std::memset(e->bmp.rgba.data() + (static_cast<size_t>(y) * e->bmp.w + x0) * 4, 0, static_cast<size_t>(x1 - x0) * 4);
    sync_user(e);
}

// ---- CoreText: CTFont is UIFont (toll-free on iOS), CTLine a run of text; glyphs come from the host's text engine ----
Class C_CTLine;
struct LineExt : Ext { std::u16string text; double size = 12; bool has_color = false; double rgba[4] = {0, 0, 0, 1}; };

id attr_any(id attrs, std::initializer_list<const char*> keys) {
    for (const char* k : keys) if (id v = dict_get(attrs, k)) return v;
    return nullptr;
}

id ct_font_create_ui(uint32_t, double size, id) { return retain(send_cls(class_named("UIFont"), "systemFontOfSize:", size > 0 ? size : 12.0)); }
id ct_font_create_with_name(id name, double size, const void*) { return retain(send_cls(class_named("UIFont"), "fontWithName:size:", name, size > 0 ? size : 12.0)); }
double ct_font_get_size(id font) { return send<double>(font, "pointSize"); }

id ct_line_create(id as) {
    id line = alloc(C_CTLine);
    auto* e = ext_get<LineExt>(line);
    e->text = u16(send(as, "string"));
    id attrs = send(as, "attributesAtIndex:effectiveRange:", static_cast<NSUInteger>(0), static_cast<NSRange*>(nullptr));
    e->has_color = true;   // CoreText's default foreground is black
    if (attrs) {
        if (id font = attr_any(attrs, {"kCTFontAttributeName", "NSFont", "NSFontAttributeName"})) e->size = send<double>(font, "pointSize");
        if (attr_any(attrs, {"kCTForegroundColorFromContextAttributeName", "CTForegroundColorFromContext"})) e->has_color = false;   // the fill color
        else if (id color = attr_any(attrs, {"kCTForegroundColorAttributeName", "CTForegroundColor", "NSColor", "NSForegroundColorAttributeName"})) color_components(color, e->rgba);
    }
    return line;   // +1 (create rule)
}

void line_metrics(const LineExt* e, double& w, double& ascent, double& descent, double& leading) {
    float fw, fa, fd, fl;
    if (host_text_measure && host_text_measure(reinterpret_cast<const uint16_t*>(e->text.data()), static_cast<int>(e->text.size()), static_cast<float>(e->size), &fw, &fa, &fd, &fl)) {
        w = fw; ascent = fa; descent = fd; leading = fl;
        return;
    }
    w = 0.55 * e->size * static_cast<double>(e->text.size());   // no text engine (command-line host): an estimate
    ascent = 0.8 * e->size;
    descent = 0.2 * e->size;
    leading = 0;
}
double ct_line_typographic_bounds(id line, double* ascent, double* descent, double* leading) {
    auto* e = ext_as<LineExt>(line);
    double w = 0, a = 0, d = 0, l = 0;
    if (e) line_metrics(e, w, a, d, l);
    if (ascent) *ascent = a;
    if (descent) *descent = d;
    if (leading) *leading = l;
    return w;
}

void ct_line_draw(id line, id ctx) {
    auto* le = ext_as<LineExt>(line);
    auto* ce = ext_as<ContextExt>(ctx);
    if (!le || !ce || le->text.empty() || !host_text_draw) return;
    load_user(ce);
    const double* c = le->has_color ? le->rgba : ce->fill;
    auto byte = [](double v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0, 1.0) * 255)); };
    uint32_t rgba = byte(c[0]) << 24 | byte(c[1]) << 16 | byte(c[2]) << 8 | byte(c[3]);
    // the text position is in CoreGraphics space (origin bottom-left, through the CTM); bitmap row 0 is the top
    const CGAffineTransform& m = ce->ctm;
    double x = m.a * ce->text_pos.x + m.c * ce->text_pos.y + m.tx;
    double y = m.b * ce->text_pos.x + m.d * ce->text_pos.y + m.ty;
    host_text_draw(reinterpret_cast<const uint16_t*>(le->text.data()), static_cast<int>(le->text.size()), static_cast<float>(le->size), rgba,
                   ce->bmp.rgba.data(), ce->bmp.w, ce->bmp.h, static_cast<float>(x), static_cast<float>(ce->bmp.h - y));
    double w, a, d, l;
    line_metrics(le, w, a, d, l);
    ce->text_pos.x += w;   // drawing advances the text position
    sync_user(ce);
}

void cg_set_fill_color(id ctx, id color) { if (auto* e = ext_as<ContextExt>(ctx)) color_components(color, e->fill); }
void cg_set_rgb_fill(id ctx, double r, double g, double b, double a) { if (auto* e = ext_as<ContextExt>(ctx)) { e->fill[0] = r; e->fill[1] = g; e->fill[2] = b; e->fill[3] = a; } }
void cg_set_gray_fill(id ctx, double v, double a) { cg_set_rgb_fill(ctx, v, v, v, a); }
void cg_set_text_position(id ctx, double x, double y) { if (auto* e = ext_as<ContextExt>(ctx)) e->text_pos = {x, y}; }
CGPoint cg_get_text_position(id ctx) { auto* e = ext_as<ContextExt>(ctx); return e ? e->text_pos : CGPoint{0, 0}; }
}

namespace app {

static id* cg_const(const char* s) { id* slot = new id; *slot = str_new(s); return slot; }

// ---------------------------------------------------------------------------------------------------------------
// Rasterizer: paths, filling, stroking, gradients. Device space is (x right, row down); a context's CTM maps user
// space to it, so a UIKit context (row = scale*y) and a CoreGraphics context (row = h - y) differ only by the CTM.
// ---------------------------------------------------------------------------------------------------------------
namespace {

inline Path* path_of(id p) { return p && has_header(p) ? &ext_get<PathExt>(p)->p : nullptr; }

void path_move_impl(Path* p, CGPoint q) {
    Subpath s;
    s.pts.push_back(q);
    p->subs.push_back(std::move(s));
    p->cur = q;
    p->have = true;
}
void path_line_impl(Path* p, CGPoint q) {
    if (p->subs.empty() || p->subs.back().closed) path_move_impl(p, p->have ? p->cur : q);
    Subpath& s = p->subs.back();
    if (s.pts.empty()) s.pts.push_back(p->have ? p->cur : q);
    s.pts.push_back(q);
    p->cur = q;
    p->have = true;
}

// device-space polygon: points in (x pixel, row) space plus its winding area
struct DevPoly { std::vector<CGPoint> pts; bool closed = false; };

CGPoint to_dev(const CGAffineTransform& m, CGPoint p, int h) {
    return {m.a * p.x + m.c * p.y + m.tx, h - (m.b * p.x + m.d * p.y + m.ty)};
}

void dev_polys(const std::vector<Subpath>& subs, const CGAffineTransform& m, int h, std::vector<DevPoly>& out) {
    for (const Subpath& s : subs) {
        if (s.pts.size() < 2) continue;
        DevPoly p;
        p.closed = s.closed;
        p.pts.reserve(s.pts.size());
        for (const CGPoint& q : s.pts) p.pts.push_back(to_dev(m, q, h));
        out.push_back(std::move(p));
    }
}

struct Cover { int x0 = 0, y0 = 0, w = 0, h = 0; std::vector<float> c; };

// Fractional-coverage span accumulation: the sub-pixel ends of [xa, xb) add their part to the edge pixels and the
// interior adds a full sample. Four sub-scanlines per row give vertical antialiasing too.
void add_span(Cover& cv, int row, double xa, double xb, float wgt) {
    xa = std::max(xa, -1.0);
    xb = std::min(xb, double(cv.w) + 1.0);
    if (xb <= xa) return;
    const int ia = static_cast<int>(std::floor(xa)), ib = static_cast<int>(std::floor(xb));
    float* dst = cv.c.data() + static_cast<size_t>(row) * cv.w;
    if (ia == ib) {
        if (ia >= 0 && ia < cv.w) dst[ia] += static_cast<float>(xb - xa) * wgt;
        return;
    }
    if (ia >= 0 && ia < cv.w) dst[ia] += static_cast<float>(ia + 1 - xa) * wgt;
    for (int x = std::max(ia + 1, 0); x < std::min(ib, cv.w); ++x) dst[x] += wgt;
    if (ib >= 0 && ib < cv.w) dst[ib] += static_cast<float>(xb - ib) * wgt;
}
}  // namespace

namespace {

void raster(const std::vector<DevPoly>& polys, int pw, int ph, bool evenodd, Cover& out) {
    out = Cover{};
    if (polys.empty()) return;
    double minx = 1e30, miny = 1e30, maxx = -1e30, maxy = -1e30;
    for (const DevPoly& p : polys)
        for (const CGPoint& q : p.pts) {
            minx = std::min(minx, q.x); maxx = std::max(maxx, q.x);
            miny = std::min(miny, q.y); maxy = std::max(maxy, q.y);
        }
    const int x0 = std::max(0, static_cast<int>(std::floor(minx))), x1 = std::min(pw, static_cast<int>(std::ceil(maxx)) + 1);
    const int y0 = std::max(0, static_cast<int>(std::floor(miny))), y1 = std::min(ph, static_cast<int>(std::ceil(maxy)) + 1);
    if (x1 <= x0 || y1 <= y0) return;
    out.x0 = x0; out.y0 = y0; out.w = x1 - x0; out.h = y1 - y0;
    out.c.assign(static_cast<size_t>(out.w) * out.h, 0.f);
    const int SS = 4;
    struct Hit { double x; int dir; };
    std::vector<Hit> hits;
    for (int yy = 0; yy < out.h; ++yy) {
        for (int s = 0; s < SS; ++s) {
            const double sy = y0 + yy + (s + 0.5) / SS;
            hits.clear();
            for (const DevPoly& poly : polys) {
                const size_t n = poly.pts.size();
                if (n < 2) continue;
                for (size_t i = 0; i < n; ++i) {
                    const CGPoint& a = poly.pts[i];
                    const CGPoint& b = poly.pts[(i + 1) % n];
                    if (a.y == b.y) continue;
                    if ((a.y <= sy && b.y > sy) || (b.y <= sy && a.y > sy)) {
                        const double t = (sy - a.y) / (b.y - a.y);
                        hits.push_back({a.x + t * (b.x - a.x), b.y > a.y ? 1 : -1});
                    }
                }
            }
            if (hits.size() < 2) continue;
            std::sort(hits.begin(), hits.end(), [](const Hit& l, const Hit& r) { return l.x < r.x; });
            int wind = 0;
            for (size_t k = 0; k + 1 < hits.size(); ++k) {
                if (evenodd) {
                    if (k % 2 == 0) add_span(out, yy, hits[k].x - x0, hits[k + 1].x - x0, 1.f / SS);
                } else {
                    wind += hits[k].dir;
                    if (wind != 0) add_span(out, yy, hits[k].x - x0, hits[k + 1].x - x0, 1.f / SS);
                }
            }
        }
    }
}

// Composite a coverage mask in `col` (straight alpha) over the context's premultiplied bitmap.
void paint_cover(ContextExt* e, const Cover& cv, const double col[4], double alpha) {
    if (!e || cv.w <= 0) return;
    const double A = std::clamp(col[3] * alpha, 0.0, 1.0) * 255.0;
    if (A <= 0.5) return;
    const int W = e->bmp.w;
    for (int yy = 0; yy < cv.h; ++yy) {
        const int row = cv.y0 + yy;
        if (row < 0 || row >= e->bmp.h) continue;
        uint8_t* d = e->bmp.rgba.data() + static_cast<size_t>(row) * W * 4 + static_cast<size_t>(cv.x0) * 4;
        const float* crow = cv.c.data() + static_cast<size_t>(yy) * cv.w;
        for (int xx = 0; xx < cv.w; ++xx, d += 4) {
            float c = crow[xx];
            if (c <= 0.002f) continue;
            if (c > 1.f) c = 1.f;
            if (e->clip_on) {
                const size_t idx = static_cast<size_t>(row) * W + cv.x0 + xx;
                if (idx >= e->clip.size() || !e->clip[idx]) continue;
            }
            const double a = c * A;
            d[0] = static_cast<uint8_t>(std::min(255.0, col[0] * a + d[0] * (255 - a) / 255));
            d[1] = static_cast<uint8_t>(std::min(255.0, col[1] * a + d[1] * (255 - a) / 255));
            d[2] = static_cast<uint8_t>(std::min(255.0, col[2] * a + d[2] * (255 - a) / 255));
            d[3] = static_cast<uint8_t>(std::min(255.0, a + d[3] * (255 - a) / 255));
        }
    }
    e->td_dirty = true;
}

void fill_subs(ContextExt* e, const std::vector<Subpath>& subs, bool evenodd, const double col[4], double alpha) {
    if (!e) return;
    std::vector<DevPoly> polys;
    dev_polys(subs, e->ctm, e->bmp.h, polys);
    Cover cv;
    raster(polys, e->bmp.w, e->bmp.h, evenodd, cv);
    paint_cover(e, cv, col, alpha);
}
}  // namespace

namespace {

void add_poly(std::vector<DevPoly>& out, std::vector<CGPoint> pts) {
    if (pts.size() < 3) return;
    double a = 0;
    for (size_t i = 0; i < pts.size(); ++i) {
        const CGPoint& u = pts[i];
        const CGPoint& v = pts[(i + 1) % pts.size()];
        a += u.x * v.y - v.x * u.y;
    }
    if (a < 0) std::reverse(pts.begin(), pts.end());   // one winding, so overlapping pieces union under nonzero
    DevPoly p;
    p.closed = true;
    p.pts = std::move(pts);
    out.push_back(std::move(p));
}
void add_disc(std::vector<DevPoly>& out, CGPoint c, double r) {
    std::vector<CGPoint> pts;
    pts.reserve(16);
    for (int i = 0; i < 16; ++i) {
        const double a = 2 * M_PI * i / 16;
        pts.push_back({c.x + r * std::cos(a), c.y + r * std::sin(a)});
    }
    add_poly(out, std::move(pts));
}

// A stroke is the union of one quad per segment plus a disc at every vertex (round join) and at the ends for a round
// cap. Thick enough to read on screen, and it handles every transform because it runs in device space.
void stroke_one(const DevPoly& p, double hw, int cap, std::vector<DevPoly>& out) {
    const auto& v = p.pts;
    for (size_t i = 0; i + 1 < v.size(); ++i) {
        const double dx = v[i + 1].x - v[i].x, dy = v[i + 1].y - v[i].y;
        const double len = std::sqrt(dx * dx + dy * dy);
        if (len < 1e-9) continue;
        const double nx = -dy / len * hw, ny = dx / len * hw;
        add_poly(out, {{v[i].x + nx, v[i].y + ny}, {v[i + 1].x + nx, v[i + 1].y + ny},
                       {v[i + 1].x - nx, v[i + 1].y - ny}, {v[i].x - nx, v[i].y - ny}});
    }
    for (size_t i = 1; i + 1 < v.size(); ++i) add_disc(out, v[i], hw);
    if (p.closed && v.size() > 2) { add_disc(out, v.front(), hw); add_disc(out, v.back(), hw); }
    if (cap != 0) {   // round or square: a disc is close enough for both at this size
        add_disc(out, v.front(), hw);
        add_disc(out, v.back(), hw);
    }
}

void stroke_subs(ContextExt* e, const std::vector<Subpath>& subs, const double col[4], double alpha) {
    if (!e) return;
    const double scale = std::sqrt(std::fabs(e->ctm.a * e->ctm.d - e->ctm.b * e->ctm.c));
    const double hw = std::max(e->lw * scale, 0.75) / 2;
    std::vector<DevPoly> path, out;
    dev_polys(subs, e->ctm, e->bmp.h, path);
    for (const DevPoly& p : path) stroke_one(p, hw, e->cap, out);
    Cover cv;
    raster(out, e->bmp.w, e->bmp.h, false, cv);
    paint_cover(e, cv, col, alpha);
}

struct Stop { double loc; double c[4]; };
struct GradExt : Ext { std::vector<Stop> stops; };

void sample_stops(const GradExt* g, double t, double out[4]) {
    out[0] = out[1] = out[2] = 0; out[3] = 0;
    if (!g || g->stops.empty()) return;
    if (t <= g->stops.front().loc) { for (int i = 0; i < 4; ++i) out[i] = g->stops.front().c[i]; return; }
    if (t >= g->stops.back().loc) { for (int i = 0; i < 4; ++i) out[i] = g->stops.back().c[i]; return; }
    for (size_t i = 0; i + 1 < g->stops.size(); ++i) {
        const Stop& a = g->stops[i];
        const Stop& b = g->stops[i + 1];
        if (t >= a.loc && t <= b.loc) {
            const double span = b.loc - a.loc;
            const double f = span > 1e-9 ? (t - a.loc) / span : 0;
            for (int k = 0; k < 4; ++k) out[k] = a.c[k] + (b.c[k] - a.c[k]) * f;
            return;
        }
    }
}

// One gradient shade over the whole clip region. `start`/`end` are already in device space.
void shade(ContextExt* e, const GradExt* g, CGPoint s, CGPoint t, double r0, double r1, int options, double alpha) {
    if (!e || !g || g->stops.empty()) return;
    int x0 = 0, y0 = 0, x1 = e->bmp.w, y1 = e->bmp.h;
    if (e->clip_on) {
        x0 = x1; y0 = y1; int ex = -1, ey = -1;
        for (int y = 0; y < e->bmp.h; ++y)
            for (int x = 0; x < e->bmp.w; ++x)
                if (e->clip[static_cast<size_t>(y) * e->bmp.w + x]) { x0 = std::min(x0, x); x1 = std::max(ex < 0 ? x : ex, x); y0 = std::min(y0, y); ey = std::max(ey, y); ex = std::max(ex, x); }
        if (ex < 0) return;
        x1 = ex + 1; y1 = ey + 1;
    }
    const double dx = t.x - s.x, dy = t.y - s.y;
    const double len2 = dx * dx + dy * dy;
    const bool radial = r0 >= 0;
    if (!radial && len2 < 1e-9) return;
    for (int y = std::max(0, y0); y < std::min(e->bmp.h, y1); ++y) {
        uint8_t* d = e->bmp.rgba.data() + static_cast<size_t>(y) * e->bmp.w * 4;
        for (int x = std::max(0, x0); x < std::min(e->bmp.w, x1); ++x) {
            if (e->clip_on && !e->clip[static_cast<size_t>(y) * e->bmp.w + x]) continue;
            const double px = x + 0.5, py = y + 0.5;
            double tt;
            if (radial) {
                const double dist = std::hypot(px - s.x, py - s.y);
                tt = (r1 - r0) > 1e-9 ? (dist - r0) / (r1 - r0) : 1;
            } else {
                tt = ((px - s.x) * dx + (py - s.y) * dy) / len2;
            }
            if (tt < 0) { if (!(options & 1)) continue; tt = 0; }
            if (tt > 1) { if (!(options & 2)) continue; tt = 1; }
            double c[4];
            sample_stops(g, tt, c);
            const double a = std::clamp(c[3] * alpha, 0.0, 1.0) * 255.0;
            if (a <= 0.5) continue;
            uint8_t* p = d + static_cast<size_t>(x) * 4;
            p[0] = static_cast<uint8_t>(std::min(255.0, c[0] * a + p[0] * (255 - a) / 255));
            p[1] = static_cast<uint8_t>(std::min(255.0, c[1] * a + p[1] * (255 - a) / 255));
            p[2] = static_cast<uint8_t>(std::min(255.0, c[2] * a + p[2] * (255 - a) / 255));
            p[3] = static_cast<uint8_t>(std::min(255.0, a + p[3] * (255 - a) / 255));
        }
    }
    e->td_dirty = true;
}
}  // namespace

namespace {
struct CGColorExt : Ext { double c[4] = {0, 0, 0, 1}; };

// The UIGraphics current-context stack. Drawing happens on the loader thread, but a nested context can be pushed from
// a block, so keep it locked.
std::mutex g_ui_mu;
std::vector<id> g_ui_stack;
}  // namespace

id cg_color(double r, double g, double b, double a) {
    id c = alloc(C_CGColor);
    auto* e = ext_get<CGColorExt>(c);
    e->c[0] = r; e->c[1] = g; e->c[2] = b; e->c[3] = a;
    return autorelease(c);
}

// A UIKit-style context: `scale` pixels per point, origin top-left (row = scale * y).
id cg_bitmap_context(int w, int h, double scale) {
    if (w <= 0 || h <= 0) { w = std::max(w, 1); h = std::max(h, 1); }
    id c = alloc(C_CGContext);
    auto* e = ext_get<ContextExt>(c);
    e->bmp.w = w;
    e->bmp.h = h;
    e->bmp.rgba.assign(static_cast<size_t>(w) * h * 4, 0);
    e->ctm = {scale, 0, 0, -scale, 0, static_cast<double>(h)};
    return autorelease(c);
}

void cg_draw_text(id context, const std::u16string& text, id font, double size, double kern, const double color[4], CGPoint at) {
    ContextExt* e = ext_as<ContextExt>(context);
    if (!e || text.empty()) return;
    load_user(e);
    const CGAffineTransform& m = e->ctm;
    const double k = std::hypot(m.a, m.b), pixels = size * k;
    const Face face = face_of(font);
    double pen = m.a * at.x + m.c * at.y + m.tx;
    const double row = e->bmp.h - (m.b * at.x + m.d * at.y + m.ty);
    for (size_t i = 0; i < text.size(); ++i) {
        uint32_t c = text[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < text.size()) c = 0x10000 + ((c - 0xd800) << 10) + (text[++i] - 0xdc00u);
        if (c < 0x20) continue;
        if (const GlyphBitmap* g = glyph_bitmap(face_for(face, c), c, pixels)) {
            const int gx = static_cast<int>(std::lround(pen)) + g->x, gy = static_cast<int>(std::lround(row)) + g->y;
            for (int y = std::max(0, gy); y < std::min(e->bmp.h, gy + g->h); ++y) {
                for (int x = std::max(0, gx); x < std::min(e->bmp.w, gx + g->w); ++x) {
                    const size_t pixel = static_cast<size_t>(y) * e->bmp.w + x;
                    if (e->clip_on && !e->clip[pixel]) continue;
                    const double a = g->cover[static_cast<size_t>(y - gy) * g->w + (x - gx)] * std::clamp(color[3] * e->alpha, 0.0, 1.0);
                    if (a <= 0.5) continue;
                    uint8_t* p = e->bmp.rgba.data() + pixel * 4;
                    for (int j = 0; j < 3; ++j) p[j] = static_cast<uint8_t>(std::min(255.0, color[j] * a + p[j] * (255 - a) / 255));
                    p[3] = static_cast<uint8_t>(std::min(255.0, a + p[3] * (255 - a) / 255));
                }
            }
        }
        pen += (glyph_advance(font, c, size) + kern) * k;
    }
    e->td_dirty = true;
    sync_user(e);
}

bool cg_context_pixels(id ctx, const uint8_t** rgba, int* w, int* h) {
    auto* e = ext_as<ContextExt>(ctx);
    if (!e || e->bmp.w <= 0) return false;
    const int W = e->bmp.w, H = e->bmp.h;
    if (e->td_dirty) {
        e->td = e->bmp.rgba;   // rows already run top-down, so this is the compositor's order as-is
        e->td_dirty = false;
    }
    if (rgba) *rgba = e->td.data();
    if (w) *w = W;
    if (h) *h = H;
    return true;
}

void path_move(id p, CGPoint q) { if (Path* x = path_of(p)) path_move_impl(x, q); }
void path_line(id p, CGPoint q) { if (Path* x = path_of(p)) path_line_impl(x, q); }
void path_close(id p) {
    Path* x = path_of(p);
    if (!x || x->subs.empty()) return;
    x->subs.back().closed = true;
    x->subs.push_back({});        // a later segment starts a new subpath
    x->subs.pop_back();
    x->have = false;
}
void path_clear(id p) { if (Path* x = path_of(p)) *x = Path{}; }
bool path_empty(id p) { Path* x = path_of(p); return !x || x->subs.empty(); }

void path_curve(id p, CGPoint c1, CGPoint c2, CGPoint to) {
    Path* x = path_of(p);
    if (!x) return;
    if (x->subs.empty() || x->have == false) path_move_impl(x, x->have ? x->cur : to);
    if (x->subs.empty()) return;
    const CGPoint p0 = x->subs.back().pts.back();
    const int N = 24;
    for (int i = 1; i <= N; ++i) {
        const double t = static_cast<double>(i) / N, u = 1 - t;
        const CGPoint q{u * u * u * p0.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * to.x,
                        u * u * u * p0.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y + t * t * t * to.y};
        path_line_impl(x, q);
    }
}

void path_quad(id p, CGPoint c, CGPoint to) {
    Path* x = path_of(p);
    if (!x) return;
    if (x->subs.empty()) path_move_impl(x, x->have ? x->cur : to);
    if (x->subs.empty()) return;
    const CGPoint p0 = x->subs.back().pts.back();
    const int N = 20;
    for (int i = 1; i <= N; ++i) {
        const double t = static_cast<double>(i) / N, u = 1 - t;
        path_line_impl(x, {u * u * p0.x + 2 * u * t * c.x + t * t * to.x, u * u * p0.y + 2 * u * t * c.y + t * t * to.y});
    }
}

void path_arc(id p, double cx, double cy, double r, double a0, double a1, bool clockwise) {
    Path* x = path_of(p);
    if (!x || r <= 0) return;
    double sweep = a1 - a0;
    if (clockwise) { while (sweep > 0) sweep -= 2 * M_PI; }
    else { while (sweep < 0) sweep += 2 * M_PI; }
    const int N = std::max(2, static_cast<int>(std::fabs(sweep) / (M_PI / 24)) + 1);
    const CGPoint start{cx + r * std::cos(a0), cy + r * std::sin(a0)};
    if (x->subs.empty()) path_move_impl(x, start);
    else path_line_impl(x, start);   // CoreGraphics joins the current point to the arc's start
    for (int i = 1; i <= N; ++i) {
        const double a = a0 + sweep * i / N;
        path_line_impl(x, {cx + r * std::cos(a), cy + r * std::sin(a)});
    }
}

void path_rect(id p, CGRect r) {
    Path* x = path_of(p);
    if (!x) return;
    Subpath s;
    s.closed = true;
    s.pts = {{r.origin.x, r.origin.y}, {r.origin.x + r.size.width, r.origin.y},
             {r.origin.x + r.size.width, r.origin.y + r.size.height}, {r.origin.x, r.origin.y + r.size.height}};
    x->subs.push_back(std::move(s));
    x->have = false;
}

void path_ellipse(id p, CGRect r) {
    Path* x = path_of(p);
    if (!x) return;
    const double cx = r.origin.x + r.size.width / 2, cy = r.origin.y + r.size.height / 2;
    const double rx = std::fabs(r.size.width) / 2, ry = std::fabs(r.size.height) / 2;
    Subpath s;
    s.closed = true;
    for (int i = 0; i < 40; ++i) {
        const double a = 2 * M_PI * i / 40;
        s.pts.push_back({cx + rx * std::cos(a), cy + ry * std::sin(a)});
    }
    x->subs.push_back(std::move(s));
    x->have = false;
}

void path_round_rect(id p, CGRect r, double radius) {
    const double rad = std::clamp(radius, 0.0, std::min(std::fabs(r.size.width), std::fabs(r.size.height)) / 2);
    if (rad < 0.5) { path_rect(p, r); return; }
    Path* x = path_of(p);
    if (!x) return;
    Subpath s;
    s.closed = true;
    const double x0 = r.origin.x, y0 = r.origin.y, x1 = x0 + r.size.width, y1 = y0 + r.size.height;
    struct Corner { double cx, cy, a0; };
    const Corner cs[4] = {{x1 - rad, y0 + rad, -M_PI / 2}, {x1 - rad, y1 - rad, 0}, {x0 + rad, y1 - rad, M_PI / 2}, {x0 + rad, y0 + rad, M_PI}};
    for (const Corner& c : cs)
        for (int i = 0; i <= 8; ++i) {
            const double a = c.a0 + (M_PI / 2) * i / 8;
            s.pts.push_back({c.cx + rad * std::cos(a), c.cy + rad * std::sin(a)});
        }
    x->subs.push_back(std::move(s));
    x->have = false;
}

bool cg_color_components(id c, double out[4]) {
    auto* e = c ? ext_as<CGColorExt>(c) : nullptr;
    if (!e) return false;
    for (int i = 0; i < 4; ++i) out[i] = e->c[i];
    return true;
}

id cg_context_image(id ctx) {
    auto* e = ext_as<ContextExt>(ctx);
    if (!e) return nullptr;
    return make_cgimage(std::make_shared<Bitmap>(e->bmp));
}

id cg_path_new() { return autorelease(alloc(C_CGPath)); }

id uigraphics_begin(CGSize size, double scale) {
    if (scale <= 0) scale = 2;
    id ctx = cg_bitmap_context(static_cast<int>(std::lround(size.width * scale)),
                               static_cast<int>(std::lround(size.height * scale)), scale);
    retain(ctx);
    ext_get<ContextExt>(ctx)->scale = scale;
    std::lock_guard<std::mutex> l(g_ui_mu);
    g_ui_stack.push_back(ctx);
    return ctx;
}

id uigraphics_current() {
    std::lock_guard<std::mutex> l(g_ui_mu);
    return g_ui_stack.empty() ? nullptr : g_ui_stack.back();
}

id uigraphics_end() {
    id ctx = nullptr;
    {
        std::lock_guard<std::mutex> l(g_ui_mu);
        if (g_ui_stack.empty()) return nullptr;
        ctx = g_ui_stack.back();
        g_ui_stack.pop_back();
    }
    auto* e = ext_as<ContextExt>(ctx);
    id img = nullptr;
    if (e) {
        auto b = std::make_shared<Bitmap>();
        b->w = e->bmp.w;
        b->h = e->bmp.h;
        b->rgba = e->bmp.rgba;
        img = make_uiimage(b, e->scale);
    }
    release(ctx);
    return img;
}

double* cg_context_color(id ctx, bool stroke) {
    ContextExt* e = ctx ? ext_as<ContextExt>(ctx) : nullptr;
    return !e ? nullptr : stroke ? e->stroke : e->fill;
}
void cg_fill_path_obj(id ctx, id path, bool evenodd, const double col[4], double alpha) {
    ContextExt* e = ext_as<ContextExt>(ctx);
    Path* p = path_of(path);
    if (e && p) fill_subs(e, p->subs, evenodd, col, alpha);
}

void cg_stroke_path_obj(id ctx, id path, const double col[4], double line_width, double alpha) {
    ContextExt* e = ext_as<ContextExt>(ctx);
    Path* p = path_of(path);
    if (!e || !p) return;
    const double old = e->lw;
    e->lw = line_width;
    stroke_subs(e, p->subs, col, alpha);
    e->lw = old;
}

void cg_clip_path_obj(id ctx, id path, bool evenodd) {
    ContextExt* e = ext_as<ContextExt>(ctx);
    Path* p = path_of(path);
    if (!e || !p) return;
    std::vector<DevPoly> polys;
    dev_polys(p->subs, e->ctm, e->bmp.h, polys);
    Cover cv;
    raster(polys, e->bmp.w, e->bmp.h, evenodd, cv);
    if (e->clip.size() != static_cast<size_t>(e->bmp.w) * e->bmp.h) e->clip.assign(static_cast<size_t>(e->bmp.w) * e->bmp.h, 1);
    for (int y = 0; y < e->bmp.h; ++y)
        for (int x = 0; x < e->bmp.w; ++x) {
            const size_t i = static_cast<size_t>(y) * e->bmp.w + x;
            bool inside = false;
            if (x >= cv.x0 && x < cv.x0 + cv.w && y >= cv.y0 && y < cv.y0 + cv.h)
                inside = cv.c[static_cast<size_t>(y - cv.y0) * cv.w + (x - cv.x0)] > 0.5f;
            if (!inside) e->clip[i] = 0;
        }
    e->clip_on = true;
}

void uigraphics_push(id ctx) {
    if (!ctx) return;
    retain(ctx);
    std::lock_guard<std::mutex> l(g_ui_mu);
    g_ui_stack.push_back(ctx);
}

void uigraphics_pop() {
    id ctx = nullptr;
    {
        std::lock_guard<std::mutex> l(g_ui_mu);
        if (g_ui_stack.empty()) return;
        ctx = g_ui_stack.back();
        g_ui_stack.pop_back();
    }
    release(ctx);
}

namespace {

void rect_into(Path* x, CGRect r) {
    Subpath s;
    s.closed = true;
    s.pts = {{r.origin.x, r.origin.y}, {r.origin.x + r.size.width, r.origin.y},
             {r.origin.x + r.size.width, r.origin.y + r.size.height}, {r.origin.x, r.origin.y + r.size.height}};
    x->subs.push_back(std::move(s));
    x->have = false;
}

void ellipse_into(Path* x, CGRect r) {
    const double cx = r.origin.x + r.size.width / 2, cy = r.origin.y + r.size.height / 2;
    const double rx = std::fabs(r.size.width) / 2, ry = std::fabs(r.size.height) / 2;
    Subpath s;
    s.closed = true;
    for (int i = 0; i < 40; ++i) {
        const double a = 2 * M_PI * i / 40;
        s.pts.push_back({cx + rx * std::cos(a), cy + ry * std::sin(a)});
    }
    x->subs.push_back(std::move(s));
    x->have = false;
}

CGAffineTransform mat_mul(CGAffineTransform a, CGAffineTransform b) {
    return {a.a * b.a + a.b * b.c, a.a * b.b + a.b * b.d, a.c * b.a + a.d * b.c, a.c * b.b + a.d * b.d,
            a.tx * b.a + a.ty * b.c + b.tx, a.tx * b.b + a.ty * b.d + b.ty};
}

CGAffineTransform mat_inv(CGAffineTransform t) {
    const double det = t.a * t.d - t.b * t.c;
    if (std::fabs(det) < 1e-12) return {1, 0, 0, 1, 0, 0};
    const double id = 1 / det;
    return {t.d * id, -t.b * id, -t.c * id, t.a * id, (t.c * t.ty - t.d * t.tx) * id, (t.b * t.tx - t.a * t.ty) * id};
}

ContextExt* cxe(id ctx) { return ext_as<ContextExt>(ctx); }

void ctx_begin_path(id ctx) { if (ContextExt* e = ext_as<ContextExt>(ctx)) e->path = Path{}; }
void ctx_move_to(id ctx, double x, double y) { if (ContextExt* e = ext_as<ContextExt>(ctx)) path_move_impl(&e->path, {x, y}); }
void ctx_line_to(id ctx, double x, double y) { if (ContextExt* e = ext_as<ContextExt>(ctx)) path_line_impl(&e->path, {x, y}); }
void ctx_add_rect(id ctx, CGRect r) { if (ContextExt* e = cxe(ctx)) rect_into(&e->path, r); }
void ctx_add_rects(id ctx, const CGRect* rs, long n) {
    ContextExt* e = cxe(ctx);
    if (!e || !rs) return;
    for (long i = 0; i < n; ++i) rect_into(&e->path, rs[i]);
}
void ctx_add_ellipse(id ctx, CGRect r) { if (ContextExt* e = cxe(ctx)) ellipse_into(&e->path, r); }
void ctx_add_arc(id ctx, double x, double y, double radius, double a0, double a1, int clockwise) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    double sweep = a1 - a0;
    if (clockwise) { while (sweep > 0) sweep -= 2 * M_PI; }
    else { while (sweep < 0) sweep += 2 * M_PI; }
    const int N = std::max(2, static_cast<int>(std::fabs(sweep) / (M_PI / 24)) + 1);
    const CGPoint start{x + radius * std::cos(a0), y + radius * std::sin(a0)};
    if (e->path.subs.empty()) path_move_impl(&e->path, start);
    else path_line_impl(&e->path, start);
    for (int i = 1; i <= N; ++i) {
        const double a = a0 + sweep * i / N;
        path_line_impl(&e->path, {x + radius * std::cos(a), y + radius * std::sin(a)});
    }
}
void ctx_add_arc_to_point(id ctx, double x1, double y1, double x2, double y2, double radius) {
    ContextExt* e = cxe(ctx);
    if (!e || e->path.subs.empty()) return;
    path_line_impl(&e->path, {x1, y1});   // a corner, rounded only when the radius is large
    path_line_impl(&e->path, {x2, y2});
}
void ctx_add_curve(id ctx, double c1x, double c1y, double c2x, double c2y, double x, double y) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    if (e->path.subs.empty()) path_move_impl(&e->path, {x, y});
    if (e->path.subs.empty()) return;
    const CGPoint p0 = e->path.subs.back().pts.back();
    const CGPoint c1{c1x, c1y}, c2{c2x, c2y}, p3{x, y};
    const int N = 24;
    for (int i = 1; i <= N; ++i) {
        const double t = static_cast<double>(i) / N, u = 1 - t;
        path_line_impl(&e->path, {u * u * u * p0.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * p3.x,
                                  u * u * u * p0.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y + t * t * t * p3.y});
    }
}
void ctx_add_quad(id ctx, double cx, double cy, double x, double y) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    if (e->path.subs.empty()) path_move_impl(&e->path, {x, y});
    if (e->path.subs.empty()) return;
    const CGPoint p0 = e->path.subs.back().pts.back();
    for (int i = 1; i <= 20; ++i) {
        const double t = static_cast<double>(i) / 20.0, u = 1 - t;
        path_line_impl(&e->path, {u * u * p0.x + 2 * u * t * cx + t * t * x, u * u * p0.y + 2 * u * t * cy + t * t * y});
    }
}
void ctx_add_path(id ctx, id src) {
    ContextExt* e = cxe(ctx);
    Path* s = path_of(src);
    if (!e || !s) return;
    for (const Subpath& sp : s->subs) e->path.subs.push_back(sp);
    e->path.have = false;
}
void ctx_close_path(id ctx) {
    ContextExt* e = cxe(ctx);
    if (!e || e->path.subs.empty()) return;
    e->path.subs.back().closed = true;
    e->path.have = false;
}
}  // namespace

namespace {

void ctx_fill_path(id ctx, int evenodd) {
    ContextExt* e = cxe(ctx);
    if (e) fill_subs(e, e->path.subs, evenodd != 0, e->fill, e->alpha);
}
void ctx_stroke_path(id ctx) {
    ContextExt* e = cxe(ctx);
    if (e) stroke_subs(e, e->path.subs, e->stroke, e->alpha);
}
void ctx_fill_rect(id ctx, CGRect r) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    std::vector<Subpath> subs;
    Subpath s;
    s.closed = true;
    s.pts = {{r.origin.x, r.origin.y}, {r.origin.x + r.size.width, r.origin.y},
             {r.origin.x + r.size.width, r.origin.y + r.size.height}, {r.origin.x, r.origin.y + r.size.height}};
    subs.push_back(s);
    fill_subs(e, subs, false, e->fill, e->alpha);
}
void ctx_stroke_rect(id ctx, CGRect r) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    std::vector<Subpath> subs;
    Subpath s;
    s.closed = true;
    s.pts = {{r.origin.x, r.origin.y}, {r.origin.x + r.size.width, r.origin.y},
             {r.origin.x + r.size.width, r.origin.y + r.size.height}, {r.origin.x, r.origin.y + r.size.height}};
    subs.push_back(s);
    stroke_subs(e, subs, e->stroke, e->alpha);
}
void ctx_stroke_rect_width(id ctx, CGRect r, double w) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    const double old = e->lw;
    e->lw = w;
    ctx_stroke_rect(ctx, r);
    e->lw = old;
}
void ctx_fill_ellipse(id ctx, CGRect r) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    std::vector<Subpath> subs;
    Subpath s;
    s.closed = true;
    const double cx = r.origin.x + r.size.width / 2, cy = r.origin.y + r.size.height / 2;
    for (int i = 0; i < 40; ++i) {
        const double a = 2 * M_PI * i / 40;
        s.pts.push_back({cx + std::fabs(r.size.width) / 2 * std::cos(a), cy + std::fabs(r.size.height) / 2 * std::sin(a)});
    }
    subs.push_back(s);
    fill_subs(e, subs, false, e->fill, e->alpha);
}
void ctx_stroke_ellipse(id ctx, CGRect r) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    std::vector<Subpath> subs;
    Subpath s;
    s.closed = true;
    const double cx = r.origin.x + r.size.width / 2, cy = r.origin.y + r.size.height / 2;
    for (int i = 0; i < 40; ++i) {
        const double a = 2 * M_PI * i / 40;
        s.pts.push_back({cx + std::fabs(r.size.width) / 2 * std::cos(a), cy + std::fabs(r.size.height) / 2 * std::sin(a)});
    }
    subs.push_back(s);
    stroke_subs(e, subs, e->stroke, e->alpha);
}

// Clipping: rasterize the current path into a per-pixel mask and intersect it with the one already in force.
void ctx_clip(id ctx, int evenodd) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    std::vector<DevPoly> polys;
    dev_polys(e->path.subs, e->ctm, e->bmp.h, polys);
    Cover cv;
    raster(polys, e->bmp.w, e->bmp.h, evenodd != 0, cv);
    if (e->clip.size() != static_cast<size_t>(e->bmp.w) * e->bmp.h) e->clip.assign(static_cast<size_t>(e->bmp.w) * e->bmp.h, 1);
    for (int y = 0; y < e->bmp.h; ++y)
        for (int x = 0; x < e->bmp.w; ++x) {
            const size_t i = static_cast<size_t>(y) * e->bmp.w + x;
            bool inside = false;
            if (x >= cv.x0 && x < cv.x0 + cv.w && y >= cv.y0 && y < cv.y0 + cv.h)
                inside = cv.c[static_cast<size_t>(y - cv.y0) * cv.w + (x - cv.x0)] > 0.5f;
            if (!inside) e->clip[i] = 0;
        }
    e->clip_on = true;
    e->path = {};   // clipping consumes the path
}

void ctx_clip_to_rect(id ctx, CGRect r) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    if (e->clip.size() != static_cast<size_t>(e->bmp.w) * e->bmp.h) e->clip.assign(static_cast<size_t>(e->bmp.w) * e->bmp.h, 1);
    const CGAffineTransform& m = e->ctm;
    const int h = e->bmp.h;
    CGPoint c[4] = {to_dev(m, {r.origin.x, r.origin.y}, h), to_dev(m, {r.origin.x + r.size.width, r.origin.y}, h),
                    to_dev(m, {r.origin.x, r.origin.y + r.size.height}, h),
                    to_dev(m, {r.origin.x + r.size.width, r.origin.y + r.size.height}, h)};
    int x0 = e->bmp.w, x1 = 0, y0 = e->bmp.h, y1 = 0;
    for (const CGPoint& q : c) { x0 = std::min(x0, static_cast<int>(std::floor(q.x))); x1 = std::max(x1, static_cast<int>(std::ceil(q.x))); y0 = std::min(y0, static_cast<int>(std::floor(q.y))); y1 = std::max(y1, static_cast<int>(std::ceil(q.y))); }
    for (int y = 0; y < e->bmp.h; ++y)
        for (int x = 0; x < e->bmp.w; ++x) {
            const size_t i = static_cast<size_t>(y) * e->bmp.w + x;
            if (x < x0 || x >= x1 || y < y0 || y >= y1) e->clip[i] = 0;
        }
    e->clip_on = true;
}
}  // namespace

namespace {

void ctx_set_fill_color(id ctx, id color) {
    ContextExt* e = cxe(ctx);
    if (!e || !color) return;
    if (CGColorExt* c = ext_as<CGColorExt>(color)) { for (int i = 0; i < 4; ++i) e->fill[i] = c->c[i]; return; }
    color_components(color, e->fill);   // a UIColor is toll-free bridged to CGColor on iOS
}
void ctx_set_stroke_color(id ctx, id color) {
    ContextExt* e = cxe(ctx);
    if (!e || !color) return;
    if (CGColorExt* c = ext_as<CGColorExt>(color)) { for (int i = 0; i < 4; ++i) e->stroke[i] = c->c[i]; return; }
    color_components(color, e->stroke);
}
void ctx_set_rgb_stroke(id ctx, double r, double g, double b, double a) {
    if (ContextExt* e = cxe(ctx)) { e->stroke[0] = r; e->stroke[1] = g; e->stroke[2] = b; e->stroke[3] = a; }
}
void ctx_set_gray_stroke(id ctx, double v, double a) { ctx_set_rgb_stroke(ctx, v, v, v, a); }
void ctx_set_line_width(id ctx, double w) { if (ContextExt* e = cxe(ctx)) e->lw = w; }
void ctx_set_alpha(id ctx, double a) { if (ContextExt* e = cxe(ctx)) e->alpha = a; }
void ctx_set_cap(id ctx, int c) { if (ContextExt* e = cxe(ctx)) e->cap = c; }
void ctx_set_join(id ctx, int j) { if (ContextExt* e = cxe(ctx)) e->join = j; }
void ctx_save(id ctx) {
    ContextExt* e = cxe(ctx);
    if (!e) return;
    e->saved.push_back(*e);
}
void ctx_restore(id ctx) {
    ContextExt* e = cxe(ctx);
    if (!e || e->saved.empty()) return;
    static_cast<DrawState&>(*e) = std::move(e->saved.back());
    e->saved.pop_back();
}
void ctx_translate(id ctx, double tx, double ty) {
    ContextExt* e = cxe(ctx);
    if (e) e->ctm = mat_mul(e->ctm, {1, 0, 0, 1, tx, ty});
}
void ctx_scale(id ctx, double sx, double sy) {
    ContextExt* e = cxe(ctx);
    if (e) e->ctm = mat_mul(e->ctm, {sx, 0, 0, sy, 0, 0});
}
void ctx_rotate(id ctx, double a) {
    ContextExt* e = cxe(ctx);
    if (e) e->ctm = mat_mul(e->ctm, {std::cos(a), std::sin(a), -std::sin(a), std::cos(a), 0, 0});
}
void ctx_concat(id ctx, CGAffineTransform t) {
    ContextExt* e = cxe(ctx);
    if (e) e->ctm = mat_mul(e->ctm, t);
}
CGAffineTransform ctx_get_ctm(id ctx) {
    ContextExt* e = cxe(ctx);
    return e ? e->ctm : CGAffineTransform{1, 0, 0, 1, 0, 0};
}

// The image at (x, y) in its own pixels, blended from the four around it, times alpha.
void sample(const Bitmap& b, double x, double y, double alpha, uint8_t out[4]) {
    const double fx = std::min(b.w - 1.0, std::max(0.0, x - 0.5)), fy = std::min(b.h - 1.0, std::max(0.0, y - 0.5));
    const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy), x1 = std::min(b.w - 1, x0 + 1), y1 = std::min(b.h - 1, y0 + 1);
    const double ax = fx - x0, ay = fy - y0;
    auto at = [&](int px, int py) { return b.rgba.data() + (static_cast<size_t>(py) * b.w + px) * 4; };
    const uint8_t *p00 = at(x0, y0), *p10 = at(x1, y0), *p01 = at(x0, y1), *p11 = at(x1, y1);
    for (int i = 0; i < 4; ++i) out[i] = static_cast<uint8_t>(alpha * ((p00[i] * (1 - ax) + p10[i] * ax) * (1 - ay) + (p01[i] * (1 - ax) + p11[i] * ax) * ay) + 0.5);
}

void ctx_draw_image_now(id ctx, CGRect r, id img) {
    ContextExt* e = cxe(ctx);
    auto b = image_bitmap(img);
    if (!e || !b || b->w <= 0 || b->h <= 0) return;
    const int H = e->bmp.h, W = e->bmp.w;
    const CGAffineTransform inv = mat_inv(e->ctm);
    CGPoint c[4] = {to_dev(e->ctm, {r.origin.x, r.origin.y}, H), to_dev(e->ctm, {r.origin.x + r.size.width, r.origin.y}, H),
                    to_dev(e->ctm, {r.origin.x, r.origin.y + r.size.height}, H),
                    to_dev(e->ctm, {r.origin.x + r.size.width, r.origin.y + r.size.height}, H)};
    int x0 = W, x1 = 0, y0 = H, y1 = 0;
    for (const CGPoint& q : c) { x0 = std::min(x0, static_cast<int>(std::floor(q.x))); x1 = std::max(x1, static_cast<int>(std::ceil(q.x))); y0 = std::min(y0, static_cast<int>(std::floor(q.y))); y1 = std::max(y1, static_cast<int>(std::ceil(q.y))); }
    x0 = std::max(x0, 0); y0 = std::max(y0, 0); x1 = std::min(x1, W); y1 = std::min(y1, H);
    for (int y = y0; y < y1; ++y) {
        uint8_t* d = e->bmp.rgba.data() + static_cast<size_t>(y) * W * 4;
        for (int x = x0; x < x1; ++x) {
            if (e->clip_on && !e->clip[static_cast<size_t>(y) * W + x]) continue;
            // device pixel centre back to user space, then into the image's unit square
            const double dx = x + 0.5, dy = H - (y + 0.5);
            const double ux = inv.a * dx + inv.c * dy + inv.tx;
            const double uy = inv.b * dx + inv.d * dy + inv.ty;
            const double u = (ux - r.origin.x) / r.size.width;
            const double v = (uy - r.origin.y) / r.size.height;
            if (u < 0 || u >= 1 || v < 0 || v >= 1) continue;
            uint8_t s[4];
            sample(*b, u * b->w, (1 - v) * b->h, e->alpha, s);                     // image row 0 is its top
            uint8_t* p = d + static_cast<size_t>(x) * 4;
            const int a = s[3];
            p[0] = static_cast<uint8_t>(std::min(255, s[0] + p[0] * (255 - a) / 255));
            p[1] = static_cast<uint8_t>(std::min(255, s[1] + p[1] * (255 - a) / 255));
            p[2] = static_cast<uint8_t>(std::min(255, s[2] + p[2] * (255 - a) / 255));
            p[3] = static_cast<uint8_t>(std::min(255, a + p[3] * (255 - a) / 255));
        }
    }
    e->td_dirty = true;
}
}  // namespace

// UIKit draws images the right way up in its flipped contexts.
void draw_upright(id image, CGRect r, double alpha) {
    id ctx = uigraphics_current();
    ContextExt* e = cxe(ctx);
    if (!e || r.size.width <= 0 || r.size.height <= 0) return;
    const CGAffineTransform ctm = e->ctm;
    const double was = e->alpha;
    e->ctm = mat_mul(ctm, {1, 0, 0, -1, 0, 2 * r.origin.y + r.size.height});
    e->alpha *= alpha;
    ctx_draw_image_now(ctx, r, image);
    e->ctm = ctm;
    e->alpha = was;
}

// The image as a stencil, its alpha in one colour, scaled down to fit `most` points.
id uiimage_tinted(id image, double most, const double c[4]) {
    auto b = image_bitmap(image);
    if (!b || b->w <= 0 || b->h <= 0) return nullptr;
    auto out = std::make_shared<Bitmap>(*b);
    for (size_t i = 0; i + 3 < out->rgba.size(); i += 4) {
        const double a = out->rgba[i + 3] * c[3];
        for (int k = 0; k < 3; ++k) out->rgba[i + k] = static_cast<uint8_t>(a * c[k] + 0.5);
        out->rgba[i + 3] = static_cast<uint8_t>(a + 0.5);
    }
    const CGSize z = send<CGSize>(image, "size");
    const double k = std::min(1.0, most / std::max(1.0, std::max(z.width, z.height)));
    return make_uiimage(out, b->w / std::max(1.0, z.width * k));
}

namespace {

void ctx_draw_linear(id ctx, id grad, CGPoint start, CGPoint end, int options) {
    ContextExt* e = cxe(ctx);
    GradExt* g = ext_as<GradExt>(grad);
    if (!e || !g) return;
    shade(e, g, to_dev(e->ctm, start, e->bmp.h), to_dev(e->ctm, end, e->bmp.h), -1, -1, options, e->alpha);
}
void ctx_draw_radial(id ctx, id grad, CGPoint start, double r0, CGPoint end, double r1, int options) {
    ContextExt* e = cxe(ctx);
    GradExt* g = ext_as<GradExt>(grad);
    if (!e || !g) return;
    const double scale = std::sqrt(std::fabs(e->ctm.a * e->ctm.d - e->ctm.b * e->ctm.c));
    shade(e, g, to_dev(e->ctm, start, e->bmp.h), to_dev(e->ctm, end, e->bmp.h), r0 * scale, r1 * scale, options, e->alpha);
}

// Text drawn through the current font/encoding: the bytes are Latin-1 (kCGEncodingMacRoman's low range), which is how
// apps draw ASCII labels into a context.
id uigraphics_image() {
    id ctx = uigraphics_current();
    auto* e = ext_as<ContextExt>(ctx);
    if (!e) return nullptr;
    auto b = std::make_shared<Bitmap>();
    b->w = e->bmp.w;
    b->h = e->bmp.h;
    b->rgba = e->bmp.rgba;
    return make_uiimage(b, e->scale);
}

void path_append(id dst, id src) {
    Path* a = path_of(dst);
    Path* b = path_of(src);
    if (!a || !b) return;
    for (const Subpath& s : b->subs) a->subs.push_back(s);
}

void ctx_show_text(id ctx, double x, double y, const char* text, size_t len) {
    ContextExt* e = cxe(ctx);
    if (!e || !text || !host_text_draw) return;
    std::u16string u;
    u.reserve(len);
    for (size_t i = 0; i < len; ++i) u.push_back(static_cast<char16_t>(static_cast<unsigned char>(text[i])));
    if (u.empty()) return;
    const CGAffineTransform& m = e->ctm;
    const double px = m.a * x + m.c * y + m.tx;
    const double py = e->bmp.h - (m.b * x + m.d * y + m.ty);
    auto byte = [](double v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0, 1.0) * 255)); };
    const uint32_t rgba = byte(e->fill[0]) << 24 | byte(e->fill[1]) << 16 | byte(e->fill[2]) << 8 | byte(e->fill[3]);
    host_text_draw(reinterpret_cast<const uint16_t*>(u.data()), static_cast<int>(u.size()), static_cast<float>(e->font_size), rgba,
                   e->bmp.rgba.data(), e->bmp.w, e->bmp.h, static_cast<float>(px), static_cast<float>(py));
    e->td_dirty = true;
}

// UIRectFill / UIRectFrame draw through the current UIGraphics context.
void uigraphics_reset_current() {
    id ctx = uigraphics_current();
    if (ContextExt* e = ext_as<ContextExt>(ctx)) e->clip_on = false;
}

void ui_rect_fill(CGRect r) {
    id ctx = uigraphics_current();
    if (ctx) ctx_fill_rect(ctx, r);
}
void ui_rect_frame(CGRect r) {
    id ctx = uigraphics_current();
    if (ctx) ctx_stroke_rect(ctx, r);
}
void ui_rect_clip(CGRect r) {
    id ctx = uigraphics_current();
    if (ctx) ctx_clip_to_rect(ctx, r);
}
}  // namespace

namespace {

// LOADER_CG_SELFTEST=<path>: draw a known scene through the CoreGraphics path and write it as a PPM, with coverage
// counts. It needs no guest app, so the rasterizer (fills, strokes, clip, gradient, rounded corners, text) can be
// checked on any device build.
void cg_selftest(const char* path) {
    const int W = 240, H = 160, S = 3;
    id ctx = cg_bitmap_context(W * S, H * S, S);
    ctx_fill_rect(ctx, CGRect{{0, 0}, {double(W), double(H)}});
    // a filled rounded rect with a border, a stroked circle, a diagonal line and a gradient strip
    id p1 = alloc(C_CGPath);
    path_round_rect(p1, CGRect{{10, 10}, {70, 40}}, 10);
    double red[4] = {0.90, 0.25, 0.25, 1};
    cg_fill_path_obj(ctx, p1, false, red, 1);
    double white[4] = {1, 1, 1, 1};
    cg_stroke_path_obj(ctx, p1, white, 2, 1);
    id p2 = alloc(C_CGPath);
    path_ellipse(p2, CGRect{{100, 10}, {50, 50}});
    double green[4] = {0.2, 0.85, 0.45, 1};
    cg_stroke_path_obj(ctx, p2, green, 4, 1);
    id p3 = alloc(C_CGPath);
    path_move(p3, {10, 70});
    path_line(p3, {220, 70});
    path_line(p3, {220, 100});
    double blue[4] = {0.3, 0.55, 1, 1};
    cg_stroke_path_obj(ctx, p3, blue, 3, 1);
    id g = alloc(C_CGGradient);
    auto* ge = ext_get<GradExt>(g);
    ge->stops.push_back({0, {0.1, 0.2, 0.9, 1}});
    ge->stops.push_back({1, {0.95, 0.95, 0.2, 1}});
    id p4 = alloc(C_CGPath);
    path_rect(p4, CGRect{{10, 110}, {200, 30}});
    cg_clip_path_obj(ctx, p4, false);
    ctx_draw_linear(ctx, g, {10, 110}, {210, 140}, 3);
    {   // text through the context, below the gradient strip
        cg_set_rgb_fill(ctx, 1, 1, 1, 1);
        ContextExt* ce = ext_as<ContextExt>(ctx);
        if (ce) ce->font_size = 16;
        ctx_show_text(ctx, 14, 152, "UILabel 123", 11);
    }
    const uint8_t* px = nullptr;
    int w = 0, h = 0;
    if (!cg_context_pixels(ctx, &px, &w, &h) || !px) { log("cg selftest: no pixels"); return; }
    size_t lit = 0, bgish = 0;
    for (int i = 0; i < w * h; ++i) {
        const uint8_t* q = px + static_cast<size_t>(i) * 4;
        if (q[0] > 40 || q[1] > 40 || q[2] > 60) ++lit;
        else ++bgish;
    }
    log("cg selftest: %dx%d, %zu drawn px, %zu background px", w, h, lit, bgish);
    if (FILE* f = fopen(path, "wb")) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int i = 0; i < w * h; ++i) fwrite(px + static_cast<size_t>(i) * 4, 1, 3, f);
        fclose(f);
        log("cg selftest: wrote %s", path);
    } else {
        log("cg selftest: cannot open %s", path);
    }
}
}  // namespace

void init_cg() {
    C_CTLine = def_class("CTLine", "NSObject");
    C_UIImage = def_class("UIImage", "NSObject");
    Class I = C_UIImage;
    defc(I, "imageNamed:", +[](id, SEL, id n) -> id { return n ? image_named(utf8(n)) : nullptr; });
    // A nested bundle's loose files are looked up in that bundle; its catalog is already part of the shared one.
    auto in_bundle = +[](id, SEL, id n, id bundle, id) -> id {
        if (!n) return nullptr;
        if (bundle) {
            for (const char* suffix : {"@3x", "@2x", ""}) {
                id p = send(bundle, "pathForResource:ofType:", str(utf8(n) + suffix), str("png"));
                if (!p) continue;
                if (auto b = load_bitmap_file(utf8(p))) return make_uiimage(b, suffix[0] ? suffix[1] - '0' : 1);
            }
        }
        return image_named(utf8(n));
    };
    defc(I, "imageNamed:inBundle:withConfiguration:", in_bundle);
    defc(I, "imageNamed:inBundle:compatibleWithTraitCollection:", in_bundle);
    defc(I, "imageWithContentsOfFile:", +[](id, SEL, id path) -> id { auto b = load_bitmap_file(remap_path(utf8(path))); double sc = utf8(path).find("@2x") != std::string::npos ? 2 : 1; return make_uiimage(b, sc); });
    defc(I, "imageWithData:", +[](id, SEL, id d) -> id {
        auto b = std::make_shared<Bitmap>();
        if (!decode_image(data_bytes(d), data_len(d), *b)) return nullptr;
        return make_uiimage(b, 1);
    });
    defc(I, "imageWithData:scale:", +[](id, SEL, id d, double s) -> id {
        auto b = std::make_shared<Bitmap>();
        if (!decode_image(data_bytes(d), data_len(d), *b)) return nullptr;
        return make_uiimage(b, s);
    });
    defc(I, "imageWithCGImage:", +[](id, SEL, id cg) -> id { return make_uiimage(image_raw(cg), 1); });
    defc(I, "imageWithCGImage:scale:orientation:", +[](id, SEL, id cg, double s, long) -> id { return make_uiimage(image_raw(cg), s); });
    def(I, "initWithContentsOfFile:", +[](id self, SEL, id path) -> id {
        auto b = load_bitmap_file(remap_path(utf8(path)));
        if (!b) { release(self); return nullptr; }
        auto* e = ext_get<ImageExt>(self);
        e->bmp = b;
        e->scale = utf8(path).find("@2x") != std::string::npos ? 2 : 1;
        return self;
    });
    def(I, "initWithData:", +[](id self, SEL, id d) -> id {
        auto b = std::make_shared<Bitmap>();
        if (!decode_image(data_bytes(d), data_len(d), *b)) { release(self); return nullptr; }
        ext_get<ImageExt>(self)->bmp = b;
        return self;
    });
    def(I, "initWithCGImage:", +[](id self, SEL, id cg) -> id { ext_get<ImageExt>(self)->bmp = image_raw(cg); return self; });
    def(I, "size", +[](id self, SEL) -> CGSize {
        auto* e = ext_get<ImageExt>(self);
        if (!e->bmp) return {0, 0};
        return {e->bmp->w / e->scale, e->bmp->h / e->scale};
    });
    def(I, "scale", +[](id self, SEL) -> double { return ext_get<ImageExt>(self)->scale; });
    def(I, "imageOrientation", +[](id self, SEL) -> long { return ext_get<ImageExt>(self)->orientation; });
    def(I, "CGImage", +[](id self, SEL) -> id {
        auto* e = ext_get<ImageExt>(self);
        if (!e->cg && e->bmp) e->cg = retain(make_cgimage(e->bmp));
        return e->cg;
    });
    def(I, "stretchableImageWithLeftCapWidth:topCapHeight:", +[](id self, SEL, long, long) -> id { return self; });
    def(I, "resizableImageWithCapInsets:", +[](id self, SEL, CGRect) -> id { return self; });
    def(I, "resizableImageWithCapInsets:resizingMode:", +[](id self, SEL, CGRect, long) -> id { return self; });
    def(I, "imageWithRenderingMode:", +[](id self, SEL, long) -> id { return self; });
    def(I, "imageFlippedForRightToLeftLayoutDirection", +[](id self, SEL) -> id { return self; });
    def(I, "leftCapWidth", +[](id, SEL) -> long { return 0; });
    def(I, "topCapHeight", +[](id, SEL) -> long { return 0; });
    def(I, "drawInRect:", +[](id self, SEL, CGRect r) { draw_upright(self, r, 1); });
    def(I, "drawAtPoint:", +[](id self, SEL, CGPoint p) { draw_upright(self, {p, send<CGSize>(self, "size")}, 1); });
    def(I, "drawInRect:blendMode:alpha:", +[](id self, SEL, CGRect r, long, double a) { draw_upright(self, r, a); });
    def(I, "drawAsPatternInRect:", +[](id, SEL, CGRect) {});
    def(I, "copyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });

    C_CGImageRef = def_class("__CGImage", "NSObject");
    C_CGContext = def_class("__CGContext", "NSObject");
    C_CGDataProvider = def_class("__CGDataProvider", "NSObject");
    C_CGColorSpace = def_class("__CGColorSpace", "NSObject");
    C_CGColor = def_class("__CGColor", "NSObject");
    C_CGFont = def_class("__CGFont", "NSObject");
    C_CGGradient = def_class("__CGGradient", "NSObject");
    C_CGPath = def_class("__CGPath", "NSObject");

    // UIGraphics image context stack
    Class S = class_named("NSString");
    (void)S;
    if (const char* st = getenv("LOADER_CG_SELFTEST")) cg_selftest(st);
}

// CoreText cannot install a face into Android's font stack, so report success: the caller's fallback path (an
// exception or a user-visible error) is worse than a no-op that keeps the app's font list consistent.
bool fonts_register(const std::string& path);              // app_font.cpp
static bool ct_font_manager_register(id url, unsigned, void*) { return url && fonts_register(utf8(send(url, "path"))); }

void register_cg_symbols(std::unordered_map<std::string, void*>& m) {
    auto r = [&](const char* n, auto f) { m[n] = reinterpret_cast<void*>(f); };
    // CGGeometry
    r("_CGAffineTransformMake", +[](double a, double b, double c, double d, double tx, double ty) -> CGAffineTransform { return {a, b, c, d, tx, ty}; });
    r("_CGAffineTransformConcat", &cg_concat);
    r("_CGAffineTransformInvert", &cg_invert);
    r("_CGAffineTransformMakeRotation", &cg_make_rotation);
    r("_CGAffineTransformMakeScale", &cg_make_scale);
    r("_CGAffineTransformMakeTranslation", &cg_make_translation);
    r("_CGAffineTransformRotate", &cg_rotate);
    r("_CGAffineTransformScale", &cg_scale);
    r("_CGAffineTransformTranslate", &cg_translate);
    r("_CGAffineTransformEqualToTransform", &cg_equal_transform);
    r("_CGPointApplyAffineTransform", &cg_apply_point);
    r("_CGSizeApplyAffineTransform", &cg_apply_size);
    r("_CGRectApplyAffineTransform", &cg_apply_rect);
    r("_CGRectStandardize", &cg_rect_standardize);
    r("_CGRectIntegral", &cg_rect_integral);
    r("_CGRectInset", &cg_rect_inset);
    r("_CGRectOffset", &cg_rect_offset);
    r("_CGRectUnion", &cg_rect_union);
    r("_CGRectIntersection", &cg_rect_intersection);
    r("_CGRectContainsPoint", &cg_rect_contains_point);
    r("_CGRectContainsRect", &cg_rect_contains_rect);
    r("_CGRectIntersectsRect", &cg_rect_intersects);
    r("_CGRectIsEmpty", &cg_rect_is_empty);
    r("_CGRectIsNull", &cg_rect_is_null);
    r("_CGRectEqualToRect", &cg_rect_equal);
    r("_CGPointEqualToPoint", &cg_point_equal);
    r("_CGSizeEqualToSize", &cg_size_equal);
    r("_CGRectGetMinX", &cg_rect_get_min_x);
    r("_CGRectGetMinY", &cg_rect_get_min_y);
    r("_CGRectGetMaxX", &cg_rect_get_max_x);
    r("_CGRectGetMaxY", &cg_rect_get_max_y);
    r("_CGRectGetMidX", &cg_rect_get_mid_x);
    r("_CGRectGetMidY", &cg_rect_get_mid_y);
    r("_CGRectGetWidth", &cg_rect_get_width);
    r("_CGRectGetHeight", &cg_rect_get_height);
    r("_CGPointMakeWithDictionaryRepresentation", &cg_point_from_dict);
    r("_CGRectMakeWithDictionaryRepresentation", &cg_rect_from_dict);
    // color spaces
    r("_CGColorSpaceCreateDeviceRGB", &cg_colorspace_rgb);
    r("_CGColorSpaceCreateDeviceGray", &cg_colorspace_gray);
    r("_CGColorSpaceCreateWithName", +[](id) -> void* { return reinterpret_cast<void*>(1); });
    r("_CGColorSpaceRelease", &cg_release_noop);
    r("_CGColorSpaceRetain", +[](void* c) -> void* { return c; });
    r("_CGColorSpaceGetModel", &cg_colorspace_model);
    r("_CGColorSpaceGetNumberOfComponents", &cg_colorspace_components);
    // bitmap contexts
    r("_CGBitmapContextCreate", &cg_bitmap_context_create);
    r("_CGBitmapContextCreateImage", &cg_bitmap_context_create_image);
    r("_CGBitmapContextGetData", &cg_bitmap_context_get_data);
    r("_CGBitmapContextGetWidth", &cg_bitmap_context_get_width);
    r("_CGBitmapContextGetHeight", &cg_bitmap_context_get_height);
    r("_CGBitmapContextGetBytesPerRow", &cg_bitmap_context_get_bpr);
    r("_CGContextRelease", &cg_release_noop);
    r("_CGContextRetain", &cg_retain_id);
    r("_CGContextDrawImage", &cg_draw_image);
    // images
    r("_CGImageRelease", +[](id img) { release(img); });   // the Create functions and CGImageRetain return +1
    r("_CGImageRetain", &cg_retain_id);
    r("_CGImageCreateCopy", &cg_image_create_copy);
    r("_CGImageCreateWithImageInRect", &cg_image_create_with_image_in_rect);
    r("_CGImageCreateWithPNGDataProvider", &cg_image_from_png);
    r("_CGImageCreateWithJPEGDataProvider", &cg_image_from_jpeg);
    r("_CGImageGetWidth", &cg_image_get_width);
    r("_CGImageGetHeight", &cg_image_get_height);
    r("_CGImageGetBitsPerComponent", &cg_image_get_bpc);
    r("_CGImageGetBitsPerPixel", &cg_image_get_bpp);
    r("_CGImageGetBytesPerRow", &cg_image_get_bpr);
    r("_CGImageGetColorSpace", &cg_image_get_colorspace);
    r("_CGImageGetAlphaInfo", &cg_image_get_alpha);
    r("_CGImageGetBitmapInfo", &cg_image_get_alpha);
    r("_CGImageIsMask", +[](id) -> bool { return false; });
    // data providers
    r("_CGDataProviderCreateWithData", &cg_provider_with_data);
    r("_CGImageGetDataProvider", &cg_image_get_provider);
    r("_CGDataProviderCopyData", &cg_provider_copy_data);
    r("_CGDataProviderCreateWithCFData", &cg_provider_with_cfdata);
    r("_CGDataProviderCreateWithFilename", &cg_provider_with_file);
    r("_CGDataProviderRelease", +[](id provider) { release(provider); });
    r("_CGDataProviderRetain", &cg_retain_id);
    // colors / fonts / gradients: inert handles (the game's own GL path does the real drawing)
    r("_CGColorCreate", +[](void*, const double* c) -> id { return cg_color(c[0], c[1], c[2], c[3]); });
    r("_CGColorCreateGenericRGB", +[](double r, double g, double b, double a) -> id { return cg_color(r, g, b, a); });
    r("_CGColorCreateGenericGray", +[](double v, double a) -> id { return cg_color(v, v, v, a); });
    r("_CGColorGetComponents", +[](id c) -> const double* { auto* e = ext_as<CGColorExt>(c); static const double k[4] = {0, 0, 0, 1}; return e ? e->c : k; });
    r("_CGColorGetNumberOfComponents", +[](id) -> size_t { return 4; });
    r("_CGColorRelease", &cg_release_noop);
    r("_CGColorRetain", +[](void* c) -> void* { return c; });
    r("_CGFontCreateWithFontName", &cg_font_create);
    r("_CGFontCreateWithDataProvider", +[](id) -> void* { return reinterpret_cast<void*>(0x5); });
    r("_CGFontRelease", &cg_release_noop);
    r("_CGFontCopyTableForTag", +[](void*, uint32_t) -> id { return nullptr; });
    r("_CGFontGetNumberOfGlyphs", +[](void*) -> size_t { return 0; });
    r("_CGGradientCreateWithColors", +[](void*, id colors, const double* locs) -> id {
        id g = alloc(C_CGGradient);
        auto* e = ext_get<GradExt>(g);
        const NSUInteger n = colors ? send<NSUInteger>(colors, "count") : 0;
        for (NSUInteger i = 0; i < n; ++i) {
            id c = send(colors, "objectAtIndex:", i);
            Stop s;
            s.loc = locs ? locs[i] : (n > 1 ? static_cast<double>(i) / (n - 1) : 0);
            double rgba[4] = {0, 0, 0, 1};
            if (CGColorExt* ce = ext_as<CGColorExt>(c)) { for (int k = 0; k < 4; ++k) rgba[k] = ce->c[k]; }
            else color_components(c, rgba);
            for (int k = 0; k < 4; ++k) s.c[k] = rgba[k];
            e->stops.push_back(s);
        }
        return autorelease(g);
    });
    r("_CGGradientCreateWithColorComponents", +[](void*, const double* comps, const double* locs, size_t n) -> id {
        id g = alloc(C_CGGradient);
        auto* e = ext_get<GradExt>(g);
        if (comps)
            for (size_t i = 0; i < n; ++i) {
                Stop s;
                s.loc = locs ? locs[i] : (n > 1 ? static_cast<double>(i) / (n - 1) : 0);
                for (int k = 0; k < 4; ++k) s.c[k] = comps[i * 4 + k];
                e->stops.push_back(s);
            }
        return autorelease(g);
    });
    r("_CGGradientRelease", +[](id g) { release(g); });
    // Context drawing: state, paths, fills, strokes and clipping all go through the rasterizer.
    r("_CGContextSaveGState", &ctx_save);
    r("_CGContextRestoreGState", &ctx_restore);
    r("_CGContextBeginPath", &ctx_begin_path);
    r("_CGContextClosePath", &ctx_close_path);
    r("_CGContextFillPath", +[](id c) { ctx_fill_path(c, 0); });
    r("_CGContextEOFillPath", +[](id c) { ctx_fill_path(c, 1); });
    r("_CGContextStrokePath", &ctx_stroke_path);
    r("_CGContextClip", +[](id c) { ctx_clip(c, 0); });
    r("_CGContextEOClip", +[](id c) { ctx_clip(c, 1); });
    r("_CGContextFlush", &cg_noop);
    r("_CGContextSynchronize", &cg_noop);
    r("_CGContextSetFillColorWithColor", &ctx_set_fill_color);
    r("_CGContextSetStrokeColorWithColor", &ctx_set_stroke_color);
    r("_CGContextSetRGBFillColor", &cg_set_rgb_fill);
    r("_CGContextSetRGBStrokeColor", &ctx_set_rgb_stroke);
    r("_CGContextSetGrayFillColor", &cg_set_gray_fill);
    r("_CGContextSetGrayStrokeColor", &ctx_set_gray_stroke);
    r("_CGContextSetLineWidth", &ctx_set_line_width);
    r("_CGContextSetLineCap", &ctx_set_cap);
    r("_CGContextSetLineJoin", &ctx_set_join);
    r("_CGContextSetAlpha", &ctx_set_alpha);
    r("_CGContextMoveToPoint", &ctx_move_to);
    r("_CGContextAddLineToPoint", &ctx_line_to);
    r("_CGContextAddRect", &ctx_add_rect);
    r("_CGContextAddRects", &ctx_add_rects);
    r("_CGContextAddEllipseInRect", &ctx_add_ellipse);
    r("_CGContextFillRect", &ctx_fill_rect);
    r("_CGContextStrokeRect", &ctx_stroke_rect);
    r("_CGContextStrokeRectWithWidth", &ctx_stroke_rect_width);
    r("_CGContextFillEllipseInRect", &ctx_fill_ellipse);
    r("_CGContextStrokeEllipseInRect", &ctx_stroke_ellipse);
    r("_CGContextClipToRect", &ctx_clip_to_rect);
    r("_CGContextTranslateCTM", &ctx_translate);
    r("_CGContextScaleCTM", &ctx_scale);
    r("_CGContextRotateCTM", &ctx_rotate);
    r("_CGContextConcatCTM", &ctx_concat);
    r("_CGContextAddPath", &ctx_add_path);
    r("_CGContextAddArc", &ctx_add_arc);
    r("_CGContextAddArcToPoint", &ctx_add_arc_to_point);
    r("_CGContextAddCurveToPoint", &ctx_add_curve);
    r("_CGContextAddQuadCurveToPoint", &ctx_add_quad);
    r("_CGContextDrawLinearGradient", &ctx_draw_linear);
    r("_CGContextDrawRadialGradient", &ctx_draw_radial);
    r("_CGContextDrawImage", &ctx_draw_image_now);
    r("_CGContextShowTextAtPoint", &ctx_show_text);
    r("_CGContextSetFontSize", +[](id c, double s) { if (ContextExt* e = cxe(c)) e->font_size = s; });
    r("_CGContextDrawPath", +[](id c, int mode) { if (mode == 0) { ctx_fill_path(c, 0); } else if (mode == 1) { ctx_stroke_path(c); } else { ctx_fill_path(c, 0); ctx_stroke_path(c); } });
    for (const char* n : {"_CGContextSetFillColor", "_CGContextSetStrokeColor", "_CGContextSetBlendMode", "_CGContextSetShadow",
                          "_CGContextSetShadowWithColor", "_CGContextSetTextMatrix", "_CGContextSetInterpolationQuality",
                          "_CGContextSetShouldAntialias", "_CGContextSetShouldSmoothFonts", "_CGContextSetFont", "_CGContextSetLineDash",
                          "_CGContextDrawTiledImage", "_CGContextBeginTransparencyLayer", "_CGContextEndTransparencyLayer",
                          "_CGContextAddLines", "_CGContextSetStrokeColorSpace", "_CGContextSetFillColorSpace", "_CGContextStrokeLineSegments"})
        r(n, reinterpret_cast<void (*)()>(&cg_context_noop));
    r("_CGContextGetCTM", &ctx_get_ctm);
    r("_CGContextClearRect", &cg_clear_rect);
    r("_CGContextSetFillColorWithColor", &cg_set_fill_color);
    r("_CGContextSetRGBFillColor", &cg_set_rgb_fill);
    r("_CGContextSetGrayFillColor", &cg_set_gray_fill);
    r("_CGContextSetTextPosition", &cg_set_text_position);
    r("_CGContextGetTextPosition", &cg_get_text_position);
    r("_CGContextRelease", +[](id ctx) { release(ctx); });
    r("_CTFontCreateUIFontForLanguage", &ct_font_create_ui);
    r("_CTFontManagerRegisterFontsForURL", &ct_font_manager_register);
    r("_CTFontCreateWithName", &ct_font_create_with_name);
    r("_CTFontGetSize", &ct_font_get_size);
    r("_CTLineCreateWithAttributedString", &ct_line_create);
    r("_CTLineGetTypographicBounds", &ct_line_typographic_bounds);
    r("_CTLineDraw", &ct_line_draw);
    // CGPath is a real object carrying path geometry, so CGContextAddPath and CAShapeLayer both see it.
    r("_CGPathCreateMutable", +[]() -> id { return autorelease(alloc(C_CGPath)); });
    r("_CGPathCreateWithRect", +[](CGRect rc, const void*) -> id { id p = alloc(C_CGPath); path_rect(p, rc); return autorelease(p); });
    r("_CGPathCreateWithEllipseInRect", +[](CGRect rc, const void*) -> id { id p = alloc(C_CGPath); path_ellipse(p, rc); return autorelease(p); });
    r("_CGPathCreateWithRoundedRect", +[](CGRect rc, double w, double h, const void*) -> id { id p = alloc(C_CGPath); path_round_rect(p, rc, std::max(w, h)); return autorelease(p); });
    r("_CGPathCreateCopy", +[](id src) -> id { id p = alloc(C_CGPath); path_append(p, src); return autorelease(p); });
    r("_CGPathRelease", +[](id p) { release(p); });
    r("_CGPathRetain", &cg_retain_id);
    r("_CGPathMoveToPoint", +[](id p, const void*, double x, double y) { path_move(p, {x, y}); });
    r("_CGPathAddLineToPoint", +[](id p, const void*, double x, double y) { path_line(p, {x, y}); });
    r("_CGPathAddRect", +[](id p, const void*, CGRect rc) { path_rect(p, rc); });
    r("_CGPathAddRects", +[](id p, const void*, const CGRect* rs, size_t n) { if (rs) for (size_t i = 0; i < n; ++i) path_rect(p, rs[i]); });
    r("_CGPathAddEllipseInRect", +[](id p, const void*, CGRect rc) { path_ellipse(p, rc); });
    r("_CGPathAddRoundedRect", +[](id p, const void*, CGRect rc, double w, double h) { path_round_rect(p, rc, std::max(w, h)); });
    r("_CGPathCloseSubpath", +[](id p) { path_close(p); });
    r("_CGPathAddArc", +[](id p, const void*, double x, double y, double rad, double a0, double a1, bool cw) { path_arc(p, x, y, rad, a0, a1, cw); });
    r("_CGPathAddArcToPoint", +[](id p, const void*, double x1, double y1, double x2, double y2, double) { path_line(p, {x1, y1}); path_line(p, {x2, y2}); });
    r("_CGPathAddCurveToPoint", +[](id p, const void*, double c1x, double c1y, double c2x, double c2y, double x, double y) { path_curve(p, {c1x, c1y}, {c2x, c2y}, {x, y}); });
    r("_CGPathAddQuadCurveToPoint", +[](id p, const void*, double cx, double cy, double x, double y) { path_quad(p, {cx, cy}, {x, y}); });
    r("_CGPathAddPath", +[](id p, const void*, id src) { path_append(p, src); });
    r("_CGPathIsEmpty", &path_empty);
    // CGRectDivide: cut `amount` off the given edge (MinX, MinY, MaxX, MaxY) into slice; the rest is remainder
    r("_CGRectDivide", +[](CGRect rect, CGRect* slice, CGRect* rem, double amount, uint32_t edge) {
        if (rect.size.width < 0) { rect.origin.x += rect.size.width; rect.size.width = -rect.size.width; }
        if (rect.size.height < 0) { rect.origin.y += rect.size.height; rect.size.height = -rect.size.height; }
        bool horizontal = edge == 0 || edge == 2;
        double dim = horizontal ? rect.size.width : rect.size.height;
        amount = std::max(0.0, std::min(amount, dim));
        CGRect a = rect, b = rect;
        if (horizontal) {
            a.size.width = amount;
            b.size.width = dim - amount;
            if (edge == 0) b.origin.x += amount; else a.origin.x += dim - amount;
        } else {
            a.size.height = amount;
            b.size.height = dim - amount;
            if (edge == 1) b.origin.y += amount; else a.origin.y += dim - amount;
        }
        if (slice) *slice = a;
        if (rem) *rem = b;
    });
    // UIGraphics
    static id ctx_stack_key = nullptr;
    (void)ctx_stack_key;
    r("_UIGraphicsBeginImageContext", +[](CGSize s) { uigraphics_begin(s, 2); });
    r("_UIGraphicsBeginImageContextWithOptions", +[](CGSize s, bool, double sc) { uigraphics_begin(s, sc); });
    r("_UIGraphicsEndImageContext", +[]() { uigraphics_pop(); });
    r("_UIGraphicsGetCurrentContext", +[]() -> id { return uigraphics_current(); });
    r("_UIGraphicsGetImageFromCurrentImageContext", +[]() -> id { return uigraphics_image(); });
    r("_UIGraphicsPushContext", +[](id c) { uigraphics_push(c); });
    r("_UIGraphicsPopContext", +[]() { uigraphics_pop(); });
    r("_UIImagePNGRepresentation", +[](id) -> id { return nullptr; });
    r("_UIImageJPEGRepresentation", +[](id, double) -> id { return nullptr; });
    r("_UIRectFill", &ui_rect_fill);
    r("_UIRectFrame", &ui_rect_frame);
    r("_UIRectClip", &ui_rect_clip);
    // CGColorSpace/geometry global constants
    static CGRect zero_rect{{0, 0}, {0, 0}};
    static CGRect null_rect{{INFINITY, INFINITY}, {0, 0}};
    static CGRect infinite_rect{{-1e38, -1e38}, {2e38, 2e38}};
    static CGPoint zero_point{0, 0};
    static CGSize zero_size{0, 0};
    static CGAffineTransform ident{1, 0, 0, 1, 0, 0};
    m["_CGRectZero"] = &zero_rect;
    m["_CGRectNull"] = &null_rect;
    m["_CGRectInfinite"] = &infinite_rect;
    m["_CGPointZero"] = &zero_point;
    m["_CGSizeZero"] = &zero_size;
    m["_CGAffineTransformIdentity"] = &ident;
    for (const char* n : {"kCGColorSpaceSRGB", "kCGColorSpaceGenericRGB", "kCGColorSpaceGenericGray", "kCGColorSpaceGenericRGBLinear"})
        m[std::string("_") + n] = cg_const(n);
}

}  // namespace app
