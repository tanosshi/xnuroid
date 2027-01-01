// A diagnostic view tree, off unless LOADER_FAKE_CALC_UI=1: the loader builds a window with a keypad out of the app's view
// classes and enters the run loop without running any guest startup code, to check the compositor and touch delivery on
// their own. It is not the app. LOADER_TOUCH_LOG=1 logs each delivered touch; LOADER_APP_TAP="x,y@t;..." drives taps.
#include "app.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace app {

id make_color(double r, double g, double b, double a);       // app_uikit.cpp
bool color_components(id c, double rgba[4]);                 // app_uikit.cpp
void init_scene();                                           // app_scene.cpp: the SceneKit classes
void ui_present();                                           // app_uikit.cpp (software compositor)

namespace {

// Guest overrides must not run while the fake tree is being built: the milestone depends on not entering
// guest code. When the found IMP lives in the image, route the message to the native superclass instead.
bool imp_is_guest(id obj, const char* name) {
    IMP imp = lookup(obj, sel(name));
    return imp && in_image(reinterpret_cast<const void*>(imp));
}
template <class... A>
static void vset(id v, const char* name, A... a) {
    if (imp_is_guest(v, name)) send_super(v, class_of(v), name, a...);
    else send(v, name, a...);
}

// ---- the fake calculator tree ---------------------------------------------------------------------------------
// Titles in a 4x5 grid, row-major: a real calculator layout, so a tap can be told apart by title.
const char* const k_keys[20] = {"AC",  "+/-", "%", "\xc3\xb7", "7", "8", "9",   "\xc3\x97",
                                "4",   "5",   "6", "-",       "1", "2", "3",   "+",
                                "00",  "0",   ".", "="};
std::map<uintptr_t, std::string>& button_titles() { static std::map<uintptr_t, std::string> m; return m; }

void forget_object(id o) {
    button_titles().erase(reinterpret_cast<uintptr_t>(o));
}

// touchesBegan on a fake-tree ButtonView: name the key that received the tap, then keep the responder chain.
void define_button_touch(Class cls) {
    if (lookup_noforward(reinterpret_cast<id>(cls), sel("touchesBegan:withEvent:"))) return;   // the guest handles touches itself
    def(cls, "touchesBegan:withEvent:", +[](id self, SEL, id touches, id event) {
        auto it = button_titles().find(reinterpret_cast<uintptr_t>(self));
        if (getenv("LOADER_TOUCH_LOG")) {
            CGPoint p{0, 0};
            if (id t = send<id>(touches, "anyObject")) p = send<CGPoint>(t, "locationInView:", self);
            log("touch: %s '%s' touchesBegan at %.1f,%.1f (tag %ld)", class_name(class_of(self)),
                it != button_titles().end() ? it->second.c_str() : "?", p.x, p.y, send<long>(self, "tag"));
        }
        send_super(self, class_of(self), "touchesBegan:withEvent:", touches, event);
    });
}

id make_key_button(Class cls, CGRect frame, id bg, const char* title, long tag) {
    id b = send(send_cls(cls, "alloc"), "initWithFrame:", frame);
    vset(b, "setBackgroundColor:", bg);
    vset(b, "setTag:", tag);
    vset(b, "setUserInteractionEnabled:", true);
    button_titles()[reinterpret_cast<uintptr_t>(b)] = title;
    // The guest draws its key glyphs with CoreText, which does not exist here, so the loader puts the title in a real
    // UILabel child: the software compositor paints a label's `text` with the device font, so the keypad shows digits
    // instead of a grid of blank keys.
    if (Class label_cls = class_named("UILabel")) {
        const double size = frame.size.height * 0.42;
        id label = send(send_cls(label_cls, "alloc"), "initWithFrame:", CGRect{{0, 0}, frame.size});
        vset(label, "setText:", str(title));
        vset(label, "setTextColor:", make_color(1, 1, 1, 1));
        vset(label, "setTextAlignment:", 1L);   // centre
        vset(label, "setBackgroundColor:", make_color(0, 0, 0, 0));
        vset(label, "setUserInteractionEnabled:", false);
        if (Class font_cls = class_named("UIFont")) {
            id f = send_cls(font_cls, "systemFontOfSize:", size);
            if (f) vset(label, "setFont:", f);
        }
        send(b, "addSubview:", label);
    }
    define_button_touch(cls);
    return b;
}

// LOADER_FAKE_CALC_UI=1: build the calculator's view tree from the guest's own view classes where they are
// registered (PrimaryView, ButtonView, ...), but never run guest code: allocation only, layout through native
// implementations. Everything painted comes from the software compositor in app_uikit.cpp.
void fake_calc_ui_install() {
    Class scn = class_named("SCNScene");

    id screen = send_cls(class_named("UIScreen"), "mainScreen");
    const CGRect sb = send<CGRect>(screen, "bounds");
    const double w = sb.size.width, h = sb.size.height;
    log("fake calc UI: screen %.0fx%.0f", w, h);

    // The primary surface: the app's own PrimaryView (an SCNView subclass) when the guest registered it, so
    // the tree and the touch logs name real app classes. Allocating it must not run its Swift init.
    Class primary = class_named("PrimaryView");
    if (primary)
        log("fake calc UI: guest PrimaryView registered (super %s), allocated without running its init",
            class_name(superclass_of(primary)));
    else {
        primary = def_class("PrimaryView", "SCNView");
        log("fake calc UI: guest PrimaryView not registered, using a native stand-in");
    }
    Class keypad_cls = class_named("KeypadView");
    if (!keypad_cls) keypad_cls = def_class("KeypadView", "UIView");
    Class button_cls = class_named("ButtonView");
    if (!button_cls) button_cls = def_class("ButtonView", "UIView");
    Class readout_cls = class_named("ReadoutView");
    if (!readout_cls) readout_cls = def_class("ReadoutView", "UIView");

    id win = send(send_cls(class_named("UIWindow"), "alloc"), "initWithFrame:", sb);

    id pv = alloc(primary);   // no init: the guest's Swift init is the startup we are bypassing
    vset(pv, "setFrame:", sb);
    vset(pv, "setBackgroundColor:", make_color(0.043, 0.047, 0.078, 1));   // Main.scn scene background
    vset(pv, "setClipsToBounds:", true);
    send(win, "addSubview:", pv);

    // SceneKit bring-up: attach the bundled scene so the run log names the archives the app ships and guest
    // code reaching `scene` later finds one already attached.
    for (const char* asset : {"chroma.scnassets/Main.scn", "chroma.scnassets/Numbers.scn"}) {
        std::string path = bundle_dir() + "/" + asset;
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) {
            std::string alt = bundle_dir() + "/Payload/andyworks-calculator.app/" + asset;
            f = fopen(alt.c_str(), "rb");
            if (f) path = alt;
        }
        if (f) {
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fclose(f);
            log("scn: %s present (%ld bytes)", path.c_str(), size);
            id url = send_cls(class_named("NSURL"), "fileURLWithPath:", str(path));
            id scene = send_cls(scn, "sceneWithURL:options:error:", url, static_cast<id>(nullptr), static_cast<id*>(nullptr));
            if (scene && std::string(asset).find("Main") != std::string::npos) send(pv, "setScene:", scene);
        } else {
            log("scn: %s not found in bundle", asset);
        }
    }

