// SceneKit's scene graph (app_scene.cpp: objects, .scn archives, actions, animation) and its renderer (app_scene_gl.cpp).
#pragma once
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>

#include "app_animation.hpp"

namespace app::scn {

struct V3 { float x = 0, y = 0, z = 0; };                 // SCNVector3
struct V4 { float x = 0, y = 0, z = 0, w = 0; };          // SCNVector4, SCNQuaternion
struct M4 {                                               // SCNMatrix4: column-major, translation in m[12..14]
    float m[16];
    static M4 identity() { return {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}; }
};
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float length(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 normalize(V3 a) { const float l = length(a); return l > 0 ? a * (1 / l) : a; }
M4 mul(const M4& a, const M4& b);
M4 inverse(const M4& a);
V3 point(const M4& m, V3 p);                              // with perspective divide
V3 direction(const M4& m, V3 d);

struct Pose {
    V3 pos, scale{1, 1, 1}, euler;
    V4 rot{0, 0, 0, 1};
    float opacity = 1;
    M4 matrix() const;
    void set_rot(V4 q);
    void set_euler(V3 e);
    void set_matrix(const M4& m);
};

// One animation attached to an object. SCNAnimationPlayer objects carry it, so the app can pause or retime it.
struct PlayerExt : Ext {
    std::shared_ptr<anim::Anim> a;
    id animation = nullptr;          // the object handed to the callbacks
    double speed = 1, weight = 1, clock = 0;
    bool paused = false, stopped = false, started = false, finished = false;
    ~PlayerExt() override { release(animation); }
};
struct Animated { std::vector<std::pair<std::string, id>> players; ~Animated() { for (auto& p : players) release(p.second); } };

enum Slot { kDiffuse, kAmbient, kSpecular, kEmission, kTransparent, kReflective, kMultiply, kNormal, kOcclusion, kSelfIllumination,
            kMetalness, kRoughness, kDisplacement, kClearCoat, kClearCoatRoughness, kSlots };
extern const char* const kSlotNames[kSlots];

struct PropertyExt : Ext, Animated {
    id contents = nullptr;           // UIColor, NSNumber, UIImage or path
    id image = nullptr;              // what a path resolved to
    double intensity = 1, shown_intensity = 1;
    M4 transform = M4::identity();
    bool repeat_s = false, repeat_t = false, mirror_s = false, mirror_t = false, linear = false;
    float shown[4] = {1, 1, 1, 1};   // colour for this frame, when there is no image
    id shown_image = nullptr;        // borrowed
    ~PropertyExt() override { release(contents); release(image); }
};
struct MaterialExt : Ext, Animated {
    std::string name, model = "SCNLightingModelBlinn", fragment;
    std::array<id, kSlots> slots{};
    int blend = 0, cull = 0, transparency_mode = 0, color_mask = 15;
    bool double_sided = false, writes_depth = true, reads_depth = true;
    double transparency = 1, shininess = 1, fresnel = 0;
    ~MaterialExt() override { for (id s : slots) release(s); }
};
struct Mesh {
    std::vector<float> vertices;     // position, normal, texcoord: 8 floats each
    std::vector<std::vector<uint32_t>> elements;   // triangles; one list per material
    V3 lo, hi;
    unsigned vao = 0, vbo = 0, ibo = 0;
    ~Mesh();
    void bound();
};
struct GeometryExt : Ext, Animated {
    std::string name;
    std::shared_ptr<Mesh> mesh;
    std::vector<id> materials;
    std::map<std::string, double> shape;   // width, height, ... of the parametric classes
    id text = nullptr, font = nullptr;
    bool has_bounds = false;
    V3 lo, hi;
    ~GeometryExt() override { for (id m : materials) release(m); release(text); release(font); }
};
struct LightExt : Ext, Animated {
    std::string name, type = "omni";
    double intensity = 1000, shown_intensity = 1000, temperature = 6500;
    id color = nullptr;
    float rgb[3] = {1, 1, 1}, shown[3] = {1, 1, 1};   // linear
    double start = 0, end = 0, falloff = 2, inner = 0, outer = 45, shadow_radius = 3, max_shadow = 100, bias = 1;
    float shadow_alpha = 1;
    bool casts_shadow = false;
    ~LightExt() override { release(color); }
};
struct CameraExt : Ext, Animated {
    std::string name;
    double fov = 60, near_z = 1, far_z = 100, ortho_scale = 1;
    bool horizontal = false, ortho = false, hdr = false, auto_z = false;
    double exposure = 0, bloom = 0, bloom_threshold = 1, bloom_radius = 4, saturation = 1, contrast = 0, white_point = 1, gray = 0.18;
};
struct ParticleExt : Ext, Animated { std::map<std::string, double> number; std::map<std::string, id> object; ~ParticleExt() override { for (auto& o : object) release(o.second); } };

struct Act;
struct Running { std::string key; std::shared_ptr<Act> act; id completion = nullptr; bool dead = false; };
struct NodeExt : Ext, Animated {
    std::string name;
    Pose model, shown;
    M4 pivot = M4::identity();
    bool hidden = false, casts_shadow = true, paused = false;
    long order = 0, category = 1;
    id geometry = nullptr, light = nullptr, camera = nullptr, parent = nullptr;   // parent: weak
    std::vector<id> children, particles;
    std::vector<std::shared_ptr<Running>> actions;
    ~NodeExt() override;
};
struct SceneExt : Ext {
    id root = nullptr, background = nullptr, environment = nullptr;
    double fog_start = 0, fog_end = 0, fog_exponent = 1;
    float fog[3] = {1, 1, 1};
    bool paused = false;
    ~SceneExt() override { release(root); release(background); release(environment); }
};

inline NodeExt* node(id o) { return ext_get<NodeExt>(o); }
inline SceneExt* scene(id o) { return ext_get<SceneExt>(o); }
inline GeometryExt* geometry(id o) { return ext_get<GeometryExt>(o); }
inline MaterialExt* material(id o) { return ext_get<MaterialExt>(o); }
inline PropertyExt* property(id o) { return ext_get<PropertyExt>(o); }
id slot(id material, int i);                              // borrowed, created with its default on first use

extern std::recursive_mutex g_mu;                         // the scene graphs
M4 world(id n, bool shown);
V3 to_linear(const double rgb[3]);
bool bounds_of(id object, V3& lo, V3& hi);                // a geometry, or a node with its children

struct Camera { M4 view, projection; const CameraExt* settings; V3 eye; float near_z, far_z; };
Camera camera_for(id scene, id point_of_view, double aspect);

// Draws the scene and returns top-down RGBA8 pixels (null when the GPU cannot). background: RGBA under the scene.
const uint8_t* render(id scene, const Camera& camera, int w, int h, const float background[4]);

}  // namespace app::scn

namespace app {
// What app_uikit.cpp's compositor needs of an SCNView: a number that changes with the picture, and the picture.
bool scene_view_tick(id view, uint64_t* version);
const uint8_t* scene_view_pixels(id view, int w, int h);
}
