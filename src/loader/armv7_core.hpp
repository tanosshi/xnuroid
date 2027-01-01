// Integer instructions of the armv7 interpreter: data processing, multiplies, bit fields, extends and memory transfers
// in the A32, T16 and T32 encodings. Included by armv7.cpp inside its anonymous namespace.
//
// Each function returns `other` without touching any state for what belongs to the caller: branches and every write to
// pc, exclusives, coprocessor, system and hint instructions.

enum class Exec { done, other, fault };
struct Transfer { uint32_t address = 0; };   // the address of a transfer that failed

inline uint32_t rotate_right(uint32_t v, uint32_t n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }
inline int32_t sign_extend(uint32_t v, int bits) { return static_cast<int32_t>(v << (32 - bits)) >> (32 - bits); }

struct Alu {
    Cpu& c;
    uint32_t carry() const { return (c.cpsr & kC) ? 1u : 0u; }
    void nz(uint32_t v) { c.cpsr = (c.cpsr & ~(kN | kZ)) | (v & 0x80000000u ? kN : 0) | (v ? 0 : kZ); }
    void logic(uint32_t v, bool shifted_carry) { nz(v); c.cpsr = (c.cpsr & ~kC) | (shifted_carry ? kC : 0); }
    uint32_t add(uint32_t a, uint32_t b, uint32_t in, bool flags) {
        const uint64_t wide = static_cast<uint64_t>(a) + b + in;
        const auto v = static_cast<uint32_t>(wide);
        if (flags) {
            nz(v);
            c.cpsr = (c.cpsr & ~(kC | kV)) | (wide >> 32 ? kC : 0) | ((~(a ^ b) & (a ^ v)) >> 31 ? kV : 0);
        }
        return v;
    }
    uint32_t sub(uint32_t a, uint32_t b, bool flags) { return add(a, ~b, 1, flags); }
    // Shift types: 0 LSL, 1 LSR, 2 ASR, 3 ROR. `amount` is the real distance.
    static uint32_t shift(uint32_t v, uint32_t type, uint32_t amount, bool& carry) {
        if (!amount) return v;
        switch (type) {
            case 0:
                carry = amount <= 32 && ((v >> (32 - amount)) & 1);
                return amount < 32 ? v << amount : 0;
            case 1:
                carry = amount <= 32 && ((v >> (amount - 1)) & 1);
                return amount < 32 ? v >> amount : 0;
            case 2:
                if (amount > 32) amount = 32;
                carry = (static_cast<int32_t>(v) >> (amount - 1)) & 1;
                return static_cast<uint32_t>(static_cast<int32_t>(v) >> (amount < 32 ? amount : 31));
            default: {
                const uint32_t r = rotate_right(v, amount);
                carry = r >> 31;
                return r;
            }
        }
    }
    // The immediate form: LSR/ASR #0 mean 32 and ROR #0 is RRX.
    static uint32_t shift_immediate(uint32_t v, uint32_t type, uint32_t amount, bool& carry) {
        if (amount || type == 0) return shift(v, type, amount, carry);
        if (type != 3) return shift(v, type, 32, carry);
        const uint32_t r = (carry ? 0x80000000u : 0) | v >> 1;
        carry = v & 1;
        return r;
    }
};

inline uint32_t load_sized(uint32_t at, int size, bool is_signed, bool* ok) {
    if (size == 4) return mem32(at, ok);
    if (size == 2) return is_signed ? static_cast<uint32_t>(sign_extend(mem16(at, ok), 16)) : mem16(at, ok);
    return is_signed ? static_cast<uint32_t>(sign_extend(mem8(at, ok), 8)) : mem8(at, ok);
}
inline void store_sized(uint32_t at, int size, uint32_t v, bool* ok) {
    if (size == 4) store32(at, v, ok);
    else if (size == 2) store16(at, static_cast<uint16_t>(v), ok);
    else store8(at, static_cast<uint8_t>(v), ok);
}

// LDM/STM: `start` is the lowest address; registers go up from there in order.
inline Exec transfer_multiple(Cpu& c, uint32_t start, uint32_t list, bool load, int base, bool writeback, uint32_t new_base, Transfer& t) {
    bool ok = true;
    uint32_t at = start;
    uint32_t loaded[16] = {};
    for (int i = 0; i < 16; ++i) {
        if (!(list >> i & 1)) continue;
        if (load) loaded[i] = mem32(at, &ok);
        else store32(at, c.r[i], &ok);
        if (!ok) { t.address = at; return Exec::fault; }
        at += 4;
    }
    if (writeback) c.r[base] = new_base;
    if (load) for (int i = 0; i < 16; ++i) if (list >> i & 1) c.r[i] = loaded[i];
    return Exec::done;
}
inline Exec transfer_pair(Cpu& c, uint32_t at, int first, int second, bool load, Transfer& t) {
    bool ok = true;
    t.address = at;
    if (load) {
        const uint32_t a = mem32(at, &ok), b = mem32(at + 4, &ok);
        if (!ok) return Exec::fault;
        c.r[first] = a;
        c.r[second] = b;
    } else {
        store32(at, c.r[first], &ok);
        store32(at + 4, c.r[second], &ok);
    }
    return ok ? Exec::done : Exec::fault;
}

