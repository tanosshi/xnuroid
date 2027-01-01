// NSAttributedString, NSMutableAttributedString and NSParagraphStyle, and the layout of attributed text in lines.
//
// As in Foundation everything is built on the four primitives (-string, -attributesAtIndex:effectiveRange:,
// -replaceCharactersInRange:withString:, -setAttributes:range:), sent as messages, so a subclass that overrides them
// keeps its own storage.
#include <algorithm>
#include <cmath>

#include "app_text.hpp"
#include "app_view.hpp"

namespace app {
void* block_invoke_ptr(id block);

namespace {

struct Run { NSUInteger length; id attrs; };
struct AttributedExt : Ext {
    std::u16string chars;
    std::vector<Run> runs;            // cover chars exactly; attrs may be null
    ~AttributedExt() override { for (Run& r : runs) release(r.attrs); }
};
AttributedExt* ax(id s) { return ext_get<AttributedExt>(s); }

std::u16string text_of(id s) { return s ? u16(send(s, "string")) : std::u16string(); }
id attributes_at(id s, NSUInteger i, NSRange* range) { return send(s, "attributesAtIndex:effectiveRange:", i, range); }
bool same(id a, id b) { return a == b || (a && b && obj_equal(a, b)) || (!a && b && dict_entries(b).empty()) || (!b && a && dict_entries(a).empty()); }

NSRange clip(NSRange r, NSUInteger n) {
    const NSUInteger at = std::min(r.location, n);
    return {at, std::min(r.length, n - at)};
}

// Makes a run start at `at` and answers its index.
size_t split(AttributedExt* e, NSUInteger at) {
    NSUInteger pos = 0;
    for (size_t i = 0; i < e->runs.size(); ++i) {
        if (pos == at) return i;
        Run& r = e->runs[i];
        if (at < pos + r.length) {
            const Run rest{pos + r.length - at, retain(r.attrs)};
            r.length = at - pos;
            e->runs.insert(e->runs.begin() + static_cast<std::ptrdiff_t>(i) + 1, rest);
            return i + 1;
        }
        pos += r.length;
    }
    return e->runs.size();
}
void join(AttributedExt* e) {
    std::vector<Run> out;
    for (Run& r : e->runs) {
        if (!r.length) release(r.attrs);
        else if (!out.empty() && same(out.back().attrs, r.attrs)) { out.back().length += r.length; release(r.attrs); }
        else out.push_back(r);
    }
    e->runs.swap(out);
}
void drop_runs(AttributedExt* e, size_t from, size_t to) {
    for (size_t i = from; i < to; ++i) release(e->runs[i].attrs);
    e->runs.erase(e->runs.begin() + static_cast<std::ptrdiff_t>(from), e->runs.begin() + static_cast<std::ptrdiff_t>(to));
}

void assign(AttributedExt* e, const std::u16string& s, id attrs) {
    drop_runs(e, 0, e->runs.size());
    e->chars = s;
    if (!s.empty()) e->runs.push_back({s.size(), attrs ? send(attrs, "copy") : nullptr});
}
void assign_string(AttributedExt* e, id other) {
    std::u16string s = text_of(other);
    std::vector<Run> runs;
    for (NSUInteger i = 0; i < s.size();) {
        NSRange r{i, s.size() - i};
        id a = attributes_at(other, i, &r);
        const NSUInteger end = std::clamp<NSUInteger>(r.location + r.length, i + 1, s.size());
        runs.push_back({end - i, a ? send(a, "copy") : nullptr});
        i = end;
    }
    drop_runs(e, 0, e->runs.size());
    e->chars = std::move(s);
    e->runs = std::move(runs);
    join(e);
}

// Calls fn(attributes, range) for each run in `range`.
template <class F> void each_run(id s, NSRange range, F fn) {
    const NSRange all = clip(range, send<NSUInteger>(s, "length"));
    for (NSUInteger i = all.location; i < all.location + all.length;) {
        NSRange r{i, 1};
        id a = attributes_at(s, i, &r);
        const NSUInteger end = std::clamp<NSUInteger>(r.location + r.length, i + 1, all.location + all.length);
        if (!fn(a, NSRange{i, end - i})) return;
        i = end;
    }
}

// Calls fn(value, range) for each stretch over which attribute `name` (null: all attributes) keeps its value.
template <class F> void each_value(id s, id name, NSRange range, F fn) {
    id last = nullptr;
    NSRange open{0, 0};
    bool going = true;
    each_run(s, range, [&](id attrs, NSRange r) {
        id v = name ? (attrs ? dict_get(attrs, name) : nullptr) : attrs;
        if (open.length && (v == last || (v && last && obj_equal(v, last)))) { open.length += r.length; return true; }
        if (open.length) going = fn(last, open);
        last = v;
        open = r;
        return going;
    });
    if (going && open.length) fn(last, open);
}

void enumerate(id s, id name, NSRange range, NSUInteger options, id block) {
    struct Hit { id value; NSRange range; };
    std::vector<Hit> hits;            // collected first: the block may edit the string
    each_value(s, name, range, [&](id v, NSRange r) { hits.push_back({retain(v), r}); return true; });
    if (options & 2) std::reverse(hits.begin(), hits.end());   // NSAttributedStringEnumerationReverse
    auto fn = reinterpret_cast<void (*)(id, id, NSRange, bool*)>(block_invoke_ptr(block));
    bool stop = false;
    for (const Hit& h : hits) if (!stop) fn(block, h.value ? h.value : name ? nullptr : autorelease(dict_new(false)), h.range, &stop);
    for (const Hit& h : hits) release(h.value);
}

id value_at(id s, id name, NSUInteger at, NSRange* range, NSRange within) {
    id found = nullptr;
    NSRange over{at, 0};
    each_value(s, name, within, [&](id v, NSRange r) {
        if (at < r.location || at >= r.location + r.length) return r.location <= at;
        found = v;
        over = r;
        return false;
    });
    if (range) *range = over;
    return found;
}

// Applies fn(dictionary) to a mutable copy of the attributes of each run in the range.
template <class F> void edit_attributes(id s, NSRange range, F fn) {
    std::vector<std::pair<id, NSRange>> edits;
    each_run(s, range, [&](id attrs, NSRange r) {
        id d = dict_new(true);
        if (attrs) send<void>(d, "addEntriesFromDictionary:", attrs);
        fn(d);
        edits.push_back({d, r});
        return true;
    });
    if (edits.empty()) return;
    send<void>(s, "beginEditing");
    for (auto& [d, r] : edits) { send<void>(s, "setAttributes:range:", d, r); release(d); }
    send<void>(s, "endEditing");
}

void insert_string(id self, NSRange range, id other) {
    if (!other) return;
    id copy = send(other, "copy");    // `other` may be self
    const std::u16string s = text_of(copy);
    send<void>(self, "beginEditing");
    send<void>(self, "replaceCharactersInRange:withString:", range, str16(s));
    each_run(copy, {0, s.size()}, [&](id attrs, NSRange r) {
        id d = attrs ? retain(attrs) : dict_new(false);
        send<void>(self, "setAttributes:range:", d, NSRange{range.location + r.location, r.length});
        release(d);
        return true;
    });
    send<void>(self, "endEditing");
    release(copy);
}

ParagraphExt* paragraph(id style) { return style ? ext_as<ParagraphExt>(style) : nullptr; }

CGRect bounding(id s, CGSize max, long most) {
    const TextFrame f = text_frame(s, max.width, 0, most);
    const double k = screen_scale();
    auto up = [k](double v) { return std::ceil(v * k - 1e-6) / k; };
    return {{f.used.origin.x, 0}, {up(f.used.size.width), up(f.used.size.height)}};
}

}  // namespace

id attributed_string(const std::u16string& s, id attributes) {
    return autorelease(send(send_cls(class_named("NSAttributedString"), "alloc"), "initWithString:attributes:", str16(s), attributes));
}
bool attributed_uniform(id string) {
    int runs = 0;
    each_run(string, {0, NSNotFound}, [&](id attrs, NSRange) {
        if (attrs && dict_get(attrs, "NSAttachment")) runs = 2;
        if (const FontExt* f = attrs ? ext_as<FontExt>(dict_get(attrs, "NSFont")) : nullptr; f && f->level) runs = 2;
        return ++runs < 2;
    });
    return runs < 2;
}

double glyph_advance(id font, uint32_t code, double size) {
    const ttf::Font* f = face_for(face_of(font), code);
    return f ? ttf::advance(*f, code, size) : size * 0.55;
}
CGRect glyph_bounds(id font, uint32_t code) {
    const FontExt* e = font ? ext_as<FontExt>(font) : nullptr;
    const double size = e ? e->size : 12;
    constexpr double kFine = 4;       // rasterized larger than it is shown, for bounds finer than a pixel
    const GlyphBitmap* g = glyph_bitmap(face_for(face_of(font), code), code, size * kFine);
    if (!g) return {};
    return {{g->x / kFine, -(g->y + g->h) / kFine}, {g->w / kFine, g->h / kFine}};
}

TextFrame text_frame(id string, double width, double padding, long most, const TextStyle& style) {
    TextFrame out;
    const std::u16string s = text_of(string);
    const NSUInteger n = s.size();
    struct Look { NSUInteger end; id font; double size, ascent, descent, raise, kern; double color[4]; const ParagraphExt* para; id image; CGRect box; };
    std::vector<Look> looks;
    auto look = [&](id attrs, NSUInteger end, bool index = false) {  // index: the figures in front of a root sign
        Look l{};
        l.end = end;
        l.font = attrs ? dict_get(attrs, "NSFont") : nullptr;
        if (!l.font) l.font = style.font ? style.font : send_cls(class_named("UIFont"), "systemFontOfSize:", 12.0);
        const FontExt* fe = ext_as<FontExt>(l.font);
        l.size = fe ? fe->size : 12;
        const FontMetrics m = font_metrics(l.font);
        l.ascent = m.ascent;
        l.descent = m.descent;
        if (const int level = index ? 1 : fe && fe->level != 2 ? fe->level : 0) {                    // the small raised or lowered figures a font carries
            constexpr double kSmall = 0.62;
            l.raise = l.size * (level > 0 ? 0.33 : -0.12);
            l.size *= kSmall;
            l.ascent *= kSmall;
            l.descent *= kSmall;
        }
        if (attrs) {
            if (id v = dict_get(attrs, "NSBaselineOffset")) l.raise += send<double>(v, "doubleValue");
            if (id v = dict_get(attrs, "NSKern")) l.kern = send<double>(v, "doubleValue");
            l.para = paragraph(dict_get(attrs, "NSParagraphStyle"));
            if (id attachment = dict_get(attrs, "NSAttachment")) {
                l.image = send(attachment, "image");
                CGRect b = send<CGRect>(attachment, "bounds");
                if (b.size.width == 0 && b.size.height == 0 && l.image) b.size = send<CGSize>(l.image, "size");
                l.box = {{b.origin.x, -(b.origin.y + b.size.height)}, b.size};
                l.ascent = std::max(0.0, b.origin.y + b.size.height);
                l.descent = std::max(0.0, -b.origin.y);
            }
        }
        std::copy(style.color, style.color + 4, l.color);
        if (id c = attrs ? dict_get(attrs, "NSColor") : nullptr)
            if (id cg = responds(c, sel("CGColor")) ? send(c, "CGColor") : c) cg_color_components(cg, l.color);
        return l;
    };
    if (n) each_run(string, {0, n}, [&](id attrs, NSRange r) {
        const FontExt* f = attrs ? ext_as<FontExt>(dict_get(attrs, "NSFont")) : nullptr;
        const size_t root = f && f->level == 2 ? s.find(u'\u221a', r.location) : std::u16string::npos;
        if (root != std::u16string::npos && root > r.location && root < r.location + r.length) looks.push_back(look(attrs, root, true));
        looks.push_back(look(attrs, r.location + r.length));
        return true;
    });
    if (looks.empty()) looks.push_back(look(nullptr, 0));

    std::vector<double> advance(n, 0);
    std::vector<uint32_t> which(n, 0);
    for (NSUInteger i = 0, l = 0; i < n; ++i) {
        while (l + 1 < looks.size() && i >= looks[l].end) ++l;
        which[i] = static_cast<uint32_t>(l);
        uint32_t c = s[i];
        if (c >= 0xdc00 && c < 0xe000) continue;                       // the second half of a pair
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < n) c = 0x10000 + ((c - 0xd800) << 10) + (s[i + 1] - 0xdc00u);
        if (c == '\n' || c == '\r' || c == 0x200b || c == 0x2028 || c == 0x2029) continue;
        if (c == 0xfffc && looks[l].image) { advance[i] = looks[l].box.size.width; continue; }
        advance[i] = glyph_advance(looks[l].font, c, looks[l].size) + looks[l].kern;
    }

