// Outlines of OpenType/CFF fonts: the font's dictionaries and its Type 2 charstrings. Hints are parsed and ignored.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "ttf.hpp"

namespace ttf {
namespace {

struct Bytes { const uint8_t* p = nullptr; uint32_t n = 0; };
uint32_t be(const uint8_t* p, int n) { uint32_t v = 0; while (n--) v = v << 8 | *p++; return v; }

// An INDEX: count, offset size, count + 1 offsets, data. Every access is checked against the table.
uint32_t index_count(Bytes t, uint32_t at) { return at + 2 <= t.n ? be(t.p + at, 2) : 0; }
bool index_item(Bytes t, uint32_t at, uint32_t i, Bytes& out) {
    const uint32_t count = index_count(t, at);
    if (i >= count || at + 3 > t.n) return false;
    const uint32_t size = t.p[at + 2];
    const uint64_t offsets = uint64_t(at) + 3, data = offsets + uint64_t(count + 1) * size - 1;
    if (size < 1 || size > 4 || data > t.n) return false;
    const uint32_t a = be(t.p + offsets + uint64_t(i) * size, int(size)), b = be(t.p + offsets + uint64_t(i + 1) * size, int(size));
    if (b < a || a < 1 || data + b > t.n) return false;
    out = {t.p + data + a, b - a};
    return true;
}
uint32_t index_end(Bytes t, uint32_t at) {
    const uint32_t count = index_count(t, at);
    if (!count) return at + 2;
    Bytes last;
    return index_item(t, at, count - 1, last) ? uint32_t(last.p + last.n - t.p) : t.n;
}

// Operands of one operator in a DICT; two byte operators are 0x0c00 | second byte.
std::vector<double> dict_value(Bytes d, int wanted) {
    std::vector<double> args;
    for (uint32_t i = 0; i < d.n;) {
        const uint8_t b = d.p[i++];
        if (b <= 21) {
            int op = b;
            if (b == 12) { if (i >= d.n) break; op = 0x0c00 | d.p[i++]; }
            if (op == wanted) return args;
            args.clear();
        } else if (b == 28 && i + 2 <= d.n) { args.push_back(int16_t(be(d.p + i, 2))); i += 2; }
        else if (b == 29 && i + 4 <= d.n) { args.push_back(int32_t(be(d.p + i, 4))); i += 4; }
        else if (b == 30) {
            std::string s;
            for (bool more = true; more && i < d.n; ++i)
                for (int half : {d.p[i] >> 4, d.p[i] & 15}) {
                    if (half == 15) { more = false; break; }
                    if (half < 10) s.push_back(char('0' + half));
                    else if (half == 10) s.push_back('.');
                    else if (half == 11) s.push_back('E');
                    else if (half == 12) s += "E-";
                    else if (half == 14) s.push_back('-');
                }
            args.push_back(std::strtod(s.c_str(), nullptr));
        } else if (b >= 32 && b <= 246) args.push_back(b - 139);
        else if (b >= 247 && b <= 250 && i < d.n) args.push_back((b - 247) * 256 + d.p[i++] + 108);
        else if (b >= 251 && b <= 254 && i < d.n) args.push_back(-(b - 251) * 256 - d.p[i++] - 108);
    }
    return {};
}
uint32_t local_subrs(Bytes t, Bytes dict) {
    const auto v = dict_value(dict, 18);                   // Private: size, offset
    if (v.size() < 2 || v[0] < 0 || v[1] < 0 || v[0] + v[1] > t.n) return 0;
    const auto s = dict_value({t.p + uint32_t(v[1]), uint32_t(v[0])}, 19);
    return s.empty() || v[1] + s[0] >= t.n || s[0] <= 0 ? 0 : uint32_t(v[1] + s[0]);
}

struct Pen {
    Outline& out;
    float scale, x = 0, y = 0;
    void move(float dx, float dy) { x += dx; y += dy; out.emplace_back(); put(x, y); }
    void put(float a, float b) { if (out.empty()) out.emplace_back(); out.back().push_back({a * scale, b * scale}); }
    void line(float dx, float dy) { x += dx; y += dy; put(x, y); }
    void curve(float a, float b, float c, float d, float e, float f) {
        const float x0 = x, y0 = y, x1 = x0 + a, y1 = y0 + b, x2 = x1 + c, y2 = y1 + d;
        x = x2 + e; y = y2 + f;
        const float reach = (std::fabs(a) + std::fabs(b) + std::fabs(c) + std::fabs(d) + std::fabs(e) + std::fabs(f)) * scale;
        const int n = int(std::min(32.f, std::max(3.f, reach / 2)));
        for (int i = 1; i <= n; ++i) {
            const float t = float(i) / float(n), u = 1 - t, k0 = u * u * u, k1 = 3 * u * u * t, k2 = 3 * u * t * t, k3 = t * t * t;
            put(k0 * x0 + k1 * x1 + k2 * x2 + k3 * x, k0 * y0 + k1 * y1 + k2 * y2 + k3 * y);
        }
    }
};

struct Run {
    Bytes t;
    uint32_t global, local;
    Pen pen;
    std::vector<float> s;
    int stems = 0, steps = 0;

