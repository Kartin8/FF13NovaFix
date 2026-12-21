#include "d3d9/device/redundant_state_filter.h"

#include <windows.h>
#include <emmintrin.h>
#include <intrin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace novafix::d3d9::redundant_state_filter {

volatile LONG g_enabledFast = 0;

namespace {

#if !defined(_MSC_VER)
__forceinline LONG ReadAcquire(const volatile LONG* src) noexcept {
    return __atomic_load_n(src, __ATOMIC_ACQUIRE);
}
__forceinline void WriteRelease(volatile LONG* dst, LONG value) noexcept {
    __atomic_store_n(dst, value, __ATOMIC_RELEASE);
}
__forceinline void* ReadPointerAcquire(void* const volatile* src) noexcept {
    return __atomic_load_n(src, __ATOMIC_ACQUIRE);
}
__forceinline void WritePointerRelease(void* volatile* dst, void* value) noexcept {
    __atomic_store_n(dst, value, __ATOMIC_RELEASE);
}
#endif

constexpr uint32_t kSamplerCount = 16u;
constexpr uint32_t kSamplerStateCount = 14u;
constexpr uint32_t kRenderStateCount = 256u;
constexpr uint32_t kTextureStageCount = 16u;
constexpr uint32_t kVertexTextureSlotCount = 4u;
constexpr uint32_t kTextureSlotCount = kTextureStageCount + kVertexTextureSlotCount;
constexpr uint32_t kVertexBoolRegisterCount = 16u;
constexpr uint32_t kVertexFloatRegisterCount = 256u;
constexpr uint32_t kPixelFloatRegisterCount = 224u;
constexpr uint32_t kStreamCount = 16u;
constexpr uint32_t kRenderStateWords = kRenderStateCount / 32u;
constexpr uint32_t kVertexFloatWords = kVertexFloatRegisterCount / 32u;
constexpr uint32_t kPixelFloatWords = kPixelFloatRegisterCount / 32u;

static_assert(kSamplerStateCount <= 16u);
static_assert(kTextureStageCount <= 16u);
static_assert(kTextureSlotCount <= 32u);
static_assert(kStreamCount <= 16u);
static_assert((kRenderStateCount % 32u) == 0u);
static_assert((kVertexFloatRegisterCount % 32u) == 0u);
static_assert((kPixelFloatRegisterCount % 32u) == 0u);

__forceinline uint32_t MapTextureSlot(DWORD stage) noexcept {
    if (stage < kTextureStageCount) return stage;
    if (stage >= D3DVERTEXTEXTURESAMPLER0 &&
        stage < D3DVERTEXTEXTURESAMPLER0 + kVertexTextureSlotCount) {
        return kTextureStageCount + (stage - D3DVERTEXTEXTURESAMPLER0);
    }
    return kTextureSlotCount;
}

struct StreamState {
    IDirect3DVertexBuffer9* buffer;
    UINT offset;
    UINT stride;
};

struct ValidBits {
    uint16_t sampler[kSamplerCount];
    uint16_t rawSampler[kSamplerCount];
    uint32_t renderState[kRenderStateWords];
    uint32_t vertexConstantF[kVertexFloatWords];
    uint32_t pixelConstantF[kPixelFloatWords];
    uint32_t texture;
    uint16_t stream;
    uint16_t streamFreq;
    uint16_t nullStreamMask;
    uint16_t unitFreqMask;
    uint16_t vertexConstantB;
    BYTE pixelShader;
    BYTE vertexShader;
    BYTE vertexDeclaration;
    BYTE indexBuffer;
};

struct alignas(16) StateCache {
    IDirect3DDevice9* device;
    LONG generation;
    DWORD tid;
    uint32_t streamEpoch;
    uint32_t declEpoch;
    uint32_t textureEpoch;
    LONG rawSamplerPolicyVersion;
    ValidBits valid;
    DWORD samplers[kSamplerCount][kSamplerStateCount];
    DWORD rawSamplers[kSamplerCount][kSamplerStateCount];
    DWORD renderStates[kRenderStateCount];
    IDirect3DBaseTexture9* textures[kTextureSlotCount];
    IDirect3DPixelShader9* pixelShader;
    uint16_t vertexConstantBValues;
    IDirect3DVertexShader9* vertexShader;
    IDirect3DVertexDeclaration9* vertexDeclaration;
    IDirect3DIndexBuffer9* indexBuffer;
    StreamState streams[kStreamCount];
    UINT streamFreqs[kStreamCount];
    alignas(16) uint32_t vertexConstantsF[kVertexFloatRegisterCount][4];
    alignas(16) uint32_t pixelConstantsF[kPixelFloatRegisterCount][4];
};
static_assert((offsetof(StateCache, vertexConstantsF) & 15u) == 0u);
static_assert((offsetof(StateCache, pixelConstantsF) & 15u) == 0u);

void* volatile g_device = nullptr;
volatile LONG g_renderThread = 0;
// Always odd (incremented by 2), so it never wraps to 0 (uninitialized sentinel).
volatile LONG g_generation = 1;
alignas(16) StateCache g_renderCache{};
// track StateBlock recording even if state filtering is off so shader hooks
// don't touch shaders mid-record. global count avoids TLS lookup on hot calls
volatile LONG g_recordingStateBlockCount = 0;
thread_local IDirect3DDevice9* g_recordingStateBlockDevice = nullptr;

__forceinline bool IsRecordingStateBlockFast(IDirect3DDevice9* device) noexcept {
    if (g_recordingStateBlockCount == 0) return false;
    return g_recordingStateBlockDevice == device;
}

__forceinline DWORD CurrentThreadIdFast() noexcept {
    return __readfsdword(0x24u);
}

__forceinline void BumpGeneration() {
    InterlockedExchangeAdd(&g_generation, 2);
}

__forceinline void ResetTrackedState(StateCache& cache) {
    memset(&cache.valid, 0, sizeof(cache.valid));
    cache.rawSamplerPolicyVersion = 0;
}

__declspec(noinline)
StateCache* ActiveCacheSlow(IDirect3DDevice9* device, LONG gen) {
    if (!device || ReadAcquire(&g_enabledFast) == 0) {
        return nullptr;
    }
    const DWORD tid = CurrentThreadIdFast();
    if (ReadPointerAcquire(&g_device) != device ||
        static_cast<DWORD>(ReadAcquire(&g_renderThread)) != tid) {
        return nullptr;
    }
    g_renderCache.device = device;
    g_renderCache.tid = tid;
    g_renderCache.generation = gen;
    ResetTrackedState(g_renderCache);
    return &g_renderCache;
}

__forceinline StateCache* ActiveCache(IDirect3DDevice9* device) {
    if (!IsEnabledFast()) return nullptr;
    const LONG gen = ReadAcquire(&g_generation);
    if (g_renderCache.device == device &&
        g_renderCache.generation == gen &&
        g_renderCache.tid == CurrentThreadIdFast()) {
        return &g_renderCache;
    }
    return ActiveCacheSlow(device, gen);
}

__declspec(noinline)
void InvalidateForeignMutation(IDirect3DDevice9* device) {
    if (!IsEnabledFast()) return;
    if (device && ReadPointerAcquire(&g_device) == device &&
        ReadAcquire(&g_renderThread) != 0) {
        BumpGeneration();
    }
}

__forceinline bool BitTest(const uint32_t* words, uint32_t index) {
    return (words[index >> 5] & (1u << (index & 31u))) != 0u;
}

__forceinline uint32_t WordRangeMask(uint32_t loBit, uint32_t hiBit) noexcept {
    // Inclusive [loBit..hiBit], 0 <= loBit <= hiBit <= 31.
    const uint32_t width = hiBit - loBit + 1u;
    if (width >= 32u) return 0xFFFFFFFFu;
    return ((1u << width) - 1u) << loBit;
}

__forceinline bool AreAllRangeBitsSet(const uint32_t* words, uint32_t start,
                                      uint32_t count) noexcept {
    uint32_t reg = start;
    const uint32_t end = start + count - 1u;
    while (reg <= end) {
        const uint32_t wordIdx = reg >> 5;
        const uint32_t lo = reg & 31u;
        const uint32_t wordEnd = (wordIdx << 5) | 31u;
        const uint32_t hi = (end < wordEnd) ? (end & 31u) : 31u;
        const uint32_t mask = WordRangeMask(lo, hi);
        if ((words[wordIdx] & mask) != mask) return false;
        reg = wordEnd + 1u;
    }
    return true;
}

__forceinline void SetRangeBits(uint32_t* words, uint32_t start,
                                uint32_t count) noexcept {
    uint32_t reg = start;
    const uint32_t end = start + count - 1u;
    while (reg <= end) {
        const uint32_t wordIdx = reg >> 5;
        const uint32_t lo = reg & 31u;
        const uint32_t wordEnd = (wordIdx << 5) | 31u;
        const uint32_t hi = (end < wordEnd) ? (end & 31u) : 31u;
        words[wordIdx] |= WordRangeMask(lo, hi);
        reg = wordEnd + 1u;
    }
}

__forceinline bool RegEqual128(const float* incoming,
                               const uint32_t cached[4]) noexcept {
    const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(incoming));
    const __m128i b = _mm_load_si128(reinterpret_cast<const __m128i*>(cached));
    return _mm_movemask_epi8(_mm_cmpeq_epi32(a, b)) == 0xFFFF;
}

