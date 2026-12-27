/*
 * tools/shader_lift/sm3_ir.cpp
 *
 * Direct3D 9 SM2.0 / SM3.0 bytecode parser, reaching-definitions + typed SSA
 * IR lowering, and Adreno 840 FP16 (RelaxedPrecision) taint analyzer.
 */
#include "sm3_ir.h"

#include <algorithm>
#include <cstring>

namespace dw8::sm3 {

namespace {

static constexpr uint32_t kAddrModeRelativeBit = 1u << 13;
static constexpr uint32_t kPredicatedBit       = 1u << 28;
static constexpr uint32_t kCoissueBit          = 1u << 30;

static bool is_const_reg(uint32_t rtype) {
    return rtype == REG_CONST || rtype == REG_CONST2 || rtype == REG_CONST3 || rtype == REG_CONST4;
}

static uint32_t canonical_const_num(uint32_t rtype, uint32_t rnum) {
    switch (rtype) {
        case REG_CONST2: return 2048u + rnum;
        case REG_CONST3: return 4096u + rnum;
        case REG_CONST4: return 6144u + rnum;
        default:         return rnum;
    }
}

static uint32_t sm1_fallback_operand_count(uint32_t op) {
    switch (op) {
        case OP_NOP:
        case OP_ELSE:
        case OP_ENDIF:
        case OP_ENDLOOP:
        case OP_ENDREP:
        case OP_BREAK:
        case OP_RET:
        case OP_PHASE:
            return 0u;
        case OP_IF:
        case OP_REP:
        case OP_BREAKP:
        case OP_CALL:
        case OP_LABEL:
        case OP_TEXKILL:
        case OP_TEXCOORD:
            return 1u;
        case OP_MOV:
        case OP_MOVA:
        case OP_RCP:
        case OP_RSQ:
        case OP_EXP:
        case OP_EXPP:
        case OP_LOG:
        case OP_LOGP:
        case OP_FRC:
        case OP_ABS:
        case OP_SGN:
        case OP_NRM:
        case OP_LIT:
        case OP_DSX:
        case OP_DSY:
        case OP_IFC:
        case OP_BREAKC:
        case OP_CALLNZ:
        case OP_LOOP:
        case OP_TEXBEM:
        case OP_TEXBEML:
        case OP_TEXREG2AR:
        case OP_TEXREG2GB:
        case OP_TEXREG2RGB:
        case OP_TEXM3x2PAD:
        case OP_TEXM3x2TEX:
        case OP_TEXM3x3PAD:
        case OP_TEXM3x3TEX:
        case OP_TEXM3x3VSPEC:
        case OP_TEXDP3:
        case OP_TEXDP3TEX:
        case OP_TEXM3x2DEPTH:
        case OP_TEXM3x3:
        case OP_TEXDEPTH:
            return 2u;
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_DP3:
        case OP_DP4:
        case OP_MIN:
        case OP_MAX:
        case OP_SLT:
        case OP_SGE:
        case OP_DST:
        case OP_POW:
        case OP_CRS:
        case OP_M4x4:
        case OP_M4x3:
        case OP_M3x4:
        case OP_M3x3:
        case OP_M3x2:
        case OP_SETP:
        case OP_TEXLD:
        case OP_TEXLDL:
            return 3u;
        case OP_MAD:
        case OP_LRP:
        case OP_CMP:
        case OP_CND:
        case OP_DP2ADD:
        case OP_BEM:
        case OP_SINCOS:
            return 4u;
        case OP_TEXLDD:
            return 5u;
        default:
            return 0u;
    }
}

static bool is_high_prec_math_op(uint32_t op) {
    switch (op) {
        case OP_RCP:
        case OP_RSQ:
        case OP_EXP:
        case OP_EXPP:
        case OP_LOG:
        case OP_LOGP:
        case OP_POW:
        case OP_NRM:
        case OP_LIT:
        case OP_SINCOS:
        case OP_M4x4:
        case OP_M4x3:
        case OP_M3x4:
        case OP_M3x3:
        case OP_M3x2:
        case OP_DSX:
        case OP_DSY:
        case OP_TEXKILL:
        case OP_IFC:
        case OP_BREAKC:
            return true;
        default:
            return false;
    }
}

static bool is_cf_op(uint32_t op) {
    switch (op) {
        case OP_IF:
        case OP_IFC:
        case OP_ELSE:
        case OP_ENDIF:
        case OP_LOOP:
        case OP_ENDLOOP:
        case OP_REP:
        case OP_ENDREP:
        case OP_BREAK:
        case OP_BREAKC:
        case OP_BREAKP:
        case OP_CALL:
        case OP_CALLNZ:
        case OP_LABEL:
        case OP_RET:
            return true;
        default:
            return false;
    }
}

static bool merge_def_set_changed(std::vector<uint32_t> &dst, const std::vector<uint32_t> &src) {
    bool changed = false;
    for (uint32_t d : src) {
        if (std::find(dst.begin(), dst.end(), d) == dst.end()) {
            dst.push_back(d);
            changed = true;
        }
    }
    return changed;
}

static bool merge_env(std::vector<RegDefSet> &dst, const std::vector<RegDefSet> &src) {
    bool changed = false;
    const size_t n = std::min(dst.size(), src.size());
    for (size_t i = 0; i < n; ++i) {
        if (merge_def_set_changed(dst[i].defs, src[i].defs)) {
            changed = true;
        }
    }
    return changed;
}

static bool def_sets_equal(const std::vector<RegDefSet> &a, const std::vector<RegDefSet> &b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].defs.size() != b[i].defs.size()) return false;
        for (uint32_t d : a[i].defs) {
            if (std::find(b[i].defs.begin(), b[i].defs.end(), d) == b[i].defs.end()) {
                return false;
            }
        }
    }
    return true;
}

static bool is_nontrivial_uv_def_insn(const Instruction &in) {
    if (in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD) {
        return true;
    }
    if (!insn_has_dst(in.op) || in.ops.empty()) {
        return false;
    }
    const Operand &dst = in.ops[0];
    if (decode_dst_shift(dst.token) != 0u || decode_dst_mod(dst.token) != 0u) {
        return true;
    }
    if (in.op != OP_MOV) {
        return true;
    }
    if (in.ops.size() >= 2u && decode_src_mod(in.ops[1].token) != SMOD_NONE) {
        return true;
    }
    return false;
}

} /* namespace */

bool insn_has_dst(uint32_t op) {
    switch (op) {
        case OP_NOP:
        case OP_IF:
        case OP_IFC:
        case OP_ELSE:
        case OP_ENDIF:
        case OP_LOOP:
        case OP_ENDLOOP:
        case OP_REP:
        case OP_ENDREP:
        case OP_BREAK:
        case OP_BREAKC:
        case OP_BREAKP:
        case OP_CALL:
        case OP_CALLNZ:
        case OP_LABEL:
        case OP_RET:
        case OP_DCL:
        case OP_DEF:
        case OP_DEFI:
        case OP_DEFB:
        case OP_TEXKILL:
        case OP_PHASE:
        case OP_COMMENT:
        case OP_END:
            return false;
        default:
            return true;
    }
}

