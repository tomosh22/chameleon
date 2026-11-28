#include "cml/core/guard_code.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "cml/core/imgrel_site.h"
#include "cml/util/format.h"
// The agent's instruction-length decoder, compiled into the broker unchanged (ADR-0042 decision 3, as imgrel_site.cpp).
#include "hook/length_decoder.h"

namespace cml::core::bind {

namespace lde = cml::agent::hook;

namespace {

constexpr std::uint32_t kNone = 0xFFFFFFFFu;

// The operands of one legacy-encoded instruction, as far as this reader needs them.
struct Ops {
    bool ok = false;            // parsed (legacy encoding, layout checked against the decoder)
    bool p66 = false;           // operand-size prefix
    bool other_prefix = false;  // F0, F2, F3, a segment override or 67
    bool simd_prefix = false;   // only F2 / F3 among them (the mandatory prefixes of SSE instructions)
    bool f3 = false;            // an F3 among them
    bool f2 = false;            // an F2 among them
    std::uint8_t rex = 0;
    bool map0f = false;         // the two-byte map (0F xx)
    // WP-65 (R-73): a three-byte opcode (0F 38 xx or 0F 3A xx; `op` is its last byte). `ok` stays false for them, so that no
    // rule written for the one- and two-byte maps reads one; `ok3` says its ModRM was parsed (reads_only and the operand
    // checks read them).
    std::uint8_t map3 = 0;
    bool ok3 = false;
    std::uint8_t op = 0;
    bool has_modrm = false;
    std::uint8_t mod = 0;
    std::uint8_t reg = 0;  // ModRM.reg with REX.R
    std::uint8_t rm = 0;   // ModRM.rm with REX.B
    bool riprel = false;
    std::uint32_t disp_at = 0;  // where a RIP-relative disp32 starts in the instruction
    std::uint32_t imm_len = 0;
    std::int64_t imm = 0;  // the immediate, sign-extended
};

std::int64_t read_signed(const std::uint8_t* p, std::uint32_t n) {
    std::uint64_t v = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        v |= static_cast<std::uint64_t>(p[k]) << (8 * k);
    }
    if (n < 8 && n > 0 && (v >> (8 * n - 1)) != 0) {
        v |= ~0ull << (8 * n);
    }
    return static_cast<std::int64_t>(v);
}

bool is_other_prefix(std::uint8_t b) {
    switch (b) {
        case 0x26: case 0x2E: case 0x36: case 0x3E: case 0x64: case 0x65: case 0x67: case 0xF0: case 0xF2: case 0xF3:
            return true;
        default:
            return false;
    }
}

Ops parse_ops(const std::uint8_t* p, std::uint32_t len, const lde::DecodeResult& r) {
    Ops o;
    // (parse_layout reads a ModRM for every opcode it does not know to have none, so its verdict is checked only for the
    // instructions read with a ModRM below.)
    const InsnLayout lay = parse_layout(p, len, r.disp_offset, r.disp_size);
    std::uint32_t i = 0;
    for (; i < len; ++i) {
        const std::uint8_t b = p[i];
        if (b == 0x66) {
            o.p66 = true;
            o.rex = 0;
        } else if (is_other_prefix(b)) {
            o.simd_prefix = (b == 0xF2 || b == 0xF3) && (!o.other_prefix || o.simd_prefix);
            o.f3 = o.f3 || b == 0xF3;
            o.f2 = o.f2 || b == 0xF2;
            o.other_prefix = true;
            o.rex = 0;
        } else if ((b & 0xF0) == 0x40) {
            o.rex = b;
        } else {
            break;
        }
    }
    if (i >= len) {
        return o;
    }
    if (p[i] == 0x0F) {
        ++i;
        if (i >= len) {
            return o;
        }
        if (p[i] == 0x38 || p[i] == 0x3A) {
            o.map3 = p[i];
            ++i;
            if (i >= len) {
                return o;
            }
        } else {
            o.map0f = true;
        }
    }
    o.op = p[i];
    // Opcodes without ModRM that this reader looks at: or/and/cmp/test al|eax, imm, nop and the direct branches; parse_layout
    // pretends a ModRM for some of them, so their immediate is taken from the end of the instruction instead.
    const bool no_modrm = !o.map0f && o.map3 == 0 && (o.op == 0x0C || o.op == 0x0D || o.op == 0x24 || o.op == 0x25 || o.op == 0x3C || o.op == 0x3D || o.op == 0xA8 ||
                                       o.op == 0xA9 || o.op == 0x90 || (o.op >= 0x70 && o.op <= 0x7F) || o.op == 0xEB || o.op == 0xE8 || o.op == 0xE9 ||
                                       (o.op >= 0xE0 && o.op <= 0xE3));
    const bool jcc32 = o.map0f && o.op >= 0x80 && o.op <= 0x8F;
    if (no_modrm || jcc32) {
        std::uint32_t n = 0;
        if (jcc32) {
            n = 4;
        } else if (o.op == 0x90) {
            n = 0;
        } else if (o.op == 0x0C || o.op == 0x24 || o.op == 0x3C || o.op == 0xA8 || (o.op >= 0x70 && o.op <= 0x7F) || o.op == 0xEB || (o.op >= 0xE0 && o.op <= 0xE3)) {
            n = 1;
        } else if (o.op == 0x0D || o.op == 0x25 || o.op == 0x3D || o.op == 0xA9) {
            n = o.p66 ? 2u : 4u;
        } else {
            n = 4;  // E8, E9
        }
        if (len != i + 1 + n) {
            return o;
        }
        o.imm_len = n;
        o.imm = n == 0 ? 0 : read_signed(p + len - n, n);
        o.ok = r.disp_size == 0;
        return o;
    }
    if (!lay.known || lay.vex) {
        return o;
    }
    o.has_modrm = lay.has_modrm;
    if (o.has_modrm) {
        if (i + 1 >= len) {
            return o;
        }
        const std::uint8_t m = p[i + 1];
        o.mod = static_cast<std::uint8_t>(m >> 6);
        o.reg = static_cast<std::uint8_t>(((m >> 3) & 7u) | ((o.rex & 0x04) != 0 ? 8u : 0u));
        o.rm = static_cast<std::uint8_t>((m & 7u) | ((o.rex & 0x01) != 0 ? 8u : 0u));
        o.riprel = o.mod == 0 && (m & 7u) == 5u;
        if (o.riprel) {
            o.disp_at = i + 2;
        }
    }
    if (lay.immediate_start < len) {
        o.imm_len = len - lay.immediate_start;
        if (o.imm_len == 1 || o.imm_len == 2 || o.imm_len == 4 || o.imm_len == 8) {
            o.imm = read_signed(p + lay.immediate_start, o.imm_len);
        }
    }
    if (o.map3 != 0) {
        o.ok3 = o.has_modrm;  // every 0F 38 / 0F 3A opcode has a ModRM
        return o;
    }
    o.ok = true;
    return o;
}


// What one use of the guard does.
enum class Use : std::uint8_t { None, Read, Claim, Release, Header, Footer, Abort };

struct Insn {
    std::uint32_t start = 0;
    std::uint8_t length = 0;
    std::uint8_t flags = 0;
    Ops ops;
    std::vector<std::uint32_t> relocs;  // indices into the section's sorted relocations
    Use use = Use::None;
    std::uint32_t bits = 0;               // Claim: the bit set
    std::int64_t guard_at = 0;            // a use of the guard: the offset into it
    std::uint32_t jump_to = kNone;        // a direct branch inside the section: its target
    std::uint32_t claim_reg = kNone;      // a claim stored from a register: that register (byte registers without REX | 0x100)
    std::uint32_t claim_width = 0;        // ... and the width of the store
    bool abort_jmp = false;               // Abort: by a tail jump (E9, FF /4), not a call that returns
};

std::string hex_bytes(std::span<const std::byte> data, std::uint32_t offset, std::uint32_t count) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    for (std::uint32_t i = 0; i < count && static_cast<std::uint64_t>(offset) + i < data.size(); ++i) {
        const std::uint8_t b = std::to_integer<std::uint8_t>(data[offset + i]);
        if (!out.empty()) {
            out.push_back(' ');
        }
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 0xF]);
    }
    return out;
}

