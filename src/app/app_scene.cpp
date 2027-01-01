// SceneKit's object model: nodes, geometry, materials, lights, cameras, actions, animations, SCNView's queries, and
// hit testing. Reading .scn archives is app_scene_archive.cpp; drawing is app_scene_gl.cpp.
#include "app_scene.hpp"

#include <algorithm>
#include <limits>

#include "app_swift_abi.hpp"

typedef float float3 __attribute__((ext_vector_type(3)));
typedef float float4 __attribute__((ext_vector_type(4)));
struct simd_float4x4 { float4 c[4]; };

namespace app {
IMP method_imp(const char* cls_name, const char* sel_name, bool class_method);
bool color_components(id c, double rgba[4]);
id make_color(double r, double g, double b, double a);
id block_copy(id b);
void block_release(id b);
void* block_invoke_ptr(id b);
}

namespace app::scn {

std::recursive_mutex g_mu;
const char* const kSlotNames[kSlots] = {"diffuse", "ambient", "specular", "emission", "transparent", "reflective", "multiply", "normal", "ambientOcclusion",
                                        "selfIllumination", "metalness", "roughness", "displacement", "clearCoat", "clearCoatRoughness"};
static uint64_t g_version = 1;                            // bumped by every change that can show
using Lock = std::lock_guard<std::recursive_mutex>;
static void touch() { ++g_version; }

// ---- math ----
M4 mul(const M4& a, const M4& b) {
    M4 r;
    for (int c = 0; c < 4; ++c)
        for (int i = 0; i < 4; ++i) r.m[c * 4 + i] = a.m[i] * b.m[c * 4] + a.m[4 + i] * b.m[c * 4 + 1] + a.m[8 + i] * b.m[c * 4 + 2] + a.m[12 + i] * b.m[c * 4 + 3];
    return r;
}
M4 inverse(const M4& a) {
    double t[4][8];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { t[i][j] = a.m[j * 4 + i]; t[i][j + 4] = i == j; }
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int i = c + 1; i < 4; ++i) if (std::fabs(t[i][c]) > std::fabs(t[p][c])) p = i;
        if (std::fabs(t[p][c]) < 1e-30) return M4::identity();
        std::swap_ranges(t[c], t[c] + 8, t[p]);
        const double d = t[c][c];
        for (double& x : t[c]) x /= d;
        for (int i = 0; i < 4; ++i) if (i != c) { const double f = t[i][c]; for (int j = 0; j < 8; ++j) t[i][j] -= f * t[c][j]; }
    }
    M4 r;
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) r.m[j * 4 + i] = static_cast<float>(t[i][j + 4]);
    return r;
}
V3 point(const M4& m, V3 p) {
    const float w = m.m[3] * p.x + m.m[7] * p.y + m.m[11] * p.z + m.m[15];
    const V3 r = direction(m, p) + V3{m.m[12], m.m[13], m.m[14]};
    return w != 0 && w != 1 ? r * (1 / w) : r;
}
V3 direction(const M4& m, V3 d) {
    return {m.m[0] * d.x + m.m[4] * d.y + m.m[8] * d.z, m.m[1] * d.x + m.m[5] * d.y + m.m[9] * d.z, m.m[2] * d.x + m.m[6] * d.y + m.m[10] * d.z};
}
static V4 qmul(V4 a, V4 b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
static V4 qunit(V4 q) {
    const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return l > 1e-12f ? V4{q.x / l, q.y / l, q.z / l, q.w / l} : V4{0, 0, 0, 1};
}
static V4 qaxis(V3 axis, float angle) { const V3 a = normalize(axis) * std::sin(angle / 2); return {a.x, a.y, a.z, std::cos(angle / 2)}; }
static V4 axis_angle(V4 q) {
    q = qunit(q);
    const float s = std::sqrt(std::max(0.f, 1 - q.w * q.w));
    return s < 1e-6f ? V4{} : V4{q.x / s, q.y / s, q.z / s, 2 * std::acos(std::min(1.f, std::max(-1.f, q.w)))};
}
static V4 slerp(V4 a, V4 b, float t) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = {-b.x, -b.y, -b.z, -b.w}; d = -d; }
    float u = 1 - t, v = t;
    if (d < 0.9995f) { const float th = std::acos(d); u = std::sin(u * th) / std::sin(th); v = std::sin(v * th) / std::sin(th); }
    return qunit({a.x * u + b.x * v, a.y * u + b.y * v, a.z * u + b.z * v, a.w * u + b.w * v});
}
void Pose::set_euler(V3 e) {                              // roll, then yaw about the turned axis: Rz * Ry * Rx
    euler = e;
    rot = qmul(qmul(qaxis({0, 0, 1}, e.z), qaxis({0, 1, 0}, e.y)), qaxis({1, 0, 0}, e.x));
}
void Pose::set_rot(V4 q) {
    rot = q = qunit(q);
    const float s = std::min(1.f, std::max(-1.f, 2 * (q.w * q.y - q.z * q.x)));
    euler = {std::atan2(2 * (q.w * q.x + q.y * q.z), 1 - 2 * (q.x * q.x + q.y * q.y)), std::asin(s), std::atan2(2 * (q.w * q.z + q.x * q.y), 1 - 2 * (q.y * q.y + q.z * q.z))};
}
M4 Pose::matrix() const {
    const V4 q = rot;
    M4 r = {{1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y + q.z * q.w), 2 * (q.x * q.z - q.y * q.w), 0, 2 * (q.x * q.y - q.z * q.w), 1 - 2 * (q.x * q.x + q.z * q.z),
             2 * (q.y * q.z + q.x * q.w), 0, 2 * (q.x * q.z + q.y * q.w), 2 * (q.y * q.z - q.x * q.w), 1 - 2 * (q.x * q.x + q.y * q.y), 0, pos.x, pos.y, pos.z, 1}};
    const float s[3] = {scale.x, scale.y, scale.z};
    for (int c = 0; c < 3; ++c) for (int i = 0; i < 3; ++i) r.m[c * 4 + i] *= s[c];
    return r;
}
void Pose::set_matrix(const M4& m) {
    V3 c[3] = {{m.m[0], m.m[1], m.m[2]}, {m.m[4], m.m[5], m.m[6]}, {m.m[8], m.m[9], m.m[10]}};
    pos = {m.m[12], m.m[13], m.m[14]};
    scale = {length(c[0]), length(c[1]), length(c[2])};
    if (dot(cross(c[0], c[1]), c[2]) < 0) scale.x = -scale.x;
    c[0] = scale.x != 0 ? c[0] * (1 / scale.x) : V3{1, 0, 0};
    c[1] = scale.y != 0 ? c[1] * (1 / scale.y) : V3{0, 1, 0};
    c[2] = scale.z != 0 ? c[2] * (1 / scale.z) : V3{0, 0, 1};
    const float t = c[0].x + c[1].y + c[2].z;
    V4 q;
    if (t > 0) { const float s = 2 * std::sqrt(t + 1); q = {(c[1].z - c[2].y) / s, (c[2].x - c[0].z) / s, (c[0].y - c[1].x) / s, s / 4}; }
    else if (c[0].x > c[1].y && c[0].x > c[2].z) { const float s = 2 * std::sqrt(1 + c[0].x - c[1].y - c[2].z); q = {s / 4, (c[1].x + c[0].y) / s, (c[2].x + c[0].z) / s, (c[1].z - c[2].y) / s}; }
    else if (c[1].y > c[2].z) { const float s = 2 * std::sqrt(1 + c[1].y - c[0].x - c[2].z); q = {(c[1].x + c[0].y) / s, s / 4, (c[2].y + c[1].z) / s, (c[2].x - c[0].z) / s}; }
    else { const float s = 2 * std::sqrt(1 + c[2].z - c[0].x - c[1].y); q = {(c[2].x + c[0].z) / s, (c[2].y + c[1].z) / s, s / 4, (c[0].y - c[1].x) / s}; }
    set_rot(q);
}
V3 to_linear(const double c[3]) {
    auto f = [](double v) { return static_cast<float>(v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4)); };
    return {f(c[0]), f(c[1]), f(c[2])};
}

// ---- graph ----
static M4 local(NodeExt* n, bool shown) {
    const M4 m = (shown ? n->shown : n->model).matrix();
    static const M4 one = M4::identity();
    return std::memcmp(&n->pivot, &one, sizeof one) ? mul(m, inverse(n->pivot)) : m;
}
M4 world(id n, bool shown) {
    M4 m = local(node(n), shown);
    for (id p = node(n)->parent; p; p = node(p)->parent) m = mul(local(node(p), shown), m);
    return m;
}
NodeExt::~NodeExt() {
    for (auto& r : actions) if (r->completion) block_release(r->completion);
    for (id c : children) { if (NodeExt* e = ext_as<NodeExt>(c)) e->parent = nullptr; release(c); }
    for (id p : particles) release(p);
    release(geometry); release(light); release(camera);
}
static void detach(id n) {
    id p = node(n)->parent;
    if (!p) return;
    auto& s = node(p)->children;
    node(n)->parent = nullptr;
    auto it = std::find(s.begin(), s.end(), n);
    if (it != s.end()) { s.erase(it); release(n); }
}
static void attach(id parent, id child, size_t at = ~size_t{0}) {
    if (!child || child == parent) return;
    Lock l(g_mu);
    retain(child);
    detach(child);
    auto& s = node(parent)->children;
    s.insert(s.begin() + static_cast<long>(std::min(at, s.size())), child);
    node(child)->parent = parent;
    touch();
}
static id find(id n, const std::string& name, bool deep) {
    for (id c : node(n)->children) if (node(c)->name == name) return c;
    if (deep) for (id c : node(n)->children) if (id r = find(c, name, true)) return r;
    return nullptr;
}
static void each(id n, const std::function<void(id)>& fn) { fn(n); for (id c : node(n)->children) each(c, fn); }
static void set_ref(id& field, id v) { Lock l(g_mu); retain(v); release(field); field = v; touch(); }

id slot(id m, int i) {
    id& s = material(m)->slots[i];
    if (!s) {
        static const Class c = class_named("SCNMaterialProperty");
        s = alloc(c);
        const bool white = i == kDiffuse || i == kTransparent || i == kMultiply || i == kOcclusion;
        const double v = white ? 1 : i == kAmbient ? 0.485 : i == kRoughness ? 0.5 : 0;
        property(s)->contents = retain(make_color(v, v, v, 1));
        property(s)->linear = i >= kNormal && i != kSelfIllumination;
    }
    return s;
}

