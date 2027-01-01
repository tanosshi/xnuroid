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

void view_place(id v, CGRect frame);                      // sets the frame without sending anything to the guest
CGSize text_size(id s, id f, double max_w, long lines = 0);
double screen_scale();                                    // pixels per point
struct Insets { double top = 0, left = 0, bottom = 0, right = 0; };
Insets view_safe_insets(id v);                            // how far the system bars and the cutout reach into v, in its window

// ---- app_autolayout.cpp ----
void init_autolayout();                                   // anchors, guides, constraints, UIStackView; after UIView exists
void layout_changed(id v);                                // v's own layout, and the constraints around it, are out of date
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
