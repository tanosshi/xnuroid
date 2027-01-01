// Asset catalog (.car / BOMStore) rendition decoder — Agent 2 (Goal 2).
//
// Assets.car is Apple's compiled asset catalog: a BOMStore container holding
// B+ trees; the RENDITIONS tree maps rendition keys to CSI blocks (ISTC/CTSI
// records) that carry TLVs plus an encoded payload. Bitmap renditions use the
// KCBC chunk format (compression type 4) with an LZFSE payload per chunk.
// All offsets below were derived by reverse engineering and validated against
// this app's Assets.car (see build/car_proto/ and the plan doc).
#include "app_car.hpp"

#include <cctype>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "third_party/lzfse/lzfse.h"

namespace app_car {

static bool car_trace() {
    static int t = -1;
    if (t < 0) t = getenv("LOADER_CAR_TRACE") ? 1 : 0;
    return t == 1;
}

static void car_log(const char* fmt, ...) {
    if (!car_trace()) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

// ---------------------------------------------------------------- BOMStore --
// Big-endian header/offsets; the rendition B+ tree entries are big-endian too.
struct BOM {
    const uint8_t* d = nullptr;   // borrowed: the registry owns the file buffer
    size_t dsize = 0;
    struct Block { uint32_t off, len; };
    std::vector<Block> blocks;
    std::unordered_map<std::string, uint32_t> var_ids;

    bool parse(const uint8_t* data, size_t size) {
        if (size < 40 || memcmp(data, "BOMStore", 8) != 0) return false;
        d = data;
        dsize = size;
        uint32_t index_off = be32(16), vars_off = be32(24);
        uint32_t n = be32(index_off);
        if (index_off + 4 + 8ull * n > size) return false;
        blocks.resize(n);
        for (uint32_t i = 0; i < n; i++) {
            blocks[i].off = be32(index_off + 4 + 8 * i);
            blocks[i].len = be32(index_off + 4 + 8 * i + 4);
        }
        return true;
    }
    uint32_t be32(size_t off) const {
        return (uint32_t)d[off] << 24 | (uint32_t)d[off + 1] << 16 | (uint32_t)d[off + 2] << 8 | d[off + 3];
    }
    uint16_t be16(size_t off) const { return (uint16_t)((d[off] << 8) | d[off + 1]); }
    const uint8_t* block(uint32_t id, uint32_t* len) const {
        if (id >= blocks.size()) return nullptr;
        *len = blocks[id].len;
        return d + blocks[id].off;
    }
};

// Rebuild vars properly (name -> block id).
static bool bom_parse_vars(BOM& bom, size_t vars_off) {
    uint32_t vn = bom.be32(vars_off);
    size_t p = vars_off + 4;
    for (uint32_t i = 0; i < vn; i++) {
        if (p + 5 > bom.dsize) return false;
        p += 4;                      // block id (unused here)
        uint8_t ln = bom.d[p++];
        if (p + ln > bom.dsize) return false;
        bom.var_ids[std::string((const char*)&bom.d[p], ln)] = 0;
        p += ln;
    }
    // second pass: we stored nothing; redo with ids
    p = vars_off + 4;
    for (uint32_t i = 0; i < vn; i++) {
        uint32_t id = bom.be32(p);
        p += 4;
        uint8_t ln = bom.d[p++];
        bom.var_ids[std::string((const char*)&bom.d[p], ln)] = id;
        p += ln;
    }
    return true;
}

// ------------------------------------------------------------ CSI parsing --
// CSI record (little-endian): 'ISTC'/'CTSI', version, flags, w, h, scale,
// pixfmt, cspace, mtime; name at 40..168; total TLV length at 168, bitmap key
// count at 172, bitmap key offsets at 180..; TLVs follow; encoded payload is
// everything after the TLVs.
struct Csi {
    uint32_t w, h, scale, pixfmt;
    std::string name;
    const uint8_t* payload = nullptr;
    uint32_t payload_len = 0;
    const uint8_t* link = nullptr;   // a packed image: where it lies in which atlas
    uint32_t link_len = 0;
};

static inline uint32_t le32(const uint8_t* p) {
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool parse_csi(const uint8_t* blk, uint32_t len, Csi* out) {
    if (len < 184 || (memcmp(blk, "ISTC", 4) != 0 && memcmp(blk, "CTSI", 4) != 0)) return false;
    out->w = le32(blk + 12);
    out->h = le32(blk + 16);
    out->scale = le32(blk + 20);
    out->pixfmt = le32(blk + 24);
    const char* nm = (const char*)blk + 40;
    size_t nl = strnlen(nm, 128);
    out->name.assign(nm, nl);
    uint32_t total_tlv = le32(blk + 168);
    uint32_t nbitmap = le32(blk + 172);
    size_t tlv_start = 180 + 4ull * nbitmap;
    if (tlv_start + total_tlv > len) {
        // TLV walk clamps at the block end; payload starts after all TLVs.
        total_tlv = (uint32_t)(len - tlv_start);
    }
    size_t p = tlv_start, end = tlv_start + total_tlv;
    while (p + 8 <= end) {
        uint32_t ln = le32(blk + p + 4);
        const bool link = le32(blk + p) == 1010;
        p += 8;
        if (p + ln > end) break;
        if (link && ln >= 30 && memcmp(blk + p, "KLNI", 4) == 0) { out->link = blk + p; out->link_len = ln; }
        p += ln;   // TLVs in real catalogs are 4-aligned naturally; no extra pad (mirrors validated parser)
    }
    if (p > len) p = len;
    out->payload = blk + p;
    out->payload_len = len - p;
    return true;
}

// ------------------------------------------------------------ KCBC decode --
// KCBC chunk header (20 bytes): 'KCBC', u32, u32, chunkHeight@12, compLen@16,
// then compLen bytes of an LZFSE stream. Chunks stack vertically.
static bool decode_kcbc(const uint8_t* payload, uint32_t plen, uint32_t w, uint32_t h,
                        uint32_t bpp, std::vector<uint8_t>* out_rows) {
    size_t off = 16;   // first chunk header begins at payload+16
    out_rows->clear();
    out_rows->reserve((size_t)w * bpp * h);
    size_t scratch_size = lzfse_decode_scratch_size();
    std::vector<uint8_t> scratch(scratch_size);
    uint32_t rows_done = 0;
    while (rows_done < h) {
        if (off + 20 > plen) return false;
        if (memcmp(payload + off, "KCBC", 4) != 0) return false;
        uint32_t chunk_h = le32(payload + off + 12);
        uint32_t comp_len = le32(payload + off + 16);
        const size_t next_off = off + 20 + comp_len;
        off += 20;
        if (chunk_h == 0 || next_off > plen) return false;
        std::vector<uint8_t> dst((size_t)chunk_h * w * bpp + 4096);
        size_t decoded = lzfse_decode_buffer(dst.data(), dst.size(), payload + off, comp_len, scratch.data());
        off = next_off;
        if (decoded == 0 || decoded < (size_t)chunk_h * w * bpp) return false;
        size_t rowbytes = decoded / chunk_h;
        for (uint32_t r = 0; r < chunk_h; r++) {
            const uint8_t* src = dst.data() + (size_t)r * rowbytes;
            out_rows->insert(out_rows->end(), src, src + (size_t)w * bpp);
        }
        rows_done += chunk_h;
    }
    return rows_done == h;
}

// ------------------------------------------------------- deepmap2 decode --
// 'dmp2', mode, 1, 10, pixel format (2 gray+alpha, 4 BGRA, 20 ten-bit BGR+alpha), u16 width, u16 rows per block. Mode 4 adds a
// palette (u16 count, u16 entry size, entries). Then blocks: u32 length and an LZFSE stream of
//   mode 3: plain pixels; mode 4: one palette index per pixel;
//   mode 2: alpha, one predictor per row, then 16-bit residuals (the high bytes, then the low bytes) with the sign in bit 0.
//           Colour is YCoCg-R, interleaved. Predictors: 0 none, 1 left or up (luma decides for all channels), 2 left, 3 up,
//           4 their average rounded up. In the first column 1, 3 and 4 all mean up.
static bool dmp2_block(const uint8_t* s, size_t n, size_t w, size_t h, int mode, int format, uint8_t* out) {
    const size_t px = w * h, k = format == 2 ? 1 : 3, bpp = format == 2 ? 2 : 4;
    if (mode == 3) { if (n < px * bpp || format == 20) return false; memcpy(out, s, px * bpp); return true; }
    if (mode != 2 || n < px + h + 2 * k * px) return false;
    const uint8_t *alpha = s, *filter = s + px, *hi = filter + h, *lo = hi + k * px;
    std::vector<int> rows(2 * k * (w + 1), 0);             // column 0 is a zero border
    for (size_t y = 0; y < h; ++y) {
        int *cur = rows.data() + (y & 1) * k * (w + 1), *up = rows.data() + (~y & 1) * k * (w + 1);
        if (y == 0) std::fill(up, up + k * (w + 1), 0);
        const int f = filter[y];
        for (size_t x = 0; x < w; ++x) {
            int *c = cur + (x + 1) * k, *l = c - k, *u = up + (x + 1) * k, *ul = u - k;
            const bool left = x && f == 1 && std::abs(u[0] - ul[0]) <= std::abs(l[0] - ul[0]);
            for (size_t i = 0; i < k; ++i, ++hi, ++lo) {
                const int v = *hi << 8 | *lo, r = v & 1 ? -(v >> 1) : v >> 1;
                const int p = f == 0 ? 0 : f == 2 ? (x ? l[i] : 0) : f == 3 || !x ? u[i] : f == 4 ? (l[i] + u[i] + 1) >> 1 : left ? l[i] : u[i];
                c[i] = r + p;
            }
            auto byte = [&](int v) { if (format == 20) v >>= 2; return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
            if (k == 1) { *out++ = byte(c[0]); *out++ = *alpha++; continue; }
            const int t = c[0] - (c[2] >> 1), g = c[2] + t, b = t - (c[1] >> 1);
            *out++ = byte(b); *out++ = byte(g); *out++ = byte(b + c[1]); *out++ = *alpha++;
        }
        std::fill(cur, cur + k, 0);
    }
    return true;
}

static bool decode_dmp2(const uint8_t* p, size_t len, uint32_t w, uint32_t h, std::vector<uint8_t>* out) {
    if (len < 16) return false;
    const int mode = p[4], format = p[7];
    const uint32_t block = p[10] | p[11] << 8;
    if ((uint32_t)(p[8] | p[9] << 8) != w || !block || (format != 2 && format != 4 && format != 20)) return false;
    const size_t bpp = format == 2 ? 2 : 4;
    size_t at = 12;
    const uint8_t* palette = nullptr;
    size_t colors = 0;
    if (mode == 4) {
        colors = p[12] | p[13] << 8;
        if ((size_t)(p[14] | p[15] << 8) != bpp || len < 16 + colors * bpp) return false;
        palette = p + 16;
        at = 16 + colors * bpp;
    }
    const size_t start = out->size();
    out->resize(start + (size_t)w * h * bpp);
    uint8_t* dst = out->data() + start;
    std::vector<uint8_t> raw((size_t)w * block * 7 + block + 64), scratch(lzfse_decode_scratch_size());
    for (uint32_t y = 0; y < h; y += block) {
        if (at + 4 > len) return false;
        const uint32_t n = le32(p + at), rows = std::min(block, h - y);
        at += 4;
        if (n > len - at) return false;
        const size_t got = lzfse_decode_buffer(raw.data(), raw.size(), p + at, n, scratch.data());
        at += n;
        if (mode == 4) {
            if (got < (size_t)w * rows) return false;
            for (size_t i = 0; i < (size_t)w * rows; ++i) { if (raw[i] >= colors) return false; memcpy(dst + i * bpp, palette + raw[i] * bpp, bpp); }
        } else if (!dmp2_block(raw.data(), got, w, rows, mode, format, dst)) return false;
        dst += (size_t)w * rows * bpp;
    }
    return true;
}

// Compression type 11: one deepmap2 image, or KCBC chunks that each hold one.
static bool decode_deepmap(const Csi& csi, std::vector<uint8_t>* out) {
    const uint8_t* p = csi.payload + 16;
    size_t len = csi.payload_len - 16;
    if (len > 32 && memcmp(p + 16, "dmp2", 4) == 0) return decode_dmp2(p + 16, len - 16, csi.w, csi.h, out);
    for (uint32_t rows = 0; rows < csi.h;) {
        if (len < 20 || memcmp(p, "KCBC", 4) != 0) return false;
        const uint32_t h = le32(p + 12), n = le32(p + 16);
        if (!h || h > csi.h - rows || n > len - 20 || n < 32 || memcmp(p + 36, "dmp2", 4) != 0) return false;
        if (!decode_dmp2(p + 36, n - 16, csi.w, h, out)) return false;
        rows += h;
        p += 20 + n;
        len -= 20 + n;
    }
    return true;
}

// -------------------------------------------------------------- registry --
struct Entry {
    Csi csi;
    std::map<uint16_t, uint16_t> key;                 // rendition attributes: 1 element, 2 part, 8 dimension, 12 scale, 17 identifier, ...
    int file = 0;
    // decoded cache
    CarImage* img = nullptr;
};

struct Registry {
    std::mutex mu;
    std::vector<Entry> entries;                       // in load order
    std::unordered_map<std::string, std::vector<size_t>> by_name;  // base name -> entry indexes
    std::unordered_map<std::string, std::vector<size_t>> by_facet; // the name the app asks for -> entry indexes
    std::unordered_map<std::string, std::vector<size_t>> by_norm;  // base name with case/separators folded -> entry indexes
    // CSI payload pointers point into these buffers; they must outlive lookups.
    std::vector<std::vector<uint8_t>*> file_data;

    // Base name: strip @2x/@3x and extensions so "button-5@2x.png" == "button-5".
    static std::string base_name(const std::string& n) {
        std::string s = n;
        size_t dot = s.find_last_of('.');
        if (dot != std::string::npos && dot > 0) s = s.substr(0, dot);
        size_t at = s.find_last_of('@');
        if (at != std::string::npos && at > 0) s = s.substr(0, at);
        return s;
    }

    // Fallback key for imageNamed: the catalog, the compiled storyboard and the Swift call site do not always agree on
    // separators or case ("Andy-Launch" vs "andy launch"), so an exact miss is retried on letters and digits alone.
    static std::string norm_name(const std::string& n) {
        std::string s;
        for (char c : n) if (std::isalnum((unsigned char)c)) s += (char)std::tolower((unsigned char)c);
        return s;
    }
};

static Registry g_reg;

static uint32_t bpp_for(uint32_t pixfmt) {
    char f[5] = {0};
    memcpy(f, &pixfmt, 4);
    // FourCCs seen in this app: "BGRA" (icons), "ABGR" (SimpleCore bitmaps),
    // " 8AG" (grayscale+alpha), "WBGR"/"5BGR" (RGBW/RGB565).
    if (!strcmp(f, "BGRA") || !strcmp(f, "ABGR")) return 4;
    if (!strcmp(f, " 8AG") || !strcmp(f, "WBGR") || !strcmp(f, "5BGR")) return 2;
    return 0;
}

// Every (key block, value block) of a BOM tree.
template <class F> static void each_leaf(BOM& bom, const char* name, F fn) {
    auto it = bom.var_ids.find(name);
    uint32_t n = 0;
    const uint8_t* tree = it == bom.var_ids.end() ? nullptr : bom.block(it->second, &n);
    if (!tree || n < 12 || memcmp(tree, "tree", 4) != 0) return;
    auto be = [](const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; };
    std::vector<uint32_t> stack{be(tree + 8)};
    while (!stack.empty()) {
        const uint8_t* b = bom.block(stack.back(), &n);
        stack.pop_back();
        if (!b || n < 12) continue;
        const bool leaf = b[0] || b[1];
        const uint32_t count = b[2] << 8 | b[3];
        for (uint32_t i = 0; i < count && 12 + 8ull * i + 8 <= n; ++i) {
            const uint8_t* e = b + 12 + 8 * i;
            if (!leaf) { stack.push_back(be(e)); continue; }
            uint32_t vn = 0, kn = 0;
            const uint8_t *v = bom.block(be(e), &vn), *k = bom.block(be(e + 4), &kn);
            if (v && k) fn(k, kn, v, vn);
        }
    }
}

int load(const char* car_path) {
    if (!car_path) return -1;
    FILE* f = fopen(car_path, "rb");
    if (!f) {
        car_log("[CAR] cannot open %s", car_path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    // The registry's CSI payload pointers point into this buffer, so it is
    // owned by the registry (freed in shutdown()). BOM borrows from it.
    std::vector<uint8_t>* data = new std::vector<uint8_t>((size_t)size);
    bool bad = fread(data->data(), 1, (size_t)size, f) != (size_t)size;
    fclose(f);
    if (bad) {
        delete data;
        return -1;
    }

    BOM bom;
    if (!bom.parse(data->data(), data->size()) || !bom_parse_vars(bom, (size_t)bom.be32(24))) {
        car_log("[CAR] %s is not a BOMStore", car_path);
        delete data;
        return -1;
    }
    uint32_t tree_var = bom.var_ids.count("RENDITIONS") ? bom.var_ids["RENDITIONS"] : 0;
    if (!tree_var) {
        car_log("[CAR] %s has no RENDITIONS tree", car_path);
        return -1;
    }
    uint32_t tlen;
    const uint8_t* tree = bom.block(tree_var, &tlen);
    if (!tree || tlen < 12 || memcmp(tree, "tree", 4) != 0) return -1;
    // Node headers, root id, entries and child pointers are all big-endian.
    uint32_t root = ((uint32_t)tree[8] << 24) | (tree[9] << 16) | (tree[10] << 8) | tree[11];

    std::vector<uint16_t> format;                      // which attribute each half-word of a rendition key holds
    if (bom.var_ids.count("KEYFORMAT")) {
        uint32_t n = 0;
        const uint8_t* k = bom.block(bom.var_ids["KEYFORMAT"], &n);
        for (uint32_t i = 0; k && n >= 12 && i < le32(k + 8) && 16 + 4 * i <= n; ++i) format.push_back((uint16_t)le32(k + 12 + 4 * i));
    }
    const size_t first = g_reg.entries.size();
    std::vector<uint32_t> stack{root};
    int added = 0;
    while (!stack.empty()) {
        uint32_t bid = stack.back();
        stack.pop_back();
        uint32_t blen;
        const uint8_t* b = bom.block(bid, &blen);
        // The var points to a 29-byte 'tree' header carrying the root id; the
        // node blocks themselves have no magic (first bytes are the BE header).
        if (!b || blen < 12) continue;
        uint16_t leaf = (uint16_t)((b[0] << 8) | b[1]);
        uint16_t count = (uint16_t)((b[2] << 8) | b[3]);
        if (leaf) {
            for (uint32_t i = 0; i < count && 12 + 8ull * i + 8 <= blen; i++) {
                // Leaf entries are big-endian: [csi_block, descriptor_block].
                const uint8_t* e = b + 12 + 8 * i;
                uint32_t csi_id = (uint32_t)e[0] << 24 | e[1] << 16 | e[2] << 8 | e[3];
                uint32_t clen;
                const uint8_t* csi_blk = bom.block(csi_id, &clen);
                Csi csi;
                if (!csi_blk || !parse_csi(csi_blk, clen, &csi)) continue;
                Entry ent;
                ent.csi = csi;
                ent.file = (int)g_reg.file_data.size();
                uint32_t kn = 0;
                if (const uint8_t* k = bom.block((uint32_t)e[4] << 24 | e[5] << 16 | e[6] << 8 | e[7], &kn))
                    for (size_t a = 0; a < format.size() && a * 2 + 2 <= kn; ++a)
                        if (const uint16_t v = (uint16_t)(k[a * 2] | k[a * 2 + 1] << 8)) ent.key[format[a]] = v;
                size_t idx = g_reg.entries.size();
                g_reg.entries.push_back(ent);
                std::string base = Registry::base_name(csi.name);
                g_reg.by_name[base].push_back(idx);
                g_reg.by_norm[Registry::norm_name(base)].push_back(idx);
                if (car_trace() && g_reg.by_name.size() < 4000) {
                    std::string low = base;
                    for (char& c : low) c = (char)std::tolower((unsigned char)c);
                    if (low.find("launch") != std::string::npos)
                        car_log("[CAR] launch-ish name '%s'", base.c_str());
                }
                // Rendition names also carry an appearance/UUID suffix
                // ("<asset>_<appearance>_<uuid>.png"); index the asset prefix
                // so catalog keys like "chromaAppIcon1024x1024" resolve.
                size_t us = base.find('_');
                if (us != std::string::npos && us > 0)
                    g_reg.by_name[base.substr(0, us)].push_back(idx);
                added++;
            }
        } else {
            for (uint32_t i = 0; i <= count && 12 + 4ull * i + 4 <= blen; i++) {
                const uint8_t* cp = b + 12 + 4 * i;
                uint32_t child = ((uint32_t)cp[0] << 24) | (cp[1] << 16) | (cp[2] << 8) | cp[3];
                stack.push_back(child);
            }
        }
    }
    std::unordered_map<uint16_t, std::vector<size_t>> by_id;
    for (size_t i = first; i < g_reg.entries.size(); ++i) if (auto it = g_reg.entries[i].key.find(17); it != g_reg.entries[i].key.end()) by_id[it->second].push_back(i);
    each_leaf(bom, "FACETKEYS", [&](const uint8_t* k, uint32_t kn, const uint8_t* v, uint32_t vn) {
        for (uint32_t i = 0; vn >= 6 && i < (uint32_t)(v[4] | v[5] << 8) && 10 + 4 * i <= vn; ++i) {
            const uint8_t* a = v + 6 + 4 * i;
            if ((a[0] | a[1] << 8) != 17) continue;
            auto it = by_id.find((uint16_t)(a[2] | a[3] << 8));
            if (it == by_id.end()) continue;
            auto& to = g_reg.by_facet[std::string((const char*)k, strnlen((const char*)k, kn))];
            to.insert(to.end(), it->second.begin(), it->second.end());
        }
    });
    car_log("[CAR] %s: %d renditions (total %zu)", car_path, added, g_reg.entries.size());
    g_reg.file_data.push_back(data);
    return added;
}

// Decode one rendition's KCBC payload (thread-safe-ish: cache guarded by mu).
static CarImage* keep(Entry& ent, const std::vector<uint8_t>& rows, uint32_t bpp, uint32_t pixfmt) {
    CarImage* img = (CarImage*)malloc(sizeof(CarImage));
    img->pixels = (uint8_t*)malloc(rows.size());
    memcpy(img->pixels, rows.data(), rows.size());
    img->w = (int)ent.csi.w;
    img->h = (int)ent.csi.h;
    img->scale = (int)ent.csi.scale;
    img->bpp = (int)bpp;
    img->pixfmt = pixfmt;
    return ent.img = img;
}

static const CarImage* decode_entry(Entry& ent);

// A packed image is a rectangle of an atlas, which is a rendition of its own, named by its attributes. Rows count from the bottom.
static const CarImage* decode_link(Entry& ent) {
    const uint8_t* k = ent.csi.link;
    const uint32_t x = le32(k + 8), y = le32(k + 12), w = le32(k + 16), h = le32(k + 20), n = std::min<uint32_t>(k[26] | k[27] << 8, ent.csi.link_len - 30);
    std::map<uint16_t, uint16_t> key;
    for (uint32_t i = 0; i + 4 <= n; i += 4)
        if (const uint16_t v = (uint16_t)(k[32 + i] | k[33 + i] << 8)) key[(uint16_t)(k[30 + i] | k[31 + i] << 8)] = v;
    for (Entry& e : g_reg.entries) {
        if (e.csi.link || e.file != ent.file || e.key != key) continue;
        const CarImage* atlas = decode_entry(e);
        if (!atlas || w != ent.csi.w || h != ent.csi.h || x + w > (uint32_t)atlas->w || y + h > (uint32_t)atlas->h) return nullptr;
        std::vector<uint8_t> rows;
        for (uint32_t r = 0; r < h; ++r) {
            const uint8_t* s = atlas->pixels + ((size_t)(atlas->h - y - h + r) * atlas->w + x) * atlas->bpp;
            rows.insert(rows.end(), s, s + (size_t)w * atlas->bpp);
        }
        std::lock_guard<std::mutex> l(g_reg.mu);
        return ent.img ? ent.img : keep(ent, rows, (uint32_t)atlas->bpp, atlas->pixfmt);
    }
    return nullptr;
}

static const CarImage* decode_entry(Entry& ent) {
    if (ent.csi.link && !ent.img) return decode_link(ent);
    std::lock_guard<std::mutex> l(g_reg.mu);
    if (ent.img) return ent.img;
    const Csi& csi = ent.csi;
    // Why a rendition was not decodable: the launch art in this app is not compression type 4, so a bare "skipped" left
    // no way to tell a format gap from a parsing bug.
    auto skip = [&](const char* why) -> const CarImage* {
        if (car_trace()) {
            char head[9] = {0};
            for (int i = 0; i < 8; ++i) snprintf(head + i * 2, 3, "%02x", i < (int)csi.payload_len ? csi.payload[i] : 0);
            car_log("[CAR] skip '%s' %dx%d fmt=%c%c%c%c comp=%u len=%u head=%s: %s", csi.name.c_str(), csi.w, csi.h,
                    (char)(csi.pixfmt & 0xff), (char)((csi.pixfmt >> 8) & 0xff), (char)((csi.pixfmt >> 16) & 0xff),
                    (char)((csi.pixfmt >> 24) & 0xff), csi.payload_len >= 12 ? le32(csi.payload + 8) : 0u,
                    csi.payload_len, head, why);
        }
        return nullptr;
    };
    uint32_t bpp = bpp_for(csi.pixfmt);
    if (!bpp) return skip("pixel format not decodable here");
    if (csi.w == 0 || csi.h == 0 || csi.payload_len < 16) return skip("empty rendition");
    if ((memcmp(csi.payload, "MLEC", 4) != 0 && memcmp(csi.payload, "CELM", 4) != 0)) return skip("payload is not MLEC/CELM");
    if (csi.payload_len < 24) return skip("payload too short");
    const uint32_t comp_type = le32(csi.payload + 8);
    if (comp_type != 4 && comp_type != 11) return skip("unsupported compression type");
    std::vector<uint8_t> rows;
    uint32_t pixfmt = csi.pixfmt;
    if (comp_type == 11) {
        if (!decode_deepmap(csi, &rows)) return skip("deepmap2 stream not understood");
        if (rows.size() == (size_t)csi.w * csi.h * 4) { bpp = 4; memcpy(&pixfmt, "BGRA", 4); }   // ten-bit colour arrives as 8-bit
    } else {
        if (csi.payload_len < 20 || memcmp(csi.payload + 16, "KCBC", 4) != 0) return skip("no KCBC chunk stream");
        if (!decode_kcbc(csi.payload, csi.payload_len, csi.w, csi.h, bpp, &rows)) return skip("KCBC stream not understood");
    }
    const CarImage* img = keep(ent, rows, bpp, pixfmt);
    car_log("[CAR] decoded %s %dx%d@%d", csi.name.c_str(), img->w, img->h, img->scale);
    return img;
}

const CarImage* image_named(const char* name, int scale_hint) {
    if (!name) return nullptr;
    std::string base = Registry::base_name(name);
    std::vector<size_t> idxs;
    {
        std::lock_guard<std::mutex> l(g_reg.mu);
        auto it = g_reg.by_name.find(base);
        if (auto facet = g_reg.by_facet.find(name); facet != g_reg.by_facet.end()) {
            idxs = facet->second;
        } else if (it != g_reg.by_name.end()) {
            idxs = it->second;
        } else {
            auto norm = g_reg.by_norm.find(Registry::norm_name(base));
            if (norm != g_reg.by_norm.end()) idxs = norm->second;
        }
        if (idxs.empty()) return nullptr;
    }
    // Prefer the scale closest to (and >=) the hint, else the largest.
    const CarImage* best = nullptr;
    int best_score = -1;
    for (size_t i : idxs) {
        Entry& e = g_reg.entries[i];
        const CarImage* img = decode_entry(e);
        if (car_trace())
            car_log("[CAR] candidate '%s' %dx%d fmt=%c%c%c%c size=%u -> %s", e.csi.name.c_str(), e.csi.w, e.csi.h,
                    (char)(e.csi.pixfmt & 0xff), (char)((e.csi.pixfmt >> 8) & 0xff),
                    (char)((e.csi.pixfmt >> 16) & 0xff), (char)((e.csi.pixfmt >> 24) & 0xff), e.csi.payload_len,
                    img ? "ok" : "skipped");
        if (!img) continue;
        int score;
        if (scale_hint > 0)
            score = img->scale >= scale_hint ? 100000 - abs(img->scale - scale_hint) : img->scale;
        else
            score = img->scale;
        if (score > best_score) {
            best_score = score;
            best = img;
        }
    }
    return best;
}

const uint8_t* data_named(const char* name, uint32_t* length) {
    std::lock_guard<std::mutex> l(g_reg.mu);
    auto find = [&](const std::unordered_map<std::string, std::vector<size_t>>& in, const std::string& key) -> const uint8_t* {
        auto it = in.find(key);
        if (it == in.end()) return nullptr;
        for (size_t i : it->second) {
            const Csi& c = g_reg.entries[i].csi;          // 'RAWD', a zero, the length, then the file as it was
            if (c.payload_len < 12 || memcmp(c.payload, "DWAR", 4) != 0) continue;
            *length = std::min(le32(c.payload + 8), c.payload_len - 12);
            return c.payload + 12;
        }
        return nullptr;
    };
    if (const uint8_t* p = find(g_reg.by_facet, name)) return p;
    return find(g_reg.by_name, Registry::base_name(name));
}

void shutdown() {
    std::lock_guard<std::mutex> l(g_reg.mu);
    for (Entry& e : g_reg.entries) {
        if (e.img) {
            free(e.img->pixels);
            free(e.img);
            e.img = nullptr;
        }
    }
    g_reg.entries.clear();
    g_reg.by_name.clear();
    g_reg.by_facet.clear();
    for (std::vector<uint8_t>* d : g_reg.file_data) delete d;
    g_reg.file_data.clear();
}

int load_bundle_dir(const char* dir) {
    if (!dir) return -1;
    int total = 0;
    std::string main_car = std::string(dir) + "/Assets.car";
    int r = load(main_car.c_str());
    if (r > 0) total += r;
    DIR* d = opendir(dir);
    if (!d) return total ? total : -1;
    struct dirent* de;
    while ((de = readdir(d))) {
        size_t nl = strlen(de->d_name);
        if (nl <= 7 || strcmp(de->d_name + nl - 7, ".bundle") != 0) continue;
        std::string car = std::string(dir) + "/" + de->d_name + "/Assets.car";
        int r2 = load(car.c_str());
        if (r2 > 0) total += r2;
    }
    closedir(d);
    return total;
}

} // namespace app_car
