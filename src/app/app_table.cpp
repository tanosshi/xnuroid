// UITableView and UITableViewCell: rows, headers and footers from the data source, built as they scroll into view.
#include <algorithm>
#include <cmath>

#include "app_view.hpp"

namespace app {

namespace {

constexpr double kMargin = 16, kAutomatic = -1;

struct Item { enum Kind { Row, Header, Footer } kind; long section, row; double y, height; id view; };
struct Table : Ext {
    std::vector<Item> items;
    std::unordered_map<std::string, std::vector<id>> spare;   // cells that scrolled away, by reuse identifier
    std::unordered_map<std::string, Class> classes;
    std::vector<std::pair<long, long>> selected;
    double row = 44, header = kAutomatic, footer = kAutomatic, width = 0;
    long style = 0, separator = 1;
    id separator_color = nullptr, top = nullptr, bottom = nullptr;
    id pressed = nullptr;                                 // weak: the cell under the finger
    bool stale = true, selectable = true, loading = false;
    ~Table() override {
        for (Item& i : items) release(i.view);
        for (auto& s : spare) for (id c : s.second) release(c);
        release(separator_color); release(top); release(bottom);
    }
};
Table* table(id v) {
    id& holder = view_find(v)->props["#table"];
    if (!holder) holder = alloc(class_named("_UITableState"));
    return ext_get<Table>(holder);
}
bool is_table(id v) { static const Class C = class_named("UITableView"); return is_kind(v, C); }
bool is_cell(id v) { static const Class C = class_named("UITableViewCell"); return is_kind(v, C); }

id path_of(long section, long row) { return send_cls(class_named("NSIndexPath"), "indexPathForRow:inSection:", row, section); }
std::pair<long, long> at_path(id path) { return path ? std::pair<long, long>{send<long>(path, "section"), send<long>(path, "row")} : std::pair<long, long>{-1, -1}; }
id asked(id tv, const char* what) {                       // whoever implements it: delegate first, then data source
    for (const char* who : {"delegate", "dataSource"}) if (id o = view_get(tv, who); o && responds(o, sel(what))) return o;
    return nullptr;
}
double sane(double h, double fallback) { return std::isfinite(h) && h >= 0 && h < 20000 ? h : fallback; }

id make_label_header(const std::string& text, bool grouped, bool footer) {
    id box = autorelease(send(send_cls(class_named("UIView"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}}));
    id label = autorelease(send(send_cls(class_named("UILabel"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}}));
    send<void>(label, "setText:", str(text));
    send<void>(label, "setNumberOfLines:", 0L);
    send<void>(label, "setFont:", grouped ? send_cls(class_named("UIFont"), "systemFontOfSize:", 13.0) : send_cls(class_named("UIFont"), "boldSystemFontOfSize:", 17.0));
    send<void>(label, "setTextColor:", grouped || footer ? make_color(0.43, 0.43, 0.45, 1) : make_color(0, 0, 0, 1));
    if (!grouped) view_find(box)->background = retain(make_color(0.97, 0.97, 0.97, 1));
    view_add(box, label);
    view_find(label)->autoresize = 2 | 16;
    view_place(label, {{kMargin, 0}, {-2 * kMargin, 0}});
    return box;
}

// Measures every section. Views are only asked for once they are about to be seen, except headers and footers whose
// height comes from themselves.
void measure(id tv) {
    Table* t = table(tv);
    ViewExt* e = view_find(tv);
    t->stale = false;
    t->loading = true;
    for (Item& i : t->items) {
        if (!i.view) continue;
        view_remove(i.view);
        if (i.kind == Item::Row) { send<void>(i.view, "prepareForReuse"); t->spare[utf8(send(i.view, "reuseIdentifier"))].push_back(i.view); }
        else release(i.view);
    }
    t->items.clear();
    id ds = view_get(tv, "dataSource");
    const double width = t->width = e->bounds.size.width;
    const bool grouped = t->style != 0;
    double y = 0;
    auto place = [&](id extra) {
        if (!extra) return;
        const double h = view_find(extra)->bounds.size.height;
        view_place(extra, {{0, y}, {width, h}});
        if (view_find(extra)->superview != tv) view_add(tv, extra, 0);
        y += h;
    };
    place(t->top);
    const long sections = ds && responds(ds, sel("numberOfSectionsInTableView:")) ? send<long>(ds, "numberOfSectionsInTableView:", tv) : ds ? 1 : 0;
    auto edge = [&](long s, Item::Kind kind) {
        const bool head = kind == Item::Header;
        const char* height_sel = head ? "tableView:heightForHeaderInSection:" : "tableView:heightForFooterInSection:";
        const char* view_sel = head ? "tableView:viewForHeaderInSection:" : "tableView:viewForFooterInSection:";
        id view = nullptr;
        std::string title;
        if (id o = asked(tv, view_sel)) view = send(o, view_sel, tv, s);
        if (!view) if (const char* q = head ? "tableView:titleForHeaderInSection:" : "tableView:titleForFooterInSection:"; id o = asked(tv, q)) title = utf8(send(o, q, tv, s));
        if (!view && !title.empty()) view = make_label_header(title, grouped, !head);
        const double set = head ? t->header : t->footer;
        double natural = grouped ? (head && !s ? 35 : 18) : 0;
        if (view) {
            const double fits = send<CGSize>(view, "sizeThatFits:", CGSize{width, 0}).height;
            natural = !title.empty() ? (grouped ? 38 : 28) : std::max(28.0, sane(fits, 28));
        }
        double h = set >= 0 && view ? set : natural;
        if (id o = asked(tv, height_sel)) h = sane(send<double>(o, height_sel, tv, s), h);
        if (h <= 0) return;
        t->items.push_back({kind, s, 0, y, h, retain(view)});
        y += h;
    };
    id tall = asked(tv, "tableView:heightForRowAtIndexPath:");
    for (long s = 0; s < sections; ++s) {
        edge(s, Item::Header);
        const long rows = ds ? send<long>(ds, "tableView:numberOfRowsInSection:", tv, s) : 0;
        for (long r = 0; r < rows; ++r) {
            double h = t->row >= 0 ? t->row : 44;
            if (tall) h = sane(send<double>(tall, "tableView:heightForRowAtIndexPath:", tv, path_of(s, r)), h);
            t->items.push_back({Item::Row, s, r, y, h, nullptr});
            y += h;
        }
        edge(s, Item::Footer);
    }
    place(t->bottom);
    e->content = {width, y};
    t->loading = false;
    const Insets in = scroll_inset(tv);
    const double most = std::max(-in.top, y + in.bottom - e->bounds.size.height);
    if (e->bounds.origin.y > most) scroll_set_offset(tv, {e->bounds.origin.x, most}, false);
}

bool is_selected(Table* t, long s, long r) { return std::find(t->selected.begin(), t->selected.end(), std::pair<long, long>{s, r}) != t->selected.end(); }

// Gives every item in sight its view, takes the others' away, and pins the header of a plain table's top section.
void tile(id tv) {
    Table* t = table(tv);
    ViewExt* e = view_find(tv);
    if (t->loading) return;
    const double lo = e->bounds.origin.y, hi = lo + e->bounds.size.height;
    auto it = std::lower_bound(t->items.begin(), t->items.end(), lo, [](const Item& i, double y) { return i.y + i.height <= y; });
    const size_t first = static_cast<size_t>(it - t->items.begin());
    size_t last = first;
    while (last < t->items.size() && t->items[last].y < hi) ++last;
    for (size_t k = 0; k < t->items.size(); ++k) {
        Item& i = t->items[k];
        if (!i.view || (k >= first && k < last)) continue;
        if (i.kind != Item::Row) { if (view_find(i.view)->superview) view_remove(i.view); continue; }
        id cell = i.view;
        i.view = nullptr;
        view_remove(cell);
        send<void>(cell, "prepareForReuse");
        t->spare[utf8(send(cell, "reuseIdentifier"))].push_back(cell);
    }
    id ds = view_get(tv, "dataSource");
    for (size_t k = first; k < last; ++k) {
        const Item now = t->items[k];
        id v = now.view;
        if (now.kind == Item::Row && !v) {
            id path = path_of(now.section, now.row);
            v = ds ? send(ds, "tableView:cellForRowAtIndexPath:", tv, path) : nullptr;
            if (k >= t->items.size() || t->stale) return;     // the data source reloaded the table under us
            if (!v) continue;
            t->items[k].view = retain(v);
            view_put(v, "#line", t->separator ? (t->separator_color ? t->separator_color : make_color(0.78, 0.78, 0.8, 1)) : nullptr);
            send<void>(v, "setSelected:animated:", is_selected(t, now.section, now.row), false);
            if (id o = asked(tv, "tableView:willDisplayCell:forRowAtIndexPath:")) send<void>(o, "tableView:willDisplayCell:forRowAtIndexPath:", tv, v, path);
        }
        if (!v) continue;
        double y = now.y;
        if (now.kind == Item::Header && t->style == 0) {
            double end = e->content.height;
            for (size_t n = k + 1; n < t->items.size(); ++n) if (t->items[n].section != now.section) { end = t->items[n].y; break; }
            y = std::min(std::max(y, lo), end - now.height);
        }
        const CGRect f{{0, y}, {e->bounds.size.width, now.height}};
        send<void>(v, "setFrame:", f);
        if (view_find(v)->superview != tv) view_add(tv, v, now.kind == Item::Row ? 0 : -1);
    }
    if (t->style == 0 && first < t->items.size()) {       // the header of the section on top may itself be out of sight
        const long s = t->items[first].section;
        for (size_t k = first; k-- > 0 && t->items[k].section == s;) {
            Item& i = t->items[k];
            if (i.kind != Item::Header || !i.view) continue;
            double end = e->content.height;
            for (size_t n = first; n < t->items.size(); ++n) if (t->items[n].section != s) { end = t->items[n].y; break; }
            send<void>(i.view, "setFrame:", CGRect{{0, std::min(lo, end - i.height)}, {e->bounds.size.width, i.height}});
            if (view_find(i.view)->superview != tv) view_add(tv, i.view, -1);
        }
    }
}

Item* row_item(id tv, id path) {
    const auto [s, r] = at_path(path);
    for (Item& i : table(tv)->items) if (i.kind == Item::Row && i.section == s && i.row == r) return &i;
    return nullptr;
}
id path_of_cell(id tv, id cell) {
    for (const Item& i : table(tv)->items) if (i.kind == Item::Row && i.view == cell) return path_of(i.section, i.row);
    return nullptr;
}
void select(id tv, long s, long r, bool on) {
    Table* t = table(tv);
    auto it = std::find(t->selected.begin(), t->selected.end(), std::pair<long, long>{s, r});
    if (on == (it != t->selected.end())) return;
    if (on) t->selected.push_back({s, r}); else t->selected.erase(it);
    for (Item& i : t->items) if (i.kind == Item::Row && i.section == s && i.row == r && i.view) send<void>(i.view, "setSelected:animated:", on, false);
}

// ---- cells ----
struct Cell : Ext {
    long style = 0, accessory = 0, selection = 1;
    id reuse = nullptr;
    bool selected = false, highlighted = false;
    ~Cell() override { release(reuse); }
};
Cell* cell(id v) {
    id& holder = view_find(v)->props["#cell"];
    if (!holder) holder = alloc(class_named("_UITableState"));
    return ext_get<Cell>(holder);
}
id part(id self, const char* key, const char* cls, id parent) {
    if (id v = view_get(self, key)) return v;
    id v = autorelease(send(send_cls(class_named(cls), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}}));
    view_put(self, key, v);
    view_add(parent, v);
    return v;
}
id cell_content(id self) { return part(self, "#content", "UIView", self); }
void cell_refresh(id self) {                              // the grey behind a pressed or selected row
    const Cell* c = cell(self);
    const bool lit = (c->selected || c->highlighted) && c->selection != 0;
    id back = view_get(self, "#pressed");
    if (!back && lit) { back = part(self, "#pressed", "UIView", self); view_find(back)->interaction = false; send<void>(back, "setBackgroundColor:", make_color(0.82, 0.82, 0.84, 1)); send<void>(self, "sendSubviewToBack:", back); }
    if (back) { view_place(back, view_find(self)->bounds); send<void>(back, "setHidden:", !lit); }
}
void cell_layout(id self) {
    Cell* c = cell(self);
    const CGSize z = view_find(self)->bounds.size;
    double right = z.width;
    id custom = view_get(self, "accessoryView"), mark = view_get(self, "#mark");
    const bool chevron = c->accessory == 1 || c->accessory == 2;
    if (!custom && c->accessory && !mark) {
        mark = glyph_view(chevron ? Glyph::Chevron : c->accessory == 3 ? Glyph::Check : Glyph::Info, chevron ? 13 : 20, chevron ? make_color(0.77, 0.77, 0.78, 1) : make_color(0, 0.48, 1, 1));
        view_put(self, "#mark", mark);
        view_add(self, mark);
    }
    if (mark) send<void>(mark, "setHidden:", custom || !c->accessory);
    if (id a = custom ? custom : c->accessory ? mark : nullptr) {
        const CGSize s = view_find(a)->bounds.size;
        right = z.width - kMargin - s.width;
        view_place(a, {{right, (z.height - s.height) / 2}, s});
        right -= 8;
    }
    id content = cell_content(self);
    send<void>(content, "setFrame:", CGRect{{0, 0}, {right, z.height}});
    double left = kMargin;
    if (id image = view_get(self, "#image"); image && view_get(image, "image")) {
        const CGSize s = send<CGSize>(view_get(image, "image"), "size");
        const double k = std::min(1.0, z.height / std::max(1.0, s.height));
        view_place(image, {{left, (z.height - s.height * k) / 2}, {s.width * k, s.height * k}});
        left += s.width * k + kMargin;
    }
    id text = view_get(self, "#text"), detail = view_get(self, "#detail");
    const double room = std::max(0.0, right - left - (right == z.width ? kMargin : 0));
    const CGSize a = text ? send<CGSize>(text, "sizeThatFits:", CGSize{room, 0}) : CGSize{0, 0}, b = detail ? send<CGSize>(detail, "sizeThatFits:", CGSize{room, 0}) : CGSize{0, 0};
    if (c->style == 3) {                                  // subtitle: one above the other
        const double top = (z.height - a.height - b.height) / 2;
        if (text) view_place(text, {{left, top}, {room, a.height}});
        if (detail) view_place(detail, {{left, top + a.height}, {room, b.height}});
    } else {
        if (text) view_place(text, {{left, 0}, {detail && b.width > 0 ? std::min(a.width + 1, room) : room, z.height}});
        if (detail && b.width > 0) view_place(detail, {{left + std::max(0.0, room - b.width - 1), 0}, {std::min(b.width + 1, room), z.height}});
    }
    id line = view_get(self, "#lineView"), color = view_get(self, "#line");
    if (color && !line) { line = part(self, "#lineView", "UIView", self); view_find(line)->interaction = false; }
    if (line) {
        send<void>(line, "setHidden:", !color);
        if (color) send<void>(line, "setBackgroundColor:", color);
        const double thin = 1 / screen_scale();
        view_place(line, {{left, z.height - thin}, {z.width - left, thin}});
        send<void>(self, "bringSubviewToFront:", line);
    }
    cell_refresh(self);
}

}  // namespace