    // Readout: a panel the digits render into (Numbers.scn); a flat colour for the pixel milestone.
    id readout = send(send_cls(readout_cls, "alloc"), "initWithFrame:", CGRect{{10, 16}, {w - 20, 130}});
    vset(readout, "setBackgroundColor:", make_color(0.078, 0.086, 0.118, 1));
    vset(readout, "setTag:", 1);
    send(pv, "addSubview:", readout);
    // The display: a right-aligned label, the same text path the keys use.
    if (Class label_cls = class_named("UILabel")) {
        id display = send(send_cls(label_cls, "alloc"), "initWithFrame:", CGRect{{16, 8}, {w - 52, 114}});
        vset(display, "setText:", str("0"));
        vset(display, "setTextColor:", make_color(0.95, 0.96, 0.98, 1));
        vset(display, "setTextAlignment:", 2L);   // right
        vset(display, "setBackgroundColor:", make_color(0, 0, 0, 0));
        vset(display, "setUserInteractionEnabled:", false);
        if (Class font_cls = class_named("UIFont")) {
            id f = send_cls(font_cls, "boldSystemFontOfSize:", 68.0);
            if (f) vset(display, "setFont:", f);
        }
        send(readout, "addSubview:", display);
    }

    // Keypad: 4 columns x 5 rows of keys filling the bottom of the screen.
    const double margin = 10, gap = 8, keypad_h = 440;
    id keypad = send(send_cls(keypad_cls, "alloc"), "initWithFrame:", CGRect{{0, h - keypad_h}, {w, keypad_h}});
    vset(keypad, "setBackgroundColor:", make_color(0.055, 0.06, 0.098, 1));
    vset(keypad, "setTag:", 2);
    send(pv, "addSubview:", keypad);
    const double bw = (w - margin * 2 - gap * 3) / 4, bh = (keypad_h - margin * 2 - gap * 4) / 5;
    int buttons = 0;
    for (int i = 0; i < 20; ++i) {
        const int col = i % 4, row = i / 4;
        CGRect f{{margin + col * (bw + gap), margin + row * (bh + gap)}, {bw, bh}};
        double r = 0.153, g = 0.165, b = 0.196;   // digit keys
        if (i == 0) { r = 0.79; g = 0.24; b = 0.21; }                                            // AC
        else if (i == 3 || i == 7 || i == 11 || i == 15 || i == 19) { r = 0.92; g = 0.50; b = 0.10; }   // operators
        id btn = make_key_button(button_cls, f, make_color(r, g, b, 1), k_keys[i], 100 + i);
        send(keypad, "addSubview:", btn);
        ++buttons;
    }

    send(win, "makeKeyWindow");
    vset(win, "setHidden:", false);
    log("fake calc UI: %s key, PrimaryView with readout, keypad and %d buttons; run loop next",
        class_name(class_of(win)), buttons);
    ui_present();   // log `painted N px` now, before the first run-loop pass
}

}  // namespace

void init_scenekit() {
    static bool done = false;
    if (done) return;
    done = true;
    add_dealloc_hook([](id o) { forget_object(o); });
    init_scene();
}

}  // namespace app

// Called from app_uikit.cpp's app_UIApplicationMain when LOADER_FAKE_CALC_UI is set: builds the tree and enters
// the main run loop, skipping every guest-startup path (storyboard, delegate callbacks, scene connect).
extern "C" void app_fake_calc_ui_install() {
    app::fake_calc_ui_install();
    app::run_loop_forever();   // noreturn
}
