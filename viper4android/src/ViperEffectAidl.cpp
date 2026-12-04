// ViPER4Android AIDL effect front-end for libv4a_aidl.so.
//
// The AIDL effect HAL factory (EffectFactory.cpp) dlsyms three symbols from
// the libraries listed in audio_effects_config.xml:
//
//   <library name="v4a_aidl" path="libv4a_aidl.so"/>
//   <effect name="v4a_standard_aidl" library="v4a_aidl"
//           uuid="90380da3-8536-4744-a6a3-5731970e640f"
//           type="7261676f-6d75-7369-6364-28e2fd3ac39e"/>  (DynamicsProcessing type)
//
//   createEffect(const AudioUuid*, std::shared_ptr<IEffect>*)  - defined here
//   queryEffect(const AudioUuid*, Descriptor*)                 - defined here
//   destroyEffect(const std::shared_ptr<IEffect>&)             - provided by
//       libaudioeffectaidlcommon (EffectImpl.cpp), statically linked and
//       re-exported here, exactly like the AOSP reference effect libs.
//
// Parameter routing: every ViPER parameter id is 0x101xx, outside the
// DP_PARAM_* range (0x10..0x70), so the framework conversion layer
// (AidlConversionDp) routes them through its vendor-extension default branch:
// the complete raw legacy effect_param_t blob is memcpy'd into
// DefaultExtension.bytes inside a VendorExtension parcelable holder. This
// front-end hands those exact bytes to ViperContext::HandleCommand, just as
// the legacy HAL wrapper did:
//
//   SET:       Parameter.specific -> dynamicsProcessing -> vendor
//   GET:       Parameter.Id -> dynamicsProcessingTag -> vendorExtensionTag
//   GET reply: Parameter.specific -> vendorEffect
//
// Audio arrives over the input FMQ as interleaved float32 (stereo). The base
// EffectImpl worker thread calls effectProcessImpl(buffer, buffer, samples)
// with one work buffer while holding mImplMutex; all binder parameter calls
// hold the same mutex, so the DSP context is accessed serially.

#define LOG_TAG "ViPER4Android"

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <aidl/android/hardware/audio/effect/DefaultExtension.h>
#include <aidl/android/hardware/audio/effect/DynamicsProcessing.h>
#include <aidl/android/hardware/audio/effect/Parameter.h>
#include <aidl/android/hardware/audio/effect/VendorExtension.h>
#include <aidl/android/media/audio/common/AudioUuid.h>

#include <system/audio_effects/effect_uuid.h>

#include <android-base/macros.h>
#include <fmq/AidlMessageQueue.h>

#include "effect-impl/EffectContext.h"
#include "effect-impl/EffectImpl.h"
#include "effect-impl/EffectTypes.h"

#include "ViperContext.h"
#include "ViperControlService.h"
#include "ViperEffectAidl.h"
#include "log.h"
#include "ViPERParams.h"
#include "viper/constants.h"

using aidl::android::hardware::audio::effect::DefaultExtension;
using aidl::android::hardware::audio::effect::Descriptor;
using aidl::android::hardware::audio::effect::DynamicsProcessing;
using aidl::android::hardware::audio::effect::IEffect;
using aidl::android::hardware::audio::effect::Parameter;
using aidl::android::hardware::audio::effect::RetCode;
using aidl::android::hardware::audio::effect::VendorExtension;
using aidl::android::hardware::audio::effect::kEffectTypeUuidDynamicsProcessing;
using aidl::android::hardware::audio::effect::stringToUuid;
using aidl::android::media::audio::common::AudioChannelLayout;
using aidl::android::media::audio::common::AudioUuid;

