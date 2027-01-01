// Reads .scn files: keyed archives of SceneKit's own object graph (nodes, geometry buffers, materials, lights, cameras,
// particle systems and baked keyframe animations).
#include <sys/stat.h>

#include <algorithm>

#include "app_scene.hpp"

namespace app {
id make_color(double r, double g, double b, double a);
}

namespace app::scn {
namespace {

// A keyed archive: `$objects` plus references into it. Values borrowed from the parsed property list.
struct Archive {
    id plist = nullptr;
    const std::vector<id>* objects = nullptr;
    std::map<int64_t, id> made;      // retained SceneKit objects by archive index
    Archive(const uint8_t* p, size_t n) {
        plist = plist_parse(p, n, false);
        id o = plist && is_dict(plist) ? dict_get(plist, "$objects") : nullptr;
        if (o && is_array(o)) objects = &arr_items(o);
    }
    ~Archive() { for (auto& m : made) release(m.second); release(plist); }
    static int64_t uid(id v) { id u = v && is_dict(v) ? dict_get(v, "CF$UID") : nullptr; return u ? num_ival(u) : -1; }
    id at(id v) const {
        const int64_t u = uid(v);
        if (u < 0) return v;
        id o = objects && u > 0 && static_cast<size_t>(u) < objects->size() ? (*objects)[static_cast<size_t>(u)] : nullptr;
        return o;
    }
    id raw(id o, const char* key) const { return o && is_dict(o) ? dict_get(o, key) : nullptr; }
    id get(id o, const char* key) const { return at(raw(o, key)); }
    id root() const { return get(dict_get(plist, "$top"), "root"); }
    std::string kind(id o) const { return utf8(get(get(o, "$class"), "$classname")); }
    double num(id o, const char* key, double otherwise = 0) const { id v = get(o, key); return v && is_number(v) ? num_dval(v) : otherwise; }
    std::string string(id o, const char* key) const { id v = get(o, key); return v && is_string(v) ? utf8(v) : ""; }
    std::vector<id> list(id o, const char* key = nullptr) const {   // references, not yet resolved
        id a = key ? get(o, key) : o;
        id items = raw(a, "NS.objects");
        return items ? arr_items(items) : std::vector<id>();
    }
    id data(id v) const { v = at(v); return v && is_data(v) ? v : raw(v, "NS.data") ? at(raw(v, "NS.data")) : nullptr; }
    template <class T> bool floats(id o, const char* key, T& out) const {
        id d = data(raw(o, key));
        if (!d || data_len(d) < sizeof(T)) return false;
        std::memcpy(&out, data_bytes(d), sizeof(T));
        return true;
    }
    // Dictionary-encoded parts (animations) by key name.
    id entry(id dict, const char* key) const {
        dict = at(dict);
        id k = raw(dict, "NS.keys"), v = raw(dict, "NS.objects");
        if (!k || !v) return nullptr;
        for (size_t i = 0; i < arr_items(k).size(); ++i) { id name = at(arr_items(k)[i]); if (is_string(name) && utf8(name) == key) return at(arr_items(v)[i]); }
        return nullptr;
    }
};

bool color_text(const Archive& a, id o, const char* key, std::vector<double>& out) {
    id d = a.data(a.raw(o, key));
    if (!d) return false;
    const std::string s(reinterpret_cast<const char*>(data_bytes(d)), data_len(d));
    for (const char* p = s.c_str(); *p;) { char* e; const double v = std::strtod(p, &e); if (e == p) { ++p; continue; } out.push_back(v); p = e; }
    return !out.empty();
}
id color(const Archive& a, id o) {                        // an NSColor, or data holding an archived one
    if (!o) return nullptr;
    if (id d = a.data(o); d && data_len(d) > 8 && !std::memcmp(data_bytes(d), "bplist", 6)) {
        Archive inner(data_bytes(d), data_len(d));
        return inner.objects ? color(inner, inner.root()) : nullptr;
    }
    std::vector<double> v;
    if (color_text(a, o, "NSComponents", v) && v.size() >= 4) return make_color(v[0], v[1], v[2], v[3]);
    const double alpha = v.size() == 2 ? v[1] : 1;
    v.clear();
    if (color_text(a, o, "NSRGB", v) && v.size() >= 3) return make_color(v[0], v[1], v[2], v.size() > 3 ? v[3] : 1);
    v.clear();
    if (color_text(a, o, "NSWhite", v)) return make_color(v[0], v[0], v[0], v.size() > 1 ? v[1] : alpha);
    return nullptr;
}

struct Loader {
    Archive a;
    std::string directory;
    Loader(const std::string& bytes, std::string dir) : a(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()), directory(std::move(dir)) {}

