#include "SektxntRecorder.h"

#include "AudioDevice.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/DateTime.h"
#include "Misc/Paths.h"
#include "PixelFormat.h"
#include "Rendering/SlateRenderer.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "RHITransition.h"
#include "SektxntNv12Shader.h"
#include "RHICommandList.h"
#include "Slate/SceneViewport.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWindow.h"

#include <array>

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <strmif.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogSektxntRecording, Log, All);

namespace
{
constexpr int32 OutputWidth = 1920;
constexpr int32 OutputHeight = 1440;
constexpr int32 OutputFps = 60;
constexpr uint32 VideoBitrate = 60000000;
constexpr int32 AudioSampleRate = 44100;
constexpr int32 AudioChannels = 2;
constexpr int32 ReadbackPoolSize = 24;
constexpr uint32 Nv12ByteCount = OutputWidth * OutputHeight * 3 / 2;

FString GetOutputDirectory()
{
    return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("SektxntRecording"));
}

std::atomic<int64> WriteMicroseconds{0};
std::atomic<int64> WriteCount{0};
std::atomic<int64> CopyMicroseconds{0};
std::atomic<int64> CopyCount{0};
std::atomic<int64> DroppedVideoFrames{0};

#if PLATFORM_WINDOWS
using Microsoft::WRL::ComPtr;

HRESULT WriteSample(IMFSinkWriter* Writer, DWORD StreamIndex, const uint8* Data, uint32 Size, LONGLONG Time, LONGLONG Duration)
{
    ComPtr<IMFMediaBuffer> Buffer;
    HRESULT Hr = MFCreateMemoryBuffer(Size, &Buffer);
    if (FAILED(Hr))
    {
        return Hr;
    }

    BYTE* Destination = nullptr;
    DWORD MaxLength = 0;
    DWORD CurrentLength = 0;
    Hr = Buffer->Lock(&Destination, &MaxLength, &CurrentLength);
    if (FAILED(Hr))
    {
        return Hr;
    }
    FMemory::Memcpy(Destination, Data, Size);
    Buffer->Unlock();
    Hr = Buffer->SetCurrentLength(Size);
    if (FAILED(Hr))
    {
        return Hr;
    }

    ComPtr<IMFSample> Sample;
    Hr = MFCreateSample(&Sample);
    if (FAILED(Hr))
    {
        return Hr;
    }
    Hr = Sample->AddBuffer(Buffer.Get());
    if (FAILED(Hr))
    {
        return Hr;
    }
    Sample->SetSampleTime(Time);
    Sample->SetSampleDuration(Duration);
    return Writer->WriteSample(StreamIndex, Sample.Get());
}

HRESULT SetCodecUInt32(ICodecAPI* Codec, const GUID& Key, ULONG Value)
{
    VARIANT Variant;
    VariantInit(&Variant);
    Variant.vt = VT_UI4;
    Variant.ulVal = Value;
    const HRESULT Hr = Codec->SetValue(&Key, &Variant);
    VariantClear(&Variant);
    return Hr;
}

HRESULT SetCodecBool(ICodecAPI* Codec, const GUID& Key, bool Value)
{
    VARIANT Variant;
    VariantInit(&Variant);
    Variant.vt = VT_BOOL;
    Variant.boolVal = Value ? VARIANT_TRUE : VARIANT_FALSE;
    const HRESULT Hr = Codec->SetValue(&Key, &Variant);
    VariantClear(&Variant);
    return Hr;
}
#endif

} // namespace

FSektxntRecorder& FSektxntRecorder::Get()
{
    static FSektxntRecorder Recorder;
    return Recorder;
}

FSektxntRecorder::~FSektxntRecorder()
{
    StopRecording();
    if (EncoderThread.joinable())
    {
        EncoderThread.join();
    }
}

bool FSektxntRecorder::IsRecording() const
{
    return bRecording.load() || bFinalizing.load();
}

FString FSektxntRecorder::GetLastRecordingPath() const
{
    std::lock_guard<std::mutex> Lock(StateMutex);
    return LastOutputPath;
}

FString FSektxntRecorder::MakeOutputPath() const
{
    const FString BaseName = FString::Printf(TEXT("Recording_%s"), *FDateTime::Now().ToString(TEXT("%Y-%m-%d_%H-%M-%S")));
    FString Candidate = FPaths::Combine(GetOutputDirectory(), BaseName + TEXT(".mp4"));
    for (int32 Suffix = 1; IFileManager::Get().FileExists(*Candidate); ++Suffix)
    {
        Candidate = FPaths::Combine(GetOutputDirectory(), FString::Printf(TEXT("%s_%d.mp4"), *BaseName, Suffix));
    }
    return Candidate;
}

void FSektxntRecorder::UpdateViewportGeometry()
{
    if (!GEngine)
    {
        return;
    }

    UGameViewportClient* Client = nullptr;
    for (const FWorldContext& Context : GEngine->GetWorldContexts())
    {
        if ((Context.WorldType == EWorldType::PIE || Context.WorldType == EWorldType::Game) && Context.GameViewport)
        {
            Client = Context.GameViewport.Get();
        }
    }
    if (!Client && GEngine->GameViewport)
    {
        Client = GEngine->GameViewport.Get();
    }
    if (!Client)
    {
        return;
    }

    TSharedPtr<SWindow> Window = Client->GetWindow();
    TSharedPtr<SViewport> Widget = Client->GetGameViewportWidget();
    FGeometry Geometry;
    bool bHaveGeometry = false;
    if (Widget.IsValid())
    {
        Geometry = Widget->GetCachedGeometry();
        bHaveGeometry = Geometry.GetAbsoluteSize().X > 1.0 && Geometry.GetAbsoluteSize().Y > 1.0;
    }
    if (!bHaveGeometry)
    {
        if (FSceneViewport* SceneViewport = Client->GetGameViewport())
        {
            Geometry = SceneViewport->GetCachedGeometry();
            bHaveGeometry = Geometry.GetAbsoluteSize().X > 1.0 && Geometry.GetAbsoluteSize().Y > 1.0;
            if (!Widget.IsValid())
            {
                Widget = SceneViewport->GetViewportWidget().Pin();
            }
        }
    }
    if (!Window.IsValid() && Widget.IsValid() && FSlateApplication::IsInitialized())
    {
        Window = FSlateApplication::Get().FindWidgetWindow(StaticCastSharedRef<SWidget>(Widget.ToSharedRef()));
    }
    if (Window.IsValid() && bHaveGeometry)
    {
        std::lock_guard<std::mutex> Lock(GeometryMutex);
        GameWindow = Window;
        ViewportGeometry = Geometry;
        bHasViewportGeometry = true;
    }
}

