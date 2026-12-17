#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "SektxntRecordingLibrary.generated.h"


UCLASS()
class SEKTXNTRECORDING_API USektxntRecordingLibrary : public UBlueprintFunctionLibrary
{
    GENERATED_BODY()

public:
    UFUNCTION(BlueprintCallable, Category = "Sektxnt Recording")
    static bool StartRecording();

    UFUNCTION(BlueprintCallable, Category = "Sektxnt Recording")
    static bool StopRecording();

    UFUNCTION(BlueprintCallable, Category = "Sektxnt Recording")
    static bool ToggleRecording();

    UFUNCTION(BlueprintCallable, Category = "Sektxnt Recording")
    static bool IsRecording();

    UFUNCTION(BlueprintCallable, Category = "Sektxnt Recording")
    static FString GetLastRecordingPath();


};