    // Archived objects are shared by reference; each becomes one object here too. Borrowed.
    template <class F> id once(id ref, F build) {
        const int64_t u = Archive::uid(ref);
        if (u >= 0) if (auto it = a.made.find(u); it != a.made.end()) return it->second;
        id from = a.at(ref);
        if (!from) return nullptr;
        id o = build(from);
        if (u >= 0) a.made[u] = o; else autorelease(o);
        return o;
    }

    void fill(PropertyExt* p, id from) {
        id c = nullptr;
        if (id f = a.get(from, "float")) c = num_d(num_dval(f));
        else if (id v = a.get(from, "color")) c = color(a, v);
        if (id image = a.get(from, "image")) {
            const std::string name = utf8(a.entry(image, "path"));
            const std::string path = find_image(name);
            id img = path.empty() ? nullptr : send_cls(class_named("UIImage"), "imageWithContentsOfFile:", str(path));
            if (!img) img = send_cls(class_named("UIImage"), "imageNamed:", str(name.substr(name.rfind('/') + 1)));
            if (img) { p->image = retain(img); c = str(name); }
            else log("scene: texture '%s' is not available", name.c_str());
        }
        if (c) { retain(c); release(p->contents); p->contents = c; }
        p->intensity = a.num(from, "intensity", 1);
        a.floats(from, "contentsTransform", p->transform);
        const int s = int(a.num(from, "wrapS", 1)), t = int(a.num(from, "wrapT", 1));
        p->repeat_s = s >= 2; p->mirror_s = s == 4; p->repeat_t = t >= 2; p->mirror_t = t == 4;
    }
    std::string find_image(const std::string& name);

    id material_of(id ref) {
        return once(ref, [&](id from) {
            id o = alloc(class_named("SCNMaterial"));
            MaterialExt* m = material(o);
            m->name = a.string(from, "name");
            m->model = a.string(from, "lightingModelName");
            m->blend = int(a.num(from, "blendMode")); m->cull = int(a.num(from, "cullMode"));
            m->transparency_mode = int(a.num(from, "transparencyMode")); m->color_mask = int(a.num(from, "colorBufferWriteMask", 15));
            m->double_sided = a.num(from, "doubleSided"); m->writes_depth = a.num(from, "writesToDepthBuffer", 1); m->reads_depth = a.num(from, "readsFromDepthBuffer", 1);
            m->transparency = a.num(from, "transparency", 1); m->shininess = a.num(from, "shininess", 1); m->fresnel = a.num(from, "fresnelExponent");
            for (int i = 0; i < kSlots; ++i) if (id p = a.get(from, kSlotNames[i])) fill(property(slot(o, i)), p);
            if (id helper = a.get(from, "shadableHelper")) m->fragment = utf8(a.entry(a.get(helper, "shaderModifiers"), "SCNShaderModifierEntryPointFragment"));
            return o;
        });
    }