namespace {

// 90380da3-8536-4744-a6a3-5731970e640f, as declared in audio_effects_config.xml
AudioUuid viperImplUuid() {
    AudioUuid uuid;
    uuid.timeLow = 0x90380da3;
    uuid.timeMid = 0x8536;
    uuid.timeHiAndVersion = 0x4744;
    uuid.clockSeq = 0xa6a3;
    uuid.node = std::vector<uint8_t>{0x57, 0x31, 0x97, 0x0e, 0x64, 0x0f};
    return uuid;
}

Descriptor viperDescriptor() {
    Descriptor desc;
    desc.common.id.type = stringToUuid(kEffectTypeUuidDynamicsProcessing);
    desc.common.id.uuid = viperImplUuid();
    desc.common.name = VIPER_NAME;
    desc.common.implementor = VIPER_AUTHORS;
    desc.common.memoryUsage = 8;
    desc.common.cpuLoad = 8;
    return desc;
}

// Contexts whose construction has completed. The EffectContext base
// constructor calls the virtual setCommon() before any derived-class member
// has been constructed, so setCommon() must not touch the ViperContext member
// until the instance has registered itself here.
std::vector<const void*>& liveContexts() {
    static std::vector<const void*> live;
    return live;
}

inline uint32_t paddedPSize(uint32_t psize) { return (psize + 3u) & ~3u; }

// GET parameter ids mirrored from ViperContext.cpp (private constants),
// used by the viper.control status snapshot below.
constexpr int32_t kGetEnabled = 1;
constexpr int32_t kGetProcessedFrames = 3;
constexpr int32_t kGetSamplingRate = 4;
constexpr int32_t kGetConvolutionKernelId = 5;

// Ask the DSP context for one small GET parameter; HandleCommand answers with
// the raw value placed after the padded cmd, mirroring the legacy HAL.
template <typename T>
bool QueryGetParam(ViperContext& viper, int32_t what, T* out) {
    std::vector<uint8_t> buf(sizeof(effect_param_t) + sizeof(int32_t) + sizeof(T), 0);
    auto* ep = reinterpret_cast<effect_param_t*>(buf.data());
    ep->psize = sizeof(int32_t);
    ep->vsize = 0;
    *reinterpret_cast<int32_t*>(ep->data) = what;
    uint32_t replySize = static_cast<uint32_t>(buf.size());
    if (viper.HandleCommand(EFFECT_CMD_GET_PARAM, static_cast<uint32_t>(buf.size()), ep,
                            &replySize, ep) != 0) {
        return false;
    }
    const uint32_t offset = ((ep->psize + 3u) / 4u) * 4u;
    if (ep->vsize < sizeof(T) || offset + sizeof(T) > buf.size()) return false;
    memcpy(out, ep->data + offset, sizeof(T));
    return true;
}

}  // namespace

namespace aidl::android::hardware::audio::effect {

class ViperEffect;

class ViperEffectContext final : public EffectContext {
  public:
    ViperEffectContext(size_t statusDepth, const Parameter::Common& common, ViperContext& viper)
        : EffectContext(statusDepth, common), viper_(viper) {
        liveContexts().push_back(this);
        VIPER_LOGI("AIDL effect context created");
    }

    ~ViperEffectContext() override {
        auto& live = liveContexts();
        live.erase(std::remove(live.begin(), live.end(), static_cast<const void*>(this)),
                   live.end());
        VIPER_LOGI("AIDL effect context destroyed");
    }

    RetCode setCommon(const Parameter::Common& common) override {
        RetCode res = EffectContext::setCommon(common);
        if (res != RetCode::SUCCESS) return res;
        // Skip the call coming from the base constructor; the fully
        // constructed context receives its config from ViperEffect.
        if (std::find(liveContexts().begin(), liveContexts().end(),
                      static_cast<const void*>(this)) == liveContexts().end()) {
            return RetCode::SUCCESS;
        }
        return applyConfig();
    }

    RetCode enable() override {
        int32_t status = 0;
        uint32_t replySize = sizeof(status);
        viper_.HandleCommand(EFFECT_CMD_ENABLE, 0, nullptr, &replySize, &status);
        VIPER_LOGI("enable: status=%d", status);
        return RetCode::SUCCESS;
    }

    RetCode disable() override {
        int32_t status = 0;
        uint32_t replySize = sizeof(status);
        viper_.HandleCommand(EFFECT_CMD_DISABLE, 0, nullptr, &replySize, &status);
        return RetCode::SUCCESS;
    }

    RetCode reset() override {
        int32_t status = 0;
        uint32_t replySize = sizeof(status);
        viper_.HandleCommand(EFFECT_CMD_RESET, 0, nullptr, &replySize, &status);
        return RetCode::SUCCESS;
    }

    ViperContext& viper() { return viper_; }

  private:
    friend class ViperEffect;