void table_sweep(id v, int depth) {
    ViewExt* e = view_find(v);
    if (!e || depth > 32) return;
    if (is_table(v) && e->bounds.size.width > 0) {
        if (table(v)->stale || table(v)->width != e->bounds.size.width) measure(v);
        tile(v);
    }
    const std::vector<id> kids = e->subviews;
    for (id k : kids) retain(k);
    for (id k : kids) { if (!e->hidden) table_sweep(k, depth + 1); release(k); }
}

// A row lights up under the finger and is selected when it lifts, unless a control or a scroll took the touch.
void table_touch(id touched, TouchPhase phase) {
    id c = touched;
    while (c && !is_cell(c)) { if (is_control(c)) return; c = view_find(c) ? view_find(c)->superview : nullptr; }
    id tv = c;
    while (tv && !is_table(tv)) tv = view_find(tv) ? view_find(tv)->superview : nullptr;
    if (!tv) return;
    Table* t = table(tv);
    if (phase == TouchPhase::Moved || !t->selectable) return;
    if (phase == TouchPhase::Began) { t->pressed = c; send<void>(c, "setHighlighted:animated:", true, false); return; }
    if (t->pressed != c) return;
    t->pressed = nullptr;
    send<void>(c, "setHighlighted:animated:", false, false);
    id path = path_of_cell(tv, c);
    if (phase != TouchPhase::Ended || !path) return;
    retain(tv);
    if (id o = asked(tv, "tableView:willSelectRowAtIndexPath:")) path = send(o, "tableView:willSelectRowAtIndexPath:", tv, path);
    if (path) {
        const auto [s, r] = at_path(path);
        for (auto [os, orow] : std::vector<std::pair<long, long>>(t->selected)) {
            if (os == s && orow == r) continue;
            select(tv, os, orow, false);
            if (id o = asked(tv, "tableView:didDeselectRowAtIndexPath:")) send<void>(o, "tableView:didDeselectRowAtIndexPath:", tv, path_of(os, orow));
        }
        select(tv, s, r, true);
        if (id o = asked(tv, "tableView:didSelectRowAtIndexPath:")) send<void>(o, "tableView:didSelectRowAtIndexPath:", tv, path);
    }
    release(tv);
}