    std::shared_ptr<Mesh> mesh_of(id from) {
        auto m = std::make_shared<Mesh>();
        struct Source { const uint8_t* p = nullptr; size_t n = 0, stride = 0, count = 0; int components = 0, channel = 0; } source[3];
        static const char* const keys[3] = {"kGeometrySourceSemanticVertex", "kGeometrySourceSemanticNormal", "kGeometrySourceSemanticTexcoord"};
        std::vector<int> channels;
        for (id c : a.list(from, "sourceChannels")) channels.push_back(int(num_ival(a.at(c))));
        size_t order = 0;
        for (int i = 0; i < 3; ++i) {
            const auto all = a.list(from, keys[i]);
            if (!all.empty()) {
                id s = a.at(all[0]), d = a.data(a.raw(s, "data"));
                if (d && a.num(s, "floatComponents") && a.num(s, "bytesPerComponent") == 4) {
                    const size_t off = size_t(a.num(s, "dataOffset"));
                    source[i] = {data_bytes(d) + off, data_len(d) - std::min(off, data_len(d)), size_t(a.num(s, "dataStride")), size_t(a.num(s, "vectorCount")), int(a.num(s, "componentsPerVector")),
                                 order < channels.size() ? channels[order] : 0};
                }
            }
            order += all.size();
        }
        if (!source[0].p) return m;
        auto read = [](const Source& s, size_t i, float* out, int n) {
            if (s.p && i < s.count && i * s.stride + size_t(s.components) * 4 <= s.n) std::memcpy(out, s.p + i * s.stride, size_t(std::min(n, s.components)) * 4);
        };
        std::map<std::array<uint32_t, 3>, uint32_t> seen;
        for (id ref : a.list(from, "elements")) {
            id e = a.at(ref), d = a.data(a.raw(e, "elementData"));
            std::vector<uint32_t> out;
            const size_t width = size_t(a.num(e, "bytesPerIndex")), primitives = size_t(a.num(e, "primitiveCount")), ways = std::max<size_t>(1, size_t(a.num(e, "indicesChannelCount", 1)));
            const int type = int(a.num(e, "primitiveType"));
            if (!d || !width) { m->elements.push_back(out); continue; }
            const size_t total = data_len(d) / width;
            auto index = [&](size_t i) { uint32_t v = 0; if (i < total) std::memcpy(&v, data_bytes(d) + i * width, width); return v; };
            const size_t first = type == 4 ? primitives : 0;   // polygons: every vertex count, then the corners
            auto vertex = [&](size_t corner) {
                std::array<uint32_t, 3> k;
                for (int i = 0; i < 3; ++i) k[size_t(i)] = index(first + corner * ways + size_t(std::min<int>(source[i].channel, int(ways) - 1)));
                auto [it, fresh] = seen.try_emplace(k, uint32_t(m->vertices.size() / 8));
                if (fresh) {
                    float v[8] = {0, 0, 0, 0, 0, 1, 0, 0};
                    read(source[0], k[0], v, 3); read(source[1], k[1], v + 3, 3); read(source[2], k[2], v + 6, 2);
                    m->vertices.insert(m->vertices.end(), v, v + 8);
                }
                return it->second;
            };
            if (type == 4) {
                size_t corner = 0;
                for (size_t p = 0; p < primitives; ++p) {
                    const uint32_t n = index(p);
                    for (uint32_t i = 2; i < n; ++i) for (size_t c : {corner, corner + i - 1, corner + i}) out.push_back(vertex(c));
                    corner += n;
                }
            } else if (type == 1) {
                for (size_t i = 0; i < primitives; ++i) for (size_t c : {i, i + 1 + (i & 1), i + 2 - (i & 1)}) out.push_back(vertex(c));
            } else if (type == 0) {
                for (size_t i = 0; i < primitives * 3; ++i) out.push_back(vertex(i));
            }
            m->elements.push_back(std::move(out));
        }
        m->bound();
        return m;
    }

