#pragma once

#include "CoreMinimal.h"
#include "AudioDeviceHandle.h"
#include "Containers/Ticker.h"
#include "ISubmixBufferListener.h"
#include "Layout/Geometry.h"
#include "PixelFormat.h"
#include "RHIResources.h"

#include <atomic>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

class FRHIGPUBufferReadback;
class SWindow;

class FSektxntRecorder final : public ISubmixBufferListener
{
public:
    static FSektxntRecorder& Get();

    bool StartRecording();
    bool StopRecording();
    bool ToggleRecording();
    bool IsRecording() const;
    FString GetLastRecordingPath() const;

    int64 GetCapturedFrameCount() const;

    virtual void OnNewSubmixBuffer(const USoundSubmix* OwningSubmix, float* AudioData, int32 NumSamples, int32 NumChannels, const int32 SampleRate, double AudioClock) override;
    virtual bool IsRenderingAudio() const override;

private:
    FSektxntRecorder() = default;
    ~FSektxntRecorder();
    FSektxntRecorder(const FSektxntRecorder&) = delete;
    FSektxntRecorder& operator=(const FSektxntRecorder&) = delete;

    enum class EReadbackState : int32
    {
        Free,
        Reserved,
        CopyEnqueued,
        Locked,
        Copying,
        AwaitingUnlock,
        Ready,
        Processing
    };

    struct FPendingReadback
    {
        TUniquePtr<FRHIGPUBufferReadback> Readback;
        FBufferRHIRef Nv12Buffer;
        FUnorderedAccessViewRHIRef Nv12UAV;
        TArray<uint8> CpuNv12;
        std::atomic<void*> LockedData{nullptr};
        std::atomic<bool> bKeepLockedFrame{false};
        std::atomic<int32> State{static_cast<int32>(EReadbackState::Free)};
        std::atomic<int64> Slot{-1};
        FIntPoint SourceSize = FIntPoint::ZeroValue;
        FIntRect CropRect;
        EPixelFormat PixelFormat = PF_Unknown;
    };

    struct FAudioChunk
    {
        int64 StartFrame = 0;
        TArray<uint8> Pcm;
    };

    bool StartRecordingInternal();
    bool Tick(float DeltaTime);
    void UpdateViewportGeometry();
    void TryRegisterAudio();
    void UnregisterCapture();
    void OnBackBufferReady(SWindow& Window, const FTexture2DRHIRef& BackBuffer);
    void HarvestReadbacks_RenderThread(bool bForce = false, bool bDiscardLocked = false);
    void CopyLockedReadbacks_EncoderThread();
    void EncoderMain(std::promise<bool> InitPromise);
    FString MakeOutputPath() const;

    mutable std::mutex StateMutex;
    std::atomic<bool> bRecording{false};
    std::atomic<bool> bFinalizing{false};
    std::atomic<bool> bStopRequested{false};
    std::atomic<bool> bCaptureStarted{false};
    std::atomic<bool> bAudioRegistered{false};
    std::atomic<bool> bEncoderFailed{false};
    std::atomic<bool> bEncoderSucceeded{false};
    std::atomic<bool> bLoggedUnsupportedFormat{false};
    std::atomic<int64> CapturedVideoFrames{0};
    std::atomic<int64> AudioBuffersReceived{0};
    std::atomic<int32> AudioPeakPermille{0};
    std::atomic<int64> FinalVideoFrames{0};
    std::atomic<int64> FinalAudioFrames{0};
    std::atomic<int64> EncoderNextVideoFrame{0};

    double StartTimeSeconds = 0.0;
    double LastReadbackHarvestEnqueueSeconds = 0.0;
    FString OutputPath;
    FString LastOutputPath;
    std::thread EncoderThread;

    FDelegateHandle BackBufferHandle;
    FTSTicker::FDelegateHandle TickerHandle;
    FAudioDeviceHandle AudioDeviceHandle;
    uint32 RegisteredAudioDeviceId = 0;

    std::mutex GeometryMutex;
    TWeakPtr<SWindow> GameWindow;
    FGeometry ViewportGeometry;
    bool bHasViewportGeometry = false;

    std::mutex ReadbackMutex;
    TArray<TUniquePtr<FPendingReadback>> ReadbackPool;
    int64 LastCapturedSlot = -1;

    std::mutex AudioMutex;
    std::deque<FAudioChunk> AudioQueue;
    bool bAudioStarted = false;
    int32 AudioInputSampleRate = 0;
    TArray<float> AudioInput;
    int64 AudioInputBaseFrame = 0;
    int64 AudioFirstOutputFrame = 0;
    int64 NextAudioOutputFrame = 0;
    TArray<uint8> AudioPendingPcm;
    int64 AudioPendingStartFrame = 0;
    double AudioResamplePosition = 0.0;
    int64 AudioInputFramesReceived = 0;
};