template <uint32_t kMaxRegisters, typename OrigFn>
__forceinline HRESULT FilterShaderConstantFImpl(
    IDirect3DDevice9* device, OrigFn orig, UINT startRegister,
    const float* values, UINT vectorCount,
    uint32_t* (*getValidWords)(StateCache&),
    uint32_t (*(*getRegTable)(StateCache&))[4]) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, startRegister, values, vectorCount);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    if (IsRecordingStateBlockFast(device) || !values || vectorCount == 0u ||
        startRegister >= kMaxRegisters ||
        vectorCount > kMaxRegisters - startRegister) {
        return orig(device, startRegister, values, vectorCount);
    }

    uint32_t* const validWords = getValidWords(*cache);
    uint32_t (*const regTable)[4] = getRegTable(*cache);

    if (vectorCount == 1u) {
        const uint32_t wordIdx = startRegister >> 5;
        const uint32_t bit = 1u << (startRegister & 31u);
        const __m128i incoming =
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(values));
        if ((validWords[wordIdx] & bit) != 0u) {
            const __m128i cached = _mm_load_si128(
                reinterpret_cast<const __m128i*>(regTable[startRegister]));
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(incoming, cached)) == 0xFFFF) {
                return D3D_OK;
            }
        }
        const HRESULT hr = orig(device, startRegister, values, 1u);
        if (SUCCEEDED(hr)) {
            _mm_store_si128(
                reinterpret_cast<__m128i*>(regTable[startRegister]), incoming);
            validWords[wordIdx] |= bit;
        }
        return hr;
    }

    if (vectorCount > 4u) {
        if (AreAllRangeBitsSet(validWords, startRegister, vectorCount)) {
            UINT i = 0u;
            while (i < vectorCount &&
                   RegEqual128(values + i * 4u, regTable[startRegister + i])) {
                ++i;
            }
            if (i == vectorCount) {
                return D3D_OK;
            }
        }
        const HRESULT hr = orig(device, startRegister, values, vectorCount);
        if (SUCCEEDED(hr)) {
            std::memcpy(regTable[startRegister], values,
                        static_cast<size_t>(vectorCount) * 16u);
            SetRangeBits(validWords, startRegister, vectorCount);
        }
        return hr;
    }

    UINT first = 0u;
    while (first < vectorCount) {
        const uint32_t reg = startRegister + first;
        if (!BitTest(validWords, reg) ||
            !RegEqual128(values + first * 4u, regTable[reg])) {
            break;
        }
        ++first;
    }
    if (first == vectorCount) {
        return D3D_OK;
    }

    UINT last = vectorCount - 1u;
    while (last > first) {
        const uint32_t reg = startRegister + last;
        if (!BitTest(validWords, reg) ||
            !RegEqual128(values + last * 4u, regTable[reg])) {
            break;
        }
        --last;
    }

    const UINT trimmedCount = last - first + 1u;
    const HRESULT hr = orig(
        device, startRegister + first, values + first * 4u, trimmedCount);
    if (SUCCEEDED(hr)) {
        std::memcpy(regTable[startRegister + first], values + first * 4u,
                    static_cast<size_t>(trimmedCount) * 16u);
        SetRangeBits(validWords, startRegister + first, trimmedCount);
    }
    return hr;
}

} // namespace

