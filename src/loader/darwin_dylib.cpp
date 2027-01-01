#include "darwin_dylib.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>

#include "chained_fixups.hpp"

namespace darwin_dylib {
namespace {

struct SegmentInfo { std::string name; uint64_t vmaddr, vmsize, fileoff, filesize; uint32_t prot; };
struct Loaded : Image {
    std::vector<uint8_t> file;
    size_t slice = 0;
    std::vector<SegmentInfo> segments;
    uint64_t min_vm = 0;
    uint32_t rebase_off = 0, rebase_size = 0, bind_off = 0, bind_size = 0, weak_off = 0, weak_size = 0, lazy_off = 0, lazy_size = 0;
    uint32_t chained_off = 0, chained_size = 0, symoff = 0, nsyms = 0, stroff = 0, strsize = 0;
    std::map<uintptr_t, const char*> by_address;
    const uint8_t* data() const { return file.data() + slice; }
    size_t data_size() const { return file.size() - slice; }
    uint8_t* at(uint64_t vm) const { return base + (vm - min_vm); }
};

std::vector<Image*> g_images;
std::unordered_map<std::string, void*> g_exports;

template <class T> T rd(const void* p) { T v; std::memcpy(&v, p, sizeof v); return v; }
uint64_t uleb(const uint8_t*& p, const uint8_t* end) {
    uint64_t v = 0;
    for (unsigned shift = 0; p < end; shift += 7) {
        const uint8_t b = *p++;
        if (shift < 64) v |= static_cast<uint64_t>(b & 0x7f) << shift;
        if (!(b & 0x80)) break;
    }
    return v;
}
int64_t sleb(const uint8_t*& p, const uint8_t* end) {
    int64_t v = 0;
    unsigned shift = 0;
    while (p < end) {
        const uint8_t b = *p++;
        if (shift < 64) v |= static_cast<int64_t>(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80)) { if (shift < 64 && (b & 0x40)) v |= -(int64_t{1} << shift); break; }
    }
    return v;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rbe");
    if (!f) return false;
    struct stat st{};
    bool ok = fstat(fileno(f), &st) == 0 && st.st_size > 32;
    if (ok) { out.resize(static_cast<size_t>(st.st_size)); ok = std::fread(out.data(), 1, out.size(), f) == out.size(); }
    std::fclose(f);
    return ok;
}

bool select_slice(Loaded& im) {
    const uint8_t* d = im.file.data();
    auto be32 = [&](size_t o) { return __builtin_bswap32(rd<uint32_t>(d + o)); };
    if (be32(0) == 0xcafebabe) {
        for (uint32_t i = 0, n = be32(4); i < n && 28 + i * 20 <= im.file.size(); ++i)
            if (be32(8 + i * 20) == 0x0100000c && (be32(12 + i * 20) & 0xffffff) != 2) im.slice = be32(16 + i * 20);
        if (!im.slice) return false;
    }
    return im.slice + 32 < im.file.size() && rd<uint32_t>(im.data()) == 0xfeedfacf && rd<uint32_t>(im.data() + 4) == 0x0100000c;
}

bool map_image(Loaded& im) {
    const uint8_t* d = im.data();
    const uint32_t ncmds = rd<uint32_t>(d + 16);
    struct Raw { Section s; uint64_t vm; };
    std::vector<Raw> raw;
    size_t cur = 32;
    for (uint32_t i = 0; i < ncmds && cur + 8 <= im.data_size(); ++i) {
        const uint8_t* c = d + cur;
        const uint32_t cmd = rd<uint32_t>(c), size = rd<uint32_t>(c + 4);
        if (size < 8 || cur + size > im.data_size()) return false;
        if (cmd == 0x19) {
            SegmentInfo s{std::string(reinterpret_cast<const char*>(c + 8), strnlen(reinterpret_cast<const char*>(c + 8), 16)),
                          rd<uint64_t>(c + 24), rd<uint64_t>(c + 32), rd<uint64_t>(c + 40), rd<uint64_t>(c + 48), rd<uint32_t>(c + 60)};
            if (s.fileoff > im.data_size() || s.filesize > im.data_size() - s.fileoff || s.filesize > s.vmsize) return false;
            for (uint32_t k = 0, n = rd<uint32_t>(c + 64); k < n && 72 + 80 * (k + 1) <= size; ++k) {
                const uint8_t* sp = c + 72 + 80 * k;
                const char* nm = reinterpret_cast<const char*>(sp);
                raw.push_back({{s.name, std::string(nm, strnlen(nm, 16)), 0, rd<uint64_t>(sp + 40), rd<uint32_t>(sp + 64) & 0xff},
                               rd<uint64_t>(sp + 32)});
            }
            im.segments.push_back(s);
        } else if (cmd == 0x80000022 || cmd == 0x22) {
            uint32_t* dst[] = {&im.rebase_off, &im.rebase_size, &im.bind_off, &im.bind_size, &im.weak_off, &im.weak_size, &im.lazy_off, &im.lazy_size};
            for (int k = 0; k < 8; ++k) *dst[k] = rd<uint32_t>(c + 8 + 4 * k);
        } else if (cmd == 0x80000034) {
            im.chained_off = rd<uint32_t>(c + 8);
            im.chained_size = rd<uint32_t>(c + 12);
        } else if (cmd == 0x2) {
            im.symoff = rd<uint32_t>(c + 8); im.nsyms = rd<uint32_t>(c + 12);
            im.stroff = rd<uint32_t>(c + 16); im.strsize = rd<uint32_t>(c + 20);
        }
        cur += size;
    }
    uint64_t lo = ~0ull, hi = 0;
    for (auto& s : im.segments) { lo = std::min(lo, s.vmaddr); hi = std::max(hi, s.vmaddr + s.vmsize); }
    if (hi <= lo) return false;
    im.min_vm = lo;
    im.size = hi - lo;
    void* p = mmap(nullptr, im.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return false;
    im.base = static_cast<uint8_t*>(p);
    im.slide = static_cast<int64_t>(reinterpret_cast<uintptr_t>(im.base) - lo);
    for (auto& s : im.segments) std::memcpy(im.at(s.vmaddr), d + s.fileoff, s.filesize);
    for (auto& r : raw) { r.s.addr = reinterpret_cast<uintptr_t>(im.at(r.vm)); im.sections.push_back(r.s); }
    return true;
}

void read_symbols(Loaded& im) {
    const uint8_t* d = im.data();
    if (static_cast<uint64_t>(im.symoff) + 16ull * im.nsyms > im.data_size() || static_cast<uint64_t>(im.stroff) + im.strsize > im.data_size()) return;
    for (uint32_t i = 0; i < im.nsyms; ++i) {
        const uint8_t* s = d + im.symoff + 16 * i;
        const uint8_t type = s[4];
        const uint32_t strx = rd<uint32_t>(s);
        if ((type & 0xe0) || strx >= im.strsize) continue;
        const char* name = reinterpret_cast<const char*>(d + im.stroff + strx);
        if ((type & 0x0f) == 0x03) g_exports.emplace(name, reinterpret_cast<void*>(rd<uint64_t>(s + 8)));   // N_ABS
        if ((type & 0x0e) != 0x0e) continue;
        uint8_t* addr = im.at(rd<uint64_t>(s + 8));
        im.by_address.emplace(reinterpret_cast<uintptr_t>(addr), name);
        if ((type & 1) && !(type & 0x10)) g_exports.emplace(name, addr);
    }
}

bool rebase(Loaded& im) {
    const uint8_t *p = im.data() + im.rebase_off, *end = p + im.rebase_size;
    uint8_t* loc = nullptr;
    auto apply = [&](uint64_t n, uint64_t skip) {
        for (; n; --n, loc += 8 + skip) *reinterpret_cast<uint64_t*>(loc) += static_cast<uint64_t>(im.slide);
    };
    while (p < end) {
        const uint8_t op = *p & 0xf0, imm = *p & 0x0f;
        ++p;
        switch (op) {
            case 0x00: return true;
            case 0x10: break;
            case 0x20: if (imm >= im.segments.size()) return false; loc = im.at(im.segments[imm].vmaddr) + uleb(p, end); break;
            case 0x30: loc += uleb(p, end); break;
            case 0x40: loc += imm * 8; break;
            case 0x50: apply(imm, 0); break;
            case 0x60: apply(uleb(p, end), 0); break;
            case 0x70: { const uint64_t add = uleb(p, end); apply(1, add); break; }
            case 0x80: { const uint64_t n = uleb(p, end), skip = uleb(p, end); apply(n, skip); break; }
            default: return false;
        }
    }
    return true;
}

void* lookup(const std::string& name, const Resolver& resolve) {
    auto it = g_exports.find(name);
    return it != g_exports.end() ? it->second : resolve(name);
}

bool bind(Loaded& im, uint32_t off, uint32_t size, bool lazy, bool weak, const Resolver& resolve) {
    const uint8_t *p = im.data() + off, *end = p + size;
    uint8_t* loc = nullptr;
    std::string name;
    int64_t addend = 0;
    auto apply = [&](uint64_t n, uint64_t skip) {
        // Weak (coalesced) entries only matter when another image overrides them; the plain binds already hold them.
        void* target = weak ? nullptr : lookup(name, resolve);
        for (; n; --n, loc += 8 + skip)
            if (!weak) *reinterpret_cast<uint64_t*>(loc) = target ? reinterpret_cast<uint64_t>(target) + static_cast<uint64_t>(addend) : 0;
    };
    while (p < end) {
        const uint8_t op = *p & 0xf0, imm = *p & 0x0f;
        ++p;
        switch (op) {
            case 0x00: if (!lazy) return true; break;
            case 0x10: case 0x30: case 0x50: break;
            case 0x20: uleb(p, end); break;
            case 0x40: name.assign(reinterpret_cast<const char*>(p)); p += name.size() + 1; break;
            case 0x60: addend = sleb(p, end); break;
            case 0x70: if (imm >= im.segments.size()) return false; loc = im.at(im.segments[imm].vmaddr) + uleb(p, end); break;
            case 0x80: loc += uleb(p, end); break;
            case 0x90: apply(1, 0); break;
            case 0xa0: { const uint64_t skip = uleb(p, end); apply(1, skip); break; }
            case 0xb0: apply(1, imm * 8); break;
            case 0xc0: { const uint64_t n = uleb(p, end), skip = uleb(p, end); apply(n, skip); break; }
            default: return false;
        }
    }
    return true;
}

// iOS user addresses fit 36 bits and the runtime inlines that as `and xN, xM, #0xffffffff8` on every isa. Android
// addresses need up to 47, so the immediate (N=1, immr=61, imms=32) is widened in place to 0x7ffffffffffff8 (imms=51).
size_t widen_isa_masks(Loaded& im) {
    size_t n = 0;
    for (auto& s : im.sections) {
        if (s.name != "__text") continue;
        auto* w = reinterpret_cast<uint32_t*>(s.addr);
        for (size_t i = 0; i < s.size / 4; ++i)
            if ((w[i] & 0x9ffffc00) == 0x927d8000 && (w[i] >> 29 & 3) != 1 && (w[i] >> 29 & 3) != 2) {
                w[i] = (w[i] & ~0xfc00u) | (51u << 10);
                ++n;
            }
    }
    if (auto it = g_exports.find("_swift_isaMask"); it != g_exports.end()) {
        auto* p = static_cast<uint8_t*>(it->second);
        if (p >= im.base && p < im.base + im.size) *reinterpret_cast<uint64_t*>(p) = 0x007ffffffffffff8ull;
    }
    return n;
}

bool link(Loaded& im, const Resolver& resolve) {
    if (im.chained_off) {
        std::vector<chained_fixups::Segment> segs;
        for (auto& s : im.segments) segs.push_back({s.name.c_str(), s.vmaddr, s.vmsize});
        chained_fixups::Args a;
        a.file = im.data(); a.file_size = im.data_size();
        a.dataoff = im.chained_off; a.datasize = im.chained_size;
        a.segments = &segs; a.image_base = im.base; a.min_vm = im.min_vm;
        a.resolve = [&](const std::string& n) { return lookup(n, resolve); };
        const auto r = chained_fixups::apply(a);
        if (!r.error.empty()) { std::fprintf(stderr, "[dylib] %s: %s\n", im.path.c_str(), r.error.c_str()); return false; }
        return true;
    }
    return rebase(im) && bind(im, im.bind_off, im.bind_size, false, false, resolve) &&
           bind(im, im.weak_off, im.weak_size, false, true, resolve) && bind(im, im.lazy_off, im.lazy_size, true, false, resolve);
}

}  // namespace

const Section* Image::section(const char* n) const {
    for (auto& s : sections) if (s.name == n) return &s;
    return nullptr;
}
const std::vector<Image*>& images() { return g_images; }
void* symbol(const std::string& n) { auto it = g_exports.find(n); return it == g_exports.end() ? nullptr : it->second; }
std::vector<std::pair<std::string, void*>> exports_ending(const char* suffix) {
    const size_t n = std::strlen(suffix);
    std::vector<std::pair<std::string, void*>> out;
    for (auto& e : g_exports)
        if (e.first.size() > n && e.first.compare(e.first.size() - n, n, suffix) == 0) out.push_back(e);
    return out;
}
bool contains(const void* p) {
    for (auto* im : g_images) if (p >= im->base && p < im->base + im->size) return true;
    return false;
}
const Image* find(uintptr_t pc, const char** name, uintptr_t* addr) {
    for (auto* i : g_images) {
        auto* im = static_cast<Loaded*>(i);
        const auto base = reinterpret_cast<uintptr_t>(im->base);
        if (pc < base || pc >= base + im->size) continue;
        auto it = im->by_address.upper_bound(pc);
        const bool known = it != im->by_address.begin();
        if (known) --it;
        *name = known ? it->second : nullptr;
        *addr = known ? it->first : 0;
        return im;
    }
    return nullptr;
}
std::string describe(uintptr_t pc) {
    const char* name = nullptr;
    uintptr_t addr = 0;
    const Image* im = find(pc, &name, &addr);
    if (!im) return "";
    char num[32];
    std::snprintf(num, sizeof num, "+0x%zx", static_cast<size_t>(pc - reinterpret_cast<uintptr_t>(im->base)));
    std::string out = im->path.substr(im->path.rfind('/') + 1) + num;
    if (name) {
        std::snprintf(num, sizeof num, "+0x%zx)", static_cast<size_t>(pc - addr));
        out += std::string(" (") + name + num;
    }
    return out;
}

bool load_all(const std::string& dir, const std::vector<std::string>& names, const Resolver& resolve) {
    for (auto& n : names) {
        auto* im = new Loaded;
        im->path = dir + "/" + n;
        if (!read_file(im->path, im->file)) { delete im; continue; }
        if (!select_slice(*im) || !map_image(*im)) {
            std::fprintf(stderr, "[dylib] %s: not a loadable arm64 dylib\n", im->path.c_str());
            delete im;
            continue;
        }
        read_symbols(*im);
        g_images.push_back(im);
    }
    for (auto* i : g_images) {
        auto& im = *static_cast<Loaded*>(i);
        if (!link(im, resolve)) { std::fprintf(stderr, "[dylib] %s: linking failed\n", im.path.c_str()); return false; }
        const size_t masks = widen_isa_masks(im);
        for (auto& s : im.segments)
            if (s.prot & 4) {
                uint8_t* p = im.at(s.vmaddr);
                mprotect(p, s.vmsize, PROT_READ | PROT_EXEC);
                __builtin___clear_cache(reinterpret_cast<char*>(p), reinterpret_cast<char*>(p + s.vmsize));
            }
        std::fprintf(stderr, "[dylib] loaded %s at %p (%zu KB, %zu isa masks widened)\n", im.path.c_str(),
                     static_cast<void*>(im.base), im.size >> 10, masks);
    }
    return !g_images.empty();
}

void run_initializers() {
    for (auto* im : g_images)
        for (auto& s : im->sections) {
            if (s.type == 0x9)
                for (uintptr_t p = s.addr; p < s.addr + s.size; p += 8) (*reinterpret_cast<void (**)()>(p))();
            else if (s.type == 0x16)   // S_INIT_FUNC_OFFSETS
                for (uintptr_t p = s.addr; p < s.addr + s.size; p += 4)
                    reinterpret_cast<void (*)()>(im->base + *reinterpret_cast<uint32_t*>(p))();
        }
}

}  // namespace darwin_dylib
