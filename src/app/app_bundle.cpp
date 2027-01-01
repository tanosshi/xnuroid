// Resource bundles inside the app (Swift packages ship theirs this way) and the haptic feedback generators.
#include <dirent.h>
#include <sys/stat.h>

#include <map>

#include "app.hpp"

extern "C" void host_vibrate(int ms, int amplitude);       // haptics.cpp

namespace app {
namespace {
struct BundleExt : Ext {
    std::string dir;
    id info = nullptr;
    std::map<std::string, id> tables;
    ~BundleExt() override { release(info); for (auto& t : tables) release(t.second); }
};
BundleExt* bx(id b) { return ext_get<BundleExt>(b); }
bool exists(const std::string& p, bool dir) { struct stat st; return !stat(p.c_str(), &st) && (S_ISDIR(st.st_mode) != 0) == dir; }
id file_url(const std::string& p) { return send_cls(class_named("NSURL"), "fileURLWithPath:", str(p)); }

std::string find(id b, const std::string& name, const std::string& type, const std::string& sub) {
    const std::string file = type.empty() ? name : name + "." + type, base = bx(b)->dir + (sub.empty() ? "" : "/" + sub);
    for (const auto& l : localization_dirs(bx(b)->dir)) { const std::string p = base + (l.empty() ? "" : "/" + l) + "/" + file; if (exists(p, false) || exists(p, true)) return p; }
    return "";
}
id info(id b) {
    BundleExt* e = bx(b);
    if (!e->info) {
        std::string data;
        if (read_file(e->dir + "/Info.plist", data)) e->info = plist_parse(reinterpret_cast<const uint8_t*>(data.data()), data.size(), false);
        if (!e->info || !is_dict(e->info)) e->info = dict_new(false);
    }
    return e->info;
}
// The bundle at a path: the app's own, a directory, or nil.
id at_path(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    if (p.empty()) return nullptr;
    if (p == bundle_dir()) return retain(send_cls(class_named("NSBundle"), "mainBundle"));
    static auto* all = new std::map<std::string, id>();    // bundles are unique and live on, as in Foundation
    id& b = (*all)[p];
    if (!b) {
        if (!exists(p, true)) { all->erase(p); return nullptr; }
        b = alloc(class_named("_NSNestedBundle"));
        bx(b)->dir = p;
    }
    return retain(b);
}

struct Haptic : Ext { long style = 1; };
}  // namespace

void init_bundles() {
    Class B = class_named("NSBundle");
    def(B, "initWithPath:", +[](id self, SEL, id p) -> id { id b = at_path(utf8(p)); release(self); return b; });
    def(B, "initWithURL:", +[](id self, SEL, id u) -> id { id b = u ? at_path(utf8(send(u, "path"))) : nullptr; release(self); return b; });
    defc(B, "bundleWithPath:", +[](id, SEL, id p) -> id { return autorelease(at_path(utf8(p))); });
    defc(B, "bundleWithURL:", +[](id, SEL, id u) -> id { return u ? autorelease(at_path(utf8(send(u, "path")))) : nullptr; });

    Class N = def_class("_NSNestedBundle", "NSBundle");
    for (const char* s : {"bundlePath", "resourcePath"}) def(N, s, +[](id b, SEL) -> id { return str(bx(b)->dir); });
    for (const char* s : {"bundleURL", "resourceURL"}) def(N, s, +[](id b, SEL) -> id { return file_url(bx(b)->dir); });
    for (const char* s : {"infoDictionary", "localizedInfoDictionary"}) def(N, s, +[](id b, SEL) -> id { return info(b); });
    def(N, "objectForInfoDictionaryKey:", +[](id b, SEL, id k) -> id { return dict_get(info(b), k); });
    def(N, "bundleIdentifier", +[](id b, SEL) -> id { return dict_get(info(b), "CFBundleIdentifier"); });
    def(N, "executablePath", +[](id, SEL) -> id { return nullptr; });
    auto path = [](id b, id name, id type, id dir) { return find(b, utf8(name), utf8(type), utf8(dir)); };
    static auto find_path = path;
    def(N, "pathForResource:ofType:", +[](id b, SEL, id n, id t) -> id { const auto p = find_path(b, n, t, nullptr); return p.empty() ? nullptr : str(p); });
    def(N, "pathForResource:ofType:inDirectory:", +[](id b, SEL, id n, id t, id d) -> id { const auto p = find_path(b, n, t, d); return p.empty() ? nullptr : str(p); });
    def(N, "pathForResource:ofType:inDirectory:forLocalization:", +[](id b, SEL, id n, id t, id d, id) -> id { const auto p = find_path(b, n, t, d); return p.empty() ? nullptr : str(p); });
    def(N, "URLForResource:withExtension:", +[](id b, SEL, id n, id t) -> id { const auto p = find_path(b, n, t, nullptr); return p.empty() ? nullptr : file_url(p); });
    def(N, "URLForResource:withExtension:subdirectory:", +[](id b, SEL, id n, id t, id d) -> id { const auto p = find_path(b, n, t, d); return p.empty() ? nullptr : file_url(p); });
    def(N, "pathsForResourcesOfType:inDirectory:", +[](id b, SEL, id type, id dir) -> id {
        const std::string base = bx(b)->dir + (utf8(dir).empty() ? "" : "/" + utf8(dir)), ext = utf8(type).empty() ? "" : "." + utf8(type);
        std::vector<id> out;
        if (DIR* d = opendir(base.c_str())) {
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n != "." && n != ".." && n.size() >= ext.size() && !n.compare(n.size() - ext.size(), ext.size(), ext)) out.push_back(str(base + "/" + n));
            }
            closedir(d);
        }
        return arr(out);
    });
    def(N, "localizedStringForKey:value:table:", +[](id b, SEL, id key, id value, id table) -> id {
        const std::string t = utf8(table).empty() ? "Localizable" : utf8(table);
        auto [it, fresh] = bx(b)->tables.try_emplace(t, nullptr);
        if (fresh) if (const std::string p = find(b, t, "strings", ""); !p.empty()) it->second = read_strings_file(p);
        id v = it->second && key ? dict_get(it->second, key) : nullptr;
        return v && is_string(v) ? v : value && !utf8(value).empty() ? value : key;
    });

    // Durations and strengths stand in for the Taptic Engine's transients.
    Class G = def_class("UIFeedbackGenerator", "NSObject");
    def(G, "prepare", +[](id, SEL) {});
    Class I = def_class("UIImpactFeedbackGenerator", "UIFeedbackGenerator"), S = def_class("UISelectionFeedbackGenerator", "UIFeedbackGenerator"), F = def_class("UINotificationFeedbackGenerator", "UIFeedbackGenerator");
    def(I, "initWithStyle:", +[](id self, SEL, long s) -> id { ext_get<Haptic>(self)->style = s; return self; });
    def(I, "impactOccurredWithIntensity:", +[](id self, SEL, double k) {
        static const int strength[] = {70, 140, 255, 50, 200};   // light, medium, heavy, soft, rigid
        const long s = ext_get<Haptic>(self)->style;
        host_vibrate(s == 2 ? 18 : s == 3 ? 20 : 12, static_cast<int>(strength[s >= 0 && s < 5 ? s : 1] * std::min(1.0, std::max(0.0, k))));
    });
    def(I, "impactOccurred", +[](id self, SEL) { send<void>(self, "impactOccurredWithIntensity:", 1.0); });
    def(S, "selectionChanged", +[](id, SEL) { host_vibrate(8, 60); });
    def(F, "notificationOccurred:", +[](id, SEL, long type) { host_vibrate(type == 2 ? 60 : type == 1 ? 40 : 25, type == 0 ? 160 : 220); });
}

}  // namespace app
