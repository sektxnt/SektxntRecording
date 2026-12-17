using UnrealBuildTool;

public class SektxntRecording : ModuleRules
{
    public SektxntRecording(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        CppStandard = CppStandardVersion.Cpp17;

        PublicDependencyModuleNames.AddRange(new[]
        {
            "Core",
            "CoreUObject",
            "Engine"
        });

        PrivateDependencyModuleNames.AddRange(new[]
        {
            "Slate",
            "SlateCore",
            "UMG",
            "RHI",
            "RenderCore",
            "SektxntRecordingShaders"
        });

        if (Target.Platform == UnrealTargetPlatform.Win64)
        {
            PublicSystemLibraries.AddRange(new[]
            {
                "mfplat.lib",
                "mfreadwrite.lib",
                "mfuuid.lib",
                "wmcodecdspuuid.lib",
                "strmiids.lib",
                "ole32.lib"
            });
        }
    }
}
