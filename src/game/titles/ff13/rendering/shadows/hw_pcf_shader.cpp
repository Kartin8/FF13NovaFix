#include "game/titles/ff13/rendering/shadows/hw_pcf_shader.h"

#include "diagnostics/log.h"
#include "game/titles/ff13/rendering/shadows/hw_pcf_kernel.h"

#include <cstdint>
#include <cstring>

namespace novafix::game::ff13_hw_shadow_pcf {
namespace {

constexpr DWORD kPs30Version = 0xFFFF0300u;
constexpr DWORD kOpMov       = 0x0001u;
constexpr DWORD kOpAdd       = 0x0002u;
constexpr DWORD kOpMul       = 0x0005u;
constexpr DWORD kOpDcl       = 0x001Fu;
constexpr DWORD kOpDefI      = 0x0030u;
constexpr DWORD kOpDefB      = 0x0031u;
constexpr DWORD kOpTex       = 0x0042u;
constexpr DWORD kOpDef       = 0x0051u;
constexpr DWORD kOpCmp       = 0x0058u;
constexpr DWORD kOpPhase     = 0xFFFDu;
constexpr DWORD kOpComment   = 0xFFFEu;
constexpr DWORD kOpEnd       = 0xFFFFu;
constexpr DWORD kCtabFourCC  = 0x42415443u; // 'CTAB'
constexpr DWORD kRegTemp     = 0u;
constexpr DWORD kRegConst    = 2u;
constexpr DWORD kRegSampler  = 10u;
constexpr DWORD kModNegate   = 1u;
constexpr UINT  kMaxPs30Consts = 224u;
constexpr UINT  kMaxInsns      = 1024u;
constexpr UINT  kMaxTaps       = 32u;

__forceinline DWORD RegType(DWORD tok) noexcept {
    return ((tok >> 28) & 0x7u) | ((tok >> 8) & 0x18u);
}

__forceinline DWORD RegNum(DWORD tok) noexcept {
    return tok & 0x7FFu;
}

__forceinline DWORD SrcMod(DWORD tok) noexcept {
    return (tok >> 24) & 0xFu;
}

__forceinline DWORD SwizzleComp(DWORD tok, UINT comp) noexcept {
    return (tok >> (16u + comp * 2u)) & 0x3u;
}

__forceinline DWORD MakeTempSrc(DWORD reg, DWORD c0, DWORD c1, DWORD c2,
                                DWORD c3) noexcept {
    return 0x80000000u | (reg & 0x7FFu) |
           ((c0 & 3u) << 16) | ((c1 & 3u) << 18) |
           ((c2 & 3u) << 20) | ((c3 & 3u) << 22);
}

__forceinline DWORD MakeTempDst(DWORD reg, DWORD writeMask) noexcept {
    return 0x80000000u | (reg & 0x7FFu) | ((writeMask & 0xFu) << 16);
}

__forceinline DWORD MakeConstSrc(DWORD reg, DWORD c0, DWORD c1, DWORD c2,
                                 DWORD c3, bool negate) noexcept {
    return 0xA0000000u | (reg & 0x7FFu) |
           ((c0 & 3u) << 16) | ((c1 & 3u) << 18) |
           ((c2 & 3u) << 20) | ((c3 & 3u) << 22) |
           (negate ? (kModNegate << 24) : 0u);
}

__forceinline DWORD MakeConstDst(DWORD reg) noexcept {
    return 0xA00F0000u | (reg & 0x7FFu);
}

__forceinline DWORD FloatBits(float v) noexcept {
    DWORD bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

uint32_t FindShadowSamplerMask(const DWORD* tokens, UINT tokenCount,
                               bool& sawCtab,
                               bool usedConst[kMaxPs30Consts]) noexcept {
    sawCtab = false;
    uint32_t mask = 0u;
    UINT i = 1u;
    while (i < tokenCount) {
        const DWORD t = tokens[i];
        const DWORD op = t & 0xFFFFu;
        if (op == kOpEnd) break;
        if (op == kOpComment) {
            const UINT count = (t >> 16) & 0x7FFFu;
            if (i + 1u + count > tokenCount) break;
            if (count >= 8u && tokens[i + 1u] == kCtabFourCC) {
                sawCtab = true;
                const BYTE* const blob =
                    reinterpret_cast<const BYTE*>(&tokens[i + 2u]);
                const UINT blobSize = (count - 1u) * 4u;
                if (blobSize >= 28u) {
                    uint32_t numConsts = 0u;
                    uint32_t cinfoOff = 0u;
                    std::memcpy(&numConsts, blob + 12u, sizeof(numConsts));
                    std::memcpy(&cinfoOff, blob + 16u, sizeof(cinfoOff));
                    if (numConsts <= 512u && cinfoOff < blobSize &&
                        numConsts * 20u <= blobSize - cinfoOff) {
                        for (uint32_t ci = 0u; ci < numConsts; ++ci) {
                            const BYTE* const entry = blob + cinfoOff + ci * 20u;
                            uint32_t nameOff = 0u;
                            uint16_t regSet = 0u;
                            uint16_t regIdx = 0u;
                            uint16_t regCnt = 0u;
                            std::memcpy(&nameOff, entry + 0u, 4u);
                            std::memcpy(&regSet, entry + 4u, 2u);
                            std::memcpy(&regIdx, entry + 6u, 2u);
                            std::memcpy(&regCnt, entry + 8u, 2u);
                            if (regSet == 2u) {
                                for (uint16_t r = 0u; r < regCnt; ++r) {
                                    const UINT c = static_cast<UINT>(regIdx) + r;
                                    if (c < kMaxPs30Consts) usedConst[c] = true;
                                }
                            }
                            if (regSet != 3u || nameOff >= blobSize) continue;
                            const char* const name =
                                reinterpret_cast<const char*>(blob + nameOff);
                            const UINT maxLen = blobSize - nameOff;
                            bool match = false;
                            for (UINT k = 0u; k + 6u <= maxLen && name[k]; ++k) {
                                if (std::memcmp(name + k, "shadow", 6u) == 0 ||
                                    std::memcmp(name + k, "Shadow", 6u) == 0) {
                                    match = true;
                                    break;
                                }
                            }
                            if (match) {
                                for (uint16_t r = 0u; r < regCnt; ++r) {
                                    const UINT s = static_cast<UINT>(regIdx) + r;
                                    if (s < 16u) mask |= (1u << s);
                                }
                            }
                        }
                    }
                }
            }
            i += 1u + count;
        } else {
            const UINT count = (t >> 24) & 0xFu;
            i += 1u + count;
        }
    }
    return mask;
}

struct InsnSpan {
    UINT pos;
    UINT len;
    DWORD op;
};

enum class TapOutputMode : uint8_t {
    Direct,     // mov cDst, rDst.xxxx          (result = pcf)
    ScaleConst, // mul cDst, rDst.xxxx, scaleTok (result = pcf * W)
    Invert,     // add cDst, oneTok, -rDst.xxxx (result = 1.0 - pcf)
};

struct TapPatch {
    UINT texInsnIdx;
    UINT addInsnIdx;
    UINT cmpInsnIdx;
    DWORD dstReg;
    DWORD coordReg;
    DWORD coordTok;
    DWORD refReg;
    DWORD refComp;
    DWORD cmpDstTok;
    DWORD oneTok;
    DWORD scaleTok;
    TapOutputMode outMode;
};

} // namespace

UINT PatchShadowReceiverBytecode(const DWORD* src, UINT shadowWidth,
                                 UINT maxPs30Slots, DWORD* outBuf, UINT outCap,
                                 ShaderPatchStats& stats) noexcept {
    stats = {};
    if (!src || src[0] != kPs30Version) return 0u;

    UINT srcLen = 1u;
    constexpr UINT kMaxSrcTokens = 8192u;
    while (srcLen < kMaxSrcTokens) {
        const DWORD t = src[srcLen];
        const DWORD op = t & 0xFFFFu;
        if (op == kOpEnd) {
            ++srcLen;
            break;
        }
        if (op == kOpComment) {
            const UINT cnt = (t >> 16) & 0x7FFFu;
            srcLen += 1u + cnt;
        } else {
            const UINT cnt = (t >> 24) & 0xFu;
            srcLen += 1u + cnt;
        }
    }
    if (srcLen >= kMaxSrcTokens || src[srcLen - 1u] != kOpEnd) return 0u;

    bool usedConst[kMaxPs30Consts]{};
    const uint32_t shadowSamplerMask =
        FindShadowSamplerMask(src, srcLen, stats.sawCtab, usedConst);
    if (shadowSamplerMask == 0u) return 0u;
    stats.sawShadowCtab = true;

    InsnSpan insns[kMaxInsns];
    UINT insnCount = 0u;
    UINT pos = 1u;
    while (pos < srcLen && insnCount < kMaxInsns) {
        const DWORD t = src[pos];
        const DWORD op = t & 0xFFFFu;
        UINT len = 1u;
        if (op == kOpEnd) {
            len = 1u;
        } else if (op == kOpComment) {
            len = 1u + ((t >> 16) & 0x7FFFu);
        } else {
            len = 1u + ((t >> 24) & 0xFu);
        }
        if (pos + len > srcLen) return 0u;
        insns[insnCount++] = {pos, len, op};
        pos += len;
        if (op == kOpEnd) break;
    }
    if (insnCount == 0u || insns[insnCount - 1u].op != kOpEnd) return 0u;

    struct DefConst {
        DWORD reg;
        float v[4];
    };
    DefConst defs[32]{};
    UINT defCount = 0u;
    uint32_t usedTempMask = 0u;
    UINT execInsnCount = 0u;

    for (UINT idx = 0u; idx < insnCount; ++idx) {
        const DWORD op = insns[idx].op;
        if (op == kOpComment || op == kOpEnd) continue;
        if (op == kOpDef && insns[idx].len == 6u) {
            const DWORD dTok = src[insns[idx].pos + 1u];
            if (RegType(dTok) == kRegConst) {
                const DWORD r = RegNum(dTok);
                if (r < kMaxPs30Consts) usedConst[r] = true;
                if (defCount < 32u) {
                    DefConst& dc = defs[defCount++];
                    dc.reg = r;
                    std::memcpy(dc.v, &src[insns[idx].pos + 2u], 16u);
                }
            }
            continue;
        }
        if (op != kOpDcl && op != kOpDefB && op != kOpDefI && op != kOpPhase) {
            ++execInsnCount;
        }
        for (UINT k = 1u; k < insns[idx].len; ++k) {
            const DWORD pTok = src[insns[idx].pos + k];
            const DWORD rt = RegType(pTok);
            if (rt == kRegTemp) {
                const DWORD r = RegNum(pTok);
                if (r < 32u) usedTempMask |= (1u << r);
            } else if (rt == kRegConst) {
                const DWORD c = RegNum(pTok);
                if (c < kMaxPs30Consts) usedConst[c] = true;
            }
        }
    }

    DWORD freeTemps[3] = {32u, 32u, 32u};
    UINT freeTempCount = 0u;
    for (UINT r = 0u; r < 32u && freeTempCount < 3u; ++r) {
        if ((usedTempMask & (1u << r)) == 0u) {
            freeTemps[freeTempCount++] = static_cast<DWORD>(r);
        }
    }
    if (freeTempCount == 0u) return 0u;
    const DWORD scratchReg = freeTemps[0];

    DWORD cOffReg = kMaxPs30Consts;
    DWORD cParamReg = kMaxPs30Consts;
    for (int c = static_cast<int>(kMaxPs30Consts) - 1; c >= 0; --c) {
        if (!usedConst[c]) {
            if (cOffReg == kMaxPs30Consts) {
                cOffReg = static_cast<DWORD>(c);
            } else {
                cParamReg = static_cast<DWORD>(c);
                break;
            }
        }
    }

    auto tryGetConstScalar = [&](DWORD tok, float& outVal) -> bool {
        if (RegType(tok) != kRegConst) return false;
        const DWORD mod = SrcMod(tok);
        if (mod != 0u && mod != kModNegate) return false;
        const DWORD r = RegNum(tok);
        const DWORD c0 = SwizzleComp(tok, 0u);
        for (UINT d = 0u; d < defCount; ++d) {
            if (defs[d].reg == r) {
                float v = defs[d].v[c0];
                if (mod == kModNegate) v = -v;
                outVal = v;
                return true;
            }
        }
        return false;
    };

    DWORD defOneTok = 0u;
    for (UINT d = 0u; d < defCount && defOneTok == 0u; ++d) {
        for (UINT c = 0u; c < 4u; ++c) {
            if (defs[d].v[c] == 1.0f) {
                defOneTok = 0xA0000000u | (defs[d].reg & 0x7FFu) |
                            (c << 16) | (c << 18) | (c << 20) | (c << 22);
                break;
            }
        }
    }

    TapPatch taps[kMaxTaps];
    UINT tapCount = 0u;
    UINT totalShadowTex = 0u;

    for (UINT idx = 0u; idx < insnCount; ++idx) {
        if (insns[idx].op != kOpTex || insns[idx].len != 4u) continue;
        const DWORD dstTok   = src[insns[idx].pos + 1u];
        const DWORD coordTok = src[insns[idx].pos + 2u];
        const DWORD sampTok  = src[insns[idx].pos + 3u];
        if (RegType(sampTok) != kRegSampler) continue;
        const DWORD sampNum = RegNum(sampTok);
        if (sampNum >= 16u || (shadowSamplerMask & (1u << sampNum)) == 0u) {
            continue;
        }
        ++totalShadowTex;
        if (RegType(dstTok) != kRegTemp || RegType(coordTok) != kRegTemp) {
            return 0u;
        }
        if (tapCount >= kMaxTaps) return 0u;

        const DWORD dstR = RegNum(dstTok);
        const DWORD coordR = RegNum(coordTok);
        bool matched = false;
        const UINT searchEnd = (idx + 96u < insnCount) ? (idx + 96u) : insnCount;
        for (UINT j = idx + 1u; j + 1u < searchEnd; ++j) {
            if (insns[j].op != kOpAdd || insns[j].len != 4u) continue;
            const DWORD aDst = src[insns[j].pos + 1u];
            const DWORD aS0  = src[insns[j].pos + 2u];
            const DWORD aS1  = src[insns[j].pos + 3u];
            DWORD refTok = 0u;
            bool isRefMinusDepth = false;
            if (RegType(aS1) == kRegTemp && RegNum(aS1) == dstR &&
                SrcMod(aS1) == kModNegate && RegType(aS0) == kRegTemp &&
                SrcMod(aS0) == 0u) {
                refTok = aS0;
                isRefMinusDepth = true;
            } else if (RegType(aS0) == kRegTemp && RegNum(aS0) == dstR &&
                       SrcMod(aS0) == kModNegate && RegType(aS1) == kRegTemp &&
                       SrcMod(aS1) == 0u) {
                refTok = aS1;
                isRefMinusDepth = true;
            } else if (RegType(aS0) == kRegTemp && RegNum(aS0) == dstR &&
                       SrcMod(aS0) == 0u && RegType(aS1) == kRegTemp &&
                       SrcMod(aS1) == kModNegate) {
                refTok = aS1;
                isRefMinusDepth = false;
            } else if (RegType(aS1) == kRegTemp && RegNum(aS1) == dstR &&
                       SrcMod(aS1) == 0u && RegType(aS0) == kRegTemp &&
                       SrcMod(aS0) == kModNegate) {
                refTok = aS0;
                isRefMinusDepth = false;
            } else {
                continue;
            }
            if (RegType(aDst) != kRegTemp) continue;
            if (insns[j + 1u].op != kOpCmp || insns[j + 1u].len != 5u) {
                continue;
            }
            const DWORD cDst = src[insns[j + 1u].pos + 1u];
            const DWORD cS0  = src[insns[j + 1u].pos + 2u];
            const DWORD cS1  = src[insns[j + 1u].pos + 3u];
            const DWORD cS2  = src[insns[j + 1u].pos + 4u];
            if (RegType(cS0) != kRegTemp || RegNum(cS0) != RegNum(aDst)) {
                continue;
            }
            float v1 = 0.0f;
            float v2 = 0.0f;
            const bool ok1 = tryGetConstScalar(cS1, v1);
            const bool ok2 = tryGetConstScalar(cS2, v2);
            // cmp(x, v1, v2) -> (x >= 0) ? v1 : v2; hw PCF returns (refZ <= depth) ? 1 : 0.
            const float litVal = isRefMinusDepth ? v2 : v1;
            const float shdVal = isRefMinusDepth ? v1 : v2;
            const DWORD litTok = isRefMinusDepth ? cS2 : cS1;
            const DWORD shdTok = isRefMinusDepth ? cS1 : cS2;

            TapOutputMode mode = TapOutputMode::Direct;
            DWORD oneTok = defOneTok;
            DWORD scaleTok = 0u;
            bool validCmp = false;

            if (ok1 && ok2 && oneTok != 0u) {
                if (shdVal == 0.0f && litVal == 1.0f) {
                    mode = TapOutputMode::Direct;
                    validCmp = true;
                } else if (shdVal == 0.0f && litVal > 0.0f && litVal < 1.0f) {
                    mode = TapOutputMode::ScaleConst;
                    scaleTok = litTok;
                    validCmp = true;
                } else if (shdVal == 1.0f && litVal == 0.0f) {
                    mode = TapOutputMode::Invert;
                    oneTok = shdTok;
                    validCmp = true;
                }
            }

            if (!validCmp) {
                static volatile LONG s_constMismatchLogs = 0;
                const LONG ml = InterlockedIncrement(&s_constMismatchLogs);
                if (ml <= 6) {
                    LogDebug("FF13 hw-shadow cmp mismatch[%ld]: refMinusD=%d ok=(%d,%d) v=(%.4f,%.4f) cS1=0x%08lX cS2=0x%08lX one=0x%08lX defs=%u",
                             ml, isRefMinusDepth ? 1 : 0, ok1 ? 1 : 0, ok2 ? 1 : 0,
                             static_cast<double>(v1), static_cast<double>(v2),
                             static_cast<unsigned long>(cS1),
                             static_cast<unsigned long>(cS2),
                             static_cast<unsigned long>(defOneTok), defCount);
                }
                continue;
            }
            taps[tapCount++] = {
                idx, j, j + 1u, dstR, coordR, coordTok,
                RegNum(refTok), SwizzleComp(refTok, 0u), cDst,
                oneTok, scaleTok, mode
            };
            matched = true;
            break;
        }
        if (!matched) return 0u;
    }

    if (totalShadowTex == 0u || tapCount != totalShadowTex) return 0u;

    const UINT projectedExecSlots = execInsnCount + tapCount * 14u + 1u;
    const bool expand4x =
        totalShadowTex <= 8u &&
        freeTempCount >= 3u &&
        cOffReg < kMaxPs30Consts &&
        cParamReg < kMaxPs30Consts &&
        maxPs30Slots >= 1024u &&
        projectedExecSlots + 64u <= maxPs30Slots;

    const DWORD rCoord = freeTemps[0];
    const DWORD rSample = freeTemps[1];
    const DWORD rBaseAcc = freeTemps[2];

    const float subUvScale =
        KernelRadiusTexels(shadowWidth) / static_cast<float>(shadowWidth);
    const float d0x = kUnitD0.x * subUvScale;
    const float d0y = kUnitD0.y * subUvScale;
    const float d1x = kUnitD1.x * subUvScale;
    const float d1y = kUnitD1.y * subUvScale;

    UINT outLen = 0u;
    auto emit = [&](DWORD tok) -> bool {
        if (outLen >= outCap) return false;
        outBuf[outLen++] = tok;
        return true;
    };

    if (!emit(kPs30Version)) return 0u;

    bool emittedDefs = !expand4x;
    bool emittedInitW = !expand4x;

    for (UINT idx = 0u; idx < insnCount; ++idx) {
        const DWORD curOp = insns[idx].op;

        if (!emittedDefs && curOp != kOpComment) {
            const DWORD defOp = kOpDef | (5u << 24);
            if (!emit(defOp) || !emit(MakeConstDst(cOffReg)) ||
                !emit(FloatBits(d0x)) || !emit(FloatBits(d0y)) ||
                !emit(FloatBits(d1x)) || !emit(FloatBits(d1y))) {
                return 0u;
            }
            if (!emit(defOp) || !emit(MakeConstDst(cParamReg)) ||
                !emit(FloatBits(0.25f)) || !emit(FloatBits(1.0f)) ||
                !emit(FloatBits(0.0f)) || !emit(FloatBits(0.0f))) {
                return 0u;
            }
            emittedDefs = true;
        }

        if (!emittedInitW &&
            curOp != kOpComment && curOp != kOpDef && curOp != kOpDefB &&
            curOp != kOpDefI && curOp != kOpDcl && curOp != kOpPhase &&
            curOp != kOpEnd) {
            const DWORD movOp = kOpMov | (2u << 24);
            if (!emit(movOp) || !emit(MakeTempDst(rCoord, 0x8u)) ||
                !emit(MakeConstSrc(cParamReg, 1u, 1u, 1u, 1u, false))) {
                return 0u;
            }
            emittedInitW = true;
        }

        int texTap = -1;
        int addTap = -1;
        int cmpTap = -1;
        for (UINT t = 0u; t < tapCount; ++t) {
            if (taps[t].texInsnIdx == idx) { texTap = static_cast<int>(t); break; }
            if (taps[t].addInsnIdx == idx) { addTap = static_cast<int>(t); break; }
            if (taps[t].cmpInsnIdx == idx) { cmpTap = static_cast<int>(t); break; }
        }

        if (addTap >= 0) continue;

        if (cmpTap >= 0) {
            const TapPatch& tp = taps[cmpTap];
            if (tp.outMode == TapOutputMode::Direct) {
                const DWORD movOp = kOpMov | (2u << 24);
                if (!emit(movOp) || !emit(tp.cmpDstTok) ||
                    !emit(MakeTempSrc(tp.dstReg, 0u, 0u, 0u, 0u))) {
                    return 0u;
                }
            } else if (tp.outMode == TapOutputMode::ScaleConst) {
                const DWORD mulOp = kOpMul | (3u << 24);
                if (!emit(mulOp) || !emit(tp.cmpDstTok) ||
                    !emit(MakeTempSrc(tp.dstReg, 0u, 0u, 0u, 0u)) ||
                    !emit(tp.scaleTok)) {
                    return 0u;
                }
            } else {
                const DWORD addOp = kOpAdd | (3u << 24);
                const DWORD negDst =
                    MakeTempSrc(tp.dstReg, 0u, 0u, 0u, 0u) | (kModNegate << 24);
                if (!emit(addOp) || !emit(tp.cmpDstTok) ||
                    !emit(tp.oneTok) || !emit(negDst)) {
                    return 0u;
                }
            }
            continue;
        }

        if (texTap >= 0) {
            const TapPatch& tp = taps[texTap];
            const DWORD origOp   = src[insns[idx].pos + 0u];
            const DWORD origDst  = src[insns[idx].pos + 1u];
            const DWORD origSamp = src[insns[idx].pos + 3u];
            const DWORD uComp = SwizzleComp(tp.coordTok, 0u);
            const DWORD vComp = SwizzleComp(tp.coordTok, 1u);
            const DWORD movOp = kOpMov | (2u << 24);
            const DWORD addOp = kOpAdd | (3u << 24);
            const DWORD mulOp = kOpMul | (3u << 24);
            const DWORD texldpOp = (origOp & ~0x00030000u) | 0x00010000u;

            if (expand4x) {
                if (!emit(movOp) || !emit(MakeTempDst(rCoord, 0x4u)) ||
                    !emit(MakeTempSrc(tp.refReg, tp.refComp, tp.refComp,
                                      tp.refComp, tp.refComp))) {
                    return 0u;
                }
                if (!emit(movOp) || !emit(MakeTempDst(rBaseAcc, 0x3u)) ||
                    !emit(MakeTempSrc(tp.coordReg, uComp, vComp, 0u, 0u))) {
                    return 0u;
                }

                const DWORD subOffToks[4] = {
                    MakeConstSrc(cOffReg, 0u, 1u, 0u, 0u, false),
                    MakeConstSrc(cOffReg, 0u, 1u, 0u, 0u, true),
                    MakeConstSrc(cOffReg, 2u, 3u, 2u, 3u, false),
                    MakeConstSrc(cOffReg, 2u, 3u, 2u, 3u, true),
                };
                for (UINT s = 0u; s < 4u; ++s) {
                    if (!emit(addOp) || !emit(MakeTempDst(rCoord, 0x3u)) ||
                        !emit(MakeTempSrc(rBaseAcc, 0u, 1u, 0u, 0u)) ||
                        !emit(subOffToks[s])) {
                        return 0u;
                    }
                    if (!emit(texldpOp) || !emit(MakeTempDst(rSample, 0xFu)) ||
                        !emit(MakeTempSrc(rCoord, 0u, 1u, 2u, 3u)) ||
                        !emit(origSamp)) {
                        return 0u;
                    }
                    if (s == 0u) {
                        if (!emit(movOp) || !emit(MakeTempDst(rBaseAcc, 0x4u)) ||
                            !emit(MakeTempSrc(rSample, 0u, 0u, 0u, 0u))) {
                            return 0u;
                        }
                    } else {
                        if (!emit(addOp) || !emit(MakeTempDst(rBaseAcc, 0x4u)) ||
                            !emit(MakeTempSrc(rBaseAcc, 2u, 2u, 2u, 2u)) ||
                            !emit(MakeTempSrc(rSample, 0u, 0u, 0u, 0u))) {
                            return 0u;
                        }
                    }
                }
                if (!emit(mulOp) || !emit(MakeTempDst(tp.dstReg, 0x1u)) ||
                    !emit(MakeTempSrc(rBaseAcc, 2u, 2u, 2u, 2u)) ||
                    !emit(MakeConstSrc(cParamReg, 0u, 0u, 0u, 0u, false))) {
                    return 0u;
                }
            } else {
                if (!emit(movOp) || !emit(MakeTempDst(scratchReg, 0x3u)) ||
                    !emit(MakeTempSrc(tp.coordReg, uComp, vComp, 0u, 0u))) {
                    return 0u;
                }
                if (!emit(movOp) || !emit(MakeTempDst(scratchReg, 0x4u)) ||
                    !emit(MakeTempSrc(tp.refReg, tp.refComp, tp.refComp,
                                      tp.refComp, tp.refComp))) {
                    return 0u;
                }
                if (!emit(movOp) || !emit(MakeTempDst(scratchReg, 0x8u)) ||
                    !emit(tp.oneTok)) {
                    return 0u;
                }
                if (!emit(texldpOp) || !emit(origDst) ||
                    !emit(MakeTempSrc(scratchReg, 0u, 1u, 2u, 3u)) ||
                    !emit(origSamp)) {
                    return 0u;
                }
            }
            continue;
        }

        for (UINT k = 0u; k < insns[idx].len; ++k) {
            if (!emit(src[insns[idx].pos + k])) return 0u;
        }
    }

    stats.expanded16Tap = expand4x;
    return outLen;
}

} // namespace novafix::game::ff13_hw_shadow_pcf