void FSektxntRecorder::TryRegisterAudio()
{
    if (!bRecording.load() || !GEngine)
    {
        return;
    }

    FAudioDeviceHandle DesiredHandle;
    for (const FWorldContext& Context : GEngine->GetWorldContexts())
    {
        if ((Context.WorldType == EWorldType::PIE || Context.WorldType == EWorldType::Game) && Context.World())
        {
            FAudioDeviceHandle Candidate = Context.World()->GetAudioDevice();
            if (Candidate.IsValid())
            {
                DesiredHandle = Candidate;
            }
        }
    }
    if (!DesiredHandle.IsValid())
    {
        DesiredHandle = GEngine->GetActiveAudioDevice();
    }
    if (!DesiredHandle.IsValid())
    {
        DesiredHandle = GEngine->GetMainAudioDevice();
    }
    if (!DesiredHandle.IsValid())
    {
        return;
    }
    if (bAudioRegistered.load() && AudioDeviceHandle == DesiredHandle)
    {
        return;
    }
    if (bAudioRegistered.load() && AudioDeviceHandle.IsValid())
    {
        AudioDeviceHandle->UnregisterSubmixBufferListener(this);
    }
    bAudioRegistered.store(false);
    AudioDeviceHandle = DesiredHandle;
    RegisteredAudioDeviceId = static_cast<uint32>(AudioDeviceHandle.GetDeviceID());
    AudioDeviceHandle->RegisterSubmixBufferListener(this);
    bAudioRegistered.store(true);
    UE_LOG(LogSektxntRecording, Log, TEXT("Audio capture registered on device %u"), RegisteredAudioDeviceId);
}

void FSektxntRecorder::UnregisterCapture()
{
    if (BackBufferHandle.IsValid() && FSlateApplication::IsInitialized() && FSlateApplication::Get().GetRenderer())
    {
        FSlateApplication::Get().GetRenderer()->OnBackBufferReadyToPresent().Remove(BackBufferHandle);
    }
    BackBufferHandle.Reset();

    if (bAudioRegistered.load() && AudioDeviceHandle.IsValid())
    {
        AudioDeviceHandle->UnregisterSubmixBufferListener(this);
    }
    bAudioRegistered.store(false);
    AudioDeviceHandle = FAudioDeviceHandle();
    RegisteredAudioDeviceId = 0;

    if (TickerHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(TickerHandle);
    }
    TickerHandle.Reset();
}

bool FSektxntRecorder::Tick(float DeltaTime)
{
    if (!bRecording.load())
    {
        return false;
    }
    const double Now = FPlatformTime::Seconds();
    if (Now - LastReadbackHarvestEnqueueSeconds >= 0.004)
    {
        LastReadbackHarvestEnqueueSeconds = Now;
        ENQUEUE_RENDER_COMMAND(SektxntHarvestReadbacksTick)([this](FRHICommandListImmediate&)
        {
            HarvestReadbacks_RenderThread(false);
        });
    }
    UpdateViewportGeometry();
    TryRegisterAudio();
    return true;
}

bool FSektxntRecorder::StartRecording()
{
    return StartRecordingInternal();
}

bool FSektxntRecorder::StartRecordingInternal()
{
    std::lock_guard<std::mutex> StateLock(StateMutex);
    if (bRecording.load() || bFinalizing.load())
    {
        return false;
    }
    if (!FSlateApplication::IsInitialized() || !FSlateApplication::Get().GetRenderer())
    {
        UE_LOG(LogSektxntRecording, Error, TEXT("Slate renderer is not available"));
        return false;
    }
    if (EncoderThread.joinable())
    {
        EncoderThread.join();
    }
    const FString OutputDirectory = GetOutputDirectory();
    if (!IFileManager::Get().DirectoryExists(*OutputDirectory) && !IFileManager::Get().MakeDirectory(*OutputDirectory, true))
    {
        UE_LOG(LogSektxntRecording, Error, TEXT("Could not create output directory %s"), *OutputDirectory);
        return false;
    }

    bStopRequested.store(false);
    bCaptureStarted.store(false);
    bEncoderFailed.store(false);
    bEncoderSucceeded.store(false);
    bLoggedUnsupportedFormat.store(false);
    CapturedVideoFrames.store(0);
    EncoderNextVideoFrame.store(0);
    AudioBuffersReceived.store(0);
    AudioPeakPermille.store(0);
    WriteMicroseconds.store(0);
    WriteCount.store(0);
    CopyMicroseconds.store(0);
    CopyCount.store(0);
    DroppedVideoFrames.store(0);
    LastReadbackHarvestEnqueueSeconds = 0.0;
    FinalVideoFrames.store(0);
    FinalAudioFrames.store(0);
    LastCapturedSlot = -1;
    OutputPath = MakeOutputPath();
    StartTimeSeconds = FPlatformTime::Seconds();

    {
        std::lock_guard<std::mutex> Lock(ReadbackMutex);
        ReadbackPool.Empty();
        for (int32 Index = 0; Index < ReadbackPoolSize; ++Index)
        {
            TUniquePtr<FPendingReadback> Pending = MakeUnique<FPendingReadback>();
            Pending->Readback = MakeUnique<FRHIGPUBufferReadback>(TEXT("SektxntRecordingReadback"));
            Pending->CpuNv12.SetNumUninitialized(Nv12ByteCount);
            ReadbackPool.Add(MoveTemp(Pending));
        }
    }
    {
        std::lock_guard<std::mutex> Lock(AudioMutex);
        AudioQueue.clear();
        AudioInput.Empty();
        AudioPendingPcm.Empty();
        bAudioStarted = false;
        AudioInputSampleRate = 0;
        AudioInputBaseFrame = 0;
        AudioFirstOutputFrame = 0;
        NextAudioOutputFrame = 0;
        AudioPendingStartFrame = 0;
        AudioResamplePosition = 0.0;
        AudioInputFramesReceived = 0;
    }
    {
        std::lock_guard<std::mutex> Lock(GeometryMutex);
        GameWindow.Reset();
        bHasViewportGeometry = false;
    }

    std::promise<bool> InitPromise;
    std::future<bool> InitFuture = InitPromise.get_future();
    EncoderThread = std::thread(&FSektxntRecorder::EncoderMain, this, std::move(InitPromise));
#if PLATFORM_WINDOWS
    SetThreadPriority(EncoderThread.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);
#endif
    if (!InitFuture.get())
    {
        bStopRequested.store(true);
        bCaptureStarted.store(true);
        if (EncoderThread.joinable())
        {
            EncoderThread.join();
        }
        std::lock_guard<std::mutex> Lock(ReadbackMutex);
        ReadbackPool.Empty();
        return false;
    }

    UpdateViewportGeometry();
    StartTimeSeconds = FPlatformTime::Seconds();
    bRecording.store(true);
    TickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FSektxntRecorder::Tick), 0.0f);
    BackBufferHandle = FSlateApplication::Get().GetRenderer()->OnBackBufferReadyToPresent().AddRaw(this, &FSektxntRecorder::OnBackBufferReady);
    TryRegisterAudio();
    bCaptureStarted.store(true);
    UE_LOG(LogSektxntRecording, Log, TEXT("Recording started to %s"), *OutputPath);

    return true;
}

