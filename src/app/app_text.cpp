// TextKit: NSTextStorage, NSLayoutManager, NSTextContainer, NSTextAttachment, NSStringDrawingContext.
//
// iOS apps that draw text with TextKit (UITextView, UILabel internals, any custom text editor) build this stack:
// a storage object owned by a layout manager, which lays glyphs into one or more containers and draws them into a
// CGContext. The framework classes are generic: the storage holds characters plus attributes, the layout manager
// breaks them into line fragments that fit a container's width, and drawing goes through CoreText (CTLine) so the
// existing font rasterizer, colour attributes and context transform are reused.
//
// Glyph index == character index here: the host text engine is a straight character rasterizer, not a shaper, so a
// one-to-one mapping is the honest model (it keeps ranges reported to the app consistent with what is drawn).
//
// This file also answers the armv7 bridge's struct-return questions. On armv7 a CGRect/CGPoint/CGSize is a
// homogeneous float aggregate returned in the VFP registers, an NSRange is returned through the sret pointer, and
// float getters use s0; a 64-bit host call cannot express any of that, so the selector is classified here and the
// value comes back as a word array the 32-bit interpreter can place in the right register file.
#include "app.hpp"

#include <cmath>
#include <cstring>

namespace app {

// Delivers the deferred TextKit notifications (see g_deferred_process); the loader calls it back at the outermost
// host->guest boundary through armv7bridge::flush_text_notifications.
void app_text_flush_notifications();
int app_text_scalar_reply(uint64_t receiver, const char* selector, uint64_t* out);


void* block_invoke_ptr(id b);   // app_runtime.cpp: a block's invoke pointer (guest code for guest blocks)

namespace {

// ---------------------------------------------------------------------------------------------
// Text storage
// ---------------------------------------------------------------------------------------------
struct StorageExt : Ext {
    std::u16string chars;
    id attrs = nullptr;   // one attribute run for the whole string (matches NSAttributedString here)
    id delegate = nullptr;
    std::vector<id> managers;   // weak: the manager owns its relationship, storage never retains it
    int edit_depth = 0;         // unbalanced `beginEditing`/`endEditing` nesting, as the framework counts it
    NSUInteger edited_mask = 0;
    NSRange edited_range{0, 0};
    NSInteger change_len = 0;
    ~StorageExt() override { release(attrs); }
};

// Storages whose `processEditing` is owed: queued by a mutation or a closing `endEditing`, flushed by the loader once
// the outermost host->guest send has returned (see the note above note_edit).
std::vector<id> g_deferred_process;
bool g_deferred_flushing = false;

struct ManagerExt : Ext {
    id storage = nullptr;   // weak
    id delegate = nullptr;
    std::vector<id> containers;
    bool dirty = true;
    struct Line {
        std::u16string text;
        NSUInteger start = 0;
        CGRect rect{};
        double ascent = 0, descent = 0, leading = 0;
    };
    std::vector<Line> lines;
    CGRect used{};
    double fontSize = 17;
    id color = nullptr;
    ~ManagerExt() override { release(color); }
};

struct ContainerExt : Ext {
    CGSize size{0, 0};
    double padding = 5;   // UIKit's default line fragment padding
    id manager = nullptr; // weak
};

struct TVExt : Ext {
    id container = nullptr;   // weak: the container's layout manager owns the storage
};

StorageExt* stx(id s) { return s && has_header(s) ? ext_get<StorageExt>(s) : nullptr; }

// The text container a UITextView keeps: created on first use, sized to the view's bounds like UIKit does.
id textview_container(id self) {
    TVExt* e = ext_get<TVExt>(self);
    if (!e->container) {
        const CGRect b = send<CGRect>(self, "bounds");
        e->container = send(send_cls(class_named("NSTextContainer"), "alloc"), "initWithSize:",
                            CGSize{b.size.width, b.size.height});
    }
    return e->container;
}
// A TextKit record is created by the framework the moment the guest allocates the object; the guest's own subclasses
// (Calculator.ExpressionLayoutManager) arrive through `addTextContainer:` before any of our selectors ran, so a plain
// lookup answered null and `e->containers` (offset 0x18) was dereferenced through it - the frame-hook fault at
// module+0x2d3ffc. Mint the record on first use: attach it to the object's Ext slot when that slot is free, otherwise
// keep it beside the foreign ext, the same shape as the controller side map in app_uikit.cpp.
template <class T>
static T* text_ext(id o) {
    if (!o || !has_header(o)) return nullptr;
    if (T* e = ext_as<T>(o)) return e;
    Ext*& slot = ext_slot(o);
    if (!slot) { T* e = new T(); slot = e; return e; }
    static std::unordered_map<id, T*> side;
    auto it = side.find(o);
    if (it != side.end()) return it->second;
    T* e = new T();
    side[o] = e;
    return e;
}
ManagerExt* lmx(id m) { return text_ext<ManagerExt>(m); }
ContainerExt* ctn(id c) { return text_ext<ContainerExt>(c); }

Class class_text(void) { return class_named("NSTextStorage"); }

id new_attr_string(const std::u16string& s, id attrs) {
    Class c = class_named("NSMutableAttributedString");
    if (!c) return nullptr;
    id str = send(send_cls(c, "alloc"), "initWithString:", str16(s));
    if (attrs && str) send<void>(str, "setAttributes:range:", attrs, NSRange{0, s.size()});
    return str;
}

// The attributes an attribute dictionary carries for the whole run: font size and foreground colour.
double font_size_of(id attrs) {
    if (!attrs) return 17;
    for (const char* key : {"NSFont", "NSFontAttributeName", "kCTFontAttributeName"}) {
        id f = dict_get(attrs, key);
        if (f) {
            const double pt = send<double>(f, "pointSize");
            if (pt > 0) return pt;
        }
    }
    return 17;
}

// Font size / colour for the whole storage: the first run's attributes, which is what a text engine uses when the
// app has not set per-range attributes (our NSAttributedString keeps one run anyway).
void storage_style(id storage, double& size, id& color) {
    size = 17;
    color = nullptr;
    StorageExt* e = stx(storage);
    if (!e) return;
    size = font_size_of(e->attrs);
    color = dict_get(e->attrs, "NSForegroundColorAttributeName");
    if (!color) color = dict_get(e->attrs, "NSColor");
}

// ---------------------------------------------------------------------------------------------
// Line breaking. Greedy word wrap at the container width, falling back to character wrap for a word that is wider
// than the line (a long number, which the calculator's display produces all the time).
// ---------------------------------------------------------------------------------------------
extern "C" int host_text_measure(const uint16_t*, int, float, float*, float*, float*, float*)
    __attribute__((weak));

double measure(const std::u16string& s, double size, double& ascent, double& descent, double& leading) {
    float w = 0, a = 0, d = 0, l = 0;
    if (host_text_measure && !s.empty() &&
        host_text_measure(reinterpret_cast<const uint16_t*>(s.data()), static_cast<int>(s.size()),
                          static_cast<float>(size), &w, &a, &d, &l)) {
        ascent = a;
        descent = d;
        leading = l;
        return w;
    }
    ascent = 0.8 * size;
    descent = 0.2 * size;
    leading = 0;
    return 0.55 * size * static_cast<double>(s.size());
}

void layout(ManagerExt* e) {
    if (!e || !e->dirty) return;
    e->dirty = false;
    e->lines.clear();
    e->used = CGRect{};
    std::u16string text;
    if (StorageExt* s = stx(e->storage)) {
        text = s->chars;
        storage_style(e->storage, e->fontSize, e->color);
    }
    double width = 320;
    double pad = 5;
    if (!e->containers.empty()) {
        if (ContainerExt* c = ctn(e->containers.front())) {
            pad = c->padding;
            if (c->size.width > 0) width = c->size.width - 2 * pad;
        }
    }
    if (width < 1) width = 1;
    double y = 0, maxw = 0, a0 = 0, d0 = 0, l0 = 0;
    size_t i = 0;
    while (i <= text.size()) {
        // one line: extend while the prefix still fits
        size_t end = text.size(), break_at = text.size();
        auto fits = [&](size_t n) {
            double a, d, l;
            return measure(text.substr(i, n - i), e->fontSize, a, d, l) <= width;
        };
        size_t lo = i, hi = text.size();
        while (lo < hi) {   // longest prefix of this paragraph that fits
            const size_t mid = lo + (hi - lo + 1) / 2;
            if (fits(mid)) lo = mid; else hi = mid - 1;
        }
        end = lo;
        break_at = end;
        if (end < text.size()) {
            // prefer breaking after the last space inside the prefix
            for (size_t k = end; k > i; --k)
                if (text[k - 1] == u' ') { break_at = k - 1; break; }
            if (break_at <= i) break_at = end;   // no space: character wrap
        }
        const size_t next = break_at < text.size() ? break_at + (text[break_at] == u' ' ? 1 : 0) : text.size();
        std::u16string piece = text.substr(i, break_at - i);
        double a, d, l;
        const double w = measure(piece, e->fontSize, a, d, l);
        if (e->lines.empty()) { a0 = a; d0 = d; l0 = l; }
        ManagerExt::Line line;
        line.text = piece;
        line.start = i;
        line.ascent = a;
        line.descent = d;
        line.leading = l;
        line.rect = CGRect{{pad, y}, {w, a + d + l}};
        e->lines.push_back(std::move(line));
        if (w > maxw) maxw = w;
        y += a + d + l;
        if (next <= i) break;
        i = next;
        if (i >= text.size()) break;
    }
    (void)a0; (void)d0; (void)l0;
    e->used = CGRect{{pad, 0}, {maxw, y}};
}

// ---------------------------------------------------------------------------------------------
// Drawing one line through CoreText: build a one-run attributed string, make a CTLine, draw it at a position.
// ---------------------------------------------------------------------------------------------
typedef id (*CreateLineFn)(id);
typedef void (*DrawLineFn)(id, id);
typedef void (*SetTextPosFn)(id, double, double);
typedef double (*TypoBoundsFn)(id, double*, double*, double*);

CreateLineFn create_line_fn() {
    static CreateLineFn f = reinterpret_cast<CreateLineFn>(resolve_symbol("_CTLineCreateWithAttributedString"));
    return f;
}
DrawLineFn draw_line_fn() {
    static DrawLineFn f = reinterpret_cast<DrawLineFn>(resolve_symbol("_CTLineDraw"));
    return f;
}
SetTextPosFn set_text_pos_fn() {
    static SetTextPosFn f = reinterpret_cast<SetTextPosFn>(resolve_symbol("_CGContextSetTextPosition"));
    return f;
}

void draw_text(id ctx, const std::u16string& text, double size, id color, CGPoint at) {
    if (!ctx || text.empty() || !create_line_fn() || !draw_line_fn()) return;
    id attrs = dict_new(false);
    if (id font = send_cls(class_named("UIFont"), "systemFontOfSize:", size)) {
        dict_set(attrs, "NSFont", font);
        dict_set(attrs, "NSFontAttributeName", font);
    }
    if (color) {
        dict_set(attrs, "NSForegroundColorAttributeName", color);
        dict_set(attrs, "NSColor", color);
    }
    id s = new_attr_string(text, attrs);
    if (!s) return;
    id line = create_line_fn()(s);
    if (line) {
        if (set_text_pos_fn()) set_text_pos_fn()(ctx, at.x, at.y);
        draw_line_fn()(line, ctx);
        release(line);
    }
    release(s);
    release(attrs);
}

}  // namespace

// -----------------------------------------------------------------------------------------------
// struct-return classification for the armv7 bridge.
// Values follow the Apple type encodings of the methods they name: {CGRect={CGPoint=dd}{CGSize=dd}} etc. Only the
// shapes a 64-bit host call cannot express are listed; anything else answers 0 and the loader keeps the plain path.
// -----------------------------------------------------------------------------------------------
// 7 and 8 are the mirror problem on the argument side: a message whose argument is a CGSize or a float carries it in
// s0/s1, so the host has to receive it as floats and answer with the receiver / nothing.
enum ValueShape { kShapeNone = 0, kShapeRect, kShapePoint, kShapeSize, kShapeTransform, kShapeRange, kShapeFloat,
                  kShapeSizeArg, kShapeFloatArg, kShapeRectArgId, kShapePointArgVoid, kShapeSizeArgVoid };

static ValueShape selector_shape(const char* name) {
    if (!name || !*name) return kShapeNone;
    const std::string s(name);
    // A composite return must be a *getter*: methods that take arguments and return composites are not classified
    // here unless their argument word count is known (sizeThatFits: below), because the loader only carries two
    // argument registers.
    static const char* const rects[] = {
        "frame", "bounds", "usedRectForTextContainer:", "lineFragmentUsedRectForGlyphAtIndex:effectiveRange:",
        "lineFragmentRectForGlyphAtIndex:effectiveRange:", "extraLineFragmentRect", "extraLineFragmentUsedRect",
        "contentInset", "alignmentRectForFrame:", "caretRectForPosition:", "firstRectForRange:", nullptr};
    static const char* const points[] = {"center", "contentOffset", "origin", "translationInView:", nullptr};
    static const char* const sizes[] = {"contentSize", "intrinsicContentSize", "sizeThatFits:", nullptr};
    for (const char* const* p = rects; *p; ++p) if (s == *p) return kShapeRect;
    for (const char* const* p = points; *p; ++p) if (s == *p) return kShapePoint;
    for (const char* const* p = sizes; *p; ++p) if (s == *p) return kShapeSize;
    if (s == "transform") return kShapeTransform;
    if (s == "glyphRangeForTextContainer:" || s == "glyphRangeForCharacterRange:actualCharacterRange:" ||
        s == "characterRangeForGlyphRange:actualGlyphRange:" || s == "rangeOfString:" ||
        s == "lineRangeForRange:")
        return kShapeRange;
    // CGFloat-returning getters the launch path reads straight out of r0/s0. Without them the 64-bit host call handed
    // back the word in x0, which is not the value: -[UIScreen scale] and -[UIFont pointSize] arrived as host pointers and
    // every keypad metric divided by zero (runs 144-148: `-nan` label frames).
    static const char* const floats[] = {
        "lineFragmentPadding", "hyphenationFactor", "alpha", "scale", "pointSize", "contentScaleFactor",
        "brightness", "shadowOpacity", "shadowRadius", "cornerRadius", "zPosition", "lineHeight",
        "minimumScaleFactor", "preferredMaxLayoutWidth", "spacing", "fontSize", nullptr};
    for (const char* const* p = floats; *p; ++p) if (s == *p) return kShapeFloat;
    if (s == "initWithSize:") return kShapeSizeArg;
    if (s == "setLineFragmentPadding:") return kShapeFloatArg;
    if (s == "initWithFrame:textContainer:" || s == "initReadonlyAndUnselectableWithFrame:textContainer:")
        return kShapeRectArgId;
    if (s == "setCenter:") return kShapePointArgVoid;
    if (s == "setTextContainerInset:") return kShapeSizeArgVoid;
    return kShapeNone;
}

int text_value_shape(const char* selector) { return static_cast<int>(selector_shape(selector)); }

// s0-s3 as a CGRect (four 32-bit floats, the armv7 CGFloat).
static CGRect rect_from(const uint64_t* args) {
    float f[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) {
        const uint32_t bits = static_cast<uint32_t>(args ? args[i] : 0);
        std::memcpy(&f[i], &bits, 4);
    }
    return CGRect{{f[0], f[1]}, {f[2], f[3]}};
}

static CGRect rect_from(const uint64_t* args);

// Answers one classified selector. `args` holds six guest words: s0-s3 (VFP argument registers, where armv7 puts
// CGRect/CGPoint/CGSize) followed by r2/r3 (the integer argument registers). Words are written in the order the register file needs them:
//   rect -> 4 floats, point/size -> 2 floats, transform -> 6 floats, range -> location,length, float -> 1 float.
int text_send_value(uint64_t receiver, uint64_t selector, int shape, const uint64_t* args, uint64_t* out, int max_words) {
    id obj = reinterpret_cast<id>(static_cast<uintptr_t>(receiver));
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(selector));
    if (!obj || !name || !out) return 0;
    auto put = [&](int i, double v) {
        if (i >= max_words) return;
        float f = static_cast<float>(v);
        uint32_t bits;
        std::memcpy(&bits, &f, 4);
        out[i] = bits;
    };
    switch (static_cast<ValueShape>(shape)) {
        case kShapeRect: {
            const CGRect r = send<CGRect>(obj, name);
            put(0, r.origin.x); put(1, r.origin.y); put(2, r.size.width); put(3, r.size.height);
            return 4;
        }
        case kShapePoint: {
            const CGPoint p = send<CGPoint>(obj, name);
            put(0, p.x); put(1, p.y);
            return 2;
        }
        case kShapeSize: {
            CGSize sz;
            if (std::strcmp(name, "sizeThatFits:") == 0) {
                // the argument is a CGSize: two 32-bit floats in the first two guest argument words
                float f[2];
                for (int i = 0; i < 2; ++i) {
                    const uint32_t bits = static_cast<uint32_t>(args ? args[i] : 0);
                    std::memcpy(&f[i], &bits, 4);
                }
                sz = send<CGSize>(obj, name, CGSize{f[0], f[1]});
            } else {
                sz = send<CGSize>(obj, name);
            }
            put(0, sz.width); put(1, sz.height);
            return 2;
        }
        case kShapeTransform: {
            const CGAffineTransform t = send<CGAffineTransform>(obj, name);
            put(0, t.a); put(1, t.b); put(2, t.c); put(3, t.d); put(4, t.tx); put(5, t.ty);
            return 6;
        }
        case kShapeRange: {
            const id a0 = reinterpret_cast<id>(static_cast<uintptr_t>(args ? args[4] : 0));
            NSRange r{0, 0};
            if (std::strcmp(name, "rangeOfString:") == 0) r = send<NSRange>(obj, name, a0);
            else if (std::strcmp(name, "glyphRangeForTextContainer:") == 0) r = send<NSRange>(obj, name, a0);
            else if (std::strcmp(name, "lineRangeForRange:") == 0) r = send<NSRange>(obj, name, NSRange{args ? args[4] : 0, args ? args[5] : 0});
            else r = send<NSRange>(obj, name, a0, static_cast<NSRange*>(nullptr));
            if (max_words >= 1) out[0] = r.location;
            if (max_words >= 2) out[1] = r.length;
            return 2;
        }
        case kShapeFloat: {
            const double v = send<double>(obj, name);
            put(0, v);
            return 1;
        }
        case kShapeSizeArg: {   // the CGSize argument arrived as two floats in s0/s1
            float f[2] = {0, 0};
            for (int i = 0; i < 2; ++i) {
                const uint32_t bits = static_cast<uint32_t>(args ? args[i] : 0);
                std::memcpy(&f[i], &bits, 4);
            }
            if (std::getenv("LOADER_ARMV7_GEOM"))
                log("TextKit %s: CGSize argument %.1f x %.1f", name, f[0], f[1]);
            const id r = send<id>(obj, name, CGSize{f[0], f[1]});
            if (max_words >= 1) out[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r ? r : obj));
            return 1;
        }
        case kShapeFloatArg: {  // the CGFloat argument arrived as a float in s0
            const uint32_t bits = static_cast<uint32_t>(args ? args[0] : 0);
            float f = 0;
            std::memcpy(&f, &bits, 4);
            send<void>(obj, name, static_cast<double>(f));
            return 0;
        }
        case kShapeRectArgId: {  // (CGRect, id) -> instancetype: the TextKit text-view initialisers
            const CGRect frame = rect_from(args);
            const id container = reinterpret_cast<id>(static_cast<uintptr_t>(args ? args[4] : 0));
            send<id>(obj, "initWithFrame:", frame);
            if (std::strcmp(name, "initReadonlyAndUnselectableWithFrame:textContainer:") == 0) {
                send<void>(obj, "setEditable:", false);
                send<void>(obj, "setSelectable:", false);
            }
            if (container) send<void>(obj, "setTextContainer:", container);
            if (max_words >= 1) out[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(obj));
            return 1;
        }
        case kShapeSizeArgVoid: {  // (CGSize) -> void, e.g. -[UITextView setTextContainerInset:]
            float f[2] = {0, 0};
            for (int i = 0; i < 2; ++i) {
                const uint32_t bits = static_cast<uint32_t>(args ? args[i] : 0);
                std::memcpy(&f[i], &bits, 4);
            }
            send<void>(obj, name, CGSize{f[0], f[1]});
            return 0;
        }
        case kShapePointArgVoid: {  // (CGPoint) -> void, e.g. -setCenter:
            float f[2] = {0, 0};
            for (int i = 0; i < 2; ++i) {
                const uint32_t bits = static_cast<uint32_t>(args ? args[i] : 0);
                std::memcpy(&f[i], &bits, 4);
            }
            send<void>(obj, name, CGPoint{f[0], f[1]});
            return 0;
        }
        default: return 0;
    }
}

