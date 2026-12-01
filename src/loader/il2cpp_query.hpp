#pragma once
// Managed-state introspection: calls Unity's exported il2cpp API from the loader to ask the game what its managed
// world contains. Everything here uses *static* methods (or reads a boxed value's raw field) because invoking an
// instance method on a value type through il2cpp_runtime_invoke is layout-sensitive.
//
//   LOADER_MANAGED_QUERY=<frame>   report at that tick (default 300): Time.frameCount, Application.isPlaying,
//                                  SceneManager scene list with each scene's name and root-object count, then
//                                  Object.FindObjectsOfType counts for Object, Renderer, Camera, Canvas.
//
// Layouts used: Il2CppObject { Il2CppClass* klass; void* monitor; } then the boxed value at +16; Il2CppString
// { Il2CppObject obj; int32_t length; char16_t chars[]; } so length is at +16 and characters at +20.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <cerrno>
#include <vector>

#include "guest_symtab.hpp"

struct Il2CppApi {
    void* (*domain_get)();
    void** (*domain_get_assemblies)(void*, size_t*);
    void* (*assembly_get_image)(void*);
    void* (*class_from_name)(void*, const char*, const char*);
    void* (*class_get_method_from_name)(void*, const char*, int);
    void* (*runtime_invoke)(void*, void*, void**, void**);
    void* (*class_get_type)(void*);
    void* (*type_get_object)(void*);
    int32_t (*array_length)(void*);
    const char* (*class_get_name)(void*);
    const char* (*class_get_namespace)(void*);
    void* (*class_get_parent)(void*);
    void* (*string_new)(const char*);
    void* (*class_get_methods)(void*, void**);
    void* (*class_get_fields)(void*, void**);
    const char* (*field_get_name)(void*);
    size_t (*field_get_offset)(void*);
    void* (*field_get_type)(void*);
    void* (*object_get_class)(void*);
    const char* (*type_get_name)(void*);
    const char* (*method_get_name)(void*);
    uint32_t (*method_get_param_count)(void*);
    void* (*method_get_param)(void*, uint32_t);
    int (*type_get_type)(void*);
    void* (*thread_attach)(void*);
    void* (*object_new)(void*);
    void (*field_static_set_value)(void*, void*);
    bool ok = false;
};

template <typename T>
static void il2cpp_resolve(T& slot, uint64_t image_base, const char* name) {
    slot = reinterpret_cast<T>(guest_sym_addr(image_base, name));
}

static Il2CppApi il2cpp_api(uint64_t image_base) {
    Il2CppApi api{};
    il2cpp_resolve(api.domain_get, image_base, "il2cpp_domain_get");
    il2cpp_resolve(api.domain_get_assemblies, image_base, "il2cpp_domain_get_assemblies");
    il2cpp_resolve(api.assembly_get_image, image_base, "il2cpp_assembly_get_image");
    il2cpp_resolve(api.class_from_name, image_base, "il2cpp_class_from_name");
    il2cpp_resolve(api.class_get_method_from_name, image_base, "il2cpp_class_get_method_from_name");
    il2cpp_resolve(api.runtime_invoke, image_base, "il2cpp_runtime_invoke");
    il2cpp_resolve(api.class_get_type, image_base, "il2cpp_class_get_type");
    il2cpp_resolve(api.type_get_object, image_base, "il2cpp_type_get_object");
    il2cpp_resolve(api.array_length, image_base, "il2cpp_array_length");
    il2cpp_resolve(api.class_get_name, image_base, "il2cpp_class_get_name");
    il2cpp_resolve(api.class_get_namespace, image_base, "il2cpp_class_get_namespace");
    il2cpp_resolve(api.class_get_parent, image_base, "il2cpp_class_get_parent");
    il2cpp_resolve(api.string_new, image_base, "il2cpp_string_new");
    il2cpp_resolve(api.class_get_methods, image_base, "il2cpp_class_get_methods");
    il2cpp_resolve(api.class_get_fields, image_base, "il2cpp_class_get_fields");
    il2cpp_resolve(api.field_get_name, image_base, "il2cpp_field_get_name");
    il2cpp_resolve(api.field_get_offset, image_base, "il2cpp_field_get_offset");
    il2cpp_resolve(api.field_get_type, image_base, "il2cpp_field_get_type");
    il2cpp_resolve(api.object_get_class, image_base, "il2cpp_object_get_class");
    il2cpp_resolve(api.type_get_name, image_base, "il2cpp_type_get_name");
    il2cpp_resolve(api.method_get_name, image_base, "il2cpp_method_get_name");
    il2cpp_resolve(api.method_get_param_count, image_base, "il2cpp_method_get_param_count");
    il2cpp_resolve(api.method_get_param, image_base, "il2cpp_method_get_param");
    il2cpp_resolve(api.type_get_type, image_base, "il2cpp_type_get_type");
    il2cpp_resolve(api.thread_attach, image_base, "il2cpp_thread_attach");
    il2cpp_resolve(api.object_new, image_base, "il2cpp_object_new");
    il2cpp_resolve(api.field_static_set_value, image_base, "il2cpp_field_static_set_value");
    api.ok = api.domain_get && api.domain_get_assemblies && api.assembly_get_image && api.class_from_name &&
             api.class_get_method_from_name && api.runtime_invoke && api.class_get_type && api.type_get_object &&
             api.array_length;
    return api;
}

static void* il2cpp_class(Il2CppApi& api, const char* ns, const char* name) {
    size_t count = 0;
    void* domain = api.domain_get();
    if (!domain) return nullptr;
    void** assemblies = api.domain_get_assemblies(domain, &count);
    if (!assemblies) return nullptr;
    for (size_t i = 0; i < count; ++i) {
        void* image = api.assembly_get_image(assemblies[i]);
        if (!image) continue;
        if (void* klass = api.class_from_name(image, ns, name)) return klass;
    }
    return nullptr;
}

// True while the game has no save-file provider installed, which is the state boot hangs in on a first run: the boot
// card cannot decide whether a save exists until a provider answers, and the provider is installed by a later boot step.
static bool il2cpp_save_provider_missing(uint64_t image_base, const char* binary_path) {
    if (!guest_symtab_load(binary_path)) return false;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) return false;
    void* helper = il2cpp_class(api, "", "FileHelper");
    void* get_provider = helper ? api.class_get_method_from_name(helper, "get_provider", 0) : nullptr;
    if (!get_provider) return false;
    void* domain = api.domain_get();
    if (api.thread_attach && domain) api.thread_attach(domain);
    void* exc = nullptr;
    return api.runtime_invoke(get_provider, nullptr, nullptr, &exc) == nullptr || exc != nullptr;
}

// JellyCar installs FileHelperProvider_iCloud as its save-file provider during boot. The provider's synchronization
// goes through Apple's CloudKit C library, which does not exist off an Apple device, so get_IsSynchronized stays false
// and AlwaysAround::_maybeSyncCloudProvider retries "not synched! will try again in N" forever: no save is created and
// Menu_SaveSelect cannot start a slot. The provider has its own local-only switch (set_AllowRemoteStorage, the property
// AddLocalOnlyFolder belongs to); turning it off makes the provider behave like an offline device. Returns 1 when the
// provider was found (switch applied or already a local provider) and 0 while boot has not installed it yet.
static bool il2cpp_static_string0(Il2CppApi& api, void* klass, const char* method, std::string& out);

// Text of a managed System.String (header, then length at +0x10 and UTF-16 data at +0x14); non-ASCII becomes '?'.
static std::string il2cpp_managed_string(const void* text) {
    std::string out;
    if (!text) return out;
    const int32_t len = *reinterpret_cast<const int32_t*>(reinterpret_cast<const char*>(text) + 16);
    if (len <= 0 || len > 4096) return out;
    const char16_t* chars = reinterpret_cast<const char16_t*>(reinterpret_cast<const char*>(text) + 20);
    for (int32_t i = 0; i < len; ++i) out += chars[i] < 0x80 ? static_cast<char>(chars[i]) : '?';
    return out;
}

