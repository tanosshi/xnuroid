#include "ttf.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace ttf {
namespace {

uint32_t rd32(const uint8_t* p) { return static_cast<uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t rd16(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
int16_t rds16(const uint8_t* p) { return static_cast<int16_t>(rd16(p)); }

const uint8_t* find_table(const Font& f, const char* tag, uint32_t* len) {
    if (f.data.size() < 12) return nullptr;
    const uint8_t* d = f.data.data();
    const uint16_t num_tables = rd16(d + 4);
    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t* rec = d + 12 + i * 16;
        if (std::memcmp(rec, tag, 4) != 0) continue;
        const uint32_t off = rd32(rec + 8), length = rd32(rec + 12);
        if (off > f.data.size() || length > f.data.size() - off) return nullptr;
        if (len) *len = length;
        return d + off;
    }
    return nullptr;
}

// A glyph outline is a list of closed contours of points that are on or off the curve (quadratic control points).
struct Contour {
    std::vector<float> xs, ys;
    std::vector<bool> on;
};

struct GlyphBuilder {
    const Font& f;
    std::vector<Contour>& out;
    int depth = 0;

    void build(int glyph, float dx, float dy, float scale, float& adv);
    bool build_simple(const uint8_t* g, int n_contours, float dx, float dy, float scale);
    bool build_composite(const uint8_t* g, float dx, float dy, float scale);
};

int glyph_offset(const Font& f, int glyph, int& len) {
    len = 0;
    if (glyph < 0 || glyph >= f.num_glyphs || !f.loca) return -1;
    int start, end;
    if (f.index_to_loc_format == 0) {
        start = rd16(f.loca + glyph * 2) * 2;
        end = rd16(f.loca + glyph * 2 + 2) * 2;
    } else {
        start = static_cast<int>(rd32(f.loca + glyph * 4));
        end = static_cast<int>(rd32(f.loca + glyph * 4 + 4));
    }
    if (start < 0 || end < start || end > f.glyf_len) return -1;
    len = end - start;
    return start;
}

// Composite glyph flags (OpenType / TrueType spec).
enum {
    kArgWords = 0x0001,
    kArgsAreXY = 0x0002,
    kWeHaveScale = 0x0008,
    kMoreComponents = 0x0020,
    kWeHaveXYScale = 0x0040,
    kWeHaveTwoByTwo = 0x0080,
};

bool GlyphBuilder::build_simple(const uint8_t* g, int n_contours, float dx, float dy, float scale) {
    const uint8_t* p = g + 10;
    std::vector<int> ends(static_cast<size_t>(n_contours));
    int points = 0;
    for (int i = 0; i < n_contours; ++i, p += 2) {
        ends[static_cast<size_t>(i)] = rd16(p);
        points = ends[static_cast<size_t>(i)] + 1;
    }
    if (points <= 0 || points > 10000) return false;
    const uint16_t ins_len = rd16(p);
    p += 2 + ins_len;
    std::vector<uint8_t> flags;
    flags.reserve(static_cast<size_t>(points));
    while (static_cast<int>(flags.size()) < points) {
        const uint8_t flag = *p++;
        flags.push_back(flag);
        if (flag & 0x08) {   // REPEAT
            const uint8_t times = *p++;
            for (uint8_t k = 0; k < times; ++k) flags.push_back(flag);
        }
    }
    if (static_cast<int>(flags.size()) < points) return false;
    std::vector<int> xs(static_cast<size_t>(points)), ys(static_cast<size_t>(points));
    int v = 0;
    for (int i = 0; i < points; ++i) {
        const uint8_t flag = flags[static_cast<size_t>(i)];
        if (flag & 0x02) {                       // X_SHORT_VECTOR
            const int d = *p++;
            v += (flag & 0x10) ? d : -d;
        } else if (!(flag & 0x10)) {              // not SAME_X
            v += rds16(p);
            p += 2;
        }
        xs[static_cast<size_t>(i)] = v;
    }
    v = 0;
    for (int i = 0; i < points; ++i) {
        const uint8_t flag = flags[static_cast<size_t>(i)];
        if (flag & 0x04) {                       // Y_SHORT_VECTOR
            const int d = *p++;
            v += (flag & 0x20) ? d : -d;
        } else if (!(flag & 0x20)) {
            v += rds16(p);
            p += 2;
        }
        ys[static_cast<size_t>(i)] = v;
    }
    int start = 0;
    for (int c = 0; c < n_contours; ++c) {
        const int end = ends[static_cast<size_t>(c)];
        if (end < start) { start = end + 1; continue; }
        Contour contour;
        for (int i = start; i <= end; ++i) {
            contour.xs.push_back(dx + xs[static_cast<size_t>(i)] * scale);
            contour.ys.push_back(dy + ys[static_cast<size_t>(i)] * scale);
            contour.on.push_back((flags[static_cast<size_t>(i)] & 0x01) != 0);
        }
        if (contour.xs.size() > 1) out.push_back(std::move(contour));
        start = end + 1;
    }
    return true;
}

bool GlyphBuilder::build_composite(const uint8_t* g, float dx, float dy, float scale) {
    const uint8_t* p = g + 10;
    bool more = true;
    while (more) {
        const uint16_t flags = rd16(p);
        const uint16_t glyph = rd16(p + 2);
        p += 4;
        float a = 1, b = 0, c2 = 0, d = 1;
        int arg1 = 0, arg2 = 0;
        if (flags & kArgWords) {
            arg1 = rds16(p);
            arg2 = rds16(p + 2);
            p += 4;
        } else {
            arg1 = static_cast<int8_t>(*p);
            arg2 = static_cast<int8_t>(*(p + 1));
            p += 2;
        }
        if (flags & kWeHaveScale) {
            a = d = rds16(p) / 16384.0f;
            p += 2;
        } else if (flags & kWeHaveXYScale) {
            a = rds16(p) / 16384.0f;
            d = rds16(p + 2) / 16384.0f;
            p += 4;
        } else if (flags & kWeHaveTwoByTwo) {
            a = rds16(p) / 16384.0f;
            b = rds16(p + 2) / 16384.0f;
            c2 = rds16(p + 4) / 16384.0f;
            d = rds16(p + 6) / 16384.0f;
            p += 8;
        }
        // Only XY offsets are supported; point matching is vanishing price for a label font's accented glyphs.
        if (!(flags & kArgsAreXY)) { arg1 = arg2 = 0; }
        const float ox = dx + (a * arg1 + c2 * arg2) * scale;
        const float oy = dy + (b * arg1 + d * arg2) * scale;
        float adv = 0;
        int len = 0;
        const int off = glyph_offset(f, glyph, len);
        if (off >= 0 && len > 0 && depth < 5) {
            ++depth;
            build(glyph, ox, oy, scale * ((a + d) / 2), adv);
            --depth;
        }
        more = (flags & kMoreComponents) != 0;
    }
    return true;
}

void GlyphBuilder::build(int glyph, float dx, float dy, float scale, float&) {
    int len = 0;
    const int off = glyph_offset(f, glyph, len);
    if (off < 0 || len < 10) return;
    const uint8_t* g = f.glyf + off;
    const int n_contours = rds16(g);
    if (n_contours > 0) build_simple(g, n_contours, dx, dy, scale);
    else if (n_contours < 0) build_composite(g, dx, dy, scale);
}

// Flattens one closed quadratic contour into a polygon of line segments.
//
// TrueType contours mix on-curve points with quadratic control points, and two control points may follow each other. The
// canonical fix is to insert the implied on-curve midpoint between every pair of consecutive control points first; the
// contour then alternates and can be walked as line / quad / line / quad without ever skipping a point. Skipping is what
// made the first version draw sheared scribbles instead of letters.
void flatten(const Contour& c, std::vector<float>& px, std::vector<float>& py) {
    const size_t n = c.xs.size();
    if (n < 2) return;
    std::vector<float> x, y;
    std::vector<bool> on;
    x.reserve(n + 4);
    y.reserve(n + 4);
    on.reserve(n + 4);
    for (size_t i = 0; i < n; ++i) {
        x.push_back(c.xs[i]);
        y.push_back(c.ys[i]);
        on.push_back(c.on[i]);
        if (!c.on[i]) {
            const size_t j = (i + 1) % n;
            if (!c.on[j]) {
                x.push_back((c.xs[i] + c.xs[j]) / 2);
                y.push_back((c.ys[i] + c.ys[j]) / 2);
                on.push_back(true);
            }
        }
    }
    const size_t m = x.size();
    size_t start = m;
    for (size_t i = 0; i < m; ++i) {
        if (on[i]) { start = i; break; }
    }
    if (start == m) return;
    auto push = [&](float vx, float vy) { px.push_back(vx); py.push_back(vy); };
    push(x[start], y[start]);
    // Walk until the contour comes back to its start; a fixed step count can stop before the last segment, and the
    // closing edge then cuts across the glyph (diagonals and arches came out with wedges missing).
    size_t i = start;
    size_t guard = 0;
    while (i != start || guard == 0) {
        if (++guard > m + 4) break;
        const size_t j = (i + 1) % m;
        if (on[j]) {
            push(x[j], y[j]);
            i = j;
            continue;
        }
        const size_t k = (j + 1) % m;
        const float x0 = x[i], y0 = y[i];
        const float x1 = x[j], y1 = y[j];
        const float x2 = x[k], y2 = y[k];
        const float len = std::fabs(x1 - x0) + std::fabs(y1 - y0) + std::fabs(x2 - x1) + std::fabs(y2 - y1);
        const int seg = static_cast<int>(std::min(48.0f, std::max(2.0f, len)));
        for (int s = 1; s <= seg; ++s) {
            const float t = static_cast<float>(s) / seg, mt = 1 - t;
            push(mt * mt * x0 + 2 * mt * t * x1 + t * t * x2, mt * mt * y0 + 2 * mt * t * y1 + t * t * y2);
        }
        i = k;
    }
}

int glyph_index(const Font& f, uint32_t cp) {
    if (!f.cmap) return 0;
    const uint8_t* c = f.cmap;
    if (f.cmap_format == 12) {
        const uint32_t n_groups = rd32(c + 12);
        if (n_groups > 100000) return 0;
        uint32_t lo = 0, hi = n_groups;
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2;
            const uint8_t* g = c + 16 + static_cast<size_t>(mid) * 12;
            const uint32_t s = rd32(g), e = rd32(g + 4), gid = rd32(g + 8);
            if (cp < s) hi = mid;
            else if (cp > e) lo = mid + 1;
            else return static_cast<int>(gid + (cp - s));
        }
        return 0;
    }
    // Format 4: segment mapping to delta values.
    const uint16_t seg_x2 = rd16(c + 6);
    const int segs = seg_x2 / 2;
    const uint8_t* ends = c + 14;
    const uint8_t* starts = ends + seg_x2 + 2;
    const uint8_t* deltas = starts + seg_x2;
    const uint8_t* ranges = deltas + seg_x2;
    for (int i = 0; i < segs; ++i) {
        const uint16_t end = rd16(ends + i * 2);
        if (cp > end) continue;
        const uint16_t start = rd16(starts + i * 2);
        if (cp < start) return 0;
        const int16_t delta = rds16(deltas + i * 2);
        const uint16_t range_offset = rd16(ranges + i * 2);
        if (range_offset == 0) return static_cast<int>((cp + delta) & 0xffff);
        const uint8_t* addr = ranges + i * 2 + range_offset + (cp - start) * 2;
        if (addr + 2 > c + 0x10000) return 0;
        const uint16_t g = rd16(addr);
        return g ? static_cast<int>((g + delta) & 0xffff) : 0;
    }
    return 0;
}

}  // namespace