bool FSektxntRecorder::StopRecording()
{
    std::lock_guard<std::mutex> StateLock(StateMutex);
    if (bFinalizing.load())
    {
        return false;
    }
    if (!bRecording.load() && !EncoderThread.joinable())
    {
        return false;
    }

    const double Elapsed = FMath::Max(0.0, FPlatformTime::Seconds() - StartTimeSeconds);
    FinalVideoFrames.store(FMath::Max<int64>(1, FMath::CeilToInt64(Elapsed * OutputFps - 0.000001)));
    FinalAudioFrames.store(FMath::Max<int64>(1, FMath::CeilToInt64(Elapsed * AudioSampleRate - 0.000001)));

    bFinalizing.store(true);
    bRecording.store(false);
    UnregisterCapture();
    ENQUEUE_RENDER_COMMAND(SektxntHarvestReadbacksStop)([this](FRHICommandListImmediate&)
    {
        HarvestReadbacks_RenderThread(true);
    });
    FlushRenderingCommands();

    {
        std::lock_guard<std::mutex> Lock(AudioMutex);
        if (AudioPendingPcm.Num() > 0)
        {
            FAudioChunk Chunk;
            Chunk.StartFrame = AudioPendingStartFrame;
            Chunk.Pcm = MoveTemp(AudioPendingPcm);
            AudioQueue.push_back(MoveTemp(Chunk));
            AudioPendingPcm.Empty();
        }
    }

    bCaptureStarted.store(true);
    bStopRequested.store(true);
    const double DrainStart = FPlatformTime::Seconds();
    while (FPlatformTime::Seconds() - DrainStart < 5.0)
    {
        bool bHasTransientReadback = false;
        for (const TUniquePtr<FPendingReadback>& Pending : ReadbackPool)
        {
            const int32 State = Pending->State.load();
            if (State == static_cast<int32>(EReadbackState::CopyEnqueued) || State == static_cast<int32>(EReadbackState::Locked) || State == static_cast<int32>(EReadbackState::Copying) || State == static_cast<int32>(EReadbackState::AwaitingUnlock))
            {
                bHasTransientReadback = true;
                break;
            }
        }
        if (!bHasTransientReadback)
        {
            break;
        }
        ENQUEUE_RENDER_COMMAND(SektxntHarvestReadbacksDrain)([this](FRHICommandListImmediate&)
        {
            HarvestReadbacks_RenderThread(true);
        });
        FlushRenderingCommands();
        FPlatformProcess::Sleep(0.001f);
    }
    if (EncoderThread.joinable())
    {
        EncoderThread.join();
    }
    ENQUEUE_RENDER_COMMAND(SektxntDiscardLockedReadbacks)([this](FRHICommandListImmediate&)
    {
        HarvestReadbacks_RenderThread(true, true);
    });
    FlushRenderingCommands();
    {
        std::lock_guard<std::mutex> Lock(ReadbackMutex);
        ReadbackPool.Empty();
    }
    {
        std::lock_guard<std::mutex> Lock(AudioMutex);
        AudioQueue.clear();
        AudioInput.Empty();
        AudioPendingPcm.Empty();
    }

    const bool bSuccess = bEncoderSucceeded.load() && !bEncoderFailed.load();
    const int64 WriteAvgUs = WriteCount.load() > 0 ? WriteMicroseconds.load() / WriteCount.load() : 0;
    const int64 CopyAvgUs = CopyCount.load() > 0 ? CopyMicroseconds.load() / CopyCount.load() : 0;
    UE_LOG(LogSektxntRecording, Log, TEXT("Recording stats captured video frames %lld dropped video frames %lld audio buffers %lld audio peak %d/1000 nv12 readback copy avg %lld us write avg %lld us"), CapturedVideoFrames.load(), DroppedVideoFrames.load(), AudioBuffersReceived.load(), AudioPeakPermille.load(), CopyAvgUs, WriteAvgUs);
    if (bSuccess)
    {
        LastOutputPath = OutputPath;
        UE_LOG(LogSektxntRecording, Log, TEXT("Recording saved to %s"), *OutputPath);
    }
    else
    {
        UE_LOG(LogSektxntRecording, Error, TEXT("Recording failed for %s"), *OutputPath);
    }
    bCaptureStarted.store(false);
    bFinalizing.store(false);
    return bSuccess;
}

bool FSektxntRecorder::ToggleRecording()
{
    if (IsRecording())
    {
        StopRecording();
    }
    else
    {
        StartRecording();
    }
    return IsRecording();
}

void FSektxntRecorder::HarvestReadbacks_RenderThread(bool bForce, bool bDiscardLocked)
{
    for (const TUniquePtr<FPendingReadback>& Pending : ReadbackPool)
    {
        const int32 State = Pending->State.load();
        if (State == static_cast<int32>(EReadbackState::AwaitingUnlock) || (bDiscardLocked && State == static_cast<int32>(EReadbackState::Locked)))
        {
            int32 Expected = State;
            if (!Pending->State.compare_exchange_strong(Expected, static_cast<int32>(EReadbackState::Processing)))
            {
                continue;
            }
            if (Pending->LockedData.load())
            {
                Pending->Readback->Unlock();
                Pending->LockedData.store(nullptr);
            }
            if (!bDiscardLocked && Pending->bKeepLockedFrame.load())
            {
                Pending->State.store(static_cast<int32>(EReadbackState::Ready));
            }
            else
            {
                Pending->Slot.store(-1);
                Pending->bKeepLockedFrame.store(false);
                Pending->State.store(static_cast<int32>(EReadbackState::Free));
            }
            continue;
        }
        if (State != static_cast<int32>(EReadbackState::CopyEnqueued))
        {
            continue;
        }
        if (!bForce && !Pending->Readback->IsReady())
        {
            continue;
        }
        int32 Expected = static_cast<int32>(EReadbackState::CopyEnqueued);
        if (!Pending->State.compare_exchange_strong(Expected, static_cast<int32>(EReadbackState::Processing)))
        {
            continue;
        }
        void* Data = Pending->Readback->Lock(Nv12ByteCount);
        const bool bKeepFrame = Data && Pending->Slot.load() >= EncoderNextVideoFrame.load() && Pending->CpuNv12.Num() == static_cast<int32>(Nv12ByteCount);
        Pending->LockedData.store(Data);
        Pending->bKeepLockedFrame.store(bKeepFrame);
        if (Data && bDiscardLocked)
        {
            Pending->Readback->Unlock();
            Pending->LockedData.store(nullptr);
            Pending->Slot.store(-1);
            Pending->bKeepLockedFrame.store(false);
            Pending->State.store(static_cast<int32>(EReadbackState::Free));
        }
        else if (Data)
        {
            Pending->State.store(static_cast<int32>(EReadbackState::Locked));
        }
        else
        {
            Pending->Slot.store(-1);
            Pending->bKeepLockedFrame.store(false);
            Pending->State.store(static_cast<int32>(EReadbackState::Free));
        }
    }
}