    const bool bounded = width > 0 && width < 1e6;
    const double room = bounded ? std::max(1.0, width - 2 * padding) : INFINITY;
    auto breaks = [&](NSUInteger i) { return s[i] == '\n' || s[i] == '\r' || s[i] == 0x2028 || s[i] == 0x2029; };
    double y = 0;
    double left = INFINITY, right = 0;
    bool open = n > 0;                                                 // a line is still to come
    for (NSUInteger i = 0; open || (i == n && out.lines.empty());) {
        const Look& head = looks[i < n ? which[i] : looks.size() - 1];
        const ParagraphExt* p = head.para;
        const bool paragraph_start = i == 0 || breaks(i - 1);
        const double indent = p ? (paragraph_start ? p->first_head : p->head) : 0;
        const double line_room = room - indent;
        if (p && paragraph_start && i) y += p->before;

        NSUInteger end = i, space = 0;
        double w = 0;
        bool hard = false;
        while (end < n) {
            if (breaks(end)) { hard = true; break; }
            if (w + advance[end] > line_room + 0.01 && end > i && s[end] != ' ') break;
            w += advance[end];
            ++end;
            if (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '-') space = end;
        }
        if (!hard && end < n && space > i && !(p && p->line_break == 1)) end = space;
        NSUInteger next = hard ? end + (s[end] == '\r' && end + 1 < n && s[end + 1] == '\n' ? 2 : 1) : end;

        TextFragment line;
        line.start = i;
        line.length = next - i;
        double ascent = 0, descent = 0;
        if (end == i) { ascent = head.ascent; descent = head.descent; }
        for (NSUInteger k = i; k < end; k = std::max<NSUInteger>(k + 1, looks[which[k]].end)) {
            const Look& l = looks[which[k]];
            ascent = std::max(ascent, l.ascent + l.raise);
            descent = std::max(descent, l.descent - l.raise);
        }
        double height = ascent + descent;
        if (p) {
            if (p->multiple > 0) height *= p->multiple;
            if (p->min_line > 0) height = std::max(height, p->min_line);
            if (p->max_line > 0) height = std::min(height, p->max_line);
        }
        line.baseline = y + height - descent;

        NSUInteger ink = end;                                           // trailing spaces do not count for alignment
        while (ink > i && s[ink - 1] == ' ') --ink;
        double shown = 0;
        for (NSUInteger k = i; k < ink; ++k) shown += advance[k];
        long align = p ? p->align : 4;
        if (align == 4) align = style.align;
        double x = padding + indent;
        if (bounded && align == 1) x += std::max(0.0, (line_room - shown) / 2);
        else if (bounded && align == 2) x += std::max(0.0, line_room - shown);
        line.used = {{x - padding, y}, {shown + 2 * padding, height}};
        for (NSUInteger k = i; k < next; ++k) {
            line.x.push_back(x);
            line.raise.push_back(looks[which[k]].raise);
            if (k < end) x += advance[k];
        }
        line.x.push_back(x);
        line.raise.push_back(0);
        for (NSUInteger k = i; k < end;) {
            const Look& l = looks[which[k]];
            const NSUInteger stop = std::min(l.end, end);
            TextPiece piece;
            piece.start = k;
            piece.text = s.substr(k, stop - k);
            piece.font = l.font;
            piece.size = l.size;
            piece.kern = l.kern;
            piece.x = line.x[k - i];
            piece.baseline = line.baseline - l.raise;
            piece.width = line.x[stop - i] - piece.x;
            std::copy(l.color, l.color + 4, piece.color);
            piece.image = l.image;
            piece.box = l.box;
            out.pieces.push_back(std::move(piece));
            k = stop;
        }
        left = std::min(left, line.used.origin.x);
        right = std::max(right, line.used.origin.x + line.used.size.width);
        line.rect = {{0, y}, {bounded ? width : 0, height}};
        y += height + (p ? p->line_spacing + (hard ? p->after : 0) : 0);
        out.lines.push_back(std::move(line));
        i = next;
        open = i < n;
        if (most > 0 && static_cast<long>(out.lines.size()) >= most) break;
        if (!open && hard) { out.extra = {{padding, y}, {bounded ? width - 2 * padding : 0, height}}; y += height; }
        if (!n) break;
    }
    out.used = {{left == INFINITY ? 0 : left, 0}, {left == INFINITY ? 0 : right - left, y}};
    out.width = bounded ? width : right;
    if (!bounded) for (TextFragment& l : out.lines) l.rect.size.width = right;
    return out;
}