// UXTB and its family; `kind`: 0 SXTB16, 2 SXTB, 3 SXTH, 4 UXTB16, 6 UXTB, 7 UXTH, each added to `base`.
inline uint32_t extend_add(uint32_t kind, uint32_t base, uint32_t v) {
    switch (kind) {
        case 2: return base + static_cast<uint32_t>(sign_extend(v, 8));
        case 3: return base + static_cast<uint32_t>(sign_extend(v, 16));
        case 6: return base + (v & 0xff);
        case 7: return base + (v & 0xffff);
        default: {
            const uint32_t lo = kind ? v & 0xff : static_cast<uint32_t>(sign_extend(v, 8));
            const uint32_t hi = kind ? v >> 16 & 0xff : static_cast<uint32_t>(sign_extend(v >> 16, 8));
            return ((base + lo) & 0xffff) | ((base >> 16) + hi) << 16;
        }
    }
}
inline uint32_t reverse_bytes(uint32_t v) { return __builtin_bswap32(v); }
inline uint32_t reverse_bits(uint32_t v) {
    uint32_t r = 0;
    for (int i = 0; i < 32; ++i) r |= (v >> i & 1) << (31 - i);
    return r;
}
inline uint32_t bit_field(uint32_t v, uint32_t lsb, uint32_t width, bool is_signed) {
    const uint32_t x = v >> lsb;
    if (width >= 32) return x;
    return is_signed ? static_cast<uint32_t>(sign_extend(x, static_cast<int>(width))) : x & ((1u << width) - 1);
}
inline uint32_t insert_field(uint32_t into, uint32_t v, uint32_t lsb, uint32_t msb) {
    if (msb < lsb) return into;
    const uint32_t width = msb - lsb + 1, mask = (width >= 32 ? ~0u : (1u << width) - 1) << lsb;
    return (into & ~mask) | (v << lsb & mask);
}
inline uint32_t saturate(int64_t v, int64_t lo, int64_t hi, Cpu& c) {
    if (v < lo || v > hi) c.cpsr |= 1u << 27;
    return static_cast<uint32_t>(v < lo ? lo : v > hi ? hi : v);
}
inline int32_t half(uint32_t v, bool top) { return sign_extend(top ? v >> 16 : v, 16); }
inline uint32_t divide(uint32_t a, uint32_t b, bool is_signed) {
    if (!b) return 0;
    if (!is_signed) return a / b;
    if (a == 0x80000000u && b == 0xffffffffu) return a;
    return static_cast<uint32_t>(static_cast<int32_t>(a) / static_cast<int32_t>(b));
}
// Lane-wise add and subtract on two halfwords or four bytes. `op`: 0 add16, 1 asx, 2 sax, 3 sub16, 4 add8, 7 sub8 (the
// A32 numbering); `prefix`: 1 S, 2 Q, 3 SH, 5 U, 6 UQ, 7 UH.
inline uint32_t parallel(uint32_t op, uint32_t prefix, uint32_t a, uint32_t b, Cpu& c) {
    const bool is_unsigned = prefix & 4, bytes = op & 4;
    const int bits = bytes ? 8 : 16, lanes = 32 / bits;
    uint32_t out = 0, ge = 0;
    for (int i = 0; i < lanes; ++i) {
        const bool cross = op == 1 || op == 2;
        const int other = cross ? 1 - i : i;
        const bool minus = op == 3 || op == 7 || (op == 1 && i == 0) || (op == 2 && i == 1);
        auto lane = [&](uint32_t v, int n) {
            const uint32_t x = v >> (n * bits);
            return is_unsigned ? static_cast<int32_t>(x & ((1u << bits) - 1)) : sign_extend(x, bits);
        };
        int32_t v = minus ? lane(a, i) - lane(b, other) : lane(a, i) + lane(b, other);
        if ((prefix & 3) == 1) {
            const bool set = is_unsigned && !minus ? v >> bits : v >= 0;
            if (set) ge |= (bytes ? 1u : 3u) << (bytes ? i : 2 * i);
        } else if ((prefix & 3) == 2) {
            const int32_t lo = is_unsigned ? 0 : -(1 << (bits - 1)), hi = is_unsigned ? (1 << bits) - 1 : (1 << (bits - 1)) - 1;
            v = v < lo ? lo : v > hi ? hi : v;
        } else {
            v >>= 1;
        }
        out |= (static_cast<uint32_t>(v) & ((1u << bits) - 1)) << (i * bits);
    }
    if ((prefix & 3) == 1) c.cpsr = (c.cpsr & ~0xf0000u) | ge << 16;
    return out;
}