void Configure(bool enabled) {
    WriteRelease(&g_enabledFast, enabled ? 1 : 0);
    if (!enabled) Invalidate();
}

IDirect3DDevice9* ActiveDevice() {
    return static_cast<IDirect3DDevice9*>(ReadPointerAcquire(&g_device));
}

IDirect3DDevice9* TrackedDevice() {
    if (ReadAcquire(&g_enabledFast) == 0) return nullptr;
    return static_cast<IDirect3DDevice9*>(ReadPointerAcquire(&g_device));
}

void BeginFrame(IDirect3DDevice9* device) {
    if (!device) return;
    if (ReadAcquire(&g_enabledFast) == 0) {
        if (ReadPointerAcquire(&g_device) != device) {
            WritePointerRelease(&g_device, device);
        }
        return;
    }
    const DWORD thread = CurrentThreadIdFast();
    if (ReadPointerAcquire(&g_device) != device ||
        static_cast<DWORD>(ReadAcquire(&g_renderThread)) != thread) {
        WritePointerRelease(&g_device, device);
        WriteRelease(&g_renderThread, static_cast<LONG>(thread));
        BumpGeneration();
    }
    ActiveCache(device);
}

void DetachDevice(IDirect3DDevice9* device) {
    if (!device) return;
    if (ReadPointerAcquire(&g_device) == device) {
        WritePointerRelease(&g_device, nullptr);
        WriteRelease(&g_renderThread, 0);
        BumpGeneration();
    }
}

