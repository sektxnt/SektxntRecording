#include "SektxntRecordingLibrary.h"
#include "SektxntRecorder.h"

bool USektxntRecordingLibrary::StartRecording()
{
    return FSektxntRecorder::Get().StartRecording();
}

bool USektxntRecordingLibrary::StopRecording()
{
    return FSektxntRecorder::Get().StopRecording();
}

bool USektxntRecordingLibrary::ToggleRecording()
{
    return FSektxntRecorder::Get().ToggleRecording();
}

bool USektxntRecordingLibrary::IsRecording()
{
    return FSektxntRecorder::Get().IsRecording();
}

FString USektxntRecordingLibrary::GetLastRecordingPath()
{
    return FSektxntRecorder::Get().GetLastRecordingPath();
}
