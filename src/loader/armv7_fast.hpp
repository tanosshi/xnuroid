// The interpreter's fast loop. Included by armv7.cpp inside namespace armv7, after the decoders and the stub tables.
//
// run_plain() executes ordinary instructions at addresses where nothing but the instruction itself can happen. At any
// other instruction or address - import stubs, runtime entry points, exclusives, traps, faults, a branch out of the
// images - it stops with the state untouched, and the instrumented step takes that one.

// One bit per halfword, for each page of guest code: set where the fast loop may execute.
// `target` is set where a branch may land: there, and where the instrumented step takes over by name.
struct PlainPage { uint64_t bits[32], target[32]; };
static std::vector<std::unique_ptr<PlainPage>> g_plain_pages;
static PlainPage* g_plain[1u << 20];
static size_t g_plain_key = 0;

static PlainPage* plain_page(uint32_t page) {
    static PlainPage none{};
    auto made = std::make_unique<PlainPage>();
    bool any = false;
    for (uint32_t i = 0; i < 2048; ++i) {
        const uint32_t at = (page << 12) + 2 * i;
        if (!in_regions(at, 4) || !(pc_is_code(at) || stub_name(at))) continue;
        any = true;
        made->target[i >> 6] |= 1ull << (i & 63);
        const char* import = image_stub_name(at);
        if (stub_name(at) || g_runtime_entries.count(at) || (import && !std::strncmp(import, "_swift_isUniquelyReferenced", 27))) continue;
        made->bits[i >> 6] |= 1ull << (i & 63);
    }
    if (!any) return &none;
    g_plain_pages.push_back(std::move(made));
    return g_plain_pages.back().get();
}
static inline const PlainPage& plain_at(uint32_t pc) {
    PlainPage*& p = g_plain[pc >> 12];
    if (!p) p = plain_page(pc >> 12);
    return *p;
}
static inline bool is_plain(uint32_t pc) { return !(pc & 1) && (plain_at(pc).bits[pc >> 7 & 31] >> (pc >> 1 & 63) & 1); }
constexpr uint32_t kGuestReturn = 0xFFFFFFF0u;   // the lr a guest call starts with
static inline bool is_target(uint32_t pc) { return pc == kGuestReturn || (plain_at(pc).target[pc >> 7 & 31] >> (pc >> 1 & 63) & 1); }
static void refresh_plain() {
    const size_t key = g_code_ranges.size() + g_image_stubs.size() + g_runtime_entries.size() + g_regions.size();
    if (key == g_plain_key) return;
    g_plain_key = key;
    std::memset(g_plain, 0, sizeof g_plain);
    g_plain_pages.clear();
}

static inline uint32_t code32(uint32_t at) { return rd32(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(at))); }
static inline uint32_t code16(uint32_t at) { return rd16(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(at))); }

// Branch to `v`, whose bit 0 selects the state. `link` is the new lr, or 0.
static inline bool plain_branch(Cpu& c, uint32_t v, uint32_t link) {
    if (!is_target(v & ~1u) || (!(v & 1) && (v & 2))) return false;
    if (link) c.r[14] = link;
    c.thumb = v & 1;
    c.r[15] = v & ~1u;
    return true;
}

// A load of several registers, pc among them. The base is not one of them.
static inline bool plain_return(Cpu& c, uint32_t start, uint32_t list, uint32_t base, uint32_t new_base) {
    uint32_t loaded[16], at = start;
    bool ok = true;
    for (uint32_t i = 0; i < 16; ++i)
        if (list >> i & 1) { loaded[i] = mem32(at, &ok); at += 4; }
    if (!ok || !plain_branch(c, loaded[15], 0)) return false;
    for (uint32_t i = 0; i < 15; ++i)
        if (list >> i & 1) c.r[i] = loaded[i];
    c.r[base] = new_base;
    return true;
}

