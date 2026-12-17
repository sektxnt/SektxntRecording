#include "Modules/ModuleManager.h"
#include "SektxntRecorder.h"

class FSektxntRecordingModule final : public IModuleInterface
{
public:
    virtual void ShutdownModule() override
    {
        FSektxntRecorder::Get().StopRecording();
    }
};

IMPLEMENT_MODULE(FSektxntRecordingModule, SektxntRecording)