    RetCode init() {
        int32_t status = 0;
        uint32_t replySize = sizeof(status);
        if (viper_.HandleCommand(EFFECT_CMD_INIT, 0, nullptr, &replySize, &status) != 0) {
            VIPER_LOGE("EFFECT_CMD_INIT failed");
            return RetCode::ERROR_EFFECT_LIB_ERROR;
        }
        return RetCode::SUCCESS;
    }

    RetCode applyConfig() {
        const Parameter::Common common = getCommon();
        // AudioChannelLayout is a union in this AIDL version; ViPER only
        // accepts the legacy-style masks carried by the mask branches.
        const AudioChannelLayout& channelMask = common.input.base.channelMask;
        uint32_t channels = 0;
        switch (channelMask.getTag()) {
            case AudioChannelLayout::Tag::layoutMask:
                channels = static_cast<uint32_t>(
                        channelMask.get<AudioChannelLayout::Tag::layoutMask>());
                break;
            case AudioChannelLayout::Tag::indexMask:
                channels = static_cast<uint32_t>(
                        channelMask.get<AudioChannelLayout::Tag::indexMask>());
                break;
            case AudioChannelLayout::Tag::voiceMask:
                channels = static_cast<uint32_t>(
                        channelMask.get<AudioChannelLayout::Tag::voiceMask>());
                break;
            case AudioChannelLayout::Tag::acnMask:
                channels = static_cast<uint32_t>(
                        channelMask.get<AudioChannelLayout::Tag::acnMask>());
                break;
            default:
                VIPER_LOGE("applyConfig: unsupported channel layout tag %d",
                           static_cast<int>(channelMask.getTag()));
                return RetCode::ERROR_ILLEGAL_PARAMETER;
        }
        effect_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.input_cfg.sampling_rate = static_cast<uint32_t>(common.input.base.sampleRate);
        cfg.input_cfg.channels = channels;
        cfg.input_cfg.format = AUDIO_FORMAT_PCM_FLOAT;
        cfg.input_cfg.access_mode = EFFECT_BUFFER_ACCESS_WRITE;
        cfg.input_cfg.mask = EFFECT_CONFIG_BUFFER | EFFECT_CONFIG_SMP_RATE |
                EFFECT_CONFIG_CHANNELS | EFFECT_CONFIG_FORMAT | EFFECT_CONFIG_ACC_MODE;
        cfg.input_cfg.buffer.frame_count = static_cast<uint32_t>(common.input.frameCount);
        cfg.output_cfg = cfg.input_cfg;
        cfg.output_cfg.buffer.frame_count = static_cast<uint32_t>(common.output.frameCount);

        int32_t status = 0;
        uint32_t replySize = sizeof(status);
        int32_t res = viper_.HandleCommand(EFFECT_CMD_SET_CONFIG, sizeof(cfg), &cfg, &replySize,
                                           &status);
        if (res != 0) {
            VIPER_LOGE("applyConfig: SET_CONFIG rejected (res=%d)", res);
            return RetCode::ERROR_ILLEGAL_PARAMETER;
        }
        VIPER_LOGI("applyConfig: rate=%u channels=0x%x frames=%zu", cfg.input_cfg.sampling_rate,
                   cfg.input_cfg.channels, cfg.input_cfg.buffer.frame_count);
        return RetCode::SUCCESS;
    }

    // The single DSP context, owned by the owning ViperEffect instance:
    // parameter commands and the process loop reach the very instance that
    // enable/config/reset are applied to.
    ViperContext& viper_;
};

class ViperEffect final : public EffectImpl {
  public:
    static constexpr uint32_t kMaxParamBytes = 1u << 20;

    ViperEffect() { viper::control::AddEffect(this); }
    ~ViperEffect() override {
        viper::control::RemoveEffect(this);
        cleanUp();
    }

    ViperContext& viperContext() { return viper_; }

    // Serialization bridge for the viper.control service: DSP reads from the
    // binder thread must hold the same mutex as process() and commands.
    void lockImpl() EXCLUSIVE_LOCK_FUNCTION(mImplMutex) { mImplMutex.lock(); }
    void unlockImpl() UNLOCK_FUNCTION(mImplMutex) { mImplMutex.unlock(); }