static int il2cpp_disable_cloud_storage(uint64_t image_base, const char* binary_path) {
    static int state = -1;  // -1 unknown, 0 local provider, 1 switch turned off
    if (!guest_symtab_load(binary_path)) return 0;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) return 0;
    void* exc = nullptr;
    void* helper = il2cpp_class(api, "", "FileHelper");
    void* get_provider = helper ? api.class_get_method_from_name(helper, "get_provider", 0) : nullptr;
    if (!get_provider) return 0;
    void* domain = api.domain_get();
    if (api.thread_attach && domain) api.thread_attach(domain);
    void* provider = api.runtime_invoke(get_provider, nullptr, nullptr, &exc);
    if (!provider || exc) return 0;
    void* klass = api.object_get_class ? api.object_get_class(provider) : nullptr;
    const char* name = (klass && api.class_get_name) ? api.class_get_name(klass) : "?";
    if (!klass || std::strcmp(name, "FileHelperProvider_iCloud") != 0) {
        if (state != 0) std::fprintf(stderr, "[MANAGED] save provider is %s; no cloud switch needed\n", name);
        state = 0;
        return 1;
    }
    void* setter = api.class_get_method_from_name(klass, "set_AllowRemoteStorage", 1);
    if (!setter) {
        std::fprintf(stderr, "[MANAGED] %s has no set_AllowRemoteStorage\n", name);
        return 0;
    }
    // Called on a timer, so the switch is set once and the state write below simply repeats: the provider's own sync
    // check can move the state back and every file operation refuses to run while it is not "synchronized".
    static bool switched = false;
    uint8_t off = 0;
    void* args[1] = {&off};
    exc = nullptr;
    if (!switched) {
        api.runtime_invoke(setter, provider, args, &exc);
        switched = true;
    }
    // The provider tracks its synchronization as an enum in one int field: get_IsSynchronized is `field == 3`,
    // get_SynchFailed `field == 2`, get_IsSynchingNow `field == 1`. Nothing on this host can ever advance it (the
    // CloudKit library that would is absent), and _checkSynch only starts a coroutine that waits for it again, so with
    // remote storage already off record the provider as synchronized and let the game use its local files.
    if (getenv("LOADER_NO_FAKE_SYNC") == nullptr) {
        bool written = false;
        for (void* owner = klass; owner && !written; owner = api.class_get_parent ? api.class_get_parent(owner) : nullptr) {
            void* iter = nullptr;
            while (void* field = api.class_get_fields ? api.class_get_fields(owner, &iter) : nullptr) {
                const char* field_name = api.field_get_name ? api.field_get_name(field) : nullptr;
                if (!field_name || !std::strstr(field_name, "ynch")) continue;
                void* field_type = api.field_get_type ? api.field_get_type(field) : nullptr;
                if (field_type && api.type_get_type(field_type) != 0x08) continue;  // IL2CPP_TYPE_I4
                const size_t field_off = api.field_get_offset ? api.field_get_offset(field) : 0;
                if (field_off == 0) continue;
                *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(provider) + field_off) = 3;
                std::fprintf(stderr, "[MANAGED] %s.%s (+0x%zx) = 3 (synchronized)\n", name, field_name, field_off);
                written = true;
                break;
            }
        }
        if (!written) {
            // No named field matched (the state may be declared elsewhere): get_IsSynchronized of this build compares
            // the int at +0x28 with 3, so use that offset.
            *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(provider) + 0x28) = 3;
            std::fprintf(stderr, "[MANAGED] %s sync state (+0x28) = 3 (synchronized, offset from getter)\n", name);
        }
    }
    void* get_sync = api.class_get_method_from_name(klass, "get_IsSynchronized", 0);
    exc = nullptr;
    void* sync = get_sync ? api.runtime_invoke(get_sync, provider, nullptr, &exc) : nullptr;
    // a bool return is boxed: Il2CppObject header (klass, monitor) then the value byte
    const int value = (sync && !exc) ? static_cast<int>(*reinterpret_cast<uint8_t*>(reinterpret_cast<char*>(sync) + 16)) : -1;
    if (state != 1)
        std::fprintf(stderr, "[MANAGED] %s AllowRemoteStorage=false -> IsSynchronized=%d exc=%p\n", name, value, exc);
    if (state != 1) std::fflush(stderr);
    state = 1;
    // Replace it with the game's own filesystem provider. The iCloud provider answers every load with
    // FileResult.NoHandler until CloudKit hands it a file index, so a save that is sitting in Documents is invisible,
    // every slot shows "No save data!", and choosing one starts nothing. FileHelperProvider_Filesystem reads the same
    // Documents folder directly, through the file APIs the host does implement. LOADER_NO_LOCAL_PROVIDER=1 keeps the
    // iCloud provider (with the state set above).
    static bool swapped = false;
    if (!swapped && getenv("LOADER_NO_LOCAL_PROVIDER") == nullptr) {
        void* fs_class = il2cpp_class(api, "", "FileHelperProvider_Filesystem");
        void* set_provider = api.class_get_method_from_name(helper, "set_provider", 1);
        // Best case, and the only one that needs no knowledge of this game at all: the provider the game installed keeps
        // the filesystem provider it already set up (base path resolved, folders created) in one of its own fields —
        // FileHelperProvider_iCloud._localProvider here. Any object field that answers get_basePath with an existing
        // path is that provider, so install it instead of building a lookalike.
        void* reused = nullptr;
        std::string reused_base;
        if (set_provider && api.class_get_fields && api.field_get_offset && api.object_get_class && api.type_get_type) {
            for (void* owner = klass; owner && !reused;
                 owner = api.class_get_parent ? api.class_get_parent(owner) : nullptr) {
                void* iter = nullptr;
                while (void* field = api.class_get_fields(owner, &iter)) {
                    void* field_type = api.field_get_type ? api.field_get_type(field) : nullptr;
                    if (!field_type || api.type_get_type(field_type) != 0x12) continue;  // IL2CPP_TYPE_CLASS
                    // Offset 0 marks a static field: its value does not live at that offset in the instance, and reading
                    // it would hand back the object header (a class pointer) instead of an object.
                    const size_t off = api.field_get_offset(field);
                    if (off == 0) continue;
                    void* candidate = *reinterpret_cast<void**>(reinterpret_cast<char*>(provider) + off);
                    if (!candidate || candidate == provider) continue;
                    void* candidate_class = api.object_get_class(candidate);
                    void* base_getter = candidate_class
                                            ? api.class_get_method_from_name(candidate_class, "get_basePath", 0)
                                            : nullptr;
                    if (!base_getter) continue;
                    void* exc_probe = nullptr;
                    const std::string text =
                        il2cpp_managed_string(api.runtime_invoke(base_getter, candidate, nullptr, &exc_probe));
                    if (text.empty()) continue;
                    reused = candidate;
                    reused_base = text;
                    std::fprintf(stderr, "[MANAGED] %s.%s is the game's own local provider (%s, basePath=\"%s\")\n",
                                 api.class_get_name ? api.class_get_name(owner) : "?",
                                 api.field_get_name ? api.field_get_name(field) : "?",
                                 api.class_get_name ? api.class_get_name(candidate_class) : "?", text.c_str());
                    break;
                }
            }
        }
        if (reused) {
            void* set_args[1] = {reused};
            void* exc_set = nullptr;
            api.runtime_invoke(set_provider, nullptr, set_args, &exc_set);
            bool installed = exc_set == nullptr;
            if (!installed) {
                // Fallback: FileHelper.set_provider is only a static field store plus a write barrier, so store it
                // ourselves when the setter refuses.
                void* provider_field = nullptr;
                if (api.class_get_fields && api.field_get_name) {
                    for (void* owner = helper; owner && !provider_field;
                         owner = api.class_get_parent ? api.class_get_parent(owner) : nullptr) {
                        void* iter = nullptr;
                        while (void* field = api.class_get_fields(owner, &iter)) {
                            const char* field_name = api.field_get_name(field);
                            if (!field_name) continue;
                            const std::string field_text = field_name;
                            if (field_text.find("provider") == std::string::npos) continue;
                            if (api.field_get_type && api.type_get_type &&
                                api.type_get_type(api.field_get_type(field)) != 0x12)
                                continue;
                            provider_field = field;
                            break;
                        }
                    }
                }
                if (provider_field && api.field_static_set_value) {
                    api.field_static_set_value(provider_field, &reused);
                    installed = true;
                }
                std::fprintf(stderr, "[MANAGED] set_provider exc=%p; static field %p\n", exc_set, provider_field);
            }
            std::fprintf(stderr, "[MANAGED] save provider -> reused local provider %p basePath=\"%s\" installed=%d\n",
                         reused, reused_base.c_str(), installed ? 1 : 0);
            // The provider was built before the game had decided where its own folders go, so the folders it only ever
            // reads (level/import/screenshot folders beside the saves) may still be missing: a read of one throws and
            // the caller aborts. Run the provider's own folder setup, the same method the constructed branch calls.
            if (installed) {
                void* reused_class = api.object_get_class ? api.object_get_class(reused) : nullptr;
                void* ensure = reused_class ? api.class_get_method_from_name(reused_class, "_ensureFoldersExist", 0) : nullptr;
                if (ensure) {
                    void* exc_ensure = nullptr;
                    api.runtime_invoke(ensure, reused, nullptr, &exc_ensure);
                    std::fprintf(stderr, "[MANAGED] %s::_ensureFoldersExist() exc=%p\n",
                                 api.class_get_name ? api.class_get_name(reused_class) : "?", exc_ensure);
                }
            }
            std::fflush(stderr);
            swapped = installed;
        } else if (fs_class && set_provider && api.object_new) {
            void* local = api.object_new(fs_class);
            void* ctor = api.class_get_method_from_name(fs_class, ".ctor", 0);
            void* init = api.class_get_method_from_name(fs_class, "Initialize", 0);
            void* ensure = api.class_get_method_from_name(fs_class, "_ensureFoldersExist", 0);
            void* exc_ctor = nullptr, *exc_init = nullptr, *exc_set = nullptr, *exc_ensure = nullptr;
            if (local && ctor) api.runtime_invoke(ctor, local, nullptr, &exc_ctor);
            if (local) {
                // Install it first and only then let it initialise: the provider works out its base path from the helper
                // it is registered with, so an Initialize() that runs before set_provider leaves basePath null and every
                // LoadFile dies in Path.Combine(basePath, name) — which is what kept Menu_SaveSelect on "Loading data"
                // forever with an ArgumentNullException (path1) behind it. _ensureFoldersExist is the provider's own
                // folder setup; skipping it leaves directories the game only ever reads missing, and the read throws.
                void* set_args[1] = {local};
                api.runtime_invoke(set_provider, nullptr, set_args, &exc_set);
                if (init) api.runtime_invoke(init, local, nullptr, &exc_init);
                if (ensure) api.runtime_invoke(ensure, local, nullptr, &exc_ensure);
                void* get_base = api.class_get_method_from_name(fs_class, "get_basePath", 0);
                void* exc_base = nullptr;
                void* base = get_base ? api.runtime_invoke(get_base, local, nullptr, &exc_base) : nullptr;
                std::string base_text = il2cpp_managed_string(base);
                // The property is a plain backing field; its offset lets both fallbacks below store a value.
                size_t dest = 0;
                if (api.class_get_fields && api.field_get_name && api.field_get_offset) {
                    for (void* owner = fs_class; owner && !dest; owner = api.class_get_parent ? api.class_get_parent(owner) : nullptr) {
                        void* iter = nullptr;
                        while (void* field = api.class_get_fields(owner, &iter)) {
                            const char* field_name = api.field_get_name(field);
                            void* field_type = api.field_get_type ? api.field_get_type(field) : nullptr;
                            if (!field_name || !std::strstr(field_name, "asePath")) continue;
                            if (!field_type || api.type_get_type(field_type) != 0x0E) continue;
                            dest = api.field_get_offset(field);
                            break;
                        }
                    }
                }
                // Generic fallback for the base path: the provider the game installed itself already resolved one, so
                // copy whichever of its string fields names an existing directory. No path or folder name is assumed.
                if (base_text.empty() && dest) {
                    {
                        for (void* owner = klass; owner && base_text.empty();
                             owner = api.class_get_parent ? api.class_get_parent(owner) : nullptr) {
                            void* iter = nullptr;
                            while (void* field = api.class_get_fields(owner, &iter)) {
                                void* field_type = api.field_get_type ? api.field_get_type(field) : nullptr;
                                if (!field_type || api.type_get_type(field_type) != 0x0E) continue;
                                void* value = *reinterpret_cast<void**>(reinterpret_cast<char*>(provider) +
                                                                        api.field_get_offset(field));
                                std::string text = il2cpp_managed_string(value);
                                struct stat st;
                                if (text.empty() || text[0] != '/' || ::stat(text.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
                                    continue;
                                *reinterpret_cast<void**>(reinterpret_cast<char*>(local) + dest) = value;
                                base = value;
                                base_text = text;
                                break;
                            }
                        }
                    }
                }
                // Last resort: the app's own data directory. Existing directories only, so the provider never ends up
                // rooted at a path that does not exist.
                if (base_text.empty() && dest && api.string_new) {
                    void* app = il2cpp_class(api, "UnityEngine", "Application");
                    std::string root;
                    struct stat st;
                    if (il2cpp_static_string0(api, app, "get_persistentDataPath", root) && !root.empty() &&
                        ::stat(root.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                        void* text = api.string_new(root.c_str());
                        if (text) {
                            *reinterpret_cast<void**>(reinterpret_cast<char*>(local) + dest) = text;
                            base = text;
                            base_text = root;
                        }
                    }
                }
                std::fprintf(stderr,
                             "[MANAGED] save provider -> %s %p ctor_exc=%p init_exc=%p set_exc=%p ensure_exc=%p "
                             "basePath=\"%s\" exc=%p\n",
                             api.class_get_name ? api.class_get_name(fs_class) : "?", local, exc_ctor, exc_init,
                             exc_set, exc_ensure, base_text.c_str(), exc_base);
                if (getenv("LOADER_FIELD_DUMP")) {
                    for (void* cls : {fs_class, klass}) {
                        for (void* owner = cls; owner; owner = api.class_get_parent ? api.class_get_parent(owner) : nullptr) {
                            const char* owner_name = api.class_get_name ? api.class_get_name(owner) : "?";
                            void* instance = cls == klass ? provider : local;
                            void* iter = nullptr;
                            while (void* field = api.class_get_fields(owner, &iter)) {
                                void* field_type = api.field_get_type ? api.field_get_type(field) : nullptr;
                                const int type = field_type && api.type_get_type ? api.type_get_type(field_type) : -1;
                                const size_t off = api.field_get_offset(field);
                                const void* value = *reinterpret_cast<void**>(reinterpret_cast<char*>(instance) + off);
                                if (type == 0x0E)
                                    std::fprintf(stderr, "[MANAGED]   %s.%s string=\"%s\"\n", owner_name,
                                                 api.field_get_name(field), il2cpp_managed_string(value).c_str());
                                else
                                    std::fprintf(stderr, "[MANAGED]   %s.%s type=%d off=0x%zx value=%p\n", owner_name,
                                                 api.field_get_name(field), type, off, value);
                            }
                        }
                    }
                    std::fflush(stderr);
                }
                std::fflush(stderr);
                swapped = true;
            }
        } else if (state == 1) {
            std::fprintf(stderr, "[MANAGED] no filesystem save provider available\n");
        }
    }
    return 1;
}

// Invokes a static method taking no arguments and returns its boxed int32 value.
static bool il2cpp_static_int(Il2CppApi& api, void* klass, const char* method, int* out) {
    if (!klass) return false;
    void* mi = api.class_get_method_from_name(klass, method, 0);
    if (!mi) return false;
    void* exc = nullptr;
    void* ret = api.runtime_invoke(mi, nullptr, nullptr, &exc);
    if (exc || !ret) return false;
    *out = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(ret) + 16);
    return true;
}

static bool il2cpp_static_int_arg(Il2CppApi& api, void* klass, const char* method, int arg, int* out) {
    if (!klass) return false;
    void* mi = api.class_get_method_from_name(klass, method, 1);
    if (!mi) return false;
    void* args[1] = {&arg};
    void* exc = nullptr;
    void* ret = api.runtime_invoke(mi, nullptr, args, &exc);
    if (exc || !ret) return false;
    *out = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(ret) + 16);
    return true;
}