// -----------------------------------------------------------------------------------------------
// Class definitions
// -----------------------------------------------------------------------------------------------
void init_text() {
    if (class_named("NSLayoutManager")) return;

    // ---- NSTextContainer ---------------------------------------------------------------------
    Class TC = def_class("NSTextContainer", "NSObject", sizeof(uintptr_t));
    def(TC, "initWithSize:", +[](id self, SEL, CGSize size) -> id {
        ctn(self)->size = size;
        return self;
    });
    def(TC, "initWithCoder:", +[](id self, SEL, id) -> id { return self; });
    def(TC, "init", +[](id self, SEL) -> id { return self; });
    def(TC, "size", +[](id self, SEL) -> CGSize { return ctn(self)->size; });
    def(TC, "setSize:", +[](id self, SEL, CGSize size) {
        ctn(self)->size = size;
        if (id m = ctn(self)->manager) send<void>(m, "textContainerChangedGeometry:", self);
    });
    def(TC, "lineFragmentPadding", +[](id self, SEL) -> double { return ctn(self)->padding; });
    def(TC, "setLineFragmentPadding:", +[](id self, SEL, double v) { ctn(self)->padding = v; });
    def(TC, "layoutManager", +[](id self, SEL) -> id { return ctn(self)->manager; });
    def(TC, "setLayoutManager:", +[](id self, SEL, id m) { ctn(self)->manager = m; });
    def(TC, "widthTracksTextView", +[](id, SEL) -> BOOL { return true; });
    def(TC, "heightTracksTextView", +[](id, SEL) -> BOOL { return false; });
    for (const char* s : {"setWidthTracksTextView:", "setHeightTracksTextView:", "setTextView:"}) def(TC, s, +[](id, SEL, BOOL) {});
    def(TC, "textView", +[](id, SEL) -> id { return nullptr; });

    // ---- NSLayoutManager ---------------------------------------------------------------------
    Class LM = def_class("NSLayoutManager", "NSObject", sizeof(uintptr_t));
    def(LM, "init", +[](id self, SEL) -> id { return self; });
    def(LM, "initWithCoder:", +[](id self, SEL, id) -> id { return self; });
    def(LM, "textStorage", +[](id self, SEL) -> id { return lmx(self)->storage; });
    def(LM, "setTextStorage:", +[](id self, SEL, id s) {
        ManagerExt* e = lmx(self);
        e->storage = s;
        e->dirty = true;
    });
    def(LM, "addTextContainer:", +[](id self, SEL, id c) {
        if (!c) return;
        ManagerExt* e = lmx(self);
        for (id x : e->containers) if (x == c) return;
        e->containers.push_back(c);
        if (ContainerExt* ce = ctn(c)) ce->manager = self;
        e->dirty = true;
    });
    def(LM, "insertTextContainer:atIndex:", +[](id self, SEL, id c, NSUInteger index) {
        if (!c) return;
        ManagerExt* e = lmx(self);
        if (index > e->containers.size()) index = e->containers.size();
        e->containers.insert(e->containers.begin() + index, c);
        if (ContainerExt* ce = ctn(c)) ce->manager = self;
        e->dirty = true;
    });
    def(LM, "removeTextContainerAtIndex:", +[](id self, SEL, NSUInteger index) {
        ManagerExt* e = lmx(self);
        if (index < e->containers.size()) e->containers.erase(e->containers.begin() + index);
        e->dirty = true;
    });
    def(LM, "textContainers", +[](id self, SEL) -> id {
        ManagerExt* e = lmx(self);
        return arr(e->containers);
    });
    def(LM, "setTextContainer:forGlyphRange:", +[](id self, SEL, id c, NSRange) {
        if (c) send<void>(self, "addTextContainer:", c);
    });
    def(LM, "textContainerChangedGeometry:", +[](id self, SEL, id) { lmx(self)->dirty = true; });
    def(LM, "textContainerChangedTextView:", +[](id self, SEL, id) { lmx(self)->dirty = true; });
    def(LM, "invalidateDisplayForCharacterRange:", +[](id self, SEL, NSRange) { lmx(self)->dirty = true; });
    def(LM, "invalidateLayoutForCharacterRange:actualCharacterRange:", +[](id self, SEL, NSRange, NSRange*) { lmx(self)->dirty = true; });
    def(LM, "ensureLayoutForTextContainer:", +[](id self, SEL, id) { layout(lmx(self)); });
    def(LM, "ensureLayoutForBoundingRect:inTextContainer:", +[](id self, SEL, CGRect, id) { layout(lmx(self)); });
    def(LM, "ensureLayoutForCharacterRange:", +[](id self, SEL, NSRange) { layout(lmx(self)); });
    def(LM, "usedRectForTextContainer:", +[](id self, SEL, id) -> CGRect {
        ManagerExt* e = lmx(self);
        layout(e);
        return e ? e->used : CGRect{};
    });
    def(LM, "numberOfGlyphs", +[](id self, SEL) -> NSUInteger {
        ManagerExt* e = lmx(self);
        return stx(e ? e->storage : nullptr) ? stx(e->storage)->chars.size() : 0;
    });
    def(LM, "glyphRangeForTextContainer:", +[](id self, SEL, id) -> NSRange {
        ManagerExt* e = lmx(self);
        layout(e);
        const NSUInteger n = stx(e ? e->storage : nullptr) ? stx(e->storage)->chars.size() : 0;
        return NSRange{0, n};
    });
    def(LM, "glyphRangeForCharacterRange:actualCharacterRange:", +[](id self, SEL, NSRange r, NSRange* actual) -> NSRange {
        if (actual) *actual = r;
        return r;
    });
    def(LM, "characterRangeForGlyphRange:actualGlyphRange:", +[](id self, SEL, NSRange r, NSRange* actual) -> NSRange {
        if (actual) *actual = r;
        return r;
    });
    def(LM, "characterIndexForGlyphAtIndex:", +[](id self, SEL, NSUInteger i) -> NSUInteger { return i; });
    def(LM, "glyphIndexForCharacterAtIndex:", +[](id self, SEL, NSUInteger i) -> NSUInteger { return i; });
    def(LM, "characterIndexForPoint:inTextContainer:fractionOfDistanceBetweenInsertionPoints:",
        +[](id self, SEL, CGPoint p, id, double* fraction) -> NSUInteger {
            ManagerExt* e = lmx(self);
            layout(e);
            if (fraction) *fraction = 0;
            if (!e) return 0;
            // the line whose vertical band holds p.y; horizontal position inside it is not a glyph metric here
            for (const ManagerExt::Line& l : e->lines)
                if (p.y >= l.rect.origin.y && p.y < l.rect.origin.y + l.rect.size.height) return l.start;
            return e->lines.empty() ? 0 : e->lines.back().start;
        });
    // Line fragments: what an editor asks for when it positions the caret or a selection.
    def(LM, "lineFragmentRectForGlyphAtIndex:effectiveRange:",
        +[](id self, SEL, NSUInteger glyph, NSRange* effective) -> CGRect {
            ManagerExt* e = lmx(self);
            layout(e);
            if (!e || e->lines.empty()) { if (effective) *effective = NSRange{0, 0}; return CGRect{}; }
            for (const ManagerExt::Line& l : e->lines) {
                const size_t end = l.start + l.text.size();
                if (glyph >= l.start && glyph <= end) {
                    if (effective) *effective = NSRange{l.start, l.text.size()};
                    return CGRect{{0, l.rect.origin.y}, {e->used.size.width + 10, l.rect.size.height}};
                }
            }
            const ManagerExt::Line& l = e->lines.back();
            if (effective) *effective = NSRange{l.start, l.text.size()};
            return CGRect{{0, l.rect.origin.y}, {e->used.size.width + 10, l.rect.size.height}};
        });
    def(LM, "lineFragmentUsedRectForGlyphAtIndex:effectiveRange:",
        +[](id self, SEL, NSUInteger glyph, NSRange* effective) -> CGRect {
            ManagerExt* e = lmx(self);
            layout(e);
            if (!e || e->lines.empty()) { if (effective) *effective = NSRange{0, 0}; return CGRect{}; }
            for (const ManagerExt::Line& l : e->lines) {
                if (glyph >= l.start && glyph <= l.start + l.text.size()) {
                    if (effective) *effective = NSRange{l.start, l.text.size()};
                    return l.rect;
                }
            }
            const ManagerExt::Line& l = e->lines.back();
            if (effective) *effective = NSRange{l.start, l.text.size()};
            return l.rect;
        });
    def(LM, "drawGlyphsForGlyphRange:atPoint:", +[](id self, SEL, NSRange range, CGPoint origin) {
        ManagerExt* e = lmx(self);
        layout(e);
        if (!e) return;
        id ctx = reinterpret_cast<id (*)(void)>(resolve_symbol("_UIGraphicsGetCurrentContext"))();
        if (!ctx) return;
        const NSUInteger end = range.location + range.length;
        for (const ManagerExt::Line& l : e->lines) {
            const size_t line_end = l.start + l.text.size();
            if (line_end < range.location || l.start > end) continue;
            draw_text(ctx, l.text, e->fontSize, e->color,
                      CGPoint{l.rect.origin.x + origin.x, origin.y + l.rect.origin.y + l.ascent});
        }
    });
    def(LM, "drawBackgroundForGlyphRange:atPoint:", +[](id, SEL, NSRange, CGPoint) {});
    def(LM, "addTemporaryAttributes:forCharacterRange:", +[](id, SEL, id, NSRange) {});
    def(LM, "removeTemporaryAttribute:forCharacterRange:", +[](id, SEL, id, NSRange) {});
    def(LM, "temporaryAttributesAtCharacterIndex:longestEffectiveRange:inRange:",
        +[](id self, SEL, NSUInteger, NSRange*, NSRange) -> id { return dict_new(false); });
    def(LM, "delegate", +[](id self, SEL) -> id { return lmx(self)->delegate; });
    def(LM, "setDelegate:", +[](id self, SEL, id d) { lmx(self)->delegate = d; });
    def(LM, "firstTextView", +[](id, SEL) -> id { return nullptr; });
    for (const char* s : {"setAllowsNonContiguousLayout:", "setUsesFontLeading:", "setBackgroundLayoutEnabled:",
                          "setShowsInvisibleCharacters:", "setShowsControlCharacters:", "setHyphenationFactor:",
                          "setLineFragmentPadding:"})
        def(LM, s, +[](id, SEL, BOOL) {});

    // ---- NSTextStorage -----------------------------------------------------------------------
    // A subclass of NSMutableAttributedString on iOS; registered with that superclass so attribute and string
    // messages the app sends to a storage answer through it as well.
    Class TS = def_class("NSTextStorage", "NSMutableAttributedString", sizeof(uintptr_t));
    def(TS, "init", +[](id self, SEL) -> id {
        stx(self);
        return self;
    });
    def(TS, "initWithCoder:", +[](id self, SEL, id) -> id { stx(self); return self; });
    def(TS, "initWithString:", +[](id self, SEL, id s) -> id {
        StorageExt* e = stx(self);
        e->chars = u16(s);
        return self;
    });
    def(TS, "initWithString:attributes:", +[](id self, SEL, id s, id a) -> id {
        StorageExt* e = stx(self);
        e->chars = u16(s);
        if (a) e->attrs = send(a, "copy");
        return self;
    });
    def(TS, "initWithAttributedString:", +[](id self, SEL, id s) -> id {
        StorageExt* e = stx(self);
        const std::u16string replaced = u16(send(s, "string"));
        const NSUInteger was = e->chars.size();
        e->chars = replaced;
        e->attrs = send(send(s, "attributesAtIndex:effectiveRange:", static_cast<NSUInteger>(0),
                             static_cast<NSRange*>(nullptr)), "copy");
        return self;
    });
    def(TS, "string", +[](id self, SEL) -> id {
        StorageExt* e = stx(self);
        return str16(e ? e->chars : std::u16string());
    });
    def(TS, "length", +[](id self, SEL) -> NSUInteger {
        StorageExt* e = stx(self);
        return e ? e->chars.size() : 0;
    });
    def(TS, "mutableString", +[](id self, SEL) -> id { return self; });
    def(TS, "attributesAtIndex:effectiveRange:", +[](id self, SEL, NSUInteger, NSRange* r) -> id {
        StorageExt* e = stx(self);
        if (r) *r = NSRange{0, e ? e->chars.size() : 0};
        return e && e->attrs ? e->attrs : dict_new(false);
    });
    def(TS, "attribute:atIndex:effectiveRange:", +[](id self, SEL, id name, NSUInteger, NSRange* r) -> id {
        StorageExt* e = stx(self);
        if (r) *r = NSRange{0, e ? e->chars.size() : 0};
        return e && e->attrs ? dict_get(e->attrs, name) : nullptr;
    });
    def(TS, "attributedSubstringFromRange:", +[](id self, SEL, NSRange r) -> id {
        StorageExt* e = stx(self);
        if (!e) return nullptr;
        const NSUInteger loc = r.location <= e->chars.size() ? r.location : e->chars.size();
        const NSUInteger len = std::min<NSUInteger>(r.length, e->chars.size() - loc);
        return new_attr_string(e->chars.substr(loc, len), e->attrs);
    });
    def(TS, "enumerateAttribute:inRange:options:usingBlock:",
        +[](id self, SEL, id name, NSRange r, NSUInteger, id block) {
            StorageExt* e = stx(self);
            if (!e || !block) return;
            StorageExt* s = e;
            const NSUInteger loc = r.location <= s->chars.size() ? r.location : s->chars.size();
            const NSUInteger len = std::min<NSUInteger>(r.length, s->chars.size() - loc);
            if (!len) return;
            id value = s->attrs ? dict_get(s->attrs, name) : nullptr;
            bool stop = false;
            auto fn = reinterpret_cast<void (*)(id, id, NSRange, bool*)>(block_invoke_ptr(block));
            fn(block, value, NSRange{loc, len}, &stop);
        });
    def(TS, "enumerateAttributesInRange:options:usingBlock:",
        +[](id self, SEL, NSRange r, NSUInteger, id block) {
            StorageExt* e = stx(self);
            if (!e || !block) return;
            StorageExt* s = e;
            const NSUInteger loc = r.location <= s->chars.size() ? r.location : s->chars.size();
            const NSUInteger len = std::min<NSUInteger>(r.length, s->chars.size() - loc);
            if (!len) return;
            bool stop = false;
            auto fn = reinterpret_cast<void (*)(id, id, NSRange, bool*)>(block_invoke_ptr(block));
            fn(block, s->attrs ? s->attrs : dict_new(false), NSRange{loc, len}, &stop);
        });
    def(TS, "addLayoutManager:", +[](id self, SEL, id m) {
        StorageExt* e = stx(self);
        if (!e || !m) return;
        for (id x : e->managers) if (x == m) return;
        e->managers.push_back(m);
        send<void>(m, "setTextStorage:", self);
    });
    def(TS, "removeLayoutManager:", +[](id self, SEL, id m) {
        StorageExt* e = stx(self);
        if (!e) return;
        for (size_t i = 0; i < e->managers.size(); ++i)
            if (e->managers[i] == m) { e->managers.erase(e->managers.begin() + i); break; }
    });
    def(TS, "layoutManagers", +[](id self, SEL) -> id {
        StorageExt* e = stx(self);
        return arr(e ? e->managers : std::vector<id>{});
    });
    // NSTextStorage coalesces edits: a mutation records what changed and only sends `processEditing` when no edit block
    // is open, so `beginEditing` ... `endEditing` produces exactly one call at the closing `endEditing`, and the edit
    // information that call can read is the last mutation's.
    //
    // The send is *deferred*, never reentrant. A subclass override reads its own stored properties, and the guest
    // constructs such a storage with `super.init` (which is this host class) followed by the rest of its initializer
    // body - so a mutation the initializer performs (addLayoutManager:, insertAttributedString:, setAttributes:) used to
    // call the override while those properties were still nil, which is the force-unwrap at vm 0xde744
    // ([ExpressionTextStorage processEditing] -> `self.<+0x28>`). Queuing here and flushing when the outermost
    // host->guest send returns (the loader does that; it is the only side that knows construction has finished) keeps
    // the notification ordered exactly like UIKit's end-of-edit call without skipping the guest's own code.
    static auto defer_process = [](id self) {
        for (size_t i = 0; i < g_deferred_process.size(); ++i)
            if (g_deferred_process[i] == self) return;
        g_deferred_process.push_back(self);
    };
    static auto note_edit = [](id self, NSUInteger mask, NSRange range, NSInteger delta) {
        StorageExt* e = stx(self);
        if (!e) return;
        e->edited_mask |= mask;
        e->edited_range = range;
        e->change_len = delta;
        if (e->edit_depth == 0) defer_process(self);
    };
    def(TS, "beginEditing", +[](id self, SEL) {
        if (StorageExt* e = stx(self)) ++e->edit_depth;
    });
    def(TS, "endEditing", +[](id self, SEL) {
        StorageExt* e = stx(self);
        if (!e) return;
        if (e->edit_depth > 0) --e->edit_depth;
        if (e->edit_depth == 0) defer_process(self);
    });
    def(TS, "edited:range:changeInLength:",
        +[](id self, SEL, NSUInteger mask, NSRange r, NSInteger delta) { note_edit(self, mask, r, delta); });
    def(TS, "editedMask", +[](id self, SEL) -> NSUInteger { StorageExt* e = stx(self); return e ? e->edited_mask : 0; });
    def(TS, "editedRange", +[](id self, SEL) -> NSRange {
        StorageExt* e = stx(self);
        return e ? e->edited_range : NSRange{0, 0};
    });
    def(TS, "changeInLength", +[](id self, SEL) -> NSInteger { StorageExt* e = stx(self); return e ? e->change_len : 0; });
    def(TS, "processEditing", +[](id self, SEL) {
        StorageExt* e = stx(self);
        if (!e) return;
        // NSTextStorage consumes the edit information when it delivers the notification: `editedMask` reads 0 again
        // afterwards. Leaving it set made the controller's later `[storage editedMask]` take a branch UIKit would never
        // take, because on iOS the storage had already posted and cleared it before viewDidLoad ran.
        e->edited_mask = 0;
        e->edited_range = NSRange{0, 0};
        e->change_len = 0;
        for (id m : e->managers) {
            if (ManagerExt* me = lmx(m)) me->dirty = true;
            send<void>(m, "textStorage:edited:range:changeInLength:invalidatedRange:", self, static_cast<NSUInteger>(0),
                       NSRange{0, e->chars.size()}, static_cast<NSInteger>(0), NSRange{0, e->chars.size()});
        }
    });
    def(TS, "replaceCharactersInRange:withString:", +[](id self, SEL, NSRange r, id s) {
        StorageExt* e = stx(self);
        if (!e) return;
        const NSUInteger loc = std::min<NSUInteger>(r.location, e->chars.size());
        const std::u16string repl = u16(s);
        const NSUInteger old_end = std::min<NSUInteger>(r.length, e->chars.size() - loc);
        e->chars.replace(loc, old_end, repl);
        note_edit(self, 1u, NSRange{loc, repl.size()}, static_cast<NSInteger>(repl.size()) -
                                                            static_cast<NSInteger>(old_end));
    });
    def(TS, "replaceCharactersInRange:withAttributedString:", +[](id self, SEL, NSRange r, id s) {
        send<void>(self, "replaceCharactersInRange:withString:", r, str16(u16(send(s, "string"))));
    });
    def(TS, "setAttributes:range:", +[](id self, SEL, id attrs, NSRange) {
        StorageExt* e = stx(self);
        if (!e) return;
        release(e->attrs);
        e->attrs = attrs ? send(attrs, "copy") : nullptr;
        note_edit(self, 2u, NSRange{0, e->chars.size()}, 0);
    });
    def(TS, "setAttributedString:", +[](id self, SEL, id s) {
        StorageExt* e = stx(self);
        if (!e) return;
        const NSUInteger was = e->chars.size();
        e->chars = u16(send(s, "string"));
        release(e->attrs);
        e->attrs = send(send(s, "attributesAtIndex:effectiveRange:", static_cast<NSUInteger>(0),
                              static_cast<NSRange*>(nullptr)), "copy");
        note_edit(self, 1u | 2u, NSRange{0, e->chars.size()},
                  static_cast<NSInteger>(e->chars.size()) - static_cast<NSInteger>(was));
    });
    def(TS, "appendAttributedString:", +[](id self, SEL, id s) {
        StorageExt* e = stx(self);
        if (!e || !s) return;
        const std::u16string add = u16(send(s, "string"));
        const NSUInteger at = e->chars.size();
        e->chars += add;
        note_edit(self, 1u, NSRange{at, add.size()}, static_cast<NSInteger>(add.size()));
    });
    def(TS, "insertAttributedString:atIndex:", +[](id self, SEL, id s, NSUInteger at) {
        StorageExt* e = stx(self);
        if (!e || !s) return;
        const NSUInteger loc = std::min<NSUInteger>(at, e->chars.size());
        const std::u16string add = u16(send(s, "string"));
        e->chars.insert(loc, add);
        note_edit(self, 1u, NSRange{loc, add.size()}, static_cast<NSInteger>(add.size()));
    });
    def(TS, "deleteCharactersInRange:", +[](id self, SEL, NSRange r) {
        send<void>(self, "replaceCharactersInRange:withString:", r, str16(std::u16string()));
    });
    def(TS, "invalidateAttributesInRange:",
        +[](id self, SEL, NSRange r) { note_edit(self, 2u, r, 0); });
    def(TS, "fixAttributesInRange:", +[](id, SEL, NSRange) {});
    def(TS, "delegate", +[](id self, SEL) -> id { return stx(self)->delegate; });
    def(TS, "setDelegate:", +[](id self, SEL, id d) { stx(self)->delegate = d; });
    def(TS, "copyWithZone:", +[](id self, SEL, void*) -> id {
        StorageExt* e = stx(self);
        id out = send(send_cls(class_text(), "alloc"), "initWithString:attributes:",
                      str16(e ? e->chars : std::u16string()), e ? e->attrs : nullptr);
        return out;
    });
    def(TS, "mutableCopyWithZone:", +[](id self, SEL, void*) -> id {
        StorageExt* e = stx(self);
        return send(send_cls(class_text(), "alloc"), "initWithString:attributes:",
                    str16(e ? e->chars : std::u16string()), e ? e->attrs : nullptr);
    });

    // ---- NSTextAttachment --------------------------------------------------------------------
    Class TA = def_class("NSTextAttachment", "NSObject");
    def(TA, "init", +[](id self, SEL) -> id { return self; });
    def(TA, "initWithData:ofType:", +[](id self, SEL, id, id) -> id { return self; });
    def(TA, "image", +[](id, SEL) -> id { return nullptr; });
    def(TA, "setImage:", +[](id, SEL, id) {});
    def(TA, "contents", +[](id, SEL) -> id { return nullptr; });
    def(TA, "setContents:", +[](id, SEL, id) {});
    def(TA, "fileType", +[](id, SEL) -> id { return nullptr; });
    def(TA, "fileWrapper", +[](id, SEL) -> id { return nullptr; });
    def(TA, "bounds", +[](id, SEL) -> CGRect { return CGRect{{0, 0}, {0, 0}}; });
    def(TA, "attachmentCell", +[](id, SEL) -> id { return nullptr; });

    // ---- NSStringDrawingContext --------------------------------------------------------------
    Class DC = def_class("NSStringDrawingContext", "NSObject");
    struct DrawCtxExt : Ext { double scale = 1, min_scale = 0; CGRect used{}; };
    def(DC, "init", +[](id self, SEL) -> id { ext_get<DrawCtxExt>(self); return self; });
    def(DC, "minimumScaleFactor", +[](id self, SEL) -> double { return ext_get<DrawCtxExt>(self)->min_scale; });
    def(DC, "setMinimumScaleFactor:", +[](id self, SEL, double v) { ext_get<DrawCtxExt>(self)->min_scale = v; });
    def(DC, "actualScaleFactor", +[](id self, SEL) -> double { return ext_get<DrawCtxExt>(self)->scale; });
    def(DC, "totalBounds", +[](id self, SEL) -> CGRect { return ext_get<DrawCtxExt>(self)->used; });

    // ---- UITextView TextKit plumbing ---------------------------------------------------------
    // UITextView builds its own storage/layout-manager/container triple; the private-named initialiser that takes a
    // container is what UITextView's own subclasses and system text views call. Registered here rather than in the
    // UIKit file because it is TextKit glue, not view geometry.
    if (Class TV = class_named("UITextView")) {
        def(TV, "initWithFrame:textContainer:", +[](id self, SEL, CGRect frame, id container) -> id {
            send<id>(self, "initWithFrame:", frame);
            if (container) ext_get<TVExt>(self)->container = container;
            return self;
        });
        def(TV, "initReadonlyAndUnselectableWithFrame:textContainer:", +[](id self, SEL, CGRect frame, id container) -> id {
            send<id>(self, "initWithFrame:", frame);
            if (container) ext_get<TVExt>(self)->container = container;
            send<void>(self, "setEditable:", false);
            send<void>(self, "setSelectable:", false);
            return self;
        });
        def(TV, "textContainer", +[](id self, SEL) -> id { return textview_container(self); });
        def(TV, "setTextContainer:", +[](id self, SEL, id c) {
            ext_get<TVExt>(self)->container = c;
            if (c) send<void>(c, "setTextView:", self);
        });
        def(TV, "setTextContainerInset:", +[](id, SEL, CGSize) {});
        def(TV, "textContainerInset", +[](id, SEL) -> CGSize { return CGSize{0, 0}; });
        def(TV, "editable", +[](id, SEL) -> BOOL { return false; });
        def(TV, "selectable", +[](id, SEL) -> BOOL { return false; });
        def(TV, "layoutManager", +[](id self, SEL) -> id {
            id c = class_named("UITextView") ? reinterpret_cast<id (*)(id, SEL)>(method_imp(self, sel("textContainer")))(self, sel("textContainer")) : nullptr;
            return c ? send<id>(c, "layoutManager") : nullptr;
        });
        def(TV, "textStorage", +[](id self, SEL) -> id {
            id c = reinterpret_cast<id (*)(id, SEL)>(method_imp(self, sel("textContainer")))(self, sel("textContainer"));
            id m = c ? send<id>(c, "layoutManager") : nullptr;
            return m ? send<id>(m, "textStorage") : nullptr;
        });
    }

    // ---- NSATSTypesetter (the default typesetter; the app only holds or queries it) ------------
    if (!class_named("NSATSTypesetter")) {
        Class TY = def_class("NSATSTypesetter", "NSObject");
        def(TY, "sharedTypesetter", +[](id self, SEL) -> id { return self; });
        defc(TY, "sharedTypesetter", +[](Class self, SEL) -> id {
            static id inst = nullptr;
            if (!inst) inst = retain(alloc(self));
            return inst;
        });
        def(TY, "layoutManager", +[](id, SEL) -> id { return nullptr; });
    }
    // The 32-bit interpreter asks these two when a guest message returns a composite or a float.
    armv7bridge::value_shape = &text_value_shape;
    armv7bridge::send_value = &text_send_value;
    armv7bridge::flush_text_notifications = &app_text_flush_notifications;
    armv7bridge::scalar_reply = &app_text_scalar_reply;
    log("TextKit ready: NSTextStorage, NSLayoutManager, NSTextContainer, NSTextAttachment");
}