// Function padding: int3, nop, and the multi-byte nops (0F 1F, with 66 prefixes).
bool is_padding_bytes(const std::uint8_t* p, std::uint32_t len) {
    std::uint32_t i = 0;
    while (i < len && p[i] == 0x66) {
        ++i;
    }
    if (i < len && (p[i] == 0xCC || p[i] == 0x90)) {
        return i + 1 == len;
    }
    if (i + 1 < len && p[i] == 0x2E) {
        ++i;  // cs: in `nopw %cs:(...)`
    }
    return i + 1 < len && p[i] == 0x0F && p[i + 1] == 0x1F;
}

bool single_bit(std::uint64_t v) { return v != 0 && (v & (v - 1)) == 0 && v <= 0xFFFFFFFFull; }

// The register an `or` / `and` / `bts` / `btr` of an immediate writes, when that is all the instruction does (else kNone):
// `out_bits` = the immediate's bits (bts/btr: the one bit), `width` the operand width in bytes. bts/btr: only the 32-bit
// form with a bit below 32 (a 66 or REX.W form, or a larger bit number, is not read).
std::uint32_t reg_op_with_immediate(const Ops& o, bool want_or, std::uint64_t& out_bits, std::uint32_t& width) {
    if (!o.ok || o.other_prefix) {
        return kNone;
    }
    const bool rex_w = (o.rex & 0x08) != 0;
    width = rex_w ? 8u : (o.p66 ? 2u : 4u);
    const unsigned ext = want_or ? 1u : 4u;
    if (!o.map0f && (o.op == 0x81 || o.op == 0x83) && o.has_modrm && o.mod == 3 && (o.reg & 7u) == ext) {
        out_bits = static_cast<std::uint64_t>(o.imm) & (width == 8 ? ~0ull : ((1ull << (8 * width)) - 1));
        return o.rm;
    }
    if (!o.map0f && o.op == 0x80 && o.has_modrm && o.mod == 3 && (o.reg & 7u) == ext) {
        width = 1;
        out_bits = static_cast<std::uint64_t>(o.imm) & 0xFFu;
        return o.rex != 0 ? o.rm : static_cast<std::uint32_t>(o.rm | 0x100u);  // no REX: 4..7 are ah..bh (marked)
    }
    if (!o.map0f && o.op == (want_or ? 0x0D : 0x25) && !rex_w) {
        out_bits = static_cast<std::uint64_t>(o.imm) & ((1ull << (8 * width)) - 1);
        return 0;
    }
    if (!o.map0f && o.op == (want_or ? 0x0C : 0x24)) {
        width = 1;
        out_bits = static_cast<std::uint64_t>(o.imm) & 0xFFu;
        return o.rex != 0 ? 0u : 0x100u;
    }
    if (o.map0f && o.op == 0xBA && o.has_modrm && o.mod == 3 && (o.reg & 7u) == (want_or ? 5u : 6u)) {
        const std::uint64_t bit = static_cast<std::uint64_t>(o.imm) & 0xFFu;
        if (rex_w || o.p66 || bit >= 32) {
            return kNone;
        }
        out_bits = 1ull << bit;
        return o.rm;
    }
    return kNone;
}

// The three-byte maps (WP-65, R-73): the SSSE3 / SSE4 / AES / SHA / GFNI forms whose destination is a register and whose
// memory operand is only a source. Not read as pure reads: the stores (0F 3A 14..17 pextrb / pextrw / pextrd / extractps,
// 0F 38 F1 movbe m, r), wrss / wruss (0F 38 F5, and F6 without 66 / F3), the privileged 0F 38 80..82, and any F2 / F3 form
// but crc32 (F2 0F 38 F0 / F1) and adox (F3 0F 38 F6).
bool three_byte_reads_only(const Ops& o) {
    if (!o.ok3 || !o.has_modrm || (o.other_prefix && !o.simd_prefix)) {
        return false;
    }
    const std::uint8_t b = o.op;
    if (o.map3 == 0x38) {
        if (b == 0xF0) {
            return true;  // movbe r, m (a load); with F2 crc32 r, m8
        }
        if (b == 0xF1) {
            return o.f2;  // F2: crc32 r, m (without it movbe m, r: a store)
        }
        if (b == 0xF6) {
            return (o.p66 && !o.simd_prefix) || (o.f3 && !o.f2);  // adcx / adox r, m (with neither: wrss, a store)
        }
        if (o.simd_prefix) {
            return false;
        }
        return b <= 0x0B ||                                          // pshufb, phadd*, pmaddubsw, phsub*, psign*, pmulhrsw
               b == 0x10 || b == 0x14 || b == 0x15 || b == 0x17 ||  // pblendvb, blendvps / blendvpd, ptest
               (b >= 0x1C && b <= 0x1E) ||                           // pabsb / pabsw / pabsd
               (b >= 0x20 && b <= 0x25) ||                           // pmovsx*
               (b >= 0x28 && b <= 0x2B) ||                           // pmuldq, pcmpeqq, movntdqa (a load), packusdw
               (b >= 0x30 && b <= 0x35) ||                           // pmovzx*
               (b >= 0x37 && b <= 0x41) ||                           // pcmpgtq, pmin* / pmax*, pmulld, phminposuw
               (b >= 0xC8 && b <= 0xCD) ||                           // sha1nexte, sha1msg1/2, sha256rnds2, sha256msg1/2
               b == 0xCF ||                                          // gf2p8mulb
               (b >= 0xDB && b <= 0xDF);                             // aesimc, aesenc, aesenclast, aesdec, aesdeclast
    }
    if (o.simd_prefix) {
        return false;
    }
    return (b >= 0x08 && b <= 0x0F) ||           // roundps/pd/ss/sd, blendps/pd, pblendw, palignr
           (b >= 0x20 && b <= 0x22) ||           // pinsrb, insertps, pinsrd/q (the memory is the source)
           (b >= 0x40 && b <= 0x42) ||           // dpps, dppd, mpsadbw
           b == 0x44 ||                          // pclmulqdq
           (b >= 0x60 && b <= 0x63) ||           // pcmpestrm/i, pcmpistrm/i
           b == 0xCC || b == 0xCE || b == 0xCF ||  // sha1rnds4, gf2p8affineqb / gf2p8affineinvqb
           b == 0xDF;                            // aeskeygenassist
}

// The two-byte map (0F xx) forms read as pure reads beyond review round 3's list (WP-65, R-73): cmovcc, the SSE / SSE2
// integer and shuffle forms with a register destination, ldmxcsr. Not read: 0F D6 (66: movq m64, xmm, a store), D7 / F7 /
// C5 (register-only, or maskmovq / maskmovdqu, which writes [rdi]), E7 (movntq / movntdq, a store), and the stores 11, 13,
// 17, 29, 2B, 7F, C3.
bool two_byte_reads_only_r73(const Ops& o) {
    const std::uint8_t b = o.op;
    if (b >= 0x40 && b <= 0x4F) {
        return !o.other_prefix;  // cmovcc r, m
    }
    if (b == 0xAE) {
        return (o.reg & 7u) == 2u && !o.other_prefix && !o.p66;  // ldmxcsr m32
    }
    return b == 0x14 || b == 0x15 ||    // unpcklps/pd, unpckhps/pd
           b == 0x52 || b == 0x53 ||    // rsqrtps/ss, rcpps/ss
           (b >= 0x60 && b <= 0x6E) ||  // punpck*, pcmpgt*, pack*, movd / movq xmm|mm, m
           b == 0x70 ||                 // pshufw / pshufd / pshufhw / pshuflw
           (b >= 0x74 && b <= 0x76) ||  // pcmpeqb / w / d
           b == 0x7C || b == 0x7D ||    // haddpd/ps, hsubpd/ps
           b == 0xC4 || b == 0xC6 ||    // pinsrw r, m16; shufps / shufpd
           (b >= 0xD0 && b <= 0xD5) ||  // addsubpd/ps, psrlw/d/q, paddq, pmullw
           (b >= 0xD8 && b <= 0xE5) ||  // psubus*, pminub, pand, paddus*, pmaxub, pandn, pavg*, psra*, pmulh*
           (b >= 0xE8 && b <= 0xF6) ||  // psubs*, pminsw, por, padds*, pmaxsw, pxor, lddqu, psll*, pmuludq, pmaddwd, psadbw
           (b >= 0xF8 && b <= 0xFE);    // psub*, padd*
}

