#include "patch/detour32.h"

#include "diagnostics/log.h"
#include "patch/memory_access.h"

#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace novafix::patch {
namespace {

INIT_ONCE g_minHookOnce = INIT_ONCE_STATIC_INIT;
MH_STATUS g_minHookStatus = MH_UNKNOWN;
thread_local DetourBatchScope* g_activeBatch = nullptr;

BOOL CALLBACK InitializeMinHook(PINIT_ONCE, PVOID, PVOID*) {
    g_minHookStatus = MH_Initialize();
    if (g_minHookStatus == MH_ERROR_ALREADY_INITIALIZED) {
        g_minHookStatus = MH_OK;
    }
    return TRUE;
}

bool EnsureMinHook() {
    InitOnceExecuteOnce(&g_minHookOnce, &InitializeMinHook, nullptr, nullptr);
    return g_minHookStatus == MH_OK;
}

} // namespace

DetourBatchScope::DetourBatchScope() {
    if (!g_activeBatch) {
        g_activeBatch = this;
        ownsBatch_ = true;
    }
}

DetourBatchScope::~DetourBatchScope() {
    if (ownsBatch_) {
        Commit();
        g_activeBatch = nullptr;
    }
}

void DetourBatchScope::Add(Detour32* detour) {
    if (detour) pending_.push_back(detour);
}

void DetourBatchScope::Remove(Detour32* detour) {
    if (!detour) return;
    pending_.erase(
        std::remove(pending_.begin(), pending_.end(), detour),
        pending_.end());
}

bool DetourBatchScope::Commit() {
    if (!ownsBatch_ || committed_) return true;
    committed_ = true;
    if (pending_.empty()) return true;

    std::vector<Detour32*> batch;
    batch.swap(pending_);

    const MH_STATUS batchStatus = MH_ApplyQueued();
    const bool appliedByBatch = (batchStatus == MH_OK);
    if (!appliedByBatch) {
        LogWarning("MinHook batch apply failed (status=%s); falling back to per-hook enable",
                   MH_StatusToString(batchStatus));
    }

    bool allOk = true;
    for (Detour32* detour : batch) {
        if (!detour || detour->state_ != Detour32::State::Queued) continue;
        if (!detour->FinalizeQueuedEnable(appliedByBatch)) {
            allOk = false;
        }
    }
    return allOk;
}

Detour32::~Detour32() {
    if (state_ == State::Queued) {
        Revert();
    }
}

bool Detour32::CommitEnabledHook(std::string_view featureName,
                                 void** originalOut) {
    installedPrefix_.resize(expectedPrefix_.size());
    std::memcpy(installedPrefix_.data(), target_, installedPrefix_.size());
    if (installedPrefix_ == expectedPrefix_ ||
        !registry::CommitExternalPatch(claim_, installedPrefix_)) {
        state_ = State::Enabled;
        bool cleaned = Revert();
        if (!cleaned && state_ == State::Disabled) {
            cleaned = Revert();
        }
        registry::MarkFailure(claim_, registry::State::WriteFailed);
        if (!cleaned && state_ == State::Enabled) {
            if (featureName.empty()) {
                LogError("MinHook rollback incomplete: target=%p detour=active trampoline=retained",
                         target_);
            } else {
                LogError("MinHook rollback incomplete: feature=%.*s target=%p detour=active trampoline=retained",
                         static_cast<int>(featureName.size()),
                         featureName.data(), target_);
            }
            return false;
        }
        if (originalOut) *originalOut = nullptr;
        originalOut_ = nullptr;
        if (featureName.empty()) {
            Log("MinHook batch commit failed: target=%p", target_);
        } else {
            Log("MinHook commit failed: feature=%.*s target=%p",
                static_cast<int>(featureName.size()), featureName.data(),
                target_);
        }
        return false;
    }

    state_ = State::Enabled;
    return true;
}

bool Detour32::FinalizeQueuedEnable(bool appliedByBatch) {
    if (state_ != State::Queued || !target_) return false;

    if (!appliedByBatch) {
        const MH_STATUS status = MH_EnableHook(target_);
        if (status != MH_OK && status != MH_ERROR_ENABLED) {
            if (originalOut_) *originalOut_ = nullptr;
            MH_RemoveHook(target_);
            registry::MarkFailure(claim_, registry::State::WriteFailed);
            Log("MinHook fallback enable failed: target=%p status=%s",
                target_, MH_StatusToString(status));
            state_ = State::Inactive;
            target_ = nullptr;
            trampoline_ = nullptr;
            originalOut_ = nullptr;
            expectedPrefix_.clear();
            installedPrefix_.clear();
            return false;
        }
    }

    return CommitEnabledHook({}, originalOut_);
}

