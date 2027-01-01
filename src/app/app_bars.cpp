// Tab bars, navigation bars and tool bars, the items they show, and the two controllers built around them.
#include <algorithm>
#include <cmath>

#include "app_view.hpp"

namespace app {

namespace {

constexpr double kTabBar = 49, kNavBar = 44;

id coded(id coder, const char* key) { return send(coder, "decodeObjectForKey:", str(key)); }
id super_coder(id self, const char* cls, id coder) { return send_super(self, class_named(cls), "initWithCoder:", coder); }
void keep(id& slot, id v) { retain(v); release(slot); slot = v; }

// ---- items ----
struct ItemExt : Ext {
    id title = nullptr, image = nullptr, selected = nullptr, custom = nullptr, tint = nullptr, prompt = nullptr;
    id left = nullptr, right = nullptr, title_view = nullptr;  // a navigation item's: arrays of bar button items
    id target = nullptr;                                  // weak
    SEL action{};
    long system = -1, style = 0, tag = 0;
    bool enabled = true, hides_back = false;
    ~ItemExt() override { for (id v : {title, image, selected, custom, tint, prompt, left, right, title_view}) release(v); }
};
ItemExt* item(id i) { return ext_get<ItemExt>(i); }
// Bars lay themselves out again when an item changes, whichever bar shows it.
std::vector<id>& live_bars() { static auto* v = new std::vector<id>(); return *v; }   // weak
uint64_t g_changes = 0;
void items_changed() { ++g_changes; for (id b : live_bars()) view_find(b)->needs_layout = true; }

const char* system_title(long s) {
    switch (s) {
        case 0: return "Done"; case 1: return "Cancel"; case 2: return "Edit"; case 3: return "Save"; case 4: return "Add";
        case 7: return "Compose"; case 8: return "Reply"; case 9: return "Share"; case 10: return "Organize"; case 11: return "Bookmarks";
        case 12: return "Search"; case 13: return "Refresh"; case 14: return "Stop"; case 15: return "Camera"; case 16: return "Delete";
        case 17: return "Play"; case 18: return "Pause"; case 19: return "Rewind"; case 20: return "Forward"; case 21: return "Undo"; case 22: return "Redo";
        default: return "";
    }
}
std::string item_title(id i) { const ItemExt* e = item(i); return e->title ? utf8(e->title) : system_title(e->system); }

id make(const char* cls, id parent) {
    id v = autorelease(send(send_cls(class_named(cls), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}}));
    view_add(parent, v);
    return v;
}
void clear(id view) { for (id v : std::vector<id>(view_find(view)->subviews)) view_remove(v); }
void hairline(id bar, bool top) {
    id line = make("UIView", bar);
    const CGSize z = view_find(bar)->bounds.size;
    const double thin = 1 / screen_scale();
    send<void>(line, "setBackgroundColor:", make_color(0, 0, 0, 0.3));
    view_place(line, {{0, top ? 0 : z.height - thin}, {z.width, thin}});
}
void tint_of(id bar, double out[4]) {
    const double blue[4] = {0, 0.48, 1, 1};
    std::copy(blue, blue + 4, out);
    for (id v = bar; v; v = view_find(v)->superview) if (id c = view_get(v, "#tint")) { send<bool>(c, "getRed:green:blue:alpha:", out, out + 1, out + 2, out + 3); return; }
}
id bar_color(id bar) {                                    // an appearance's background, else the bar's own
    if (id a = view_get(bar, "#appearance")) if (id c = send(a, "backgroundColor")) return c;
    id c = view_get(bar, "#barTint");
    static id plain = retain(make_color(0.98, 0.98, 0.98, 1));
    return c ? c : plain;
}

// ---- tab bar ----
struct BarExt : Ext { std::vector<id> items; long selected = 0; std::string shown; ~BarExt() override { for (id i : items) release(i); } };
BarExt* bar(id v) {
    id& holder = view_find(v)->props["#bar"];
    if (!holder) { holder = alloc(class_named("_UIBarState")); live_bars().push_back(v); }
    return ext_get<BarExt>(holder);
}
void set_items(id self, id items) {
    BarExt* b = bar(self);
    std::vector<id> now;
    if (items) for (id i : arr_items(items)) now.push_back(retain(i));
    for (id i : b->items) release(i);
    b->items = std::move(now);
    ++g_changes;
    layout_changed(self);
}
// Rebuilding a bar's views asks for another layout pass, so it is done only when what they show is out of date.
bool up_to_date(id self) {
    BarExt* b = bar(self);
    double c[4];
    tint_of(self, c);
    const CGSize z = view_find(self)->bounds.size;
    char key[256];
    snprintf(key, sizeof key, "%gx%g %llu %ld %p %g %g %g", z.width, z.height, static_cast<unsigned long long>(g_changes), b->selected, static_cast<void*>(bar_color(self)), c[0], c[1], c[2]);
    if (b->shown == key) return true;
    b->shown = key;
    return false;
}
void tab_layout(id self) {
    BarExt* b = bar(self);
    if (up_to_date(self)) return;
    clear(self);
    const CGSize z = view_find(self)->bounds.size;
    send<void>(self, "setBackgroundColor:", bar_color(self));
    hairline(self, true);
    const double w = b->items.empty() ? 0 : z.width / static_cast<double>(b->items.size());
    double on[4];
    tint_of(self, on);
    const double off[4] = {0.57, 0.57, 0.57, 1};
    for (size_t i = 0; i < b->items.size(); ++i) {
        const ItemExt* e = item(b->items[i]);
        const bool lit = static_cast<long>(i) == b->selected;
        const double* c = lit ? on : off;
        const std::string title = item_title(b->items[i]);
        if (id image = lit && e->selected ? e->selected : e->image) {
            id v = make("UIImageView", self);
            id t = uiimage_tinted(image, 28, c);
            send<void>(v, "setImage:", t);
            const CGSize s = send<CGSize>(t, "size");
            view_place(v, {{w * i + (w - s.width) / 2, (title.empty() ? kTabBar : 34) / 2 - s.height / 2 + 1}, s});
        }
        if (title.empty()) continue;
        id l = make("UILabel", self);
        send<void>(l, "setFont:", send_cls(class_named("UIFont"), "systemFontOfSize:", 10.0));
        send<void>(l, "setText:", str(title));
        send<void>(l, "setTextAlignment:", 1L);
        send<void>(l, "setTextColor:", make_color(c[0], c[1], c[2], c[3]));
        view_place(l, {{w * i, 33}, {w, 13}});
    }
}

// ---- navigation bar and tool bar ----
id button_for(id bar_view, id i) {
    const ItemExt* e = item(i);
    if (e->custom) { view_add(bar_view, e->custom); return e->custom; }
    id b = make("UIButton", bar_view);
    double c[4];
    tint_of(bar_view, c);
    if (e->tint) send<bool>(e->tint, "getRed:green:blue:alpha:", c, c + 1, c + 2, c + 3);
    if (!e->enabled) { c[0] = c[1] = c[2] = 0.6; }
    if (e->image) send<void>(b, "setImage:forState:", uiimage_tinted(e->image, 28, c), NSUInteger(0));
    else {
        send<void>(b, "setTitle:forState:", str(item_title(i)), NSUInteger(0));
        send<void>(b, "setTitleColor:forState:", make_color(c[0], c[1], c[2], c[3]), NSUInteger(0));
        const bool bold = e->system == 0 || e->system == 3 || e->style == 2;
        send<void>(send(b, "titleLabel"), "setFont:", send_cls(class_named("UIFont"), bold ? "boldSystemFontOfSize:" : "systemFontOfSize:", 17.0));
    }
    send<void>(b, "setEnabled:", e->enabled);
    send<void>(b, "addTarget:action:forControlEvents:", i, sel("_fire"), NSUInteger(64));
    return b;
}
double button_width(id b) { return std::max(28.0, std::ceil(send<CGSize>(b, "sizeThatFits:", CGSize{0, 0}).width)); }
std::vector<id> list(id array) { return array ? arr_items(array) : std::vector<id>(); }

void nav_layout(id self) {
    BarExt* b = bar(self);
    if (up_to_date(self)) return;
    clear(self);
    const CGSize z = view_find(self)->bounds.size;
    send<void>(self, "setBackgroundColor:", bar_color(self));
    hairline(self, false);
    if (b->items.empty()) return;
    id top = b->items.back();
    const ItemExt* e = item(top);
    const double y = z.height - kNavBar;
    double l = 16, r = z.width - 16;
    if (b->items.size() > 1 && !e->left && !e->hides_back) {
        double c[4];
        tint_of(self, c);
        id tint = make_color(c[0], c[1], c[2], c[3]);
        id arrow = glyph_view(Glyph::Back, 20, tint);
        view_add(self, arrow);
        view_place(arrow, {{6, y + 12}, {20, 20}});
        const std::string before = item_title(b->items[b->items.size() - 2]);
        id back = make("UIButton", self);
        send<void>(back, "setTitle:forState:", str(before.empty() ? "Back" : before), NSUInteger(0));
        send<void>(back, "setTitleColor:forState:", tint, NSUInteger(0));
        send<void>(back, "addTarget:action:forControlEvents:", self, sel("_back"), NSUInteger(64));
        const double w = std::min(z.width / 3, button_width(back));
        view_place(back, {{24, y}, {w, kNavBar}});
        l = 24 + w + 8;
    }
    for (id i : list(e->left)) {
        id v = button_for(self, i);
        const double w = item(i)->custom ? view_find(v)->bounds.size.width : button_width(v);
        view_place(v, {{l, y}, {w, kNavBar}});
        l += w + 12;
    }
    for (id i : list(e->right)) {
        id v = button_for(self, i);
        const double w = item(i)->custom ? view_find(v)->bounds.size.width : button_width(v);
        r -= w;
        view_place(v, {{r, y}, {w, kNavBar}});
        r -= 12;
    }
    if (e->title_view) {
        view_add(self, e->title_view);
        const CGSize s = view_find(e->title_view)->bounds.size;
        view_place(e->title_view, {{(z.width - s.width) / 2, y + (kNavBar - s.height) / 2}, s});
    } else if (const std::string title = item_title(top); !title.empty()) {
        id t = make("UILabel", self);
        send<void>(t, "setFont:", send_cls(class_named("UIFont"), "boldSystemFontOfSize:", 17.0));
        send<void>(t, "setText:", str(title));
        send<void>(t, "setTextAlignment:", 1L);
        const double side = std::max(l, z.width - r);     // centred while both sides leave room
        view_place(t, {{side, y}, {std::max(0.0, z.width - 2 * side), kNavBar}});
    }
}
void tool_layout(id self) {
    BarExt* b = bar(self);
    if (up_to_date(self)) return;
    clear(self);
    const CGSize z = view_find(self)->bounds.size;
    send<void>(self, "setBackgroundColor:", bar_color(self));
    hairline(self, true);
    std::vector<std::pair<id, double>> shown;             // nil: a space
    double used = 32;
    int springs = 0;
    for (id i : b->items) {
        if (item(i)->system == 5 || item(i)->system == 6) { shown.push_back({nullptr, 0}); springs += item(i)->system == 5; continue; }
        id v = button_for(self, i);
        const double w = item(i)->custom ? view_find(v)->bounds.size.width : button_width(v);
        shown.push_back({v, w});
        used += w + 8;
    }
    const double spring = springs ? std::max(0.0, z.width - used) / springs : 0;
    double x = 16;
    for (auto& [v, w] : shown) { if (!v) { x += spring; continue; } view_place(v, {{x, 0}, {w, std::min(z.height, kNavBar)}}); x += w + 8; }
}

// ---- containers ----
id root_view(id self) {                                   // the container's own view, made without asking a nib
    id v = send(send_cls(class_named("UIView"), "alloc"), "initWithFrame:", CGRect{{0, 0}, screen_points()});
    send<void>(v, "setBackgroundColor:", make_color(1, 1, 1, 1));
    view_find(v)->autoresize = 2 | 16;
    send<void>(self, "setView:", v);
    release(v);
    return v;
}
void adopt(id self, id child) { controller_state(child)->parent = self; }
void orphan(id child) { VCExt* c = controller_state(child); c->parent = nullptr; if (c->view) view_remove(c->view); }
void set_children(id self, id list_) {
    VCExt* e = controller_state(self);
    std::vector<id> now;
    if (list_) for (id v : arr_items(list_)) { now.push_back(retain(v)); }
    std::vector<id> old;
    old.swap(e->children);
    for (id v : old) { if (std::find(now.begin(), now.end(), v) == now.end()) orphan(v); release(v); }
    e->children = std::move(now);
    for (id v : e->children) adopt(self, v);
}
bool on_screen(id self) { id v = controller_state(self)->view; return v && send(v, "window"); }
id show_child(id self, id child, id above) {              // puts the child's view under the bar
    id pv = send(self, "view"), cv = send(child, "view");
    view_find(cv)->autoresize = 2 | 16;
    send<void>(cv, "setFrame:", CGRect{{0, 0}, view_find(pv)->bounds.size});
    if (view_find(cv)->superview != pv) view_add(pv, cv, 0);
    if (above) send<void>(pv, "bringSubviewToFront:", above);
    return cv;
}

id tab_bar(id self) {
    id& b = controller_state(self)->props["#tabBar"];
    if (!b) b = send(send_cls(class_named("UITabBar"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, kTabBar}});
    return b;
}
void tab_items(id self) {
    std::vector<id> items;
    for (id v : controller_state(self)->children) items.push_back(send(v, "tabBarItem"));
    set_items(tab_bar(self), arr(items));
}
id tab_child(id self) { VCExt* e = controller_state(self); return e->selected < e->children.size() ? e->children[e->selected] : nullptr; }
void tab_arrange(id self) {
    VCExt* e = controller_state(self);
    if (!e->view) return;
    const CGSize z = view_find(e->view)->bounds.size;
    const double safe = view_safe_insets(e->view).bottom;
    id b = tab_bar(self);
    send<void>(b, "setFrame:", CGRect{{0, z.height - kTabBar - safe}, {z.width, kTabBar + safe}});
    e->bars = {};
    e->bars.bottom = view_find(b)->hidden ? 0 : kTabBar + safe;
    if (view_find(b)->superview != e->view) view_add(e->view, b);
}
void tab_select(id self, NSUInteger i) {
    VCExt* e = controller_state(self);
    if (i >= e->children.size()) return;
    id old = tab_child(self), now = e->children[i];
    e->selected = i;
    bar(tab_bar(self))->selected = static_cast<long>(i);
    layout_changed(tab_bar(self));
    if (!e->view) return;
    const bool live = on_screen(self);
    if (old && old != now && controller_state(old)->view) { if (live) controller_appear(old, false); view_remove(controller_state(old)->view); }
    show_child(self, now, tab_bar(self));
    if (live && old != now) controller_appear(now, true);
}

id nav_bar(id self) {
    id& b = controller_state(self)->props["#navBar"];
    if (!b) { b = send(send_cls(class_named("UINavigationBar"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, kNavBar}}); view_put(b, "#owner", nullptr); }
    return b;
}
std::unordered_map<id, id>& bar_owner() { static auto* m = new std::unordered_map<id, id>(); return *m; }   // weak both ways
void nav_arrange(id self) {
    VCExt* e = controller_state(self);
    if (!e->view) return;
    const CGSize z = view_find(e->view)->bounds.size;
    const double safe = view_safe_insets(e->view).top;
    id b = nav_bar(self);
    bar_owner()[b] = self;
    const bool hidden = e->props.count("#barHidden") && e->props["#barHidden"];
    send<void>(b, "setHidden:", hidden);
    send<void>(b, "setFrame:", CGRect{{0, 0}, {z.width, kNavBar + safe}});
    e->bars = {};
    e->bars.top = hidden ? 0 : kNavBar + safe;
    if (view_find(b)->superview != e->view) view_add(e->view, b);
    std::vector<id> items;
    for (id v : e->children) items.push_back(send(v, "navigationItem"));
    if (bar(b)->items != items) set_items(b, arr(items));
}
void nav_show_top(id self, id old) {
    VCExt* e = controller_state(self);
    if (!e->view || e->children.empty()) return;
    id now = e->children.back();
    const bool live = on_screen(self);
    if (old == now) old = nullptr;
    if (old && controller_state(old)->view) { if (live) controller_appear(old, false); view_remove(controller_state(old)->view); }
    nav_arrange(self);
    show_child(self, now, nav_bar(self));
    if (live && old) controller_appear(now, true);
}
id nav_pop(id self, size_t left) {
    auto& ch = controller_state(self)->children;
    std::vector<id> gone;
    if (left < 1 || ch.size() <= left) return arr(gone);
    id old = ch.back();
    while (ch.size() > left) { gone.insert(gone.begin(), autorelease(ch.back())); ch.pop_back(); }
    nav_show_top(self, old);
    for (id v : gone) orphan(v);
    return arr(gone);
}

}  // namespace