uint32_t operand_needed_lanes(const Instruction &insn, size_t op_idx) {
    if (op_idx == 0u && insn_has_dst(insn.op)) return 0xFu;
    switch (insn.op) {
        case OP_DP3:
            return 0x7u; /* .xyz */
        case OP_DP4:
        case OP_M4x4:
        case OP_M4x3:
            return 0xFu;
        case OP_M3x4:
        case OP_M3x3:
        case OP_M3x2:
        case OP_NRM:
        case OP_CRS:
            return 0x7u;
        case OP_DP2ADD:
            return (op_idx == 3u) ? 0x1u : 0x3u;
        case OP_RCP:
        case OP_RSQ:
        case OP_EXP:
        case OP_EXPP:
        case OP_LOG:
        case OP_LOGP:
        case OP_SINCOS:
        case OP_IFC:
        case OP_BREAKC:
            return 0x1u;
        case OP_POW:
            return 0x1u;
        case OP_LIT:
            return 0xBu; /* x, y, w */
        case OP_TEXLD:
        case OP_TEXLDL:
        case OP_TEXLDD:
            if (op_idx == 1u) return 0xFu;
            return 0xFu;
        default:
            if (insn_has_dst(insn.op) && !insn.ops.empty()) {
                uint32_t wm = decode_wmask(insn.ops[0].token);
                return wm ? wm : 0xFu;
            }
            return 0xFu;
    }
}

bool semantic_to_user_loc(uint32_t usage, uint32_t uindex, uint32_t *out_loc) {
    if (!out_loc) return false;
    switch (usage) {
        case USAGE_COLOR:
            if (uindex < 2u) {
                *out_loc = kLocColor0 + uindex;
                return true;
            }
            return false;
        case USAGE_TEXCOORD:
            if (uindex < 16u) {
                *out_loc = kLocTexcoordBase + uindex;
                return true;
            }
            return false;
        case USAGE_FOG:
            if (uindex == 0u) {
                *out_loc = kLocFog0;
                return true;
            }
            return false;
        default:
            return false;
    }
}

uint64_t hash_sm3_bytecode(const uint32_t *bytecode, uint32_t max_dwords) {
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    if (!bytecode || max_dwords == 0u) return h;
    for (uint32_t i = 0u; i < max_dwords; ++i) {
        h ^= bytecode[i];
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= (h >> 31);
        if (bytecode[i] == OP_END) break;
    }
    return h;
}

