#include "SektxntNv12Shader.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"
#include "RHIStaticStates.h"
#include "ShaderParameterStruct.h"

class FSektxntNv12CS : public FGlobalShader
{
public:
    DECLARE_GLOBAL_SHADER(FSektxntNv12CS);
    SHADER_USE_PARAMETER_STRUCT(FSektxntNv12CS, FGlobalShader);

    BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
        SHADER_PARAMETER_TEXTURE(Texture2D, SourceTexture)
        SHADER_PARAMETER_SAMPLER(SamplerState, SourceSampler)
        SHADER_PARAMETER_UAV(RWStructuredBuffer<uint>, OutputNv12)
        SHADER_PARAMETER(FVector4f, CropRect)
        SHADER_PARAMETER(FVector2f, SourceSize)
    END_SHADER_PARAMETER_STRUCT()

    static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
    {
        return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
    }
};

IMPLEMENT_GLOBAL_SHADER(FSektxntNv12CS, "/Plugin/SektxntRecording/Private/SektxntNv12.usf", "Main", SF_Compute);

void FSektxntNv12Shader::Dispatch(FRHICommandListImmediate& RHICmdList, const FTexture2DRHIRef& SourceTexture, const FUnorderedAccessViewRHIRef& OutputNv12, FIntRect CropRect)
{
    FSektxntNv12CS::FParameters Parameters;
    Parameters.SourceTexture = SourceTexture;
    Parameters.SourceSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
    Parameters.OutputNv12 = OutputNv12;
    Parameters.CropRect = FVector4f(static_cast<float>(CropRect.Min.X), static_cast<float>(CropRect.Min.Y), static_cast<float>(CropRect.Width()), static_cast<float>(CropRect.Height()));
    const FIntPoint Size = SourceTexture->GetSizeXY();
    Parameters.SourceSize = FVector2f(static_cast<float>(Size.X), static_cast<float>(Size.Y));
    TShaderMapRef<FSektxntNv12CS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
    FComputeShaderUtils::Dispatch(RHICmdList, Shader, Parameters, FIntVector(30, 45, 1));
}