static bool il2cpp_static_float(Il2CppApi& api, void* klass, const char* method, float* out) {
    if (!klass) return false;
    void* mi = api.class_get_method_from_name(klass, method, 0);
    if (!mi) return false;
    void* exc = nullptr;
    void* ret = api.runtime_invoke(mi, nullptr, nullptr, &exc);
    if (exc || !ret) return false;
    *out = *reinterpret_cast<float*>(reinterpret_cast<char*>(ret) + 16);
    return true;
}

// Instance getters on reference types (safe: no value-type unboxing involved).
static void* il2cpp_get_method(Il2CppApi& api, void* klass, const char* name) {
    return klass ? api.class_get_method_from_name(klass, name, 0) : nullptr;
}

static bool il2cpp_get_number(Il2CppApi& api, void* obj, void* klass, const char* name, double* out) {
    void* mi = il2cpp_get_method(api, klass, name);
    if (!mi || !obj) return false;
    void* exc = nullptr;
    void* ret = api.runtime_invoke(mi, obj, nullptr, &exc);
    if (exc || !ret) return false;
    *out = *reinterpret_cast<double*>(reinterpret_cast<char*>(ret) + 16);
    return true;
}

static bool il2cpp_get_int(Il2CppApi& api, void* obj, void* klass, const char* name, long long* out) {
    void* mi = il2cpp_get_method(api, klass, name);
    if (!mi || !obj) return false;
    void* exc = nullptr;
    void* ret = api.runtime_invoke(mi, obj, nullptr, &exc);
    if (exc || !ret) return false;
    *out = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(ret) + 16);
    return true;
}

