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
        p += 8;
        if (p + ln > end) break;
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
        // Xcode 16 catalogs (compression type 11) put a small "dmp2" descriptor in front of the LZFSE stream and count it
        // inside comp_len. The block itself still starts with an LZFSE magic, so find it rather than assuming a fixed
        // descriptor length (the launch art here uses 32 bytes: a 16-byte sub-header plus a 16-byte dmp2 record).
        size_t skip = 0, stream_len = comp_len;
        for (; skip + 4 <= comp_len && skip < 64; ++skip) {
            const uint8_t* p = payload + off + skip;
            if (!memcmp(p, "bvx2", 4) || !memcmp(p, "bvx-", 4) || !memcmp(p, "bvxn", 4) || !memcmp(p, "bvx$", 4)) break;
        }
        if (skip + 4 <= comp_len && skip < 64) { stream_len = comp_len - skip; off += skip; }
        std::vector<uint8_t> dst((size_t)chunk_h * w * bpp + 4096);
        size_t decoded = lzfse_decode_buffer(dst.data(), dst.size(), payload + off, stream_len, scratch.data());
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

// -------------------------------------------------------------- registry --
struct Entry {
    Csi csi;
    // decoded cache
    CarImage* img = nullptr;
};

struct Registry {
    std::mutex mu;
    std::vector<Entry> entries;                       // in load order
    std::unordered_map<std::string, std::vector<size_t>> by_name;  // base name -> entry indexes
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
    car_log("[CAR] %s: %d renditions (total %zu)", car_path, added, g_reg.entries.size());
    g_reg.file_data.push_back(data);
    return added;
}

// Decode one rendition's KCBC payload (thread-safe-ish: cache guarded by mu).
static const CarImage* decode_entry(Entry& ent) {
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
    if (csi.payload_len < 20 || memcmp(csi.payload + 16, "KCBC", 4) != 0) return skip("no KCBC chunk stream");
    car_log("[CAR] decoding %s %dx%d fmt=%08x pay=%u", csi.name.c_str(), csi.w, csi.h, csi.pixfmt, csi.payload_len);

    std::vector<uint8_t> rows;
    if (!decode_kcbc(csi.payload, csi.payload_len, csi.w, csi.h, bpp, &rows)) {
        car_log("[CAR] decode failed for %s", csi.name.c_str());
        return nullptr;
    }
    CarImage* img = (CarImage*)malloc(sizeof(CarImage));
    img->pixels = (uint8_t*)malloc(rows.size());
    memcpy(img->pixels, rows.data(), rows.size());
    img->w = (int)csi.w;
    img->h = (int)csi.h;
    img->scale = (int)csi.scale;
    img->bpp = (int)bpp;
    img->pixfmt = csi.pixfmt;
    ent.img = img;
    car_log("[CAR] decoded %s %dx%d@%d fmt=%c%c%c%c", csi.name.c_str(), img->w, img->h, img->scale,
            (char)(csi.pixfmt & 0xff), (char)((csi.pixfmt >> 8) & 0xff), (char)((csi.pixfmt >> 16) & 0xff),
            (char)((csi.pixfmt >> 24) & 0xff));
    return img;
}

const CarImage* image_named(const char* name, int scale_hint) {
    if (!name) return nullptr;
    std::string base = Registry::base_name(name);
    std::vector<size_t> idxs;
    {
        std::lock_guard<std::mutex> l(g_reg.mu);
        auto it = g_reg.by_name.find(base);
        if (it != g_reg.by_name.end()) {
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
