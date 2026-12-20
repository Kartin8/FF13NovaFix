#include "game/titles/ff13_2/animation/chain_timing.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "settings/performance_settings.h"

#include <windows.h>

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <span>

namespace novafix::game::xiii2_chain_timing {
namespace {

// Step ChainInstance (sub_B8D710) at native 30 Hz (s=1.0) so solvers keep authored physics,
// then interpolate parent-local bone transforms per rendered frame.
constexpr uint32_t kChainUpdateRva = 0x0078D710u;
constexpr uint32_t kChainDtorRva = 0x0078D670u;
constexpr uint32_t kChainVtableRva = 0x01ECCD44u;
constexpr uint32_t kChainAdvanceFadeRva = 0x0078B2D0u;
constexpr uint32_t kBoneSetLocalRawRva = 0x0024DF00u;
constexpr uint32_t kBoneGetLocalQuatRva = 0x007F41C0u;
constexpr uint32_t kSkelMarkDirtyRva = 0x007F4910u;
constexpr uint32_t kSkelVtableBaseRva = 0x01ED6538u;
constexpr uint32_t kSkelVtableDerivedRva = 0x01ED6580u;

constexpr float kFixedStep = 1.0f / 30.0f;
constexpr float kNativePassThreshold = kFixedStep - 0.0005f;
constexpr float kMinPositiveDelta = 1.0e-6f;
constexpr float kMinTimeScale = 1.0e-4f;
constexpr uint32_t kMaxTrackedInstances = 256u;
constexpr uint32_t kMaxBonesPerChain = 512u;

constexpr BYTE kChainUpdatePrefix[12]{
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x51, 0x53, 0x56, 0x57, 0x8B, 0xF1,
};
constexpr BYTE kChainDtorPrefixTemplate[10]{
    0x56, 0x8B, 0xF1, 0x57, 0xC7, 0x06, 0x44, 0xCD, 0x2C, 0x02,
};
constexpr BYTE kChainAdvanceFadePrefix[8]{
    0xF6, 0x41, 0x24, 0x04, 0x75, 0x18, 0x8B, 0x41,
};
constexpr BYTE kBoneSetLocalRawPrefix[8]{
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC,
};
constexpr BYTE kBoneGetLocalQuatPrefix[8]{
    0xB0, 0x01, 0x83, 0xEC, 0x40, 0x38, 0x81, 0xF2,
};
constexpr BYTE kSkelMarkDirtyPrefix[8]{
    0x8B, 0x44, 0x24, 0x04, 0x56, 0x57, 0x8B, 0xF1,
};

struct Vec4 {
    float x;
    float y;
    float z;
    float w;
};
static_assert(sizeof(Vec4) == 16u);

struct BoneNode {
    Vec4 localQuat;           // +0x00
    BYTE pad_10[0x20];
    Vec4 overridePos;         // +0x30 (active when overrideFlag == 1)
    BYTE pad_40[0x40];
    Vec4 defaultPos;          // +0x80
    BYTE pad_90[0x62];
    BYTE overrideFlag;        // +0xF2
};
static_assert(offsetof(BoneNode, localQuat) == 0x00u);
static_assert(offsetof(BoneNode, overridePos) == 0x30u);
static_assert(offsetof(BoneNode, defaultPos) == 0x80u);
static_assert(offsetof(BoneNode, overrideFlag) == 0xF2u);

struct SkeletonBoneEntry {
    BYTE pad_00[0x10];
    BoneNode* node;           // +0x10
    BYTE pad_14[0x0C];
};
static_assert(sizeof(SkeletonBoneEntry) == 32u);
static_assert(offsetof(SkeletonBoneEntry, node) == 0x10u);

struct SkeletonData {
    BYTE pad_00[0x50];
    uint16_t boneCount;       // +0x50
    BYTE pad_52[0x0A];
    SkeletonBoneEntry* entries; // +0x5C
};
static_assert(offsetof(SkeletonData, boneCount) == 0x50u);
static_assert(offsetof(SkeletonData, entries) == 0x5Cu);

struct SkeletonModel {
    BYTE pad_00[0x08];
    SkeletonData* data;       // +0x08
};
static_assert(offsetof(SkeletonModel, data) == 0x08u);

struct SkeletonDirtyEntry {
    BYTE pad_00[4];
    BYTE dirty;               // +0x04
    BYTE pad_05;
};
static_assert(sizeof(SkeletonDirtyEntry) == 6u);
static_assert(offsetof(SkeletonDirtyEntry, dirty) == 4u);

struct Skeleton {
    void** vtable;            // +0x00 (slot 14 = UpdateWorldMatrices)
    SkeletonModel* model;     // +0x04
    SkeletonDirtyEntry* dirtyTable; // +0x08
};
static_assert(offsetof(Skeleton, model) == 0x04u);
static_assert(offsetof(Skeleton, dirtyTable) == 0x08u);

struct ChainManager {
    BYTE pad_00[0xB0];
    BYTE flags;               // +0xB0 (bit 0 = suspended/disabled)
};
static_assert(offsetof(ChainManager, flags) == 0xB0u);

struct ChainOwner {
    BYTE pad_00[0x04];
    ChainManager* manager;    // +0x04
    BYTE pad_08[0x34];
    float timeScale;          // +0x3C
};
static_assert(offsetof(ChainOwner, manager) == 0x04u);
static_assert(offsetof(ChainOwner, timeScale) == 0x3Cu);

struct ChainParticle {
    BYTE pad_00[0x80];
    union {
        uint32_t flags;       // +0x80 (type 0)
        int32_t boneIndex;    // +0x80 (type 4)
    };
    BYTE pad_84[0x06];
    int16_t parentIndex;      // +0x8A (type 0)
    BYTE pad_8C[0x04];
};
static_assert(sizeof(ChainParticle) == 144u);
static_assert(offsetof(ChainParticle, flags) == 0x80u);
static_assert(offsetof(ChainParticle, boneIndex) == 0x80u);
static_assert(offsetof(ChainParticle, parentIndex) == 0x8Au);

struct ChainBoneInfo {
    BYTE pad_00[0x70];
    int32_t boneIndex;        // +0x70 (type 0)
    BYTE skipFlag;            // +0x74 (type 4)
    BYTE pad_75[0x2B];
};
static_assert(sizeof(ChainBoneInfo) == 160u);
static_assert(offsetof(ChainBoneInfo, boneIndex) == 0x70u);
static_assert(offsetof(ChainBoneInfo, skipFlag) == 0x74u);

struct ChainLink {
    uint32_t particleIndex;   // +0x00
    BYTE pad_04[0x1C];
};
static_assert(sizeof(ChainLink) == 32u);
static_assert(offsetof(ChainLink, particleIndex) == 0x00u);

struct ChainType0Writer {
    BYTE pad_00[0x08];
    BYTE fixedLength;         // +0x08
    BYTE pad_09[0x07];
    BYTE enabled;             // +0x10
};
static_assert(offsetof(ChainType0Writer, fixedLength) == 0x08u);
static_assert(offsetof(ChainType0Writer, enabled) == 0x10u);

struct ChainType0Header {
    uint32_t particlesOffset; // +0x00
    BYTE pad_04[0x04];
    uint32_t boneInfosOffset; // +0x08
    int16_t particleCount;    // +0x0C
};
static_assert(offsetof(ChainType0Header, particlesOffset) == 0x00u);
static_assert(offsetof(ChainType0Header, boneInfosOffset) == 0x08u);
static_assert(offsetof(ChainType0Header, particleCount) == 0x0Cu);

struct ChainType4Writer {
    BYTE pad_00[0x04];
    int32_t linkCount;        // +0x04
    BYTE pad_08[0x0C];
    BYTE enabled;             // +0x14
};
static_assert(offsetof(ChainType4Writer, linkCount) == 0x04u);
static_assert(offsetof(ChainType4Writer, enabled) == 0x14u);

struct ChainType4Header {
    BYTE pad_00[0x04];
    uint16_t particleCount;   // +0x04
    BYTE pad_06[0x2A];
    uint32_t particlesOffset; // +0x30
    uint32_t linksOffset;     // +0x34
    uint32_t boneInfosOffset; // +0x38
};
static_assert(offsetof(ChainType4Header, particleCount) == 0x04u);
static_assert(offsetof(ChainType4Header, particlesOffset) == 0x30u);
static_assert(offsetof(ChainType4Header, linksOffset) == 0x34u);
static_assert(offsetof(ChainType4Header, boneInfosOffset) == 0x38u);

struct ChainSolver {
    void* vtable;                  // +0x00
    uint32_t type;                 // +0x04 (0 = chain, 4 = cloth/mesh)
    ChainType4Header* type4Header; // +0x08
    BYTE pad_0C[0x08];
    ChainType0Writer* type0Writer; // +0x14
    BYTE pad_18[0x04];
    ChainType4Writer* type4Writer; // +0x1C
    BYTE pad_20[0x04];
    ChainType0Header* type0Header; // +0x24
};
static_assert(offsetof(ChainSolver, type) == 0x04u);
static_assert(offsetof(ChainSolver, type4Header) == 0x08u);
static_assert(offsetof(ChainSolver, type0Writer) == 0x14u);
static_assert(offsetof(ChainSolver, type4Writer) == 0x1Cu);
static_assert(offsetof(ChainSolver, type0Header) == 0x24u);

struct ChainInstance {
    void* vtable;                  // +0x00
    BYTE pad_04[0x04];
    ChainOwner* owner;             // +0x08
    BYTE pad_0C[0x04];
    uint32_t fadeMode;             // +0x10
    float fadeWeight;              // +0x14
    BYTE pad_18[0x04];
    float fadeTimer;               // +0x1C
    BYTE pad_20[0x04];
    BYTE stateFlags;               // +0x24
    BYTE pad_25[0x0B];
    Skeleton* skeleton;            // +0x30
    BYTE pad_34[0x0C];
    ChainSolver** solversBegin;    // +0x40
    ChainSolver** solversEnd;      // +0x44
    BYTE pad_48[0x5A];
    BYTE resetFlags;               // +0xA2 (low nibble != 0 requests reset)
    BYTE paused;                   // +0xA3
    BYTE writeFlag;                // +0xA4
    BYTE simFlag;                  // +0xA5
};
static_assert(offsetof(ChainInstance, owner) == 0x08u);
static_assert(offsetof(ChainInstance, fadeMode) == 0x10u);
static_assert(offsetof(ChainInstance, fadeWeight) == 0x14u);
static_assert(offsetof(ChainInstance, fadeTimer) == 0x1Cu);
static_assert(offsetof(ChainInstance, stateFlags) == 0x24u);
static_assert(offsetof(ChainInstance, skeleton) == 0x30u);
static_assert(offsetof(ChainInstance, solversBegin) == 0x40u);
static_assert(offsetof(ChainInstance, solversEnd) == 0x44u);
static_assert(offsetof(ChainInstance, resetFlags) == 0xA2u);
static_assert(offsetof(ChainInstance, paused) == 0xA3u);
static_assert(offsetof(ChainInstance, writeFlag) == 0xA4u);
static_assert(offsetof(ChainInstance, simFlag) == 0xA5u);

template <typename T>
__forceinline const T* AtRelativeOffset(const void* base, uint32_t offset) noexcept {
    return reinterpret_cast<const T*>(static_cast<const BYTE*>(base) + offset);
}

using ChainUpdateFn = unsigned char (__thiscall*)(void* chain, float dt);
using ChainDtorFn = void (__thiscall*)(void* chain);
using ChainAdvanceFadeFn = void (__thiscall*)(void* chain, float dt);
using BoneSetLocalRawFn = void (__thiscall*)(void* bone, const Vec4* quat,
                                             const Vec4* pos);
using BoneGetLocalQuatFn = Vec4* (__thiscall*)(void* bone, Vec4* outQuat);
using SkelMarkDirtyFn = void (__thiscall*)(void* skel, int boneIdx);
using SkelUpdateWorldFn = void (__thiscall*)(void* skel);

struct BoneTrack {
    int32_t boneIndex;
    Vec4 prevQuat;
    Vec4 prevPos;
    Vec4 currQuat;
    Vec4 currPos;
    Vec4 lastWrittenQuat;
    Vec4 lastWrittenPos;
    BYTE hasLastWritten;
};

struct ChainState {
    void* chain;
    float accum;
    BoneTrack* bones;
    uint32_t boneCount;
    uint32_t capacity;
    BYTE hasCurr;
};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_updateDetour;
patch::Detour32 g_dtorDetour;
ChainUpdateFn g_originalUpdate{};
ChainDtorFn g_originalDtor{};
ChainAdvanceFadeFn g_advanceFade{};
BoneSetLocalRawFn g_boneSetLocalRaw{};
BoneGetLocalQuatFn g_boneGetLocalQuat{};
SkelMarkDirtyFn g_skelMarkDirty{};
void* g_skelVtableBase{};
void* g_skelVtableDerived{};

volatile LONG g_installed = 0;
volatile LONG g_enabled = 0;

SRWLOCK g_stateLock = SRWLOCK_INIT;
ChainState g_states[kMaxTrackedInstances]{};
uint32_t g_stateCount = 0u;

__forceinline bool IsSupportedSkeleton(const Skeleton* skel) noexcept {
    if (!skel) return false;
    void* const vt = skel->vtable;
    return vt == g_skelVtableDerived || vt == g_skelVtableBase;
}

__forceinline BoneNode* GetSkeletonBoneNode(Skeleton* skel, int32_t boneIdx) noexcept {
    if (boneIdx < 0 || !skel->model || !skel->model->data) return nullptr;
    SkeletonData* const skelData = skel->model->data;
    if (static_cast<uint32_t>(boneIdx) >= static_cast<uint32_t>(skelData->boneCount) ||
        !skelData->entries) {
        return nullptr;
    }
    return skelData->entries[boneIdx].node;
}

__forceinline void ReadBoneLocalPose(BoneNode* bone, Vec4& outQuat,
                                     Vec4& outPos) noexcept {
    g_boneGetLocalQuat(bone, &outQuat);
    const Vec4& posSrc = bone->overrideFlag == 1u ? bone->overridePos : bone->defaultPos;
    outPos.x = posSrc.x;
    outPos.y = posSrc.y;
    outPos.z = posSrc.z;
    outPos.w = 1.0f;
}

__forceinline void WriteBoneLocalPose(Skeleton* skel, BoneNode* bone, int32_t boneIdx,
                                      const Vec4& quat,
                                      const Vec4& pos) noexcept {
    g_boneSetLocalRaw(bone, &quat, &pos);
    if (skel->dirtyTable && skel->dirtyTable[boneIdx].dirty == 0u) {
        g_skelMarkDirty(skel, boneIdx);
    }
}

__forceinline void UpdateSkeletonWorldMatrices(Skeleton* skel) noexcept {
    if (skel->vtable && skel->vtable[14]) {
        reinterpret_cast<SkelUpdateWorldFn>(skel->vtable[14])(skel);
    }
}

__forceinline Vec4 SlerpQuat(const Vec4& a, const Vec4& b, float t) noexcept {
    float bx = b.x;
    float by = b.y;
    float bz = b.z;
    float bw = b.w;

    float dot = a.x * bx + a.y * by + a.z * bz + a.w * bw;
    if (dot < 0.0f) {
        dot = -dot;
        bx = -bx;
        by = -by;
        bz = -bz;
        bw = -bw;
    }

    float rx, ry, rz, rw;
    if (dot > 0.9995f) {
        const float s0 = 1.0f - t;
        rx = a.x * s0 + bx * t;
        ry = a.y * s0 + by * t;
        rz = a.z * s0 + bz * t;
        rw = a.w * s0 + bw * t;
    } else {
        if (dot > 1.0f) dot = 1.0f;
        const float theta = acosf(dot);
        const float sinTheta = sinf(theta);
        const float invSin = 1.0f / sinTheta;
        const float s0 = sinf((1.0f - t) * theta) * invSin;
        const float s1 = sinf(t * theta) * invSin;
        rx = a.x * s0 + bx * s1;
        ry = a.y * s0 + by * s1;
        rz = a.z * s0 + bz * s1;
        rw = a.w * s0 + bw * s1;
    }

    const float lenSq = rx * rx + ry * ry + rz * rz + rw * rw;
    if (lenSq > 1.0e-12f) {
        const float invLen = 1.0f / sqrtf(lenSq);
        return Vec4{rx * invLen, ry * invLen, rz * invLen, rw * invLen};
    }
    return b;
}

__forceinline Vec4 LerpPos(const Vec4& a, const Vec4& b, float t) noexcept {
    const float s0 = 1.0f - t;
    return Vec4{
        a.x * s0 + b.x * t,
        a.y * s0 + b.y * t,
        a.z * s0 + b.z * t,
        1.0f,
    };
}

__forceinline void AppendUniqueBone(int32_t boneIdx, int32_t* outBones,
                                    uint32_t& count) noexcept {
    if (boneIdx < 0 || count >= kMaxBonesPerChain) return;
    for (uint32_t i = 0u; i < count; ++i) {
        if (outBones[i] == boneIdx) return;
    }
    outBones[count++] = boneIdx;
}

uint32_t CollectChainBones(const ChainInstance* chain, int32_t* outBones) noexcept {
    if (!chain->solversBegin || chain->solversEnd <= chain->solversBegin) return 0u;

    uint32_t outCount = 0u;
    for (ChainSolver** it = chain->solversBegin; it < chain->solversEnd; ++it) {
        const ChainSolver* const solver = *it;
        if (!solver) continue;

        if (solver->type == 0u) {
            // sub_BA3D70 -> sub_BA68B0
            const ChainType0Writer* const writer = solver->type0Writer;
            const ChainType0Header* const hdr = solver->type0Header;
            if (!writer || writer->enabled == 0u || !hdr || hdr->particleCount <= 0) {
                continue;
            }
            const uint32_t count = static_cast<uint32_t>(hdr->particleCount);
            const ChainParticle* const particles =
                AtRelativeOffset<ChainParticle>(hdr, hdr->particlesOffset);
            const ChainBoneInfo* const boneInfos =
                AtRelativeOffset<ChainBoneInfo>(hdr, hdr->boneInfosOffset);

            for (uint32_t i = 0u; i < count; ++i) {
                if (writer->fixedLength != 0u && i == count - 1u) {
                    if (count > 1u || (particles[0].flags & 0x10u) != 0u) {
                        break;
                    }
                }
                const uint32_t nextIdx = (i + 1u < count) ? (i + 1u) : (count - 1u);
                const ChainParticle& pNext = particles[nextIdx];
                int32_t parentIdx = pNext.parentIndex;
                if (parentIdx < 0) parentIdx = static_cast<int32_t>(i);
                if (static_cast<uint32_t>(parentIdx) >= count) continue;
                if ((pNext.flags & 4u) != 0u) continue;

                AppendUniqueBone(boneInfos[parentIdx].boneIndex, outBones, outCount);
            }
        } else if (solver->type == 4u) {
            // sub_BA7B60 -> sub_BAA610
            const ChainType4Writer* const writer = solver->type4Writer;
            const ChainType4Header* const hdr = solver->type4Header;
            if (!writer || writer->enabled == 0u || writer->linkCount <= 0 ||
                !hdr || hdr->particleCount == 0u) {
                continue;
            }
            const uint32_t particleCount = hdr->particleCount;
            const ChainParticle* const particles =
                AtRelativeOffset<ChainParticle>(hdr, hdr->particlesOffset);
            const ChainLink* const links =
                AtRelativeOffset<ChainLink>(hdr, hdr->linksOffset);
            const ChainBoneInfo* const boneInfos =
                AtRelativeOffset<ChainBoneInfo>(hdr, hdr->boneInfosOffset);

            for (int32_t k = 0; k < writer->linkCount; ++k) {
                const uint32_t uk = static_cast<uint32_t>(k);
                if (boneInfos[uk].skipFlag != 0u) continue;
                const uint32_t pIdx = links[uk].particleIndex;
                if (pIdx >= particleCount) continue;
                AppendUniqueBone(particles[pIdx].boneIndex, outBones, outCount);
            }
        }
    }
    return outCount;
}

bool SyncBoneList(ChainState& state, const int32_t* bones,
                  uint32_t count) noexcept {
    if (count == 0u) return false;
    bool unchanged = (state.boneCount == count && state.bones != nullptr);
    if (unchanged) {
        for (uint32_t i = 0u; i < count; ++i) {
            if (state.bones[i].boneIndex != bones[i]) {
                unchanged = false;
                break;
            }
        }
        if (unchanged) return true;
    }

    if (state.capacity < count || !state.bones) {
        const uint32_t newCap = count < 32u ? 32u : count;
        HANDLE const heap = GetProcessHeap();
        BoneTrack* const mem = state.bones
            ? static_cast<BoneTrack*>(
                  HeapReAlloc(heap, 0u, state.bones, newCap * sizeof(BoneTrack)))
            : static_cast<BoneTrack*>(
                  HeapAlloc(heap, 0u, newCap * sizeof(BoneTrack)));
        if (!mem) return false;
        state.bones = mem;
        state.capacity = newCap;
    }

    memset(state.bones, 0, count * sizeof(BoneTrack));
    for (uint32_t i = 0u; i < count; ++i) {
        state.bones[i].boneIndex = bones[i];
    }
    state.boneCount = count;
    state.hasCurr = 0u;
    state.accum = 0.0f;
    return true;
}

struct BoneRestoreEntry {
    int32_t boneIndex;
    Vec4 lastWrittenQuat;
    Vec4 lastWrittenPos;
    Vec4 currQuat;
    Vec4 currPos;
};

struct BonePoseEntry {
    int32_t boneIndex;
    Vec4 quat;
    Vec4 pos;
};

template <typename T, uint32_t StackCount>
struct LocalScratchBuffer {
    T stack[StackCount];
    T* data{stack};
    bool heapAllocated{false};

