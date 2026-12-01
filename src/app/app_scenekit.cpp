// SceneKit bring-up + the loader-driven fake view tree (the pixel milestone, calc-3.24).
//
// The app's main surface is `PrimaryView : SCNView` with `chroma.scnassets/Main.scn`, plus UIKit keypads
// (`KeypadView`, `ButtonView`, `ReadoutView : UIView`). Before this file, SCNView/SCNScene/SCNNode only
// existed as the generic stub classes app_main.cpp's stub_class() creates on first import (every message
// a nil-returning stub), so nothing SceneKit-backed could be laid out or painted.
//
// Three independently switchable pieces live here:
//   * SceneKit stand-ins (always registered): SCNView/SCNScene/SCNMaterial/SCNNode/SCNCamera/SCNLight with
//     real state so a guest PrimaryView inherits layout, background and scene storage. No rendering beyond
//     the view's background colour: the software compositor in app_uikit.cpp paints that, so pixels do not
//     depend on SceneKit's scene graph.
//   * `LOADER_FAKE_CALC_UI=1`: the loader builds the calculator's view tree itself (window -> PrimaryView ->
//     ReadoutView + KeypadView -> 20 ButtonViews) and enters the run loop without running any guest startup
//     code (no storyboard, no delegate callbacks, no guest IMP on the tree). Layout goes through native
//     implementations, so a run reaches `painted N px` even if the guest's async main() dies.
//   * `LOADER_TOUCH_LOG=1`: each delivered touch logs the hit view; fake-tree buttons additionally log
//     their title/tag, and taps can be driven headless with the existing LOADER_APP_TAP="x,y@t;...".
//
// The .scn archives are detected and logged but not parsed (SceneKit archives are keyed plists; nothing in
// the pixel milestone needs their contents beyond a background colour).
#include "app.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace app {

id make_color(double r, double g, double b, double a);       // app_uikit.cpp
bool color_components(id c, double rgba[4]);                 // app_uikit.cpp
void ui_present();                                           // app_uikit.cpp (software compositor)