    id geometry_of(id ref) {
        return once(ref, [&](id from) {
            std::string kind = a.kind(from);
            Class c = class_named(kind.c_str());
            id o = alloc(c ? c : class_named("SCNGeometry"));
            GeometryExt* g = geometry(o);
            g->name = a.string(from, "name");
            for (id m : a.list(from, "materials")) if (id x = material_of(m)) g->materials.push_back(retain(x));
            static const std::map<std::string, std::string> prefix = {{"SCNPlane", ""}, {"SCNBox", "box"}, {"SCNSphere", "sphere"}, {"SCNCylinder", "cylinder"}};
            if (auto p = prefix.find(kind); p != prefix.end()) {
                for (const char* d : {"width", "height", "length", "radius"}) if (id v = a.get(from, (p->second + d).c_str())) g->shape[d] = num_dval(v);
                send(o, "init");
            } else if (kind != "SCNText") g->mesh = mesh_of(from);
            return o;
        });
    }

    id light_of(id ref) {
        return once(ref, [&](id from) {
            id o = alloc(class_named("SCNLight"));
            LightExt* l = ext_get<LightExt>(o);
            l->name = a.string(from, "name"); l->type = a.string(from, "type");
            l->intensity = a.num(from, "intensity", 1000); l->temperature = a.num(from, "temperature", 6500);
            l->casts_shadow = a.num(from, "castsShadow"); l->shadow_radius = a.num(from, "shadowRadius", 3); l->max_shadow = a.num(from, "maximumShadowDistance", 100);
            l->start = a.num(from, "attenuationStartDistance"); l->end = a.num(from, "attenuationEndDistance"); l->falloff = a.num(from, "attenuationFalloffExponent", 2);
            l->inner = a.num(from, "spotInnerAngle"); l->outer = a.num(from, "spotOuterAngle", 45); l->bias = a.num(from, "shadowBias", 1);
            float shadow[4];
            if (a.floats(from, "scnShadowColor", shadow)) l->shadow_alpha = shadow[3];
            if (id c = a.get(from, "color")) if (id v = color(a, c)) send<void>(o, "setColor:", v);
            return o;
        });
    }
    id camera_of(id ref) {
        return once(ref, [&](id from) {
            id o = alloc(class_named("SCNCamera"));
            CameraExt* c = ext_get<CameraExt>(o);
            c->name = a.string(from, "name");
            c->fov = a.num(from, "fov", 60); c->near_z = a.num(from, "zNear", 1); c->far_z = a.num(from, "zFar", 100); c->ortho_scale = a.num(from, "orthographicScale", 1);
            c->horizontal = a.num(from, "projectionDirection"); c->ortho = a.num(from, "usesOrthographicProjection"); c->hdr = a.num(from, "wantsHDR");
            c->exposure = a.num(from, "exposureOffset"); c->bloom = a.num(from, "bloomIntensity"); c->bloom_threshold = a.num(from, "bloomThreshold", 1);
            c->bloom_radius = a.num(from, "bloomBlurRadius", 4); c->saturation = a.num(from, "saturation", 1); c->contrast = a.num(from, "contrast");
            c->white_point = a.num(from, "whitePoint", 1); c->gray = a.num(from, "averageGray", 0.18);
            return o;
        });
    }
    id particles_of(id ref) {
        return once(ref, [&](id from) {
            id o = alloc(class_named("SCNParticleSystem"));
            ParticleExt* p = ext_get<ParticleExt>(o);
            for (auto& [k, v] : dict_entries(from)) { id r = a.at(v); if (r && is_number(r)) p->number[utf8(k)] = num_dval(r); }
            if (id c = color(a, a.get(from, "particleColor"))) p->object["color"] = retain(c);
            if (id s = a.raw(from, "emitterShape")) if (id g = geometry_of(s)) p->object["shape"] = retain(g);
            V3 v;
            if (a.floats(from, "emittingDirection", v)) { p->number["dirX"] = v.x; p->number["dirY"] = v.y; p->number["dirZ"] = v.z; }
            if (a.floats(from, "acceleration", v)) { p->number["accX"] = v.x; p->number["accY"] = v.y; p->number["accZ"] = v.z; }
            return o;
        });
    }