void init_bars() {
    def_class("_UIBarState", "NSObject");
    add_dealloc_hook([](id o) {
        auto& all = live_bars();
        if (auto it = std::find(all.begin(), all.end(), o); it != all.end()) all.erase(it);
        bar_owner().erase(o);
    });

    Class BI = def_class("UIBarItem", "NSObject");
#define ITEM_OBJ(CLS, GET, SET, FIELD)                                            \
    def(CLS, GET, +[](id self, SEL) -> id { return item(self)->FIELD; });         \
    def(CLS, SET, +[](id self, SEL, id v) { keep(item(self)->FIELD, v); items_changed(); });
    ITEM_OBJ(BI, "title", "setTitle:", title)
    ITEM_OBJ(BI, "image", "setImage:", image)
    def(BI, "tag", +[](id self, SEL) -> long { return item(self)->tag; });
    def(BI, "setTag:", +[](id self, SEL, long t) { item(self)->tag = t; });
    def(BI, "isEnabled", +[](id self, SEL) -> bool { return item(self)->enabled; });
    def(BI, "setEnabled:", +[](id self, SEL, bool b) { item(self)->enabled = b; items_changed(); });
    def(BI, "setTitleTextAttributes:forState:", +[](id, SEL, id, NSUInteger) {});
    def(BI, "setImageInsets:", +[](id, SEL, Insets) {});
    def(BI, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        ItemExt* e = item(self);
        keep(e->title, coded(coder, "UITitle"));
        keep(e->image, coded(coder, "UIImage"));
        keep(e->selected, coded(coder, "UISelectedTemplateImage"));
        keep(e->custom, coded(coder, "UICustomView"));
        e->enabled = !send<bool>(coder, "containsValueForKey:", str("UIEnabled")) || send<bool>(coder, "decodeBoolForKey:", str("UIEnabled"));
        if (send<bool>(coder, "decodeBoolForKey:", str("UIIsSystemItem"))) e->system = send<long>(coder, "decodeIntegerForKey:", str("UISystemItem"));
        e->style = send<long>(coder, "decodeIntegerForKey:", str("UIStyle"));
        e->tag = send<long>(coder, "decodeIntegerForKey:", str("UITag"));
        return self;
    });
    Class TI = def_class("UITabBarItem", "UIBarItem");
    ITEM_OBJ(TI, "selectedImage", "setSelectedImage:", selected)
    def(TI, "initWithTitle:image:tag:", +[](id self, SEL, id t, id i, long tag) -> id { ItemExt* e = item(self); keep(e->title, t); keep(e->image, i); e->tag = tag; return self; });
    def(TI, "initWithTitle:image:selectedImage:", +[](id self, SEL, id t, id i, id s) -> id { ItemExt* e = item(self); keep(e->title, t); keep(e->image, i); keep(e->selected, s); return self; });
    for (const char* s : {"setBadgeValue:", "setBadgeColor:", "setStandardAppearance:", "setScrollEdgeAppearance:"}) def(TI, s, +[](id, SEL, id) {});

    Class BBI = def_class("UIBarButtonItem", "UIBarItem");
    ITEM_OBJ(BBI, "customView", "setCustomView:", custom)
    ITEM_OBJ(BBI, "tintColor", "setTintColor:", tint)
    def(BBI, "initWithTitle:style:target:action:", +[](id self, SEL, id t, long style, id target, SEL a) -> id { ItemExt* e = item(self); keep(e->title, t); e->style = style; e->target = target; e->action = a; return self; });
    def(BBI, "initWithImage:style:target:action:", +[](id self, SEL, id i, long style, id target, SEL a) -> id { ItemExt* e = item(self); keep(e->image, i); e->style = style; e->target = target; e->action = a; return self; });
    def(BBI, "initWithBarButtonSystemItem:target:action:", +[](id self, SEL, long s, id target, SEL a) -> id { ItemExt* e = item(self); e->system = s; e->target = target; e->action = a; return self; });
    def(BBI, "initWithCustomView:", +[](id self, SEL, id v) -> id { keep(item(self)->custom, v); return self; });
    def(BBI, "target", +[](id self, SEL) -> id { return item(self)->target; });
    def(BBI, "setTarget:", +[](id self, SEL, id t) { item(self)->target = t; });
    def(BBI, "action", +[](id self, SEL) -> SEL { return item(self)->action; });
    def(BBI, "setAction:", +[](id self, SEL, SEL a) { item(self)->action = a; });
    def(BBI, "style", +[](id self, SEL) -> long { return item(self)->style; });
    def(BBI, "setStyle:", +[](id self, SEL, long s) { item(self)->style = s; });
    def(BBI, "setWidth:", +[](id, SEL, double) {});
    def(BBI, "_fire", +[](id self, SEL) {
        const ItemExt* e = item(self);
        if (e->action) send<void>(send_cls(class_named("UIApplication"), "sharedApplication"), "sendAction:to:from:forEvent:", e->action, e->target, self, nullptr);
    });

    Class NI = def_class("UINavigationItem", "NSObject");
    ITEM_OBJ(NI, "title", "setTitle:", title)
    ITEM_OBJ(NI, "prompt", "setPrompt:", prompt)
    ITEM_OBJ(NI, "titleView", "setTitleView:", title_view)
    ITEM_OBJ(NI, "leftBarButtonItems", "setLeftBarButtonItems:", left)
    ITEM_OBJ(NI, "rightBarButtonItems", "setRightBarButtonItems:", right)
