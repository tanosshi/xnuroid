// Darwin arm64 dylibs loaded next to the guest image (the open-source iOS Swift runtime from swift.org).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace darwin_dylib {

struct Section { std::string segment, name; uintptr_t addr = 0; size_t size = 0; uint32_t type = 0; };
struct Image {
    std::string path;
    uint8_t* base = nullptr;      // where the mach_header is mapped
    size_t size = 0;
    int64_t slide = 0;
    std::vector<Section> sections;
    const Section* section(const char* name) const;
};
using Resolver = std::function<void*(const std::string&)>;

// Maps every dylib of `dir` named in `names`, binds them against each other and then against `resolve`. Images whose
// file is missing are skipped. Returns false when nothing could be loaded.
bool load_all(const std::string& dir, const std::vector<std::string>& names, const Resolver& resolve);
// Runs the static initializers, in load order; call it once the images' Objective-C classes are registered.
void run_initializers();
const std::vector<Image*>& images();
void* symbol(const std::string& mangled);         // with the leading underscore
std::vector<std::pair<std::string, void*>> exports_ending(const char* suffix);
bool contains(const void* p);
const Image* find(uintptr_t pc, const char** symbol_name, uintptr_t* symbol_addr);   // dladdr for these images
std::string describe(uintptr_t pc);               // "libswiftCore.dylib+0x1234 (nearest symbol+0x10)", or ""

}  // namespace darwin_dylib