    std::shared_ptr<anim::Anim> animation_of(id from) {    // a dictionary: timing, and a keyframe controller or channels
        auto r = std::make_shared<anim::Anim>();
        auto num = [&](const char* k, double d) { id v = a.entry(from, k); return v && is_number(v) ? num_dval(v) : d; };
        r->duration = num("duration", 0); r->speed = num("speed", 1); r->repeat = num("repeatCount", 0); r->begin = num("beginTime", 0); r->offset = num("timeOffset", 0);
        r->autoreverses = num("autoreverses", 0); r->removed = num("removeOnCompletion", 1); r->additive = num("additive", 0);
        r->blend_in = num("fadeInDuration", 0); r->blend_out = num("fadeOutDuration", 0);
        const int fill = int(num("fillModeMask", 0));
        r->fill_forwards = fill & 1; r->fill_backwards = fill & 2;
        for (id c : a.list(a.entry(from, "channels"))) {
            id channel = a.at(c);
            auto k = animation_of(a.entry(channel, "animation"));
            const auto path = a.list(a.entry(channel, "targetPath"));
            for (size_t i = 0; i < path.size(); ++i) {
                const std::string part = utf8(a.at(path[i]));
                if (i == 0 && !part.empty() && part[0] == '/') k->target = part.substr(part.rfind('/') + 1);
                else k->key_path += (k->key_path.empty() ? "" : ".") + part;
            }
            r->children.push_back(k);
        }
        if (id keys = a.entry(from, "keyframeController")) {
            auto accessor = [&](const char* name, size_t& stride, size_t& count) {
                id s = a.entry(a.entry(keys, name), "accessor");
                auto n = [&](const char* k) { id v = a.entry(s, k); return v ? size_t(num_dval(v)) : 0; };
                stride = n("stride"); count = n("valuesCount");
            };
            size_t ts, tn, vs, vn;
            accessor("keytimes", ts, tn); accessor("values", vs, vn);
            id t = a.data(a.entry(keys, "keytimes-data")), v = a.data(a.entry(keys, "values-data"));
            if (t && v && ts == 8 && vs >= 4 && data_len(t) >= tn * ts && data_len(v) >= vn * vs) {   // both are big-endian
                for (size_t i = 0; i < tn; ++i) { uint64_t b; std::memcpy(&b, data_bytes(t) + i * 8, 8); b = __builtin_bswap64(b); double d; std::memcpy(&d, &b, 8); r->times.push_back(d); }
                for (size_t i = 0; i < vn; ++i) {
                    anim::Value x;
                    x.n = int(std::min<size_t>(16, vs / 4));
                    for (int k = 0; k < x.n; ++k) { uint32_t b; std::memcpy(&b, data_bytes(v) + i * vs + size_t(k) * 4, 4); b = __builtin_bswap32(b); float f; std::memcpy(&f, &b, 4); x.v[k] = f; }
                    r->values.push_back(x);
                }
            }
        }
        return r;
    }

