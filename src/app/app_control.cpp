// UIControl: target-action, state and touch tracking; UIButton: content per state.
#include <algorithm>
#include <cmath>

#include "app.hpp"
#include "app_view.hpp"

namespace app {
void* block_invoke_ptr(id block);

namespace {

enum : NSUInteger { Down = 1, DownRepeat = 2, DragInside = 4, DragOutside = 8, DragEnter = 16, DragExit = 32, UpInside = 64, UpOutside = 128, Cancel = 256 };
enum : NSUInteger { Highlighted = 1, Disabled = 2, Selected = 4 };

struct Action { id target; SEL action; NSUInteger events; id block; };   // targets are not retained, UIActions are
struct ControlState : Ext {
    std::vector<Action> actions;
    NSUInteger state = 0;
    bool tracking = false, inside = false;
    std::unordered_map<std::string, std::unordered_map<NSUInteger, id>> content;   // UIButton: kind, then state
    ~ControlState() override {
        for (auto& a : actions) release(a.block);
        for (auto& kind : content) for (auto& v : kind.second) release(v.second);
    }
};
// The view's Ext slot is taken, so the control's own state hangs off an object in its properties.
ControlState* cs(id v) {
    id& holder = view_find(v)->props["#control"];
    if (!holder) holder = alloc(class_named("_UIControlState"));
    return ext_get<ControlState>(holder);
}
id get(id v, const char* key) { auto& p = view_find(v)->props; auto it = p.find(key); return it == p.end() ? nullptr : it->second; }
void put(id v, const char* key, id value) { id& slot = view_find(v)->props[key]; retain(value); release(slot); slot = value; }

id tracked = nullptr;                                     // the control under the finger, not retained past its touch

void fire(id self, NSUInteger events, id event) {
    retain(self);
    for (const Action& a : std::vector<Action>(cs(self)->actions)) {
        if (!(a.events & events)) continue;
        if (a.block) { send<void>(a.block, "performWithSender:target:", self, nullptr); continue; }
        send<void>(self, "sendAction:to:forEvent:", a.action, a.target, event);
    }
    release(self);
}
// What the painter shows: the content set for the current state, else the normal one.
void refresh(id self) {
    ControlState* c = cs(self);
    bool changed = false;
    for (auto& [kind, by_state] : c->content) {
        auto it = by_state.find(c->state);
        if (it == by_state.end() && (c->state & Selected)) it = by_state.find(Selected);
        if (it == by_state.end()) it = by_state.find(0);
        id now = it == by_state.end() ? nullptr : it->second;
        if (get(self, kind.c_str()) != now) { put(self, kind.c_str(), now); changed = true; }
    }
    if (changed) layout_changed(self);
}
void set_state(id self, NSUInteger bit, bool on) {
    ControlState* c = cs(self);
    const NSUInteger s = on ? c->state | bit : c->state & ~bit;
    if (s == c->state) return;
    c->state = s;
    refresh(self);
    layout_changed(self);
}
void set_content(id self, const char* kind, id value, NSUInteger state) {
    id& slot = cs(self)->content[kind][state];
    retain(value); release(slot); slot = value;
    refresh(self);
    layout_changed(self);
}
id content(id self, const char* kind, NSUInteger state) {
    auto& m = cs(self)->content[kind];
    auto it = m.find(state);
    if (it == m.end()) it = m.find(0);
    return it == m.end() ? nullptr : it->second;
}
id any_touch(id touches) { return send(touches, "anyObject"); }
bool within(id self, id touch, double slop) {
    const CGPoint p = send<CGPoint>(touch, "locationInView:", self);
    const CGSize z = send<CGRect>(self, "bounds").size;
    return p.x >= -slop && p.y >= -slop && p.x < z.width + slop && p.y < z.height + slop;
}
void stop(id self) { cs(self)->tracking = false; if (tracked == self) tracked = nullptr; }

CGSize button_size(id self) {
    CGSize z{0, 0};
    if (id image = get(self, "image")) z = send<CGSize>(image, "size");
    if (id title = get(self, "title"); title && !utf8(title).empty()) {
        id label = get(self, "#titleLabel"), font = label ? get(label, "font") : nullptr;
        const CGSize t = text_size(title, font ? font : get(self, "font"), 0);
        z = {z.width + t.width, std::max(z.height, t.height + 12)};
    }
    if (!z.width && !z.height) if (id back = get(self, "backgroundImage")) return send<CGSize>(back, "size");
    return z;
}

}  // namespace

bool is_control(id v) { static const Class C = class_named("UIControl"); return is_kind(v, C); }
// A recognizer that claims the touch takes it away from the control.
void control_cancel(id event) { if (id c = tracked) send<void>(c, "touchesCancelled:withEvent:", nullptr, event); }

void init_controls() {
    def_class("_UIControlState", "NSObject");
    Class A = def_class("UIAction", "NSObject");
    struct ActionExt : Ext { id handler = nullptr, title = nullptr, image = nullptr, name = nullptr, sender = nullptr; ~ActionExt() override { release(handler); release(title); release(image); release(name); } };
    defc(A, "actionWithTitle:image:identifier:handler:", +[](id, SEL, id title, id image, id name, id handler) -> id {
        id o = alloc(class_named("UIAction"));
        auto* e = ext_get<ActionExt>(o);
        e->title = retain(title); e->image = retain(image); e->name = retain(name); e->handler = handler ? send(handler, "copy") : nullptr;
        return autorelease(o);
    });
    defc(A, "actionWithHandler:", +[](id, SEL, id handler) -> id { return send_cls(class_named("UIAction"), "actionWithTitle:image:identifier:handler:", str(""), nullptr, nullptr, handler); });
    def(A, "title", +[](id self, SEL) -> id { return ext_get<ActionExt>(self)->title; });
    def(A, "image", +[](id self, SEL) -> id { return ext_get<ActionExt>(self)->image; });
    def(A, "identifier", +[](id self, SEL) -> id { return ext_get<ActionExt>(self)->name; });
    def(A, "sender", +[](id self, SEL) -> id { return ext_get<ActionExt>(self)->sender; });
    def(A, "performWithSender:target:", +[](id self, SEL, id sender, id) {
        auto* e = ext_get<ActionExt>(self);
        e->sender = sender;
        if (e->handler) reinterpret_cast<void (*)(id, id)>(block_invoke_ptr(e->handler))(e->handler, self);
    });

    Class C = class_named("UIControl");
    def(C, "addTarget:action:forControlEvents:", +[](id self, SEL, id target, SEL action, NSUInteger events) {
        for (Action& a : cs(self)->actions) if (!a.block && a.target == target && a.action == action) { a.events |= events; return; }
        cs(self)->actions.push_back({target, action, events, nullptr});
    });
    def(C, "addAction:forControlEvents:", +[](id self, SEL, id action, NSUInteger events) { if (action) cs(self)->actions.push_back({nullptr, SEL{}, events, retain(action)}); });
    def(C, "removeTarget:action:forControlEvents:", +[](id self, SEL, id target, SEL action, NSUInteger events) {
        auto& all = cs(self)->actions;
        for (Action& a : all) if (!a.block && (!target || a.target == target) && (!action || a.action == action)) a.events &= ~events;
        all.erase(std::remove_if(all.begin(), all.end(), [](const Action& a) { return !a.events; }), all.end());
    });
    def(C, "allTargets", +[](id self, SEL) -> id {
        std::vector<id> out;
        for (const Action& a : cs(self)->actions) if (a.target) out.push_back(a.target);
        return send_cls(class_named("NSSet"), "setWithArray:", arr(out));
    });
    def(C, "allControlEvents", +[](id self, SEL) -> NSUInteger { NSUInteger m = 0; for (const Action& a : cs(self)->actions) m |= a.events; return m; });
    def(C, "sendActionsForControlEvents:", +[](id self, SEL, NSUInteger events) { fire(self, events, nullptr); });
    def(C, "sendAction:to:forEvent:", +[](id self, SEL, SEL action, id target, id event) {
        if (!target) for (id r = self; r; r = send(r, "nextResponder")) if (responds(r, action)) { target = r; break; }
        if (target) send<void>(target, action, self, event);
    });
#define STATE(GET, SET, BIT, INVERT)                                                                             \
    def(C, GET, +[](id self, SEL) -> bool { return ((cs(self)->state & BIT) != 0) != INVERT; });                 \
    def(C, SET, +[](id self, SEL, bool b) { set_state(self, BIT, b != INVERT); })
    STATE("isHighlighted", "setHighlighted:", Highlighted, false);
    STATE("isSelected", "setSelected:", Selected, false);
    STATE("isEnabled", "setEnabled:", Disabled, true);
#undef STATE
    def(C, "state", +[](id self, SEL) -> NSUInteger { return cs(self)->state; });
    def(C, "isTracking", +[](id self, SEL) -> bool { return cs(self)->tracking; });
    def(C, "isTouchInside", +[](id self, SEL) -> bool { return cs(self)->inside; });
    def(C, "beginTrackingWithTouch:withEvent:", +[](id, SEL, id, id) -> bool { return true; });
    def(C, "continueTrackingWithTouch:withEvent:", +[](id, SEL, id, id) -> bool { return true; });
    def(C, "endTrackingWithTouch:withEvent:", +[](id, SEL, id, id) {});
    def(C, "cancelTrackingWithEvent:", +[](id, SEL, id) {});

    def(C, "touchesBegan:withEvent:", +[](id self, SEL, id touches, id event) {
        ControlState* c = cs(self);
        if ((c->state & Disabled) || c->tracking) return;
        c->tracking = c->inside = true;
        tracked = self;
        if (!send<bool>(self, "beginTrackingWithTouch:withEvent:", any_touch(touches), event)) { stop(self); return; }
        send<void>(self, "setHighlighted:", true);
        fire(self, send<NSUInteger>(any_touch(touches), "tapCount") > 1 ? Down | DownRepeat : Down, event);
    });
    def(C, "touchesMoved:withEvent:", +[](id self, SEL, id touches, id event) {
        ControlState* c = cs(self);
        if (!c->tracking) return;
        id touch = any_touch(touches);
        const bool was = c->inside;
        c->inside = within(self, touch, 70);               // a finger may stray this far before the control lets go
        if (!send<bool>(self, "continueTrackingWithTouch:withEvent:", touch, event)) { stop(self); send<void>(self, "setHighlighted:", false); return; }
        if (was != c->inside) { send<void>(self, "setHighlighted:", c->inside); fire(self, c->inside ? DragEnter : DragExit, event); }
        fire(self, c->inside ? DragInside : DragOutside, event);
    });
    def(C, "touchesEnded:withEvent:", +[](id self, SEL, id touches, id event) {
        ControlState* c = cs(self);
        if (!c->tracking) return;
        id touch = any_touch(touches);
        c->inside = within(self, touch, 70);
        const bool hit = c->inside;
        send<void>(self, "endTrackingWithTouch:withEvent:", touch, event);
        stop(self);
        send<void>(self, "setHighlighted:", false);
        fire(self, hit ? UpInside : UpOutside, event);
    });
    def(C, "touchesCancelled:withEvent:", +[](id self, SEL, id, id event) {
        if (!cs(self)->tracking) return;
        send<void>(self, "cancelTrackingWithEvent:", event);
        stop(self);
        send<void>(self, "setHighlighted:", false);
        fire(self, Cancel, event);
    });

    Class B = class_named("UIButton");
#define CONTENT(SET, GET, CURRENT, KIND)                                                                         \
    def(B, SET, +[](id self, SEL, id v, NSUInteger s) { set_content(self, KIND, v, s); });                       \
    def(B, GET, +[](id self, SEL, NSUInteger s) -> id { return content(self, KIND, s); });                       \
    def(B, CURRENT, +[](id self, SEL) -> id { return get(self, KIND); })
    CONTENT("setTitle:forState:", "titleForState:", "currentTitle", "title");
    CONTENT("setImage:forState:", "imageForState:", "currentImage", "image");
    CONTENT("setBackgroundImage:forState:", "backgroundImageForState:", "currentBackgroundImage", "backgroundImage");
    CONTENT("setTitleColor:forState:", "titleColorForState:", "currentTitleColor", "titleColor");
#undef CONTENT
    defc(B, "buttonWithType:primaryAction:", +[](id self, SEL, long type, id action) -> id {
        id b = send(self, "buttonWithType:", type);
        if (action) { send<void>(b, "addAction:forControlEvents:", action, NSUInteger(0x2000 | UpInside)); set_content(b, "title", send(action, "title"), 0); set_content(b, "image", send(action, "image"), 0); }
        return b;
    });
    def(B, "intrinsicContentSize", +[](id self, SEL) -> CGSize { return button_size(self); });
    def(B, "sizeThatFits:", +[](id self, SEL, CGSize) -> CGSize { return button_size(self); });
}

}  // namespace app
