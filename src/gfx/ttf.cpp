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
        uint32_t cff_len = 0;
        const uint8_t* cff_tbl = find_table(f, "CFF ", &cff_len);
        f.cff = nullptr;
        if (!head || !maxp || !hhea || !cmap_tbl || !hmtx_tbl) continue;
        if ((!loca_tbl || !glyf_tbl) && !(cff_tbl && cff_open(f, cff_tbl, cff_len))) continue;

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

bool has_glyph(const Font& f, uint32_t cp) { return f.valid && glyph_index(f, cp) > 0; }

double cap_height(const Font& f, double size) {
    uint32_t n = 0;
    const uint8_t* t = find_table(f, "OS/2", &n);
    return t && n >= 90 && rd16(t) >= 2 && rds16(t + 88) > 0 ? rds16(t + 88) * size / f.units_per_em : size * 0.7;
}

std::string name(const Font& f, int id) {
    uint32_t n = 0;
    const uint8_t* t = find_table(f, "name", &n);
    if (!t || n < 6) return "";
    const uint32_t count = rd16(t + 2), strings = rd16(t + 4);
    std::string best;
    for (uint32_t i = 0; i < count && 6 + (i + 1) * 12 <= n; ++i) {
        const uint8_t* r = t + 6 + i * 12;
        const uint32_t length = rd16(r + 8), at = strings + rd16(r + 10);
        if (rd16(r + 6) != id || at + length > n) continue;
        const bool wide = rd16(r) != 1;                    // UTF-16BE except on the Macintosh platform
        std::string s;
        for (uint32_t k = wide ? 1 : 0; k < length; k += wide ? 2 : 1) s.push_back(static_cast<char>(t[at + k]));
        if (best.empty() || (rd16(r) == 3 && rd16(r + 4) == 0x409)) best = s;
    }
    return best;
}

bool outline(const Font& f, uint32_t cp, double size, Outline& out) {
    if (!f.valid) return false;
    const int glyph = glyph_index(f, cp);
    if (glyph <= 0) return false;
    const float scale = static_cast<float>(size / f.units_per_em);
    if (f.cff) { if (!cff_outline(f, glyph, scale, out)) return false; }
    else {
        std::vector<Contour> contours;
        GlyphBuilder builder{f, contours};
        float adv = 0;
        builder.build(glyph, 0, 0, scale, adv);
        for (const auto& c : contours) {
            std::vector<float> x, y;
            flatten(c, x, y);
            out.emplace_back();
            for (size_t i = 0; i < x.size(); ++i) out.back().push_back({x[i], y[i]});
        }
    }
    out.erase(std::remove_if(out.begin(), out.end(), [](const auto& c) { return c.size() < 3; }), out.end());
    return !out.empty();
}

bool rasterize(const Font& f, uint32_t cp, double size, std::vector<uint8_t>& cov, int& w, int& h, int& xoff, int& yoff) {
    w = h = 0;
    xoff = yoff = 0;
    Outline shape;
    if (!outline(f, cp, size, shape)) return false;
    float minx = shape[0][0].x, maxx = minx, miny = shape[0][0].y, maxy = miny;
    for (const auto& c : shape) for (const Point& p : c) { minx = std::min(minx, p.x); maxx = std::max(maxx, p.x); miny = std::min(miny, p.y); maxy = std::max(maxy, p.y); }
    const int x0 = static_cast<int>(std::floor(minx)), y0 = static_cast<int>(std::floor(miny));
    const int x1 = static_cast<int>(std::ceil(maxx)), y1 = static_cast<int>(std::ceil(maxy));
    w = x1 - x0;
    h = y1 - y0;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) { w = h = 0; return false; }
    xoff = x0;
    yoff = -y1;   // row 0 is the glyph's top; the caller draws it at `baseline + yoff` and moves down

    // Nonzero winding; five sub-scanlines per row, exact coverage along each.
    constexpr int kSub = 5;
    std::vector<float> acc(static_cast<size_t>(w) * h, 0.0f);
    struct Edge { float x0, y0, x1, y1; int way; };
    std::vector<Edge> edges;
    for (const auto& c : shape)
        for (size_t i = 0; i < c.size(); ++i) {
            const Point a = c[i], b = c[(i + 1) % c.size()];
            if (a.y < b.y) edges.push_back({a.x, a.y, b.x, b.y, 1});
            else if (a.y > b.y) edges.push_back({b.x, b.y, a.x, a.y, -1});
        }
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.y1 > b.y1; });
    std::vector<std::pair<float, int>> crossings;
    std::vector<const Edge*> active;
    size_t next = 0;
    for (int py = 0; py < h * kSub; ++py) {
        const float sy = y1 - (py + 0.5f) / kSub;
        while (next < edges.size() && edges[next].y1 > sy) active.push_back(&edges[next++]);
        active.erase(std::remove_if(active.begin(), active.end(), [sy](const Edge* e) { return e->y0 > sy; }), active.end());
        crossings.clear();
        for (const Edge* e : active) crossings.push_back({e->x0 + (sy - e->y0) / (e->y1 - e->y0) * (e->x1 - e->x0), e->way});
        std::sort(crossings.begin(), crossings.end());
        float* row = acc.data() + static_cast<size_t>(py / kSub) * w;
        int winding = 0;
        for (size_t i = 0; i + 1 < crossings.size(); ++i) {
            winding += crossings[i].second;
            if (!winding) continue;
            const float a = std::max(0.f, crossings[i].first - x0), b = std::min(static_cast<float>(w), crossings[i + 1].first - x0);
            if (b <= a) continue;
            const int ia = static_cast<int>(a), ib = std::min(w - 1, static_cast<int>(b));
            if (ia == ib) { row[ia] += b - a; continue; }
            row[ia] += static_cast<float>(ia + 1) - a;
            for (int x = ia + 1; x < ib; ++x) row[x] += 1;
            row[ib] += b - static_cast<float>(ib);
        }
    }
    cov.resize(static_cast<size_t>(w) * h);
    for (size_t i = 0; i < cov.size(); ++i) cov[i] = static_cast<uint8_t>(std::min(255.0f, acc[i] * (255.0f / kSub) + 0.5f));
    return true;
}

}  // namespace ttf
