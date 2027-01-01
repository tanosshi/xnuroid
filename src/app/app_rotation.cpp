// Turning the device while an app runs: the surface changes shape, and an app that supports the new orientation is laid
// out for it in the order UIKit uses. An app that does not is fitted into the new surface upright.
#include <android/native_window.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "app_view.hpp"
#include "loader/armv7_bridge.hpp"

extern "C" ANativeWindow* host_window() __attribute__((weak));
extern "C" double host_safe_inset(int side);               // screen_metrics.hpp

namespace app {

id block_copy(id b);
void block_release(id b);
void* block_invoke_ptr(id b);
void post_note(const char* name, id object, id info);

namespace {

constexpr unsigned long kPortrait = 2, kLandscapeRight = 8, kLandscapeLeft = 16, kLandscape = kLandscapeRight | kLandscapeLeft;

struct TurnExt : Ext {                                     // the transition coordinator
    std::vector<id> alongside, completion;
    id container = nullptr;
    ~TurnExt() override { for (auto* list : {&alongside, &completion}) for (id b : *list) block_release(b); }
};

void run_blocks(std::vector<id>& blocks, id coordinator) {
    for (size_t i = 0; i < blocks.size(); ++i) reinterpret_cast<void (*)(id, id)>(block_invoke_ptr(blocks[i]))(blocks[i], coordinator);
}

void every_controller(id vc, const std::function<void(id)>& visit) {
    if (!vc) return;
    visit(vc);
    for (id child : std::vector<id>(arr_items(send(vc, "childViewControllers")))) every_controller(child, visit);
    if (id shown = send(vc, "presentedViewController")) every_controller(shown, visit);
}

bool allowed(const std::vector<id>& windows, bool landscape) {
    if (armv7bridge::is_imp) return false;                 // those apps turn by animating snapshots of their views, which has no counterpart here
    unsigned long mask = info_orientations();
    for (id w : windows)
        if (id root = send(w, "rootViewController")) { mask &= send<unsigned long>(root, "supportedInterfaceOrientations"); break; }
    return mask & (landscape ? kLandscape : kPortrait);
}

void turn(const std::vector<id>& windows, int px_w, int px_h, bool landscape) {
    const CGSize old = screen_points(), now = landscape ? CGSize{std::max(old.width, old.height), std::min(old.width, old.height)}
                                                        : CGSize{std::min(old.width, old.height), std::max(old.width, old.height)};
    const long before = screen_landscape() ? 3 : 1, after = landscape ? 3 : 1;
    id application = send_cls(class_named("UIApplication"), "sharedApplication");
    id coordinator = alloc(class_named("_UIRotationCoordinator"));
    auto* turning = ext_get<TurnExt>(coordinator);
    std::vector<id> roots;
    for (id w : windows) if (id root = send(w, "rootViewController")) roots.push_back(retain(root));

    post_note("UIDeviceOrientationDidChangeNotification", send_cls(class_named("UIDevice"), "currentDevice"), nullptr);
    post_note("UIApplicationWillChangeStatusBarOrientationNotification", application, nullptr);
    for (id root : roots) {
        if (responds(root, sel("willRotateToInterfaceOrientation:duration:"))) send<void>(root, "willRotateToInterfaceOrientation:duration:", after, 0.0);
        send<void>(root, "viewWillTransitionToSize:withTransitionCoordinator:", now, coordinator);
    }

    screen_turn(px_w, px_h, landscape);
    send<void>(application, "setStatusBarOrientation:", after);
    const CGRect full{{0, 0}, now};
    auto filled = [&](id v) { const CGSize z = view_find(v)->bounds.size; return z.width == old.width && z.height == old.height; };
    for (id w : windows) {
        if (!filled(w)) continue;
        std::vector<id> pages;                             // the root view and whatever is presented over it
        for (id v : view_find(w)->subviews) if (filled(v)) pages.push_back(retain(v));
        send<void>(w, "setFrame:", full);
        for (id v : pages) { send<void>(v, "setFrame:", full); layout_changed(v); release(v); }
        layout_changed(w);
    }
    for (id root : roots) {
        every_controller(root, [](id vc) { send<void>(vc, "traitCollectionDidChange:", id(nullptr)); });
        if (responds(root, sel("willAnimateRotationToInterfaceOrientation:duration:"))) send<void>(root, "willAnimateRotationToInterfaceOrientation:duration:", after, 0.0);
    }
    run_blocks(turning->alongside, coordinator);
    for (id w : windows) layout_tree(w);
    run_blocks(turning->completion, coordinator);
    for (id root : roots) {
        if (responds(root, sel("didRotateFromInterfaceOrientation:"))) send<void>(root, "didRotateFromInterfaceOrientation:", before);
        release(root);
    }
    post_note("UIApplicationDidChangeStatusBarOrientationNotification", application, nullptr);
    for (id w : windows) post_note("UIWindowDidRotateNotification", w, nullptr);
    release(coordinator);
}

// LOADER_APP_TURN="2,4" turns an app that runs without a window at those seconds after launch.
bool headless_turn(int* w, int* h) {
    static const char* next = getenv("LOADER_APP_TURN");
    static const double start = now_s();
    if (!next || !*next) return false;
    char* end = nullptr;
    const double at = std::strtod(next, &end);
    if (end == next || now_s() - start < at) return false;
    next = *end == ',' ? end + 1 : end;
    std::swap(*w, *h);
    return true;
}

}  // namespace

void rotation_sync() {
    if (!info_turns()) return;
    static double safe[4];                                 // the insets follow the surface a moment later
    bool moved = false;
    for (int i = 0; i < 4; ++i) if (const double now = host_safe_inset(i); now != safe[i]) { safe[i] = now; moved = true; }
    int have_w = 0, have_h = 0;
    screen_surface(&have_w, &have_h);
    int w = have_w, h = have_h;
    if (ANativeWindow* win = host_window ? host_window() : nullptr) { w = ANativeWindow_getWidth(win); h = ANativeWindow_getHeight(win); }
    else headless_turn(&w, &h);
    const bool resized = w > 0 && h > 0 && (w != have_w || h != have_h);
    if (!resized && !moved) return;
    id application = send_cls(class_named("UIApplication"), "sharedApplication");
    const std::vector<id> windows = application ? arr_items(send(application, "windows")) : std::vector<id>();
    if (!resized) {
        for (id window : windows) {
            layout_changed(window);
            for (id v : view_find(window)->subviews) layout_changed(v);
        }
        return;
    }
    if (std::none_of(windows.begin(), windows.end(), [](id v) { return send(v, "rootViewController") != nullptr; })) return;
    const bool now = screen_landscape(), want = w > h;
    if (want == now || !allowed(windows, want)) { screen_turn(w, h, now); return; }
    turn(windows, w, h, want);
}

void init_rotation() {
    Class C = def_class("_UIRotationCoordinator", "NSObject");
    def(C, "animateAlongsideTransition:completion:", +[](id self, SEL, id along, id done) -> bool {
        auto* e = ext_get<TurnExt>(self);
        if (along) e->alongside.push_back(block_copy(along));
        if (done) e->completion.push_back(block_copy(done));
        return true;
    });
    def(C, "animateAlongsideTransitionInView:animation:completion:", +[](id self, SEL, id, id along, id done) -> bool {
        return send<bool>(self, "animateAlongsideTransition:completion:", along, done);
    });
    def(C, "isAnimated", +[](id, SEL) -> bool { return false; });
    def(C, "isCancelled", +[](id, SEL) -> bool { return false; });
    def(C, "transitionDuration", +[](id, SEL) -> double { return 0; });
    def(C, "percentComplete", +[](id, SEL) -> double { return 1; });
    def(C, "containerView", +[](id, SEL) -> id { return send(send_cls(class_named("UIApplication"), "sharedApplication"), "keyWindow"); });
    def(C, "viewControllerForKey:", +[](id, SEL, id) -> id { return nullptr; });

    Class VC = class_named("UIViewController");
    def(VC, "viewWillTransitionToSize:withTransitionCoordinator:", +[](id self, SEL, CGSize size, id coordinator) {
        for (id child : std::vector<id>(arr_items(send(self, "childViewControllers"))))
            send<void>(child, "viewWillTransitionToSize:withTransitionCoordinator:", send<CGSize>(self, "sizeForChildContentContainer:withParentContainerSize:", child, size), coordinator);
    });
    def(VC, "sizeForChildContentContainer:withParentContainerSize:", +[](id, SEL, id, CGSize size) -> CGSize { return size; });
    for (Class c : {VC, class_named("UIView")}) def(c, "traitCollectionDidChange:", +[](id, SEL, id) {});
    def(VC, "supportedInterfaceOrientations", +[](id, SEL) -> unsigned long { return info_orientations(); });
    def(class_named("UIApplication"), "supportedInterfaceOrientationsForWindow:", +[](id, SEL, id) -> unsigned long { return info_orientations(); });
}

}  // namespace app