// Does the instruction only READ the memory its ModRM operand names? Review round 2: the test is inverted, so that an
// instruction counts as a write of the candidate it references unless it is on this explicit list of pure reads: mov /
// movzx / movsx / movsxd loads, cmp, test, bt, the ALU and imul forms that read memory into a register, and the SSE loads
// (movups/movss/movsd, movaps, movlps/movhps, movq/movdqa/movdqu, F3 movq, comiss/ucomiss). Anything else (a store, a
// read-modify-write, cmpxchg8b/16b, shld/shrd, stmxcsr, fxsave/xsave, an x87 store, lea, ...) is a write. WP-65 (R-73)
// adds the remaining pure reads: the x87 loads fld m80 / fild m16 / fbld m80, fldcw / fldenv / frstor and the x87
// arithmetic with a memory source, mul / imul / div / idiv m, push m, cmovcc, the SSE / SSE2 integer forms, ldmxcsr and the
// three-byte maps.
bool reads_only(const Ops& o) {
    if (o.map3 != 0) {
        return three_byte_reads_only(o);
    }
    if (!o.ok || !o.has_modrm) {
        return false;
    }
    const unsigned r = o.reg & 7u;
    if (!o.map0f) {
        if (o.other_prefix) {
            return false;
        }
        switch (o.op) {
            case 0x8A: case 0x8B: case 0x63:                                   // mov r, m; movsxd
            case 0x38: case 0x39: case 0x3A: case 0x3B:                         // cmp
            case 0x84: case 0x85:                                               // test
            case 0x02: case 0x03: case 0x0A: case 0x0B: case 0x12: case 0x13:   // add/or/adc r, m
            case 0x1A: case 0x1B: case 0x22: case 0x23: case 0x2A: case 0x2B:   // sbb/and/sub r, m
            case 0x32: case 0x33: case 0x69: case 0x6B:                         // xor r, m; imul r, m, imm
                return true;
            case 0x80: case 0x81: case 0x83:
                return r == 7;  // cmp m, imm
            case 0xF6: case 0xF7:
                return r == 0 || r >= 4;  // test m, imm; mul / imul / div / idiv m (the result goes to rax / rdx)
            case 0xD8: case 0xDA: case 0xDC: case 0xDE:
                return true;  // x87 fadd .. fdivr m32fp / m64fp, fiadd .. fidivr m32int / m16int (the result is st(0))
            case 0xD9:
                return r == 0 || r == 4 || r == 5;  // fld m32, fldenv, fldcw
            case 0xDB:
                return r == 0 || r == 5;  // fild m32, fld m80
            case 0xDD:
                return r == 0 || r == 4;  // fld m64, frstor
            case 0xDF:
                return r == 0 || r == 4 || r == 5;  // fild m16, fbld m80, fild m64
            case 0xFF:
                return r == 6;  // push m
            default:
                return false;
        }
    }
    if (o.other_prefix && !o.simd_prefix) {
        return false;
    }
    switch (o.op) {
        case 0xB6: case 0xB7: case 0xBE: case 0xBF: case 0xAF: case 0xA3:  // movzx, movsx, imul r, m, bt m, r
            return !o.other_prefix;
        case 0xBA:
            return r == 4 && !o.other_prefix;  // bt m, imm
        case 0x10: case 0x12: case 0x16: case 0x28: case 0x6F: case 0x2E: case 0x2F:
            return true;  // SSE loads and compares (with or without 66 / F2 / F3)
        case 0x51: case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F:  // sqrt, add, mul, sub, min, div, max
        case 0x54: case 0x55: case 0x56: case 0x57:                                    // and, andn, or, xor (ps / pd)
        case 0x2A: case 0x2C: case 0x2D: case 0x5A: case 0x5B: case 0xE6:              // conversions
        case 0xC2:                                                                      // cmpps / cmpss / cmppd / cmpsd
            return true;  // SSE / SSE2 with memory as the source (none / 66 / F2 / F3): the destination is a register
        case 0xBC: case 0xBD:
            return true;  // bsf / bsr, and with F3 tzcnt / lzcnt
        case 0xB8:
            return o.f3;  // F3 0F B8 popcnt (without F3: jmpe, not read)
        case 0x7E:
            return o.f3;  // F3 0F 7E movq xmm, m64 (without it: movd m, mm/xmm, a store)
        default:
            return two_byte_reads_only_r73(o);
    }
}

// Does the instruction leave every general register as it was (the walk back from a bitmask claim's `or` to the load of
// the guard)? Only what both compilers put between them: test, cmp, bt, conditional and direct jumps, nop.
bool preserves_registers(const Insn& insn) {
    const Ops& o = insn.ops;
    if (!o.ok || o.other_prefix) {
        return false;
    }
    if (!o.map0f) {
        if (o.op == 0x84 || o.op == 0x85 || o.op == 0xA8 || o.op == 0xA9 || (o.op >= 0x38 && o.op <= 0x3D) || (o.op >= 0x70 && o.op <= 0x7F)) {
            return true;
        }
        if ((o.op == 0xF6 || o.op == 0xF7) && (o.reg & 7u) == 0u) {
            return true;
        }
        if ((o.op == 0x80 || o.op == 0x81 || o.op == 0x83) && (o.reg & 7u) == 7u) {
            return true;
        }
        if ((o.op == 0xEB || o.op == 0xE9) && insn.relocs.empty()) {
            return true;
        }
        return o.op == 0x90 && o.rex == 0;
    }
    return (o.op >= 0x80 && o.op <= 0x8F) || o.op == 0xA3 || (o.op == 0xBA && (o.reg & 7u) == 4u) || o.op == 0x1F;
}

// The CRT's thread-safe guard functions (WP-65, R-75), by the name a relocation gives: `_Init_thread_header` and the
// others by their own name (`import` false) or through the import table, `__imp__Init_thread_header` (`import` true).
enum class Crt : std::uint8_t { None, Header, Footer, Abort };

Crt crt_function(std::string_view name, bool& import) {
    import = name.substr(0, 6) == "__imp_";
    if (import) {
        name.remove_prefix(6);
    }
    if (name == "_Init_thread_header") {
        return Crt::Header;
    }
    if (name == "_Init_thread_footer") {
        return Crt::Footer;
    }
    return name == "_Init_thread_abort" ? Crt::Abort : Crt::None;
}

const char* crt_name(Crt fn) {
    return fn == Crt::Header ? "_Init_thread_header" : (fn == Crt::Footer ? "_Init_thread_footer" : "_Init_thread_abort");
}

// What a refusal says the reader reads of a branch to the CRT's guard functions.
constexpr const char* kCrtForms =
    " (read: `lea rcx, [rip+guard]` right before `call <name>` (E8 rel32, the function's own name) or `call [rip+__imp_<name>]` (FF /2), and for "
    "_Init_thread_abort the same as a tail jump, E9 or FF /4)";

class Reader {
public:
    Reader(std::string_view guard, std::int32_t guard_section, GuardCodeKind kind, const std::map<std::string, std::int32_t, std::less<>>& candidates)
        : guard_(guard), guard_section_(guard_section), kind_(kind), candidates_(candidates) {
        for (const auto& [name, sec] : candidates_) {
            candidate_sections_.insert(sec);
        }
    }