// ---- A32 (condition already passed; c.r[15] reads as pc + 8) ----
inline Exec exec_arm(Cpu& c, uint32_t w, Transfer& t) {
    Alu alu{c};
    const uint32_t rn = w >> 16 & 15, rd = w >> 12 & 15, rs = w >> 8 & 15, rm = w & 15;
    const bool set = w >> 20 & 1;
    const uint32_t top = w >> 25 & 7;
    bool ok = true;

    if (top == 0 && (w & 0x90) == 0x90) {
        const uint32_t kind = w >> 5 & 3;
        if (kind == 0) {
            if (w >> 24 & 1) return Exec::other;   // exclusives and SWP
            const uint32_t op = w >> 21 & 7, a = c.r[rm], b = c.r[rs];
            if (op < 4) {   // MUL, MLA, UMAAL, MLS: the destination is in the Rn field
                if (op == 2) {
                    const uint64_t v = static_cast<uint64_t>(a) * b + c.r[rn] + c.r[rd];
                    c.r[rd] = static_cast<uint32_t>(v);
                    c.r[rn] = static_cast<uint32_t>(v >> 32);
                    return Exec::done;
                }
                const uint32_t v = op == 0 ? a * b : op == 1 ? a * b + c.r[rd] : c.r[rd] - a * b;
                c.r[rn] = v;
                if (set && op < 2) alu.nz(v);
                return Exec::done;
            }
            uint64_t v = op & 2 ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a)) * static_cast<int32_t>(b))
                                : static_cast<uint64_t>(a) * b;
            if (op & 1) v += static_cast<uint64_t>(c.r[rn]) << 32 | c.r[rd];
            c.r[rd] = static_cast<uint32_t>(v);
            c.r[rn] = static_cast<uint32_t>(v >> 32);
            if (set) c.cpsr = (c.cpsr & ~(kN | kZ)) | (v >> 63 ? kN : 0) | (v ? 0 : kZ);
            return Exec::done;
        }
        const bool pre = w >> 24 & 1, up = w >> 23 & 1, immediate = w >> 22 & 1, writeback = !pre || (w >> 21 & 1);
        const uint32_t offset = immediate ? (w >> 4 & 0xf0) | rm : c.r[rm];
        const uint32_t moved = up ? c.r[rn] + offset : c.r[rn] - offset, at = pre ? moved : c.r[rn];
        t.address = at;
        if (!set && kind != 1) {   // LDRD, STRD
            if (rd & 1 || rd == 14) return Exec::other;
            const uint32_t a = c.r[rd], b = c.r[rd + 1];
            if (kind == 2) {
                const uint32_t lo = mem32(at, &ok), hi = mem32(at + 4, &ok);
                if (!ok) return Exec::fault;
                if (writeback) c.r[rn] = moved;
                c.r[rd] = lo;
                c.r[rd + 1] = hi;
                return Exec::done;
            }
            store32(at, a, &ok);
            store32(at + 4, b, &ok);
            if (!ok) return Exec::fault;
            if (writeback) c.r[rn] = moved;
            return Exec::done;
        }
        if (rd == 15) return Exec::other;
        if (!set) {
            store16(at, static_cast<uint16_t>(c.r[rd]), &ok);
            if (!ok) return Exec::fault;
            if (writeback) c.r[rn] = moved;
            return Exec::done;
        }
        const uint32_t v = load_sized(at, kind == 2 ? 1 : 2, kind != 1, &ok);
        if (!ok) return Exec::fault;
        if (writeback) c.r[rn] = moved;
        c.r[rd] = v;
        return Exec::done;
    }

    if (top <= 1) {
        const uint32_t op = w >> 21 & 15;
        if ((op & 12) == 8 && !set) {   // the compare opcodes without S
            if (top == 1) {
                const uint32_t value = (w >> 4 & 0xf000) | (w & 0xfff);
                if (rd == 15) return Exec::other;
                if (op == 8) c.r[rd] = value;
                else if (op == 10) c.r[rd] = (c.r[rd] & 0xffff) | value << 16;
                else return Exec::other;
                return Exec::done;
            }
            const uint32_t low = w >> 4 & 15;
            if (low == 1 && op == 11) { c.r[rd] = c.r[rm] ? static_cast<uint32_t>(__builtin_clz(c.r[rm])) : 32; return Exec::done; }
            if (low == 5) {   // QADD, QSUB, QDADD, QDSUB
                int64_t n = static_cast<int32_t>(c.r[rn]);
                const int64_t m = static_cast<int32_t>(c.r[rm]);
                if (op & 2) n = static_cast<int32_t>(saturate(2 * n, INT32_MIN, INT32_MAX, c));
                c.r[rd] = saturate(op & 1 ? m - n : m + n, INT32_MIN, INT32_MAX, c);
                return Exec::done;
            }
            if ((low & 9) == 8) {   // halfword multiplies
                const int64_t n = op == 9 ? static_cast<int64_t>(static_cast<int32_t>(c.r[rm])) * half(c.r[rs], low & 4) >> 16
                                          : static_cast<int64_t>(half(c.r[rm], low & 2)) * half(c.r[rs], low & 4);
                if (op == 11 || (op == 9 && (low & 2))) { c.r[rn] = static_cast<uint32_t>(n); return Exec::done; }
                if (op == 10) {
                    const uint64_t v = (static_cast<uint64_t>(c.r[rn]) << 32 | c.r[rd]) + static_cast<uint64_t>(n);
                    c.r[rd] = static_cast<uint32_t>(v);
                    c.r[rn] = static_cast<uint32_t>(v >> 32);
                    return Exec::done;
                }
                const int64_t v = static_cast<int32_t>(n) + static_cast<int64_t>(static_cast<int32_t>(c.r[rd]));
                if (v != static_cast<int32_t>(v)) c.cpsr |= 1u << 27;
                c.r[rn] = static_cast<uint32_t>(v);
                return Exec::done;
            }
            return Exec::other;
        }
        const bool writes = (op & 12) != 8;
        if (writes && rd == 15) return Exec::other;
        bool carry = alu.carry();
        uint32_t b;
        if (top == 1) {
            const uint32_t by = (w >> 8 & 15) * 2;
            b = rotate_right(w & 0xff, by);
            if (by) carry = b >> 31;
        } else if (w >> 4 & 1) {
            b = Alu::shift(c.r[rm], w >> 5 & 3, c.r[rs] & 0xff, carry);
        } else {
            b = Alu::shift_immediate(c.r[rm], w >> 5 & 3, w >> 7 & 31, carry);
        }
        const uint32_t a = c.r[rn];
        uint32_t v = 0;
        bool logical = false;
        switch (op) {
            case 0: case 8: v = a & b; logical = true; break;
            case 1: case 9: v = a ^ b; logical = true; break;
            case 2: case 10: v = alu.sub(a, b, set); break;
            case 3: v = alu.sub(b, a, set); break;
            case 4: case 11: v = alu.add(a, b, 0, set); break;
            case 5: v = alu.add(a, b, alu.carry(), set); break;
            case 6: v = alu.add(a, ~b, alu.carry(), set); break;
            case 7: v = alu.add(b, ~a, alu.carry(), set); break;
            case 12: v = a | b; logical = true; break;
            case 13: v = b; logical = true; break;
            case 14: v = a & ~b; logical = true; break;
            default: v = ~b; logical = true; break;
        }
        if (logical && set) alu.logic(v, carry);
        if (writes) c.r[rd] = v;
        return Exec::done;
    }

    if (top == 3 && (w >> 4 & 1)) {   // media
        const uint32_t op = w >> 20 & 31, low = w >> 5 & 7;
        if (rd == 15 && (op < 16)) return Exec::other;
        if (op < 8) {
            if (!(op & 3) || low == 5 || low == 6) return Exec::other;
            c.r[rd] = parallel(low, op, c.r[rn], c.r[rm], c);
            return Exec::done;
        }
        if (op < 16) {
            if (low == 3) {
                if ((op & 3) == 1) return Exec::other;
                const uint32_t v = rotate_right(c.r[rm], (w >> 10 & 3) * 8);
                c.r[rd] = extend_add(op & 7, rn == 15 ? 0 : c.r[rn], v);
                return Exec::done;
            }
            if (!(low & 1)) {
                bool carry = false;
                const uint32_t v = Alu::shift_immediate(c.r[rm], w >> 5 & 2, w >> 7 & 31, carry);
                if (op == 8) {   // PKHBT, PKHTB
                    c.r[rd] = w >> 6 & 1 ? (c.r[rn] & 0xffff0000u) | (v & 0xffff) : (c.r[rn] & 0xffff) | (v & 0xffff0000u);
                    return Exec::done;
                }
                const int64_t x = static_cast<int32_t>(v);
                const uint32_t n = w >> 16 & 31;
                if ((op & 14) == 10) { c.r[rd] = saturate(x, -(int64_t{1} << n), (int64_t{1} << n) - 1, c); return Exec::done; }
                if ((op & 14) == 14) { c.r[rd] = saturate(x, 0, (int64_t{1} << n) - 1, c); return Exec::done; }
                return Exec::other;
            }
            if (op == 11 && low == 1) { c.r[rd] = reverse_bytes(c.r[rm]); return Exec::done; }
            if (op == 11 && low == 5) { c.r[rd] = rotate_right(reverse_bytes(c.r[rm]), 16); return Exec::done; }
            if (op == 15 && low == 1) { c.r[rd] = reverse_bits(c.r[rm]); return Exec::done; }
            if (op == 15 && low == 5) { c.r[rd] = static_cast<uint32_t>(sign_extend(rotate_right(reverse_bytes(c.r[rm]), 16), 16)); return Exec::done; }
            if (op == 8 && low == 5) {   // SEL
                uint32_t mask = 0;
                for (int i = 0; i < 4; ++i) if (c.cpsr >> (16 + i) & 1) mask |= 0xffu << (8 * i);
                c.r[rd] = (c.r[rn] & mask) | (c.r[rm] & ~mask);
                return Exec::done;
            }
            return Exec::other;
        }
        if ((op == 17 || op == 19) && low == 0) { c.r[rn] = divide(c.r[rm], c.r[rs], op == 17); return Exec::done; }
        if (op == 21 && (low < 2 || low > 5)) {   // SMMUL, SMMLA, SMMLS
            const int64_t product = static_cast<int64_t>(static_cast<int32_t>(c.r[rm])) * static_cast<int32_t>(c.r[rs]);
            uint64_t v = rd == 15 ? 0 : static_cast<uint64_t>(c.r[rd]) << 32;
            v = low > 5 ? v - static_cast<uint64_t>(product) : v + static_cast<uint64_t>(product);
            if (low & 1) v += 0x80000000u;
            c.r[rn] = static_cast<uint32_t>(v >> 32);
            return Exec::done;
        }
        if ((op & 30) == 26 && (low & 3) == 2) { c.r[rd] = bit_field(c.r[rm], w >> 7 & 31, (w >> 16 & 31) + 1, true); return Exec::done; }
        if ((op & 30) == 30 && (low & 3) == 2) { c.r[rd] = bit_field(c.r[rm], w >> 7 & 31, (w >> 16 & 31) + 1, false); return Exec::done; }
        if ((op & 30) == 28 && (low & 3) == 0) { c.r[rd] = insert_field(c.r[rd], rm == 15 ? 0 : c.r[rm], w >> 7 & 31, w >> 16 & 31); return Exec::done; }
        return Exec::other;
    }

    if (top == 2 || top == 3) {
        const bool pre = w >> 24 & 1, up = w >> 23 & 1, byte = w >> 22 & 1, writeback = !pre || (w >> 21 & 1);
        if (set && rd == 15) return Exec::other;
        bool carry = alu.carry();
        const uint32_t offset = top == 2 ? w & 0xfff : Alu::shift_immediate(c.r[rm], w >> 5 & 3, w >> 7 & 31, carry);
        const uint32_t moved = up ? c.r[rn] + offset : c.r[rn] - offset, at = pre ? moved : c.r[rn];
        t.address = at;
        if (set) {
            const uint32_t v = load_sized(at, byte ? 1 : 4, false, &ok);
            if (!ok) return Exec::fault;
            if (writeback) c.r[rn] = moved;
            c.r[rd] = v;
        } else {
            store_sized(at, byte ? 1 : 4, c.r[rd], &ok);
            if (!ok) return Exec::fault;
            if (writeback) c.r[rn] = moved;
        }
        return Exec::done;
    }

    if (top == 4) {
        const uint32_t list = w & 0xffff;
        if ((w >> 22 & 1) || (set && (list >> 15)) || !list || rn == 15) return Exec::other;
        const bool before = w >> 24 & 1, up = w >> 23 & 1;
        const uint32_t size = 4u * static_cast<uint32_t>(__builtin_popcount(list)), base = c.r[rn];
        const uint32_t start = up ? base + (before ? 4 : 0) : base - size + (before ? 0 : 4);
        return transfer_multiple(c, start, list, set, static_cast<int>(rn), w >> 21 & 1, up ? base + size : base - size, t);
    }
    return Exec::other;
}

