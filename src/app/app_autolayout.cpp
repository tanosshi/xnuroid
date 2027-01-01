// Auto Layout: constraints between views are solved with the Cassowary simplex algorithm (Badros, Borning, Stuckey), which
// is also what UIKit uses. Each window is solved as one system in window coordinates. Views that still translate their
// autoresizing mask take part as constants relative to their superview; the others are four variables each.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>

#include "app_view.hpp"

namespace app {
namespace {

// ---- the solver ----
struct Sym { enum Kind : uint8_t { kNone, kExternal, kSlack, kError, kDummy } kind = kNone; int n = 0; bool operator<(const Sym& o) const { return n < o.n; } };
bool near_zero(double v) { return std::fabs(v) < 1e-8; }
struct Row {
    double constant = 0;
    std::map<Sym, double> cells;
    void add(Sym s, double k) { auto [it, fresh] = cells.try_emplace(s, k); if (!fresh && near_zero(it->second += k)) cells.erase(it); else if (fresh && near_zero(k)) cells.erase(it); }
    void add(const Row& r, double k) { constant += r.constant * k; for (auto& c : r.cells) add(c.first, c.second * k); }
    void solve_for(Sym s) { const double k = -1 / cells[s]; cells.erase(s); constant *= k; for (auto& c : cells) c.second *= k; }
    void solve_for(Sym lhs, Sym rhs) { add(lhs, -1); solve_for(rhs); }
    double of(Sym s) const { auto it = cells.find(s); return it == cells.end() ? 0 : it->second; }
    void substitute(Sym s, const Row& r) { auto it = cells.find(s); if (it == cells.end()) return; const double k = it->second; cells.erase(it); add(r, k); }
};
struct Expr {                                             // constant + sum of variables
    double constant = 0;
    std::vector<std::pair<int, double>> terms;
    Expr(double k = 0) : constant(k) {}
    static Expr var(int v) { Expr e; e.terms.push_back({v, 1}); return e; }
    Expr& add(const Expr& o, double k = 1) { constant += o.constant * k; for (auto& t : o.terms) terms.push_back({t.first, t.second * k}); return *this; }
};
Expr operator+(Expr a, const Expr& b) { return a.add(b); }
Expr operator-(Expr a, const Expr& b) { return a.add(b, -1); }
Expr operator*(const Expr& a, double k) { return Expr().add(a, k); }

class Simplex {
public:
    int variable() { const int v = static_cast<int>(vars_.size()); vars_.push_back({Sym::kExternal, ++next_}); return v; }
    double value(int v) const { auto it = rows_.find(vars_[static_cast<size_t>(v)]); return it == rows_.end() ? 0 : it->second.constant; }
    // expr (==, <=, >=) 0. False when a required constraint contradicts the others; it is then left out.
    bool add(const Expr& e, int relation, double priority) {
        const bool required = priority >= 1000;
        const double weight = required ? 0 : std::pow(10.0, priority / 125);
        Row row;
        row.constant = e.constant;
        for (auto& t : e.terms) {
            if (near_zero(t.second)) continue;
            const Sym s = vars_[static_cast<size_t>(t.first)];
            auto it = rows_.find(s);
            if (it != rows_.end()) row.add(it->second, t.second); else row.add(s, t.second);
        }
        Sym marker, other;
        if (relation) {
            const double k = relation < 0 ? 1 : -1;
            marker = {Sym::kSlack, ++next_};
            row.add(marker, k);
            if (!required) { other = {Sym::kError, ++next_}; row.add(other, -k); objective_.add(other, weight); }
        } else if (!required) {
            marker = {Sym::kError, ++next_}; other = {Sym::kError, ++next_};
            row.add(marker, -1); row.add(other, 1);
            objective_.add(marker, weight); objective_.add(other, weight);
        } else {
            marker = {Sym::kDummy, ++next_};
            row.add(marker, 1);
        }
        if (row.constant < 0) { row.constant = -row.constant; for (auto& c : row.cells) c.second = -c.second; }

        Sym subject;
        for (auto& c : row.cells) if (c.first.kind == Sym::kExternal) { subject = c.first; break; }
        if (!subject.kind) for (Sym s : {marker, other}) if ((s.kind == Sym::kSlack || s.kind == Sym::kError) && row.of(s) < 0) { subject = s; break; }
        if (!subject.kind) {
            bool dummies = true;
            for (auto& c : row.cells) dummies &= c.first.kind == Sym::kDummy;
            if (dummies) { if (std::fabs(row.constant) > 1e-4) return false; subject = marker; }
        }
        if (!subject.kind) { if (!artificial(row)) return false; }
        else { row.solve_for(subject); for (auto& r : rows_) r.second.substitute(subject, row); objective_.substitute(subject, row); rows_[subject] = std::move(row); }
        optimize(objective_);
        return true;
    }

private:
    bool artificial(const Row& row) {
        const Sym art{Sym::kSlack, ++next_};
        const auto rows = rows_;                          // restored when the constraint cannot be met
        const Row objective = objective_;
        rows_[art] = row;
        artificial_ = &(goal_ = row);
        optimize(goal_);
        artificial_ = nullptr;
        const bool ok = goal_.constant < 1e-4 && goal_.constant > -1e-4;
        if (!ok) { rows_ = rows; objective_ = objective; return false; }
        auto it = rows_.find(art);
        if (it != rows_.end()) {
            Row r = std::move(it->second);
            rows_.erase(it);
            if (r.cells.empty()) return true;
            Sym enter;
            for (auto& c : r.cells) if (c.first.kind == Sym::kSlack || c.first.kind == Sym::kError) { enter = c.first; break; }
            if (!enter.kind) { rows_ = rows; objective_ = objective; return false; }
            r.solve_for(art, enter);
            for (auto& x : rows_) x.second.substitute(enter, r);
            objective_.substitute(enter, r);
            rows_[enter] = std::move(r);
        }
        for (auto& r : rows_) r.second.cells.erase(art);
        objective_.cells.erase(art);
        return true;
    }
    void optimize(Row& objective) {
        for (int guard = 0; guard < 20000; ++guard) {
            Sym enter;
            for (auto& c : objective.cells) if (c.first.kind != Sym::kDummy && c.second < -1e-9) { enter = c.first; break; }
            if (!enter.kind) return;
            double best = INFINITY;
            auto leave = rows_.end();
            for (auto it = rows_.begin(); it != rows_.end(); ++it) {
                if (it->first.kind == Sym::kExternal) continue;
                const double k = it->second.of(enter);
                if (k < -1e-9 && -it->second.constant / k < best) { best = -it->second.constant / k; leave = it; }
            }
            if (leave == rows_.end()) return;
            const Sym out = leave->first;
            Row r = std::move(leave->second);
            rows_.erase(leave);
            r.solve_for(out, enter);
            for (auto& x : rows_) x.second.substitute(enter, r);
            objective_.substitute(enter, r);
            if (artificial_) goal_.substitute(enter, r);
            rows_[enter] = std::move(r);
        }
        log("layout: the solver did not converge");
    }
    std::vector<Sym> vars_;
    std::map<Sym, Row> rows_;
    Row objective_, goal_;
    Row* artificial_ = nullptr;
    int next_ = 0;
};

// ---- anchors, guides, constraints ----
enum Attribute { kLeft = 1, kRight, kTop, kBottom, kLeading, kTrailing, kWidth, kHeight, kCenterX, kCenterY, kLastBaseline, kFirstBaseline,
                 kLeftMargin, kRightMargin, kTopMargin, kBottomMargin, kLeadingMargin, kTrailingMargin, kCenterXMargin, kCenterYMargin };
Class g_x, g_y, g_d, g_constraint, g_guide;
struct AnchorExt : Ext { id item = nullptr; int attribute = 0; };   // item: weak
struct GuideExt : Ext { id view = nullptr; enum Kind { kOwn, kSafeArea, kMargins, kContent, kFrame } kind = kOwn; CGRect frame{{0, 0}, {0, 0}}; id name = nullptr; ~GuideExt() override { release(name); } };
struct ConstraintExt : Ext {
    id first = nullptr, second = nullptr, name = nullptr;           // items: weak
    int a = 0, b = 0, relation = 0;
    double multiplier = 1, constant = 0;
    float priority = 1000;
    bool active = false, reported = false;
    ~ConstraintExt() override { release(name); }
    auto key() const { return std::make_tuple(first, a, relation, second, b, multiplier, constant, priority); }
};
std::vector<id> g_active;                                 // retained
bool g_stale = true;                                      // some constraint system has to be solved again

id view_of(id item) { GuideExt* g = item ? ext_as<GuideExt>(item) : nullptr; return g ? g->view : item; }
id anchor(Class c, id item, int attribute) { id a = alloc(c); AnchorExt* e = ext_get<AnchorExt>(a); e->item = item; e->attribute = attribute; return autorelease(a); }
id constrain(id first, int a, int relation, id second, int b, double multiplier, double constant) {
    id c = alloc(g_constraint);
    ConstraintExt* e = ext_get<ConstraintExt>(c);
    e->first = first; e->a = a; e->relation = relation; e->second = second; e->b = second ? b : 0; e->multiplier = multiplier; e->constant = constant;
    return autorelease(c);
}
id relate(id anchor, id other, int relation, double multiplier, double constant) {
    AnchorExt *a = ext_get<AnchorExt>(anchor), *b = other ? ext_get<AnchorExt>(other) : nullptr;
    return constrain(a->item, a->attribute, relation, b ? b->item : nullptr, b ? b->attribute : 0, multiplier, constant);
}
void set_active(id c, bool on) {
    ConstraintExt* e = ext_as<ConstraintExt>(c);
    if (!e || e->active == on) return;
    e->active = on;
    // An app may add the same constraint again on every layout pass; a copy of one in force changes nothing.
    if (on) {
        bool copy = false;
        for (id o : g_active) if ((copy = ext_get<ConstraintExt>(o)->key() == e->key())) break;
        if (!copy) g_stale = true;
        g_active.push_back(retain(c));
        return;
    }
    g_stale = true;
    auto it = std::find(g_active.begin(), g_active.end(), c);
    if (it != g_active.end()) { g_active.erase(it); release(c); }
}

// ---- UIStackView ----
struct Stack { std::vector<id> arranged; long axis = 0, distribution = 0, alignment = 0; double spacing = 0; std::map<id, double> after; bool margins = false; };   // arranged: weak, they are subviews
std::unordered_map<id, Stack>& stacks() { static auto* m = new std::unordered_map<id, Stack>(); return *m; }

// ---- one solve ----
struct Box { Expr l, t, w, h; };
struct System {
    Simplex s;
    std::unordered_map<id, Box> boxes;                    // views and guides, in window coordinates
    std::unordered_map<id, Box> contents;                 // what a scroll view scrolls
    std::vector<id> order;                                // parents first
    std::vector<id> measured;                             // multi-line labels

