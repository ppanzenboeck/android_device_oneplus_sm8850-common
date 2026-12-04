// Shared front-end declarations for the viper.control service
// (ViperControlService.cpp), which reaches into the ViperEffect instances
// defined in ViperEffectAidl.cpp. The bridge functions below are defined in
// that translation unit (and are friends of ViperEffect there), so this
// header only needs ViperEffect as an incomplete type.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "ViperControlService.h"

class ViperContext;

namespace aidl::android::hardware::audio::effect {

class ViperEffect;

}  // namespace aidl::android::hardware::audio::effect

namespace viper::control {

// Alias used by the control service translation unit.
using ViperEffectHandle = aidl::android::hardware::audio::effect::ViperEffect;

// Access the single DSP context owned by an effect instance.
ViperContext &EffectViperContext(ViperEffectHandle *effect);

// Move the pending legacy effect_param_t blobs (queued by the control
// service) out for application on the audio thread. Returns the count.
// Defined in ViperControlService.cpp.
size_t TakePendingParams(std::vector<std::vector<uint8_t>> *out);

// Lock/unlock the effect's EffectImpl::mImplMutex so control-service DSP
// reads serialize against process() and the legacy command path.
void EffectLockImpl(ViperEffectHandle *effect);
void EffectUnlockImpl(ViperEffectHandle *effect);

// Snapshot one effect's status for the GET_STATUS reply (value reads only).
void EffectGetControlStatus(ViperEffectHandle *effect, EffectStatus *status);

}  // namespace viper::control