// Static method taking an int and returning a string; prints through `out`.
static bool il2cpp_static_string(Il2CppApi& api, void* klass, const char* method, int arg, std::string& out) {
    if (!klass) return false;
    void* mi = api.class_get_method_from_name(klass, method, 1);
    if (!mi) return false;
    void* args[1] = {&arg};
    void* exc = nullptr;
    void* ret = api.runtime_invoke(mi, nullptr, args, &exc);
    if (exc || !ret) return false;
    const int32_t len = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(ret) + 16);
    if (len < 0 || len > 4096) return false;
    const char16_t* chars = reinterpret_cast<const char16_t*>(reinterpret_cast<char*>(ret) + 20);
    out.assign(len, ' ');
    for (int32_t i = 0; i < len; ++i) out[i] = chars[i] < 0x80 ? static_cast<char>(chars[i]) : '?';
    return true;
}

// Static int returning a boxed result through one `Type` argument (Object.FindObjectsOfType).
static bool il2cpp_find_count(Il2CppApi& api, void* klass, const char* type_ns, const char* type_name, int* out) {
    void* target = il2cpp_class(api, type_ns, type_name);
    if (!target || !klass) return false;
    void* mi = api.class_get_method_from_name(klass, "FindObjectsOfType", 1);
    if (!mi) return false;
    void* type_obj = api.type_get_object(api.class_get_type(target));
    if (!type_obj) return false;
    void* args[1] = {type_obj};
    void* exc = nullptr;
    void* ret = api.runtime_invoke(mi, nullptr, args, &exc);
    if (exc || !ret) return false;
    *out = api.array_length(ret);
    return true;
}

// Il2CppArray is { Il2CppObject obj; Il2CppArrayBounds* bounds; il2cpp_array_size_t max_length; void* vector[]; }
// so elements start at +32 and the length is readable at +24.
static void* il2cpp_array_at(void* array, int index) {
    if (!array) return nullptr;
    const int32_t max_length = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(array) + 24);
    if (index < 0 || index >= max_length) return nullptr;
    return reinterpret_cast<void**>(reinterpret_cast<char*>(array) + 32)[index];
}

// "Namespace.Type" of a live object, from the class pointer in its object header.
static std::string il2cpp_object_class_name(Il2CppApi& api, void* obj) {
    if (!obj) return "?";
    void* klass = *reinterpret_cast<void**>(obj);
    if (!klass) return "?";
    const char* name = api.class_get_name ? api.class_get_name(klass) : nullptr;
    const char* ns = api.class_get_namespace ? api.class_get_namespace(klass) : nullptr;
    std::string out = ns && *ns ? std::string(ns) + "." : "";
    out += name ? name : "?";
    return out;
}

// Field-by-field dump of one live object: names, offsets and values, with strings decoded. Reads each field at the
// offset the guest's own metadata reports, so it stays layout-correct across builds.
static void il2cpp_inspect_fields(Il2CppApi& api, void* obj, const char* label) {
    if (!obj || !api.class_get_fields || !api.field_get_name || !api.field_get_offset) return;
    void* klass = api.object_get_class(obj);
    std::fprintf(stderr, "[MANAGED]   %s fields:\n", label);
    void* iter = nullptr;
    while (void* field = api.class_get_fields(klass, &iter)) {
        const char* name = api.field_get_name(field);
        const size_t offset = api.field_get_offset(field);
        void* type = api.field_get_type(field);
        const int type_code = (type && api.type_get_type) ? api.type_get_type(type) : -1;
        const char* value = reinterpret_cast<const char*>(obj) + offset;
        if (type_code == 0x0e && api.type_get_name) {                 // IL2CPP_TYPE_STRING
            const uint64_t str = *reinterpret_cast<const uint64_t*>(value);
            if (str) {
                const int32_t len = *reinterpret_cast<const int32_t*>(str + 16);
                std::string text;
                const char16_t* chars = reinterpret_cast<const char16_t*>(str + 20);
                for (int32_t c = 0; c < len && c < 96; ++c) text += chars[c] < 0x80 ? static_cast<char>(chars[c]) : '?';
                std::fprintf(stderr, "[MANAGED]     %-28s \"%s\"\n", name, text.c_str());
            } else {
                std::fprintf(stderr, "[MANAGED]     %-28s (null)\n", name);
            }
        } else if (type_code == 0x08 || type_code == 0x09 || type_code == 0x0c) {   // I4, U4, R4
            std::fprintf(stderr, "[MANAGED]     %-28s %d / %g\n", name,
                         *reinterpret_cast<const int32_t*>(value), static_cast<double>(*reinterpret_cast<const float*>(value)));
        } else if (type_code == 0x02) {                               // BOOLEAN
            std::fprintf(stderr, "[MANAGED]     %-28s %d\n", name,
                         *reinterpret_cast<const uint8_t*>(value) ? 1 : 0);
        } else if (type_code == 0x0a || type_code == 0x0b) {          // I8, U8
            std::fprintf(stderr, "[MANAGED]     %-28s %lld\n", name,
                         static_cast<long long>(*reinterpret_cast<const int64_t*>(value)));
        } else {
            std::fprintf(stderr, "[MANAGED]     %-28s ref %p (type 0x%x)\n", name,
                         *reinterpret_cast<void* const*>(value), type_code);
        }
    }
}

// LOADER_TRACE_HIT="<Type>::<Method>[,<Type>::<Method>...]" overwrites the first instruction of each method with
// `udf #0`. The first instruction fetched from a patched method raises SIGILL, whose dump carries the faulting PC, so
// one run shows whether (and which) of a set of methods is ever reached. Diagnostic only: it stops the process.
static void il2cpp_trace_hits(uint64_t image_base, const char* binary_path, const char* spec) {
    if (!guest_symtab_load(binary_path)) return;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok || !spec) return;
    const std::string list = spec;
    size_t start = 0;
    while (start <= list.size()) {
        const size_t comma = list.find(',', start);
        const std::string item = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const size_t sep = item.find("::");
        if (sep != std::string::npos) {
            const std::string type_name = item.substr(0, sep);
            const std::string method = item.substr(sep + 2);
            const size_t dot = type_name.find_last_of('.');
            const std::string ns = dot == std::string::npos ? std::string() : type_name.substr(0, dot);
            const std::string name = dot == std::string::npos ? type_name : type_name.substr(dot + 1);
            void* klass = il2cpp_class(api, ns.c_str(), name.c_str());
            void* mi = klass ? api.class_get_method_from_name(klass, method.c_str(), 0) : nullptr;
            void* code = mi ? *reinterpret_cast<void**>(mi) : nullptr;
            if (!code && mi) code = *reinterpret_cast<void**>(reinterpret_cast<char*>(mi) + 8);
            if (!code) {
                std::fprintf(stderr, "[TRACE-HIT] %s not found (klass=%p mi=%p slots=%p,%p,%p)\n", item.c_str(), klass,
                             mi, mi ? *reinterpret_cast<void**>(mi) : nullptr,
                             mi ? *reinterpret_cast<void**>(reinterpret_cast<char*>(mi) + 8) : nullptr,
                             mi ? *reinterpret_cast<void**>(reinterpret_cast<char*>(mi) + 16) : nullptr);
            } else {
                const uintptr_t page = reinterpret_cast<uintptr_t>(code) & ~static_cast<uintptr_t>(4095);
                mprotect(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_WRITE | PROT_EXEC);
                *reinterpret_cast<uint32_t*>(code) = 0x00000000u;   // udf #0
                __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code) + 4);
                std::fprintf(stderr, "[TRACE-HIT] patched %s at %p\n", item.c_str(), code);
            }
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    std::fflush(stderr);
}

// LOADER_SAVE_PROBE=<frame>: ask the game's own FileHelper whether some candidate save paths exist, so a "DoesNotExist"
// log line can be traced to the path the game looks for rather than guessed at.
static void il2cpp_save_probe(uint64_t image_base, const char* binary_path) {
    if (!guest_symtab_load(binary_path)) return;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) return;
    void* helper = il2cpp_class(api, "", "FileHelper");
    void* exists = helper ? api.class_get_method_from_name(helper, "FileExists", 1) : nullptr;
    void* get_provider = helper ? api.class_get_method_from_name(helper, "get_provider", 0) : nullptr;
    void* domain = api.domain_get();
    if (api.thread_attach && domain) api.thread_attach(domain);
    void* exc = nullptr;
    void* provider = get_provider ? api.runtime_invoke(get_provider, nullptr, nullptr, &exc) : nullptr;
    void* klass = provider && api.object_get_class ? api.object_get_class(provider) : nullptr;
    void* get_base = klass ? api.class_get_method_from_name(klass, "get_basePath", 0) : nullptr;
    exc = nullptr;
    void* base = get_base ? api.runtime_invoke(get_base, provider, nullptr, &exc) : nullptr;
    std::fprintf(stderr, "[PROBE] provider=%s basePath=\"%s\"\n",
                 klass && api.class_get_name ? api.class_get_name(klass) : "?",
                 il2cpp_managed_string(base).c_str());
    const std::string abs_path = il2cpp_managed_string(base) + "/save1/save.dat";
    for (const std::string& name : {std::string("GameData/save1/save.dat"), std::string("save1/save.dat"),
                                    std::string("save.dat"), std::string("save1"), abs_path}) {
        void* arg = api.string_new ? api.string_new(name.c_str()) : nullptr;
        void* args[1] = {arg};
        void* reason = nullptr;
        void* ret = exists ? api.runtime_invoke(exists, nullptr, args, &reason) : nullptr;
        const bool boxed = ret && !reason && *reinterpret_cast<uint8_t*>(reinterpret_cast<char*>(ret) + 16) != 0;
        std::fprintf(stderr, "[PROBE] FileExists(\"%s\") = %d exc=%p\n", name.c_str(), boxed ? 1 : 0, reason);
    }
    std::fflush(stderr);
}