    bool section(const GuardCodeSection& cs, GuardCodeReading& out);

private:
    std::string_view guard_;
    std::int32_t guard_section_;
    GuardCodeKind kind_;
    const std::map<std::string, std::int32_t, std::less<>>& candidates_;
    std::set<std::int32_t> candidate_sections_;

    bool fail(GuardCodeReading& out, std::string why) {
        out.why = std::move(why);
        return false;
    }
};

bool Reader::section(const GuardCodeSection& cs, GuardCodeReading& out) {
    // Aliases: a relocation into the guard's section that does not name the guard (a section symbol, a label, another
    // name) hides a use of the guard, in any code section. Checked before anything is copied or sorted.
    bool refers = false;
    for (const GuardCodeReloc& rel : cs.relocs) {
        if (rel.target == guard_) {
            refers = true;
        } else if (guard_section_ > 0 && rel.target_section == guard_section_) {
            return fail(out, "the code at +" + hex(rel.offset) + " in " + cs.name + " refers to the guard's section through another symbol, '" + rel.target + "'");
        }
    }
    if (!refers) {
        return true;
    }
    if (!cs.outside_model.empty()) {
        return fail(out, cs.name + " uses the guard, and " + cs.outside_model);
    }
    // In a section that uses the guard, the same for the candidates' sections: a write through an alias would not be seen.
    for (const GuardCodeReloc& rel : cs.relocs) {
        if (rel.target_section > 0 && candidate_sections_.count(rel.target_section) != 0) {
            const auto c = candidates_.find(rel.target);
            if (c == candidates_.end() || c->second != rel.target_section) {
                return fail(out, "the code at +" + hex(rel.offset) + " in " + cs.name + " refers to the section of one of the guard's statics through another symbol, '" +
                                     rel.target + "'");
            }
        }
    }
    std::vector<GuardCodeReloc> relocs = cs.relocs;
    std::stable_sort(relocs.begin(), relocs.end(), [](const GuardCodeReloc& a, const GuardCodeReloc& b) { return a.offset < b.offset; });
    std::vector<std::uint32_t> starts = cs.function_starts;
    starts.push_back(0);
    std::sort(starts.begin(), starts.end());
    starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    const std::uint8_t* const base = reinterpret_cast<const std::uint8_t*>(cs.data.data());
    const std::uint64_t size = cs.data.size();
    std::vector<Insn> code;                 // every instruction of the section, in order
    std::vector<std::uint32_t> entries;     // the indices of the function starts
    std::vector<std::pair<std::uint32_t, std::uint32_t>> internal_refs;  // (target, from) of relocation-free code addresses
    std::vector<bool> consumed(relocs.size(), false);
    std::vector<std::uint32_t> reloc_insn(relocs.size(), kNone);  // the instruction each relocation is an operand of
    // The sweep (as WP-36's SiteProver): linear, from every start to the next; every relocation it passes must be exactly
    // the 32-bit displacement of one decoded instruction or lie wholly inside its immediate. Every function of a section
    // that uses the guard must decode completely: a region, a write or an address behind a stop would not be seen.
    for (std::size_t f = 0; f < starts.size(); ++f) {
        if (starts[f] >= size) {
            break;
        }
        entries.push_back(static_cast<std::uint32_t>(code.size()));
        const std::uint64_t limit = f + 1 < starts.size() ? std::min<std::uint64_t>(starts[f + 1], size) : size;
        std::size_t ri = static_cast<std::size_t>(
            std::lower_bound(relocs.begin(), relocs.end(), starts[f], [](const GuardCodeReloc& r, std::uint32_t v) { return r.offset < v; }) - relocs.begin());
        std::uint64_t off = starts[f];
        while (off < limit) {
            const lde::DecodeResult r = lde::decode_instruction(base + off, static_cast<std::size_t>(limit - off));
            if (r.status != lde::DecodeStatus::Ok) {
                return fail(out, "the function at +" + hex(starts[f]) + " in " + cs.name + " does not decode completely: the instruction at +" + hex(off) + " (" +
                                     hex_bytes(cs.data, static_cast<std::uint32_t>(off), 15) + ") is not known to the decoder");
            }
            const std::uint64_t end = off + r.length;
            const InsnLayout layout = parse_layout(base + off, r.length, r.disp_offset, r.disp_size);
            Insn insn;
            insn.start = static_cast<std::uint32_t>(off);
            insn.length = r.length;
            insn.flags = r.flags;
            insn.ops = parse_ops(base + off, r.length, r);
            for (; ri < relocs.size() && relocs[ri].offset < end; ++ri) {
                const GuardCodeReloc& rel = relocs[ri];
                const std::uint64_t r_end = static_cast<std::uint64_t>(rel.offset) + rel.width;
                const bool is_disp = layout.known && r.disp_size == 4 && rel.width == 4 && rel.offset == off + r.disp_offset;
                const bool in_imm = layout.known && !layout.vex && (rel.width == 4 || rel.width == 8) && rel.offset >= off + layout.immediate_start && r_end == end;
                if (rel.offset < off || (!is_disp && !in_imm)) {
                    return fail(out, "the function at +" + hex(starts[f]) + " in " + cs.name + " does not decode completely: the relocation at +" + hex(rel.offset) +
                                         " does not fit an operand of the instruction at +" + hex(off) + " (" + hex_bytes(cs.data, static_cast<std::uint32_t>(off), r.length) +
                                         ")");
                }
                insn.relocs.push_back(static_cast<std::uint32_t>(ri));
                consumed[ri] = true;
                reloc_insn[ri] = static_cast<std::uint32_t>(code.size());
            }
            const Ops& o = insn.ops;
            const bool direct = o.ok && ((!o.map0f && ((o.op >= 0x70 && o.op <= 0x7F) || o.op == 0xEB || o.op == 0xE9 || (o.op >= 0xE0 && o.op <= 0xE3))) ||
                                         (o.map0f && o.op >= 0x80 && o.op <= 0x8F));
            if (direct && insn.relocs.empty()) {
                const std::int64_t to = static_cast<std::int64_t>(end) + o.imm;
                if (to < 0 || static_cast<std::uint64_t>(to) >= size) {
                    return fail(out, "the branch at +" + hex(off) + " in " + cs.name + " leaves its section");
                }
                insn.jump_to = static_cast<std::uint32_t>(to);
            }
            // Review round 4: code addresses the assembler resolved inside the section carry no relocation. A rel32 call
            // without one, and a RIP-relative operand without one that lands in the section, name a place that is entered
            // (or whose address escapes): entries from outside.
            if (insn.relocs.empty() && o.ok && !o.map0f && o.op == 0xE8) {
                const std::int64_t to = static_cast<std::int64_t>(end) + o.imm;
                if (to < 0 || static_cast<std::uint64_t>(to) > size) {
                    return fail(out, "the call at +" + hex(off) + " in " + cs.name + " leaves its section without a relocation");
                }
                internal_refs.push_back({static_cast<std::uint32_t>(to), static_cast<std::uint32_t>(off)});
            } else if ((r.flags & lde::kInsnRipRel) != 0 && r.disp_size == 4) {
                // (WP-65: located by the decoder, so that a VEX or three-byte-map instruction's operand counts too.)
                bool relocated = false;
                for (const std::uint32_t k : insn.relocs) {
                    relocated = relocated || relocs[k].offset == off + r.disp_offset;
                }
                if (!relocated) {
                    std::int32_t disp = 0;
                    std::memcpy(&disp, base + off + r.disp_offset, 4);
                    const std::int64_t to = static_cast<std::int64_t>(end) + disp;
                    if (to >= 0 && static_cast<std::uint64_t>(to) < size) {
                        internal_refs.push_back({static_cast<std::uint32_t>(to), static_cast<std::uint32_t>(off)});
                    }
                }
            }
            code.push_back(std::move(insn));
            off = end;
        }
    }
    for (std::size_t k = 0; k < relocs.size(); ++k) {
        if (!consumed[k] && (relocs[k].target == guard_ || candidates_.count(relocs[k].target) != 0)) {
            return fail(out, "the reference to '" + relocs[k].target + "' at +" + hex(relocs[k].offset) + " in " + cs.name + " is not in a decoded instruction");
        }
    }
    const auto where = [&](std::uint32_t k) { return "+" + hex(code[k].start) + " (" + hex_bytes(cs.data, code[k].start, code[k].length) + ") in " + cs.name; };
    const auto index_of = [&](std::uint32_t offset) -> std::uint32_t {
        const auto it = std::lower_bound(code.begin(), code.end(), offset, [](const Insn& i, std::uint32_t v) { return i.start < v; });
        return it != code.end() && it->start == offset ? static_cast<std::uint32_t>(it - code.begin()) : kNone;
    };
    // Where control enters from outside (review round 3): every function start, and every place a symbol or a relocation
    // of the object names (GuardEntryRef). A function start is also a boundary: no instruction falls through into one.
    std::vector<bool> is_start(code.size(), false);
    std::vector<bool> is_entry(code.size(), false);
    std::vector<bool> internal_target(code.size(), false);  // named by the section's own code (never a funclet's start)
    for (const std::uint32_t e : entries) {
        is_start[e] = true;
        is_entry[e] = true;
    }
    for (const auto& [to, from] : internal_refs) {
        if (to == size) {
            continue;
        }
        const std::uint32_t k = index_of(to);
        if (k == kNone) {
            return fail(out, "the code at +" + hex(from) + " in " + cs.name + " names +" + hex(to) + " without a relocation, inside an instruction");
        }
        is_entry[k] = true;
        internal_target[k] = true;
    }
    for (const GuardEntryRef& ref : cs.entry_refs) {
        if (ref.lookup_key) {
            continue;  // a key of the unwind / EH lookup tables, never a control target (review round 4, WP-65)
        }
        bool hit = false;
        for (const std::uint32_t o : ref.offsets) {
            if (o == size) {
                hit = true;  // the end of the section (a function's end)
                continue;
            }
            if (const std::uint32_t k = index_of(o); k != kNone) {
                is_entry[k] = true;
                hit = true;
            }
        }
        if (!hit) {
            return fail(out, ref.from + " points into the middle of an instruction in " + cs.name + " (+" + hex(ref.offsets.empty() ? 0u : ref.offsets.front()) + ")");
        }
    }
    for (std::uint32_t k = 0; k < code.size(); ++k) {
        if (is_entry[k] && !is_start[k]) {
            entries.push_back(k);  // reached from outside: the code reachable from it is shared too
        }
    }
    // The control flow: successors of every instruction (calls return; a jump with a relocation leaves the section). No
    // fall-through crosses into another function; `falls_off` marks an instruction that would (or would run off the end).
    std::vector<std::vector<std::uint32_t>> succ(code.size());
    std::vector<std::vector<std::uint32_t>> pred(code.size());
    std::vector<bool> falls_off(code.size(), false);
    std::vector<bool> leaves(code.size(), false);  // a branch out of the section (a relocated jmp / jcc)
    for (std::uint32_t k = 0; k < code.size(); ++k) {
        const Insn& insn = code[k];
        const bool is_jmp = (insn.flags & lde::kInsnJmp) != 0;
        const bool is_jcc = (insn.flags & lde::kInsnJcc) != 0;
        if ((is_jmp || is_jcc) && insn.jump_to == kNone && insn.relocs.empty()) {
            return fail(out, "the code at " + where(k) + " jumps to an address the reader does not know (an indirect jump)");
        }
        if (insn.jump_to != kNone) {
            const std::uint32_t t = index_of(insn.jump_to);
            if (t == kNone) {
                return fail(out, "the branch at " + where(k) + " lands inside an instruction");
            }
            succ[k].push_back(t);
        }
        if ((is_jmp || is_jcc) && insn.jump_to == kNone) {
            leaves[k] = true;
        }
        if ((insn.flags & (lde::kInsnRet | lde::kInsnTrap)) == 0 && !is_jmp) {
            if (k + 1 < code.size() && !is_start[k + 1]) {
                succ[k].push_back(k + 1);
            } else {
                falls_off[k] = true;
            }
        }
        for (const std::uint32_t s : succ[k]) {
            pred[s].push_back(k);
        }
    }
    // WP-65 (R-75): what the EH funclets' starts reach, and what every other entry reaches (the functions' own code). A
    // funclet start that the section's own code names (a relocation-free call or address) is an ordinary entry (review 1,
    // item 2; the planner already leaves out every start that a relocation from code or data names).
    std::vector<bool> funclet_reach(code.size(), false);
    std::vector<bool> normal_reach(code.size(), false);
    {
        const std::set<std::uint32_t> funclet_at(cs.funclet_starts.begin(), cs.funclet_starts.end());
        for (const std::uint32_t e : entries) {
            std::vector<bool>& seen = funclet_at.count(code[e].start) != 0 && !internal_target[e] ? funclet_reach : normal_reach;
            std::vector<std::uint32_t> todo = {e};
            while (!todo.empty()) {
                const std::uint32_t x = todo.back();
                todo.pop_back();
                if (seen[x]) {
                    continue;
                }
                seen[x] = true;
                todo.insert(todo.end(), succ[x].begin(), succ[x].end());
            }
        }
    }
    // Every use of the guard, classified; every candidate whose address the code forms.
    const auto field_offset = [&](const GuardCodeReloc& rel, const Insn& insn) -> std::int64_t {
        // The address the instruction forms is S + A + (bytes behind the field) - k for REL32_k (k = 0 for REL32): the
        // offset into the target. clang writes REL32 with A = offset - tail, cl REL32_k with A = offset.
        std::int32_t a = 0;
        std::memcpy(&a, base + rel.offset, 4);
        const std::int64_t tail = static_cast<std::int64_t>(insn.start) + insn.length - (static_cast<std::int64_t>(rel.offset) + 4);
        return static_cast<std::int64_t>(a) + tail - rel.rel_tail;
    };
    const auto is_padding = [&](const Insn& insn) { return is_padding_bytes(base + insn.start, insn.length); };
    const auto memory_operand = [&](const Insn& insn, const GuardCodeReloc& rel) {
        const Ops& o = insn.ops;
        return (o.ok || o.ok3) && o.riprel && (insn.flags & lde::kInsnRipRel) != 0 && rel.offset == insn.start + o.disp_at;
    };
    // An accepted branch to one of the CRT's guard functions (R-75): E8 / E9 rel32 naming the function itself, or FF /2 / FF
    // /4 through a RIP-relative operand naming its `__imp_` slot; the relocation is the branch's only one and its operand,
    // and it names the symbol itself (offset 0: not `_Init_thread_header+0x10`, not `[__imp_...+8]`; review 1, item 3).
    // `jmp`: a tail jump (E9, FF /4). Crt::None for anything else.
    const auto crt_branch = [&](std::uint32_t k, bool& jmp) -> Crt {
        const Insn& b = code[k];
        const Ops& c = b.ops;
        jmp = false;
        if (!c.ok || c.map0f || c.p66 || c.other_prefix || b.relocs.size() != 1) {
            return Crt::None;
        }
        const GuardCodeReloc& rel = relocs[b.relocs[0]];
        bool import = false;
        const Crt fn = crt_function(rel.target, import);
        if (fn == Crt::None || rel.rel_tail != 0 || field_offset(rel, b) != 0) {
            return Crt::None;
        }
        if ((c.op == 0xE8 || c.op == 0xE9) && c.rex == 0 && b.length == 5 && rel.offset == b.start + 1) {
            jmp = c.op == 0xE9;
            return import ? Crt::None : fn;  // a direct branch to the import slot would run the pointer as code
        }
        if (c.op == 0xFF && c.has_modrm && ((c.reg & 7u) == 2u || (c.reg & 7u) == 4u) && memory_operand(b, rel) && rel.offset + 4u == b.start + b.length) {
            jmp = (c.reg & 7u) == 4u;
            return import ? fn : Crt::None;  // an indirect branch through the function's own code bytes is not a call of it
        }
        return Crt::None;
    };
    // Is a thread-safe guard's tail jump to _Init_thread_abort the end of its code? Everything behind it, up to the next
    // instruction that control reaches from an entry (or the end of the section), is padding (R-75: not tied to symbols).
    const auto ends_its_code = [&](std::uint32_t jmp_at, std::uint32_t& behind) {
        for (std::uint32_t k = jmp_at + 1; k < code.size() && !funclet_reach[k] && !normal_reach[k]; ++k) {
            if (!is_padding(code[k])) {
                behind = k;
                return false;
            }
        }
        return true;
    };
    for (std::uint32_t i = 0; i < code.size(); ++i) {
        Insn& insn = code[i];
        const GuardCodeReloc* g = nullptr;
        for (const std::uint32_t k : insn.relocs) {
            if (candidates_.count(relocs[k].target) != 0 && (!memory_operand(insn, relocs[k]) || (insn.ops.ok && !insn.ops.map0f && insn.ops.op == 0x8D))) {
                out.address_taken.insert(relocs[k].target);
            }
            if (relocs[k].target == guard_) {
                if (g != nullptr) {
                    return fail(out, "the instruction at " + where(i) + " refers to the guard twice");
                }
                g = &relocs[k];
            }
        }
        if (g == nullptr) {
            continue;
        }
        ++out.references;
        const Ops& o = insn.ops;
        if (!o.ok || o.other_prefix || !memory_operand(insn, *g) || g->rel_tail < 0) {
            return fail(out, "the guard is used at " + where(i) + " in a form that is not read (not a plain RIP-relative operand)");
        }
        const std::int64_t at = field_offset(*g, insn);
        insn.guard_at = at;
        const bool rex_w = (o.rex & 0x08) != 0;
        if (kind_ == GuardCodeKind::ThreadSafe) {
            if (at != 0) {
                return fail(out, "the guard is used at " + where(i) + " at offset " + std::to_string(at) + " into it");
            }
            if (!o.map0f && (o.op == 0x8B || o.op == 0x3B || o.op == 0x39 || ((o.op == 0x81 || o.op == 0x83) && (o.reg & 7u) == 7u))) {
                insn.use = Use::Read;
                continue;
            }
            if (!o.map0f && o.op == 0x8D && rex_w && o.reg == 1) {
                // lea rcx, [guard], then a branch to one of the CRT's guard functions (their first argument).
                if (i + 1 >= code.size() || pred[i + 1].size() != 1 || pred[i + 1][0] != i || is_entry[i + 1]) {
                    return fail(out, "the address of the guard is loaded at " + where(i) + " and not passed straight to a call");
                }
                bool jmp = false;
                const Crt fn = crt_branch(i + 1, jmp);
                if (fn == Crt::None) {
                    std::string callee;
                    for (const std::uint32_t k : code[i + 1].relocs) {
                        callee = relocs[k].target;
                    }
                    return fail(out, "the address of the guard is loaded at " + where(i) + " for " +
                                         (callee.empty() ? std::string("an instruction that names no function") : "'" + callee + "'") + " at " + where(i + 1) +
                                         ", which is not read as a call of _Init_thread_header, _Init_thread_footer or _Init_thread_abort" + kCrtForms);
                }
                if (jmp && fn != Crt::Abort) {
                    return fail(out, "the guard is passed at " + where(i + 1) + " to " + crt_name(fn) +
                                         " by a tail jump: only _Init_thread_abort is read as one, the header and the footer as calls only");
                }
                // cl's EH funclet tail-jumps to _Init_thread_abort (acceptance run 46160563125). R-75: the jump must end the
                // code it is in, whatever symbols follow.
                std::uint32_t behind = kNone;
                if (jmp && !ends_its_code(i + 1, behind)) {
                    return fail(out, "the guard's tail jump to _Init_thread_abort at " + where(i + 1) + " is followed by code that no entry reaches, " + where(behind) +
                                         ", not by padding: it is not read as the end of a funclet");
                }
                insn.use = fn == Crt::Header ? Use::Header : (fn == Crt::Footer ? Use::Footer : Use::Abort);
                insn.abort_jmp = fn == Crt::Abort && jmp;
                continue;
            }
            return fail(out, "the guard is used at " + where(i) + " by an instruction that is not read");
        }
        // A bitmask.
        if (at < 0 || at > 3) {
            return fail(out, "the guard is used at " + where(i) + " at offset " + std::to_string(at) + " into it");
        }
        const bool read = (!o.map0f && (o.op == 0x8B || o.op == 0x8A || o.op == 0x3B || o.op == 0x39 || o.op == 0x3A || o.op == 0x38 || o.op == 0x85 || o.op == 0x84 ||
                                        ((o.op == 0xF6 || o.op == 0xF7) && (o.reg & 7u) == 0u) ||
                                        ((o.op == 0x80 || o.op == 0x81 || o.op == 0x83) && (o.reg & 7u) == 7u))) ||
                          (o.map0f && (o.op == 0xB6 || o.op == 0xB7 || o.op == 0xA3 || (o.op == 0xBA && (o.reg & 7u) == 4u)));
        if (read) {
            insn.use = Use::Read;
            continue;
        }
        const std::uint32_t mem_width = (!o.map0f && o.op == 0x80) ? 1u : (rex_w ? 8u : (o.p66 ? 2u : 4u));
        if (!o.map0f && (o.op == 0x80 || o.op == 0x81 || o.op == 0x83) && ((o.reg & 7u) == 1u || (o.reg & 7u) == 4u)) {
            if (at + mem_width > 4) {
                return fail(out, "the guard is written at " + where(i) + " beyond its four bytes");
            }
            const std::uint64_t imm = static_cast<std::uint64_t>(o.imm) & (mem_width == 8 ? ~0ull : ((1ull << (8 * mem_width)) - 1));
            if ((o.reg & 7u) == 4u) {
                insn.use = Use::Release;
                continue;
            }
            if (!single_bit(imm << (8 * at))) {
                return fail(out, "the store at " + where(i) + " sets " + hex(imm << (8 * at)) + " in the guard, not one bit");
            }
            insn.use = Use::Claim;  // or [guard], imm: memory destination, nothing to prove about a register
            insn.bits = static_cast<std::uint32_t>(imm << (8 * at));
            continue;
        }
        if (o.map0f && o.op == 0xBA && ((o.reg & 7u) == 5u || (o.reg & 7u) == 6u)) {
            const std::uint64_t bit = static_cast<std::uint64_t>(o.imm) & 0xFFu;
            if (at != 0 || rex_w || o.p66 || bit >= 32) {
                return fail(out, "the guard's bit is set or cleared at " + where(i) + " in a form that is not read (only the 32-bit bts/btr at its start, of a bit below 32)");
            }
            if ((o.reg & 7u) == 6u) {
                insn.use = Use::Release;
                continue;
            }
            insn.use = Use::Claim;
            insn.bits = 1u << bit;
            continue;
        }
        if (!o.map0f && (o.op == 0x89 || o.op == 0x88) && !rex_w) {
            // A register stored to the guard: what the instruction before it did to that register.
            const std::uint32_t width = o.op == 0x88 ? 1u : (o.p66 ? 2u : 4u);
            const std::uint32_t reg = o.op == 0x88 && o.rex == 0 ? static_cast<std::uint32_t>(o.reg | 0x100u) : o.reg;
            if (at + width > 4) {
                return fail(out, "the guard is written at " + where(i) + " beyond its four bytes");
            }
            if (i == 0 || pred[i].size() != 1 || pred[i][0] != i - 1 || is_entry[i]) {
                return fail(out, "the store to the guard at " + where(i) + " can be reached other than from the instruction before it");
            }
            const Insn& prev = code[i - 1];
            std::uint64_t bits = 0;
            std::uint32_t pw = 0;
            if (reg_op_with_immediate(prev.ops, true, bits, pw) == reg && pw == width) {
                if (!single_bit(bits << (8 * at))) {
                    return fail(out, "the store at " + where(i) + " sets " + hex(bits << (8 * at)) + " in the guard, not one bit");
                }
                insn.use = Use::Claim;
                insn.bits = static_cast<std::uint32_t>(bits << (8 * at));
                insn.claim_reg = reg;
                insn.claim_width = width;
                continue;
            }
            if (reg_op_with_immediate(prev.ops, false, bits, pw) == reg && pw == width) {
                insn.use = Use::Release;  // proven below like a claim: `and` of a register that holds the guard
                insn.claim_reg = reg;
                insn.claim_width = width;
                continue;
            }
            return fail(out, "the value stored to the guard at " + where(i) + " is not an or (or and) of a constant by the instruction before it, " + where(i - 1));
        }
        return fail(out, "the guard is used at " + where(i) + " by an instruction that is not read");
    }
    // Thread-safe guards: every reference to the CRT's guard functions (any relocation that names one, R-75) must be an
    // accepted branch to it (crt_branch: a call, or for _Init_thread_abort a tail jump) that takes its argument from `lea
    // rcx, [rip+g]` right before it, whatever guard g is (another static's guard is that guard's business). Anything else
    // (a conditional jump, a register-indirect call through a loaded pointer, a direct branch to an `__imp_` slot, an
    // indirect one through the function itself, an address taken) is not read.
    if (kind_ == GuardCodeKind::ThreadSafe) {
        for (std::uint32_t k = 0; k < relocs.size(); ++k) {
            bool import = false;
            if (crt_function(relocs[k].target, import) == Crt::None) {
                continue;
            }
            const std::string& callee = relocs[k].target;
            const std::uint32_t i = reloc_insn[k];
            if (i == kNone) {
                return fail(out, "the reference to '" + callee + "' at +" + hex(relocs[k].offset) + " in " + cs.name + " is not in a decoded instruction");
            }
            bool jmp = false;
            const Crt fn = crt_branch(i, jmp);
            if (fn == Crt::None) {
                return fail(out, "the reference to '" + callee + "' at " + where(i) + " is not read: it is not a call of " + (import ? callee.substr(6) : callee) + kCrtForms);
            }
            if (jmp && fn != Crt::Abort) {
                return fail(out, "the reference to '" + callee + "' at " + where(i) + " is a tail jump: only _Init_thread_abort is read as one, the header and the footer as calls only");
            }
            bool lea = i > 0 && pred[i].size() == 1 && pred[i][0] == i - 1 && !is_entry[i];
            if (lea) {
                const Ops& l = code[i - 1].ops;
                bool relocated = false;
                for (const std::uint32_t lk : code[i - 1].relocs) {
                    relocated = relocated || relocs[lk].offset == code[i - 1].start + l.disp_at;
                }
                lea = l.ok && !l.map0f && l.op == 0x8D && (l.rex & 0x08) != 0 && l.reg == 1 && l.riprel && relocated;
            }
            if (!lea) {
                return fail(out, std::string(jmp ? "the jump to '" : "the call of '") + callee + "' at " + where(i) +
                                     " does not take a guard's address from `lea rcx, [rip+guard]` right before it");
            }
        }
    }
    // A claim (or a release) stored from a register sets one bit (clears bits) in the guard's value only if the register
    // holds that value: on every path back from the `or` (`and`), the register is loaded from the guard (`mov r32, [guard]`,
    // `mov r8, [guard+n]` for a byte) with nothing between that could write it. A function start on the way is entered from
    // outside, where the register holds anything.
    const auto loaded_from_guard = [&](std::uint32_t claim, std::string& why) {
        const std::uint32_t or_at = claim - 1;
        const Insn& store = code[claim];
        std::vector<std::uint32_t> todo = pred[or_at];
        std::set<std::uint32_t> seen;
        if (todo.empty() || is_entry[or_at]) {
            why = "a path to the `or`/`and` at " + where(or_at) + " enters it from outside without loading the register from the guard";
            return false;
        }
        while (!todo.empty()) {
            const std::uint32_t p = todo.back();
            todo.pop_back();
            if (!seen.insert(p).second) {
                continue;
            }
            const Insn& in = code[p];
            const Ops& o = in.ops;
            if (in.use == Use::Read && o.ok && !o.map0f && !o.p66 && (o.rex & 0x08) == 0) {
                const std::uint32_t r = o.op == 0x8A && o.rex == 0 ? static_cast<std::uint32_t>(o.reg | 0x100u) : o.reg;
                const bool dword = o.op == 0x8B && store.claim_width == 4 && store.guard_at == 0 && in.guard_at == 0;
                const bool byte = o.op == 0x8A && store.claim_width == 1 && in.guard_at == store.guard_at;
                if ((dword || byte) && r == store.claim_reg) {
                    continue;  // this path loads the guard
                }
            }
            if (!preserves_registers(in)) {
                why = "the register the `or`/`and` at " + where(or_at) + " works on is not shown to hold the guard: " + where(p) +
                      " comes before it without a load of the guard";
                return false;
            }
            if (pred[p].empty() || is_entry[p]) {
                why = "a path to the `or`/`and` at " + where(or_at) + " starts at " + where(p) + " without loading the register from the guard";
                return false;
            }
            todo.insert(todo.end(), pred[p].begin(), pred[p].end());
        }
        return true;
    };
    // The region of each claim: every instruction reachable from it that the rest of the code cannot reach without passing
    // the claim (the code that runs only once the bit is set or the header returned), up to the next use of the guard
    // (a bitmask) or the guard's footer (thread-safe). Nothing may enter it from outside. Its static is the one candidate
    // it writes (a store, or its address formed for a constructor); reads do not count.
    for (std::uint32_t c = 0; c < code.size(); ++c) {
        std::string why;
        if ((code[c].use == Use::Claim || code[c].use == Use::Release) && code[c].claim_reg != kNone && !loaded_from_guard(c, why)) {
            return fail(out, why);
        }
    }
    std::set<std::uint32_t> footers;
    std::set<std::uint32_t> region_aborts;  // the guard's aborts that end a path of a region of its header (R-75)
    for (std::uint32_t c = 0; c < code.size(); ++c) {
        const bool thread_safe = kind_ == GuardCodeKind::ThreadSafe;
        if (thread_safe ? code[c].use != Use::Header : code[c].use != Use::Claim) {
            continue;
        }
        const std::uint32_t from = thread_safe ? c + 1 : c;  // the instruction the region follows (the header's call)
        // What the code reaches without the claim.
        std::vector<bool> shared(code.size(), false);
        std::vector<std::uint32_t> todo(entries.begin(), entries.end());
        while (!todo.empty()) {
            const std::uint32_t x = todo.back();
            todo.pop_back();
            if (x == c || shared[x]) {
                continue;
            }
            shared[x] = true;
            todo.insert(todo.end(), succ[x].begin(), succ[x].end());
        }
        std::vector<bool> in_region(code.size(), false);
        bool footer_reached = false;
        std::uint32_t last = from;
        todo = succ[from];
        while (!todo.empty()) {
            const std::uint32_t x = todo.back();
            todo.pop_back();
            if (in_region[x] || shared[x]) {
                continue;  // already seen, or a join with the rest of the code
            }
            const Insn& insn = code[x];
            if (!thread_safe && insn.use != Use::None) {
                continue;  // the guard again: the bitmask region ends (before anything else is asked of it)
            }
            if (falls_off[x] || leaves[x]) {
                return fail(out, "the region of the claim at " + where(c) + " leaves its function at " + where(x) +
                                     (leaves[x] ? " (a branch out of the section)" : " (it runs on into the next function)"));
            }
            if (thread_safe) {
                for (const std::uint32_t t : succ[x]) {
                    if (is_entry[t]) {
                        return fail(out, "the region of the guard's _Init_thread_header at " + where(c) + " continues at " + where(t) + ", which is entered from outside");
                    }
                }
                if (insn.use == Use::Footer) {
                    footer_reached = true;
                    footers.insert(x);
                    continue;
                }
                if (insn.use == Use::Abort) {
                    // R-75: the initialiser is abandoned and the guard reset. A tail jump ends the path; a call returns, and
                    // the code behind it is region code with every check (review 1, item 1: a bound static written after
                    // the call is counted).
                    region_aborts.insert(x);
                    if (insn.abort_jmp) {
                        continue;
                    }
                } else if (insn.use != Use::None && insn.use != Use::Read) {
                    return fail(out, "the region of the guard's _Init_thread_header at " + where(c) + " reaches another use of the guard at " + where(x));
                }
                if (succ[x].empty()) {
                    // A path that ends here leaves the bracket without its footer (a ret, a tail call, the end of the
                    // section), unless it is a trap right behind a call that does not return (`call _CxxThrowException;
                    // int3`: an inlined throw).
                    const std::uint8_t b0 = base[insn.start];
                    const bool int3_or_ud2 = (insn.length == 1 && b0 == 0xCC) || (insn.length == 2 && b0 == 0x0F && base[insn.start + 1] == 0x0B);
                    const bool noreturn = int3_or_ud2 && x > 0 && (code[x - 1].flags & lde::kInsnCall) != 0 && pred[x].size() == 1 && pred[x][0] == x - 1;
                    if (!noreturn) {
                        return fail(out, "the region of the guard's _Init_thread_header at " + where(c) + " leaves it at " + where(x) + " before its _Init_thread_footer");
                    }
                }
            }
            in_region[x] = true;
            last = std::max(last, x);
            todo.insert(todo.end(), succ[x].begin(), succ[x].end());
        }
        if (thread_safe && !footer_reached) {
            return fail(out, "the region of the guard's _Init_thread_header at " + where(c) + " never reaches its _Init_thread_footer");
        }
        std::set<std::string> written;
        for (std::uint32_t x = 0; x < code.size(); ++x) {
            if (!in_region[x]) {
                continue;
            }
            if (is_entry[x]) {
                return fail(out, "the region of the claim at " + where(c) + " is entered from outside at " + where(x));
            }
            for (const std::uint32_t p : pred[x]) {
                if (!in_region[p] && p != from) {
                    return fail(out, "the region of the claim at " + where(c) + " is entered from " + where(p));
                }
            }
            for (const std::uint32_t k : code[x].relocs) {
                if (candidates_.count(relocs[k].target) == 0) {
                    continue;
                }
                if (!code[x].ops.ok && !code[x].ops.ok3) {
                    return fail(out, "the region of the claim at " + where(c) + " refers to " + relocs[k].target + " at " + where(x) + " in an instruction that is not read");
                }
                if (!memory_operand(code[x], relocs[k]) || !reads_only(code[x].ops)) {
                    written.insert(relocs[k].target);
                }
            }
        }
        if (written.size() != 1) {
            std::string list;
            for (const std::string& s : written) {
                list += (list.empty() ? "" : ", ") + s;
            }
            return fail(out, "the region of the claim at " + where(c) + " (to " + where(last) + ") writes " +
                                 (written.empty() ? std::string("none of the statics the guard's name ties") : std::to_string(written.size()) + " of them (" + list + ")"));
        }
        GuardClaim gc;
        gc.section = cs.name;
        gc.at = code[c].start;
        gc.end = code[last].start + code[last].length;
        gc.bits = code[c].bits;
        gc.static_name = *written.begin();
        out.claims.push_back(std::move(gc));
    }
    for (std::uint32_t x = 0; x < code.size(); ++x) {
        if (code[x].use == Use::Footer && footers.count(x) == 0) {
            return fail(out, "the guard's _Init_thread_footer at " + where(x) + " ends no region that began with its _Init_thread_header");
        }
        // R-75: an abort is read where the compilers put it: in an EH funclet (code that only a funclet's start reaches), or
        // as the end of a path of a region of the guard's header. Anywhere else (the function's own code) it is not.
        if (code[x].use == Use::Abort && region_aborts.count(x) == 0 && (!funclet_reach[x] || normal_reach[x])) {
            return fail(out, "the guard's _Init_thread_abort at " + where(x) + " is not read: it is neither in an EH funclet nor the end of a path of a region of its _Init_thread_header (" +
                                 (normal_reach[x] ? std::string("code that is not a funclet's reaches it") : std::string("no funclet's start reaches it")) + ")");
        }
    }
    return true;
}

}  // namespace

