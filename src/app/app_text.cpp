// TextKit: NSTextStorage, NSLayoutManager, NSTextContainer, NSTextAttachment, and UITextView on top of them.
//
// A glyph is a UTF-16 unit of the text: the font engine draws characters one by one, without shaping, so glyph and
// character indexes are the same and a CGGlyph is the character's code.
#include "app_text.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "app_view.hpp"

namespace app {
void* block_invoke_ptr(id b);
void init_attributed_strings();

namespace {

struct StorageExt : Ext {
    id delegate = nullptr;            // weak
    std::vector<id> managers;
    int depth = 0;                    // open beginEditing calls
    NSUInteger mask = 0;              // NSTextStorageEditedAttributes 1, NSTextStorageEditedCharacters 2
    NSRange range{NSNotFound, 0};
    NSInteger delta = 0;
    ~StorageExt() override;
};
struct ManagerExt : Ext {
    id storage = nullptr, delegate = nullptr;   // weak
    std::vector<id> containers;
    bool dirty = true;
    TextFrame frame;
    // What was last laid out. Asking the storage is expensive when the app subclasses it, so after an edit only the
    // edited range is read again. `edited` is that range in the storage; `delta` is how much longer it became.
    id text = nullptr;
    NSRange edited{NSNotFound, 0};
    NSInteger delta = 0;
    ~ManagerExt() override;
};
struct ContainerExt : Ext {
    CGSize size{0, 0};
    double padding = 5;
    long most = 0, line_break = 0;
    bool tracks_width = false, tracks_height = false;
    id manager = nullptr, view = nullptr;       // weak
    id exclusion = nullptr;
    ~ContainerExt() override { release(exclusion); }
};
struct TextViewExt : Ext {
    id container = nullptr, manager = nullptr, storage = nullptr;   // the last two only when the view made them
    id font = nullptr, color = nullptr;
    Insets inset{8, 0, 8, 0};
    long align = 4;
    bool editable = true, selectable = true;
    ~TextViewExt() override { release(container); release(manager); release(storage); release(font); release(color); }
};

StorageExt* stx(id s) {
    static const char key = 0;
    return s && has_header(s) ? static_cast<StorageExt*>(ext_side(s, &key, +[]() -> Ext* { return new StorageExt(); })) : nullptr;
}
ManagerExt* lmx(id m) { return ext_get<ManagerExt>(m); }
ContainerExt* ctn(id c) { return ext_get<ContainerExt>(c); }
StorageExt::~StorageExt() {
    for (id m : managers) { if (ManagerExt* e = lmx(m)) e->storage = nullptr; release(m); }
}
ManagerExt::~ManagerExt() {
    release(text);
    for (id c : containers) { if (ContainerExt* e = ctn(c)) e->manager = nullptr; release(c); }
}

void forget_text(ManagerExt* e) {
    release(e->text);
    e->text = nullptr;
    e->edited = {NSNotFound, 0};
    e->delta = 0;
}
void note_edit(ManagerExt* e, NSRange r, NSInteger delta) {
    if (e->edited.location != NSNotFound) {
        const NSUInteger from = std::min(e->edited.location, r.location);
        const NSInteger end = static_cast<NSInteger>(std::max<NSUInteger>(e->edited.location + e->edited.length, static_cast<NSUInteger>(static_cast<NSInteger>(r.location + r.length) - delta))) + delta;
        r = {from, static_cast<NSUInteger>(end) - from};
    }
    e->edited = r;
    e->delta += delta;
}
id current_text(ManagerExt* e) {
    const auto n = static_cast<NSInteger>(send<NSUInteger>(e->storage, "length"));
    if (e->text) {
        const NSInteger old = static_cast<NSInteger>(send<NSUInteger>(e->text, "length"));
        const NSRange r = e->edited;
        const NSInteger replaced = static_cast<NSInteger>(r.length) - e->delta;
        if (old + e->delta != n) forget_text(e);
        else if (r.location != NSNotFound) {
            if (replaced < 0 || static_cast<NSInteger>(r.location) + replaced > old || static_cast<NSInteger>(r.location + r.length) > n) forget_text(e);
            else send<void>(e->text, "replaceCharactersInRange:withAttributedString:", NSRange{r.location, static_cast<NSUInteger>(replaced)}, send(e->storage, "attributedSubstringFromRange:", r));
        }
    }
    if (!e->text) e->text = send(alloc(class_named("NSMutableAttributedString")), "initWithAttributedString:", e->storage);
    e->edited = {NSNotFound, 0};
    e->delta = 0;
    return e->text;
}

const TextFrame& laid_out(id manager) {
    ManagerExt* e = lmx(manager);
    if (!e->dirty) return e->frame;
    const ContainerExt* c = e->containers.empty() ? nullptr : ctn(e->containers.front());
    e->dirty = false;
    e->frame = e->storage ? text_frame(current_text(e), c ? c->size.width : 0, c ? c->padding : 5, c ? c->most : 0) : TextFrame{};
    return e->frame;
}
void invalidate(id manager) {
    ManagerExt* e = lmx(manager);
    e->dirty = true;
    for (id c : e->containers) if (id v = ctn(c)->view) { send<void>(v, "setNeedsDisplay"); send<void>(v, "setNeedsLayout"); }
}
NSUInteger glyph_count(id manager) { id s = lmx(manager)->storage; return s ? send<NSUInteger>(s, "length") : 0; }
const TextFragment* line_at(const TextFrame& f, NSUInteger glyph) {
    for (const TextFragment& l : f.lines) if (glyph < l.start + l.length) return &l;
    return f.lines.empty() ? nullptr : &f.lines.back();
}
CGRect join(CGRect a, CGRect b) {
    if (a.size.width <= 0 && a.size.height <= 0) return b;
    const double x = std::min(a.origin.x, b.origin.x), y = std::min(a.origin.y, b.origin.y);
    return {{x, y}, {std::max(a.origin.x + a.size.width, b.origin.x + b.size.width) - x, std::max(a.origin.y + a.size.height, b.origin.y + b.size.height) - y}};
}

// Where the glyph under `p` is, and how far across it.
NSUInteger glyph_near(const TextFrame& f, CGPoint p, double* fraction) {
    if (fraction) *fraction = 0;
    if (f.lines.empty()) return 0;
    const TextFragment* l = &f.lines.back();
    for (const TextFragment& k : f.lines) if (p.y < k.rect.origin.y + k.rect.size.height) { l = &k; break; }
    for (NSUInteger i = 0; i < l->length; ++i) {
        if (p.x >= l->x[i + 1] && i + 1 < l->length) continue;
        const double w = l->x[i + 1] - l->x[i];
        if (fraction) *fraction = w > 0 ? std::clamp((p.x - l->x[i]) / w, 0.0, 1.0) : 0;
        return l->start + i;
    }
    return l->start;
}

// NSInteger and NSUInteger arrays have 32-bit elements in armv7 code.
void put_word(void* array, NSUInteger i, NSUInteger v) {
    if (armv7bridge::send_words) static_cast<uint32_t*>(array)[i] = static_cast<uint32_t>(v);
    else static_cast<uint64_t*>(array)[i] = v;
}
NSUInteger glyphs_in(id manager, NSRange r, uint16_t* glyphs, void* properties, void* characters, uint8_t* levels) {
    id s = lmx(manager)->storage;
    const std::u16string text = s ? u16(send(s, "string")) : std::u16string();
    NSUInteger n = 0;
    for (NSUInteger i = r.location; i < r.location + r.length && i < text.size(); ++i, ++n) {
        const char16_t c = text[i];
        if (glyphs) glyphs[n] = c;
        // NSGlyphPropertyControlCharacter, NSGlyphPropertyElastic
        if (properties) put_word(properties, n, c < 0x20 ? 2 : c == ' ' ? 4 : 0);
        if (characters) put_word(characters, n, i);
        if (levels) levels[n] = 0;
    }
    return n;
}

// ---- UITextView ----
TextViewExt* tvx(id v) {
    id& holder = view_find(v)->props["#text"];
    if (!holder) holder = alloc(class_named("_UITextState"));
    return ext_get<TextViewExt>(holder);
}
id text_container(id v) {
    TextViewExt* e = tvx(v);
    if (e->container) return e->container;
    e->storage = send(alloc(class_named("NSTextStorage")), "init");
    e->manager = send(alloc(class_named("NSLayoutManager")), "init");
    e->container = send(alloc(class_named("NSTextContainer")), "initWithSize:", CGSize{0, 0});
    ContainerExt* c = ctn(e->container);
    c->tracks_width = true;
    c->view = v;
    send<void>(e->storage, "addLayoutManager:", e->manager);
    send<void>(e->manager, "addTextContainer:", e->container);
    return e->container;
}
id text_manager(id v) { return ctn(text_container(v))->manager; }
id text_storage(id v) { id m = text_manager(v); return m ? lmx(m)->storage : nullptr; }
void use_container(id v, id container) {
    TextViewExt* e = tvx(v);
    retain(container);
    if (e->container) ctn(e->container)->view = nullptr;
    release(e->container);
    e->container = container;
    if (container) ctn(container)->view = v;
}
void track_width(id v, double width) {
    const TextViewExt* e = tvx(v);
    ContainerExt* c = ctn(text_container(v));
    const double w = std::max(0.0, width - e->inset.left - e->inset.right);
    if (!c->tracks_width || c->size.width == w) return;
    c->size.width = w;
    if (c->manager) lmx(c->manager)->dirty = true;
}
CGSize text_view_fit(id v, double width) {
    const TextViewExt* e = tvx(v);
    track_width(v, width);
    id m = text_manager(v);
    const CGRect used = m ? laid_out(m).used : CGRect{};
    return {used.size.width + e->inset.left + e->inset.right, used.size.height + e->inset.top + e->inset.bottom};
}
id text_view_attributes(id v) {
    const TextViewExt* e = tvx(v);
    id d = autorelease(dict_new(true));
    dict_set(d, "NSFont", e->font ? e->font : send_cls(class_named("UIFont"), "systemFontOfSize:", 12.0));
    if (e->color) dict_set(d, "NSColor", e->color);
    if (e->align != 4) {
        id p = autorelease(alloc(class_named("NSMutableParagraphStyle")));
        send<void>(p, "setAlignment:", e->align);
        dict_set(d, "NSParagraphStyle", p);
    }
    return d;
}
void restyle(id v) {
    id s = text_storage(v);
    const NSUInteger n = s ? send<NSUInteger>(s, "length") : 0;
    if (n) send<void>(s, "addAttributes:range:", text_view_attributes(v), NSRange{0, n});
}

void init_text_view() {
    def_class("_UITextState", "NSObject");
    Class TV = def_class("UITextView", "UIScrollView");
    def(TV, "initWithFrame:textContainer:", +[](id self, SEL, CGRect frame, id container) -> id {
        self = send(self, "initWithFrame:", frame);
        if (self && container) use_container(self, container);
        return self;
    });
    def(TV, "initReadonlyAndUnselectableWithFrame:textContainer:", +[](id self, SEL, CGRect frame, id container) -> id {
        self = send(self, "initWithFrame:textContainer:", frame, container);
        if (self) tvx(self)->editable = tvx(self)->selectable = false;
        return self;
    });
    def(TV, "textContainer", +[](id self, SEL) -> id { return text_container(self); });
    def(TV, "setTextContainer:", +[](id self, SEL, id c) { use_container(self, c); });
    def(TV, "layoutManager", +[](id self, SEL) -> id { return text_manager(self); });
    def(TV, "textStorage", +[](id self, SEL) -> id { return text_storage(self); });
    def(TV, "textContainerInset", +[](id self, SEL) -> Insets { return tvx(self)->inset; });
    def(TV, "setTextContainerInset:", +[](id self, SEL, Insets i) {
        tvx(self)->inset = i;
        send<void>(self, "setNeedsDisplay");
        send<void>(self, "setNeedsLayout");
    });
    def(TV, "text", +[](id self, SEL) -> id { id s = text_storage(self); return s ? send(s, "string") : str(""); });
    def(TV, "setText:", +[](id self, SEL, id t) {
        if (id s = text_storage(self)) send<void>(s, "setAttributedString:", attributed_string(t ? u16(t) : std::u16string(), text_view_attributes(self)));
    });
    def(TV, "attributedText", +[](id self, SEL) -> id { id s = text_storage(self); return s ? autorelease(send(s, "copy")) : nullptr; });
    def(TV, "setAttributedText:", +[](id self, SEL, id t) {
        if (id s = text_storage(self)) send<void>(s, "setAttributedString:", t ? t : attributed_string(u"", nullptr));
    });
    def(TV, "font", +[](id self, SEL) -> id { return tvx(self)->font; });
    def(TV, "setFont:", +[](id self, SEL, id f) { id old = tvx(self)->font; tvx(self)->font = retain(f); release(old); restyle(self); });
    def(TV, "textColor", +[](id self, SEL) -> id { return tvx(self)->color; });
    def(TV, "setTextColor:", +[](id self, SEL, id c) { id old = tvx(self)->color; tvx(self)->color = retain(c); release(old); restyle(self); });
    def(TV, "textAlignment", +[](id self, SEL) -> long { return tvx(self)->align; });
    def(TV, "setTextAlignment:", +[](id self, SEL, long a) { tvx(self)->align = a; restyle(self); });
#define TEXT_FLAG(GET, SET, FIELD)                                              \
    def(TV, GET, +[](id self, SEL) -> bool { return tvx(self)->FIELD; });       \
    def(TV, SET, +[](id self, SEL, bool b) { tvx(self)->FIELD = b; });
    TEXT_FLAG("isEditable", "setEditable:", editable)
    TEXT_FLAG("isSelectable", "setSelectable:", selectable)
#undef TEXT_FLAG
    for (const char* s : {"setDataDetectorTypes:", "setSelectedRange:"}) def(TV, s, +[](id, SEL, long) {});
    def(TV, "sizeThatFits:", +[](id self, SEL, CGSize max) -> CGSize {
        const double shown = view_find(self)->bounds.size.width;
        const CGSize z = text_view_fit(self, max.width > 0 ? max.width : 1e7);
        track_width(self, shown);
        return z;
    });
    def(TV, "layoutSubviews", +[](id self, SEL) {
        send_super(self, class_named("UITextView"), "layoutSubviews");
        ViewExt* e = view_find(self);
        e->content = {e->bounds.size.width, text_view_fit(self, e->bounds.size.width).height};
    });
    def(TV, "setContentOffset:", +[](id self, SEL, CGPoint p) { scroll_set_offset(self, p, false); send<void>(self, "setNeedsDisplay"); });
    def(TV, "drawRect:", +[](id self, SEL, CGRect) {
        id m = text_manager(self);
        if (!m) return;
        const ViewExt* v = view_find(self);
        track_width(self, v->bounds.size.width);
        const Insets inset = tvx(self)->inset;
        const CGPoint at{inset.left - v->bounds.origin.x, inset.top - v->bounds.origin.y};
        const NSRange all{0, glyph_count(m)};
        send<void>(m, "drawBackgroundForGlyphRange:atPoint:", all, at);
        send<void>(m, "drawGlyphsForGlyphRange:atPoint:", all, at);
    });
}

void init_containers() {
    Class TC = def_class("NSTextContainer", "NSObject");
    def(TC, "initWithSize:", +[](id self, SEL, CGSize size) -> id { ctn(self)->size = size; return self; });
    def(TC, "initWithCoder:", +[](id self, SEL, id) -> id { return self; });
    def(TC, "size", +[](id self, SEL) -> CGSize { return ctn(self)->size; });
    static auto changed = [](id self) { if (id m = ctn(self)->manager) send<void>(m, "textContainerChangedGeometry:", self); };
    def(TC, "setSize:", +[](id self, SEL, CGSize size) {
        ContainerExt* e = ctn(self);
        if (e->size.width == size.width && e->size.height == size.height) return;
        e->size = size;
        changed(self);
    });
    def(TC, "lineFragmentPadding", +[](id self, SEL) -> double { return ctn(self)->padding; });
    def(TC, "setLineFragmentPadding:", +[](id self, SEL, double v) { ctn(self)->padding = v; changed(self); });
    def(TC, "maximumNumberOfLines", +[](id self, SEL) -> NSUInteger { return static_cast<NSUInteger>(ctn(self)->most); });
    def(TC, "setMaximumNumberOfLines:", +[](id self, SEL, NSUInteger n) { ctn(self)->most = static_cast<long>(n); changed(self); });
    def(TC, "lineBreakMode", +[](id self, SEL) -> long { return ctn(self)->line_break; });
    def(TC, "setLineBreakMode:", +[](id self, SEL, long v) { ctn(self)->line_break = v; });
    def(TC, "exclusionPaths", +[](id self, SEL) -> id { return ctn(self)->exclusion ? ctn(self)->exclusion : arr({}); });
    def(TC, "setExclusionPaths:", +[](id self, SEL, id a) { ContainerExt* e = ctn(self); retain(a); release(e->exclusion); e->exclusion = a; });
    def(TC, "layoutManager", +[](id self, SEL) -> id { return ctn(self)->manager; });
    def(TC, "setLayoutManager:", +[](id self, SEL, id m) { ctn(self)->manager = m; });
    def(TC, "widthTracksTextView", +[](id self, SEL) -> bool { return ctn(self)->tracks_width; });
    def(TC, "heightTracksTextView", +[](id self, SEL) -> bool { return ctn(self)->tracks_height; });
    def(TC, "setWidthTracksTextView:", +[](id self, SEL, bool b) { ctn(self)->tracks_width = b; });
    def(TC, "setHeightTracksTextView:", +[](id self, SEL, bool b) { ctn(self)->tracks_height = b; });
    def(TC, "textView", +[](id self, SEL) -> id { return ctn(self)->view; });
    def(TC, "setTextView:", +[](id self, SEL, id v) { ctn(self)->view = v; });
}

void init_managers() {
    Class LM = def_class("NSLayoutManager", "NSObject");
    def(LM, "initWithCoder:", +[](id self, SEL, id) -> id { return self; });
    def(LM, "textStorage", +[](id self, SEL) -> id { return lmx(self)->storage; });
    def(LM, "setTextStorage:", +[](id self, SEL, id s) { lmx(self)->storage = s; forget_text(lmx(self)); invalidate(self); });
    def(LM, "insertTextContainer:atIndex:", +[](id self, SEL, id c, NSUInteger index) {
        ManagerExt* e = lmx(self);
        if (!c || std::find(e->containers.begin(), e->containers.end(), c) != e->containers.end()) return;
        e->containers.insert(e->containers.begin() + static_cast<std::ptrdiff_t>(std::min<NSUInteger>(index, e->containers.size())), retain(c));
        send<void>(c, "setLayoutManager:", self);
        invalidate(self);
    });
    def(LM, "addTextContainer:", +[](id self, SEL, id c) { send<void>(self, "insertTextContainer:atIndex:", c, static_cast<NSUInteger>(lmx(self)->containers.size())); });
    def(LM, "removeTextContainerAtIndex:", +[](id self, SEL, NSUInteger index) {
        ManagerExt* e = lmx(self);
        if (index >= e->containers.size()) return;
        id c = e->containers[index];
        e->containers.erase(e->containers.begin() + static_cast<std::ptrdiff_t>(index));
        send<void>(c, "setLayoutManager:", static_cast<id>(nullptr));
        release(c);
        e->dirty = true;
    });
    def(LM, "textContainers", +[](id self, SEL) -> id { return arr(lmx(self)->containers); });
    for (const char* s : {"textContainerChangedGeometry:", "textContainerChangedTextView:"}) def(LM, s, +[](id self, SEL, id) { invalidate(self); });
    def(LM, "processEditingForTextStorage:edited:range:changeInLength:invalidatedRange:",
        +[](id self, SEL, id, NSUInteger, NSRange r, NSInteger delta, NSRange) { note_edit(lmx(self), r, delta); invalidate(self); });
    for (const char* s : {"invalidateDisplayForCharacterRange:", "invalidateDisplayForGlyphRange:"}) def(LM, s, +[](id self, SEL, NSRange) { invalidate(self); });
    def(LM, "invalidateLayoutForCharacterRange:actualCharacterRange:", +[](id self, SEL, NSRange r, NSRange* actual) { if (actual) *actual = r; invalidate(self); });
    def(LM, "invalidateGlyphsForCharacterRange:changeInLength:actualCharacterRange:", +[](id self, SEL, NSRange r, NSInteger, NSRange* actual) { if (actual) *actual = r; invalidate(self); });
    def(LM, "ensureLayoutForTextContainer:", +[](id self, SEL, id) { laid_out(self); });
    def(LM, "ensureLayoutForBoundingRect:inTextContainer:", +[](id self, SEL, CGRect, id) { laid_out(self); });
    for (const char* s : {"ensureLayoutForCharacterRange:", "ensureLayoutForGlyphRange:", "ensureGlyphsForCharacterRange:", "ensureGlyphsForGlyphRange:"})
        def(LM, s, +[](id self, SEL, NSRange) { laid_out(self); });

    def(LM, "numberOfGlyphs", +[](id self, SEL) -> NSUInteger { return glyph_count(self); });
    def(LM, "isValidGlyphIndex:", +[](id self, SEL, NSUInteger i) -> bool { return i < glyph_count(self); });
    for (const char* s : {"characterIndexForGlyphAtIndex:", "glyphIndexForCharacterAtIndex:"}) def(LM, s, +[](id, SEL, NSUInteger i) -> NSUInteger { return i; });
    for (const char* s : {"glyphRangeForCharacterRange:actualCharacterRange:", "characterRangeForGlyphRange:actualGlyphRange:"})
        def(LM, s, +[](id, SEL, NSRange r, NSRange* actual) -> NSRange { if (actual) *actual = r; return r; });
    def(LM, "glyphRangeForTextContainer:", +[](id self, SEL, id) -> NSRange {
        const TextFrame& f = laid_out(self);
        return {0, f.lines.empty() ? 0 : f.lines.back().start + f.lines.back().length};
    });
    for (const char* s : {"glyphRangeForBoundingRect:inTextContainer:", "glyphRangeForBoundingRectWithoutAdditionalLayout:inTextContainer:"})
        def(LM, s, +[](id self, SEL, CGRect r, id) -> NSRange {
            NSUInteger from = NSNotFound, to = 0;
            for (const TextFragment& l : laid_out(self).lines) {
                if (l.rect.origin.y + l.rect.size.height <= r.origin.y || l.rect.origin.y >= r.origin.y + r.size.height) continue;
                from = std::min(from, l.start);
                to = l.start + l.length;
            }
            return from == NSNotFound ? NSRange{0, 0} : NSRange{from, to - from};
        });
    for (const char* s : {"CGGlyphAtIndex:", "glyphAtIndex:"})
        def(LM, s, +[](id self, SEL, NSUInteger i) -> uint16_t { uint16_t g = 0; glyphs_in(self, {i, 1}, &g, nullptr, nullptr, nullptr); return g; });
    def(LM, "propertyForGlyphAtIndex:", +[](id self, SEL, NSUInteger i) -> long {
        uint16_t g = 0;
        glyphs_in(self, {i, 1}, &g, nullptr, nullptr, nullptr);
        return g < 0x20 ? 2 : g == ' ' ? 4 : 0;
    });
    def(LM, "getGlyphsInRange:glyphs:properties:characterIndexes:bidiLevels:",
        +[](id self, SEL, NSRange r, uint16_t* glyphs, void* properties, void* characters, uint8_t* levels) -> NSUInteger {
            return glyphs_in(self, r, glyphs, properties, characters, levels);
        });

    def(LM, "usedRectForTextContainer:", +[](id self, SEL, id) -> CGRect { return laid_out(self).used; });
    def(LM, "boundingRectForGlyphRange:inTextContainer:", +[](id self, SEL, NSRange r, id) -> CGRect {
        CGRect out{};
        for (const TextFragment& l : laid_out(self).lines) {
            const NSUInteger from = std::max(r.location, l.start), to = std::min(r.location + r.length, l.start + l.length);
            if (from < to) out = join(out, {{l.x[from - l.start], l.used.origin.y}, {l.x[to - l.start] - l.x[from - l.start], l.used.size.height}});
        }
        return out;
    });
    def(LM, "locationForGlyphAtIndex:", +[](id self, SEL, NSUInteger i) -> CGPoint {   // in its line fragment, on the baseline
        const TextFragment* l = line_at(laid_out(self), i);
        if (!l || i < l->start || i >= l->start + l->length) return {0, 0};
        return {l->x[i - l->start] - l->rect.origin.x, l->baseline - l->raise[i - l->start] - l->rect.origin.y};
    });
#define LINE_RECT(NAME, FIELD)                                                                                         \
    def(LM, NAME, +[](id self, SEL, NSUInteger glyph, NSRange* effective) -> CGRect {                                  \
        const TextFragment* l = line_at(laid_out(self), glyph);                                                        \
        if (effective) *effective = l ? NSRange{l->start, l->length} : NSRange{0, 0};                                  \
        return l ? l->FIELD : CGRect{};                                                                                \
    });
    LINE_RECT("lineFragmentRectForGlyphAtIndex:effectiveRange:", rect)
    LINE_RECT("lineFragmentUsedRectForGlyphAtIndex:effectiveRange:", used)
#undef LINE_RECT
    for (const char* s : {"extraLineFragmentRect", "extraLineFragmentUsedRect"}) def(LM, s, +[](id self, SEL) -> CGRect { return laid_out(self).extra; });
    def(LM, "extraLineFragmentTextContainer", +[](id self, SEL) -> id {
        const ManagerExt* e = lmx(self);
        return laid_out(self).extra.size.height > 0 && !e->containers.empty() ? e->containers.front() : nullptr;
    });
    for (const char* s : {"textContainerForGlyphAtIndex:effectiveRange:"})
        def(LM, s, +[](id self, SEL, NSUInteger, NSRange* effective) -> id {
            const ManagerExt* e = lmx(self);
            if (effective) *effective = {0, glyph_count(self)};
            return e->containers.empty() ? nullptr : e->containers.front();
        });
    def(LM, "enumerateLineFragmentsForGlyphRange:usingBlock:", +[](id self, SEL, NSRange r, id block) {
        if (!block) return;
        const ManagerExt* e = lmx(self);
        const TextFrame f = laid_out(self);                            // a copy: the block may change the text
        auto fn = reinterpret_cast<void (*)(id, CGRect, CGRect, id, NSRange, bool*)>(block_invoke_ptr(block));
        bool stop = false;
        for (const TextFragment& l : f.lines)
            if (!stop && l.start < r.location + r.length && l.start + l.length > r.location)
                fn(block, l.rect, l.used, e->containers.empty() ? nullptr : e->containers.front(), {l.start, l.length}, &stop);
    });
    for (const char* s : {"characterIndexForPoint:inTextContainer:fractionOfDistanceBetweenInsertionPoints:", "glyphIndexForPoint:inTextContainer:fractionOfDistanceThroughGlyph:"})
        def(LM, s, +[](id self, SEL, CGPoint p, id, double* fraction) -> NSUInteger { return glyph_near(laid_out(self), p, fraction); });
    def(LM, "glyphIndexForPoint:inTextContainer:", +[](id self, SEL, CGPoint p, id) -> NSUInteger { return glyph_near(laid_out(self), p, nullptr); });

    def(LM, "drawGlyphsForGlyphRange:atPoint:", +[](id self, SEL, NSRange r, CGPoint at) {
        if (id ctx = uigraphics_current()) text_frame_draw(ctx, laid_out(self), at, r);
    });
    def(LM, "drawBackgroundForGlyphRange:atPoint:", +[](id, SEL, NSRange, CGPoint) {});
    def(LM, "delegate", +[](id self, SEL) -> id { return lmx(self)->delegate; });
    def(LM, "setDelegate:", +[](id self, SEL, id d) { lmx(self)->delegate = d; });
    for (const char* s : {"setAllowsNonContiguousLayout:", "setUsesFontLeading:", "setShowsInvisibleCharacters:", "setShowsControlCharacters:"})
        def(LM, s, +[](id, SEL, bool) {});
    def(LM, "setHyphenationFactor:", +[](id, SEL, double) {});
}

void init_storage() {
    Class TS = def_class("NSTextStorage", "NSMutableAttributedString");
    def(TS, "initWithCoder:", +[](id self, SEL, id) -> id { return self; });
    def(TS, "addLayoutManager:", +[](id self, SEL, id m) {
        StorageExt* e = stx(self);
        if (!m || std::find(e->managers.begin(), e->managers.end(), m) != e->managers.end()) return;
        e->managers.push_back(retain(m));
        send<void>(m, "setTextStorage:", self);
    });
    def(TS, "removeLayoutManager:", +[](id self, SEL, id m) {
        StorageExt* e = stx(self);
        auto at = std::find(e->managers.begin(), e->managers.end(), m);
        if (at == e->managers.end()) return;
        e->managers.erase(at);
        send<void>(m, "setTextStorage:", static_cast<id>(nullptr));
        release(m);
    });
    def(TS, "layoutManagers", +[](id self, SEL) -> id { return arr(stx(self)->managers); });
    def(TS, "delegate", +[](id self, SEL) -> id { return stx(self)->delegate; });
    def(TS, "setDelegate:", +[](id self, SEL, id d) { stx(self)->delegate = d; });
    def(TS, "replaceCharactersInRange:withString:", +[](id self, SEL, NSRange r, id s) {
        send_super(self, class_named("NSTextStorage"), "replaceCharactersInRange:withString:", r, s);
        send<void>(self, "edited:range:changeInLength:", NSUInteger(2), r, static_cast<NSInteger>(s ? u16(s).size() : 0) - static_cast<NSInteger>(r.length));
    });
    def(TS, "setAttributes:range:", +[](id self, SEL, id attrs, NSRange r) {
        send_super(self, class_named("NSTextStorage"), "setAttributes:range:", attrs, r);
        send<void>(self, "edited:range:changeInLength:", NSUInteger(1), r, NSInteger(0));
    });
    def(TS, "beginEditing", +[](id self, SEL) { ++stx(self)->depth; });
    def(TS, "endEditing", +[](id self, SEL) {
        StorageExt* e = stx(self);
        if (e->depth > 0 && --e->depth == 0 && e->mask) send<void>(self, "processEditing");
    });
    // `r` is the range before the change; what is kept is the range it, and every edit since the last processing, now covers.
    def(TS, "edited:range:changeInLength:", +[](id self, SEL, NSUInteger mask, NSRange r, NSInteger delta) {
        StorageExt* e = stx(self);
        const NSUInteger end = r.location + r.length;
        if (!e->mask) {
            e->range = {r.location, static_cast<NSUInteger>(static_cast<NSInteger>(r.length) + delta)};
        } else {
            const NSUInteger from = std::min(e->range.location, r.location), to = std::max(e->range.location + e->range.length, end);
            e->range = {from, static_cast<NSUInteger>(static_cast<NSInteger>(to - from) + delta)};
        }
        e->mask |= mask;
        e->delta += delta;
        if (!e->depth) send<void>(self, "processEditing");
    });
    def(TS, "editedMask", +[](id self, SEL) -> NSUInteger { return stx(self)->mask; });
    def(TS, "editedRange", +[](id self, SEL) -> NSRange { return stx(self)->range; });
    def(TS, "changeInLength", +[](id self, SEL) -> NSInteger { return stx(self)->delta; });
    def(TS, "processEditing", +[](id self, SEL) {
        StorageExt* e = stx(self);
        auto tell = [&](const char* name) {
            if (e->delegate && responds(e->delegate, sel(name))) send<void>(e->delegate, name, self, e->mask, e->range, e->delta);
        };
        ++e->depth;                                                    // what the delegate changes belongs to this edit
        tell("textStorage:willProcessEditing:range:changeInLength:");
        send<void>(self, "fixAttributesInRange:", e->range);
        tell("textStorage:didProcessEditing:range:changeInLength:");
        --e->depth;
        const std::vector<id> managers = e->managers;
        for (id m : managers)
            send<void>(m, "processEditingForTextStorage:edited:range:changeInLength:invalidatedRange:", self, e->mask, e->range, e->delta, e->range);
        e->mask = 0;
        e->range = {NSNotFound, 0};
        e->delta = 0;
    });
    def(TS, "invalidateAttributesInRange:", +[](id self, SEL, NSRange r) { send<void>(self, "edited:range:changeInLength:", NSUInteger(1), r, NSInteger(0)); });
    for (const char* s : {"ensureAttributesAreFixedInRange:", "fixAttributesInRange:"}) def(TS, s, +[](id, SEL, NSRange) {});
    def(TS, "fixesAttributesLazily", +[](id, SEL) -> bool { return false; });
}

struct AttachmentExt : Ext {
    id image = nullptr, contents = nullptr, type = nullptr;
    CGRect bounds{};
    ~AttachmentExt() override { release(image); release(contents); release(type); }
};
struct DrawingExt : Ext { double scale = 1, least = 0; CGRect used{}; };

}  // namespace

void init_text() {
    init_containers();
    init_managers();
    init_storage();

    Class TA = def_class("NSTextAttachment", "NSObject");
    static auto att = [](id a) { return ext_get<AttachmentExt>(a); };
    static auto swap_in = [](id& slot, id v) { retain(v); release(slot); slot = v; };
    def(TA, "initWithData:ofType:", +[](id self, SEL, id data, id type) -> id { swap_in(att(self)->contents, data); swap_in(att(self)->type, type); return self; });
    def(TA, "image", +[](id self, SEL) -> id { return att(self)->image; });
    def(TA, "setImage:", +[](id self, SEL, id v) { swap_in(att(self)->image, v); });
    def(TA, "contents", +[](id self, SEL) -> id { return att(self)->contents; });
    def(TA, "setContents:", +[](id self, SEL, id v) { swap_in(att(self)->contents, v); });
    def(TA, "fileType", +[](id self, SEL) -> id { return att(self)->type; });
    def(TA, "bounds", +[](id self, SEL) -> CGRect { return att(self)->bounds; });
    def(TA, "setBounds:", +[](id self, SEL, CGRect r) { att(self)->bounds = r; });

    Class DC = def_class("NSStringDrawingContext", "NSObject");
    def(DC, "minimumScaleFactor", +[](id self, SEL) -> double { return ext_get<DrawingExt>(self)->least; });
    def(DC, "setMinimumScaleFactor:", +[](id self, SEL, double v) { ext_get<DrawingExt>(self)->least = v; });
    def(DC, "actualScaleFactor", +[](id self, SEL) -> double { return ext_get<DrawingExt>(self)->scale; });
    def(DC, "totalBounds", +[](id self, SEL) -> CGRect { return ext_get<DrawingExt>(self)->used; });
}

void init_text_views() { init_attributed_strings(); init_text_view(); }   // from init_uikit, once UIScrollView exists

}  // namespace app