namespace {

Class C_SCNView, C_SCNScene, C_SCNMaterial, C_SCNNode, C_SCNCamera, C_SCNLight;

// SCNView keeps its state in a side table instead of an Ext: app_uikit.cpp owns ViewExt as the one Ext of a
// view object, and a second dynamic Ext type on the same object would make its vx() return null.
struct ScnView {
    id scene = nullptr;
    double fps = 60;
    bool camera_control = false, playing = false;
};
std::map<uintptr_t, ScnView>& scn_views() { static std::map<uintptr_t, ScnView> m; return m; }
ScnView* scn_view(id v) { auto it = scn_views().find(reinterpret_cast<uintptr_t>(v)); return it == scn_views().end() ? nullptr : &it->second; }

struct SceneExt : Ext {
    id material = nullptr;   // the background material
    id root = nullptr;
    ~SceneExt() override { release(material); release(root); }
};
SceneExt* scene_ext(id s) { return ext_get<SceneExt>(s); }

struct MaterialExt : Ext {
    id contents = nullptr;   // a UIColor (or a number)
    ~MaterialExt() override { release(contents); }
};
MaterialExt* material_ext(id m) { return ext_get<MaterialExt>(m); }

struct V3 { double x = 0, y = 0, z = 0; };
struct NodeExt : Ext {
    std::string name;
    id geometry = nullptr, camera = nullptr, light = nullptr;
    V3 pos;
    std::vector<id> children;
    id parent = nullptr;   // weak
    ~NodeExt() override {
        for (id c : children) { if (NodeExt* e = ext_as<NodeExt>(c)) e->parent = nullptr; release(c); }
        release(geometry); release(camera); release(light);
    }
};
NodeExt* node_ext(id n) { return ext_get<NodeExt>(n); }

id scene_background_color(id scene) {
    SceneExt* e = scene_ext(scene);
    if (!e || !e->material) return nullptr;
    return material_ext(e->material)->contents;
}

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

// ---- SceneKit classes -----------------------------------------------------------------------------------------
void define_scenekit() {
    // Stub classes for SCNView/SCNScene/SCNNode may already exist (app_main.cpp stub_class created them on
    // the first class import); def_class returns the existing class and we give it real methods. Either way
    // SCNView's superclass is UIView.
    C_SCNView = class_named("SCNView");
    if (!C_SCNView) C_SCNView = def_class("SCNView", "UIView");
    {
        Class V = C_SCNView;
        def(V, "scene", +[](id self, SEL) -> id { ScnView* s = scn_view(self); return s ? s->scene : nullptr; });
        def(V, "setScene:", +[](id self, SEL, id scene) {
            ScnView& s = scn_views()[reinterpret_cast<uintptr_t>(self)];
            id old = s.scene;
            s.scene = retain(scene);
            release(old);
            // A scene's background colour is what fills the view when nothing else draws: mirror it onto the
            // view background so the software compositor paints the colour SceneKit would clear to.
            if (id c = scene_background_color(scene)) send(self, "setBackgroundColor:", c);
        });
        def(V, "allowsCameraControl", +[](id self, SEL) -> bool { ScnView* s = scn_view(self); return s && s->camera_control; });
        def(V, "setAllowsCameraControl:", +[](id self, SEL, bool b) { scn_views()[reinterpret_cast<uintptr_t>(self)].camera_control = b; });
        def(V, "preferredFramesPerSecond", +[](id self, SEL) -> long { ScnView* s = scn_view(self); return s ? static_cast<long>(s->fps) : 60; });
        def(V, "setPreferredFramesPerSecond:", +[](id self, SEL, long f) { scn_views()[reinterpret_cast<uintptr_t>(self)].fps = f; });
        def(V, "isPlaying", +[](id self, SEL) -> bool { ScnView* s = scn_view(self); return s && s->playing; });
        def(V, "setPlaying:", +[](id self, SEL, bool p) { scn_views()[reinterpret_cast<uintptr_t>(self)].playing = p; });
        def(V, "play", +[](id self, SEL) { scn_views()[reinterpret_cast<uintptr_t>(self)].playing = true; });
        def(V, "pause", +[](id self, SEL) { scn_views()[reinterpret_cast<uintptr_t>(self)].playing = false; });
        for (const char* s : {"sceneDidLoad", "prepareForReuse"})
            def(V, s, +[](id, SEL) {});
        // Setter stubs: the guest's scalar/pointer arguments land in one register either way, so a single
        // unsigned-long-long IMP covers every scalar setter.
        for (const char* s : {"setAntialiasingMode:", "setRendersContinuously:", "setAutoenablesDefaultLighting:",
                              "setShowsStatistics:", "setDebugOptions:", "setOverlaySKScene:", "setLoops:",
                              "setPaused:", "setJitteringEnabled:", "setTemporalAntialiasingEnabled:",
                              "setWantsDepthPrepass:", "setRendersAsynchronously:", "setAutoresizingMask:",
                              "setContentScaleFactor:", "setBackgroundColor:"})
            def(V, s, +[](id, SEL, uint64_t) {});
        def(V, "antialiasingMode", +[](id, SEL) -> long { return 0; });
        def(V, "snapshot", +[](id, SEL) -> id { return nullptr; });
        def(V, "delegate", +[](id, SEL) -> id { return nullptr; });
        def(V, "setDelegate:", +[](id, SEL, id) {});
        def(V, "hitTest:options:", +[](id, SEL, CGPoint, id) -> id { return nullptr; });
    }

    C_SCNScene = class_named("SCNScene");
    if (!C_SCNScene) C_SCNScene = def_class("SCNScene", "NSObject");
    {
        Class S = C_SCNScene;
        defc(S, "scene", +[](id self, SEL) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
        defc(S, "sceneNamed:", +[](id self, SEL, id name) -> id {
            log("scn: sceneNamed:%s (stub scene, archive not parsed)", utf8(name).c_str());
            return autorelease(alloc(reinterpret_cast<Class>(self)));
        });
        defc(S, "sceneWithURL:options:error:", +[](id self, SEL, id url, id, id*) -> id {
            log("scn: sceneWithURL %s (stub scene, archive not parsed)", utf8(send(url, "path")).c_str());
            return autorelease(alloc(reinterpret_cast<Class>(self)));
        });
        defc(S, "sceneWithURL:", +[](id self, SEL, id url) -> id {
            return send_cls(reinterpret_cast<Class>(self), "sceneWithURL:options:error:", url, static_cast<id>(nullptr), static_cast<id*>(nullptr));
        });
        def(S, "background", +[](id self, SEL) -> id {
            SceneExt* e = scene_ext(self);
            if (!e->material) e->material = alloc(C_SCNMaterial);
            return e->material;
        });
        def(S, "rootNode", +[](id self, SEL) -> id {
            SceneExt* e = scene_ext(self);
            if (!e->root) e->root = alloc(C_SCNNode);
            return e->root;
        });
        for (const char* s : {"setPaused:", "setTimeIncrement:"})
            def(S, s, +[](id, SEL, uint64_t) {});
        def(S, "isPlaying", +[](id, SEL) -> bool { return false; });
    }

    C_SCNMaterial = class_named("SCNMaterial");
    if (!C_SCNMaterial) C_SCNMaterial = def_class("SCNMaterial", "NSObject");
    {
        Class M = C_SCNMaterial;
        def(M, "contents", +[](id self, SEL) -> id { return material_ext(self)->contents; });
        def(M, "setContents:", +[](id self, SEL, id c) {
            MaterialExt* e = material_ext(self);
            id old = e->contents;
            e->contents = retain(c);
            release(old);
        });
        // SCNMaterialProperty stand-in rolled into the material: .diffuse returns the material itself, so
        // `material.diffuse.contents = color` stores on the same record.
        def(M, "diffuse", +[](id self, SEL) -> id { return self; });
        def(M, "backgroundColor", +[](id self, SEL) -> id { return material_ext(self)->contents; });
        def(M, "setBackgroundColor:", +[](id self, SEL, id c) { send(self, "setContents:", c); });
    }

    C_SCNNode = class_named("SCNNode");
    if (!C_SCNNode) C_SCNNode = def_class("SCNNode", "NSObject");
    {
        Class N = C_SCNNode;
        def(N, "name", +[](id self, SEL) -> id { NodeExt* e = node_ext(self); return e->name.empty() ? nullptr : str(e->name); });
        def(N, "setName:", +[](id self, SEL, id n) { node_ext(self)->name = utf8(n); });
        def(N, "childNodes", +[](id self, SEL) -> id { return arr(node_ext(self)->children); });
        def(N, "addChildNode:", +[](id self, SEL, id child) {
            NodeExt* e = node_ext(self);
            NodeExt* c = node_ext(child);
            if (c->parent) {
                NodeExt* p = ext_as<NodeExt>(c->parent);
                if (p) {
                    auto it = std::find(p->children.begin(), p->children.end(), child);
                    if (it != p->children.end()) p->children.erase(it);
                    release(child);
                }
            }
            c->parent = self;
            retain(child);
            e->children.push_back(child);
        });
        def(N, "insertChildNode:atIndex:", +[](id self, SEL, id child, NSUInteger i) {
            send(self, "addChildNode:", child);
            NodeExt* e = node_ext(self);
            if (i < e->children.size())
                std::rotate(e->children.end() - 1, e->children.end(), e->children.end() - 1 - static_cast<long>(i));
        });
        def(N, "parentNode", +[](id self, SEL) -> id { return node_ext(self)->parent; });
        def(N, "position", +[](id self, SEL) -> CGPoint { const V3& p = node_ext(self)->pos; return {p.x, p.y}; });
        def(N, "setPosition:", +[](id self, SEL, CGPoint p) { node_ext(self)->pos = {p.x, p.y, 0}; });
        for (const char* s : {"setScale:", "setRotation:", "setEulerAngles:", "setPivot:", "setTransform:",
                              "setGeometry:", "setCamera:", "setLight:", "addLight:", "setOpacity:",
                              "setHidden:", "setCategoryBitMask:", "setRenderingOrder:", "setCastsShadow:"})
            def(N, s, +[](id, SEL, uint64_t) {});
        def(N, "geometry", +[](id self, SEL) -> id { return node_ext(self)->geometry; });
        def(N, "camera", +[](id self, SEL) -> id { return node_ext(self)->camera; });
        def(N, "light", +[](id self, SEL) -> id { return node_ext(self)->light; });
    }

    C_SCNCamera = class_named("SCNCamera");
    if (!C_SCNCamera) C_SCNCamera = def_class("SCNCamera", "NSObject");
    for (const char* s : {"setZNear:", "setZFar:", "setFieldOfView:", "setFocalLength:", "setSensorHeight:",
                          "setWantsHDR:", "setWantsExposureAdaptation:", "setExposureOffset:", "setBloomIntensity:"})
        def(C_SCNCamera, s, +[](id, SEL, uint64_t) {});
    def(C_SCNCamera, "zNear", +[](id, SEL) -> double { return 0.1; });
    def(C_SCNCamera, "zFar", +[](id, SEL) -> double { return 100; });

    C_SCNLight = class_named("SCNLight");
    if (!C_SCNLight) C_SCNLight = def_class("SCNLight", "NSObject");
    def(C_SCNLight, "setType:", +[](id, SEL, uint64_t) {});
    def(C_SCNLight, "setColor:", +[](id, SEL, id) {});
    def(C_SCNLight, "color", +[](id, SEL) -> id { return make_color(1, 1, 1, 1); });
}

// ---- the fake calculator tree ---------------------------------------------------------------------------------
// Titles in a 4x5 grid, row-major: a real calculator layout, so a tap can be told apart by title.
const char* const k_keys[20] = {"AC",  "+/-", "%", "\xc3\xb7", "7", "8", "9",   "\xc3\x97",
                                "4",   "5",   "6", "-",       "1", "2", "3",   "+",
                                "00",  "0",   ".", "="};
std::map<uintptr_t, std::string>& button_titles() { static std::map<uintptr_t, std::string> m; return m; }

void forget_object(id o) {
    button_titles().erase(reinterpret_cast<uintptr_t>(o));
    scn_views().erase(reinterpret_cast<uintptr_t>(o));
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
            log("scn: %s present (%ld bytes, stub renderer)", path.c_str(), size);
            id url = send_cls(class_named("NSURL"), "fileURLWithPath:", str(path));
            id scene = send_cls(scn, "sceneWithURL:options:error:", url, static_cast<id>(nullptr), static_cast<id*>(nullptr));
            if (scene && std::string(asset).find("Main") != std::string::npos) {
                // Mirror `scene.background.contents = color`: the colour the compositor paints for the view.
                if (SceneExt* e = scene_ext(scene)) {
                    if (!e->material) e->material = alloc(class_named("SCNMaterial"));
                    send(e->material, "setContents:", make_color(0.043, 0.047, 0.078, 1));
                }
                send(pv, "setScene:", scene);
            }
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
    define_scenekit();
}

}  // namespace app

// Called from app_uikit.cpp's app_UIApplicationMain when LOADER_FAKE_CALC_UI is set: builds the tree and enters
// the main run loop, skipping every guest-startup path (storyboard, delegate callbacks, scene connect).
extern "C" void app_fake_calc_ui_install() {
    app::fake_calc_ui_install();
    app::run_loop_forever();   // noreturn
}