GuardCodeReading read_guard_code(std::span<const GuardCodeSection* const> code, std::string_view guard, std::int32_t guard_section, GuardCodeKind kind,
                                 const std::map<std::string, std::int32_t, std::less<>>& candidates, std::string_view data_reference) {
    GuardCodeReading out;
    if (!data_reference.empty()) {
        out.why = "the guard's address is stored in " + std::string(data_reference);
        return out;
    }
    Reader reader(guard, guard_section, kind, candidates);
    for (const GuardCodeSection* cs : code) {
        if (!reader.section(*cs, out)) {
            return out;
        }
    }
    if (out.claims.empty()) {
        out.why = "no code of the patch initialises a static under the guard";
        return out;
    }
    // One static per bit (or per thread-safe guard), one bit per static.
    std::map<std::uint32_t, std::string> by_bit;
    std::map<std::string, std::uint32_t> by_static;
    for (const GuardClaim& c : out.claims) {
        const auto b = by_bit.emplace(c.bits, c.static_name);
        const auto s = by_static.emplace(c.static_name, c.bits);
        if (b.first->second != c.static_name || s.first->second != c.bits) {
            out.why = kind == GuardCodeKind::ThreadSafe ? "the guard's regions initialise two statics, " + b.first->second + " and " + c.static_name
                      : b.first->second != c.static_name
                          ? "the bits and statics of the guard's regions do not pair one to one: bit " + hex(c.bits) + " initialises " + b.first->second + " and " + c.static_name
                          : "the bits and statics of the guard's regions do not pair one to one: " + c.static_name + " is initialised under bits " + hex(s.first->second) +
                                " and " + hex(c.bits);
            out.claims.clear();
            return out;
        }
        out.statics.insert(c.static_name);
    }
    out.proved = true;
    return out;
}

