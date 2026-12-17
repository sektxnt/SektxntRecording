#include "CoreMinimal.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "ShaderCore.h"

class FSektxntRecordingShadersModule final : public IModuleInterface
{
public:
    virtual void StartupModule() override
    {
        TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("SektxntRecording"));
        if (Plugin.IsValid())
        {
            AddShaderSourceDirectoryMapping(TEXT("/Plugin/SektxntRecording"), FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders")));
        }
    }
};

IMPLEMENT_MODULE(FSektxntRecordingShadersModule, SektxntRecordingShaders)
