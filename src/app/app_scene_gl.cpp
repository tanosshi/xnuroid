// Draws a SceneKit scene with OpenGL ES 3 into an offscreen target and hands the pixels to the compositor: physically
// based and Blinn/Phong/Lambert/constant materials, punctual lights, one shadow-casting directional light, image based
// reflections, fog, bloom and exposure. Lighting is linear; the result is sRGB.
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <regex>

#include "app_scene.hpp"

namespace app::scn {
namespace {

// ---- context ----
// The renderer owns a context of its own, so a game's GL state is never touched; the caller's binding is restored.
struct Context {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    bool tried = false;
} g_ctx;
struct Bind {
    EGLContext context = eglGetCurrentContext();
    EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
    EGLDisplay display = eglGetCurrentDisplay();
    bool ok = false;
    Bind() {
        if (!g_ctx.tried) {
            g_ctx.tried = true;
            g_ctx.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
            eglInitialize(g_ctx.display, nullptr, nullptr);
            const EGLint want[] = {EGL_RENDERABLE_TYPE, 0x40 /* ES3 */, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
            EGLConfig config;
            EGLint n = 0;
            if (eglChooseConfig(g_ctx.display, want, &config, 1, &n) && n) {
                const EGLint size[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE}, version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
                g_ctx.surface = eglCreatePbufferSurface(g_ctx.display, config, size);
                g_ctx.context = eglCreateContext(g_ctx.display, config, EGL_NO_CONTEXT, version);
            }
            if (g_ctx.context == EGL_NO_CONTEXT) log("scene: no OpenGL ES 3 context (0x%x)", eglGetError());
        }
        ok = g_ctx.context != EGL_NO_CONTEXT && eglMakeCurrent(g_ctx.display, g_ctx.surface, g_ctx.surface, g_ctx.context);
    }
    ~Bind() {
        if (context != EGL_NO_CONTEXT) eglMakeCurrent(display, draw, read, context);
        else if (ok) eglMakeCurrent(g_ctx.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
};
std::vector<std::array<unsigned, 3>> g_dead_meshes;       // deleted with the context current
struct Texture { GLuint name = 0; int w = 0, h = 0; };
std::map<std::pair<id, bool>, Texture> g_textures;        // by image and colour space; images stay retained

// ---- programs ----
const char* const kVertex = R"(#version 300 es
layout(location=0) in vec3 a_position; layout(location=1) in vec3 a_normal; layout(location=2) in vec2 a_uv;
uniform mat4 u_model, u_view, u_projection, u_shadow; uniform mat3 u_normal;
out vec3 v_world, v_normal, v_view; out vec2 v_uv; out vec4 v_shadow;
void main() {
    vec4 w = u_model * vec4(a_position, 1.0);
    v_world = w.xyz; v_normal = u_normal * a_normal; v_uv = a_uv;
    vec4 e = u_view * w; v_view = e.xyz; v_shadow = u_shadow * w;
    gl_Position = u_projection * e;
})";
const char* const kFragment = R"(#version 300 es
precision highp float; precision highp sampler2DShadow;
in vec3 v_world, v_normal, v_view; in vec2 v_uv; in vec4 v_shadow;
out vec4 o_color;
uniform vec3 u_eye; uniform mat4 u_view;
uniform int u_model_kind, u_textures, u_transparency_mode, u_lights, u_shadow_light;
uniform vec4 u_color[13]; uniform float u_intensity[13]; uniform mat4 u_uv[13];
uniform sampler2D t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11;
uniform float u_opacity, u_shininess, u_fresnel; uniform bool u_reflect_equirect;
uniform int u_light_type[8]; uniform vec3 u_light_color[8], u_light_position[8], u_light_direction[8]; uniform vec4 u_light_range[8]; uniform vec2 u_light_cone[8];
uniform vec3 u_ambient; uniform sampler2DShadow u_shadow_map; uniform float u_shadow_alpha, u_shadow_radius;
uniform sampler2D u_environment; uniform float u_environment_intensity, u_environment_lods;
uniform vec4 u_fog; uniform vec3 u_fog_range;
const float PI = 3.14159265;
vec4 slot(int i, sampler2D s) {
    vec4 c = (u_textures & (1 << i)) != 0 ? texture(s, (u_uv[i] * vec4(v_uv, 0.0, 1.0)).xy) : u_color[i];
    return vec4(c.rgb * u_intensity[i], c.a);
}
vec2 equirect(vec3 d) { return vec2(atan(d.x, -d.z) / (2.0 * PI) + 0.5, acos(clamp(d.y, -1.0, 1.0)) / PI); }
float shadow() {
    vec3 p = v_shadow.xyz / v_shadow.w * 0.5 + 0.5;
    if (any(lessThan(p, vec3(0.0))) || any(greaterThan(p, vec3(1.0)))) return 1.0;
    vec2 texel = u_shadow_radius / vec2(textureSize(u_shadow_map, 0));
    float s = 0.0;
    for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x) s += texture(u_shadow_map, vec3(p.xy + vec2(x, y) * 0.5 * texel, p.z));
    return mix(1.0, s / 25.0, u_shadow_alpha);
}
struct Surface { vec3 position, normal, view; vec4 diffuse; } _surface;
struct Output { vec4 color; } _output;
float pow_(float a, float b) { return pow(a, b); } vec3 pow_(vec3 a, float b) { return pow(a, vec3(b)); }
#define saturate(x) clamp(x, 0.0, 1.0)
void main() {
    vec3 N = normalize(gl_FrontFacing ? v_normal : -v_normal), V = normalize(u_eye - v_world);
    if ((u_textures & 128) != 0) {
        vec2 uv = (u_uv[7] * vec4(v_uv, 0.0, 1.0)).xy;
        vec3 m = texture(t7, uv).xyz * 2.0 - 1.0, px = dFdx(v_world), py = dFdy(v_world); vec2 ux = dFdx(uv), uy = dFdy(uv);
        vec3 T = cross(py, N) * ux.x + cross(N, px) * uy.x, B = cross(py, N) * ux.y + cross(N, px) * uy.y;
        float k = max(dot(T, T), dot(B, B));
        if (k > 0.0) { m.xy *= u_intensity[7]; N = normalize(mat3(T / sqrt(k), B / sqrt(k), N) * vec3(m.x, -m.y, m.z)); }
    }
    vec4 diffuse = slot(0, t0);
    vec4 emission = slot(3, t3), transparent = slot(4, t4);
    vec3 multiply = mix(vec3(1.0), slot(6, t6).rgb / max(u_intensity[6], 1e-4), u_intensity[6]);
    float occlusion = slot(8, t8).r, metal = 0.0, rough = 1.0;
    vec3 specular = slot(2, t2).rgb, F0 = vec3(0.04), albedo = diffuse.rgb;
    bool pbr = u_model_kind == 4;
    if (pbr) { metal = slot(10, t10).r; rough = clamp(slot(11, t11).r, 0.045, 1.0); F0 = mix(F0, albedo, metal); }
    vec3 color = vec3(0.0), shine = vec3(0.0), base = albedo * (1.0 - metal);
    float NV = max(dot(N, V), 1e-4);
    if (u_model_kind == 0) color = albedo;
    else {
        color = base * u_ambient * occlusion;
        for (int i = 0; i < u_lights; ++i) {
            vec3 L = -u_light_direction[i]; float a = 1.0;
            if (u_light_type[i] != 0) {
                vec3 d = u_light_position[i] - v_world; float r = length(d); L = d / max(r, 1e-5);
                if (u_light_range[i].y > 0.0) a = pow(clamp(1.0 - (r - u_light_range[i].x) / max(u_light_range[i].y - u_light_range[i].x, 1e-4), 0.0, 1.0), u_light_range[i].z);
                if (u_light_type[i] == 2) a *= smoothstep(u_light_cone[i].y, u_light_cone[i].x, dot(-L, u_light_direction[i]));
            }
            float NL = max(dot(N, L), 0.0);
            if (NL <= 0.0 || a <= 0.0) continue;
            if (i == u_shadow_light) a *= shadow();
            vec3 light = u_light_color[i] * a * NL, H = normalize(L + V);
            float NH = max(dot(N, H), 0.0), VH = max(dot(V, H), 0.0);
            if (pbr) {
                float al = rough * rough, a2 = al * al, q = NH * NH * (a2 - 1.0) + 1.0;
                float G = 0.5 / max(NL * sqrt(NV * NV * (1.0 - a2) + a2) + NV * sqrt(NL * NL * (1.0 - a2) + a2), 1e-5);
                vec3 F = F0 + (1.0 - F0) * pow(1.0 - VH, 5.0);
                color += base * (1.0 - F) * light;
                shine += min(a2 / (q * q) * G, 64.0) * F * light;
            } else {
                color += base * light;
                if (u_model_kind == 3) shine += specular * light * pow(NH, max(u_shininess * 128.0, 1.0));
                if (u_model_kind == 2) shine += specular * light * pow(max(dot(reflect(-L, N), V), 0.0), max(u_shininess * 128.0, 1.0));
            }
        }
        vec3 R = reflect(-V, N);
        if (pbr && u_environment_intensity > 0.0) {
            vec3 F = F0 + (max(vec3(1.0 - rough), F0) - F0) * pow(1.0 - NV, 5.0);
            vec2 ab = vec2(-1.04, 1.04) * (min(pow(1.0 - rough, 2.0), exp2(-9.28 * NV)) * (1.0 - rough) + 0.0425 - 0.0275 * rough) + vec2(0.0, 0.0);
            vec3 lit = textureLod(u_environment, equirect(N), u_environment_lods - 1.5).rgb, mirror = textureLod(u_environment, equirect(R), rough * (u_environment_lods - 2.0)).rgb;
            color += base * lit * u_environment_intensity * occlusion;
            shine += mirror * F * u_environment_intensity * occlusion;
        }
        if ((u_textures & 32) != 0) {
            vec3 r = (u_view * vec4(R, 0.0)).xyz;
            vec2 uv = u_reflect_equirect ? equirect(R) : r.xy / (2.0 * sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0) * (r.z + 1.0)) + 1e-5) * vec2(1.0, -1.0) + 0.5;
            float f = u_fresnel > 0.0 ? pow(1.0 - NV, u_fresnel) : 1.0;
            shine += texture(t5, uv).rgb * u_intensity[5] * f;
        } else if (!pbr) shine += slot(5, t5).rgb;
        color += slot(9, t9).rgb * albedo;
    }
    color = (color + shine + emission.rgb) * multiply;
    float alpha = diffuse.a * u_opacity;
    if (u_transparency_mode == 1) alpha *= 1.0 - dot(transparent.rgb, vec3(0.2126, 0.7152, 0.0722));
    else alpha *= transparent.a;
    _output.color = vec4(color, alpha);
    _surface.position = v_view; _surface.normal = normalize((u_view * vec4(N, 0.0)).xyz); _surface.view = normalize(-v_view); _surface.diffuse = diffuse;
    //MODIFIER
    if (u_fog_range.y > u_fog_range.x) _output.color.rgb = mix(_output.color.rgb, u_fog.rgb, pow(clamp((-v_view.z - u_fog_range.x) / (u_fog_range.y - u_fog_range.x), 0.0, 1.0), u_fog_range.z));
    o_color = vec4(min(_output.color.rgb, vec3(1000.0)) * _output.color.a, _output.color.a);
})";
const char* const kDepthFragment = "#version 300 es\nprecision mediump float;\nvoid main() {}\n";
const char* const kScreenVertex = R"(#version 300 es
out vec2 v; uniform float u_flip;
void main() { vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0); v = p * 0.5 + 0.5; gl_Position = vec4(p.x, p.y * u_flip, 0.0, 1.0); })";
const char* const kBlur = R"(#version 300 es
precision highp float; in vec2 v; out vec4 o; uniform sampler2D t; uniform vec2 u_step; uniform float u_threshold;
void main() {
    vec3 c = vec3(0.0); float w = 0.0;
    for (int i = -8; i <= 8; ++i) { float k = exp(-float(i * i) / 24.0); vec3 s = texture(t, v + u_step * float(i)).rgb; c += max(s - u_threshold, 0.0) * k; w += k; }
    o = vec4(c / w, 1.0);
})";
const char* const kFinal = R"(#version 300 es
precision highp float; in vec2 v; out vec4 o; uniform sampler2D t, u_bloom; uniform float u_bloom_intensity, u_exposure, u_saturation, u_contrast;
void main() {
    vec4 c = texture(t, v); vec3 x = c.rgb + texture(u_bloom, v).rgb * u_bloom_intensity;
    x *= u_exposure; x = max(mix(vec3(dot(x, vec3(0.2126, 0.7152, 0.0722))), x, u_saturation), 0.0);
    x = mix(x * 12.92, 1.055 * pow(x, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, x));
    x = clamp((x - 0.5) * (1.0 + u_contrast) + 0.5, 0.0, 1.0);
    o = vec4(x, clamp(c.a, 0.0, 1.0));
})";