#undef ITEM_OBJ
#define ONE_ITEM(GET, SET, SETA, FIELD)                                                                                             \
    def(NI, GET, +[](id self, SEL) -> id { const auto l = list(item(self)->FIELD); return l.empty() ? nullptr : l.front(); });      \
    def(NI, SET, +[](id self, SEL, id i) { keep(item(self)->FIELD, i ? arr({i}) : nullptr); items_changed(); });                    \
    def(NI, SETA, +[](id self, SEL, id i, bool) { keep(item(self)->FIELD, i ? arr({i}) : nullptr); items_changed(); });
    ONE_ITEM("leftBarButtonItem", "setLeftBarButtonItem:", "setLeftBarButtonItem:animated:", left)
    ONE_ITEM("rightBarButtonItem", "setRightBarButtonItem:", "setRightBarButtonItem:animated:", right)
#undef ONE_ITEM
    def(NI, "initWithTitle:", +[](id self, SEL, id t) -> id { keep(item(self)->title, t); return self; });
    def(NI, "setHidesBackButton:", +[](id self, SEL, bool b) { item(self)->hides_back = b; items_changed(); });
    def(NI, "setHidesBackButton:animated:", +[](id self, SEL, bool b, bool) { item(self)->hides_back = b; items_changed(); });
    for (const char* s : {"setBackBarButtonItem:", "setLargeTitleDisplayMode:", "setSearchController:", "setStandardAppearance:", "setScrollEdgeAppearance:", "setBackButtonTitle:"}) def(NI, s, +[](id, SEL, long) {});
    def(NI, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        ItemExt* e = item(self);
        keep(e->title, coded(coder, "UITitle"));
        keep(e->title_view, coded(coder, "UITitleView"));
        for (auto [one, many, slot] : {std::tuple{"UILeftBarButtonItem", "UILeftBarButtonItems", &e->left}, std::tuple{"UIRightBarButtonItem", "UIRightBarButtonItems", &e->right}}) {
            id all = coded(coder, many), only = all ? nullptr : coded(coder, one);
            keep(*slot, all ? all : only ? arr({only}) : nullptr);
        }
        return self;
    });

    // Colours and metrics a bar takes in one object; the background is what shows.
    Class AP = def_class("UIBarAppearance", "NSObject");
    struct AppearanceExt : Ext { id background = nullptr; ~AppearanceExt() override { release(background); } };
    for (const char* s : {"configureWithDefaultBackground", "configureWithOpaqueBackground"}) def(AP, s, +[](id self, SEL) { keep(ext_get<AppearanceExt>(self)->background, make_color(1, 1, 1, 1)); });
    def(AP, "configureWithTransparentBackground", +[](id self, SEL) { keep(ext_get<AppearanceExt>(self)->background, make_color(0, 0, 0, 0)); });
    def(AP, "backgroundColor", +[](id self, SEL) -> id { return ext_get<AppearanceExt>(self)->background; });
    def(AP, "setBackgroundColor:", +[](id self, SEL, id c) { keep(ext_get<AppearanceExt>(self)->background, c); });
    for (const char* s : {"setShadowColor:", "setShadowImage:", "setBackgroundEffect:", "setBackgroundImage:", "setTitleTextAttributes:", "setLargeTitleTextAttributes:",
                          "setStackedLayoutAppearance:", "setInlineLayoutAppearance:", "setCompactInlineLayoutAppearance:"}) def(AP, s, +[](id, SEL, id) {});
    for (const char* s : {"stackedLayoutAppearance", "inlineLayoutAppearance", "compactInlineLayoutAppearance"}) def(AP, s, +[](id, SEL) -> id { return nullptr; });
    for (const char* s : {"UITabBarAppearance", "UINavigationBarAppearance", "UIToolbarAppearance"}) def_class(s, "UIBarAppearance");

    Class TB = def_class("UITabBar", "UIView"), NB = def_class("UINavigationBar", "UIView"), TO = def_class("UIToolbar", "UIView");
    for (Class c : {TB, NB, TO}) {
        def(c, "items", +[](id self, SEL) -> id { return arr(bar(self)->items); });
        def(c, "setItems:", +[](id self, SEL, id v) { set_items(self, v); });
        def(c, "setItems:animated:", +[](id self, SEL, id v, bool) { set_items(self, v); });
        def(c, "delegate", +[](id self, SEL) -> id { return view_get(self, "delegate"); });
        def(c, "setDelegate:", +[](id self, SEL, id d) { view_put(self, "delegate", d); });
        def(c, "barTintColor", +[](id self, SEL) -> id { return view_get(self, "#barTint"); });
        def(c, "setBarTintColor:", +[](id self, SEL, id v) { view_put(self, "#barTint", v); });
        def(c, "setStandardAppearance:", +[](id self, SEL, id v) { view_put(self, "#appearance", v); });
        def(c, "standardAppearance", +[](id self, SEL) -> id { return view_get(self, "#appearance"); });
        for (const char* s : {"setBarStyle:", "setTranslucent:", "setScrollEdgeAppearance:", "setCompactAppearance:", "setTitleTextAttributes:", "setShadowImage:", "setPrefersLargeTitles:",
                              "setUnselectedItemTintColor:", "setBackgroundImage:", "setItemPositioning:"}) def(c, s, +[](id, SEL, long) {});
        def(c, "setBackgroundImage:forBarMetrics:", +[](id, SEL, id, long) {});
    }
    def(TB, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UITabBar", coder);
        if (self) { bar(self); if (id c = view_find(self)->background) view_put(self, "#barTint", c); if (id i = coded(coder, "UIItems")) set_items(self, i); }
        return self;
    });
    def(NB, "initWithCoder:", +[](id self, SEL, id coder) -> id { self = super_coder(self, "UINavigationBar", coder); if (self) { bar(self); if (id i = coded(coder, "UIItems")) set_items(self, i); } return self; });
    def(TO, "initWithCoder:", +[](id self, SEL, id coder) -> id { self = super_coder(self, "UIToolbar", coder); if (self) { bar(self); if (id i = coded(coder, "UIItems")) set_items(self, i); } return self; });
    def(TB, "layoutSubviews", +[](id self, SEL) { tab_layout(self); });
    def(NB, "layoutSubviews", +[](id self, SEL) { nav_layout(self); });
    def(TO, "layoutSubviews", +[](id self, SEL) { tool_layout(self); });
    for (Class c : {TB, NB, TO}) {
        def(c, "sizeThatFits:", +[](id self, SEL, CGSize z) -> CGSize { return {z.width, is_kind(self, "UITabBar") ? kTabBar : kNavBar}; });
        def(c, "intrinsicContentSize", +[](id self, SEL) -> CGSize { return {-1, is_kind(self, "UITabBar") ? kTabBar : kNavBar}; });
    }
    def(TB, "selectedItem", +[](id self, SEL) -> id { BarExt* b = bar(self); return b->selected >= 0 && b->selected < static_cast<long>(b->items.size()) ? b->items[b->selected] : nullptr; });
    def(TB, "setSelectedItem:", +[](id self, SEL, id i) { BarExt* b = bar(self); auto it = std::find(b->items.begin(), b->items.end(), i); b->selected = it == b->items.end() ? -1 : it - b->items.begin(); layout_changed(self); });
    for (const char* s : {"touchesBegan:withEvent:", "touchesMoved:withEvent:", "touchesCancelled:withEvent:"}) def(TB, s, +[](id, SEL, id, id) {});
    def(TB, "touchesEnded:withEvent:", +[](id self, SEL, id touches, id) {
        BarExt* b = bar(self);
        const CGPoint p = send<CGPoint>(send(touches, "anyObject"), "locationInView:", self);
        const CGSize z = view_find(self)->bounds.size;
        if (b->items.empty() || p.x < 0 || p.x >= z.width || p.y < -10) return;
        const long i = static_cast<long>(p.x / (z.width / static_cast<double>(b->items.size())));
        id tapped = b->items[static_cast<size_t>(i)];
        if (!item(tapped)->enabled) return;
        if (auto owner = bar_owner().find(self); owner != bar_owner().end()) { send<void>(owner->second, "_tabTapped:", i); return; }
        b->selected = i;
        layout_changed(self);
        if (id d = view_get(self, "delegate"); d && responds(d, sel("tabBar:didSelectItem:"))) send<void>(d, "tabBar:didSelectItem:", self, tapped);
    });
    def(NB, "topItem", +[](id self, SEL) -> id { auto& i = bar(self)->items; return i.empty() ? nullptr : i.back(); });
    def(NB, "backItem", +[](id self, SEL) -> id { auto& i = bar(self)->items; return i.size() < 2 ? nullptr : i[i.size() - 2]; });
    def(NB, "pushNavigationItem:animated:", +[](id self, SEL, id i, bool) { bar(self)->items.push_back(retain(i)); ++g_changes; layout_changed(self); });
    def(NB, "popNavigationItemAnimated:", +[](id self, SEL, bool) -> id { auto& i = bar(self)->items; if (i.empty()) return nullptr; id v = i.back(); i.pop_back(); ++g_changes; layout_changed(self); return autorelease(v); });
    def(NB, "_back", +[](id self, SEL) {
        if (auto owner = bar_owner().find(self); owner != bar_owner().end()) send(owner->second, "popViewControllerAnimated:", true);
        else send(self, "popNavigationItemAnimated:", true);
    });

    Class TC = def_class("UITabBarController", "UIViewController");
    def(TC, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UITabBarController", coder);
        if (!self) return nullptr;
        if (id b = coded(coder, "UITabBar")) { id& slot = controller_state(self)->props["#tabBar"]; keep(slot, b); send<void>(b, "setDelegate:", nullptr); send<void>(b, "setTranslatesAutoresizingMaskIntoConstraints:", true); }
        id all = coded(coder, "UIViewControllers");
        if (!all) all = coded(coder, "UIChildViewControllers");
        if (all) send<void>(self, "setViewControllers:", all);
        return self;
    });
    def(TC, "loadView", +[](id self, SEL) {
        root_view(self);
        bar_owner()[tab_bar(self)] = self;
        tab_arrange(self);
        if (id c = tab_child(self)) show_child(self, c, tab_bar(self));
    });
    def(TC, "viewDidLayoutSubviews", +[](id self, SEL) { tab_arrange(self); });
    def(TC, "viewWillLayoutSubviews", +[](id self, SEL) { tab_arrange(self); });
    def(TC, "viewSafeAreaInsetsDidChange", +[](id self, SEL) { tab_arrange(self); });
    def(TC, "viewWillAppear:", +[](id self, SEL, bool) { tab_arrange(self); });
    auto set_all = [](id self, id all) {
        set_children(self, all);
        tab_items(self);
        VCExt* e = controller_state(self);
        if (e->selected >= e->children.size()) e->selected = 0;
        if (e->view && !e->children.empty()) tab_select(self, e->selected);
    };
    static auto set_tabs = set_all;
    def(TC, "setViewControllers:", +[](id self, SEL, id all) { set_tabs(self, all); });
    def(TC, "setViewControllers:animated:", +[](id self, SEL, id all, bool) { set_tabs(self, all); });
    def(TC, "viewControllers", +[](id self, SEL) -> id { return arr(controller_state(self)->children); });
    def(TC, "tabBar", +[](id self, SEL) -> id { return tab_bar(self); });
    def(TC, "delegate", +[](id self, SEL) -> id { return controller_state(self)->props["#delegate"]; });
    def(TC, "setDelegate:", +[](id self, SEL, id d) { keep(controller_state(self)->props["#delegate"], d); });
    def(TC, "selectedIndex", +[](id self, SEL) -> NSUInteger { return controller_state(self)->selected; });
    def(TC, "setSelectedIndex:", +[](id self, SEL, NSUInteger i) { tab_select(self, i); });
    def(TC, "selectedViewController", +[](id self, SEL) -> id { return tab_child(self); });
    def(TC, "setSelectedViewController:", +[](id self, SEL, id vc) { auto& ch = controller_state(self)->children; if (auto it = std::find(ch.begin(), ch.end(), vc); it != ch.end()) tab_select(self, static_cast<NSUInteger>(it - ch.begin())); });
    def(TC, "setCustomizableViewControllers:", +[](id, SEL, id) {});
    def(TC, "_tabTapped:", +[](id self, SEL, long i) {
        VCExt* e = controller_state(self);
        if (i < 0 || static_cast<size_t>(i) >= e->children.size()) return;
        id to = e->children[static_cast<size_t>(i)], d = e->props["#delegate"];
        if (d && responds(d, sel("tabBarController:shouldSelectViewController:")) && !send<bool>(d, "tabBarController:shouldSelectViewController:", self, to)) return;
        send<void>(self, "setSelectedIndex:", static_cast<NSUInteger>(i));
        if (d && responds(d, sel("tabBarController:didSelectViewController:"))) send<void>(d, "tabBarController:didSelectViewController:", self, to);
    });

    Class NC = def_class("UINavigationController", "UIViewController");
    def(NC, "initWithRootViewController:", +[](id self, SEL, id root) -> id {
        self = send(self, "initWithNibName:bundle:", nullptr, nullptr);
        if (self && root) set_children(self, arr({root}));
        return self;
    });
    def(NC, "initWithNavigationBarClass:toolbarClass:", +[](id self, SEL, Class, Class) -> id { return send(self, "initWithNibName:bundle:", nullptr, nullptr); });
    def(NC, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        self = super_coder(self, "UINavigationController", coder);
        if (!self) return nullptr;
        if (id b = coded(coder, "UINavigationBar")) keep(controller_state(self)->props["#navBar"], b);
        if (send<bool>(coder, "decodeBoolForKey:", str("UINavigationBarHidden"))) send<void>(self, "setNavigationBarHidden:", true);
        id all = coded(coder, "UIViewControllers");
        if (!all) all = coded(coder, "UIChildViewControllers");
        if (all) set_children(self, all);
        return self;
    });
    def(NC, "loadView", +[](id self, SEL) {
        root_view(self);
        nav_arrange(self);
        nav_show_top(self, nullptr);
    });
    for (const char* s : {"viewDidLayoutSubviews", "viewWillLayoutSubviews", "viewSafeAreaInsetsDidChange"}) def(NC, s, +[](id self, SEL) { nav_arrange(self); });
    def(NC, "viewWillAppear:", +[](id self, SEL, bool) { nav_arrange(self); });
    def(NC, "pushViewController:animated:", +[](id self, SEL, id vc, bool) {
        auto& ch = controller_state(self)->children;
        if (!vc || std::find(ch.begin(), ch.end(), vc) != ch.end()) return;
        id old = ch.empty() ? nullptr : ch.back();
        ch.push_back(retain(vc));
        adopt(self, vc);
        nav_show_top(self, old);
        if (!old && on_screen(self)) controller_appear(vc, true);
    });
    def(NC, "popViewControllerAnimated:", +[](id self, SEL, bool) -> id { const auto gone = arr_items(nav_pop(self, controller_state(self)->children.size() - 1)); return gone.empty() ? nullptr : gone.front(); });
    def(NC, "popToRootViewControllerAnimated:", +[](id self, SEL, bool) -> id { return nav_pop(self, 1); });
    def(NC, "popToViewController:animated:", +[](id self, SEL, id vc, bool) -> id {
        auto& ch = controller_state(self)->children;
        auto it = std::find(ch.begin(), ch.end(), vc);
        return it == ch.end() ? nullptr : nav_pop(self, static_cast<size_t>(it - ch.begin()) + 1);
    });
    auto set_stack = +[](id self, SEL, id all, bool) {
        auto& ch = controller_state(self)->children;
        id old = ch.empty() ? nullptr : autorelease(retain(ch.back()));
        set_children(self, all);
        nav_show_top(self, old);
    };
    def(NC, "setViewControllers:animated:", set_stack);
    def(NC, "setViewControllers:", +[](id self, SEL, id all) { send<void>(self, "setViewControllers:animated:", all, false); });
    def(NC, "viewControllers", +[](id self, SEL) -> id { return arr(controller_state(self)->children); });
    for (const char* s : {"topViewController", "visibleViewController", "selectedViewController"}) def(NC, s, +[](id self, SEL) -> id { auto& ch = controller_state(self)->children; return ch.empty() ? nullptr : ch.back(); });
    def(NC, "navigationBar", +[](id self, SEL) -> id { return nav_bar(self); });
    def(NC, "isNavigationBarHidden", +[](id self, SEL) -> bool { return controller_state(self)->props["#barHidden"] != nullptr; });
    def(NC, "setNavigationBarHidden:", +[](id self, SEL, bool b) { send<void>(self, "setNavigationBarHidden:animated:", b, false); });
    def(NC, "setNavigationBarHidden:animated:", +[](id self, SEL, bool b, bool) { keep(controller_state(self)->props["#barHidden"], b ? num_b(true) : nullptr); nav_arrange(self); });
    for (const char* s : {"setToolbarHidden:", "setHidesBarsOnSwipe:", "setHidesBarsOnTap:"}) def(NC, s, +[](id, SEL, bool) {});
    def(NC, "setToolbarHidden:animated:", +[](id, SEL, bool, bool) {});
    def(NC, "toolbar", +[](id, SEL) -> id { return nullptr; });
    def(NC, "interactivePopGestureRecognizer", +[](id, SEL) -> id { return nullptr; });
    def(NC, "delegate", +[](id self, SEL) -> id { return controller_state(self)->props["#delegate"]; });
    def(NC, "setDelegate:", +[](id self, SEL, id d) { keep(controller_state(self)->props["#delegate"], d); });
}

}  // namespace app