bool load(Font& f, const std::vector<const char*>& candidates) {
    for (const char* path : candidates) {
        FILE* fp = fopen(path, "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        const long size = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (size <= 0 || size > (32 << 20)) { fclose(fp); continue; }
        f.data.resize(static_cast<size_t>(size));
        const size_t got = fread(f.data.data(), 1, f.data.size(), fp);
        fclose(fp);
        if (got != f.data.size()) { f.data.clear(); continue; }

        uint32_t len = 0;
        const uint8_t* head = find_table(f, "head", &len);
        const uint8_t* maxp = find_table(f, "maxp", &len);
        const uint8_t* hhea = find_table(f, "hhea", &len);
        uint32_t cmap_len = 0;
        const uint8_t* cmap_tbl = find_table(f, "cmap", &cmap_len);
        uint32_t loca_len = 0;
        const uint8_t* loca_tbl = find_table(f, "loca", &loca_len);
        uint32_t glyf_len = 0;
        const uint8_t* glyf_tbl = find_table(f, "glyf", &glyf_len);
        uint32_t hmtx_len = 0;
        const uint8_t* hmtx_tbl = find_table(f, "hmtx", &hmtx_len);
        if (!head || !maxp || !hhea || !cmap_tbl || !loca_tbl || !glyf_tbl || !hmtx_tbl) continue;

        f.units_per_em = rd16(head + 18);
        f.index_to_loc_format = rds16(head + 50);
        f.ascender = rds16(hhea + 4);
        f.descender = rds16(hhea + 6);
        f.line_gap = rds16(hhea + 8);
        f.num_h_metrics = rd16(hhea + 34);
        f.num_glyphs = rd16(maxp + 4);
        f.loca = loca_tbl;
        f.glyf = glyf_tbl;
        f.glyf_len = static_cast<int>(glyf_len);
        f.hmtx = hmtx_tbl;
        f.hmtx_len = static_cast<int>(hmtx_len);
        if (f.num_h_metrics <= 0 || f.units_per_em <= 0) continue;

        // Prefer a full Unicode subtable: format 12 when present, else format 4.
        const uint16_t n_sub = rd16(cmap_tbl + 2);
        const uint8_t* best4 = nullptr;
        const uint8_t* best12 = nullptr;
        for (uint16_t i = 0; i < n_sub; ++i) {
            const uint8_t* rec = cmap_tbl + 4 + i * 8;
            const uint16_t platform = rd16(rec), encoding = rd16(rec + 2);
            const uint32_t off = rd32(rec + 4);
            if (off >= cmap_len) continue;
            const uint8_t* sub = cmap_tbl + off;
            const uint16_t format = rd16(sub);
            const bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
            if (!unicode) continue;
            if (format == 12) best12 = sub;
            else if (format == 4 && !best4) best4 = sub;
        }
        f.cmap = best12 ? best12 : best4;
        f.cmap_format = f.cmap ? rd16(f.cmap) : 0;
        if (!f.cmap) continue;
        f.valid = true;
        return true;
    }
    return false;
}

double advance(const Font& f, uint32_t cp, double size) {
    if (!f.valid) return 0;
    const int g = glyph_index(f, cp);
    const int slot = std::min(g, f.num_h_metrics - 1);
    if (slot < 0 || (slot + 1) * 4 > f.hmtx_len) return 0;
    return rd16(f.hmtx + slot * 4) * size / f.units_per_em;
}

void metrics(const Font& f, double size, double& ascent, double& descent) {
    const double scale = size / (f.units_per_em > 0 ? f.units_per_em : 1024);
    ascent = f.ascender > 0 ? f.ascender * scale : size * 0.8;
    descent = f.descender < 0 ? -f.descender * scale : size * 0.2;
}

bool rasterize(const Font& f, uint32_t cp, double size, std::vector<uint8_t>& cov, int& w, int& h, int& xoff, int& yoff) {
    w = h = 0;
    xoff = yoff = 0;
    if (!f.valid) return false;
    const int glyph = glyph_index(f, cp);
    if (glyph <= 0) return false;
    const float scale = static_cast<float>(size / f.units_per_em);
    std::vector<Contour> contours;
    GlyphBuilder builder{f, contours};
    float adv = 0;
    builder.build(glyph, 0, 0, scale, adv);
    if (contours.empty()) return false;

    if (getenv("LOADER_UI_TRACE_TEXT") && cp == 'W') {
        for (size_t ci = 0; ci < contours.size(); ++ci) {
            const auto& c = contours[ci];
            fprintf(stderr, "ttf: contour %zu of %zu points\n", ci, contours.size(), c.xs.size());
            std::string line;
            char buf[32];
            for (size_t i = 0; i < c.xs.size() && i < 40; ++i) {
                std::snprintf(buf, sizeof buf, "%s%.1f/%.1f", c.on[i] ? "" : "~", c.xs[i], c.ys[i]);
                line += buf;
                line += ' ';
            }
            fprintf(stderr, "ttf: %s\n", line.c_str());
        }
    }
    std::vector<float> xs, ys;
    std::vector<std::pair<size_t, size_t>> spans;   // [begin, end) of each contour inside xs/ys
    for (const auto& c : contours) {
        const size_t before = xs.size();
        flatten(c, xs, ys);
        if (xs.size() <= before + 1) continue;
        xs.push_back(xs[before]);   // close the contour
        ys.push_back(ys[before]);
        spans.emplace_back(before, xs.size());
    }
    if (xs.size() < 3) return false;

    float minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for (size_t i = 1; i < xs.size(); ++i) {
        minx = std::min(minx, xs[i]);
        maxx = std::max(maxx, xs[i]);
        miny = std::min(miny, ys[i]);
        maxy = std::max(maxy, ys[i]);
    }
    // Pixel box plus one pixel of margin for the antialiased edge.
    const int x0 = static_cast<int>(std::floor(minx)) - 1;
    const int y0 = static_cast<int>(std::floor(miny)) - 1;
    const int x1 = static_cast<int>(std::ceil(maxx)) + 1;
    const int y1 = static_cast<int>(std::ceil(maxy)) + 1;
    w = x1 - x0;
    h = y1 - y0;
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048) return false;
    xoff = x0;
    yoff = -y1;   // row 0 is the glyph's top; the caller draws it at `baseline + yoff` and moves down

    // 4x4 supersampled nonzero winding scan-line fill.
    constexpr int kSub = 4;
    std::vector<float> acc(static_cast<size_t>(w) * h, 0.0f);
    std::vector<float> crossings;
    // Font space is y-up and bitmap rows are y-down, so the sub-scanlines walk from the top (y1) downwards.
    for (int py = 0; py < h * kSub; ++py) {
        const float sy = y1 - (py + 0.5f) / kSub;
        crossings.clear();
        // Each contour is walked on its own: the segment from one contour's last point to the next contour's first is
        // not an edge of anything, and counting it filled phantom triangles across the glyph.
        for (const auto& span : spans) {
            for (size_t i = span.first; i + 1 < span.second; ++i) {
                const float ay = ys[i], by = ys[i + 1];
                if ((ay <= sy && by > sy) || (by <= sy && ay > sy)) {
                    const float t = (sy - ay) / (by - ay);
                    crossings.push_back(xs[i] + t * (xs[i + 1] - xs[i]));
                }
            }
        }
        if (crossings.size() < 2) continue;
        std::sort(crossings.begin(), crossings.end());
        for (size_t i = 0; i + 1 < crossings.size(); i += 2) {
            const float span_a = crossings[i], span_b = crossings[i + 1];
            if (span_b <= span_a) continue;
            const int px0 = static_cast<int>(std::floor((span_a - x0) * kSub));
            const int px1 = static_cast<int>(std::ceil((span_b - x0) * kSub));
            for (int sx = std::max(0, px0); sx < px1 && sx < w * kSub; ++sx) {
                const float cx = x0 + (sx + 0.5f) / kSub;
                if (cx < span_a || cx > span_b) continue;
                const int col = sx / kSub;
                const int row = py / kSub;
                acc[static_cast<size_t>(row) * w + col] += 1.0f;
            }
        }
    }
    cov.assign(static_cast<size_t>(w) * h, 0);
    const float norm = 1.0f / (kSub * kSub);
    for (size_t i = 0; i < cov.size(); ++i) {
        const float v = acc[i] * norm;
        cov[i] = static_cast<uint8_t>(std::lround(std::min(1.0f, v) * 255.0f));
    }
    return true;
}

}  // namespace ttf