// Value of a parameterless static method returning a managed string, e.g. Application.get_persistentDataPath.
static bool il2cpp_static_string0(Il2CppApi& api, void* klass, const char* method, std::string& out) {
    void* mi = klass && api.class_get_method_from_name ? api.class_get_method_from_name(klass, method, 0) : nullptr;
    if (!mi) return false;
    void* exc = nullptr;
    void* ret = api.runtime_invoke(mi, nullptr, nullptr, &exc);
    if (exc || !ret) return false;
    out += il2cpp_managed_string(ret);
    return true;
}

// LOADER_MANAGED_STATIC="<Namespace.Type>::<StaticMethod>" prints one parameterless static result.
static void il2cpp_static_report(uint64_t image_base, const char* binary_path, const char* spec) {
    if (!guest_symtab_load(binary_path)) return;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) return;
    const std::string full = spec ? spec : "";
    const size_t sep = full.find("::");
    if (sep == std::string::npos) return;
    const std::string type_name = full.substr(0, sep);
    const std::string method = full.substr(sep + 2);
    const size_t dot = type_name.find_last_of('.');
    const std::string ns = dot == std::string::npos ? std::string() : type_name.substr(0, dot);
    const std::string name = dot == std::string::npos ? type_name : type_name.substr(dot + 1);
    void* klass = il2cpp_class(api, ns.c_str(), name.c_str());
    std::string value;
    if (klass && il2cpp_static_string0(api, klass, method.c_str(), value))
        std::fprintf(stderr, "[MANAGED] %s::%s() = \"%s\"\n", type_name.c_str(), method.c_str(), value.c_str());
    else
        std::fprintf(stderr, "[MANAGED] %s::%s() unavailable\n", type_name.c_str(), method.c_str());
    std::fflush(stderr);
}

// LOADER_MANAGED_STATIC="<Namespace.Type>::<StaticMethod>" prints one parameterless static result.

// Active scene name through the guest's own SceneManager::GetSceneAt + Scene::GetNameInternal.
static std::string il2cpp_active_scene(Il2CppApi& api) {
    void* scene_manager = il2cpp_class(api, "UnityEngine.SceneManagement", "SceneManager");
    void* scene_class = il2cpp_class(api, "UnityEngine.SceneManagement", "Scene");
    if (!scene_manager || !scene_class) return std::string();
    int count = -1;
    if (!il2cpp_static_int(api, scene_manager, "get_sceneCount", &count) || count <= 0) return std::string();
    void* get_at = api.class_get_method_from_name(scene_manager, "GetSceneAt", 1);
    if (!get_at) return std::string();
    int index = 0;
    void* args[1] = {&index};
    void* exc = nullptr;
    void* boxed = api.runtime_invoke(get_at, nullptr, args, &exc);
    if (exc || !boxed) return std::string();
    const int handle = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(boxed) + 16);
    std::string name;
    il2cpp_static_string(api, scene_class, "GetNameInternal", handle, name);
    return name;
}

// 1 = a VideoPlayer exists and is neither prepared nor playing (the host has no video backend, so it never will be),
// 0 = nothing to do, -1 = introspection unavailable.
static int il2cpp_video_state(Il2CppApi& api) {
    void* video_class = il2cpp_class(api, "UnityEngine.Video", "VideoPlayer");
    void* object_class = il2cpp_class(api, "UnityEngine", "Object");
    if (!video_class || !object_class) return -1;
    void* mi = api.class_get_method_from_name(object_class, "FindObjectsOfType", 1);
    void* type_obj = api.type_get_object(api.class_get_type(video_class));
    if (!mi || !type_obj) return -1;
    void* args[1] = {type_obj};
    void* exc = nullptr;
    void* arr = api.runtime_invoke(mi, nullptr, args, &exc);
    if (exc || !arr) return -1;
    if (api.array_length(arr) <= 0) return 0;
    void* player = il2cpp_array_at(arr, 0);
    long long prepared = -1, playing = -1;
    il2cpp_get_int(api, player, video_class, "get_isPrepared", &prepared);
    il2cpp_get_int(api, player, video_class, "get_isPlaying", &playing);
    return (prepared == 1 || playing == 1) ? 0 : 1;
}

static void* il2cpp_find_load_scene(Il2CppApi& api, void* scene_manager, int first_param_type);

// Invoke a parameterless method on the first live instance of a managed type. Used for the splash video completion
// callback, which is what the player's own startup sequence waits on when the host cannot play the video.
static bool il2cpp_invoke_first(uint64_t image_base, const char* binary_path, const char* full_type, const char* method) {
    if (!guest_symtab_load(binary_path)) return false;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) return false;
    const std::string qualified = full_type ? full_type : "";
    const size_t dot = qualified.find_last_of('.');
    const std::string ns = dot == std::string::npos ? std::string() : qualified.substr(0, dot);
    const std::string name = dot == std::string::npos ? qualified : qualified.substr(dot + 1);
    void* klass = il2cpp_class(api, ns.c_str(), name.c_str());
    void* object_class = il2cpp_class(api, "UnityEngine", "Object");
    if (!klass || !object_class) return false;
    void* find = api.class_get_method_from_name(object_class, "FindObjectsOfType", 1);
    void* type_obj = api.type_get_object(api.class_get_type(klass));
    void* exc = nullptr;
    void* arr = (find && type_obj) ? api.runtime_invoke(find, nullptr, (void*[]){type_obj}, &exc) : nullptr;
    if (!arr || exc || api.array_length(arr) == 0) return false;
    void* target = il2cpp_array_at(arr, 0);
    void* mi = api.class_get_method_from_name(klass, method, 0);
    void* args[1] = {nullptr};
    void** argv = nullptr;
    if (!mi) {
        // Video callbacks arrive as `OnVideoCompleted(VideoPlayer source)`, so pass the scene's player when the
        // parameterless overload does not exist.
        mi = api.class_get_method_from_name(klass, method, 1);
        if (!mi) {
            std::fprintf(stderr, "[MANAGED] %s has no %s overload\n", qualified.c_str(), method);
            return false;
        }
        void* video_class = il2cpp_class(api, "UnityEngine.Video", "VideoPlayer");
        if (video_class) {
            void* video_type = api.type_get_object(api.class_get_type(video_class));
            void* exc2 = nullptr;
            void* videos = video_type ? api.runtime_invoke(find, nullptr, (void*[]){video_type}, &exc2) : nullptr;
            if (videos && !exc2 && api.array_length(videos) > 0) args[0] = il2cpp_array_at(videos, 0);
        }
        argv = args;
    }
    void* domain = api.domain_get();
    if (api.thread_attach && domain) api.thread_attach(domain);
    void* ret = api.runtime_invoke(mi, target, argv, &exc);
    std::fprintf(stderr, "[MANAGED] %s::%s() on %p -> %p exc=%p\n", qualified.c_str(), method, target, ret, exc);
    std::fflush(stderr);
    return !exc;
}