void FSektxntRecorder::CopyLockedReadbacks_EncoderThread()
{
    for (const TUniquePtr<FPendingReadback>& Pending : ReadbackPool)
    {
        if (Pending->State.load() != static_cast<int32>(EReadbackState::Locked))
        {
            continue;
        }
        int32 Expected = static_cast<int32>(EReadbackState::Locked);
        if (!Pending->State.compare_exchange_strong(Expected, static_cast<int32>(EReadbackState::Copying)))
        {
            continue;
        }
        void* Data = Pending->LockedData.load();
        const bool bKeepFrame = Pending->bKeepLockedFrame.load() && Data && Pending->Slot.load() >= EncoderNextVideoFrame.load() && Pending->CpuNv12.Num() == static_cast<int32>(Nv12ByteCount);
        if (bKeepFrame)
        {
            const double CopyStart = FPlatformTime::Seconds();
            FMemory::Memcpy(Pending->CpuNv12.GetData(), Data, Nv12ByteCount);
            CopyMicroseconds.fetch_add(FMath::RoundToInt64((FPlatformTime::Seconds() - CopyStart) * 1000000.0));
            CopyCount.fetch_add(1);
        }
        Pending->bKeepLockedFrame.store(bKeepFrame);
        Pending->State.store(static_cast<int32>(EReadbackState::AwaitingUnlock));
    }
}

void FSektxntRecorder::OnBackBufferReady(SWindow& Window, const FTexture2DRHIRef& BackBuffer)
{
    if (!BackBuffer.IsValid())
    {
        return;
    }
    if (bRecording.load() || bFinalizing.load())
    {
        HarvestReadbacks_RenderThread(false, bEncoderFailed.load());
    }
    if (!bRecording.load() || bEncoderFailed.load())
    {
        return;
    }

    const FIntPoint BackBufferSize(BackBuffer->GetDesc().Extent.X, BackBuffer->GetDesc().Extent.Y);
    const EPixelFormat Format = BackBuffer->GetDesc().Format;
    if (Format != PF_R8G8B8A8 && Format != PF_B8G8R8A8 && Format != PF_A2B10G10R10)
    {
        if (!bLoggedUnsupportedFormat.exchange(true))
        {
            UE_LOG(LogSektxntRecording, Error, TEXT("Unsupported backbuffer pixel format %d"), static_cast<int32>(Format));
        }
        return;
    }

    TSharedPtr<SWindow> ExpectedWindow;
    FGeometry Geometry;
    bool bHaveGeometry = false;
    {
        std::lock_guard<std::mutex> Lock(GeometryMutex);
        ExpectedWindow = GameWindow.Pin();
        Geometry = ViewportGeometry;
        bHaveGeometry = bHasViewportGeometry;
    }
    if (!bHaveGeometry || !ExpectedWindow.IsValid() || &Window != ExpectedWindow.Get())
    {
        return;
    }

    const FVector2D Position = Geometry.GetAbsolutePosition();
    const FVector2D Size = Geometry.GetAbsoluteSize();
    const FVector2D ClientSize = Window.GetClientSizeInScreen();
    const double ScaleX = ClientSize.X > 0.0 ? static_cast<double>(BackBufferSize.X) / ClientSize.X : 1.0;
    const double ScaleY = ClientSize.Y > 0.0 ? static_cast<double>(BackBufferSize.Y) / ClientSize.Y : 1.0;
    FIntRect Crop;
    Crop.Min.X = FMath::Clamp(FMath::RoundToInt(Position.X * ScaleX), 0, BackBufferSize.X);
    Crop.Min.Y = FMath::Clamp(FMath::RoundToInt(Position.Y * ScaleY), 0, BackBufferSize.Y);
    Crop.Max.X = FMath::Clamp(FMath::RoundToInt((Position.X + Size.X) * ScaleX), 0, BackBufferSize.X);
    Crop.Max.Y = FMath::Clamp(FMath::RoundToInt((Position.Y + Size.Y) * ScaleY), 0, BackBufferSize.Y);
    if (Crop.Width() < 16 || Crop.Height() < 16)
    {
        return;
    }

    const double TargetAspect = static_cast<double>(OutputWidth) / static_cast<double>(OutputHeight);
    const double CropAspect = static_cast<double>(Crop.Width()) / static_cast<double>(Crop.Height());
    if (FMath::Abs(CropAspect - TargetAspect) / TargetAspect > 0.005)
    {
        if (CropAspect > TargetAspect)
        {
            const int32 NewWidth = FMath::Max(2, FMath::RoundToInt(Crop.Height() * TargetAspect));
            const int32 Offset = (Crop.Width() - NewWidth) / 2;
            Crop.Min.X += Offset;
            Crop.Max.X = Crop.Min.X + NewWidth;
        }
        else
        {
            const int32 NewHeight = FMath::Max(2, FMath::RoundToInt(Crop.Width() / TargetAspect));
            const int32 Offset = (Crop.Height() - NewHeight) / 2;
            Crop.Min.Y += Offset;
            Crop.Max.Y = Crop.Min.Y + NewHeight;
        }
    }

    std::lock_guard<std::mutex> Lock(ReadbackMutex);
    int64 Slot = -1;
    const double Elapsed = FPlatformTime::Seconds() - StartTimeSeconds;
    Slot = FMath::Max<int64>(0, FMath::FloorToInt64(Elapsed * OutputFps));
    if (Slot <= LastCapturedSlot)
    {
        return;
    }

    FPendingReadback* Pending = nullptr;
    for (const TUniquePtr<FPendingReadback>& Candidate : ReadbackPool)
    {
        int32 Expected = static_cast<int32>(EReadbackState::Free);
        if (Candidate->State.compare_exchange_strong(Expected, static_cast<int32>(EReadbackState::Reserved)))
        {
            Pending = Candidate.Get();
            break;
        }
    }
    if (!Pending)
    {
        DroppedVideoFrames.fetch_add(1);
        return;
    }

    Pending->Slot.store(Slot);
    Pending->SourceSize = FIntPoint(Crop.Width(), Crop.Height());
    Pending->CropRect = Crop;
    Pending->PixelFormat = Format;
    LastCapturedSlot = Slot;
    FRHICommandListImmediate& CommandList = FRHICommandListImmediate::Get();
    if (!Pending->Nv12Buffer)
    {
        FRHIResourceCreateInfo CreateInfo(TEXT("SektxntNv12"));
        Pending->Nv12Buffer = CommandList.CreateStructuredBuffer(4, Nv12ByteCount, BUF_UnorderedAccess | BUF_ShaderResource, CreateInfo);
        Pending->Nv12UAV = CommandList.CreateUnorderedAccessView(Pending->Nv12Buffer, false, false);
    }
    CommandList.Transition(FRHITransitionInfo(BackBuffer.GetReference(), ERHIAccess::Unknown, ERHIAccess::SRVMask));
    CommandList.Transition(FRHITransitionInfo(Pending->Nv12Buffer.GetReference(), ERHIAccess::Unknown, ERHIAccess::UAVCompute));
    FSektxntNv12Shader::Dispatch(CommandList, BackBuffer, Pending->Nv12UAV, Crop);
    CommandList.Transition(FRHITransitionInfo(BackBuffer.GetReference(), ERHIAccess::Unknown, ERHIAccess::SRVGraphics));
    CommandList.Transition(FRHITransitionInfo(Pending->Nv12Buffer.GetReference(), ERHIAccess::Unknown, ERHIAccess::CopySrc));
    Pending->Readback->EnqueueCopy(CommandList, Pending->Nv12Buffer.GetReference(), Nv12ByteCount);
    if (CapturedVideoFrames.fetch_add(1) == 0)
    {
        UE_LOG(LogSektxntRecording, Log, TEXT("First video frame captured format %d backbuffer %dx%d crop %d,%d-%d,%d"), static_cast<int32>(Format), BackBufferSize.X, BackBufferSize.Y, Crop.Min.X, Crop.Min.Y, Crop.Max.X, Crop.Max.Y);
    }
    Pending->State.store(static_cast<int32>(EReadbackState::CopyEnqueued));
}