// The loader calls this at the outermost host->guest boundary, i.e. once the guest's own initializer (or the enclosing
// guest call) has returned - never from inside a mutation, so a Swift override of `processEditing` can no longer
// force-unwrap a stored property that its initializer has not assigned yet. A flush that mutates the storage queues
// again and is delivered at the next boundary.
void app_text_flush_notifications() {
    if (g_deferred_flushing) return;
    g_deferred_flushing = true;
    for (int round = 0; round < 4 && !g_deferred_process.empty(); ++round) {
        std::vector<id> batch;
        batch.swap(g_deferred_process);
        for (size_t i = 0; i < batch.size(); ++i) {
            id self = batch[i];
            if (!stx(self)) continue;   // released before the boundary: there is nothing left to notify
            send<void>(self, "processEditing");
        }
    }
    g_deferred_process.clear();
    g_deferred_flushing = false;
}

// Integer-valued storage queries answered from the model, before the generic host dispatch. `host_send` handed back a
// boxed host object here, and the guest read it as a bitmask; these four selectors are plain integers by contract.
int app_text_scalar_reply(uint64_t receiver, const char* selector, uint64_t* out) {
    if (!selector || !out) return 0;
    StorageExt* e = stx(reinterpret_cast<id>(static_cast<uintptr_t>(receiver)));
    if (!e) return 0;
    if (!std::strcmp(selector, "editedMask")) { *out = static_cast<uint64_t>(e->edited_mask); return 1; }
    if (!std::strcmp(selector, "changeInLength")) { *out = static_cast<uint64_t>(static_cast<int64_t>(e->change_len)); return 1; }
    if (!std::strcmp(selector, "length")) { *out = static_cast<uint64_t>(e->chars.size()); return 1; }
    return 0;
}

}  // namespace app

