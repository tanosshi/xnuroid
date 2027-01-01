// A view's host-side state, shared by UIKit (app_uikit.cpp) and the layout engine (app_autolayout.cpp).
#pragma once
#include <string>
#include <unordered_map>
#include <vector>

#include "app.hpp"

namespace app {

struct ViewExt;
ViewExt* view_find(id v);                                 // lookup only, over both the Ext slot and the side map

struct ViewExt : Ext {
    CGRect bounds{{0, 0}, {0, 0}};
    CGPoint center{0, 0};
    CGAffineTransform transform{1, 0, 0, 1, 0, 0};
    double alpha = 1, content_scale = 1;
    bool hidden = false, interaction = true, multitouch = false, opaque = true, clips = false, exclusive = false;
    bool translates = true;          // translatesAutoresizingMaskIntoConstraints
    bool needs_layout = true;
    double safe[4] = {0, 0, 0, 0};   // the insets the guest was last told about
    float hugging[2] = {250, 250}, resistance[2] = {750, 750};
    CGSize content{0, 0};            // UIScrollView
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
        for (id v : subviews) { if (ViewExt* e = view_find(v)) e->superview = nullptr; release(v); }
        for (id g : recognizers) release(g);
        release(layer);
        release(background);
        for (auto& kv : props) release(kv.second);
    }
};

struct Insets { double top = 0, left = 0, bottom = 0, right = 0; };
namespace armv7 { template <> struct Value<Insets> : Aggregate<Insets, double> {}; }

struct VCExt : Ext {
    id view = nullptr, presented = nullptr, title = nullptr, nib_name = nullptr, storyboard = nullptr;
    id presenting = nullptr, parent = nullptr;   // weak
    std::vector<id> children;
    std::unordered_map<std::string, id> props;
    bool loading = false, did_load = false;
    Insets bars;               // what this container draws over the edges of its children (a tab bar, a navigation bar)
    NSUInteger selected = 0;   // UITabBarController: index of the child on screen
    ~VCExt() override {
        if (view) if (ViewExt* e = view_find(view)) e->controller = nullptr;
        release(view); release(presented); release(title); release(nib_name); release(storyboard);
        for (id c : children) release(c);
        for (auto& kv : props) release(kv.second);
    }
};

void view_place(id v, CGRect frame);                      // sets the frame without sending anything to the guest
CGSize text_size(id s, id f, double max_w, long lines = 0);
bool screen_landscape();
double screen_scale();                                    // pixels per point
CGSize screen_points();
Insets view_safe_insets(id v);                            // how far the system bars and the cutout reach into v, in its window

void view_add(id parent, id child, long index = -1);
void view_remove(id child);
id view_get(id v, const char* key);                       // a property of the view; nil when unset
void view_put(id v, const char* key, id value);           // strings are copied, objects retained
VCExt* controller_state(id controller);
void controller_appear(id controller, bool appear);       // the callbacks of a controller entering or leaving the screen
id make_color(double r, double g, double b, double a);

// ---- app_scroll.cpp, app_table.cpp: scrolling, lists ----
void init_scroll_views();
void init_text_views();
void init_tables();
enum class TouchPhase { Began, Moved, Ended, Cancelled };
bool scroll_touch(id touched, TouchPhase phase, CGPoint window_point, double time);   // true once a scroll view has taken the touch
bool scroll_indicator(id v, CGRect* bar);                 // the bar to paint, in v's coordinates on screen
void scroll_set_offset(id v, CGPoint offset, bool animated);
Insets scroll_inset(id v);
void table_sweep(id root, int depth = 0);                 // brings every table under root up to date
void table_touch(id touched, TouchPhase phase);

// ---- app_bars.cpp, app_widgets.cpp: tab and navigation bars and their controllers; switches, sliders and the like ----
void init_bars();
void init_widgets();
enum class Glyph : long { Chevron, Check, Back, Search, Spinner, Info };
id glyph_view(Glyph g, double size, id color);            // autoreleased

// ---- app_rotation.cpp ----
void init_rotation();                                     // after every UIKit class exists
void rotation_sync();                                     // main thread, every frame: follows the surface's shape
unsigned long info_orientations();                        // Info.plist's orientations as a UIInterfaceOrientationMask
bool info_turns();                                        // both portrait and landscape are among them
void screen_surface(int* w, int* h);                      // pixels the screen was last laid out for
void screen_turn(int px_w, int px_h, bool landscape);

// ---- app_system_apps.cpp ----
void init_system_apps();                                  // after every UIKit class exists

// ---- app_nib.cpp ----
bool is_nib_archive(const std::string& data);             // app_nib_archive.cpp
id storyboard_controller(const std::string& name, const std::string& identifier);
void controller_decode(id vc, id coder);                  // tab item, segues and so on of a storyboard scene
bool perform_segue(id controller, id identifier, id sender);

// ---- app_gl.cpp ----
bool gl_drawable_layer(id layer);                         // OpenGL ES draws into this layer
bool gl_present_ui(const std::vector<uint8_t>& px, int w, int h, bool changed, bool over_gl);

// ---- app_autolayout.cpp ----
void init_autolayout();                                   // anchors, guides, constraints, UIStackView; after UIView exists
void layout_changed(id v);                                // v's own layout, and the constraints around it, are out of date
void constraints_detach(id v);                            // v leaves its superview: drops the constraints that tie its subtree to the rest
void layout_tree(id root, int depth = 0);                 // solves the constraints, then lays out the views that need it
void view_autoresize(id v, CGSize old_size);              // applies the children's autoresizing masks

// ---- app_motion.cpp ----
struct Shown { double alpha; CGPoint center; CGSize size; CGAffineTransform transform; };
Shown view_shown(id v, const ViewExt* e);                 // what is on screen now, animations applied
struct Change {                                           // put around a change to a view's state: animates it inside an animation block
    id v;
    double before[4][6] = {};
    explicit Change(id view);
    ~Change();
    Change(const Change&) = delete;
};
void layer_animate(id layer, id animation, id key);
void layer_stop(id layer, id key);                        // nil key: everything
id layer_animation(id layer, id key);
void init_motion();                                       // after UIView exists

// ---- app_control.cpp ----
void init_controls();                                     // after UIControl and UIButton exist
bool is_control(id v);
void control_cancel(id event);

}  // namespace app