// End a clip through the VideoPlayer's own completion event. JellyCar's splash scenes and its cutscenes (newgame,
// vignette, ...) do not use a MonoBehaviour with an `OnVideoCompleted` method: they subscribe to VideoPlayer's
// `loopPointReached` UnityEvent (the vignette's VideoPlayer and VignetteSequencer/VideoFlipbook components show this).
// With no video backend the clip never prepares and that event never fires, so the sequencer waits forever; invoking the
// event is the same signal the player would get from a finished clip and carries every cutscene forward.
static bool il2cpp_video_completion_event(Il2CppApi& api, void* player, void* video_class) {
    if (!player || !video_class || !api.class_get_fields) return false;
    for (void* owner = video_class; owner; owner = api.class_get_parent ? api.class_get_parent(owner) : nullptr) {
        void* iter = nullptr;
        while (void* field = api.class_get_fields(owner, &iter)) {
            const char* field_name = api.field_get_name ? api.field_get_name(field) : nullptr;
            if (!field_name || std::strcmp(field_name, "loopPointReached") != 0) continue;
            const size_t field_off = api.field_get_offset ? api.field_get_offset(field) : 0;
            if (field_off == 0) continue;
            void* event = *reinterpret_cast<void**>(reinterpret_cast<char*>(player) + field_off);
            if (!event) {
                std::fprintf(stderr, "[MANAGED] VideoPlayer.loopPointReached has no event object\n");
                return false;
            }
            void* event_class = api.object_get_class(event);
            void* invoke = event_class ? api.class_get_method_from_name(event_class, "Invoke", 0) : nullptr;
            void* invoke1 = (!invoke && event_class) ? api.class_get_method_from_name(event_class, "Invoke", 1) : nullptr;
            if (!invoke && !invoke1) {
                std::fprintf(stderr, "[MANAGED] %s has no Invoke\n", il2cpp_object_class_name(api, event).c_str());
                return false;
            }
            void* domain = api.domain_get();
            if (api.thread_attach && domain) api.thread_attach(domain);
            void* exc = nullptr;
            void* args[1] = {player};
            api.runtime_invoke(invoke ? invoke : invoke1, event, invoke ? nullptr : args, &exc);
            std::fprintf(stderr, "[MANAGED] VideoPlayer.loopPointReached.%s() -> exc=%p\n",
                         invoke ? "Invoke" : "Invoke(player)", exc);
            std::fflush(stderr);
            return !exc;
        }
    }
    return false;
}

// LOADER_MEM_LOG=1: report where the process's memory is going. A host that outgrows its budget has to be attributed
// before anything is changed, and the split between plain RSS and Unity's own GC heap does that: a managed heap that
// keeps growing points at the guest's managed side, a flat GC heap with growing RSS points at native allocations.
static void il2cpp_mem_report(uint64_t image_base) {
    long size_pages = 0, rss_pages = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &size_pages, &rss_pages) != 2) rss_pages = 0;
        std::fclose(f);
    }
    Il2CppApi api = il2cpp_api(image_base);
    void* domain = api.ok && api.domain_get ? api.domain_get() : nullptr;
    if (api.thread_attach && domain) api.thread_attach(domain);
    auto gc_heap = reinterpret_cast<size_t (*)()>(guest_sym_addr(image_base, "il2cpp_gc_get_heap_size"));
    auto gc_used = reinterpret_cast<size_t (*)()>(guest_sym_addr(image_base, "il2cpp_gc_get_used_size"));
    std::fprintf(stderr, "[MEM] rss=%ldkB vsz=%ldkB gc_heap=%ldkB gc_used=%ldkB\n", rss_pages * 4, size_pages * 4,
                 gc_heap ? static_cast<long>(gc_heap() / 1024) : -1L,
                 gc_used ? static_cast<long>(gc_used() / 1024) : -1L);
    std::fflush(stderr);
}

// The clip a live VideoPlayer holds, or null. Used to tell one cutscene from the next: the host has no decoder, so the
// player keeps reporting "unprepared" after its completion event and a poll would otherwise fire that event forever.
static void* il2cpp_video_player_clip(Il2CppApi& api, void* player, void* video_class) {
    if (!player || !video_class || !api.class_get_fields) return nullptr;
    for (void* owner = video_class; owner; owner = api.class_get_parent ? api.class_get_parent(owner) : nullptr) {
        void* iter = nullptr;
        while (void* field = api.class_get_fields(owner, &iter)) {
            const char* field_name = api.field_get_name ? api.field_get_name(field) : nullptr;
            if (!field_name || std::strcmp(field_name, "clip") != 0) continue;
            const size_t field_off = api.field_get_offset ? api.field_get_offset(field) : 0;
            if (field_off == 0) continue;
            return *reinterpret_cast<void**>(reinterpret_cast<char*>(player) + field_off);
        }
    }
    return nullptr;
}

// Deliver the video-completed callback to whichever live component declares it. Splash scenes on iOS end their video
// through such a callback; with no video backend the clip never ends, so the host reports completion instead and the
// player's own startup flow continues unchanged.
//
// `delivered` says whether this call really ended a clip, so the caller only spends a skip on real progress and never
// mistakes "already delivered" for a fresh failure to deliver.
static bool il2cpp_video_complete_callback(uint64_t image_base, const char* binary_path, bool* delivered) {
    if (delivered) *delivered = false;
    if (!guest_symtab_load(binary_path)) return false;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) return false;
    if (il2cpp_video_state(api) != 1) return false;   // only when a video really is stuck unprepared
    void* mono = il2cpp_class(api, "UnityEngine", "MonoBehaviour");
    void* object_class = il2cpp_class(api, "UnityEngine", "Object");
    void* video_class = il2cpp_class(api, "UnityEngine.Video", "VideoPlayer");
    if (!mono || !object_class) return false;
    void* find = api.class_get_method_from_name(object_class, "FindObjectsOfType", 1);
    void* mono_type = api.type_get_object(api.class_get_type(mono));
    void* exc = nullptr;
    void* components = (find && mono_type) ? api.runtime_invoke(find, nullptr, (void*[]){mono_type}, &exc) : nullptr;
    if (!components || exc) return false;
    void* player = nullptr;
    if (video_class) {
        void* video_type = api.type_get_object(api.class_get_type(video_class));
        void* exc_v = nullptr;
        void* videos = video_type ? api.runtime_invoke(find, nullptr, (void*[]){video_type}, &exc_v) : nullptr;
        if (videos && !exc_v && api.array_length(videos) > 0) player = il2cpp_array_at(videos, 0);
    }
    // One completion per (scene, clip). Re-entering the same completion while the game is in the middle of the
    // transition it started runs its sequencing code a second time on half-initialised state (JellyCar throws a
    // NullReferenceException from FlipbookTransition::OnComplete and stays on the transition's black frame).
    static std::string delivered_scene;
    static void* delivered_clip = nullptr;
    static bool have_delivery = false;
    const std::string scene_now = il2cpp_active_scene(api);
    void* clip_now = il2cpp_video_player_clip(api, player, video_class);
    if (have_delivery && scene_now == delivered_scene && clip_now == delivered_clip) return true;
    have_delivery = true;
    delivered_scene = scene_now;
    delivered_clip = clip_now;
    const int count = api.array_length(components);
    for (int i = 0; i < count; ++i) {
        void* obj = il2cpp_array_at(components, i);
        void* klass = api.object_get_class(obj);
        if (!klass) continue;
        void* mi = api.class_get_method_from_name(klass, "OnVideoCompleted", 0);
        void* args[1] = {player};
        void** argv = nullptr;
        if (!mi) {
            mi = api.class_get_method_from_name(klass, "OnVideoCompleted", 1);
            if (!mi) continue;
            argv = args;
        }
        void* domain = api.domain_get();
        if (api.thread_attach && domain) api.thread_attach(domain);
        void* call_exc = nullptr;
        void* ret = api.runtime_invoke(mi, obj, argv, &call_exc);
        std::fprintf(stderr, "[MANAGED] %s::OnVideoCompleted(player=%p) -> %p exc=%p\n",
                     il2cpp_object_class_name(api, obj).c_str(), player, ret, call_exc);
        std::fflush(stderr);
        if (!call_exc && delivered) *delivered = true;
        return !call_exc;
    }
    // No component method to deliver: use the VideoPlayer's own loopPointReached event, which is what these scenes wait on.
    if (il2cpp_video_completion_event(api, player, video_class)) {
        if (delivered) *delivered = true;
        return true;
    }
    std::fprintf(stderr, "[MANAGED] no live OnVideoCompleted component (%d behaviours)\n", count);
    std::fflush(stderr);
    return false;
}

// LOADER_MANAGED_INSPECT="<Namespace.Type>" support: dump every live instance of one managed type.
static void il2cpp_inspect_type(uint64_t image_base, const char* binary_path, const char* full_name) {
    if (!guest_symtab_load(binary_path)) return;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) {
        std::fprintf(stderr, "[MANAGED] il2cpp API not fully exported\n");
        return;
    }
    const std::string qualified = full_name ? full_name : "";
    const size_t dot = qualified.find_last_of('.');
    const std::string ns = dot == std::string::npos ? std::string() : qualified.substr(0, dot);
    const std::string name = dot == std::string::npos ? qualified : qualified.substr(dot + 1);
    void* klass = il2cpp_class(api, ns.c_str(), name.c_str());
    void* object_class = il2cpp_class(api, "UnityEngine", "Object");
    if (!klass || !object_class) {
        std::fprintf(stderr, "[MANAGED] type %s not found\n", qualified.c_str());
        return;
    }
    void* mi = api.class_get_method_from_name(object_class, "FindObjectsOfType", 1);
    void* type_obj = api.type_get_object(api.class_get_type(klass));
    void* exc = nullptr;
    void* arr = (mi && type_obj) ? api.runtime_invoke(mi, nullptr, (void*[]){type_obj}, &exc) : nullptr;
    const int count = (arr && !exc) ? api.array_length(arr) : 0;
    std::fprintf(stderr, "[MANAGED] %s instances = %d\n", qualified.c_str(), count);
    for (int i = 0; i < count && i < 4; ++i) il2cpp_inspect_fields(api, il2cpp_array_at(arr, i), qualified.c_str());
    std::fflush(stderr);
}