void Mesh::bound() {
    lo = {INFINITY, INFINITY, INFINITY}; hi = {-INFINITY, -INFINITY, -INFINITY};
    for (size_t i = 0; i + 7 < vertices.size(); i += 8) {
        const float* v = &vertices[i];
        lo = {std::min(lo.x, v[0]), std::min(lo.y, v[1]), std::min(lo.z, v[2])};
        hi = {std::max(hi.x, v[0]), std::max(hi.y, v[1]), std::max(hi.z, v[2])};
    }
    if (vertices.empty()) lo = hi = {};
}
bool bounds_of(id o, V3& lo, V3& hi) {
    if (GeometryExt* g = ext_as<GeometryExt>(o)) {
        if (g->has_bounds) { lo = g->lo; hi = g->hi; return true; }
        if (!g->mesh || g->mesh->vertices.empty()) return false;
        lo = g->mesh->lo; hi = g->mesh->hi;
        return true;
    }
    NodeExt* n = ext_as<NodeExt>(o);
    if (!n) return false;
    bool any = n->geometry && bounds_of(n->geometry, lo, hi);
    for (id c : n->children) {
        V3 a, b;
        if (!bounds_of(c, a, b)) continue;
        const M4 m = local(node(c), false);
        for (int i = 0; i < 8; ++i) {
            const V3 p = point(m, {i & 1 ? b.x : a.x, i & 2 ? b.y : a.y, i & 4 ? b.z : a.z});
            if (!any) { lo = hi = p; any = true; continue; }
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
    }
    return any;
}

// ---- parametric shapes ----
static void quad(Mesh& m, std::vector<uint32_t>& e, V3 o, V3 u, V3 v, V3 n) {
    const uint32_t b = static_cast<uint32_t>(m.vertices.size() / 8);
    for (int i = 0; i < 4; ++i) {
        const float s = i == 1 || i == 2, t = i >= 2;
        const V3 p = o + u * s + v * t;
        m.vertices.insert(m.vertices.end(), {p.x, p.y, p.z, n.x, n.y, n.z, s, 1 - t});
    }
    for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) e.push_back(b + i);
}
static void revolve(Mesh& m, const std::vector<std::array<float, 4>>& profile, int around) {   // radius, y, normal radius, normal y
    std::vector<uint32_t> e;
    const uint32_t row = static_cast<uint32_t>(around + 1), base = static_cast<uint32_t>(m.vertices.size() / 8);
    for (size_t i = 0; i < profile.size(); ++i)
        for (int k = 0; k <= around; ++k) {
            const float a = 2 * float(M_PI) * k / around, s = std::sin(a), c = std::cos(a);
            const auto& p = profile[i];
            m.vertices.insert(m.vertices.end(), {p[0] * s, p[1], p[0] * c, p[2] * s, p[3], p[2] * c, float(k) / around, float(i) / (profile.size() - 1)});
        }
    for (uint32_t i = 0; i + 1 < profile.size(); ++i)
        for (uint32_t k = 0; k + 1 < row; ++k) {
            const uint32_t a = base + i * row + k, b = a + row;
            e.insert(e.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    m.elements.push_back(std::move(e));
}
void build_shape(id g) {
    GeometryExt* e = geometry(g);
    auto val = [&](const char* k, double d) { auto it = e->shape.find(k); return static_cast<float>(it == e->shape.end() ? d : it->second); };
    auto m = std::make_shared<Mesh>();
    if (is_kind(g, "SCNPlane")) {
        const float w = val("width", 1), h = val("height", 1);
        m->elements.emplace_back();
        quad(*m, m->elements[0], {-w / 2, -h / 2, 0}, {w, 0, 0}, {0, h, 0}, {0, 0, 1});
    } else if (is_kind(g, "SCNBox")) {
        const float w = val("width", 1) / 2, h = val("height", 1) / 2, l = val("length", 1) / 2;
        const V3 n[6] = {{0, 0, 1}, {1, 0, 0}, {0, 0, -1}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
        const V3 u[6] = {{1, 0, 0}, {0, 0, -1}, {-1, 0, 0}, {0, 0, 1}, {1, 0, 0}, {1, 0, 0}};
        for (int i = 0; i < 6; ++i) {
            const V3 v = cross(n[i], u[i]);
            auto size = [&](V3 d) { return V3{d.x * w, d.y * h, d.z * l}; };
            std::vector<uint32_t> f;
            quad(*m, f, size(n[i]) - size(u[i]) - size(v), size(u[i]) * 2, size(v) * 2, n[i]);
            m->elements.push_back(std::move(f));
        }
    } else if (is_kind(g, "SCNSphere")) {
        const float r = val("radius", 0.5);
        std::vector<std::array<float, 4>> p;
        for (int i = 0; i <= 24; ++i) { const float a = float(M_PI) * i / 24; p.push_back({r * std::sin(a), r * std::cos(a), std::sin(a), std::cos(a)}); }
        revolve(*m, p, 48);
    } else if (is_kind(g, "SCNCylinder")) {
        const float r = val("radius", 0.5), h = val("height", 1) / 2;
        revolve(*m, {{r, h, 1, 0}, {r, -h, 1, 0}}, 48);
        revolve(*m, {{0, h, 0, 1}, {r, h, 0, 1}}, 48);
        revolve(*m, {{r, -h, 0, -1}, {0, -h, 0, -1}}, 48);
    }
    m->bound();
    e->mesh = m;
    touch();
}

// ---- animation ----
static double media_time() { return now_s(); }
struct Anims { std::vector<std::function<void()>> after; };

static void apply(id target, const std::string& path, const anim::Value& v);
static anim::Value current(id target, const std::string& path);
static float* component(V3& v, char c) { return c == 'x' ? &v.x : c == 'y' ? &v.y : &v.z; }
static bool split(const std::string& path, std::string& head, std::string& tail) {
    const size_t dot = path.find('.');
    head = path.substr(0, dot);
    tail = dot == std::string::npos ? "" : path.substr(dot + 1);
    return dot != std::string::npos;
}
static id child_object(id target, const std::string& head) {
    if (NodeExt* n = ext_as<NodeExt>(target)) {
        if (head == "geometry") return n->geometry;
        if (head == "light") return n->light;
        if (head == "camera") return n->camera;
        return nullptr;
    }
    if (GeometryExt* g = ext_as<GeometryExt>(target)) {
        if (head == "firstMaterial") return g->materials.empty() ? nullptr : g->materials[0];
        if (head.compare(0, 10, "materials[") == 0) { const size_t i = std::strtoul(head.c_str() + 10, nullptr, 10); return i < g->materials.size() ? g->materials[i] : nullptr; }
        return nullptr;
    }
    if (ext_as<MaterialExt>(target)) for (int i = 0; i < kSlots; ++i) if (head == kSlotNames[i]) return slot(target, i);
    return nullptr;
}
static void show_contents(PropertyExt* p, const anim::Value& v) {
    if (v.n == 1) { p->shown[0] = p->shown[1] = p->shown[2] = static_cast<float>(v.v[0]); p->shown[3] = 1; p->shown_image = nullptr; }
    else if (v.n >= 3) {
        const V3 c = p->linear ? V3{float(v.v[0]), float(v.v[1]), float(v.v[2])} : to_linear(v.v);
        p->shown[0] = c.x; p->shown[1] = c.y; p->shown[2] = c.z; p->shown[3] = v.n > 3 ? static_cast<float>(v.v[3]) : 1;
        p->shown_image = nullptr;
    } else if (v.object) p->shown_image = v.object;
}
static void apply(id target, const std::string& path, const anim::Value& v) {
    std::string head, tail;
    split(path, head, tail);
    if (id c = child_object(target, head)) { apply(c, tail, v); return; }
    if (NodeExt* n = ext_as<NodeExt>(target)) {
        Pose& p = n->shown;
        const V3 three{float(v.v[0]), float(v.v[1]), float(v.v[2])};
        const char axis = tail.empty() ? 0 : tail[0];
        if (head == "position" && axis) *component(p.pos, axis) = float(v.v[0]);
        else if (head == "position") p.pos = three;
        else if (head == "scale" && axis) *component(p.scale, axis) = float(v.v[0]);
        else if (head == "scale") p.scale = three;
        else if (head == "eulerAngles") { V3 e = p.euler; if (axis) *component(e, axis) = float(v.v[0]); else e = three; p.set_euler(e); }
        else if (head == "orientation" && v.n == 4) p.set_rot({three.x, three.y, three.z, float(v.v[3])});
        else if (head == "rotation" && v.n == 4) p.set_rot(qaxis(three, float(v.v[3])));
        else if (head == "opacity") p.opacity = float(v.v[0]);
        else if (head == "transform" && v.n == 16) { M4 m; for (int i = 0; i < 16; ++i) m.m[i] = float(v.v[i]); p.set_matrix(m); }
    } else if (PropertyExt* p = ext_as<PropertyExt>(target)) {
        if (head == "contents") show_contents(p, v);
        else if (head == "intensity") p->shown_intensity = v.v[0];
    } else if (LightExt* l = ext_as<LightExt>(target)) {
        if (head == "intensity") l->shown_intensity = v.v[0];
        else if (head == "color" && v.n >= 3) { const V3 c = to_linear(v.v); l->shown[0] = c.x; l->shown[1] = c.y; l->shown[2] = c.z; }
    }
}
static anim::Value current(id target, const std::string& path) {
    std::string head, tail;
    split(path, head, tail);
    if (id c = child_object(target, head)) return current(c, tail);
    anim::Value r;
    auto three = [&](V3 v, int n = 3) { r.n = n; r.v[0] = v.x; r.v[1] = v.y; r.v[2] = v.z; };
    if (NodeExt* n = ext_as<NodeExt>(target)) {
        Pose& p = n->shown;
        V3* v = head == "position" ? &p.pos : head == "scale" ? &p.scale : head == "eulerAngles" ? &p.euler : nullptr;
        if (v && !tail.empty()) { r.n = 1; r.v[0] = *component(*v, tail[0]); }
        else if (v) three(*v);
        else if (head == "orientation") { three({p.rot.x, p.rot.y, p.rot.z}, 4); r.v[3] = p.rot.w; }
        else if (head == "opacity") { r.n = 1; r.v[0] = p.opacity; }
        else if (head == "transform") { const M4 m = p.matrix(); r.n = 16; std::copy(m.m, m.m + 16, r.v); }
    } else if (PropertyExt* p = ext_as<PropertyExt>(target)) {
        if (head == "contents") return anim::value_of(p->contents);
        r.n = 1; r.v[0] = p->intensity;
    } else if (LightExt* l = ext_as<LightExt>(target)) {
        if (head == "color") return anim::value_of(l->color);
        r.n = 1; r.v[0] = l->intensity;
    }
    return r;
}
static void sample(id target, const anim::Anim& a, double elapsed, double weight) {
    id on = target;
    if (!a.target.empty() && ext_as<NodeExt>(target) && node(target)->name != a.target)
        if (id n = find(target, a.target, true)) on = n;
    for (auto& c : a.children) {
        double local = elapsed * a.speed;
        if (a.duration > 0 && elapsed < a.total()) local = std::fmod(local, a.duration);
        else if (a.duration > 0) local = a.duration;
        sample(on, *c, local - c->begin, weight);
    }
    if (a.key_path.empty() || (elapsed < 0 && !a.fill_backwards)) return;
    const anim::Value now = current(on, a.key_path);
    anim::Value v = a.sample(std::max(0.0, elapsed), now);
    double w = weight;
    if (a.blend_in > 0 && elapsed < a.blend_in) w *= std::max(0.0, elapsed / a.blend_in);
    if (a.additive) { for (int i = 0; i < v.n && i < now.n; ++i) v.v[i] = now.v[i] + v.v[i] * w; }
    else if (w < 1 && v.n == now.n) v = anim::lerp(now, v, w);
    apply(on, a.key_path, v);
}

// Runs an object's animations for this frame. True while any of them still moves.
static bool animate(id target, Animated& list, double dt, Anims& out) {
    bool moving = false;
    for (size_t i = 0; i < list.players.size();) {
        id player = list.players[i].second;
        PlayerExt* p = ext_as<PlayerExt>(player);
        if (!p || !p->a || p->stopped) { ++i; continue; }
        anim::Anim& a = *p->a;
        if (!p->started) {
            p->started = true;
            if (a.did_start) { id b = block_copy(a.did_start), t = retain(target), an = retain(p->animation); out.after.push_back([b, t, an] { reinterpret_cast<void (*)(id, id, id)>(block_invoke_ptr(b))(b, an, t); block_release(b); release(t); release(an); }); }
        } else if (!p->paused) p->clock += dt * p->speed;
        // CALayer-style begin times are absolute; anything small is a delay
        const double delay = a.begin > 1e5 ? 0 : a.begin, elapsed = p->clock - delay;
        const bool done = elapsed >= a.total();
        if (!done || a.fill_forwards || !a.removed) sample(target, a, elapsed, p->weight);
        if (!done) { moving |= !p->paused; ++i; continue; }
        if (!p->finished) {
            p->finished = true;
            moving = true;
            id t = retain(target), an = retain(p->animation), b = a.did_stop ? block_copy(a.did_stop) : nullptr, d = retain(a.delegate);
            out.after.push_back([b, t, an, d] {
                if (b) { reinterpret_cast<void (*)(id, id, id, bool)>(block_invoke_ptr(b))(b, an, t, true); block_release(b); }
                if (d && responds(d, sel("animationDidStop:finished:"))) send<void>(d, "animationDidStop:finished:", an, true);
                release(d); release(t); release(an);
            });
        }
        if (a.removed) { list.players.erase(list.players.begin() + static_cast<long>(i)); release(player); } else ++i;
    }
    return moving;
}

// ---- actions ----
struct Act {
    enum Kind { kWait, kMoveBy, kMoveTo, kTurnBy, kTurnTo, kTurnAxis, kScaleBy, kScaleTo, kFadeBy, kFadeTo, kHide, kShow, kSequence, kGroup, kRepeat, kBlock, kCustom, kAudio, kRemove } kind = kWait;
    double duration = 0, count = 1, speed = 1;
    V4 p;
    bool shortest = false, wait = false;
    int mode = 0;
    std::vector<std::shared_ptr<Act>> children;
    id object = nullptr;             // block or audio source
    // running state
    double elapsed = 0;
    bool started = false, done = false;
    size_t at = 0;
    Pose from;
    Act() = default;
    Act(const Act& o) : kind(o.kind), duration(o.duration), count(o.count), speed(o.speed), p(o.p), shortest(o.shortest), wait(o.wait), mode(o.mode) {
        const bool block = kind == kBlock || kind == kCustom;
        object = block && o.object ? block_copy(o.object) : retain(o.object);
        for (auto& c : o.children) children.push_back(std::make_shared<Act>(*c));
    }
    Act& operator=(const Act&) = delete;
    ~Act() { if (!object) return; if (kind == kBlock || kind == kCustom) block_release(object); else release(object); }
    double length() const {
        if (kind == kRepeat) return count * (children.empty() ? 0 : children[0]->length()) / speed;
        double d = kind == kSequence || kind == kGroup ? 0 : duration;
        for (auto& c : children) d = kind == kSequence ? d + c->length() : std::max(d, c->length());
        return d / speed;
    }
};
struct ActExt : Ext { std::shared_ptr<Act> a = std::make_shared<Act>(); };
static void play_audio(id source) {
    id url = send(source, "url");
    if (!url) return;
    static std::map<id, id> players;                      // one per source, kept for reuse
    id& p = players[retain(source)];
    if (!p) if (Class c = class_named("AVAudioPlayer")) p = send(send_cls(c, "alloc"), "initWithContentsOfURL:error:", url, static_cast<id*>(nullptr));
    if (!p) return;
    send<void>(p, "setVolume:", send<float>(source, "volume"));
    send<void>(p, "setCurrentTime:", 0.0);
    send<bool>(p, "play");
}
// Advances an action by dt seconds; returns the time it left unused, or a negative number while it runs.
static double step(Act& a, id n, double dt, Anims& out) {
    dt *= a.speed;
    if (a.kind == Act::kSequence) {
        while (a.at < a.children.size()) { dt = step(*a.children[a.at], n, dt, out); if (dt < 0) return -1; ++a.at; }
        return dt;
    }
    if (a.kind == Act::kGroup) {
        double left = dt;
        bool running = false;
        for (auto& c : a.children) if (!c->done) { const double r = step(*c, n, dt, out); if (r < 0) running = true; else { c->done = true; left = std::min(left, r); } }
        return running ? -1 : left;
    }
    if (a.kind == Act::kRepeat) {
        if (a.children.empty()) return dt;
        for (int guard = 0; a.at < a.count && guard < 1000; ++guard) {
            if (!a.started) { a.started = true; a.children.push_back(std::make_shared<Act>(*a.children[0])); }
            const double r = step(*a.children.back(), n, dt, out);
            if (r < 0) return -1;
            a.children.pop_back(); a.started = false; ++a.at; dt = r;
            if (dt <= 0 && a.at < a.count) return -1;
        }
        return dt;
    }
    NodeExt* e = node(n);
    if (!a.started) {
        a.started = true;
        a.from = e->model;
        if (a.kind == Act::kHide) e->hidden = true;
        if (a.kind == Act::kShow) e->hidden = false;
        if (a.kind == Act::kAudio) { id s = retain(a.object); out.after.push_back([s] { play_audio(s); release(s); }); }
        if (a.kind == Act::kBlock) { id b = block_copy(a.object), k = retain(n); out.after.push_back([b, k] { reinterpret_cast<void (*)(id, id)>(block_invoke_ptr(b))(b, k); block_release(b); release(k); }); }
        if (a.kind == Act::kRemove) { id k = retain(n); out.after.push_back([k] { send<void>(k, "removeFromParentNode"); release(k); }); }
        if (a.kind == Act::kTurnTo && a.shortest) {
            auto near = [](float to, float from) { return from + std::remainder(to - from, 2 * float(M_PI)); };
            a.p = {near(a.p.x, a.from.euler.x), near(a.p.y, a.from.euler.y), near(a.p.z, a.from.euler.z), 0};
        }
    }
    a.elapsed += dt;
    double t = a.duration > 0 ? std::min(1.0, a.elapsed / a.duration) : 1;
    static const anim::Curve curves[4] = {{0, 0, 1, 1}, {0.42f, 0, 1, 1}, {0, 0, 0.58f, 1}, {0.42f, 0, 0.58f, 1}};
    const float f = static_cast<float>(curves[a.mode & 3].at(t));
    Pose& m = e->model;
    const V3 p{a.p.x, a.p.y, a.p.z};
    switch (a.kind) {
        case Act::kMoveBy: m.pos = a.from.pos + p * f; break;
        case Act::kMoveTo: m.pos = a.from.pos + (p - a.from.pos) * f; break;
        case Act::kTurnBy: { Pose d; d.set_euler(p * f); m.set_rot(qmul(d.rot, a.from.rot)); break; }
        case Act::kTurnTo:
            if (a.shortest) { Pose d; d.set_euler(p); m.set_rot(slerp(a.from.rot, d.rot, f)); if (t >= 1) m.set_euler(p); }
            else m.set_euler(a.from.euler + (p - a.from.euler) * f);
            break;
        case Act::kTurnAxis: m.set_rot(qmul(qaxis(p, a.p.w * f), a.from.rot)); break;
        case Act::kScaleBy: m.scale = a.from.scale * (1 + (a.p.x - 1) * f); break;
        case Act::kScaleTo: m.scale = a.from.scale + (V3{a.p.x, a.p.x, a.p.x} - a.from.scale) * f; break;
        case Act::kFadeBy: m.opacity = a.from.opacity + a.p.x * f; break;
        case Act::kFadeTo: m.opacity = a.from.opacity + (a.p.x - a.from.opacity) * f; break;
        case Act::kCustom: { id b = block_copy(a.object), k = retain(n); const double at = a.elapsed; out.after.push_back([b, k, at] { reinterpret_cast<void (*)(id, id, double)>(block_invoke_ptr(b))(b, k, at); block_release(b); release(k); }); break; }
        default: break;
    }
    return t >= 1 ? std::max(0.0, a.elapsed - a.duration) : -1;
}

static void reset_shown(id n) {
    NodeExt* e = node(n);
    e->shown = e->model;
    if (LightExt* l = e->light ? ext_get<LightExt>(e->light) : nullptr) { l->shown_intensity = l->intensity; std::copy(l->rgb, l->rgb + 3, l->shown); }
}
static void reset_property(PropertyExt* p) {
    p->shown_intensity = p->intensity;
    anim::Value v = anim::value_of(p->image ? p->image : p->contents);
    if (v.object && !is_kind(v.object, "UIImage")) { v = {}; v.n = 1; }
    show_contents(p, v);
}
// One frame of a scene: actions change the model, animations the values shown. True while anything moves.
static bool advance(id sc, double dt) {
    Anims out;
    bool moving = false;
    {
        Lock l(g_mu);
        std::vector<id> nodes;
        each(scene(sc)->root, [&](id n) { nodes.push_back(retain(n)); });
        for (id n : nodes) {
            NodeExt* e = node(n);
            const auto running = e->actions;
            for (auto& r : running) {
                if (r->dead) continue;
                moving = true;
                if (step(*r->act, n, dt, out) < 0) continue;
                r->dead = true;
                if (r->completion) { id b = r->completion; r->completion = nullptr; out.after.push_back([b] { reinterpret_cast<void (*)(id)>(block_invoke_ptr(b))(b); block_release(b); }); }
            }
            e->actions.erase(std::remove_if(e->actions.begin(), e->actions.end(), [](auto& r) { return r->dead; }), e->actions.end());
            reset_shown(n);
            if (e->geometry) for (id m : geometry(e->geometry)->materials) for (id s : material(m)->slots) if (s) reset_property(property(s));
        }
        for (id s : {scene(sc)->background, scene(sc)->environment}) if (s) reset_property(property(s));
        for (id n : nodes) {
            NodeExt* e = node(n);
            moving |= animate(n, *e, dt, out);
            if (e->light) moving |= animate(e->light, *ext_get<LightExt>(e->light), dt, out);
            if (e->camera) moving |= animate(e->camera, *ext_get<CameraExt>(e->camera), dt, out);
            if (!e->geometry) continue;
            moving |= animate(e->geometry, *geometry(e->geometry), dt, out);
            for (id m : geometry(e->geometry)->materials) {
                moving |= animate(m, *material(m), dt, out);
                for (id s : material(m)->slots) if (s) moving |= animate(s, *property(s), dt, out);
            }
        }
        for (id n : nodes) release(n);
    }
    for (auto& fn : out.after) fn();
    return moving || !out.after.empty();
}

// ---- camera ----
Camera camera_for(id sc, id pov, double aspect) {
    static CameraExt fallback;
    Camera c;
    if (!pov) each(scene(sc)->root, [&](id n) { if (!pov && node(n)->camera) pov = n; });
    c.settings = pov && node(pov)->camera ? ext_get<CameraExt>(node(pov)->camera) : &fallback;
    M4 w = pov ? world(pov, true) : M4::identity();
    if (!pov) w.m[14] = 15;
    Pose rigid;                                            // a camera ignores the scale it inherits
    rigid.set_matrix(w);
    rigid.scale = {1, 1, 1};
    w = rigid.matrix();
    c.view = inverse(w);
    c.eye = rigid.pos;
    const CameraExt& s = *c.settings;
    const float n = float(s.near_z), f = float(s.far_z);
    c.near_z = n; c.far_z = f;
    M4 p = {{0}};
    if (s.ortho) {
        const float h = float(s.ortho_scale), hw = s.horizontal ? h : h * float(aspect), hh = s.horizontal ? h / float(aspect) : h;
        p.m[0] = 1 / hw; p.m[5] = 1 / hh; p.m[10] = -2 / (f - n); p.m[14] = -(f + n) / (f - n); p.m[15] = 1;
    } else {
        const float t = std::tan(float(s.fov * M_PI / 360)), tx = s.horizontal ? t : t * float(aspect), ty = s.horizontal ? t / float(aspect) : t;
        p.m[0] = 1 / tx; p.m[5] = 1 / ty; p.m[10] = -(f + n) / (f - n); p.m[11] = -1; p.m[14] = -2 * f * n / (f - n);
    }
    c.projection = p;
    return c;
}

// ---- SCNView ----
struct View { id scene = nullptr, pov = nullptr, delegate = nullptr; bool playing = false; uint64_t seen = 0, version = 0; double last = 0; long aa = 0; };
static std::map<id, View>& views() { static std::map<id, View> m; return m; }
static Camera view_camera(id v) {
    const CGRect b = send<CGRect>(v, "bounds");
    View& w = views()[v];
    return camera_for(w.scene, w.pov, b.size.height > 0 ? b.size.width / b.size.height : 1);
}

struct Hit { id node, geometry; V3 local, world, normal; float distance; size_t element; };
static void hit(id n, V3 a, V3 b, bool hidden, std::vector<Hit>& out) {
    NodeExt* e = node(n);
    if ((e->hidden && !hidden) || e->shown.opacity <= 0) return;
    if (e->geometry && geometry(e->geometry)->mesh) {
        const Mesh& m = *geometry(e->geometry)->mesh;
        const M4 w = world(n, true), inv = inverse(w);
        const V3 o = point(inv, a), d = point(inv, b) - o;
        Hit best{n, e->geometry, {}, {}, {}, 2, 0};
        for (size_t k = 0; k < m.elements.size(); ++k)
            for (size_t i = 0; i + 2 < m.elements[k].size(); i += 3) {
                auto at = [&](size_t j) { const float* v = &m.vertices[m.elements[k][i + j] * 8]; return V3{v[0], v[1], v[2]}; };
                const V3 p = at(0), u = at(1) - p, v = at(2) - p, h = cross(d, v);
                const float det = dot(u, h);
                if (std::fabs(det) < 1e-12f) continue;
                const V3 s = o - p, q = cross(s, u);
                const float x = dot(s, h) / det, y = dot(d, q) / det, t = dot(v, q) / det;
                if (x < 0 || y < 0 || x + y > 1 || t < 0 || t > 1 || t >= best.distance) continue;
                best.distance = t; best.local = o + d * t; best.normal = normalize(cross(u, v)); best.element = k;
            }
        if (best.distance <= 1) { best.world = point(w, best.local); best.distance = length(best.world - a); out.push_back(best); }
    }
    for (id c : e->children) hit(c, a, b, hidden, out);
}
struct HitExt : Ext { Hit h; ~HitExt() override { release(h.node); } };
static V3 unproject(id v, V3 p) {
    const CGRect b = send<CGRect>(v, "bounds");
    const Camera c = view_camera(v);
    return point(inverse(mul(c.projection, c.view)), {float(p.x / b.size.width * 2 - 1), float(1 - p.y / b.size.height * 2), p.z * 2 - 1});
}

// ---- classes ----
id load_scene(const std::string& path);                   // app_scene_archive.cpp
std::string find_asset(const std::string& name, const std::string& directory);

static id player_for(id animation) {
    if (!animation || ext_as<PlayerExt>(animation)) return retain(animation);
    id o = alloc(class_named("SCNAnimationPlayer"));
    PlayerExt* p = ext_get<PlayerExt>(o);
    auto a = anim::of(animation);
    p->a = a ? std::make_shared<anim::Anim>(*a) : std::make_shared<anim::Anim>();
    p->animation = retain(animation);
    return o;
}
static void add_player(Animated& list, id player, const std::string& key) {
    Lock l(g_mu);
    if (!key.empty())
        for (auto it = list.players.begin(); it != list.players.end(); ++it) if (it->first == key) { release(it->second); list.players.erase(it); break; }
    list.players.emplace_back(key.empty() ? "animation-" + std::to_string(reinterpret_cast<uintptr_t>(player)) : key, player);
    touch();
}
template <class E> static void animatable(Class c) {
    def(c, "addAnimation:forKey:", +[](id self, SEL, id a, id key) { if (a) add_player(*ext_get<E>(self), player_for(a), utf8(key)); });
    def(c, "addAnimation:", +[](id self, SEL, id a) { if (a) add_player(*ext_get<E>(self), player_for(a), ""); });
    def(c, "addAnimationPlayer:forKey:", +[](id self, SEL, id p, id key) { if (p) add_player(*ext_get<E>(self), retain(p), utf8(key)); });
    def(c, "animationPlayerForKey:", +[](id self, SEL, id key) -> id { Lock l(g_mu); for (auto& p : ext_get<E>(self)->players) if (p.first == utf8(key)) return p.second; return nullptr; });
    def(c, "animationForKey:", +[](id self, SEL, id key) -> id { Lock l(g_mu); for (auto& p : ext_get<E>(self)->players) if (p.first == utf8(key)) return ext_get<PlayerExt>(p.second)->animation; return nullptr; });
    def(c, "animationKeys", +[](id self, SEL) -> id { Lock l(g_mu); std::vector<id> k; for (auto& p : ext_get<E>(self)->players) k.push_back(str(p.first)); return arr(k); });
    auto clear = +[](id self, SEL) { Lock l(g_mu); auto& s = ext_get<E>(self)->players; for (auto& p : s) release(p.second); s.clear(); touch(); };
    def(c, "removeAllAnimations", clear);
    auto remove = +[](id self, SEL, id key) {
        Lock l(g_mu);
        auto& s = ext_get<E>(self)->players;
        for (auto it = s.begin(); it != s.end(); ++it) if (it->first == utf8(key)) { release(it->second); s.erase(it); break; }
        touch();
    };
    def(c, "removeAnimationForKey:", remove);
    def(c, "removeAnimationForKey:blendOutDuration:", +[](id self, SEL, id key, double) { send<void>(self, "removeAnimationForKey:", key); });
    def(c, "removeAllAnimationsWithBlendOutDuration:", +[](id self, SEL, double) { send<void>(self, "removeAllAnimations"); });
}

#define PROP(CLS, E, TYPE, GET, SET, FIELD)                                                                        \
    def(CLS, GET, +[](id self, SEL) -> TYPE { return static_cast<TYPE>(ext_get<E>(self)->FIELD); });               \
    def(CLS, SET, +[](id self, SEL, TYPE v) { Lock l(g_mu); ext_get<E>(self)->FIELD = v; touch(); })
#define OBJECT(CLS, E, GET, SET, FIELD)                                                                            \
    def(CLS, GET, +[](id self, SEL) -> id { return ext_get<E>(self)->FIELD; });                                    \
    def(CLS, SET, +[](id self, SEL, id v) { set_ref(ext_get<E>(self)->FIELD, v); })
#define NAME(CLS, E, GET, SET, FIELD)                                                                              \
    def(CLS, GET, +[](id self, SEL) -> id { auto* e = ext_get<E>(self); return e->FIELD.empty() ? nullptr : str(e->FIELD); }); \
    def(CLS, SET, +[](id self, SEL, id v) { ext_get<E>(self)->FIELD = utf8(v); touch(); })
// a node attribute under its SCNVector3 and simd names
#define VECTOR(GET, SIMD, SETV, SETSIMD, READ, WRITE)                                                              \
    def(N, GET, +[](id self, SEL) -> V3 { NodeExt* n = node(self); return READ; });                                \
    def(N, SIMD, +[](id self, SEL) -> float3 { NodeExt* n = node(self); const V3 v = READ; return {v.x, v.y, v.z}; }); \
    def(N, SETV, +[](id self, SEL, V3 v) { Lock l(g_mu); NodeExt* n = node(self); WRITE; n->shown = n->model; touch(); });                 \
    def(N, SETSIMD, +[](id self, SEL, float3 s) { Lock l(g_mu); NodeExt* n = node(self); const V3 v{s.x, s.y, s.z}; WRITE; n->shown = n->model; touch(); })

static id make(id cls) { return autorelease(send(alloc(reinterpret_cast<Class>(cls)), "init")); }
static simd_float4x4 simd(const M4& m) { simd_float4x4 r; std::memcpy(&r, &m, sizeof r); return r; }
static M4 plain(const simd_float4x4& m) { M4 r; std::memcpy(&r, &m, sizeof r); return r; }

static id clone(id n) {
    id o = alloc(class_of(n));
    NodeExt *a = node(n), *b = node(o);
    b->name = a->name; b->model = a->model; b->shown = a->shown; b->pivot = a->pivot; b->hidden = a->hidden; b->casts_shadow = a->casts_shadow;
    b->order = a->order; b->category = a->category;
    b->geometry = retain(a->geometry); b->light = retain(a->light); b->camera = retain(a->camera);
    for (id p : a->particles) b->particles.push_back(retain(p));
    for (auto& p : a->players) {
        PlayerExt* from = ext_get<PlayerExt>(p.second);
        id q = alloc(class_named("SCNAnimationPlayer"));
        PlayerExt* to = ext_get<PlayerExt>(q);
        to->a = std::make_shared<anim::Anim>(*from->a);
        to->animation = retain(from->animation); to->speed = from->speed; to->weight = from->weight; to->paused = from->paused; to->stopped = from->stopped;
        b->players.emplace_back(p.first, q);
    }
    for (id c : a->children) { id k = clone(c); attach(o, k); release(k); }
    return o;
}

static id action(std::function<void(Act&)> set) { id o = alloc(class_named("SCNAction")); set(*ext_get<ActExt>(o)->a); return autorelease(o); }
static std::shared_ptr<Act> act(id o) { ActExt* e = ext_as<ActExt>(o); return e ? e->a : nullptr; }
static id list_action(Act::Kind kind, id actions) {
    return action([&](Act& a) { a.kind = kind; for (id x : arr_items(actions)) if (auto c = act(x)) a.children.push_back(std::make_shared<Act>(*c)); });
}
static void run_action(id n, id a, const std::string& key, id completion) {
    auto source = act(a);
    if (!source) return;
    Lock l(g_mu);
    if (!key.empty()) for (auto& r : node(n)->actions) if (r->key == key) r->dead = true;
    auto r = std::make_shared<Running>();
    r->key = key;
    r->act = std::make_shared<Act>(*source);
    r->completion = completion ? block_copy(completion) : nullptr;
    node(n)->actions.push_back(r);
    touch();
}

static void define_node() {
    Class N = def_class("SCNNode", "NSObject");
    animatable<NodeExt>(N);
    defc(N, "node", +[](id self, SEL) -> id { return make(self); });
    defc(N, "nodeWithGeometry:", +[](id self, SEL, id g) -> id { id n = make(self); set_ref(node(n)->geometry, g); return n; });
    NAME(N, NodeExt, "name", "setName:", name);
    OBJECT(N, NodeExt, "geometry", "setGeometry:", geometry);
    OBJECT(N, NodeExt, "light", "setLight:", light);
    OBJECT(N, NodeExt, "camera", "setCamera:", camera);
    PROP(N, NodeExt, bool, "isHidden", "setHidden:", hidden);
    PROP(N, NodeExt, bool, "castsShadow", "setCastsShadow:", casts_shadow);
    PROP(N, NodeExt, bool, "isPaused", "setPaused:", paused);
    PROP(N, NodeExt, long, "renderingOrder", "setRenderingOrder:", order);
    PROP(N, NodeExt, long, "categoryBitMask", "setCategoryBitMask:", category);
    def(N, "opacity", +[](id self, SEL) -> double { return node(self)->model.opacity; });
    def(N, "setOpacity:", +[](id self, SEL, double v) { Lock l(g_mu); node(self)->model.opacity = node(self)->shown.opacity = float(v); touch(); });
    VECTOR("position", "simdPosition", "setPosition:", "setSimdPosition:", n->model.pos, n->model.pos = v);
    VECTOR("scale", "simdScale", "setScale:", "setSimdScale:", n->model.scale, n->model.scale = v);
    VECTOR("eulerAngles", "simdEulerAngles", "setEulerAngles:", "setSimdEulerAngles:", n->model.euler, n->model.set_euler(v));
    def(N, "orientation", +[](id self, SEL) -> V4 { return node(self)->model.rot; });
    def(N, "setOrientation:", +[](id self, SEL, V4 q) { Lock l(g_mu); node(self)->model.set_rot(q); node(self)->shown = node(self)->model; touch(); });
    def(N, "simdOrientation", +[](id self, SEL) -> float4 { const V4 q = node(self)->model.rot; return {q.x, q.y, q.z, q.w}; });
    def(N, "setSimdOrientation:", +[](id self, SEL, float4 q) { Lock l(g_mu); node(self)->model.set_rot({q.x, q.y, q.z, q.w}); node(self)->shown = node(self)->model; touch(); });
    def(N, "rotation", +[](id self, SEL) -> V4 { return axis_angle(node(self)->model.rot); });
    def(N, "setRotation:", +[](id self, SEL, V4 r) { Lock l(g_mu); node(self)->model.set_rot(qaxis({r.x, r.y, r.z}, r.w)); node(self)->shown = node(self)->model; touch(); });
    def(N, "transform", +[](id self, SEL) -> M4 { return node(self)->model.matrix(); });
    def(N, "setTransform:", +[](id self, SEL, M4 m) { Lock l(g_mu); node(self)->model.set_matrix(m); node(self)->shown = node(self)->model; touch(); });
    def(N, "simdTransform", +[](id self, SEL) -> simd_float4x4 { return simd(node(self)->model.matrix()); });
    def(N, "setSimdTransform:", +[](id self, SEL, simd_float4x4 m) { Lock l(g_mu); node(self)->model.set_matrix(plain(m)); node(self)->shown = node(self)->model; touch(); });
    def(N, "worldTransform", +[](id self, SEL) -> M4 { Lock l(g_mu); return world(self, false); });
    def(N, "simdWorldTransform", +[](id self, SEL) -> simd_float4x4 { Lock l(g_mu); return simd(world(self, false)); });
    def(N, "worldPosition", +[](id self, SEL) -> V3 { Lock l(g_mu); return point(world(self, false), {}); });
    def(N, "simdWorldPosition", +[](id self, SEL) -> float3 { Lock l(g_mu); const V3 p = point(world(self, false), {}); return {p.x, p.y, p.z}; });
    def(N, "pivot", +[](id self, SEL) -> M4 { return node(self)->pivot; });
    def(N, "setPivot:", +[](id self, SEL, M4 m) { Lock l(g_mu); node(self)->pivot = m; touch(); });
    def(N, "childNodes", +[](id self, SEL) -> id { Lock l(g_mu); return arr(node(self)->children); });
    def(N, "parentNode", +[](id self, SEL) -> id { return node(self)->parent; });
    def(N, "addChildNode:", +[](id self, SEL, id c) { attach(self, c); });
    def(N, "insertChildNode:atIndex:", +[](id self, SEL, id c, NSUInteger i) { attach(self, c, i); });
    def(N, "removeFromParentNode", +[](id self, SEL) { Lock l(g_mu); detach(self); touch(); });
    def(N, "childNodeWithName:recursively:", +[](id self, SEL, id name, bool deep) -> id { Lock l(g_mu); return find(self, utf8(name), deep); });
    def(N, "childNodesPassingTest:", +[](id self, SEL, id block) -> id {
        Lock l(g_mu);
        std::vector<id> all, hits;
        for (id c : node(self)->children) each(c, [&](id n) { all.push_back(n); });
        bool stop = false;
        for (id n : all) { if (reinterpret_cast<bool (*)(id, id, bool*)>(block_invoke_ptr(block))(block, n, &stop)) hits.push_back(n); if (stop) break; }
        return arr(hits);
    });
    auto enumerate = +[](id self, SEL, id block) {
        Lock l(g_mu);
        std::vector<id> all;
        for (id c : node(self)->children) each(c, [&](id n) { all.push_back(retain(n)); });
        bool stop = false;
        for (id n : all) { if (!stop) reinterpret_cast<void (*)(id, id, bool*)>(block_invoke_ptr(block))(block, n, &stop); release(n); }
    };
    def(N, "enumerateChildNodesUsingBlock:", enumerate);
    def(N, "clone", +[](id self, SEL) -> id { Lock l(g_mu); return autorelease(clone(self)); });
    def(N, "flattenedClone", +[](id self, SEL) -> id { Lock l(g_mu); return autorelease(clone(self)); });
    def(N, "copy", +[](id self, SEL) -> id { Lock l(g_mu); return clone(self); });
    def(N, "copyWithZone:", +[](id self, SEL, void*) -> id { Lock l(g_mu); return clone(self); });
    // The presentation node shows this frame's animated values.
    def(N, "presentationNode", +[](id self, SEL) -> id {
        Lock l(g_mu);
        id o = alloc(class_named("SCNNode"));
        NodeExt *a = node(self), *b = node(o);
        b->name = a->name; b->model = b->shown = a->shown; b->pivot = a->pivot; b->hidden = a->hidden; b->parent = a->parent;
        b->geometry = retain(a->geometry); b->light = retain(a->light); b->camera = retain(a->camera);
        return autorelease(o);
    });
    def(N, "convertPosition:toNode:", +[](id self, SEL, V3 p, id to) -> V3 { Lock l(g_mu); p = point(world(self, false), p); return to ? point(inverse(world(to, false)), p) : p; });
    def(N, "convertPosition:fromNode:", +[](id self, SEL, V3 p, id from) -> V3 { Lock l(g_mu); if (from) p = point(world(from, false), p); return point(inverse(world(self, false)), p); });
    def(N, "getBoundingBoxMin:max:", +[](id self, SEL, V3* lo, V3* hi) -> bool { Lock l(g_mu); V3 a, b; const bool ok = bounds_of(self, a, b); if (lo) *lo = a; if (hi) *hi = b; return ok; });
    def(N, "particleSystems", +[](id self, SEL) -> id { Lock l(g_mu); auto& p = node(self)->particles; return p.empty() ? nullptr : arr(p); });
    def(N, "addParticleSystem:", +[](id self, SEL, id p) { Lock l(g_mu); if (p) node(self)->particles.push_back(retain(p)); touch(); });
    def(N, "removeAllParticleSystems", +[](id self, SEL) { Lock l(g_mu); for (id p : node(self)->particles) release(p); node(self)->particles.clear(); touch(); });
    def(N, "runAction:", +[](id self, SEL, id a) { run_action(self, a, "", nullptr); });
    def(N, "runAction:forKey:", +[](id self, SEL, id a, id key) { run_action(self, a, utf8(key), nullptr); });
    def(N, "runAction:completionHandler:", +[](id self, SEL, id a, id done) { run_action(self, a, "", done); });
    def(N, "runAction:forKey:completionHandler:", +[](id self, SEL, id a, id key, id done) { run_action(self, a, utf8(key), done); });
    def(N, "hasActions", +[](id self, SEL) -> bool { Lock l(g_mu); return !node(self)->actions.empty(); });
    def(N, "removeAllActions", +[](id self, SEL) { Lock l(g_mu); for (auto& r : node(self)->actions) r->dead = true; });
    def(N, "removeActionForKey:", +[](id self, SEL, id key) { Lock l(g_mu); for (auto& r : node(self)->actions) if (r->key == utf8(key)) r->dead = true; });
    def(N, "description", +[](id self, SEL) -> id { NodeExt* n = node(self); char b[200]; std::snprintf(b, sizeof b, "<%s: %p '%s' pos(%g %g %g) | %zu children>", class_name(class_of(self)), static_cast<void*>(self), n->name.c_str(), n->model.pos.x, n->model.pos.y, n->model.pos.z, n->children.size()); return str(b); });
}

static void define_geometry() {
    Class P = def_class("SCNMaterialProperty", "NSObject");
    animatable<PropertyExt>(P);
    def(P, "contents", +[](id self, SEL) -> id { return property(self)->contents; });
    def(P, "setContents:", +[](id self, SEL, id v) {
        Lock l(g_mu);
        set_ref(property(self)->contents, v);
        id image = nullptr;
        if (is_string(v)) image = send_cls(class_named("UIImage"), "imageWithContentsOfFile:", str(find_asset(utf8(v), "")));
        set_ref(property(self)->image, image);
    });
    PROP(P, PropertyExt, double, "intensity", "setIntensity:", intensity);
    def(P, "contentsTransform", +[](id self, SEL) -> M4 { return property(self)->transform; });
    def(P, "setContentsTransform:", +[](id self, SEL, M4 m) { Lock l(g_mu); property(self)->transform = m; touch(); });
    def(P, "setWrapS:", +[](id self, SEL, long m) { property(self)->repeat_s = m >= 2; property(self)->mirror_s = m == 4; touch(); });
    def(P, "setWrapT:", +[](id self, SEL, long m) { property(self)->repeat_t = m >= 2; property(self)->mirror_t = m == 4; touch(); });

    Class M = def_class("SCNMaterial", "NSObject");
    animatable<MaterialExt>(M);
    defc(M, "material", +[](id self, SEL) -> id { return make(self); });
    NAME(M, MaterialExt, "name", "setName:", name);
    NAME(M, MaterialExt, "lightingModelName", "setLightingModelName:", model);
#define SLOT(I, SELECTOR) def(M, SELECTOR, +[](id self, SEL) -> id { Lock l(g_mu); return slot(self, I); })
    SLOT(kDiffuse, "diffuse"); SLOT(kAmbient, "ambient"); SLOT(kSpecular, "specular"); SLOT(kEmission, "emission"); SLOT(kTransparent, "transparent");
    SLOT(kReflective, "reflective"); SLOT(kMultiply, "multiply"); SLOT(kNormal, "normal"); SLOT(kOcclusion, "ambientOcclusion");
    SLOT(kSelfIllumination, "selfIllumination"); SLOT(kMetalness, "metalness"); SLOT(kRoughness, "roughness"); SLOT(kDisplacement, "displacement");
    SLOT(kClearCoat, "clearCoat"); SLOT(kClearCoatRoughness, "clearCoatRoughness");
#undef SLOT
    PROP(M, MaterialExt, double, "transparency", "setTransparency:", transparency);
    PROP(M, MaterialExt, double, "shininess", "setShininess:", shininess);
    PROP(M, MaterialExt, double, "fresnelExponent", "setFresnelExponent:", fresnel);
    PROP(M, MaterialExt, bool, "isDoubleSided", "setDoubleSided:", double_sided);
    PROP(M, MaterialExt, bool, "writesToDepthBuffer", "setWritesToDepthBuffer:", writes_depth);
    PROP(M, MaterialExt, bool, "readsFromDepthBuffer", "setReadsFromDepthBuffer:", reads_depth);
    PROP(M, MaterialExt, long, "blendMode", "setBlendMode:", blend);
    PROP(M, MaterialExt, long, "cullMode", "setCullMode:", cull);
    PROP(M, MaterialExt, long, "transparencyMode", "setTransparencyMode:", transparency_mode);
    auto copy_material = +[](id self, SEL) -> id {
        Lock l(g_mu);
        id o = alloc(class_of(self));
        MaterialExt *a = material(self), *b = material(o);
        b->name = a->name; b->model = a->model; b->fragment = a->fragment; b->blend = a->blend; b->cull = a->cull; b->transparency_mode = a->transparency_mode;
        b->color_mask = a->color_mask; b->double_sided = a->double_sided; b->writes_depth = a->writes_depth; b->reads_depth = a->reads_depth;
        b->transparency = a->transparency; b->shininess = a->shininess; b->fresnel = a->fresnel;
        for (int i = 0; i < kSlots; ++i) {
            if (!a->slots[i]) continue;
            id s = b->slots[i] = alloc(class_of(a->slots[i]));
            PropertyExt *x = property(a->slots[i]), *y = property(s);
            y->contents = retain(x->contents); y->image = retain(x->image); y->intensity = x->intensity; y->transform = x->transform; y->linear = x->linear;
            y->repeat_s = x->repeat_s; y->repeat_t = x->repeat_t; y->mirror_s = x->mirror_s; y->mirror_t = x->mirror_t;
        }
        return o;
    };
    def(M, "copy", copy_material);
    def(M, "copyWithZone:", +[](id self, SEL, void*) -> id { return send(self, "copy"); });

    Class G = def_class("SCNGeometry", "NSObject");
    animatable<GeometryExt>(G);
    NAME(G, GeometryExt, "name", "setName:", name);
    defc(G, "geometry", +[](id self, SEL) -> id { return make(self); });
    def(G, "init", +[](id self, SEL) -> id { if (!is_kind(self, "SCNText") && class_named("SCNGeometry") != class_of(self)) build_shape(self); return self; });
    def(G, "materials", +[](id self, SEL) -> id { Lock l(g_mu); return arr(geometry(self)->materials); });
    def(G, "setMaterials:", +[](id self, SEL, id v) {
        Lock l(g_mu);
        std::vector<id> next = v ? arr_items(v) : std::vector<id>();
        for (id m : next) retain(m);
        for (id m : geometry(self)->materials) release(m);
        geometry(self)->materials = next;
        touch();
    });
    def(G, "firstMaterial", +[](id self, SEL) -> id {
        Lock l(g_mu);
        auto& m = geometry(self)->materials;
        if (m.empty()) m.push_back(send(alloc(class_named("SCNMaterial")), "init"));
        return m[0];
    });
    def(G, "setFirstMaterial:", +[](id self, SEL, id v) { Lock l(g_mu); auto& m = geometry(self)->materials; if (!v) return; if (m.empty()) m.push_back(retain(v)); else set_ref(m[0], v); touch(); });
    def(G, "materialWithName:", +[](id self, SEL, id name) -> id { Lock l(g_mu); for (id m : geometry(self)->materials) if (material(m)->name == utf8(name)) return m; return nullptr; });
    def(G, "getBoundingBoxMin:max:", +[](id self, SEL, V3* lo, V3* hi) -> bool { Lock l(g_mu); V3 a, b; const bool ok = bounds_of(self, a, b); if (lo) *lo = a; if (hi) *hi = b; return ok; });
    auto copy_geometry = +[](id self, SEL) -> id {
        Lock l(g_mu);
        id o = alloc(class_of(self));
        GeometryExt *a = geometry(self), *b = geometry(o);
        b->name = a->name; b->mesh = a->mesh; b->shape = a->shape; b->has_bounds = a->has_bounds; b->lo = a->lo; b->hi = a->hi;
        b->text = retain(a->text); b->font = retain(a->font);
        for (id m : a->materials) b->materials.push_back(retain(m));
        return o;
    };
    def(G, "copy", copy_geometry);
    def(G, "copyWithZone:", +[](id self, SEL, void*) -> id { return send(self, "copy"); });
#define DIMENSION(CLS, KEY, GET, SET)                                                                              \
    def(CLS, GET, +[](id self, SEL) -> double { auto& s = geometry(self)->shape; auto it = s.find(KEY); return it == s.end() ? 1 : it->second; }); \
    def(CLS, SET, +[](id self, SEL, double v) { Lock l(g_mu); geometry(self)->shape[KEY] = v; build_shape(self); })
    Class PL = def_class("SCNPlane", "SCNGeometry"), BX = def_class("SCNBox", "SCNGeometry"), SP = def_class("SCNSphere", "SCNGeometry"), CY = def_class("SCNCylinder", "SCNGeometry");
    for (Class c : {PL, BX}) { DIMENSION(c, "width", "width", "setWidth:"); DIMENSION(c, "height", "height", "setHeight:"); }
    DIMENSION(BX, "length", "length", "setLength:"); DIMENSION(CY, "height", "height", "setHeight:");
    for (Class c : {SP, CY}) { DIMENSION(c, "radius", "radius", "setRadius:"); }
    defc(PL, "planeWithWidth:height:", +[](id self, SEL, double w, double h) -> id { id o = alloc(reinterpret_cast<Class>(self)); geometry(o)->shape = {{"width", w}, {"height", h}}; return autorelease(send(o, "init")); });
    defc(SP, "sphereWithRadius:", +[](id self, SEL, double r) -> id { id o = alloc(reinterpret_cast<Class>(self)); geometry(o)->shape = {{"radius", r}}; return autorelease(send(o, "init")); });
    Class TX = def_class("SCNText", "SCNGeometry");
    OBJECT(TX, GeometryExt, "string", "setString:", text);
    OBJECT(TX, GeometryExt, "font", "setFont:", font);
    for (const char* s : {"setFlatness:", "setExtrusionDepth:", "setChamferRadius:"}) def(TX, s, +[](id, SEL, double) {});
}

static void define_lights() {
    Class L = def_class("SCNLight", "NSObject");
    animatable<LightExt>(L);
    defc(L, "light", +[](id self, SEL) -> id { return make(self); });
    NAME(L, LightExt, "name", "setName:", name);
    NAME(L, LightExt, "type", "setType:", type);
    PROP(L, LightExt, double, "intensity", "setIntensity:", intensity);
    PROP(L, LightExt, double, "temperature", "setTemperature:", temperature);
    PROP(L, LightExt, bool, "castsShadow", "setCastsShadow:", casts_shadow);
    PROP(L, LightExt, double, "shadowRadius", "setShadowRadius:", shadow_radius);
    PROP(L, LightExt, double, "attenuationStartDistance", "setAttenuationStartDistance:", start);
    PROP(L, LightExt, double, "attenuationEndDistance", "setAttenuationEndDistance:", end);
    def(L, "color", +[](id self, SEL) -> id { id c = ext_get<LightExt>(self)->color; return c ? c : make_color(1, 1, 1, 1); });
    def(L, "setColor:", +[](id self, SEL, id c) {
        LightExt* e = ext_get<LightExt>(self);
        set_ref(e->color, c);
        double v[4] = {1, 1, 1, 1};
        color_components(c, v);
        const V3 rgb = to_linear(v);
        e->rgb[0] = rgb.x; e->rgb[1] = rgb.y; e->rgb[2] = rgb.z;
    });
    Class C = def_class("SCNCamera", "NSObject");
    animatable<CameraExt>(C);
    defc(C, "camera", +[](id self, SEL) -> id { return make(self); });
    NAME(C, CameraExt, "name", "setName:", name);
    PROP(C, CameraExt, double, "fieldOfView", "setFieldOfView:", fov);
    PROP(C, CameraExt, double, "zNear", "setZNear:", near_z);
    PROP(C, CameraExt, double, "zFar", "setZFar:", far_z);
    PROP(C, CameraExt, double, "orthographicScale", "setOrthographicScale:", ortho_scale);
    PROP(C, CameraExt, bool, "usesOrthographicProjection", "setUsesOrthographicProjection:", ortho);
    PROP(C, CameraExt, bool, "wantsHDR", "setWantsHDR:", hdr);
    PROP(C, CameraExt, double, "exposureOffset", "setExposureOffset:", exposure);
    PROP(C, CameraExt, double, "bloomIntensity", "setBloomIntensity:", bloom);
    PROP(C, CameraExt, double, "saturation", "setSaturation:", saturation);

    Class S = def_class("SCNScene", "NSObject");
    defc(S, "scene", +[](id self, SEL) -> id { return make(self); });
    defc(S, "sceneNamed:", +[](id, SEL, id name) -> id { return load_scene(find_asset(utf8(name), "")); });
    defc(S, "sceneNamed:inDirectory:options:", +[](id, SEL, id name, id dir, id) -> id { return load_scene(find_asset(utf8(name), utf8(dir))); });
    defc(S, "sceneWithURL:options:error:", +[](id, SEL, id url, id, id* error) -> id { if (error) *error = nullptr; return load_scene(utf8(send(url, "path"))); });
    def(S, "rootNode", +[](id self, SEL) -> id { Lock l(g_mu); SceneExt* e = scene(self); if (!e->root) e->root = alloc(class_named("SCNNode")); return e->root; });
    def(S, "background", +[](id self, SEL) -> id { Lock l(g_mu); SceneExt* e = scene(self); if (!e->background) e->background = alloc(class_named("SCNMaterialProperty")); return e->background; });
    def(S, "lightingEnvironment", +[](id self, SEL) -> id { Lock l(g_mu); SceneExt* e = scene(self); if (!e->environment) e->environment = alloc(class_named("SCNMaterialProperty")); return e->environment; });
    PROP(S, SceneExt, bool, "isPaused", "setPaused:", paused);
    PROP(S, SceneExt, double, "fogStartDistance", "setFogStartDistance:", fog_start);
    PROP(S, SceneExt, double, "fogEndDistance", "setFogEndDistance:", fog_end);
}

static void define_actions() {
    Class A = def_class("SCNAction", "NSObject");
#define MAKE(KIND, D, ...) return action([&](Act& a) { a.kind = Act::KIND; a.duration = D; a.p = {__VA_ARGS__}; })
    defc(A, "moveTo:duration:", +[](id, SEL, V3 p, double d) -> id { MAKE(kMoveTo, d, p.x, p.y, p.z); });
    defc(A, "moveBy:duration:", +[](id, SEL, V3 p, double d) -> id { MAKE(kMoveBy, d, p.x, p.y, p.z); });
    defc(A, "moveByX:y:z:duration:", +[](id, SEL, double x, double y, double z, double d) -> id { MAKE(kMoveBy, d, float(x), float(y), float(z)); });
    defc(A, "rotateByX:y:z:duration:", +[](id, SEL, double x, double y, double z, double d) -> id { MAKE(kTurnBy, d, float(x), float(y), float(z)); });
    defc(A, "rotateToX:y:z:duration:", +[](id, SEL, double x, double y, double z, double d) -> id { MAKE(kTurnTo, d, float(x), float(y), float(z)); });
    defc(A, "rotateToX:y:z:duration:shortestUnitArc:", +[](id, SEL, double x, double y, double z, double d, bool s) -> id {
        return action([&](Act& a) { a.kind = Act::kTurnTo; a.duration = d; a.p = {float(x), float(y), float(z), 0}; a.shortest = s; });
    });
    defc(A, "rotateByAngle:aroundAxis:duration:", +[](id, SEL, double angle, V3 x, double d) -> id { MAKE(kTurnAxis, d, x.x, x.y, x.z, float(angle)); });
    defc(A, "scaleTo:duration:", +[](id, SEL, double s, double d) -> id { MAKE(kScaleTo, d, float(s)); });
    defc(A, "scaleBy:duration:", +[](id, SEL, double s, double d) -> id { MAKE(kScaleBy, d, float(s)); });
    defc(A, "fadeInWithDuration:", +[](id, SEL, double d) -> id { MAKE(kFadeTo, d, 1); });
    defc(A, "fadeOutWithDuration:", +[](id, SEL, double d) -> id { MAKE(kFadeTo, d, 0); });
    defc(A, "fadeOpacityTo:duration:", +[](id, SEL, double o, double d) -> id { MAKE(kFadeTo, d, float(o)); });
    defc(A, "fadeOpacityBy:duration:", +[](id, SEL, double o, double d) -> id { MAKE(kFadeBy, d, float(o)); });
    defc(A, "waitForDuration:", +[](id, SEL, double d) -> id { MAKE(kWait, d, 0); });
    defc(A, "hide", +[](id, SEL) -> id { MAKE(kHide, 0, 0); });
    defc(A, "unhide", +[](id, SEL) -> id { MAKE(kShow, 0, 0); });
    defc(A, "removeFromParentNode", +[](id, SEL) -> id { MAKE(kRemove, 0, 0); });
#undef MAKE
    defc(A, "sequence:", +[](id, SEL, id v) -> id { return list_action(Act::kSequence, v); });
    defc(A, "group:", +[](id, SEL, id v) -> id { return list_action(Act::kGroup, v); });
    defc(A, "repeatAction:count:", +[](id, SEL, id x, NSUInteger n) -> id { return action([&](Act& a) { a.kind = Act::kRepeat; a.count = double(n); if (auto c = act(x)) a.children.push_back(std::make_shared<Act>(*c)); }); });
    defc(A, "repeatActionForever:", +[](id, SEL, id x) -> id { return action([&](Act& a) { a.kind = Act::kRepeat; a.count = INFINITY; if (auto c = act(x)) a.children.push_back(std::make_shared<Act>(*c)); }); });
    defc(A, "runBlock:", +[](id, SEL, id b) -> id { return action([&](Act& a) { a.kind = Act::kBlock; a.object = block_copy(b); }); });
    defc(A, "customActionWithDuration:actionBlock:", +[](id, SEL, double d, id b) -> id { return action([&](Act& a) { a.kind = Act::kCustom; a.duration = d; a.object = block_copy(b); }); });
    defc(A, "playAudioSource:waitForCompletion:", +[](id, SEL, id s, bool) -> id { return action([&](Act& a) { a.kind = Act::kAudio; a.object = retain(s); }); });
    def(A, "duration", +[](id self, SEL) -> double { return ext_get<ActExt>(self)->a->length(); });
    def(A, "setDuration:", +[](id self, SEL, double d) { ext_get<ActExt>(self)->a->duration = d; });
    def(A, "setTimingMode:", +[](id self, SEL, long m) { ext_get<ActExt>(self)->a->mode = int(m); });
    def(A, "setSpeed:", +[](id self, SEL, double s) { ext_get<ActExt>(self)->a->speed = s; });

    struct AudioExt : Ext { id url = nullptr; float volume = 1; ~AudioExt() override { release(url); } };
    Class AU = def_class("SCNAudioSource", "NSObject");
    def(AU, "initWithURL:", +[](id self, SEL, id u) -> id { ext_get<AudioExt>(self)->url = retain(u); return self; });
    def(AU, "url", +[](id self, SEL) -> id { return ext_get<AudioExt>(self)->url; });
    def(AU, "volume", +[](id self, SEL) -> float { return ext_get<AudioExt>(self)->volume; });
    def(AU, "setVolume:", +[](id self, SEL, float v) { ext_get<AudioExt>(self)->volume = v; });
    for (const char* s : {"setPositional:", "setLoops:", "setShouldStream:"}) def(AU, s, +[](id, SEL, bool) {});
    for (const char* s : {"setRate:", "setReverbBlend:"}) def(AU, s, +[](id, SEL, float) {});
    def(AU, "load", +[](id, SEL) {});

    Class SA = def_class("SCNAnimation", "CAAnimation");
    defc(SA, "animationWithCAAnimation:", +[](id self, SEL, id ca) -> id {
        id o = alloc(reinterpret_cast<Class>(self));
        if (auto a = anim::of(ca)) ext_get<anim::AnimExt>(o)->a = std::make_shared<anim::Anim>(*a);
        return autorelease(o);
    });
    def(SA, "setAnimationDidStop:", +[](id self, SEL, id b) { auto a = anim::of(self); if (!a) a = ext_get<anim::AnimExt>(self)->a; if (a->did_stop) block_release(a->did_stop); a->did_stop = b ? block_copy(b) : nullptr; });
    def(SA, "setAnimationDidStart:", +[](id self, SEL, id b) { auto a = anim::of(self); if (!a) a = ext_get<anim::AnimExt>(self)->a; if (a->did_start) block_release(a->did_start); a->did_start = b ? block_copy(b) : nullptr; });
    for (auto [s, out] : {std::pair<const char*, bool>{"setBlendInDuration:", false}, {"setBlendOutDuration:", true}})
        def(SA, s, out ? +[](id self, SEL, double d) { ext_get<anim::AnimExt>(self)->a->blend_out = d; } : +[](id self, SEL, double d) { ext_get<anim::AnimExt>(self)->a->blend_in = d; });
#define FIELD(TYPE, GET, SET, NAME)                                                                                 \
    def(SA, GET, +[](id self, SEL) -> TYPE { return static_cast<TYPE>(ext_get<anim::AnimExt>(self)->a->NAME); });  \
    def(SA, SET, +[](id self, SEL, TYPE v) { ext_get<anim::AnimExt>(self)->a->NAME = v; })
    FIELD(double, "startDelay", "setStartDelay:", begin);
    FIELD(double, "repeatCount", "setRepeatCount:", repeat);
    FIELD(bool, "fillsForward", "setFillsForward:", fill_forwards);
    FIELD(bool, "fillsBackward", "setFillsBackward:", fill_backwards);
#undef FIELD
    def(SA, "keyPath", +[](id self, SEL) -> id { return str(ext_get<anim::AnimExt>(self)->a->key_path); });
    def(SA, "setKeyPath:", +[](id self, SEL, id p) { ext_get<anim::AnimExt>(self)->a->key_path = utf8(p); });
    Class PL = def_class("SCNAnimationPlayer", "NSObject");
    defc(PL, "animationPlayerWithAnimation:", +[](id, SEL, id a) -> id { return autorelease(player_for(a)); });
    def(PL, "animation", +[](id self, SEL) -> id { return ext_get<PlayerExt>(self)->animation; });
    PROP(PL, PlayerExt, double, "speed", "setSpeed:", speed);
    PROP(PL, PlayerExt, double, "blendFactor", "setBlendFactor:", weight);
    PROP(PL, PlayerExt, bool, "paused", "setPaused:", paused);
    def(PL, "play", +[](id self, SEL) { Lock l(g_mu); PlayerExt* p = ext_get<PlayerExt>(self); p->clock = 0; p->paused = p->stopped = p->started = p->finished = false; touch(); });
    def(PL, "stop", +[](id self, SEL) { Lock l(g_mu); ext_get<PlayerExt>(self)->stopped = true; touch(); });
    def(PL, "stopWithBlendOutDuration:", +[](id self, SEL, double) { send<void>(self, "stop"); });
    def(PL, "copy", +[](id self, SEL) -> id {
        id o = alloc(class_of(self));
        PlayerExt *a = ext_get<PlayerExt>(self), *b = ext_get<PlayerExt>(o);
        b->a = std::make_shared<anim::Anim>(*a->a); b->animation = retain(a->animation); b->speed = a->speed; b->weight = a->weight; b->paused = a->paused;
        return o;
    });

    Class PS = def_class("SCNParticleSystem", "NSObject");
    animatable<ParticleExt>(PS);
    def(PS, "particleColor", +[](id self, SEL) -> id { return ext_get<ParticleExt>(self)->object["color"]; });
    def(PS, "setParticleColor:", +[](id self, SEL, id c) { set_ref(ext_get<ParticleExt>(self)->object["color"], c); });
    def(PS, "reset", +[](id, SEL) { touch(); });
    def(PS, "copy", +[](id self, SEL) -> id {
        id o = alloc(class_of(self));
        ParticleExt *a = ext_get<ParticleExt>(self), *b = ext_get<ParticleExt>(o);
        b->number = a->number;
        for (auto& p : a->object) b->object[p.first] = retain(p.second);
        return o;
    });
}

static void define_view() {
    Class V = def_class("SCNView", "UIView");
    def(V, "initWithFrame:options:", +[](id self, SEL, CGRect r, id) -> id {
        // not through self: a Swift subclass traps in the initializers it does not implement
        static const IMP super = method_imp("UIView", "initWithFrame:", false);
        return reinterpret_cast<id (*)(id, SEL, CGRect)>(super)(self, sel("initWithFrame:"), r);
    });
    def(V, "scene", +[](id self, SEL) -> id { return views()[self].scene; });
    def(V, "setScene:", +[](id self, SEL, id s) { Lock l(g_mu); set_ref(views()[self].scene, s); set_ref(views()[self].pov, nullptr); });
    def(V, "delegate", +[](id self, SEL) -> id { return views()[self].delegate; });
    def(V, "setDelegate:", +[](id self, SEL, id d) { views()[self].delegate = d; });
    def(V, "pointOfView", +[](id self, SEL) -> id {
        Lock l(g_mu);
        View& v = views()[self];
        if (!v.pov && v.scene) each(send(v.scene, "rootNode"), [&](id n) { if (!v.pov && node(n)->camera) v.pov = retain(n); });
        return v.pov;
    });
    def(V, "setPointOfView:", +[](id self, SEL, id n) { set_ref(views()[self].pov, n); });
    def(V, "isPlaying", +[](id self, SEL) -> bool { return views()[self].playing; });
    def(V, "setPlaying:", +[](id self, SEL, bool p) { views()[self].playing = p; });
    def(V, "play:", +[](id self, SEL, id) { views()[self].playing = true; });
    def(V, "pause:", +[](id self, SEL, id) { views()[self].playing = false; });
    def(V, "antialiasingMode", +[](id self, SEL) -> long { return views()[self].aa; });
    def(V, "setAntialiasingMode:", +[](id self, SEL, long m) { views()[self].aa = m; });
    for (const char* s : {"setAllowsCameraControl:", "setRendersContinuously:", "setAutoenablesDefaultLighting:", "setShowsStatistics:", "setJitteringEnabled:", "setLoops:"})
        def(V, s, +[](id, SEL, bool) {});
    def(V, "setPreferredFramesPerSecond:", +[](id, SEL, long) {});
    def(V, "sceneTime", +[](id, SEL) -> double { return media_time(); });
    def(V, "prepareObjects:withCompletionHandler:", +[](id, SEL, id, id done) {
        id b = done ? block_copy(done) : nullptr;
        post_main([b] { if (b) { reinterpret_cast<void (*)(id, bool)>(block_invoke_ptr(b))(b, true); block_release(b); } });
    });
    def(V, "projectPoint:", +[](id self, SEL, V3 p) -> V3 {
        Lock l(g_mu);
        if (!views()[self].scene) return {};
        const CGRect b = send<CGRect>(self, "bounds");
        const Camera c = view_camera(self);
        const V3 n = point(mul(c.projection, c.view), p);
        return {float((n.x + 1) / 2 * b.size.width), float((1 - n.y) / 2 * b.size.height), (n.z + 1) / 2};
    });
    def(V, "unprojectPoint:", +[](id self, SEL, V3 p) -> V3 { Lock l(g_mu); return views()[self].scene ? unproject(self, p) : V3{}; });
    def(V, "hitTest:options:", +[](id self, SEL, CGPoint p, id options) -> id {
        Lock l(g_mu);
        View& v = views()[self];
        if (!v.scene) return arr({});
        id root = send(v.scene, "rootNode");
        bool hidden = false;
        if (options) for (auto& [k, o] : dict_entries(options)) {
            if (ext_as<NodeExt>(o)) root = o;
            if (utf8(k).find("gnoreHidden") != std::string::npos || utf8(k).find("gnoresHidden") != std::string::npos) hidden = !num_ival(o);
        }
        std::vector<Hit> hits;
        hit(root, unproject(self, {float(p.x), float(p.y), 0}), unproject(self, {float(p.x), float(p.y), 1}), hidden, hits);
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.distance < b.distance; });
        std::vector<id> out;
        for (auto& h : hits) { id o = alloc(class_named("SCNHitTestResult")); ext_get<HitExt>(o)->h = h; retain(h.node); out.push_back(autorelease(o)); }
        return arr(out);
    });
    Class H = def_class("SCNHitTestResult", "NSObject");
    def(H, "node", +[](id self, SEL) -> id { return ext_get<HitExt>(self)->h.node; });
    def(H, "worldCoordinates", +[](id self, SEL) -> V3 { return ext_get<HitExt>(self)->h.world; });
    def(H, "localCoordinates", +[](id self, SEL) -> V3 { return ext_get<HitExt>(self)->h.local; });
    def(H, "localNormal", +[](id self, SEL) -> V3 { return ext_get<HitExt>(self)->h.normal; });
    def(H, "geometryIndex", +[](id self, SEL) -> long { return long(ext_get<HitExt>(self)->h.element); });
    add_dealloc_hook([](id o) {
        auto& m = views();
        if (m.empty()) return;
        auto it = m.find(o);
        if (it == m.end()) return;
        id s = it->second.scene, p = it->second.pov;
        m.erase(it);
        release(s);
        release(p);
    });
}

}  // namespace app::scn