    bool Reserve(uint32_t count) noexcept {
        if (count <= StackCount) {
            data = stack;
            heapAllocated = false;
            return true;
        }
        T* const mem = static_cast<T*>(
            HeapAlloc(GetProcessHeap(), 0u, count * sizeof(T)));
        if (!mem) return false;
        data = mem;
        heapAllocated = true;
        return true;
    }

    ~LocalScratchBuffer() {
        if (heapAllocated && data) {
            HeapFree(GetProcessHeap(), 0u, data);
        }
    }

    LocalScratchBuffer() = default;
    LocalScratchBuffer(const LocalScratchBuffer&) = delete;
    LocalScratchBuffer& operator=(const LocalScratchBuffer&) = delete;
};

// Pure-memory helpers called under g_stateLock (never call engine code under lock).
uint32_t CopyPendingRestoresLocked(const ChainState& state,
                                   BoneRestoreEntry* out) noexcept {
    if (state.hasCurr == 0u) return 0u;
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < state.boneCount; ++i) {
        const BoneTrack& b = state.bones[i];
        if (b.hasLastWritten == 0u) continue;
        out[count++] = {
            b.boneIndex, b.lastWrittenQuat, b.lastWrittenPos,
            b.currQuat, b.currPos,
        };
    }
    return count;
}

void ApplyRestoredBonesUnlocked(Skeleton* skel,
                                const BoneRestoreEntry* entries,
                                uint32_t count) noexcept {
    bool restoredAny = false;
    for (uint32_t i = 0u; i < count; ++i) {
        const BoneRestoreEntry& e = entries[i];
        BoneNode* const bone = GetSkeletonBoneNode(skel, e.boneIndex);
        if (!bone || bone->overrideFlag != 1u) continue;
        if (memcmp(&bone->localQuat, &e.lastWrittenQuat, sizeof(Vec4)) == 0 &&
            memcmp(&bone->overridePos, &e.lastWrittenPos, sizeof(Vec4)) == 0) {
            WriteBoneLocalPose(skel, bone, e.boneIndex, e.currQuat, e.currPos);
            restoredAny = true;
        }
    }
    if (restoredAny) {
        UpdateSkeletonWorldMatrices(skel);
    }
}

void ReadSkeletonPosesUnlocked(Skeleton* skel, const int32_t* bones,
                               uint32_t count, BonePoseEntry* out) noexcept {
    for (uint32_t i = 0u; i < count; ++i) {
        out[i].boneIndex = bones[i];
        BoneNode* const bone = GetSkeletonBoneNode(skel, bones[i]);
        if (bone) {
            ReadBoneLocalPose(bone, out[i].quat, out[i].pos);
        } else {
            memset(&out[i].quat, 0, sizeof(Vec4));
            memset(&out[i].pos, 0, sizeof(Vec4));
        }
    }
}

void CommitSnapshotLocked(ChainState& state, const BonePoseEntry* poses,
                          uint32_t poseCount) noexcept {
    const bool hadCurr = state.hasCurr != 0u;
    const uint32_t limit =
        state.boneCount < poseCount ? state.boneCount : poseCount;
    for (uint32_t i = 0u; i < limit; ++i) {
        BoneTrack& b = state.bones[i];
        if (hadCurr) {
            b.prevQuat = b.currQuat;
            b.prevPos = b.currPos;
        }
        if (poses[i].boneIndex == b.boneIndex) {
            b.currQuat = poses[i].quat;
            b.currPos = poses[i].pos;
        }
        if (!hadCurr) {
            b.prevQuat = b.currQuat;
            b.prevPos = b.currPos;
            b.lastWrittenQuat = b.currQuat;
            b.lastWrittenPos = b.currPos;
            b.hasLastWritten = 1u;
        }
    }
    state.hasCurr = 1u;
}

uint32_t BuildInterpolatedPosesLocked(ChainState& state, float alpha,
                                      BonePoseEntry* out) noexcept {
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < state.boneCount; ++i) {
        BoneTrack& b = state.bones[i];
        const Vec4 q = SlerpQuat(b.prevQuat, b.currQuat, alpha);
        const Vec4 p = LerpPos(b.prevPos, b.currPos, alpha);
        b.lastWrittenQuat = q;
        b.lastWrittenPos = p;
        b.hasLastWritten = 1u;
        out[count++] = {b.boneIndex, q, p};
    }
    return count;
}