    ndk::ScopedAStatus getDescriptor(Descriptor* _aidl_return) override {
        *_aidl_return = viperDescriptor();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setParameterSpecific(const Parameter::Specific& specific)
            REQUIRES(mImplMutex) override {
        // DynamicsProcessing is itself a union in this AIDL version; ViPER
        // parameters only ever arrive through its vendor branch.
        const VendorExtension* vendor = nullptr;
        if (Parameter::Specific::dynamicsProcessing == specific.getTag()) {
            const auto& dp = specific.get<Parameter::Specific::dynamicsProcessing>();
            if (DynamicsProcessing::vendor == dp.getTag()) {
                vendor = &dp.get<DynamicsProcessing::vendor>();
            } else {
                return ndk::ScopedAStatus::ok();  // native DP struct param: not ours
            }
        } else if (Parameter::Specific::vendorEffect == specific.getTag()) {
            vendor = &specific.get<Parameter::Specific::vendorEffect>();
        } else {
            return ndk::ScopedAStatus::ok();
        }

        std::optional<DefaultExtension> reqOpt;
        if (STATUS_OK != vendor->extension.getParcelable(&reqOpt) || !reqOpt.has_value()) {
            VIPER_LOGE("setParameterSpecific: invalid DefaultExtension");
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                    "invalidVendorExtension");
        }
        DefaultExtension& req = *reqOpt;
        if (req.bytes.size() < sizeof(effect_param_t) ||
            req.bytes.size() > kMaxParamBytes) {
            VIPER_LOGE("setParameterSpecific: bad byte count %zu", req.bytes.size());
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                    "badVendorParamSize");
        }
        auto* param = reinterpret_cast<effect_param_t*>(req.bytes.data());
        const int32_t obj = *reinterpret_cast<const int32_t*>(param->data);
        int32_t status = 0;
        uint32_t replySize = sizeof(status);
        const int32_t res = viper_.HandleCommand(
                EFFECT_CMD_SET_PARAM, static_cast<uint32_t>(req.bytes.size()), param, &replySize,
                &status);
        if (res != 0) {
            VIPER_LOGE("setParameterSpecific: obj=0x%x rejected (res=%d)", obj, res);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getParameterSpecific(const Parameter::Id& id,
                                            Parameter::Specific* specific)
            REQUIRES(mImplMutex) override {
        const VendorExtension* vendor = nullptr;
        if (Parameter::Id::dynamicsProcessingTag == id.getTag()) {
            const auto& tag = id.get<Parameter::Id::dynamicsProcessingTag>();
            if (DynamicsProcessing::Id::vendorExtensionTag == tag.getTag()) {
                vendor = &tag.get<DynamicsProcessing::Id::vendorExtensionTag>();
            }
        } else if (Parameter::Id::vendorEffectTag == id.getTag()) {
            vendor = &id.get<Parameter::Id::vendorEffectTag>();
        } else {
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                    "unsupportedIdTag");
        }
        if (vendor == nullptr) {
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                    "emptyVendorExtension");
        }