bool parse_bytecode(const uint32_t *bytecode, uint32_t max_dwords, int is_ps_hint,
                    ParsedShader &out, std::string &err) {
    out = ParsedShader{};
    if (!bytecode || max_dwords < 2u) {
        err = "empty bytecode";
        return false;
    }

    const uint32_t ver = bytecode[0];
    const uint32_t prefix = ver >> 16;
    if (prefix == 0xFFFEu) {
        out.is_ps = false;
    } else if (prefix == 0xFFFFu) {
        out.is_ps = true;
    } else {
        err = "invalid shader version token";
        return false;
    }
    (void)is_ps_hint;

    out.major = (ver >> 8) & 0xFFu;
    out.minor = ver & 0xFFu;
    if (out.major < 1u || out.major > 3u) {
        err = "unsupported SM version";
        return false;
    }

    out.bytecode_hash = hash_sm3_bytecode(bytecode, max_dwords);

    uint32_t p = 1u;
    while (p < max_dwords) {
        const uint32_t tok = bytecode[p++];
        const uint32_t op = tok & 0xFFFFu;

        if (op == OP_END) {
            out.dword_count = p;
            return true;
        }
        if (op == OP_COMMENT) {
            const uint32_t len = (tok >> 16) & 0x7FFFu;
            if (p + len > max_dwords) {
                err = "truncated comment token";
                return false;
            }
            p += len;
            continue;
        }
        if (op == OP_PHASE) {
            continue;
        }

        uint32_t inst_len = (tok >> 24) & 0xFu;
        if (out.major < 2u && inst_len == 0u) {
            inst_len = sm1_fallback_operand_count(op);
        }
        if (p + inst_len > max_dwords) {
            err = "truncated instruction";
            return false;
        }

        const uint32_t end_p = p + inst_len;

        if (op == OP_DCL) {
            if (inst_len < 2u) { p = end_p; continue; }
            const uint32_t dcl_tok = bytecode[p];
            const uint32_t dst_tok = bytecode[p + 1u];
            const uint32_t rtype = decode_reg_type(dst_tok);
            const uint32_t rnum  = decode_reg_num(dst_tok);
            const uint32_t dmod  = decode_dst_mod(dst_tok);
            const bool centroid  = (dmod & 0x4u) != 0u;
            const bool pp        = (dmod & 0x2u) != 0u;

            if (rtype == REG_SAMPLER) {
                if (rnum < 16u) {
                    const uint32_t stype = (dcl_tok >> 27) & 0xFu;
                    out.samplers[rnum].declared = true;
                    out.samplers[rnum].stype = (stype == SAMP_CUBE || stype == SAMP_VOLUME) ? stype : SAMP_2D;
                    out.sampler_mask |= (1u << rnum);
                }
            } else {
                const uint32_t usage  = dcl_tok & 0xFu;
                const uint32_t uindex = (dcl_tok >> 16) & 0xFu;
                if (rtype == REG_INPUT && rnum < 16u) {
                    out.in_decls[rnum].declared = true;
                    out.in_decls[rnum].centroid = centroid;
                    out.in_decls[rnum].pp       = pp;
                    out.in_decls[rnum].usage    = usage;
                    out.in_decls[rnum].uindex   = uindex;
                    out.input_mask |= (1u << rnum);
                } else if (rtype == REG_ADDR_TEX && rnum < 8u && out.is_ps) {
                    out.in_decls[rnum].declared = true;
                    out.in_decls[rnum].centroid = centroid;
                    out.in_decls[rnum].pp       = pp;
                    out.in_decls[rnum].usage    = USAGE_TEXCOORD;
                    out.in_decls[rnum].uindex   = rnum;
                } else if (rtype == REG_OUTPUT && rnum < 16u) {
                    out.out_decls[rnum].declared = true;
                    out.out_decls[rnum].centroid = centroid;
                    out.out_decls[rnum].pp       = pp;
                    out.out_decls[rnum].usage    = (out.major < 3u) ? USAGE_TEXCOORD : usage;
                    out.out_decls[rnum].uindex   = (out.major < 3u) ? rnum : uindex;
                    out.output_mask |= (1u << rnum);
                } else if (rtype == REG_MISCTYPE) {
                    if (rnum == 0u) out.uses_vpos = true;
                    if (rnum == 1u) out.uses_vface = true;
                }
            }
            p = end_p;
            continue;
        }

        if (op == OP_DEF) {
            if (inst_len >= 5u) {
                const uint32_t dst_tok = bytecode[p];
                const uint32_t rtype = decode_reg_type(dst_tok);
                const uint32_t cnum  = canonical_const_num(rtype, decode_reg_num(dst_tok));
                DefFloat df{};
                df.bits[0] = bytecode[p + 1u];
                df.bits[1] = bytecode[p + 2u];
                df.bits[2] = bytecode[p + 3u];
                df.bits[3] = bytecode[p + 4u];
                out.def_floats[cnum] = df;
            }
            p = end_p;
            continue;
        }

        if (op == OP_DEFI) {
            if (inst_len >= 5u) {
                const uint32_t inum = decode_reg_num(bytecode[p]);
                DefInt di{};
                std::memcpy(&di.vals[0], &bytecode[p + 1u], 16u);
                out.def_ints[inum] = di;
            }
            p = end_p;
            continue;
        }

        if (op == OP_DEFB) {
            if (inst_len >= 2u) {
                const uint32_t bnum = decode_reg_num(bytecode[p]);
                DefBool db{};
                db.val = (bytecode[p + 1u] != 0u);
                out.def_bools[bnum] = db;
            }
            p = end_p;
            continue;
        }

        Instruction insn{};
        insn.raw_op     = tok;
        insn.op         = op;
        insn.spec       = (tok >> 16) & 0xFFu;
        insn.predicated = (tok & kPredicatedBit) != 0u;
        insn.coissue    = (tok & kCoissueBit) != 0u;

        uint32_t cur = p;
        const bool has_dst = insn_has_dst(op);

        auto read_operand = [&](Operand &opr, bool allow_rel) -> bool {
            if (cur >= end_p) return false;
            const uint32_t otok = bytecode[cur++];
            opr.token = otok;
            opr.rtype = decode_reg_type(otok);
            opr.rnum  = decode_reg_num(otok);
            if (is_const_reg(opr.rtype)) {
                opr.rnum  = canonical_const_num(opr.rtype, opr.rnum);
                opr.rtype = REG_CONST;
            }
            opr.has_rel   = false;
            opr.rel_token = 0u;
            if (allow_rel && (otok & kAddrModeRelativeBit) != 0u && out.major >= 2u) {
                if (cur < end_p) {
                    opr.has_rel   = true;
                    opr.rel_token = bytecode[cur++];
                    const uint32_t rel_rt = decode_reg_type(opr.rel_token);
                    if (rel_rt == REG_LOOP) out.uses_aL = true;
                    else out.uses_a0 = true;
                }
            }
            return true;
        };

        if (has_dst && cur < end_p) {
            Operand dst{};
            if (read_operand(dst, true)) {
                if (insn.predicated && cur < end_p) {
                    (void)read_operand(insn.pred_op, false);
                }
                insn.ops.push_back(dst);
            }
        }
        while (cur < end_p) {
            Operand src{};
            if (!read_operand(src, true)) break;
            insn.ops.push_back(src);
        }

        /* Track used registers, outputs, samplers, and constants */
        for (size_t k = 0; k < insn.ops.size(); ++k) {
            const Operand &o = insn.ops[k];
            const bool is_dst_op = (k == 0u && has_dst);
            if (o.rtype == REG_TEMP) {
                out.uses_temp = true;
                if (o.rnum > out.max_temp) out.max_temp = o.rnum;
            } else if (o.rtype == REG_CONST) {
                if (o.has_rel) out.uses_rel_const = true;
                if (out.def_floats.find(o.rnum) == out.def_floats.end()) {
                    const uint32_t reg_span = (op == OP_M4x4 || op == OP_M3x4) ? 4u :
                                              (op == OP_M4x3 || op == OP_M3x3) ? 3u :
                                              (op == OP_M3x2) ? 2u : 1u;
                    const uint32_t hi = o.rnum + reg_span;
                    if (hi > out.max_const_reg) out.max_const_reg = hi;
                }
            } else if (o.rtype == REG_ADDR_TEX) {
                if (!out.is_ps && is_dst_op) out.uses_a0 = true;
            } else if (o.rtype == REG_LOOP) {
                out.uses_aL = true;
            } else if (o.rtype == REG_COLOROUT && is_dst_op) {
                if (o.rnum < 4u) out.output_mask |= (1u << o.rnum);
            } else if (o.rtype == REG_DEPTHOUT && is_dst_op) {
                out.writes_depth = true;
            } else if (o.rtype == REG_TEXCRDOUT && is_dst_op && !out.is_ps && out.major < 3u) {
                if (o.rnum < 8u) out.output_mask |= (1u << o.rnum);
            } else if (o.rtype == REG_INPUT && !out.is_ps) {
                if (o.rnum < 16u) out.input_mask |= (1u << o.rnum);
            } else if (o.rtype == REG_INPUT && out.is_ps && out.major < 3u) {
                if (o.rnum < 2u) out.input_mask |= (1u << o.rnum);
            } else if (o.rtype == REG_SAMPLER) {
                if (o.rnum < 16u) out.sampler_mask |= (1u << o.rnum);
            } else if (o.rtype == REG_MISCTYPE) {
                if (o.rnum == 0u) out.uses_vpos = true;
                if (o.rnum == 1u) out.uses_vface = true;
            }
        }

        if (op == OP_TEXLD || op == OP_TEXLDL || op == OP_TEXLDD) {
            if (insn.ops.size() >= 3u) {
                out.sampler_mask |= (1u << (insn.ops[2].rnum & 0xFu));
            }
        }

        out.insns.push_back(std::move(insn));
        p = end_p;
    }

    out.dword_count = p;
    return true;
}

const RegDefSet *Fp16Analysis::find_rdef(size_t insn_idx, uint32_t rnum, uint32_t lane) const {
    if (insn_idx >= reaching_defs.size() || lane >= 4u) return nullptr;
    const uint32_t slot = rnum * 4u + lane;
    if (slot >= reaching_defs[insn_idx].size()) return nullptr;
    return &reaching_defs[insn_idx][slot];
}