void init_tables() {
    def_class("_UITableState", "NSObject");
    Class T = def_class("UITableView", "UIScrollView");
    def(T, "initWithFrame:style:", +[](id self, SEL, CGRect r, long style) -> id {
        self = send(self, "initWithFrame:", r);
        if (self) send<void>(self, "setStyle:", style);
        return self;
    });
    def(T, "style", +[](id self, SEL) -> long { return table(self)->style; });
    def(T, "setStyle:", +[](id self, SEL, long s) { table(self)->style = s; if (s && !view_find(self)->background) send<void>(self, "setBackgroundColor:", make_color(0.95, 0.95, 0.97, 1)); });
#define RELOAD(SET, KEY) def(T, SET, +[](id self, SEL, id v) { view_put(self, KEY, v); table(self)->stale = true; });
    RELOAD("setDataSource:", "dataSource")
    RELOAD("setDelegate:", "delegate")
#undef RELOAD
    def(T, "dataSource", +[](id self, SEL) -> id { return view_get(self, "dataSource"); });
    def(T, "reloadData", +[](id self, SEL) { Table* t = table(self); t->stale = true; t->selected.clear(); });
    for (const char* s : {"beginUpdates", "endUpdates"}) def(T, s, +[](id self, SEL) { table(self)->stale = true; });
    def(T, "performBatchUpdates:completion:", +[](id self, SEL, id updates, id done) {
        void* block_invoke_ptr(id);
        if (updates) reinterpret_cast<void (*)(id)>(block_invoke_ptr(updates))(updates);
        table(self)->stale = true;
        if (done) reinterpret_cast<void (*)(id, bool)>(block_invoke_ptr(done))(done, true);
    });
    for (const char* s : {"insertRowsAtIndexPaths:withRowAnimation:", "deleteRowsAtIndexPaths:withRowAnimation:", "reloadRowsAtIndexPaths:withRowAnimation:",
                          "insertSections:withRowAnimation:", "deleteSections:withRowAnimation:", "reloadSections:withRowAnimation:"})
        def(T, s, +[](id self, SEL, id, long) { table(self)->stale = true; });
#define HEIGHT(GET, SET, FIELD)                                                                       \
    def(T, GET, +[](id self, SEL) -> double { return table(self)->FIELD; });                          \
    def(T, SET, +[](id self, SEL, double h) { Table* t = table(self); t->FIELD = h; t->stale = true; });
    HEIGHT("rowHeight", "setRowHeight:", row)
    HEIGHT("sectionHeaderHeight", "setSectionHeaderHeight:", header)
    HEIGHT("sectionFooterHeight", "setSectionFooterHeight:", footer)
#undef HEIGHT
    for (const char* s : {"setEstimatedRowHeight:", "setEstimatedSectionHeaderHeight:", "setEstimatedSectionFooterHeight:", "setSectionHeaderTopPadding:"}) def(T, s, +[](id, SEL, double) {});
    def(T, "separatorStyle", +[](id self, SEL) -> long { return table(self)->separator; });
    def(T, "setSeparatorStyle:", +[](id self, SEL, long s) { table(self)->separator = s; table(self)->stale = true; });
    def(T, "separatorColor", +[](id self, SEL) -> id { return table(self)->separator_color; });
    def(T, "setSeparatorColor:", +[](id self, SEL, id c) { Table* t = table(self); retain(c); release(t->separator_color); t->separator_color = c; t->stale = true; });
    def(T, "allowsSelection", +[](id self, SEL) -> bool { return table(self)->selectable; });
    def(T, "setAllowsSelection:", +[](id self, SEL, bool b) { table(self)->selectable = b; });
#define EXTRA(GET, SET, FIELD)                                                                        \
    def(T, GET, +[](id self, SEL) -> id { return table(self)->FIELD; });                              \
    def(T, SET, +[](id self, SEL, id v) { Table* t = table(self); if (t->FIELD) view_remove(t->FIELD); retain(v); release(t->FIELD); t->FIELD = v; t->stale = true; });
    EXTRA("tableHeaderView", "setTableHeaderView:", top)
    EXTRA("tableFooterView", "setTableFooterView:", bottom)
#undef EXTRA
    for (const char* s : {"setBackgroundView:", "setEditing:", "setAllowsMultipleSelection:", "setSeparatorInset:", "setCellLayoutMarginsFollowReadableWidth:", "setPrefetchDataSource:"}) def(T, s, +[](id, SEL, long) {});

    def(T, "registerClass:forCellReuseIdentifier:", +[](id self, SEL, Class c, id name) { table(self)->classes[utf8(name)] = c; });
    def(T, "dequeueReusableCellWithIdentifier:", +[](id self, SEL, id name) -> id {
        Table* t = table(self);
        auto it = t->spare.find(utf8(name));
        if (it != t->spare.end() && !it->second.empty()) { id c = it->second.back(); it->second.pop_back(); return autorelease(c); }
        auto made = t->classes.find(utf8(name));
        return made == t->classes.end() ? nullptr : autorelease(send(send_cls(made->second, "alloc"), "initWithStyle:reuseIdentifier:", 0L, name));
    });
    def(T, "dequeueReusableCellWithIdentifier:forIndexPath:", +[](id self, SEL, id name, id) -> id { return send(self, "dequeueReusableCellWithIdentifier:", name); });
    def(T, "numberOfSections", +[](id self, SEL) -> long { if (table(self)->stale) measure(self); long n = 0; for (const Item& i : table(self)->items) n = std::max(n, i.section + 1); return n; });
    def(T, "numberOfRowsInSection:", +[](id self, SEL, long s) -> long { if (table(self)->stale) measure(self); long n = 0; for (const Item& i : table(self)->items) n += i.kind == Item::Row && i.section == s; return n; });
    def(T, "cellForRowAtIndexPath:", +[](id self, SEL, id path) -> id { Item* i = row_item(self, path); return i ? i->view : nullptr; });
    def(T, "indexPathForCell:", +[](id self, SEL, id c) -> id { return path_of_cell(self, c); });
    def(T, "rectForRowAtIndexPath:", +[](id self, SEL, id path) -> CGRect {
        if (table(self)->stale) measure(self);
        Item* i = row_item(self, path);
        return i ? CGRect{{0, i->y}, {view_find(self)->bounds.size.width, i->height}} : CGRect{{0, 0}, {0, 0}};
    });
    def(T, "indexPathForRowAtPoint:", +[](id self, SEL, CGPoint p) -> id {
        for (const Item& i : table(self)->items) if (i.kind == Item::Row && p.y >= i.y && p.y < i.y + i.height) return path_of(i.section, i.row);
        return nullptr;
    });
    def(T, "visibleCells", +[](id self, SEL) -> id { std::vector<id> out; for (const Item& i : table(self)->items) if (i.kind == Item::Row && i.view) out.push_back(i.view); return arr(out); });
    def(T, "indexPathsForVisibleRows", +[](id self, SEL) -> id { std::vector<id> out; for (const Item& i : table(self)->items) if (i.kind == Item::Row && i.view) out.push_back(path_of(i.section, i.row)); return arr(out); });
    def(T, "indexPathForSelectedRow", +[](id self, SEL) -> id { auto& s = table(self)->selected; return s.empty() ? nullptr : path_of(s.front().first, s.front().second); });
    def(T, "selectRowAtIndexPath:animated:scrollPosition:", +[](id self, SEL, id path, bool, long) {
        for (auto [s, r] : std::vector<std::pair<long, long>>(table(self)->selected)) select(self, s, r, false);
        if (path) { const auto [s, r] = at_path(path); select(self, s, r, true); }
    });
    def(T, "deselectRowAtIndexPath:animated:", +[](id self, SEL, id path, bool) { const auto [s, r] = at_path(path); select(self, s, r, false); });
    def(T, "scrollToRowAtIndexPath:atScrollPosition:animated:", +[](id self, SEL, id path, long where, bool animated) {
        if (table(self)->stale) measure(self);
        Item* i = row_item(self, path);
        if (!i) return;
        const ViewExt* e = view_find(self);
        const double h = e->bounds.size.height, most = std::max(0.0, e->content.height - h);
        double y = e->bounds.origin.y;
        if (where == 1) y = i->y; else if (where == 2) y = i->y - (h - i->height) / 2; else if (where == 3) y = i->y + i->height - h;
        else if (i->y < y) y = i->y; else if (i->y + i->height > y + h) y = i->y + i->height - h;
        scroll_set_offset(self, {e->bounds.origin.x, std::min(most, std::max(0.0, y))}, animated);
    });

    Class C = def_class("UITableViewCell", "UIView");
    def(C, "initWithStyle:reuseIdentifier:", +[](id self, SEL, long style, id reuse) -> id {
        self = send(self, "initWithFrame:", CGRect{{0, 0}, {screen_points().width, 44}});
        if (!self) return nullptr;
        cell(self)->style = style;
        cell_content(self);                               // below whatever else the cell gets
        cell(self)->reuse = reuse ? send(reuse, "copy") : nullptr;
        if (!view_find(self)->background) send<void>(self, "setBackgroundColor:", make_color(1, 1, 1, 1));
        return self;
    });
    def(C, "initWithFrame:reuseIdentifier:", +[](id self, SEL, CGRect, id reuse) -> id { return send(self, "initWithStyle:reuseIdentifier:", 0L, reuse); });
    def(C, "reuseIdentifier", +[](id self, SEL) -> id { return cell(self)->reuse; });
    def(C, "prepareForReuse", +[](id, SEL) {});
    def(C, "contentView", +[](id self, SEL) -> id {
        id v = view_get(self, "#content");
        if (!v) { v = cell_content(self); view_place(v, view_find(self)->bounds); }
        return v;
    });
    def(C, "textLabel", +[](id self, SEL) -> id { return part(self, "#text", "UILabel", cell_content(self)); });
    def(C, "detailTextLabel", +[](id self, SEL) -> id {
        if (cell(self)->style == 0) return nullptr;
        id l = view_get(self, "#detail");
        if (l) return l;
        l = part(self, "#detail", "UILabel", cell_content(self));
        send<void>(l, "setFont:", send_cls(class_named("UIFont"), "systemFontOfSize:", cell(self)->style == 3 ? 12.0 : 17.0));
        send<void>(l, "setTextColor:", make_color(0.43, 0.43, 0.45, 1));
        return l;
    });
    def(C, "imageView", +[](id self, SEL) -> id { return part(self, "#image", "UIImageView", cell_content(self)); });
    def(C, "accessoryType", +[](id self, SEL) -> long { return cell(self)->accessory; });
    def(C, "setAccessoryType:", +[](id self, SEL, long t) {
        Cell* c = cell(self);
        if (c->accessory == t) return;
        c->accessory = t;
        if (id old = view_get(self, "#mark")) { view_remove(old); view_put(self, "#mark", nullptr); }
        layout_changed(self);
    });
    def(C, "accessoryView", +[](id self, SEL) -> id { return view_get(self, "accessoryView"); });
    def(C, "setAccessoryView:", +[](id self, SEL, id v) {
        id old = view_get(self, "accessoryView");
        if (old == v) return;
        if (old) view_remove(old);
        view_put(self, "accessoryView", v);
        if (v) view_add(self, v);
    });
    def(C, "selectionStyle", +[](id self, SEL) -> long { return cell(self)->selection; });
    def(C, "setSelectionStyle:", +[](id self, SEL, long s) { cell(self)->selection = s; });
    def(C, "isSelected", +[](id self, SEL) -> bool { return cell(self)->selected; });
    def(C, "isHighlighted", +[](id self, SEL) -> bool { return cell(self)->highlighted; });
    def(C, "setSelected:animated:", +[](id self, SEL, bool b, bool) { cell(self)->selected = b; cell_refresh(self); });
    def(C, "setHighlighted:animated:", +[](id self, SEL, bool b, bool) { cell(self)->highlighted = b; cell_refresh(self); });
    def(C, "setSelected:", +[](id self, SEL, bool b) { send<void>(self, "setSelected:animated:", b, false); });
    def(C, "setHighlighted:", +[](id self, SEL, bool b) { send<void>(self, "setHighlighted:animated:", b, false); });
    def(C, "layoutSubviews", +[](id self, SEL) { cell_layout(self); });
    for (const char* s : {"setBackgroundView:", "setSelectedBackgroundView:", "setIndentationLevel:", "setSeparatorInset:", "setEditingAccessoryType:", "setShowsReorderControl:"}) def(C, s, +[](id, SEL, long) {});
}

}  // namespace app