// A splash scene that waits for a video can never finish on a host without a video backend. Load the scene the build
// order puts after the current one through the guest's own SceneManager, so the player continues its normal flow.
static bool il2cpp_skip_stuck_video(uint64_t image_base, const char* binary_path, const char* game_dir,
                                   const std::vector<std::string>& scenes) {
    if (!guest_symtab_load(binary_path)) return false;
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) return false;
    if (il2cpp_video_state(api) != 1) return false;
    const std::string current = il2cpp_active_scene(api);
    // A scene gets exactly one jump: the poll runs every few frames and the scene stays the same until it unloads.
    static std::string last_skipped_scene;
    if (!current.empty() && current == last_skipped_scene) return false;
    std::string next;
    for (size_t i = 0; i + 1 < scenes.size(); ++i)
        if (scenes[i] == current) {
            next = scenes[i + 1];
            break;
        }
    if (!current.empty() && !next.empty()) {
        std::fprintf(stderr, "[MANAGED] video in scene \"%s\" cannot prepare; loading \"%s\"\n", current.c_str(),
                     next.c_str());
    } else {
        std::fprintf(stderr, "[MANAGED] video in scene \"%s\" cannot prepare and no next scene follows it\n",
                     current.c_str());
        return false;
    }
    void* domain = api.domain_get();
    if (api.thread_attach && domain) api.thread_attach(domain);
    void* scene_manager = il2cpp_class(api, "UnityEngine.SceneManagement", "SceneManager");
    void* mi = scene_manager ? il2cpp_find_load_scene(api, scene_manager, 0x0e) : nullptr;
    void* str = mi && api.string_new ? api.string_new(next.c_str()) : nullptr;
    if (!str) return false;
    last_skipped_scene = current;
    int mode = 0;
    void* args[2] = {str, &mode};
    void* exc = nullptr;
    api.runtime_invoke(mi, nullptr, args, &exc);
    std::fprintf(stderr, "[MANAGED] LoadSceneAsync(\"%s\") exc=%p\n", next.c_str(), exc);
    std::fflush(stderr);
    return !exc;
}

// Advance one build scene when a startup screen has been shown for `stall_frames` without the player loading anything
// itself. Some titles gate their startup on platform services (Apple splash/iCloud/Game Center) that a host without
// those services cannot complete; this keeps such a title from sitting on a loading screen forever.
// Returns the scene name it loaded, or an empty string when it did nothing.
static std::string il2cpp_advance_stalled_scene(uint64_t image_base, const char* binary_path,
                                                const std::vector<std::string>& scenes, long stall_frames) {
    if (!guest_symtab_load(binary_path) || scenes.empty()) return std::string();
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) return std::string();
    const std::string current = il2cpp_active_scene(api);
    std::string next;
    for (size_t i = 0; i + 1 < scenes.size(); ++i)
        if (scenes[i] == current) {
            next = scenes[i + 1];
            break;
        }
    if (next.empty()) return std::string();
    if (stall_frames <= 0) return std::string();

    void* domain = api.domain_get();
    if (api.thread_attach && domain) api.thread_attach(domain);
    void* scene_manager = il2cpp_class(api, "UnityEngine.SceneManagement", "SceneManager");
    void* mi = scene_manager ? il2cpp_find_load_scene(api, scene_manager, 0x0e) : nullptr;
    void* str = mi && api.string_new ? api.string_new(next.c_str()) : nullptr;
    if (!str) return std::string();
    int mode = 0;
    void* args[2] = {str, &mode};
    void* exc = nullptr;
    api.runtime_invoke(mi, nullptr, args, &exc);
    std::fprintf(stderr, "[MANAGED] scene \"%s\" made no progress for %ld frames; loading \"%s\"\n", current.c_str(),
                 stall_frames, next.c_str());
    std::fflush(stderr);
    return exc ? std::string() : next;
}

// LoadSceneAsync has (string, LoadSceneMode) and (int, LoadSceneMode) overloads, so pick by parameter type:
// IL2CPP_TYPE_STRING is 0x0e, IL2CPP_TYPE_I4 is 0x08.
static void* il2cpp_find_load_scene(Il2CppApi& api, void* scene_manager, int first_param_type) {
    if (!api.class_get_methods || !api.method_get_name || !api.method_get_param) return nullptr;
    void* iter = nullptr;
    while (void* m = api.class_get_methods(scene_manager, &iter)) {
        const char* name = api.method_get_name(m);
        if (!name || std::strcmp(name, "LoadSceneAsync") != 0) continue;
        if (api.method_get_param_count(m) != 2) continue;
        void* p0 = api.method_get_param(m, 0);
        if (p0 && api.type_get_type(p0) == first_param_type) return m;
    }
    return nullptr;
}

// Host-driven scene command, "scene:<name>" or "sceneindex:<n>". Uses the game's own SceneManager so the target
// scene is loaded exactly as the game would load it.
static void il2cpp_managed_cmd(uint64_t image_base, const char* binary_path, const char* cmd) {
    if (!guest_symtab_load(binary_path)) {
        std::fprintf(stderr, "[MANAGED] cannot read the guest symbol table at %s\n", binary_path);
        return;
    }
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) {
        std::fprintf(stderr, "[MANAGED] il2cpp API not fully exported\n");
        return;
    }
    void* domain = api.domain_get();
    if (api.thread_attach && domain) api.thread_attach(domain);
    void* scene_manager = il2cpp_class(api, "UnityEngine.SceneManagement", "SceneManager");
    if (!scene_manager) {
        std::fprintf(stderr, "[MANAGED] SceneManager not found\n");
        return;
    }
    int mode = 0;   // LoadSceneMode.Single
    void* exc = nullptr;
    void* ret = nullptr;
    if (std::strncmp(cmd, "scene:", 6) == 0 && api.string_new) {
        const char* name = cmd + 6;
        void* mi = il2cpp_find_load_scene(api, scene_manager, 0x0e);
        void* str = api.string_new(name);
        if (!mi || !str) {
            std::fprintf(stderr, "[MANAGED] no LoadSceneAsync(string) overload (mi=%p str=%p)\n", mi, str);
            return;
        }
        void* args[2] = {str, &mode};
        ret = api.runtime_invoke(mi, nullptr, args, &exc);
        std::fprintf(stderr, "[MANAGED] LoadSceneAsync(\"%s\") -> %p exc=%p\n", name, ret, exc);
    } else if (std::strncmp(cmd, "sceneindex:", 11) == 0) {
        int index = atoi(cmd + 11);
        void* mi = il2cpp_find_load_scene(api, scene_manager, 0x08);
        if (!mi) {
            std::fprintf(stderr, "[MANAGED] no LoadSceneAsync(int) overload\n");
            return;
        }
        void* args[2] = {&index, &mode};
        ret = api.runtime_invoke(mi, nullptr, args, &exc);
        std::fprintf(stderr, "[MANAGED] LoadSceneAsync(index %d) -> %p exc=%p\n", index, ret, exc);
    } else {
        std::fprintf(stderr, "[MANAGED] unknown command '%s'\n", cmd);
        return;
    }
    std::fflush(stderr);
}

