// App mode UIKit / QuartzCore: UIApplication and UIApplicationMain, UIScreen, UIDevice, the view hierarchy (UIView,
// UIWindow, UIViewController), touches, CALayer/CAEAGLLayer, CADisplayLink, and inert stand-ins for the controls an
// OpenGL game rarely shows (alerts are answered with their cancel button so the game is never left waiting).
#include "app.hpp"
#include <dlfcn.h>
#include <sys/mman.h>   // mincore: is a pointer's page mapped at all (a bridged result buffer may not be)

#include <android/native_window.h>

#include "gles_backend.hpp"
#include "ttf.hpp"   // label text without a host text engine (the command-line loader has none)
#include <GLES3/gl32.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <unordered_set>
#include <unordered_set>

extern "C" ANativeWindow* host_window() __attribute__((weak));
// the system document picker (android_app.cpp); absent in the command-line host
extern "C" int host_pick_documents(int folder, int multiple, void (*cb)(void* ctx, const char* const* paths, int count), void* ctx) __attribute__((weak));

namespace app {

id block_copy(id b);
void block_release(id b);
void* block_invoke_ptr(id b);
void declare_protocol(Class c, const char* proto);
void post_note(const char* name, id object, id info);
void defaults_flush();
id nib_instantiate_storyboard_initial(const std::string& storyboard);   // app_nib.cpp
bool nib_load_view(id vc);                                              // app_nib.cpp
id nib_load_main(const std::string& name, id owner);                    // app_nib.cpp

// ---------------------------------------------------------------------------------------------------------------
// screen geometry
// ---------------------------------------------------------------------------------------------------------------
struct Screen {
    double w_pt = 568, h_pt = 320;    // UIScreen bounds (interface orientation)
    double scale = 2;
    int px_w = 1920, px_h = 1080;      // the Android surface
    double content_x = 0, content_y = 0, content_w = 1920, content_h = 1080;   // where the guest screen lands in the surface
    bool landscape = true;
    bool pad = false;
    bool ready = false;
};
static Screen g_screen;

static bool info_landscape() {
    id orients = dict_get(info_dictionary(), "UISupportedInterfaceOrientations");
    const auto& v = arr_items(orients);
    if (v.empty()) {
        id o = dict_get(info_dictionary(), "UIInterfaceOrientation");
        return o && utf8(o).find("Landscape") != std::string::npos;
    }
    bool land = false, port = false;
    for (id o : v) (utf8(o).find("Landscape") != std::string::npos ? land : port) = true;
    return land && !port ? true : (port ? false : land);
}

const Screen& screen() {
    if (g_screen.ready) return g_screen;
    Screen s;
    s.landscape = info_landscape();
    if (const char* f = getenv("LOADER_APP_ORIENTATION")) s.landscape = std::strcmp(f, "portrait") != 0;
    ANativeWindow* win = host_window ? host_window() : nullptr;
    if (win) { s.px_w = ANativeWindow_getWidth(win); s.px_h = ANativeWindow_getHeight(win); }
    else if (!s.landscape) std::swap(s.px_w, s.px_h);
    if (s.landscape != (s.px_w >= s.px_h)) std::swap(s.px_w, s.px_h);   // the surface is rotated to match below
    s.pad = getenv("LOADER_APP_IDIOM") && std::strcmp(getenv("LOADER_APP_IDIOM"), "pad") == 0;
    double long_px = std::max(s.px_w, s.px_h), short_px = std::min(s.px_w, s.px_h);
    double short_pt, long_pt;
    if (s.pad) { short_pt = 768; long_pt = 1024; s.scale = 2; }
    else {
        short_pt = 320;
        long_pt = std::round(320.0 * long_px / short_px);
        long_pt = std::min(568.0, std::max(480.0, long_pt));
        s.scale = 2;
    }
    if (const char* sw = getenv("LOADER_APP_SCREEN")) {   // "568x320"
        double a = 0, b = 0;
        if (sscanf(sw, "%lfx%lf", &a, &b) == 2 && a > 0 && b > 0) { long_pt = std::max(a, b); short_pt = std::min(a, b); }
    }
    s.w_pt = s.landscape ? long_pt : short_pt;
    s.h_pt = s.landscape ? short_pt : long_pt;
    // fit the guest screen into the surface, keeping its aspect ratio
    double k = std::min(s.px_w / s.w_pt, s.px_h / s.h_pt);
    s.content_w = std::round(s.w_pt * k);
    s.content_h = std::round(s.h_pt * k);
    s.content_x = std::floor((s.px_w - s.content_w) / 2);
    s.content_y = std::floor((s.px_h - s.content_h) / 2);
    s.ready = true;
    g_screen = s;
    log("screen %gx%g pt @%gx, surface %dx%d px, content %gx%g at (%g,%g)", s.w_pt, s.h_pt, s.scale, s.px_w, s.px_h, s.content_w, s.content_h,
        s.content_x, s.content_y);
    return g_screen;
}
bool screen_landscape() { return screen().landscape; }   // guest interface orientation: LandscapeRight, else portrait
void screen_content_rect(int& x, int& y, int& w, int& h, int& sw, int& sh) {
    const Screen& s = screen();
    x = static_cast<int>(s.content_x); y = static_cast<int>(s.content_y);
    w = static_cast<int>(s.content_w); h = static_cast<int>(s.content_h);
    sw = s.px_w; sh = s.px_h;
}

// ---------------------------------------------------------------------------------------------------------------
// view storage
// ---------------------------------------------------------------------------------------------------------------
static Class C_UIResponder, C_UIView, C_UIWindow, C_UIViewController, C_UIApplication, C_CALayer, C_CAEAGLLayer, C_UITouch, C_UIEvent,
    C_UIColor, C_UIFont, C_UIFontDescriptor, C_UIScreen, C_UIImage, C_UIGestureRecognizer, C_UITapGR, C_UIPanGR, C_ULongGR,
    C_UISwipeGR, C_UIControl;

struct LayerExt : Ext {
    CGRect bounds{{0, 0}, {0, 0}};
    CGPoint position{0, 0}, anchor{0.5, 0.5};
    double opacity = 1, scale = 1, z = 0, corner = 0;
    bool hidden = false, opaque = false, masks = false;
    id delegate = nullptr;            // weak (the view)
    id drawable_props = nullptr, contents = nullptr, background = nullptr;
    // borders and the specializations the compositor paints itself (CAShapeLayer, CAGradientLayer, CATextLayer)
    double border = 0, line_w = 1, grad_radius = 0;
    id border_color = nullptr, fill_color = nullptr, stroke_color = nullptr, shape_path = nullptr;
    id colors = nullptr, locations = nullptr, text = nullptr;
    CGPoint grad_start{0.5, 0}, grad_end{0.5, 1};
    std::vector<id> sublayers;
    id superlayer = nullptr;          // weak
    ~LayerExt() override {
        release(border_color); release(fill_color); release(stroke_color); release(shape_path);
        release(colors); release(locations); release(text);
        release(drawable_props); release(contents); release(background);
        for (id l : sublayers) {
            if (auto* sub = ext_as<LayerExt>(l)) sub->superlayer = nullptr;   // a sublayer the app still holds must not point at this one
            release(l);
        }
    }
};

struct ViewExt;                                       // defined below
static ViewExt* vx_find(id v);                        // lookup only, over both the Ext slot and the side map

struct ViewExt : Ext {
    CGRect bounds{{0, 0}, {0, 0}};
    CGPoint center{0, 0};
    CGAffineTransform transform{1, 0, 0, 1, 0, 0};
    double alpha = 1, content_scale = 1;
    bool hidden = false, interaction = true, multitouch = false, opaque = true, clips = false, exclusive = false;
    long tag = 0, content_mode = 0;
    long text_align = 0, num_lines = 1;   // UILabel: NSTextAlignment and numberOfLines, read by the compositor
    NSUInteger autoresize = 0;
    id layer = nullptr, background = nullptr;
    id superview = nullptr;           // weak
    id controller = nullptr;          // weak: the view controller whose root view this is
    std::vector<id> subviews;
    std::vector<id> recognizers;
    std::unordered_map<std::string, id> props;   // controls: text, font, image, title, ...
    long dirty = 0;                  // bumped by setNeedsDisplay: the cached drawRect: pixels are stale
    id drawn_ctx = nullptr;          // the CGContext of this view's own drawing, kept between frames
    uint64_t drawn_hash = 0;
    ~ViewExt() override {
        release(drawn_ctx);
        for (id v : subviews) { if (ViewExt* e = vx_find(v)) e->superview = nullptr; release(v); }
        for (id g : recognizers) release(g);
        release(layer);
        release(background);
        for (auto& kv : props) release(kv.second);
    }
};
struct WindowExt : ViewExt { id root = nullptr; bool key = false; double level = 0; ~WindowExt() override { release(root); } };
struct VCExt : Ext {
    id view = nullptr, presented = nullptr, title = nullptr, nib_name = nullptr, storyboard = nullptr;
    id presenting = nullptr, parent = nullptr;   // weak
    std::vector<id> children;
    std::unordered_map<std::string, id> props;
    bool loading = false, did_load = false;
    NSUInteger selected = 0;   // UITabBarController: index of the child on screen
    ~VCExt() override {
        if (view) if (ViewExt* e = vx_find(view)) e->controller = nullptr;
        release(view); release(presented); release(title); release(nib_name); release(storyboard);
        for (id c : children) release(c);
        for (auto& kv : props) release(kv.second);
    }
};

static VCExt* cx(id vc);   // defined below; a controller's state lives here, never in a view ext

static Ext* make_plain_view_ext() { return new ViewExt(); }
static Ext* make_window_ext() { return new WindowExt(); }

// Lookup only: the view record for v, including one minted beside a foreign Ext. Never creates, so readers (layout,
// destructors, hit-testing) cannot invent state for an object they were merely asked about.
static ViewExt* vx_find(id v) {
    if (!v || !has_header(v)) return nullptr;
    if (ViewExt* x = dynamic_cast<ViewExt*>(ext_checked(v))) return x;
    if (Ext* w = ext_side_find(v, &typeid(WindowExt))) return static_cast<ViewExt*>(w);
    return static_cast<ViewExt*>(ext_side_find(v, &typeid(ViewExt)));
}

static ViewExt* vx(id v) {
    if (!v || !has_header(v)) return nullptr;
    // A view controller is not a view: its state lives in VCExt. Attaching a plain ViewExt to one (which happens when it
    // is messaged with a UIView selector) made `cx` answer null afterwards, and the controller bookkeeping then called
    // `std::vector<AppObj*>::push_back` through that null - the fault at loader +0x2c5e9c. Route the view selectors to
    // the controller's own view instead, which is what UIKit does.
    if (is_kind(v, C_UIViewController)) {
        VCExt* c = cx(v);
        return c && c->view ? vx(c->view) : nullptr;
    }
    Ext*& e = ext_slot(v);
    if (ViewExt* x = dynamic_cast<ViewExt*>(ext_checked(v))) return x;
    if (!e) {
        ViewExt* x = is_kind(v, C_UIWindow) ? static_cast<ViewExt*>(new WindowExt()) : new ViewExt();
        e = x;
        return x;
    }
    // The slot already belongs to another subsystem. Keep that record and mint the view record beside it, exactly as
    // `cx` does for controllers: answering null here is the fault inside `view_set_frame` (ViewExt::bounds, +0x28) for
    // the UIView the app allocates in -init immediately after setRootViewController: (frame-diag: hdr=1 ext=other
    // isa=<UIView> cls=UIView kindView=1).
    return static_cast<ViewExt*>(is_kind(v, C_UIWindow) ? ext_side(v, &typeid(WindowExt), &make_window_ext)
                                                       : ext_side(v, &typeid(ViewExt), &make_plain_view_ext));
}
static WindowExt* wx(id v) { return dynamic_cast<WindowExt*>(vx(v)); }
static VCExt* cx(id vc) {
    if (!vc) return nullptr;
    if (VCExt* c = ext_as<VCExt>(vc)) return c;
    // The object's Ext slot can already belong to another subsystem (the run showed a controller whose slot held a
    // foreign ext, so `ext_get<VCExt>` answered null and the child was pushed through a null vector). Keep that ext and
    // give the controller its own bookkeeping alongside it, rather than dropping the controller or the child.
    static std::unordered_map<id, VCExt*> side;
    auto it = side.find(vc);
    if (it != side.end()) return it->second;
    VCExt* c = new VCExt();
    // A controller always has a view: give it the default one here so `vx(controller)` (which answers the controller's
    // own view) can never hand a null view to the frame setter - the fault at fault=0x18 in the frame hook.
    const Screen& s0 = screen();
    c->view = send(send_cls(C_UIView, "alloc"), "initWithFrame:", CGRect{{0, 0}, {s0.w_pt, s0.h_pt}});
    side[vc] = c;
    return c;
}
static LayerExt* lx(id l) { return ext_get<LayerExt>(l); }

// Names the object that arrives at a parent/child or recognizer call without the Ext the code needs: pointer, isa,
// resolved class, whether our header is present and what the Ext slot actually holds. Lookup only, no creation.
static const char* ext_kind_name(Ext* e) {
    if (!e) return "none";
    if (dynamic_cast<WindowExt*>(e)) return "WindowExt";
    if (dynamic_cast<VCExt*>(e)) return "VCExt";
    if (dynamic_cast<ViewExt*>(e)) return "ViewExt";
    if (dynamic_cast<LayerExt*>(e)) return "LayerExt";
    return "other";
}
static void ext_diag(const char* site, id owner, id child, const char* need) {
    static std::atomic<int> shown{0};
    if (shown.fetch_add(1) > 60) return;
    const uintptr_t o = reinterpret_cast<uintptr_t>(owner);
    const uintptr_t c = reinterpret_cast<uintptr_t>(child);
    Ext* oe = nullptr;
    if (owner && has_header(owner)) oe = ext_slot(owner);
    Ext* ce = nullptr;
    if (child && has_header(child)) ce = ext_slot(child);
    std::printf("[ext-diag] %s need=%s owner=0x%08x isa=0x%08x hdr=%d ext=%s | child=0x%08x hdr=%d ext=%s\n", site,
                need, static_cast<uint32_t>(o), owner && has_header(owner) ? owner->isa : 0u,
                owner && has_header(owner) ? 1 : 0, ext_kind_name(oe), static_cast<uint32_t>(c),
                child && has_header(child) ? 1 : 0, ext_kind_name(ce));
}

static CGRect view_frame(ViewExt* e) {
    return {{e->center.x - e->bounds.size.width / 2, e->center.y - e->bounds.size.height / 2}, e->bounds.size};
}
static void view_set_frame(id v, CGRect r) {
    ViewExt* e = vx(v);
    // A null here is the fault at 0x18 (ViewExt::bounds), so state which of the three reasons produced it instead of
    // letting the fault address stand in for the cause: no header, a slot owned by another subsystem, or a controller
    // whose own view is still null.
    if (!e) {
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 8) {
            Ext* own = (v && has_header(v)) ? ext_slot(v) : nullptr;
            std::printf("[frame-diag] v=0x%08x hdr=%d ext=%s isa=0x%08x cls=%s kindVC=%d kindView=%d\n",
                        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(v)), v && has_header(v) ? 1 : 0,
                        ext_kind_name(own), v && has_header(v) ? v->isa : 0u,
                        v ? class_name(class_of(v)) : "(nil)", v ? is_kind(v, C_UIViewController) : 0,
                        v ? is_kind(v, C_UIView) : 0);
        }
    }
    e->bounds.size = r.size;
    e->center = {r.origin.x + r.size.width / 2, r.origin.y + r.size.height / 2};
    if (e->layer) { LayerExt* l = lx(e->layer); l->bounds = e->bounds; l->position = e->center; }
}

static id g_app, g_key_window;
static std::vector<id> g_windows;

// ---------------------------------------------------------------------------------------------------------------
// touches
// ---------------------------------------------------------------------------------------------------------------
struct TouchExt : Ext {
    CGPoint loc{0, 0}, prev{0, 0};   // window coordinates
    long phase = 0;
    long taps = 1;
    double timestamp = 0, began = 0;
    id view = nullptr, window = nullptr;
    ~TouchExt() override { release(view); release(window); }
};
struct EventExt : Ext { std::vector<id> touches; double timestamp = 0; ~EventExt() override { for (id t : touches) release(t); } };

static CGPoint convert_to_view(id view, CGPoint p_window);
static CGPoint convert_from_view(id view, CGPoint p);

struct HostTouch { int id; int phase; float x, y; };
static std::mutex g_touch_mu;
static std::vector<HostTouch> g_host_touches;

extern "C" void app_host_touch(int pid, int phase, float nx, float ny) {
    std::lock_guard<std::mutex> l(g_touch_mu);
    if (phase == 1 && !g_host_touches.empty() && g_host_touches.back().id == pid && g_host_touches.back().phase == 1) {
        g_host_touches.back().x = nx;
        g_host_touches.back().y = ny;
        return;
    }
    if (g_host_touches.size() >= 4096) g_host_touches.clear();   // nobody is draining: the engine-mode queue owns the input
    g_host_touches.push_back({pid, phase, nx, ny});
    run_loop_wake();   // delivered on the main loop's next pass, which should not wait out its sleep first
}

static id hit_test(id view, CGPoint p_window);
static void table_sweep(id v, int depth);       // app_uikit.cpp: rows of every table that was reloaded
static void table_touch_ended(id touched);

static void deliver(const std::vector<id>& touches, const char* sel_name, id event) {
    // group by view, one message per view (UIKit sends each view only the touches that belong to it)
    std::map<id, std::vector<id>> by_view;
    for (id t : touches) by_view[ext_get<TouchExt>(t)->view].push_back(t);
    for (auto& [view, ts] : by_view) {
        if (!view) continue;
        id set = send_cls(class_named("NSSet"), "setWithArray:", arr(ts));
        // UIKit hands the touch to the hit view, whose own touchesBegan: forwards it along the responder chain when it
        // does not handle it. A UIImageView does not; the Swift view above it in this app does (taps start the launch
        // sequence), so the chain has to be walked here.
        // Only the app's own classes are candidates: every framework view here shares one fake implementation and so
        // "responds" to touchesBegan: even though UIKit's UIImageView does not handle it.
        id target = view;
        for (id v = view; v; v = vx(v) ? vx(v)->superview : nullptr) {
            const char* cn = class_name(class_of(v));
            if (cn && std::strncmp(cn, "_Tt", 3) == 0 && responds(v, sel(sel_name))) { target = v; break; }
        }
        if (trace_enabled("touch")) {
            CGPoint p = ext_get<TouchExt>(ts[0])->loc;
            log("%s -> %s (%zu) at %.1f,%.1f", sel_name, class_name(class_of(target)), ts.size(), p.x, p.y);
        }
        send<void>(target, sel_name, set, event);
    }
}

static void recognizers_on_end(id touch);
static void recognizers_on_begin(id touch);
static void recognizers_on_move(id touch);
static void recognizers_on_cancel(id touch);
static id window_at(CGPoint p);

static void deliver_host_touches() {
    std::vector<HostTouch> batch;
    {
        std::lock_guard<std::mutex> l(g_touch_mu);
        batch.swap(g_host_touches);
    }
    if (batch.empty() || !g_key_window) return;
    static std::map<int, id> live;
    static id event = nullptr;
    if (!event) event = alloc(C_UIEvent);
    const Screen& s = screen();
    double t = now_s();
    for (const HostTouch& h : batch) {
        // surface -> guest points (the guest screen may be letterboxed inside the surface)
        double px = h.x * s.px_w, py = h.y * s.px_h;
        CGPoint p{(px - s.content_x) * s.w_pt / s.content_w, (py - s.content_y) * s.h_pt / s.content_h};
        id& touch = live[h.id];
        if (h.phase == 0 || !touch) {
            if (touch) release(touch);
            touch = alloc(C_UITouch);
            auto* te = ext_get<TouchExt>(touch);
            te->loc = te->prev = p;
            te->began = t;
            id win = window_at(p);
            te->window = retain(win);
            id v = win ? hit_test(win, p) : nullptr;
            te->view = retain(v ? v : win);
            if (h.phase != 0) { te->phase = 0; }
        }
        auto* te = ext_get<TouchExt>(touch);
        te->prev = te->loc;
        te->loc = p;
        te->timestamp = t;
        te->phase = h.phase == 0 ? 0 : h.phase == 1 ? 1 : h.phase == 3 ? 3 : 4;
        auto* ee = ext_get<EventExt>(event);
        for (id x : ee->touches) release(x);
        ee->touches.clear();
        for (auto& kv : live) if (kv.second) ee->touches.push_back(retain(kv.second));
        ee->timestamp = t;
        const char* sel_name = te->phase == 0 ? "touchesBegan:withEvent:" : te->phase == 1 ? "touchesMoved:withEvent:" : te->phase == 3 ? "touchesEnded:withEvent:" : "touchesCancelled:withEvent:";
        void* pool = pool_push();
        deliver({touch}, sel_name, event);
        if (te->phase == 0) recognizers_on_begin(touch);
        if (te->phase == 1) recognizers_on_move(touch);
        if (te->phase == 3) { recognizers_on_end(touch); table_touch_ended(te->view); }
        if (te->phase == 4) recognizers_on_cancel(touch);
        pool_pop(pool);
        // UIKit reports a touch that did not move on the next event dispatch as Stationary, not as Began again. A touch
        // left in Began is a press the engine never sees held, so "hold to accelerate"-style controls never engage.
        if (te->phase == 0 || te->phase == 1) te->phase = 2;
        if (te->phase >= 3) {
            release(touch);
            live.erase(h.id);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// geometry helpers
// ---------------------------------------------------------------------------------------------------------------
static CGPoint origin_in_window(id view) {
    double x = 0, y = 0;
    for (id v = view; v; v = vx(v)->superview) {
        ViewExt* e = vx(v);
        if (!e) break;
        CGRect f = view_frame(e);
        if (is_kind(v, C_UIWindow) && !e->superview) break;
        x += f.origin.x - e->bounds.origin.x;
        y += f.origin.y - e->bounds.origin.y;
    }
    return {x, y};
}
static CGPoint convert_to_view(id view, CGPoint p) { CGPoint o = origin_in_window(view); return {p.x - o.x, p.y - o.y}; }
static CGPoint convert_from_view(id view, CGPoint p) { CGPoint o = origin_in_window(view); return {p.x + o.x, p.y + o.y}; }

// Touches belong to the window under the finger, not to the key window: an SDK (an ad network, an analytics overlay)
// can install a tiny key window above the app's own, and the app's window still has to receive the touches.
static id window_at(CGPoint p) {
    id best = nullptr;
    for (id w : g_windows) {
        WindowExt* e = wx(w);
        if (!e || e->hidden || e->alpha < 0.01) continue;
        CGRect f = view_frame(e);
        if (p.x < f.origin.x || p.y < f.origin.y || p.x >= f.origin.x + f.size.width || p.y >= f.origin.y + f.size.height) continue;
        if (!best || e->level >= wx(best)->level) best = w;
    }
    return best ? best : g_key_window;
}

static id hit_test(id view, CGPoint pw) {
    ViewExt* e = vx(view);
    if (!e || e->hidden || !e->interaction || e->alpha < 0.01) return nullptr;
    CGPoint local = convert_to_view(view, pw);
    // A view the guest sized through Auto Layout (constraints, no setFrame:) has an empty bounds while its frame
    // answers the screen; hit testing has to use that effective rect or every touch falls through to the window and the
    // app's own views never hear about a tap.
    CGRect rect = e->bounds;
    if (rect.size.width <= 0 || rect.size.height <= 0) rect = {{0, 0}, view_frame(e).size};
    bool inside = local.x >= rect.origin.x && local.y >= rect.origin.y && local.x < rect.origin.x + rect.size.width &&
                  local.y < rect.origin.y + rect.size.height;
    if (trace_enabled("touch"))
        log("hit %s local=%.1f,%.1f rect=%.0f,%.0f %.0fx%.0f inside=%d subs=%zu", class_name(class_of(view)), local.x,
            local.y, rect.origin.x, rect.origin.y, rect.size.width, rect.size.height, inside ? 1 : 0, e->subviews.size());
    if (!inside && !is_kind(view, C_UIWindow)) return nullptr;
    for (auto it = e->subviews.rbegin(); it != e->subviews.rend(); ++it)
        if (id h = hit_test(*it, pw)) return h;
    return view;
}

static void add_subview(id parent, id child, long index);
static id view_window(id v);
static void notify_window_changed(id v, int depth);

// A container controller (a tab bar, a navigation stack) owns the child that is on screen: that child's view has to be
// in the container's view before either of them hears about appearing, exactly as UIKit arranges it.
static void view_will_appear(id vc, bool appear, int depth = 0) {
    if (!vc) return;
    VCExt* e = cx(vc);
    if (appear && e && !e->children.empty() && depth < 4) {
        id child = responds(vc, sel("selectedViewController")) ? send(vc, "selectedViewController") : nullptr;
        if (!child) child = e->children.front();
        id pv = send(vc, "view");
        id cv = child ? send(child, "view") : nullptr;
        if (pv && cv) {
            const Screen& s = screen();
            view_set_frame(cv, {{0, 0}, {s.w_pt, s.h_pt}});
            if (vx(cv)->superview != pv) add_subview(pv, cv, -1);
        }
        if (child && child != vc) view_will_appear(child, appear, depth + 1);
    }
    send<void>(vc, appear ? "viewWillAppear:" : "viewWillDisappear:", 0);
    send<void>(vc, appear ? "viewDidAppear:" : "viewDidDisappear:", 0);
}

static void add_subview(id parent, id child, long index = -1) {
    if (!child || child == parent) return;
    ViewExt* pe = vx(parent);
    ViewExt* ce = vx(child);
    if (!pe || !ce) {
        // A guest object that is not one of our view instances cannot take part in the tree; say so, because a silently
        // dropped addSubview leaves the window empty with no other trace of why.
        if (getenv("LOADER_UI_TRACE"))
            log("addSubview skipped: parent %p (%s ext=%d) child %p (%s ext=%d)", static_cast<void*>(parent),
                parent ? class_name(class_of(parent)) : "nil", pe ? 1 : 0, static_cast<void*>(child),
                child ? class_name(class_of(child)) : "nil", ce ? 1 : 0);
        return;
    }
    if (getenv("LOADER_UI_TRACE"))
        log("addSubview %s(%p) <- %s(%p) index %ld", class_name(class_of(parent)), static_cast<void*>(parent),
            class_name(class_of(child)), static_cast<void*>(child), index);
    retain(child);
    if (ce->superview) {
        ViewExt* old = vx(ce->superview);
        auto it = std::find(old->subviews.begin(), old->subviews.end(), child);
        if (it != old->subviews.end()) { old->subviews.erase(it); release(child); }
    }
    if (responds(child, sel("willMoveToSuperview:"))) send<void>(child, "willMoveToSuperview:", parent);
    if (index < 0 || static_cast<size_t>(index) > pe->subviews.size()) pe->subviews.push_back(child);
    else pe->subviews.insert(pe->subviews.begin() + index, child);
    ce->superview = parent;
    if (ce->layer && pe->layer) { LayerExt* pl = lx(pe->layer); LayerExt* cl = lx(ce->layer); if (!cl->superlayer) { pl->sublayers.push_back(retain(ce->layer)); cl->superlayer = pe->layer; } }
    send<void>(child, "didMoveToSuperview");
    // -didMoveToWindow goes to the whole subtree, and again when an ancestor joins a window: UIKit changes a view's
    // window for every descendant of the view that moved, not just for the view -addSubview: was sent to. This app's
    // keypad builds its buttons in -didMoveToWindow, guarded by `window != nil`; sending the callback only once, at
    // -addSubview: time (when the controller's own view was still detached), left CalculatorKeypadView with no buttons
    // and therefore nothing to lay out or paint.
    notify_window_changed(child, 0);
    send<void>(parent, "didAddSubview:", child);
}
static void remove_from_superview(id child) {
    ViewExt* ce = vx(child);
    if (!ce || !ce->superview) return;
    id parent = ce->superview;
    ViewExt* pe = vx(parent);
    send<void>(parent, "willRemoveSubview:", child);
    if (ce->layer && pe->layer) {
        LayerExt* pl = lx(pe->layer);
        auto it = std::find(pl->sublayers.begin(), pl->sublayers.end(), ce->layer);
        if (it != pl->sublayers.end()) { pl->sublayers.erase(it); lx(ce->layer)->superlayer = nullptr; release(ce->layer); }
    }
    ce->superview = nullptr;
    auto it = std::find(pe->subviews.begin(), pe->subviews.end(), child);
    if (it != pe->subviews.end()) pe->subviews.erase(it);
    send<void>(child, "didMoveToSuperview");
    send<void>(child, "didMoveToWindow");
    release(child);
}
static id view_window(id v) {
    for (; v; v = vx(v) ? vx(v)->superview : nullptr)
        if (is_kind(v, C_UIWindow)) return v;
    return nullptr;
}

// Sends -willMoveToWindow:/ -didMoveToWindow to a view and its descendants. The window is computed per view, so a view
// that just joined a detached parent hears the callback with a nil window (which is what UIKit does on removal) and
// hears it again with the real window once the hierarchy is attached.
static void notify_window_changed(id v, int depth) {
    ViewExt* e = vx(v);
    if (!e || depth > 32) return;
    id w = view_window(v);
    if (w) send<void>(v, "willMoveToWindow:", w);
    send<void>(v, "didMoveToWindow");
    // The callback may add or remove subviews (this app's keypad creates its buttons there), so walk a snapshot.
    const std::vector<id> kids = e->subviews;
    for (id s : kids) notify_window_changed(s, depth + 1);
}

static id view_layer(id v) {
    ViewExt* e = vx(v);
    if (!e) return nullptr;
    if (!e->layer) {
        Class lc = send<Class>(cls_obj(class_of(v)), "layerClass");
        if (!lc) lc = C_CALayer;
        e->layer = send(send_cls(lc, "alloc"), "init");
        LayerExt* l = lx(e->layer);
        l->delegate = v;
        l->bounds = e->bounds;
        l->position = e->center;
        l->scale = e->content_scale;
    }
    return e->layer;
}

// ---------------------------------------------------------------------------------------------------------------
// UIColor / UIFont
// ---------------------------------------------------------------------------------------------------------------
struct ColorExt : Ext { double r = 0, g = 0, b = 0, a = 1; id pattern = nullptr; ~ColorExt() override { release(pattern); } };

    // A color can reach these selectors without our initialiser (class-cluster member, copy, guest-built constant), so a
    // plain lookup answered null and the component store faulted at offset 0x8 - the frame-hook fault at
    // module+0x2cd0f0. Mint the record on first use, in the Ext slot or beside a foreign ext.
    static auto clx = [](id col) -> ColorExt* {
        if (!col || !has_header(col)) return nullptr;
        if (ColorExt* e = ext_as<ColorExt>(col)) return e;
        Ext*& slot = ext_slot(col);
        if (!slot) { ColorExt* e = new ColorExt(); slot = e; return e; }
        static std::unordered_map<id, ColorExt*> side;
        auto it = side.find(col);
        if (it != side.end()) return it->second;
        ColorExt* e = new ColorExt();
        side[col] = e;
        return e;
    };
static id color(double r, double g, double b, double a) {
    id c = alloc(C_UIColor);
    auto* e = clx(c);
    e->r = r; e->g = g; e->b = b; e->a = a;
    return autorelease(c);
}
bool color_components(id c, double rgba[4]) {
    ColorExt* e = ext_as<ColorExt>(c);
    if (!e) return false;
    rgba[0] = e->r; rgba[1] = e->g; rgba[2] = e->b; rgba[3] = e->a;
    return true;
}
id make_color(double r, double g, double b, double a) { return color(r, g, b, a); }

// ---- software compositor ---------------------------------------------------------------------------------------
// Views carry frames, background colours and a tree, but nothing turned them into pixels: an app that draws through
// UIKit instead of GL (a storyboard app) was left with an empty window. Walk the key window's tree into an RGBA
// buffer and present it through the GL backend. Backgrounds (with the layer's corner radius), `UILabel` text through the
// host's text engine, and `UIImageView` bitmaps are painted; anything the guest draws through CoreGraphics into its own
// context still belongs to the guest's drawing code.
static id prop(id view, const char* key);   // defined below, once the view classes exist
double font_size(id f);

namespace {

// The host's text engine (Android Paint + Canvas over JNI, see platform/android_app.cpp). Weak, so a host without one
// still links and the compositor falls back to its metric estimate.
extern "C" int host_text_measure(const uint16_t*, int, float, float*, float*, float*, float*) __attribute__((weak));
extern "C" int host_text_draw(const uint16_t*, int, float, uint32_t, uint8_t*, int, int, float, float)
    __attribute__((weak));

// Label painting and the debug overlay: defined further down, used by ui_paint. All unnamed namespaces in a translation
// unit are the same namespace, so this declaration and that definition are one function.
void ui_draw_label(std::vector<uint8_t>& px, int w, int h, id v, const ViewExt* e, double x, double y, double rw,
                   double rh, double scale);
void ui_overlay(id v, std::vector<uint8_t>& px, int w, int h, double ox, double oy, double scale, int depth);

// The device's own TrueType font, used when the host has no text engine. Loaded once; null when no font parses.
ttf::Font* ui_font() {
    static ttf::Font f;
    static bool tried = false;
    if (!tried) {
        tried = true;
        if (!ttf::load(f, {"/system/fonts/Roboto-Regular.ttf", "/system/fonts/RobotoStatic-Regular.ttf",
                           "/system/fonts/DroidSans.ttf"})) {
            log("ui text: no TrueType font on this device; labels will be blank");
        }
    }
    return f.valid ? &f : nullptr;
}

void ui_text_run_ttf(std::vector<uint8_t>& px, int w, int h, const std::string& text, double x, double y, double rw,
                     double rh, double size, const double rgba[4], long align);

// The compositor's clip: set while painting a view that clips to its bounds (clipsToBounds, or a layer's
// masksToBounds). Every primitive intersects its pixel bounds with it, so any tree clips without threading a
// rectangle through every call.
static thread_local bool t_clip_on = false;
static thread_local double t_clip[4] = {0, 0, 0, 0};
static void clip_bounds(int& x0, int& y0, int& x1, int& y1) {
    if (!t_clip_on) return;
    x0 = std::max<int>(x0, static_cast<int>(std::floor(t_clip[0])));
    y0 = std::max<int>(y0, static_cast<int>(std::floor(t_clip[1])));
    x1 = std::min<int>(x1, static_cast<int>(std::ceil(t_clip[2])));
    y1 = std::min<int>(y1, static_cast<int>(std::ceil(t_clip[3])));
}

struct ClipScope {
    bool prev_on = false;
    double prev[4] = {0, 0, 0, 0};
    ClipScope(bool on, double x0, double y0, double x1, double y1) : prev_on(t_clip_on) {
        for (int i = 0; i < 4; ++i) prev[i] = t_clip[i];
        if (!on) return;
        t_clip[0] = t_clip_on ? std::max(x0, t_clip[0]) : x0;
        t_clip[1] = t_clip_on ? std::max(y0, t_clip[1]) : y0;
        t_clip[2] = t_clip_on ? std::min(x1, t_clip[2]) : x1;
        t_clip[3] = t_clip_on ? std::min(y1, t_clip[3]) : y1;
        t_clip_on = true;
    }
    ~ClipScope() {
        t_clip_on = prev_on;
        for (int i = 0; i < 4; ++i) t_clip[i] = prev[i];
    }
};

void ui_fill(std::vector<uint8_t>& px, int w, int h, double x, double y, double rw, double rh, const ColorExt& c) {
    if (rw <= 0 || rh <= 0 || c.a <= 0.004) return;
    int x0 = std::max(0, static_cast<int>(std::floor(x))), y0 = std::max(0, static_cast<int>(std::floor(y)));
    int x1 = std::min(w, static_cast<int>(std::ceil(x + rw))), y1 = std::min(h, static_cast<int>(std::ceil(y + rh)));
    clip_bounds(x0, y0, x1, y1);
    const int r = static_cast<int>(c.r * 255), g = static_cast<int>(c.g * 255), b = static_cast<int>(c.b * 255);
    const int a = static_cast<int>(c.a * 255);
    for (int yy = y0; yy < y1; ++yy) {
        uint8_t* row = px.data() + static_cast<size_t>(yy) * w * 4;
        for (int xx = x0; xx < x1; ++xx) {
            uint8_t* p = row + static_cast<size_t>(xx) * 4;
            p[0] = static_cast<uint8_t>((p[0] * (255 - a) + r * a) / 255);
            p[1] = static_cast<uint8_t>((p[1] * (255 - a) + g * a) / 255);
            p[2] = static_cast<uint8_t>((p[2] * (255 - a) + b * a) / 255);
            p[3] = 255;
        }
    }
}

// A rounded rectangle filled with analytic coverage: the distance from the pixel centre to the rect shrunk by the corner
// radius, clamped, gives a one-pixel-wide antialiased edge. Buttons and cards in this app are rounded, so the corner
// radius is what makes the keypad look like a keypad instead of a grid of squares.
void ui_fill_round(std::vector<uint8_t>& px, int w, int h, double x, double y, double rw, double rh, double radius,
                   const ColorExt& c) {
    if (rw <= 0 || rh <= 0 || c.a <= 0.004) return;
    const double r = std::clamp(radius, 0.0, std::min(rw, rh) / 2);
    if (r < 0.5) { ui_fill(px, w, h, x, y, rw, rh, c); return; }
    const double x0 = x + r, x1 = x + rw - r, y0 = y + r, y1 = y + rh - r;
    int ix0 = std::max(0, static_cast<int>(std::floor(x))), iy0 = std::max(0, static_cast<int>(std::floor(y)));
    int ix1 = std::min(w, static_cast<int>(std::ceil(x + rw))), iy1 = std::min(h, static_cast<int>(std::ceil(y + rh)));
    clip_bounds(ix0, iy0, ix1, iy1);
    const double cr = c.r * 255, cg = c.g * 255, cb = c.b * 255;
    for (int yy = iy0; yy < iy1; ++yy) {
        uint8_t* row = px.data() + static_cast<size_t>(yy) * w * 4;
        for (int xx = ix0; xx < ix1; ++xx) {
            const double cx = xx + 0.5, cy = yy + 0.5;
            const double qx = std::clamp(cx, x0, x1), qy = std::clamp(cy, y0, y1);
            const double dx = cx - qx, dy = cy - qy;
            const double dist = std::sqrt(dx * dx + dy * dy);
            const double cov = std::clamp(r + 0.5 - dist, 0.0, 1.0);
            const double a = cov * c.a;
            if (a <= 0.004) continue;
            uint8_t* p = row + static_cast<size_t>(xx) * 4;
            const int ai = static_cast<int>(std::lround(a * 255));
            p[0] = static_cast<uint8_t>((p[0] * (255 - ai) + static_cast<int>(cr) * ai) / 255);
            p[1] = static_cast<uint8_t>((p[1] * (255 - ai) + static_cast<int>(cg) * ai) / 255);
            p[2] = static_cast<uint8_t>((p[2] * (255 - ai) + static_cast<int>(cb) * ai) / 255);
            p[3] = 255;
        }
    }
}

// Scaled, bilinear blit of a premultiplied RGBA8 bitmap into the destination rect. `UIImage`s are premultiplied, so the
// source channels can be added straight onto a destination that is already opaque.
void ui_blit_crop(std::vector<uint8_t>& px, int w, int h, double x, double y, double rw, double rh, const uint8_t* src,
                  int sw, int sh, double u0, double v0, double u1, double v1) {
    if (!src || sw <= 0 || sh <= 0 || rw <= 0 || rh <= 0) return;
    int ix0 = std::max(0, static_cast<int>(std::floor(x))), iy0 = std::max(0, static_cast<int>(std::floor(y)));
    int ix1 = std::min(w, static_cast<int>(std::ceil(x + rw))), iy1 = std::min(h, static_cast<int>(std::ceil(y + rh)));
    clip_bounds(ix0, iy0, ix1, iy1);
    for (int yy = iy0; yy < iy1; ++yy) {
        uint8_t* row = px.data() + static_cast<size_t>(yy) * w * 4;
        const double sy = std::clamp(v0 * sh + (yy + 0.5 - y) / rh * (v1 - v0) * sh - 0.5, 0.0, sh - 1.0);
        const int y0 = static_cast<int>(sy), y1 = std::min(sh - 1, y0 + 1);
        const double fy = sy - y0;
        for (int xx = ix0; xx < ix1; ++xx) {
            const double sx = std::clamp(u0 * sw + (xx + 0.5 - x) / rw * (u1 - u0) * sw - 0.5, 0.0, sw - 1.0);
            const int x0 = static_cast<int>(sx), x1 = std::min(sw - 1, x0 + 1);
            const double fx = sx - x0;
            const uint8_t* p00 = src + (static_cast<size_t>(y0) * sw + x0) * 4;
            const uint8_t* p10 = src + (static_cast<size_t>(y0) * sw + x1) * 4;
            const uint8_t* p01 = src + (static_cast<size_t>(y1) * sw + x0) * 4;
            const uint8_t* p11 = src + (static_cast<size_t>(y1) * sw + x1) * 4;
            uint8_t* d = row + static_cast<size_t>(xx) * 4;
            for (int c = 0; c < 4; ++c) {
                const double top = p00[c] * (1 - fx) + p10[c] * fx;
                const double bot = p01[c] * (1 - fx) + p11[c] * fx;
                const int s = static_cast<int>(std::lround(top * (1 - fy) + bot * fy));
                const int a = static_cast<int>(std::lround((p00[3] * (1 - fx) + p10[3] * fx) * (1 - fy) +
                                                           (p01[3] * (1 - fx) + p11[3] * fx) * fy));
                d[c] = static_cast<uint8_t>(std::min(255, s + d[c] * (255 - a) / 255));
            }
            d[3] = 255;
        }
    }
}

void ui_blit(std::vector<uint8_t>& px, int w, int h, double x, double y, double rw, double rh, const uint8_t* src, int sw,
             int sh) {
    ui_blit_crop(px, w, h, x, y, rw, rh, src, sw, sh, 0, 0, 1, 1);
}

float ui_text_measure(const std::u16string& s, double size, float* ascent, float* descent) {
    float w = 0, a = 0, d = 0, l = 0;
    if (host_text_measure && !s.empty() &&
        host_text_measure(reinterpret_cast<const uint16_t*>(s.data()), static_cast<int>(s.size()),
                          static_cast<float>(size), &w, &a, &d, &l)) {
        if (ascent) *ascent = a;
        if (descent) *descent = d;
        return w;
    }
    if (ttf::Font* f = ui_font()) {
        double adv = 0;
        for (char16_t c : s) adv += ttf::advance(*f, c, size);
        double as = 0, de = 0;
        ttf::metrics(*f, size, as, de);
        if (ascent) *ascent = static_cast<float>(as);
        if (descent) *descent = static_cast<float>(de);
        return static_cast<float>(adv);
    }
    if (ascent) *ascent = static_cast<float>(size * 0.8);
    if (descent) *descent = static_cast<float>(size * 0.2);
    return static_cast<float>(0.55 * size * static_cast<double>(s.size()));
}

// One run of text: rendered by the host engine into a scratch buffer the size of the run's rect, then premultiplied-over
// onto the frame. The baseline sits so a single line is vertically centred, which is what UILabel does.
void ui_text_run(std::vector<uint8_t>& px, int w, int h, const std::string& text, double x, double y, double rw,
                 double rh, double size, const double rgba[4], long align) {
    if (rh < 2 || rw < 2 || text.empty() || size < 1) return;
    if (!host_text_draw) {
        ui_text_run_ttf(px, w, h, text, x, y, rw, rh, size, rgba, align);
        return;
    }
    if (getenv("LOADER_UI_TRACE_TEXT")) {
        static int runs = 0;
        if (runs++ < 8)
            log("ui text: \"%s\" at %.1f,%.1f %.0fx%.0f size %.1f", text.c_str(), x, y, rw, rh, size);
    }
    std::u16string s16 = to16(text);
    const std::u16string& u = s16;
    float asc = 0, desc = 0;
    const float tw = ui_text_measure(u, size, &asc, &desc);
    int ix0 = std::max(0, static_cast<int>(std::floor(x))), iy0 = std::max(0, static_cast<int>(std::floor(y)));
    int ix1 = std::min(w, static_cast<int>(std::ceil(x + rw))), iy1 = std::min(h, static_cast<int>(std::ceil(y + rh)));
    clip_bounds(ix0, iy0, ix1, iy1);
    if (ix1 <= ix0 || iy1 <= iy0) return;
    const int sw = ix1 - ix0, sh = iy1 - iy0;
    std::vector<uint8_t> scratch(static_cast<size_t>(sw) * sh * 4, 0);
    double tx = x;
    if (align == 1) tx = x + (rw - tw) / 2;
    else if (align == 2) tx = x + rw - tw;
    const double baseline = y + (rh - (asc + desc)) / 2 + asc;
    const auto byte = [](double c) { return static_cast<uint32_t>(std::lround(std::clamp(c, 0.0, 1.0) * 255)); };
    const uint32_t color = byte(rgba[0]) << 24 | byte(rgba[1]) << 16 | byte(rgba[2]) << 8 | byte(rgba[3]);
    if (!host_text_draw(reinterpret_cast<const uint16_t*>(u.data()), static_cast<int>(u.size()), static_cast<float>(size),
                        color, scratch.data(), sw, sh, static_cast<float>(tx - ix0),
                        static_cast<float>(baseline - iy0))) {
        static bool said = false;
        if (!said && getenv("LOADER_UI_TRACE_TEXT")) {
            said = true;
            log("ui text: host engine refused \"%s\" at %.1f px", text.c_str(), size);
        }
        return;
    }
    for (int yy = iy0; yy < iy1; ++yy) {
        const uint8_t* s = scratch.data() + static_cast<size_t>(yy - iy0) * sw * 4;
        uint8_t* d = px.data() + static_cast<size_t>(yy) * w * 4 + static_cast<size_t>(ix0) * 4;
        for (int xx = ix0; xx < ix1; ++xx, s += 4, d += 4) {
            const int a = s[3];
            if (!a) continue;
            d[0] = static_cast<uint8_t>(std::min(255, s[0] + d[0] * (255 - a) / 255));
            d[1] = static_cast<uint8_t>(std::min(255, s[1] + d[1] * (255 - a) / 255));
            d[2] = static_cast<uint8_t>(std::min(255, s[2] + d[2] * (255 - a) / 255));
            d[3] = 255;
        }
    }
}

// The same run, drawn with the built-in TrueType rasterizer: per-glyph coverage bitmaps composited in the run's colour,
// clipped to the run's rect. Used when the host provides no text engine (the command-line loader), so labels still show.
void ui_text_run_ttf(std::vector<uint8_t>& px, int w, int h, const std::string& text, double x, double y, double rw,
                     double rh, double size, const double rgba[4], long align) {
    ttf::Font* f = ui_font();
    if (!f) return;
    const std::u16string u = to16(text);
    double total = 0;
    for (char16_t c : u) total += ttf::advance(*f, c, size);
    double asc = 0, desc = 0;
    ttf::metrics(*f, size, asc, desc);
    double pen = x;
    if (align == 1) pen = x + (rw - total) / 2;
    else if (align == 2) pen = x + rw - total;
    const double baseline = y + (rh - (asc + desc)) / 2 + asc;
    if (getenv("LOADER_UI_TRACE_TEXT")) {
        static int traced = 0;
        if (traced++ < 3) {
            log("ui ttf: \"%s\" size %.1f total %.1f asc %.1f desc %.1f rect %.0f,%.0f %.0fx%.0f baseline %.1f", text.c_str(),
                size, total, asc, desc, x, y, rw, rh, baseline);
            // One glyph as ASCII, so a wrong outline or box shows up in the log instead of only on screen.
            for (char probe_char : std::string("UmW")) {
                std::vector<uint8_t> probe;
                int pw = 0, ph = 0, pxo = 0, pyo = 0;
                if (!ttf::rasterize(*f, static_cast<uint32_t>(probe_char), size, probe, pw, ph, pxo, pyo)) {
                    log("ui ttf: '%c' did not rasterize", probe_char);
                    continue;
                }
                log("ui ttf: '%c' box %dx%d at %d,%d", probe_char, pw, ph, pxo, pyo);
                for (int yy = 0; yy < ph; yy += 2) {
                    std::string row;
                    for (int xx = 0; xx < pw; ++xx) row += probe[static_cast<size_t>(yy) * pw + xx] > 110 ? '#' : '.';
                    log("ui ttf: |%s|", row.c_str());
                }
            }
        }
    }
    const int cr = static_cast<int>(std::lround(std::clamp(rgba[0], 0.0, 1.0) * 255));
    const int cg = static_cast<int>(std::lround(std::clamp(rgba[1], 0.0, 1.0) * 255));
    const int cb = static_cast<int>(std::lround(std::clamp(rgba[2], 0.0, 1.0) * 255));
    const double alpha = std::clamp(rgba[3], 0.0, 1.0);
    std::vector<uint8_t> cov;
    int gw = 0, gh = 0, gx = 0, gy = 0;
    int clip_x0 = static_cast<int>(std::floor(x)), clip_y0 = static_cast<int>(std::floor(y));
    int clip_x1 = static_cast<int>(std::ceil(x + rw)), clip_y1 = static_cast<int>(std::ceil(y + rh));
    if (t_clip_on) {
        clip_x0 = std::max<int>(clip_x0, static_cast<int>(std::floor(t_clip[0])));
        clip_y0 = std::max<int>(clip_y0, static_cast<int>(std::floor(t_clip[1])));
        clip_x1 = std::min<int>(clip_x1, static_cast<int>(std::ceil(t_clip[2])));
        clip_y1 = std::min<int>(clip_y1, static_cast<int>(std::ceil(t_clip[3])));
    }
    for (char16_t c : u) {
        if (c != ' ' && c != '\n' && ttf::rasterize(*f, c, size, cov, gw, gh, gx, gy)) {
            const int ox = static_cast<int>(std::floor(pen)) + gx;
            const int oy = static_cast<int>(std::floor(baseline)) + gy;
            for (int yy = 0; yy < gh; ++yy) {
                const int py = oy + yy;
                if (py < 0 || py >= h || py < clip_y0 || py >= clip_y1) continue;
                uint8_t* row = px.data() + static_cast<size_t>(py) * w * 4;
                const uint8_t* crow = cov.data() + static_cast<size_t>(yy) * gw;
                for (int xx = 0; xx < gw; ++xx) {
                    const int pxx = ox + xx;
                    if (pxx < 0 || pxx >= w || pxx < clip_x0 || pxx >= clip_x1) continue;
                    const int a = static_cast<int>(std::lround(crow[xx] * alpha));
                    if (a <= 0) continue;
                    uint8_t* p = row + static_cast<size_t>(pxx) * 4;
                    p[0] = static_cast<uint8_t>((p[0] * (255 - a) + cr * a) / 255);
                    p[1] = static_cast<uint8_t>((p[1] * (255 - a) + cg * a) / 255);
                    p[2] = static_cast<uint8_t>((p[2] * (255 - a) + cb * a) / 255);
                    p[3] = 255;
                }
            }
        }
        pen += ttf::advance(*f, c, size);
    }
}

// UIColor and CGColor both carry components; a layer's fillColor/strokeColor is usually the latter.
bool any_color(id c, double rgba[4]) {
    if (!c) return false;
    if (color_components(c, rgba)) return true;
    // A CGColor (what `UIColor -CGColor`, layer.colors and CGContextSetFillColorWithColor hand out). Ask app_cg for its
    // components directly: resolving `_CGColorGetComponents` by name from a paint loop re-enters the app's prepare().
    return app::cg_color_components(c, rgba);
}

// A control's text: a UIButton's title or a UITextField's placeholder, in the font and colour the app set.
void ui_draw_text_prop(std::vector<uint8_t>& px, int w, int h, id v, const ViewExt* e, double x, double y, double rw,
                       double rh, double scale, const char* key, bool placeholder) {
    id t = prop(v, key);
    std::string text = t ? utf8(t) : std::string();
    if (text.empty()) return;
    double rgba[4];
    id tc = placeholder ? nullptr : prop(v, "titleColor");
    if (!tc) tc = prop(v, "textColor");
    if (!any_color(tc, rgba)) {
        rgba[0] = rgba[1] = rgba[2] = placeholder ? 0.6 : 0;
        rgba[3] = 1;
    }
    if (placeholder) rgba[3] *= 0.6;
    rgba[3] *= e->alpha;
    double size = font_size(prop(v, "font"));
    if (id tl = prop(v, "#titleLabel"))
        if (double s2 = font_size(prop(tl, "font"))) size = s2;
    if (size < 1) size = 17;
    long align = e->text_align;
    if (key && std::strcmp(key, "title") == 0) align = 1;   // UIButton centres its title
    ui_text_run(px, w, h, text, x, y, rw, rh, size * scale, rgba, align);
}

// An image in its view: contentMode decides the rect (and the source crop for aspect fill), exactly as UIImageView does.
void ui_draw_image(id img, std::vector<uint8_t>& px, int w, int h, double x, double y, double vw, double vh, long mode,
                   double alpha) {
    const uint8_t* src = nullptr;
    int sw = 0, sh = 0;
    if (!app::uiimage_bitmap(img, &src, &sw, &sh) || sw <= 0 || sh <= 0) return;
    if (vw <= 0 || vh <= 0) return;
    const double ia = double(sw) / sh, ba = vw / std::max(vh, 1.0);
    double u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    double dx = x, dy = y, dw = vw, dh = vh;
    if (mode == 1) {           // scaleAspectFit
        if (ia > ba) { dh = vw / ia; dy = y + (vh - dh) / 2; } else { dw = vh * ia; dx = x + (vw - dw) / 2; }
    } else if (mode == 2) {    // scaleAspectFill: crop the source instead of overflowing the view
        if (ia > ba) { const double keep = ba / ia; u0 = (1 - keep) / 2; u1 = 1 - u0; }
        else { const double keep = ia / ba; v0 = (1 - keep) / 2; v1 = 1 - v0; }
    } else if (mode == 4) {    // center: the image's own point size, centred
        dw = sw;
        dh = sh;
        dx = x + (vw - dw) / 2;
        dy = y + (vh - dh) / 2;
    } else if (mode == 5) { dy = y; dh = sh; dw = sw; dx = x + (vw - dw) / 2; }
    else if (mode == 6) { dh = sh; dw = sw; dx = x + (vw - dw) / 2; dy = y + vh - dh; }
    else if (mode == 7) { dw = sw; dh = sh; dx = x; dy = y + (vh - dh) / 2; }
    else if (mode == 8) { dw = sw; dh = sh; dx = x + vw - dw; dy = y + (vh - dh) / 2; }
    ui_blit_crop(px, w, h, dx, dy, dw, dh, src, sw, sh, u0, v0, u1, v1);
}

// A linear gradient over a rect, from the layer's startPoint to endPoint in unit coordinates.
void ui_gradient_bar(std::vector<uint8_t>& px, int w, int h, double x, double y, double rw, double rh, id colors,
                     CGPoint s, CGPoint e2, double alpha) {
    const auto& cs = arr_items(colors);
    if (cs.size() < 2 || rw <= 0 || rh <= 0) return;
    int x0 = std::max(0, static_cast<int>(std::floor(x))), y0 = std::max(0, static_cast<int>(std::floor(y)));
    int x1 = std::min(w, static_cast<int>(std::ceil(x + rw))), y1 = std::min(h, static_cast<int>(std::ceil(y + rh)));
    clip_bounds(x0, y0, x1, y1);
    const double vx = e2.x - s.x, vy = e2.y - s.y;
    const double len2 = vx * vx + vy * vy;
    if (len2 < 1e-9) return;
    std::vector<std::array<double, 4>> stops(cs.size());
    for (size_t i = 0; i < cs.size(); ++i) {
        double c[4] = {0, 0, 0, 1};
        any_color(cs[i], c);
        for (int k = 0; k < 4; ++k) stops[i][k] = c[k];
    }
    for (int yy = y0; yy < y1; ++yy) {
        uint8_t* row = px.data() + static_cast<size_t>(yy) * w * 4;
        for (int xx = x0; xx < x1; ++xx) {
            const double u = (xx + 0.5 - x) / rw, v = (yy + 0.5 - y) / rh;
            double t = ((u - s.x) * vx + (v - s.y) * vy) / len2;
            t = std::clamp(t, 0.0, 1.0);
            const double pos = t * (stops.size() - 1);
            const size_t i0 = std::min(stops.size() - 2, static_cast<size_t>(pos));
            const double f = pos - i0;
            double a = (stops[i0][3] + (stops[i0 + 1][3] - stops[i0][3]) * f) * alpha;
            if (a <= 0.002) continue;
            a *= 255;
            double c[3];
            for (int k = 0; k < 3; ++k) c[k] = (stops[i0][k] + (stops[i0 + 1][k] - stops[i0][k]) * f) * a;
            uint8_t* p = row + static_cast<size_t>(xx) * 4;
            for (int k = 0; k < 3; ++k) p[k] = static_cast<uint8_t>(std::min(255.0, c[k] + p[k] * (255 - a) / 255));
            p[3] = 255;
        }
    }
}

// Whatever the view's own CALayer draws behind and around it: background, contents, border, and the shape/gradient
// subclasses apps use as decoration.
void ui_paint_layer(id lay, std::vector<uint8_t>& px, int w, int h, double x, double y, double vw, double vh, double scale,
                    double alpha) {
    LayerExt* l = ext_as<LayerExt>(lay);
    if (!l || l->hidden || l->opacity <= 0.004) return;
    const bool lt = getenv("LOADER_UI_TRACE") != nullptr;
    const double a = alpha * l->opacity;
    const double r = l->corner * scale;
    if (lt) log("layer %s corner=%.1f border=%.1f bg=%p colors=%p path=%p contents=%p", class_name(class_of(lay)), r, l->border,
                static_cast<void*>(l->background), static_cast<void*>(l->colors), static_cast<void*>(l->shape_path),
                static_cast<void*>(l->contents));
    if (l->background) {
        ColorExt cc;
        double c[4];
        if (any_color(l->background, c)) {
            cc.r = c[0]; cc.g = c[1]; cc.b = c[2]; cc.a = c[3] * a;
            ui_fill_round(px, w, h, x, y, vw, vh, r, cc);
        }
    }
    if (l->colors && arr_items(l->colors).size() >= 2)
        ui_gradient_bar(px, w, h, x, y, vw, vh, l->colors, l->grad_start, l->grad_end, a);
    if (lt) log("layer: gradient done");
    if (l->contents) {
        const uint8_t* src = nullptr;
        int sw = 0, sh = 0;
        if (app::uiimage_bitmap(l->contents, &src, &sw, &sh)) ui_blit(px, w, h, x, y, vw, vh, src, sw, sh);
    }
    if (lt) log("layer: contents done");
    if (l->shape_path) {   // CAShapeLayer: fill and stroke its CGPath through the rasterizer
        const int pw = std::max(1, static_cast<int>(std::lround(vw))), ph = std::max(1, static_cast<int>(std::lround(vh)));
        id ctx = app::cg_bitmap_context(pw, ph, 1.0);
        double f[4] = {0, 0, 0, 0};
        if (any_color(l->fill_color, f) && f[3] > 0) app::cg_fill_path_obj(ctx, l->shape_path, false, f, a);
        double s2[4] = {0, 0, 0, 0};
        if (any_color(l->stroke_color, s2) && s2[3] > 0) app::cg_stroke_path_obj(ctx, l->shape_path, s2, l->line_w, a);
        const uint8_t* src = nullptr;
        int sw = 0, sh = 0;
        if (app::cg_context_pixels(ctx, &src, &sw, &sh)) ui_blit(px, w, h, x, y, vw, vh, src, sw, sh);
    }
    if (lt) log("layer: shape done");
    if (l->border > 0 && l->border_color) {
        if (lt) log("layer: border %p", static_cast<void*>(l->border_color));
        double c[4];
        if (any_color(l->border_color, c)) {
            ColorExt cc;
            cc.r = c[0]; cc.g = c[1]; cc.b = c[2]; cc.a = c[3] * a;
            const double t = std::max(1.0, l->border * scale);
            ui_fill(px, w, h, x, y, vw, t, cc);
            ui_fill(px, w, h, x, y + vh - t, vw, t, cc);
            ui_fill(px, w, h, x, y + t, t, std::max(0.0, vh - 2 * t), cc);
            ui_fill(px, w, h, x + vw - t, y + t, t, std::max(0.0, vh - 2 * t), cc);
        }
    }
}

// A view that implements its own drawing (drawRect:) gets a bitmap context and its own pixels, rebuilt when its
// bounds or a setNeedsDisplay changes.
static IMP g_base_draw_rect = nullptr;
id ui_view_draw(id v, ViewExt* e, int pw, int ph, double scale) {
    if (pw <= 0 || ph <= 0) return nullptr;
    IMP imp = lookup_noforward(v, sel("drawRect:"));
    // UIView itself has no drawRect: (g_base_draw_rect is null then), so any implementation found is the view's own.
    if (!imp || (g_base_draw_rect && imp == g_base_draw_rect)) return nullptr;
    const uint64_t hsh = (static_cast<uint64_t>(pw) * 1000003ull) ^ (static_cast<uint64_t>(ph) * 31ull) ^
                         (static_cast<uint64_t>(e->dirty) * 7919ull);
    if (e->drawn_ctx && e->drawn_hash == hsh) return e->drawn_ctx;
    const long dirty_before = e->dirty;
    id ctx = app::cg_bitmap_context(pw, ph, scale);
    app::uigraphics_push(ctx);
    send<void>(v, "drawRect:", CGRect{{0, 0}, e->bounds.size});
    app::uigraphics_pop();
    e->dirty = dirty_before;   // a setNeedsDisplay from inside drawRect: must not schedule another repaint forever
    release(e->drawn_ctx);
    e->drawn_ctx = retain(ctx);
    e->drawn_hash = hsh;
    return ctx;
}

void ui_paint(id v, std::vector<uint8_t>& px, int w, int h, double ox, double oy, double scale, int depth) {
    ViewExt* e = vx_find(v);
    if (!e || e->hidden || e->alpha <= 0.004 || depth > 32) return;
    static const bool trace_paint = getenv("LOADER_UI_TRACE") != nullptr;
    CGRect f = view_frame(e);
    const double x = ox + f.origin.x * scale, y = oy + f.origin.y * scale;
    const double vw = f.size.width * scale, vh = f.size.height * scale;
    if (trace_paint) {
        id bgp = e->background;
        ColorExt cc0{};
        const bool bg_is_color = bgp && ext_as<ColorExt>(bgp) != nullptr;
        if (bg_is_color) cc0 = *ext_as<ColorExt>(bgp);
        void* txt = reinterpret_cast<void*>(prop(v, "text"));
        void* fnt = reinterpret_cast<void*>(prop(v, "font"));
        void* tc = reinterpret_cast<void*>(prop(v, "textColor"));
        log("paint %s%s @(%.0f,%.0f %.0fx%.0f) depth=%d bg=%p bgcolor=%d rgba=%.3f,%.3f,%.3f,%.3f alpha=%.3f hidden=%d "
            "opaque=%d text=%p font=%p textColor=%p subviews=%zu",
            std::string(static_cast<size_t>(depth), ' ').c_str(), class_name(class_of(v)), x, y, vw, vh, depth,
            static_cast<void*>(bgp), bg_is_color ? 1 : 0, cc0.r, cc0.g, cc0.b, cc0.a, e->alpha, e->hidden ? 1 : 0,
            e->opaque ? 1 : 0, txt, fnt, tc, e->subviews.size());
    }
    LayerExt* ly = e->layer ? ext_as<LayerExt>(e->layer) : nullptr;
    const double radius = ly ? ly->corner * scale : 0;
    ClipScope clip(e->clips || (ly && ly->masks), x, y, x + vw, y + vh);
    if (e->background) {
        if (ColorExt* c = ext_as<ColorExt>(e->background)) {
            ColorExt cc = *c;
            cc.a *= e->alpha;
            ui_fill_round(px, w, h, x, y, vw, vh, radius, cc);
        }
    }
    if (trace_paint) log("paint %s: bg done", class_name(class_of(v)));
    if (ly) ui_paint_layer(e->layer, px, w, h, x, y, vw, vh, scale, e->alpha);
    if (trace_paint) log("paint %s: layer done", class_name(class_of(v)));
    if (id ctx = ui_view_draw(v, e, static_cast<int>(std::lround(vw)), static_cast<int>(std::lround(vh)), scale)) {
        const uint8_t* src = nullptr;
        int sw = 0, sh = 0;
        if (app::cg_context_pixels(ctx, &src, &sw, &sh)) ui_blit(px, w, h, x, y, vw, vh, src, sw, sh);
    }
    if (id bg = prop(v, "backgroundImage")) ui_draw_image(bg, px, w, h, x, y, vw, vh, 0, e->alpha);
    if (id img = prop(v, "image")) ui_draw_image(img, px, w, h, x, y, vw, vh, e->content_mode, e->alpha);
    if (prop(v, "text") || prop(v, "attributedText")) ui_draw_label(px, w, h, v, e, x, y, vw, vh, scale);
    else if (prop(v, "title")) ui_draw_text_prop(px, w, h, v, e, x, y, vw, vh, scale, "title", false);
    else if (prop(v, "placeholder")) ui_draw_text_prop(px, w, h, v, e, x, y, vw, vh, scale, "placeholder", true);
    for (id s : e->subviews) ui_paint(s, px, w, h, x, y, scale, depth + 1);
}

// Everything the compositor reads, folded into one value: the cache below then repaints exactly when the tree or a
// property the painter uses has changed (a new `text` object is a new pointer), so live values update frame to frame.
uint64_t ui_hash(id v, uint64_t seed) {
    ViewExt* e = vx_find(v);
    if (!e) return seed;
    auto mix = [&seed](uint64_t x) { seed = (seed ^ x) * 1099511628211ull; };
    mix(reinterpret_cast<uint64_t>(class_of(v)));
    CGRect f = view_frame(e);
    for (double d : {f.origin.x, f.origin.y, f.size.width, f.size.height, e->alpha}) {
        uint64_t bits = 0;
        std::memcpy(&bits, &d, sizeof bits);
        mix(bits);
    }
    mix((e->hidden ? 1u : 0u) | static_cast<uint64_t>(e->text_align) << 8);
    mix(static_cast<uint64_t>(e->content_mode) << 16);
    mix(static_cast<uint64_t>(e->dirty));
    mix(e->clips ? 1u : 0u);
    mix(reinterpret_cast<uint64_t>(e->background));
    if (LayerExt* l = e->layer ? ext_as<LayerExt>(e->layer) : nullptr) {
        for (double d : {l->corner, l->border, l->line_w, l->grad_start.x, l->grad_start.y, l->grad_end.x, l->grad_end.y}) {
            uint64_t bits = 0;
            std::memcpy(&bits, &d, sizeof bits);
            mix(bits);
        }
        mix(reinterpret_cast<uint64_t>(l->contents));
        mix(reinterpret_cast<uint64_t>(l->background));
        mix(reinterpret_cast<uint64_t>(l->border_color));
        mix(reinterpret_cast<uint64_t>(l->shape_path));
        mix(reinterpret_cast<uint64_t>(l->fill_color));
        mix(reinterpret_cast<uint64_t>(l->stroke_color));
        mix(reinterpret_cast<uint64_t>(l->colors));
        mix(l->masks ? 1u : 0u);
    }
    for (const auto& kv : e->props) {
        for (char ch : kv.first) mix(static_cast<unsigned char>(ch));
        mix(reinterpret_cast<uint64_t>(kv.second));
        if (kv.first == "text") mix(utf8(kv.second).size());
    }
    for (id s : e->subviews) seed = ui_hash(s, seed);
    return seed;
}

void ui_log_tree(id v, int depth) {
    ViewExt* e = vx_find(v);
    if (!e || depth > 24) return;
    CGRect f = view_frame(e);
    std::string pad(static_cast<size_t>(depth) * 2, ' ');
    char bg[64] = "nil";
    if (ColorExt* c = e->background ? ext_as<ColorExt>(e->background) : nullptr)
        std::snprintf(bg, sizeof bg, "%.2f,%.2f,%.2f,%.2f", c->r, c->g, c->b, c->a);
    log("tree %s%s %p frame=(%.0f,%.0f %.0fx%.0f) bg=%s hidden=%d alpha=%.2f subviews=%zu", pad.c_str(),
        class_name(class_of(v)), static_cast<void*>(v), f.origin.x, f.origin.y, f.size.width, f.size.height, bg,
        e->hidden ? 1 : 0, e->alpha, e->subviews.size());
    for (id s : e->subviews) ui_log_tree(s, depth + 1);
}

}  // namespace

// UIKit lays a tree out by sending `layoutSubviews` to each view in turn; a view that overrides it (this app's launch
// and keypad views do) sizes its subviews there from its own bounds. Without this pass every programmatically created
// view stays at its zero frame, which is exactly what the first composed frame showed: a black 320x568 view with a 0x0
// launch view and a 0x0 image view inside it.
void ui_text_run(std::vector<uint8_t>& px, int w, int h, const std::string& text, double x, double y, double rw,
                 double rh, double size, const double rgba[4], long align);   // defined with the compositor

// UILabel by way of ui_text_run: the text, colour, font size and alignment come from the view's properties.
namespace {
void ui_draw_label(std::vector<uint8_t>& px, int w, int h, id v, const ViewExt* e, double x, double y, double rw,
                   double rh, double scale) {
    std::string text = prop(v, "text") ? utf8(prop(v, "text")) : std::string();
    if (text.empty()) {
        id at = prop(v, "attributedText");
        if (at) text = utf8(send(at, "string"));
    }
    if (std::getenv("LOADER_UI_TRACE"))
        log("label %s text=%s(N%zu) font=%p color=%p", class_name(class_of(v)), text.c_str(), text.size(),
            prop(v, "font"), prop(v, "textColor"));
    if (text.empty()) return;
    double rgba[4] = {0, 0, 0, 1};
    if (id tc = prop(v, "textColor")) color_components(tc, rgba);
    rgba[3] *= e->alpha;
    ui_text_run(px, w, h, text, x, y, rw, rh, font_size(prop(v, "font")) * scale, rgba, e->text_align);
}

// LOADER_UI_OVERLAY: draw each visible view's frame as a one-pixel outline and its class name in the corner. A composed
// frame then shows the whole tree, which is how a layout problem is spotted without a debugger.
void ui_overlay(id v, std::vector<uint8_t>& px, int w, int h, double ox, double oy, double scale, int depth) {
    ViewExt* e = vx_find(v);
    if (!e || e->hidden || depth > 32) return;
    CGRect f = view_frame(e);
    const double x = ox + f.origin.x * scale, y = oy + f.origin.y * scale;
    const double vw = f.size.width * scale, vh = f.size.height * scale;
    ColorExt c;
    c.r = depth % 3 == 0 ? 1 : 0;
    c.g = depth % 3 == 1 ? 1 : 0;
    c.b = depth % 3 == 2 ? 1 : 0;
    c.a = 0.85;
    ui_fill(px, w, h, x, y, vw, 1, c);
    ui_fill(px, w, h, x, y + vh - 1, vw, 1, c);
    ui_fill(px, w, h, x, y, 1, vh, c);
    ui_fill(px, w, h, x + vw - 1, y, 1, vh, c);
    // A dark plate behind the name, so the label reads on any background (the launch art is white).
    ColorExt dark;
    dark.r = dark.g = dark.b = 0;
    dark.a = 0.65;
    const double white[4] = {1, 1, 1, 1};
    char label[96];
    std::snprintf(label, sizeof label, "%s %.0fx%.0f", class_name(class_of(v)), f.size.width, f.size.height);
    // Stagger the label by depth: sibling views share an origin here, and overlapping labels are unreadable.
    const double label_y = std::min(y + depth * 44.0, static_cast<double>(h) - 48.0);
    ui_fill(px, w, h, x, label_y, std::min(vw, 300.0 * scale), 42.0, dark);
    ui_text_run(px, w, h, label, x + 2, label_y, std::max(vw - 4, 10.0), 40.0, 10.0 * scale, white, 0);
    for (id s : e->subviews) ui_overlay(s, px, w, h, x, y, scale, depth + 1);
}
}  // namespace

static static void al_solve(id v, const CGRect& sb, int depth);   // Auto Layout solver, defined with the constraint classes

void ui_layout(id v, int depth) {
    ViewExt* e = vx_find(v);
    if (!e || depth > 32) return;
    send<void>(v, "layoutSubviews");
    for (id s : e->subviews) ui_layout(s, depth + 1);
}

static const char* g_ui_dump_path = nullptr;   // set by a caller that has the path (setenv is unsafe here: environ is swapped)

// LOADER_UI_SELFTEST capture gate. The frame hook calls ui_present() at the start of every run-loop pass, and that call
// preempts the app's own view construction: while it is enabled from the first pass, the guest never reaches its layout
// (runs 134-140 logged `super setFrame: ... 320x568` zero times, against once in run 130 where no present ran early).
// The gate stays closed until the selftest asks for the late capture, so the guest runs undisturbed first.
static bool g_capture_gate = true;
void ui_set_capture_gate(bool on) { g_capture_gate = on; }

// The late capture is the only moment a selftest run may talk to the guest: the app sizes its own keypad from its own
// -viewDidLayoutSubviews, so the UIKit lifecycle below has to be sent once the guest has finished building its views.
// Until then every present composes host-side mirrors only (compose_only), which is what keeps the app's construction
// from being preempted by an early present.
static bool g_full_lifecycle = false;
void ui_set_full_lifecycle(bool on) { g_full_lifecycle = on; }

void ui_present() {
    if (!g_capture_gate) return;
    const bool trace0 = getenv("LOADER_UI_TRACE") != nullptr;
    if (trace0) log("present: enter with %zu windows", g_windows.size());
    // LOADER_UI_SELFTEST: compose from the tree the guest has already built, under a budget. The appearance sequence
    // below sends the guest's UIKit callbacks, and on this path they do not finish (runs 131-133 spent the full 40 s
    // inside allocWithZone:/init/addTextContainer: traffic and never reached the compositor). Skipping those callbacks
    // changes no pixel source: composition still walks the guest's own UIWindow/view/CALayer tree.
    const bool compose_only = std::getenv("LOADER_UI_SELFTEST") != nullptr && !g_full_lifecycle;
    // In compose-only mode nothing here sends a message to guest code: a guest call made from this point re-enters the
    // interpreter while the guest's own frame is mid-execution, and the guest then never reaches its own layout (run
    // 135 logged `super setFrame: ... 320x568` zero times, run 130 logged it once). Painting below reads only the
    // host-side mirrors of the guest's window/view/layer state.
    if (!compose_only) for (id w : g_windows) table_sweep(w, 0);
    // The UIKit appearance sequence. This app's DisplayViewController/KeypadViewController build and attach their
    // subviews from the controller callbacks, so a host that only sends -layoutSubviews to views leaves every child
    // controller's view empty (the first composed frame was a black 320x568 rectangle for exactly that reason).
    auto for_each_controller = [](id root, const std::function<void(id)>& fn) {
        if (!root) return;
        fn(root);
        id kids = send(root, "childViewControllers");
        const size_t n = kids ? static_cast<size_t>(send<unsigned long>(kids, "count")) : 0;
        for (size_t i = 0; i < n; ++i) fn(send(kids, "objectAtIndex:", i));
    };
    // The first present happens before the window exists, so the "already appeared" flags may only be set once a
    // controller was actually visited - otherwise the appearance sequence is spent on an empty window list.
    static bool appeared = false;
    if (!appeared && !compose_only) {
        bool any = false;
        for (id w : g_windows) {
            WindowExt* we = wx(w);
            if (!we || !we->root) continue;
            any = true;
            for_each_controller(we->root, [](id vc) {
                if (getenv("LOADER_UI_LIFECYCLE")) log("lifecycle: viewWillAppear %s", class_name(class_of(vc)));
                // Each callback gets its own recovery point: one fault in a controller's appearance code used to longjmp
                // out of the frame hook and discard the whole pass, which left the keypad half-built for the rest of the
                // session. Now the faulting controller is named and the remaining ones still receive their callbacks.
                if (!guarded_call("viewWillAppear", [&] { send<void>(vc, "viewWillAppear:", false); }))
                    log("lifecycle: viewWillAppear faulted on %s; continuing with the rest", class_name(class_of(vc)));
                if (!guarded_call("viewWillLayoutSubviews", [&] { send<void>(vc, "viewWillLayoutSubviews"); }))
                    log("lifecycle: viewWillLayoutSubviews faulted on %s; continuing with the rest", class_name(class_of(vc)));
            });
        }
        appeared = any;
    }
    // ui_layout is kept even in compose-only mode: it is what sends -layoutSubviews down the guest's own tree, which is
    // where CalculatorKeypadView sizes itself (run 130: `super setFrame: on 0x5001d1f8 -> frame 0,0 320x568`). The
    // appearance callbacks above stay skipped - those are what never returned.
    (void)compose_only;
    for (id w : g_windows) {   // constraints place the views, then each view lays out its own subviews
        ViewExt* we = vx_find(w);
        if (we) al_solve(w, view_frame(we), 0);
        if (!guarded_call("ui layout", [&] { ui_layout(w, 0); }))
            log("present: -layoutSubviews faulted; this pass keeps the tree it already has");
    }
    static bool did_layout = false;
    if (!did_layout && !compose_only) {
        bool any = false;
        for (id w : g_windows) {
            WindowExt* we = wx(w);
            if (!we || !we->root) continue;
            any = true;
            for_each_controller(we->root, [](id vc) {
                if (getenv("LOADER_UI_LIFECYCLE")) log("lifecycle: viewDidLayoutSubviews/viewDidAppear %s", class_name(class_of(vc)));
                if (!guarded_call("viewDidLayoutSubviews", [&] { send<void>(vc, "viewDidLayoutSubviews"); }))
                    log("lifecycle: viewDidLayoutSubviews faulted on %s; continuing with the rest", class_name(class_of(vc)));
                if (!guarded_call("viewDidAppear", [&] { send<void>(vc, "viewDidAppear:", false); }))
                    log("lifecycle: viewDidAppear faulted on %s; continuing with the rest", class_name(class_of(vc)));
                if (getenv("LOADER_UI_TREE")) {
                    id v = send(vc, "view");
                    log("lifecycle: %s.view=%p subviews in window tree=%d", class_name(class_of(vc)),
                        static_cast<void*>(v), v && vx(v) ? static_cast<int>(vx(v)->subviews.size()) : -1);
                    if (v) ui_log_tree(v, 2);
                }
            });
            if (we) al_solve(w, view_frame(we), 0);
            if (!guarded_call("ui layout (after did-appear)", [&] { ui_layout(w, 0); }))
                log("present: second -layoutSubviews pass faulted; keeping the tree as it stands");
        }
        did_layout = any;
    }
    if (getenv("LOADER_UI_TREE")) for (id w : g_windows) ui_log_tree(w, 0);
    ANativeWindow* win = host_window ? host_window() : nullptr;
    if (trace0) log("present: laid out, surface %p", static_cast<void*>(win));
    const char* dump = g_ui_dump_path ? g_ui_dump_path : getenv("LOADER_UI_DUMP");
    // The screen shows every visible window in order, not only the key one: an SDK can put a small key window over
    // the app's own (an ad network does), and the app's UI still has to be composed underneath it.
    std::vector<id> wins;
    for (id w : g_windows) {
        ViewExt* e = vx(w);
        if (e && !e->hidden && e->alpha >= 0.01) wins.push_back(w);
    }
    const bool trace = getenv("LOADER_UI_TRACE") != nullptr;
    if (trace) log("present: %zu windows visible, host surface %s, dump %s", wins.size(), win ? "yes" : "no", dump ? dump : "(none)");
    if (wins.empty() || (!win && !dump)) return;
    const Screen& s = screen();
    static uint64_t composed_hash = 0;
    static size_t composed_count = 0;
    static int tw = 0, th = 0;
    static unsigned tex = 0;
    static std::vector<uint8_t> px;
    // Repaint when anything the painter reads has changed: a new window, a new layout, a new `text`, a new colour.
    uint64_t tree_hash = 0;
    for (id w : wins) tree_hash = ui_hash(w, tree_hash ^ reinterpret_cast<uint64_t>(w));
    if (trace) log("present: hash %llx (was %llx), %zu windows, buffer %dx%d",
                   static_cast<unsigned long long>(tree_hash), static_cast<unsigned long long>(composed_hash), wins.size(), tw, th);
    if (composed_hash != tree_hash || composed_count != wins.size() || tw != s.px_w || th != s.px_h) {
        if (tw != s.px_w || th != s.px_h) { tw = s.px_w; th = s.px_h; px.assign(static_cast<size_t>(tw) * th * 4, 0); }
        for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;   // opaque black background
        // WindowExt::root is the root view controller; the view tree hangs off the window itself.
        for (id w : wins) {
            if (trace) log("present: painting %s", class_name(class_of(w)));
            ui_paint(w, px, tw, th, s.content_x, s.content_y, s.content_w / s.w_pt, 0);
        }
        if (getenv("LOADER_UI_OVERLAY"))
            for (id w : wins) ui_overlay(w, px, tw, th, s.content_x, s.content_y, s.content_w / s.w_pt, 0);
        // A pixel counts as painted when the compositor gave it coverage, which includes an opaque black fill (a
        // window's or a black view's background). Counting only non-black channels reported a correctly filled black
        // screen as "painted 0 px".
        size_t lit = 0;
        for (size_t i = 0; i < px.size(); i += 4) if (px[i] || px[i + 1] || px[i + 2] || px[i + 3]) ++lit;
        log("ui compositor: painted %zu px of %d x %d over %zu windows, content %.0fx%.0f at %.0f,%.0f", lit, tw, th,
            wins.size(), s.content_w, s.content_h, s.content_x, s.content_y);
        WindowExt* top = wx(wins.back());
        id root_view = top && top->root ? send(top->root, "view") : nullptr;
        log("ui compositor: top %s root %s view %s", class_name(class_of(wins.back())),
            top && top->root ? class_name(class_of(top->root)) : "nil",
            root_view ? class_name(class_of(root_view)) : "nil");
        composed_hash = tree_hash;
        composed_count = wins.size();
        if (win) {
            if (!gles::ensure_context()) return;
            if (!tex) {
                glGenTextures(1, &tex);
                glBindTexture(GL_TEXTURE_2D, tex);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        }
    }
    if (dump) {
        // A PPM of the composed frame, so a device run can be looked at without a screenshot pipeline. Written for the
        // first few distinct frames of a run and then left alone, which is enough to see the first screen.
        static int written = 0;
        const int want = getenv("LOADER_UI_DUMP_FRAMES") ? std::atoi(getenv("LOADER_UI_DUMP_FRAMES")) : 1;
        // LOADER_UI_DUMP_FRAMES=0 keeps the file at the newest lit frame instead of stopping after the first one, which
        // is what a run that has to be inspected after a tap needs.
        const bool newest = want <= 0;
        // Frames compose before the app has laid anything out, so the first ones are all black. Only a frame with pixels
        // counts: otherwise the budget is spent on the pre-content frames and the dump is useless.
        size_t dump_lit = 0;
        for (size_t i = 0; i < px.size(); i += 4) if (px[i] || px[i + 1] || px[i + 2]) ++dump_lit;
        if (dump_lit > 0 && (newest || written < std::max(1, want))) {
            // Rewriting the newest frame is a write the run's own timeout can interrupt halfway, which leaves a
            // truncated PPM; write beside it and rename, so the file on disk is always a whole frame.
            std::string dump_path(dump);
            if (newest) dump_path += ".tmp";
            if (FILE* f = fopen(dump_path.c_str(), "wb")) {
                fprintf(f, "P6\n%d %d\n255\n", tw, th);
                for (int i = 0; i < tw * th; ++i) fwrite(px.data() + static_cast<size_t>(i) * 4, 1, 3, f);
                fclose(f);
                if (newest) rename(dump_path.c_str(), dump);
                if (!newest || written == 0 || written % 30 == 0)
                    log("ui dump: wrote %s (%dx%d, frame %d)", dump, tw, th, written + 1);
                ++written;
                if (compose_only) {
                    // The selftest exists to produce this frame; once it is on disk the run is done, so it must not sit
                    // in the guest's run loop until the external timeout kills it.
                    log("ui selftest: capture complete, exiting");
                    std::fflush(nullptr);
                    std::_Exit(0);
                }
            } else {
                log("ui dump: cannot open %s", dump);
                ++written;
            }
        }
    }
    if (!win) return;
    gles::present_texture(tex, tw, th);
}
struct FontExt : Ext { std::string name = "Helvetica"; double size = 12; bool bold = false; };
static id font(const std::string& name, double size, bool bold) {
    id f = alloc(C_UIFont);
    auto* e = ext_get<FontExt>(f);
    e->name = name; e->size = size; e->bold = bold;
    return autorelease(f);
}
double font_size(id f) { FontExt* e = ext_as<FontExt>(f); return e ? e->size : 12; }

CGSize text_size(id s, id f, double max_w) {
    double fs = font_size(f);
    double line_h = std::ceil(fs * 1.2);
    double w = std::ceil(u16(s).size() * fs * 0.55);
    if (max_w > 0 && w > max_w) {
        double lines = std::ceil(w / max_w);
        return {max_w, lines * line_h};
    }
    return {w, line_h};
}

// ---------------------------------------------------------------------------------------------------------------
// CADisplayLink
// ---------------------------------------------------------------------------------------------------------------
static Class C_CADisplayLink;
struct LinkExt : Ext {
    id target = nullptr;
    SEL sel = nullptr;
    long interval = 1;
    long preferred_fps = 0;
    bool paused = false, scheduled = false, valid = true;
    uint64_t tid = 0;
    double timestamp = 0, last = 0;
    ~LinkExt() override { release(target); }
};
static double link_period(LinkExt* e) {
    if (e->preferred_fps > 0) return 1.0 / static_cast<double>(e->preferred_fps);
    return std::max<long>(1, e->interval) / 60.0;
}
static std::atomic<bool> g_suspended{false};   // app in the background: display links stop, like iOS suspension
// System UI the host shows over the app (the document picker). Presenting it on iOS leaves the app active, so the
// Android pause it causes is not reported to the app as resigning / entering the background.
static std::atomic<int> g_host_modal{0};
static void link_fire(id link) {
    auto* e = ext_get<LinkExt>(link);
    if (!e->valid || e->paused || g_suspended) return;
    double t = now_s();
    e->last = e->timestamp ? e->timestamp : t;
    e->timestamp = t;
    send<void>(e->target, e->sel, link);
}
static void link_schedule(id link) {
    auto* e = ext_get<LinkExt>(link);
    if (e->scheduled || !e->valid) return;
    e->scheduled = true;
    retain(link);
    e->tid = timer_add(link_period(e), link_period(e), [link] { link_fire(link); });
}
static void link_unschedule(id link) {
    auto* e = ext_get<LinkExt>(link);
    if (!e->scheduled) return;
    e->scheduled = false;
    timer_remove(e->tid);
    release(link);
}

// ---------------------------------------------------------------------------------------------------------------
// alerts: answered automatically with the cancel button
// ---------------------------------------------------------------------------------------------------------------
struct AlertExt : ViewExt { id title = nullptr, message = nullptr, delegate = nullptr; std::vector<id> buttons; long cancel = -1; ~AlertExt() override { release(title); release(message); for (id b : buttons) release(b); } };
static AlertExt* ax(id a) {
    Ext*& e = ext_slot(a);
    if (auto* x = dynamic_cast<AlertExt*>(ext_checked(a))) return x;
    delete e;
    auto* x = new AlertExt();
    e = x;
    return x;
}
extern "C" id app_impl_alert_init(id self, SEL, id title, id message, id delegate, id cancel, id other, const uint64_t* va) {
    auto* e = ax(self);
    e->title = retain(title);
    e->message = retain(message);
    e->delegate = delegate;
    if (cancel) { e->cancel = static_cast<long>(e->buttons.size()); e->buttons.push_back(retain(cancel)); }
    if (other) {
        e->buttons.push_back(retain(other));
        for (size_t i = 0; va && va[i]; ++i) e->buttons.push_back(retain(reinterpret_cast<id>(va[i])));
    }
    return self;
}
APP_VARIADIC(app_th_alert_init, app_impl_alert_init, 7)
extern "C" id app_impl_sheet_init(id self, SEL, id title, id delegate, id cancel, id destructive, id other, const uint64_t* va) {
    auto* e = ax(self);
    e->title = retain(title);
    e->delegate = delegate;
    if (destructive) e->buttons.push_back(retain(destructive));
    if (other) {
        e->buttons.push_back(retain(other));
        for (size_t i = 0; va && va[i]; ++i) e->buttons.push_back(retain(reinterpret_cast<id>(va[i])));
    }
    if (cancel) { e->cancel = static_cast<long>(e->buttons.size()); e->buttons.push_back(retain(cancel)); }
    return self;
}
APP_VARIADIC(app_th_sheet_init, app_impl_sheet_init, 7)

static void alert_show(id self, bool sheet) {
    auto* e = ax(self);
    std::string buttons;
    for (id b : e->buttons) buttons += "[" + utf8(b) + "] ";
    log("%s: \"%s\" %s %s", sheet ? "UIActionSheet" : "UIAlertView", utf8(e->title).c_str(), utf8(e->message).c_str(), buttons.c_str());
    if (getenv("LOADER_APP_ALERTS") && std::strcmp(getenv("LOADER_APP_ALERTS"), "keep") == 0) return;
    long idx = e->cancel >= 0 ? e->cancel : (e->buttons.empty() ? -1 : 0);
    retain(self);
    post_main([self, idx, sheet] {
        auto* x = ax(self);
        id d = x->delegate;
        const char* clicked = sheet ? "actionSheet:clickedButtonAtIndex:" : "alertView:clickedButtonAtIndex:";
        const char* will = sheet ? "actionSheet:willDismissWithButtonIndex:" : "alertView:willDismissWithButtonIndex:";
        const char* did = sheet ? "actionSheet:didDismissWithButtonIndex:" : "alertView:didDismissWithButtonIndex:";
        if (responds(d, sel(clicked))) send<void>(d, clicked, self, idx);
        if (responds(d, sel(will))) send<void>(d, will, self, idx);
        if (responds(d, sel(did))) send<void>(d, did, self, idx);
        release(self);
    }, 0.25);
}

// ---------------------------------------------------------------------------------------------------------------
// gesture recognizers (taps)
// ---------------------------------------------------------------------------------------------------------------
struct GRExt : Ext {
    struct T { id target; SEL action; };
    std::vector<T> targets;
    id view = nullptr;   // weak
    id delegate = nullptr;
    long taps = 1, touches = 1, state = 0;
    bool enabled = true, cancels = true;
    // continuous recognizers (pan / long press): armed at touch-down, driven by moves, ended at touch-up
    bool pending = false;          // armed by a touch-down, waiting to transition to Began
    bool fired = false;            // the Began action has been sent (Changed/Ended may follow)
    CGPoint start{}, loc{};        // touch-down and current point, in guest screen points
    double min_press = 0.5;        // UILongPressGestureRecognizer minimumPressDuration
    long direction = 0;            // UISwipeGestureRecognizerDirection mask (0 = any)
    uint64_t press_timer = 0;
};
static void gr_fire(GRExt* ge, id g) { for (auto& t : ge->targets) send<void>(t.target, t.action, g); }
static void gr_reset(GRExt* ge) {
    if (ge->press_timer) { timer_remove(ge->press_timer); ge->press_timer = 0; }
    ge->pending = false;
    ge->fired = false;
    ge->state = 0;
}
static void recognizers_on_begin(id touch) {
    auto* te = ext_get<TouchExt>(touch);
    if (!te) return;
    for (id v = te->view; v; v = vx(v) ? vx(v)->superview : nullptr) {
        ViewExt* e = vx(v);
        if (!e) break;
        for (id g : std::vector<id>(e->recognizers)) {
            auto* ge = ext_get<GRExt>(g);
            if (!ge || !ge->enabled) continue;
            gr_reset(ge);
            ge->start = ge->loc = te->loc;
            ge->pending = true;
            if (is_kind(g, C_ULongGR) && ge->min_press > 0) {
                // fire the long press when the finger stays down long enough; a fresh timer per touch-down
                if (ge->press_timer) timer_remove(ge->press_timer);
                ge->press_timer = timer_add(ge->min_press, 0, [g] {
                    auto* ge = ext_get<GRExt>(g);
                    if (!ge || !ge->pending) return;
                    ge->press_timer = 0;
                    ge->pending = false;
                    ge->fired = true;
                    ge->state = 1;   // Began: the handler reads state, Changed/Ended follow on move/up
                    gr_fire(ge, g);
                });
            }
        }
    }
}
static void recognizers_on_move(id touch) {
    auto* te = ext_get<TouchExt>(touch);
    if (!te) return;
    for (id v = te->view; v; v = vx(v) ? vx(v)->superview : nullptr) {
        ViewExt* e = vx(v);
        if (!e) break;
        for (id g : std::vector<id>(e->recognizers)) {
            auto* ge = ext_get<GRExt>(g);
            if (!ge || !ge->enabled) continue;
            ge->loc = te->loc;
            if (!ge->pending && ge->state == 0) continue;
            if (is_kind(g, C_UIPanGR)) {
                double dx = te->loc.x - ge->start.x, dy = te->loc.y - ge->start.y;
                if (!ge->fired && std::hypot(dx, dy) > 10.0) {   // UIKit's slop before a pan becomes Began
                    ge->fired = true;
                    ge->pending = false;
                    ge->state = 1;
                    gr_fire(ge, g);
                } else if (ge->fired) {
                    ge->state = 2;   // Changed: fired once per move, which is how continuous handlers redraw
                    gr_fire(ge, g);
                }
            } else if (is_kind(g, C_ULongGR) && ge->press_timer) {
                if (std::hypot(te->loc.x - ge->start.x, te->loc.y - ge->start.y) > 10.0) {
                    ge->press_timer = 0;
                    gr_reset(ge);
                    ge->state = 5;   // Failed
                }
            }
        }
    }
}
static void recognizers_on_cancel(id touch) {
    auto* te = ext_get<TouchExt>(touch);
    if (!te) return;
    for (id v = te->view; v; v = vx(v) ? vx(v)->superview : nullptr) {
        ViewExt* e = vx(v);
        if (!e) break;
        for (id g : std::vector<id>(e->recognizers)) {
            auto* ge = ext_get<GRExt>(g);
            if (ge && (ge->pending || ge->state)) gr_reset(ge);
        }
    }
}
static void recognizers_on_end(id touch) {
    auto* te = ext_get<TouchExt>(touch);
    double dt = te ? now_s() - te->began : 0;
    for (id v = te ? te->view : nullptr; v; v = vx(v) ? vx(v)->superview : nullptr) {
        ViewExt* e = vx(v);
        if (!e) break;
        for (id g : std::vector<id>(e->recognizers)) {
            auto* ge = ext_get<GRExt>(g);
            if (!ge || !ge->enabled) continue;
            if (ge->state == 1 || ge->state == 2) {   // an active pan/long press ends where it is
                ge->state = 3;   // Ended
                gr_fire(ge, g);
                gr_reset(ge);
                continue;
            }
            gr_reset(ge);
            if (is_kind(g, C_UISwipeGR)) {
                double tx = te->loc.x - ge->start.x, ty = te->loc.y - ge->start.y;
                double dist = std::hypot(tx, ty);
                long dir = std::fabs(tx) > std::fabs(ty) ? (tx > 0 ? 1 : 2) : (ty < 0 ? 4 : 8);
                if (dt <= 0.6 && dist >= 20.0 && (!ge->direction || (ge->direction & dir))) {
                    if (responds(ge->delegate, sel("gestureRecognizerShouldBegin:")) && !send<bool>(ge->delegate, "gestureRecognizerShouldBegin:", g)) continue;
                    ge->state = 3;
                    gr_fire(ge, g);
                    ge->state = 0;
                } else ge->state = 5;
                continue;
            }
            if (!is_kind(g, C_UITapGR)) continue;
            if (dt > 0.6) continue;
            if (responds(ge->delegate, sel("gestureRecognizerShouldBegin:")) && !send<bool>(ge->delegate, "gestureRecognizerShouldBegin:", g)) continue;
            if (responds(ge->delegate, sel("gestureRecognizer:shouldReceiveTouch:")) && !send<bool>(ge->delegate, "gestureRecognizer:shouldReceiveTouch:", g, touch)) continue;
            ge->state = 3;
            gr_fire(ge, g);
            ge->state = 0;
            return;   // one tap recognizer wins
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// UIApplicationMain
// ---------------------------------------------------------------------------------------------------------------
static void window_make_key(id w) {
    if (g_key_window == w) return;
    if (g_key_window) if (WindowExt* old = wx(g_key_window)) old->key = false;
    g_key_window = w;
    if (WindowExt* e = wx(w)) e->key = true;
    if (std::find(g_windows.begin(), g_windows.end(), w) == g_windows.end()) g_windows.push_back(retain(w));
}

static id g_child_parent_vc = nullptr;   // the last controller something was made a child of

static void set_root(id w, id vc) {
    WindowExt* e = wx(w);
    if (!e) { log("setRootViewController: window %p carries no window extent", static_cast<void*>(w)); return; }
    if (e->root == vc) return;
    id old = e->root;
    if (old) {
        id ov = cx(old)->view;
        if (ov) remove_from_superview(ov);
    }
    e->root = retain(vc);
    // A window that is handed a root view controller is the app's main window; register it for composition the same way
    // `makeKeyAndVisible` does. Without this a guest that relies on the app delegate's `window.rootViewController = vc`
    // (and never sends makeKeyAndVisible) leaves g_windows empty, so the compositor returns before painting anything and
    // the dump is never written. Registration only; no geometry, colour or visibility is altered here.
    window_make_key(w);
    if (vc) {
        // Ground truth for the class an object reports: the guest heap is mapped in this process, so the object's own
        // words can be read directly. A stale or reused slot shows up here as a foreign first word.
        const uintptr_t vp = reinterpret_cast<uintptr_t>(vc);
        if (vp >= 0x40000000ull && vp < 0x60000000ull) {
            const uint32_t* w = reinterpret_cast<const uint32_t*>(vp);
            log("setRootViewController: vc=%p isa=0x%08lx words %08x %08x %08x %08x %08x %08x %08x %08x", static_cast<void*>(vc),
                static_cast<unsigned long>(class_of(vc)), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
        id v = send(vc, "view");
        log("setRootViewController: %s view=%p window=%p subviews-before=%zu", class_name(class_of(vc)),
            static_cast<void*>(v), static_cast<void*>(w), e->subviews.size());
        if (v) {
            const Screen& s = screen();
            view_set_frame(v, {{0, 0}, {s.w_pt, s.h_pt}});
            add_subview(w, v);
            log("setRootViewController: window subviews now %zu (view superview=%p)", e->subviews.size(),
                static_cast<void*>(vx(v) ? vx(v)->superview : nullptr));
        }
        if (e->key) view_will_appear(vc, true);
    }
    release(old);
}

static void frame_hook() { deliver_host_touches(); ui_present(); }

// LOADER_APP_TAP="x,y@0.5;x,y@2" drives an app that runs headless: each entry is a tap at that guest point, that many
// seconds after launch. There is no finger and no window to touch, and this is how an app's screens get exercised.
static void install_headless_taps() {
    const char* spec = getenv("LOADER_APP_TAP");
    if (!spec) return;
    const Screen& s = screen();
    std::string all(spec);
    for (size_t i = 0; i < all.size();) {
        size_t end = all.find(';', i);
        std::string item = all.substr(i, end == std::string::npos ? std::string::npos : end - i);
        double x = 0, y = 0, at = 0.5;
        if (sscanf(item.c_str(), " %lf , %lf @ %lf", &x, &y, &at) >= 2) {
            float nx = static_cast<float>(x / s.w_pt), ny = static_cast<float>(y / s.h_pt);
            log("headless tap %.0f,%.0f after %.2fs", x, y, at);
            timer_add(at, 0, [nx, ny] { app_host_touch(7, 0, nx, ny); });
            timer_add(at + 0.06, 0, [nx, ny] { app_host_touch(7, 3, nx, ny); });
        }
        if (end == std::string::npos) break;
        i = end + 1;
    }
}

// ---- Swift entry points ---------------------------------------------------------------------------------------
// A UIKit app written in Swift reaches UIKit through the Swift overlay, so its main() calls the mangled
// UIApplicationMain below instead of the C symbol. The overlay is a thin wrapper: the app passes nil for both class
// names and lets Info.plist (UIMainStoryboardFile / UISceneStoryboardFile) name the UI, which is what
// app_UIApplicationMain already does. The two String? arguments arrive in (x2,x3) and (x4,x5) and are ignored.
static int g_swift_argc = 1;
static char** g_swift_argv = nullptr;

void swift_set_command_line(int argc, char** argv) {
    g_swift_argc = argc;
    g_swift_argv = argv;
}

extern "C" int32_t app_swift_commandline_argc() { return g_swift_argc; }
extern "C" void* app_swift_commandline_unsafe_argv() { return g_swift_argv; }

// swift_getObjCClassFromMetadata: for a class metadata record the metadata pointer *is* the class object. Value-type
// metadata would need a boxed class, but the entry path only asks about classes (the app delegate / app type).
extern "C" void* app_swift_get_objc_class_from_metadata(void* metadata) { return metadata; }

// The generated Swift main() names its app delegate as an NSString and bridges it to String for the fourth
// UIApplicationMain argument. The overlay shim below reads the delegate from Info.plist instead, so the bridged
// value never needs to be a real Swift String; returning the canonical empty String keeps the call site alive.
struct SwiftStringValue { uint64_t count_and_flags, object; };
static std::string g_swift_delegate_name;
// Swift String <-> NSString bridging. libswiftFoundation (the Darwin overlay that normally implements these) does not
// exist here, so the two directions are built on top of the side-loaded Swift runtime: String.utf8CString gives the
// bytes for the NSString side, String._uncheckedFromUTF8 builds a real String for the other.
static SwiftStringValue swift_string_from_utf8(const std::string& u) {
    static SwiftStringValue (*make)(const char*, size_t) = nullptr;
    if (!make) make = reinterpret_cast<SwiftStringValue (*)(const char*, size_t)>(
        app::swift_runtime_symbol("$sSS18_uncheckedFromUTF8ySSSRys5UInt8VGFZ"));
    return make ? make(u.data(), u.size()) : SwiftStringValue{0, 0};
}
extern "C" SwiftStringValue app_swift_string_from_nsstring(id s) {
    const std::string u = s ? utf8(s) : std::string();
    if (s && getenv("LOADER_TRACE_SWIFT_STR")) {
        g_swift_delegate_name = u;
        log("Swift String bridge: %s", u.c_str());
    }
    if (s && g_swift_delegate_name.empty() && u.find("AppDelegate") != std::string::npos) g_swift_delegate_name = u;
    return swift_string_from_utf8(u);
}

// (String) -> NSString, for _$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF. The app is built by a newer Swift
// than the Android runtime we host, so its small-string tag (0xEx in the high byte) is not the one the runtime's own
// utf8CString understands (bit 53). Decode the app's layout here and only hand the value to the runtime when it is a
// representation the runtime recognises.
extern "C" id app_nsstring_from_swift_string(uint64_t w0, uint64_t w1) {
    std::string out;
    if ((w1 >> 56) >= 0xE0) {
        // Inline small string: 15 content bytes, count in the low nibble of the tag byte.
        char buf[16];
        memcpy(buf, &w0, 8);
        memcpy(buf + 8, &w1, 7);
        size_t n = static_cast<size_t>((w1 >> 56) & 0x0F);
        if (n > 15) n = 15;
        const size_t len = strnlen(buf, n);
        out.assign(buf, len);
    } else if (w1 & (uint64_t(1) << 53)) {
        // Runtime-native small string: let libswiftCore materialise the bytes.
        static void* (*utf8_cstr)(uint64_t, uint64_t) = nullptr;
        if (!utf8_cstr) utf8_cstr = reinterpret_cast<void* (*)(uint64_t, uint64_t)>(
            app::swift_runtime_symbol("$sSS11utf8CStrings15ContiguousArrayVys4Int8VGvg"));
        void* storage = utf8_cstr ? utf8_cstr(w0, w1) : nullptr;
        if (storage) {
            // Native array storage: metadata, refcount, count, capacity; elements start at +32.
            int64_t count = *reinterpret_cast<int64_t*>(static_cast<char*>(storage) + 16);
            const char* bytes = static_cast<const char*>(storage) + 32;
            if (count > 0 && count <= (1 << 20)) out.assign(bytes, strnlen(bytes, static_cast<size_t>(count)));
        }
    } else {
        // Native large string: 48-bit count in the first word, storage pointer tagged in the second, bytes at +0x20.
        // The pointer word carries tag bits: a compiler-emitted immortal literal ORs 0x8000000000000000 into it (this
        // was the fault on the "calculator-appstate" key, a 19-byte immortal literal whose data pointer we kept at
        // 0x8000_0001_00.. and then read). Android user addresses fit in 48 bits, so mask to that before adding the
        // +0x20 object offset.
        const uint64_t count = w0 & 0xFFFFFFFFFFFFull;
        const uintptr_t p = static_cast<uintptr_t>(w1 & 0x0000FFFFFFFFFFFFull) + 0x20;
        if (count > 0 && count < (1 << 22)) out.assign(reinterpret_cast<const char*>(p), static_cast<size_t>(count));
    }
    if (getenv("LOADER_TRACE_SWIFT_STR")) log("swift String -> NSString: '%s'", out.c_str());
    return str(out);
}

// (Array<Element>) -> NSArray, for _$sSa10FoundationE19_bridgeToObjectiveCSo7NSArrayCyF. Native Swift Array storage:
// metadata, refcount, count at +0x10, capacity at +0x18, elements at +0x20. Class-element arrays (constraints,
// views, strings already boxed by the caller) are one pointer per slot, which is what NSArray holds.
extern "C" id app_nsarray_from_swift_array(uintptr_t storage) {
    std::vector<id> items;
    if (storage) {
        const int64_t count = *reinterpret_cast<int64_t*>(storage + 0x10);
        id* elems = reinterpret_cast<id*>(storage + 0x20);
        if (count > 0 && count < (1 << 20))
            for (int64_t i = 0; i < count; ++i) items.push_back(elems[i]);
    }
    return arr(items);
}

// NSString -> String? (inout result), for the force/conditional bridge helpers. Optional<String> is the 16-byte
// String followed by its tag byte; .some is tag 0.
extern "C" void app_force_string_from_nsstring(id s, void* out) {
    SwiftStringValue v = swift_string_from_utf8(s ? utf8(s) : std::string());
    if (!out) return;
    *static_cast<SwiftStringValue*>(out) = v;
    static_cast<unsigned char*>(out)[16] = 0;
}
extern "C" bool app_cond_string_from_nsstring(id s, void* out) {
    app_force_string_from_nsstring(s, out);
    return true;
}

extern "C" int app_UIApplicationMain(int argc, char** argv, id principal, id delegate_name);

extern "C" int app_swift_UIApplicationMain(int argc, char** argv, uint64_t, uint64_t, uint64_t, uint64_t) {
    log("Swift UIKit overlay UIApplicationMain(%d)", argc);
    id delegate_name = g_swift_delegate_name.empty() ? nullptr : str(g_swift_delegate_name);
    return app_UIApplicationMain(argc, argv, nullptr, delegate_name);
}

// 32-bit guest classes: define them in the host runtime and route their IMPs back into the armv7 interpreter. The
// loader announces them during dyld processing, before any host class exists, so they are queued and defined when
// UIApplicationMain starts.
namespace {
struct PendingGuestClass {
    std::string name, super;
    uint32_t size = 8;
    uint32_t guest = 0;   // image class_t address
    std::vector<std::pair<std::string, uint64_t>> methods;
    std::vector<std::pair<std::string, uint64_t>> meta_methods;
};
std::vector<PendingGuestClass> g_pending_classes;
// Set once the queued classes have been defined at UIApplicationMain. From then on a class announced by the loader - a
// Swift class whose metadata libswiftCore instantiated into the guest heap at run time - has to be defined immediately:
// nothing flushes the queue again, so leaving it pending would keep its instances an unknown class ("bad isa").
bool g_guest_classes_live = false;

struct PendingForeignMethod {
    std::string cls, sel;
    uint64_t imp = 0;
    bool meta = false;
};
std::vector<PendingForeignMethod> g_pending_foreign_methods;

void flush_guest_classes() {
    // Deferral pass: a class's superclass may appear later in the pending list (the Swift core registers storage
    // bases after their derived classes), so keep defining whichever classes have their superclass ready.
    std::vector<PendingGuestClass> pending = std::move(g_pending_classes);
    g_pending_classes.clear();
    if (std::getenv("LOADER_RT_METHODS")) {
        for (const PendingGuestClass& q : pending)
            for (const auto& m : q.methods)
                if (m.first == "loadView" || m.first == "viewDidLoad" || m.first == "viewWillLayoutSubviews" ||
                    m.first == "viewDidLayoutSubviews")
                    log("method %s -%s imp=0x%08x", q.name.c_str(), m.first.c_str(), static_cast<unsigned>(m.second));
    }
    std::vector<PendingGuestClass> deferred;
    bool progress = true;
    while (progress) {
        progress = false;
        deferred.clear();
        for (PendingGuestClass& pc : pending) {
            std::string super_name = pc.super;
            // The guest's Swift runtime fills class_t.super as it initializes metadata; re-resolve from guest memory
            // instead of trusting the load-time read (which was 0 for every Swift class with an imported superclass).
            if (armv7bridge::guest_super && pc.guest) {
                if (const char* s = armv7bridge::guest_super(pc.guest); s && *s) super_name = s;
            }
            if (!class_named(super_name.c_str()) && super_name != "NSObject") {
                deferred.push_back(std::move(pc));   // superclass not defined yet; retry next round
                continue;
            }
            const char* sup = class_named(super_name.c_str()) ? super_name.c_str() : "NSObject";
        // Swift 2's native-NS adapters (_TtCSs19_SwiftNativeNSArray and friends) report the heap header (12 bytes)
        // as their metadata instance size, yet their code stores the bridged Cocoa object at +0xc. Allocating exactly
        // the metadata size put that store one dword past the end of the object ("transfer outside guest memory:
        // <obj>+0xc" at UIApplicationMain). A Swift object header is 16 bytes on armv7, so never allocate less.
        // Every guest class is Swift-backed here (the app is Swift 2 and so is libswiftFoundation, whose
        // `_SwiftNativeNSStringBase`/`_SwiftNativeNSArrayBase` bridging classes are allocated from this table too),
        // and one of those 12-byte records stores the bridged Cocoa object at +0xc. Over-allocating a few bytes is
        // harmless; under-allocating traps the guest, so the floor applies to every guest class.
        uint32_t size = pc.size;
        if (size < 16) size = 16;
        Class c = def_class(pc.name.c_str(), sup, size);
        set_guest_identity(c, pc.guest);
        for (const auto& m : pc.methods) def(c, m.first.c_str(), reinterpret_cast<IMP>(static_cast<uintptr_t>(m.second)));
        for (const auto& m : pc.meta_methods)
            defc(c, m.first.c_str(), reinterpret_cast<IMP>(static_cast<uintptr_t>(m.second)));
        fprintf(stderr, "[armv7] guest class registered: %s : %s (size %u, %zu methods) class=0x%08lx guest=0x%08x\n",
                pc.name.c_str(), sup, pc.size, pc.methods.size(), static_cast<unsigned long>(c), pc.guest);
            progress = true;
        }
        pending = std::move(deferred);
    }
    if (g_guest_classes_live) {
        // A class announced after startup may name a superclass that is still being registered; keep it queued for the
        // next announcement instead of dropping it (dropping is what made a dynamic Swift class permanently unknown).
        for (PendingGuestClass& pc : pending) g_pending_classes.push_back(std::move(pc));
    } else {
        for (const PendingGuestClass& pc : pending)
            log("armv7: class %s dropped: superclass %s never registered", pc.name.c_str(), pc.super.c_str());
    }
    g_guest_classes_live = true;
    // Categories on host classes (UIColor/UIFont/UIView/...) were queued while only guest classes could be defined;
    // the host classes exist now, so their methods can land on the real classes and metaclasses.
    for (const auto& m : g_pending_foreign_methods) {
        Class c = class_named(m.cls.c_str());
        if (!c) {
            static std::unordered_set<std::string> warned;
            if (warned.insert(m.cls).second) log("armv7 category: host class %s not found", m.cls.c_str());
            continue;
        }
        const IMP imp = reinterpret_cast<IMP>(static_cast<uintptr_t>(m.imp));
        if (m.meta) defc(c, m.sel.c_str(), imp);
        else def(c, m.sel.c_str(), imp);
    }
    g_pending_foreign_methods.clear();
}
}  // namespace

extern "C" void app_armv7_register_class(const char* name, const char* super_name, uint32_t instance_size,
                                         uint32_t guest_class, const char* const* sels, const uint64_t* imps,
                                         int count) {
    g_pending_classes.push_back(PendingGuestClass{});
    PendingGuestClass& pc = g_pending_classes.back();
    pc.name = name;
    pc.super = super_name && *super_name ? super_name : "NSObject";
    pc.size = instance_size;
    pc.guest = guest_class;
    for (int i = 0; i < count; ++i) pc.methods.emplace_back(sels[i], imps[i]);
    if (g_guest_classes_live) flush_guest_classes();
    if (std::getenv("LOADER_TRACE_CLASS")) {
        std::string list;
        for (int i = 0; i < count; ++i) {
            list += sels[i];
            list += ' ';
        }
        log("guest class %s super=%s size=%u guest=0x%x methods(%d): %s", name, pc.super.c_str(), instance_size,
            guest_class, count, list.c_str());
    }
}

// Class (metaclass) methods for a guest class announced earlier via app_armv7_register_class.
extern "C" void app_armv7_register_class_meta(const char* name, const char* const* sels, const uint64_t* imps,
                                               int count) {
    if (!name || !sels || !imps) return;
    for (PendingGuestClass& pc : g_pending_classes) {
        if (pc.name != name) continue;
        for (int i = 0; i < count; ++i) {
            // guest class methods are dispatched like instance methods, on the metaclass object
            pc.meta_methods.emplace_back(sels[i], imps[i]);
        }
        return;
    }
    log("armv7: class methods for unknown guest class %s", name);
}

// A category on a host class (its classref bound to an _OBJC_CLASS_$_... import stub). Queued until the host
// runtime is up; flush_guest_classes applies them with def/defc so the interpreter receives the calls.
extern "C" void app_armv7_register_foreign_method(const char* cls, const char* sel, uint64_t imp,
                                                   int is_class_method) {
    if (!cls || !*cls || !sel || !*sel) return;
    g_pending_foreign_methods.push_back(PendingForeignMethod{cls, sel, imp, is_class_method != 0});
}
// A guest reference resolves to the object the host actually holds before any dispatch: a handle minted for a host
// object above 4 GB names that object, anything else already is the 32-bit pointer the runtime uses.
static id host_reference(uint64_t r) {
    return reinterpret_cast<id>(static_cast<uintptr_t>(r <= 0xFFFFFFFFull ? app::host_object_pointer(static_cast<uint32_t>(r)) : r));
}
// The answer has to be a value the guest can hold: identity for everything already below 4 GB, and a low-arena proxy for
// a host object above it, never the low half of that object's address.
static uint64_t host_answer(id r) { return static_cast<uint64_t>(app::host_object_handle(reinterpret_cast<uintptr_t>(r))); }
static uint64_t host_argument(uint64_t w) {
    return w && w <= 0xFFFFFFFFull ? static_cast<uint64_t>(app::host_object_pointer(static_cast<uint32_t>(w))) : w;
}

// armv7 uses 32-bit CGFloat, so struct results are converted from the host's double-precision ones.
extern "C" void app_armv7_host_send_stret(uint64_t receiver, uint64_t selector, uint64_t buffer) {
    id obj = host_reference(receiver);
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(selector));
    void* out = reinterpret_cast<void*>(static_cast<uintptr_t>(buffer));
    if (!out) return;
    if (!obj || !name) {
        std::memset(out, 0, 32);
        return;
    }
    const std::string sel(name);
    if (sel == "frame" || sel == "bounds" || sel == "_referenceBounds") {
        // `_referenceBounds` is UIScreen's reference-coordinate bounds, the rectangle UIKit builds its layout against.
        // The host model has no implementation of that private selector, so answer it from the same screen's `bounds`:
        // one rectangle, the one this loader models, instead of a zero rect the guest then divides into.
        const CGRect r = send<CGRect>(obj, sel == "_referenceBounds" ? "bounds" : name);
        log("armv7 stret %s on %s -> %g,%g %gx%g", name, class_name(class_of(obj)), r.origin.x, r.origin.y, r.size.width,
            r.size.height);
        const float f[4] = {static_cast<float>(r.origin.x), static_cast<float>(r.origin.y),
                            static_cast<float>(r.size.width), static_cast<float>(r.size.height)};
        std::memcpy(out, f, sizeof f);
    } else if (sel == "center" || sel == "contentOffset") {
        const CGPoint p = send<CGPoint>(obj, name);
        const float f[2] = {static_cast<float>(p.x), static_cast<float>(p.y)};
        std::memcpy(out, f, sizeof f);
    } else if (sel == "contentSize") {
        const CGSize s = send<CGSize>(obj, name);
        const float f[2] = {static_cast<float>(s.width), static_cast<float>(s.height)};
        std::memcpy(out, f, sizeof f);
    } else if (sel == "transform") {
        const CGAffineTransform t = send<CGAffineTransform>(obj, name);
        const float f[6] = {static_cast<float>(t.a),  static_cast<float>(t.b),  static_cast<float>(t.c),
                            static_cast<float>(t.d),  static_cast<float>(t.tx), static_cast<float>(t.ty)};
        std::memcpy(out, f, sizeof f);
    } else {
        // An unknown struct selector has no known guest size. Writing a host `sizeof(CGRect)` here is 32 bytes, and a
        // 16-byte guest aggregate followed by a live frame then loses its saved registers: this zero-filled the words at
        // 0x703fffb0.. while the swift_once initializer of __TMaC10Calculator15CalculationView held {r4,r5,r7,lr} there,
        // its `pop {r4,r5,r7,pc}` loaded the zeroed return address 0 and branched to pc = 0 (run_emu_04.log:3060-3120).
        // A wrong size is corruption, not a zero answer, so leave the guest's buffer alone and name the selector.
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 16)
            log("armv7 stret %s on %s: unknown struct shape, guest buffer 0x%08x left untouched", name,
                class_name(class_of(obj)), static_cast<uint32_t>(buffer));
    }
}

extern "C" uint64_t app_armv7_host_send(uint64_t receiver, uint64_t selector, const uint64_t* args, int nargs) {
    id obj = host_reference(receiver);
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(selector));
    if (!obj || !name || !*name) return 0;
    // Print the raw argument words only: an argument can be an integer or a struct, and dereferencing it as an object to
    // name its class faults the loader (it did, on setStatusBarStyle:'s integer argument).
    if (std::getenv("LOADER_UI_TRACE"))
        log("guest msgSend %s arg0=0x%llx arg1=0x%llx", name,
            static_cast<unsigned long long>(args && nargs > 0 ? args[0] : 0),
            static_cast<unsigned long long>(args && nargs > 1 ? args[1] : 0));
    auto a0 = reinterpret_cast<void*>(static_cast<uintptr_t>(host_argument(args ? args[0] : 0)));
    auto a1 = reinterpret_cast<void*>(static_cast<uintptr_t>(host_argument(args ? args[1] : 0)));
    id r = nargs >= 2 ? send<id>(obj, name, a0, a1) : (nargs == 1 ? send<id>(obj, name, a0) : send<id>(obj, name));
    // LOADER_STR_TRACE: the string accessors a guest bridge asks for, with the receiver's class and the raw answer. The
    // Swift 2 String(cocoaString:) path builds its core out of these calls, so a missing or zero-answering accessor is
    // visible here instead of only as an empty String several frames later.
    if (std::getenv("LOADER_STR_TRACE") &&
        (!std::strcmp(name, "length") || !std::strcmp(name, "getCharacters:range:") ||
         !std::strcmp(name, "characterAtIndex:") || !std::strcmp(name, "UTF8String") ||
         !std::strcmp(name, "isEqualToString:") || !std::strcmp(name, "hash") ||
         !std::strcmp(name, "copy") || !std::strcmp(name, "description"))) {
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 150)
            log("str-trace %s on %s(0x%08x) -> 0x%llx", name, class_name(obj ? obj->isa : 0),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(obj)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(r)));
    }
    return host_answer(r);
}

// A guest `[super ...]` from the 32-bit loader: `from` is the class the message is written in, so the search starts at
// its superclass. Only two register arguments are carried, which is what every super call in the launch path uses.
extern "C" uint64_t app_armv7_host_send_super(uint64_t from_class, uint64_t receiver, uint64_t selector,
                                              const uint64_t* args, int nargs) {
    id obj = host_reference(receiver);
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(selector));
    Class from = reinterpret_cast<Class>(static_cast<uintptr_t>(from_class));
    if (!obj || !name || !*name) return 0;
    if (std::getenv("LOADER_SUPER_TRACE")) {
        // Name what the search actually resolved to: the class it starts above and the IMP it landed on, so a super
        // call that comes back to the caller's own method is visible instead of looking like a plain loop.
        IMP probed = lookup_super(from, sel(name));
        const bool guest = probed && armv7bridge::is_imp && armv7bridge::is_imp(reinterpret_cast<uint64_t>(probed));
        std::fprintf(stderr, "[super2] %-26s self=%p(%s) from=%p imp=%p guest=%d\n", name,
                     reinterpret_cast<void*>(obj), class_name(obj ? obj->isa : 0), reinterpret_cast<void*>(from),
                     reinterpret_cast<void*>(probed), guest ? 1 : 0);
    }
    auto a0 = reinterpret_cast<void*>(static_cast<uintptr_t>(host_argument(args ? args[0] : 0)));
    auto a1 = reinterpret_cast<void*>(static_cast<uintptr_t>(host_argument(args ? args[1] : 0)));
    id r = nargs >= 2 ? send_super<id>(obj, from, name, a0, a1)
         : nargs == 1 ? send_super<id>(obj, from, name, a0)
                      : send_super<id>(obj, from, name);
    return host_answer(r);
}

// The same for a `[super initWithFrame:]`/`[super setFrame:]`: the frame is a homogeneous float aggregate in s0-s3, so
// routing it through the two-integer-register super path dropped the rectangle and subclasses ended up 0x0.
extern "C" uint64_t app_armv7_host_send_super_rect(uint64_t from_class, uint64_t receiver, uint64_t selector,
                                                   uint64_t w0, uint64_t w1, uint64_t w2, uint64_t w3) {
    id obj = host_reference(receiver);
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(selector));
    Class from = reinterpret_cast<Class>(static_cast<uintptr_t>(from_class));
    if (!obj || !name || !*name) return 0;
    const uint64_t words[4] = {w0, w1, w2, w3};
    float f[4];
    for (int i = 0; i < 4; ++i) {
        const uint32_t bits = static_cast<uint32_t>(words[i]);
        std::memcpy(&f[i], &bits, 4);
    }
    const CGRect rect{{f[0], f[1]}, {f[2], f[3]}};
    log("armv7 super %s on %p from %s -> frame %g,%g %gx%g", name, static_cast<void*>(obj),
        from ? class_name(from) : "(none)", f[0], f[1], f[2], f[3]);
    id r = from ? send_super<id>(obj, from, name, rect) : send<id>(obj, name, rect);
    return host_answer(r);
}

// A CGRect argument arrives as four 32-bit floats: two words in r2/r3, two on the stack.
extern "C" uint64_t app_armv7_host_send_rect(uint64_t receiver, uint64_t selector, uint64_t w0, uint64_t w1,
                                             uint64_t w2, uint64_t w3) {
    id obj = host_reference(receiver);
    const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(selector));
    if (!obj || !name) return 0;
    const uint64_t words[4] = {w0, w1, w2, w3};
    float f[4];
    for (int i = 0; i < 4; ++i) {
        const uint32_t bits = static_cast<uint32_t>(words[i]);
        std::memcpy(&f[i], &bits, 4);
    }
    const CGRect rect{{f[0], f[1]}, {f[2], f[3]}};
    id r = send<id>(obj, name, rect);
    return host_answer(r);
}

extern "C" uint64_t app_armv7_class_object(const char* name) {
    if (!name || !*name) return 0;
    // Guest code asks for classes as soon as it starts running, before UIApplicationMain gets a chance to build the
    // host classes, so make sure foundation/UIKit are registered first.
    if (!class_named("NSObject")) prepare();
    return static_cast<uint64_t>(class_named(name));
}

static struct Armv7BridgeInit {
    Armv7BridgeInit() {
        armv7bridge::register_class = &app_armv7_register_class;
        armv7bridge::register_class_meta = &app_armv7_register_class_meta;
        armv7bridge::register_foreign_method = &app_armv7_register_foreign_method;
        armv7bridge::host_send = &app_armv7_host_send;
        armv7bridge::host_send_super = &app_armv7_host_send_super;
        armv7bridge::host_send_stret = &app_armv7_host_send_stret;
        armv7bridge::host_send_rect = &app_armv7_host_send_rect;
        armv7bridge::host_send_super_rect = &app_armv7_host_send_super_rect;
        armv7bridge::class_object = &app_armv7_class_object;
    }
} g_armv7_bridge_init;

// Entry for the 32-bit loader, which can only hand over a C string for the delegate name.
// The 32-bit loader reaches this before the host Objective-C classes exist, so a plain string is carried in a global
// instead of a temporary NSString object.
static std::string g_armv7_delegate_name;

// UIScene lifecycle. Apps built for iOS 13+ put their window and root view setup in a scene delegate; without this the
// delegate never runs and the app shows only whatever the storyboard contains.
namespace {
Class C_UIScene, C_UIWindowScene, C_UISceneSession, C_UISceneConfiguration, C_UISceneConnectionOptions;
id g_scene, g_scene_session, g_scene_delegate;

Class ensure_scene_class(const char* name, const char* super) {
    if (Class c = class_named(name)) return c;
    return def_class(name, super);
}

void define_scene_classes() {
    if (C_UIWindowScene) return;
    C_UISceneConfiguration = ensure_scene_class("UISceneConfiguration", "NSObject");
    def(C_UISceneConfiguration, "name", +[](id, SEL) -> id { return str("Default Configuration"); });
    def(C_UISceneConfiguration, "role", +[](id, SEL) -> id { return str("UIWindowSceneSessionRoleApplication"); });
    C_UISceneSession = ensure_scene_class("UISceneSession", "NSObject");
    def(C_UISceneSession, "configuration", +[](id, SEL) -> id {
        static id cfg;
        if (!cfg) cfg = send(send_cls(C_UISceneConfiguration, "alloc"), "init");
        return cfg;
    });
    def(C_UISceneSession, "role", +[](id, SEL) -> id { return str("UIWindowSceneSessionRoleApplication"); });
    def(C_UISceneSession, "persistentIdentifier", +[](id, SEL) -> id { return str("default"); });
    C_UISceneConnectionOptions = ensure_scene_class("UISceneConnectionOptions", "NSObject");
    C_UIScene = ensure_scene_class("UIScene", "NSObject");
    def(C_UIScene, "session", +[](id, SEL) -> id { return g_scene_session; });
    def(C_UIScene, "delegate", +[](id, SEL) -> id { return g_scene_delegate; });
    // UISceneActivationState: 0 unattached, 1 foregroundInactive, 2 foregroundActive, 3 background.
    def(C_UIScene, "activationState", +[](id, SEL) -> long { return 2; });
    C_UIWindowScene = ensure_scene_class("UIWindowScene", "UIScene");
    def(C_UIWindowScene, "keyWindow", +[](id, SEL) -> id { return g_key_window; });
    def(C_UIWindowScene, "windows", +[](id, SEL) -> id { return nullptr; });
    def(C_UIWindowScene, "coordinateSpace", +[](id, SEL) -> id { return nullptr; });
}

// "module.Class" (Info.plist) -> "_TtC<len>module<len>Class" (the runtime's name for it).
std::string swift_class_name(const std::string& dotted) {
    const size_t dot = dotted.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= dotted.size()) return dotted;
    const std::string mod = dotted.substr(0, dot), cls = dotted.substr(dot + 1);
    char buf[256];
    std::snprintf(buf, sizeof buf, "_TtC%zu%s%zu%s", mod.size(), mod.c_str(), cls.size(), cls.c_str());
    return buf;
}

void connect_scene() {
    id manifest = dict_get(info_dictionary(), "UIApplicationSceneManifest");
    if (!manifest) return;
    id cfgs = dict_get(manifest, "UISceneConfigurations");
    id arr = cfgs ? dict_get(cfgs, "UIWindowSceneSessionRoleApplication") : nullptr;
    if (!arr || send<long>(arr, "count") <= 0) return;
    id cfg = send(arr, "objectAtIndex:", 0L);
    const std::string dotted = utf8(dict_get(cfg, "UISceneDelegateClassName"));
    define_scene_classes();
    g_scene = send(send_cls(C_UIWindowScene, "alloc"), "init");
    g_scene_session = send(send_cls(C_UISceneSession, "alloc"), "init");
    id options = send(send_cls(C_UISceneConnectionOptions, "alloc"), "init");
    if (dotted.empty()) {
        log("scene: no delegate class configured");
        return;
    }
    const std::string objc_name = swift_class_name(dotted);
    Class dc = class_named(objc_name.c_str());
    if (!dc) { log("scene: delegate %s (%s) not found", dotted.c_str(), objc_name.c_str()); return; }
    g_scene_delegate = send(send_cls(dc, "alloc"), "init");
    log("scene: %s delegate %s", dotted.c_str(), class_name(class_of(g_scene_delegate)));
    SEL will_connect = sel("scene:willConnectToSession:options:");
    IMP will_connect_imp = method_imp(g_scene_delegate, will_connect);
    if (will_connect_imp && in_image(reinterpret_cast<const void*>(will_connect_imp))) {
        log("scene: willConnect enter (imp=%p)", reinterpret_cast<void*>(will_connect_imp));
        reinterpret_cast<void (*)(id, SEL, id, id, id)>(will_connect_imp)(g_scene_delegate, will_connect, g_scene,
                                                                        g_scene_session, options);
        log("scene: willConnect returned");
    } else if (will_connect_imp) {
        log("scene: willConnect imp %p is outside the image (base %p); not calling",
            reinterpret_cast<void*>(will_connect_imp), reinterpret_cast<void*>(image_base()));
    } else {
        log("scene: delegate has no willConnect IMP");
    }
    if (responds(g_scene_delegate, sel("sceneWillEnterForeground:")))
        send<void>(g_scene_delegate, "sceneWillEnterForeground:", g_scene);
    if (responds(g_scene_delegate, sel("sceneDidBecomeActive:")))
        send<void>(g_scene_delegate, "sceneDidBecomeActive:", g_scene);
}
}  // namespace

extern "C" int app_UIApplicationMain_cstr(int argc, char** argv, const char* delegate_name) {
    g_armv7_delegate_name = delegate_name ? delegate_name : "";
    return app_UIApplicationMain(argc, argv, nullptr, nullptr);
}

extern "C" void app_fake_calc_ui_install();   // app_scenekit.cpp (noreturn: enters the run loop)

extern "C" int app_UIApplicationMain(int argc, char** argv, id principal, id delegate_name) {
    (void)argc; (void)argv;
    mark_main_thread();
    set_frame_hook(frame_hook);
    install_headless_taps();
    screen();
    // The 32-bit loader enters here straight from the guest's main(), so the host runtime may not be up yet.
    if (!class_named("NSObject")) {
        init_runtime_classes();
        init_uikit();
    }
    flush_guest_classes();
    // LOADER_FAKE_CALC_UI: the loader drives the app's own view tree (PrimaryView/SCNView + keypad) and the run loop
    // without running guest startup code, so the pixel milestone does not depend on RevenueCat/SwiftUI coming up.
    if (getenv("LOADER_FAKE_CALC_UI")) {
        log("UIApplicationMain: LOADER_FAKE_CALC_UI set, skipping storyboard/delegate guest startup");
        app_fake_calc_ui_install();
    }
    Class pc = principal ? class_named(utf8(principal).c_str()) : 0;
    if (!pc) { id p = dict_get(info_dictionary(), "NSPrincipalClass"); if (p) pc = class_named(utf8(p).c_str()); }
    if (!pc) pc = C_UIApplication;
    g_app = send(send_cls(pc, "alloc"), "init");
    const std::string dname = delegate_name ? utf8(delegate_name) : g_armv7_delegate_name;
    log("UIApplicationMain: application %s, delegate %s", class_name(pc), dname.empty() ? "(from nib)" : dname.c_str());
    if (!dname.empty()) {
        Class dc = class_named(dname.c_str());
        if (!dc) log("delegate class %s not found", dname.c_str());
        else {
            id d = send(send_cls(dc, "alloc"), "init");
            send<void>(g_app, "setDelegate:", d);
        }
    }
    id delegate = send(g_app, "delegate");
    id window = nullptr;
    id info = info_dictionary();
    std::string sb = utf8(dict_get(info, "UIMainStoryboardFile"));
    std::string nib = utf8(dict_get(info, "NSMainNibFile"));
    log("launch: Info.plist %llu keys, storyboard \"%s\", nib \"%s\"",
        static_cast<unsigned long long>(send<unsigned long>(info, "count")), sb.c_str(), nib.c_str());
    const char* use_sb = getenv("LOADER_APP_STORYBOARD");
    if (!sb.empty() && !(use_sb && std::strcmp(use_sb, "0") == 0)) {
        id vc = nullptr;
        try { vc = nib_instantiate_storyboard_initial(sb); }
        catch (const std::exception& e) { log("storyboard %s: C++ exception %s", sb.c_str(), e.what()); }
        catch (...) { log("storyboard %s: unknown C++ exception", sb.c_str()); }
        const Screen& s = screen();
        window = send(send_cls(C_UIWindow, "alloc"), "initWithFrame:", CGRect{{0, 0}, {s.w_pt, s.h_pt}});
        if (vc) send<void>(window, "setRootViewController:", vc);
        // A storyboard/scene app leaves -window to its delegate; when the delegate cannot be reached this window is
        // the only one that exists, so show it rather than leaving an invisible hierarchy behind.
        if (!g_key_window) send<void>(window, "makeKeyAndVisible");
        if (responds(delegate, sel("setWindow:"))) send<void>(delegate, "setWindow:", window);
        else send<void>(delegate, "setValue:forKey:", window, str("window"));
        release(window);
    } else if (!sb.empty()) {
        const Screen& s = screen();
        window = send(send_cls(C_UIWindow, "alloc"), "initWithFrame:", CGRect{{0, 0}, {s.w_pt, s.h_pt}});
        if (responds(delegate, sel("setWindow:"))) send<void>(delegate, "setWindow:", window);
        release(window);
    } else if (!nib.empty()) {
        nib_load_main(nib, g_app);
        delegate = send(g_app, "delegate");
    }
    if (!delegate) log("no application delegate");
    void* pool = pool_push();
    if (responds(delegate, sel("application:willFinishLaunchingWithOptions:")))
        send<bool>(delegate, "application:willFinishLaunchingWithOptions:", g_app, static_cast<id>(nullptr));
    if (responds(delegate, sel("application:didFinishLaunchingWithOptions:")))
        send<bool>(delegate, "application:didFinishLaunchingWithOptions:", g_app, static_cast<id>(nullptr));
    else if (responds(delegate, sel("applicationDidFinishLaunching:")))
        send<void>(delegate, "applicationDidFinishLaunching:", g_app);
    post_note("UIApplicationDidFinishLaunchingNotification", g_app, nullptr);
    connect_scene();
    id w = responds(delegate, sel("window")) ? send(delegate, "window") : nullptr;
    // A 32-bit guest launch can abort part-way through -application:didFinishLaunchingWithOptions: (a runtime call
    // the interpreter cannot complete), leaving a window that never got its root view controller. The controller the
    // app built is still a real one with its children, so adopting it keeps the app usable instead of blank.
    if (w && !send<id>(w, "rootViewController") && g_child_parent_vc) {
        id v = responds(g_child_parent_vc, sel("view")) ? send(g_child_parent_vc, "view") : nullptr;
        if (v) {
            log("adopting %s as the window's root view controller (launch left none)", class_name(class_of(g_child_parent_vc)));
            send<void>(w, "setRootViewController:", g_child_parent_vc);
        }
    }
    if (w && !g_key_window) send<void>(w, "makeKeyAndVisible");
    if (responds(delegate, sel("applicationDidBecomeActive:"))) send<void>(delegate, "applicationDidBecomeActive:", g_app);
    post_note("UIApplicationDidBecomeActiveNotification", g_app, nullptr);
    pool_pop(pool);
    log("entering main run loop");
    run_loop_forever();
}

// lifecycle events from the Android host
void audio_set_paused(bool paused);                                   // app_audio.cpp
extern "C" void host_audio_units_pause(int paused) __attribute__((weak));   // audio_unit.cpp

extern "C" void app_host_lifecycle(int active) {
    if (g_host_modal.load() > 0) return;
    // focus and pause/resume both report the same transition; act once per change
    static std::atomic<int> last{-1};
    if (last.exchange(active) == active) return;
    // audio pauses at once. Display links keep running until the app has handled resigning (iOS suspends an app only
    // after -applicationWillResignActive: returns; apps that drain their render queue there depend on frames still
    // coming), and resume before it hears that it is active again.
    audio_set_paused(!active);
    if (host_audio_units_pause) host_audio_units_pause(!active);
    if (active) g_suspended = false;
    post_main([active] {
        id d = send(g_app, "delegate");
        if (!active) {
            if (responds(d, sel("applicationWillResignActive:"))) send<void>(d, "applicationWillResignActive:", g_app);
            post_note("UIApplicationWillResignActiveNotification", g_app, nullptr);
            if (responds(d, sel("applicationDidEnterBackground:"))) send<void>(d, "applicationDidEnterBackground:", g_app);
            post_note("UIApplicationDidEnterBackgroundNotification", g_app, nullptr);
            defaults_flush();
            if (last.load() == 0) g_suspended = true;   // unless it already came back meanwhile
        } else {
            if (responds(d, sel("applicationWillEnterForeground:"))) send<void>(d, "applicationWillEnterForeground:", g_app);
            post_note("UIApplicationWillEnterForegroundNotification", g_app, nullptr);
            if (responds(d, sel("applicationDidBecomeActive:"))) send<void>(d, "applicationDidBecomeActive:", g_app);
            post_note("UIApplicationDidBecomeActiveNotification", g_app, nullptr);
        }
    });
}

// ---------------------------------------------------------------------------------------------------------------
// class definitions
// ---------------------------------------------------------------------------------------------------------------
static CGRect parse_rect_string(const std::string& s) {
    CGRect r{{0, 0}, {0, 0}};
    sscanf(s.c_str(), "{{%lf, %lf}, {%lf, %lf}}", &r.origin.x, &r.origin.y, &r.size.width, &r.size.height);
    return r;
}
static CGPoint parse_point_string(const std::string& s) {
    CGPoint p{0, 0};
    sscanf(s.c_str(), "{%lf, %lf}", &p.x, &p.y);
    return p;
}
CGRect coder_rect(id coder, const char* key) {
    id v = send(coder, "decodeObjectForKey:", str(key));
    if (is_string(v)) return parse_rect_string(utf8(v));
    return send<CGRect>(coder, "decodeCGRectForKey:", str(key));
}

// Auto Layout anchor bookkeeping. Anchors and constraints are lightweight records; the GLES compositor places views
// from their frames, so these only need stable identities and the constraint data callers read back.
struct ALInfo {
    id owner = nullptr;
    int attr = 0;
    id first = nullptr;
    id second = nullptr;
    double constant = 0;
    int rel = 0;
    double mult = 1;
};
static std::unordered_map<void*, ALInfo>* g_al = new std::unordered_map<void*, ALInfo>();
// Every constraint ever made, in creation order. The solver walks this list rather than the view tree, because a
// constraint belongs to the common ancestor, not to either of the views it relates.
static std::vector<id>* g_al_constraints = new std::vector<id>();
static Class g_AL_X, g_AL_Y, g_AL_D, g_AL_C;
static id al_make_anchor(Class c, id owner, int attr) {
    id a = alloc(c);
    ALInfo& i = (*g_al)[a];
    i.owner = owner;
    i.attr = attr;
    return a;
}
extern "C" uint64_t app_swift_zero_return() { return 0; }
// Foundation's JSON (de)serialisation has no Android counterpart, so the encoder answers with an empty `Data`. Swift
// returns a 16-byte nontrivial struct indirectly, but the guest reaches these through the stdlib's generic thunks,
// and those pass the result buffer in x0 -- not in x8 like a direct call. Write through the first argument and leave
// every result register alone; a mismatch here stores zeros at an uninitialised x8 and takes the process down.
extern "C" void app_swift_empty_data(void* out, void*, void*, void*) {
    if (!out) return;
    *static_cast<uint64_t*>(out) = 0;                 // empty Data: inline representation, no storage
    *(static_cast<uint64_t*>(out) + 1) = 0;
}
static id al_make_constraint(id first, id second, double constant, int rel, double mult = 1) {
    id c = alloc(g_AL_C);
    ALInfo& i = (*g_al)[c];
    i.first = first;
    i.second = second;
    i.constant = constant;
    i.rel = rel;
    i.mult = mult;
    g_al_constraints->push_back(retain(c));
    return c;   // +1, as before: callers keep the constraint without retaining it
}

// ---- Auto Layout solver ------------------------------------------------------------------------------------------
// The anchors and constraints were recorded but never used, so a view built in code (this app's launch view, keypad and
// readout) kept its 0x0 frame and the composed frame was one black root view. This is a passive single-pass solver for
// the subset those layouts use: an item pinned to its superview (or to a safe-area guide, which is the superview's
// bounds here) with a constant, an item with a constant size, and centre pins. Parents are solved before children, so a
// child that references its superview sees the resolved bounds.
static constexpr double kUnset = -1e308;

static bool al_anchor(id a, int& attr, id& owner) {
    auto it = g_al->find(a);
    if (it == g_al->end()) return false;
    attr = it->second.attr;
    owner = it->second.owner;
    return true;
}

// The coordinate an attribute names inside `r`.
static double al_value(int attr, const CGRect& r) {
    switch (attr) {
        case 1: case 3: return r.origin.x;                       // leading / left
        case 2: case 4: return r.origin.x + r.size.width;         // trailing / right
        case 5: return r.origin.y;                               // top
        case 6: return r.origin.y + r.size.height;                // bottom
        case 9: return r.origin.x + r.size.width / 2;             // centerX
        case 10: return r.origin.y + r.size.height / 2;           // centerY
        case 7: return r.size.width;
        case 8: return r.size.height;
        default: return 0;
    }
}

static void al_solve(id v, const CGRect& sb, int depth);

static void al_solve_children(id v, const CGRect& bounds, int depth) {
    ViewExt* e = vx_find(v);
    if (!e) return;
    for (id s : e->subviews) al_solve(s, bounds, depth + 1);
}

static void al_solve(id v, const CGRect& sb, int depth) {
    ViewExt* e = vx_find(v);
    if (!e || depth > 32) return;
    CGRect f = view_frame(e);
    double lead = kUnset, trail = kUnset, cx = kUnset, w = kUnset;
    double top = kUnset, bot = kUnset, cy = kUnset, h = kUnset;
    for (id c : *g_al_constraints) {
        auto cit = g_al->find(c);
        if (cit == g_al->end()) continue;
        const ALInfo& ci = cit->second;
        int attr = 0;
        id owner = nullptr;
        if (!ci.first || !al_anchor(ci.first, attr, owner) || owner != v) continue;
        double rhs = ci.constant;
        if (ci.second) {
            int oattr = 0;
            id o = nullptr;
            if (!al_anchor(ci.second, oattr, o)) continue;
            CGRect basis;
            if (!o || o == e->superview) {
                basis = sb;                                         // the superview, or a layout guide on it
            } else if (ViewExt* oe = vx_find(o)) {
                basis = view_frame(oe);                             // a sibling frame is already in superview space
            } else {
                basis = sb;
            }
            rhs = al_value(oattr, basis) * ci.mult + ci.constant;
        }
        switch (attr) {
            case 1: case 3: lead = rhs; break;
            case 2: case 4: trail = rhs; break;
            case 5: top = rhs; break;
            case 6: bot = rhs; break;
            case 7: w = rhs; break;
            case 8: h = rhs; break;
            case 9: cx = rhs; break;
            case 10: cy = rhs; break;
            default: break;
        }
    }
    const bool any = lead != kUnset || trail != kUnset || cx != kUnset || w != kUnset || top != kUnset ||
                     bot != kUnset || cy != kUnset || h != kUnset;
    if (any) {
        double nw = w, nh = h;
        if (nw == kUnset) nw = (lead != kUnset && trail != kUnset) ? trail - lead : f.size.width;
        if (nh == kUnset) nh = (top != kUnset && bot != kUnset) ? bot - top : f.size.height;
        double nx = f.origin.x, ny = f.origin.y;
        if (lead != kUnset) nx = lead;
        else if (trail != kUnset) nx = trail - nw;
        else if (cx != kUnset) nx = cx - nw / 2;
        if (top != kUnset) ny = top;
        else if (bot != kUnset) ny = bot - nh;
        else if (cy != kUnset) ny = cy - nh / 2;
        if (nw < 0) nw = 0;
        if (nh < 0) nh = 0;
        if (std::fabs(nx - f.origin.x) > 0.01 || std::fabs(ny - f.origin.y) > 0.01 ||
            std::fabs(nw - f.size.width) > 0.01 || std::fabs(nh - f.size.height) > 0.01) {
            CGRect nf{{nx, ny}, {nw, nh}};
            send<void>(v, "setFrame:", nf);
            f = nf;
        }
    }
    al_solve_children(v, f, depth);
}

static void define_view_class() {
    // iOS 8's UIResponder instance is 12 bytes, and a Swift subclass's field offsets are compiled against the
    // superclass size iOS reported. The app keeps some offsets as baked constants and re-derives others from
    // class_getInstanceSize at load time; a smaller size here makes the two disagree by a word, so match iOS.
    C_UIResponder = def_class("UIResponder", "NSObject", 16);
    Class R = C_UIResponder;
    for (const char* s : {"touchesBegan:withEvent:", "touchesMoved:withEvent:", "touchesEnded:withEvent:", "touchesCancelled:withEvent:"}) {
        def(R, s, +[](id self, SEL cmd, id touches, id event) {
            id next = send(self, "nextResponder");
            if (next && next != self) send<void>(next, cmd, touches, event);
        });
    }
    def(R, "nextResponder", +[](id, SEL) -> id { return nullptr; });
    def(R, "becomeFirstResponder", +[](id, SEL) -> bool { return true; });
    def(R, "resignFirstResponder", +[](id, SEL) -> bool { return true; });
    def(R, "canBecomeFirstResponder", +[](id, SEL) -> bool { return false; });
    def(R, "canResignFirstResponder", +[](id, SEL) -> bool { return true; });
    def(R, "isFirstResponder", +[](id, SEL) -> bool { return false; });
    def(R, "motionBegan:withEvent:", +[](id, SEL, long, id) {});
    def(R, "motionEnded:withEvent:", +[](id, SEL, long, id) {});
    def(R, "motionCancelled:withEvent:", +[](id, SEL, long, id) {});
    def(R, "remoteControlReceivedWithEvent:", +[](id, SEL, id) {});
    def(R, "inputView", +[](id, SEL) -> id { return nullptr; });
    def(R, "undoManager", +[](id, SEL) -> id { return nullptr; });

    C_UIView = def_class("UIView", "UIResponder");
    Class V = C_UIView;
    defc(V, "layerClass", +[](id, SEL) -> Class { return C_CALayer; });
    defc(V, "areAnimationsEnabled", +[](id, SEL) -> bool { return true; });
    defc(V, "setAnimationsEnabled:", +[](id, SEL, bool) {});
    defc(V, "beginAnimations:context:", +[](id, SEL, id, void*) {});
    defc(V, "commitAnimations", +[](id, SEL) {});
    for (const char* s : {"setAnimationDuration:", "setAnimationDelay:", "setAnimationRepeatCount:"}) defc(V, s, +[](id, SEL, double) {});
    for (const char* s : {"setAnimationCurve:", "setAnimationTransition:forView:cache:", "setAnimationBeginsFromCurrentState:", "setAnimationRepeatAutoreverses:"})
        defc(V, s, +[](id, SEL, long) {});
    defc(V, "setAnimationDelegate:", +[](id, SEL, id) {});
    defc(V, "setAnimationDidStopSelector:", +[](id, SEL, SEL) {});
    defc(V, "setAnimationWillStartSelector:", +[](id, SEL, SEL) {});
    defc(V, "animateWithDuration:animations:", +[](id, SEL, double, id anim) { if (anim) reinterpret_cast<void (*)(id)>(block_invoke_ptr(anim))(anim); });
    auto anim_completion = +[](id, SEL, double d, id anim, id completion) {
        if (anim) reinterpret_cast<void (*)(id)>(block_invoke_ptr(anim))(anim);
        if (completion) {
            id c = block_copy(completion);
            post_main([c] { reinterpret_cast<void (*)(id, bool)>(block_invoke_ptr(c))(c, true); block_release(c); }, std::min(d, 1.0));
        }
    };
    defc(V, "animateWithDuration:animations:completion:", anim_completion);
    defc(V, "animateWithDuration:delay:options:animations:completion:", +[](id self, SEL, double d, double, NSUInteger, id anim, id completion) {
        reinterpret_cast<void (*)(id, SEL, double, id, id)>(lookup(self, sel("animateWithDuration:animations:completion:")))(self, nullptr, d, anim, completion);
    });
    defc(V, "animateWithDuration:delay:usingSpringWithDamping:initialSpringVelocity:options:animations:completion:",
         +[](id self, SEL, double d, double, double, double, NSUInteger, id anim, id completion) {
             reinterpret_cast<void (*)(id, SEL, double, id, id)>(lookup(self, sel("animateWithDuration:animations:completion:")))(self, nullptr, d, anim, completion);
         });
    defc(V, "transitionWithView:duration:options:animations:completion:", +[](id self, SEL, id, double d, NSUInteger, id anim, id completion) {
        reinterpret_cast<void (*)(id, SEL, double, id, id)>(lookup(self, sel("animateWithDuration:animations:completion:")))(self, nullptr, d, anim, completion);
    });
    defc(V, "performWithoutAnimation:", +[](id, SEL, id b) { if (b) reinterpret_cast<void (*)(id)>(block_invoke_ptr(b))(b); });

    def(V, "init", +[](id self, SEL) -> id { return send(self, "initWithFrame:", CGRect{{0, 0}, {0, 0}}); });
    def(V, "initWithFrame:", +[](id self, SEL, CGRect r) -> id { vx(self); view_set_frame(self, r); return self; });
    def(V, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        ViewExt* e = vx(self);
        CGRect b = coder_rect(coder, "UIBounds");
        id c = send(coder, "decodeObjectForKey:", str("UICenter"));
        e->bounds = b;
        e->center = is_string(c) ? parse_point_string(utf8(c)) : CGPoint{b.size.width / 2, b.size.height / 2};
        e->multitouch = send<bool>(coder, "decodeBoolForKey:", str("UIMultipleTouchEnabled"));
        e->hidden = send<bool>(coder, "decodeBoolForKey:", str("UIHidden"));
        e->interaction = !send<bool>(coder, "decodeBoolForKey:", str("UIUserInteractionDisabled"));
        e->tag = send<long>(coder, "decodeIntegerForKey:", str("UITag"));
        if (send<bool>(coder, "containsValueForKey:", str("UIAlpha"))) e->alpha = send<double>(coder, "decodeDoubleForKey:", str("UIAlpha"));
        e->clips = send<bool>(coder, "decodeBoolForKey:", str("UIClipsToBounds"));
        e->autoresize = static_cast<NSUInteger>(send<long>(coder, "decodeIntegerForKey:", str("UIAutoresizingMask")));
        id bg = send(coder, "decodeObjectForKey:", str("UIBackgroundColor"));
        if (bg) e->background = retain(bg);
        id subs = send(coder, "decodeObjectForKey:", str("UISubviews"));
        for (id sv : arr_items(subs)) add_subview(self, sv);
        return self;
    });
    def(V, "frame", +[](id self, SEL) -> CGRect { ViewExt* e = vx(self); return e ? view_frame(e) : CGRect{}; });
    def(V, "setFrame:", +[](id self, SEL, CGRect r) {
        ViewExt* e = vx(self);
        CGSize old = e->bounds.size;
        view_set_frame(self, r);
        if (old.width != r.size.width || old.height != r.size.height) send<void>(self, "layoutSubviews");
    });
    def(V, "bounds", +[](id self, SEL) -> CGRect { ViewExt* e = vx(self); return e ? e->bounds : CGRect{}; });
    def(V, "setBounds:", +[](id self, SEL, CGRect r) { ViewExt* e = vx(self); e->bounds = r; if (e->layer) lx(e->layer)->bounds = r; });
    def(V, "center", +[](id self, SEL) -> CGPoint { return vx(self)->center; });
    def(V, "setCenter:", +[](id self, SEL, CGPoint p) { ViewExt* e = vx(self); e->center = p; if (e->layer) lx(e->layer)->position = p; });
    def(V, "transform", +[](id self, SEL) -> CGAffineTransform { return vx(self)->transform; });
    def(V, "setTransform:", +[](id self, SEL, CGAffineTransform t) { vx(self)->transform = t; });
    def(V, "alpha", +[](id self, SEL) -> double { return vx(self)->alpha; });
    def(V, "setAlpha:", +[](id self, SEL, double a) { vx(self)->alpha = a; });
    def(V, "isHidden", +[](id self, SEL) -> bool { return vx(self)->hidden; });
    def(V, "hidden", +[](id self, SEL) -> bool { return vx(self)->hidden; });
    def(V, "setHidden:", +[](id self, SEL, bool h) { vx(self)->hidden = h; });
    def(V, "isUserInteractionEnabled", +[](id self, SEL) -> bool { return vx(self)->interaction; });
    def(V, "userInteractionEnabled", +[](id self, SEL) -> bool { return vx(self)->interaction; });
    def(V, "setUserInteractionEnabled:", +[](id self, SEL, bool b) { vx(self)->interaction = b; });
    def(V, "isMultipleTouchEnabled", +[](id self, SEL) -> bool { return vx(self)->multitouch; });
    def(V, "setMultipleTouchEnabled:", +[](id self, SEL, bool b) { vx(self)->multitouch = b; });
    def(V, "isExclusiveTouch", +[](id self, SEL) -> bool { return vx(self)->exclusive; });
    def(V, "setExclusiveTouch:", +[](id self, SEL, bool b) { vx(self)->exclusive = b; });
    def(V, "isOpaque", +[](id self, SEL) -> bool { return vx(self)->opaque; });
    def(V, "setOpaque:", +[](id self, SEL, bool b) { vx(self)->opaque = b; });
    def(V, "clipsToBounds", +[](id self, SEL) -> bool { return vx(self)->clips; });
    def(V, "setClipsToBounds:", +[](id self, SEL, bool b) { vx(self)->clips = b; });
    def(V, "tag", +[](id self, SEL) -> long { return vx(self)->tag; });
    def(V, "setTag:", +[](id self, SEL, long t) { vx(self)->tag = t; });
    def(V, "contentMode", +[](id self, SEL) -> long { return vx(self)->content_mode; });
    def(V, "setContentMode:", +[](id self, SEL, long m) { vx(self)->content_mode = m; });
    def(V, "autoresizingMask", +[](id self, SEL) -> NSUInteger { return vx(self)->autoresize; });
    def(V, "setAutoresizingMask:", +[](id self, SEL, NSUInteger m) { vx(self)->autoresize = m; });
    def(V, "setAutoresizesSubviews:", +[](id, SEL, bool) {});
    def(V, "autoresizesSubviews", +[](id, SEL) -> bool { return true; });
    def(V, "contentScaleFactor", +[](id self, SEL) -> double { return vx(self)->content_scale; });
    def(V, "setContentScaleFactor:", +[](id self, SEL, double s) { ViewExt* e = vx(self); e->content_scale = s; if (e->layer) lx(e->layer)->scale = s; });
    def(V, "backgroundColor", +[](id self, SEL) -> id { return vx(self)->background; });
    def(V, "setBackgroundColor:", +[](id self, SEL, id c) { ViewExt* e = vx(self); id o = e->background; e->background = retain(c); release(o); });
    def(V, "setClearsContextBeforeDrawing:", +[](id, SEL, bool) {});
    def(V, "setTintColor:", +[](id, SEL, id) {});
    def(V, "tintColor", +[](id, SEL) -> id { return color(0, 0.48, 1, 1); });
    def(V, "layer", +[](id self, SEL) -> id { return view_layer(self); });
    def(V, "superview", +[](id self, SEL) -> id { return vx(self)->superview; });
    def(V, "subviews", +[](id self, SEL) -> id { return arr(vx(self)->subviews); });
    def(V, "window", +[](id self, SEL) -> id { return view_window(self); });
    def(V, "addSubview:", +[](id self, SEL, id v) { add_subview(self, v); });
    def(V, "insertSubview:atIndex:", +[](id self, SEL, id v, long i) { add_subview(self, v, i); });
    def(V, "insertSubview:aboveSubview:", +[](id self, SEL, id v, id other) {
        auto& s = vx(self)->subviews; auto it = std::find(s.begin(), s.end(), other);
        add_subview(self, v, it == s.end() ? -1 : static_cast<long>(it - s.begin()) + 1);
    });
    def(V, "insertSubview:belowSubview:", +[](id self, SEL, id v, id other) {
        auto& s = vx(self)->subviews; auto it = std::find(s.begin(), s.end(), other);
        add_subview(self, v, it == s.end() ? 0 : static_cast<long>(it - s.begin()));
    });
    def(V, "removeFromSuperview", +[](id self, SEL) { remove_from_superview(self); });
    def(V, "bringSubviewToFront:", +[](id self, SEL, id v) {
        auto& s = vx(self)->subviews; auto it = std::find(s.begin(), s.end(), v);
        if (it != s.end()) { s.erase(it); s.push_back(v); }
    });
    def(V, "sendSubviewToBack:", +[](id self, SEL, id v) {
        auto& s = vx(self)->subviews; auto it = std::find(s.begin(), s.end(), v);
        if (it != s.end()) { s.erase(it); s.insert(s.begin(), v); }
    });
    def(V, "exchangeSubviewAtIndex:withSubviewAtIndex:", +[](id self, SEL, long a, long b) {
        auto& s = vx(self)->subviews;
        if (a >= 0 && b >= 0 && static_cast<size_t>(a) < s.size() && static_cast<size_t>(b) < s.size()) std::swap(s[a], s[b]);
    });
    def(V, "isDescendantOfView:", +[](id self, SEL, id v) -> bool { for (id x = self; x; x = vx(x)->superview) if (x == v) return true; return false; });
    def(V, "viewWithTag:", +[](id self, SEL, long tag) -> id {
        std::vector<id> q = {self};
        while (!q.empty()) { id v = q.front(); q.erase(q.begin()); if (vx(v)->tag == tag) return v; for (id c : vx(v)->subviews) q.push_back(c); }
        return nullptr;
    });
    def(V, "nextResponder", +[](id self, SEL) -> id { ViewExt* e = vx(self); return e->controller ? e->controller : e->superview; });
    def(V, "hitTest:withEvent:", +[](id self, SEL, CGPoint p, id) -> id { return hit_test(self, convert_from_view(self, p)); });
    def(V, "pointInside:withEvent:", +[](id self, SEL, CGPoint p, id) -> bool {
        CGRect b = vx(self)->bounds;
        return p.x >= b.origin.x && p.y >= b.origin.y && p.x < b.origin.x + b.size.width && p.y < b.origin.y + b.size.height;
    });
    def(V, "convertPoint:toView:", +[](id self, SEL, CGPoint p, id v) -> CGPoint { CGPoint w = convert_from_view(self, p); return v ? convert_to_view(v, w) : w; });
    def(V, "convertPoint:fromView:", +[](id self, SEL, CGPoint p, id v) -> CGPoint { CGPoint w = v ? convert_from_view(v, p) : p; return convert_to_view(self, w); });
    def(V, "convertRect:toView:", +[](id self, SEL, CGRect r, id v) -> CGRect {
        CGPoint w = convert_from_view(self, r.origin); CGPoint o = v ? convert_to_view(v, w) : w; return {o, r.size};
    });
    def(V, "convertRect:fromView:", +[](id self, SEL, CGRect r, id v) -> CGRect {
        CGPoint w = v ? convert_from_view(v, r.origin) : r.origin; return {convert_to_view(self, w), r.size};
    });
    for (const char* s : {"setNeedsLayout", "layoutIfNeeded", "layoutSubviews", "didMoveToSuperview", "didMoveToWindow", "sizeToFit",
                          "setNeedsUpdateConstraints", "updateConstraintsIfNeeded", "removeConstraints:", "setTranslatesAutoresizingMaskIntoConstraints:"})
        def(V, s, +[](id, SEL) {});
    // A repaint request invalidates the cached drawRect: pixels; the compositor rebuilds them on the next frame.
    def(V, "setNeedsDisplay", +[](id self, SEL) { vx(self)->dirty++; });
    def(V, "setNeedsDisplayInRect:", +[](id self, SEL, CGRect) { vx(self)->dirty++; });
    def(V, "setContentMode:", +[](id self, SEL, long m) { ViewExt* e = vx(self); e->content_mode = m; e->dirty++; });
    def(V, "drawRect:", +[](id, SEL, CGRect) {});
    // The base implementation is a no-op, so any IMP that differs belongs to a view that paints itself.
    g_base_draw_rect = lookup_noforward(cls_obj(C_UIView), sel("drawRect:"));
    def(V, "willMoveToSuperview:", +[](id, SEL, id) {});
    def(V, "willMoveToWindow:", +[](id, SEL, id) {});
    def(V, "didAddSubview:", +[](id, SEL, id) {});
    def(V, "willRemoveSubview:", +[](id, SEL, id) {});
    def(V, "sizeThatFits:", +[](id self, SEL, CGSize) -> CGSize { return vx(self)->bounds.size; });
    def(V, "intrinsicContentSize", +[](id, SEL) -> CGSize { return {-1, -1}; });
    def(V, "endEditing:", +[](id, SEL, bool) -> bool { return true; });
    def(V, "addGestureRecognizer:", +[](id self, SEL, id g) { ext_diag("addGesture", self, g, "ViewExt"); vx(self)->recognizers.push_back(retain(g)); ext_get<GRExt>(g)->view = self; });
    def(V, "removeGestureRecognizer:", +[](id self, SEL, id g) {
        auto& r = vx(self)->recognizers; auto it = std::find(r.begin(), r.end(), g);
        if (it != r.end()) { r.erase(it); release(g); }
    });
    def(V, "gestureRecognizers", +[](id self, SEL) -> id { return arr(vx(self)->recognizers); });
    def(V, "safeAreaInsets", +[](id, SEL) -> CGRect { return {{0, 0}, {0, 0}}; });
    def(V, "layoutMargins", +[](id, SEL) -> CGRect { return {{8, 8}, {8, 8}}; });
    def(V, "addConstraint:", +[](id, SEL, id) {});
    def(V, "addConstraints:", +[](id, SEL, id) {});

    // Auto Layout: anchors, constraints and activation. The layout engine itself is the GLES compositor's frame
    // placement, so constraints only record their data (and keep the objects alive for inspection).
    Class LA = def_class("NSLayoutAnchor", "NSObject");
    g_AL_X = def_class("NSLayoutXAxisAnchor", "NSLayoutAnchor");
    g_AL_Y = def_class("NSLayoutYAxisAnchor", "NSLayoutAnchor");
    g_AL_D = def_class("NSLayoutDimension", "NSLayoutAnchor");
    Class LC = def_class("NSLayoutConstraint", "NSObject");
    Class LG = def_class("UILayoutGuide", "NSObject");
    g_AL_C = LC;
#define ANCHOR(sel, attr, cls) def(V, sel, +[](id self, SEL) -> id { return al_make_anchor(cls, self, attr); });
    ANCHOR("leadingAnchor", 1, g_AL_X)
    ANCHOR("trailingAnchor", 2, g_AL_X)
    ANCHOR("leftAnchor", 3, g_AL_X)
    ANCHOR("rightAnchor", 4, g_AL_X)
    ANCHOR("topAnchor", 5, g_AL_Y)
    ANCHOR("bottomAnchor", 6, g_AL_Y)
    ANCHOR("widthAnchor", 7, g_AL_D)
    ANCHOR("heightAnchor", 8, g_AL_D)
    ANCHOR("centerXAnchor", 9, g_AL_X)
    ANCHOR("centerYAnchor", 10, g_AL_Y)
    ANCHOR("firstBaselineAnchor", 11, g_AL_Y)
    ANCHOR("lastBaselineAnchor", 12, g_AL_Y)
#undef ANCHOR
    def(LG, "leadingAnchor", +[](id self, SEL) -> id { return al_make_anchor(g_AL_X, self, 1); });
    def(LG, "trailingAnchor", +[](id self, SEL) -> id { return al_make_anchor(g_AL_X, self, 2); });
    def(LG, "topAnchor", +[](id self, SEL) -> id { return al_make_anchor(g_AL_Y, self, 5); });
    def(LG, "bottomAnchor", +[](id self, SEL) -> id { return al_make_anchor(g_AL_Y, self, 6); });
    def(LG, "widthAnchor", +[](id self, SEL) -> id { return al_make_anchor(g_AL_D, self, 7); });
    def(LG, "heightAnchor", +[](id self, SEL) -> id { return al_make_anchor(g_AL_D, self, 8); });
    defc(LC, "activateConstraints:", +[](id, SEL, id) {});
    defc(LC, "deactivateConstraints:", +[](id, SEL, id) {});
    def(LA, "constraintEqualToAnchor:", +[](id self, SEL, id other) -> id { return al_make_constraint(self, other, 0, 0); });
    def(LA, "constraintGreaterThanOrEqualToAnchor:", +[](id self, SEL, id other) -> id { return al_make_constraint(self, other, 0, 1); });
    def(LA, "constraintLessThanOrEqualToAnchor:", +[](id self, SEL, id other) -> id { return al_make_constraint(self, other, 0, -1); });
    def(LA, "constraintEqualToAnchor:constant:", +[](id self, SEL, id other, double k) -> id { return al_make_constraint(self, other, k, 0); });
    def(LA, "constraintGreaterThanOrEqualToAnchor:constant:", +[](id self, SEL, id other, double k) -> id { return al_make_constraint(self, other, k, 1); });
    def(LA, "constraintLessThanOrEqualToAnchor:constant:", +[](id self, SEL, id other, double k) -> id { return al_make_constraint(self, other, k, -1); });
    def(LA, "constraintEqualToAnchor:multiplier:", +[](id self, SEL, id other, double m) -> id { return al_make_constraint(self, other, 0, 0, m); });
    def(LA, "constraintEqualToAnchor:multiplier:constant:", +[](id self, SEL, id other, double m, double k) -> id { return al_make_constraint(self, other, k, 0, m); });
    def(g_AL_D, "constraintEqualToConstant:", +[](id self, SEL, double k) -> id { return al_make_constraint(self, nullptr, k, 0); });
    def(g_AL_D, "constraintGreaterThanOrEqualToConstant:", +[](id self, SEL, double k) -> id { return al_make_constraint(self, nullptr, k, 1); });
    def(g_AL_D, "constraintLessThanOrEqualToConstant:", +[](id self, SEL, double k) -> id { return al_make_constraint(self, nullptr, k, -1); });
    def(LC, "setActive:", +[](id, SEL, bool) {});
    def(LC, "isActive", +[](id, SEL) -> bool { return true; });
    def(LC, "firstAnchor", +[](id self, SEL) -> id { return (*g_al)[self].first; });
    def(LC, "secondAnchor", +[](id self, SEL) -> id { return (*g_al)[self].second; });
    def(LC, "firstItem", +[](id self, SEL) -> id {
        id a = (*g_al)[self].first;
        return a && (*g_al)[a].owner ? (*g_al)[a].owner : a;
    });
    def(LC, "secondItem", +[](id self, SEL) -> id {
        id a = (*g_al)[self].second;
        return a && (*g_al)[a].owner ? (*g_al)[a].owner : a;
    });
    def(LC, "firstAttribute", +[](id self, SEL) -> long { id a = (*g_al)[self].first; return a ? (*g_al)[a].attr : 0; });
    def(LC, "secondAttribute", +[](id self, SEL) -> long { id a = (*g_al)[self].second; return a ? (*g_al)[a].attr : 0; });
    def(LC, "relation", +[](id self, SEL) -> long { return (*g_al)[self].rel; });
    def(LC, "constant", +[](id self, SEL) -> double { return (*g_al)[self].constant; });
    def(LC, "multiplier", +[](id, SEL) -> double { return 1.0; });
    def(LC, "setConstant:", +[](id self, SEL, double k) { (*g_al)[self].constant = k; });
    def(LC, "priority", +[](id, SEL) -> double { return 1000.0; });
    def(LC, "setPriority:", +[](id, SEL, double) {});
    def(LC, "identifier", +[](id, SEL) -> id { return nullptr; });
    def(LC, "setIdentifier:", +[](id, SEL, id) {});
    def(V, "setAccessibilityLabel:", +[](id, SEL, id) {});
    def(V, "setIsAccessibilityElement:", +[](id, SEL, bool) {});
    def(V, "snapshotViewAfterScreenUpdates:", +[](id, SEL, bool) -> id { return nullptr; });
    def(V, "drawViewHierarchyInRect:afterScreenUpdates:", +[](id, SEL, CGRect, bool) -> bool { return false; });
    // properties of controls built on UIView (labels, buttons, image views, text fields ...)
    auto prop_get = +[](id self, SEL cmd) -> id { auto& p = vx(self)->props; auto it = p.find(cmd); return it == p.end() ? nullptr : it->second; };
    auto prop_set = +[](id self, SEL cmd, id v) {
        std::string s = cmd;   // setFoo: -> foo
        std::string key = std::string(1, static_cast<char>(tolower(s[3]))) + s.substr(4, s.size() - 5);
        auto& p = vx(self)->props;
        id c = is_string(v) ? send(v, "copy") : retain(v);
        id old = p.count(key) ? p[key] : nullptr;
        p[key] = c;
        release(old);
    };
    (void)prop_get;
    (void)prop_set;
}

static id prop(id view, const char* key) { auto& p = vx(view)->props; auto it = p.find(key); return it == p.end() ? nullptr : it->second; }
static void set_prop(id view, const char* key, id v) {
    auto& p = vx(view)->props;
    id c = is_string(v) ? send(v, "copy") : retain(v);
    id old = p.count(key) ? p[key] : nullptr;
    p[key] = c;
    release(old);
}

// UIBezierPath's drawing style, kept beside the object: its one Ext slot holds the path geometry itself.
struct BPState { id fill = nullptr, stroke = nullptr; double lw = 1; };
static std::mutex g_bp_mu;
static std::unordered_map<id, BPState> g_bp_map;
static BPState& bps(id p) {
    std::lock_guard<std::mutex> l(g_bp_mu);
    return g_bp_map[p];
}

#define PROP_OBJ(CLS, GET, SET)                                                                     \
    def(CLS, GET, +[](id self, SEL) -> id { return prop(self, GET); });                             \
    def(CLS, SET, +[](id self, SEL, id v) { set_prop(self, GET, v); });
#define PROP_NOP_LONG(CLS, SET) def(CLS, SET, +[](id, SEL, long) {});

// ---------------------------------------------------------------------------------------------------------------
// UITableView rows
// ---------------------------------------------------------------------------------------------------------------
// A table's content comes from its data source. A list that built no cells would leave an app's screens blank and
// untappable, so the rows are materialised as the table's subviews and rebuilt whenever the table is reloaded.
static void table_reload(id tv) {
    id ds = prop(tv, "dataSource");
    if (id old = prop(tv, "#cells")) for (id c : arr_items(old)) remove_from_superview(c);
    id cells = send_cls(class_named("NSMutableArray"), "array");
    id paths = send_cls(class_named("NSMutableArray"), "array");
    double width = vx(tv)->bounds.size.width;
    double y = vx(tv)->bounds.origin.y;
    double rowh = 44;
    if (id n = prop(tv, "#rowh")) rowh = num_dval(n);
    long sections = 1;
    if (ds && responds(ds, sel("numberOfSectionsInTableView:"))) sections = send<long>(ds, "numberOfSectionsInTableView:", tv);
    for (long s = 0; s < sections; ++s) {
        if (ds && responds(ds, sel("tableView:viewForHeaderInSection:"))) {
            id h = send(ds, "tableView:viewForHeaderInSection:", num_i(s));
            if (h) {
                double hh = 28;
                if (responds(ds, sel("tableView:heightForHeaderInSection:"))) hh = send<double>(ds, "tableView:heightForHeaderInSection:", num_i(s));
                view_set_frame(h, {{0, y}, {width, hh}});
                if (vx(h)->superview != tv) add_subview(tv, h, -1);
                y += hh;
            }
        }
        long rows = ds && responds(ds, sel("tableView:numberOfRowsInSection:")) ? send<long>(ds, "tableView:numberOfRowsInSection:", num_i(s)) : 0;
        for (long r = 0; r < rows; ++r) {
            id ip = send_cls(class_named("NSIndexPath"), "indexPathForRow:inSection:", r, s);
            double h = rowh;
            if (ds && responds(ds, sel("tableView:heightForRowAtIndexPath:"))) h = send<double>(ds, "tableView:heightForRowAtIndexPath:", ip);
            id cell = ds && responds(ds, sel("tableView:cellForRowAtIndexPath:")) ? send(ds, "tableView:cellForRowAtIndexPath:", ip) : nullptr;
            if (!cell) continue;
            view_set_frame(cell, {{0, y}, {width, h}});
            if (vx(cell)->superview != tv) add_subview(tv, cell, -1);
            send<void>(cells, "addObject:", cell);
            send<void>(paths, "addObject:", ip);
            y += h;
        }
    }
    set_prop(tv, "#cells", cells);
    set_prop(tv, "#paths", paths);
    set_prop(tv, "#dirty", nullptr);
}
static void table_mark_dirty(id tv) { set_prop(tv, "#dirty", num_i(1)); }
static void table_sweep(id v, int depth) {
    if (!v || depth > 32) return;
    if (is_kind(v, "UITableView") && prop(v, "#dirty")) table_reload(v);
    std::vector<id> kids = vx(v) ? vx(v)->subviews : std::vector<id>();   // reloading added subviews
    for (id k : kids) table_sweep(k, depth + 1);
}
// A tap on a row selects it, which is how most screens of a list-driven app open.
static void table_touch_ended(id touched) {
    for (id v = touched; v; v = vx(v) ? vx(v)->superview : nullptr) {
        id table = vx(v)->superview;
        if (!table || !is_kind(table, "UITableView")) continue;
        auto cells = arr_items(prop(table, "#cells"));
        auto paths = arr_items(prop(table, "#paths"));
        for (size_t i = 0; i < cells.size() && i < paths.size(); ++i) {
            if (cells[i] != v) continue;
            id del = prop(table, "delegate");
            if (!del) del = prop(table, "dataSource");
            if (del && responds(del, sel("tableView:didSelectRowAtIndexPath:")))
                send<void>(del, "tableView:didSelectRowAtIndexPath:", table, paths[i]);
            return;
        }
    }
}

static void define_controls() {
    Class CTL = def_class("UIControl", "UIView");
    C_UIControl = CTL;
    struct Action { id target; SEL action; NSUInteger mask; };
    def(CTL, "addTarget:action:forControlEvents:", +[](id self, SEL, id target, SEL action, NSUInteger mask) {
        (void)target; (void)action; (void)mask;
        set_prop(self, "#hasTargets", num_b(true));
    });
    def(CTL, "removeTarget:action:forControlEvents:", +[](id, SEL, id, SEL, NSUInteger) {});
    def(CTL, "allTargets", +[](id, SEL) -> id { return send_cls(class_named("NSSet"), "set"); });
    def(CTL, "isEnabled", +[](id, SEL) -> bool { return true; });
    def(CTL, "setEnabled:", +[](id, SEL, bool) {});
    def(CTL, "isSelected", +[](id, SEL) -> bool { return false; });
    def(CTL, "setSelected:", +[](id, SEL, bool) {});
    def(CTL, "isHighlighted", +[](id, SEL) -> bool { return false; });
    def(CTL, "setHighlighted:", +[](id, SEL, bool) {});
    def(CTL, "sendActionsForControlEvents:", +[](id, SEL, NSUInteger) {});
    PROP_NOP_LONG(CTL, "setContentHorizontalAlignment:")
    PROP_NOP_LONG(CTL, "setContentVerticalAlignment:")

    Class L = def_class("UILabel", "UIView");
    PROP_OBJ(L, "text", "setText:")
    PROP_OBJ(L, "font", "setFont:")
    PROP_OBJ(L, "textColor", "setTextColor:")
    PROP_OBJ(L, "shadowColor", "setShadowColor:")
    PROP_OBJ(L, "highlightedTextColor", "setHighlightedTextColor:")
    PROP_OBJ(L, "attributedText", "setAttributedText:")
    def(L, "setTextAlignment:", +[](id self, SEL, long a) { vx(self)->text_align = a; });
    PROP_NOP_LONG(L, "setLineBreakMode:")
    def(L, "setNumberOfLines:", +[](id self, SEL, long n) { vx(self)->num_lines = n; });
    PROP_NOP_LONG(L, "setAdjustsFontSizeToFitWidth:")
    PROP_NOP_LONG(L, "setBaselineAdjustment:")
    def(L, "setMinimumFontSize:", +[](id, SEL, double) {});
    def(L, "setMinimumScaleFactor:", +[](id, SEL, double) {});
    def(L, "setShadowOffset:", +[](id, SEL, CGSize) {});
    def(L, "shadowOffset", +[](id, SEL) -> CGSize { return {0, -1}; });
    def(L, "textAlignment", +[](id self, SEL) -> long { return vx(self)->text_align; });
    def(L, "lineBreakMode", +[](id, SEL) -> long { return 4; });
    def(L, "numberOfLines", +[](id self, SEL) -> long { return vx(self)->num_lines; });
    def(L, "setHighlighted:", +[](id, SEL, bool) {});
    def(L, "isHighlighted", +[](id, SEL) -> bool { return false; });
    def(L, "setEnabled:", +[](id, SEL, bool) {});
    def(L, "sizeThatFits:", +[](id self, SEL, CGSize max) -> CGSize { return text_size(prop(self, "text"), prop(self, "font"), max.width); });
    def(L, "drawTextInRect:", +[](id, SEL, CGRect) {});
    def(L, "textRectForBounds:limitedToNumberOfLines:", +[](id self, SEL, CGRect b, long) -> CGRect { return {b.origin, text_size(prop(self, "text"), prop(self, "font"), b.size.width)}; });

    Class IV = def_class("UIImageView", "UIView");
    def(IV, "initWithImage:", +[](id self, SEL, id img) -> id {
        CGSize s = img ? send<CGSize>(img, "size") : CGSize{0, 0};
        send(self, "initWithFrame:", CGRect{{0, 0}, s});
        set_prop(self, "image", img);
        if (getenv("LOADER_TRACE_MSG")) log("UIImageView initWithImage: self=%p img=%p -> %p", static_cast<void*>(self), static_cast<void*>(img), static_cast<void*>(self));
        return self;
    });
    PROP_OBJ(IV, "image", "setImage:")
    PROP_OBJ(IV, "highlightedImage", "setHighlightedImage:")
    PROP_OBJ(IV, "animationImages", "setAnimationImages:")
    def(IV, "setAnimationDuration:", +[](id, SEL, double) {});
    PROP_NOP_LONG(IV, "setAnimationRepeatCount:")
    def(IV, "startAnimating", +[](id, SEL) {});
    def(IV, "stopAnimating", +[](id, SEL) {});
    def(IV, "isAnimating", +[](id, SEL) -> bool { return false; });

    Class B = def_class("UIButton", "UIControl");
    defc(B, "buttonWithType:", +[](id self, SEL, long) -> id { return autorelease(send(send(self, "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); });
    def(B, "setTitle:forState:", +[](id self, SEL, id t, NSUInteger) { set_prop(self, "title", t); });
    def(B, "titleForState:", +[](id self, SEL, NSUInteger) -> id { return prop(self, "title"); });
    def(B, "currentTitle", +[](id self, SEL) -> id { return prop(self, "title"); });
    def(B, "setImage:forState:", +[](id self, SEL, id i, NSUInteger) { set_prop(self, "image", i); });
    def(B, "imageForState:", +[](id self, SEL, NSUInteger) -> id { return prop(self, "image"); });
    def(B, "setBackgroundImage:forState:", +[](id self, SEL, id i, NSUInteger) { set_prop(self, "backgroundImage", i); });
    def(B, "backgroundImageForState:", +[](id self, SEL, NSUInteger) -> id { return prop(self, "backgroundImage"); });
    def(B, "setTitleColor:forState:", +[](id self, SEL, id c, NSUInteger) { set_prop(self, "titleColor", c); });
    def(B, "titleColorForState:", +[](id self, SEL, NSUInteger) -> id { return prop(self, "titleColor"); });
    def(B, "setTitleShadowColor:forState:", +[](id, SEL, id, NSUInteger) {});
    def(B, "setAttributedTitle:forState:", +[](id, SEL, id, NSUInteger) {});
    def(B, "titleLabel", +[](id self, SEL) -> id {
        id l = prop(self, "#titleLabel");
        if (!l) { l = autorelease(send(send_cls(class_named("UILabel"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); set_prop(self, "#titleLabel", l); }
        return l;
    });
    def(B, "imageView", +[](id self, SEL) -> id {
        id l = prop(self, "#imageView");
        if (!l) { l = autorelease(send(send_cls(class_named("UIImageView"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); set_prop(self, "#imageView", l); }
        return l;
    });
    def(B, "setShowsTouchWhenHighlighted:", +[](id, SEL, bool) {});
    def(B, "setAdjustsImageWhenHighlighted:", +[](id, SEL, bool) {});
    def(B, "setContentEdgeInsets:", +[](id, SEL, CGRect) {});
    def(B, "setTitleEdgeInsets:", +[](id, SEL, CGRect) {});
    def(B, "setImageEdgeInsets:", +[](id, SEL, CGRect) {});

    Class TF = def_class("UITextField", "UIControl");
    PROP_OBJ(TF, "text", "setText:")
    PROP_OBJ(TF, "placeholder", "setPlaceholder:")
    PROP_OBJ(TF, "font", "setFont:")
    PROP_OBJ(TF, "textColor", "setTextColor:")
    PROP_OBJ(TF, "delegate", "setDelegate:")
    PROP_OBJ(TF, "inputAccessoryView", "setInputAccessoryView:")
    for (const char* s : {"setBorderStyle:", "setKeyboardType:", "setReturnKeyType:", "setAutocorrectionType:", "setAutocapitalizationType:",
                          "setClearButtonMode:", "setTextAlignment:", "setEnablesReturnKeyAutomatically:", "setClearsOnBeginEditing:", "setSecureTextEntry:",
                          "setKeyboardAppearance:", "setSpellCheckingType:", "setAdjustsFontSizeToFitWidth:"})
        def(TF, s, +[](id, SEL, long) {});
    def(TF, "becomeFirstResponder", +[](id self, SEL) -> bool { log("UITextField becomeFirstResponder (no on-screen keyboard)"); (void)self; return true; });
    def(TF, "resignFirstResponder", +[](id, SEL) -> bool { return true; });
    def(TF, "isFirstResponder", +[](id, SEL) -> bool { return false; });
    def(TF, "isEditing", +[](id, SEL) -> bool { return false; });

    Class TV = def_class("UITextView", "UIView");
    PROP_OBJ(TV, "text", "setText:")
    PROP_OBJ(TV, "font", "setFont:")
    PROP_OBJ(TV, "delegate", "setDelegate:")
    for (const char* s : {"setEditable:", "setScrollEnabled:", "setTextAlignment:", "setDataDetectorTypes:", "setSelectable:"}) def(TV, s, +[](id, SEL, long) {});

    Class SV = def_class("UIScrollView", "UIView");
    PROP_OBJ(SV, "delegate", "setDelegate:")
    for (const char* s : {"setScrollEnabled:", "setPagingEnabled:", "setShowsHorizontalScrollIndicator:", "setShowsVerticalScrollIndicator:", "setBounces:",
                          "setScrollsToTop:", "setDelaysContentTouches:", "setAlwaysBounceVertical:", "setDecelerationRate:", "setIndicatorStyle:"})
        def(SV, s, +[](id, SEL, long) {});
    def(SV, "setContentSize:", +[](id, SEL, CGSize) {});
    def(SV, "contentSize", +[](id, SEL) -> CGSize { return {0, 0}; });
    def(SV, "setContentOffset:", +[](id, SEL, CGPoint) {});
    def(SV, "setContentOffset:animated:", +[](id, SEL, CGPoint, bool) {});
    def(SV, "contentOffset", +[](id, SEL) -> CGPoint { return {0, 0}; });
    def(SV, "setContentInset:", +[](id, SEL, CGRect) {});
    def(SV, "scrollRectToVisible:animated:", +[](id, SEL, CGRect, bool) {});
    def(SV, "flashScrollIndicators", +[](id, SEL) {});

    Class TBV = def_class("UITableView", "UIScrollView");
    def(TBV, "initWithFrame:style:", +[](id self, SEL, CGRect r, long) -> id { return send(self, "initWithFrame:", r); });
    def(TBV, "dataSource", +[](id self, SEL) -> id { return prop(self, "dataSource"); });
    def(TBV, "setDataSource:", +[](id self, SEL, id v) { set_prop(self, "dataSource", v); table_mark_dirty(self); });
    def(TBV, "rowHeight", +[](id self, SEL) -> double { id n = prop(self, "#rowh"); return n ? num_dval(n) : 44; });
    def(TBV, "setRowHeight:", +[](id self, SEL, double h) { set_prop(self, "#rowh", num_d(h)); table_mark_dirty(self); });
    for (const char* s : {"setSeparatorStyle:", "setSeparatorColor:", "setAllowsSelection:", "setSectionHeaderHeight:", "setSectionFooterHeight:",
                          "setEstimatedRowHeight:", "setBackgroundView:", "setTableHeaderView:", "setTableFooterView:", "setEditing:"})
        def(TBV, s, +[](id, SEL, long) {});
    for (const char* s : {"beginUpdates", "endUpdates"}) def(TBV, s, +[](id, SEL) {});
    def(TBV, "reloadData", +[](id self, SEL) { table_mark_dirty(self); });
    PROP_OBJ(TBV, "delegate", "setDelegate:")
    def(TBV, "dequeueReusableCellWithIdentifier:", +[](id, SEL, id) -> id { return nullptr; });
    def(TBV, "visibleCells", +[](id, SEL) -> id { return arr({}); });
    def(TBV, "indexPathForSelectedRow", +[](id, SEL) -> id { return nullptr; });
    def(TBV, "deselectRowAtIndexPath:animated:", +[](id, SEL, id, bool) {});
    def(TBV, "insertRowsAtIndexPaths:withRowAnimation:", +[](id, SEL, id, long) {});
    def(TBV, "deleteRowsAtIndexPaths:withRowAnimation:", +[](id, SEL, id, long) {});
    def(TBV, "reloadRowsAtIndexPaths:withRowAnimation:", +[](id, SEL, id, long) {});
    def(TBV, "cellForRowAtIndexPath:", +[](id, SEL, id) -> id { return nullptr; });
    def(TBV, "scrollToRowAtIndexPath:atScrollPosition:animated:", +[](id, SEL, id, long, bool) {});
    Class CELL = def_class("UITableViewCell", "UIView");
    def(CELL, "initWithStyle:reuseIdentifier:", +[](id self, SEL, long, id) -> id { return send(self, "initWithFrame:", CGRect{{0, 0}, {320, 44}}); });
    def(CELL, "initWithFrame:reuseIdentifier:", +[](id self, SEL, CGRect r, id) -> id { return send(self, "initWithFrame:", r); });
    def(CELL, "contentView", +[](id self, SEL) -> id {
        id v = prop(self, "#content");
        if (!v) { v = autorelease(send(send_cls(C_UIView, "alloc"), "initWithFrame:", send<CGRect>(self, "bounds"))); set_prop(self, "#content", v); add_subview(self, v); }
        return v;
    });
    def(CELL, "textLabel", +[](id self, SEL) -> id {
        id l = prop(self, "#text");
        if (!l) { l = autorelease(send(send_cls(class_named("UILabel"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); set_prop(self, "#text", l); }
        return l;
    });
    def(CELL, "detailTextLabel", +[](id self, SEL) -> id {
        id l = prop(self, "#detail");
        if (!l) { l = autorelease(send(send_cls(class_named("UILabel"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); set_prop(self, "#detail", l); }
        return l;
    });
    def(CELL, "imageView", +[](id self, SEL) -> id {
        id l = prop(self, "#image");
        if (!l) { l = autorelease(send(send_cls(class_named("UIImageView"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); set_prop(self, "#image", l); }
        return l;
    });
    for (const char* s : {"setSelectionStyle:", "setAccessoryType:", "setAccessoryView:", "setSelected:", "setBackgroundView:", "setSelectedBackgroundView:", "setIndentationLevel:"})
        def(CELL, s, +[](id, SEL, long) {});
    def(CELL, "prepareForReuse", +[](id, SEL) {});
    def(CELL, "reuseIdentifier", +[](id, SEL) -> id { return nullptr; });

    Class WV = def_class("UIWebView", "UIView");
    PROP_OBJ(WV, "delegate", "setDelegate:")
    def(WV, "loadRequest:", +[](id self, SEL, id req) { log("UIWebView loadRequest: %s (not displayed)", utf8(send(send(req, "URL"), "absoluteString")).c_str()); (void)self; });
    def(WV, "loadHTMLString:baseURL:", +[](id, SEL, id, id) {});
    def(WV, "loadData:MIMEType:textEncodingName:baseURL:", +[](id, SEL, id, id, id, id) {});
    def(WV, "stringByEvaluatingJavaScriptFromString:", +[](id, SEL, id) -> id { return str(""); });
    def(WV, "stopLoading", +[](id, SEL) {});
    def(WV, "reload", +[](id, SEL) {});
    def(WV, "goBack", +[](id, SEL) {});
    def(WV, "isLoading", +[](id, SEL) -> bool { return false; });
    def(WV, "canGoBack", +[](id, SEL) -> bool { return false; });
    def(WV, "scrollView", +[](id self, SEL) -> id {
        id l = prop(self, "#scroll");
        if (!l) { l = autorelease(send(send_cls(class_named("UIScrollView"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); set_prop(self, "#scroll", l); }
        return l;
    });
    for (const char* s : {"setScalesPageToFit:", "setDataDetectorTypes:", "setAllowsInlineMediaPlayback:", "setMediaPlaybackRequiresUserAction:", "setSuppressesIncrementalRendering:"})
        def(WV, s, +[](id, SEL, long) {});

    Class AI = def_class("UIActivityIndicatorView", "UIView");
    def(AI, "initWithActivityIndicatorStyle:", +[](id self, SEL, long) -> id { return send(self, "initWithFrame:", CGRect{{0, 0}, {20, 20}}); });
    for (const char* s : {"startAnimating", "stopAnimating"}) def(AI, s, +[](id, SEL) {});
    def(AI, "isAnimating", +[](id, SEL) -> bool { return false; });
    for (const char* s : {"setHidesWhenStopped:", "setActivityIndicatorViewStyle:", "setColor:"}) def(AI, s, +[](id, SEL, long) {});

    Class TB = def_class("UIToolbar", "UIView");
    for (const char* s : {"setItems:", "setItems:animated:", "setBarStyle:", "setTintColor:", "setTranslucent:"}) def(TB, s, +[](id, SEL, id) {});
    Class BBI = def_class("UIBarButtonItem", "NSObject");
    def(BBI, "initWithTitle:style:target:action:", +[](id self, SEL, id, long, id, SEL) -> id { return self; });
    def(BBI, "initWithBarButtonSystemItem:target:action:", +[](id self, SEL, long, id, SEL) -> id { return self; });
    def(BBI, "initWithCustomView:", +[](id self, SEL, id) -> id { return self; });
    def(BBI, "setEnabled:", +[](id, SEL, bool) {});
    def_class("UINavigationBar", "UIView");
    Class NI = def_class("UINavigationItem", "NSObject");
    for (const char* s : {"setTitle:", "setRightBarButtonItem:", "setLeftBarButtonItem:", "setTitleView:", "setHidesBackButton:", "setBackBarButtonItem:"})
        def(NI, s, +[](id, SEL, id) {});
    def_class("UIPageControl", "UIControl");
    def_class("UISwitch", "UIControl");
    def_class("UISlider", "UIControl");
    def_class("UISegmentedControl", "UIControl");
    def_class("UIProgressView", "UIView");
    def_class("UIPickerView", "UIView");
    def_class("UIDatePicker", "UIControl");
    def_class("UISearchBar", "UIView");
    def_class("UICollectionView", "UIScrollView");
    def_class("UIVisualEffectView", "UIView");

    Class AV = def_class("UIAlertView", "UIView");
    def(AV, "initWithTitle:message:delegate:cancelButtonTitle:otherButtonTitles:", &app_th_alert_init);
    def(AV, "init", +[](id self, SEL) -> id { ax(self); return send(self, "initWithFrame:", CGRect{{0, 0}, {0, 0}}); });
    def(AV, "show", +[](id self, SEL) { alert_show(self, false); });
    def(AV, "addButtonWithTitle:", +[](id self, SEL, id t) -> long { auto* e = ax(self); e->buttons.push_back(retain(t)); return static_cast<long>(e->buttons.size()) - 1; });
    def(AV, "buttonTitleAtIndex:", +[](id self, SEL, long i) -> id { auto* e = ax(self); return i >= 0 && static_cast<size_t>(i) < e->buttons.size() ? e->buttons[i] : nullptr; });
    def(AV, "numberOfButtons", +[](id self, SEL) -> long { return static_cast<long>(ax(self)->buttons.size()); });
    def(AV, "cancelButtonIndex", +[](id self, SEL) -> long { return ax(self)->cancel; });
    def(AV, "setCancelButtonIndex:", +[](id self, SEL, long i) { ax(self)->cancel = i; });
    def(AV, "firstOtherButtonIndex", +[](id self, SEL) -> long { return ax(self)->cancel == 0 ? 1 : 0; });
    def(AV, "title", +[](id self, SEL) -> id { return ax(self)->title; });
    def(AV, "setTitle:", +[](id self, SEL, id t) { auto* e = ax(self); release(e->title); e->title = retain(t); });
    def(AV, "message", +[](id self, SEL) -> id { return ax(self)->message; });
    def(AV, "setMessage:", +[](id self, SEL, id t) { auto* e = ax(self); release(e->message); e->message = retain(t); });
    def(AV, "delegate", +[](id self, SEL) -> id { return ax(self)->delegate; });
    def(AV, "setDelegate:", +[](id self, SEL, id d) { ax(self)->delegate = d; });
    def(AV, "dismissWithClickedButtonIndex:animated:", +[](id self, SEL, long i, bool) {
        id d = ax(self)->delegate;
        if (responds(d, sel("alertView:didDismissWithButtonIndex:"))) send<void>(d, "alertView:didDismissWithButtonIndex:", self, i);
    });
    def(AV, "setAlertViewStyle:", +[](id, SEL, long) {});
    def(AV, "alertViewStyle", +[](id, SEL) -> long { return 0; });
    def(AV, "textFieldAtIndex:", +[](id self, SEL, long) -> id {
        id t = prop(self, "#field");
        if (!t) { t = autorelease(send(send_cls(class_named("UITextField"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); set_prop(self, "#field", t); }
        return t;
    });
    def(AV, "isVisible", +[](id, SEL) -> bool { return false; });
    Class AS = def_class("UIActionSheet", "UIView");
    def(AS, "initWithTitle:delegate:cancelButtonTitle:destructiveButtonTitle:otherButtonTitles:", &app_th_sheet_init);
    def(AS, "showInView:", +[](id self, SEL, id) { alert_show(self, true); });
    def(AS, "showFromRect:inView:animated:", +[](id self, SEL, CGRect, id, bool) { alert_show(self, true); });
    def(AS, "addButtonWithTitle:", +[](id self, SEL, id t) -> long { auto* e = ax(self); e->buttons.push_back(retain(t)); return static_cast<long>(e->buttons.size()) - 1; });
    def(AS, "setCancelButtonIndex:", +[](id self, SEL, long i) { ax(self)->cancel = i; });
    def(AS, "cancelButtonIndex", +[](id self, SEL) -> long { return ax(self)->cancel; });
    def(AS, "buttonTitleAtIndex:", +[](id self, SEL, long i) -> id { auto* e = ax(self); return i >= 0 && static_cast<size_t>(i) < e->buttons.size() ? e->buttons[i] : nullptr; });
    def(AS, "setActionSheetStyle:", +[](id, SEL, long) {});
    Class AC = def_class("UIAlertController", "NSObject");
    defc(AC, "alertControllerWithTitle:message:preferredStyle:", +[](id, SEL, id t, id m, long) -> id {
        log("UIAlertController: \"%s\" %s", utf8(t).c_str(), utf8(m).c_str());
        return autorelease(alloc(class_named("UIAlertController")));
    });
    def(AC, "addAction:", +[](id, SEL, id) {});
    def(AC, "addTextFieldWithConfigurationHandler:", +[](id, SEL, id) {});
    Class AA = def_class("UIAlertAction", "NSObject");
    defc(AA, "actionWithTitle:style:handler:", +[](id, SEL, id, long, id) -> id { return autorelease(alloc(class_named("UIAlertAction"))); });

    C_UIGestureRecognizer = def_class("UIGestureRecognizer", "NSObject");
    Class G = C_UIGestureRecognizer;
    def(G, "initWithTarget:action:", +[](id self, SEL, id t, SEL a) -> id { if (t) ext_get<GRExt>(self)->targets.push_back({t, a}); return self; });
    def(G, "addTarget:action:", +[](id self, SEL, id t, SEL a) { ext_get<GRExt>(self)->targets.push_back({t, a}); });
    def(G, "removeTarget:action:", +[](id self, SEL, id t, SEL) {
        auto& v = ext_get<GRExt>(self)->targets;
        v.erase(std::remove_if(v.begin(), v.end(), [t](const GRExt::T& x) { return !t || x.target == t; }), v.end());
    });
    def(G, "view", +[](id self, SEL) -> id { return ext_get<GRExt>(self)->view; });
    def(G, "state", +[](id self, SEL) -> long { return ext_get<GRExt>(self)->state; });
    def(G, "delegate", +[](id self, SEL) -> id { return ext_get<GRExt>(self)->delegate; });
    def(G, "setDelegate:", +[](id self, SEL, id d) { ext_get<GRExt>(self)->delegate = d; });
    def(G, "isEnabled", +[](id self, SEL) -> bool { return ext_get<GRExt>(self)->enabled; });
    def(G, "setEnabled:", +[](id self, SEL, bool b) { ext_get<GRExt>(self)->enabled = b; });
    def(G, "setCancelsTouchesInView:", +[](id self, SEL, bool b) { ext_get<GRExt>(self)->cancels = b; });
    def(G, "setDelaysTouchesBegan:", +[](id, SEL, bool) {});
    def(G, "setDelaysTouchesEnded:", +[](id, SEL, bool) {});
    def(G, "requireGestureRecognizerToFail:", +[](id, SEL, id) {});
    def(G, "locationInView:", +[](id self, SEL, id view) -> CGPoint {
        // the recognizer's current point converted into the view's coordinates (windows sit at (0,0), so the sum of
        // the view's ancestor origins is the whole conversion)
        CGPoint p = ext_get<GRExt>(self)->loc;
        if (!view) return p;
        CGPoint o = origin_in_window(view);
        return {p.x - o.x, p.y - o.y};
    });
    def(G, "numberOfTouches", +[](id, SEL) -> NSUInteger { return 1; });
    C_UITapGR = def_class("UITapGestureRecognizer", "UIGestureRecognizer");
    def(C_UITapGR, "setNumberOfTapsRequired:", +[](id self, SEL, NSUInteger n) { ext_get<GRExt>(self)->taps = static_cast<long>(n); });
    def(C_UITapGR, "setNumberOfTouchesRequired:", +[](id self, SEL, NSUInteger n) { ext_get<GRExt>(self)->touches = static_cast<long>(n); });
    for (const char* n : {"UIPanGestureRecognizer", "UISwipeGestureRecognizer", "UIPinchGestureRecognizer", "UILongPressGestureRecognizer", "UIRotationGestureRecognizer"}) {
        Class c = def_class(n, "UIGestureRecognizer");
        if (!std::strcmp(n, "UIPanGestureRecognizer")) C_UIPanGR = c;
        if (!std::strcmp(n, "UILongPressGestureRecognizer")) C_ULongGR = c;
        if (!std::strcmp(n, "UISwipeGestureRecognizer")) C_UISwipeGR = c;
        for (const char* s : {"setMaximumNumberOfTouches:", "setMinimumNumberOfTouches:"}) def(c, s, +[](id, SEL, long) {});
    }
    // the continuous recognizers answer their configuration for real, so a handler that reads them behaves
    if (C_UISwipeGR) def(C_UISwipeGR, "setDirection:", +[](id self, SEL, long d) { ext_get<GRExt>(self)->direction = d; });
    if (C_ULongGR) def(C_ULongGR, "setMinimumPressDuration:", +[](id self, SEL, double s) { ext_get<GRExt>(self)->min_press = s; });

    // UIBezierPath carries real geometry and draws through the current UIGraphics context. Its drawing style lives
    // beside the object (the object's one Ext slot holds the path geometry).
    add_dealloc_hook(+[](id o) {
        std::lock_guard<std::mutex> l(g_bp_mu);
        auto it = g_bp_map.find(o);
        if (it == g_bp_map.end()) return;
        release(it->second.fill);
        release(it->second.stroke);
        g_bp_map.erase(it);
    });
    Class BP = def_class("UIBezierPath", "NSObject");
    defc(BP, "bezierPath", +[](id self, SEL) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
    defc(BP, "bezierPathWithRect:", +[](id self, SEL, CGRect r) -> id { id p = alloc(reinterpret_cast<Class>(self)); path_rect(p, r); return autorelease(p); });
    defc(BP, "bezierPathWithOvalInRect:", +[](id self, SEL, CGRect r) -> id { id p = alloc(reinterpret_cast<Class>(self)); path_ellipse(p, r); return autorelease(p); });
    defc(BP, "bezierPathWithRoundedRect:cornerRadius:", +[](id self, SEL, CGRect r, double rad) -> id { id p = alloc(reinterpret_cast<Class>(self)); path_round_rect(p, r, rad); return autorelease(p); });
    defc(BP, "bezierPathWithArcCenter:radius:startAngle:endAngle:clockwise:",
         +[](id self, SEL, CGPoint c, double rad, double a0, double a1, bool cw) -> id {
             id p = alloc(reinterpret_cast<Class>(self));
             path_arc(p, c.x, c.y, rad, a0, a1, cw);
             return autorelease(p);
         });
    def(BP, "moveToPoint:", +[](id self, SEL, CGPoint p) { path_move(self, p); });
    def(BP, "addLineToPoint:", +[](id self, SEL, CGPoint p) { path_line(self, p); });
    def(BP, "addCurveToPoint:controlPoint1:controlPoint2:",
        +[](id self, SEL, CGPoint to, CGPoint c1, CGPoint c2) { path_curve(self, c1, c2, to); });
    def(BP, "addQuadCurveToPoint:controlPoint:", +[](id self, SEL, CGPoint to, CGPoint c) { path_quad(self, c, to); });
    def(BP, "addArcWithCenter:radius:startAngle:endAngle:clockwise:",
        +[](id self, SEL, CGPoint c, double rad, double a0, double a1, bool cw) { path_arc(self, c.x, c.y, rad, a0, a1, cw); });
    def(BP, "closePath", +[](id self, SEL) { path_close(self); });
    def(BP, "removeAllPoints", +[](id self, SEL) { path_clear(self); });
    def(BP, "isEmpty", +[](id self, SEL) -> bool { return path_empty(self); });
    def(BP, "CGPath", +[](id self, SEL) -> id { return self; });   // CGPathRef and UIBezierPath share the geometry
    def(BP, "setLineWidth:", +[](id self, SEL, double w) { bps(self).lw = w; });
    def(BP, "lineWidth", +[](id self, SEL) -> double { return bps(self).lw; });
    def(BP, "setFillColor:", +[](id self, SEL, id c) { id o = bps(self).fill; bps(self).fill = retain(c); release(o); });
    def(BP, "setStrokeColor:", +[](id self, SEL, id c) { id o = bps(self).stroke; bps(self).stroke = retain(c); release(o); });
    def(BP, "fill", +[](id self, SEL) {
        id ctx = uigraphics_current();
        double c[4] = {0, 0, 0, 1};
        any_color(bps(self).fill, c);
        if (ctx) cg_fill_path_obj(ctx, self, false, c, 1);
    });
    def(BP, "fillWithBlendMode:alpha:", +[](id self, SEL, long, double a) {
        id ctx = uigraphics_current();
        double c[4] = {0, 0, 0, 1};
        any_color(bps(self).fill, c);
        if (ctx) cg_fill_path_obj(ctx, self, false, c, a);
    });
    def(BP, "stroke", +[](id self, SEL) {
        id ctx = uigraphics_current();
        double c[4] = {0, 0, 0, 1};
        any_color(bps(self).stroke, c);
        if (ctx) cg_stroke_path_obj(ctx, self, c, bps(self).lw, 1);
    });
    def(BP, "addClip", +[](id self, SEL) {
        id ctx = uigraphics_current();
        if (ctx) cg_clip_path_obj(ctx, self, false);
    });

    Class PS = def_class("NSParagraphStyle", "NSObject");
    def_class("NSMutableParagraphStyle", "NSParagraphStyle");
    defc(PS, "defaultParagraphStyle", +[](id self, SEL) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
    for (const char* s : {"setAlignment:", "setLineBreakMode:", "setLineSpacing:", "setParagraphSpacing:"}) def(PS, s, +[](id, SEL, long) {});
    def(PS, "copyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });
    def(PS, "mutableCopyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });
    Class SH = def_class("NSShadow", "NSObject");
    for (const char* s : {"setShadowColor:", "setShadowBlurRadius:"}) def(SH, s, +[](id, SEL, id) {});
    def(SH, "setShadowOffset:", +[](id, SEL, CGSize) {});
    Class AT = def_class("NSAttributedString", "NSObject");
    def_class("NSMutableAttributedString", "NSAttributedString");
    // one run: the string and a single attribute dictionary covering all of it
    struct AttrExt : Ext { id s = nullptr, attrs = nullptr; ~AttrExt() override { release(s); release(attrs); } };
    // An attributed string can reach these selectors without having gone through one of our initialisers (a class
    // cluster member, `mutableCopy`, an object built by the guest's own Swift code), so a plain lookup answered null and
    // the field write faulted at offset 0x8 - the frame-hook fault at module+0x2c41e0. Mint the record on first use.
    // Attributed strings are plain objects: the record goes into their Ext slot, or beside a foreign ext.
    static auto atx = [](id str) -> AttrExt* {
        if (!str || !has_header(str)) return nullptr;
        if (AttrExt* e = ext_as<AttrExt>(str)) return e;
        Ext*& slot = ext_slot(str);
        if (!slot) { AttrExt* e = new AttrExt(); slot = e; return e; }
        static std::unordered_map<id, AttrExt*> side;
        auto it = side.find(str);
        if (it != side.end()) return it->second;
        AttrExt* e = new AttrExt();
        side[str] = e;
        return e;
    };
    def(AT, "initWithString:", +[](id self, SEL, id s) -> id { atx(self)->s = send(s, "copy"); return self; });
    def(AT, "initWithString:attributes:", +[](id self, SEL, id s, id a) -> id {
        auto* e = atx(self);
        e->s = send(s, "copy");
        e->attrs = send(a, "copy");
        return self;
    });
    def(AT, "attributesAtIndex:effectiveRange:", +[](id self, SEL, NSUInteger, NSRange* r) -> id {
        auto* e = atx(self);
        if (r) *r = {0, u16(e->s).size()};
        return e->attrs;
    });
    def(AT, "attribute:atIndex:effectiveRange:", +[](id self, SEL, id name, NSUInteger, NSRange* r) -> id {
        auto* e = atx(self);
        if (r) *r = {0, u16(e->s).size()};
        return e->attrs ? dict_get(e->attrs, name) : nullptr;
    });
    def(AT, "string", +[](id self, SEL) -> id { return atx(self)->s; });
    def(AT, "length", +[](id self, SEL) -> NSUInteger { return u16(atx(self)->s).size(); });
    def(AT, "addAttribute:value:range:", +[](id, SEL, id, id, NSRange) {});
    def(AT, "addAttributes:range:", +[](id, SEL, id, NSRange) {});
    def(AT, "setAttributes:range:", +[](id, SEL, id, NSRange) {});
    def(AT, "boundingRectWithSize:options:context:", +[](id self, SEL, CGSize max, NSUInteger, id) -> CGRect { return {{0, 0}, text_size(atx(self)->s, nullptr, max.width)}; });
    def(AT, "size", +[](id self, SEL) -> CGSize { return text_size(atx(self)->s, nullptr, 0); });
}

// UIDocumentPickerViewController: presenting it opens the system picker; the delegate gets file URLs for what was
// chosen (documentPicker:didPickDocumentsAtURLs:) or documentPickerWasCancelled:.
struct PickerState { id delegate = nullptr; bool folder = false, multiple = false; };   // delegate is weak
static std::mutex g_picker_mu;
static std::unordered_map<id, PickerState> g_pickers;
static PickerState& picker(id p) { std::lock_guard<std::mutex> l(g_picker_mu); return g_pickers[p]; }

static void picker_finish(id self, std::vector<std::string> paths) {
    id d = picker(self).delegate;
    if (paths.empty()) {
        if (d && responds(d, sel("documentPickerWasCancelled:"))) send<void>(d, "documentPickerWasCancelled:", self);
    } else {
        id urls = send(send_cls(class_named("NSMutableArray"), "alloc"), "init");
        for (auto& p : paths) send<void>(urls, "addObject:", send_cls(class_named("NSURL"), "fileURLWithPath:", str(p)));
        if (d && responds(d, sel("documentPicker:didPickDocumentsAtURLs:"))) send<void>(d, "documentPicker:didPickDocumentsAtURLs:", self, urls);
        else if (d && responds(d, sel("documentPicker:didPickDocumentAtURL:"))) send<void>(d, "documentPicker:didPickDocumentAtURL:", self, send(urls, "firstObject"));
        release(urls);
    }
    { std::lock_guard<std::mutex> l(g_picker_mu); g_pickers.erase(self); }
    --g_host_modal;
    release(self);
}

static void define_document_picker() {
    Class P = def_class("UIDocumentPickerViewController", "UIViewController");
    // a folder picker when every requested type is a folder (kUTTypeFolder / UTTypeFolder)
    auto init_types = +[](id self, SEL, id types, long) -> id {
        self = send(self, "initWithNibName:bundle:", static_cast<id>(nullptr), static_cast<id>(nullptr));
        NSUInteger n = send<NSUInteger>(types, "count");
        bool folder = n > 0;
        for (NSUInteger i = 0; i < n; ++i) {
            id t = send(types, "objectAtIndex:", i);
            std::string s = is_string(t) ? utf8(t) : utf8(send(t, "identifier"));
            if (s != "public.folder" && s != "public.directory") folder = false;
        }
        picker(self).folder = folder;
        return self;
    };
    def(P, "initWithDocumentTypes:inMode:", init_types);
    def(P, "initForOpeningContentTypes:", +[](id self, SEL, id types) -> id {
        return reinterpret_cast<id (*)(id, SEL, id, long)>(lookup(self, sel("initWithDocumentTypes:inMode:")))(self, nullptr, types, 0);
    });
    def(P, "initForOpeningContentTypes:asCopy:", +[](id self, SEL, id types, bool) -> id {
        return reinterpret_cast<id (*)(id, SEL, id, long)>(lookup(self, sel("initWithDocumentTypes:inMode:")))(self, nullptr, types, 0);
    });
    def(P, "delegate", +[](id self, SEL) -> id { return picker(self).delegate; });
    def(P, "setDelegate:", +[](id self, SEL, id d) { picker(self).delegate = d; });
    def(P, "allowsMultipleSelection", +[](id self, SEL) -> bool { return picker(self).multiple; });
    def(P, "setAllowsMultipleSelection:", +[](id self, SEL, bool b) { picker(self).multiple = b; });
    def(P, "setDirectoryURL:", +[](id, SEL, id) {});
    def(P, "setShouldShowFileExtensions:", +[](id, SEL, bool) {});
    def(P, "_hostPresent", +[](id self, SEL) {
        retain(self);   // until the delegate has been told
        ++g_host_modal;
        PickerState st = picker(self);
        auto done = [](void* ctx, const char* const* paths, int count) {
            std::vector<std::string> v(paths, paths + count);
            id me = static_cast<id>(ctx);
            post_main([me, v] { picker_finish(me, v); });
        };
        if (!host_pick_documents || !host_pick_documents(st.folder, st.multiple, done, self)) {
            log("UIDocumentPickerViewController: no system picker, reporting a cancel");
            post_main([self] { picker_finish(self, {}); });
        }
    });
}

static void define_window_vc_app() {
    C_UIWindow = def_class("UIWindow", "UIView");
    Class W = C_UIWindow;
    def(W, "initWithWindowScene:", +[](id self, SEL, id scene) -> id {
        const Screen& s = screen();
        send<void>(self, "initWithFrame:", CGRect{{0, 0}, {s.w_pt, s.h_pt}});
        log("UIWindow initWithWindowScene: %s", class_name(class_of(scene)));
        return self;
    });
    def(W, "makeKeyAndVisible", +[](id self, SEL) {
        window_make_key(self);
        vx(self)->hidden = false;
        if (id r = wx(self)->root) view_will_appear(r, true);
    });
    def(W, "makeKeyWindow", +[](id self, SEL) { window_make_key(self); });
    def(W, "isKeyWindow", +[](id self, SEL) -> bool { return wx(self)->key; });
    def(W, "becomeKeyWindow", +[](id, SEL) {});
    def(W, "resignKeyWindow", +[](id, SEL) {});
    def(W, "rootViewController", +[](id self, SEL) -> id { return wx(self)->root; });
    def(W, "setRootViewController:", +[](id self, SEL, id vc) { set_root(self, vc); });
    def(W, "screen", +[](id, SEL) -> id { return send_cls(C_UIScreen, "mainScreen"); });
    def(W, "setScreen:", +[](id, SEL, id) {});
    def(W, "windowLevel", +[](id self, SEL) -> double { return wx(self)->level; });
    def(W, "setWindowLevel:", +[](id self, SEL, double l) { wx(self)->level = l; });
    def(W, "sendEvent:", +[](id, SEL, id) {});
    def(W, "nextResponder", +[](id, SEL) -> id { return g_app; });
    def(W, "convertPoint:toWindow:", +[](id, SEL, CGPoint p, id) -> CGPoint { return p; });
    def(W, "convertPoint:fromWindow:", +[](id, SEL, CGPoint p, id) -> CGPoint { return p; });

    C_UIViewController = def_class("UIViewController", "UIResponder");
    Class VC = C_UIViewController;
    def(VC, "init", +[](id self, SEL) -> id { return send(self, "initWithNibName:bundle:", static_cast<id>(nullptr), static_cast<id>(nullptr)); });
    def(VC, "initWithNibName:bundle:", +[](id self, SEL, id nib, id) -> id {
        // A guest-minted controller instance has no ControllerExt of ours yet (its Ext slot may hold another type), and
        // dereferencing the null that `cx` then returns faulted inside this initialiser. An initialiser must hand the
        // same instance back regardless; only the bookkeeping is skipped when there is no ext to record it in.
        VCExt* ce = cx(self);
        if (!ce) return self;
        ce->nib_name = retain(nib);
        // A controller initialiser hands its own instance back. Print the class and both handles so a caller that stores a
        // different object can be traced to the initialiser that answered it.
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 20)
            std::printf("[vc-init] %s self=0x%08x <- initWithNibName:%s bundle: -> 0x%08x\n",
                        class_name(self->isa), static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
                        nib && is_string(nib) ? utf8(nib).c_str() : "(nil)",
                        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)));
        return self;
    });
    def(VC, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        auto* e = cx(self);
        id n = send(coder, "decodeObjectForKey:", str("UINibName"));
        e->nib_name = retain(n);
        e->storyboard = retain(send(coder, "decodeObjectForKey:", str("UIStoryboard")));
        return self;
    });
    def(VC, "view", +[](id self, SEL) -> id {
        auto* e = cx(self);
        // The view must exist before `loadView` runs: the guest's loadView asks for `self.view` (and sets its frame)
        // while it is still inside this getter, and the re-entrant call used to answer nil - which is the null `x0`
        // of `app::view_set_frame` at app_uikit.cpp:250. Create it first, then let loadView replace it if it wants to.
        if (!e->view) {
            const Screen& s = screen();
            e->view = send(send_cls(C_UIView, "alloc"), "initWithFrame:", CGRect{{0, 0}, {s.w_pt, s.h_pt}});
        }
        // The load decision is `did_load`, not `view == nil`. Creating the placeholder above is what makes a reentrant
        // `self.view` inside `loadView` safe, but using it as the gate made the whole block unreachable: every controller
        // got the placeholder and neither its own `-loadView` nor `-viewDidLoad` ever ran. With that, Calculator's
        // DisplayViewController never built its view tree (so no token update ever reached the text storage) and
        // KeypadViewController never built its keypads, and their later layout callbacks force-unwrapped stored
        // properties those builders assign - the udf traps at guest 0x100bf2a0 (initialLayout/basicKeypad nil) and
        // 0x100db2a4 (ExpressionTextStorage.editedString nil, set only by updateWithTokens:precomputedDisplayString:).
        if (!e->did_load && !e->loading) {
            e->loading = true;
            if (getenv("LOADER_TRACE_VC"))
                log("view getter %s cls=0x%08lx loadView IMP %p", class_name(class_of(self)),
                    static_cast<unsigned long>(class_of(self)), reinterpret_cast<void*>(method_imp(self, sel("loadView"))));
            send<void>(self, "loadView");
            if (!e->view) {
                const Screen& s = screen();
                id v = send(send_cls(C_UIView, "alloc"), "initWithFrame:", CGRect{{0, 0}, {s.w_pt, s.h_pt}});
                send<void>(self, "setView:", v);
                release(v);
            }
            e->loading = false;
            e->did_load = true;
            if (getenv("LOADER_TRACE_VC")) log("view getter %s sending viewDidLoad guest=%d", class_name(class_of(self)), method_imp(self, sel("viewDidLoad")) ? 1 : 0);
            send<void>(self, "viewDidLoad");
        }
        return e->view;
    });
    def(VC, "viewIfLoaded", +[](id self, SEL) -> id { return cx(self)->view; });
    def(VC, "isViewLoaded", +[](id self, SEL) -> bool { return cx(self)->view != nullptr; });
    def(VC, "setView:", +[](id self, SEL, id v) {
        auto* e = cx(self);
        if (e->view == v) return;
        if (e->view) if (ViewExt* ve = vx(e->view)) if (ve->controller == self) ve->controller = nullptr;
        id old = e->view;
        e->view = retain(v);
        if (v) vx(v)->controller = self;
        release(old);
        // A nib hands the controller its view directly; that is the same "view is loaded" moment -view lazy-loads,
        // and UIKit sends viewDidLoad straight after it.
        if (getenv("LOADER_TRACE_VC")) log("setView %s loading=%d did_load=%d guest=%d view=%p", class_name(class_of(self)), e->loading ? 1 : 0, e->did_load ? 1 : 0, method_imp(self, sel("viewDidLoad")) ? 1 : 0, static_cast<void*>(v));
        if (v && !e->loading && !e->did_load) { e->did_load = true; send<void>(self, "viewDidLoad"); }
    });
    def(VC, "loadView", +[](id self, SEL) {
        auto* e = cx(self);
        if (e->nib_name && nib_load_view(self)) return;
        // A guest -loadView that builds its view first and then calls super.loadView() must keep that view: the base
        // implementation only exists to create one when there is none, and overwriting it here detached the whole
        // display/keypad subtree (DisplayViewController's view became an empty default UIView).
        if (e->view) return;
        const Screen& s = screen();
        id v = send(send_cls(C_UIView, "alloc"), "initWithFrame:", CGRect{{0, 0}, {s.w_pt, s.h_pt}});
        send<void>(self, "setView:", v);
        release(v);
    });
    for (const char* s : {"viewDidLoad", "viewDidUnload", "didReceiveMemoryWarning", "viewWillLayoutSubviews", "viewDidLayoutSubviews", "updateViewConstraints",
                          "setNeedsStatusBarAppearanceUpdate", "setNeedsUpdateOfHomeIndicatorAutoHidden", "awakeFromNib", "removeFromParentViewController"})
        def(VC, s, +[](id, SEL) {});
    for (const char* s : {"viewWillAppear:", "viewDidAppear:", "viewWillDisappear:", "viewDidDisappear:"}) def(VC, s, +[](id, SEL, bool) {});
    def(VC, "nibName", +[](id self, SEL) -> id { return cx(self)->nib_name; });
    def(VC, "nibBundle", +[](id, SEL) -> id { return send_cls(class_named("NSBundle"), "mainBundle"); });
    def(VC, "storyboard", +[](id self, SEL) -> id { return cx(self)->storyboard; });
    def(VC, "title", +[](id self, SEL) -> id { return cx(self)->title; });
    def(VC, "setTitle:", +[](id self, SEL, id t) { auto* e = cx(self); id o = e->title; e->title = send(t, "copy"); release(o); });
    def(VC, "nextResponder", +[](id self, SEL) -> id { id v = cx(self)->view; return v ? vx(v)->superview : nullptr; });
    // UIInterfaceOrientationLandscapeRight (3): home button on the right, the frame CoreMotion readings are mapped to
    def(VC, "interfaceOrientation", +[](id, SEL) -> long { return screen().landscape ? 3 : 1; });
    def(VC, "shouldAutorotate", +[](id, SEL) -> bool { return true; });
    def(VC, "shouldAutorotateToInterfaceOrientation:", +[](id, SEL, long o) -> bool { return screen().landscape ? (o == 3 || o == 4) : (o == 1); });
    def(VC, "supportedInterfaceOrientations", +[](id, SEL) -> NSUInteger { return screen().landscape ? 24 : 2; });
    def(VC, "preferredInterfaceOrientationForPresentation", +[](id, SEL) -> long { return screen().landscape ? 3 : 1; });
    def(VC, "prefersStatusBarHidden", +[](id, SEL) -> bool { return true; });
    def(VC, "preferredStatusBarStyle", +[](id, SEL) -> long { return 0; });
    def(VC, "setWantsFullScreenLayout:", +[](id, SEL, bool) {});
    def(VC, "wantsFullScreenLayout", +[](id, SEL) -> bool { return true; });
    for (const char* s : {"setModalTransitionStyle:", "setModalPresentationStyle:", "setEdgesForExtendedLayout:", "setAutomaticallyAdjustsScrollViewInsets:",
                          "setExtendedLayoutIncludesOpaqueBars:", "setDefinesPresentationContext:", "setProvidesPresentationContextTransitionStyle:",
                          "setHidesBottomBarWhenPushed:", "setPreferredContentSize:"})
        def(VC, s, +[](id, SEL, long) {});
    def(VC, "modalTransitionStyle", +[](id, SEL) -> long { return 0; });
    def(VC, "modalPresentationStyle", +[](id, SEL) -> long { return 0; });
    auto present = +[](id self, SEL, id vc, bool, id completion) {
        if (!vc) return;
        // controllers the host shows itself (the system document picker) instead of a view in our window
        if (responds(vc, sel("_hostPresent"))) {
            send<void>(vc, "_hostPresent");
            if (completion) reinterpret_cast<void (*)(id)>(block_invoke_ptr(completion))(completion);
            return;
        }
        auto* e = cx(self);
        id old = e->presented;
        e->presented = retain(vc);
        cx(vc)->presenting = self;
        release(old);
        id v = send(vc, "view");
        id w = g_key_window;
        if (w && v) {
            const Screen& s = screen();
            view_set_frame(v, {{0, 0}, {s.w_pt, s.h_pt}});
            add_subview(w, v);
        }
        view_will_appear(vc, true);
        if (completion) reinterpret_cast<void (*)(id)>(block_invoke_ptr(completion))(completion);
    };
    def(VC, "presentViewController:animated:completion:", present);
    define_document_picker();
    def(VC, "presentModalViewController:animated:", +[](id self, SEL, id vc, bool a) {
        reinterpret_cast<void (*)(id, SEL, id, bool, id)>(lookup(self, sel("presentViewController:animated:completion:")))(self, nullptr, vc, a, nullptr);
    });
    auto dismiss = +[](id self, SEL, bool, id completion) {
        auto* e = cx(self);
        id target = e->presented ? self : e->presenting;
        if (!target) { if (completion) reinterpret_cast<void (*)(id)>(block_invoke_ptr(completion))(completion); return; }
        auto* te = cx(target);
        id vc = te->presented;
        te->presented = nullptr;
        if (vc) {
            view_will_appear(vc, false);
            if (id v = cx(vc)->view) remove_from_superview(v);
            cx(vc)->presenting = nullptr;
            autorelease(vc);   // usually the caller itself ([self dismiss...]), which goes on using self
        }
        if (completion) reinterpret_cast<void (*)(id)>(block_invoke_ptr(completion))(completion);
    };
    def(VC, "dismissViewControllerAnimated:completion:", dismiss);
    def(VC, "dismissModalViewControllerAnimated:", +[](id self, SEL, bool a) {
        reinterpret_cast<void (*)(id, SEL, bool, id)>(lookup(self, sel("dismissViewControllerAnimated:completion:")))(self, nullptr, a, nullptr);
    });
    def(VC, "presentedViewController", +[](id self, SEL) -> id { return cx(self)->presented; });
    def(VC, "modalViewController", +[](id self, SEL) -> id { return cx(self)->presented; });
    def(VC, "presentingViewController", +[](id self, SEL) -> id { return cx(self)->presenting; });
    def(VC, "parentViewController", +[](id self, SEL) -> id { return cx(self)->parent ? cx(self)->parent : cx(self)->presenting; });
    def(VC, "navigationController", +[](id, SEL) -> id { return nullptr; });
    def(VC, "tabBarController", +[](id, SEL) -> id { return nullptr; });
    def(VC, "navigationItem", +[](id self, SEL) -> id {
        auto& p = cx(self)->props;
        if (!p.count("navItem")) p["navItem"] = alloc(class_named("UINavigationItem"));
        return p["navItem"];
    });
    def(VC, "addChildViewController:", +[](id self, SEL, id c) {
        ext_diag("addChild", self, c, "VCExt"); cx(self)->children.push_back(retain(c));
        cx(c)->parent = self;
        g_child_parent_vc = retain(self);   // see launch: a launch that aborts leaves this controller unrooted
    });
    def(VC, "childViewControllers", +[](id self, SEL) -> id { return arr(cx(self)->children); });
    def(VC, "didMoveToParentViewController:", +[](id, SEL, id) {});
    def(VC, "willMoveToParentViewController:", +[](id, SEL, id) {});
    def(VC, "isBeingPresented", +[](id, SEL) -> bool { return false; });
    def(VC, "isBeingDismissed", +[](id, SEL) -> bool { return false; });
    def(VC, "isMovingToParentViewController", +[](id, SEL) -> bool { return false; });
    def(VC, "transitionCoordinator", +[](id, SEL) -> id { return nullptr; });
    def(VC, "traitCollection", +[](id, SEL) -> id { return nullptr; });
    def(VC, "performSegueWithIdentifier:sender:", +[](id, SEL, id i, id) { log("performSegueWithIdentifier:%s not supported", utf8(i).c_str()); });

    Class NC = def_class("UINavigationController", "UIViewController");
    def(NC, "initWithRootViewController:", +[](id self, SEL, id root) -> id {
        send(self, "initWithNibName:bundle:", static_cast<id>(nullptr), static_cast<id>(nullptr));
        if (root) { ext_diag("addChild", self, root, "VCExt"); cx(self)->children.push_back(retain(root)); cx(root)->parent = self; }
        return self;
    });
    def(NC, "loadView", +[](id self, SEL) {
        const Screen& s = screen();
        id v = send(send_cls(C_UIView, "alloc"), "initWithFrame:", CGRect{{0, 0}, {s.w_pt, s.h_pt}});
        send<void>(self, "setView:", v);
        release(v);
        auto& ch = cx(self)->children;
        if (!ch.empty()) { id cv = send(ch.back(), "view"); view_set_frame(cv, {{0, 0}, {s.w_pt, s.h_pt}}); add_subview(v, cv); }
    });
    def(NC, "pushViewController:animated:", +[](id self, SEL, id vc, bool) {
        ext_diag("addChild", self, vc, "VCExt"); cx(self)->children.push_back(retain(vc));
        cx(vc)->parent = self;
        if (id v = cx(self)->view) { const Screen& s = screen(); id cv = send(vc, "view"); view_set_frame(cv, {{0, 0}, {s.w_pt, s.h_pt}}); add_subview(v, cv); }
        view_will_appear(vc, true);
    });
    def(NC, "popViewControllerAnimated:", +[](id self, SEL, bool) -> id {
        auto& ch = cx(self)->children;
        if (ch.size() <= 1) return nullptr;
        id vc = ch.back();
        ch.pop_back();
        if (id v = cx(vc)->view) remove_from_superview(v);
        return autorelease(vc);
    });
    def(NC, "popToRootViewControllerAnimated:", +[](id self, SEL, bool) -> id {
        auto& ch = cx(self)->children;
        while (ch.size() > 1) { id vc = ch.back(); ch.pop_back(); if (id v = cx(vc)->view) remove_from_superview(v); autorelease(vc); }
        return arr({});
    });
    def(NC, "setViewControllers:", +[](id self, SEL, id vcs) {
        auto& ch = cx(self)->children;
        for (id old : ch) release(old);
        ch.clear();
        for (id v : arr_items(vcs)) { ch.push_back(retain(v)); cx(v)->parent = self; }
        if (id v = cx(self)->view) {
            if (!ch.empty()) { const Screen& s = screen(); id cv = send(ch.back(), "view"); view_set_frame(cv, {{0, 0}, {s.w_pt, s.h_pt}}); add_subview(v, cv); }
        }
    });
    def(NC, "setViewControllers:animated:", +[](id self, SEL, id vcs, bool) {
        auto& ch = cx(self)->children;
        for (id old : ch) release(old);
        ch.clear();
        for (id v : arr_items(vcs)) { ch.push_back(retain(v)); cx(v)->parent = self; }
        if (id v = cx(self)->view) {
            if (!ch.empty()) { const Screen& s = screen(); id cv = send(ch.back(), "view"); view_set_frame(cv, {{0, 0}, {s.w_pt, s.h_pt}}); add_subview(v, cv); }
        }
    });
    def(NC, "viewControllers", +[](id self, SEL) -> id { return arr(cx(self)->children); });
    def(NC, "topViewController", +[](id self, SEL) -> id { auto& ch = cx(self)->children; return ch.empty() ? nullptr : ch.back(); });
    def(NC, "visibleViewController", +[](id self, SEL) -> id { auto& ch = cx(self)->children; return ch.empty() ? nullptr : ch.back(); });
    def(NC, "setNavigationBarHidden:", +[](id, SEL, bool) {});
    def(NC, "setNavigationBarHidden:animated:", +[](id, SEL, bool, bool) {});
    def(NC, "setToolbarHidden:", +[](id, SEL, bool) {});
    def(NC, "navigationBar", +[](id, SEL) -> id { return autorelease(alloc(class_named("UINavigationBar"))); });
    def(NC, "setDelegate:", +[](id, SEL, id) {});
    Class TBC = def_class("UITabBarController", "UIViewController");
    def(TBC, "setViewControllers:", +[](id self, SEL, id vcs) { for (id v : arr_items(vcs)) { ext_diag("tabVC", self, v, "VCExt"); cx(self)->children.push_back(retain(v)); } });
    def(TBC, "setViewControllers:animated:", +[](id self, SEL, id vcs, bool) { for (id v : arr_items(vcs)) { ext_diag("tabVC", self, v, "VCExt"); cx(self)->children.push_back(retain(v)); } });
    def(TBC, "viewControllers", +[](id self, SEL) -> id { return arr(cx(self)->children); });
    // Selecting a tab puts that child's view on screen and runs the appearance callbacks of the one it replaces.
    def(TBC, "setSelectedIndex:", +[](id self, SEL, NSUInteger i) {
        auto* e = cx(self);
        if (i >= e->children.size() || i == e->selected) return;
        id old = e->children[e->selected];
        id pv = send(self, "view");
        e->selected = i;
        if (old && old != e->children[i]) {
            view_will_appear(old, false);
            if (id ov = cx(old)->view) remove_from_superview(ov);
        }
        id nw = e->children[i];
        id nv = nw ? cx(nw)->view : nullptr;
        if (pv && nv && vx(nv)->superview != pv) { const Screen& s = screen(); view_set_frame(nv, {{0, 0}, {s.w_pt, s.h_pt}}); add_subview(pv, nv, -1); }
        view_will_appear(nw, true);
    });
    def(TBC, "selectedIndex", +[](id self, SEL) -> NSUInteger { return cx(self)->selected; });
    def(TBC, "selectedViewController", +[](id self, SEL) -> id {
        auto& ch = cx(self)->children;
        NSUInteger i = cx(self)->selected;
        return ch.empty() ? nullptr : ch[i < ch.size() ? i : 0];
    });
    def(TBC, "setSelectedViewController:", +[](id self, SEL, id vc) {
        auto& ch = cx(self)->children;
        for (size_t i = 0; i < ch.size(); ++i)
            if (ch[i] == vc) { send<void>(self, "setSelectedIndex:", i); return; }
    });
    def(TBC, "setDelegate:", +[](id, SEL, id) {});
    def_class("UIActivityViewController", "UIViewController");
    def_class("UIImagePickerController", "UINavigationController");

    C_UIApplication = def_class("UIApplication", "UIResponder");
    Class A = C_UIApplication;
    struct AppExt : Ext { id delegate = nullptr; bool idle = false, status_hidden = true, net = false; long badge = 0, orientation = 3; };
    defc(A, "sharedApplication", +[](id, SEL) -> id { return g_app; });
    def(A, "init", +[](id self, SEL) -> id { if (!g_app) g_app = self; ext_get<AppExt>(self)->orientation = screen().landscape ? 3 : 1; return self; });
    def(A, "delegate", +[](id self, SEL) -> id { return ext_get<AppExt>(self)->delegate; });
    def(A, "setDelegate:", +[](id self, SEL, id d) { ext_get<AppExt>(self)->delegate = d; });
    def(A, "keyWindow", +[](id, SEL) -> id { return g_key_window; });
    defc(A, "shouldMakeUIForDefaultPNG", +[](id, SEL) -> bool { return false; });
    def(A, "windows", +[](id, SEL) -> id { return arr(g_windows); });
    def(A, "nextResponder", +[](id, SEL) -> id { return nullptr; });
    def(A, "statusBarOrientation", +[](id self, SEL) -> long { return ext_get<AppExt>(self)->orientation; });
    def(A, "setStatusBarOrientation:", +[](id self, SEL, long o) { ext_get<AppExt>(self)->orientation = o; });
    def(A, "setStatusBarOrientation:animated:", +[](id self, SEL, long o, bool) { ext_get<AppExt>(self)->orientation = o; });
    def(A, "isStatusBarHidden", +[](id self, SEL) -> bool { return ext_get<AppExt>(self)->status_hidden; });
    def(A, "setStatusBarHidden:", +[](id self, SEL, bool h) { ext_get<AppExt>(self)->status_hidden = h; });
    def(A, "setStatusBarHidden:animated:", +[](id self, SEL, bool h, bool) { ext_get<AppExt>(self)->status_hidden = h; });
    def(A, "setStatusBarHidden:withAnimation:", +[](id self, SEL, bool h, long) { ext_get<AppExt>(self)->status_hidden = h; });
    def(A, "statusBarFrame", +[](id, SEL) -> CGRect { return {{0, 0}, {0, 0}}; });
    def(A, "setStatusBarStyle:", +[](id, SEL, long) {});
    def(A, "setStatusBarStyle:animated:", +[](id, SEL, long, bool) {});
    def(A, "statusBarStyle", +[](id, SEL) -> long { return 0; });
    def(A, "isIdleTimerDisabled", +[](id self, SEL) -> bool { return ext_get<AppExt>(self)->idle; });
    def(A, "setIdleTimerDisabled:", +[](id self, SEL, bool b) { ext_get<AppExt>(self)->idle = b; });
    def(A, "isNetworkActivityIndicatorVisible", +[](id self, SEL) -> bool { return ext_get<AppExt>(self)->net; });
    def(A, "setNetworkActivityIndicatorVisible:", +[](id self, SEL, bool b) { ext_get<AppExt>(self)->net = b; });
    def(A, "applicationIconBadgeNumber", +[](id self, SEL) -> long { return ext_get<AppExt>(self)->badge; });
    def(A, "setApplicationIconBadgeNumber:", +[](id self, SEL, long n) { ext_get<AppExt>(self)->badge = n; });
    def(A, "applicationState", +[](id, SEL) -> long { return 0; });
    def(A, "backgroundTimeRemaining", +[](id, SEL) -> double { return 600; });
    def(A, "openURL:", +[](id, SEL, id u) -> bool { log("openURL: %s (ignored)", utf8(send(u, "absoluteString")).c_str()); return false; });
    def(A, "openURL:options:completionHandler:", +[](id, SEL, id u, id, id h) {
        log("openURL: %s (ignored)", utf8(send(u, "absoluteString")).c_str());
        if (h) reinterpret_cast<void (*)(id, bool)>(block_invoke_ptr(h))(h, false);
    });
    def(A, "canOpenURL:", +[](id, SEL, id) -> bool { return false; });
    def(A, "beginBackgroundTaskWithExpirationHandler:", +[](id, SEL, id) -> NSUInteger { static NSUInteger n = 0; return ++n; });
    def(A, "beginBackgroundTaskWithName:expirationHandler:", +[](id, SEL, id, id) -> NSUInteger { static NSUInteger n = 100; return ++n; });
    def(A, "endBackgroundTask:", +[](id, SEL, NSUInteger) {});
    for (const char* s : {"beginIgnoringInteractionEvents", "endIgnoringInteractionEvents", "registerForRemoteNotifications", "unregisterForRemoteNotifications",
                          "cancelAllLocalNotifications", "beginReceivingRemoteControlEvents", "endReceivingRemoteControlEvents"})
        def(A, s, +[](id, SEL) {});
    def(A, "isIgnoringInteractionEvents", +[](id, SEL) -> bool { return false; });
    def(A, "registerForRemoteNotificationTypes:", +[](id, SEL, NSUInteger) {});
    def(A, "registerUserNotificationSettings:", +[](id, SEL, id) {});
    def(A, "currentUserNotificationSettings", +[](id, SEL) -> id { return nullptr; });
    def(A, "enabledRemoteNotificationTypes", +[](id, SEL) -> NSUInteger { return 0; });
    def(A, "isRegisteredForRemoteNotifications", +[](id, SEL) -> bool { return false; });
    def(A, "scheduleLocalNotification:", +[](id, SEL, id) {});
    def(A, "presentLocalNotificationNow:", +[](id, SEL, id) {});
    def(A, "cancelLocalNotification:", +[](id, SEL, id) {});
    def(A, "scheduledLocalNotifications", +[](id, SEL) -> id { return arr({}); });
    def(A, "setMinimumBackgroundFetchInterval:", +[](id, SEL, double) {});
    def(A, "setApplicationSupportsShakeToEdit:", +[](id, SEL, bool) {});
    def(A, "applicationSupportsShakeToEdit", +[](id, SEL) -> bool { return false; });
    def(A, "sendAction:to:from:forEvent:", +[](id, SEL, SEL a, id to, id from, id) -> bool { if (to) send<void>(to, a, from); return to != nullptr; });
    def(A, "supportedInterfaceOrientationsForWindow:", +[](id, SEL, id) -> NSUInteger { return screen().landscape ? 24 : 2; });
    def(A, "userInterfaceLayoutDirection", +[](id, SEL) -> long { return 0; });
    def(A, "preferredContentSizeCategory", +[](id, SEL) -> id { return str("UICTContentSizeCategoryL"); });
    def(A, "setNewsstandIconImage:", +[](id, SEL, id) {});
    def(A, "connectedScenes", +[](id, SEL) -> id { return send_cls(class_named("NSSet"), "set"); });
    Class LN = def_class("UILocalNotification", "NSObject");
    for (const char* s : {"setFireDate:", "setAlertBody:", "setAlertAction:", "setSoundName:", "setUserInfo:", "setTimeZone:", "setAlertLaunchImage:"}) def(LN, s, +[](id, SEL, id) {});
    for (const char* s : {"setApplicationIconBadgeNumber:", "setRepeatInterval:", "setHasAction:"}) def(LN, s, +[](id, SEL, long) {});
    Class UNS = def_class("UIUserNotificationSettings", "NSObject");
    defc(UNS, "settingsForTypes:categories:", +[](id, SEL, NSUInteger, id) -> id { return autorelease(alloc(class_named("UIUserNotificationSettings"))); });
    def(UNS, "types", +[](id, SEL) -> NSUInteger { return 0; });
}

struct ImageExt;   // app_cg.cpp owns UIImage storage

static void define_screen_device() {
    C_UIScreen = def_class("UIScreen", "NSObject");
    Class S = C_UIScreen;
    static id main = alloc(S);
    defc(S, "mainScreen", +[](id, SEL) -> id { return main; });
    defc(S, "screens", +[](id, SEL) -> id { return arr({main}); });
    def(S, "bounds", +[](id, SEL) -> CGRect { const Screen& s = screen(); return {{0, 0}, {s.w_pt, s.h_pt}}; });
    def(S, "applicationFrame", +[](id, SEL) -> CGRect { const Screen& s = screen(); return {{0, 0}, {s.w_pt, s.h_pt}}; });
    // native* describe the real pixels the guest screen occupies on the surface (apps size their backbuffers from them)
    def(S, "nativeBounds", +[](id, SEL) -> CGRect { const Screen& s = screen(); return {{0, 0}, {std::min(s.content_w, s.content_h), std::max(s.content_w, s.content_h)}}; });
    def(S, "scale", +[](id, SEL) -> double { return screen().scale; });
    def(S, "nativeScale", +[](id, SEL) -> double { const Screen& s = screen(); return s.w_pt > 0 ? s.content_w / s.w_pt : s.scale; });
    def(S, "brightness", +[](id, SEL) -> double { return 0.8; });
    def(S, "setBrightness:", +[](id, SEL, double) {});
    def(S, "maximumFramesPerSecond", +[](id, SEL) -> long { return 60; });
    def(S, "coordinateSpace", +[](id self, SEL) -> id { return self; });
    def(S, "fixedCoordinateSpace", +[](id self, SEL) -> id { return self; });
    def(S, "setOverscanCompensation:", +[](id, SEL, long) {});
    def(S, "mirroredScreen", +[](id, SEL) -> id { return nullptr; });
    Class M = def_class("UIScreenMode", "NSObject");
    static id mode = alloc(M);
    def(M, "size", +[](id, SEL) -> CGSize { const Screen& s = screen(); return {s.w_pt * s.scale, s.h_pt * s.scale}; });
    def(M, "pixelAspectRatio", +[](id, SEL) -> double { return 1; });
    def(S, "currentMode", +[](id, SEL) -> id { return mode; });
    def(S, "preferredMode", +[](id, SEL) -> id { return mode; });
    def(S, "availableModes", +[](id, SEL) -> id { return arr({mode}); });
    def(S, "setCurrentMode:", +[](id, SEL, id) {});
    def(S, "displayLinkWithTarget:selector:", +[](id, SEL, id t, SEL s) -> id { return send_cls(C_CADisplayLink, "displayLinkWithTarget:selector:", t, s); });

    Class D = def_class("UIDevice", "NSObject");
    static id dev = alloc(D);
    defc(D, "currentDevice", +[](id, SEL) -> id { return dev; });
    def(D, "systemVersion", +[](id, SEL) -> id { return str(ios_version()); });
    def(D, "systemName", +[](id, SEL) -> id { return str("iPhone OS"); });
    def(D, "model", +[](id, SEL) -> id { return str(screen().pad ? "iPad" : "iPhone"); });
    def(D, "localizedModel", +[](id, SEL) -> id { return str(screen().pad ? "iPad" : "iPhone"); });
    def(D, "name", +[](id, SEL) -> id { return str(screen().pad ? "iPad" : "iPhone"); });
    def(D, "userInterfaceIdiom", +[](id, SEL) -> long { return screen().pad ? 1 : 0; });
    def(D, "orientation", +[](id, SEL) -> long { return screen().landscape ? 3 : 1; });
    def(D, "beginGeneratingDeviceOrientationNotifications", +[](id, SEL) {});
    def(D, "endGeneratingDeviceOrientationNotifications", +[](id, SEL) {});
    def(D, "isGeneratingDeviceOrientationNotifications", +[](id, SEL) -> bool { return true; });
    def(D, "batteryLevel", +[](id, SEL) -> float { return 1.0f; });
    def(D, "batteryState", +[](id, SEL) -> long { return 3; });
    def(D, "isBatteryMonitoringEnabled", +[](id, SEL) -> bool { return false; });
    def(D, "setBatteryMonitoringEnabled:", +[](id, SEL, bool) {});
    def(D, "isProximityMonitoringEnabled", +[](id, SEL) -> bool { return false; });
    def(D, "setProximityMonitoringEnabled:", +[](id, SEL, bool) {});
    def(D, "isMultitaskingSupported", +[](id, SEL) -> bool { return true; });
    def(D, "playInputClick", +[](id, SEL) {});
    def(D, "identifierForVendor", +[](id, SEL) -> id {
        static id uuid = nullptr;
        if (!uuid) {
            id saved = send(send_cls(class_named("NSUserDefaults"), "standardUserDefaults"), "stringForKey:", str("xnuroid.identifierForVendor"));
            if (saved) uuid = retain(send(send_cls(class_named("NSUUID"), "alloc"), "initWithUUIDString:", saved));
            if (!uuid) {
                uuid = retain(send_cls(class_named("NSUUID"), "UUID"));
                send<void>(send_cls(class_named("NSUserDefaults"), "standardUserDefaults"), "setObject:forKey:", send(uuid, "UUIDString"), str("xnuroid.identifierForVendor"));
            }
        }
        return uuid;
    });
    def(D, "uniqueIdentifier", +[](id self, SEL) -> id { return send(send(self, "identifierForVendor"), "UUIDString"); });
}

static void define_touch_event() {
    C_UITouch = def_class("UITouch", "NSObject");
    Class T = C_UITouch;
    def(T, "locationInView:", +[](id self, SEL, id v) -> CGPoint { auto* e = ext_get<TouchExt>(self); return v ? convert_to_view(v, e->loc) : e->loc; });
    def(T, "previousLocationInView:", +[](id self, SEL, id v) -> CGPoint { auto* e = ext_get<TouchExt>(self); return v ? convert_to_view(v, e->prev) : e->prev; });
    def(T, "preciseLocationInView:", +[](id self, SEL, id v) -> CGPoint { auto* e = ext_get<TouchExt>(self); return v ? convert_to_view(v, e->loc) : e->loc; });
    def(T, "precisePreviousLocationInView:", +[](id self, SEL, id v) -> CGPoint { auto* e = ext_get<TouchExt>(self); return v ? convert_to_view(v, e->prev) : e->prev; });
    def(T, "phase", +[](id self, SEL) -> long { return ext_get<TouchExt>(self)->phase; });
    def(T, "tapCount", +[](id self, SEL) -> NSUInteger { return static_cast<NSUInteger>(ext_get<TouchExt>(self)->taps); });
    def(T, "timestamp", +[](id self, SEL) -> double { return ext_get<TouchExt>(self)->timestamp; });
    def(T, "view", +[](id self, SEL) -> id { return ext_get<TouchExt>(self)->view; });
    def(T, "window", +[](id self, SEL) -> id { return ext_get<TouchExt>(self)->window; });
    def(T, "majorRadius", +[](id, SEL) -> double { return 20; });
    def(T, "majorRadiusTolerance", +[](id, SEL) -> double { return 5; });
    def(T, "force", +[](id, SEL) -> double { return 0; });
    def(T, "maximumPossibleForce", +[](id, SEL) -> double { return 0; });
    def(T, "type", +[](id, SEL) -> long { return 0; });
    def(T, "gestureRecognizers", +[](id, SEL) -> id { return arr({}); });
    def(T, "copyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });

    C_UIEvent = def_class("UIEvent", "NSObject");
    Class E = C_UIEvent;
    def(E, "allTouches", +[](id self, SEL) -> id { return send_cls(class_named("NSSet"), "setWithArray:", arr(ext_get<EventExt>(self)->touches)); });
    def(E, "touchesForView:", +[](id self, SEL, id v) -> id {
        std::vector<id> r; for (id t : ext_get<EventExt>(self)->touches) if (ext_get<TouchExt>(t)->view == v) r.push_back(t);
        return send_cls(class_named("NSSet"), "setWithArray:", arr(r));
    });
    def(E, "touchesForWindow:", +[](id self, SEL, id) -> id { return send_cls(class_named("NSSet"), "setWithArray:", arr(ext_get<EventExt>(self)->touches)); });
    def(E, "touchesForGestureRecognizer:", +[](id self, SEL, id) -> id { return send_cls(class_named("NSSet"), "setWithArray:", arr(ext_get<EventExt>(self)->touches)); });
    def(E, "timestamp", +[](id self, SEL) -> double { return ext_get<EventExt>(self)->timestamp; });
    def(E, "type", +[](id, SEL) -> long { return 0; });
    def(E, "subtype", +[](id, SEL) -> long { return 0; });
}

static void define_layers() {
    C_CALayer = def_class("CALayer", "NSObject");
    Class L = C_CALayer;
    defc(L, "layer", +[](id self, SEL) -> id { return autorelease(send(send(self, "alloc"), "init")); });
    def(L, "init", +[](id self, SEL) -> id { lx(self); return self; });
    def(L, "bounds", +[](id self, SEL) -> CGRect { return lx(self)->bounds; });
    def(L, "setBounds:", +[](id self, SEL, CGRect r) { lx(self)->bounds = r; });
    def(L, "frame", +[](id self, SEL) -> CGRect {
        auto* e = lx(self);
        return {{e->position.x - e->bounds.size.width * e->anchor.x, e->position.y - e->bounds.size.height * e->anchor.y}, e->bounds.size};
    });
    def(L, "setFrame:", +[](id self, SEL, CGRect r) {
        auto* e = lx(self);
        e->bounds.size = r.size;
        e->position = {r.origin.x + r.size.width * e->anchor.x, r.origin.y + r.size.height * e->anchor.y};
    });
    def(L, "position", +[](id self, SEL) -> CGPoint { return lx(self)->position; });
    def(L, "setPosition:", +[](id self, SEL, CGPoint p) { lx(self)->position = p; });
    def(L, "anchorPoint", +[](id self, SEL) -> CGPoint { return lx(self)->anchor; });
    def(L, "setAnchorPoint:", +[](id self, SEL, CGPoint p) { lx(self)->anchor = p; });
    def(L, "zPosition", +[](id self, SEL) -> double { return lx(self)->z; });
    def(L, "setZPosition:", +[](id self, SEL, double z) { lx(self)->z = z; });
    def(L, "opacity", +[](id self, SEL) -> float { return static_cast<float>(lx(self)->opacity); });
    def(L, "setOpacity:", +[](id self, SEL, float o) { lx(self)->opacity = o; });
    def(L, "isHidden", +[](id self, SEL) -> bool { return lx(self)->hidden; });
    def(L, "setHidden:", +[](id self, SEL, bool h) { lx(self)->hidden = h; });
    def(L, "isOpaque", +[](id self, SEL) -> bool { return lx(self)->opaque; });
    def(L, "setOpaque:", +[](id self, SEL, bool o) { lx(self)->opaque = o; });
    def(L, "contentsScale", +[](id self, SEL) -> double { return lx(self)->scale; });
    def(L, "setContentsScale:", +[](id self, SEL, double s) { lx(self)->scale = s; });
    def(L, "cornerRadius", +[](id self, SEL) -> double { return lx(self)->corner; });
    def(L, "setCornerRadius:", +[](id self, SEL, double r) { lx(self)->corner = r; });
    def(L, "masksToBounds", +[](id self, SEL) -> bool { return lx(self)->masks; });
    def(L, "setMasksToBounds:", +[](id self, SEL, bool m) { lx(self)->masks = m; });
    def(L, "contents", +[](id self, SEL) -> id { return lx(self)->contents; });
    def(L, "setContents:", +[](id self, SEL, id c) { auto* e = lx(self); id o = e->contents; e->contents = retain(c); release(o); });
    def(L, "delegate", +[](id self, SEL) -> id { return lx(self)->delegate; });
    def(L, "setDelegate:", +[](id self, SEL, id d) { lx(self)->delegate = d; });
    def(L, "sublayers", +[](id self, SEL) -> id { return arr(lx(self)->sublayers); });
    def(L, "superlayer", +[](id self, SEL) -> id { return lx(self)->superlayer; });
    def(L, "addSublayer:", +[](id self, SEL, id l) { if (!l) return; lx(self)->sublayers.push_back(retain(l)); lx(l)->superlayer = self; });
    def(L, "insertSublayer:atIndex:", +[](id self, SEL, id l, unsigned i) {
        auto& s = lx(self)->sublayers; s.insert(s.begin() + std::min<size_t>(i, s.size()), retain(l)); lx(l)->superlayer = self;
    });
    def(L, "removeFromSuperlayer", +[](id self, SEL) {
        id sup = lx(self)->superlayer;
        if (!sup) return;
        auto& s = lx(sup)->sublayers;
        auto it = std::find(s.begin(), s.end(), self);
        lx(self)->superlayer = nullptr;
        if (it != s.end()) { s.erase(it); release(self); }
    });
    for (const char* s : {"setNeedsDisplay", "display", "setNeedsLayout", "layoutIfNeeded", "layoutSublayers", "removeAllAnimations", "displayIfNeeded"})
        def(L, s, +[](id, SEL) {});
    def(L, "addAnimation:forKey:", +[](id, SEL, id, id) {});
    def(L, "removeAnimationForKey:", +[](id, SEL, id) {});
    def(L, "animationForKey:", +[](id, SEL, id) -> id { return nullptr; });
    def(L, "animationKeys", +[](id, SEL) -> id { return nullptr; });
    def(L, "presentationLayer", +[](id self, SEL) -> id { return self; });
    def(L, "modelLayer", +[](id self, SEL) -> id { return self; });
    def(L, "renderInContext:", +[](id, SEL, void*) {});
    // Borders and backgrounds are painted by the compositor, so they have to be stored.
    def(L, "setBorderWidth:", +[](id self, SEL, double w) { lx(self)->border = w; });
    def(L, "borderWidth", +[](id self, SEL) -> double { return lx(self)->border; });
    def(L, "setBorderColor:", +[](id self, SEL, id c) { auto* e = lx(self); id o = e->border_color; e->border_color = retain(c); release(o); });
    def(L, "borderColor", +[](id self, SEL) -> id { return lx(self)->border_color; });
    def(L, "setBackgroundColor:", +[](id self, SEL, id c) { auto* e = lx(self); id o = e->background; e->background = retain(c); release(o); });
    def(L, "backgroundColor", +[](id self, SEL) -> id { return lx(self)->background; });
    for (const char* s : {"setShadowOpacity:", "setShadowRadius:", "setRasterizationScale:"}) def(L, s, +[](id, SEL, double) {});
    for (const char* s : {"setShadowColor:", "setShadowPath:", "setMask:", "setName:", "setContentsGravity:",
                          "setMinificationFilter:", "setMagnificationFilter:", "setActions:", "setStyle:"})
        def(L, s, +[](id, SEL, void*) {});
    def(L, "setShadowOffset:", +[](id, SEL, CGSize) {});
    def(L, "setShouldRasterize:", +[](id, SEL, bool) {});
    def(L, "setGeometryFlipped:", +[](id, SEL, bool) {});
    def(L, "setNeedsDisplayOnBoundsChange:", +[](id, SEL, bool) {});
    def(L, "setTransform:", +[](id, SEL, const void*) {});
    def(L, "setAffineTransform:", +[](id, SEL, CGAffineTransform) {});
    def(L, "affineTransform", +[](id, SEL) -> CGAffineTransform { return {1, 0, 0, 1, 0, 0}; });
    def(L, "convertPoint:toLayer:", +[](id, SEL, CGPoint p, id) -> CGPoint { return p; });
    def(L, "convertPoint:fromLayer:", +[](id, SEL, CGPoint p, id) -> CGPoint { return p; });

    C_CAEAGLLayer = def_class("CAEAGLLayer", "CALayer");
    def(C_CAEAGLLayer, "drawableProperties", +[](id self, SEL) -> id { return lx(self)->drawable_props; });
    def(C_CAEAGLLayer, "setDrawableProperties:", +[](id self, SEL, id d) { auto* e = lx(self); id o = e->drawable_props; e->drawable_props = send(d, "copy"); release(o); });
    def(C_CAEAGLLayer, "setPresentsWithTransaction:", +[](id, SEL, bool) {});
    def_class("CAMetalLayer", "CALayer");
    Class GR = def_class("CAGradientLayer", "CALayer");
    def(GR, "setColors:", +[](id self, SEL, id c) { auto* e = lx(self); id o = e->colors; e->colors = retain(c); release(o); });
    def(GR, "colors", +[](id self, SEL) -> id { return lx(self)->colors; });
    def(GR, "setLocations:", +[](id self, SEL, id c) { auto* e = lx(self); id o = e->locations; e->locations = retain(c); release(o); });
    def(GR, "setStartPoint:", +[](id self, SEL, CGPoint p) { lx(self)->grad_start = p; });
    def(GR, "setEndPoint:", +[](id self, SEL, CGPoint p) { lx(self)->grad_end = p; });
    Class SH = def_class("CAShapeLayer", "CALayer");
    def(SH, "setPath:", +[](id self, SEL, id p) { auto* e = lx(self); id o = e->shape_path; e->shape_path = retain(p); release(o); });
    def(SH, "path", +[](id self, SEL) -> id { return lx(self)->shape_path; });
    def(SH, "setFillColor:", +[](id self, SEL, id c) { auto* e = lx(self); id o = e->fill_color; e->fill_color = retain(c); release(o); });
    def(SH, "setStrokeColor:", +[](id self, SEL, id c) { auto* e = lx(self); id o = e->stroke_color; e->stroke_color = retain(c); release(o); });
    def(SH, "setLineWidth:", +[](id self, SEL, double w) { lx(self)->line_w = w; });
    def_class("CATextLayer", "CALayer");
    def_class("CAScrollLayer", "CALayer");
    def_class("CAEmitterLayer", "CALayer");
    def_class("CAReplicatorLayer", "CALayer");

    C_CADisplayLink = def_class("CADisplayLink", "NSObject");
    Class DL = C_CADisplayLink;
    defc(DL, "displayLinkWithTarget:selector:", +[](id, SEL, id t, SEL s) -> id {
        id l = alloc(C_CADisplayLink);
        auto* e = ext_get<LinkExt>(l);
        e->target = retain(t);
        e->sel = s;
        return autorelease(l);
    });
    def(DL, "addToRunLoop:forMode:", +[](id self, SEL, id, id) { link_schedule(self); });
    def(DL, "removeFromRunLoop:forMode:", +[](id self, SEL, id, id) { link_unschedule(self); });
    def(DL, "invalidate", +[](id self, SEL) {
        auto* e = ext_get<LinkExt>(self);
        if (!e->valid) return;
        e->valid = false;
        id t = e->target;
        e->target = nullptr;
        link_unschedule(self);   // may drop the last reference (the run loop's): the link is not touched after this
        release(t);
    });
    def(DL, "isPaused", +[](id self, SEL) -> bool { return ext_get<LinkExt>(self)->paused; });
    def(DL, "paused", +[](id self, SEL) -> bool { return ext_get<LinkExt>(self)->paused; });
    def(DL, "setPaused:", +[](id self, SEL, bool p) { ext_get<LinkExt>(self)->paused = p; });
    def(DL, "frameInterval", +[](id self, SEL) -> long { return ext_get<LinkExt>(self)->interval; });
    def(DL, "setFrameInterval:", +[](id self, SEL, long n) {
        auto* e = ext_get<LinkExt>(self);
        e->interval = std::max<long>(1, n);
        if (e->scheduled) { retain(self); link_unschedule(self); link_schedule(self); release(self); }
    });
    def(DL, "preferredFramesPerSecond", +[](id self, SEL) -> long { return ext_get<LinkExt>(self)->preferred_fps; });
    def(DL, "setPreferredFramesPerSecond:", +[](id self, SEL, long n) {
        auto* e = ext_get<LinkExt>(self);
        e->preferred_fps = n;
        if (e->scheduled) { retain(self); link_unschedule(self); link_schedule(self); release(self); }
    });
    def(DL, "timestamp", +[](id self, SEL) -> double { return ext_get<LinkExt>(self)->timestamp; });
    def(DL, "targetTimestamp", +[](id self, SEL) -> double { auto* e = ext_get<LinkExt>(self); return e->timestamp + link_period(e); });
    def(DL, "duration", +[](id self, SEL) -> double { return link_period(ext_get<LinkExt>(self)); });

    Class TX = def_class("CATransaction", "NSObject");
    for (const char* s : {"begin", "commit", "flush"}) defc(TX, s, +[](id, SEL) {});
    defc(TX, "setDisableActions:", +[](id, SEL, bool) {});
    defc(TX, "setAnimationDuration:", +[](id, SEL, double) {});
    defc(TX, "setCompletionBlock:", +[](id, SEL, id b) {
        if (!b) return;
        id c = block_copy(b);
        post_main([c] { reinterpret_cast<void (*)(id)>(block_invoke_ptr(c))(c); block_release(c); });
    });
    defc(TX, "setValue:forKey:", +[](id, SEL, id, id) {});
    Class AN = def_class("CAAnimation", "NSObject");
    defc(AN, "animation", +[](id self, SEL) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
    for (const char* s : {"setDuration:", "setBeginTime:", "setRepeatCount:", "setSpeed:", "setTimeOffset:"}) def(AN, s, +[](id, SEL, double) {});
    for (const char* s : {"setDelegate:", "setTimingFunction:", "setFillMode:", "setFromValue:", "setToValue:", "setByValue:", "setValues:", "setKeyTimes:",
                          "setKeyPath:", "setType:", "setSubtype:", "setTimingFunctions:", "setAnimations:", "setCalculationMode:"})
        def(AN, s, +[](id, SEL, id) {});
    def(AN, "setRemovedOnCompletion:", +[](id, SEL, bool) {});
    def(AN, "setAutoreverses:", +[](id, SEL, bool) {});
    def(AN, "setCumulative:", +[](id, SEL, bool) {});
    def(AN, "setAdditive:", +[](id, SEL, bool) {});
    for (const char* n : {"CAPropertyAnimation", "CABasicAnimation", "CAKeyframeAnimation", "CATransition", "CAAnimationGroup", "CASpringAnimation"})
        def_class(n, std::strcmp(n, "CAPropertyAnimation") == 0 || std::strcmp(n, "CATransition") == 0 || std::strcmp(n, "CAAnimationGroup") == 0 ? "CAAnimation"
                     : std::strcmp(n, "CASpringAnimation") == 0 ? "CABasicAnimation" : "CAPropertyAnimation");
    defc(class_named("CAPropertyAnimation"), "animationWithKeyPath:", +[](id self, SEL, id) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
    Class TF = def_class("CAMediaTimingFunction", "NSObject");
    defc(TF, "functionWithName:", +[](id self, SEL, id) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
    defc(TF, "functionWithControlPoints::::", +[](id self, SEL, float, float, float, float) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
}

static void define_colors_fonts() {
    C_UIColor = def_class("UIColor", "NSObject");
    Class C = C_UIColor;
    defc(C, "colorWithRed:green:blue:alpha:", +[](id, SEL, double r, double g, double b, double a) -> id { return color(r, g, b, a); });
    defc(C, "colorWithWhite:alpha:", +[](id, SEL, double w, double a) -> id { return color(w, w, w, a); });
    defc(C, "colorWithHue:saturation:brightness:alpha:", +[](id, SEL, double h, double s, double v, double a) -> id {
        double r = v, g = v, b = v;
        if (s > 0) {
            double hh = std::fmod(h * 6, 6.0);
            int i = static_cast<int>(hh);
            double f = hh - i, p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
            switch (i) { case 0: r = v; g = t; b = p; break; case 1: r = q; g = v; b = p; break; case 2: r = p; g = v; b = t; break;
                         case 3: r = p; g = q; b = v; break; case 4: r = t; g = p; b = v; break; default: r = v; g = p; b = q; }
        }
        return color(r, g, b, a);
    });
    defc(C, "colorWithCGColor:", +[](id, SEL, id c) -> id {
        double v[4] = {0, 0, 0, 1};
        using get_components = const double* (*)(id);
        if (void* sym = app::resolve_symbol("_CGColorGetComponents")) {
            const double* got = reinterpret_cast<get_components>(sym)(c);
            if (got) for (int i = 0; i < 4; ++i) v[i] = got[i];
        }
        return color(v[0], v[1], v[2], v[3]);
    });
    defc(C, "colorWithPatternImage:", +[](id, SEL, id img) -> id { id c = color(0.5, 0.5, 0.5, 1); clx(c)->pattern = retain(img); return c; });
#define NAMED_COLOR(name, r, g, b, a) defc(C, name, +[](id, SEL) -> id { return color(r, g, b, a); });
    NAMED_COLOR("blackColor", 0, 0, 0, 1)
    NAMED_COLOR("whiteColor", 1, 1, 1, 1)
    NAMED_COLOR("clearColor", 0, 0, 0, 0)
    NAMED_COLOR("redColor", 1, 0, 0, 1)
    NAMED_COLOR("greenColor", 0, 1, 0, 1)
    NAMED_COLOR("blueColor", 0, 0, 1, 1)
    NAMED_COLOR("grayColor", 0.5, 0.5, 0.5, 1)
    NAMED_COLOR("lightGrayColor", 2.0 / 3, 2.0 / 3, 2.0 / 3, 1)
    NAMED_COLOR("darkGrayColor", 1.0 / 3, 1.0 / 3, 1.0 / 3, 1)
    NAMED_COLOR("yellowColor", 1, 1, 0, 1)
    NAMED_COLOR("orangeColor", 1, 0.5, 0, 1)
    NAMED_COLOR("purpleColor", 0.5, 0, 0.5, 1)
    NAMED_COLOR("brownColor", 0.6, 0.4, 0.2, 1)
    NAMED_COLOR("cyanColor", 0, 1, 1, 1)
    NAMED_COLOR("magentaColor", 1, 0, 1, 1)
    NAMED_COLOR("groupTableViewBackgroundColor", 0.94, 0.94, 0.96, 1)
    NAMED_COLOR("scrollViewTexturedBackgroundColor", 0.4, 0.4, 0.4, 1)
#undef NAMED_COLOR
    def(C, "initWithRed:green:blue:alpha:", +[](id self, SEL, double r, double g, double b, double a) -> id {
        auto* e = clx(self); e->r = r; e->g = g; e->b = b; e->a = a; return self;
    });
    def(C, "initWithWhite:alpha:", +[](id self, SEL, double w, double a) -> id { auto* e = clx(self); e->r = e->g = e->b = w; e->a = a; return self; });
    def(C, "CGColor", +[](id self, SEL) -> id {
        double c[4] = {0, 0, 0, 1};
        color_components(self, c);
        return cg_color(c[0], c[1], c[2], c[3]);
    });
    def(C, "colorWithAlphaComponent:", +[](id self, SEL, double a) -> id { auto* e = clx(self); return color(e->r, e->g, e->b, a); });
    def(C, "getRed:green:blue:alpha:", +[](id self, SEL, double* r, double* g, double* b, double* a) -> bool {
        auto* e = clx(self); if (r) *r = e->r; if (g) *g = e->g; if (b) *b = e->b; if (a) *a = e->a; return true;
    });
    def(C, "getWhite:alpha:", +[](id self, SEL, double* w, double* a) -> bool { auto* e = clx(self); if (w) *w = (e->r + e->g + e->b) / 3; if (a) *a = e->a; return true; });
    def(C, "isEqual:", +[](id self, SEL, id o) -> bool {
        ColorExt* a = ext_as<ColorExt>(self); ColorExt* b = ext_as<ColorExt>(o);
        return self == o || (a && b && a->r == b->r && a->g == b->g && a->b == b->b && a->a == b->a);
    });
    def(C, "copyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });
    for (const char* s : {"set", "setFill", "setStroke"}) def(C, s, +[](id, SEL) {});

    C_UIFont = def_class("UIFont", "NSObject");
    Class F = C_UIFont;
    defc(F, "systemFontOfSize:", +[](id, SEL, double s) -> id { return font("Helvetica", s, false); });
    defc(F, "boldSystemFontOfSize:", +[](id, SEL, double s) -> id { return font("Helvetica-Bold", s, true); });
    defc(F, "italicSystemFontOfSize:", +[](id, SEL, double s) -> id { return font("Helvetica-Oblique", s, false); });
    defc(F, "systemFontOfSize:weight:", +[](id, SEL, double s, double w) -> id { return font("Helvetica", s, w > 0.2); });
    defc(F, "fontWithName:size:", +[](id, SEL, id n, double s) -> id { return font(utf8(n), s, utf8(n).find("Bold") != std::string::npos); });
    defc(F, "preferredFontForTextStyle:", +[](id, SEL, id) -> id { return font("Helvetica", 17, false); });
    defc(F, "systemFontSize", +[](id, SEL) -> double { return 14; });
    defc(F, "labelFontSize", +[](id, SEL) -> double { return 17; });
    defc(F, "buttonFontSize", +[](id, SEL) -> double { return 18; });
    defc(F, "smallSystemFontSize", +[](id, SEL) -> double { return 12; });
    defc(F, "familyNames", +[](id, SEL) -> id { return arr({str("Helvetica")}); });
    defc(F, "fontNamesForFamilyName:", +[](id, SEL, id) -> id { return arr({str("Helvetica"), str("Helvetica-Bold")}); });
    def(F, "pointSize", +[](id self, SEL) -> double { return ext_get<FontExt>(self)->size; });
    def(F, "fontName", +[](id self, SEL) -> id { return str(ext_get<FontExt>(self)->name); });
    def(F, "familyName", +[](id, SEL) -> id { return str("Helvetica"); });
    def(F, "lineHeight", +[](id self, SEL) -> double { return std::ceil(ext_get<FontExt>(self)->size * 1.2); });
    def(F, "ascender", +[](id self, SEL) -> double { return ext_get<FontExt>(self)->size * 0.95; });
    def(F, "descender", +[](id self, SEL) -> double { return -ext_get<FontExt>(self)->size * 0.25; });
    def(F, "capHeight", +[](id self, SEL) -> double { return ext_get<FontExt>(self)->size * 0.7; });
    def(F, "xHeight", +[](id self, SEL) -> double { return ext_get<FontExt>(self)->size * 0.5; });
    def(F, "leading", +[](id, SEL) -> double { return 0; });
    def(F, "fontWithSize:", +[](id self, SEL, double s) -> id { auto* e = ext_get<FontExt>(self); return font(e->name, s, e->bold); });
    def(F, "copyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });
    // UIFontDescriptor: the guest's keypad asks every label font for its descriptor (`-[UIFont fontDescriptor]`
    // answered nil before, and the layout loop abandoned the remaining keys right after the second label was built),
    // then rebuilds a scaled font from it. Both directions keep the name and weight, so the rebuilt font still has a
    // point size the label can draw with.
    C_UIFontDescriptor = def_class("UIFontDescriptor", "NSObject");
    Class FD = C_UIFontDescriptor;
    static auto descriptor_of = [](id src, double size_override) -> id {
        FontExt* e = ext_as<FontExt>(src);
        id d = alloc(C_UIFontDescriptor);
        auto* de = ext_get<FontExt>(d);
        de->name = e ? e->name : std::string("Helvetica");
        de->size = size_override > 0 ? size_override : (e ? e->size : 12.0);
        de->bold = e ? e->bold : false;
        return autorelease(d);
    };
    def(F, "fontDescriptor", +[](id self, SEL) -> id { return descriptor_of(self, 0); });
    defc(F, "fontWithDescriptor:size:", +[](id, SEL, id d, double s) -> id {
        FontExt* e = ext_as<FontExt>(d);
        if (!e) return font("Helvetica", s > 0 ? s : 12.0, false);
        return font(e->name, s > 0 ? s : e->size, e->bold);
    });
    def(FD, "fontDescriptorWithSize:", +[](id self, SEL, double s) -> id { return descriptor_of(self, s); });
    def(FD, "fontDescriptorWithSymbolicTraits:", +[](id self, SEL, uint32_t) -> id { return retain(self); });
    def(FD, "pointSize", +[](id self, SEL) -> double { return ext_as<FontExt>(self) ? ext_as<FontExt>(self)->size : 12.0; });
    def(FD, "fontAttributes", +[](id, SEL) -> id {
        // Only the presence of the dictionary matters to this app; the name/size travel in the descriptor object.
        return send_cls(class_named("NSMutableDictionary"), "dictionary");
    });
    def(FD, "copyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });

    // NSString (UIStringDrawing): sizes are estimates; drawing is not rendered
    Class S = class_named("NSString");
    def(S, "sizeWithFont:", +[](id self, SEL, id f) -> CGSize { return text_size(self, f, 0); });
    def(S, "sizeWithFont:forWidth:lineBreakMode:", +[](id self, SEL, id f, double w, long) -> CGSize { CGSize s = text_size(self, f, 0); s.width = std::min(s.width, w); return s; });
    def(S, "sizeWithFont:constrainedToSize:", +[](id self, SEL, id f, CGSize max) -> CGSize { return text_size(self, f, max.width); });
    def(S, "sizeWithFont:constrainedToSize:lineBreakMode:", +[](id self, SEL, id f, CGSize max, long) -> CGSize { return text_size(self, f, max.width); });
    def(S, "sizeWithFont:minFontSize:actualFontSize:forWidth:lineBreakMode:", +[](id self, SEL, id f, double, double* actual, double w, long) -> CGSize {
        if (actual) *actual = font_size(f);
        CGSize s = text_size(self, f, 0); s.width = std::min(s.width, w); return s;
    });
    def(S, "sizeWithAttributes:", +[](id self, SEL, id attrs) -> CGSize { return text_size(self, dict_get(attrs, "NSFont"), 0); });
    def(S, "boundingRectWithSize:options:attributes:context:", +[](id self, SEL, CGSize max, NSUInteger, id attrs, id) -> CGRect {
        return {{0, 0}, text_size(self, dict_get(attrs, "NSFont"), max.width)};
    });
    def(S, "drawAtPoint:withFont:", +[](id self, SEL, CGPoint, id f) -> CGSize { return text_size(self, f, 0); });
    def(S, "drawAtPoint:forWidth:withFont:lineBreakMode:", +[](id self, SEL, CGPoint, double w, id f, long) -> CGSize { CGSize s = text_size(self, f, 0); s.width = std::min(s.width, w); return s; });
    def(S, "drawAtPoint:forWidth:withFont:fontSize:lineBreakMode:baselineAdjustment:", +[](id self, SEL, CGPoint, double w, id f, double, long, long) -> CGSize {
        CGSize s = text_size(self, f, 0); s.width = std::min(s.width, w); return s;
    });
    def(S, "drawInRect:withFont:", +[](id self, SEL, CGRect r, id f) -> CGSize { return text_size(self, f, r.size.width); });
    def(S, "drawInRect:withFont:lineBreakMode:", +[](id self, SEL, CGRect r, id f, long) -> CGSize { return text_size(self, f, r.size.width); });
    def(S, "drawInRect:withFont:lineBreakMode:alignment:", +[](id self, SEL, CGRect r, id f, long, long) -> CGSize { return text_size(self, f, r.size.width); });
    def(S, "drawAtPoint:withAttributes:", +[](id, SEL, CGPoint, id) {});
    def(S, "drawInRect:withAttributes:", +[](id, SEL, CGRect, id) {});
}

namespace {
// LOADER_UI_SELFTEST=<ppm>: build a small UIView tree with the ordinary runtime calls and compose it. Nothing here is
// any app's UI — it exists so the compositor itself (frames, text, images, clipping, layer borders, CAShapeLayer,
// CAGradientLayer, drawRect:) can be verified on a device where the target app does not reach its first screen yet.
void ui_selftest(const char* path) {
    // A guest app is running (run_emu.sh always sets LOADER_GAME_DIR): the point of the run is the app's own first
    // screen, so arm the dump and skip this demo tree entirely. Otherwise the dump below fires before the app exists
    // and the capture is host-drawn (the UIWindow 0x50010188 / SelftestDrawView tree), which cannot count as the
    // app rendering anything.
    if (std::getenv("LOADER_GAME_DIR")) {
        g_ui_dump_path = path;
        log("ui selftest: armed %s for the app's own window (demo tree skipped)", path);
        return;
    }
    const Screen& s = screen();
    const double W = std::min(480.0, s.w_pt), H = std::min(320.0, s.h_pt);
    id win = send(send_cls(class_named("UIWindow"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {W, H}});
    if (!win) {
        log("ui selftest: no UIWindow class");
        return;
    }
    vx(win)->background = retain(color(0.93, 0.94, 0.97, 1));
    send<void>(win, "makeKeyAndVisible");

    auto view_at = [](CGRect f) -> id { return send(send_cls(class_named("UIView"), "alloc"), "initWithFrame:", f); };
    auto label_at = +[](CGRect f, id txt, double size, id col, long align) -> id {
        id l = send(send_cls(class_named("UILabel"), "alloc"), "initWithFrame:", f);
        set_prop(l, "text", txt);
        set_prop(l, "font", font("Helvetica", size, false));
        set_prop(l, "textColor", col);
        vx(l)->text_align = align;
        return l;
    };

    // 1. rounded, bordered, clipping card with two labels and an overflowing child
    id card = view_at(CGRect{{16, 14}, {W - 32, 108}});
    send<void>(card, "setBackgroundColor:", color(1, 1, 1, 1));
    send<void>(card, "setClipsToBounds:", true);
    {
        id lay = send(card, "layer");
        send<void>(lay, "setCornerRadius:", 12.0);
        send<void>(lay, "setBorderWidth:", 2.0);
        send<void>(lay, "setBorderColor:", cg_color(0.22, 0.27, 0.36, 1));
    }
    send<void>(card, "addSubview:", label_at(CGRect{{14, 8}, {240, 26}}, str("UILabel 0123"), 19, color(0.08, 0.09, 0.12, 1), 0));
    send<void>(card, "addSubview:", label_at(CGRect{{14, 40}, {W - 60, 22}}, str("centered text"), 15, color(0.16, 0.45, 0.9, 1), 1));
    id spill = view_at(CGRect{{W - 60, 70}, {90, 70}});   // sticks out of the card: must be clipped away
    send<void>(spill, "setBackgroundColor:", color(0.95, 0.3, 0.3, 1));
    send<void>(card, "addSubview:", spill);
    send<void>(win, "addSubview:", card);

    // 2. a UIButton with a title, and an image view whose image came out of a CoreGraphics context
    id btn = send(send_cls(class_named("UIButton"), "alloc"), "initWithFrame:", CGRect{{16, 134}, {120, 44}});
    send<void>(btn, "setBackgroundColor:", color(0.12, 0.42, 0.86, 1));
    send<void>(send(btn, "layer"), "setCornerRadius:", 8.0);
    send<void>(btn, "setTitle:forState:", str("7"), 0);
    set_prop(btn, "titleColor", color(1, 1, 1, 1));
    set_prop(send(btn, "titleLabel"), "font", font("Helvetica", 24, true));
    send<void>(win, "addSubview:", btn);

    id ictx = cg_bitmap_context(48, 48, 1.0);
    {
        double bgc[4] = {0.2, 0.8, 0.9, 1};
        id p = cg_path_new();
        path_rect(p, CGRect{{0, 0}, {48, 48}});
        cg_fill_path_obj(ictx, p, false, bgc, 1);
        double fgc[4] = {1, 0.9, 0.2, 1};
        id e = cg_path_new();
        path_ellipse(e, CGRect{{10, 10}, {28, 28}});
        cg_fill_path_obj(ictx, e, false, fgc, 1);
    }
    id img = send_cls(class_named("UIImage"), "imageWithCGImage:", cg_context_image(ictx));
    id iv = send(send_cls(class_named("UIImageView"), "alloc"), "initWithFrame:", CGRect{{152, 134}, {100, 44}});
    send<void>(iv, "setBackgroundColor:", color(0.85, 0.87, 0.9, 1));
    set_prop(iv, "image", img);
    vx(iv)->content_mode = 1;   // scaleAspectFit: the square image must letterbox inside the wide view
    send<void>(win, "addSubview:", iv);

    // 3. a view that paints itself in drawRect:
    static Class C_draw = def_class("SelftestDrawView", "UIView");
    if (C_draw) {
        def(C_draw, "drawRect:", +[](id, SEL, CGRect r) {
            id ctx = uigraphics_current();
            if (!ctx) return;
            double blue[4] = {0.15, 0.6, 0.95, 1};
            id bar = cg_path_new();
            path_rect(bar, CGRect{{8, 8}, {r.size.width - 16, 26}});
            cg_fill_path_obj(ctx, bar, false, blue, 1);
            double orange[4] = {0.95, 0.4, 0.2, 1};
            id dot = cg_path_new();
            path_ellipse(dot, CGRect{{12, 44}, {44, 44}});
            cg_fill_path_obj(ctx, dot, false, orange, 1);
            double dark[4] = {0.1, 0.1, 0.16, 1};
            id zig = cg_path_new();
            path_move(zig, {72, 40});
            path_line(zig, {r.size.width - 24, 40});
            path_line(zig, {r.size.width - 24, 80});
            cg_stroke_path_obj(ctx, zig, dark, 3, 1);
        });
        id dv = send(send_cls(C_draw, "alloc"), "initWithFrame:", CGRect{{16, 186}, {W - 32, 88}});
        send<void>(dv, "setBackgroundColor:", color(1, 1, 1, 1));
        send<void>(win, "addSubview:", dv);
    }

    // 4. CAShapeLayer and CAGradientLayer as a view's backing layer
    static Class C_shape = def_class("SelftestShapeView", "UIView");
    defc(C_shape, "layerClass", +[](id, SEL) -> id { return reinterpret_cast<id>(class_named("CAShapeLayer")); });
    id sv = send(send_cls(C_shape, "alloc"), "initWithFrame:", CGRect{{16, 262}, {48, 48}});
    {
        id sl = send(sv, "layer");
        id sp = cg_path_new();
        path_ellipse(sp, CGRect{{4, 4}, {40, 40}});
        send<void>(sl, "setPath:", sp);
        send<void>(sl, "setFillColor:", cg_color(0.85, 0.75, 1, 0.6));
        send<void>(sl, "setStrokeColor:", cg_color(0.45, 0.2, 0.8, 1));
        send<void>(sl, "setLineWidth:", 5.0);
    }
    send<void>(win, "addSubview:", sv);

    static Class C_grad = def_class("SelftestGradientView", "UIView");
    defc(C_grad, "layerClass", +[](id, SEL) -> id { return reinterpret_cast<id>(class_named("CAGradientLayer")); });
    id gv = send(send_cls(C_grad, "alloc"), "initWithFrame:", CGRect{{76, 262}, {W - 92, 48}});
    {
        id gl = send(gv, "layer");
        std::vector<id> cs = {cg_color(0.1, 0.25, 0.85, 1), cg_color(0.95, 0.9, 0.25, 1)};
        send<void>(gl, "setColors:", arr(cs));
        send<void>(gl, "setStartPoint:", CGPoint{0, 0.5});
        send<void>(gl, "setEndPoint:", CGPoint{1, 0.5});
    }
    send<void>(win, "addSubview:", gv);

    log("ui selftest: window %gx%g with %zu subviews", W, H, vx(win)->subviews.size());
    g_ui_dump_path = path;
    ui_present();
}
}  // namespace

void init_uikit() {
    // Close the selftest capture gate before the first run-loop pass: the frame hook presents at the top of every pass,
    // and that very first present is what preempts the app's own view construction (runs 134-141 sized the keypad zero
    // times, against once in run 130 where no present ran before the guest's layout).
    if (std::getenv("LOADER_UI_SELFTEST")) g_capture_gate = false;
    define_view_class();
    define_controls();
    define_window_vc_app();
    define_screen_device();
    define_touch_event();
    define_layers();
    define_colors_fonts();
    init_scenekit();   // app_scenekit.cpp: SCNView/SceneKit stand-ins, before any guest class import binds
    Class SB = def_class("UIStoryboard", "NSObject");
    struct SbExt : Ext { std::string name; };
    defc(SB, "storyboardWithName:bundle:", +[](id, SEL, id n, id) -> id { id s = alloc(class_named("UIStoryboard")); ext_get<SbExt>(s)->name = utf8(n); return autorelease(s); });
    def(SB, "instantiateInitialViewController", +[](id self, SEL) -> id { return nib_instantiate_storyboard_initial(ext_get<SbExt>(self)->name); });
    def(SB, "instantiateViewControllerWithIdentifier:", +[](id, SEL, id i) -> id { log("instantiateViewControllerWithIdentifier:%s not supported", utf8(i).c_str()); return nullptr; });
    Class DOC = def_class("UIDocument", "NSObject");
    struct DocExt : Ext { id url = nullptr; long state = 0; ~DocExt() override { release(url); } };
    def(DOC, "initWithFileURL:", +[](id self, SEL, id u) -> id { ext_get<DocExt>(self)->url = retain(u); return self; });
    def(DOC, "fileURL", +[](id self, SEL) -> id { return ext_get<DocExt>(self)->url; });
    def(DOC, "documentState", +[](id self, SEL) -> long { return ext_get<DocExt>(self)->state; });
    def(DOC, "openWithCompletionHandler:", +[](id self, SEL, id h) {
        id url = ext_get<DocExt>(self)->url;
        id data = send_cls(class_named("NSData"), "dataWithContentsOfURL:", url);
        bool ok = data && send<bool>(self, "loadFromContents:ofType:error:", data, static_cast<id>(nullptr), static_cast<id*>(nullptr));
        if (h) { id c = block_copy(h); post_main([c, ok] { reinterpret_cast<void (*)(id, bool)>(block_invoke_ptr(c))(c, ok); block_release(c); }); }
    });
    def(DOC, "saveToURL:forSaveOperation:completionHandler:", +[](id self, SEL, id u, long, id h) {
        id contents = send(self, "contentsForType:error:", static_cast<id>(nullptr), static_cast<id*>(nullptr));
        bool ok = contents && send<bool>(contents, "writeToURL:atomically:", u, 1);
        if (h) { id c = block_copy(h); post_main([c, ok] { reinterpret_cast<void (*)(id, bool)>(block_invoke_ptr(c))(c, ok); block_release(c); }); }
    });
    def(DOC, "closeWithCompletionHandler:", +[](id, SEL, id h) {
        if (h) { id c = block_copy(h); post_main([c] { reinterpret_cast<void (*)(id, bool)>(block_invoke_ptr(c))(c, true); block_release(c); }); }
    });
    def(DOC, "updateChangeCount:", +[](id self, SEL, long) {
        retain(self);
        post_main([self] {
            id url = ext_get<DocExt>(self)->url;
            id contents = send(self, "contentsForType:error:", static_cast<id>(nullptr), static_cast<id*>(nullptr));
            if (contents) send<bool>(contents, "writeToURL:atomically:", url, 1);
            release(self);
        }, 1.0);
    });
    def(DOC, "hasUnsavedChanges", +[](id, SEL) -> bool { return false; });
    def(DOC, "loadFromContents:ofType:error:", +[](id, SEL, id, id, id*) -> bool { return true; });
    def(DOC, "contentsForType:error:", +[](id, SEL, id, id*) -> id { return nullptr; });
    def(DOC, "handleError:userInteractionPermitted:", +[](id, SEL, id, bool) {});
    def(DOC, "fileType", +[](id, SEL) -> id { return nullptr; });
    def(DOC, "localizedName", +[](id self, SEL) -> id { return send(ext_get<DocExt>(self)->url, "lastPathComponent"); });
    Class PB = def_class("UIPasteboard", "NSObject");
    defc(PB, "generalPasteboard", +[](id self, SEL) -> id { static id pb = alloc(reinterpret_cast<Class>(self)); return pb; });
    defc(PB, "pasteboardWithName:create:", +[](id self, SEL, id, bool) -> id { static id pb = alloc(reinterpret_cast<Class>(self)); return pb; });
    def(PB, "string", +[](id, SEL) -> id { return nullptr; });
    def(PB, "setString:", +[](id, SEL, id) {});
    def(PB, "setPersistent:", +[](id, SEL, bool) {});
    def(PB, "dataForPasteboardType:", +[](id, SEL, id) -> id { return nullptr; });
    def(PB, "setData:forPasteboardType:", +[](id, SEL, id, id) {});
    def(PB, "items", +[](id, SEL) -> id { return arr({}); });
    if (const char* st = getenv("LOADER_UI_SELFTEST")) ui_selftest(st);
}

// ---------------------------------------------------------------------------------------------------------------
// C symbols
// ---------------------------------------------------------------------------------------------------------------
extern "C" double app_CACurrentMediaTime() { return now_s(); }

static id* new_const_string(const char* s) {
    id* slot = new id;
    *slot = str_new(s);
    return slot;
}

// `NSString *const` data constants the guest imports by symbol. The armv7 loader binds such an import to the address of
// a guest-visible cell and needs the object to put in it, so it asks for the value by the import's own symbol instead
// of walking this map itself.
static std::unordered_map<std::string, id>* g_const_string_by_symbol = nullptr;

static id* const_string_symbol(std::unordered_map<std::string, void*>& m, const char* symbol, const char* value) {
    id* slot = new id;
    *slot = str_new(value);
    m[symbol] = slot;
    if (!g_const_string_by_symbol) g_const_string_by_symbol = new std::unordered_map<std::string, id>();
    (*g_const_string_by_symbol)[symbol] = *slot;
    return slot;
}

extern "C" uint32_t app_armv7_data_const_string(const char* symbol) {
    if (!symbol || !*symbol || !g_const_string_by_symbol) return 0;
    auto it = g_const_string_by_symbol->find(symbol);
    if (it == g_const_string_by_symbol->end()) return 0;
    const uintptr_t p = reinterpret_cast<uintptr_t>(it->second);
    // A 32-bit guest can only name a low address, and the object has to be one the interpreter already treats as guest
    // memory (every host object is minted from the low arena, which shim registers). Anything else is not answerable.
    if (!p || p > 0xFFFFFFFFull) return 0;
    return static_cast<uint32_t>(p);
}

static bool app_swift_false_return(void*, void*, void*, void*) { return false; }

extern "C" void* app_swift_objc_vwt_addr();

// Metadata for the Dispatch overlay's payload-less option enums. The Android overlay does not export these accessors;
// the app only stores them in a queue's initializer, so a one-byte tiny-enum metadata answers every layout query.
// Constructors whose real storage lives in Darwin-only overlays are answered with a plain runtime object: the guest
// retains and releases the result, which a zero answer would turn into a dealloc through metadata address 0.
static void* app_swift_dummy_object() {
    Class c = class_named("NSObject");
    return c ? reinterpret_cast<void*>(alloc(c)) : nullptr;
}

static void* app_swift_small_enum_metadata() {
    // Destructor slot at [-16] and value witness table at [-8]: the runtime's dealloc branches through the
    // destructor, and an empty slot would send it to address 0.
    static struct { void* dtor; void* vwt; uintptr_t meta[8]; } block = {
        reinterpret_cast<void*>(&app_swift_zero_return), nullptr, {0x201, 0, 0, 0, 1, 1, 0, 0}};
    if (!block.vwt) block.vwt = app_swift_objc_vwt_addr();
    return block.meta;
}

// `fatalError` reaches the real libswiftCore assertionFailure, which reports and then traps. Reporting is enough:
// returning lets the caller carry on with a default value instead of aborting the whole app on a missing plist key.
// Reports which precondition fired, then returns: the caller's next instruction is the trap, so the message is the
// only diagnostic a swallow that does not help would leave behind.
extern "C" void app_swift_assertion_failure(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                           uint32_t a5) {
    if (getenv("LOADER_TRACE_ASSERT"))
        log("assertionFailure args: %#llx %#llx %#llx %#llx %#llx %#x", static_cast<unsigned long long>(a0),
            static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
            static_cast<unsigned long long>(a3), static_cast<unsigned long long>(a4), a5);
    const uint64_t msg_p = a0, msg_c = a1, file_p = a2, file_c = a3, line = a4;
    auto as_text = [](uint64_t p, uint64_t c) -> std::string {
        if (p < 0x10000) return std::string();
        const uint64_t n = c & 0x7FFFFFFFFFFFFFFFULL;
        if (n > 0 && n <= 400) {
            std::string s(reinterpret_cast<const char*>(p), static_cast<size_t>(n));
            for (unsigned char ch : s)
                if (ch < 0x20 || ch > 0x7E) { s.clear(); break; }
            if (!s.empty()) return s;
        }
        // StaticString with the indirect flag, or a plain C string: read what is printable at the pointer.
        std::string s;
        for (size_t i = 0; i < 200; ++i) {
            const char ch = reinterpret_cast<const char*>(p)[i];
            if (!ch) break;
            if (static_cast<unsigned char>(ch) < 0x20 || static_cast<unsigned char>(ch) > 0x7E) { s.clear(); break; }
            s.push_back(ch);
        }
        return s;
    };
    // A Swift `fatalError("...")` reaches here as (StaticString "Fatal error", the message, file, line): the message
    // arrives either as a small string in its own word pair or indirectly, behind a pointer with bit 63 set.
    std::string reason = as_text(a4 & 0x7FFFFFFFFFFFFFFFULL, a5);
    std::string direct = as_text(file_p, file_c);
    if (direct.size() > reason.size()) reason = direct;
    log("Swift assertionFailure swallowed: \"%s\"%s%s at %s:%llu (continuing)", as_text(msg_p, msg_c).c_str(),
        reason.empty() ? "" : ": ", reason.c_str(), as_text(file_p, file_c).c_str(),
        static_cast<unsigned long long>(line));
}

// Dictionary<->NSDictionary bridging has no lazy answer here. `Dictionary<String, Any>` is `guaranteedNative`
// (neither key nor value is a class), so the compiler removes the cocoa branch from every inlined subscript and the
// Darwin overlay would copy the whole dictionary into native storage with real String keys and real hashes. Native
// storage we fabricate cannot satisfy that (its keys must hash and compare inside libswiftCore), and a cocoa word
// (`pointer | 1 << 62`) makes the inlined find() read the tag as a bucket pointer.
//
// The app only reads keys it wrote itself, so a fresh install's answer -- an empty dictionary -- is both legal for
// every code path and exactly what this launch expects. `__RawDictionaryStorage.empty` is the runtime's own empty
// singleton, so no layout is assumed anywhere.
// The symbol returns Void and writes the bridged dictionary through its `result:` pointer (x1); returning it in x0 left
// the caller's buffer untouched, so every bridged dictionary was whatever the caller had there.
// Called as `_unconditionallyBridgeFromObjectiveC(_:result:)`. Its result word comes back in x0: the pointer in x1 is
// NOT a writable result buffer here (writing through it faults, in a mapped read-only page), so the answer is the return
// value only. Callers that read the bridged dictionary from x0 get it.
// ---- a real NSDictionary -> Swift Dictionary bridge -------------------------------------------------------------
// `_NativeDictionary.find` as the app inlines it (image+0x39308) indexes a bucket with `hash & ~(~0 << _scale)`
// (_scale is the byte at storage+0x20), tests `_buckets[bucket/64] >> (bucket%64) & 1` (bitmap inline at +0x40), compares
// the 16-byte String at `_rawKeys + bucket*16` (+0x30), reads the 32-byte `Any` at `_rawValues + bucket*32` (+0x38), and
// walks bucket+1 until it meets an unoccupied bucket; `_count` is at +0x10.
//
// Hashes are forced to 0 (`Hasher._finalize`, which the app imports, is shimmed to return 0), so every lookup starts at
// bucket 0 and walks 0, 1, 2, ...: entries go in slots 0..N-1 in order, and the first unoccupied bucket (N) ends the walk
// for a key that is not there. No hashing, no padding, and `_count` stays consistent with the occupied buckets.
namespace app_dict {

std::vector<uint64_t> g_storage;   // fabricated storages live for the session
extern "C" uint64_t g_dict_cur_storage;   // defined below; the resize thunk compares against it
extern "C" uint64_t g_dict_keys, g_dict_vals, g_dict_count, g_dict_capacity;

uint64_t storage_metadata() {
    static uint64_t meta = 0;
    if (!meta) {
        using fn_t = uint64_t (*)();
        auto f = reinterpret_cast<fn_t>(app::swift_runtime_symbol("$ss22__RawDictionaryStorageCMa"));
        if (f) meta = f();
    }
    return meta;
}

uint64_t string_metadata() {
    static uint64_t meta = 0;
    if (!meta) meta = reinterpret_cast<uint64_t>(app::swift_runtime_symbol("$sSSN"));
    return meta;
}

// A String in the app's ABI: up to 15 bytes inline (tag 0xE0 | count in the top byte of the second word), otherwise an
// immortal reference -- `_countAndFlags = 0xD000... | count`, `_object = 0x8000... | bytes`, the same pair the app's own
// literals use (image+0x7273ac). The bytes are strdup'ed once and never freed.
void make_string(uint64_t out[2], const std::string& s) {
    out[0] = out[1] = 0;
    if (s.size() <= 15) {
        char buf[16] = {0};
        std::memcpy(buf, s.data(), std::min<size_t>(s.size(), 15));
        std::memcpy(out, buf, 8);
        std::memcpy(reinterpret_cast<char*>(out) + 8, buf + 8, 7);
        out[1] |= (0xE0ull | s.size()) << 56;
        return;
    }
    // Darwin's immortal form stores `utf8_start - 0x20`, so the runtime can bias heap storage (a 32-byte object header)
    // and literals through the same `+0x20`. Keep the same convention here: the text starts 0x20 into the allocation.
    char* p = static_cast<char*>(calloc(1, s.size() + 0x21));
    std::memcpy(p + 0x20, s.c_str(), s.size());
    out[0] = 0xD000000000000000ull | s.size();
    out[1] = 0x8000000000000000ull | reinterpret_cast<uint64_t>(p);
}

// The 32-byte `Any` holding a String: 16 bytes of String, 8 zero, then String's type metadata, so the app's
// `dict[key] as? String` matches metadata-for-metadata and needs no bridging step.
// Always the immortal reference form, never the 0xEx small-string tagging. A value handed back from a framework getter
// crosses into libswiftCore (hashing, decoding, copying), which only knows the Darwin 0xD0/bit-63 layout, so the
// reference form is the one both sides read the same way.
void make_string_ref(uint64_t out[2], const std::string& s) {
    char* p = static_cast<char*>(calloc(1, s.size() + 0x21));
    std::memcpy(p + 0x20, s.c_str(), s.size());
    out[0] = 0xD000000000000000ull | s.size();
    out[1] = 0x8000000000000000ull | reinterpret_cast<uint64_t>(p);
}

void make_string_any(uint8_t* out, const std::string& s) {
    uint64_t words[2];
    make_string(words, s);
    std::memset(out, 0, 32);
    std::memcpy(out, words, 16);
    *reinterpret_cast<uint64_t*>(out + 24) = string_metadata();
}

std::string value_text(id v) {
    if (!v) return std::string();
    std::string s = utf8(v);
    if (!s.empty()) return s;
    char buf[40];
    if (is_kind(v, "NSNumber")) {
        std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(num_ival(v)));
        return buf;
    }
    return std::string();
}

uint64_t build(id nsdict) {
    const auto pairs = dict_entries(nsdict);
    const size_t n = pairs.size();
    const uint64_t meta = storage_metadata();
    if (n == 0 || !meta || !string_metadata()) return 0;
    size_t buckets = 8;
    while (buckets < n + 1) buckets <<= 1;
    // `_capacity` is three quarters of the bucket count; staying below it keeps the runtime from wanting to resize a table
    // that never changes (`_count >= _capacity` is what triggers the grow path).
    while (buckets / 4 * 3 < n + 1) buckets <<= 1;
    unsigned scale = 0;
    while ((1ull << scale) < buckets) ++scale;
    const size_t words = buckets / 64;
    uint8_t* obj = static_cast<uint8_t*>(calloc(1, 0x40 + words * 8));
    uint8_t* keys = static_cast<uint8_t*>(calloc(buckets, 16));
    uint8_t* vals = static_cast<uint8_t*>(calloc(buckets, 32));
    if (!obj || !keys || !vals) return 0;
    *reinterpret_cast<uint64_t*>(obj + 0x00) = meta;          // isa
    *reinterpret_cast<uint64_t*>(obj + 0x08) = 2;             // refcount pinned: one release never deallocates it
    *reinterpret_cast<uint64_t*>(obj + 0x10) = n;             // _count
    *reinterpret_cast<uint64_t*>(obj + 0x18) = buckets / 4 * 3;   // _capacity
    obj[0x20] = static_cast<uint8_t>(scale);                  // _scale
    *reinterpret_cast<uint64_t*>(obj + 0x28) = 0;             // _seed
    *reinterpret_cast<uint64_t*>(obj + 0x30) = reinterpret_cast<uint64_t>(keys);
    *reinterpret_cast<uint64_t*>(obj + 0x38) = reinterpret_cast<uint64_t>(vals);
    uint64_t* bits = reinterpret_cast<uint64_t*>(obj + 0x40);
    for (size_t w = 0; w < words; ++w) bits[w] = ~0ull;
    for (size_t i = n; i < buckets; ++i) bits[i >> 6] &= ~(1ull << (i & 63));   // everything from N on is empty
    auto fill = [&](size_t bucket, size_t src) {
        make_string(reinterpret_cast<uint64_t*>(keys + bucket * 16), utf8(pairs[src].first));
        make_string_any(vals + bucket * 32, value_text(pairs[src].second));
    };
    for (size_t i = 0; i < n; ++i) fill(i, i);
    g_storage.push_back(reinterpret_cast<uint64_t>(obj));
    g_dict_cur_storage = reinterpret_cast<uint64_t>(obj);
    g_dict_keys = reinterpret_cast<uint64_t>(keys);
    g_dict_vals = reinterpret_cast<uint64_t>(vals);
    g_dict_count = n;
    g_dict_capacity = buckets / 4 * 3;
    log("bridge: native Dictionary %zu entries, %zu buckets, scale %u, keys %p values %p", n, buckets, scale,
        static_cast<void*>(keys), static_cast<void*>(vals));
    return reinterpret_cast<uint64_t>(obj);
}

bool is_ours(void* p) {
    const uint64_t v = reinterpret_cast<uint64_t>(p);
    for (uint64_t s : g_storage) if (s == v) return true;
    return false;
}

}  // namespace app_dict

// A copy of a bridged dictionary goes through `_DictionaryStorage.resize(original:capacity:moving:)`. Our table is
// already final and never mutates, so answering with the same storage is a valid copy; every other resize (the app's own
// dictionaries, which do grow) goes to the runtime's implementation.
// `Hasher._finalize()` is what turns a key into the hash the inlined dictionary code masks into a bucket index. Answering
// 0 makes every key land on bucket 0 and probe upwards, which is exactly the order a bridged table is laid out in.
extern "C" long app_hasher_finalize(void*) { return 0; }

// ---- Swift framework value getters ---------------------------------------------------------------------------------
// The generic unresolved-import stub answers zero. That is a legal nil for an object but garbage for a value-type
// getter: the caller's String is read out of two zeroed words, and its first use dereferences whatever those words
// happen to mean. The app reaches a whole shelf of `Foundation` getters on the way to its first screen (a `Locale` for
// RevenueCat's price formatting, then dates, then the calculator's own formatter), so answer them by name: the specific
// ones with real values, and every other String-returning one with a valid empty String.
namespace app_swift_values {

bool ends_with(const char* s, const char* suffix) {
    const size_t l = std::strlen(s), n = std::strlen(suffix);
    return l >= n && std::memcmp(s + l - n, suffix, n) == 0;
}

bool has(const char* s, const char* frag) { return std::strstr(s, frag) != nullptr; }

struct StrAnswer {
    const char* frag;
    const char* value;
};

const StrAnswer kStrings[] = {
    {"6LocaleV10identifierSSvg", "en_US"},
    {"6LocaleV12languageCodeSSSgvg", "en"},
    {"6LocaleV10regionCodeSSSgvg", "US"},
    {"6LocaleV12currencyCodeSSSgvg", "USD"},
    {"6LocaleV16decimalSeparatorSSSgvg", "."},
    {"6LocaleV18groupingSeparatorSSSgvg", ","},
    {"6LocaleV11usesMetricSbvg", nullptr},   // bool, the zero answer is already right
    {"6LocaleV22_preferredLanguagesSSSgvg", "en"},
};

}  // namespace app_swift_values

// Returns true when the call was answered. `regs` is the guest's register file (x0..x7), `x8` holds the sret pointer for
// a struct too big to come back in registers.
static bool app_string_guts_bytes(uint64_t w0, uint64_t w1, std::string& out);   // reads a guest String either encoding

bool swift_value_answer(const char* sym, uint64_t* regs, uint64_t* ret0, uint64_t* ret1) {
    using namespace app_swift_values;
    if (!sym) return false;
    // `Foundation.URL` is one word wrapping a CFURL. `URL(string:)` returns `URL?` (nil when the string is not a URL)
    // and `absoluteString` returns the text back; both answer a legal value here, because RevenueCat builds its
    // configuration URL from a suite-name string and then logs it. Answering the generic zero stub instead left the
    // caller's `URL` buffer untouched, and the async `main` continued into its formatting path on garbage.
    if (has(sym, "3URLV6stringACSgSSh_tcfC")) {
        std::string text;
        app_string_guts_bytes(regs[0], regs[1], text);
        static id url_obj = 0;
        url_obj = str_new(text);   // one call in practice; the previous wrapper is left to the fake allocator
        *ret0 = reinterpret_cast<uint64_t>(url_obj);
        *ret1 = 0;
        return true;
    }
    if (has(sym, "3URLV14absoluteStringSSvg")) {
        std::string text;
        if (regs[0]) text = utf8(reinterpret_cast<id>(regs[0]));
        uint64_t w[2];
        app_dict::make_string_ref(w, text);
        *ret0 = w[0];
        *ret1 = w[1];
        return true;
    }
    // `Locale.region` answers `Region?`, another one-word wrapper: the same object the `current` answer uses.
    if (has(sym, "6LocaleV6regionAC6RegionVSgvg") || has(sym, "6LocaleV6RegionV10identifierSSvg")) {
        if (ends_with(sym, "10identifierSSvg")) {
            uint64_t w[2];
            app_dict::make_string_ref(w, "US");
            *ret0 = w[0];
            *ret1 = w[1];
            return true;
        }
        static id region_obj = 0;
        if (!region_obj) region_obj = str_new("US");
        *ret0 = reinterpret_cast<uint64_t>(region_obj);
        *ret1 = 0;
        return true;
    }
    for (const auto& a : kStrings) {
        if (!has(sym, a.frag)) continue;
        if (!a.value) return false;
        uint64_t w[2];
        app_dict::make_string_ref(w, a.value);
        *ret0 = w[0];
        *ret1 = w[1];
        return true;
    }
    // A one-word reference wrapper (`Locale`, `Calendar`, `TimeZone` all hold their Cocoa object). Any object will do:
    // every property is answered above, and retain/release work on a fake NSString.
    if ((has(sym, "6LocaleV7currentACvgZ") || has(sym, "8CalendarV7currentACvgZ") ||
         has(sym, "8TimeZoneV7currentACvgZ")) && ends_with(sym, "ACvgZ")) {
        static id locale_obj = 0;
        if (!locale_obj) locale_obj = str_new("en_US");
        *ret0 = reinterpret_cast<uint64_t>(locale_obj);
        *ret1 = 0;
        return true;
    }
    // `Date` is one Double of seconds since 2001 and `UUID` is sixteen opaque bytes, both written through the sret
    // pointer -- a register this frame does not carry. Zero is a valid instant and any sixteen bytes are a valid UUID,
    // so the untouched buffer the caller passed is already usable; nothing to answer.
    (void)regs;
    if (has(sym, "4DateV7currentACvgZ") || has(sym, "4UUIDV")) return false;
    // Every other unresolved String getter: a valid empty String rather than a zeroed pair.
    if (ends_with(sym, "SSvg") || ends_with(sym, "SSSgvg")) {
        uint64_t w[2];
        app_dict::make_string_ref(w, std::string());
        *ret0 = w[0];
        *ret1 = w[1];
        return true;
    }
    return false;
}

// `_DictionaryStorage.resize(original:capacity:moving:)` is a *generic* Swift function: the Key and Value metadata
// travel in x20/x21 (swiftcall), and the runtime implementation reads one of them straight away. An ordinary C shim
// cannot forward that -- a C call leaves arbitrary values in x20/x21, and the callee then dereferences a metadata
// pointer out of them (that is the `0x3ffffffffffffff8` fault inside `_DictionaryStorage.allocate` at
// libswiftCore+0x23d6fc: `ldp x10, x9, [x20, #0x90]` then `ldur x10, [x10, #-0x8]` with x20 holding garbage).
// Forward from a naked thunk that touches nothing but x9: our own immutable table answers with itself (a copy of a
// table that never changes is the table), and every other storage -- including the app's own dictionaries and the empty
// singleton -- goes to the runtime implementation with its registers intact.
extern "C" uint64_t g_dict_cur_storage = 0;    // the fabricated table the bridge handed out
extern "C" uint64_t g_dict_real_resize = 0;    // the runtime's own implementation, resolved at registration
extern "C" uint64_t g_dict_keys = 0, g_dict_vals = 0, g_dict_count = 0, g_dict_capacity = 0;

// Growth of a bridged table. The app is free to copy its Info.plist dictionary and insert into it, and that path asks
// for a resize; answering with the same 44-slot storage would let the insert run off the end of it. Build a wider table
// of the same shape (entries from bucket 0, everything above them empty, hashes still forced to 0) and keep the old
// key/value arrays' contents.
extern "C" void* app_dict_resize_ours(void* original, long capacity, long) {
    if (capacity <= static_cast<long>(g_dict_capacity)) return original;
    size_t buckets = 8;
    while (static_cast<long>(buckets / 4 * 3) < capacity) buckets <<= 1;
    unsigned scale = 0;
    while ((1ull << scale) < buckets) ++scale;
    const uint64_t meta = app_dict::storage_metadata();
    if (!meta) return original;
    const size_t words = buckets / 64;
    uint8_t* obj = static_cast<uint8_t*>(calloc(1, 0x40 + words * 8));
    uint8_t* keys = static_cast<uint8_t*>(calloc(buckets, 16));
    uint8_t* vals = static_cast<uint8_t*>(calloc(buckets, 32));
    if (!obj || !keys || !vals) return original;
    const size_t n = static_cast<size_t>(g_dict_count);
    if (g_dict_keys) std::memcpy(keys, reinterpret_cast<void*>(g_dict_keys), n * 16);
    if (g_dict_vals) std::memcpy(vals, reinterpret_cast<void*>(g_dict_vals), n * 32);
    *reinterpret_cast<uint64_t*>(obj + 0x00) = meta;
    *reinterpret_cast<uint64_t*>(obj + 0x08) = 2;
    *reinterpret_cast<uint64_t*>(obj + 0x10) = n;
    *reinterpret_cast<uint64_t*>(obj + 0x18) = buckets / 4 * 3;
    obj[0x20] = static_cast<uint8_t>(scale);
    *reinterpret_cast<uint64_t*>(obj + 0x28) = 0;
    *reinterpret_cast<uint64_t*>(obj + 0x30) = reinterpret_cast<uint64_t>(keys);
    *reinterpret_cast<uint64_t*>(obj + 0x38) = reinterpret_cast<uint64_t>(vals);
    uint64_t* bits = reinterpret_cast<uint64_t*>(obj + 0x40);
    for (size_t w = 0; w < words; ++w) bits[w] = ~0ull;
    for (size_t i = n; i < buckets; ++i) bits[i >> 6] &= ~(1ull << (i & 63));
    g_dict_cur_storage = reinterpret_cast<uint64_t>(obj);
    g_dict_keys = reinterpret_cast<uint64_t>(keys);
    g_dict_vals = reinterpret_cast<uint64_t>(vals);
    g_dict_capacity = static_cast<uint64_t>(buckets / 4 * 3);
    log("bridge: grew dictionary to %zu buckets (capacity %ld, %zu entries)", buckets, capacity, n);
    return obj;
}

extern "C" void* app_dict_resize_ours(void* original, long capacity, long moving);

// ---- class metadata for `_DictionaryStorage<Key, Value>` -------------------------------------------------------------
// `allocate` reads the instantiated class metadata's generic-argument vector at `+0x90` (Key metadata) and `+0x98`
// (Value metadata) and then `metadata[-8]` (its value witness table). The loader's `/Ma/` fallback answers an unknown
// metadata accessor with one shared eight-byte *struct* metadata (kind 0x201, about 0x50 bytes), so `+0x90` stepped
// outside that block and returned whatever the neighbouring data held -- for this process, `0x4000000000000000`.
// Answer the storage class's own accessor with a real class metadata block instead, and repair the same two slots if a
// bad one ever reaches the resize entry.
static bool app_mapping_ok(uintptr_t a, size_t n);   // defined next to the range table below

extern "C" uint64_t g_dict_cur_storage;

namespace app_dictstorage {

extern "C" void* app_swift_struct_metadata();

bool readable(uint64_t p, size_t n) { return p >= 0x10000 && app_mapping_ok(static_cast<uintptr_t>(p), n); }

// A metadata symbol points at the record itself, but an existential's can point at a two-word {metadata, state}
// wrapper (that is what `$sypN` hands back here: its first word is the actual record). Accept either shape, and require
// a value witness table behind the record, because `allocate` reads size and alignment straight out of it.
uint64_t type_meta(const char* sym);   // fwd

uint64_t viable_meta(uint64_t m) {
    if (!readable(m, 0x10)) return 0;
    const uint64_t kind = *reinterpret_cast<uint64_t*>(m);
    const bool kind_ok = kind == 0x1F || kind == 0x200 || kind == 0x201 || kind == 0x202 || kind == 0x303;
    if (!kind_ok || !readable(m - 8, 8)) return 0;
    const uint64_t vwt = *reinterpret_cast<uint64_t*>(m - 8);
    if (vwt < 0x10000 || vwt > 0x0000FFFFFFFFFFFFull) return 0;
    return m;
}

uint64_t type_meta_impl(const char* sym) {
    const uint64_t m = reinterpret_cast<uint64_t>(app::swift_runtime_symbol(sym));
    if (!m) return 0;
    if (uint64_t ok = viable_meta(m)) return ok;
    if (readable(m, 8)) {
        const uint64_t indirect = *reinterpret_cast<uint64_t*>(m);
        if (uint64_t ok = viable_meta(indirect)) return ok;
    }
    return 0;
}

uint64_t string_meta() {
    static uint64_t m = 0;
    if (!m) m = type_meta_impl("$sSSN");
    return m;
}

uint64_t any_meta() {
    static uint64_t m = 0;
    if (!m) {
        m = type_meta_impl("$sypN");
        // Any is two words on this ABI; without its real metadata `allocate` would size the value slots for String and
        // a copy of the table would overflow. Optional<String> is the closest two-word metadata the runtime definitely
        // has, since the same layout is what the app's own values use here.
        if (!m) m = type_meta_impl("$sSqSSN");
        if (!m) m = string_meta();
    }
    return m;
}

// A value witness table taken from a class the runtime owns, so the metadata block below has a complete one.
uint64_t class_vwt() {
    static uint64_t vwt = 0;
    if (!vwt) {
        using ma_t = uint64_t (*)();
        auto ma = reinterpret_cast<ma_t>(app::swift_runtime_symbol("$ss22__RawDictionaryStorageCMa"));
        if (ma) {
            const uint64_t m = ma();
            if (readable(m, 8) && *(reinterpret_cast<uint64_t*>(m - 8))) vwt = *(reinterpret_cast<uint64_t*>(m - 8));
        }
    }
    return vwt;
}

bool plausible_type(uint64_t p) { return viable_meta(p) != 0; }

// Key/Value pairs are almost always (String, Any): one block per pair, the two slots patched in.
uint64_t block_for(uint64_t key, uint64_t val) {
    static uint64_t cached_key = 0, cached_val = 0, cached_block = 0;
    if (cached_block && cached_key == key && cached_val == val) return cached_block;
    uint8_t* raw = static_cast<uint8_t*>(calloc(1, 0xB0 + 0x10));
    if (!raw) return 0;
    uint64_t* base = reinterpret_cast<uint64_t*>(raw + 0x10);
    base[-2] = 0;                 // destructor slot: never called for a metatype
    base[-1] = class_vwt();       // value witness table
    base[0] = 0x1F;               // MetadataKind::Class
    *reinterpret_cast<uint64_t*>(raw + 0x10 + 0x90) = key;
    *reinterpret_cast<uint64_t*>(raw + 0x10 + 0x98) = val;
    cached_key = key;
    cached_val = val;
    cached_block = reinterpret_cast<uint64_t>(base);
    const uint64_t key_kind = readable(key, 8) ? *reinterpret_cast<uint64_t*>(key) : 0;
    const uint64_t val_kind = readable(val, 8) ? *reinterpret_cast<uint64_t*>(val) : 0;
    const uint64_t key_vwt = readable(key, 8) ? *reinterpret_cast<uint64_t*>(key - 8) : 0;
    const uint64_t val_vwt = readable(val, 8) ? *reinterpret_cast<uint64_t*>(val - 8) : 0;
    log("bridge: _DictionaryStorage metadata %p | key %#llx kind %#llx vwt %#llx | value %#llx kind %#llx vwt %#llx",
        static_cast<void*>(base), static_cast<unsigned long long>(key), static_cast<unsigned long long>(key_kind),
        static_cast<unsigned long long>(key_vwt), static_cast<unsigned long long>(val),
        static_cast<unsigned long long>(val_kind), static_cast<unsigned long long>(val_vwt));
    return cached_block;
}

// Returns metadata the stdlib can read `+0x90`/`+0x98` and `[-8]` from.
uint64_t sanitize_class_meta(uint64_t m) {
    const uint64_t fake_struct = reinterpret_cast<uint64_t>(app_swift_struct_metadata());
    if (m && m != fake_struct && readable(m, 8) && *reinterpret_cast<uint64_t*>(m) == 0x1F && readable(m + 0x90, 0x10)) {
        uint64_t k = *reinterpret_cast<uint64_t*>(m + 0x90);
        uint64_t v = *reinterpret_cast<uint64_t*>(m + 0x98);
        if (!plausible_type(k)) *reinterpret_cast<uint64_t*>(m + 0x90) = k = string_meta();
        if (!plausible_type(v)) *reinterpret_cast<uint64_t*>(m + 0x98) = v = any_meta();
        return m;
    }
    const uint64_t k = plausible_type(m) ? m : string_meta();
    return block_for(k, any_meta());
}

uint64_t type_meta(const char* sym) { return type_meta_impl(sym); }

}  // namespace app_dictstorage

// Validated Key/Value metadata for the loader's synthesized records (see app_swift_struct_metadata).
extern "C" void* app_bridge_key_metadata() { return reinterpret_cast<void*>(app_dictstorage::string_meta()); }
extern "C" void* app_bridge_value_metadata() { return reinterpret_cast<void*>(app_dictstorage::any_meta()); }

// The storage class's own metadata accessor: the generic arguments arrive as the two metadata arguments, so the block
// carries the real Key/Value metadata the caller asked for whenever it is usable.
struct MetaPair {
    void* meta;
    uint64_t state;   // 0 = Complete; a metadata accessor answers its state in x1
};

extern "C" MetaPair app_dictstorage_ma(void* key, void* value) {
    const uint64_t k = app_dictstorage::plausible_type(reinterpret_cast<uint64_t>(key))
                           ? reinterpret_cast<uint64_t>(key) : app_dictstorage::string_meta();
    const uint64_t v = app_dictstorage::plausible_type(reinterpret_cast<uint64_t>(value))
                           ? reinterpret_cast<uint64_t>(value) : app_dictstorage::any_meta();
    return MetaPair{reinterpret_cast<void*>(app_dictstorage::block_for(k, v)), 0};
}

extern "C" __attribute__((naked)) void* app_dict_resize_forward_naked(void*, void*, void*, void*, void*);

extern "C" void* app_dict_resize_forward(void* original, void* capacity, void* moving, void* key_meta, void* val_meta) {
    return app_dict_resize_forward_naked(original, capacity, moving, key_meta, val_meta);
}

extern "C" void* app_dict_resize_generic(void* original, long capacity);

extern "C" void* app_dict_resize_entry(void* original, void* capacity, void* moving, void* key_meta, void* val_meta) {
    (void)key_meta;
    (void)val_meta;
    (void)moving;
    const long cap = static_cast<long>(reinterpret_cast<intptr_t>(capacity));
    if (original && reinterpret_cast<uint64_t>(original) == g_dict_cur_storage)
        return app_dict_resize_ours(original, cap, 0);
    if (auto* p = reinterpret_cast<void*>(app_dict_resize_generic(original, cap))) return p;
    // Nothing sensible could be derived from the original storage: hand the call to the runtime after all.
    const uint64_t fixed = app_dictstorage::sanitize_class_meta(reinterpret_cast<uint64_t>(key_meta));
    if (getenv("LOADER_TRACE_DICT"))
        log("resize: original %p capacity %ld key_meta %p -> %#llx val_meta %p; forwarding to the runtime", original, cap,
            key_meta, static_cast<unsigned long long>(fixed), val_meta);
    return app_dict_resize_forward(original, capacity, moving, reinterpret_cast<void*>(fixed), val_meta);
}

// Growing *any* dictionary without the runtime's `allocate`. That entry point sizes the new table from the generic
// Key/Value metadata it is given, and this process cannot supply real metadata for every instantiation (the overlay
// type metadata accessors are synthesized). But the storage being grown already knows both sizes: its isa is the
// instantiated `_DictionaryStorage<Key, Value>` class metadata, whose generic-argument vector is at +0x90/+0x98, and
// each argument's value witness table gives size at +0x48 and the alignment mask at +0x50 -- the exact words `allocate`
// reads. Build the wider table here from those, keeping the entry order that the forced zero hash depends on.
extern "C" void* app_dict_resize_generic(void* original, long capacity) {
    using namespace app_dictstorage;
    if (!original || capacity <= 0 || capacity > (1 << 20)) return nullptr;
    const uint64_t orig = reinterpret_cast<uint64_t>(original);
    if (!readable(orig, 0x40)) return nullptr;
    const uint64_t isa = *reinterpret_cast<uint64_t*>(orig);
    if (!readable(isa, 0x100)) return nullptr;
    const uint64_t key_meta = *reinterpret_cast<uint64_t*>(isa + 0x90);
    const uint64_t val_meta = *reinterpret_cast<uint64_t*>(isa + 0x98);
    auto size_of = [](uint64_t meta) -> uint64_t {
        if (!viable_meta(meta)) return 0;
        const uint64_t vwt = *reinterpret_cast<uint64_t*>(meta - 8);
        if (!readable(vwt, 0x58)) return 0;
        const uint64_t size = *reinterpret_cast<uint64_t*>(vwt + 0x48);
        const uint64_t mask = *reinterpret_cast<uint8_t*>(vwt + 0x50);
        const uint64_t align = mask + 1;
        if (!size || size > 512 || !align || align > 64) return 0;
        return (size + align - 1) & ~(align - 1);
    };
    // String/Any is what this app's bridged dictionaries hold, so it is the shape to fall back on.
    uint64_t key_size = size_of(key_meta), val_size = size_of(val_meta);
    if (!key_size || !val_size) {
        key_size = 16;
        val_size = 32;
    }
    const size_t n = *reinterpret_cast<uint64_t*>(orig + 0x10);
    size_t buckets = 8;
    while (static_cast<long>(buckets / 4 * 3) < capacity) buckets <<= 1;
    unsigned scale = 0;
    while ((1ull << scale) < buckets) ++scale;
    const size_t words = buckets / 64;
    uint8_t* obj = static_cast<uint8_t*>(calloc(1, 0x40 + words * 8));
    uint8_t* keys = static_cast<uint8_t*>(calloc(buckets, key_size));
    uint8_t* vals = static_cast<uint8_t*>(calloc(buckets, val_size));
    if (!obj || !keys || !vals) return nullptr;
    if (readable(orig + 0x30, 0x10)) {
        const uint64_t old_keys = *reinterpret_cast<uint64_t*>(orig + 0x30);
        const uint64_t old_vals = *reinterpret_cast<uint64_t*>(orig + 0x38);
        const size_t keep = n < buckets ? n : buckets;
        if (old_keys && readable(old_keys, keep * key_size)) std::memcpy(keys, reinterpret_cast<void*>(old_keys), keep * key_size);
        if (old_vals && readable(old_vals, keep * val_size)) std::memcpy(vals, reinterpret_cast<void*>(old_vals), keep * val_size);
    }
    *reinterpret_cast<uint64_t*>(obj + 0x00) = isa;
    *reinterpret_cast<uint64_t*>(obj + 0x08) = 2;
    *reinterpret_cast<uint64_t*>(obj + 0x10) = n;
    *reinterpret_cast<uint64_t*>(obj + 0x18) = buckets / 4 * 3;
    std::memcpy(obj + 0x20, reinterpret_cast<void*>(orig + 0x20), 16);   // scale, age, seed, reserved
    obj[0x20] = static_cast<uint8_t>(scale);
    *reinterpret_cast<uint64_t*>(obj + 0x30) = reinterpret_cast<uint64_t>(keys);
    *reinterpret_cast<uint64_t*>(obj + 0x38) = reinterpret_cast<uint64_t>(vals);
    uint64_t* bits = reinterpret_cast<uint64_t*>(obj + 0x40);
    for (size_t w = 0; w < words; ++w) bits[w] = ~0ull;
    for (size_t i = n; i < buckets; ++i) bits[i >> 6] &= ~(1ull << (i & 63));
    g_dict_cur_storage = reinterpret_cast<uint64_t>(obj);
    g_dict_keys = reinterpret_cast<uint64_t>(keys);
    g_dict_vals = reinterpret_cast<uint64_t>(vals);
    g_dict_count = n;
    g_dict_capacity = buckets / 4 * 3;
    log("bridge: resized dictionary to %zu buckets x %llu/%llu bytes (%zu entries) obj %p isa %#llx", buckets,
        static_cast<unsigned long long>(key_size), static_cast<unsigned long long>(val_size), n,
        static_cast<void*>(obj), static_cast<unsigned long long>(isa));
    return obj;
}

// x20/x21 carry the generic context in swiftcall, so the entry passes them on as ordinary arguments and the forwarder
// puts them back before branching to the runtime implementation.
extern "C" __attribute__((naked)) void* app_dict_resize_forward_naked(void*, void*, void*, void*, void*) {
    __asm__ volatile(
        "mov x20, x3\n\t"
        "mov x21, x4\n\t"
        "adrp x9, g_dict_real_resize\n\t"
        "add  x9, x9, :lo12:g_dict_real_resize\n\t"
        "ldr  x9, [x9]\n\t"
        "cbz  x9, 1f\n\t"
        "br   x9\n\t"
        "1:\n\t"
        "ret\n\t");
}



extern "C" __attribute__((naked)) void app_dict_storage_resize() {
    __asm__ volatile(
        "mov x3, x20\n\t"        // hand the generic context to the C entry
        "mov x4, x21\n\t"
        "b app_dict_resize_entry\n\t");
}

extern "C" uint64_t app_cocoa_dict_bridge(void* nsdict, void* result, void*, void*) {
    static uint64_t empty = 0;
    if (!empty) {
        using get_t = uint64_t (*)();
        auto get = reinterpret_cast<get_t>(swift_runtime_symbol("$ss22__RawDictionaryStorageC5emptys07__EmptyB9SingletonCvgZ"));
        empty = get ? get() : (1ULL << 55);   // taggedPayload(0), the stdlib's other empty representation
        log("bridge: empty Dictionary = %#llx", static_cast<unsigned long long>(empty));
    }
    if (nsdict) {
        const auto pairs = dict_entries(reinterpret_cast<id>(nsdict));
        std::string keys;
        for (size_t i = 0; i < pairs.size() && i < 10; ++i)
            keys += (i ? "," : "") + utf8(reinterpret_cast<id>(pairs[i].first));
        log("bridge: NSDictionary %p (%zu entries) dropped, keys: %s", nsdict, pairs.size(), keys.c_str());
    }
    // LOADER_DICT_BRIDGE=cocoa hands libswiftCore the cocoa bridge word (`pointer | 1 << 62`, what _BridgeStorage(objC:)
    // builds) instead of the empty singleton, for testing whether an inlined subscript keeps the cocoa path.
    const char* mode = getenv("LOADER_DICT_BRIDGE");
    if (nsdict && mode && std::strcmp(mode, "cocoa") == 0)
        return reinterpret_cast<uint64_t>(nsdict) | (1ULL << 62);
    if (nsdict && (!mode || std::strcmp(mode, "empty") != 0)) {
        if (const uint64_t built = app_dict::build(reinterpret_cast<id>(nsdict))) return built;
    }
    (void)result;
    return empty;
}

static bool app_decode_swift_string(uint64_t w0, uint64_t w1, const char** out, size_t* len) {
    static thread_local char inline_buf[16];
    const unsigned hi1 = static_cast<unsigned>(w1 >> 56);
    if (hi1 >= 0xE0 && hi1 <= 0xEF) {                     // Darwin inline small string
        const size_t n = std::min<size_t>(hi1 & 0x0F, 15);
        std::memcpy(inline_buf, &w0, 8);
        std::memcpy(inline_buf + 8, &w1, 7);
        inline_buf[n] = 0;
        *out = inline_buf;
        *len = n;
        return true;
    }
    const unsigned hi0 = static_cast<unsigned>(w0 >> 56);
    if (hi0 >= 0xE0 && hi0 <= 0xEF) {                      // same, words the other way round
        const size_t n = std::min<size_t>(hi0 & 0x0F, 15);
        std::memcpy(inline_buf, &w1, 8);
        std::memcpy(inline_buf + 8, &w0, 7);
        inline_buf[n] = 0;
        *out = inline_buf;
        *len = n;
        return true;
    }
    // Heap-backed string: object in the first word, byte count in the second, UTF-8 start at +0x18.
    if (w0 > 0x10000 && w0 < 0x8000000000ULL && hi0 < 0x80) {
        const char* bytes = *reinterpret_cast<const char* const*>(reinterpret_cast<const char*>(w0) + 0x18);
        if (bytes) { *out = bytes; *len = static_cast<size_t>(w1 & 0x0000FFFFFFFFFFFFULL); return true; }
    }
    return false;
}

// `_stringCompareWithSmolCheck(_:_:expecting:)` is what every inlined `==` / `<` / `>` on String compiles to, so it is
// the one place a comparison can be intercepted at all. Both sides are decoded to UTF-8 here:
//   * inline small string -- 15 bytes packed in the two words, tag 0xE0 | count in the high byte (both ABIs agree);
//   * native large string -- 48-bit count in the first word, storage pointer in the second, bytes at storage + 0x20.
// Anything the pointer check rejects is a word pair we cannot interpret; comparing it as empty keeps the app running
// instead of handing libswiftCore a length it will try to allocate.
namespace app_strmap {
static std::vector<std::pair<uintptr_t, uintptr_t>>* g_ranges = nullptr;
static void build() {
    delete g_ranges;
    g_ranges = new std::vector<std::pair<uintptr_t, uintptr_t>>();
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long lo = 0, hi = 0;
        if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && hi > lo) g_ranges->push_back({lo, hi});
    }
    fclose(f);
}
static bool mapped(uintptr_t a, size_t len) {
    if (!g_ranges) build();
    const uintptr_t end = a + len;
    if (end < a) return false;
    for (const auto& r : *g_ranges)
        if (a >= r.first && (end <= r.second || len > (1 << 20)) && a < r.second) return true;
    return false;
}
}  // namespace app_strmap

static bool app_mapping_ok(uintptr_t a, size_t n) { return app_strmap::mapped(a, n); }

// ---- String.append(_:) -------------------------------------------------------------------------------------------
// `String.append(_:)` is the one String mutator the launch path imports, and it cannot be forwarded to the side-loaded
// runtime: Android's build of the stdlib keeps Swift's small/large discriminator in byte 6 (`#if os(Android) &&
// arch(arm64)`, because Android 11+ reserves the top byte for memory tagging), while this Darwin-built guest and its
// literals use byte 7. Handing a Darwin string to the Android code makes it read 8 bytes of text as a count and abort
// with "failed to allocate N bytes of memory". The two encodings are decoded here (the same readers the rest of the
// bridge uses) and the result is written back in the guest's own encoding, so both sides agree on the bytes.
static bool app_string_guts_bytes(uint64_t w0, uint64_t w1, std::string& out);

namespace app_dict {
void make_string_ref(uint64_t out[2], const std::string& s);
}

// ---- swift_arrayDestroy -------------------------------------------------------------------------------------------
// The element metadata an array destroy is handed can be one of the loader's synthesized records, whose value-witness
// slot is not a table (the `/Ma/` fallback answers unknown metadata accessors with one shared 8-byte struct metadata,
// and a resize or a copy can leave a raw 8 there). The stdlib dereferences that slot immediately, so validate it and
// skip the destroy when it is unusable: leaking the elements is better than aborting the process.
extern "C" uint64_t g_array_destroy_impl = 0;

extern "C" void app_array_destroy(void* array, long count, void* metadata) {
    uint64_t vwt = 0, kind = 0, field = 0;
    const uintptr_t m = reinterpret_cast<uintptr_t>(metadata);
    if (m > 0x10000 && app_mapping_ok(m - 8, 0x10)) {
        vwt = *reinterpret_cast<uint64_t*>(m - 8);
        kind = *reinterpret_cast<uint64_t*>(m);
        field = *reinterpret_cast<uint64_t*>(m + 8);
    }
    // A struct/tuple metadata (kind 0x200..0x204) carries a pointer at +8 that swift_arrayDestroy dereferences; on the
    // loader's synthesized records that word is a size, not an address.
    const bool struct_kind = kind >= 0x200 && kind <= 0x204;
    const bool known_kind = kind == 0x1F || struct_kind || (kind >= 0x300 && kind <= 0x304);
    const bool bad = !known_kind || vwt < 0x10000 || !app_mapping_ok(static_cast<uintptr_t>(vwt), 0x60) ||
                     (struct_kind && field && field < 0x10000);
    if (getenv("LOADER_TRACE_ARRAY")) {
        static int said = 0;
        if (said++ < 20)
            log("swift_arrayDestroy: %p count %ld, element metadata %p (kind %#llx, +8 %#llx, vwt %#llx)%s",
                array, count, metadata, static_cast<unsigned long long>(kind), static_cast<unsigned long long>(field),
                static_cast<unsigned long long>(vwt), bad ? " skipped" : "");
    }
    if (bad) return;
    reinterpret_cast<void (*)(void*, long, void*)>(g_array_destroy_impl)(array, count, metadata);
}

extern "C" void app_string_append_do(uint64_t* self, uint64_t w0, uint64_t w1) {
    std::string other;
    app_string_guts_bytes(w0, w1, other);
    if (other.empty()) return;                       // appending nothing changes nothing
    std::string acc;
    app_string_guts_bytes(self[0], self[1], acc);
    acc += other;
    app_dict::make_string_ref(self, acc);            // Darwin immortal form, the layout the guest's own literals use
    if (getenv("LOADER_TRACE_APPEND")) log("string append -> \"%s\"", acc.c_str());
}

// ---- String.joined(separator:) -----------------------------------------------------------------------------------
// `[String].joined(separator:)` is the other stdlib entry the launch path reaches (RevenueCat builds each log line as
// an array of strings). It runs the same discriminators, so it is answered here: the array is a single storage pointer
// (`Array` is one word) whose element count sits at +0x10 and whose String elements start at +0x20, stride 16.
struct AppStringPair {
    uint64_t lo, hi;
};

extern "C" AppStringPair app_string_joined(uint64_t sep_lo, uint64_t sep_hi, void*, void*, uint64_t* self_ptr) {
    std::string sep, out;
    app_string_guts_bytes(sep_lo, sep_hi, sep);
    const uint64_t storage = self_ptr ? *self_ptr : 0;
    uint64_t count = 0;
    bool ok = storage > 0x10000 && app_mapping_ok(storage + 0x10, 0x20);
    if (ok) {
        count = *reinterpret_cast<uint64_t*>(storage + 0x10);
        ok = count < (1u << 20) && app_mapping_ok(storage + 0x20, static_cast<size_t>(count) * 16 + 16);
    }
    for (uint64_t i = 0; ok && i < count; ++i) {
        const uint64_t* e = reinterpret_cast<const uint64_t*>(storage + 0x20 + i * 16);
        std::string s;
        app_string_guts_bytes(e[0], e[1], s);
        if (i) out += sep;
        out += s;
    }
    AppStringPair r{};
    app_dict::make_string_ref(reinterpret_cast<uint64_t*>(&r), out);
    if (getenv("LOADER_TRACE_APPEND")) log("string joined: %llu elements -> \"%s\"", static_cast<unsigned long long>(count), out.c_str());
    return r;
}

// swiftcall: the destination String's address is in x20, the appended String's two words are in x0/x1.
// swiftcall: separator in x0/x1, self (the Array) via x20; the other two argument registers are passed through.
extern "C" __attribute__((naked)) void app_string_joined_thunk() {
    __asm__ volatile(
        "stp x29, x30, [sp, #-16]!\n\t"
        "mov x29, sp\n\t"
        "mov x4, x20\n\t"
        "bl app_string_joined\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "ret\n\t");
}

extern "C" __attribute__((naked)) void app_string_append() {
    __asm__ volatile(
        "stp x29, x30, [sp, #-16]!\n\t"
        "mov x29, sp\n\t"
        "mov x2, x1\n\t"
        "mov x1, x0\n\t"
        "mov x0, x20\n\t"
        "bl app_string_append_do\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "ret\n\t");
}

static bool app_string_guts_bytes(uint64_t w0, uint64_t w1, std::string& out) {
    out.clear();
    const unsigned hi = static_cast<unsigned>(w1 >> 56);
    if (hi >= 0xE0 && hi <= 0xEF) {
        char buf[16];
        std::memcpy(buf, &w0, 8);
        std::memcpy(buf + 8, &w1, 7);
        const size_t n = std::min<size_t>(hi & 0x0F, 15);
        out.assign(buf, strnlen(buf, n));
        return true;
    }
    const uint64_t count = w0 & 0x0000FFFFFFFFFFFFULL;
    const uintptr_t storage = static_cast<uintptr_t>(w1 & 0x0000FFFFFFFFFFFFULL);
    // Immortal string (a literal, or a key this bridge built): `_object` holds `utf8_start - 0x20`, the same bias a heap
    // string's storage object uses for its own 32-byte header, so +0x20 reaches the bytes either way. Detected by the
    // flag nibble of the count word (0xD0) plus bit 63 of the object word.
    const bool immortal = (w1 >> 63) != 0 && ((w0 >> 56) & 0xDF) == 0xD0;
    if (count <= (1u << 20) && storage >= 0x10000 &&
        app_strmap::mapped(storage + 0x20, static_cast<size_t>(count) + 1)) {
        out.assign(reinterpret_cast<const char*>(storage + 0x20), static_cast<size_t>(count));
        return true;
    }
    (void)immortal;
    if (getenv("LOADER_TRACE_STRCOMP"))
        log("string compare: undecodable guts %#llx %#llx (count %llu storage %p)",
            static_cast<unsigned long long>(w0), static_cast<unsigned long long>(w1),
            static_cast<unsigned long long>(count), reinterpret_cast<void*>(storage));
    return true;   // empty
}

extern "C" bool app_string_compare_smol(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1, unsigned expecting) {
    std::string a, b;
    if (!app_string_guts_bytes(a0, a1, a) || !app_string_guts_bytes(b0, b1, b)) return false;
    const int c = a.compare(b);
    if (getenv("LOADER_TRACE_DICT") &&
        (a.find("REVENUECAT") != std::string::npos || b.find("REVENUECAT") != std::string::npos)) {
        log("dict probe: \"%s\" [%#llx %#llx] vs \"%s\" [%#llx %#llx] -> %d", a.c_str(),
            static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1), b.c_str(),
            static_cast<unsigned long long>(b0), static_cast<unsigned long long>(b1), c);
        // Show the bytes either side of each immortal pointer: a literal that shares a pool with a longer string shows up
        // here as an offset into it.
        for (uint64_t w : {b0, b1, a0, a1}) {
            if ((w >> 63) == 0) continue;   // only an object word carries a pointer; a small string packs its bytes
            const uintptr_t p = static_cast<uintptr_t>(w & 0x0000FFFFFFFFFFFFULL);
            if (p < 0x10010 || !app_strmap::mapped(p, 0x60)) continue;
            char buf[96] = {0};
            for (size_t i = 0; i < 80; ++i) {
                const char ch = reinterpret_cast<const char*>(p - 16)[i];
                buf[i] = (ch >= 0x20 && ch < 0x7F) ? ch : '.';
            }
            log("  near %p (-16): %s", reinterpret_cast<void*>(p), buf);
        }
    }
    switch (expecting) {
        case 2: return c == 0;      // .same
        case 1: return c > 0;       // .reverse
        default: return c < 0;      // .forward
    }
}

extern "C" bool app_string_equals(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
    const char *pa = nullptr, *pb = nullptr;
    size_t la = 0, lb = 0;
    if (!app_decode_swift_string(a0, a1, &pa, &la) || !app_decode_swift_string(b0, b1, &pb, &lb))
        return false;
    return la == lb && (la == 0 || std::memcmp(pa, pb, la) == 0);
}

void register_uikit_symbols(std::unordered_map<std::string, void*>& m) {
    m["_UIApplicationMain"] = reinterpret_cast<void*>(&app_UIApplicationMain);
    // Swift entries: the UIKit overlay's UIApplicationMain and the stdlib CommandLine getters its main() reads first.
    m["_$s5UIKit17UIApplicationMainys5Int32VAD_SpySpys4Int8VGGSgSSSgAJtF"] = reinterpret_cast<void*>(&app_swift_UIApplicationMain);
    m["_$ss11CommandLineO4argcs5Int32VvgZ"] = reinterpret_cast<void*>(&app_swift_commandline_argc);
    m["_$ss11CommandLineO10unsafeArgvSpySpys4Int8VGSgGvgZ"] = reinterpret_cast<void*>(&app_swift_commandline_unsafe_argv);
    m["_swift_getObjCClassFromMetadata"] = reinterpret_cast<void*>(&app_swift_get_objc_class_from_metadata);
    m["_$sSS10FoundationE36_unconditionallyBridgeFromObjectiveCySSSo8NSStringCSgFZ"] = reinterpret_cast<void*>(&app_swift_string_from_nsstring);
    // os/os_signpost logging: the overlay only writes to Apple's unified log, which has no Android counterpart. Answer
    // the level/type getters and loggers with zero so instrumented launch paths run straight through.
    for (const char* n : {"_$sSo13os_log_type_ta0A0E4infoABvgZ", "_$sSo13os_log_type_ta0A0E5debugABvgZ",
                          "_$sSo13os_log_type_ta0A0E5errorABvgZ", "_$sSo13os_log_type_ta0A0E5faultABvgZ",
                          "_$sSo13os_log_type_ta0A0E7defaultABvgZ", "_$sSo18os_signpost_type_ta0A0E3endABvgZ",
                          "_$sSo18os_signpost_type_ta0A0E5beginABvgZ", "_$sSo9OS_os_logC0B0E7defaultABvgZ",
                          "_$sSo9OS_os_logC0B0E9subsystem8categoryABSS_SStcfC", "_$s2os6LoggerV9logObjectSo03OS_a1_C0Cvg",
                          // the os overlay's log entry points themselves: without them every instrumented line aborts
                          "_$s2os0A4_log_3dso0B0__ySo0a1_B7_type_ta_SVSo03OS_a1_B0Cs12StaticStringVs7CVarArg_pdtF",
                          "_$s2os0A10_signpost_3dso0B0__ySo0a1_B7_type_ta_SVSo03OS_a1_B0Cs12StaticStringVs7CVarArg_pdtF",
                          "_$s2os6LoggerV6loggeryySS_SStcfC",
                          "_$s2os6LoggerV9subsystem8categoryACSS_SStcfC"})
        m[n] = reinterpret_cast<void*>(&app_swift_zero_return);
    // StringProtocol.contains lives in Darwin's Foundation overlay. Every call the app makes with it is a DEBUG-build
    // probe (`bundleIdentifier.contains("development")`), so answering "no such substring" is exactly right for the
    // shipping bundle this loader runs.
    m["_$sSy10FoundationE8containsySbqd__SyRd__lF"] = reinterpret_cast<void*>(&app_swift_false_return);
    // Foundation.Date is a single Double (seconds since the 2001 reference date) in libswiftFoundation, which Android
    // does not have. A zero value is that reference date; the app only logs and schedules with it here.
    for (const char* n : {"_$s10Foundation4DateVACycfC",
                          "_$s10Foundation4DateV7currentACvgZ",
                          "_$s10Foundation4DateV20timeIntervalSinceNowSdvg",
                          "_$s10Foundation4DateV19timeIntervalSince1970Sdvg",
                          "_$s10Foundation4DateV23timeIntervalSinceReferenceSdvg",
                          // Remaining Darwin-only Foundation value types the launch path touches.
                          "_$s10Foundation4UUIDVACycfC",
                          "_$s10Foundation4UUIDV10uuidStringACSgSS_tcfC",
                          "_$s10Foundation4UUIDV10uuidStringSSvg",
                          "_$s10Foundation4DataVACycfC",
                          "_$s10Foundation3URLVACycfC",
                          "_$s10Foundation11JSONEncoderCACycfc",
                          "_$s10Foundation11JSONDecoderCACycfc"})
        m[n] = reinterpret_cast<void*>(&app_swift_zero_return);
    for (const char* n : {"_$s10Foundation11JSONEncoderCACycfc", "_$s10Foundation11JSONDecoderCACycfc",
                          "_$s10Foundation4DataV19_bridgeToObjectiveCSo6NSDataCyF",
                          "_$s10Foundation4DataV15_bridgeToObjectiveCSo6NSDataCyF"})
        m[n] = reinterpret_cast<void*>(&app_swift_dummy_object);
    // JSON serialisation lives in libswiftFoundation. An empty `Data` keeps the app's persistence code alive and is a
    // value every `Data` operation understands.
    for (const char* n : {"_$s10Foundation11JSONEncoderC6encodeyAA4DataVxKSERzlFTj",
                          "_$s10Foundation4DataV36_unconditionallyBridgeFromObjectiveCyACSo6NSDataCSgFZ"})
        m[n] = reinterpret_cast<void*>(&app_swift_empty_data);
    for (const char* n : {"_$sSo17OS_dispatch_queueC8DispatchE20AutoreleaseFrequencyOMa",
                          "_$sSo17OS_dispatch_queueC8DispatchE20AutoreleaseFrequencyOMn",
                          "_$sSo17OS_dispatch_queueC8DispatchE10AttributesVMa",
                          "_$sSo17OS_dispatch_queueC8DispatchE10AttributesVMn",
                          "_$sSo17OS_dispatch_queueC8DispatchE16SchedulerOptionsVMa",
                          "_$sSo17OS_dispatch_queueC8DispatchE16SchedulerOptionsVMn",
                          "_$sSo17OS_dispatch_queueC8DispatchE17SchedulerTimeTypeVMa",
                          "_$sSo17OS_dispatch_queueC8DispatchE17SchedulerTimeTypeV6StrideVMa"})
        m[n] = reinterpret_cast<void*>(&app_swift_small_enum_metadata);
    // Dictionary<->NSDictionary bridging is the Foundation overlay's entry point, which Android has no equivalent of.
    // Answer it with the lazy cocoa bridge word the stdlib itself would produce and let libswiftCore do the rest.
    m["_$sSD10FoundationE36_unconditionallyBridgeFromObjectiveCySDyxq_GSo12NSDictionaryCSgFZ"] = reinterpret_cast<void*>(&app_cocoa_dict_bridge);
    for (const char* n : {"_$ss17_assertionFailure__4file4line5flagss5NeverOs12StaticStringV_SSAHSus6UInt32VtF",
                          "_$ss17_assertionFailure__5flagss5NeverOs12StaticStringV_SSs6UInt32VtF"})
        m[n] = reinterpret_cast<void*>(&app_swift_assertion_failure);
    m["_$ss27_stringCompareWithSmolCheck__9expectingSbs11_StringGutsV_ADs01_G16ComparisonResultOtF"] =
        reinterpret_cast<void*>(&app_string_compare_smol);
    m["_$ss18_DictionaryStorageC6resize8original8capacity4moveAByxq_Gs05__RawaB0C_SiSbtFZ"] =
        reinterpret_cast<void*>(&app_dict_storage_resize);
    m["_$sSS6appendyySSF"] = reinterpret_cast<void*>(&app_string_append);
    m["_$sSKsSS7ElementRtzrlE6joined9separatorS2S_tF"] = reinterpret_cast<void*>(&app_string_joined_thunk);
    m["_swift_arrayDestroy"] = reinterpret_cast<void*>(&app_array_destroy);
    g_array_destroy_impl = reinterpret_cast<uint64_t>(app::swift_runtime_symbol("swift_arrayDestroy"));
    g_dict_real_resize = reinterpret_cast<uint64_t>(
        app::swift_runtime_symbol("$ss18_DictionaryStorageC6resize8original8capacity4moveAByxq_Gs05__RawaB0C_SiSbtFZ"));
    log("bridge: resize passthrough = %#llx", static_cast<unsigned long long>(g_dict_real_resize));
    m["_$ss18_DictionaryStorageCMa"] = reinterpret_cast<void*>(&app_dictstorage_ma);
    m["_$ss6HasherV9_finalizeSiyF"] = reinterpret_cast<void*>(&app_hasher_finalize);
    m["_$ss6HasherV8finalizeSiyF"] = reinterpret_cast<void*>(&app_hasher_finalize);
    m["_$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF"] = reinterpret_cast<void*>(&app_nsstring_from_swift_string);
    m["_$sSa10FoundationE19_bridgeToObjectiveCSo7NSArrayCyF"] = reinterpret_cast<void*>(&app_nsarray_from_swift_array);
    m["_$sSS10FoundationE26_forceBridgeFromObjectiveC_6resultySo8NSStringC_SSSgztFZ"] = reinterpret_cast<void*>(&app_force_string_from_nsstring);
    m["_$sSS10FoundationE34_conditionallyBridgeFromObjectiveC_6resultSbSo8NSStringC_SSSgztFZ"] = reinterpret_cast<void*>(&app_cond_string_from_nsstring);
    m["_CACurrentMediaTime"] = reinterpret_cast<void*>(&app_CACurrentMediaTime);
    // notification names and other NSString constants exported by UIKit/QuartzCore
    for (const char* n : {"UIApplicationDidBecomeActiveNotification", "UIApplicationDidChangeStatusBarOrientationNotification",
                          "UIApplicationDidEnterBackgroundNotification", "UIApplicationDidReceiveMemoryWarningNotification",
                          "UIApplicationWillEnterForegroundNotification", "UIApplicationWillResignActiveNotification", "UIApplicationWillTerminateNotification",
                          "UIApplicationDidFinishLaunchingNotification", "UIDeviceOrientationDidChangeNotification", "UIDocumentStateChangedNotification",
                          "UITextFieldTextDidChangeNotification", "UIKeyboardWillShowNotification", "UIKeyboardWillHideNotification",
                          "UIKeyboardDidShowNotification", "UIKeyboardDidHideNotification", "UIKeyboardFrameEndUserInfoKey", "UIKeyboardFrameBeginUserInfoKey",
                          "UIApplicationLaunchOptionsURLKey", "UIApplicationLaunchOptionsRemoteNotificationKey", "UIApplicationLaunchOptionsLocalNotificationKey",
                          "UIApplicationLaunchOptionsSourceApplicationKey", "UIScreenDidConnectNotification", "UIScreenDidDisconnectNotification",
                          "UIWindowDidBecomeKeyNotification", "UIApplicationSignificantTimeChangeNotification", "UIContentSizeCategoryDidChangeNotification",
                          "UIApplicationOpenSettingsURLString", "UITrackingRunLoopMode", "UIApplicationStatusBarOrientationUserInfoKey"})
        const_string_symbol(m, (std::string("_") + n).c_str(), n);
    const_string_symbol(m, "_NSFontAttributeName", "NSFont");
    const_string_symbol(m, "_NSForegroundColorAttributeName", "NSForegroundColor");
    const_string_symbol(m, "_NSParagraphStyleAttributeName", "NSParagraphStyle");
    const_string_symbol(m, "_NSShadowAttributeName", "NSShadow");
    const_string_symbol(m, "_NSBackgroundColorAttributeName", "NSBackgroundColor");
    const_string_symbol(m, "_NSKernAttributeName", "NSKern");
    const_string_symbol(m, "_NSStrokeColorAttributeName", "NSStrokeColor");
    const_string_symbol(m, "_NSStrokeWidthAttributeName", "NSStrokeWidth");
    for (const char* n : {"kCAFillModeForwards", "kCAFillModeBoth", "kCAFillModeRemoved", "kCAFillModeBackwards", "kCAMediaTimingFunctionLinear",
                          "kCAMediaTimingFunctionEaseIn", "kCAMediaTimingFunctionEaseOut", "kCAMediaTimingFunctionEaseInEaseOut", "kCAMediaTimingFunctionDefault",
                          "kCATransitionFade", "kCATransitionPush", "kCATransitionMoveIn", "kCATransitionReveal", "kCATransitionFromLeft", "kCATransitionFromRight",
                          "kCATransitionFromTop", "kCATransitionFromBottom", "kCAAnimationLinear", "kCAAnimationDiscrete", "kCAGravityResizeAspect",
                          "kCAGravityResizeAspectFill", "kCAGravityResize", "kCAGravityCenter", "kCAFilterLinear", "kCAFilterNearest"})
        const_string_symbol(m, (std::string("_") + n).c_str(), n);
    static uint64_t bg_task_invalid = 0;
    m["_UIBackgroundTaskInvalid"] = &bg_task_invalid;
    static double long_press = 0.5;
    m["_UIWindowLevelNormal"] = new double(0);
    m["_UIWindowLevelAlert"] = new double(2000);
    m["_UIWindowLevelStatusBar"] = new double(1000);
    (void)long_press;
    static CGRect zero_rect{{0, 0}, {0, 0}};
    m["_UIEdgeInsetsZero"] = &zero_rect;
    // CGFloat exports: a data import is dereferenced as a double at the bound address, so a string constant here
    // would be read as the low bytes of a pointer.
    static double font_weight_regular = 0.0;
    static double font_weight_bold = 0.4;      // UIFontWeightBold
    static double no_intrinsic_metric = -1.0;  // UIViewNoIntrinsicMetric
    m["_UIFontWeightRegular"] = &font_weight_regular;
    m["_UIFontWeightBold"] = &font_weight_bold;
    m["_UIViewNoIntrinsicMetric"] = &no_intrinsic_metric;
}

}  // namespace app