bool Fp16Analysis::can_exec_fp16(const ParsedShader &ps, uint32_t ps_allowed_loc_mask,
                                 size_t insn_idx, bool adreno_relaxed) const {
    (void)ps_allowed_loc_mask;
    if (!enabled || !ps.is_ps || insn_idx >= ps.insns.size()) return false;
    const Instruction &in = ps.insns[insn_idx];
    if (!insn_has_dst(in.op) || in.ops.empty()) return false;
    if (is_high_prec_math_op(in.op)) return false;
    if (insn_idx < is_fp32_out.size() && is_fp32_out[insn_idx]) return false;
    if (insn_idx < is_fp32_sink_def.size() && is_fp32_sink_def[insn_idx]) return false;

    const Operand &dst = in.ops[0];
    if (dst.rtype == REG_DEPTHOUT) return false;
    if (dst.rtype == REG_TEMP && insn_idx < def_bank.size()) {
        const uint32_t wm = decode_wmask(dst.token);
        bool any16 = false;
        for (uint32_t l = 0; l < 4u; ++l) {
            if (((wm >> l) & 1u) && def_bank[insn_idx][l] == BANK_FP16) {
                any16 = true;
            }
        }
        return any16;
    }
    if (dst.rtype == REG_COLOROUT) {
        return adreno_relaxed || (insn_idx < is_fp32_out.size() && !is_fp32_out[insn_idx]);
    }
    return false;
}