bool FSektxntRecorder::IsRenderingAudio() const
{
    return bRecording.load() && !bEncoderFailed.load();
}

void FSektxntRecorder::OnNewSubmixBuffer(const USoundSubmix* OwningSubmix, float* AudioData, int32 NumSamples, int32 NumChannels, const int32 SampleRate, double AudioClock)
{
    if (!bRecording.load() || bEncoderFailed.load() || !AudioData || NumChannels <= 0 || SampleRate <= 0)
    {
        return;
    }
    const int32 InputFrames = NumSamples / NumChannels;
    if (InputFrames <= 0)
    {
        return;
    }

    AudioBuffersReceived.fetch_add(1);
    float Peak = 0.0f;
    for (int32 SampleIndex = 0; SampleIndex < NumSamples; ++SampleIndex)
    {
        Peak = FMath::Max(Peak, FMath::Abs(AudioData[SampleIndex]));
    }
    const int32 PeakPermille = FMath::RoundToInt(FMath::Clamp(Peak, 0.0f, 1.0f) * 1000.0f);
    if (PeakPermille > AudioPeakPermille.load())
    {
        AudioPeakPermille.store(PeakPermille);
    }

    std::lock_guard<std::mutex> Lock(AudioMutex);
    int32 FramesToSkip = 0;
    if (!bAudioStarted)
    {
        bAudioStarted = true;
        AudioInputSampleRate = SampleRate;
        const double Elapsed = FPlatformTime::Seconds() - StartTimeSeconds;
        const double BufferStart = Elapsed - static_cast<double>(InputFrames) / static_cast<double>(SampleRate);
        const int64 StartFrame = FMath::Max<int64>(0, FMath::RoundToInt64(BufferStart * AudioSampleRate));
        AudioFirstOutputFrame = StartFrame;
        NextAudioOutputFrame = StartFrame;
        AudioPendingStartFrame = StartFrame;
        if (BufferStart < 0.0)
        {
            FramesToSkip = FMath::Min(InputFrames, FMath::RoundToInt(-BufferStart * SampleRate));
        }
        AudioInputBaseFrame = FramesToSkip;
        AudioInputFramesReceived = InputFrames;
        AudioResamplePosition = FramesToSkip;
    }
    else
    {
        if (SampleRate != AudioInputSampleRate)
        {
            return;
        }
        AudioInputFramesReceived += InputFrames;
    }

    AudioInput.Reserve(AudioInput.Num() + (InputFrames - FramesToSkip) * AudioChannels);
    for (int32 Frame = FramesToSkip; Frame < InputFrames; ++Frame)
    {
        const float Left = AudioData[Frame * NumChannels];
        const float Right = NumChannels > 1 ? AudioData[Frame * NumChannels + 1] : Left;
        AudioInput.Add(Left);
        AudioInput.Add(Right);
    }

    const double Step = static_cast<double>(AudioInputSampleRate) / static_cast<double>(AudioSampleRate);
    while (AudioResamplePosition + 1.0 < static_cast<double>(AudioInputFramesReceived))
    {
        const int64 Index0 = FMath::FloorToInt64(AudioResamplePosition);
        const float Fraction = static_cast<float>(AudioResamplePosition - static_cast<double>(Index0));
        const int64 Local0 = Index0 - AudioInputBaseFrame;
        if (Local0 < 0)
        {
            AudioResamplePosition = static_cast<double>(AudioInputBaseFrame);
            continue;
        }
        if (Local0 + 1 >= AudioInput.Num() / AudioChannels)
        {
            break;
        }
        for (int32 Channel = 0; Channel < AudioChannels; ++Channel)
        {
            const float Sample0 = AudioInput[static_cast<int32>(Local0 * AudioChannels + Channel)];
            const float Sample1 = AudioInput[static_cast<int32>((Local0 + 1) * AudioChannels + Channel)];
            const float Sample = FMath::Clamp(FMath::Lerp(Sample0, Sample1, Fraction), -1.0f, 1.0f);
            const int16 Pcm = static_cast<int16>(FMath::RoundToInt(Sample * 32767.0f));
            const uint16 Bits = static_cast<uint16>(Pcm);
            AudioPendingPcm.Add(static_cast<uint8>(Bits & 0xff));
            AudioPendingPcm.Add(static_cast<uint8>((Bits >> 8) & 0xff));
        }
        ++NextAudioOutputFrame;
        AudioResamplePosition += Step;

        if (AudioPendingPcm.Num() >= 1024 * AudioChannels * 2)
        {
            FAudioChunk Chunk;
            Chunk.StartFrame = AudioPendingStartFrame;
            Chunk.Pcm = MoveTemp(AudioPendingPcm);
            AudioQueue.push_back(MoveTemp(Chunk));
            AudioPendingPcm.Empty();
            AudioPendingStartFrame = NextAudioOutputFrame;
            while (AudioQueue.size() > 1000)
            {
                AudioQueue.pop_front();
            }
        }
    }

    const int64 KeepFrom = FMath::FloorToInt64(AudioResamplePosition) - 1;
    if (KeepFrom > AudioInputBaseFrame)
    {
        const int64 RemoveFrames = FMath::Min<int64>(KeepFrom - AudioInputBaseFrame, AudioInput.Num() / AudioChannels);
        if (RemoveFrames > 0)
        {
            AudioInput.RemoveAt(0, static_cast<int32>(RemoveFrames * AudioChannels), false);
            AudioInputBaseFrame += RemoveFrames;
        }
    }
}