void Invalidate(IDirect3DDevice9* device) {
    if (!device || ReadPointerAcquire(&g_device) == device) {
        BumpGeneration();
    }
}

void BeginStateBlock(IDirect3DDevice9* device, bool succeeded) {
    if (!succeeded) return;
    if (g_recordingStateBlockDevice == nullptr) {
        InterlockedIncrement(&g_recordingStateBlockCount);
    }
    g_recordingStateBlockDevice = device;
    if (IsEnabledFast() && !ActiveCache(device)) {
        InvalidateForeignMutation(device);
    }
}

void EndStateBlock(IDirect3DDevice9* device, bool succeeded) {
    if (!succeeded) return;
    if (IsRecordingStateBlockFast(device)) {
        g_recordingStateBlockDevice = nullptr;
        InterlockedDecrement(&g_recordingStateBlockCount);
    }
    if (IsEnabledFast()) Invalidate(device);
}

bool IsRecordingStateBlock(IDirect3DDevice9* device) {
    return device && IsRecordingStateBlockFast(device);
}

void InvalidateIndices(IDirect3DDevice9* device) {
    if (!IsEnabledFast()) return;
    StateCache* cache = ActiveCache(device);
    if (!cache) return InvalidateForeignMutation(device);
    if (IsRecordingStateBlockFast(device)) return;
    cache->valid.indexBuffer = 0u;
}

bool TryGetRenderState(IDirect3DDevice9* device, D3DRENDERSTATETYPE state,
                       DWORD* outValue) {
    if (!outValue) return false;
    StateCache* cache = ActiveCache(device);
    const uint32_t index = static_cast<uint32_t>(state);
    if (!cache || IsRecordingStateBlockFast(device) ||
        index >= kRenderStateCount || !BitTest(cache->valid.renderState, index)) {
        return false;
    }
    *outValue = cache->renderStates[index];
    return true;
}

bool CaptureStreamSnapshot(IDirect3DDevice9* device, StreamSnapshot* out) {
    if (!out) return false;
    StateCache* cache = ActiveCache(device);
    if (!cache || IsRecordingStateBlockFast(device)) return false;
    out->generation = cache->generation;
    out->streamEpoch = cache->streamEpoch;
    out->declEpoch = cache->declEpoch;
    out->nullStreamMask = cache->valid.nullStreamMask;
    out->unitFreqMask = cache->valid.unitFreqMask;
    out->stream7FreqValid = (cache->valid.streamFreq & (1u << 7u)) != 0u ? 1u : 0u;
    out->stream7Freq = cache->streamFreqs[7];
    return true;
}

bool ReadStreamEpochs(IDirect3DDevice9* device, LONG* outGen,
                      uint32_t* outStreamEpoch, uint32_t* outDeclEpoch) {
    StateCache* cache = ActiveCache(device);
    if (!cache || IsRecordingStateBlockFast(device)) return false;
    if (outGen) *outGen = cache->generation;
    if (outStreamEpoch) *outStreamEpoch = cache->streamEpoch;
    if (outDeclEpoch) *outDeclEpoch = cache->declEpoch;
    return true;
}

