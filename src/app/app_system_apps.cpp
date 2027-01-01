// What Apple's own apps call beyond the public UIKit that App Store apps use: shared preferences, CoreText system fonts,
// label baselines, the edit menu, home screen shortcuts.
#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>

#include "app_font.hpp"
#include "app_view.hpp"

extern "C" int app_CalculatePerformExpression(const char* expression, int digits, int flags, char* answer);
extern "C" void* native_guest_dlopen(const char* path, int flags);
extern "C" void* native_guest_dlsym(void* handle, const char* name);

namespace app {
namespace {

id font_like(const FontExt* from, double size) {             // owned by the caller; size 0 keeps the one it has
    id f = alloc(class_named("UIFont"));
    auto* e = ext_get<FontExt>(f);
    if (from) { e->name = from->name; e->size = from->size; e->bold = from->bold; e->level = from->level; }
    if (size > 0) e->size = size;
    return f;
}

// UILabel puts one line of text in the middle of its bounds; the baseline follows from the font.
double label_baseline(id label) {
    const FontMetrics m = font_metrics(send(label, "font"));
    return std::max(0.0, (view_find(label)->bounds.size.height - (m.ascent + m.descent)) / 2) + m.ascent;
}

double label_scale(id label) {
    id text = send(label, "text");
    const double have = view_find(label)->bounds.size.width;
    if (!text || have <= 0 || !send<bool>(label, "adjustsFontSizeToFitWidth")) return 1;
    const double want = text_size(text, send(label, "font"), 0).width;
    return want > have ? std::max(send<double>(label, "minimumScaleFactor"), have / want) : 1;
}

struct MenuExt : Ext { bool visible = false; };
struct ShortcutExt : Ext {
    id type = nullptr, title = nullptr, subtitle = nullptr, icon = nullptr, info = nullptr;
    ~ShortcutExt() override { for (id o : {type, title, subtitle, icon, info}) release(o); }
};
struct ClipExt : Ext { id text = nullptr; long changes = 0; ~ClipExt() override { release(text); } };

void menu_show(id menu, bool on) {
    bool& visible = ext_get<MenuExt>(menu)->visible;
    if (visible == on) return;
    visible = on;
    if (!on) send<void>(send_cls(class_named("NSNotificationCenter"), "defaultCenter"), "postNotificationName:object:", str("UIMenuControllerDidHideMenuNotification"), menu);
}

CGRect centered_x(CGRect r, CGRect in) { return {{in.origin.x + (in.size.width - r.size.width) / 2, r.origin.y}, r.size}; }

}  // namespace

void init_system_apps() {
    Class C = class_named("UIColor");
#define SYSTEM_COLOR(NAME, R, G, B) defc(C, NAME, +[](id, SEL) -> id { return make_color(R / 255.0, G / 255.0, B / 255.0, 1); })
    SYSTEM_COLOR("systemBlackColor", 0, 0, 0);
    SYSTEM_COLOR("systemWhiteColor", 255, 255, 255);
    SYSTEM_COLOR("systemRedColor", 255, 59, 48);
    SYSTEM_COLOR("systemOrangeColor", 255, 149, 0);
    SYSTEM_COLOR("systemYellowColor", 255, 204, 0);
    SYSTEM_COLOR("systemGreenColor", 52, 199, 89);
    SYSTEM_COLOR("systemTealColor", 90, 200, 250);
    SYSTEM_COLOR("systemBlueColor", 0, 122, 255);
    SYSTEM_COLOR("systemIndigoColor", 88, 86, 214);
    SYSTEM_COLOR("systemPurpleColor", 175, 82, 222);
    SYSTEM_COLOR("systemPinkColor", 255, 45, 85);
    SYSTEM_COLOR("systemGrayColor", 142, 142, 147);
#undef SYSTEM_COLOR

    Class V = class_named("UIView"), L = class_named("UILabel"), W = class_named("UIWindow");
    def(V, "convertRect:fromCoordinateSpace:", +[](id self, SEL, CGRect r, id from) -> CGRect { return send<CGRect>(self, "convertRect:fromView:", r, from); });
    def(V, "convertRect:toCoordinateSpace:", +[](id self, SEL, CGRect r, id to) -> CGRect { return send<CGRect>(self, "convertRect:toView:", r, to); });
    def(V, "convertPoint:fromCoordinateSpace:", +[](id self, SEL, CGPoint p, id from) -> CGPoint { return send<CGPoint>(self, "convertPoint:fromView:", p, from); });
    def(V, "convertPoint:toCoordinateSpace:", +[](id self, SEL, CGPoint p, id to) -> CGPoint { return send<CGPoint>(self, "convertPoint:toView:", p, to); });
    def(V, "size", +[](id self, SEL) -> CGSize { return view_find(self)->bounds.size; });
    def(V, "setSize:", +[](id self, SEL, CGSize z) { send<void>(self, "setFrame:", CGRect{send<CGRect>(self, "frame").origin, z}); });
    def(V, "origin", +[](id self, SEL) -> CGPoint { return send<CGRect>(self, "frame").origin; });
    def(V, "setOrigin:", +[](id self, SEL, CGPoint p) { send<void>(self, "setFrame:", CGRect{p, send<CGRect>(self, "frame").size}); });
    def(V, "insertSubview:below:", +[](id self, SEL, id v, id other) { send<void>(self, "insertSubview:belowSubview:", v, other); });
    def(V, "insertSubview:above:", +[](id self, SEL, id v, id other) { send<void>(self, "insertSubview:aboveSubview:", v, other); });
    def(V, "_accessibilitySetInterfaceStyleIntent:", +[](id, SEL, unsigned long) {});
    for (const char* name : {"_setCornerRadius:", "_setContinuousCornerRadius:"})
        def(V, name, +[](id self, SEL, double r) { send<void>(send(self, "layer"), "setCornerRadius:", r); });
    def(V, "_firstBaselineOffsetFromTop", +[](id, SEL) -> double { return 0; });
    def(V, "_baselineOffsetFromBottom", +[](id, SEL) -> double { return 0; });

    for (const char* name : {"_firstBaselineOffsetFromTop", "_firstLineBaselineOffsetFromBoundsTop", "_lastLineBaseline"})
        def(L, name, +[](id self, SEL) -> double { return label_baseline(self); });
    for (const char* name : {"_firstLineBaselineFrameOriginY", "_lastLineBaselineFrameOriginY"})
        def(L, name, +[](id self, SEL) -> double { return send<CGRect>(self, "frame").origin.y + label_baseline(self); });
    def(L, "_baselineOffsetFromBottom", +[](id self, SEL) -> double { return view_find(self)->bounds.size.height - label_baseline(self); });
    def(L, "_actualScaleFactor", +[](id self, SEL) -> double { return label_scale(self); });
    def(L, "_defaultAttributes", +[](id self, SEL) -> id {
        id d = send_cls(class_named("NSMutableDictionary"), "dictionary");
        if (id f = send(self, "font")) send<void>(d, "setObject:forKey:", f, str("NSFont"));
        if (id c = send(self, "textColor")) send<void>(d, "setObject:forKey:", c, str("NSColor"));
        return d;
    });

    def(W, "initWithContentRect:", +[](id self, SEL, CGRect r) -> id { return send(self, "initWithFrame:", r); });
    def(W, "windowScene", +[](id, SEL) -> id { return nullptr; });
    def(W, "_isSecure", +[](id, SEL) -> bool { return false; });

    Class F = class_named("UIFont"), FD = class_named("UIFontDescriptor");
    def(FD, "postscriptName", +[](id self, SEL) -> id { return str(ext_get<FontExt>(self)->name); });
    for (Class c : {F, FD}) def(c, "symbolicTraits", +[](id self, SEL) -> uint32_t { return ext_get<FontExt>(self)->bold ? 2 : 0; });

    Class A = class_named("UIApplication");
    def(A, "setShortcutItems:", +[](id, SEL, id) {});   // the launcher owns the home screen
    def(A, "shortcutItems", +[](id, SEL) -> id { return send_cls(class_named("NSArray"), "array"); });
    def(A, "statusBar", +[](id, SEL) -> id {                // never in a window: Android draws the real one
        static id bar = send(send_cls(class_named("UIStatusBar"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {screen_points().width, 20}});
        return bar;
    });
    Class SB = def_class("UIStatusBar", "UIView");
    def(SB, "defaultHeight", +[](id, SEL) -> double { return 20; });
    defc(SB, "defaultHeight", +[](id, SEL) -> double { return 20; });

    Class SI = def_class("UIApplicationShortcutIcon", "NSObject");
    for (const char* name : {"iconWithSystemImageName:", "iconWithTemplateImageName:"})
        defc(SI, name, +[](id self, SEL, id) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
    defc(SI, "iconWithType:", +[](id self, SEL, long) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });
    Class SH = def_class("UIApplicationShortcutItem", "NSObject");
    def(SH, "initWithType:localizedTitle:localizedSubtitle:icon:userInfo:", +[](id self, SEL, id type, id title, id subtitle, id icon, id info) -> id {
        auto* e = ext_get<ShortcutExt>(self);
        e->type = retain(type); e->title = retain(title); e->subtitle = retain(subtitle); e->icon = retain(icon); e->info = retain(info);
        return self;
    });
    def(SH, "initWithType:localizedTitle:", +[](id self, SEL, id type, id title) -> id {
        return send(self, "initWithType:localizedTitle:localizedSubtitle:icon:userInfo:", type, title, id(nullptr), id(nullptr), id(nullptr));
    });
    def(SH, "type", +[](id self, SEL) -> id { return ext_get<ShortcutExt>(self)->type; });
    def(SH, "localizedTitle", +[](id self, SEL) -> id { return ext_get<ShortcutExt>(self)->title; });
    def(SH, "localizedSubtitle", +[](id self, SEL) -> id { return ext_get<ShortcutExt>(self)->subtitle; });
    def(SH, "icon", +[](id self, SEL) -> id { return ext_get<ShortcutExt>(self)->icon; });
    def(SH, "userInfo", +[](id self, SEL) -> id { return ext_get<ShortcutExt>(self)->info; });

    Class M = def_class("UIMenuController", "NSObject");
    defc(M, "sharedMenuController", +[](id self, SEL) -> id { static id menu = alloc(reinterpret_cast<Class>(self)); return menu; });
    def(M, "isMenuVisible", +[](id self, SEL) -> bool { return ext_get<MenuExt>(self)->visible; });
    def(M, "setMenuVisible:", +[](id self, SEL, bool on) { menu_show(self, on); });
    def(M, "setMenuVisible:animated:", +[](id self, SEL, bool on, bool) { menu_show(self, on); });
    def(M, "setTargetRect:inView:", +[](id, SEL, CGRect, id) {});
    def(M, "showMenuFromView:rect:", +[](id self, SEL, id, CGRect) { menu_show(self, true); });
    def(M, "hideMenu", +[](id self, SEL) { menu_show(self, false); });
    def(M, "update", +[](id, SEL) {});

    Class K = def_class("UIKeyboardImpl", "UIView");
    for (const char* name : {"sharedInstance", "activeInstance"}) defc(K, name, +[](id, SEL) -> id { return nullptr; });

    Class PB = class_named("UIPasteboard");
    def(PB, "string", +[](id self, SEL) -> id { return ext_get<ClipExt>(self)->text; });
    def(PB, "setString:", +[](id self, SEL, id s) {
        auto* e = ext_get<ClipExt>(self);
        id old = e->text;
        e->text = send(s, "copy");
        ++e->changes;
        release(old);
    });
    def(PB, "hasStrings", +[](id self, SEL) -> bool { return ext_get<ClipExt>(self)->text != nullptr; });
    def(PB, "changeCount", +[](id self, SEL) -> long { return ext_get<ClipExt>(self)->changes; });

    Class T = def_class("UITraitCollection", "NSObject");
    defc(T, "currentTraitCollection", +[](id self, SEL) -> id { static id t = alloc(reinterpret_cast<Class>(self)); return t; });
    def(T, "verticalSizeClass", +[](id, SEL) -> long { const CGSize s = screen_points(); return s.width > s.height ? 1 : 2; });
    def(T, "horizontalSizeClass", +[](id, SEL) -> long { const CGSize s = screen_points(); return std::min(s.width, s.height) >= 700 ? 2 : 1; });
    def(T, "userInterfaceStyle", +[](id, SEL) -> long { return 1; });
    def(T, "displayScale", +[](id, SEL) -> double { return screen_scale(); });
    def(T, "userInterfaceIdiom", +[](id, SEL) -> long { const CGSize s = screen_points(); return std::min(s.width, s.height) >= 700 ? 1 : 0; });
    def(T, "preferredContentSizeCategory", +[](id, SEL) -> id { return str("UICTContentSizeCategoryL"); });
    for (Class c : {V, class_named("UIViewController"), class_named("UIScreen")})
        def(c, "traitCollection", +[](id, SEL) -> id { return send_cls(class_named("UITraitCollection"), "currentTraitCollection"); });
}

void register_system_app_symbols(std::unordered_map<std::string, void*>& m) {
    auto r = [&](const char* name, auto fn) { m[name] = reinterpret_cast<void*>(+fn); };
    r("_CPCopySharedResourcesPreferencesDomainForDomain", [](id domain) -> id { return send(domain, "copy"); });
    r("_CFPreferencesSynchronize", [](id, id, id) -> bool { return send<bool>(send_cls(class_named("NSUserDefaults"), "standardUserDefaults"), "synchronize"); });
    // Darwin notifications come from other processes, and no other iOS process runs here.
    r("_CFNotificationCenterGetDarwinNotifyCenter", []() -> id { static id center = alloc(class_named("NSObject")); return center; });
    r("_CFNotificationCenterAddObserver", [](id, const void*, void*, id, const void*, long) {});
    r("_CFNotificationCenterRemoveObserver", [](id, const void*, id, const void*) {});
    r("_MGGetBoolAnswer", [](id) -> bool { return false; });
    r("_UIAccessibilityIsBoldTextEnabled", []() -> bool { return false; });
    r("_UIAccessibilityIsVoiceOverRunning", []() -> bool { return false; });
    r("_UIRectCenteredXInRect", [](CGRect a, CGRect b) -> CGRect { return centered_x(a, b); });
    m["_dlopen"] = reinterpret_cast<void*>(&native_guest_dlopen);
    m["_dlsym"] = reinterpret_cast<void*>(&native_guest_dlsym);
    r("__sl_dlopen_audited", [](const char* const* paths, int flags) -> void* {   // the first path that opens; a null ends the list
        for (; paths && *paths; ++paths)
            if (void* handle = native_guest_dlopen(*paths, flags)) return handle;
        return nullptr;
    });
    r("_CalculatePerformExpression", [](const char* text, int digits, int flags, char* answer) -> int { return app_CalculatePerformExpression(text, digits, flags, answer); });
    r("_CTFontCreateCopyOfSystemUIFontWithGrade", [](id font, int) -> id {   // the grade thickens strokes only
        return font_like(ext_as<FontExt>(font), 0);
    });
    r("_CTFontCreateWithFontDescriptor", [](id descriptor, double size, const void*) -> id {
        return font_like(ext_as<FontExt>(descriptor), size);
    });
    r("_CTFontDescriptorCreateCopyWithAttributes", [](id descriptor, id attributes) -> id { return retain(send(descriptor, "fontDescriptorByAddingAttributes:", attributes)); });
}

}  // namespace app
