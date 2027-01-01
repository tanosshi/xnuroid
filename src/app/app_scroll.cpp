// UIScrollView: the content offset is the origin of the view's bounds; dragging, deceleration, bouncing, paging.
#include <algorithm>
#include <cmath>

#include "app_view.hpp"

namespace app {
void* block_invoke_ptr(id block);

namespace {

constexpr double kSlop = 10, kTick = 1 / 60.0;

struct Scroller : Ext {
    Insets inset;
    bool enabled = true, paging = false, bounces = true, always_x = false, always_y = false, bar = true;
    bool dragging = false, moving = false;
    CGPoint speed{0, 0};                                  // points per second
    CGPoint from{0, 0}, to{0, 0};                         // an animated offset change
    double began = -1, shown_until = 0;
    uint64_t timer = 0;
    ~Scroller() override { if (timer) timer_remove(timer); }
};
Scroller* scroller(id v) {
    id& holder = view_find(v)->props["#scroller"];
    if (!holder) holder = alloc(class_named("_UIScroller"));
    return ext_get<Scroller>(holder);
}
bool is_scroll(id v) { static const Class C = class_named("UIScrollView"); return is_kind(v, C); }

struct Range { double lo, hi; };
Range range_x(const ViewExt* e, const Scroller* s) { const double lo = -s->inset.left; return {lo, std::max(lo, e->content.width + s->inset.right - e->bounds.size.width)}; }
Range range_y(const ViewExt* e, const Scroller* s) { const double lo = -s->inset.top; return {lo, std::max(lo, e->content.height + s->inset.bottom - e->bounds.size.height)}; }
double clamp(double v, Range r) { return std::min(r.hi, std::max(r.lo, v)); }

void tell(id v, const char* what) { id d = view_get(v, "delegate"); if (d && responds(d, sel(what))) send<void>(d, what, v); }
void tell_end(id v, const char* what, bool more) { id d = view_get(v, "delegate"); if (d && responds(d, sel(what))) send<void>(d, what, v, more); }

void move_to(id v, CGPoint p) {
    ViewExt* e = view_find(v);
    if (e->bounds.origin.x == p.x && e->bounds.origin.y == p.y) return;
    e->bounds.origin = p;
    e->needs_layout = true;
    scroller(v)->shown_until = now_s() + 0.8;
    tell(v, "scrollViewDidScroll:");
}

void halt(id v) {
    Scroller* s = scroller(v);
    if (s->timer) { timer_remove(s->timer); s->timer = 0; release(v); }
    s->moving = false;
    s->began = -1;
    s->speed = {0, 0};
}

// One step of whatever moves the content without a finger: an animated change, a throw, or the way back from a bounce.
void step(id v) {
    Scroller* s = scroller(v);
    ViewExt* e = view_find(v);
    if (s->began >= 0) {
        const double t = std::min(1.0, (now_s() - s->began) / 0.3), k = t * t * (3 - 2 * t);
        const CGPoint to = s->to;
        move_to(v, {s->from.x + (to.x - s->from.x) * k, s->from.y + (to.y - s->from.y) * k});
        if (t >= 1) { halt(v); tell(v, "scrollViewDidEndScrollingAnimation:"); }
        return;
    }
    CGPoint p = e->bounds.origin;
    auto axis = [&](double& at, double& speed, Range r) {
        const double edge = clamp(at, r);
        if (at != edge) {                                 // past the end: the spring wins
            speed *= 0.75;
            at += speed * kTick + (edge - at) * 0.2;
            if (std::fabs(at - edge) < 0.5 && std::fabs(speed) < 20) { at = edge; speed = 0; }
        } else {
            at += speed * kTick;
            speed *= std::pow(0.998, kTick * 1000);       // UIScrollViewDecelerationRateNormal
            if (std::fabs(speed) < 8) speed = 0;
            if (!s->bounces) at = clamp(at, r);
        }
        return speed == 0 && at == clamp(at, r);
    };
    const bool x = axis(p.x, s->speed.x, range_x(e, s)), y = axis(p.y, s->speed.y, range_y(e, s));
    retain(v);
    move_to(v, p);
    if (x && y) { halt(v); tell(v, "scrollViewDidEndDecelerating:"); }
    release(v);
}
void run(id v) {
    Scroller* s = scroller(v);
    if (s->timer) return;
    retain(v);
    s->timer = timer_add(kTick, kTick, [v] { step(v); });
}

struct Drag { id view = nullptr; CGPoint at{0, 0}, offset{0, 0}; double time = 0; CGPoint speed{0, 0}; id candidate = nullptr; bool caught = false; } drag;

// The nearest scroll view around `v` whose content can move the way the finger goes.
id scrollable(id v, double dx, double dy) {
    for (; v; v = view_find(v) ? view_find(v)->superview : nullptr) {
        if (is_kind(v, "UISlider")) return nullptr;       // it follows the finger itself
        if (!is_scroll(v)) continue;
        const ViewExt* e = view_find(v);
        const Scroller* s = scroller(v);
        if (!s->enabled) continue;
        const Range x = range_x(e, s), y = range_y(e, s);
        if (std::fabs(dy) >= std::fabs(dx) ? y.hi > y.lo || s->always_y : x.hi > x.lo || s->always_x) return v;
    }
    return nullptr;
}

}  // namespace

Insets scroll_inset(id v) { return scroller(v)->inset; }

void scroll_set_offset(id v, CGPoint p, bool animated) {
    Scroller* s = scroller(v);
    halt(v);
    if (!animated) { move_to(v, p); return; }
    s->from = view_find(v)->bounds.origin;
    s->to = p;
    s->began = now_s();
    run(v);
}

// A change of the content, the inset or the view's own size leaves no offset that could not be scrolled to.
static void settle(id v) {
    const Scroller* s = scroller(v);
    if (s->dragging || s->moving || s->began >= 0) return;
    const ViewExt* e = view_find(v);
    move_to(v, {clamp(e->bounds.origin.x, range_x(e, s)), clamp(e->bounds.origin.y, range_y(e, s))});
}

bool scroll_indicator(id v, CGRect* bar) {
    if (!is_scroll(v)) return false;
    const ViewExt* e = view_find(v);
    auto held = e->props.find("#scroller");
    const Scroller* s = held == e->props.end() ? nullptr : ext_as<Scroller>(held->second);
    if (!s || !s->bar || (!s->dragging && now_s() > s->shown_until)) return false;
    const Range y = range_y(e, s);
    const double h = e->bounds.size.height;
    if (y.hi <= y.lo) return false;
    const double length = std::max(36.0, h * h / (h + y.hi - y.lo)), k = (clamp(e->bounds.origin.y, y) - y.lo) / (y.hi - y.lo);
    *bar = {{e->bounds.size.width - 6, 3 + k * (h - 6 - length)}, {3, length}};
    return true;
}

bool scroll_touch(id touched, TouchPhase phase, CGPoint p, double time) {
    switch (phase) {
        case TouchPhase::Began:
            if (drag.view) return false;                  // one finger scrolls
            drag = {};
            drag.at = p;
            drag.time = time;
            retain(drag.candidate = touched);
            for (id v = touched; v; v = view_find(v) ? view_find(v)->superview : nullptr)
                if (is_scroll(v) && scroller(v)->moving) { halt(v); tell(v, "scrollViewDidEndDecelerating:"); drag.caught = true; }
            return drag.caught;
        case TouchPhase::Moved: {
            if (drag.candidate != touched) return false;
            if (!drag.view) {
                const double dx = p.x - drag.at.x, dy = p.y - drag.at.y;
                if (std::hypot(dx, dy) < kSlop) return drag.caught;
                id v = scrollable(touched, dx, dy);
                if (!v) return drag.caught;
                drag.view = retain(v);
                drag.offset = view_find(v)->bounds.origin;
                drag.at = p;
                drag.time = time;
                halt(v);
                scroller(v)->dragging = true;
                tell(v, "scrollViewWillBeginDragging:");
                return true;
            }
            id v = drag.view;
            const ViewExt* e = view_find(v);
            const Scroller* s = scroller(v);
            auto pull = [&](double want, Range r, double size, bool always) {   // past the ends the content follows less and less
                if (r.hi <= r.lo && !always) return r.lo;
                const double edge = clamp(want, r), over = want - edge;
                if (!over) return want;
                if (!s->bounces) return edge;
                return edge + (over > 0 ? 1 : -1) * (1 - 1 / (std::fabs(over) * 0.55 / std::max(1.0, size) + 1)) * size;
            };
            const double dt = std::max(1e-3, time - drag.time);
            const CGPoint was = e->bounds.origin;
            const CGPoint to{pull(drag.offset.x - (p.x - drag.at.x), range_x(e, s), e->bounds.size.width, s->always_x),
                             pull(drag.offset.y - (p.y - drag.at.y), range_y(e, s), e->bounds.size.height, s->always_y)};
            const double k = std::min(1.0, dt / 0.05);    // the speed of the last moments, not of one jittery sample
            drag.speed = {drag.speed.x + ((to.x - was.x) / dt - drag.speed.x) * k, drag.speed.y + ((to.y - was.y) / dt - drag.speed.y) * k};
            drag.time = time;
            move_to(v, to);
            return true;
        }
        default: {
            const bool caught = drag.caught;
            id v = drag.candidate == touched ? drag.view : nullptr;
            if (drag.candidate == touched) release(drag.candidate);
            if (!v) { if (drag.candidate == touched) drag = {}; return caught; }
            Scroller* s = scroller(v);
            const ViewExt* e = view_find(v);
            CGPoint speed = time - drag.time > 0.1 || phase == TouchPhase::Cancelled ? CGPoint{0, 0} : drag.speed;
            drag = {};
            s->dragging = false;
            const CGPoint at = e->bounds.origin;
            if (s->paging) {
                auto page = [](double from, double v, double size, Range r) { return clamp(std::round((from + v * 0.15) / std::max(1.0, size)) * size, r); };
                tell_end(v, "scrollViewDidEndDragging:willDecelerate:", true);
                scroll_set_offset(v, {page(at.x, speed.x, e->bounds.size.width, range_x(e, s)), page(at.y, speed.y, e->bounds.size.height, range_y(e, s))}, true);
            } else {
                const bool off = at.x != clamp(at.x, range_x(e, s)) || at.y != clamp(at.y, range_y(e, s));
                const bool more = off || std::hypot(speed.x, speed.y) > 40;
                tell_end(v, "scrollViewDidEndDragging:willDecelerate:", more);
                if (more) { s->speed = speed; s->moving = true; run(v); }
            }
            release(v);
            return true;
        }
    }
}

void init_scroll_views() {
    def_class("_UIScroller", "NSObject");
    Class C = def_class("UIScrollView", "UIView");
    def(C, "initWithFrame:", +[](id self, SEL, CGRect r) -> id {
        self = send_super(self, class_named("UIScrollView"), "initWithFrame:", r);
        if (self) view_find(self)->clips = true;
        return self;
    });
    def(C, "delegate", +[](id self, SEL) -> id { return view_get(self, "delegate"); });
    def(C, "setDelegate:", +[](id self, SEL, id d) {      // not retained by UIKit; kept in the properties like every other delegate here
        view_put(self, "delegate", d);
    });
    def(C, "contentSize", +[](id self, SEL) -> CGSize { return view_find(self)->content; });
    def(C, "setContentSize:", +[](id self, SEL, CGSize z) {
        view_find(self)->content = z;
        settle(self);
    });
    static auto resize = [](id self, const char* what, CGRect r) {
        const CGSize was = view_find(self)->bounds.size;
        send_super(self, class_named("UIScrollView"), what, r);
        const CGSize now = view_find(self)->bounds.size;
        if (was.width != now.width || was.height != now.height) settle(self);
    };
    def(C, "setFrame:", +[](id self, SEL, CGRect r) { resize(self, "setFrame:", r); });
    def(C, "setBounds:", +[](id self, SEL, CGRect r) { resize(self, "setBounds:", r); });
    def(C, "contentOffset", +[](id self, SEL) -> CGPoint { return view_find(self)->bounds.origin; });
    def(C, "setContentOffset:", +[](id self, SEL, CGPoint p) { scroll_set_offset(self, p, false); });
    def(C, "setContentOffset:animated:", +[](id self, SEL, CGPoint p, bool a) { scroll_set_offset(self, p, a); });
    def(C, "contentInset", +[](id self, SEL) -> Insets { return scroller(self)->inset; });
    def(C, "adjustedContentInset", +[](id self, SEL) -> Insets { return scroller(self)->inset; });
    def(C, "setContentInset:", +[](id self, SEL, Insets i) {
        Scroller* s = scroller(self);
        const bool top = view_find(self)->bounds.origin.y == -s->inset.top;
        s->inset = i;
        if (top) scroll_set_offset(self, {view_find(self)->bounds.origin.x, -i.top}, false);
        settle(self);
    });
    def(C, "scrollRectToVisible:animated:", +[](id self, SEL, CGRect r, bool a) {
        const ViewExt* e = view_find(self);
        const Scroller* s = scroller(self);
        auto reveal = [](double at, double size, double lo, double len) { return lo < at ? lo : lo + len > at + size ? lo + len - size : at; };
        scroll_set_offset(self, {clamp(reveal(e->bounds.origin.x, e->bounds.size.width, r.origin.x, r.size.width), range_x(e, s)),
                                 clamp(reveal(e->bounds.origin.y, e->bounds.size.height, r.origin.y, r.size.height), range_y(e, s))}, a);
    });
    def(C, "flashScrollIndicators", +[](id self, SEL) { scroller(self)->shown_until = now_s() + 0.8; });
#define FLAG(GET, SET, FIELD)                                                        \
    def(C, GET, +[](id self, SEL) -> bool { return scroller(self)->FIELD; });        \
    def(C, SET, +[](id self, SEL, bool b) { scroller(self)->FIELD = b; });
    FLAG("isScrollEnabled", "setScrollEnabled:", enabled)
    FLAG("isPagingEnabled", "setPagingEnabled:", paging)
    FLAG("bounces", "setBounces:", bounces)
    FLAG("alwaysBounceVertical", "setAlwaysBounceVertical:", always_y)
    FLAG("alwaysBounceHorizontal", "setAlwaysBounceHorizontal:", always_x)
    FLAG("showsVerticalScrollIndicator", "setShowsVerticalScrollIndicator:", bar)
#undef FLAG
    def(C, "isDragging", +[](id self, SEL) -> bool { return scroller(self)->dragging; });
    def(C, "isTracking", +[](id self, SEL) -> bool { return scroller(self)->dragging; });
    def(C, "isDecelerating", +[](id self, SEL) -> bool { return scroller(self)->moving; });
    for (const char* s : {"setShowsHorizontalScrollIndicator:", "setScrollsToTop:", "setDelaysContentTouches:", "setIndicatorStyle:",
                          "setContentInsetAdjustmentBehavior:", "setKeyboardDismissMode:", "setCanCancelContentTouches:"})
        def(C, s, +[](id, SEL, long) {});
    def(C, "setDecelerationRate:", +[](id, SEL, double) {});
}

}  // namespace app