static inline bool plain_arm(Cpu& c, uint32_t pc) {
    const uint32_t w = code32(pc), cond = w >> 28;
    if (cond == 15) {
        if ((w >> 25 & 7) != 5) return false;
        const auto off = static_cast<uint32_t>(sign_extend(w & 0xffffff, 24)) << 2 | (w >> 24 & 1) << 1;
        return plain_branch(c, (pc + 8 + off) | 1, pc + 4);
    }
    if (cond != 14 && !cond_ok(cond, c.cpsr)) { c.r[15] = pc + 4; return true; }
    if ((w & 0x0e000000) == 0x0a000000)
        return plain_branch(c, pc + 8 + (static_cast<uint32_t>(sign_extend(w & 0xffffff, 24)) << 2), w >> 24 & 1 ? pc + 4 : 0);
    if ((w & 0x0fffffd0) == 0x012fff10) return (w & 15) != 15 && plain_branch(c, c.r[w & 15], w & 0x20 ? pc + 4 : 0);
    if ((w & 0x0ff000f0) == 0x07f000f0) return false;
    const uint32_t rn = w >> 16 & 15;
    if ((w & 0x0f7ff000) == 0x051ff000) {   // ldr pc, [pc, #imm]: an import stub
        bool ok = true;
        const uint32_t imm = w & 0xfff, v = mem32(w >> 23 & 1 ? pc + 8 + imm : pc + 8 - imm, &ok);
        return ok && plain_branch(c, v, 0);
    }
    if ((w & 0x0e708000) == 0x08308000 && rn != 15 && !(w >> rn & 1)) {   // LDM with writeback, pc in the list
        const uint32_t list = w & 0xffff, bytes = 4 * static_cast<uint32_t>(__builtin_popcount(list)), base = c.r[rn];
        const bool before = w >> 24 & 1, up = w >> 23 & 1;
        return plain_return(c, up ? base + (before ? 4 : 0) : base - bytes + (before ? 0 : 4), list, rn, up ? base + bytes : base - bytes);
    }
    Transfer t;
    c.r[15] = pc + 8;
    Exec done = exec_arm(c, w, t);
    if (done == Exec::other) done = exec_vector_move(c, w, t);
    c.r[15] = done == Exec::done ? pc + 4 : pc;
    return done == Exec::done;
}