void FSektxntRecorder::EncoderMain(std::promise<bool> InitPromise)
{
#if !PLATFORM_WINDOWS
    InitPromise.set_value(false);
    bEncoderFailed.store(true);
    return;
#else
    bool bPromiseSet = false;
    auto SetPromise = [&](bool Value)
    {
        if (!bPromiseSet)
        {
            InitPromise.set_value(Value);
            bPromiseSet = true;
        }
    };

    const HRESULT ComHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(ComHr))
    {
        UE_LOG(LogSektxntRecording, Error, TEXT("CoInitializeEx failed with HRESULT 0x%08x"), static_cast<uint32>(ComHr));
        bEncoderFailed.store(true);
        SetPromise(false);
        return;
    }
    HRESULT Hr = MFStartup(MF_VERSION);
    if (FAILED(Hr))
    {
        UE_LOG(LogSektxntRecording, Error, TEXT("MFStartup failed with HRESULT 0x%08x"), static_cast<uint32>(Hr));
        bEncoderFailed.store(true);
        SetPromise(false);
        CoUninitialize();
        return;
    }

    ComPtr<IMFSinkWriter> Writer;
    DWORD VideoStream = 0;
    DWORD AudioStream = 0;

    auto CreateWriter = [&](uint32 AudioBytesPerSecond) -> HRESULT
    {
        Writer.Reset();
        VideoStream = 0;
        AudioStream = 0;

        ComPtr<IMFAttributes> Attributes;
        HRESULT LocalHr = MFCreateAttributes(&Attributes, 2);
        if (FAILED(LocalHr))
        {
            return LocalHr;
        }
        Attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, 1);
        Attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, 1);
        LocalHr = MFCreateSinkWriterFromURL(*OutputPath, nullptr, Attributes.Get(), &Writer);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }

        ComPtr<IMFMediaType> VideoOutput;
        LocalHr = MFCreateMediaType(&VideoOutput);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }
        VideoOutput->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        VideoOutput->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        VideoOutput->SetUINT32(MF_MT_AVG_BITRATE, VideoBitrate);
        VideoOutput->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(VideoOutput.Get(), MF_MT_FRAME_SIZE, OutputWidth, OutputHeight);
        MFSetAttributeRatio(VideoOutput.Get(), MF_MT_FRAME_RATE, OutputFps, 1);
        MFSetAttributeRatio(VideoOutput.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        VideoOutput->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        VideoOutput->SetUINT32(MF_MT_MPEG2_LEVEL, eAVEncH264VLevel5_1);
        VideoOutput->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        VideoOutput->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
        VideoOutput->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        VideoOutput->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        LocalHr = Writer->AddStream(VideoOutput.Get(), &VideoStream);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }

        ComPtr<IMFMediaType> AudioOutput;
        LocalHr = MFCreateMediaType(&AudioOutput);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }
        AudioOutput->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        AudioOutput->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        AudioOutput->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, AudioChannels);
        AudioOutput->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, AudioSampleRate);
        AudioOutput->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        AudioOutput->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, AudioBytesPerSecond);
        AudioOutput->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);
        AudioOutput->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        AudioOutput->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
        LocalHr = Writer->AddStream(AudioOutput.Get(), &AudioStream);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }

        ComPtr<IMFMediaType> VideoInput;
        LocalHr = MFCreateMediaType(&VideoInput);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }
        VideoInput->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        VideoInput->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        VideoInput->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        VideoInput->SetUINT32(MF_MT_DEFAULT_STRIDE, OutputWidth);
        MFSetAttributeSize(VideoInput.Get(), MF_MT_FRAME_SIZE, OutputWidth, OutputHeight);
        MFSetAttributeRatio(VideoInput.Get(), MF_MT_FRAME_RATE, OutputFps, 1);
        MFSetAttributeRatio(VideoInput.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        VideoInput->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        VideoInput->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
        VideoInput->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        VideoInput->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        LocalHr = Writer->SetInputMediaType(VideoStream, VideoInput.Get(), nullptr);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }

        ComPtr<IMFMediaType> AudioInput;
        LocalHr = MFCreateMediaType(&AudioInput);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }
        AudioInput->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        AudioInput->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        AudioInput->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, AudioChannels);
        AudioInput->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, AudioSampleRate);
        AudioInput->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        AudioInput->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, AudioChannels * 2);
        AudioInput->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, AudioSampleRate * AudioChannels * 2);
        LocalHr = Writer->SetInputMediaType(AudioStream, AudioInput.Get(), nullptr);
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }

        ComPtr<ICodecAPI> Codec;
        LocalHr = Writer->GetServiceForStream(VideoStream, GUID_NULL, IID_ICodecAPI, reinterpret_cast<void**>(Codec.GetAddressOf()));
        if (SUCCEEDED(LocalHr) && Codec)
        {
            const HRESULT RateHr = SetCodecUInt32(Codec.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
            const HRESULT BitrateHr = SetCodecUInt32(Codec.Get(), CODECAPI_AVEncCommonMeanBitRate, VideoBitrate);
            const HRESULT GopHr = SetCodecUInt32(Codec.Get(), CODECAPI_AVEncMPVGOPSize, 60);
            const HRESULT BFrameHr = SetCodecUInt32(Codec.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
            const HRESULT CabacHr = SetCodecBool(Codec.Get(), CODECAPI_AVEncH264CABACEnable, true);
            SetCodecUInt32(Codec.Get(), CODECAPI_AVEncVideoInputColorPrimaries, 2);
            SetCodecUInt32(Codec.Get(), CODECAPI_AVEncVideoOutputColorPrimaries, 2);
            SetCodecUInt32(Codec.Get(), CODECAPI_AVEncVideoInputColorTransferFunction, 7);
            SetCodecUInt32(Codec.Get(), CODECAPI_AVEncVideoOutputColorTransferFunction, 7);
            SetCodecUInt32(Codec.Get(), CODECAPI_AVEncVideoInputColorTransferMatrix, 1);
            SetCodecUInt32(Codec.Get(), CODECAPI_AVEncVideoOutputColorTransferMatrix, 1);
            SetCodecUInt32(Codec.Get(), CODECAPI_AVEncVideoInputColorNominalRange, 2);
            SetCodecUInt32(Codec.Get(), CODECAPI_AVEncVideoOutputColorNominalRange, 2);
            if (FAILED(RateHr) || FAILED(BitrateHr) || FAILED(GopHr) || FAILED(BFrameHr) || FAILED(CabacHr))
            {
                UE_LOG(LogSektxntRecording, Warning, TEXT("Some H.264 encoder properties were rejected rate 0x%08x bitrate 0x%08x gop 0x%08x bframes 0x%08x cabac 0x%08x"), static_cast<uint32>(RateHr), static_cast<uint32>(BitrateHr), static_cast<uint32>(GopHr), static_cast<uint32>(BFrameHr), static_cast<uint32>(CabacHr));
            }
        }
        else
        {
            UE_LOG(LogSektxntRecording, Warning, TEXT("H.264 codec properties are not available through Media Foundation HRESULT 0x%08x"), static_cast<uint32>(LocalHr));
        }

        LocalHr = Writer->BeginWriting();
        if (FAILED(LocalHr))
        {
            Writer.Reset();
            return LocalHr;
        }
        return S_OK;
    };

    Hr = CreateWriter(9000);
    if (FAILED(Hr))
    {
        UE_LOG(LogSektxntRecording, Warning, TEXT("AAC at 72 kbit/s was rejected with HRESULT 0x%08x and the encoder will retry at 96 kbit/s"), static_cast<uint32>(Hr));
        Hr = CreateWriter(12000);
    }
    if (FAILED(Hr))
    {
        UE_LOG(LogSektxntRecording, Error, TEXT("Media Foundation sink writer creation failed with HRESULT 0x%08x"), static_cast<uint32>(Hr));
        bEncoderFailed.store(true);
        SetPromise(false);
        Writer.Reset();
        MFShutdown();
        CoUninitialize();
        return;
    }
    SetPromise(true);

    while (!bCaptureStarted.load() && !bStopRequested.load())
    {
        FPlatformProcess::Sleep(0.001f);
    }

    TArray<uint8> Nv12;
    Nv12.SetNumUninitialized(OutputWidth * OutputHeight * 3 / 2);
    FMemory::Memset(Nv12.GetData(), 16, OutputWidth * OutputHeight);
    FMemory::Memset(Nv12.GetData() + OutputWidth * OutputHeight, 128, OutputWidth * OutputHeight / 2);
    TArray<uint8> Silence;
    Silence.SetNumZeroed(4096 * AudioChannels * 2);

    int64 NextVideoFrame = 0;
    int64 NextAudioFrame = 0;
    int64 WaitingFrame = -1;
    double WaitingStart = 0.0;
    bool bFailed = false;

    auto WriteVideoFrame = [&](int64 FrameIndex) -> bool
    {
        const LONGLONG Time = static_cast<LONGLONG>(FrameIndex * 10000000LL / OutputFps);
        const LONGLONG Duration = static_cast<LONGLONG>((FrameIndex + 1) * 10000000LL / OutputFps) - Time;
        const HRESULT LocalHr = WriteSample(Writer.Get(), VideoStream, Nv12.GetData(), static_cast<uint32>(Nv12.Num()), Time, Duration);
        if (FAILED(LocalHr))
        {
            UE_LOG(LogSektxntRecording, Error, TEXT("Video WriteSample failed with HRESULT 0x%08x"), static_cast<uint32>(LocalHr));
            return false;
        }
        return true;
    };

    auto WriteAudioData = [&](const uint8* Data, int64 StartFrame, int64 Frames) -> bool
    {
        const LONGLONG Time = static_cast<LONGLONG>(StartFrame * 10000000LL / AudioSampleRate);
        const LONGLONG Duration = static_cast<LONGLONG>((StartFrame + Frames) * 10000000LL / AudioSampleRate) - Time;
        const HRESULT LocalHr = WriteSample(Writer.Get(), AudioStream, Data, static_cast<uint32>(Frames * AudioChannels * 2), Time, Duration);
        if (FAILED(LocalHr))
        {
            UE_LOG(LogSektxntRecording, Error, TEXT("Audio WriteSample failed with HRESULT 0x%08x"), static_cast<uint32>(LocalHr));
            return false;
        }
        return true;
    };

    auto WriteAudioUpTo = [&](int64 Target) -> bool
    {
        while (NextAudioFrame < Target)
        {
            FAudioChunk Chunk;
            bool bHaveChunk = false;
            int64 SilenceFrames = 0;
            {
                std::lock_guard<std::mutex> Lock(AudioMutex);
                if (!AudioQueue.empty() && AudioQueue.front().StartFrame <= NextAudioFrame)
                {
                    Chunk = MoveTemp(AudioQueue.front());
                    AudioQueue.pop_front();
                    bHaveChunk = true;
                }
                else if (!AudioQueue.empty())
                {
                    SilenceFrames = FMath::Min<int64>(Target - NextAudioFrame, AudioQueue.front().StartFrame - NextAudioFrame);
                }
                else
                {
                    SilenceFrames = Target - NextAudioFrame;
                }
            }

            if (!bHaveChunk)
            {
                const int64 Frames = FMath::Min<int64>(SilenceFrames, 4096);
                if (!WriteAudioData(Silence.GetData(), NextAudioFrame, Frames))
                {
                    return false;
                }
                NextAudioFrame += Frames;
                continue;
            }

            const int64 ChunkFrames = Chunk.Pcm.Num() / (AudioChannels * 2);
            const int64 Offset = FMath::Max<int64>(0, NextAudioFrame - Chunk.StartFrame);
            if (Offset >= ChunkFrames)
            {
                continue;
            }
            const int64 FramesToWrite = FMath::Min<int64>(ChunkFrames - Offset, Target - NextAudioFrame);
            if (!WriteAudioData(Chunk.Pcm.GetData() + Offset * AudioChannels * 2, NextAudioFrame, FramesToWrite))
            {
                return false;
            }
            NextAudioFrame += FramesToWrite;
            const int64 Remaining = ChunkFrames - Offset - FramesToWrite;
            if (Remaining > 0)
            {
                FAudioChunk Remainder;
                Remainder.StartFrame = NextAudioFrame;
                Remainder.Pcm.Append(Chunk.Pcm.GetData() + (Offset + FramesToWrite) * AudioChannels * 2, static_cast<int32>(Remaining * AudioChannels * 2));
                std::lock_guard<std::mutex> Lock(AudioMutex);
                AudioQueue.push_front(MoveTemp(Remainder));
            }
        }
        return true;
    };

    while (!bFailed)
    {
        CopyLockedReadbacks_EncoderThread();
        bool bDidWork = false;
        const bool bStopping = bStopRequested.load();
        const int64 FinalVideo = FinalVideoFrames.load();
        const int64 FinalAudio = FinalAudioFrames.load();

        for (const TUniquePtr<FPendingReadback>& Pending : ReadbackPool)
        {
            if (Pending->Slot.load() < NextVideoFrame && Pending->State.load() == static_cast<int32>(EReadbackState::Ready))
            {
                int32 Expected = static_cast<int32>(EReadbackState::Ready);
                if (Pending->State.compare_exchange_strong(Expected, static_cast<int32>(EReadbackState::Processing)))
                {
                    Pending->Slot.store(-1);
                    Pending->State.store(static_cast<int32>(EReadbackState::Free));
                    bDidWork = true;
                }
            }
        }

        FPendingReadback* Earliest = nullptr;
        int64 EarliestSlot = -1;
        for (const TUniquePtr<FPendingReadback>& Pending : ReadbackPool)
        {
            const int32 State = Pending->State.load();
            const int64 Slot = Pending->Slot.load();
            const bool bPendingFrame = State == static_cast<int32>(EReadbackState::Reserved) || State == static_cast<int32>(EReadbackState::CopyEnqueued) || State == static_cast<int32>(EReadbackState::Locked) || State == static_cast<int32>(EReadbackState::Copying) || State == static_cast<int32>(EReadbackState::AwaitingUnlock) || State == static_cast<int32>(EReadbackState::Processing) || State == static_cast<int32>(EReadbackState::Ready);
            if (bPendingFrame && Slot >= NextVideoFrame && (!Earliest || Slot < EarliestSlot))
            {
                Earliest = Pending.Get();
                EarliestSlot = Slot;
            }
        }

        const bool bVideoDone = bStopping && NextVideoFrame >= FinalVideo;
        if (!bVideoDone && Earliest && EarliestSlot == NextVideoFrame)
        {
            bool bConsumed = false;
            if (Earliest->State.load() == static_cast<int32>(EReadbackState::Ready))
            {
                int32 Expected = static_cast<int32>(EReadbackState::Ready);
                if (Earliest->State.compare_exchange_strong(Expected, static_cast<int32>(EReadbackState::Processing)))
                {
                    if (Earliest->CpuNv12.Num() == static_cast<int32>(Nv12ByteCount) && Nv12.Num() == static_cast<int32>(Nv12ByteCount))
                    {
                        Swap(Nv12, Earliest->CpuNv12);
                    }
                    Earliest->Slot.store(-1);
                    Earliest->State.store(static_cast<int32>(EReadbackState::Free));
                    bConsumed = true;
                }
            }
            if (bConsumed)
            {
                const double WriteStart = FPlatformTime::Seconds();
                const bool bWroteFrame = WriteVideoFrame(NextVideoFrame);
                WriteMicroseconds.fetch_add(FMath::RoundToInt64((FPlatformTime::Seconds() - WriteStart) * 1000000.0));
                WriteCount.fetch_add(1);
                if (!bWroteFrame)
                {
                    bFailed = true;
                    break;
                }
                ++NextVideoFrame;
                EncoderNextVideoFrame.store(NextVideoFrame);
                WaitingFrame = -1;
                bDidWork = true;
            }
            else
            {
                const double Now = FPlatformTime::Seconds();
                if (WaitingFrame != NextVideoFrame)
                {
                    WaitingFrame = NextVideoFrame;
                    WaitingStart = Now;
                }
                else if (Now - WaitingStart > (bStopping ? 5.0 : 1.0))
                {
                    if (!WriteVideoFrame(NextVideoFrame))
                    {
                        bFailed = true;
                        break;
                    }
                    ++NextVideoFrame;
                    EncoderNextVideoFrame.store(NextVideoFrame);
                    WaitingFrame = -1;
                    bDidWork = true;
                }
            }
        }
        else if (!bVideoDone && Earliest && EarliestSlot > NextVideoFrame)
        {
            if (!WriteVideoFrame(NextVideoFrame))
            {
                bFailed = true;
                break;
            }
            ++NextVideoFrame;
            EncoderNextVideoFrame.store(NextVideoFrame);
            WaitingFrame = -1;
            bDidWork = true;
        }
        else if (!bVideoDone && !Earliest)
        {
            bool bDuplicate = bStopping && NextVideoFrame < FinalVideo;
            if (!bStopping)
            {
                const int64 CurrentSlot = FMath::FloorToInt64((FPlatformTime::Seconds() - StartTimeSeconds) * OutputFps);
                bDuplicate = CurrentSlot > NextVideoFrame + 2;
            }
            if (bDuplicate)
            {
                if (!WriteVideoFrame(NextVideoFrame))
                {
                    bFailed = true;
                    break;
                }
                ++NextVideoFrame;
                EncoderNextVideoFrame.store(NextVideoFrame);
                WaitingFrame = -1;
                bDidWork = true;
            }
        }

        int64 AudioTarget = 0;
        if (bStopping)
        {
            AudioTarget = FinalAudio;
        }
        else
        {
            const double Elapsed = FPlatformTime::Seconds() - StartTimeSeconds;
            const int64 ByTime = FMath::Max<int64>(0, FMath::FloorToInt64(Elapsed * AudioSampleRate) - AudioSampleRate / 2);
            const int64 ByVideo = (NextVideoFrame + 1) * (AudioSampleRate / OutputFps);
            AudioTarget = FMath::Min<int64>(ByTime, ByVideo);
        }
        if (AudioTarget > NextAudioFrame)
        {
            if (!WriteAudioUpTo(AudioTarget))
            {
                bFailed = true;
                break;
            }
            bDidWork = true;
        }

        if (bStopping && NextVideoFrame >= FinalVideo && NextAudioFrame >= FinalAudio)
        {
            break;
        }
        if (!bDidWork)
        {
            FPlatformProcess::Sleep(0.0002f);
        }
    }

    const HRESULT FinalizeHr = Writer ? Writer->Finalize() : E_FAIL;
    Writer.Reset();
    const bool bSuccess = !bFailed && SUCCEEDED(FinalizeHr);
    bEncoderSucceeded.store(bSuccess);
    bEncoderFailed.store(!bSuccess);
    if (!bSuccess)
    {
        UE_LOG(LogSektxntRecording, Error, TEXT("Media Foundation finalization failed with HRESULT 0x%08x"), static_cast<uint32>(FinalizeHr));
    }
    MFShutdown();
    CoUninitialize();
#endif
}
