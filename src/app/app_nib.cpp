// Compiled NIBs and storyboards: NSKeyedArchiver property lists whose objects are instantiated with -initWithCoder:
// (through a decoder over each object's keys), then wired by the archived outlet and action connections.
#include "app_view.hpp"

#include <setjmp.h>
#include <sys/stat.h>

#include <map>
#include <set>

namespace app {

id nib_archive_plist(const std::string& data);           // app_nib_archive.cpp; +1

namespace {

struct Archive {
    id root = nullptr;              // the parsed plist (+1)
    id objects = nullptr;           // $objects
    id owner = nullptr;
    id storyboard = nullptr;        // what UIStoryboardPlaceholder stands for
    std::map<int64_t, bool> guides; // _UILayoutGuide: true for the top one. They become the host's safe area.
    std::map<int64_t, int64_t> host; // constraint -> the view that holds it
    std::map<int64_t, id> memo;     // UID -> instantiated object
    std::vector<id> created;        // objects instantiated through -initWithCoder:/-init (+1 each)
    std::vector<std::pair<int64_t, id>> connections;
    ~Archive() {
        for (id o : created) release(o);
        release(root);
    }
};

Class C_Decoder;
struct DecExt : Ext { Archive* ar = nullptr; id dict = nullptr; };

int64_t uid_of(id v) {
    if (!is_dict(v)) return -1;
    id u = dict_get(v, "CF$UID");
    return u ? num_ival(u) : -1;
}

id resolve(Archive* ar, id value);
id resolve(Archive* ar, id object, int64_t uid);          // the object at a known place in $objects

id decoder_for(Archive* ar, id dict) {
    id d = autorelease(alloc(C_Decoder));
    auto* e = ext_get<DecExt>(d);
    e->ar = ar;
    e->dict = dict;
    return d;
}

std::string class_name_of(Archive* ar, id dict, std::vector<std::string>* chain = nullptr) {
    id cls = dict_get(dict, "$class");
    int64_t u = uid_of(cls);
    if (u < 0) return "";
    const auto& objs = arr_items(ar->objects);
    if (static_cast<size_t>(u) >= objs.size()) return "";
    id info = objs[u];
    if (chain) for (id c : arr_items(dict_get(info, "$classes"))) chain->push_back(utf8(c));
    return utf8(dict_get(info, "$classname"));
}

// Objects of the storyboard scene that the nib with the controller's view refers to.
id external_object(id controller, const std::string& name) {
    if (id all = controller_state(controller)->props["#external"]) if (id o = dict_get(all, name.c_str())) return o;
    return name == utf8(controller_state(controller)->props["#self"]) ? controller : nullptr;
}

double number(id dict, const char* key, double fallback) { id v = dict_get(dict, key); return v ? num_dval(v) : fallback; }

// Newer keys (…V2) know margins; where they are present the old ones are an approximation for older systems.
id make_constraint(Archive* ar, int64_t uid, id dict) {
    int64_t refs[2] = {uid_of(dict_get(dict, "NSFirstItem")), uid_of(dict_get(dict, "NSSecondItem"))};
    id items[2] = {resolve(ar, dict_get(dict, "NSFirstItem")), resolve(ar, dict_get(dict, "NSSecondItem"))};
    const bool v2 = dict_get(dict, "NSFirstAttributeV2") || dict_get(dict, "NSSecondAttributeV2");
    long attributes[2] = {static_cast<long>(number(dict, v2 ? "NSFirstAttributeV2" : "NSFirstAttribute", 0)),
                          static_cast<long>(number(dict, v2 ? "NSSecondAttributeV2" : "NSSecondAttribute", 0))};
    for (int i = 0; i < 2; ++i) {
        auto guide = ar->guides.find(refs[i]);
        if (guide == ar->guides.end()) continue;
        auto host = ar->host.find(uid);
        id view = host == ar->host.end() ? nullptr : resolve(ar, arr_items(ar->objects)[static_cast<size_t>(host->second)], host->second);
        items[i] = view ? send(view, "safeAreaLayoutGuide") : nullptr;
        attributes[i] = guide->second ? 3 : 4;            // the edge of the safe area the guide ends at
    }
    if (!items[0]) return nullptr;
    id c = send_cls(class_named("NSLayoutConstraint"), "constraintWithItem:attribute:relatedBy:toItem:attribute:multiplier:constant:", items[0], attributes[0],
                    static_cast<long>(number(dict, "NSRelation", 0)), items[1], attributes[1], number(dict, "NSMultiplier", 1),
                    v2 ? number(dict, "NSConstantV2", 0) : number(dict, "NSConstant", 0));
    send<void>(c, "setPriority:", static_cast<float>(number(dict, "NSPriority", 1000)));
    if (id name = resolve(ar, dict_get(dict, "NSLayoutIdentifier"))) send<void>(c, "setIdentifier:", name);
    return c;
}

// Constraints refer to views all over the tree, so they come into force once every view exists.
void find_constraints(Archive* ar) {
    const auto& objs = arr_items(ar->objects);
    for (size_t i = 0; i < objs.size(); ++i) {
        if (!is_dict(objs[i])) continue;
        if (id held = dict_get(objs[i], "UIViewAutolayoutConstraints")) {
            const int64_t u = uid_of(held);
            if (u > 0 && static_cast<size_t>(u) < objs.size() && class_name_of(ar, objs[i]) != "_UILayoutGuide")
                for (id c : arr_items(dict_get(objs[static_cast<size_t>(u)], "NS.objects"))) ar->host[uid_of(c)] = static_cast<int64_t>(i);
        }
        if (class_name_of(ar, objs[i]) == "_UILayoutGuide") {
            const int64_t u = uid_of(dict_get(objs[i], "_UILayoutGuideIdentifier"));
            ar->guides[static_cast<int64_t>(i)] = u > 0 && static_cast<size_t>(u) < objs.size() && utf8(resolve(ar, dict_get(objs[i], "_UILayoutGuideIdentifier"))).find("Top") != std::string::npos;
        }
    }
    for (auto& [guide, top] : ar->guides) {               // what positions the guide itself: the safe area knows better
        const int64_t u = uid_of(dict_get(objs[static_cast<size_t>(guide)], "_UILayoutGuideConstraintsToRemove"));
        if (u > 0 && static_cast<size_t>(u) < objs.size()) for (id c : arr_items(dict_get(objs[static_cast<size_t>(u)], "NS.objects"))) ar->host.erase(uid_of(c));
    }
}
void activate_constraints(Archive* ar) {
    const auto& objs = arr_items(ar->objects);
    for (auto& [c, host] : ar->host) {
        if (c <= 0 || static_cast<size_t>(c) >= objs.size() || class_name_of(ar, objs[static_cast<size_t>(c)]) != "NSLayoutConstraint") continue;
        if (id o = resolve(ar, objs[static_cast<size_t>(c)], c)) send<void>(o, "setActive:", true);
    }
}

id instantiate(Archive* ar, int64_t uid, id dict) {
    std::vector<std::string> chain;
    std::string cn = class_name_of(ar, dict, &chain);
    auto items = [&](const char* key) {
        std::vector<id> v;
        for (id x : arr_items(dict_get(dict, key))) { id r = resolve(ar, x); if (r) v.push_back(r); }
        return v;
    };
    if (cn == "NSArray" || cn == "NSMutableArray") { id a = arr(items("NS.objects")); ar->memo[uid] = a; return a; }
    if (cn == "NSSet" || cn == "NSMutableSet") { id s = send_cls(class_named("NSMutableSet"), "setWithArray:", arr(items("NS.objects"))); ar->memo[uid] = s; return s; }
    if (cn == "NSDictionary" || cn == "NSMutableDictionary") {
        id d = autorelease(dict_new(true));
        const auto& ks = arr_items(dict_get(dict, "NS.keys"));
        const auto& vs = arr_items(dict_get(dict, "NS.objects"));
        ar->memo[uid] = d;
        for (size_t i = 0; i < ks.size() && i < vs.size(); ++i) dict_set(d, resolve(ar, ks[i]), resolve(ar, vs[i]));
        return d;
    }
    if (cn == "NSString" || cn == "NSMutableString") {
        id s = dict_get(dict, "NS.string");
        if (!s) { id b = dict_get(dict, "NS.bytes"); s = b ? str(std::string(reinterpret_cast<const char*>(data_bytes(b)), data_len(b))) : str(""); }
        ar->memo[uid] = s;
        return s;
    }
    if (cn == "UIColor" || cn == "NSColor") {
        double r = 0, g = 0, b = 0, a = 1;
        if (dict_get(dict, "UIRed") || dict_get(dict, "UIGreen")) {
            r = num_dval(dict_get(dict, "UIRed")); g = num_dval(dict_get(dict, "UIGreen")); b = num_dval(dict_get(dict, "UIBlue"));
            if (id al = dict_get(dict, "UIAlpha")) a = num_dval(al);
        } else if (id w = dict_get(dict, "UIWhite")) {
            r = g = b = num_dval(w);
            if (id al = dict_get(dict, "UIAlpha")) a = num_dval(al);
        } else if (id rgb = dict_get(dict, "NSRGB")) {
            std::string s(reinterpret_cast<const char*>(data_bytes(rgb)), data_len(rgb));
            sscanf(s.c_str(), "%lf %lf %lf %lf", &r, &g, &b, &a);
        } else if (id wh = dict_get(dict, "NSWhite")) {
            std::string s(reinterpret_cast<const char*>(data_bytes(wh)), data_len(wh));
            sscanf(s.c_str(), "%lf %lf", &r, &a);
            g = b = r;
        }
        id c = make_color(r, g, b, a);
        ar->memo[uid] = c;
        return c;
    }
    if (cn == "UIProxyObject") {
        std::string ident = utf8(resolve(ar, dict_get(dict, "UIProxiedObjectIdentifier")));
        id o = ident == "IBFilesOwner" ? ar->owner : ident == "UIStoryboardPlaceholder" ? ar->storyboard : nullptr;
        if (!o && ident.rfind("UpstreamPlaceholder", 0) == 0 && is_kind(ar->owner, "UIViewController")) o = external_object(ar->owner, ident);
        ar->memo[uid] = o;
        return o;
    }
    if (cn == "UIImageNibPlaceholder") {
        id img = send_cls(class_named("UIImage"), "imageNamed:", resolve(ar, dict_get(dict, "UIResourceName")));
        ar->memo[uid] = img;
        return img;
    }
    if (cn == "_UILayoutGuide" || cn == "_UILayoutSupportConstraint") { ar->memo[uid] = nullptr; return nullptr; }
    if (cn == "NSLayoutConstraint") {
        id c = make_constraint(ar, uid, dict);
        ar->memo[uid] = c;
        if (c) ar->created.push_back(retain(c));
        return c;
    }
    if (cn == "NSNumber") {
        id n = nullptr;
        if (id v = dict_get(dict, "NS.boolval")) n = num_b(num_ival(v) != 0);
        else if (id v = dict_get(dict, "NS.dblval")) n = num_d(num_dval(v));
        else if (id v = dict_get(dict, "NS.intval")) n = num_i(num_ival(v));
        ar->memo[uid] = n;
        return n;
    }
    if (cn == "UIFont") {
        id f = send_cls(class_named("UIFont"), "fontWithName:size:", resolve(ar, dict_get(dict, "UIFontName")), num_dval(dict_get(dict, "UIFontPointSize")));
        if (!f) f = send_cls(class_named("UIFont"), "systemFontOfSize:", number(dict, "UIFontPointSize", 17));
        ar->memo[uid] = f;
        return f;
    }
    if (cn == "UIRuntimeOutletConnection" || cn == "UIRuntimeEventConnection") {
        ar->memo[uid] = dict;
        return dict;
    }
    if (cn == "NSNull") { id n = send_cls(class_named("NSNull"), "null"); ar->memo[uid] = n; return n; }
    // a real object
    std::string real = cn;
    if (cn == "UIClassSwapper") {
        real = utf8(resolve(ar, dict_get(dict, "UIClassName")));
        if (!class_named(real.c_str())) {
            log("nib: class %s not found, using %s", real.c_str(), utf8(resolve(ar, dict_get(dict, "UIOriginalClassName"))).c_str());
            real = utf8(resolve(ar, dict_get(dict, "UIOriginalClassName")));
        }
    } else if (cn == "UICustomObject") {
        real = utf8(resolve(ar, dict_get(dict, "UIClassName")));
    }
    Class c = class_named(real.c_str());
    for (size_t i = 0; !c && i < chain.size(); ++i) c = class_named(chain[i].c_str());
    if (!c) { log("nib: no class for %s", real.c_str()); ar->memo[uid] = nullptr; return nullptr; }
    id o = send(cls_obj(c), "alloc");
    ar->memo[uid] = o;
    id inited;
    if (responds(o, sel("initWithCoder:")) && cn != "UICustomObject") inited = send(o, "initWithCoder:", decoder_for(ar, dict));
    else inited = send(o, "init");
    if (inited != o) ar->memo[uid] = inited;
    if (inited) ar->created.push_back(inited);
    if (trace_enabled("nib")) log("nib: %s -> %s %p", cn.c_str(), class_name(class_of(inited)), static_cast<void*>(inited));
    return inited;
}

id resolve(Archive* ar, id value) {
    int64_t u = uid_of(value);
    if (u < 0) return value;
    auto it = ar->memo.find(u);
    if (it != ar->memo.end()) return it->second;
    const auto& objs = arr_items(ar->objects);
    if (static_cast<size_t>(u) >= objs.size()) return nullptr;
    return resolve(ar, objs[static_cast<size_t>(u)], u);
}

id resolve(Archive* ar, id o, int64_t u) {
    auto it = ar->memo.find(u);
    if (it != ar->memo.end()) return it->second;
    if (is_string(o) && utf8(o) == "$null") { ar->memo[u] = nullptr; return nullptr; }
    if (is_dict(o) && dict_get(o, "$class")) return instantiate(ar, u, o);
    ar->memo[u] = o;
    return o;
}

std::string find_nib(const std::string& name, const std::string& extra_dir) {
    std::vector<std::string> dirs;
    if (!extra_dir.empty()) dirs.push_back(extra_dir);
    std::string b = bundle_dir();
    dirs.push_back(b);
    dirs.push_back(b + "/en.lproj");
    dirs.push_back(b + "/Base.lproj");
    dirs.push_back(b + "/English.lproj");
    for (auto& d : dirs) {
        for (std::string cand : {d + "/" + name + ".nib", d + "/" + name}) {
            struct stat st;
            if (stat(cand.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                for (const char* f : {"/runtime.nib", "/objects-8.0+.nib", "/objects.nib"})
                    if (stat((cand + f).c_str(), &st) == 0) return cand + f;
                continue;
            }
            return cand;
        }
    }
    return "";
}

std::string g_storyboard_dir;
id g_storyboard = nullptr;                                // the UIStoryboard of that directory

// returns the top-level objects (autoreleased array) or nil
static id load_nib_impl(const std::string& name, id owner, const std::string& extra_dir) {
    std::string path = find_nib(name, extra_dir);
    if (path.empty()) { log("nib %s not found", name.c_str()); return nullptr; }
    if (trace_enabled("nib")) log("nib %s: loading %s", name.c_str(), path.c_str());
    std::string data;
    if (!read_file(path, data)) return nullptr;
    if (trace_enabled("nib")) log("nib %s: %zu bytes", name.c_str(), data.size());
    auto* ar = new Archive();
    ar->root = is_nib_archive(data) ? nib_archive_plist(data) : plist_parse(reinterpret_cast<const uint8_t*>(data.data()), data.size(), false);
    ar->objects = dict_get(ar->root, "$objects");
    ar->owner = owner;
    ar->storyboard = g_storyboard;
    id top = dict_get(ar->root, "$top");
    if (!ar->objects || !top) { log("nib %s: not a keyed archive", path.c_str()); delete ar; return nullptr; }
    log("loading nib %s (owner %s)", path.c_str(), owner ? class_name(class_of(owner)) : "nil");
    find_constraints(ar);
    id all = resolve(ar, dict_get(top, "UINibObjectsKey"));
    id conns = resolve(ar, dict_get(top, "UINibConnectionsKey"));
    id tops = resolve(ar, dict_get(top, "UINibTopLevelObjectsKey"));
    for (id c : arr_items(conns)) {
        if (!is_dict(c)) continue;
        std::string cn = class_name_of(ar, c);
        id src = resolve(ar, dict_get(c, "UISource"));
        id dst = resolve(ar, dict_get(c, "UIDestination"));
        std::string label = utf8(resolve(ar, dict_get(c, "UILabel")));
        if (!src || label.empty()) continue;
        if (cn == "UIRuntimeOutletConnection") {
            std::string setter = "set" + std::string(1, static_cast<char>(toupper(label[0]))) + label.substr(1) + ":";
            if (trace_enabled("nib")) log("nib outlet %s.%s = %s", class_name(class_of(src)), label.c_str(), dst ? class_name(class_of(dst)) : "nil");
            if (responds(src, sel(setter.c_str()))) send<void>(src, setter.c_str(), dst);
            else send<void>(src, "setValue:forKey:", dst, str(label));
        } else if (cn == "UIRuntimeEventConnection") {
            NSUInteger mask = static_cast<NSUInteger>(num_ival(dict_get(c, "UIEventMask")));
            if (responds(src, sel("addTarget:action:forControlEvents:"))) send<void>(src, "addTarget:action:forControlEvents:", dst, sel(label.c_str()), mask);
            else if (responds(src, sel("setAction:"))) { send<void>(src, "setTarget:", dst); send<void>(src, "setAction:", sel(label.c_str())); }   // a bar button item
            else if (responds(src, sel("addTarget:action:"))) send<void>(src, "addTarget:action:", dst, sel(label.c_str()));                       // a gesture recognizer
        }
    }
    activate_constraints(ar);
    for (id o : arr_items(all))
        if (o && o != owner && responds(o, sel("awakeFromNib"))) send<void>(o, "awakeFromNib");
    id result = tops ? arr(arr_items(tops)) : arr({});
    retain(result);
    delete ar;   // instantiated objects stay alive through their owners/outlets
    return autorelease(result);
}

// Nib loading runs inside UIApplicationMain, where an escaping C++ exception reaches std::terminate and aborts the
// whole process. A malformed or unexpected archived value must only cost us that nib, not the launch. With
// LOADER_KEEP_ALIVE a fault (signal or terminate) inside the nib returns here too, so the storyboard is skipped
// instead of taking the app down.
id load_nib(const std::string& name, id owner, const std::string& extra_dir) {
    sigjmp_buf jb;
    const bool guarded = fault_guard_arm(&jb);
    if (guarded && sigsetjmp(jb, 1) != 0) {
        fault_guard_disarm();
        log("nib %s: faulted while instantiating; continuing without it", name.c_str());
        log_last_fault("nib");
        return nullptr;
    }
    id result = nullptr;
    try { result = load_nib_impl(name, owner, extra_dir); }
    catch (const std::exception& e) { log("nib %s: C++ exception %s", name.c_str(), e.what()); }
    catch (...) { log("nib %s: unknown C++ exception", name.c_str()); }
    if (guarded) fault_guard_disarm();
    return result;
}

}  // namespace

// Opens the named storyboard; nib files of its scenes and views are found in its directory from here on.
static id storyboard_info(const std::string& name) {
    std::string dir;
    for (std::string d : {bundle_dir() + "/" + name + ".storyboardc", bundle_dir() + "/en.lproj/" + name + ".storyboardc", bundle_dir() + "/Base.lproj/" + name + ".storyboardc"}) {
        struct stat st;
        if (stat(d.c_str(), &st) == 0) { dir = d; break; }
    }
    if (dir.empty()) { log("storyboard %s not found", name.c_str()); return nullptr; }
    if (g_storyboard_dir != dir) {
        g_storyboard_dir = dir;
        release(g_storyboard);
        g_storyboard = retain(send_cls(class_named("UIStoryboard"), "storyboardWithName:bundle:", str(name), nullptr));
    }
    std::string data;
    if (!read_file(dir + "/Info.plist", data)) return nullptr;
    return autorelease(plist_parse(reinterpret_cast<const uint8_t*>(data.data()), data.size(), false));
}

id storyboard_controller(const std::string& name, const std::string& identifier) {
    id info = storyboard_info(name);
    id nib = info ? dict_get(dict_get(info, "UIViewControllerIdentifiersToNibNames"), identifier.c_str()) : nullptr;
    if (!nib) { log("storyboard %s: no controller \"%s\"", name.c_str(), identifier.c_str()); return nullptr; }
    id tops = load_nib(utf8(nib), nullptr, g_storyboard_dir);
    for (id o : arr_items(tops))
        if (is_kind(o, "UIViewController")) { log("storyboard %s: %s", identifier.c_str(), class_name(class_of(o))); return o; }
    return nullptr;
}

id nib_instantiate_storyboard_initial(const std::string& name) {
    id info = storyboard_info(name), entry = info ? dict_get(info, "UIStoryboardDesignatedEntryPointIdentifier") : nullptr;
    if (!entry) { log("storyboard %s: no entry point", name.c_str()); return nullptr; }
    return storyboard_controller(name, utf8(entry));
}

// ---- segues ----
struct SegueExt : Ext { id name = nullptr, source = nullptr, destination = nullptr; ~SegueExt() override { release(name); release(source); release(destination); } };
struct TemplateExt : Ext {
    id name = nullptr, cls = nullptr, destination = nullptr, controller = nullptr;   // controller: weak, it owns the template
    bool modal = false;
    ~TemplateExt() override { release(name); release(cls); release(destination); }
};

static void run_segue(id tmpl, id sender) {
    TemplateExt* t = ext_get<TemplateExt>(tmpl);
    id from = t->controller;
    if (!from || (t->name && !send<bool>(from, "shouldPerformSegueWithIdentifier:sender:", t->name, sender))) return;
    id board = controller_state(from)->storyboard;
    if (!board) board = g_storyboard;
    id to = t->destination && board ? send(board, "instantiateViewControllerWithIdentifier:", t->destination) : nullptr;
    if (!to) { log("segue %s: no destination", utf8(t->name).c_str()); return; }
    Class c = t->cls ? class_named(utf8(t->cls).c_str()) : Class{};
    if (!c) c = class_named(t->modal ? "UIStoryboardModalSegue" : "UIStoryboardShowSegue");
    id segue = autorelease(send(send_cls(c, "alloc"), "initWithIdentifier:source:destination:", t->name, from, to));
    send<void>(from, "prepareForSegue:sender:", segue, sender);
    send<void>(segue, "perform");
}

bool perform_segue(id controller, id identifier, id sender) {
    id all = controller_state(controller)->props["#segues"];
    if (all) for (id t : arr_items(all)) if (utf8(ext_get<TemplateExt>(t)->name) == utf8(identifier)) { run_segue(t, sender); return true; }
    return false;
}

// What a scene's nib stores for its controller besides the nib with its view.
void controller_decode(id vc, id coder) {
    VCExt* e = controller_state(vc);
    if (id t = send(coder, "decodeObjectForKey:", str("UITitle"))) { release(e->title); e->title = retain(t); }
    if (id i = send(coder, "decodeObjectForKey:", str("UITabBarItem"))) send<void>(vc, "setTabBarItem:", i);
    if (id i = send(coder, "decodeObjectForKey:", str("UINavigationItem"))) { id& slot = e->props["navItem"]; retain(i); release(slot); slot = i; }
    if (id segues = send(coder, "decodeObjectForKey:", str("UIStoryboardSegueTemplates"))) {
        for (id t : arr_items(segues)) if (TemplateExt* x = ext_as<TemplateExt>(t)) x->controller = vc;
        id& slot = e->props["#segues"]; retain(segues); release(slot); slot = segues;
    }
    if (id table = send(coder, "decodeObjectForKey:", str("UIExternalObjectsTableForViewLoading")); is_dict(table)) {
        id kept = dict_new();
        for (id key : arr_items(send(table, "allKeys"))) {
            id o = dict_get(table, key);
            if (o == vc) { id& self_name = e->props["#self"]; release(self_name); self_name = retain(key); }   // no reference to itself
            else if (o) dict_set(kept, key, o);
        }
        id& slot = e->props["#external"]; release(slot); slot = kept;
    }
}

bool nib_load_view(id vc) {
    id name = send(vc, "nibName");
    if (!name) return false;
    load_nib(utf8(name), vc, g_storyboard_dir);
    return send(vc, "viewIfLoaded") != nullptr;
}

id nib_load_main(const std::string& name, id owner) { return load_nib(name, owner, ""); }

static void init_segues() {
    Class T = def_class("UIStoryboardSegueTemplate", "NSObject");
    def(T, "initWithCoder:", +[](id self, SEL, id coder) -> id {
        auto* t = ext_get<TemplateExt>(self);
        t->name = retain(send(coder, "decodeObjectForKey:", str("UIIdentifier")));
        t->cls = retain(send(coder, "decodeObjectForKey:", str("UISegueClassName")));
        t->destination = retain(send(coder, "decodeObjectForKey:", str("UIDestinationViewControllerIdentifier")));
        t->modal = is_kind(self, "UIStoryboardModalSegueTemplate") || is_kind(self, "UIStoryboardPresentationSegueTemplate");
        return self;
    });
    def(T, "setViewController:", +[](id self, SEL, id vc) { ext_get<TemplateExt>(self)->controller = vc; });
    def(T, "identifier", +[](id self, SEL) -> id { return ext_get<TemplateExt>(self)->name; });
    def(T, "perform:", +[](id self, SEL, id sender) { run_segue(self, sender); });
    for (const char* n : {"UIStoryboardShowSegueTemplate", "UIStoryboardPushSegueTemplate", "UIStoryboardModalSegueTemplate", "UIStoryboardPresentationSegueTemplate", "UIStoryboardReplaceSegueTemplate"})
        def_class(n, "UIStoryboardSegueTemplate");
    Class S = def_class("UIStoryboardSegue", "NSObject");
    def(S, "initWithIdentifier:source:destination:", +[](id self, SEL, id n, id from, id to) -> id { auto* e = ext_get<SegueExt>(self); e->name = retain(n); e->source = retain(from); e->destination = retain(to); return self; });
    def(S, "identifier", +[](id self, SEL) -> id { return ext_get<SegueExt>(self)->name; });
    for (const char* n : {"sourceViewController", "source"}) def(S, n, +[](id self, SEL) -> id { return ext_get<SegueExt>(self)->source; });
    for (const char* n : {"destinationViewController", "destination"}) def(S, n, +[](id self, SEL) -> id { return ext_get<SegueExt>(self)->destination; });
    def(S, "perform", +[](id self, SEL) { auto* e = ext_get<SegueExt>(self); send<void>(e->source, "showViewController:sender:", e->destination, e->source); });
    def_class("UIStoryboardShowSegue", "UIStoryboardSegue");
    def_class("UIStoryboardPushSegue", "UIStoryboardSegue");
    Class M = def_class("UIStoryboardModalSegue", "UIStoryboardSegue");
    def(M, "perform", +[](id self, SEL) { auto* e = ext_get<SegueExt>(self); send<void>(e->source, "presentViewController:animated:completion:", e->destination, true, nullptr); });
}

void init_nib() {
    init_segues();
    C_Decoder = def_class("UINibDecoder", "NSObject");
    Class D = C_Decoder;
    def(D, "decodeObjectForKey:", +[](id self, SEL, id k) -> id { auto* e = ext_get<DecExt>(self); return resolve(e->ar, dict_get(e->dict, k)); });
    def(D, "decodeObjectOfClass:forKey:", +[](id self, SEL, Class, id k) -> id { auto* e = ext_get<DecExt>(self); return resolve(e->ar, dict_get(e->dict, k)); });
    def(D, "containsValueForKey:", +[](id self, SEL, id k) -> bool { return dict_get(ext_get<DecExt>(self)->dict, k) != nullptr; });
    def(D, "decodeBoolForKey:", +[](id self, SEL, id k) -> bool { return num_ival(dict_get(ext_get<DecExt>(self)->dict, k)) != 0; });
    def(D, "decodeIntForKey:", +[](id self, SEL, id k) -> int { return static_cast<int>(num_ival(dict_get(ext_get<DecExt>(self)->dict, k))); });
    def(D, "decodeInt32ForKey:", +[](id self, SEL, id k) -> int { return static_cast<int>(num_ival(dict_get(ext_get<DecExt>(self)->dict, k))); });
    def(D, "decodeInt64ForKey:", +[](id self, SEL, id k) -> long long { return num_ival(dict_get(ext_get<DecExt>(self)->dict, k)); });
    def(D, "decodeIntegerForKey:", +[](id self, SEL, id k) -> long { return num_ival(dict_get(ext_get<DecExt>(self)->dict, k)); });
    def(D, "decodeFloatForKey:", +[](id self, SEL, id k) -> float { return static_cast<float>(num_dval(dict_get(ext_get<DecExt>(self)->dict, k))); });
    def(D, "decodeDoubleForKey:", +[](id self, SEL, id k) -> double { return num_dval(dict_get(ext_get<DecExt>(self)->dict, k)); });
    def(D, "decodeCGRectForKey:", +[](id self, SEL, id k) -> CGRect {
        CGRect r{{0, 0}, {0, 0}};
        id v = resolve(ext_get<DecExt>(self)->ar, dict_get(ext_get<DecExt>(self)->dict, k));
        if (is_string(v)) sscanf(utf8(v).c_str(), "{{%lf, %lf}, {%lf, %lf}}", &r.origin.x, &r.origin.y, &r.size.width, &r.size.height);
        return r;
    });
    def(D, "decodeCGPointForKey:", +[](id self, SEL, id k) -> CGPoint {
        CGPoint p{0, 0};
        id v = resolve(ext_get<DecExt>(self)->ar, dict_get(ext_get<DecExt>(self)->dict, k));
        if (is_string(v)) sscanf(utf8(v).c_str(), "{%lf, %lf}", &p.x, &p.y);
        return p;
    });
    def(D, "decodeCGSizeForKey:", +[](id self, SEL, id k) -> CGSize {
        CGSize s{0, 0};
        id v = resolve(ext_get<DecExt>(self)->ar, dict_get(ext_get<DecExt>(self)->dict, k));
        if (is_string(v)) sscanf(utf8(v).c_str(), "{%lf, %lf}", &s.width, &s.height);
        return s;
    });
    def(D, "decodeBytesForKey:returnedLength:", +[](id self, SEL, id k, NSUInteger* n) -> const void* {
        id d = dict_get(ext_get<DecExt>(self)->dict, k);
        if (n) *n = data_len(d);
        return data_bytes(d);
    });
    def(D, "allowsKeyedCoding", +[](id, SEL) -> bool { return true; });
    def(D, "requiresSecureCoding", +[](id, SEL) -> bool { return false; });
}

}  // namespace app
