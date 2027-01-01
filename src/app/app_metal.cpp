// MTLCreateSystemDefaultDevice for apps that ask what the GPU can do. The answers describe the host GPU as OpenGL ES
// reports it; there is no Metal renderer behind this device, so it creates no queues.
#include <EGL/egl.h>

#include <algorithm>

#include "app.hpp"

namespace app {

namespace {

struct Limits {
    std::string name = "OpenGL ES";
    int version = 20, group[3] = {0, 0, 0}, shared = 0, samplers = 16, samples = 1;
    int64_t buffer = 0;
    std::string extensions;
    bool has(const char* e) const { return extensions.find(e) != std::string::npos; }
};
const Limits& limits() {
    static const Limits l = [] {
        Limits out;
        const EGLContext was = eglGetCurrentContext();
        const EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
        EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        eglInitialize(dpy, nullptr, nullptr);
        const EGLint want[] = {EGL_RENDERABLE_TYPE, 0x40, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE}, version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE},
                     tiny[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        EGLConfig config;
        EGLint n = 0;
        if (!eglChooseConfig(dpy, want, &config, 1, &n) || !n) return out;
        EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, version);
        EGLSurface surface = eglCreatePbufferSurface(dpy, config, tiny);
        if (ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, surface, surface, ctx)) {
            auto text = reinterpret_cast<const unsigned char* (*)(unsigned)>(eglGetProcAddress("glGetString"));
            auto integer = reinterpret_cast<void (*)(unsigned, int*)>(eglGetProcAddress("glGetIntegerv"));
            auto indexed = reinterpret_cast<void (*)(unsigned, unsigned, int*)>(eglGetProcAddress("glGetIntegeri_v"));
            auto wide = reinterpret_cast<void (*)(unsigned, int64_t*)>(eglGetProcAddress("glGetInteger64v"));
            if (const unsigned char* s = text(0x1F01)) out.name = reinterpret_cast<const char*>(s);
            if (const unsigned char* s = text(0x1F03)) out.extensions = reinterpret_cast<const char*>(s);
            int major = 2, minor = 0;
            integer(0x821B, &major);
            integer(0x821C, &minor);
            out.version = major * 10 + minor;
            integer(0x8872, &out.samplers);
            integer(0x8D57, &out.samples);
            if (out.version >= 31) {
                for (unsigned i = 0; i < 3; ++i) indexed(0x91BF, i, &out.group[i]);
                integer(0x8262, &out.shared);
                wide(0x90DE, &out.buffer);
            }
        }
        if (was != EGL_NO_CONTEXT) eglMakeCurrent(dpy, draw, read, was);
        else eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surface != EGL_NO_SURFACE) eglDestroySurface(dpy, surface);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
        log("Metal device: %s, OpenGL ES %d.%d", out.name.c_str(), out.version / 10, out.version % 10);
        return out;
    }();
    return l;
}
struct Size3 { NSUInteger width, height, depth; };

id system_device() {
    static id device = alloc(class_named("XNMetalDevice"));
    return retain(device);
}
id all_devices() { return retain(arr({autorelease(system_device())})); }

}  // namespace

void* metal_resolve(const char* name) {
    if (!std::strcmp(name, "MTLCreateSystemDefaultDevice")) return reinterpret_cast<void*>(&system_device);
    if (!std::strcmp(name, "MTLCopyAllDevices")) return reinterpret_cast<void*>(&all_devices);
    return nullptr;
}

void init_metal() {
    Class D = def_class("XNMetalDevice", "NSObject");
    def(D, "name", +[](id, SEL) -> id { return str(limits().name); });
    def(D, "registryID", +[](id, SEL) -> uint64_t { return 1; });
    def(D, "hasUnifiedMemory", +[](id, SEL) -> bool { return true; });
    for (const char* s : {"isLowPower", "isHeadless", "isRemovable", "supportsRaytracing", "supportsFunctionPointers", "supportsDynamicLibraries", "supportsRaytracingFromRender",
                          "supportsPrimitiveMotionBlur", "supportsPullModelInterpolation", "supportsShaderBarycentricCoordinates", "areBarycentricCoordsSupported", "supportsRenderDynamicLibraries",
                          "supportsFunctionPointersFromRender", "areProgrammableSamplePositionsSupported", "isDepth24Stencil8PixelFormatSupported", "supportsQueryTextureLOD"})
        def(D, s, +[](id, SEL) -> bool { return false; });
    def(D, "areRasterOrderGroupsSupported", +[](id, SEL) -> bool { return limits().has("fragment_shader_interlock") || limits().has("GL_EXT_shader_pixel_local_storage"); });
    def(D, "supports32BitFloatFiltering", +[](id, SEL) -> bool { return limits().has("GL_OES_texture_float_linear"); });
    def(D, "supports32BitMSAA", +[](id, SEL) -> bool { return limits().version >= 32; });
    def(D, "supportsBCTextureCompression", +[](id, SEL) -> bool { return limits().has("texture_compression_s3tc") && limits().has("texture_compression_bptc"); });
    // OpenGL ES 3 covers what the first Apple family and the common baseline ask for.
    def(D, "supportsFamily:", +[](id, SEL, long f) -> bool { return limits().version >= 30 && (f == 1001 || f == 3001); });
    def(D, "supportsFeatureSet:", +[](id, SEL, NSUInteger f) -> bool { return limits().version >= 30 && (f == 0 || f == 2 || f == 5 || f == 8 || f == 12); });
    def(D, "supportsTextureSampleCount:", +[](id, SEL, NSUInteger n) -> bool { return n && !(n & (n - 1)) && n <= static_cast<NSUInteger>(std::max(1, limits().samples)); });
    def(D, "supportsVertexAmplificationCount:", +[](id, SEL, NSUInteger n) -> bool { return n == 1; });
    def(D, "readWriteTextureSupport", +[](id, SEL) -> NSUInteger { return limits().version >= 31 ? 1 : 0; });
    def(D, "argumentBuffersSupport", +[](id, SEL) -> NSUInteger { return 0; });
    def(D, "maxArgumentBufferSamplerCount", +[](id, SEL) -> NSUInteger { return static_cast<NSUInteger>(limits().samplers); });
    def(D, "maxThreadgroupMemoryLength", +[](id, SEL) -> NSUInteger { return static_cast<NSUInteger>(limits().shared); });
    def(D, "maxThreadsPerThreadgroup", +[](id, SEL) -> Size3 { const int* g = limits().group; return {NSUInteger(g[0]), NSUInteger(g[1]), NSUInteger(g[2])}; });
    def(D, "maxBufferLength", +[](id, SEL) -> NSUInteger { return static_cast<NSUInteger>(limits().buffer); });
    def(D, "recommendedMaxWorkingSetSize", +[](id, SEL) -> uint64_t { return static_cast<uint64_t>(limits().buffer); });
    def(D, "currentAllocatedSize", +[](id, SEL) -> NSUInteger { return 0; });
    def(D, "sparseTileSizeInBytes", +[](id, SEL) -> NSUInteger { return 0; });
    def(D, "newCommandQueue", +[](id, SEL) -> id { log("Metal: no renderer behind this device; newCommandQueue is nil"); return nullptr; });
}

}  // namespace app