GLuint compile(GLenum type, const std::string& text) {
    const GLuint s = glCreateShader(type);
    const char* p = text.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char b[700] = {}; glGetShaderInfoLog(s, sizeof b - 1, nullptr, b); log("scene: shader: %s", b); glDeleteShader(s); return 0; }
    return s;
}
struct Program {
    GLuint name = 0;
    std::map<std::string, GLint> at;
    GLint operator[](const char* u) { auto [it, fresh] = at.try_emplace(u, 0); if (fresh) it->second = glGetUniformLocation(name, u); return it->second; }
    bool make(const std::string& v, const std::string& f) {
        const GLuint a = compile(GL_VERTEX_SHADER, v), b = compile(GL_FRAGMENT_SHADER, f);
        if (!a || !b) return false;
        name = glCreateProgram();
        glAttachShader(name, a); glAttachShader(name, b); glLinkProgram(name);
        glDeleteShader(a); glDeleteShader(b);
        GLint ok = 0;
        glGetProgramiv(name, GL_LINK_STATUS, &ok);
        if (!ok) { char e[500] = {}; glGetProgramInfoLog(name, sizeof e - 1, nullptr, e); log("scene: link: %s", e); glDeleteProgram(name); name = 0; }
        return name != 0;
    }
};
// The app's fragment modifiers are Metal; the small subset scenes carry maps onto GLSL token by token.
std::string translate(std::string s) {
    for (auto [from, to] : {std::pair<const char*, const char*>{"\\bfloat([234])\\b", "vec$1"}, {"\\bhalf([234])\\b", "vec$1"}, {"\\bhalf\\b", "float"}, {"\\bpow\\(", "pow_("},
                            {"(^|[^\\w.])(\\d+)(?![\\w.])", "$1$2.0"}})
        s = std::regex_replace(s, std::regex(from), to);
    return s;
}
Program& program(const std::string& modifier) {
    static std::map<std::string, Program> all;
    auto [it, fresh] = all.try_emplace(modifier);
    if (fresh) {
        std::string f = kFragment;
        const std::string mark = "//MODIFIER";
        if (!modifier.empty()) f.replace(f.find(mark), mark.size(), "{\n" + translate(modifier) + "\n}");
        if (!it->second.make(kVertex, f) && !modifier.empty()) it->second = program("");
    }
    return it->second;
}