void WriteInterpolatedPosesUnlocked(Skeleton* skel,
                                    const BonePoseEntry* poses,
                                    uint32_t count) noexcept {
    bool wroteAny = false;
    for (uint32_t i = 0u; i < count; ++i) {
        BoneNode* const bone = GetSkeletonBoneNode(skel, poses[i].boneIndex);
        if (!bone) continue;
        WriteBoneLocalPose(
            skel, bone, poses[i].boneIndex, poses[i].quat, poses[i].pos);
        wroteAny = true;
    }
    if (wroteAny) {
        UpdateSkeletonWorldMatrices(skel);
    }
}

ChainState* FindState(void* chain) noexcept {
    for (uint32_t i = 0u; i < g_stateCount; ++i) {
        if (g_states[i].chain == chain) return &g_states[i];
    }
    return nullptr;
}

ChainState* FindOrCreateState(void* chain) noexcept {
    for (uint32_t i = 0u; i < g_stateCount; ++i) {
        if (g_states[i].chain == chain) return &g_states[i];
    }
    if (g_stateCount >= kMaxTrackedInstances) return nullptr;
    ChainState& s = g_states[g_stateCount++];
    memset(&s, 0, sizeof(s));
    s.chain = chain;
    return &s;
}

void RemoveState(void* chain) noexcept {
    AcquireSRWLockExclusive(&g_stateLock);
    for (uint32_t i = 0u; i < g_stateCount; ++i) {
        if (g_states[i].chain != chain) continue;
        if (g_states[i].bones) {
            HeapFree(GetProcessHeap(), 0u, g_states[i].bones);
        }
        --g_stateCount;
        if (i != g_stateCount) g_states[i] = g_states[g_stateCount];
        memset(&g_states[g_stateCount], 0, sizeof(ChainState));
        break;
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

void ResetStateIfTracked(void* chain) noexcept {
    AcquireSRWLockExclusive(&g_stateLock);
    for (uint32_t i = 0u; i < g_stateCount; ++i) {
        if (g_states[i].chain == chain) {
            g_states[i].accum = 0.0f;
            g_states[i].hasCurr = 0u;
            for (uint32_t k = 0u; k < g_states[i].boneCount; ++k) {
                g_states[i].bones[k].hasLastWritten = 0u;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

struct FadeState {
    uint32_t mode;
    float weight;
    float timer;
    BYTE writeFlag;
    BYTE simFlag;
};

__forceinline FadeState SaveFadeState(const ChainInstance* c) noexcept {
    return FadeState{
        c->fadeMode,
        c->fadeWeight,
        c->fadeTimer,
        c->writeFlag,
        c->simFlag,
    };
}

__forceinline void RestoreFadeState(ChainInstance* c, const FadeState& s) noexcept {
    c->fadeMode = s.mode;
    c->fadeWeight = s.weight;
    c->fadeTimer = s.timer;
    c->writeFlag = s.writeFlag;
    c->simFlag = s.simFlag;
}

void __fastcall ChainDtorHook(void* chain, void*) {
    if (chain) RemoveState(chain);
    if (g_originalDtor) g_originalDtor(chain);
}

unsigned char __fastcall ChainUpdateHook(void* chainPtr, void*, float dt) {
    const ChainUpdateFn original = g_originalUpdate;
    if (!original) return 0u;

    if (g_enabled == 0 || !chainPtr || !isfinite(dt)) {
        if (chainPtr) ResetStateIfTracked(chainPtr);
        return original(chainPtr, dt);
    }

    auto* const chain = static_cast<ChainInstance*>(chainPtr);
    const ChainOwner* const owner = chain->owner;
    if (!owner) return original(chainPtr, dt);
    const ChainManager* const mgr = owner->manager;
    if (!mgr || (mgr->flags & 1u) != 0u || chain->paused != 0u) {
        if (chain->paused != 0u) ResetStateIfTracked(chainPtr);
        return original(chainPtr, dt);
    }

    const BYTE resetNibble = chain->resetFlags & 0x0Fu;
    if (resetNibble != 0u || (chain->stateFlags & 4u) != 0u || dt <= kMinPositiveDelta) {
        ResetStateIfTracked(chainPtr);
        return original(chainPtr, dt);
    }

    const float timeScale = owner->timeScale;
    const float effectiveDt = timeScale * dt;

    if (timeScale <= kMinTimeScale || effectiveDt >= kNativePassThreshold) {
        ResetStateIfTracked(chainPtr);
        return original(chainPtr, dt);
    }

    const FadeState preFade = SaveFadeState(chain);

    g_advanceFade(chainPtr, dt);
    if (chain->fadeMode == 0u) {
        if ((chain->stateFlags & 1u) == 0u) chain->simFlag = 0u;
        if ((chain->stateFlags & 2u) == 0u && chain->writeFlag != 0u) {
            chain->writeFlag = 0u;
        }
    }
    if (chain->simFlag == 0u) {
        ResetStateIfTracked(chainPtr);
        return 0u;
    }

    Skeleton* const skeleton = chain->skeleton;
    if (!IsSupportedSkeleton(skeleton)) {
        RestoreFadeState(chain, preFade);
        return original(chainPtr, dt);
    }

    int32_t collectedBones[kMaxBonesPerChain];
    const uint32_t boneCount = CollectChainBones(chain, collectedBones);
    if (boneCount == 0u) {
        RestoreFadeState(chain, preFade);
        return original(chainPtr, dt);
    }

    const bool writingBones = (chain->writeFlag != 0u) && (chain->fadeWeight > 0.0f);

    AcquireSRWLockExclusive(&g_stateLock);
    ChainState* const state = FindOrCreateState(chainPtr);
    if (!state || !SyncBoneList(*state, collectedBones, boneCount)) {
        ReleaseSRWLockExclusive(&g_stateLock);
        RestoreFadeState(chain, preFade);
        return original(chainPtr, dt);
    }

    if (!writingBones) {
        state->hasCurr = 0u;
        state->accum += effectiveDt;
        bool shouldStep = false;
        if (state->accum >= kFixedStep) {
            state->accum -= kFixedStep;
            if (state->accum >= kFixedStep) state->accum = 0.0f;
            shouldStep = true;
        }
        ReleaseSRWLockExclusive(&g_stateLock);

        unsigned char result = 0u;
        if (shouldStep) {
            const FadeState saved = SaveFadeState(chain);
            result = original(chainPtr, kFixedStep / timeScale);
            RestoreFadeState(chain, saved);
        }
        return result;
    }

    const bool hadCurrBefore = state->hasCurr != 0u;
    bool needStep = false;
    if (!hadCurrBefore) {
        state->accum = 0.0f;
        needStep = true;
    } else {
        state->accum += effectiveDt;
        if (state->accum >= kFixedStep) {
            state->accum -= kFixedStep;
            if (state->accum >= kFixedStep) state->accum = 0.0f;
            needStep = true;
        }
    }

    unsigned char result = 0u;
    if (needStep) {
        LocalScratchBuffer<BoneRestoreEntry, 32u> restores;
        uint32_t restoreCount = 0u;
        if (hadCurrBefore && restores.Reserve(state->boneCount)) {
            restoreCount = CopyPendingRestoresLocked(*state, restores.data);
        }
        ReleaseSRWLockExclusive(&g_stateLock);

        if (restoreCount != 0u) {
            ApplyRestoredBonesUnlocked(skeleton, restores.data, restoreCount);
        }

        const FadeState saved = SaveFadeState(chain);
        result = original(chainPtr, kFixedStep / timeScale);
        RestoreFadeState(chain, saved);

        LocalScratchBuffer<BonePoseEntry, 64u> sampledPoses;
        LocalScratchBuffer<BonePoseEntry, 64u> interpPoses;
        if (!sampledPoses.Reserve(boneCount)) {
            return result;
        }
        ReadSkeletonPosesUnlocked(
            skeleton, collectedBones, boneCount, sampledPoses.data);

        uint32_t writeCount = 0u;
        AcquireSRWLockExclusive(&g_stateLock);
        ChainState* const refreshed = FindState(chainPtr);
        if (!refreshed) {
            ReleaseSRWLockExclusive(&g_stateLock);
            return result;
        }
        CommitSnapshotLocked(*refreshed, sampledPoses.data, boneCount);
        if (hadCurrBefore && refreshed->hasCurr != 0u &&
            interpPoses.Reserve(refreshed->boneCount)) {
            float alpha = refreshed->accum / kFixedStep;
            if (alpha < 0.0f) alpha = 0.0f;
            if (alpha > 1.0f) alpha = 1.0f;
            writeCount = BuildInterpolatedPosesLocked(
                *refreshed, alpha, interpPoses.data);
        }
        ReleaseSRWLockExclusive(&g_stateLock);
        if (writeCount != 0u) {
            WriteInterpolatedPosesUnlocked(
                skeleton, interpPoses.data, writeCount);
        }
        return result;
    }

    LocalScratchBuffer<BonePoseEntry, 64u> interpPoses;
    uint32_t writeCount = 0u;
    if (hadCurrBefore && state->hasCurr != 0u &&
        interpPoses.Reserve(state->boneCount)) {
        float alpha = state->accum / kFixedStep;
        if (alpha < 0.0f) alpha = 0.0f;
        if (alpha > 1.0f) alpha = 1.0f;
        writeCount = BuildInterpolatedPosesLocked(
            *state, alpha, interpPoses.data);
    }

    ReleaseSRWLockExclusive(&g_stateLock);
    if (writeCount != 0u) {
        WriteInterpolatedPosesUnlocked(skeleton, interpPoses.data, writeCount);
    }
    return result;
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::FramePacing)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) {
        LogWarning("XIII-2 chain physics fix disabled: main image unavailable");
        return TRUE;
    }

    const auto updateRange = image->At(kChainUpdateRva, sizeof(kChainUpdatePrefix));
    const auto dtorRange = image->At(kChainDtorRva, sizeof(kChainDtorPrefixTemplate));
    const auto vtableAddr = image->Address32(kChainVtableRva, sizeof(void*));
    const auto fadeRange = image->At(kChainAdvanceFadeRva, sizeof(kChainAdvanceFadePrefix));
    const auto setBoneRange = image->At(kBoneSetLocalRawRva, sizeof(kBoneSetLocalRawPrefix));
    const auto getQuatRange = image->At(kBoneGetLocalQuatRva, sizeof(kBoneGetLocalQuatPrefix));
    const auto markDirtyRange = image->At(kSkelMarkDirtyRva, sizeof(kSkelMarkDirtyPrefix));
    const auto skelVtBase = image->Address32(kSkelVtableBaseRva, sizeof(void*));
    const auto skelVtDerived = image->Address32(kSkelVtableDerivedRva, sizeof(void*));

    if (!updateRange || !dtorRange || !vtableAddr || !fadeRange ||
        !setBoneRange || !getQuatRange || !markDirtyRange ||
        !skelVtBase || !skelVtDerived) {
        LogWarning("XIII-2 chain physics fix disabled: RVA contract out of image bounds");
        return TRUE;
    }

    BYTE expectedDtor[sizeof(kChainDtorPrefixTemplate)]{};
    memcpy(expectedDtor, kChainDtorPrefixTemplate, sizeof(expectedDtor));
    const uint32_t relocatedVtable = *vtableAddr;
    memcpy(expectedDtor + 6u, &relocatedVtable, sizeof(relocatedVtable));

    if (memcmp(updateRange->data(), kChainUpdatePrefix, sizeof(kChainUpdatePrefix)) != 0 ||
        memcmp(dtorRange->data(), expectedDtor, sizeof(expectedDtor)) != 0 ||
        memcmp(fadeRange->data(), kChainAdvanceFadePrefix, sizeof(kChainAdvanceFadePrefix)) != 0 ||
        memcmp(setBoneRange->data(), kBoneSetLocalRawPrefix, sizeof(kBoneSetLocalRawPrefix)) != 0 ||
        memcmp(getQuatRange->data(), kBoneGetLocalQuatPrefix, sizeof(kBoneGetLocalQuatPrefix)) != 0 ||
        memcmp(markDirtyRange->data(), kSkelMarkDirtyPrefix, sizeof(kSkelMarkDirtyPrefix)) != 0) {
        LogWarning("XIII-2 chain physics fix disabled: executable contract mismatch");
        return TRUE;
    }

    g_advanceFade = reinterpret_cast<ChainAdvanceFadeFn>(
        const_cast<std::byte*>(fadeRange->data()));
    g_boneSetLocalRaw = reinterpret_cast<BoneSetLocalRawFn>(
        const_cast<std::byte*>(setBoneRange->data()));
    g_boneGetLocalQuat = reinterpret_cast<BoneGetLocalQuatFn>(
        const_cast<std::byte*>(getQuatRange->data()));
    g_skelMarkDirty = reinterpret_cast<SkelMarkDirtyFn>(
        const_cast<std::byte*>(markDirtyRange->data()));
    g_skelVtableBase = reinterpret_cast<void*>(static_cast<uintptr_t>(*skelVtBase));
    g_skelVtableDerived = reinterpret_cast<void*>(static_cast<uintptr_t>(*skelVtDerived));

    if (!g_dtorDetour.Install(
            "ff13-2-chain-instance-dtor",
            const_cast<std::byte*>(dtorRange->data()),
            reinterpret_cast<void*>(&ChainDtorHook),
            std::as_bytes(std::span{expectedDtor}),
            reinterpret_cast<void**>(&g_originalDtor))) {
        LogWarning("XIII-2 chain physics fix disabled: dtor detour failed");
        return TRUE;
    }

    if (!g_updateDetour.Install(
            "ff13-2-chain-instance-fixed30",
            const_cast<std::byte*>(updateRange->data()),
            reinterpret_cast<void*>(&ChainUpdateHook),
            std::as_bytes(std::span{kChainUpdatePrefix}),
            reinterpret_cast<void**>(&g_originalUpdate))) {
        g_dtorDetour.RevertAndClear(g_originalDtor);
        LogWarning("XIII-2 chain physics fix disabled: update detour failed");
        return TRUE;
    }

    InterlockedExchange(&g_installed, 1);
    LogDebug("XIII-2 ChainInstance fixed-30Hz + local bone SLERP installed (update=0x%X dtor=0x%X)",
             kChainUpdateRva, kChainDtorRva);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &InitializeOnce, nullptr, nullptr);
    return g_installed != 0;
}

void Pump() {
    if (g_installed == 0) return;
    const settings::PerformanceSettings profile = settings::ActivePerformance();
    const LONG desired = (profile.highFpsCorrectness &&
                          (profile.frameRateLimit == 0u ||
                           profile.frameRateLimit > 30u))
        ? 1L : 0L;
    if (g_enabled != desired) {
        InterlockedExchange(&g_enabled, desired);
        LogDebug("XIII-2 ChainInstance fixed-30Hz physics %s",
                 desired != 0L ? "active" : "inactive");
    }
}

} // namespace novafix::game::xiii2_chain_timing
