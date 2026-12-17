using UnrealBuildTool;

public class SektxntRecordingShaders : ModuleRules
{
    public SektxntRecordingShaders(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        CppStandard = CppStandardVersion.Cpp17;
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "Core",
            "Projects",
            "RenderCore",
            "RHI"
        });
    }
}