bool ReadTextureEpoch(IDirect3DDevice9* device, LONG* outGen,
                      uint32_t* outTextureEpoch) {
    StateCache* cache = ActiveCache(device);
    if (!cache || IsRecordingStateBlockFast(device)) return false;
    if (outGen) *outGen = cache->generation;
    if (outTextureEpoch) *outTextureEpoch = cache->textureEpoch;
    return true;
}

void InvalidateVertexDeclaration(IDirect3DDevice9* device) {
    if (!IsEnabledFast()) return;
    StateCache* cache = ActiveCache(device);
    if (!cache) return InvalidateForeignMutation(device);
    if (IsRecordingStateBlockFast(device)) return;
    cache->valid.vertexDeclaration = 0u;
    ++cache->declEpoch;
}

bool IsRedundantRawSamplerState(IDirect3DDevice9* device, DWORD sampler,
                                D3DSAMPLERSTATETYPE type, DWORD rawValue,
                                LONG policyVersion) {
    StateCache* cache = ActiveCache(device);
    const uint32_t state = static_cast<uint32_t>(type);
    if (!cache || IsRecordingStateBlockFast(device) ||
        sampler >= kSamplerCount || state >= kSamplerStateCount ||
        cache->rawSamplerPolicyVersion != policyVersion) {
        return false;
    }
    const uint16_t bit = static_cast<uint16_t>(1u << state);
    return (cache->valid.rawSampler[sampler] & bit) != 0u &&
           cache->rawSamplers[sampler][state] == rawValue;
}

HRESULT FilterSamplerStateWithRaw(IDirect3DDevice9* device,
                                  SetSamplerStateFn orig, DWORD sampler,
                                  D3DSAMPLERSTATETYPE type, DWORD rawValue,
                                  DWORD adjustedValue, LONG policyVersion,
                                  bool recordRaw) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, sampler, type, adjustedValue);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    const uint32_t state = static_cast<uint32_t>(type);
    if (IsRecordingStateBlockFast(device) || sampler >= kSamplerCount ||
        state >= kSamplerStateCount) {
        return orig(device, sampler, type, adjustedValue);
    }
    if (cache->rawSamplerPolicyVersion != policyVersion) {
        memset(cache->valid.rawSampler, 0, sizeof(cache->valid.rawSampler));
        cache->rawSamplerPolicyVersion = policyVersion;
    }
    const uint16_t bit = static_cast<uint16_t>(1u << state);
    if ((cache->valid.sampler[sampler] & bit) != 0u &&
        cache->samplers[sampler][state] == adjustedValue) {
        if (recordRaw) {
            cache->rawSamplers[sampler][state] = rawValue;
            cache->valid.rawSampler[sampler] |= bit;
        }
        return D3D_OK;
    }
    const HRESULT hr = orig(device, sampler, type, adjustedValue);
    if (SUCCEEDED(hr)) {
        cache->samplers[sampler][state] = adjustedValue;
        cache->valid.sampler[sampler] |= bit;
        if (recordRaw) {
            cache->rawSamplers[sampler][state] = rawValue;
            cache->valid.rawSampler[sampler] |= bit;
        } else {
            cache->valid.rawSampler[sampler] &= static_cast<uint16_t>(~bit);
        }
    }
    return hr;
}

HRESULT FilterRenderState(IDirect3DDevice9* device, SetRenderStateFn orig,
                          D3DRENDERSTATETYPE state, DWORD value) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, state, value);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    const uint32_t index = static_cast<uint32_t>(state);
    if (IsRecordingStateBlockFast(device) || index >= kRenderStateCount) {
        return orig(device, state, value);
    }
    const uint32_t wordIdx = index >> 5;
    const uint32_t bit = 1u << (index & 31u);
    if ((cache->valid.renderState[wordIdx] & bit) != 0u &&
        cache->renderStates[index] == value) {
        return D3D_OK;
    }
    const HRESULT hr = orig(device, state, value);
    if (SUCCEEDED(hr)) {
        cache->renderStates[index] = value;
        cache->valid.renderState[wordIdx] |= bit;
    }
    return hr;
}