// ---- resources ----
void upload(Mesh& m) {
    std::vector<uint32_t> all;
    for (auto& e : m.elements) all.insert(all.end(), e.begin(), e.end());
    glGenVertexArrays(1, &m.vao); glGenBuffers(1, &m.vbo); glGenBuffers(1, &m.ibo);
    glBindVertexArray(m.vao);
    glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
    glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(m.vertices.size() * 4), m.vertices.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m.ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(all.size() * 4), all.data(), GL_STATIC_DRAW);
    for (GLuint i = 0; i < 3; ++i) {
        glEnableVertexAttribArray(i);
        glVertexAttribPointer(i, i == 2 ? 2 : 3, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<const void*>(uintptr_t(i * 12)));
    }
}
Texture texture_of(id image, bool linear) {
    auto it = g_textures.find({image, linear});
    if (it != g_textures.end()) return it->second;
    const uint8_t* p = nullptr;
    Texture t;
    if (!uiimage_bitmap(image, &p, &t.w, &t.h) || !p) return {};
    std::vector<uint8_t> straight(p, p + size_t(t.w) * size_t(t.h) * 4);   // undo premultiplication
    for (size_t i = 0; i < straight.size(); i += 4)
        if (const int a = straight[i + 3]; a && a < 255) for (size_t k = 0; k < 3; ++k) straight[i + k] = uint8_t(std::min(255, straight[i + k] * 255 / a));
    glGenTextures(1, &t.name);
    glBindTexture(GL_TEXTURE_2D, t.name);
    glTexImage2D(GL_TEXTURE_2D, 0, linear ? GL_RGBA8 : GL_SRGB8_ALPHA8, t.w, t.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, straight.data());
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    retain(image);
    return g_textures[{image, linear}] = t;
}

