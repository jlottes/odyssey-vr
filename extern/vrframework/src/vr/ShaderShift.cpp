#include "vr/ShaderShift.hpp"

#include <cstring>

namespace {
    uint32_t rd32(const uint8_t* d, size_t pos) {
        uint32_t v;
        memcpy(&v, d + pos, 4);
        return v;
    }
    void wr32(uint8_t* d, size_t pos, uint32_t v) {
        memcpy(d + pos, &v, 4);
    }

    // ---- the checksum: MD5's block function with a different way of finishing -----------------
    uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

    void md5_block(uint32_t state[4], const uint8_t* block) {
        static const uint32_t k[64]{
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1,
            0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
            0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942,
            0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
            0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
            0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
        };
        static const int r[64]{ 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
        uint32_t m[16];
        memcpy(m, block, 64);
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int g;
            if (i < 16) {
                f = (b & c) | (~b & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = (5 * i + 1) & 15;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) & 15;
            } else {
                f = c ^ (b | ~d);
                g = (7 * i) & 15;
            }
            const uint32_t next = b + rol(a + f + k[i] + m[g], r[i]);
            a = d;
            d = c;
            c = b;
            b = next;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
    }

    // ---- the shader's code ------------------------------------------------------------------------
    enum : uint32_t {
        OP_ADD = 0,
        OP_EMIT = 19,
        OP_EMITTHENCUT = 20,
        OP_CUSTOMDATA = 53,
        OP_MOV = 54,
        OP_RET = 62,
        OP_RETC = 63,
        OP_DCL_CONSTANT_BUFFER = 89,
        OP_DCL_TEMPS = 104,
        OP_EMIT_STREAM = 117,
        OP_EMITTHENCUT_STREAM = 119,
        OP_INTERFACE_CALL = 120,
    };
    enum : uint32_t { T_TEMP = 0, T_OUTPUT = 2, T_IMMEDIATE32 = 4, T_IMMEDIATE64 = 5 };

    bool is_declaration(uint32_t op) {
        return (op >= 88 && op <= 107) || (op >= 113 && op <= 116) || (op >= 143 && op <= 162);
    }

    struct Walk {
        std::vector<uint32_t>& t;
        uint32_t position_register;
        uint32_t temp_register;
        unsigned changed{ 0 };
        bool bad{ false };

        // One operand starting at `p`; returns where the next one starts.
        size_t operand(size_t p, size_t end, int depth) {
            if (p >= end || depth > 4) {
                bad = true;
                return end;
            }
            const uint32_t token = t[p];
            size_t q = p + 1;
            for (uint32_t more = token; (more & 0x80000000u) != 0;) { // extra tokens of the operand
                if (q >= end) {
                    bad = true;
                    return end;
                }
                more = t[q++];
            }
            const uint32_t type = (token >> 12) & 0xFF;
            const uint32_t components = token & 3;
            const uint32_t dimensions = (token >> 20) & 3;
            if (type == T_IMMEDIATE32 || type == T_IMMEDIATE64) {
                const size_t each = type == T_IMMEDIATE32 ? 1 : 2;
                if (components == 1) {
                    q += each;
                } else if (components == 2) {
                    q += each * 4;
                } else {
                    bad = true;
                }
                if (q > end) {
                    bad = true;
                }
                return q;
            }
            for (uint32_t d = 0; d < dimensions && !bad; ++d) {
                const uint32_t how = (token >> (22 + 3 * d)) & 7;
                const size_t index_at = q;
                switch (how) {
                case 0: q += 1; break;
                case 1: q += 2; break;
                case 2: q = operand(q, end, depth + 1); break;
                case 3: q = operand(q + 1, end, depth + 1); break;
                case 4: q = operand(q + 2, end, depth + 1); break;
                default: bad = true; break;
                }
                if (q > end) {
                    bad = true;
                }
                if (!bad && d == 0 && type == T_OUTPUT && dimensions == 1 && how == 0 && t[index_at] == position_register) {
                    t[p] = (t[p] & ~(0xFFu << 12)) | (T_TEMP << 12);
                    t[index_at] = temp_register;
                    ++changed;
                }
            }
            return q;
        }
    };

    struct Chunk {
        uint32_t tag;
        size_t offset; // of the tag
        size_t size;   // of the data
    };

    uint32_t tag(const char* s) {
        uint32_t v;
        memcpy(&v, s, 4);
        return v;
    }

    // The register of the element with the "position" system value (1) in a signature chunk; -1 if none.
    int position_in(const uint8_t* d, const Chunk& c) {
        const size_t base = c.offset + 8;
        if (c.size < 8) {
            return -1;
        }
        const uint32_t count = rd32(d, base);
        const bool with_stream = c.tag == tag("OSG5") || c.tag == tag("ISG1") || c.tag == tag("OSG1") || c.tag == tag("PSG1");
        const size_t each = (c.tag == tag("ISG1") || c.tag == tag("OSG1") || c.tag == tag("PSG1")) ? 32 : (c.tag == tag("OSG5") ? 28 : 24);
        if (count > 64 || 8 + (size_t)count * each > c.size) {
            return -1;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const size_t e = base + 8 + (size_t)i * each + (with_stream ? 4 : 0);
            if (rd32(d, e + 8) == 1) { // system value: position
                return (int)rd32(d, e + 16);
            }
        }
        return -1;
    }
}

void shadershift::checksum(const uint8_t* data, size_t size, uint32_t out[4]) {
    uint32_t state[4]{ 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
    const uint8_t* p = data + 20;
    const size_t length = size - 20;
    const size_t whole = length & ~(size_t)63;
    for (size_t i = 0; i < whole; i += 64) {
        md5_block(state, p + i);
    }
    const uint8_t* rest = p + whole;
    const size_t left = length - whole;
    const uint32_t bits = (uint32_t)(length * 8);
    const uint32_t bits2 = (bits >> 2) | 1;
    uint8_t block[64]{};
    if (left >= 56) {
        memcpy(block, rest, left);
        block[left] = 0x80;
        md5_block(state, block);
        memset(block, 0, sizeof(block));
        wr32(block, 0, bits);
        wr32(block, 60, bits2);
        md5_block(state, block);
    } else {
        wr32(block, 0, bits);
        memcpy(block + 4, rest, left);
        block[4 + left] = 0x80;
        wr32(block, 60, bits2);
        md5_block(state, block);
    }
    memcpy(out, state, sizeof(state));
}

shadershift::Result shadershift::alter(char kind, const void* bytecode, size_t size, std::vector<uint8_t>& out, const char** why) {
    out.clear();
    const char* unused = nullptr;
    const char*& reason = why != nullptr ? *why : unused;
    reason = "";
    const auto* d = (const uint8_t*)bytecode;
    if (d == nullptr || size < 36 || memcmp(d, "DXBC", 4) != 0 || rd32(d, 24) > size) {
        reason = "not a compiled shader";
        return NOT_UNDERSTOOD;
    }
    const uint32_t count = rd32(d, 28);
    if (count == 0 || count > 32 || 32 + (size_t)count * 4 > size) {
        reason = "odd chunk table";
        return NOT_UNDERSTOOD;
    }
    std::vector<Chunk> chunks{};
    for (uint32_t i = 0; i < count; ++i) {
        const size_t off = rd32(d, 32 + (size_t)i * 4);
        if (off + 8 > size) {
            reason = "chunk outside the file";
            return NOT_UNDERSTOOD;
        }
        const size_t chunk_size = rd32(d, off + 4);
        if (off + 8 + chunk_size > size) {
            reason = "chunk outside the file";
            return NOT_UNDERSTOOD;
        }
        chunks.push_back({ rd32(d, off), off, chunk_size });
    }
    int code = -1, position = -1;
    bool position_in_input = false;
    for (size_t i = 0; i < chunks.size(); ++i) {
        const auto& c = chunks[i];
        if (c.tag == tag("SHDR") || c.tag == tag("SHEX")) {
            code = (int)i;
        } else if (c.tag == tag("OSGN") || c.tag == tag("OSG5") || c.tag == tag("OSG1")) {
            position = position_in(d, c);
        } else if (c.tag == tag("ISGN") || c.tag == tag("ISG1")) {
            position_in_input = position_in(d, c) >= 0;
        }
    }
    if (code < 0) {
        reason = "no code chunk";
        return NOT_UNDERSTOOD;
    }
    if (position < 0) {
        return NOT_NEEDED;
    }
    // A geometry shader that is handed a finished position (by a vertex or domain shader that put one
    // out) gets it already moved. (Not so a domain shader: with tessellation the game hands a world
    // position down under the position's name and the domain shader makes the real one; the vertex
    // shader's shift is then switched off by not giving it the buffer, see SceneTwin.)
    if (kind == 'g' && position_in_input) {
        return NOT_NEEDED;
    }

    const auto& cc = chunks[(size_t)code];
    if (cc.size < 8 || (cc.size & 3) != 0) {
        reason = "odd code chunk";
        return NOT_UNDERSTOOD;
    }
    std::vector<uint32_t> t(cc.size / 4);
    memcpy(t.data(), d + cc.offset + 8, cc.size);
    if (t[1] != t.size()) {
        reason = "code length does not match";
        return NOT_UNDERSTOOD;
    }
    const uint32_t program = t[0] >> 16; // 1 vertex, 2 geometry, 4 domain
    if (!((kind == 'v' && program == 1) || (kind == 'g' && program == 2) || (kind == 'd' && program == 4))) {
        reason = "not the kind of shader it was said to be";
        return NOT_UNDERSTOOD;
    }

    // First pass: find the temporaries' declaration and where the declarations end.
    size_t temps_at = 0, first_code = 0;
    uint32_t temps = 0;
    for (size_t i = 2; i < t.size();) {
        const uint32_t op = t[i] & 0x7FF;
        size_t length;
        if (op == OP_CUSTOMDATA) {
            if (i + 1 >= t.size()) {
                reason = "cut-off data block";
                return NOT_UNDERSTOOD;
            }
            length = t[i + 1];
        } else {
            length = (t[i] >> 24) & 0x7F;
        }
        if (length == 0 || i + length > t.size()) {
            reason = "odd instruction length";
            return NOT_UNDERSTOOD;
        }
        if (op == OP_DCL_TEMPS && length == 2) {
            temps_at = i + 1;
            temps = t[i + 1];
        }
        if (first_code == 0 && op != OP_CUSTOMDATA && !is_declaration(op)) {
            first_code = i;
        }
        i += length;
    }
    if (first_code == 0) {
        reason = "no instructions";
        return NOT_UNDERSTOOD;
    }
    const uint32_t temp_register = temps;

    // Second pass: writes to the position become writes to the temporary; note where to add the
    // copy-and-shift.
    Walk walk{ t, (uint32_t)position, temp_register };
    std::vector<size_t> before{};
    for (size_t i = first_code; i < t.size();) {
        const uint32_t op = t[i] & 0x7FF;
        if (op == OP_CUSTOMDATA) {
            i += t[i + 1];
            continue;
        }
        const size_t length = (t[i] >> 24) & 0x7F;
        if (!is_declaration(op)) {
            size_t p = i + 1;
            for (uint32_t more = t[i]; (more & 0x80000000u) != 0;) { // extra tokens of the instruction
                if (p >= i + length) {
                    reason = "cut-off instruction";
                    return NOT_UNDERSTOOD;
                }
                more = t[p++];
            }
            if (op == OP_INTERFACE_CALL) {
                ++p;
            }
            while (p < i + length && !walk.bad) {
                p = walk.operand(p, i + length, 0);
            }
            if (walk.bad || p != i + length) {
                reason = "an instruction was not understood";
                return NOT_UNDERSTOOD;
            }
            const bool emits = op == OP_EMIT || op == OP_EMITTHENCUT || op == OP_EMIT_STREAM || op == OP_EMITTHENCUT_STREAM;
            if (op == OP_RET || op == OP_RETC || (kind == 'g' && emits)) {
                before.push_back(i);
            }
        }
        i += length;
    }
    if (walk.changed == 0) {
        reason = "the position is never written";
        return NOT_UNDERSTOOD;
    }
    if (before.empty()) {
        reason = "no place to add the shift";
        return NOT_UNDERSTOOD;
    }

    // Build the new code.
    const uint32_t reg = (uint32_t)position;
    const uint32_t tail[13]{
        // mov o<reg>.xyzw, r<temp>.xyzw
        OP_MOV | (5u << 24), 0x001020F2, reg, 0x00100E46, temp_register,
        // add o<reg>.xy, r<temp>.xyxx, cb<k_slot>[0].xyxx
        OP_ADD | (8u << 24), 0x00102032, reg, 0x00100046, temp_register, 0x00208046, k_slot, 0
    };
    std::vector<uint32_t> n{};
    n.reserve(t.size() + 8 + before.size() * 13);
    size_t next_before = 0;
    for (size_t i = 0; i < t.size(); ++i) {
        if (i == first_code) {
            // dcl_constantbuffer cb<k_slot>[1], immediateIndexed
            n.push_back(OP_DCL_CONSTANT_BUFFER | (4u << 24));
            n.push_back(0x00208E46);
            n.push_back(k_slot);
            n.push_back(1);
            if (temps_at == 0) {
                n.push_back(OP_DCL_TEMPS | (2u << 24));
                n.push_back(1);
            }
        }
        if (next_before < before.size() && before[next_before] == i) {
            n.insert(n.end(), tail, tail + 13);
            ++next_before;
        }
        n.push_back(i == temps_at && temps_at != 0 ? temps + 1 : t[i]);
    }
    n[1] = (uint32_t)n.size();

    // Build the new file.
    const size_t header = 32 + (size_t)count * 4;
    out.resize(header);
    memcpy(out.data(), d, header);
    for (size_t i = 0; i < chunks.size(); ++i) {
        const auto& c = chunks[i];
        wr32(out.data(), 32 + i * 4, (uint32_t)out.size());
        if ((int)i == code) {
            const size_t at = out.size();
            out.resize(at + 8 + n.size() * 4);
            wr32(out.data(), at, c.tag);
            wr32(out.data(), at + 4, (uint32_t)(n.size() * 4));
            memcpy(out.data() + at + 8, n.data(), n.size() * 4);
        } else {
            out.insert(out.end(), d + c.offset, d + c.offset + 8 + c.size);
        }
    }
    wr32(out.data(), 24, (uint32_t)out.size());
    uint32_t sum[4];
    checksum(out.data(), out.size(), sum);
    memcpy(out.data() + 4, sum, 16);
    return DONE;
}
