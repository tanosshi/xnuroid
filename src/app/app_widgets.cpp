// UISwitch, UISlider, UIActivityIndicatorView, UISearchBar, the glyphs bars and lists use, and what compiled nibs store
// for labels, image views and buttons.
#include <algorithm>
#include <cmath>

#include "app_view.hpp"

namespace app {

namespace {

constexpr NSUInteger kValueChanged = 1 << 12;
constexpr double kBlue[4] = {0, 0.48, 1, 1}, kGrey[4] = {0.56, 0.56, 0.58, 1};

struct Widget : Ext {                                     // one holder for all of them: the view's own Ext slot is taken
    bool on = false, continuous = true, hides = true, spinning = false;
    double value = 0, lo = 0, hi = 1, size = 20;
    Glyph glyph = Glyph::Spinner;
    int phase = 0;
    uint64_t timer = 0;
    ~Widget() override { if (timer) timer_remove(timer); }
};
Widget* widget(id v) {
    id& holder = view_find(v)->props["#widget"];
    if (!holder) holder = alloc(class_named("_UIWidgetState"));
    return ext_get<Widget>(holder);
}
void redraw(id v) { view_find(v)->dirty++; }
void color_of(id c, const double fallback[4], double out[4]) {
    std::copy(fallback, fallback + 4, out);
    if (c) send<bool>(c, "getRed:green:blue:alpha:", out, out + 1, out + 2, out + 3);
}
void fill_round(id ctx, CGRect r, double radius, const double c[4]) { id p = cg_path_new(); path_round_rect(p, r, radius); cg_fill_path_obj(ctx, p, false, c, 1); }
void fill_circle(id ctx, CGPoint at, double r, const double c[4]) { id p = cg_path_new(); path_ellipse(p, {{at.x - r, at.y - r}, {2 * r, 2 * r}}); cg_fill_path_obj(ctx, p, false, c, 1); }

void draw_glyph(id self, SEL, CGRect r) {
    const Widget* w = widget(self);
    id ctx = uigraphics_current();
    double c[4];
    color_of(view_get(self, "#color"), kGrey, c);
    const double s = std::min(r.size.width, r.size.height), x = (r.size.width - s) / 2, y = (r.size.height - s) / 2;
    auto at = [&](double u, double v) { return CGPoint{x + u * s, y + v * s}; };
    auto stroke = [&](std::initializer_list<CGPoint> pts, double width) {
        id p = cg_path_new();
        bool first = true;
        for (CGPoint q : pts) { if (first) path_move(p, q); else path_line(p, q); first = false; }
        cg_stroke_path_obj(ctx, p, c, width, 1);
    };
    switch (w->glyph) {
        case Glyph::Chevron: stroke({at(0.32, 0.08), at(0.72, 0.5), at(0.32, 0.92)}, s * 0.15); break;
        case Glyph::Back: stroke({at(0.68, 0.08), at(0.26, 0.5), at(0.68, 0.92)}, s * 0.13); break;
        case Glyph::Check: stroke({at(0.1, 0.55), at(0.38, 0.84), at(0.9, 0.18)}, s * 0.11); break;
        case Glyph::Search: {
            id ring = cg_path_new();
            path_ellipse(ring, {at(0.1, 0.1), {s * 0.56, s * 0.56}});
            cg_stroke_path_obj(ctx, ring, c, s * 0.1, 1);
            stroke({at(0.6, 0.6), at(0.9, 0.9)}, s * 0.11);
            break;
        }
        case Glyph::Info: {
            id ring = cg_path_new();
            path_ellipse(ring, {at(0.05, 0.05), {s * 0.9, s * 0.9}});
            cg_stroke_path_obj(ctx, ring, c, s * 0.07, 1);
            fill_circle(ctx, at(0.5, 0.28), s * 0.06, c);
            stroke({at(0.5, 0.43), at(0.5, 0.75)}, s * 0.1);
            break;
        }
        case Glyph::Spinner: {
            const double alpha = c[3];
            for (int i = 0; i < 8; ++i) {
                const double a = i * M_PI / 4, dx = std::sin(a), dy = -std::cos(a);
                c[3] = alpha * (1 - ((w->phase - i) & 7) * 0.1);
                stroke({at(0.5 + dx * 0.24, 0.5 + dy * 0.24), at(0.5 + dx * 0.46, 0.5 + dy * 0.46)}, s * 0.1);
            }
        }
    }
}

void spin(id self, bool on) {
    Widget* w = widget(self);
    if (w->spinning == on) return;
    w->spinning = on;
    if (on) w->timer = timer_add(0.1, 0.1, [self] { ++widget(self)->phase; redraw(self); });   // the state goes with the view
    else { timer_remove(w->timer); w->timer = 0; }
    send<void>(self, "setHidden:", !on && w->hides);
}

CGPoint finger(id self, id touches) { return send<CGPoint>(send(touches, "anyObject"), "locationInView:", self); }
constexpr double kThumb = 14;
double ratio(const Widget* w) { return w->hi > w->lo ? std::min(1.0, std::max(0.0, (w->value - w->lo) / (w->hi - w->lo))) : 0; }
void slide(id self, id touches, bool last) {
    Widget* w = widget(self);
    const double width = view_find(self)->bounds.size.width, k = (finger(self, touches).x - kThumb) / std::max(1.0, width - 2 * kThumb);
    const double v = w->lo + std::min(1.0, std::max(0.0, k)) * (w->hi - w->lo);
    const bool moved = v != w->value;
    w->value = v;
    redraw(self);
    if (last ? !w->continuous || moved : w->continuous && moved) send<void>(self, "sendActionsForControlEvents:", kValueChanged);
}

id coded(id coder, const char* key) { return send(coder, "decodeObjectForKey:", str(key)); }
bool has(id coder, const char* key) { return send<bool>(coder, "containsValueForKey:", str(key)); }
bool flag(id coder, const char* key) { return send<bool>(coder, "decodeBoolForKey:", str(key)); }
double real(id coder, const char* key) { return send<double>(coder, "decodeDoubleForKey:", str(key)); }
long whole(id coder, const char* key) { return send<long>(coder, "decodeIntegerForKey:", str(key)); }
id super_coder(id self, const char* cls, id coder) { return send_super(self, class_named(cls), "initWithCoder:", coder); }

id make(const char* cls, id parent) {
    id v = autorelease(send(send_cls(class_named(cls), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}}));
    view_add(parent, v);
    return v;
}
// The grey field of a search bar: a magnifying glass, then the text or the placeholder.
void search_layout(id self) {
    const CGSize z = view_find(self)->bounds.size;
    id field = view_get(self, "#field");
    if (!field) {
        view_put(self, "#field", field = make("UIView", self));
        send<void>(field, "setBackgroundColor:", make_color(0.46, 0.46, 0.5, 0.12));
        send<void>(send(field, "layer"), "setCornerRadius:", 10.0);
        id glass = glyph_view(Glyph::Search, 16, nullptr);
        view_put(self, "#glass", glass);
        view_add(field, glass);
        view_put(self, "#label", make("UILabel", field));
    }
    const double h = std::max(0.0, std::min(36.0, z.height - 8));
    send<void>(field, "setFrame:", CGRect{{8, (z.height - h) / 2}, {std::max(0.0, z.width - 16), h}});
    view_place(view_get(self, "#glass"), {{8, (h - 16) / 2}, {16, 16}});
    id label = view_get(self, "#label"), text = view_get(self, "#text");
    const bool typed = text && !utf8(text).empty();
    id shown = typed ? text : view_get(self, "#hint");
    send<void>(label, "setText:", shown ? shown : str("Search"));
    send<void>(label, "setTextColor:", typed ? make_color(0, 0, 0, 1) : make_color(0.5, 0.5, 0.53, 1));
    send<void>(label, "setFrame:", CGRect{{30, 0}, {std::max(0.0, z.width - 54), h}});
}

}  // namespace