struct Target { GLuint fbo = 0, color = 0; int w = 0, h = 0; };
bool target(Target& t, int w, int h, GLenum format) {
    if (t.w == w && t.h == h) { glBindFramebuffer(GL_FRAMEBUFFER, t.fbo); return true; }
    if (t.fbo) { glDeleteFramebuffers(1, &t.fbo); glDeleteTextures(1, &t.color); }
    glGenTextures(1, &t.color);
    glBindTexture(GL_TEXTURE_2D, t.color);
    glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
    for (GLenum p : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER}) glTexParameteri(GL_TEXTURE_2D, p, GL_LINEAR);
    for (GLenum p : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T}) glTexParameteri(GL_TEXTURE_2D, p, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &t.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.color, 0);
    t.w = w; t.h = h;
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}
struct Frame {
    Target resolved, half, blurred, out;
    GLuint fbo = 0, color = 0, depth = 0, shadow_fbo = 0, shadow = 0;
    int w = 0, h = 0;
    GLenum format = GL_RGBA16F;
    std::vector<uint8_t> pixels;
} g_frame;
constexpr int kShadowSize = 2048;
bool prepare(int w, int h) {
    Frame& f = g_frame;
    if (!f.shadow) {
        glGenTextures(1, &f.shadow);
        glBindTexture(GL_TEXTURE_2D, f.shadow);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT24, kShadowSize, kShadowSize);
        for (GLenum p : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER}) glTexParameteri(GL_TEXTURE_2D, p, GL_LINEAR);
        for (GLenum p : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T}) glTexParameteri(GL_TEXTURE_2D, p, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glGenFramebuffers(1, &f.shadow_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, f.shadow_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, f.shadow, 0);
        const GLenum none = GL_NONE;
        glDrawBuffers(1, &none);
    }
    if (f.w == w && f.h == h) return true;
    for (const GLenum format : {GLenum(GL_RGBA16F), GLenum(GL_RGBA8)}) {
        if (f.fbo) { glDeleteFramebuffers(1, &f.fbo); glDeleteRenderbuffers(1, &f.color); glDeleteRenderbuffers(1, &f.depth); }
        GLint samples = 0;
        glGetInternalformativ(GL_RENDERBUFFER, format, GL_SAMPLES, 1, &samples);
        samples = std::min(4, samples);
        glGenFramebuffers(1, &f.fbo); glGenRenderbuffers(1, &f.color); glGenRenderbuffers(1, &f.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, f.color);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, w, h);
        glBindRenderbuffer(GL_RENDERBUFFER, f.depth);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH_COMPONENT24, w, h);
        glBindFramebuffer(GL_FRAMEBUFFER, f.fbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, f.color);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, f.depth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
            f.format = format; f.w = w; f.h = h;
            f.pixels.assign(size_t(w) * size_t(h) * 4, 0);
            log("scene: %dx%d target, %d samples, %s", w, h, samples, format == GL_RGBA16F ? "half float" : "8 bit");
            return true;
        }
    }
    return false;
}

// ---- drawing ----
struct Draw { id node; GeometryExt* geometry; MaterialExt* material; size_t element; M4 model; float opacity, distance; bool clear; long order; };
struct Lamp { LightExt* light; M4 world; bool directional; };