void text_frame_draw(id context, const TextFrame& frame, CGPoint at, NSRange characters) {
    const NSUInteger stop = characters.location + characters.length;
    for (const TextPiece& p : frame.pieces) {
        const NSUInteger from = std::max(p.start, characters.location), to = std::min(p.start + p.text.size(), stop);
        if (from >= to) continue;
        double x = p.x;
        for (const TextFragment& l : frame.lines)
            if (p.start >= l.start && p.start < l.start + l.length) x = l.x[from - l.start];
        if (p.image) { send<void>(p.image, "drawInRect:", CGRect{{at.x + x + p.box.origin.x, at.y + p.baseline + p.box.origin.y}, p.box.size}); continue; }
        cg_draw_text(context, p.text.substr(from - p.start, to - from), p.font, p.size, p.kern, p.color, {at.x + x, at.y + p.baseline});
    }
}

void init_attributed_strings() {
    Class PS = def_class("NSParagraphStyle", "NSObject");
    def_class("NSMutableParagraphStyle", "NSParagraphStyle");
    static auto px = [](id s) { return ext_get<ParagraphExt>(s); };
    defc(PS, "defaultParagraphStyle", +[](id, SEL) -> id {
        static id shared = alloc(class_named("NSParagraphStyle"));
        return shared;
    });
    def(PS, "alignment", +[](id self, SEL) -> long { return px(self)->align; });
    def(PS, "setAlignment:", +[](id self, SEL, long v) { px(self)->align = v; });
    def(PS, "lineBreakMode", +[](id self, SEL) -> long { return px(self)->line_break; });
    def(PS, "setLineBreakMode:", +[](id self, SEL, long v) { px(self)->line_break = v; });
#define PARAGRAPH_VALUE(get, set, field)                                              \
    def(PS, get, +[](id self, SEL) -> double { return px(self)->field; });            \
    def(PS, set, +[](id self, SEL, double v) { px(self)->field = v; });
    PARAGRAPH_VALUE("lineSpacing", "setLineSpacing:", line_spacing)
    PARAGRAPH_VALUE("paragraphSpacing", "setParagraphSpacing:", after)
    PARAGRAPH_VALUE("paragraphSpacingBefore", "setParagraphSpacingBefore:", before)
    PARAGRAPH_VALUE("headIndent", "setHeadIndent:", head)
    PARAGRAPH_VALUE("firstLineHeadIndent", "setFirstLineHeadIndent:", first_head)
    PARAGRAPH_VALUE("tailIndent", "setTailIndent:", tail)
    PARAGRAPH_VALUE("minimumLineHeight", "setMinimumLineHeight:", min_line)
    PARAGRAPH_VALUE("maximumLineHeight", "setMaximumLineHeight:", max_line)
    PARAGRAPH_VALUE("lineHeightMultiple", "setLineHeightMultiple:", multiple)
#undef PARAGRAPH_VALUE
    static auto copy_style = [](id self, const char* cls) -> id {
        id c = alloc(class_named(cls));
        const ParagraphExt* from = px(self);
        ParagraphExt* to = px(c);
        to->align = from->align;
        to->line_break = from->line_break;
        to->line_spacing = from->line_spacing;
        to->before = from->before;
        to->after = from->after;
        to->head = from->head;
        to->first_head = from->first_head;
        to->tail = from->tail;
        to->min_line = from->min_line;
        to->max_line = from->max_line;
        to->multiple = from->multiple;
        return c;
    };
    def(PS, "copyWithZone:", +[](id self, SEL, void*) -> id { return copy_style(self, "NSParagraphStyle"); });
    def(PS, "mutableCopyWithZone:", +[](id self, SEL, void*) -> id { return copy_style(self, "NSMutableParagraphStyle"); });
    Class SH = def_class("NSShadow", "NSObject");
    for (const char* s : {"setShadowColor:"}) def(SH, s, +[](id, SEL, id) {});
    def(SH, "setShadowBlurRadius:", +[](id, SEL, double) {});
    def(SH, "setShadowOffset:", +[](id, SEL, CGSize) {});

    Class AT = def_class("NSAttributedString", "NSObject");
    Class MA = def_class("NSMutableAttributedString", "NSAttributedString");
    def(AT, "initWithString:attributes:", +[](id self, SEL, id s, id attrs) -> id { assign(ax(self), s ? u16(s) : std::u16string(), attrs); return self; });
    def(AT, "initWithString:", +[](id self, SEL, id s) -> id { return send(self, "initWithString:attributes:", s, static_cast<id>(nullptr)); });
    def(AT, "initWithAttributedString:", +[](id self, SEL, id other) -> id { if (other) assign_string(ax(self), other); return self; });
    defc(AT, "attributedStringWithAttachment:", +[](id self, SEL, id attachment) -> id {
        id d = dict_new(true);
        dict_set(d, "NSAttachment", attachment);
        id s = autorelease(send(send(self, "alloc"), "initWithString:attributes:", str16(u"\ufffc"), d));
        release(d);
        return s;
    });
    def(AT, "string", +[](id self, SEL) -> id { return str16(ax(self)->chars); });
    def(AT, "attributesAtIndex:effectiveRange:", +[](id self, SEL, NSUInteger at, NSRange* range) -> id {
        NSUInteger pos = 0;
        for (const Run& r : ax(self)->runs) {
            if (at < pos + r.length) {
                if (range) *range = {pos, r.length};
                return r.attrs ? r.attrs : autorelease(dict_new(false));
            }
            pos += r.length;
        }
        if (range) *range = {at, 0};
        return nullptr;
    });
    def(AT, "length", +[](id self, SEL) -> NSUInteger { return text_of(self).size(); });
    def(AT, "attribute:atIndex:effectiveRange:", +[](id self, SEL, id name, NSUInteger at, NSRange* range) -> id {
        id d = attributes_at(self, at, range);
        return d && name ? dict_get(d, name) : nullptr;
    });
    def(AT, "attribute:atIndex:longestEffectiveRange:inRange:", +[](id self, SEL, id name, NSUInteger at, NSRange* range, NSRange within) -> id {
        return value_at(self, name, at, range, within);
    });
    def(AT, "attributesAtIndex:longestEffectiveRange:inRange:", +[](id self, SEL, NSUInteger at, NSRange* range, NSRange within) -> id {
        return value_at(self, nullptr, at, range, within);
    });
    def(AT, "attributedSubstringFromRange:", +[](id self, SEL, NSRange range) -> id {
        id out = alloc(class_named("NSAttributedString"));
        AttributedExt* e = ax(out);
        const std::u16string s = text_of(self);
        const NSRange r = clip(range, s.size());
        e->chars = s.substr(r.location, r.length);
        each_run(self, r, [&](id attrs, NSRange part) { e->runs.push_back({part.length, retain(attrs)}); return true; });
        return autorelease(out);
    });
    def(AT, "enumerateAttribute:inRange:options:usingBlock:", +[](id self, SEL, id name, NSRange r, NSUInteger options, id block) {
        if (block && name) enumerate(self, name, r, options, block);
    });
    def(AT, "enumerateAttributesInRange:options:usingBlock:", +[](id self, SEL, NSRange r, NSUInteger options, id block) {
        if (block) enumerate(self, nullptr, r, options, block);
    });
    def(AT, "isEqualToAttributedString:", +[](id self, SEL, id other) -> bool {
        if (self == other) return true;
        if (!other || text_of(self) != text_of(other)) return false;
        bool equal = true;
        each_run(self, {0, NSNotFound}, [&](id attrs, NSRange r) {
            each_run(other, r, [&](id theirs, NSRange) { return equal = same(attrs, theirs); });
            return equal;
        });
        return equal;
    });
    def(AT, "isEqual:", +[](id self, SEL, id other) -> bool {
        return self == other || (is_kind(other, "NSAttributedString") && send<bool>(self, "isEqualToAttributedString:", other));
    });
    def(AT, "hash", +[](id self, SEL) -> NSUInteger { return std::hash<std::u16string>()(text_of(self)) & 0x7fffffff; });
    def(AT, "description", +[](id self, SEL) -> id {
        std::string out;
        const std::u16string s = text_of(self);
        each_run(self, {0, s.size()}, [&](id attrs, NSRange r) { out += to8(s.substr(r.location, r.length)) + describe(attrs); return true; });
        return str(out);
    });
    def(AT, "copyWithZone:", +[](id self, SEL, void*) -> id {
        return send(alloc(class_named("NSAttributedString")), "initWithAttributedString:", self);
    });
    def(AT, "mutableCopyWithZone:", +[](id self, SEL, void*) -> id {
        return send(alloc(class_named("NSMutableAttributedString")), "initWithAttributedString:", self);
    });
    def(AT, "size", +[](id self, SEL) -> CGSize { return bounding(self, {0, 0}, 0).size; });
    def(AT, "boundingRectWithSize:options:context:", +[](id self, SEL, CGSize max, NSUInteger options, id) -> CGRect {
        return bounding(self, max, options & 1 ? 0 : 1);               // NSStringDrawingUsesLineFragmentOrigin
    });
    def(AT, "drawAtPoint:", +[](id self, SEL, CGPoint p) {
        if (id ctx = uigraphics_current()) text_frame_draw(ctx, text_frame(self, 0, 0, 0), p, {0, NSNotFound});
    });
    def(AT, "drawInRect:", +[](id self, SEL, CGRect r) {
        if (id ctx = uigraphics_current()) text_frame_draw(ctx, text_frame(self, r.size.width, 0, 0), r.origin, {0, NSNotFound});
    });
    def(AT, "drawWithRect:options:context:", +[](id self, SEL, CGRect r, NSUInteger options, id) {
        id ctx = uigraphics_current();
        if (!ctx) return;
        const TextFrame f = text_frame(self, r.size.width, 0, options & 1 ? 0 : 1);
        if (!(options & 1) && !f.lines.empty()) r.origin.y -= f.lines[0].baseline;   // the origin is the baseline
        text_frame_draw(ctx, f, r.origin, {0, NSNotFound});
    });

    def(MA, "replaceCharactersInRange:withString:", +[](id self, SEL, NSRange range, id s) {
        AttributedExt* e = ax(self);
        const NSRange r = clip(range, e->chars.size());
        const std::u16string text = s ? u16(s) : std::u16string();
        const size_t from = split(e, r.location), to = split(e, r.location + r.length);
        // new characters take the attributes of the first one replaced, or else of the one before
        id attrs = r.length ? e->runs[from].attrs : from ? e->runs[from - 1].attrs : from < e->runs.size() ? e->runs[from].attrs : nullptr;
        retain(attrs);
        drop_runs(e, from, to);
        e->runs.insert(e->runs.begin() + static_cast<std::ptrdiff_t>(from), Run{text.size(), attrs});
        e->chars.replace(r.location, r.length, text);
        join(e);
    });
    def(MA, "setAttributes:range:", +[](id self, SEL, id attrs, NSRange range) {
        AttributedExt* e = ax(self);
        const NSRange r = clip(range, e->chars.size());
        if (!r.length) return;
        const size_t from = split(e, r.location), to = split(e, r.location + r.length);
        id copy = attrs ? send(attrs, "copy") : nullptr;
        drop_runs(e, from, to);
        e->runs.insert(e->runs.begin() + static_cast<std::ptrdiff_t>(from), Run{r.length, copy});
        join(e);
    });
    def(MA, "addAttribute:value:range:", +[](id self, SEL, id key, id value, NSRange r) {
        if (key && value) edit_attributes(self, r, [&](id d) { dict_set(d, key, value); });
    });
    def(MA, "addAttributes:range:", +[](id self, SEL, id more, NSRange r) {
        if (more) edit_attributes(self, r, [&](id d) { send<void>(d, "addEntriesFromDictionary:", more); });
    });
    def(MA, "removeAttribute:range:", +[](id self, SEL, id key, NSRange r) {
        if (key) edit_attributes(self, r, [&](id d) { send<void>(d, "removeObjectForKey:", key); });
    });
    def(MA, "replaceCharactersInRange:withAttributedString:", +[](id self, SEL, NSRange r, id s) { insert_string(self, r, s); });
    def(MA, "insertAttributedString:atIndex:", +[](id self, SEL, id s, NSUInteger at) { insert_string(self, {at, 0}, s); });
    def(MA, "appendAttributedString:", +[](id self, SEL, id s) { insert_string(self, {send<NSUInteger>(self, "length"), 0}, s); });
    def(MA, "setAttributedString:", +[](id self, SEL, id s) { insert_string(self, {0, send<NSUInteger>(self, "length")}, s); });
    def(MA, "deleteCharactersInRange:", +[](id self, SEL, NSRange r) { send<void>(self, "replaceCharactersInRange:withString:", r, str16(u"")); });
    for (const char* s : {"beginEditing", "endEditing"}) def(MA, s, +[](id, SEL) {});
    def(MA, "fixAttributesInRange:", +[](id, SEL, NSRange) {});
}

}  // namespace app