// ---- T16 (`flags` is false inside an IT block; pc is the instruction's own address) ----
inline Exec exec_thumb16(Cpu& c, uint32_t h, uint32_t pc, bool flags, Transfer& t) {
    Alu alu{c};
    const uint32_t lo = h & 7, mid = h >> 3 & 7, hi = h >> 6 & 7, rt8 = h >> 8 & 7, imm5 = h >> 6 & 31, imm8 = h & 0xff;
    bool carry = alu.carry(), ok = true;
    auto memory = [&](uint32_t at, int size, bool is_signed, bool load, uint32_t reg) {
        t.address = at;
        if (load) {
            const uint32_t v = load_sized(at, size, is_signed, &ok);
            if (ok) c.r[reg] = v;
        } else {
            store_sized(at, size, c.r[reg], &ok);
        }
        return ok ? Exec::done : Exec::fault;
    };
    switch (h >> 12) {
        case 0:
        case 1: {
            if (h >> 11 == 3) {
                const uint32_t b = h >> 10 & 1 ? hi : c.r[hi];
                c.r[lo] = h >> 9 & 1 ? alu.sub(c.r[mid], b, flags) : alu.add(c.r[mid], b, 0, flags);
                return Exec::done;
            }
            const uint32_t v = Alu::shift_immediate(c.r[mid], h >> 11, imm5, carry);
            c.r[lo] = v;
            if (flags) alu.logic(v, carry);
            return Exec::done;
        }
        case 2:
            if (h >> 11 & 1) alu.sub(c.r[rt8], imm8, true);
            else { c.r[rt8] = imm8; if (flags) alu.nz(imm8); }
            return Exec::done;
        case 3:
            c.r[rt8] = h >> 11 & 1 ? alu.sub(c.r[rt8], imm8, flags) : alu.add(c.r[rt8], imm8, 0, flags);
            return Exec::done;
        case 4: {
            if (h >> 11 & 1) {
                t.address = ((pc + 4) & ~3u) + imm8 * 4;
                const uint32_t v = mem32(t.address, &ok);
                if (!ok) return Exec::fault;
                c.r[rt8] = v;
                return Exec::done;
            }
            if (h >> 10 & 1) {
                const uint32_t op = h >> 8 & 3, rd = lo | (h >> 4 & 8), rm = h >> 3 & 15;
                if (op == 3 || (rd == 15 && op != 1)) return Exec::other;
                const uint32_t b = rm == 15 ? pc + 4 : c.r[rm];
                if (op == 0) c.r[rd] += b;
                else if (op == 1) alu.sub(rd == 15 ? pc + 4 : c.r[rd], b, true);
                else c.r[rd] = b;
                return Exec::done;
            }
            const uint32_t op = h >> 6 & 15, a = c.r[lo], b = c.r[mid];
            uint32_t v;
            switch (op) {
                case 2: case 3: case 4: case 7:
                    v = Alu::shift(a, op == 7 ? 3 : op - 2, b & 0xff, carry);
                    c.r[lo] = v;
                    if (flags) alu.logic(v, carry);
                    return Exec::done;
                case 5: c.r[lo] = alu.add(a, b, alu.carry(), flags); return Exec::done;
                case 6: c.r[lo] = alu.add(a, ~b, alu.carry(), flags); return Exec::done;
                case 8: alu.nz(a & b); return Exec::done;
                case 9: c.r[lo] = alu.sub(0, b, flags); return Exec::done;
                case 10: alu.sub(a, b, true); return Exec::done;
                case 11: alu.add(a, b, 0, true); return Exec::done;
                case 0: v = a & b; break;
                case 1: v = a ^ b; break;
                case 12: v = a | b; break;
                case 13: v = a * b; break;
                case 14: v = a & ~b; break;
                default: v = ~b; break;
            }
            c.r[lo] = v;
            if (flags) alu.nz(v);
            return Exec::done;
        }
        case 5: {
            static const struct { int size; bool is_signed, load; } kinds[8] = {
                {4, false, false}, {2, false, false}, {1, false, false}, {1, true, true}, {4, false, true}, {2, false, true}, {1, false, true}, {2, true, true}};
            const auto& k = kinds[h >> 9 & 7];
            return memory(c.r[mid] + c.r[hi], k.size, k.is_signed, k.load, lo);
        }
        case 6: return memory(c.r[mid] + imm5 * 4, 4, false, h >> 11 & 1, lo);
        case 7: return memory(c.r[mid] + imm5, 1, false, h >> 11 & 1, lo);
        case 8: return memory(c.r[mid] + imm5 * 2, 2, false, h >> 11 & 1, lo);
        case 9: return memory(c.r[13] + imm8 * 4, 4, false, h >> 11 & 1, rt8);
        case 10: c.r[rt8] = (h >> 11 & 1 ? c.r[13] : (pc + 4) & ~3u) + imm8 * 4; return Exec::done;
        case 11: {
            const uint32_t op = h >> 8 & 15;
            if (op == 0) { c.r[13] = h >> 7 & 1 ? c.r[13] - (h & 127) * 4 : c.r[13] + (h & 127) * 4; return Exec::done; }
            if (op == 2) {
                static const uint32_t kinds[4] = {3, 2, 7, 6};
                c.r[lo] = extend_add(kinds[h >> 6 & 3], 0, c.r[mid]);
                return Exec::done;
            }
            if (op == 10) {
                const uint32_t kind = h >> 6 & 3, v = reverse_bytes(c.r[mid]);
                if (kind == 2) return Exec::other;
                c.r[lo] = kind == 0 ? v : kind == 1 ? rotate_right(v, 16) : static_cast<uint32_t>(sign_extend(rotate_right(v, 16), 16));
                return Exec::done;
            }
            if (op == 4 || op == 5) {
                const uint32_t list = imm8 | (op & 1) << 14, size = 4u * static_cast<uint32_t>(__builtin_popcount(list));
                return transfer_multiple(c, c.r[13] - size, list, false, 13, true, c.r[13] - size, t);
            }
            if (op == 12) {
                const uint32_t size = 4u * static_cast<uint32_t>(__builtin_popcount(imm8));
                return transfer_multiple(c, c.r[13], imm8, true, 13, true, c.r[13] + size, t);
            }
            return Exec::other;
        }
        case 12: {
            const bool load = h >> 11 & 1;
            const uint32_t size = 4u * static_cast<uint32_t>(__builtin_popcount(imm8));
            return transfer_multiple(c, c.r[rt8], imm8, load, static_cast<int>(rt8), !(load && (imm8 >> rt8 & 1)), c.r[rt8] + size, t);
        }
        default: return Exec::other;
    }
}