void collect(id n, const M4& parent, float opacity, const Camera& c, std::vector<Draw>& draws, std::vector<Lamp>& lamps) {
    NodeExt* e = node(n);
    if (e->hidden) return;
    opacity *= e->shown.opacity;
    M4 m = mul(parent, e->shown.matrix());
    static const M4 one = M4::identity();
    if (std::memcmp(&e->pivot, &one, sizeof one)) m = mul(m, inverse(e->pivot));
    if (e->light) lamps.push_back({ext_get<LightExt>(e->light), m, false});
    if (e->geometry && opacity > 0.002f) {
        GeometryExt* g = geometry(e->geometry);
        if (g->mesh && !g->mesh->vertices.empty()) {
            if (g->materials.empty()) send(e->geometry, "firstMaterial");
            const V3 at = point(c.view, point(m, (g->mesh->lo + g->mesh->hi) * 0.5f));
            for (size_t i = 0; i < g->mesh->elements.size(); ++i) {
                MaterialExt* x = material(g->materials[i % g->materials.size()]);
                const PropertyExt *d = x->slots[kDiffuse] ? property(x->slots[kDiffuse]) : nullptr, *t = x->slots[kTransparent] ? property(x->slots[kTransparent]) : nullptr;
                const bool clear = opacity < 0.999f || x->transparency < 0.999 || (x->blend != 0 && x->blend != 5) || (d && !d->shown_image && d->shown[3] < 0.999f) ||
                                   (t && (t->shown_image || t->shown[3] < 0.999f || (x->transparency_mode == 1 && t->shown[0] > 0.001f)));
                draws.push_back({n, g, x, i, m, opacity * float(x->transparency), -at.z, clear, e->order});
            }
        }
    }
    for (id k : e->children) collect(k, m, opacity, c, draws, lamps);
}
void issue(const Draw& d) {
    Mesh& m = *d.geometry->mesh;
    if (!m.vao) upload(m);
    glBindVertexArray(m.vao);
    size_t first = 0;
    for (size_t i = 0; i < d.element; ++i) first += m.elements[i].size();
    glDrawElements(GL_TRIANGLES, GLsizei(m.elements[d.element].size()), GL_UNSIGNED_INT, reinterpret_cast<const void*>(first * 4));
}
// An orthographic view along the light that holds what the camera can see, plus whatever stands in front of it.
M4 shadow_matrix(const Lamp& lamp, const std::vector<Draw>& draws, const Camera& c) {
    const V3 z = normalize({lamp.world.m[8], lamp.world.m[9], lamp.world.m[10]}), x = normalize(cross(std::fabs(z.y) > 0.99f ? V3{1, 0, 0} : V3{0, 1, 0}, z)), y = cross(z, x);
    const M4 view = {{x.x, y.x, z.x, 0, x.y, y.y, z.y, 0, x.z, y.z, z.z, 0, 0, 0, 0, 1}};
    V3 lo{INFINITY, INFINITY, INFINITY}, hi{-INFINITY, -INFINITY, -INFINITY};
    auto grow = [&](V3 p) { p = point(view, p); lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)}; hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)}; };
    const M4 back = inverse(mul(c.projection, c.view));
    for (int i = 0; i < 4; ++i) {
        const V3 a = point(back, {i & 1 ? 1.f : -1.f, i & 2 ? 1.f : -1.f, -1}), b = point(back, {i & 1 ? 1.f : -1.f, i & 2 ? 1.f : -1.f, 1});
        grow(a);
        grow(a + (b - a) * std::min(1.f, float(lamp.light->max_shadow) / std::max(1e-3f, length(b - a))));
    }
    V3 slo{INFINITY, INFINITY, INFINITY}, shi{-INFINITY, -INFINITY, -INFINITY};   // what there is to shade
    for (auto& d : draws) for (int i = 0; i < 8; ++i) {
        const Mesh& m = *d.geometry->mesh;
        const V3 p = point(view, point(d.model, {i & 1 ? m.hi.x : m.lo.x, i & 2 ? m.hi.y : m.lo.y, i & 4 ? m.hi.z : m.lo.z}));
        slo = {std::min(slo.x, p.x), std::min(slo.y, p.y), std::min(slo.z, p.z)}; shi = {std::max(shi.x, p.x), std::max(shi.y, p.y), std::max(shi.z, p.z)};
    }
    lo = {std::max(lo.x, slo.x), std::max(lo.y, slo.y), slo.z - 0.1f}; hi = {std::min(hi.x, shi.x), std::min(hi.y, shi.y), shi.z + 0.1f};
    const float w = std::max(1e-3f, hi.x - lo.x), h = std::max(1e-3f, hi.y - lo.y), d = std::max(1e-3f, hi.z - lo.z);
    const M4 p = {{2 / w, 0, 0, 0, 0, 2 / h, 0, 0, 0, 0, -2 / d, 0, -(hi.x + lo.x) / w, -(hi.y + lo.y) / h, (hi.z + lo.z) / d, 1}};
    return mul(p, view);
}
void sampler(const PropertyExt* p) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, p->mirror_s ? GL_MIRRORED_REPEAT : p->repeat_s ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, p->mirror_t ? GL_MIRRORED_REPEAT : p->repeat_t ? GL_REPEAT : GL_CLAMP_TO_EDGE);
}
void screen() { glBindVertexArray(0); glDrawArrays(GL_TRIANGLES, 0, 3); }

}  // namespace

