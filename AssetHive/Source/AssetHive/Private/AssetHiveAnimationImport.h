#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

namespace AssetHiveAnimationImport
{
    bool ShouldPromptForBatchEntry(bool bShowDialog, bool bHasConfirmedDialog, bool bHasExistingAnimation, bool bHasResolvedSkeleton);
    TSharedRef<FJsonObject> Run(const TSharedRef<FJsonObject>& Job, TFunction<void(int32, const FString&)> Progress);
}