bool Detour32::Install(std::string_view featureName, void* target, void* hook,
                       std::span<const std::byte> expectedPrefix, void** originalOut) {
    if (originalOut) *originalOut = nullptr;
    if (IsInstalled() || !target || !hook || expectedPrefix.size() < 5) return false;
    if (!memory::IsReadable(target, expectedPrefix.size()) ||
        !memory::IsExecutable(target, expectedPrefix.size()) ||
        !memory::IsExecutable(hook, 1u)) {
        Log("Detour validation failed: inaccessible range feature=%.*s target=%p hook=%p",
            static_cast<int>(featureName.size()), featureName.data(), target,
            hook);
        return false;
    }
    if (std::memcmp(target, expectedPrefix.data(), expectedPrefix.size()) != 0) {
        Log("Detour validation failed: prefix mismatch feature=%.*s target=%p",
            static_cast<int>(featureName.size()), featureName.data(), target);
        return false;
    }

    const registry::SiteDefinition site{
        static_cast<std::byte*>(target), expectedPrefix, expectedPrefix,
        registry::Kind::Detour};
    const registry::ReserveResult reservation =
        registry::Reserve(featureName, std::span(&site, 1));
    claim_ = reservation.claim;
    if (reservation.status != registry::ReserveStatus::Reserved) {
        Log("Detour reservation failed: feature=%.*s target=%p owner=%s",
            static_cast<int>(featureName.size()), featureName.data(), target,
            reservation.conflictOwner.c_str());
        return false;
    }

    if (!EnsureMinHook()) {
        registry::MarkFailure(claim_, registry::State::WriteFailed);
        Log("MinHook initialization failed: feature=%.*s status=%s",
            static_cast<int>(featureName.size()), featureName.data(),
            MH_StatusToString(g_minHookStatus));
        return false;
    }

    MH_STATUS status = MH_CreateHook(target, hook, &trampoline_);
    if (status != MH_OK) {
        registry::MarkFailure(
            claim_,
            status == MH_ERROR_UNSUPPORTED_FUNCTION
                ? registry::State::ContractMismatch
                : registry::State::WriteFailed);
        Log("MinHook create failed: feature=%.*s target=%p status=%s",
            static_cast<int>(featureName.size()), featureName.data(), target,
            MH_StatusToString(status));
        trampoline_ = nullptr;
        return false;
    }

    if (originalOut) *originalOut = trampoline_;

    if (g_activeBatch && !g_activeBatch->committed_) {
        status = MH_QueueEnableHook(target);
        if (status != MH_OK) {
            if (originalOut) *originalOut = nullptr;
            MH_RemoveHook(target);
            registry::MarkFailure(claim_, registry::State::WriteFailed);
            Log("MinHook queue enable failed: feature=%.*s target=%p status=%s",
                static_cast<int>(featureName.size()), featureName.data(),
                target, MH_StatusToString(status));
            trampoline_ = nullptr;
            return false;
        }
        expectedPrefix_.assign(expectedPrefix.begin(), expectedPrefix.end());
        installedPrefix_.clear();
        target_ = target;
        originalOut_ = originalOut;
        state_ = State::Queued;
        g_activeBatch->Add(this);
        return true;
    }

    status = MH_EnableHook(target);
    if (status != MH_OK && status != MH_ERROR_ENABLED) {
        if (originalOut) *originalOut = nullptr;
        MH_RemoveHook(target);
        registry::MarkFailure(claim_, registry::State::WriteFailed);
        Log("MinHook enable failed: feature=%.*s target=%p status=%s",
            static_cast<int>(featureName.size()), featureName.data(), target,
            MH_StatusToString(status));
        trampoline_ = nullptr;
        return false;
    }

    expectedPrefix_.assign(expectedPrefix.begin(), expectedPrefix.end());
    target_ = target;
    return CommitEnabledHook(featureName, originalOut);
}

bool Detour32::Revert() {
    if (state_ == State::Inactive) return true;
    if (state_ == State::Queued) {
        if (g_activeBatch) g_activeBatch->Remove(this);
        const MH_STATUS status = target_ ? MH_RemoveHook(target_) : MH_OK;
        if (status != MH_OK && status != MH_ERROR_NOT_CREATED) {
            registry::MarkFailure(claim_, registry::State::WriteFailed);
            return false;
        }
        registry::MarkReverted(claim_);
        state_ = State::Inactive;
        target_ = nullptr;
        trampoline_ = nullptr;
        expectedPrefix_.clear();
        installedPrefix_.clear();
        return true;
    }
    if (!target_ || expectedPrefix_.empty() || installedPrefix_.empty() ||
        !memory::IsReadable(target_, expectedPrefix_.size())) {
        registry::MarkFailure(claim_, registry::State::IntegrityLost);
        return false;
    }

    if (state_ == State::Enabled) {
        const bool stillEnabled =
            std::memcmp(target_, installedPrefix_.data(),
                        installedPrefix_.size()) == 0;
        const bool alreadyRestored =
            std::memcmp(target_, expectedPrefix_.data(),
                        expectedPrefix_.size()) == 0;
        if (!stillEnabled && !alreadyRestored) {
            registry::MarkFailure(claim_, registry::State::IntegrityLost);
            return false;
        }

        if (stillEnabled) {
            const MH_STATUS disableStatus = MH_DisableHook(target_);
            if (disableStatus != MH_OK &&
                disableStatus != MH_ERROR_DISABLED) {
                registry::MarkFailure(claim_, registry::State::WriteFailed);
                return false;
            }
        }
        state_ = State::Disabled;
    }

    if (std::memcmp(target_, expectedPrefix_.data(),
                    expectedPrefix_.size()) != 0) {
        registry::MarkFailure(claim_, registry::State::WriteFailed);
        return false;
    }

    const MH_STATUS status = MH_RemoveHook(target_);
    if (status != MH_OK && status != MH_ERROR_NOT_CREATED) {
        registry::MarkFailure(claim_, registry::State::WriteFailed);
        return false;
    }
    registry::MarkReverted(claim_);
    state_ = State::Inactive;
    target_ = nullptr;
    trampoline_ = nullptr;
    expectedPrefix_.clear();
    installedPrefix_.clear();
    return true;
}

bool Detour32::IsInstalled() const {
    return state_ != State::Inactive && target_ && trampoline_;
}

} // namespace novafix::patch