HRESULT FilterTexture(IDirect3DDevice9* device, SetTextureFn orig,
                      DWORD stage, IDirect3DBaseTexture9* texture) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, stage, texture);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    const uint32_t slot = MapTextureSlot(stage);
    if (IsRecordingStateBlockFast(device) || slot >= kTextureSlotCount) {
        return orig(device, stage, texture);
    }
    const uint32_t bit = 1u << slot;
    if ((cache->valid.texture & bit) != 0u &&
        cache->textures[slot] == texture) {
        return D3D_OK;
    }
    const HRESULT hr = orig(device, stage, texture);
    if (SUCCEEDED(hr)) {
        cache->textures[slot] = texture;
        cache->valid.texture |= bit;
        ++cache->textureEpoch;
    }
    return hr;
}

HRESULT FilterPixelShader(IDirect3DDevice9* device, SetPixelShaderFn orig,
                          IDirect3DPixelShader9* shader) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, shader);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    if (IsRecordingStateBlockFast(device)) {
        return orig(device, shader);
    }
    if (cache->valid.pixelShader && cache->pixelShader == shader) {
        return D3D_OK;
    }
    const HRESULT hr = orig(device, shader);
    if (SUCCEEDED(hr)) {
        cache->pixelShader = shader;
        cache->valid.pixelShader = 1u;
    }
    return hr;
}

HRESULT FilterVertexShader(IDirect3DDevice9* device, SetVertexShaderFn orig,
                           IDirect3DVertexShader9* shader) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, shader);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    if (IsRecordingStateBlockFast(device)) {
        return orig(device, shader);
    }
    if (cache->valid.vertexShader && cache->vertexShader == shader) {
        return D3D_OK;
    }
    const HRESULT hr = orig(device, shader);
    if (SUCCEEDED(hr)) {
        cache->vertexShader = shader;
        cache->valid.vertexShader = 1u;
    }
    return hr;
}

HRESULT FilterVertexShaderConstantB(IDirect3DDevice9* device,
                                    SetVertexShaderConstantBFn orig,
                                    UINT startRegister, const BOOL* values,
                                    UINT boolCount) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, startRegister, values, boolCount);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    if (IsRecordingStateBlockFast(device) || !values || boolCount == 0u ||
        startRegister >= kVertexBoolRegisterCount ||
        boolCount > kVertexBoolRegisterCount - startRegister) {
        return orig(device, startRegister, values, boolCount);
    }
    if (boolCount == 1u) {
        const uint16_t bit = static_cast<uint16_t>(1u << startRegister);
        const uint16_t nextBit = values[0] != 0 ? bit : 0u;
        if ((cache->valid.vertexConstantB & bit) != 0u &&
            (cache->vertexConstantBValues & bit) == nextBit) {
            return D3D_OK;
        }
        const HRESULT hr = orig(device, startRegister, values, 1u);
        if (SUCCEEDED(hr)) {
            cache->valid.vertexConstantB |= bit;
            cache->vertexConstantBValues =
                static_cast<uint16_t>((cache->vertexConstantBValues & ~bit) | nextBit);
        }
        return hr;
    }
    const uint16_t mask =
        static_cast<uint16_t>(((1u << boolCount) - 1u) << startRegister);
    uint16_t packed = 0u;
    for (UINT i = 0u; i < boolCount; ++i) {
        if (values[i] != 0) {
            packed |= static_cast<uint16_t>(1u << (startRegister + i));
        }
    }
    if ((cache->valid.vertexConstantB & mask) == mask &&
        (cache->vertexConstantBValues & mask) == packed) {
        return D3D_OK;
    }
    const HRESULT hr = orig(device, startRegister, values, boolCount);
    if (SUCCEEDED(hr)) {
        cache->valid.vertexConstantB |= mask;
        cache->vertexConstantBValues =
            static_cast<uint16_t>((cache->vertexConstantBValues & ~mask) | packed);
    }
    return hr;
}

HRESULT FilterVertexShaderConstantF(IDirect3DDevice9* device,
                                    SetVertexShaderConstantFFn orig,
                                    UINT startRegister, const float* values,
                                    UINT vectorCount) {
    return FilterShaderConstantFImpl<kVertexFloatRegisterCount>(
        device, orig, startRegister, values, vectorCount,
        [](StateCache& c) -> uint32_t* { return c.valid.vertexConstantF; },
        [](StateCache& c) -> uint32_t (*)[4] { return c.vertexConstantsF; });
}