namespace app {
void init_scene() {
    scn::define_node();
    scn::define_geometry();
    scn::define_lights();
    scn::define_actions();
    scn::define_view();
}

bool scene_view_tick(id v, uint64_t* version) {
    auto it = scn::views().find(v);
    if (it == scn::views().end() || !it->second.scene) return false;
    scn::View& w = it->second;
    const double now = now_s();
    if (now - w.last > 0.004) {
        send(w.scene, "rootNode");
        const double dt = w.last > 0 ? std::min(0.1, now - w.last) : 0;
        w.last = now;
        if (w.delegate && responds(w.delegate, sel("renderer:updateAtTime:"))) send<void>(w.delegate, "renderer:updateAtTime:", v, now);
        const bool moving = scn::advance(w.scene, dt);
        if (moving || w.seen != scn::g_version) { w.seen = scn::g_version; ++w.version; }
    }
    *version = w.version;
    return true;
}
const uint8_t* scene_view_pixels(id v, int w, int h) {
    auto it = scn::views().find(v);
    if (it == scn::views().end() || !it->second.scene || w <= 0 || h <= 0) return nullptr;
    scn::Lock l(scn::g_mu);
    double c[4] = {0, 0, 0, 0};
    if (id bg = send(v, "backgroundColor")) color_components(bg, c);
    const float under[4] = {float(c[0]), float(c[1]), float(c[2]), float(c[3])};
    return scn::render(it->second.scene, scn::camera_for(it->second.scene, it->second.pov, double(w) / h), w, h, under);
}
}  // namespace app