static void il2cpp_query_report(uint64_t image_base, const char* binary_path, int frame) {
    if (!guest_symtab_load(binary_path)) {
        std::fprintf(stderr, "[MANAGED] cannot read the guest symbol table at %s\n", binary_path);
        return;
    }
    Il2CppApi api = il2cpp_api(image_base);
    if (!api.ok) {
        std::fprintf(stderr, "[MANAGED] il2cpp API not fully exported (ok=%d)\n", api.ok ? 1 : 0);
        return;
    }
    void* domain = api.domain_get();
    if (api.thread_attach && domain) api.thread_attach(domain);

    std::fprintf(stderr, "[MANAGED] frame %d probe:\n", frame);
    int frames = -1, playing = -1;
    if (il2cpp_static_int(api, il2cpp_class(api, "UnityEngine", "Time"), "get_frameCount", &frames))
        std::fprintf(stderr, "[MANAGED]   Time.frameCount = %d\n", frames);
    if (il2cpp_static_int(api, il2cpp_class(api, "UnityEngine", "Application"), "get_isPlaying", &playing))
        std::fprintf(stderr, "[MANAGED]   Application.isPlaying = %d\n", playing);

    // Frame timing: a splash scene that waits on WaitForSeconds or Invoke never advances if deltaTime is 0.
    void* time_class = il2cpp_class(api, "UnityEngine", "Time");
    const struct { const char* name; const char* label; } clocks[] = {
        {"get_time", "Time.time"}, {"get_deltaTime", "Time.deltaTime"},
        {"get_unscaledTime", "Time.unscaledTime"}, {"get_unscaledDeltaTime", "Time.unscaledDeltaTime"},
        {"get_realtimeSinceStartup", "Time.realtimeSinceStartup"}, {"get_timeSinceLevelLoad", "Time.timeSinceLevelLoad"},
        {"get_smoothDeltaTime", "Time.smoothDeltaTime"},
    };
    for (const auto& c : clocks) {
        float v = -1;
        if (il2cpp_static_float(api, time_class, c.name, &v))
            std::fprintf(stderr, "[MANAGED]   %s = %.6f\n", c.label, v);
        else
            std::fprintf(stderr, "[MANAGED]   %s unavailable\n", c.label);
    }

    void* scene_manager = il2cpp_class(api, "UnityEngine.SceneManagement", "SceneManager");
    void* scene_class = il2cpp_class(api, "UnityEngine.SceneManagement", "Scene");
    int scene_count = -1;
    if (il2cpp_static_int(api, scene_manager, "get_sceneCount", &scene_count))
        std::fprintf(stderr, "[MANAGED]   SceneManager.sceneCount = %d\n", scene_count);

    // GetSceneAt returns a Scene struct by value; il2cpp_runtime_invoke hands back a boxed copy whose only field is
    // the int handle at +16, which the static GetNameInternal/GetRootCountInternal accessors take.
    if (scene_count > 0 && scene_count < 32) {
        void* get_at = api.class_get_method_from_name(scene_manager, "GetSceneAt", 1);
        for (int i = 0; i < scene_count && get_at; ++i) {
            void* args[1] = {&i};
            void* exc = nullptr;
            void* boxed = api.runtime_invoke(get_at, nullptr, args, &exc);
            if (exc || !boxed) {
                std::fprintf(stderr, "[MANAGED]   scene %d: GetSceneAt threw\n", i);
                continue;
            }
            const int handle = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(boxed) + 16);
            std::string name;
            int roots = -1;
            const bool named = il2cpp_static_string(api, scene_class, "GetNameInternal", handle, name);
            const bool counted = il2cpp_static_int_arg(api, scene_class, "GetRootCountInternal", handle, &roots);
            std::fprintf(stderr, "[MANAGED]   scene %d handle=%d name=\"%s\" roots=%d\n", i, handle,
                         named ? name.c_str() : "?", roots);
        }
    }

    void* object_class = il2cpp_class(api, "UnityEngine", "Object");
    int objects = -1, renderers = -1, cameras = -1, canvases = -1;
    if (il2cpp_find_count(api, object_class, "UnityEngine", "Object", &objects))
        std::fprintf(stderr, "[MANAGED]   FindObjectsOfType(Object) = %d\n", objects);
    if (il2cpp_find_count(api, object_class, "UnityEngine", "Renderer", &renderers))
        std::fprintf(stderr, "[MANAGED]   FindObjectsOfType(Renderer) = %d\n", renderers);
    if (il2cpp_find_count(api, object_class, "UnityEngine", "Camera", &cameras))
        std::fprintf(stderr, "[MANAGED]   FindObjectsOfType(Camera) = %d\n", cameras);
    if (il2cpp_find_count(api, object_class, "UnityEngine", "Canvas", &canvases))
        std::fprintf(stderr, "[MANAGED]   FindObjectsOfType(Canvas) = %d\n", canvases);

    // ECS bootstrap: DefaultWorldInitializationProxy creates the default world in Awake, so a null world after many
    // frames means managed scripts are not executing at all.
    void* world_class = il2cpp_class(api, "Unity.Entities", "World");
    if (world_class) {
        void* mi = api.class_get_method_from_name(world_class, "get_DefaultGameObjectInjectionWorld", 0);
        void* exc = nullptr;
        void* world = mi ? api.runtime_invoke(mi, nullptr, nullptr, &exc) : nullptr;
        if (exc) world = nullptr;
        std::fprintf(stderr, "[MANAGED]   World.DefaultGameObjectInjectionWorld = %p\n", world);
        if (world) {
            void* systems_mi = api.class_get_method_from_name(world_class, "get_Systems", 0);
            void* systems = systems_mi ? api.runtime_invoke(systems_mi, world, nullptr, &exc) : nullptr;
            std::fprintf(stderr, "[MANAGED]   World systems = %d\n",
                         (systems && !exc) ? api.array_length(systems) : -1);
        }
    }

    // VideoPlayer state: a splash scene that waits for a video to prepare or finish never advances when the host has
    // no video backend.
    void* video_player_class = il2cpp_class(api, "UnityEngine.Video", "VideoPlayer");
    if (video_player_class && object_class) {
        void* mi = api.class_get_method_from_name(object_class, "FindObjectsOfType", 1);
        void* type_obj = api.type_get_object(api.class_get_type(video_player_class));
        void* args[1] = {type_obj};
        void* exc = nullptr;
        void* arr = (mi && type_obj) ? api.runtime_invoke(mi, nullptr, args, &exc) : nullptr;
        const int count = (arr && !exc) ? api.array_length(arr) : 0;
        std::fprintf(stderr, "[MANAGED]   VideoPlayer instances = %d\n", count);
        for (int i = 0; i < count && i < 3; ++i) {
            void* vp = il2cpp_array_at(arr, i);
            std::string url;
            void* url_mi = il2cpp_get_method(api, video_player_class, "get_url");
            void* url_exc = nullptr;
            void* url_ret = (url_mi && vp) ? api.runtime_invoke(url_mi, vp, nullptr, &url_exc) : nullptr;
            if (url_ret && !url_exc) {
                const int32_t len = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(url_ret) + 16);
                const char16_t* chars = reinterpret_cast<const char16_t*>(reinterpret_cast<char*>(url_ret) + 20);
                if (len > 0 && len < 1024)
                    for (int32_t c = 0; c < len; ++c) url += chars[c] < 0x80 ? static_cast<char>(chars[c]) : '?';
            }
            double length = -1, time = -1;
            long long prepared = -1, playing = -1, frame_no = -1, wait_first = -1, loop = -1;
            il2cpp_get_number(api, vp, video_player_class, "get_length", &length);
            il2cpp_get_number(api, vp, video_player_class, "get_time", &time);
            il2cpp_get_int(api, vp, video_player_class, "get_isPrepared", &prepared);
            il2cpp_get_int(api, vp, video_player_class, "get_isPlaying", &playing);
            il2cpp_get_int(api, vp, video_player_class, "get_frame", &frame_no);
            il2cpp_get_int(api, vp, video_player_class, "get_waitForFirstFrame", &wait_first);
            il2cpp_get_int(api, vp, video_player_class, "get_isLooping", &loop);
            std::fprintf(stderr,
                         "[MANAGED]   video[%d] url=\"%s\" prepared=%lld playing=%lld length=%.3f time=%.3f "
                         "frame=%lld waitForFirstFrame=%lld looping=%lld\n",
                         i, url.c_str(), prepared, playing, length, time, frame_no, wait_first, loop);
        }
    }

    // What the scene actually holds: every live Object's concrete managed type, grouped and counted.
    if (object_class && api.class_get_name && api.class_get_namespace) {
        void* mi = api.class_get_method_from_name(object_class, "FindObjectsOfType", 1);
        void* type_obj = api.type_get_object(api.class_get_type(object_class));
        if (mi && type_obj) {
            void* args[1] = {type_obj};
            void* exc = nullptr;
            if (void* arr = api.runtime_invoke(mi, nullptr, args, &exc); arr && !exc) {
                const int len = api.array_length(arr);
                std::map<std::string, int> by_type;
                for (int i = 0; i < len; ++i) ++by_type[il2cpp_object_class_name(api, il2cpp_array_at(arr, i))];
                std::vector<std::pair<int, std::string>> top;
                for (auto& kv : by_type) top.emplace_back(kv.second, kv.first);
                std::sort(top.rbegin(), top.rend());
                std::fprintf(stderr, "[MANAGED]   live object types (%d):\n", len);
                for (size_t i = 0; i < top.size() && i < 120; ++i)
                    std::fprintf(stderr, "[MANAGED]     %4d  %s\n", top[i].first, top[i].second.c_str());
            }
        }
    }
    std::fflush(stderr);
}