void analyze_fp16(const ParsedShader &ps, const Fp16Options &opts, Fp16Analysis &out) {
    out = Fp16Analysis{};
    const size_t n = ps.insns.size();
    out.num_temps = ps.uses_temp ? (ps.max_temp + 1u) : 0u;
    out.def_bank.assign(n, {BANK_FP32, BANK_FP32, BANK_FP32, BANK_FP32});
    out.is_fp32_out.assign(n, 1u);
    out.is_fp32_sink_def.assign(n, 1u);
    out.is_fp32_sink_read.assign(n, {1u, 1u, 1u, 1u});
    out.insn_taint_flags.assign(n, TAINT_NONE);

    const uint32_t slots = out.num_temps * 4u;
    out.reaching_defs.assign(n, std::vector<RegDefSet>(slots));

    /* Step 1: Fixed-point structured reaching definitions across IF/ELSE/ENDIF & LOOP/REP/BREAK */
    struct CfEnv {
        bool is_loop = false;
        size_t hdr_idx = 0u;
        std::vector<RegDefSet> before;
        std::vector<RegDefSet> then_end;
    };
    std::unordered_map<size_t, std::vector<RegDefSet>> loop_back_env;
    for (size_t i = 0; i < n; ++i) {
        if (ps.insns[i].op == OP_LOOP || ps.insns[i].op == OP_REP) {
            loop_back_env[i] = std::vector<RegDefSet>(slots);
        }
    }

    const size_t max_rd_iters = std::min<size_t>(256u, std::max<size_t>(16u, n * 2u + 4u));
    for (size_t rd_iter = 0; rd_iter < max_rd_iters; ++rd_iter) {
        bool rd_changed = false;
        std::vector<RegDefSet> cur_env(slots);
        std::vector<CfEnv> cf_stack;
        std::unordered_map<size_t, std::vector<RegDefSet>> next_back_env;
        std::unordered_map<size_t, std::vector<RegDefSet>> next_break_env;
        for (const auto &kv : loop_back_env) {
            next_back_env[kv.first] = std::vector<RegDefSet>(slots);
            next_break_env[kv.first] = std::vector<RegDefSet>(slots);
        }

        for (size_t i = 0; i < n; ++i) {
            const Instruction &in = ps.insns[i];
            if (in.op == OP_LOOP || in.op == OP_REP) {
                merge_env(cur_env, loop_back_env[i]);
                if (!def_sets_equal(out.reaching_defs[i], cur_env)) {
                    out.reaching_defs[i] = cur_env;
                    rd_changed = true;
                }
                CfEnv ce{};
                ce.is_loop = true;
                ce.hdr_idx = i;
                ce.before = cur_env;
                cf_stack.push_back(std::move(ce));
                continue;
            }

            if (!def_sets_equal(out.reaching_defs[i], cur_env)) {
                out.reaching_defs[i] = cur_env;
                rd_changed = true;
            }

            if (in.op == OP_IF || in.op == OP_IFC) {
                CfEnv ce{};
                ce.is_loop = false;
                ce.hdr_idx = i;
                ce.before = cur_env;
                cf_stack.push_back(std::move(ce));
            } else if (in.op == OP_ELSE) {
                if (!cf_stack.empty() && !cf_stack.back().is_loop) {
                    cf_stack.back().then_end = cur_env;
                    cur_env = cf_stack.back().before;
                }
            } else if (in.op == OP_ENDIF) {
                if (!cf_stack.empty() && !cf_stack.back().is_loop) {
                    if (!cf_stack.back().then_end.empty()) {
                        merge_env(cur_env, cf_stack.back().then_end);
                    } else {
                        merge_env(cur_env, cf_stack.back().before);
                    }
                    cf_stack.pop_back();
                }
            } else if (in.op == OP_BREAK || in.op == OP_BREAKC || in.op == OP_BREAKP) {
                for (auto it = cf_stack.rbegin(); it != cf_stack.rend(); ++it) {
                    if (it->is_loop) {
                        merge_env(next_break_env[it->hdr_idx], cur_env);
                        break;
                    }
                }
            } else if (in.op == OP_ENDLOOP || in.op == OP_ENDREP) {
                if (!cf_stack.empty() && cf_stack.back().is_loop) {
                    const size_t lhdr = cf_stack.back().hdr_idx;
                    merge_env(next_back_env[lhdr], cur_env);
                    merge_env(cur_env, cf_stack.back().before);
                    merge_env(cur_env, next_break_env[lhdr]);
                    cf_stack.pop_back();
                }
            } else if (insn_has_dst(in.op) && !in.ops.empty()) {
                const Operand &dst = in.ops[0];
                if (dst.rtype == REG_TEMP && out.num_temps > 0u) {
                    const uint32_t wm = decode_wmask(dst.token);
                    if (dst.has_rel) {
                        /* Dynamic relative write r[a0.x/aL] may alias any temp register */
                        const std::vector<uint32_t> single_def{static_cast<uint32_t>(i)};
                        for (uint32_t r = 0; r < out.num_temps; ++r) {
                            for (uint32_t l = 0; l < 4u; ++l) {
                                if ((wm >> l) & 1u) {
                                    merge_def_set_changed(cur_env[r * 4u + l].defs, single_def);
                                }
                            }
                        }
                    } else if (dst.rnum < out.num_temps) {
                        for (uint32_t l = 0; l < 4u; ++l) {
                            if ((wm >> l) & 1u) {
                                if (in.predicated) {
                                    merge_def_set_changed(cur_env[dst.rnum * 4u + l].defs,
                                                          {static_cast<uint32_t>(i)});
                                } else {
                                    cur_env[dst.rnum * 4u + l].defs = {static_cast<uint32_t>(i)};
                                }
                            }
                        }
                    }
                }
            }
        }

        for (auto &kv : loop_back_env) {
            if (merge_env(kv.second, next_back_env[kv.first])) {
                rd_changed = true;
            }
        }
        out.rdef_fixed_point_iters = static_cast<uint32_t>(rd_iter + 1u);
        if (!rd_changed) break;
    }

    if (!ps.is_ps || opts.disable_fp16) {
        out.enabled = false;
        out.any_r_temp = ps.uses_temp;
        out.any_hr_temp = false;
        return;
    }

    out.enabled = true;

    /* Pre-scan cube samplers, CALL/CALLNZ/LABEL subroutines, and relative addressing */
    bool has_subroutine_cf = false;
    bool has_nonconst_rel  = false;
    for (uint32_t s = 0; s < 16u; ++s) {
        if (((ps.sampler_mask >> s) & 1u) != 0u && ps.samplers[s].stype == SAMP_CUBE) {
            out.cube_samp_mask |= (1u << s);
        }
    }
    out.is_water_cube_ps = (opts.water_refl_fp32 && out.cube_samp_mask != 0u);

    for (size_t i = 0; i < n; ++i) {
        const Instruction &in = ps.insns[i];
        if (in.op == OP_CALL || in.op == OP_CALLNZ || in.op == OP_LABEL) {
            has_subroutine_cf = true;
        }
        if (in.op == OP_MOVA) {
            out.has_conservative_cf_rel = true;
        }
        for (const Operand &opr : in.ops) {
            if (opr.has_rel) {
                out.has_conservative_cf_rel = true;
                if (opr.rtype != REG_CONST) {
                    has_nonconst_rel = true;
                }
            }
            if (opr.rtype == REG_LOOP) {
                out.has_conservative_cf_rel = true;
            }
        }
    }
    if (has_subroutine_cf || ps.uses_a0 || ps.uses_aL || ps.uses_rel_const) {
        out.has_conservative_cf_rel = true;
    }

    /* Compute water_2d_samp_mask when water_refl_fp32 is enabled:
     *   (1) 2D samplers co-occurring with SAMP_CUBE in the same PS, OR
     *   (2) 2D samplers sampled with dynamically perturbed UV (non-trivial arithmetic
     *       or dependent texture lookup on UV inputs). */
    const uint32_t all_shadow_samp = opts.depth_sampler_mask | opts.r32f_shadow_samp_mask |
                                     opts.hw_pcf_mask | opts.local_read_depth_mask;
    if (opts.water_refl_fp32) {
        if (out.cube_samp_mask != 0u) {
            for (uint32_t s = 0; s < 16u; ++s) {
                if (((ps.sampler_mask >> s) & 1u) == 0u) continue;
                if (ps.samplers[s].stype != SAMP_CUBE && ps.samplers[s].stype != SAMP_VOLUME) {
                    out.water_2d_samp_mask |= (1u << s);
                }
            }
        }

        auto is_uv_dynamically_perturbed = [&](size_t tex_idx, const Instruction &tex_in) -> bool {
            if (tex_in.ops.size() < 2u) return false;
            const Operand &coord = tex_in.ops[1];
            if (decode_src_mod(coord.token) != SMOD_NONE || coord.has_rel) {
                return true;
            }
            if (coord.rtype != REG_TEMP || coord.rnum >= out.num_temps) {
                return false;
            }
            const bool is_proj = (tex_in.op == OP_TEXLD && (tex_in.spec & 3u) == 1u);
            const uint32_t uv_lanes = is_proj ? 0x9u /* .x, .y, .w -> check 0xBu */ : 0x3u;
            const uint32_t check_lanes = is_proj ? 0xBu : 0x3u;
            (void)uv_lanes;

            std::vector<uint8_t> visited_def(n, 0u);
            std::vector<uint32_t> worklist;
            const uint32_t c_swiz = decode_swizzle(coord.token);
            for (uint32_t l = 0; l < 4u; ++l) {
                if (!((check_lanes >> l) & 1u)) continue;
                const uint32_t sc = (c_swiz >> (l * 2u)) & 3u;
                const RegDefSet *rds = out.find_rdef(tex_idx, coord.rnum, sc);
                if (!rds) continue;
                for (uint32_t def_i : rds->defs) {
                    if (def_i < n && !visited_def[def_i]) {
                        visited_def[def_i] = 1u;
                        worklist.push_back(def_i);
                    }
                }
            }

            while (!worklist.empty()) {
                const uint32_t di = worklist.back();
                worklist.pop_back();
                const Instruction &din = ps.insns[di];
                if (is_nontrivial_uv_def_insn(din)) {
                    return true;
                }
                /* Plain OP_MOV copy: follow its source operand if also REG_TEMP */
                if (din.op == OP_MOV && din.ops.size() >= 2u) {
                    const Operand &msrc = din.ops[1];
                    if (msrc.has_rel || decode_src_mod(msrc.token) != SMOD_NONE) {
                        return true;
                    }
                    if (msrc.rtype == REG_TEMP && msrc.rnum < out.num_temps) {
                        const uint32_t mswiz = decode_swizzle(msrc.token);
                        for (uint32_t l = 0; l < 4u; ++l) {
                            const uint32_t sc = (mswiz >> (l * 2u)) & 3u;
                            const RegDefSet *mrds = out.find_rdef(di, msrc.rnum, sc);
                            if (!mrds) continue;
                            for (uint32_t up_i : mrds->defs) {
                                if (up_i < n && !visited_def[up_i]) {
                                    visited_def[up_i] = 1u;
                                    worklist.push_back(up_i);
                                }
                            }
                        }
                    }
                }
            }
            return false;
        };

        for (size_t i = 0; i < n; ++i) {
            const Instruction &in = ps.insns[i];
            if ((in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD) && in.ops.size() >= 3u) {
                const uint32_t s_idx = in.ops[2].rnum & 0xFu;
                if (((all_shadow_samp >> s_idx) & 1u) != 0u) continue;
                if (ps.samplers[s_idx].stype == SAMP_CUBE || ps.samplers[s_idx].stype == SAMP_VOLUME) continue;
                if (is_uv_dynamically_perturbed(i, in)) {
                    out.water_2d_samp_mask |= (1u << s_idx);
                }
            }
        }
    }

    /* Step 2: Initialize taint on instructions & sources/sinks */
    std::vector<uint8_t> temp_taint(slots, TAINT_NONE);

    auto mark_operand_backward = [&](size_t insn_idx, const Operand &op, uint32_t needed_lanes, uint8_t flag) {
        if (op.rtype != REG_TEMP || out.num_temps == 0u) return;
        const uint32_t swiz = decode_swizzle(op.token);
        if (op.has_rel) {
            for (uint32_t r = 0; r < out.num_temps; ++r) {
                for (uint32_t l = 0; l < 4u; ++l) {
                    if (!((needed_lanes >> l) & 1u)) continue;
                    const uint32_t sc = (swiz >> (l * 2u)) & 3u;
                    temp_taint[r * 4u + sc] |= flag;
                    const RegDefSet *rds = out.find_rdef(insn_idx, r, sc);
                    if (rds) {
                        for (uint32_t def_i : rds->defs) {
                            if (def_i < n) out.insn_taint_flags[def_i] |= flag;
                        }
                    }
                }
            }
            return;
        }
        if (op.rnum >= out.num_temps) return;
        for (uint32_t l = 0; l < 4u; ++l) {
            if (!((needed_lanes >> l) & 1u)) continue;
            const uint32_t sc = (swiz >> (l * 2u)) & 3u;
            temp_taint[op.rnum * 4u + sc] |= flag;
            const RegDefSet *rds = out.find_rdef(insn_idx, op.rnum, sc);
            if (rds) {
                for (uint32_t def_i : rds->defs) {
                    if (def_i < n) out.insn_taint_flags[def_i] |= flag;
                }
            }
        }
    };

    /* Conservative promotion for CALL/CALLNZ/LABEL, non-const relative addressing, and water cube PS */
    if (has_subroutine_cf || has_nonconst_rel) {
        for (size_t i = 0; i < n; ++i) {
            out.insn_taint_flags[i] |= TAINT_CONSERVATIVE;
        }
    }
    if (out.is_water_cube_ps) {
        for (size_t i = 0; i < n; ++i) {
            out.insn_taint_flags[i] |= TAINT_WATER_REFL;
        }
    }

    /* Seed forward & sink taint */
    for (size_t i = 0; i < n; ++i) {
        const Instruction &in = ps.insns[i];

        /* Relative addressing (c[a0.x] / c[aL] / MOVA / aL): conservatively promote affected registers */
        bool insn_has_rel = (in.op == OP_MOVA);
        for (const Operand &opr : in.ops) {
            if (opr.has_rel || opr.rtype == REG_LOOP) {
                insn_has_rel = true;
                break;
            }
        }
        if (insn_has_rel) {
            out.insn_taint_flags[i] |= TAINT_CONSERVATIVE;
            out.is_fp32_out[i] = 1u;
            out.is_fp32_sink_def[i] = 1u;
            const size_t sk = insn_has_dst(in.op) ? 1u : 0u;
            for (size_t k = sk; k < in.ops.size(); ++k) {
                if (k < 4u) out.is_fp32_sink_read[i][k] = 1u;
                mark_operand_backward(i, in.ops[k], operand_needed_lanes(in, k), TAINT_CONSERVATIVE);
            }
        }

        if (in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD) {
            if (in.ops.size() >= 3u) {
                const uint32_t s_idx = in.ops[2].rnum & 0xFu;
                /* Coordinates feeding TEX* are strictly FP32 */
                out.is_fp32_sink_read[i][1] = 1u;
                mark_operand_backward(i, in.ops[1], 0xFu, TAINT_COORD);
                if (in.op == OP_TEXLDD && in.ops.size() >= 5u) {
                    out.is_fp32_sink_read[i][3] = 1u;
                    out.is_fp32_sink_read[i][4] = 1u;
                    mark_operand_backward(i, in.ops[3], 0xFu, TAINT_COORD);
                    mark_operand_backward(i, in.ops[4], 0xFu, TAINT_COORD);
                }

                const bool is_depth_samp    = ((all_shadow_samp >> s_idx) & 1u) != 0u;
                const bool is_cube_samp     = (ps.samplers[s_idx].stype == SAMP_CUBE);
                const bool is_water_2d_samp = (((out.water_2d_samp_mask >> s_idx) & 1u) != 0u);
                if (is_depth_samp) {
                    out.insn_taint_flags[i] |= TAINT_SHADOW | TAINT_DEPTH;
                    out.is_fp32_out[i] = 1u;
                    out.is_fp32_sink_def[i] = 1u;
                } else if (opts.water_refl_fp32 && (is_cube_samp || is_water_2d_samp)) {
                    /* Water / reflection cubemap and promoted 2D lookups stay FP32 */
                    out.insn_taint_flags[i] |= TAINT_WATER_REFL;
                    out.is_fp32_out[i] = 1u;
                    out.is_fp32_sink_def[i] = 1u;
                    mark_operand_backward(i, in.ops[1], 0xFu, TAINT_WATER_REFL);
                } else if (!insn_has_rel && out.insn_taint_flags[i] == TAINT_NONE) {
                    out.is_fp32_out[i] = 0u;
                    out.is_fp32_sink_def[i] = 0u;
                }
            }
            continue;
        }

        if (in.op == OP_TEXKILL) {
            out.insn_taint_flags[i] |= TAINT_DEPTH | TAINT_PRECISE;
            if (!in.ops.empty()) {
                out.is_fp32_sink_read[i][0] = 1u;
                mark_operand_backward(i, in.ops[0], 0xFu, TAINT_DEPTH | TAINT_PRECISE);
            }
            continue;
        }

        if (in.op == OP_IFC || in.op == OP_BREAKC) {
            out.insn_taint_flags[i] |= TAINT_SHADOW | TAINT_PRECISE;
            for (size_t k = 0; k < in.ops.size() && k < 4u; ++k) {
                out.is_fp32_sink_read[i][k] = 1u;
                mark_operand_backward(i, in.ops[k], 0x1u, TAINT_SHADOW | TAINT_PRECISE);
            }
            continue;
        }

        if (insn_has_dst(in.op) && !in.ops.empty()) {
            const Operand &dst = in.ops[0];
            if (dst.rtype == REG_DEPTHOUT) {
                out.insn_taint_flags[i] |= TAINT_DEPTH;
                out.is_fp32_out[i] = 1u;
                out.is_fp32_sink_def[i] = 1u;
                for (size_t k = 1u; k < in.ops.size(); ++k) {
                    if (k < 4u) out.is_fp32_sink_read[i][k] = 1u;
                    mark_operand_backward(i, in.ops[k], operand_needed_lanes(in, k), TAINT_DEPTH);
                }
                continue;
            }
            if (dst.rtype == REG_COLOROUT && dst.rnum < 4u) {
                if (((opts.ps_fp32_rt_mask >> dst.rnum) & 1u) != 0u) {
                    out.is_fp32_out[i] = 1u;
                    out.is_fp32_sink_def[i] = 1u;
                    for (size_t k = 1u; k < in.ops.size(); ++k) {
                        if (k < 4u) out.is_fp32_sink_read[i][k] = 1u;
                    }
                    if (is_high_prec_math_op(in.op)) {
                        out.insn_taint_flags[i] |= TAINT_PRECISE;
                        for (size_t k = 1u; k < in.ops.size(); ++k) {
                            mark_operand_backward(i, in.ops[k], operand_needed_lanes(in, k), TAINT_PRECISE);
                        }
                    }
                    continue;
                }
            }
            if (is_high_prec_math_op(in.op)) {
                out.insn_taint_flags[i] |= TAINT_PRECISE;
                out.is_fp32_out[i] = 1u;
                out.is_fp32_sink_def[i] = 1u;
                for (size_t k = 1u; k < in.ops.size(); ++k) {
                    if (k < 4u) out.is_fp32_sink_read[i][k] = 1u;
                    const uint32_t lanes = operand_needed_lanes(in, k);
                    mark_operand_backward(i, in.ops[k], lanes, TAINT_PRECISE);
                    if (k == 2u && in.ops[k].rtype == REG_TEMP) {
                        const uint32_t extra_rows =
                            (in.op == OP_M4x4 || in.op == OP_M3x4) ? 3u :
                            (in.op == OP_M4x3 || in.op == OP_M3x3) ? 2u :
                            (in.op == OP_M3x2) ? 1u : 0u;
                        for (uint32_t er = 1u; er <= extra_rows; ++er) {
                            Operand row_op = in.ops[k];
                            row_op.rnum += er;
                            row_op.token = (row_op.token & ~0xFF07FFu) | (0xE4u << 16) | (row_op.rnum & 0x7FFu);
                            mark_operand_backward(i, row_op, lanes, TAINT_PRECISE);
                        }
                    }
                }
            } else if (!insn_has_rel && out.insn_taint_flags[i] == TAINT_NONE) {
                out.is_fp32_out[i] = 0u;
                out.is_fp32_sink_def[i] = 0u;
                for (size_t k = 1u; k < in.ops.size() && k < 4u; ++k) {
                    out.is_fp32_sink_read[i][k] = 0u;
                }
            }
        }

        /* Any instruction reading VPOS / TEXCOORD / FOG / depth-tainted temp propagates taint */
        for (size_t k = (insn_has_dst(in.op) ? 1u : 0u); k < in.ops.size(); ++k) {
            const Operand &src = in.ops[k];
            if (src.rtype == REG_MISCTYPE && src.rnum == 0u) {
                out.insn_taint_flags[i] |= TAINT_COORD;
            } else if (src.rtype == REG_ADDR_TEX) {
                out.insn_taint_flags[i] |= TAINT_COORD;
            } else if (src.rtype == REG_INPUT && src.rnum < 16u && ps.in_decls[src.rnum].declared) {
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps.in_decls[src.rnum].usage, ps.in_decls[src.rnum].uindex, &loc)) {
                    if (loc >= kLocTexcoordBase) {
                        out.insn_taint_flags[i] |= TAINT_COORD;
                    }
                }
            }
        }
    }

    /* Step 3: Bounded fixed-point bidirectional taint propagation until convergence */
    static constexpr uint8_t kBackwardMask =
        TAINT_DEPTH | TAINT_COORD | TAINT_SHADOW | TAINT_WATER_REFL | TAINT_PRECISE | TAINT_CONSERVATIVE;
    static constexpr uint8_t kForwardAlwaysMask =
        TAINT_DEPTH | TAINT_SHADOW | TAINT_WATER_REFL | TAINT_CONSERVATIVE;
    static constexpr uint8_t kForwardStrictMask =
        TAINT_COORD | TAINT_PRECISE;

    const size_t max_taint_iters = std::min<size_t>(4096u, std::max<size_t>(64u, n * 6u + 16u));
    for (size_t iter = 0; iter < max_taint_iters; ++iter) {
        bool changed = false;

        /* Backward: if instruction i is tainted, taint its reaching source definitions */
        for (size_t i = n; i-- > 0;) {
            const uint8_t tf = out.insn_taint_flags[i];
            if ((tf & kBackwardMask) == 0u) continue;
            const Instruction &in = ps.insns[i];
            const size_t sk = insn_has_dst(in.op) ? 1u : 0u;
            for (size_t k = sk; k < in.ops.size(); ++k) {
                const Operand &src = in.ops[k];
                if (src.rtype != REG_TEMP || out.num_temps == 0u) continue;
                const uint32_t lanes = operand_needed_lanes(in, k);
                const uint32_t swiz  = decode_swizzle(src.token);
                const uint32_t r_begin = src.has_rel ? 0u : src.rnum;
                const uint32_t r_end   = src.has_rel ? out.num_temps : std::min(src.rnum + 1u, out.num_temps);
                for (uint32_t r = r_begin; r < r_end; ++r) {
                    for (uint32_t l = 0; l < 4u; ++l) {
                        if (!((lanes >> l) & 1u)) continue;
                        const uint32_t sc = (swiz >> (l * 2u)) & 3u;
                        const RegDefSet *rds = out.find_rdef(i, r, sc);
                        if (!rds) continue;
                        for (uint32_t def_i : rds->defs) {
                            if (def_i < n) {
                                const uint8_t prev = out.insn_taint_flags[def_i];
                                const uint8_t next = prev | (tf & kBackwardMask);
                                if (next != prev) {
                                    out.insn_taint_flags[def_i] = next;
                                    changed = true;
                                }
                            }
                        }
                    }
                }
            }
        }

        /* Forward: if any source operand of instruction i was defined by a tainted instruction,
           taint instruction i */
        for (size_t i = 0; i < n; ++i) {
            const Instruction &in = ps.insns[i];
            const size_t sk = insn_has_dst(in.op) ? 1u : 0u;
            uint8_t acc = out.insn_taint_flags[i];
            for (size_t k = sk; k < in.ops.size(); ++k) {
                const Operand &src = in.ops[k];
                if (src.rtype != REG_TEMP || out.num_temps == 0u) continue;
                const uint32_t lanes = operand_needed_lanes(in, k);
                const uint32_t swiz  = decode_swizzle(src.token);
                const uint32_t r_begin = src.has_rel ? 0u : src.rnum;
                const uint32_t r_end   = src.has_rel ? out.num_temps : std::min(src.rnum + 1u, out.num_temps);
                for (uint32_t r = r_begin; r < r_end; ++r) {
                    for (uint32_t l = 0; l < 4u; ++l) {
                        if (!((lanes >> l) & 1u)) continue;
                        const uint32_t sc = (swiz >> (l * 2u)) & 3u;
                        const RegDefSet *rds = out.find_rdef(i, r, sc);
                        if (!rds) continue;
                        for (uint32_t def_i : rds->defs) {
                            if (def_i < n) {
                                const uint8_t dtf = out.insn_taint_flags[def_i];
                                acc |= (dtf & kForwardAlwaysMask);
                                if (opts.strict_fp16_taint) {
                                    acc |= (dtf & kForwardStrictMask);
                                }
                            }
                        }
                    }
                }
            }
            if (acc != out.insn_taint_flags[i]) {
                out.insn_taint_flags[i] = acc;
                changed = true;
            }
        }

        out.taint_fixed_point_iters = static_cast<uint32_t>(iter + 1u);
        if (!changed) break;
        if (iter + 1u == max_taint_iters) {
            /* Guaranteed termination fallback: conservatively promote all remaining ops to FP32 */
            for (size_t i = 0; i < n; ++i) {
                out.insn_taint_flags[i] |= TAINT_CONSERVATIVE;
            }
        }
    }

    /* Step 4: Assign per-lane banks (BANK_FP32 vs BANK_FP16) & unify multi-def merge points */
    for (size_t i = 0; i < n; ++i) {
        const Instruction &in = ps.insns[i];
        const bool tainted = (out.insn_taint_flags[i] != TAINT_NONE) ||
                             is_high_prec_math_op(in.op);
        if (tainted) {
            out.is_fp32_out[i] = 1u;
            out.is_fp32_sink_def[i] = 1u;
            for (uint32_t l = 0; l < 4u; ++l) {
                out.def_bank[i][l] = BANK_FP32;
                out.is_fp32_sink_read[i][l] = 1u;
            }
        } else if (insn_has_dst(in.op) && !in.ops.empty()) {
            const Operand &dst = in.ops[0];
            const bool is_fp32_color = (dst.rtype == REG_COLOROUT && dst.rnum < 4u &&
                                        ((opts.ps_fp32_rt_mask >> dst.rnum) & 1u) != 0u);
            const uint8_t b = is_fp32_color ? BANK_FP32 : BANK_FP16;
            for (uint32_t l = 0; l < 4u; ++l) {
                out.def_bank[i][l] = b;
            }
        }
    }

    /* Unify banks across IF/ELSE and LOOP/REP phi-merges so a temp read never straddles r_vars/hr_vars */
    for (size_t u_iter = 0; u_iter < max_rd_iters; ++u_iter) {
        bool u_changed = false;
        for (size_t i = 0; i < n; ++i) {
            for (uint32_t slot = 0; slot < slots; ++slot) {
                const auto &defs = out.reaching_defs[i][slot].defs;
                if (defs.size() <= 1u) continue;
                const uint32_t lane = slot & 3u;
                bool any32 = false;
                for (uint32_t d : defs) {
                    if (d < n && out.def_bank[d][lane] == BANK_FP32) {
                        any32 = true;
                        break;
                    }
                }
                if (any32) {
                    for (uint32_t d : defs) {
                        if (d < n && out.def_bank[d][lane] != BANK_FP32) {
                            for (uint32_t l = 0; l < 4u; ++l) {
                                out.def_bank[d][l] = BANK_FP32;
                            }
                            out.is_fp32_out[d] = 1u;
                            out.is_fp32_sink_def[d] = 1u;
                            u_changed = true;
                        }
                    }
                }
            }
        }
        if (!u_changed) break;
    }

    out.any_r_temp = false;
    out.any_hr_temp = false;
    for (size_t i = 0; i < n; ++i) {
        const Instruction &in = ps.insns[i];
        if (!insn_has_dst(in.op) || in.ops.empty()) continue;
        if (in.ops[0].rtype != REG_TEMP) continue;
        for (uint32_t l = 0; l < 4u; ++l) {
            if (out.def_bank[i][l] == BANK_FP16) out.any_hr_temp = true;
            else out.any_r_temp = true;
        }
    }

    /* Ensure at least r_vars are allocated if any instruction reads an uninitialized temp */
    if (ps.uses_temp && !out.any_r_temp && !out.any_hr_temp) {
        out.any_r_temp = true;
    }
}