inline uint32_t thumb_immediate(uint32_t imm12, bool& carry) {
    const uint32_t byte = imm12 & 0xff;
    switch (imm12 >> 8) {
        case 0: return byte;
        case 1: return byte << 16 | byte;
        case 2: return byte << 24 | byte << 8;
        case 3: return byte * 0x01010101u;
        default: {
            const uint32_t v = rotate_right(0x80 | (byte & 0x7f), imm12 >> 7);
            carry = v >> 31;
            return v;
        }
    }
}

// The data-processing operation shared by the register and immediate forms.
inline Exec thumb_data(Cpu& c, uint32_t op, bool set, uint32_t rn, uint32_t rd, uint32_t b, bool carry) {
    Alu alu{c};
    const bool discard = rd == 15;
    if (discard && !(set && (op == 0 || op == 4 || op == 8 || op == 13))) return Exec::other;
    const uint32_t a = c.r[rn];
    uint32_t v;
    switch (op) {
        case 0: v = a & b; break;
        case 1: v = a & ~b; break;
        case 2: v = rn == 15 ? b : a | b; break;
        case 3: v = rn == 15 ? ~b : a | ~b; break;
        case 4: v = a ^ b; break;
        case 8: v = alu.add(a, b, 0, set); break;
        case 10: v = alu.add(a, b, alu.carry(), set); break;
        case 11: v = alu.add(a, ~b, alu.carry(), set); break;
        case 13: v = alu.sub(a, b, set); break;
        case 14: v = alu.sub(b, a, set); break;
        default: return Exec::other;
    }
    if (op < 8 && set) alu.logic(v, carry);
    if (!discard) c.r[rd] = v;
    return Exec::done;
}