        std::optional<DefaultExtension> reqOpt;
        if (STATUS_OK != vendor->extension.getParcelable(&reqOpt) || !reqOpt.has_value()) {
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                    "invalidVendorExtension");
        }
        const DefaultExtension& req = *reqOpt;
        if (req.bytes.size() < sizeof(effect_param_t) ||
            req.bytes.size() > kMaxParamBytes) {
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                    "badVendorParamSize");
        }
        const auto* reqParam = reinterpret_cast<const effect_param_t*>(req.bytes.data());
        const uint32_t psize = reqParam->psize;
        const uint32_t padded = paddedPSize(psize);
        const uint32_t vsize = reqParam->vsize;
        if (psize < sizeof(int32_t) || psize > req.bytes.size() ||
            vsize > kMaxParamBytes ||
            static_cast<uint64_t>(sizeof(effect_param_t)) + padded + vsize > req.bytes.size()) {
            VIPER_LOGE("getParameterSpecific: bad sizes psize=%u vsize=%u total=%zu", psize,
                       vsize, req.bytes.size());
            return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                    "badVendorParamSizes");
        }

        // Work on a private copy: the DSP writes its reply into the reply
        // effect_param_t placed right after the request in the legacy HAL,
        // which this mirrors.
        std::vector<uint8_t> work(req.bytes.begin(), req.bytes.end());
        auto* param = reinterpret_cast<effect_param_t*>(work.data());
        int32_t status = 0;
        uint32_t replySize = static_cast<uint32_t>(work.size());
        const int32_t res = viper_.HandleCommand(EFFECT_CMD_GET_PARAM,
                                                 static_cast<uint32_t>(work.size()), param,
                                                 &replySize, param);
        if (res != 0) {
            VIPER_LOGD("getParameterSpecific: obj=0x%x miss (res=%d)",
                       *reinterpret_cast<const int32_t*>(reqParam->data), res);
        }
        DefaultExtension resp;
        if (res != 0) {
            // Report the failure as a legacy status code inside the reply so
            // the app sees RESULT_ERROR exactly like on the legacy HAL.
            const uint32_t total = sizeof(effect_param_t) + padded;
            resp.bytes.resize(total);
            auto* respParam = reinterpret_cast<effect_param_t*>(resp.bytes.data());
            respParam->status = -res;
            respParam->psize = psize;
            respParam->vsize = 0;
            memcpy(resp.bytes.data() + sizeof(effect_param_t), work.data() + sizeof(effect_param_t),
                   padded);
        } else {
            const uint32_t replyVsize = param->vsize;
            const uint32_t total = sizeof(effect_param_t) + padded + replyVsize;
            if (total > kMaxParamBytes) {
                return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                        "replyTooLarge");
            }
            resp.bytes.resize(total);
            auto* respParam = reinterpret_cast<effect_param_t*>(resp.bytes.data());
            respParam->status = param->status;
            respParam->psize = psize;
            respParam->vsize = replyVsize;
            memcpy(resp.bytes.data() + sizeof(effect_param_t),
                   work.data() + sizeof(effect_param_t), padded + replyVsize);
        }
        VendorExtension outExt;
        outExt.extension.setParcelable(resp);
        specific->set<Parameter::Specific::vendorEffect>(outExt);
        return ndk::ScopedAStatus::ok();
    }

    std::shared_ptr<EffectContext> createContext(const Parameter::Common& common)
            REQUIRES(mImplMutex) override {
        auto ctx = std::make_shared<ViperEffectContext>(1 /* statusMqDepth */, common, viper_);
        ctx->init();
        ctx->applyConfig();
        mContext = ctx;
        // Parameters dispatched before this instance existed (the app pushes
        // its full state before creating session effects) arrive via the
        // queued master snapshot on the next audio callback.
        viper::control::ApplyMasterSnapshot(this);
        return ctx;
    }

    RetCode releaseContext() REQUIRES(mImplMutex) override {
        mContext.reset();
        return RetCode::SUCCESS;
    }

    std::string getEffectName() override { return VIPER_NAME; }

    IEffect::Status effectProcessImpl(float* in, float* out, int samples)
            REQUIRES(mImplMutex) override {
        // Apply queued viper.control parameters on the audio thread: the DSP
        // is not thread-safe, so the binder thread only ever enqueues.
        DrainControlParams();
        const int32_t count = samples > 0 ? static_cast<int32_t>(samples) : 0;
        if (samples <= 0 || !mContext) {
            return {STATUS_OK, count, count};
        }
        const size_t frames = static_cast<size_t>(count) / 2;
        audio_buffer_t inBuf;
        inBuf.frame_count = frames;
        inBuf.f32 = in;
        audio_buffer_t outBuf;
        outBuf.frame_count = frames;
        outBuf.f32 = out;
        const int32_t res = viper_.Process(&inBuf, &outBuf);
        // Sparse liveness trace: first call, then every 500th, plus every
        // transition between bypassed and active processing.
        if (processCalls_++ % 500 == 0 || res != lastProcessRes_) {
            VIPER_LOGI("effectProcessImpl: calls=%u samples=%d res=%d", processCalls_, samples,
                       res);
            lastProcessRes_ = res;
        }
        if (res != 0) {
            // DSP bypassed (not enabled or config invalid): pass audio through.
            if (out != in) memcpy(out, in, static_cast<size_t>(count) * sizeof(float));
        }
        return {STATUS_OK, count, count};
    }

  private:
    void DrainControlParams() REQUIRES(mImplMutex) {
        std::vector<std::vector<uint8_t>> pending;
        if (viper::control::TakePendingParams(&pending) == 0) return;
        uint32_t applied = 0;
        for (auto& blob : pending) {
            int32_t status = 0;
            uint32_t replySize = sizeof(status);
            if (viper_.HandleCommand(EFFECT_CMD_SET_PARAM,
                                     static_cast<uint32_t>(blob.size()), blob.data(), &replySize,
                                     &status) == 0 &&
                status == 0) {
                applied++;
            }
        }
        if (controlDrains_++ % 64 == 0 || applied < pending.size()) {
            VIPER_LOGI("control: drained=%zu applied=%u", pending.size(), applied);
        }
    }

    std::shared_ptr<ViperEffectContext> mContext GUARDED_BY(mImplMutex);
    ViperContext viper_;
    uint32_t processCalls_ GUARDED_BY(mImplMutex) = 0;
    int32_t lastProcessRes_ GUARDED_BY(mImplMutex) = 0;
    uint32_t controlDrains_ GUARDED_BY(mImplMutex) = 0;
};

}  // namespace aidl::android::hardware::audio::effect