// ---- the Swift side of SceneKit ----
namespace app::swift {
using scn::V3;
using scn::V4;
SWIFT_FN("_$sSo10SCNVector3V8SceneKitEyABSf_S2ftcfC", V3, float x, float y, float z) { return {x, y, z}; }
SWIFT_FN("_$sSo10SCNVector3V8SceneKitEyABSi_S2itcfC", V3, long x, long y, long z) { return {float(x), float(y), float(z)}; }
SWIFT_FN("_$sSo10SCNVector3V8SceneKitE19_bridgeToObjectiveCSo7NSValueCyF", id, V3 v) { return retain(value_bytes(&v, sizeof v, "{SCNVector3=fff}")); }
SWIFT_FN("_$sSo10SCNVector4V8SceneKitE19_bridgeToObjectiveCSo7NSValueCyF", id, V4 v) { return retain(value_bytes(&v, sizeof v, "{SCNVector4=ffff}")); }
SWIFT_FN("_$sSo13simd_float4x4a0A0EyABSo0A6_quatfacfC", simd_float4x4, float4 q) { scn::Pose p; p.set_rot({q.x, q.y, q.z, q.w}); return scn::simd(p.matrix()); }
struct Box { V3 lo, hi; };
SWIFT_FN("_$sSo17SCNBoundingVolumeP8SceneKitE11boundingBoxSo10SCNVector3V3min_AF3maxtvg", void, OUT Box* r, Meta, SELF id self) { scn::Lock l(scn::g_mu); *r = {}; scn::bounds_of(self, r->lo, r->hi); }
SWIFT_FN("_$sSo17SCNBoundingVolumeP8SceneKitE11boundingBoxSo10SCNVector3V3min_AF3maxtvs", void, V3 lo, V3 hi, Meta, SELF id self) {
    scn::Lock l(scn::g_mu);
    if (auto* g = ext_as<scn::GeometryExt>(self)) { g->has_bounds = true; g->lo = lo; g->hi = hi; }
}
}  // namespace app::swift