// ---- T32 (`h` and `w` are the two halfwords, pc the instruction's own address) ----
inline Exec exec_thumb32(Cpu& c, uint32_t h, uint32_t w, uint32_t pc, Transfer& t) {
    Alu alu{c};
    const uint32_t rn = h & 15, rt = w >> 12 & 15, rd = w >> 8 & 15, rm = w & 15;
    const bool set = h >> 4 & 1;
    bool carry = alu.carry(), ok = true;

    if ((h & 0xfe40) == 0xe800) {   // LDM, STM
        const uint32_t mode = h >> 7 & 3, size = 4u * static_cast<uint32_t>(__builtin_popcount(w));
        if ((mode != 1 && mode != 2) || (set && (w >> 15)) || !w) return Exec::other;
        const uint32_t base = c.r[rn], moved = mode == 1 ? base + size : base - size;
        return transfer_multiple(c, mode == 1 ? base : moved, w, set, static_cast<int>(rn), h >> 5 & 1, moved, t);
    }
    if ((h & 0xfe40) == 0xe840) {   // LDRD, STRD
        if (!(h & 0x120)) return Exec::other;
        const uint32_t offset = (w & 0xff) * 4, base = rn == 15 ? (pc + 4) & ~3u : c.r[rn];
        const uint32_t moved = h >> 7 & 1 ? base + offset : base - offset;
        const Exec r = transfer_pair(c, h >> 8 & 1 ? moved : base, static_cast<int>(rt), static_cast<int>(rd), set, t);
        if (r == Exec::done && (h >> 5 & 1)) c.r[rn] = moved;
        return r;
    }
    if ((h & 0xfe00) == 0xea00) {   // register with a constant shift
        const uint32_t op = h >> 5 & 15, amount = (w >> 10 & 28) | (w >> 6 & 3);
        if (op == 6) {
            bool unused = false;
            const uint32_t v = Alu::shift_immediate(c.r[rm], w >> 4 & 2, amount, unused);
            c.r[rd] = w >> 5 & 1 ? (c.r[rn] & 0xffff0000u) | (v & 0xffff) : (c.r[rn] & 0xffff) | (v & 0xffff0000u);
            return Exec::done;
        }
        const uint32_t b = Alu::shift_immediate(c.r[rm], w >> 4 & 3, amount, carry);
        return thumb_data(c, op, set, rn, rd, b, carry);
    }
    if ((h & 0xf800) == 0xf000 && !(w >> 15)) {
        const uint32_t imm12 = (h >> 10 & 1) << 11 | (w >> 12 & 7) << 8 | (w & 0xff);
        if (!(h >> 9 & 1)) {
            const uint32_t b = thumb_immediate(imm12, carry);
            return thumb_data(c, h >> 5 & 15, set, rn, rd, b, carry);
        }
        if (rd == 15) return Exec::other;
        const uint32_t imm16 = rn << 12 | imm12, lsb = (w >> 10 & 28) | (w >> 6 & 3), width = w & 31;
        const uint32_t base = rn == 15 ? (pc + 4) & ~3u : c.r[rn];
        switch (h >> 4 & 31) {
            case 0: c.r[rd] = base + imm12; return Exec::done;
            case 10: c.r[rd] = base - imm12; return Exec::done;
            case 4: c.r[rd] = imm16; return Exec::done;
            case 12: c.r[rd] = (c.r[rd] & 0xffff) | imm16 << 16; return Exec::done;
            case 20: c.r[rd] = bit_field(c.r[rn], lsb, width + 1, true); return Exec::done;
            case 28: c.r[rd] = bit_field(c.r[rn], lsb, width + 1, false); return Exec::done;
            case 22: c.r[rd] = insert_field(c.r[rd], rn == 15 ? 0 : c.r[rn], lsb, width); return Exec::done;
            case 16: case 18: case 24: case 26: {   // SSAT, USAT
                const bool is_unsigned = h >> 7 & 1;
                if ((h >> 5 & 1) && !lsb) return Exec::other;   // the 16-bit lane forms
                bool unused = false;
                const int64_t x = static_cast<int32_t>(Alu::shift_immediate(c.r[rn], h >> 4 & 2, lsb, unused));
                c.r[rd] = is_unsigned ? saturate(x, 0, (int64_t{1} << width) - 1, c)
                                      : saturate(x, -(int64_t{1} << width), (int64_t{1} << width) - 1, c);
                return Exec::done;
            }
            default: return Exec::other;
        }
    }
    if ((h & 0xfe00) == 0xf800) {   // single transfers
        const uint32_t size_bits = h >> 5 & 3;
        const bool is_signed = h >> 8 & 1;
        if (size_bits == 3 || (set && rt == 15) || (is_signed && !set)) return Exec::other;
        const int size = 1 << size_bits;
        uint32_t at, moved = 0;
        bool writeback = false;
        if (rn == 15) {
            if (!set) return Exec::other;
            at = h >> 7 & 1 ? ((pc + 4) & ~3u) + (w & 0xfff) : ((pc + 4) & ~3u) - (w & 0xfff);
        } else if (h >> 7 & 1) {
            at = c.r[rn] + (w & 0xfff);
        } else if (w >> 11 & 1) {
            const uint32_t offset = w & 0xff;
            moved = w >> 9 & 1 ? c.r[rn] + offset : c.r[rn] - offset;
            at = w >> 10 & 1 ? moved : c.r[rn];
            writeback = w >> 8 & 1;
        } else if (!(w >> 6 & 63)) {
            at = c.r[rn] + (c.r[rm] << (w >> 4 & 3));
        } else {
            return Exec::other;
        }
        t.address = at;
        if (set) {
            const uint32_t v = load_sized(at, size, is_signed, &ok);
            if (!ok) return Exec::fault;
            if (writeback) c.r[rn] = moved;
            c.r[rt] = v;
        } else {
            store_sized(at, size, c.r[rt], &ok);
            if (!ok) return Exec::fault;
            if (writeback) c.r[rn] = moved;
        }
        return Exec::done;
    }
    if ((h & 0xff00) == 0xfa00 && (w & 0xf000) == 0xf000 && rd != 15) {
        const uint32_t op = h >> 4 & 15, low = w >> 4 & 15;
        if (low == 0 && op < 8) {
            const uint32_t v = Alu::shift(c.r[rn], op >> 1, c.r[rm] & 0xff, carry);
            c.r[rd] = v;
            if (set) alu.logic(v, carry);
            return Exec::done;
        }
        if (low >= 8 && op < 6) {
            static const uint32_t kinds[6] = {3, 7, 0, 4, 2, 6};
            c.r[rd] = extend_add(kinds[op], rn == 15 ? 0 : c.r[rn], rotate_right(c.r[rm], (low & 3) * 8));
            return Exec::done;
        }
        if (op >= 8 && low < 8) {
            static const uint32_t prefixes[8] = {1, 2, 3, 0, 5, 6, 7, 0};
            static const uint32_t ops[8] = {4, 0, 1, 8, 7, 3, 2, 8};
            if (!prefixes[low] || ops[op & 7] == 8) return Exec::other;
            c.r[rd] = parallel(ops[op & 7], prefixes[low], c.r[rn], c.r[rm], c);
            return Exec::done;
        }
        if (low < 8) return Exec::other;
        const uint32_t v = c.r[rm];
        switch (op << 2 | (low & 3)) {
            case 8 << 2 | 0: c.r[rd] = saturate(static_cast<int64_t>(static_cast<int32_t>(v)) + static_cast<int32_t>(c.r[rn]), INT32_MIN, INT32_MAX, c); return Exec::done;
            case 8 << 2 | 2: c.r[rd] = saturate(static_cast<int64_t>(static_cast<int32_t>(v)) - static_cast<int32_t>(c.r[rn]), INT32_MIN, INT32_MAX, c); return Exec::done;
            case 9 << 2 | 0: c.r[rd] = reverse_bytes(v); return Exec::done;
            case 9 << 2 | 1: c.r[rd] = rotate_right(reverse_bytes(v), 16); return Exec::done;
            case 9 << 2 | 2: c.r[rd] = reverse_bits(v); return Exec::done;
            case 9 << 2 | 3: c.r[rd] = static_cast<uint32_t>(sign_extend(rotate_right(reverse_bytes(v), 16), 16)); return Exec::done;
            case 11 << 2 | 0: c.r[rd] = v ? static_cast<uint32_t>(__builtin_clz(v)) : 32; return Exec::done;
            default: return Exec::other;
        }
    }
    if ((h & 0xff80) == 0xfb00 && rd != 15) {
        const uint32_t op = h >> 4 & 7, low = w >> 4 & 15, a = c.r[rn], b = c.r[rm], add = rt == 15 ? 0 : c.r[rt];
        if (op == 0 && low < 2) { c.r[rd] = low ? add - a * b : a * b + add; return Exec::done; }
        if ((op == 1 || op == 3) && low < 4) {   // SMLA<x><y>, SMLAW<y>
            const int64_t n = op == 1 ? static_cast<int64_t>(half(a, low & 2)) * half(b, low & 1)
                                      : static_cast<int64_t>(static_cast<int32_t>(a)) * half(b, low & 1) >> 16;
            const int64_t v = static_cast<int32_t>(n) + static_cast<int64_t>(static_cast<int32_t>(add));
            if (rt != 15 && v != static_cast<int32_t>(v)) c.cpsr |= 1u << 27;
            c.r[rd] = static_cast<uint32_t>(v);
            return Exec::done;
        }
        if ((op == 5 || op == 6) && low < 2) {   // SMMLA, SMMLS
            const auto product = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a)) * static_cast<int32_t>(b));
            uint64_t v = static_cast<uint64_t>(add) << 32;
            v = op == 6 ? v - product : v + product;
            if (low) v += 0x80000000u;
            c.r[rd] = static_cast<uint32_t>(v >> 32);
            return Exec::done;
        }
        return Exec::other;
    }
    if ((h & 0xff80) == 0xfb80) {
        const uint32_t op = h >> 4 & 7, low = w >> 4 & 15, a = c.r[rn], b = c.r[rm];
        if ((op == 1 || op == 3) && low == 15) { c.r[rd] = divide(a, b, op == 1); return Exec::done; }
        const bool plain = low == 0 && (op == 0 || op == 2 || op == 4 || op == 6);
        if (!plain && !(op == 6 && low == 6)) return Exec::other;
        uint64_t v = op & 2 || low == 6 ? static_cast<uint64_t>(a) * b
                                        : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a)) * static_cast<int32_t>(b));
        if (low == 6) v += static_cast<uint64_t>(c.r[rt]) + c.r[rd];
        else if (op & 4) v += static_cast<uint64_t>(c.r[rd]) << 32 | c.r[rt];
        c.r[rt] = static_cast<uint32_t>(v);
        c.r[rd] = static_cast<uint32_t>(v >> 32);
        return Exec::done;
    }
    return Exec::other;
}