// --- viper.control bridges (declared in ViperEffectAidl.h) ------------------

namespace viper::control {

ViperContext& EffectViperContext(aidl::android::hardware::audio::effect::ViperEffect* effect) {
    return effect->viperContext();
}

// Deliberately un-annotated wrappers: the real capability (mImplMutex) lives
// inside ViperEffect, and the lock/unlock pairing spans two functions, so the
// analysis would flag unbalanced acquire/release here. lockImpl()/unlockImpl()
// carry the actual annotations.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wthread-safety-analysis"
void EffectLockImpl(aidl::android::hardware::audio::effect::ViperEffect* effect) {
    effect->lockImpl();
}

void EffectUnlockImpl(aidl::android::hardware::audio::effect::ViperEffect* effect) {
    effect->unlockImpl();
}
#pragma clang diagnostic pop

void EffectGetControlStatus(aidl::android::hardware::audio::effect::ViperEffect* effect,
                            EffectStatus* status) {
    auto& viper = effect->viperContext();
    int32_t enabled = 0;
    uint32_t rate = 0;
    uint64_t frames = 0;
    int32_t kernel = 0;
    QueryGetParam(viper, kGetEnabled, &enabled);
    QueryGetParam(viper, kGetSamplingRate, &rate);
    QueryGetParam(viper, kGetProcessedFrames, &frames);
    QueryGetParam(viper, kGetConvolutionKernelId, &kernel);
    status->enabled = enabled != 0;
    status->sample_rate = rate;
    status->processed_frames = frames;
    status->kernel_id = kernel;
}

}  // namespace viper::control

// Factory entry points dlsym'd by the effect HAL from libv4a_aidl.so.
extern "C" __attribute__((visibility("default"))) binder_exception_t createEffect(
        const AudioUuid* in_impl_uuid, std::shared_ptr<IEffect>* instanceSpp) {
    if (!in_impl_uuid || *in_impl_uuid != viperImplUuid()) {
        VIPER_LOGE("createEffect: uuid not supported");
        return EX_ILLEGAL_ARGUMENT;
    }
    if (!instanceSpp) {
        VIPER_LOGE("createEffect: null output pointer");
        return EX_ILLEGAL_ARGUMENT;
    }
    *instanceSpp = ndk::SharedRefBase::make<
            aidl::android::hardware::audio::effect::ViperEffect>();
    VIPER_LOGI("createEffect: ViPER4Android AIDL v%s (%d) instance %p created", VERSION_NAME,
               VERSION_CODE, instanceSpp->get());
    return EX_NONE;
}

extern "C" __attribute__((visibility("default"))) binder_exception_t queryEffect(
        const AudioUuid* in_impl_uuid, Descriptor* _aidl_return) {
    if (!in_impl_uuid || *in_impl_uuid != viperImplUuid()) {
        VIPER_LOGE("queryEffect: uuid not supported");
        return EX_ILLEGAL_ARGUMENT;
    }
    *_aidl_return = viperDescriptor();
    return EX_NONE;
}
