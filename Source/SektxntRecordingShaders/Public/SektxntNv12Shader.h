#pragma once

#include "CoreMinimal.h"
#include "Math/IntRect.h"
#include "RHIResources.h"

class FRHICommandListImmediate;

class SEKTXNTRECORDINGSHADERS_API FSektxntNv12Shader
{
public:
    static void Dispatch(FRHICommandListImmediate& RHICmdList, const FTexture2DRHIRef& SourceTexture, const FUnorderedAccessViewRHIRef& OutputNv12, FIntRect CropRect);
};