Mesh::~Mesh() { if (vao) { std::lock_guard<std::recursive_mutex> l(g_mu); g_dead_meshes.push_back({vao, vbo, ibo}); } }

const uint8_t* render(id sc, const Camera& c, int w, int h, const float under[4]) {
    SceneExt* s = scene(sc);
    Bind bind;
    if (!bind.ok || !s->root) return nullptr;
    for (auto& d : g_dead_meshes) { glDeleteVertexArrays(1, &d[0]); glDeleteBuffers(2, &d[1]); }
    g_dead_meshes.clear();
    if (!prepare(w, h)) { log("scene: no render target"); return nullptr; }
    Frame& f = g_frame;

    std::vector<Draw> draws;
    std::vector<Lamp> lamps;
    collect(s->root, M4::identity(), 1, c, draws, lamps);
    std::stable_sort(draws.begin(), draws.end(), [](const Draw& a, const Draw& b) {
        if (a.order != b.order) return a.order < b.order;
        if (a.clear != b.clear) return !a.clear;
        return a.clear ? a.distance > b.distance : a.distance < b.distance;
    });

    V3 ambient;
    std::vector<Lamp> lit;
    int caster = -1;
    for (auto& l : lamps) {
        const float k = float(l.light->shown_intensity / 1000);
        if (l.light->type == "ambient") { ambient = ambient + V3{l.light->shown[0], l.light->shown[1], l.light->shown[2]} * k; continue; }
        if (k <= 0 || lit.size() >= 8) continue;
        l.directional = l.light->type == "directional";
        if (l.directional && l.light->casts_shadow && caster < 0) caster = int(lit.size());
        lit.push_back(l);
    }

    // LOADER_SCENE_TRACE=n lists what every nth frame draws.
    static const int every = getenv("LOADER_SCENE_TRACE") ? std::atoi(getenv("LOADER_SCENE_TRACE")) : 0;
    static int traced = 0;
    if (every > 0 && traced++ % every == 0) {
        log("scene: draws %zu, eye %.2f %.2f %.2f, ambient %.3f %.3f %.3f, hdr %d exposure %.2f bloom %.2f environment %d", draws.size(), c.eye.x, c.eye.y, c.eye.z,
            ambient.x, ambient.y, ambient.z, c.settings->hdr, c.settings->exposure, c.settings->bloom, s->environment && property(s->environment)->shown_image ? 1 : 0);
        for (auto& l : lit) log("scene:   light %s k=%.3f colour %.2f %.2f %.2f at %.2f %.2f %.2f shadow %d", l.light->type.c_str(), l.light->shown_intensity / 1000, l.light->shown[0], l.light->shown[1], l.light->shown[2],
                                l.world.m[12], l.world.m[13], l.world.m[14], l.light->casts_shadow);
        for (auto& d : draws) {
            std::string path;
            for (id n = d.node; n; n = node(n)->parent) path = utf8(send(n, "name")) + (path.empty() ? "" : "/") + path;
            const PropertyExt* x = property(slot(d.geometry->materials[d.element % d.geometry->materials.size()], 0));
            log("scene:   %s at %.2f %.2f %.2f scale %.3f opacity %.2f order %ld %s diffuse %.3f %.3f %.3f %.2f x%.2f image %d blend %d mask %d shader %d", path.c_str(), d.model.m[12], d.model.m[13], d.model.m[14],
                std::sqrt(d.model.m[0] * d.model.m[0] + d.model.m[1] * d.model.m[1] + d.model.m[2] * d.model.m[2]), d.opacity, d.order, d.material->model.c_str(),
                x->shown[0], x->shown[1], x->shown[2], x->shown[3], x->shown_intensity, x->shown_image ? 1 : 0, int(d.material->blend), int(d.material->color_mask), d.material->fragment.empty() ? 0 : 1);
            if (traced == 1) {
                std::string slots;
                for (int i = 0; i < 12; ++i) { const PropertyExt* q = property(slot(d.geometry->materials[d.element % d.geometry->materials.size()], i)); char b[96]; std::snprintf(b, sizeof b, " %d:%.2f,%.2f,%.2f,%.2f x%.2f%s", i, q->shown[0], q->shown[1], q->shown[2], q->shown[3], q->shown_intensity, q->shown_image ? " image" : ""); slots += b; }
                log("scene:     material '%s' writes %d reads %d double %d cull %d transparency %.2f mode %d size %.2f..%.2f z %.2f..%.2f%s%s%s", d.material->name.c_str(), d.material->writes_depth, d.material->reads_depth, d.material->double_sided, d.material->cull,
                    d.material->transparency, d.material->transparency_mode, d.geometry->mesh->lo.y, d.geometry->mesh->hi.y, d.geometry->mesh->lo.z, d.geometry->mesh->hi.z, slots.c_str(), d.material->fragment.empty() ? "" : "\n", d.material->fragment.c_str());
            }
        }
    }

    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    M4 shadow = M4::identity();
    if (caster >= 0) {
        static Program depth;
        if (!depth.name) depth.make(kVertex, kDepthFragment);
        shadow = shadow_matrix(lit[size_t(caster)], draws, c);
        glBindFramebuffer(GL_FRAMEBUFFER, f.shadow_fbo);
        glViewport(0, 0, kShadowSize, kShadowSize);
        glClear(GL_DEPTH_BUFFER_BIT);
        glUseProgram(depth.name);
        glDisable(GL_CULL_FACE);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(2.5f, 6);
        glUniformMatrix4fv(depth["u_projection"], 1, GL_FALSE, shadow.m);
        glUniformMatrix4fv(depth["u_view"], 1, GL_FALSE, M4::identity().m);
        for (auto& d : draws) if (node(d.node)->casts_shadow && d.opacity > 0.5f) { glUniformMatrix4fv(depth["u_model"], 1, GL_FALSE, d.model.m); issue(d); }
        glDisable(GL_POLYGON_OFFSET_FILL);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, f.fbo);
    glViewport(0, 0, w, h);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    const PropertyExt* bg = s->background && property(s->background)->contents ? property(s->background) : nullptr;
    const double u[3] = {under[0], under[1], under[2]};
    const V3 back = bg ? V3{bg->shown[0], bg->shown[1], bg->shown[2]} * float(bg->shown_intensity) : to_linear(u) * under[3];
    glClearColor(back.x, back.y, back.z, bg ? bg->shown[3] : under[3]);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    const PropertyExt* env = s->environment && property(s->environment)->shown_image ? property(s->environment) : nullptr;
    const Texture environment = env ? texture_of(env->shown_image, false) : Texture();
    Program* bound = nullptr;
    for (auto& d : draws) {
        const MaterialExt& m = *d.material;
        Program& p = program(m.fragment);
        if (!p.name) return nullptr;
        if (bound != &p) {
            bound = &p;
            glUseProgram(p.name);
            glUniformMatrix4fv(p["u_view"], 1, GL_FALSE, c.view.m);
            glUniformMatrix4fv(p["u_projection"], 1, GL_FALSE, c.projection.m);
            glUniformMatrix4fv(p["u_shadow"], 1, GL_FALSE, shadow.m);
            glUniform3f(p["u_eye"], c.eye.x, c.eye.y, c.eye.z);
            glUniform3f(p["u_ambient"], ambient.x, ambient.y, ambient.z);
            glUniform1i(p["u_lights"], GLint(lit.size()));
            glUniform1i(p["u_shadow_light"], caster);
            for (size_t i = 0; i < lit.size(); ++i) {
                const LightExt& l = *lit[i].light;
                const std::string n = "[" + std::to_string(i) + "]";
                const float k = float(l.shown_intensity / 1000);
                const V3 dir = normalize({-lit[i].world.m[8], -lit[i].world.m[9], -lit[i].world.m[10]});
                glUniform1i(p[("u_light_type" + n).c_str()], lit[i].directional ? 0 : l.type == "spot" ? 2 : 1);
                glUniform3f(p[("u_light_color" + n).c_str()], l.shown[0] * k, l.shown[1] * k, l.shown[2] * k);
                glUniform3f(p[("u_light_position" + n).c_str()], lit[i].world.m[12], lit[i].world.m[13], lit[i].world.m[14]);
                glUniform3f(p[("u_light_direction" + n).c_str()], dir.x, dir.y, dir.z);
                glUniform4f(p[("u_light_range" + n).c_str()], float(l.start), float(l.end), float(l.falloff), 0);
                glUniform2f(p[("u_light_cone" + n).c_str()], float(std::cos(l.inner * M_PI / 360)), float(std::cos(l.outer * M_PI / 360)));
            }
            for (int i = 0; i < 12; ++i) glUniform1i(p[("t" + std::to_string(i)).c_str()], i);
            glUniform1i(p["u_shadow_map"], 12);
            glActiveTexture(GL_TEXTURE12);
            glBindTexture(GL_TEXTURE_2D, f.shadow);
            if (caster >= 0) { glUniform1f(p["u_shadow_alpha"], lit[size_t(caster)].light->shadow_alpha); glUniform1f(p["u_shadow_radius"], std::max(1.f, float(lit[size_t(caster)].light->shadow_radius))); }
            glUniform1i(p["u_environment"], 13);
            glActiveTexture(GL_TEXTURE13);
            glBindTexture(GL_TEXTURE_2D, environment.name);
            glUniform1f(p["u_environment_intensity"], environment.name ? float(env->shown_intensity) : 0);
            glUniform1f(p["u_environment_lods"], environment.name ? std::log2(float(std::max(environment.w, environment.h))) : 1);
            glUniform4f(p["u_fog"], s->fog[0], s->fog[1], s->fog[2], 1);
            glUniform3f(p["u_fog_range"], float(s->fog_start), float(s->fog_end), float(std::max(0.01, s->fog_exponent)));
        }
        int textures = 0;
        for (int i = 0; i < 12; ++i) {
            const std::string n = "[" + std::to_string(i) + "]";
            const PropertyExt* x = property(slot(d.geometry->materials[d.element % d.geometry->materials.size()], i));
            glUniform4fv(p[("u_color" + n).c_str()], 1, x->shown);
            glUniform1f(p[("u_intensity" + n).c_str()], float(x->shown_intensity));
            glUniformMatrix4fv(p[("u_uv" + n).c_str()], 1, GL_FALSE, x->transform.m);
            glActiveTexture(GLenum(GL_TEXTURE0 + i));
            const Texture t = x->shown_image ? texture_of(x->shown_image, x->linear) : Texture();
            glBindTexture(GL_TEXTURE_2D, t.name);
            if (!t.name) continue;
            textures |= 1 << i;
            sampler(x);
            if (i == kReflective) glUniform1i(p["u_reflect_equirect"], t.w == 2 * t.h);
        }
        glUniform1i(p["u_textures"], textures);
        const std::string& k = m.model;
        glUniform1i(p["u_model_kind"], k == "SCNLightingModelConstant" ? 0 : k == "SCNLightingModelLambert" ? 1 : k == "SCNLightingModelPhong" ? 2 : k == "SCNLightingModelPhysicallyBased" ? 4 : 3);
        glUniform1i(p["u_transparency_mode"], m.transparency_mode);
        glUniform1f(p["u_opacity"], d.opacity);
        glUniform1f(p["u_shininess"], float(m.shininess));
        glUniform1f(p["u_fresnel"], float(m.fresnel));
        glUniformMatrix4fv(p["u_model"], 1, GL_FALSE, d.model.m);
        const M4 inv = inverse(d.model);
        const float normal[9] = {inv.m[0], inv.m[4], inv.m[8], inv.m[1], inv.m[5], inv.m[9], inv.m[2], inv.m[6], inv.m[10]};
        glUniformMatrix3fv(p["u_normal"], 1, GL_FALSE, normal);
        m.double_sided ? glDisable(GL_CULL_FACE) : glEnable(GL_CULL_FACE);
        glCullFace(m.cull == 1 ? GL_FRONT : GL_BACK);
        const float det = dot(cross({d.model.m[0], d.model.m[1], d.model.m[2]}, {d.model.m[4], d.model.m[5], d.model.m[6]}), {d.model.m[8], d.model.m[9], d.model.m[10]});
        glFrontFace(det < 0 ? GL_CW : GL_CCW);
        m.reads_depth ? glEnable(GL_DEPTH_TEST) : glDisable(GL_DEPTH_TEST);
        glDepthMask(m.writes_depth);
        glColorMask((m.color_mask & 8) != 0, (m.color_mask & 4) != 0, (m.color_mask & 2) != 0, (m.color_mask & 1) != 0);
        glEnable(GL_BLEND);
        glBlendEquation(m.blend == 2 ? GL_FUNC_REVERSE_SUBTRACT : m.blend == 6 ? GL_MAX : GL_FUNC_ADD);
        switch (m.blend) {                                 // the colour arrives premultiplied
            case 1: case 2: glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE); break;
            case 3: glBlendFuncSeparate(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE); break;
            case 4: glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_COLOR, GL_ZERO, GL_ONE); break;
            case 5: glBlendFunc(GL_ONE, GL_ZERO); break;
            default: glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        }
        issue(d);
    }
    glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_DEPTH_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);

    if (!target(f.resolved, w, h, f.format)) return nullptr;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, f.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f.resolved.fbo);
    glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);

    const CameraExt& k = *c.settings;
    const float bloom = k.hdr ? float(k.bloom) : 0;
    static Program blur, last;
    if (!last.name && (!blur.make(kScreenVertex, kBlur) || !last.make(kScreenVertex, kFinal))) return nullptr;
    glActiveTexture(GL_TEXTURE0);
    if (bloom > 0) {
        const int bw = std::max(1, w / 4), bh = std::max(1, h / 4);
        const float reach = float(k.bloom_radius) / 8;
        glUseProgram(blur.name);
        glUniform1i(blur["t"], 0);
        glUniform1f(blur["u_flip"], 1);
        glViewport(0, 0, bw, bh);
        target(f.half, bw, bh, f.format);
        glBindTexture(GL_TEXTURE_2D, f.resolved.color);
        glUniform2f(blur["u_step"], reach / float(bw), 0); glUniform1f(blur["u_threshold"], float(k.bloom_threshold));
        screen();
        target(f.blurred, bw, bh, f.format);
        glBindTexture(GL_TEXTURE_2D, f.half.color);
        glUniform2f(blur["u_step"], 0, reach / float(bh)); glUniform1f(blur["u_threshold"], 0);
        screen();
    }
    if (!target(f.out, w, h, GL_RGBA8)) return nullptr;
    glViewport(0, 0, w, h);
    glUseProgram(last.name);
    glUniform1i(last["t"], 0); glUniform1i(last["u_bloom"], 1);
    glUniform1f(last["u_flip"], -1);                       // read back top row first
    glUniform1f(last["u_bloom_intensity"], bloom);
    glUniform1f(last["u_exposure"], k.hdr ? std::exp2(float(k.exposure)) : 1);
    glUniform1f(last["u_saturation"], float(k.saturation)); glUniform1f(last["u_contrast"], float(k.contrast));
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, bloom > 0 ? f.blurred.color : 0);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, f.resolved.color);
    screen();
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, f.pixels.data());
    static int frames = 0;
    if (const GLenum e = glGetError(); e || frames++ == 0) log("scene: frame of %zu draws, %zu lights, GL error 0x%x", draws.size(), lit.size(), e);
    return f.pixels.data();
}

}  // namespace app::scn
