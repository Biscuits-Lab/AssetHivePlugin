#include "AssetHiveModelCatalogLibrary.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonReader.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopeExit.h"

bool UAssetHiveModelCatalogLibrary::MergeConfirmedSkeletonHierarchy(USkeletalMesh* Model, USkeleton* Skeleton, const FString& ChangesJson)
{
    check(IsInGameThread());
    if (!Model || !Skeleton) return false;
    TArray<TSharedPtr<FJsonValue>> Rows;
    if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(ChangesJson), Rows) || Rows.IsEmpty()) return false;
    struct FChange { FName OldParent; FName NewParent; };
    TMap<FName, FChange> Approved;
    for (const auto& Row : Rows)
    {
        const auto Object = Row->AsObject();
        FString Name, OldParent, NewParent;
        if (!Object || !Object->TryGetStringField(TEXT("bone"), Name)
            || !Object->TryGetStringField(TEXT("oldParent"), OldParent)
            || !Object->TryGetStringField(TEXT("newParent"), NewParent)
            || Name.IsEmpty()) return false;
        Object->TryGetStringField(TEXT("engineBone"), Name);
        Object->TryGetStringField(TEXT("engineNewParent"), NewParent);
        if (Approved.Contains(FName(*Name))) return false;
        Approved.Add(FName(*Name), {FName(*OldParent), FName(*NewParent)});
    }
    const FReferenceSkeleton& Source = Model->GetRefSkeleton();
    const FReferenceSkeleton& Target = Skeleton->GetReferenceSkeleton();
    auto ParentName = [](const FReferenceSkeleton& Ref, int32 Index)
    {
        const int32 Parent = Ref.GetRawParentIndex(Index);
        return Parent == INDEX_NONE ? NAME_None : Ref.GetBoneName(Parent);
    };
    for (const auto& Item : Approved)
    {
        const int32 SourceIndex = Source.FindRawBoneIndex(Item.Key);
        const int32 TargetIndex = Target.FindRawBoneIndex(Item.Key);
        if (SourceIndex == INDEX_NONE || TargetIndex == INDEX_NONE
            || ParentName(Source, SourceIndex) != Item.Value.NewParent) return false;
        const FName Current = ParentName(Target, TargetIndex);
        // Another part of the same approved batch may have already applied it.
        if (Current != Item.Value.OldParent && Current != Item.Value.NewParent) return false;
    }
    bool bNeedsMerge = false;
    for (int32 Index = 0; Index < Source.GetRawBoneNum(); ++Index)
    {
        const FName Name = Source.GetBoneName(Index);
        const int32 Existing = Target.FindRawBoneIndex(Name);
        if (Existing == INDEX_NONE) { bNeedsMerge = true; continue; }
        if (ParentName(Source, Index) != ParentName(Target, Existing))
        {
            const FChange* Change = Approved.Find(Name);
            if (!Change || Change->OldParent != ParentName(Target, Existing)
                || Change->NewParent != ParentName(Source, Index)) return false;
            bNeedsMerge = true;
        }
    }
    if (!bNeedsMerge) return true;
    if (!Skeleton->IsCompatibleMesh(Model, false)) return false;
    IConsoleVariable* AllowMerge = IConsoleManager::Get().FindConsoleVariable(TEXT("a.Skeleton.AllowIncompatibleSkeletalMeshMerge"));
    if (!AllowMerge) return false;
    const int32 Original = AllowMerge->GetInt();
    const EConsoleVariableFlags OriginalFlags = AllowMerge->GetFlags();
    // Synchronous game-thread scope only. Never change the editor's persistent setting.
    ON_SCOPE_EXIT { AllowMerge->SetWithCurrentPriority(Original); AllowMerge->SetFlags(OriginalFlags); };
    AllowMerge->SetWithCurrentPriority(1);
    if (AllowMerge->GetInt() != 1) return false;
    Skeleton->Modify();
    if (!Skeleton->MergeAllBonesToBoneTree(Model, false)) return false;
    Skeleton->PostEditChange();
    Skeleton->MarkPackageDirty();
    return true;
}
