#include "app_font.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>

#include "app_view.hpp"

extern "C" int host_text_measure(const uint16_t*, int, float, float*, float*, float*, float*) __attribute__((weak));

namespace app {
namespace {

std::recursive_mutex g_mu;
std::map<std::string, std::shared_ptr<ttf::Font>> g_faces;   // by lower case PostScript, full and family name

std::string lower(std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }
const ttf::Font* system_face() {
    static ttf::Font f;
    static const bool ok = ttf::load(f, {"/system/fonts/Roboto-Regular.ttf", "/system/fonts/RobotoStatic-Regular.ttf", "/system/fonts/DroidSans.ttf"});
    return ok ? &f : nullptr;
}
const ttf::Font* symbol_face() {
    static ttf::Font f;
    static const bool ok = ttf::load(f, {"/system/fonts/NotoSansSymbols-Regular-Subsetted.ttf"});
    return ok ? &f : nullptr;
}
uint32_t next_code(const std::u16string& s, size_t& i) {
    const uint32_t c = s[i++];
    if (c >= 0xd800 && c < 0xdc00 && i < s.size() && s[i] >= 0xdc00 && s[i] < 0xe000) return 0x10000 + ((c - 0xd800) << 10) + (s[i++] - 0xdc00u);
    return c;
}
bool is_space(char16_t c) { return c == ' ' || c == '\t'; }

}  // namespace

bool fonts_register(const std::string& path) {
    auto f = std::make_shared<ttf::Font>();
    if (!ttf::load(*f, {path.c_str()})) { log("font: cannot read %s", path.c_str()); return false; }
    std::lock_guard<std::recursive_mutex> l(g_mu);
    for (int kind : {6, 4, 1}) if (const std::string n = lower(ttf::name(*f, kind)); !n.empty()) g_faces.try_emplace(n, f);
    return true;
}
Face face_named(const std::string& name) {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    static bool started = false;
    if (!started) {
        started = true;
        for (id f : arr_items(dict_get(info_dictionary(), "UIAppFonts"))) fonts_register(bundle_dir() + "/" + utf8(f));
    }
    auto it = g_faces.find(lower(name));
    return it == g_faces.end() ? Face{system_face(), false} : Face{it->second.get(), true};
}
Face face_of(id font) { FontExt* e = font ? ext_as<FontExt>(font) : nullptr; return e ? face_named(e->name) : Face{system_face(), false}; }
const ttf::Font* face_for(Face face, uint32_t code) {
    const ttf::Font* s = system_face();
    if (face.font && (!s || ttf::has_glyph(*face.font, code))) return face.font;
    if (!s || ttf::has_glyph(*s, code)) return s;
    const ttf::Font* symbols = symbol_face();
    return symbols && ttf::has_glyph(*symbols, code) ? symbols : s;
}
FontMetrics font_metrics(id font) {
    FontExt* e = font ? ext_as<FontExt>(font) : nullptr;
    const double size = e ? e->size : 12;
    const Face f = face_of(font);
    if (!f.own) return {size * 0.95, size * 0.25, size * 0.7, size * 0.5};
    FontMetrics m{};
    ttf::metrics(*f.font, size, m.ascent, m.descent);
    m.cap = ttf::cap_height(*f.font, size);
    m.x = m.cap * 0.72;
    return m;
}

double text_width(const std::u16string& s, id font, double size) {
    const Face f = face_of(font);
    if (!f.own && host_text_measure && !s.empty()) {
        float w = 0, a = 0, d = 0, l = 0;
        if (host_text_measure(reinterpret_cast<const uint16_t*>(s.data()), static_cast<int>(s.size()), static_cast<float>(size), &w, &a, &d, &l)) return w;
    }
    double w = 0;
    for (size_t i = 0; i < s.size();) { const uint32_t c = next_code(s, i); if (const ttf::Font* g = face_for(f, c)) w += ttf::advance(*g, c, size); else w += size * 0.55; }
    return w;
}
std::vector<TextLine> text_lines(const std::u16string& s, id font, double size, double width, long most) {
    std::vector<TextLine> out;
    auto wide = [&](const std::u16string& t) { return text_width(t, font, size); };
    auto add = [&](std::u16string t) { while (!t.empty() && is_space(t.back())) t.pop_back(); const double w = wide(t); out.push_back({std::move(t), w}); };
    const double room = width > 0 ? width + 0.01 : INFINITY;
    bool cut = false;
    for (size_t at = 0; at <= s.size() && !cut;) {
        const size_t end = std::min(s.find(u'\n', at), s.size());
        std::u16string rest = s.substr(at, end - at);
        do {
            if (most > 0 && static_cast<long>(out.size()) == most) { cut = true; break; }
            if (wide(rest) <= room) { add(rest); rest.clear(); break; }
            size_t lo = 1, hi = rest.size();               // the longest prefix that fits, at least one character
            while (lo < hi) { const size_t mid = (lo + hi + 1) / 2; if (wide(rest.substr(0, mid)) <= room) lo = mid; else hi = mid - 1; }
            size_t stop = lo;
            if (most > 0 && static_cast<long>(out.size()) == most - 1) {   // no further line: as much as leaves room for the ellipsis
                while (stop && wide(rest.substr(0, stop) + u"\u2026") > room) --stop;
                add(rest.substr(0, stop) + u"\u2026");
                return out;
            }
            if (!is_space(rest[stop])) { size_t w = stop; while (w && !is_space(rest[w - 1])) --w; if (w) stop = w; }
            add(rest.substr(0, stop));
            while (stop < rest.size() && is_space(rest[stop])) ++stop;
            rest.erase(0, stop);
        } while (!rest.empty());
        at = end + 1;
    }
    if (cut && !out.empty()) { out.back().text += u"\u2026"; out.back().width = wide(out.back().text); }
    return out;
}

const GlyphBitmap* glyph_bitmap(const ttf::Font* font, uint32_t code, double size) {
    struct Key { const ttf::Font* f; uint32_t c; int s; bool operator<(const Key& o) const { return std::tie(f, c, s) < std::tie(o.f, o.c, o.s); } };
    static std::map<Key, GlyphBitmap> cache;
    if (!font) return nullptr;
    std::lock_guard<std::recursive_mutex> l(g_mu);
    if (cache.size() > 4096) cache.clear();
    auto [it, fresh] = cache.try_emplace(Key{font, code, static_cast<int>(std::lround(size * 8))});
    GlyphBitmap& b = it->second;
    if (fresh && !ttf::rasterize(*font, code, size, b.cover, b.w, b.h, b.x, b.y)) b = {};
    return b.cover.empty() ? nullptr : &b;
}

CGSize text_size(id s, id f, double max_w, long lines) {
    FontExt* e = f ? ext_as<FontExt>(f) : nullptr;
    const double size = e ? e->size : 12;
    const FontMetrics m = font_metrics(f);
    double w = 0;
    const auto all = text_lines(s ? u16(s) : std::u16string(), f, size, max_w, lines);
    for (const auto& l : all) w = std::max(w, l.width);
    static const double k = send<double>(send_cls(class_named("UIScreen"), "mainScreen"), "scale");
    auto up = [](double v) { return std::ceil(v * k - 1e-6) / k; };
    return {up(w), up((m.ascent + m.descent) * static_cast<double>(std::max<size_t>(1, all.size())))};
}

}  // namespace app