HRESULT FilterPixelShaderConstantF(IDirect3DDevice9* device,
                                   SetPixelShaderConstantFFn orig,
                                   UINT startRegister, const float* values,
                                   UINT vectorCount) {
    return FilterShaderConstantFImpl<kPixelFloatRegisterCount>(
        device, orig, startRegister, values, vectorCount,
        [](StateCache& c) -> uint32_t* { return c.valid.pixelConstantF; },
        [](StateCache& c) -> uint32_t (*)[4] { return c.pixelConstantsF; });
}

HRESULT FilterStreamSource(IDirect3DDevice9* device, SetStreamSourceFn orig,
                           UINT stream, IDirect3DVertexBuffer9* buffer,
                           UINT offset, UINT stride) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, stream, buffer, offset, stride);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    if (IsRecordingStateBlockFast(device) || stream == 0u ||
        stream >= kStreamCount) {
        return orig(device, stream, buffer, offset, stride);
    }
    const uint16_t bit = static_cast<uint16_t>(1u << stream);
    if ((cache->valid.stream & bit) != 0u) {
        const StreamState& prev = cache->streams[stream];
        if (prev.buffer == buffer && prev.offset == offset &&
            prev.stride == stride) {
            return D3D_OK;
        }
    }
    const HRESULT hr = orig(device, stream, buffer, offset, stride);
    if (SUCCEEDED(hr)) {
        cache->streams[stream] = {buffer, offset, stride};
        cache->valid.stream |= bit;
        if (buffer == nullptr && offset == 0u && stride == 0u) {
            cache->valid.nullStreamMask |= bit;
        } else {
            cache->valid.nullStreamMask &= static_cast<uint16_t>(~bit);
        }
        ++cache->streamEpoch;
    }
    return hr;
}

HRESULT FilterStreamSourceFreq(IDirect3DDevice9* device,
                               SetStreamSourceFreqFn orig, UINT stream,
                               UINT setting) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, stream, setting);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    if (IsRecordingStateBlockFast(device) || stream >= kStreamCount) {
        return orig(device, stream, setting);
    }
    const uint16_t bit = static_cast<uint16_t>(1u << stream);
    if ((cache->valid.streamFreq & bit) != 0u &&
        cache->streamFreqs[stream] == setting) {
        return D3D_OK;
    }
    const HRESULT hr = orig(device, stream, setting);
    if (SUCCEEDED(hr)) {
        cache->streamFreqs[stream] = setting;
        cache->valid.streamFreq |= bit;
        if (setting == 1u) {
            cache->valid.unitFreqMask |= bit;
        } else {
            cache->valid.unitFreqMask &= static_cast<uint16_t>(~bit);
        }
        ++cache->streamEpoch;
    }
    return hr;
}

HRESULT FilterIndices(IDirect3DDevice9* device, SetIndicesFn orig,
                      IDirect3DIndexBuffer9* indexBuffer) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, indexBuffer);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    if (IsRecordingStateBlockFast(device)) {
        return orig(device, indexBuffer);
    }
    if (cache->valid.indexBuffer && cache->indexBuffer == indexBuffer) {
        return D3D_OK;
    }
    const HRESULT hr = orig(device, indexBuffer);
    if (SUCCEEDED(hr)) {
        cache->indexBuffer = indexBuffer;
        cache->valid.indexBuffer = 1u;
    }
    return hr;
}

HRESULT FilterVertexDeclaration(IDirect3DDevice9* device,
                                SetVertexDeclarationFn orig,
                                IDirect3DVertexDeclaration9* decl) {
    StateCache* cache = ActiveCache(device);
    if (!cache) {
        const HRESULT hr = orig(device, decl);
        if (SUCCEEDED(hr)) InvalidateForeignMutation(device);
        return hr;
    }
    if (IsRecordingStateBlockFast(device)) {
        return orig(device, decl);
    }
    if (cache->valid.vertexDeclaration && cache->vertexDeclaration == decl) {
        return D3D_OK;
    }
    const HRESULT hr = orig(device, decl);
    if (SUCCEEDED(hr)) {
        cache->vertexDeclaration = decl;
        cache->valid.vertexDeclaration = 1u;
        ++cache->declEpoch;
    }
    return hr;
}

} // namespace novafix::d3d9::redundant_state_filter