    id node_of(id ref) {
        return once(ref, [&](id from) {
            id o = alloc(class_named("SCNNode"));
            NodeExt* n = node(o);
            n->name = a.string(from, "name");
            V4 q;
            if (a.floats(from, "orientation", q) && (q.x || q.y || q.z || q.w)) n->model.set_rot(q);
            else if (a.floats(from, "rotation", q)) { const V3 x = normalize({q.x, q.y, q.z}) * std::sin(q.w / 2); n->model.set_rot({x.x, x.y, x.z, std::cos(q.w / 2)}); }
            if (V3 e; a.floats(from, "eulerAngles", e)) n->model.set_euler(e);
            a.floats(from, "position", n->model.pos);
            a.floats(from, "scale", n->model.scale);
            a.floats(from, "pivot", n->pivot);
            n->model.opacity = float(a.num(from, "opacity", 1));
            n->hidden = a.num(from, "hidden"); n->casts_shadow = a.num(from, "castsShadow", 1); n->order = long(a.num(from, "renderingOrder")); n->category = long(a.num(from, "categoryBitMask", 1));
            if (id g = a.raw(from, "geometry")) n->geometry = retain(geometry_of(g));
            if (id l = a.raw(from, "light")) n->light = retain(light_of(l));
            if (id c = a.raw(from, "camera")) n->camera = retain(camera_of(c));
            for (id p : a.list(from, "particleSystem")) if (id s = particles_of(p)) n->particles.push_back(retain(s));
            if (id all = a.get(from, "animations")) {
                const auto keys = a.raw(all, "NS.keys") ? arr_items(a.raw(all, "NS.keys")) : std::vector<id>();
                for (id k : keys) {
                    const std::string key = utf8(a.at(k));
                    id an = alloc(class_named("SCNAnimation"));
                    ext_get<anim::AnimExt>(an)->a = animation_of(a.entry(a.entry(all, key.c_str()), "animation"));
                    send<void>(o, "addAnimation:forKey:", an, str(key));
                    release(an);
                }
            }
            for (id c : a.list(from, "childNodes")) if (id k = node_of(c)) send<void>(o, "addChildNode:", k);
            n->shown = n->model;
            return o;
        });
    }

    id scene_of() {
        id from = a.root();
        if (!from) return nullptr;
        id o = alloc(class_named("SCNScene"));
        SceneExt* s = scene(o);
        s->root = retain(node_of(a.raw(from, "rootNode")));
        for (auto [key, field] : {std::pair<const char*, id*>{"background", &s->background}, {"environment", &s->environment}})
            if (id p = a.get(from, key)) { *field = alloc(class_named("SCNMaterialProperty")); fill(property(*field), p); }
        s->fog_start = a.num(from, "fogStartDistance"); s->fog_end = a.num(from, "fogEndDistance"); s->fog_exponent = a.num(from, "fogDensityExponent", 1);
        if (id c = color(a, a.get(from, "fogColor"))) {
            double rgba[4] = {1, 1, 1, 1};
            const anim::Value v = anim::value_of(c);
            for (int i = 0; i < 4 && i < v.n; ++i) rgba[i] = v.v[i];
            const V3 l = to_linear(rgba);
            s->fog[0] = l.x; s->fog[1] = l.y; s->fog[2] = l.z;
        }
        return autorelease(o);
    }
};

bool is_file(const std::string& p) { struct stat st; return !p.empty() && !stat(p.c_str(), &st) && S_ISREG(st.st_mode); }
std::string Loader::find_image(const std::string& name) {
    const std::string leaf = name.substr(name.rfind('/') + 1);
    for (const std::string& p : {directory + "/" + leaf, bundle_dir() + "/" + name, bundle_dir() + "/" + leaf}) if (is_file(p)) return p;
    return "";
}

}  // namespace

std::string find_asset(const std::string& name, const std::string& directory) {
    const std::string base = bundle_dir() + "/" + (directory.empty() ? "" : directory + "/") + name;
    for (const std::string& p : {name, base, base + ".scn"}) if (p[0] == '/' && is_file(p)) return p;
    return "";
}

id load_scene(const std::string& path) {
    std::string bytes;
    if (path.empty() || !read_file(path, bytes)) return nullptr;
    const double t = now_s();
    std::lock_guard<std::recursive_mutex> l(g_mu);
    Loader loader(bytes, path.substr(0, path.rfind('/')));
    if (!loader.a.objects) { log("scene: %s is not a keyed archive", path.c_str()); return nullptr; }
    id s = loader.scene_of();
    log("scene: loaded %s (%zu objects, %.0f ms)", path.substr(bundle_dir().size()).c_str(), loader.a.objects->size(), (now_s() - t) * 1000);
    return s;
}

}  // namespace app::scn