    std::set<id> involved;                                // views constraints mention, and everything above them
    void involve(id v) { for (; v && involved.insert(v).second; v = view_find(v) ? view_find(v)->superview : nullptr) {} }
    std::set<id> mentioned;                               // views a constraint or a stack places or sizes
    void mention(id v) { if (v) mentioned.insert(v); involve(v); }
    // A window gives its root view a frame, whatever that view says about its autoresizing mask, and the frame a view was
    // given by hand stands as long as no constraint mentions the view.
    bool has_frame(id v, const ViewExt* e) const {
        if (e->translates || (e->controller && e->superview && is_kind(e->superview, "UIWindow"))) return true;
        return !mentioned.count(v) && e->bounds.size.width > 0 && e->bounds.size.height > 0;
    }
    // A list of a hundred rows that lay themselves out has nothing to solve.
    bool matters(id v, const ViewExt* e) {
        if (!e->translates || involved.count(v) || stacks().count(v)) return true;
        for (id k : e->subviews) if (const ViewExt* c = view_find(k); c && matters(k, c)) return true;
        return false;
    }

    void box(id v, const Box* parent, const ViewExt* pe) {
        ViewExt* e = view_find(v);
        if (!e || (parent && !matters(v, e))) return;
        Box b;
        if (has_frame(v, e) || !parent) {
            const CGRect f{{e->center.x - e->bounds.size.width / 2, e->center.y - e->bounds.size.height / 2}, e->bounds.size};
            b.w = f.size.width; b.h = f.size.height;
            b.l = parent ? parent->l + Expr(f.origin.x - pe->bounds.origin.x) : Expr(0);
            b.t = parent ? parent->t + Expr(f.origin.y - pe->bounds.origin.y) : Expr(0);
        } else {
            b = {Expr::var(s.variable()), Expr::var(s.variable()), Expr::var(s.variable()), Expr::var(s.variable())};
            s.add(b.w, 1, 1000);
            s.add(b.h, 1, 1000);
        }
        boxes[v] = b;
        order.push_back(v);
        if (is_kind(v, "UIScrollView") && !is_kind(v, "UITextView")) {
            Box c{b.l - Expr(e->bounds.origin.x), b.t - Expr(e->bounds.origin.y), Expr::var(s.variable()), Expr::var(s.variable())};
            s.add(c.w, 1, 1000);
            s.add(c.h, 1, 1000);
            contents[v] = c;
        }
        for (id k : e->subviews) box(k, &b, e);
    }
    const Box* find(id item, id other) {
        if (GuideExt* g = ext_as<GuideExt>(item)) {
            auto v = boxes.find(g->view);
            if (v == boxes.end()) return nullptr;
            auto [it, fresh] = boxes.try_emplace(item);
            if (!fresh) return &it->second;
            const Box p = boxes[g->view];
            Box b = p;
            if (g->kind == GuideExt::kOwn) { b = {Expr::var(s.variable()), Expr::var(s.variable()), Expr::var(s.variable()), Expr::var(s.variable())}; s.add(b.w, 1, 1000); s.add(b.h, 1, 1000); }
            else if (g->kind == GuideExt::kSafeArea) { const Insets i = view_safe_insets(g->view); b = {p.l + Expr(i.left), p.t + Expr(i.top), p.w - Expr(i.left + i.right), p.h - Expr(i.top + i.bottom)}; }
            else if (g->kind == GuideExt::kMargins) b = {p.l + Expr(8), p.t + Expr(8), p.w - Expr(16), p.h - Expr(16)};
            else if (g->kind == GuideExt::kContent && contents.count(g->view)) b = contents[g->view];
            return &(boxes[item] = b);
        }
        if (auto c = contents.find(item); c != contents.end() && other)   // edges of a scroll view seen from inside are its content's
            for (id v = view_of(other); v; v = view_find(v) ? view_find(v)->superview : nullptr) if (v == item && view_of(other) != item) return &c->second;
        auto it = boxes.find(item);
        return it == boxes.end() ? nullptr : &it->second;
    }
    static Expr part(const Box& b, int a, id item) {
        Insets m;
        if (a >= kLeftMargin) {
            const ViewExt* e = ext_as<GuideExt>(item) ? nullptr : view_find(item);
            if (e && e->controller) { m = view_safe_insets(item); const double side = e->bounds.size.width >= 414 ? 20 : 16; m.left += side; m.right += side; } else m = {8, 8, 8, 8};   // UIKit's defaults
        }
        switch (a) {
            case kLeft: case kLeading: case kLeftMargin: case kLeadingMargin: return b.l + Expr(m.left);
            case kRight: case kTrailing: case kRightMargin: case kTrailingMargin: return b.l + b.w - Expr(m.right);
            case kTop: case kTopMargin: return b.t + Expr(m.top);
            case kBottom: case kBottomMargin: return b.t + b.h - Expr(m.bottom);
            case kWidth: return b.w;
            case kHeight: return b.h;
            case kCenterX: case kCenterXMargin: return b.l + b.w * 0.5;
            case kCenterY: case kCenterYMargin: return b.t + b.h * 0.5;
            case kFirstBaseline: case kLastBaseline: {
                id f = nullptr;
                if (ViewExt* e = view_find(item)) if (auto it = e->props.find("font"); it != e->props.end()) f = it->second;
                const double size = f ? send<double>(f, "pointSize") : 0;
                return a == kLastBaseline ? b.t + b.h - Expr(size * 0.24) : b.t + Expr(size * 0.95);
            }
            default: return Expr();
        }
    }
    void constraints() {
        std::set<decltype(std::declval<ConstraintExt>().key())> seen;
        for (id c : g_active) {
            ConstraintExt* e = ext_get<ConstraintExt>(c);
            if (!e->first || !seen.insert(e->key()).second) continue;
            const Box* a = find(e->first, e->second);
            if (!a) continue;
            const Box ab = *a;                            // find() below can move the table
            Expr x = part(ab, e->a, e->first) - Expr(e->constant);
            if (e->second) {
                const Box* b = find(e->second, e->first);
                if (!b) continue;
                x = x - part(*b, e->b, e->second) * e->multiplier;
            }
            if (!s.add(x, e->relation, e->priority) && !e->reported) {
                e->reported = true;
                log("layout: dropped a constraint that contradicts the others: %s.%d rel %d %s.%d * %g + %g", class_name(class_of(e->first)), e->a, e->relation,
                    e->second ? class_name(class_of(e->second)) : "-", e->b, e->multiplier, e->constant);
            }
        }
    }
    void intrinsic(id v, const std::unordered_map<id, double>& widths) {
        ViewExt* e = view_find(v);
        if (has_frame(v, e)) return;
        const Box& b = boxes[v];
        CGSize z = send<CGSize>(v, "intrinsicContentSize");
        if (e->num_lines != 1 && is_kind(v, "UILabel")) {
            measured.push_back(v);
            if (auto w = widths.find(v); w != widths.end()) z = send<CGSize>(v, "sizeThatFits:", CGSize{w->second, 0});
        }
        const double size[2] = {z.width, z.height};
        const Expr* dim[2] = {&b.w, &b.h};
        for (int i = 0; i < 2; ++i) {
            if (size[i] < 0) { s.add(*dim[i], 0, 1); continue; }   // ambiguous sizes come out empty
            s.add(*dim[i] - Expr(size[i]), -1, e->hugging[i]);
            s.add(*dim[i] - Expr(size[i]), 1, e->resistance[i]);
        }
        const Box& p = boxes[e->superview];
        s.add(b.l - p.l, 0, 0.5);
        s.add(b.t - p.t, 0, 0.5);
    }
    void stack(id v, const Stack& k) {
        const Box sb = boxes[v];
        const int i = k.axis ? 1 : 0;
        const double inset = k.margins ? 8 : 0;
        auto lo = [&](const Box& b, int a) { return a ? b.t : b.l; };
        auto len = [&](const Box& b, int a) { return a ? b.h : b.w; };
        auto hi = [&](const Box& b, int a) { return lo(b, a) + len(b, a); };
        std::vector<id> shown;
        for (id x : k.arranged) if (ViewExt* e = view_find(x); e && e->superview == v && boxes.count(x)) { if (e->hidden) s.add(len(boxes[x], i), 0, 999); else shown.push_back(x); }
        if (shown.empty()) return;
        const double req = 999.5;                         // the app's own required constraints win
        Expr gap;
        if (k.distribution >= 3) { gap = Expr::var(s.variable()); s.add(gap - Expr(k.spacing), 1, req); }
        s.add(lo(boxes[shown.front()], i) - lo(sb, i) - Expr(inset), 0, req);
        s.add(hi(boxes[shown.back()], i) - hi(sb, i) + Expr(inset), 0, req);
        for (size_t n = 0; n < shown.size(); ++n) {
            const Box& b = boxes[shown[n]];
            if (n) {
                const Box& p = boxes[shown[n - 1]];
                auto own = k.after.find(shown[n - 1]);
                const double space = own == k.after.end() ? k.spacing : own->second;
                if (k.distribution == 4) { s.add(lo(b, i) + len(b, i) * 0.5 - lo(p, i) - len(p, i) * 0.5 - gap, 0, req); s.add(lo(b, i) - hi(p, i) - Expr(space), 1, req); }
                else s.add(lo(b, i) - hi(p, i) - (k.distribution == 3 ? gap : Expr(space)), 0, req);
                if (k.distribution == 1) s.add(len(b, i) - len(p, i), 0, req);
                if (k.distribution == 2) {
                    auto natural = [&](id x) { const CGSize z = send<CGSize>(x, "intrinsicContentSize"); return std::max(1.0, i ? z.height : z.width); };
                    s.add(len(b, i) * natural(shown[n - 1]) - len(p, i) * natural(shown[n]), 0, 999);
                }
            }
            const int c = 1 - i;
            const Expr a = lo(b, c) - lo(sb, c) - Expr(inset), z = hi(b, c) - hi(sb, c) + Expr(inset);
            s.add(a, k.alignment == 0 || k.alignment == 1 ? 0 : 1, req);
            s.add(z, k.alignment == 0 || k.alignment == 4 ? 0 : -1, req);
            if (k.alignment == 3) s.add(lo(b, c) + len(b, c) * 0.5 - lo(sb, c) - len(sb, c) * 0.5, 0, req);
            s.add(len(sb, c) - len(b, c) - Expr(2 * inset), 0, 2);   // as thick as the thickest
        }
    }
    double value(const Expr& e) const { double v = e.constant; for (auto& t : e.terms) v += s.value(t.first) * t.second; return v; }
};

bool uses_constraints(id v) {
    ViewExt* e = view_find(v);
    if (!e) return false;
    if (!e->translates) return true;
    for (id k : e->subviews) if (uses_constraints(k)) return true;
    return false;
}

// Solves the tree and moves the views. True when a size changed, which can change what the views want in turn.
bool solve(id root) {
    std::unordered_map<id, double> widths;
    bool resized = false;
    for (int pass = 0; pass < 2; ++pass) {
        System y;
        for (id c : g_active) { const ConstraintExt* k = ext_get<ConstraintExt>(c); y.mention(view_of(k->first)); y.mention(view_of(k->second)); }
        for (auto& k : stacks()) for (id a : k.second.arranged) y.mention(a);
        y.box(root, nullptr, nullptr);
        y.constraints();
        for (id v : y.order) if (auto k = stacks().find(v); k != stacks().end()) y.stack(v, k->second);
        for (id v : y.order) if (v != root) y.intrinsic(v, widths);
        if (pass == 0 && !y.measured.empty()) { for (id v : y.measured) widths[v] = y.value(y.boxes[v].w); continue; }
        for (id v : y.order) {
            ViewExt* e = view_find(v);
            if (auto c = y.contents.find(v); c != y.contents.end()) { const CGSize z{y.value(c->second.w), y.value(c->second.h)}; if (z.width > 0 || z.height > 0) e->content = z; }
            if (y.has_frame(v, e) || v == root) continue;
            const Box &b = y.boxes[v], &p = y.boxes[e->superview];
            const ViewExt* pe = view_find(e->superview);
            const double scale = screen_scale();
            auto snap = [&](double d) { return std::round(d * scale) / scale; };
            const double l = y.value(b.l), t = y.value(b.t), pl = y.value(p.l) - pe->bounds.origin.x, pt = y.value(p.t) - pe->bounds.origin.y;
            const CGRect f{{snap(l - pl), snap(t - pt)}, {snap(y.value(b.w)), snap(y.value(b.h))}};
            const CGSize old = e->bounds.size;
            const double x = e->center.x - old.width / 2, yy = e->center.y - old.height / 2;
            const bool size = std::fabs(old.width - f.size.width) > 0.01 || std::fabs(old.height - f.size.height) > 0.01;
            if (!size && std::fabs(x - f.origin.x) < 0.01 && std::fabs(yy - f.origin.y) < 0.01) continue;
            view_place(v, f);
            if (size) { e->needs_layout = true; view_autoresize(v, old); resized = true; }
        }
        for (auto& b : y.boxes) if (GuideExt* g = ext_as<GuideExt>(b.first); g && g->view) {
            const Box& p = y.boxes[g->view];
            g->frame = {{y.value(b.second.l) - y.value(p.l), y.value(b.second.t) - y.value(p.t)}, {y.value(b.second.w), y.value(b.second.h)}};
        }
        break;
    }
    return resized;
}

bool sweep(id v, int depth) {
    ViewExt* e = view_find(v);
    if (!e || depth > 64) return false;
    bool any = false;
    if (e->needs_layout) {
        e->needs_layout = false;
        any = true;
        id vc = e->controller;
        const Insets i = view_safe_insets(v);
        const double safe[4] = {i.top, i.left, i.bottom, i.right};
        if (std::memcmp(safe, e->safe, sizeof safe)) {
            std::memcpy(e->safe, safe, sizeof safe);
            send<void>(v, "safeAreaInsetsDidChange");
            if (vc) send<void>(vc, "viewSafeAreaInsetsDidChange");
        }
        if (vc) send<void>(vc, "viewWillLayoutSubviews");
        send<void>(v, "layoutSubviews");
        if (vc) send<void>(vc, "viewDidLayoutSubviews");
    }
    const std::vector<id> kids = e->subviews;
    for (id k : kids) retain(k);
    for (id k : kids) { any |= sweep(k, depth + 1); release(k); }
    return any;
}

}  // namespace

void layout_changed(id v) {
    if (ViewExt* e = view_find(v)) e->needs_layout = true;
    g_stale = true;
}

void constraints_detach(id v) {
    auto inside = [v](id item) { id x = view_of(item); while (x && x != v) { const ViewExt* e = view_find(x); x = e ? e->superview : nullptr; } return x == v; };
    std::vector<id> gone;
    for (id c : g_active) { const ConstraintExt* e = ext_get<ConstraintExt>(c); if (e->first && e->second && inside(e->first) != inside(e->second)) gone.push_back(c); }
    for (id c : gone) set_active(c, false);
}

void layout_tree(id root, int depth) {
    static int nested = 0;
    if (nested > 3 || !view_find(root)) return;
    struct Nest { Nest() { ++nested; } ~Nest() { --nested; } } nest;
    for (int pass = 0; pass < 6; ++pass) {
        if (g_stale && uses_constraints(root)) {
            for (int again = 0; again < 3 && solve(root); ++again) {}
        }
        g_stale = false;
        if (!sweep(root, depth) && !g_stale) return;
    }
}

void view_autoresize(id v, CGSize old) {
    ViewExt* e = view_find(v);
    if (!e) return;
    const std::vector<id> kids = e->subviews;
    for (id k : kids) {
        ViewExt* c = view_find(k);
        if (!c || !c->translates || !c->autoresize) continue;
        CGRect f{{c->center.x - c->bounds.size.width / 2, c->center.y - c->bounds.size.height / 2}, c->bounds.size};
        auto axis = [](NSUInteger mask, double& at, double& len, double before, double now) {   // bits: 1 margin before, 2 size, 4 margin after
            const double after = before - at - len, extra = now - before;
            const double parts = (mask & 1 ? at : 0) + (mask & 2 ? len : 0) + (mask & 4 ? after : 0);
            const int n = ((mask & 1) != 0) + ((mask & 2) != 0) + ((mask & 4) != 0);
            if (!n) return;
            auto share = [&](NSUInteger bit, double part) { return !(mask & bit) ? 0.0 : parts > 0 ? extra * part / parts : extra / n; };
            const double a = share(1, at), b = share(2, len);
            at += a;
            len = std::max(0.0, len + b);
        };
        const CGSize was = f.size;
        axis(c->autoresize & 7, f.origin.x, f.size.width, old.width, e->bounds.size.width);
        axis(c->autoresize >> 3 & 7, f.origin.y, f.size.height, old.height, e->bounds.size.height);
        view_place(k, f);
        if (was.width != f.size.width || was.height != f.size.height) { layout_changed(k); view_autoresize(k, was); }
    }
}

void init_autolayout() {
    Class V = class_named("UIView"), LA = def_class("NSLayoutAnchor", "NSObject");
    g_x = def_class("NSLayoutXAxisAnchor", "NSLayoutAnchor");
    g_y = def_class("NSLayoutYAxisAnchor", "NSLayoutAnchor");
    g_d = def_class("NSLayoutDimension", "NSLayoutAnchor");
    Class LC = g_constraint = def_class("NSLayoutConstraint", "NSObject");
    Class LG = g_guide = def_class("UILayoutGuide", "NSObject");
    for (Class c : {V, LG}) {
#define ANCHOR(NAME, KIND, ATTRIBUTE) def(c, NAME, +[](id self, SEL) -> id { return anchor(KIND, self, ATTRIBUTE); })
        ANCHOR("leadingAnchor", g_x, kLeading); ANCHOR("trailingAnchor", g_x, kTrailing); ANCHOR("leftAnchor", g_x, kLeft); ANCHOR("rightAnchor", g_x, kRight);
        ANCHOR("topAnchor", g_y, kTop); ANCHOR("bottomAnchor", g_y, kBottom); ANCHOR("widthAnchor", g_d, kWidth); ANCHOR("heightAnchor", g_d, kHeight);
        ANCHOR("centerXAnchor", g_x, kCenterX); ANCHOR("centerYAnchor", g_y, kCenterY);
#undef ANCHOR
    }
    def(V, "firstBaselineAnchor", +[](id self, SEL) -> id { return anchor(g_y, self, kFirstBaseline); });
    def(V, "lastBaselineAnchor", +[](id self, SEL) -> id { return anchor(g_y, self, kLastBaseline); });
#define GUIDE(CLASS, NAME, KIND)                                                                                            \
    def(CLASS, NAME, +[](id self, SEL) -> id {                                                                              \
        static auto* all = new std::unordered_map<id, id>();                                                                \
        static const bool hooked = (add_dealloc_hook([](id o) { if (all->empty()) return; auto it = all->find(o); if (it == all->end()) return; id g = it->second; all->erase(it); release(g); }), true); \
        (void)hooked;                                                                                                       \
        id& g = (*all)[self];                                                                                               \
        if (!g) { g = alloc(g_guide); GuideExt* e = ext_get<GuideExt>(g); e->view = self; e->kind = GuideExt::KIND; }         \
        return g;                                                                                                           \
    })
    GUIDE(V, "safeAreaLayoutGuide", kSafeArea);
    GUIDE(V, "layoutMarginsGuide", kMargins);
    GUIDE(V, "readableContentGuide", kMargins);
    def(V, "addLayoutGuide:", +[](id self, SEL, id g) { ext_get<GuideExt>(g)->view = self; retain(g); g_stale = true; });
    def(V, "removeLayoutGuide:", +[](id, SEL, id g) { ext_get<GuideExt>(g)->view = nullptr; release(g); g_stale = true; });
    def(LG, "layoutFrame", +[](id self, SEL) -> CGRect {
        GuideExt* g = ext_get<GuideExt>(self);
        ViewExt* e = view_find(g->view);
        if (!e || g->kind == GuideExt::kOwn || g->kind == GuideExt::kContent) return g->frame;
        if (g->kind == GuideExt::kSafeArea) {
            const Insets i = view_safe_insets(g->view);
            return {{i.left, i.top}, {e->bounds.size.width - i.left - i.right, e->bounds.size.height - i.top - i.bottom}};
        }
        const double m = g->kind == GuideExt::kMargins ? 8 : 0;
        return {{m, m}, {e->bounds.size.width - 2 * m, e->bounds.size.height - 2 * m}};
    });
    def(LG, "owningView", +[](id self, SEL) -> id { return ext_get<GuideExt>(self)->view; });
    def(LG, "identifier", +[](id self, SEL) -> id { return ext_get<GuideExt>(self)->name; });
    def(LG, "setIdentifier:", +[](id self, SEL, id n) { GuideExt* g = ext_get<GuideExt>(self); release(g->name); g->name = retain(n); });

#define RELATION(NAME, R)                                                                                                     \
    def(LA, NAME "ToAnchor:", +[](id self, SEL, id o) -> id { return relate(self, o, R, 1, 0); });                            \
    def(LA, NAME "ToAnchor:constant:", +[](id self, SEL, id o, double k) -> id { return relate(self, o, R, 1, k); });          \
    def(g_d, NAME "ToAnchor:multiplier:", +[](id self, SEL, id o, double m) -> id { return relate(self, o, R, m, 0); });       \
    def(g_d, NAME "ToAnchor:multiplier:constant:", +[](id self, SEL, id o, double m, double k) -> id { return relate(self, o, R, m, k); }); \
    def(g_d, NAME "ToConstant:", +[](id self, SEL, double k) -> id { return relate(self, nullptr, R, 1, k); })
    RELATION("constraintEqual", 0);
    RELATION("constraintGreaterThanOrEqual", 1);
    RELATION("constraintLessThanOrEqual", -1);
#undef RELATION
    defc(LC, "constraintWithItem:attribute:relatedBy:toItem:attribute:multiplier:constant:", +[](id, SEL, id first, long a, long r, id second, long b, double m, double k) -> id {
        return constrain(first, int(a), int(r), second, int(b), m, k);
    });
    defc(LC, "activateConstraints:", +[](id, SEL, id all) { if (all) for (id c : arr_items(all)) set_active(c, true); });
    defc(LC, "deactivateConstraints:", +[](id, SEL, id all) { if (all) for (id c : arr_items(all)) set_active(c, false); });
    def(LC, "setActive:", +[](id self, SEL, bool on) { set_active(self, on); });
    def(LC, "isActive", +[](id self, SEL) -> bool { return ext_get<ConstraintExt>(self)->active; });
    def(LC, "firstItem", +[](id self, SEL) -> id { return ext_get<ConstraintExt>(self)->first; });
    def(LC, "secondItem", +[](id self, SEL) -> id { return ext_get<ConstraintExt>(self)->second; });
    def(LC, "firstAttribute", +[](id self, SEL) -> long { return ext_get<ConstraintExt>(self)->a; });
    def(LC, "secondAttribute", +[](id self, SEL) -> long { return ext_get<ConstraintExt>(self)->b; });
    def(LC, "relation", +[](id self, SEL) -> long { return ext_get<ConstraintExt>(self)->relation; });
    def(LC, "multiplier", +[](id self, SEL) -> double { return ext_get<ConstraintExt>(self)->multiplier; });
    def(LC, "constant", +[](id self, SEL) -> double { return ext_get<ConstraintExt>(self)->constant; });
    def(LC, "setConstant:", +[](id self, SEL, double k) { double& c = ext_get<ConstraintExt>(self)->constant; if (c != k) { c = k; g_stale = true; } });
    def(LC, "priority", +[](id self, SEL) -> float { return ext_get<ConstraintExt>(self)->priority; });
    def(LC, "setPriority:", +[](id self, SEL, float p) { ext_get<ConstraintExt>(self)->priority = p; g_stale = true; });
    def(LC, "identifier", +[](id self, SEL) -> id { return ext_get<ConstraintExt>(self)->name; });
    def(LC, "setIdentifier:", +[](id self, SEL, id n) { ConstraintExt* e = ext_get<ConstraintExt>(self); release(e->name); e->name = retain(n); });

    def(V, "addConstraint:", +[](id, SEL, id c) { set_active(c, true); });
    def(V, "addConstraints:", +[](id, SEL, id all) { if (all) for (id c : arr_items(all)) set_active(c, true); });
    def(V, "removeConstraint:", +[](id, SEL, id c) { set_active(c, false); });
    def(V, "removeConstraints:", +[](id, SEL, id all) { if (all) { const std::vector<id> v = arr_items(all); for (id c : v) set_active(c, false); } });
    def(V, "constraints", +[](id self, SEL) -> id {
        std::vector<id> own;
        for (id c : g_active) { ConstraintExt* e = ext_get<ConstraintExt>(c); ViewExt* f = view_find(view_of(e->first)); if (view_of(e->first) == self || (f && f->superview == self)) own.push_back(c); }
        return arr(own);
    });
    def(V, "translatesAutoresizingMaskIntoConstraints", +[](id self, SEL) -> bool { ViewExt* e = view_find(self); return !e || e->translates; });
    def(V, "setTranslatesAutoresizingMaskIntoConstraints:", +[](id self, SEL, bool b) { send(self, "superview"); if (ViewExt* e = view_find(self)) { e->translates = b; g_stale = true; } });
    def(V, "contentHuggingPriorityForAxis:", +[](id self, SEL, long a) -> float { return view_find(self)->hugging[a & 1]; });
    def(V, "contentCompressionResistancePriorityForAxis:", +[](id self, SEL, long a) -> float { return view_find(self)->resistance[a & 1]; });
    def(V, "setContentHuggingPriority:forAxis:", +[](id self, SEL, float p, long a) { send(self, "superview"); if (ViewExt* e = view_find(self)) e->hugging[a & 1] = p; g_stale = true; });
    def(V, "setContentCompressionResistancePriority:forAxis:", +[](id self, SEL, float p, long a) { send(self, "superview"); if (ViewExt* e = view_find(self)) e->resistance[a & 1] = p; g_stale = true; });
    def(V, "invalidateIntrinsicContentSize", +[](id, SEL) { g_stale = true; });
    def(V, "setNeedsUpdateConstraints", +[](id, SEL) { g_stale = true; });
    def(V, "updateConstraintsIfNeeded", +[](id, SEL) {});
    def(V, "updateConstraints", +[](id, SEL) {});
    def(V, "setNeedsLayout", +[](id self, SEL) { send(self, "superview"); if (ViewExt* e = view_find(self)) e->needs_layout = true; });
    def(V, "layoutIfNeeded", +[](id self, SEL) {
        id root = self;
        for (ViewExt* e = view_find(root); e && e->superview; e = view_find(root)) root = e->superview;
        layout_tree(root);
    });
    def(V, "layoutSubviews", +[](id, SEL) {});

    Class SV = def_class("UIStackView", "UIView");
    def(SV, "initWithArrangedSubviews:", +[](id self, SEL, id views) -> id {
        send(self, "initWithFrame:", CGRect{{0, 0}, {0, 0}});
        if (views) for (id v : arr_items(views)) send<void>(self, "addArrangedSubview:", v);
        return self;
    });
    def(SV, "arrangedSubviews", +[](id self, SEL) -> id { return arr(stacks()[self].arranged); });
    def(SV, "insertArrangedSubview:atIndex:", +[](id self, SEL, id v, NSUInteger i) {
        if (!v) return;
        auto& a = stacks()[self].arranged;
        a.erase(std::remove(a.begin(), a.end(), v), a.end());
        a.insert(a.begin() + static_cast<long>(std::min<size_t>(i, a.size())), v);
        send<void>(v, "setTranslatesAutoresizingMaskIntoConstraints:", false);
        if (send(v, "superview") != self) send<void>(self, "addSubview:", v);
        layout_changed(self);
    });
    def(SV, "addArrangedSubview:", +[](id self, SEL, id v) { send<void>(self, "insertArrangedSubview:atIndex:", v, NSUInteger{stacks()[self].arranged.size()}); });
    def(SV, "removeArrangedSubview:", +[](id self, SEL, id v) { auto& a = stacks()[self].arranged; a.erase(std::remove(a.begin(), a.end(), v), a.end()); layout_changed(self); });
    def(SV, "willRemoveSubview:", +[](id self, SEL, id v) { auto& a = stacks()[self].arranged; a.erase(std::remove(a.begin(), a.end(), v), a.end()); layout_changed(self); });
#define STACK(TYPE, GET, SET, FIELD)                                                                                          \
    def(SV, GET, +[](id self, SEL) -> TYPE { return stacks()[self].FIELD; });                                                \
    def(SV, SET, +[](id self, SEL, TYPE v) { stacks()[self].FIELD = v; layout_changed(self); })
    STACK(long, "axis", "setAxis:", axis);
    STACK(long, "distribution", "setDistribution:", distribution);
    STACK(long, "alignment", "setAlignment:", alignment);
    STACK(double, "spacing", "setSpacing:", spacing);
    STACK(bool, "isLayoutMarginsRelativeArrangement", "setLayoutMarginsRelativeArrangement:", margins);
#undef STACK
    def(SV, "setCustomSpacing:afterView:", +[](id self, SEL, double d, id v) { stacks()[self].after[v] = d; layout_changed(self); });
    def(SV, "customSpacingAfterView:", +[](id self, SEL, id v) -> double { Stack& k = stacks()[self]; auto it = k.after.find(v); return it == k.after.end() ? k.spacing : it->second; });

    add_dealloc_hook([](id o) {
        if (!stacks().empty()) stacks().erase(o);
        if (g_active.empty() || ext_as<ConstraintExt>(o)) return;
        // An item that goes away takes its constraints with it.
        std::vector<id> gone;
        for (id c : g_active) { ConstraintExt* e = ext_get<ConstraintExt>(c); if (e->first == o || e->second == o) { e->first = e->second = nullptr; gone.push_back(c); } }
        for (id c : gone) set_active(c, false);
    });
}

}  // namespace app