// ---- VFP and NEON register moves and transfers, in the A32 encoding (T32 words are converted by the caller) ----
inline int vfp_single(uint32_t field, uint32_t low) { return static_cast<int>(field << 1 | low); }

// The constant a NEON modified immediate stands for; `op` is its bit 5.
inline uint64_t neon_immediate(uint32_t cmode, uint32_t op, uint32_t imm8) {
    auto both = [](uint64_t v) { return v << 32 | v; };
    if (cmode < 8) return both(static_cast<uint64_t>(imm8) << (8 * (cmode >> 1)));
    if (cmode < 12) { const uint64_t v = static_cast<uint64_t>(imm8) << (8 * (cmode >> 1 & 1)); return both(v << 16 | v); }
    if (cmode == 12) return both(static_cast<uint64_t>(imm8) << 8 | 0xff);
    if (cmode == 13) return both(static_cast<uint64_t>(imm8) << 16 | 0xffff);
    if (cmode == 14 && !op) return imm8 * 0x0101010101010101ull;
    if (cmode == 14) {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) if (imm8 >> i & 1) v |= 0xffull << (8 * i);
        return v;
    }
    const uint32_t f = (imm8 & 0x80) << 24 | (imm8 & 0x40 ? 0x3e000000u : 0x40000000u) | (imm8 & 0x3f) << 19;
    return both(f);
}