static inline bool plain_thumb_body(Cpu& c, uint32_t pc, uint32_t hw, bool wide, bool flags) {
    const uint32_t next = pc + (wide ? 4 : 2);
    if (!wide) {
        if (hw >= 0xd000 && hw < 0xde00)
            return cond_ok(hw >> 8 & 15, c.cpsr) ? plain_branch(c, (pc + 4 + static_cast<uint32_t>(sign_extend(hw & 0xff, 8) * 2)) | 1, 0) : (c.r[15] = next, true);
        if (hw >= 0xe000) return plain_branch(c, (pc + 4 + static_cast<uint32_t>(sign_extend(hw & 0x7ff, 11) * 2)) | 1, 0);
        if ((hw & 0xf500) == 0xb100) {
            if ((c.r[hw & 7] == 0) == !(hw & 0x800)) return plain_branch(c, (pc + 4 + ((hw >> 9 & 1) << 6 | (hw >> 3 & 31) << 1)) | 1, 0);
            c.r[15] = next;
            return true;
        }
        if ((hw & 0xff07) == 0x4700) return (hw >> 3 & 15) != 15 && plain_branch(c, c.r[hw >> 3 & 15], hw & 0x80 ? next | 1 : 0);
        if ((hw & 0xff00) == 0xbd00) {
            const uint32_t list = (hw & 0xff) | 0x8000;
            return plain_return(c, c.r[13], list, 13, c.r[13] + 4 * static_cast<uint32_t>(__builtin_popcount(list)));
        }
        if ((hw & 0xff00) == 0xbf00) {
            const uint32_t mask = hw & 15, base = hw >> 4 & 15;
            if (mask) {
                const int count = 4 - __builtin_ctz(mask);
                c.it_count = static_cast<uint8_t>(count);
                c.it_index = 0;
                c.it_cond[0] = static_cast<uint8_t>(base);
                for (int i = 1; i < count; ++i) c.it_cond[i] = static_cast<uint8_t>((base & 14) | (mask >> (4 - i) & 1));
            }
            c.r[15] = next;
            return true;
        }
    }
    const uint32_t low = wide ? code16(pc + 2) : 0;
    if (hw == 0xf3bf && (low >> 4 == 0x8f4 || low >> 4 == 0x8f5 || low >> 4 == 0x8f6)) { c.r[15] = next; return true; }   // dsb, dmb, isb
    if (wide && (hw & 0xf800) == 0xf000 && (low & 0x8000)) {
        const uint32_t s = hw >> 10 & 1, j1 = low >> 13 & 1, j2 = low >> 11 & 1;
        const uint32_t far = s << 24 | (~(j1 ^ s) & 1) << 23 | (~(j2 ^ s) & 1) << 22 | (hw & 0x3ff) << 12 | (low & 0x7ff) << 1;
        const auto target = pc + 4 + static_cast<uint32_t>(sign_extend(far, 25));
        switch (low >> 12 & 5) {
            case 5: return plain_branch(c, target | 1, next | 1);                                        // BL
            case 4: return !(low & 1) && plain_branch(c, (((pc + 4) & ~3u) + static_cast<uint32_t>(sign_extend(far, 25))) & ~3u, next | 1);   // BLX
            case 1: return plain_branch(c, target | 1, 0);                                               // B.W
            default: {
                const uint32_t cond = hw >> 6 & 15;
                if (cond > 13) return false;
                if (!cond_ok(cond, c.cpsr)) { c.r[15] = next; return true; }
                const uint32_t near = s << 20 | j2 << 19 | j1 << 18 | (hw & 0x3f) << 12 | (low & 0x7ff) << 1;
                return plain_branch(c, (pc + 4 + static_cast<uint32_t>(sign_extend(near, 21))) | 1, 0);
            }
        }
    }
    if (hw == 0xe8bd && (low & 0xa000) == 0x8000)
        return plain_return(c, c.r[13], low, 13, c.r[13] + 4 * static_cast<uint32_t>(__builtin_popcount(low)));
    Transfer t;
    c.r[15] = next;
    Exec done = wide ? exec_thumb32(c, hw, low, pc, t) : exec_thumb16(c, hw, pc, flags, t);
    if (const uint32_t vector = wide && done == Exec::other ? vector_word(hw, low) : 0) done = exec_vector_move(c, vector, t);
    return done == Exec::done;
}

static inline bool plain_thumb(Cpu& c, uint32_t pc) {
    const uint32_t hw = code16(pc);
    const bool wide = hw >= 0xe800;
    if (!c.it_count) {
        if (plain_thumb_body(c, pc, hw, wide, true)) return true;
        c.r[15] = pc;
        return false;
    }
    const uint8_t count = c.it_count, index = c.it_index;
    const uint32_t cond = c.it_cond[c.it_index++];
    if (c.it_index >= c.it_count) c.it_count = c.it_index = 0;
    if (cond != 14 && !cond_ok(cond, c.cpsr)) { c.r[15] = pc + (wide ? 4 : 2); return true; }
    if (plain_thumb_body(c, pc, hw, wide, false)) return true;
    c.it_count = count;
    c.it_index = index;
    c.r[15] = pc;
    return false;
}

// Runs until something needs the instrumented step, and returns the number of instructions executed.
static uint64_t run_plain(Cpu& c, uint64_t budget) {
    refresh_plain();
    const uint32_t floor = g_call_slot_base, ceiling = g_call_entry_sp ? g_call_entry_sp : ~0u;
    uint64_t n = 0;
    uint32_t last = 0;
    while (n < budget) {
        const uint32_t pc = c.r[15];
        if (c.r[13] < floor || c.r[13] > ceiling || !is_plain(pc)) break;
        if (!(c.thumb ? plain_thumb(c, pc) : !(pc & 2) && plain_arm(c, pc))) break;
        last = pc;
        ++n;
    }
    if (n) {
        g_last_prev_pc = g_last_pc;
        g_last_prev_word = g_last_word;
        g_last_pc = last;
        g_last_word = code32(last);
    }
    return n;
}