    bool call(uint32_t index, int depth) {
        if (s.empty() || !index) return false;
        const uint32_t n = index_count(t, index);
        const int i = int(s.back()) + (n < 1240 ? 107 : n < 33900 ? 1131 : 32768);
        s.pop_back();
        Bytes sub;
        return i >= 0 && index_item(t, index, uint32_t(i), sub) && run(sub, depth + 1);
    }
    // True when the glyph ended; `open` false means a subroutine simply returned.
    bool done = false;
    bool run(Bytes c, int depth) {
        if (depth > 10) return false;
        for (uint32_t i = 0; i < c.n && !done;) {
            if (++steps > 200000 || s.size() > 192) return false;
            const int b = c.p[i++];
            if (b == 28) { if (i + 2 > c.n) return false; s.push_back(int16_t(be(c.p + i, 2))); i += 2; continue; }
            if (b >= 32) {
                if (b <= 246) s.push_back(float(b - 139));
                else if (b <= 250) { if (i >= c.n) return false; s.push_back(float((b - 247) * 256 + c.p[i++] + 108)); }
                else if (b <= 254) { if (i >= c.n) return false; s.push_back(float(-(b - 251) * 256 - c.p[i++] - 108)); }
                else { if (i + 4 > c.n) return false; s.push_back(float(int32_t(be(c.p + i, 4))) / 65536.f); i += 4; }
                continue;
            }
            const size_t n = s.size();
            size_t k = 0;
            switch (b) {
                case 1: case 3: case 18: case 23: stems += int(n / 2); break;
                case 19: case 20: stems += int(n / 2); i += uint32_t(stems + 7) / 8; break;
                case 21: if (n >= 2) pen.move(s[n - 2], s[n - 1]); break;
                case 22: if (n) pen.move(s[n - 1], 0); break;
                case 4: if (n) pen.move(0, s[n - 1]); break;
                case 5: for (; k + 2 <= n; k += 2) pen.line(s[k], s[k + 1]); break;
                case 6: case 7: for (bool across = b == 6; k < n; ++k, across = !across) across ? pen.line(s[k], 0) : pen.line(0, s[k]); break;
                case 8: for (; k + 6 <= n; k += 6) pen.curve(s[k], s[k + 1], s[k + 2], s[k + 3], s[k + 4], s[k + 5]); break;
                case 24: for (; k + 8 <= n; k += 6) pen.curve(s[k], s[k + 1], s[k + 2], s[k + 3], s[k + 4], s[k + 5]); if (k + 2 <= n) pen.line(s[k], s[k + 1]); break;
                case 25: for (; k + 8 <= n; k += 2) pen.line(s[k], s[k + 1]); if (k + 6 <= n) pen.curve(s[k], s[k + 1], s[k + 2], s[k + 3], s[k + 4], s[k + 5]); break;
                case 26: { float first = 0; if (n & 1) first = s[k++]; for (; k + 4 <= n; k += 4, first = 0) pen.curve(first, s[k], s[k + 1], s[k + 2], 0, s[k + 3]); break; }
                case 27: { float first = 0; if (n & 1) first = s[k++]; for (; k + 4 <= n; k += 4, first = 0) pen.curve(s[k], first, s[k + 1], s[k + 2], s[k + 3], 0); break; }
                case 30: case 31:
                    for (bool across = b == 31; k + 4 <= n; k += 4, across = !across) {
                        const float last = n - k == 5 ? s[k + 4] : 0;
                        across ? pen.curve(s[k], 0, s[k + 1], s[k + 2], last, s[k + 3]) : pen.curve(0, s[k], s[k + 1], s[k + 2], s[k + 3], last);
                    }
                    break;
                case 10: if (!call(local, depth)) return false; continue;
                case 29: if (!call(global, depth)) return false; continue;
                case 11: return true;
                case 14: done = true; return true;
                case 12: {
                    if (i >= c.n) return false;
                    const int op = c.p[i++];
                    if (op == 34 && n >= 7) { pen.curve(s[0], 0, s[1], s[2], s[3], 0); pen.curve(s[4], 0, s[5], -s[2], s[6], 0); }
                    else if (op == 35 && n >= 12) { pen.curve(s[0], s[1], s[2], s[3], s[4], s[5]); pen.curve(s[6], s[7], s[8], s[9], s[10], s[11]); }
                    else if (op == 36 && n >= 9) { pen.curve(s[0], s[1], s[2], s[3], s[4], 0); pen.curve(s[5], 0, s[6], s[7], s[8], -(s[1] + s[3] + s[7])); }
                    else if (op == 37 && n >= 11) {
                        const float dx = s[0] + s[2] + s[4] + s[6] + s[8], dy = s[1] + s[3] + s[5] + s[7] + s[9];
                        const bool across = std::fabs(dx) > std::fabs(dy);
                        pen.curve(s[0], s[1], s[2], s[3], s[4], s[5]);
                        pen.curve(s[6], s[7], s[8], s[9], across ? s[10] : -dx, across ? -dy : s[10]);
                    }
                    break;
                }
                default: break;
            }
            s.clear();
        }
        return true;
    }
};

}  // namespace

bool cff_open(Font& f, const uint8_t* table, uint32_t length) {
    const Bytes t{table, length};
    if (length < 4) return false;
    const uint32_t names = table[2], tops = index_end(t, names), strings = index_end(t, tops);
    Bytes top;
    if (!index_item(t, tops, 0, top)) return false;
    const auto chars = dict_value(top, 17);
    if (chars.empty() || chars[0] <= 0 || chars[0] >= length) return false;
    f.cff = table; f.cff_len = length;
    f.cff_chars = uint32_t(chars[0]);
    f.cff_global = index_end(t, strings);
    f.cff_local.clear();
    f.cff_select = 0;
    const auto fonts = dict_value(top, 0x0c00 | 36), select = dict_value(top, 0x0c00 | 37);   // CID-keyed
    if (!fonts.empty() && fonts[0] > 0 && fonts[0] < length) {
        const uint32_t at = uint32_t(fonts[0]);
        for (uint32_t i = 0; i < index_count(t, at); ++i) { Bytes d; f.cff_local.push_back(index_item(t, at, i, d) ? local_subrs(t, d) : 0); }
        if (!select.empty() && select[0] > 0 && select[0] < length) f.cff_select = uint32_t(select[0]);
    } else f.cff_local.push_back(local_subrs(t, top));
    return index_count(t, f.cff_chars) > 0;
}

bool cff_outline(const Font& f, int glyph, float scale, Outline& out) {
    const Bytes t{f.cff, f.cff_len};
    Bytes code;
    if (glyph < 0 || !index_item(t, f.cff_chars, uint32_t(glyph), code)) return false;
    uint32_t dict = 0;
    if (const uint32_t at = f.cff_select) {
        if (t.p[at] == 0) { if (at + 1 + uint32_t(glyph) < t.n) dict = t.p[at + 1 + uint32_t(glyph)]; }
        else if (t.p[at] == 3 && at + 5 <= t.n)
            for (uint32_t i = 0, n = be(t.p + at + 1, 2); i < n && at + 3 + i * 3 + 5 <= t.n; ++i)
                if (uint32_t(glyph) >= be(t.p + at + 3 + i * 3, 2) && uint32_t(glyph) < be(t.p + at + 6 + i * 3, 2)) { dict = t.p[at + 5 + i * 3]; break; }
    }
    Run r{t, f.cff_global, dict < f.cff_local.size() ? f.cff_local[dict] : 0, Pen{out, scale}, {}};
    return r.run(code, 0);
}

}  // namespace ttf