id glyph_view(Glyph g, double size, id color) {
    id v = autorelease(send(send_cls(class_named("_UIGlyphView"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {size, size}}));
    widget(v)->glyph = g;
    view_find(v)->interaction = false;
    if (color) view_put(v, "#color", color);
    return v;
}

void init_widgets() {
    def_class("_UIWidgetState", "NSObject");
    Class G = def_class("_UIGlyphView", "UIView");
    def(G, "drawRect:", draw_glyph);

    Class AI = def_class("UIActivityIndicatorView", "_UIGlyphView");
    def(AI, "initWithActivityIndicatorStyle:", +[](id self, SEL, long style) -> id {
        const double s = style == 0 || style == 101 ? 37 : 20;     // whiteLarge, large
        self = send(self, "initWithFrame:", CGRect{{0, 0}, {s, s}});
        if (self && (style == 0 || style == 1)) view_put(self, "#color", make_color(1, 1, 1, 1));
        return self;
    });
    def(AI, "initWithFrame:", +[](id self, SEL, CGRect r) -> id {
        self = send_super(self, class_named("UIActivityIndicatorView"), "initWithFrame:", r);
        if (self) view_find(self)->hidden = true;         // hidesWhenStopped
        return self;
    });
    def(AI, "startAnimating", +[](id self, SEL) { spin(self, true); });
    def(AI, "stopAnimating", +[](id self, SEL) { spin(self, false); });
    def(AI, "isAnimating", +[](id self, SEL) -> bool { return widget(self)->spinning; });
    def(AI, "hidesWhenStopped", +[](id self, SEL) -> bool { return widget(self)->hides; });
    def(AI, "setHidesWhenStopped:", +[](id self, SEL, bool b) { Widget* w = widget(self); w->hides = b; if (!w->spinning) send<void>(self, "setHidden:", b); });
    def(AI, "color", +[](id self, SEL) -> id { return view_get(self, "#color"); });
    def(AI, "setColor:", +[](id self, SEL, id c) { view_put(self, "#color", c); redraw(self); });
    def(AI, "setActivityIndicatorViewStyle:", +[](id self, SEL, long style) { if (style == 0 || style == 1) { view_put(self, "#color", make_color(1, 1, 1, 1)); redraw(self); } });
    def(AI, "sizeThatFits:", +[](id self, SEL, CGSize) -> CGSize { const CGSize z = view_find(self)->bounds.size; return z.width > 0 ? z : CGSize{20, 20}; });
    def(AI, "intrinsicContentSize", +[](id, SEL) -> CGSize { return {20, 20}; });

    Class SW = def_class("UISwitch", "UIControl");
    def(SW, "initWithFrame:", +[](id self, SEL, CGRect r) -> id { return send_super(self, class_named("UISwitch"), "initWithFrame:", CGRect{r.origin, {51, 31}}); });
    def(SW, "initWithCoder:", +[](id self, SEL, id coder) -> id { self = super_coder(self, "UISwitch", coder); if (self) widget(self)->on = flag(coder, "UISwitchOn"); return self; });
    def(SW, "sizeThatFits:", +[](id, SEL, CGSize) -> CGSize { return {51, 31}; });
    def(SW, "intrinsicContentSize", +[](id, SEL) -> CGSize { return {51, 31}; });
    def(SW, "isOn", +[](id self, SEL) -> bool { return widget(self)->on; });
    def(SW, "setOn:", +[](id self, SEL, bool b) { widget(self)->on = b; redraw(self); });
    def(SW, "setOn:animated:", +[](id self, SEL, bool b, bool) { widget(self)->on = b; redraw(self); });
    def(SW, "onTintColor", +[](id self, SEL) -> id { return view_get(self, "#color"); });
    def(SW, "setOnTintColor:", +[](id self, SEL, id c) { view_put(self, "#color", c); redraw(self); });
    def(SW, "setThumbTintColor:", +[](id, SEL, id) {});
    def(SW, "touchesBegan:withEvent:", +[](id, SEL, id, id) {});
    def(SW, "touchesMoved:withEvent:", +[](id, SEL, id, id) {});
    def(SW, "touchesCancelled:withEvent:", +[](id, SEL, id, id) {});
    def(SW, "touchesEnded:withEvent:", +[](id self, SEL, id touches, id) {
        const CGPoint p = finger(self, touches);
        if (!send<bool>(self, "isEnabled") || p.x < -20 || p.y < -20 || p.x > 71 || p.y > 51) return;
        widget(self)->on = !widget(self)->on;
        redraw(self);
        send<void>(self, "sendActionsForControlEvents:", kValueChanged);
    });
    def(SW, "drawRect:", +[](id self, SEL, CGRect r) {
        id ctx = uigraphics_current();
        const Widget* w = widget(self);
        const double green[4] = {0.2, 0.78, 0.35, 1}, off[4] = {0.91, 0.91, 0.92, 1}, shade[4] = {0, 0, 0, 0.12}, white[4] = {1, 1, 1, 1};
        double track[4];
        color_of(w->on ? view_get(self, "#color") : nullptr, w->on ? green : off, track);
        if (!send<bool>(self, "isEnabled")) track[3] *= 0.5;
        const double h = r.size.height, x = w->on ? r.size.width - h / 2 : h / 2;
        fill_round(ctx, {{0, 0}, r.size}, h / 2, track);
        fill_circle(ctx, {x, h / 2 + 0.8}, h / 2 - 1.5, shade);
        fill_circle(ctx, {x, h / 2}, h / 2 - 2, white);
    });

    Class SL = def_class("UISlider", "UIControl");
    def(SL, "initWithFrame:", +[](id self, SEL, CGRect r) -> id {
        if (r.size.height < 31) r.size.height = 31;
        if (r.size.width <= 0) r.size.width = 118;        // as a control made with -init comes out
        return send_super(self, class_named("UISlider"), "initWithFrame:", r);
    });
    def(SL, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UISlider", coder);
        if (!self) return nullptr;
        Widget* w = widget(self);
        if (has(coder, "UIMinValue")) w->lo = real(coder, "UIMinValue");
        if (has(coder, "UIMaxValue")) w->hi = real(coder, "UIMaxValue");
        w->value = real(coder, "UIValue");
        return self;
    });
    def(SL, "intrinsicContentSize", +[](id, SEL) -> CGSize { return {-1, 31}; });
    def(SL, "sizeThatFits:", +[](id, SEL, CGSize z) -> CGSize { return {z.width, 31}; });
    def(SL, "value", +[](id self, SEL) -> float { return static_cast<float>(widget(self)->value); });
    def(SL, "setValue:", +[](id self, SEL, float v) { send<void>(self, "setValue:animated:", v, false); });
    def(SL, "setValue:animated:", +[](id self, SEL, float v, bool) { Widget* w = widget(self); w->value = std::min(w->hi, std::max(w->lo, static_cast<double>(v))); redraw(self); });
    def(SL, "minimumValue", +[](id self, SEL) -> float { return static_cast<float>(widget(self)->lo); });
    def(SL, "maximumValue", +[](id self, SEL) -> float { return static_cast<float>(widget(self)->hi); });
    def(SL, "setMinimumValue:", +[](id self, SEL, float v) { Widget* w = widget(self); w->lo = v; w->hi = std::max(w->hi, w->lo); w->value = std::max(w->value, w->lo); redraw(self); });
    def(SL, "setMaximumValue:", +[](id self, SEL, float v) { Widget* w = widget(self); w->hi = v; w->lo = std::min(w->hi, w->lo); w->value = std::min(w->value, w->hi); redraw(self); });
    def(SL, "isContinuous", +[](id self, SEL) -> bool { return widget(self)->continuous; });
    def(SL, "setContinuous:", +[](id self, SEL, bool b) { widget(self)->continuous = b; });
    def(SL, "setMinimumTrackTintColor:", +[](id self, SEL, id c) { view_put(self, "#color", c); redraw(self); });
    def(SL, "setMaximumTrackTintColor:", +[](id, SEL, id) {});
    def(SL, "setThumbTintColor:", +[](id, SEL, id) {});
    def(SL, "touchesBegan:withEvent:", +[](id self, SEL, id t, id) { if (send<bool>(self, "isEnabled")) slide(self, t, false); });
    def(SL, "touchesMoved:withEvent:", +[](id self, SEL, id t, id) { if (send<bool>(self, "isEnabled")) slide(self, t, false); });
    def(SL, "touchesEnded:withEvent:", +[](id self, SEL, id t, id) {
        if (!send<bool>(self, "isEnabled")) return;
        slide(self, t, true);
        send<void>(self, "sendActionsForControlEvents:", NSUInteger(64));
    });
    def(SL, "touchesCancelled:withEvent:", +[](id, SEL, id, id) {});
    def(SL, "drawRect:", +[](id self, SEL, CGRect r) {
        id ctx = uigraphics_current();
        const double w = r.size.width, y = r.size.height / 2, x = kThumb + ratio(widget(self)) * std::max(0.0, w - 2 * kThumb);
        const double rest[4] = {0.89, 0.89, 0.9, 1}, shade[4] = {0, 0, 0, 0.14}, white[4] = {1, 1, 1, 1};
        double done[4];
        color_of(view_get(self, "#color"), kBlue, done);
        fill_round(ctx, {{2, y - 2}, {std::max(0.0, w - 4), 4}}, 2, rest);
        fill_round(ctx, {{2, y - 2}, {std::max(0.0, x - 2), 4}}, 2, done);
        fill_circle(ctx, {x, y + 0.8}, kThumb - 0.4, shade);
        fill_circle(ctx, {x, y}, kThumb - 1, white);
    });
    def_class("UISegmentedControl", "UIControl");

    Class SB = def_class("UISearchBar", "UIView");
    def(SB, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UISearchBar", coder);
        if (self) { view_put(self, "#hint", coded(coder, "UIPlaceholder")); view_put(self, "#text", coded(coder, "UIText")); }
        return self;
    });
    def(SB, "layoutSubviews", +[](id self, SEL) { search_layout(self); });
    def(SB, "text", +[](id self, SEL) -> id { id t = view_get(self, "#text"); return t ? t : str(""); });
    def(SB, "setText:", +[](id self, SEL, id t) { view_put(self, "#text", t); });
    def(SB, "placeholder", +[](id self, SEL) -> id { return view_get(self, "#hint"); });
    def(SB, "setPlaceholder:", +[](id self, SEL, id t) { view_put(self, "#hint", t); });
    def(SB, "delegate", +[](id self, SEL) -> id { return view_get(self, "delegate"); });
    def(SB, "setDelegate:", +[](id self, SEL, id d) { view_put(self, "delegate", d); });
    def(SB, "intrinsicContentSize", +[](id, SEL) -> CGSize { return {-1, 56}; });
    def(SB, "sizeThatFits:", +[](id, SEL, CGSize z) -> CGSize { return {z.width, 56}; });
    for (const char* s : {"setShowsCancelButton:", "setSearchBarStyle:", "setBarStyle:", "setTranslucent:", "setAutocorrectionType:", "setAutocapitalizationType:",
                          "setKeyboardType:", "setReturnKeyType:", "setBarTintColor:", "setBackgroundImage:", "setEnablesReturnKeyAutomatically:"}) def(SB, s, +[](id, SEL, long) {});
    def(SB, "setShowsCancelButton:animated:", +[](id, SEL, bool, bool) {});

    // ---- what a nib stores for the plain views ----
    def(class_named("UILabel"), "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UILabel", coder);
        if (!self) return nullptr;
        if (id t = coded(coder, "UIText")) send<void>(self, "setText:", t);
        if (id f = coded(coder, "UIFont")) send<void>(self, "setFont:", f);
        if (id c = coded(coder, "UITextColor")) send<void>(self, "setTextColor:", c);
        if (has(coder, "UITextAlignment")) send<void>(self, "setTextAlignment:", whole(coder, "UITextAlignment"));
        if (has(coder, "UINumberOfLines")) send<void>(self, "setNumberOfLines:", whole(coder, "UINumberOfLines"));
        if (flag(coder, "UIAdjustsFontSizeToFit")) send<void>(self, "setAdjustsFontSizeToFitWidth:", true);
        return self;
    });
    def(class_named("UIImageView"), "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UIImageView", coder);
        if (self) if (id i = coded(coder, "UIImage")) send<void>(self, "setImage:", i);
        return self;
    });
    def(class_named("UIButton"), "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UIButton", coder);
        id states = self ? coded(coder, "UIButtonStatefulContent") : nullptr;
        if (is_dict(states)) for (id key : arr_items(send(states, "allKeys"))) {
            id content = dict_get(states, key);
            const NSUInteger state = static_cast<NSUInteger>(num_ival(key));
            if (!content) continue;
            if (id v = send(content, "title")) send<void>(self, "setTitle:forState:", v, state);
            if (id v = send(content, "titleColor")) send<void>(self, "setTitleColor:forState:", v, state);
            if (id v = send(content, "image")) send<void>(self, "setImage:forState:", v, state);
            if (id v = send(content, "backgroundImage")) send<void>(self, "setBackgroundImage:forState:", v, state);
        }
        if (self) if (id f = coded(coder, "UIFont")) send<void>(send(self, "titleLabel"), "setFont:", f);
        return self;
    });
    Class BC = def_class("UIButtonContent", "NSObject");
    struct ContentExt : Ext { id title = nullptr, color = nullptr, image = nullptr, back = nullptr; ~ContentExt() override { release(title); release(color); release(image); release(back); } };
    def(BC, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        auto* e = ext_get<ContentExt>(self);
        e->title = retain(coded(coder, "UITitle")); e->color = retain(coded(coder, "UITitleColor"));
        e->image = retain(coded(coder, "UIImage")); e->back = retain(coded(coder, "UIBackgroundImage"));
        return self;
    });
    def(BC, "title", +[](id self, SEL) -> id { return ext_get<ContentExt>(self)->title; });
    def(BC, "titleColor", +[](id self, SEL) -> id { return ext_get<ContentExt>(self)->color; });
    def(BC, "image", +[](id self, SEL) -> id { return ext_get<ContentExt>(self)->image; });
    def(BC, "backgroundImage", +[](id self, SEL) -> id { return ext_get<ContentExt>(self)->back; });
    def(class_named("UITableView"), "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UITableView", coder);
        if (!self) return nullptr;
        if (long s = whole(coder, "UITableViewStyle") ? whole(coder, "UITableViewStyle") : whole(coder, "UIStyle")) send<void>(self, "setStyle:", s);
        if (has(coder, "UIRowHeight")) send<void>(self, "setRowHeight:", real(coder, "UIRowHeight"));
        if (has(coder, "UISectionHeaderHeight")) send<void>(self, "setSectionHeaderHeight:", real(coder, "UISectionHeaderHeight"));
        if (has(coder, "UISectionFooterHeight")) send<void>(self, "setSectionFooterHeight:", real(coder, "UISectionFooterHeight"));
        if (has(coder, "UISeparatorStyle")) send<void>(self, "setSeparatorStyle:", whole(coder, "UISeparatorStyle"));
        if (id c = coded(coder, "UISeparatorColor")) send<void>(self, "setSeparatorColor:", c);
        return self;
    });
}

}  // namespace app