std::vector<std::uint32_t> relocation_target_offsets(std::uint16_t raw_type, std::span<const std::byte> field, std::uint8_t before2, std::uint8_t before1,
                                                     std::uint32_t target_value) {
    std::vector<std::uint32_t> out;
    const auto field_value = [&](std::size_t n) -> std::int64_t {
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < n && i < field.size(); ++i) {
            v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(field[i])) << (8 * i);
        }
        return n == 4 ? static_cast<std::int64_t>(static_cast<std::int32_t>(static_cast<std::uint32_t>(v))) : static_cast<std::int64_t>(v);
    };
    const auto push = [&](std::int64_t o) {
        if (o >= 0 && o <= 0xFFFFFFFFll) {
            out.push_back(static_cast<std::uint32_t>(o));
        }
    };
    switch (raw_type) {
        case 0x0001:  // ADDR64
            if (field.size() >= 8) {
                push(static_cast<std::int64_t>(target_value) + field_value(8));
            }
            return out;
        case 0x0002:  // ADDR32
        case 0x0003:  // ADDR32NB
            if (field.size() >= 4) {
                push(static_cast<std::int64_t>(target_value) + field_value(4));
            }
            return out;
        case 0x0004: case 0x0005: case 0x0006: case 0x0007: case 0x0008: case 0x0009: {  // REL32, REL32_1 .. REL32_5
            if (field.size() < 4) {
                return out;
            }
            const std::int64_t k = raw_type - 0x0004;
            const std::int64_t a = static_cast<std::int64_t>(target_value) + field_value(4);
            const bool branch = before1 == 0xE8 || before1 == 0xE9 || (before2 == 0x0F && before1 >= 0x80 && before1 <= 0x8F);
            if (branch) {
                push(a - k);  // call / jmp / jcc rel32: the field is the instruction's last bytes
                return out;
            }
            for (std::int64_t tail = k; tail <= 4; ++tail) {
                push(a + tail - k);
            }
            return out;
        }
        default:
            return out;
    }
}

}  // namespace cml::core::bind