void lower_to_ssa(const ParsedShader &ps, const Fp16Analysis &fp16, SsaProgram &out_ssa) {
    out_ssa = SsaProgram{};
    out_ssa.is_ps = ps.is_ps;

    uint32_t next_id = 1u;
    std::unordered_map<uint32_t, uint32_t> reg_cur_val; /* (rtype<<16)|rnum -> SsaValue.id */

    auto make_val = [&](SsaType ty, PrecBank prec, uint32_t src_i, uint8_t taint) -> uint32_t {
        SsaValue v{};
        v.id = next_id++;
        v.type = ty;
        v.precision = prec;
        v.source_insn = src_i;
        v.taint_flags = taint;
        out_ssa.values.push_back(v);
        return v.id;
    };

    for (size_t i = 0; i < ps.insns.size(); ++i) {
        const Instruction &in = ps.insns[i];
        if (is_cf_op(in.op)) continue;

        SsaInst si{};
        si.parsed_idx = static_cast<uint32_t>(i);
        si.op = in.op;
        si.taint_flags = (i < fp16.insn_taint_flags.size()) ? fp16.insn_taint_flags[i] : TAINT_NONE;
        const bool is_16 = fp16.can_exec_fp16(ps, 0xFFFFFFFFu, i, false);
        si.exec_prec = is_16 ? BANK_FP16 : BANK_FP32;

        const size_t sk = insn_has_dst(in.op) ? 1u : 0u;
        for (size_t k = sk; k < in.ops.size(); ++k) {
            const Operand &src = in.ops[k];
            const uint32_t key = (src.rtype << 16) | src.rnum;
            auto it = reg_cur_val.find(key);
            if (it != reg_cur_val.end()) {
                si.src_val_ids.push_back(it->second);
            } else {
                const bool insn_fp32 = (i >= fp16.is_fp32_out.size()) || fp16.is_fp32_out[i];
                const PrecBank sprec = (fp16.enabled && src.rtype == REG_INPUT && ps.is_ps &&
                                        src.rnum < 2u && !insn_fp32)
                    ? BANK_FP16 : BANK_FP32;
                uint32_t sv = make_val(SsaType::Vec4F32, sprec, static_cast<uint32_t>(i), si.taint_flags);
                reg_cur_val[key] = sv;
                si.src_val_ids.push_back(sv);
            }
        }

        if (insn_has_dst(in.op) && !in.ops.empty()) {
            const Operand &dst = in.ops[0];
            const uint32_t key = (dst.rtype << 16) | dst.rnum;
            SsaType dty = (dst.rtype == REG_DEPTHOUT) ? SsaType::F32 : SsaType::Vec4F32;
            si.dst_val_id = make_val(dty, si.exec_prec, static_cast<uint32_t>(i), si.taint_flags);
            reg_cur_val[key] = si.dst_val_id;
        }

        out_ssa.total_ops++;
        if (si.exec_prec == BANK_FP16) out_ssa.fp16_ops++;
        if (si.taint_flags != TAINT_NONE) out_ssa.exempt_ops++;
        out_ssa.insts.push_back(std::move(si));
    }
}

} /* namespace dw8::sm3 */