inline Exec exec_vector_move(Cpu& c, uint32_t w, Transfer& t) {
    const uint32_t rn = w >> 16 & 15, rt = w >> 12 & 15, rm = w & 15;
    const bool load = w >> 20 & 1;
    bool ok = true;

    if ((w & 0x0e000e00) == 0x0c000a00) {
        const bool wide = w >> 8 & 1;
        const uint32_t bit22 = w >> 22 & 1;
        if ((w & 0x0fe00000) == 0x0c400000) {   // VMOV between two core registers and one double or two singles
            if ((w & 0xd0) != 0x10) return Exec::other;
            const uint32_t m = w >> 5 & 1;
            if (wide) {
                uint64_t& d = c.d[m << 4 | rm];
                if (load) { c.r[rt] = static_cast<uint32_t>(d); c.r[rn] = static_cast<uint32_t>(d >> 32); }
                else d = static_cast<uint64_t>(c.r[rn]) << 32 | c.r[rt];
            } else {
                const int s = vfp_single(rm, m);
                if (load) { c.r[rt] = vfp_s(c, s); c.r[rn] = vfp_s(c, s + 1); }
                else { vfp_set_s(c, s, c.r[rt]); vfp_set_s(c, s + 1, c.r[rn]); }
            }
            return Exec::done;
        }
        const bool pre = w >> 24 & 1, up = w >> 23 & 1, writeback = w >> 21 & 1;
        if (!pre && !up) return Exec::other;
        const bool single_transfer = pre && !writeback;
        const uint32_t bytes = (w & 0xff) * 4, base = rn == 15 ? c.r[15] & ~3u : c.r[rn];
        uint32_t at = single_transfer ? (up ? base + bytes : base - bytes) : pre ? base - bytes : base;
        const uint32_t count = single_transfer ? 1 : wide ? (w & 0xff) / 2 : w & 0xff;
        uint32_t reg = wide ? bit22 << 4 | rt : static_cast<uint32_t>(vfp_single(rt, bit22));
        for (uint32_t i = 0; i < count && reg < 32; ++i, ++reg, at += wide ? 8 : 4) {
            t.address = at;
            if (load) {
                const uint32_t lo = mem32(at, &ok), hi = wide ? mem32(at + 4, &ok) : 0;
                if (!ok) return Exec::fault;
                if (wide) c.d[reg] = static_cast<uint64_t>(hi) << 32 | lo;
                else vfp_set_s(c, static_cast<int>(reg), lo);
            } else {
                store32(at, wide ? static_cast<uint32_t>(c.d[reg]) : vfp_s(c, static_cast<int>(reg)), &ok);
                if (wide) store32(at + 4, static_cast<uint32_t>(c.d[reg] >> 32), &ok);
                if (!ok) return Exec::fault;
            }
        }
        if (!single_transfer && writeback) c.r[rn] = pre ? base - bytes : base + bytes;
        return Exec::done;
    }

    if ((w & 0x0f000e10) == 0x0e000a10) {
        if (!(w >> 8 & 1)) {   // VMOV between a core register and a single
            if ((w & 0x00e00000) || rt == 15) return Exec::other;
            const int s = vfp_single(rn, w >> 7 & 1);
            if (load) c.r[rt] = vfp_s(c, s);
            else vfp_set_s(c, s, c.r[rt]);
            return Exec::done;
        }
        if (rt == 15) return Exec::other;
        uint64_t& d = c.d[(w >> 7 & 1) << 4 | rn];
        const uint32_t op = (w >> 21 & 3) << 2 | (w >> 5 & 3);
        if (!load && (w >> 23 & 1)) {   // VDUP from a core register
            if (w & 0x40) return Exec::other;
            const uint32_t size = (w >> 22 & 1) << 1 | (w >> 5 & 1), v = c.r[rt];
            if (size == 3) return Exec::other;
            const uint64_t lane = size == 2 ? (v & 0xff) * 0x0101010101010101ull : size == 1 ? (v & 0xffff) * 0x0001000100010001ull : static_cast<uint64_t>(v) << 32 | v;
            d = lane;
            if (w >> 21 & 1) (&d)[1] = lane;
            return Exec::done;
        }
        int bits, shift;
        if (op & 8) { bits = 8; shift = 8 * static_cast<int>(op & 7); }
        else if (op & 1) { bits = 16; shift = 16 * static_cast<int>((op >> 1 & 3)); }
        else if (!(op & 2)) { bits = 32; shift = 32 * static_cast<int>(op >> 2 & 1); }
        else return Exec::other;
        const uint64_t mask = (bits == 32 ? 0xffffffffull : (1ull << bits) - 1) << shift;
        if (load) {
            const auto v = static_cast<uint32_t>((d & mask) >> shift);
            c.r[rt] = bits == 32 || (w >> 23 & 1) ? v : static_cast<uint32_t>(sign_extend(v, bits));
        } else {
            d = (d & ~mask) | (static_cast<uint64_t>(c.r[rt]) << shift & mask);
        }
        return Exec::done;
    }

    const uint32_t vd = (w >> 22 & 1) << 4 | rt, vn = (w >> 7 & 1) << 4 | rn, vm = (w >> 5 & 1) << 4 | rm;
    if ((w & 0xfe800f10) == 0xf2000110) {   // bitwise, register
        for (uint32_t i = 0; i <= (w >> 6 & 1); ++i) {
            const uint64_t n = c.d[(vn + i) & 31], m = c.d[(vm + i) & 31];
            uint64_t& d = c.d[(vd + i) & 31];
            switch ((w >> 24 & 1) << 2 | (w >> 20 & 3)) {
                case 0: d = n & m; break;
                case 1: d = n & ~m; break;
                case 2: d = n | m; break;
                case 3: d = n | ~m; break;
                case 4: d = n ^ m; break;
                case 5: d = (n & d) | (m & ~d); break;
                case 6: d = (n & m) | (d & ~m); break;
                default: d = (n & ~m) | (d & m); break;
            }
        }
        return Exec::done;
    }
    if ((w & 0xfeb80090) == 0xf2800010) {   // one register and a modified immediate
        const uint32_t cmode = w >> 8 & 15, op = w >> 5 & 1;
        if (cmode == 15 && op) return Exec::other;
        const uint64_t v = neon_immediate(cmode, op, (w >> 24 & 1) << 7 | (w >> 12 & 0x70) | (w & 15));
        const bool merge = cmode < 12 && (cmode & 1);
        for (uint32_t i = 0; i <= (w >> 6 & 1); ++i) {
            uint64_t& d = c.d[(vd + i) & 31];
            if (merge) d = op ? d & ~v : d | v;
            else d = op && cmode != 14 ? ~v : v;
        }
        return Exec::done;
    }
    if ((w & 0xff900000) == 0xf4000000 || (w & 0xff900000) == 0xf4800000) {   // VLD1, VST1
        const bool to_register = w >> 21 & 1;
        const uint32_t kind = w >> 8 & 15;
        uint32_t at = c.r[rn], bytes;
        auto byte_lane = [&](uint32_t reg, int index) {
            uint64_t& d = c.d[reg & 31];
            if (to_register) d = (d & ~(0xffull << (8 * index))) | static_cast<uint64_t>(mem8(at, &ok)) << (8 * index);
            else store8(at, static_cast<uint8_t>(d >> (8 * index)), &ok);
            ++at;
        };
        t.address = at;
        if (!(w >> 23 & 1)) {
            const int count = kind == 7 ? 1 : kind == 10 ? 2 : kind == 6 ? 3 : kind == 2 ? 4 : 0;
            if (!count) return Exec::other;
            bytes = 8u * static_cast<uint32_t>(count);
            for (int r = 0; r < count; ++r) for (int i = 0; i < 8; ++i) byte_lane(vd + static_cast<uint32_t>(r), i);
        } else {
            const uint32_t size = kind >> 2, align = w >> 4 & 15;
            if (size == 3 || (kind & 3)) return Exec::other;
            bytes = 1u << size;
            const int first = static_cast<int>((align >> (size + 1)) << size);
            for (uint32_t i = 0; i < bytes; ++i) byte_lane(vd, first + static_cast<int>(i));
        }
        if (!ok) return Exec::fault;
        if (rm != 15) c.r[rn] += rm == 13 ? bytes : c.r[rm];
        return Exec::done;
    }
    return Exec::other;
}
// The A32 form of a T32 coprocessor or Advanced SIMD word, or 0.
inline uint32_t vector_word(uint32_t h, uint32_t w) {
    const uint32_t t = h << 16 | w;
    if ((h & 0xef00) == 0xef00) return (t & 0x00ffffff) | 0xf2000000 | (t >> 28 & 1) << 24;
    if ((h & 0xff10) == 0xf900) return (t & 0x00ffffff) | 0xf4000000;
    if ((h & 0xfe00) == 0xee00 || (h & 0xfe00) == 0xec00) return t;
    return 0;
}
