#ifndef AUDIO_ENGINE_H
#define AUDIO_ENGINE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <model_path.h>

#include "audio_codec.h"
#include "wake_threshold.h"

/* Wake-word registration outcome, reported to the admin page. */
struct WakeWordRegistrationInfo {
    int state = 0;  /* 0=not initialized, 1=registered, 2=failed */
    int error = 0;  /* esp_err_t from the last registration attempt */
    std::string command;
};

class AudioEngine {
public:
    virtual ~AudioEngine() = default;

    virtual bool Initialize(AudioCodec* codec, int frame_duration_ms, srmodel_list_t* models_list) = 0;
    virtual void Feed(std::vector<int16_t>&& data) = 0;

    virtual void EnableWakeWordDetection(bool enable) = 0;
    virtual void EnableVoiceProcessing(bool enable) = 0;
    virtual void EnableDeviceAec(bool enable) = 0;

    virtual bool HasWakeWord() const = 0;
    virtual bool IsWakeWordDetectionEnabled() const = 0;
    virtual bool IsVoiceProcessingEnabled() const = 0;
    virtual bool IsAfeWakeWord() const = 0;
    virtual size_t GetFeedSize() const = 0;

    virtual void OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback) = 0;
    virtual void OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) = 0;
    virtual void OnVadStateChange(std::function<void(bool speaking)> callback) = 0;

    /** 当前模型支持的唤醒词（只读展示用；改词需要换模型） */
    virtual const std::vector<std::string>& GetWakeWords() const {
        static const std::vector<std::string> kEmpty;
        return kEmpty;
    }
    /** 唤醒词检测阈值（按引擎分支夹取）；不支持时返回 false */
    virtual bool SetWakeWordThreshold(float threshold) {
        (void)threshold;
        return false;
    }
    /** 当前实际用于唤醒检测的引擎，Application 据此选择阈值下限 */
    virtual WakeWordEngineKind GetWakeWordEngineKind() const { return WakeWordEngineKind::kNone; }
    /** 自定义唤醒词注册结果（仅 MultiNet 有实际注册流程） */
    virtual WakeWordRegistrationInfo GetWakeWordRegistration() const { return {}; }

    virtual void EncodeWakeWordData() = 0;
    virtual bool GetWakeWordOpus(std::vector<uint8_t>& opus) = 0;
    virtual const std::string& GetLastDetectedWakeWord() const = 0;
};

#endif
